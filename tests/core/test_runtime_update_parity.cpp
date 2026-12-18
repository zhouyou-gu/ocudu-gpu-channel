// Phase 3 C5: runtime-update parity test.
//
// Drives a scripted sequence of shadow writes against both the CPU and
// (when built with CUDA) CUDA backends and asserts that:
//   1. The same update sequence on both backends produces matching output
//      slot-by-slot at the project's 1e-3 parity tolerance.
//   2. Output actually changes after each update — proving the snap
//      mechanism in fact threaded the new value into the kernel.
//
// The test bypasses the request checks and calls update_link() directly, so it
// does not depend on the request format. The checks are covered by
// tests/core/test_control_server.cpp.

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/cpu_backend.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include "test_processors.h"

#include <atomic>
#include <set>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if OCUDU_GPU_CHANNEL_HAS_CUDA
#include "ocudu_gpu_channel/cuda_backend.h"
#include "ocudu_gpu_channel/backend.h"
#endif

namespace {

void require(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

constexpr float kParityTolerance = 1e-3F;

bool near_float(float a, float b, float tol = kParityTolerance)
{
  return std::fabs(a - b) <= tol;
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

// Build a minimal 1-link topology: one gNB → one UE, one tdl (unit gain
// pass-through) followed by a path_loss step. path_loss_db is the v1
// mutable param under test.
ocg::TopologyConfig make_topology(ocg::Backend backend)
{
  ocg::TopologyConfig cfg;
  cfg.runtime.backend = backend;
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = 8;
  cfg.runtime.queue_samples = 64;
  cfg.devices = {
      {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
       .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
      {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
       .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
  cfg.links = {{.from = "gnb0", .to = "ue0", .model = "chain"}};

  ocg::ModelConfig m;
  m.id = "chain";
  m.chain.push_back({.type = ocg::ModelStepType::Tdl,
                     .params = {},
                     .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                     .taps_declared = true});
  ocg::ModelStep pl;
  pl.type = ocg::ModelStepType::PathLoss;
  pl.params["path_loss_db"] = 0.0;  // YAML default; will be runtime-updated
  m.chain.push_back(pl);
  cfg.models.emplace(m.id, m);
  return cfg;
}

// Run one slot through `proc` and return the output buffer.
// Compute the broker's canonical link key for the test's single-link
// topology. Mirrors ocg::link_key(): "<from>><to>:<model_id>". CUDA
// backend requires this exact key (no lazy creation); CPU backend
// lazy-creates so anything works, but for parity we always pass the
// real key.
std::string test_link_key(const ocg::ModelConfig& model)
{
  return "gnb0>ue0:" + model.id;
}

std::vector<ocg::IqSample> run_slot(ocg::ChannelProcessor& proc,
                                    const ocg::ModelConfig& model,
                                    const std::vector<ocg::IqSample>& input)
{
  std::vector<ocg::IqSample> output(input.size(), {0.0F, 0.0F});
  const std::span<const ocg::IqSample> input_span(input.data(), input.size());
  std::vector<ocg::SuperpositionInput> edges;
  edges.push_back({.link_key = test_link_key(model), .model = &model, .samples = input_span});
  ocgtest::run_window(proc, "ue0", edges, nullptr,
                             23040000ULL, std::span<ocg::IqSample>(output.data(), output.size()));
  return output;
}

ocg::BrokerLinkControl* lookup_ctl(ocg::ChannelProcessor& proc,
                                   const ocg::ModelConfig& model)
{
  auto map = proc.channel_state().control_links();
  auto it = map.find(test_link_key(model));
  require(it != map.end() && it->second != nullptr, "link found in control map");
  return it->second;
}

void write_shadow_path_loss(ocg::ChannelProcessor& proc,
                            const ocg::ModelConfig& model, float new_db)
{
  ocg::update_link(*lookup_ctl(proc, model), 0,
                   [&](ocg::LinkUpdate& update) { update.values.path_loss_db = new_db; });
}

void write_shadow_awgn_snr(ocg::ChannelProcessor& proc,
                           const ocg::ModelConfig& model, float snr_db)
{
  ocg::update_link(*lookup_ctl(proc, model), 0,
                   [&](ocg::LinkUpdate& update) { update.values.awgn_snr_db = snr_db; });
}

void write_shadow_tap0_gain(ocg::ChannelProcessor& proc,
                            const ocg::ModelConfig& model, float gain_db)
{
  ocg::update_link(*lookup_ctl(proc, model), 0,
                   [&](ocg::LinkUpdate& update) { update.values.tap0_gain_db = gain_db; });
}

// Sends a 2-tap profile to the link through the update entry, which is what
// the manager's handle_profile_swap does after it has checked the request.
void write_shadow_profile_swap_2tap(
    ocg::ChannelProcessor& proc,
    const ocg::ModelConfig& model,
    double delay0, double gain_db0,
    double delay1, double gain_db1)
{
  ocg::ProfileShadow sp;
  sp.n_taps = 2;
  sp.taps[0].delay_samples = delay0;
  sp.taps[0].gain_db       = gain_db0;
  sp.taps[0].phase_rad     = 0.0;
  sp.taps[0].is_los        = false;
  sp.taps[1].delay_samples = delay1;
  sp.taps[1].gain_db       = gain_db1;
  sp.taps[1].phase_rad     = 0.0;
  sp.taps[1].is_los        = false;
  sp.fading_enabled = false;
  sp.force = false;
  ocg::update_link(*lookup_ctl(proc, model), 0,
                   [&](ocg::LinkUpdate& update) { update.set_profile(sp); });
}

double mean_power(const std::vector<ocg::IqSample>& samples)
{
  double p = 0.0;
  for (const auto& s : samples) p += static_cast<double>(s.i) * s.i + static_cast<double>(s.q) * s.q;
  return p / static_cast<double>(samples.size());
}

// Build a topology whose chain is: tdl pass-through → snr_db AWGN. Used
// to validate that live.awgn_snr_db actually changes the output noise
// power at runtime.
ocg::TopologyConfig make_awgn_topology(ocg::Backend backend)
{
  ocg::TopologyConfig cfg;
  cfg.runtime.backend = backend;
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = 4096;
  cfg.runtime.queue_samples = 32768;
  cfg.devices = {
      {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
       .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
      {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
       .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
  cfg.links = {{.from = "gnb0", .to = "ue0", .model = "awgn-chain"}};

  ocg::ModelConfig m;
  m.id = "awgn-chain";
  m.chain.push_back({.type = ocg::ModelStepType::Tdl,
                     .params = {},
                     .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                     .taps_declared = true});
  ocg::ModelStep awgn;
  awgn.type = ocg::ModelStepType::Awgn;
  awgn.params["snr_db"] = 20.0;  // YAML default; runtime-overridable
  m.chain.push_back(awgn);
  cfg.models.emplace(m.id, m);
  return cfg;
}

}  // namespace

namespace {

// A 2x2 topology, used to check what the control plane addresses.
ocg::TopologyConfig make_2x2_topology(ocg::Backend backend)
{
  ocg::TopologyConfig cfg;
  cfg.runtime.backend = backend;
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = 8;
  cfg.runtime.queue_samples = 64;
  int port = 9800;
  for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
    ocg::DeviceConfig d;
    d.id = id;
    d.sample_rate_hz = 23040000;
    d.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
    d.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
    cfg.devices.push_back(d);
  }
  ocg::RadioNodeConfig gnb;
  gnb.id = "gnb";
  gnb.tx_ports = {"gnb_p0", "gnb_p1"};
  gnb.rx_ports = {"gnb_p0", "gnb_p1"};
  ocg::RadioNodeConfig ue;
  ue.id = "ue";
  ue.tx_ports = {"ue_p0", "ue_p1"};
  ue.rx_ports = {"ue_p0", "ue_p1"};
  cfg.radio_nodes = {gnb, ue};
  cfg.links = {{.from = "gnb", .to = "ue", .model = "chain"},
               {.from = "ue", .to = "gnb", .model = "chain"}};
  ocg::ModelConfig m;
  m.id = "chain";
  ocg::ModelStep tdl;
  tdl.type = ocg::ModelStepType::Tdl;
  tdl.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
  tdl.taps_declared = true;
  m.chain.push_back(tdl);
  ocg::ModelStep loss;
  loss.type = ocg::ModelStepType::PathLoss;
  loss.params["path_loss_db"] = 0.0;
  m.chain.push_back(loss);
  cfg.models.emplace("chain", m);
  return cfg;
}

std::set<std::string> control_keys(ocg::ChannelProcessor& proc)
{
  std::set<std::string> keys;
  for (const auto& [key, ctl] : proc.channel_state().control_links()) {
    require(ctl != nullptr, "a control entry must point at a control block");
    keys.insert(key);
  }
  return keys;
}

// One fading link, gNB to UE, whose tdl step has the first `n_taps` of three
// taps. The model keeps one id, so the link keeps one key and one fading seed
// whatever its tap count.
ocg::TopologyConfig make_fading_topology(ocg::Backend backend, std::size_t n_taps)
{
  ocg::TopologyConfig cfg = make_topology(backend);
  cfg.runtime.batch_samples = 256;
  cfg.runtime.queue_samples = 1024;
  ocg::ModelConfig& m = cfg.models.at("chain");
  ocg::ModelStep& tdl = m.chain.front();
  const std::vector<ocg::TapSpec> taps = {
      {.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
      {.delay_samples = 2.0, .gain_db = -3.0, .phase_rad = 0.0},
      {.delay_samples = 5.0, .gain_db = -6.0, .phase_rad = 0.0}};
  tdl.taps.assign(taps.begin(), taps.begin() + static_cast<std::ptrdiff_t>(n_taps));
  tdl.fading_enabled = true;
  tdl.fading_f_d_max_hz = 300.0;
  return cfg;
}

ocg::ProfileShadow first_taps_profile(const ocg::ModelConfig& model, int n_taps)
{
  ocg::ProfileShadow profile;
  profile.n_taps = n_taps;
  const auto& taps = model.chain.front().taps;
  for (int k = 0; k < n_taps; ++k) {
    profile.taps[k] = k < static_cast<int>(taps.size())
        ? taps[static_cast<std::size_t>(k)]
        : ocg::TapSpec{.delay_samples = 7.0 + k, .gain_db = -9.0, .phase_rad = 0.0};
  }
  return profile;
}

// A stationary realization is constant across windows, but a gain update
// must reach the very first sample of the affected window.
void stationary_gain_update(ocg::Backend backend)
{
  auto cfg = make_fading_topology(backend, 1);
  auto& model = cfg.models.at("chain");
  auto& tdl = model.chain.front();
  tdl.fading_f_d_max_hz = 0;
  tdl.taps.front().is_los = true;
  tdl.taps.front().los_k_db = 5;
  auto proc = ocgtest::create_processor(cfg);
  const std::vector<ocg::IqSample> input(256, {1.0F, 0.0F});
  auto expected = run_slot(*proc, model, input);
  require(max_abs_diff(expected, run_slot(*proc, model, input)) == 0.0F,
          "zero-Doppler weight changed without an update");
  for (auto& value : expected) {
    value.i *= 2;
    value.q *= 2;
  }
  write_shadow_tap0_gain(*proc, model, 6.020599913F);
  require(max_abs_diff(expected, run_slot(*proc, model, input)) < 1e-6F,
          "stale zero-Doppler weight after a tap gain update");
}

// A fading link has a fading process for each tap it was configured with. A
// profile with fewer taps uses the processes of its first taps, and the output
// is that of a link configured with those taps. A profile with more taps has
// no process for the extra taps and is rejected when it is sent.
void fading_link_takes_a_profile_within_its_taps(ocg::Backend backend, const char* name)
{
  std::vector<ocg::IqSample> input(256);
  for (std::size_t i = 0; i != input.size(); ++i) {
    const float angle = 0.21F * static_cast<float>(i);
    input[i] = {std::cos(angle), std::sin(angle)};
  }

  auto two_cfg = make_fading_topology(backend, 2);
  auto two = ocgtest::create_processor(two_cfg);
  const ocg::ModelConfig& two_model = two_cfg.models.at("chain");

  auto three_cfg = make_fading_topology(backend, 3);
  auto three = ocgtest::create_processor(three_cfg);
  const ocg::ModelConfig& three_model = three_cfg.models.at("chain");

  bool rejected = false;
  try {
    ocg::update_link(*lookup_ctl(*three, three_model), 0, [&](ocg::LinkUpdate& update) {
      update.set_profile(first_taps_profile(three_model, 4));
    });
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  require(rejected, "a profile with more taps than the fading link has must be rejected");

  ocg::update_link(*lookup_ctl(*three, three_model), 0, [&](ocg::LinkUpdate& update) {
    update.set_profile(first_taps_profile(three_model, 2));
  });
  for (int window = 0; window != 2; ++window) {
    const auto expected = run_slot(*two, two_model, input);
    std::vector<ocg::IqSample> got;
    try {
      got = run_slot(*three, three_model, input);
    } catch (const std::exception& e) {
      std::cerr << name << ": " << e.what() << "\n";
      require(false, "a fading link must take a profile with fewer taps");
    }
    const float diff = max_abs_diff(expected, got);
    std::cout << name << ": fading link with a 2-tap profile, window " << window
              << ", max difference to a link configured with 2 taps = " << diff << "\n";
    require(diff < 1e-6F,
            "a profile with fewer taps must give the output of a link configured with them");
  }
}

// A receiver model is a chain like any other: its path loss and its CFO are
// the configured ones. The expected output is the link's output without a
// receiver model, scaled and rotated here.
void receiver_model_reads_its_configured_values(ocg::Backend backend, const char* name)
{
  constexpr std::size_t kCount = 256;
  constexpr double kPathLossDb = 6.0;
  constexpr double kCfoHz = 20000.0;
  constexpr double kSampleRate = 23040000.0;
  std::vector<ocg::IqSample> input(kCount);
  for (std::size_t i = 0; i != kCount; ++i) {
    const float angle = 0.21F * static_cast<float>(i);
    input[i] = {std::cos(angle), std::sin(angle)};
  }

  const auto make_cfg = [&](bool with_rx_model) {
    ocg::TopologyConfig cfg = make_topology(backend);
    cfg.runtime.batch_samples = kCount;
    cfg.runtime.queue_samples = kCount * 4;
    if (with_rx_model) {
      ocg::ModelConfig rx;
      rx.id = "rx";
      ocg::ModelStep loss;
      loss.type = ocg::ModelStepType::PathLoss;
      loss.params["path_loss_db"] = kPathLossDb;
      rx.chain.push_back(loss);
      ocg::ModelStep cfo;
      cfo.type = ocg::ModelStepType::Cfo;
      cfo.params["cfo_hz"] = kCfoHz;
      rx.chain.push_back(cfo);
      cfg.models.emplace(rx.id, rx);
      cfg.devices[1].rx_model = "rx";
    }
    return cfg;
  };
  const auto run = [&](const ocg::TopologyConfig& cfg, const ocg::ModelConfig* rx_model) {
    auto proc = ocgtest::create_processor(cfg);
    const ocg::ModelConfig& model = cfg.models.at("chain");
    std::vector<ocg::IqSample> output(kCount);
    std::vector<ocg::SuperpositionInput> edges;
    edges.push_back({.link_key = test_link_key(model), .model = &model, .samples = input});
    ocgtest::run_window(*proc, "ue0", edges, rx_model, 23040000ULL,
                                std::span<ocg::IqSample>(output.data(), output.size()));
    return output;
  };

  const auto plain_cfg = make_cfg(false);
  const auto plain = run(plain_cfg, nullptr);
  const auto rx_cfg = make_cfg(true);
  const auto got = run(rx_cfg, &rx_cfg.models.at("rx"));

  const double scale = std::pow(10.0, -kPathLossDb / 20.0);
  float diff = 0.0F;
  for (std::size_t n = 0; n != kCount; ++n) {
    const double phase = 2.0 * 3.14159265358979323846 * kCfoHz * static_cast<double>(n) / kSampleRate;
    const double c = std::cos(phase);
    const double sn = std::sin(phase);
    const double i = scale * (plain[n].i * c - plain[n].q * sn);
    const double q = scale * (plain[n].i * sn + plain[n].q * c);
    diff = std::max(diff, static_cast<float>(std::fabs(i - got[n].i)));
    diff = std::max(diff, static_cast<float>(std::fabs(q - got[n].q)));
  }
  std::cout << name << ": receiver model with " << kPathLossDb << " dB path loss and " << kCfoHz
            << " Hz CFO, max difference to the expected output = " << diff << "\n";
  require(diff < 1e-4F, "a receiver model must apply its configured path loss and CFO");
}

// A receiver model's noise can be given relative to the power of the summed
// signal (awgn with snr_db). The CUDA backend sums on the device and builds
// the receiver steps on the host before that, so it cannot know that power:
// it added no noise at all. It must refuse the topology instead.
ocg::TopologyConfig make_relative_rx_noise_topology(ocg::Backend backend)
{
  ocg::TopologyConfig cfg = make_topology(backend);
  cfg.runtime.batch_samples = 256;
  cfg.runtime.queue_samples = 1024;
  ocg::ModelConfig rx;
  rx.id = "rx";
  ocg::ModelStep noise;
  noise.type = ocg::ModelStepType::Awgn;
  noise.params["snr_db"] = 10.0;
  rx.chain.push_back(noise);
  cfg.models.emplace(rx.id, rx);
  cfg.devices[1].rx_model = "rx";
  return cfg;
}

void cuda_rejects_receiver_noise_relative_to_the_sum()
{
  const auto cfg = make_relative_rx_noise_topology(ocg::Backend::Cuda);
  require(!ocg::validate_cuda_support(cfg).empty(),
          "CUDA must reject receiver noise given relative to the sum's power");
  require(ocg::validate_cpu_support(make_relative_rx_noise_topology(ocg::Backend::Cpu)).empty(),
          "the CPU backend takes receiver noise given relative to the sum's power");
}

} // namespace

int main()
{
  const std::vector<ocg::IqSample> input = {
      {1.0F, 0.0F}, {0.0F, 1.0F}, {1.0F, 1.0F}, {0.5F, -0.5F},
      {-1.0F, 0.0F}, {0.0F, -1.0F}, {1.0F, -1.0F}, {-0.5F, 0.5F}};

  // ── M4.3: a swap lands on every lane in the SAME slot ──────────────────
  //
  // The two things M4 has to guarantee about a 2x2 swap, checked at once.
  //
  // The profile replaces a tap at delay 0 with one at delay 3, and the input is
  // DC. So after the swap the first three samples of the slot are read from the
  // cross-slot ring: zero if the ring was cleared, and the PREVIOUS profile's
  // DC tail (1.0) if it was not. That makes the per-lane zero-fill directly
  // observable instead of inferred.
  //
  // All four lanes are observed by driving TX port 0 in one processor and TX
  // port 1 in another, so each output row is one lane. Both processors are
  // handed the same take_effect_at_slot, which is the mechanism under test: if
  // the snap were still per lane, a lane could take the swap in a different
  // slot and its first three samples would be 1.0 while its sibling's were 0.
  {
    auto cfg = make_2x2_topology(ocg::Backend::Cpu);
    const ocg::ModelConfig& model = cfg.models["chain"];
    const auto resolved = ocg::resolve_topology(cfg);
    constexpr std::size_t batch = 8;
    const ocg::IqBuffer dc(batch, ocg::IqSample{1.0F, 0.0F});
    const ocg::IqBuffer silent(batch, ocg::IqSample{0.0F, 0.0F});

    const auto lanes_for = [&](int live_tx) {
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != "ue") {
          continue;
        }
        lanes.push_back({.link_key = lane.key,
                         .model = ocg::find_model(cfg, lane.model_id),
                         .samples = lane.tx_port == live_tx
                                        ? std::span<const ocg::IqSample>(dc)
                                        : std::span<const ocg::IqSample>(silent),
                         .rx_port = lane.rx_port,
                         .tx_port = lane.tx_port});
      }
      return lanes;
    };

    ocgtest::CpuProcessor proc_tx0;
    ocgtest::CpuProcessor proc_tx1;
    proc_tx0.prepare(cfg);
    proc_tx1.prepare(cfg);
    const auto lanes_tx0 = lanes_for(0);
    const auto lanes_tx1 = lanes_for(1);

    const auto run = [&](ocgtest::CpuProcessor& proc,
                         const std::vector<ocg::SuperpositionInput>& lanes) {
      std::vector<ocg::IqBuffer> rows(2, ocg::IqBuffer(batch));
      std::span<ocg::IqSample> spans[2] = {rows[0], rows[1]};
      ocgtest::run_window(proc, "ue", lanes, nullptr, 23040000,
                                 std::span<std::span<ocg::IqSample>>(spans));
      return rows;
    };

    // Slot 0: the YAML profile, a unit tap at delay 0.
    for (const auto& rows : {run(proc_tx0, lanes_tx0), run(proc_tx1, lanes_tx1)}) {
      for (const auto& row : rows) {
        require(near_float(row[0].i, 1.0F), "M4.3: slot 0 passes DC through");
      }
    }

    // Swap in a single tap at delay 3, scheduled for slot 1 on both processors.
    // Addressed by the physical link's own key -- the point of M4.2.
    const std::string link_id = ocg::link_key({.from = "gnb", .to = "ue", .model = model.id});
    for (auto* proc : {&proc_tx0, &proc_tx1}) {
      auto map = proc->channel_state().control_links();
      auto it = map.find(link_id);
      require(it != map.end() && it->second != nullptr, "M4.3: the link is addressable");
      ocg::BrokerLinkControl* ctl = it->second;
      ocg::ProfileShadow sp;
      sp.n_taps = 1;
      sp.taps[0].delay_samples = 3.0;
      sp.taps[0].gain_db = 0.0;
      sp.taps[0].phase_rad = 0.0;
      sp.taps[0].is_los = false;
      sp.fading_enabled = false;
      sp.force = false;
      ocg::update_link(*ctl, /*take_effect_at_slot=*/1,
                       [&](ocg::LinkUpdate& update) { update.set_profile(sp); });
    }

    const auto rows_tx0 = run(proc_tx0, lanes_tx0);
    const auto rows_tx1 = run(proc_tx1, lanes_tx1);
    int lane = 0;
    for (const auto* rows : {&rows_tx0, &rows_tx1}) {
      for (const auto& row : *rows) {
        // Samples 0..2 read the ring. Zero means this lane's ring was cleared
        // in this slot; 1.0 means it kept the previous profile's tail.
        for (std::size_t n = 0; n != 3; ++n) {
          require(near_float(row[n].i, 0.0F),
                  "M4.3: every lane's cross-slot ring is zeroed in the swap slot");
        }
        // From sample 3 the delayed tap reaches this slot's own DC.
        require(near_float(row[3].i, 1.0F),
                "M4.3: every lane runs the NEW tap layout in the swap slot");
        ++lane;
      }
    }
    require(lane == 4, "M4.3: all four lanes were observed");
  }

  // ── M4.2: what the control plane addresses ─────────────────────────────
  //
  // A 2x2 link used to appear as four control endpoints, each addressed by a
  // lane key carrying a `#r1t0` suffix -- the string-format dependence M2
  // removed from seeding, still sitting on the operator-facing surface. One
  // link is one endpoint now, and the address is the link's own key.
  {
    auto cfg_2x2 = make_2x2_topology(ocg::Backend::Cpu);
    ocgtest::CpuProcessor cpu_2x2;
    cpu_2x2.prepare(cfg_2x2);
    const auto keys = control_keys(cpu_2x2);
    require(keys.size() == 2, "a 2x2 link pair is TWO control endpoints, not eight");
    for (const auto& key : keys) {
      require(key.find('#') == std::string::npos,
              "a control address carries no lane suffix");
    }
    require(keys.count("gnb>ue:chain") == 1 && keys.count("ue>gnb:chain") == 1,
            "the address is the physical link's own key");

    // Back-compat: at 1x1 the lane key and the link key are the same string, so
    // an existing deployment's link_id does not change at all.
    auto cfg_1x1 = make_topology(ocg::Backend::Cpu);
    ocgtest::CpuProcessor cpu_1x1;
    cpu_1x1.prepare(cfg_1x1);
    const auto keys_1x1 = control_keys(cpu_1x1);
    const std::string legacy =
        ocg::link_key({.from = "gnb0", .to = "ue0", .model = "chain"});
    require(keys_1x1.count(legacy) == 1,
            "a 1x1 link keeps the link_id it had before M4");

#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::cuda_compiled()) {
      // The two backends used to expose DIFFERENT key sets -- the CPU included
      // receiver-model rows, CUDA did not -- so the same REQ succeeded on one
      // and was rejected as an unknown link_id on the other.
      auto cuda_cfg = make_2x2_topology(ocg::Backend::Cuda);
      auto cuda_2x2 = ocgtest::create_processor(cuda_cfg);
      require(control_keys(*cuda_2x2) == keys,
              "both backends must expose the same control addresses");
    }
#endif
  }

  // ── CPU backend: drive 3 slots with path_loss updates between them ─────
  auto cpu_cfg = make_topology(ocg::Backend::Cpu);
  ocgtest::CpuProcessor cpu;
  cpu.prepare(cpu_cfg);
  const ocg::ModelConfig& cpu_model = cpu_cfg.models["chain"];

  // Slot 0: YAML default (path_loss_db = 0 → unit gain)
  auto out0_cpu = run_slot(cpu, cpu_model, input);
  require(near_float(out0_cpu[0].i, 1.0F), "slot 0 CPU: unit gain on sample 0 I");
  require(near_float(out0_cpu[0].q, 0.0F), "slot 0 CPU: unit gain on sample 0 Q");

  // Update path_loss to -20 dB → 10x gain. (Negative path_loss_db = gain
  // in this code path; the factor is 10^(-path_loss_db/20).)
  write_shadow_path_loss(cpu, cpu_model, -20.0F);
  auto out1_cpu = run_slot(cpu, cpu_model, input);
  require(near_float(out1_cpu[0].i, 10.0F),
          "slot 1 CPU: -20 dB path_loss → 10x amplitude");
  require(near_float(out1_cpu[3].q, -5.0F),
          "slot 1 CPU: 10x scaling preserves Q sign + magnitude");

  // Update to +20 dB → 0.1x gain.
  write_shadow_path_loss(cpu, cpu_model, 20.0F);
  auto out2_cpu = run_slot(cpu, cpu_model, input);
  require(near_float(out2_cpu[0].i, 0.1F),
          "slot 2 CPU: +20 dB path_loss → 0.1x amplitude");

#if OCUDU_GPU_CHANNEL_HAS_CUDA
  if (ocg::cuda_compiled()) {
    // ── CUDA backend: same script, expect bit-similar outputs ────────────
    auto cuda_cfg = make_topology(ocg::Backend::Cuda);
    auto cuda = ocgtest::create_processor(cuda_cfg);  // calls prepare()
    const ocg::ModelConfig& cuda_model = cuda_cfg.models["chain"];

    auto out0_cuda = run_slot(*cuda, cuda_model, input);
    require(max_abs_diff(out0_cpu, out0_cuda) <= kParityTolerance,
            "slot 0 CPU↔CUDA parity within 1e-3");

    write_shadow_path_loss(*cuda, cuda_model, -20.0F);
    auto out1_cuda = run_slot(*cuda, cuda_model, input);
    require(max_abs_diff(out1_cpu, out1_cuda) <= kParityTolerance,
            "slot 1 CPU↔CUDA parity within 1e-3 after first runtime update");

    write_shadow_path_loss(*cuda, cuda_model, 20.0F);
    auto out2_cuda = run_slot(*cuda, cuda_model, input);
    require(max_abs_diff(out2_cpu, out2_cuda) <= kParityTolerance,
            "slot 2 CPU↔CUDA parity within 1e-3 after second runtime update");
  }
#endif

  // ── v1-fin-C: tap0_gain_db runtime update changes amplitude (CPU) ─────
  // Drives a 1+0j signal through a single-tap tdl (no follow-on chain
  // steps so the gain shows up directly). Mutates tap0_gain_db at runtime
  // and asserts amplitude scales.
  {
    ocg::TopologyConfig tap_cfg;
    tap_cfg.runtime.backend = ocg::Backend::Cpu;
    tap_cfg.runtime.batch_samples_auto = false;
    tap_cfg.runtime.batch_samples = 4;
    tap_cfg.runtime.queue_samples = 32;
    tap_cfg.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
         .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
         .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    tap_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "tap-only"}};
    ocg::ModelConfig m;
    m.id = "tap-only";
    m.chain.push_back({.type = ocg::ModelStepType::Tdl,
                       .params = {},
                       .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                       .taps_declared = true});
    tap_cfg.models.emplace(m.id, m);

    ocgtest::CpuProcessor tap_cpu;
    tap_cpu.prepare(tap_cfg);
    const ocg::ModelConfig& tap_model = tap_cfg.models["tap-only"];

    const std::vector<ocg::IqSample> unit = {{1.0F, 0.0F}, {1.0F, 0.0F},
                                              {1.0F, 0.0F}, {1.0F, 0.0F}};

    // Slot 0: YAML gain=0 dB → output amplitude 1.0.
    auto t0 = run_slot(tap_cpu, tap_model, unit);
    require(near_float(t0[1].i, 1.0F), "tap0: gain=0 dB → amplitude 1.0");

    // Runtime update: tap0_gain_db = 6 dB → ~2x amplitude.
    write_shadow_tap0_gain(tap_cpu, tap_model, 6.020599913F);
    auto t1 = run_slot(tap_cpu, tap_model, unit);
    require(near_float(t1[1].i, 2.0F, 1e-3F),
            "tap0: runtime gain=+6 dB → amplitude ~2.0");

    // Runtime update: tap0_gain_db = -6 dB → ~0.5x amplitude.
    write_shadow_tap0_gain(tap_cpu, tap_model, -6.020599913F);
    auto t2 = run_slot(tap_cpu, tap_model, unit);
    require(near_float(t2[1].i, 0.5F, 1e-3F),
            "tap0: runtime gain=-6 dB → amplitude ~0.5");
  }

  // ── v1-fin-A: AWGN snr_db runtime update changes mean noise power ─────
  // Drives a unit-power signal through a tdl+awgn chain. Asserts the
  // measured output power changes by the expected dB ratio when snr_db
  // is updated at runtime. AWGN is stochastic so this is a power test,
  // not a bit-exact one; 4096 samples gives a ~5% standard error on the
  // mean-power estimate, so the assertion tolerates 25% mismatch.
  {
    std::vector<ocg::IqSample> unit_input(4096);
    for (std::size_t i = 0; i < unit_input.size(); ++i) {
      unit_input[i] = {1.0F, 0.0F};   // signal power = 1.0
    }

    auto awgn_cfg = make_awgn_topology(ocg::Backend::Cpu);
    ocgtest::CpuProcessor awgn_cpu;
    awgn_cpu.prepare(awgn_cfg);
    const ocg::ModelConfig& awgn_model = awgn_cfg.models["awgn-chain"];

    // Slot 0: YAML snr_db=20 → noise_power ≈ 0.01 → output power ≈ 1.01.
    auto out_snr20 = run_slot(awgn_cpu, awgn_model, unit_input);
    const double p_snr20 = mean_power(out_snr20);
    require(std::fabs(p_snr20 - 1.01) < 0.25,
            "AWGN: snr=20 → output power should be ~1.01 (signal + noise)");

    // Slot 1: runtime update snr_db=0 → noise_power = 1.0 → output power ≈ 2.0.
    write_shadow_awgn_snr(awgn_cpu, awgn_model, 0.0F);
    auto out_snr0 = run_slot(awgn_cpu, awgn_model, unit_input);
    const double p_snr0 = mean_power(out_snr0);
    require(std::fabs(p_snr0 - 2.0) < 0.5,
            "AWGN: snr=0 → output power should be ~2.0 after runtime update");

    // Slot 2: back up to a quieter snr_db=40 → noise_power ≈ 1e-4 → ≈ 1.0001.
    write_shadow_awgn_snr(awgn_cpu, awgn_model, 40.0F);
    auto out_snr40 = run_slot(awgn_cpu, awgn_model, unit_input);
    const double p_snr40 = mean_power(out_snr40);
    require(std::fabs(p_snr40 - 1.0) < 0.1,
            "AWGN: snr=40 → output power should be ~1.0 after runtime update");
  }

  // ── v2.0-F3a: CPU profile_swap changes the per-edge filter ────────────
  // Drives a sharp impulse through a single-tap pass-through chain, then
  // does a profile_swap to a 2-tap (impulse + delayed-echo) profile and
  // checks the output now has both the direct impulse AND the echo at
  // the new delay. Demonstrates the live_profile path replaces the YAML
  // taps wholesale at runtime — not just tap-0 scalars.
  {
    ocg::TopologyConfig prof_cfg;
    prof_cfg.runtime.backend = ocg::Backend::Cpu;
    prof_cfg.runtime.batch_samples_auto = false;
    prof_cfg.runtime.batch_samples = 16;
    prof_cfg.runtime.queue_samples = 128;
    prof_cfg.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
         .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
         .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    prof_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "pass"}};
    ocg::ModelConfig m;
    m.id = "pass";
    m.chain.push_back({.type = ocg::ModelStepType::Tdl,
                       .params = {},
                       .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                       .taps_declared = true});
    prof_cfg.models.emplace(m.id, m);

    ocgtest::CpuProcessor proc_cpu;
    proc_cpu.prepare(prof_cfg);
    const ocg::ModelConfig& prof_model = prof_cfg.models["pass"];

    // Impulse at sample 0; zeros elsewhere. Single-tap YAML chain should
    // pass it through unchanged.
    std::vector<ocg::IqSample> impulse(16, {0.0F, 0.0F});
    impulse[0] = {1.0F, 0.0F};
    auto p0 = run_slot(proc_cpu, prof_model, impulse);
    require(near_float(p0[0].i, 1.0F), "profile_swap: YAML chain — impulse at sample 0");
    require(near_float(p0[3].i, 0.0F), "profile_swap: YAML chain — no echo at sample 3");

    // Runtime profile swap to 2 taps: impulse + an echo at delay 3 with
    // -6 dB (~0.5x amplitude).
    write_shadow_profile_swap_2tap(proc_cpu, prof_model,
                                   /*d0=*/0.0, /*g0=*/0.0,
                                   /*d1=*/3.0, /*g1=*/-6.020599913);
    // Fresh impulse input — the cross-slot delay_line still has residue
    // from the prior slot's impulse, so this test deliberately uses zero
    // input plus a fresh impulse to keep the assertion clean.
    std::vector<ocg::IqSample> impulse_after(16, {0.0F, 0.0F});
    impulse_after[0] = {1.0F, 0.0F};
    auto p1 = run_slot(proc_cpu, prof_model, impulse_after);
    require(near_float(p1[0].i, 1.0F),
            "profile_swap: after — direct impulse still passes through tap 0");
    require(near_float(p1[3].i, 0.5F, 1e-3F),
            "profile_swap: after — tap 1 produces 0.5x echo at delay 3");
  }

  // ── v2.1: take_effect_at_slot defers a scalar update by N slots ───────
  // Drives the same path_loss chain as the v2.0-F3 block. Runs one warm-up
  // slot (so process_superposition lazily creates the lookup-keyed link
  // state for the canonical link key), then writes a path_loss update with
  // take_effect_at_slot = 4. Slots 1..3 see the YAML default; slot 4 sees
  // the deferred update (-20 dB → 10x amplitude).
  {
    auto tea_cfg = make_topology(ocg::Backend::Cpu);
    ocgtest::CpuProcessor tea_cpu;
    tea_cpu.prepare(tea_cfg);
    const ocg::ModelConfig& tea_model = tea_cfg.models["chain"];

    const std::vector<ocg::IqSample> unit = {
        {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F},
        {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}};

    // Warm-up slot 0 → ensures the link's per-edge state is lazily
    // created with the canonical link key the helpers use. After this call
    // the link's next_slot is 1.
    auto warm = run_slot(tea_cpu, tea_model, unit);
    require(near_float(warm[0].i, 1.0F), "v2.1: warm-up slot 0 sees default");

    // Send the deferred update with take_effect_at_slot=4, which is what
    // the manager's handle_scalar_update does after it has checked the request.
    ocg::update_link(*lookup_ctl(tea_cpu, tea_model), /*take_effect_at_slot=*/4,
                     [](ocg::LinkUpdate& update) { update.values.path_loss_db = -20.0F; });

    // Slots 1, 2, 3: gate not yet open → unit gain.
    auto sa = run_slot(tea_cpu, tea_model, unit);
    require(near_float(sa[0].i, 1.0F), "v2.1: slot 1 sees pre-take_effect default");
    auto sb = run_slot(tea_cpu, tea_model, unit);
    require(near_float(sb[0].i, 1.0F), "v2.1: slot 2 sees pre-take_effect default");
    auto sc = run_slot(tea_cpu, tea_model, unit);
    require(near_float(sc[0].i, 1.0F), "v2.1: slot 3 sees pre-take_effect default");

    // Slot 4: gate opens → 10x amplitude from the -20 dB path_loss.
    auto sd = run_slot(tea_cpu, tea_model, unit);
    require(near_float(sd[0].i, 10.0F),
            "v2.1: slot 4 sees the deferred update applied");
  }

  // ── v2.2: profile_swap arms a delay-line warmup window ────────────────
  // Same chain as the v2.0-F3a profile_swap test. After a profile_swap
  // activates, the snap path zero-fills the link's delay_line and emits
  // event=control_warmup_begin/end. We capture stdout to count events.
  {
    auto warm_cfg = make_topology(ocg::Backend::Cpu);
    ocgtest::CpuProcessor warm_cpu;
    warm_cpu.prepare(warm_cfg);
    const ocg::ModelConfig& warm_model = warm_cfg.models["chain"];

    const std::vector<ocg::IqSample> unit = {
        {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F},
        {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}, {1.0F, 0.0F}};

    // Warm-up slot 0 lazily creates the link state with the canonical
    // link key the helpers expect (test_link_key()).
    (void)run_slot(warm_cpu, warm_model, unit);

    // Redirect std::cout into a stringstream so the assertion can grep
    // for warmup events without depending on the broker's normal stderr
    // path. RAII restores the original buf on scope exit.
    std::ostringstream captured;
    std::streambuf* const old_buf = std::cout.rdbuf(captured.rdbuf());

    // Profile swap: same two-tap (impulse + echo at delay 3) used in
    // v2.0-F3a, no take_effect_at_slot → applies ASAP.
    write_shadow_profile_swap_2tap(warm_cpu, warm_model, 0.0, 0.0, 3.0, -6.020599913);

    // First slot post-swap: snap fires, warmup begin emitted.
    (void)run_slot(warm_cpu, warm_model, unit);
    const auto begin_snapshot =
        ocg::read_telemetry_snapshot(*lookup_ctl(warm_cpu, warm_model));
    require(begin_snapshot.warmup_event_seq == 1,
            "warmup begin should advance the latched event sequence");
    require(begin_snapshot.warmup_profile_seqno == begin_snapshot.live_seqno,
            "warmup boundary should identify the activating profile seqno");
    require(begin_snapshot.warmup_begin_slot == 1,
            "warmup boundary should retain the exact begin slot");
    require(begin_snapshot.warmup_begin_unix_ns > 0,
            "warmup boundary should retain the exact begin timestamp");
    require(begin_snapshot.warmup_end_unix_ns == 0,
            "warmup end should remain unset while the backend is warming");
    // Second slot: warmup_until_slot was snap_idx+1, so this slot
    // crosses the threshold and emits the end event.
    (void)run_slot(warm_cpu, warm_model, unit);
    const auto end_snapshot =
        ocg::read_telemetry_snapshot(*lookup_ctl(warm_cpu, warm_model));
    require(end_snapshot.warmup_event_seq == begin_snapshot.warmup_event_seq,
            "warmup end should complete the same latched event cycle");
    require(end_snapshot.warmup_begin_unix_ns == begin_snapshot.warmup_begin_unix_ns,
            "warmup end should preserve the begin timestamp");
    require(end_snapshot.warmup_end_slot == 2,
            "warmup boundary should retain the exact end slot");
    require(end_snapshot.warmup_end_unix_ns >= end_snapshot.warmup_begin_unix_ns,
            "warmup end timestamp should not precede its begin timestamp");

    std::cout.rdbuf(old_buf);

    const std::string log = captured.str();
    require(log.find("event=control_warmup_begin") != std::string::npos,
            "v2.2: warmup_begin event should appear after profile_swap snap");
    require(log.find("event=control_warmup_end") != std::string::npos,
            "v2.2: warmup_end event should appear after warmup window closes");
    require(log.find("link_id=gnb0>ue0") != std::string::npos,
            "v2.2: log lines should name the link");
    require(log.find("dl_samples=") != std::string::npos,
            "v2.2: begin event should include dl_samples=K");
  }

  // ── v2.2-W3: profile_swap REP carries warmup_until_slot ───────────────
  {
    // The manager's request entry (no ZMQ) — synthesised link + a profile_
    // swap REQ. Confirms the REP envelope grew the new field.
    ocg::ChannelStateManager state;
    // A tap profile needs a leading tdl step.
    state.link("foo").control.chain_has_leading_tdl = true;

    const std::string reply = state.handle_update(R"({
      "type":"profile_swap",
      "link_id":"foo",
      "taps":[{"delay_samples":0,"gain_db":0}]
    })");
    require(reply.find("\"ok\":true") != std::string::npos,
            "v2.2: profile_swap should succeed");
    require(reply.find("\"applied_at_slot\":") != std::string::npos,
            "v2.2: REP keeps applied_at_slot");
    require(reply.find("\"warmup_until_slot\":") != std::string::npos,
            "v2.2: REP adds warmup_until_slot");
  }

  // ── v3.1: force=true on non-tdl-leading chain emits inert warning ─────
  // Build a chain whose chain.front() is path_loss (NOT tdl), then send
  // a profile_swap with force=true. Snap path should: store + activate
  // the profile (force overrides eligibility) AND emit
  // event=control_force_warning AND bump ctl.force_inert_warnings.
  {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = 8;
    cfg.runtime.queue_samples = 64;
    cfg.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
         .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
         .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    cfg.links = {{.from = "gnb0", .to = "ue0", .model = "no-tdl"}};
    ocg::ModelConfig m;
    m.id = "no-tdl";
    ocg::ModelStep pl;
    pl.type = ocg::ModelStepType::PathLoss;
    pl.params["path_loss_db"] = 0.0;
    m.chain.push_back(pl);   // chain.front() is PathLoss → not eligible
    cfg.models.emplace(m.id, m);

    ocgtest::CpuProcessor proc;
    proc.prepare(cfg);
    const ocg::ModelConfig& model = cfg.models["no-tdl"];

    const std::vector<ocg::IqSample> input(8, {1.0F, 0.0F});

    // Warm-up so the lazy-created canonical-key state exists.
    (void)run_slot(proc, model, input);

    // Capture stdout to grep for the warning.
    std::ostringstream captured;
    std::streambuf* const old_buf = std::cout.rdbuf(captured.rdbuf());

    // Send a profile with force=true, which is what
    // the manager's handle_profile_swap does after it has checked the request.
    {
      auto* ctl = lookup_ctl(proc, model);
      ocg::ProfileShadow sp;
      sp.n_taps = 1;
      sp.taps[0].delay_samples = 0.0;
      sp.taps[0].gain_db       = 0.0;
      sp.taps[0].phase_rad     = 0.0;
      sp.taps[0].is_los        = false;
      sp.force = true;
      ocg::update_link(*ctl, 0, [&](ocg::LinkUpdate& update) { update.set_profile(sp); });
    }

    // One more slot → snap fires.
    (void)run_slot(proc, model, input);

    std::cout.rdbuf(old_buf);
    const std::string log = captured.str();

    require(log.find("event=control_force_warning") != std::string::npos,
            "v3.1: should emit event=control_force_warning");
    require(log.find("link_id=gnb0>ue0") != std::string::npos,
            "v3.1: warning should name the link");
    require(log.find("chain has no leading tdl") != std::string::npos,
            "v3.1: warning should explain the inertness");

    // Counter bumped to 1.
    auto* ctl = lookup_ctl(proc, model);
    require(ctl->force_inert_warnings.load() == 1,
            "v3.1: force_inert_warnings should increment to 1");
  }

  receiver_model_reads_its_configured_values(ocg::Backend::Cpu, "CPU");
#if OCUDU_GPU_CHANNEL_HAS_CUDA
  receiver_model_reads_its_configured_values(ocg::Backend::Cuda, "CUDA");
#endif
  cuda_rejects_receiver_noise_relative_to_the_sum();
  stationary_gain_update(ocg::Backend::Cpu);
  fading_link_takes_a_profile_within_its_taps(ocg::Backend::Cpu, "CPU");
#if OCUDU_GPU_CHANNEL_HAS_CUDA
  stationary_gain_update(ocg::Backend::Cuda);
  fading_link_takes_a_profile_within_its_taps(ocg::Backend::Cuda, "CUDA");
#endif

  std::cout << "test_runtime_update_parity OK\n";
  return 0;
}
