# Channel state manager

Status: implemented on the local branch `feat/channel-state-manager`, on top of `0da9653`. It is not merged into `main`. The measurements are in the [validation report](../../reports/validation/channel-state-manager-20261208.md).

## Problem

Before this work the channel state had no single home:

- the control server checked a channel update and wrote pending values into a link's control block;
- each backend held the values in effect for every link, and each had its own copy of the code that takes a pending update and decides which links are pruned;
- that decision ran inside the processing call, after the broker had already waited for and read the samples of every incoming edge.

Two threads wrote the same pending flags, a batch on one link was not taken as a whole, and the two backends could disagree about the state of a link.

## Design

The **channel state manager** (`include/ocudu_gpu_channel/channel_state.h`, `src/channel_state.cpp`) is one object in the processor. It holds, for both backends:

- every physical link's clock, the values in effect, the pending channel update and the control block that the control server writes;
- every edge's values, which are the link's values except where a fixed matrix gives the edge its own tap 0;
- the pruning configuration and, for every link, whether it is active;
- for every radio node, the result of its last window.

A backend keeps only what its own signal path needs: delay lines, the phase of `cfo` steps, noise counters, and on CUDA the device copies of taps and mixing matrices.

### A channel update

Every change enters through `update_link()` (`include/ocudu_gpu_channel/runtime_control.h`), on the thread that sends it. Under the link's mutex it:

1. applies the change to the link's pending state;
2. refuses a change that can never take effect, so the sender gets an error instead of a stored value with no effect;
3. computes the power gain of the pending state;
4. sets the window in which the update takes effect and raises the link's sequence number once.

The pending state is complete. It describes the whole link as it is once the update takes effect, so nothing is predicted elsewhere, and a batch on one link is one change.

### One window of one node

The node's producer thread makes four calls for each window.

| Order | Call | What it does |
|----|----|----|
| 1 | `ChannelStateManager::begin_window` | For each incoming link, compares one atomic sequence number; if it has moved, takes the mutex and copies the due pending state. Decides which links are active. Marks the needed edges. |
| | broker | Waits until every incoming edge has the window's samples, then reads the needed edges only. |
| 2 | `ChannelStateManager::fold` | With noise folding on, adds the power of each pruned edge to the noise of its RX port. |
| 3 | `ChannelProcessor::process_window` | The backend calculates the active edges, sums them per RX port and applies the receiver model. It changes no channel state. |
| 4 | `ChannelStateManager::complete_window` | Advances each link's clock by the window's sample count, sizes warmup and publishes telemetry. |

`begin_window` needs no samples, so the broker calls it before it selects the common window. A channel update that arrives while a node waits for samples therefore takes effect in the window after that one.

`ChannelProcessor::process_superposition` makes the four calls in one, for a caller that already holds the samples. The benchmark and the unit tests use it.

### The pruning decision

A link's gain is computed when its edges are registered and again by every channel update. `begin_window` compares the gain in effect with `runtime.prune_threshold_db` in the link's first window and in every window in which an update takes effect. `runtime.prune_hysteresis_db` applies when a pruned link returns.

`begin_window` returns, for each link, what the update changed (`LinkSnapOutcome`) and whether the link returns from pruning. A backend acts on these and decides nothing itself:

| Flag | What a backend does |
|----|----|
| `taps_changed` | Rebuilds its copy of the edge's taps. Path loss, SNR, CFO and correlation are not part of it. |
| `history_reset_required` | Clears the edge's delay lines. |
| `correlation_changed` | Uploads the link's mixing matrix. |
| `reactivated` | Clears the delay lines of the link's edges and rebuilds the device copy of taps and clock from the state in effect. |

For a pruned edge a backend runs no calculation. It advances the phase of the edge's `cfo` steps by the window's sample count, so the frequency offset of a returning link is the one it would have had without pruning.

## A node waits for every edge

The first version of the alignment waited only for the needed edges. It was measured and then replaced.

With pruned edges not waited for, nothing keeps two cells in step when the only links between them are pruned. In a live two-cell run the faster cell ran ahead until a buffer was full: one 60 s run stopped with 8 ring-full events and a lead of 2442240 samples, and a second run passed with a lead of 783360 samples.

The decision (user, 2026-12-08) is that a node waits for every incoming edge, pruned or not, and reads only the needed ones. Pruning therefore saves the calculation of a pruned edge, and on CUDA its staging and copy to the device. It does not shorten the wait: a source that stops sending still stops the nodes it reaches.

## Limits

- `los_k_db` is a link-wide value on a fixed-matrix link. Only the tap 0 delay, gain and phase are the edge's own.
- A tap profile with more taps than a fading link was configured with is refused. A fading process exists only for the configured taps.
- The `fading` object of `profile_swap` is stored and changes no output.
- Warmup is sized in windows from one window's sample count. It is a published telemetry value and is unchanged.
