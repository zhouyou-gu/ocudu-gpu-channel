#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/physical_link.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "test_processors.h"
#if OCUDU_GPU_CHANNEL_HAS_CUDA
#include "ocudu_gpu_channel/cuda_backend.h"
#endif

#include <cmath>
#include <complex>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
void require(bool ok, const char* message)
{
  if (!ok) throw std::runtime_error(message);
}

struct Fixture {
  int nt, nr;
  ocg::TopologyConfig config;
  ocgtest::Processor processor;
  ocg::BrokerLinkControl* control;
  ocg::MatrixProfileShadow matrix{};
  std::vector<ocg::IqBuffer> inputs;
  std::vector<ocg::SuperpositionInput> lanes;

  Fixture(int tx, int rx, ocg::Backend backend, bool mixed = false, double initial_delay = 5.0,
          bool runtime_updates = false) : nt(tx), nr(rx), inputs(tx, ocg::IqBuffer(8))
  {
    config.runtime.backend = backend;
    config.runtime.batch_samples_auto = false;
    config.runtime.batch_samples = 8;
    config.runtime.queue_samples = 64;
    int port = 3800;
    for (const auto& [name, count] : {std::pair{"tx", nt}, std::pair{"rx", nr}}) {
      ocg::RadioNodeConfig node;
      node.id = name;
      for (int p = 0; p < count; ++p) {
        ocg::DeviceConfig device;
        device.id = std::string(name) + std::to_string(p);
        device.sample_rate_hz = 23040000;
        device.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
        device.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
        node.tx_ports.push_back(device.id);
        node.rx_ports.push_back(device.id);
        config.devices.push_back(device);
      }
      config.radio_nodes.push_back(node);
    }
    ocg::ModelConfig model;
    model.id = "dynamic";
    model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                           .params = {},
                           .taps = {{.delay_samples = initial_delay}},
                           .taps_declared = true});
    if (runtime_updates) {
      model.spatial_correlation.declared = true;
      model.chain.push_back({.type = ocg::ModelStepType::PathLoss,
                             .params = {{"path_loss_db", 0.0}}});
    }
    config.models.emplace(model.id, model);
    config.links = {{.from = "tx", .to = "rx", .model = model.id},
                    {.from = "rx", .to = "tx", .model = model.id}};
    require(ocg::validate_config(config).empty(), "history fixture must validate");
    if (mixed) {
      ocg::ModelConfig bypass;
      bypass.id = "bypass";
      bypass.chain.push_back({.type=ocg::ModelStepType::PathLoss, .params={{"path_loss_db",100.0}}});
      config.models.emplace(bypass.id, bypass);
      config.links.push_back({.from="tx", .to="rx", .model=bypass.id});
    }
    prepare();
    matrix.nt = nt;
    matrix.nr = nr;
    matrix.lane_count = nt * nr;
    for (int k = 0; k < matrix.lane_count; ++k) {
      matrix.lanes[k].n_taps = 1;
      matrix.lanes[k].taps[0].delay_samples = 5.0;
    }
  }

  void prepare()
  {
    lanes.clear();
    processor = ocgtest::create_processor(config);
    for (const auto& lane : ocg::resolve_topology(config).lanes) {
      if (lane.dst_node != "rx") continue;
      lanes.push_back({.link_key = lane.key,
                       .model = ocg::find_model(config, lane.model_id),
                       .samples = inputs[lane.tx_port],
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }
    control = processor->channel_state().control_links().at("tx>rx:dynamic");
  }

  void apply()
  {
    ocg::update_link(*control, 0,
                     [&](ocg::LinkUpdate& update) { update.set_matrix_profile(matrix); });
  }

  void apply_single(const ocg::ProfileShadow& profile)
  {
    ocg::update_link(*control, 0,
                     [&](ocg::LinkUpdate& update) { update.set_profile(profile); });
  }

  void clear_inputs()
  {
    for (auto& row : inputs) std::fill(row.begin(), row.end(), ocg::IqSample{});
  }

  std::vector<ocg::IqBuffer> run(const ocg::ModelConfig* rx_model = nullptr)
  {
    std::vector<ocg::IqBuffer> output(nr, ocg::IqBuffer(8));
    std::vector<std::span<ocg::IqSample>> rows;
    for (auto& row : output) rows.emplace_back(row);
    ocgtest::run_window(*processor, "rx", lanes, rx_model, 23040000, rows);
    return output;
  }

  ocg::TelemetrySnapshot telemetry() { return ocg::read_telemetry_snapshot(*control); }
};

void check_edge_pruning(ocg::Backend backend)
{
  Fixture f(2, 2, backend);
  f.config.runtime.prune_threshold_db = -10.0;
  f.prepare();
  auto& state = f.processor->channel_state();
  auto gains = [&](double a, double b, double c, double d) {
    int k = 0;
    for (double db : {a, b, c, d}) f.matrix.lanes[k++].taps[0].gain_db = db;
    f.apply();
    return f.run();
  };
  // Each RX row has one strong and one weak edge. Both TX ports are needed.
  f.inputs[0][7] = {1, 0};
  f.inputs[1][7] = {0, 1};
  gains(0, -11, -11, 0);
  require(state.window("rx").active_lanes == 2, "prune each weak edge within its RX row");
  const auto first = f.telemetry();
  require(first.active && first.active_lanes == 2 && first.total_lanes == 4,
          "telemetry distinguishes partial pruning from a fully active matrix");
  f.clear_inputs();
  const auto separate = gains(-8, -11, -11, -8);
  const float scale = std::pow(10.0F, -8.0F / 20.0F);
  require(state.window("rx").active_lanes == 2 &&
          std::abs(separate[0][4].i - scale) < 1e-5 && std::abs(separate[0][4].q) < 1e-5 &&
          std::abs(separate[1][4].q - scale) < 1e-5 && std::abs(separate[1][4].i) < 1e-5,
          "only edges at or above the threshold contribute to each RX row");

  // Switch one edge off and another on without changing the active count.
  f.inputs[0][7] = {1, 0};
  f.inputs[1][7] = {0, 1};
  gains(0, -10, -11, -12);
  require(state.window("rx").active_lanes == 2, "reactivate at the pruning threshold");
  f.clear_inputs();
  const auto swapped = gains(0, -11, -10, -12);
  require(state.window("rx").active_lanes == 2 &&
          std::abs(swapped[0][4].i - 1) < 1e-5 && std::abs(swapped[0][4].q) < 1e-5 &&
          std::abs(swapped[1][4].i - std::pow(10.0, -10.0 / 20.0)) < 1e-5 &&
          std::abs(swapped[1][4].q) < 1e-5,
          "the returning edge and the continuously active edge both use the preceding TX sample");
  require(f.telemetry().slot == 3 && state.link("tx>rx:dynamic").clock.slot_start_samples == 32,
          "the four edges advance the shared clocks once per window");
  f.inputs[0][0] = {1, 0};
  const auto resumed = f.run();
  require(std::abs(resumed[1][5].i - std::pow(10.0, -10.0 / 20.0)) < 1e-5,
          "the returning edge contributes at the pruning threshold");
  f.clear_inputs();
  const auto returned = gains(0, -7, -12, -12);
  require(ocg::power(returned[0][4]) < 1e-10,
          "old samples from the second TX port do not return after a gap");
  // Both edges of the first row are below threshold even though their
  // combined gain exceeds it.
  gains(-11, -11, -12, -12);
  require(!f.telemetry().active && state.window("rx").active_lanes == 0,
          "a row sum above threshold does not keep weak edges active");
}

// Compare every sample after reactivation with a continuously active edge.
// The delay spans many short windows, including samples before pruning.
void check_reactivation_history(ocg::Backend backend, double delay)
{
  Fixture reference(1, 1, backend), pruned(1, 1, backend);
  pruned.config.runtime.prune_threshold_db = -10;
  pruned.prepare();
  for (auto* f : {&reference, &pruned}) {
    f->matrix.lanes[0].taps[0].delay_samples = delay;
  }
  for (int w = 0; w < 92; ++w) {
    // After the two gaps and the profile change, cross the threshold
    // every window. The 12-sample delay spans more than one window.
    const bool alternating = w >= 60;
    const bool dropped = alternating ? w % 2 == 0 :
        (w >= 20 && w < 22) || (w >= 25 && w < 48) || w == 50;
    for (auto* f : {&reference, &pruned}) {
      for (int j = 0; j < 8; ++j) {
        f->inputs[0][j] = {float(8 * w + j + 1) / 512, float(j - w) / 512};
      }
      // Change the delay while pruned. The first four samples after
      // reactivation predate the new profile and have zero contribution.
      if (w == 50) f->matrix.lanes[0].taps[0].delay_samples = 12;
      if (alternating || w == 0 || w == 20 || w == 22 || w == 25 || w == 48 || w == 50 || w == 51) {
        const double gain = alternating ? (dropped ? -10.25 : -9.75) : (dropped ? -20 : 0);
        f->matrix.lanes[0].taps[0].gain_db = gain;
        f->apply();
      }
    }
    const auto expected = reference.run();
    const auto actual = pruned.run();
    const auto& lane = pruned.processor->channel_state().window("rx").lanes.front();
    require(lane.active == !dropped, "the current gain determines activity");
    if (alternating) require(lane.reactivated == !dropped, "reactivate on each upward crossing");
    for (int j = 0; j < 8; ++j) {
      if (w == 51) {
        const float echo = j < 4 ? 0.0F : float(8 * w + j + 1 - 12) / 512;
        require(std::abs(actual[0][j].i - echo) < 1e-6F,
                "restored samples must start at the latest profile change");
      }
      const auto sample = dropped ? ocg::IqSample{} : expected[0][j];
      require(actual[0][j].i == sample.i && actual[0][j].q == sample.q,
              "delay history changed across a short or long pruning interval");
    }
  }
}

void check_edge_folding(ocg::Backend backend)
{
  Fixture f(2, 2, backend);
  f.config.runtime.prune_threshold_db = -10;
  f.config.runtime.prune_fold_to_awgn = true;
  ocg::ModelConfig noise;
  noise.id = "noise";
  noise.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"noise_power", 0.001}}});
  f.config.models.emplace(noise.id, noise);
  for (auto& device : f.config.devices) {
    device.rx_model = noise.id;
    device.tx_mean_power = device.id == "tx0" ? 4.0 : 9.0;
  }
  require(ocg::validate_config(f.config).empty(), "folding fixture must validate");
  f.prepare();
  // The instantaneous powers deliberately differ from the configured means.
  for (auto& sample : f.inputs[0]) sample = {0, 1};
  for (auto& sample : f.inputs[1]) sample = {0, 0};
  f.matrix.lanes[1].taps[0].gain_db = -20;
  f.matrix.lanes[2].taps[0].gain_db = -30;
  f.apply();
  const auto actual = f.run(&f.config.models.at("noise"));
  const auto& window = f.processor->channel_state().window("rx");
  require(window.active_lanes == 2 && std::abs(window.extra_noise_by_row[0] - 0.09) < 1e-8 &&
          std::abs(window.extra_noise_by_row[1] - 0.004) < 1e-8,
          "only the omitted edge contributes noise at each RX port");

  // An explicit caller can omit the configured receiver after validation.
  // Reporting a folded power without applying it to IQ must fail.
  auto relative = noise;
  relative.chain.front().params = {{"snr_db", 15.0}};
  const ocg::ModelConfig* invalid[] = {nullptr, &relative};
  for (const auto* model : invalid) {
    bool rejected = false;
    try {
      f.run(model);
    } catch (const std::exception& e) {
      rejected = std::string_view(e.what()).find("noise_power") != std::string_view::npos;
    }
    require(rejected, "folding silently discarded power without an absolute receiver noise step");
  }

  // Replay the same realizations with each row's folded power in its floor.
  f.config.runtime.prune_fold_to_awgn = false;
  auto& rx = f.config.models.at("noise");
  for (int r = 0; r < f.nr; ++r) {
    rx.chain.front().params["noise_power"] = 0.001 + (r == 0 ? 0.09 : 0.004);
    f.prepare();
    f.apply();
    const auto expected = f.run(&rx);
    for (std::size_t i = 0; i < actual[r].size(); ++i) {
      require(std::abs(actual[r][i].i - expected[r][i].i) < 1e-6F &&
              std::abs(actual[r][i].q - expected[r][i].q) < 1e-6F,
              "folded receiver IQ must match its explicit noise floor");
    }
  }
}

