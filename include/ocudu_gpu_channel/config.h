#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ocg {

enum class Backend {
  Cpu,
  Cuda
};

// A CUDA broker resolves Auto at startup. Direct processor comparisons
// retain ordinary CPU launches unless the caller selects Gpu.
enum class CudaLauncher { Auto, Cpu, Gpu };

// How the CUDA backend moves per-slot IQ between host and GPU.
//   Copy:     pinned host buffers + explicit H2D/D2H cudaMemcpyAsync. Right for
//             a discrete GPU, where device memory sits across PCIe.
//   ZeroCopy: mapped pinned host buffers (cudaHostAllocMapped) that the
//             kernels read and write directly, so the per-slot IQ copies
//             disappear. Where the device can access pageable memory, the
//             kernels also read the caller's input spans and write its output
//             row in place, which removes the host packing and output copies.
//             Meant for integrated GPUs (GB10, Orin) whose GPU and CPU share
//             one DRAM; on a discrete GPU every access crosses PCIe.
//   Auto:     ZeroCopy when the device reports cudaDevAttrIntegrated, else Copy.
enum class CudaHostMemory {
  Copy,
  ZeroCopy,
  Auto
};

// Priority of the CUDA stream every per-node kernel and copy is issued on.
// Default keeps the stream the backend always created (no priority
// attribute); High/Low map onto the device's priority range. Priority only
// changes when the GPU starts this broker's work relative to other streams in
// the SAME context (an MPS server's clients share one), never what the
// kernels compute.
enum class CudaStreamPriority {
  Default,
  High,
  Low
};

enum class ModelStepType {
  PathLoss,
  Awgn,
  Phase,
  Cfo,
  Tdl,
  // Constant complex-free amplitude scale, `gain_db` (positive = gain,
  // negative = attenuation). Unlike `path_loss`, whose path_loss_db is a
  // runtime-mutable parameter sourced from the link's live MutableParams, a
  // `gain` step is a fixed YAML constant: it is never touched by the control
  // plane, a profile swap, or a matrix_profile_swap. That is what makes it the
  // carrier for DeviceConfig::tx_scale_db (see fold_device_tx_scales).
  Gain
};

// Doppler power spectrum shape applied to faded taps. Phase 1.4 implements the
// Jakes (cosine-symmetric, classical) generator -- the canonical choice for
// 3GPP TR 38.901 TDL profiles. Gaussian and Flat are reserved in the enum so
// the YAML schema accepts them and a later phase can drop in their generator
// math; today they throw "not yet implemented" at processor build time.
enum class FadingSpectrum {
  Jakes,
  Gaussian,
  Flat
};

// One tap of a `tdl` (tapped delay line) chain step. When the parent step has
// no `fading:` sub-config, the tap's complex weight is the time-invariant
//   a_k = 10^(gain_db/20) · exp(j·phase_rad).
// When fading is enabled on the parent step, `gain_db` is reinterpreted as the
// tap's mean power in dB (E[|a_k(t)|^2] = 10^(gain_db/10)) and the
// instantaneous value evolves as a stationary stochastic process with a
// Doppler-shaped autocorrelation. `is_los = true` adds a Rician specular path
// to that tap: the deterministic component has Doppler shift
// `f_d_max · cos(los_angle_rad)` and Rician K-factor `los_k_db` (linear
// K = 10^(los_k_db/10)). LOS fields are ignored when the parent step has no
// fading sub-config.
//
// Two taps with the same `delay_samples` are rejected by the validator --
// collapse them into one with the summed complex gain instead.
struct TapSpec {
  double delay_samples = 0.0;
  double gain_db = 0.0;
  double phase_rad = 0.0;
  bool is_los = false;
  double los_k_db = 0.0;
  double los_angle_rad = 0.0;
};

