#pragma once

#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/processing.h"
#include "device_steps.cuh"
#include "ocudu_gpu_channel/interference_pruning.h"
#include <cuda.h>
#include <cuda_runtime.h>
#include <cuda/atomic>
#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>
#include <vector>

namespace ocg {
namespace {

// Power-dependent noise uses only the samples selected by the GPU. The
// active-edge SNR term is affine in TX power. Folded power is accumulated
// separately per RX port and added to its first absolute noise step.
struct WindowPower {
  enum Kind { Fold, Receiver, Snr } kind;
  std::size_t source, row;
  double factor, base;
  GpuStep* step;
  bool operator==(const WindowPower&) const = default;
};

#if CUDART_VERSION >= 12080
// The indexed path publishes the input counts and edits in one command.
// The separate selection request is only for CPU-staged IQ.
enum : unsigned { idle = 0, ready = 1, indexed_request = 1u << 31,
                  select_requested = ~1u, stop_requested = ~0u };

struct IndexedWindow {
  std::uint64_t start, limit;
  const DeviceTxRing* rings;
  const WindowPower* power;
  std::size_t tasks;
  // One available count per source follows. The power table persists across windows.
};

struct WindowRequest {
  std::uint64_t start, limit;
  // One absolute arrival clock per distinct TX port follows the header.
};

struct LaunchStatus {
  unsigned long long completed;
  int error;
  std::uint64_t length;
};

struct LaunchSlot {
  unsigned signal;
  bool pending;
  LaunchStatus status;
};

// Each edit changes one kernel property. Argument bytes follow the header.
struct KernelEdit {
  enum class Kind { Enable, Grid, Argument };
  cudaGraphDeviceNode_t node;
  Kind kind;
  dim3 grid;
  std::size_t offset, bytes;
};

__host__ __device__ constexpr std::size_t edit_size(std::size_t bytes)
{
  constexpr auto alignment = alignof(KernelEdit);
  return sizeof(KernelEdit) + (bytes + alignment - 1) / alignment * alignment;
}

// Complete all data-dependent parameters on the device before the tail
// launch. Ring prefixes make even a wrapping input contiguous.
__device__ void select_and_measure(LaunchSlot* slot, const IndexedWindow& w,
                                   std::size_t sources, std::size_t rows)
{
  const auto* available = reinterpret_cast<const std::size_t*>(&w + 1);
  auto length = w.limit;
  for (std::size_t s = 0; s < sources; ++s) {
    if (available[s] < length) length = available[s];
  }
  slot->status.length = length;
  if (!length || !w.tasks) return;
  auto* folded = reinterpret_cast<double*>(slot + 1);
  for (std::size_t r = 0; r < rows; ++r) folded[r] = 0;
  for (std::size_t k = 0; k < w.tasks; ++k) {
    const auto& task = w.power[k];
    double power = 0;
    if (task.kind == WindowPower::Receiver) {
      power = folded[task.row];
    } else {
      const auto ring = w.rings[task.source];
      const auto* data = ring.data + w.start % ring.capacity;
      const auto probes = task.kind == WindowPower::Fold && length > kPrunePowerProbes
                              ? kPrunePowerProbes : length;
      for (std::size_t j = 0; j < probes; ++j) {
        const auto x = data[probes == length ? j : (j * length) / probes];
        const double i = x.i, q = x.q;
        power += i * i + q * q;
      }
      power = power / probes * task.factor;
      if (task.kind == WindowPower::Fold) {
        folded[task.row] += power;
        continue;
      }
    }
    task.step->a = static_cast<float>(sqrt((task.base + power) * 0.5));
  }
}

// The controller executes first at startup and then as the tail of every
// work graph. Re-entry is the completion boundary for all ports of a node.
__global__ void receiver_launcher(LaunchSlot* slot, const unsigned char* edits, cudaGraphExec_t work,
                                  std::size_t sources, std::size_t rows)
{
  cuda::atomic_ref<unsigned, cuda::thread_scope_system> signal(slot->signal);
  if (slot->pending) {
    slot->pending = false;
    ++slot->status.completed;
    signal.store(idle, cuda::memory_order_release);
  }
  unsigned request;
  for (;;) {
    while ((request = signal.load(cuda::memory_order_acquire)) == idle) __nanosleep(512);
    if (request != select_requested) break;

    const auto* window = reinterpret_cast<const WindowRequest*>(edits);
    const auto* arrived = reinterpret_cast<const std::uint64_t*>(window + 1);
    auto length = window->limit;
    for (std::size_t s = 0; s < sources; ++s) {
      const auto available = arrived[s] - window->start;
      if (available < length) length = available;
    }
    // Host staging needs the count to materialize the input spans.
    slot->status.length = length;
    signal.store(idle, cuda::memory_order_release);
  }
  if (request == stop_requested) {
    signal.store(idle, cuda::memory_order_release);
    return;
  }

  const bool indexed = (request & indexed_request) != 0;
  request &= ~indexed_request;
  cudaError_t err = cudaSuccess;
  for (unsigned i = ready; i < request && !err; ++i) {
    const auto& edit = *reinterpret_cast<const KernelEdit*>(edits);
    switch (edit.kind) {
      case KernelEdit::Kind::Enable:
        err = cudaGraphKernelNodeSetEnabled(edit.node, edit.grid.x != 0);
        break;
      case KernelEdit::Kind::Grid:
        err = cudaGraphKernelNodeSetGridDim(edit.node, edit.grid);
        break;
      case KernelEdit::Kind::Argument:
        err = cudaGraphKernelNodeSetParam(edit.node, edit.offset, edits + sizeof(KernelEdit), edit.bytes);
        break;
    }
    edits += edit_size(edit.bytes);
  }
  if (!err && indexed) {
    select_and_measure(slot, *reinterpret_cast<const IndexedWindow*>(edits), sources, rows);
    // The broker admits only positive snapshots. Never execute stale work
    // on an invalid publication.
    if (!slot->status.length) err = cudaErrorInvalidValue;
  }
  if (!err) err = cudaGraphLaunch(work, cudaStreamGraphTailLaunch);
  if (!err) err = cudaGraphLaunch(cudaGetCurrentGraphExec(), cudaStreamGraphTailLaunch);
  if (err) {
    slot->status.error = static_cast<int>(err);
    signal.store(idle, cuda::memory_order_release);
    return;
  }
  slot->pending = true;
}

class DeviceLauncher final : public WindowSelector {
  struct Layout {
    cudaGraphDeviceNode_t node;
    std::vector<std::size_t> offsets;
    std::vector<unsigned char> arguments;
    dim3 grid;
    bool enabled = true;
  };
  std::vector<Layout> layouts_;
  std::size_t capacity_ = 0, used_ = 0, index_ = 0, sources_ = 0, rows_ = 0;
  unsigned edits_ = 0;
  cudaStream_t io_ = nullptr, loop_ = nullptr;
  cudaGraph_t work_ = nullptr, control_ = nullptr;
  cudaGraphExec_t work_exec_ = nullptr, control_exec_ = nullptr;
  cudaGraphNode_t last_ = nullptr;
  unsigned char *host_ = nullptr, *commands_ = nullptr;
  WindowPower* power_ = nullptr;
  std::vector<WindowPower> published_power_;
  std::size_t power_capacity_ = 0;
  LaunchSlot* slot_ = nullptr;
  LaunchStatus* result_ = nullptr;
  LauncherStats stats_;
  bool running_ = false;

