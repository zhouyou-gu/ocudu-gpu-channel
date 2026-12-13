"""Scaled Multi-Cell Physical AI Live-5G Closed-Loop Nodes (S1, S2, S3 — E=64..72 Edges).

Supports:
  - 29-DOF Running Unitree G1 Humanoid (~1.45 m/s, Pure ZOH, official MuJoCo MJLab ONNX)
  - Real multimodal UL camera frame burst traffic (`ul_cam`) inside each robot's UE netns
  - Handover Interruption Time (`--hit-ms`) blackout modeling for S2 HIT safety-envelope sweeps
  - Age of Information (AoI) tracking + RTT + physical mission KPIs (waypoints, speed, falls)
  - Dynamic 10 Hz ZMQ Control API updates driving ocudu-gpu-channel Interference Pruning
  - Matched-RTT i.i.d. Netem baseline (`--netem-rtt-ms`, `--netem-jitter-ms`) for Reality-Gap proof
  - UDP-ready `modem <-> arena` transport (works locally via 127.0.0.1 or split across 2 hosts!)
"""

from __future__ import annotations

import argparse
import json
import math
import random
import select
import socket
import struct
import sys
import time
from pathlib import Path
from typing import Any

import numpy as np

# Wire protocol (little-endian):
# STATE (Robot -> Edge RL Controller):
#   magic(2s='G1'), kind(B=1), bot_id(B), seq(I), t_send_us(Q), t_sim(d),
#   omega(3f), quat(4f), qj(29f), dqj(29f), cmd_vel(3f), arm_mode(B)
STATE_LEGACY_FMT = "<2sBBIQd3f4f29f29f3f"
STATE_LEGACY_SIZE = struct.calcsize(STATE_LEGACY_FMT)
STATE_FMT = "<2sBBIQd3f4f29f29f3fB"
STATE_SIZE = struct.calcsize(STATE_FMT)

# CMD (Edge RL Controller -> Robot):
#   magic(2s='G1'), kind(B=2), bot_id(B), seq(I), echo_seq(I), t_echo_us(Q), target_q(29f)
CMD_FMT = "<2sBBIIQ29f"
CMD_SIZE = struct.calcsize(CMD_FMT)


def now_us() -> int:
    return int(time.time() * 1_000_000)


# ==============================================================================
# 1. MODEM RELAY (runs inside UE netns; bridges Unix or UDP <-> 5G TUN UDP)
# ==============================================================================
def run_modem(args: argparse.Namespace) -> None:
    unix_path = Path(args.unix_sock)
    peer_unix = Path(args.arena_sock)
    if unix_path.exists():
        unix_path.unlink()

    u_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    u_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    u_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    u_sock.bind(str(unix_path))
    u_sock.setblocking(False)

    ip_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ip_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    ip_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    ip_sock.bind(("0.0.0.0", args.ue_port))
    ip_sock.setblocking(False)

    ctrl_addr = (args.ctrl_ip, args.ctrl_port)
    ul_pkts = dl_pkts = 0
    print(f"[modem ue={args.ue_idx}] ready unix={unix_path} udp=0.0.0.0:{args.ue_port} -> {ctrl_addr}", flush=True)
    try:
        while True:
            rlist, _, _ = select.select([u_sock, ip_sock], [], [], 0.2)
            for s in rlist:
                if s is u_sock:
                    data, _ = u_sock.recvfrom(4096)
                    try:
                        ip_sock.sendto(data, ctrl_addr)
                        ul_pkts += 1
                    except OSError:
                        pass
                elif s is ip_sock:
                    data, _ = ip_sock.recvfrom(4096)
                    try:
                        u_sock.sendto(data, str(peer_unix))
                        dl_pkts += 1
                    except OSError:
                        pass
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[modem ue={args.ue_idx}] stop ul={ul_pkts} dl={dl_pkts}", flush=True)
        u_sock.close()
        ip_sock.close()
        if unix_path.exists():
            unix_path.unlink()


def step_policy_with_arm_mode(
    policy: Any,
    omega: np.ndarray,
    quat: np.ndarray,
    qj_pred: np.ndarray,
    dqj: np.ndarray,
    t_pred: float,
    cmd_vel: tuple[float, float, float],
    arm_mode: int,
    arm_state: dict[str, Any],
    default_angles: np.ndarray,
    arm_poses: dict[int, np.ndarray],
) -> np.ndarray:
    """Decoupled upper/lower-body loco-manipulation wrapper for 29-DOF Unitree G1 RL policy.

    Masks upper-body arm + waist_yaw observations (joint 12 & joints 15..28) to nominal standing pose
    whenever arm_mode != 0 (or blending back down), keeping the locomotion RL policy 100% in-distribution
    while smoothly driving torso rotation & dual arms into PICK_LOW / CARRY / PLACE_LOW / SCAN_SWEEP poses.
    """
    from warehouse_tasks import ARM_SCAN_SWEEP, WAIST_YAW_TARGETS

    blend = float(arm_state.get("blend", 0.0))
    cur_pose = arm_state.get("pose")
    if cur_pose is None:
        cur_pose = default_angles[15:29].copy()
    cur_waist = float(arm_state.get("waist_yaw", 0.0))

    want_override = (arm_mode in arm_poses)
    if want_override:
        blend = min(1.0, blend + 0.12)
        des = arm_poses[arm_mode].copy()
        if arm_mode == ARM_SCAN_SWEEP:
            # Gentle sinusoidal scanner sweep (torso waist_yaw + right shoulder yaw sweep!)
            sweep = math.sin(2.0 * math.pi * 1.15 * t_pred)
            des_waist = 0.12 * sweep
            des[9] += 0.22 * sweep  # right_shoulder_yaw sweeps beam left-to-right!
        else:
            des_waist = float(WAIST_YAW_TARGETS.get(arm_mode, 0.0))
        cur_pose = cur_pose + np.clip(des - cur_pose, -0.11, 0.11)
        cur_waist = cur_waist + float(np.clip(des_waist - cur_waist, -0.055, 0.055))
    else:
        blend = max(0.0, blend - 0.12)
        cur_waist = cur_waist + float(np.clip(0.0 - cur_waist, -0.055, 0.055))

    use_waist = (arm_mode == ARM_SCAN_SWEEP)
    if want_override or blend > 0.05:
        qj_in = qj_pred.copy()
        dqj_in = dqj.copy()
        if use_waist:
            qj_in[12] = default_angles[12]
            dqj_in[12] = 0.0
        qj_in[15:29] = default_angles[15:29]
        dqj_in[15:29] = 0.0
    else:
        qj_in = qj_pred
        dqj_in = dqj

    target_q = policy.step(omega, quat, qj_in, dqj_in, t_pred, cmd_vel)
    if blend > 1e-4:
        target_q = target_q.copy()
        if use_waist:
            target_q[12] = (1.0 - blend) * target_q[12] + blend * cur_waist
        target_q[15:29] = (1.0 - blend) * target_q[15:29] + blend * cur_pose

    arm_state["blend"] = blend
    arm_state["pose"] = cur_pose
    arm_state["waist_yaw"] = cur_waist
    return target_q


# ==============================================================================
# 2. EDGE 29-DOF RUNNING RL CONTROLLER (runs behind UPF 10.45.1.1)
# ==============================================================================
def run_controller(args: argparse.Namespace) -> None:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from unitree_g1_sim import DEFAULT_ANGLES, UnitreeG1RunningPolicy
    from warehouse_tasks import ARM_POSES

    policy = UnitreeG1RunningPolicy()
    lead_s = args.lead_ms / 1000.0
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind_ip, args.port))
    sock.settimeout(0.5)
    print(f"[controller id={args.ctrl_id}] listening {args.bind_ip}:{args.port} (29-DOF Running ONNX, lead={args.lead_ms}ms)", flush=True)

    rx_cnt = tx_cnt = 0
    last_t_sim = -1.0
    arm_states: dict[int, dict[str, Any]] = {}
    try:
        while True:
            try:
                data, addr = sock.recvfrom(4096)
            except socket.timeout:
                continue
            if len(data) == STATE_SIZE:
                f = struct.unpack(STATE_FMT, data)
                arm_mode = int(f[74])
            elif len(data) == STATE_LEGACY_SIZE:
                f = struct.unpack(STATE_LEGACY_FMT, data)
                arm_mode = 0
            else:
                continue
            if f[0] != b"G1" or f[1] != 1:
                continue
            bot_id = f[2]
            seq = f[3]
            t_send_us = f[4]
            t_sim = f[5]
            if t_sim < last_t_sim - 0.5:
                policy.reset()
                arm_states.clear()
            last_t_sim = t_sim

            omega = np.array(f[6:9], dtype=np.float32)
            quat = np.array(f[9:13], dtype=np.float32)
            qj = np.array(f[13:42], dtype=np.float64)
            dqj = np.array(f[42:71], dtype=np.float64)
            cmd_vel = (float(f[71]), float(f[72]), float(f[73]))
            rx_cnt += 1

            qj_pred = qj + lead_s * dqj
            ast = arm_states.setdefault(bot_id, {})
            target_q = step_policy_with_arm_mode(
                policy, omega, quat, qj_pred, dqj, t_sim + lead_s, cmd_vel,
                arm_mode, ast, DEFAULT_ANGLES, ARM_POSES,
            )
            tx_cnt += 1
            pkt = struct.pack(
                CMD_FMT,
                b"G1", 2, bot_id, tx_cnt, seq, t_send_us,
                *(float(v) for v in target_q),
            )
            sock.sendto(pkt, addr)
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[controller id={args.ctrl_id}] stop rx={rx_cnt} tx={tx_cnt}", flush=True)
        sock.close()


