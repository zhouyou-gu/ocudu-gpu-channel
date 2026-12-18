# CUDA device pipeline

(section-11)=

(kernels)=

## The channel — applied per edge (device kernel by default, host fallback)

Each transmitting port supplies one IQ sample history to all its outgoing edges. The propagation delays, tap weights, gain and phase belong to each edge. The GPU computes each active edge's contribution before summing the contributions at each receiving port.

The GPU reads tap parameters from `DeviceLinkState`. The original source index identifies the [TX ring](backends.md#gpu-ring) even as the active edge set changes. The index in the active edge list selects the output location and the remaining channel steps for the current window.

(pipeline)=
(pipeline-op-order-what-each-stream-actually-launches)=

(cuda-launcher)=

### CPU and GPU launches per receiving node

The CUDA broker uses the GPU launcher by default with CUDA 12.8 or later. The channel state manager sets a window limit for each receiving node. The GPU launcher determines the actual window length from all TX ports feeding that node and launches the channel kernels. The broker maintains the rings and publishes the completed output.

To use CPU launches for comparison, set `runtime.cuda_launcher: cpu`. Both launchers execute the channel kernels on the GPU. Direct processor clients keep CPU launches unless they explicitly select the GPU launcher. The two graph options below select separate scheduling modes.

| Property | CPU launcher | GPU launcher |
|---|---|---|
| Launch loop | CPU worker | GPU kernel |
| Scheduling unit | One receiving node | One receiving node |
| Window selection | CPU manager | GPU launcher |
| Window limit | One batch by default | One batch by default |
| RX space | Bounds the selected length | Broker reserves the limit for indexed inputs |
| CPU wait for the selected length | None | None for indexed inputs. Host staging requires the length before copying IQ. |
| Concurrent receiving nodes | Yes | Yes |
| Overlap between windows of one node | No | No |
| Receiver noise | Separate kernel per configured port | Separate kernel per configured port |
| CPU completion wait | Once per node per window | Once per node per window |

**Channel graph and CUDA graph.** Each active edge in the channel graph identifies a transmitting port and a receiving port. The backend uses the first to read the input ring and the second to determine the port sum. Removing an edge changes those assignments for the window. Port summation still depends on the completion of edge channel processing. The [CUDA graph](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html) records that dependency once for each receiving node.

**Initialization.** With GPU launches, the backend prepares two CUDA graphs per receiving node. One contains the launcher kernel. The other contains the processing operations from `receiver_kernels`. The broker binds each TX ring before samples arrive. The CPU starts the launcher graph once on its own CUDA stream at the first selection request.

**Work assignment.** A kernel launch distributes work over a [grid of thread blocks](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html). Grid dimensions count blocks. For the device channel, the two launches below use the same sample range. The block index along the first dimension and the thread index locate a sample within that range.

| Operation | First grid dimension | Second grid dimension | Result per valid sample |
| --- | --- | --- | --- |
| Edge channel processing | Blocks covering the window | One position per active edge | Contribution of that edge |
| Port summation | Sample blocks | One position per receiving port | Sum of contributions entering that port |

The GPU skips the edge channel launch if all edges are pruned. The sum at a port with no active edges is zero. Each receiver model then executes in a separate launch for its port. It uses the noise power supplied by the manager, including any folded power.

**Window selection.** The manager sets the limit to the configured batch size. `ChannelStateManager::set_window_limit` changes it for subsequent windows. For indexed rings the broker waits until each configured TX port has samples, including ports with only pruned edges. The broker reserves output space up to the limit and supplies the counts available from the common start. A missing input leaves sample clocks and pending updates unchanged.

The manager applies due changes together and publishes the affected channel parameters, active edges and port noise powers. The receiver stream orders those transfers before publication of the input counts. The launcher selects the minimum of the counts and the limit. A configured receiver noise floor requires no IQ measurement. Only SNR-based noise on active edges requires the launcher to measure TX power before dispatching the graph. All kernels use the same selected count. Their row stride remains the reservation. Only the completed prefix reaches the broker.

**Consecutive windows.** The manager supplies the current sample index with the edge timing data. The GPU reads that index to locate the samples in each TX ring. For direct output, it reads the current row addresses from a mapped table. Both tables keep stable addresses across ring wraparound. Changes to sample position, channel coefficients and noise power alone leave the graph unchanged.

**Changes to the graph mapping.** The manager reports changes in edge activity. The backend rebuilds the active edge list in receiving port order and records the start and end of each port’s range in that list. The edge channel kernel looks up the transmitting port using the original edge index. The summation kernel reads contributions using the active list positions. Both lookups reflect the new assignments even if the active count stays fixed.

**Changes to kernel launches.** `ReceiverPlan` records the sample and edge counts, receiver steps, sample rate, pruning state and buffer bindings. The backend compares these values across windows. The launcher applies changes to kernel arguments, grid dimensions or enabled operations before the next graph launch. With fixed ring bindings, changing active edge identities alone updates the data in memory and leaves launch parameters unchanged. Direct clients passing explicit input buffers also update arguments if the active source addresses change. A correlation update changes the weights in GPU memory. A pruned edge receives its latest weights on reactivation.

The GPU schedules the launcher to resume after all ports finish through a [CUDA tail launch](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/cuda-graphs.html). For indexed inputs the CPU learns the length at completion and advances the clocks by that count. An idle launcher retains one GPU block until shutdown. Host-staged inputs still need a separate length request to prepare CPU spans before launch.

At shutdown, `gpu_windows` counts nonempty selections. Indexed input waits generate no empty selection requests. `updated_windows` and `kernel_edits` count changes to launches. A change in available samples alone leaves the arguments unchanged. The `cuda_device_launcher` test compares IQ with CPU launches across unequal arrivals, short windows, limit changes, delayed updates, SNR, pruning, noise folding, reactivation and ring wraparound.

(cuda-window-graph)=

### CUDA graphs with GPU window selection

With CUDA 12.4 or later, setting `runtime.cuda_graph_window_samples` enables one executable graph per receiving node. Setting `runtime.cuda_graph_global: true` shares a single executable graph across ready nodes. Both modes use the same two signal processing kernels.

Each receiver waits for output space on every receiving port and at least one sample from every required transmitting port, including ports whose edges are all pruned. A receiver waiting for IQ or output space occupies no GPU threads. The manager applies channel updates and pruning once at the start of a submission. Each receiver retains its own starting sample index and output reservation.

For indexed rings the GPU takes the smallest of the reservation and the available counts across the receiver's transmitting ports. Host staging, explicit input spans and CPU measurements of signal power use a length established on the host before launch. The manager supplies the correlation weights at initialization and after correlation updates. K1 evaluates time-varying fading at each sample.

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
3. Each thread of `apply_channel_kernel` computes one active edge contribution at a sample index. The kernel reads the [delayed samples](#ring-continuity) from the transmitting port, applies the tap weights and executes the remaining [channel steps](#rf-chain) in order. It writes the result to `device_staged` once.
4. Each sample thread of `superpose_kernel` sums the contributions for one receiving port and sample.
5. If the port has a receiver model, `apply_steps_kernel` applies it once to the port sum. With noise folding, the receiver noise power includes the configured noise floor and the estimated power of the edges pruned at that port.
6. The backend returns the receiving ports' IQ samples to the broker.

**Tap weights.** With fading disabled, the edge channel kernel reuses the configured tap gains and phase rotations. At zero Doppler the host combines the seeded fading values, correlation weights, line-of-sight component, gain and phase into one constant per tap. Affected weights refresh after changes and on reactivation.

For nonzero Doppler, each warp shares the starting phase and phase increment of each sinusoid. Each thread evaluates the sinusoids at its own sample index. The warp starts at an absolute multiple of 32 samples so that subdividing the window preserves the phase calculation. Partial warps participate in the exchange but only valid indices read or write IQ. The only sample interpolation is for fractional propagation delay.

For correlated MIMO, the manager factors the configured correlation matrix and assigns a row of weights to each edge. The edge channel kernel combines the time-varying sources with those weights before adding the line-of-sight component. Each active edge reads source parameters directly, including parameters shared with pruned edges. No separate fading or correlation kernel is launched.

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

A 1 ms window at 23.04 MS/s contains 23 040 IQ samples per port. The summation kernel launches a single grid with 90 blocks of 256 threads along the sample dimension for each port. Each thread produces one output sample independently. Diagram A shows the grid for one port.

(ar)=
 ![Diagram A — the launch \<\<\<90, 256\>\>\> : thread idx owns output sample idx .](../assets/diagrams/reference-13.svg)

<a href="../assets/diagrams/reference-13.svg">Open this diagram at full size</a>

Diagram A — the launch `<<<90, 256>>>`: thread `idx` owns output sample `idx`.

(axis-2-each-thread-sums-the-whole-interference-graph)=
### Axis 2 — receiving port index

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
