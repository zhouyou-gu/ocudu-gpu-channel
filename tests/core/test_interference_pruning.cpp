// Interference pruning unit, parity, reactivation, and AWGN-folding tests.
//
// Exercises:
//   1. Config parsing and validation (including rejection + negative controls).
//   2. Static 1x1 multi-cell pruning accuracy, active_lanes accounting, and
//      negative control (over-pruning a strong interferer changes output).
//   3. All-edges-pruned zero output and receiver-model preservation.
//   4. 2x2 MIMO edge pruning with CPU/CUDA parity across both RX rows.
//   5. Dynamic path_loss_db and profile_swap transitions,
//      reactivation with preserved delay history, and CPU/CUDA parity.
//   6. Residual AWGN folding (`prune_fold_to_awgn`) analytic variance check
//      and silent-window independence check on both CPU and CUDA.

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/cpu_backend.h"
#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include "test_processors.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <numbers>
#include <string>
#include <unistd.h>
#include <vector>

#if OCUDU_GPU_CHANNEL_HAS_CUDA
#include "ocudu_gpu_channel/backend.h"
#include "ocudu_gpu_channel/cuda_backend.h"
#endif

namespace {

void require(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

float max_abs_diff(const std::vector<ocg::IqSample>& a,
                   const std::vector<ocg::IqSample>& b)
{
  float m = 0.0F;
  for (std::size_t i = 0; i < a.size(); ++i) {
    m = std::max(m, std::fabs(a[i].i - b[i].i));
    m = std::max(m, std::fabs(a[i].q - b[i].q));
  }
  return m;
}

double avg_power(const std::vector<ocg::IqSample>& samples)
{
  if (samples.empty()) {
    return 0.0;
  }
  double sum = 0.0;
  for (const auto& s : samples) {
    sum += static_cast<double>(s.i) * s.i + static_cast<double>(s.q) * s.q;
  }
  return sum / static_cast<double>(samples.size());
}

std::vector<ocg::IqSample> make_signal(std::size_t count, float freq_scale, float phase_offset)
{
  std::vector<ocg::IqSample> out(count);
  for (std::size_t i = 0; i != count; ++i) {
    const float angle = freq_scale * static_cast<float>(i) + phase_offset;
    out[i] = {std::cos(angle), std::sin(angle)};
  }
  return out;
}

ocg::ModelConfig make_tdl_pathloss_model(const std::string& id, double path_loss_db,
                                         double tap0_delay = 0.0, double tap0_gain_db = 0.0)
{
  ocg::ModelConfig m;
  m.id = id;
  ocg::ModelStep tdl;
  tdl.type = ocg::ModelStepType::Tdl;
  tdl.taps_declared = true;
  tdl.taps.push_back({.delay_samples = tap0_delay, .gain_db = tap0_gain_db, .phase_rad = 0.0});
  m.chain.push_back(std::move(tdl));
  ocg::ModelStep pl;
  pl.type = ocg::ModelStepType::PathLoss;
  pl.params["path_loss_db"] = path_loss_db;
  m.chain.push_back(std::move(pl));
  return m;
}

ocg::ModelConfig make_rx_noise_model(const std::string& id, double noise_power)
{
  ocg::ModelConfig m;
  m.id = id;
  ocg::ModelStep awgn;
  awgn.type = ocg::ModelStepType::Awgn;
  awgn.params["noise_power"] = noise_power;
  m.chain.push_back(std::move(awgn));
  return m;
}

bool has_cuda_gpu()
{
#if OCUDU_GPU_CHANNEL_HAS_CUDA
  return ocg::cuda_runtime_probe();
#else
  return false;
#endif
}

// The pruning result of the node's last window.
struct WindowCounts {
  std::size_t active_lanes = 0;
  std::size_t total_lanes = 0;
  double folded_noise_power = 0.0;
  // From the processor's timings of its last call (CUDA): lanes whose tap
  // state on the device was rebuilt, and whether the device channel ran.
  std::size_t device_state_refreshes = 0;
  bool used_device_channel = false;
};

WindowCounts window_counts(ocg::ChannelProcessor& proc, const std::string& node)
{
  const ocg::ChannelWindow& window = proc.channel_state().window(node);
  return {.active_lanes = window.active_lanes,
          .total_lanes = window.lanes.size(),
          .folded_noise_power = window.mean_extra_noise(),
          .device_state_refreshes = proc.last_timings().device_state_refreshes,
          .used_device_channel = proc.last_timings().used_device_channel};
}

std::string write_temp_yaml(const std::string& body)
{
  static int seq = 0;
  const std::string path =
      "/tmp/ocg_test_prune_" + std::to_string(getpid()) + "_" + std::to_string(++seq) + ".yaml";
  std::ofstream out(path);
  out << body;
  out.close();
  return path;
}

void test_config_parsing_and_validation()
{
  const std::string base_devices_and_models = R"(
devices:
  - id: gnb0
    role: gnb
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:4000
    rx_endpoint: tcp://*:4001
    rx_model: rx_noise
    tx_mean_power: 0.25
  - id: ue0
    role: ue
    sample_rate_hz: 23040000
    tx_endpoint: tcp://127.0.0.1:4002
    rx_endpoint: tcp://*:4003
    rx_model: rx_noise
    tx_mean_power: 0
links:
  - from: gnb0
    to: ue0
    model: m0
  - from: ue0
    to: gnb0
    model: m0
models:
  m0:
    chain:
      - type: tdl
        taps:
          - delay_samples: 0.0
            gain_db: 0.0
            phase_rad: 0.0
  rx_noise:
    chain:
      - type: awgn
        noise_power: 1.0e-6
)";

  // 1. Valid pruning config with AWGN folding.
  {
    const std::string path = write_temp_yaml(
        "runtime:\n"
        "  backend: cpu\n"
        "  batch_samples: 64\n"
        "  queue_samples: 256\n"
        "  prune_threshold_db: -60.0\n"
        "  prune_fold_to_awgn: true\n" +
        base_devices_and_models);
    const auto cfg = ocg::load_config_file(path);
    std::remove(path.c_str());
    require(cfg.runtime.prune_threshold_db.has_value(), "prune_threshold_db parsed");
    require(std::fabs(*cfg.runtime.prune_threshold_db - (-60.0)) < 1e-9, "prune_threshold_db value");
    require(cfg.runtime.prune_fold_to_awgn, "prune_fold_to_awgn value");
    require(cfg.devices[0].tx_mean_power == 0.25 && cfg.devices[1].tx_mean_power == 0.0,
            "each transmitting port has its own mean power, including zero");
    for (const auto& invalid : std::vector<std::optional<double>>{
             std::nullopt, -0.01, std::numeric_limits<double>::infinity(),
             std::numeric_limits<double>::quiet_NaN()}) {
      auto bad = cfg;
      bad.devices.front().tx_mean_power = invalid;
      const auto errors = ocg::validate_noise_config(bad);
      require(errors.size() == 1 && errors.front().find("tx_mean_power") != std::string::npos,
              "missing or invalid transmitting power accepted");
    }
  }

  // 2. Explicit "off" leaves prune_threshold_db unset.
  {
    const std::string path = write_temp_yaml(
        "runtime:\n"
        "  backend: cpu\n"
        "  batch_samples: 64\n"
        "  queue_samples: 256\n"
        "  prune_threshold_db: off\n" +
        base_devices_and_models);
    const auto cfg = ocg::load_config_file(path);
    std::remove(path.c_str());
    require(!cfg.runtime.prune_threshold_db.has_value(), "prune_threshold_db=off leaves option unset");
  }

  // 3. Reject a nonfinite threshold.
  {
    const std::string path = write_temp_yaml(
        "runtime:\n"
        "  backend: cpu\n"
        "  batch_samples: 64\n"
        "  queue_samples: 256\n"
        "  prune_threshold_db: nan\n" +
        base_devices_and_models);
    bool threw = false;
    try {
      (void)ocg::load_config_file(path);
    } catch (const std::exception&) {
      threw = true;
    }
    std::remove(path.c_str());
    require(threw, "nonfinite prune_threshold_db must be rejected");
  }

  // 4. Reject noise folding without a pruning threshold.
  {
    const std::string path = write_temp_yaml(
        "runtime:\n"
        "  backend: cpu\n"
        "  batch_samples: 64\n"
        "  queue_samples: 256\n"
        "  prune_fold_to_awgn: true\n" +
        base_devices_and_models);
    bool threw = false;
    try {
      (void)ocg::load_config_file(path);
    } catch (const std::exception&) {
      threw = true;
    }
    std::remove(path.c_str());
    require(threw, "prune_fold_to_awgn without prune_threshold_db must be rejected");

    ocg::ChannelStateManager state;
    bool refused = false;
    try {
      state.configure_pruning(std::nullopt, true);
    } catch (const std::invalid_argument& e) {
      refused = std::string(e.what()).find("prune_threshold_db") != std::string::npos;
    }
    require(refused, "direct setup silently disabled folding without a threshold");
  }

  // 5. Reject prune_fold_to_awgn without explicit noise_power rx_model.
  {
    const std::string path = write_temp_yaml(
        "runtime:\n"
        "  backend: cpu\n"
        "  batch_samples: 64\n"
        "  queue_samples: 256\n"
        "  prune_threshold_db: -60.0\n"
        "  prune_fold_to_awgn: true\n"
        "devices:\n"
        "  - id: gnb0\n"
        "    sample_rate_hz: 23040000\n"
        "    tx_mean_power: 1.0\n"
        "    tx_endpoint: tcp://127.0.0.1:4000\n"
        "    rx_endpoint: tcp://*:4001\n"
        "  - id: ue0\n"
        "    sample_rate_hz: 23040000\n"
        "    tx_mean_power: 1.0\n"
        "    tx_endpoint: tcp://127.0.0.1:4002\n"
        "    rx_endpoint: tcp://*:4003\n"
        "links:\n"
        "  - from: gnb0\n"
        "    to: ue0\n"
        "    model: m0\n"
        "  - from: ue0\n"
        "    to: gnb0\n"
        "    model: m0\n"
        "models:\n"
        "  m0:\n"
        "    chain:\n"
        "      - type: tdl\n"
        "        taps:\n"
        "          - delay_samples: 0.0\n"
        "            gain_db: 0.0\n"
        "            phase_rad: 0.0\n");
    bool threw = false;
    try {
      (void)ocg::load_config_file(path);
    } catch (const std::exception&) {
      threw = true;
    }
    std::remove(path.c_str());
    require(threw, "prune_fold_to_awgn without explicit noise_power rx_model must be rejected");
  }
}

ocg::TopologyConfig make_multicell_1x1(ocg::Backend backend, std::size_t count,
                                       std::optional<double> threshold_db,
                                       bool fold_to_awgn = false,
                                       double rx_noise_power = -1.0)
{
  ocg::TopologyConfig cfg;
  cfg.runtime.backend = backend;
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = count;
  cfg.runtime.queue_samples = count * 4;
  cfg.runtime.prune_threshold_db = threshold_db;
  cfg.runtime.prune_fold_to_awgn = fold_to_awgn;

  const std::string rx_id = rx_noise_power >= 0.0 ? "rx_noise" : "";
  cfg.devices = {
      {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx0", .rx_endpoint = "rx0", .rx_model = rx_id},
      {.id = "gnb1", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx1", .rx_endpoint = "rx1", .rx_model = rx_id},
      {.id = "gnb2", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx2", .rx_endpoint = "rx2", .rx_model = rx_id},
      {.id = "gnb3", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx3", .rx_endpoint = "rx3", .rx_model = rx_id},
      {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000, .tx_endpoint = "tx4", .rx_endpoint = "rx4", .rx_model = rx_id},
  };
  cfg.links = {
      {.from = "gnb0", .to = "ue0", .model = "serving"},
      {.from = "gnb1", .to = "ue0", .model = "strong_if"},
      {.from = "gnb2", .to = "ue0", .model = "far_if"},
      {.from = "gnb3", .to = "ue0", .model = "far_if"},
      {.from = "ue0",  .to = "gnb0", .model = "serving"},
      {.from = "ue0",  .to = "gnb1", .model = "strong_if"},
      {.from = "ue0",  .to = "gnb2", .model = "far_if"},
      {.from = "ue0",  .to = "gnb3", .model = "far_if"},
  };
  cfg.models.emplace("serving", make_tdl_pathloss_model("serving", 6.0, 2.0));
  cfg.models.emplace("strong_if", make_tdl_pathloss_model("strong_if", 18.0, 3.0));
  cfg.models.emplace("far_if", make_tdl_pathloss_model("far_if", 85.0, 5.0));
  if (fold_to_awgn) for (auto& device : cfg.devices) device.tx_mean_power = 1.0;
  if (rx_noise_power >= 0.0) {
    cfg.models.emplace("rx_noise", make_rx_noise_model("rx_noise", rx_noise_power));
  }
  return cfg;
}

// Compare the same receiver noise samples with folded power and with that
// power included explicitly in the floor. Both active edges have nonunit gain.
void test_edge_steps_preserve_receiver_noise()
{
  if (!has_cuda_gpu()) return;
  constexpr std::size_t count = 513;
  constexpr double floor = 0.01;
  constexpr double folded = 2.0 * 0.001; // two unit-power inputs at -30 dB
  const ocg::IqBuffer unit(count, {1.0F, 0.0F});
  const ocg::IqBuffer zero(count, {0.0F, 0.0F});
  auto run = [&](bool fold, bool signal) {
    auto cfg = make_multicell_1x1(ocg::Backend::Cuda, count, -20.0, fold, fold ? floor : floor + folded);
    cfg.models.at("far_if") = make_tdl_pathloss_model("far_if", 30.0);
    auto& serving = cfg.models.at("serving");
    serving = make_tdl_pathloss_model("serving", 6.0);
    serving.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.25}}});
    serving.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", 5000.0}}});
    cfg.models.at("strong_if") = make_tdl_pathloss_model("strong_if", 18.0);
    auto proc = ocgtest::create_processor(cfg);
    const auto& active = signal ? unit : zero;
    const std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>ue0:serving", .model = &serving, .samples = active},
        {.link_key = "gnb1>ue0:strong_if", .model = &cfg.models.at("strong_if"), .samples = active},
        {.link_key = "gnb2>ue0:far_if", .model = &cfg.models.at("far_if"), .samples = unit},
        {.link_key = "gnb3>ue0:far_if", .model = &cfg.models.at("far_if"), .samples = unit},
    };
    ocg::IqBuffer output(count);
    ocgtest::run_window(*proc, "ue0", inputs, &cfg.models.at("rx_noise"), 23040000, std::span(output));
    const auto stats = window_counts(*proc, "ue0");
    require(stats.used_device_channel && stats.active_lanes == 2, "expected two active GPU edges");
    require(std::abs(stats.folded_noise_power - (fold ? folded : 0.0)) < 1e-9, "incorrect folded power");
    return output;
  };

