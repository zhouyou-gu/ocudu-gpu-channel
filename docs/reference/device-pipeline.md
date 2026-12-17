# CUDA device pipeline

(section-11)=

(kernels)=

## The channel — applied per edge (device kernel by default, host fallback)

Each transmitting port supplies one IQ sample history to all its outgoing edges. The propagation delays, tap weights, gain and phase belong to each edge. The GPU computes each active edge's contribution before summing the contributions at each receiving port.

The GPU reads tap parameters from `DeviceLinkState`. The original source index identifies the [TX ring](backends.md#gpu-ring) even as the active edge set changes. The compact active-edge index selects the output row and the remaining channel steps for the current window.

(pipeline)=
(pipeline-op-order-what-each-stream-actually-launches)=

(cuda-launcher)=

### CPU and GPU launches per receiving node

The CUDA broker uses the GPU launcher by default with CUDA 12.8 or later. The CPU channel state manager selects a nonempty window for each receiver from its port clocks. The broker moves IQ samples, maintains the rings and publishes completed output. The GPU launcher repeats the processing kernels for that receiver.

To use CPU launches for comparison, set `runtime.cuda_launcher: cpu`. Both launchers execute the channel kernels on the GPU. Direct processor clients keep CPU launches unless they explicitly select the GPU launcher. The two graph options below select separate scheduling modes.

| Property | CPU launcher | GPU launcher |
|---|---|---|
| Launch loop | CPU worker | GPU kernel |
| Scheduling unit | One receiving node | One receiving node |
| Window selection | CPU manager | CPU manager |
| Concurrent receiving nodes | Yes | Yes |
| Overlap between windows of one node | No | No |
| Receiver noise | Separate kernel per configured port | Separate kernel per configured port |
| CPU completion wait | Once per node per window | Once per node per window |

**Initialization.** The backend sets the kernel sequence, arguments and grid dimensions for the configured batch and edge set. It allocates a fixed table for the TX rings. The broker supplies the ring addresses before the first input arrives. The CPU starts one launcher on the first nonempty window of each receiving node.

**Consecutive windows.** The manager supplies the current sample index with the edge timing data. The GPU reads that index to locate the samples in each TX ring. For direct output, it reads the current row addresses from a mapped table. Both tables keep stable addresses across ring wraparound. Changes to sample position, channel coefficients and noise power alone leave the graph unchanged.

**Changes to processing.** A new window length, edge count or buffer binding affects only the corresponding kernel arguments, grid dimensions or enabled kernels. The backend compares each affected launch with the previous one and transfers only the differences. A change in the identity of active edges with the same counts updates the edge indices in memory. The launcher applies any changes before the first affected window. A correlation update changes the weights in GPU memory and leaves the graph intact. A pruned edge receives its latest weights before processing resumes.

The manager signals readiness after the input and state transfers. The GPU launches the processing graph and schedules the launcher to resume after all ports finish through a [CUDA tail launch](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html). The manager waits once per receiver window and advances the clocks after completion. An idle launcher retains one GPU block until shutdown. No processing kernels execute for an empty window.

At shutdown, `event=cuda_launcher_summary` reports CPU starts, completed windows and samples per receiver. `updated_windows` counts windows that changed the graph and `kernel_edits` counts the individual changes. A receiver with a fixed launch configuration reports zero for both. The `cuda_device_launcher` test checks these counts and compares IQ samples with CPU launches across unequal arrivals, blocked output, gain changes, pruning, reactivation and ring wraparound.

(cuda-window-graph)=

### CUDA graphs with GPU window selection

With CUDA 12.4 or later, setting `runtime.cuda_graph_window_samples` enables one executable graph per receiving node. Setting `runtime.cuda_graph_global: true` shares a single executable graph across ready nodes. Both modes use the same two signal processing kernels.

Each receiver waits for output space on every receiving port and at least one sample from every required transmitting port, including ports whose edges are all pruned. A receiver waiting for IQ or output space occupies no GPU threads. The manager applies channel updates and pruning once at the start of a submission. Each receiver retains its own starting sample index and output reservation.

For indexed rings the GPU takes the smallest of the reservation and the available counts across the receiver's transmitting ports. Host staging, explicit input spans, port noise folding and CPU measurements of signal power use a length established on the host before launch. Configured fading and spatial correlation are prepared once per submission.

The GPU divides the common sample range into consecutive windows. The last window may be shorter than the configured limit.

1. **K1, edge channel processing.** Each thread computes one contribution for one active edge and sample. Fractional delays read across internal window boundaries up to the end of the common input range.
2. **K2, port signal aggregation.** Each thread sums the contributions for one receiving port and sample in edge order and applies the receiver model once. A port with no active edges still receives its configured noise.

The per-node graph repeats K1 followed by K2 sequentially. Different nodes have independent streams. The global graph also permits overlap between successive windows.

(global-cuda-graph)=

### Global CUDA graph

The following configuration sets a limit of 5,760 samples per window. A full batch of 23,040 samples then occupies four rounds.

```yaml
runtime:
  backend: cuda
  batch_samples: 23040
  cuda_graph_global: true
  cuda_graph_window_samples: 5760
```

Each producer enters the scheduler after its receiver has a nonempty range. The scheduler groups submissions whose preparations overlap or are queued together during the preceding launch. It waits for their metadata transfers using CUDA events. It never waits for a receiver that has no input or output space. A producer that arrives after dispatch enters the next submission. The processor interface also accepts an explicit set of ready nodes through `process_windows`.

In each round one K1 grid covers the receivers, edges and samples. One K2 grid covers the receivers, ports and samples. Blocks for a receiver that has exhausted its range return immediately. The receiver index occupies the grid's third dimension. Round numbers give the order of work within each receiver, so equal round numbers need not refer to equal signal times.

```text
K1(1) ──► K1(2) ──► K1(3) ──► K1(4)
  │         │         │         │
  ▼         ▼         ▼         ▼
K2(1) ──► K2(2) ──► K2(3) ──► K2(4)
```

K1 for the next window writes a separate interval in each edge row while K2 reads the preceding interval. The dependencies permit concurrent execution. Actual overlap depends on GPU resources. With `auto` or an omitted limit, each receiver uses its full batch size. This yields one round and no overlap between windows.

For up to 32 rounds per batch the executable encodes the dependencies directly. Larger round counts use a conditional loop to bound graph size. K1 computes the first window, each loop pass pairs the next K1 with the preceding K2, and a final K2 completes the last window. The loop joins the two kernels before advancing.

Each producer publishes the completed range once per submission, after the graph finishes. The node clock, frequency offset and noise sequence advance by the completed sample count. The graph uses a snapshot of available input. A new channel update or additional input enters a later submission.

At shutdown, `event=cuda_global_summary` reports total launches, launches shared by multiple receivers, receiver submissions and the largest group. `event=cuda_graph_summary` reports per-receiver counts, completed GPU windows, input selection mode (`gpu_selection=1` for GPU selection) and completed samples. The `cuda_global_graph` and `cuda_window_graph` tests compare individual output samples with stream execution under unequal arrivals, output limits, pruning, reactivation and ring wraparound.

### Processing one window with either launcher

Both per-node launchers use the sequence below. The [dispatch decision](#dispatch-gate) applies to all incoming edges of that node.

**GPU channel processing.** Every incoming edge starts with a tapped delay line (`tdl`).

1. At startup the broker binds each transmitting port to its ring of input samples.
2. For the current window, the backend supplies the timing and channel steps for the active edges. The step table omits the leading `tdl` operation.
3. The GPU computes a fading grid for each active edge. For spatial correlation, the same kernel applies the manager’s per-edge weights to the shared fading sources.
4. Each thread of `apply_channel_kernel` computes one sample of one active edge. It uses the receiving node's sample clock to read the [delayed samples](#ring-continuity) from the ring, accumulates the weighted taps and applies the remaining [channel steps](#rf-chain) in order. It writes the complete contribution to `device_staged` once.
5. Each thread of `superpose_kernel<false>` sums the contributions for one receiving port and sample.
6. If the port has a receiver model, `apply_steps_kernel` applies it once to the port sum. With noise folding, the receiver noise power includes the configured noise floor and the estimated power of the edges pruned at that port.
7. The backend returns the receiving ports' IQ samples to the broker.

**Host staging.** If any incoming edge lacks a leading `tdl`, the CPU prepares all active edges at that node. For each edge, `stage_link` applies the leading `tdl` if present or copies the source samples. The GPU reads these [staged samples](backends.md#staged). The host-staged specialization `superpose_kernel<true>` applies each edge's remaining steps before adding its contribution to the port sum. Receiver processing and output delivery follow the same sequence.

(ars)=
[Diagram S](../assets/diagrams/reference-08.svg) documents the previous kernel sequence. The current sequence reads the port ring directly and omits the delay update kernel.

The `device_edge_output` test checks the staged samples before aggregation. The `interference_pruning` test checks the received signal with both configured noise and folded power.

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

The launch grid spans samples and receiving ports. Each thread accumulates complex IQ values in the original edge order. A port with no active edges has a zero sum before receiver processing.

### Axis 1 — one thread per output sample

A 1 ms window at 23.04 MS/s contains 23 040 IQ samples per port. For each port, the GPU launches 90 blocks of 256 threads. Each thread produces one output sample independently. Diagram A shows the grid for one port.

(ar)=
 ![Diagram A — the launch \<\<\<90, 256\>\>\> : thread idx owns output sample idx .](../assets/diagrams/reference-13.svg)

<a href="../assets/diagrams/reference-13.svg">Open this diagram at full size</a>

Diagram A — the launch `<<<90, 256>>>`: thread `idx` owns output sample `idx`.

(axis-2-each-thread-sums-the-whole-interference-graph)=
### Axis 2 — one row per receiving port

For port `r`, the thread at sample `idx` visits the active edges from `row_begin[r]` up to, but excluding, `row_begin[r + 1]`. It reads `staged[k * count + idx]` for each edge `k`. GPU channel processing has already applied every edge operation, so this loop only adds the samples.

(ar2)=
![Diagram B — host staging for one receiving port, with channel steps inside the sum.](../assets/diagrams/reference-14.svg)

<a href="../assets/diagrams/reference-14.svg">Open this diagram at full size</a>

Diagram B shows the **host-staged path** for a single receiving port. The `apply_chain` operation inside the loop is specific to that path. The [performance report](../reports/performance/measured-boundaries.md#perf) records timings for earlier kernel implementations.

(section-13)=

(rf-chain)=

## RF impairments — the device-side per-sample chain

The backend translates gain, phase, carrier frequency offset and additive noise into a sequence of `GpuStep` entries. The first half of `step_meta` holds each active edge's starting offset and the second half holds the number of steps. The order matches the channel configuration.

The device function `apply_chain` updates one complex sample in registers. The GPU channel kernel passes the tap sum directly to this function. The host-staged path passes a sample from the staged buffer. The receiver model uses a separate step sequence after aggregation.

Each noise step uses a Philox generator indexed by its seed and sample counter. The edge and receiver counters advance independently. The [control plane](control-api.md#runtime-mutability) supplies channel updates at window boundaries.

(are)=
![Diagram E — scale, rotate and add noise to a complex sample in registers.](../assets/diagrams/reference-15.svg)

<a href="../assets/diagrams/reference-15.svg">Open this diagram at full size</a>

Diagram E shows the host-staged input to `apply_chain`. A leading `tdl` that the CPU already applied occupies an identity step in that path. The GPU channel kernel skips this entry when applying the remaining steps.
