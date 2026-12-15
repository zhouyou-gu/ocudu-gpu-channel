// Loopback integration tests for the concurrent relay broker.
//
// scenario_loopback() stands up synthetic ZMQ peers for a two-device topology
// (a REP source per device TX and a REQ sink per device RX), runs the broker
// between them, and asserts that real IQ flowed both ways with every
// strict-realtime counter at zero.
//
// scenario_multi_ue_lockstep() stands up a three-device fan-in/fan-out topology
// (one gNB, two UEs, the two uplinks superposing at the gNB RX) whose synthetic
// peers are true LOCK-STEP radios: each one withholds a TX chunk until it has
// consumed enough RX to be allowed to transmit it, and it transmits in
// sub-batch chunks. A fixed-batch relay dead-locks this topology -- no radio
// can ever fill a full batch on its ring -- so this scenario is the regression
// test for the variable-size relay.

#include "ocudu_gpu_channel/broker.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/delay.h"
#include "ocudu_gpu_channel/pacing.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include "ocudu_gpu_channel/timing_metrics.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <unistd.h>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zmq.h>

namespace {

void require(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

void set_timeouts(void* socket)
{
  int timeout = 100;
  int linger = 0;
  zmq_setsockopt(socket, ZMQ_RCVTIMEO, &timeout, sizeof(timeout));
  zmq_setsockopt(socket, ZMQ_SNDTIMEO, &timeout, sizeof(timeout));
  zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger));
}

void scenario_nominal_timing_crosses_arbitrary_fragment_boundaries()
{
  ocg::ReceiverTimingAccumulator timing(23040, 23040000);
  timing.observe(1, 80.0);
  timing.observe(23038, 100.0);
  timing.observe(10000, 120.0);
  timing.observe(23041, 180.0);

  require(timing.calls.count == 4, "nominal timing lost processing calls");
  require(timing.nominal_slots.count == 2,
          "arbitrary fragments did not reconstruct two complete nominal slots");
  require(timing.pending_samples == 10000,
          "cross-boundary fragment remainder was not retained for the next slot");
  require(std::abs(timing.nominal_slots.max_us - 221.87) < 0.02,
          "fragment call time was not apportioned by overlapping sample count");
  require(std::abs(timing.pending_estimated_us - 78.12) < 0.02,
          "pending fragment time estimate does not preserve the call-time remainder");
  require(timing.fragment_calls == 4, "fragment calls were not counted separately");
  require(timing.fragment_samples == 56080, "fragment samples were not accumulated");
  require(timing.fragment_min() == 1 && timing.fragment_max_samples == 23041,
          "fragment sample-size range is incorrect");
  require(timing.fragmented_nominal_slots == 2,
          "reconstructed slots touched by fragments were not counted");
  require(timing.nominal_slots.deadline_misses == 0,
          "sub-slot call deadlines leaked into nominal-slot verdicts");

  ocg::ReceiverTimingAccumulator real_miss(23040, 23040000);
  real_miss.observe(23040, 1100.0);
  require(real_miss.nominal_slots.count == 1 &&
              real_miss.nominal_slots.deadline_misses == 1,
          "a real full-slot compute deadline miss was hidden");
  require(real_miss.fragment_calls == 0,
          "an aligned nominal call was incorrectly classified as a fragment");
}

// Synthetic device TX: a REP server that answers every pull with a batch of IQ.
void run_source(void* context, std::string endpoint, std::size_t batch, std::atomic<bool>& stop)
{
  void* socket = zmq_socket(context, ZMQ_REP);
  set_timeouts(socket);
  if (zmq_bind(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: source could not bind " << endpoint << "\n";
    std::exit(1);
  }
  const ocg::IqBuffer samples(batch, ocg::IqSample{0.5F, 0.25F});
  const std::size_t bytes = samples.size() * sizeof(ocg::IqSample);
  while (!stop.load()) {
    std::uint8_t dummy = 0;
    if (zmq_recv(socket, &dummy, sizeof(dummy), 0) < 0) {
      continue;
    }
    while (!stop.load() && zmq_send(socket, samples.data(), bytes, 0) < 0) {
      // retry a timed-out send so the REP socket stays in a valid state
    }
  }
  zmq_close(socket);
}

// Synthetic device RX: a REQ client that pulls processed IQ from the broker.
void run_sink(void* context, std::string endpoint, std::atomic<bool>& stop, std::atomic<std::uint64_t>& received)
{
  void* socket = zmq_socket(context, ZMQ_REQ);
  set_timeouts(socket);
  if (zmq_connect(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: sink could not connect " << endpoint << "\n";
    std::exit(1);
  }
  bool awaiting_reply = false;
  while (!stop.load()) {
    if (!awaiting_reply) {
      std::uint8_t dummy = 0;
      if (zmq_send(socket, &dummy, sizeof(dummy), 0) < 0) {
        continue;
      }
      awaiting_reply = true;
    }
    zmq_msg_t msg;
    zmq_msg_init(&msg);
    const int nbytes = zmq_msg_recv(&msg, socket, 0);
    if (nbytes < 0) {
      zmq_msg_close(&msg);
      continue;
    }
    awaiting_reply = false;
    if (nbytes > 0) {
      received.fetch_add(static_cast<std::uint64_t>(nbytes) / sizeof(ocg::IqSample));
    }
    zmq_msg_close(&msg);
  }
  zmq_close(socket);
}

void scenario_loopback(std::size_t cpu_threads = 1)
{
  ocg::TopologyConfig config;
  config.runtime.backend = ocg::Backend::Cpu;
  config.runtime.cpu_threads = cpu_threads;
  config.runtime.batch_samples_auto = false;
  // Use OCUDU's real 1 ms slot unit so the test exercises a representative
  // batch size rather than a tiny one whose sub-slot timing is dominated by
  // host scheduler jitter.
  config.runtime.batch_samples = 23040;
  config.runtime.queue_samples = 131072;
  config.devices = {
      {.id = "gnb0",
       .role = "gnb",
       .sample_rate_hz = 23040000,
       .tx_endpoint = "tcp://127.0.0.1:25500",
       .rx_endpoint = "tcp://127.0.0.1:25501"},
      {.id = "ue0",
       .role = "ue",
       .sample_rate_hz = 23040000,
       .tx_endpoint = "tcp://127.0.0.1:25502",
       .rx_endpoint = "tcp://127.0.0.1:25503"}};
  config.links = {{.from = "gnb0", .to = "ue0", .model = "clean"},
                  {.from = "ue0", .to = "gnb0", .model = "clean"}};
  ocg::ModelConfig model;
  model.id = "clean";
  model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                         .params = {},
                         .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                         .taps_declared = true});
  config.models.emplace(model.id, model);

  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> gnb_received{0};
  std::atomic<std::uint64_t> ue_received{0};

  std::vector<std::thread> peers;
  peers.emplace_back(run_source, context, config.devices[0].tx_endpoint, config.runtime.batch_samples, std::ref(stop));
  peers.emplace_back(run_source, context, config.devices[1].tx_endpoint, config.runtime.batch_samples, std::ref(stop));
  peers.emplace_back(run_sink, context, config.devices[0].rx_endpoint, std::ref(stop), std::ref(gnb_received));
  peers.emplace_back(run_sink, context, config.devices[1].rx_endpoint, std::ref(stop), std::ref(ue_received));

  ocg::ChannelStateManager channel_state;
  ocg::Broker broker(config, channel_state);
  // Capture the actual summary, including writes from broker workers.
  std::cout.flush();
  std::FILE* summary_file = std::tmpfile();
  require(summary_file != nullptr, "could not create broker summary capture");
  const int saved_stdout = dup(STDOUT_FILENO);
  require(saved_stdout >= 0 && dup2(fileno(summary_file), STDOUT_FILENO) >= 0,
          "could not redirect broker summary");
  const auto stats = broker.run(std::chrono::milliseconds(800));
  std::cout.flush();
  require(dup2(saved_stdout, STDOUT_FILENO) >= 0, "could not restore stdout");
  close(saved_stdout);
  std::rewind(summary_file);
  std::string summary;
  char summary_line[4096];
  while (std::fgets(summary_line, sizeof(summary_line), summary_file)) {
    summary += summary_line;
  }
  std::fclose(summary_file);
  std::cout << summary;
  const auto control_links = channel_state.control_links();

  stop.store(true);
  for (auto& peer : peers) {
    peer.join();
  }
  zmq_ctx_shutdown(context);
  zmq_ctx_destroy(context);

  std::cout << "loopback: cpu_threads=" << cpu_threads << " tx_pulls=" << stats.tx_pulls << " rx_requests=" << stats.rx_requests
            << " tx_queue_overflows=" << stats.tx_queue_overflows << " tx_sequence_gaps=" << stats.tx_sequence_gaps
            << " rx_starvations=" << stats.rx_starvations << " zmq_errors=" << stats.zmq_errors
            << " gnb_received=" << gnb_received.load() << " ue_received=" << ue_received.load() << "\n";

  // Data-integrity invariants: the relay must not lose, reorder, or corrupt IQ.
  require(stats.zmq_errors == 0, "broker reported ZMQ errors");
  require(stats.tx_sequence_gaps == 0, "broker reported TX sequence gaps");
  require(stats.tx_queue_overflows == 0, "broker reported TX queue overflows");
  require(stats.tx_pulls > 0, "broker pulled no samples from either device");
  require(stats.rx_requests > 0, "broker served no RX requests");
  require(gnb_received.load() > 0, "gnb0 sink received no samples");
  require(ue_received.load() > 0, "ue0 sink received no samples");
  require(control_links.size() == 2, "broker did not expose both link telemetry controls");
  for (const auto& [link_id, ctl] : control_links) {
    const auto telemetry = ocg::read_telemetry_snapshot(*ctl);
    require(telemetry.processed_samples > 0, "slot timing reports no processed samples");
    require(telemetry.sample_rate_hz == 23040000, "slot timing reports the wrong sample rate");
    require(telemetry.slot_deadline_us > 0.0, "slot timing reports no deadline");
    require(telemetry.channel_process_us > 0.0, "slot timing reports no channel process time");
    require(telemetry.slot_process_count > 0,
            "slot timing reports no cumulative processed-slot count");
    require(telemetry.slot_deadline_miss_count <= telemetry.slot_process_count,
            "slot timing cumulative deadline misses exceed processed slots");
    require(telemetry.slot_process_max_us >= telemetry.channel_process_us,
            "slot timing cumulative maximum is below the latest sample");
    const auto link = std::find_if(config.links.begin(), config.links.end(),
        [&](const auto& item) { return ocg::link_key(item) == link_id; });
    require(link != config.links.end(), "unknown link in receiver telemetry");
    const std::string prefix = "event=process_latency_summary node=" + link->to + " ";
    const auto line_start = summary.find(prefix);
    require(line_start != std::string::npos, "missing receiver latency summary");
    const auto max_start = summary.find(" max_us=", line_start);
    require(max_start < summary.find('\n', line_start), "missing receiver maximum");
    const double reported_max = std::stod(summary.substr(max_start + 8));
    require(std::abs(reported_max - telemetry.slot_process_max_us) <=
                std::max(0.001, telemetry.slot_process_max_us * 0.00001),
            "summary maximum disagrees with the measured receiver maximum");
    require(telemetry.slot_process_p95_us > 0.0, "slot timing reports no cumulative p95");
    require(telemetry.slot_process_p99_us >= telemetry.slot_process_p95_us,
            "slot timing cumulative p99 is below p95");
    require(telemetry.nominal_slot_samples == config.runtime.batch_samples,
            "nominal timing reports the wrong configured slot size");
    require(telemetry.nominal_slot_count > 0,
            "nominal timing reports no reconstructed slots");
    require(telemetry.nominal_deadline_miss_count <= telemetry.nominal_slot_count,
            "nominal timing deadline misses exceed completed slots");
    const double expected_deadline =
        static_cast<double>(telemetry.processed_samples) * 1'000'000.0 /
        static_cast<double>(telemetry.sample_rate_hz);
    require(std::abs(telemetry.slot_deadline_us - expected_deadline) < 1.0e-6,
            "slot deadline is not derived from the actual IQ window");
    (void)link_id;
  }
  // rx_starvations is a soft real-time signal: it depends on host scheduling,
  // so it is reported here but asserted only by the strict-realtime smoke run
  // on a quiet machine, not by this loopback unit test.
}

