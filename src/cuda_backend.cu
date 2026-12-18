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
#include <climits>
#include <condition_variable>
#include <exception>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <cmath>
#include <cuda_runtime.h>
#include "device_launcher.cuh"
#include "graph_window.cuh"
#include <functional>
#include <iostream>
#include <memory>
#include <new>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace ocg {
namespace {

constexpr double kPi = 3.14159265358979323846;
// Minimum payload (bytes) of the pack into mapped memory before it is
// dispatched to PrepExecutor, so small calls avoid coordination overhead.
constexpr std::size_t kMinParallelCopyBytes = 1536 * 1024;
constexpr std::size_t kMinParallelChunkBytes = 256 * 1024;
constexpr std::size_t kMinParallelOutBytes = 1536 * 1024;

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
// Only mixed nodes use CPU channel processing. GPU channel processing
// reads the transmitting port's samples directly.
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
  std::vector<IqSample> delay_line;  // allocated only for CPU convolution on mixed nodes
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
  FadingSamples host_fading;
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

// Receiver model: one thread per port sample after summation. Safe in place
// (input == output): each thread touches only its own index.
__global__ void apply_steps_kernel(const __grid_constant__ OutputRowTable output,
                                   int port,
                                   std::size_t count,
                                   const GpuStep* steps,
                                   int step_count)
{
  const std::size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  if (idx >= (output.selected_count ? *output.selected_count : count)) {
    return;
  }
  IqSample* row = output_row(output, port, count);
  float i = row[idx].i;
  float q = row[idx].q;
  apply_chain(i, q, steps, step_count, idx);
  row[idx] = {i, q};
}

template <bool HostStaged>
__device__ inline IqSample port_sum(int r, std::size_t idx, std::size_t count,
                                     const int* row_begin, const IqSample* staged,
                                     DeviceEdgeSteps edges)
{
  // Lanes are grouped by destination row, so row r owns exactly
  // [row_begin[r], row_begin[r+1]). The grouping is built at prepare time by a
  // STABLE sort, which fixes the summation order and with it CPU/CUDA parity.
  float acc_i = 0.0F;
  float acc_q = 0.0F;
  for (int k = row_begin[r]; k != row_begin[r + 1]; ++k) {
    IqSample sample = staged[static_cast<std::size_t>(k) * count + idx];
    if constexpr (HostStaged) {
      sample = apply_edge_steps(sample, edges, k, idx);
    }
    acc_i += sample.i;
    acc_q += sample.q;
  }
  return {acc_i, acc_q};
}

// The GPU channel writes complete edge contributions. On host-staged nodes
// the CPU supplies only the delayed samples, so finish each edge here.
template <bool HostStaged>
__global__ void superpose_kernel(const __grid_constant__ OutputRowTable dst,
                                 std::size_t count,
                                 int nr,
                                 const int* row_begin,
                                 const IqSample* staged,
                                 DeviceEdgeSteps edges)
{
  const std::size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  const int r = static_cast<int>(blockIdx.y);
  if (idx >= (dst.selected_count ? *dst.selected_count : count) || r >= nr) {
    return;
  }
  output_row(dst, r, count)[idx] = port_sum<HostStaged>(r, idx, count, row_begin, staged, edges);
}

void check(cudaError_t status, const char* operation)
{
  if (status != cudaSuccess) {
    throw std::runtime_error(std::string(operation) + " failed: " + cudaGetErrorString(status));
  }
}

#if CUDART_VERSION >= 12040
__device__ inline int common_length(const GraphWindow* w)
{
  int ready = w->count;
  for (int s = 0; s < w->sources_count; ++s) ready = min(ready, w->available[s]);
  return ready;
}

// One control thread owns the cursor. The dependency from K2 to this node
// orders every port write before the next iteration can reuse edge storage.
__global__ void select_graph_window(GraphWindow* w, cudaGraphConditionalHandle ready)
{
  auto& p = w->progress;
  if (p.length == 0) {
    p.ready = common_length(w);
  } else {
    p.offset += p.length;
    ++p.iterations;
  }
  p.length = min(w->limit, p.ready - p.offset);
  cudaGraphSetConditional(ready, p.length > 0);
}

// K2 applies the receiver chain once to the complete sum, including an
// empty sum when all incoming edges of the receiving port are pruned.
__device__ inline void aggregate_port(const GraphWindow* w, int i)
{
  const int r = blockIdx.y;
  auto value = port_sum<false>(r, i, w->count, w->row_begin, w->staged, {});
  if (w->rx_count) {
    apply_chain(value.i, value.q, w->rx_steps + r * w->rx_stride, w->rx_count, i);
  }
  output_row(w->output, r, w->count)[i] = value;
}

__global__ void aggregate_graph_window(const GraphWindow* w)
{
  const int local = blockIdx.x * blockDim.x + threadIdx.x;
  if (local < w->progress.length) aggregate_port(w, w->progress.offset + local);
}

void add_window_loop(cudaGraphNode_t* node, cudaGraph_t graph, cudaGraphNode_t predecessor,
                     cudaGraphNodeParams* loop)
{
#if CUDART_VERSION >= 13000
  check(cudaGraphAddNode(node, graph, &predecessor, nullptr, 1, loop), "add window WHILE");
#else
  check(cudaGraphAddNode(node, graph, &predecessor, 1, loop), "add window WHILE");
#endif
}

cudaGraphNode_t graph_kernel(cudaGraph_t parent, std::initializer_list<cudaGraphNode_t> dependencies,
                             void* fn, dim3 grid, unsigned threads, void** parameters)
{
  cudaKernelNodeParams p{};
  p.func = fn;
  p.gridDim = grid;
  p.blockDim = dim3(threads);
  p.kernelParams = parameters;
  cudaGraphNode_t node;
  check(cudaGraphAddKernelNode(&node, parent, dependencies.begin(), dependencies.size(), &p),
        "add window graph kernel");
  return node;
}
#endif

// One descriptor per receiving node. Pointers into caller storage, row
// boundaries, active edge counts and sample counts can change on each launch.
// Only the address of the device descriptor is fixed in the graph.
struct CudaWindowGraph {
  GraphWindow* host = nullptr;
  GraphWindow* device = nullptr;
  int* host_available = nullptr;
  int* device_available = nullptr;
  cudaEvent_t prepared = nullptr;
  cudaGraph_t graph = nullptr;
  cudaGraphExec_t exec = nullptr;
  int limit = 0;

  CudaWindowGraph() = default;
  CudaWindowGraph(const CudaWindowGraph&) = delete;
  CudaWindowGraph& operator=(const CudaWindowGraph&) = delete;
  ~CudaWindowGraph()
  {
    if (prepared) cudaEventDestroy(prepared);
    if (exec) cudaGraphExecDestroy(exec);
    if (graph) cudaGraphDestroy(graph);
    if (host_available) cudaFreeHost(host_available);
    if (device) cudaFree(device);
    if (host) {
      host->~GraphWindow();
      cudaFreeHost(host);
    }
  }

  void prepare(std::size_t capacity, std::size_t requested, unsigned edges, unsigned ports,
               cudaStream_t stream, bool global)
  {
#if CUDART_VERSION >= 12040
    if (capacity == 0 || capacity > static_cast<std::size_t>(INT_MAX) || requested > capacity) {
      throw std::runtime_error("invalid CUDA graph window limit or batch size");
    }
    limit = static_cast<int>(requested ? requested : capacity);
    check(cudaMallocHost(&host, sizeof(GraphWindow)), "allocate CUDA graph input");
    new (host) GraphWindow{};
    check(cudaMalloc(&device, sizeof(GraphWindow)), "allocate CUDA graph window");
    check(cudaHostAlloc(&host_available, edges * sizeof(int), cudaHostAllocMapped),
          "allocate graph input counts");
    check(cudaHostGetDevicePointer(&device_available, host_available, 0),
          "map graph input counts");
    if (global) {
      check(cudaEventCreateWithFlags(&prepared, cudaEventDisableTiming), "global graph receiver ready");
      return;
    }
    check(cudaGraphCreate(&graph, 0), "create receiving node graph");
    cudaGraphConditionalHandle ready;
    check(cudaGraphConditionalHandleCreate(&ready, graph), "create window condition");
    void* select_args[] = {&device, &ready};
    void* args[] = {&device};
    auto select = reinterpret_cast<void*>(select_graph_window);
    const auto start = graph_kernel(graph, {}, select, dim3(1), 1, select_args);
    cudaGraphNodeParams loop{};
    loop.type = cudaGraphNodeTypeConditional;
    loop.conditional.type = cudaGraphCondTypeWhile;
    loop.conditional.handle = ready;
    loop.conditional.size = 1;
    cudaGraphNode_t repeat;
    add_window_loop(&repeat, graph, start, &loop);
    const auto body = loop.conditional.phGraph_out[0];
    constexpr unsigned threads = 256;
    const unsigned blocks = (static_cast<unsigned>(limit) + threads - 1) / threads;
    const auto k1 = graph_kernel(body, {}, graph_channel_entry(), dim3(blocks, edges), threads, args);
    const auto k2 = graph_kernel(body, {k1}, reinterpret_cast<void*>(aggregate_graph_window),
                           dim3(blocks, ports), threads, args);
    graph_kernel(body, {k2}, select, dim3(1), 1, select_args);
    check(cudaGraphInstantiate(&exec, graph, 0), "instantiate receiving node graph");
    check(cudaGraphUpload(exec, stream), "upload receiving node graph");
#else
    throw std::runtime_error("CUDA graph windows require a build with CUDA 12.4 or newer");
#endif
  }

