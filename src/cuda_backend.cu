#include "ocudu_gpu_channel/backend.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/cuda_backend.h"
#include "ocudu_gpu_channel/delay.h"
#include "ocudu_gpu_channel/correlation.h"
#include "ocudu_gpu_channel/device_channel.h"
#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/physical_link.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/prep_executor.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <cmath>
#include <cuda_runtime.h>
#include <curand_kernel.h>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#include <immintrin.h>
#endif
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace ocg {
namespace {

constexpr double kPi = 3.14159265358979323846;
// Minimum host-copy payload (bytes) before dispatching to PrepExecutor so
// small calls (e.g. <= 4 sources at 20 MHz, ~10 us serial) avoid coordination
// overhead altogether.
constexpr std::size_t kMinParallelCopyBytes = 1536 * 1024;
constexpr std::size_t kMinParallelChunkBytes = 256 * 1024;
constexpr std::size_t kMinParallelOutBytes = 1536 * 1024;

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
void copy_to_pinned_avx2(void* dst_void, const void* src_void, std::size_t bytes)
{
  auto* dst = static_cast<unsigned char*>(dst_void);
  const auto* src = static_cast<const unsigned char*>(src_void);
  const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(dst);
  const std::size_t head = (32 - (addr & 31U)) & 31U;
  if (head != 0) {
    std::memcpy(dst, src, head);
    dst += head;
    src += head;
    bytes -= head;
  }
  const std::size_t vec128 = bytes & ~static_cast<std::size_t>(127);
  for (std::size_t i = 0; i != vec128; i += 128) {
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 96));
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i), v0);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 32), v1);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 64), v2);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 96), v3);
  }
  const std::size_t tail = bytes - vec128;
  if (tail != 0) {
    std::memcpy(dst + vec128, src + vec128, tail);
  }
  _mm_sfence();
}
#endif

// Write-only copy into pinned DMA staging memory (`host_source_iq`). On x86-64,
// non-temporal streaming stores (AVX2 256-bit when available, else SSE2 128-bit)
// bypass L1/L2 cache allocation so writing multi-megabyte staging buffers
// neither triggers read-for-ownership DRAM traffic nor leaves dirty cache lines
// across many cores for PCIe H2D DMA to snoop. Bit-exact equivalent of memcpy.
inline void copy_to_pinned(void* dst_void, const void* src_void, std::size_t bytes)
{
#if defined(__x86_64__) || defined(_M_X64)
  if (bytes >= 64 * 1024) {
#if defined(__GNUC__) || defined(__clang__)
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) {
      copy_to_pinned_avx2(dst_void, src_void, bytes);
      return;
    }
#endif
    auto* dst = static_cast<unsigned char*>(dst_void);
    const auto* src = static_cast<const unsigned char*>(src_void);
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(dst);
    const std::size_t head = (16 - (addr & 15U)) & 15U;
    if (head != 0) {
      std::memcpy(dst, src, head);
      dst += head;
      src += head;
      bytes -= head;
    }
    const std::size_t vec64 = bytes & ~static_cast<std::size_t>(63);
    for (std::size_t i = 0; i != vec64; i += 64) {
      const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16));
      const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 32));
      const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 48));
      _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i), v0);
      _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 16), v1);
      _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 32), v2);
      _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 48), v3);
    }
    const std::size_t tail = bytes - vec64;
    if (tail != 0) {
      std::memcpy(dst + vec64, src + vec64, tail);
    }
    _mm_sfence();
    return;
  }
#endif
  std::memcpy(dst_void, src_void, bytes);
}

double compute_signal_power(const IqSample* input, std::size_t sample_count)
{
  if (input == nullptr || sample_count == 0) {
    return 0.0;
  }
  double sum = 0.0;
  for (std::size_t n = 0; n != sample_count; ++n) {
    const double si = input[n].i;
    const double sq = input[n].q;
    sum += si * si + sq * sq;
  }
  return sum / static_cast<double>(sample_count);
}

// One GPU-executable channel step. Field meaning depends on `type`:
//   Scale:    a = amplitude factor.
//   Rotate:   a = start phase (rad), b = per-sample phase increment (rad).
//   AddNoise: a = noise std-dev sigma; seed + counter drive the per-sample RNG.
struct GpuStep {
  int type = 0;
  float a = 0.0F;
  float b = 0.0F;
  unsigned int seed = 0;
  unsigned long long counter = 0;
};

enum GpuStepType {
  Scale = 0,
  Rotate = 1,
  AddNoise = 2
};

GpuStep make_step(int type, float a, float b)
{
  GpuStep step;
  step.type = type;
  step.a = a;
  step.b = b;
  return step;
}

// The model-chain running state for one link or one receiver model: the built
// GPU steps plus the per-step CFO phase and AWGN counters that persist across
// batches. build_steps() operates on this; it owns no device memory.
//
// The chain-leading propagation step (tdl, multi-tap convolution) runs HOST-
// SIDE during staging, not in the per-sample CUDA kernel, because the kernel
// reads only the current sample. `delay_line` carries the previous batch's
// tail across calls; `tdl_polyphase` caches the per-tap windowed-sinc
// coefficient sets. Tap data itself is NOT cached here -- the staging path
// reads `step.taps` live from the owning ModelConfig (single source of truth,
// no duplication between CPU and CUDA backends).
struct LinkModelState {
  std::size_t step_capacity = 0;
  std::vector<GpuStep> host_steps;
  std::vector<double> phase_rad;
  std::vector<unsigned int> noise_seed;          // per-step AWGN RNG seed
  std::vector<unsigned long long> noise_counter; // per-step AWGN sample counter
  // Chain-leading propagation (tdl). Populated when the link's chain leads
  // with a tdl step; otherwise has_tdl is false and stage_link just copies.
  bool has_tdl = false;
  const std::vector<TapSpec>* tdl_taps = nullptr;  // borrowed view into ModelConfig::chain[0].taps
  std::vector<std::array<float, kTdlFracFilterTaps>> tdl_polyphase;
  std::vector<IqSample> delay_line;
  // Per-link fading sub-config state (Phase 1.4). Populated by
  // configure_leading_propagation when the chain-leading tdl step has
  // fading_enabled; stage_link dispatches to apply_tdl_step_fading in that
  // case. The seed is derived from the link key + step index so the CPU and
  // CUDA backends draw the same Jakes sub-ray angles.
  TdlFadingState tdl_fading;
  // The lane's channel state, held by the channel state manager: the values
  // build_steps reads, the lane's index in its link's matrix, and the physical
  // link with its clock and control block. Null for a receiver-model row,
  // which is not a lane.
  LaneChannelState* channel = nullptr;

  // M3.5: this lane's LOS-matrix entry, used by the host fallback. The device
  // path carries its own copy in DeviceLinkState.
  std::complex<float> los_coefficient{1.0F, 0.0F};
  // M3.3: scratch grid for the HOST fallback path (stage_link). The device
  // path gets its grids from generate_fading_grid_kernel instead.
  FadingGrid fallback_grid;
};

void init_model_state(LinkModelState& state, std::size_t steps, const std::string& seed_prefix)
{
  state.step_capacity = steps;
  state.host_steps.assign(steps, GpuStep{});
  state.phase_rad.assign(steps, 0.0);
  state.noise_counter.assign(steps, 0ULL);
  state.noise_seed.assign(steps, 0U);
  for (std::size_t s = 0; s != steps; ++s) {
    // Stable per-step seed: an independent, run-to-run reproducible AWGN stream.
    state.noise_seed[s] =
        static_cast<unsigned int>(std::hash<std::string>{}(seed_prefix + ":awgn:" + std::to_string(s)));
  }
}

// Applies one link's channel-model chain to sample `idx`'s (i,q) in registers.
// Shared by the single-link kernel and the superposition kernel.
__device__ inline void apply_chain(float& i, float& q, const GpuStep* steps, int step_count, std::size_t idx)
{
  for (int step_idx = 0; step_idx != step_count; ++step_idx) {
    const GpuStep step = steps[step_idx];
    if (step.type == Scale) {
      i *= step.a;
      q *= step.a;
    } else if (step.type == AddNoise) {
      // Counter-based Philox RNG: stateless and bit-reproducible regardless of
      // thread scheduling. Each sample gets an independent substream from
      // (seed, counter + idx); `counter` advances by the batch size every call.
      curandStatePhilox4_32_10_t rng;
      curand_init(static_cast<unsigned long long>(step.seed), step.counter + idx, 0ULL, &rng);
      const float2 noise = curand_normal2(&rng);
      i += step.a * noise.x;
      q += step.a * noise.y;
    } else {
      const float phase = step.a + step.b * static_cast<float>(idx);
      float sin_value = 0.0F;
      float cos_value = 0.0F;
      sincosf(phase, &sin_value, &cos_value);
      const float rotated_i = i * cos_value - q * sin_value;
      const float rotated_q = i * sin_value + q * cos_value;
      i = rotated_i;
      q = rotated_q;
    }
  }
}

// Single-link kernel: one GPU thread shapes one output sample. Safe in place
// (input == output): each thread touches only its own index.
__global__ void apply_steps_kernel(const IqSample* input,
                                   IqSample* output,
                                   std::size_t count,
                                   const GpuStep* steps,
                                   int step_count)
{
  const std::size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  if (idx >= count) {
    return;
  }
  float i = input[idx].i;
  float q = input[idx].q;
  apply_chain(i, q, steps, step_count, idx);
  output[idx] = {i, q};
}

// Superposition kernel -- the multi-link interference compute.
// One GPU thread owns one output sample and, for that sample, walks every
// incoming edge: it shapes the edge's input through that edge's own model
// chain and accumulates the result. dst[idx] is the summed received signal
// (desired + interference + crosstalk) for sample idx, before the receiver
// model. `staged` holds the edges' input batches back to back: edge k's
// sample idx is staged[k*count+idx]. `step_meta` packs the per-edge step
// offsets in [0,link_count) and step counts in [link_count,2*link_count).
// Output rows: contiguous (base + r * count) when `ptr[0]` is null, else the
// caller's own rows wherever they live -- zc_direct writes each row of a
// multi-port node into its own RX ring (S15), so they are not adjacent.
constexpr int kMaxDirectRows = 16;
struct OutputRowTable {
  IqSample* base = nullptr;
  IqSample* ptr[kMaxDirectRows] = {};
};

__device__ __host__ inline IqSample* output_row(const OutputRowTable& t, int r, std::size_t count)
{
  return t.ptr[0] != nullptr ? t.ptr[r] : t.base + static_cast<std::size_t>(r) * count;
}

__global__ void superpose_kernel(const __grid_constant__ OutputRowTable dst,
                                 std::size_t count,
                                 int link_count,
                                 int nr,
                                 const int* row_begin,
                                 const IqSample* staged,
                                 const GpuStep* steps,
                                 const int* step_meta)
{
  const std::size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  const int r = static_cast<int>(blockIdx.y);
  if (idx >= count || r >= nr) {
    return;
  }
  // Lanes are grouped by destination row, so row r owns exactly
  // [row_begin[r], row_begin[r+1]). The grouping is built at prepare time by a
  // STABLE sort, which fixes the summation order and with it CPU/CUDA parity.
  float acc_i = 0.0F;
  float acc_q = 0.0F;
  for (int k = row_begin[r]; k != row_begin[r + 1]; ++k) {
    const IqSample sample = staged[static_cast<std::size_t>(k) * count + idx];
    float i = sample.i;
    float q = sample.q;
    apply_chain(i, q, steps + step_meta[k], step_meta[link_count + k], idx);
    acc_i += i;
    acc_q += q;
  }
  output_row(dst, r, count)[idx] = {acc_i, acc_q};
}

void check(cudaError_t status, const char* operation)
{
  if (status != cudaSuccess) {
    throw std::runtime_error(std::string(operation) + " failed: " + cudaGetErrorString(status));
  }
}

double param_or(const ModelStep& step, const std::string& name, double fallback)
{
  auto it = step.params.find(name);
  return it == step.params.end() ? fallback : it->second;
}

// Records the chain-leading propagation step (integer/fractional delay OR tdl
// multi-tap convolution) on the model state. validate_cuda_support() has
// already guaranteed any such step is the chain's first step, so only
// chain.front() can be one. At most one of has_delay / has_tdl ends true.
// `fading_seed` is the lane's seed for chain step 0, derived by the caller
// through physical_link_seed + lane_fading_seed -- the same two functions the
// CPU backend uses, which is what makes a lane's Jakes realisation identical
// on both backends.
void configure_leading_propagation(LinkModelState& state, const ModelConfig& model,
                                    std::uint64_t fading_seed)
{
  state.has_tdl = false;
  state.tdl_taps = nullptr;
  state.tdl_polyphase.clear();
  state.delay_line.clear();
  state.tdl_fading = TdlFadingState{};  // reset to disabled
  if (model.chain.empty()) {
    return;
  }
  const auto& first = model.chain.front();
  if (first.type == ModelStepType::Tdl) {
    state.has_tdl = true;
    state.tdl_taps = &first.taps;  // borrow the live ModelConfig tap list -- not copied
    prepare_tdl_state(first.taps, state.tdl_polyphase, state.delay_line);
    prepare_tdl_fading_state(first, fading_seed, state.tdl_fading);
  }
}

