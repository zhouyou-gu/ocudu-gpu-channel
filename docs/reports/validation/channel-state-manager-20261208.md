# Channel state manager validation — 2026-12-08

This report covers the local branch `feat/channel-state-manager`, which starts from `0da9653`. The design is described in [Channel state manager](../../development/designs/channel-state-manager.md). The branch is not merged into `main`.

## What was checked

| Question | Method |
|----|----|
| Does the default output stay the same? | 135 output fingerprints (`scripts/remote/fingerprint.sh`) and the relay stream hash of `test_broker`, each compared with `0da9653`. |
| Does each corrected defect fail before its fix? | One test per defect, run before and after the fix. |
| Is the update path free of data races? | The unit tests built with ThreadSanitizer (`scripts/remote/cpu-ctest.sh --tsan`). |
| Does the relay still carry two live cells? | `scripts/remote/ocudu-multi-gnb-smoke.sh`, 60 s per run, two gNBs and two UEs. |

All runs used Release builds on an NVIDIA GeForce RTX 5090 workstation with CUDA 12.8.1, unless a row names the DGX Spark (NVIDIA GB10, CUDA 13.0).

## Output with pruning off

The 135 fingerprints cover nine topologies, each on the CPU backend with 1 and 24 threads and on the CUDA backend with 1, 4 and 8 preparation workers, with and without pruning, hysteresis, noise folding and replayed channel updates.

| Revision | Fingerprints equal to `0da9653` | Relay stream hash |
|----|----|----|
| `adf0459` (state moved into the manager) | 135 of 135 | `29fbe10544e31b0`, unchanged |
| `5e1b6a4` (one update entry) | 135 of 135 | unchanged |
| `a137cb5` (window opened before alignment) | 135 of 135 | unchanged |
| `622478a` (wait for every edge, read needed edges) | 135 of 135 | unchanged |
| `4c51821` (defects corrected) | 90 of 135 | unchanged |

The 45 lines that changed at the last row belong to nine cases, and three corrections explain all of them:

| Cases | Correction |
|----|----|
| `oai-updates`, `oai-updates-prune` | `6509d6d`: a fixed-matrix link keeps each edge's own tap 0 through an update. On CUDA, `6b72828` also applies. |
| `graph-updates-prune`, `graph-updates-fold`, `mgnb-updates-prune`, `mgnb-updates-hyst`, `mgnbnf-updates-fold`, `matrix-updates-prune`, `matrix-updates-fold` | `1fcb25d`: the frequency offset of a pruned link keeps running, so a returning link has a different phase. |

With `6509d6d` and `1fcb25d` switched off, 131 lines equal the base. With `6b72828` switched off as well, all 135 do. Every case without a channel update, and every update case without pruning except `oai-updates`, is unchanged.

## Defects, before and after

Each row is a test that failed before the commit and passes after it.

| Commit | Defect | Before | After |
|----|----|----|----|
| `5e1b6a4` | Two threads wrote a link's pending flags; a batch on one link could be taken in halves. | 15 failed checks and a ThreadSanitizer report in `test_channel_update` | 0 failed checks, no report |
| `25f4a80` | An edge whose cursor was ahead of its buffer gave an unsigned wrap and a throw. | broker scenario failed | passes |
| `6509d6d` | An update on a fixed-matrix link replaced every edge's tap 0 with the link's value. | link gain −21.05 dB | −5.03 dB, the configured gain |
| `66e2d41` | A tap profile with a tap count other than the configured one on a fading link. | CPU stopped with "tdl fading grid does not match the step's tap count"; CUDA ran the extra taps without fading state | more taps are refused; fewer run on both backends |
| `a6ac428` | The CUDA receiver model did not load its configured values. | output error 1.02 against the CPU reference | 8e-8 |
| `a6ac428` | A receiver `awgn` step with `snr_db` on CUDA added no noise. | largest difference from the noiseless output 6e-8 | the configuration is refused at start |
| `e358b99` | A tap update on a link that the CUDA backend stages on the host was accepted and changed nothing. | −20 dB on tap 0: output power 1.0 before and after | the request is refused |
| `6b72828` | Any update rebuilt the device copy of an edge's taps. | rebuilds per window `0 1 1 1 1 1`; one for a correlation update | `0 0 1 0 0 1`; none for a correlation update |
| `1fcb25d` | A pruned edge's frequency offset stopped. | difference from the unpruned phase 0.251 | 0 |
| `4c51821` | The processor reported one pruning count, that of the last call. | 2 of 2 active after a node with 1 of 2 | each node reports its own |
| `7e6fe2e` | `take_effect_at_slot` was converted to an integer without a range check. | `1e30`, `9007199254740994` and `2.5` accepted | refused |

