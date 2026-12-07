#pragma once
// Channel state manager.
//
// The channel state is the set of channel model values of every physical link
// at a stated time. One object holds it for the whole processor, so both
// backends read the same values and take the same decisions:
//
//   - which values each lane's model chain reads in this window,
//   - whether a pending channel update takes effect in this window,
//   - which physical links are active and which are pruned,
//   - the noise power that pruned lanes add to each RX port.
//
// A backend keeps only what its own signal path needs: delay lines, phase and
// noise counters, and on CUDA the device copies of those.
//
// A channel update enters through update_link() (runtime_control.h), on the
// update thread. It changes a link's pending state and computes the power gain
// of that state.
//
// One window of one radio node goes through three calls, in this order and on
// the node's producer thread, with the backend's processing call between the
// last two:
//
//   begin_window     takes due channel updates, decides active links and
//                    marks the needed lanes. It needs no samples, so the
//                    broker calls it before it aligns the node's inputs, and
//                    then reads the needed lanes only.
//   fold             adds the power of pruned lanes to their RX ports' noise
//   (ChannelProcessor::process_window shapes and sums the active lanes)
//   complete_window  sizes warmup, publishes telemetry, advances the clocks
//
// ChannelProcessor::process_superposition makes the four calls in one, for a
// caller that already holds the samples.
//
// Threading: a physical link has one destination node, so one producer thread
// reads and writes a link's state in effect. The update thread writes only the
// pending state in BrokerLinkControl, under that link's mutex. begin_window
// takes the mutex only for a link whose sequence number has moved.

#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/physical_link.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace ocg {

struct ModelConfig;
struct SuperpositionInput;

// The channel state of one lane: the values its model chain reads, and its
// place in its physical link.
//
// The decision to change the values is the link's. The values themselves stay
// per lane, because a fixed matrix gives each lane its own tap weights.
struct LaneChannelState {
  MutableParams live;
  // The lane's tap 0 values are its own: an update of the link does not
  // replace them. True for the lanes of a fixed-matrix link.
  bool own_tap0 = false;
  PhysicalLinkRuntime* link = nullptr;
  int lane_index = 0;
  int lane_count = 1;
};

// One input lane of a window, at the same index as the caller's input.
struct WindowLane {
  LaneChannelState* state = nullptr;
  std::size_t link = 0; // index into ChannelWindow::links
  int rx_port = 0;
  bool active = true; // false: the lane is pruned in this window
  // The window reads this lane's samples: the lane is active, or it is pruned
  // and its power goes into the noise. A caller reads the needed lanes only;
  // a lane that is not needed carries no samples. The broker still waits for
  // every lane, so that a node stays in step with all its sources.
  bool needed = true;
};

// One physical link of a window, with what begin_window decided for it.
struct WindowLink {
  PhysicalLinkRuntime* runtime = nullptr;
  // The key of the link's first lane in the window, which names the link in
  // log lines.
  const std::string* id = nullptr;
  LinkSnapOutcome outcome;
  bool active = true;
  // The link was pruned in the previous window and is active in this one. Its
  // lanes' delay lines hold samples from before the gap and must be cleared.
  bool reactivated = false;
  // First decision for the link, or a change of its active flag.
  bool active_changed = false;
};

// Everything one window of one radio node uses from the channel state. It is
// also the node's pruning result: how many of its lanes are active, and the
// noise the pruned ones add.
struct ChannelWindow {
  std::vector<WindowLane> lanes;
  std::vector<WindowLink> links;
  // Noise power that pruned lanes add to each RX port, filled by fold().
  std::vector<double> extra_noise_by_row;
  std::size_t active_lanes = 0;

  // Mean over the node's RX ports of the noise power that pruned lanes add.
  double mean_extra_noise() const
  {
    double sum = 0.0;
    for (const double extra : extra_noise_by_row) {
      sum += extra;
    }
    return extra_noise_by_row.empty() ? 0.0
                                      : sum / static_cast<double>(extra_noise_by_row.size());
  }
};

class ChannelStateManager {
public:
  void configure_pruning(std::optional<double> threshold_db, double hysteresis_db,
                         bool fold_to_awgn);
  bool pruning() const { return prune_threshold_db_.has_value(); }
  bool folding() const { return pruning() && prune_fold_to_awgn_; }

  // Returns the lane's state, creating the lane and its physical link on first
  // use. A lane keeps the link it was first registered under.
  LaneChannelState& register_lane(const std::string& lane_key,
                                  const std::string& physical_link_key,
                                  int lane_index, int lane_count);

  // Loads a lane's configured values and, from its model, what sets its power
  // gain. `rx_port` is the lane's RX port within its link. `fixed_matrix`
  // says that the link declares a fixed matrix, so the lane keeps its own
  // tap 0 values through every update. While the link has had no channel
  // update, the lane also loads the link's values and its pending values, so
  // the first window finds no update.
  static void load_lane(LaneChannelState& lane, const MutableParams& configured,
                        const ModelConfig& model, int rx_port, bool fixed_matrix);

  // Returns the physical link, creating it on first use.
  PhysicalLinkRuntime& link(const std::string& physical_link_key);

  // Creates the node's window storage. Called for every node before producer
  // threads start, so begin_window never inserts while another thread reads.
  void register_node(const std::string& node_key);

  // Takes due channel updates for every physical link among `inputs`, once
  // per link, copies changed link values to that link's lanes (a lane that
  // owns its tap 0 keeps it), and decides
  // which links are active by comparing each link's stored gain with the
  // threshold. Marks the lanes whose samples the window reads. Reads the
  // lanes' keys and RX ports, not their samples. `rows` is the node's RX port
  // count.
  ChannelWindow& begin_window(const std::string& node_key,
                              const std::vector<SuperpositionInput>& inputs,
                              std::size_t rows);

  // Adds the power of every pruned lane to its RX port's noise, when noise
  // folding is on. `inputs` are the inputs given to begin_window, now with
  // each pruned lane's samples for this window.
  void fold(ChannelWindow& window, const std::vector<SuperpositionInput>& inputs) const;

  // The node's last window. Read it on the node's thread, or when no window
  // of the node is open. Throws std::out_of_range for an unknown node.
  const ChannelWindow& window(const std::string& node_key) const { return windows_.at(node_key); }

  // Completes every physical link of the window, whose sample count is
  // `count`: sizes warmup, publishes telemetry and advances the link's clock.
  void complete_window(ChannelWindow& window, std::size_t count) const;

  // Link id to the control block of each physical link, for the control server.
  std::unordered_map<std::string, BrokerLinkControl*> control_links();

private:
  std::optional<double> prune_threshold_db_;
  double prune_hysteresis_db_ = 0.0;
  bool prune_fold_to_awgn_ = false;
  // Node-based maps: pointers into them stay valid while the tables grow.
  std::unordered_map<std::string, PhysicalLinkRuntime> links_;
  std::unordered_map<std::string, LaneChannelState> lanes_;
  std::unordered_map<std::string, ChannelWindow> windows_;
};

} // namespace ocg