  void launch(cudaStream_t stream, const std::vector<std::size_t>& available)
  {
    host->available = device_available;
    host->sources_count = static_cast<int>(available.size());
    for (std::size_t k = 0; k < available.size(); ++k) {
      host_available[k] = static_cast<int>(std::min<std::size_t>(available[k], host->count));
    }
    host->progress = {};
    host->limit = limit;
    check(cudaMemcpyAsync(device, host, sizeof(GraphWindow), cudaMemcpyHostToDevice, stream),
          "upload CUDA graph window");
    if (prepared) {
      check(cudaEventRecord(prepared, stream), "record receiver ready");
    } else {
      check(cudaGraphLaunch(exec, stream), "launch receiving node graph");
    }
  }

  void read_progress(cudaStream_t stream)
  {
    check(cudaMemcpyAsync(&host->progress, &device->progress, sizeof(GraphProgress),
                          cudaMemcpyDeviceToHost, stream), "read CUDA graph progress");
  }

  int completed() const
  {
    const auto& p = host->progress;
    if (p.ready <= 0 || p.ready > host->count || p.offset != p.ready || p.length != 0 ||
        (host->sources_count == 0 && p.ready != host->count) ||
        p.iterations != (p.ready - 1) / limit + 1) {
      throw std::runtime_error("CUDA graph did not complete the reserved sample range");
    }
    return p.iterations;
  }
};

#if CUDART_VERSION >= 12040
// Compute W independently at every receiver. Descriptors are fixed until
// the graph drains. K1 and K2 therefore never race on a mutable sample cursor.
template<bool Loop>
__global__ void select_global_windows(GraphBatch* batch, GraphWindow** windows,
                                      int slots, cudaGraphConditionalHandle more)
{
  batch->windows = windows;
  batch->round = 0;
  int rounds = 0;
  for (int slot = 0; slot < slots; ++slot) {
    auto* w = windows[slot];
    if (!w) continue;
    auto& p = w->progress;
    p.ready = common_length(w);
    p.iterations = p.ready > 0 ? 1 + (p.ready - 1) / w->limit : 0;
    rounds = max(rounds, p.iterations);
  }
  batch->rounds = rounds;
  if constexpr (Loop) cudaGraphSetConditional(more, rounds > 1);
}

__global__ void advance_global_round(GraphBatch* batch, cudaGraphConditionalHandle more)
{
  ++batch->round;
  cudaGraphSetConditional(more, batch->round + 1 < batch->rounds);
}

__global__ void global_aggregation_kernel(const GraphBatch* batch, int offset)
{
  auto* w = batch->windows[blockIdx.z];
  const int round = batch->round + offset;
  if (!w || blockIdx.y >= w->rows || round >= w->progress.iterations) return;
  const int local = blockIdx.x * blockDim.x + threadIdx.x;
  const int first = round * w->limit;
  if (local >= min(w->limit, w->progress.ready - first)) return;
  aggregate_port(w, first + local);
  // Only one thread reports the completed range. The host reads it after
  // the graph joins every K2 block, including rows with no active edges.
  if (blockIdx.y == 0 && local == 0 && round + 1 == w->progress.iterations) {
    w->progress.offset = w->progress.ready;
  }
}
#endif

// One graph for the topology. Producers enter only after their manager has
// opened a nonempty window. A producer that is waiting for IQ or RX room
// never participates in the rendezvous. No timer holds a partial batch.
class GlobalWindowGraph {
public:
  GlobalWindowGraph() = default;
  GlobalWindowGraph(const GlobalWindowGraph&) = delete;
  GlobalWindowGraph& operator=(const GlobalWindowGraph&) = delete;

  ~GlobalWindowGraph()
  {
    if (stream_) cudaStreamSynchronize(stream_);
    if (exec_) cudaGraphExecDestroy(exec_);
    if (graph_) cudaGraphDestroy(graph_);
    if (device_windows_) cudaFree(device_windows_);
    if (host_windows_) cudaFreeHost(host_windows_);
    if (batch_) cudaFree(batch_);
    if (stream_) cudaStreamDestroy(stream_);
  }

  void prepare(int slots, unsigned limit, unsigned edges, unsigned ports, int priority, int max_rounds)
  {
#if CUDART_VERSION >= 12040
    slots_ = slots;
    queued_.reserve(slots);
    active_.reserve(slots);
    check(cudaStreamCreateWithPriority(&stream_, cudaStreamNonBlocking, priority), "global graph stream");
    check(cudaMallocHost(&host_windows_, slots * sizeof(GraphWindow*)), "global host window table");
    check(cudaMalloc(&device_windows_, slots * sizeof(GraphWindow*)), "global device window table");
    check(cudaMalloc(&batch_, sizeof(GraphBatch)), "global graph batch");
    check(cudaGraphCreate(&graph_, 0), "create global CUDA graph");
    constexpr unsigned threads = 256;
    const unsigned blocks = (limit + threads - 1) / threads;
    const dim3 edge_grid(blocks, edges, slots), port_grid(blocks, ports, slots);
    const auto aggregate = reinterpret_cast<void*>(global_aggregation_kernel);
    // Bound the executable to 64 signal kernels even for a one-sample limit.
    // The loop also avoids a long tail of empty launches on short arrivals.
    constexpr int max_direct_rounds = 32;
    cudaGraphConditionalHandle more{};
    void* select_args[] = {&batch_, &device_windows_, &slots_, &more};
    if (max_rounds <= max_direct_rounds) {
      auto k1 = graph_kernel(graph_, {}, reinterpret_cast<void*>(select_global_windows<false>),
                             dim3(1), 1, select_args);
      cudaGraphNode_t k2 = nullptr;
      for (int round = 0; round < max_rounds; ++round) {
        void* args[] = {&batch_, &round};
        // K1(t) depends only on K1(t-1). K2(t) follows both K1(t) and
        // K2(t-1). Concurrent stages access disjoint slices of each row.
        k1 = graph_kernel(graph_, {k1}, global_channel_entry(), edge_grid, threads, args);
        k2 = k2 ? graph_kernel(graph_, {k1, k2}, aggregate, port_grid, threads, args)
                : graph_kernel(graph_, {k1}, aggregate, port_grid, threads, args);
      }
    } else {
      check(cudaGraphConditionalHandleCreate(&more, graph_), "create global round condition");
      void* advance_args[] = {&batch_, &more};
      int current = 0, next = 1;
      void* current_args[] = {&batch_, &current};
      void* next_args[] = {&batch_, &next};
      // Fill with K1(0), repeat [K1(t+1) || K2(t)], then drain with K2(last).
      const auto select = graph_kernel(graph_, {}, reinterpret_cast<void*>(select_global_windows<true>),
                                       dim3(1), 1, select_args);
      const auto fill = graph_kernel(graph_, {select}, global_channel_entry(), edge_grid, threads, current_args);
      cudaGraphNodeParams loop{};
      loop.type = cudaGraphNodeTypeConditional;
      loop.conditional.type = cudaGraphCondTypeWhile;
      loop.conditional.handle = more;
      loop.conditional.size = 1;
      cudaGraphNode_t repeat;
      add_window_loop(&repeat, graph_, fill, &loop);
      const auto body = loop.conditional.phGraph_out[0];
      const auto k1 = graph_kernel(body, {}, global_channel_entry(), edge_grid, threads, next_args);
      const auto k2 = graph_kernel(body, {}, aggregate, port_grid, threads, current_args);
      graph_kernel(body, {k1, k2}, reinterpret_cast<void*>(advance_global_round), dim3(1), 1, advance_args);
      graph_kernel(graph_, {repeat}, aggregate, port_grid, threads, current_args);
    }
    std::cout << "event=cuda_global_graph receivers=" << slots << " max_rounds=" << max_rounds
              << " schedule=" << (max_rounds <= max_direct_rounds ? "direct" : "loop") << "\n";
    check(cudaGraphInstantiate(&exec_, graph_, 0), "instantiate global CUDA graph");
    check(cudaGraphUpload(exec_, stream_), "upload global CUDA graph");
#else
    throw std::runtime_error("global CUDA graphs require a build with CUDA 12.4 or newer");
#endif
  }

  // Each caller contributes one or more independent receivers. Finish all
  // already-started preparations before dispatching. New work during a
  // launch joins the following batch. This also handles a single caller.
  template<class Prepare, class Collect>
  void submit(Prepare prepare, Collect collect)
  {
    std::unique_lock lock(mutex_);
    if (failure_) std::rethrow_exception(failure_);
    ++preparing_;
    lock.unlock();
    try {
      prepare();
    } catch (...) {
      lock.lock();
      --preparing_;
      changed_.notify_all();
      throw;
    }
    lock.lock();
    --preparing_;
    if (failure_) std::rethrow_exception(failure_);
    collect(queued_);
    const auto ticket = launched_ + 1;
    changed_.wait(lock, [&] {
      return failure_ || completed_ >= ticket || (!preparing_ && completed_ == launched_);
    });
    if (failure_) std::rethrow_exception(failure_);
    if (completed_ >= ticket) return;
    ++launched_;
    active_.swap(queued_);
    lock.unlock();
    try {
      dispatch();
    } catch (...) {
      // Never strand another producer on an asynchronous CUDA error.
      cudaStreamSynchronize(stream_);
      lock.lock();
      failure_ = std::current_exception();
      changed_.notify_all();
      throw;
    }
    lock.lock();
    ++completed_;
    stats_.launches++;
    stats_.receivers += active_.size();
    stats_.max_receivers = std::max(stats_.max_receivers, active_.size());
    if (active_.size() > 1) ++stats_.shared_launches;
    active_.clear();
    changed_.notify_all();
  }

