# Window time

The [GPU launcher](../../reference/device-pipeline.md#cuda-launcher) selects a common window for each receiving node. The [earlier checks](#evidence) cover the CPU reference path.

## Problem

A window is the run of samples that one radio node processes in one backend call. Before this work two parts of the emulator each kept a part of a window's time.

- The broker's producer kept a cursor for every incoming edge and chose each window's sample count: the largest count that every incoming edge held and every RX ring could take, at most one batch.
- The channel state manager kept a clock for every physical link. The producer passed it the sample count after the backend's call, and the manager advanced the clocks by that count.

This had two weaknesses.

1. The length of a window was decided in the IQ path, and the manager learnt it from a sample count passed back to it.
2. The read position of an edge and the time of its link were two numbers. They stayed equal only because both moved by the same count. When a cursor pointed before the first sample its ring still held, the producer moved that one cursor forward, counted a sequence gap and went on. From then on the edge was read at another time than the node's other edges and than its own link's clock.

## Why a window has no fixed length

The obvious way to give the decision to the manager is a fixed window: every window is one batch, and the broker waits until it can serve it. That dead-locks.

A ZMQ radio sends only a bounded number of samples ahead of what it has received. When that lead is shorter than one batch, no TX ring ever holds a whole batch. The broker serves nothing, so no radio receives anything, so no radio sends more. `tests/core/test_broker.cpp` holds this case: its lock-step radios send 6000-sample messages with a lead of 12000 samples against a batch of 23040.

A window therefore ends where the samples end. The part that decides the window has to know how far every stream has come. This design gives it that as time.

## Design

The manager sets the window limit. The GPU launcher selects the length. The broker maintains the port buffers and publishes completed samples.

### Sample clocks

A **sample clock** counts samples from the start of the run. One thread raises it and other threads read it. Every IQ stream of a run starts at sample 0, so equal values of two sample clocks are the same time.

| Clock | One per | Raised by | Meaning |
|----|----|----|----|
| arrival clock | TX port | the port's puller, after it has stored a message in the TX ring and, with a GPU ring, copied it there | the port's samples before this time are ready to read |
| delivery clock | RX port | the port's REP worker, when it frees the samples of a reply | the radio has taken the port's samples before this time |
| node clock | radio node | the channel state manager, when a window is completed | the node's windows have covered the samples before this time |

The node clock gives the read position of every incoming edge. The broker supplies the arrival clock of every distinct TX source. It uses delivery clocks to reserve output space.

### The decision

The manager initializes the limit to one batch. `ChannelStateManager::set_window_limit` changes it for subsequent selections. Each available count is the TX arrival clock minus the receiving node clock. The GPU selects the minimum of the limit and all these counts, including those from pruned inputs.

For an empty input the broker waits, leaving pending updates and clocks unchanged. A slow receiver delays the reservation without shortening the window. Indexed processing uses a single input publication and reports the length with the completed output.

With CPU launches, the manager uses the CPU reference rule, including each RX port's delivery clock plus its lead as a bound. The [indexed and global graph modes](../../reference/device-pipeline.md#cuda-window-graph) select within an output reservation.

| Order | Call | What it does |
|----|----|----|
| 1 | `window_inputs` and broker | Check all TX inputs. For indexed GPU launches reserve up to the configured limit at each RX port. |
| 2 | `open_window` | Apply due updates together and determine the active edges. |
| | `ChannelStateManager::fold` | Estimate pruned power for host-selected input. Indexed GPU launches perform this calculation on the GPU. |
| 3 | `ChannelProcessor::process_window` | The indexed GPU launcher selects the common length, measures power and dispatches the graph using the latest published state. The completed window carries the actual count. |
| 4 | `ChannelStateManager::complete_window` | Raises every link's clock and the node clock by the window's length. Sizes warmup and publishes telemetry. |

No sample count goes from the broker to the manager. `complete_window` takes the window and no count.

### What the broker still does

- It stores arriving samples and raises the arrival clocks. It answers the radios' requests and raises the delivery clocks.
- It waits. The producer sleeps until a clock of its node has moved, reports a stall, and counts a starvation when the wait for input passes the deadline.
- It sets the release point for input samples. The puller uses the earliest node clock among readers of its TX port. For indexed inputs, it retains a full [delay history](gpu-window.md) before that clock. It frees older samples. A reader starts at time 0.
- It paces output to the sample rate, as before.

### A caller that holds the samples

The benchmark, the fingerprint tool and the unit tests call the backend without a broker. Such a caller already holds the window's samples, so it gives their count: `begin_window(node, inputs, rows, length)`. The window starts at the node clock, and `complete_window` raises the clocks the same way. A node is timed by clocks or by its caller, and each call refuses a node of the other kind.

## What changed in behaviour

- **Order.** A missing input leaves pending changes untouched. The manager publishes due changes for the next boundary. The indexed GPU launcher selects the common length and processes that range without an intervening CPU decision.
- **Sequence gap.** A window that starts before the first sample a source ring still holds is an error. The run stops and `tx_sequence_gaps` counts it. Before, one cursor moved and the run went on. With the release rule above a gap cannot arise, and the check states that.
- **One run per manager.** The node clock starts at 0 with the streams, so a manager times one run. `set_node_clocks` refuses a node that has already had a window.
- **Output.** Each port returns one complete window per request.

Two rules are unchanged. A node waits for every incoming edge, pruned or not, because the arrival clock of a pruned edge's source limits the window like any other. A REP worker still answers a request with exactly one window.

## Evidence

The following results cover CPU selection at base revision `f39bd8f`. RTX 5090 workstation and DGX Spark (GB10), 2026-12-14.

| Check | RTX 5090 | DGX Spark |
|----|----|----|
| Unit tests, CPU build | 17 of 17 pass | 16 of 17 pass. `cpu_parallel` fails, as it does at the base ([issue 13](../../issues/0013-spark-cpu-iq-equality.md)) |
| Unit tests, CUDA build | 17 of 17 pass | 16 of 17 pass. `cpu_parallel` fails, as it does at the base |
| Unit tests under ThreadSanitizer | 17 of 17 pass, no report | not run |
| Output fingerprints against the base | 162 lines, identical | 162 lines, identical |
| Relay stream hash of `test_broker` | `29fbe10544e31b0`, equal to the base | `c2ce805d2534195e`, equal to the base |
| `test_broker` run again | 30 of 30 pass, CPU build | 3 of 3 pass in each of the CUDA and CPU builds |
| Relay stages, copied host memory with GPU rings | pass, no starvation | pass, no starvation |
| Relay stages, mapped host memory | pass, clean counters | pass, no starvation |

Two mutation probes on the RTX 5090, each with the source restored and compared afterwards:

- **Fixed window.** With the manager changed to open a window only when a whole batch fits, `test_broker` fails. Every puller holds 12000 samples, the radios' lead, and no producer completes a window.
- **Release rule.** With the pullers changed to free samples that a reading node has not passed, `test_broker` fails. The producers stop with "window of node … starts before the samples kept for it".

`tests/core/test_window_time.cpp` checks the CPU reference decision without a broker, including the three limits, that a held window changes nothing, that the node clock and the link clocks stay equal, and that windows follow clocks raised on other threads.

## Limits

- `take_effect_at_slot` still counts windows, and windows differ in length. A time of effect in samples is not implemented.
- No live radio run has used this change.
- ThreadSanitizer does not reach the CUDA-only paths.