// Counters shared between one lock-step radio's TX and RX threads.
struct RadioState {
  std::atomic<std::uint64_t> tx_sent{0};
  std::atomic<std::uint64_t> rx_consumed{0};
  // While set, the radio's TX answers no pull. Its RX keeps consuming.
  std::atomic<bool> hold{false};
};

// Counts the samples of one RX stream by the value of their I part, and the
// number of times that value changed from one sample to the next.
struct Levels {
  std::atomic<std::uint64_t> zero{0};
  std::atomic<std::uint64_t> half{0};
  std::atomic<std::uint64_t> one{0};
  std::atomic<std::uint64_t> other{0};
  std::atomic<std::uint64_t> changes{0};
};

// Lock-step device TX: a REP server that withholds each sub-batch chunk until
// the radio has consumed enough RX to be allowed to transmit it. The lead the
// radio is granted before any RX flows is `tx_offset`. With `tx_offset` smaller
// than the broker batch, no ring can ever reach a full batch -- so a fixed-batch
// relay dead-locks here and a variable-size relay does not.
//
// `stall_after` (0 = never): once the radio has transmitted that many samples
// it accepts the next pull request and then never answers it -- the shape of
// OCUDU's ZMQ TX channel sitting in "Waiting for data" when its lower PHY has
// stopped producing, which is what the 2026-10-01 multi-UE gates froze on.
void run_lockstep_tx(void* context,
                     std::string endpoint,
                     std::size_t chunk,
                     std::size_t tx_offset,
                     RadioState& radio,
                     std::atomic<bool>& stop,
                     std::size_t stall_after)
{
  void* socket = zmq_socket(context, ZMQ_REP);
  set_timeouts(socket);
  if (zmq_bind(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: lockstep TX could not bind " << endpoint << "\n";
    std::exit(1);
  }
  const ocg::IqBuffer samples(chunk, ocg::IqSample{0.5F, 0.25F});
  const std::size_t bytes = samples.size() * sizeof(ocg::IqSample);
  while (!stop.load()) {
    std::uint8_t dummy = 0;
    if (zmq_recv(socket, &dummy, sizeof(dummy), 0) < 0) {
      continue; // timed out; observe stop
    }
    if (stall_after != 0 && radio.tx_sent.load() >= stall_after) {
      // Radio stalled: the request stays pending and is never answered.
      while (!stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      break;
    }
    // Hold the pull until the lock-step budget allows the next chunk.
    while (!stop.load() &&
           (radio.hold.load() || radio.tx_sent.load() + chunk > radio.rx_consumed.load() + tx_offset)) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    if (stop.load()) {
      break;
    }
    while (!stop.load() && zmq_send(socket, samples.data(), bytes, 0) < 0) {
      // retry a timed-out send so the REP socket stays in a valid state
    }
    radio.tx_sent.fetch_add(chunk);
  }
  zmq_close(socket);
}

// Lock-step device RX: a REQ client that pulls processed IQ and credits the
// radio's RX-consumed counter, releasing more of its lock-step TX budget.
// `levels`, when not null, counts the received samples by value.
void run_counting_rx(void* context,
                     std::string endpoint,
                     RadioState& radio,
                     std::atomic<bool>& stop,
                     std::atomic<std::uint64_t>& received,
                     Levels* levels)
{
  int last_level = -1;
  void* socket = zmq_socket(context, ZMQ_REQ);
  set_timeouts(socket);
  if (zmq_connect(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: lockstep RX could not connect " << endpoint << "\n";
    std::exit(1);
  }
  bool awaiting_reply = false;
  while (!stop.load()) {
    if (!awaiting_reply) {
      std::uint8_t dummy = 0;
      if (zmq_send(socket, &dummy, sizeof(dummy), 0) < 0) {
        continue;
      }
      awaiting_reply = true;
    }
    zmq_msg_t msg;
    zmq_msg_init(&msg);
    const int nbytes = zmq_msg_recv(&msg, socket, 0);
    if (nbytes < 0) {
      zmq_msg_close(&msg);
      continue;
    }
    awaiting_reply = false;
    if (nbytes > 0) {
      const auto n = static_cast<std::uint64_t>(nbytes) / sizeof(ocg::IqSample);
      if (levels != nullptr) {
        const auto* data = static_cast<const ocg::IqSample*>(zmq_msg_data(&msg));
        std::uint64_t counts[4] = {0, 0, 0, 0};
        std::uint64_t changes = 0;
        for (std::uint64_t i = 0; i != n; ++i) {
          const float v = data[i].i;
          const int level = std::fabs(v) < 1e-3F          ? 0
                            : std::fabs(v - 0.5F) < 1e-3F ? 1
                            : std::fabs(v - 1.0F) < 1e-3F ? 2
                                                          : 3;
          ++counts[level];
          if (last_level != -1 && level != last_level) {
            ++changes;
          }
          last_level = level;
        }
        levels->zero.fetch_add(counts[0]);
        levels->half.fetch_add(counts[1]);
        levels->one.fetch_add(counts[2]);
        levels->other.fetch_add(counts[3]);
        levels->changes.fetch_add(changes);
      }
      radio.rx_consumed.fetch_add(n);
      received.fetch_add(n);
    }
    zmq_msg_close(&msg);
  }
  zmq_close(socket);
}

void run_lockstep_rx(void* context,
                     std::string endpoint,
                     RadioState& radio,
                     std::atomic<bool>& stop,
                     std::atomic<std::uint64_t>& received)
{
  run_counting_rx(context, std::move(endpoint), radio, stop, received, nullptr);
}

// S15 relay-path parity: a 2-port gNB node and a 2-port UE node joined by
// fixed 2x2 matrices, lock-step peers whose TX is a deterministic ramp that
// differs per port. The broker runs once with the relay-latency knobs off and
// once with all of them on; the RX streams every port received must be
// bit-identical over their common length. The knobs change how IQ moves
// (spin waits, in-place ring reads/sends, rows written into the RX ring),
// never what it is.
void run_ramp_tx(void* context, std::string endpoint, std::size_t chunk, std::size_t tx_offset, float port_bias,
                 RadioState& radio, std::atomic<bool>& stop)
{
  void* socket = zmq_socket(context, ZMQ_REP);
  set_timeouts(socket);
  if (zmq_bind(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: ramp TX could not bind " << endpoint << "\n";
    std::exit(1);
  }
  ocg::IqBuffer samples(chunk);
  std::uint64_t index = 0;
  while (!stop.load()) {
    std::uint8_t dummy = 0;
    if (zmq_recv(socket, &dummy, sizeof(dummy), 0) < 0) {
      continue;
    }
    while (!stop.load() && radio.tx_sent.load() + chunk > radio.rx_consumed.load() + tx_offset) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    if (stop.load()) {
      break;
    }
    for (auto& v : samples) {
      const auto k = static_cast<float>(index % 1024);
      v = {k * 0.0009765625F + port_bias, 0.5F - k * 0.00048828125F};
      ++index;
    }
    while (!stop.load() && zmq_send(socket, samples.data(), samples.size() * sizeof(ocg::IqSample), 0) < 0) {
    }
    radio.tx_sent.fetch_add(chunk);
  }
  zmq_close(socket);
}

void run_recording_rx(void* context, std::string endpoint, RadioState& radio, std::atomic<bool>& stop,
                      ocg::IqBuffer& record)
{
  void* socket = zmq_socket(context, ZMQ_REQ);
  set_timeouts(socket);
  if (zmq_connect(socket, endpoint.c_str()) != 0) {
    std::cerr << "FAIL: recording RX could not connect " << endpoint << "\n";
    std::exit(1);
  }
  bool awaiting_reply = false;
  while (!stop.load()) {
    if (!awaiting_reply) {
      std::uint8_t dummy = 0;
      if (zmq_send(socket, &dummy, sizeof(dummy), 0) < 0) {
        continue;
      }
      awaiting_reply = true;
    }
    zmq_msg_t msg;
    zmq_msg_init(&msg);
    const int nbytes = zmq_msg_recv(&msg, socket, 0);
    if (nbytes < 0) {
      zmq_msg_close(&msg);
      continue;
    }
    awaiting_reply = false;
    const auto n = static_cast<std::size_t>(nbytes) / sizeof(ocg::IqSample);
    const auto* data = static_cast<const ocg::IqSample*>(zmq_msg_data(&msg));
    record.insert(record.end(), data, data + n);
    radio.rx_consumed.fetch_add(n);
    zmq_msg_close(&msg);
  }
  zmq_close(socket);
}

const char* kParityTopology = R"yaml(runtime:
  backend: cpu
  batch_samples: 23040
  queue_samples: 230400
devices:
  - id: gnb0_p0
    role: port
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25700
    rx_endpoint: tcp://127.0.0.1:25701
  - id: gnb0_p1
    role: port
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25702
    rx_endpoint: tcp://127.0.0.1:25703
  - id: ue0_p0
    role: port
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25704
    rx_endpoint: tcp://127.0.0.1:25705
  - id: ue0_p1
    role: port
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25706
    rx_endpoint: tcp://127.0.0.1:25707
radio_nodes:
  - id: gnb0
    tx_ports:
      - gnb0_p0
      - gnb0_p1
    rx_ports:
      - gnb0_p0
      - gnb0_p1
  - id: ue0
    tx_ports:
      - ue0_p0
      - ue0_p1
    rx_ports:
      - ue0_p0
      - ue0_p1
links:
  - from: gnb0
    to: ue0
    model: m2x2
  - from: ue0
    to: gnb0
    model: m2x2
models:
  m2x2:
    fixed_mimo:
      coefficients:
        - tap: 0
          rx: 0
          tx: 0
          real: 0.7214
          imag: 0.0724
        - tap: 0
          rx: 0
          tx: 1
          real: -0.2790
          imag: -0.1909
        - tap: 0
          rx: 1
          tx: 0
          real: 0.3230
          imag: -0.0999
        - tap: 0
          rx: 1
          tx: 1
          real: 0.7106
          imag: 0.1440
    chain:
      - type: tdl
        taps:
          - delay_samples: 0.0
            gain_db: 0.0
            phase_rad: 0.0
)yaml";

std::vector<ocg::IqBuffer> run_parity_relay(const ocg::TopologyConfig& config, ocg::BrokerStats* stats_out = nullptr)
{
  constexpr std::size_t chunk = 6000;
  constexpr std::size_t tx_offset = 12000;
  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  std::vector<RadioState> radios(4);
  std::vector<ocg::IqBuffer> records(4);
  std::vector<std::thread> peers;
  for (std::size_t d = 0; d != 4; ++d) {
    peers.emplace_back(run_ramp_tx, context, config.devices[d].tx_endpoint, chunk, tx_offset,
                       0.125F * static_cast<float>(d + 1), std::ref(radios[d]), std::ref(stop));
    peers.emplace_back(run_recording_rx, context, config.devices[d].rx_endpoint, std::ref(radios[d]),
                       std::ref(stop), std::ref(records[d]));
  }
  ocg::ChannelStateManager channel_state;
  ocg::Broker broker(config, channel_state);
  const auto stats = broker.run(std::chrono::milliseconds(800));
  stop.store(true);
  for (auto& peer : peers) {
    peer.join();
  }
  zmq_ctx_shutdown(context);
  zmq_ctx_destroy(context);
  require(stats.zmq_errors == 0 && stats.tx_sequence_gaps == 0, "parity relay reported errors");
  if (stats_out != nullptr) {
    *stats_out = stats;
  }
  return records;
}

// FNV-1a hash of the first `count` samples of every recorded port, in port
// order. The relay's output is fixed by the topology and the peers' ramps, so
// this value stays the same across runs and across changes that must not alter
// the relayed stream.
std::uint64_t relay_stream_hash(const std::vector<ocg::IqBuffer>& records, std::size_t count)
{
  std::uint64_t hash = 1469598103934665603ULL;
  for (const auto& record : records) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(record.data());
    for (std::size_t i = 0; i != count * sizeof(ocg::IqSample); ++i) {
      hash ^= bytes[i];
      hash *= 1099511628211ULL;
    }
  }
  return hash;
}

void scenario_relay_knobs_bit_identical()
{
  const std::string path = "/tmp/ocg-test-relay-parity-" + std::to_string(::getpid()) + ".yaml";
  {
    std::ofstream out(path);
    out << kParityTopology;
  }
  const auto config = ocg::load_config_file(path);
  std::remove(path.c_str());
  const char* knobs[] = {"OCG_BROKER_SPIN", "OCG_BROKER_FEWER_COPIES", "OCG_BROKER_DIRECT_ROWS"};
  for (const char* k : knobs) {
    ::setenv(k, "0", 1); // baseline: the pre-S15 relay path
  }
  const auto base = run_parity_relay(config);
  for (const char* k : knobs) {
    ::setenv(k, "1", 1);
  }
  const auto fast = run_parity_relay(config);
  for (const char* k : knobs) {
    ::unsetenv(k);
  }
  // Compare the new notified handoffs with explicit sleep polling as well as
  // spinning, across partial batches and two-port matrix nodes.
  ::setenv("OCG_BROKER_POLL_US", "50", 1);
  const auto polled = run_parity_relay(config);
  ::unsetenv("OCG_BROKER_POLL_US");
  std::size_t compared = 0;
  for (std::size_t d = 0; d != 4; ++d) {
    const std::size_t n = std::min({base[d].size(), fast[d].size(), polled[d].size()});
    require(n >= 23040, "parity relay: a port received less than one batch");
    for (std::size_t i = 0; i != n; ++i) {
      if (base[d][i].i != fast[d][i].i || base[d][i].q != fast[d][i].q ||
          base[d][i].i != polled[d][i].i || base[d][i].q != polled[d][i].q) {
        std::cerr << "port " << d << " sample " << i << " differs\n";
        require(false, "relay knobs changed the RX stream");
      }
    }
    compared += n;
  }
  std::cout << "notified/spin/polled relay parity: " << compared << " samples bit-identical across 4 ports\n";
  std::cout << "relay stream hash=" << std::hex << relay_stream_hash(base, 23040) << std::dec
            << " (first 23040 samples of each of 4 ports)\n";
}

#if OCUDU_GPU_CHANNEL_HAS_CUDA
// With copied host memory the nodes on the GPU channel path read GPU rings.
// With mapped host memory the kernels read the same windows in place from the
// TX rings, and no GPU ring exists. The two relays must give the same stream.
// The TX rings hold ten batches and the relay runs for hundreds, so windows
// wrap in the rings many times and the kernels read them from the wrap
// extension of the GPU rings.
void compare_gpu_ring_relay(const ocg::TopologyConfig& config, const char* name)
{
  auto copied = config;
  copied.runtime.backend = ocg::Backend::Cuda;
  copied.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
  auto mapped = copied;
  mapped.runtime.cuda_host_memory = ocg::CudaHostMemory::ZeroCopy;
  ocg::BrokerStats mapped_stats;
  const auto base = run_parity_relay(mapped, &mapped_stats);
  require(mapped_stats.gpu_ring_copies == 0, "GPU ring relay: mapped host memory copied to a GPU ring");
  ocg::BrokerStats stats;
  const auto ringed = run_parity_relay(copied, &stats);
  require(stats.gpu_ring_copies > 0, "GPU ring relay: no message was copied to a GPU ring");
  std::size_t compared = 0;
  for (std::size_t d = 0; d != 4; ++d) {
    const std::size_t n = std::min(base[d].size(), ringed[d].size());
    // More than the ten batches of a TX ring, so wrapped windows are compared.
    require(n >= 20 * 23040, "GPU ring relay: a port received less than twenty batches");
    for (std::size_t i = 0; i != n; ++i) {
      if (base[d][i].i != ringed[d][i].i || base[d][i].q != ringed[d][i].q) {
        std::cerr << "port " << d << " sample " << i << " differs\n";
        require(false, "the GPU rings changed the RX stream");
      }
    }
    compared += n;
  }
  std::cout << "GPU ring relay parity (" << name << "): " << compared
            << " samples bit-identical to mapped host memory across 4 ports, " << stats.gpu_ring_copies
            << " messages copied, stream hash=" << std::hex << relay_stream_hash(ringed, 23040) << std::dec << "\n";
}

// Four one-port radios in two pairs. `chain_to_gnb_a` is the model chain of
// the lane into gnb_a; every other lane starts with tdl.
ocg::TopologyConfig make_two_pair_config(const char* chain_to_gnb_a)
{
  const std::string tdl = "      - type: tdl\n        taps:\n          - delay_samples: 0.0\n"
                          "            gain_db: -3.0\n            phase_rad: 0.4\n";
  std::string text = R"yaml(runtime:
  backend: cuda
  cuda_host_memory: copy
  batch_samples: 23040
  queue_samples: 230400
devices:
  - id: gnb_a
    role: gnb
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25720
    rx_endpoint: tcp://127.0.0.1:25721
  - id: ue_a
    role: ue
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25722
    rx_endpoint: tcp://127.0.0.1:25723
  - id: gnb_b
    role: gnb
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25724
    rx_endpoint: tcp://127.0.0.1:25725
  - id: ue_b
    role: ue
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:25726
    rx_endpoint: tcp://127.0.0.1:25727
links:
  - from: gnb_a
    to: ue_a
    model: m
  - from: ue_a
    to: gnb_a
    model: to_gnb_a
  - from: gnb_b
    to: ue_b
    model: m
  - from: ue_b
    to: gnb_b
    model: m
models:
  m:
    chain:
)yaml";
  text += tdl + "  to_gnb_a:\n    chain:\n" + chain_to_gnb_a;
  const std::string file = "/tmp/ocg-test-gpu-ring-pairs-" + std::to_string(::getpid()) + ".yaml";
  {
    std::ofstream out(file);
    out << text;
  }
  auto loaded = ocg::load_config_file(file);
  std::remove(file.c_str());
  return loaded;
}

void scenario_gpu_ring_relay_bit_identical()
{
  const std::string path = "/tmp/ocg-test-gpu-ring-relay-" + std::to_string(::getpid()) + ".yaml";
  {
    std::ofstream out(path);
    out << kParityTopology;
  }
  auto config = ocg::load_config_file(path);
  std::remove(path.c_str());
  config.runtime.backend = ocg::Backend::Cuda;
  config.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
  compare_gpu_ring_relay(config, "two 2x2 nodes");

  const char* tdl_chain = "      - type: tdl\n        taps:\n          - delay_samples: 0.0\n"
                          "            gain_db: 0.0\n            phase_rad: 0.0\n";
  // A lane that does not start with tdl puts its node on the host staging
  // path, which shapes the input on the CPU.
  const char* staged_chain = "      - type: path_loss\n        path_loss_db: 3.0\n";

  // Which nodes read GPU rings, and whether the processor takes one.
  struct Probe {
    bool gnb_a = false;
    bool ue_a = false;
    bool registers = false;
  };
  const auto probe = [](const ocg::TopologyConfig& topology) {
    ocg::ChannelStateManager channel_state;
    auto processor = ocg::create_channel_processor(topology, channel_state);
    Probe result;
    result.gnb_a = processor->reads_gpu_ring("gnb_a");
    result.ue_a = processor->reads_gpu_ring("ue_a");
    ocg::IqBuffer storage(4096);
    try {
      processor->register_gpu_ring(storage);
      result.registers = true;
    } catch (const std::exception&) {
    }
    processor->release_gpu_rings();
    return result;
  };
  const auto all_tdl = make_two_pair_config(tdl_chain);
  const auto mixed = make_two_pair_config(staged_chain);
  {
    const Probe p = probe(all_tdl);
    require(p.gnb_a && p.ue_a && p.registers, "copied host memory: nodes on the GPU channel path read GPU rings");
  }
  {
    // Mapped host memory: the kernels read the caller's samples in place.
    auto mapped = all_tdl;
    mapped.runtime.cuda_host_memory = ocg::CudaHostMemory::ZeroCopy;
    const Probe p = probe(mapped);
    require(!p.gnb_a && !p.ue_a && !p.registers, "mapped host memory: no node reads a GPU ring and none registers");
  }
  {
    const Probe p = probe(mixed);
    require(!p.gnb_a && p.ue_a && p.registers,
            "a node on the host staging path reads no GPU ring; the other nodes still do");
  }
  {
    auto cpu = all_tdl;
    cpu.runtime.backend = ocg::Backend::Cpu;
    const Probe p = probe(cpu);
    require(!p.gnb_a && !p.ue_a && !p.registers, "the CPU backend has no GPU ring");
  }

  // A node that reads GPU rings has no other input: samples that lie in no GPU
  // ring are refused, not copied in the call. The same call is served once the
  // samples are in a GPU ring.
  {
    ocg::IqBuffer input(23040, ocg::IqSample{0.25F, -0.5F});
    ocg::IqBuffer output(23040);
    const std::vector<ocg::SuperpositionInput> lanes = {
        {.link_key = "gnb_a>ue_a:m", .model = &all_tdl.models.at("m"), .samples = input}};
    std::string refusal;
    {
      ocg::ChannelStateManager channel_state;
      auto processor = ocg::create_channel_processor(all_tdl, channel_state);
      try {
        processor->process_superposition("ue_a", lanes, nullptr, 23040000, std::span<ocg::IqSample>(output));
      } catch (const std::exception& e) {
        refusal = e.what();
      }
    }
    require(refusal.find("outside every GPU ring") != std::string::npos,
            "input samples outside every GPU ring are refused");
    ocg::ChannelStateManager channel_state;
    auto processor = ocg::create_channel_processor(all_tdl, channel_state);
    processor->register_gpu_ring(input);
    processor->copy_to_gpu_ring(input);
    processor->process_superposition("ue_a", lanes, nullptr, 23040000, std::span<ocg::IqSample>(output));
    require(processor->last_timings().gpu_ring, "the window read its input from a GPU ring");
    require(output[100].i != 0.0F || output[100].q != 0.0F, "the window produced samples from the GPU ring");
    processor->release_gpu_rings();
  }

  // The direct pointer table for explicit inputs holds 128 sources.
  // Copied input enforces that limit at startup. Mapped input supports
  // larger nodes with a packed buffer.
  {
    const auto fan_in = [](std::size_t sources, ocg::CudaHostMemory memory) {
      ocg::TopologyConfig config;
      config.runtime.backend = ocg::Backend::Cuda;
      config.runtime.cuda_host_memory = memory;
      config.runtime.batch_samples_auto = false;
      config.runtime.batch_samples = 1024;
      config.runtime.queue_samples = 8192;
      const auto endpoint = [](std::size_t k) { return "tcp://127.0.0.1:" + std::to_string(26000 + k); };
      config.devices.push_back({.id = "rx", .role = "gnb", .sample_rate_hz = 23040000,
                                .tx_endpoint = endpoint(0), .rx_endpoint = endpoint(1)});
      for (std::size_t s = 0; s != sources; ++s) {
        const std::string id = "tx" + std::to_string(s);
        config.devices.push_back({.id = id, .role = "ue", .sample_rate_hz = 23040000,
                                  .tx_endpoint = endpoint(2 * s + 2), .rx_endpoint = endpoint(2 * s + 3)});
        config.links.push_back({.from = id, .to = "rx", .model = "clean"});
      }
      ocg::ModelConfig model;
      model.id = "clean";
      model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                             .params = {},
                             .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                             .taps_declared = true});
      config.models.emplace(model.id, model);
      return config;
    };
    const auto prepare_error = [](const ocg::TopologyConfig& topology) {
      try {
        ocg::ChannelStateManager channel_state;
        (void)ocg::create_channel_processor(topology, channel_state);
      } catch (const std::exception& e) {
        return std::string(e.what());
      }
      return std::string();
    };
    require(prepare_error(fan_in(128, ocg::CudaHostMemory::Copy)).empty(),
            "copied host memory takes a node with 128 source ports");
    require(prepare_error(fan_in(129, ocg::CudaHostMemory::Copy)).find("takes at most 128") != std::string::npos,
            "copied host memory refuses a node with 129 source ports");
    require(prepare_error(fan_in(129, ocg::CudaHostMemory::ZeroCopy)).empty(),
            "mapped host memory takes a node with 129 source ports");
  }

  // The mixed topology relays the same stream as with mapped host memory: the
  // node on the host staging path reads the TX ring of a port that also has a
  // GPU ring.
  compare_gpu_ring_relay(mixed, "one node on host staging");

  // GPU rings read every window in place; the broker refuses the knob that
  // copies windows out of the TX rings.
  ::setenv("OCG_BROKER_FEWER_COPIES", "0", 1);
  std::string knob_refusal;
  try {
    ocg::ChannelStateManager channel_state;
    ocg::Broker broker(all_tdl, channel_state);
    (void)broker.run(std::chrono::milliseconds(50));
  } catch (const std::exception& e) {
    knob_refusal = e.what();
  }
  ::unsetenv("OCG_BROKER_FEWER_COPIES");
  require(knob_refusal.find("OCG_BROKER_FEWER_COPIES=0") != std::string::npos,
          "OCG_BROKER_FEWER_COPIES=0 is refused with GPU rings");
}
#endif