// Stages one link's `count` input samples into `out`, applying the chain-
// leading propagation step (tdl multi-tap convolution) host-side, or a plain
// copy when the link's chain has no leading propagation. The device kernel
// then runs the rest of the chain per-sample.
// `slot_start_samples` is the physical link's clock value for this slot, read
// by the caller (physical_link.h). stage_link neither owns nor advances it.
void stage_link(LinkModelState& state, const IqSample* in, IqSample* out,
                std::size_t count, std::uint64_t sample_rate_hz,
                std::uint64_t slot_start_samples)
{
  if (state.has_tdl) {
    // tdl_taps borrowed from ModelConfig; the staging path is bit-identical
    // to the CPU backend because both call the same apply_tdl_step (no
    // fading) or apply_tdl_step_fading (when the leading tdl has a fading
    // sub-config) from delay.h.
    if (state.tdl_fading.enabled) {
      generate_fading_grid(state.tdl_fading, state.tdl_taps->size(), count, sample_rate_hz,
                           slot_start_samples, state.fallback_grid);
      apply_tdl_step_fading(in, out, count, *state.tdl_taps,
                             state.tdl_polyphase, state.delay_line,
                             state.tdl_fading, sample_rate_hz,
                             slot_start_samples, state.fallback_grid,
                             state.los_coefficient);
    } else {
      apply_tdl_step(in, out, count, *state.tdl_taps, state.tdl_polyphase,
                     state.delay_line);
    }
  } else {
    std::copy(in, in + count, out);
  }
}

// Per-link model state (chain phase / AWGN counter / delay_line ring) held
// alongside the per-destination superposition state. Every incoming edge of
// a destination contributes one of these to the staged buffer.
struct CudaLinkSlot {
  LinkModelState model;
};

// Per-destination-node state for the fused superposition kernel: one pinned
// staging buffer holding every incoming edge's input batch back to back, one
// device accumulator, the flattened model steps, the receiver-model steps,
// and one stream.
struct CudaSuperposeState {
  std::size_t capacity = 0;  // samples per batch
  std::size_t max_links = 0; // incoming edges
  std::size_t max_steps = 0; // longest edge model chain
  IqSample* host_staged = nullptr;
  IqSample* host_output = nullptr;
  IqSample* device_staged = nullptr;
  IqSample* device_output = nullptr;
  GpuStep* device_steps = nullptr;
  int* device_step_meta = nullptr;    // 2*max_links: offsets then counts
  GpuStep* device_rx_steps = nullptr; // receiver-model chains, rows * rx_step_capacity
  // Output rows (Nr) and the row->lane index boundaries the kernel reads.
  std::size_t rows = 1;
  std::vector<int> host_row_begin;   // rows + 1 entries
  int* device_row_begin = nullptr;
  std::size_t rx_step_capacity = 0;
  // Per-(dst_node x incoming edge) device-side link state consumed by
  // apply_channel_kernel. Populated in prepare(); used at serve time
  // whenever sp.use_device_channel is true (every incoming edge has a
  // leading tdl). Mixed nodes fall back to host stage_link.
  DeviceLinkState* device_link_states = nullptr;
  std::vector<DeviceLinkState> host_link_states;
  // D4: paired host (pinned) + device buffers carrying the *raw* (pre-channel)
  // IQ to the GPU when use_device_channel == true. Sized by UNIQUE SOURCE
  // count (num_sources), not by incoming edge count: multiple edges sharing
  // a source read the same slot via DeviceLinkState::src_index. Saves
  // (n_edges - n_sources) * count IQ samples of H2D bandwidth per slot.
  // M2.3: per-edge "where the next slot starts", staged host-side from each
  // edge's physical-link clock and shipped with the slot so
  // update_delay_line_kernel can assign it. Sized by edge count.
  unsigned long long* host_next_slot_start = nullptr;
  unsigned long long* device_next_slot_start = nullptr;
  // M3.3: this slot's Jakes grids for every incoming edge, written by
  // generate_fading_grid_kernel and read by apply_channel_kernel.
  float* device_fading_grid = nullptr;
  // M3.4: one entry per correlated link feeding this node. Empty when nothing
  // is correlated, and the mixing kernel then does not launch at all.
  DeviceCorrelationGroup* device_correlation_groups = nullptr;
  std::size_t n_correlation_groups = 0;
  // M4.4: host mirror plus the link each group belongs to, so a runtime swap
  // can rewrite ONE group and upload just that one.
  std::vector<DeviceCorrelationGroup> host_correlation_groups;
  // The link each group belongs to, by pointer: a lane key is not the link key
  // (it carries the matrix suffix), and string-matching one against the other
  // is exactly the kind of spelling dependence M2 and M4.2 removed.
  std::vector<PhysicalLinkRuntime*> correlation_group_owner;
  std::size_t num_sources = 0;
  // Per-edge mapping built at prepare time: for each unique source slot s in
  // [0, num_sources), source_first_edge[s] is the index k of the FIRST edge
  // (in the broker's incoming order) that consumes that source. Used at
  // serve time to pack the source's IQ exactly once.
  std::vector<int> source_first_edge;
  IqSample* host_source_iq = nullptr;
  IqSample* device_source_iq = nullptr;
  // Zero-copy (runtime.cuda_host_memory): host_source_iq, host_next_slot_start
  // and host_output are mapped, and their device_* twins are the GPU's view of
  // the SAME memory, not separate allocations -- free_superpose_state must not
  // cudaFree them. device_staged stays a real device buffer, because the
  // device-channel path uses it as GPU-only scratch; the host-stage path reads
  // host_staged through mapped_staged instead.
  //
  // Which buffers are zero-copy (Z4 splits them to measure each part):
  //   zc_in:     source_iq, next_slot_start, staged (kernel inputs)
  //   zc_out:    output (kernel result)
  //   zc_meta:   steps, step_meta, rx_steps (per-slot chain metadata); the
  //              mapped_host_* arrays are their CPU side
  //   zc_direct: with zc_out and one output row, the kernels write the
  //              CALLER's row directly (needs pageable memory access), so the
  //              host_output -> caller copy disappears too. Since S15 this
  //              covers nodes with up to kMaxDirectRows rows
  //              (OCG_ZC_MULTIROW_DIRECT=0 restores the one-row limit).
  bool zc_in = false;
  bool zc_out = false;
  bool zc_meta = false;
  bool zc_direct = false;
  // zc_direct_in (Z8): the channel kernels read each source straight from the
  // caller's input span (DeviceSourceTable direct layout), so the host no
  // longer packs host_source_iq. Device-channel path only, and only while the
  // node's source count fits the table.
  bool zc_direct_in = false;
  IqSample* mapped_staged = nullptr;
  GpuStep* mapped_host_steps = nullptr;
  int* mapped_host_step_meta = nullptr;
  GpuStep* mapped_host_rx_steps = nullptr;
  // Dispatch gate: true when every incoming edge of this destination has a
  // leading tdl step (with or without fading -- the device fading kernel
  // landed in D3 and handles both branches internally). True path:
  //   raw IQ -> host_source_iq -> H2D -> apply_channel_kernel ->
  //   device_staged -> superpose_kernel
  // False path: host-side stage_link writes device_staged via host_staged.
  // Test observability: surfaced through ProcessorTimings.used_device_channel.
  bool use_device_channel = false;
  cudaStream_t stream = nullptr;
  cudaEvent_t h2d_start = nullptr;
  cudaEvent_t h2d_done = nullptr;
  cudaEvent_t kernel_done = nullptr;
  cudaEvent_t d2h_done = nullptr;
  // Receiver-model state, one per output ROW. Sibling rows must not share the
  // receiver chain's CFO phase and AWGN counters.
  //
  // deque, not vector: LinkModelState holds a BrokerLinkControl with a
  // non-movable atomic, so a growing vector could not relocate its elements.
  std::deque<LinkModelState> rx_models;
  // The values the receiver-model chain reads: the configured ones, loaded at
  // prepare. The receiver model is the node's, so its rows share them.
  MutableParams rx_values;
  std::vector<GpuStep> host_steps;
  std::vector<int> host_step_meta;
  // Interference pruning compaction tables (allocated only when
  // runtime.prune_threshold_db is set).
  std::vector<int> host_active_edges;
  std::vector<int> host_active_src_index;
  std::vector<int> host_active_source_first_edge;
  std::vector<int> host_active_row_begin;
  std::vector<int> host_active_group_indices;
  int* device_active_edges = nullptr;
  int* device_active_src_index = nullptr;
  int* device_active_row_begin = nullptr;
  int* device_active_group_indices = nullptr;
  bool active_layout_dirty = true;
  // Precomputed per-source SNR-AWGN flags and reusable per-call scratch so
  // host preparation performs zero per-slot heap allocations.
  std::vector<bool> source_needs_snr_power;
  bool any_source_needs_snr_power = false;
  std::vector<const IqSample*> host_source_ptrs;
  std::vector<double> host_source_power;
  std::vector<int> host_edge_step_offsets;
  std::vector<LinkModelState*> host_edge_models;
};

// A GPU ring: the samples of `host` at the same positions in GPU memory, with
// the CUDA stream its copies run on. See ChannelProcessor::register_gpu_ring().
struct GpuRing {
  const IqSample* host = nullptr;
  std::size_t capacity = 0;
  IqSample* device = nullptr;
  cudaStream_t stream = nullptr;
};