`e672fa1` (CPU receiver rows no longer open a channel-update window) and `449619c` (the puller is given its port's outgoing edges) change no output and have no failing test.

## Unit tests and the relay stages

| Check, at `4c51821` and again at `7e6fe2e` | Result |
|----|----|
| CTest, CPU build | 16 of 16 passed |
| CTest, CPU build with ThreadSanitizer | 16 of 16 passed, no data race reported |
| CTest, CUDA build | 16 of 16 passed |
| `gpu-test-sequence.sh` | all 9 stages passed |

## Live two-cell runs

Each run is 60 s with two gNBs, two UEs and the CUDA backend. A run passes when both UEs reach RRC connected, establish a PDU session and complete a ping, and the broker reports no queue overflow, sequence gap or ZMQ error. The script counts receive starvations and reports them without failing the run.

| Revision | Topology | Result | Starvations |
|----|----|----|----|
| `0da9653` (base) | `topology.multi-gnb.cuda.yaml` | passed | 13 |
| `25f4a80` | `topology.multi-gnb.cuda.yaml` | passed | 19 |
| `25f4a80` | `topology.multi-gnb.noise-floor.cuda.yaml` | passed | 5 |
| `25f4a80` | `topology.multi-gnb.pruned-folded.cuda.yaml` | passed | 8 |
| `25f4a80` | `topology.multi-gnb.pruned.cuda.yaml` | failed once (8 ring-full events, lead 2442240 samples), passed once (lead 783360 samples) | 7 and 10 |
| `622478a` | `topology.multi-gnb.pruned.cuda.yaml` | passed twice | 6 and 6 |
| `4c51821` | `topology.multi-gnb.pruned.cuda.yaml` | passed | 9 |

The failure at `25f4a80` is the reason for the decision that a node waits for every edge. In the run at `4c51821` the broker printed 236 `event=pruning` lines, and each gNB reported 1 of 2 edges active (`active_lanes=1 total_lanes=2`).

## DGX Spark

The same unit tests, fingerprints and relay stages ran on the DGX Spark in a throwaway container, for the base and for `4c51821`.

| Check | Base | `4c51821` |
|----|----|----|
| CTest, CUDA build | 15 of 15 passed | 15 of 16 passed; `cpu_parallel` failed |
| CTest, CPU build | 14 of 15 passed; `cpu_parallel` failed | 15 of 16 passed; `cpu_parallel` failed |
| Fingerprints against the base | — | 90 of 135 equal; the 45 changed lines are the same nine cases as on the RTX 5090 |
| Relay stages of `gpu-test-sequence.sh` | — | all passed |

`cpu_parallel` compares the serial CPU output with the 24-worker output bit for bit. On this machine it fails in the base revision's CPU build with the message "parallel CPU must match serial IQ bit-for-bit across batches and updates", in the case with fading and a line-of-sight tap. Built with `-ffp-contract=off`, the test passes for the base and for the branch, with equal fingerprints. The failure therefore comes from the compiler joining a multiply and an add into one operation in one of the two code paths, which GCC does by default on this processor. It is present before this work and is tracked as [issue #13](../../issues/0013-spark-cpu-iq-equality.md); the branch does not correct it, and it now also shows in the branch's CUDA build.

## Limits of this evidence

- The starvation count is not zero in any live run, including the base revision. The runs show that the branch does not make it worse; they do not show a relay free of starvation.
- One 60 s run per configuration is not a measurement of rate or latency. No throughput or latency number is claimed.
- `scripts/remote/perf-fanin-sweep.sh` ran its bench for 23 configurations, but its `nsys` tracing step failed on every one. The cause is not known, and no per-stage timing comparison with the base exists.
- The live runs use the CUDA backend only.
- Logs and fingerprint listings are kept in the ignored directory `validation/channel-state-manager-20261207/`.
