# GPU ring per TX port, 11 December 2026

With `runtime.cuda_gpu_ring: true`, each TX port's samples are copied to the GPU once, by the port's puller, into a [GPU ring](../../../development/designs/gpu-ring.md). A node's call then packs nothing and copies no input samples. This page gives the measured time of a call with the option off and on, the time of the copy to the GPU ring, and the checks that the output is unchanged.

The option was off by default when these runs were made, and it was refused with the CPU backend, with mapped host memory and when a node used host staging.

```{note}
Later on the same day the GPU ring became the only input of copied host memory for nodes on the device kernel path. The key `runtime.cuda_gpu_ring` and the copy inside the call were removed. In this report, "on" is what the emulator does now and "off" is the removed path. [After the option became the single path](#after-the-option-became-the-single-path) repeats the bench rows at that revision.
```

## Summary

- **Output.** With the option on, all 27 CUDA fingerprint cases equal the default CUDA fingerprints, on both machines. The default listing of 135 fingerprints is identical to the listing of `cacb1b9`, the revision before this change.
- **Bench, RTX 5090, calls one after another.** The median, the p99 and the p99.9 of the time of a call fell in all 23 topologies. The median fell from 50 µs to 42 µs for one source and from 232 µs to 60 µs for 16 sources.
- **Bench, RTX 5090, one thread per node at the 1 ms rate.** The p99 and the p99.9 of a call fell in all 23 topologies. The median fell in 22 and rose in `one-to-n_N64`, where neither run kept the rate. With the option on, every topology of up to 18 nodes kept the 1 ms rate, one of them one call short. With it off, three of them fell 4 % to 14 % short.
- **Broker, RTX 5090.** The median time of a call fell by 10 µs to 40 µs for every node on the device kernel path. Every stage ran without starvation with the option off and on.
- **Broker, DGX Spark.** The option makes the calls slower there. The Spark's default is mapped host memory, where the kernels already read the TX ring in place, so the copy to the GPU ring is added work.
- **Cost.** One copy per message and TX port in the puller: 13 µs to 19 µs median in the bench and 20 µs median in the broker on the RTX 5090.
- **Trace tool.** The threaded bench with the option on did not end in 4 of 30 and 8 of 30 runs under `nsys profile --trace=cuda`. It ended in 60 of 60 runs without the trace tool. Every stuck thread was inside the trace library.

## Setting

| | RTX 5090 workstation | DGX Spark |
|---|---|---|
| CPU | Intel Core Ultra 9 285K | NVIDIA GB10 |
| GPU | NVIDIA GeForce RTX 5090 | GB10 integrated GPU |
| Host memory, option off | copied (`auto`) | mapped (`auto`) |
| Host memory, option on | copied | copied (`cuda_host_memory: copy`) |

All runs use the CUDA backend, a 23.04 MHz sample rate and windows of 23 040 samples (1 ms). "Off" is the default path. "On" is `runtime.cuda_gpu_ring: true` in the broker and `OCG_BENCH_GPU_RING=1` in the bench.

## Bench: fan-in sweep on the RTX 5090

`scripts/remote/perf-fanin-sweep.sh 10` runs 23 generated topologies for 10 s each.

- `one-to-n_N<n>`: one gNB and `n` UEs, with an edge in each direction between the gNB and every UE. The gNB has `n` sources and each UE has one.
- `m-to-n_M<m>_N<n>`: `m` gNBs and `n` UEs, with an edge in each direction between every gNB and every UE. Each gNB has `n` sources and each UE has `m`.
- `tdl-a_E<e>`: `e` edges with the 23-tap TDL-A profile and fading.

The one-to-N and M-to-N edges use the model `cuda_mvp`, a one-tap `tdl` step followed by a phase step and a CFO step. Every node is on the device kernel path. A row holds the calls of all nodes of its topology. In a one-to-N row the median is therefore a UE's call with one source, and the p99 is the gNB's call with `n` sources.