void check_correlated_edge_pruning(ocg::Backend backend)
{
  // The second TX port's fading depends on the first port's independent
  // process. With the first TX silent, pruning it must preserve the output.
  Fixture reference(2, 2, backend), pruned(2, 2, backend);
  pruned.config.runtime.prune_threshold_db = -10;
  for (Fixture* f : {&reference, &pruned}) {
    auto& model = f->config.models.at("dynamic");
    auto& tdl = model.chain.front();
    tdl.fading_enabled = true;
    tdl.fading_f_d_max_hz = 500;
    tdl.fading_spectrum = ocg::FadingSpectrum::Jakes;
    model.spatial_correlation.declared = true;
    model.spatial_correlation.kind = ocg::SpatialCorrelationKind::Kronecker;
    model.spatial_correlation.tx = {{.i = 0, .j = 1, .re = 0.7, .im = 0.1}};
    require(ocg::validate_config(f->config).empty(), "correlated fixture must validate");
    f->prepare();
    for (auto& sample : f->inputs[1]) sample = {1, 0};
    f->matrix.lanes[0].taps[0].gain_db = -20;
    f->matrix.lanes[2].taps[0].gain_db = -20;
    f->apply();
  }
  for (int w = 0; w < 8; ++w) {
    const auto expected = reference.run();
    const auto actual = pruned.run();
    require(pruned.processor->channel_state().window("rx").active_lanes == 2,
            "two correlated edges remain active");
    for (int row = 0; row < 2; ++row) {
      require(ocg::power(expected[row][7]) > 1e-9, "the reference signal is present");
      for (int i = 0; i < 8; ++i) {
        require(std::abs(actual[row][i].i - expected[row][i].i) < 1e-6 &&
                std::abs(actual[row][i].q - expected[row][i].q) < 1e-6,
                "active edges retain the full correlated fading process");
      }
    }
  }
}