// One gNB + two UEs on the CPU backend, endpoints at base_port.. base_port+5.
// Downlink fan-out gnb0->{ue0,ue1}; uplink fan-in {ue0,ue1}->gnb0. The two
// uplinks superpose at the gNB RX.
ocg::TopologyConfig make_multi_ue_lockstep_config(unsigned base_port)
{
  const auto ep = [base_port](unsigned k) { return "tcp://127.0.0.1:" + std::to_string(base_port + k); };
  ocg::TopologyConfig config;
  config.runtime.backend = ocg::Backend::Cpu;
  config.runtime.batch_samples_auto = false;
  config.runtime.batch_samples = 23040;
  config.runtime.queue_samples = 131072;
  config.devices = {
      {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = ep(0), .rx_endpoint = ep(1)},
      {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = ep(2), .rx_endpoint = ep(3)},
      {.id = "ue1", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = ep(4), .rx_endpoint = ep(5)}};
  config.links = {{.from = "gnb0", .to = "ue0", .model = "clean"},
                  {.from = "gnb0", .to = "ue1", .model = "clean"},
                  {.from = "ue0", .to = "gnb0", .model = "clean"},
                  {.from = "ue1", .to = "gnb0", .model = "clean"}};
  ocg::ModelConfig model;
  model.id = "clean";
  model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                         .params = {},
                         .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                         .taps_declared = true});
  config.models.emplace(model.id, model);
  return config;
}

