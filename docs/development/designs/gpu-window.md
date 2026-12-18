# Reading a window on the GPU

## Decision

A TX port writes its IQ samples in sequence number order. The node clock
gives the first sequence number. The GPU launcher selects the length
for each receiving node from the TX arrival clocks and the window limit.
The GPU uses that same first number for every active edge into the node.
The broker no longer has to locate each active edge's samples for filtering.

For example, suppose two TX rings hold 1000 and 700 samples. At sequence
number 1990 the GPU starts at positions 990 and 590. The next 20 samples
cross the end of the first ring. They remain contiguous because the ring
repeats its first samples in the wrap extension. A different receiving node
uses its own sequence number with the same rings.

## Ownership and ordering

1. At startup the broker gives the CUDA backend the storage and capacity
   of each source TX ring. The backend records one GPU address and one
   logical capacity per TX port for the receiving node. This capacity includes
   the unread queue and `tx_history_samples()` extra samples. The wrap extension
   belongs to storage and is excluded from the capacity.
2. The puller writes the TX ring. With separate GPU memory it finishes
   copying the new blocks, including the repeated prefix, before publishing
   the arrival clock. With direct mapped access the GPU reads TX storage.
3. The broker reserves space up to the manager's limit and checks for
   sequence gaps. The manager publishes channel changes due at this boundary.
   The GPU launcher selects the minimum of the limit and the available
   counts across all TX ports, including those of pruned edges. It uses the
   latest published state for the entire window.
4. The GPU channel kernel reads current and earlier samples from the
   transmitting port's ring using the edge's original source index. It
   computes the start position once from the 64-bit window start modulo
   the logical capacity. For a tap that reads before position zero it
   adds the capacity once. Pruning changes only the active edge list.
5. After GPU work finishes, the manager advances the receiving node's
   clock. A puller retains the required history before the earliest reader's
   clock and reuses older positions. The broker releases ring bindings after
   all workers stop.

## Reactivation

Each indexed TX port reserves the maximum supported tap delay plus the
interpolation length, even when pruning is disabled. This is 1,023 plus
eight samples in the current implementation. All readers share this
history. The configured queue size still bounds the unread samples.

The edge stores the first valid sample index. A structural profile change
moves this boundary to the current channel time, including during pruning.
Gain and phase changes leave it in place. Reads before this boundary or
after the window contribute zero. One edge changing its profile leaves
the samples available to all other readers of that port.

On reactivation the kernel uses the same port and clock as on an active
edge. No restoration or per-window history update kernel is needed.
The clock supplied by the manager determines both the valid history
and the time used for fading.

## Scope

This applies to the broker's indexed GPU path with separate GPU rings or
directly mapped TX storage. Clients supplying explicit windows have no
persistent ring. After the GPU finishes, the backend retains one input
suffix per original source port for each receiving node. It keeps this
suffix even while all edges from a source are pruned. Host convolution
for mixed chains and the CPU reference keep their own history.
CPU calculations of omitted interference power and signal power for
SNR-based noise still read the samples they need.

## Checks

The `gpu_indexed_windows` test compares the GPU output with independently
generated windows. It covers unequal capacities, wraparound, a start above
2³², reactivation across a ring boundary, a profile change during pruning
and SNR-based noise. With pruning disabled it also evaluates integer
and fractional taps on an independently generated signal across short
windows and compares every sample. The fingerprint tool reserves one batch plus one
sample beyond the required history to exercise wraparound.

On 2026-12-15 all 162 fingerprints matched revision `c7c3ed7` on the
RTX 5090. All 17 tests passed in each CPU, ThreadSanitizer and CUDA build.
Compute Sanitizer reported zero errors and zero leaked bytes for
`gpu_indexed_windows`.

### Shared history validation

On 2026-12-15, the comparison used the working tree immediately before
and after removing the GPU delay lines. Both versions included the same
pruning and reactivation changes above `858a3cc`.

- The RTX 5090 matched all 162 output fingerprints. CPU, CUDA and
  ThreadSanitizer builds passed 17/17 tests each. All nine stages of the
  CUDA sequence passed with separate GPU rings.
- The DGX Spark matched all 189 output fingerprints. Both mapped and
  copied inputs passed relay stages 3 through 9 without receive starvation.
  CPU and CUDA builds passed 16/17 tests each. Both baseline builds
  reproduced the same [CPU equality failure](../../issues/0013-spark-cpu-iq-equality.md).
- Compute Sanitizer found no errors or leaked bytes for
  `test_broker gpu_indexed_windows` on either GPU.

On the Spark, `sizeof(DeviceLinkState)` fell from 15,752 to 7,504 bytes.
The removed array held 1,031 complex samples of eight bytes each.
Before the change, indexed ports reserved history only with pruning
enabled. Without pruning the new design adds 8,248 bytes per TX ring
for every memory copy of that ring. With pruning enabled it reuses the
existing reservation. Count each port once across all receiving nodes.

The synthetic timing comparison on the Spark (GB10, Cortex-X925/A725)
used CUDA with two transmitting and two receiving ports at 23.04 MS/s,
a tap delay of 5.25 samples, path loss, a 100 Hz carrier frequency
offset and receiver noise. Each case used 100 warm-up windows and
three trials of 2,000 measured windows each. The table gives the
median of the three 99th percentiles for processing a 23,040-sample
window. This interval excludes the initial transfer into the TX ring.
The four-edge case alternated all edges between active and pruned
on consecutive windows.

| Input | Edges changing state per window | Previous (µs) | Shared TX history (µs) |
|---|---:|---:|---:|
| Mapped | 0 | 51.09 | 41.12 |
| Mapped | 4 | 85.60 | 50.91 |
| Copied | 0 | 60.48 | 57.57 |
| Copied | 4 | 105.23 | 68.33 |

The full sweep included 11,520-sample windows and single-edge changes.
All 120,000 measured windows per version finished within their signal
duration including the input transfer. This test covers the processor
and excludes live radio delivery.

### Two-cell timing check

Stage 6 of `scripts/remote/gpu-test-sequence.sh` uses two gNBs and two UEs
at 23.04 MS/s on the CUDA backend. The broker and sources operate for
six seconds and the sinks for five. Serving links apply TDL, path loss,
phase, CFO and AWGN. Intercell links apply TDL, path loss and phase.
The host used an Intel Core Ultra 9 285K and a GeForce RTX 5090.

The relay checks data integrity and received power. The strict timing
check also requires zero receive starvations. The table shows the
starvation count in each repeated two-cell trial.

| Input on the RTX 5090 | Previous revision `c7c3ed7` | GPU indexing |
|---|---:|---:|
| Separate GPU memory (default) | 0 | 0 |
| Forced mapped host memory | 7, 4 | 7, 2 |

The initial full sequence also recorded five starvations with forced
mapped memory and zero with the default. Both revisions missed the
timing target with mapped memory. These synthetic checks establish
neither a speedup nor live radio timing.