  const auto received = run(true, true);
  const auto noise = run(false, false);
  require(avg_power(noise) > 0.0, "receiver noise is missing");
  for (std::size_t i = 0; i < count; ++i) {
    const double phase = 0.25 + 2.0 * std::numbers::pi * 5000.0 * i / 23040000.0;
    const double re = std::pow(10.0, -6.0 / 20.0) * std::cos(phase) + std::pow(10.0, -18.0 / 20.0);
    const double im = std::pow(10.0, -6.0 / 20.0) * std::sin(phase);
    require(std::hypot(received[i].i - noise[i].i - re, received[i].q - noise[i].q - im) < 1e-6,
            "edge contributions plus receiver noise must match the received samples");
  }
}

void test_static_1x1_pruning_and_negative_control()
{
  constexpr std::size_t kCount = 512;
  const auto s0 = make_signal(kCount, 0.11F, 0.0F);
  const auto s1 = make_signal(kCount, 0.23F, 0.7F);
  const auto s2 = make_signal(kCount, 0.37F, 1.3F);
  const auto s3 = make_signal(kCount, 0.53F, 2.1F);

  auto run_one = [&](ocg::Backend backend, std::optional<double> threshold_db,
                     WindowCounts& timings_out) {
    auto cfg = make_multicell_1x1(backend, kCount, threshold_db);
    auto proc = ocgtest::create_processor(cfg);
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>ue0:serving",   .model = &cfg.models.at("serving"),   .samples = s0},
        {.link_key = "gnb1>ue0:strong_if", .model = &cfg.models.at("strong_if"), .samples = s1},
        {.link_key = "gnb2>ue0:far_if",    .model = &cfg.models.at("far_if"),    .samples = s2},
        {.link_key = "gnb3>ue0:far_if",    .model = &cfg.models.at("far_if"),    .samples = s3},
    };
    std::vector<ocg::IqSample> out(kCount);
    ocgtest::run_window(*proc, "ue0", inputs, nullptr, 23040000ULL,
                                std::span<ocg::IqSample>(out.data(), out.size()));
    timings_out = window_counts(*proc, "ue0");
    return out;
  };

  WindowCounts t_cpu_off, t_cpu_on, t_cpu_over;
  const auto cpu_off = run_one(ocg::Backend::Cpu, std::nullopt, t_cpu_off);
  const auto cpu_on = run_one(ocg::Backend::Cpu, -60.0, t_cpu_on);
  const auto cpu_over = run_one(ocg::Backend::Cpu, -10.0, t_cpu_over);

  require(t_cpu_off.active_lanes == 4 && t_cpu_off.total_lanes == 4, "CPU off runs all 4 lanes");
  require(t_cpu_on.active_lanes == 2 && t_cpu_on.total_lanes == 4, "CPU on prunes 2 far lanes");
  require(max_abs_diff(cpu_off, cpu_on) < 2e-4F,
          "pruning -85 dB interferers stays within 2e-4 of full superposition");

  // Negative control: threshold -10 dB also prunes the -18 dB strong interferer (~0.126 amplitude).
  require(t_cpu_over.active_lanes == 1 && t_cpu_over.total_lanes == 4,
          "negative control prunes strong interferer too");
  require(max_abs_diff(cpu_off, cpu_over) > 5e-2F,
          "negative control must visibly alter output when strong interferer is pruned");

  // All-edges-pruned case: output is identically zero without rx_model.
  WindowCounts t_cpu_zero;
  const auto cpu_zero = run_one(ocg::Backend::Cpu, 20.0, t_cpu_zero);
  require(t_cpu_zero.active_lanes == 0 && t_cpu_zero.total_lanes == 4, "all lanes pruned at +20 dB");
  require(avg_power(cpu_zero) == 0.0, "all-pruned output without rx_model must be zero");

  if (has_cuda_gpu()) {
    WindowCounts t_gpu_off, t_gpu_on, t_gpu_over, t_gpu_zero;
    const auto gpu_off = run_one(ocg::Backend::Cuda, std::nullopt, t_gpu_off);
    const auto gpu_on = run_one(ocg::Backend::Cuda, -60.0, t_gpu_on);
    const auto gpu_over = run_one(ocg::Backend::Cuda, -10.0, t_gpu_over);
    const auto gpu_zero = run_one(ocg::Backend::Cuda, 20.0, t_gpu_zero);

    require(t_gpu_off.used_device_channel, "CUDA off uses device channel");
    require(t_gpu_on.used_device_channel, "CUDA on uses device channel");
    require(t_gpu_off.active_lanes == 4 && t_gpu_off.total_lanes == 4, "CUDA off runs all 4 lanes");
    require(t_gpu_on.active_lanes == 2 && t_gpu_on.total_lanes == 4, "CUDA on prunes 2 far lanes");
    require(t_gpu_over.active_lanes == 1 && t_gpu_over.total_lanes == 4, "CUDA negative control active_lanes");
    require(t_gpu_zero.active_lanes == 0 && t_gpu_zero.total_lanes == 4, "CUDA all-pruned active_lanes");
    require(max_abs_diff(cpu_off, gpu_off) < 1e-3F, "CPU/CUDA parity off");
    require(max_abs_diff(cpu_on, gpu_on) < 1e-3F, "CPU/CUDA parity on");
    require(max_abs_diff(cpu_over, gpu_over) < 1e-3F, "CPU/CUDA parity negative control");
    require(avg_power(gpu_zero) == 0.0, "CUDA all-pruned output without rx_model must be zero");
  }
}

