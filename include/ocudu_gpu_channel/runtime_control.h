#pragma once
// Channel updates of one physical link: the pending state that the update
// thread writes, the single entry that writes it, and what the node thread
// reads without a lock.
//
// Two threads meet in BrokerLinkControl:
//
//   - The update thread (the channel state manager's handle_update(), or a
//     test) changes the link's pending state. Every change goes through
//     update_link().
//   - The link's node thread takes the pending state at the start of a window,
//     in snap_physical_link() (physical_link.h).
//
// One mutex per link guards the pending state. update_link() holds it for the
// whole change, so the node thread takes all of an update or none of it. The
// node thread first compares one atomic sequence number and locks only when
// that number has moved, so a window with no update costs one atomic load.
//
// The pending state is complete: it describes what the link is once the update
// takes effect, including the link's power gain. The update thread computes
// that gain, so the node thread only copies it.

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/device_channel.h"
#include "ocudu_gpu_channel/mutable_params.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace ocg {

// v3.0 TM1: snapshot of per-link state the telemetry thread publishes.
// Written by the backend's snap hot path at the end of every serve;
// read by the telemetry thread on its own cadence (default 20 Hz —
// see ControlServerConfig::telemetry_rate_hz). Torn-read protection
// via the seqlock pattern on telemetry_write_seq (see write helper
// below) — readers loop until the pre/post seq agree, no locking.
struct TelemetrySnapshot {
  std::uint64_t slot              = 0;
  std::uint32_t live_seqno        = 0;
  MutableParams live;
  bool          profile_active    = false;
  bool          matrix_profile_active = false;
  int           nt = 1;
  int           nr = 1;
  // Interference pruning: whether the link is calculated in this window, and
  // the power gain of the state in effect, which the decision compares with
  // the threshold. `active` is always true when pruning is off.
  bool          active  = true;
  double        gain_db = 0.0;
  std::uint64_t warmup_until_slot = 0;

  // Latched boundaries for the most recent profile warmup cycle. Unlike
  // warmup_until_slot (which returns to zero as soon as warmup completes),
  // these remain in the snapshot until the next profile activation. This
  // lets a slower telemetry publisher report a short warmup that began and
  // ended entirely between two PUB ticks without stretching it to the
  // subscriber's observation interval.
  std::uint64_t warmup_event_seq      = 0;
  std::uint32_t warmup_profile_seqno  = 0;
  std::uint64_t warmup_begin_slot     = 0;
  std::uint64_t warmup_end_slot       = 0;
  std::uint64_t warmup_begin_unix_ns  = 0;
  std::uint64_t warmup_end_unix_ns    = 0;

  // Broker-observed timing for the most recent destination superposition
  // containing this edge. Every edge feeding the same destination receives
  // the same values: the backend shapes and sums those edges in one call, so
  // there is no truthful per-edge execution time. `slot_deadline_us` is the
  // wall-clock duration represented by `processed_samples` at
  // `sample_rate_hz`; `channel_process_us` is the wall time spent inside
  // ChannelProcessor::process_superposition(). Zero means that no IQ serve
  // has completed yet.
  std::uint64_t processed_samples  = 0;
  std::uint64_t sample_rate_hz     = 0;
  double        slot_deadline_us   = 0.0;
  double        channel_process_us = 0.0;

  // Run-cumulative receiver-scoped timing statistics. These are updated for
  // every completed process_superposition() call, not at the slower telemetry
  // publication cadence, so short deadline misses cannot disappear between
  // PUB samples. Percentiles are derived from a fixed 1 us histogram owned by
  // the destination server thread.
  std::uint64_t slot_process_count        = 0;
  std::uint64_t slot_deadline_miss_count  = 0;
  double        slot_process_max_us       = 0.0;
  double        slot_process_p95_us       = 0.0;
  double        slot_process_p99_us       = 0.0;

  // Fixed-duration nominal-slot statistics reconstructed from the arbitrary
  // process calls above. A call crossing a nominal boundary contributes wall
  // time to each side in proportion to its overlapping sample count. These
  // values therefore preserve total measured process time but are estimates,
  // because fixed CUDA launch overhead cannot be divided after the fact.
  std::uint64_t nominal_slot_samples             = 0;
  std::uint64_t nominal_pending_samples          = 0;
  double        nominal_pending_estimated_us     = 0.0;
  double        nominal_latest_estimated_us      = 0.0;
  std::uint64_t nominal_slot_count               = 0;
  std::uint64_t nominal_deadline_miss_count      = 0;
  double        nominal_process_max_us           = 0.0;
  double        nominal_process_p95_us           = 0.0;
  double        nominal_process_p99_us           = 0.0;

