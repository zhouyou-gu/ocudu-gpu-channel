#pragma once
// GPU channel processing for nodes with a leading TDL on every edge.
// IQ history belongs to the transmitting port. The manager supplies window
// clocks and the host updates edge parameters at window boundaries.

#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/correlation.h"
#include "ocudu_gpu_channel/delay.h"
#include "ocudu_gpu_channel/iq.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include <cstddef>
#include <cstdint>

namespace ocg {

// Maximum taps per link the device-side state can hold. TR 38.901 TDL
// profiles max at 24 taps; 32 leaves headroom for LOS-split / custom
// configurations. Sized as a compile-time constant so DeviceLinkState fits
// in a flat array (no device-side allocation).
constexpr int kDeviceMaxTaps = 32;

// Preallocated storage covers every accepted runtime delay plus the filter.
constexpr int kTxHistorySamples = kMaxProfileDelaySamples + kTdlFracFilterTaps;

// Reuse the host-side sub-ray count so device and host agree on the Jakes
// generator. The device kernel loops `m < kDeviceMaxFadingSubrays` and uses
// it as the M divisor for inv_sqrt_M -- if these ever drift apart, the
// kernel would read uninitialised tail rays AND the normalisation would be
// wrong. static_assert here so the build breaks rather than producing
// silently miscalibrated fading at runtime.
constexpr int kDeviceMaxFadingSubrays = kTdlFadingSinusoids;
static_assert(kDeviceMaxFadingSubrays == kTdlFadingSinusoids,
              "kDeviceMaxFadingSubrays must equal kTdlFadingSinusoids: the "
              "device kernel reads M from the device constant but normalises "
              "the host-drawn sub-ray array sized by kTdlFadingSinusoids");

// Maximum coarse-grid points per tap for the device-side Jakes generator.
// For the project's reference rate (23.04 MS/s, grid_us = 100, count = 23040)
// the required grid_count is 11; 32 leaves headroom for higher sample rates
// or shorter grid_us values. If runtime grid_count exceeds this, the kernel
// clamps (slight interpolation accuracy loss; the host path is unaffected).
constexpr int kDeviceMaxGridPoints = 32;

// One correlated physical link, as the device sees it (M3.4): which edges of
// this node are its lanes, in lane order l = r*Nt + t, and the mixing matrix L
// with L L^H = R. Split into real and imaginary planes so the struct stays POD
// and cudaMemcpy-able without a complex type on the device.
//
// Only correlated links get one. An iid link is absent from the table, and the
// mixing kernel then never touches its grids -- which is what keeps an
// uncorrelated topology bit-identical to its pre-M3 self.
struct DeviceCorrelationGroup {
  int n_lanes;
  int edge_index[kMaxCorrelatedLanes];
  float mixing_re[kMaxCorrelatedLanes][kMaxCorrelatedLanes];
  float mixing_im[kMaxCorrelatedLanes][kMaxCorrelatedLanes];
};

// One per incoming edge. The GPU only reads this state.
struct DeviceLinkState {
  // ---- Tap parameters and source port ----------------------------------
  int n_taps;                                                      // 1..kDeviceMaxTaps
  int has_tdl;                                                     // 0 if the link has no leading tdl
  int src_index;                                                   // D4: index into device_source_iq[] for this edge's source

  int   tap_delay_int[kDeviceMaxTaps];                             // floor(delay_samples)
  float tap_frac[kDeviceMaxTaps];                                  // delay_samples - floor
  float tap_gain_amp[kDeviceMaxTaps];                              // 10^(gain_db/20)
  float tap_cos_phi[kDeviceMaxTaps];                               // cos(phase_rad)
  float tap_sin_phi[kDeviceMaxTaps];                               // sin(phase_rad)
  float tap_polyphase[kDeviceMaxTaps][kTdlFracFilterTaps];         // 8-tap windowed-sinc

  // ---- Fading config (read-only after prepare) --------------------------
  int   fading_enabled;                                            // 0/1
  int   fading_spectrum;                                           // 0=Jakes (only Jakes implemented)
  float f_d_max_hz;
  float grid_us;

  int   tap_is_los[kDeviceMaxTaps];                                // 0/1 per tap
  float tap_los_factor[kDeviceMaxTaps];                            // sqrt(K/(K+1))
  float tap_rayleigh_factor[kDeviceMaxTaps];                       // sqrt(1/(K+1))
  // Kernel recomputes omega_los_d = 2*pi*f_d_max*cos(angle) in DOUBLE so the
  // long-run drift from float-precision omega matches the host path exactly.
  // Storing the angle (small magnitude) instead of a precomputed omega keeps
  // bit-equivalent precision on both backends.
  float tap_los_angle_rad[kDeviceMaxTaps];                         // LOS arrival angle
  float tap_phi_los[kDeviceMaxTaps];                               // LOS initial phase (M3.5: unused; see delay.h)
  // M3.5: this edge's entry in its link's LOS matrix. The specular's phase
  // relationship across lanes is declared, not drawn per lane.
  float los_coeff_re;
  float los_coeff_im;

  float tap_alpha[kDeviceMaxTaps][kDeviceMaxFadingSubrays];        // sub-ray angles (uniform [0, 2pi))
  float tap_phi[kDeviceMaxTaps][kDeviceMaxFadingSubrays];          // sub-ray initial phases

  // First valid sample on the channel clock after the last structural
  // update. Other edges sharing this TX port can have different boundaries.
  unsigned long long history_start;