# ==============================================================================
# 2B. DISTRIBUTED 3-MACHINE HIL RELAYS (run on RTX 5G host for Spark & Orin)
# ==============================================================================
def run_arena_udp_bridge(args: argparse.Namespace) -> None:
    """Bridge remote Spark Arena UDP (0.0.0.0:listen_port) <-> local modem Unix socket."""
    arena_unix = Path(args.arena_sock)
    modem_unix = Path(args.modem_sock)
    if arena_unix.exists():
        arena_unix.unlink()

    u_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    u_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    u_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    u_sock.bind(str(arena_unix))
    u_sock.setblocking(False)

    udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    udp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    udp_sock.bind(("0.0.0.0", args.listen_port))
    udp_sock.setblocking(False)

    spark_addr = None
    ul_cnt = dl_cnt = 0
    print(f"[arena-bridge ue={args.ue_idx}] udp=0.0.0.0:{args.listen_port} <-> unix={modem_unix}", flush=True)
    try:
        while True:
            rlist, _, _ = select.select([udp_sock, u_sock], [], [], 0.2)
            for s in rlist:
                if s is udp_sock:
                    data, addr = udp_sock.recvfrom(4096)
                    spark_addr = addr
                    try:
                        u_sock.sendto(data, str(modem_unix))
                        ul_cnt += 1
                    except OSError:
                        pass
                elif s is u_sock:
                    data, _ = u_sock.recvfrom(4096)
                    if spark_addr is not None:
                        try:
                            udp_sock.sendto(data, spark_addr)
                            dl_cnt += 1
                        except OSError:
                            pass
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[arena-bridge ue={args.ue_idx}] stop ul={ul_cnt} dl={dl_cnt}", flush=True)
        u_sock.close()
        udp_sock.close()
        if arena_unix.exists():
            arena_unix.unlink()


def run_edge_udp_relay(args: argparse.Namespace) -> None:
    """Relay 5G UPF (10.45.1.1:upf_port) <-> remote Jetson Orin Edge RL (orin_ip:orin_port)."""
    upf_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    upf_sock.bind((args.upf_ip, args.upf_port))
    upf_sock.setblocking(False)

    lan_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    lan_sock.bind(("0.0.0.0", 0))
    lan_sock.setblocking(False)

    orin_dst = (args.orin_ip, args.orin_port)
    last_ue_addr = None
    ul_cnt = dl_cnt = 0
    print(f"[edge-relay id={args.ctrl_id}] upf={args.upf_ip}:{args.upf_port} <-> orin={orin_dst}", flush=True)
    try:
        while True:
            rlist, _, _ = select.select([upf_sock, lan_sock], [], [], 0.2)
            for s in rlist:
                if s is upf_sock:
                    data, ue_addr = upf_sock.recvfrom(4096)
                    last_ue_addr = ue_addr
                    try:
                        lan_sock.sendto(data, orin_dst)
                        ul_cnt += 1
                    except OSError:
                        pass
                elif s is lan_sock:
                    data, _ = lan_sock.recvfrom(4096)
                    if last_ue_addr is not None:
                        try:
                            upf_sock.sendto(data, last_ue_addr)
                            dl_cnt += 1
                        except OSError:
                            pass
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[edge-relay id={args.ctrl_id}] stop ul={ul_cnt} dl={dl_cnt}", flush=True)
        upf_sock.close()
        lan_sock.close()


