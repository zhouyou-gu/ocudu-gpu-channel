#include "ocudu_gpu_channel/runtime_control.h"

#include "ocudu_gpu_channel/interference_pruning.h"

#include <algorithm>
#include <stdexcept>

namespace ocg {

void LinkUpdate::set_profile(const ProfileShadow& profile)
{
  if (!profile_can_take_effect(ctl_, profile.force)) {
    throw std::invalid_argument("a tap profile needs a leading tdl step whose taps can change at runtime, or force");
  }
  if (!profile_fits_fading(ctl_, profile.n_taps)) {
    throw std::invalid_argument("a tap profile has more taps than the fading link");
  }
  ctl_.shadow_profile = profile;
  ctl_.shadow_taps = LinkTaps::Profile;
  ctl_.profile_pending = true;
  ctl_.matrix_profile_pending = false;
}

void LinkUpdate::set_matrix_profile(const MatrixProfileShadow& profile)
{
  if (!profile_can_take_effect(ctl_, profile.lanes[0].force)) {
    throw std::invalid_argument("a matrix profile needs a leading tdl step whose taps can change at runtime, or force");
  }
  for (int lane = 0; lane < profile.lane_count; ++lane) {
    if (!profile_fits_fading(ctl_, profile.lanes[lane].n_taps)) {
      throw std::invalid_argument("a matrix profile has more taps than the fading link");
    }
  }
  ctl_.shadow_matrix_profile = profile;
  ctl_.shadow_taps = LinkTaps::MatrixProfile;
  ctl_.matrix_profile_pending = true;
  ctl_.profile_pending = false;
}

void LinkUpdate::set_correlation(const CorrelationShadow& correlation)
{
  ctl_.shadow_correlation = correlation;
  ctl_.correlation_pending = true;
}

void refresh_shadow_gain(BrokerLinkControl& ctl)
{
  // Every lane's gain is computed from the link's pending values and the
  // lane's own gain model.
  for (std::size_t l = 0; l != ctl.lane_gain_models.size(); ++l) {
    if (!ctl.lane_gain_models[l].present) {
      continue;
    }
    ctl.shadow_lane_gain[l] = lane_power_gain(
        ctl.lane_gain_models[l], ctl.shadow,
        lane_profile(ctl.shadow_taps, ctl.shadow_profile, ctl.shadow_matrix_profile,
                     static_cast<int>(l)));
  }
  ctl.shadow_gain_db = link_gain_db(ctl.lane_gain_models, ctl.shadow_lane_gain);
}

LinkUpdateResult update_link(BrokerLinkControl& ctl, std::uint64_t take_effect_at_slot,
                             const std::function<void(LinkUpdate&)>& change)
{
  const std::lock_guard<std::mutex> lock(ctl.mutex);
  LinkUpdate update(ctl);
  change(update);
  refresh_shadow_gain(ctl);

  const std::uint64_t earlier = ctl.take_effect_at_slot;
  const std::uint32_t seqno = ctl.seqno.load() + 1;
  const bool earlier_waits = ctl.taken_seqno + 1 != seqno;
  ctl.take_effect_at_slot = take_effect_at_slot;
  // The sequence number goes first and the slot is read second. The node
  // thread writes its slot first and reads the sequence number second. So if
  // the slot read here is still the old one, the node thread has not yet read
  // the sequence number and takes this update in the window it is opening.
  ctl.seqno.store(seqno);
  const std::uint64_t next = ctl.next_slot.load();
  return LinkUpdateResult{
      .seqno = seqno,
      .applied_at_slot = std::max(take_effect_at_slot, next),
      .retimed_pending = earlier_waits && std::max(earlier, next) != std::max(take_effect_at_slot, next)};
}

} // namespace ocg
