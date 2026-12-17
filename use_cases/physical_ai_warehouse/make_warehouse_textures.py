#!/usr/bin/env python3
"""Generate realistic procedural PBR-style warehouse textures for MuJoCo studio rendering.

Replaces MuJoCo's default blue checkerboard floor & blue void sky with:
  - concrete_floor.png : Brushed industrial warehouse concrete with expansion seams & subtle wear
  - concrete_wall.png  : Ribbed precast industrial warehouse wall panels
  - cardboard.png      : Corrugated kraft cardboard with shipping tape & fragile stencil
  - wood_pallet.png    : Natural industrial lumber plank grain
  - steel_metal.png    : Brushed industrial galvanized steel
  - hazard_stripe.png  : Yellow/charcoal OSHA industrial safety border
"""

from __future__ import annotations

from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw

TEX_DIR = Path("/home/minwoo/ocudu-work/physical-ai-mvp/nv_warehouse_v2/textures")
TEX_DIR.mkdir(parents=True, exist_ok=True)


def make_concrete_floor() -> Path:
    rng = np.random.default_rng(101)
    h, w = 512, 512
    # Rich medium-grey polished industrial warehouse concrete (high contrast for white Unitree G1!)
    base = np.full((h, w, 3), [96, 100, 106], dtype=np.float32)
    # Multi-scale concrete mottling
    low = rng.normal(0, 7.0, (32, 32, 1)).astype(np.float32)
    low_img = np.array(Image.fromarray(np.clip(low[:, :, 0] + 128, 0, 255).astype(np.uint8)).resize((w, h), Image.BILINEAR), dtype=np.float32) - 128.0
    mid = rng.normal(0, 4.5, (128, 128, 1)).astype(np.float32)
    mid_img = np.array(Image.fromarray(np.clip(mid[:, :, 0] + 128, 0, 255).astype(np.uint8)).resize((w, h), Image.BILINEAR), dtype=np.float32) - 128.0
    fine = rng.normal(0, 2.8, (h, w)).astype(np.float32)
    noise = low_img * 0.9 + mid_img * 0.7 + fine * 0.6
    for c in range(3):
        base[:, :, c] += noise
    # Subtle slab expansion joints (2x2 concrete tiles, faint dark hairline seams)
    for pos in (0, 1, 256, 257):
        base[pos, :, :] *= 0.78
        base[:, pos, :] *= 0.78
    # Subtle sheen / dust variation
    arr = np.clip(base, 0, 255).astype(np.uint8)
    out = TEX_DIR / "concrete_floor.png"
    Image.fromarray(arr).save(out)
    return out


def make_concrete_wall() -> Path:
    rng = np.random.default_rng(202)
    h, w = 512, 512
    base = np.full((h, w, 3), [168, 174, 180], dtype=np.float32)
    # Vertical corrugated metal/precast architectural ribs
    x = np.arange(w)[None, :]
    rib = 10.0 * np.sin(2.0 * np.pi * x / 32.0)
    # Lower concrete wainscot band (darker concrete bottom third)
    base[340:, :, :] = [118, 123, 129]
    base[:340, :, :] += rib[:, :, None]
    # Safety yellow stripe separating concrete wainscot & upper cladding
    base[330:342, :, :] = [225, 178, 35]
    # Subtle grain
    grain = rng.normal(0, 3.0, (h, w, 1)).astype(np.float32)
    arr = np.clip(base + grain, 0, 255).astype(np.uint8)
    out = TEX_DIR / "concrete_wall.png"
    Image.fromarray(arr).save(out)
    return out


def make_cardboard() -> Path:
    rng = np.random.default_rng(303)
    h, w = 256, 256
    base = np.full((h, w, 3), [188, 144, 92], dtype=np.float32)
    # Fine horizontal corrugation lines
    y = np.arange(h)[:, None]
    corr = 5.0 * np.sin(2.0 * np.pi * y / 6.0)
    grain = rng.normal(0, 4.0, (h, w, 1)).astype(np.float32)
    arr = np.clip(base + corr[:, :, None] + grain, 0, 255).astype(np.uint8)
    im = Image.fromarray(arr)
    dr = ImageDraw.Draw(im)
    # Packing tape strip across center
    dr.rectangle([0, 114, w, 142], fill=(215, 182, 132))
    # White shipping barcode label in corner
    dr.rectangle([28, 34, 108, 86], fill=(242, 240, 232), outline=(90, 70, 50), width=2)
    for bx in range(36, 100, 5):
        bw = 2 if (bx % 10 == 0) else 1
        dr.rectangle([bx, 48, bx + bw, 76], fill=(35, 35, 35))
    out = TEX_DIR / "cardboard.png"
    im.save(out)
    return out


def make_wood_pallet() -> Path:
    rng = np.random.default_rng(404)
    h, w = 256, 256
    base = np.full((h, w, 3), [168, 126, 78], dtype=np.float32)
    y = np.arange(h)[:, None]
    x = np.arange(w)[None, :]
    grain = 12.0 * np.sin(0.18 * y + 2.0 * np.sin(0.03 * x)) + rng.normal(0, 4.0, (h, w))
    for c, s in enumerate([1.0, 0.85, 0.65]):
        base[:, :, c] += grain * s
    # Plank seams
    for py in (64, 128, 192):
        base[py - 1:py + 2, :, :] *= 0.55
    arr = np.clip(base, 0, 255).astype(np.uint8)
    out = TEX_DIR / "wood_pallet.png"
    Image.fromarray(arr).save(out)
    return out


def make_steel_metal() -> Path:
    rng = np.random.default_rng(505)
    h, w = 256, 256
    base = np.full((h, w, 3), [128, 136, 148], dtype=np.float32)
    streaks = rng.normal(0, 6.0, (h, 1, 1)).astype(np.float32)
    fine = rng.normal(0, 2.5, (h, w, 1)).astype(np.float32)
    arr = np.clip(base + streaks + fine, 0, 255).astype(np.uint8)
    out = TEX_DIR / "steel_metal.png"
    Image.fromarray(arr).save(out)
    return out


def make_all_textures() -> dict[str, Path]:
    return {
        "concrete_floor": make_concrete_floor(),
        "concrete_wall": make_concrete_wall(),
        "cardboard": make_cardboard(),
        "wood_pallet": make_wood_pallet(),
        "steel_metal": make_steel_metal(),
    }


if __name__ == "__main__":
    res = make_all_textures()
    for k, p in res.items():
        print(f"[tex] {k}: {p}")
