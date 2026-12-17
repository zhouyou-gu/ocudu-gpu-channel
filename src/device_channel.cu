// The GPU channel kernel reads current and delayed IQ from the same TX port.

#include "ocudu_gpu_channel/device_channel.h"
#include "graph_window.cuh"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <cuda_runtime.h>

namespace ocg {
namespace {

// Per-sample, per-edge multi-tap polyphase convolution + optional
// time-varying Jakes fading + Rician LOS specular. Mirrors apply_tdl_step
// / apply_tdl_step_fading in delay.h: each output sample sums K taps'
// (gain · static-phase-rotation · g_k(t) · windowed-sinc-delayed input).
//
// When s->fading_enabled == 0 the kernel reduces to the static case
// (g_k(t) ≡ 1 + 0j) and the math collapses to the convolution path.
// When s->fading_enabled == 1 the block cooperatively materialises a
// per-tap coarse-grid g_k(t) in shared memory at block start, then
// each thread interpolates g_k(t_idx) for its sample and composes the
// Rician LOS specular per-tap if is_los.
//
// Launch: grid = dim3(ceil(count / 256), n_links), block = dim3(256).
//   blockIdx.x → sample block within slot
//   blockIdx.y → edge index k
//
// Shared memory: ~8.4 KB per block (g_grid_i + g_grid_q +
// los_phase_start + los_step_angle). Fits well within modern SM budgets.
// Grid sizing, computed identically by the generator and the consumer so the
// two never disagree about the layout of what they pass between them.
__device__ inline void fading_grid_shape(const DeviceLinkState* s, int count,
                                         float sample_rate_hz, int* stride, int* points)
{
  int st = (int)roundf(s->grid_us * 1.0e-6f * sample_rate_hz);
  if (st < 1) st = 1;
  int gc = (count + st - 1) / st + 1;
  if (gc > kDeviceMaxGridPoints) gc = kDeviceMaxGridPoints;
  *stride = st;
  *points = gc;
}

// Per-edge Jakes coarse-grid generator (one block per active edge, one thread
// per tap). Each active edge evaluates its own grid independently from its
// link's shared DeviceFadingSource tables and manager-assigned lower-triangular
// correlation weights {L_{l,c}}:
//   g_l^(k)(t_p) = sum_{c=0}^{l} L_{l,c} * w_c^(k)(t_p)
//
// No cross-edge mixing kernel is required, and pruned sibling edges never need
// to run. For iid edges (weight_count == 0), only the edge's own source stream
// is evaluated with unit weight (1 + 0j).
//
// Layout: edge k, tap kt, point gp lives at
//   grid[(k * kDeviceMaxTaps + kt) * kDeviceMaxGridPoints + gp].
__global__ void generate_fading_grid_kernel(
    const DeviceLinkState* __restrict__ states,
    const DeviceFadingSource* __restrict__ fading_sources,
    const DeviceEdgeCorrelation* __restrict__ edge_correlations,
    float2* __restrict__ grid,
    const unsigned long long* __restrict__ next_slot_start,
    int n_links,
    int count,
    float sample_rate_hz,
    const int* __restrict__ active_edges)
{
  const int a = blockIdx.x;
  if (a >= n_links) {
    return;
  }
  const int k = active_edges != nullptr ? active_edges[a] : a;
  const DeviceLinkState* s = &states[k];
  if (s->has_tdl == 0 || s->fading_enabled == 0) {
    return;
  }
  const int kt = threadIdx.x;
  if (kt >= s->n_taps) {
    return;
  }
  const DeviceEdgeCorrelation* corr = &edge_correlations[k];
  if (corr->source_base < 0) {
    return;
  }
  int grid_stride = 1;
  int grid_count = 0;
  fading_grid_shape(s, count, sample_rate_hz, &grid_stride, &grid_count);

  const float inv_sqrt_M = rsqrtf((float)kDeviceMaxFadingSubrays);
  // slot_start_t stays in double for the angle0 product; the float version is
  // only used for step_angle (small, no drift across grid points).
  const double slot_start_t_d = (double)(next_slot_start[a] - count) / (double)sample_rate_hz;
  const float grid_dt = (float)grid_stride / sample_rate_hz;
  constexpr double kTwoPiD = 6.28318530717958647692;

  float2* row = grid + ((size_t)k * kDeviceMaxTaps + kt) * kDeviceMaxGridPoints;
  for (int gp = 0; gp < grid_count; ++gp) {
    row[gp] = make_float2(0.0f, 0.0f);
  }

  if (corr->weight_count <= 0) {
    // Uncorrelated (iid) fast path: evaluate only this edge's own source stream.
    const DeviceFadingSource* src = &fading_sources[corr->source_base + corr->lane_index];
    for (int m = 0; m < kDeviceMaxFadingSubrays; ++m) {
      const double omega_m_d = src->tap_omega_d[kt][m];
      const float phi_km = src->tap_phi[kt][m];
      const double angle0_d = omega_m_d * slot_start_t_d + (double)phi_km;
      // Reduce mod 2*pi in double before casting -- matches the host fmod path.
      const float angle0 = (float)fmod(angle0_d, kTwoPiD);
      const float step_angle = (float)omega_m_d * grid_dt;
      float c_cur, s_cur;
      __sincosf(angle0, &s_cur, &c_cur);
      float c_step, s_step;
      __sincosf(step_angle, &s_step, &c_step);
      for (int gp = 0; gp < grid_count; ++gp) {
        row[gp].x += c_cur;
        row[gp].y += s_cur;
        const float c_new = c_cur * c_step - s_cur * s_step;
        const float s_new = c_cur * s_step + s_cur * c_step;
        c_cur = c_new;
        s_cur = s_new;
      }
    }
  } else {
    // Correlated path: fold lower-triangular weight L_{l,c} into each subray's
    // initial phasor by linearity (L_{l,c} * e^{j*angle0}) and accumulate into
    // row[gp] directly, skipping zero weights.
    const int n_weights = corr->weight_count;
    for (int c = 0; c < n_weights; ++c) {
      const float l_re = corr->weight_re[c];
      const float l_im = corr->weight_im[c];
      if (l_re == 0.0f && l_im == 0.0f) {
        continue;
      }
      const DeviceFadingSource* src = &fading_sources[corr->source_base + c];
      for (int m = 0; m < kDeviceMaxFadingSubrays; ++m) {
        const double omega_m_d = src->tap_omega_d[kt][m];
        const float phi_km = src->tap_phi[kt][m];
        const double angle0_d = omega_m_d * slot_start_t_d + (double)phi_km;
        const float angle0 = (float)fmod(angle0_d, kTwoPiD);
        const float step_angle = (float)omega_m_d * grid_dt;
        float c0, s0;
        __sincosf(angle0, &s0, &c0);
        float c_cur = l_re * c0 - l_im * s0;
        float s_cur = l_re * s0 + l_im * c0;
        float c_step, s_step;
        __sincosf(step_angle, &s_step, &c_step);
        for (int gp = 0; gp < grid_count; ++gp) {
          row[gp].x += c_cur;
          row[gp].y += s_cur;
          const float c_new = c_cur * c_step - s_cur * s_step;
          const float s_new = c_cur * s_step + s_cur * c_step;
          c_cur = c_new;
          s_cur = s_new;
        }
      }
    }
  }

  for (int gp = 0; gp < grid_count; ++gp) {
    row[gp].x *= inv_sqrt_M;
    row[gp].y *= inv_sqrt_M;
  }
}

// Current samples are contiguous through the repeated prefix. Earlier
// samples wrap at most once because the ring reserves the full history.
struct InputWindow {
  const IqSample* current;
  const IqSample* history;
  std::size_t position;
  std::size_t capacity;