struct RuntimeConfig {
  Backend backend = Backend::Cuda;
  // CPU TDL sample workers, shared across receiving nodes. One keeps the
  // serial reference; CUDA processing does not use this pool.
  std::size_t cpu_threads = 1;
  // CUDA host-preparation workers, shared across receiving nodes for parallel
  // input packing (`host_source_iq`), per-source power scans, host-fallback
  // staging, and large output copies. One preserves the serial CUDA path.
  std::size_t cuda_prep_threads = 1;
  // Absent selects ordinary stream launches. In a CUDA graph, zero (auto)
  // uses the node's batch capacity. A positive limit bounds one iteration.
  std::optional<std::size_t> cuda_graph_window_samples;
  // Share K1 and K2 across ready receiving nodes. With no explicit limit,
  // each node uses its own batch size.
  bool cuda_graph_global = false;
  // Keep CPU window selection and the stream kernel sequence per receiver.
  // The GPU launcher repeats that sequence on the device.
  CudaLauncher cuda_launcher = CudaLauncher::Auto;
  bool gpu_launcher() const { return cuda_launcher == CudaLauncher::Gpu; }
  int gpu_device = 0;
  bool batch_samples_auto = true;
  std::size_t batch_samples = 0;
  std::size_t queue_samples = 614400;
  // Capacity of each RX port's output ring, in batches. The broker's producer
  // may run ahead by one batch; the remaining capacity is slack so a full batch
  // can be pushed while the REP worker is still draining the previous one.
  //
  // This ring is the one buffer the pre-MIMO design did not have -- it computed
  // each reply on demand -- so it adds directly to one-way latency. At the
  // reference 23.04 MS/s with a 23040-sample batch, the one-batch run-ahead
  // bound is 1 ms. Lower it if a live attach shows the added delay eating the
  // slot budget; Msg3 PUSCH is the thinnest margin in this system on record.
  std::size_t rx_ring_batches = 2;
  // Default Auto: zero-copy on integrated GPUs, where it is bit-identical and
  // measured faster on both GB10 and Orin; copy on a discrete GPU, where every
  // mapped access crosses PCIe (ZERO_COPY_MILESTONES.md Z3-Z6).
  CudaHostMemory cuda_host_memory = CudaHostMemory::Auto;
  CudaStreamPriority cuda_stream_priority = CudaStreamPriority::Default;
  // Throttle every producer to the sample rate. Set false when a live radio
  // (e.g. a USRP bridge) is the clock: that source is already real time, and
  // pacing the UE->radio direction would hold back the UE's zero-padded TX
  // prefix at real time, so its uplink would never catch up with air time.
  bool pacing = true;
  // Sustained recovery above nominal, in parts per million (10000 = 1%).
  // The independently bounded one-batch release credit is unchanged.
  std::size_t pacing_recovery_ppm = 10000;
  // Interference pruning: omit each incoming edge whose effective
  // power gain falls below `prune_threshold_db`. Unset
  // (std::nullopt) keeps the default full-superposition path bit-identical.
  std::optional<double> prune_threshold_db;
  // When true, fold the estimated received power of pruned lanes into each
  // RX row's explicit-noise_power receiver model AWGN variance.
  bool prune_fold_to_awgn = false;
};

