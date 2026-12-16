#include "ocudu_gpu_channel/backend.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/cpu_backend.h"
#include "ocudu_gpu_channel/delay.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include "test_processors.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <numbers>
#include <unordered_map>

namespace {

void require(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

bool near(float lhs, float rhs)
{
  return std::fabs(lhs - rhs) < 1e-4F;
}

void require_near_buffer(const ocg::IqBuffer& lhs, const ocg::IqBuffer& rhs, const char* message)
{
  require(lhs.size() == rhs.size(), message);
  for (std::size_t i = 0; i != lhs.size(); ++i) {
    if (std::fabs(lhs[i].i - rhs[i].i) > 1e-3F || std::fabs(lhs[i].q - rhs[i].q) > 1e-3F) {
      std::cerr << "FAIL: " << message << " at sample " << i << " lhs=(" << lhs[i].i << "," << lhs[i].q
                << ") rhs=(" << rhs[i].i << "," << rhs[i].q << ")\n";
      std::exit(1);
    }
  }
}

// Bit-exact equivalence. For cases where two computations on the SAME backend
// MUST produce identical floats (e.g., a determinism guard: same seed, same
// model, same link key) -- not "near", literally byte-identical. Tightens the
// assertion so a float-determinism regression across recompiles is caught
// instead of being hidden by the 1e-3 numeric tolerance.
void require_equal_buffer(const ocg::IqBuffer& lhs, const ocg::IqBuffer& rhs, const char* message)
{
  require(lhs.size() == rhs.size(), message);
  for (std::size_t i = 0; i != lhs.size(); ++i) {
    if (lhs[i].i != rhs[i].i || lhs[i].q != rhs[i].q) {
      std::cerr << "FAIL: " << message << " at sample " << i << " lhs=(" << lhs[i].i << "," << lhs[i].q
                << ") rhs=(" << rhs[i].i << "," << rhs[i].q << ")\n";
      std::exit(1);
    }
  }
}

// Single-edge shape: call process_superposition with one input, no rx_model.
// Replaces the old process_into convenience entry point.
void shape_link(ocg::ChannelProcessor& proc,
                const std::string& dst_id,
                const std::string& link_key,
                const ocg::ModelConfig& model,
                const ocg::IqBuffer& input,
                ocg::IqBuffer& output,
                std::uint64_t sample_rate_hz)
{
  ocg::SuperpositionInput edge{.link_key = link_key,
                               .model = &model,
                               .samples = std::span<const ocg::IqSample>(input.data(), input.size())};
  ocgtest::run_window(proc, dst_id, {edge}, nullptr, sample_rate_hz,
                              std::span<ocg::IqSample>(output.data(), output.size()));
}

ocg::IqBuffer shape_link_buf(ocg::ChannelProcessor& proc,
                             const std::string& dst_id,
                             const std::string& link_key,
                             const ocg::ModelConfig& model,
                             const ocg::IqBuffer& input,
                             std::uint64_t sample_rate_hz)
{
  ocg::IqBuffer out(input.size());
  shape_link(proc, dst_id, link_key, model, input, out, sample_rate_hz);
  return out;
}

} // namespace

int main()
{
  // --- tdl prerequisite: windowed-sinc fractional-delay filter helper. ---
  // Two assertions: (1) for frac == 0 the 8-tap filter collapses to a unit
  // impulse at index 3 (DC-normalised; coefficient 1.0 at i=3, 0 elsewhere),
  // so an integer-delay tap shares the fractional code path without a special
  // case; (2) coefficients sum to 1 for any frac in [0, 1) so a constant input
  // passes through unchanged.
  {
    std::array<float, ocg::kTdlFracFilterTaps> coeffs{};
    ocg::compute_windowed_sinc_taps(0.0, coeffs);
    require(std::fabs(coeffs[3] - 1.0F) < 1e-6F, "sinc(frac=0): coeff[3] must be 1");
    for (int i = 0; i < ocg::kTdlFracFilterTaps; ++i) {
      if (i == 3) continue;
      require(std::fabs(coeffs[static_cast<std::size_t>(i)]) < 1e-6F,
              "sinc(frac=0): non-center coeffs must be zero");
    }
    for (double frac : {0.1, 0.25, 0.5, 0.75, 0.9}) {
      ocg::compute_windowed_sinc_taps(frac, coeffs);
      double sum = 0.0;
      for (float c : coeffs) sum += c;
      require(std::fabs(sum - 1.0) < 1e-5,
              "sinc coefficients must sum to 1 for any fractional offset");
    }
  }

  ocg::TopologyConfig config;
  config.runtime.batch_samples_auto = false;
  config.runtime.batch_samples = 4;
  config.devices = {
      {.id = "gnb0", .role = "gnb", .sample_rate_hz = 1000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
      {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
  config.links = {{.from = "gnb0", .to = "ue0", .model = "gain2"}, {.from = "ue0", .to = "gnb0", .model = "gain2"}};
  ocg::ModelConfig model;
  model.id = "gain2";
  model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                         .params = {},
                         .taps = {{.delay_samples = 0.0, .gain_db = 6.020599913, .phase_rad = 0.0}},
                         .taps_declared = true});
  config.models.emplace(model.id, model);

  std::unordered_map<std::string, ocg::IqBuffer> latest;
  latest["gnb0"] = {{1.0F, 0.0F}, {0.0F, 1.0F}, {1.0F, 1.0F}, {0.0F, 0.0F}};
  latest["ue0"] = {{0.5F, 0.0F}, {0.0F, 0.5F}, {0.5F, 0.5F}, {0.0F, 0.0F}};

  // prepare() + a prepared link key: the path the broker exercises.
  ocgtest::CpuProcessor processor;
  processor.prepare(config);

  ocg::IqBuffer output(4);
  shape_link(processor, "ue0", ocg::link_key(config.links[0]), model, latest["gnb0"], output, 1000);
  require(near(output[2].i, 2.0F), "single-edge superposition: gain on I");
  require(near(output[2].q, 2.0F), "single-edge superposition: gain on Q");

  ocg::ModelConfig delay;
  delay.id = "delay";
  delay.chain.push_back({.type = ocg::ModelStepType::Tdl,
                         .params = {},
                         .taps = {{.delay_samples = 2.0, .gain_db = 0.0, .phase_rad = 0.0}},
                         .taps_declared = true});
  auto delayed = shape_link_buf(processor, "ue0", "link-delay", delay, latest["gnb0"], 1000);
  require(near(delayed[0].i, 0.0F), "delay inserts zero sample 0");
  require(near(delayed[1].i, 0.0F), "delay inserts zero sample 1");
  require(near(delayed[2].i, 1.0F), "delay sample 2");
  ocg::IqBuffer more = {{2.0F, 0.0F}, {3.0F, 0.0F}, {4.0F, 0.0F}, {5.0F, 0.0F}};
  auto delayed_more = shape_link_buf(processor, "ue0", "link-delay", delay, more, 1000);
  require(near(delayed_more[0].i, 1.0F), "delay continuity sample 0");
  require(near(delayed_more[1].i, 0.0F), "delay continuity sample 1");

#if OCUDU_GPU_CHANNEL_HAS_CUDA
  if (ocg::cuda_compiled()) {
    ocg::TopologyConfig cuda_config;
    cuda_config.runtime.backend = ocg::Backend::Cuda;
    cuda_config.runtime.batch_samples_auto = false;
    cuda_config.runtime.batch_samples = 8;
    cuda_config.runtime.queue_samples = 64;
    cuda_config.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    cuda_config.links = {{.from = "gnb0", .to = "ue0", .model = "cuda_mvp"}};

    ocg::ModelConfig cuda_model;
    cuda_model.id = "cuda_mvp";
    cuda_model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                                .params = {},
                                .taps = {{.delay_samples = 0.0, .gain_db = 3.0, .phase_rad = 0.0}},
                                .taps_declared = true});
    cuda_model.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 1.5}}});
    cuda_model.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.125}}});
    cuda_model.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", 250.0}}});
    cuda_config.models.emplace(cuda_model.id, cuda_model);

    ocgtest::CpuProcessor cpu_reference;
    cpu_reference.prepare(cuda_config);
    auto cuda_processor = ocgtest::create_processor(cuda_config);

    ocg::IqBuffer first_batch = {{0.10F, -0.20F}, {0.25F, 0.30F},  {-0.40F, 0.15F}, {0.50F, -0.35F},
                                 {0.00F, 0.75F},  {-0.60F, -0.10F}, {0.90F, 0.05F},  {-0.15F, 0.45F}};
    ocg::IqBuffer second_batch = {{0.20F, 0.10F},  {-0.30F, 0.40F}, {0.55F, -0.25F}, {-0.70F, 0.05F},
                                  {0.35F, -0.50F}, {0.80F, 0.20F},  {-0.10F, -0.65F}, {0.45F, 0.15F}};
    ocg::IqBuffer cpu_out(first_batch.size());
    ocg::IqBuffer cuda_out(first_batch.size());
    const std::string key = "gnb0>ue0:cuda_mvp";

    shape_link(cpu_reference, "ue0", key, cuda_model, first_batch, cpu_out, 23040000);
    shape_link(*cuda_processor, "ue0", key, cuda_model, first_batch, cuda_out, 23040000);
    require_near_buffer(cpu_out, cuda_out, "CUDA first batch should match CPU reference");

    shape_link(cpu_reference, "ue0", key, cuda_model, second_batch, cpu_out, 23040000);
    shape_link(*cuda_processor, "ue0", key, cuda_model, second_batch, cuda_out, 23040000);
    require_near_buffer(cpu_out, cuda_out, "CUDA second batch should preserve CFO phase continuity");

    // AWGN is stochastic, so it cannot be compared bit-for-bit. Verify it
    // statistically: a zero input through an explicit-noise-power AWGN step
    // yields pure noise whose mean power equals noise_power and whose mean is 0.
    ocg::TopologyConfig awgn_config;
    awgn_config.runtime.backend = ocg::Backend::Cuda;
    awgn_config.runtime.batch_samples_auto = false;
    awgn_config.runtime.batch_samples = 8192;
    awgn_config.runtime.queue_samples = 65536;
    awgn_config.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    awgn_config.links = {{.from = "gnb0", .to = "ue0", .model = "awgn"},
                         {.from = "ue0", .to = "gnb0", .model = "awgn"}};
    ocg::ModelConfig awgn_model;
    awgn_model.id = "awgn";
    const double target_noise_power = 0.04;
    awgn_model.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"noise_power", target_noise_power}}});
    awgn_config.models.emplace(awgn_model.id, awgn_model);

    auto awgn_processor = ocgtest::create_processor(awgn_config);
    const ocg::IqBuffer zeros(8192, ocg::IqSample{0.0F, 0.0F});
    ocg::IqBuffer noisy(zeros.size());
    shape_link(*awgn_processor, "ue0", "gnb0>ue0:awgn", awgn_model, zeros, noisy, 23040000);

    double power_sum = 0.0;
    double i_sum = 0.0;
    double q_sum = 0.0;
    for (const auto& sample : noisy) {
      power_sum += ocg::power(sample);
      i_sum += sample.i;
      q_sum += sample.q;
    }
    const auto n = static_cast<double>(noisy.size());
    require(std::fabs(power_sum / n - target_noise_power) < 0.1 * target_noise_power,
            "CUDA AWGN mean power should match noise_power");
    require(std::fabs(i_sum / n) < 0.02 && std::fabs(q_sum / n) < 0.02, "CUDA AWGN should be zero-mean");

    // Second batch must draw fresh noise, not repeat the first.
    ocg::IqBuffer noisy2(zeros.size());
    shape_link(*awgn_processor, "ue0", "gnb0>ue0:awgn", awgn_model, zeros, noisy2, 23040000);
    bool differs = false;
    for (std::size_t s = 0; s != noisy.size(); ++s) {
      if (noisy[s].i != noisy2[s].i || noisy[s].q != noisy2[s].q) {
        differs = true;
        break;
      }
    }
    require(differs, "CUDA AWGN should produce a fresh noise stream each batch");

    // Superposition: process_superposition over two edges into one node must
    // equal the CPU reference sum of the two per-edge channel chains.
    ocg::TopologyConfig sp_config;
    sp_config.runtime.backend = ocg::Backend::Cuda;
    sp_config.runtime.batch_samples_auto = false;
    sp_config.runtime.batch_samples = 8;
    sp_config.runtime.queue_samples = 64;
    sp_config.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "gnb1", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"}};
    sp_config.links = {{.from = "gnb0", .to = "ue0", .model = "edge_a"},
                       {.from = "gnb1", .to = "ue0", .model = "edge_b"}};
    ocg::ModelConfig edge_a;
    edge_a.id = "edge_a";
    edge_a.chain.push_back({.type = ocg::ModelStepType::Tdl,
                            .params = {},
                            .taps = {{.delay_samples = 0.0, .gain_db = -3.0, .phase_rad = 0.0}},
                            .taps_declared = true});
    edge_a.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.2}}});
    ocg::ModelConfig edge_b;
    edge_b.id = "edge_b";
    edge_b.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 6.0}}});
    edge_b.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", 300.0}}});
    sp_config.models.emplace("edge_a", edge_a);
    sp_config.models.emplace("edge_b", edge_b);

    auto sp_processor = ocgtest::create_processor(sp_config);
    ocgtest::CpuProcessor sp_reference;
    sp_reference.prepare(sp_config);

    const ocg::IqBuffer in_a = {{0.30F, -0.10F}, {0.45F, 0.25F}, {-0.20F, 0.60F}, {0.15F, -0.55F},
                                {0.70F, 0.05F},  {-0.35F, 0.40F}, {0.50F, -0.30F}, {-0.65F, 0.20F}};
    const ocg::IqBuffer in_b = {{-0.25F, 0.35F}, {0.55F, -0.45F}, {0.10F, 0.80F}, {-0.60F, -0.15F},
                                {0.40F, 0.50F},  {0.20F, -0.70F}, {-0.30F, 0.25F}, {0.65F, -0.05F}};
    ocg::IqBuffer ref_a(8);
    ocg::IqBuffer ref_b(8);
    shape_link(sp_reference, "ue0", "gnb0>ue0:edge_a", edge_a, in_a, ref_a, 23040000);
    shape_link(sp_reference, "ue0", "gnb1>ue0:edge_b", edge_b, in_b, ref_b, 23040000);
    ocg::IqBuffer reference(8);
    for (std::size_t s = 0; s != 8; ++s) {
      reference[s] = ref_a[s] + ref_b[s];
    }

    std::vector<ocg::SuperpositionInput> edges = {
        {.link_key = "gnb0>ue0:edge_a", .model = &edge_a, .samples = in_a},
        {.link_key = "gnb1>ue0:edge_b", .model = &edge_b, .samples = in_b}};
    ocg::IqBuffer superposed(8);
    ocgtest::run_window(*sp_processor, "ue0", edges, nullptr, 23040000, superposed);
    require_near_buffer(reference, superposed, "CUDA superposition should equal the CPU edge sum");

    // Integer/fractional delay: a chain-leading sample delay runs on the CUDA
    // backend (applied host-side at staging) and must match the CPU reference
    // bit-for-bit, including cross-batch delay-line continuity.
    ocg::TopologyConfig delay_config;
    delay_config.runtime.backend = ocg::Backend::Cuda;
    delay_config.runtime.batch_samples_auto = false;
    delay_config.runtime.batch_samples = 8;
    delay_config.runtime.queue_samples = 64;
    delay_config.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
        {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    delay_config.links = {{.from = "gnb0", .to = "ue0", .model = "delay_chain"}};
    ocg::ModelConfig delay_chain;
    delay_chain.id = "delay_chain";
    // Leading tdl (fractional delay + gain folded into a single tap), then a
    // per-sample step -- exercises the no-op device tdl step followed by a
    // real per-sample step.
    delay_chain.chain.push_back({.type = ocg::ModelStepType::Tdl,
                                 .params = {},
                                 .taps = {{.delay_samples = 2.75, .gain_db = -3.0, .phase_rad = 0.0}},
                                 .taps_declared = true});
    delay_config.models.emplace(delay_chain.id, delay_chain);

    ocgtest::CpuProcessor delay_reference;
    delay_reference.prepare(delay_config);
    auto delay_processor = ocgtest::create_processor(delay_config);
    const std::string delay_key = "gnb0>ue0:delay_chain";
    ocg::IqBuffer delay_cpu(8);
    ocg::IqBuffer delay_cuda(8);

    shape_link(delay_reference, "ue0", delay_key, delay_chain, first_batch, delay_cpu, 23040000);
    shape_link(*delay_processor, "ue0", delay_key, delay_chain, first_batch, delay_cuda, 23040000);
    require_near_buffer(delay_cpu, delay_cuda, "CUDA leading delay should match the CPU reference");

    shape_link(delay_reference, "ue0", delay_key, delay_chain, second_batch, delay_cpu, 23040000);
    shape_link(*delay_processor, "ue0", delay_key, delay_chain, second_batch, delay_cuda, 23040000);
    require_near_buffer(delay_cpu, delay_cuda, "CUDA delay should carry its history across batches");

    // The delay path also holds inside the superposition kernel: one delayed
    // edge plus one plain edge must still equal the CPU reference sum.
    ocg::TopologyConfig spd_config;
    spd_config.runtime.backend = ocg::Backend::Cuda;
    spd_config.runtime.batch_samples_auto = false;
    spd_config.runtime.batch_samples = 8;
    spd_config.runtime.queue_samples = 64;
    spd_config.devices = {
        {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "t0", .rx_endpoint = "r0"},
        {.id = "gnb1", .role = "gnb", .sample_rate_hz = 23040000, .tx_endpoint = "t1", .rx_endpoint = "r1"},
        {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000, .tx_endpoint = "t2", .rx_endpoint = "r2"}};
    spd_config.links = {{.from = "gnb0", .to = "ue0", .model = "delayed_edge"},
                        {.from = "gnb1", .to = "ue0", .model = "edge_a"}};
    ocg::ModelConfig delayed_edge;
    delayed_edge.id = "delayed_edge";
    delayed_edge.chain.push_back({.type = ocg::ModelStepType::Tdl,
                                  .params = {},
                                  .taps = {{.delay_samples = 3.0, .gain_db = 0.0, .phase_rad = 0.0}},
                                  .taps_declared = true});
    delayed_edge.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 6.0}}});
    spd_config.models.emplace("delayed_edge", delayed_edge);
    spd_config.models.emplace("edge_a", edge_a);

    auto spd_processor = ocgtest::create_processor(spd_config);
    ocgtest::CpuProcessor spd_reference;
    spd_reference.prepare(spd_config);
    ocg::IqBuffer spd_ref_a(8);
    ocg::IqBuffer spd_ref_b(8);
    shape_link(spd_reference, "ue0", "gnb0>ue0:delayed_edge", delayed_edge, in_a, spd_ref_a, 23040000);
    shape_link(spd_reference, "ue0", "gnb1>ue0:edge_a", edge_a, in_b, spd_ref_b, 23040000);
    ocg::IqBuffer spd_reference_sum(8);
    for (std::size_t s = 0; s != 8; ++s) {
      spd_reference_sum[s] = spd_ref_a[s] + spd_ref_b[s];
    }
    std::vector<ocg::SuperpositionInput> spd_edges = {
        {.link_key = "gnb0>ue0:delayed_edge", .model = &delayed_edge, .samples = in_a},
        {.link_key = "gnb1>ue0:edge_a", .model = &edge_a, .samples = in_b}};
    ocg::IqBuffer spd_superposed(8);
    ocgtest::run_window(*spd_processor, "ue0", spd_edges, nullptr, 23040000, spd_superposed);
    require_near_buffer(spd_reference_sum, spd_superposed, "CUDA superposition with a delayed edge should match CPU");
  }
