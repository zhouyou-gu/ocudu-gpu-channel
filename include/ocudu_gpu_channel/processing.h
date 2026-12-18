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
class WindowSelector;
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
  // Number of edge parameter uploads in the most recent CUDA window.
  std::size_t device_state_refreshes = 0;
  // Completed K1/K2 iterations reported by the device for this submission.
  // Zero denotes stream execution without a CUDA graph.
  std::size_t cuda_graph_iterations = 0;
};

// One incoming lane of a superposition. When present, the borrowed samples
// cover exactly the selected window.
//
// A lane is the (rx_port, tx_port) pair of one physical link. For a scalar
// 1x1 link there is exactly one lane and both indices are 0, which is the
// pre-MIMO meaning of "one incoming edge" -- the field names changed, the
// semantics for existing topologies did not.
struct SuperpositionInput {
  std::string link_key;
  const ModelConfig* model = nullptr;
  // Indexed GPU inputs only need a host span for noise folding. Explicit
  // inputs supply delayed edges even while pruned, to preserve TX history.
  std::span<const IqSample> samples;
  // Which output row this lane accumulates into: the destination radio's
  // RX-port index. Every lane with the same rx_port sums into the same row.
  int rx_port = 0;
  // The source radio's TX-port index. Lanes sharing a tx_port read identical
  // input bytes, which is what the CUDA backend's source-dedup path keys on.
  int tx_port = 0;
};

// Fixed TX storage for a broker run. The logical capacity excludes the
// repeated prefix that makes a window crossing the end contiguous.
struct TxRingBinding {
  std::span<const IqSample> storage;
  std::size_t capacity;
};

// One already-open receiver window. References remain alive through
// process_windows(). A batch contains at most one window per receiver.
struct ReceiverWindow {
  const std::string& node;
  ChannelWindow& window;
  const std::vector<SuperpositionInput>& inputs;
  const ModelConfig* rx_model;
  std::uint64_t sample_rate_hz;
  std::span<std::span<IqSample>> outputs;
};

struct LauncherStats {
  std::uint64_t host_starts = 0;
  std::uint64_t completed_windows = 0;
  std::uint64_t updated_windows = 0;
  std::uint64_t kernel_edits = 0;
  std::uint64_t selected_windows = 0;
  std::uint64_t empty_selections = 0;
};

struct GraphStats {
  std::uint64_t launches = 0;
  std::uint64_t shared_launches = 0;
  std::uint64_t receivers = 0;
  std::size_t max_receivers = 0;
};

class ChannelProcessor {
public:
  // `channel_state` is the channel state manager this processor reads its
  // channel state from: every physical link's values, pending channel
  // updates, and the decision which edges are active. See channel_state.h.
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

  // Process one window with one output row per RX port. Each input lane
  // contributes to the row selected by rx_port. All rows have the same
  // length. A receiver model, when supplied, applies once per row.
  //
  // Clients that know the window length use this entry point. The broker
  // requests a window from the manager's clocks and invokes begin_window,
  // fold, process_window and complete_window separately.
  void process_superposition(const std::string& dst_key,
                             const std::vector<SuperpositionInput>& inputs,
                             const ModelConfig* rx_model,
                             std::uint64_t sample_rate_hz,
                             std::span<std::span<IqSample>> outputs);

  // The backend's part of a window: shapes every active lane of `window`
  // through its model, sums the lanes per RX port, and applies the receiver
  // model with the noise that pruned lanes added. `window` is what the channel
  // state manager's begin_window returned for `inputs`, after fold. The
  // backend records the completed length and iteration count for GPU
  // selection. The manager advances the node clock after processing.
  virtual void process_window(const std::string& dst_key,
                              ChannelWindow& window,
                              const std::vector<SuperpositionInput>& inputs,
                              const ModelConfig* rx_model,
                              std::uint64_t sample_rate_hz,
                              std::span<std::span<IqSample>> outputs) = 0;

  // The global CUDA graph submits all ready nodes together. The other
  // backends preserve their single-node execution order.
  virtual void process_windows(std::span<const ReceiverWindow> ready)
  {
    for (const auto& r : ready) {
      process_window(r.node, r.window, r.inputs, r.rx_model, r.sample_rate_hz, r.outputs);
    }
  }
  // Present for the device launcher, including with host power estimates.
  virtual WindowSelector* window_selector(const std::string&) { return nullptr; }
  virtual LauncherStats launcher_stats(const std::string&) const { return {}; }
  virtual GraphStats graph_stats() const { return {}; }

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

  // True when the node reads a separate GPU copy of each TX ring.
  // Register non-overlapping storage before streaming. Each puller copies
  // new samples with copy_to_gpu_ring() before advancing the arrival clock.
  // Clients supplying explicit spans use ranges within registered storage.
  virtual bool reads_gpu_ring(const std::string& /*dst_key*/) const { return false; }

  // True for both separate GPU rings and directly mapped TX storage.
  // Bind once in incoming edge order after registration. Keep the storage
  // in place until release_gpu_rings() after all workers stop.
  virtual bool indexes_tx_rings(const std::string& /*dst_key*/) const { return false; }
  // True for device window selection. Indexed inputs need no host length before processing.
  virtual bool selects_gpu_window(const std::string& /*dst_key*/) const { return false; }
  // Additional TX ring slots reserved behind the slowest reader. A bound
  // ring must keep these samples until all readers have passed them by
  // this distance. The wrap extension is separate.
  virtual std::size_t tx_history_samples() const { return 0; }
  virtual void bind_tx_rings(const std::string& /*dst_key*/, std::span<const TxRingBinding> /*rings*/)
  {
    throw std::runtime_error("this backend does not index TX rings");
  }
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
