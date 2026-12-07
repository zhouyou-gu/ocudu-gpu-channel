#include "ocudu_gpu_channel/cpu_backend.h"
#include "ocudu_gpu_channel/correlation.h"
#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/delay.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <iostream>
#include <numbers>
#include <stdexcept>

namespace ocg {
namespace {

double param_or(const ModelStep& step, const std::string& name, double fallback)
{
  auto it = step.params.find(name);
  return it == step.params.end() ? fallback : it->second;
}

double estimate_average_power(std::span<const IqSample> input)
{
  if (input.empty()) {
    return 0.0;
  }
  double sum = 0.0;
  for (const auto& sample : input) {
    sum += power(sample);
  }
  return sum / static_cast<double>(input.size());
}

} // namespace

// Thin wrapper around the shared `prepare_tdl_state` helper in delay.h --
// kept as a private static so the StepState type stays encapsulated. The
// helper sizes `tdl_polyphase` and the cross-slot `delay_line` ring; no tap
// data is cached here because the kernel reads `step.taps` directly from the
// owning ModelConfig at runtime. When the step has a fading sub-config, also
// draws the deterministic Jakes sub-ray angles / phases / LOS phases into
// state.tdl_fading via the same seed both backends use.
void CpuChannelProcessor::prepare_tdl_step(StepState& state, const ModelStep& step,
                                            std::uint64_t fading_seed)
{
  prepare_tdl_state(step.taps, state.tdl_polyphase, state.delay_line);
  prepare_tdl_fading_state(step, fading_seed, state.tdl_fading);
}

CpuChannelProcessor::LinkState& CpuChannelProcessor::ensure_link_state(const std::string& key,
                                                                       const ModelConfig& model,
                                                                       std::size_t sample_count,
                                                                       const LaneIdentity& identity,
                                                                       bool receiver_row)
{
  auto it = states_.find(key);
  if (it == states_.end()) {
    // Lazy creation only happens for single-shot use; the broker preallocates
    // every link in prepare() so process_superposition() never inserts
    // concurrently. try_emplace() default-constructs LinkState in place —
    // required since LinkState contains a non-movable BrokerLinkControl.
    it = states_.try_emplace(key).first;
  }

  LinkState& state = it->second;
  if (state.channel == nullptr) {
    // Bound once, when the state is created. A later call cannot rebind it: a
    // lane belongs to the link it was prepared under, and re-pointing it
    // mid-run is exactly the drift this design removes.
    if (receiver_row) {
      ReceiverRowChannel& row = rx_row_channels_[key];
      row.lane.link = &row.link;
      state.channel = &row.lane;
    } else {
      state.channel = &channel_state_.register_lane(key, identity.physical_link_key,
                                                    identity.lane_index(), identity.lane_count());
    }
    const auto los = lane_los_coefficients(model.los_matrix, identity.nt, identity.nr);
    const CplxD coefficient = los[static_cast<std::size_t>(state.channel->lane_index)];
    state.los_coefficient = std::complex<float>(static_cast<float>(coefficient.real()),
                                                static_cast<float>(coefficient.imag()));
  }
  if (state.scratch_a.size() < sample_count) {
    state.scratch_a.resize(sample_count);
    state.scratch_b.resize(sample_count);
  }
  if (state.steps.size() != model.chain.size()) {
    state.steps.assign(model.chain.size(), StepState{});
    // M2: the stochastic channel belongs to the physical link. Its seed is
    // derived once here, and each lane's realisation is derived from it and
    // the lane's (rx_port, tx_port) position -- so two lanes of one link are
    // independent draws of the same link, not two unrelated links.
    const std::uint64_t link_seed = physical_link_seed(identity.physical_link_key);
    for (std::size_t i = 0; i != state.steps.size(); ++i) {
      state.steps[i].rng.seed(static_cast<unsigned>(std::hash<std::string>{}(key + ":" + std::to_string(i))));
      if (model.chain[i].type == ModelStepType::Tdl) {
        // The CUDA backend derives the seed through the same two functions,
        // so both backends draw the same Jakes sub-ray angles for a lane.
        prepare_tdl_step(state.steps[i], model.chain[i],
                         lane_fading_seed(link_seed, identity.rx_port, identity.tx_port,
                                          static_cast<int>(i)));
      }
    }
    // The values the chain reads start from the configuration. They come from
    // the lane's OWN model: a fixed_mimo lane runs a clone whose taps carry
    // that lane's matrix coefficient.
    ChannelStateManager::load_lane(
        *state.channel,
        populate_mutable_params_from_yaml(model, /*reference_power=*/0.0, /*sample_rate_hz=*/0),
        model, identity.rx_port, identity.fixed_matrix);

    PhysicalLinkRuntime& link = *state.channel->link;
    // A tap profile can take effect only on a chain that starts with a tdl
    // step. The control server checks a request against this.
    link.control.chain_has_leading_tdl =
        !model.chain.empty() && model.chain.front().type == ModelStepType::Tdl;
    link.control.fading_taps_hint =
        link.control.chain_has_leading_tdl && model.chain.front().fading_enabled
            ? static_cast<int>(model.chain.front().taps.size())
            : 0;

    // v2.2 follow-on: write per-link hints for the control plane's
    // warmup-cap check. dl_size_samples_hint is the leading tdl
    // step's delay_line size (0 if no leading tdl); slot_count_hint
    // is the per-slot sample count this link receives.
    if (link.control.chain_has_leading_tdl && !state.steps.empty()) {
      link.control.dl_size_samples_hint =
          static_cast<int>(state.steps.front().delay_line.size());
    }
    link.control.slot_count_hint = static_cast<int>(sample_count);
    // M4.4: the control thread validates a correlation swap's dimensions
    // against these, and neither may change at runtime.
    link.control.nt_hint = identity.nt;
    link.control.nr_hint = identity.nr;
    link.control.correlation_declared = model.spatial_correlation.declared;
  }
  return state;
}

void CpuChannelProcessor::refresh_lane_grids(LinkState& state, const ModelConfig& model,
                                             std::size_t count, std::uint64_t sample_rate_hz)
{
  PhysicalLinkRuntime& link = *state.channel->link;
  const int lane_index = state.channel->lane_index;
  link.fading.reshape(
      static_cast<std::size_t>(std::max(state.channel->lane_count, lane_index + 1)),
      model.chain.size());
  auto& per_step = link.fading.lane_grids[static_cast<std::size_t>(lane_index)];
  for (std::size_t i = 0; i != model.chain.size(); ++i) {
    // Time comes from the link's clock, so every lane of the link builds its
    // grid against the same origin -- the property M2.3 made structural, now
    // relied on by a step that reads several lanes at once.
    generate_fading_grid(state.steps[i].tdl_fading, model.chain[i].taps.size(), count,
                         sample_rate_hz, link.clock.slot_start_samples, per_step[i]);
  }
  link.fading.lane_ready[static_cast<std::size_t>(lane_index)] = 1;
}

void CpuChannelProcessor::prepare(const TopologyConfig& config)
{
  if (config.runtime.cpu_threads == 0) {
    throw std::invalid_argument("runtime.cpu_threads must be greater than zero");
  }
  sample_executor_ = config.runtime.cpu_threads > 1
      ? std::make_unique<SampleExecutor>(config.runtime.cpu_threads) : nullptr;
  // State is keyed by the SAME resolved lane table the broker drives serves
  // from, so a key can never be missing at serve time -- process_superposition
  // must never insert into the map concurrently.
  const ResolvedTopology resolved = resolve_topology(config);

  std::map<std::string, const ResolvedNode*> node_by_id;
  for (const auto& node : resolved.nodes) {
    node_by_id.emplace(node.id, &node);
  }

  channel_state_.configure_pruning(config.runtime.prune_threshold_db,
                                   config.runtime.prune_hysteresis_db,
                                   config.runtime.prune_fold_to_awgn);
  for (const auto& node : resolved.nodes) {
    channel_state_.register_node(node.id);
  }

  for (const auto& lane : resolved.lanes) {
    const auto* model = find_model(config, lane.model_id);
    auto destination = node_by_id.find(lane.dst_node);
    if (model == nullptr || destination == node_by_id.end()) {
      continue;
    }
    const std::size_t count =
        resolve_batch_samples(config.runtime, destination->second->sample_rate_hz);
    // The lane's own model is a clone that no longer declares the matrix, so
    // the link's model is asked.
    const auto* link_model = lane.link_index < config.links.size()
        ? find_model(config, config.links[lane.link_index].model)
        : nullptr;
    ensure_link_state(
        lane.key, *model, count,
        LaneIdentity{.physical_link_key = lane.physical_link_key,
                     .rx_port = lane.rx_port,
                     .tx_port = lane.tx_port,
                     .nt = lane.nt,
                     .nr = lane.nr,
                     .fixed_matrix = link_model != nullptr && link_model->fixed_mimo_declared});
  }

  // M3.4: one mixing matrix per physical link. Built here, from the resolver's
  // per-link lane grouping, so the backend never derives its own view of which
  // lanes belong together.
  for (const auto& group : resolved.link_groups) {
    int first_live = -1;
    for (int position : group.lane_index) {
      if (position >= 0) {
        first_live = position;
        break;
      }
    }
    if (first_live < 0) {
      continue;
    }
    const auto* model = find_model(config, resolved.lanes[static_cast<std::size_t>(first_live)].model_id);
    if (model == nullptr) {
      continue;
    }
    auto& fading = channel_state_.link(group.physical_link_key).fading;
    fading.lanes = group.nt * group.nr;
    fading.mixing.clear();
    if (!model->spatial_correlation.declared ||
        model->spatial_correlation.kind == SpatialCorrelationKind::Iid) {
      continue; // iid links skip the mixing entirely
    }
    std::vector<CplxD> mixing;
    std::string error;
    if (!lane_mixing_matrix(model->spatial_correlation, group.nt, group.nr, mixing, error)) {
      // validate_config runs the same factorisation, so reaching here means a
      // programmatic config that never went through it.
      throw std::runtime_error("link " + group.physical_link_key + ": " + error);
    }
    fading.mixing.assign(mixing.size(), std::complex<float>{0.0F, 0.0F});
    for (std::size_t k = 0; k != mixing.size(); ++k) {
      fading.mixing[k] = std::complex<float>(static_cast<float>(mixing[k].real()),
                                             static_cast<float>(mixing[k].imag()));
    }
  }

  // Receiver-model state, one entry per output ROW. Sibling rows must not share
  // the receiver chain's CFO phase and delay line; at Nr = 1 rx_state_key still
  // yields the pre-M1 "<node>>rx".
  for (const auto& node : resolved.nodes) {
    if (node.rx_model.empty()) {
      continue;
    }
    const auto* model = find_model(config, node.rx_model);
    if (model == nullptr) {
      continue;
    }
    const std::size_t count = resolve_batch_samples(config.runtime, node.sample_rate_hz);
    const int nr = static_cast<int>(node.rx_ports.size());
    for (int r = 0; r != nr; ++r) {
      // A receiver model is not carried by any link, so the row's own state
      // key is its stochastic identity, and the row index is its position:
      // sibling rows draw independently, as they must.
      const std::string key = rx_state_key(node.id, r, nr);
      // Each row's key already separates it from its siblings, so the row is a
      // single-lane link of its own. Passing r as a lane index here would point
      // at a row this link does not have.
      ensure_link_state(key, *model, count, LaneIdentity{.physical_link_key = key},
                        /*receiver_row=*/true);
    }
  }
}

void CpuChannelProcessor::apply_chain_to_link(LinkState& state,
                                              const ModelConfig& model,
                                              std::span<const IqSample> input,
                                              std::span<IqSample> output,
                                              std::uint64_t sample_rate_hz,
                                              double extra_awgn_noise_power)
{
  if (output.size() != input.size()) {
    throw std::runtime_error("apply_chain_to_link input and output sizes must match");
  }
  if (input.empty()) {
    return;
  }
  const MutableParams& live = state.channel->live;
  const PhysicalLinkRuntime& link = *state.channel->link;
  const int lane_index = state.channel->lane_index;

  std::copy(input.begin(), input.end(), state.scratch_a.begin());
  std::span<IqSample> current(state.scratch_a.data(), input.size());
  std::span<IqSample> next(state.scratch_b.data(), input.size());

  for (std::size_t step_index = 0; step_index != model.chain.size(); ++step_index) {
    const auto& step = model.chain[step_index];
    StepState& step_state = state.steps[step_index];

    switch (step.type) {
      case ModelStepType::PathLoss: {
        // Phase 3 C2a: path_loss_db sourced from per-link `live` (populated
        // from YAML at prepare; will be overwritten by snap-from-shadow in
        // C2b once the control plane is wired).
        const float factor = static_cast<float>(std::pow(10.0, -live.path_loss_db / 20.0));
        for (std::size_t i = 0; i != current.size(); ++i) {
          next[i] = scale(current[i], factor);
        }
        break;
      }
      case ModelStepType::Gain: {
        // Constant YAML scale (carries DeviceConfig::tx_scale_db after the
        // load-time fold). Deliberately NOT sourced from `live`: a runtime
        // path_loss_db update or a profile swap must leave it untouched.
        const float factor = static_cast<float>(std::pow(10.0, param_or(step, "gain_db", 0.0) / 20.0));
        for (std::size_t i = 0; i != current.size(); ++i) {
          next[i] = scale(current[i], factor);
        }
        break;
      }
      case ModelStepType::Awgn: {
        // v1-fin-A: AWGN with two source modes.
        //   - explicit `noise_power`: an absolute knob, independent of
        //     input power. Stays YAML-only; not runtime-mutable in v1
        //     because the runtime control plane works in dB-relative
        //     terms and absolute power lacks a meaningful unit at the
        //     control surface.
        //   - implicit `snr_db`: relative to measured input power.
        //     Sourced from per-link `live.awgn_snr_db` and IS runtime-
        //     mutable. σ derives per slot from current power + live SNR.
        double noise_power = param_or(step, "noise_power", -1.0);
        if (noise_power < 0.0) {
          const double snr_db = static_cast<double>(live.awgn_snr_db);
          noise_power = estimate_average_power(current) /
                        std::pow(10.0, snr_db / 10.0);
        } else if (extra_awgn_noise_power > 0.0) {
          noise_power += extra_awgn_noise_power;
          extra_awgn_noise_power = 0.0;
        }
        const double sigma = std::sqrt(std::max(0.0, noise_power) / 2.0);
        const std::normal_distribution<float>::param_type params(0.0F, static_cast<float>(sigma));
        for (std::size_t i = 0; i != current.size(); ++i) {
          next[i] = {current[i].i + step_state.noise(step_state.rng, params),
                     current[i].q + step_state.noise(step_state.rng, params)};
        }
        break;
      }
      case ModelStepType::Phase:
      case ModelStepType::Cfo: {
        // Phase 3 C2a: cfo_hz sourced from per-link `live`. phase_rad stays on
        // the step (not a v1 mutable param). Only a `cfo` step rotates with the
        // link's cfo_hz: a `phase` step is a fixed rotation. Sharing the
        // increment made every chain with both steps apply the CFO twice
        // (configured 125 Hz arrived as 250 Hz at the radios).
        const double fixed_phase = param_or(step, "phase_rad", 0.0);
        const double cfo_hz =
            step.type == ModelStepType::Cfo ? static_cast<double>(live.cfo_hz) : 0.0;
        const double phase_increment =
            sample_rate_hz == 0 ? 0.0 : 2.0 * std::numbers::pi * cfo_hz / static_cast<double>(sample_rate_hz);
        for (std::size_t i = 0; i != current.size(); ++i) {
          next[i] = rotate(current[i], fixed_phase + step_state.phase_rad);
          step_state.phase_rad += phase_increment;
          if (step_state.phase_rad > 2.0 * std::numbers::pi) {
            step_state.phase_rad = std::fmod(step_state.phase_rad, 2.0 * std::numbers::pi);
          }
        }
        break;
      }
      case ModelStepType::Tdl: {
        // Delegated to the shared apply_tdl_step / apply_tdl_step_fading
        // helpers in delay.h so the CPU and CUDA backends call literally the
        // same multi-tap convolution.
        //
        // Phase 3 v1-fin-C: tap 0 is runtime-mutable on this backend too.
        // Build effective_taps each slot by copying step.taps and overriding
        // [0] with values from per-link `live`; mirror that into
        // effective_polyphase (live keeps tap0_delay integer in v1, so
        // polyphase[0] collapses to a unit impulse at i=3). The other taps
        // pass through unchanged from the YAML chain and the cached
        // polyphase. Per-slot copy cost is O(n_taps) ≤ 32 — negligible
        // compared to the per-sample convolution.
        std::vector<ocg::TapSpec> effective_taps;
        std::vector<std::array<float, kTdlFracFilterTaps>> effective_polyphase;

        if (link.live_matrix_profile_active) {
          const auto& matrix = link.live_matrix_profile;
          if (lane_index < 0 || lane_index >= matrix.lane_count) {
            throw std::runtime_error("matrix profile lane index is outside the active matrix");
          }
          const auto& lane_profile = matrix.lanes[lane_index];
          const int n_taps = lane_profile.n_taps;
          effective_taps.resize(static_cast<std::size_t>(n_taps));
          effective_polyphase.resize(static_cast<std::size_t>(n_taps));
          for (int k = 0; k < n_taps; ++k) {
            effective_taps[k] = lane_profile.taps[k];
            const double tau_int = std::floor(effective_taps[k].delay_samples);
            const double frac    = effective_taps[k].delay_samples - tau_int;
            compute_windowed_sinc_taps(frac, effective_polyphase[k]);
          }
        } else if (link.live_profile_active) {
          // v2.0-F3: ALL taps sourced from the live profile. Polyphase
          // recomputed per-tap from each tap's fractional delay so the
          // resulting kernel output matches a fresh prepare with the new
          // profile. CPU↔CUDA parity holds post-warmup because both
          // backends derive polyphase from compute_windowed_sinc_taps.
          const int n_taps = link.live_profile.n_taps;
          effective_taps.resize(static_cast<std::size_t>(n_taps));
          effective_polyphase.resize(static_cast<std::size_t>(n_taps));
          for (int k = 0; k < n_taps; ++k) {
            effective_taps[k] = link.live_profile.taps[k];
            const double tau_int = std::floor(effective_taps[k].delay_samples);
            const double frac    = effective_taps[k].delay_samples - tau_int;
            compute_windowed_sinc_taps(frac, effective_polyphase[k]);
          }
        } else {
          // v1 path: YAML chain + per-tap-0 scalar overrides from `live`.
          effective_taps = step.taps;
          effective_polyphase = step_state.tdl_polyphase;
          if (!effective_taps.empty()) {
            effective_taps[0].delay_samples = static_cast<double>(live.tap0_delay_samples);
            effective_taps[0].gain_db       = static_cast<double>(live.tap0_gain_db);
            effective_taps[0].phase_rad     = static_cast<double>(live.tap0_phase_rad);
            if (effective_taps[0].is_los) {
              effective_taps[0].los_k_db = static_cast<double>(live.los_k_db);
            }
            if (!effective_polyphase.empty()) {
              const double tau_int = std::floor(effective_taps[0].delay_samples);
              const double frac    = effective_taps[0].delay_samples - tau_int;
              compute_windowed_sinc_taps(frac, effective_polyphase[0]);
            }
          }
        }

        if (step.fading_enabled) {
          // Time comes from the physical link, and the same value is handed to
          // every lane of that link this slot. The call does not advance it.
          apply_tdl_step_fading(current.data(), next.data(), current.size(),
                                effective_taps, effective_polyphase,
                                step_state.delay_line, step_state.tdl_fading,
                                sample_rate_hz,
                                link.clock.slot_start_samples,
                                link.fading.lane_grids[static_cast<std::size_t>(lane_index)]
                                                        [step_index],
                                state.los_coefficient, sample_executor_.get());
        } else {
          apply_tdl_step(current.data(), next.data(), current.size(),
                         effective_taps, effective_polyphase,
                         step_state.delay_line, sample_executor_.get());
        }
        break;
      }
    }
    std::swap(current, next);
  }

  std::copy(current.begin(), current.end(), output.begin());
}

void CpuChannelProcessor::process_window(const std::string& dst_key,
                                         ChannelWindow& window,
                                         const std::vector<SuperpositionInput>& inputs,
                                         const ModelConfig* rx_model,
                                         std::uint64_t sample_rate_hz,
                                         std::span<std::span<IqSample>> outputs)
{
  // Reference superposition: shape each incoming lane through its own model,
  // then sum it into the output row its `rx_port` names. The CUDA backend
  // fuses this into one kernel; here it stays a plain loop so it can serve as
  // the correctness reference.
  if (outputs.empty()) {
    return;
  }
  // Every row is one slot of the same window, so they share a length.
  const std::size_t count = outputs[0].size();
  for (const auto& row : outputs) {
    if (row.size() != count) {
      throw std::runtime_error("CPU superposition output rows have unequal lengths");
    }
    std::fill(row.begin(), row.end(), IqSample{});
  }
  if (count == 0) {
    return;
  }
  // Reused across calls on this thread (the broker runs one producer thread
  // per destination node), so a serve does not allocate.
  thread_local IqBuffer scratch;
  if (scratch.size() < count) {
    scratch.resize(count);
  }
  const std::span<IqSample> shaped(scratch.data(), count);

  // Every lane needs its signal-path state. prepare() created them all for the
  // broker; a caller that skipped prepare() gets them here, each lane as its
  // own physical link, which is how the channel state manager registered it.
  thread_local std::vector<LinkState*> lane_states;
  lane_states.clear();
  for (const auto& lane : inputs) {
    if (lane.model == nullptr) {
      throw std::runtime_error("CPU superposition input is malformed");
    }
    lane_states.push_back(&ensure_link_state(lane.link_key, *lane.model, count,
                                             LaneIdentity{.physical_link_key = lane.link_key}));
  }

  // What a link's update means for this backend's signal-path state, applied
  // to EVERY lane of the link in this window. The delay lines are per lane,
  // but the decision was the link's.
  for (std::size_t li = 0; li != window.links.size(); ++li) {
    const WindowLink& link = window.links[li];
    link.runtime->fading.begin_slot();
    if (!link.outcome.history_reset_required && !link.reactivated) {
      continue;
    }
    for (std::size_t k = 0; k != inputs.size(); ++k) {
      if (window.lanes[k].link != li) {
        continue;
      }
      LinkState& state = *lane_states[k];
      if (link.outcome.history_reset_required && !state.steps.empty()) {
        const ProfileShadow* profile = nullptr;
        if (link.runtime->live_matrix_profile_active) {
          profile = &link.runtime->live_matrix_profile.lanes[state.channel->lane_index];
        } else if (link.runtime->live_profile_active) {
          profile = &link.runtime->live_profile;
        }
        if (profile != nullptr) {
          std::vector<TapSpec> taps(profile->taps, profile->taps + profile->n_taps);
          prepare_tdl_state(taps, state.steps.front().tdl_polyphase,
                            state.steps.front().delay_line);
        }
      }
      // A new tap layout and a link returning from pruning both leave samples
      // in the delay lines that no longer belong to the lane's input history.
      for (auto& step : state.steps) {
        std::fill(step.delay_line.begin(), step.delay_line.end(), IqSample{});
      }
    }
  }

  // M3.3 -- generation pass. Every active lane's fading grid for this window
  // is built here, before any lane is shaped, because the cross-lane step
  // below needs all of a link's rows at once.
  for (std::size_t k = 0; k != inputs.size(); ++k) {
    if (window.lanes[k].active) {
      refresh_lane_grids(*lane_states[k], *inputs[k].model, count, sample_rate_hz);
    }
  }

  // M3.4 -- the cross-lane step. Every lane of a link has its independent grid
  // by now; this replaces them with g = L w, so the lane vector has the
  // covariance the topology declared. An iid link returns immediately and its
  // grids are not even read.
  for (const auto& link : window.links) {
    if (link.active) {
      link.runtime->fading.apply_mixing();
    }
  }

  for (std::size_t k = 0; k != inputs.size(); ++k) {
    const auto& lane = inputs[k];
    if (window.lanes[k].needed && lane.samples.size() != count) {
      throw std::runtime_error("CPU superposition input is malformed");
    }
    if (!window.lanes[k].active) {
      // Pruned: its power is already in the row's noise. Its frequency offset
      // is an oscillator that keeps running, so the lane returns at the phase
      // it would have had.
      if (sample_rate_hz != 0) {
        LinkState& state = *lane_states[k];
        const double increment = 2.0 * std::numbers::pi *
                                 static_cast<double>(state.channel->live.cfo_hz) /
                                 static_cast<double>(sample_rate_hz);
        for (std::size_t i = 0; i != lane.model->chain.size(); ++i) {
          if (lane.model->chain[i].type == ModelStepType::Cfo) {
            state.steps[i].phase_rad =
                std::fmod(state.steps[i].phase_rad + increment * static_cast<double>(count),
                          2.0 * std::numbers::pi);
          }
        }
      }
      continue;
    }
    apply_chain_to_link(*lane_states[k], *lane.model, lane.samples, shaped, sample_rate_hz);
    const std::span<IqSample> row = outputs[static_cast<std::size_t>(lane.rx_port)];
    for (std::size_t s = 0; s != count; ++s) {
      row[s] += scratch[s];
    }
  }
  // Receiver model (noise floor) applied once per row to that row's sum, each
  // row against its OWN state so sibling rows do not share the receiver chain's
  // CFO phase and delay line. At Nr = 1 the key is the pre-M1 "<node>>rx".
  if (rx_model != nullptr) {
    const int nr = static_cast<int>(outputs.size());
    for (int r = 0; r != nr; ++r) {
      const std::span<IqSample> row = outputs[static_cast<std::size_t>(r)];
      const std::span<const IqSample> summed(row.data(), row.size());
      const std::string key = rx_state_key(dst_key, r, nr);
      LinkState& rx_state = ensure_link_state(key, *rx_model, count,
                                              LaneIdentity{.physical_link_key = key},
                                              /*receiver_row=*/true);
      PhysicalLinkRuntime& rx_link = *rx_state.channel->link;
      rx_link.fading.begin_slot();
      refresh_lane_grids(rx_state, *rx_model, count, sample_rate_hz);
      apply_chain_to_link(rx_state, *rx_model, summed, row, sample_rate_hz,
                          window.extra_noise_by_row[static_cast<std::size_t>(r)]);
      // A receiver row is not a physical link: no channel update can name it,
      // so it has no update to take and no telemetry to publish. Only its
      // clock moves.
      rx_link.clock.slot_start_samples += count;
    }
  }

  double mean_folded_noise = 0.0;
  for (double extra : window.extra_noise_by_row) {
    mean_folded_noise += extra;
  }
  if (!window.extra_noise_by_row.empty()) {
    mean_folded_noise /= static_cast<double>(window.extra_noise_by_row.size());
  }
  {
    std::lock_guard<std::mutex> lock(timings_mutex_);
    last_timings_.active_lanes = window.active_lanes;
    last_timings_.total_lanes = inputs.size();
    last_timings_.folded_noise_power = mean_folded_noise;
  }
}

std::unordered_map<std::string, BrokerLinkControl*>
CpuChannelProcessor::collect_control_links()
{
  // Receiver-model rows are absent because they are not physical links: they
  // are kept outside the channel state manager.
  return channel_state_.control_links();
}

} // namespace ocg