// Samples arrive after the starvation deadline but before the notified wait's
// diagnostic timeout. Accepting ready input before checking elapsed time used
// to erase these misses. RX consumption gates TX so the source cannot prefill.
void scenario_late_ready_input_is_counted()
{
  auto config = make_multi_ue_lockstep_config(25620);
  config.devices.resize(1);
  config.links = {{.from = "gnb0", .to = "gnb0", .model = "clean"}};
  config.runtime.batch_samples = 2304; // 100 us, starvation deadline 500 us
  const std::size_t batch = config.runtime.batch_samples;
  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> received{0};
  std::thread source([&] {
    void* socket = zmq_socket(context, ZMQ_REP);
    set_timeouts(socket);
    require(zmq_bind(socket, config.devices[0].tx_endpoint.c_str()) == 0, "late source bind failed");
    ocg::IqBuffer samples(batch, ocg::IqSample{0.5F, 0.25F});
    std::uint64_t sent = 0;
    while (!stop.load()) {
      std::uint8_t request = 0;
      if (zmq_recv(socket, &request, sizeof(request), 0) < 0) {
        continue;
      }
      if (sent != 0) {
        while (!stop.load() && received.load() < sent) {
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      if (stop.load()) {
        break;
      }
      while (!stop.load() && zmq_send(socket, samples.data(), samples.size() * sizeof(ocg::IqSample), 0) < 0) {
      }
      sent += batch;
    }
    zmq_close(socket);
  });
  std::thread sink(run_sink, context, config.devices[0].rx_endpoint, std::ref(stop), std::ref(received));
  ocg::ChannelStateManager channel_state;
  ocg::Broker broker(config, channel_state);
  const auto stats = broker.run(std::chrono::milliseconds(300));
  stop.store(true);
  source.join();
  sink.join();
  zmq_ctx_shutdown(context);
  zmq_ctx_destroy(context);
  require(received.load() >= batch * 5, "late-input test did not resume enough times");
  require(stats.zmq_errors == 0 && stats.tx_sequence_gaps == 0 && stats.tx_queue_overflows == 0,
          "late-input test lost IQ or transport");
  require(stats.rx_requests >= 5 && stats.rx_starvations >= stats.rx_requests / 2,
          "ready input erased over-deadline waits");
}

void scenario_multi_ue_lockstep()
{
  const ocg::TopologyConfig config = make_multi_ue_lockstep_config(25600);

  // Sub-batch chunk (not a divisor of the 23040 batch) and a tx_offset smaller
  // than the batch: both are required to dead-lock a fixed-batch relay.
  constexpr std::size_t chunk = 6000;
  constexpr std::size_t tx_offset = 12000;

  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  RadioState gnb_radio;
  RadioState ue0_radio;
  RadioState ue1_radio;
  std::atomic<std::uint64_t> gnb_received{0};
  std::atomic<std::uint64_t> ue0_received{0};
  std::atomic<std::uint64_t> ue1_received{0};

  std::vector<std::thread> peers;
  peers.emplace_back(run_lockstep_tx, context, config.devices[0].tx_endpoint, chunk, tx_offset, std::ref(gnb_radio),
                     std::ref(stop), std::size_t{0});
  peers.emplace_back(run_lockstep_tx, context, config.devices[1].tx_endpoint, chunk, tx_offset, std::ref(ue0_radio),
                     std::ref(stop), std::size_t{0});
  peers.emplace_back(run_lockstep_tx, context, config.devices[2].tx_endpoint, chunk, tx_offset, std::ref(ue1_radio),
                     std::ref(stop), std::size_t{0});
  peers.emplace_back(run_lockstep_rx, context, config.devices[0].rx_endpoint, std::ref(gnb_radio), std::ref(stop),
                     std::ref(gnb_received));
  peers.emplace_back(run_lockstep_rx, context, config.devices[1].rx_endpoint, std::ref(ue0_radio), std::ref(stop),
                     std::ref(ue0_received));
  peers.emplace_back(run_lockstep_rx, context, config.devices[2].rx_endpoint, std::ref(ue1_radio), std::ref(stop),
                     std::ref(ue1_received));

  ocg::ChannelStateManager channel_state;
  ocg::Broker broker(config, channel_state);
  const auto stats = broker.run(std::chrono::milliseconds(800));

  stop.store(true);
  for (auto& peer : peers) {
    peer.join();
  }
  zmq_ctx_shutdown(context);
  zmq_ctx_destroy(context);

  std::cout << "multi-ue lockstep: tx_pulls=" << stats.tx_pulls << " rx_requests=" << stats.rx_requests
            << " tx_queue_overflows=" << stats.tx_queue_overflows << " tx_sequence_gaps=" << stats.tx_sequence_gaps
            << " zmq_errors=" << stats.zmq_errors << " gnb_received=" << gnb_received.load()
            << " ue0_received=" << ue0_received.load() << " ue1_received=" << ue1_received.load() << "\n";

  // The whole point of the regression: a lock-step three-device fan-in/fan-out
  // topology must keep flowing. A fixed-batch relay would hang here with
  // rx_requests at zero -- no ring ever reaches a full 23040-sample batch.
  require(stats.zmq_errors == 0, "broker reported ZMQ errors");
  require(stats.tx_sequence_gaps == 0, "broker reported TX sequence gaps");
  require(stats.tx_queue_overflows == 0, "broker reported TX queue overflows");
  require(stats.rx_requests > 0, "broker served no RX requests (multi-device relay dead-locked)");
  require(gnb_received.load() > 0, "gnb0 RX received no superposed uplink");
  require(ue0_received.load() > 0, "ue0 RX received no downlink");
  require(ue1_received.load() > 0, "ue1 RX received no downlink");

  // One time per node. The node clock was the read position of every lane
  // into the node, and it equals the clock of every link into the node. A
  // radio cannot have received more samples than its node clock counts.
  const ocg::ResolvedTopology resolved = ocg::resolve_topology(config);
  for (const auto& lane : resolved.lanes) {
    const std::uint64_t node_time = channel_state.node_clock(lane.dst_node).load();
    require(node_time > 0, "a node clock did not move");
    require(channel_state.link(lane.physical_link_key).clock.slot_start_samples == node_time,
            "a link clock differs from the clock of its destination node");
  }
  require(gnb_received.load() <= channel_state.node_clock("gnb0").load() &&
              ue0_received.load() <= channel_state.node_clock("ue0").load() &&
              ue1_received.load() <= channel_state.node_clock("ue1").load(),
          "a radio received more samples than its node clock counts");
}

// Fail-fast regression for the 2026-10-01 multi-UE wedge: the same lock-step
// topology, but the gNB radio stops transmitting part-way (its REP accepts the
// pull and never answers, as OCUDU's TX channel does once its lower PHY has
// stalled). The UEs then consume the downlink already in flight, pre-transmit
// their lock-step lead, and block on RX; every ring drains to zero and the
// relay freezes with every puller in recv_reply. Without the detector the
// broker would sit like that for the whole duration and report a clean
// event=stop; with OCG_BROKER_WEDGE_TIMEOUT_MS it must end the run early,
// flag relay_wedged and fail the strict counters.
void scenario_multi_ue_lockstep_wedge_fails_fast()
{
  const ocg::TopologyConfig config = make_multi_ue_lockstep_config(25610);
  constexpr std::size_t chunk = 6000;
  constexpr std::size_t tx_offset = 12000;
  constexpr std::size_t gnb_stall_after = 20 * chunk; // ~5 ms of virtual time

  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  RadioState gnb_radio;
  RadioState ue0_radio;
  RadioState ue1_radio;
  std::atomic<std::uint64_t> gnb_received{0};
  std::atomic<std::uint64_t> ue0_received{0};
  std::atomic<std::uint64_t> ue1_received{0};

  std::vector<std::thread> peers;
  peers.emplace_back(run_lockstep_tx, context, config.devices[0].tx_endpoint, chunk, tx_offset, std::ref(gnb_radio),
                     std::ref(stop), gnb_stall_after);
  peers.emplace_back(run_lockstep_tx, context, config.devices[1].tx_endpoint, chunk, tx_offset, std::ref(ue0_radio),
                     std::ref(stop), std::size_t{0});
  peers.emplace_back(run_lockstep_tx, context, config.devices[2].tx_endpoint, chunk, tx_offset, std::ref(ue1_radio),
                     std::ref(stop), std::size_t{0});
  peers.emplace_back(run_lockstep_rx, context, config.devices[0].rx_endpoint, std::ref(gnb_radio), std::ref(stop),
                     std::ref(gnb_received));
  peers.emplace_back(run_lockstep_rx, context, config.devices[1].rx_endpoint, std::ref(ue0_radio), std::ref(stop),
                     std::ref(ue0_received));
  peers.emplace_back(run_lockstep_rx, context, config.devices[2].rx_endpoint, std::ref(ue1_radio), std::ref(stop),
                     std::ref(ue1_received));

  // The knob is read at run(); 300 ms keeps the test short while staying far
  // above the broker's 100 ms socket timeouts and the peers' sleeps.
  setenv("OCG_BROKER_WEDGE_TIMEOUT_MS", "300", 1);
  ocg::ChannelStateManager channel_state;
  ocg::Broker broker(config, channel_state);
  const auto t0 = std::chrono::steady_clock::now();
  const auto stats = broker.run(std::chrono::milliseconds(8000));
  const auto elapsed = std::chrono::steady_clock::now() - t0;
  unsetenv("OCG_BROKER_WEDGE_TIMEOUT_MS");

  stop.store(true);
  for (auto& peer : peers) {
    peer.join();
  }
  zmq_ctx_shutdown(context);
  zmq_ctx_destroy(context);

  std::cout << "multi-ue lockstep wedge: elapsed_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
            << " tx_pulls=" << stats.tx_pulls << " rx_requests=" << stats.rx_requests
            << " relay_wedged=" << stats.relay_wedged << " zmq_errors=" << stats.zmq_errors
            << " gnb_tx_sent=" << gnb_radio.tx_sent.load() << " ue0_received=" << ue0_received.load() << "\n";

  require(stats.rx_requests > 0, "relay never flowed before the gNB stalled");
  require(gnb_radio.tx_sent.load() == gnb_stall_after, "gNB peer did not stall where the scenario said");
  require(stats.relay_wedged == 1, "wedge detector did not flag the frozen relay");
  require(stats.zmq_errors == 1, "wedge was not counted as a transport error (gate/strict path)");
  require(elapsed < std::chrono::milliseconds(4000), "wedge detector did not end the run early");
}

// ---- Pruned links and alignment ----------------------------------------------
//
// A node waits for every incoming edge, pruned or not. The samples of a pruned
// edge are not read unless its power goes into the noise, but the wait keeps
// the node in step with every one of its sources. The scenarios below use
// lock-step radios that can be held: a held radio's TX answers no pull, as a
// radio that fell behind does.

// One lock-step radio per device of `config`, and the broker on its own thread.
struct LockstepRelay {
  static constexpr std::size_t kChunk = 6000;
  static constexpr std::size_t kTxOffset = 12000;

  ocg::TopologyConfig config;
  void* context = zmq_ctx_new();
  std::atomic<bool> stop{false};
  std::vector<RadioState> radios;
  std::vector<std::atomic<std::uint64_t>> received;
  std::vector<Levels> levels;
  std::vector<std::thread> peers;
  // The manager outlives the broker: it is declared first.
  ocg::ChannelStateManager channel_state;
  std::unique_ptr<ocg::Broker> broker;
  std::thread broker_thread;
  ocg::BrokerStats stats;

  explicit LockstepRelay(ocg::TopologyConfig c)
      : config(std::move(c)),
        radios(config.devices.size()),
        received(config.devices.size()),
        levels(config.devices.size())
  {
  }

  void start_radio(std::size_t d)
  {
    peers.emplace_back(run_lockstep_tx, context, config.devices[d].tx_endpoint, kChunk, kTxOffset,
                       std::ref(radios[d]), std::ref(stop), std::size_t{0});
    peers.emplace_back([this, d] {
      run_counting_rx(context, config.devices[d].rx_endpoint, radios[d], stop, received[d], &levels[d]);
    });
  }

  // Creates the broker without running it, for a caller that needs the
  // topology's links in the channel state manager before the run starts.
  void make_broker() { broker = std::make_unique<ocg::Broker>(config, channel_state); }

  void start_broker(std::chrono::milliseconds duration)
  {
    if (!broker) {
      make_broker();
    }
    broker_thread = std::thread([this, duration] { stats = broker->run(duration); });
  }

  // Waits until every radio has received at least `samples`. The relay needs
  // some tens of milliseconds to connect before the first sample flows.
  void wait_for_flow(std::uint64_t samples)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
      bool flowing = true;
      for (const auto& r : received) {
        flowing = flowing && r.load() >= samples;
      }
      if (flowing) {
        return;
      }
      require(std::chrono::steady_clock::now() < deadline, "the relay did not start to flow");
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  // Waits for the broker's run to end, then stops the radios.
  ocg::BrokerStats finish()
  {
    broker_thread.join();
    stop.store(true);
    for (auto& peer : peers) {
      peer.join();
    }
    zmq_ctx_shutdown(context);
    zmq_ctx_destroy(context);
    return stats;
  }
};

void sleep_ms(int ms)
{
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void print_relay_stats(const char* name, const ocg::BrokerStats& stats)
{
  std::cout << name << ": rx_requests=" << stats.rx_requests << " rx_starvations=" << stats.rx_starvations
            << " tx_queue_overflows=" << stats.tx_queue_overflows << " tx_sequence_gaps=" << stats.tx_sequence_gaps
            << " zmq_errors=" << stats.zmq_errors << " relay_wedged=" << stats.relay_wedged;
}

// No IQ was lost, repeated or invented, and no worker failed.
void require_stream_intact(const ocg::BrokerStats& stats)
{
  require(stats.zmq_errors == 0, "broker reported ZMQ errors");
  require(stats.tx_sequence_gaps == 0, "broker reported TX sequence gaps");
  require(stats.tx_queue_overflows == 0, "broker reported TX queue overflows");
}

enum : std::size_t { kGnbA = 0, kUeA = 1, kGnbB = 2, kUeB = 3 };

// Two cells, A and B, each one gNB and one UE, endpoints at base_port..+7.
// The links inside a cell are "clean" (0 dB). The four links between the cells
// are "far" (150 dB path loss). With `prune`, the far links are below the
// threshold and are pruned. With `fold`, their power goes into the RX noise.
ocg::TopologyConfig make_two_cell_config(unsigned base_port, bool prune, bool fold)
{
  const auto ep = [base_port](unsigned k) { return "tcp://127.0.0.1:" + std::to_string(base_port + k); };
  ocg::TopologyConfig config;
  config.runtime.backend = ocg::Backend::Cpu;
  config.runtime.batch_samples_auto = false;
  config.runtime.batch_samples = 23040;
  config.runtime.queue_samples = 20 * 23040;
  if (prune) {
    config.runtime.prune_threshold_db = -100.0;
  }
  config.runtime.prune_fold_to_awgn = fold;
  const std::string rx_model = fold ? "floor" : "";
  const char* ids[] = {"gnbA", "ueA", "gnbB", "ueB"};
  for (unsigned d = 0; d != 4; ++d) {
    config.devices.push_back({.id = ids[d],
                              .role = (d % 2 == 0) ? "gnb" : "ue",
                              .sample_rate_hz = 23040000,
                              .tx_endpoint = ep(2 * d),
                              .rx_endpoint = ep(2 * d + 1),
                              .rx_model = rx_model});
  }
  config.links = {{.from = "gnbA", .to = "ueA", .model = "clean"}, {.from = "ueA", .to = "gnbA", .model = "clean"},
                  {.from = "gnbB", .to = "ueB", .model = "clean"}, {.from = "ueB", .to = "gnbB", .model = "clean"},
                  {.from = "gnbA", .to = "ueB", .model = "far"},   {.from = "ueA", .to = "gnbB", .model = "far"},
                  {.from = "gnbB", .to = "ueA", .model = "far"},   {.from = "ueB", .to = "gnbA", .model = "far"}};
  const ocg::ModelStep tap{.type = ocg::ModelStepType::Tdl,
                           .params = {},
                           .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                           .taps_declared = true};
  ocg::ModelConfig clean;
  clean.id = "clean";
  clean.chain.push_back(tap);
  config.models.emplace(clean.id, clean);
  ocg::ModelConfig far;
  far.id = "far";
  far.chain.push_back(tap);
  ocg::ModelStep path_loss;
  path_loss.type = ocg::ModelStepType::PathLoss;
  path_loss.params["path_loss_db"] = 150.0;
  far.chain.push_back(path_loss);
  config.models.emplace(far.id, far);
  if (fold) {
    ocg::ModelConfig floor;
    floor.id = "floor";
    ocg::ModelStep awgn;
    awgn.type = ocg::ModelStepType::Awgn;
    awgn.params["noise_power"] = 1.0e-6;
    floor.chain.push_back(awgn);
    config.models.emplace(floor.id, floor);
  }
  return config;
}

#if OCUDU_GPU_CHANNEL_HAS_CUDA
// Compare the GPU's ring indexing with an independent source of contiguous
// windows. Pruning the first source gives the active source compact index 0
// and original index 1. Its delay history and SNR measurement use source 1.
void scenario_gpu_indexed_windows()
{
  auto config = make_two_cell_config(25860, true, false);
  config.runtime.backend = ocg::Backend::Cuda;
  config.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
  config.runtime.batch_samples = 17;
  config.runtime.prune_threshold_db = -30.0;
  std::swap(config.links[1], config.links[7]); // ueB precedes ueA into gnbA
  config.models.at("far").chain.front().taps.front().delay_samples = 5.0;
  auto& clean = config.models.at("clean").chain;
  clean.front().taps.front().delay_samples = 3.25;
  clean.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"snr_db", 20.0}}});
  const auto capture = [&](bool indexed) {
    ocg::ChannelStateManager state;
    state.configure_updates({.logger = [](std::string_view) {}});
    auto proc = ocg::create_channel_processor(config, state);
    const bool pruning = config.runtime.prune_threshold_db.has_value();
    const auto history = proc->tx_history_samples();
    require(history >= 37, "reserve TX history even with pruning disabled");
    const std::size_t capacity[] = {history + 23, history + 31};
    const auto sample = [&](std::size_t k, std::uint64_t t) {
      const float value = static_cast<float>(1 + k * 100 + t % capacity[k]);
      return ocg::IqSample{value, -0.5F * value};
    };
    ocg::IqBuffer storage[2];
    ocg::TxRingBinding rings[2];
    require(proc->indexes_tx_rings("gnbA"), "expected GPU indexing for gnbA");
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "ueB>gnbA:far", .model = &config.models.at("far")},
        {.link_key = "ueA>gnbA:clean", .model = &config.models.at("clean")}};
    for (std::size_t k = 0; k < inputs.size(); ++k) {
      auto& buf = storage[k];
      buf.resize(indexed ? capacity[k] + config.runtime.batch_samples : config.runtime.batch_samples);
      proc->register_gpu_ring(buf);
      if (indexed) {
        for (std::size_t j = 0; j < buf.size(); ++j) buf[j] = sample(k, j);
        proc->copy_to_gpu_ring(buf);
        rings[k] = {buf, capacity[k]};
      }
    }
    if (indexed) {
      auto short_rings = std::vector<ocg::TxRingBinding>{rings[0], rings[1]};
      short_rings[0].storage = short_rings[0].storage.first(capacity[0]);
      bool refused = false;
      try {
        proc->bind_tx_rings("gnbA", short_rings);
      } catch (const std::runtime_error&) {
        refused = true;
      }
      require(refused, "TX storage without a wrap extension was accepted");
      short_rings[0] = {rings[0].storage, history};
      refused = false;
      try {
        proc->bind_tx_rings("gnbA", short_rings);
      } catch (const std::runtime_error&) {
        refused = true;
      }
      require(refused, "TX storage with no room beyond the history was accepted");
      proc->bind_tx_rings("gnbA", rings);
    }
    ocg::IqBuffer output;
    std::size_t step = 0;
    for (const std::size_t count : {13, 17, 4, 16, 11, 17, 3, 17}) {
      if (pruning && (step == 3 || step == 6)) {
        const auto reply = state.handle_update(R"({"link_id":"ueB>gnbA:far","param":"path_loss_db","value":0})");
        require(reply.find("\"ok\":true") != std::string::npos, "reactivation update rejected");
      } else if (pruning && step == 4) {
        const auto reply = state.handle_update(R"({"link_id":"ueB>gnbA:far","param":"path_loss_db","value":40})");
        require(reply.find("\"ok\":true") != std::string::npos, "pruning update rejected");
      } else if (pruning && step == 5) {
        // Only 17 samples belong to the new profile at the second return.
        const auto reply = state.handle_update(
            R"({"type":"profile_swap","link_id":"ueB>gnbA:far","taps":[{"delay_samples":20,"gain_db":0,"phase_rad":0}]})");
        require(reply.find("\"ok\":true") != std::string::npos, "profile update while pruned rejected");
      }
      auto& w = state.begin_window("gnbA", inputs, 1, count);
      // Cross both ring boundaries in the third window. The five samples
      // preceding the first reactivation then straddle the boundary.
      const auto period = capacity[0] * capacity[1];
      if (step == 0) w.start = ((std::uint64_t{1} << 32) / period + 2) * period - 32;
      if (step == 3) require(w.start % capacity[0] == 2, "history did not cross the ring boundary");
      require(w.lanes[0].active == (!pruning || step == 3 || step >= 6) && w.lanes[1].active, "unexpected active edges");
      if (!indexed) {
        for (std::size_t k = 0; k < inputs.size(); ++k) {
          for (std::size_t j = 0; j < count; ++j) storage[k][j] = sample(k, w.start + j);
          inputs[k].samples = std::span<const ocg::IqSample>(storage[k].data(), count);
          proc->copy_to_gpu_ring(inputs[k].samples);
        }
      }
      output.resize(output.size() + count);
      std::span<ocg::IqSample> rows[] = {std::span<ocg::IqSample>(output).last(count)};
      state.fold(w, inputs);
      proc->process_window("gnbA", w, inputs, nullptr, 23040000, rows);
      if (!pruning) {
        // Evaluate the taps on the generated signal directly, independent
        // of both storage paths. The ring contains nonzero data before
        // stream start and beyond the window. Neither region is valid.
        const auto delayed = [&](int port, int j, double delay) {
          std::array<float, ocg::kTdlFracFilterTaps> coeff;
          const int whole = static_cast<int>(std::floor(delay));
          ocg::compute_windowed_sinc_taps(delay - whole, coeff);
          ocg::IqSample sum{};
          const int first = -static_cast<int>(output.size() - count);
          for (int i = 0; i < ocg::kTdlFracFilterTaps; ++i) {
            const int t = j - whole + ocg::kTdlFracFilterTaps / 2 - 1 - i;
            if (t < first || t >= static_cast<int>(count)) continue;
            const auto x = sample(port, w.start + t);
            sum.i = std::fma(coeff[i], x.i, sum.i);
            sum.q = std::fma(coeff[i], x.q, sum.q);
          }
          return sum;
        };
        for (std::size_t j = 0; j < count; ++j) {
          const auto a = delayed(0, j, config.models.at("far").chain.front().taps.front().delay_samples);
          const auto b = delayed(1, j, clean.front().taps.front().delay_samples);
          require(rows[0][j].i == a.i + b.i && rows[0][j].q == a.q + b.q,
                  "wrong delayed sample across short windows or TX ring wrap");
        }
      }
      state.complete_window(w);
      ++step;
    }
    proc->release_gpu_rings();
    return output;
  };
  const auto expected = capture(false);
  const auto actual = capture(true);
  require(expected.size() == actual.size() &&
              std::memcmp(expected.data(), actual.data(), actual.size() * sizeof(ocg::IqSample)) == 0,
          "GPU indexing changed the samples across wrap, pruning or reactivation");

  // The longer delay spans several windows and wraps on the first
  // nonzero read. Earlier samples remain available without pruning.
  config.runtime.prune_threshold_db.reset();
  auto& far = config.models.at("far").chain;
  far.front().taps.front().delay_samples = 37.0;
  far.back().params["path_loss_db"] = 0.0;
  clean.pop_back(); // no noise in the independent reference
  clean.front().taps.front().delay_samples = 5.25;
  const auto bound = capture(true);
  const auto explicit_input = capture(false);
  require(bound.size() == explicit_input.size() &&
              std::memcmp(bound.data(), explicit_input.data(), bound.size() * sizeof(ocg::IqSample)) == 0,
          "GPU history differs between ring and explicit inputs without pruning");
}
#endif