  __device__ inline IqSample previous(std::size_t lag) const
  {
    return history[(lag <= position ? position : position + capacity) - lag];
  }
};

__device__ inline InputWindow source_window(const DeviceSourceTable& sources,
                                             int source, const int* active_sources, int edge, int count)
{
  if (sources.rings != nullptr) {
    const DeviceTxRing ring = sources.rings[source];
    const auto start = sources.window_start ? *sources.window_start : sources.start;
    const auto position = start % ring.capacity;
    return {ring.data + position, ring.data, position, ring.capacity};
  }
  // Explicit windows may be compacted. Their history keeps the original
  // port index so that pruning never changes which samples a tap reads.
  const int slot = active_sources != nullptr ? active_sources[edge] : source;
  const auto* current = sources.direct != 0 ? sources.ptr[slot] :
                        sources.base + static_cast<std::size_t>(slot) * count;
  const auto* history = sources.explicit_history + static_cast<std::size_t>(source) * kTxHistorySamples;
  return {current, history, kTxHistorySamples, kTxHistorySamples};
}

__device__ __forceinline__ void process_edge(
    const DeviceLinkState* __restrict__ states,
    const DeviceSourceTable& sources,
    const float2* __restrict__ fading_grid,
    DeviceEdgeSteps edge_steps,
    IqSample* __restrict__ out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    const int* __restrict__ active_edges,
    const int* __restrict__ active_src_index,
    int first,
    int end,
    int ready)
{
  // Per-block shared state for the fading path. Sized at compile time so
  // no extern shared memory plumbing at the call site.
  __shared__ float g_grid_i[kDeviceMaxTaps][kDeviceMaxGridPoints];
  __shared__ float g_grid_q[kDeviceMaxTaps][kDeviceMaxGridPoints];
  __shared__ float los_phase_start[kDeviceMaxTaps];
  __shared__ float los_step_angle[kDeviceMaxTaps];
  __shared__ int   shared_grid_stride;
  __shared__ int   shared_grid_count;

  const int a = blockIdx.y;
  if (a >= n_links) {
    return;
  }
  const int k = active_edges != nullptr ? active_edges[a] : a;
  const DeviceLinkState* s = &states[k];
  const auto input = source_window(sources, s->src_index, active_src_index, a, count);
  const auto* source_iq = input.current;

  // With no taps, the source sample enters the edge steps directly.
  if (s->has_tdl == 0) {
    const int idx = first + blockIdx.x * blockDim.x + threadIdx.x;
    if (idx < end) {
      out_buffer[static_cast<std::size_t>(a) * count + idx] = apply_edge_steps(source_iq[idx], edge_steps, a, idx);
    }
    return;
  }

  const int n_taps = s->n_taps;
  const auto start = sources.next_slot_start[a] - count;
  const auto valid = start - s->history_start;
  const bool fading_on = (s->fading_enabled != 0);

  // -------- Cooperatively materialise the per-tap Jakes coarse grid and
  // per-tap LOS phase constants in shared memory. Only when fading is on;
  // when off, g_k(t) is identically (1, 0) and these arrays go unread.
  if (fading_on) {
    // Compute grid sizing once per block.
    if (threadIdx.x == 0) {
      int stride = 1;
      int gcount = 0;
      fading_grid_shape(s, count, sample_rate_hz, &stride, &gcount);
      shared_grid_stride = stride;
      shared_grid_count = gcount;
    }
    __syncthreads();
    const int grid_count = shared_grid_count;

    // M3.3: the grid is LOADED, not built. generate_fading_grid_kernel wrote
    // it to global memory before this launch; each block copies its own edge's
    // rows into shared so the per-sample interpolation below reads them at the
    // same cost it always did. (It also stops ~90 blocks per edge from
    // recomputing one identical grid.)
    const float2* src_grid = fading_grid + (size_t)k * kDeviceMaxTaps * kDeviceMaxGridPoints;
    const int grid_total = n_taps * grid_count;
    for (int gi = threadIdx.x; gi < grid_total; gi += blockDim.x) {
      const int kt = gi / grid_count;
      const int gp = gi - kt * grid_count;
      const float2 value = src_grid[(size_t)kt * kDeviceMaxGridPoints + gp];
      g_grid_i[kt][gp] = value.x;
      g_grid_q[kt][gp] = value.y;
    }

    // slot_start_t stays in double for the angle0 product; the float version
    // is only used for step_angle (small, no drift across grid points).
    const double slot_start_t_d =
        (double)start / (double)sample_rate_hz;
    constexpr double kTwoPiD = 6.28318530717958647692;

    // The LOS specular stays here: it is a per-sample phase accumulation, not
    // a grid, and M3.5 gives it a per-lane coefficient rather than a process.
    if (threadIdx.x < n_taps) {
      const int kt = threadIdx.x;
      if (s->tap_is_los[kt]) {
        const double omega_los_d =
            kTwoPiD * (double)s->f_d_max_hz *
            cos((double)s->tap_los_angle_rad[kt]);
        // M3.5: no per-lane random start -- the lane's phase comes from the
        // LOS matrix, applied where the specular is composed below.
        const double angle0_d = omega_los_d * slot_start_t_d;
        los_phase_start[kt] = (float)fmod(angle0_d, kTwoPiD);
        los_step_angle[kt] = (float)(omega_los_d / (double)sample_rate_hz);
      }
    }
    __syncthreads();
  }

  // -------- Per-sample work.
  const int idx = first + blockIdx.x * blockDim.x + threadIdx.x;
  if (idx >= end) {
    return;
  }

  // Interpolation index for this sample into the coarse grid.
  int g_floor = 0, g_ceil = 0;
  float frac = 0.0f;
  if (fading_on) {
    const int gs = shared_grid_stride;
    g_floor = idx / gs;
    g_ceil = g_floor + 1;
    if (g_ceil >= shared_grid_count) g_ceil = shared_grid_count - 1;
    if (g_floor >= shared_grid_count) g_floor = shared_grid_count - 1;
    frac = (float)(idx - g_floor * gs) / (float)gs;
  }

  float acc_i = 0.0f;
  float acc_q = 0.0f;

  for (int kt = 0; kt < n_taps; ++kt) {
    // Compute g_k(t_idx). Default is the static identity (1, 0) so the
    // non-fading path collapses to the previous static kernel.
    float g_i = 1.0f;
    float g_q = 0.0f;
    if (fading_on) {
      const float g_ri = g_grid_i[kt][g_floor] * (1.0f - frac) +
                         g_grid_i[kt][g_ceil] * frac;
      const float g_rq = g_grid_q[kt][g_floor] * (1.0f - frac) +
                         g_grid_q[kt][g_ceil] * frac;
      if (s->tap_is_los[kt]) {
        const float los_angle =
            los_phase_start[kt] + los_step_angle[kt] * (float)idx;
        float los_s, los_c;
        __sincosf(los_angle, &los_s, &los_c);
        const float lf = s->tap_los_factor[kt];
        const float rf = s->tap_rayleigh_factor[kt];
        // (coeff * phasor), matching the host's composition order.
        const float cr = s->los_coeff_re;
        const float ci = s->los_coeff_im;
        const float spec_i = cr * los_c - ci * los_s;
        const float spec_q = cr * los_s + ci * los_c;
        g_i = lf * spec_i + rf * g_ri;
        g_q = lf * spec_q + rf * g_rq;
      } else {
        g_i = g_ri;
        g_q = g_rq;
      }
    }

    // 8-tap polyphase windowed-sinc read centered around (idx - tau_int).
    const int tau_int = s->tap_delay_int[kt];
    float x_i = 0.0f;
    float x_q = 0.0f;
    #pragma unroll
    for (int i = 0; i < kTdlFracFilterTaps; ++i) {
      const int read_idx = idx - tau_int + 3 - i;
      float si = 0.0f;
      float sq = 0.0f;
      if (read_idx >= ready) {
        // Future read: zero (matches delay.h's apply_tdl_step bound).
      } else if (read_idx >= 0) {
        const IqSample sam = source_iq[read_idx];
        si = sam.i;
        sq = sam.q;
      } else if (static_cast<unsigned long long>(-read_idx) <= valid) {
        const IqSample sam = input.previous(-read_idx);
        si = sam.i;
        sq = sam.q;
      }
      const float h = s->tap_polyphase[kt][i];
      x_i += h * si;
      x_q += h * sq;
    }

    // Static phase rotation + g_k(t) modulation + per-tap gain.
    const float cph = s->tap_cos_phi[kt];
    const float sph = s->tap_sin_phi[kt];
    const float rot_i = x_i * cph - x_q * sph;
    const float rot_q = x_i * sph + x_q * cph;
    const float xi = rot_i * g_i - rot_q * g_q;
    const float xq = rot_i * g_q + rot_q * g_i;
    const float gain = s->tap_gain_amp[kt];
    acc_i += gain * xi;
    acc_q += gain * xq;
  }

  // Finish the edge in registers before its only write to the port sum input.
  out_buffer[static_cast<std::size_t>(a) * count + idx] = apply_edge_steps({acc_i, acc_q}, edge_steps, a, idx);
}

__global__ void apply_channel_kernel(
    const DeviceLinkState* __restrict__ states,
    const __grid_constant__ DeviceSourceTable sources,
    const float2* __restrict__ fading_grid,
    DeviceEdgeSteps edge_steps,
    IqSample* __restrict__ out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    const int* __restrict__ active_edges,
    const int* __restrict__ active_src_index)
{
  process_edge(states, sources, fading_grid, edge_steps, out_buffer, n_links, count,
               sample_rate_hz, active_edges, active_src_index, 0, count, count);
}

// K1 uses the same edge calculation and the same time origin as a single
// launch. Skip whole inactive blocks before any shared-memory barriers.
__device__ __forceinline__ void graph_edges(const GraphWindow* w, int first, int length)
{
  const int a = blockIdx.y;
  if (a >= w->active || blockIdx.x * blockDim.x >= length) return;
  if (w->host_staged) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < length) {
      const auto pos = static_cast<std::size_t>(a) * w->count + first + i;
      w->staged[pos] = apply_edge_steps(w->host_staged[pos], w->edges, a, first + i);
    }
    return;
  }
  process_edge(w->states, w->sources, reinterpret_cast<const float2*>(w->fading_grid),
               w->edges, w->staged, w->active, w->count, w->sample_rate, w->active_edges,
               w->active_sources, first, first + length, w->progress.ready);
}