void test_mimo_2x2_pruning_parity()
{
  constexpr std::size_t kCount = 256;
  const auto tx00 = make_signal(kCount, 0.13F, 0.0F);
  const auto tx01 = make_signal(kCount, 0.17F, 0.5F);
  const auto tx10 = make_signal(kCount, 0.29F, 1.1F);
  const auto tx11 = make_signal(kCount, 0.31F, 1.9F);

  auto make_mimo_cfg = [&](ocg::Backend backend, std::optional<double> threshold_db) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    cfg.runtime.prune_threshold_db = threshold_db;
    cfg.devices = {
        {.id = "g0_p0", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "g0_p1", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "g1_p0", .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"},
        {.id = "g1_p1", .sample_rate_hz = 23040000, .tx_endpoint = "t3", .rx_endpoint = "r3"},
        {.id = "u0_p0", .sample_rate_hz = 23040000, .tx_endpoint = "t4", .rx_endpoint = "r4"},
        {.id = "u0_p1", .sample_rate_hz = 23040000, .tx_endpoint = "t5", .rx_endpoint = "r5"},
    };
    cfg.radio_nodes = {
        {.id = "gnb0", .tx_ports = {"g0_p0", "g0_p1"}, .rx_ports = {"g0_p0", "g0_p1"}},
        {.id = "gnb1", .tx_ports = {"g1_p0", "g1_p1"}, .rx_ports = {"g1_p0", "g1_p1"}},
        {.id = "ue0",  .tx_ports = {"u0_p0", "u0_p1"}, .rx_ports = {"u0_p0", "u0_p1"}},
    };
    cfg.links = {
        {.from = "gnb0", .to = "ue0", .model = "serving"},
        {.from = "gnb1", .to = "ue0", .model = "far_if"},
        {.from = "ue0",  .to = "gnb0", .model = "serving"},
        {.from = "ue0",  .to = "gnb1", .model = "far_if"},
    };
    cfg.models.emplace("serving", make_tdl_pathloss_model("serving", 6.0, 1.0));
    cfg.models.emplace("far_if", make_tdl_pathloss_model("far_if", 85.0, 2.0));
    return cfg;
  };

  auto run_mimo = [&](ocg::Backend backend, std::optional<double> threshold_db,
                      WindowCounts& timings_out) {
    auto cfg = make_mimo_cfg(backend, threshold_db);
    auto proc = ocgtest::create_processor(cfg);
    const auto resolved = ocg::resolve_topology(cfg);
    std::vector<ocg::SuperpositionInput> inputs;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue0") continue;
      const auto* sig = &tx00;
      if (lane.src_device == "g0_p1") sig = &tx01;
      else if (lane.src_device == "g1_p0") sig = &tx10;
      else if (lane.src_device == "g1_p1") sig = &tx11;
      inputs.push_back({.link_key = lane.key,
                        .model = &cfg.models.at(lane.model_id),
                        .samples = *sig,
                        .rx_port = lane.rx_port,
                        .tx_port = lane.tx_port});
    }
    std::vector<ocg::IqSample> row0(kCount), row1(kCount);
    std::span<ocg::IqSample> rows[2] = {row0, row1};
    ocgtest::run_window(*proc, "ue0", inputs, nullptr, 23040000ULL,
                                std::span<std::span<ocg::IqSample>>(rows));
    timings_out = window_counts(*proc, "ue0");
    return std::make_pair(row0, row1);
  };

  WindowCounts t_cpu_off, t_cpu_on;
  const auto [cpu_off_r0, cpu_off_r1] = run_mimo(ocg::Backend::Cpu, std::nullopt, t_cpu_off);
  const auto [cpu_on_r0, cpu_on_r1] = run_mimo(ocg::Backend::Cpu, -60.0, t_cpu_on);
  require(t_cpu_on.active_lanes == 4 && t_cpu_on.total_lanes == 8,
          "MIMO 2x2 CPU prunes all 4 lanes of far_if");
  require(max_abs_diff(cpu_off_r0, cpu_on_r0) < 2e-4F, "MIMO 2x2 row0 accuracy");
  require(max_abs_diff(cpu_off_r1, cpu_on_r1) < 2e-4F, "MIMO 2x2 row1 accuracy");

  if (has_cuda_gpu()) {
    WindowCounts t_gpu_on;
    const auto [gpu_on_r0, gpu_on_r1] = run_mimo(ocg::Backend::Cuda, -60.0, t_gpu_on);
    require(t_gpu_on.active_lanes == 4 && t_gpu_on.total_lanes == 8,
            "MIMO 2x2 CUDA prunes all 4 lanes of far_if");
    require(max_abs_diff(cpu_on_r0, gpu_on_r0) < 1e-3F, "MIMO 2x2 row0 CPU/CUDA parity");
    require(max_abs_diff(cpu_on_r1, gpu_on_r1) < 1e-3F, "MIMO 2x2 row1 CPU/CUDA parity");
  }
}

