#pragma once

#include "ocudu_gpu_channel/processing.h"
#include <cuda.h>
#include <cuda_runtime.h>
#include <cuda/atomic>
#include <cstring>
#include <new>
#include <stdexcept>
#include <vector>

namespace ocg {
namespace {

// A receiver owns one command buffer. The CPU never overwrites it before
// the existing output completion event, including for mapped output.
#if CUDART_VERSION >= 12080
// The signal is zero while idle, otherwise one plus the number of edits.
// A steady-state window needs only the ready signal.
enum : unsigned { idle = 0, ready = 1, stop_requested = ~0u };

struct LaunchStatus {
  unsigned long long completed;
  int error;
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

// The controller executes first at startup and then as the tail of every
// work graph. Re-entry is the completion boundary for all ports of a node.
__global__ void receiver_launcher(LaunchSlot* slot, const unsigned char* edits, cudaGraphExec_t work)
{
  cuda::atomic_ref<unsigned, cuda::thread_scope_system> signal(slot->signal);
  if (slot->pending) {
    slot->pending = false;
    ++slot->status.completed;
    signal.store(idle, cuda::memory_order_release);
  }
  unsigned request;
  while ((request = signal.load(cuda::memory_order_acquire)) == idle) __nanosleep(512);
  if (request == stop_requested) {
    signal.store(idle, cuda::memory_order_release);
    return;
  }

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
  if (!err) err = cudaGraphLaunch(work, cudaStreamGraphTailLaunch);
  if (!err) err = cudaGraphLaunch(cudaGetCurrentGraphExec(), cudaStreamGraphTailLaunch);
  if (err) {
    slot->status.error = static_cast<int>(err);
    signal.store(idle, cuda::memory_order_release);
    return;
  }
  slot->pending = true;
}

class DeviceLauncher {
  struct Layout {
    cudaGraphDeviceNode_t node;
    std::vector<std::size_t> offsets;
    std::vector<unsigned char> arguments;
    dim3 grid;
    bool enabled = true;
  };
  std::vector<Layout> layouts_;
  std::size_t capacity_ = 0, used_ = 0, index_ = 0;
  unsigned edits_ = 0;
  cudaStream_t io_ = nullptr, loop_ = nullptr;
  cudaGraph_t work_ = nullptr, control_ = nullptr;
  cudaGraphExec_t work_exec_ = nullptr, control_exec_ = nullptr;
  cudaGraphNode_t last_ = nullptr;
  unsigned char *host_ = nullptr, *commands_ = nullptr;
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
    if (edit_size(bytes) > capacity_ - used_ || edits_ >= stop_requested - ready - 1) {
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
  void prepare(cudaStream_t io, Describe describe)
  {
    io_ = io;
    int priority;
    check(cudaStreamGetPriority(io, &priority), "get receiver stream priority");
    check(cudaStreamCreateWithPriority(&loop_, cudaStreamNonBlocking, priority), "create launch stream");
    check(cudaGraphCreate(&work_, 0), "create receiver graph");
    describe();
    check(cudaMallocHost(&host_, capacity_), "allocate host graph edits");
    std::memset(host_, 0, capacity_);
    check(cudaMalloc(&commands_, capacity_), "allocate device graph edits");
    check(cudaMallocHost(&result_, sizeof(LaunchStatus)), "allocate launch result");
    check(cudaMalloc(&slot_, sizeof(LaunchSlot)), "allocate launch slot");
    check(cudaMemsetAsync(slot_, 0, sizeof(LaunchSlot), loop_), "clear launch slot");
    constexpr auto flags = cudaGraphInstantiateFlagDeviceLaunch;
    check(cudaGraphInstantiate(&work_exec_, work_, flags), "instantiate receiver graph");
    check(cudaGraphUpload(work_exec_, loop_), "upload receiver graph");

    check(cudaGraphCreate(&control_, 0), "create launcher graph");
    void* args[] = {&slot_, &commands_, &work_exec_};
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

  void submit()
  {
    if (!running_) {
      check(cudaGraphLaunch(control_exec_, loop_), "start GPU launcher");
      running_ = true;
      ++stats_.host_starts;
    }
    // Publish only after all preceding input and parameter transfers. Order
    // output copies and the receiver's existing event after GPU completion.
    if (edits_) {
      check(cudaMemcpyAsync(commands_, host_, used_, cudaMemcpyHostToDevice, io_), "send graph edits");
      ++stats_.updated_windows;
      stats_.kernel_edits += edits_;
    }
    check(cuStreamWriteValue32(io_, signal(), ready + edits_, 0), "publish receiver window");
    edits_ = 0;
    used_ = 0;
    check(cuStreamWaitValue32(io_, signal(), idle, CU_STREAM_WAIT_VALUE_EQ), "order receiver output");
    check(cudaMemcpyAsync(result_, &slot_->status, sizeof(LaunchStatus), cudaMemcpyDeviceToHost, io_),
          "read launch status");
  }

  void complete()
  {
    check(static_cast<cudaError_t>(result_->error), "GPU receiver launch");
    if (result_->completed != stats_.completed_windows + 1) {
      throw std::runtime_error("unexpected GPU receiver completion count");
    }
    stats_.completed_windows = result_->completed;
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
class DeviceLauncher {
public:
  template<class Describe> void prepare(cudaStream_t, Describe)
  {
    throw std::runtime_error("runtime.cuda_launcher: gpu requires CUDA Toolkit 12.8 or later");
  }
  template<class Describe> void reconfigure(Describe) {}
  template<class... Args> void kernel(Args...) {}
  void submit() {}
  void complete() {}
  LauncherStats stats() const { return {}; }
  void stop() {}
};
#endif

} // namespace
} // namespace ocg