struct HoldResult {
  std::uint64_t advance = 0; // samples UE A received while cell B was held
  std::int64_t skew = 0;     // samples UE A had received more than UE B at the end of the hold
  ocg::BrokerStats stats;
};

// Lets both cells flow, then holds cell B's radios for 150 ms and reports how
// far cell A went on in that time and how far ahead of cell B it ended.
HoldResult hold_cell_b(const ocg::TopologyConfig& config)
{
  LockstepRelay relay(config);
  for (std::size_t d = 0; d != 4; ++d) {
    relay.start_radio(d);
  }
  relay.start_broker(std::chrono::milliseconds(1000));
  relay.wait_for_flow(10 * 23040);
  relay.radios[kGnbB].hold.store(true);
  relay.radios[kUeB].hold.store(true);
  const std::uint64_t before = relay.received[kUeA].load();
  sleep_ms(150);
  HoldResult result;
  const std::uint64_t held_a = relay.received[kUeA].load();
  const std::uint64_t held_b = relay.received[kUeB].load();
  result.advance = held_a - before;
  result.skew = static_cast<std::int64_t>(held_a) - static_cast<std::int64_t>(held_b);
  relay.radios[kGnbB].hold.store(false);
  relay.radios[kUeB].hold.store(false);
  result.stats = relay.finish();
  require(relay.received[kUeB].load() > held_b, "cell B must flow again after the hold");
  return result;
}

