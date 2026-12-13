#!/usr/bin/env python3
"""Multi-Trial (N=5 trials/condition) Benchmark-Grade Real Physical AI x Live-5G Suite.

Runs formal Goal-Predicate + Randomized Initial-Perturbation trials across:
  - S1 (3 conditions x 5 trials = 15 live-5G runs): Real TUM policy.pt Depth-CNN Box Pick-Place
  - S2 (3 conditions x 5 trials = 15 live-5G 3M-HIL runs): Real Onboard RGB Cam + Edge CV 6-Bay Patrol
  - S3 (4 policies   x 5 trials = 20 live-5G 3M-HIL runs = 20 robot-missions/policy): 4-Robot Fleet + H1 RGB Cam

Resumable: automatically skips any trial that already has a valid `suite_summary.json`.
Outputs raw runs & aggregate JSON to `/home/minwoo/ocudu-work/physical-ai-mvp/real_physical_ai_runs/multitrial/`.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

import numpy as np

BASE = Path("/home/minwoo/ocudu-work/physical-ai-mvp")
MT_ROOT = BASE / "real_physical_ai_runs" / "multitrial"
MT_ROOT.mkdir(parents=True, exist_ok=True)
ROBOT_PY = "/home/minwoo/ocudu-work/venvs/robot/bin/python"

# Controlled reproducible initial box perturbations for S1 (within TUM +-0.20m domain randomization)
S1_TRIALS = [
    {"seed": 101, "box_dx":  0.00, "box_dy":  0.00, "box_dyaw":   0.0},
    {"seed": 102, "box_dx":  0.06, "box_dy": -0.05, "box_dyaw":   8.0},
    {"seed": 103, "box_dx": -0.06, "box_dy":  0.05, "box_dyaw":  -8.0},
    {"seed": 104, "box_dx":  0.05, "box_dy":  0.07, "box_dyaw": -10.0},
    {"seed": 105, "box_dx": -0.05, "box_dy": -0.07, "box_dyaw":  10.0},
]

# Controlled reproducible seeds for S2 & S3 (trial 0 nominal, trials 1..4 seeded init-jitter)
HIL_TRIALS = [
    {"seed": 101, "init_jitter": False},
    {"seed": 102, "init_jitter": True},
    {"seed": 103, "init_jitter": True},
    {"seed": 104, "init_jitter": True},
    {"seed": 105, "init_jitter": True},
]

S1_CONDITIONS = [
    ("s1_isolated",      "s1_6cell_isolated", "prune_fold"),
    ("s1_cg_dense",      "s1_6cell_cg",       "dense"),
    ("s1_cg_prune_fold", "s1_6cell_cg",       "prune_fold"),
]

S2_CONDITIONS = [
    ("s2_noho",          "s2_6cell_noho",     "prune_fold", 58.0, 0),
    ("s2_ho_dense",      "s2_6cell_ho",       "dense",      58.0, 0),
    ("s2_ho_prune_fold", "s2_6cell_ho",       "prune_fold", 58.0, 0),
]

S3_CONDITIONS = [
    ("s3_star",           "s3_4cell_star",     "prune_fold", 16.0, 1),
    ("s3_maxrsrp",        "s3_4cell_nearest",  "prune_fold", 16.0, 1),
    ("s3_cre_dense",      "s3_4cell_balanced", "dense",      16.0, 1),
    ("s3_cre_prune_fold", "s3_4cell_balanced", "prune_fold", 16.0, 1),
]


def cleanup_stale_dockers() -> None:
    subprocess.run(
        "docker ps -q --filter ancestor=scaling-eval-rtx:tmp | xargs -r docker rm -f",
        shell=True, check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )


def rm_root_dir(path: Path) -> None:
    if not path.exists():
        return
    try:
        shutil.rmtree(path)
    except PermissionError:
        rel = path.relative_to(BASE / "real_physical_ai_runs")
        subprocess.run([
            "docker", "run", "--rm", "-v", f"{BASE / 'real_physical_ai_runs'}:/runs",
            "scaling-eval-rtx:tmp", "rm", "-rf", f"/runs/{rel}",
        ], check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wilson_ci_pct(k: int, n: int, z: float = 1.96) -> tuple[float, float]:
    if n <= 0:
        return (0.0, 0.0)
    p = k / n
    denom = 1.0 + z * z / n
    center = (p + z * z / (2.0 * n)) / denom
    half = (z * math.sqrt((p * (1.0 - p) + z * z / (4.0 * n)) / n)) / denom
    return (round(max(0.0, center - half) * 100.0, 2), round(min(1.0, center + half) * 100.0, 2))


def run_s1_trial(cond_name: str, scenario: str, prune_mode: str, trial_idx: int, tcfg: dict, force: bool = False) -> dict:
    out_dir = MT_ROOT / cond_name / f"trial_{trial_idx}"
    sum_p = out_dir / "suite_summary.json"
    if sum_p.exists() and not force:
        try:
            d = json.loads(sum_p.read_text(encoding="utf-8"))
            if d.get("status") == "ok" and "placement_error_cm" in d["arena"]["bots"]["h0"]:
                print(f"[SKIP] {cond_name}/trial_{trial_idx} already completed.", flush=True)
                return d
        except Exception:
            pass

    cleanup_stale_dockers()
    rm_root_dir(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    seed = tcfg["seed"]

    print(
        f"\n[S1 {cond_name} T{trial_idx}] scen={scenario} prune={prune_mode} seed={seed} "
        f"dx={tcfg['box_dx']:+.2f}m dy={tcfg['box_dy']:+.2f}m dyaw={tcfg['box_dyaw']:+.0f}deg",
        flush=True,
    )
    docker_cmd = [
        "docker", "run", "--rm", "--gpus", "all",
        "--cap-add=NET_ADMIN", "--cap-add=SYS_ADMIN",
        "--security-opt", "apparmor=unconfined",
        "--device=/dev/net/tun",
        "-p", "192.168.50.10:5559:5559/tcp",
        "-p", "192.168.50.10:16000-16006:16000-16006/udp",
        "-v", "/home/minwoo/ocudu-work:/home/minwoo/ocudu-work",
        "-v", "/home/minwoo/ocudu-work/ocudu-native-workspace:/home/hyunsoo/ocudu-native-workspace",
        "-v", "/home/minwoo/miniconda3:/home/minwoo/miniconda3:ro",
        "-v", "/usr/local/cuda-13.0:/usr/local/cuda-13.0:ro",
        "scaling-eval-rtx:tmp",
        "python3", "-u", str(BASE / "run_scaled_5g.py"),
        "--scenario", scenario,
        "--out-dir", str(out_dir),
        "--channel-source", "nv_warehouse_rt",
        "--prune-mode", prune_mode,
        "--duration-s", "10.5",
        "--distributed",
        "--controller-mode", "box_cnn",
        "--seed", str(seed),
    ]
    tmp_log = Path(f"/tmp/mt_s1_{cond_name}_t{trial_idx}.log")
    df = tmp_log.open("w", encoding="utf-8")
    dproc = subprocess.Popen(docker_cmd, stdout=df, stderr=subprocess.STDOUT)
    try:
        ready_f = out_dir / "hil_ready.json"
        dl = time.monotonic() + 75.0
        while not ready_f.exists() and time.monotonic() < dl:
            if dproc.poll() is not None:
                raise RuntimeError(f"Docker exited early rc={dproc.returncode}, check {tmp_log}")
            time.sleep(0.25)
        if not ready_f.exists():
            raise RuntimeError(f"Timeout waiting for {ready_f}")

        env = os.environ.copy()
        env["MUJOCO_GL"] = "egl"
        arena_cmd = [
            ROBOT_PY, "-u", str(BASE / "real_box_5g_nodes.py"), "box_arena",
            "--scenario", scenario,
            "--out-dir", str(out_dir),
            "--remote-modem-host", "192.168.50.10",
            "--remote-modem-port", "16000",
            "--control-endpoint", "tcp://192.168.50.10:5559",
            "--links-json", str(out_dir / "configs/links_meta.json"),
            "--rf-origin-x", "7.6",
            "--rf-origin-y", "1.5",
            "--box-dx", str(tcfg["box_dx"]),
            "--box-dy", str(tcfg["box_dy"]),
            "--box-dyaw-deg", str(tcfg["box_dyaw"]),
            "--seed", str(seed),
        ]
        ar = subprocess.run(arena_cmd, env=env, check=False)
        if ar.returncode != 0:
            raise RuntimeError(f"box_arena failed rc={ar.returncode}")

        (out_dir / "hil_done.flag").write_text("done\n", encoding="utf-8")
        dproc.wait(timeout=90)
        df.close()
        if dproc.returncode != 0:
            raise RuntimeError(f"Docker summary failed rc={dproc.returncode}, check {tmp_log}")
        shutil.copy2(tmp_log, out_dir / "logs" / "rtx_docker.log")
        s = json.loads(sum_p.read_text(encoding="utf-8"))
        b = s["arena"]["bots"]["h0"]
        ec = s.get("edge_cnn") or {}
        print(
            f"[DONE S1 {cond_name} T{trial_idx}] GOAL_OK={b['real_pick_and_place_success']} prog={b['task_progress_pct']}% "
            f"err={b['placement_error_cm']}cm max_z={b['box_max_z_m']}m fell={b['fell']}({b['fall_time_s']}) "
            f"del={b['delivery_pct']}% depth={ec.get('depth_rx_frames')}/{b['depth_tx_frames']} rt={s['broker'].get('rt_ratio_all_min')}",
            flush=True,
        )
        return s
    finally:
        if dproc.poll() is None:
            dproc.terminate()
            try:
                dproc.wait(timeout=10)
            except Exception:
                dproc.kill()
        if not df.closed:
            df.close()


def run_hil_trial(cond_name: str, scenario: str, prune_mode: str, dur_s: float, cam_bot: int, trial_idx: int, tcfg: dict, force: bool = False) -> dict:
    out_dir = MT_ROOT / cond_name / f"trial_{trial_idx}"
    sum_p = out_dir / "suite_summary.json"
    if sum_p.exists() and not force:
        try:
            d = json.loads(sum_p.read_text(encoding="utf-8"))
            if d.get("status") == "ok" and "goal_evaluation" in d["arena"]:
                print(f"[SKIP] {cond_name}/trial_{trial_idx} already completed.", flush=True)
                return d
        except Exception:
            pass

    last_err = None
    for attempt in range(1, 4):
        cleanup_stale_dockers()
        rm_root_dir(out_dir)

        eff_seed = int(tcfg["seed"]) + (attempt - 1) * 17
        cmd = [
            ROBOT_PY, "-u", str(BASE / "run_3machine_hil.py"),
            "--scenario", scenario,
            "--out-dir", str(out_dir),
            "--channel-source", "nv_warehouse_rt",
            "--task-mode", "simple",
            "--enable-real-camera",
            "--cam-bot-idx", str(cam_bot),
            "--prune-mode", prune_mode,
            "--duration-s", str(dur_s),
            "--seed", str(eff_seed),
        ]
        if tcfg["init_jitter"]:
            cmd.append("--init-jitter")

        print(
            f"\n[HIL {cond_name} T{trial_idx} (try {attempt}/3)] scen={scenario} prune={prune_mode} dur={dur_s}s "
            f"seed={eff_seed} jitter={tcfg['init_jitter']}",
            flush=True,
        )
        t0 = time.monotonic()
        res = subprocess.run(cmd, check=False)
        dt = time.monotonic() - t0
        if res.returncode == 0 and sum_p.exists():
            break
        last_err = f"HIL {cond_name}/trial_{trial_idx} failed rc={res.returncode} after {dt:.1f}s"
        print(f"[RETRY] {last_err} -> retrying after 3s...", flush=True)
        time.sleep(3.0)
    else:
        raise RuntimeError(last_err or f"HIL {cond_name}/trial_{trial_idx} failed")

    s = json.loads(sum_p.read_text(encoding="utf-8"))
    ge = s["arena"]["goal_evaluation"]
    ck = s["arena"].get("real_camera_kpis") or {}
    print(
        f"[DONE {cond_name} T{trial_idx}] elapsed={dt:.1f}s bots_ok={ge['robots_succeeded']}/{ge['robots_total']} "
        f"prog={ge['mean_task_progress_pct']}% sens={ck.get('sensing_completion_pct')}% "
        f"stations={ck.get('cv_gates_detected')}/{ck.get('cv_gates_total')} dwell={ck.get('station_sensed_s')} "
        f"cam_rx={ck.get('frame_delivery_pct')}% rt={s['broker'].get('rt_ratio_all_min')} prn={s.get('pruning',{}).get('mean_pruned_pct')}%",
        flush=True,
    )
    return s


def aggregate_all() -> dict[str, Any]:
    agg: dict[str, Any] = {"generated_at": time.strftime("%Y-%m-%d %H:%M:%S"), "conditions": {}}

    def mean_safe(vals: list[float | None]) -> float | None:
        v = [float(x) for x in vals if x is not None]
        return round(float(np.mean(v)), 3) if v else None

    def std_safe(vals: list[float | None]) -> float | None:
        v = [float(x) for x in vals if x is not None]
        return round(float(np.std(v, ddof=0)), 3) if v else None

    # S1
    for cname, scen, pm in S1_CONDITIONS:
        trials = []
        for ti in range(len(S1_TRIALS)):
            p = MT_ROOT / cname / f"trial_{ti}" / "suite_summary.json"
            if p.exists():
                trials.append(json.loads(p.read_text(encoding="utf-8")))
        if not trials:
            continue
        n = len(trials)
        ok_cnt = sum(1 for d in trials if d["arena"]["bots"]["h0"].get("real_pick_and_place_success"))
        fail_cnt = n - ok_cnt
        sr_ci = wilson_ci_pct(ok_cnt, n)
        fr_ci = wilson_ci_pct(fail_cnt, n)
        sub_reach = sum(1 for d in trials if d["arena"]["bots"]["h0"]["subtasks"]["reach_ok"])
        sub_lift = sum(1 for d in trials if d["arena"]["bots"]["h0"]["subtasks"]["lift_ok"])
        sub_carry = sum(1 for d in trials if d["arena"]["bots"]["h0"]["subtasks"]["carry_ok"])
        sub_place = sum(1 for d in trials if d["arena"]["bots"]["h0"]["subtasks"]["place_ok"])
        ctrl_losses = [max(0.0, 100.0 - float(d["arena"]["bots"]["h0"]["delivery_pct"])) for d in trials]
        depth_losses = [
            max(0.0, 100.0 * (1.0 - float((d.get("edge_cnn") or {}).get("depth_rx_frames", 0)) / max(1, d["arena"]["bots"]["h0"]["depth_tx_frames"])))
            for d in trials
        ]
        agg["conditions"][cname] = {
            "family": "s1",
            "scenario": scen,
            "prune_mode": pm,
            "n_trials": n,
            "n_missions": n,
            "success_count": ok_cnt,
            "fail_count": fail_cnt,
            "task_success_rate_pct": round(100.0 * ok_cnt / n, 2),
            "task_success_ci95": list(sr_ci),
            "task_failing_rate_pct": round(100.0 * fail_cnt / n, 2),
            "task_failing_ci95": list(fr_ci),
            "task_progress_mean_pct": mean_safe([d["arena"]["bots"]["h0"]["task_progress_pct"] for d in trials]),
            "task_progress_std_pct": std_safe([d["arena"]["bots"]["h0"]["task_progress_pct"] for d in trials]),
            "subtask_rates_pct": {
                "reach": round(100.0 * sub_reach / n, 1),
                "lift": round(100.0 * sub_lift / n, 1),
                "carry": round(100.0 * sub_carry / n, 1),
                "place": round(100.0 * sub_place / n, 1),
            },
            "placement_error_cm_mean": mean_safe([d["arena"]["bots"]["h0"]["placement_error_cm"] for d in trials]),
            "placement_error_cm_std": std_safe([d["arena"]["bots"]["h0"]["placement_error_cm"] for d in trials]),
            "box_max_z_m_mean": mean_safe([d["arena"]["bots"]["h0"]["box_max_z_m"] for d in trials]),
            "ctrl_loss_pct_mean": mean_safe(ctrl_losses),
            "ctrl_loss_pct_std": std_safe(ctrl_losses),
            "sensor_loss_pct_mean": mean_safe(depth_losses),
            "sensor_loss_pct_std": std_safe(depth_losses),
            "rtt_p50_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["rtt"]["p50_ms"] for d in trials]),
            "rtt_p99_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["rtt"]["p99_ms"] for d in trials]),
            "peak_aoi_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["aoi"]["max_ms"] for d in trials]),
            "rt_min_mean": mean_safe([d["broker"].get("rt_ratio_all_min") for d in trials]),
            "gnb_p99_us_mean": mean_safe([d["broker"].get("gnb_call_p99_us") for d in trials]),
            "pruned_pct_mean": mean_safe([d.get("pruning", {}).get("mean_pruned_pct") for d in trials]),
            "ul_sensor_kbps_mean": mean_safe([(d.get("edge_cnn") or {}).get("ul_depth_kbps") for d in trials]),
            "per_trial": [
                {
                    "trial": ti,
                    "success": bool(d["arena"]["bots"]["h0"]["real_pick_and_place_success"]),
                    "progress_pct": d["arena"]["bots"]["h0"]["task_progress_pct"],
                    "placement_error_cm": d["arena"]["bots"]["h0"]["placement_error_cm"],
                    "box_max_z_m": d["arena"]["bots"]["h0"]["box_max_z_m"],
                    "fell": d["arena"]["bots"]["h0"]["fell"],
                    "fall_time_s": d["arena"]["bots"]["h0"]["fall_time_s"],
                    "ctrl_deliv_pct": d["arena"]["bots"]["h0"]["delivery_pct"],
                    "depth_rx": (d.get("edge_cnn") or {}).get("depth_rx_frames"),
                    "depth_tx": d["arena"]["bots"]["h0"]["depth_tx_frames"],
                    "rt_min": d["broker"].get("rt_ratio_all_min"),
                }
                for ti, d in enumerate(trials)
            ],
        }

    # S2
    for cname, scen, pm, dur, cb in S2_CONDITIONS:
        trials = []
        for ti in range(len(HIL_TRIALS)):
            p = MT_ROOT / cname / f"trial_{ti}" / "suite_summary.json"
            if p.exists():
                trials.append(json.loads(p.read_text(encoding="utf-8")))
        if not trials:
            continue
        n = len(trials)
        ok_cnt = sum(1 for d in trials if d["arena"]["bots"]["h0"]["task_goal_success"])
        fail_cnt = n - ok_cnt
        ctrl_losses = [max(0.0, 100.0 - float(d["arena"]["bots"]["h0"]["delivery_pct"])) for d in trials]
        cam_losses = [max(0.0, 100.0 - float((d["arena"].get("real_camera_kpis") or {}).get("frame_delivery_pct", 0.0))) for d in trials]
        cv_pcts = [
            100.0 * float((d["arena"].get("real_camera_kpis") or {}).get("cv_gates_detected", 0))
            / max(1.0, float((d["arena"].get("real_camera_kpis") or {}).get("cv_gates_total", 3)))
            for d in trials
        ]
        sens_pcts = [float((d["arena"].get("real_camera_kpis") or {}).get("sensing_completion_pct", 0.0)) for d in trials]
        agg["conditions"][cname] = {
            "family": "s2",
            "scenario": scen,
            "prune_mode": pm,
            "n_trials": n,
            "n_missions": n,
            "success_count": ok_cnt,
            "fail_count": fail_cnt,
            "task_success_rate_pct": round(100.0 * ok_cnt / n, 2),
            "task_success_ci95": list(wilson_ci_pct(ok_cnt, n)),
            "task_failing_rate_pct": round(100.0 * fail_cnt / n, 2),
            "task_failing_ci95": list(wilson_ci_pct(fail_cnt, n)),
            "task_progress_mean_pct": mean_safe([d["arena"]["bots"]["h0"]["task_progress_pct"] for d in trials]),
            "task_progress_std_pct": std_safe([d["arena"]["bots"]["h0"]["task_progress_pct"] for d in trials]),
            "sensing_completion_mean_pct": mean_safe(sens_pcts),
            "sensing_completion_std_pct": std_safe(sens_pcts),
            "cv_gate_completion_mean_pct": mean_safe(cv_pcts),
            "cv_gate_completion_std_pct": std_safe(cv_pcts),
            "final_x_m_mean": mean_safe([d["arena"]["bots"]["h0"]["final_x_m"] for d in trials]),
            "goal_error_m_mean": mean_safe([d["arena"]["bots"]["h0"]["goal_error_m"] for d in trials]),
            "ctrl_loss_pct_mean": mean_safe(ctrl_losses),
            "ctrl_loss_pct_std": std_safe(ctrl_losses),
            "sensor_loss_pct_mean": mean_safe(cam_losses),
            "sensor_loss_pct_std": std_safe(cam_losses),
            "rtt_p50_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["rtt"]["p50_ms"] for d in trials]),
            "rtt_p99_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["rtt"]["p99_ms"] for d in trials]),
            "peak_aoi_ms_mean": mean_safe([d["arena"]["bots"]["h0"]["aoi"]["max_ms"] for d in trials]),
            "vision_p99_ms_mean": mean_safe([(d["arena"].get("real_camera_kpis") or {}).get("vision_rtt_p99_ms") for d in trials]),
            "ul_sensor_kbps_mean": mean_safe([(d.get("edge_vision") or {}).get("ul_cam_kbps") for d in trials]),
            "rt_min_mean": mean_safe([d["broker"].get("rt_ratio_all_min") for d in trials]),
            "gnb_p99_us_mean": mean_safe([d["broker"].get("gnb_call_p99_us") for d in trials]),
            "pruned_pct_mean": mean_safe([d.get("pruning", {}).get("mean_pruned_pct") for d in trials]),
            "per_trial": [
                {
                    "trial": ti,
                    "success": bool(d["arena"]["bots"]["h0"]["task_goal_success"]),
                    "progress_pct": d["arena"]["bots"]["h0"]["task_progress_pct"],
                    "sensing_completion_pct": (d["arena"].get("real_camera_kpis") or {}).get("sensing_completion_pct"),
                    "station_sensed_s": (d["arena"].get("real_camera_kpis") or {}).get("station_sensed_s"),
                    "final_x_m": d["arena"]["bots"]["h0"]["final_x_m"],
                    "cv_gates": (d["arena"].get("real_camera_kpis") or {}).get("cv_gates_detected"),
                    "cv_total": (d["arena"].get("real_camera_kpis") or {}).get("cv_gates_total", 3),
                    "fell": d["arena"]["bots"]["h0"]["fell"],
                    "fall_time_s": d["arena"]["bots"]["h0"]["fall_time_s"],
                    "rt_min": d["broker"].get("rt_ratio_all_min"),
                }
                for ti, d in enumerate(trials)
            ],
        }

    # S3 (4 robots per trial -> 20 robot-missions across 5 trials!)
    for cname, scen, pm, dur, cb in S3_CONDITIONS:
        trials = []
        for ti in range(len(HIL_TRIALS)):
            p = MT_ROOT / cname / f"trial_{ti}" / "suite_summary.json"
            if p.exists():
                trials.append(json.loads(p.read_text(encoding="utf-8")))
        if not trials:
            continue
        n = len(trials)
        tot_missions = sum(d["arena"]["goal_evaluation"]["robots_total"] for d in trials)
        ok_missions = sum(d["arena"]["goal_evaluation"]["robots_succeeded"] for d in trials)
        fail_missions = tot_missions - ok_missions
        fleet_all_ok = sum(1 for d in trials if d["arena"]["goal_evaluation"]["fleet_all_success"])
        worst_ctrl_losses = [max(max(0.0, 100.0 - float(b["delivery_pct"])) for b in d["arena"]["bots"].values()) for d in trials]
        cam_losses = [max(0.0, 100.0 - float((d["arena"].get("real_camera_kpis") or {}).get("frame_delivery_pct", 0.0))) for d in trials]
        cv_pcts = [
            100.0 * float((d["arena"].get("real_camera_kpis") or {}).get("cv_gates_detected", 0))
            / max(1.0, float((d["arena"].get("real_camera_kpis") or {}).get("cv_gates_total", 2)))
            for d in trials
        ]
        sens_pcts = [float((d["arena"].get("real_camera_kpis") or {}).get("sensing_completion_pct", 0.0)) for d in trials]
        all_bot_progs = [b["task_progress_pct"] for d in trials for b in d["arena"]["bots"].values()]
        agg["conditions"][cname] = {
            "family": "s3",
            "scenario": scen,
            "prune_mode": pm,
            "n_trials": n,
            "n_missions": tot_missions,
            "success_count": ok_missions,
            "fail_count": fail_missions,
            "task_success_rate_pct": round(100.0 * ok_missions / max(1, tot_missions), 2),
            "task_success_ci95": list(wilson_ci_pct(ok_missions, tot_missions)),
            "task_failing_rate_pct": round(100.0 * fail_missions / max(1, tot_missions), 2),
            "task_failing_ci95": list(wilson_ci_pct(fail_missions, tot_missions)),
            "fleet_all_success_count": fleet_all_ok,
            "fleet_all_success_rate_pct": round(100.0 * fleet_all_ok / n, 2),
            "task_progress_mean_pct": mean_safe(all_bot_progs),
            "task_progress_std_pct": std_safe(all_bot_progs),
            "sensing_completion_mean_pct": mean_safe(sens_pcts),
            "sensing_completion_std_pct": std_safe(sens_pcts),
            "cv_gate_completion_mean_pct": mean_safe(cv_pcts),
            "ctrl_loss_pct_mean": mean_safe(worst_ctrl_losses),
            "ctrl_loss_pct_std": std_safe(worst_ctrl_losses),
            "sensor_loss_pct_mean": mean_safe(cam_losses),
            "sensor_loss_pct_std": std_safe(cam_losses),
            "rtt_p50_ms_mean": mean_safe([max((b["rtt"]["p50_ms"] or 0.0) for b in d["arena"]["bots"].values()) for d in trials]),
            "rtt_p99_ms_mean": mean_safe([max((b["rtt"]["p99_ms"] or 0.0) for b in d["arena"]["bots"].values()) for d in trials]),
            "peak_aoi_ms_mean": mean_safe([max((b["aoi"]["max_ms"] or 0.0) for b in d["arena"]["bots"].values()) for d in trials]),
            "h1_vision_p99_ms_mean": mean_safe([(d["arena"].get("real_camera_kpis") or {}).get("vision_rtt_p99_ms") for d in trials]),
            "ul_sensor_kbps_mean": mean_safe([(d.get("edge_vision") or {}).get("ul_cam_kbps") for d in trials]),
            "rt_min_mean": mean_safe([d["broker"].get("rt_ratio_all_min") for d in trials]),
            "gnb_p99_us_mean": mean_safe([d["broker"].get("gnb_call_p99_us") for d in trials]),
            "pruned_pct_mean": mean_safe([d.get("pruning", {}).get("mean_pruned_pct") for d in trials]),
            "per_trial": [
                {
                    "trial": ti,
                    "robots_ok": d["arena"]["goal_evaluation"]["robots_succeeded"],
                    "robots_total": d["arena"]["goal_evaluation"]["robots_total"],
                    "fleet_all_ok": d["arena"]["goal_evaluation"]["fleet_all_success"],
                    "mean_progress_pct": d["arena"]["goal_evaluation"]["mean_task_progress_pct"],
                    "h1_sensing_pct": (d["arena"].get("real_camera_kpis") or {}).get("sensing_completion_pct"),
                    "h1_station_sensed_s": (d["arena"].get("real_camera_kpis") or {}).get("station_sensed_s"),
                    "h1_cv_gates": (d["arena"].get("real_camera_kpis") or {}).get("cv_gates_detected"),
                    "rt_min": d["broker"].get("rt_ratio_all_min"),
                }
                for ti, d in enumerate(trials)
            ],
        }

    out_p = MT_ROOT / "multitrial_aggregate.json"
    out_p.write_text(json.dumps(agg, indent=2), encoding="utf-8")
    print(f"\n[AGGREGATE] saved {out_p}", flush=True)
    return agg


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", choices=["all", "s1", "s2", "s3", "agg"], default="all")
    ap.add_argument("--trials", type=int, default=5)
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    n_t = max(1, min(5, args.trials))
    if args.suite in ("all", "s1"):
        for cname, scen, pm in S1_CONDITIONS:
            for ti in range(n_t):
                run_s1_trial(cname, scen, pm, ti, S1_TRIALS[ti], force=args.force)
                time.sleep(1.5)
        aggregate_all()

    if args.suite in ("all", "s2"):
        for cname, scen, pm, dur, cb in S2_CONDITIONS:
            for ti in range(n_t):
                run_hil_trial(cname, scen, pm, dur, cb, ti, HIL_TRIALS[ti], force=args.force)
                time.sleep(1.5)
        aggregate_all()

    if args.suite in ("all", "s3"):
        for cname, scen, pm, dur, cb in S3_CONDITIONS:
            for ti in range(n_t):
                run_hil_trial(cname, scen, pm, dur, cb, ti, HIL_TRIALS[ti], force=args.force)
                time.sleep(1.5)
        aggregate_all()

    if args.suite == "agg":
        aggregate_all()


if __name__ == "__main__":
    main()
