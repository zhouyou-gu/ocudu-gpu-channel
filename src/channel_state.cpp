#include "ocudu_gpu_channel/channel_state.h"

#include "ocudu_gpu_channel/interference_pruning.h"
#include "ocudu_gpu_channel/processing.h"

#include <algorithm>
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

void ChannelStateManager::load_lane_values(LaneChannelState& lane,
                                           const MutableParams& configured)
{
  lane.live = configured;
  PhysicalLinkRuntime& link = *lane.link;
  if (link.control.seqno.load(std::memory_order_relaxed) == 0 && link.live_seqno == 0) {
    link.live = configured;
    init_broker_link_control(link.control, link.live);
  }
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
                                                 std::size_t rows, std::size_t count)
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
    const auto lane_it = lanes_.find(input.link_key);
    if (lane_it == lanes_.end() || lane_it->second.link == nullptr) {
      throw std::runtime_error("channel state was not registered for lane: " + input.link_key);
    }
    LaneChannelState& lane = lane_it->second;
    std::size_t li = 0;
    while (li != window.links.size() && window.links[li].runtime != lane.link) {
      ++li;
    }
    if (li == window.links.size()) {
      WindowLink link;
      link.runtime = lane.link;
      link.outcome = snap_physical_link(*lane.link, input.link_key, count);
      window.links.push_back(link);
    }
    window.lanes.push_back(WindowLane{.state = &lane,
                                      .model = input.model,
                                      .link = li,
                                      .rx_port = input.rx_port,
                                      .active = true});
  }
  for (auto& lane : window.lanes) {
    if (window.links[lane.link].outcome.values_changed) {
      lane.state->live = window.links[lane.link].runtime->live;
    }
  }

  if (pruning()) {
    std::vector<double> row_gain;
    for (std::size_t li = 0; li != window.links.size(); ++li) {
      WindowLink& link = window.links[li];
      PhysicalLinkRuntime& runtime = *link.runtime;
      const bool link_changed = link.outcome.values_changed || link.outcome.profile_activated ||
                                link.outcome.matrix_profile_activated;
      if (runtime.prune_initialized && !link_changed) {
        continue;
      }
      // The link's gain is its strongest RX port's gain: the sum, over the
      // lanes that end at that port, of each lane's power gain.
      row_gain.assign(rows, 0.0);
      for (const auto& lane : window.lanes) {
        if (lane.link != li || lane.model == nullptr) {
          continue;
        }
        if (lane.rx_port >= 0 && static_cast<std::size_t>(lane.rx_port) < rows) {
          row_gain[static_cast<std::size_t>(lane.rx_port)] += lane_effective_power_gain(
              *lane.model, lane.state->live, runtime, lane.state->lane_index);
        }
      }
      double max_row_gain = 0.0;
      for (const double gain : row_gain) {
        max_row_gain = std::max(max_row_gain, gain);
      }
      const double gain_db = power_to_db(max_row_gain);
      const bool was_active = runtime.prune_active;
      const bool now_active = evaluate_pruning_active(
          was_active, runtime.prune_initialized, gain_db, *prune_threshold_db_,
          prune_hysteresis_db_);
      link.reactivated = runtime.prune_initialized && !was_active && now_active;
      link.active_changed = !runtime.prune_initialized || was_active != now_active;
      runtime.prune_initialized = true;
      runtime.prune_active = now_active;
      runtime.last_effective_gain_db = gain_db;
    }
    for (auto& link : window.links) {
      link.active = link.runtime->prune_active;
    }
  }
  for (auto& lane : window.lanes) {
    lane.active = window.links[lane.link].active;
    if (lane.active) {
      ++window.active_lanes;
    }
  }
  return window;
}

void ChannelStateManager::fold(ChannelWindow& window, std::size_t lane_index,
                               std::span<const IqSample> samples) const
{
  if (!folding()) {
    return;
  }
  const WindowLane& lane = window.lanes[lane_index];
  if (lane.active || lane.model == nullptr) {
    return;
  }
  const double tx_power = estimate_tx_power_subsampled(samples);
  const double lane_gain = lane_effective_power_gain(*lane.model, lane.state->live,
                                                     *lane.state->link, lane.state->lane_index);
  window.extra_noise_by_row[static_cast<std::size_t>(lane.rx_port)] += tx_power * lane_gain;
}

void ChannelStateManager::complete_window(ChannelWindow& window, std::size_t count) const
{
  // Once per link, not once per lane: the lanes of a link share one time.
  for (auto& link : window.links) {
    link.runtime->clock.slot_start_samples += count;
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
