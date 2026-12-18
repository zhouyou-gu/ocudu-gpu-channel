# Configuration

The schema is implemented by [config.h](../../include/ocudu_gpu_channel/config.h) and the block-style reader/validator in [config.cpp](../../src/config.cpp). The broker loads one file passed with `--config`; relative paths start at the launch working directory. It does not merge environment variables into YAML or reload the file while running. CLI flags control broker execution, endpoints and capture; live channel mutations use the [control API](control-api.md).

## File format and runtime fields

Use space-indented block-style YAML as in the runnable example below. Flow mappings/sequences (`{...}`, `[...]`) and tab indentation are rejected. The top-level sections are `runtime`, `devices`, optional `radio_nodes`, `links` and `models`. Unknown keys are rejected; the reader is not a general YAML implementation.

| `runtime` field | Default | Accepted value and meaning |
|---|---|---|
| `backend` | `cuda` | `cuda` or `cpu`; the selected backend must be built and available |
| `cpu_threads` | `1` | Positive CPU TDL sample-worker count; one preserves the serial reference. A pool is shared across receiving nodes; CUDA does not use it. Requires restart |
| `cuda_prep_threads` | `1` | Positive CUDA host-preparation worker count (caller plus `N - 1` background workers, shared across receiving nodes); parallelizes per-source `snr_db` AWGN power scans, host-fallback staging, large output copies, and with mapped host memory the input packing (`host_source_iq`). One preserves serial CUDA host preparation. Requires restart |
| `gpu_device` | `0` | Nonnegative CUDA device index |
| `batch_samples` | `auto` | Positive sample count; `auto` resolves one millisecond at each device's sample rate |
| `cuda_launcher` | Automatic | The CUDA broker defaults to the [GPU launcher](device-pipeline.md#cuda-launcher) with CUDA 12.8 or later and CPU launches on older builds. Use `cpu` for explicit CPU launches. Explicit `gpu` requires CUDA 12.8 or later and both graph options at their defaults. The GPU launcher selects the window from the TX arrival clocks and the manager’s limit. The CPU launcher retains CPU selection. Requires restart. |
| `cuda_graph_global` | `false` | Set to `true` to share [one CUDA graph across ready receiving nodes](device-pipeline.md#global-cuda-graph). With no explicit window limit each receiver processes up to its own batch size in one round. Requires CUDA 12.4 or later and restart. |
| `cuda_graph_window_samples` | omitted | A positive integer limits samples per [GPU window](device-pipeline.md#cuda-window-graph) to at most one batch. `auto` uses each node's batch size. With `cuda_graph_global: false`, specifying this field enables a per-node graph. Omit both graph fields to compare CPU and GPU launches. Requires CUDA 12.4 or later and restart. |
| `queue_samples` | `614400` | Positive per-TX-ring capacity; each device needs at least two batches |
| `rx_ring_batches` | `2` | Integer at least 2; RX output-ring capacity in batches |
| `cuda_host_memory` | `auto` | `auto`, `copy`, `zero_copy`; auto selects mapped memory on a suitable integrated GPU and copies on discrete GPUs. With `copy`, the nodes on the device kernel path read their input from [GPU rings](backends.md#gpu-ring), one per TX port, which the pullers fill |
| `cuda_stream_priority` | `default` | `default`, `high`, `low`; scheduling priority within the CUDA context |
| `pacing` | `true` | Boolean; throttle producers to sample rate. Hardware-clocked workflows explicitly choose their setting |
| `pacing_recovery_ppm` | `10000` | Integer 0–10000; maximum sustained recovery above nominal in parts per million (10000 = 1%). Zero prevents sustained acceleration; elapsed clock delay is retained. Immediate release credit remains one batch |
| `prune_threshold_db` | Unset (`off`) | Each TX/RX port pair has its own decision. An edge contributes to the port sum at or above this gain in dB. A lower gain prunes the edge. The receiver still waits for the source samples. Unset keeps all edges active. |
| `prune_fold_to_awgn` | `false` | Add estimated interference to receiver AWGN. Requires `prune_threshold_db`, `tx_mean_power` on each TX port and an explicit AWGN `noise_power` on each RX port. |

## Devices, radio nodes and edges

| `devices` field | Default | Contract |
|---|---|---|
| `id` | Required | Unique port identifier |
| `role` | `node` | Human-readable label; does not select a processing branch |
| `sample_rate_hz` | `23040000` | Positive integer Hz; connected endpoints must have equal rates because no resampler is implemented |
| `tx_endpoint`, `rx_endpoint` | Required | ZMQ source and destination endpoint strings, respectively |
| `rx_model` | Empty | Optional model applied once after summing all incoming edges; delay steps are rejected |
| `tx_carrier`, `rx_carrier` | Empty | Optional labels; a labeled source TX must match the destination RX |
| `carrier` | Unset | Sets both carrier labels at the point it is parsed; avoid mixing shorthand and directional fields |
| `tx_timing_offset_samples` | `0` | Nonnegative source timing offset, folded into outgoing edge delays |
| `tx_mean_power` | unset | Mean I² + Q² in linear units at this TX port before scaling. Finite and nonnegative. Required for noise folding. |
| `tx_scale_db` | `0` | Finite amplitude scaling within ±200 dB; folded into a fixed `gain` step and retained across profile swaps |
| `tx_queue_samples` | `0` | Zero inherits `runtime.queue_samples`; otherwise overrides this port's TX ring and maximum payload |

A `radio_nodes` entry has `id`, ordered `tx_ports` and ordered `rx_ports`. List order defines matrix indices; IDs do not. Declared nodes must claim every device exactly once, use valid ports, and have mutually consistent rate, timing, TX scale and receiver model. Node IDs cannot collide with device IDs. Without nodes, each device is an implicit one-port radio.

An edge in `links` requires `from`, `to` and `model`; `propagation_delay_samples` defaults to zero and must be nonnegative. Endpoints name radio nodes when those are declared, otherwise devices. Each device needs incoming and outgoing connectivity. Missing endpoints/models, incompatible rates and labeled carrier mismatches reject the topology. The control identity retains the declared model name even when load-time folds create internal model clones.

## Model-level matrix fields

Models are keyed by ID and contain an ordered `chain`. Optional `fixed_mimo.coefficients` entries use `tap`, `rx`, `tx`, `real`, `imag`; unspecified coefficients are zero, and no implicit transmit normalization is applied. The integer `tap`, `rx`, `tx` fields default to zero; real-valued `real` and `imag` default to zero. Indices must address prepared lanes and taps.

`spatial_correlation.kind` defaults to `iid` and accepts `iid` or `kronecker`; `full` is explicitly unimplemented. `rx` and `tx` entries use integer indices `i`, `j` and real-valued `re`, `im` to define Hermitian positive-semidefinite unit-diagonal matrices. Entry fields `i`, `j`, `re` and `im` default to zero, so specify valid indices explicitly. Only upper-triangle entries (`i < j`) are accepted; the lower triangle is mirrored, the diagonal is one and omitted off-diagonal entries are zero. Duplicate/out-of-range entries and magnitudes above one are rejected. `iid` rejects explicit correlation entries; `kronecker` requires at least one RX or TX entry, a leading fading TDL step and at most 16 lanes. Fixed matrices cannot be combined with non-IID correlation.

`los_matrix.coefficients` uses integer `rx`, `tx` (default zero) and real-valued `re`, `im` (defaults one and zero). Omitting the entire matrix gives `1+0j` on every lane. Once declared, it must name every lane exactly once and requires a fading TDL tap with `is_los`; a partial matrix is rejected. See [matrix-channel explanations](../concepts/channel-models.md#mimo-matrix) for interpretation.

## Tap and fading fields

A `tdl` tap has `delay_samples`, `gain_db`, `phase_rad`, `is_los`, `los_k_db` and `los_angle_rad`, defaulting respectively to `0`, `0`, `0`, `false`, `0` and `0`. Samples may be fractional; phases/angles are radians, gains and K-factor are dB. Duplicate delays are rejected; combine their complex weights explicitly. If a CUDA chain contains TDL, that step must be first. Chains without TDL and static host-staging paths remain supported; dynamic matrices separately require the leading-TDL device route and its tap/capacity bounds.

Omitting `fading` uses the configured tap weights. A `fading` block selects the Jakes model by default. With `f_d_max_hz: 0` (the default), the seeded fading realization remains constant. Nonzero Doppler gives a new evaluation at each IQ sample. Remove `grid_us` from YAML and profile updates. The parser rejects that retired field. The `gaussian` and `flat` spectrum names parse but have no implementation. `gain` steps use `gain_db` and remain fixed across live profile updates. Step-specific scalar defaults and execution are defined in [processing.cpp](../../src/processing.cpp) and [backend source](../../src/cuda_backend.cu).

All topology, model-chain, port, allocation and pacing changes require restarting the broker. Only the prepared channel fields in the control reference are mutable at runtime.

(scenario-paths)=
## Scenario and scene paths

The Sionna scenario JSON defines nodes, directed links, arrays and optional scene/motion settings; see the [scenario inputs](../../use_cases/configs/sionna/scenarios/) and [loader](../../apps/sionna_bridge/run_bridge.py). `--scenario-config` overrides layout motion and arrays; a scenario's scene overrides `--scene` when present.

An XML scene path resolves from the process working directory, **not from the scenario file's directory**. Scene lookup tries an explicit XML path, then `use_cases/configs/sionna/scenes/<name>/scene.xml`, then a built-in alias/name. Source entrypoints use the checkout's scene directory; installed packages use the launch directory's corresponding hierarchy. Use absolute XML and scenario paths outside the checkout. Status/output paths likewise start at the working directory.

(section-4)=

(topology)=

## Topology graph and YAML model

**This section describes single-antenna radios.** A radio with several antenna ports groups its ports under `radio_nodes:` and its links then connect radios rather than sockets; the schema, the matrix-index rule and the load-time rejections are in [Radio nodes — a radio is not its socket](../concepts/radio-topology.md#mimo-nodes). Everything below still holds — a single-port radio is the `Nt = Nr = 1` case, and a topology that declares no `radio_nodes:` keeps exactly the behaviour and the link keys described here.

The topology is a directed graph: nodes are devices (gNBs and UEs); edges are channel edges between them, each with a named `model`. The broker reads `use_cases/configs/topologies/*/topology.*.yaml` and builds one `CudaLinkSlot` per edge. The 3-node example below (`use_cases/configs/topologies/basic/topology.graph.cuda.yaml`) carries both **desired** edges (downlink + uplink) and **crosstalk** edges (UE↔UE leakage).

(arg)=

(argx)=
 ![Diagram G — directed-graph topology. Nodes are EXTERNAL SDR endpoints (grey per §2.1). Solid green = desired edges (primary signal flow); dashed amber = crosstalk (secondary path, FALLBACK modifier visual). Every node has its own rx_model noise floor, applied once to the summed RX. The broker sums all edges arriving at each node.](../assets/diagrams/reference-02.svg)

<a href="../assets/diagrams/reference-02.svg">Open this diagram at full size</a>

Diagram G — directed-graph topology. Nodes are EXTERNAL SDR endpoints (grey per [Diagram conventions](../concepts/glossary.md#diagram-rules)). Solid green = desired edges (primary signal flow); dashed amber = crosstalk (secondary path, FALLBACK modifier visual). Every node has its own `rx_model` noise floor, applied once to the summed RX. The broker sums all edges arriving at each node.

A complete runnable configuration is maintained with the use cases:

```{literalinclude} ../../use_cases/configs/topologies/basic/topology.mvp.cuda.yaml
:language: yaml
```

(section-5)=

(channels)=

## Channel models in YAML

Every model is a chain of named steps. The CPU and CUDA backends accept the same step set and are compared numerically at the declared test tolerances (validated by `tests/core/test_processing.cpp`). Scalar defaults are zero for path loss, gain, phase and CFO. AWGN parameters must be finite. An explicit `noise_power` must be nonnegative and takes precedence over `snr_db`. Where SNR mode is supported, omitting both parameters selects 60 dB SNR.

| Step type | YAML keys | Effect |
|----|----|----|
| `tdl` | `taps:` block of `{delay_samples, gain_db, phase_rad}` (+ optional `fading:` sub-config and per-tap `is_los` / `los_k_db` / `los_angle_rad`) | Tapped delay line — the chain-leading propagation step. Each tap shifts the signal by `delay_samples` (integer or fractional, resolved by the shared 8-tap Hamming-windowed sinc in `delay.h`) and applies its complex tap weight `10`<sup>`gain_db/20`</sup>`·exp(j·phase_rad)`; with a `fading` sub-config each tap's weight becomes time-varying with a Jakes-shaped Doppler spectrum (plus optional Rician line-of-sight (LOS) specular). Applied **device-side by default** in `apply_channel_kernel` ([The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels)) for any topology where every incoming edge has a leading `tdl`; falls back to host-side `stage_link()` calling `apply_tdl_step{_fading}` in `delay.h` for mixed-edge or non-tdl-leading nodes. Cross-slot history lives in a per-edge `delay_line` ring (in `DeviceLinkState` global memory on the device path, in the host `LinkModelState` on the fallback). A single tap with `delay_samples = 0` is the static-gain case (subsumes the old `gain` step); a single tap with non-zero delay subsumes the old `integer_delay` / `fractional_delay` steps. The chain-leading constraint is enforced by `validate_cuda_support`; a non-leading `tdl` is rejected on the CUDA path (CPU accepts it anywhere). |
| `path_loss` | `path_loss_db` | Scale branch, sign-flipped vs. gain — attenuation. `step.a` = `10`<sup>`−path_loss_db/20`</sup>. |
| `phase` | `phase_rad` | static phase rotation — `step.a` = phase, `step.b` = 0 |
| `gain` | `gain_db` (default 0 dB) | Fixed amplitude factor `10^(gain_db/20)`; retained across live profile changes. |
| `cfo` | `cfo_hz` (default 0 Hz), `phase_rad` (default 0 radians) | linear phase drift = carrier frequency offset — `step.b` = `2π·f`<sub>`cfo`</sub>`/f`<sub>`s`</sub> |
| `awgn` | `noise_power` (unset), `snr_db` (default 60 dB) | additive white Gaussian noise (AWGN): complex Gaussian noise via counter-based Philox. A nonnegative `noise_power` takes precedence over SNR and bypasses live SNR changes. Absolute mode: per-component σ = √(noise_power/2); SNR mode: noise scaled to `running_power / 10^(SNR/10)` |

**Three named knobs for the chain-leading delay.** Two physically distinct effects compose into the same chain-leading delay step ([Signal alignment and time discipline](../concepts/timing.md#alignment), Layer 2). The YAML exposes a named knob for each so a topology can express each one cleanly; at config-load time `fold_link_leading_delays()` sums them and merges the total into the edge's effective chain.

| Knob | Scope | YAML key | Physical meaning |
|----|----|----|----|
| **Propagation delay** | per-edge | `propagation_delay_samples` on a `LinkConfig` | Geometry-driven physical propagation along this specific edge. One sample at 23.04 MS/s is ~13 m free-space. Different outbound edges of the same source can carry different values. |
| **TX timing offset** | per-device | `tx_timing_offset_samples` on a `DeviceConfig` | Constant TX-start-time lag of this endpoint — applies uniformly to every outgoing edge of the device. Models a radio that brought its ZMQ TX socket up later than the others. |
| **Explicit chain step** | per-edge (via model) | A leading `tdl` step in the model's chain | The raw mechanism. Use directly when neither of the above scopes fits — e.g., a model that explicitly needs a multi-tap delay profile beyond a single propagation offset. |

**Composition rules.** All three are summed per edge. If the model's chain already leads with a `tdl` step, `fold_link_leading_delays()` shifts every tap's `delay_samples` by the composed offset (preserving multi-tap multipath structure); otherwise a single-tap `tdl` with the composed offset is prepended. Fractional totals are carried through directly by the polyphase-sinc resolution in `apply_tdl_step`. Negative values for either named knob are rejected at load time. The GPU reads earlier samples from the TX port ring. Before stream start these samples contribute zero.

**Worked example.** A device with `tx_timing_offset_samples: 2` and a link from it carrying `propagation_delay_samples: 4` on top of a base model whose chain starts with `tdl{(1.0, 0 dB, 0)}` ends up with a synthesised leading `tdl{(7.0, 0 dB, 0)}` — the tap delay shifts from 1 to 1 + (2 + 4) = 7. At idx = 7 the receiver sees the source's sample 0. For a runnable variant of this composition see `use_cases/configs/topologies/ocudu_docker/topology.ocudu-docker.tx-offset.cuda.yaml` — the same single-cell OCUDU topology with a 4-sample `tx_timing_offset_samples` on gNB plus a 3-sample `propagation_delay_samples` on the uplink edge.

In SNR mode, `running_power` represents signal power at the AWGN step. A gain before that step changes the absolute noise level for the same `snr_db`. A node's `rx_model` operates on the sum of its incoming edges. The validator rejects delay steps in this model. CUDA prepares the receiver parameters before that sum is available, so each receiver AWGN step requires an explicit `noise_power`. The CPU reference also supports receiver SNR mode.

To enable folding on a preexisting topology, set each transmitting device's `tx_mean_power` to its expected mean squared IQ magnitude. A unit value assumes normalized IQ. A zero value contributes zero interference. The edge gain already includes `tx_scale_db`. At each boundary the manager multiplies the configured mean by the current gain of each pruned edge and adds the products at each port. A silent window still contributes the configured mean. Neither current nor previous IQ samples enter this calculation.

With folding enabled, direct processor calls must supply a receiver model with an explicit AWGN `noise_power`. The first such step receives the folded power. A floor of zero is valid.

(part-ii)=
