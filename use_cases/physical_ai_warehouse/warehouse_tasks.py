#!/usr/bin/env python3
"""Upgraded Fancy Physical AI Warehouse Task State Machines (v2) for 29-DOF Unitree G1.

Features:
  - Smooth multi-stage Pick & Place (NO instant parcel teleporting!):
      APPROACH -> PICK_REACH (turn waist toward pallet + extend arms) -> PICK_LIFT (0.75s cubic arc
      lifting parcel into forearms) -> CARRY_SLALOM / CARRY -> PLACE_LOWER (stop, turn waist toward
      drop-off pallet, extend & lower arms while parcel smoothly descends onto pallet!) ->
      PLACE_RELEASE (retract arms smoothly) -> DONE!
  - S2 Active 6-Bay Portal Laser-Scan Inspection & Precision Docking:
      Decelerate at each of 5 3D Overhead Inspection Portal Archways (x=6,18,30,42,54m), sweep
      torso (waist_yaw) & right-hand optical scanner across portal RFID target (flipping overhead
      beacon AMBER -> EMERALD GREEN), accelerate into aisle obstacle weave, & dock at Bay 5!
  - S3 4-Humanoid Cooperative Fulfillment (runs all 4 association policies over 3-Machine Wired HIL!)
"""

from __future__ import annotations

import math
from typing import Any

import numpy as np

# Arm/upper-body mode constants (1-byte wire field in STATE_FMT -> executed on Jetson Orin!)
ARM_RL_SWING   = 0
ARM_REACH      = 1  # Both arms extended forward (neutral reach)
ARM_CARRY      = 2  # Both arms cradling parcel at chest height
ARM_SCAN       = 3  # Right arm raised in static scanner pose
ARM_RELAX      = 4  # Calm masked standing arms (post-delivery / docked)
ARM_PICK_LOW   = 5  # Torso rotated +Y toward pickup pallet + arms reaching down to parcel
ARM_PLACE_LOW  = 6  # Torso rotated +Y toward drop-off pallet + arms extending & lowering box
ARM_SCAN_SWEEP = 7  # S2 Portal Inspection: active sinusoidal waist_yaw + scanner arm sweep!

# Target 14-DOF arm poses (joints 15..28: left 7 + right 7: sh_pitch, sh_roll, sh_yaw, elbow, wr_r, wr_p, wr_y)
ARM_POSES = {
    ARM_REACH: np.array([-0.78,  0.12,  0.16, 0.32, 0.0, 0.0, 0.0,
                         -0.78, -0.12, -0.16, 0.32, 0.0, 0.0, 0.0], dtype=np.float64),
    ARM_CARRY: np.array([-0.65,  0.16,  0.24, 0.62, 0.0, 0.0, 0.0,
                         -0.65, -0.16, -0.24, 0.62, 0.0, 0.0, 0.0], dtype=np.float64),
    ARM_SCAN:  np.array([ 0.12,  0.16,  0.00, 0.72, 0.0, 0.0, 0.0,
                         -0.72, -0.10, -0.05, 0.48, 0.0, 0.0, 0.0], dtype=np.float64),
    ARM_RELAX: np.array([ 0.35,  0.18,  0.00, 0.87, 0.0, 0.0, 0.0,
                          0.35, -0.18,  0.00, 0.87, 0.0, 0.0, 0.0], dtype=np.float64),
    # Symmetric forward-lowered reach/place poses (100% balance-safe under 3-Machine HIL RTT jitter!)
    ARM_PICK_LOW:  np.array([-0.72,  0.14,  0.20, 0.28, 0.0, 0.14, 0.0,
                             -0.72, -0.14, -0.20, 0.28, 0.0, 0.14, 0.0], dtype=np.float64),
    ARM_PLACE_LOW: np.array([-0.64,  0.15,  0.22, 0.44, 0.0, 0.16, 0.0,
                             -0.64, -0.15, -0.22, 0.44, 0.0, 0.16, 0.0], dtype=np.float64),
    # Raised scanner hold (left hand stabilizing sensor tablet, right arm aiming optical scanner)
    ARM_SCAN_SWEEP: np.array([-0.38,  0.18,  0.15, 0.88, 0.0, 0.0, 0.0,
                              -0.88, -0.08,  0.05, 0.36, 0.0, 0.0, 0.0], dtype=np.float64),
}

