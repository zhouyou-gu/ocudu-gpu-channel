# GPU ring per TX port

Status: implemented behind `runtime.cuda_gpu_ring`, off by default. The measurements are in the [performance report](../../reports/performance/2026-12-11-gpu-ring/README.md).

## Problem

With copied host memory, the input samples of a window reach the GPU inside the receiving node's call. The call packs one window per source into pinned memory and copies it to the GPU on the node's CUDA stream.

- A TX port that feeds several receiving nodes is packed and copied once per node and window, although every node reads the same samples of that port.
- The packing and the copy are part of the time of the call, which must fit within the window. At high fan-in they are most of it ([CUDA host preparation](../../reports/performance/2026-11-24-cuda-prep-threads/README.md), [measured boundaries](../../reports/performance/measured-boundaries.md)).

Nothing is copied between receiving nodes. Each node copies its own window from the TX ring.

## Design

A **GPU ring** is a ring in GPU memory that holds the samples of a TX port's ring at the same positions. There is one per TX port that an edge reads. The unit that moves to the GPU is the port's IQ stream, not a node's window.

| Part | Thread | What it does |
|---|---|---|
| TX ring with wrap extension (`IqRing`) | puller | Storage past the end of the ring repeats the ring's first samples. A window that wraps is then one block of storage. The extension is as long as the longest window. |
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

A node's window starts at the node's own cursor into each source ring and has the node's own sample count, as before. The backend finds the GPU ring by the address of the window's samples and adds the same offset to the GPU ring's start. Two nodes that read one TX port read two ranges of one GPU ring.

### What stays on the CPU

The TX ring stays the reference copy. Noise folding, the per-source power for `snr_db` noise and wire capture read it. Delay lines stay per edge on the GPU, so the output is bit-identical to the default path.

## Limits

- Pruning does not save the copy of a pruned source. The puller copies before any node decides which edges are active.
- The option is refused with mapped host memory (`cuda_host_memory: zero_copy`, or `auto` on an integrated GPU). There the kernels already read the TX ring in place.
- The option is refused when any node uses host staging. That node shapes its input on the CPU and reads nothing from a GPU ring.
- The option is refused with the CPU backend, which has no GPU memory.
- A node takes at most 128 sources from GPU rings, the size of the source pointer table.
- Every puller now calls CUDA, one copy and one wait per message. The report gives the measured time of that copy and its effect on the time of a call.
- The option is for a discrete GPU. On the DGX Spark, forcing copied host memory to use it made the calls slower than the default mapped host memory.
- A run of the threaded bench with the option on can hang under `nsys profile --trace=cuda`, inside the trace library. The report gives the counts and the stacks.

## Checks

- `tests/core/test_ring.cpp`: random pushes, views and discards on rings with a wrap extension, against a second buffer that is updated only through `stored()`.
- `tests/core/test_broker.cpp`, `gpu_ring_relay_bit_identical` (CUDA build): the relayed stream with the option on equals the stream with it off, over windows that wrap in the TX rings. The same scenario checks the three refusals at the backend.
- `tests/core/test_config.cpp`: the option is a configuration error with the CPU backend.
- `scripts/remote/fingerprint.sh` with `FINGERPRINT_GPU_RING=1`: every CUDA fingerprint case with its input read from GPU rings.
