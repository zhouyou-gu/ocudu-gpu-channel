# Reading a window on the GPU

## Decision

A TX port writes its IQ samples in sequence number order. The channel state
manager selects the first sequence number and length for one receiving node.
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
   logical capacity per TX port for the receiving node. The wrap extension
   belongs to storage and is excluded from the capacity.
2. The puller writes the TX ring. With separate GPU memory it finishes
   copying the new blocks, including the repeated prefix, before publishing
   the arrival clock. With direct mapped access the GPU reads TX storage.
3. The manager uses all arrival clocks, including those of pruned links,
   the batch limit and RX space to select a window. The broker checks for
   sequence gaps. It leaves active samples in their rings.
4. The filtering and delay history kernels use the original source index
   of the edge. Both start at the ring base plus the window's 64-bit
   starting sequence number modulo that ring's capacity. Pruning changes
   the list of active edges and leaves the source identities fixed.
5. After GPU work finishes, the manager advances the receiving node's
   clock. A puller only reuses positions passed by every reader. The
   broker releases ring bindings after all workers stop.

## Scope

This applies to the broker's GPU filter path with copied input or direct
mapped input. CPU filtering, explicitly packed mapped input, and clients
that already supply a selected sample range keep their current interfaces.
CPU calculations of omitted interference power and signal power for
SNR-based noise still read the samples they need. A port shared with a CPU
consumer retains the same arrival and release rules.

## Checks

The `gpu_indexed_windows` test compares the GPU output with independently
generated windows. It covers unequal capacities, wraparound, a start above
2³², pruning and reactivation, delay history and SNR-based noise. The
fingerprint tool also binds TX rings, with capacity set to one batch plus
one sample so that successive windows cross the end of each ring.

On 2026-12-15 all 162 fingerprints matched revision `c7c3ed7` on the
RTX 5090. All 17 tests passed in each CPU, ThreadSanitizer and CUDA build.
Compute Sanitizer reported zero errors and zero leaked bytes for
`gpu_indexed_windows`.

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