// Cell A stops with cell B when cell B's radios are behind, whether the links
// between the cells are pruned, pruned and folded into the noise, or not
// pruned at all.
//
// Not waiting for a pruned link was tried and measured. Two cells joined only
// by pruned links then run on their own: the faster one goes ahead until the
// rings between the cells are full, and a link that returns finds its node up
// to one ring ahead of its source. On the live two-cell gate the cells drifted
// apart by a whole ring within a minute.
void scenario_pruned_links_are_still_waited_for()
{
  constexpr std::uint64_t batch = 23040;
  constexpr std::int64_t sbatch = 23040; // for the signed skew
  struct Mode {
    const char* name;
    unsigned base_port;
    bool prune;
    bool fold;
    ocg::Backend backend = ocg::Backend::Cpu;
  };
  const Mode modes[] = {{"two cells, pruned", 25800, true, false},
                        {"two cells, pruned and folded", 25810, true, true},
                        {"two cells, pruning off", 25820, false, false},
#if OCUDU_GPU_CHANNEL_HAS_CUDA
                        {"two cells, GPU rings and noise folding", 25870, true, true, ocg::Backend::Cuda},
#endif
  };
  for (const Mode& mode : modes) {
    auto config = make_two_cell_config(mode.base_port, mode.prune, mode.fold);
    config.runtime.backend = mode.backend;
    config.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
    const auto result = hold_cell_b(config);
    if (mode.backend == ocg::Backend::Cuda) {
      require(result.stats.gpu_ring_copies > 0, "noise folding relay did not use GPU rings");
    }
    print_relay_stats(mode.name, result.stats);
    std::cout << " advance=" << result.advance << " skew=" << result.skew << "\n";
    require_stream_intact(result.stats);
    require(result.advance <= 3 * batch && std::abs(result.skew) <= 3 * sbatch,
            "a cell went on while a source of one of its nodes was behind");
  }
}

