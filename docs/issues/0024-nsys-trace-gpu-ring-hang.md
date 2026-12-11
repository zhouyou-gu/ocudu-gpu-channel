# #24: nsys trace hangs the threaded bench when the GPU ring is on

GitHub: [#24](https://github.com/zhouyou-gu/ocudu-gpu-channel/issues/24) · Status snapshot: **Open**, 2026-12-11. GitHub carries the current status.

**Component:** bench (`ocudu-gpu-channel-bench`) under the trace step of `scripts/remote/perf-fanin-sweep.sh`

**Platform:** RTX 5090, Intel Core Ultra 9 285K, CUDA 12.8.1, Nsight Systems 2024.6.2 (`libcupti.so.12.8`)

**Category:** Measured limitation of a diagnostic tool

## Observed and expected behavior

A 2 s bench run under `nsys profile --trace=cuda` sometimes never ends when the bench runs one thread per node and its nodes read GPU rings (`OCG_BENCH_THREADS=1 OCG_BENCH_PACE=1`, and `OCG_BENCH_GPU_RING=1` at the revisions where GPU rings were an option). Since GPU rings became the only input of copied host memory, every threaded bench run with the CUDA backend on a discrete GPU is such a run. All bench threads stay busy and the GPU is idle. In a sweep, the trace runs of `one-to-n_N16` and `m-to-n_M16_N2` hung until they were stopped by hand. The timed runs of the same topologies ended normally.

The traced run ends after its 2 s like the untraced run.

## Reproduction and scope

`one-to-n_N16` (one gNB, 16 UEs, 23.04 MHz, 1 ms windows, CUDA backend), 2 s per run, 45 s limit per run, bench started under a debugger:

| Bench | Trace tool | Runs | Runs that did not end |
|---|---|---:|---:|
| GPU ring on, threads | on | 30 | 4 |
| GPU ring on, threads, after the bench lock change | on | 30 | 8 |
| GPU ring on, threads | on, `--cuda-flush-interval=10000` | 30 | 3 |
| GPU ring on, threads | off | 60 | 0 |
| `cacb1b9` (no GPU ring), threads, `one-to-n_N32` | on | 30 | 0 |

The broker does not run under the trace tool. No hang was seen in any untraced run, in the unit tests or in the relay stages.

## Findings and unknowns

The thread stacks are the same in every hung run that was inspected:

- One node thread is in `cudaEventRecord`. From there the trace library calls back into the CUDA driver and waits for a write lock (`pthread_rwlock_wrlock`).
- The 17 threads that copy to the GPU rings are in `cudaMemcpyAsync`, inside the trace library, in a `sched_yield` loop.
- The other node threads are in `cudaEventRecord`, inside the trace library, in the same loop.
- No thread waits in the emulator's code.

The cause inside the trace library is not known. The stacks fit a lock order problem between the trace library and the driver, but the library has no symbols and this was not confirmed. It is not known which property of the GPU ring copies triggers it (their own CUDA streams, the registered host memory, or the extra threads). A newer Nsight Systems version was not tried. A time limit for the trace step of the sweep script was set aside by the user on 2026-12-11.

## Closure checks

Either the traced run of the threaded bench with the GPU ring ends in 60 of 60 runs, or the sweep script gives a stuck trace run a time limit and reports it as a failed step, and the limit is documented.

## Evidence

[GPU ring report](../reports/performance/2026-12-11-gpu-ring/README.md), section on the trace runs. Raw logs and stacks are in ignored validation storage (`validation/gpu-ring-prototype-20261211/logs/hang-repro-*.txt`).

[Issue index](README.md)