__global__ void graph_channel_kernel(const GraphWindow* w)
{
  graph_edges(w, w->progress.offset, w->progress.length);
}

// One grid for all ready receivers. The z coordinate selects a receiver,
// y an active edge and x its samples. Every branch here is block-uniform.
__global__ void global_channel_kernel(const GraphBatch* batch, int ahead)
{
  const auto* w = batch->windows[blockIdx.z];
  const int round = batch->round + ahead;
  if (!w || round >= w->progress.iterations) return;
  const int first = round * w->limit;
  graph_edges(w, first, min(w->limit, w->progress.ready - first));
}

} // namespace

void* global_channel_entry()
{
  return reinterpret_cast<void*>(global_channel_kernel);
}

void* fading_entry() { return reinterpret_cast<void*>(generate_fading_grid_kernel); }
void* channel_entry() { return reinterpret_cast<void*>(apply_channel_kernel); }

void* graph_channel_entry()
{
  return reinterpret_cast<void*>(graph_channel_kernel);
}

bool build_device_link_state(
    const ModelStep& step,
    const std::vector<std::array<float, kTdlFracFilterTaps>>& host_polyphase,
    const TdlFadingState& host_fading,
    int src_index,
    DeviceLinkState& out)
{
  std::memset(&out, 0, sizeof(out));
  out.src_index = src_index;
  // Default LOS coefficient: 1 + 0j. The caller overwrites it from the model's
  // los_matrix when one is declared.
  out.los_coeff_re = 1.0F;
  out.los_coeff_im = 0.0F;

  // Non-tdl links: caller falls back to the host path. We still zero-init the
  // state so a cudaMemcpy of the array doesn't carry uninitialised bytes.
  // src_index is still set so the pass-through branch can read source_iq.
  if (step.type != ModelStepType::Tdl) {
    out.has_tdl = 0;
    return true;
  }

  const int n_taps = static_cast<int>(step.taps.size());
  if (n_taps < 1 || n_taps > kDeviceMaxTaps) {
    return false;
  }
  for (const auto& tap : step.taps) {
    if (!std::isfinite(tap.delay_samples) || tap.delay_samples < 0 ||
        tap.delay_samples > kMaxProfileDelaySamples) return false;
  }

  out.has_tdl = 1;
  out.n_taps = n_taps;

  for (int k = 0; k < n_taps; ++k) {
    const TapSpec& tap = step.taps[k];
    const double tau_int_d = std::floor(tap.delay_samples);
    out.tap_delay_int[k] = static_cast<int>(tau_int_d);
    out.tap_frac[k] = static_cast<float>(tap.delay_samples - tau_int_d);
    out.tap_gain_amp[k] = static_cast<float>(std::pow(10.0, tap.gain_db / 20.0));
    out.tap_cos_phi[k] = static_cast<float>(std::cos(tap.phase_rad));
    out.tap_sin_phi[k] = static_cast<float>(std::sin(tap.phase_rad));
    out.tap_is_los[k] = tap.is_los ? 1 : 0;

    // Polyphase coefficients from the host-side cache. The host has already
    // computed these via compute_windowed_sinc_taps() in delay.h.
    if (k < static_cast<int>(host_polyphase.size())) {
      for (int i = 0; i < kTdlFracFilterTaps; ++i) {
        out.tap_polyphase[k][i] = host_polyphase[k][i];
      }
    }
  }

  // Fading config
  out.fading_enabled = step.fading_enabled ? 1 : 0;
  out.fading_spectrum = static_cast<int>(step.fading_spectrum);
  out.f_d_max_hz = static_cast<float>(step.fading_f_d_max_hz);
  out.grid_us = static_cast<float>(step.fading_grid_us);

  // Per-tap LOS scalars + sub-ray draws. host_fading was already populated by
  // prepare_tdl_fading_state(); we just copy from it.
  for (int k = 0; k < n_taps; ++k) {
    if (out.tap_is_los[k]) {
      const double K_lin = std::pow(10.0, step.taps[k].los_k_db / 10.0);
      out.tap_los_factor[k] = static_cast<float>(std::sqrt(K_lin / (K_lin + 1.0)));
      out.tap_rayleigh_factor[k] = static_cast<float>(std::sqrt(1.0 / (K_lin + 1.0)));
      // Store the angle, not the precomputed omega -- the kernel recomputes
      // omega_los in double for parity-preserving long-run phase precision.
      out.tap_los_angle_rad[k] = static_cast<float>(step.taps[k].los_angle_rad);
    } else {
      out.tap_los_factor[k] = 0.0F;
      out.tap_rayleigh_factor[k] = 1.0F;
      out.tap_los_angle_rad[k] = 0.0F;
    }

    if (step.fading_enabled && k < static_cast<int>(host_fading.tap_phi_los.size())) {
      out.tap_phi_los[k] = host_fading.tap_phi_los[k];
    }
  }

  return true;
}

