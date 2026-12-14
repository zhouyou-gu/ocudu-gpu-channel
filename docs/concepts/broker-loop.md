# Broker processing loop

(section-8)=

(broker-loop)=

## The broker — per-slot loop

**Reader note.** This section names machinery covered in detail in [Signal alignment and time discipline](timing.md#alignment) (alignment), [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) (staging), [Channel models in YAML](../reference/configuration.md#channels) (channel models), and [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels) (kernels and pipeline, with op-order in [Pipeline op order — what each stream actually launches](../reference/device-pipeline.md#pipeline)). The [Key terms — quick reference](glossary.md#section-2) glossary defines every term used here as a one-liner, so a first read can proceed top-to-bottom; the deeper "why" for each named component lives in the cross-referenced section.

**Thread structure, stated once.** The per-slot work of a destination node is split across two threads rather than one: a **producer** per radio node chooses the window, runs the pipeline and publishes each output row, and a thin **REP worker** per port owns only the socket state machine. The split is what makes a multi-port radio's ports share one window by construction, and its reasoning is in [One sample epoch per radio](timing.md#mimo-epoch). For a single-port radio the two threads do between them exactly what the single server thread described below did, in the same order, so this section reads correctly either way — "the server thread" below means "the producer, then its REP worker".

The broker runs one **producer per destination node**. It reads the common window of samples available across all of the node's incoming edges, stages them into pinned memory, runs the GPU pipeline, and hands the processed IQ to the node's REP worker(s), which reply to the downstream radio's requests. Two producers for the same node never coexist; producers for different nodes run in parallel and use independent CUDA streams (see [Multi-stream concurrency — overlapping serves](../reference/backends.md#stream-concurrency)).

Receive-side rings are written by a separate set of RX threads — one per source — that pull TX packets from each source's PUB socket and append samples (with a monotonic sequence number) to a per-source ring buffer. Where the source has a [GPU ring](../reference/backends.md#gpu-ring), the same thread then copies the message to it, and the samples count as available after that copy. The server thread only reads from these rings; it never writes to them.

**Node ↔ edge mapping (the per-server-thread invariant).** The YAML topology is two flat lists — `devices:` (nodes) and `links:` (directed edges with `from` / `to` / `model`). When the broker spawns the server thread for destination device `d`, it resolves that node's **incoming-edges set** by filtering the global links once at startup: `incoming = { i : links[i].to == d }` ([`src/broker.cpp`](https://github.com/zhouyou-gu/ocudu-gpu-channel/blob/main/src/broker.cpp):420-425). From that list it builds a fixed per-thread `std::vector<SuperpositionInput> superposition`, where each entry holds the edge's `link_key` (the processor's state map key) and a pointer to its `model`. That vector is then the index space for **everything the server does per slot** — one ring read per needed `incoming[k]` at the window's time ([Signal alignment and time discipline](timing.md#alignment)), one `stage_link()` call per `incoming[k]` to apply that link's `h`<sub>`(src→dst)`</sub>`(t, τ)` into staged slot `k` ([The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels)), and the kernel's per-thread inner loop walks `k = 0 … incoming.size()−1` to sum across edges ([Superposition — N edges summed per GPU thread](../reference/device-pipeline.md#superposition)). The mapping is computed once at broker startup and is fixed for the run; the per-slot loop never re-resolves it.

(arv)=
 ![Diagram V — node ↔ edge mapping by execution side, post Phase 2. Top row (build): at broker startup, Broker::prepare() filters the global links\[\] once per destination ( incoming = { i : links\[i\].to == d.id } ) and builds a fixed per-server-thread vector superposition\[k\] = { link_key, model\* } . This entire resolution lives on the host. Bottom row (use): every slot the server thread walks k = 0 … N−1 on superposition\[k\] to drive cursor co-init, ring read, and the pack into host_source_iq . D4 source rebuffering : the pack writes one slot per UNIQUE source (not per edge) — edges sharing a source share one slot. The per-edge channel math ( apply_tdl_step_fading from delay.h ) runs on the GPU as apply_channel_kernel by default; host stage_link() only runs as the fallback when a destination has any non-tdl-leading incoming edge. The device kernel never sees superposition\[\] directly — it sees the packed result ( device_source_iq\[s · count + idx\] indexed per edge via DeviceLinkState::src_index , plus per-edge DeviceLinkState + step_meta\[2N\] ) built host-side from superposition\[\] and shipped via H2D. H2D bytes per slot scale with source count , not edge count.](../assets/diagrams/reference-04.svg)

<a href="../assets/diagrams/reference-04.svg">Open this diagram at full size</a>

Diagram V — node ↔ edge mapping by execution side, post Phase 2. **Top row (build):** at broker startup, `Broker::prepare()` filters the global `links[]` once per destination (`incoming = { i : links[i].to == d.id }`) and builds a fixed per-server-thread vector `superposition[k] = { link_key, model* }`. This entire resolution lives on the host. **Bottom row (use):** every slot the server thread walks `k = 0 … N−1` on `superposition[k]` to drive cursor co-init, ring read, and the pack into `host_source_iq`. **D4 source rebuffering**: the pack writes one slot per UNIQUE source (not per edge) — edges sharing a source share one slot. The per-edge channel math (`apply_tdl_step_fading` from `delay.h`) runs on the GPU as `apply_channel_kernel` by default; host `stage_link()` only runs as the fallback when a destination has any non-tdl-leading incoming edge. The device kernel never sees `superposition[]` directly — it sees the packed result (`device_source_iq[s · count + idx]` indexed per edge via `DeviceLinkState::src_index`, plus per-edge `DeviceLinkState` + `step_meta[2N]`) built host-side from `superposition[]` and shipped via H2D. H2D bytes per slot scale with **source count**, not edge count.

The per-serve sequence in `src/broker.cpp` is a strict pipeline — **align → read → delay → stage → kernel → return → throttle → advance**. Each later stage assumes the guarantee the previous one made. The shape, laid out by resource (which thread / which device does the work) reads like this:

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
2.  **Align** — `ChannelStateManager::begin_window` decides the window from the node's sample clocks alone ([Window time](../development/designs/window-time.md)). The window starts at the node clock, which is the read position of every incoming edge; every stream starts at sequence 0, so all edges share an epoch. It ends at the earliest of the node clock plus one batch, the arrival clock of every source, and the delivery clock of every RX port plus one batch: `serve` is the largest slice every edge can supply and every output can accept. Then the same call takes each incoming link's due channel update and decides which links are active. If the window is zero the call changes nothing and the producer waits for a relevant ring change; explicit diagnostic polling/spinning remains available. `rx_starvations` increments if the wait exceeds the starvation deadline after production has begun, including a late wake that finds data ready. **Detail in [Signal alignment and time discipline](timing.md#alignment) + Diagram H.**
3.  **Read** the window from each source ring at the window's start — one sample array per needed edge, each `serve` samples long, all representing the same source-time slice. The window of step 2 is limited by every incoming edge, pruned or not, so the node stays in step with all its sources; a pruned edge that the window does not need is waited for but not read. A window that starts before the first sample a source ring still holds is a sequence gap, and the run stops on it. `ChannelStateManager::fold` then adds the power of pruned edges to the noise when noise folding is on.
4.  **Apply per-edge leading propagation** — by default on the device kernel `apply_channel_kernel` (Phase 2 D3 + D4): the kernel reads the raw IQ once per UNIQUE source (D4 — N edges sharing a source share one window, indexed by `DeviceLinkState::src_index`), from the [GPU ring](../reference/backends.md#gpu-ring) of the source's TX port with copied host memory and in place with mapped host memory; it materialises per-tap Jakes coarse grids in block shared memory and writes shaped IQ into `device_staged`. Host fallback via `stage_link()` runs the same math in `delay.h` when the per-node dispatch gate doesn't fire (mixed-edge or non-tdl-leading nodes). Edges without a leading tdl just get a plain copy. **Detail in [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) top prose, [Channel models in YAML](../reference/configuration.md#channels) tdl row, and [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels).**
5.  **Stage** — only used on the host-fallback path: pack the N per-edge arrays back-to-back into the pinned `host_staged` buffer for one H2D copy. The device-default path skips this entirely (its input is already in GPU rings or in mapped memory). **Detail in [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) + Diagram J.**
6.  **Kernel** — `process_window` runs the H2D, launches `superpose_kernel` (+ optional in-place `rx_model` pass), and does the D2H. **Detail in [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels).**
7.  **Complete the window** — `ChannelStateManager::complete_window` raises each link's clock and the node clock by `serve` samples. The node clock is the read position of every edge, including an edge that was not read, which keeps them aligned for the next serve. The pullers free the samples before it.
8.  **Pace and publish** — charge `RealTimePacer`, sleep only if its deadline is ahead, then publish the processed rows and account at the actual publication time. The nominal schedule retains missed time. A separate limiter caps immediate credit at one batch and sustained recovery at the configured rate above nominal, at most 1%. Separate REP workers deliver each window when a peer requests it. See [bounded catch-up](timing.md#mimo-pacing).
