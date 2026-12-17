"""Official Unitree G1 29-DOF Running MuJoCo Humanoid (Native MJLab ONNX Policy).

Uses Unitree's official `g1_29dof.xml` 3D STL CAD meshes and `mjlab_g1_29dof_run.onnx`
(trained natively in MuJoCo via `unitree_rl_mjlab`, `lin_vel_x` up to 2.0 m/s, full 29-DOF
learned whole-body locomotion including natural pumping arms and waist rotation).

Key properties:
- Real ~1.5 m/s running (~24-30 m in 16-20 s), enabling wall-free standard 3GPP TR 38.901
  multi-cell Inter-Site Distance (ISD = 14-20 m) experiments!
- Pure Zero-Order Hold (ZOH) on all 29 target joint angles (NO artificial TTL torque decay!).
- Clean dark-blue reflective MuJoCo studio aesthetic matching reference video.
"""

from __future__ import annotations

import math
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path

try:
    import mujoco
except ImportError:  # Orin edge-controller host only needs onnxruntime + numpy
    mujoco = None  # type: ignore[assignment]
import numpy as np
try:
    import onnxruntime as ort
except ImportError:
    ort = None  # type: ignore[assignment]

ASSETS_DIR = Path(__file__).resolve().parent / "assets"
G1_XML = ASSETS_DIR / "unitree_rl_gym/resources/robots/g1_description/g1_29dof.xml"
G1_MESH_DIR = G1_XML.parent / "meshes"
G1_RUN_ONNX = ASSETS_DIR / "running_policies/mjlab_g1_29dof_run.onnx"
G1_RUN_NPZ = ASSETS_DIR / "running_policies/mjlab_g1_29dof_run_np.npz"

NUM_TOTAL_DOF = 29
QPOS_PER_BOT = 7 + NUM_TOTAL_DOF  # 36
QVEL_PER_BOT = 6 + NUM_TOTAL_DOF  # 35
SIM_DT = 0.002
CTRL_DECIMATION = 10  # 50 Hz
GAIT_PERIOD = 0.6

# Exact PD gains, action scale, and default joint pose from mjlab_g1_29dof_run.onnx metadata
KPS = np.array([
    40.179, 99.098, 40.179, 99.098, 28.501, 28.501,
    40.179, 99.098, 40.179, 99.098, 28.501, 28.501,
    40.179, 28.501, 28.501,
    14.251, 14.251, 14.251, 14.251, 14.251, 16.778, 16.778,
    14.251, 14.251, 14.251, 14.251, 14.251, 16.778, 16.778,
], dtype=np.float64)

KDS = np.array([
    2.558, 6.309, 2.558, 6.309, 1.814, 1.814,
    2.558, 6.309, 2.558, 6.309, 1.814, 1.814,
    2.558, 1.814, 1.814,
    0.907, 0.907, 0.907, 0.907, 0.907, 1.068, 1.068,
    0.907, 0.907, 0.907, 0.907, 0.907, 1.068, 1.068,
], dtype=np.float64)

ACTION_SCALE = np.array([
    0.548, 0.351, 0.548, 0.351, 0.439, 0.439,
    0.548, 0.351, 0.548, 0.351, 0.439, 0.439,
    0.548, 0.439, 0.439,
    0.439, 0.439, 0.439, 0.439, 0.439, 0.075, 0.075,
    0.439, 0.439, 0.439, 0.439, 0.439, 0.075, 0.075,
], dtype=np.float64)

DEFAULT_ANGLES = np.array([
    -0.1, 0.0, 0.0, 0.3, -0.2, 0.0,
    -0.1, 0.0, 0.0, 0.3, -0.2, 0.0,
    0.0, 0.0, 0.0,
    0.35, 0.18, 0.0, 0.87, 0.0, 0.0, 0.0,
    0.35, -0.18, 0.0, 0.87, 0.0, 0.0, 0.0,
], dtype=np.float64)


