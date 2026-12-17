#pragma once
// State owned by a physical link: its absolute time, its lanes' fading grids,
// and its control block.
//
// Both are here for the same reason. A physical link's lanes are realisations
// of ONE channel: they share a time origin, and from M3 they also share a
// correlation structure. State that a single lane could advance or redraw on
// its own is state that can drift out of that shared reality, so it lives once
// per link and lanes only reference it.
//
// A link's stochastic channel evolves in time, and every lane of that link is
// a realisation of the SAME channel at the SAME instant: the matrix H(t) in
// y = H(t)x is one object with one time origin. Two lanes reading different
// instants would still produce plausible IQ, and the relay would keep running,
// but the output would no longer be the y = Hx the topology describes.
//
// Before M2.3 each lane carried its own `slot_start_samples` accumulator and
// advanced it itself. They stayed in step, but only because the node producer
// happens to hand every lane the same sample count each slot -- a side effect
// of today's broker, not an invariant of the model. This type removes the
// possibility instead of relying on the coincidence: the counter lives once per
// physical link, lanes read it, and nothing per-lane can advance it. It is the
// same move M0 made for cursors, applied to time.
//
// Ownership and threading: a physical link has exactly one destination node, so
// all of its lanes are processed by that node's producer thread. One writer per
// clock, no lock needed. The channel state manager (channel_state.h) holds the
// clocks and advances each clock of a window exactly once, after the window's
// lanes have read it.

#include "ocudu_gpu_channel/correlation.h"
#include "ocudu_gpu_channel/delay.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <complex>
#include <iostream>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace ocg {

// Per-edge lower-triangular correlation weight row derived by the Channel
// State Manager from a link's mixing factor L = M_rx (x) M_tx.
//
// count == 0 marks the uncorrelated (iid) fast path: the edge uses only its
// own source fading stream with unit weight (1 + 0j), staying bit-identical
// to the pre-correlation path.
// count > 0 provides {L_{l,0}, ..., L_{l,count-1}} (count == l + 1 since L is
// lower triangular).
struct EdgeCorrelationWeights {
  int count = 0;
  std::array<std::complex<float>, kMaxCorrelatedLanes> weights{};
};

struct PhysicalLinkClock {
  // Sample index, counted from the start of the run, of the first sample of
  // the slot about to be processed. Advanced by the slot's sample count once
  // the slot is done.
  std::uint64_t slot_start_samples = 0;
};

// This slot's Jakes grids for every lane of one physical link (M3.3).
//
// Indexed [lane][chain step], lane order l = r*Nt + t. Filled by a pass that
// runs before any lane of the slot is shaped, so that M3.4 can apply the
// cross-lane mixing in between -- correlation needs every lane's grid at once,
// which is impossible while a lane builds its grid inside its own convolution.
//
// Written by the one producer thread that owns the link's destination node, so
// no locking: a physical link has exactly one destination.
struct PhysicalLinkFading {
  std::vector<std::vector<FadingGrid>> lane_grids;

  // M3.4: the lane mixing matrix L, row-major, lanes x lanes, with L L^H = R.
  // EMPTY for an iid link, and an empty matrix means the mixing step is skipped
  // outright rather than multiplied by the identity -- multiplying would change
  // the order of float operations and cost the bit-exact evidence that an
  // uncorrelated topology still behaves exactly as it did before M3.
  std::vector<std::complex<float>> mixing;
  int lanes = 1;
  // Which lanes have had their grid built for the slot in progress. Mixing
  // reads every lane of the link at once, so it has to know they are all there:
  // a stale row would be silently mixed into the others.
  std::vector<char> lane_ready;

  void begin_slot()
  {
    lane_ready.assign(static_cast<std::size_t>(std::max(lanes, 1)), 0);
  }

  // Sizes the table for a link of `lane_count` lanes whose model chain has
  // `steps` steps. Idempotent, and cheap after the first slot: the grids keep
  // their storage across slots and are overwritten in place.
  void reshape(std::size_t lane_count, std::size_t steps)
  {
    if (lane_grids.size() < lane_count) {
      lane_grids.resize(lane_count);
    }
    for (auto& per_step : lane_grids) {
      if (per_step.size() < steps) {
        per_step.resize(steps);
      }
    }
    if (lane_ready.size() < lane_count) {
      lane_ready.resize(lane_count, 0);
    }
  }

