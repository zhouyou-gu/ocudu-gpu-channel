#pragma once

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/sample_executor.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <random>
#include <span>
#include <vector>

namespace ocg {

// Length of the windowed-sinc fractional-delay filter used by the `tdl` chain
// step. Eight taps with a Hamming window is the standard SDR convention --
// flat to ~0.05 dB across the passband at 23.04 MS/s for our use case, with a
// per-output-sample cost (8 complex multiply-adds) that does not dominate the
// per-tap loop at the tap counts the validator allows (<= 64). Kept as an
// odd-named constant so future Phase 1.x work can lift it without touching
// every call site.
constexpr int kTdlFracFilterTaps = 8;

// Builds an 8-tap Hamming-windowed sinc filter that resolves a fractional
// sample offset `frac` in [0, 1). The filter is convolved against input
// samples around the integer-aligned read position so that
//   y[n] = sum_{i=0..7} out[i] * x[(n - tau_int) + 3 - i]
// yields x evaluated at time (n - tau_int - frac). For frac == 0 the
// coefficients collapse to a unit impulse at i == 3 (sinc(integer) = 0
// elsewhere, sinc(0) = 1), so an integer-only delay falls out of this same
// filter without a separate code path. Coefficients are DC-normalised so a
// constant input passes through unchanged.
inline void compute_windowed_sinc_taps(double frac,
                                       std::array<float, kTdlFracFilterTaps>& out)
{
  constexpr int N = kTdlFracFilterTaps;
  constexpr int K = N / 2;
  constexpr double pi = std::numbers::pi;

  double sum = 0.0;
  for (int i = 0; i < N; ++i) {
    const double x = static_cast<double>(i - (K - 1)) - frac;
    double sinc_x;
    if (std::fabs(x) < 1e-12) {
      sinc_x = 1.0;
    } else {
      const double pix = pi * x;
      sinc_x = std::sin(pix) / pix;
    }
    // Hamming window over the 8-tap aperture, centred on (N - 1) / 2 = 3.5.
    const double window =
        0.54 - 0.46 * std::cos(2.0 * pi * static_cast<double>(i) / static_cast<double>(N - 1));
    const double coeff = sinc_x * window;
    out[static_cast<std::size_t>(i)] = static_cast<float>(coeff);
    sum += coeff;
  }
  if (std::fabs(sum) > 1e-12) {
    const float inv_sum = static_cast<float>(1.0 / sum);
    for (auto& c : out) {
      c *= inv_sum;
    }
  }
}

// A host convolution keeps the input suffix. GPU filtering uses the same
// interpolation coefficients but reads older samples from the TX port.
inline std::size_t tdl_history_samples(const std::vector<TapSpec>& taps)
{
  double max_tau = 0.0;
  for (const auto& tap : taps) max_tau = std::max(max_tau, tap.delay_samples);
  return static_cast<std::size_t>(std::ceil(max_tau)) + kTdlFracFilterTaps;
}

inline std::size_t prepare_tdl_coefficients(
    const std::vector<TapSpec>& taps,
    std::vector<std::array<float, kTdlFracFilterTaps>>& polyphase)
{
  polyphase.resize(taps.size());
  for (std::size_t k = 0; k != taps.size(); ++k) {
    const double tau = taps[k].delay_samples;
    compute_windowed_sinc_taps(tau - std::floor(tau), polyphase[k]);
  }
  return tdl_history_samples(taps);
}

inline void prepare_tdl_state(const std::vector<TapSpec>& taps,
                              std::vector<std::array<float, kTdlFracFilterTaps>>& polyphase,
                              std::vector<IqSample>& delay_line)
{
  const auto ring_size = prepare_tdl_coefficients(taps, polyphase);
  if (delay_line.size() < ring_size) {
    delay_line.assign(ring_size, IqSample{0.0F, 0.0F});
  }
}

// The delay line holds the raw input suffix in time order. Short windows
// retain the older samples still needed by the next window.
inline void append_delay_samples(std::span<IqSample> history, std::span<const IqSample> input)
{
  const auto count = std::min(history.size(), input.size());
  if (count == 0) return;
  const auto retained = history.subspan(count);
  std::move(retained.begin(), retained.end(), history.begin());
  std::copy(input.last(count).begin(), input.end(), history.last(count).begin());
}

// Multi-tap windowed-sinc convolution shared by both backends. For each output
// sample n, sum over taps k:
//   y[n] = sum_k a_k * sum_{i=0..7} polyphase[k][i] * x[(n - floor(tau_k)) + 3 - i]
// where a_k = 10^(gain_db_k/20) * exp(j * phase_rad_k). Indices below zero read
// from the `delay_line` ring (previous-slot tail). The ring is rolled forward
// after the convolution so the next call's negative-index reads stay valid.
//
// `taps` and `polyphase` are read-only views into the link's prepared state;
// `delay_line` is the cross-slot history ring, mutated in place. `in` and
// `out` must not alias. Both CPU and CUDA staging paths call this function --
// there is one implementation of the math.
inline void apply_tdl_step(const IqSample* in,
                           IqSample* out,
                           std::size_t count,
                           const std::vector<TapSpec>& taps,
                           const std::vector<std::array<float, kTdlFracFilterTaps>>& polyphase,
                           std::vector<IqSample>& delay_line,
                           SampleExecutor* executor = nullptr)
{
  const auto count_pd = static_cast<std::ptrdiff_t>(count);
  const auto ring_size = static_cast<std::ptrdiff_t>(delay_line.size());
  // Window-sinc forward look: the filter centred at i=3 reads up to n + 3 in
  // the worst case (tau_int = 0, last sample of slot). Those samples are
  // future-of-current-slot and not yet available -- treat them as zero, the
  // same way pre-stream history reads from before delay_line is zero. Bug
  // surfaced by remote RTX 5090 / gcc validation (the Mac/clang build was
  // hiding it because OOB reads happened to return zero in practice).
  const auto read = [&](std::ptrdiff_t idx) -> IqSample {
    if (idx >= count_pd) {
      return IqSample{0.0F, 0.0F};
    }
    if (idx >= 0) {
      return in[static_cast<std::size_t>(idx)];
    }
    const std::ptrdiff_t ring_idx = ring_size + idx;
    if (ring_idx < 0) {
      return IqSample{0.0F, 0.0F};
    }
    return delay_line[static_cast<std::size_t>(ring_idx)];
  };
  struct StaticTap { float gain, cos_phi, sin_phi; };
  std::vector<StaticTap> weights;
  weights.reserve(taps.size());
  for (const auto& tap : taps) {
    weights.push_back({static_cast<float>(std::pow(10.0, tap.gain_db / 20.0)),
                       static_cast<float>(std::cos(tap.phase_rad)),
                       static_cast<float>(std::sin(tap.phase_rad))});
  }
  const auto calculate = [&](std::size_t begin, std::size_t end) {
    for (std::size_t n = begin; n != end; ++n) {
      IqSample acc{0.0F, 0.0F};
      for (std::size_t k = 0; k != taps.size(); ++k) {
        const TapSpec& tap = taps[k];
        const std::ptrdiff_t tau_int =
            static_cast<std::ptrdiff_t>(std::floor(tap.delay_samples));
        const auto& h = polyphase[k];
        IqSample x{0.0F, 0.0F};
        for (int i = 0; i < kTdlFracFilterTaps; ++i) {
          const std::ptrdiff_t read_idx =
              static_cast<std::ptrdiff_t>(n) - tau_int + 3 - i;
          const IqSample s = read(read_idx);
          x.i += h[static_cast<std::size_t>(i)] * s.i;
          x.q += h[static_cast<std::size_t>(i)] * s.q;
        }
        const auto& [gain, cos_phi, sin_phi] = weights[k];
        const float rotated_i = x.i * cos_phi - x.q * sin_phi;
        const float rotated_q = x.i * sin_phi + x.q * cos_phi;
        acc.i += gain * rotated_i;
        acc.q += gain * rotated_q;
      }
      out[n] = acc;
    }
  };
  if (executor) executor->for_each_range(count, calculate);
  else calculate(0, count);
  append_delay_samples(delay_line, {in, count});
}

// Number of sinusoids per tap in the Jakes / sum-of-sinusoids generator.
// Emulator choice since e48e95c. This matches the num_sinusoids default
// in NVIDIA Sionna's TDL model. Both backends use the same count and seeds
// to compare direct evaluation against the earlier interpolation method.
constexpr int kTdlFadingSinusoids = 20;

// Per-lane runtime state for the `tdl` fading sub-config. Populated once at
// prepare time from a deterministic seed and read-only afterwards. All
// randomness is in the per-tap alpha / phi arrays drawn here; the kernel turns
// them into a Doppler-shaped stochastic process at apply time. tap_alpha /
// tap_phi / tap_phi_los are sized to the tap count; non-LOS taps still get a
// tap_phi_los draw (kept for determinism: same seed -> same random sequence
// regardless of which taps are LOS).
//
// Note what is NOT here: the absolute time. Time belongs to the physical link
// (PhysicalLinkClock in physical_link.h) and is passed in per call, so a lane
// cannot hold a clock of its own and drift from its siblings.
struct TdlFadingState {
  bool enabled = false;
  double f_d_max_hz = 0.0;
  std::vector<std::complex<float>> stationary;  // One independent realization per zero-Doppler tap.
  std::vector<std::array<float, kTdlFadingSinusoids>> tap_alpha;  // sub-ray angles in [0, 2pi)
  std::vector<std::array<float, kTdlFadingSinusoids>> tap_phi;    // initial phases in [0, 2pi)
  std::vector<float> tap_phi_los;                                 // LOS specular initial phase
};

// One-shot RNG setup for a tdl step's fading sub-config. Both backends call
// this with the same seed (typically hash of "<link_key>:fading:<step_idx>")
// so the CPU and CUDA backends use the same sinusoid parameters. The seed determines all sub-ray angles, all sub-ray initial phases,
// and every tap's LOS specular initial phase, drawn in a deterministic order
// from std::mt19937_64. No-op when `step.fading_enabled` is false.
//
// Sample rate is NOT needed here -- alpha / phi are dimensionless angles, and
// every per-time-domain conversion (Doppler and LOS phase increments)
// is done at apply time where the sample rate is in scope.
inline void prepare_tdl_fading_state(const ModelStep& step,
                                     std::uint64_t seed,
                                     TdlFadingState& state)
{
  state.enabled = step.fading_enabled;
  state.f_d_max_hz = step.fading_f_d_max_hz;
  state.stationary.clear();
  if (!step.fading_enabled) {
    state.tap_alpha.clear();
    state.tap_phi.clear();
    state.tap_phi_los.clear();
    return;
  }
  if (step.fading_spectrum != FadingSpectrum::Jakes) {
    throw std::runtime_error("only the Jakes fading spectrum is implemented");
  }
  const std::size_t n_taps = step.taps.size();
  state.tap_alpha.assign(n_taps, std::array<float, kTdlFadingSinusoids>{});
  state.tap_phi.assign(n_taps, std::array<float, kTdlFadingSinusoids>{});
  state.tap_phi_los.assign(n_taps, 0.0F);
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<double> uniform_2pi(0.0,
                                                     2.0 * std::numbers::pi);
  for (std::size_t k = 0; k != n_taps; ++k) {
    for (int m = 0; m < kTdlFadingSinusoids; ++m) {
      state.tap_alpha[k][m] = static_cast<float>(uniform_2pi(rng));
      state.tap_phi[k][m] = static_cast<float>(uniform_2pi(rng));
    }
    // Always draw a LOS phase, even for non-LOS taps -- keeps the per-tap RNG
    // stream advance count fixed so flipping is_los doesn't reshuffle the
    // remaining taps' draws.
    state.tap_phi_los[k] = static_cast<float>(uniform_2pi(rng));
  }
  if (state.f_d_max_hz == 0.0) {
    for (const auto& phases : state.tap_phi) {
      std::complex<double> sum{};
      for (float phase : phases) sum += std::polar(1.0, static_cast<double>(phase));
      state.stationary.emplace_back(sum / std::sqrt(static_cast<double>(kTdlFadingSinusoids)));
    }
  }
}

// CPU reference. Each tap stores one constant or a value at every IQ index.
// The CPU mixes independent sources across ports before applying the taps.
struct FadingSamples {
  std::size_t samples = 0;
  std::size_t taps = 0;
  std::vector<std::complex<float>> values;

