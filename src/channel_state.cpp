#include "ocudu_gpu_channel/channel_state.h"

#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/processing.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>

namespace ocg {

void ChannelStateManager::configure_pruning(std::optional<double> threshold_db,
                                            double hysteresis_db, bool fold_to_awgn)
{
  prune_threshold_db_ = threshold_db;
  prune_hysteresis_db_ = hysteresis_db;
  prune_fold_to_awgn_ = fold_to_awgn;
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
  }
  return lane;
}

void ChannelStateManager::load_lane(LaneChannelState& lane, const MutableParams& configured,
                                    const ModelConfig& model, int rx_port, bool fixed_matrix)
{
  lane.live = configured;
  lane.own_tap0 = fixed_matrix;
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

PhysicalLinkRuntime& ChannelStateManager::link(const std::string& physical_link_key)
{
  return links_[physical_link_key];
}

void ChannelStateManager::register_node(const std::string& node_key)
{
  windows_.try_emplace(node_key);
}

ChannelWindow& ChannelStateManager::begin_window(const std::string& node_key,
                                                 const std::vector<SuperpositionInput>& inputs,
                                                 std::size_t rows)
{
  auto window_it = windows_.find(node_key);
  if (window_it == windows_.end()) {
    // Only a caller that skipped prepare() gets here, and such a caller runs
    // on one thread.
    window_it = windows_.try_emplace(node_key).first;
  }
  ChannelWindow& window = window_it->second;
  window.lanes.clear();
  window.links.clear();
  window.extra_noise_by_row.assign(rows, 0.0);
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
      window.links.push_back(link);
    }
    window.lanes.push_back(WindowLane{.state = &lane,
                                      .link = li,
                                      .rx_port = input.rx_port,
                                      .active = true});
  }
  for (auto& lane : window.lanes) {
    if (!window.links[lane.link].outcome.values_changed) {
      continue;
    }
    // The link's values replace the lane's, except the tap 0 values of a lane
    // that owns them.
    MutableParams values = window.links[lane.link].runtime->live;
    if (lane.state->own_tap0) {
      values.tap0_delay_samples = lane.state->live.tap0_delay_samples;
      values.tap0_gain_db = lane.state->live.tap0_gain_db;
      values.tap0_phase_rad = lane.state->live.tap0_phase_rad;
    }
    lane.state->live = values;
  }

  if (pruning()) {
    // The gain was computed when the lanes were registered or by the update
    // that just took effect. Here it is only compared with the threshold.
    for (auto& link : window.links) {
      PhysicalLinkRuntime& runtime = *link.runtime;
      if (!runtime.prune_initialized || link.outcome.values_changed) {
        const bool was_active = runtime.prune_active;
        const bool now_active = evaluate_pruning_active(
            was_active, runtime.prune_initialized, runtime.gain_db, *prune_threshold_db_,
            prune_hysteresis_db_);
        link.reactivated = runtime.prune_initialized && !was_active && now_active;
        link.active_changed = !runtime.prune_initialized || was_active != now_active;
        runtime.prune_initialized = true;
        runtime.prune_active = now_active;
      }
      link.active = runtime.prune_active;
    }
  }
  for (auto& lane : window.lanes) {
    lane.active = window.links[lane.link].active;
    lane.needed = lane.active || folding();
    if (lane.active) {
      ++window.active_lanes;
    }
  }
  return window;
}

void ChannelStateManager::fold(ChannelWindow& window,
                               const std::vector<SuperpositionInput>& inputs) const
{
  if (!folding()) {
    return;
  }
  for (std::size_t k = 0; k != window.lanes.size(); ++k) {
    const WindowLane& lane = window.lanes[k];
    if (lane.active) {
      continue;
    }
    const double tx_power = estimate_tx_power_subsampled(inputs[k].samples);
    const double lane_gain =
        lane.state->link->lane_gain[static_cast<std::size_t>(lane.state->lane_index)];
    window.extra_noise_by_row[static_cast<std::size_t>(lane.rx_port)] += tx_power * lane_gain;
  }
}

void ChannelStateManager::complete_window(ChannelWindow& window, std::size_t count) const
{
  for (auto& link : window.links) {
    complete_physical_link(*link.runtime, *link.id, link.outcome, count);
  }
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