void build_device_fading_source(
    const ModelStep& step,
    const TdlFadingState& host_fading,
    DeviceFadingSource& out)
{
  std::memset(&out, 0, sizeof(out));
  if (step.type != ModelStepType::Tdl || !step.fading_enabled) {
    return;
  }
  constexpr double kTwoPiD = 6.28318530717958647692;
  const int n_taps = std::min<int>(kDeviceMaxTaps, static_cast<int>(host_fading.tap_alpha.size()));
  for (int k = 0; k < n_taps; ++k) {
    for (int m = 0; m < kDeviceMaxFadingSubrays; ++m) {
      out.tap_omega_d[k][m] =
          kTwoPiD * step.fading_f_d_max_hz * std::cos(static_cast<double>(host_fading.tap_alpha[k][m]));
      out.tap_phi[k][m] = host_fading.tap_phi[k][m];
    }
  }
}

void refresh_tap0_from_live(DeviceLinkState& s)
{
  if (s.has_tdl == 0 || s.n_taps == 0) {
    // No leading tdl on this edge — tap-0 fields aren't read by the
    // kernel. Nothing to refresh; keep live in sync as a no-op.
    return;
  }
  // tap0_delay_samples is FLOAT in MutableParams (v1-fin-C update — was
  // int, but YAMLs like TR 38.901 TDL-A use fractional delays such as
  // τ=2.5). Split into integer + fractional parts and recompute the
  // 8-tap windowed-sinc polyphase via the same helper apply_tdl_step
  // uses at prepare time, keeping CPU↔CUDA parity intact.
  const double delay   = static_cast<double>(s.live.tap0_delay_samples);
  const double tau_int = std::floor(delay);
  s.tap_delay_int[0] = static_cast<int>(tau_int);
  s.tap_frac[0]      = static_cast<float>(delay - tau_int);
  // Bridge: compute_windowed_sinc_taps takes std::array<float,8>&; the
  // DeviceLinkState's tap_polyphase[K] is a C array. Compute into a temp,
  // then memcpy element-wise.
  std::array<float, kTdlFracFilterTaps> tmp_poly{};
  compute_windowed_sinc_taps(s.tap_frac[0], tmp_poly);
  for (int i = 0; i < kTdlFracFilterTaps; ++i) s.tap_polyphase[0][i] = tmp_poly[i];

  s.tap_gain_amp[0] = static_cast<float>(std::pow(10.0, s.live.tap0_gain_db / 20.0));
  s.tap_cos_phi[0]  = static_cast<float>(std::cos(s.live.tap0_phase_rad));
  s.tap_sin_phi[0]  = static_cast<float>(std::sin(s.live.tap0_phase_rad));

  // LOS Rician factors. Only relevant if tap 0 is configured as an LOS
  // tap in YAML; los_k_db on a non-LOS tap is ignored, matching
  // build_device_link_state's branch.
  if (s.tap_is_los[0]) {
    const double K_lin = std::pow(10.0, s.live.los_k_db / 10.0);
    s.tap_los_factor[0]      = static_cast<float>(std::sqrt(K_lin / (K_lin + 1.0)));
    s.tap_rayleigh_factor[0] = static_cast<float>(std::sqrt(1.0 / (K_lin + 1.0)));
  }
}

