#pragma once
// ZMQ transport of the channel state manager.
//
// The server carries two streams and decides nothing about either:
//
//   - REP socket: a client sends one JSON request per message. The server
//     gives the text to ChannelStateManager::handle_update(), which checks the
//     request and writes the link's pending state, and sends back the reply
//     the manager returns.
//   - PUB socket (optional): one telemetry frame per physical link per tick,
//     read from the link's published snapshot.
//
// Threading: the server owns one thread for the REP socket loop, which is the
// update thread of the channel state manager, and one for the PUB loop. The
// list of links is read once at construction, so construct the server after
// the links exist.

#include "ocudu_gpu_channel/runtime_control.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>

namespace ocg {

class ChannelStateManager;

struct ControlServerConfig {
  // ZMQ endpoint to bind the REP socket to. Conventional default:
  // "tcp://*:5559" — see docs/history/designs/runtime-mutable-channel.md decision #1.
  std::string endpoint;

  // Total receive timeout per loop iteration (milliseconds). Lower values
  // shorten stop() latency; higher values reduce wakeups. Default 100 ms
  // keeps shutdown responsive without burning CPU on empty polls.
  int recv_timeout_ms = 100;

  // v3.0: optional PUB socket for per-link telemetry. Disabled when
  // `telemetry_endpoint` is empty (the default). When set, a dedicated
  // background thread visits every link every
  // `1 / telemetry_rate_hz` seconds and PUBs one JSON frame per link,
  // with `link_id` as the ZMQ topic prefix so subscribers filter via
  // setsockopt(ZMQ_SUBSCRIBE, "ue0-gnb0", …). Empty subscription
  // receives everything.
  std::string telemetry_endpoint;
  double      telemetry_rate_hz = 20.0;
};

class ControlServer {
public:
  // `channel_state` must outlive the server. Its links must exist already.
  ControlServer(ControlServerConfig config, ChannelStateManager& channel_state);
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

  // Counters of the telemetry stream. The counters of the request stream are
  // ChannelStateManager::update_stats().
  struct Stats {
    std::uint64_t telemetry_frames = 0;
    std::uint64_t telemetry_drops  = 0;   // PUB high-water mark hit
  };
  Stats stats() const;

private:
  ControlServerConfig config_;
  ChannelStateManager& channel_state_;
  // Link id to the control block of each physical link, for the telemetry
  // loop. Not changed after construction.
  std::unordered_map<std::string, BrokerLinkControl*> link_map_;

  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread thread_;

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
