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

// One independent unit-power Jakes diffuse source stream (all taps, all
// sub-rays). Stored once per source stream in a flat per-node device array so
// all lanes of a MIMO link share that link's L contiguous entries by
// `source_base` (O(L*M) parameter memory rather than O(L^2*M)).
//
// Frequency in Hz and phase in turns. Reduce in double before evaluating
// sin/cos so the absolute IQ index remains usable in long sessions.
struct DeviceFadingSource {
  double frequency[kDeviceMaxTaps][kDeviceMaxFadingSubrays];
  double phase[kDeviceMaxTaps][kDeviceMaxFadingSubrays];
};

// Per-edge handle into the link's shared source Jakes tables and its
// manager-derived lower-triangular spatial correlation weight row
// {L_{l,0}, ..., L_{l,weight_count-1}}.
//
// Kept separate from DeviceLinkState so runtime correlation_swap updates only
// this compact struct and never rebuilds or re-uploads tap state.
//   weight_count == 0 => iid fast path: uses fading_sources[source_base + lane_index]
//                        with unit weight (1 + 0j).
//   weight_count >  0 => combines source streams c in [0, weight_count) using
//                        weight_re/im[c], skipping zero entries.
struct DeviceEdgeCorrelation {
  int   source_base;
  int   lane_index;
  int   weight_count;
  float weight_re[kMaxCorrelatedLanes];
  float weight_im[kMaxCorrelatedLanes];
  IqSample stationary[kDeviceMaxTaps]; // Zero-Doppler weights including LOS, gain and phase.
};

struct DeviceFading {
  const DeviceFadingSource* sources;
  const DeviceEdgeCorrelation* edges;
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
  double f_d_max_hz;

  int   tap_is_los[kDeviceMaxTaps];                                // 0/1 per tap
  float tap_los_factor[kDeviceMaxTaps];                            // sqrt(K/(K+1))
  float tap_rayleigh_factor[kDeviceMaxTaps];                       // sqrt(1/(K+1))
  // LOS frequency from the tap angle and maximum Doppler.
  double tap_los_hz[kDeviceMaxTaps];
  // M3.5: this edge's entry in its link's LOS matrix. The specular's phase
  // relationship across lanes is declared, not drawn per lane.
  float los_coeff_re;
  float los_coeff_im;

  // First valid sample on the channel clock after the last structural
  // update. Other edges sharing this TX port can have different boundaries.
  unsigned long long history_start;

  MutableParams live;
};

// Populate a DeviceFadingSource from the leading TDL step and host-drawn
// Jakes sub-rays (run once at prepare() time).
void build_device_fading_source(
    const ModelStep& step,
    const TdlFadingState& host_fading,
    DeviceFadingSource& out);

// Copy static tap parameters and the prepared fractional-delay coefficients.
bool build_device_link_state(
    const ModelStep& step,
    const std::vector<std::array<float, kTdlFracFilterTaps>>& host_polyphase,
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
// sub-rays and maximum Doppler) remain fixed across tap profile changes.
void refresh_all_taps_from_live(DeviceLinkState& s,
                                int n_taps,
                                const TapSpec* taps);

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
  // Indexed inputs retain the original source even when pruning compacts edges.
  const DeviceTxRing* rings = nullptr;
  // The GPU launcher reads the manager's start through a stable pointer.
  // Direct launches and independent kernel callers pass it by value.
  const unsigned long long* window_start = nullptr;
  // Device-selected extent. The kernel count remains the reserved row stride.
  const std::uint64_t* selected_count = nullptr;
  std::uint64_t start = 0;
  // Per-edge end of the current window in active-edge order.
  const unsigned long long* next_slot_start = nullptr;
  // Only explicit windows lack a bound ring. One suffix per original TX port.
  const IqSample* explicit_history = nullptr;
  // Clients supplying a window directly, or explicitly packed inputs.
  const IqSample* base = nullptr;
  int direct = 0;
  const IqSample* ptr[kDeviceMaxDirectSources] = {};
  bool operator==(const DeviceSourceTable&) const = default;
};

struct GpuStep;

// One entry per active edge. The two views of the packed metadata
// address the offset and length of each edge's steps after its TDL.
struct DeviceEdgeSteps {
  const GpuStep* steps;
  const int* offsets;
  const int* counts;
};

void launch_apply_channel_kernel(
    const DeviceLinkState* states,
    const DeviceSourceTable& sources,
    DeviceFading fading,
    DeviceEdgeSteps edge_steps,
    IqSample* out_buffer,
    int n_links,
    int count,
    float sample_rate_hz,
    void* stream,
    const int* active_edges = nullptr,
    const int* active_src_index = nullptr);

} // namespace ocg