// A pruned link returns while the relay runs. It comes in once and stays, and
// the node hears only what its sources sent: nothing is skipped, repeated or
// filled in.
void scenario_returning_link_comes_in_once()
{
  constexpr std::uint64_t batch = 23040;
  const auto config = make_two_cell_config(25840, /*prune=*/true, /*fold=*/false);
  LockstepRelay relay(config);
  for (std::size_t d = 0; d != 4; ++d) {
    relay.start_radio(d);
  }
  relay.make_broker();
  relay.channel_state.configure_updates({.logger = [](std::string_view) {}});
  relay.start_broker(std::chrono::milliseconds(1000));
  relay.wait_for_flow(10 * batch);
  sleep_ms(100);
  // The link from UE B to gNB A returns: its path loss drops to 0 dB.
  const auto reply =
      relay.channel_state.handle_update(R"({"link_id":"ueB>gnbA:far","param":"path_loss_db","value":0})");
  require(reply.find("\"ok\":true") != std::string::npos, "the channel update was rejected");
  const auto stats = relay.finish();
  const Levels& heard = relay.levels[kGnbA];
  print_relay_stats("two cells, link returns", stats);
  std::cout << " gnbA_half=" << heard.half.load() << " gnbA_one=" << heard.one.load()
            << " gnbA_other=" << heard.zero.load() + heard.other.load() << " gnbA_changes=" << heard.changes.load()
            << "\n";
  require_stream_intact(stats);
  // gNB A hears UE A alone (0.5), then UE A and UE B together (1.0).
  require(heard.half.load() >= 10 * batch && heard.one.load() >= 10 * batch,
          "gNB A did not hear the link before and after it returned");
  require(heard.zero.load() + heard.other.load() == 0, "gNB A received samples that no source sent");
  require(heard.changes.load() == 1, "the returned link must come in once and stay");
}

