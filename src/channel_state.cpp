#include "ocudu_gpu_channel/channel_state.h"

#include "ocudu_gpu_channel/correlation.h"
#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/processing.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <stdexcept>

namespace ocg {

void ChannelStateManager::configure_pruning(std::optional<double> threshold_db,
                                            bool fold_to_awgn)
{
  if (threshold_db && !std::isfinite(*threshold_db)) {
    throw std::invalid_argument("runtime.prune_threshold_db must be finite");
  }
  if (fold_to_awgn && !threshold_db) {
    throw std::invalid_argument("runtime.prune_fold_to_awgn requires runtime.prune_threshold_db");
  }
  prune_threshold_db_ = threshold_db;
  prune_fold_to_awgn_ = fold_to_awgn;
}

void ChannelStateManager::load_tx_powers(const TopologyConfig& config, const ResolvedTopology& topology)
{
  if (!folding()) return;
  for (const auto& lane : topology.lanes) {
    const auto* tx = find_device(config, lane.src_device);
    if (!tx || !tx->tx_mean_power || !std::isfinite(*tx->tx_mean_power) || *tx->tx_mean_power < 0.0) {
      throw std::invalid_argument("TX port " + lane.src_device + " requires finite, nonnegative tx_mean_power");
    }
    lanes_.at(lane.key).tx_mean_power = tx->tx_mean_power;
  }
}

LaneChannelState& ChannelStateManager::register_lane(const std::string& lane_key,
                                                     const std::string& physical_link_key,
                                                     int lane_index, int lane_count)
{
  LaneChannelState& lane = lanes_[lane_key];
  if (lane.link == nullptr) {
    lane.link = &links_[physical_link_key];
    lane.lane_index = lane_index;
    lane.lane_count = lane_count;
    lane.corr_weights = lane.link->fading.edge_weights(lane_index);
  }
  return lane;
}

void ChannelStateManager::load_lane(LaneChannelState& lane, const MutableParams& configured,
                                    const ModelConfig& model, int rx_port, bool fixed_matrix)
{
  lane.live = configured;
  lane.own_tap0 = fixed_matrix;
  lane.through_delay = 0;
  for (std::size_t i = 0; i < model.chain.size(); ++i) {
    if (model.chain[i].type == ModelStepType::Tdl) lane.through_delay = i + 1;
  }
  PhysicalLinkRuntime& link = *lane.link;
  BrokerLinkControl& ctl = link.control;
  const std::lock_guard<std::mutex> lock(ctl.mutex);
  ctl.fixed_mimo_declared = fixed_matrix;
  if (ctl.seqno.load() == 0) {
    link.live = configured;
    ctl.shadow = configured;
  }

  const auto index = static_cast<std::size_t>(lane.lane_index);
  const std::size_t lanes =
      std::max(static_cast<std::size_t>(std::max(lane.lane_count, 0)), index + 1);
  if (ctl.lane_gain_models.size() < lanes) {
    ctl.lane_gain_models.resize(lanes);
    ctl.shadow_lane_gain.resize(lanes, 0.0);
    link.lane_gain.resize(lanes, 0.0);
  }
  ctl.lane_gain_models[index] = lane_gain_model(model, rx_port);
  ctl.lane_gain_models[index].own_tap0 = fixed_matrix;
  // The lane's gain in effect, from its own configured values: lanes of one
  // link can start with different tap weights.
  const LinkTaps live_taps = link.live_matrix_profile_active ? LinkTaps::MatrixProfile
                             : link.live_profile_active      ? LinkTaps::Profile
                                                             : LinkTaps::Configured;
  link.lane_gain[index] = lane_power_gain(
      ctl.lane_gain_models[index], configured,
      lane_profile(live_taps, link.live_profile, link.live_matrix_profile, lane.lane_index));
  link.gain_db = link_gain_db(ctl.lane_gain_models, link.lane_gain);
  refresh_shadow_gain(ctl);
}

void ChannelStateManager::load_correlation(const std::string& physical_link_key,
                                           const SpatialCorrelationConfig& correlation,
                                           int nt, int nr)
{
  PhysicalLinkRuntime& runtime = links_[physical_link_key];
  auto& fading = runtime.fading;
  fading.lanes = nt * nr;
  fading.mixing.clear();
  if (correlation.declared && correlation.kind != SpatialCorrelationKind::Iid) {
    std::vector<CplxD> mixing;
    std::string error;
    if (!lane_mixing_matrix(correlation, nt, nr, mixing, error)) {
      throw std::runtime_error("link " + physical_link_key + ": " + error);
    }
    fading.mixing.assign(mixing.size(), std::complex<float>{0.0F, 0.0F});
    for (std::size_t k = 0; k != mixing.size(); ++k) {
      fading.mixing[k] = std::complex<float>(static_cast<float>(mixing[k].real()),
                                             static_cast<float>(mixing[k].imag()));
    }
  }
  for (auto& [key, lane] : lanes_) {
    if (lane.link == &runtime) {
      lane.corr_weights = fading.edge_weights(lane.lane_index);
    }
  }
}

PhysicalLinkRuntime& ChannelStateManager::link(const std::string& physical_link_key)
{
  return links_[physical_link_key];
}

void ChannelStateManager::register_node(const std::string& node_key)
{
  nodes_.try_emplace(node_key);
}

ChannelStateManager::NodeState& ChannelStateManager::node_state(const std::string& node_key)
{
  auto it = nodes_.find(node_key);
  if (it == nodes_.end()) {
    // Only a caller that skipped prepare() gets here, and such a caller runs
    // on one thread.
    it = nodes_.try_emplace(node_key).first;
  }
  return it->second;
}

void ChannelStateManager::set_node_clocks(const std::string& node_key, NodeClocks clocks)
{
  NodeState& node = node_state(node_key);
  if (node.clock.load() != 0) {
    throw std::logic_error("a channel state manager times one run, and node " + node_key +
                           " has already had a window");
  }
  if (clocks.gpu_selection) node.window.available.reserve(clocks.arrival.size());
  node.window_limit.store(clocks.longest_window);
  node.limits = std::move(clocks);
  node.has_limits = true;
}

void ChannelStateManager::set_window_limit(const std::string& node_key, std::size_t limit)
{
  auto& node = nodes_.at(node_key);
  if (!limit || limit > node.limits.longest_window) {
    throw std::invalid_argument("window limit outside the configured batch for " + node_key);
  }
  node.window_limit.store(limit);
}

void ChannelStateManager::release_node_clocks(const std::string& node_key)
{
  NodeState& node = node_state(node_key);
  node.limits = NodeClocks{};
  node.has_limits = false;
}

const SampleClock& ChannelStateManager::node_clock(const std::string& node_key) const
{
  return nodes_.at(node_key).clock;
}

void ChannelStateManager::serve_receiver(ChannelProcessor& processor, const std::string& node,
                                         std::vector<SuperpositionInput>& inputs, const ModelConfig* rx_model,
                                         std::uint64_t rate, std::span<std::span<IqSample>> outputs,
                                         bool indexed, const ReceiverIo& io)
{
  ChannelWindow* opened = nullptr;
  const ReceiverIo::Poll poll = [&] {
    auto& w = window_inputs(node);
    if (!w.length) {
      return w.waits_for_delivery ? ReceiverIo::Status::WaitForOutput : ReceiverIo::Status::WaitForInput;
    }
    opened = &w;
    return ReceiverIo::Status::Ready;
  };
  while (io.wait(poll)) {
    if (!opened) throw std::logic_error("receiver resumed without a ready window");
    auto& w = *opened;
    if (!io.reserve(w.start, w.length)) break;
    // A channel update received during backpressure belongs to this boundary.
    open_window(w, inputs, outputs.size());
    if (!indexed) {
      for (std::size_t k = 0; k < inputs.size(); ++k) {
        inputs[k].samples = {};
        if (w.lanes[k].needed) inputs[k].samples = io.read(k, w.start, w.length);
      }
    }
    io.processing();
    processor.process_window(node, w, inputs, rx_model, rate, outputs);
    io.processed();
    complete_window(w);
    io.publish(w);
    opened = nullptr;
  }
}

ChannelWindow& ChannelStateManager::begin_window(const std::string& node_key,
                                                 const std::vector<SuperpositionInput>& inputs,
                                                 std::size_t rows)
{
  auto& window = window_inputs(node_key);
  if (window.length) open_window(window, inputs, rows);
  return window;
}

ChannelWindow& ChannelStateManager::window_inputs(const std::string& node_key)
{
  NodeState& node = node_state(node_key);
  if (!node.has_limits) {
    throw std::logic_error("node " + node_key + " has no clocks to decide its window from");
  }
  ChannelWindow& window = node.window;
  window.node_clock = &node.clock;
  // Only this thread raises the node clock. The other clocks only rise, so a
  // window decided from the values read here still fits once it is read.
  const std::uint64_t start = node.clock.load();
  window.start = start;
  window.length = 0;
  window.gpu_iterations = 0;
  window.available.clear();
  window.waits_for_delivery = false;
  const std::size_t limit = node.window_limit.load();
  // Only host-staged input needs a concrete count before copying IQ.
  if (node.limits.launcher && !node.limits.gpu_selection) {
    window.length = node.limits.launcher->select(start, limit, node.limits.arrival);
    return window;
  }
  std::uint64_t end = start + limit;
  if (!node.limits.launcher) {
    for (const NodeClocks::Delivery& delivery : node.limits.delivery) {
      end = std::min(end, delivery.clock->load() + delivery.lead);
    }
  }
  if (end <= start) {
    window.waits_for_delivery = true;
    return window;
  }
  for (const SampleClock* arrival : node.limits.arrival) {
    const std::uint64_t arrived = arrival->load();
    if (arrived < start) {
      throw std::runtime_error("the clock of node " + node_key +
                               " is past the samples that arrived from a source");
    }
    if (node.limits.gpu_selection) {
      if (arrived == start) {
        window.available.clear();
        return window;
      }
      window.available.push_back(arrived - start);
    } else {
      end = std::min(end, arrived);
    }
  }
  if (end == start) {
    return window;
  }
  window.length = static_cast<std::size_t>(end - start);
  return window;
}

ChannelWindow& ChannelStateManager::begin_window(const std::string& node_key,
                                                 const std::vector<SuperpositionInput>& inputs,
                                                 std::size_t rows, std::size_t length)
{
  NodeState& node = node_state(node_key);
  if (node.has_limits) {
    throw std::logic_error("node " + node_key + " takes its window from its clocks");
  }
  ChannelWindow& window = node.window;
  window.node_clock = &node.clock;
  window.start = node.clock.load();
  window.length = length;
  window.gpu_iterations = 0;
  window.available.clear();
  window.waits_for_delivery = false;
  open_window(window, inputs, rows);
  return window;
}

void ChannelStateManager::open_window(ChannelWindow& window,
                                      const std::vector<SuperpositionInput>& inputs,
                                      std::size_t rows)
{
  window.lanes.clear();
  window.links.clear();
  window.extra_noise_by_row.assign(rows, 0.0);
  window.port_noise_by_row.clear();
  window.active_lanes = 0;

  // One pass per link, at the link's first lane: a pending update takes effect
  // for every lane of the link in the same window, or for none of them.
  for (const auto& input : inputs) {
    if (input.rx_port < 0 || static_cast<std::size_t>(input.rx_port) >= rows) {
      throw std::runtime_error("lane rx_port is out of range: " + input.link_key);
    }
    auto lane_it = lanes_.find(input.link_key);
    if (lane_it == lanes_.end()) {
      // Only a caller that skipped prepare() gets here, and such a caller runs
      // on one thread. The lane is its own physical link.
      if (input.model == nullptr) {
        throw std::runtime_error("channel state was not registered for lane: " + input.link_key);
      }
      load_lane(register_lane(input.link_key, input.link_key, 0, 1),
                populate_mutable_params_from_yaml(*input.model, /*reference_power=*/0.0,
                                                  /*sample_rate_hz=*/0),
                *input.model, /*rx_port=*/0, /*fixed_matrix=*/false);
      lane_it = lanes_.find(input.link_key);
    }
    LaneChannelState& lane = lane_it->second;
    std::size_t li = 0;
    while (li != window.links.size() && window.links[li].runtime != lane.link) {
      ++li;
    }
    if (li == window.links.size()) {
      WindowLink link;
      link.runtime = lane.link;
      link.id = &lane_it->first;
      link.outcome = snap_physical_link(*lane.link, *link.id);
      lane.link->active_lanes = 0;
      lane.link->total_lanes = 0;
      window.links.push_back(link);
    }
    window.lanes.push_back(WindowLane{.state = &lane,
                                      .link = li,
                                      .rx_port = input.rx_port,
                                      .active = true});
  }
  for (auto& lane : window.lanes) {
    const WindowLink& wlink = window.links[lane.link];
    if (wlink.outcome.correlation_changed) {
      lane.state->corr_weights = wlink.runtime->fading.edge_weights(lane.state->lane_index);
    }
    if (!wlink.outcome.values_changed) {
      continue;
    }
    // The link's values replace the lane's, except the tap 0 values of a lane
    // that owns them.
    MutableParams values = wlink.runtime->live;
    if (lane.state->own_tap0) {
      values.tap0_delay_samples = lane.state->live.tap0_delay_samples;
      values.tap0_gain_db = lane.state->live.tap0_gain_db;
      values.tap0_phase_rad = lane.state->live.tap0_phase_rad;
    }
    lane.state->live = values;
  }

  for (auto& lane : window.lanes) {
    auto& link = window.links[lane.link];
    auto& state = *lane.state;
    ++link.runtime->total_lanes;
    if (pruning()) {
      if (!state.prune_initialized || link.outcome.values_changed) {
        const auto index = static_cast<std::size_t>(state.lane_index);
        const bool was_active = state.prune_active;
        state.prune_active = power_to_db(link.runtime->lane_gain[index]) >= *prune_threshold_db_;
        lane.reactivated = state.prune_initialized && !was_active && state.prune_active;
        link.active_changed |= !state.prune_initialized || was_active != state.prune_active;
        state.prune_initialized = true;
      }
      lane.active = state.prune_active;
    }
    lane.needed = lane.active || state.through_delay != 0;
    if (lane.active) {
      ++link.runtime->active_lanes;
      ++window.active_lanes;
    } else if (folding()) {
      // Use the gain that determined this edge's pruning decision. The
      // configured TX power is independent of the selected IQ interval.
      const auto gain = link.runtime->lane_gain[static_cast<std::size_t>(state.lane_index)];
      window.extra_noise_by_row[static_cast<std::size_t>(lane.rx_port)] += state.tx_mean_power.value() * gain;
    }
  }
}

void ChannelStateManager::set_port_noise(ChannelWindow& window, const ModelConfig* rx_model,
                                         Backend backend) const
{
  std::optional<double> floor;
  if (rx_model) {
    for (const auto& step : rx_model->chain) {
      if (step.type != ModelStepType::Awgn) continue;
      if (has_absolute_noise_power(step)) {
        if (!floor) floor = step.params.at("noise_power");
      } else if (backend == Backend::Cuda || step.params.count("noise_power")) {
        throw std::invalid_argument("receiver AWGN requires a finite, nonnegative noise_power");
      }
    }
  }
  if (folding() && !floor) {
    throw std::invalid_argument("prune_fold_to_awgn requires a receiver AWGN step with explicit noise_power");
  }
  window.port_noise_by_row.clear();
  if (!floor) return;
  for (double extra : window.extra_noise_by_row) {
    const double total = *floor + extra;
    if (!std::isfinite(total)) throw std::invalid_argument("nonfinite receiver noise power");
    window.port_noise_by_row.push_back(total);
  }
}

void ChannelStateManager::complete_window(ChannelWindow& window) const
{
  if (!window.available.empty() && (!window.gpu_iterations || !window.length ||
      std::any_of(window.available.begin(), window.available.end(),
                  [&](std::size_t count) { return count < window.length; }))) {
    throw std::logic_error("cannot advance a GPU window beyond completed input");
  }
  for (auto& link : window.links) {
    complete_physical_link(*link.runtime, *link.id, link.outcome, window.length);
  }
  // Last: from here other threads may free the window's samples.
  window.node_clock->store(window.start + window.length);
}

std::unordered_map<std::string, BrokerLinkControl*> ChannelStateManager::control_links()
{
  // One entry per physical link, keyed by the link's own identity. A 2x2 link
  // is one control address, and at Nt = Nr = 1 the lane key and the link key
  // are the same string.
  std::unordered_map<std::string, BrokerLinkControl*> out;
  out.reserve(links_.size());
  for (auto& [key, link] : links_) {
    out.emplace(key, &link.control);
  }
  return out;
}

} // namespace ocg