void test_dynamic_pruning_and_reactivation()
{
  constexpr std::size_t kCount = 256;
  const auto s0 = make_signal(kCount, 0.10F, 0.0F);
  const auto s1 = make_signal(kCount, 0.27F, 0.4F);

  auto make_dyn_cfg = [&](ocg::Backend backend) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    cfg.runtime.prune_threshold_db = -60.0;
    cfg.devices = {
        {.id = "gnb0", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "gnb1", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "ue0",  .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"},
    };
    cfg.links = {
        {.from = "gnb0", .to = "ue0", .model = "serving"},
        {.from = "gnb1", .to = "ue0", .model = "dyn_if"},
        {.from = "ue0",  .to = "gnb0", .model = "serving"},
        {.from = "ue0",  .to = "gnb1", .model = "dyn_if"},
    };
    cfg.models.emplace("serving", make_tdl_pathloss_model("serving", 6.0, 2.0));
    cfg.models.emplace("dyn_if", make_tdl_pathloss_model("dyn_if", 70.0, 4.0));
    return cfg;
  };

  auto run_sequence = [&](ocg::Backend backend) {
    auto cfg = make_dyn_cfg(backend);
    auto proc = ocgtest::create_processor(cfg);
    auto ctl_map = proc->channel_state().control_links();
    ocg::BrokerLinkControl* ctl = ctl_map.at("gnb1>ue0:dyn_if");
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>ue0:serving", .model = &cfg.models.at("serving"), .samples = s0},
        {.link_key = "gnb1>ue0:dyn_if",  .model = &cfg.models.at("dyn_if"),  .samples = s1},
    };
    auto set_pl = [&](float pl_db) {
      ocg::update_link(*ctl, 0,
                       [&](ocg::LinkUpdate& update) { update.values.path_loss_db = pl_db; });
    };
    auto step = [&]() {
      std::vector<ocg::IqSample> out(kCount);
      ocgtest::run_window(*proc, "ue0", inputs, nullptr, 23040000ULL,
                                  std::span<ocg::IqSample>(out.data(), out.size()));
      return std::make_pair(out, window_counts(*proc, "ue0"));
    };

    std::vector<std::vector<ocg::IqSample>> outputs;
    // Lanes whose tap state on the device was rebuilt, per slot.
    std::vector<std::size_t> refreshes;
    // Slot 0: -70 dB -> pruned (1 active).
    auto [o0, t0] = step();
    require(t0.active_lanes == 1, "slot 0: -70 dB pruned");
    outputs.push_back(std::move(o0));
    refreshes.push_back(t0.device_state_refreshes);

    // Slot 1: equality reactivates the edge.
    set_pl(60.0F);
    auto [o1, t1] = step();
    require(t1.active_lanes == 2, "slot 1: -60 dB reactivates at the threshold");
    outputs.push_back(std::move(o1));
    refreshes.push_back(t1.device_state_refreshes);

    // Slot 2: above the threshold, still active.
    set_pl(12.0F);
    auto [o2, t2] = step();
    require(t2.active_lanes == 2, "slot 2: -12 dB stays active");
    outputs.push_back(std::move(o2));
    refreshes.push_back(t2.device_state_refreshes);

    // Slot 3: equality also keeps an active edge in the sum.
    set_pl(60.0F);
    auto [o3, t3] = step();
    require(t3.active_lanes == 2, "slot 3: -60 dB stays active at the threshold");
    outputs.push_back(std::move(o3));
    refreshes.push_back(t3.device_state_refreshes);

    // Slot 4: -65 dB -> below -60 dB, pruned again.
    set_pl(65.0F);
    auto [o4, t4] = step();
    require(t4.active_lanes == 1, "slot 4: -65 dB pruned again");
    outputs.push_back(std::move(o4));
    refreshes.push_back(t4.device_state_refreshes);

    // Slot 5: a +15 dB tap raises the gain to -50 dB.
    {
      ocg::ProfileShadow profile;
      profile.n_taps = 1;
      profile.taps[0] = {.delay_samples = 2.0, .gain_db = 15.0, .phase_rad = 0.2};
      ocg::update_link(*ctl, 0, [&](ocg::LinkUpdate& update) { update.set_profile(profile); });
    }
    auto [o5, t5] = step();
    require(t5.active_lanes == 2, "slot 5: profile_swap raises total gain to -50 dB and re-activates");
    outputs.push_back(std::move(o5));
    refreshes.push_back(t5.device_state_refreshes);

    if (backend == ocg::Backend::Cuda) {
      // The device holds a lane's taps. They are rebuilt when the link
      // returns from pruning (slots 1 and 5), and not for a change of path
      // loss, nor for any update of a link that stays pruned.
      std::cout << "device tap-state refreshes per slot:";
      for (const std::size_t n : refreshes) {
        std::cout << ' ' << n;
      }
      std::cout << "\n";
      require(refreshes == std::vector<std::size_t>({0, 1, 0, 0, 0, 1}),
              "device tap state is rebuilt only for a tap change on an active link or a return");
    }
    return outputs;
  };

  const auto cpu_seq = run_sequence(ocg::Backend::Cpu);
  if (has_cuda_gpu()) {
    const auto gpu_seq = run_sequence(ocg::Backend::Cuda);
    require(cpu_seq.size() == gpu_seq.size(), "same sequence length");
    for (std::size_t i = 0; i != cpu_seq.size(); ++i) {
      require(max_abs_diff(cpu_seq[i], gpu_seq[i]) < 1e-3F,
              "dynamic pruning and reactivation CPU/CUDA parity");
    }
  }
}