  // Derives the lower-triangular weight row {L_{l,0}, ..., L_{l,l}} for one
  // lane of this link. Returns count == 0 for iid links (empty mixing matrix).
  EdgeCorrelationWeights edge_weights(int lane_index) const
  {
    EdgeCorrelationWeights out;
    if (mixing.empty()) {
      return out;
    }
    const int n = lanes;
    if (lane_index < 0 || lane_index >= n || n > kMaxCorrelatedLanes ||
        mixing.size() < static_cast<std::size_t>(n) * static_cast<std::size_t>(n)) {
      return out;
    }
    out.count = lane_index + 1;
    const std::complex<float>* row =
        mixing.data() + static_cast<std::size_t>(lane_index) * static_cast<std::size_t>(n);
    for (int c = 0; c != out.count; ++c) {
      out.weights[static_cast<std::size_t>(c)] = row[c];
    }
    return out;
  }

  // Replaces the link's independent grids w with the correlated g = L w, at
  // every tap and every grid point of the chain-leading step.
  //
  // Only the leading step is mixed. It is the propagation step -- the channel
  // itself -- and the validator requires a correlated model to lead with a
  // fading tdl, so "the correlated step" and "step 0" are the same thing by
  // construction rather than by convention.
  void apply_mixing()
  {
    if (mixing.empty()) {
      return; // iid: untouched, so bit-identical to the pre-M3 path
    }
    const auto n = static_cast<std::size_t>(lanes);
    for (std::size_t l = 0; l != n; ++l) {
      if (l >= lane_ready.size() || lane_ready[l] == 0) {
        throw std::runtime_error(
            "spatial correlation needs every lane of the link in the same slot, "
            "but one lane's grid was not built");
      }
    }
    const FadingGrid& first = lane_grids[0][0];
    const std::size_t taps = first.taps;
    const std::size_t points = first.points;
    if (taps == 0 || points == 0) {
      return;
    }
    if (scratch.size() < n) {
      scratch.resize(n);
    }
    for (std::size_t k = 0; k != taps; ++k) {
      for (std::size_t g = 0; g != points; ++g) {
        for (std::size_t l = 0; l != n; ++l) {
          scratch[l] = lane_grids[l][0].tap(k)[g];
        }
        for (std::size_t l = 0; l != n; ++l) {
          std::complex<float> acc{0.0F, 0.0F};
          const std::complex<float>* row = mixing.data() + l * n;
          for (std::size_t c = 0; c != n; ++c) {
            acc += row[c] * scratch[c];
          }
          lane_grids[l][0].tap(k)[g] = acc;
        }
      }
    }
  }

private:
  std::vector<std::complex<float>> scratch;
};

// Everything one physical link owns, in one place.
//
// The link has one control block, one slot counter and one point per window
// at which a pending update takes effect. Every lane of the link therefore
// takes an update in the same window: a window in which half the lanes read
// the new channel matrix would be two matrices mixed together.
struct PhysicalLinkRuntime {
  PhysicalLinkClock clock;
  PhysicalLinkFading fading;

  // `control` holds the pending state, which the update thread writes. `live`
  // is what the chain reads. snap_physical_link() copies one to the other at
  // the start of a window, when the sequence number has moved.
  BrokerLinkControl control;
  MutableParams live;
  std::uint32_t live_seqno = 0;
  // The slot index of the next window: one definition of "which window is
  // this" for every lane, which is what take_effect_at_slot refers to.
  std::uint64_t next_slot = 0;

  // The tap profile in effect. A tap layout belongs to the channel, and the
  // channel is the link.
  ProfileShadow live_profile;
  bool live_profile_active = false;
  MatrixProfileShadow live_matrix_profile;
  bool live_matrix_profile_active = false;
  // Warmup window after a profile cleared the delay lines. The delay lines
  // are per lane, so the caller clears every lane of the link.
  std::uint64_t warmup_until_slot = 0;

  // Power gain of the state in effect: one linear gain per lane index, and
  // the link's gain in dB. Set when the lanes are registered, then copied
  // from the pending state with every update that takes effect.
  std::vector<double> lane_gain;
  double gain_db = 0.0;

  // Summaries for telemetry and spatial correlation. Decisions live on lanes.
  std::size_t active_lanes = 0;
  std::size_t total_lanes = 0;
};