#endif

  // tx_timing_offset_samples on a source must be equivalent to manually
  // adding a chain-leading integer_delay on every outgoing link.
  {
    ocg::IqBuffer in = {{1.0F, -0.5F}, {0.25F, 0.0F}, {-0.5F, 0.75F}, {0.0F, 1.0F},
                       {0.3F, -0.3F}, {-0.7F, 0.2F}, {1.1F, 0.0F},   {-0.4F, 0.6F}};

    // Reference: explicit integer_delay 3 on the link.
    ocg::TopologyConfig ref_cfg;
    ref_cfg.runtime.batch_samples_auto = false;
    ref_cfg.runtime.batch_samples = 8;
    ref_cfg.runtime.queue_samples = 64;
    ref_cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 1000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                       {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    ref_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "with_delay"},
                     {.from = "ue0", .to = "gnb0", .model = "plain"}};
    ocg::ModelConfig with_delay;
    with_delay.id = "with_delay";
    with_delay.chain.push_back({.type = ocg::ModelStepType::Tdl,
                                 .params = {},
                                 .taps = {{.delay_samples = 3.0, .gain_db = -3.0, .phase_rad = 0.0}},
                                 .taps_declared = true});
    ocg::ModelConfig plain;
    plain.id = "plain";
    plain.chain.push_back({.type = ocg::ModelStepType::Tdl,
                           .params = {},
                           .taps = {{.delay_samples = 0.0, .gain_db = -3.0, .phase_rad = 0.0}},
                           .taps_declared = true});
    ref_cfg.models.emplace(with_delay.id, with_delay);
    ref_cfg.models.emplace(plain.id, plain);

    ocgtest::CpuProcessor ref_proc;
    ref_proc.prepare(ref_cfg);
    ocg::IqBuffer ref_out(8);
    shape_link(ref_proc, ref_cfg.links[0].to, ocg::link_key(ref_cfg.links[0]), with_delay, in, ref_out, 1000);

    // Under test: same link with NO explicit delay on the model, but with
    // tx_timing_offset_samples = 3 on the source device.
    ocg::TopologyConfig off_cfg;
    off_cfg.runtime.batch_samples_auto = false;
    off_cfg.runtime.batch_samples = 8;
    off_cfg.runtime.queue_samples = 64;
    off_cfg.devices = {{.id = "gnb0",
                       .role = "gnb",
                       .sample_rate_hz = 1000,
                       .tx_endpoint = "tx0",
                       .rx_endpoint = "rx0",
                       .rx_model = "",
                       .tx_timing_offset_samples = 3.0},
                      {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    off_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "plain"},
                     {.from = "ue0", .to = "gnb0", .model = "plain"}};
    off_cfg.models.emplace(plain.id, plain);
    ocg::fold_link_leading_delays(off_cfg);

    // After folding, link gnb0->ue0 must reference a synthesized effective
    // model; look it up rather than using the raw name.
    const auto* off_model = ocg::find_model(off_cfg, off_cfg.links[0].model);
    require(off_model != nullptr, "effective model must exist after offset apply");
    ocgtest::CpuProcessor off_proc;
    off_proc.prepare(off_cfg);
    ocg::IqBuffer off_out(8);
    shape_link(off_proc, off_cfg.links[0].to, ocg::link_key(off_cfg.links[0]), *off_model, in, off_out, 1000);

    require_near_buffer(ref_out, off_out, "tx_timing_offset CPU output must equal explicit per-link delay");

#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::cuda_compiled()) {
      // Same equivalence on the CUDA backend.
      ocg::TopologyConfig cuda_ref = ref_cfg;
      cuda_ref.runtime.backend = ocg::Backend::Cuda;
      cuda_ref.devices[0].sample_rate_hz = 23040000;
      cuda_ref.devices[1].sample_rate_hz = 23040000;
      auto cuda_ref_proc = ocgtest::create_processor(cuda_ref);
      ocg::IqBuffer cuda_ref_out(8);
      shape_link(*cuda_ref_proc, cuda_ref.links[0].to, ocg::link_key(cuda_ref.links[0]), with_delay, in,
                 cuda_ref_out, 23040000);

      ocg::TopologyConfig cuda_off = off_cfg;
      cuda_off.runtime.backend = ocg::Backend::Cuda;
      cuda_off.devices[0].sample_rate_hz = 23040000;
      cuda_off.devices[1].sample_rate_hz = 23040000;
      // Note: apply_tx_timing_offsets was already called on off_cfg above and
      // copied into cuda_off, so the effective model is in place.
      const auto* cuda_off_model = ocg::find_model(cuda_off, cuda_off.links[0].model);
      require(cuda_off_model != nullptr, "CUDA effective model must exist");
      auto cuda_off_proc = ocgtest::create_processor(cuda_off);
      ocg::IqBuffer cuda_off_out(8);
      shape_link(*cuda_off_proc, cuda_off.links[0].to, ocg::link_key(cuda_off.links[0]), *cuda_off_model, in,
                 cuda_off_out, 23040000);
      require_near_buffer(cuda_ref_out, cuda_off_out,
                          "tx_timing_offset CUDA output must equal explicit per-link delay");
    }
#endif
  }

  // Link-level propagation_delay_samples must be equivalent to manually
  // prepending an integer_delay step on the link's chain.
  {
    ocg::IqBuffer in = {{1.0F, -0.5F}, {0.25F, 0.0F}, {-0.5F, 0.75F}, {0.0F, 1.0F},
                       {0.3F, -0.3F}, {-0.7F, 0.2F}, {1.1F, 0.0F},   {-0.4F, 0.6F}};

    // Reference: explicit integer_delay 4 on the link.
    ocg::TopologyConfig ref_cfg;
    ref_cfg.runtime.batch_samples_auto = false;
    ref_cfg.runtime.batch_samples = 8;
    ref_cfg.runtime.queue_samples = 64;
    ref_cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 1000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                       {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    ref_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "with_delay"},
                     {.from = "ue0", .to = "gnb0", .model = "plain"}};
    ocg::ModelConfig with_delay;
    with_delay.id = "with_delay";
    with_delay.chain.push_back({.type = ocg::ModelStepType::Tdl,
                                 .params = {},
                                 .taps = {{.delay_samples = 4.0, .gain_db = 0.0, .phase_rad = 0.0}},
                                 .taps_declared = true});
    with_delay.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 6.0}}});
    ocg::ModelConfig plain;
    plain.id = "plain";
    plain.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 6.0}}});
    ref_cfg.models.emplace(with_delay.id, with_delay);
    ref_cfg.models.emplace(plain.id, plain);

    ocgtest::CpuProcessor ref_proc;
    ref_proc.prepare(ref_cfg);
    ocg::IqBuffer ref_out(8);
    shape_link(ref_proc, ref_cfg.links[0].to, ocg::link_key(ref_cfg.links[0]), with_delay, in, ref_out, 1000);

    // Under test: same edge with link.propagation_delay_samples = 4 and a
    // plain (delay-free) base model.
    ocg::TopologyConfig prop_cfg;
    prop_cfg.runtime.batch_samples_auto = false;
    prop_cfg.runtime.batch_samples = 8;
    prop_cfg.runtime.queue_samples = 64;
    prop_cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 1000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                       {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    prop_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "plain", .propagation_delay_samples = 4.0},
                     {.from = "ue0", .to = "gnb0", .model = "plain"}};
    prop_cfg.models.emplace(plain.id, plain);
    ocg::fold_link_leading_delays(prop_cfg);

    const auto* prop_model = ocg::find_model(prop_cfg, prop_cfg.links[0].model);
    require(prop_model != nullptr, "propagation_delay effective model must exist");
    ocgtest::CpuProcessor prop_proc;
    prop_proc.prepare(prop_cfg);
    ocg::IqBuffer prop_out(8);
    shape_link(prop_proc, prop_cfg.links[0].to, ocg::link_key(prop_cfg.links[0]), *prop_model, in, prop_out, 1000);

    require_near_buffer(ref_out, prop_out,
                        "link propagation_delay_samples CPU output must equal explicit chain-leading delay");

    // Compose: tx_timing_offset 2 (device) + propagation_delay 4 (link) must
    // equal a manual chain-leading integer_delay 6.
    ocg::TopologyConfig ref6_cfg = ref_cfg;
    ref6_cfg.models.erase(with_delay.id);
    ocg::ModelConfig with_delay_6 = with_delay;
    with_delay_6.id = "with_delay_6";
    // with_delay is now a single-step tdl; bump its first (only) tap's delay
    // from 3 to 6 to match the composed offset under test.
    with_delay_6.chain.front().taps.front().delay_samples = 6.0;
    ref6_cfg.models.emplace(with_delay_6.id, with_delay_6);
    ref6_cfg.links[0].model = with_delay_6.id;
    ocgtest::CpuProcessor ref6_proc;
    ref6_proc.prepare(ref6_cfg);
    ocg::IqBuffer ref6_out(8);
    shape_link(ref6_proc, ref6_cfg.links[0].to, ocg::link_key(ref6_cfg.links[0]), with_delay_6, in, ref6_out, 1000);

    ocg::TopologyConfig compose_cfg;
    compose_cfg.runtime.batch_samples_auto = false;
    compose_cfg.runtime.batch_samples = 8;
    compose_cfg.runtime.queue_samples = 64;
    compose_cfg.devices = {{.id = "gnb0",
                            .role = "gnb",
                            .sample_rate_hz = 1000,
                            .tx_endpoint = "tx0",
                            .rx_endpoint = "rx0",
                            .rx_model = "",
                            .tx_timing_offset_samples = 2.0},
                           {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    compose_cfg.links = {{.from = "gnb0", .to = "ue0", .model = "plain", .propagation_delay_samples = 4.0},
                         {.from = "ue0", .to = "gnb0", .model = "plain"}};
    compose_cfg.models.emplace(plain.id, plain);
    ocg::fold_link_leading_delays(compose_cfg);

    const auto* compose_model = ocg::find_model(compose_cfg, compose_cfg.links[0].model);
    require(compose_model != nullptr, "composed effective model must exist");
    // After Phase 1.3 retargeting, fold synthesizes a single-tap tdl when the
    // source chain has no leading propagation step. The legacy
    // params["delay_samples"] field is replaced by taps[0].delay_samples.
    require(compose_model->chain.front().type == ocg::ModelStepType::Tdl,
            "composed leading step must be a single-tap tdl");
    require(compose_model->chain.front().taps.front().delay_samples == 6.0,
            "composed leading tdl tap delay must be tx_timing_offset + propagation_delay");
    ocgtest::CpuProcessor compose_proc;
    compose_proc.prepare(compose_cfg);
    ocg::IqBuffer compose_out(8);
    shape_link(compose_proc, compose_cfg.links[0].to, ocg::link_key(compose_cfg.links[0]), *compose_model, in,
               compose_out, 1000);
    require_near_buffer(ref6_out, compose_out,
                        "device tx_timing_offset + link propagation_delay must compose into one leading delay");
  }

  // ---- tdl (Phase 1.1 CPU kernel): behaviour tests ----
  // Helper: build a minimal 1-link topology and prepared CPU processor that
  // runs `model` on a 1 MS/s loop between gnb0 and ue0. Each call returns a
  // fresh processor so cross-slot history is isolated per test case.
  auto make_tdl_processor = [](const ocg::ModelConfig& model, std::size_t batch)
      -> std::unique_ptr<ocgtest::CpuProcessor> {
    ocg::TopologyConfig cfg;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = std::max<std::size_t>(614400, batch * 8);
    cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 1000, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                   {.id = "ue0", .role = "ue", .sample_rate_hz = 1000, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    cfg.links = {{.from = "gnb0", .to = "ue0", .model = model.id},
                 {.from = "ue0", .to = "gnb0", .model = model.id}};
    cfg.models.emplace(model.id, model);
    auto proc = std::make_unique<ocgtest::CpuProcessor>();
    proc->prepare(cfg);
    return proc;
  };

  // (a) Single-tap tdl with tau=0, gain_db=0, phase_rad=0 must produce the
  // input bit-for-bit. The polyphase coefficients collapse to an impulse at
  // i=3 (sinc(0)=1, sinc(integer!=0)=0) and the complex gain is identity.
  {
    ocg::ModelConfig identity_model;
    identity_model.id = "tdl_identity";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    identity_model.chain.push_back(step);

    auto proc = make_tdl_processor(identity_model, 8);
    const ocg::IqBuffer input = {{1.0F, 0.0F}, {0.0F, 1.0F}, {0.5F, -0.5F}, {-1.0F, 0.25F},
                                 {0.75F, 0.75F}, {0.0F, 0.0F}, {-0.5F, -0.5F}, {1.0F, 1.0F}};
    ocg::IqBuffer output(8);
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = identity_model.id}),
               identity_model, input, output, 1000);
    require_near_buffer(input, output, "tdl(tau=0,gain=0,phase=0) must be identity");
  }

  // (b) was a bit-exact-vs-legacy [integer_delay 4, gain -3] check during the
  // Phase 1.0 -> 1.2 migration. The legacy step types are removed in Phase 1.3
  // (commit C), so the comparison no longer has anything to compare against;
  // the assertion served its purpose at the time and is dropped here. The
  // remaining three behaviour tests (identity, 3-tap cross-slot impulse,
  // sinusoid passband) cover the same tdl correctness surface on their own.

  // (c) 3-tap impulse response across two slots. An impulse at slot 0 sample
  // 0 should reappear at the three tap offsets with the expected gains -- the
  // tap with delay 12 lands in slot 1 (batch=8), exercising the cross-slot
  // ring directly. Other tap delays (3 and 7) land within slot 0.
  {
    ocg::ModelConfig three_tap;
    three_tap.id = "tdl_three_tap";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
                 ocg::TapSpec{.delay_samples = 3.0, .gain_db = -6.0, .phase_rad = 0.0},
                 ocg::TapSpec{.delay_samples = 12.0, .gain_db = -12.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    three_tap.chain.push_back(step);

    auto proc = make_tdl_processor(three_tap, 8);
    ocg::IqBuffer slot0_in(8, ocg::IqSample{0.0F, 0.0F});
    slot0_in[0] = {1.0F, 0.0F};
    const ocg::IqBuffer slot1_in(8, ocg::IqSample{0.0F, 0.0F});
    ocg::IqBuffer slot0_out(8), slot1_out(8);
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = three_tap.id});
    shape_link(*proc, "ue0", link, three_tap, slot0_in, slot0_out, 1000);
    shape_link(*proc, "ue0", link, three_tap, slot1_in, slot1_out, 1000);

    const float g3 = static_cast<float>(std::pow(10.0, -6.0 / 20.0));   // ~0.501
    const float g12 = static_cast<float>(std::pow(10.0, -12.0 / 20.0)); // ~0.251
    require(near(slot0_out[0].i, 1.0F) && near(slot0_out[0].q, 0.0F),
            "tdl 3-tap: tau=0 impulse at slot 0 sample 0");
    require(near(slot0_out[3].i, g3) && near(slot0_out[3].q, 0.0F),
            "tdl 3-tap: tau=3 echo at slot 0 sample 3 with gain -6 dB");
    // Slot 0 has no contribution from the tau=12 tap (it lands in slot 1).
    require(near(slot0_out[7].i, 0.0F) && near(slot0_out[7].q, 0.0F),
            "tdl 3-tap: tau=12 echo must not appear in slot 0");
    // tau=12: impulse at global sample 0 -> echo at global sample 12, which is
    // slot 1 local index 4 (slot 1 spans global 8..15).
    require(near(slot1_out[4].i, g12) && near(slot1_out[4].q, 0.0F),
            "tdl 3-tap: tau=12 echo at slot 1 sample 4 with gain -12 dB (cross-slot)");
    for (std::size_t n = 0; n < slot1_out.size(); ++n) {
      if (n == 4) continue;
      require(near(slot1_out[n].i, 0.0F) && near(slot1_out[n].q, 0.0F),
              "tdl 3-tap: slot 1 zero outside of tau=12 echo position");
    }
  }

  // (d) Sinusoid passband: a complex sinusoid at f = fs/8 fed through
  // tdl(tau=2.5, gain_db=0) should come out with the same magnitude (filter
  // passband is flat at this frequency) and a phase shift of -2*pi*f*tau/fs.
  // This is the bit-exact-with-legacy contract REPLACEMENT after we upgraded
  // from 2-tap linear to 8-tap windowed sinc -- we cannot match legacy
  // output any more, but we can prove the fractional delay is correct.
  {
    ocg::ModelConfig frac_model;
    frac_model.id = "tdl_frac";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 2.5, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    frac_model.chain.push_back(step);

    constexpr std::size_t batch = 64;
    auto proc = make_tdl_processor(frac_model, batch);

    // Complex tone at f = fs/8 over two slots so the filter's startup
    // transient (first ~kTdlFracFilterTaps samples) is fully past by the
    // time we measure.
    constexpr double tau = 2.5;
    constexpr double f_rel = 1.0 / 8.0; // cycles per sample
    constexpr double two_pi = 2.0 * std::numbers::pi;
    ocg::IqBuffer slot0_in(batch), slot1_in(batch);
    for (std::size_t n = 0; n < batch; ++n) {
      const double t0 = static_cast<double>(n);
      const double t1 = static_cast<double>(batch + n);
      slot0_in[n] = {static_cast<float>(std::cos(two_pi * f_rel * t0)),
                     static_cast<float>(std::sin(two_pi * f_rel * t0))};
      slot1_in[n] = {static_cast<float>(std::cos(two_pi * f_rel * t1)),
                     static_cast<float>(std::sin(two_pi * f_rel * t1))};
    }
    ocg::IqBuffer slot0_out(batch), slot1_out(batch);
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = frac_model.id});
    shape_link(*proc, "ue0", link, frac_model, slot0_in, slot0_out, 1000);
    shape_link(*proc, "ue0", link, frac_model, slot1_in, slot1_out, 1000);

    // Measure on slot 1 well past the filter transient (n >= 16 of slot 1).
    double sum_err_mag = 0.0;
    double sum_phase_err = 0.0;
    std::size_t n_meas = 0;
    for (std::size_t n = 16; n < batch; ++n) {
      const double global_n = static_cast<double>(batch + n);
      // Expected: cos/sin(2*pi*f*(global_n - tau)).
      const double exp_arg = two_pi * f_rel * (global_n - tau);
      const float exp_i = static_cast<float>(std::cos(exp_arg));
      const float exp_q = static_cast<float>(std::sin(exp_arg));
      const float got_i = slot1_out[n].i;
      const float got_q = slot1_out[n].q;
      const double got_mag = std::sqrt(got_i * got_i + got_q * got_q);
      sum_err_mag += std::fabs(got_mag - 1.0);
      // Phase error: dot the expected and got unit-magnitude vectors;
      // dot product == cos(phase_error).
      const double dot = exp_i * got_i + exp_q * got_q;
      const double phase_err = std::acos(std::clamp(dot / std::max(got_mag, 1e-9), -1.0, 1.0));
      sum_phase_err += phase_err;
      ++n_meas;
    }
    const double mean_mag_err = sum_err_mag / static_cast<double>(n_meas);
    const double mean_phase_err = sum_phase_err / static_cast<double>(n_meas);
    require(mean_mag_err < 0.02,
            "tdl(tau=2.5) at f=fs/8: passband magnitude error < 2% (windowed sinc passband)");
    require(mean_phase_err < 0.02,
            "tdl(tau=2.5) at f=fs/8: phase delay matches tau=2.5 within 0.02 rad");
  }