void test_residual_awgn_folding()
{
  constexpr std::size_t kCount = 8192;
  constexpr int kWeakCells = 16;
  constexpr double kBaseNoise = 1.0e-4;
  constexpr double kWeakPathLossDb = 30.0; // each cell contributes 1.0 * 1e-3 = 1e-3 -> 16 cells = 0.016

  auto run_fold = [&](ocg::Backend backend, bool fold, bool silent_interferers,
                      WindowCounts& timings_out) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    cfg.runtime.prune_threshold_db = -20.0; // prunes all -30 dB cells
    cfg.runtime.prune_fold_to_awgn = fold;

    cfg.devices.push_back({.id = "ue0", .sample_rate_hz = 23040000,
                           .tx_endpoint = "t0", .rx_endpoint = "r0", .rx_model = "rx_noise"});
    for (int c = 0; c < kWeakCells; ++c) {
      const std::string gid = "gnb" + std::to_string(c);
      cfg.devices.push_back({.id = gid, .sample_rate_hz = 23040000,
                             .tx_endpoint = "tg" + std::to_string(c),
                             .rx_endpoint = "rg" + std::to_string(c),
                             .rx_model = "rx_noise"});
      cfg.links.push_back({.from = gid, .to = "ue0", .model = "weak_if"});
      cfg.links.push_back({.from = "ue0", .to = gid, .model = "weak_if"});
    }
    for (auto& device : cfg.devices) device.tx_mean_power = 1.0;
    cfg.models.emplace("weak_if", make_tdl_pathloss_model("weak_if", kWeakPathLossDb, 0.0));
    cfg.models.emplace("rx_noise", make_rx_noise_model("rx_noise", kBaseNoise));

    auto proc = ocgtest::create_processor(cfg);
    std::vector<std::vector<ocg::IqSample>> sigs(kWeakCells);
    std::vector<ocg::SuperpositionInput> inputs;
    for (int c = 0; c < kWeakCells; ++c) {
      sigs[c] = silent_interferers
                    ? std::vector<ocg::IqSample>(kCount, {0.0F, 0.0F})
                    : make_signal(kCount, 0.07F * static_cast<float>(c + 1), 0.1F * static_cast<float>(c));
      inputs.push_back({.link_key = "gnb" + std::to_string(c) + ">ue0:weak_if",
                        .model = &cfg.models.at("weak_if"),
                        .samples = sigs[c]});
    }
    std::vector<ocg::IqSample> out(kCount);
    ocgtest::run_window(*proc, "ue0", inputs, &cfg.models.at("rx_noise"), 23040000ULL,
                                std::span<ocg::IqSample>(out.data(), out.size()));
    timings_out = window_counts(*proc, "ue0");
    return avg_power(out);
  };

  // Each TX port has a configured mean power of one, including in a silent window.
  // 16 cells * 1e-3 = 0.016 folded noise power.
  const double expected_folded = static_cast<double>(kWeakCells) * std::pow(10.0, -kWeakPathLossDb / 10.0);

  WindowCounts t_cpu_nofold, t_cpu_fold, t_cpu_silent;
  const double p_cpu_nofold = run_fold(ocg::Backend::Cpu, false, false, t_cpu_nofold);
  const double p_cpu_fold = run_fold(ocg::Backend::Cpu, true, false, t_cpu_fold);
  const double p_cpu_silent = run_fold(ocg::Backend::Cpu, true, true, t_cpu_silent);

  require(t_cpu_nofold.active_lanes == 0 && t_cpu_nofold.folded_noise_power == 0.0,
          "CPU nofold reports 0 folded noise");
  require(std::fabs(p_cpu_nofold - kBaseNoise) / kBaseNoise < 0.10,
          "CPU nofold output power matches thermal floor only");
  require(std::fabs(t_cpu_fold.folded_noise_power - expected_folded) / expected_folded < 1e-5,
          "CPU fold reports exact analytic residual interference power");
  require(std::fabs(p_cpu_fold - (kBaseNoise + expected_folded)) / (kBaseNoise + expected_folded) < 0.10,
          "CPU fold output variance matches thermal + aggregate pruned interference");
  require(t_cpu_silent.folded_noise_power == t_cpu_fold.folded_noise_power && p_cpu_silent == p_cpu_fold,
          "CPU folding depends on the samples of a pruned transmitter");

  if (has_cuda_gpu()) {
    WindowCounts t_gpu_nofold, t_gpu_fold, t_gpu_silent;
    const double p_gpu_nofold = run_fold(ocg::Backend::Cuda, false, false, t_gpu_nofold);
    const double p_gpu_fold = run_fold(ocg::Backend::Cuda, true, false, t_gpu_fold);
    const double p_gpu_silent = run_fold(ocg::Backend::Cuda, true, true, t_gpu_silent);

    require(t_gpu_fold.active_lanes == 0 && t_gpu_fold.total_lanes == kWeakCells,
            "CUDA fold active/total lane accounting");
    require(std::fabs(t_gpu_fold.folded_noise_power - t_cpu_fold.folded_noise_power) < 1e-9,
            "CPU/CUDA folded_noise_power bit-equivalent");
    require(std::fabs(p_gpu_nofold - kBaseNoise) / kBaseNoise < 0.10,
            "CUDA nofold output power matches thermal floor only");
    require(std::fabs(p_gpu_fold - (kBaseNoise + expected_folded)) / (kBaseNoise + expected_folded) < 0.10,
            "CUDA fold output variance matches thermal + aggregate pruned interference");
    require(t_gpu_silent.folded_noise_power == t_gpu_fold.folded_noise_power && p_gpu_silent == p_gpu_fold,
            "CUDA folding depends on the samples of a pruned transmitter");
  }
}

// A pruned edge with no delay needs no samples. A delayed edge
// still needs its TX samples for later reactivation.
void test_window_reads_needed_lanes_only()
{
  constexpr std::size_t kCount = 512;
  const std::vector<std::vector<ocg::IqSample>> signals = {
      make_signal(kCount, 0.11F, 0.0F), make_signal(kCount, 0.23F, 0.7F),
      make_signal(kCount, 0.37F, 1.3F), make_signal(kCount, 0.53F, 2.1F)};
  enum class Samples { All, NeededOnly, NoneForLane0 };

  auto run = [&](ocg::Backend backend, bool fold, Samples samples, std::size_t& needed_out) {
    auto cfg = make_multicell_1x1(backend, kCount, -60.0, fold, fold ? 1.0e-6 : -1.0);
    auto memoryless = cfg.models.at("far_if");
    memoryless.id = "memoryless";
    memoryless.chain.erase(memoryless.chain.begin());
    cfg.models.emplace(memoryless.id, memoryless);
    cfg.links[3].model = "memoryless";
    auto proc = ocgtest::create_processor(cfg);
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>ue0:serving",   .model = &cfg.models.at("serving"),   .samples = signals[0]},
        {.link_key = "gnb1>ue0:strong_if", .model = &cfg.models.at("strong_if"), .samples = signals[1]},
        {.link_key = "gnb2>ue0:far_if",    .model = &cfg.models.at("far_if"),    .samples = signals[2]},
        {.link_key = "gnb3>ue0:memoryless", .model = &cfg.models.at("memoryless"), .samples = signals[3]},
    };
    const ocg::ModelConfig* rx_model = fold ? &cfg.models.at("rx_noise") : nullptr;
    std::vector<ocg::IqSample> out(kCount);
    std::span<ocg::IqSample> row(out.data(), out.size());

    ocg::ChannelStateManager& state = proc->channel_state();
    ocg::ChannelWindow& window = state.begin_window("ue0", inputs, 1, kCount);
    needed_out = 0;
    for (std::size_t k = 0; k != inputs.size(); ++k) {
      require(window.lanes[k].needed == (k != 3),
              "explicit windows retain delayed inputs even with folding off");
      if (window.lanes[k].needed) {
        ++needed_out;
      } else if (samples == Samples::NeededOnly) {
        inputs[k].samples = {};
      }
    }
    if (samples == Samples::NoneForLane0) {
      inputs[0].samples = {};
    }
    const ocgtest::WindowGpuRings gpu_rings(*proc, "ue0", inputs);
    proc->process_window("ue0", window, inputs, rx_model, 23040000ULL,
                         std::span<std::span<ocg::IqSample>>(&row, 1));
    state.complete_window(window);
    return out;
  };

  auto check_backend = [&](ocg::Backend backend, const char* name) {
    std::size_t needed = 0;
    const auto full = run(backend, false, Samples::All, needed);
    require(needed == 3, "two active edges and one delayed edge need samples");
    const auto sparse = run(backend, false, Samples::NeededOnly, needed);
    require(max_abs_diff(full, sparse) == 0.0F,
            "a pruned lane without samples must give the same output as one with samples");
    const auto folded = run(backend, true, Samples::All, needed);
    const auto sparse_folded = run(backend, true, Samples::NeededOnly, needed);
    require(needed == 3 && max_abs_diff(folded, sparse_folded) == 0.0F,
            "folding requested samples from a memoryless pruned edge");
    bool threw = false;
    try {
      run(backend, false, Samples::NoneForLane0, needed);
    } catch (const std::exception&) {
      threw = true;
    }
    require(threw, "a needed lane without samples must be rejected");
    std::cout << name << ": window reads needed lanes only\n";
  };
  check_backend(ocg::Backend::Cpu, "CPU");
  if (has_cuda_gpu()) {
    check_backend(ocg::Backend::Cuda, "CUDA");
  }
}