std::vector<ocg::IqBuffer> delayed_output(int nt, int nr, double delay, ocg::Backend backend, bool scalar = false)
{
  Fixture f(nt, nr, backend);
  for (int k = 0; k < f.matrix.lane_count; ++k)
    f.matrix.lanes[k].taps[0].delay_samples = delay;
  if (scalar) {
    f.apply_single(f.matrix.lanes[0]);
  } else {
    f.apply();
  }
  for (int i = 0; i < 132; ++i) f.run();
  const auto resets = f.telemetry().warmup_event_seq;
  std::vector<ocg::IqBuffer> result(nr);
  for (int batch = 0; batch < 132; ++batch) {
    f.clear_inputs();
    if (batch == 0) for (int tx = 0; tx < nt; ++tx)
      f.inputs[tx][7-tx] = {float(tx+1), float(tx)*0.25F};
    // Alternate coefficients while echoes remain in the long history.
    if (batch > 0 && !scalar) {
      for (int k = 0; k < f.matrix.lane_count; ++k) {
        f.matrix.lanes[k].taps[0].gain_db = batch % 2 ? -6 : 0;
        f.matrix.lanes[k].taps[0].phase_rad = 0.2 * k;
      }
      f.apply();
    }
    const auto rows = f.run();
    require(f.telemetry().warmup_event_seq == resets, "coefficient updates must preserve long history");
    for (int rx = 0; rx < nr; ++rx) result[rx].insert(result[rx].end(), rows[rx].begin(), rows[rx].end());
  }
  double energy = 0;
  for (const auto& row : result) for (const auto& s : row) energy += ocg::power(s);
  require(energy > 0.1, "long delayed echo must arrive");
  return result;
}