// A node in the channel-emulation graph. gNBs and UEs are the SAME class -- a
// node is just a ZMQ endpoint pair and a sample rate. `role` is an optional
// free-form label for humans/logs ("gnb", "ue", "interferer", ...); the
// emulator never branches on it.
//
// `rx_model` is an optional receiver-side model id, applied once to the node's
// summed received signal -- the place for a thermal-noise floor, so N incoming
// edges share one noise floor instead of N. Empty = no receiver model.
struct DeviceConfig {
  std::string id;
  std::string role = "node";
  std::uint64_t sample_rate_hz = 23040000;
  std::string tx_endpoint;
  std::string rx_endpoint;
  std::string rx_model;
  // Opt-in carrier labels (empty = unlabelled, never checked). A port only
  // hears its own carrier, so a link is physical only when
  // from.tx_carrier == to.rx_carrier: an FDD UE (tx "n3-ul", rx "n3-dl") can
  // never be heard by another FDD UE's RX port, while an FDD gNB (tx "n3-dl",
  // rx "n3-ul") can. YAML: `tx_carrier:` / `rx_carrier:`, or `carrier:` to set
  // both at once (a TDD port). Free-form strings compared for equality.
  std::string tx_carrier;
  std::string rx_carrier;
  // Constant TX-start-time offset for THIS endpoint, in samples. Models the
  // case where one radio brought its ZMQ socket up later than others — the lag
  // is a property of the device, not of any particular link. Applies uniformly
  // to every outgoing link. Folded into the chain-leading delay step at load
  // time; fractional values promote the leading step to FractionalDelay.
  //
  // Distinct from LinkConfig::propagation_delay_samples below — that one is a
  // per-link (geometry-driven) physical propagation delay.
  double tx_timing_offset_samples = 0.0;
  // Constant amplitude scale, in dB, applied to every sample THIS device puts
  // on the wire, before any outgoing link's channel model. Every radio on a
  // ZMQ emulator transmits at an arbitrary software scale (one radio's
  // numeric tx_gain is another's unity), and the receiver sums lanes from
  // different transmitters, so the correction is a property of the device.
  // Linear factor 10^(tx_scale_db/20); 0 (default) is bit-identical to no
  // scaling. Must be finite and |tx_scale_db| <= 200.
  //
  // Folded at load time into a per-link model clone as a `gain` step placed
  // right after the chain-leading tdl (fold_device_tx_scales). It is NOT
  // folded into the tdl's tap gains, because a profile_swap /
  // matrix_profile_swap replaces that leading tdl wholesale and the scale
  // must survive the swap.
  double tx_scale_db = 0.0;
  // Capacity of this device's broker TX ring (and the largest single ZMQ
  // payload it accepts). 0 = runtime.queue_samples. srsRAN's ZMQ TX pads
  // transmit gaps with one large zero payload, so a UE needs a deep ring
  // while a live-radio source should keep a shallow one (ring = latency).
  std::size_t tx_queue_samples = 0;
};

// A RadioNode: the owner of a common sample epoch and, from M1 onward, of the
// canonical matrix index of its transport ports.
//
// `tx_ports` and `rx_ports` name Devices. **Writing order IS the matrix index**:
// tx_ports[0] is t = 0, rx_ports[1] is r = 1. Nothing parses a numeric suffix
// off a Device id to infer order -- names like `p0`/`p1` are for humans, the
// emulator only reads position. The two lists are independent, so a node may be
// asymmetric (Nt != Nr), and the same Device normally appears in both.
//
// Declaring `radio_nodes` is all-or-nothing: if the block is present, every
// Device must be claimed by exactly one node. Partial declaration is rejected
// because a half-declared topology silently leaves the remaining Devices as
// implicit singletons, and which matrix index they end up with would depend on
// parse order rather than on anything the author wrote.
//
// Omitting the block entirely keeps the pre-M1 behaviour: every Device lowers
// to its own implicit singleton node with Nt = Nr = 1.
struct RadioNodeConfig {
  std::string id;
  std::vector<std::string> tx_ports;
  std::vector<std::string> rx_ports;
};

