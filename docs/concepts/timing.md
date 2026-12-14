# Timing and sample alignment

(section-9)=

(alignment)=

## Signal alignment and time discipline

Four mechanisms govern sample alignment and timing:

1.  **Sequence-aligned superposition** — every incoming edge of a node is read at one time, the node clock, on every serve ([Window time](../development/designs/window-time.md)), so the kernel's `staged[k·count + idx]` for different `k` always represents the same instant in source time.
2.  **Per-edge propagation delay** — a chain-leading `tdl` step shifts an edge back in time (and optionally splits it across multipath taps), with continuity preserved across slot boundaries via a per-edge `delay_line` ring (in `DeviceLinkState` global memory on the device path, in `LinkModelState` on the host fallback).
3.  **Wall-clock throttle** — the producer retains the original nominal schedule and permits at most one batch of immediate catch-up credit. A separate limiter bounds sustained recovery to the configured rate above nominal, at most 1%. Delays remain eligible for recovery; they are not erased by moving the nominal deadline. Buffer availability and processing headroom still determine achieved progress ([bounded catch-up](timing.md#mimo-pacing)).
4.  **One epoch per radio** — on a multi-port radio, all ports advance on the same window, decided once by the channel state manager and cut on the same boundaries all the way to the wire ([One sample epoch per radio](timing.md#mimo-epoch)). Per-port state that can drift independently is not an acceptable implementation of a matrix channel.

![Diagram H — per-source rings, one node clock and one window read at it. Every stream starts at sequence 0, which gives every edge a shared time origin; reading every edge at the node clock keeps them aligned every serve. (Wall-clock pacing is visualised separately in Diagram L; per-edge delay in Diagram M.)](../assets/diagrams/reference-05.svg)

<a href="../assets/diagrams/reference-05.svg">Open this diagram at full size</a>

Diagram H — per-source rings, one node clock and one window read at it. Every stream starts at sequence 0, which gives every edge a shared time origin; reading every edge at the node clock keeps them aligned every serve. (Wall-clock pacing is visualised separately in Diagram L; per-edge delay in Diagram M.)

Diagram H is one moment — a single serve. Diagram L shows the nominal schedule across many serves: the node clock advances by `serve` samples per step. Input, processing or output delays can shift that schedule behind wall time; source alignment survives those delays.

![Diagram L — nominal node clock evolution across serves without stalls. Sources advance together; recovery retains elapsed time while bounding release credit and rate.](../assets/diagrams/reference-06.svg)

<a href="../assets/diagrams/reference-06.svg">Open this diagram at full size</a>

Diagram L — nominal node clock evolution across serves. Every source's stream starts at sequence 0 at `t = 0`. The node clock is the read position on every ring and advances by `serve` samples each serve, so all edges move in lockstep. The drawing assumes timely input and consumption; delays remain visible while recovery is rate-limited.

Diagrams H and L describe alignment *between* sources — the same virtual time index reaches every ring at the same moment. Diagram M zooms in on what happens *after* alignment: each per-edge leading `tdl` step shifts its source's contribution by an independent per-edge delay `d`<sub>`k`</sub>, so the same virtual instant arrives at different points along each edge's tap timeline.

![Diagram M — the same virtual time index idx reaches different source-sequence positions on different edges, because each edge applies its own leading tdl with delay d k (for the single-tap case the diagram illustrates; multi-tap produces several echoes at d k , d k +τ₁, … in parallel). At idx = 7 the receiver integrates src 0 's sample 5 (= 7 − d 0 ) and src 1 's sample 2 (= 7 − d 1 ). d k composes propagation distance and constant TX offset into one per-edge knob — the emulator cannot distinguish them.](../assets/diagrams/reference-07.svg)

<a href="../assets/diagrams/reference-07.svg">Open this diagram at full size</a>

Diagram M — the same virtual time index `idx` reaches different source-sequence positions on different edges, because each edge applies its own leading `tdl` with delay d<sub>k</sub> (for the single-tap case the diagram illustrates; multi-tap produces several echoes at d<sub>k</sub>, d<sub>k</sub>+τ₁, … in parallel). At idx = 7 the receiver integrates `src 0`'s sample 5 (= 7 − d<sub>0</sub>) and `src 1`'s sample 2 (= 7 − d<sub>1</sub>). d<sub>k</sub> composes propagation distance and constant TX offset into one per-edge knob — the emulator cannot distinguish them.

**Layer 2 in detail — what d<sub>k</sub> bundles together.** d<sub>k</sub> in the diagram above is the chain-leading sample-delay step on the edge, and it absorbs two physically distinct effects. The receiver can't tell them apart, but the YAML exposes a named knob for each so a topology can express each effect cleanly:

- **Propagation delay** — a per-edge, geometry-driven physical propagation time. A source farther from the receiver in the topology corresponds to a larger contribution. One sample at the OCUDU / srsRAN sample rate (≈ 23.04 MS/s) is ~13 m of free-space propagation, so a 100 m edge is roughly 8 samples. YAML knob: `propagation_delay_samples` on the **edge**.
- **TX timing offset** — a per-source, constant TX-start-time lag. If a radio brought its ZMQ TX socket up later than the others, every sample it produces is shifted in virtual time by exactly that constant. Indistinguishable from being farther away by the same number of samples, so the broker folds it into the same chain-leading delay step. YAML knob: `tx_timing_offset_samples` on the **device** — applies uniformly to every outgoing edge.

At load time, `fold_link_leading_delays()` composes these two knobs with whatever leading `tdl` step the edge's model already has: if the chain leads with a `tdl`, every tap's `delay_samples` is shifted by the summed offset (preserving multi- tap multipath); otherwise a single-tap `tdl` is prepended with the offset as its tap delay. d<sub>k</sub> for an edge is the sum of all three sources — see [Channel models in YAML](../reference/configuration.md#channels) for the YAML recipes.

**What is not modeled at this layer:** any time-varying offset (clock drift, slot misalignment that grows over time, sample-rate mismatch between endpoints) is out of scope. d<sub>k</sub> is constant for the life of a serve and changes only when the YAML is reloaded — drift would require a runtime-mutable per-edge delay, which is on the planned list in [Scope and planned work](../development/designs/scope-history.md#scope).

**What this stage guarantees for everything downstream:** after this step, the broker holds `N` per-edge sample arrays that are **(a)** all exactly `serve` samples long, and **(b)** whose element at index `idx` represents the same source-time instant on every edge. The next stage ([The staged buffer — packing N edges for one H2D](../reference/backends.md#staged), staging) takes these aligned arrays as given and concatenates them; the kernel ([The channel — applied per edge (device kernel by default, host fallback)](../reference/device-pipeline.md#kernels)) takes the staged buffer as given and sums `staged[k·count + idx]` across edges to produce the node's RX sample at instant `idx`.

(section-23)=

(mimo-epoch)=

## One sample epoch per radio

A matrix channel is a statement about simultaneity: every coefficient of `H` relates signals from **one instant**. Two sockets that advance independently do not describe a matrix channel no matter how correct the arithmetic is. This section is how the broker makes that unrepresentable rather than merely unlikely.

The per-slot data path splits into three thread roles, `nodes + 2 × ports` in total:

- **A puller per port** drains its peer's TX into that port's ring. Unchanged from Parts III–IV.
- **A producer per radio node** takes the serve window **once** from the channel state manager, which decides it from the node's sample clocks, reads every incoming lane at that window's time, calls the channel exactly once, paces to the node sample rate, and pushes each output row into its RX port's ring.
- **A REP worker per port** owns only the socket state machine: receive a request, pop one window, reply. It selects nothing.

The window choice moving out of the request-driven thread is the whole point. In the single-antenna design each destination's server thread picked its own window at its own instant; with two such threads owning the two rows of one radio, they could pick different counts and drift apart permanently. With one node clock and one producer per node there is no second thread that *could* take a different window, so sibling ports consuming different sample ranges is not a state the design can reach.

That guarantee has to survive the last hop to the wire. The producer publishes a window to every sibling ring in one loop; the REP workers then answer **with exactly one such window**, taken from a queue of boundaries the producer wrote under the same lock as the samples. Sizing a reply the obvious way instead — `min(batch, available)` — reads ring occupancy, and two sibling threads sample that at two different instants, so a producer push landing between them splits one common window into two differently-sized replies. That is not a hypothetical: it happened, at a rate of 4 groups in 23 483, and it is what the two-port test peer's `sibling_size_mismatches` counter exists to see.

Nothing zero-fills. An empty ring means the REP worker holds the request until real processed IQ exists, exactly as the single-antenna server did, which is also how OCUDU's own gNB TX behaves when its buffer is empty.

(mimo-pacing)=

### The broker is the radio's clock, and must not run fast

A ZMQ radio has no clock of its own. It advances only as fast as the broker exchanges samples with it, which makes the broker its time base — and a time base that runs *fast* is not a harmless inefficiency on a multi-port radio. It is a deadlock, and the mechanism is worth stating because it is invisible from our side of the socket:

- OCUDU's ZMQ RX channel pushes each received message into a fixed circular buffer and, when that buffer is full, **retries in place** with a 1 µs sleep (`radio_zmq_rx_channel.cpp`).
- That retry runs on the single `radio` worker thread that serves **every** TX and RX channel of the session (`worker_manager.cpp`, `create_prio_worker` → `single_worker`).
- The RX stream pops its ports **in sequence**. So one full port captures the thread its starved sibling needs, the PHY blocks on the sibling, and the full port is never drained.

On a single-port radio that same buffer-full loop can clear as the PHY drains it. With multiple ports it can deadlock. An unlimited catch-up schedule such as `anchor + produced/rate` can release a large burst after startup or a long stall. `RealTimePacer` therefore maintains two schedules: the **nominal deadline never rebases**, while a separate release limiter bounds immediate credit to one batch and sustained recovery to `runtime.pacing_recovery_ppm` above nominal (default and maximum 10000, or 1%). Expired release credit is discarded; elapsed nominal time and IQ are retained.

The release budget is updated at actual publication, including after an oversleep. Otherwise an overdue sleeping publication could escape accounting and be followed by an extra burst. Fractional sample durations are carried between calls so fragmentation cannot introduce clock drift. Setting recovery to zero removes sustained acceleration while retaining the nominal clock and the one-batch immediate credit. Output headroom and common-window checks remain prerequisites; these bounds do not prove an arbitrary peer's buffers or processing meet deadlines. See the [measured limitations](../reports/validation/live-runtime-limitations-20261104.md).