// On a fixed-matrix link each lane's first tap carries that lane's matrix
// coefficient. An update of a link value must leave it alone: the output and
// the link's power gain are those of a link configured with the new value.
void test_update_keeps_fixed_matrix_tap_weights()
{
  constexpr std::size_t kCount = 256;
  const auto tx0 = make_signal(kCount, 0.13F, 0.0F);
  const auto tx1 = make_signal(kCount, 0.29F, 1.1F);

  auto make_cfg = [&](ocg::Backend backend, double path_loss_db) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    cfg.runtime.prune_threshold_db = -60.0; // all four edges stay active
    cfg.devices = {
        {.id = "g_p0", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "g_p1", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "u_p0", .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"},
        {.id = "u_p1", .sample_rate_hz = 23040000, .tx_endpoint = "t3", .rx_endpoint = "r3"},
    };
    cfg.radio_nodes = {
        {.id = "gnb", .tx_ports = {"g_p0", "g_p1"}, .rx_ports = {"g_p0", "g_p1"}},
        {.id = "ue",  .tx_ports = {"u_p0", "u_p1"}, .rx_ports = {"u_p0", "u_p1"}},
    };
    cfg.links = {
        {.from = "gnb", .to = "ue", .model = "h"},
        {.from = "ue", .to = "gnb", .model = "back"},
    };
    // Four different weights, in magnitude and in phase.
    ocg::ModelConfig h = make_tdl_pathloss_model("h", path_loss_db);
    h.fixed_mimo_declared = true;
    h.fixed_mimo = {{.tap = 0, .rx = 0, .tx = 0, .real = 1.0, .imag = 0.0},
                    {.tap = 0, .rx = 0, .tx = 1, .real = 0.5, .imag = 0.0},
                    {.tap = 0, .rx = 1, .tx = 0, .real = 0.0, .imag = 0.25},
                    {.tap = 0, .rx = 1, .tx = 1, .real = -0.125, .imag = 0.0}};
    cfg.models.emplace("h", h);
    cfg.models.emplace("back", make_tdl_pathloss_model("back", 0.0));
    require(ocg::validate_config(cfg).empty(), "fixed-matrix topology validates");
    ocg::expand_fixed_mimo_models(cfg);
    return cfg;
  };

  struct Result {
    std::vector<ocg::IqSample> row0, row1;
    double gain_db = 0.0;
  };
  // One window at the UE. With `update_db`, the path loss is first changed to
  // that value by a channel update.
  auto run = [&](ocg::Backend backend, double configured_db, std::optional<float> update_db) {
    const auto cfg = make_cfg(backend, configured_db);
    auto proc = ocgtest::create_processor(cfg);
    const auto resolved = ocg::resolve_topology(cfg);
    std::vector<ocg::SuperpositionInput> inputs;
    std::string link_key;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") continue;
      link_key = lane.physical_link_key;
      inputs.push_back({.link_key = lane.key,
                        .model = &cfg.models.at(lane.model_id),
                        .samples = lane.tx_port == 0 ? tx0 : tx1,
                        .rx_port = lane.rx_port,
                        .tx_port = lane.tx_port});
    }
    require(inputs.size() == 4, "the fixed-matrix link has four lanes");
    if (update_db.has_value()) {
      ocg::update_link(*proc->channel_state().control_links().at(link_key), 0,
                       [&](ocg::LinkUpdate& update) { update.values.path_loss_db = *update_db; });
    }
    Result result;
    result.row0.resize(kCount);
    result.row1.resize(kCount);
    std::span<ocg::IqSample> rows[2] = {result.row0, result.row1};
    ocgtest::run_window(*proc, "ue", inputs, nullptr, 23040000ULL,
                                std::span<std::span<ocg::IqSample>>(rows));
    result.gain_db = proc->channel_state().link(link_key).gain_db;
    return result;
  };

  auto check_backend = [&](ocg::Backend backend, const char* name) {
    const Result configured = run(backend, 6.0, std::nullopt);
    const Result updated = run(backend, 0.0, 6.0F);
    const double row0_gain_db = 10.0 * std::log10(1.0 + 0.25) - 6.0;
    std::cout << "fixed-matrix update on " << name << ": gain configured=" << configured.gain_db
              << " dB, updated=" << updated.gain_db << " dB, expected=" << row0_gain_db
              << " dB, max output difference row0="
              << max_abs_diff(configured.row0, updated.row0)
              << " row1=" << max_abs_diff(configured.row1, updated.row1) << "\n";
    require(avg_power(configured.row0) > 4.0 * avg_power(configured.row1),
            "the two RX ports of the fixed matrix differ in power");
    require(std::fabs(configured.gain_db - row0_gain_db) < 1e-4,
            "the configured link gain is that of the stronger RX port");
    // Bit for bit: an update of path loss touches no tap on either backend.
    require(max_abs_diff(configured.row0, updated.row0) == 0.0F &&
                max_abs_diff(configured.row1, updated.row1) == 0.0F,
            "an update must leave the tap weights of a fixed-matrix link alone");
    require(std::fabs(updated.gain_db - row0_gain_db) < 1e-4,
            "an update must leave the lane weights in the link's power gain");
  };
  check_backend(ocg::Backend::Cpu, "CPU");
  if (has_cuda_gpu()) {
    check_backend(ocg::Backend::Cuda, "CUDA");
  }
}

// A frequency offset is an oscillator that runs whether or not the link is
// calculated. A link that returns from pruning must come back at the phase it
// would have had without pruning: the output of its first window back is that
// of the same run with pruning off.
void test_cfo_keeps_running_while_pruned()
{
  constexpr std::size_t kCount = 256;
  const auto s0 = make_signal(kCount, 0.10F, 0.0F);
  const auto s1 = make_signal(kCount, 0.27F, 0.4F);

  enum class Layout { LeadingDelay, GainBeforeDelay, HostStaging };
  auto make_cfg = [&](ocg::Backend backend, bool prune, Layout layout) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    if (prune) {
      cfg.runtime.prune_threshold_db = -60.0;
    }
    cfg.devices = {
        {.id = "gnb0", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "gnb1", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "ue0",  .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"},
    };
    cfg.links = {
        {.from = "gnb0", .to = "ue0", .model = "serving"},
        {.from = "gnb1", .to = "ue0", .model = "drifting"},
        {.from = "ue0",  .to = "gnb0", .model = "serving"},
        {.from = "ue0",  .to = "gnb1", .model = "drifting"},
    };
    cfg.models.emplace("serving", make_tdl_pathloss_model("serving", 6.0, 2.0));
    // 5 kHz: the phase advances by about one radian over three windows.
    ocg::ModelConfig drifting = make_tdl_pathloss_model("drifting", 12.0, 4.0);
    if (layout == Layout::GainBeforeDelay) {
      drifting.chain.insert(drifting.chain.begin(),
                            {.type = ocg::ModelStepType::Gain, .params = {{"gain_db", 6.0}}});
    } else if (layout == Layout::HostStaging) {
      auto& serving = cfg.models.at("serving").chain;
      serving.erase(serving.begin());
    }
    ocg::ModelStep cfo;
    cfo.type = ocg::ModelStepType::Cfo;
    cfo.params["cfo_hz"] = 5000.0;
    drifting.chain.push_back(cfo);
    cfg.models.emplace("drifting", drifting);
    return cfg;
  };

  // Window 0 at 12 dB, windows 1 to 3 at 70 dB, window 4 at 12 dB again.
  // Returns the output of window 4 and the active lanes of windows 3 and 4.
  struct Run {
    std::vector<ocg::IqSample> back;
    std::size_t active_while_away = 0;
    std::size_t active_back = 0;
  };
  auto run = [&](ocg::Backend backend, bool prune, Layout layout) {
    auto cfg = make_cfg(backend, prune, layout);
    auto proc = ocgtest::create_processor(cfg);
    ocg::BrokerLinkControl* ctl = proc->channel_state().control_links().at("gnb1>ue0:drifting");
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>ue0:serving",  .model = &cfg.models.at("serving"),  .samples = s0},
        {.link_key = "gnb1>ue0:drifting", .model = &cfg.models.at("drifting"), .samples = s1},
    };
    Run result;
    for (int window = 0; window != 5; ++window) {
      if (window == 1 || window == 4) {
        const float loss_db = window == 1 ? 70.0F : 12.0F;
        ocg::update_link(*ctl, 0,
                         [&](ocg::LinkUpdate& update) { update.values.path_loss_db = loss_db; });
      }
      std::vector<ocg::IqSample> out(kCount);
      ocgtest::run_window(*proc, "ue0", inputs, nullptr, 23040000ULL,
                                  std::span<ocg::IqSample>(out.data(), out.size()));
      if (window == 3) {
        result.active_while_away = window_counts(*proc, "ue0").active_lanes;
      }
      if (window == 4) {
        result.active_back = window_counts(*proc, "ue0").active_lanes;
        result.back = std::move(out);
      }
    }
    return result;
  };

  auto check_backend = [&](ocg::Backend backend, const char* name, Layout layout) {
    const Run reference = run(backend, /*prune=*/false, layout);
    const Run pruned = run(backend, /*prune=*/true, layout);
    require(pruned.active_while_away == 1 && pruned.active_back == 2,
            "the drifting link is pruned in window 3 and back in window 4");
    // Include the first delayed samples in the phase comparison.
    float diff = 0.0F;
    for (std::size_t i = 0; i != kCount; ++i) {
      diff = std::max(diff, std::fabs(reference.back[i].i - pruned.back[i].i));
      diff = std::max(diff, std::fabs(reference.back[i].q - pruned.back[i].q));
    }
    std::cout << name << ": first window back from pruning with a 5 kHz offset, "
              << "max difference to the run without pruning = " << diff << "\n";
    require(diff < 1e-4F, "a link must return from pruning at the phase of its frequency offset");
  };
  check_backend(ocg::Backend::Cpu, "CPU", Layout::LeadingDelay);
  check_backend(ocg::Backend::Cpu, "CPU gain before delay", Layout::GainBeforeDelay);
  if (has_cuda_gpu()) {
    check_backend(ocg::Backend::Cuda, "CUDA", Layout::LeadingDelay);
    check_backend(ocg::Backend::Cuda, "CUDA host staging", Layout::HostStaging);
  }
}

