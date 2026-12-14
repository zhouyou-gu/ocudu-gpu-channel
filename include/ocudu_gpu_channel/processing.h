#pragma once

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/iq.h"
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace ocg {
struct BrokerLinkControl;
struct ChannelWindow;
class ChannelStateManager;
} // namespace ocg

// Channel-processing backend interface and selection.
//
// The emulator has two backends, each in its own translation unit:
//   - cuda_backend (cuda_backend.h / .cu): the PRIMARY target — GPU-accelerated
//     channel emulation built to scale to many concurrent gNB/UE links.
//   - cpu_backend  (cpu_backend.h / .cpp): the reference/fallback backend.
//
// Both implement the ChannelProcessor interface below. create_channel_processor()
// picks one from the topology's runtime.backend (CUDA by default).

namespace ocg {

struct ProcessorTimings {
  double h2d_us = 0.0;
  double kernel_us = 0.0;
  double d2h_us = 0.0;
  double gpu_process_us = 0.0;
  // True when the most recent CUDA process_superposition call dispatched
  // through the device-channel kernel (Phase 2 D2b path). False when it fell
  // back to host-side stage_link (CUDA path before Phase 2, or when a node
  // has any non-tdl-leading incoming edge). Tests assert this so a
  // regression in the dispatch gate can't silently revert to host staging
  // -- parity would still hold but the 183x perf win would be lost.
  bool used_device_channel = false;
  // True when the most recent CUDA call ran with runtime.cuda_host_memory
  // resolved to ZeroCopy: the kernels read and wrote mapped host memory, so
  // h2d_us covers only the small per-slot metadata and d2h_us is ~0.
  bool zero_copy = false;
  // Host-side parts of the same call, so a phase table accounts for all of it:
  //   host_prep_us: call entry -> first GPU enqueue (input packing into the
  //                 staging buffer, control snaps, model-chain builds)
  //   host_out_us:  staging output -> caller rows copy after the sync
  //   call_us:      the whole call (what the broker's process_us measures)
  // gpu_process_us runs from the first enqueue to the end, so it includes
  // host_out_us but not host_prep_us.
  double host_prep_us = 0.0;
  double host_out_us = 0.0;
  double call_us = 0.0;
  // True when the most recent CUDA call read its input samples from GPU rings.
  bool gpu_ring = false;
  // Lanes whose tap state on the device was rebuilt in the most recent CUDA
  // call. Each costs a copy from the device, a stream synchronisation and a
  // copy back.
  std::size_t device_state_refreshes = 0;
};

// One incoming lane of a superposition: the lane's channel model and the
// source port's current TX batch. `samples` is borrowed for the call only.
// A lane that the window does not need (ChannelWindow, WindowLane::needed)
// carries no samples; every needed lane carries the window's sample count.
//
// A lane is the (rx_port, tx_port) pair of one physical link. For a scalar
// 1x1 link there is exactly one lane and both indices are 0, which is the
// pre-MIMO meaning of "one incoming edge" -- the field names changed, the
// semantics for existing topologies did not.
struct SuperpositionInput {
  std::string link_key;
  const ModelConfig* model = nullptr;
  std::span<const IqSample> samples;
  // Which output row this lane accumulates into: the destination radio's
  // RX-port index. Every lane with the same rx_port sums into the same row.
  int rx_port = 0;
  // The source radio's TX-port index. Lanes sharing a tx_port read identical
  // input bytes, which is what the CUDA backend's source-dedup path keys on.
  int tx_port = 0;
};

class ChannelProcessor {
public:
  // `channel_state` is the channel state manager this processor reads its
  // channel state from: every physical link's values, pending channel
  // updates, and the decision which links are active. See channel_state.h.
  // The application owns it, and it must outlive the processor. A manager
  // serves one processor.
  explicit ChannelProcessor(ChannelStateManager& channel_state) : channel_state_(channel_state) {}
  virtual ~ChannelProcessor() = default;

  // prepare() must be called once for the whole topology before the first
  // window. It preallocates all per-link and per-node state, so windows can
  // then be processed concurrently from different threads as long as each
  // thread uses a distinct dst_key (one producer thread per destination node,
  // in the broker).
  virtual void prepare(const TopologyConfig& config) = 0;

