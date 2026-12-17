# CUDA device pipeline

(section-11)=

(kernels)=

## The channel — applied per edge (device kernel by default, host fallback)

The wireless channel `h`<sub>`(src→dst)`</sub>`(t, τ)` is a **per-edge** object: each incoming edge of an RX node carries its own delay spread, Doppler shift, and LOS K-factor, parameterised by the YAML `tdl` step plus its optional `fading` sub-config. The broker applies that channel **per edge**, before the staged buffer reaches `superpose_kernel`. The kernel that follows never sees raw, un-channelised IQ from any source.

**Channel state and samples.** Each edge applies its own multipath delays, tap weights and fading before aggregation. Every edge from the same transmitting port reads the same ring of IQ samples.

The GPU reads the tap parameters from `DeviceLinkState`. For a given receiving node the original source index identifies the [TX ring](backends.md#gpu-ring) across changes in the active edge list. All receiving nodes that use a port share its ring.

(pipeline)=

### Pipeline op order — what each stream actually launches

Each receiving node has its own stream. The timing events separate transfers, kernel execution and output delivery.

**Device-channel path** — default when every incoming edge of the destination has a leading `tdl` step (gate `sp.use_device_channel == true`, see [Dispatch gate — when the device path engages](device-pipeline.md#dispatch-gate)):

1. At startup the broker binds the original source indices to the port rings. The GPU locates the window start modulo the ring capacity.
2.  **H2D of the tables** (no samples): `next_slot_start`, `host_steps → device_steps`, `host_step_meta → device_step_meta`, (optional) `rx_steps`.
3. Generate fading values and apply spatial correlation for configured groups.
4. Each thread of `apply_channel_kernel` computes a sample on one active edge. It reads the window and [earlier samples](#ring-continuity) directly from the port ring.
5.  **`superpose_kernel`** — sum every edge's per-sample chain output into `device_output`.

6.  **`apply_steps_kernel`** (only when `rx_model` is set) — in-place receiver chain, typically a single AWGN noise floor.
7.  **D2H**: `device_output → host_output`; broker copies into the caller's span.

**Host-fallback path** — for destinations with at least one non-tdl-leading incoming edge (gate `false`):

1.  **Host `stage_link`** writes already-shaped IQ into `host_staged` per edge.
2.  **H2D**: `host_staged → device_staged`.
3.  **`superpose_kernel`** + (optional) rx_model + D2H, identical to steps 5–7 above.

Both paths converge at `device_staged` and share `superpose_kernel` downstream — the dispatch difference is only *where* the per-edge channel ran, not the surrounding pipeline.

(ars)=
[Diagram S](../assets/diagrams/reference-08.svg) documents the previous kernel sequence. The current sequence reads the port ring directly and omits the delay update kernel.

Once the per-edge channel has been applied — by `apply_channel_kernel` on the GPU (default), or by host `stage_link()` on the mixed-node fallback — the staged buffer contains N slots in which the channel has been fully applied. From this point on, the kernel only needs to apply the memoryless RF impairments per sample ([RF impairments — the device-side per-sample chain](device-pipeline.md#rf-chain)) and sum across edges ([Superposition — N edges summed per GPU thread](device-pipeline.md#superposition)).

(dispatch-gate)=

### Dispatch gate — when the device path engages

(aa)=
 ![Diagram SG — the per-destination dispatch gate. All-or-nothing per node: any non-tdl-leading edge sends the whole destination to host fallback. Keeps the kernel's per-edge contract simple (one path: "read raw IQ, do the channel") rather than branching per edge. Observable via ProcessorTimings.used_device_channel ; guarded by tests/core/test_processing.cpp:911 (leading-tdl ⇒ true) and :935 (leading-non-tdl ⇒ false).](../assets/diagrams/reference-09.svg)

<a href="../assets/diagrams/reference-09.svg">Open this diagram at full size</a>

Diagram SG — the per-destination dispatch gate. All-or-nothing per node: any non-tdl-leading edge sends the whole destination to host fallback. Keeps the kernel's per-edge contract simple (one path: "read raw IQ, do the channel") rather than branching per edge. Observable via `ProcessorTimings.used_device_channel`; guarded by `tests/core/test_processing.cpp:911` (leading-tdl ⇒ true) and `:935` (leading-non-tdl ⇒ false).

(link-lifecycle)=

### Per-edge state lifecycle — prepare once, serve many

(arxn)=
The host prepares and uploads each edge's tap parameters. The GPU reads these parameters and the manager's current clock. A tap update requires only a new upload from the host. The earlier [Diagram X](../assets/diagrams/reference-10.svg) shows the superseded device state.

(polyphase)=

### Polyphase 8-tap fractional-delay filter

The `tdl` step's per-tap convolution is an 8-tap Hamming-windowed sinc filter centered around the fractional-delay phase. Both `apply_tdl_step{_fading}` in `delay.h` and the device kernel call the same `compute_windowed_sinc_taps(frac, h[])` helper at prepare time and use the cached coefficients per slot.

![Diagram Y — the 8-tap polyphase fractional-delay reads. τ = tap.delay_samples splits into τ_int = floor(τ) and frac = τ − τ_int ∈ \[0, 1) . The integer part chooses the window center ( i = 3 reads idx − τ_int ); the fractional part picks the polyphase coefficient set h\[0..7\] (precomputed via compute_windowed_sinc_taps(frac, h\[\]) at prepare). With read_idx = idx − τ_int + 3 − i , the window spans 4 past samples (i = 4..7) and 4 future / current samples (i = 0..3) around the center. Out-of-range reads zero-pad. CPU and CUDA both call the same coefficient helper, apply the same indexing, and zero-pad the same way — this is the surface the numerical comparison guards.](../assets/diagrams/reference-11.svg)

<a href="../assets/diagrams/reference-11.svg">Open this diagram at full size</a>

Diagram Y — the 8-tap polyphase fractional-delay reads. `τ = tap.delay_samples` splits into `τ_int = floor(τ)` and `frac = τ − τ_int ∈ [0, 1)`. The integer part chooses the window center (`i = 3` reads `idx − τ_int`); the fractional part picks the polyphase coefficient set `h[0..7]` (precomputed via `compute_windowed_sinc_taps(frac, h[])` at prepare). With `read_idx = idx − τ_int + 3 − i`, the window spans 4 past samples (i = 4..7) and 4 future / current samples (i = 0..3) around the center. Out-of-range reads zero-pad. CPU and CUDA both call the same coefficient helper, apply the same indexing, and zero-pad the same way — this is the surface the numerical comparison guards.

(ring-continuity)=

### Input history across windows

A delayed tap reads earlier samples from the same TX ring as its current window. The broker reserves the maximum supported delay plus the interpolation length before the slowest reader. The GPU wraps indices at the ring boundary and treats samples before the edge's first valid input as zero. A structural profile change moves that boundary for the affected edges. Reactivation uses the existing ring directly.

(arz)=
The [GPU window design](../development/designs/gpu-window.md) describes lifetime and explicit inputs. The earlier [Diagram Z](../assets/diagrams/reference-12.svg) shows the previous per-edge copies.

(section-12)=

(superposition)=

## Superposition — N edges summed per GPU thread

The kernel pulls together the per-edge channel work ([The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels)) and the per-sample RF impairments ([RF impairments — the device-side per-sample chain](device-pipeline.md#rf-chain)) along two parallel axes. **23 040 threads wide** — one per output sample — × **N edges deep** — each thread loops over the staged edges and accumulates their post-impairment IQ. The accumulation itself **is** the superposition: the linear sum of every TX signal arriving at the RX after each has been through its own channel.

### Axis 1 — one thread per output sample

A 1 ms slot at 23.04 MS/s is exactly 23 040 IQ samples; the kernel launches with that many threads (90 blocks × 256 threads) and each thread `idx` owns one output sample `out[idx]`. There is no cross-thread communication on this axis — every output sample is independent — so the SIMT mapping is direct. Diagram A shows the launch geometry.

(ar)=
 ![Diagram A — the launch \<\<\<90, 256\>\>\> : thread idx owns output sample idx .](../assets/diagrams/reference-13.svg)

<a href="../assets/diagrams/reference-13.svg">Open this diagram at full size</a>

Diagram A — the launch `<<<90, 256>>>`: thread `idx` owns output sample `idx`.

### Axis 2 — each thread sums the whole interference graph

For a node with `N` incoming edges, the broker stages the `N` source batches back to back into one pinned buffer and launches one `superpose_kernel`. A small `step_meta` array packs each edge's offset into the flattened step list (the first `N` entries) and step count (the next `N` entries), so thread `idx` can walk every edge for its sample, shape it through that edge's own chain ([RF impairments — the device-side per-sample chain](device-pipeline.md#rf-chain)), and accumulate — that accumulation **is** the interference.

(ar2)=
 ![Diagram B — superpose_kernel : 23 040 threads each evaluate the full N-edge superposition for their own sample, in parallel.](../assets/diagrams/reference-14.svg)

<a href="../assets/diagrams/reference-14.svg">Open this diagram at full size</a>

Diagram B — `superpose_kernel`: 23 040 threads each evaluate the full N-edge superposition for their own sample, in parallel.

**Two parallel axes multiply:** 23 040 samples wide (one thread each) × N edges deep (the per-thread loop). The 3-node graph's 2-edge nodes are ≈ 46 000 complex channel evaluations per launch. The static `superpose_kernel` in isolation measures at **5–9 µs** on the RTX 5090; the Phase 2 device channel kernel (multi-tap + Jakes + LOS) adds the per-edge channel work and runs **~97 µs at `tdl-a_E16`** — still well inside the slot deadline. See [Performance — measured boundaries](../reports/performance/measured-boundaries.md#perf) for the full perf record.

(section-13)=

(rf-chain)=

## RF impairments — the device-side per-sample chain

After the channel has been applied per edge ([The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels)), the kernel applies the remaining chain steps per sample. These steps are **memoryless** — every one either reads only the current (i, q) state or generates its noise from a counter-based RNG with no cross-thread dependency. That memorylessness is what makes them ideal for the SIMT model: every thread can run the chain independently.

Inside the per-thread loop of `superpose_kernel` (and in the body of `apply_steps_kernel` for an `rx_model`), each thread loads one (i, q) pair into registers and walks the link's chain via `apply_chain()`. The chain is a flat array of `GpuStep` structs built host-side from the YAML model; every iteration switches on `step.type` to apply one of three operations, each mutating the same (i, q) state in place. The same machinery serves every model in the topology — "desired" is tdl + phase + CFO (the leading tdl ran already in `apply_channel_kernel` on device — or `stage_link()` on host fallback — so on the device per-sample chain it is a no-op pass-through, leaving phase and CFO as the actual per-sample work); "crosstalk" is path-loss + phase; the receiver `noise_floor` is a single AWGN step.

**Runtime mutability.** The chain-step params read by this per-sample loop (and the tap layout that [The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels) feeds it) are live-mutable at slot boundaries via the ZMQ control plane described in [Runtime mutability — the control plane](control-api.md#runtime-mutability). The per-sample chain itself doesn't know — it always reads from `live`; the shadow → snap publish happens at the start of the window, in the channel state manager's `begin_window()`, once the window's samples have arrived and before the per-thread loop launches.

(are)=
 ![Diagram E — apply_chain() on one (i, q) sample. Each loop iteration picks ONE branch by step.type ; (i, q) live in registers throughout, no shared memory needed. The chain's order and length come from the YAML config. What's not shown here: the leading tdl step — multi-tap convolution, per-tap Jakes fading, and Rician LOS specular — was already applied before this kernel ran, by apply_channel_kernel on the device (default path) or by stage_link() on the host (fallback for mixed-edge nodes). Either way, the per-sample chain here reads already-shaped IQ out of device_staged and the tdl step is a no-op pass-through Scale(1.0). See §10 for the staging layout and §6 Diagrams P / Q / R for the channel-physics picture.](../assets/diagrams/reference-15.svg)

<a href="../assets/diagrams/reference-15.svg">Open this diagram at full size</a>

Diagram E — `apply_chain()` on one (i, q) sample. Each loop iteration picks ONE branch by `step.type`; (i, q) live in registers throughout, no shared memory needed. The chain's order and length come from the YAML config. **What's not shown here:** the leading `tdl` step — multi-tap convolution, per-tap Jakes fading, and Rician LOS specular — was already applied *before* this kernel ran, by `apply_channel_kernel` on the device (default path) or by `stage_link()` on the host (fallback for mixed-edge nodes). Either way, the per-sample chain here reads already-shaped IQ out of `device_staged` and the `tdl` step is a no-op pass-through Scale(1.0). See [The staged buffer — packing N edges for one H2D](backends.md#staged) for the staging layout and [Channel physics — Jakes, Rician, TDL profiles](../concepts/channel-models.md#physics) for the channel-physics picture.

That completes the per-slot data path: align ([Signal alignment and time discipline](../concepts/timing.md#alignment)) → pack ([The staged buffer — packing N edges for one H2D](backends.md#staged)) → per-edge channel ([The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels)) → superpose ([Superposition — N edges summed per GPU thread](device-pipeline.md#superposition)) → per-sample chain ([RF impairments — the device-side per-sample chain](device-pipeline.md#rf-chain)). Everything from here on is supporting infrastructure — the CPU / CUDA backend pair that runs the chain, the signal memory map both halves of the pipeline share, and the multi-stream concurrency that lets the GPU serve N destinations in parallel.