void refresh_all_taps_from_live(DeviceLinkState& s, int n_taps, const TapSpec* taps)
{
  // v2.0-F3b: replace ALL per-tap derived fields from a runtime profile.
  // Caller is the snap-and-refresh path in cuda_backend.cu after
  // observing a profile_swap on the link's BrokerLinkControl. Mirrors
  // build_device_link_state's per-tap derivation. Fading sub-config
  // (alpha/phi sub-rays, f_d_max_hz, grid_us) is not touched here —
  // runtime fading-swap is deferred (would require fresh sub-ray draws
  // + a regenerated coarse grid).
  if (s.has_tdl == 0) return;
  if (n_taps <= 0 || n_taps > kDeviceMaxTaps || taps == nullptr) {
    throw std::runtime_error("CUDA profile exceeds device tap capacity");
  }
  for (int k = 0; k < n_taps; ++k) {
    if (!std::isfinite(taps[k].delay_samples) || taps[k].delay_samples < 0 ||
        taps[k].delay_samples > kMaxProfileDelaySamples) {
      throw std::runtime_error("CUDA profile exceeds device delay capacity");
    }
  }
  s.n_taps = n_taps;
  for (int k = 0; k < n_taps; ++k) {
    const TapSpec& t = taps[k];
    const double tau_int = std::floor(t.delay_samples);
    s.tap_delay_int[k] = static_cast<int>(tau_int);
    s.tap_frac[k]      = static_cast<float>(t.delay_samples - tau_int);
    std::array<float, kTdlFracFilterTaps> tmp_poly{};
    compute_windowed_sinc_taps(s.tap_frac[k], tmp_poly);
    for (int i = 0; i < kTdlFracFilterTaps; ++i) s.tap_polyphase[k][i] = tmp_poly[i];
    s.tap_gain_amp[k]  = static_cast<float>(std::pow(10.0, t.gain_db / 20.0));
    s.tap_cos_phi[k]   = static_cast<float>(std::cos(t.phase_rad));
    s.tap_sin_phi[k]   = static_cast<float>(std::sin(t.phase_rad));
    s.tap_is_los[k]    = t.is_los ? 1 : 0;
    s.tap_los_angle_rad[k] = static_cast<float>(t.los_angle_rad);
    if (t.is_los) {
      const double K_lin = std::pow(10.0, t.los_k_db / 10.0);
      s.tap_los_factor[k]      = static_cast<float>(std::sqrt(K_lin / (K_lin + 1.0)));
      s.tap_rayleigh_factor[k] = static_cast<float>(std::sqrt(1.0 / (K_lin + 1.0)));
    } else {
      s.tap_los_factor[k]      = 0.0F;
      s.tap_rayleigh_factor[k] = 1.0F;
    }
  }
  // Zero the unused tail so the kernel's read-from-the-end safety on a
  // shorter profile doesn't read whatever was left from the previous
  // (longer) profile.
  for (int k = n_taps; k < kDeviceMaxTaps; ++k) {
    s.tap_gain_amp[k] = 0.0F;
    s.tap_is_los[k]   = 0;
  }
}