// A directed edge in the graph: the channel `model` shapes IQ travelling from
// node `from` to node `to`. Multiple edges may target the same node.
struct LinkConfig {
  std::string from;
  std::string to;
  std::string model;
  // The model id as written in the YAML. Load-time folds (leading delay,
  // device tx_scale_db) may point `model` at a synthesized clone, but the
  // link's identity -- `link_key()`, the control-plane link_id a Sionna bridge
  // addresses, lane/physical keys -- stays "from>to:<declared model>". Empty
  // for links built in code; then `model` is the identity.
  std::string declared_model;
  // Physical propagation delay along THIS edge, in samples. Models the time it
  // takes for the source's signal to reach the receiver — a per-link, geometry-
  // driven effect (one sample at 23.04 MS/s is ~13 m of free-space propagation).
  // Folded into the chain-leading delay step at load time, summed with the
  // source device's tx_timing_offset_samples.
  //
  // Distinct from DeviceConfig::tx_timing_offset_samples above — that one is a
  // per-source constant TX-start-time offset, not tied to link geometry. From
  // the receiver's perspective the two effects are indistinguishable, but
  // exposing them separately lets a topology express each cleanly.
  double propagation_delay_samples = 0.0;
};

struct ModelStep {
  ModelStepType type = ModelStepType::Tdl;
  std::map<std::string, double> params;
  // Used only by `tdl` steps; empty for every other step type. Populated by the
  // YAML parser when a `taps:` block list is present under the step.
  std::vector<TapSpec> taps;
  // Set by the YAML parser when it sees a `taps:` key under this step, even if
  // the block is empty. Distinguishes "user wrote no taps:" (false) from "user
  // wrote taps: but added no items" (true) so the validator can reject the
  // latter on non-tdl steps -- otherwise an empty `taps:` block on `gain` would
  // be silently swallowed.
  bool taps_declared = false;
  // Fading sub-config (Phase 1.4). When `fading_enabled` is true on a `tdl`
  // step, every tap's gain becomes a time-varying stochastic process with the
  // chosen Doppler power spectrum. `fading_f_d_max_hz` is the per-LINK maximum
  // Doppler frequency (v · f_c / c) -- all taps share it; per-tap variation
  // comes from random sub-ray angle draws keyed by Philox at prepare time.
  // `fading_grid_us` is the coarse-grid stride at which g_k(t) is sampled
  // before linear interpolation up to per-sample resolution; default 1.0 us
  // (~kHz) keeps interpolation error well below the AWGN floor for any
  // practical f_d_max while bounding the kernel's sinusoid count.
  bool fading_enabled = false;
  double fading_f_d_max_hz = 0.0;
  FadingSpectrum fading_spectrum = FadingSpectrum::Jakes;
  double fading_grid_us = 100.0;  // 100 us == 10 kHz; ~28x oversampling vs 350 Hz Jakes
};

// One entry of a `fixed_mimo` coefficient list: the complex weight applied to
// tap `tap` on the lane (rx, tx).
struct MimoCoefficient {
  int tap = 0;
  int rx = 0;
  int tx = 0;
  double real = 0.0;
  double imag = 0.0;
};

// ---------------------------------------------------------------------------
// Spatial correlation (M3)
//
// The lanes of one physical link are realisations of one channel, and in a real
// radio they are not independent: antennas sit centimetres apart, so the paths
// they see resemble each other. `spatial_correlation` declares that resemblance
// as the covariance R of the lane vector, and the emulator draws lanes with it.
enum class SpatialCorrelationKind {
  Iid,       // R = I. The M2 behaviour, and the default.
  Kronecker, // R = R_rx (x) R_tx in lane order l = r*Nt + t (see docs/plans/m3-*).
};

// One OFF-DIAGONAL entry of a Hermitian correlation matrix, upper triangle only
// (i < j). The diagonal is 1 by definition and the lower triangle is the
// conjugate mirror, so neither can be written down: a matrix that is not
// Hermitian, or whose diagonal is not unit, is unrepresentable here rather than
// rejected after the fact. What still has to be checked is positive
// semidefiniteness, which no syntax can enforce.
struct CorrelationEntry {
  int i = 0;
  int j = 0;
  double re = 0.0;
  double im = 0.0;
};

struct SpatialCorrelationConfig {
  // Distinguishes "no block" from "a block that declared nothing".
  bool declared = false;
  SpatialCorrelationKind kind = SpatialCorrelationKind::Iid;
  std::vector<CorrelationEntry> rx; // Nr x Nr, receiver-side correlation
  std::vector<CorrelationEntry> tx; // Nt x Nt, transmitter-side correlation
};

