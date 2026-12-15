# Broker processing loop

(section-8)=

(broker-loop)=

## The broker — per-slot loop

**Reader note.** This section names machinery covered in detail in [Signal alignment and time discipline](timing.md#alignment) (alignment), [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) (staging), [Channel models in YAML](../reference/configuration.md#channels) (channel models), and [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels) (kernels and pipeline, with op-order in [Pipeline op order — what each stream actually launches](../reference/device-pipeline.md#pipeline)). The [Key terms — quick reference](glossary.md#section-2) glossary defines every term used here as a one-liner, so a first read can proceed top-to-bottom; the deeper "why" for each named component lives in the cross-referenced section.

Each radio node shares [one sample epoch](timing.md#mimo-epoch) across its ports. The broker uses a puller for each TX port, a producer for each receiving node and a REP worker for each RX port.

Each receiving node has one producer. The channel state manager selects a common window for its incoming edges. The producer submits the window to the backend and publishes the resulting IQ to each RX port. Producers for different nodes use independent CUDA streams.

Each TX port has a puller that requests IQ samples from the transmitting radio and writes them to a ring in sequence number order. Where the port has a [GPU ring](../reference/backends.md#gpu-ring), the puller copies new samples to the same positions there before advancing the arrival clock.

**Incoming edges.** At startup the broker groups incoming edges by receiving node and RX port. For [GPU indexing](../development/designs/gpu-window.md), each edge retains the index of its source TX port even when pruning changes the list of active edges.

(arv)=
 ![Diagram V — node ↔ edge mapping by execution side, post Phase 2. Top row (build): at broker startup, Broker::prepare() filters the global links\[\] once per destination ( incoming = { i : links\[i\].to == d.id } ) and builds a fixed per-server-thread vector superposition\[k\] = { link_key, model\* } . This entire resolution lives on the host. Bottom row (use): every slot the server thread walks k = 0 … N−1 on superposition\[k\] to drive cursor co-init, ring read, and the pack into host_source_iq . D4 source rebuffering : the pack writes one slot per UNIQUE source (not per edge) — edges sharing a source share one slot. The per-edge channel math ( apply_tdl_step_fading from delay.h ) runs on the GPU as apply_channel_kernel by default; host stage_link() only runs as the fallback when a destination has any non-tdl-leading incoming edge. The device kernel never sees superposition\[\] directly — it sees the packed result ( device_source_iq\[s · count + idx\] indexed per edge via DeviceLinkState::src_index , plus per-edge DeviceLinkState + step_meta\[2N\] ) built host-side from superposition\[\] and shipped via H2D. H2D bytes per slot scale with source count , not edge count.](../assets/diagrams/reference-04.svg)

<a href="../assets/diagrams/reference-04.svg">Open this diagram at full size</a>

Diagram V — node ↔ edge mapping by execution side, post Phase 2. **Top row (build):** at broker startup, `Broker::prepare()` filters the global `links[]` once per destination (`incoming = { i : links[i].to == d.id }`) and builds a fixed per-server-thread vector `superposition[k] = { link_key, model* }`. This entire resolution lives on the host. **Bottom row (use):** every slot the server thread walks `k = 0 … N−1` on `superposition[k]` to drive cursor co-init, ring read, and the pack into `host_source_iq`. **D4 source rebuffering**: the pack writes one slot per UNIQUE source (not per edge) — edges sharing a source share one slot. The per-edge channel math (`apply_tdl_step_fading` from `delay.h`) runs on the GPU as `apply_channel_kernel` by default; host `stage_link()` only runs as the fallback when a destination has any non-tdl-leading incoming edge. The device kernel never sees `superposition[]` directly — it sees the packed result (`device_source_iq[s · count + idx]` indexed per edge via `DeviceLinkState::src_index`, plus per-edge `DeviceLinkState` + `step_meta[2N]`) built host-side from `superposition[]` and shipped via H2D. H2D bytes per slot scale with **source count**, not edge count.

The pipeline below shows the work on the host and GPU. The broker prepares CPU sample ranges for host processing and noise folding. GPU filtering reads the TX rings directly.

```{raw} html
<div class="legacy-diagram"><div class="bk-pipe">

<div class="bk-axis">
<div class="bk-axis-spacer"></div>
<div class="bk-axis-bar">
<span class="bk-tick" style="left:0%;"></span>
<span class="bk-tick-label" style="left:1%;">t = 0<span class="bk-tick-sub">REP received</span></span>
<span class="bk-tick" style="left:44%;"></span>
<span class="bk-tick-label" style="left:44%;">GPU starts<span class="bk-tick-sub">H2D launch</span></span>
<span class="bk-tick" style="left:70%;"></span>
<span class="bk-tick-label" style="left:70%;">GPU done<span class="bk-tick-sub">D2H complete</span></span>
<span class="bk-tick" style="left:100%;"></span>
<span class="bk-tick-label" style="left:99%;">t = slot deadline<span class="bk-tick-sub">500 µs / 1 ms (SCS)</span></span>
</div>
</div>

<div class="bk-lane">
<div class="bk-label">ZMQ socket<small>per node</small></div>
<div class="bk-track">
<div class="bk-stage bk-stage--zmq" style="left:0%; width:9%;">
<b>1. wait REP</b><small>zmq_recv</small>
</div>
<div class="bk-stage bk-stage--zmq" style="left:81%; width:9%;">
<b>7b. REP send</b><small>zmq_send reply</small>
</div>
</div>
</div>

<div class="bk-handoff-layer"><div class="bk-handoff-row">
<div class="bk-handoff-label">ZMQ → CPU</div>
<div class="bk-handoff-arrows">
<span class="bk-handoff" style="left:9.5%;">↓</span>
</div>
</div></div>

<div class="bk-lane">
<div class="bk-label">host CPU<small>broker thread</small></div>
<div class="bk-track">
<div class="bk-stage bk-stage--cpu" style="left:10%; width:8%;">
<b>2. align</b><small>§9 window</small>
</div>
<div class="bk-stage bk-stage--cpu" style="left:18.5%; width:7%;">
<b>3. read</b><small>rings</small>
</div>
<div class="bk-stage bk-stage--cpu" style="left:26%; width:8%;">
<b>4. input</b><small>source table</small>
</div>
<div class="bk-stage bk-stage--cpu" style="left:34.5%; width:8%;">
<b>5. step_meta</b><small>§10 build</small>
</div>
<div class="bk-stage bk-stage--cpu" style="left:71%; width:9%;">
<b>7a. throttle</b><small>sleep_until</small>
</div>
<div class="bk-stage bk-stage--cpu" style="left:91%; width:9%;">
<b>8. advance</b><small>node clock += serve</small>
</div>
</div>
</div>

<div class="bk-handoff-layer"><div class="bk-handoff-row">
<div class="bk-handoff-label">CPU ↔ GPU ↔ ZMQ ↔ CPU</div>
<div class="bk-handoff-arrows">
<span class="bk-handoff" style="left:43%;">↓</span>
<span class="bk-handoff" style="left:70.5%;">↑</span>
<span class="bk-handoff" style="left:80.5%;">↓</span>
<span class="bk-handoff" style="left:90.5%;">↑</span>
</div>
</div></div>

<div class="bk-lane">
<div class="bk-label">GPU device<small>per-node CUDA stream</small></div>
<div class="bk-track">
<div class="bk-stage bk-stage--gpu" style="left:43.5%; width:6%;">
<b>6a. H2D</b><small>raw → device</small>
</div>
<div class="bk-stage bk-stage--gpu" style="left:49.7%; width:7.5%;">
<b>6b. channel</b><small>apply_channel_kernel · §11</small>
</div>
<div class="bk-stage bk-stage--gpu" style="left:57.4%; width:6%;">
<b>6c. superpose</b><small>§12</small>
</div>
<div class="bk-stage bk-stage--gpu" style="left:63.6%; width:6.5%;">
<b>6d. D2H</b><small>output → host</small>
</div>
</div>
</div>
<div class="bk-legend">
<span><span class="bk-legend-sw" style="background:rgba(205,214,230,0.30); border:1px solid #cdd6e6;"></span>ZMQ (EXTERNAL)</span>
<span><span class="bk-legend-sw" style="background:rgba(111,208,140,0.45); border:1px solid #6fd08c;"></span>host CPU work (HOST)</span>
<span><span class="bk-legend-sw" style="background:rgba(93,177,255,0.45); border:1px solid #5db1ff;"></span>GPU device work (DEVICE)</span>
<span>↓↑ = hand-off (resource transfer)</span>
</div>
<div class="bk-disclaimer">
      Bar widths are nominal — they show <b>strict-sequential ordering</b> and resource
      ownership, not measured timings. In practice stages 1–6 fit in ~10–20 µs and the
      throttle (7a) absorbs whatever's left of the 1 ms slot.
    </div>
</div></div>
```

Diagram K — the per-serve pipeline laid out by resource (ZMQ socket / host CPU / GPU device) on the Phase 2 device-default path. Each stage strictly blocks the next; the arrows between lanes mark hand-offs where ownership transfers (ZMQ→CPU after the request arrives, CPU→GPU after the source pointer table is filled, GPU→CPU after D2H, CPU→ZMQ after the throttle anchor hits). The per-edge channel work that used to live in CPU stage 4 (`stage_link`) now runs on the GPU as sub-phase 6b (`apply_channel_kernel` — multi-tap convolution + Jakes + Rician LOS); the host CPU lane is now mostly just the source table + step_meta build. **Host fallback path**: if any incoming edge is non-tdl-leading, the dispatch gate goes false and stage 4 reverts to host `stage_link` writing the shaped IQ into `host_staged`, with 6b collapsed back to just the copy — see [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels) for the gate. Section refs (§) link to the dedicated sections.

The diagram illustrates the resource handoffs. The current producer runs independently of REP requests; its stages are:

1.  **Wait for a window.** The producer asks the channel state manager for the node's next window and waits while the node's sample clocks leave no samples for one: first for a radio to take samples from the node's RX ports, then for samples from the node's sources.
2.  **Align** — `ChannelStateManager::begin_window` decides the window from the node's sample clocks alone ([Window time](../development/designs/window-time.md)). The window starts at the node clock, which is the read position of every incoming edge; every stream starts at sequence 0, so all edges share an epoch. It ends at the earliest of the node clock plus one batch, the arrival clock of every source, and the delivery clock of every RX port plus one batch: `serve` is the largest slice every edge can supply and every output can accept. Then the same call takes each incoming link's due channel update and decides which edges are active. If the window is zero the call changes nothing and the producer waits for a relevant ring change; explicit diagnostic polling/spinning remains available. `rx_starvations` increments if the wait exceeds the starvation deadline after production has begun, including a late wake that finds data ready. **Detail in [Signal alignment and time discipline](timing.md#alignment) + Diagram H.**
3.  **Check the inputs.** The producer checks that each source ring holds the window and any required history, including for pruned sources. A sequence gap stops processing. For noise folding, the producer supplies the pruned edges’ samples to `ChannelStateManager::fold`. For active edges the GPU derives each ring position from the window start and the TX port’s capacity.
4.  **Apply the channel.** The GPU filter uses the edge’s original source index to find the [TX ring](../reference/backends.md#gpu-ring). Edges sharing a source read the same input window and apply their own channel state. The same kernel reads preceding samples directly from the port ring. For chains that require host processing, the CPU applies the leading propagation step.
5.  **Stage** — only used on the host-fallback path: pack the N per-edge arrays back-to-back into the pinned `host_staged` buffer for one H2D copy. The device-default path skips this entirely (its input is already in GPU rings or in mapped memory). **Detail in [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) + Diagram J.**
6.  **Kernel** — `process_window` runs the H2D, launches `superpose_kernel` (+ optional in-place `rx_model` pass), and does the D2H. **Detail in [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels).**
7.  **Complete the window.** After processing finishes, `ChannelStateManager::complete_window` advances the link clocks and the node clock by the window length. The puller retains the samples needed for tap delays and interpolation before the earliest reader's clock and reuses older positions.
8.  **Pace and publish** — charge `RealTimePacer`, sleep only if its deadline is ahead, then publish the processed rows and account at the actual publication time. The nominal schedule retains missed time. A separate limiter caps immediate credit at one batch and sustained recovery at the configured rate above nominal, at most 1%. Separate REP workers deliver each window when a peer requests it. See [bounded catch-up](timing.md#mimo-pacing).