  // Fragment diagnostics remain separate from deadline performance. A
  // fragment call has a sample count different from nominal_slot_samples; a
  // fragmented nominal slot is any reconstructed slot touched by a call that
  // was not exactly aligned to one nominal boundary.
  std::uint64_t fragment_call_count              = 0;
  std::uint64_t fragment_sample_count            = 0;
  std::uint64_t fragment_min_samples             = 0;
  std::uint64_t fragment_max_samples             = 0;
  std::uint64_t fragmented_nominal_slot_count    = 0;
};

// The taps a `profile_swap` request sends. Stored at the maximum size
// (kDeviceMaxTaps), so the node thread copies it without allocating. Only the
// first `n_taps` entries of `taps[]` are read.
struct ProfileShadow {
  int        n_taps = 0;
  TapSpec    taps[kDeviceMaxTaps]{};
  bool       fading_enabled = false;
  float      fading_f_d_max_hz = 0.0F;
  int        fading_spectrum = 0;            // 0=Jakes (only one implemented)
  float      fading_grid_us = 100.0F;
  // Accept the profile on a link whose chain has no leading tdl step. The
  // profile is then stored and changes no output (profile_can_take_effect).
  bool       force = false;
};

// One complete, physical-link-scoped MIMO channel update. Lane order is the
// canonical row-major topology order: lane = rx_port * nt + tx_port. The
// dimensions are fixed when the topology is prepared; a runtime request may
// replace every lane profile, but may never resize the link or omit a lane.
// It has a fixed size, so the node thread copies it without allocating.
struct MatrixProfileShadow {
  int           nt = 0;
  int           nr = 0;
  int           lane_count = 0;
  ProfileShadow lanes[kMaxCorrelatedLanes]{};
};

// Only gain/phase changes can reuse a matrix's input history. Compare named
// fields (not POD bytes/padding), and do not hide delay changes with a tolerance.
inline bool matrix_history_compatible(const MatrixProfileShadow& before,
                                      const MatrixProfileShadow& after)
{
  if (before.nt != after.nt || before.nr != after.nr ||
      before.lane_count != after.lane_count) return false;
  for (int lane = 0; lane < before.lane_count; ++lane) {
    const auto& a = before.lanes[lane];
    const auto& b = after.lanes[lane];
    if (a.n_taps != b.n_taps || a.fading_enabled != b.fading_enabled ||
        a.fading_f_d_max_hz != b.fading_f_d_max_hz ||
        a.fading_spectrum != b.fading_spectrum ||
        a.fading_grid_us != b.fading_grid_us || a.force != b.force) return false;
    for (int tap = 0; tap < a.n_taps; ++tap) {
      const auto& x = a.taps[tap];
      const auto& y = b.taps[tap];
      if (x.delay_samples != y.delay_samples || x.is_los != y.is_los ||
          x.los_k_db != y.los_k_db || x.los_angle_rad != y.los_angle_rad) return false;
    }
  }
  return true;
}


// A staged spatial correlation.
//
// It holds the factor L with L L^H = R, not the correlation matrix R. The
// factorisation runs on the update thread while the request is validated, with
// the routine that validate_config uses, so the node thread only copies.
struct CorrelationShadow {
  int lanes = 0;  // 0 means "no correlation": the link goes back to iid
  float mixing_re[kMaxCorrelatedLanes * kMaxCorrelatedLanes] = {};
  float mixing_im[kMaxCorrelatedLanes * kMaxCorrelatedLanes] = {};
};

// Which taps the leading tdl step of a link reads.
enum class LinkTaps {
  Configured,     // the taps of the model, with tap 0 from the scalar values
  Profile,        // one profile for every lane (profile_swap)
  MatrixProfile,  // one profile per lane (matrix_profile_swap)
};

// The part of one lane's model chain that sets the lane's power gain. Copied
// from the model when the lane is registered, so the update thread can compute
// the gain of a pending state without reading the model.
struct LaneGainModel {
  struct Step {
    ModelStepType type = ModelStepType::Gain;
    double gain_db = 0.0;             // Gain step
    std::vector<double> tap_gain_db;  // Tdl step: the configured tap gains
  };
  bool present = false;  // the link has a lane at this lane index
  int rx_port = 0;
  // The lane's first tap is its own and no link value replaces it. True for
  // the lanes of a fixed-matrix link, where that tap carries the lane's
  // matrix coefficient.
  bool own_tap0 = false;
  std::vector<Step> steps;  // the Tdl, Gain and PathLoss steps, in chain order
};

