#!/usr/bin/env python3
"""3-Machine Wired Hardware-in-the-Loop (HIL) 5G + Physical AI Orchestrator.

Physical Machine Allocation (over 192.168.50.0/24 Wired Ethernet Switch):
  1) RTX   (192.168.50.10): Live 5G RAN (Open5GS + OCUDU gNBs + srsUEs) + RTX 5090 CUDA Channel Broker
  2) Spark (192.168.50.20): Digital Twin Physical AI Arena (MuJoCo 29-DOF Running G1 + Sionna RT Lookup)
  3) Orin  (192.168.50.1) : Embedded Jetson AGX Orin Edge RL Policy Controller (50 Hz Inference)
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scaled_closed_loop as scl  # noqa: E402
import run_scaled_5g as rs5g  # noqa: E402

BASE = Path("/home/minwoo/ocudu-work/physical-ai-mvp")


def run_ssh(host: str, cmd: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", host, cmd],
        check=check,
    )


def stage_remotes(orin_ssh: str, spark_ssh: str, need_meshes: bool = False) -> None:
    """Sync latest code, NVIDIA warehouse maps & bit-exact policy weights to Orin (/dev/shm) and Spark."""
    run_ssh(orin_ssh, "pkill -f '[s]caled_closed_loop.py controller' 2>/dev/null || true; sleep 0.3; mkdir -p /dev/shm/pai-hil/assets/running_policies")
    subprocess.run([
        "rsync", "-az",
        str(BASE / "unitree_g1_sim.py"),
        str(BASE / "warehouse_tasks.py"),
        str(BASE / "scaled_closed_loop.py"),
        f"{orin_ssh}:/dev/shm/pai-hil/",
    ], check=True)
    subprocess.run([
        "rsync", "-az",
        str(BASE / "assets/running_policies/mjlab_g1_29dof_run_np.npz"),
        f"{orin_ssh}:/dev/shm/pai-hil/assets/running_policies/",
    ], check=True)

    run_ssh(spark_ssh, "mkdir -p /home/charles/minwoo-pai-hil/runs /home/charles/minwoo-pai-hil/sionna_maps /home/charles/minwoo-pai-hil/nvidia_warehouse/meshes /home/charles/minwoo-pai-hil/nv_warehouse_v2/textures")
    subprocess.run([
        "rsync", "-az",
        str(BASE / "unitree_g1_sim.py"),
        str(BASE / "channel_physics.py"),
        str(BASE / "factory_scenes.py"),
        str(BASE / "nvidia_warehouse_scene.py"),
        str(BASE / "warehouse_tasks.py"),
        str(BASE / "real_vision_5g_nodes.py"),
        str(BASE / "scaled_closed_loop.py"),
        f"{spark_ssh}:/home/charles/minwoo-pai-hil/",
    ], check=True)
    subprocess.run([
        "rsync", "-az",
        str(BASE / "assets/running_policies/mjlab_g1_29dof_run_np.npz"),
        f"{spark_ssh}:/home/charles/minwoo-pai-hil/assets/running_policies/",
    ], check=True)
    nv_maps = sorted((BASE / "sionna_maps").glob("nv_*_radiomap.npz"))
    if nv_maps:
        subprocess.run([
            "rsync", "-az",
            *[str(p) for p in nv_maps],
            f"{spark_ssh}:/home/charles/minwoo-pai-hil/sionna_maps/",
        ], check=True)
    if need_meshes:
        subprocess.run([
            "rsync", "-az",
            str(BASE / "nvidia_warehouse/meshes") + "/",
            f"{spark_ssh}:/home/charles/minwoo-pai-hil/nvidia_warehouse/meshes/",
        ], check=True)
        subprocess.run([
            "rsync", "-az",
            str(BASE / "nv_warehouse_v2/textures") + "/",
            f"{spark_ssh}:/home/charles/minwoo-pai-hil/nv_warehouse_v2/textures/",
        ], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description="3-Machine Wired HIL 5G + Physical AI Orchestrator")
    ap.add_argument("--scenario", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--channel-source", choices=["3gpp", "sionna_rt", "nv_warehouse_rt"], default="sionna_rt")
    ap.add_argument("--task-mode", choices=["simple", "fancy"], default="simple")
    ap.add_argument("--enable-real-camera", action="store_true")
    ap.add_argument("--cam-bot-idx", type=int, default=0)
    ap.add_argument("--prune-mode", choices=["dense", "prune_fold", "prune_drop"], default="prune_fold")
    ap.add_argument("--prune-threshold-db", type=float, default=None)
    ap.add_argument("--hit-ms", type=float, default=0.0)
    ap.add_argument("--duration-s", type=float, default=0.0)
    ap.add_argument("--rtx-ip", default="192.168.50.10")
    ap.add_argument("--orin-ip", default="192.168.50.1")
    ap.add_argument("--spark-ip", default="192.168.50.20")
    ap.add_argument("--orin-ssh", default="jetson-host")
    ap.add_argument("--spark-ssh", default="spark-host")
    ap.add_argument("--init-jitter", action="store_true")
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args()

    out_dir = Path(args.out_dir).resolve()
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    rcfg = rs5g.scenario_radio_config(args.scenario)
    spec = scl.build_scaled_spec(args.scenario)
    default_dur = rcfg["duration_s"]
    if args.task_mode == "fancy":
        if args.scenario.startswith("s1_6cell_"):
            default_dur = 18.0
        elif args.scenario.startswith("s2_6cell_"):
            default_dur = 38.0
        elif args.scenario.startswith("s3_4cell_"):
            default_dur = 14.0
    dur_s = args.duration_s if args.duration_s > 0 else default_dur
    prune_th = args.prune_threshold_db if args.prune_threshold_db is not None else rcfg["default_prune_th_db"]
    n_ctrls = 1 if rcfg["shared_ctrl"] else spec["num_bots"]

    print(f"[3M-HIL] === {args.scenario} ({args.channel_source}, prune={args.prune_mode}, th={prune_th}dB) ===", flush=True)
    print(f"[3M-HIL] Topology: RTX({args.rtx_ip})=5G+Broker | Spark({args.spark_ip})=MuJoCo+RT | Orin({args.orin_ip})=Edge RL x{n_ctrls}", flush=True)

    stage_remotes(args.orin_ssh, args.spark_ssh, need_meshes=args.enable_real_camera)

    # 1. Start Jetson AGX Orin Edge RL Controllers (keep SSH session alive so /dev/shm persists!)
    orin_cmds = []
    for i in range(n_ctrls):
        orin_cmds.append(
            f"python3 -u /dev/shm/pai-hil/scaled_closed_loop.py controller "
            f"--ctrl-id {i} --bind-ip {args.orin_ip} --port {17000 + i} "
            f"> /dev/shm/pai-hil/ctrl_{i}.log 2>&1 & PIDS=\"$PIDS $!\""
        )
    orin_script = (
        "PIDS=''; trap 'kill $PIDS 2>/dev/null; wait 2>/dev/null; exit 0' TERM INT HUP; "
        + "; ".join(orin_cmds)
        + "; sleep 0.6; head -n 3 /dev/shm/pai-hil/ctrl_*.log; wait"
    )
    tmp_log_dir = Path(f"/tmp/hil_logs_{out_dir.name}")
    if tmp_log_dir.exists():
        shutil.rmtree(tmp_log_dir)
    tmp_log_dir.mkdir(parents=True, exist_ok=True)
    orin_log = (tmp_log_dir / "orin_controllers.log").open("w", encoding="utf-8")
    orin_proc = subprocess.Popen(
        ["ssh", "-o", "BatchMode=yes", args.orin_ssh, orin_script],
        stdout=orin_log, stderr=subprocess.STDOUT,
    )

    docker_proc = None
    try:
        time.sleep(1.5)
        if orin_proc.poll() is not None:
            raise RuntimeError(f"Orin controllers exited early (rc={orin_proc.returncode})")
        print(f"[3M-HIL] [Orin {args.orin_ip}] {n_ctrls} Edge RL Controller(s) listening on UDP 17000..{17000+n_ctrls-1}", flush=True)

        # 2. Start Live 5G RAN + RTX 5090 CUDA Broker inside Docker on RTX (exposed on wired NIC 192.168.50.10)
        docker_cmd = [
            "docker", "run", "--rm", "--gpus", "all",
            "--cap-add=NET_ADMIN", "--cap-add=SYS_ADMIN",
            "--security-opt", "apparmor=unconfined",
            "--device=/dev/net/tun",
            "-p", f"{args.rtx_ip}:5559:5559/tcp",
            "-p", f"{args.rtx_ip}:16000-16009:16000-16009/udp",
            "-p", f"{args.rtx_ip}:16200-16209:16200-16209/udp",
            "-v", "/home/minwoo/ocudu-work:/home/minwoo/ocudu-work",
            "-v", "/home/minwoo/ocudu-work/ocudu-native-workspace:/home/hyunsoo/ocudu-native-workspace",
            "-v", "/home/minwoo/miniconda3:/home/minwoo/miniconda3:ro",
            "-v", "/usr/local/cuda-13.0:/usr/local/cuda-13.0:ro",
            "scaling-eval-rtx:tmp",
            "python3", "-u", "/home/minwoo/ocudu-work/physical-ai-mvp/run_scaled_5g.py",
            "--scenario", args.scenario,
            "--out-dir", str(out_dir),
            "--channel-source", args.channel_source,
            "--task-mode", args.task_mode,
            "--prune-mode", args.prune_mode,
            "--prune-threshold-db", str(prune_th),
            "--hit-ms", str(args.hit_ms),
            "--duration-s", str(dur_s),
            "--distributed",
            "--orin-ip", args.orin_ip,
            "--orin-base-port", "17000",
            "--arena-bridge-base-port", "16000",
            "--seed", str(args.seed),
        ]
        if args.enable_real_camera:
            docker_cmd.append("--enable-vision-server")
        rtx_log = (tmp_log_dir / "rtx_docker.log").open("w", encoding="utf-8")
        docker_proc = subprocess.Popen(docker_cmd, stdout=rtx_log, stderr=subprocess.STDOUT)

        # Wait for RTX 5G stack to attach all UEs and write hil_ready.json
        ready_file = out_dir / "hil_ready.json"
        deadline = time.monotonic() + 90.0
        while not ready_file.exists() and time.monotonic() < deadline:
            if docker_proc.poll() is not None:
                raise RuntimeError(f"RTX 5G Docker exited early (rc={docker_proc.returncode}), check {tmp_log_dir / 'rtx_docker.log'}")
            time.sleep(0.3)
        if not ready_file.exists():
            raise RuntimeError("Timed out waiting for RTX hil_ready.json")
        print(f"[3M-HIL] [RTX  {args.rtx_ip}] Live 5G RAN + GPU Broker READY (all UEs attached!)", flush=True)

        # 3. Copy links_meta.json to Spark and launch remote Physical AI Arena on Spark!
        spark_run_dir = f"/home/charles/minwoo-pai-hil/runs/{out_dir.name}"
        run_ssh(args.spark_ssh, f"rm -rf {spark_run_dir} && mkdir -p {spark_run_dir}")
        subprocess.run([
            "rsync", "-az",
            str(out_dir / "configs/links_meta.json"),
            f"{args.spark_ssh}:{spark_run_dir}/links_meta.json",
        ], check=True)

        prune_arg = f"--prune-threshold-db {prune_th}" if args.prune_mode in ("prune_fold", "prune_drop") else ""
        cam_arg = f"--enable-real-camera --cam-bot-idx {args.cam_bot_idx}" if args.enable_real_camera else ""
        jitter_arg = "--init-jitter" if args.init_jitter else ""
        spark_cmd = (
            f"MUJOCO_GL=egl /home/charles/minwoo-pai-venv/bin/python -u /home/charles/minwoo-pai-hil/scaled_closed_loop.py arena "
            f"--scenario {args.scenario} "
            f"--duration-s {dur_s} "
            f"--out-dir {spark_run_dir} "
            f"--control-endpoint tcp://{args.rtx_ip}:5559 "
            f"--links-json {spark_run_dir}/links_meta.json "
            f"--remote-modem-host {args.rtx_ip} "
            f"--remote-modem-base-port 16000 "
            f"--hit-ms {args.hit_ms} "
            f"--channel-source {args.channel_source} "
            f"--task-mode {args.task_mode} "
            f"{cam_arg} {prune_arg} {jitter_arg} --seed {args.seed}"
        )
        print(f"[3M-HIL] [Spark {args.spark_ip}] Launching remote MuJoCo 29-DOF G1 + {args.channel_source} Arena ({dur_s}s)...", flush=True)
        spark_log = (tmp_log_dir / "spark_arena.log").open("w", encoding="utf-8")
        s_res = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", args.spark_ssh, spark_cmd],
            stdout=spark_log, stderr=subprocess.STDOUT, check=False,
        )
        spark_log.close()
        if s_res.returncode != 0:
            raise RuntimeError(f"Spark Arena failed rc={s_res.returncode}, check {tmp_log_dir / 'spark_arena.log'}")

        # 4. Pull Spark Arena outputs back to RTX out_dir & signal hil_done.flag so RTX writes suite_summary.json!
        subprocess.run([
            "rsync", "-az",
            f"{args.spark_ssh}:{spark_run_dir}/arena_summary.json",
            f"{args.spark_ssh}:{spark_run_dir}/arena_telemetry.jsonl",
            f"{args.spark_ssh}:{spark_run_dir}/qpos_trace.npz",
            str(out_dir) + "/",
        ], check=True)
        (out_dir / "hil_done.flag").write_text("done\n", encoding="utf-8")
        print(f"[3M-HIL] Spark Arena finished & synced -> waiting for RTX 5G summary...", flush=True)

        docker_proc.wait(timeout=90)
        rtx_log.close()
        if docker_proc.returncode != 0:
            raise RuntimeError(f"RTX 5G summary failed rc={docker_proc.returncode}, check {tmp_log_dir / 'rtx_docker.log'}")
        for lf in tmp_log_dir.glob("*.log"):
            shutil.copy2(lf, out_dir / "logs" / lf.name)

        # Grab Orin controller packet stats before tearing down
        stat_out = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", args.orin_ssh, "pkill -INT -f 'scaled_closed_loop.py controller' || true; sleep 0.4; cat /dev/shm/pai-hil/ctrl_*.log 2>/dev/null || true"],
            capture_output=True, text=True, check=False,
        )
        (out_dir / "orin_ctrl_stats.log").write_text(stat_out.stdout, encoding="utf-8")

        s = json.loads((out_dir / "suite_summary.json").read_text(encoding="utf-8"))
        s["hil_topology"] = {
            "rtx_5g_broker_ip": args.rtx_ip,
            "spark_arena_ip": args.spark_ip,
            "orin_edge_rl_ip": args.orin_ip,
            "orin_ctrl_log": stat_out.stdout.strip(),
        }
        (out_dir / "suite_summary.json").write_text(json.dumps(s, indent=2), encoding="utf-8")

        print(f"\n[3M-HIL] === COMPLETE: {args.scenario} ===", flush=True)
        print(f"  Orin Edge RL stats:\n    " + "\n    ".join(stat_out.stdout.strip().splitlines()), flush=True)
        bots = s["arena"]["bots"]
        for bk, bv in bots.items():
            print(
                f"  Bot {bk}: fell={bv['fell']} ft={bv['fall_time_s']} dx={bv['run_dx_m']:.2f}m "
                f"deliv={bv['delivery_pct']}% rtt_p50={bv['rtt']['p50_ms']}ms rtt_p99={bv['rtt']['p99_ms']}ms aoi_max={bv['aoi']['max_ms']}ms",
                flush=True,
            )
        b = s["broker"]
        pr = s.get("pruning", {})
        print(
            f"  RTX 5G Broker: rt_min={b['rt_ratio_all_min']} gNB_p99={b['gnb_call_p99_max_us']}us "
            f"UE_p99={b['ue_call_p99_max_us']}us kern={b['gpu_kernel_us']}us "
            f"pruned={pr.get('mean_pruned_pct')}% chan_upd={s['arena']['chan_updates_ok']}",
            flush=True,
        )

    finally:
        if docker_proc is not None and docker_proc.poll() is None:
            docker_proc.terminate()
            try:
                docker_proc.wait(timeout=10)
            except Exception:
                docker_proc.kill()
        if orin_proc.poll() is None:
            orin_proc.terminate()
            try:
                orin_proc.wait(timeout=5)
            except Exception:
                orin_proc.kill()
        orin_log.close()


if __name__ == "__main__":
    main()