def quat_to_pitch_roll_yaw(q: np.ndarray) -> tuple[float, float, float]:
    w, x, y, z = float(q[0]), float(q[1]), float(q[2]), float(q[3])
    sinr = 2.0 * (w * x + y * z)
    cosr = 1.0 - 2.0 * (x * x + y * y)
    roll = math.atan2(sinr, cosr)
    sinp = max(-1.0, min(1.0, 2.0 * (w * y - z * x)))
    pitch = math.asin(sinp)
    siny = 2.0 * (w * z + x * y)
    cosy = 1.0 - 2.0 * (y * y + z * z)
    yaw = math.atan2(siny, cosy)
    return pitch, roll, yaw


def yaw_to_quat(yaw_rad: float) -> str:
    return f"{math.cos(0.5 * yaw_rad):.6f} 0 0 {math.sin(0.5 * yaw_rad):.6f}"


def get_projected_gravity(quat: np.ndarray) -> np.ndarray:
    w, x, y, z = float(quat[0]), float(quat[1]), float(quat[2]), float(quat[3])
    return np.array([
        2.0 * (-z * x + w * y),
        -2.0 * (z * y + w * x),
        1.0 - 2.0 * (w * w + z * z),
    ], dtype=np.float32)


class UnitreeG1RunningPolicy:
    """29-DOF full-body Unitree G1 running policy (native MuJoCo MJLab ONNX, <0.15 ms/step)."""

    def __init__(self, onnx_path: Path = G1_RUN_ONNX) -> None:
        self.sess = None
        self.np_weights = None
        npz_path = onnx_path.with_name(onnx_path.stem + "_np.npz")
        if ort is not None and onnx_path.exists():
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 1
            opts.inter_op_num_threads = 1
            self.sess = ort.InferenceSession(str(onnx_path), sess_options=opts, providers=["CPUExecutionProvider"])
            self.inp_name = self.sess.get_inputs()[0].name
        elif npz_path.exists():
            w = np.load(npz_path)
            self.np_weights = {k: w[k].astype(np.float32) for k in w.files}
        else:
            raise FileNotFoundError(f"Neither ONNX ({onnx_path}) nor NumPy weights ({npz_path}) usable")
        self.last_action = np.zeros(NUM_TOTAL_DOF, dtype=np.float32)

    def reset(self) -> None:
        self.last_action[:] = 0.0

    def step(
        self,
        omega: np.ndarray,
        quat: np.ndarray,
        qj: np.ndarray,
        dqj: np.ndarray,
        t_sim: float,
        cmd_vel: tuple[float, float, float] = (2.0, 0.0, 0.0),
    ) -> np.ndarray:
        """Compute full 29-DOF target joint angles from robot state and velocity command."""
        ph = 2.0 * math.pi * ((t_sim % GAIT_PERIOD) / GAIT_PERIOD)
        obs = np.concatenate([
            np.asarray(omega, dtype=np.float32),
            get_projected_gravity(quat),
            np.asarray(cmd_vel, dtype=np.float32),
            np.array([math.sin(ph), math.cos(ph)], dtype=np.float32),
            (np.asarray(qj, dtype=np.float64) - DEFAULT_ANGLES).astype(np.float32),
            np.asarray(dqj, dtype=np.float32),
            self.last_action,
        ])
        if self.sess is not None:
            act = self.sess.run(None, {self.inp_name: obs[None, :]})[0][0]
        else:
            w = self.np_weights
            x = (obs - w["mean"]) / w["std"]
            x = np.where(x > 0.0, x, np.expm1(x)) if False else x  # normalizer output
            for wk, bk in (("w0", "b0"), ("w2", "b2"), ("w4", "b4")):
                x = x @ w[wk] + w[bk]
                x = np.where(x > 0.0, x, np.expm1(x))
            act = x @ w["w6"] + w["b6"]
        self.last_action = act.astype(np.float32)
        return DEFAULT_ANGLES + act.astype(np.float64) * ACTION_SCALE