void check_delays(int nt, int nr)
{
  for (double delay : {5., 120., 120.5, 127.5, 128., 128.5, 129., 160., 1022.5, 1023.}) {
    const auto cpu = delayed_output(nt, nr, delay, ocg::Backend::Cpu);
#if OCUDU_GPU_CHANNEL_HAS_CUDA
    const auto gpu = delayed_output(nt, nr, delay, ocg::Backend::Cuda);
    for (int rx = 0; rx < nr; ++rx) for (std::size_t i = 0; i < cpu[rx].size(); ++i) {
      require(std::hypot(cpu[rx][i].i-gpu[rx][i].i, cpu[rx][i].q-gpu[rx][i].q) < 1e-4,
              "long-delay CUDA echo must match CPU");
    }
    if (nt == 1 && nr == 1) {
      const auto scalar_cpu = delayed_output(1, 1, delay, ocg::Backend::Cpu, true);
      const auto scalar_gpu = delayed_output(1, 1, delay, ocg::Backend::Cuda, true);
      for (std::size_t i = 0; i < scalar_cpu[0].size(); ++i)
        require(std::hypot(scalar_cpu[0][i].i-scalar_gpu[0][i].i, scalar_cpu[0][i].q-scalar_gpu[0][i].q) < 1e-4,
                "scalar profile maximum delay must match CPU");
    }
#endif
  }
}