  // Processes every incoming lane of destination node `dst_key` through its
  // own channel model and accumulates it into the output row named by that
  // lane's `rx_port`, then applies the node's optional receiver model
  // `rx_model` (a thermal-noise floor) once per row -- writing the node's
  // received signal (desired + interference + crosstalk + noise) into
  // `outputs`. `rx_model` may be null. On the CUDA backend the per-lane
  // shaping, the summation, and the receiver model all run on the GPU in a
  // single fused launch.
  //
  // Every row in `outputs` must be the same length, and that length is the
  // per-lane sample count. `outputs.size()` is the destination radio's RX
  // port count Nr; a scalar destination passes one row and every lane's
  // rx_port is 0, which is exactly the pre-MIMO behaviour.
  //
  // Single-lane processing is just the N=1 case: pass a one-element inputs
  // list with rx_model = nullptr.
  //
  // This is one whole window for a caller that already holds the samples. It
  // makes the four calls of a window in order: the channel state manager's
  // begin_window and fold, then process_window, then complete_window. The
  // broker makes the same four calls itself, because the channel state
  // manager decides the window's time before the broker reads the samples.
  void process_superposition(const std::string& dst_key,
                             const std::vector<SuperpositionInput>& inputs,
                             const ModelConfig* rx_model,
                             std::uint64_t sample_rate_hz,
                             std::span<std::span<IqSample>> outputs);

  // The backend's part of a window: shapes every active lane of `window`
  // through its model, sums the lanes per RX port, and applies the receiver
  // model with the noise that pruned lanes added. `window` is what the channel
  // state manager's begin_window returned for `inputs`, after fold. The
  // backend changes no channel state.
  virtual void process_window(const std::string& dst_key,
                              ChannelWindow& window,
                              const std::vector<SuperpositionInput>& inputs,
                              const ModelConfig* rx_model,
                              std::uint64_t sample_rate_hz,
                              std::span<std::span<IqSample>> outputs) = 0;

  // Single-row adapter for scalar destinations: the same window with Nr = 1.
  void process_superposition(const std::string& dst_key,
                             const std::vector<SuperpositionInput>& inputs,
                             const ModelConfig* rx_model,
                             std::uint64_t sample_rate_hz,
                             std::span<IqSample> output)
  {
    std::span<IqSample> rows[1] = {output};
    process_superposition(dst_key, inputs, rx_model, sample_rate_hz,
                          std::span<std::span<IqSample>>(rows));
  }

  // GPU rings. A GPU ring holds the samples of `storage` at the same positions
  // in GPU memory. reads_gpu_ring() is true for a node whose windows read each
  // input window from the GPU ring of the storage its samples lie in; such a
  // window copies no input samples to the GPU, and input samples outside every
  // GPU ring are an error. It is known after prepare() and does not change.
  // The caller copies samples to the GPU ring with copy_to_gpu_ring() before a
  // window reads them; the call returns when they are in GPU memory.
  // register_gpu_ring() and release_gpu_rings() are called while no window
  // runs; copy_to_gpu_ring() may run from one thread per GPU ring alongside
  // windows. `storage` must stay in place until release_gpu_rings(), and two
  // storages must not overlap. A backend without GPU memory has no GPU ring:
  // no node reads one, it refuses to register or copy, and has nothing to
  // release.
  virtual bool reads_gpu_ring(const std::string& /*dst_key*/) const { return false; }
  virtual void register_gpu_ring(std::span<const IqSample> /*storage*/)
  {
    throw std::runtime_error(std::string("the ") + backend_name() + " backend has no GPU ring");
  }
  virtual void copy_to_gpu_ring(std::span<const IqSample> /*samples*/)
  {
    throw std::runtime_error(std::string("the ") + backend_name() + " backend has no GPU ring");
  }
  virtual void release_gpu_rings() {}

  virtual ProcessorTimings last_timings() const = 0;
  virtual const char* backend_name() const = 0;

  // The channel state manager given at construction.
  ChannelStateManager& channel_state() { return channel_state_; }

protected:
  ChannelStateManager& channel_state_;
};

// Returns the model steps in `config` the CUDA backend cannot run; empty when
// the topology is fully GPU-supported. Today every shipped step type
// (path_loss, awgn, phase, cfo, tdl) is GPU-supported, but `tdl` must lead the
// chain (it runs host-side during staging); a non-leading tdl is reported here.
std::vector<std::string> validate_cuda_support(const TopologyConfig& config);

// Same idea for the CPU backend: returns the model steps the CPU chain loop
// has no handler for. Today the CPU loop handles every step type at any
// position; this returns an empty vector for well-formed topologies. Exposed
// so external builders of TopologyConfig can pre-check.
std::vector<std::string> validate_cpu_support(const TopologyConfig& config);

// Builds the processor for config.runtime.backend (Backend::Cuda by default)
// and prepares it, which registers the topology's links in `channel_state`.
std::unique_ptr<ChannelProcessor> create_channel_processor(const TopologyConfig& config,
                                                           ChannelStateManager& channel_state);

} // namespace ocg
