# GPU ring per TX port

Status: implemented. With copied host memory it is the only input of the nodes on the device kernel path; it has no switch. It was first added behind `runtime.cuda_gpu_ring`, measured against the copy inside the call ([performance report](../../reports/performance/2026-12-11-gpu-ring/README.md)), and then made the single path. The key and the copy inside the call are removed.

## Problem

Before GPU rings, with copied host memory, the input samples of a window reached the GPU inside the receiving node's call. The call packed one window per source into pinned memory and copied it to the GPU on the node's CUDA stream.

- A TX port that fed several receiving nodes was packed and copied once per node and window, although every node reads the same samples of that port.
- The packing and the copy were part of the time of the call, which must fit within the window. At high fan-in they were most of it ([CUDA host preparation](../../reports/performance/2026-11-24-cuda-prep-threads/README.md), [measured boundaries](../../reports/performance/measured-boundaries.md)).

Nothing was copied between receiving nodes. Each node copied its own window from the TX ring.

## Design

A **GPU ring** is a ring in GPU memory that holds the samples of a TX port's ring at the same positions. There is one per TX port that a node reading GPU rings has an edge from. The unit that moves to the GPU is the port's IQ stream, not a node's window.

| Part | Thread | What it does |
|---|---|---|
| TX ring with wrap extension (`IqRing`) | puller | Storage past the end of the ring repeats the ring's first samples. A window that wraps is then one block of storage. The extension is as long as the longest window. |
| `reads_gpu_ring(node)` | broker start | True for a node on the device kernel path under copied host memory. The broker gives a GPU ring to every TX port that such a node has an edge from. |
| `register_gpu_ring(storage)` | broker start | Pins the TX ring's storage, allocates GPU memory of the same size and creates one CUDA stream for the copies. |
| `copy_to_gpu_ring(samples)` | puller | Copies one block of the TX ring's storage to the same position of the GPU ring and waits for the copy. |
| Arrival clock | puller writes, manager reads | Counts samples available in the TX ring and its GPU copy. |
| `bind_tx_rings(node, lanes)` | broker start | Records the address and logical capacity of each source ring once per receiving node. |
| `process_window` | producer | Gives the GPU the node’s starting sequence number and the ring table. The channel kernel reads the window and earlier samples from the same port. |
| `release_gpu_rings()` | broker end | Frees the GPU rings before the TX rings are freed. |

### Order in the puller

1. The message is pushed into the TX ring under the ring's mutex. `IqRing::stored()` names the blocks of storage the message now occupies, with their repeats in the wrap extension.
2. Each block is copied to the GPU ring. The call returns when the samples are in GPU memory.
3. The puller advances the arrival clock to the end of the message and notifies the producers.

A producer therefore never opens a window on samples that are not yet in the GPU ring. Only the puller frees storage of its TX ring, so the blocks it copies stay in place.

### The window of a node

The [node clock](window-time.md) gives the starting sequence number. The GPU launcher selects the length up to the limit set by the manager. The [GPU](gpu-window.md) locates the first sample at `start % capacity` in each source ring. Receivers sharing a TX port use the same ring with their own start and length.

### What stays on the CPU

The TX ring stays the reference copy. Wire capture reads the host copy. With indexed GPU launches, the launcher reads the bound rings for `snr_db` noise on active edges. The manager uses configured TX powers for noise folding without reading the rings. The GPU reads earlier samples from the same port ring as the current window. The broker retains the full [delay history](gpu-window.md#reactivation) before the earliest reader even with pruning disabled.

### Nodes without GPU ring input

- With mapped host memory the kernels index the TX ring directly where the device supports direct access. Otherwise the backend packs windows in mapped memory. Neither path allocates a separate GPU ring.
- A node on host staging reads the TX ring on the CPU. When a TX port also feeds a GPU ring, all its readers wait for the arrival clock to advance after the copy.
- The CPU backend has no GPU memory and no GPU ring.

### Callers without a broker

A direct client that supplies sample ranges registers its TX buffers and copies them before processing. The backend rejects ranges outside the registered buffers. Clients binding indexed rings include `tx_history_samples()` in each capacity and retain that many samples before the earliest reader. The fingerprint tool adds one batch plus one sample to this history to exercise wraparound.

## Limits

- Pruning does not save the copy of a pruned source. The puller copies before any node decides which edges are active.
- A node on the device kernel path takes at most 128 source ports under copied host memory, the size of the source pointer table. A larger node is refused at start. Before GPU rings such a node was served by the copy inside the call.
- `OCG_BROKER_FEWER_COPIES=0` is refused when the broker has a GPU ring. That knob copies windows out of the TX rings.
- Every puller of a port with a GPU ring calls CUDA, one copy and one wait per message. The report gives the measured time of that copy and its effect on the time of a call.
- On the DGX Spark, copied host memory with GPU rings is slower than the default mapped host memory.
- A run of the threaded bench with GPU rings can hang under `nsys profile --trace=cuda`, inside the trace library ([issue 24](../../issues/0024-nsys-trace-gpu-ring-hang.md)).

## Checks

- `tests/core/test_ring.cpp`: random pushes, views and discards on rings with a wrap extension, against a second buffer that is updated only through `stored()`.
- In `tests/core/test_broker.cpp`, `gpu_indexed_windows` compares indexed reads with independently generated windows across ring boundaries, pruning and reactivation. It uses unequal capacities and a 64-bit starting index.
- `gpu_ring_relay_bit_identical` compares the relayed IQ with copied and mapped host memory for two 2×2 nodes and a topology with host staging. The broker also checks source retention during noise folding in `pruned_links_are_still_waited_for`.
- `scripts/remote/fingerprint.sh`: on a discrete GPU every CUDA case reads its input from GPU rings. `FINGERPRINT_HOST_MEMORY=zero_copy` adds the same cases with mapped host memory, and on an integrated GPU `FINGERPRINT_HOST_MEMORY=copy` adds them with GPU rings.
- `scripts/remote/gpu-test-sequence.sh` with `GPU_SEQUENCE_GPU_RING=1`: every relay stage but the AWGN stage must set GPU rings up and copy messages to them.