void check_echoes(int nt, int nr, ocg::Backend backend)
{
  Fixture f(nt, nr, backend);
  f.apply();
  f.run(); f.run(); f.run();
  require(f.telemetry().warmup_event_seq == 1, "first matrix must reset once");
  require(f.telemetry().warmup_until_slot == 0, "initial warmup must finish");

  for (int update = 0; update < 6; ++update) {
    f.clear_inputs();
    // Distinct times and complex amplitudes identify every TX contribution.
    for (int tx = 0; tx < nt; ++tx) {
      f.inputs[tx][7 - tx] = {float(tx + 1), float(-tx) * 0.25F};
    }
    f.run();
    f.clear_inputs();
    if (update % 2 == 0) {
      for (int k = 0; k < f.matrix.lane_count; ++k) {
        f.matrix.lanes[k].taps[0].gain_db = -3.0 - k - update;
        f.matrix.lanes[k].taps[0].phase_rad = (k + update + 1) * 0.4;
      }
    } // Odd updates resend an identical profile.
    f.apply();
    const auto output = f.run();
    for (int rx = 0; rx < nr; ++rx) {
      for (int n = 0; n < 8; ++n) {
        std::complex<double> expected{};
        for (int tx = 0; tx < nt; ++tx) {
          if (n != 4 - tx) continue;
          const auto& tap = f.matrix.lanes[rx * nt + tx].taps[0];
          expected += std::complex<double>(tx + 1, -tx * 0.25) *
                      std::polar(std::pow(10.0, tap.gain_db / 20.0), tap.phase_rad);
        }
        const auto actual = output[rx][n];
        require(std::abs(actual.i - expected.real()) <= 1e-3 &&
                    std::abs(actual.q - expected.imag()) <= 1e-3,
                "delayed echo must survive a gain/phase or identical matrix update");
      }
    }
    require(f.telemetry().warmup_event_seq == 1, "coefficient update must not start warmup");
    require(f.telemetry().warmup_until_slot == 0, "preserved history must remain usable");
  }

  // A path-layout change still discards the old tail for every lane.
  for (int tx = 0; tx < nt; ++tx) f.inputs[tx][7] = {1.0F, 0.0F};
  f.run(); f.clear_inputs();
  f.matrix.lanes[0].taps[0].delay_samples = 6.0;
  f.apply();
  for (const auto& row : f.run()) {
    for (const auto& value : row) {
      require(std::abs(value.i) < 1e-6 && std::abs(value.q) < 1e-6,
              "layout change must clear the old tail across all lanes");
    }
  }
  require(f.telemetry().warmup_event_seq == 2, "delay change must start warmup");
  const auto until = f.telemetry().warmup_until_slot;
  f.matrix.lanes[0].taps[0].gain_db -= 1.0;
  f.apply(); f.run();
  require(f.telemetry().warmup_event_seq == 2, "coefficient update must not restart warmup");
  require(f.telemetry().warmup_until_slot == until, "coefficient update must not end warmup early");
  f.run();
  require(f.telemetry().warmup_until_slot == 0, "original warmup must end on schedule");

  f.matrix.lanes[0].n_taps = 2;
  f.matrix.lanes[0].taps[1].delay_samples = 2.0;
  f.apply(); f.run();
  require(f.telemetry().warmup_event_seq == 3, "tap-count change must start warmup");
  // The existing scalar profile_swap still resets, including when resent.
  for (int i = 0; i < 2; ++i) {
    f.apply_single(f.matrix.lanes[0]);
    f.run();
    require(f.telemetry().warmup_event_seq == std::uint64_t(4 + i),
            "scalar profile swap must retain reset behavior");
  }
  f.apply(); f.run();
  require(f.telemetry().warmup_event_seq == 6, "returning from scalar to matrix must reset");
}

