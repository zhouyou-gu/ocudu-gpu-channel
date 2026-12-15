#include "ocudu_gpu_channel/control_server.h"

#include "ocudu_gpu_channel/channel_state.h"

#include "json_text.h"

#include <zmq.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

namespace ocg {

ControlServer::ControlServer(ControlServerConfig config, ChannelStateManager& channel_state)
    : config_(std::move(config)),
      channel_state_(channel_state),
      link_map_(channel_state.control_links())
{
}

ControlServer::~ControlServer()
{
  stop();
}

void ControlServer::start()
{
  if (running_.exchange(true)) return;
  stop_requested_.store(false, std::memory_order_relaxed);
  thread_ = std::thread([this] { run_loop(); });

  // v3.0 TM2: spin up the telemetry-publisher thread iff an endpoint
  // is configured. Independent of the REP loop; can be disabled
  // without affecting control-plane functionality.
  if (!config_.telemetry_endpoint.empty() && !telemetry_running_.exchange(true)) {
    telemetry_thread_ = std::thread([this] { run_telemetry_loop(); });
  }
}

void ControlServer::stop()
{
  if (!running_.exchange(false)) return;
  stop_requested_.store(true, std::memory_order_relaxed);
  if (thread_.joinable()) thread_.join();

  if (telemetry_running_.exchange(false)) {
    if (telemetry_thread_.joinable()) telemetry_thread_.join();
  }
}

ControlServer::Stats ControlServer::stats() const
{
  Stats s;
  s.telemetry_frames = telemetry_frames_.load(std::memory_order_relaxed);
  s.telemetry_drops  = telemetry_drops_.load(std::memory_order_relaxed);
  return s;
}

// The update thread: receives one request, gives it to the channel state
// manager, and sends the manager's reply.
void ControlServer::run_loop()
{
  void* ctx = zmq_ctx_new();
  if (ctx == nullptr) return;
  void* sock = zmq_socket(ctx, ZMQ_REP);
  if (sock == nullptr) { zmq_ctx_term(ctx); return; }
  const int timeout = config_.recv_timeout_ms;
  zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout, sizeof(timeout));
  if (zmq_bind(sock, config_.endpoint.c_str()) != 0) {
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return;
  }

  while (!stop_requested_.load(std::memory_order_relaxed)) {
    zmq_msg_t req_msg;
    zmq_msg_init(&req_msg);
    const int rc = zmq_msg_recv(&req_msg, sock, 0);
    if (rc < 0) {
      zmq_msg_close(&req_msg);
      // EAGAIN from the timeout is the normal loop-around path.
      if (zmq_errno() == EAGAIN) continue;
      break;
    }
    const std::string body(static_cast<const char*>(zmq_msg_data(&req_msg)),
                           static_cast<std::size_t>(zmq_msg_size(&req_msg)));
    zmq_msg_close(&req_msg);

    const std::string reply = channel_state_.handle_update(body);
    zmq_send(sock, reply.data(), reply.size(), 0);
  }

  zmq_close(sock);
  zmq_ctx_term(ctx);
}

