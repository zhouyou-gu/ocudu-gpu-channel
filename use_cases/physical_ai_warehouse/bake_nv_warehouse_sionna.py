#!/usr/bin/env python3
"""Bake Sionna RT 3D Ray-Traced Radio Maps over the Official NVIDIA PhysicalAI-SimReady-Warehouse-01
`.ply` meshes (Heavy-Duty Steel Racks, Packing Tables, Forklifts, Pallets, Crates + Concrete Bay Walls)."""

from __future__ import annotations

import json
import sys
import time
from pathlib import Path

import numpy as np
import sionna.rt as rt

sys.path.insert(0, str(Path(__file__).resolve().parent))
import factory_scenes as fsc  # noqa: E402
import nvidia_warehouse_scene as nvs  # noqa: E402


def bake_nv_scene(family: str) -> None:
    t0 = time.monotonic()
    cfg = nvs.build_nv_warehouse_scene(family)
    xml_path = nvs.write_nv_sionna_xml(family)

    sc = rt.load_scene(str(xml_path))
    sc.frequency = 3.5e9
    sc.tx_array = rt.PlanarArray(num_rows=1, num_cols=1, pattern="iso", polarization="V")
    sc.rx_array = rt.PlanarArray(num_rows=1, num_cols=1, pattern="iso", polarization="V")
    for gx, gy, gz, gid in cfg["gnbs"]:
        sc.add(rt.Transmitter(name=gid, position=[gx, gy, gz]))

    solver = rt.RadioMapSolver()
    rm = solver(
        sc,
        center=cfg["rm_center"],
        orientation=[0.0, 0.0, 0.0],
        size=cfg["rm_size"],
        cell_size=cfg["rm_cell_size"],
        samples_per_tx=2_000_000,
        max_depth=4,
        los=True,
        specular_reflection=True,
        diffuse_reflection=False,
        refraction=True,
        diffraction=True,
        edge_diffraction=True,
        seed=42,
    )

    pg = np.array(rm.path_gain, dtype=np.float64)
    cc = np.array(rm.cell_centers, dtype=np.float64)
    xs = cc[0, :, 0]
    ys = cc[:, 0, 1]
    if ys[0] > ys[-1]:
        ys = ys[::-1].copy(); pg = pg[:, ::-1, :].copy()
    if xs[0] > xs[-1]:
        xs = xs[::-1].copy(); pg = pg[:, :, ::-1].copy()

    with np.errstate(divide="ignore"):
        pl_db = -10.0 * np.log10(np.maximum(pg, 1e-135))
    pl_db = np.clip(pl_db, 30.0, 135.0)

    # Isolated speckle hole fill
    for c in range(pl_db.shape[0]):
        g = pl_db[c]
        holes = g >= 134.0
        if np.any(holes):
            padded = np.pad(g, 1, mode="edge")
            nbrs = np.stack([
                padded[:-2, :-2], padded[:-2, 1:-1], padded[:-2, 2:],
                padded[1:-1, :-2],                   padded[1:-1, 2:],
                padded[2:, :-2],  padded[2:, 1:-1],  padded[2:, 2:],
            ], axis=0)
            valid = nbrs < 120.0
            fill_mask = holes & (valid.sum(axis=0) >= 4)
            if np.any(fill_mask):
                med = np.nanmedian(np.where(valid, nbrs, np.nan), axis=0)
                g[fill_mask] = med[fill_mask]

    meta = {
        "family": family,
        "source": "nvidia/PhysicalAI-SimReady-Warehouse-01",
        "frequency_hz": 3.5e9,
        "max_depth": 4,
        "num_nvidia_props": len(cfg["props"]),
        "gnbs": cfg["gnbs"],
        "ref_gain_offset_db": cfg["ref_gain_offset_db"],
    }
    npz_path = nvs.SIONNA_MAPS_DIR / f"nv_{family}_radiomap.npz"
    np.savez_compressed(
        npz_path,
        path_loss_db=pl_db.astype(np.float32),
        xs=xs.astype(np.float32),
        ys=ys.astype(np.float32),
        ref_gain_offset_db=np.float32(cfg["ref_gain_offset_db"]),
        meta_json=json.dumps(meta),
    )
    dt = time.monotonic() - t0
    rmap = fsc.SionnaRTRadioMap(npz_path)
    print(f"[nv-sionna] {family}: baked {pl_db.shape} over {len(cfg['props'])} NVIDIA USD/PLY props in {dt:.2f}s -> {npz_path.name}", flush=True)
    if family == "s1_interference":
        for x in [1.5, 4.0, 7.8, 11.0, 14.0]:
            y = 1.8 if abs(x - 7.8) < 1.0 else 0.0
            pls = [rmap.query_pl_db(c, x, y) for c in range(6)]
            print(f"    ({x:4.1f},{y:3.1f}): " + " | ".join(f"g{c}:{p[0]:5.1f}({p[1]:4.1f})" for c, p in enumerate(pls)))
    elif family == "s2_handover":
        for x in [1.0, 6.0, 18.0, 30.0, 42.0, 54.0, 62.0]:
            pls = [rmap.query_pl_db(c, x, 0.0) for c in range(6)]
            print(f"    x={x:4.1f}: " + " | ".join(f"g{c}:{p[0]:5.1f}({p[1]:4.1f})" for c, p in enumerate(pls)))
    elif family == "s3_association":
        for lbl, x, y in [("H0", 2.0, 0.0), ("H1_mid", 14.5, 7.6), ("H1_end", 18.5, 7.6), ("H2", 9.0, 15.59), ("H3", 9.0, -15.59)]:
            pls = [rmap.query_pl_db(c, x, y) for c in range(4)]
            print(f"    {lbl:6s}({x:4.1f},{y:5.1f}): " + " | ".join(f"g{c}:{p[0]:5.1f}({p[1]:4.1f})" for c, p in enumerate(pls)))


if __name__ == "__main__":
    for fam in ("s1_interference", "s2_handover", "s3_association"):
        bake_nv_scene(fam)