// Each node has its own pruning result. Two nodes of one processor must not
// overwrite each other's.
void test_pruning_counts_are_per_node()
{
  constexpr std::size_t kCount = 256;
  const auto s0 = make_signal(kCount, 0.10F, 0.0F);
  const auto s1 = make_signal(kCount, 0.27F, 0.4F);

  ocg::TopologyConfig cfg;
  cfg.runtime.backend = ocg::Backend::Cpu;
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = kCount;
  cfg.runtime.queue_samples = kCount * 4;
  cfg.runtime.prune_threshold_db = -60.0;
  cfg.devices = {
      {.id = "gnb0", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
      {.id = "gnb1", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
      {.id = "ue0",  .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"},
      {.id = "ue1",  .sample_rate_hz = 23040000, .tx_endpoint = "t3", .rx_endpoint = "r3"},
  };
  // ue0 hears gnb1 85 dB down, which is pruned. ue1 hears both at 6 dB.
  cfg.links = {
      {.from = "gnb0", .to = "ue0", .model = "near"},
      {.from = "gnb1", .to = "ue0", .model = "far"},
      {.from = "gnb0", .to = "ue1", .model = "near"},
      {.from = "gnb1", .to = "ue1", .model = "near"},
  };
  cfg.models.emplace("near", make_tdl_pathloss_model("near", 6.0));
  cfg.models.emplace("far", make_tdl_pathloss_model("far", 85.0));
  auto proc = ocgtest::create_processor(cfg);

  const auto run_node = [&](const std::string& node, const char* second_model) {
    std::vector<ocg::SuperpositionInput> inputs = {
        {.link_key = "gnb0>" + node + ":near", .model = &cfg.models.at("near"), .samples = s0},
        {.link_key = "gnb1>" + node + ":" + second_model,
         .model = &cfg.models.at(second_model), .samples = s1},
    };
    std::vector<ocg::IqSample> out(kCount);
    ocgtest::run_window(*proc, node, inputs, nullptr, 23040000ULL,
                                std::span<ocg::IqSample>(out.data(), out.size()));
  };
  run_node("ue0", "far");
  run_node("ue1", "near");
  const WindowCounts ue0 = window_counts(*proc, "ue0");
  const WindowCounts ue1 = window_counts(*proc, "ue1");
  require(ue0.active_lanes == 1 && ue0.total_lanes == 2,
          "ue0 keeps its own result after ue1's window: 1 of 2 lanes active");
  require(ue1.active_lanes == 2 && ue1.total_lanes == 2, "ue1 has 2 of 2 lanes active");

  // The link's telemetry says whether it is calculated, and its gain.
  const auto controls = proc->channel_state().control_links();
  const auto far = ocg::read_telemetry_snapshot(*controls.at("gnb1>ue0:far"));
  const auto near = ocg::read_telemetry_snapshot(*controls.at("gnb1>ue1:near"));
  require(!far.active && std::fabs(far.gain_db + 85.0) < 1e-3,
          "the pruned link's telemetry says inactive at -85 dB");
  require(near.active && std::fabs(near.gain_db + 6.0) < 1e-3,
          "the active link's telemetry says active at -6 dB");
}

// Manager-promoted spatial correlation decouples sibling edges of a MIMO link:
// pruning lanes of a correlated 2x2 link must keep the active lanes' correlated
// fading identical to CPU, skip tap refreshes on pruned lanes, and deliver any
// correlation_swap that arrived while pruned as soon as those lanes reactivate.
void test_correlated_mimo_partial_pruning_and_swap(double doppler)
{
  constexpr std::size_t kCount = 128;
  constexpr std::uint64_t kRate = 23040000ULL;
  const auto tx0 = make_signal(kCount, 0.13F, 0.0F);
  const auto tx1 = make_signal(kCount, 0.29F, 1.1F);

  auto make_cfg = [&](ocg::Backend backend) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = backend;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    cfg.runtime.prune_threshold_db = -30.0;
    cfg.devices = {
        {.id = "g_p0", .sample_rate_hz = kRate, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "g_p1", .sample_rate_hz = kRate, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "u_p0", .sample_rate_hz = kRate, .tx_endpoint = "t2", .rx_endpoint = "r2"},
        {.id = "u_p1", .sample_rate_hz = kRate, .tx_endpoint = "t3", .rx_endpoint = "r3"},
    };
    cfg.radio_nodes = {
        {.id = "gnb", .tx_ports = {"g_p0", "g_p1"}, .rx_ports = {"g_p0", "g_p1"}},
        {.id = "ue",  .tx_ports = {"u_p0", "u_p1"}, .rx_ports = {"u_p0", "u_p1"}},
    };
    cfg.links = {
        {.from = "gnb", .to = "ue", .model = "corr_mimo"},
        {.from = "ue", .to = "gnb", .model = "corr_mimo"},
    };
    ocg::ModelConfig m;
    m.id = "corr_mimo";
    ocg::ModelStep tdl;
    tdl.type = ocg::ModelStepType::Tdl;
    tdl.taps_declared = true;
    tdl.taps = {
        {.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
        {.delay_samples = 2.0, .gain_db = -4.0, .phase_rad = 0.15},
    };
    tdl.fading_enabled = true;
    tdl.fading_f_d_max_hz = doppler;
    tdl.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(std::move(tdl));
    m.spatial_correlation.declared = true;
    m.spatial_correlation.kind = ocg::SpatialCorrelationKind::Kronecker;
    m.spatial_correlation.rx = {{.i = 0, .j = 1, .re = 0.6, .im = 0.25}};
    m.spatial_correlation.tx = {{.i = 0, .j = 1, .re = 0.5, .im = -0.15}};
    cfg.models.emplace(m.id, std::move(m));
    require(ocg::validate_config(cfg).empty(), "correlated MIMO pruning topology validates");
    return cfg;
  };

  struct SlotOut {
    std::vector<ocg::IqSample> row0, row1;
    WindowCounts counts;
  };
  auto run_backend = [&](ocg::Backend backend, ocg::CudaLauncher launcher = ocg::CudaLauncher::Cpu,
                         bool bind_rings = false) {
    auto cfg = make_cfg(backend);
    cfg.runtime.cuda_launcher = launcher;
    if (bind_rings) cfg.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
    auto proc = ocgtest::create_processor(cfg);
    const auto resolved = ocg::resolve_topology(cfg);
    std::vector<ocg::SuperpositionInput> inputs;
    std::string link_key;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") continue;
      link_key = lane.physical_link_key;
      inputs.push_back({.link_key = lane.key,
                        .model = &cfg.models.at(lane.model_id),
                        .samples = lane.tx_port == 0 ? tx0 : tx1,
                        .rx_port = lane.rx_port,
                        .tx_port = lane.tx_port});
    }
    // Direct inputs can change the set of source pointers. The broker binds
    // both TX rings once. Repeat each signal so both paths see identical IQ.
    auto storage_inputs = inputs;
    std::vector<ocg::IqSample> storage[2];
    std::vector<ocg::TxRingBinding> bindings;
    if (bind_rings) {
      const auto capacity = (proc->tx_history_samples() / kCount + 2) * kCount;
      for (auto& input : storage_inputs) {
        auto& samples = storage[input.tx_port];
        if (samples.empty()) {
          samples.resize(capacity + kCount);
          for (std::size_t i = 0; i < samples.size(); ++i) samples[i] = input.samples[i % kCount];
        }
        input.samples = samples;
        bindings.push_back({input.samples, capacity});
      }
    }
    const ocgtest::WindowGpuRings rings(*proc, "ue", storage_inputs);
    if (bind_rings) proc->bind_tx_rings("ue", bindings);
    auto send = [&](const std::string& req) {
      const auto reply = proc->channel_state().handle_update(req);
      require(reply.find("\"ok\":true") != std::string::npos, "update accepted in correlated pruning test");
    };
    auto step = [&]() {
      SlotOut out;
      out.row0.resize(kCount);
      out.row1.resize(kCount);
      std::span<ocg::IqSample> rows[2] = {out.row0, out.row1};
      proc->process_superposition("ue", inputs, nullptr, kRate, rows);
      out.counts = window_counts(*proc, "ue");
      return out;
    };

    std::vector<SlotOut> seq;
    // Slot 0: all 4 lanes active with initial Kronecker correlation.
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 4, "slot 0: all 4 correlated lanes active");

    // Slot 1: prune lanes (rx=0,tx=0)=0 and (rx=1,tx=0)=2 via matrix_profile_swap
    // (-60 dB), keeping lanes 1 and 3 active (0 dB). Lane 3 depends on sources 0..3.
    const auto only_tx1 = R"({"type":"matrix_profile_swap","link_id":")" + link_key +
         R"(","nt":2,"nr":2,"lanes":[)"
         R"({"rx_port":0,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":-60,"phase_rad":0},{"delay_samples":2,"gain_db":-64,"phase_rad":0.15}]},)"
         R"({"rx_port":0,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":-60,"phase_rad":0},{"delay_samples":2,"gain_db":-64,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]}]})";
    send(only_tx1);
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 2, "slot 1: 2 of 4 correlated lanes pruned");
    if (backend == ocg::Backend::Cuda) {
      require(seq.back().counts.device_state_refreshes == 2,
              "CUDA must refresh only the 2 active lanes, not pruned siblings");
    }

    // Slot 2: runtime correlation_swap while lanes 0 and 2 are pruned.
    const auto before_swap = proc->launcher_stats("ue");
    send(R"({"type":"correlation_swap","link_id":")" + link_key +
         R"(","kind":"kronecker","rx":[{"i":0,"j":1,"re":0.85,"im":-0.1}],"tx":[{"i":0,"j":1,"re":0.3,"im":0.2}]})");
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 2, "slot 2: still 2 active lanes after correlation_swap");
    if (backend == ocg::Backend::Cuda) {
      require(seq.back().counts.device_state_refreshes == 0,
              "correlation_swap while partially pruned must not rebuild tap state");
    }

    if (launcher == ocg::CudaLauncher::Gpu) {
      require(proc->launcher_stats("ue").kernel_edits == before_swap.kernel_edits,
              "changing correlation weights rewrote the launch parameters");
    }

    // Slot 3: reactivate lanes 0 and 2 -- they must pick up the correlation_swap
    // that landed while they were pruned.
    send(R"({"type":"matrix_profile_swap","link_id":")" + link_key +
         R"(","nt":2,"nr":2,"lanes":[)"
         R"({"rx_port":0,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":0,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]}]})");
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 4, "slot 3: all 4 lanes reactivated");
    // Slot 4: steady state with all 4 lanes under the swapped correlation.
    seq.push_back(step());
    // Keep the length and active count fixed while moving an edge from
    // TX 1 -> RX 1 to TX 0 -> RX 0. Both the source and the port sum change.
    send(only_tx1);
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 2 && avg_power(seq.back().row0) > 0.0 &&
            avg_power(seq.back().row1) > 0.0, "TX 1 must reach both receiving ports");
    const auto before_move = proc->launcher_stats("ue");
    send(R"({"type":"matrix_profile_swap","link_id":")" + link_key +
         R"(","nt":2,"nr":2,"lanes":[)"
         R"({"rx_port":0,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":0,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":0,"phase_rad":0},{"delay_samples":2,"gain_db":-4,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":0,"taps":[{"delay_samples":0,"gain_db":-60,"phase_rad":0},{"delay_samples":2,"gain_db":-64,"phase_rad":0.15}]},)"
         R"({"rx_port":1,"tx_port":1,"taps":[{"delay_samples":0,"gain_db":-60,"phase_rad":0},{"delay_samples":2,"gain_db":-64,"phase_rad":0.15}]}]})");
    seq.push_back(step());
    require(seq.back().counts.active_lanes == 2 && avg_power(seq.back().row0) > 0.0 &&
            avg_power(seq.back().row1) == 0.0, "both active edges must now enter RX 0");

    if (launcher == ocg::CudaLauncher::Gpu) {
      const auto stats = proc->launcher_stats("ue");
      if (bind_rings) {
        require(stats.kernel_edits == before_move.kernel_edits &&
                stats.updated_windows == before_move.updated_windows,
                "changing edge identities with fixed TX rings rewrote launch parameters");
      }
      require(stats.host_starts == 1 && stats.completed_windows == seq.size(),
              "one GPU launcher should process all correlated windows");
    }
    return seq;
  };

  const auto cpu_seq = run_backend(ocg::Backend::Cpu);
  if (has_cuda_gpu()) {
    const auto gpu_seq = run_backend(ocg::Backend::Cuda);
#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::probe_cuda_hardware(0).runtime_version >= 12080) {
      for (bool bind_rings : {false, true}) {
        const auto replay = run_backend(ocg::Backend::Cuda, ocg::CudaLauncher::Gpu, bind_rings);
        require(replay.size() == gpu_seq.size(), "GPU replay lost a correlated window");
        for (std::size_t s = 0; s != gpu_seq.size(); ++s) {
          constexpr auto bytes = kCount * sizeof(ocg::IqSample);
          require(std::memcmp(replay[s].row0.data(), gpu_seq[s].row0.data(), bytes) == 0 &&
                  std::memcmp(replay[s].row1.data(), gpu_seq[s].row1.data(), bytes) == 0,
                  "CUDA launchers disagree on correlated MIMO samples");
        }
      }
    }
