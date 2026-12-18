#pragma once
// Channel state manager.
//
// The channel state is the set of channel model values of every physical link
// at a stated time. One object holds it. The application creates that object
// and hands it to the broker, to the backend and to the control server, so the
// request checks and these decisions have one home for both backends:
//
//   - the maximum window length of each radio node,
//   - which values each lane's model chain reads in this window,
//   - whether a pending channel update takes effect in this window,
//   - which edges are active and which are pruned,
//   - the noise power of each RX port after folding pruned edges.
//
// Indexed GPU processing shares input history in each TX port ring.
// Host convolution retains the samples entering each delay line.
//
// A channel update enters through handle_update(), on the update thread. The
// manager checks the request, and for an accepted one update_link()
// (runtime_control.h) changes the link's pending state and computes the power
// gain of that state. The request format and the checks are in
// channel_update.cpp.
//
// serve_receiver owns the receiver loop. The broker supplies ring access,
// waits for port progress and publishes completed IQ. The manager applies
// due updates, prunes edges and computes port powers without reading IQ.
// Indexed GPU launches select the common length and process the window.
// The manager advances the clocks only after all output rows are complete.
//
// Threading: a physical link has one destination node, so one producer thread
// reads and writes a link's state in effect. The update thread writes only the
// pending state in BrokerLinkControl, under that link's mutex. begin_window
// takes the mutex only for a link whose sequence number has moved.

#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/physical_link.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ocg {

class ChannelProcessor;
struct ChannelUpdateState;
struct ModelConfig;
struct TopologyConfig;
struct ResolvedTopology;
enum class Backend;
struct SuperpositionInput;

// How the manager handles channel update requests.
struct ChannelUpdateOptions {
  // Receives one line per applied update or rejection, in the broker's k=v
  // format (event=control_update / event=control_error). When it is empty the
  // manager writes the lines to std::cout. To log nothing, pass a function
  // that does nothing.
  std::function<void(std::string_view)> logger;

  // The largest number of warmup windows a profile_swap may need. A request
  // whose warmup span (ceil(dl_size_samples_hint / slot_count_hint)) is larger
  // is rejected with the span in the message. 0 turns the check off.
  int warmup_cap_slots = 3;

  // Name of the backend that reads the channel state ("cuda" or "cpu"),
  // reported in batch replies and in telemetry. Empty is reported as
  // "unknown".
  std::string backend_name;
};

// Counters of the requests handled so far.
struct ChannelUpdateStats {
  std::uint64_t msgs_received        = 0;
  std::uint64_t updates_applied      = 0;
  std::uint64_t updates_rejected     = 0;
  // Updates that moved the time of effect of an earlier update that was
  // still waiting on the same link.
  std::uint64_t updates_retimed      = 0;
  std::uint64_t batches_committed    = 0;
  std::uint64_t batches_aborted      = 0;
  // Sum over all links of profiles that were forced onto a link whose model
  // chain cannot use them.
  std::uint64_t force_inert_warnings = 0;
};

// A sample clock counts samples from the start of the run. One thread raises
// it and other threads read it. Every IQ stream of a run starts at sample 0,
// so equal values of two sample clocks are the same time.
using SampleClock = std::atomic<std::uint64_t>;

// Only host staging needs the selected length before preparing its input.
// Indexed launchers consume ChannelWindow::available during graph dispatch.
class WindowSelector {
public:
  virtual ~WindowSelector() = default;
  virtual std::size_t select(std::uint64_t start, std::size_t limit,
                             std::span<const SampleClock* const> arrivals) = 0;
};

// The broker owns the port clocks and raises them as samples arrive and leave.
struct NodeClocks {
  // The largest sample count of one window.
  std::size_t longest_window = 0;
  // The arrival clock of every TX port the node reads. The port's samples
  // before the clock's value are ready to read. A window ends at or before the
  // earliest arrival clock, so it holds only samples that have arrived on
  // every incoming lane, pruned lanes included.
  std::vector<const SampleClock*> arrival;
  // For every RX port of the node: its delivery clock, and how many samples
  // the node may be ahead of it. The radio has taken the port's samples before
  // the clock's value. A window ends at or before clock + lead.
  struct Delivery {
    const SampleClock* clock = nullptr;
    std::uint64_t lead = 0;
  };
  std::vector<Delivery> delivery;
  // For indexed CUDA graphs the producer only needs to know that each input
  // has arrived. The graph selects the common end inside the RX reservation.
  bool gpu_selection = false;
  // A device launcher ignores delivery credit during selection. With indexed
  // rings it selects and processes the window in one submission.
  WindowSelector* launcher = nullptr;
};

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
  // Number of chain steps through the last delay, zero for a memoryless chain.
  std::size_t through_delay = 0;
  // Mean power at the source port, before the gain already in the edge.
  std::optional<double> tx_mean_power;
  // Cache the last decision to detect a change in the active edge set.
  bool prune_initialized = false;
  bool prune_active = true;
  // Manager-derived lower-triangular spatial correlation weight row for this
  // edge (count == 0 for iid links). Updated at prepare via load_correlation()
  // and at runtime whenever a correlation_swap takes effect on the link.
  EdgeCorrelationWeights corr_weights;
};

