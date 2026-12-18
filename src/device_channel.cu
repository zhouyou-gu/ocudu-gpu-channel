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

// K1 evaluates a sinusoid at the absolute sample time. Keeping the phase
// in turns makes range reduction independent of the window boundaries.
__device__ __forceinline__ float2 phasor(double hz, double time, double phase)
{
  const double turns = fma(hz, time, phase);
  const float angle = static_cast<float>(turns - nearbyint(turns)) * 6.283185307179586f;
  float2 value;
  __sincosf(angle, &value.y, &value.x);
  return value;
}

// One warp covers adjacent samples. Its first lanes each prepare one
// sinusoid at the warp origin. Each lane then evaluates every sinusoid
// at its own sample index without storing or interpolating fading values.
__device__ __forceinline__ float2 jakes(const DeviceFadingSource& source, int tap,
                                        double origin, double period)
{
  static_assert(kDeviceMaxFadingSubrays <= 32);
  const int lane = threadIdx.x % warpSize;
  const int ray = lane < kDeviceMaxFadingSubrays ? lane : 0;
  const double hz = source.frequency[tap][ray];
  const double turns = fma(hz, origin, source.phase[tap][ray]);
  // One turn spans the unsigned 32-bit range. Integer addition wraps
  // phases exactly, even at high Doppler. Reanchor every warp in double.
  constexpr double turn = 0x1p32;
  const unsigned angle = static_cast<unsigned>(__double2ll_rn((turns - nearbyint(turns)) * turn));
  const unsigned step = static_cast<unsigned>(__double2ll_rn(hz * period * turn));
  float2 sum = {};
  #pragma unroll
  for (int m = 0; m < kDeviceMaxFadingSubrays; ++m) {
    const auto a = __shfl_sync(0xffffffff, angle, m);
    const auto b = __shfl_sync(0xffffffff, step, m);
    const int phase = static_cast<int>(a + b * lane);
    float c, s;
    __sincosf(static_cast<float>(phase) * static_cast<float>(6.283185307179586 / turn), &s, &c);
    sum.x += c;
    sum.y += s;
  }
  const float scale = rsqrtf(static_cast<float>(kDeviceMaxFadingSubrays));
  return make_float2(sum.x * scale, sum.y * scale);
}

// Shared source tables remain addressable even if a sibling edge is pruned.
__device__ __forceinline__ float2 sample_fading(DeviceFading fading, int edge, int tap, double origin, double period)
{
  const auto& row = fading.edges[edge];
  const auto* sources = fading.sources + row.source_base;
  if (!row.weight_count) return jakes(sources[row.lane_index], tap, origin, period);
  float2 sum = {};
  for (int c = 0; c < row.weight_count; ++c) {
    const float re = row.weight_re[c], im = row.weight_im[c];
    if (re == 0.f && im == 0.f) continue;
    const auto v = jakes(sources[c], tap, origin, period);
    sum.x += re * v.x - im * v.y;
    sum.y += re * v.y + im * v.x;
  }
  return sum;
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
    DeviceFading fading,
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
  const bool stationary = s->fading_enabled && s->f_d_max_hz == 0.0;
  const bool moving = s->fading_enabled && !stationary;
  // Align the phase origins to absolute IQ indices, including graph slices
  // starting inside a warp. The first warp handles any extra tail group.
  const int lane = threadIdx.x % warpSize;
  const int offset = moving ? (start + first) % warpSize : 0;
  const int base = first + static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x) - offset;
  const double period = moving ? 1.0 / static_cast<double>(sample_rate_hz) : 0.0;
  for (int idx = base; idx - lane < end; idx += gridDim.x * blockDim.x) {
    const bool in_window = idx >= first && idx < end;
    // Every lane participates in the fading shuffles. Only valid lanes read or write IQ.
    const double origin = static_cast<double>(start + idx - lane) * period;
    float acc_i = 0.0f;
    float acc_q = 0.0f;
    for (int kt = 0; kt < n_taps; ++kt) {
      float2 g{};
      if (moving) g = sample_fading(fading, k, kt, origin, period);
      if (!in_window) continue;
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

      if (stationary) {
        const auto weight = fading.edges[k].stationary[kt];
        acc_i += x_i * weight.i - x_q * weight.q;
        acc_q += x_i * weight.q + x_q * weight.i;
        continue;
      }
      const float cph = s->tap_cos_phi[kt], sph = s->tap_sin_phi[kt];
      float xi = x_i * cph - x_q * sph;
      float xq = x_i * sph + x_q * cph;
      if (moving) {
        if (s->tap_is_los[kt]) {
          const auto v = phasor(s->tap_los_hz[kt], static_cast<double>(start + idx) / sample_rate_hz, 0.0);
          const float re = s->los_coeff_re, im = s->los_coeff_im;
          const float lf = s->tap_los_factor[kt], rf = s->tap_rayleigh_factor[kt];
          g.x = lf * (re * v.x - im * v.y) + rf * g.x;
          g.y = lf * (re * v.y + im * v.x) + rf * g.y;
        }
        // Use the same rounded product in the stream and graph kernels.
        // Otherwise their compilers can contract opposite sides of the sum.
        const float re = xi;
        xi = __fmaf_rn(re, g.x, -__fmul_rn(xq, g.y));
        xq = __fmaf_rn(re, g.y, __fmul_rn(xq, g.x));
      }
      acc_i += s->tap_gain_amp[kt] * xi;
      acc_q += s->tap_gain_amp[kt] * xq;
    }

    if (!in_window) continue;
    // Finish the edge in registers before its only write to the port sum input.
    out_buffer[static_cast<std::size_t>(a) * count + idx] = apply_edge_steps({acc_i, acc_q}, edge_steps, a, idx);
  }
}