  static void check(cudaError_t e, const char* op)
  {
    if (e != cudaSuccess) throw std::runtime_error(std::string(op) + ": " + cudaGetErrorString(e));
  }
  static void check(CUresult e, const char* op)
  {
    if (e == CUDA_SUCCESS) return;
    const char* text = nullptr;
    cuGetErrorString(e, &text);
    throw std::runtime_error(std::string(op) + ": " + (text ? text : "CUDA driver error"));
  }
  CUdeviceptr signal() const { return reinterpret_cast<CUdeviceptr>(&slot_->signal); }

  void append(const Layout& layout, KernelEdit::Kind kind, dim3 grid,
              std::size_t offset = 0, std::size_t bytes = 0)
  {
    if (edit_size(bytes) > capacity_ - used_ || edits_ >= indexed_request - ready - 2) {
      throw std::logic_error("receiver graph edit capacity exceeded");
    }
    new (host_ + used_) KernelEdit{layout.node, kind, grid, offset, bytes};
    if (bytes) std::memcpy(host_ + used_ + sizeof(KernelEdit), layout.arguments.data() + offset, bytes);
    used_ += edit_size(bytes);
    ++edits_;
  }

public:
  DeviceLauncher() = default;
  DeviceLauncher(const DeviceLauncher&) = delete;
  DeviceLauncher& operator=(const DeviceLauncher&) = delete;
  ~DeviceLauncher()
  {
    stop();
    if (control_exec_) cudaGraphExecDestroy(control_exec_);
    if (work_exec_) cudaGraphExecDestroy(work_exec_);
    if (control_) cudaGraphDestroy(control_);
    if (work_) cudaGraphDestroy(work_);
    if (loop_) cudaStreamDestroy(loop_);
    if (slot_) cudaFree(slot_);
    if (commands_) cudaFree(commands_);
    if (host_) cudaFreeHost(host_);
    if (result_) cudaFreeHost(result_);
  }

