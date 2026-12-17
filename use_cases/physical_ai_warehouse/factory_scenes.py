#!/usr/bin/env python3
"""Single-Source-of-Truth 3D Indoor Smart Factory Scenes for Sionna RT + MuJoCo 1:1 Sync.

Every 3D architectural obstacle (concrete bay walls, steel structural columns, metal warehouse
racks, glass partitions) is defined once with exact Mitsuba/MuJoCo half-extents (sx, sy, sz)
and ITU-R P.2040 radio materials (`concrete`, `metal`, `glass`).

Also provides `SionnaRTRadioMap`, a pure-NumPy bilinear interpolator (<20 us/lookup) that
loads baked Sionna RT 3D ray-traced path-gain fields (.npz) inside the Live-5G loop with
ZERO GPU contention against `ocudu-gpu-channel`.
"""

from __future__ import annotations

import json
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np


SIONNA_MAPS_DIR = Path(__file__).resolve().parent / "sionna_maps"


@dataclass(frozen=True)
class Box3D:
    """Axis-aligned 3D box with exact Mitsuba cube & MuJoCo box half-extents."""
    name: str
    cx: float
    cy: float
    cz: float
    sx: float  # half-size X (m)
    sy: float  # half-size Y (m)
    sz: float  # half-size Z (m)
    material: str  # "concrete" | "metal" | "glass"
    render_in_mujoco: bool = True  # False for floor/ceiling/far perimeter walls


# Material appearance for MuJoCo studio visualization (RGBA)
MUJOCO_MAT_RGBA: dict[str, str] = {
    "concrete": "0.26 0.30 0.36 0.88",
    "metal":    "0.42 0.48 0.56 0.92",
    "glass":    "0.30 0.72 0.88 0.32",
}

# ITU-R P.2040 material thickness (m) for Sionna RT `itu-radio-material`
ITU_THICKNESS_M: dict[str, float] = {
    "concrete": 0.25,
    "metal":    0.10,
    "glass":    0.02,
}