// One input lane of a window, at the same index as the caller's input.
struct WindowLane {
  LaneChannelState* state = nullptr;
  std::size_t link = 0; // index into ChannelWindow::links
  int rx_port = 0;
  bool active = true; // false: the lane is pruned in this window
  bool reactivated = false; // the edge resumes with the preceding TX samples
  // Explicit windows supply samples for active edges and for
  // delay history. Indexed GPU inputs already retain history in the TX ring.
  bool needed = true;
};

// One physical link of a window, with what begin_window decided for it.
struct WindowLink {
  PhysicalLinkRuntime* runtime = nullptr;
  // The key of the link's first lane in the window, which names the link in
  // log lines.
  const std::string* id = nullptr;
  LinkSnapOutcome outcome;
  // Any edge changed state, including swaps that leave the count unchanged.
  bool active_changed = false;
};

// Everything one window of one radio node uses from the channel state. It is
// also the node's pruning result: how many of its lanes are active, and the
// noise the pruned ones add.
struct ChannelWindow {
  // The window's time: the sample index of its first sample, counted from the
  // start of the run, and its sample count. Every incoming lane is read at
  // `start`, and every clock of the node moves by `length`.
  std::uint64_t start = 0;
  // Zero means that the node's clocks leave no time for a window yet. Such a
  // window is not open: nothing else in it is valid and nothing was decided.
  // During GPU selection this is initially the output reservation. The
  // processor replaces it with the completed count before complete_window.
  std::size_t length = 0;
  // One immutable availability snapshot per distinct TX port, including
  // ports with only pruned edges. Empty for a host-selected window.
  std::vector<std::size_t> available;
  std::size_t gpu_iterations = 0;
  // With a length of zero, what the node waits for: true, a radio to take
  // samples from the node's RX ports; false, samples to arrive from a source.
  bool waits_for_delivery = false;
  // The node's clock, which complete_window raises by `length`.
  SampleClock* node_clock = nullptr;

  std::vector<WindowLane> lanes;
  std::vector<WindowLink> links;
  // The manager computes the omitted power when it applies the edge gains.
  std::vector<double> extra_noise_by_row;
  // Total power at the first absolute AWGN step, indexed by receiving port.
  std::vector<double> port_noise_by_row;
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

// A broker supplies these operations once per receiver. The wait function
// takes a notification ticket before polling to avoid missing a clock change.
// It returns false on shutdown. Ring views stay valid through processing.
struct ReceiverIo {
  enum class Status { WaitForOutput, WaitForInput, Ready };
  using Poll = std::function<Status()>;
  std::function<bool(const Poll&)> wait;
  std::function<bool(std::uint64_t, std::size_t)> reserve;
  std::function<std::span<const IqSample>(std::size_t, std::uint64_t, std::size_t)> read;
  std::function<void()> processing;
  std::function<void()> processed;
  std::function<void(const ChannelWindow&)> publish;
};

class ChannelStateManager {
public:
  ChannelStateManager();
  ~ChannelStateManager();

  // Sets how handle_update() logs, limits warmup and names the backend. Call
  // it before the update thread starts.
  void configure_updates(ChannelUpdateOptions options);
  const std::string& backend_name() const;

  // Handles one channel update request, a JSON object, and returns the JSON
  // reply. A request that passes every check changes the pending state of its
  // link, or joins the open batch it names. A request that fails a check
  // changes nothing, and the reply says which check failed. The message types
  // are "scalar" (the default), "profile_swap", "matrix_profile_swap",
  // "correlation_swap", "batch_begin", "batch_commit" and "batch_abort".
  //
  // Call it from one thread at a time: the update thread, or a test. It reads
  // the link table, so every link must exist before the first call that runs
  // beside a node thread.
  std::string handle_update(const std::string& request_body);
  ChannelUpdateStats update_stats() const;

  void configure_pruning(std::optional<double> threshold_db, bool fold_to_awgn);
  void load_tx_powers(const TopologyConfig& config, const ResolvedTopology& topology);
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

  // Validates and factorizes a link's configured spatial correlation (LDL^H
  // Kronecker factor L = M_rx (x) M_tx) inside the manager and derives each
  // registered lane's lower-triangular weight row {L_{l,0}, ..., L_{l,l}}.
  // For iid links, clears the mixing matrix so edges stay on the iid fast path.
  void load_correlation(const std::string& physical_link_key,
                        const SpatialCorrelationConfig& correlation, int nt, int nr);

  // Returns the physical link, creating it on first use.
  PhysicalLinkRuntime& link(const std::string& physical_link_key);

