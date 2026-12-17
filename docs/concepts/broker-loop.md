# Broker processing loop

(section-8)=

(broker-loop)=

## The broker — per-slot loop

**Reader note.** This section names machinery covered in detail in [Signal alignment and time discipline](timing.md#alignment) (alignment), [The staged buffer — packing N edges for one H2D](../reference/backends.md#staged) (staging), [Channel models in YAML](../reference/configuration.md#channels) (channel models), and [The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels) (kernels and pipeline, with op-order in [Pipeline op order — what each stream actually launches](../reference/device-pipeline.md#pipeline)). The [Key terms — quick reference](glossary.md#section-2) glossary defines every term used here as a one-liner, so a first read can proceed top-to-bottom; the deeper "why" for each named component lives in the cross-referenced section.

Each radio node shares [one sample epoch](timing.md#mimo-epoch) across its ports. The broker uses a puller for each TX port, a producer for each receiving node and a REP worker for each RX port.

The channel state manager owns one processing loop per receiving node. The broker provides the port clocks, waits for buffer changes, supplies requested IQ spans and publishes completed rows. The manager selects a common sample range, applies updates and pruning, folds pruned power into receiver noise and passes the window to the backend. The [GPU launcher](../reference/device-pipeline.md#cuda-launcher) repeats the kernel sequence on the GPU by default on CUDA 12.8 or later.

With the separate [indexed CUDA graph](../reference/device-pipeline.md#cuda-window-graph), the GPU selects the common range within the reserved output space unless the CPU needs the sample count for power measurements. The [global CUDA graph](../reference/device-pipeline.md#global-cuda-graph) combines ready receivers and permits edge processing to overlap the preceding window’s port aggregation.

Each TX port has a puller that requests IQ samples from the transmitting radio and writes them to a ring in sequence number order. Where the port has a [GPU ring](../reference/backends.md#gpu-ring), the puller copies new samples to the same positions there before advancing the arrival clock.

**Incoming edges.** At startup the broker groups incoming edges by receiving node and RX port. For [GPU indexing](../development/designs/gpu-window.md), each edge retains the index of its source TX port even when pruning changes the list of active edges.

(arv)=
 ![Diagram V — node ↔ edge mapping by execution side, post Phase 2. Top row (build): at broker startup, Broker::prepare() filters the global links\[\] once per destination ( incoming = { i : links\[i\].to == d.id } ) and builds a fixed per-server-thread vector superposition\[k\] = { link_key, model\* } . This entire resolution lives on the host. Bottom row (use): every slot the server thread walks k = 0 … N−1 on superposition\[k\] to drive cursor co-init, ring read, and the pack into host_source_iq . D4 source rebuffering : the pack writes one slot per UNIQUE source (not per edge) — edges sharing a source share one slot. The per-edge channel math ( apply_tdl_step_fading from delay.h ) runs on the GPU as apply_channel_kernel by default; host stage_link() only runs as the fallback when a destination has any non-tdl-leading incoming edge. The device kernel never sees superposition\[\] directly — it sees the packed result ( device_source_iq\[s · count + idx\] indexed per edge via DeviceLinkState::src_index , plus per-edge DeviceLinkState + step_meta\[2N\] ) built host-side from superposition\[\] and shipped via H2D. H2D bytes per slot scale with source count , not edge count.](../assets/diagrams/reference-04.svg)

<a href="../assets/diagrams/reference-04.svg">Open this diagram at full size</a>

Diagram V shows the earlier input packing path. The current broker binds port rings at startup. GPU channel processing reads those rings directly. The manager requests CPU sample spans for host processing and noise folding.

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
      This historical layout illustrates resource ownership. Bar widths are schematic.
      The current receiver loop and launch order are described below.
    </div>
</div></div>
```

Diagram K shows the earlier request-driven sequence. In the current implementation, the receiver loop operates independently of REP requests. The broker supplies ring access to `ChannelStateManager::serve_receiver` once per node.

1. **Wait for samples and output space.** The broker takes a notification ticket before checking readiness with the manager. If a required port has no samples or no space, the broker waits for a ring change. After the first publication, a late input wake counts toward `rx_starvations` even if the input is ready by the time the thread wakes.
2. **Select the window.** The [manager](../development/designs/window-time.md) reads the receiving node’s current position and limits the [common range](timing.md#alignment) by one batch, every input arrival and every output delivery plus its permitted lead. Pruned inputs still constrain this range. For a nonempty window it applies due channel updates and selects active edges.
3. **Reserve the buffers.** The broker checks that the rings retain the selected samples and required history, reserves the output rows and supplies any requested CPU spans. A sequence gap stops processing. The manager folds pruned power into the appropriate receiver noise when enabled.
4. **Process the window.** The [GPU launcher](../reference/device-pipeline.md#cuda-launcher) reuses its receiver graph. Each edge reads its delayed samples from the [TX ring](../reference/backends.md#gpu-ring). The GPU sums edge contributions per receiving port and applies the receiver model. Edges that need host preparation use the [staging path](../reference/backends.md#staged).
5. **Release input and publish output.** After processing, the manager advances the clocks by the completed count. The broker retains input history before the slowest reader, applies [bounded catch-up](timing.md#mimo-pacing) and publishes each completed row to the corresponding RX ring. Each REP worker replies to its peer with one completed window.
