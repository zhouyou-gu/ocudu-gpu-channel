# Physical AI Warehouse Multi-Trial Evaluation over Live 5G & 3-Machine HIL, 13 December 2026

End-to-end closed-loop Physical AI evaluation of the CUDA channel-graph emulator (`Dense` vs `Prune-Fold`) across **50 live-5G runs (110 robot-missions, `N=5` seeded trials per condition)** inside an official **NVIDIA Isaac/SimReady Warehouse (`nvidia/PhysicalAI-SimReady-Warehouse-01`)** with **3.5 GHz Sionna RT** ray-traced radio maps. S2 and S3 execute on a **3-machine wired Ethernet HIL testbed** (`RTX 5090` 5G RAN + CUDA Broker + Edge Vision, `DGX Spark` MuJoCo physics & onboard sensors, `Jetson AGX Orin` 50 Hz Edge RL inference).

Code and reproduction scripts live in [`use_cases/physical_ai_warehouse/`](../../../../use_cases/physical_ai_warehouse/README.md). Aggregate multi-trial JSON data is stored in [`multitrial_aggregate.json`](multitrial_aggregate.json).

## Verified Multi-Trial Summary (`N=5` / condition, 95% Wilson CI)

| Condition | Missions | Task Success Rate (95% CI) | Failing Rate | Sensing / Avoid / Prog | Ctrl / Sensor Loss | Mean RTT p99 / Peak AoI | Broker `rt_min` / gNB p99 | Pruned | Key Outcome |
|---|---:|---|---:|---|---:|---:|---:|---:|---|
| **S1 Isolated (No CCI)** | 5 | **100.0% (5/5)** [56.6, 100.0] | 0.0% | Prog 100.0% | 0.2% / 0.0% | 92 / 134 ms | 0.964 / 445 µs | 83.3% | Place err **13.3 ± 9.0 cm** (`r≤35 cm`) |
| **S1 CG GPU Dense** | 5 | **0.0% (0/5)** [0.0, 43.5] | 100.0% | Prog 0.0% | 99.6% / 91.2% | 5774 / 7459 ms | 0.593 / 833 µs | 0.0% | Depth starved, no lift (148.6 cm) |
| **S1 CG Prune-Fold** | 5 | **0.0% (0/5)** [0.0, 43.5] | 100.0% | Prog 5.0% | 99.7% / 90.2% | 2745 / 8037 ms | 0.710 / **475 µs** | **61.1%** | Exact failure fidelity (151.8 cm), 1.75× faster gNB |
| **S2 No HO (3M-HIL)** | 5 | **0.0% (0/5)** [0.0, 43.5] | 100.0% | Sens 0.0 ± 0.0% | 50.7% / 48.8% | 973 / 25942 ms | 0.961 / 359 µs | 67.6% | 0/3 dwell stations (Bay 1 RLF fall) |
| **S2 HO GPU Dense (3M-HIL)** | 5 | **60.0% (3/5)** [23.1, 88.2] | 40.0% | Sens 66.7 ± 42.2% | 0.1% / 0.0% | 105 / 198 ms | 0.894 / 828 µs | 0.0% | GPU real-time cliff (`rt=0.894`) |
| **S2 HO Prune-Fold (3M-HIL)** | 5 | **80.0% (4/5)** [37.6, 96.4] | **20.0%** | **Sens 93.3 ± 13.3%** | **0.1% / 0.0%** | **96 / 158 ms** | **1.002 / 394 µs** | **68.6%** | **2.10× faster gNB**, 4/5 full `3×2.0 s` dwell |
| **S3 P1: Hub Star (3M-HIL)** | 20 | **15.0% (3/20)** [5.2, 36.0] | 85.0% | H1 Avoid 0.0% | 100.0% / 0.1% | 325 / 16000 ms | 0.662 / 309 µs | 64.4% | Single-gNB overload & range collapse |
| **S3 P2: Max-RSRP (3M-HIL)** | 20 | **75.0% (15/20)** [53.1, 88.8] | 25.0% | H1 Avoid 0.0% | 98.4% / 99.8% | 2045 / 10589 ms | 0.978 / 510 µs | 63.6% | Hotspot `gNB1` starves H1 on 5/5 trials |
| **S3 P3: CRE Dense (3M-HIL)** | 20 | **70.0% (14/20)** [48.1, 85.5] | 30.0% | H1 Avoid 30.0 ± 24.5% | 0.3% / 0.0% | 164 / 211 ms | 0.785 / 858 µs | 0.0% | GPU cliff (`rt=0.785`) yields 0/5 2-obs clear |
| **S3 P3: CRE Prune-Fold (3M-HIL)** | 20 | **80.0% (16/20)** [58.4, 91.9] | **20.0%** | **H1 Avoid 70.0 ± 40.0%** | **0.1% / 0.0%** | **142 / 194 ms** | **0.969 / 512 µs** | **64.3%** | **1.68× faster gNB**, 2.33× H1 avoidance, 15/15 H0/2/3 |

