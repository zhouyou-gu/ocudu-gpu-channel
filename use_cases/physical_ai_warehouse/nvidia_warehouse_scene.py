#!/usr/bin/env python3
"""1:1 Official NVIDIA PhysicalAI-SimReady-Warehouse-01 Scene Builder for MuJoCo + Sionna RT.

Uses real OpenUSD meshes downloaded from Hugging Face `nvidia/PhysicalAI-SimReady-Warehouse-01`
(CC-BY-4.0), converted to meter-scaled Z-up `.obj` (MuJoCo) and `.ply` (Sionna RT / Mitsuba 3).

Provides:
  - build_nv_warehouse_scene(family): exact prop placements (racks, tables, pallets, crates,
    forklifts, concrete Tier-2 walls, glowing workcell/gate zones, physics parcels)
  - write_nv_sionna_xml(family): Mitsuba 3 XML referencing real NVIDIA `.ply` meshes with
    ITU-R P.2040 materials (`metal`, `wood`, `concrete`)
  - inject_nv_warehouse_into_mujoco(base_xml, family, parcels_enabled): adds all official
    NVIDIA `.obj` meshes + illuminated task rings + optional rigid-body parcel boxes!
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

NV_DIR = Path(__file__).resolve().parent / "nvidia_warehouse"
NV_MESH_DIR = NV_DIR / "meshes"
SIONNA_MAPS_DIR = Path(__file__).resolve().parent / "sionna_maps"
V2_TEX_DIR = Path(__file__).resolve().parent / "nv_warehouse_v2" / "textures"


@dataclass(frozen=True)
class PropInstance:
    name: str
    mesh_key: str        # nv_rack | nv_table | nv_cardbox | nv_pallet | nv_forklift | nv_crate
    x: float
    y: float
    z: float
    yaw_rad: float
    rgba: str
    itu_mat: str         # metal | wood | concrete
    scale: float = 1.0
    in_sionna: bool = True


@dataclass(frozen=True)
class WallBox:
    name: str
    cx: float
    cy: float
    cz: float
    sx: float
    sy: float
    sz: float
    itu_mat: str
    rgba: str
    render_in_mujoco: bool = True


@dataclass(frozen=True)
class ZoneRing:
    name: str
    x: float
    y: float
    radius: float
    rgba: str


@dataclass(frozen=True)
class ParcelDef:
    name: str
    bot_idx: int
    pick_pos: tuple[float, float, float]   # (x, y, z) on pickup station
    drop_pos: tuple[float, float, float]   # (x, y, z) on drop-off station


# Official NVIDIA prop visual tint colors (clean realistic industrial warehouse palette)
PROP_RGBA = {
    "nv_rack":     "0.54 0.58 0.64 1",
    "nv_table":    "0.44 0.49 0.55 1",
    "nv_cardbox":  "0.78 0.60 0.38 1",
    "nv_pallet":   "0.68 0.50 0.30 1",
    "nv_forklift": "0.14 0.46 0.78 1",
    "nv_crate":    "0.16 0.44 0.80 1",
}


def build_nv_warehouse_scene(family: str) -> dict[str, Any]:
    """Return 1:1 synced NVIDIA Warehouse layout for S1, S2, or S3."""
    props: list[PropInstance] = []
    walls: list[WallBox] = []
    zones: list[ZoneRing] = []
    parcels: list[ParcelDef] = []

    if family == "s1_interference":
        # S1: Precision Warehouse Pick-and-Carry S-Curve Slalom (C=6, U=6, E=72, ISD=18m)
        # Robot path: spawns (0.6, 0.0) -> Pickup Table (2.6, 0.0) -> S-curve around pallet (7.8, -0.4)
        #             via (7.8, +2.0) -> Drop-off Table (13.8, 0.0)!
        gnbs = [
            ( 0.0,   0.0, 3.2, "gnb0"),
            (18.0,   0.0, 3.2, "gnb1"),  # Near Tier-1 interferer #1
            ( 9.0,  16.0, 3.2, "gnb2"),  # Near Tier-1 interferer #2
            (42.0,  16.0, 3.2, "gnb3"),  # Far Tier-2 behind concrete bay wall
            (-36.0, 22.0, 3.2, "gnb4"),  # Far Tier-2 behind concrete bay wall
            (18.0, -40.0, 3.2, "gnb5"),  # Far Tier-2 behind concrete bay wall
        ]
        walls.append(WallBox("floor",   4.0, -6.0, -0.15, 62.0, 56.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        walls.append(WallBox("ceiling", 4.0, -6.0,  6.15, 62.0, 56.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        # Concrete Tier-2 bay fire walls (attenuate gNB3, gNB4, gNB5 naturally in Sionna RT!)
        walls.append(WallBox("wall_east_bay",   29.0,  10.0, 3.0, 0.25, 24.0, 3.0, "concrete", "0.26 0.30 0.36 0.90", True))
        walls.append(WallBox("wall_west_bay",  -16.0,  14.0, 3.0, 0.25, 24.0, 3.0, "concrete", "0.26 0.30 0.36 0.90", True))
        walls.append(WallBox("wall_south_bay",  14.0, -20.0, 3.0, 28.0, 0.25, 3.0, "concrete", "0.26 0.30 0.36 0.90", True))

        # Back row (y = +4.8 m, always behind robot for unobstructed camera from -Y side!):
        # Official NVIDIA Heavy-Duty Steel Shelving row + parked Blue Forklift!
        for idx, rx in enumerate([-3.0, -1.2, 0.6, 2.4, 5.2, 7.0, 8.8, 11.4, 13.2, 15.0, 17.5, 19.3]):
            props.append(PropInstance(f"s1_rack_n{idx}", "nv_rack", rx, 4.8, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
        props.append(PropInstance("s1_forklift_1", "nv_forklift", 4.0, 6.2, 0.0, -2.3, PROP_RGBA["nv_forklift"], "metal"))
        props.append(PropInstance("s1_forklift_2", "nv_forklift", 16.2, 6.0, 0.0, -1.9, PROP_RGBA["nv_forklift"], "metal"))

        # Pickup & Drop-off Workstations (placed slightly north at y = +1.35 / +1.25 OR directly in-line!)
        # Place Pickup Table at (3.2, +1.55) facing -Y so robot pauses at (3.2, 0.0) & grabs off side, OR
        # clean Pallet Pedestal at (3.0, 0.95) & (13.6, 0.95) so robot walks right alongside without collision!
        # Even cleaner: Deluxe Packing Table at (3.0, +1.9) and Pickup Pallet Pedestal at (3.0, +0.95)
        props.append(PropInstance("s1_pack_table_pick", "nv_table", 3.0, 2.35, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))
        props.append(PropInstance("s1_pick_pallet_1",   "nv_pallet", 3.0, 0.95, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
        props.append(PropInstance("s1_pick_crate_base", "nv_crate",  3.0, 0.95, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))

        # Center S-Curve Slalom Obstacle: Stacked Pallets + Crates + Cardboard Boxes at (7.8, -0.35)!
        # Forces G1 carrying the parcel to smoothly weave around (7.8, +1.85)!
        props.append(PropInstance("s1_obs_pallet", "nv_pallet",  7.8, -0.35, 0.0,  0.12, PROP_RGBA["nv_pallet"], "wood"))
        props.append(PropInstance("s1_obs_crate1", "nv_crate",   7.5, -0.35, 0.21, 0.12, PROP_RGBA["nv_crate"],  "wood"))
        props.append(PropInstance("s1_obs_box1",   "nv_cardbox", 8.1, -0.35, 0.21, 0.12, PROP_RGBA["nv_cardbox"], "wood", scale=0.55))

        # Drop-off Station at (13.6, +0.95) backed by Deluxe Packing Table at (13.6, +2.35)
        props.append(PropInstance("s1_pack_table_drop", "nv_table", 13.6, 2.35, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))
        props.append(PropInstance("s1_drop_pallet_1",   "nv_pallet", 13.6, 0.95, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
        props.append(PropInstance("s1_drop_crate_base", "nv_crate",  13.6, 0.95, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))

        # Low decorative pallets/crates on south edge (y = -4.5 m, never blocks camera!)
        for idx, px in enumerate([0.5, 5.5, 11.5, 16.5]):
            props.append(PropInstance(f"s1_pallet_s{idx}", "nv_pallet", px, -4.4, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
            props.append(PropInstance(f"s1_crate_s{idx}",  "nv_crate",  px, -4.4, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))

        # Glowing task zones
        zones.append(ZoneRing("pick_zone", 3.0,  0.0, 0.65, "1.00 0.72 0.10 0.90"))
        zones.append(ZoneRing("slalom_wp", 7.8,  1.8, 0.55, "0.28 0.88 1.00 0.85"))
        zones.append(ZoneRing("drop_zone", 13.6, 0.0, 0.65, "0.18 0.92 0.42 0.90"))

        parcels.append(ParcelDef("parcel_0", 0, pick_pos=(3.0, 0.85, 0.58), drop_pos=(13.6, 0.85, 0.58)))

        return {
            "family": family,
            "gnbs": gnbs,
            "props": props,
            "walls": walls,
            "zones": zones,
            "parcels": parcels,
            "rm_center": [4.0, -6.0, 1.3],
            "rm_size": [116.0, 104.0],
            "rm_cell_size": [1.0, 1.0],
            "ref_gain_offset_db": 47.0,
        }

    if family == "s2_handover":
        # S2: Express 6-Bay Warehouse Patrol, Gate Inspection & Precision Docking (C=6, U=6, E=72, ISD=12m)
        isd = 12.0
        gnbs = [(i * isd, 0.0, 3.2, f"gnb{i}") for i in range(6)]
        walls.append(WallBox("floor",      30.0,  0.0, -0.15, 46.0, 14.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        walls.append(WallBox("ceiling",    30.0,  0.0,  5.65, 46.0, 14.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        walls.append(WallBox("wall_north", 30.0,  9.5,  2.75, 46.0, 0.25, 2.75, "concrete", "0.22 0.26 0.32 0.85", False))
        walls.append(WallBox("wall_south", 30.0, -9.5,  2.75, 46.0, 0.25, 2.75, "concrete", "0.22 0.26 0.32 0.85", False))

        # Concrete bay portal columns on north/south flanking the 6 m central warehouse aisle
        for bi, bx in enumerate([6.0, 18.0, 30.0, 42.0, 54.0]):
            walls.append(WallBox(f"portal_n_{bi}", bx,  6.4, 2.75, 0.28, 3.0, 2.75, "concrete", "0.26 0.30 0.36 0.90", True))
            walls.append(WallBox(f"portal_s_{bi}", bx, -6.4, 2.75, 0.28, 3.0, 2.75, "concrete", "0.26 0.30 0.36 0.90", False))
            walls.append(WallBox(f"lintel_{bi}",   bx,  0.0, 4.50, 0.30, 3.2, 1.00, "concrete", "0.26 0.30 0.36 0.90", False))

        # Line all 6 bays with Official NVIDIA Heavy Steel Racks (north side y=+4.6m) + Pallets/Forklifts!
        for ci in range(6):
            gx = ci * isd
            for ri, dx in enumerate([-2.7, -0.9, 0.9, 2.7]):
                props.append(PropInstance(f"s2_b{ci}_rack_{ri}", "nv_rack", gx + dx, 4.6, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
            # Low south-side pallets & blue crates (never block camera from -Y!)
            props.append(PropInstance(f"s2_b{ci}_pallet_s", "nv_pallet", gx - 1.5, -4.2, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
            props.append(PropInstance(f"s2_b{ci}_crate_s",  "nv_crate",  gx - 1.5, -4.2, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))
            # Alternating aisle-edge inspection pallets (gentle ±0.7m weave!)
            if ci in (1, 3):
                props.append(PropInstance(f"s2_b{ci}_weave_pal", "nv_pallet", gx, -1.75, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
                props.append(PropInstance(f"s2_b{ci}_weave_box", "nv_cardbox", gx, -1.75, 0.21, 0.0, PROP_RGBA["nv_cardbox"], "wood", scale=0.5))
            if ci in (2, 4):
                props.append(PropInstance(f"s2_b{ci}_fork", "nv_forklift", gx + 2.5, 6.2, 0.0, -2.2, PROP_RGBA["nv_forklift"], "metal"))

        # Bay 5 Final Docking Packing Table & Glowing Inspection Gates (x = 6, 18, 30, 42, 54, 62 m)
        props.append(PropInstance("s2_dock_table", "nv_table", 64.5, 1.8, 0.0, math.pi / 2, PROP_RGBA["nv_table"], "metal"))
        # Clean S2 floor zones: ONLY the final Bay-5 dock pad (the 3 green Active Turn-Dwell pads are at x=18, 30, 54 m)
        zones.append(ZoneRing("dock_pad", 62.0, 0.0, 0.85, "0.20 0.85 1.00 0.85"))

        return {
            "family": family,
            "gnbs": gnbs,
            "props": props,
            "walls": walls,
            "zones": zones,
            "parcels": parcels,
            "rm_center": [30.0, 0.0, 1.3],
            "rm_size": [84.0, 20.0],
            "rm_cell_size": [0.5, 0.5],
            "ref_gain_offset_db": 41.0,
        }

    if family == "s3_association":
        # S3: 4-Humanoid Cooperative Smart Warehouse Fulfillment (C=4, U=8, E=64, ISD=18m)
        h_y = 18.0 * math.sqrt(3.0) / 2.0  # 15.5885 m
        gnbs = [
            ( 0.0,  0.0, 3.2, "gnb0"),  # Hub Bay
            (18.0,  0.0, 3.2, "gnb1"),  # Hotspot Packaging Bay (UE4,5,6 heavy cameras)
            ( 9.0,  h_y, 3.2, "gnb2"),  # North Assembly Bay (CRE Offload target!)
            ( 9.0, -h_y, 3.2, "gnb3"),  # South Logistics Bay
        ]
        walls.append(WallBox("floor",   9.0, 0.0, -0.15, 28.0, 30.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        walls.append(WallBox("ceiling", 9.0, 0.0,  6.15, 28.0, 30.0, 0.15, "concrete", "0.2 0.2 0.2 1", False))
        # Structural concrete separator between Hub/Hotspot and South Bay
        walls.append(WallBox("wall_south_div", 5.0, -10.5, 2.5, 7.5, 0.25, 2.5, "concrete", "0.26 0.30 0.36 0.88", True))

        # NVIDIA Heavy Steel Shelving + Packing Tables + Forklifts across all 4 Warehouse Bays!
        # Hub Bay (gNB0, H0 runs y=0 from -6 to +7m):
        for ri, rx in enumerate([-5.5, -3.5, -1.5, 0.5, 2.5]):
            props.append(PropInstance(f"s3_hub_rack_{ri}", "nv_rack", rx, 4.2, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
        props.append(PropInstance("s3_hub_pick_pal", "nv_pallet", -3.8, 1.0, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
        props.append(PropInstance("s3_hub_pick_crt", "nv_crate",  -3.8, 1.0, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))
        props.append(PropInstance("s3_hub_drop_tbl", "nv_table",   6.5, 2.2, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))

        # Border CRE Lane (H1 runs y=7.6 from +8.0 to +20.0m across gNB2/gNB1 hex border with 2 solid obstacles to weave around!)
        props.append(PropInstance("s3_h1_pick_tbl", "nv_table",  10.2, 10.6, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))
        props.append(PropInstance("s3_h1_pick_pal", "nv_pallet", 10.2,  9.8, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))
        props.append(PropInstance("s3_h1_pick_crt", "nv_crate",  10.2,  9.8, 0.21, 0.0, PROP_RGBA["nv_crate"], "wood"))
        props.append(PropInstance("s3_h1_drop_tbl", "nv_table",  18.8, 10.6, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))
        props.append(PropInstance("s3_h1_drop_pal", "nv_pallet", 18.8,  9.8, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))

        # Hotspot Packaging Bay (gNB1@(18,0), UE4,5,6): Heavy racks on east/south + 2 Forklifts (keep LoS to H1!)
        for ri, rx in enumerate([15.5, 17.5, 19.5, 21.5]):
            props.append(PropInstance(f"s3_hot_rack_s{ri}", "nv_rack", rx, -5.2, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
        props.append(PropInstance("s3_hot_fork1", "nv_forklift", 23.2,  1.5, 0.0, -2.5, PROP_RGBA["nv_forklift"], "metal"))
        props.append(PropInstance("s3_hot_fork2", "nv_forklift", 23.2, -2.0, 0.0,  2.2, PROP_RGBA["nv_forklift"], "metal"))

        # North Assembly Bay (gNB2@(9,+15.59), H2 runs y=+15.59):
        for ri, rx in enumerate([4.0, 6.0, 8.0, 10.0, 12.0, 14.0]):
            props.append(PropInstance(f"s3_n_rack_{ri}", "nv_rack", rx, 19.8, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
        props.append(PropInstance("s3_n_table", "nv_table", 16.5, 18.2, 0.0, 0.0, PROP_RGBA["nv_table"], "metal"))

        # South Logistics Bay (gNB3@(9,-15.59), H3 runs y=-15.59):
        for ri, rx in enumerate([4.0, 6.0, 8.0, 10.0, 12.0, 14.0]):
            props.append(PropInstance(f"s3_s_rack_{ri}", "nv_rack", rx, -19.8, 0.0, math.pi / 2, PROP_RGBA["nv_rack"], "metal"))
        props.append(PropInstance("s3_s_pallet", "nv_pallet", 10.0, -17.3, 0.0, 0.0, PROP_RGBA["nv_pallet"], "wood"))

        # Clean S3 Fleet Goal Docking Zones: ONE uniform Cyan target dock pad per robot (ZERO legacy yellow/duplicate circles!)
        zones.append(ZoneRing("h0_dock",  7.5,  0.0, 0.72, "0.18 0.88 1.00 0.88"))
        zones.append(ZoneRing("h1_dock", 20.0,  7.6, 0.78, "0.18 0.88 1.00 0.92"))
        zones.append(ZoneRing("h2_dock", 16.5,  h_y, 0.72, "0.18 0.88 1.00 0.88"))
        zones.append(ZoneRing("h3_dock", 16.5, -h_y, 0.72, "0.18 0.88 1.00 0.88"))

        parcels.append(ParcelDef("parcel_0", 0, pick_pos=(-3.8, 0.92, 0.58), drop_pos=( 6.5, 0.92, 0.58)))
        parcels.append(ParcelDef("parcel_1", 1, pick_pos=(10.8, 8.52, 0.58), drop_pos=(17.0, 8.52, 0.58)))

        return {
            "family": family,
            "gnbs": gnbs,
            "props": props,
            "walls": walls,
            "zones": zones,
            "parcels": parcels,
            "rm_center": [9.0, 0.0, 1.3],
            "rm_size": [52.0, 56.0],
            "rm_cell_size": [0.5, 0.5],
            "ref_gain_offset_db": 52.0,
        }

    raise ValueError(f"Unknown NVIDIA warehouse family: {family}")


def write_nv_sionna_xml(family: str) -> Path:
    """Emit Mitsuba 3 / Sionna RT XML using real NVIDIA SimReady Warehouse `.ply` meshes + ITU materials."""
    SIONNA_MAPS_DIR.mkdir(parents=True, exist_ok=True)
    cfg = build_nv_warehouse_scene(family)
    out_xml = SIONNA_MAPS_DIR / f"nv_{family}_warehouse.xml"

    lines = [
        '<scene version="2.1.0">',
        '  <!-- Official NVIDIA PhysicalAI-SimReady-Warehouse-01 + ITU-R P.2040 Radio Materials -->',
        '  <bsdf type="itu-radio-material" id="mat-concrete"><string name="type" value="concrete"/><float name="thickness" value="0.25"/></bsdf>',
        '  <bsdf type="itu-radio-material" id="mat-metal"><string name="type" value="metal"/><float name="thickness" value="0.08"/></bsdf>',
        '  <bsdf type="itu-radio-material" id="mat-wood"><string name="type" value="wood"/><float name="thickness" value="0.05"/></bsdf>',
    ]
    for w in cfg["walls"]:
        lines.extend([
            f'  <shape type="cube" id="{w.name}">',
            '    <transform name="to_world">',
            f'      <scale x="{w.sx:.4f}" y="{w.sy:.4f}" z="{w.sz:.4f}"/>',
            f'      <translate x="{w.cx:.4f}" y="{w.cy:.4f}" z="{w.cz:.4f}"/>',
            '    </transform>',
            f'    <ref id="mat-{w.itu_mat}" name="bsdf"/>',
            '  </shape>',
        ])
    for p in cfg["props"]:
        if not p.in_sionna:
            continue
        ply_path = NV_MESH_DIR / f"{p.mesh_key}.ply"
        yaw_deg = math.degrees(p.yaw_rad)
        lines.extend([
            f'  <shape type="ply" id="{p.name}">',
            f'    <string name="filename" value="{ply_path}"/>',
            '    <boolean name="face_normals" value="true"/>',
            '    <transform name="to_world">',
            f'      <scale value="{p.scale:.4f}"/>',
            f'      <rotate z="1" angle="{yaw_deg:.3f}"/>',
            f'      <translate x="{p.x:.4f}" y="{p.y:.4f}" z="{p.z:.4f}"/>',
            '    </transform>',
            f'    <ref id="mat-{p.itu_mat}" name="bsdf"/>',
            '  </shape>',
        ])
    lines.append("</scene>\n")
    out_xml.write_text("\n".join(lines), encoding="utf-8")
    return out_xml


def inject_nv_warehouse_into_mujoco(
    base_xml: str,
    family: str,
    include_parcels: bool = True,
    render_props: bool = True,
    lightweight_cam: bool = False,
) -> str:
    """Inject official NVIDIA SimReady Warehouse `.obj` meshes, enclosed industrial warehouse shell,
    PBR concrete/wood/cardboard textures, safety aisle markings, S2 3D scan portals & rigid-body parcels."""
    import re
    cfg = build_nv_warehouse_scene(family)
    assets_lines = []
    body_lines = []
    out = base_xml

    if render_props:
        # 1. Replace MuJoCo's default blue checkerboard floor & dark-blue void sky with enclosed warehouse look!
        out = re.sub(
            r"<visual>.*?</visual>",
            """<visual>
    <headlight diffuse="0.36 0.36 0.35" ambient="0.22 0.23 0.25" specular="0.40 0.40 0.40"/>
    <rgba haze="0.58 0.61 0.65 1"/>
    <global offwidth="1280" offheight="720"/>
  </visual>""",
            out,
            flags=re.DOTALL,
        )
        out = re.sub(
            r'<texture type="skybox"[^>]*/>',
            '<texture type="skybox" builtin="gradient" rgb1="0.62 0.65 0.70" rgb2="0.40 0.44 0.50" width="512" height="512"/>',
            out,
        )
        out = re.sub(
            r'<texture type="2d" name="groundplane"[\s\S]*?/>',
            f'<texture type="2d" name="groundplane" file="{V2_TEX_DIR / "concrete_floor.png"}"/>',
            out,
        )
        out = re.sub(
            r'<material name="groundplane"[^>]*/>',
            '<material name="groundplane" texture="groundplane" texuniform="true" texrepeat="0.30 0.30" reflectance="0.05" specular="0.18" shininess="0.25"/>',
            out,
        )
        # Warm industrial warehouse multi-directional ceiling lighting (balanced for crisp concrete & shadows)
        out = out.replace(
            '<light pos="2 -3 5" dir="-0.2 0.3 -1" diffuse="0.80 0.82 0.86" specular="0.6 0.6 0.6" directional="true"/>',
            '<light pos="10 -6 8" dir="-0.15 0.25 -1" diffuse="0.58 0.57 0.55" specular="0.35 0.35 0.35" directional="true"/>\n'
            '    <light pos="30 6 8" dir="0.10 -0.25 -1" diffuse="0.28 0.29 0.32" specular="0.20 0.20 0.20" directional="true"/>',
        )

        # 2. Industrial PBR textures & materials
        assets_lines.extend([
            f'    <texture type="2d" name="tex_wall" file="{V2_TEX_DIR / "concrete_wall.png"}"/>',
            f'    <texture type="2d" name="tex_cardboard" file="{V2_TEX_DIR / "cardboard.png"}"/>',
            f'    <texture type="2d" name="tex_wood" file="{V2_TEX_DIR / "wood_pallet.png"}"/>',
            f'    <texture type="2d" name="tex_steel" file="{V2_TEX_DIR / "steel_metal.png"}"/>',
            '    <material name="mat_wall" texture="tex_wall" texuniform="true" texrepeat="0.22 0.18" specular="0.15" shininess="0.15"/>',
            '    <material name="mat_cardboard" texture="tex_cardboard" texuniform="false" specular="0.08" shininess="0.10"/>',
            '    <material name="mat_wood" texture="tex_wood" texuniform="true" texrepeat="1.2 1.2" specular="0.10" shininess="0.12"/>',
            '    <material name="mat_steel" texture="tex_steel" texuniform="true" texrepeat="1.0 1.0" specular="0.55" shininess="0.55"/>',
            '    <material name="mat_forklift" rgba="0.10 0.44 0.78 1" specular="0.70" shininess="0.75"/>',
            '    <material name="mat_crate" rgba="0.14 0.42 0.76 1" specular="0.35" shininess="0.35"/>',
        ])

        used_keys = sorted({p.mesh_key for p in cfg["props"]} | ({"nv_cardbox"} if (include_parcels and cfg["parcels"]) else set()))
        if not lightweight_cam:
            for k in used_keys:
                obj_p = NV_MESH_DIR / f"{k}.obj"
                if k == "nv_cardbox":
                    assets_lines.append(f'    <mesh name="{k}_small" file="{obj_p}" scale="0.45 0.45 0.45"/>')
                    assets_lines.append(f'    <mesh name="{k}_med" file="{obj_p}" scale="0.55 0.55 0.55"/>')
                else:
                    assets_lines.append(f'    <mesh name="{k}" file="{obj_p}"/>')

        # 3. Enclosed Industrial Warehouse Building Shell (back/side walls + columns + ceiling steel trusses + LED bay lights!)
        if family == "s1_interference":
            x_min, x_max, y_back = -10.0, 26.0, 7.6
            aisle_ys = [0.0]
        elif family == "s2_handover":
            x_min, x_max, y_back = -6.0, 70.0, 8.2
            aisle_ys = [0.0]
        else:  # s3_association
            x_min, x_max, y_back = -12.0, 28.0, 22.8
            aisle_ys = [0.0, 7.6, 15.5885, -15.5885]

        x_mid = 0.5 * (x_min + x_max)
        x_half = 0.5 * (x_max - x_min)
        # Back concrete/cladding north wall + East/West end walls (south left open so camera never clips!)
        body_lines.append(
            f'    <geom name="wh_wall_north" type="box" pos="{x_mid:.2f} {y_back:.2f} 3.2" '
            f'size="{x_half:.2f} 0.25 3.2" material="mat_wall" contype="0" conaffinity="0"/>'
        )
        body_lines.append(
            f'    <geom name="wh_wall_west" type="box" pos="{x_min:.2f} {y_back - 10.0:.2f} 3.2" '
            f'size="0.25 14.0 3.2" material="mat_wall" contype="0" conaffinity="0"/>'
        )
        body_lines.append(
            f'    <geom name="wh_wall_east" type="box" pos="{x_max:.2f} {y_back - 10.0:.2f} 3.2" '
            f'size="0.25 14.0 3.2" material="mat_wall" contype="0" conaffinity="0"/>'
        )
        # Overhead steel roof trusses, dark structural columns & warm-white LED high-bay fixtures
        col_x = x_min + 4.0
        col_i = 0
        while col_x <= x_max - 2.0:
            body_lines.append(
                f'    <geom name="wh_col_{col_i}" type="box" pos="{col_x:.2f} {y_back - 0.35:.2f} 3.1" '
                f'size="0.20 0.20 3.1" rgba="0.26 0.30 0.35 1" contype="0" conaffinity="0"/>'
            )
            body_lines.append(
                f'    <geom name="wh_truss_{col_i}" type="box" pos="{col_x:.2f} {y_back - 5.5:.2f} 5.95" '
                f'size="0.16 6.2 0.18" rgba="0.24 0.28 0.33 1" contype="0" conaffinity="0"/>'
            )
            body_lines.append(
                f'    <geom name="wh_led_{col_i}" type="box" pos="{col_x:.2f} {y_back - 4.2:.2f} 5.72" '
                f'size="0.70 0.24 0.05" rgba="0.99 0.98 0.92 1" contype="0" conaffinity="0"/>'
            )
            col_x += 8.0
            col_i += 1

        # Yellow OSHA Warehouse Safety Aisle Markings along active robot aisles!
        for ai, ay in enumerate(aisle_ys):
            for side, dy in (("n", 1.85), ("s", -1.85)):
                body_lines.append(
                    f'    <geom name="aisle_line_{ai}_{side}" type="box" pos="{x_mid:.2f} {ay + dy:.2f} 0.002" '
                    f'size="{x_half - 1.5:.2f} 0.055 0.002" rgba="0.94 0.74 0.10 0.92" contype="0" conaffinity="0"/>'
                )

        # Structural RT interior concrete bay walls (textured!)
        for w in cfg["walls"]:
            if not w.render_in_mujoco:
                continue
            body_lines.append(
                f'    <geom name="nv_{w.name}" type="box" pos="{w.cx:.3f} {w.cy:.3f} {w.cz:.3f}" '
                f'size="{w.sx:.3f} {w.sy:.3f} {w.sz:.3f}" material="mat_wall" contype="0" conaffinity="0"/>'
            )

        # Official NVIDIA SimReady Warehouse Props with realistic materials!
        mat_by_key = {
            "nv_rack":     'material="mat_steel"',
            "nv_table":    'material="mat_steel"',
            "nv_pallet":   'material="mat_wood"',
            "nv_cardbox":  'material="mat_cardboard"',
            "nv_forklift": 'material="mat_forklift"',
            "nv_crate":    'material="mat_crate"',
        }
        box_dims = {
            "nv_rack": (0.46, 0.30, 1.22), "nv_table": (1.22, 0.48, 0.95),
            "nv_pallet": (0.60, 0.40, 0.10), "nv_cardbox": (0.20, 0.15, 0.15),
            "nv_forklift": (0.42, 0.94, 0.98), "nv_crate": (0.30, 0.20, 0.12),
        }
        for p in cfg["props"]:
            mname = f"{p.mesh_key}_med" if p.mesh_key == "nv_cardbox" else p.mesh_key
            mat_attr = mat_by_key.get(p.mesh_key, f'rgba="{p.rgba}"')
            if lightweight_cam:
                sx, sy, sz = box_dims.get(p.mesh_key, (0.4, 0.4, 0.5))
                body_lines.append(
                    f'    <geom name="{p.name}" type="box" size="{sx:.3f} {sy:.3f} {sz:.3f}" '
                    f'pos="{p.x:.3f} {p.y:.3f} {p.z + sz:.3f}" euler="0 0 {p.yaw_rad:.5f}" '
                    f'{mat_attr} contype="0" conaffinity="0"/>'
                )
            else:
                body_lines.append(
                    f'    <geom name="{p.name}" type="mesh" mesh="{mname}" '
                    f'pos="{p.x:.3f} {p.y:.3f} {p.z:.3f}" euler="0 0 {p.yaw_rad:.5f}" '
                    f'{mat_attr} contype="0" conaffinity="0"/>'
                )

        # S3 Option A: REAL SOLID Physical Warehouse Hazard Obstacles in H1's Border Lane (contype=1 conaffinity=1!)
        # H1 MUST detect each obstacle via live 5G UL RGB camera + Edge CV bbox and steer around it (S-curve slalom)!
        if family == "s3_association":
            for oi, (ox, oy) in enumerate([(12.6, 7.78), (17.2, 7.42)]):
                # Real solid rigid collider block (physically blocks/trips H1 if 5G vision avoidance fails!)
                body_lines.append(
                    f'    <geom name="s3_obs_{oi}_body" type="box" pos="{ox:.2f} {oy:.2f} 0.55" '
                    f'size="0.34 0.50 0.55" rgba="0.22 0.25 0.30 1" contype="1" conaffinity="1"/>'
                )
                # Top industrial amber hazard cap
                body_lines.append(
                    f'    <geom name="s3_obs_{oi}_top" type="box" pos="{ox:.2f} {oy:.2f} 1.13" '
                    f'size="0.36 0.52 0.04" rgba="0.96 0.70 0.08 1" contype="0" conaffinity="0"/>'
                )
                # High-visibility Magenta Hazard Front Face (detected by REAL onboard RGB camera + Edge CV over 5G UL!)
                body_lines.append(
                    f'    <geom name="s3_obs_{oi}_face" type="box" pos="{ox - 0.36:.2f} {oy:.2f} 0.76" '
                    f'size="0.025 0.44 0.34" rgba="0.92 0.14 0.78 1" contype="0" conaffinity="0"/>'
                )
                # Subtle floor hazard outline beneath obstacle
                body_lines.append(
                    f'    <geom name="s3_obs_{oi}_pad" type="box" pos="{ox:.2f} {oy:.2f} 0.004" '
                    f'size="0.50 0.66 0.003" rgba="0.95 0.22 0.22 0.45" contype="0" conaffinity="0"/>'
                )
        for z in cfg["zones"]:
            body_lines.append(
                f'    <geom name="zone_{z.name}_bg" type="cylinder" pos="{z.x:.3f} {z.y:.3f} 0.003" '
                f'size="{z.radius:.3f} 0.003" rgba="{z.rgba}" contype="0" conaffinity="0"/>'
            )

        # S2 Cantilevered North-Side Industrial Inspection Gantries + Live Status Beacons + Volumetric Laser Beam!
        # (Anchored on north side y=+2.15 so ZERO foreground post ever blocks the south studio camera!)
        if family == "s2_handover":
            for gi, gx_gate in enumerate([6.0, 18.0, 30.0, 42.0, 54.0]):
                body_lines.append(
                    f'    <geom name="portal_{gi}_post_n" type="box" pos="{gx_gate:.2f} 2.15 1.45" '
                    f'size="0.12 0.12 1.45" rgba="0.18 0.22 0.28 1" contype="0" conaffinity="0"/>'
                )
                body_lines.append(
                    f'    <geom name="portal_{gi}_base_n" type="box" pos="{gx_gate:.2f} 2.15 0.08" '
                    f'size="0.24 0.24 0.08" rgba="0.94 0.68 0.08 1" contype="0" conaffinity="0"/>'
                )
                # Overhead cantilevered scanner boom reaching over aisle (y=+2.20 to -0.60)
                body_lines.append(
                    f'    <geom name="portal_{gi}_bar" type="box" pos="{gx_gate:.2f} 0.80 2.82" '
                    f'size="0.11 1.45 0.10" rgba="0.18 0.22 0.28 1" contype="0" conaffinity="0"/>'
                )
                body_lines.append(
                    f'    <geom name="portal_{gi}_stripe" type="box" pos="{gx_gate:.2f} 0.80 2.70" '
                    f'size="0.12 1.40 0.025" rgba="0.96 0.72 0.08 1" contype="0" conaffinity="0"/>'
                )
                # Live Status Beacon (starts Amber -> flips bright Emerald Green when G1 scans this portal!)
                body_lines.append(
                    f'    <geom name="portal_beacon_{gi}" type="box" pos="{gx_gate:.2f} 0.45 2.96" '
                    f'size="0.16 0.45 0.08" rgba="1.00 0.55 0.06 1" contype="0" conaffinity="0"/>'
                )
                # Active Visual Inspection Target Panels (3 Stations at x=18, 30, 54 m across the 6-cell corridor!)
                # Flat facing -Y so G1 MUST stop on the green pad & turn +80 deg toward +Y to hold target in camera FOV!
                if gx_gate in (18.0, 30.0, 54.0):
                    body_lines.append(
                        f'    <geom name="portal_panel_{gi}" type="box" pos="{gx_gate:.2f} 1.98 1.15" '
                        f'size="0.42 0.03 0.36" rgba="0.92 0.14 0.78 1" contype="0" conaffinity="0"/>'
                    )
                    body_lines.append(
                        f'    <geom name="portal_panel_frame_{gi}" type="box" pos="{gx_gate:.2f} 2.03 1.15" '
                        f'size="0.48 0.03 0.42" rgba="0.16 0.20 0.26 1" contype="0" conaffinity="0"/>'
                    )
                    body_lines.append(
                        f'    <geom name="s2_inspect_pad_{gi}" type="cylinder" pos="{gx_gate:.2f} 0.00 0.004" '
                        f'size="0.68 0.003" rgba="0.12 0.88 0.45 0.55" contype="0" conaffinity="0"/>'
                    )
            # Dynamic 3D Laser-Scan Beam + Hit Spot (positioned & toggled live during SCAN_GATE!)
            body_lines.append(
                '    <geom name="scan_beam_cone" type="capsule" fromto="0 0 -10 0.1 0 -10" '
                'size="0.018" rgba="0.06 0.95 1.00 0.0" contype="0" conaffinity="0"/>'
            )
            body_lines.append(
                '    <geom name="scan_hit_dot" type="sphere" pos="0 0 -10" '
                'size="0.075" rgba="0.15 1.00 0.85 0.0" contype="0" conaffinity="0"/>'
            )

    # Real rigid-body parcel boxes (freejoint -> physically carried, smoothly placed, OR dropped & tumbles!)
    if include_parcels:
        for pd in cfg["parcels"]:
            px, py, pz = pd.pick_pos
            if render_props:
                geom_xml = f'<geom name="{pd.name}_geom" type="mesh" mesh="nv_cardbox_small" pos="0 0 -0.115" material="mat_cardboard" contype="2" conaffinity="1"/>'
            else:
                geom_xml = f'<geom name="{pd.name}_geom" type="box" size="0.155 0.115 0.115" rgba="0.86 0.64 0.34 1" contype="2" conaffinity="1"/>'
            body_lines.append(
                f'    <body name="{pd.name}" pos="{px:.3f} {py:.3f} {pz:.3f}">\n'
                f'      <freejoint name="{pd.name}_joint"/>\n'
                f'      <inertial pos="0 0 0" mass="0.8" diaginertia="0.012 0.012 0.012"/>\n'
                f'      {geom_xml}\n'
                f'    </body>'
            )

    if assets_lines:
        out = out.replace("</asset>", "\n".join(assets_lines) + "\n  </asset>")
    if body_lines:
        out = out.replace("</worldbody>", "\n".join(body_lines) + "\n  </worldbody>")
    return out


if __name__ == "__main__":
    for fam in ("s1_interference", "s2_handover", "s3_association"):
        p = write_nv_sionna_xml(fam)
        cfg = build_nv_warehouse_scene(fam)
        print(f"[nv-warehouse] wrote {p} ({len(cfg['props'])} NVIDIA props, {len(cfg['parcels'])} parcels, {len(cfg['zones'])} zones)")