// Drive the shipping control handler and processing path together. The delayed
// impulse identifies retained input independently of the warmup telemetry.
void check_unrelated_updates(int nt, int nr, ocg::Backend backend)
{
  Fixture f(nt, nr, backend, false, 5.0, true);
  ocg::ChannelStateManager& state = f.processor->channel_state();
  const auto send = [&](const std::string& request) {
    const auto reply = state.handle_update(request);
    require(reply.find("\"ok\":true") != std::string::npos, "history update must be accepted");
  };
  const std::string profile = R"({"type":"profile_swap","link_id":"tx>rx:dynamic",
    "taps":[{"delay_samples":5,"gain_db":0,"phase_rad":0}]})";
  send(profile);
  f.run(); f.run(); f.run();
  const auto resets = f.telemetry().warmup_event_seq;
  require(resets == 1 && f.telemetry().warmup_until_slot == 0,
          "shared profile must activate and finish its first warmup");

  for (int update = 0; update < 3; ++update) {
    f.clear_inputs();
    for (int tx = 0; tx < nt; ++tx) f.inputs[tx][7 - tx] = {float(tx + 1), -0.25F * tx};
    f.run();
    f.clear_inputs();
    const auto before = f.telemetry().live_seqno;
    if (update == 0) {
      const std::string side = nt > 1 ? "tx" : "rx";
      send(std::string(R"({"type":"correlation_swap","link_id":"tx>rx:dynamic","kind":"kronecker")") +
           (nt * nr > 1 ? ",\"" + side + R"(":[{"i":0,"j":1,"re":0.5,"im":0}])" : "") + "}");
    } else if (update == 1) {
      send(R"({"link_id":"tx>rx:dynamic","param":"path_loss_db","value":6})");
    } else {
      send(R"({"type":"correlation_swap","link_id":"tx>rx:dynamic","kind":"iid"})");
    }
    const auto output = f.run();
    const double scale = update == 0 ? 1.0 : std::pow(10.0, -6.0 / 20.0);
    for (const auto& row : output) for (int n = 0; n < 8; ++n) {
      const int tx = 4 - n;
      const double re = tx >= 0 && tx < nt ? (tx + 1) * scale : 0.0;
      const double im = tx >= 0 && tx < nt ? -0.25 * tx * scale : 0.0;
      require(std::hypot(row[n].i - re, row[n].q - im) < 1e-4,
              "correlation/scalar updates after shared profile must preserve delayed IQ");
    }
    require(f.telemetry().live_seqno == before + 1, "unrelated update must actually activate");
    require(f.telemetry().warmup_event_seq == resets && f.telemetry().warmup_until_slot == 0,
            "unrelated update must not reactivate shared profile or restart warmup");
  }

  // Resending the same profile is a new replacement and must still reset.
  f.inputs[0][7] = {1, 0}; f.run(); f.clear_inputs();
  send(profile);
  for (const auto& row : f.run()) for (const auto& sample : row)
    require(ocg::power(sample) < 1e-10, "explicit shared replacement must discard the old echo");
  require(f.telemetry().warmup_event_seq == resets + 1, "explicit shared replacement must reset again");
}