// What changed for a link at the start of a window, for the caller to apply to
// every lane of the link.
struct LinkSnapOutcome {
  // An update took effect. The link's values and gain are the new ones.
  bool values_changed = false;
  // The update changed what the leading tdl step reads: a tap 0 value, the
  // K-factor, or a profile. A backend that keeps a copy of a lane's taps
  // rebuilds it; path loss, SNR, CFO and correlation are not part of it.
  bool taps_changed = false;
  bool profile_activated = false;
  bool matrix_profile_activated = false;
  bool history_reset_required = false;
  // The link's mixing matrix was replaced, so a backend that keeps a device
  // copy has to upload it before the window's kernels run.
  bool correlation_changed = false;
};

// Opens a window for one link: takes the pending update when it is due.
// Runs once per link per window, before any of its lanes is shaped, and before
// the window's sample count is known.
//
// Called by the channel state manager, so both backends see one rule for when
// an update takes effect.
inline LinkSnapOutcome snap_physical_link(PhysicalLinkRuntime& link, const std::string& link_id)
{
  BrokerLinkControl& ctl = link.control;
  const std::uint64_t snap_idx = link.next_slot;
  link.next_slot = snap_idx + 1;
  // Written before the sequence number is read: see update_link().
  ctl.next_slot.store(snap_idx + 1);

  LinkSnapOutcome outcome;
  bool profile_is_inert = false;
  // With no update this is one atomic load. The mutex is taken only when the
  // sequence number has moved, and held while the pending state is copied, so
  // the copy holds all of an update or none of it.
  if (ctl.seqno.load() != link.live_seqno) {
    const std::lock_guard<std::mutex> lock(ctl.mutex);
    if (ctl.take_effect_at_slot <= snap_idx) {
      outcome.taps_changed = ctl.profile_pending || ctl.matrix_profile_pending ||
                             ctl.shadow.tap0_delay_samples != link.live.tap0_delay_samples ||
                             ctl.shadow.tap0_gain_db != link.live.tap0_gain_db ||
                             ctl.shadow.tap0_phase_rad != link.live.tap0_phase_rad ||
                             ctl.shadow.los_k_db != link.live.los_k_db;
      link.live = ctl.shadow;
      link.live_seqno = ctl.seqno.load();
      ctl.taken_seqno = link.live_seqno;
      link.lane_gain = ctl.shadow_lane_gain; // same size: no allocation
      link.gain_db = ctl.shadow_gain_db;
      outcome.values_changed = true;

      if (ctl.profile_pending) {
        link.live_profile = ctl.shadow_profile;
        ctl.profile_pending = false;
        link.live_profile_active = true;
        link.live_matrix_profile_active = false;
        outcome.profile_activated = true;
        outcome.history_reset_required = true;
        profile_is_inert = !profile_can_take_effect(ctl, /*force=*/false);
      }
      if (ctl.matrix_profile_pending) {
        // A change of gains and phases only keeps the delay lines.
        const bool preserve_history = link.live_matrix_profile_active &&
            matrix_history_compatible(link.live_matrix_profile, ctl.shadow_matrix_profile);
        link.live_matrix_profile = ctl.shadow_matrix_profile;
        ctl.matrix_profile_pending = false;
        link.live_matrix_profile_active = true;
        // A matrix profile replaces a single profile: one of the two is in
        // effect, never both.
        link.live_profile_active = false;
        outcome.matrix_profile_activated = true;
        outcome.history_reset_required = !preserve_history;
      }
      // A correlation has no warmup: it is a linear map applied to the grids
      // after they are generated, so it carries no state from window to window.
      if (ctl.correlation_pending) {
        const auto& staged = ctl.shadow_correlation;
        if (staged.lanes <= 0) {
          link.fading.mixing.clear(); // back to iid
        } else {
          const auto n = static_cast<std::size_t>(staged.lanes);
          link.fading.mixing.assign(n * n, std::complex<float>{0.0F, 0.0F});
          for (std::size_t k = 0; k != n * n; ++k) {
            link.fading.mixing[k] = std::complex<float>(staged.mixing_re[k], staged.mixing_im[k]);
          }
        }
        ctl.correlation_pending = false;
        outcome.correlation_changed = true;
      }
    }
  }
  if (profile_is_inert) {
    // Accepted with force on a link where it cannot take effect: the profile
    // is stored, and no step reads it.
    std::cout << "event=control_force_warning link_id=" << link_id << " reason=\""
              << (ctl.chain_has_leading_tdl ? "link is staged on the host"
                                            : "chain has no leading tdl")
              << "; profile stored but inert\"\n";
    ctl.force_inert_warnings.fetch_add(1, std::memory_order_relaxed);
  }
  return outcome;
}