void free_superpose_state(CudaSuperposeState& state)
{
  // v3 follow-on: CudaSuperposeState contains LinkModelState (rx_model)
  // which carries a non-movable atomic via BrokerLinkControl, so the
  // implicit operator= is deleted. Null each pointer inline after
  // freeing so a re-entrant call (re-prepare / dtor) doesn't
  // double-free. Vectors clear themselves; the rx_model is reset by
  // the next init_model_state call when prepare re-fires.
  if (state.device_active_group_indices != nullptr) { cudaFree(state.device_active_group_indices); state.device_active_group_indices = nullptr; }
  if (state.device_active_row_begin != nullptr) { cudaFree(state.device_active_row_begin); state.device_active_row_begin = nullptr; }
  if (state.device_active_src_index != nullptr) { cudaFree(state.device_active_src_index); state.device_active_src_index = nullptr; }
  if (state.device_active_edges != nullptr) { cudaFree(state.device_active_edges); state.device_active_edges = nullptr; }
  state.host_active_edges.clear();
  state.host_active_src_index.clear();
  state.host_active_source_first_edge.clear();
  state.host_active_row_begin.clear();
  state.host_active_group_indices.clear();
  state.active_layout_dirty = true;
  if (state.d2h_done != nullptr)       { cudaEventDestroy(state.d2h_done);       state.d2h_done = nullptr; }
  if (state.kernel_done != nullptr)    { cudaEventDestroy(state.kernel_done);    state.kernel_done = nullptr; }
  if (state.h2d_done != nullptr)       { cudaEventDestroy(state.h2d_done);       state.h2d_done = nullptr; }
  if (state.h2d_start != nullptr)      { cudaEventDestroy(state.h2d_start);      state.h2d_start = nullptr; }
  if (state.stream != nullptr)         { cudaStreamDestroy(state.stream);        state.stream = nullptr; }
  if (state.device_correlation_groups != nullptr) { cudaFree(state.device_correlation_groups); state.device_correlation_groups = nullptr; }
  if (state.device_fading_grid != nullptr)     { cudaFree(state.device_fading_grid);         state.device_fading_grid = nullptr; }
  // Zero-copy aliases point into the mapped host buffers freed below.
  if (state.zc_in) {
    state.device_next_slot_start = nullptr;
    state.device_source_iq = nullptr;
  }
  if (state.zc_out) {
    state.device_output = nullptr;
  }
  if (state.zc_meta) {
    state.device_steps = nullptr;
    state.device_step_meta = nullptr;
    state.device_rx_steps = nullptr;
  }
  state.mapped_staged = nullptr;
  if (state.mapped_host_steps != nullptr)     { cudaFreeHost(state.mapped_host_steps);     state.mapped_host_steps = nullptr; }
  if (state.mapped_host_step_meta != nullptr) { cudaFreeHost(state.mapped_host_step_meta); state.mapped_host_step_meta = nullptr; }
  if (state.mapped_host_rx_steps != nullptr)  { cudaFreeHost(state.mapped_host_rx_steps);  state.mapped_host_rx_steps = nullptr; }
  if (state.device_next_slot_start != nullptr) { cudaFree(state.device_next_slot_start);     state.device_next_slot_start = nullptr; }
  if (state.host_next_slot_start != nullptr)   { cudaFreeHost(state.host_next_slot_start);    state.host_next_slot_start = nullptr; }
  if (state.device_source_iq != nullptr)   { cudaFree(state.device_source_iq);    state.device_source_iq = nullptr; }
  if (state.host_source_iq != nullptr)     { cudaFreeHost(state.host_source_iq);  state.host_source_iq = nullptr; }
  if (state.device_link_states != nullptr) { cudaFree(state.device_link_states);  state.device_link_states = nullptr; }
  if (state.device_rx_steps != nullptr)    { cudaFree(state.device_rx_steps);     state.device_rx_steps = nullptr; }
  if (state.device_row_begin != nullptr)   { cudaFree(state.device_row_begin);    state.device_row_begin = nullptr; }
  state.rx_models.clear();
  if (state.device_step_meta != nullptr)   { cudaFree(state.device_step_meta);    state.device_step_meta = nullptr; }
  if (state.device_steps != nullptr)       { cudaFree(state.device_steps);        state.device_steps = nullptr; }
  if (state.device_output != nullptr)      { cudaFree(state.device_output);       state.device_output = nullptr; }
  if (state.device_staged != nullptr)      { cudaFree(state.device_staged);       state.device_staged = nullptr; }
  if (state.host_output != nullptr)        { cudaFreeHost(state.host_output);     state.host_output = nullptr; }
  if (state.host_staged != nullptr)        { cudaFreeHost(state.host_staged);     state.host_staged = nullptr; }
  state.capacity = 0;
  state.max_links = 0;
  state.max_steps = 0;
  state.num_sources = 0;
  state.n_correlation_groups = 0;
  state.host_correlation_groups.clear();
  state.host_correlation_groups.shrink_to_fit();
  state.correlation_group_owner.clear();
  state.correlation_group_owner.shrink_to_fit();
  state.use_device_channel = false;
  state.zc_in = false;
  state.zc_out = false;
  state.zc_meta = false;
  state.zc_direct = false;
  state.zc_direct_in = false;
  state.host_link_states.clear();
  state.host_link_states.shrink_to_fit();
  state.source_first_edge.clear();
  state.source_first_edge.shrink_to_fit();
  state.host_steps.clear();
  state.host_steps.shrink_to_fit();
  state.host_step_meta.clear();
  state.host_step_meta.shrink_to_fit();
}

// Resolves runtime.cuda_host_memory against the device. Auto picks zero-copy
// only on an integrated GPU; an explicit zero_copy is honoured on any device
// that can map host memory, so the discrete cost can be measured too.
struct ZeroCopyParts {
  bool in = false;
  bool out = false;
  bool meta = false;
  bool direct = false;
  bool direct_in = false;
};

bool resolve_zero_copy(CudaHostMemory mode, int device)
{
  if (mode == CudaHostMemory::Copy) {
    return false;
  }
  int integrated = 0;
  int can_map = 0;
  check(cudaDeviceGetAttribute(&integrated, cudaDevAttrIntegrated, device), "cudaDeviceGetAttribute integrated");
  check(cudaDeviceGetAttribute(&can_map, cudaDevAttrCanMapHostMemory, device),
        "cudaDeviceGetAttribute canMapHostMemory");
  if (mode == CudaHostMemory::Auto) {
    return integrated != 0 && can_map != 0;
  }
  if (can_map == 0) {
    throw std::runtime_error("runtime.cuda_host_memory=zero_copy but device " + std::to_string(device) +
                             " cannot map host memory");
  }
  return true;
}

// Allocates a pinned host buffer and the pointer the GPU uses for it. In copy
// mode the GPU side is its own cudaMalloc; in zero-copy mode the host buffer
// is mapped and the GPU pointer aliases it.
// Which buffers go zero-copy once cuda_host_memory resolved to it. The default
// is Z4's measured winner on GB10: inputs and output mapped, output written
// straight into the caller's row where the device can access pageable memory,
// and the step metadata left on the copy path -- every thread re-reads it, and
// reading it from mapped memory cost more kernel time than the ~2 us H2D it
// saves. OCG_ZC_PARTS=in,out,meta,direct overrides this for measurement only.
ZeroCopyParts resolve_zero_copy_parts(bool zero_copy, int device)
{
  ZeroCopyParts parts;
  if (!zero_copy) {
    return parts;
  }
  const char* env = std::getenv("OCG_ZC_PARTS");
  if (env == nullptr) {
    int pageable = 0;
    check(cudaDeviceGetAttribute(&pageable, cudaDevAttrPageableMemoryAccess, device),
          "cudaDeviceGetAttribute pageableMemoryAccess");
    parts.in = true;
    parts.out = true;
    parts.direct = pageable != 0;
    parts.direct_in = pageable != 0;
    return parts;
  }
  const std::string list = env;
  const auto has = [&](const char* part) {
    return ("," + list + ",").find("," + std::string(part) + ",") != std::string::npos;
  };
  parts.in = has("in");
  parts.out = has("out");
  parts.meta = has("meta");
  parts.direct = has("direct");
  parts.direct_in = has("direct_in");
  if (parts.direct_in) {
    int pageable = 0;
    check(cudaDeviceGetAttribute(&pageable, cudaDevAttrPageableMemoryAccess, device),
          "cudaDeviceGetAttribute pageableMemoryAccess");
    if (pageable == 0) {
      throw std::runtime_error("OCG_ZC_PARTS=direct_in needs pageable memory access");
    }
  }
  if (parts.direct) {
    int pageable = 0;
    check(cudaDeviceGetAttribute(&pageable, cudaDevAttrPageableMemoryAccess, device),
          "cudaDeviceGetAttribute pageableMemoryAccess");
    if (pageable == 0 || !parts.out) {
      throw std::runtime_error("OCG_ZC_PARTS=direct needs `out` and pageable memory access");
    }
  }
  return parts;
}

template <typename T>
void alloc_host_device_pair(bool zero_copy, T** host, T** device, std::size_t bytes, const std::string& what)
{
  check(cudaHostAlloc(reinterpret_cast<void**>(host), bytes, zero_copy ? cudaHostAllocMapped : cudaHostAllocDefault),
        ("cudaHostAlloc " + what).c_str());
  if (zero_copy) {
    check(cudaHostGetDevicePointer(reinterpret_cast<void**>(device), *host, 0),
          ("cudaHostGetDevicePointer " + what).c_str());
  } else {
    check(cudaMalloc(reinterpret_cast<void**>(device), bytes), ("cudaMalloc " + what).c_str());
  }
}

class CudaChannelProcessor final : public ChannelProcessor {
public:
  CudaChannelProcessor(int device, ChannelStateManager& channel_state)
      : ChannelProcessor(channel_state), device_(device)
  {
    check(cudaSetDevice(device_), "cudaSetDevice");
  }

  ~CudaChannelProcessor() override
  {
    for (auto& [_, sp] : superpose_states_) {
      free_superpose_state(sp);
    }
    release_gpu_rings();
  }

  void release_gpu_rings() override
  {
    for (auto& ring : gpu_rings_) {
      cudaStreamSynchronize(ring.stream);
      cudaStreamDestroy(ring.stream);
      cudaFree(ring.device);
      cudaHostUnregister(const_cast<IqSample*>(ring.host));
    }
    gpu_rings_.clear();
  }

  void register_gpu_ring(std::span<const IqSample> storage) override
  {
    // With mapped host memory the kernels already read the caller's samples in
    // place; a GPU ring would be a second mechanism for the same input.
    if (zc_parts_.in) {
      throw std::runtime_error("runtime.cuda_gpu_ring needs copied host memory (runtime.cuda_host_memory: copy)");
    }
    // A node on the host staging path shapes its input on the CPU and reads
    // nothing from a GPU ring.
    for (const auto& [node, sp] : superpose_states_) {
      if (!sp.use_device_channel) {
        throw std::runtime_error("runtime.cuda_gpu_ring needs every node on the GPU channel path; node " + node +
                                 " uses host staging");
      }
    }
    GpuRing ring;
    ring.host = storage.data();
    ring.capacity = storage.size();
    // Pinned, so a copy to the GPU ring reads the storage in place.
    check(cudaHostRegister(const_cast<IqSample*>(ring.host), storage.size_bytes(), cudaHostRegisterDefault),
          "cudaHostRegister gpu ring");
    check(cudaMalloc(reinterpret_cast<void**>(&ring.device), storage.size_bytes()), "cudaMalloc gpu ring");
    check(cudaStreamCreateWithFlags(&ring.stream, cudaStreamNonBlocking), "cudaStreamCreateWithFlags gpu ring");
    // Kept in address order for gpu_ring_of().
    gpu_rings_.insert(std::upper_bound(gpu_rings_.begin(), gpu_rings_.end(), ring.host, gpu_ring_after), ring);
  }

  void copy_to_gpu_ring(std::span<const IqSample> samples) override
  {
    const GpuRing& ring = gpu_ring_of(samples.data(), samples.size());
    check(cudaMemcpyAsync(ring.device + (samples.data() - ring.host), samples.data(), samples.size_bytes(),
                          cudaMemcpyHostToDevice, ring.stream),
          "cudaMemcpyAsync gpu ring H2D");
    // The samples count as copied only when they are in GPU memory.
    check(cudaStreamSynchronize(ring.stream), "cudaStreamSynchronize gpu ring");
  }