struct BrokerLinkControl {
  // ---- Pending state. Guarded by `mutex`. Written only by update_link(); the
  // node thread copies it in snap_physical_link().
  std::mutex                 mutex;

  // The scalar values every lane of the link reads. A lane of a fixed-matrix
  // link reads its own tap 0 values instead of these.
  MutableParams              shadow;
  // The taps the leading tdl step reads, and the profile for each kind.
  LinkTaps                   shadow_taps = LinkTaps::Configured;
  ProfileShadow              shadow_profile;
  MatrixProfileShadow        shadow_matrix_profile;
  CorrelationShadow          shadow_correlation;

  // What changed since the node thread last took the pending state. A profile
  // that is replaced clears the lanes' delay lines, so the node thread has to
  // know that a profile arrived, not only which profile is current.
  bool                       profile_pending = false;
  bool                       matrix_profile_pending = false;
  bool                       correlation_pending = false;

  // The pending state takes effect in the first window whose slot index is not
  // below this. 0 means the next window. A link has one such time: an update
  // that arrives while an earlier one waits moves the earlier one.
  std::uint64_t              take_effect_at_slot = 0;

  // Power gain of the pending state: one linear gain per lane index, and the
  // link's gain in dB (interference_pruning.h). `lane_gain_models` is written
  // when a lane is registered.
  std::vector<LaneGainModel> lane_gain_models;
  std::vector<double>        shadow_lane_gain;
  double                     shadow_gain_db = 0.0;

  // The sequence number the node thread last took.
  std::uint32_t              taken_seqno = 0;

  // ---- Read and written without the mutex.

  // Raised by update_link() after every change. The node thread compares it
  // with the number it last took.
  std::atomic<std::uint32_t> seqno{0};

  // Slot index of the next window the link opens. Written by the node thread
  // at the start of each window, read by update_link() for its reply.
  std::atomic<std::uint64_t> next_slot{0};

  // Telemetry snapshot, written by the node thread each window and read by the
  // telemetry publisher thread through the seqlock below.
  TelemetrySnapshot          telemetry;
  std::atomic<std::uint64_t> telemetry_write_seq{0};

  // Count of profiles that took effect on a link whose chain has no leading
  // tdl step (accepted only with force). Such a profile is stored and changes
  // no output. ChannelStateManager::update_stats() sums the counters of all
  // links.
  std::atomic<std::uint64_t> force_inert_warnings{0};

  // ---- Fixed when the link is prepared. The update thread checks requests
  // against these without reading the topology.

  // Whether the link's chain starts with a tdl step. A tap profile needs one.
  bool                       chain_has_leading_tdl = false;
  // How many taps of the leading tdl step have a fading process: the step's
  // configured tap count when it fades, and 0 when it does not. The sub-rays
  // of those taps are drawn when the link is prepared, so a profile on a
  // fading link may not bring more taps.
  int                        fading_taps_hint = 0;
  // Whether the taps of the leading tdl step can change at runtime. False on
  // a CUDA node that stages its lanes on the host: that path reads the
  // configured taps, so a tap 0 value, a K-factor, a profile or a matrix
  // profile would change no output there.
  bool                       taps_updatable = true;
  // The link's dimensions. A profile matrix is Nr x Nt and a correlation is
  // Nr x Nr and Nt x Nt; neither may change at runtime.
  int                        nt_hint = 1;
  int                        nr_hint = 1;
  // Whether the link's model declares a fixed_mimo matrix. A fixed matrix is
  // folded into each lane's tap weights at load time, so the taps belong to
  // the lanes and a tap update, which addresses the link, is rejected. Set
  // when the link's lanes are loaded.
  bool                       fixed_mimo_declared = false;
  // Whether the link's model declares a spatial_correlation block. Declaring
  // it, even as `kind: iid`, is what allows a correlation update at runtime.
  bool                       correlation_declared = false;
  // Length of the leading tdl step's delay line in samples, and the sample
  // count of one window. The channel state manager sizes a profile's warmup
  // from them when it checks a request. Both are 0 on a link without a leading
  // tdl step.
  int dl_size_samples_hint = 0;
  int slot_count_hint      = 0;

  BrokerLinkControl() = default;

  // Pinned for the life of the channel state manager: the update thread and
  // the node thread both hold its address.
  BrokerLinkControl(const BrokerLinkControl&) = delete;
  BrokerLinkControl(BrokerLinkControl&&) = delete;
  BrokerLinkControl& operator=(const BrokerLinkControl&) = delete;
  BrokerLinkControl& operator=(BrokerLinkControl&&) = delete;
};