  // Build the configured sequence once. Compare individual CUDA arguments
  // only when the manager or a buffer binding changes the launch plan.
  template<class... Args>
  void kernel(void* fn, dim3 grid, unsigned threads, Args... args)
  {
    void* values[] = {&args...};
    if (!host_) {
      cudaKernelNodeParams p{};
      p.func = fn;
      p.gridDim = grid.x ? grid : dim3(1);
      p.blockDim = dim3(threads);
      p.kernelParams = values;
      cudaGraphNode_t node;
      check(cudaGraphAddKernelNode(&node, work_, last_ ? &last_ : nullptr, last_ ? 1 : 0, &p),
            "add receiver kernel");
      last_ = node;
      cudaKernelNodeAttrValue attr{};
      attr.deviceUpdatableKernelNode.deviceUpdatable = 1;
      constexpr auto key = cudaKernelNodeAttributeDeviceUpdatableKernelNode;
      check(cudaGraphKernelNodeSetAttribute(node, key, &attr), "enable device kernel updates");
      check(cudaGraphKernelNodeGetAttribute(node, key, &attr), "get device kernel handle");
      auto& layout = layouts_.emplace_back();
      layout.node = attr.deviceUpdatableKernelNode.devNode;
      layout.grid = p.gridDim;
      capacity_ += 2 * edit_size(0); // enable and grid
      for (auto size : {sizeof(Args)...}) {
        std::size_t offset, actual;
        check(cudaFuncGetParamInfo(fn, layout.offsets.size(), &offset, &actual), "get argument layout");
        if (actual != size) throw std::logic_error("receiver kernel argument size mismatch");
        layout.arguments.resize(offset + actual);
        std::memcpy(layout.arguments.data() + offset, values[layout.offsets.size()], actual);
        layout.offsets.push_back(offset);
        capacity_ += edit_size(actual);
      }
      return;
    }
    if (index_ >= layouts_.size()) throw std::logic_error("unexpected receiver kernel");
    auto& layout = layouts_[index_++];
    if (layout.enabled != (grid.x != 0)) {
      append(layout, KernelEdit::Kind::Enable, grid);
      layout.enabled = grid.x != 0;
    }
    // Retain the last executed grid and arguments while disabled. Compare
    // them on reactivation even if the edge count returned to its old value.
    if (!layout.enabled) return;
    if (grid.x != layout.grid.x || grid.y != layout.grid.y || grid.z != layout.grid.z) {
      append(layout, KernelEdit::Kind::Grid, grid);
      layout.grid = grid;
    }
    std::size_t i = 0;
    for (auto size : {sizeof(Args)...}) {
      const auto offset = layout.offsets[i];
      auto* cached = layout.arguments.data() + offset;
      if (std::memcmp(cached, values[i], size)) {
        std::memcpy(cached, values[i], size);
        append(layout, KernelEdit::Kind::Argument, grid, offset, size);
      }
      ++i;
    }
  }

  template<class Describe>
  void reconfigure(Describe describe)
  {
    describe();
    if (index_ != layouts_.size()) throw std::logic_error("incomplete receiver kernel sequence");
    index_ = 0;
  }