  // Creates the node's window storage and its clock. Called for every node
  // before producer threads start, so begin_window never inserts while another
  // thread reads.
  void register_node(const std::string& node_key);

  // Gives the node the sample clocks that limit its windows. The broker calls
  // it for every node before its threads start. The clocks must stay valid
  // until release_node_clocks. A manager times one run: the node clock must
  // still be zero, because every stream of the run starts at sample 0.
  void set_node_clocks(const std::string& node_key, NodeClocks clocks);
  // The next selection reads the new limit. An in-flight window is unchanged.
  void set_window_limit(const std::string& node_key, std::size_t limit);
  // Drops the pointers to the broker's clocks. The node clock stays readable.
  void release_node_clocks(const std::string& node_key);

  // The node clock: the time of the first sample of the node's next window.
  // complete_window raises it, on the node's thread. Other threads read it:
  // the broker retains the required TX history before the earliest node
  // clock among readers of that port and frees older samples.
  // The reference stays valid while the manager
  // lives. Throws std::out_of_range for an unknown node.
  const SampleClock& node_clock(const std::string& node_key) const;

  void serve_receiver(ChannelProcessor& processor, const std::string& node,
                      std::vector<SuperpositionInput>& inputs, const ModelConfig* rx_model,
                      std::uint64_t rate, std::span<std::span<IqSample>> outputs,
                      bool indexed, const ReceiverIo& io);

  // Opens the node's next window.
  //
  // The window starts at the node clock. The device launcher selects the
  // minimum of the configured limit and the counts available from all TX
  // ports. Indexed launches reserve the upper bound and publish the completed prefix.
  // For CPU launches the reference window ends at the earliest of
  //   - the node clock plus the longest window,
  //   - every arrival clock,
  //   - every delivery clock plus its lead.
  // When that leaves no samples, the returned window has length zero and says
  // which kind of clock holds it. Nothing was changed: call again after a
  // clock has moved. An arrival clock behind the node clock is an error.
  //
  // With gpu_selection, readiness still includes all ports. The manager
  // reserves output room and passes each input's available count separately.
  // Then, for a window with samples, it takes due channel updates for every
  // physical link among `inputs`, once per link, copies changed link values
  // to that link's lanes (a lane that owns its tap 0 keeps it), and decides
  // which edges are active by comparing each edge's stored gain with the
  // threshold. Marks the lanes whose samples the window reads. Reads the
  // lanes' keys and RX ports, not their samples. `rows` is the node's RX port
  // count.
  //
  // Throws std::logic_error for a node without clocks.
  ChannelWindow& begin_window(const std::string& node_key,
                              const std::vector<SuperpositionInput>& inputs,
                              std::size_t rows);

  // The same for a caller that already holds the window's samples, and so
  // gives their count as `length`. The window starts at the node clock. Throws
  // std::logic_error for a node that has clocks.
  ChannelWindow& begin_window(const std::string& node_key,
                              const std::vector<SuperpositionInput>& inputs,
                              std::size_t rows, std::size_t length);

  // Direct callers supply the receiver separately. Validate it and combine
  // its first absolute noise floor with the omitted power before dispatch.
  void set_port_noise(ChannelWindow& window, const ModelConfig* rx_model, Backend backend) const;

  // The node's last window. Read it on the node's thread, or when no window
  // of the node is open. Throws std::out_of_range for an unknown node.
  const ChannelWindow& window(const std::string& node_key) const
  {
    return nodes_.at(node_key).window;
  }

  // Completes the window: for every physical link in it, sizes warmup,
  // publishes telemetry and raises the link's clock by the window's length.
  // Then raises the node clock by the same length. One call moves both, so
  // the read position of the lanes and the time of the links cannot differ.
  void complete_window(ChannelWindow& window) const;

  // Link id to the control block of each physical link.
  std::unordered_map<std::string, BrokerLinkControl*> control_links();

private:
  std::optional<double> prune_threshold_db_;
  bool prune_fold_to_awgn_ = false;
  // One radio node: its last window, its clock, and the clocks that limit its
  // windows when the broker has set them.
  struct NodeState {
    ChannelWindow window;
    SampleClock clock{0};
    std::atomic<std::size_t> window_limit{0};
    NodeClocks limits;
    bool has_limits = false;
  };
  NodeState& node_state(const std::string& node_key);
  // Read input counts without taking a pending update during a broker wait.
  ChannelWindow& window_inputs(const std::string& node_key);
  void open_window(ChannelWindow& window, const std::vector<SuperpositionInput>& inputs,
                   std::size_t rows);

  // Node-based maps: pointers into them stay valid while the tables grow.
  std::unordered_map<std::string, PhysicalLinkRuntime> links_;
  std::unordered_map<std::string, LaneChannelState> lanes_;
  std::unordered_map<std::string, NodeState> nodes_;
  // Options, counters and open batches of handle_update().
  std::unique_ptr<ChannelUpdateState> updates_;
};

} // namespace ocg
