#!/usr/bin/env python3
"""Download and convert official NVIDIA PhysicalAI-SimReady-Warehouse-01 OpenUSD assets
into Z-up, meter-scaled, ground-aligned (.obj for MuJoCo + .ply for Sionna RT) meshes.

Source: https://huggingface.co/datasets/nvidia/PhysicalAI-SimReady-Warehouse-01 (CC-BY-4.0)
"""

from __future__ import annotations

import json
import math
import subprocess
from pathlib import Path

import numpy as np
from pxr import Gf, Usd, UsdGeom

OUT_DIR = Path("/home/minwoo/ocudu-work/physical-ai-mvp/nvidia_warehouse")
USD_DIR = OUT_DIR / "usd"
MESH_DIR = OUT_DIR / "meshes"
USD_DIR.mkdir(parents=True, exist_ok=True)
MESH_DIR.mkdir(parents=True, exist_ok=True)

HF_BASE = "https://huggingface.co/datasets/nvidia/PhysicalAI-SimReady-Warehouse-01/resolve/main"

ASSETS = {
    "nv_rack":     ("Props/general/HeavyDutySteelShelving_A06_PR_NVD_01/HeavyDutySteelShelving_A06_PR_NVD_01.usd", "metal",    25000),
    "nv_table":    ("Props/general/SM_DeluxePackingTable_A01_01/SM_DeluxePackingTable_A01_01.usd",               "metal",    25000),
    "nv_cardbox":  ("Props/general/Cardbox_A1/Cardbox_A1.usd",                                                   "wood",     10000),
    "nv_pallet":   ("Props/general/Pallet_A1/Pallet_A1.usd",                                                     "wood",     15000),
    "nv_forklift": ("Props/general/SM_Forklift_A01_Blue_01/SM_Forklift_A01_Blue_01.usd",                         "metal",    30000),
    "nv_crate":    ("Props/general/SM_Crate_A01_Blue_01/SM_Crate_A01_Blue_01.usd",                               "wood",     15000),
}


def download_all() -> None:
    for key, (rel, _, _) in ASSETS.items():
        dst = USD_DIR / f"{key}.usd"
        if dst.exists() and dst.stat().st_size > 10000:
            print(f"[nv-usd] cached {dst.name} ({dst.stat().st_size/1024:.0f} KB)", flush=True)
            continue
        url = f"{HF_BASE}/{rel}"
        print(f"[nv-usd] downloading {key} <- {rel} ...", flush=True)
        subprocess.run(["curl", "-sSL", url, "-o", str(dst)], check=True)
        print(f"         saved {dst.stat().st_size/1024:.0f} KB", flush=True)


def extract_usd_triangles(usd_path: Path) -> tuple[np.ndarray, np.ndarray]:
    stage = Usd.Stage.Open(str(usd_path))
    mpu = UsdGeom.GetStageMetersPerUnit(stage) or 1.0
    up_axis = UsdGeom.GetStageUpAxis(stage)
    xcache = UsdGeom.XformCache()

    all_v = []
    all_f = []
    v_offset = 0

    for prim in stage.Traverse():
        if not prim.IsA(UsdGeom.Mesh):
            continue
        # Skip collision-only / invisible proxy meshes if any
        img = UsdGeom.Imageable(prim)
        if img.ComputeVisibility() == UsdGeom.Tokens.invisible:
            continue
        pname = prim.GetPath().pathString.lower()
        if "collid" in pname or "collision" in pname:
            continue

        mesh = UsdGeom.Mesh(prim)
        pts = mesh.GetPointsAttr().Get()
        counts = mesh.GetFaceVertexCountsAttr().Get()
        indices = mesh.GetFaceVertexIndicesAttr().Get()
        if not pts or not counts or not indices:
            continue

        xform = xcache.GetLocalToWorldTransform(prim)
        pts_world = np.empty((len(pts), 3), dtype=np.float64)
        for i, p in enumerate(pts):
            pw = xform.Transform(Gf.Vec3d(float(p[0]), float(p[1]), float(p[2])))
            pts_world[i] = (pw[0] * mpu, pw[1] * mpu, pw[2] * mpu)

        # Convert Y-up to Z-up if needed
        if up_axis == UsdGeom.Tokens.y:
            pts_world = np.stack([pts_world[:, 0], -pts_world[:, 2], pts_world[:, 1]], axis=1)

        # Fan-triangulate faces
        tris = []
        idx_cursor = 0
        for c in counts:
            if c >= 3:
                v0 = int(indices[idx_cursor]) + v_offset
                for k in range(1, c - 1):
                    v1 = int(indices[idx_cursor + k]) + v_offset
                    v2 = int(indices[idx_cursor + k + 1]) + v_offset
                    tris.append((v0, v1, v2))
            idx_cursor += c

        if tris:
            all_v.append(pts_world)
            all_f.append(np.array(tris, dtype=np.int32))
            v_offset += len(pts_world)

    if not all_v:
        raise RuntimeError(f"No renderable meshes extracted from {usd_path}")

    verts = np.vstack(all_v)
    faces = np.vstack(all_f)

    # Center XY on origin and ground min_z at 0.0
    cx = 0.5 * (verts[:, 0].min() + verts[:, 0].max())
    cy = 0.5 * (verts[:, 1].min() + verts[:, 1].max())
    z0 = verts[:, 2].min()
    verts[:, 0] -= cx
    verts[:, 1] -= cy
    verts[:, 2] -= z0
    return verts, faces