def build_multi_g1_xml(
    spawns: list[tuple[float, float, float, str]],
    floor_size: tuple[float, float] = (80.0, 40.0),
    lane_rails: list[tuple[float, float, float, float]] | None = None,
    cell_boundaries: list[tuple[float, float, float, float]] | None = None,
    hex_cells: list[tuple[float, float, float]] | None = None,
    factory_structures: list[dict] | None = None,
) -> str:
    """Build clean dark-blue reflective MuJoCo studio scene with N 29-DOF Unitree G1 runners."""
    src_root = ET.parse(G1_XML).getroot()
    src_asset = src_root.find("asset")
    src_world = src_root.find("worldbody")
    src_act = src_root.find("actuator")

    mesh_lines = []
    for elem in src_asset.findall("mesh"):
        name = elem.attrib["name"]
        fname = elem.attrib["file"]
        abs_file = str((G1_MESH_DIR / fname).resolve())
        mesh_lines.append(f'    <mesh name="{name}" file="{abs_file}"/>')

    pelvis_tpl = src_world.find("body")
    act_elems = list(src_act.findall("motor"))

    bot_bodies_xml = []
    bot_acts_xml = []

    for idx, (x0, y0, yaw0, _) in enumerate(spawns):
        prefix = f"g1_{idx}_"
        body = ET.fromstring(ET.tostring(pelvis_tpl, encoding="unicode"))
        body.attrib["pos"] = f"{x0:.3f} {y0:.3f} 0.793"
        body.attrib["quat"] = yaw_to_quat(yaw0)

        torso_el = None
        for el in body.iter():
            for attr in ("name", "joint"):
                if attr in el.attrib:
                    el.attrib[attr] = prefix + el.attrib[attr]
            if el.tag == "body" and el.attrib.get("name") == prefix + "torso_link":
                torso_el = el
            if el.tag == "geom":
                mesh_name = el.attrib.get("mesh", "")
                if mesh_name in ("head_link", "logo_link"):
                    el.attrib["rgba"] = "0.14 0.15 0.17 1"
                elif el.attrib.get("rgba") == "0.7 0.7 0.7 1":
                    el.attrib["rgba"] = "0.84 0.86 0.89 1"
                elif el.attrib.get("rgba") == "0.2 0.2 0.2 1":
                    el.attrib["rgba"] = "0.15 0.16 0.18 1"
        if torso_el is not None:
            cam_el = ET.SubElement(torso_el, "camera")
            cam_el.attrib["name"] = prefix + "head_rgb_cam"
            cam_el.attrib["pos"] = "0.10 0.0 0.42"
            cam_el.attrib["xyaxes"] = "0 -1 0 0.14 0 0.99"
            cam_el.attrib["fovy"] = "62"

        bot_bodies_xml.append(ET.tostring(body, encoding="unicode"))

        for m_el in act_elems:
            mc = ET.fromstring(ET.tostring(m_el, encoding="unicode"))
            mc.attrib["name"] = prefix + mc.attrib["name"]
            mc.attrib["joint"] = prefix + mc.attrib["joint"]
            bot_acts_xml.append("    " + ET.tostring(mc, encoding="unicode"))

    rails_xml = []
    for ri, (rx, ry, sx, sy) in enumerate(lane_rails or []):
        rails_xml.append(
            f'    <geom name="rail_{ri}" type="box" pos="{rx:.3f} {ry:.3f} 0.055" '
            f'size="{sx:.3f} {sy:.3f} 0.025" rgba="0.96 0.62 0.12 1" contype="0" conaffinity="0"/>'
        )
        rails_xml.append(
            f'    <geom name="rail_pa_{ri}" type="box" pos="{rx - sx + 0.04:.3f} {ry:.3f} 0.02" '
            f'size="0.03 0.03 0.02" rgba="0.55 0.58 0.62 1" contype="0" conaffinity="0"/>'
        )
        rails_xml.append(
            f'    <geom name="rail_pb_{ri}" type="box" pos="{rx + sx - 0.04:.3f} {ry:.3f} 0.02" '
            f'size="0.03 0.03 0.02" rgba="0.55 0.58 0.62 1" contype="0" conaffinity="0"/>'
        )

    for bi, (bx, by, sx, sy) in enumerate(cell_boundaries or []):
        rails_xml.append(
            f'    <geom name="cell_bnd_{bi}" type="box" pos="{bx:.3f} {by:.3f} 0.002" '
            f'size="{sx:.3f} {sy:.3f} 0.002" rgba="0.28 0.88 1.00 0.88" contype="0" conaffinity="0"/>'
        )

    # True 3GPP regular pointy-top hexagonal cell boundaries + minimalist center gNB beacon
    seen_edges: set[tuple[int, int, int]] = set()
    hex_edge_idx = 0
    for hi, (gx, gy, isd) in enumerate(hex_cells or []):
        # Sleek minimalist micro-gNB marker at exact cell center (non-colliding)
        rails_xml.append(
            f'    <geom name="gnb_pad_{hi}" type="cylinder" pos="{gx:.3f} {gy:.3f} 0.008" '
            f'size="0.18 0.008" rgba="0.16 0.22 0.30 0.95" contype="0" conaffinity="0"/>'
        )
        rails_xml.append(
            f'    <geom name="gnb_ring_{hi}" type="cylinder" pos="{gx:.3f} {gy:.3f} 0.004" '
            f'size="0.24 0.004" rgba="0.28 0.88 1.00 0.75" contype="0" conaffinity="0"/>'
        )
        rails_xml.append(
            f'    <geom name="gnb_mast_{hi}" type="cylinder" pos="{gx:.3f} {gy:.3f} 0.19" '
            f'size="0.022 0.18" rgba="0.72 0.78 0.85 0.95" contype="0" conaffinity="0"/>'
        )
        rails_xml.append(
            f'    <geom name="gnb_tip_{hi}" type="sphere" pos="{gx:.3f} {gy:.3f} 0.39" '
            f'size="0.055" rgba="0.30 0.92 1.00 1.0" contype="0" conaffinity="0"/>'
        )
        R = isd / math.sqrt(3.0)
        # Pointy-top vertices at 30, 90, 150, 210, 270, 330 deg -> vertical edges at gx +- isd/2
        verts = [
            (gx + R * math.cos(math.radians(30.0 + 60.0 * k)),
             gy + R * math.sin(math.radians(30.0 + 60.0 * k)))
            for k in range(6)
        ]
        for k in range(6):
            x1, y1 = verts[k]
            x2, y2 = verts[(k + 1) % 6]
            mx, my = 0.5 * (x1 + x2), 0.5 * (y1 + y2)
            dx, dy = x2 - x1, y2 - y1
            half_len = 0.5 * math.hypot(dx, dy) + 0.025
            ang_rad = math.atan2(dy, dx)
            ang_deg = math.degrees(ang_rad)
            key = (int(round(mx * 10)), int(round(my * 10)), int(round(ang_deg % 180)))
            if key in seen_edges:
                continue
            seen_edges.add(key)
            rails_xml.append(
                f'    <geom name="hex_edge_{hex_edge_idx}" type="box" pos="{mx:.3f} {my:.3f} 0.002" '
                f'euler="0 0 {ang_rad:.5f}" size="{half_len:.3f} 0.045 0.002" '
                f'rgba="0.28 0.88 1.00 0.88" contype="0" conaffinity="0"/>'
            )
            hex_edge_idx += 1

    # 1:1 Synchronized Sionna RT 3D Smart Factory structures (concrete walls, metal racks, glass partitions)
    for fi, st_box in enumerate(factory_structures or []):
        px, py, pz = st_box["pos"]
        sx, sy, sz = st_box["size"]
        rgba = st_box["rgba"]
        rails_xml.append(
            f'    <geom name="fac_{fi}_{st_box["name"]}" type="box" pos="{px:.3f} {py:.3f} {pz:.3f}" '
            f'size="{sx:.3f} {sy:.3f} {sz:.3f}" rgba="{rgba}" contype="0" conaffinity="0"/>'
        )
        # Subtle cyan industrial trim strip along top of metal racks for studio depth readability
        if st_box.get("material") == "metal" and sz <= 2.2:
            rails_xml.append(
                f'    <geom name="fac_trim_{fi}" type="box" pos="{px:.3f} {py:.3f} {pz + sz + 0.015:.3f}" '
                f'size="{sx:.3f} {sy:.3f} 0.015" rgba="0.24 0.65 0.82 0.70" contype="0" conaffinity="0"/>'
            )

    return f"""<mujoco model="unitree_g1_29dof_running_5g">
  <compiler angle="radian"/>
  <option timestep="{SIM_DT}" gravity="0 0 -9.81"/>
  <default>
    <joint damping="0.001" armature="0.01" frictionloss="0.1"/>
  </default>

  <visual>
    <headlight diffuse="0.65 0.65 0.65" ambient="0.18 0.20 0.24" specular="0.90 0.90 0.90"/>
    <rgba haze="0.15 0.25 0.35 1"/>
    <global offwidth="1280" offheight="720"/>
  </visual>

  <asset>
    <texture type="skybox" builtin="gradient" rgb1="0.15 0.25 0.35" rgb2="0.09 0.16 0.24" width="512" height="512"/>
    <texture type="2d" name="groundplane" builtin="checker" mark="edge"
             rgb1="0.20 0.30 0.40" rgb2="0.10 0.20 0.30" markrgb="0.32 0.42 0.52" width="300" height="300"/>
    <material name="groundplane" texture="groundplane" texuniform="true" texrepeat="5 5" reflectance="0.22"/>
{chr(10).join(mesh_lines)}
  </asset>

  <worldbody>
    <light pos="2 -3 5" dir="-0.2 0.3 -1" diffuse="0.80 0.82 0.86" specular="0.6 0.6 0.6" directional="true"/>
    <light pos="-3 3 4" dir="0.3 -0.3 -1" diffuse="0.35 0.38 0.44" directional="true"/>
    <geom name="floor" type="plane" size="{floor_size[0]:.1f} {floor_size[1]:.1f} 0.05" material="groundplane"/>
{chr(10).join(rails_xml)}
{chr(10).join(bot_bodies_xml)}
  </worldbody>

  <actuator>
{chr(10).join(bot_acts_xml)}
  </actuator>
</mujoco>
"""