  template<class Describe>
  void prepare(cudaStream_t io, std::size_t sources, std::size_t rows,
               std::size_t power_capacity, Describe describe)
  {
    io_ = io;
    int priority;
    check(cudaStreamGetPriority(io, &priority), "get receiver stream priority");
    check(cudaStreamCreateWithPriority(&loop_, cudaStreamNonBlocking, priority), "create launch stream");
    check(cudaGraphCreate(&work_, 0), "create receiver graph");
    describe();
    sources_ = sources;
    rows_ = rows;
    capacity_ += sizeof(IndexedWindow) + sources * sizeof(std::size_t);
    power_capacity_ = power_capacity;
    published_power_.reserve(power_capacity);
    check(cudaMallocHost(&host_, capacity_), "allocate host graph edits");
    std::memset(host_, 0, capacity_);
    check(cudaMalloc(&commands_, capacity_ + power_capacity * sizeof(WindowPower)), "allocate device graph edits");
    power_ = reinterpret_cast<WindowPower*>(commands_ + capacity_);
    check(cudaMallocHost(&result_, sizeof(LaunchStatus) + rows * sizeof(double)), "allocate launch result");
    check(cudaMalloc(&slot_, sizeof(LaunchSlot) + rows * sizeof(double)), "allocate launch slot");
    check(cudaMemsetAsync(slot_, 0, sizeof(LaunchSlot), loop_), "clear launch slot");
    constexpr auto flags = cudaGraphInstantiateFlagDeviceLaunch;
    check(cudaGraphInstantiate(&work_exec_, work_, flags), "instantiate receiver graph");
    check(cudaGraphUpload(work_exec_, loop_), "upload receiver graph");

    check(cudaGraphCreate(&control_, 0), "create launcher graph");
    void* args[] = {&slot_, &commands_, &work_exec_, &sources_, &rows_};
    cudaKernelNodeParams p{};
    p.func = reinterpret_cast<void*>(receiver_launcher);
    p.gridDim = p.blockDim = dim3(1);
    p.kernelParams = args;
    cudaGraphNode_t node;
    check(cudaGraphAddKernelNode(&node, control_, nullptr, 0, &p), "add GPU launcher");
    check(cudaGraphInstantiate(&control_exec_, control_, flags), "instantiate GPU launcher");
    check(cudaGraphUpload(control_exec_, loop_), "upload GPU launcher");
    check(cudaStreamSynchronize(loop_), "finish launcher preparation");
  }

  void start()
  {
    if (!running_) {
      check(cudaGraphLaunch(control_exec_, loop_), "start GPU launcher");
      running_ = true;
      ++stats_.host_starts;
    }
  }

  std::size_t select(std::uint64_t start_index, std::size_t limit,
                     std::span<const SampleClock* const> arrivals) override
  {
    if (arrivals.size() != sources_) throw std::logic_error("TX clocks do not match receiver inputs");
    auto* window = new (host_) WindowRequest{start_index, limit};
    auto* values = reinterpret_cast<std::uint64_t*>(window + 1);
    for (std::size_t s = 0; s < sources_; ++s) {
      values[s] = arrivals[s]->load();
      if (values[s] < start_index) throw std::runtime_error("arrival clock behind receiver window");
    }
    start();
    check(cudaMemcpyAsync(commands_, host_, sizeof(WindowRequest) + sources_ * sizeof(*values),
                          cudaMemcpyHostToDevice, io_), "send TX clocks");
    check(cuStreamWriteValue32(io_, signal(), select_requested, 0), "publish TX clocks");
    check(cuStreamWaitValue32(io_, signal(), idle, CU_STREAM_WAIT_VALUE_EQ), "wait for GPU window");
    check(cudaMemcpyAsync(result_, &slot_->status, sizeof(LaunchStatus), cudaMemcpyDeviceToHost, io_),
          "read GPU window");
    check(cudaStreamSynchronize(io_), "finish GPU window selection");
    if (result_->length) ++stats_.selected_windows;
    else ++stats_.empty_selections;
    return result_->length;
  }

  const std::uint64_t* selected_count() const { return &slot_->status.length; }

  // Publish the channel-dependent table only on change. The receiver
  // stream orders this copy before the next input publication. The table
  // remains immutable until all ports have completed that window.
  void publish_power(std::span<const WindowPower> tasks)
  {
    if (std::equal(tasks.begin(), tasks.end(), published_power_.begin(), published_power_.end())) return;
    if (tasks.size() > power_capacity_) throw std::logic_error("receiver power table capacity exceeded");
    published_power_.assign(tasks.begin(), tasks.end());
    if (!tasks.empty()) {
      check(cudaMemcpyAsync(power_, published_power_.data(), tasks.size_bytes(), cudaMemcpyHostToDevice, io_),
            "publish receiver power table");
    }
  }

