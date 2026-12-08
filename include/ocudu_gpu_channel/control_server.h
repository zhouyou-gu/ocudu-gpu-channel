#pragma once
// ZMQ REP control plane for channel updates.
//
// A client sends a JSON request on the configured endpoint. The server checks
// it and hands the change to update_link() (runtime_control.h), which writes
// the link's pending state. The link's node thread takes the pending state at
// the start of a window. The reply names that window.
//
// Threading: the server owns one thread for the REP socket loop. Every change
// to a link's pending state goes through update_link(), under that link's
// mutex. `link_map` is not changed after construction, so the loop reads it
// without a lock. A node thread takes a link's mutex only in a window in which
// an update for that link is waiting.

#include "ocudu_gpu_channel/runtime_control.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ocg {

struct ControlServerConfig {
  // ZMQ endpoint to bind the REP socket to. Conventional default:
  // "tcp://*:5559" — see docs/history/designs/runtime-mutable-channel.md decision #1.
  std::string endpoint;

  // Total receive timeout per loop iteration (milliseconds). Lower values
  // shorten stop() latency; higher values reduce wakeups. Default 100 ms
  // keeps shutdown responsive without burning CPU on empty polls.
  int recv_timeout_ms = 100;

  // Per-message log sink. When it is empty, the server writes one line to
  // std::cout per applied update or rejection, in the broker's k=v format
  // (event=control_update / event=control_error). Tests set it to capture
  // the lines. To log nothing, pass a function that does nothing.
  std::function<void(std::string_view)> logger;

  // v2.2 follow-on: max slots of warmup the control plane will accept
  // on a profile_swap. profile_swap REQs whose computed warmup span
  // (ceil(dl_size_samples_hint / slot_count_hint)) exceeds this are
  // rejected at REQ time with a clear error including the span. 0
  // disables the check. Default 3 per v2 plan decision #3.
  int warmup_cap_slots = 3;

  // v3.0: optional PUB socket for per-link telemetry. Disabled when
  // `telemetry_endpoint` is empty (the default). When set, a dedicated
  // background thread iterates the link_map every
  // `1 / telemetry_rate_hz` seconds and PUBs one JSON frame per link,
  // with `link_id` as the ZMQ topic prefix so subscribers filter via
  // setsockopt(ZMQ_SUBSCRIBE, "ue0-gnb0", …). Empty subscription
  // receives everything.
  std::string telemetry_endpoint;
  double      telemetry_rate_hz = 20.0;

  // Human-readable data-plane backend selected by the owning broker
  // ("cuda" or "cpu"). Returned in commit acknowledgements and telemetry
  // so observers can distinguish control acceptance from CUDA application.
  // Empty preserves the standalone/test-server "unknown" state.
  std::string backend_name;
};

class ControlServer {
public:
  // link_map: link_id (e.g. "ue0-gnb0") → non-owning pointer to the
  // BrokerLinkControl that the backend allocated as part of its per-link
  // state. The map must outlive the ControlServer; ownership of the
  // BrokerLinkControl objects stays with whoever allocated them (today:
  // the backend's per-link state structs).
  using LinkMap = std::unordered_map<std::string, BrokerLinkControl*>;

  ControlServer(ControlServerConfig config, LinkMap link_map);
  ~ControlServer();

  // Non-copyable, non-movable: the server pins itself by reference for the
  // life of the broker.
  ControlServer(const ControlServer&) = delete;
  ControlServer(ControlServer&&) = delete;
  ControlServer& operator=(const ControlServer&) = delete;
  ControlServer& operator=(ControlServer&&) = delete;

  // Start the REP socket loop on a background thread. Idempotent — calling
  // start() on an already-started server is a no-op.
  void start();

  // Signal the background thread to stop and join it. Safe to call from
  // any thread; safe to call multiple times. The destructor calls this
  // implicitly so callers do not need to remember.
  void stop();

  // Counters surfaced by event=stats logs (Phase 3 C4 wires the log line).
  struct Stats {
    std::uint64_t msgs_received        = 0;
    std::uint64_t updates_applied      = 0;
    std::uint64_t updates_rejected     = 0;
    // Updates that moved the time of effect of an earlier update that was
    // still waiting on the same link.
    std::uint64_t updates_retimed      = 0;
    std::uint64_t batches_committed    = 0;   // v2.3
    std::uint64_t batches_aborted      = 0;   // v2.3
    std::uint64_t telemetry_frames     = 0;   // v3.0
    std::uint64_t telemetry_drops      = 0;   // v3.0 (PUB HWM hit)
    std::uint64_t force_inert_warnings = 0;   // v3.1 (aggregated across link_map)
  };
  Stats stats() const;

  // v2.3 multi-link atomic batches. Public so the cpp-internal free
  // handlers can append to them; control-thread-only access in practice.
  // open_batches_ is keyed by caller-supplied batch_id and lives in the
  // ControlServer instance for the duration between batch_begin and
  // batch_commit/batch_abort.
  struct StagedOp {
    enum class Kind { Scalar, ProfileSwap, MatrixProfileSwap, CorrelationSwap };
    Kind        kind = Kind::Scalar;
    std::string link_id;
    // Scalar fields (when kind == Scalar)
    std::string param;
    double      value = 0.0;
    // Profile fields (when kind == ProfileSwap)
    ProfileShadow profile;
    MatrixProfileShadow matrix_profile;
    // Correlation factor (when kind == CorrelationSwap)
    CorrelationShadow correlation;
  };
  struct StagedBatch {
    std::vector<StagedOp> ops;
  };

  // Synchronous message handler — exposed for unit testing. The REP socket
  // loop calls this for every received frame; tests can call it directly to
  // exercise validation + shadow updates without spinning up ZMQ. Returns
  // the JSON REP body that the server would send back to the client.
  //
  // v2: dispatches on the `type` field of the JSON envelope. Defaults to
  // "scalar" for v1 back-compat. Currently recognised types: "scalar",
  // "profile_swap", "matrix_profile_swap", "correlation_swap", "batch_begin",
  // "batch_commit", "batch_abort".
  std::string handle_message(const std::string& request_body);

private:
  ControlServerConfig config_;
  LinkMap link_map_;
  std::unordered_map<std::string, StagedBatch> open_batches_;

  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread thread_;

  mutable std::atomic<std::uint64_t> msgs_received_{0};
  mutable std::atomic<std::uint64_t> updates_applied_{0};
  mutable std::atomic<std::uint64_t> updates_rejected_{0};
  mutable std::atomic<std::uint64_t> updates_retimed_{0};
  mutable std::atomic<std::uint64_t> batches_committed_{0};
  mutable std::atomic<std::uint64_t> batches_aborted_{0};
  mutable std::atomic<std::uint64_t> telemetry_frames_{0};
  mutable std::atomic<std::uint64_t> telemetry_drops_{0};

  void run_loop();
  // v3.0 TM2: telemetry-publisher loop runs on a separate background
  // thread. Started by start() when telemetry_endpoint is non-empty;
  // joined by stop(). Reads each link's telemetry seqlock snapshot and
  // PUBs one JSON frame per link per tick at telemetry_rate_hz.
  void run_telemetry_loop();

  std::thread telemetry_thread_;
  std::atomic<bool> telemetry_running_{false};
};

}  // namespace ocg