@dataclass
class G1State:
    t_sim: float
    pos: np.ndarray     # (3,)
    quat: np.ndarray    # (4,)
    omega: np.ndarray   # (3,)
    qj: np.ndarray      # (29,)
    dqj: np.ndarray     # (29,)
    pitch: float
    roll: float
    yaw: float


def extract_g1_state(data: mujoco.MjData, idx: int) -> G1State:
    qpos_off = idx * QPOS_PER_BOT
    qvel_off = idx * QVEL_PER_BOT
    pos = data.qpos[qpos_off : qpos_off + 3].copy()
    quat = data.qpos[qpos_off + 3 : qpos_off + 7].copy()
    omega = data.qvel[qvel_off + 3 : qvel_off + 6].copy()
    qj = data.qpos[qpos_off + 7 : qpos_off + 7 + NUM_TOTAL_DOF].copy()
    dqj = data.qvel[qvel_off + 6 : qvel_off + 6 + NUM_TOTAL_DOF].copy()
    pitch, roll, yaw = quat_to_pitch_roll_yaw(quat)
    return G1State(float(data.time), pos, quat, omega, qj, dqj, pitch, roll, yaw)


def apply_g1_pd_zoh(data: mujoco.MjData, idx: int, target_dof_pos: np.ndarray) -> None:
    """Pure Zero-Order Hold 29-DOF joint PD servo (NO artificial TTL!)."""
    qpos_off = idx * QPOS_PER_BOT
    qvel_off = idx * QVEL_PER_BOT
    qj = data.qpos[qpos_off + 7 : qpos_off + 7 + NUM_TOTAL_DOF]
    dqj = data.qvel[qvel_off + 6 : qvel_off + 6 + NUM_TOTAL_DOF]
    tau = (target_dof_pos - qj) * KPS - dqj * KDS
    act_off = idx * NUM_TOTAL_DOF
    data.ctrl[act_off : act_off + NUM_TOTAL_DOF] = tau