// v3.0 TM2: telemetry-publisher loop. Owns its own ZMQ context so a
// hung subscriber can't backpressure the REP control plane. Per tick,
// iterates the link_map and sends one PUB frame per link, with link_id
// as the topic prefix (TM3 below). Sleeps `1 / telemetry_rate_hz`
// between ticks; tunable via ControlServerConfig.
void ControlServer::run_telemetry_loop()
{
  void* ctx = zmq_ctx_new();
  if (ctx == nullptr) return;
  void* sock = zmq_socket(ctx, ZMQ_PUB);
  if (sock == nullptr) { zmq_ctx_term(ctx); return; }

  // Default send HWM is 1000 messages. At the 500 Hz × 2 links the web
  // UI runs on that is ~1 second of buffered frames before drops; at
  // 500 Hz × 16 links it is ~125 ms. Frames are sent ZMQ_DONTWAIT, so a
  // stalled subscriber costs dropped samples (counted in
  // telemetry_drops_) rather than backpressure on this loop. Operator
  // can dial the rate down for thicker buffers.
  if (zmq_bind(sock, config_.telemetry_endpoint.c_str()) != 0) {
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return;
  }

  const double rate = config_.telemetry_rate_hz > 0.0
                      ? config_.telemetry_rate_hz : 20.0;
  const auto period = std::chrono::microseconds(
      static_cast<long long>(1'000'000.0 / rate));

  const std::string& backend_name = channel_state_.backend_name();
  while (!stop_requested_.load(std::memory_order_relaxed)) {
    const auto wake = std::chrono::steady_clock::now() + period;

    for (const auto& [link_id, ctl_ptr] : link_map_) {
      if (ctl_ptr == nullptr) continue;
      const TelemetrySnapshot ts = read_telemetry_snapshot(*ctl_ptr);
      const double deadline_usage_percent = ts.slot_deadline_us > 0.0
          ? (ts.channel_process_us / ts.slot_deadline_us) * 100.0
          : 0.0;
      const double deadline_miss_percent = ts.slot_process_count > 0
          ? (static_cast<double>(ts.slot_deadline_miss_count) /
             static_cast<double>(ts.slot_process_count)) * 100.0
          : 0.0;
      const double nominal_deadline_us = ts.sample_rate_hz > 0
          ? (static_cast<double>(ts.nominal_slot_samples) * 1'000'000.0 /
             static_cast<double>(ts.sample_rate_hz))
          : 0.0;
      const double nominal_usage_percent = nominal_deadline_us > 0.0
          ? (ts.nominal_latest_estimated_us / nominal_deadline_us) * 100.0
          : 0.0;
      const double nominal_miss_percent = ts.nominal_slot_count > 0
          ? (static_cast<double>(ts.nominal_deadline_miss_count) /
             static_cast<double>(ts.nominal_slot_count)) * 100.0
          : 0.0;
      const double fragment_call_percent = ts.slot_process_count > 0
          ? (static_cast<double>(ts.fragment_call_count) /
             static_cast<double>(ts.slot_process_count)) * 100.0
          : 0.0;
      const double fragmented_slot_percent = ts.nominal_slot_count > 0
          ? (static_cast<double>(ts.fragmented_nominal_slot_count) /
             static_cast<double>(ts.nominal_slot_count)) * 100.0
          : 0.0;

      // Build the JSON frame. link_id as topic prefix → subscribers
      // filter via setsockopt(ZMQ_SUBSCRIBE, "ue0-gnb0", …). Frame
      // body is the prefix followed by a space and the JSON payload.
      std::ostringstream f;
      f << link_id << " "
        << "{\"event\":\"telemetry\","
        << "\"link_id\":\"" << link_id << "\","
        << "\"backend\":\""
        << json_escape(backend_name.empty() ? "unknown" : backend_name)
        << "\","
        << "\"process_id\":" << static_cast<long long>(::getpid()) << ","
        << "\"slot\":" << ts.slot << ","
        << "\"seqno\":" << ts.live_seqno << ","
        << "\"live\":{"
        <<   "\"path_loss_db\":"        << ts.live.path_loss_db        << ","
        <<   "\"awgn_snr_db\":"         << ts.live.awgn_snr_db         << ","
        <<   "\"cfo_hz\":"              << ts.live.cfo_hz              << ","
        <<   "\"tap0_delay_samples\":"  << ts.live.tap0_delay_samples  << ","
        <<   "\"tap0_gain_db\":"        << ts.live.tap0_gain_db        << ","
        <<   "\"tap0_phase_rad\":"      << ts.live.tap0_phase_rad      << ","
        <<   "\"los_k_db\":"            << ts.live.los_k_db
        << "},"
        << "\"profile_active\":"   << (ts.profile_active ? "true" : "false") << ","
        << "\"matrix_profile_active\":"
        <<   (ts.matrix_profile_active ? "true" : "false") << ","
        << "\"array\":{\"nt\":" << ts.nt << ",\"nr\":" << ts.nr << "},"
        << "\"pruning\":{\"active\":" << (ts.active ? "true" : "false") << ",\"gain_db\":";
      // A link with no gain at all has a gain of minus infinity in dB, which
      // JSON cannot carry.
      if (std::isfinite(ts.gain_db)) {
        f << ts.gain_db;
      } else {
        f << "null";
      }
      f << ",\"active_lanes\":" << ts.active_lanes
        << ",\"total_lanes\":" << ts.total_lanes << "},"
        << "\"warmup_until_slot\":" << ts.warmup_until_slot << ","
        << "\"warmup_event_seq\":" << ts.warmup_event_seq << ","
        << "\"warmup_profile_seqno\":" << ts.warmup_profile_seqno << ","
        << "\"warmup_begin_slot\":" << ts.warmup_begin_slot << ","
        << "\"warmup_end_slot\":" << ts.warmup_end_slot << ","
        << "\"warmup_begin_unix_ns\":" << ts.warmup_begin_unix_ns << ","
        << "\"warmup_end_unix_ns\":" << ts.warmup_end_unix_ns << ","
        << "\"slot_processing\":{"
        <<   "\"scope\":\"destination_superposition\","
        <<   "\"processed_samples\":" << ts.processed_samples << ","
        <<   "\"sample_rate_hz\":" << ts.sample_rate_hz << ","
        <<   "\"deadline_us\":" << ts.slot_deadline_us << ","
        <<   "\"elapsed_us\":" << ts.channel_process_us << ","
        <<   "\"usage_percent\":" << deadline_usage_percent << ","
        <<   "\"deadline_met\":"
        <<     ((ts.slot_deadline_us > 0.0 && ts.channel_process_us <= ts.slot_deadline_us)
                  ? "true" : "false")
        <<   ",\"cumulative\":{"
        <<     "\"unit\":\"processing_call\","
        <<     "\"processed_slots\":" << ts.slot_process_count << ","
        <<     "\"deadline_misses\":" << ts.slot_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << deadline_miss_percent << ","
        <<     "\"max_elapsed_us\":" << ts.slot_process_max_us << ","
        <<     "\"p95_elapsed_us\":" << ts.slot_process_p95_us << ","
        <<     "\"p99_elapsed_us\":" << ts.slot_process_p99_us << ","
        <<     "\"percentile_resolution_us\":1"
        <<   "}"
        <<   ",\"calls\":{"
        <<     "\"processed_calls\":" << ts.slot_process_count << ","
        <<     "\"deadline_misses\":" << ts.slot_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << deadline_miss_percent
        <<   "}"
        <<   ",\"nominal\":{"
        <<     "\"slot_samples\":" << ts.nominal_slot_samples << ","
        <<     "\"pending_samples\":" << ts.nominal_pending_samples << ","
        <<     "\"pending_estimated_us\":" << ts.nominal_pending_estimated_us << ","
        <<     "\"completed_slots\":" << ts.nominal_slot_count << ","
        <<     "\"latest_estimated_us\":" << ts.nominal_latest_estimated_us << ","
        <<     "\"deadline_us\":" << nominal_deadline_us << ","
        <<     "\"usage_percent\":" << nominal_usage_percent << ","
        <<     "\"deadline_met\":"
        <<       ((ts.nominal_slot_count > 0 &&
                   ts.nominal_latest_estimated_us <= nominal_deadline_us)
                    ? "true" : "false") << ","
        <<     "\"deadline_misses\":" << ts.nominal_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << nominal_miss_percent << ","
        <<     "\"max_estimated_us\":" << ts.nominal_process_max_us << ","
        <<     "\"p95_estimated_us\":" << ts.nominal_process_p95_us << ","
        <<     "\"p99_estimated_us\":" << ts.nominal_process_p99_us << ","
        <<     "\"estimation\":\"sample_proportional_call_time\","
        <<     "\"percentile_resolution_us\":1"
        <<   "}"
        <<   ",\"fragments\":{"
        <<     "\"calls\":" << ts.fragment_call_count << ","
        <<     "\"call_percent\":" << fragment_call_percent << ","
        <<     "\"samples\":" << ts.fragment_sample_count << ","
        <<     "\"min_samples\":" << ts.fragment_min_samples << ","
        <<     "\"max_samples\":" << ts.fragment_max_samples << ","
        <<     "\"fragmented_nominal_slots\":" << ts.fragmented_nominal_slot_count << ","
        <<     "\"fragmented_nominal_slot_percent\":" << fragmented_slot_percent
        <<   "}"
        << "}"
        << "}";
      const std::string frame = f.str();

      const int rc = zmq_send(sock, frame.data(), frame.size(), ZMQ_DONTWAIT);
      if (rc >= 0) {
        telemetry_frames_.fetch_add(1, std::memory_order_relaxed);
      } else if (zmq_errno() == EAGAIN) {
        telemetry_drops_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    // Sleep until the next tick. Subdivide so stop() latency stays
    // bounded by ~10 ms instead of by the telemetry period (which at
    // 1 Hz would otherwise mean a 1-second stop delay), but clamp each
    // slice to the time actually left before `wake`. A fixed 10 ms slice
    // overshoots every period shorter than that, which silently capped
    // the publisher near 100 Hz no matter how high telemetry_rate_hz was
    // set (500 Hz asks for a 2 ms period).
    constexpr auto kMaxSleepSlice = std::chrono::microseconds(10'000);
    for (;;) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= wake) break;
      if (stop_requested_.load(std::memory_order_relaxed)) break;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::microseconds>(wake - now);
      std::this_thread::sleep_for(std::min(remaining, kMaxSleepSlice));
    }
  }

  zmq_close(sock);
  zmq_ctx_term(ctx);
}

}  // namespace ocg