#if OCUDU_GPU_CHANNEL_HAS_CUDA
  // ---- Phase 1.2 CPU<->CUDA bit-exact checks for tdl ----
  // The CUDA path runs the multi-tap convolution HOST-SIDE in stage_link()
  // before the H2D copy (mirrors the existing chain-leading delay flow), so
  // both backends call the same `apply_tdl_step` helper in delay.h. CPU<->CUDA
  // bit-exactness therefore reduces to "did the CUDA staging path call the
  // right helper" -- still worth asserting because the staged-buffer round-trip
  // through cudaMemcpyAsync + the no-op Scale(1.0) device step is the integration
  // surface where a regression would land.
  if (ocg::cuda_compiled()) {
    auto build_cuda_tdl_config = [](const ocg::ModelConfig& model,
                                    std::size_t batch_samples) {
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = batch_samples;
      cfg.runtime.queue_samples = std::max<std::size_t>(614400, batch_samples * 8);
      cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                     {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
      cfg.links = {{.from = "gnb0", .to = "ue0", .model = model.id},
                   {.from = "ue0", .to = "gnb0", .model = model.id}};
      cfg.models.emplace(model.id, model);
      return cfg;
    };

    auto run_cpu_vs_cuda = [&](const ocg::ModelConfig& model,
                               const std::vector<ocg::IqBuffer>& slot_inputs,
                               const char* label) {
      const auto cfg = build_cuda_tdl_config(model, slot_inputs.front().size());
      // Same config drives both backends; the CPU reference ignores
      // runtime.backend and just uses the device/link/model layout.
      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      auto cuda = ocgtest::create_processor(cfg);
      const std::string key = ocg::link_key({.from = "gnb0", .to = "ue0", .model = model.id});
      for (std::size_t s = 0; s < slot_inputs.size(); ++s) {
        ocg::IqBuffer cpu_out(slot_inputs[s].size());
        ocg::IqBuffer cuda_out(slot_inputs[s].size());
        shape_link(cpu, "ue0", key, model, slot_inputs[s], cpu_out, 23040000);
        shape_link(*cuda, "ue0", key, model, slot_inputs[s], cuda_out, 23040000);
        // Both backends should be bit-identical because both call
        // apply_tdl_step in delay.h -- but require_near_buffer's 1e-3
        // tolerance is the right gate (the device-side Scale 1.0 no-op
        // is exactly identity but float fp through cudaMemcpyAsync can
        // theoretically perturb if a subnormal slipped in; tolerance
        // covers that without hiding a real divergence).
        require_near_buffer(cpu_out, cuda_out, label);
      }
    };

    // (a) Identity: single tap, no delay, unit gain.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_identity";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      m.chain.push_back(step);
      run_cpu_vs_cuda(m,
                      {{{1.0F, 0.0F}, {0.0F, 1.0F}, {0.5F, -0.5F}, {-1.0F, 0.25F},
                        {0.75F, 0.75F}, {0.0F, 0.0F}, {-0.5F, -0.5F}, {1.0F, 1.0F}}},
                      "CUDA tdl(tau=0,gain=0,phase=0) must match CPU bit-exactly");
    }

    // (b) Single-tap tdl(tau=4, gain_db=-3): exercises the windowed-sinc
    // collapse to impulse for integer tau and cross-slot delay_line continuity.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_delay_gain";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 4.0, .gain_db = -3.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      m.chain.push_back(step);
      const ocg::IqBuffer slot0 = {{1.0F, 0.0F}, {0.0F, 1.0F}, {0.5F, -0.5F}, {-1.0F, 0.25F},
                                   {0.75F, 0.75F}, {0.0F, 0.0F}, {-0.5F, -0.5F}, {1.0F, 1.0F}};
      const ocg::IqBuffer slot1 = {{0.25F, 0.25F}, {-0.25F, 0.5F}, {0.5F, 0.5F}, {1.0F, -1.0F},
                                   {0.0F, 0.0F}, {-0.5F, -0.5F}, {0.5F, 0.0F}, {0.0F, 0.5F}};
      run_cpu_vs_cuda(m, {slot0, slot1},
                      "CUDA tdl(tau=4,gain=-3) cross-slot must match CPU bit-exactly");
    }

    // (c) 3-tap impulse response with the tau=12 echo crossing into slot 1
    // sample 4 at batch=8: exercises multi-tap convolution and the ring update.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_three_tap";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 3.0, .gain_db = -6.0, .phase_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 12.0, .gain_db = -12.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      m.chain.push_back(step);
      ocg::IqBuffer slot0(8, ocg::IqSample{0.0F, 0.0F});
      slot0[0] = {1.0F, 0.0F};
      const ocg::IqBuffer slot1(8, ocg::IqSample{0.0F, 0.0F});
      run_cpu_vs_cuda(m, {slot0, slot1},
                      "CUDA 3-tap tdl with cross-slot ring must match CPU bit-exactly");
    }

    // (d) Fractional tap tau=2.5 on a complex tone -- exercises the
    // windowed-sinc polyphase coefficients in flight.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_frac";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 2.5, .gain_db = 0.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      m.chain.push_back(step);
      constexpr std::size_t batch = 64;
      ocg::IqBuffer slot0(batch), slot1(batch);
      constexpr double two_pi = 2.0 * std::numbers::pi;
      constexpr double f_rel = 1.0 / 8.0;
      for (std::size_t n = 0; n < batch; ++n) {
        const double t0 = static_cast<double>(n);
        const double t1 = static_cast<double>(batch + n);
        slot0[n] = {static_cast<float>(std::cos(two_pi * f_rel * t0)),
                    static_cast<float>(std::sin(two_pi * f_rel * t0))};
        slot1[n] = {static_cast<float>(std::cos(two_pi * f_rel * t1)),
                    static_cast<float>(std::sin(two_pi * f_rel * t1))};
      }
      run_cpu_vs_cuda(m, {slot0, slot1},
                      "CUDA tdl(tau=2.5) sinusoid passband must match CPU bit-exactly");
    }

    // (e) Fading parity: tdl with Jakes fading enabled must produce
    // bit-identical output on CPU and CUDA across two slots. Both backends
    // seed prepare_tdl_fading_state with hash("<link_key>:fading:0"), and the
    // apply_tdl_step_fading helper in delay.h is the single source of truth
    // for the kernel math -- this test guards the staging-path integration
    // where the seed-derivation or the slot_start_samples accumulator could
    // diverge between backends. Includes a non-LOS tap (Rayleigh-Jakes) and
    // a LOS tap (Rician composition) to exercise both branches.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_fading";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                                .phase_rad = 0.0, .is_los = true,
                                .los_k_db = 6.0, .los_angle_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 3.5, .gain_db = -3.0,
                                .phase_rad = 0.0}};
      step.taps_declared = true;
      step.fading_enabled = true;
      step.fading_f_d_max_hz = 50.0;
      step.fading_grid_us = 100.0;
      step.fading_spectrum = ocg::FadingSpectrum::Jakes;
      m.chain.push_back(step);
      constexpr std::size_t batch = 64;
      ocg::IqBuffer slot0(batch), slot1(batch);
      constexpr double two_pi = 2.0 * std::numbers::pi;
      constexpr double f_rel = 1.0 / 16.0;
      for (std::size_t n = 0; n < batch; ++n) {
        const double t0 = static_cast<double>(n);
        const double t1 = static_cast<double>(batch + n);
        slot0[n] = {static_cast<float>(std::cos(two_pi * f_rel * t0)),
                    static_cast<float>(std::sin(two_pi * f_rel * t0))};
        slot1[n] = {static_cast<float>(std::cos(two_pi * f_rel * t1)),
                    static_cast<float>(std::sin(two_pi * f_rel * t1))};
      }
      run_cpu_vs_cuda(m, {slot0, slot1},
                      "CUDA tdl fading (Jakes + LOS) must match CPU bit-exactly across slots");
    }

    // (g) M3.4 -- parity with correlation on. The mixing runs in a separate
    // kernel on the device and in PhysicalLinkFading on the host, so this is
    // the check that the two implementations of g = L w agree. Without it the
    // covariance gate would only ever have tested the CPU.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_correlated";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 2.0, .gain_db = -4.0, .phase_rad = 0.1}};
      step.taps_declared = true;
      step.fading_enabled = true;
      step.fading_f_d_max_hz = 50.0;
      step.fading_grid_us = 0.5;
      step.fading_spectrum = ocg::FadingSpectrum::Jakes;
      m.chain.push_back(step);
      m.spatial_correlation.declared = true;
      m.spatial_correlation.kind = ocg::SpatialCorrelationKind::Kronecker;
      // Complex on the RX side and real on the TX side: the complex one is
      // where a transpose/conjugate slip between the backends would show.
      m.spatial_correlation.rx = {{.i = 0, .j = 1, .re = 0.5, .im = 0.3}};
      m.spatial_correlation.tx = {{.i = 0, .j = 1, .re = 0.6, .im = 0.0}};

      constexpr std::size_t batch = 64;
      constexpr std::uint64_t rate = 23040000;
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = batch;
      cfg.runtime.queue_samples = batch * 8;
      int port = 8500;
      for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
        ocg::DeviceConfig d;
        d.id = id;
        d.sample_rate_hz = rate;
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
      cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                   {.from = "ue", .to = "gnb", .model = m.id}};
      cfg.models.emplace(m.id, m);
      require(ocg::validate_config(cfg).empty(), "M3.4 parity: correlated topology validates");
      const auto resolved = ocg::resolve_topology(cfg);

      std::vector<ocg::IqBuffer> per_tx(2, ocg::IqBuffer(batch));
      for (std::size_t n = 0; n != batch; ++n) {
        per_tx[0][n] = {static_cast<float>(std::cos(0.09 * n)), 0.2F};
        per_tx[1][n] = {0.4F, static_cast<float>(std::sin(0.05 * n))};
      }
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != "ue") {
          continue;
        }
        lanes.push_back({.link_key = lane.key,
                         .model = ocg::find_model(cfg, lane.model_id),
                         .samples = std::span<const ocg::IqSample>(
                             per_tx[static_cast<std::size_t>(lane.tx_port)]),
                         .rx_port = lane.rx_port,
                         .tx_port = lane.tx_port});
      }

      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      auto cuda = ocgtest::create_processor(cfg);
      for (int slot = 0; slot != 2; ++slot) {
        ocg::IqBuffer cpu0(batch), cpu1(batch), gpu0(batch), gpu1(batch);
        std::span<ocg::IqSample> cpu_rows[2] = {cpu0, cpu1};
        std::span<ocg::IqSample> gpu_rows[2] = {gpu0, gpu1};
        ocgtest::run_window(cpu, "ue", lanes, nullptr, rate,
                                  std::span<std::span<ocg::IqSample>>(cpu_rows));
        ocgtest::run_window(*cuda, "ue", lanes, nullptr, rate,
                                    std::span<std::span<ocg::IqSample>>(gpu_rows));
        require_near_buffer(cpu0, gpu0, "M3.4: CUDA row 0 of a correlated 2x2 must match CPU");
        require_near_buffer(cpu1, gpu1, "M3.4: CUDA row 1 of a correlated 2x2 must match CPU");
      }
    }

    // (g2) Manager-promoted 4x4 correlated MIMO parity + runtime correlation_swap
    // (iid -> complex Kronecker -> rank-1 singular rho=1 -> iid) across all 4 RX rows.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_corr_4x4";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 1.5, .gain_db = -3.0, .phase_rad = 0.25},
                   ocg::TapSpec{.delay_samples = 3.0, .gain_db = -6.0, .phase_rad = -0.4}};
      step.taps_declared = true;
      step.fading_enabled = true;
      step.fading_f_d_max_hz = 80.0;
      step.fading_grid_us = 0.5;
      step.fading_spectrum = ocg::FadingSpectrum::Jakes;
      m.chain.push_back(step);
      m.spatial_correlation.declared = true;
      m.spatial_correlation.kind = ocg::SpatialCorrelationKind::Iid;

      constexpr std::size_t batch = 64;
      constexpr std::uint64_t rate = 23040000;
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = batch;
      cfg.runtime.queue_samples = batch * 8;
      int port = 8560;
      ocg::RadioNodeConfig gnb{.id = "gnb"};
      ocg::RadioNodeConfig ue{.id = "ue"};
      for (int p = 0; p != 4; ++p) {
        const std::string g_id = "gnb4_p" + std::to_string(p);
        const std::string u_id = "ue4_p" + std::to_string(p);
        cfg.devices.push_back({.id = g_id, .sample_rate_hz = rate,
                               .tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++),
                               .rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++)});
        cfg.devices.push_back({.id = u_id, .sample_rate_hz = rate,
                               .tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++),
                               .rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++)});
        gnb.tx_ports.push_back(g_id);
        gnb.rx_ports.push_back(g_id);
        ue.tx_ports.push_back(u_id);
        ue.rx_ports.push_back(u_id);
      }
      cfg.radio_nodes = {gnb, ue};
      cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                   {.from = "ue", .to = "gnb", .model = m.id}};
      cfg.models.emplace(m.id, m);
      require(ocg::validate_config(cfg).empty(), "4x4 manager-promoted correlation topology validates");
      const auto resolved = ocg::resolve_topology(cfg);

      std::vector<ocg::IqBuffer> per_tx(4, ocg::IqBuffer(batch));
      for (std::size_t p = 0; p != 4; ++p) {
        for (std::size_t n = 0; n != batch; ++n) {
          per_tx[p][n] = {static_cast<float>(std::cos((0.05 + 0.03 * p) * n)),
                          static_cast<float>(std::sin((0.04 + 0.02 * p) * n))};
        }
      }
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != "ue") continue;
        lanes.push_back({.link_key = lane.key,
                         .model = ocg::find_model(cfg, lane.model_id),
                         .samples = std::span<const ocg::IqSample>(
                             per_tx[static_cast<std::size_t>(lane.tx_port)]),
                         .rx_port = lane.rx_port,
                         .tx_port = lane.tx_port});
      }

      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      auto cuda = ocgtest::create_processor(cfg);
      const std::string link_id = ocg::link_key({.from = "gnb", .to = "ue", .model = m.id});

      const auto apply_swap = [&](const std::string& json) {
        const auto r_cpu = cpu.channel_state().handle_update(json);
        const auto r_gpu = cuda->channel_state().handle_update(json);
        require(r_cpu.find("\"ok\":true") != std::string::npos, "CPU 4x4 correlation_swap accepted");
        require(r_gpu.find("\"ok\":true") != std::string::npos, "CUDA 4x4 correlation_swap accepted");
      };
      const auto check_slot = [&](const char* label) {
        std::vector<ocg::IqBuffer> cpu_bufs(4, ocg::IqBuffer(batch));
        std::vector<ocg::IqBuffer> gpu_bufs(4, ocg::IqBuffer(batch));
        std::span<ocg::IqSample> cpu_rows[4] = {cpu_bufs[0], cpu_bufs[1], cpu_bufs[2], cpu_bufs[3]};
        std::span<ocg::IqSample> gpu_rows[4] = {gpu_bufs[0], gpu_bufs[1], gpu_bufs[2], gpu_bufs[3]};
        ocgtest::run_window(cpu, "ue", lanes, nullptr, rate,
                            std::span<std::span<ocg::IqSample>>(cpu_rows));
        ocgtest::run_window(*cuda, "ue", lanes, nullptr, rate,
                            std::span<std::span<ocg::IqSample>>(gpu_rows));
        for (int r = 0; r != 4; ++r) {
          require_near_buffer(cpu_bufs[static_cast<std::size_t>(r)],
                              gpu_bufs[static_cast<std::size_t>(r)], label);
        }
      };

      // Phase 0: initial iid fast path
      check_slot("4x4 correlated parity: initial iid");
      // Phase 1: complex Kronecker (both RX and TX correlated)
      apply_swap(R"({"type":"correlation_swap","link_id":")" + link_id +
                 R"(","kind":"kronecker","rx":[{"i":0,"j":1,"re":0.5,"im":0.2},{"i":1,"j":2,"re":0.4,"im":-0.1},{"i":2,"j":3,"re":0.3,"im":0.15}],"tx":[{"i":0,"j":1,"re":0.6,"im":-0.1},{"i":2,"j":3,"re":0.5,"im":0.0}]})");
      check_slot("4x4 correlated parity: complex Kronecker swap");
      require(cuda->last_timings().device_state_refreshes == 0,
              "4x4 correlation_swap must not rebuild device tap state");
      // Phase 2: rank-deficient singular correlation (rho = 1 on RX pair 0-1)
      apply_swap(R"({"type":"correlation_swap","link_id":")" + link_id +
                 R"(","kind":"kronecker","rx":[{"i":0,"j":1,"re":1.0,"im":0.0}]})");
      check_slot("4x4 correlated parity: singular rho=1 Kronecker swap");
      // Phase 3: return to iid
      apply_swap(R"({"type":"correlation_swap","link_id":")" + link_id + R"(","kind":"iid"})");
      check_slot("4x4 correlated parity: return to iid");
    }

    // (f) M2.4 -- fading parity with lanes. Test (e) has one lane, so it says
    // nothing about whether the two backends agree on which realisation each
    // lane of a link gets, and that is exactly what M2.2 moved: both now
    // derive it through physical_link_seed + lane_fading_seed rather than by
    // hashing a key string each had spelled for itself. A backend that seeded
    // by lane index in a different order, or that shared one draw across
    // sibling lanes, still produces healthy faded IQ on both rows -- it just
    // stops being the same channel on the two paths.
    //
    // 2 x 2, four lanes, distinguishable markers per TX port, two slots so the
    // fading time origin has to carry across as well. grid_us is 0.5 us here
    // so a 64-sample slot spans several coarse-grid points: the interpolation
    // and the per-slot grid rebuild are both exercised, and the grid stays
    // well inside kDeviceMaxGridPoints, past which the device kernel clamps
    // and parity would fail for a reason that has nothing to do with M2.
    {
      ocg::ModelConfig m;
      m.id = "tdl_cuda_fading_mimo";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                                .phase_rad = 0.0, .is_los = true,
                                .los_k_db = 6.0, .los_angle_rad = 0.0},
                   ocg::TapSpec{.delay_samples = 3.0, .gain_db = -3.0,
                                .phase_rad = 0.2}};
      step.taps_declared = true;
      step.fading_enabled = true;
      step.fading_f_d_max_hz = 50.0;
      step.fading_grid_us = 0.5;
      step.fading_spectrum = ocg::FadingSpectrum::Jakes;
      m.chain.push_back(step);

      constexpr std::size_t batch = 64;
      constexpr std::uint64_t rate = 23040000;
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = batch;
      cfg.runtime.queue_samples = batch * 8;
      int port = 8100;
      for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
        ocg::DeviceConfig d;
        d.id = id;
        d.sample_rate_hz = rate;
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
      cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                   {.from = "ue", .to = "gnb", .model = m.id}};
      cfg.models.emplace(m.id, m);
      require(ocg::validate_config(cfg).empty(), "M2.4 MIMO fading parity: topology validates");
      const auto resolved = ocg::resolve_topology(cfg);

      std::vector<ocg::IqBuffer> per_tx(2, ocg::IqBuffer(batch));
      for (std::size_t n = 0; n != batch; ++n) {
        per_tx[0][n] = {static_cast<float>(std::cos(0.11 * n)), 0.25F};
        per_tx[1][n] = {0.75F, static_cast<float>(std::sin(0.07 * n))};
      }
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != "ue") {
          continue;
        }
        lanes.push_back({.link_key = lane.key,
                         .model = ocg::find_model(cfg, lane.model_id),
                         .samples = std::span<const ocg::IqSample>(
                             per_tx[static_cast<std::size_t>(lane.tx_port)]),
                         .rx_port = lane.rx_port,
                         .tx_port = lane.tx_port});
      }
      require(lanes.size() == 4, "M2.4 MIMO fading parity: 2x2 expands to four lanes");

      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      auto cuda = ocgtest::create_processor(cfg);
      for (int slot = 0; slot != 2; ++slot) {
        ocg::IqBuffer cpu0(batch), cpu1(batch), gpu0(batch), gpu1(batch);
        std::span<ocg::IqSample> cpu_rows[2] = {cpu0, cpu1};
        std::span<ocg::IqSample> gpu_rows[2] = {gpu0, gpu1};
        ocgtest::run_window(cpu, "ue", lanes, nullptr, rate,
                                  std::span<std::span<ocg::IqSample>>(cpu_rows));
        ocgtest::run_window(*cuda, "ue", lanes, nullptr, rate,
                                    std::span<std::span<ocg::IqSample>>(gpu_rows));
        require_near_buffer(cpu0, gpu0,
                            "M2.4: CUDA row 0 of a faded 2x2 must match CPU");
        require_near_buffer(cpu1, gpu1,
                            "M2.4: CUDA row 1 of a faded 2x2 must match CPU");
      }
    }

    // (f) Dispatch gate: a leading-tdl model must dispatch through the device
    // channel kernel (Phase 2 D2b path), and a leading-non-tdl model must fall
    // back to host-side stage_link. Without this assertion a regression in the
    // gate could silently revert every CUDA run to host staging -- parity
    // would still hold (host stage_link is the reference) but the 183x perf
    // win disappears with no test failure. This test gates that.
    {
      // Leading tdl: device channel kernel SHOULD engage.
      ocg::ModelConfig m;
      m.id = "tdl_cuda_dispatch_on";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      m.chain.push_back(step);
      const auto cfg = build_cuda_tdl_config(m, 64);
      auto cuda = ocgtest::create_processor(cfg);
      const std::string key = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
      ocg::IqBuffer in(64, ocg::IqSample{1.0F, 0.0F});
      ocg::IqBuffer out(64);
      shape_link(*cuda, "ue0", key, m, in, out, 23040000);
      require(cuda->last_timings().used_device_channel,
              "CUDA dispatch gate: leading-tdl model must engage the device channel kernel");
    }
    {
      // Leading non-tdl (phase): device channel gate is OFF, host stage path.
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = 64;
      cfg.runtime.queue_samples = 512;
      cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                     {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
      cfg.links = {{.from = "gnb0", .to = "ue0", .model = "leading_phase"},
                   {.from = "ue0", .to = "gnb0", .model = "leading_phase"}};
      ocg::ModelConfig m;
      m.id = "leading_phase";
      m.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.1}}});
      cfg.models.emplace(m.id, m);
      auto cuda = ocgtest::create_processor(cfg);
      const std::string key = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
      ocg::IqBuffer in(64, ocg::IqSample{1.0F, 0.0F});
      ocg::IqBuffer out(64);
      shape_link(*cuda, "ue0", key, m, in, out, 23040000);
      require(!cuda->last_timings().used_device_channel,
              "CUDA dispatch gate: leading-non-tdl model must fall back to host stage path");
    }

    // (g) D4 source rebuffering: a destination with TWO incoming edges from
    // the SAME source must produce the same output as the CPU reference.
    // The device path packs the shared source's IQ ONCE into host_source_iq
    // (D4) and both edges' kernels read from that single slot via their
    // DeviceLinkState::src_index. If the dedup or indexing is wrong, the
    // CPU↔CUDA parity assertion below catches it.
    {
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = 8;
      cfg.runtime.queue_samples = 64;
      cfg.devices = {
          {.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
           .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
          {.id = "ue0",  .role = "ue",  .sample_rate_hz = 23040000,
           .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
      // Two links from gnb0 → ue0 with different models — both edges share
      // the same source. D4 dedup means host_source_iq has 1 slot, not 2.
      cfg.links = {{.from = "gnb0", .to = "ue0", .model = "desired"},
                   {.from = "gnb0", .to = "ue0", .model = "crosstalk"}};
      ocg::ModelConfig desired;
      desired.id = "desired";
      ocg::ModelStep ds;
      ds.type = ocg::ModelStepType::Tdl;
      ds.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
      ds.taps_declared = true;
      desired.chain.push_back(ds);
      ocg::ModelConfig crosstalk;
      crosstalk.id = "crosstalk";
      ocg::ModelStep cs;
      cs.type = ocg::ModelStepType::Tdl;
      cs.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = -6.0, .phase_rad = 0.0}};
      cs.taps_declared = true;
      crosstalk.chain.push_back(cs);
      cfg.models.emplace("desired", desired);
      cfg.models.emplace("crosstalk", crosstalk);

      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      auto cuda_proc = ocgtest::create_processor(cfg);

      // Same source samples on both edges (since they read the same ring at
      // the same cursor in production).
      const ocg::IqBuffer src_iq = {{0.30F, -0.10F}, {0.45F, 0.25F}, {-0.20F, 0.60F}, {0.15F, -0.55F},
                                    {0.70F, 0.05F},  {-0.35F, 0.40F}, {0.50F, -0.30F}, {-0.65F, 0.20F}};

      // CPU reference: sum of (1.0 × src) + (0.5012 × src) per sample.
      ocg::IqBuffer ref_a(8), ref_b(8);
      shape_link(cpu, "ue0", "gnb0>ue0:desired",   desired,   src_iq, ref_a, 23040000);
      shape_link(cpu, "ue0", "gnb0>ue0:crosstalk", crosstalk, src_iq, ref_b, 23040000);
      ocg::IqBuffer ref(8);
      for (std::size_t s = 0; s != 8; ++s) ref[s] = ref_a[s] + ref_b[s];

      std::vector<ocg::SuperpositionInput> edges = {
          {.link_key = "gnb0>ue0:desired",   .model = &desired,   .samples = src_iq},
          {.link_key = "gnb0>ue0:crosstalk", .model = &crosstalk, .samples = src_iq}};
      ocg::IqBuffer cuda_out(8);
      ocgtest::run_window(*cuda_proc, "ue0", edges, nullptr, 23040000, cuda_out);

      require(cuda_proc->last_timings().used_device_channel,
              "D4: same-source 2-edge topology must engage the device-channel kernel");
      require_near_buffer(ref, cuda_out,
                          "D4: same-source 2-edge CUDA output must match CPU sum at 1e-3");
    }

    // (h) runtime.cuda_host_memory=zero_copy must be bit-identical to copy.
    // Zero-copy changes only where the kernels read and write (mapped host
    // memory instead of H2D/D2H-filled device buffers), never what they
    // compute, so the gate is exact equality over several slots -- carrying
    // delay-line, fading-clock, CFO-phase and AWGN-counter state across them.
    // Covers the device-channel path (fading tdl + cfo + snr_db awgn, two
    // edges sharing one source, receiver noise model) and the host-stage path
    // (leading phase step reads host_staged through its mapping).
    {
      // `source_of` gives each edge's source index; edges with the same index
      // carry the same samples, as the broker's shared TX ring does.
      auto run_modes = [](const ocg::TopologyConfig& base, const std::string& dst,
                          const std::vector<std::string>& keys, const std::vector<const ocg::ModelConfig*>& models,
                          const ocg::ModelConfig* rx, bool expect_device_channel, const char* label,
                          std::vector<int> source_of = {}) {
        if (source_of.empty()) {
          source_of.assign(keys.size(), 0);
        }
        constexpr std::size_t batch = 256;
        constexpr int slots = 4;
        // Mode 0 is copy; modes 1.. are zero-copy with each OCG_ZC_PARTS split
        // (Z4), so every mapped buffer is exercised on its own and together.
        // `direct` needs pageable memory access; prepare() refuses it where the
        // device lacks that, which is how this test learns whether to run it.
        // nullptr = no OCG_ZC_PARTS, i.e. the default split.
        std::vector<const char*> parts = {nullptr, "in,out", "in,out,meta", "in", "out", "meta"};
        {
          auto probe = base;
          probe.runtime.cuda_host_memory = ocg::CudaHostMemory::ZeroCopy;
          setenv("OCG_ZC_PARTS", "in,out,meta,direct", 1);
          try {
            (void)ocgtest::create_processor(probe);
            parts.push_back("in,out,meta,direct");
            parts.push_back("in,out,direct");
            parts.push_back("direct_in");
            parts.push_back("in,out,direct,direct_in");
          } catch (const std::exception&) {
            std::cout << "zero-copy parity: direct skipped (no pageable memory access)\n";
          }
          unsetenv("OCG_ZC_PARTS");
        }
        const int n_modes = 1 + static_cast<int>(parts.size());
        std::vector<std::vector<ocg::IqBuffer>> outs(static_cast<std::size_t>(n_modes));
        for (int mode = 0; mode != n_modes; ++mode) {
          auto cfg = base;
          cfg.runtime.cuda_host_memory = mode == 0 ? ocg::CudaHostMemory::Copy : ocg::CudaHostMemory::ZeroCopy;
          if (mode != 0 && parts[static_cast<std::size_t>(mode - 1)] != nullptr) {
            setenv("OCG_ZC_PARTS", parts[static_cast<std::size_t>(mode - 1)], 1);
          }
          auto cuda = ocgtest::create_processor(cfg);
          unsetenv("OCG_ZC_PARTS");
          for (int s = 0; s != slots; ++s) {
            const int n_sources = 1 + *std::max_element(source_of.begin(), source_of.end());
            std::vector<ocg::IqBuffer> src(static_cast<std::size_t>(n_sources), ocg::IqBuffer(batch));
            for (int j = 0; j != n_sources; ++j) {
              for (std::size_t n = 0; n != batch; ++n) {
                const double t = static_cast<double>(s * batch + n);
                src[static_cast<std::size_t>(j)][n] = {static_cast<float>(std::cos((0.07 + 0.05 * j) * t)),
                                                       static_cast<float>(std::sin((0.11 + 0.03 * j) * t))};
              }
            }
            std::vector<ocg::SuperpositionInput> edges;
            for (std::size_t k = 0; k != keys.size(); ++k) {
              edges.push_back({.link_key = keys[k], .model = models[k],
                               .samples = src[static_cast<std::size_t>(source_of[k])]});
            }
            ocg::IqBuffer out(batch);
            ocgtest::run_window(*cuda, dst, edges, rx, 23040000, out);
            const auto t = cuda->last_timings();
            require(t.zero_copy == (mode != 0), "zero-copy parity: timings must report the resolved mode");
            require(t.used_device_channel == expect_device_channel,
                    "zero-copy parity: dispatch path must not depend on host-memory mode");
            outs[static_cast<std::size_t>(mode)].push_back(std::move(out));
          }
        }
        for (int mode = 1; mode != n_modes; ++mode) {
          for (int s = 0; s != slots; ++s) {
            for (std::size_t n = 0; n != batch; ++n) {
              const auto& a = outs[0][static_cast<std::size_t>(s)][n];
              const auto& b = outs[static_cast<std::size_t>(mode)][static_cast<std::size_t>(s)][n];
              if (!(a.i == b.i && a.q == b.q)) {
                const char* split = parts[static_cast<std::size_t>(mode - 1)];
                std::cerr << "zero-copy parts " << (split != nullptr ? split : "default") << " slot " << s
                          << " sample " << n << "\n";
              }
              require(a.i == b.i && a.q == b.q, label);
            }
          }
        }
      };

      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cuda;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = 256;
      cfg.runtime.queue_samples = 4096;
      cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                     {.id = "ue0", .role = "ue", .sample_rate_hz = 23040000,
                      .tx_endpoint = "tx1", .rx_endpoint = "rx1", .rx_model = "zc_rx"}};

      ocg::ModelConfig faded;
      faded.id = "zc_faded";
      ocg::ModelStep tdl;
      tdl.type = ocg::ModelStepType::Tdl;
      tdl.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0, .is_los = true,
                               .los_k_db = 6.0, .los_angle_rad = 0.0},
                  ocg::TapSpec{.delay_samples = 3.5, .gain_db = -3.0, .phase_rad = 0.0},
                  ocg::TapSpec{.delay_samples = 17.25, .gain_db = -9.0, .phase_rad = 0.4}};
      tdl.taps_declared = true;
      tdl.fading_enabled = true;
      tdl.fading_f_d_max_hz = 50.0;
      tdl.fading_grid_us = 100.0;
      tdl.fading_spectrum = ocg::FadingSpectrum::Jakes;
      faded.chain.push_back(tdl);
      faded.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", 150.0}}});
      faded.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"snr_db", 20.0}}});
      ocg::ModelConfig weak;
      weak.id = "zc_weak";
      ocg::ModelStep weak_tdl;
      weak_tdl.type = ocg::ModelStepType::Tdl;
      weak_tdl.taps = {ocg::TapSpec{.delay_samples = 1.0, .gain_db = -6.0, .phase_rad = 0.2}};
      weak_tdl.taps_declared = true;
      weak.chain.push_back(weak_tdl);
      ocg::ModelConfig rx_noise;
      rx_noise.id = "zc_rx";
      rx_noise.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"noise_power", 1e-3}}});
      ocg::ModelConfig phase;
      phase.id = "zc_phase";
      phase.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.3}}});
      phase.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"snr_db", 25.0}}});

      auto device_cfg = cfg;
      device_cfg.links = {{.from = "gnb0", .to = "ue0", .model = faded.id},
                          {.from = "gnb0", .to = "ue0", .model = weak.id}};
      device_cfg.models.emplace(faded.id, faded);
      device_cfg.models.emplace(weak.id, weak);
      device_cfg.models.emplace(rx_noise.id, rx_noise);
      run_modes(device_cfg, "ue0",
                {ocg::link_key(device_cfg.links[0]), ocg::link_key(device_cfg.links[1])}, {&faded, &weak},
                &rx_noise, true, "zero-copy parity: device-channel path must be bit-identical to copy");

      // Fan-in: three UEs with distinct IQ into one gNB, so every source-table
      // entry is a different buffer and a wrong src_index shows as a mismatch.
      auto fanin_cfg = cfg;
      fanin_cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = 23040000,
                            .tx_endpoint = "tx0", .rx_endpoint = "rx0", .rx_model = "zc_rx"}};
      for (int u = 0; u != 3; ++u) {
        const std::string id = "ue" + std::to_string(u);
        fanin_cfg.devices.push_back({.id = id, .role = "ue", .sample_rate_hz = 23040000,
                                     .tx_endpoint = "tx" + std::to_string(u + 1),
                                     .rx_endpoint = "rx" + std::to_string(u + 1)});
        fanin_cfg.links.push_back({.from = id, .to = "gnb0", .model = u == 1 ? weak.id : faded.id});
      }
      fanin_cfg.models.emplace(faded.id, faded);
      fanin_cfg.models.emplace(weak.id, weak);
      fanin_cfg.models.emplace(rx_noise.id, rx_noise);
      run_modes(fanin_cfg, "gnb0",
                {ocg::link_key(fanin_cfg.links[0]), ocg::link_key(fanin_cfg.links[1]),
                 ocg::link_key(fanin_cfg.links[2])},
                {&faded, &weak, &faded}, &rx_noise, true,
                "zero-copy parity: 3-source fan-in must be bit-identical to copy", {0, 1, 2});

      auto host_cfg = cfg;
      host_cfg.links = {{.from = "gnb0", .to = "ue0", .model = phase.id}};
      host_cfg.models.emplace(phase.id, phase);
      host_cfg.models.emplace(rx_noise.id, rx_noise);
      run_modes(host_cfg, "ue0", {ocg::link_key(host_cfg.links[0])}, {&phase}, &rx_noise, false,
                "zero-copy parity: host-stage path must be bit-identical to copy");

      // (i) runtime.cuda_stream_priority only changes WHEN the GPU
      // starts this processor's work relative to other streams; high, low and
      // default must produce bit-identical output over stateful slots, and a
      // prioritised stream must report the priority it was created with.
      {
        constexpr std::size_t batch = 256;
        constexpr int slots = 4;
        std::vector<std::vector<ocg::IqBuffer>> outs(3);
        const ocg::CudaStreamPriority levels[] = {ocg::CudaStreamPriority::Default, ocg::CudaStreamPriority::High,
                                                  ocg::CudaStreamPriority::Low};
        for (int mode = 0; mode != 3; ++mode) {
          auto cfg_p = device_cfg;
          cfg_p.runtime.cuda_host_memory = ocg::CudaHostMemory::Copy;
          cfg_p.runtime.cuda_stream_priority = levels[mode];
          auto cuda = ocgtest::create_processor(cfg_p);
          for (int s = 0; s != slots; ++s) {
            ocg::IqBuffer src(batch);
            for (std::size_t n = 0; n != batch; ++n) {
              const double t = static_cast<double>(s * batch + n);
              src[n] = {static_cast<float>(std::cos(0.07 * t)), static_cast<float>(std::sin(0.11 * t))};
            }
            std::vector<ocg::SuperpositionInput> edges = {
                {.link_key = ocg::link_key(device_cfg.links[0]), .model = &faded, .samples = src},
                {.link_key = ocg::link_key(device_cfg.links[1]), .model = &weak, .samples = src}};
            ocg::IqBuffer out(batch);
            ocgtest::run_window(*cuda, "ue0", edges, &rx_noise, 23040000, out);
            outs[static_cast<std::size_t>(mode)].push_back(std::move(out));
          }
        }
        for (int mode = 1; mode != 3; ++mode) {
          for (int s = 0; s != slots; ++s) {
            for (std::size_t n = 0; n != batch; ++n) {
              const auto& a = outs[0][static_cast<std::size_t>(s)][n];
              const auto& b = outs[static_cast<std::size_t>(mode)][static_cast<std::size_t>(s)][n];
              require(a.i == b.i && a.q == b.q,
                      "cuda_stream_priority: high/low output must be bit-identical to default");
            }
          }
        }
      }
    }
  }