// One lane's complex LOS coefficient. The specular (line-of-sight) part of a
// Rician tap has a DETERMINISTIC phase relationship across lanes -- it is a
// rank-1 component of H, not an independent draw per lane. This declares that
// relationship. A lane with no entry carries the default 1 + 0j.
//
// Coefficients are declared explicitly; this model does not derive them from
// antenna geometry, beamforming weights or a CDL model.
struct LosCoefficient {
  int rx = 0;
  int tx = 0;
  double re = 1.0;
  double im = 0.0;
};

struct LosMatrixConfig {
  bool declared = false;
  std::vector<LosCoefficient> coefficients;
};

struct ModelConfig {
  std::string id;
  std::vector<ModelStep> chain;
  // Model-scope fixed channel matrix, M1. Sparse: a lane/tap with no entry has
  // coefficient ZERO, not one -- a path nobody wrote down does not exist. There
  // is no implicit 1/sqrt(Nt) normalisation either; write the scaling into the
  // coefficients. Hidden scaling would make the analytic expectations that
  // justify a *fixed* matrix impossible to check.
  //
  // The coefficients apply to the chain's first `tdl` step, whose taps carry
  // the complex weight a_k. They need no new runtime field: a coefficient is
  // folded into that tap's gain and phase at load time, since a tap already
  // expresses a·e^(j phi).
  std::vector<MimoCoefficient> fixed_mimo;
  // Distinguishes "no fixed_mimo block" from "a block that declared nothing".
  bool fixed_mimo_declared = false;

  // M3. `fixed_mimo` states what H IS; `spatial_correlation` states the
  // covariance of a random H. Declaring both says H twice, so the validator
  // rejects the combination (docs/history/designs/m3-spatial-correlation-and-los.md
  // section 2.6).
  SpatialCorrelationConfig spatial_correlation;
  LosMatrixConfig los_matrix;
};

// The emulated network as a directed graph: `devices` are the nodes, `links`
// are the directed edges, and each edge carries a channel `model`. A node's
// received signal is the superposition of every edge arriving at it, so the
// desired signal, interference (several edges into one node), and crosstalk
// (any leakage edge) are all expressed uniformly as graph fan-in.
struct TopologyConfig {
  RuntimeConfig runtime;
  std::vector<DeviceConfig> devices;
  // Optional. Empty means every Device lowers to an implicit singleton node.
  std::vector<RadioNodeConfig> radio_nodes;
  std::vector<LinkConfig> links;
  std::map<std::string, ModelConfig> models;
};

// ---------------------------------------------------------------------------
// Resolved view (M1)
//
// `TopologyConfig` is what the author wrote. `ResolvedTopology` is what the
// emulator runs: radio nodes with their ports in canonical matrix order, and
// links expanded into lanes.
//
// It exists because three consumers -- the broker, the CPU backend and the CUDA
// backend -- must agree exactly on the lane set, the lane ordering and the
// per-lane state keys. Deriving that separately in each place is how those
// three drift apart, and a drift here is silent: the run still produces IQ, it
// is just no longer the y = Hx the topology described.
struct ResolvedNode {
  std::string id;
  // Device ids, in canonical matrix order. tx_ports[t] is t, rx_ports[r] is r.
  std::vector<std::string> tx_ports;
  std::vector<std::string> rx_ports;
  std::uint64_t sample_rate_hz = 0;
  std::string rx_model;
  // True when the node was lowered from a bare Device rather than declared.
  bool implicit = true;
};