def write_obj(path: Path, verts: np.ndarray, faces: np.ndarray) -> None:
    with path.open("w", encoding="utf-8") as f:
        for v in verts:
            f.write(f"v {v[0]:.5f} {v[1]:.5f} {v[2]:.5f}\n")
        for tri in faces:
            f.write(f"f {tri[0]+1} {tri[1]+1} {tri[2]+1}\n")


def write_binary_ply(path: Path, verts: np.ndarray, faces: np.ndarray) -> None:
    """Write fast binary little-endian PLY for Sionna RT / Mitsuba 3."""
    v32 = np.ascontiguousarray(verts, dtype=np.float32)
    f32 = np.ascontiguousarray(faces, dtype=np.int32)
    hdr = (
        "ply\n"
        "format binary_little_endian 1.0\n"
        f"element vertex {len(v32)}\n"
        "property float x\nproperty float y\nproperty float z\n"
        f"element face {len(f32)}\n"
        "property list uchar int vertex_indices\n"
        "end_header\n"
    ).encode("ascii")
    # Pack face rows: 1 byte count (=3) + 3*4 bytes int32
    face_dtype = np.dtype([("cnt", "u1"), ("idx", "<i4", (3,))])
    f_arr = np.empty(len(f32), dtype=face_dtype)
    f_arr["cnt"] = 3
    f_arr["idx"] = f32
    with path.open("wb") as f:
        f.write(hdr)
        f.write(v32.tobytes())
        f.write(f_arr.tobytes())


def main() -> None:
    download_all()
    meta = {}
    for key, (rel, itu_mat, _) in ASSETS.items():
        usd_p = USD_DIR / f"{key}.usd"
        verts, faces = extract_usd_triangles(usd_p)
        ext = verts.max(axis=0) - verts.min(axis=0)
        obj_p = MESH_DIR / f"{key}.obj"
        ply_p = MESH_DIR / f"{key}.ply"
        write_obj(obj_p, verts, faces)
        write_binary_ply(ply_p, verts, faces)
        meta[key] = {
            "source_usd": rel,
            "itu_material": itu_mat,
            "num_verts": int(len(verts)),
            "num_faces": int(len(faces)),
            "size_xyz_m": [round(float(x), 3) for x in ext],
            "obj": str(obj_p),
            "ply": str(ply_p),
        }
        print(
            f"[nv-convert] {key:12s}: {len(verts):7d} verts, {len(faces):7d} tris | "
            f"size=({ext[0]:.2f} x {ext[1]:.2f} x {ext[2]:.2f} m) | obj={obj_p.stat().st_size/1024:.0f}KB, ply={ply_p.stat().st_size/1024:.0f}KB",
            flush=True,
        )
    (OUT_DIR / "nvidia_assets_meta.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    print(f"[nv-convert] ALL DONE -> {OUT_DIR / 'nvidia_assets_meta.json'}", flush=True)


if __name__ == "__main__":
    main()