  GraphStats stats() const
  {
    std::lock_guard lock(mutex_);
    return stats_;
  }

private:
  void dispatch()
  {
    if (active_.empty() || active_.size() > static_cast<std::size_t>(slots_)) {
      throw std::logic_error("invalid number of receivers in global graph");
    }
    std::fill_n(host_windows_, slots_, nullptr);
    std::size_t slot = 0;
    for (auto* w : active_) {
      check(cudaStreamWaitEvent(stream_, w->prepared, 0), "wait for receiver metadata");
      host_windows_[slot++] = w->device;
    }
    check(cudaMemcpyAsync(device_windows_, host_windows_, slots_ * sizeof(GraphWindow*),
                          cudaMemcpyHostToDevice, stream_), "upload ready receiver table");
    check(cudaGraphLaunch(exec_, stream_), "launch global CUDA graph");
    check(cudaStreamSynchronize(stream_), "complete global CUDA graph");
  }

  int slots_ = 0;
  GraphWindow** host_windows_ = nullptr;
  GraphWindow** device_windows_ = nullptr;
  GraphBatch* batch_ = nullptr;
  cudaStream_t stream_ = nullptr;
  cudaGraph_t graph_ = nullptr;
  cudaGraphExec_t exec_ = nullptr;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::exception_ptr failure_;
  std::size_t preparing_ = 0;
  std::uint64_t launched_ = 0, completed_ = 0;
  std::vector<CudaWindowGraph*> queued_, active_;
  GraphStats stats_;
};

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
std::size_t configure_leading_propagation(LinkModelState& state, const ModelConfig& model,
                                          std::uint64_t fading_seed)
{
  state.has_tdl = false;
  state.tdl_taps = nullptr;
  state.tdl_polyphase.clear();
  state.delay_line.clear();
  state.tdl_fading = TdlFadingState{};  // reset to disabled
  if (model.chain.empty() || model.chain.front().type != ModelStepType::Tdl) return 0;
  const auto& first = model.chain.front();
  state.has_tdl = true;
  state.tdl_taps = &first.taps;
  prepare_tdl_fading_state(first, fading_seed, state.tdl_fading);
  return prepare_tdl_coefficients(first.taps, state.tdl_polyphase);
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
      generate_fading_samples(state.tdl_fading, state.tdl_taps->size(), count, sample_rate_hz,
                           slot_start_samples, state.host_fading);
      apply_tdl_step_fading(in, out, count, *state.tdl_taps,
                             state.tdl_polyphase, state.delay_line,
                             state.tdl_fading, sample_rate_hz,
                             slot_start_samples, state.host_fading,
                             state.los_coefficient);
    } else {
      apply_tdl_step(in, out, count, *state.tdl_taps, state.tdl_polyphase,
                     state.delay_line);
    }
  } else {
    std::copy(in, in + count, out);
  }
}

// Per-edge chain parameters, oscillator phase and noise counters.
struct CudaLinkSlot {
  LinkModelState model;
};

// All launch arguments that vary after receiver setup. Changes behind stable
// pointers (the sample clock, active indices, taps and noise) are data only.
struct ReceiverPlan {
  int count, active, rx_count;
  float sample_rate;
  bool pruning;
  DeviceSourceTable sources;
  OutputRowTable output;

  bool operator==(const ReceiverPlan&) const = default;
};