// Whether a tap profile can take effect on the link. A profile replaces the
// taps of the leading tdl step, so a chain without one has nothing to replace,
// and neither has a link whose taps cannot change at runtime. `force` stores
// the profile all the same; it then changes no output.
inline bool profile_can_take_effect(const BrokerLinkControl& ctl, bool force)
{
  return (ctl.chain_has_leading_tdl && ctl.taps_updatable) || force;
}

// Whether the link has a fading process for every tap of a profile of
// `n_taps` taps. Tap k of a profile uses the process of the link's tap k.
inline bool profile_fits_fading(const BrokerLinkControl& ctl, int n_taps)
{
  return ctl.fading_taps_hint == 0 || n_taps <= ctl.fading_taps_hint;
}

struct LinkUpdateResult {
  std::uint32_t seqno = 0;
  // Slot index of the window in which the update takes effect. Exact, except
  // when the request arrives while the node thread opens a window: the update
  // can then take effect one window earlier than reported, never later.
  std::uint64_t applied_at_slot = 0;
  // An earlier update was still waiting, and this one moved its time of effect.
  bool retimed_pending = false;
};

class LinkUpdate;

// The single entry for every change to a link's pending state.
//
// Under the link's mutex it runs `change`, computes the power gain of the new
// pending state, sets the time of effect and raises the sequence number once.
// Several changes made by one `change` therefore take effect in one window.
LinkUpdateResult update_link(BrokerLinkControl& ctl, std::uint64_t take_effect_at_slot,
                             const std::function<void(LinkUpdate&)>& change);

// What one channel update changes. update_link() hands it to the caller's
// function; the caller sets what the update changes and leaves the rest.
class LinkUpdate {
public:
  // The scalar values every lane of the link reads. A lane of a fixed-matrix
  // link reads its own tap 0 values instead of these.
  MutableParams& values;

  // Replaces the taps of every lane with one profile. Throws
  // std::invalid_argument when the profile cannot take effect on the link, or
  // has more taps than a fading link has fading processes.
  void set_profile(const ProfileShadow& profile);
  // Replaces the taps of each lane with that lane's profile. Throws as above;
  // lane 0 carries the force flag of the whole matrix.
  void set_matrix_profile(const MatrixProfileShadow& profile);
  void set_correlation(const CorrelationShadow& correlation);

private:
  friend LinkUpdateResult update_link(BrokerLinkControl&, std::uint64_t,
                                      const std::function<void(LinkUpdate&)>&);
  explicit LinkUpdate(BrokerLinkControl& ctl) : values(ctl.shadow), ctl_(ctl) {}
  BrokerLinkControl& ctl_;
};

// Recomputes the power gain of the pending state. The caller holds the mutex.
// Called by update_link(), and when a lane is registered.
void refresh_shadow_gain(BrokerLinkControl& ctl);

// Publishes a telemetry snapshot into ctl.telemetry with a seqlock. One
// writer: the link's node thread. Readers call read_telemetry_snapshot(),
// which retries when it meets a write in progress.
inline void publish_telemetry_snapshot(BrokerLinkControl& ctl,
                                       const TelemetrySnapshot& snap)
{
  const std::uint64_t pre = ctl.telemetry_write_seq.load(std::memory_order_relaxed);
  // Pre-bump to an odd value so any concurrent reader sees the
  // in-progress marker and retries.
  ctl.telemetry_write_seq.store(pre + 1, std::memory_order_release);
  ctl.telemetry = snap;
  // Post-bump to the next even value; readers compare pre vs post and
  // accept only if both even and equal.
  ctl.telemetry_write_seq.store(pre + 2, std::memory_order_release);
}

// Read the published telemetry snapshot using the seqlock pattern.
// Loops at most `max_retries` times before returning the most recent
// non-torn read or, if always torn, the last attempted copy. In
// practice the write window is sub-microsecond so two reads in a row
// almost always succeed.
inline TelemetrySnapshot read_telemetry_snapshot(const BrokerLinkControl& ctl,
                                                 int max_retries = 8)
{
  TelemetrySnapshot copy{};
  for (int attempt = 0; attempt < max_retries; ++attempt) {
    const std::uint64_t pre = ctl.telemetry_write_seq.load(std::memory_order_acquire);
    if (pre & 1ULL) continue;        // write in progress
    copy = ctl.telemetry;
    const std::uint64_t post = ctl.telemetry_write_seq.load(std::memory_order_acquire);
    if (pre == post) return copy;    // consistent snapshot
  }
  return copy;
}

}  // namespace ocg
