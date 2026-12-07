#pragma once

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/runtime_control.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <vector>

namespace ocg {

// Number of evenly-spaced IQ samples used to estimate a pruned TX port's
// instantaneous power when `runtime.prune_fold_to_awgn` is enabled. Kept small
// so host overhead stays negligible while still tracking silent slots (e.g.
// TDD UL/idle) and differing radio transmit scales without a fixed constant.
constexpr std::size_t kPrunePowerProbes = 64;

inline double db_to_power(double db)
{
  return std::pow(10.0, db / 10.0);
}

inline double power_to_db(double power)
{
  if (power <= 0.0) {
    return -std::numeric_limits<double>::infinity();
  }
  return 10.0 * std::log10(power);
}

// Copies from a lane's model the steps that set the lane's power gain.
inline LaneGainModel lane_gain_model(const ModelConfig& model, int rx_port)
{
  LaneGainModel lane;
  lane.present = true;
  lane.rx_port = rx_port;
  for (const auto& step : model.chain) {
    LaneGainModel::Step copy;
    copy.type = step.type;
    switch (step.type) {
      case ModelStepType::Tdl:
        for (const auto& tap : step.taps) {
          copy.tap_gain_db.push_back(tap.gain_db);
        }
        break;
      case ModelStepType::Gain: {
        const auto it = step.params.find("gain_db");
        copy.gain_db = (it == step.params.end()) ? 0.0 : it->second;
        break;
      }
      case ModelStepType::PathLoss:
        break;
      case ModelStepType::Phase:
      case ModelStepType::Cfo:
      case ModelStepType::Awgn:
        continue; // no effect on the power gain
    }
    lane.steps.push_back(std::move(copy));
  }
  return lane;
}

// The profile that replaces a lane's configured taps, or nullptr when the lane
// reads its configured taps.
inline const ProfileShadow* lane_profile(LinkTaps taps, const ProfileShadow& profile,
                                         const MatrixProfileShadow& matrix, int lane_index)
{
  if (taps == LinkTaps::MatrixProfile && lane_index >= 0 && lane_index < matrix.lane_count) {
    return &matrix.lanes[lane_index];
  }
  return taps == LinkTaps::Profile ? &profile : nullptr;
}

// Linear power gain of one lane: the energy of its tdl taps, times its fixed
// Gain steps (which include the folded `tx_scale_db`), times its path loss.
// `profile` replaces the configured taps when it is not null. Without a
// profile the first tap's gain is the link value `tap0_gain_db`, except on a
// lane that owns its first tap.
//
// This is the one function behind the decision to prune a physical link and
// behind the noise a pruned lane adds, on both backends.
inline double lane_power_gain(const LaneGainModel& lane, const MutableParams& values,
                              const ProfileShadow* profile)
{
  double gain = 1.0;
  for (const auto& step : lane.steps) {
    switch (step.type) {
      case ModelStepType::Tdl: {
        double tap_energy = 0.0;
        if (profile != nullptr) {
          for (int t = 0; t < profile->n_taps; ++t) {
            tap_energy += db_to_power(profile->taps[t].gain_db);
          }
        } else {
          for (std::size_t t = 0; t != step.tap_gain_db.size(); ++t) {
            const double tap_db = (t == 0 && !lane.own_tap0)
                                      ? static_cast<double>(values.tap0_gain_db)
                                      : step.tap_gain_db[t];
            tap_energy += db_to_power(tap_db);
          }
        }
        gain *= tap_energy;
        break;
      }
      case ModelStepType::Gain:
        gain *= db_to_power(step.gain_db);
        break;
      case ModelStepType::PathLoss:
        gain *= db_to_power(-static_cast<double>(values.path_loss_db));
        break;
      case ModelStepType::Phase:
      case ModelStepType::Cfo:
      case ModelStepType::Awgn:
        break;
    }
  }
  return gain;
}

// Power gain of a physical link in dB: the gain of its strongest RX port,
// which is the sum of the gains of the lanes that end at that port.
inline double link_gain_db(const std::vector<LaneGainModel>& lanes,
                           const std::vector<double>& lane_gain)
{
  std::vector<double> row_gain;
  for (std::size_t l = 0; l != lanes.size(); ++l) {
    if (!lanes[l].present) {
      continue;
    }
    const auto row = static_cast<std::size_t>(lanes[l].rx_port);
    if (row_gain.size() <= row) {
      row_gain.resize(row + 1, 0.0);
    }
    row_gain[row] += lane_gain[l];
  }
  double max_row_gain = 0.0;
  for (const double gain : row_gain) {
    max_row_gain = std::max(max_row_gain, gain);
  }
  return power_to_db(max_row_gain);
}

// Evaluates whether a physical link stays active given its current effective
// power gain in dB, threshold, and hysteresis margin.
inline bool evaluate_pruning_active(bool currently_active,
                                    bool initialized,
                                    double link_gain_db,
                                    double threshold_db,
                                    double hysteresis_db)
{
  if (!initialized || currently_active) {
    return link_gain_db >= threshold_db;
  }
  return link_gain_db >= (threshold_db + hysteresis_db);
}

// Deterministic uniform-stride power estimate for `prune_fold_to_awgn`.
inline double estimate_tx_power_subsampled(std::span<const IqSample> samples)
{
  const std::size_t n = samples.size();
  if (n == 0) {
    return 0.0;
  }
  const std::size_t probes = std::min(n, kPrunePowerProbes);
  double sum = 0.0;
  if (probes == n) {
    for (std::size_t i = 0; i != n; ++i) {
      const double si = samples[i].i;
      const double sq = samples[i].q;
      sum += si * si + sq * sq;
    }
  } else {
    for (std::size_t p = 0; p != probes; ++p) {
      const std::size_t idx = (p * n) / probes;
      const double si = samples[idx].i;
      const double sq = samples[idx].q;
      sum += si * si + sq * sq;
    }
  }
  return sum / static_cast<double>(probes);
}

} // namespace ocg
