#!/usr/bin/env python3
"""Master Live-5G Orchestrator for Scaled Multi-Cell Physical AI + Interference Pruning Suite.

Three Orthogonal Scaled Scenarios (E = 64..72 Directed 8-Tap TDL Edges):
  - S2 (Mobility & Handover + Sliding-Window Pruning): C=6 cells x U=6 UEs (E=72)
      * 6-cell linear corridor (ISD=12m, 60m+ marathon, 5 handovers gNB0->1->2->3->4->5)
      * Tests GPU Dense (rt<1.0 cliff!) vs GPU Prune-Fold (rt=1.00 rescue!) + HIT Sweep
  - S1 (2-Tier Co-Channel Interference & Pruning Fidelity): C=6 cells x U=6 UEs (E=72)
      * Central target gNB0 + 2 near tier-1 interferers + 3 far tier-2 interferers
      * Tests Reality Gap (Netem vs Isolated vs Channel-Graph) + gamma_th Sweep & Fold ON/OFF
  - S3 (Multi-Zone Heterogeneous Fleet Association): C=4 cells x U=8 UEs (E=64)
      * Central Hub gNB0 + 3 Bay Small-Cells (gNB1..3), 4 running G1s + 4 camera/eMBB UEs
      * Tests 3 Association Policies (Star Overloaded vs Nearest Distance vs Load+UL Balanced)
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

sys.path.insert(0, "/home/minwoo/ocudu-work/scaling-eval-20261203")
import run_real_stack_case as rsc  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scaled_closed_loop as scl  # noqa: E402

ROBOT_PY = "/home/minwoo/ocudu-work/venvs/robot/bin/python"
NODES_PY = str(Path(__file__).resolve().parent / "scaled_closed_loop.py")
BROKER_BIN = Path("/home/minwoo/ocudu-work/builds-scratch/upstream-main-20261209/ocudu-gpu-channel")


def scenario_radio_config(scenario: str) -> dict[str, Any]:
    # ---------------- S2: 6-CELL HANDOVER MARATHON (C=6, U=6, E=72) ----------------
    if scenario.startswith("s2_6cell_"):
        return {
            "num_cells": 6,
            "serving_cells": [0, 1, 2, 3, 4, 5],
            "duration_s": 36.0,  # ~63 m sprint across all 6 cells (5 handovers @ 6,18,30,42,54 m, finishes inside gNB5@60m!)
            "noise_power": 2.0e-8,
            "default_prune_th_db": -42.0,
            "default_prune_hys_db": 2.0,
            "bg_dl_targets": [],
            "ul_cam_targets": [],
            "shared_ctrl": True,
        }

    # ---------------- S1: 6-CELL 2-TIER INTERFERENCE (C=6, U=6, E=72) ----------------
    if scenario.startswith("s1_6cell_"):
        return {
            "num_cells": 6,
            "serving_cells": [0, 1, 2, 3, 4, 5],
            "duration_s": 14.0,
            "noise_power": 4.0e-9,
            "default_prune_th_db": -42.0,
            "default_prune_hys_db": 2.0,
            # Near interferers (gNB1, gNB2) + Far tier-2 interferers (gNB3, gNB4, gNB5) actively transmit DL!
            "bg_dl_targets": [(1, 5.0), (2, 5.0), (3, 4.0), (4, 4.0), (5, 4.0)],
            "ul_cam_targets": [],
            "shared_ctrl": False,
        }

    # ---------------- S3: 4-CELL HEXAGONAL CLUSTER — MAX-RSRP vs 3GPP CRE OFFLOAD (C=4, U=8, E=64) ----------------
    # IDENTICAL physical layout & IDENTICAL heavy Hotspot traffic (UE4,5,6 @ gNB1) across ALL policies!
    if scenario == "s3_4cell_star":
        # P1: Overloaded Hub Star (all 4 robots H0..H3 anchored to central gNB0!)
        return {
            "num_cells": 4,
            "serving_cells": [0, 0, 0, 0, 1, 1, 1, 3],
            "duration_s": 10.0,
            "noise_power": 8.0e-10,
            "default_prune_th_db": -40.0,
            "default_prune_hys_db": 2.0,
            "bg_dl_targets": [(4, 12.0), (5, 12.0), (6, 12.0)],
            "ul_cam_targets": [(4, 0.4), (5, 0.4), (6, 0.4)],
            "shared_ctrl": False,
        }
    if scenario == "s3_4cell_nearest":
        # P2: Max-RSRP / Nearest-gNB (H1 connects to closest gNB1 — highest RSRP, but suffers Hotspot PRB contention!)
        return {
            "num_cells": 4,
            "serving_cells": [0, 1, 2, 3, 1, 1, 1, 3],
            "duration_s": 10.0,
            "noise_power": 8.0e-10,
            "default_prune_th_db": -40.0,
            "default_prune_hys_db": 2.0,
            "bg_dl_targets": [(4, 12.0), (5, 12.0), (6, 12.0)],
            "ul_cam_targets": [(4, 0.4), (5, 0.4), (6, 0.4)],
            "shared_ctrl": False,
        }
    if scenario == "s3_4cell_balanced":
        # P3: Load/AoI-Aware 3GPP CRE (+6 dB) Offload (H1 offloads from congested gNB1 -> neighbor gNB2!)
        return {
            "num_cells": 4,
            "serving_cells": [0, 2, 2, 3, 1, 1, 1, 3],
            "duration_s": 10.0,
            "noise_power": 8.0e-10,
            "default_prune_th_db": -40.0,
            "default_prune_hys_db": 2.0,
            "bg_dl_targets": [(4, 12.0), (5, 12.0), (6, 12.0)],
            "ul_cam_targets": [(4, 0.4), (5, 0.4), (6, 0.4)],
            "shared_ctrl": False,
        }

    raise ValueError(f"Unknown scaled scenario: {scenario}")


def build_topology_yaml(
    cells: list[dict[str, Any]],
    ues: list[dict[str, Any]],
    backend: str,
    prune_mode: str,
    prune_threshold_db: float,
    prune_hysteresis_db: float,
    num_taps: int = 8,
    noise_power: float = 1.0e-8,
) -> tuple[str, list[dict[str, Any]]]:
    taps = rsc.normalized_taps(num_taps)
    lines = [
        "runtime:",
        f"  backend: {backend}",
    ]
    if backend == "cuda":
        lines.extend([
            "  gpu_device: 0",
            "  batch_samples: 23040",
            "  queue_samples: 1474560",
            "  pacing: true",
            "  cuda_host_memory: copy",
            "  cuda_prep_threads: 4",
        ])
    else:
        lines.extend([
            "  batch_samples: 23040",
            "  queue_samples: 1474560",
            "  pacing: true",
            "  cpu_threads: 8",
        ])

    if prune_mode in ("prune_fold", "prune_drop"):
        lines.extend([
            f"  prune_threshold_db: {prune_threshold_db:.1f}",
            f"  prune_hysteresis_db: {prune_hysteresis_db:.1f}",
            f"  prune_fold_to_awgn: {'true' if prune_mode == 'prune_fold' else 'false'}",
        ])

    lines.append("devices:")
    for c in cells:
        lines.extend([
            f"  - id: {c['device_id']}",
            "    role: gnb",
            "    sample_rate_hz: 23040000",
            f"    tx_endpoint: tcp://127.0.0.1:{c['tx_port']}",
            f"    rx_endpoint: tcp://127.0.0.1:{c['rx_port']}",
            "    tx_carrier: n3-dl",
            "    rx_carrier: n3-ul",
            "    rx_model: rx_awgn",
        ])
    for u in ues:
        lines.extend([
            f"  - id: {u['device_id']}",
            "    role: ue",
            "    sample_rate_hz: 23040000",
            f"    tx_endpoint: tcp://127.0.0.1:{u['tx_port']}",
            f"    rx_endpoint: tcp://127.0.0.1:{u['rx_port']}",
            "    tx_carrier: n3-ul",
            "    rx_carrier: n3-dl",
            "    rx_model: rx_awgn",
        ])

    lines.append("links:")
    links_meta: list[dict[str, Any]] = []
    has_interfering = False
    for c in cells:
        for u in ues:
            is_serv = (c["index"] == u["serving_cell"])
            model_name = "serving" if is_serv else "interfering"
            if not is_serv:
                has_interfering = True
            lines.extend([
                f"  - from: {c['device_id']}",
                f"    to: {u['device_id']}",
                f"    model: {model_name}",
                f"  - from: {u['device_id']}",
                f"    to: {c['device_id']}",
                f"    model: {model_name}",
            ])
            links_meta.append({
                "gnb_idx": c["index"],
                "ue_idx": u["index"],
                "is_serving": is_serv,
                "dl_link_id": f"{c['device_id']}>{u['device_id']}:{model_name}",
                "ul_link_id": f"{u['device_id']}>{c['device_id']}:{model_name}",
            })

    def model_block(name: str, pl_db: float, phase: float, cfo: float) -> list[str]:
        out = [f"  {name}:", "    chain:", "      - type: tdl", "        taps:"]
        for d, g, ph in taps:
            out.append(f"          - delay_samples: {d}")
            out.append(f"            gain_db: {g:.6f}")
            out.append(f"            phase_rad: {ph:.6f}")
        out.extend([
            "      - type: path_loss",
            f"        path_loss_db: {pl_db:.2f}",
            "      - type: phase",
            f"        phase_rad: {phase:.6f}",
            "      - type: cfo",
            f"        cfo_hz: {cfo:.2f}",
        ])
        return out

    lines.append("models:")
    lines.extend(model_block("serving", 6.0, 0.0, 0.0))
    if has_interfering:
        # Start far cross-edges at 75 dB for clean multi-cell initial attach
        lines.extend(model_block("interfering", 75.0, 0.37, 15.0))
    lines.extend([
        "  rx_awgn:",
        "    chain:",
        "      - type: awgn",
        f"        noise_power: {noise_power:.6e}",
    ])
    return "\n".join(lines) + "\n", links_meta


PRUNE_RE = re.compile(
    r"event=pruning\s+t=(\d+)\s+node=(\S+)\s+active_lanes=(\d+)\s+total_lanes=(\d+)\s+folded_noise_power=(\S+)"
)


def parse_pruning_events(broker_log: Path, w_start: float | None, w_end: float | None) -> dict[str, Any]:
    """Parse native 1 Hz `event=pruning` telemetry from broker.log."""
    if not broker_log.exists():
        return {"samples": 0}
    by_t: dict[int, dict[str, dict[str, float]]] = {}
    for ln in broker_log.read_text(encoding="utf-8", errors="ignore").splitlines():
        m = PRUNE_RE.search(ln)
        if not m:
            continue
        t_s = int(m.group(1))
        node = m.group(2)
        act = int(m.group(3))
        tot = int(m.group(4))
        fold = float(m.group(5))
        by_t.setdefault(t_s, {})[node] = {"active": act, "total": tot, "folded_noise": fold}

    series = []
    for t_s in sorted(by_t.keys()):
        if w_start is not None and t_s < w_start:
            continue
        if w_end is not None and t_s > w_end:
            continue
        nodes = by_t[t_s]
        tot_act = sum(v["active"] for v in nodes.values())
        tot_all = sum(v["total"] for v in nodes.values())
        ue0 = nodes.get("ue0", {})
        series.append({
            "t_broker": t_s,
            "active_edges": tot_act,
            "total_edges": tot_all,
            "pruned_edges": tot_all - tot_act,
            "pruned_pct": round(100.0 * (tot_all - tot_act) / max(1, tot_all), 2),
            "ue0_active": ue0.get("active"),
            "ue0_total": ue0.get("total"),
            "ue0_folded_noise": ue0.get("folded_noise"),
        })
    if not series:
        return {"samples": 0}
    return {
        "samples": len(series),
        "mean_active_edges": round(sum(x["active_edges"] for x in series) / len(series), 2),
        "mean_pruned_edges": round(sum(x["pruned_edges"] for x in series) / len(series), 2),
        "total_edges": series[0]["total_edges"],
        "mean_pruned_pct": round(sum(x["pruned_pct"] for x in series) / len(series), 2),
        "series": series,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--duration-s", type=float, default=0.0)
    ap.add_argument("--backend", choices=["cuda", "cpu"], default="cuda")
    ap.add_argument("--prune-mode", choices=["dense", "prune_fold", "prune_drop"], default="prune_fold")
    ap.add_argument("--prune-threshold-db", type=float, default=None)
    ap.add_argument("--prune-hysteresis-db", type=float, default=None)
    ap.add_argument("--hit-ms", type=float, default=0.0)
    ap.add_argument("--channel-source", choices=["3gpp", "sionna_rt", "nv_warehouse_rt"], default="3gpp")
    ap.add_argument("--task-mode", choices=["simple", "fancy"], default="simple")
    ap.add_argument("--distributed", action="store_true", help="Remote Arena (+ optional remote Orin Edge RL)")
    ap.add_argument("--controller-mode", choices=["g1_run", "box_cnn"], default="g1_run")
    ap.add_argument("--enable-vision-server", action="store_true", help="Launch real Edge RGB JPEG Vision Detector on 10.45.1.1:7200")
    ap.add_argument("--orin-ip", default="192.168.50.1")
    ap.add_argument("--orin-base-port", type=int, default=17000)
    ap.add_argument("--arena-bridge-base-port", type=int, default=16000)
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args()

    rcfg = scenario_radio_config(args.scenario)
    default_dur = rcfg["duration_s"]
    if args.task_mode == "fancy":
        if args.scenario.startswith("s1_6cell_"):
            default_dur = 18.0
        elif args.scenario.startswith("s2_6cell_"):
            default_dur = 38.0
        elif args.scenario.startswith("s3_4cell_"):
            default_dur = 14.0
    duration_s = args.duration_s if args.duration_s > 0 else default_dur
    prune_th = args.prune_threshold_db if args.prune_threshold_db is not None else rcfg["default_prune_th_db"]
    prune_hys = args.prune_hysteresis_db if args.prune_hysteresis_db is not None else rcfg["default_prune_hys_db"]
    num_cells = rcfg["num_cells"]
    serving_cells = rcfg["serving_cells"]
    num_ues = len(serving_cells)

    out_dir = Path(args.out_dir)
    if out_dir.exists():
        shutil.rmtree(out_dir)
    cfg_dir = out_dir / "configs"
    log_dir = out_dir / "logs"
    db_dir = out_dir / "mongodb"
    sock_dir = Path("/tmp/pai_socks")
    if sock_dir.exists():
        shutil.rmtree(sock_dir, ignore_errors=True)
    for d in (cfg_dir, log_dir, db_dir, sock_dir):
        d.mkdir(parents=True, exist_ok=True)

    paths = rsc.platform_paths("rtx5090")
    broker_bin = BROKER_BIN if BROKER_BIN.exists() else paths["broker"]

    cells = [
        {
            "index": i,
            "device_id": f"gnb{i}",
            "bind": f"127.0.0.{11 + i}",
            "tx_port": 2000 + i * 2,
            "rx_port": 2001 + i * 2,
            "pci": 1 + i,
            "prach_root": (1 + 25 * i) % 838,
            "gnb_id": 411 + i,
        }
        for i in range(num_cells)
    ]
    ues = [
        {
            "index": i,
            "serving_cell": serving_cells[i],
            "device_id": f"ue{i}",
            "tx_port": 3101 + i * 2,
            "rx_port": 3100 + i * 2,
            "imsi": f"001010123456{700 + i:03d}",
            "imei": f"353490069873{300 + i:03d}",
            "netns": f"ue_ns_{i}",
            "ipv4": f"10.45.1.{2 + i}",
            "preamble": (i * 2) % 48,
        }
        for i in range(num_ues)
    ]

    gnb_tpl = paths["repo_root"] / "use_cases/configs/ran/ocudu/docker/gnb_zmq_b210_fdd_srsue.yaml"
    ue_tpl = paths["repo_root"] / "use_cases/configs/ran/srsue/srsue_zmq_multi_ue.conf.in"

    (cfg_dir / "open5gs.yaml").write_text(
        rsc.render_open5gs(paths["open5gs_tpl"], paths["freediameter"]), encoding="utf-8"
    )
    sub_lines = ["# name,imsi,key,op_type,op_or_opc,amf,qci,ipv4"]
    for u in ues:
        sub_lines.append(
            f"{u['device_id']},{u['imsi']},00112233445566778899aabbccddeeff,"
            f"opc,63bfa50ee6523365ff14c1f45f88737d,8000,9,{u['ipv4']}"
        )
    (cfg_dir / "subscriber.csv").write_text("\n".join(sub_lines) + "\n", encoding="utf-8")

    # Conservative gNB thread pool for 4–6 live gNBs on 24 cores (3 threads/gNB for C=4, 2 for C=6)
    main_pool = 2 if num_cells >= 6 else (3 if num_cells >= 4 else None)
    for c in cells:
        (cfg_dir / f"{c['device_id']}.yaml").write_text(
            rsc.render_gnb_yaml(gnb_tpl, c, log_dir, main_pool), encoding="utf-8"
        )
    for u in ues:
        (cfg_dir / f"srsue-{u['device_id']}.conf").write_text(
            rsc.render_srsue_conf(ue_tpl, u, log_dir), encoding="utf-8"
        )

    topo_yaml, links_meta = build_topology_yaml(
        cells, ues,
        backend=args.backend,
        prune_mode=args.prune_mode,
        prune_threshold_db=prune_th,
        prune_hysteresis_db=prune_hys,
        noise_power=rcfg["noise_power"],
    )
    (cfg_dir / "topology.yaml").write_text(topo_yaml, encoding="utf-8")
    (cfg_dir / "links_meta.json").write_text(json.dumps(links_meta, indent=2), encoding="utf-8")

    procs: list[tuple[str, subprocess.Popen]] = []
    created_netns: list[str] = []
    broker_proc: subprocess.Popen | None = None

    def start_proc(name: str, cmd: list[str], log_path: Path, env: dict[str, str] | None = None) -> subprocess.Popen:
        lf = log_path.open("w", encoding="utf-8")
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=lf, stderr=subprocess.STDOUT, env=env, start_new_session=True)
        procs.append((name, p))
        return p

    try:
        # 1. Networking & netns
        subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
        subprocess.run(["ip", "link", "del", "ogstun"], stderr=subprocess.DEVNULL)
        subprocess.run(["ip", "tuntap", "add", "dev", "ogstun", "mode", "tun"], check=True)
        subprocess.run(["ip", "addr", "add", "10.45.0.1/24", "dev", "ogstun"], check=True)
        subprocess.run(["ip", "addr", "add", "10.45.1.1/24", "dev", "ogstun"], check=True)
        subprocess.run(["ip", "link", "set", "ogstun", "up"], check=True)

        for u in ues:
            ns = u["netns"]
            subprocess.run(["ip", "netns", "del", ns], stderr=subprocess.DEVNULL)
            subprocess.run(["ip", "netns", "add", ns], check=True)
            created_netns.append(ns)
            subprocess.run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"], check=True)

        # 2. MongoDB + Open5GS 5GC
        print(
            f"[{args.scenario}] starting MongoDB + Open5GS + {broker_bin.name} "
            f"(C={num_cells}, U={num_ues}, E={len(links_meta)*2}, backend={args.backend}, "
            f"prune={args.prune_mode}, th={prune_th}dB, hit={args.hit_ms}ms)...",
            flush=True,
        )
        start_proc(
            "mongod",
            [str(paths["mongod"]), "--dbpath", str(db_dir), "--bind_ip", "127.0.0.1", "--port", "27017",
             "--logpath", str(log_dir / "mongod.log")],
            log_dir / "mongod-console.log",
        )
        if not rsc.wait_port("127.0.0.1", 27017, 25.0):
            raise RuntimeError("mongod failed to start")

        sub_env = os.environ.copy()
        sub_env["PYTHONDONTWRITEBYTECODE"] = "1"
        sub_env["PYTHONPATH"] = f"{paths['open5gs_py']}:{sub_env.get('PYTHONPATH', '')}"
        subprocess.run(
            [sys.executable, str(paths["add_users"]), "--mongodb", "127.0.0.1", "--mongodb_port", "27017",
             "--subscriber_data", str(cfg_dir / "subscriber.csv")],
            env=sub_env,
            stdout=(log_dir / "subscriber-insert.log").open("w"),
            stderr=subprocess.STDOUT,
            check=True,
        )

        start_proc("open5gs", [str(paths["fivegc"]), "-c", str(cfg_dir / "open5gs.yaml")], log_dir / "open5gs.log")
        if not rsc.wait_port("127.0.0.20", 7777, 30.0):
            raise RuntimeError("Open5GS 5GC failed to start")

        # 3. GPU Channel Broker
        broker_env = os.environ.copy()
        broker_env["LD_LIBRARY_PATH"] = f"{paths['broker_ld']}:{broker_env.get('LD_LIBRARY_PATH', '')}"
        broker_env["CUDA_VISIBLE_DEVICES"] = "0"
        broker_env["OCG_ZMQ_IO_THREADS"] = "4"
        broker_start_mono = time.monotonic()
        control_ep = "tcp://0.0.0.0:5559" if args.distributed else "tcp://127.0.0.1:5559"
        broker_dur = int(duration_s + (120 if args.distributed else 65))
        broker_proc = start_proc(
            "broker",
            [
                "stdbuf", "-oL", "-eL", str(broker_bin),
                "--config", str(cfg_dir / "topology.yaml"),
                "--control-endpoint", control_ep,
                "--duration", f"{broker_dur}s",
            ],
            log_dir / "broker.log",
            env=broker_env,
        )
        for dev in [c["device_id"] for c in cells] + [u["device_id"] for u in ues]:
            if not rsc.wait_pattern(log_dir / "broker.log", f"event=socket_ready device={dev}", broker_proc, 25.0):
                raise RuntimeError(f"broker did not bind {dev}")

        # 4. Start all OCUDU gNBs
        gnb_procs = []
        for c in cells:
            p = start_proc(
                f"gnb-{c['device_id']}",
                ["stdbuf", "-oL", "-eL", str(paths["gnb"]), "-c", str(cfg_dir / f"{c['device_id']}.yaml")],
                log_dir / f"{c['device_id']}-console.log",
            )
            gnb_procs.append((c, p))
        for c, p in gnb_procs:
            if not rsc.wait_pattern(log_dir / f"{c['device_id']}-console.log", "==== gNB started ===", p, 35.0):
                raise RuntimeError(f"{c['device_id']} failed to start")
        time.sleep(2.5)

        # 5. Start all srsUEs and wait for PDU sessions
        ue_procs = []
        for u in ues:
            ue_env = os.environ.copy()
            ue_env["LD_LIBRARY_PATH"] = f"{paths['srsue_ld']}:{ue_env.get('LD_LIBRARY_PATH', '')}"
            ue_env["SRSUE_PRACH_PREAMBLE_INDEX"] = str(u["preamble"])
            p = start_proc(
                f"srsue-{u['device_id']}",
                ["stdbuf", "-oL", "-eL", str(paths["srsue"]), str(cfg_dir / f"srsue-{u['device_id']}.conf")],
                log_dir / f"srsue-{u['device_id']}-console.log",
                env=ue_env,
            )
            ue_procs.append((u, p))
            time.sleep(0.45 if num_ues >= 8 else 0.15)

        pdu_set: set[str] = set()
        deadline = time.monotonic() + 60.0
        while time.monotonic() < deadline:
            for u, _ in ue_procs:
                txt = (log_dir / f"srsue-{u['device_id']}-console.log").read_text(encoding="utf-8", errors="ignore")
                if "PDU Session Establishment successful" in txt:
                    pdu_set.add(u["device_id"])
            if len(pdu_set) == num_ues:
                break
            time.sleep(0.4)
        if len(pdu_set) < num_ues:
            raise RuntimeError(f"Only {len(pdu_set)}/{num_ues} UEs reached PDU session ({sorted(pdu_set)})")
        attach_s = round(time.monotonic() - broker_start_mono, 2)
        print(f"[{args.scenario}] all {num_ues} UEs attached + PDU ready in {attach_s}s!", flush=True)
        time.sleep(1.5)

        # 6. Remote 29-DOF Running RL Controllers / Real Box CNN Controller / Edge Vision Server + Modems + Bg Traffic
        if args.enable_vision_server:
            start_proc(
                "edge-vision",
                [ROBOT_PY, "-u", str(Path(__file__).resolve().parent / "real_vision_5g_nodes.py"), "vision_server",
                 "--bind-ip", "10.45.1.1", "--port", "7200", "--out-dir", str(out_dir)],
                log_dir / "edge-vision.log",
            )
            for i, u in enumerate(ues):
                start_proc(
                    f"cam-modem-{i}",
                    ["ip", "netns", "exec", u["netns"],
                     sys.executable, "-u", NODES_PY, "modem",
                     "--ue-idx", str(i),
                     "--unix-sock", str(sock_dir / f"cam_modem{i}.sock"),
                     "--arena-sock", str(sock_dir / f"cam_arena{i}.sock"),
                     "--ue-port", str(6200 + i),
                     "--ctrl-ip", "10.45.1.1",
                     "--ctrl-port", "7200"],
                    log_dir / f"cam-modem-{i}.log",
                )
                if args.distributed:
                    start_proc(
                        f"cam-bridge-{i}",
                        [sys.executable, "-u", NODES_PY, "arena_udp_bridge",
                         "--ue-idx", str(i), "--listen-port", str(16200 + i),
                         "--arena-sock", str(sock_dir / f"cam_arena{i}.sock"),
                         "--modem-sock", str(sock_dir / f"cam_modem{i}.sock")],
                        log_dir / f"cam-bridge-{i}.log",
                    )

        if args.controller_mode == "box_cnn":
            start_proc(
                "box-cnn-ctrl",
                [ROBOT_PY, "-u", str(Path(__file__).resolve().parent / "real_box_5g_nodes.py"), "box_controller",
                 "--bind-ip", "10.45.1.1", "--port", "7000", "--out-dir", str(out_dir)],
                log_dir / "box-cnn-ctrl.log",
            )
            if args.distributed:
                for i in range(num_ues):
                    start_proc(
                        f"arena-bridge-{i}",
                        [sys.executable, "-u", NODES_PY, "arena_udp_bridge",
                         "--ue-idx", str(i), "--listen-port", str(args.arena_bridge_base_port + i),
                         "--arena-sock", str(sock_dir / f"arena{i}.sock"),
                         "--modem-sock", str(sock_dir / f"modem{i}.sock")],
                        log_dir / f"arena-bridge-{i}.log",
                    )
        elif args.distributed:
            n_ctrls = 1 if rcfg["shared_ctrl"] else scl.build_scaled_spec(args.scenario)["num_bots"]
            for i in range(n_ctrls):
                start_proc(
                    f"edge-relay-{i}",
                    [sys.executable, "-u", NODES_PY, "edge_udp_relay",
                     "--ctrl-id", str(i), "--upf-ip", "10.45.1.1", "--upf-port", str(7000 + i),
                     "--orin-ip", args.orin_ip, "--orin-port", str(args.orin_base_port + i)],
                    log_dir / f"edge-relay-{i}.log",
                )
            for i in range(num_ues):
                start_proc(
                    f"arena-bridge-{i}",
                    [sys.executable, "-u", NODES_PY, "arena_udp_bridge",
                     "--ue-idx", str(i), "--listen-port", str(args.arena_bridge_base_port + i),
                     "--arena-sock", str(sock_dir / f"arena{i}.sock"),
                     "--modem-sock", str(sock_dir / f"modem{i}.sock")],
                    log_dir / f"arena-bridge-{i}.log",
                )
        elif rcfg["shared_ctrl"]:
            start_proc(
                "controller-shared",
                [ROBOT_PY, "-u", NODES_PY, "controller", "--ctrl-id", "0", "--bind-ip", "10.45.1.1", "--port", "7000"],
                log_dir / "controller-0.log",
            )
        else:
            spec = scl.build_scaled_spec(args.scenario)
            for i in range(spec["num_bots"]):
                start_proc(
                    f"controller-{i}",
                    [ROBOT_PY, "-u", NODES_PY, "controller", "--ctrl-id", str(i),
                     "--bind-ip", "10.45.1.1", "--port", str(7000 + i)],
                    log_dir / f"controller-{i}.log",
                )

        for i, u in enumerate(ues):
            ctrl_port = 7000 if rcfg["shared_ctrl"] else (7000 + i)
            start_proc(
                f"modem-{i}",
                ["ip", "netns", "exec", u["netns"],
                 sys.executable, "-u", NODES_PY, "modem",
                 "--ue-idx", str(i),
                 "--unix-sock", str(sock_dir / f"modem{i}.sock"),
                 "--arena-sock", str(sock_dir / f"arena{i}.sock"),
                 "--ue-port", str(6000 + i),
                 "--ctrl-ip", "10.45.1.1",
                 "--ctrl-port", str(ctrl_port)],
                log_dir / f"modem-{i}.log",
            )

        for u_idx, mbps in rcfg["bg_dl_targets"]:
            start_proc(
                f"bg-dl-ue{u_idx}",
                [sys.executable, "-u", NODES_PY, "bg_traffic",
                 "--target-ip", ues[u_idx]["ipv4"], "--target-port", "9999", "--mbps", str(mbps)],
                log_dir / f"bg-dl-ue{u_idx}.log",
            )

        for u_idx, mbps in rcfg["ul_cam_targets"]:
            start_proc(
                f"ul-cam-ue{u_idx}",
                ["ip", "netns", "exec", ues[u_idx]["netns"],
                 sys.executable, "-u", NODES_PY, "ul_cam",
                 "--ue-idx", str(u_idx), "--edge-ip", "10.45.1.1",
                 "--edge-port", str(8500 + u_idx), "--mbps", str(mbps)],
                log_dir / f"ul-cam-ue{u_idx}.log",
            )

        time.sleep(1.0)
        window_start_t = time.monotonic() - broker_start_mono

        if args.distributed:
            os.chmod(out_dir, 0o777)
            os.chmod(log_dir, 0o777)
            ready_file = out_dir / "hil_ready.json"
            done_file = out_dir / "hil_done.flag"
            ready_file.write_text(json.dumps({
                "ready": True,
                "scenario": args.scenario,
                "duration_s": duration_s,
                "num_ues": num_ues,
                "shared_ctrl": rcfg["shared_ctrl"],
                "prune_th": prune_th,
                "window_start_t": round(window_start_t, 3),
            }, indent=2), encoding="utf-8")
            print(f"[{args.scenario}] DISTRIBUTED HIL READY -> waiting for remote Spark Arena ({done_file})...", flush=True)
            wait_deadline = time.monotonic() + duration_s + 90.0
            while not done_file.exists() and time.monotonic() < wait_deadline:
                time.sleep(0.25)
            window_end_t = time.monotonic() - broker_start_mono
            if not done_file.exists():
                raise RuntimeError("Distributed HIL timed out waiting for hil_done.flag")
        else:
            # 7. Launch live Physical AI Arena locally
            print(f"[{args.scenario}] launching live 29-DOF Running G1 Arena ({duration_s}s)...", flush=True)
            arena_cmd = [
                ROBOT_PY, "-u", NODES_PY, "arena",
                "--scenario", args.scenario,
                "--duration-s", str(duration_s),
                "--sock-dir", str(sock_dir),
                "--out-dir", str(out_dir),
                "--control-endpoint", control_ep,
                "--links-json", str(cfg_dir / "links_meta.json"),
                "--hit-ms", str(args.hit_ms),
                "--channel-source", args.channel_source,
                "--task-mode", args.task_mode,
                "--seed", str(args.seed),
            ]
            if args.prune_mode in ("prune_fold", "prune_drop"):
                arena_cmd.extend(["--prune-threshold-db", str(prune_th)])

            arena_log = (log_dir / "arena.log").open("w", encoding="utf-8")
            arena_res = subprocess.run(arena_cmd, stdout=arena_log, stderr=subprocess.STDOUT, check=False)
            arena_log.close()
            window_end_t = time.monotonic() - broker_start_mono
            if arena_res.returncode != 0:
                raise RuntimeError(f"arena failed rc={arena_res.returncode}, check {log_dir / 'arena.log'}")

        # Gracefully stop edge vision / box CNN controllers first so they flush stats & received frames!
        for pname, pproc in reversed(procs):
            if pname in ("box-cnn-ctrl", "edge-vision"):
                rsc.stop_group(pproc)
        time.sleep(0.3)
        # Gracefully stop broker first to flush event=process_latency_summary
        if broker_proc is not None:
            rsc.stop_group(broker_proc)
            time.sleep(0.5)

        arena_sum = json.loads((out_dir / "arena_summary.json").read_text(encoding="utf-8"))
        edge_cnn_stats = json.loads((out_dir / "edge_cnn_stats.json").read_text(encoding="utf-8")) if (out_dir / "edge_cnn_stats.json").exists() else None
        edge_vis_stats = json.loads((out_dir / "edge_vision_stats.json").read_text(encoding="utf-8")) if (out_dir / "edge_vision_stats.json").exists() else None
        broker_kpis = rsc.parse_broker_log(log_dir / "broker.log", window_start_t, window_end_t)
        pruning_kpis = parse_pruning_events(log_dir / "broker.log", window_start_t, window_end_t)
        ue_kpis = rsc.parse_srsue_metrics(log_dir, ues)
        gnb_kpis = rsc.parse_gnb_console(log_dir, cells)

        proc_lat: dict[str, dict[str, float]] = {}
        for ln in (log_dir / "broker.log").read_text(encoding="utf-8", errors="ignore").splitlines():
            if "event=process_latency_summary" in ln:
                kv = dict(tok.split("=", 1) for tok in ln.split() if "=" in tok)
                dev = kv.get("node", kv.get("device", "?"))
                proc_lat[dev] = {
                    "p50_us": float(kv.get("p50_us", 0)),
                    "p99_us": float(kv.get("p99_us", 0)),
                    "max_us": float(kv.get("max_us", 0)),
                }

        full_summary = {
            "scenario": args.scenario,
            "status": "ok",
            "backend": args.backend,
            "prune_mode": args.prune_mode,
            "prune_threshold_db": prune_th if args.prune_mode != "dense" else None,
            "prune_hysteresis_db": prune_hys if args.prune_mode != "dense" else None,
            "hit_ms": args.hit_ms,
            "channel_source": args.channel_source,
            "task_mode": args.task_mode,
            "distributed_3machine": args.distributed,
            "cells": num_cells,
            "ues": num_ues,
            "edges": len(links_meta) * 2,
            "attach_elapsed_s": attach_s,
            "window_t": [round(window_start_t, 2), round(window_end_t, 2)],
            "arena": arena_sum,
            "edge_cnn": edge_cnn_stats,
            "edge_vision": edge_vis_stats,
            "broker": broker_kpis,
            "pruning": pruning_kpis,
            "broker_proc_latency": proc_lat,
            "ue_kpis": ue_kpis,
            "gnb_kpis": gnb_kpis,
        }
        (out_dir / "suite_summary.json").write_text(json.dumps(full_summary, indent=2), encoding="utf-8")
        if args.distributed:
            os.chmod(out_dir / "suite_summary.json", 0o666)

        print(f"[{args.scenario}] COMPLETE!", flush=True)
        compact = {
            "scenario": args.scenario,
            "prune_mode": args.prune_mode,
            "hit_ms": args.hit_ms,
            "edges": len(links_meta) * 2,
            "bots": arena_sum["bots"],
            "handovers": len(arena_sum["handover_events"]),
            "broker_rt_min": broker_kpis.get("rt_ratio_all_min"),
            "gnb_call_p99_max_us": broker_kpis.get("gnb_call_p99_max_us"),
            "ue_call_p99_max_us": broker_kpis.get("ue_call_p99_max_us"),
            "gpu_kernel_us": broker_kpis.get("gpu_kernel_us"),
            "pruning_mean_active": pruning_kpis.get("mean_active_edges"),
            "pruning_mean_pruned": pruning_kpis.get("mean_pruned_edges"),
            "pruning_pct": pruning_kpis.get("mean_pruned_pct"),
            "chan_updates_ok": arena_sum["chan_updates_ok"],
        }
        print(json.dumps(compact, indent=2), flush=True)
    finally:
        for _, p in reversed(procs):
            rsc.stop_group(p)
        for ns in created_netns:
            subprocess.run(["ip", "netns", "del", ns], stderr=subprocess.DEVNULL)
        subprocess.run(["ip", "link", "del", "ogstun"], stderr=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
