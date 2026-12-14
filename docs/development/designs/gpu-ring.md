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
| `gpu_sequence` of a port | puller writes, producers read | The sequence number up to which the port's samples are in the GPU ring. A producer takes it as the end of the samples it may use. |
| `process_window` | producer | Fills the source pointer table of the device kernels with pointers into the GPU rings. It packs nothing and copies no input samples. |
| `release_gpu_rings()` | broker end | Frees the GPU rings before the TX rings are freed. |

### Order in the puller

1. The message is pushed into the TX ring under the ring's mutex. `IqRing::stored()` names the blocks of storage the message now occupies, with their repeats in the wrap extension.
2. Each block is copied to the GPU ring. The call returns when the samples are in GPU memory.
3. `gpu_sequence` is set to the ring's frontier, and the consuming producers are notified.

A producer therefore never opens a window on samples that are not yet in the GPU ring. Only the puller frees storage of its TX ring, so the blocks it copies stay in place.

### The window of a node

A node's window starts at the node clock on each source ring and has the node's own sample count ([Window time](window-time.md)). The backend finds the GPU ring by the address of the window's samples and adds the same offset to the GPU ring's start. Two nodes that read one TX port read two ranges of one GPU ring.

### What stays on the CPU

The TX ring stays the reference copy. Noise folding, the per-source power for `snr_db` noise and wire capture read it. Delay lines stay per edge on the GPU, so the output is bit-identical to the copy inside the call that GPU rings replaced, and to mapped host memory.

### Nodes without GPU ring input

- With mapped host memory (`cuda_host_memory: zero_copy`, or `auto` on an integrated GPU) the kernels read the TX ring in place. No node reads a GPU ring, and the backend refuses to register one.
- A node on host staging shapes its input on the CPU and reads the TX ring. A TX port that feeds only such nodes has no GPU ring. A TX port that feeds both kinds of node has one, and every node that reads the port takes `gpu_sequence` as the end of its samples.
- The CPU backend has no GPU memory and no GPU ring.

### Callers without a broker

A node that reads GPU rings refuses a window whose input samples lie in no GPU ring. A caller that drives a processor directly therefore registers its input buffers and copies them before each window. The tests use `ocgtest::run_window`; the bench and the fingerprint tool keep one buffer per TX port, as the broker keeps one TX ring.

## Limits

- Pruning does not save the copy of a pruned source. The puller copies before any node decides which edges are active.
- A node on the device kernel path takes at most 128 source ports under copied host memory, the size of the source pointer table. A larger node is refused at start. Before GPU rings such a node was served by the copy inside the call.
- `OCG_BROKER_FEWER_COPIES=0` is refused when the broker has a GPU ring. That knob copies windows out of the TX rings.
- Every puller of a port with a GPU ring calls CUDA, one copy and one wait per message. The report gives the measured time of that copy and its effect on the time of a call.
- On the DGX Spark, copied host memory with GPU rings is slower than the default mapped host memory.
- A run of the threaded bench with GPU rings can hang under `nsys profile --trace=cuda`, inside the trace library ([issue 24](../../issues/0024-nsys-trace-gpu-ring-hang.md)).

## Checks

- `tests/core/test_ring.cpp`: random pushes, views and discards on rings with a wrap extension, against a second buffer that is updated only through `stored()`.
- `tests/core/test_broker.cpp`, `gpu_ring_relay_bit_identical` (CUDA build): the relayed stream with copied host memory and GPU rings equals the stream with mapped host memory, over windows that wrap in the TX rings, for a topology with every node on the device kernel path and for one with a node on host staging. The same scenario checks which nodes read GPU rings, that a window with input outside every GPU ring is refused, and that `OCG_BROKER_FEWER_COPIES=0` is refused.
- `scripts/remote/fingerprint.sh`: on a discrete GPU every CUDA case reads its input from GPU rings. `FINGERPRINT_HOST_MEMORY=zero_copy` adds the same cases with mapped host memory, and on an integrated GPU `FINGERPRINT_HOST_MEMORY=copy` adds them with GPU rings.
- `scripts/remote/gpu-test-sequence.sh` with `GPU_SEQUENCE_GPU_RING=1`: every relay stage but the AWGN stage must set GPU rings up and copy messages to them.