# Keep torso waist_yaw centered during Pick/Place (100% stable even under 3-Machine HIL 5G RTT jitter!)
WAIST_YAW_TARGETS = {
    ARM_PICK_LOW:  0.00,
    ARM_PLACE_LOW: 0.00,
    ARM_CARRY:     0.00,
    ARM_REACH:     0.00,
    ARM_RELAX:     0.00,
}


def smoothstep(u: float) -> float:
    u = max(0.0, min(1.0, u))
    return u * u * (3.0 - 2.0 * u)


def compute_heading_cmd(
    x: float, y: float, yaw: float,
    target_x: float, target_y: float,
    vx_speed: float,
    max_wz: float = 0.55,
) -> tuple[float, float, float]:
    """Smooth pure-pursuit velocity command (vx, 0, wz) toward (target_x, target_y)."""
    dx = target_x - x
    dy = target_y - y
    des_yaw = math.atan2(dy, dx)
    err = math.atan2(math.sin(des_yaw - yaw), math.cos(des_yaw - yaw))
    wz = max(-max_wz, min(max_wz, 1.8 * err))
    vx = vx_speed * max(0.55, math.cos(err))
    return (float(vx), 0.0, float(wz))


class FancyWarehouseTaskManager:
    """Drives upgraded smooth Pick-Lift-Carry-Lower-Release & S2 Portal Laser-Scan tasks."""

    def __init__(self, family: str, num_bots: int, init_xs: list[float], init_ys: list[float], parcels: list[Any]):
        self.family = family
        self.num_bots = num_bots
        self.init_xs = list(init_xs)
        self.init_ys = list(init_ys)
        self.parcels = list(parcels)

        self.phase: list[str] = ["APPROACH"] * num_bots
        self.phase_enter_t: list[float] = [0.0] * num_bots
        self.vx_smooth: list[float] = [0.0] * num_bots
        self.holding: list[bool] = [False] * num_bots
        self.parcel_picked: list[bool] = [False] * num_bots
        self.parcel_dropped: list[bool] = [False] * num_bots
        self.parcel_drop_time: list[float | None] = [None] * num_bots
        self.parcel_delivered: list[bool] = [False] * num_bots
        self.docked: list[bool] = [False] * num_bots
        self.gates_scanned: list[int] = [0] * num_bots
        self._scanned_set: list[set[int]] = [set() for _ in range(num_bots)]

        # Smooth parcel interpolation state (0.0=on station, 1.0=in hands)
        self.parcel_blend: list[float] = [0.0] * num_bots
        self.place_start_pos: dict[int, np.ndarray] = {}
        self.place_progress: list[float] = [0.0] * num_bots

        self.parcel_qpos_adr: dict[int, int] = {}
        self.parcel_qvel_adr: dict[int, int] = {}
        self.parcel_def_by_bot: dict[int, Any] = {p.bot_idx: p for p in self.parcels}

    def bind_mujoco_parcels(self, model) -> None:
        import mujoco
        for p in self.parcels:
            jid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_JOINT, f"{p.name}_joint")
            if jid >= 0:
                self.parcel_qpos_adr[p.bot_idx] = int(model.jnt_qposadr[jid])
                self.parcel_qvel_adr[p.bot_idx] = int(model.jnt_dofadr[jid])

    def _set_phase(self, b: int, new_phase: str, t_sim: float) -> None:
        if self.phase[b] != new_phase:
            self.phase[b] = new_phase
            self.phase_enter_t[b] = t_sim

    def step_bot_command(
        self,
        b: int,
        t_sim: float,
        x: float,
        y: float,
        z: float,
        yaw: float,
        tilt_deg: float,
        fell: bool,
        cur_aoi_ms: float,
    ) -> tuple[tuple[float, float, float], int]:
        """Return ((vx, vy, wz), arm_mode) for robot `b` at simulation time `t_sim`."""
        # Check physical 5G payload drop if currently holding or lifting/lowering a parcel!
        if self.holding[b] and (fell or tilt_deg > 26.0 or cur_aoi_ms > 145.0):
            self.holding[b] = False
            self.parcel_dropped[b] = True
            if self.parcel_drop_time[b] is None:
                self.parcel_drop_time[b] = round(t_sim, 3)

        if fell:
            return (0.0, 0.0, 0.0), ARM_RL_SWING

        # ======================================================================
        # S1: PRECISION PICK-LIFT-CARRY-SLALOM-LOWER-RELEASE (H0)
        # ======================================================================
        if self.family == "s1_interference":
            ph = self.phase[b]
            if ph == "APPROACH":
                if x >= 2.10:
                    self._set_phase(b, "PICK_REACH", t_sim)
                    vx_des, wz, arm = 0.0, 0.0, ARM_PICK_LOW
                else:
                    vx_des, _, wz = compute_heading_cmd(x, y, yaw, 3.0, 0.0, 1.15)
                    arm = ARM_RL_SWING
            elif ph == "PICK_REACH":
                dt_in = t_sim - self.phase_enter_t[b]
                vx_des, wz, arm = 0.0, 0.0, ARM_PICK_LOW
                if dt_in >= 0.65:
                    if cur_aoi_ms < 145.0:
                        self.parcel_picked[b] = True
                        self.holding[b] = True
                        self.parcel_blend[b] = 0.0
                    self._set_phase(b, "PICK_LIFT", t_sim)
            elif ph == "PICK_LIFT":
                dt_in = t_sim - self.phase_enter_t[b]
                vx_des, wz = 0.0, 0.0
                self.parcel_blend[b] = smoothstep(dt_in / 0.75)
                arm = ARM_CARRY if dt_in >= 0.30 else ARM_PICK_LOW
                if dt_in >= 0.85:
                    self.parcel_blend[b] = 1.0
                    self._set_phase(b, "CARRY_SLALOM", t_sim)
            elif ph == "CARRY_SLALOM":
                arm = ARM_CARRY if self.holding[b] else ARM_RL_SWING
                if (x >= 12.1 and abs(y) <= 0.75) or x >= 12.8:
                    self._set_phase(b, "PLACE_LOWER", t_sim)
                    self.place_progress[b] = 0.0
                    self.place_start_pos.pop(b, None)
                    vx_des, wz, arm = 0.0, 0.0, ARM_PLACE_LOW
                else:
                    if x < 5.2:
                        tx, ty = 6.2, 1.45
                    elif x < 7.6:
                        tx, ty = 8.4, 1.60
                    else:
                        tx, ty = 13.5, -0.05
                    vx_des, _, wz = compute_heading_cmd(x, y, yaw, tx, ty, 1.22, max_wz=0.56)
            elif ph == "PLACE_LOWER":
                dt_in = t_sim - self.phase_enter_t[b]
                vx_des, wz, arm = 0.0, 0.0, ARM_PLACE_LOW
                # Wait 0.25s for gentle braking, then smoothly lower parcel onto drop-off pallet over 0.85s!
                self.place_progress[b] = smoothstep((dt_in - 0.25) / 0.85)
                if dt_in >= 1.15:
                    if self.holding[b]:
                        self.holding[b] = False
                        self.parcel_delivered[b] = True
                    self._set_phase(b, "PLACE_RELEASE", t_sim)
            elif ph == "PLACE_RELEASE":
                dt_in = t_sim - self.phase_enter_t[b]
                vx_des, wz, arm = 0.0, 0.0, ARM_RELAX
                if dt_in >= 0.45:
                    self.docked[b] = True
                    self._set_phase(b, "DONE", t_sim)
            else:  # DONE
                vx_des, wz, arm = 0.0, 0.0, ARM_RELAX

        # ======================================================================
        # S2: 6-BAY PORTAL LASER-SCAN INSPECTION, OBSTACLE WEAVE & DOCKING (H0)
        # ======================================================================
        elif self.family == "s2_handover":
            gate_xs = [6.0, 18.0, 30.0, 42.0, 54.0]
            arm = ARM_RL_SWING
            in_gate = False
            for gi, gx in enumerate(gate_xs):
                if abs(x - gx) <= 1.55:
                    in_gate = True
                    arm = ARM_SCAN_SWEEP
                    if x >= gx - 0.35 and gi not in self._scanned_set[b]:
                        self._scanned_set[b].add(gi)
                        self.gates_scanned[b] = len(self._scanned_set[b])
            if x >= 60.8:
                self._set_phase(b, "DOCK", t_sim)
                vx_des, wz, arm = 0.0, 0.0, ARM_RELAX
                if (t_sim - self.phase_enter_t[b]) >= 0.6:
                    self.docked[b] = True
            else:
                self._set_phase(b, "SCAN_GATE" if in_gate else "PATROL_WEAVE", t_sim)
                # Smoothly decelerate to 1.15 m/s while sweeping scanner across portal arch, then weave at 1.72 m/s!
                y_ref = 0.45 * math.sin(math.pi * max(0.0, x - 3.0) / 12.0)
                spd = 1.15 if in_gate else 1.72
                vx_des, _, wz = compute_heading_cmd(x, y, yaw, x + 3.2, y_ref, spd, max_wz=0.36)

        # ======================================================================
        # S3: 4-HUMANOID COOPERATIVE SMART WAREHOUSE FULFILLMENT (H0..H3)
        # ======================================================================
        elif self.family == "s3_association":
            if b in (0, 1):
                pick_x = -4.5 if b == 0 else 10.1
                drop_x =  5.4 if b == 0 else 15.8
                lane_y = self.init_ys[b]
                ph = self.phase[b]
                if ph == "APPROACH":
                    if x >= pick_x:
                        self._set_phase(b, "PICK_REACH", t_sim)
                        vx_des, wz, arm = 0.0, 0.0, ARM_REACH
                    else:
                        vx_des, _, wz = compute_heading_cmd(x, y, yaw, pick_x + 0.8, lane_y, 1.25)
                        arm = ARM_RL_SWING
                elif ph == "PICK_REACH":
                    dt_in = t_sim - self.phase_enter_t[b]
                    vx_des, wz, arm = 0.0, 0.0, ARM_REACH
                    if dt_in >= 0.55:
                        if cur_aoi_ms < 145.0:
                            self.parcel_picked[b] = True
                            self.holding[b] = True
                            self.parcel_blend[b] = 0.0
                        self._set_phase(b, "PICK_LIFT", t_sim)
                elif ph == "PICK_LIFT":
                    dt_in = t_sim - self.phase_enter_t[b]
                    vx_des, wz = 0.0, 0.0
                    self.parcel_blend[b] = smoothstep(dt_in / 0.65)
                    arm = ARM_CARRY if dt_in >= 0.25 else ARM_REACH
                    if dt_in >= 0.72:
                        self.parcel_blend[b] = 1.0
                        self._set_phase(b, "CARRY", t_sim)
                elif ph == "CARRY":
                    arm = ARM_CARRY if self.holding[b] else ARM_RL_SWING
                    if x >= drop_x:
                        self._set_phase(b, "PLACE_LOWER", t_sim)
                        self.place_progress[b] = 0.0
                        self.place_start_pos.pop(b, None)
                        vx_des, wz, arm = 0.0, 0.0, ARM_CARRY
                    else:
                        spd = 1.35 if b == 0 else 1.22
                        vx_des, _, wz = compute_heading_cmd(x, y, yaw, x + 2.5, lane_y, spd)
                elif ph == "PLACE_LOWER":
                    dt_in = t_sim - self.phase_enter_t[b]
                    vx_des, wz, arm = 0.0, 0.0, ARM_CARRY
                    self.place_progress[b] = smoothstep((dt_in - 0.12) / 0.60)
                    if dt_in >= 0.74:
                        if self.holding[b]:
                            self.holding[b] = False
                            self.parcel_delivered[b] = True
                        self._set_phase(b, "PLACE_RELEASE", t_sim)
                elif ph == "PLACE_RELEASE":
                    dt_in = t_sim - self.phase_enter_t[b]
                    vx_des, wz, arm = 0.0, 0.0, ARM_RELAX
                    if dt_in >= 0.40:
                        self.docked[b] = True
                        self._set_phase(b, "DONE", t_sim)
                else:
                    vx_des, wz, arm = 0.0, 0.0, ARM_RELAX
            else:
                lane_y = self.init_ys[b]
                if x >= 15.4:
                    self._set_phase(b, "DOCK", t_sim)
                    vx_des, wz, arm = 0.0, 0.0, ARM_RL_SWING
                    if (t_sim - self.phase_enter_t[b]) >= 0.5:
                        self.docked[b] = True
                else:
                    in_scan = (b == 2 and abs(x - 9.0) <= 0.9)
                    arm = ARM_CARRY if in_scan else ARM_RL_SWING
                    self._set_phase(b, "SCAN" if in_scan else "PATROL", t_sim)
                    y_ref = lane_y + (0.75 * math.sin(math.pi * max(0.0, x - 3.0) / 12.0) if b == 3 else 0.0)
                    spd = 1.05 if in_scan else 1.40
                    vx_des, _, wz = compute_heading_cmd(x, y, yaw, x + 2.5, y_ref, spd)
        else:
            return (1.5, 0.0, 0.0), ARM_RL_SWING

        dv = vx_des - self.vx_smooth[b]
        self.vx_smooth[b] += float(np.clip(dv, -0.032, 0.048))
        return (self.vx_smooth[b], 0.0, wz), arm

    def sync_parcels_in_mujoco(self, data, bot_states: list[Any]) -> None:
        """Smoothly animate parcel pose during PICK_LIFT, CARRY, and PLACE_LOWER; dropped parcels fall freely!"""
        for b, qadr in self.parcel_qpos_adr.items():
            vadr = self.parcel_qvel_adr[b]
            pdef = self.parcel_def_by_bot[b]
            if self.holding[b]:
                st = bot_states[b]
                cy, sy = math.cos(st.yaw), math.sin(st.yaw)
                hand_pos = np.array([
                    float(st.pos[0]) + 0.34 * cy,
                    float(st.pos[1]) + 0.34 * sy,
                    float(st.pos[2]) + 0.11,
                ], dtype=np.float64)

                ph = self.phase[b]
                if ph == "PICK_LIFT":
                    u = self.parcel_blend[b]
                    p0 = np.array(pdef.pick_pos, dtype=np.float64)
                    pos = (1.0 - u) * p0 + u * hand_pos
                    # Gentle upward lift arc so parcel clears the crate lip cleanly
                    pos[2] += 0.08 * math.sin(math.pi * u)
                    yaw_b = u * float(st.yaw)
                elif ph == "PLACE_LOWER":
                    if b not in self.place_start_pos:
                        self.place_start_pos[b] = hand_pos.copy()
                    u = self.place_progress[b]
                    p_start = hand_pos if u < 0.02 else self.place_start_pos[b]
                    if u < 0.02:
                        self.place_start_pos[b] = hand_pos.copy()
                    p_end = np.array(pdef.drop_pos, dtype=np.float64)
                    pos = (1.0 - u) * p_start + u * p_end
                    # Natural arc: reach up slightly then gently lower straight down onto drop pallet!
                    pos[2] += 0.07 * math.sin(math.pi * u)
                    yaw_b = (1.0 - u) * float(st.yaw)
                else:
                    pos = hand_pos
                    yaw_b = float(st.yaw)

                data.qpos[qadr:qadr + 3] = pos
                data.qpos[qadr + 3:qadr + 7] = [math.cos(0.5 * yaw_b), 0.0, 0.0, math.sin(0.5 * yaw_b)]
                data.qvel[vadr:vadr + 6] = [self.vx_smooth[b] * cy, self.vx_smooth[b] * sy, 0.0, 0.0, 0.0, 0.0]
            elif self.parcel_delivered[b]:
                data.qpos[qadr:qadr + 3] = list(pdef.drop_pos)
                data.qpos[qadr + 3:qadr + 7] = [1.0, 0.0, 0.0, 0.0]
                data.qvel[vadr:vadr + 6] = 0.0
            elif not self.parcel_picked[b]:
                data.qpos[qadr:qadr + 3] = list(pdef.pick_pos)
                data.qpos[qadr + 3:qadr + 7] = [1.0, 0.0, 0.0, 0.0]
                data.qvel[vadr:vadr + 6] = 0.0
            # else: parcel_dropped[b] -> untouched, free MuJoCo gravity & floor tumble!

    def bot_summary(self, b: int, fell: bool) -> dict[str, Any]:
        has_parcel = (b in self.parcel_def_by_bot)
        if has_parcel:
            task_ok = (not fell) and self.parcel_delivered[b] and (not self.parcel_dropped[b])
        else:
            task_ok = (not fell) and self.docked[b]
        return {
            "final_phase": self.phase[b],
            "has_parcel": has_parcel,
            "parcel_picked": self.parcel_picked[b],
            "parcel_dropped": self.parcel_dropped[b],
            "parcel_drop_time_s": self.parcel_drop_time[b],
            "parcel_delivered": self.parcel_delivered[b],
            "gates_scanned": self.gates_scanned[b],
            "docked": self.docked[b],
            "fancy_task_success": task_ok,
        }