void launch_generate_fading_grid_kernel(
    const DeviceLinkState* states,
    const DeviceFadingSource* fading_sources,
    const DeviceEdgeCorrelation* edge_correlations,
    float* grid,
    const unsigned long long* next_slot_start,
    int n_links,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_edges)
{
  if (n_links <= 0 || count <= 0) {
    return;
  }
  cudaStream_t s = static_cast<cudaStream_t>(stream);
  generate_fading_grid_kernel<<<n_links, kDeviceMaxTaps, 0, s>>>(
      states, fading_sources, edge_correlations, reinterpret_cast<float2*>(grid),
      next_slot_start, n_links, count, sample_rate_hz, active_edges);
}

void launch_apply_channel_kernel_static(
    const DeviceLinkState* states,
    const DeviceSourceTable& sources,
    const float* fading_grid,
    DeviceEdgeSteps edge_steps,
    IqSample* out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_edges,
    const int* active_src_index)
{
  if (n_links <= 0 || count <= 0) {
    return;
  }
  constexpr int kBlockThreads = 256;
  const int blocks_x = (count + kBlockThreads - 1) / kBlockThreads;
  const dim3 grid(blocks_x, n_links, 1);
  const dim3 block(kBlockThreads, 1, 1);
  cudaStream_t s = static_cast<cudaStream_t>(stream);
  apply_channel_kernel<<<grid, block, 0, s>>>(
      states, sources, reinterpret_cast<const float2*>(fading_grid), edge_steps, out_buffer, n_links, count,
      sample_rate_hz, active_edges, active_src_index);
}

} // namespace ocg