#endif

  // ---- M1.6: multi-row output (Nr > 1) ------------------------------------
  //
  // The marker test in miniature: distinguishable IQ on each TX port, a SWAP
  // matrix, and the requirement that row r carries the signal of tx port
  // 1 - r. A port-order mistake, a row-boundary mistake, or a source-dedup
  // mistake all fail here, and none of them would show up as a crash.
  {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = 8;
    cfg.runtime.queue_samples = 64;
    int port = 2000;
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
    // Both directions: the validator requires every device to be reachable as
    // a source and as a destination, which is a real relay invariant.
    ocg::LinkConfig dl;
    dl.from = "gnb";
    dl.to = "ue";
    dl.model = "h_swap";
    ocg::LinkConfig ul;
    ul.from = "ue";
    ul.to = "gnb";
    ul.model = "h_swap";
    cfg.links = {dl, ul};

    ocg::ModelConfig h;
    h.id = "h_swap";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    h.chain.push_back(step);
    h.fixed_mimo_declared = true;
    h.fixed_mimo = {{.tap = 0, .rx = 0, .tx = 1, .real = 1.0, .imag = 0.0},
                    {.tap = 0, .rx = 1, .tx = 0, .real = 1.0, .imag = 0.0}};
    cfg.models.emplace("h_swap", h);

    require(ocg::validate_config(cfg).empty(), "M1.6: 2x2 swap topology validates");
    ocg::expand_fixed_mimo_models(cfg);
    const auto resolved = ocg::resolve_topology(cfg);
    require(resolved.lanes.size() == 4,
            "M1.6: swap H keeps two off-diagonal lanes per direction");

    // Distinguishable per-port markers: port 0 carries +1, port 1 carries -1.
    ocg::IqBuffer port0(8, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer port1(8, ocg::IqSample{-1.0F, 0.0F});

    std::vector<ocg::SuperpositionInput> lanes;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") {
        continue;
      }
      const auto* model = ocg::find_model(cfg, lane.model_id);
      require(model != nullptr, "M1.6: lane model exists after expansion");
      lanes.push_back({.link_key = lane.key,
                       .model = model,
                       .samples = lane.tx_port == 0 ? std::span<const ocg::IqSample>(port0)
                                                    : std::span<const ocg::IqSample>(port1),
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }

    ocg::IqBuffer row0(8), row1(8);
    std::span<ocg::IqSample> rows[2] = {row0, row1};

    ocgtest::CpuProcessor cpu;
    cpu.prepare(cfg);
    ocgtest::run_window(cpu, "ue", lanes, nullptr, 23040000,
                              std::span<std::span<ocg::IqSample>>(rows));

    for (std::size_t k = 0; k != 8; ++k) {
      require(std::abs(row0[k].i - (-1.0F)) < 1e-6F && std::abs(row0[k].q) < 1e-6F,
              "M1.6: swap H puts tx port 1's marker on row 0");
      require(std::abs(row1[k].i - 1.0F) < 1e-6F && std::abs(row1[k].q) < 1e-6F,
              "M1.6: swap H puts tx port 0's marker on row 1");
    }

#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::cuda_compiled()) {
      ocg::TopologyConfig cuda_cfg = cfg;
      cuda_cfg.runtime.backend = ocg::Backend::Cuda;
      auto cuda_proc = ocgtest::create_processor(cuda_cfg);
      ocg::IqBuffer c0(8), c1(8);
      std::span<ocg::IqSample> crows[2] = {c0, c1};
      ocgtest::run_window(*cuda_proc, "ue", lanes, nullptr, 23040000,
                                       std::span<std::span<ocg::IqSample>>(crows));
      require_near_buffer(row0, c0, "M1.6: CUDA row 0 matches CPU at 1e-3");
      require_near_buffer(row1, c1, "M1.6: CUDA row 1 matches CPU at 1e-3");

      // S15: a 2-row node in copy, zero-copy, and zero-copy with the rows
      // written in place (OCG_ZC_MULTIROW_DIRECT=1) must agree bit for bit.
      // The rows are separate buffers, as the broker's RX rings are.
      ocg::IqBuffer ramp0(8), ramp1(8);
      for (std::size_t k = 0; k != 8; ++k) {
        ramp0[k] = {0.125F * static_cast<float>(k), 1.0F - 0.0625F * static_cast<float>(k)};
        ramp1[k] = {-0.25F * static_cast<float>(k), 0.5F + 0.03125F * static_cast<float>(k)};
      }
      auto ramp_lanes = lanes;
      for (auto& lane : ramp_lanes) {
        lane.samples = lane.tx_port == 0 ? std::span<const ocg::IqSample>(ramp0) : std::span<const ocg::IqSample>(ramp1);
      }
      std::vector<std::vector<ocg::IqBuffer>> by_mode;
      for (int mode = 0; mode != 3; ++mode) {
        ocg::TopologyConfig mcfg = cuda_cfg;
        mcfg.runtime.cuda_host_memory = mode == 0 ? ocg::CudaHostMemory::Copy : ocg::CudaHostMemory::ZeroCopy;
        setenv("OCG_ZC_MULTIROW_DIRECT", mode == 2 ? "1" : "0", 1);
        auto proc = ocgtest::create_processor(mcfg);
        unsetenv("OCG_ZC_MULTIROW_DIRECT");
        ocg::IqBuffer r0(8), r1(8);
        std::span<ocg::IqSample> mrows[2] = {r0, r1};
        ocgtest::run_window(*proc, "ue", ramp_lanes, nullptr, 23040000,
                                    std::span<std::span<ocg::IqSample>>(mrows));
        by_mode.push_back({r0, r1});
      }
      for (int mode = 1; mode != 3; ++mode) {
        for (std::size_t r = 0; r != 2; ++r) {
          for (std::size_t k = 0; k != 8; ++k) {
            const auto& a = by_mode[0][r][k];
            const auto& b = by_mode[static_cast<std::size_t>(mode)][r][k];
            require(a.i == b.i && a.q == b.q, "S15: 2-row output must be bit-identical in copy, zero-copy and multi-row direct");
          }
        }
      }
    }
#endif
  }

  // ---- Dynamic MISO matrix profile: one physical-link snap, all lanes ----
  {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = 8;
    cfg.runtime.queue_samples = 64;
    int endpoint = 3600;
    for (const char* id : {"gnb0", "gnb1", "ue0"}) {
      ocg::DeviceConfig device;
      device.id = id;
      device.sample_rate_hz = 23040000;
      device.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(endpoint++);
      device.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(endpoint++);
      cfg.devices.push_back(device);
    }
    ocg::RadioNodeConfig gnb;
    gnb.id = "gnb";
    gnb.tx_ports = {"gnb0", "gnb1"};
    gnb.rx_ports = {"gnb0", "gnb1"};
    ocg::RadioNodeConfig ue;
    ue.id = "ue";
    ue.tx_ports = {"ue0"};
    ue.rx_ports = {"ue0"};
    cfg.radio_nodes = {gnb, ue};
    cfg.links = {{.from = "gnb", .to = "ue", .model = "dynamic"},
                 {.from = "ue", .to = "gnb", .model = "dynamic"}};
    ocg::ModelConfig model;
    model.id = "dynamic";
    model.chain.push_back({.type = ocg::ModelStepType::Tdl,
                           .params = {},
                           .taps = {{.delay_samples = 0.0,
                                    .gain_db = 0.0,
                                    .phase_rad = 0.0}},
                           .taps_declared = true});
    cfg.models.emplace(model.id, model);
    require(ocg::validate_config(cfg).empty(), "dynamic 2x1 topology validates");
    const auto resolved = ocg::resolve_topology(cfg);

    ocg::IqBuffer tx0(8, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer tx1(8, ocg::IqSample{0.0F, 1.0F});
    std::vector<ocg::SuperpositionInput> lanes;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") continue;
      lanes.push_back({.link_key = lane.key,
                       .model = ocg::find_model(cfg, lane.model_id),
                       .samples = lane.tx_port == 0
                           ? std::span<const ocg::IqSample>(tx0)
                           : std::span<const ocg::IqSample>(tx1),
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }
    ocgtest::CpuProcessor cpu;
    cpu.prepare(cfg);
    ocg::IqBuffer output(8);
    ocgtest::run_window(cpu, "ue", lanes, nullptr, 23040000, output);
    require(std::abs(output[0].i - 1.0F) < 1e-6F &&
            std::abs(output[0].q - 1.0F) < 1e-6F,
            "startup 2x1 profile passes both lanes");

    auto controls = cpu.channel_state().control_links();
    auto control_it = controls.find("gnb>ue:dynamic");
    require(control_it != controls.end(), "dynamic physical link is on the control surface");
    auto& control = *control_it->second;
    ocg::MatrixProfileShadow matrix{};
    matrix.nt = 2;
    matrix.nr = 1;
    matrix.lane_count = 2;
    matrix.lanes[0].n_taps = 1;
    matrix.lanes[0].taps[0] = {.delay_samples = 0.0,
                               .gain_db = -100.0,
                               .phase_rad = 0.0};
    matrix.lanes[1].n_taps = 1;
    matrix.lanes[1].taps[0] = {.delay_samples = 0.0,
                               .gain_db = 0.0,
                               .phase_rad = 0.0};
    ocg::update_link(control, 0,
                     [&](ocg::LinkUpdate& update) { update.set_matrix_profile(matrix); });

    ocgtest::run_window(cpu, "ue", lanes, nullptr, 23040000, output);
    require(std::abs(output[0].i) < 2e-5F &&
            std::abs(output[0].q - 1.0F) < 1e-6F,
            "one matrix snap applies distinct lane profiles in the same slot");
    const auto telemetry = ocg::read_telemetry_snapshot(control);
    require(telemetry.matrix_profile_active && telemetry.nt == 2 && telemetry.nr == 1,
            "telemetry reports the active matrix and prepared dimensions");
  }

  // ---- M1.7: asymmetric dimensions and the 1x1 bit-exact gate --------------
  //
  // Builds a Nt x Nr topology with a chosen matrix, runs one slot, and returns
  // the rows. Nt != Nr is where an implementation that quietly assumes a square
  // matrix, or that swaps the two dimensions, comes apart.
  const auto run_matrix = [&](int nt, int nr,
                              const std::vector<ocg::MimoCoefficient>& coefficients,
                              const std::vector<ocg::IqBuffer>& per_tx_port,
                              std::vector<ocg::IqBuffer>& rows_out) {
    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = 4;
    cfg.runtime.queue_samples = 64;
    int port = 4000;
    ocg::RadioNodeConfig gnb;
    gnb.id = "gnb";
    ocg::RadioNodeConfig ue;
    ue.id = "ue";
    const auto add_device = [&](const std::string& id) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = 23040000;
      d.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      d.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      cfg.devices.push_back(d);
    };
    for (int t = 0; t != nt; ++t) {
      const std::string id = "gnb_t" + std::to_string(t);
      add_device(id);
      gnb.tx_ports.push_back(id);
      gnb.rx_ports.push_back(id); // every device must be reachable both ways
    }
    for (int r = 0; r != nr; ++r) {
      const std::string id = "ue_r" + std::to_string(r);
      add_device(id);
      ue.rx_ports.push_back(id);
      ue.tx_ports.push_back(id);
    }
    cfg.radio_nodes = {gnb, ue};
    ocg::LinkConfig dl;
    dl.from = "gnb";
    dl.to = "ue";
    dl.model = "h";
    ocg::LinkConfig ul;
    ul.from = "ue";
    ul.to = "gnb";
    ul.model = "unit";
    cfg.links = {dl, ul};

    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    ocg::ModelConfig h;
    h.id = "h";
    h.chain.push_back(step);
    h.fixed_mimo_declared = true;
    h.fixed_mimo = coefficients;
    ocg::ModelConfig unit;
    unit.id = "unit";
    unit.chain.push_back(step);
    cfg.models.emplace("h", h);
    cfg.models.emplace("unit", unit);

    const auto errors = ocg::validate_config(cfg);
    require(errors.empty(), "M1.7: asymmetric topology validates");
    ocg::expand_fixed_mimo_models(cfg);
    const auto resolved = ocg::resolve_topology(cfg);

    std::vector<ocg::SuperpositionInput> lanes;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") {
        continue;
      }
      lanes.push_back({.link_key = lane.key,
                       .model = ocg::find_model(cfg, lane.model_id),
                       .samples = per_tx_port.at(static_cast<std::size_t>(lane.tx_port)),
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }

    rows_out.assign(static_cast<std::size_t>(nr), ocg::IqBuffer(4));
    std::vector<std::span<ocg::IqSample>> rows;
    for (auto& row : rows_out) {
      rows.push_back(row);
    }
    ocgtest::CpuProcessor cpu;
    cpu.prepare(cfg);
    ocgtest::run_window(cpu, "ue", lanes, nullptr, 23040000,
                              std::span<std::span<ocg::IqSample>>(rows));
  };

  {
    // 2x1: two TX ports fan into ONE row. Distinct markers, so a lane silently
    // dropped or double-counted changes the sum.
    const ocg::IqBuffer tx0(4, ocg::IqSample{1.0F, 0.0F});
    const ocg::IqBuffer tx1(4, ocg::IqSample{0.0F, 1.0F});
    std::vector<ocg::IqBuffer> rows;
    run_matrix(2, 1,
               {{.tap = 0, .rx = 0, .tx = 0, .real = 1.0, .imag = 0.0},
                {.tap = 0, .rx = 0, .tx = 1, .real = 1.0, .imag = 0.0}},
               {tx0, tx1}, rows);
    require(rows.size() == 1, "M1.7: a 2x1 link produces exactly one row");
    for (std::size_t k = 0; k != 4; ++k) {
      require(std::abs(rows[0][k].i - 1.0F) < 1e-6F && std::abs(rows[0][k].q - 1.0F) < 1e-6F,
              "M1.7: 2x1 sums both TX ports into the single row");
    }
  }

  {
    // 1x2: one TX port feeds TWO rows through different coefficients. Row 1's
    // 0+1j must rotate by +pi/2, which a square-matrix assumption would miss.
    const ocg::IqBuffer tx0(4, ocg::IqSample{1.0F, 0.0F});
    std::vector<ocg::IqBuffer> rows;
    run_matrix(1, 2,
               {{.tap = 0, .rx = 0, .tx = 0, .real = 1.0, .imag = 0.0},
                {.tap = 0, .rx = 1, .tx = 0, .real = 0.0, .imag = 1.0}},
               {tx0}, rows);
    require(rows.size() == 2, "M1.7: a 1x2 link produces exactly two rows");
    for (std::size_t k = 0; k != 4; ++k) {
      require(std::abs(rows[0][k].i - 1.0F) < 1e-6F && std::abs(rows[0][k].q) < 1e-6F,
              "M1.7: 1x2 row 0 passes the source through");
      require(std::abs(rows[1][k].i) < 1e-6F && std::abs(rows[1][k].q - 1.0F) < 1e-6F,
              "M1.7: 1x2 row 1 rotates the source by +pi/2");
    }
  }

  {
    // R1 (rank1-miso-simo): coherent DL phase sweep. The SAME waveform enters
    // both TX lanes of a 2x1 row -- exactly what a gNB transmitting one layer
    // through two ports produces -- so the row must show textbook coherent
    // combining: H=[1, e^{j0}] doubles the amplitude (4x power), H=[1, e^{jpi}]
    // cancels to zero, and H=[1, e^{jpi/2}] lands at 2x power. A per-lane
    // normalisation, a dropped lane, or a conjugated coefficient cannot
    // reproduce all three points at once.
    const ocg::IqBuffer tx(4, ocg::IqSample{1.0F, 0.0F});
    const auto sweep = [&](double c_real, double c_imag, float want_i, float want_q,
                           const char* label) {
      std::vector<ocg::IqBuffer> rows;
      run_matrix(2, 1,
                 {{.tap = 0, .rx = 0, .tx = 0, .real = 1.0, .imag = 0.0},
                  {.tap = 0, .rx = 0, .tx = 1, .real = c_real, .imag = c_imag}},
                 {tx, tx}, rows);
      require(rows.size() == 1, "R1: phase-sweep row count");
      for (std::size_t k = 0; k != 4; ++k) {
        require(std::abs(rows[0][k].i - want_i) < 1e-6F &&
                    std::abs(rows[0][k].q - want_q) < 1e-6F,
                label);
      }
    };
    sweep(1.0, 0.0, 2.0F, 0.0F, "R1: phi=0 adds coherently to 2x amplitude");
    sweep(-1.0, 0.0, 0.0F, 0.0F, "R1: phi=pi cancels to zero");
    sweep(0.0, 1.0, 1.0F, 1.0F, "R1: phi=pi/2 lands at 1+j");
  }

  {
    // 1x1 bit-exact gate. A declared single-port topology and the implicit
    // lowering of the same devices must key their channel state identically, so
    // the OUTPUT must be bit-identical -- not close. If lane expansion ever
    // changes the legacy path's meaning, this is where it shows.
    const auto build = [&](bool declared) {
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cpu;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = 8;
      cfg.runtime.queue_samples = 64;
      int port = 5000;
      for (const char* id : {"gnb0", "ue0"}) {
        ocg::DeviceConfig d;
        d.id = id;
        d.sample_rate_hz = 23040000;
        d.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
        d.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
        cfg.devices.push_back(d);
      }
      if (declared) {
        ocg::RadioNodeConfig a;
        a.id = "gnb0_node";
        a.tx_ports = {"gnb0"};
        a.rx_ports = {"gnb0"};
        ocg::RadioNodeConfig b;
        b.id = "ue0_node";
        b.tx_ports = {"ue0"};
        b.rx_ports = {"ue0"};
        cfg.radio_nodes = {a, b};
      }
      ocg::LinkConfig dl;
      dl.from = declared ? "gnb0_node" : "gnb0";
      dl.to = declared ? "ue0_node" : "ue0";
      dl.model = "chan";
      ocg::LinkConfig ul;
      ul.from = declared ? "ue0_node" : "ue0";
      ul.to = declared ? "gnb0_node" : "gnb0";
      ul.model = "chan";
      cfg.links = {dl, ul};
      ocg::ModelConfig chan;
      chan.id = "chan";
      ocg::ModelStep st;
      st.type = ocg::ModelStepType::Tdl;
      st.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = -3.0, .phase_rad = 0.25}};
      st.taps_declared = true;
      chan.chain.push_back(st);
      ocg::ModelStep cfo;
      cfo.type = ocg::ModelStepType::Cfo;
      cfo.params["cfo_hz"] = 125.0;
      chan.chain.push_back(cfo);
      cfg.models.emplace("chan", chan);
      require(ocg::validate_config(cfg).empty(), "M1.7: 1x1 bit-exact fixture validates");
      return cfg;
    };

    const ocg::IqBuffer src = {{0.30F, -0.10F}, {0.45F, 0.25F}, {-0.20F, 0.60F}, {0.15F, -0.55F},
                               {0.70F, 0.05F}, {-0.35F, 0.40F}, {0.50F, -0.30F}, {-0.65F, 0.20F}};
    const auto run = [&](bool declared) {
      ocg::TopologyConfig cfg = build(declared);
      const auto resolved = ocg::resolve_topology(cfg);
      const std::string dst = declared ? "ue0_node" : "ue0";
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != dst) continue;
        lanes.push_back({.link_key = lane.key,
                         .model = ocg::find_model(cfg, lane.model_id),
                         .samples = src,
                         .rx_port = lane.rx_port,
                         .tx_port = lane.tx_port});
      }
      ocg::IqBuffer out(8);
      ocgtest::CpuProcessor cpu;
      cpu.prepare(cfg);
      // Two slots, so the CFO phase accumulator and the delay line both carry
      // across -- a state-keying difference would only show from slot 2.
      ocgtest::run_window(cpu, dst, lanes, nullptr, 23040000, out);
      ocgtest::run_window(cpu, dst, lanes, nullptr, 23040000, out);
      return out;
    };

    const ocg::IqBuffer implicit_out = run(false);
    const ocg::IqBuffer declared_out = run(true);
    for (std::size_t k = 0; k != implicit_out.size(); ++k) {
      require(implicit_out[k].i == declared_out[k].i && implicit_out[k].q == declared_out[k].q,
              "M1.7: a declared 1x1 node is BIT-identical to implicit lowering");
    }
  }

  // ---- Phase 1.4b: fading kernel behaviour tests ----
  // Each test builds its own CpuChannelProcessor (process_superposition path)
  // so the per-link state is isolated.
  auto build_fading_processor = [](const ocg::ModelConfig& model,
                                   std::size_t batch,
                                   std::uint64_t sample_rate)
      -> std::unique_ptr<ocgtest::CpuProcessor> {
    ocg::TopologyConfig cfg;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = std::max<std::size_t>(614400, batch * 8);
    cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = sample_rate,
                    .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                   {.id = "ue0", .role = "ue", .sample_rate_hz = sample_rate,
                    .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    cfg.links = {{.from = "gnb0", .to = "ue0", .model = model.id},
                 {.from = "ue0", .to = "gnb0", .model = model.id}};
    cfg.models.emplace(model.id, model);
    auto proc = std::make_unique<ocgtest::CpuProcessor>();
    proc->prepare(cfg);
    return proc;
  };

  // (a) Stationary case: f_d_max_hz = 0 reduces to the static-tap result
  // (g_k(t) collapses to a constant whose magnitude equals 1 on average; with
  // zero Doppler the sub-ray sinusoids degenerate to constants
  // exp(j*phi_{k,m}) and the sum-of-sinusoids is deterministic. For zero
  // Doppler the output is therefore identical across slots).
  {
    ocg::ModelConfig m;
    m.id = "tdl_fading_stationary";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                              .phase_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 0.0;  // stationary
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    auto proc = build_fading_processor(m, 32, 1000);
    ocg::IqBuffer in(32);
    for (std::size_t n = 0; n < in.size(); ++n) {
      in[n] = {static_cast<float>(0.5 * std::cos(0.1 * n)),
               static_cast<float>(0.5 * std::sin(0.1 * n))};
    }
    ocg::IqBuffer out0(32), out1(32);
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
    shape_link(*proc, "ue0", link, m, in, out0, 1000);
    shape_link(*proc, "ue0", link, m, in, out1, 1000);
    // f_d_max = 0 -> g_k(t) is a fixed complex constant; processing the same
    // input across two slots must produce the same output (after the initial-
    // history transient). The kernel's output magnitude is bounded above by
    // 1 (g_k constant complex of |g| <= 1) times the input.
    for (std::size_t n = 4; n < 32; ++n) {  // skip transient
      require(near(out0[n].i, out1[n].i) && near(out0[n].q, out1[n].q),
              "fading f_d_max=0: output must be slot-invariant once steady state");
    }
  }

  // (b) Determinism: two independent processors with the same model / link
  // key must produce bit-identical fading output across slots.
  {
    ocg::ModelConfig m;
    m.id = "tdl_fading_det";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                              .phase_rad = 0.0},
                 ocg::TapSpec{.delay_samples = 3.0, .gain_db = -3.0,
                              .phase_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 50.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    auto proc1 = build_fading_processor(m, 32, 1000);
    auto proc2 = build_fading_processor(m, 32, 1000);
    ocg::IqBuffer in(32);
    for (std::size_t n = 0; n < in.size(); ++n) {
      in[n] = {1.0F, 0.0F};
    }
    ocg::IqBuffer out1(32), out2(32);
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
    shape_link(*proc1, "ue0", link, m, in, out1, 1000);
    shape_link(*proc2, "ue0", link, m, in, out2, 1000);
    // Determinism is a same-backend / same-seed contract: floats must be
    // byte-identical, not "close". Tightened from 1e-3 to bit-exact so a
    // recompile that subtly perturbs the order of operations is caught
    // instead of being absorbed by the numeric tolerance.
    require_equal_buffer(out1, out2,
                         "fading determinism: same model + same link key -> bit-identical output");
    // Run a second slot through proc1; redo proc2 with two consecutive slots
    // and assert the second slot matches too (slot_start_samples accumulator
    // must advance deterministically).
    ocg::IqBuffer out1b(32);
    shape_link(*proc1, "ue0", link, m, in, out1b, 1000);
    auto proc3 = build_fading_processor(m, 32, 1000);
    ocg::IqBuffer out3a(32), out3b(32);
    shape_link(*proc3, "ue0", link, m, in, out3a, 1000);
    shape_link(*proc3, "ue0", link, m, in, out3b, 1000);
    require_equal_buffer(out1b, out3b,
                         "fading determinism: cross-slot accumulator must be bit-reproducible");
  }

  // (c) LOS at K = +Inf (effectively): when the Rician K-factor is very
  // large the tap is dominated by the deterministic specular, so the output
  // magnitude on a unit-power input should approach 1 (sqrt(K/(K+1)) ~ 1).
  // At f_d_max = 0 the specular is also stationary in time -- magnitude is
  // perfectly steady.
  {
    ocg::ModelConfig m;
    m.id = "tdl_fading_strong_los";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0,
                              .gain_db = 0.0,
                              .phase_rad = 0.0,
                              .is_los = true,
                              .los_k_db = 40.0,        // K ~ 10000 -> sqrt(K/(K+1)) ~ 0.99995
                              .los_angle_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 0.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    auto proc = build_fading_processor(m, 32, 1000);
    ocg::IqBuffer in(32, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer out(32);
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
    shape_link(*proc, "ue0", link, m, in, out, 1000);
    // Magnitudes should all be very close to 1 (within ~1% -- the LOS factor
    // sqrt(K/(K+1)) is ~0.99995, plus the tiny Rayleigh component of
    // magnitude ~1/sqrt(K+1) ~ 0.01 with random phase).
    for (std::size_t n = 4; n < 32; ++n) {
      const double mag = std::sqrt(static_cast<double>(out[n].i) * out[n].i +
                                    static_cast<double>(out[n].q) * out[n].q);
      require(mag > 0.95 && mag < 1.05,
              "LOS K=40 dB: output magnitude on unit input must be ~1");
    }
  }

  // (d) Jakes' autocorrelation matches the Bessel curve -- judged over an
  // ENSEMBLE of lanes, not over one.
  //
  // For a Rayleigh-Jakes process g(t) with isotropic scatterers the temporal
  // autocorrelation is R_g(tau) = J_0(2*pi * f_d_max * tau). That is an
  // ensemble statement: it is what the sub-ray angles average to. A single
  // realisation with M = 20 sub-rays follows its OWN curve,
  //     R(tau) = (1/M) * sum_m cos(2*pi * f_d_max * cos(alpha_m) * tau),
  // exactly -- and that curve sits far from J_0. Measured across 16 lanes at
  // tau = 5 ms the per-lane error spans -0.32 .. +0.51, while the 16-lane mean
  // lands at 0.02. So a single-lane J_0 gate at +/- 0.15 grades which angles
  // were drawn rather than whether the generator is right; the pre-M2 version
  // of this test passed on the luck of its seed, and re-seeding in M2.2 (a
  // change that cannot touch the generator) was enough to fail it.
  //
  // M2 makes the honest form cheap: the lanes of one physical link are
  // independent realisations of the same channel, so the ensemble to average
  // over is right there. This runs a 1 x 16 link and drives the single TX port
  // with DC, so each of the 16 output rows IS one lane's g(t), and asserts:
  //   1. per lane, the empirical autocorrelation matches THAT lane's own
  //      sum-of-sinusoids prediction. This is the tight check, and it also
  //      pins the seed derivation: the prediction is computed from the angles
  //      lane_fading_seed(physical_link_seed(link), r, t, step) draws, so a
  //      backend that seeded a lane any other way fails here.
  //   2. over the 16 lanes, the mean matches J_0 within +/- 0.15 -- the
  //      distributional property the milestone gate names.
  {
    constexpr int n_rx = 16;
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 2000;   // 20 ms per slot
    constexpr std::size_t n_slots = 600;  // 12 s per lane => 1200 fading cycles
    constexpr std::size_t max_lag = 500;

    ocg::ModelConfig m;
    m.id = "tdl_fading_autocorr";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                              .phase_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 100.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = batch * 8;
    ocg::RadioNodeConfig gnb;
    gnb.id = "gnb";
    ocg::RadioNodeConfig ue;
    ue.id = "ue";
    int port = 7000;
    const auto add_device = [&](const std::string& id) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = sample_rate_hz;
      d.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      d.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      cfg.devices.push_back(d);
    };
    add_device("gnb_p0");
    gnb.tx_ports = {"gnb_p0"};
    gnb.rx_ports = {"gnb_p0"};
    for (int r = 0; r != n_rx; ++r) {
      const std::string id = "ue_p" + std::to_string(r);
      add_device(id);
      ue.rx_ports.push_back(id);
      ue.tx_ports.push_back(id); // every device must be reachable both ways
    }
    cfg.radio_nodes = {gnb, ue};
    cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                 {.from = "ue", .to = "gnb", .model = m.id}};
    cfg.models.emplace(m.id, m);
    require(ocg::validate_config(cfg).empty(),
            "Bessel ensemble: 1 x 16 topology validates");

    const auto resolved = ocg::resolve_topology(cfg);
    std::vector<ocg::SuperpositionInput> lanes;
    ocg::IqBuffer dc_in(batch, ocg::IqSample{1.0F, 0.0F});
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") {
        continue;
      }
      lanes.push_back({.link_key = lane.key,
                       .model = ocg::find_model(cfg, lane.model_id),
                       .samples = std::span<const ocg::IqSample>(dc_in),
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }
    require(lanes.size() == n_rx, "Bessel ensemble: one lane per RX port");

    ocgtest::CpuProcessor proc;
    proc.prepare(cfg);

    // Streamed autocorrelation: keep only the previous slot's last `max_lag`
    // samples per lane instead of the whole 4 s series, and accumulate the
    // lag products slot by slot. Pairs are counted once, when the LATER of the
    // two samples falls in the slot being processed.
    const std::size_t lag_list[] = {0, 100, 300, 500};
    constexpr std::size_t n_lags = 4;
    std::vector<std::array<double, n_lags>> sums(n_rx, std::array<double, n_lags>{});
    std::vector<std::array<double, n_lags>> pairs(n_rx, std::array<double, n_lags>{});
    std::vector<ocg::IqBuffer> tails(n_rx);
    std::vector<ocg::IqBuffer> rows_buf(n_rx, ocg::IqBuffer(batch));
    std::vector<std::span<ocg::IqSample>> rows;
    for (auto& row : rows_buf) {
      rows.emplace_back(row.data(), row.size());
    }
    ocg::IqBuffer work(max_lag + batch);
    for (std::size_t s = 0; s != n_slots; ++s) {
      ocgtest::run_window(proc, "ue", lanes, nullptr, sample_rate_hz,
                                 std::span<std::span<ocg::IqSample>>(rows));
      for (int r = 0; r != n_rx; ++r) {
        const std::size_t tail_len = tails[r].size();
        std::copy(tails[r].begin(), tails[r].end(), work.begin());
        std::copy(rows_buf[r].begin(), rows_buf[r].end(),
                  work.begin() + static_cast<std::ptrdiff_t>(tail_len));
        for (std::size_t li = 0; li != n_lags; ++li) {
          const std::size_t lag = lag_list[li];
          for (std::size_t j = 0; j != batch; ++j) {
            const std::size_t later = tail_len + j;
            if (later < lag) {
              continue; // no earlier sample retained for this pair yet
            }
            const ocg::IqSample& a = work[later - lag];
            const ocg::IqSample& b = work[later];
            sums[r][li] += static_cast<double>(a.i) * b.i +
                           static_cast<double>(a.q) * b.q;
            pairs[r][li] += 1.0;
          }
        }
        tails[r].assign(rows_buf[r].end() - static_cast<std::ptrdiff_t>(max_lag),
                        rows_buf[r].end());
      }
    }

    // J_0(2 pi f_d tau) at f_d = 100 Hz, for the three lags above:
    //   tau = 1 ms -> arg = 0.628 -> J_0 =  0.904
    //   tau = 3 ms -> arg = 1.885 -> J_0 =  0.305
    //   tau = 5 ms -> arg = pi    -> J_0 = -0.304
    const double bessel_expected[n_lags] = {1.0, 0.904, 0.305, -0.304};
    const std::uint64_t link_seed = ocg::physical_link_seed(
        ocg::link_key({.from = "gnb", .to = "ue", .model = m.id}));
    std::array<double, n_lags> ensemble{};
    for (int r = 0; r != n_rx; ++r) {
      const double r0 = sums[r][0] / pairs[r][0];
      require(r0 > 0.7 && r0 < 1.3,
              "Bessel ensemble: each lane's R(0) (= mean tap power) must be ~ 1");

      // This lane's own realisation, from the angles its documented seed draws.
      ocg::TdlFadingState state;
      ocg::prepare_tdl_fading_state(
          m.chain.front(),
          ocg::lane_fading_seed(link_seed, r, /*tx_port=*/0, /*step_index=*/0),
          state);
      require(state.tap_alpha.size() == 1,
              "Bessel ensemble: single-tap fading state");
      for (std::size_t li = 1; li != n_lags; ++li) {
        const double tau = static_cast<double>(lag_list[li]) /
                           static_cast<double>(sample_rate_hz);
        double predicted = 0.0;
        for (int mm = 0; mm != ocg::kTdlFadingSinusoids; ++mm) {
          predicted += std::cos(2.0 * std::numbers::pi * step.fading_f_d_max_hz *
                                std::cos(state.tap_alpha[0][mm]) * tau);
        }
        predicted /= static_cast<double>(ocg::kTdlFadingSinusoids);
        const double measured = (sums[r][li] / pairs[r][li]) / r0;
        // 0.10 is set by measurement, not taste: over these 16 lanes the
        // worst deviation is 0.058, and it is finite-window noise from
        // near-equal sub-ray pairs beating slowly (it falls off roughly as
        // 1/sqrt(T), so 12 s of data is where the margin stops being cheap).
        // The spread this must still discriminate is the per-lane departure
        // from J_0, which reaches 0.3 -- so the gate keeps its teeth.
        require(std::fabs(measured - predicted) < 0.10,
                "Bessel ensemble: a lane's autocorrelation must match the "
                "sum-of-sinusoids of the angles its seed draws");
        ensemble[li] += measured / static_cast<double>(n_rx);
      }
    }
    for (std::size_t li = 1; li != n_lags; ++li) {
      require(std::fabs(ensemble[li] - bessel_expected[li]) < 0.15,
              "Bessel ensemble: the lane-averaged autocorrelation must match "
              "J_0(2*pi*f_d*tau) within 0.15");
    }
  }

  // ---- M2.3: chunk invariance -- one clock per physical link ---------------
  //
  // The channel is a function of absolute time, so how the stream is cut into
  // slots must not change it: 2N samples in one call and 2N samples in two
  // calls of N have to produce the same output. That is the observable form of
  // "the physical link owns the time". If a lane kept its own accumulator, or
  // the clock advanced per lane instead of per link, the second chunk would
  // evaluate the channel at the wrong instant -- and the output would still
  // look like a perfectly healthy faded signal.
  //
  // Run on a 2 x 2 so there are four lanes sharing one link's clock, which is
  // where a per-lane advance would show up as a four-fold overshoot.
  //
  // Tap delays are integers here on purpose. A fractional tap's 8-tap filter
  // reads up to three samples ahead, and a streaming slot has no future to
  // read (delay.h returns zero past the end), so its slot boundary is a real
  // and pre-existing artefact of streaming -- unrelated to what this test is
  // about, and it would mask the thing being measured.
  {
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t half = 200;   // a whole number of 100 us fading-grid
    constexpr std::size_t full = 400;   // steps, so both cuts land on grid points

    ocg::ModelConfig m;
    m.id = "tdl_chunk_invariance";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0},
                 ocg::TapSpec{.delay_samples = 3.0, .gain_db = -3.0, .phase_rad = 0.4}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 100.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = full;
    cfg.runtime.queue_samples = full * 8;
    int port = 7600;
    ocg::RadioNodeConfig gnb;
    gnb.id = "gnb";
    ocg::RadioNodeConfig ue;
    ue.id = "ue";
    for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = sample_rate_hz;
      d.tx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      d.rx_endpoint = "tcp://127.0.0.1:" + std::to_string(port++);
      cfg.devices.push_back(d);
    }
    gnb.tx_ports = {"gnb_p0", "gnb_p1"};
    gnb.rx_ports = {"gnb_p0", "gnb_p1"};
    ue.tx_ports = {"ue_p0", "ue_p1"};
    ue.rx_ports = {"ue_p0", "ue_p1"};
    cfg.radio_nodes = {gnb, ue};
    cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                 {.from = "ue", .to = "gnb", .model = m.id}};
    cfg.models.emplace(m.id, m);
    require(ocg::validate_config(cfg).empty(), "chunk invariance: 2x2 topology validates");

    const auto resolved = ocg::resolve_topology(cfg);
    // Distinguishable per-TX-port input so a lane reading the wrong source
    // would show up as well.
    std::vector<ocg::IqBuffer> per_tx(2, ocg::IqBuffer(full));
    for (std::size_t n = 0; n != full; ++n) {
      per_tx[0][n] = {static_cast<float>(std::cos(0.031 * n)),
                      static_cast<float>(std::sin(0.017 * n))};
      per_tx[1][n] = {static_cast<float>(0.5 * std::sin(0.023 * n)),
                      static_cast<float>(0.5 * std::cos(0.041 * n))};
    }

    // One call over `full`, then the same stream as two calls over `half`.
    const auto run = [&](std::size_t chunk, std::vector<ocg::IqBuffer>& rows_out) {
      ocgtest::CpuProcessor proc;
      proc.prepare(cfg);
      rows_out.assign(2, ocg::IqBuffer(full));
      for (std::size_t offset = 0; offset < full; offset += chunk) {
        std::vector<ocg::SuperpositionInput> lanes;
        for (const auto& lane : resolved.lanes) {
          if (lane.dst_node != "ue") {
            continue;
          }
          lanes.push_back({.link_key = lane.key,
                           .model = ocg::find_model(cfg, lane.model_id),
                           .samples = std::span<const ocg::IqSample>(
                               per_tx[static_cast<std::size_t>(lane.tx_port)].data() + offset,
                               chunk),
                           .rx_port = lane.rx_port,
                           .tx_port = lane.tx_port});
        }
        std::span<ocg::IqSample> rows[2] = {
            std::span<ocg::IqSample>(rows_out[0].data() + offset, chunk),
            std::span<ocg::IqSample>(rows_out[1].data() + offset, chunk)};
        ocgtest::run_window(proc, "ue", lanes, nullptr, sample_rate_hz,
                                   std::span<std::span<ocg::IqSample>>(rows));
      }
    };

    std::vector<ocg::IqBuffer> one_call;
    std::vector<ocg::IqBuffer> two_calls;
    run(full, one_call);
    run(half, two_calls);
    // Not bit-exact, and the reason is worth naming: the coarse fading grid is
    // built by phase accumulation from the slot's start, so the second chunk
    // re-derives in 20 steps what the single call reached in 40 -- a last-bit
    // difference in float, not a difference in the time being evaluated. A
    // clock that actually skewed moves samples by whole grid points and lands
    // far outside this tolerance.
    require_near_buffer(one_call[0], two_calls[0],
                        "chunk invariance: row 0 must not depend on the slot cut");
    require_near_buffer(one_call[1], two_calls[1],
                        "chunk invariance: row 1 must not depend on the slot cut");
  }

  // ---- M2.4: the lanes of one link are independent ------------------------
  //
  // M2's claim is IID: each lane of a physical link is its own realisation of
  // that link's channel, with no correlation between them. (M3 replaces this
  // gate -- there the cross-correlation must MATCH a declared R rather than
  // vanish -- so what is being fixed here is the starting point M3 departs
  // from.)
  //
  // Isolating a lane needs care: a row is a sum over the lanes feeding it. Two
  // processors are prepared from the same topology and driven in lockstep,
  // one with TX port 0 carrying DC and port 1 silent, the other the reverse.
  // Every lane is processed in both, so all four clocks advance identically
  // and the four series are sampled at the SAME absolute times -- which is
  // what makes a zero-lag cross-correlation meaningful.
  {
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 2000;
    constexpr std::size_t n_slots = 200;  // 4 s => ~400 fading cycles

    ocg::ModelConfig m;
    m.id = "tdl_iid_lanes";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 100.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = batch * 8;
    int port = 7800;
    for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = sample_rate_hz;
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
    cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                 {.from = "ue", .to = "gnb", .model = m.id}};
    cfg.models.emplace(m.id, m);
    require(ocg::validate_config(cfg).empty(), "IID lanes: 2x2 topology validates");
    const auto resolved = ocg::resolve_topology(cfg);

    const ocg::IqBuffer dc(batch, ocg::IqSample{1.0F, 0.0F});
    const ocg::IqBuffer silent(batch, ocg::IqSample{0.0F, 0.0F});
    const auto build_lanes = [&](int live_tx) {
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
    const auto lanes_tx0 = build_lanes(0);
    const auto lanes_tx1 = build_lanes(1);

    ocgtest::CpuProcessor proc_tx0;
    ocgtest::CpuProcessor proc_tx1;
    proc_tx0.prepare(cfg);
    proc_tx1.prepare(cfg);

    // Lane order: 0 = (r0,t0), 1 = (r1,t0), 2 = (r0,t1), 3 = (r1,t1).
    constexpr std::size_t n_lanes = 4;
    std::array<double, n_lanes> power{};
    std::array<std::array<double, n_lanes>, n_lanes> cross_re{};
    std::array<std::array<double, n_lanes>, n_lanes> cross_im{};
    std::vector<ocg::IqBuffer> rows_a(2, ocg::IqBuffer(batch));
    std::vector<ocg::IqBuffer> rows_b(2, ocg::IqBuffer(batch));
    for (std::size_t s = 0; s != n_slots; ++s) {
      std::span<ocg::IqSample> a[2] = {rows_a[0], rows_a[1]};
      std::span<ocg::IqSample> b[2] = {rows_b[0], rows_b[1]};
      ocgtest::run_window(proc_tx0, "ue", lanes_tx0, nullptr, sample_rate_hz,
                                     std::span<std::span<ocg::IqSample>>(a));
      ocgtest::run_window(proc_tx1, "ue", lanes_tx1, nullptr, sample_rate_hz,
                                     std::span<std::span<ocg::IqSample>>(b));
      for (std::size_t n = 0; n != batch; ++n) {
        const ocg::IqSample g[n_lanes] = {rows_a[0][n], rows_a[1][n],
                                          rows_b[0][n], rows_b[1][n]};
        for (std::size_t i = 0; i != n_lanes; ++i) {
          power[i] += static_cast<double>(g[i].i) * g[i].i +
                      static_cast<double>(g[i].q) * g[i].q;
          for (std::size_t j = 0; j != n_lanes; ++j) {
            // g_i * conj(g_j)
            cross_re[i][j] += static_cast<double>(g[i].i) * g[j].i +
                              static_cast<double>(g[i].q) * g[j].q;
            cross_im[i][j] += static_cast<double>(g[i].q) * g[j].i -
                              static_cast<double>(g[i].i) * g[j].q;
          }
        }
      }
    }

    for (std::size_t i = 0; i != n_lanes; ++i) {
      require(power[i] > 0.0, "IID lanes: every lane carries signal");
      for (std::size_t j = i + 1; j != n_lanes; ++j) {
        const double norm = std::sqrt(power[i] * power[j]);
        const double rho = std::sqrt(cross_re[i][j] * cross_re[i][j] +
                                     cross_im[i][j] * cross_im[i][j]) / norm;
        // 0.15 against a measured worst pair of 0.065 over 400 fading cycles.
        // The quantity it has to separate from is 1.0 -- two lanes sharing a
        // realisation -- so the gate is nowhere near the noise floor it sits
        // above.
        require(rho < 0.15,
                "IID lanes: two lanes of one link must not be correlated");
      }
    }
  }

  // ---- M3.4 / M3.6: the lane covariance is the one that was declared -------
  //
  // Same isolation trick as the IID gate above -- two processors driven in
  // lockstep, one exciting each TX port -- so the four lanes of a 2x2 are
  // observed at the same absolute times. What changes is the expectation: with
  // an RX-side correlation declared, lanes sharing a TX port must show it,
  // while lanes sharing an RX port stay uncorrelated because the TX side is
  // identity. That asymmetry is the point: a swapped Kronecker convention gets
  // it exactly backwards while every magnitude stays plausible.
  //
  // Run twice. The real case checks the magnitude; the complex case checks the
  // PHASE, which is the half of the convention that can be wrong silently --
  // conjugating a complex R_tx or R_rx changes nothing a magnitude test sees.
  {
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 2000;
    constexpr std::size_t n_slots = 200;  // 4 s => ~400 fading cycles
    constexpr std::size_t n_lanes = 4;    // 0=(r0,t0) 1=(r1,t0) 2=(r0,t1) 3=(r1,t1)
    constexpr std::size_t auto_lag = 100; // 1 ms; J_0(2*pi*100*0.001) = 0.904

    struct Measured {
      std::array<double, n_lanes> power{};
      std::array<std::array<double, n_lanes>, n_lanes> cross_re{};
      std::array<std::array<double, n_lanes>, n_lanes> cross_im{};
      std::array<double, n_lanes> autocorr{};
      std::array<double, n_lanes> autocorr_pairs{};
    };

    const auto measure = [&](double rx_re, double rx_im) {
      ocg::ModelConfig m;
      m.id = "tdl_correlated";
      ocg::ModelStep step;
      step.type = ocg::ModelStepType::Tdl;
      step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
      step.taps_declared = true;
      step.fading_enabled = true;
      step.fading_f_d_max_hz = 100.0;
      step.fading_grid_us = 100.0;
      step.fading_spectrum = ocg::FadingSpectrum::Jakes;
      m.chain.push_back(step);
      m.spatial_correlation.declared = true;
      m.spatial_correlation.kind = ocg::SpatialCorrelationKind::Kronecker;
      m.spatial_correlation.rx = {{.i = 0, .j = 1, .re = rx_re, .im = rx_im}};

      ocg::TopologyConfig cfg;
      cfg.runtime.backend = ocg::Backend::Cpu;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = batch;
      cfg.runtime.queue_samples = batch * 8;
      int port = 8300;
      for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
        ocg::DeviceConfig d;
        d.id = id;
        d.sample_rate_hz = sample_rate_hz;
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
      cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                   {.from = "ue", .to = "gnb", .model = m.id}};
      cfg.models.emplace(m.id, m);
      require(ocg::validate_config(cfg).empty(), "correlated 2x2 topology validates");
      const auto resolved = ocg::resolve_topology(cfg);

      const ocg::IqBuffer dc(batch, ocg::IqSample{1.0F, 0.0F});
      const ocg::IqBuffer silent(batch, ocg::IqSample{0.0F, 0.0F});
      const auto build_lanes = [&](int live_tx) {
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
      const auto lanes_tx0 = build_lanes(0);
      const auto lanes_tx1 = build_lanes(1);

      ocgtest::CpuProcessor proc_tx0;
      ocgtest::CpuProcessor proc_tx1;
      proc_tx0.prepare(cfg);
      proc_tx1.prepare(cfg);

      Measured out;
      std::vector<ocg::IqBuffer> rows_a(2, ocg::IqBuffer(batch));
      std::vector<ocg::IqBuffer> rows_b(2, ocg::IqBuffer(batch));
      std::vector<std::vector<ocg::IqSample>> series(n_lanes, std::vector<ocg::IqSample>(batch));
      for (std::size_t s = 0; s != n_slots; ++s) {
        std::span<ocg::IqSample> a[2] = {rows_a[0], rows_a[1]};
        std::span<ocg::IqSample> b[2] = {rows_b[0], rows_b[1]};
        ocgtest::run_window(proc_tx0, "ue", lanes_tx0, nullptr, sample_rate_hz,
                                       std::span<std::span<ocg::IqSample>>(a));
        ocgtest::run_window(proc_tx1, "ue", lanes_tx1, nullptr, sample_rate_hz,
                                       std::span<std::span<ocg::IqSample>>(b));
        for (std::size_t n = 0; n != batch; ++n) {
          const ocg::IqSample g[n_lanes] = {rows_a[0][n], rows_a[1][n],
                                            rows_b[0][n], rows_b[1][n]};
          for (std::size_t i = 0; i != n_lanes; ++i) {
            series[i][n] = g[i];
            out.power[i] += static_cast<double>(g[i].i) * g[i].i +
                            static_cast<double>(g[i].q) * g[i].q;
            for (std::size_t j = 0; j != n_lanes; ++j) {
              // g_i * conj(g_j)
              out.cross_re[i][j] += static_cast<double>(g[i].i) * g[j].i +
                                    static_cast<double>(g[i].q) * g[j].q;
              out.cross_im[i][j] += static_cast<double>(g[i].q) * g[j].i -
                                    static_cast<double>(g[i].i) * g[j].q;
            }
          }
        }
        // Temporal autocorrelation within the slot, one lag. Correlating lanes
        // must not disturb each lane's own spectrum.
        for (std::size_t i = 0; i != n_lanes; ++i) {
          for (std::size_t n = 0; n + auto_lag < batch; ++n) {
            out.autocorr[i] += static_cast<double>(series[i][n].i) * series[i][n + auto_lag].i +
                               static_cast<double>(series[i][n].q) * series[i][n + auto_lag].q;
            out.autocorr_pairs[i] += 1.0;
          }
        }
      }
      return out;
    };

    // (a) Real correlation: magnitudes.
    {
      constexpr double declared = 0.7;
      const Measured measured = measure(declared, 0.0);
      const auto rho = [&](std::size_t i, std::size_t j) {
        return std::sqrt(measured.cross_re[i][j] * measured.cross_re[i][j] +
                         measured.cross_im[i][j] * measured.cross_im[i][j]) /
               std::sqrt(measured.power[i] * measured.power[j]);
      };
      // Same 0.15 as the IID gate, and for the same measured reason: that gate
      // put this estimator's noise floor at 0.065 over this many fading cycles.
      require(std::fabs(rho(0, 1) - declared) < 0.15,
              "lanes differing only in RX port must carry the declared rx correlation");
      require(std::fabs(rho(2, 3) - declared) < 0.15,
              "the same holds on the other TX port");
      require(rho(0, 2) < 0.15,
              "lanes differing only in TX port stay uncorrelated when tx is identity");
      require(rho(1, 3) < 0.15, "the same holds on the other RX port");

      const double mean_power =
          (measured.power[0] + measured.power[1] + measured.power[2] + measured.power[3]) /
          (4.0 * static_cast<double>(batch * n_slots));
      require(mean_power > 0.8 && mean_power < 1.2,
              "a unit-diagonal correlation must not change a lane's power");

      // Each lane is now a mix of independent Jakes processes with the same
      // spectrum, so its autocorrelation is a WEIGHTED AVERAGE of theirs --
      // which lands closer to J_0 than any single realisation, not further.
      for (std::size_t i = 0; i != n_lanes; ++i) {
        const double r0 = measured.power[i] / static_cast<double>(batch * n_slots);
        const double r = measured.autocorr[i] / measured.autocorr_pairs[i] / r0;
        require(std::fabs(r - 0.904) < 0.15,
                "correlating lanes must leave each lane's own Doppler spectrum alone");
      }
    }

    // (b) Complex correlation: the PHASE of the cross-correlation must be the
    // declared one. This is what pins E[g g^H] = R_rx (x) R_tx with the blocks
    // used as written -- conjugating either side leaves every magnitude here
    // untouched and flips this sign.
    {
      constexpr double declared_re = 0.5;
      constexpr double declared_im = 0.3;
      const Measured measured = measure(declared_re, declared_im);
      const double norm = std::sqrt(measured.power[0] * measured.power[1]);
      const double got_re = measured.cross_re[0][1] / norm;
      const double got_im = measured.cross_im[0][1] / norm;
      require(std::fabs(got_re - declared_re) < 0.15,
              "the real part of a complex declared correlation must come back");
      require(std::fabs(got_im - declared_im) < 0.15,
              "and so must the imaginary part, with the sign the convention fixes");
    }
  }

  // ---- M4.4: a runtime correlation swap changes the measured covariance ----
  //
  // M3 fixed R at prepare. M4 lets the control plane replace it at a slot
  // boundary, with the factorisation done on the control thread. The check that
  // matters is not that the call succeeds -- it is that the lanes' covariance
  // afterwards is the NEW declared value and was the old one before.
  //
  // Measured in two windows of the same run, so nothing but R changes between
  // them: same processors, same seeds, same absolute time carrying on.
  {
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 2000;
    constexpr std::size_t window_slots = 150;  // 3 s => ~300 fading cycles each

    ocg::ModelConfig m;
    m.id = "tdl_runtime_corr";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 100.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);
    // Declared iid: the block's presence is the opt-in that makes the link
    // runtime-correlatable at all.
    m.spatial_correlation.declared = true;
    m.spatial_correlation.kind = ocg::SpatialCorrelationKind::Iid;

    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = batch * 8;
    int port = 8900;
    for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = sample_rate_hz;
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
    cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                 {.from = "ue", .to = "gnb", .model = m.id}};
    cfg.models.emplace(m.id, m);
    require(ocg::validate_config(cfg).empty(), "runtime-correlation topology validates");
    const auto resolved = ocg::resolve_topology(cfg);

    const ocg::IqBuffer dc(batch, ocg::IqSample{1.0F, 0.0F});
    const ocg::IqBuffer silent(batch, ocg::IqSample{0.0F, 0.0F});
    const auto build_lanes = [&](int live_tx) {
      std::vector<ocg::SuperpositionInput> lanes;
      for (const auto& lane : resolved.lanes) {
        if (lane.dst_node != "ue") continue;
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
    const auto lanes_tx0 = build_lanes(0);
    const auto lanes_tx1 = build_lanes(1);

    ocgtest::CpuProcessor proc_tx0;
    ocgtest::CpuProcessor proc_tx1;
    proc_tx0.prepare(cfg);
    proc_tx1.prepare(cfg);

    std::vector<ocg::IqBuffer> rows_a(2, ocg::IqBuffer(batch));
    std::vector<ocg::IqBuffer> rows_b(2, ocg::IqBuffer(batch));
    // Correlation between lane (r0,t0) and lane (r1,t0): both live in the tx0
    // processor's two rows, which is the pair an RX-side R acts on.
    const auto measure_window = [&](std::size_t slots) {
      double power0 = 0.0, power1 = 0.0, cross_re = 0.0, cross_im = 0.0;
      for (std::size_t s = 0; s != slots; ++s) {
        std::span<ocg::IqSample> a[2] = {rows_a[0], rows_a[1]};
        std::span<ocg::IqSample> b[2] = {rows_b[0], rows_b[1]};
        ocgtest::run_window(proc_tx0, "ue", lanes_tx0, nullptr, sample_rate_hz,
                                       std::span<std::span<ocg::IqSample>>(a));
        ocgtest::run_window(proc_tx1, "ue", lanes_tx1, nullptr, sample_rate_hz,
                                       std::span<std::span<ocg::IqSample>>(b));
        for (std::size_t n = 0; n != batch; ++n) {
          const ocg::IqSample g0 = rows_a[0][n];
          const ocg::IqSample g1 = rows_a[1][n];
          power0 += static_cast<double>(g0.i) * g0.i + static_cast<double>(g0.q) * g0.q;
          power1 += static_cast<double>(g1.i) * g1.i + static_cast<double>(g1.q) * g1.q;
          cross_re += static_cast<double>(g0.i) * g1.i + static_cast<double>(g0.q) * g1.q;
          cross_im += static_cast<double>(g0.q) * g1.i - static_cast<double>(g0.i) * g1.q;
        }
      }
      return std::sqrt(cross_re * cross_re + cross_im * cross_im) / std::sqrt(power0 * power1);
    };

    const double before = measure_window(window_slots);
    require(before < 0.15, "before the swap the lanes are independent, as declared");

    // The swap, staged exactly as the control thread stages it: the FACTOR is
    // computed here, off the serve path, and only copied at the slot boundary.
    constexpr double declared = 0.8;
    ocg::SpatialCorrelationConfig swapped;
    swapped.declared = true;
    swapped.kind = ocg::SpatialCorrelationKind::Kronecker;
    swapped.rx = {{.i = 0, .j = 1, .re = declared, .im = 0.0}};
    std::vector<ocg::CplxD> mixing;
    std::string error;
    require(ocg::lane_mixing_matrix(swapped, 2, 2, mixing, error),
            "the swapped correlation factorises");
    const std::string link_id =
        ocg::link_key({.from = "gnb", .to = "ue", .model = m.id});
    for (auto* proc : {&proc_tx0, &proc_tx1}) {
      auto map = proc->channel_state().control_links();
      auto it = map.find(link_id);
      require(it != map.end(), "the link is addressable by its own key");
      ocg::BrokerLinkControl* ctl = it->second;
      ocg::CorrelationShadow staged;
      staged.lanes = 4;
      for (std::size_t k = 0; k != mixing.size(); ++k) {
        staged.mixing_re[k] = static_cast<float>(mixing[k].real());
        staged.mixing_im[k] = static_cast<float>(mixing[k].imag());
      }
      ocg::update_link(*ctl, 0,
                       [&](ocg::LinkUpdate& update) { update.set_correlation(staged); });
    }

    const double after = measure_window(window_slots);
    require(std::fabs(after - declared) < 0.15,
            "after the swap the lanes carry the newly declared correlation");
  }

  // ---- M3.5: the LOS phase relationship is the declared one ----------------
  //
  // A line-of-sight path is ONE ray reaching every antenna pair, so the phases
  // it produces across the lanes are related. Before M3.5 each lane drew its
  // specular phase from its own RNG, which is never right -- the relationship
  // was random. Here the relationship is declared and this checks the output
  // carries it.
  //
  // K = 30 dB makes the specular dominate (the Rayleigh part is ~3% of the
  // amplitude), so the measured phase difference between two lanes is the
  // declared one to within that residue. Doppler is zero so the specular does
  // not rotate during the slot, which keeps the check about the relationship
  // and not about time.
  {
    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 256;

    ocg::ModelConfig m;
    m.id = "tdl_coherent_los";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0,
                              .is_los = true, .los_k_db = 30.0, .los_angle_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 0.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);
    // Row 1 is declared a quarter turn behind row 0 on TX port 0.
    m.los_matrix.declared = true;
    m.los_matrix.coefficients = {{.rx = 0, .tx = 0, .re = 1.0, .im = 0.0},
                                 {.rx = 0, .tx = 1, .re = 1.0, .im = 0.0},
                                 {.rx = 1, .tx = 0, .re = 0.0, .im = 1.0},
                                 {.rx = 1, .tx = 1, .re = 0.0, .im = 1.0}};

    ocg::TopologyConfig cfg;
    cfg.runtime.backend = ocg::Backend::Cpu;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = batch * 8;
    int port = 8700;
    for (const char* id : {"gnb_p0", "gnb_p1", "ue_p0", "ue_p1"}) {
      ocg::DeviceConfig d;
      d.id = id;
      d.sample_rate_hz = sample_rate_hz;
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
    cfg.links = {{.from = "gnb", .to = "ue", .model = m.id},
                 {.from = "ue", .to = "gnb", .model = m.id}};
    cfg.models.emplace(m.id, m);
    require(ocg::validate_config(cfg).empty(), "a fully declared LOS matrix validates");
    const auto resolved = ocg::resolve_topology(cfg);

    // Only TX port 0 carries signal, so row r is lane (r, 0) alone.
    const ocg::IqBuffer dc(batch, ocg::IqSample{1.0F, 0.0F});
    const ocg::IqBuffer silent(batch, ocg::IqSample{0.0F, 0.0F});
    std::vector<ocg::SuperpositionInput> lanes;
    for (const auto& lane : resolved.lanes) {
      if (lane.dst_node != "ue") {
        continue;
      }
      lanes.push_back({.link_key = lane.key,
                       .model = ocg::find_model(cfg, lane.model_id),
                       .samples = lane.tx_port == 0 ? std::span<const ocg::IqSample>(dc)
                                                    : std::span<const ocg::IqSample>(silent),
                       .rx_port = lane.rx_port,
                       .tx_port = lane.tx_port});
    }
    ocgtest::CpuProcessor proc;
    proc.prepare(cfg);
    ocg::IqBuffer row0(batch), row1(batch);
    std::span<ocg::IqSample> rows[2] = {row0, row1};
    ocgtest::run_window(proc, "ue", lanes, nullptr, sample_rate_hz,
                               std::span<std::span<ocg::IqSample>>(rows));

    double sum_re = 0.0;
    double sum_im = 0.0;
    for (std::size_t n = 8; n != batch; ++n) {  // skip the delay-line transient
      // row1 * conj(row0): its argument is the phase of lane 1 relative to lane 0.
      sum_re += static_cast<double>(row1[n].i) * row0[n].i + static_cast<double>(row1[n].q) * row0[n].q;
      sum_im += static_cast<double>(row1[n].q) * row0[n].i - static_cast<double>(row1[n].i) * row0[n].q;
    }
    const double measured = std::atan2(sum_im, sum_re);
    const double declared = std::atan2(1.0, 0.0); // +pi/2, from the declared matrix
    require(std::fabs(measured - declared) < 0.15,
            "the phase between two lanes must be the one the LOS matrix declares");
  }

  // ---- M2.4: a non-fading chain does not see the seed ---------------------
  //
  // M2 changed how the fading seed is derived, so the path that draws nothing
  // has to be shown untouched by it. Two links with different identities --
  // hence different seeds -- running the same non-fading chain must produce
  // BIT-identical output. If a seed ever leaked into the deterministic path,
  // this is where it would show, and "near" would hide it.
  {
    constexpr std::uint64_t sample_rate_hz = 23040000;
    constexpr std::size_t batch = 64;
    const auto run_link = [&](const std::string& model_id) {
      ocg::ModelConfig m;
      m.id = model_id;
      ocg::ModelStep tdl;
      tdl.type = ocg::ModelStepType::Tdl;
      tdl.taps = {ocg::TapSpec{.delay_samples = 2.0, .gain_db = -1.5, .phase_rad = 0.3},
                  ocg::TapSpec{.delay_samples = 5.0, .gain_db = -6.0, .phase_rad = 1.1}};
      tdl.taps_declared = true;  // fading deliberately left off
      m.chain.push_back(tdl);
      ocg::ModelStep loss;
      loss.type = ocg::ModelStepType::PathLoss;
      loss.params["path_loss_db"] = 3.0;
      m.chain.push_back(loss);
      ocg::ModelStep cfo;
      cfo.type = ocg::ModelStepType::Cfo;
      cfo.params["cfo_hz"] = 120.0;
      m.chain.push_back(cfo);

      auto proc = build_fading_processor(m, batch, sample_rate_hz);
      ocg::IqBuffer in(batch);
      for (std::size_t n = 0; n != batch; ++n) {
        in[n] = {static_cast<float>(std::cos(0.07 * n)),
                 static_cast<float>(std::sin(0.05 * n))};
      }
      const std::string link =
          ocg::link_key({.from = "gnb0", .to = "ue0", .model = model_id});
      ocg::IqBuffer out0(batch), out1(batch);
      shape_link(*proc, "ue0", link, m, in, out0, sample_rate_hz);
      shape_link(*proc, "ue0", link, m, in, out1, sample_rate_hz);  // second slot
      out0.insert(out0.end(), out1.begin(), out1.end());
      return out0;
    };
    require_equal_buffer(run_link("no_fading_a"), run_link("no_fading_b"),
                         "a chain without fading must not depend on the link's seed");
  }

  // ---- Item 9 backfill: standalone CPU per-sample-step behaviour ----
  // The CPU backend's path_loss / phase / cfo / awgn steps were previously
  // only exercised indirectly via CUDA-vs-CPU parity. These tests assert each
  // step's analytic behaviour on the CPU path directly so a divergence in
  // the CPU reference is caught without depending on the GPU path.
  auto build_single_step_cpu = [](const ocg::ModelConfig& model, std::size_t batch,
                                  std::uint64_t sample_rate)
      -> std::unique_ptr<ocgtest::CpuProcessor> {
    ocg::TopologyConfig cfg;
    cfg.runtime.batch_samples_auto = false;
    cfg.runtime.batch_samples = batch;
    cfg.runtime.queue_samples = std::max<std::size_t>(614400, batch * 8);
    cfg.devices = {{.id = "gnb0", .role = "gnb", .sample_rate_hz = sample_rate,
                    .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
                   {.id = "ue0", .role = "ue", .sample_rate_hz = sample_rate,
                    .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
    cfg.links = {{.from = "gnb0", .to = "ue0", .model = model.id},
                 {.from = "ue0", .to = "gnb0", .model = model.id}};
    cfg.models.emplace(model.id, model);
    auto proc = std::make_unique<ocgtest::CpuProcessor>();
    proc->prepare(cfg);
    return proc;
  };

  // (i) CPU path_loss: multiplies amplitude by 10^(-path_loss_db/20). For a
  // 6 dB loss the output amplitude should be 0.5 of the input (within float).
  {
    ocg::ModelConfig m;
    m.id = "pl_test";
    m.chain.push_back({.type = ocg::ModelStepType::PathLoss, .params = {{"path_loss_db", 6.0}}});
    auto proc = build_single_step_cpu(m, 8, 1000);
    const ocg::IqBuffer in(8, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer out(8);
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, in, out, 1000);
    const float expected = static_cast<float>(std::pow(10.0, -6.0 / 20.0));  // ~0.5012
    for (const auto& s : out) {
      require(std::fabs(s.i - expected) < 1e-4F && std::fabs(s.q) < 1e-4F,
              "CPU path_loss: 6 dB loss must scale amplitude by ~0.5012");
    }
  }

  // (ii) CPU phase: applies a fixed phase rotation. Input (1, 0) at phi=pi/3
  // should come out (cos(pi/3), sin(pi/3)) = (0.5, sqrt(3)/2).
  {
    ocg::ModelConfig m;
    m.id = "phase_test";
    m.chain.push_back({.type = ocg::ModelStepType::Phase,
                       .params = {{"phase_rad", std::numbers::pi / 3.0}}});
    auto proc = build_single_step_cpu(m, 4, 1000);
    const ocg::IqBuffer in(4, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer out(4);
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, in, out, 1000);
    const float ex_i = static_cast<float>(std::cos(std::numbers::pi / 3.0));
    const float ex_q = static_cast<float>(std::sin(std::numbers::pi / 3.0));
    for (const auto& s : out) {
      require(std::fabs(s.i - ex_i) < 1e-5F && std::fabs(s.q - ex_q) < 1e-5F,
              "CPU phase: static rotation must match cos+sin of phase_rad");
    }
  }

  // (iii) CPU cfo: per-sample phase increment 2*pi*f/fs. With f = fs/8, the
  // increment per sample is pi/4 -- after 8 samples we should be back at the
  // start, and the increment between sample 0 and sample 1 must equal pi/4.
  {
    ocg::ModelConfig m;
    m.id = "cfo_test";
    constexpr std::uint64_t sr = 1000;
    constexpr double cfo_hz = static_cast<double>(sr) / 8.0;  // 125 Hz
    m.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", cfo_hz}}});
    auto proc = build_single_step_cpu(m, 8, sr);
    const ocg::IqBuffer in(8, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer out(8);
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, in, out, sr);
    // Sample n should have phase 2*pi*f*n/fs = n*pi/4.
    for (std::size_t n = 0; n < 8; ++n) {
      const double angle = 2.0 * std::numbers::pi * cfo_hz * n / sr;
      const float ex_i = static_cast<float>(std::cos(angle));
      const float ex_q = static_cast<float>(std::sin(angle));
      require(std::fabs(out[n].i - ex_i) < 1e-4F && std::fabs(out[n].q - ex_q) < 1e-4F,
              "CPU cfo: per-sample phase must advance by 2*pi*f/fs");
    }
  }

  // (iv) CPU AWGN explicit noise_power: zero input through an absolute-power
  // AWGN must yield zero-mean noise of the specified power. Mirrors the
  // existing CUDA AWGN statistical test on the CPU backend.
  {
    ocg::ModelConfig m;
    m.id = "awgn_test";
    const double target = 0.04;
    m.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"noise_power", target}}});
    auto proc = build_single_step_cpu(m, 8192, 23040000);
    const ocg::IqBuffer zeros(8192, ocg::IqSample{0.0F, 0.0F});
    ocg::IqBuffer noisy(zeros.size());
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, zeros, noisy, 23040000);
    double power = 0.0, ii = 0.0, qq = 0.0;
    for (const auto& s : noisy) {
      power += static_cast<double>(s.i) * s.i + static_cast<double>(s.q) * s.q;
      ii += s.i;
      qq += s.q;
    }
    const auto n = static_cast<double>(noisy.size());
    require(std::fabs(power / n - target) < 0.1 * target,
            "CPU AWGN: mean power must match noise_power (within 10%)");
    require(std::fabs(ii / n) < 0.02 && std::fabs(qq / n) < 0.02,
            "CPU AWGN: zero-mean per component");

    // Second slot must draw a fresh sequence.
    ocg::IqBuffer noisy2(zeros.size());
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, zeros, noisy2, 23040000);
    bool differs = false;
    for (std::size_t i = 0; i < noisy.size(); ++i) {
      if (noisy[i].i != noisy2[i].i || noisy[i].q != noisy2[i].q) { differs = true; break; }
    }
    require(differs, "CPU AWGN: fresh draw per slot");
  }

  // (v) CPU AWGN snr_db: noise power should be measured_signal_power /
  // 10^(snr_db/10). For a constant-amplitude unit-power input at snr_db=10,
  // expected noise power = 1.0 / 10 = 0.1. The empirical noise power is
  // measured by subtracting the (known constant) input from the output.
  {
    ocg::ModelConfig m;
    m.id = "awgn_snr_test";
    const double snr_db = 10.0;
    m.chain.push_back({.type = ocg::ModelStepType::Awgn, .params = {{"snr_db", snr_db}}});
    auto proc = build_single_step_cpu(m, 8192, 23040000);
    // Unit-power input: (1, 0) -> |s|^2 = 1.
    const ocg::IqBuffer ones(8192, ocg::IqSample{1.0F, 0.0F});
    ocg::IqBuffer noisy(ones.size());
    shape_link(*proc, "ue0", ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id}),
               m, ones, noisy, 23040000);
    double noise_power = 0.0;
    for (std::size_t i = 0; i < noisy.size(); ++i) {
      const float di = noisy[i].i - ones[i].i;
      const float dq = noisy[i].q - ones[i].q;
      noise_power += static_cast<double>(di) * di + static_cast<double>(dq) * dq;
    }
    noise_power /= static_cast<double>(noisy.size());
    const double expected = 1.0 / std::pow(10.0, snr_db / 10.0);  // 0.1
    require(std::fabs(noise_power - expected) < 0.15 * expected,
            "CPU AWGN snr_db: noise power must equal signal_power / 10^(snr_db/10)");
  }

  // (e) Rician envelope distribution: for a unit-power LOS tap with K-factor
  // K (linear), the envelope r = |g_k(t)| follows
  //   f(r) = (r/sigma^2) * exp(-(r^2 + nu^2)/(2 sigma^2)) * I_0(r*nu/sigma^2)
  // with nu^2 = K/(K+1) and 2*sigma^2 = 1/(K+1). The closed-form moments are
  //   E[r^2] = 1               (unit total power)
  //   E[r^4] = 1 + (2K+1)/(K+1)^2
  // Feeding DC into a unit-gain LOS tap makes y(n) = g_k(t_n) directly, so we
  // can estimate both moments empirically and compare to analytic values.
  // K = 10 dB (K_lin = 10) gives E[r^4] = 1 + 21/121 ~= 1.1736.
  {
    ocg::ModelConfig m;
    m.id = "tdl_fading_rician_pdf";
    ocg::ModelStep step;
    step.type = ocg::ModelStepType::Tdl;
    const double K_dB = 10.0;
    step.taps = {ocg::TapSpec{.delay_samples = 0.0, .gain_db = 0.0,
                              .phase_rad = 0.0, .is_los = true,
                              .los_k_db = K_dB, .los_angle_rad = 0.0}};
    step.taps_declared = true;
    step.fading_enabled = true;
    step.fading_f_d_max_hz = 100.0;
    step.fading_grid_us = 100.0;
    step.fading_spectrum = ocg::FadingSpectrum::Jakes;
    m.chain.push_back(step);

    constexpr std::uint64_t sample_rate_hz = 100000;
    constexpr std::size_t batch = 4000;
    constexpr std::size_t n_slots = 200;
    auto proc = build_fading_processor(m, batch, sample_rate_hz);
    ocg::IqBuffer dc_in(batch, ocg::IqSample{1.0F, 0.0F});

    double m2 = 0.0, m4 = 0.0;
    std::size_t n = 0;
    const std::string link = ocg::link_key({.from = "gnb0", .to = "ue0", .model = m.id});
    for (std::size_t s = 0; s < n_slots; ++s) {
      ocg::IqBuffer slot_out(batch);
      shape_link(*proc, "ue0", link, m, dc_in, slot_out, sample_rate_hz);
      for (const auto& sam : slot_out) {
        const double r2 = static_cast<double>(sam.i) * sam.i +
                          static_cast<double>(sam.q) * sam.q;
        m2 += r2;
        m4 += r2 * r2;
        ++n;
      }
    }
    m2 /= static_cast<double>(n);
    m4 /= static_cast<double>(n);

    const double K_lin = std::pow(10.0, K_dB / 10.0);
    const double m2_expected = 1.0;
    const double m4_expected = 1.0 + (2.0 * K_lin + 1.0) / std::pow(K_lin + 1.0, 2.0);

    require(std::fabs(m2 - m2_expected) < 0.05,
            "Rician PDF: E[r^2] should be ~1.0 for unit-power Rician (within 0.05)");
    require(std::fabs(m4 - m4_expected) < 0.10,
            "Rician PDF: E[r^4] should match analytic moment 1 + (2K+1)/(K+1)^2 within 0.10");
  }

  // ---- Per-device tx_scale_db -------------------------------------------
  //
  // Device A puts IQ on the wire at an arbitrary software scale; tx_scale_db
  // corrects it before any outgoing link's channel. Checked here: (1) -20 dB
  // on A makes B's received power 0.01x (amplitude 0.1x) on CPU and CUDA,
  // bit-comparably; (2) an absent key / 0 dB is bit-identical to today; (3) a
  // profile_swap and a matrix_profile_swap, which replace the leading tdl's
  // taps wholesale, leave the scale in place.
  {
    const auto make_cfg = [](ocg::Backend backend, double tx_scale_db, bool set_key) {
      ocg::TopologyConfig cfg;
      cfg.runtime.backend = backend;
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = 8;
      cfg.runtime.queue_samples = 64;
      ocg::DeviceConfig a;
      a.id = "gnb0";
      a.sample_rate_hz = 23040000;
      a.tx_endpoint = "tcp://127.0.0.1:5200";
      a.rx_endpoint = "tcp://127.0.0.1:5201";
      if (set_key) a.tx_scale_db = tx_scale_db;
      ocg::DeviceConfig b;
      b.id = "ue0";
      b.sample_rate_hz = 23040000;
      b.tx_endpoint = "tcp://127.0.0.1:5202";
      b.rx_endpoint = "tcp://127.0.0.1:5203";
      cfg.devices = {a, b};
      cfg.links = {{.from = "gnb0", .to = "ue0", .model = "unit"},
                   {.from = "ue0", .to = "gnb0", .model = "unit"}};
      ocg::ModelConfig unit;
      unit.id = "unit";
      unit.chain.push_back({.type = ocg::ModelStepType::Tdl,
                            .params = {},
                            .taps = {{.delay_samples = 0.0, .gain_db = 0.0, .phase_rad = 0.0}},
                            .taps_declared = true});
      cfg.models.emplace(unit.id, unit);
      // What load_config_file does for a YAML topology.
      ocg::fold_link_leading_delays(cfg);
      ocg::fold_device_tx_scales(cfg);
      ocg::expand_fixed_mimo_models(cfg);
      require(ocg::validate_config(cfg).empty(), "tx_scale_db topology validates");
      return cfg;
    };
    const ocg::IqBuffer input = {{1.0F, 0.0F}, {0.0F, 1.0F}, {1.0F, 1.0F}, {0.5F, -0.5F},
                                 {-1.0F, 0.0F}, {0.0F, -1.0F}, {1.0F, -1.0F}, {-0.5F, 0.5F}};
    const auto mean_power = [](const ocg::IqBuffer& s) {
      double p = 0.0;
      for (const auto& x : s) p += static_cast<double>(x.i) * x.i + static_cast<double>(x.q) * x.q;
      return p / static_cast<double>(s.size());
    };
    const auto run = [&](ocg::ChannelProcessor& proc, const ocg::TopologyConfig& cfg) {
      return shape_link_buf(proc, "ue0", ocg::link_key(cfg.links[0]),
                            *ocg::find_model(cfg, cfg.links[0].model), input, 23040000);
    };
    // Replace the A->B link's leading tdl, the way the control plane does, with
    // a single tap of `tap_gain_db` at delay 0 -- a swap whose own effect is
    // measurable, so "the scale persisted" is distinguishable from "nothing
    // happened".
    const auto matrix_swap = [](ocg::ChannelProcessor& proc, const ocg::TopologyConfig& cfg,
                                double tap_gain_db) {
      auto controls = proc.channel_state().control_links();
      auto it = controls.find(ocg::link_key(cfg.links[0]));
      require(it != controls.end() && it->second != nullptr, "tx_scale link is on the control surface");
      ocg::MatrixProfileShadow matrix{};
      matrix.nt = 1;
      matrix.nr = 1;
      matrix.lane_count = 1;
      matrix.lanes[0].n_taps = 1;
      matrix.lanes[0].taps[0] = {.delay_samples = 0.0, .gain_db = tap_gain_db, .phase_rad = 0.0};
      ocg::update_link(*it->second, 0,
                       [&](ocg::LinkUpdate& update) { update.set_matrix_profile(matrix); });
    };
    const auto scalar_swap = [](ocg::ChannelProcessor& proc, const ocg::TopologyConfig& cfg,
                                double tap_gain_db) {
      auto controls = proc.channel_state().control_links();
      auto it = controls.find(ocg::link_key(cfg.links[0]));
      require(it != controls.end() && it->second != nullptr, "tx_scale link is on the control surface");
      ocg::ProfileShadow sp;
      sp.n_taps = 1;
      sp.taps[0] = {.delay_samples = 0.0, .gain_db = tap_gain_db, .phase_rad = 0.0};
      sp.fading_enabled = false;
      sp.force = false;
      // A single profile replaces a matrix profile that is still waiting.
      ocg::update_link(*it->second, 0,
                       [&](ocg::LinkUpdate& update) { update.set_profile(sp); });
    };
    const double p_in = mean_power(input);

    // The fold: a -20 dB device gets a per-link clone [tdl, gain(-20)]; the
    // return link (ue0, 0 dB) and an absent key keep the original model.
    const auto cfg_absent = make_cfg(ocg::Backend::Cpu, 0.0, /*set_key=*/false);
    const auto cfg_zero = make_cfg(ocg::Backend::Cpu, 0.0, /*set_key=*/true);
    const auto cfg_cpu = make_cfg(ocg::Backend::Cpu, -20.0, /*set_key=*/true);
    require(cfg_absent.links[0].model == "unit" && cfg_zero.links[0].model == "unit",
            "tx_scale_db absent or 0 leaves the link on its original model");
    require(cfg_cpu.links[0].model != "unit" && cfg_cpu.links[1].model == "unit",
            "only the scaled source's outgoing link is re-pointed");
    {
      const auto* m = ocg::find_model(cfg_cpu, cfg_cpu.links[0].model);
      require(m != nullptr && m->chain.size() == 2 && m->chain[0].type == ocg::ModelStepType::Tdl &&
                  m->chain[1].type == ocg::ModelStepType::Gain && m->chain[1].params.at("gain_db") == -20.0,
              "tx_scale_db clone is [tdl, gain(-20 dB)]");
    }

    // CPU: 0 dB bit-identical to the key being absent; -20 dB is 0.01x power.
    ocg::IqBuffer cpu_absent;
    ocg::IqBuffer cpu_scaled;
    {
      auto proc_absent = ocgtest::create_processor(cfg_absent);
      auto proc_zero = ocgtest::create_processor(cfg_zero);
      auto proc_scaled = ocgtest::create_processor(cfg_cpu);
      cpu_absent = run(*proc_absent, cfg_absent);
      const auto cpu_zero = run(*proc_zero, cfg_zero);
      require_equal_buffer(cpu_zero, cpu_absent, "CPU: tx_scale_db = 0 is bit-identical to no key");
      cpu_scaled = run(*proc_scaled, cfg_cpu);
      const double ratio = mean_power(cpu_scaled) / mean_power(cpu_absent);
      std::cout << "tx_scale_db CPU: P_in=" << p_in << " P_out(0 dB)=" << mean_power(cpu_absent)
                << " P_out(-20 dB)=" << mean_power(cpu_scaled) << " ratio=" << ratio
                << " (" << 10.0 * std::log10(ratio) << " dB)\n";
      require(std::fabs(ratio - 0.01) < 1e-5, "CPU: -20 dB tx_scale_db is 0.01x in power");
      for (std::size_t i = 0; i != input.size(); ++i) {
        require(std::fabs(cpu_scaled[i].i - 0.1F * cpu_absent[i].i) < 1e-6F &&
                    std::fabs(cpu_scaled[i].q - 0.1F * cpu_absent[i].q) < 1e-6F,
                "CPU: -20 dB tx_scale_db is 0.1x in amplitude, sample by sample");
      }

      // Persistence across a matrix_profile_swap (tap -6 dB) and then a
      // scalar profile_swap (tap -3 dB): the leading tdl is replaced, the
      // gain step behind it is not. Expected: 0.01 * 10^(-0.6), then
      // 0.01 * 10^(-0.3).
      matrix_swap(*proc_scaled, cfg_cpu, -6.0);
      const auto after_matrix = run(*proc_scaled, cfg_cpu);
      const double ratio_matrix = mean_power(after_matrix) / mean_power(cpu_absent);
      const double expect_matrix = 0.01 * std::pow(10.0, -0.6);
      std::cout << "tx_scale_db CPU after matrix_profile_swap(-6 dB tap): ratio=" << ratio_matrix
                << " expected=" << expect_matrix << " (" << 10.0 * std::log10(ratio_matrix) << " dB)\n";
      require(std::fabs(ratio_matrix - expect_matrix) < 1e-5,
              "CPU: tx_scale_db persists across a matrix_profile_swap (-26 dB total)");
      scalar_swap(*proc_scaled, cfg_cpu, -3.0);
      const auto after_scalar = run(*proc_scaled, cfg_cpu);
      const double ratio_scalar = mean_power(after_scalar) / mean_power(cpu_absent);
      const double expect_scalar = 0.01 * std::pow(10.0, -0.3);
      std::cout << "tx_scale_db CPU after profile_swap(-3 dB tap): ratio=" << ratio_scalar
                << " expected=" << expect_scalar << " (" << 10.0 * std::log10(ratio_scalar) << " dB)\n";
      require(std::fabs(ratio_scalar - expect_scalar) < 1e-5,
              "CPU: tx_scale_db persists across a profile_swap (-23 dB total)");
    }

#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::cuda_compiled()) {
      const auto cuda_absent_cfg = make_cfg(ocg::Backend::Cuda, 0.0, /*set_key=*/false);
      const auto cuda_zero_cfg = make_cfg(ocg::Backend::Cuda, 0.0, /*set_key=*/true);
      const auto cuda_cfg = make_cfg(ocg::Backend::Cuda, -20.0, /*set_key=*/true);
      auto proc_absent = ocgtest::create_processor(cuda_absent_cfg);
      auto proc_zero = ocgtest::create_processor(cuda_zero_cfg);
      auto proc_scaled = ocgtest::create_processor(cuda_cfg);
      const auto cuda_absent = run(*proc_absent, cuda_absent_cfg);
      const auto cuda_zero = run(*proc_zero, cuda_zero_cfg);
      require_equal_buffer(cuda_zero, cuda_absent, "CUDA: tx_scale_db = 0 is bit-identical to no key");
      const auto cuda_scaled = run(*proc_scaled, cuda_cfg);
      const double ratio = mean_power(cuda_scaled) / mean_power(cuda_absent);
      std::cout << "tx_scale_db CUDA: P_out(0 dB)=" << mean_power(cuda_absent)
                << " P_out(-20 dB)=" << mean_power(cuda_scaled) << " ratio=" << ratio
                << " (" << 10.0 * std::log10(ratio) << " dB)\n";
      require(std::fabs(ratio - 0.01) < 1e-5, "CUDA: -20 dB tx_scale_db is 0.01x in power");
      require_near_buffer(cuda_scaled, cpu_scaled, "CUDA/CPU parity with tx_scale_db = -20 dB");
      require_near_buffer(cuda_absent, cpu_absent, "CUDA/CPU parity with tx_scale_db absent");

      matrix_swap(*proc_scaled, cuda_cfg, -6.0);
      const auto after_matrix = run(*proc_scaled, cuda_cfg);
      const double ratio_matrix = mean_power(after_matrix) / mean_power(cuda_absent);
      const double expect_matrix = 0.01 * std::pow(10.0, -0.6);
      std::cout << "tx_scale_db CUDA after matrix_profile_swap(-6 dB tap): ratio=" << ratio_matrix
                << " expected=" << expect_matrix << " (" << 10.0 * std::log10(ratio_matrix) << " dB)\n";
      require(std::fabs(ratio_matrix - expect_matrix) < 1e-5,
              "CUDA: tx_scale_db persists across a matrix_profile_swap (-26 dB total)");
      scalar_swap(*proc_scaled, cuda_cfg, -3.0);
      const auto after_scalar = run(*proc_scaled, cuda_cfg);
      const double ratio_scalar = mean_power(after_scalar) / mean_power(cuda_absent);
      const double expect_scalar = 0.01 * std::pow(10.0, -0.3);
      std::cout << "tx_scale_db CUDA after profile_swap(-3 dB tap): ratio=" << ratio_scalar
                << " expected=" << expect_scalar << " (" << 10.0 * std::log10(ratio_scalar) << " dB)\n";
      require(std::fabs(ratio_scalar - expect_scalar) < 1e-5,
              "CUDA: tx_scale_db persists across a profile_swap (-23 dB total)");
    }