  std::complex<float>* tap(std::size_t k) { return values.data() + k * samples; }
  const std::complex<float>* tap(std::size_t k) const { return values.data() + k * samples; }
};

inline void generate_fading_samples(const TdlFadingState& fading,
                                    std::size_t n_taps,
                                    std::size_t count,
                                    std::uint64_t sample_rate_hz,
                                    std::uint64_t start,
                                    FadingSamples& out)
{
  if (!fading.enabled) {
    out = {};
    return;
  }
  out.taps = n_taps;
  if (fading.f_d_max_hz == 0.0) {
    out.samples = 1;
    out.values = fading.stationary;
    return;
  }
  out.samples = count;
  out.values.resize(n_taps * count);
  const double dt = 1.0 / static_cast<double>(sample_rate_hz);
  const double t0 = static_cast<double>(start) * dt;
  const double norm = 1.0 / std::sqrt(static_cast<double>(kTdlFadingSinusoids));
  for (std::size_t k = 0; k < n_taps; ++k) {
    // Advance every sinusoid by exactly one IQ period. Double precision
    // keeps phase and amplitude stable across long, differently cut windows.
    std::array<std::complex<double>, kTdlFadingSinusoids> phase, step;
    for (int m = 0; m < kTdlFadingSinusoids; ++m) {
      const double omega = 2.0 * std::numbers::pi * fading.f_d_max_hz *
                           std::cos(static_cast<double>(fading.tap_alpha[k][m]));
      phase[m] = std::polar(1.0, omega * t0 + fading.tap_phi[k][m]);
      step[m] = std::polar(1.0, omega * dt);
    }
    auto* row = out.tap(k);
    for (std::size_t i = 0; i < count; ++i) {
      std::complex<double> sum{};
      for (int m = 0; m < kTdlFadingSinusoids; ++m) {
        sum += phase[m];
        phase[m] *= step[m];
      }
      row[i] = static_cast<std::complex<float>>(sum * norm);
    }
  }
}

inline void apply_tdl_step_fading(const IqSample* in,
                                  IqSample* out,
                                  std::size_t count,
                                  const std::vector<TapSpec>& taps,
                                  const std::vector<std::array<float, kTdlFracFilterTaps>>& polyphase,
                                  std::vector<IqSample>& delay_line,
                                  const TdlFadingState& fading,
                                  std::uint64_t sample_rate_hz,
                                  std::uint64_t slot_start_samples,
                                  const FadingSamples& samples,
                                  std::complex<float> los_coefficient = {1.0F, 0.0F},
                                  SampleExecutor* executor = nullptr)
{
  if (!fading.enabled) {
    apply_tdl_step(in, out, count, taps, polyphase, delay_line, executor);
    return;
  }
  using complex_f = std::complex<float>;
  const std::size_t n_taps = taps.size();
  const bool stationary = fading.f_d_max_hz == 0.0;
  if (samples.taps < n_taps || samples.samples != (stationary ? 1 : count)) {
    throw std::runtime_error("fading samples do not cover the active tap profile and window");
  }
  struct TapWeight {
    complex_f base;
    complex_f los;
    double los_step;
    float scattered;
  };
  std::vector<TapWeight> weights(n_taps);
  for (std::size_t k = 0; k != n_taps; ++k) {
    const auto& tap = taps[k];
    auto& w = weights[k];
    w.base = static_cast<complex_f>(std::polar(std::pow(10.0, tap.gain_db / 20.0), tap.phase_rad));
    w.scattered = 1.0F;
    if (tap.is_los) {
      const double K = std::pow(10.0, tap.los_k_db / 10.0);
      w.los = static_cast<float>(std::sqrt(K / (K + 1.0))) * los_coefficient;
      w.scattered = static_cast<float>(std::sqrt(1.0 / (K + 1.0)));
      w.los_step = 2.0 * std::numbers::pi * fading.f_d_max_hz *
                   std::cos(tap.los_angle_rad) / static_cast<double>(sample_rate_hz);
    }
    if (stationary) w.base *= w.los + w.scattered * samples.tap(k)[0];
  }

  const auto count_pd = static_cast<std::ptrdiff_t>(count);
  const auto ring_size = static_cast<std::ptrdiff_t>(delay_line.size());
  const auto read = [&](std::ptrdiff_t idx) -> IqSample {
    if (idx >= count_pd) {
      return IqSample{0.0F, 0.0F};
    }
    if (idx >= 0) {
      return in[static_cast<std::size_t>(idx)];
    }
    const std::ptrdiff_t ring_idx = ring_size + idx;
    if (ring_idx < 0) {
      return IqSample{0.0F, 0.0F};
    }
    return delay_line[static_cast<std::size_t>(ring_idx)];
  };

  const auto calculate = [&](std::size_t begin, std::size_t end) {
    for (std::size_t n = begin; n != end; ++n) {
      IqSample acc{};
      for (std::size_t k = 0; k != n_taps; ++k) {
        const auto& w = weights[k];
        complex_f weight = w.base;
        if (!stationary) {
          complex_f g = samples.tap(k)[n];
          if (taps[k].is_los) {
            const double angle = static_cast<double>(slot_start_samples + n) * w.los_step;
            g = w.scattered * g + w.los * static_cast<complex_f>(std::polar(1.0, angle));
          }
          weight *= g;
        }
        const TapSpec& tap = taps[k];
        const std::ptrdiff_t tau_int =
            static_cast<std::ptrdiff_t>(std::floor(tap.delay_samples));
        const auto& h = polyphase[k];
        IqSample x{0.0F, 0.0F};
        for (int i = 0; i < kTdlFracFilterTaps; ++i) {
          const std::ptrdiff_t read_idx =
              static_cast<std::ptrdiff_t>(n) - tau_int + 3 - i;
          const IqSample s = read(read_idx);
          x.i += h[static_cast<std::size_t>(i)] * s.i;
          x.q += h[static_cast<std::size_t>(i)] * s.q;
        }
        acc.i += x.i * weight.real() - x.q * weight.imag();
        acc.q += x.i * weight.imag() + x.q * weight.real();
      }
      out[n] = acc;
    }
  };
  if (executor) executor->for_each_range(count, calculate);
  else calculate(0, count);

  append_delay_samples(delay_line, {in, count});
}

} // namespace ocg
