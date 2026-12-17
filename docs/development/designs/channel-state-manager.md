# Channel state manager

Status: implemented. The measurements are in the [validation report](../../reports/validation/channel-state-manager-20261208.md).

## Problem

Before this work the channel state had no single home:

- the control server checked a channel update and wrote pending values into a link's control block;
- each backend held the values in effect for every link, and each had its own copy of the code that takes a pending update and decides which links are pruned;
- that decision ran inside the processing call, after the broker had already waited for and read the samples of every incoming edge.

Two threads wrote the same pending flags, a batch on one link was not taken as a whole, and the two backends could disagree about the state of a link.

## Design

The **channel state manager** (`include/ocudu_gpu_channel/channel_state.h`, `src/channel_state.cpp`, `src/channel_update.cpp`) is one object. The application creates it and hands it to the broker, to the backend and to the control server. It checks channel update requests, and it holds, for both backends:

- every radio node's clock and every physical link's clock, the values in effect, the pending channel update and the control block that holds it;
- every edge's values, which are the link's values except where a fixed matrix gives the edge its own tap 0;
- the pruning configuration and, for every edge, whether it is active;
- for every radio node, the result of its last window.

The backend keeps phase and noise counters. The GPU reads earlier IQ samples from each TX port. It stores the edge parameters, shared fading sources and per-edge correlation weights.

### A channel update

A request enters through `ChannelStateManager::handle_update()` (`src/channel_update.cpp`), on the update thread. The manager parses the request and runs every check: the fields and their ranges, the link, the window of effect, and whether the change can take effect on that link. A request that fails a check changes nothing, and the reply says which check failed. A request that names an open batch is checked when it arrives and kept by the manager until the batch is committed.

The control server (`src/control_server.cpp`) is the transport. Its REP thread is the update thread: it takes the request text from the socket, hands it to the manager and sends the manager's reply. Its PUB thread publishes each link's telemetry.

An accepted change is applied by `update_link()` (`include/ocudu_gpu_channel/runtime_control.h`). Under the link's mutex it:

1. applies the change to the link's pending state;
2. refuses a change that can never take effect, so the sender gets an error instead of a stored value with no effect;
3. computes each edge’s power gain for the pending state;
4. sets the window in which the update takes effect and raises the link's sequence number once.

The pending state is complete. It describes the whole link as it is once the update takes effect, so nothing is predicted elsewhere, and a batch on one link is one change.

### One window of one node

For each receiving node, `ChannelStateManager::serve_receiver` coordinates the broker and the backend.

| Order | Call | What it does |
|----|----|----|
| 1 | `ChannelStateManager::begin_window` | Selects a nonempty window from the [sample clocks](window-time.md), applies the updates due at its start and identifies the active edges. If the window is empty, the broker waits for buffer progress. |
| | broker | Reserves output space and supplies host samples for CPU processing or noise folding. The GPU reads indexed input directly from the TX rings. |
| 2 | `ChannelStateManager::fold` | With noise folding on, adds the power of each pruned edge to the noise of its RX port. |
| 3 | `ChannelProcessor::process_window` | The backend calculates the active edges, sums them per RX port and applies the receiver model. It changes no channel state. |
| 4 | `ChannelStateManager::complete_window` | Raises each link's clock and the node clock by the window's sample count, sizes warmup and publishes telemetry. |

`begin_window` needs no samples, only clocks. It decides the window's time first and the channel state second, so a channel update that arrives while a node waits for samples takes effect in the window that follows the wait. Until 2026-12-14 the broker selected the window after this call, and such an update took effect one window later.

`ChannelProcessor::process_superposition` makes the four calls in one, for a caller that already holds the samples. The benchmark and the unit tests use it.

### The pruning decision

The manager computes each edge's gain at registration and during update preparation. In the first window and after each update, `begin_window` compares that edge's gain in dB to `runtime.prune_threshold_db`. At or above the threshold the edge is active. Below it the edge is pruned. The manager uses the previous decision to detect a change in the active set and signal reactivation.

`begin_window` reports changes to shared settings through `LinkSnapOutcome`. Each `WindowLane` records activity and reactivation for one edge.

| Flag | What a backend does |
|----|----|
| `taps_changed` | Rebuilds its copy of the edge's taps. Path loss, SNR, CFO and correlation are not part of it. |
| `history_reset_required` | Advances the first valid sample index on the GPU. Host convolution clears the affected delay lines. |
| `correlation_changed` | Uploads the new weights for active edges. Pruned edges receive their latest weights on reactivation. |
| `reactivated` | Refreshes the edge parameters. The GPU reads the TX port history at the current channel time. |

A pruned edge contributes no waveform. Its frequency offset phase continues to advance. For explicit windows the GPU backend retains one input suffix per source port of the receiving node. The CPU retains the samples that enter each delay line, including the output of preceding steps in a CPU chain. For spatial correlation, the manager assigns each edge a row of weights. The GPU computes each active edge’s fading grid from these weights and the shared source tables. Pruned edges require no grid computation.

## Ownership

The application creates the manager before the broker and destroys it after the broker. `Broker` takes a reference and creates the backend with it. The backend registers the topology's links in the manager when it is prepared, and the control server is constructed after that. A manager serves one backend.

The first version kept the manager as a member of each backend and the request checks in the control server. Both were moved (user decision, 2026-12-08) so that the code has the same three parts as the description: broker, channel state manager, backend. The move changed no output: all 135 fingerprint cases are equal before and after.

A unit test that needs only a processor uses `tests/core/test_processors.h`, which keeps a manager beside the processor.

## A node waits for every edge

The first version of the alignment waited only for the needed edges. It was measured and then replaced.

With pruned edges not waited for, nothing keeps two cells in step when the only links between them are pruned. In a live two-cell run the faster cell ran ahead until a buffer was full: one 60 s run stopped with 8 ring-full events and a lead of 2442240 samples, and a second run passed with a lead of 783360 samples.

A node waits for every incoming edge and reads only the needed ones (user decision, 2026-12-08). A source that stops sending still stops the nodes it reaches. The broker continues to transfer input samples for GPU rings.

## Limits

- `los_k_db` is a link-wide value on a fixed-matrix link. Only the tap 0 delay, gain and phase are the edge's own.
- A tap profile with more taps than a fading link was configured with is refused. A fading process exists only for the configured taps.
- The `fading` object of `profile_swap` is stored and changes no output.
- Warmup is sized in windows from one window's sample count. It is a published telemetry value and is unchanged.