# ==============================================================================
# 3. MULTIMODAL UL CAMERA STREAMER (runs inside UE netns -> UPF Edge Sink)
# ==============================================================================
def run_ul_cam(args: argparse.Namespace) -> None:
    """Stream realistic 30 Hz compressed RGB-D camera frame bursts over 5G NR uplink."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dst = (args.edge_ip, args.edge_port)
    fps = args.fps
    frame_period = 1.0 / fps
    bytes_per_frame = max(1200, int((args.mbps * 1_000_000.0 / 8.0) / fps))
    pkt_size = 1200
    pkts_per_frame = max(1, (bytes_per_frame + pkt_size - 1) // pkt_size)
    payload = b"CAM" + b"\x55" * (pkt_size - 3)
    print(f"[ul_cam ue={args.ue_idx}] {args.mbps:.2f} Mbps ({fps:.0f} Hz, {pkts_per_frame} pkts/frame) -> {dst}", flush=True)

    t_next = time.monotonic()
    frames = 0
    try:
        while True:
            now = time.monotonic()
            if now < t_next:
                time.sleep(min(0.01, t_next - now))
                continue
            for _ in range(pkts_per_frame):
                try:
                    sock.sendto(payload, dst)
                except OSError:
                    pass
            frames += 1
            t_next += frame_period
            if t_next < now - 0.1:
                t_next = now + frame_period
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[ul_cam ue={args.ue_idx}] stop frames={frames}", flush=True)
        sock.close()


# ==============================================================================
# 4. BACKGROUND DL eMBB TRAFFIC GENERATOR (runs on host -> UE IP)
# ==============================================================================
def run_bg_traffic(args: argparse.Namespace) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dst = (args.target_ip, args.target_port)
    pkt_size = 1200
    payload = b"B" * pkt_size
    rate_bps = args.mbps * 1_000_000.0
    interval = (pkt_size * 8.0) / rate_bps if rate_bps > 0 else 1.0
    print(f"[bg_dl] streaming {args.mbps:.2f} Mbps -> {dst}", flush=True)
    t_next = time.monotonic()
    sent = 0
    try:
        while True:
            now = time.monotonic()
            if now < t_next:
                time.sleep(min(0.005, t_next - now))
                continue
            try:
                sock.sendto(payload, dst)
                sent += 1
            except OSError:
                pass
            t_next += interval
            if t_next < now - 0.1:
                t_next = now + interval
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[bg_dl] stop sent={sent}", flush=True)
        sock.close()


# ==============================================================================
# 5. ORTHOGONAL SCALED SCENARIO SPECIFICATIONS (S1: 6x6, S2: 6x6, S3: 4x8)
# ==============================================================================
def build_scaled_spec(scenario: str) -> dict[str, Any]:
    # --------------------------------------------------------------------------
    # S2: 6-CELL LINEAR CORRIDOR HANDOVER MARATHON (C=6, U=6, E=72, ISD=12 m)
    # --------------------------------------------------------------------------
    if scenario.startswith("s2_6cell_"):
        isd = 12.0
        gnbs = [(i * isd, 0.0, f"gnb{i}") for i in range(6)]
        # Resident positions for UEs of cells not currently serving/approaching the runner
        resident_pos = [(i * isd + 1.5, -2.5) for i in range(6)]
        no_ho = ("noho" in scenario) or ("fail" in scenario)
        return {
            "family": "s2_handover",
            "num_bots": 1,
            "num_ues": 6,
            "isd_m": isd,
            "gnbs": gnbs,
            "resident_pos": resident_pos,
            "spawns": [(1.0, 0.0, 0.0, "")],
            "cmd_vels": [(1.35, 0.0, 0.0)],
            "waypoints_x": [6.0, 18.0, 30.0, 42.0, 54.0, 62.0],
            "bot_to_ue_mode": "fixed_ue0" if no_ho else "handover_6cell",
            "cross_cell_enabled": True,
            # Standard 3GPP 3-sector / Reuse-3 corridor isolation (16 dB) so adjacent ±1 cells
            # stay ACTIVE in GPU graph (PL~34..41 dB > -42 dB) with clean SIR>=16 dB at handover,
            # while 2+ hop far cells (PL~46..50 dB < -42 dB) are dynamically PRUNED & FOLDED!
            "cross_sector_discrim_db": 12.0,
            "path_loss_exp": 3.5,
            "ref_gain_offset_db": 49.0,
            "floor_size": (180.0, 50.0),
        }

    # --------------------------------------------------------------------------
    # S1: 6-CELL 2-TIER CO-CHANNEL INTERFERENCE & PRUNING FIDELITY (C=6, U=6, E=72)
    # Central target gNB0@(0,0) + 2 near interferers (ISD=18m) + 3 far tier-2 (40-52m)
    # --------------------------------------------------------------------------
    if scenario.startswith("s1_6cell_"):
        gnbs = [
            ( 0.0,   0.0, "gnb0"),  # Target serving cell
            (18.0,   0.0, "gnb1"),  # Near tier-1 interferer #1 (on runner's +X path!)
            ( 9.0,  16.0, "gnb2"),  # Near tier-1 interferer #2 (diagonal adjacent)
            (42.0,  16.0, "gnb3"),  # Far tier-2 interferer #1 (d~45m -> pruned)
            (-36.0, 22.0, "gnb4"),  # Far tier-2 interferer #2 (d~42m -> pruned)
            (18.0, -40.0, "gnb5"),  # Far tier-2 interferer #3 (d~44m -> pruned)
        ]
        # Resident UEs for cells 1..5 (UE0 is our target running Unitree G1!)
        resident_pos = [
            ( 1.5,   0.0),
            (16.5,  -1.8),
            ( 9.5,  14.5),
            (41.0,  15.0),
            (-35.0, 21.0),
            (18.5, -38.5),
        ]
        isolated = ("isolated" in scenario)
        return {
            "family": "s1_interference",
            "num_bots": 1,
            "num_ues": 6,
            "isd_m": 18.0,
            "gnbs": gnbs,
            "resident_pos": resident_pos,
            "spawns": [(1.5, 0.0, 0.0, "")],
            "cmd_vels": [(2.0, 0.0, 0.0)],
            "waypoints_x": [6.0, 12.0, 18.0, 22.0],
            "bot_to_ue_mode": "fixed_ue0",
            "cross_cell_enabled": not isolated,
            "cross_sector_discrim_db": 0.0,  # Pure Reuse-1 omnidirectional co-channel interference!
            "path_loss_exp": 3.5,
            "ref_gain_offset_db": 49.0,
            "floor_size": (120.0, 120.0),
        }

    # --------------------------------------------------------------------------
    # S3: 4-CELL SEAMLESS HEXAGON CLUSTER — MAX-RSRP vs 3GPP CRE LOAD-AWARE OFFLOAD (C=4, U=8, E=64)
    # True 3GPP triangular/hexagonal lattice (ISD=18m):
    #   gNB0@(0,0) Hub | gNB1@(18,0) Hotspot | gNB2@(9,+15.59) North | gNB3@(9,-15.59) South
    # --------------------------------------------------------------------------
    if scenario.startswith("s3_4cell_"):
        h_y = 18.0 * math.sqrt(3.0) / 2.0  # 15.5885 m exact 3GPP hex row spacing
        gnbs = [
            ( 0.0,  0.0, "gnb0"),  # Hub Cell
            (18.0,  0.0, "gnb1"),  # Hotspot Bay (3 heavy inspection UEs UE4,5,6 clustered here!)
            ( 9.0,  h_y, "gnb2"),  # North Cell (CRE offload target for H1!)
            ( 9.0, -h_y, "gnb3"),  # South Cell
        ]
        # 4 running Unitree G1s (UE0..3) + 4 inspection/eMBB UEs (UE4..7)
        spawns = [
            (-6.0,  0.0, 0.0, ""),   # H0: Hub runner (runs -6 -> +8m, always <=8m from gNB0)
            ( 9.0,  7.6, 0.0, ""),   # H1: Hotspot/North hex border runner (runs 9 -> 20m across gNB1/gNB2 border!)
            ( 2.0,  h_y, 0.0, ""),   # H2: North runner (runs 2 -> 16m, always <=7m from gNB2)
            ( 2.0, -h_y, 0.0, ""),   # H3: South runner (runs 2 -> 16m, always <=7m from gNB3)
        ]
        resident_pos = [
            (-6.0,  0.0),
            ( 9.0,  7.6),
            ( 2.0,  h_y),
            ( 2.0, -h_y),
            (17.5, -1.5),            # UE4: Heavy inspection UE #1 in gNB1 Hotspot
            (18.5, -2.5),            # UE5: Heavy inspection UE #2 in gNB1 Hotspot
            (19.0,  1.5),            # UE6: Heavy inspection UE #3 in gNB1 Hotspot
            (10.0, -h_y + 1.5),      # UE7: Idle/standby sensor UE in gNB3
        ]
        return {
            "family": "s3_association",
            "num_bots": 4,
            "num_ues": 8,
            "isd_m": 18.0,
            "gnbs": gnbs,
            "resident_pos": resident_pos,
            "spawns": spawns,
            "cmd_vels": [(1.35, 0.0, 0.0), (1.25, 0.0, 0.0), (1.35, 0.0, 0.0), (1.35, 0.0, 0.0)],
            "waypoints_x": [6.0, 12.0, 18.0],
            "bot_to_ue_mode": "one_to_one",
            "cross_cell_enabled": True,
            "cross_sector_discrim_db": 24.0,  # Standard indoor Reuse-3/FFR band separation so S3 isolates Association & Load!
            "path_loss_exp": 3.0,
            "ref_gain_offset_db": 56.0,
            "floor_size": (120.0, 90.0),
        }

    raise ValueError(f"Unknown scaled scenario: {scenario}")


def send_control_req(req_sock, payload: dict) -> dict:
    req_sock.send_string(json.dumps(payload, separators=(",", ":")))
    return json.loads(req_sock.recv_string())


# ==============================================================================
# 6. SCALED PHYSICAL AI ARENA + DYNAMIC CHANNEL-GRAPH DRIVER
# ==============================================================================
def run_arena(args: argparse.Namespace) -> None:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import mujoco
    import zmq
    from channel_physics import compute_3gpp_distance_pl_db
    from unitree_g1_sim import (
        CTRL_DECIMATION,
        DEFAULT_ANGLES,
        SIM_DT,
        apply_g1_pd_zoh,
        build_multi_g1_xml,
        extract_g1_state,
        init_g1_poses,
        is_g1_fallen,
    )

    spec = build_scaled_spec(args.scenario)
    num_bots = spec["num_bots"]
    num_ues = spec["num_ues"]
    gnbs = spec["gnbs"]
    ple = spec["path_loss_exp"]
    ref_off = spec["ref_gain_offset_db"]
    sector_discrim = spec["cross_sector_discrim_db"]
    hit_s = args.hit_ms / 1000.0

    # Optional Sionna RT 3D Ray-Traced Radio Map channel lookup (zero GPU contention!)
    sionna_rm = None
    channel_source = getattr(args, "channel_source", "3gpp")
    task_mode = getattr(args, "task_mode", "simple")
    if channel_source == "sionna_rt":
        import factory_scenes as fsc
        rm_path = fsc.SIONNA_MAPS_DIR / f"{spec['family']}_radiomap.npz"
        sionna_rm = fsc.SionnaRTRadioMap(rm_path)
        if spec["family"] == "s2_handover":
            sector_discrim = 16.0
        print(f"[arena] loaded Sionna RT 3D RadioMap: {rm_path} (shape={sionna_rm.path_loss_db.shape}, discrim={sector_discrim}dB)", flush=True)
    elif channel_source == "nv_warehouse_rt":
        import factory_scenes as fsc
        rm_path = fsc.SIONNA_MAPS_DIR / f"nv_{spec['family']}_radiomap.npz"
        sionna_rm = fsc.SionnaRTRadioMap(rm_path)
        if spec["family"] == "s2_handover":
            sector_discrim = 16.0
        print(f"[arena] loaded Official NVIDIA Warehouse Sionna RT RadioMap: {rm_path} (shape={sionna_rm.path_loss_db.shape}, discrim={sector_discrim}dB)", flush=True)

    # Adjust S1 spawn for fancy pick-and-carry warehouse station geometry
    if task_mode == "fancy" and spec["family"] == "s1_interference":
        spec = dict(spec)
        spec["spawns"] = [(0.6, 0.0, 0.0, "")]
        spec["waypoints_x"] = [3.0, 7.8, 13.0]

    # Optional Matched-RTT Netem Mode (no 5G broker, synthetic i.i.d. random delay)
    netem_mode = (args.netem_rtt_ms > 0.0)
    rng = random.Random(args.seed)

    # Optional seeded initial-condition perturbation for multi-trial evaluation (N>=5 trials)
    init_jitter_used = bool(getattr(args, "init_jitter", False))
    perturb_info: list[dict[str, float]] = []
    if init_jitter_used:
        spec = dict(spec)
        new_spawns = []
        new_vels = []
        for b in range(num_bots):
            sx, sy, syaw, scol = spec["spawns"][b]
            vx, vy, vw = spec["cmd_vels"][b]
            jx = rng.uniform(-0.30, 0.30)
            jy = rng.uniform(-0.18, 0.18)
            vs = rng.uniform(0.97, 1.03)
            new_spawns.append((round(sx + jx, 4), round(sy + jy, 4), syaw, scol))
            new_vels.append((round(vx * vs, 4), vy, vw))
            perturb_info.append({"dx_m": round(jx, 4), "dy_m": round(jy, 4), "v_scale": round(vs, 4)})
        spec["spawns"] = new_spawns
        spec["cmd_vels"] = new_vels
        print(f"[arena] seeded init-jitter (seed={args.seed}): {perturb_info}", flush=True)

    xml = build_multi_g1_xml(spawns=spec["spawns"], floor_size=spec["floor_size"])
    enable_real_cam = bool(getattr(args, "enable_real_camera", False))
    cam_bot_idx = int(getattr(args, "cam_bot_idx", 0))
    task_mgr = None
    arm_poses_map: dict[int, np.ndarray] = {}
    if task_mode == "fancy":
        import nvidia_warehouse_scene as nws
        from warehouse_tasks import ARM_POSES, FancyWarehouseTaskManager
        arm_poses_map = ARM_POSES
        nv_cfg = nws.build_nv_warehouse_scene(spec["family"])
        xml = nws.inject_nv_warehouse_into_mujoco(xml, spec["family"], include_parcels=True, render_props=enable_real_cam)
        task_mgr = FancyWarehouseTaskManager(
            spec["family"],
            num_bots,
            [float(s[0]) for s in spec["spawns"]],
            [float(s[1]) for s in spec["spawns"]],
            nv_cfg["parcels"],
        )
    elif enable_real_cam:
        import nvidia_warehouse_scene as nws
        # Real onboard RGB camera mode: lightweight warehouse shell + real magenta inspection markers (0.6 ms EGL!)
        xml = nws.inject_nv_warehouse_into_mujoco(xml, spec["family"], include_parcels=False, render_props=True, lightweight_cam=True)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    arena_socks = []
    modem_sock_paths = []
    local_policy = None
    netem_queues: list[list[tuple[float, np.ndarray, float]]] = [[] for _ in range(num_bots)]

    if not netem_mode:
        if getattr(args, "remote_modem_host", ""):
            for u in range(num_ues):
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                s.bind(("0.0.0.0", 0))
                s.setblocking(False)
                arena_socks.append(s)
                modem_sock_paths.append((args.remote_modem_host, args.remote_modem_base_port + u))
        else:
            sock_dir = Path(args.sock_dir)
            for u in range(num_ues):
                p = sock_dir / f"arena{u}.sock"
                if p.exists():
                    p.unlink()
                s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                s.bind(str(p))
                s.setblocking(False)
                arena_socks.append(s)
                modem_sock_paths.append(str(sock_dir / f"modem{u}.sock"))
    else:
        from unitree_g1_sim import UnitreeG1RunningPolicy
        local_policy = [UnitreeG1RunningPolicy() for _ in range(num_bots)]

    # ZMQ Control API connection
    links_meta = json.loads(Path(args.links_json).read_text(encoding="utf-8")) if (args.links_json and not netem_mode) else []
    ctx = None
    req_sock = None
    if args.control_endpoint and links_meta and not netem_mode:
        ctx = zmq.Context.instance()
        req_sock = ctx.socket(zmq.REQ)
        req_sock.setsockopt(zmq.RCVTIMEO, 2000)
        req_sock.setsockopt(zmq.SNDTIMEO, 2000)
        req_sock.setsockopt(zmq.LINGER, 0)
        req_sock.connect(args.control_endpoint)

    model = mujoco.MjModel.from_xml_string(xml)
    data = mujoco.MjData(model)
    init_g1_poses(model, data, num_bots)
    if task_mgr is not None:
        task_mgr.bind_mujoco_parcels(model)
        task_mgr.sync_parcels_in_mujoco(data, [extract_g1_state(data, b) for b in range(num_bots)])
        mujoco.mj_forward(model, data)
    init_xs = [float(s[0]) for s in spec["spawns"]]
    init_ys = [float(s[1]) for s in spec["spawns"]]
    netem_arm_states: list[dict[str, Any]] = [{} for _ in range(num_bots)]

    # Optional REAL onboard RGB camera streamer (12.5 Hz JPEG -> 5G NR UL -> Edge Vision Detector)
    cam_renderer = None
    cam_socks: list[socket.socket] = []
    cam_dsts: list[Any] = []
    cam_tx_seq = 0
    cam_rx_acks = 0
    cam_rx_detected = 0
    cam_tx_bytes = 0
    cam_last_rx_sim = 0.0
    cam_last_det = False
    cam_last_conf = 0.0
    cam_last_bbox = [0, 0, 0, 0]
    cam_rtts_ms: list[float] = []
    cam_aois_ms: list[float] = []
    cv_gates_detected: set[int] = set()
    # S2: Active Visual Inspection (Stop -> Turn +82 deg -> Dwell -> Confirm 5G UL Edge CV Time -> Turn Back)
    # S3: Closed-Loop 5G Vision-Guided Obstacle Avoidance (Real Solid Colliders + Live 5G DL BBox Evasive Steering!)
    if spec["family"] == "s2_handover":
        inspect_stations_x = [18.0, 30.0, 54.0]
        inspect_target_y = 1.98
        inspect_dwell_s = 2.0
        inspect_req_s = 1.4
        cam_dt_s = 0.20
    else:
        inspect_stations_x = [12.6, 17.2]
        inspect_target_y = 7.60
        inspect_dwell_s = 1.8
        inspect_req_s = 1.2
        cam_dt_s = 0.10
    inspect_phase = "patrol"
    inspect_next_idx = 0
    inspect_cur_idx = -1
    inspect_t0 = 0.0
    inspect_resume_t0 = -10.0
    station_reached = [False] * len(inspect_stations_x)
    station_sensed_s = [0.0] * len(inspect_stations_x)
    station_dwell_frames = [0] * len(inspect_stations_x)
    # S3 closed-loop vision obstacle avoidance state (driven 100% by live 5G DL VACK bboxes!)
    s3_obs_xy = [(12.6, 7.78), (17.2, 7.42)]
    s3_obs_gids: set[int] = set()
    if spec["family"] == "s3_association":
        for oi in range(2):
            gid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_GEOM, f"s3_obs_{oi}_body")
            if gid >= 0:
                s3_obs_gids.add(int(gid))
    s3_avoid_dir = 0
    s3_avoid_until = -1.0
    s3_avoid_triggers = 0
    s3_y_target = float(init_ys[cam_bot_idx]) if cam_bot_idx < len(init_ys) else 7.60
    s3_coll_steps = 0
    s3_obs_min_clr = [99.0, 99.0]
    s3_obs_passed = [False, False]
    if enable_real_cam and not netem_mode:
        import real_vision_5g_nodes as rvn
        cam_renderer = mujoco.Renderer(model, height=120, width=160)
        cam_name = f"g1_{cam_bot_idx}_head_rgb_cam"
        if getattr(args, "remote_modem_host", ""):
            for u in range(num_ues):
                cs = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                cs.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
                cs.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
                cs.bind(("0.0.0.0", 0))
                cs.setblocking(False)
                cam_socks.append(cs)
                cam_dsts.append((args.remote_modem_host, args.remote_cam_base_port + u))
        else:
            sock_dir = Path(args.sock_dir)
            for u in range(num_ues):
                cp = sock_dir / f"cam_arena{u}.sock"
                if cp.exists():
                    cp.unlink()
                cs = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                cs.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
                cs.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
                cs.bind(str(cp))
                cs.setblocking(False)
                cam_socks.append(cs)
                cam_dsts.append(str(sock_dir / f"cam_modem{u}.sock"))
        print(f"[arena] REAL onboard RGB camera `{cam_name}` (160x120 JPEG @ 12.5 Hz) streaming over 5G NR UL!", flush=True)

    target_qs = [DEFAULT_ANGLES.copy() for _ in range(num_bots)]
    tx_pkts = [0] * num_bots
    rx_pkts = [0] * num_bots
    rtts_ms: list[list[float]] = [[] for _ in range(num_bots)]
    aois_ms: list[list[float]] = [[] for _ in range(num_bots)]
    last_rx_sim = [0.0] * num_bots
    fell_at: list[float | None] = [None] * num_bots
    min_z = [9.9] * num_bots
    max_tilt = [0.0] * num_bots
    waypoints_reached = [0] * num_bots

    # S2 6-cell handover state
    active_ue_for_bot0 = 0
    ho_blackout_until = -1.0
    handover_events: list[dict[str, Any]] = []

    chan_updates_ok = 0
    chan_updates_err = 0
    batch_seq = 0
    last_sent_pl: dict[str, float] = {}

    def compute_ue_positions() -> list[tuple[float, float]]:
        pos = list(spec["resident_pos"])
        if spec["bot_to_ue_mode"] == "one_to_one":
            for b in range(num_bots):
                st = extract_g1_state(data, b)
                pos[b] = (float(st.pos[0]), float(st.pos[1]))
        elif spec["bot_to_ue_mode"] == "fixed_ue0":
            st0 = extract_g1_state(data, 0)
            pos[0] = (float(st0.pos[0]), float(st0.pos[1]))
        elif spec["bot_to_ue_mode"] == "handover_6cell":
            st0 = extract_g1_state(data, 0)
            bx, by = float(st0.pos[0]), float(st0.pos[1])
            # Active serving cell UE tracks the exact marathon runner; next candidate cell UE
            # enters handover tracking once runner approaches its cell boundary (no startup RLF!).
            pos[active_ue_for_bot0] = (bx, by)
            if active_ue_for_bot0 + 1 < num_ues:
                nxt_x = gnbs[active_ue_for_bot0 + 1][0]
                half_isd = spec["isd_m"] * 0.5
                pos[active_ue_for_bot0 + 1] = (max(nxt_x - half_isd, min(nxt_x + half_isd, bx)), by)
        return pos

    def push_channel_graph(t_sim: float) -> tuple[dict[str, float], int, int]:
        nonlocal chan_updates_ok, chan_updates_err, batch_seq, active_ue_for_bot0, ho_blackout_until
        ue_pos = compute_ue_positions()

        # Check S2 6-cell handover trigger
        if spec["bot_to_ue_mode"] == "handover_6cell" and active_ue_for_bot0 + 1 < len(gnbs):
            st0 = extract_g1_state(data, 0)
            bx, by = float(st0.pos[0]), float(st0.pos[1])
            cur_c = active_ue_for_bot0
            nxt_c = cur_c + 1
            if sionna_rm is not None:
                _, pl_cur = sionna_rm.query_pl_db(cur_c, bx, by)
                _, pl_nxt = sionna_rm.query_pl_db(nxt_c, bx, by)
            else:
                _, _, pl_cur = compute_3gpp_distance_pl_db(
                    (gnbs[cur_c][0], gnbs[cur_c][1], 3.0), (bx, by, 1.3),
                    path_loss_exp=ple, ref_gain_offset_db=ref_off,
                )
                _, _, pl_nxt = compute_3gpp_distance_pl_db(
                    (gnbs[nxt_c][0], gnbs[nxt_c][1], 3.0), (bx, by, 1.3),
                    path_loss_exp=ple, ref_gain_offset_db=ref_off,
                )
            if pl_nxt + 1.5 < pl_cur:
                handover_events.append({
                    "t_sim": round(t_sim, 3),
                    "x_m": round(bx, 3),
                    "from_gnb": gnbs[cur_c][2],
                    "to_gnb": gnbs[nxt_c][2],
                    "from_pl_db": round(pl_cur, 2),
                    "to_pl_db": round(pl_nxt, 2),
                    "hit_ms": args.hit_ms,
                })
                active_ue_for_bot0 = nxt_c
                if hit_s > 0.0:
                    ho_blackout_until = t_sim + hit_s
                print(
                    f"[arena] HANDOVER #{len(handover_events)} t={t_sim:.2f}s x={bx:.2f}m: "
                    f"{gnbs[cur_c][2]} ({pl_cur:.1f}dB) -> {gnbs[nxt_c][2]} ({pl_nxt:.1f}dB) [HIT={args.hit_ms:.0f}ms]",
                    flush=True,
                )

        if req_sock is None:
            return {}, 0, 0

        ops = []
        edge_pl_summary: dict[str, float] = {}
        est_active = 0
        est_pruned = 0

        for lm in links_meta:
            g_idx = lm["gnb_idx"]
            u_idx = lm["ue_idx"]
            is_serv = lm["is_serving"]
            if (not is_serv) and (not spec["cross_cell_enabled"]):
                est_pruned += 2
                continue
            gx, gy, _ = gnbs[g_idx]
            ux, uy = ue_pos[u_idx]
            if sionna_rm is not None:
                _, raw_pl = sionna_rm.query_pl_db(g_idx, ux, uy)
            else:
                _, _, raw_pl = compute_3gpp_distance_pl_db(
                    (gx, gy, 3.0), (ux, uy, 1.3),
                    path_loss_exp=ple, ref_gain_offset_db=ref_off,
                )
            if not is_serv and sector_discrim > 0.0:
                pl = min(50.0, raw_pl + sector_discrim)
            else:
                pl = raw_pl

            # Track estimated active/pruned count at threshold
            if args.prune_threshold_db is not None and (-pl < args.prune_threshold_db):
                est_pruned += 2
            else:
                est_active += 2

            if is_serv or u_idx == 0:
                edge_pl_summary[f"g{g_idx}_u{u_idx}"] = round(pl, 2)

            for lid in (lm["dl_link_id"], lm["ul_link_id"]):
                prev = last_sent_pl.get(lid)
                if prev is None or abs(pl - prev) >= 0.45:
                    ops.append((lid, round(pl, 2)))

        if ops:
            try:
                batch_seq += 1
                bid = f"b{batch_seq}"
                r_b = send_control_req(req_sock, {"type": "batch_begin", "id": bid})
                ok_all = bool(r_b.get("ok"))
                for lid, val in ops:
                    r_op = send_control_req(req_sock, {
                        "type": "scalar",
                        "link_id": lid,
                        "param": "path_loss_db",
                        "value": val,
                        "batch_id": bid,
                    })
                    if r_op.get("ok"):
                        last_sent_pl[lid] = val
                    else:
                        ok_all = False
                r_c = send_control_req(req_sock, {"type": "batch_commit", "id": bid})
                if ok_all and r_c.get("ok"):
                    chan_updates_ok += 1
                else:
                    chan_updates_err += 1
            except Exception as e:
                chan_updates_err += 1
                print(f"[arena] control batch err t={t_sim:.2f}s: {e}", flush=True)
        return edge_pl_summary, est_active, est_pruned

    # Initial channel graph sync before motion begins
    push_channel_graph(0.0)

    duration_s = args.duration_s
    total_ctrl_steps = int(round(duration_s / (SIM_DT * CTRL_DECIMATION)))
    ctrl_dt = SIM_DT * CTRL_DECIMATION  # 0.02 s (50 Hz)

    telemetry_path = out_dir / "arena_telemetry.jsonl"
    tf = telemetry_path.open("w", encoding="utf-8")
    qpos_trace_t: list[float] = []
    qpos_trace_q: list[np.ndarray] = []

    t_wall0 = time.monotonic()
    print(
        f"[arena] START {args.scenario} (29-DOF Running G1, bots={num_bots}, cells={len(gnbs)}, "
        f"ues={num_ues}, E={2*len(gnbs)*num_ues}, dur={duration_s}s, netem={netem_mode}, hit={args.hit_ms}ms)",
        flush=True,
    )

    for cstep in range(total_ctrl_steps):
        t_sim = cstep * ctrl_dt

        # 1. Dynamic 10 Hz Channel-Graph update
        edges_pl: dict[str, float] = {}
        est_act = est_prn = 0
        if cstep % 5 == 0 and not netem_mode:
            edges_pl, est_act, est_prn = push_channel_graph(t_sim)

        # 2. Send 50 Hz proprioception state packets to Edge RL Controller(s)
        for b in range(num_bots):
            st = extract_g1_state(data, b)
            z = float(st.pos[2])
            tilt = math.degrees(max(abs(st.pitch), abs(st.roll)))
            if z < min_z[b]:
                min_z[b] = z
            if tilt > max_tilt[b]:
                max_tilt[b] = tilt
            if fell_at[b] is None and is_g1_fallen(st):
                fell_at[b] = round(t_sim, 3)
                print(f"[arena] BOT h{b} FELL at t={t_sim:.2f}s x={st.pos[0]:.2f}m z={z:.2f}m tilt={tilt:.1f}deg", flush=True)

            # Track waypoint completion (mission success KPI!)
            if fell_at[b] is None:
                while waypoints_reached[b] < len(spec["waypoints_x"]) and float(st.pos[0]) >= spec["waypoints_x"][waypoints_reached[b]]:
                    waypoints_reached[b] += 1

            # Velocity & upper-body arm command (fancy warehouse task vs simple lane-keeping)
            cur_aoi_ms = max(0.0, (t_sim - last_rx_sim[b]) * 1000.0)
            if task_mgr is not None:
                cmd_vel_b, arm_mode_b = task_mgr.step_bot_command(
                    b, t_sim,
                    float(st.pos[0]), float(st.pos[1]), z, float(st.yaw),
                    tilt, fell_at[b] is not None, cur_aoi_ms,
                )
            elif enable_real_cam and b == cam_bot_idx and spec["family"] == "s2_handover":
                # S2 Active Visual Inspection: Patrol -> Stop at Station -> Turn +82 deg -> Dwell -> Return to Patrol!
                base_vx, base_vy, _ = spec["cmd_vels"][b]
                if t_sim < 1.2:
                    base_vx = base_vx * (0.45 + 0.55 * (t_sim / 1.2))
                if fell_at[b] is None:
                    if inspect_phase == "patrol":
                        if inspect_next_idx < len(inspect_stations_x) and float(st.pos[0]) >= (inspect_stations_x[inspect_next_idx] - 0.55):
                            inspect_cur_idx = inspect_next_idx
                            station_reached[inspect_cur_idx] = True
                            inspect_phase = "turn_in"
                            inspect_t0 = t_sim
                            print(f"[arena] ACTIVE INSPECT START bot=h{b} station={inspect_cur_idx} x={st.pos[0]:.2f}m t={t_sim:.2f}s", flush=True)
                    elif inspect_phase == "turn_in":
                        tx_m = inspect_stations_x[inspect_cur_idx]
                        des_yaw_m = math.atan2(inspect_target_y - float(st.pos[1]), tx_m - float(st.pos[0]))
                        err_in = math.atan2(math.sin(des_yaw_m - float(st.yaw)), math.cos(des_yaw_m - float(st.yaw)))
                        if abs(err_in) < math.radians(12.0) or (t_sim - inspect_t0) >= 2.0:
                            inspect_phase = "dwell"
                            inspect_t0 = t_sim
                    elif inspect_phase == "dwell":
                        if (t_sim - inspect_t0) >= inspect_dwell_s:
                            inspect_phase = "turn_out"
                            inspect_t0 = t_sim
                    elif inspect_phase == "turn_out":
                        err_out = math.atan2(math.sin(0.0 - float(st.yaw)), math.cos(0.0 - float(st.yaw)))
                        if abs(err_out) < math.radians(12.0) or (t_sim - inspect_t0) >= 2.0:
                            print(
                                f"[arena] ACTIVE INSPECT END   bot=h{b} station={inspect_cur_idx} "
                                f"sensed={station_sensed_s[inspect_cur_idx]:.2f}s/{inspect_req_s:.1f}s t={t_sim:.2f}s",
                                flush=True,
                            )
                            inspect_next_idx += 1
                            inspect_cur_idx = -1
                            inspect_phase = "patrol"
                            inspect_resume_t0 = t_sim

                if inspect_phase == "turn_in" and inspect_cur_idx >= 0:
                    tx_m = inspect_stations_x[inspect_cur_idx]
                    des_yaw_m = math.atan2(inspect_target_y - float(st.pos[1]), tx_m - float(st.pos[0]))
                    err_in = math.atan2(math.sin(des_yaw_m - float(st.yaw)), math.cos(des_yaw_m - float(st.yaw)))
                    cmd_vel_b = (0.0, 0.0, max(-0.90, min(0.90, 1.8 * err_in)))
                elif inspect_phase == "dwell" and inspect_cur_idx >= 0:
                    tx_m = inspect_stations_x[inspect_cur_idx]
                    des_yaw_m = math.atan2(inspect_target_y - float(st.pos[1]), tx_m - float(st.pos[0]))
                    err_dw = math.atan2(math.sin(des_yaw_m - float(st.yaw)), math.cos(des_yaw_m - float(st.yaw)))
                    cmd_vel_b = (0.0, 0.0, max(-0.75, min(0.75, 1.6 * err_dw)))
                elif inspect_phase == "turn_out":
                    err_out = math.atan2(math.sin(0.0 - float(st.yaw)), math.cos(0.0 - float(st.yaw)))
                    cmd_vel_b = (0.0, 0.0, max(-0.90, min(0.90, 1.8 * err_out)))
                else:
                    # Smooth 1.2 s post-turn re-acceleration ramp so G1 never stumbles resuming patrol!
                    if (t_sim - inspect_resume_t0) < 1.2:
                        base_vx = base_vx * (0.40 + 0.60 * max(0.0, (t_sim - inspect_resume_t0) / 1.2))
                    if spec["family"] == "s3_association" and inspect_next_idx >= len(inspect_stations_x):
                        base_vx = 0.0  # Completed all border inspection stations -> hold upright!
                    y_err = init_ys[b] - float(st.pos[1])
                    yaw_des = max(-0.35, min(0.35, 0.35 * y_err))
                    yaw_err = math.atan2(math.sin(yaw_des - float(st.yaw)), math.cos(yaw_des - float(st.yaw)))
                    cmd_vel_b = (base_vx, base_vy, max(-0.6, min(0.6, 1.8 * yaw_err)))
                arm_mode_b = 0
            elif enable_real_cam and b == cam_bot_idx and spec["family"] == "s3_association":
                # S3 Option A: Closed-Loop 5G Vision-Guided Obstacle Avoidance (driven 100% by live 5G DL VACK bboxes!)
                base_vx, base_vy, _ = spec["cmd_vels"][b]
                if t_sim < 1.2:
                    base_vx = base_vx * (0.45 + 0.55 * (t_sim / 1.2))
                if float(st.pos[0]) >= 19.2:
                    # Smooth 1.2 m linear braking into the Cyan Goal Docking Pad (x=20.0 m) — zero abrupt-stop tip!
                    base_vx = max(0.0, min(base_vx, 0.9 * max(0.0, 20.4 - float(st.pos[0]))))
                evading = (t_sim < s3_avoid_until) and (base_vx > 0.15)
                y_des_raw = init_ys[b] + (1.48 * s3_avoid_dir if evading else 0.0)
                # Rate-limited lateral target slew (1.10 m/s) prevents sharp yaw-reversal whips under 5G latency!
                dy_step = max(-0.022, min(0.022, y_des_raw - s3_y_target))
                s3_y_target += dy_step
                if evading or abs(s3_y_target - init_ys[b]) > 0.18:
                    base_vx = min(base_vx, 1.08)
                y_err = s3_y_target - float(st.pos[1])
                yaw_des = max(-0.32, min(0.32, 0.38 * y_err))
                yaw_err = math.atan2(math.sin(yaw_des - float(st.yaw)), math.cos(yaw_des - float(st.yaw)))
                cmd_vel_b = (base_vx, 0.0, max(-0.52, min(0.52, 1.55 * yaw_err)))
                arm_mode_b = 0
                # Real physical contact & clearance tracking against solid warehouse obstacle colliders!
                for oi, (ox, oy) in enumerate(s3_obs_xy):
                    dx_o = max(0.0, abs(float(st.pos[0]) - ox) - 0.34)
                    dy_o = max(0.0, abs(float(st.pos[1]) - oy) - 0.50)
                    s3_obs_min_clr[oi] = min(s3_obs_min_clr[oi], math.hypot(dx_o, dy_o))
                    if fell_at[b] is None and float(st.pos[0]) >= (ox + 0.55):
                        s3_obs_passed[oi] = True
                if s3_obs_gids:
                    for ci in range(data.ncon):
                        cc = data.contact[ci]
                        if int(cc.geom1) in s3_obs_gids or int(cc.geom2) in s3_obs_gids:
                            s3_coll_steps += 1
                            break
            else:
                base_vx, base_vy, _ = spec["cmd_vels"][b]
                if t_sim < 1.2:
                    base_vx = base_vx * (0.45 + 0.55 * (t_sim / 1.2))
                # S3 aisle patrol robots smoothly brake & dock inside their serving cell (dx: 12.4 -> 13.8 m)
                if spec["family"] == "s3_association":
                    dx_now_b = float(st.pos[0]) - init_xs[b]
                    if dx_now_b >= 12.4:
                        base_vx = max(0.0, min(base_vx, 0.9 * max(0.0, 13.8 - dx_now_b)))
                y_err = init_ys[b] - float(st.pos[1])
                yaw_des = max(-0.35, min(0.35, 0.35 * y_err))
                yaw_err = math.atan2(math.sin(yaw_des - float(st.yaw)), math.cos(yaw_des - float(st.yaw)))
                cmd_vel_b = (base_vx, base_vy, max(-0.6, min(0.6, 1.8 * yaw_err)))
                arm_mode_b = 0

            tx_pkts[b] += 1
            if netem_mode:
                # Matched-RTT synthetic i.i.d. random delay baseline
                lead_s = 0.025
                qj_pred = st.qj + lead_s * st.dqj
                tq = step_policy_with_arm_mode(
                    local_policy[b], st.omega, st.quat, qj_pred, st.dqj, t_sim + lead_s,
                    cmd_vel_b, arm_mode_b, netem_arm_states[b], DEFAULT_ANGLES, arm_poses_map,
                )
                rtt_sample_ms = max(5.0, rng.gauss(args.netem_rtt_ms, args.netem_jitter_ms))
                if rng.random() >= (args.netem_loss_pct / 100.0):
                    netem_queues[b].append((t_sim + rtt_sample_ms / 1000.0, tq, rtt_sample_ms))
            else:
                # Check handover blackout window (HIT)
                in_blackout = (b == 0 and t_sim < ho_blackout_until)
                if not in_blackout:
                    ue_idx = active_ue_for_bot0 if (b == 0 and spec["bot_to_ue_mode"] == "handover_6cell") else b
                    pkt = struct.pack(
                        STATE_FMT,
                        b"G1", 1, b, tx_pkts[b], now_us(), t_sim,
                        *(float(v) for v in st.omega),
                        *(float(v) for v in st.quat),
                        *(float(v) for v in st.qj),
                        *(float(v) for v in st.dqj),
                        *(float(v) for v in cmd_vel_b),
                        int(arm_mode_b),
                    )
                    try:
                        arena_socks[ue_idx].sendto(pkt, modem_sock_paths[ue_idx])
                    except OSError:
                        pass

        # 2B. Real onboard RGB camera capture & live 5G NR Uplink JPEG streaming! (5 Hz for 40s S2 HO corridor, 10 Hz for S3)
        cam_stride = 10 if spec["family"] == "s2_handover" else 5
        if cam_renderer is not None and (cstep % cam_stride == 0):
            in_bo = (cam_bot_idx == 0 and t_sim < ho_blackout_until)
            if not in_bo:
                cam_renderer.update_scene(data, camera=f"g1_{cam_bot_idx}_head_rgb_cam")
                rgb_img = cam_renderer.render()
                cam_q = 48
                jpeg_b = rvn.encode_rgb_jpeg(rgb_img, quality=cam_q)
                cam_tx_seq += 1
                cam_ue = active_ue_for_bot0 if (cam_bot_idx == 0 and spec["bot_to_ue_mode"] == "handover_6cell") else cam_bot_idx
                cam_tx_bytes += rvn.send_camera_frame_udp(
                    cam_socks[cam_ue], cam_dsts[cam_ue], cam_bot_idx, cam_tx_seq, now_us(), t_sim, jpeg_b
                )

        # 3. Real-time wall-clock MuJoCo physics + non-blocking 5G action & vision ACK reception (Pure ZOH)
        step_rtts = [None] * num_bots
        step_cam_rtt = None
        for sub in range(CTRL_DECIMATION):
            if netem_mode:
                t_now_sim = t_sim + sub * SIM_DT
                for b in range(num_bots):
                    still = []
                    for arr_t, tq, rms in netem_queues[b]:
                        if arr_t <= t_now_sim:
                            target_qs[b] = tq
                            rx_pkts[b] += 1
                            rtts_ms[b].append(rms)
                            step_rtts[b] = rms
                            last_rx_sim[b] = t_now_sim
                        else:
                            still.append((arr_t, tq, rms))
                    netem_queues[b] = still
            else:
                for u_idx, s in enumerate(arena_socks):
                    while True:
                        try:
                            raw = s.recv(4096)
                        except BlockingIOError:
                            break
                        if len(raw) != CMD_SIZE:
                            continue
                        f = struct.unpack(CMD_FMT, raw)
                        if f[0] != b"G1" or f[1] != 2:
                            continue
                        b = f[2]
                        if b == 0 and t_sim < ho_blackout_until:
                            continue  # Drop packets arriving during L3 HIT blackout
                        if 0 <= b < num_bots:
                            rtt = (now_us() - f[5]) / 1000.0
                            target_qs[b] = np.array(f[6:35], dtype=np.float64)
                            rx_pkts[b] += 1
                            rtts_ms[b].append(rtt)
                            step_rtts[b] = rtt
                            last_rx_sim[b] = t_sim + sub * SIM_DT
                for cs in cam_socks:
                    while True:
                        try:
                            craw = cs.recv(4096)
                        except BlockingIOError:
                            break
                        if len(craw) == rvn.VA_SIZE and craw[:4] == b"VACK":
                            vf = struct.unpack(rvn.VA_FMT, craw)
                            cam_rx_acks += 1
                            cam_last_det = bool(vf[2])
                            cam_last_bbox = [int(vf[6]), int(vf[7]), int(vf[8]), int(vf[9])]
                            cam_last_conf = float(vf[10])
                            vrtt = (now_us() - vf[5]) / 1000.0
                            cam_rtts_ms.append(vrtt)
                            step_cam_rtt = vrtt
                            cam_last_rx_sim = t_sim + sub * SIM_DT
                            if cam_last_det:
                                cam_rx_detected += 1
                                st_c = extract_g1_state(data, cam_bot_idx)
                                bx_c = float(st_c.pos[0])
                                yaw_c_deg = math.degrees(float(st_c.yaw))
                                if spec["family"] == "s2_handover":
                                    # S2: Count confirmed 5G UL sensing dwell time ONLY when upright, at station, AND turned facing target!
                                    if fell_at[cam_bot_idx] is None and yaw_c_deg >= 40.0:
                                        for gi, gx in enumerate(inspect_stations_x):
                                            if abs(bx_c - gx) <= 1.8:
                                                station_dwell_frames[gi] += 1
                                                station_sensed_s[gi] = min(inspect_dwell_s, round(station_sensed_s[gi] + cam_dt_s, 3))
                                                if station_sensed_s[gi] >= inspect_req_s:
                                                    cv_gates_detected.add(gi)
                                elif spec["family"] == "s3_association":
                                    # S3 Option A: Trigger closed-loop evasive steering PURELY from live 5G DL VACK bounding box!
                                    x1, y1, x2, y2 = cam_last_bbox
                                    bw = x2 - x1 + 1
                                    bh = y2 - y1 + 1
                                    cx = 0.5 * (x1 + x2)
                                    t_now_c = t_sim + sub * SIM_DT
                                    if fell_at[cam_bot_idx] is None and bw >= 14 and bh >= 10 and (24.0 <= cx <= 136.0):
                                        if t_now_c >= s3_avoid_until:
                                            s3_avoid_dir = -1 if cx < 80.0 else 1
                                            s3_avoid_until = t_now_c + 3.0
                                            s3_avoid_triggers += 1
                                            print(
                                                f"[arena] S3 5G-CV AVOID TRIGGER t={t_now_c:.2f}s x={bx_c:.2f}m "
                                                f"bbox={cam_last_bbox} cx={cx:.0f} -> steer={'SOUTH(-Y)' if s3_avoid_dir<0 else 'NORTH(+Y)'}",
                                                flush=True,
                                            )
                                        elif t_now_c > s3_avoid_until - 0.8:
                                            # Still seeing an obstacle ahead while evading -> extend hold in SAME direction (no mid-swerve whip!)
                                            s3_avoid_until = max(s3_avoid_until, t_now_c + 2.2)

            for b in range(num_bots):
                apply_g1_pd_zoh(data, b, target_qs[b])
            if task_mgr is not None:
                task_mgr.sync_parcels_in_mujoco(data, [extract_g1_state(data, b) for b in range(num_bots)])
            mujoco.mj_step(model, data)

            if not netem_mode:
                target_wall = t_wall0 + (t_sim + (sub + 1) * SIM_DT)
                rem = target_wall - time.monotonic()
                if rem > 0.0004:
                    time.sleep(rem)

        # 4. Telemetry (50 Hz) + 25 Hz qpos trace for 3D studio replay
        rec: dict[str, Any] = {
            "t_sim": round(t_sim, 3),
            "active_ue0": active_ue_for_bot0,
        }
        if edges_pl:
            rec["edges_pl"] = edges_pl
            rec["est_active_edges"] = est_act
            rec["est_pruned_edges"] = est_prn
        for b in range(num_bots):
            st = extract_g1_state(data, b)
            aoi_ms = max(0.0, (t_sim + ctrl_dt - last_rx_sim[b]) * 1000.0)
            aois_ms[b].append(aoi_ms)
            rec[f"b{b}_x"] = round(float(st.pos[0]), 4)
            rec[f"b{b}_y"] = round(float(st.pos[1]), 4)
            rec[f"b{b}_z"] = round(float(st.pos[2]), 4)
            rec[f"b{b}_tilt"] = round(math.degrees(max(abs(st.pitch), abs(st.roll))), 2)
            rec[f"b{b}_rtt_ms"] = round(step_rtts[b], 2) if step_rtts[b] is not None else None
            rec[f"b{b}_aoi_ms"] = round(aoi_ms, 2)
            if task_mgr is not None:
                rec[f"b{b}_phase"] = task_mgr.phase[b]
                rec[f"b{b}_holding"] = task_mgr.holding[b]
                rec[f"b{b}_dropped"] = task_mgr.parcel_dropped[b]
                rec[f"b{b}_delivered"] = task_mgr.parcel_delivered[b]
                rec[f"b{b}_docked"] = task_mgr.docked[b]
        if cam_renderer is not None:
            cam_aoi = max(0.0, (t_sim + ctrl_dt - cam_last_rx_sim) * 1000.0)
            cam_aois_ms.append(cam_aoi)
            if spec["family"] == "s3_association":
                h1_coll = (s3_coll_steps >= 5)
                obs_av_cnt = 0 if h1_coll else sum(1 for p in s3_obs_passed if p)
                sens_pct_now = round(100.0 * obs_av_cnt / 2.0, 1)
                rec["s3_evading"] = bool(t_sim < s3_avoid_until)
                rec["s3_avoid_dir"] = int(s3_avoid_dir)
                rec["s3_coll_steps"] = int(s3_coll_steps)
                rec["s3_obs_avoided"] = int(obs_av_cnt)
            else:
                sens_pct_now = round(
                    100.0 * sum(min(s, inspect_req_s) for s in station_sensed_s) / max(1e-6, len(inspect_stations_x) * inspect_req_s),
                    1,
                )
            rec["cam_tx_seq"] = cam_tx_seq
            rec["cam_rx_acks"] = cam_rx_acks
            rec["cam_detected"] = cam_last_det
            rec["cam_conf"] = round(cam_last_conf, 3)
            rec["cam_bbox"] = cam_last_bbox
            rec["cam_vision_rtt_ms"] = round(step_cam_rtt, 2) if step_cam_rtt is not None else None
            rec["cam_vision_aoi_ms"] = round(cam_aoi, 1)
            rec["cv_gates_detected"] = len(cv_gates_detected) if spec["family"] != "s3_association" else (0 if s3_coll_steps >= 5 else sum(1 for p in s3_obs_passed if p))
            rec["inspect_phase"] = inspect_phase if spec["family"] != "s3_association" else ("evade" if t_sim < s3_avoid_until else "cruise")
            rec["inspect_station_idx"] = inspect_cur_idx
            rec["station_sensed_s"] = [round(s, 2) for s in station_sensed_s]
            rec["sensing_completion_pct"] = sens_pct_now
        tf.write(json.dumps(rec, separators=(",", ":")) + "\n")

        if cstep % 2 == 0:
            qpos_trace_t.append(t_sim)
            qpos_trace_q.append(data.qpos.copy())

    tf.close()
    np.savez_compressed(
        out_dir / "qpos_trace.npz",
        t=np.array(qpos_trace_t, dtype=np.float32),
        qpos=np.array(qpos_trace_q, dtype=np.float32),
    )

    wall_elapsed = time.monotonic() - t_wall0
    bots_summary: dict[str, Any] = {}
    n_cv_gates = len(cv_gates_detected) if enable_real_cam else 0
    h1_collided = (s3_coll_steps >= 5)
    s3_obs_avoided = 0 if h1_collided else sum(1 for p in s3_obs_passed if p)
    if enable_real_cam and spec["family"] == "s3_association":
        n_cv_gates = s3_obs_avoided
        sensing_completion_pct = round(100.0 * s3_obs_avoided / 2.0, 2)
    else:
        sensing_completion_pct = round(
            100.0 * sum(min(s, inspect_req_s) for s in station_sensed_s) / max(1e-6, len(inspect_stations_x) * inspect_req_s),
            2,
        ) if enable_real_cam else 0.0
    for b in range(num_bots):
        st = extract_g1_state(data, b)
        arr = np.array(rtts_ms[b], dtype=np.float64) if rtts_ms[b] else np.array([], dtype=np.float64)
        aoi_arr = np.array(aois_ms[b], dtype=np.float64) if aois_ms[b] else np.array([], dtype=np.float64)
        dx = float(st.pos[0]) - init_xs[b]
        fin_x = float(st.pos[0])
        is_upright = (fell_at[b] is None)
        # Formal Goal Predicate & Completion (%) per scenario family:
        if spec["family"] == "s2_handover":
            goal_x_m = 53.5
            goal_cv = len(inspect_stations_x)  # 3 active stop-turn-dwell stations across 6-cell corridor
            task_ok_b = bool(is_upright and (n_cv_gates >= goal_cv))
            prog_pct = 100.0 if task_ok_b else min(95.0, sensing_completion_pct)
            goal_err_m = round(max(0.0, goal_x_m - fin_x), 3)
        elif spec["family"] == "s3_association":
            goal_dx_m = 12.0
            if enable_real_cam and b == cam_bot_idx:
                # H1 Closed-Loop Vision Obstacle Avoidance Goal: upright AND zero collision AND avoided 2/2 obstacles AND reached dock (x >= 19.0 m)
                nav_prog = max(0.0, min(1.0, (fin_x - init_xs[b]) / 11.0))
                av_prog = float(s3_obs_avoided) / 2.0
                task_ok_b = bool(is_upright and (not h1_collided) and (s3_obs_avoided >= 2) and (fin_x >= 19.0))
                prog_pct = 100.0 if task_ok_b else min(95.0, round(50.0 * av_prog + 50.0 * nav_prog, 2))
                goal_err_m = round(max(0.0, 20.0 - fin_x), 3)
            else:
                nav_prog = max(0.0, min(1.0, dx / goal_dx_m))
                task_ok_b = bool(is_upright and (dx >= goal_dx_m))
                prog_pct = 100.0 if task_ok_b else min(95.0, round(100.0 * nav_prog, 2))
                goal_err_m = round(max(0.0, goal_dx_m - dx), 3)
        else:
            task_ok_b = bool(is_upright and waypoints_reached[b] == len(spec["waypoints_x"]))
            prog_pct = 100.0 if task_ok_b else round(100.0 * waypoints_reached[b] / max(1, len(spec["waypoints_x"])), 2)
            goal_err_m = 0.0

        bots_summary[f"h{b}"] = {
            "fell": not is_upright,
            "fall_time_s": fell_at[b],
            "run_dx_m": round(dx, 3),
            "avg_speed_mps": round(dx / duration_s, 3),
            "final_x_m": round(fin_x, 3),
            "waypoints_reached": waypoints_reached[b],
            "waypoints_total": len(spec["waypoints_x"]),
            "mission_success": task_ok_b,
            "task_goal_success": task_ok_b,
            "task_progress_pct": prog_pct,
            "goal_error_m": goal_err_m,
            "min_z_m": round(min_z[b], 4),
            "max_tilt_deg": round(max_tilt[b], 2),
            "tx_pkts": tx_pkts[b],
            "rx_pkts": rx_pkts[b],
            "delivery_pct": round(100.0 * rx_pkts[b] / max(1, tx_pkts[b]), 2),
            "rtt": {
                "count": int(arr.size),
                "mean_ms": round(float(np.mean(arr)), 2) if arr.size else None,
                "p50_ms": round(float(np.percentile(arr, 50)), 2) if arr.size else None,
                "p95_ms": round(float(np.percentile(arr, 95)), 2) if arr.size else None,
                "p99_ms": round(float(np.percentile(arr, 99)), 2) if arr.size else None,
                "max_ms": round(float(np.max(arr)), 2) if arr.size else None,
            },
            "aoi": {
                "mean_ms": round(float(np.mean(aoi_arr)), 2) if aoi_arr.size else None,
                "p95_ms": round(float(np.percentile(aoi_arr, 95)), 2) if aoi_arr.size else None,
                "p99_ms": round(float(np.percentile(aoi_arr, 99)), 2) if aoi_arr.size else None,
                "max_ms": round(float(np.max(aoi_arr)), 2) if aoi_arr.size else None,
            },
        }
        if task_mgr is not None:
            bots_summary[f"h{b}"].update(task_mgr.bot_summary(b, fell_at[b] is not None))

    n_ok_bots = sum(1 for bv in bots_summary.values() if bv["task_goal_success"])
    fleet_goal_summary = {
        "robots_succeeded": n_ok_bots,
        "robots_total": num_bots,
        "robot_mission_success_rate_pct": round(100.0 * n_ok_bots / max(1, num_bots), 2),
        "fleet_all_success": (n_ok_bots == num_bots),
        "mean_task_progress_pct": round(float(np.mean([bv["task_progress_pct"] for bv in bots_summary.values()])), 2),
        "init_jitter": init_jitter_used,
        "seed": args.seed,
        "perturbations": perturb_info,
    }

    summary = {
        "scenario": args.scenario,
        "family": spec["family"],
        "task_mode": task_mode,
        "real_camera_enabled": enable_real_cam,
        "real_camera_kpis": {
            "cam_bot_idx": cam_bot_idx,
            "tx_frames": cam_tx_seq,
            "rx_acks": cam_rx_acks,
            "frame_delivery_pct": round(100.0 * cam_rx_acks / max(1, cam_tx_seq), 2),
            "tx_ul_kbps": round((cam_tx_bytes * 8.0) / max(0.1, duration_s) / 1000.0, 2),
            "rx_detected_frames": cam_rx_detected,
            "cv_gates_detected": n_cv_gates,
            "cv_gates_total": len(inspect_stations_x),
            "cv_gates_ids": sorted(cv_gates_detected) if spec["family"] != "s3_association" else [i for i, p in enumerate(s3_obs_passed) if p and not h1_collided],
            "inspect_stations_x": inspect_stations_x,
            "inspect_dwell_s": inspect_dwell_s,
            "inspect_req_s": inspect_req_s,
            "station_reached": station_reached if spec["family"] != "s3_association" else s3_obs_passed,
            "station_sensed_s": [round(s, 3) for s in station_sensed_s],
            "station_dwell_frames": station_dwell_frames,
            "sensing_completion_pct": sensing_completion_pct,
            "s3_avoid_triggers": s3_avoid_triggers,
            "s3_collision_steps": s3_coll_steps,
            "s3_collided": h1_collided,
            "s3_obstacles_avoided": s3_obs_avoided,
            "s3_obs_min_clearance_m": [round(v, 3) for v in s3_obs_min_clr],
            "vision_rtt_p50_ms": round(float(np.percentile(cam_rtts_ms, 50)), 2) if cam_rtts_ms else None,
            "vision_rtt_p99_ms": round(float(np.percentile(cam_rtts_ms, 99)), 2) if cam_rtts_ms else None,
            "vision_aoi_max_ms": round(float(np.max(cam_aois_ms)), 1) if cam_aois_ms else None,
        } if enable_real_cam else None,
        "isd_m": spec["isd_m"],
        "cells": len(gnbs),
        "ues": num_ues,
        "directed_edges": 2 * len(gnbs) * num_ues,
        "hit_ms": args.hit_ms,
        "channel_source": channel_source,
        "netem_mode": netem_mode,
        "duration_sim_s": duration_s,
        "wall_elapsed_s": round(wall_elapsed, 3),
        "rtf": round(duration_s / max(wall_elapsed, 1e-6), 3),
        "chan_updates_ok": chan_updates_ok,
        "chan_updates_err": chan_updates_err,
        "handover_events": handover_events,
        "goal_evaluation": fleet_goal_summary,
        "bots": bots_summary,
    }
    (out_dir / "arena_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"[arena] DONE {args.scenario}: {json.dumps(bots_summary, indent=2)}", flush=True)

    for s in arena_socks:
        s.close()
    for cs in cam_socks:
        cs.close()
    if cam_renderer is not None:
        cam_renderer.close()
    if req_sock is not None:
        req_sock.close()


def main() -> None:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_m = sub.add_parser("modem")
    p_m.add_argument("--ue-idx", type=int, required=True)
    p_m.add_argument("--unix-sock", required=True)
    p_m.add_argument("--arena-sock", required=True)
    p_m.add_argument("--ue-port", type=int, required=True)
    p_m.add_argument("--ctrl-ip", required=True)
    p_m.add_argument("--ctrl-port", type=int, required=True)

    p_c = sub.add_parser("controller")
    p_c.add_argument("--ctrl-id", type=int, required=True)
    p_c.add_argument("--bind-ip", default="10.45.1.1")
    p_c.add_argument("--port", type=int, required=True)
    p_c.add_argument("--lead-ms", type=float, default=25.0)

    p_u = sub.add_parser("ul_cam")
    p_u.add_argument("--ue-idx", type=int, required=True)
    p_u.add_argument("--edge-ip", default="10.45.1.1")
    p_u.add_argument("--edge-port", type=int, required=True)
    p_u.add_argument("--mbps", type=float, default=2.0)
    p_u.add_argument("--fps", type=float, default=30.0)

    p_b = sub.add_parser("bg_traffic")
    p_b.add_argument("--target-ip", required=True)
    p_b.add_argument("--target-port", type=int, default=9999)
    p_b.add_argument("--mbps", type=float, default=5.0)

    p_a = sub.add_parser("arena")
    p_a.add_argument("--scenario", required=True)
    p_a.add_argument("--duration-s", type=float, default=42.0)
    p_a.add_argument("--sock-dir", default="")
    p_a.add_argument("--out-dir", required=True)
    p_a.add_argument("--control-endpoint", default="")
    p_a.add_argument("--links-json", default="")
    p_a.add_argument("--hit-ms", type=float, default=0.0)
    p_a.add_argument("--channel-source", choices=["3gpp", "sionna_rt", "nv_warehouse_rt"], default="3gpp")
    p_a.add_argument("--task-mode", choices=["simple", "fancy"], default="simple")
    p_a.add_argument("--remote-modem-host", default="")
    p_a.add_argument("--remote-modem-base-port", type=int, default=16000)
    p_a.add_argument("--enable-real-camera", action="store_true")
    p_a.add_argument("--cam-bot-idx", type=int, default=0)
    p_a.add_argument("--remote-cam-base-port", type=int, default=16200)
    p_a.add_argument("--prune-threshold-db", type=float, default=None)
    p_a.add_argument("--netem-rtt-ms", type=float, default=0.0)
    p_a.add_argument("--netem-jitter-ms", type=float, default=5.0)
    p_a.add_argument("--netem-loss-pct", type=float, default=0.0)
    p_a.add_argument("--init-jitter", action="store_true")
    p_a.add_argument("--seed", type=int, default=42)

    p_ab = sub.add_parser("arena_udp_bridge")
    p_ab.add_argument("--ue-idx", type=int, required=True)
    p_ab.add_argument("--listen-port", type=int, required=True)
    p_ab.add_argument("--arena-sock", required=True)
    p_ab.add_argument("--modem-sock", required=True)

    p_er = sub.add_parser("edge_udp_relay")
    p_er.add_argument("--ctrl-id", type=int, required=True)
    p_er.add_argument("--upf-ip", default="10.45.1.1")
    p_er.add_argument("--upf-port", type=int, required=True)
    p_er.add_argument("--orin-ip", required=True)
    p_er.add_argument("--orin-port", type=int, required=True)

    args = ap.parse_args()
    if args.cmd == "modem":
        run_modem(args)
    elif args.cmd == "controller":
        run_controller(args)
    elif args.cmd == "arena_udp_bridge":
        run_arena_udp_bridge(args)
    elif args.cmd == "edge_udp_relay":
        run_edge_udp_relay(args)
    elif args.cmd == "ul_cam":
        run_ul_cam(args)
    elif args.cmd == "bg_traffic":
        run_bg_traffic(args)
    elif args.cmd == "arena":
        run_arena(args)


if __name__ == "__main__":
    main()