// Pending replacements survive deferral and are consumed only on activation.
void check_pending_activation()
{
  for (bool matrix : {false, true}) {
    auto link = std::make_unique<ocg::PhysicalLinkRuntime>();
    auto& ctl = link->control;
    ctl.chain_has_leading_tdl = true;
    ocg::ProfileShadow single;
    single.n_taps = 1;
    single.taps[0].delay_samples = 5;
    ocg::MatrixProfileShadow full;
    full.nt = full.nr = 1;
    full.lane_count = 1;
    full.lanes[0] = single;
    ocg::update_link(ctl, /*take_effect_at_slot=*/2, [&](ocg::LinkUpdate& update) {
      if (matrix) {
        update.set_matrix_profile(full);
      } else {
        update.set_profile(single);
      }
    });
    for (int slot = 0; slot < 2; ++slot) {
      require(!ocg::snap_physical_link(*link, "scheduled").values_changed,
              "scheduled profile must wait for its eligible call");
      require(matrix ? ctl.matrix_profile_pending : ctl.profile_pending,
              "deferred profile must remain pending");
    }
    const auto activation = ocg::snap_physical_link(*link, "scheduled");
    require(activation.history_reset_required &&
                (matrix ? activation.matrix_profile_activated : activation.profile_activated),
            "first eligible profile activation must reset");
    require(!ctl.profile_pending && !ctl.matrix_profile_pending,
            "activation must consume its pending profile");
    ocg::update_link(ctl, 0, [](ocg::LinkUpdate& update) { update.values.path_loss_db = 6; });
    const auto scalar = ocg::snap_physical_link(*link, "scheduled");
    require(scalar.values_changed && !scalar.profile_activated &&
                !scalar.matrix_profile_activated && !scalar.history_reset_required,
            "scalar version change must not reactivate either profile type");
    require(matrix ? link->live_matrix_profile_active : link->live_profile_active,
            "consuming a replacement must retain its active profile");
  }
}

// Exercise every non-coefficient field at the shared link decision, including
// fields the matrix wire protocol currently defaults instead of exposing.
void check_settings()
{
  const auto check = [](auto mutate) {
    auto link = std::make_unique<ocg::PhysicalLinkRuntime>();
    link->control.chain_has_leading_tdl = true;
    ocg::MatrixProfileShadow matrix;
    matrix.nt = matrix.nr = matrix.lane_count = 1;
    matrix.lanes[0].n_taps = 2;
    matrix.lanes[0].taps[0].delay_samples = 5.0;
    matrix.lanes[0].taps[1].delay_samples = 7.0;
    const auto apply = [&] {
      ocg::update_link(link->control, 0,
                       [&](ocg::LinkUpdate& update) { update.set_matrix_profile(matrix); });
      ocg::complete_physical_link(*link, "test", ocg::snap_physical_link(*link, "test"), 8);
    };
    apply();
    mutate(matrix);
    apply();
    require(ocg::read_telemetry_snapshot(link->control).warmup_event_seq == 2,
            "non-coefficient setting changes must reset");
  };
  check([](auto& m) { m.nt = 2; });
  check([](auto& m) { m.nr = 2; });
  check([](auto& m) { m.lane_count = 2; });
  check([](auto& m) { m.lanes[0].n_taps = 1; });
  check([](auto& m) { m.lanes[0].taps[0].delay_samples = std::nextafter(5.0, 6.0); });
  check([](auto& m) { std::swap(m.lanes[0].taps[0], m.lanes[0].taps[1]); });
  check([](auto& m) { m.lanes[0].taps[0].is_los = true; });
  check([](auto& m) { m.lanes[0].taps[0].los_k_db = 1; });
  check([](auto& m) { m.lanes[0].taps[0].los_angle_rad = 1; });
  check([](auto& m) { m.lanes[0].fading_enabled = true; });
  check([](auto& m) { m.lanes[0].fading_f_d_max_hz = 1; });
  check([](auto& m) { m.lanes[0].fading_spectrum = 1; });
  check([](auto& m) { m.lanes[0].force = true; });
}
} // namespace