__global__ void apply_channel_kernel(
    const DeviceLinkState* __restrict__ states,
    const __grid_constant__ DeviceSourceTable sources,
    DeviceFading fading,
    DeviceEdgeSteps edge_steps,
    IqSample* __restrict__ out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    const int* __restrict__ active_edges,
    const int* __restrict__ active_src_index)
{
  const int end = sources.selected_count ? static_cast<int>(*sources.selected_count) : count;
  if (blockIdx.x * blockDim.x >= end + warpSize - 1) return;
  process_edge(states, sources, fading, edge_steps, out_buffer, n_links, count,
               sample_rate_hz, active_edges, active_src_index, 0, end, end);
}

// Allow space for the leading partial warp of an unaligned graph slice.
__device__ __forceinline__ void graph_edges(const GraphWindow* w, int first, int length)
{
  const int a = blockIdx.y;
  if (a >= w->active || blockIdx.x * blockDim.x >= length + warpSize - 1) return;
  if (w->host_staged) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < length) {
      const auto pos = static_cast<std::size_t>(a) * w->count + first + i;
      w->staged[pos] = apply_edge_steps(w->host_staged[pos], w->edges, a, first + i);
    }
    return;
  }
  process_edge(w->states, w->sources, w->fading,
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

void* channel_entry() { return reinterpret_cast<void*>(apply_channel_kernel); }

void* graph_channel_entry()
{
  return reinterpret_cast<void*>(graph_channel_kernel);
}

bool build_device_link_state(
    const ModelStep& step,
    const std::vector<std::array<float, kTdlFracFilterTaps>>& host_polyphase,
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
  out.f_d_max_hz = step.fading_f_d_max_hz;

  for (int k = 0; k < n_taps; ++k) {
    if (out.tap_is_los[k]) {
      const double K_lin = std::pow(10.0, step.taps[k].los_k_db / 10.0);
      out.tap_los_factor[k] = static_cast<float>(std::sqrt(K_lin / (K_lin + 1.0)));
      out.tap_rayleigh_factor[k] = static_cast<float>(std::sqrt(1.0 / (K_lin + 1.0)));
      // Store the angle, not the precomputed omega -- the kernel recomputes
      // omega_los in double for parity-preserving long-run phase precision.
      out.tap_los_hz[k] = out.f_d_max_hz * std::cos(step.taps[k].los_angle_rad);
    } else {
      out.tap_los_factor[k] = 0.0F;
      out.tap_rayleigh_factor[k] = 1.0F;
      out.tap_los_hz[k] = 0.0;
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
      out.frequency[k][m] =
          step.fading_f_d_max_hz * std::cos(static_cast<double>(host_fading.tap_alpha[k][m]));
      out.phase[k][m] = host_fading.tap_phi[k][m] / kTwoPiD;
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
  // (alpha/phi sub-rays, f_d_max_hz) is not touched here —
  // runtime fading-swap is deferred (would require fresh sub-ray draws
  // + a new set of sinusoid parameters).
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
    s.tap_los_hz[k] = s.f_d_max_hz * std::cos(t.los_angle_rad);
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

void launch_apply_channel_kernel(
    const DeviceLinkState* states,
    const DeviceSourceTable& sources,
    DeviceFading fading,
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
      states, sources, fading, edge_steps, out_buffer, n_links, count,
      sample_rate_hz, active_edges, active_src_index);
}

} // namespace ocg