The "off" columns are revision `cacb1b9`, run by the sweep script (`PERF_FANIN_REVISION=cacb1b9`). The "on" columns are the timed bench step of the same script, run on the same topology files with `OCG_BENCH_GPU_RING=1` and without the trace step that the script runs after each topology ([trace runs](#trace-runs-that-did-not-end)). With the option on, the bench copies each source's window to its GPU ring outside the timed call, as the puller does in the broker, and reports that copy in its own columns.

All times are in µs. "Call" is the wall time of one call (`model_mix_latency`). "Packing" is `host_prep_us` and "Input copy" is `h2d_us` of the default path, the two parts the option removes from the call.

### Calls one after another

| Topology | Call p50, off | Call p50, on | Call p99, off | Call p99, on | Call p99.9, off | Call p99.9, on | Packing p50, off | Input copy p50, off | Ring copy p50 | Ring copy p99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `one-to-n_N1` | 50.3 | 42.2 | 52.3 | 44.0 | 63.9 | 47.8 | 3.4 | 12.5 | 12.8 | 14.1 |
| `one-to-n_N2` | 50.9 | 42.3 | 68.8 | 44.2 | 72.9 | 47.5 | 3.6 | 12.7 | 13.1 | 14.1 |
| `one-to-n_N4` | 52.6 | 42.3 | 113.8 | 44.4 | 116.9 | 48.4 | 4.2 | 12.8 | 13.2 | 14.1 |
| `one-to-n_N8` | 52.7 | 44.1 | 141.8 | 50.3 | 145.3 | 61.3 | 3.6 | 12.7 | 13.4 | 14.2 |
| `one-to-n_N16` | 52.9 | 44.4 | 245.3 | 59.9 | 258.1 | 61.3 | 3.6 | 12.8 | 13.3 | 14.2 |
| `one-to-n_N32` | 53.1 | 44.6 | 444.4 | 75.4 | 458.0 | 77.1 | 3.6 | 12.9 | 13.3 | 14.2 |
| `one-to-n_N64` | 53.3 | 45.1 | 839.5 | 107.8 | 987.1 | 114.9 | 3.7 | 13.1 | 13.3 | 14.4 |
| `m-to-n_M2_N2` | 68.5 | 42.2 | 70.4 | 44.4 | 74.1 | 49.0 | 6.9 | 24.9 | 13.4 | 14.1 |
| `m-to-n_M2_N4` | 69.3 | 42.8 | 96.3 | 45.8 | 98.2 | 49.1 | 7.1 | 26.3 | 13.4 | 14.1 |
| `m-to-n_M2_N8` | 69.9 | 44.2 | 142.9 | 49.0 | 146.2 | 60.0 | 6.9 | 26.1 | 13.2 | 14.1 |
| `m-to-n_M2_N16` | 69.7 | 44.8 | 244.9 | 60.6 | 251.4 | 64.2 | 7.0 | 25.7 | 13.2 | 14.4 |
| `m-to-n_M4_N2` | 69.3 | 42.6 | 96.4 | 44.8 | 100.6 | 48.8 | 7.0 | 26.2 | 13.1 | 14.1 |
| `m-to-n_M4_N4` | 94.7 | 43.2 | 98.2 | 46.6 | 198.7 | 51.6 | 13.8 | 39.1 | 13.6 | 14.1 |
| `m-to-n_M4_N8` | 96.2 | 44.8 | 145.5 | 48.4 | 149.1 | 51.1 | 14.2 | 39.5 | 13.4 | 14.2 |
| `m-to-n_M4_N16` | 95.2 | 45.2 | 244.4 | 60.9 | 250.3 | 64.0 | 13.8 | 39.2 | 13.2 | 14.5 |
| `m-to-n_M8_N2` | 69.6 | 43.7 | 144.3 | 47.2 | 146.9 | 51.4 | 6.9 | 26.2 | 13.4 | 14.2 |
| `m-to-n_M8_N4` | 96.2 | 44.6 | 146.6 | 48.4 | 152.5 | 51.9 | 14.2 | 39.6 | 13.2 | 14.2 |
| `m-to-n_M8_N8` | 132.6 | 46.7 | 146.6 | 49.6 | 151.8 | 53.5 | 27.8 | 61.3 | 13.2 | 14.2 |
| `m-to-n_M16_N2` | 69.4 | 44.8 | 244.9 | 63.3 | 252.1 | 69.2 | 6.9 | 25.5 | 13.3 | 14.2 |
| `m-to-n_M16_N4` | 95.6 | 45.6 | 244.8 | 61.4 | 253.3 | 64.3 | 13.9 | 39.4 | 13.3 | 14.1 |
| `m-to-n_M16_N16` | 231.7 | 60.3 | 263.7 | 67.2 | 304.8 | 105.7 | 58.9 | 116.9 | 13.6 | 15.0 |
| `tdl-a_E2` | 100.9 | 83.1 | 106.5 | 86.1 | 108.9 | 89.9 | 7.8 | 12.7 | 13.1 | 13.9 |
| `tdl-a_E16` | 99.5 | 83.6 | 198.4 | 109.4 | 204.3 | 110.9 | 3.5 | 12.9 | 13.3 | 14.2 |

With the option off, the time of a call grows with the number of its sources, since each source is packed and copied in the call. With the option on, the growth that remains is kernel time. The time of the copy to the GPU ring does not depend on the topology, since it is always one window of one TX port, 184 kB.

### One thread per node at the 1 ms rate

| Topology | Calls, off | Calls, on | Call p50, off | Call p50, on | Call p99, off | Call p99, on | Call p99.9, off | Call p99.9, on | Packing p50, off | Input copy p50, off | Ring copy p50 | Ring copy p99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `one-to-n_N1` | 20000 | 20000 | 58.0 | 46.9 | 66.5 | 61.2 | 86.1 | 80.8 | 3.6 | 13.7 | 14.7 | 20.9 |
| `one-to-n_N2` | 30000 | 30000 | 68.4 | 49.8 | 94.1 | 92.8 | 136.7 | 110.6 | 3.6 | 15.6 | 13.9 | 27.3 |
| `one-to-n_N4` | 50000 | 50000 | 67.5 | 48.9 | 152.7 | 120.5 | 245.3 | 187.7 | 3.6 | 13.5 | 13.7 | 24.6 |
| `one-to-n_N8` | 90000 | 90000 | 129.0 | 50.2 | 233.0 | 159.1 | 313.7 | 279.8 | 4.1 | 25.9 | 14.1 | 33.9 |
| `one-to-n_N16` | 170000 | 170000 | 144.2 | 53.7 | 325.5 | 157.3 | 473.5 | 269.8 | 3.9 | 20.1 | 13.9 | 26.9 |
| `one-to-n_N32` | 159235 | 197937 | 54.0 | 50.8 | 448.7 | 103.1 | 700.0 | 259.0 | 3.6 | 13.1 | 14.9 | 32.2 |
| `one-to-n_N64` | 155605 | 188781 | 54.5 | 69.1 | 844.9 | 158.6 | 1150.2 | 381.2 | 3.7 | 13.1 | 19.0 | 69.6 |
| `m-to-n_M2_N2` | 40000 | 40000 | 75.2 | 49.7 | 116.0 | 100.1 | 206.2 | 183.0 | 7.2 | 24.9 | 13.9 | 32.1 |
| `m-to-n_M2_N4` | 60000 | 60000 | 98.4 | 47.6 | 199.3 | 117.1 | 307.7 | 191.0 | 7.6 | 26.8 | 14.1 | 28.9 |
| `m-to-n_M2_N8` | 100000 | 100000 | 138.8 | 52.3 | 367.5 | 168.6 | 489.9 | 284.9 | 7.6 | 27.4 | 14.0 | 47.4 |
| `m-to-n_M2_N16` | 154078 | 179999 | 73.6 | 56.0 | 321.7 | 153.6 | 619.1 | 275.7 | 7.1 | 26.0 | 14.0 | 27.8 |
| `m-to-n_M4_N2` | 60000 | 60000 | 92.2 | 50.1 | 193.1 | 140.8 | 358.1 | 219.2 | 14.1 | 34.3 | 13.7 | 30.2 |
| `m-to-n_M4_N4` | 80000 | 80000 | 206.9 | 53.1 | 281.2 | 147.1 | 344.8 | 227.2 | 15.3 | 62.0 | 14.1 | 39.1 |
| `m-to-n_M4_N8` | 120000 | 120000 | 283.6 | 54.0 | 494.1 | 158.4 | 624.4 | 257.2 | 16.8 | 66.6 | 14.2 | 38.6 |
| `m-to-n_M4_N16` | 124783 | 187925 | 114.7 | 49.7 | 452.6 | 101.2 | 1094.5 | 313.6 | 14.4 | 39.5 | 14.6 | 31.6 |
| `m-to-n_M8_N2` | 100000 | 100000 | 105.6 | 51.7 | 327.4 | 162.0 | 482.3 | 278.4 | 10.2 | 42.4 | 14.1 | 36.2 |
| `m-to-n_M8_N4` | 120000 | 120000 | 226.0 | 54.3 | 411.7 | 175.8 | 575.9 | 287.4 | 30.0 | 71.6 | 13.8 | 29.2 |
| `m-to-n_M8_N8` | 153707 | 160000 | 884.2 | 59.5 | 1494.0 | 198.7 | 2103.7 | 332.0 | 33.6 | 129.7 | 14.4 | 35.0 |
| `m-to-n_M16_N2` | 155375 | 180000 | 74.0 | 54.4 | 325.2 | 162.8 | 572.0 | 281.7 | 7.2 | 26.0 | 13.7 | 26.2 |
| `m-to-n_M16_N4` | 125901 | 190265 | 116.8 | 49.4 | 456.9 | 101.9 | 1147.5 | 316.4 | 14.7 | 39.6 | 15.3 | 40.3 |
| `m-to-n_M16_N16` | 84144 | 197213 | 2997.6 | 70.5 | 9654.0 | 112.2 | 21016.4 | 299.1 | 102.3 | 366.4 | 14.6 | 29.7 |
| `tdl-a_E2` | 20000 | 20000 | 97.8 | 86.7 | 110.9 | 104.8 | 125.9 | 120.2 | 7.5 | 12.9 | 14.4 | 19.9 |
| `tdl-a_E16` | 90000 | 90000 | 125.2 | 101.3 | 249.8 | 225.6 | 387.3 | 360.5 | 3.7 | 14.5 | 14.4 | 34.0 |

In this mode (`OCG_BENCH_THREADS=1,OCG_BENCH_PACE=1`) each node has its own thread and starts one call per millisecond. With the option on, each node has one more thread that copies its TX port's window to the GPU ring at the same rate. The copy then competes with the calls for the GPU, and its p99 rises to between 20 µs and 70 µs.

A topology of `k` nodes makes `k` × 10 000 calls in 10 s when every thread keeps the rate. The "Calls" columns show where that did not happen. Above 18 nodes neither run kept the rate, so those rows compare two overloaded runs.

The bench adds each call to its statistics under one lock. In a first run the copy threads used the same lock, and `one-to-n_N16` made 142 392 calls in place of 170 000. The copies now have their own lock, and the table is from runs after that change.

## Broker: relay stages

`GPU_SEQUENCE_TIMING=1 scripts/remote/gpu-test-sequence.sh` runs each relay stage once for 6 s to 9 s with synthetic sources and sinks, and the broker prints the time of the calls per node at shutdown in 5 µs steps. The "on" run adds `GPU_SEQUENCE_GPU_RING=1`. Times are in µs.

One run per stage is a small sample for the tails. The AWGN stage runs the same code in both columns, because it uses host staging and the option is refused there. Its p99 values differ by up to 35 µs between the two runs, which is the size of the run-to-run variation to assume for the other rows.

### RTX 5090

| Stage | Node | Calls, off | p50, off | p50, on | p99, off | p99, on | p99.9, off | p99.9, on |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean relay | `gnb0` | 5054 | 60 | 50 | 130 | 115 | 245 | 195 |
| clean relay | `ue0` | 5052 | 60 | 50 | 140 | 150 | 195 | 290 |
| AWGN relay | `gnb0` | 5054 | 60 | 60 | 90 | 125 | 145 | 240 |
| AWGN relay | `ue0` | 5054 | 60 | 60 | 160 | 135 | 265 | 205 |
| 3-node graph | `gnb0` | 5054 | 85 | 55 | 205 | 135 | 360 | 195 |
| 3-node graph | `ue0` | 5053 | 85 | 50 | 195 | 125 | 310 | 195 |
| 3-node graph | `ue1` | 5053 | 80 | 55 | 155 | 125 | 280 | 195 |
| 2-cell multi-gNB | `gnb0` | 5053 | 85 | 65 | 155 | 170 | 230 | 290 |
| 2-cell multi-gNB | `gnb1` | 5054 | 100 | 65 | 220 | 110 | 415 | 195 |
| 2-cell multi-gNB | `ue0` | 5053 | 85 | 65 | 160 | 145 | 305 | 320 |
| 2-cell multi-gNB | `ue1` | 5054 | 100 | 65 | 220 | 160 | 380 | 265 |
| TDL-A profile | `gnb0` | 5054 | 105 | 85 | 175 | 155 | 240 | 255 |
| TDL-A profile | `ue0` | 5053 | 105 | 85 | 170 | 135 | 265 | 210 |
| 2x2 correlated | `gnb` | 5052 | 150 | 115 | 255 | 205 | 475 | 335 |
| 2x2 correlated | `ue` | 5054 | 145 | 115 | 285 | 195 | 460 | 325 |
| 2x2 iid (control) | `gnb` | 5053 | 145 | 105 | 240 | 170 | 360 | 370 |
| 2x2 iid (control) | `ue` | 5053 | 145 | 110 | 235 | 195 | 325 | 295 |
| live correlation_swap | `gnb` | 7063 | 150 | 115 | 255 | 205 | 340 | 325 |
| live correlation_swap | `ue` | 7063 | 145 | 115 | 270 | 215 | 385 | 320 |

The copy to the GPU ring in the same runs, per stage, over the stage's TX ports:

| Stage | TX ports copied | Copies per port | Copy p50 | Copy p99 | Copy p99.9 |
|---|---:|---|---:|---:|---:|
| clean relay | 2 | 5156 to 5158 | 20 | 30 to 45 | 50 to 200 |
| 3-node graph | 3 | 5158 | 20 | 40 to 75 | 80 to 125 |
| 2-cell multi-gNB | 4 | 5157 | 20 | 55 to 90 | 125 to 195 |
| TDL-A profile | 2 | 5157 to 5158 | 20 | 30 | 45 to 70 |
| 2x2 correlated | 4 | 5159 to 5160 | 20 | 50 | 95 to 140 |
| 2x2 iid (control) | 4 | 5157 to 5160 | 20 | 45 to 80 | 130 to 165 |
| live correlation_swap | 4 | 7171 to 7172 | 20 | 35 to 65 | 75 to 155 |

Starvation count: 0 in every stage, with the option off and on.

### DGX Spark

The "off" column is the Spark's default, mapped host memory. The "on" column is copied host memory with GPU rings, since the option is refused with mapped host memory.

| Stage | Node | Calls, off | p50, off | p50, on | p99, off | p99, on | p99.9, off | p99.9, on |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean relay | `gnb0` | 5054 | 35 | 65 | 125 | 235 | 260 | 335 |
| clean relay | `ue0` | 5054 | 30 | 60 | 120 | 235 | 255 | 340 |
| AWGN relay | `gnb0` | 5053 | 30 | 40 | 105 | 115 | 240 | 265 |
| AWGN relay | `ue0` | 5053 | 35 | 35 | 115 | 105 | 215 | 230 |
| 3-node graph | `gnb0` | 5053 | 50 | 60 | 245 | 195 | 360 | 300 |
| 3-node graph | `ue0` | 5054 | 40 | 60 | 205 | 205 | 295 | 315 |
| 3-node graph | `ue1` | 5053 | 50 | 60 | 250 | 175 | 340 | 305 |
| 2-cell multi-gNB | `gnb0` | 5053 | 75 | 75 | 160 | 305 | 270 | 425 |
| 2-cell multi-gNB | `gnb1` | 5053 | 50 | 70 | 160 | 295 | 280 | 385 |
| 2-cell multi-gNB | `ue0` | 5054 | 50 | 100 | 190 | 290 | 305 | 415 |
| 2-cell multi-gNB | `ue1` | 5054 | 60 | 80 | 190 | 275 | 280 | 355 |
| TDL-A profile | `gnb0` | 5054 | 90 | 115 | 185 | 265 | 320 | 350 |
| TDL-A profile | `ue0` | 5053 | 85 | 110 | 205 | 275 | 325 | 360 |
| 2x2 correlated | `gnb` | 5053 | 125 | 165 | 280 | 325 | 365 | 415 |
| 2x2 correlated | `ue` | 5052 | 125 | 165 | 285 | 330 | 390 | 430 |
| 2x2 iid (control) | `gnb` | 5053 | 130 | 160 | 255 | 305 | 365 | 395 |
| 2x2 iid (control) | `ue` | 5052 | 120 | 165 | 260 | 330 | 375 | 440 |
| live correlation_swap | `gnb` | 7073 | 120 | 165 | 250 | 360 | 355 | 445 |
| live correlation_swap | `ue` | 7072 | 120 | 155 | 250 | 335 | 355 | 425 |

| Stage | TX ports copied | Copies per port | Copy p50 | Copy p99 | Copy p99.9 |
|---|---:|---|---:|---:|---:|
| clean relay | 2 | 5155 to 5157 | 20 to 25 | 60 to 65 | 175 to 200 |
| 3-node graph | 3 | 5156 to 5157 | 15 to 25 | 50 to 60 | 185 |
| 2-cell multi-gNB | 4 | 5155 to 5156 | 20 | 55 | 180 to 210 |
| TDL-A profile | 2 | 5156 to 5157 | 25 | 60 | 195 to 200 |
| 2x2 correlated | 4 | 5150 to 5158 | 20 to 25 | 55 to 70 | 170 to 225 |
| 2x2 iid (control) | 4 | 5159 | 20 to 25 | 60 to 70 | 180 to 220 |
| live correlation_swap | 4 | 7178 | 20 to 25 | 55 to 65 | 185 to 205 |

Starvation count: 0 in every stage, with the option off and on. The median time of a call rose for every node on the device kernel path except one node of the two-cell stage, where it was equal. On this machine the option should stay off.

## After the option became the single path

Branch `feat/gpu-ring-default` removes the key and the copy inside the call. With copied host memory, every node on the device kernel path reads GPU rings, and a node on host staging reads the TX rings. The bench needs no switch: it registers one GPU ring per TX port that such a node reads and copies each window to it outside the timed call.

The rows below repeat the timed bench step on the same 23 topology files, 10 s each, on the RTX 5090 workstation (Intel Core Ultra 9 285K, CUDA backend, copied host memory, 23.04 MHz, windows of 23 040 samples, model `cuda_mvp` and TDL-A as above). "Option on" is the column of the tables above. All times are in µs.

Calls one after another:

| Topology | Calls, option on | Calls, single path | Call p50, option on | Call p50, single path | Call p99, option on | Call p99, single path | Ring copy p50 | Ring copy p99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `one-to-n_N1` | 101610 | 101438 | 42.2 | 42.2 | 44.0 | 44.0 | 13.2 | 13.9 |
| `one-to-n_N2` | 101295 | 101697 | 42.3 | 42.2 | 44.2 | 44.5 | 12.5 | 14.1 |
| `one-to-n_N4` | 101370 | 101350 | 42.3 | 42.6 | 44.4 | 44.8 | 13.0 | 14.1 |
| `one-to-n_N8` | 98613 | 99810 | 44.1 | 43.8 | 50.3 | 47.5 | 13.1 | 13.9 |
| `one-to-n_N16` | 98192 | 97852 | 44.4 | 44.5 | 59.9 | 60.0 | 13.1 | 14.1 |
| `one-to-n_N32` | 98076 | 97878 | 44.6 | 44.8 | 75.4 | 75.7 | 13.2 | 14.3 |
| `one-to-n_N64` | 97240 | 97045 | 45.1 | 45.4 | 107.8 | 108.0 | 13.2 | 14.3 |
| `m-to-n_M2_N2` | 101224 | 101296 | 42.2 | 42.2 | 44.4 | 45.5 | 13.2 | 13.9 |
| `m-to-n_M2_N4` | 100836 | 100524 | 42.8 | 42.8 | 45.8 | 45.5 | 13.1 | 14.2 |
| `m-to-n_M2_N8` | 98930 | 98570 | 44.2 | 44.4 | 49.0 | 49.3 | 13.5 | 14.3 |
| `m-to-n_M2_N16` | 97146 | 97344 | 44.8 | 44.6 | 60.6 | 60.3 | 13.5 | 14.1 |
| `m-to-n_M4_N2` | 101004 | 100668 | 42.6 | 42.7 | 44.8 | 45.2 | 13.4 | 14.2 |
| `m-to-n_M4_N4` | 100192 | 100440 | 43.2 | 43.3 | 46.6 | 45.4 | 13.1 | 14.1 |
| `m-to-n_M4_N8` | 98472 | 98580 | 44.8 | 44.8 | 48.4 | 48.4 | 13.2 | 14.1 |
| `m-to-n_M4_N16` | 95680 | 94580 | 45.2 | 46.0 | 60.9 | 64.1 | 13.3 | 14.3 |
| `m-to-n_M8_N2` | 99630 | 99240 | 43.7 | 44.2 | 47.2 | 47.5 | 13.4 | 14.1 |
| `m-to-n_M8_N4` | 98808 | 98076 | 44.6 | 44.9 | 48.4 | 49.0 | 13.5 | 14.2 |
| `m-to-n_M8_N8` | 96784 | 96368 | 46.7 | 46.8 | 49.6 | 51.8 | 13.2 | 14.1 |
| `m-to-n_M16_N2` | 96696 | 97326 | 44.8 | 44.8 | 63.3 | 60.6 | 13.3 | 14.2 |
| `m-to-n_M16_N4` | 95360 | 95000 | 45.6 | 45.5 | 61.4 | 63.2 | 13.2 | 14.4 |
| `m-to-n_M16_N16` | 85056 | 82464 | 60.3 | 64.5 | 67.2 | 68.9 | 13.3 | 14.5 |
| `tdl-a_E2` | 71658 | 71926 | 83.1 | 82.5 | 86.1 | 85.4 | 13.3 | 14.0 |
| `tdl-a_E16` | 70236 | 70263 | 83.6 | 83.6 | 109.4 | 109.4 | 13.2 | 14.1 |

One thread per node at the 1 ms rate (`OCG_BENCH_THREADS=1,OCG_BENCH_PACE=1`):

| Topology | Calls, option on | Calls, single path | Call p50, option on | Call p50, single path | Call p99, option on | Call p99, single path | Ring copy p50 | Ring copy p99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `one-to-n_N1` | 20000 | 20000 | 46.9 | 47.3 | 61.2 | 61.4 | 13.8 | 21.6 |
| `one-to-n_N2` | 30000 | 30000 | 49.8 | 54.1 | 92.8 | 70.8 | 13.7 | 20.7 |
| `one-to-n_N4` | 50000 | 50000 | 48.9 | 50.4 | 120.5 | 109.5 | 14.0 | 34.2 |
| `one-to-n_N8` | 90000 | 90000 | 50.2 | 52.7 | 159.1 | 134.9 | 14.1 | 44.8 |
| `one-to-n_N16` | 170000 | 170000 | 53.7 | 51.7 | 157.3 | 188.8 | 14.1 | 32.5 |
| `one-to-n_N32` | 197937 | 200113 | 50.8 | 50.7 | 103.1 | 98.8 | 14.5 | 29.8 |
| `one-to-n_N64` | 188781 | 194243 | 69.1 | 68.0 | 158.6 | 149.3 | 17.5 | 42.7 |
| `m-to-n_M2_N2` | 40000 | 40000 | 49.7 | 49.7 | 100.1 | 100.4 | 14.0 | 26.8 |
| `m-to-n_M2_N4` | 60000 | 60000 | 47.6 | 50.2 | 117.1 | 131.8 | 14.0 | 36.7 |
| `m-to-n_M2_N8` | 100000 | 100000 | 52.3 | 56.5 | 168.6 | 139.7 | 14.2 | 27.1 |
| `m-to-n_M2_N16` | 179999 | 180000 | 56.0 | 54.6 | 153.6 | 153.9 | 14.0 | 27.0 |
| `m-to-n_M4_N2` | 60000 | 60000 | 50.1 | 51.4 | 140.8 | 113.4 | 15.5 | 40.3 |
| `m-to-n_M4_N4` | 80000 | 80000 | 53.1 | 55.9 | 147.1 | 125.0 | 14.1 | 32.9 |
| `m-to-n_M4_N8` | 120000 | 120000 | 54.0 | 53.9 | 158.4 | 162.8 | 14.3 | 33.4 |
| `m-to-n_M4_N16` | 187925 | 190444 | 49.7 | 49.3 | 101.2 | 101.7 | 14.8 | 32.2 |
| `m-to-n_M8_N2` | 100000 | 100000 | 51.7 | 52.2 | 162.0 | 167.9 | 13.9 | 34.5 |
| `m-to-n_M8_N4` | 120000 | 120000 | 54.3 | 54.8 | 175.8 | 184.6 | 14.1 | 33.6 |
| `m-to-n_M8_N8` | 160000 | 160000 | 59.5 | 59.7 | 198.7 | 163.9 | 14.2 | 30.7 |
| `m-to-n_M16_N2` | 180000 | 180000 | 54.4 | 55.1 | 162.8 | 203.1 | 14.1 | 33.8 |
| `m-to-n_M16_N4` | 190265 | 191298 | 49.4 | 49.4 | 101.9 | 100.1 | 14.7 | 32.1 |
| `m-to-n_M16_N16` | 197213 | 193984 | 70.5 | 70.2 | 112.2 | 118.4 | 14.9 | 36.3 |
| `tdl-a_E2` | 20000 | 20000 | 86.7 | 95.2 | 104.8 | 111.6 | 13.9 | 22.4 |
| `tdl-a_E16` | 90000 | 90000 | 101.3 | 105.0 | 225.6 | 215.7 | 14.7 | 35.6 |

- Calls one after another: the median of every topology is within 1 µs of the "option on" run, except `m-to-n_M16_N16` (60.3 µs and 64.5 µs).
- One thread per node: every topology of up to 18 nodes kept the 1 ms rate. Above 18 nodes the call counts are within 3 % of the "option on" run.
- The 135 fingerprints of the default listing are identical to those of the revision before the change, on both machines. On the RTX 5090 the CUDA cases of that listing now read GPU rings. The 27 cases with mapped host memory on the RTX 5090, and the 27 cases with copied host memory on the Spark, equal the default CUDA cases.
- Relay stages: all passed on both machines with zero starvations, on the Spark with the default mapped host memory and with copied host memory.

## Trace runs that did not end

The sweep script runs each topology a second time for 2 s under `nsys profile --trace=cuda`. With `OCG_BENCH_THREADS=1,OCG_BENCH_PACE=1,OCG_BENCH_GPU_RING=1`, two of these runs did not end (`one-to-n_N16` and `m-to-n_M16_N2`). Each was stopped by hand after more than 7 minutes, with all bench threads busy and the GPU idle. The timed runs of the same topologies ended normally.

The run of `one-to-n_N16` was then repeated under a debugger, with a limit of 45 s per run.

| Bench | Trace tool | Runs | Runs that did not end |
|---|---|---:|---:|
| Working tree, threads, GPU ring on, `one-to-n_N16` | on | 30 | 4 |
| Same, after the copies got their own lock in the bench | on | 30 | 8 |
| Same, with `--cuda-flush-interval=10000` | on | 30 | 3 |
| Working tree, threads, GPU ring on, `one-to-n_N16` | off | 60 | 0 |
| `cacb1b9`, threads, `one-to-n_N32` | on | 30 | 0 |

In a stuck run, the 17 threads that copy to the GPU rings were inside the trace library `libcupti.so.12.8`, entered from `cudaMemcpyAsync`, and the node threads were inside it, entered from `cudaEventRecord`. One of the node threads waited there for a write lock of the CUDA driver. No thread waited in the emulator's code. The cause inside the trace library is not known, and the flush setting of the trace tool did not remove the hang. The hang was not seen without the trace tool. It is tracked as [issue #24](../../../issues/0024-nsys-trace-gpu-ring-hang.md).

## Checks

| Check | RTX 5090 | DGX Spark |
|---|---|---|
| Unit tests, CPU build | 16 of 16 | 15 of 16, `cpu_parallel` fails as on `cacb1b9` (issue #13) |
| Unit tests, CUDA build | 16 of 16 | 15 of 16, same test |
| Unit tests under ThreadSanitizer, CPU build | 16 of 16 | not run |
| Default fingerprints against `cacb1b9` | 135 of 135 identical | 135 of 135 identical |
| Fingerprints with input from GPU rings against the default CUDA cases | 27 of 27 equal, every call read from GPU rings | 27 of 27 equal against copied input, every call read from GPU rings |
| Relay stream of the broker test, option on against off (CUDA build) | sample-exact | sample-exact, 3 more runs |
| GPU test sequence, option off | passed | passed |
| GPU test sequence, option on | passed | passed |

**Mutation probe.** With the copy of the wrap extension removed from `IqRing::stored()`, the `ring` test and the `broker` test of the CUDA build both fail. The broker test reports the first sample of the first window that wraps in a TX ring of ten windows. This shows that the tests reach wrapped windows on the GPU ring.

## Limits of these results

- ThreadSanitizer runs the CPU build only. The option needs the CUDA backend, so the handoff of `gpu_sequence` between a puller and the producers is not covered by ThreadSanitizer. It is covered by the relay comparison and the relay stages.
- No run with real radios (OCUDU gNB, srsUE) was made with the option on.
- The bench numbers are single 10 s runs per topology, and the broker numbers are single runs per stage.
- The "off" and "on" bench runs were not interleaved. The "off" runs had a traced run between two topologies and the "on" runs did not.
- A traced run of the threaded bench with the option on can hang, so the trace step of the sweep script is not usable for that combination.
- Pruning does not reduce the copies. The puller copies a TX port's samples before any node decides which edges are active.

## Data

- [`fanin_off_serial.csv`](fanin_off_serial.csv), [`fanin_on_serial.csv`](fanin_on_serial.csv): bench rows of the sweeps with calls one after another.
- [`fanin_off_threads.csv`](fanin_off_threads.csv), [`fanin_on_threads.csv`](fanin_on_threads.csv): bench rows of the sweeps with one thread per node.
- [`fanin_default_serial.csv`](fanin_default_serial.csv), [`fanin_default_threads.csv`](fanin_default_threads.csv): bench rows after the option became the single path.

Each line is `topology,row,count,p50,p95,p99,p99.9,max,limit,status` in µs. The first line of a file gives the bench settings.