def build_factory_scene(family: str) -> dict[str, Any]:
    """Return complete 3D factory geometry, gNB positions, radio-map bounds, and calibration
    for one of the three scaled Physical AI scenarios:
      - 's1_interference': 6-Cell 2-Tier Smart Factory Hall (ISD=18 m)
      - 's2_handover':     6-Cell 76 m Factory Logistics Corridor (ISD=12 m)
      - 's3_association':  4-Hex Interconnected Factory Cluster (ISD=18 m)
    """
    boxes: list[Box3D] = []

    if family == "s1_interference":
        gnbs = [
            ( 0.0,   0.0, 3.2, "gnb0"),  # Central Hall Serving Cell
            (18.0,   0.0, 3.2, "gnb1"),  # Near Tier-1 Interferer #1 (open central hall!)
            ( 9.0,  16.0, 3.2, "gnb2"),  # Near Tier-1 Interferer #2 (glass/pillar mezzanine!)
            (42.0,  16.0, 3.2, "gnb3"),  # Far Tier-2 East Hall (behind concrete bay wall!)
            (-36.0, 22.0, 3.2, "gnb4"),  # Far Tier-2 NW Hall (behind concrete bay wall!)
            (18.0, -40.0, 3.2, "gnb5"),  # Far Tier-2 South Hall (behind concrete bay wall!)
        ]
        # Floor & 6m Factory Ceiling (for realistic Sionna RT floor/ceiling bounces)
        boxes.append(Box3D("floor",   4.0, -6.0, -0.15, 62.0, 56.0, 0.15, "concrete", False))
        boxes.append(Box3D("ceiling", 4.0, -6.0,  6.15, 62.0, 56.0, 0.15, "concrete", False))

        # Central assembly aisle (y in [-2.6, +2.6] completely clear for H0 running along y=0!)
        # Flanking heavy metal assembly racks & steel columns along the aisle (real multipath!)
        for rx in (-6.0, 4.5, 13.5, 24.0):
            boxes.append(Box3D(f"rack_n_{rx:+.1f}", rx,  4.2, 1.5, 2.2, 0.65, 1.5, "metal", True))
            boxes.append(Box3D(f"rack_s_{rx:+.1f}", rx, -4.2, 1.5, 2.2, 0.65, 1.5, "metal", True))
        # Structural steel I-beam columns (create localized multipath shadows!)
        for px, py in [(6.0, 7.5), (12.0, 7.5), (0.0, 8.5), (18.0, 8.5), (6.0, -9.0), (14.0, -9.0)]:
            boxes.append(Box3D(f"col_{px:+.0f}_{py:+.0f}", px, py, 3.0, 0.40, 0.40, 3.0, "metal", True))
        # Glass partition framing north mezzanine (partially transparent to gNB2!)
        boxes.append(Box3D("glass_north_w",  2.0, 10.5, 1.6, 3.2, 0.08, 1.6, "glass", True))
        boxes.append(Box3D("glass_north_e", 16.0, 10.5, 1.6, 3.2, 0.08, 1.6, "glass", True))

        # Concrete fire-rated bay walls separating Far Tier-2 Halls (gNB3, gNB4, gNB5)
        # -> Naturally attenuate far Tier-2 interferers by 25-45 dB for Sionna RT pruning!
        boxes.append(Box3D("wall_east_bay",   29.0,  10.0, 3.0, 0.25, 24.0, 3.0, "concrete", True))
        boxes.append(Box3D("wall_east_rack",  31.5,  14.0, 2.0, 0.80, 12.0, 2.0, "metal",    True))
        boxes.append(Box3D("wall_west_bay",  -16.0,  14.0, 3.0, 0.25, 24.0, 3.0, "concrete", True))
        boxes.append(Box3D("wall_west_rack", -18.5,  16.0, 2.0, 0.80, 12.0, 2.0, "metal",    True))
        boxes.append(Box3D("wall_south_bay",  14.0, -20.0, 3.0, 28.0, 0.25, 3.0, "concrete", True))
        boxes.append(Box3D("wall_south_rack", 16.0, -23.0, 2.0, 14.0, 0.80, 2.0, "metal",    True))

        return {
            "family": family,
            "gnbs": gnbs,
            "boxes": boxes,
            "rm_center": [4.0, -6.0, 1.3],
            "rm_size": [116.0, 104.0],
            "rm_cell_size": [1.0, 1.0],
            # Calibrate Sionna RT 3.5 GHz path loss (~48 dB @ 2m, ~66 dB @ 12m, ~105 dB NLoS)
            # to ocudu-gpu-channel broker scalar path_loss_db range [2, 50] dB:
            "ref_gain_offset_db": 47.0,
            "serving_gain_boost_db": 0.0,
        }

    if family == "s2_handover":
        isd = 12.0
        gnbs = [(i * isd, 0.0, 3.2, f"gnb{i}") for i in range(6)]
        # 84m x 24m x 5.5m Industrial Logistics Corridor
        boxes.append(Box3D("floor",      30.0,  0.0, -0.15, 46.0, 14.0, 0.15, "concrete", False))
        boxes.append(Box3D("ceiling",    30.0,  0.0,  5.65, 46.0, 14.0, 0.15, "concrete", False))
        boxes.append(Box3D("wall_north", 30.0,  9.5,  2.75, 46.0, 0.25, 2.75, "concrete", False))
        boxes.append(Box3D("wall_south", 30.0, -9.5,  2.75, 46.0, 0.25, 2.75, "concrete", False))

        # Corridor central running lane (y in [-2.8, +2.8]) is 100% unobstructed!
        # Between adjacent cells (x = 6, 18, 30, 42, 54 m): concrete bay portal bulkheads
        # with a 5.6 m wide central robot doorway (y in [-2.8, +2.8]) + metal racks inside each bay!
        for b_idx, bx in enumerate([6.0, 18.0, 30.0, 42.0, 54.0]):
            boxes.append(Box3D(f"bulkhead_n_{b_idx}", bx,  6.2, 2.75, 0.28, 3.1, 2.75, "concrete", True))
            boxes.append(Box3D(f"bulkhead_s_{b_idx}", bx, -6.2, 2.75, 0.28, 3.1, 2.75, "concrete", True))
            # Overhead concrete lintel beam above the doorway (z in [3.5, 5.5] -> blocks high-angle multi-hop rays!)
            boxes.append(Box3D(f"lintel_{b_idx}",     bx,  0.0, 4.50, 0.30, 3.0, 1.00, "concrete", False))

        # Metal logistics storage racks flanking each of the 6 cells (y = ±5.0 m)
        for ci in range(6):
            gx = ci * isd
            boxes.append(Box3D(f"bay{ci}_rack_n", gx,  4.8, 1.5, 3.2, 0.70, 1.5, "metal", True))
            boxes.append(Box3D(f"bay{ci}_rack_s", gx, -4.8, 1.5, 3.2, 0.70, 1.5, "metal", True))

        return {
            "family": family,
            "gnbs": gnbs,
            "boxes": boxes,
            "rm_center": [30.0, 0.0, 1.3],
            "rm_size": [84.0, 20.0],
            "rm_cell_size": [0.5, 0.5],
            "ref_gain_offset_db": 41.0,
            "serving_gain_boost_db": 0.0,
        }

    if family == "s3_association":
        h_y = 18.0 * math.sqrt(3.0) / 2.0  # 15.5885 m exact 3GPP hex row spacing
        gnbs = [
            ( 0.0,  0.0, 3.2, "gnb0"),  # Hub Bay
            (18.0,  0.0, 3.2, "gnb1"),  # Hotspot Packaging Bay (UE4,5,6)
            ( 9.0,  h_y, 3.2, "gnb2"),  # North Assembly Bay (CRE Offload Target)
            ( 9.0, -h_y, 3.2, "gnb3"),  # South Logistics Bay
        ]
        # 52m x 56m x 6m Smart Factory Cluster
        boxes.append(Box3D("floor",   9.0, 0.0, -0.15, 28.0, 30.0, 0.15, "concrete", False))
        boxes.append(Box3D("ceiling", 9.0, 0.0,  6.15, 28.0, 30.0, 0.15, "concrete", False))

        # Robot lanes to keep 100% clear:
        #   H0: y = 0.0  (x in [-7, +11])
        #   H1: y = +7.6 (x in [+8, +23])
        #   H2: y = +15.6 (x in [+1, +19])
        #   H3: y = -15.6 (x in [+1, +19])
        # Concrete + metal bay partitions placed cleanly between the lanes!
        # 1) Hub (gNB0) vs Hotspot (gNB1) partial divider around x = 11.5 m (south & north of H0's end)
        boxes.append(Box3D("div_hub_hot_s", 11.5, -5.5, 2.2, 0.25, 3.2, 2.2, "concrete", True))
        boxes.append(Box3D("div_hub_hot_n", 11.5,  3.8, 2.2, 0.25, 1.8, 2.2, "glass",    True))
        # 2) Hotspot (gNB1) packaging racks around UE4,5,6 (keep clean LoS between gNB1@(18,0) and H1@(14..20,7.6)!)
        boxes.append(Box3D("hot_rack_s1", 18.0, -5.2, 1.6, 3.8, 0.70, 1.6, "metal", True))
        boxes.append(Box3D("hot_rack_e1", 23.8,  2.8, 1.6, 0.75, 3.6, 1.6, "metal", True))
        # 3) North Bay (gNB2) racks flanking H2's aisle (y = 11.8 and y = 19.6)
        boxes.append(Box3D("north_rack_s",  4.5, 11.8, 1.5, 3.2, 0.65, 1.5, "metal", True))
        boxes.append(Box3D("north_rack_n",  9.5, 19.8, 1.5, 5.0, 0.65, 1.5, "metal", True))
        # 4) South Bay (gNB3) concrete separator + racks flanking H3's aisle (y = -10.5 and y = -19.8)
        boxes.append(Box3D("wall_south_div",  5.0, -10.5, 2.5, 7.5, 0.25, 2.5, "concrete", True))
        boxes.append(Box3D("south_rack_n",   16.5, -10.8, 1.5, 3.0, 0.65, 1.5, "metal",    True))
        boxes.append(Box3D("south_rack_s",    9.5, -19.8, 1.5, 5.0, 0.65, 1.5, "metal",    True))
        # 5) Hub (gNB0) framing columns & racks
        boxes.append(Box3D("hub_rack_n", -1.5,  4.5, 1.5, 3.4, 0.65, 1.5, "metal", True))
        boxes.append(Box3D("hub_rack_s", -1.5, -4.5, 1.5, 3.4, 0.65, 1.5, "metal", True))

        return {
            "family": family,
            "gnbs": gnbs,
            "boxes": boxes,
            "rm_center": [9.0, 0.0, 1.3],
            "rm_size": [52.0, 56.0],
            "rm_cell_size": [0.5, 0.5],
            "ref_gain_offset_db": 52.0,
            "serving_gain_boost_db": 0.0,
        }

    raise ValueError(f"Unknown factory scene family: {family}")