int main()
{
  try {
    check_edge_pruning(ocg::Backend::Cpu);
    for (double delay : {5.0, 120.5}) check_reactivation_history(ocg::Backend::Cpu, delay);
    check_edge_folding(ocg::Backend::Cpu);
    check_correlated_edge_pruning(ocg::Backend::Cpu);
#if OCUDU_GPU_CHANNEL_HAS_CUDA
    check_edge_pruning(ocg::Backend::Cuda);
    for (double delay : {5.0, 120.5}) check_reactivation_history(ocg::Backend::Cuda, delay);
    check_edge_folding(ocg::Backend::Cuda);
    check_correlated_edge_pruning(ocg::Backend::Cuda);
#endif
    for (const auto& [nt, nr] : {std::pair{1, 1}, {2, 1}, {1, 2}, {4, 1}, {1, 4}}) {
      check_unrelated_updates(nt, nr, ocg::Backend::Cpu);
      check_echoes(nt, nr, ocg::Backend::Cpu);
      check_delays(nt, nr);
#if OCUDU_GPU_CHANNEL_HAS_CUDA
      require(ocg::cuda_runtime_probe(), "CUDA build must exercise a real GPU");
      check_unrelated_updates(nt, nr, ocg::Backend::Cuda);
      check_echoes(nt, nr, ocg::Backend::Cuda);
      Fixture mixed(nt, nr, ocg::Backend::Cuda, true);
      require(!mixed.control->taps_updatable, "mixed CUDA receiver must reject matrix control");
      mixed.inputs[0][0] = {1,0};
      const auto static_output = mixed.run();
      require(ocg::power(static_output[0][5]) > 0.9, "static mixed topology must still work");
      // Host staging reads the configured taps of the leading tdl step, so no
      // tap update can take effect on this link. Each one must be refused when
      // it is sent. A value of the link that is not a tap stays updatable.
      {
        ocg::ChannelStateManager& state = mixed.processor->channel_state();
        state.configure_updates({.logger = [](std::string_view) {}, .warmup_cap_slots = 0});
        const auto refused = [&](const std::string& request) {
          return state.handle_update(request).find("\"ok\":false") != std::string::npos;
        };
        require(refused(R"({"link_id":"tx>rx:dynamic","param":"tap0_gain_db","value":-20})"),
                "a tap 0 update on a host-staged link must be refused");
        require(refused(R"({"link_id":"tx>rx:dynamic","param":"los_k_db","value":3})"),
                "a K-factor update on a host-staged link must be refused");
        require(refused(R"({"type":"profile_swap","link_id":"tx>rx:dynamic","taps":[{"delay_samples":2,"gain_db":-20}]})"),
                "a tap profile on a host-staged link must be refused");
        require(!refused(R"({"link_id":"tx>rx:dynamic","param":"path_loss_db","value":3})"),
                "a link value that is not a tap stays updatable on host staging");
      }
      // The device holds each lane's taps. A correlation update changes no
      // tap, so no lane's device state is rebuilt for it; a tap 0 update
      // rebuilds every lane's.
      {
        Fixture f(nt, nr, ocg::Backend::Cuda, false, 5.0, true);
        f.run();
        ocg::CorrelationShadow iid;
        ocg::update_link(*f.control, 0,
                         [&](ocg::LinkUpdate& update) { update.set_correlation(iid); });
        f.run();
        const auto after_correlation = f.processor->last_timings().device_state_refreshes;
        ocg::update_link(*f.control, 0,
                         [&](ocg::LinkUpdate& update) { update.values.tap0_gain_db = -3.0F; });
        f.run();
        const auto after_tap = f.processor->last_timings().device_state_refreshes;
        std::cout << "device tap-state refreshes nt=" << nt << " nr=" << nr
                  << ": after a correlation update " << after_correlation
                  << ", after a tap 0 update " << after_tap << "\n";
        require(after_correlation == 0, "a correlation update must not rebuild device tap state");
        require(after_tap == static_cast<std::size_t>(nt * nr),
                "a tap 0 update rebuilds the device tap state of every lane");
      }
#endif
    }
    check_pending_activation();
    check_settings();
#if OCUDU_GPU_CHANNEL_HAS_CUDA
    bool capacity_rejected = false;
    try { Fixture too_long(1, 1, ocg::Backend::Cuda, false, 1500.0); }
    catch (const std::runtime_error& e) { capacity_rejected = std::string(e.what()).find("capacity") != std::string::npos; }
    require(capacity_rejected, "oversized device construction must fail explicitly");
#endif
    std::cout << "matrix history: all five antenna shapes passed; CUDA="
              << OCUDU_GPU_CHANNEL_HAS_CUDA << '\n';
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