// A node whose incoming links are all pruned puts out silence, and still
// waits for its sources.
void scenario_node_with_every_link_pruned()
{
  constexpr std::uint64_t batch = 23040;
  auto config = make_two_cell_config(25850, /*prune=*/true, /*fold=*/false);
  config.devices.resize(2); // gnbA, ueA
  config.links = {{.from = "gnbA", .to = "ueA", .model = "far"}, {.from = "ueA", .to = "gnbA", .model = "clean"}};
  LockstepRelay relay(config);
  relay.start_radio(kGnbA);
  relay.start_radio(kUeA);
  relay.start_broker(std::chrono::milliseconds(1000));
  relay.wait_for_flow(10 * batch);
  relay.radios[kGnbA].hold.store(true);
  const std::uint64_t before = relay.received[kUeA].load();
  sleep_ms(150);
  const std::uint64_t advance = relay.received[kUeA].load() - before;
  relay.radios[kGnbA].hold.store(false);
  const auto stats = relay.finish();
  const Levels& heard = relay.levels[kUeA];
  print_relay_stats("every link pruned", stats);
  std::cout << " advance=" << advance << " ueA_zero=" << heard.zero.load() << "\n";
  require_stream_intact(stats);
  require(advance <= 3 * batch, "a node with every link pruned went on without its source");
  require(relay.received[kUeA].load() > before + 10 * batch, "the relay did not flow after the hold");
  require(heard.zero.load() == relay.received[kUeA].load(), "a node with every link pruned must output silence");
}

// A delay must remain recoverable without turning into an unrestricted burst.
// These tests use the actual pacing class and a synthetic clock; no sleeps or
// OS scheduling thresholds are involved.
void scenario_pacer_recovers_without_unbounded_bursts()
{
  using namespace std::chrono;
  using Clock = ocg::RealTimePacer::Clock;
  constexpr std::uint64_t rate = 23040000;
  constexpr std::size_t batch = 23040;
  const Clock::time_point epoch{};
  ocg::RealTimePacer pacer(rate, milliseconds(1));
  require(pacer.duration_for(batch) == milliseconds(1), "one batch must represent exactly 1 ms");
  require(pacer.duration_for(rate * 86400ULL) == hours(24), "long-run duration arithmetic overflowed");
  require(pacer.charge(epoch, batch) == epoch, "first publication must anchor the clock");
  pacer.published(epoch);

  auto now = epoch + seconds(1);
  std::uint64_t samples = batch;
  std::vector<Clock::time_point> publications;
  std::size_t first = 0;
  unsigned immediate = 0;
  bool recovered = false;
  for (unsigned i = 0; i != 110000; ++i) {
    const auto nominal = epoch + pacer.duration_for(samples);
    const auto due = pacer.charge(now, batch);
    require(due >= nominal, "recovery published ahead of the original nominal schedule");
    now = std::max(now, due);
    pacer.published(now);
    samples += batch;
    if (now == epoch + seconds(1)) {
      ++immediate;
    }
    publications.push_back(now);
    while (publications[first] < now - seconds(1)) {
      ++first;
    }
    // 1010 nominal batches/s plus the bounded packet/credit boundary.
    require(publications.size() - first <= 1013, "recovery exceeded its sustained release envelope");
    if (i > 1000 && now == nominal) {
      recovered = true;
      break;
    }
  }
  require(immediate <= 2 && immediate >= 1, "idle time became an unlimited recovery burst");
  require(recovered && pacer.lag() == Clock::duration::zero(), "pacer discarded delay instead of recovering it");

  // A smaller example: due at 10 ms, ready at 14 ms. The old clock permanently
  // rebased by 3 ms; recovery must eventually rejoin the original schedule.
  ocg::RealTimePacer short_stall(rate, milliseconds(1));
  for (int i = 0; i != 10; ++i) {
    const auto at = epoch + milliseconds(i);
    require(short_stall.charge(at, batch) == at, "timely clock drifted");
    short_stall.published(at);
  }
  now = epoch + milliseconds(14);
  recovered = false;
  for (int i = 10; i != 510; ++i) {
    const auto due = short_stall.charge(now, batch);
    now = std::max(now, due);
    short_stall.published(now);
    if (now == epoch + milliseconds(i)) {
      recovered = true;
      break;
    }
  }
  require(recovered, "4 ms stall left a permanent offset in the nominal clock");
}

void scenario_pacer_accounts_for_late_publication()
{
  using namespace std::chrono;
  using Clock = ocg::RealTimePacer::Clock;
  const Clock::time_point epoch{};
  constexpr std::size_t batch = 23040;
  ocg::RealTimePacer pacer(23040000, milliseconds(1));
  pacer.charge(epoch, batch);
  pacer.published(epoch);
  require(pacer.charge(epoch, batch) == epoch + milliseconds(1), "timely slot was not paced");
  const auto resumed = epoch + seconds(1);
  pacer.published(resumed); // the sleeping publication woke almost a second late
  unsigned immediate_after_wake = 0;
  for (unsigned i = 0; i != 4; ++i) {
    const auto due = pacer.charge(resumed, batch);
    pacer.published(std::max(resumed, due));
    if (due > resumed) {
      break;
    }
    ++immediate_after_wake;
  }
  require(immediate_after_wake <= 1, "late sleeping publication escaped the burst budget");
}

void scenario_pacer_preserves_fragment_time()
{
  using namespace std::chrono;
  using Clock = ocg::RealTimePacer::Clock;
  const Clock::time_point epoch{};
  ocg::RealTimePacer pacer(23040000, milliseconds(1));
  constexpr std::size_t fragments[] = {1, 2500, 23040, 7, 23041};
  std::uint64_t samples = 0;
  for (unsigned repeat = 0; repeat != 10000; ++repeat) {
    for (const auto count : fragments) {
      const auto expected = epoch + pacer.duration_for(samples);
      const auto due = pacer.charge(expected, count);
      require(due == expected, "fragment rounding changed the original clock schedule");
      pacer.published(due);
      samples += count;
    }
  }
}

} // namespace

// With an argument, runs only the scenarios whose name contains it.
int main(int argc, char** argv)
{
  const std::string only = argc > 1 ? argv[1] : "";
  const auto run = [&only](std::string_view name, void (*scenario)()) {
    if (name.find(only) != std::string_view::npos) {
      std::cout << "scenario " << name << "\n" << std::flush;
      scenario();
    }
  };
  run("nominal_timing_crosses_arbitrary_fragment_boundaries",
      scenario_nominal_timing_crosses_arbitrary_fragment_boundaries);
  run("relay_knobs_bit_identical", scenario_relay_knobs_bit_identical);
#if OCUDU_GPU_CHANNEL_HAS_CUDA
  run("gpu_indexed_windows", scenario_gpu_indexed_windows);
  run("gpu_ring_relay_bit_identical", scenario_gpu_ring_relay_bit_identical);
#endif
  run("pacer_recovers_without_unbounded_bursts", scenario_pacer_recovers_without_unbounded_bursts);
  run("pacer_accounts_for_late_publication", scenario_pacer_accounts_for_late_publication);
  run("pacer_preserves_fragment_time", scenario_pacer_preserves_fragment_time);
  run("loopback", [] { scenario_loopback(); });
  run("loopback_24_threads", [] { scenario_loopback(24); });
  run("multi_ue_lockstep", scenario_multi_ue_lockstep);
  run("late_ready_input_is_counted", scenario_late_ready_input_is_counted);
  run("multi_ue_lockstep_wedge_fails_fast", scenario_multi_ue_lockstep_wedge_fails_fast);
  run("pruned_links_are_still_waited_for", scenario_pruned_links_are_still_waited_for);
  run("returning_link_comes_in_once", scenario_returning_link_comes_in_once);
  run("node_with_every_link_pruned", scenario_node_with_every_link_pruned);
  std::cout << "test_broker OK\n";
  return 0;
}
