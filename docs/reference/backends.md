# CPU and CUDA backends

(section-10)=

(staged)=

## The staged buffer — packing N edges for one H2D

"Staged" is the word for what the broker hands to the GPU each serve. By the time the broker reaches this stage, [Signal alignment and time discipline](../concepts/timing.md#alignment) has already guaranteed that the `N` per-edge sample arrays are **time-aligned** — every edge's sample at index `idx` represents the same source-time instant, and every array has the same length `serve`. (If a per-edge leading `tdl` step applies, either `apply_channel_kernel` on device or `stage_link()` on host has already run that step's multi-tap convolution + optional Jakes fading using the per-edge `delay_line` ring for cross-slot history — see [The channel — applied per edge (device kernel by default, host fallback)](device-pipeline.md#kernels) for which path runs when.) **Staging is purely a packing step** — it takes those `N` aligned, delay-applied arrays and concatenates them back-to-back into one pinned buffer (`host_staged`) so a **single** `cudaMemcpyAsync` ships the whole block. The kernel then addresses any edge's any sample with one formula: `staged[k·count + idx]` = edge `k`'s sample `idx`.

```{raw} html
<div class="legacy-diagram"><div class="stage-fig">
<div class="stage-section-label">After §9 alignment — N separate per-edge buffers, all <code>count</code> samples long</div>
<div class="stage-inputs">
<div class="stage-input-row r0">
<span class="stage-edge">edge 0 · ue0→gnb0</span>
<span class="stage-buf">[ s0  s1  s2  s3  ⋯  s_count−1 ]</span>
<span class="stage-size">23 040 IQ · 180 KiB</span>
</div>
<div class="stage-input-row r1">
<span class="stage-edge">edge 1 · ue1→gnb0</span>
<span class="stage-buf">[ s0  s1  s2  s3  ⋯  s_count−1 ]</span>
<span class="stage-size">23 040 IQ · 180 KiB</span>
</div>
<div class="stage-input-vdots">⋮  (one row per incoming edge)</div>
<div class="stage-input-row rN">
<span class="stage-edge">edge N−1 · src→node</span>
<span class="stage-buf">[ s0  s1  s2  s3  ⋯  s_count−1 ]</span>
<span class="stage-size">23 040 IQ · 180 KiB</span>
</div>
</div>
<div class="stage-arrow">pack contiguously into one pinned host buffer</div>
<div class="stage-output">
<div class="stage-section-label">host_staged · one pinned block of <span class="mono">N × count</span> IQ samples</div>
<div class="stage-strip">
<div class="stage-seg s0">edge 0 samples<small>byte offsets [0, count)</small></div>
<div class="stage-seg s1">edge 1 samples<small>byte offsets [count, 2·count)</small></div>
<div class="stage-seg sN">edge N−1 samples<small>byte offsets [(N−1)·count, N·count)</small></div>
</div>
<div class="stage-formula">address formula:  staged[k · count + idx]   →   edge k's sample idx</div>
</div>
<div class="stage-arrow">ONE cudaMemcpyAsync H2D · total = N × count × 8 B</div>
<div class="stage-device">device_staged · same layout · kernel reads staged[k·count + idx]<small>see Diagram B (kernel logic) and Diagram D (buffer pairing) for downstream use</small></div>
</div></div>
```

Diagram J — the "staging" transformation. **Top:** N separate per-edge inputs after time alignment. **Middle:** concatenated back-to-back into one pinned buffer. **Bottom:** a single H2D copies the whole block; the kernel uses one index formula to reach any edge's any sample.

**Why pack at all?**

- **One H2D, not N.** Each `cudaMemcpyAsync` carries fixed per-launch overhead; for N=2 that doubles, for N=8 it's 8×. A single contiguous copy amortises it.
- **Single-pointer kernel argument.** `superpose_kernel` takes one `staged` pointer plus the integer `count`; the address formula derives any (edge, sample) pair without extra metadata.
- **DMA + L2 friendly.** Contiguous memory plays well with the GPU's copy engine and the L2 prefetcher.

**Sizing.** Each IQ sample is 8 bytes (two `float32`). For the canonical 23 040-sample slot and a 2-edge node: `2 × 23 040 × 8 B = 360 KiB per serve`. Even a 16-edge node caps at 2.88 MiB — comfortably under any current GPU's L2 (50 MiB on H100, 128 MiB on B200). For RTX 5090's wider memory bus, 360 KiB clears L2 in tens of microseconds.

(section-14)=

(backends)=

## Processor backends — CPU and CUDA

There are two backends behind a common `ChannelProcessor` interface (`include/ocudu_gpu_channel/processing.h`): **CPU** for correctness reference and local development, **CUDA** for production scale. Both implement one call:

- `process_window(dst_node, window, edges, rx_model, rate, out)` shapes every active edge of `dst_node` through that edge's own channel model, sums the edges per RX port, and applies the node's optional `rx_model` once to each sum. `window` comes from the channel state manager and says which edges are active.

The channel state belongs to neither backend. The **channel state manager** (`include/ocudu_gpu_channel/channel_state.h`) checks channel update requests and holds every physical link's values, its pending channel update and the decision which links are active. The application creates one manager and hands it to the broker, which creates the backend with it, and to the control server. A backend registers the topology's links in the manager when it is prepared. One window of one node is four calls, in this order:

| Call | Made on | What it does |
|----|----|----|
| `ChannelStateManager::begin_window` | node thread, before the samples are read | Decides the window's time from the node's sample clocks: it starts at the node clock and ends where the arrival and delivery clocks allow, at most one batch later ([Window time](../development/designs/window-time.md)). Then takes each incoming link's due channel update and decides which links are active. Marks the edges whose samples the window reads (the needed edges). |
| `ChannelStateManager::fold` | node thread, after the samples are read | With noise folding on, adds the power of each pruned edge to the noise of its RX port. |
| `ChannelProcessor::process_window` | node thread | The backend's calculation, described above. It changes no channel state. |
| `ChannelStateManager::complete_window` | node thread, after the calculation | Raises each link's clock and the node clock by the window's sample count, sizes warmup and publishes telemetry. |

The broker makes the four calls itself. `process_superposition(dst_node, edges, rx_model, rate, out)` makes the same four calls for a caller that already holds the samples; the benchmark and the unit tests use it, with a one-element `edges` list for a single edge.

The CPU/CUDA parity tests compare covered channel configurations at a tolerance of 1e-3 per sample; this is numerical agreement, not bit-exact output. The CPU reference and CUDA host-staging path share `apply_tdl_step` and `apply_tdl_step_fading` in `include/ocudu_gpu_channel/delay.h`. The CUDA device-channel kernels implement the corresponding calculations in `src/device_channel.cu`.

`runtime.cpu_threads` defaults to `1` for the serial CPU reference. Set it to `24` to share 24 persistent sample workers across all receiving nodes. Workers evaluate disjoint sample ranges within each TDL edge; fading-grid preparation, edge accumulation, CFO and noise remain on the calling thread. Calls join their workers before updating delay history or returning. This option preserves serial IQ output and does not change CUDA execution. It is separate from `OCG_BENCH_THREADS`, which selects concurrent receiving-node calls in the benchmark. Worker scheduling uses the OS; 24 workers does not imply continuous use of all 24 cores or a 24× speedup.

`runtime.prune_threshold_db` is unset by default, so every incoming edge is calculated and superposed. When it is set, the channel state manager decides which physical links are active. A link's power gain combines its tap energies, its fixed `gain` steps including `tx_scale_db`, and its `path_loss_db`. The gain is computed when the link's lanes are registered and again by every channel update, on the thread that sends the update. At the start of a window the manager only compares the gain in effect with the threshold, in the link's first window and in every window in which an update takes effect; `runtime.prune_hysteresis_db` applies when a pruned link returns.

A node waits for the samples of every incoming edge, pruned or not, so it stays in step with all its sources. It reads only the needed edges: the active ones, and with `runtime.prune_fold_to_awgn` also the pruned ones. A pruned edge is not calculated. Its physical link's clock and the phase of its `cfo` steps keep running. On CUDA the backend compacts the active sources and edges, so a pruned source is left out of host staging, the copy to the device, the device-channel kernels and `superpose_kernel`. When a pruned link returns, its delay lines are cleared and the device copy of its taps and its clock are rebuilt from the state then in effect. With `runtime.prune_fold_to_awgn`, the power of each pruned edge is estimated from 64 evenly spaced samples of its window and added, times the edge's gain, to the explicit `noise_power` of the receiving port's receiver model; this treats the interferers as uncorrelated.

The pruning result is per node and per link. `ChannelStateManager::window(node)` gives a node's last window, with its active edges and the noise that pruned edges add. With pruning on, the broker prints one `event=pruning` line per node with each heartbeat (`active_lanes`, `total_lanes`, `folded_noise_power`), and each link's telemetry carries `pruning.active` and `pruning.gain_db`.

`runtime.cuda_prep_threads` defaults to `1` for serial CUDA host preparation. On discrete GPUs (`cuda_host_memory: copy`), setting `runtime.cuda_prep_threads` above `1` shares a persistent, caller-participating worker pool (`PrepExecutor`, calling thread plus `N - 1` workers) across all receiving nodes to parallelize per-source `snr_db` AWGN power scans, host-fallback `stage_link` edges, and large multi-row output copies while preserving bit-exact CUDA IQ output. With copied host memory the call packs no input, because the nodes on the device kernel path read [GPU rings](#gpu-ring). With mapped host memory the pool also parallelizes the input packing (`host_source_iq`) of a node whose sources are not read in place; payloads below 1.5 MiB without per-source power scans stay inline on the calling thread.

(gpu-ring)=

### GPU ring — input copied once per TX port

With copied host memory (`cuda_host_memory: copy`, the default on a discrete GPU), the input samples of every node on the device kernel path reach the GPU through GPU rings. A **GPU ring** is a ring in GPU memory that holds the samples of a TX port's ring at the same positions. The broker registers one for every TX port that such a node has an edge from (`ChannelProcessor::reads_gpu_ring`, `register_gpu_ring`). There is no switch and no second path: such a node has no other input.

- **Puller.** After a message is in the TX ring, the port's puller copies it to the GPU ring on the GPU ring's own CUDA stream and waits for the copy (`copy_to_gpu_ring`). Only then do the producers count the samples as available.
- **Producer.** A node's window is read at the node clock, on every source ring. It is read in place: the TX ring has a wrap extension, storage past its end that repeats its first samples, so a window that wraps is still one block, in the TX ring and in the GPU ring. The extension is as long as the longest window.
- **Backend.** The call fills the source pointer table of the device kernels with pointers into the GPU rings. It packs nothing and copies no input samples. Step tables, the per-source power for `snr_db` noise, and the output copy stay in the call.

A TX port that feeds several receiving nodes is copied once per message, not once per node and window. Pruning does not save the copy of a pruned source, because the puller copies before any node decides.

Where there is no GPU ring:

- **Mapped host memory** (`zero_copy`, or `auto` on an integrated GPU). The kernels read the TX ring in place, and the backend refuses to register a GPU ring.
- **A node on host staging.** It shapes its input on the CPU and reads the TX ring. A TX port that feeds only such nodes has no GPU ring. A TX port that feeds both kinds of node has one, and every node that reads the port waits for the copy.
- **The CPU backend**, which has no GPU memory.

What is refused, by name:

- A node on the device kernel path with more than 128 source ports under copied host memory, at start. 128 is the size of the source pointer table.
- `OCG_BROKER_FEWER_COPIES=0` when the broker has a GPU ring, at start. That knob copies windows out of the TX rings, and a GPU ring holds samples only at the positions of its TX ring.
- A window whose input samples lie in no GPU ring, in the call. A caller that drives a processor without the broker registers its input buffers and copies them first. The tests do this through `ocgtest::run_window` (`tests/core/test_processors.h`); the bench and the fingerprint tool keep one buffer per TX port.

The broker prints `event=gpu_ring ports=<n>` at start and `event=gpu_ring_copy_summary` per TX port at shutdown: the count and the percentiles of the time one message took to copy.

The [GPU ring report](../reports/performance/2026-12-11-gpu-ring/README.md) compares GPU rings with the copy inside the call that they replaced, on an RTX 5090. It also shows that on a DGX Spark copied host memory with GPU rings is slower than the default mapped host memory.

**Both backends support multi-tap convolution, Jakes Doppler and Rician LOS.** Their separate CPU and device implementations can differ in floating-point rounding, including trigonometric calculations. Processing and runtime-update tests check agreement for their declared configurations; passing these tests does not establish equivalence for every possible configuration.

(section-15)=

(signal-memory)=

## Signal memory — pinned host buffers paired with device buffers

The per-slot pipeline that [Pipeline op order — what each stream actually launches](device-pipeline.md#pipeline) describes moves data between two halves of a memory map: a **pinned host side** (allocated with `cudaHostAlloc` so cudaMemcpyAsync is truly asynchronous over PCIe DMA) and a matching **device side** (`cudaMalloc` in GPU global memory). Each state owns its own `cudaStream_t` (non-blocking) plus a quartet of `cudaEvent_t`s that bracket H2D / kernel / D2H for the `event=gpu_timings` log line.

Two state structs hold the broker's signal memory: `CudaSuperposeState` (one per destination node — the broker's only hot-path state) and `CudaLinkSlot` (one per emulator edge, holding the per-edge chain phase / AWGN counter / delay_line ring). The `process_superposition` call walks every incoming edge's `CudaLinkSlot` to pack the staged buffer, then does one fused H2D + kernel + D2H against the per-destination superpose state.

(ard)=
 ![Diagram D — signal memory map for the broker's superposition hot path. Pinned host buffers pair with device global buffers; the small heap-resident chain metadata gets its H2D piggy-backed on the staged buffer's transfer. CudaLinkSlot holds only the per-edge chain-running state (phase / AWGN counter / delay_line) — no scratch.](../assets/diagrams/reference-16.svg)

<a href="../assets/diagrams/reference-16.svg">Open this diagram at full size</a>

Diagram D — signal memory map for the broker's superposition hot path. Pinned host buffers pair with device global buffers; the small heap-resident chain metadata gets its H2D piggy-backed on the staged buffer's transfer. `CudaLinkSlot` holds only the per-edge chain-running state (phase / AWGN counter / delay_line) — no scratch.

**Analytical footprint per RX node**. For `N` incoming edges, a chain of `S` steps, and a batch of `count` IQ samples (8 bytes each):

- **Staged buffer** — `8 · N · count` bytes, allocated *twice*: pinned on host, mirrored on device. At `N = 8`, `count = 23 040`: ~1.4 MiB per side.
- **Output buffer** — `8 · count` bytes per side. ~180 KiB.
- **Steps buffer** — `sizeof(GpuStep) · N · max_steps` bytes per side. At `sizeof(GpuStep) = 24`, `max_steps = 5`: ~960 B per N=8 node — tiny.
- **delay_line ring** — per edge, `8 · (d + 2)` bytes host-only, where `d` is the chain-leading delay in samples. Negligible unless `d` is huge.

Total device footprint for an 8-incoming-edge node at 23.04 MS/s fits comfortably in any GPU's L2 (50 MB on H100, 128 MB on B200), and even the full 16-edge stress topology stays in L2. Bandwidth, not capacity, is the working constraint — quantified in [The PCIe bottleneck — host↔device link is the wall](../reports/performance/measured-boundaries.md#perf-pcie).

(section-16)=

(stream-concurrency)=

## Multi-stream concurrency — overlapping serves

Each destination node has its own `cudaStream_t` + thread, so the per-serve H2D → kernel → D2H sequence runs concurrently across nodes. With three nodes the GPU is rarely idle: while one node's kernel is running, another's H2D and a third's D2H can be in flight on the GPU's copy engine.

```{raw} html
<div class="legacy-diagram"><div class="gantt" style="max-width:760px; margin:0 auto;">
<div class="gantt-header">
<span></span>
<div class="gantt-tick-row">
<span class="gantt-tick" style="left:0%">t=0</span>
<span class="gantt-tick" style="left:25%">50 µs</span>
<span class="gantt-tick" style="left:50%">100 µs</span>
<span class="gantt-tick" style="left:75%">150 µs</span>
<span class="gantt-tick" style="left:100%">200 µs (zoomed)</span>
</div>
</div>
<div class="gantt-row">
<div class="gantt-label">gnb0 stream</div>
<div class="gantt-track">
<div class="gantt-bar gantt-bar--h2d" style="left:0%; width:13.5%;">H2D</div>
<div class="gantt-bar gantt-bar--kernel" style="left:13.5%; width:27%;">apply_channel + superpose</div>
<div class="gantt-bar gantt-bar--d2h" style="left:40.5%; width:7%;">D2H</div>
</div>
</div>
<div class="gantt-row">
<div class="gantt-label">ue0 stream</div>
<div class="gantt-track">
<div class="gantt-bar gantt-bar--h2d" style="left:5%; width:13.5%;">H2D</div>
<div class="gantt-bar gantt-bar--kernel" style="left:18.5%; width:27%;">apply_channel + superpose</div>
<div class="gantt-bar gantt-bar--d2h" style="left:45.5%; width:7%;">D2H</div>
</div>
</div>
<div class="gantt-row">
<div class="gantt-label">ue1 stream</div>
<div class="gantt-track">
<div class="gantt-bar gantt-bar--h2d" style="left:10%; width:13.5%;">H2D</div>
<div class="gantt-bar gantt-bar--kernel" style="left:23.5%; width:27%;">apply_channel + superpose</div>
<div class="gantt-bar gantt-bar--d2h" style="left:50.5%; width:7%;">D2H</div>
</div>
</div>
<div class="gantt-legend">
<span><span class="gantt-swatch" style="background:#5db1ff; opacity:.55;"></span>cudaMemcpyAsync H2D (copy engine)</span>
<span><span class="gantt-swatch" style="background:#5db1ff;"></span>apply_channel + superpose (compute engine)</span>
<span><span class="gantt-swatch" style="background:#5db1ff; opacity:.30;"></span>cudaMemcpyAsync D2H (copy engine)</span>
</div>
</div></div>
```

Diagram I — per-node CUDA streams overlap, zoomed to the first 200 µs of the slot (the 500 µs / 1 ms slot deadline is far to the right, off-chart). Bars abbreviate `apply_channel_kernel` as *apply_channel* and `superpose_kernel` as *superpose* to fit the track. Bar widths reflect the `tdl-a` profile measurement on RTX 5090: H2D ≈ 27 µs, `apply_channel_kernel` + `superpose_kernel` ≈ 54 µs, D2H ≈ 14 µs per stream (May 2026 perf-backend-compare run). The GPU's copy engines and compute engine run concurrently, so one node's D2H and another's H2D coexist on the PCIe bus while a third's kernel executes — total per-slot wall time stays around 120 µs even with three nodes serving in parallel.

(part-iv)=
