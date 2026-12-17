# Physical AI Warehouse Suite over Live 5G NR (3-Machine HIL)

Closed-loop Physical AI evaluation suite running pretrained humanoid policies over live OCUDU/Open5GS/srsUE 5G NR links and the RTX 5090 CUDA channel-graph broker inside an official **NVIDIA Isaac/SimReady Warehouse (`nvidia/PhysicalAI-SimReady-Warehouse-01`)** environment backed by **Sionna RT** 3.5 GHz ray-traced radio maps.

See the full verified multi-trial evaluation report, figures, and 3D replay videos in [`docs/reports/performance/2026-12-13-physical-ai-warehouse-hil/README.md`](../../docs/reports/performance/2026-12-13-physical-ai-warehouse-hil/README.md).

## 3-Machine Wired HIL Architecture (`192.168.50.0/24`)

All robot control and vision neural networks run on the **Edge behind the BS/UPF** in a 50 Hz closed loop over live 5G NR:

| Machine | IP | Role |
|---|---|---|
| **DGX Spark** | `192.168.50.20` | Physical AI Arena (UE side): real-time MuJoCo 29-DOF Unitree G1 physics, onboard Depth/RGB head camera EGL rendering, Sionna RT radio-map lookup & 10 Hz dynamic ZMQ channel-graph updates |
| **RTX 5090** | `192.168.50.10` | Live 5G RAN (`Open5GS` + `OCUDU gNB` × 4–6 + `srsUE` × 6–8) + CUDA Channel-Graph Broker (Dense vs Prune-Fold) + Edge Vision Server (`edge_vision_server`) |
| **Jetson AGX Orin** | `192.168.50.1` | Edge AI Control Server behind UPF: 50 Hz `Unitree G1 29-DOF Running ONNX` policy inference (`UDP 17000..17003`) |

### Live 5G Wireless Payloads

- **Uplink (Robot UE → gNB → Edge):**
  - 50 Hz proprioception state UDP (`286 B` S1 / `297 B` S2–S3): IMU orientation/angular velocity, 29 joint positions/velocities, velocity command.
  - Real onboard head-camera sensor streams: S1 `64×48` metric depth frames (`~16.7 Hz`, zlib-compressed `~400 kbps`, MTU-safe fragments); S2/S3 `160×120` JPEG RGB frames (`5–10 Hz`, MTU-safe fragments).
- **Downlink (Edge → gNB → Robot UE):**
  - 50 Hz inferred 29-DOF joint target angles (`144 B` S1 / `136 B` S2–S3), applied with pure Zero-Order Hold (ZOH) PD torque control.
  - S2/S3 real-time Edge CV feedback (`36 B VACK`: detection flag, bounding box `(x1, y1, x2, y2)`, confidence), directly driving S3 closed-loop evasive steering.

## Scenarios

1. **S1 — Interference & Pruning Fidelity (`C=6, U=6, E=72`):** Real TUM `policy.pt` Depth-CNN box pick-carry-place (`0.6 kg` box into `r=35 cm` green target zone) comparing `Isolated (No CCI)` vs `CG GPU Dense` vs `CG Prune-Fold`.
2. **S2 — 6-Cell / 5-Handover Active Visual Inspection (`C=6, U=6, E=72`, 3M-HIL):** 6-cell corridor with 5 live handovers and 3 inspection stations (`x = 18, 30, 54 m`) where G1 stops, turns `+82°` toward each south-facing target panel, and dwells for `2.0 s` while streaming RGB frames over 5G UL to measure confirmed 5G UL sensing time (%).
3. **S3 — 4-Cell Multi-Robot Association & Closed-Loop 5G-CV Obstacle Avoidance (`C=4, U=8, E=64`, 3M-HIL):** 4-robot cooperative fleet across all 4 association policies (`P1 Hub Star`, `P2 Max-RSRP`, `P3 CRE Dense`, `P3 CRE Prune-Fold`). Border robot `H1` navigates around 2 solid MuJoCo warehouse obstacle colliders purely from live 5G DL `VACK` bounding boxes while `UE4..6` congest hotspot `gNB1`.

## Key Files

- `run_multitrial_physical_ai_suite.py` — Runs the full `N=5` seeded multi-trial campaign (50 live-5G runs, 110 robot-missions) and writes `multitrial_aggregate.json`.
- `run_3machine_hil.py` — Orchestrates RTX (5G RAN + Broker), Jetson Orin (Edge RL), and DGX Spark (MuJoCo + Sionna RT) over wired Ethernet.
- `run_scaled_5g.py`, `run_real_s1_box_5g.py` — Live 5G RAN + CUDA Broker runners for S1, S2, and S3.
- `scaled_closed_loop.py`, `real_box_5g_nodes.py`, `real_vision_5g_nodes.py` — MuJoCo closed-loop arena, Depth-CNN box controller, and RGB Edge Vision nodes.
- `nvidia_warehouse_scene.py`, `convert_nvidia_warehouse_usd.py`, `bake_nv_warehouse_sionna.py`, `make_warehouse_textures.py` — Official NVIDIA SimReady Warehouse USD conversion, Sionna RT 3.5 GHz baking, and MuJoCo scene injection.
- `render_multitrial_physical_ai_suite.py` — Generates all 4 multi-trial publication figures and 3 synchronized HUD replay videos + keyframe sheets.

## Reproduction Commands

Keep the warehouse assets, maps and policy weights beside these scripts. The scripts write results under this directory. On the RTX host, `WAREHOUSE_WORKSPACE` defaults to `~/ocudu-work` and contains `scaling-eval-20261203/`, `venvs/robot/`, `ocudu-native-workspace/` and `builds-scratch/upstream-main-20261209/`. Set `WAREHOUSE_NATIVE_MOUNT` to the native workspace path expected by the Docker image. It defaults to `/opt/ocudu-native-workspace`. The Spark scripts use `minwoo-pai-hil/` and `minwoo-pai-venv/` relative to the SSH account’s home directory.

```bash
# Run full N=5 multi-trial suite (requires configured 3-machine HIL + NVIDIA SimReady assets)
python3 use_cases/physical_ai_warehouse/run_multitrial_physical_ai_suite.py --suite all --trials 5

# Or run individual suites: --suite s1 | s2 | s3
python3 use_cases/physical_ai_warehouse/run_multitrial_physical_ai_suite.py --suite s3 --trials 5

# Re-render figures and HUD replay videos from completed runs
MUJOCO_GL=egl python3 use_cases/physical_ai_warehouse/render_multitrial_physical_ai_suite.py
```