  void submit(const ChannelWindow& window, const DeviceTxRing* rings)
  {
    const bool indexed = !window.available.empty();
    if (indexed) {
      const auto bytes = sizeof(IndexedWindow) + sources_ * sizeof(std::size_t);
      if (!rings || window.available.size() != sources_ || bytes > capacity_ - used_) {
        throw std::logic_error("invalid indexed receiver publication");
      }
      auto* request = new (host_ + used_) IndexedWindow{window.start, window.length, rings, power_, published_power_.size()};
      auto* counts = reinterpret_cast<std::size_t*>(request + 1);
      std::memcpy(counts, window.available.data(), sources_ * sizeof(*counts));
      used_ += bytes;
    }
    start();
    // Publish only after all preceding input and parameter transfers. Order
    // output copies and the receiver's existing event after GPU completion.
    if (used_) {
      check(cudaMemcpyAsync(commands_, host_, used_, cudaMemcpyHostToDevice, io_), "send receiver inputs");
    }
    if (edits_) {
      ++stats_.updated_windows;
      stats_.kernel_edits += edits_;
    }
    const auto request = (indexed ? indexed_request : 0u) | (ready + edits_);
    check(cuStreamWriteValue32(io_, signal(), request, 0), "publish receiver inputs");
    edits_ = 0;
    used_ = 0;
    check(cuStreamWaitValue32(io_, signal(), idle, CU_STREAM_WAIT_VALUE_EQ), "order receiver output");
    check(cudaMemcpyAsync(result_, &slot_->status, sizeof(LaunchStatus), cudaMemcpyDeviceToHost, io_),
          "read launch status");
    if (indexed && !published_power_.empty()) {
      check(cudaMemcpyAsync(result_ + 1, slot_ + 1, rows_ * sizeof(double), cudaMemcpyDeviceToHost, io_),
            "read folded power for telemetry");
    }
  }

  std::size_t completed_length(std::size_t limit) const
  {
    check(static_cast<cudaError_t>(result_->error), "GPU receiver launch");
    if (!result_->length || result_->length > limit) {
      throw std::runtime_error("invalid GPU-completed window length");
    }
    return result_->length;
  }

  void complete(ChannelWindow& window)
  {
    check(static_cast<cudaError_t>(result_->error), "GPU receiver launch");
    if (result_->completed != stats_.completed_windows + 1) {
      throw std::runtime_error("unexpected GPU receiver completion count");
    }
    stats_.completed_windows = result_->completed;
    if (!window.available.empty()) {
      window.length = completed_length(window.length);
      ++stats_.selected_windows;
      if (!published_power_.empty()) std::memcpy(window.extra_noise_by_row.data(), result_ + 1, rows_ * sizeof(double));
    }
  }

  LauncherStats stats() const { return stats_; }

  void stop() noexcept
  {
    if (!running_) return;
    cuStreamWriteValue32(io_, signal(), stop_requested, 0);
    cudaStreamSynchronize(loop_);
    running_ = false;
  }
};
#else
class DeviceLauncher final : public WindowSelector {
public:
  template<class Describe> void prepare(cudaStream_t, std::size_t, std::size_t, std::size_t, Describe)
  {
    throw std::runtime_error("runtime.cuda_launcher: gpu requires CUDA Toolkit 12.8 or later");
  }
  std::size_t select(std::uint64_t, std::size_t, std::span<const SampleClock* const>) override
  {
    throw std::runtime_error("GPU window selection requires CUDA Toolkit 12.8 or later");
  }
  template<class Describe> void reconfigure(Describe) {}
  template<class... Args> void kernel(Args...) {}
  const std::uint64_t* selected_count() const { return nullptr; }
  void publish_power(std::span<const WindowPower>) {}
  void submit(const ChannelWindow&, const DeviceTxRing*) {}
  std::size_t completed_length(std::size_t) const { return 0; }
  void complete(ChannelWindow&) {}
  LauncherStats stats() const { return {}; }
  void stop() {}
};
#endif

} // namespace
} // namespace ocg