#endif
    require(cpu_seq.size() == gpu_seq.size(), "same slot count");
    for (std::size_t s = 0; s != cpu_seq.size(); ++s) {
      const float d0 = max_abs_diff(cpu_seq[s].row0, gpu_seq[s].row0);
      const float d1 = max_abs_diff(cpu_seq[s].row1, gpu_seq[s].row1);
      std::cout << "correlated MIMO partial pruning slot " << s
                << ": max diff row0=" << d0 << " row1=" << d1 << "\n";
      require(d0 < 1e-3F, "correlated MIMO partial pruning row0 CPU/CUDA parity");
      require(d1 < 1e-3F, "correlated MIMO partial pruning row1 CPU/CUDA parity");
    }
  }
}

} // namespace

int main()
{
  test_config_parsing_and_validation();
  test_static_1x1_pruning_and_negative_control();
  test_mimo_2x2_pruning_parity();
  test_dynamic_pruning_and_reactivation();
  test_residual_awgn_folding();
  test_edge_steps_preserve_receiver_noise();
  test_window_reads_needed_lanes_only();
  test_update_keeps_fixed_matrix_tap_weights();
  test_cfo_keeps_running_while_pruned();
  test_pruning_counts_are_per_node();
  test_correlated_mimo_partial_pruning_and_swap(60.0);
  test_correlated_mimo_partial_pruning_and_swap(0.0);
  std::cout << "test_interference_pruning passed\n";
  return 0;
}