  MutableParams live;
};

// Populate a DeviceLinkState from the matching host-side ModelStep + the
// per-link fading state (alpha/phi/phi_los) that was already drawn host-side
// in prepare_tdl_fading_state(). Polyphase coefficients are taken from the
// host-side cache rather than recomputed. This runs at prepare() time only,
// once per link.
//
// `host_polyphase` and the alpha/phi arrays must already be sized for the
// step's tap count (the caller's responsibility — typically taken straight
// from LinkModelState::tdl_polyphase and TdlFadingState::tap_alpha/phi).
//
// Reject profiles outside the supported tap count or TX history capacity.
bool build_device_link_state(
    const ModelStep& step,
    const std::vector<std::array<float, kTdlFracFilterTaps>>& host_polyphase,
    const TdlFadingState& host_fading,
    int src_index,
    DeviceLinkState& out);

// Refresh the first tap in the host copy before uploading changes.
void refresh_tap0_from_live(DeviceLinkState& s);

// Phase 3 v2.0-F3b: recompute ALL per-tap derived fields in `s` from a
// caller-supplied tap layout (`n_taps` × `taps[]` — the layout the ZMQ
// control plane's profile_swap REQ delivered, stored as
// LinkModelState::live_profile on the host side). Mirrors the per-tap
// derivation in build_device_link_state, but uses the live tap layout
// instead of the YAML chain step. Fading sub-config (alpha/phi
// sub-rays, f_d_max_hz, grid_us) is NOT updated here — runtime
// fading-swap is deferred to a follow-on (would need fresh sub-ray
// draws + a regenerated coarse grid). The kernel-side fading params on
// `s` keep whatever they were at prepare time.
void refresh_all_taps_from_live(DeviceLinkState& s,
                                int n_taps,
                                const TapSpec* taps);

// Per-edge channel kernel.
//
// For each (edge k, output sample idx), computes the multi-tap polyphase
// convolution
//     y[k][idx] = sum_{kt=0..n_taps-1} gain_kt · e^{j·phi_kt}
//                     · sum_{i=0..7} h_kt[i] · x[idx − tau_int_kt + 3 − i]
// where `h_kt` is the 8-tap windowed-sinc polyphase coefficient set
// precomputed host-side. Reads before the window use the same source
// port as current samples. Invalid history and future samples are zero.

// Non-tdl links (`states[k].has_tdl == 0`) pass-through unchanged
// (copies source_iq[src_index] → out_buffer[k]).
//
// Launch: dim3(ceil(count / 256), n_links), dim3(256, 1, 1).
//
// Dispatched from process_superposition() whenever every incoming edge of
// a destination node has a leading tdl step (D3+ default path). Mixed
// nodes fall back to host-side stage_link.
// `stream` is a `cudaStream_t` passed as `void*` so this header stays
// includable without a CUDA toolchain. The implementation casts back.
//
// `sample_rate_hz` is required for the fading time math (slot_start_t,
// grid_dt, LOS step_angle). The static path ignores it but the parameter
// stays in the unified signature so the caller doesn't need to branch.
// M3.3: builds every edge's Jakes coarse grid into `grid`, a device buffer of
// `n_links * kDeviceMaxTaps * kDeviceMaxGridPoints` float2 (passed as float* so
// this header stays includable without the CUDA toolchain). Edge k, tap kt,
// point gp lives at (k * kDeviceMaxTaps + kt) * kDeviceMaxGridPoints + gp.
//
// It runs before apply_channel_kernel on the same stream. The grid used to be
// built inside that kernel, once per sample block, and with only one lane in
// view -- correlation (M3.4) is a map ACROSS the lanes of a link, so the grid
// has to exist as data between the two steps.
//
// next_slot_start holds the end of the window for each grid in launch
// order, including pruned edges needed only for spatial correlation.
// Launch: dim3(n_links), dim3(kDeviceMaxTaps) -- one thread per tap.
void launch_generate_fading_grid_kernel(
    const DeviceLinkState* states,
    float* grid,
    const unsigned long long* next_slot_start,
    int n_links,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_edges = nullptr);

// Replaces each correlated link's independent grids w with g = L w, in place,
// at every tap and grid point. Runs between the generator and the convolution
// on the same stream -- the gap M3.3 opened.
//
// Launch: dim3(n_groups), dim3(256).
void launch_mix_fading_grid_kernel(
    float* grid,
    const DeviceCorrelationGroup* groups,
    const DeviceLinkState* states,
    int n_groups,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_groups = nullptr);

// One fixed entry per original TX port. The repeated prefix after capacity
// makes [start, start + count) contiguous even when it wraps.
struct DeviceTxRing {
  const IqSample* data;
  std::size_t capacity;
};

// The edge kernel receives this table by value. Bound inputs use rings and
// start. For explicit windows, ptr[s] gives a direct address or the packed
// buffer holds source s at base + s * count.
constexpr int kDeviceMaxDirectSources = 128;
struct DeviceSourceTable {
  // Broker: use the original source index even when pruning compacts edges.
  const DeviceTxRing* rings = nullptr;
  std::uint64_t start = 0;
  // Per-edge end of the current window in the same order as the fading grid.
  const unsigned long long* next_slot_start = nullptr;
  // Only explicit windows lack a bound ring. One suffix per original TX port.
  const IqSample* explicit_history = nullptr;
  // Clients supplying a window directly, or explicitly packed inputs.
  const IqSample* base = nullptr;
  int direct = 0;
  const IqSample* ptr[kDeviceMaxDirectSources] = {};
};

void launch_apply_channel_kernel_static(
    const DeviceLinkState* states,
    const DeviceSourceTable& sources,
    const float* fading_grid,
    IqSample* out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_edges = nullptr,
    const int* active_src_index = nullptr);

} // namespace ocg