def write_mitsuba_xml(family: str, out_xml: Path | None = None) -> Path:
    """Emit Mitsuba 3 / Sionna RT XML for the given 3D factory scene."""
    SIONNA_MAPS_DIR.mkdir(parents=True, exist_ok=True)
    cfg = build_factory_scene(family)
    if out_xml is None:
        out_xml = SIONNA_MAPS_DIR / f"{family}_factory.xml"

    lines = ['<scene version="2.1.0">', "  <!-- ITU-R P.2040 Radio Materials -->"]
    for mat_name, thick in ITU_THICKNESS_M.items():
        lines.extend([
            f'  <bsdf type="itu-radio-material" id="mat-{mat_name}">',
            f'    <string name="type" value="{mat_name}"/>',
            f'    <float name="thickness" value="{thick:.3f}"/>',
            "  </bsdf>",
        ])
    lines.append("  <!-- 3D Smart Factory Architectural Obstacles (1:1 synced with MuJoCo) -->")
    for b in cfg["boxes"]:
        lines.extend([
            f'  <shape type="cube" id="{b.name}">',
            '    <transform name="to_world">',
            f'      <scale x="{b.sx:.4f}" y="{b.sy:.4f}" z="{b.sz:.4f}"/>',
            f'      <translate x="{b.cx:.4f}" y="{b.cy:.4f}" z="{b.cz:.4f}"/>',
            "    </transform>",
            f'    <ref id="mat-{b.material}" name="bsdf"/>',
            "  </shape>",
        ])
    lines.append("</scene>\n")
    out_xml.write_text("\n".join(lines), encoding="utf-8")
    return out_xml