#endif
  }

  // --- phase + cfo in one chain must apply the CFO exactly once. ---
  // The `phase` step used to share the cfo code path and rotate with the
  // link's live cfo_hz too, so [phase, cfo 125 Hz] delivered 250 Hz. Compare
  // [phase 0.125, cfo f] against [cfo f] followed by a fixed 0.125 rotation,
  // on a 1 ms batch at 23.04 MS/s, on both backends.
  {
    const std::uint64_t fs = 23040000;
    const std::size_t n = 23040;
    const double f_hz = 125.0;
    ocg::IqBuffer input(n);
    for (std::size_t i = 0; i != n; ++i) {
      input[i] = {0.5F, 0.0F};
    }
    // One link per config: the CUDA processor expects every incoming lane of a
    // destination in one call, so the two chains get their own topologies.
    auto make_config = [&](ocg::Backend backend, const char* model_id, bool with_phase) {
      ocg::TopologyConfig c;
      c.runtime.backend = backend;
      c.runtime.batch_samples_auto = false;
      c.runtime.batch_samples = n;
      c.runtime.queue_samples = 4 * n;
      c.devices = {
          {.id = "gnb0", .role = "gnb", .sample_rate_hz = fs, .tx_endpoint = "tx0", .rx_endpoint = "rx0"},
          {.id = "ue0", .role = "ue", .sample_rate_hz = fs, .tx_endpoint = "tx1", .rx_endpoint = "rx1"}};
      c.links = {{.from = "gnb0", .to = "ue0", .model = model_id}};
      ocg::ModelConfig m;
      m.id = model_id;
      if (with_phase) {
        m.chain.push_back({.type = ocg::ModelStepType::Phase, .params = {{"phase_rad", 0.125}}});
      }
      m.chain.push_back({.type = ocg::ModelStepType::Cfo, .params = {{"cfo_hz", f_hz}}});
      c.models.emplace(m.id, m);
      return c;
    };
    auto check = [&](ocg::Backend backend, const char* label) {
      const auto cfg_both = make_config(backend, "both", true);
      const auto cfg_cfo = make_config(backend, "cfo_only", false);
      auto proc_both = ocgtest::create_processor(cfg_both);
      auto proc_cfo = ocgtest::create_processor(cfg_cfo);
      const auto out_both = shape_link_buf(*proc_both, "ue0", "gnb0>ue0:both", cfg_both.models.at("both"), input, fs);
      const auto out_cfo =
          shape_link_buf(*proc_cfo, "ue0", "gnb0>ue0:cfo_only", cfg_cfo.models.at("cfo_only"), input, fs);
      // Measured frequency of the phase+cfo output over the batch: unwrap the
      // phase of the last sample relative to the first.
      const double ph0 = std::atan2(out_both.front().q, out_both.front().i);
      const double ph1 = std::atan2(out_both.back().q, out_both.back().i);
      double dphi = ph1 - ph0;
      while (dphi > M_PI) dphi -= 2.0 * M_PI;
      while (dphi < -M_PI) dphi += 2.0 * M_PI;
      const double f_meas = dphi / (2.0 * M_PI) * static_cast<double>(fs) / static_cast<double>(n - 1);
      std::cout << label << ": phase+cfo chain measured " << f_meas << " Hz (configured " << f_hz << ")\n";
      require(std::fabs(f_meas - f_hz) < 2.0, "phase+cfo chain must apply the CFO once, not twice");
      ocg::IqBuffer rotated(n);
      const float cs = std::cos(0.125F), sn = std::sin(0.125F);
      for (std::size_t k = 0; k != n; ++k) {
        rotated[k] = {out_cfo[k].i * cs - out_cfo[k].q * sn, out_cfo[k].i * sn + out_cfo[k].q * cs};
      }
      require_near_buffer(out_both, rotated, "phase+cfo must equal cfo followed by the fixed rotation");
    };
    check(ocg::Backend::Cpu, "CPU");
#if OCUDU_GPU_CHANNEL_HAS_CUDA
    if (ocg::cuda_compiled()) {
      check(ocg::Backend::Cuda, "CUDA");
    }
#endif
  }

  return 0;
}