// One lane: the (rx_port, tx_port) pair of one physical link. A scalar 1x1 link
// is the single-lane case with both indices 0.
struct LaneConfig {
  // Per-lane channel-state key, shared verbatim by the broker and both
  // backends. Built by `lane_key()`.
  std::string key;
  std::string src_node;
  std::string dst_node;
  // The transport ports this lane reads from and accumulates into.
  std::string src_device;
  std::string dst_device;
  int tx_port = 0;
  int rx_port = 0;
  // The matrix this lane is a component of. Carried per lane so a consumer can
  // derive the lane's seed, its index l = r*Nt + t, and its link's lane count
  // without a second lookup.
  int nt = 1;
  int nr = 1;
  std::string model_id;
  // Index of the originating entry in TopologyConfig::links.
  std::size_t link_index = 0;
  // Identity of the PHYSICAL link this lane belongs to: `link_key()` of the
  // originating entry, with no lane suffix. Every lane of one link carries the
  // same value, and it does not change when the radios' port counts change.
  //
  // It is what the stochastic channel is owned by (M2): the fading seed is
  // derived from this identity rather than from the lane key, and the absolute
  // sample time is held once per physical link rather than once per lane.
  std::string physical_link_key;
};

// The lanes of one physical link, in canonical matrix order l = r*Nt + t.
//
// It is a second view of the same lane set, and it is built HERE rather than in
// each backend for the reason ResolvedTopology exists at all: consumers that
// derive a lane view separately drift apart, and the drift is silent. M3's
// cross-lane mixing needs a link's lanes together, so this is where that
// grouping comes from.
struct LinkLaneGroup {
  std::string physical_link_key;
  int nt = 1;
  int nr = 1;
  // Position in ResolvedTopology::lanes, or -1 when the lane is absent -- a
  // zero coefficient of a fixed_mimo matrix produces no lane at all.
  std::vector<int> lane_index;
};

struct ResolvedTopology {
  std::vector<ResolvedNode> nodes;
  // Stable-sorted by (destination node, rx_port). Lanes of one row are
  // therefore contiguous, which is what lets the CUDA superposition kernel take
  // a row as a [row_begin[r], row_begin[r+1]) range. Stability keeps the
  // float summation order fixed, which CPU/CUDA parity rests on.
  std::vector<LaneConfig> lanes;
  // One entry per physical link that produced at least one lane, in link order.
  std::vector<LinkLaneGroup> link_groups;
};

// The canonical per-lane state key.
//
// At Nt = Nr = 1 it is exactly `link_key(link)` -- no suffix. That exception is
// deliberate and load-bearing: it is what makes a 1x1 topology produce output
// bit-identical to the pre-M1 broker, which is M1's safety net. The condition
// lives here and nowhere else.
std::string lane_key(const std::string& base_link_key, int rx_port, int tx_port, int nt, int nr);

// The receiver-model state key for one output row of a node.
//
// Carries the same Nr = 1 exception as `lane_key` and for the same reason: at
// Nr = 1 it is exactly the pre-M1 `"<node>>rx"`. Sibling rows must not share
// the receiver chain's CFO phase and delay line, so from Nr = 2 each row gets
// its own key.
std::string rx_state_key(const std::string& node_id, int rx_port, int nr);

// Where a lane sits in its physical link. Everything a backend needs to derive
// the lane's stochastic state: which link owns it, and its position in that
// link's matrix.
struct LaneIdentity {
  std::string physical_link_key;
  int rx_port = 0;
  int tx_port = 0;
  int nt = 1;
  int nr = 1;
  // The link's model declares a fixed matrix: the lane runs its own clone of
  // the model, whose taps carry the lane's matrix coefficient.
  bool fixed_matrix = false;

  int lane_index() const { return rx_port * nt + tx_port; }
  int lane_count() const { return nt * nr; }
};

// Expands `config` into its resolved view. Assumes `validate_config` passed;
// throws on a reference it still cannot resolve.
ResolvedTopology resolve_topology(const TopologyConfig& config);