  void prepare(const TopologyConfig& config) override
  {
    check(cudaSetDevice(config.runtime.gpu_device), "cudaSetDevice");
    device_ = config.runtime.gpu_device;
    if (config.runtime.cuda_prep_threads == 0) {
      throw std::invalid_argument("runtime.cuda_prep_threads must be greater than zero");
    }
    prep_executor_ = config.runtime.cuda_prep_threads > 1
                         ? std::make_unique<PrepExecutor>(config.runtime.cuda_prep_threads)
                         : nullptr;
    zc_parts_ = resolve_zero_copy_parts(resolve_zero_copy(config.runtime.cuda_host_memory, device_), device_);
    stream_priority_ = config.runtime.cuda_stream_priority;
    channel_state_.configure_pruning(config.runtime.prune_threshold_db,
                                     config.runtime.prune_hysteresis_db,
                                     config.runtime.prune_fold_to_awgn);
    {
      const char* multirow = std::getenv("OCG_ZC_MULTIROW_DIRECT");
      zc_multirow_direct_ = multirow == nullptr || std::string(multirow) != "0";
    }

    // Same resolved lane table the broker serves from, so a lane key can never
    // be missing when process_superposition looks it up.
    const ResolvedTopology resolved = resolve_topology(config);
    std::unordered_map<std::string, const ResolvedNode*> node_by_id;
    for (const auto& node : resolved.nodes) {
      node_by_id.emplace(node.id, &node);
      channel_state_.register_node(node.id);
    }

    // Per-lane model state (chain phase / AWGN counter / delay_line). One slot
    // per lane, looked up by the lane key when packing the staged buffer.
    for (const auto& lane : resolved.lanes) {
      const auto* model = find_model(config, lane.model_id);
      auto dst_it = node_by_id.find(lane.dst_node);
      if (model == nullptr || dst_it == node_by_id.end()) {
        continue;
      }
      const ResolvedNode& destination_node = *dst_it->second;
      auto& slot = link_slots_[lane.key];
      // Time, grids, control and the values the chain reads are channel state:
      // the channel state manager holds them, one runtime per physical link,
      // and sibling lanes borrow it rather than each keeping a copy.
      slot.model.channel = &channel_state_.register_lane(
          lane.key, lane.physical_link_key, lane.rx_port * lane.nt + lane.tx_port,
          lane.nt * lane.nr);
      init_model_state(slot.model, model->chain.size(), lane.key);
      // The leading tdl is chain step 0 by construction (validate_cuda_support
      // rejects a non-leading one), so the lane's step-0 seed is the one this
      // backend needs.
      configure_leading_propagation(
          slot.model, *model,
          lane_fading_seed(physical_link_seed(lane.physical_link_key),
                           lane.rx_port, lane.tx_port, /*step_index=*/0));
      // The values the chain reads start from the configuration. The lane's
      // own model is a clone that no longer declares a fixed matrix, so the
      // link's model is asked.
      const auto* link_model = lane.link_index < config.links.size()
          ? find_model(config, config.links[lane.link_index].model)
          : nullptr;
      ChannelStateManager::load_lane(
          *slot.model.channel,
          populate_mutable_params_from_yaml(*model, /*reference_power=*/0.0,
                                            destination_node.sample_rate_hz),
          *model, lane.rx_port, link_model != nullptr && link_model->fixed_mimo_declared);
      PhysicalLinkRuntime& link = *slot.model.channel->link;
      // A tap profile can take effect only on a chain that starts with a tdl
      // step. The channel state manager checks a request against this.
      link.control.chain_has_leading_tdl =
          !model->chain.empty() && model->chain.front().type == ModelStepType::Tdl;
      link.control.fading_taps_hint =
          link.control.chain_has_leading_tdl && model->chain.front().fading_enabled
              ? static_cast<int>(model->chain.front().taps.size())
              : 0;

      // v2.2 follow-on: per-link hints for the control plane's
      // warmup-cap check. delay_line.size() is set by
      // configure_leading_propagation when has_leading_tdl is true.
      if (link.control.chain_has_leading_tdl) {
        link.control.dl_size_samples_hint = static_cast<int>(slot.model.delay_line.size());
      }
      // M4.4: dimensions the control thread validates a swap against.
      link.control.nt_hint = lane.nt;
      link.control.nr_hint = lane.nr;
      link.control.correlation_declared = model->spatial_correlation.declared;
      link.control.slot_count_hint =
          static_cast<int>(resolve_batch_samples(config.runtime, destination_node.sample_rate_hz));
    }

    // Per-destination superposition state: one entry per radio node that is the
    // target of at least one lane. Keyed by NODE id, which is what the broker
    // passes as dst_key.
    for (const auto& node : resolved.nodes) {
      std::size_t incoming = 0;
      std::size_t max_steps = 0;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != node.id) {
          continue;
        }
        const auto* model = find_model(config, lane.model_id);
        if (model == nullptr) {
          continue;
        }
        ++incoming;
        max_steps = std::max(max_steps, model->chain.size());
      }
      if (incoming == 0) {
        continue;
      }
      const std::size_t capacity = resolve_batch_samples(config.runtime, node.sample_rate_hz);
      // Exception safety: if any of the ~12 sequential cudaHostAlloc /
      // cudaMalloc / cudaStreamCreate / cudaEventCreate / cudaMemcpy calls
      // below throws (via check()), the partially-allocated sp leaks until
      // the processor destructs. Catch + free + erase here so a thrown
      // prepare() leaves either a fully-built entry or no entry at all --
      // re-prepare from scratch stays well-defined, and a leaked processor
      // (caller forgets to destruct on failure) doesn't leak GPU memory.
      try {
      auto& sp = superpose_states_[node.id];
      free_superpose_state(sp);
      sp.capacity = capacity;
      sp.max_links = incoming;
      sp.rows = std::max<std::size_t>(1, node.rx_ports.size());
      sp.max_steps = std::max<std::size_t>(1, max_steps);
      sp.host_steps.assign(incoming * sp.max_steps, GpuStep{});
      sp.host_step_meta.assign(2 * incoming, 0);

      const std::size_t staged_bytes = incoming * capacity * sizeof(IqSample);
      // One row of output per RX port.
      const std::size_t out_bytes = sp.rows * capacity * sizeof(IqSample);
      sp.zc_in = zc_parts_.in;
      sp.zc_out = zc_parts_.out;
      sp.zc_meta = zc_parts_.meta;
      sp.zc_direct = zc_parts_.direct &&
                     (sp.rows == 1 || (zc_multirow_direct_ && sp.rows <= static_cast<std::size_t>(kMaxDirectRows)));
      sp.zc_direct_in = zc_parts_.direct_in;
      check(cudaHostAlloc(reinterpret_cast<void**>(&sp.host_staged), staged_bytes,
                          sp.zc_in ? cudaHostAllocMapped : cudaHostAllocDefault),
            "cudaHostAlloc superpose staged");
      if (sp.zc_in) {
        check(cudaHostGetDevicePointer(reinterpret_cast<void**>(&sp.mapped_staged), sp.host_staged, 0),
              "cudaHostGetDevicePointer superpose staged");
      }
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_staged), staged_bytes), "cudaMalloc superpose staged");
      alloc_host_device_pair(sp.zc_out, &sp.host_output, &sp.device_output, out_bytes, "superpose output");
      if (sp.zc_meta) {
        alloc_host_device_pair(true, &sp.mapped_host_steps, &sp.device_steps,
                               incoming * sp.max_steps * sizeof(GpuStep), "superpose steps");
        alloc_host_device_pair(true, &sp.mapped_host_step_meta, &sp.device_step_meta, 2 * incoming * sizeof(int),
                               "superpose step meta");
      } else {
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_steps), incoming * sp.max_steps * sizeof(GpuStep)),
              "cudaMalloc superpose steps");
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_step_meta), 2 * incoming * sizeof(int)),
              "cudaMalloc superpose step meta");
      }
      if (stream_priority_ == CudaStreamPriority::Default) {
        check(cudaStreamCreateWithFlags(&sp.stream, cudaStreamNonBlocking), "cudaStreamCreateWithFlags superpose");
      } else {
        // High = the greatest (numerically lowest) priority the device offers,
        // Low = the least. Within one context (MPS clients share one) pending
        // work on a higher-priority stream is scheduled ahead of lower ones at
        // block granularity; across contexts the GPU still time-slices.
        int least = 0, greatest = 0;
        check(cudaDeviceGetStreamPriorityRange(&least, &greatest), "cudaDeviceGetStreamPriorityRange");
        const int priority = stream_priority_ == CudaStreamPriority::High ? greatest : least;
        check(cudaStreamCreateWithPriority(&sp.stream, cudaStreamNonBlocking, priority),
              "cudaStreamCreateWithPriority superpose");
        int effective = 0;
        check(cudaStreamGetPriority(sp.stream, &effective), "cudaStreamGetPriority superpose");
        std::cout << "event=cuda_stream_priority node=" << node.id
                  << " requested=" << to_string(stream_priority_)
                  << " effective=" << effective << " range_least=" << least
                  << " range_greatest=" << greatest << "\n";
      }
      check(cudaEventCreate(&sp.h2d_start), "cudaEventCreate superpose h2d_start");
      check(cudaEventCreate(&sp.h2d_done), "cudaEventCreate superpose h2d_done");
      check(cudaEventCreate(&sp.kernel_done), "cudaEventCreate superpose kernel_done");
      check(cudaEventCreate(&sp.d2h_done), "cudaEventCreate superpose d2h_done");

      // Row boundaries. The resolved lane table is already stable-sorted by
      // (destination node, rx_port), so walking this node's lanes in order
      // yields contiguous rows and the boundaries fall out of a counting pass.
      sp.host_row_begin.assign(sp.rows + 1, 0);
      {
        std::vector<int> per_row(sp.rows, 0);
        for (const auto& lane : resolved.lanes) {
          if (lane.dst_node != node.id) continue;
          if (find_model(config, lane.model_id) == nullptr) continue;
          if (lane.rx_port < 0 || static_cast<std::size_t>(lane.rx_port) >= sp.rows) {
            throw std::runtime_error("lane rx_port is outside the node's RX ports: " + lane.key);
          }
          ++per_row[static_cast<std::size_t>(lane.rx_port)];
        }
        for (std::size_t r = 0; r != sp.rows; ++r) {
          sp.host_row_begin[r + 1] = sp.host_row_begin[r] + per_row[r];
        }
      }
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_row_begin),
                       (sp.rows + 1) * sizeof(int)),
            "cudaMalloc superpose row_begin");
      check(cudaMemcpyAsync(sp.device_row_begin, sp.host_row_begin.data(),
                            (sp.rows + 1) * sizeof(int), cudaMemcpyHostToDevice, sp.stream),
            "cudaMemcpyAsync superpose row_begin H2D");

      // Optional receiver model (a thermal-noise floor) applied after the sum.
      // One state here, which is correct while Nr = 1 -- and Nr > 1 is still
      // rejected in process_superposition until M1.6 gives the kernel rows.
      // M1.6 grows this to one state per row, keyed by rx_state_key().
      const auto* rx = node.rx_model.empty() ? nullptr : find_model(config, node.rx_model);
      if (rx != nullptr) {
        sp.rx_step_capacity = std::max<std::size_t>(1, rx->chain.size());
        // The values the receiver chain reads are its configured ones. No
        // channel update can name a receiver model, so they never change.
        sp.rx_values = populate_mutable_params_from_yaml(*rx, /*reference_power=*/0.0,
                                                         node.sample_rate_hz);
        sp.rx_models.clear();
        const int nr = static_cast<int>(sp.rows);
        for (std::size_t r = 0; r != sp.rows; ++r) {
          init_model_state(sp.rx_models.emplace_back(), rx->chain.size(),
                           rx_state_key(node.id, static_cast<int>(r), nr));
        }
        if (sp.zc_meta) {
          alloc_host_device_pair(true, &sp.mapped_host_rx_steps, &sp.device_rx_steps,
                                 sp.rows * sp.rx_step_capacity * sizeof(GpuStep), "superpose rx steps");
        } else {
          check(cudaMalloc(reinterpret_cast<void**>(&sp.device_rx_steps),
                           sp.rows * sp.rx_step_capacity * sizeof(GpuStep)),
                "cudaMalloc superpose rx steps");
        }
      }

      // Build one DeviceLinkState per incoming edge of this destination,
      // in the same YAML-order the broker uses when it builds its
      // `incoming` filter (src/broker.cpp). Consumed by the per-serve
      // apply_channel_kernel + update_delay_line_kernel dispatch below.
      sp.host_link_states.assign(incoming, DeviceLinkState{});
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_link_states),
                       incoming * sizeof(DeviceLinkState)),
            "cudaMalloc superpose device_link_states");

      // D4: build the per-source dedup map. Walk incoming edges in broker
      // order, assigning each unique source a contiguous src_index. Edges
      // sharing a source share an index — kernel reads source_iq once per
      // source instead of once per edge.
      //
      // The dedup key is the source DEVICE (transport port), not the source
      // node: two lanes off the same radio but different tx_ports carry
      // different IQ, so keying on the node would make them share one staged
      // buffer and silently feed every lane the port-0 signal.
      std::unordered_map<std::string, int> src_to_index;
      sp.source_first_edge.clear();
      std::vector<int> per_edge_src_index;
      per_edge_src_index.reserve(incoming);
      // M3.4: which link each edge belongs to and where it sits in that link's
      // matrix, recorded in the same walk so the correlation groups below are
      // built from the resolver's lane view rather than a second derivation.
      std::vector<const LaneConfig*> per_edge_lane;
      per_edge_lane.reserve(incoming);
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != node.id) continue;
        const auto* model = find_model(config, lane.model_id);
        if (model == nullptr) continue;
        auto ls_it = link_slots_.find(lane.key);
        if (ls_it == link_slots_.end()) continue;
        per_edge_lane.push_back(&lane);
        auto [it, inserted] = src_to_index.try_emplace(
            lane.src_device, static_cast<int>(sp.source_first_edge.size()));
        if (inserted) {
          sp.source_first_edge.push_back(static_cast<int>(per_edge_src_index.size()));
        }
        per_edge_src_index.push_back(it->second);
      }
      sp.num_sources = sp.source_first_edge.size();
      sp.source_needs_snr_power.assign(sp.num_sources, false);
      sp.any_source_needs_snr_power = false;
      sp.host_source_ptrs.assign(sp.num_sources, nullptr);
      sp.host_source_power.assign(sp.num_sources, 0.0);
      sp.host_edge_step_offsets.assign(incoming, 0);
      sp.host_edge_models.assign(incoming, nullptr);
      {
        std::size_t edge_i = 0;
        for (const auto& lane : resolved.lanes) {
          if (lane.dst_node != node.id) continue;
          const auto* model = find_model(config, lane.model_id);
          if (model == nullptr) continue;
          if (link_slots_.find(lane.key) == link_slots_.end()) continue;
          const bool needs_snr = std::any_of(
              model->chain.begin(), model->chain.end(), [](const ModelStep& step) {
                return step.type == ModelStepType::Awgn &&
                       param_or(step, "noise_power", -1.0) < 0.0;
              });
          if (needs_snr) {
            sp.source_needs_snr_power[static_cast<std::size_t>(per_edge_src_index[edge_i])] = true;
            sp.any_source_needs_snr_power = true;
          }
          ++edge_i;
        }
      }
      const std::size_t source_bytes = sp.num_sources * capacity * sizeof(IqSample);

      // Paired pinned-host + device buffers for the raw-IQ-into-channel-kernel
      // path. Sized by UNIQUE source count (D4), not by edge count.
      alloc_host_device_pair(sp.zc_in, &sp.host_source_iq, &sp.device_source_iq, source_bytes,
                             "superpose source_iq");
      // M2.3: one slot-start value per incoming edge.
      const std::size_t slot_start_bytes = incoming * sizeof(unsigned long long);
      alloc_host_device_pair(sp.zc_in, &sp.host_next_slot_start, &sp.device_next_slot_start,
                             slot_start_bytes, "superpose next_slot_start");
      // One grid per edge: kDeviceMaxTaps x kDeviceMaxGridPoints complex, ~8 KB
      // per edge, so a 16-edge node costs ~128 KB of device memory.
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_fading_grid),
                       incoming * kDeviceMaxTaps * kDeviceMaxGridPoints * 2 * sizeof(float)),
            "cudaMalloc superpose fading_grid");
      std::size_t k_idx = 0;
      // Dispatch gate: every incoming edge must have a leading tdl step
      // (fading-enabled tdl included -- the device kernel handles both
      // static and Jakes/Rician branches internally). Mixed nodes (any
      // non-tdl-leading edge) fall back to host stage_link for the whole
      // destination.
      bool all_leading_tdl = (incoming > 0);
      std::string device_capacity_error;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != node.id) {
          continue;
        }
        const auto* model = find_model(config, lane.model_id);
        if (model == nullptr) {
          continue;
        }
        auto ls_it = link_slots_.find(lane.key);
        if (ls_it == link_slots_.end()) {
          continue;
        }
        const auto& lms = ls_it->second.model;
        const bool has_leading_tdl =
            !model->chain.empty() && model->chain.front().type == ModelStepType::Tdl;
        if (!has_leading_tdl) {
          all_leading_tdl = false;
        }
        const int src_idx = per_edge_src_index[k_idx];
        if (has_leading_tdl) {
          // Only links with a leading tdl step contribute a non-trivial
          // DeviceLinkState. The build helper handles the non-tdl case by
          // zeroing the struct + clearing has_tdl (but still stores src_index
          // so the pass-through branch reads the right source slot).
          if (!build_device_link_state(model->chain.front(),
                                         lms.tdl_polyphase,
                                         lms.tdl_fading,
                                         static_cast<int>(lms.delay_line.size()),
                                         src_idx,
                                         sp.host_link_states[k_idx])) {
            device_capacity_error = lane.key;
          }
        } else {
          // Non-tdl-leading: still set src_index for the pass-through path.
          sp.host_link_states[k_idx].src_index = src_idx;
          sp.host_link_states[k_idx].has_tdl = 0;
        }
        // Phase 3 v1: mirror the host-side initial mutable state into this
        // edge's DeviceLinkState so the device path's `live` matches the
        // host fallback's `live` on slot 0.
        sp.host_link_states[k_idx].live = lms.channel->live;
        // M3.5: this edge's LOS-matrix entry, on both paths.
        {
          const auto los = lane_los_coefficients(model->los_matrix, lane.nt, lane.nr);
          const CplxD coefficient = los[static_cast<std::size_t>(lane.rx_port) * lane.nt + lane.tx_port];
          sp.host_link_states[k_idx].los_coeff_re = static_cast<float>(coefficient.real());
          sp.host_link_states[k_idx].los_coeff_im = static_cast<float>(coefficient.imag());
          link_slots_[lane.key].model.los_coefficient =
              std::complex<float>(static_cast<float>(coefficient.real()),
                                  static_cast<float>(coefficient.imag()));
        }
        ++k_idx;
      }
      sp.use_device_channel = all_leading_tdl;
      if (sp.use_device_channel && !device_capacity_error.empty()) {
        throw std::runtime_error("CUDA device channel capacity exceeded for " + device_capacity_error);
      }
      for (const auto* lane : per_edge_lane) {
        link_slots_.at(lane->key).model.channel->link->control.taps_updatable =
            sp.use_device_channel;
      }

      // M3.4: group this node's edges by physical link, and build the mixing
      // matrix of each correlated one.
      std::vector<DeviceCorrelationGroup> groups;
      {
        std::unordered_map<std::string, std::size_t> group_of;
        for (std::size_t edge = 0; edge != per_edge_lane.size(); ++edge) {
          const LaneConfig& lane = *per_edge_lane[edge];
          const auto* model = find_model(config, lane.model_id);
          // M4.4: a link that DECLARED the block gets a group even when it is
          // iid today -- the declaration is the opt-in that makes it
          // runtime-correlatable, and a swap needs somewhere to land. A link
          // that never declared one keeps the untouched pre-M3 path.
          if (model == nullptr || !model->spatial_correlation.declared) {
            continue;
          }
          // A correlated link cannot be served by the host fallback: the
          // fallback stages each edge on its own and has no cross-lane step, so
          // it would silently drop the correlation. Refuse instead.
          if (!sp.use_device_channel) {
            throw std::runtime_error(
                "node " + node.id + " falls back to host staging (an incoming edge does not lead "
                "with tdl), but link " + lane.physical_link_key +
                " declares spatial_correlation, which only the device path applies");
          }
          auto [it, inserted] = group_of.try_emplace(lane.physical_link_key, groups.size());
          if (inserted) {
            DeviceCorrelationGroup group{};
            group.n_lanes = lane.nt * lane.nr;
            for (int l = 0; l != kMaxCorrelatedLanes; ++l) {
              group.edge_index[l] = -1;
            }
            std::vector<CplxD> mixing;
            std::string error;
            if (!lane_mixing_matrix(model->spatial_correlation, lane.nt, lane.nr, mixing, error)) {
              throw std::runtime_error("link " + lane.physical_link_key + ": " + error);
            }
            sp.correlation_group_owner.push_back(&channel_state_.link(lane.physical_link_key));
            const int n = group.n_lanes;
            for (int r0 = 0; r0 != n; ++r0) {
              for (int c0 = 0; c0 != n; ++c0) {
                const CplxD value = mixing[static_cast<std::size_t>(r0) * n + c0];
                group.mixing_re[r0][c0] = static_cast<float>(value.real());
                group.mixing_im[r0][c0] = static_cast<float>(value.imag());
              }
            }
            groups.push_back(group);
          }
          groups[it->second].edge_index[lane.rx_port * lane.nt + lane.tx_port] =
              static_cast<int>(edge);
        }
        for (const auto& group : groups) {
          for (int l = 0; l != group.n_lanes; ++l) {
            if (group.edge_index[l] < 0) {
              throw std::runtime_error(
                  "node " + node.id +
                  " has a correlated link with a missing lane; correlation is defined over the "
                  "whole Nt x Nr matrix");
            }
          }
        }
      }
      sp.n_correlation_groups = groups.size();
      sp.host_correlation_groups = groups;
      if (!groups.empty()) {
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_correlation_groups),
                         groups.size() * sizeof(DeviceCorrelationGroup)),
              "cudaMalloc superpose correlation groups");
        check(cudaMemcpyAsync(sp.device_correlation_groups, groups.data(),
                              groups.size() * sizeof(DeviceCorrelationGroup), cudaMemcpyHostToDevice,
                              sp.stream),
              "cudaMemcpyAsync correlation groups H2D");
      }
      if (channel_state_.pruning()) {
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_active_edges),
                         incoming * sizeof(int)),
              "cudaMalloc superpose active_edges");
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_active_src_index),
                         incoming * sizeof(int)),
              "cudaMalloc superpose active_src_index");
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_active_row_begin),
                         (sp.rows + 1) * sizeof(int)),
              "cudaMalloc superpose active_row_begin");
        if (!groups.empty()) {
          check(cudaMalloc(reinterpret_cast<void**>(&sp.device_active_group_indices),
                           groups.size() * sizeof(int)),
                "cudaMalloc superpose active_group_indices");
        }
        sp.active_layout_dirty = true;
      }

      // The initial uploads go on sp.stream, not the legacy default stream.
      // sp.stream is non-blocking, so it is not ordered after legacy-stream
      // work, and a cudaMemcpy from pageable memory may return before its DMA
      // lands. The first slot's snap-refresh D2H then read the device state
      // before it arrived (all zeros, has_tdl=0) whenever another CUDA context
      // delayed that DMA, and the late DMA later overwrote the refreshed
      // state. Synchronize here so prepare() returns with the state resident.
      check(cudaMemcpyAsync(sp.device_link_states, sp.host_link_states.data(),
                            incoming * sizeof(DeviceLinkState), cudaMemcpyHostToDevice, sp.stream),
            "cudaMemcpyAsync device_link_states H2D");
      check(cudaStreamSynchronize(sp.stream), "cudaStreamSynchronize superpose prepare");
      } catch (...) {
        auto it = superpose_states_.find(node.id);
        if (it != superpose_states_.end()) {
          free_superpose_state(it->second);
          superpose_states_.erase(it);
        }
        throw;
      }
    }
  }

  void process_window(const std::string& dst_key,
                      ChannelWindow& window,
                      const std::vector<SuperpositionInput>& inputs,
                      const ModelConfig* rx_model,
                      std::uint64_t sample_rate_hz,
                      std::span<std::span<IqSample>> outputs) override
  {
    const auto call_start = std::chrono::steady_clock::now();
    if (outputs.empty()) {
      return;
    }
    auto sp_it = superpose_states_.find(dst_key);
    if (sp_it == superpose_states_.end()) {
      throw std::runtime_error("CUDA superposition state was not preallocated: " + dst_key);
    }
    auto& sp = sp_it->second;
    if (outputs.size() != sp.rows) {
      throw std::runtime_error("CUDA superposition row count does not match the prepared node: " +
                               dst_key);
    }
    const std::size_t count = outputs[0].size();
    for (const auto& row : outputs) {
      if (row.size() != count) {
        throw std::runtime_error("CUDA superposition output rows have unequal lengths");
      }
    }
    if (count == 0) {
      return;
    }
    if (count > sp.capacity) {
      throw std::runtime_error("CUDA superposition batch exceeds preallocated capacity");
    }
    if (inputs.empty()) {
      for (const auto& row : outputs) {
        std::fill(row.begin(), row.end(), IqSample{});
      }
      return;
    }
    // The broker hands lanes in resolved order, which is grouped by rx_port,
    // so the k-th input is the k-th lane the row boundaries were built from.
    // Verify rather than assume: a mismatch here would silently sum the wrong
    // lanes into a row.
    if (static_cast<std::size_t>(sp.host_row_begin.back()) != inputs.size()) {
      throw std::runtime_error("CUDA superposition lane count does not match the prepared rows: " +
                               dst_key);
    }
    for (std::size_t r = 0; r != sp.rows; ++r) {
      for (int k = sp.host_row_begin[r]; k != sp.host_row_begin[r + 1]; ++k) {
        if (inputs[static_cast<std::size_t>(k)].rx_port != static_cast<int>(r)) {
          throw std::runtime_error("CUDA superposition inputs are not grouped by rx_port: " +
                                   dst_key);
        }
      }
    }
    if (inputs.size() > sp.max_links) {
      throw std::runtime_error("CUDA superposition edge count exceeds preallocated capacity");
    }
    if (rx_model != nullptr && sp.device_rx_steps == nullptr) {
      throw std::runtime_error("CUDA superposition rx_model state was not preallocated: " + dst_key);
    }

    // Stage every incoming edge's input batch contiguously and build its model
    // chain. Per-edge CFO/AWGN state lives in the edge's own CudaLinkSlot.
    //
    // Two dispatch modes (set in prepare()):
    //   sp.use_device_channel == false  →  host-side stage_link path (legacy):
    //       per-edge apply_tdl_step / _fading on host, shaped IQ goes into
    //       host_staged[k·count] and ships H2D into device_staged.
    //   sp.use_device_channel == true   →  device-kernel path (Phase 2 D2b
    //       + D4): raw source-node IQ goes into host_source_iq[src_idx·count]
    //       once per UNIQUE source (not per edge — multiple edges sharing a
    //       source share a slot). H2D copies num_sources × count IQ samples
    //       (smaller than the previous link_count × count); the device kernel
    //       reads via DeviceLinkState::src_index. Build_steps still walks
    //       per-edge and reads the raw input for its AWGN snr_db power
    //       estimate (a small semantic shift from the host path which read
    //       the shaped output; explicit noise_power AWGN is unaffected).
    const int link_count = static_cast<int>(inputs.size());
    const bool pruning = channel_state_.pruning();
    const std::size_t sample_bytes = count * sizeof(IqSample);
    const std::size_t prep_threads = prep_executor_ ? prep_executor_->thread_count() : 1;

    for (std::size_t k = 0; k != inputs.size(); ++k) {
      const auto& edge = inputs[k];
      if (edge.model == nullptr || (window.lanes[k].needed && edge.samples.size() != count)) {
        throw std::runtime_error("CUDA superposition input is malformed");
      }
      if (edge.model->chain.size() > sp.max_steps) {
        throw std::runtime_error("CUDA superposition model chain exceeds preallocated capacity");
      }
      auto ls_it = link_slots_.find(edge.link_key);
      if (ls_it == link_slots_.end() || ls_it->second.model.channel == nullptr) {
        throw std::runtime_error("CUDA link state was not preallocated: " + edge.link_key);
      }
    }

    // `window` holds what the channel state manager decided before this call:
    // each link is active or pruned for all of its lanes, so pruned sources
    // are never copied.
    if (pruning) {
      for (const auto& link : window.links) {
        if (link.active_changed) {
          sp.active_layout_dirty = true;
        }
      }

      if (sp.active_layout_dirty) {
        sp.host_active_edges.clear();
        sp.host_active_src_index.clear();
        sp.host_active_source_first_edge.clear();
        sp.host_active_row_begin.assign(sp.rows + 1, 0);
        sp.host_active_group_indices.clear();
        std::vector<int> orig_to_compact(sp.num_sources, -1);
        for (std::size_t r = 0; r != sp.rows; ++r) {
          sp.host_active_row_begin[r] = static_cast<int>(sp.host_active_edges.size());
          for (int k = sp.host_row_begin[r]; k != sp.host_row_begin[r + 1]; ++k) {
            if (!window.lanes[static_cast<std::size_t>(k)].active) {
              continue;
            }
            const int orig_src = sp.host_link_states[static_cast<std::size_t>(k)].src_index;
            if (orig_to_compact[static_cast<std::size_t>(orig_src)] < 0) {
              orig_to_compact[static_cast<std::size_t>(orig_src)] =
                  static_cast<int>(sp.host_active_source_first_edge.size());
              sp.host_active_source_first_edge.push_back(k);
            }
            sp.host_active_edges.push_back(k);
            sp.host_active_src_index.push_back(orig_to_compact[static_cast<std::size_t>(orig_src)]);
          }
        }
        sp.host_active_row_begin[sp.rows] = static_cast<int>(sp.host_active_edges.size());
        for (std::size_t g = 0; g != sp.correlation_group_owner.size(); ++g) {
          if (sp.correlation_group_owner[g]->prune_active) {
            sp.host_active_group_indices.push_back(static_cast<int>(g));
          }
        }
        check(cudaMemcpyAsync(sp.device_active_row_begin, sp.host_active_row_begin.data(),
                              (sp.rows + 1) * sizeof(int), cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync active_row_begin H2D");
        if (!sp.host_active_edges.empty()) {
          check(cudaMemcpyAsync(sp.device_active_edges, sp.host_active_edges.data(),
                                sp.host_active_edges.size() * sizeof(int), cudaMemcpyHostToDevice,
                                sp.stream),
                "cudaMemcpyAsync active_edges H2D");
          check(cudaMemcpyAsync(sp.device_active_src_index, sp.host_active_src_index.data(),
                                sp.host_active_src_index.size() * sizeof(int), cudaMemcpyHostToDevice,
                                sp.stream),
                "cudaMemcpyAsync active_src_index H2D");
        }
        if (!sp.host_active_group_indices.empty()) {
          check(cudaMemcpyAsync(sp.device_active_group_indices, sp.host_active_group_indices.data(),
                                sp.host_active_group_indices.size() * sizeof(int),
                                cudaMemcpyHostToDevice, sp.stream),
                "cudaMemcpyAsync active_group_indices H2D");
        }
        sp.active_layout_dirty = false;
      }
    }

    // Apply per-edge snap refreshes (device link states, correlation groups,
    // and host fallback delay-line resets).
    std::size_t device_state_refreshes = 0;
    for (std::size_t k = 0; k != inputs.size(); ++k) {
      auto& lms_for_snap = link_slots_.at(inputs[k].link_key).model;
      const WindowLink& window_link = window.links[window.lanes[k].link];
      PhysicalLinkRuntime& link = *window_link.runtime;
      const LinkSnapOutcome& outcome = window_link.outcome;
      const bool reactivated = window_link.reactivated;

      // The device copy of a lane's taps is rebuilt when the taps changed and
      // when the link returns from pruning. A pruned lane is left alone: its
      // return rebuilds the copy from the state then in effect.
      if ((outcome.taps_changed || reactivated) && window.lanes[k].active &&
          sp.use_device_channel && sp.host_link_states[k].has_tdl) {
        ++device_state_refreshes;
        DeviceLinkState* d_state = sp.device_link_states + k;
        DeviceLinkState* h_state = &sp.host_link_states[k];
        check(cudaMemcpyAsync(h_state, d_state, sizeof(DeviceLinkState),
                              cudaMemcpyDeviceToHost, sp.stream),
              "snap-refresh D2H");
        check(cudaStreamSynchronize(sp.stream), "snap-refresh D2H sync");
        h_state->live = lms_for_snap.channel->live;
        if (link.live_matrix_profile_active) {
          const auto& matrix = link.live_matrix_profile;
          const int lane_index = lms_for_snap.channel->lane_index;
          if (lane_index < 0 || lane_index >= matrix.lane_count) {
            throw std::runtime_error("matrix profile lane index is outside the active matrix");
          }
          const auto& lane_profile = matrix.lanes[lane_index];
          if (outcome.history_reset_required || reactivated) {
            refresh_all_taps_from_live(*h_state, lane_profile.n_taps,
                                       lane_profile.taps);
            for (int i = 0; i < kDeviceMaxDelayLine; ++i) {
              h_state->delay_line[i] = IqSample{};
            }
          } else {
            for (int tap = 0; tap < lane_profile.n_taps; ++tap) {
              const auto& value = lane_profile.taps[tap];
              h_state->tap_gain_amp[tap] = static_cast<float>(
                  std::pow(10.0, value.gain_db / 20.0));
              h_state->tap_cos_phi[tap] = static_cast<float>(std::cos(value.phase_rad));
              h_state->tap_sin_phi[tap] = static_cast<float>(std::sin(value.phase_rad));
            }
          }
        } else if (link.live_profile_active) {
          refresh_all_taps_from_live(*h_state, link.live_profile.n_taps,
                                     link.live_profile.taps);
          if (outcome.profile_activated || reactivated) {
            for (int i = 0; i < kDeviceMaxDelayLine; ++i) {
              h_state->delay_line[i] = IqSample{};
            }
          }
        } else {
          refresh_tap0_from_live(*h_state);
          if (reactivated) {
            for (int i = 0; i < kDeviceMaxDelayLine; ++i) {
              h_state->delay_line[i] = IqSample{};
            }
          }
        }
        if (reactivated) {
          h_state->slot_start_samples = link.clock.slot_start_samples;
        }
        check(cudaMemcpyAsync(d_state, h_state, sizeof(DeviceLinkState),
                              cudaMemcpyHostToDevice, sp.stream),
              "snap-refresh H2D");
      }
      if (outcome.correlation_changed) {
        for (std::size_t g = 0; g != sp.correlation_group_owner.size(); ++g) {
          if (sp.correlation_group_owner[g] != &link) {
            continue;
          }
          DeviceCorrelationGroup& host_group = sp.host_correlation_groups[g];
          const auto& mixing = link.fading.mixing;
          const int n = host_group.n_lanes;
          for (int r0 = 0; r0 != n; ++r0) {
            for (int c0 = 0; c0 != n; ++c0) {
              const std::size_t idx = static_cast<std::size_t>(r0) * n + c0;
              const std::complex<float> value =
                  idx < mixing.size() ? mixing[idx]
                                      : std::complex<float>{r0 == c0 ? 1.0F : 0.0F, 0.0F};
              host_group.mixing_re[r0][c0] = value.real();
              host_group.mixing_im[r0][c0] = value.imag();
            }
          }
          check(cudaMemcpyAsync(sp.device_correlation_groups + g, &host_group,
                                sizeof(DeviceCorrelationGroup), cudaMemcpyHostToDevice,
                                sp.stream),
                "correlation-swap group H2D");
          break;
        }
      }
      if ((outcome.profile_activated || reactivated) && !sp.use_device_channel) {
        std::fill(lms_for_snap.delay_line.begin(), lms_for_snap.delay_line.end(), IqSample{});
      }
    }

    const int active_count = pruning ? static_cast<int>(sp.host_active_edges.size()) : link_count;
    const std::size_t active_num_sources =
        pruning ? sp.host_active_source_first_edge.size() : sp.num_sources;
    const int active_group_count = pruning ? static_cast<int>(sp.host_active_group_indices.size())
                                           : static_cast<int>(sp.n_correlation_groups);

    // D4 pack-per-source: walk the unique sources once, compacted to the active
    // sources when pruning is enabled. The first edge that consumes a source
    // supplies its samples; every edge sharing the source reads the same
    // tx_ring at the same cursor, so they carry identical bytes.
    //
    // Z8 direct input skips the pack: the kernels read each source's span in
    // place through the table.
    //
    // GPU ring input uses the same table: each entry points into the GPU ring
    // of the storage the source's samples lie in. register_gpu_ring() refused
    // any node off the GPU channel path.
    const bool gpu_ring_in = !gpu_rings_.empty();
    if (gpu_ring_in && active_num_sources > static_cast<std::size_t>(kDeviceMaxDirectSources)) {
      throw std::runtime_error("GPU ring input takes at most " + std::to_string(kDeviceMaxDirectSources) +
                               " sources per node: " + dst_key);
    }
    const bool direct_in =
        gpu_ring_in ||
        (sp.use_device_channel && sp.zc_direct_in &&
         active_num_sources <= static_cast<std::size_t>(kDeviceMaxDirectSources));
    DeviceSourceTable source_table;
    source_table.base = sp.device_source_iq;
    source_table.direct = direct_in ? 1 : 0;
    // Slot s of the per-source scratch (host_source_ptrs, host_source_power)
    // is packed source s. Without pruning that is the prepared source index;
    // with pruning it is the compacted index, so the SNR-power flag is looked
    // up through the prepared index of the source's first active edge.
    const auto source_needs_power = [&](std::size_t s) -> bool {
      if (!pruning) {
        return sp.source_needs_snr_power[s];
      }
      const auto k = static_cast<std::size_t>(sp.host_active_source_first_edge[s]);
      return sp.source_needs_snr_power[static_cast<std::size_t>(sp.host_link_states[k].src_index)];
    };
    if (sp.use_device_channel) {
      for (std::size_t s = 0; s < active_num_sources; ++s) {
        const int k = pruning ? sp.host_active_source_first_edge[s] : sp.source_first_edge[s];
        if (k < 0 || static_cast<std::size_t>(k) >= inputs.size()) {
          throw std::runtime_error("CUDA superposition: source_first_edge out of range");
        }
        const auto& edge = inputs[static_cast<std::size_t>(k)];
        sp.host_source_ptrs[s] = edge.samples.data();
        if (gpu_ring_in) {
          const GpuRing& ring = gpu_ring_of(edge.samples.data(), count);
          source_table.ptr[s] = ring.device + (edge.samples.data() - ring.host);
        } else if (direct_in) {
          source_table.ptr[s] = edge.samples.data();
        }
      }

      if (direct_in) {
        if (sp.any_source_needs_snr_power) {
          if (prep_executor_ && active_num_sources >= 2) {
            prep_executor_->parallel_for(active_num_sources, [&](std::size_t s) {
              if (source_needs_power(s)) {
                sp.host_source_power[s] = compute_signal_power(sp.host_source_ptrs[s], count);
              }
            });
          } else {
            for (std::size_t s = 0; s < active_num_sources; ++s) {
              if (source_needs_power(s)) {
                sp.host_source_power[s] = compute_signal_power(sp.host_source_ptrs[s], count);
              }
            }
          }
        }
      } else {
        const bool use_nt_copy = !sp.zc_in;
        const auto copy_src = [use_nt_copy](void* dst, const void* src, std::size_t bytes) {
          if (use_nt_copy) {
            copy_to_pinned(dst, src, bytes);
          } else {
            std::memcpy(dst, src, bytes);
          }
        };
        const std::size_t total_copy_bytes = active_num_sources * sample_bytes;
        const bool parallel_pack =
            prep_executor_ != nullptr &&
            (total_copy_bytes >= kMinParallelCopyBytes ||
             (sp.any_source_needs_snr_power && active_num_sources >= 2));
        if (parallel_pack) {
          if (sp.any_source_needs_snr_power || active_num_sources >= prep_threads) {
            // One task per source: copy and exact sequential power sum run
            // together while the source buffer is hot in L1/L2 cache.
            prep_executor_->parallel_for(active_num_sources, [&](std::size_t s) {
              const IqSample* src = sp.host_source_ptrs[s];
              IqSample* dst = sp.host_source_iq + s * count;
              copy_src(dst, src, sample_bytes);
              if (source_needs_power(s)) {
                sp.host_source_power[s] = compute_signal_power(src, count);
              }
            });
          } else {
            // Fewer sources than workers and no per-source power sum: split
            // each source into contiguous chunks so all workers saturate DDR.
            const std::size_t max_chunks_per_src =
                std::max<std::size_t>(1, sample_bytes / kMinParallelChunkBytes);
            const std::size_t target_chunks =
                (prep_threads + active_num_sources - 1) / active_num_sources;
            const std::size_t chunks_per_src =
                std::max<std::size_t>(1, std::min(target_chunks, max_chunks_per_src));
            prep_executor_->parallel_for(
                active_num_sources * chunks_per_src, [&](std::size_t task_idx) {
                  const std::size_t s = task_idx / chunks_per_src;
                  const std::size_t c = task_idx % chunks_per_src;
                  const std::size_t begin = (c * count) / chunks_per_src;
                  const std::size_t end = ((c + 1) * count) / chunks_per_src;
                  if (end > begin) {
                    copy_src(sp.host_source_iq + s * count + begin,
                             sp.host_source_ptrs[s] + begin,
                             (end - begin) * sizeof(IqSample));
                  }
                });
          }
        } else {
          for (std::size_t s = 0; s < active_num_sources; ++s) {
            const IqSample* src = sp.host_source_ptrs[s];
            IqSample* dst = sp.host_source_iq + s * count;
            copy_src(dst, src, sample_bytes);
            if (source_needs_power(s)) {
              sp.host_source_power[s] = compute_signal_power(src, count);
            }
          }
        }
      }
    }

    // Per-edge step tables, indexed by the active-edge position `a` (equal to
    // the input index when pruning is disabled).
    int total_steps = 0;
    for (int a = 0; a != active_count; ++a) {
      const int k = pruning ? sp.host_active_edges[static_cast<std::size_t>(a)] : a;
      const auto& edge = inputs[static_cast<std::size_t>(k)];
      auto& lms = link_slots_.at(edge.link_key).model;
      PhysicalLinkRuntime& link = *lms.channel->link;
      sp.host_next_slot_start[a] =
          link.clock.slot_start_samples + static_cast<unsigned long long>(count);
      const int nsteps = static_cast<int>(edge.model->chain.size());
      sp.host_edge_step_offsets[static_cast<std::size_t>(a)] = total_steps;
      sp.host_edge_models[static_cast<std::size_t>(a)] = &lms;
      sp.host_step_meta[static_cast<std::size_t>(a)] = total_steps;                               // offset
      sp.host_step_meta[static_cast<std::size_t>(active_count) + static_cast<std::size_t>(a)] = nsteps; // count
      if (sp.use_device_channel) {
        // Device-kernel path: the source power was computed once per unique
        // active source during packing (in parallel when cuda_prep_threads > 1).
        const auto src_idx = static_cast<std::size_t>(
            pruning ? sp.host_active_src_index[static_cast<std::size_t>(a)]
                    : sp.host_link_states[static_cast<std::size_t>(k)].src_index);
        const double pre_power = source_needs_power(src_idx) ? sp.host_source_power[src_idx] : 0.0;
        build_steps(lms, lms.channel->live, *edge.model, nullptr, count, sample_rate_hz, 0.0,
                    pre_power);
        std::copy(lms.host_steps.begin(), lms.host_steps.begin() + nsteps,
                  sp.host_steps.begin() + total_steps);
      }
      total_steps += nsteps;
    }

    // A pruned lane's steps are not built. Its frequency offset is an
    // oscillator that keeps running, so the lane returns at the phase it would
    // have had: the same advance build_steps() makes for an active lane.
    if (pruning && sample_rate_hz != 0) {
      for (std::size_t k = 0; k != inputs.size(); ++k) {
        if (window.lanes[k].active) {
          continue;
        }
        auto& lms = link_slots_.at(inputs[k].link_key).model;
        const double increment = 2.0 * kPi * static_cast<double>(lms.channel->live.cfo_hz) /
                                 static_cast<double>(sample_rate_hz);
        const auto& chain = inputs[k].model->chain;
        for (std::size_t s = 0; s != chain.size(); ++s) {
          if (chain[s].type == ModelStepType::Cfo) {
            lms.phase_rad[s] =
                std::fmod(lms.phase_rad[s] + increment * static_cast<double>(count), 2.0 * kPi);
          }
        }
      }
    }

    if (!sp.use_device_channel) {
      // Host stage_link path (legacy): each active edge owns a disjoint delay
      // line, staged output slice, and host_steps slice, so edges run in
      // parallel when cuda_prep_threads > 1.
      const auto stage_one = [&](std::size_t a) {
        const std::size_t k = pruning ? static_cast<std::size_t>(sp.host_active_edges[a]) : a;
        const auto& edge = inputs[k];
        LinkModelState& lms = *sp.host_edge_models[a];
        IqSample* slot = sp.host_staged + a * count;
        stage_link(lms, edge.samples.data(), slot, count, sample_rate_hz,
                   lms.channel->link->clock.slot_start_samples);
        build_steps(lms, lms.channel->live, *edge.model, slot, count, sample_rate_hz);
        const int nsteps = static_cast<int>(edge.model->chain.size());
        const int offset = sp.host_edge_step_offsets[a];
        std::copy(lms.host_steps.begin(), lms.host_steps.begin() + nsteps,
                  sp.host_steps.begin() + offset);
      };
      const auto active_edges = static_cast<std::size_t>(active_count);
      if (prep_executor_ && active_edges >= 2) {
        prep_executor_->parallel_for(active_edges, stage_one);
      } else {
        for (std::size_t a = 0; a != active_edges; ++a) {
          stage_one(a);
        }
      }
    }

    // The noise that pruned lanes add to the RX port they end at.
    const std::vector<double>& extra_noise_by_row = window.extra_noise_by_row;

    // Build the receiver model (applied once to the sum).
    int rx_steps = 0;
    const std::size_t rx_stride = sp.rx_step_capacity;
    if (rx_model != nullptr) {
      if (sp.rx_models.empty() || rx_model->chain.size() > sp.rx_models.front().step_capacity) {
        throw std::runtime_error("CUDA superposition rx_model chain exceeds preallocated capacity");
      }
      for (std::size_t r = 0; r != sp.rows; ++r) {
        build_steps(sp.rx_models[r], sp.rx_values, *rx_model, nullptr, count, sample_rate_hz,
                    extra_noise_by_row[r]);
      }
      rx_steps = static_cast<int>(rx_model->chain.size());
    }

    const auto total_start = std::chrono::steady_clock::now();

    check(cudaEventRecord(sp.h2d_start, sp.stream), "cudaEventRecord superpose h2d_start");
    if (!sp.zc_in && sp.use_device_channel) {
      if (!direct_in && active_num_sources > 0) {
        check(cudaMemcpyAsync(sp.device_source_iq, sp.host_source_iq,
                              active_num_sources * sample_bytes,
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync superpose source_iq H2D");
      }
      if (active_count > 0) {
        check(cudaMemcpyAsync(sp.device_next_slot_start, sp.host_next_slot_start,
                              static_cast<std::size_t>(active_count) * sizeof(unsigned long long),
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync superpose next_slot_start H2D");
      }
    } else if (!sp.zc_in && active_count > 0) {
      check(cudaMemcpyAsync(sp.device_staged, sp.host_staged,
                            static_cast<std::size_t>(active_count) * sample_bytes,
                            cudaMemcpyHostToDevice, sp.stream),
            "cudaMemcpyAsync superpose staged H2D");
    }
    if (sp.zc_meta) {
      if (total_steps > 0) {
        std::copy(sp.host_steps.begin(), sp.host_steps.begin() + total_steps, sp.mapped_host_steps);
      }
      if (active_count > 0) {
        std::copy(sp.host_step_meta.begin(), sp.host_step_meta.begin() + 2 * active_count,
                  sp.mapped_host_step_meta);
      }
      for (std::size_t r = 0; rx_steps != 0 && r != sp.rows; ++r) {
        std::copy(sp.rx_models[r].host_steps.begin(), sp.rx_models[r].host_steps.begin() + rx_steps,
                  sp.mapped_host_rx_steps + r * rx_stride);
      }
    } else {
      if (total_steps > 0) {
        check(cudaMemcpyAsync(sp.device_steps, sp.host_steps.data(),
                              static_cast<std::size_t>(total_steps) * sizeof(GpuStep),
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync superpose steps H2D");
      }
      if (active_count > 0) {
        check(cudaMemcpyAsync(sp.device_step_meta, sp.host_step_meta.data(),
                              static_cast<std::size_t>(2 * active_count) * sizeof(int),
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync superpose step meta H2D");
      }
      if (rx_steps != 0) {
        for (std::size_t r = 0; r != sp.rows; ++r) {
          check(cudaMemcpyAsync(sp.device_rx_steps + r * rx_stride, sp.rx_models[r].host_steps.data(),
                                static_cast<std::size_t>(rx_steps) * sizeof(GpuStep),
                                cudaMemcpyHostToDevice, sp.stream),
                "cudaMemcpyAsync superpose rx steps H2D");
        }
      }
    }
    check(cudaEventRecord(sp.h2d_done, sp.stream), "cudaEventRecord superpose h2d_done");

    const int* dev_active_edges = pruning ? sp.device_active_edges : nullptr;
    const int* dev_active_src_index = pruning ? sp.device_active_src_index : nullptr;
    const int* dev_row_begin = pruning ? sp.device_active_row_begin : sp.device_row_begin;
    const int* dev_active_groups = pruning ? sp.device_active_group_indices : nullptr;

    if (sp.use_device_channel && active_count > 0) {
      launch_generate_fading_grid_kernel(sp.device_link_states,
                                         sp.device_fading_grid,
                                         active_count,
                                         static_cast<int>(count),
                                         static_cast<float>(sample_rate_hz),
                                         sp.stream,
                                         dev_active_edges);
      check(cudaGetLastError(), "generate_fading_grid_kernel launch");
      if (active_group_count != 0) {
        launch_mix_fading_grid_kernel(sp.device_fading_grid,
                                      sp.device_correlation_groups,
                                      sp.device_link_states,
                                      active_group_count,
                                      static_cast<int>(count),
                                      static_cast<float>(sample_rate_hz),
                                      sp.stream,
                                      dev_active_groups);
        check(cudaGetLastError(), "mix_fading_grid_kernel launch");
      }
      launch_apply_channel_kernel_static(sp.device_link_states,
                                          source_table,
                                          sp.device_fading_grid,
                                          sp.device_staged,
                                          active_count,
                                          static_cast<int>(count),
                                          static_cast<float>(sample_rate_hz),
                                          sp.stream,
                                          dev_active_edges,
                                          dev_active_src_index);
      check(cudaGetLastError(), "apply_channel_kernel launch");
      launch_update_delay_line_kernel(sp.device_link_states,
                                       source_table,
                                       sp.device_next_slot_start,
                                       active_count,
                                       static_cast<int>(count),
                                       sp.stream,
                                       dev_active_edges,
                                       dev_active_src_index);
      check(cudaGetLastError(), "update_delay_line_kernel launch");
    }

    constexpr int block_size = 256;
    const dim3 grid(static_cast<unsigned>((count + block_size - 1) / block_size),
                    static_cast<unsigned>(sp.rows));
    const IqSample* staged_in =
        (sp.zc_in && !sp.use_device_channel) ? sp.mapped_staged : sp.device_staged;
    OutputRowTable out_rows;
    if (sp.zc_direct) {
      for (std::size_t r = 0; r != sp.rows; ++r) {
        out_rows.ptr[r] = outputs[r].data();
      }
    } else {
      out_rows.base = sp.device_output;
    }
    superpose_kernel<<<grid, block_size, 0, sp.stream>>>(
        out_rows, count, active_count, static_cast<int>(sp.rows), dev_row_begin,
        staged_in, sp.device_steps, sp.device_step_meta);
    check(cudaGetLastError(), "superpose_kernel launch");
    if (rx_steps != 0) {
      const int row_grid = static_cast<int>((count + block_size - 1) / block_size);
      for (std::size_t r = 0; r != sp.rows; ++r) {
        IqSample* row = output_row(out_rows, static_cast<int>(r), count);
        apply_steps_kernel<<<row_grid, block_size, 0, sp.stream>>>(
            row, row, count, sp.device_rx_steps + r * rx_stride, rx_steps);
      }
      check(cudaGetLastError(), "superpose rx kernel launch");
    }
    check(cudaEventRecord(sp.kernel_done, sp.stream), "cudaEventRecord superpose kernel_done");

    if (!sp.zc_out) {
      check(cudaMemcpyAsync(sp.host_output, sp.device_output, sp.rows * sample_bytes,
                            cudaMemcpyDeviceToHost, sp.stream),
            "cudaMemcpyAsync superpose D2H");
    }
    check(cudaEventRecord(sp.d2h_done, sp.stream), "cudaEventRecord superpose d2h_done");
    check(cudaStreamSynchronize(sp.stream), "cudaStreamSynchronize superpose");
    const auto out_start = std::chrono::steady_clock::now();
    if (!sp.zc_direct) {
      const std::size_t total_out_bytes = sp.rows * sample_bytes;
      if (prep_executor_ && total_out_bytes >= kMinParallelOutBytes) {
        const std::size_t max_chunks_per_row =
            std::max<std::size_t>(1, sample_bytes / kMinParallelChunkBytes);
        const std::size_t target_chunks = (prep_threads + sp.rows - 1) / sp.rows;
        const std::size_t chunks_per_row =
            std::max<std::size_t>(1, std::min(target_chunks, max_chunks_per_row));
        prep_executor_->parallel_for(
            sp.rows * chunks_per_row, [&](std::size_t task_idx) {
              const std::size_t r = task_idx / chunks_per_row;
              const std::size_t c = task_idx % chunks_per_row;
              const std::size_t begin = (c * count) / chunks_per_row;
              const std::size_t end = ((c + 1) * count) / chunks_per_row;
              if (end > begin) {
                std::memcpy(outputs[r].data() + begin,
                            sp.host_output + r * count + begin,
                            (end - begin) * sizeof(IqSample));
              }
            });
      } else {
        for (std::size_t r = 0; r != sp.rows; ++r) {
          const IqSample* row = sp.host_output + r * count;
          std::memcpy(outputs[r].data(), row, sample_bytes);
        }
      }
    }

    record_timings(sp.h2d_start, sp.h2d_done, sp.kernel_done, sp.d2h_done, call_start, total_start, out_start,
                   sp.use_device_channel, sp.zc_in || sp.zc_out || sp.zc_meta || sp.zc_direct_in,
                   device_state_refreshes, gpu_ring_in);
  }

  ProcessorTimings last_timings() const override
  {
    std::lock_guard<std::mutex> lock(timings_mutex_);
    return last_timings_;
  }
  const char* backend_name() const override { return "cuda"; }

private:
  void record_timings(cudaEvent_t h2d_start,
                      cudaEvent_t h2d_done,
                      cudaEvent_t kernel_done,
                      cudaEvent_t d2h_done,
                      std::chrono::steady_clock::time_point call_start,
                      std::chrono::steady_clock::time_point total_start,
                      std::chrono::steady_clock::time_point out_start,
                      bool used_device_channel,
                      bool zero_copy,
                      std::size_t device_state_refreshes,
                      bool gpu_ring)
  {
    float h2d_ms = 0.0F;
    float kernel_ms = 0.0F;
    float d2h_ms = 0.0F;
    check(cudaEventElapsedTime(&h2d_ms, h2d_start, h2d_done), "cudaEventElapsedTime H2D");
    check(cudaEventElapsedTime(&kernel_ms, h2d_done, kernel_done), "cudaEventElapsedTime kernel");
    check(cudaEventElapsedTime(&d2h_ms, kernel_done, d2h_done), "cudaEventElapsedTime D2H");
    const auto end = std::chrono::steady_clock::now();
    const auto total_elapsed = end - total_start;
    const auto us = [](std::chrono::steady_clock::duration d) {
      return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()) / 1000.0;
    };
    // process_superposition() can run concurrently for distinct destination
    // nodes; guard the shared last-timings snapshot.
    std::lock_guard<std::mutex> lock(timings_mutex_);
    last_timings_.h2d_us = static_cast<double>(h2d_ms) * 1000.0;
    last_timings_.kernel_us = static_cast<double>(kernel_ms) * 1000.0;
    last_timings_.d2h_us = static_cast<double>(d2h_ms) * 1000.0;
    last_timings_.gpu_process_us =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(total_elapsed).count()) / 1000.0;
    last_timings_.used_device_channel = used_device_channel;
    last_timings_.zero_copy = zero_copy;
    last_timings_.host_prep_us = us(total_start - call_start);
    last_timings_.host_out_us = us(end - out_start);
    last_timings_.call_us = us(end - call_start);
    last_timings_.device_state_refreshes = device_state_refreshes;
    last_timings_.gpu_ring = gpu_ring;
  }

  static bool gpu_ring_after(const IqSample* samples, const GpuRing& ring)
  {
    return std::less<const IqSample*>{}(samples, ring.host);
  }

  // The GPU ring whose storage holds `count` samples starting at `samples`.
  const GpuRing& gpu_ring_of(const IqSample* samples, std::size_t count) const
  {
    auto it = std::upper_bound(gpu_rings_.begin(), gpu_rings_.end(), samples, gpu_ring_after);
    if (it == gpu_rings_.begin() || samples + count > (it - 1)->host + (it - 1)->capacity) {
      throw std::runtime_error("samples lie outside every GPU ring");
    }
    return *(it - 1);
  }

  // Builds a model chain into `ms`, advancing its per-step CFO phase and AWGN
  // counters. `live` holds the values the chain reads in this window. `input`
  // (may be null) feeds the analytic power tracking that sizes an snr_db AWGN
  // step without a device-side reduction.
  void build_steps(LinkModelState& ms,
                   const MutableParams& live,
                   const ModelConfig& model,
                   const IqSample* input,
                   std::size_t sample_count,
                   std::uint64_t sample_rate_hz,
                   double extra_awgn_noise_power = 0.0,
                   std::optional<double> precomputed_power = std::nullopt)
  {
    double running_power = 0.0;
    if (precomputed_power.has_value()) {
      running_power = *precomputed_power;
    } else {
      const bool needs_snr_power = std::any_of(
          model.chain.begin(), model.chain.end(), [](const ModelStep& s) {
            return s.type == ModelStepType::Awgn && param_or(s, "noise_power", -1.0) < 0.0;
          });
      if (needs_snr_power && input != nullptr && sample_count != 0) {
        running_power = compute_signal_power(input, sample_count);
      }
    }

    for (std::size_t step_index = 0; step_index != model.chain.size(); ++step_index) {
      const auto& step = model.chain[step_index];
      auto& gpu_step = ms.host_steps[step_index];
      switch (step.type) {
        case ModelStepType::PathLoss: {
          // Phase 3 C2a: path_loss_db sourced from per-link `live` (populated
          // from YAML at prepare; will be overwritten by snap-from-shadow in
          // C2b once the control plane is wired).
          const float factor = static_cast<float>(std::pow(10.0, -live.path_loss_db / 20.0));
          gpu_step = make_step(Scale, factor, 0.0F);
          running_power *= static_cast<double>(factor) * factor;
          break;
        }
        case ModelStepType::Gain: {
          // Constant YAML scale (DeviceConfig::tx_scale_db after the fold).
          // Same Scale GpuStep as path_loss, but read from the step itself,
          // never from `live`, so no runtime update can move it. The factor
          // is computed with the identical double->float expression as the
          // CPU backend so the two stay bit-comparable.
          const float factor = static_cast<float>(std::pow(10.0, param_or(step, "gain_db", 0.0) / 20.0));
          gpu_step = make_step(Scale, factor, 0.0F);
          running_power *= static_cast<double>(factor) * factor;
          break;
        }
        case ModelStepType::Phase:
        case ModelStepType::Cfo: {
          // Phase 3 C2a: cfo_hz sourced from per-link `live`. phase_rad stays
          // on the step (not a v1 mutable param). Only a `cfo` step rotates
          // with the link's cfo_hz; a `phase` step is a fixed rotation (the
          // shared increment used to apply the CFO twice in phase+cfo chains).
          const double fixed_phase = param_or(step, "phase_rad", 0.0);
          const double cfo_hz =
              step.type == ModelStepType::Cfo ? static_cast<double>(live.cfo_hz) : 0.0;
          const double phase_increment =
              sample_rate_hz == 0 ? 0.0 : 2.0 * kPi * cfo_hz / static_cast<double>(sample_rate_hz);
          gpu_step = make_step(Rotate, static_cast<float>(fixed_phase + ms.phase_rad[step_index]),
                               static_cast<float>(phase_increment));
          ms.phase_rad[step_index] = std::fmod(ms.phase_rad[step_index] + phase_increment * sample_count, 2.0 * kPi);
          break;
        }
        case ModelStepType::Awgn: {
          // v1-fin-A: AWGN with two source modes (mirrors CPU backend).
          //   - explicit `noise_power`: absolute, YAML-only, not runtime-
          //     mutable in v1 (runtime control surface is dB).
          //   - implicit `snr_db`: sourced from per-link
          //     `live.awgn_snr_db`, derived per slot against running_power.
          double noise_power = param_or(step, "noise_power", -1.0);
          if (noise_power < 0.0) {
            const double snr_db = static_cast<double>(live.awgn_snr_db);
            noise_power = running_power / std::pow(10.0, snr_db / 10.0);
          } else if (extra_awgn_noise_power > 0.0) {
            noise_power += extra_awgn_noise_power;
            extra_awgn_noise_power = 0.0;
          }
          noise_power = std::max(0.0, noise_power);
          GpuStep noise_step;
          noise_step.type = AddNoise;
          noise_step.a = static_cast<float>(std::sqrt(noise_power / 2.0)); // per-component sigma
          noise_step.seed = ms.noise_seed[step_index];
          noise_step.counter = ms.noise_counter[step_index];
          gpu_step = noise_step;
          ms.noise_counter[step_index] += sample_count;
          running_power += noise_power;
          break;
        }
        case ModelStepType::Tdl:
          // Leading tdl ran host-side in stage_link() before the H2D copy; on
          // the device this step is a no-op pass-through. configure_leading_
          // propagation() set up the per-link state at prepare time.
          gpu_step = make_step(Scale, 1.0F, 0.0F);
          break;
      }
    }
  }

  int device_ = 0;
  // runtime.cuda_host_memory resolved against this device at prepare().
  ZeroCopyParts zc_parts_;
  bool zc_multirow_direct_ = false;
  CudaStreamPriority stream_priority_ = CudaStreamPriority::Default;
  mutable std::mutex timings_mutex_;
  ProcessorTimings last_timings_;
  std::unordered_map<std::string, CudaLinkSlot> link_slots_;
  std::unordered_map<std::string, CudaSuperposeState> superpose_states_;
  // GPU rings in address order of their storage.
  std::vector<GpuRing> gpu_rings_;
  // Declared after superpose_states_ so workers join before GPU/host buffers free.
  std::unique_ptr<PrepExecutor> prep_executor_;
};

} // namespace

bool cuda_runtime_probe()
{
  int count = 0;
  return cudaGetDeviceCount(&count) == cudaSuccess && count > 0;
}

// v3.2 HW1: real CUDA hardware probe. Mirrors the
// cudaGetDeviceProperties surface fields the broker needs to log + the
// footprint / strict-mode checks need at startup.
HardwareProbe probe_cuda_hardware(int device_id)
{
  HardwareProbe p;
  p.device_id = device_id;

  int count = 0;
  if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) {
    p.ok = false;
    p.error = "no CUDA devices visible (cudaGetDeviceCount)";
    return p;
  }
  if (device_id < 0 || device_id >= count) {
    p.ok = false;
    p.error = "configured gpu_device=" + std::to_string(device_id)
              + " is out of range (0.." + std::to_string(count - 1) + ")";
    return p;
  }

  cudaDeviceProp props{};
  if (cudaGetDeviceProperties(&props, device_id) != cudaSuccess) {
    p.ok = false;
    p.error = "cudaGetDeviceProperties failed for device " + std::to_string(device_id);
    return p;
  }

  p.ok              = true;
  p.name            = props.name;
  p.sm_major        = props.major;
  p.sm_minor        = props.minor;
  p.total_mem_bytes = static_cast<std::uint64_t>(props.totalGlobalMem);

  cudaDriverGetVersion(&p.driver_version);
  cudaRuntimeGetVersion(&p.runtime_version);

  return p;
}

std::unique_ptr<ChannelProcessor> make_cuda_processor(const TopologyConfig& config,
                                                      ChannelStateManager& channel_state)
{
  return std::make_unique<CudaChannelProcessor>(config.runtime.gpu_device, channel_state);
}

} // namespace ocg