def init_g1_poses(model: mujoco.MjModel, data: mujoco.MjData, num_bots: int) -> None:
    for idx in range(num_bots):
        qpos_off = idx * QPOS_PER_BOT
        data.qpos[qpos_off + 7 : qpos_off + 7 + NUM_TOTAL_DOF] = DEFAULT_ANGLES
    mujoco.mj_forward(model, data)


def is_g1_fallen(st: G1State) -> bool:
    return (float(st.pos[2]) < 0.48) or (abs(st.pitch) > math.radians(48.0)) or (abs(st.roll) > math.radians(48.0))


def run_offline_verification() -> None:
    """Verify 29-DOF running Unitree G1 under PURE ZOH across 5G delay/loss/blackout."""
    xml = build_multi_g1_xml(spawns=[(0.0, 0.0, 0.0, "")])
    scenarios = [
        ("ideal_0ms",       0.000, 0.00, 0.0, 0.0),
        ("healthy_5g_25ms", 0.025, 0.00, 0.0, 0.0),
        ("healthy_5g_45ms", 0.045, 0.00, 0.0, 0.0),
        ("degraded_120ms",  0.120, 0.00, 0.0, 0.0),
        ("blackout_0.35s",  0.025, 0.00, 4.0, 4.35),
    ]
    print(f"{'Scenario (29-DOF Run)':22s} | {'Fall?':6s} | {'Fall_t(s)':9s} | {'Dist_X(m)':9s} | {'AvgV':6s} | {'MaxTilt':8s}")
    print("-" * 76)
    for name, rtt_s, loss_p, bo_s, bo_e in scenarios:
        model = mujoco.MjModel.from_xml_string(xml)
        data = mujoco.MjData(model)
        init_g1_poses(model, data, 1)
        policy = UnitreeG1RunningPolicy()
        rng = np.random.default_rng(7)
        queue: list[tuple[float, np.ndarray]] = []
        target_q = DEFAULT_ANGLES.copy()
        fall_t = None
        max_tilt = 0.0
        for _ in range(int(10.0 / (SIM_DT * CTRL_DECIMATION))):
            t_now = data.time
            st = extract_g1_state(data, 0)
            in_bo = (bo_s > 0 and bo_s <= t_now <= bo_e)
            if (not in_bo) and (rng.random() >= loss_p):
                act_q = policy.step(st.omega, st.quat, st.qj, st.dqj, t_now, (2.0, 0.0, 0.0))
                queue.append((t_now + rtt_s, act_q))
            while queue and queue[0][0] <= t_now + 1e-9:
                _, target_q = queue.pop(0)
            for _ in range(CTRL_DECIMATION):
                apply_g1_pd_zoh(data, 0, target_q)
                mujoco.mj_step(model, data)
            st_a = extract_g1_state(data, 0)
            max_tilt = max(max_tilt, math.degrees(max(abs(st_a.pitch), abs(st_a.roll))))
            if fall_t is None and is_g1_fallen(st_a):
                fall_t = st_a.t_sim
        dx = float(extract_g1_state(data, 0).pos[0])
        print(f"{name:22s} | {str(fall_t is not None):6s} | {str(round(fall_t,2) if fall_t else '-'):9s} | {dx:9.2f} | {dx/10.0:5.2f} | {max_tilt:7.1f}°")


if __name__ == "__main__":
    run_offline_verification()