// Per-receiver IQ storage, channel parameters, launch configuration and stream.
struct CudaSuperposeState {
  std::size_t capacity = 0;  // samples per batch
  std::size_t max_links = 0; // incoming edges
  std::size_t max_steps = 0; // longest edge model chain
  IqSample* host_staged = nullptr;
  IqSample* host_output = nullptr;
  IqSample* device_staged = nullptr;
  IqSample** mapped_output_rows = nullptr;
  IqSample** device_output_rows = nullptr;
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
  // Bound once in the broker, indexed by the original source index. The
  // host addresses are used only for SNR-based power measurements.
  // GPU replay fixes this address at initialization. The broker fills
  // the table at bind time. Direct calls use explicit spans until then.
  DeviceTxRing* device_tx_rings = nullptr;
  std::vector<TxRingBinding> host_tx_rings;
  std::size_t tx_window_limit = 0;
  // Explicit input windows expire after each call. Reserve a mapped
  // suffix per original port only for callers without bound TX rings.
  IqSample* host_explicit_history = nullptr;
  IqSample* device_explicit_history = nullptr;
  // Word zero holds the receiving node's sample position. The remaining
  // words hold per-edge end times in active edge order.
  unsigned long long* host_timing = nullptr;
  unsigned long long* device_timing = nullptr;
  std::vector<std::vector<std::complex<float>>> stationary_sources;
  // Shared per-link source Jakes sinusoid tables (O(L*M) per link) and
  // per-edge handles + manager-derived lower-triangular correlation weights.
  DeviceFadingSource* device_fading_sources = nullptr;
  DeviceEdgeCorrelation* device_edge_correlations = nullptr;
  std::vector<DeviceEdgeCorrelation> host_edge_correlations;
  // Marks pruned edges whose host_edge_correlations entry changed via a
  // runtime correlation_swap while pruned, so it uploads on reactivation.
  std::vector<char> edge_corr_dirty;
  std::size_t num_sources = 0;
  // Per-edge mapping built at prepare time: for each unique source slot s in
  // [0, num_sources), source_first_edge[s] is the index k of the FIRST edge
  // (in the broker's incoming order) that consumes that source. Used at
  // serve time to pack the source's IQ exactly once.
  std::vector<int> source_first_edge;
  // Mapped host memory only (zc_in); null with copied host memory.
  IqSample* host_source_iq = nullptr;
  IqSample* device_source_iq = nullptr;
  // Zero-copy (runtime.cuda_host_memory): host_source_iq, host_timing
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
  //   raw IQ (GPU ring, or mapped host memory) -> apply_channel_kernel ->
  //   device_staged -> superpose_kernel
  // False path: host-side stage_link writes device_staged via host_staged.
  // Test observability: surfaced through ProcessorTimings.used_device_channel.
  bool use_device_channel = false;
  std::unique_ptr<ReceiverPlan> plan;
  std::unique_ptr<DeviceLauncher> launcher;
  std::vector<WindowPower> power_tasks;
  std::unique_ptr<CudaWindowGraph> graph;
  // Kept per receiver because a shared graph separates preparation from
  // output publication. Each producer exclusively owns its node.
  std::chrono::steady_clock::time_point call_start, total_start;
  std::size_t state_refreshes = 0;
  bool explicit_history = false;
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
  // runtime.prune_threshold_db is set). Active edges only, grouped by RX row.
  std::vector<int> host_active_edges;
  std::vector<int> host_active_src_index;
  std::vector<int> host_active_source_first_edge;
  std::vector<int> host_active_row_begin;
  int* device_active_edges = nullptr;
  int* device_active_src_index = nullptr;
  int* device_active_row_begin = nullptr;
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

void unbind_tx_rings(CudaSuperposeState& state)
{
  if (state.device_tx_rings != nullptr) {
    cudaFree(state.device_tx_rings);
    state.device_tx_rings = nullptr;
    state.active_layout_dirty = true;
  }
  state.host_tx_rings.clear();
}

void free_superpose_state(CudaSuperposeState& state)
{
  if (state.mapped_output_rows) cudaFreeHost(state.mapped_output_rows);
  state.mapped_output_rows = state.device_output_rows = nullptr;
  state.plan.reset();
  state.launcher.reset();
  state.graph.reset();
  unbind_tx_rings(state);
  if (state.host_explicit_history != nullptr) cudaFreeHost(state.host_explicit_history);
  state.host_explicit_history = state.device_explicit_history = nullptr;
  // v3 follow-on: CudaSuperposeState contains LinkModelState (rx_model)
  // which carries a non-movable atomic via BrokerLinkControl, so the
  // implicit operator= is deleted. Null each pointer inline after
  // freeing so a re-entrant call (re-prepare / dtor) doesn't
  // double-free. Vectors clear themselves; the rx_model is reset by
  // the next init_model_state call when prepare re-fires.
  if (state.device_active_row_begin != nullptr) { cudaFree(state.device_active_row_begin); state.device_active_row_begin = nullptr; }
  if (state.device_active_src_index != nullptr) { cudaFree(state.device_active_src_index); state.device_active_src_index = nullptr; }
  if (state.device_active_edges != nullptr) { cudaFree(state.device_active_edges); state.device_active_edges = nullptr; }
  state.host_active_edges.clear();
  state.host_active_src_index.clear();
  state.host_active_source_first_edge.clear();
  state.host_active_row_begin.clear();
  state.active_layout_dirty = true;
  if (state.d2h_done != nullptr)       { cudaEventDestroy(state.d2h_done);       state.d2h_done = nullptr; }
  if (state.kernel_done != nullptr)    { cudaEventDestroy(state.kernel_done);    state.kernel_done = nullptr; }
  if (state.h2d_done != nullptr)       { cudaEventDestroy(state.h2d_done);       state.h2d_done = nullptr; }
  if (state.h2d_start != nullptr)      { cudaEventDestroy(state.h2d_start);      state.h2d_start = nullptr; }
  if (state.stream != nullptr)         { cudaStreamDestroy(state.stream);        state.stream = nullptr; }
  if (state.device_edge_correlations != nullptr) { cudaFree(state.device_edge_correlations); state.device_edge_correlations = nullptr; }
  if (state.device_fading_sources != nullptr)    { cudaFree(state.device_fading_sources);    state.device_fading_sources = nullptr; }
  state.stationary_sources.clear();
  // Zero-copy aliases point into the mapped host buffers freed below.
  if (state.zc_in) {
    state.device_timing = nullptr;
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
  if (state.device_timing != nullptr) { cudaFree(state.device_timing);     state.device_timing = nullptr; }
  if (state.host_timing != nullptr)   { cudaFreeHost(state.host_timing);    state.host_timing = nullptr; }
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
  state.host_edge_correlations.clear();
  state.host_edge_correlations.shrink_to_fit();
  state.edge_corr_dirty.clear();
  state.edge_corr_dirty.shrink_to_fit();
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

void reserve_explicit_history(CudaSuperposeState& sp)
{
  const auto samples = sp.num_sources * kTxHistorySamples;
  alloc_host_device_pair(true, &sp.host_explicit_history, &sp.device_explicit_history,
                         samples * sizeof(IqSample), "explicit TX history");
  std::fill_n(sp.host_explicit_history, samples, IqSample{});
}

struct CpuLauncher {
  cudaStream_t stream;

  template<class... Args>
  void kernel(void* fn, dim3 grid, unsigned threads, Args... args)
  {
    if (!grid.x) return;
    void* values[] = {&args...};
    check(cudaLaunchKernel(fn, grid, dim3(threads), values, 0, stream), "launch receiver kernel");
  }
};

void describe_window(const CudaSuperposeState& sp, const ReceiverPlan& plan, GraphWindow& w)
{
  w.count = plan.count;
  w.active = plan.active;
  w.rows = static_cast<int>(sp.rows);
  w.rx_count = plan.rx_count;
  w.rx_stride = static_cast<int>(sp.rx_step_capacity);
  w.sample_rate = plan.sample_rate;
  w.states = sp.device_link_states;
  w.fading = {sp.device_fading_sources, sp.device_edge_correlations};
  w.active_edges = plan.pruning ? sp.device_active_edges : nullptr;
  w.active_sources = plan.pruning && !plan.sources.rings ? sp.device_active_src_index : nullptr;
  w.row_begin = plan.pruning ? sp.device_active_row_begin : sp.device_row_begin;
  w.edges = {sp.device_steps, sp.device_step_meta, sp.device_step_meta + plan.active};
  w.rx_steps = sp.device_rx_steps;
  w.host_staged = sp.use_device_channel ? nullptr : (sp.zc_in ? sp.mapped_staged : sp.device_staged);
  w.staged = sp.device_staged;
  w.output = plan.output;
  w.sources = plan.sources;
}

// Zero Doppler preserves the seeded realization. Compose each tap once
// at preparation and again only after an affected state change.
void refresh_stationary_taps(CudaSuperposeState& sp, std::size_t edge)
{
  const auto& s = sp.host_link_states[edge];
  if (!s.fading_enabled || s.f_d_max_hz != 0.0) return;
  auto& corr = sp.host_edge_correlations[edge];
  using Complex = std::complex<float>;
  for (int tap = 0; tap < s.n_taps; ++tap) {
    Complex g{};
    if (!corr.weight_count) {
      g = sp.stationary_sources.at(corr.source_base + corr.lane_index).at(tap);
    } else {
      for (int c = 0; c < corr.weight_count; ++c) {
        g += Complex(corr.weight_re[c], corr.weight_im[c]) *
             sp.stationary_sources.at(corr.source_base + c).at(tap);
      }
    }
    if (s.tap_is_los[tap]) {
      g = s.tap_rayleigh_factor[tap] * g +
          s.tap_los_factor[tap] * Complex(s.los_coeff_re, s.los_coeff_im);
    }
    const auto weight = s.tap_gain_amp[tap] * Complex(s.tap_cos_phi[tap], s.tap_sin_phi[tap]) * g;
    corr.stationary[tap] = {weight.real(), weight.imag()};
  }
}

// Both launchers follow this same list. A zero grid skips a kernel for the
// current window while preserving its position for subsequent reactivation.
template<class Launcher>
void receiver_kernels(Launcher& launcher, const CudaSuperposeState& sp, const GraphWindow& w)
{
  constexpr int threads = 256;
  const auto count = static_cast<std::size_t>(w.count);
  const auto blocks = static_cast<unsigned>((count + threads - 1) / threads);
  if (sp.use_device_channel) {
    launcher.kernel(channel_entry(), dim3(w.active ? blocks : 0, w.active), threads,
                    w.states, w.sources, w.fading, w.edges, w.staged, w.active, w.count, w.sample_rate,
                    w.active_edges, w.active_sources);
  }
  auto sum = sp.use_device_channel ? superpose_kernel<false> : superpose_kernel<true>;
  launcher.kernel(reinterpret_cast<void*>(sum), dim3(blocks, w.rows), threads,
                  w.output, count, w.rows, w.row_begin, sp.use_device_channel ? w.staged : w.host_staged,
                  sp.use_device_channel ? DeviceEdgeSteps{} : w.edges);
  if (sp.device_rx_steps) {
    for (int r = 0; r < w.rows; ++r) {
      const auto* steps = w.rx_count ? w.rx_steps + r * w.rx_stride : nullptr;
      launcher.kernel(reinterpret_cast<void*>(apply_steps_kernel), dim3(w.rx_count ? blocks : 0), threads,
                      w.output, r, count, steps, w.rx_count);
    }
  }
}

class CudaChannelProcessor final : public ChannelProcessor {
public:
  CudaChannelProcessor(int device, ChannelStateManager& channel_state)
      : ChannelProcessor(channel_state), device_(device)
  {
    check(cudaSetDevice(device_), "cudaSetDevice");
  }

  // A device-wide free may wait on every stream. End every receiver loop
  // before freeing even the first receiver's allocations.
  void stop_launchers() noexcept
  {
    for (auto& [_, sp] : superpose_states_) {
      if (sp.launcher) sp.launcher->stop();
    }
  }

  ~CudaChannelProcessor() override
  {
    stop_launchers();
    global_.reset();
    for (auto& [_, sp] : superpose_states_) {
      free_superpose_state(sp);
    }
    release_gpu_rings();
  }

  void release_gpu_rings() override
  {
    stop_launchers();
    for (auto& [_, sp] : superpose_states_) {
      unbind_tx_rings(sp);
    }
    for (auto& ring : gpu_rings_) {
      cudaStreamSynchronize(ring.stream);
      cudaStreamDestroy(ring.stream);
      cudaFree(ring.device);
      cudaHostUnregister(const_cast<IqSample*>(ring.host));
    }
    gpu_rings_.clear();
  }

  // A separate GPU ring is needed only when the GPU filters copied input.
  // Directly mapped TX rings also support indexing by sequence number.
  bool reads_gpu_ring(const std::string& dst_key) const override
  {
    const auto it = superpose_states_.find(dst_key);
    return it != superpose_states_.end() && !it->second.zc_in && it->second.use_device_channel;
  }

  bool indexes_tx_rings(const std::string& dst_key) const override
  {
    const auto it = superpose_states_.find(dst_key);
    if (it == superpose_states_.end()) return false;
    const auto& sp = it->second;
    return sp.use_device_channel &&
           (!sp.zc_in || (sp.zc_direct_in && sp.num_sources <= kDeviceMaxDirectSources));
  }

  bool selects_gpu_window(const std::string& dst_key) const override
  {
    const auto it = superpose_states_.find(dst_key);
    if (it == superpose_states_.end()) return false;
    const auto& sp = it->second;
    // The indexed launcher measures power after device selection. The
    // experimental graph modes still require host-independent power.
    if (sp.launcher) return true;
    return sp.graph && indexes_tx_rings(dst_key) && !channel_state_.folding() && !sp.any_source_needs_snr_power;
  }

  std::size_t tx_history_samples() const override
  {
    return kTxHistorySamples;
  }

  void bind_tx_rings(const std::string& dst_key, std::span<const TxRingBinding> lanes) override
  {
    auto& sp = superpose_states_.at(dst_key);
    if (!indexes_tx_rings(dst_key) || !sp.host_tx_rings.empty() || lanes.size() != sp.max_links) {
      throw std::runtime_error("invalid TX ring binding for " + dst_key);
    }
    std::vector<DeviceTxRing> sources(sp.num_sources);
    std::vector<TxRingBinding> host(sp.num_sources);
    std::size_t limit = sp.capacity;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      const auto& ring = lanes[k];
      const auto s = static_cast<std::size_t>(sp.host_link_states[k].src_index);
      const auto history = tx_history_samples();
      if (ring.capacity <= history || ring.storage.size() < ring.capacity ||
          ring.storage.size() - ring.capacity < std::min(ring.capacity - history, sp.capacity)) {
        throw std::runtime_error("TX ring lacks space for history and a wrapped window: " + dst_key);
      }
      if (sources[s].data != nullptr) {
        if (host[s].storage.data() != ring.storage.data() || host[s].capacity != ring.capacity) {
          throw std::runtime_error("edges of one TX port use different rings: " + dst_key);
        }
        continue;
      }
      limit = std::min(limit, ring.capacity - history);
      host[s] = ring;
      const IqSample* base = ring.storage.data();
      if (!sp.zc_in) {
        const GpuRing& gpu = gpu_ring_of(base, ring.storage.size());
        if (base != gpu.host) {
          throw std::runtime_error("TX ring must start at its registered base: " + dst_key);
        }
        base = gpu.device;
      }
      sources[s] = {base, ring.capacity};
    }
    const auto bytes = sources.size() * sizeof(DeviceTxRing);
    if (!sp.device_tx_rings) {
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_tx_rings), bytes), "cudaMalloc TX rings");
    }
    check(cudaMemcpyAsync(sp.device_tx_rings, sources.data(), bytes, cudaMemcpyHostToDevice,
                          sp.stream), "upload TX ring addresses");
    check(cudaStreamSynchronize(sp.stream), "bind TX rings");
    sp.host_tx_rings = std::move(host);
    sp.tx_window_limit = limit;
  }

  void register_gpu_ring(std::span<const IqSample> storage) override
  {
    // With mapped host memory no node reads a GPU ring; one would be a second
    // mechanism for the same input.
    if (zc_parts_.in) {
      throw std::runtime_error("mapped host memory (runtime.cuda_host_memory) has no GPU ring");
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
    if (config.runtime.gpu_launcher() && (config.runtime.cuda_graph_global ||
        config.runtime.cuda_graph_window_samples)) {
      throw std::invalid_argument("runtime.cuda_launcher: gpu selects its own windows and excludes the other CUDA graph modes");
    }
    stop_launchers();
    check(cudaSetDevice(config.runtime.gpu_device), "cudaSetDevice");
    device_ = config.runtime.gpu_device;
    global_.reset();
    if (config.runtime.cuda_prep_threads == 0) {
      throw std::invalid_argument("runtime.cuda_prep_threads must be greater than zero");
    }
    prep_executor_ = config.runtime.cuda_prep_threads > 1
                         ? std::make_unique<PrepExecutor>(config.runtime.cuda_prep_threads)
                         : nullptr;
    zc_parts_ = resolve_zero_copy_parts(resolve_zero_copy(config.runtime.cuda_host_memory, device_), device_);
    stream_priority_ = config.runtime.cuda_stream_priority;
    channel_state_.configure_pruning(config.runtime.prune_threshold_db,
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

    // Register each lane with the channel manager before preparing its taps.
    for (const auto& lane : resolved.lanes) {
      const auto* model = find_model(config, lane.model_id);
      auto dst_it = node_by_id.find(lane.dst_node);
      if (model == nullptr || dst_it == node_by_id.end()) {
        continue;
      }
      const ResolvedNode& destination_node = *dst_it->second;
      auto& slot = link_slots_[lane.key];
      // Time, fading, control and the values the chain reads are channel state:
      // the channel state manager holds them, one runtime per physical link,
      // and sibling lanes borrow it rather than each keeping a copy.
      slot.model.channel = &channel_state_.register_lane(
          lane.key, lane.physical_link_key, lane.rx_port * lane.nt + lane.tx_port,
          lane.nt * lane.nr);
      init_model_state(slot.model, model->chain.size(), lane.key);
      // The leading tdl is chain step 0 by construction (validate_cuda_support
      // rejects a non-leading one), so the lane's step-0 seed is the one this
      // backend needs.
      const auto history_samples = configure_leading_propagation(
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

      if (link.control.chain_has_leading_tdl) {
        link.control.dl_size_samples_hint = static_cast<int>(history_samples);
      }
      // M4.4: dimensions the control thread validates a swap against.
      link.control.nt_hint = lane.nt;
      link.control.nr_hint = lane.nr;
      link.control.correlation_declared = model->spatial_correlation.declared;
      link.control.slot_count_hint =
          static_cast<int>(resolve_batch_samples(config.runtime, destination_node.sample_rate_hz));
    }

    // Load spatial correlation matrices into the channel state manager so it
    // owns the LDL^H factorization and derives per-edge weight rows {L_{l,c}}.
    for (const auto& group : resolved.link_groups) {
      int first_live = -1;
      for (int position : group.lane_index) {
        if (position >= 0) {
          first_live = position;
          break;
        }
      }
      if (first_live < 0) {
        continue;
      }
      const auto* model =
          find_model(config, resolved.lanes[static_cast<std::size_t>(first_live)].model_id);
      if (model == nullptr) {
        continue;
      }
      channel_state_.load_correlation(group.physical_link_key, model->spatial_correlation,
                                      group.nt, group.nr);
    }

    int graph_slots = 0, graph_priority = 0, max_rounds = 0;
    unsigned max_limit = 0, max_edges = 0, max_rows = 0;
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
      // in the same order used by the broker.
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
      // Keep the resolved lane order for the per-edge correlation weights.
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

      // Mapped host memory: the buffer a pack of the raw source samples goes
      // to. Sized by UNIQUE source count (D4), not by edge count. With copied
      // host memory the raw samples are read from GPU rings.
      if (sp.zc_in) {
        alloc_host_device_pair(true, &sp.host_source_iq, &sp.device_source_iq, source_bytes,
                               "superpose source_iq");
      }
      const std::size_t slot_start_bytes = (1 + incoming) * sizeof(unsigned long long);
      alloc_host_device_pair(sp.zc_in, &sp.host_timing, &sp.device_timing,
                             slot_start_bytes, "superpose next_slot_start");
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
      // Unbound clients use the fixed-size pointer table for GPU ring input.
      if (sp.use_device_channel && !sp.zc_in &&
          sp.num_sources > static_cast<std::size_t>(kDeviceMaxDirectSources)) {
        throw std::runtime_error("node " + node.id + " has " + std::to_string(sp.num_sources) +
                                 " source ports; with copied host memory a node on the GPU channel path takes at most " +
                                 std::to_string(kDeviceMaxDirectSources));
      }
      for (const auto* lane : per_edge_lane) {
        auto& model = link_slots_.at(lane->key).model;
        model.channel->link->control.taps_updatable = sp.use_device_channel;
        if (!sp.use_device_channel && model.has_tdl) {
          // Mixed chains run on the host and use the CPU convolution routine.
          model.delay_line.resize(tdl_history_samples(*model.tdl_taps));
        }
      }

      // Build shared per-link Jakes source tables and per-edge correlation
      // handles/weights (derived by ChannelStateManager) so each active edge
      // evaluates its correlated fading independently without a mixing kernel.
      std::vector<DeviceFadingSource> host_fading_sources;
      // Each edge uses either stationary host coefficients or device sinusoid
      // tables. A correlated matrix reserves a consecutive range in one array.
      auto reserve_sources = [&](bool stationary, std::size_t n) {
        if (stationary) {
          const auto first = sp.stationary_sources.size();
          sp.stationary_sources.resize(first + n);
          return static_cast<int>(first);
        }
        const auto first = host_fading_sources.size();
        host_fading_sources.resize(first + n);
        return static_cast<int>(first);
      };
      sp.host_edge_correlations.assign(incoming, DeviceEdgeCorrelation{});
      sp.edge_corr_dirty.assign(incoming, 0);
      {
        struct LinkSourceLayout {
          int source_base = -1;
          int n_lanes = 0;
          std::vector<char> seen;
        };
        std::unordered_map<std::string, LinkSourceLayout> correlated_links;
        for (std::size_t edge = 0; edge != per_edge_lane.size(); ++edge) {
          const LaneConfig& lane = *per_edge_lane[edge];
          const auto* model = find_model(config, lane.model_id);
          DeviceEdgeCorrelation& edge_corr = sp.host_edge_correlations[edge];
          edge_corr.source_base = -1;
          edge_corr.lane_index = 0;
          edge_corr.weight_count = 0;
          if (model == nullptr) {
            continue;
          }
          const auto& lms = link_slots_.at(lane.key).model;
          const bool has_fading = !model->chain.empty() &&
                                  model->chain.front().type == ModelStepType::Tdl &&
                                  model->chain.front().fading_enabled;
          if (model->spatial_correlation.declared) {
            // A correlated link cannot be served by the host fallback: the
            // fallback stages each edge on its own without spatial correlation.
            if (!sp.use_device_channel) {
              throw std::runtime_error(
                  "node " + node.id + " falls back to host staging (an incoming edge does not lead "
                  "with tdl), but link " + lane.physical_link_key +
                  " declares spatial_correlation, which only the device path applies");
            }
            auto [it, inserted] = correlated_links.try_emplace(lane.physical_link_key);
            if (inserted) {
              it->second.n_lanes = lane.nt * lane.nr;
              it->second.seen.assign(static_cast<std::size_t>(it->second.n_lanes), 0);
              if (has_fading) {
                it->second.source_base = reserve_sources(lms.tdl_fading.f_d_max_hz == 0.0,
                                                         it->second.n_lanes);
              }
            }
            const int lane_idx = lane.rx_port * lane.nt + lane.tx_port;
            if (lane_idx >= 0 && lane_idx < it->second.n_lanes) {
              it->second.seen[static_cast<std::size_t>(lane_idx)] = 1;
            }
            edge_corr.source_base = it->second.source_base;
            edge_corr.lane_index = lane_idx;
            const EdgeCorrelationWeights& cw = lms.channel->corr_weights;
            edge_corr.weight_count = cw.count;
            for (int c = 0; c != cw.count; ++c) {
              edge_corr.weight_re[c] = cw.weights[static_cast<std::size_t>(c)].real();
              edge_corr.weight_im[c] = cw.weights[static_cast<std::size_t>(c)].imag();
            }
          } else if (has_fading) {
            edge_corr.source_base = reserve_sources(lms.tdl_fading.f_d_max_hz == 0.0, 1);
          }
          if (has_fading) {
            const int src = edge_corr.source_base + edge_corr.lane_index;
            if (lms.tdl_fading.f_d_max_hz == 0.0) {
              sp.stationary_sources.at(src) = lms.tdl_fading.stationary;
            } else {
              build_device_fading_source(model->chain.front(), lms.tdl_fading, host_fading_sources.at(src));
            }
          }
        }
        for (const auto& [link_key, layout] : correlated_links) {
          for (int l = 0; l != layout.n_lanes; ++l) {
            if (layout.seen[static_cast<std::size_t>(l)] == 0) {
              throw std::runtime_error(
                  "node " + node.id +
                  " has a correlated link with a missing lane; correlation is defined over the "
                  "whole Nt x Nr matrix");
            }
          }
        }
      }
      for (std::size_t k = 0; k < incoming; ++k) refresh_stationary_taps(sp, k);
      if (!host_fading_sources.empty()) {
        check(cudaMalloc(reinterpret_cast<void**>(&sp.device_fading_sources),
                         host_fading_sources.size() * sizeof(DeviceFadingSource)),
              "cudaMalloc superpose fading sources");
        check(cudaMemcpyAsync(sp.device_fading_sources, host_fading_sources.data(),
                              host_fading_sources.size() * sizeof(DeviceFadingSource),
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync fading sources H2D");
      }
      check(cudaMalloc(reinterpret_cast<void**>(&sp.device_edge_correlations),
                       incoming * sizeof(DeviceEdgeCorrelation)),
            "cudaMalloc superpose edge correlations");
      check(cudaMemcpyAsync(sp.device_edge_correlations, sp.host_edge_correlations.data(),
                            incoming * sizeof(DeviceEdgeCorrelation), cudaMemcpyHostToDevice,
                            sp.stream),
            "cudaMemcpyAsync edge correlations H2D");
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
        sp.active_layout_dirty = true;
      }

      if (config.runtime.gpu_launcher()) {
        // No lazy pinned allocations while another node's launcher is active.
        if (sp.use_device_channel) reserve_explicit_history(sp);
        // Configure the full window now. Bindings supplied later by the
        // broker or by direct callers change just the affected arguments.
        sp.plan = std::make_unique<ReceiverPlan>(ReceiverPlan{
            static_cast<int>(capacity), static_cast<int>(incoming),
            rx ? static_cast<int>(rx->chain.size()) : 0,
            static_cast<float>(node.sample_rate_hz), channel_state_.pruning(), {}, {}});
        auto& plan = *sp.plan;
        if (indexes_tx_rings(node.id)) {
          check(cudaMalloc(&sp.device_tx_rings, sp.num_sources * sizeof(DeviceTxRing)), "reserve TX ring table");
          plan.sources.rings = sp.device_tx_rings;
        }
        plan.sources.window_start = sp.device_timing;
        plan.sources.next_slot_start = sp.device_timing + 1;
        plan.sources.base = sp.device_source_iq;
        plan.sources.direct = !sp.zc_in || sp.zc_direct_in;
        if (sp.zc_direct) {
          alloc_host_device_pair(true, &sp.mapped_output_rows, &sp.device_output_rows,
                                 sp.rows * sizeof(IqSample*), "receiver output row addresses");
          plan.output.rows = sp.device_output_rows;
        } else {
          plan.output.base = sp.device_output;
        }
        sp.launcher = std::make_unique<DeviceLauncher>();
        const auto power_capacity = (channel_state_.folding() ? incoming + sp.rows : 0) +
                                    (sp.any_source_needs_snr_power ? incoming * sp.max_steps : 0);
        sp.power_tasks.reserve(power_capacity);
        sp.launcher->prepare(sp.stream, sp.num_sources, sp.rows, power_capacity, [&] {
          GraphWindow initial{};
          describe_window(sp, plan, initial);
          receiver_kernels(*sp.launcher, sp, initial);
        });
      }
      if (config.runtime.cuda_graph_global || config.runtime.cuda_graph_window_samples) {
        sp.graph = std::make_unique<CudaWindowGraph>();
        sp.graph->prepare(capacity, config.runtime.cuda_graph_window_samples.value_or(0),
                          incoming, sp.rows, sp.stream, config.runtime.cuda_graph_global);
        if (config.runtime.cuda_graph_global) {
          ++graph_slots;
          max_rounds = std::max(max_rounds, 1 + (static_cast<int>(capacity) - 1) / sp.graph->limit);
          max_limit = std::max(max_limit, static_cast<unsigned>(sp.graph->limit));
          max_edges = std::max(max_edges, static_cast<unsigned>(incoming));
          max_rows = std::max(max_rows, static_cast<unsigned>(sp.rows));
          check(cudaStreamGetPriority(sp.stream, &graph_priority), "global graph stream priority");
        }
        std::cout << "event=cuda_graph node=" << node.id << " window_limit=" << sp.graph->limit
                  << " edges=" << incoming << " ports=" << sp.rows << "\n";
      }
      // Complete the initial upload before the first channel update.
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
    if (graph_slots) {
      global_ = std::make_unique<GlobalWindowGraph>();
      global_->prepare(graph_slots, max_limit, max_edges, max_rows, graph_priority, max_rounds);
    }
  }

  WindowSelector* window_selector(const std::string& id) override
  {
    auto it = superpose_states_.find(id);
    return it == superpose_states_.end() ? nullptr : it->second.launcher.get();
  }

  LauncherStats launcher_stats(const std::string& id) const override
  {
    const auto it = superpose_states_.find(id);
    return it != superpose_states_.end() && it->second.launcher ?
        it->second.launcher->stats() : LauncherStats{};
  }

  GraphStats graph_stats() const override
  {
    return global_ ? global_->stats() : GraphStats{};
  }

  void process_window(const std::string& dst_key,
                      ChannelWindow& window,
                      const std::vector<SuperpositionInput>& inputs,
                      const ModelConfig* rx_model,
                      std::uint64_t sample_rate_hz,
                      std::span<std::span<IqSample>> outputs) override
  {
    if (outputs.empty()) return;
    const ReceiverWindow one{dst_key, window, inputs, rx_model, sample_rate_hz, outputs};
    process_windows({&one, 1});
  }

  void process_windows(std::span<const ReceiverWindow> ready) override
  {
    if (ready.empty()) return;
    if (!global_) {
      for (const auto& r : ready) {
        if (!enqueue_window(r)) continue;
        auto& sp = superpose_states_.at(r.node);
        download(sp, r.window);
        finish_window(r, sp);
      }
      return;
    }
    // Preflight before queueing any work. Coverage is by node, never by
    // port. Two outstanding submissions for one node would alias its rings.
    for (std::size_t i = 0; i < ready.size(); ++i) {
      const auto& r = ready[i];
      if (!r.window.length || r.inputs.empty() || r.outputs.empty() || !superpose_states_.count(r.node)) {
        throw std::invalid_argument("global graph requires a ready receiving node");
      }
      for (std::size_t j = 0; j < i; ++j) {
        if (ready[j].node == r.node) throw std::invalid_argument("duplicate receiving node in graph");
      }
    }
    global_->submit([&] {
      for (const auto& r : ready) {
        if (!enqueue_window(r)) throw std::logic_error("missing global graph window");
      }
    }, [&](auto& receivers) {
      for (const auto& r : ready) receivers.push_back(superpose_states_.at(r.node).graph.get());
    });
    for (const auto& r : ready) download(superpose_states_.at(r.node), r.window);
    for (const auto& r : ready) finish_window(r, superpose_states_.at(r.node));
  }

private:
  bool enqueue_window(const ReceiverWindow& request)
  {
    const auto& [dst_key, window, inputs, rx_model, sample_rate_hz, outputs] = request;
    const auto call_start = std::chrono::steady_clock::now();
    if (outputs.empty()) return false;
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
    if (count == 0) return false;
    if (count != window.length) {
      throw std::runtime_error("CUDA output length differs from the selected window");
    }
    const auto* bound_rings = sp.host_tx_rings.empty() ? nullptr : sp.device_tx_rings;
    if (count > (bound_rings ? sp.tx_window_limit : sp.capacity)) {
      throw std::runtime_error("CUDA superposition batch exceeds preallocated capacity");
    }
    if (inputs.empty()) {
      for (const auto& row : outputs) {
        std::fill(row.begin(), row.end(), IqSample{});
      }
      return false;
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

    // With GPU filtering, edges sharing a source read the same window.
    // SNR-based noise uses one power estimate per active source. With host
    // staging, the CPU filters each edge and measures its filtered power.
    const int link_count = static_cast<int>(inputs.size());
    const bool pruning = channel_state_.pruning();
    const bool gpu_selection = !window.available.empty();
    if (gpu_selection && (!bound_rings || !selects_gpu_window(dst_key) ||
                          window.available.size() != sp.num_sources)) {
      throw std::runtime_error("CUDA window requires every bound TX port of " + dst_key);
    }
    // Advance phase and noise counters only by the completed sample count.
    const std::size_t step_count = gpu_selection ? 0 : count;
    const bool indexed_launch = gpu_selection && sp.launcher;
    sp.power_tasks.clear();
    const std::size_t sample_bytes = count * sizeof(IqSample);
    const std::size_t prep_threads = prep_executor_ ? prep_executor_->thread_count() : 1;

    for (std::size_t k = 0; k != inputs.size(); ++k) {
      const auto& edge = inputs[k];
      const auto& lane = window.lanes[k];
      const bool needs_span = bound_rings ? !gpu_selection && !lane.active && channel_state_.folding() : lane.needed;
      if (edge.model == nullptr || (needs_span && edge.samples.size() != count)) {
        throw std::runtime_error("CUDA superposition input is malformed");
      }
      if (sp.use_device_channel &&
          (edge.model->chain.empty() || edge.model->chain.front().type != ModelStepType::Tdl)) {
        throw std::runtime_error("CUDA device channel requires a leading TDL step");
      }
      if (edge.model->chain.size() > sp.max_steps) {
        throw std::runtime_error("CUDA superposition model chain exceeds preallocated capacity");
      }
      auto ls_it = link_slots_.find(edge.link_key);
      if (ls_it == link_slots_.end() || ls_it->second.model.channel == nullptr) {
        throw std::runtime_error("CUDA link state was not preallocated: " + edge.link_key);
      }
    }

    // A source is needed for channel processing if any of its edges is active.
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
        check(cudaMemcpyAsync(sp.device_active_row_begin, sp.host_active_row_begin.data(),
                              (sp.rows + 1) * sizeof(int), cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync active_row_begin H2D");
        if (!sp.host_active_edges.empty()) {
          check(cudaMemcpyAsync(sp.device_active_edges, sp.host_active_edges.data(),
                                sp.host_active_edges.size() * sizeof(int), cudaMemcpyHostToDevice,
                                sp.stream),
                "cudaMemcpyAsync active_edges H2D");
          if (!bound_rings) {
            check(cudaMemcpyAsync(sp.device_active_src_index, sp.host_active_src_index.data(),
                                  sp.host_active_src_index.size() * sizeof(int), cudaMemcpyHostToDevice,
                                  sp.stream),
                  "cudaMemcpyAsync active_src_index H2D");
          }
        }
        sp.active_layout_dirty = false;
      }
    }

    // Apply the window boundary to edge parameters and per-edge correlation weights.
    std::size_t device_state_refreshes = 0;
    for (std::size_t k = 0; k != inputs.size(); ++k) {
      auto& lms_for_snap = link_slots_.at(inputs[k].link_key).model;
      const WindowLink& window_link = window.links[window.lanes[k].link];
      PhysicalLinkRuntime& link = *window_link.runtime;
      const LinkSnapOutcome& outcome = window_link.outcome;
      const bool reactivated = window.lanes[k].reactivated;
      if (outcome.history_reset_required) {
        // Record this boundary even on pruned edges. A later reactivation
        // uploads it with the tap profile, leaving the TX ring untouched.
        sp.host_link_states[k].history_start = link.clock.slot_start_samples;
      }

      // The device copy of a lane's taps is rebuilt only for active edges when
      // taps changed or when the edge returns from pruning.
      if ((outcome.taps_changed || reactivated) && window.lanes[k].active &&
          sp.use_device_channel && sp.host_link_states[k].has_tdl) {
        ++device_state_refreshes;
        DeviceLinkState* d_state = sp.device_link_states + k;
        DeviceLinkState* h_state = &sp.host_link_states[k];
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
        } else {
          refresh_tap0_from_live(*h_state);
        }
        check(cudaMemcpyAsync(d_state, h_state, sizeof(DeviceLinkState),
                              cudaMemcpyHostToDevice, sp.stream),
              "snap-refresh H2D");
      }
      if (outcome.correlation_changed) {
        DeviceEdgeCorrelation& edge_corr = sp.host_edge_correlations[k];
        const EdgeCorrelationWeights& cw = lms_for_snap.channel->corr_weights;
        edge_corr.weight_count = cw.count;
        for (int c = 0; c != kMaxCorrelatedLanes; ++c) {
          if (c < cw.count) {
            edge_corr.weight_re[c] = cw.weights[static_cast<std::size_t>(c)].real();
            edge_corr.weight_im[c] = cw.weights[static_cast<std::size_t>(c)].imag();
          } else {
            edge_corr.weight_re[c] = 0.0F;
            edge_corr.weight_im[c] = 0.0F;
          }
        }
        sp.edge_corr_dirty[k] = 1;
      }
      const auto& state = sp.host_link_states[k];
      const bool refresh_constant = state.fading_enabled && state.f_d_max_hz == 0.0 &&
                                    (outcome.taps_changed || reactivated || sp.edge_corr_dirty[k]);
      if (window.lanes[k].active && sp.use_device_channel &&
          (sp.edge_corr_dirty[k] || refresh_constant)) {
        if (refresh_constant) refresh_stationary_taps(sp, k);
        check(cudaMemcpyAsync(sp.device_edge_correlations + k, &sp.host_edge_correlations[k],
                              sizeof(DeviceEdgeCorrelation), cudaMemcpyHostToDevice, sp.stream),
              "update edge fading H2D");
        sp.edge_corr_dirty[k] = 0;
      }
      // CPU staging already retains the input of active edges.
      if (!sp.use_device_channel && !window.lanes[k].active && lms_for_snap.has_tdl) {
        append_delay_samples(lms_for_snap.delay_line, inputs[k].samples);
      }
    }

    const int active_count = static_cast<int>(window.active_lanes);
    const std::size_t active_num_sources =
        pruning ? sp.host_active_source_first_edge.size() : sp.num_sources;

    // The GPU launcher uses the same clock address for every bound window.
    // Explicit spans still serve direct processor clients and packed inputs.
    const bool gpu_ring_in = sp.use_device_channel && !sp.zc_in;
    const bool direct_in =
        gpu_ring_in ||
        (sp.use_device_channel && sp.zc_direct_in &&
         active_num_sources <= static_cast<std::size_t>(kDeviceMaxDirectSources));
    DeviceSourceTable source_table;
    source_table.rings = bound_rings;
    sp.host_timing[0] = window.start;
    if (sp.launcher) {
      source_table.window_start = sp.device_timing;
      if (indexed_launch) source_table.selected_count = sp.launcher->selected_count();
    } else {
      source_table.start = window.start;
    }
    source_table.next_slot_start = sp.device_timing + 1;
    source_table.base = sp.device_source_iq;
    source_table.direct = direct_in ? 1 : 0;
    // Slot s of the per-source scratch (host_source_ptrs, host_source_power)
    // is packed source s. Without pruning that is the prepared source index;
    // with pruning it is the compacted index, so the SNR-power flag is looked
    // up through the prepared index of the source's first active edge.
    const auto original_source = [&](std::size_t s) -> std::size_t {
      if (!pruning) return s;
      const auto k = static_cast<std::size_t>(sp.host_active_source_first_edge[s]);
      return static_cast<std::size_t>(sp.host_link_states[k].src_index);
    };
    const auto source_needs_power = [&](std::size_t s) -> bool {
      return sp.source_needs_snr_power[original_source(s)];
    };
    if (sp.use_device_channel && !bound_rings) {
      if (!sp.host_explicit_history) reserve_explicit_history(sp);
      source_table.explicit_history = sp.device_explicit_history;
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
    }
    if (sp.use_device_channel) {
      if (direct_in) {
        if (sp.any_source_needs_snr_power && !gpu_selection) {
          const auto measure_power = [&](std::size_t s) {
            if (!source_needs_power(s)) return;
            const IqSample* samples = sp.host_source_ptrs[s];
            if (bound_rings) {
              const auto& ring = sp.host_tx_rings[original_source(s)];
              samples = ring.storage.data() + window.start % ring.capacity;
            }
            sp.host_source_power[s] = compute_signal_power(samples, count);
          };
          if (prep_executor_ && active_num_sources >= 2) {
            prep_executor_->parallel_for(active_num_sources, measure_power);
          } else {
            for (std::size_t s = 0; s < active_num_sources; ++s) {
              measure_power(s);
            }
          }
        }
      } else {
        // Mapped host memory only: the pack lands in memory the GPU reads.
        const auto copy_src = [](void* dst, const void* src, std::size_t bytes) {
          std::memcpy(dst, src, bytes);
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
    // The GPU channel evaluates the leading TDL directly. Only pack the
    // subsequent operations, keeping each operation in its original order.
    const int first_step = sp.use_device_channel ? 1 : 0;
    int total_steps = 0;
    for (int a = 0; a != active_count; ++a) {
      const int k = pruning ? sp.host_active_edges[static_cast<std::size_t>(a)] : a;
      const auto& edge = inputs[static_cast<std::size_t>(k)];
      auto& lms = link_slots_.at(edge.link_key).model;
      PhysicalLinkRuntime& link = *lms.channel->link;
      sp.host_timing[1 + a] =
          link.clock.slot_start_samples + static_cast<unsigned long long>(count);
      const int nsteps = static_cast<int>(edge.model->chain.size()) - first_step;
      sp.host_edge_step_offsets[static_cast<std::size_t>(a)] = total_steps;
      sp.host_edge_models[static_cast<std::size_t>(a)] = &lms;
      sp.host_step_meta[static_cast<std::size_t>(a)] = total_steps;                               // offset
      sp.host_step_meta[static_cast<std::size_t>(active_count) + static_cast<std::size_t>(a)] = nsteps; // count
      if (sp.use_device_channel) {
        // SNR-based noise uses one power measurement per active source.
        const auto src_idx = static_cast<std::size_t>(
            pruning ? sp.host_active_src_index[static_cast<std::size_t>(a)]
                    : sp.host_link_states[static_cast<std::size_t>(k)].src_index);
        const bool snr = source_needs_power(src_idx);
        const double pre_power = snr && !indexed_launch ? sp.host_source_power[src_idx] : 0.0;
        build_steps(lms, lms.channel->live, *edge.model, nullptr, step_count, sample_rate_hz, 0.0,
                    pre_power, indexed_launch && snr ? &sp.power_tasks : nullptr,
                    original_source(src_idx), sp.device_steps + total_steps);
        std::copy_n(lms.host_steps.begin() + first_step, nsteps, sp.host_steps.begin() + total_steps);
      }
      total_steps += nsteps;
    }

    // Pruning skips build_steps. Keep the oscillator aligned to sample time.
    if (pruning && sample_rate_hz != 0 && !gpu_selection) {
      for (std::size_t k = 0; k != inputs.size(); ++k) {
        if (window.lanes[k].active) {
          continue;
        }
        auto& lms = link_slots_.at(inputs[k].link_key).model;
        advance_steps(lms, lms.channel->live, *inputs[k].model, sample_rate_hz, count, false);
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

    // Publish gains independently of the eventual length. Only the device
    // reads IQ for a pruned edge, including a source with no active edges.
    const bool device_fold = indexed_launch && channel_state_.folding() && window.active_lanes < inputs.size();
    if (device_fold) {
      for (std::size_t k = 0; k < inputs.size(); ++k) {
        const auto& lane = window.lanes[k];
        if (lane.active) continue;
        const auto gain = lane.state->link->lane_gain[lane.state->lane_index];
        sp.power_tasks.push_back({WindowPower::Fold, static_cast<std::size_t>(sp.host_link_states[k].src_index),
                                  static_cast<std::size_t>(lane.rx_port), gain, 0, nullptr});
      }
    }
    const std::vector<double>& extra_noise_by_row = window.extra_noise_by_row;

    // Build the receiver model (applied once to the sum).
    int rx_steps = 0;
    const std::size_t rx_stride = sp.rx_step_capacity;
    if (rx_model != nullptr) {
      if (sp.rx_models.empty() || rx_model->chain.size() > sp.rx_models.front().step_capacity) {
        throw std::runtime_error("CUDA superposition rx_model chain exceeds preallocated capacity");
      }
      for (std::size_t r = 0; r != sp.rows; ++r) {
        build_steps(sp.rx_models[r], sp.rx_values, *rx_model, nullptr, step_count, sample_rate_hz,
                    extra_noise_by_row[r]);
        if (device_fold) {
          for (std::size_t j = 0; j < rx_model->chain.size(); ++j) {
            const auto& step = rx_model->chain[j];
            if (step.type != ModelStepType::Awgn) continue;
            const double base = param_or(step, "noise_power", -1.0);
            if (base < 0) continue;
            sp.power_tasks.push_back({WindowPower::Receiver, 0, r, 1, base,
                                      sp.device_rx_steps + r * rx_stride + j});
            break;
          }
        }
      }
      rx_steps = static_cast<int>(rx_model->chain.size());
    }

    const auto total_start = std::chrono::steady_clock::now();

    check(cudaEventRecord(sp.h2d_start, sp.stream), "cudaEventRecord superpose h2d_start");
    if (!sp.zc_in && sp.use_device_channel) {
      // The source samples are in their GPU rings already.
      if (active_count > 0) {
        check(cudaMemcpyAsync(sp.device_timing, sp.host_timing,
                              (1 + static_cast<std::size_t>(active_count)) * sizeof(unsigned long long),
                              cudaMemcpyHostToDevice, sp.stream),
              "cudaMemcpyAsync window start and active edge timing H2D");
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

    OutputRowTable out_rows;
    out_rows.selected_count = source_table.selected_count;
    if (sp.zc_direct) {
      // The previous completion event has released the mapped row table.
      out_rows.rows = sp.device_output_rows;
      auto** addresses = sp.mapped_output_rows ? sp.mapped_output_rows : out_rows.ptr;
      for (std::size_t r = 0; r != sp.rows; ++r) addresses[r] = outputs[r].data();
    } else {
      out_rows.base = sp.device_output;
    }
    const ReceiverPlan plan{static_cast<int>(count), active_count, rx_steps,
                            static_cast<float>(sample_rate_hz), pruning, source_table, out_rows};
    if (sp.launcher) {
      if (plan != *sp.plan) {
        GraphWindow changed{};
        describe_window(sp, plan, changed);
        sp.launcher->reconfigure([&] {
          receiver_kernels(*sp.launcher, sp, changed);
        });
        *sp.plan = plan;
      }
      if (indexed_launch) sp.launcher->publish_power(sp.power_tasks);
      sp.launcher->submit(window, bound_rings);
    } else {
      GraphWindow local{};
      auto& w = sp.graph ? *sp.graph->host : local;
      describe_window(sp, plan, w);
      CpuLauncher launcher{sp.stream};
      if (sp.graph) {
        sp.graph->launch(sp.stream, window.available);
      } else {
        receiver_kernels(launcher, sp, w);
      }
    }
    sp.call_start = call_start;
    sp.total_start = total_start;
    sp.state_refreshes = device_state_refreshes;
    sp.explicit_history = source_table.explicit_history != nullptr;
    return true;
  }

  static void download(CudaSuperposeState& sp, const ChannelWindow& window)
  {
    const auto sample_bytes = window.length * sizeof(IqSample);
    check(cudaEventRecord(sp.kernel_done, sp.stream), "cudaEventRecord superpose kernel_done");

    if (!sp.zc_out) {
      if (sp.launcher && !window.available.empty()) {
        // The length arrives with the completed IQ. Copy only valid samples
        // from each row, whose storage stride is the reserved limit.
        check(cudaEventSynchronize(sp.kernel_done), "wait for processed receiver rows");
        const auto bytes = sp.launcher->completed_length(window.length) * sizeof(IqSample);
        check(cudaMemcpy2DAsync(sp.host_output, sample_bytes, sp.device_output, sample_bytes,
                                bytes, sp.rows, cudaMemcpyDeviceToHost, sp.stream),
              "copy completed receiver samples");
      } else {
        check(cudaMemcpyAsync(sp.host_output, sp.device_output, sp.rows * sample_bytes,
                              cudaMemcpyDeviceToHost, sp.stream),
              "cudaMemcpyAsync superpose D2H");
      }
    }
    if (sp.graph) sp.graph->read_progress(sp.stream);
    check(cudaEventRecord(sp.d2h_done, sp.stream), "cudaEventRecord superpose d2h_done");
  }

  void finish_window(const ReceiverWindow& request, CudaSuperposeState& sp)
  {
    const auto& [dst_key, window, inputs, rx_model, sample_rate_hz, outputs] = request;
    const auto count = window.length;
    const bool gpu_selection = !window.available.empty();
    const bool gpu_ring_in = sp.use_device_channel && !sp.zc_in;
    const auto prep_threads = prep_executor_ ? prep_executor_->thread_count() : 1;
    check(cudaEventSynchronize(sp.d2h_done), "wait for receiving node output");
    if (sp.launcher) sp.launcher->complete(window);
    const auto iterations = sp.graph ? sp.graph->completed() : 0;
    window.gpu_iterations = sp.launcher && gpu_selection ? 1 : iterations;
    const auto out_start = std::chrono::steady_clock::now();
    if (gpu_selection) {
      if (sp.graph) window.length = sp.graph->host->progress.offset;
      for (std::size_t k = 0; k < inputs.size(); ++k) {
        auto& model = link_slots_.at(inputs[k].link_key).model;
        advance_steps(model, model.channel->live, *inputs[k].model, sample_rate_hz,
                      window.length, window.lanes[k].active);
      }
      if (rx_model) {
        for (auto& model : sp.rx_models) {
          advance_steps(model, sp.rx_values, *rx_model, sample_rate_hz, window.length, true);
        }
      }
    }
    if (sp.explicit_history) {
      // The GPU has finished reading the previous suffix. Keep one copy of
      // each port's new samples, including ports with no active edges.
      for (std::size_t s = 0; s < sp.num_sources; ++s) {
        append_delay_samples({sp.host_explicit_history + s * kTxHistorySamples, kTxHistorySamples},
                             inputs[sp.source_first_edge[s]].samples);
      }
    }
    if (!sp.zc_direct) {
      const auto valid_bytes = window.length * sizeof(IqSample);
      const std::size_t total_out_bytes = sp.rows * valid_bytes;
      if (prep_executor_ && total_out_bytes >= kMinParallelOutBytes) {
        const std::size_t max_chunks_per_row =
            std::max<std::size_t>(1, valid_bytes / kMinParallelChunkBytes);
        const std::size_t target_chunks = (prep_threads + sp.rows - 1) / sp.rows;
        const std::size_t chunks_per_row =
            std::max<std::size_t>(1, std::min(target_chunks, max_chunks_per_row));
        prep_executor_->parallel_for(
            sp.rows * chunks_per_row, [&](std::size_t task_idx) {
              const std::size_t r = task_idx / chunks_per_row;
              const std::size_t c = task_idx % chunks_per_row;
              const std::size_t begin = (c * window.length) / chunks_per_row;
              const std::size_t end = ((c + 1) * window.length) / chunks_per_row;
              if (end > begin) {
                std::memcpy(outputs[r].data() + begin,
                            sp.host_output + r * count + begin,
                            (end - begin) * sizeof(IqSample));
              }
            });
      } else {
        for (std::size_t r = 0; r != sp.rows; ++r) {
          const IqSample* row = sp.host_output + r * count;
          std::memcpy(outputs[r].data(), row, valid_bytes);
        }
      }
    }

    record_timings(sp.h2d_start, sp.h2d_done, sp.kernel_done, sp.d2h_done, sp.call_start, sp.total_start, out_start,
                   sp.use_device_channel, sp.zc_in || sp.zc_out || sp.zc_meta || sp.zc_direct_in,
                   sp.state_refreshes, gpu_ring_in, iterations);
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
                      bool gpu_ring, std::size_t iterations)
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
    last_timings_.cuda_graph_iterations = iterations;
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
      throw std::runtime_error(
          "input samples lie outside every GPU ring: with copied host memory, a node on the GPU channel path "
          "reads samples that register_gpu_ring() and copy_to_gpu_ring() placed in a GPU ring");
    }
    return *(it - 1);
  }

  // Pruned edges retain the oscillator but consume no noise samples.
  static void advance_steps(LinkModelState& state, const MutableParams& live,
                            const ModelConfig& model, std::uint64_t rate,
                            std::size_t count, bool active)
  {
    for (std::size_t s = 0; s != model.chain.size(); ++s) {
      if (model.chain[s].type == ModelStepType::Cfo && rate != 0) {
        const double increment = 2.0 * kPi * static_cast<double>(live.cfo_hz) / static_cast<double>(rate);
        state.phase_rad[s] = std::fmod(state.phase_rad[s] + increment * count, 2.0 * kPi);
      } else if (active && model.chain[s].type == ModelStepType::Awgn) {
        state.noise_counter[s] += count;
      }
    }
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
                   std::optional<double> precomputed_power = std::nullopt,
                   std::vector<WindowPower>* tasks = nullptr, std::size_t source = 0,
                   GpuStep* edge_steps = nullptr)
  {
    // For an indexed launch, track the coefficient of the unknown TX
    // power separately from accumulated absolute noise power.
    double signal_factor = 1.0;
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
          signal_factor *= static_cast<double>(factor) * factor;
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
          signal_factor *= static_cast<double>(factor) * factor;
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
            const double ratio = std::pow(10.0, snr_db / 10.0);
            noise_power = running_power / ratio;
            if (tasks) {
              // Indexed edges omit the leading TDL step in the device table.
              tasks->push_back({WindowPower::Snr, source, 0, signal_factor / ratio,
                                noise_power, edge_steps + (step_index - 1)});
              signal_factor += signal_factor / ratio;
            }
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
          // Keep model indices stable for phase and noise state. Only
          // host-staged nodes include this identity in the GPU step table.
          gpu_step = make_step(Scale, 1.0F, 0.0F);
          break;
      }
    }
  }

  std::unique_ptr<GlobalWindowGraph> global_;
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