// ---------------------------------------------------------------------------
// Stochastic-channel seeds (M2)
//
// The random channel of a physical link is owned by that link, and each of its
// lanes takes an independent realisation derived from the one link seed. The
// two steps are separate functions so M3 can replace the "independent" part
// with a correlated draw without touching how a link is identified.
//
// Two properties this derivation is here to guarantee:
//   - a lane realisation depends on the link's identity and the lane's matrix
//     position as NUMBERS, never on how a lane key happens to be spelled, so
//     changing the key format cannot change any realisation;
//   - the mixing is written here rather than taken from std::hash, whose value
//     is not specified across standard-library implementations -- a run is
//     reproducible across toolchains, not merely across runs of one binary.
//
// Seed identity of a physical link. `base_link_key` is `link_key(link)` (i.e.
// LaneConfig::physical_link_key), so the link keeps its identity when the
// radios grow ports.
std::uint64_t physical_link_seed(const std::string& base_link_key);

// Per-lane, per-chain-step seed derived from the link seed and the lane's
// position in the matrix. Both backends call this, so a lane's realisation is
// the same on CPU and on GPU.
std::uint64_t lane_fading_seed(std::uint64_t link_seed, int rx_port, int tx_port,
                               int step_index);

// Name of the per-lane model clone synthesized for a `fixed_mimo` base model.
// Deterministic and independent of whether the clone exists yet, so
// resolve_topology can name it before expand_fixed_mimo_models creates it.
std::string fixed_mimo_model_id(const std::string& base_model_id, int rx_port, int tx_port);

// Materializes one model clone per surviving (fixed_mimo model, rx, tx) lane,
// with the lane's coefficient folded into the taps. Called by
// load_config_file after fold_link_leading_delays; programmatic builders of
// TopologyConfig must call it themselves before handing the config to a
// processor.
void expand_fixed_mimo_models(TopologyConfig& config);

TopologyConfig load_config_file(const std::string& path);
std::vector<std::string> validate_config(const TopologyConfig& config);

// Composes the two delay knobs — the source device's tx_timing_offset_samples
// (per-endpoint constant TX-start-time offset) and the link's
// propagation_delay_samples (per-edge geometry-driven propagation delay) —
// into the chain-leading delay step of a per-link synthesized model clone.
// The two offsets are physically distinct but indistinguishable at the
// receiver, so they are summed before being merged with (or prepended to) the
// model chain's leading sample-delay step. Called automatically by
// load_config_file; programmatic builders of TopologyConfig must call this
// themselves before handing the config to a channel processor.
void fold_link_leading_delays(TopologyConfig& config);

// Folds each source device's tx_scale_db into every outgoing link as a
// constant `gain` step inserted right after the chain-leading tdl (or at the
// chain head when there is none) of a per-link synthesized model clone. A
// device with tx_scale_db == 0 leaves its links untouched, so the default is
// bit-identical to a topology without the key. Called automatically by
// load_config_file (after fold_link_leading_delays); programmatic builders of
// TopologyConfig must call it themselves before handing the config to a
// channel processor.
void fold_device_tx_scales(TopologyConfig& config);

std::string to_string(Backend backend);
std::string to_string(ModelStepType type);

Backend parse_backend(const std::string& value);
CudaHostMemory parse_cuda_host_memory(const std::string& value);
CudaStreamPriority parse_cuda_stream_priority(const std::string& value);
std::string to_string(CudaStreamPriority priority);
ModelStepType parse_model_step_type(const std::string& value);

std::size_t resolve_batch_samples(const RuntimeConfig& runtime, std::uint64_t sample_rate_hz);
const DeviceConfig* find_device(const TopologyConfig& config, const std::string& id);
const RadioNodeConfig* find_radio_node(const TopologyConfig& config, const std::string& id);
const ModelConfig* find_model(const TopologyConfig& config, const std::string& id);

// Canonical per-link identity ("from>to:model"), shared by the broker and the
// channel processors so they key per-link state the same way.
std::string link_key(const LinkConfig& link);

} // namespace ocg