// Completes the window that snap_physical_link() opened, once its sample count
// is known: sizes the warmup that a cleared delay line needs, publishes the
// link's telemetry, and advances the link's clock by `count`.
//
// `outcome` is what snap_physical_link() returned for this window.
inline void complete_physical_link(PhysicalLinkRuntime& link, const std::string& link_id,
                                   const LinkSnapOutcome& outcome, std::size_t count)
{
  const std::uint64_t snap_idx = link.next_slot - 1;
  std::uint64_t warmup_begin_unix_ns = 0;
  std::uint64_t warmup_end_unix_ns = 0;
  const auto wall_clock_unix_ns = [] {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
  };
  if (outcome.history_reset_required) {
    // Size the warmup window from the leading tdl's delay line. The delay
    // lines were cleared by the backend, one per lane.
    std::size_t dl_size = static_cast<std::size_t>(
        std::max(0, link.control.dl_size_samples_hint));
    const auto include_profile_delay = [&](const ProfileShadow& profile) {
      for (int tap = 0; tap < profile.n_taps; ++tap) {
        dl_size = std::max(
            dl_size,
            static_cast<std::size_t>(std::ceil(profile.taps[tap].delay_samples)) +
                static_cast<std::size_t>(kTdlFracFilterTaps));
      }
    };
    if (outcome.matrix_profile_activated) {
      for (int lane = 0; lane < link.live_matrix_profile.lane_count; ++lane) {
        include_profile_delay(link.live_matrix_profile.lanes[lane]);
      }
    }
    const std::uint64_t warmup_slots =
        count == 0 ? 1 : std::max<std::uint64_t>(1, (dl_size + count - 1) / count);
    link.warmup_until_slot = snap_idx + warmup_slots;
    warmup_begin_unix_ns = wall_clock_unix_ns();
    std::cout << "event=control_warmup_begin slot=" << snap_idx
              << " link_id=" << link_id << " dl_samples=" << dl_size
              << " warmup_slots=" << warmup_slots << '\n';
  }

  // This window closes the warmup.
  if (link.warmup_until_slot != 0 && snap_idx >= link.warmup_until_slot) {
    warmup_end_unix_ns = wall_clock_unix_ns();
    std::cout << "event=control_warmup_end slot=" << snap_idx
              << " link_id=" << link_id << '\n';
    link.warmup_until_slot = 0;
  }

  // One telemetry frame per link per window.
  {
    // The broker writes its timing of the last completed call into the same
    // snapshot, on this thread, so the two writers are ordered without a lock.
    TelemetrySnapshot ts = read_telemetry_snapshot(link.control);
    ts.slot = snap_idx;
    ts.live_seqno = link.live_seqno;
    ts.live = link.live;
    ts.profile_active = link.live_profile_active || link.live_matrix_profile_active;
    ts.matrix_profile_active = link.live_matrix_profile_active;
    ts.nt = link.control.nt_hint;
    ts.nr = link.control.nr_hint;
    ts.active = link.active_lanes != 0;
    ts.active_lanes = link.active_lanes;
    ts.total_lanes = link.total_lanes;
    ts.gain_db = link.gain_db;
    ts.warmup_until_slot = link.warmup_until_slot;
    if (warmup_begin_unix_ns != 0) {
      ++ts.warmup_event_seq;
      ts.warmup_profile_seqno = link.live_seqno;
      ts.warmup_begin_slot = snap_idx;
      ts.warmup_end_slot = 0;
      ts.warmup_begin_unix_ns = warmup_begin_unix_ns;
      ts.warmup_end_unix_ns = 0;
    }
    if (warmup_end_unix_ns != 0) {
      ts.warmup_end_slot = snap_idx;
      ts.warmup_end_unix_ns = warmup_end_unix_ns;
    }
    publish_telemetry_snapshot(link.control, ts);
  }

  // Once per link, not once per lane: the lanes of a link share one time.
  link.clock.slot_start_samples += count;
}

} // namespace ocg
