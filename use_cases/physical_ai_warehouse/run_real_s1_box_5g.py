#!/usr/bin/env python3
"""Run S1 REAL Visuomotor Box Loco-Manipulation over Live 5G (C=6, U=6, E=72).

Uses:
  - REAL pretrained TUM LSY Lab `policy.pt` (CNN Spatial-Softmax + PPO/DAgger student)
  - REAL 25 Hz 64x48 metric depth frames rendered from G1's head camera `d435_depth`
    and streamed over LIVE 5G NR Uplink (~1.23 Mbps real UL video!)
  - REAL 1 kHz MuJoCo contact physics (ZERO fake `qpos` teleporting!)
  - Official NVIDIA Warehouse Sionna RT `nv_s1_interference_radiomap.npz`

Cases:
  1) s1_real_isolated      (No CCI — control proof: robot physically lifts 0.6 kg box to 0.71m & places it!)
  2) s1_real_cg_dense      (Real 5G Co-Channel Interference, GPU Dense 72 edges)
  3) s1_real_cg_prune_fold (Real 5G Co-Channel Interference, GPU Prune-Fold ~61% pruned)
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

BASE = Path("/home/minwoo/ocudu-work/physical-ai-mvp")
OUT_ROOT = BASE / "real_physical_ai_runs"
OUT_ROOT.mkdir(parents=True, exist_ok=True)
ROBOT_PY = "/home/minwoo/ocudu-work/venvs/robot/bin/python"


def run_one(name: str, scenario: str, prune_mode: str, rf_x: float = 7.6, rf_y: float = 1.5) -> dict:
    out_dir = OUT_ROOT / name
    if out_dir.exists():
        subprocess.run([
            "docker", "run", "--rm", "-v", f"{OUT_ROOT}:/runs",
            "scaling-eval-rtx:tmp", "rm", "-rf", f"/runs/{name}",
        ], check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"\n==================== [{name}] REAL S1 BOX-CNN LIVE-5G ({scenario}, {prune_mode}) ====================", flush=True)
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
        "--seed", "42",
    ]
    tmp_log = Path(f"/tmp/s1_real_{name}_docker.log")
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
        print(f"[{name}] Live 5G RAN + GPU Broker + Edge CNN policy.pt READY -> launching EGL Box Arena...", flush=True)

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
            "--rf-origin-x", str(rf_x),
            "--rf-origin-y", str(rf_y),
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

        s = json.loads((out_dir / "suite_summary.json").read_text(encoding="utf-8"))
        b = s["arena"]["bots"]["h0"]
        ec = s.get("edge_cnn") or {}
        print(
            f"[DONE {name}] OK={b['real_pick_and_place_success']} fell={b['fell']}({b['fall_time_s']}) "
            f"box_max_z={b['box_max_z_m']}m disp={b['box_displaced_m']}m "
            f"del={b['delivery_pct']}% rtt_p99={b['rtt']['p99_ms']}ms aoi_max={b['aoi']['max_ms']}ms "
            f"depth_rx={ec.get('depth_rx_frames')}/{b['depth_tx_frames']} ({ec.get('ul_depth_kbps')} kbps) "
            f"rt={s['broker'].get('rt_ratio_all_min')} prn={s.get('pruning',{}).get('mean_pruned_pct')}%",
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


def main() -> None:
    only = set(sys.argv[1:])
    cases = [
        ("s1_real_isolated",      "s1_6cell_isolated", "prune_fold"),
        ("s1_real_cg_dense",      "s1_6cell_cg",       "dense"),
        ("s1_real_cg_prune_fold", "s1_6cell_cg",       "prune_fold"),
    ]
    for name, scen, pm in cases:
        if only and name not in only:
            continue
        run_one(name, scen, pm)
        time.sleep(2.0)


if __name__ == "__main__":
    main()