def get_mujoco_structures(family: str) -> list[dict[str, Any]]:
    """Return 1:1 synced 3D boxes for MuJoCo visualization (omits ceiling/floor)."""
    cfg = build_factory_scene(family)
    out = []
    for b in cfg["boxes"]:
        if not b.render_in_mujoco:
            continue
        out.append({
            "name": b.name,
            "pos": (b.cx, b.cy, b.cz),
            "size": (b.sx, b.sy, b.sz),
            "material": b.material,
            "rgba": MUJOCO_MAT_RGBA[b.material],
        })
    return out


class SionnaRTRadioMap:
    """Fast pure-NumPy bilinear interpolator over a baked Sionna RT 3D RadioMap (.npz)."""

    def __init__(self, npz_path: Path | str):
        p = Path(npz_path)
        data = np.load(p, allow_pickle=False)
        self.path_loss_db: np.ndarray = data["path_loss_db"].astype(np.float64)  # (C, Ny, Nx)
        self.xs: np.ndarray = data["xs"].astype(np.float64)                      # (Nx,)
        self.ys: np.ndarray = data["ys"].astype(np.float64)                      # (Ny,)
        self.ref_gain_offset_db: float = float(data["ref_gain_offset_db"])
        self.dx: float = float(self.xs[1] - self.xs[0])
        self.dy: float = float(self.ys[1] - self.ys[0])
        self.x0: float = float(self.xs[0])
        self.y0: float = float(self.ys[0])
        self.nx: int = len(self.xs)
        self.ny: int = len(self.ys)
        self.num_cells: int = self.path_loss_db.shape[0]
        self.meta: dict[str, Any] = json.loads(str(data["meta_json"])) if "meta_json" in data else {}

    def query_pl_db(self, gnb_idx: int, x: float, y: float) -> tuple[float, float]:
        """Return (pl_sionna_rt_db, pl_broker_db) via exact bilinear interpolation."""
        fx = (x - self.x0) / self.dx
        fy = (y - self.y0) / self.dy
        fx = max(0.0, min(float(self.nx - 1) - 1e-6, fx))
        fy = max(0.0, min(float(self.ny - 1) - 1e-6, fy))
        ix = int(fx)
        iy = int(fy)
        tx = fx - ix
        ty = fy - iy

        grid = self.path_loss_db[gnb_idx]
        v00 = grid[iy, ix]
        v10 = grid[iy, ix + 1]
        v01 = grid[iy + 1, ix]
        v11 = grid[iy + 1, ix + 1]
        pl_rt = (
            (1.0 - tx) * (1.0 - ty) * v00
            + tx * (1.0 - ty) * v10
            + (1.0 - tx) * ty * v01
            + tx * ty * v11
        )
        pl_broker = max(2.0, min(50.0, pl_rt - self.ref_gain_offset_db))
        return round(float(pl_rt), 2), round(float(pl_broker), 2)


if __name__ == "__main__":
    for fam in ("s1_interference", "s2_handover", "s3_association"):
        p = write_mitsuba_xml(fam)
        n_m = len(get_mujoco_structures(fam))
        print(f"[factory_scenes] wrote {p} ({n_m} MuJoCo-synced 3D obstacles)")