## Key Findings

1. **S1 Interference & Pruning Fidelity (`C=6, U=6, E=72`):** Under isolated single-cell operation, the real TUM `policy.pt` Depth-CNN lifts and places the `0.6 kg` box inside the `r=35 cm` drop zone on `5/5` trials (`13.3 ± 9.0 cm` error). Under co-channel interference, `CG Prune-Fold` prunes `61.1%` of far edges and lowers `gNB p99` from `833 µs → 475 µs` while reproducing the exact `0/5` grasp-collapse outcome of `CG Dense`.
2. **S2 Multi-Cell Mobility & Active Turn-Dwell (`C=6, U=6, E=72`, 3M-HIL):** Across 6 cells and 5 handovers with 3 active turn-and-dwell inspection stations (`x = 18, 30, 54 m`), `HO GPU Dense` stalls below real time (`rt_min = 0.894`, `gNB p99 = 828 µs`), dropping confirmed 5G UL sensing time to `66.7 ± 42.2%`. `HO Prune-Fold` prunes `68.6%` of far corridor edges, restores `rt_min = 1.002` (`gNB p99 = 394 µs`, `2.10×` faster), and raises confirmed sensing time to `93.3 ± 13.3%` (`4/5` full `3/3` dwell success).
3. **S3 Association & Closed-Loop 5G-CV Solid-Obstacle Avoidance (`C=4, U=8, E=64`, 3M-HIL):** `P1 Hub Star` collapses (`15%`) and `P2 Max-RSRP` traps border robot `H1` on congested hotspot `gNB1` (`98.4% / 99.8%` loss, `0%` avoidance). Offloading `H1` to `gNB2` via 3GPP CRE without pruning (`P3 CRE Dense`) still hits a GPU real-time cliff (`rt_min = 0.785`, `30%` avoidance, `0/5` 2-obstacle clearance). Enabling `P3 CRE Prune-Fold` (`64.3%` pruned, `rt_min = 0.969`, `gNB p99 = 512 µs`) raises H1 collision-free obstacle avoidance `2.33×` to `70.0%` (`3/5` clearing both solid obstacles, `T2` achieving `4/4` fleet completion with `0` collisions) while maintaining `15/15 (100%)` docking for `H0/H2/H3`.

## Evaluation Figures

### Primary Metrics (Loss, Delay/AoI, Task Success vs Failing Rate)
![Primary Multi-Trial Metrics](figures/fig_main_metrics.png)

### Goal Predicate Breakdown (S1 Bullseye & Funnel, S2 Sensing %, S3 20-Mission Matrix)
![Multi-Trial Task Goals](figures/fig_multitrial_task_goals.png)

### Causal Signal-to-Behavior Analysis (RF/PHY + Live Sensor Streams → Robot Outcome)
![Causal Channel Signals](figures/fig_causal_signals.png)

### NVIDIA Warehouse Sionna RT RadioMap + Channel-Graph RF Edges & Mobility Evolution
![Sionna RT Topology and Channel-Graph Edges](figures/fig_topology_rt_edges.png)

## 3D Studio HUD Replay Videos & Keyframes

- **S1 — Real Depth-CNN Box Pick-Place:** [`videos/s1_real_box_cnn_hud.mp4`](videos/s1_real_box_cnn_hud.mp4)
  ![S1 Keyframes](videos/s1_real_box_cnn_keyframes.png)
- **S2 — 6-Cell 5-HO Active Turn-Dwell Patrol (3M-HIL):** [`videos/s2_real_vision_patrol_hud.mp4`](videos/s2_real_vision_patrol_hud.mp4)
  ![S2 Keyframes](videos/s2_real_vision_patrol_keyframes.png)
- **S3 — All 4 Association Policies + Closed-Loop 5G-CV Solid-Obstacle Avoidance (3M-HIL):** [`videos/s3_real_hil_4policy_grid_hud.mp4`](videos/s3_real_hil_4policy_grid_hud.mp4)
  ![S3 Keyframes](videos/s3_real_hil_4policy_grid_keyframes.png)
