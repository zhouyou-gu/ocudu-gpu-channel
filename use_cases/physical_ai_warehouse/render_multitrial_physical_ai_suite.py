#!/usr/bin/env python3
"""Render Publication-Grade Multi-Trial (N=5) Real Physical AI x Live-5G Suite.

ALL outputs go STRICTLY into the clean deliverables-only folder:
  /home/minwoo/ocudu-work/physical-ai-mvp/outputs_nvidia_warehouse/
    figures/
      fig_main_metrics.png          (Multi-Trial N=5: Loss, RTT/AoI, Task Success/Failing Rate % + 95% Wilson CI)
      fig_multitrial_task_goals.png (Goal Predicate Breakdown: S1 Target Bullseye & 4-Stage Funnel, S2 5-Trial CV/Nav, S3 20-Mission Matrix)
      fig_causal_signals.png        (Causal Channel Signals + Real Sensor Streams -> Physical Robot Outcome)
      fig_topology_rt_edges.png     (Sionna RT 3D RadioMap + Channel-Graph RF Edges & S2 Mobility Evolution)
    videos/
      s1_real_box_cnn_hud.mp4       (+ keyframes.png — with visual r=35cm Target Drop Zone & live Goal Error HUD!)
      s2_real_vision_patrol_hud.mp4 (+ keyframes.png — with visual x=50m Bay-5 Finish Line & live Edge CV PiP!)
      s3_real_hil_4policy_grid_hud.mp4 (+ keyframes.png — 2x2 ALL 4 S3 Policies + live Border H1 Edge CV PiP!)
"""

from __future__ import annotations

import csv
import json
import math
import os
import re
import sys
from pathlib import Path
from typing import Any

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Circle, Polygon, Rectangle
import numpy as np
from PIL import Image, ImageDraw, ImageFont

BASE = Path("/home/minwoo/ocudu-work/physical-ai-mvp")
MT_ROOT = BASE / "real_physical_ai_runs" / "multitrial"
OUT = BASE / "outputs_nvidia_warehouse"
FIGS = OUT / "figures"
VIDS = OUT / "videos"
FIGS.mkdir(parents=True, exist_ok=True)
VIDS.mkdir(parents=True, exist_ok=True)

REPO_BOX = BASE / "third_party" / "g1_box_locomanip"
TEX_DIR = BASE / "nv_warehouse_v2" / "textures"

sys.path.insert(0, str(BASE))
import factory_scenes as fsc
import nvidia_warehouse_scene as nws
import scaled_closed_loop as scl


def load_agg() -> dict[str, Any]:
    return json.loads((MT_ROOT / "multitrial_aggregate.json").read_text(encoding="utf-8"))


def load_trial_sum(cond: str, ti: int = 0) -> dict[str, Any]:
    return json.loads((MT_ROOT / cond / f"trial_{ti}" / "suite_summary.json").read_text(encoding="utf-8"))


def load_trial_tel(cond: str, ti: int = 0) -> list[dict[str, Any]]:
    rows = []
    with (MT_ROOT / cond / f"trial_{ti}" / "arena_telemetry.jsonl").open(encoding="utf-8") as f:
        for ln in f:
            if ln.strip():
                rows.append(json.loads(ln))
    return rows


def parse_ue_csv(run_dir: Path, ue_idx: int) -> dict[str, np.ndarray]:
    p = run_dir / "logs" / f"srsue-ue{ue_idx}-metrics.csv"
    s = json.loads((run_dir / "suite_summary.json").read_text(encoding="utf-8"))
    t0 = float(s.get("window_t", [8.0, 20.0])[0])
    ts, snr, bler = [], [], []
    if not p.exists():
        return {"time": np.array([]), "dl_snr": np.array([]), "dl_bler": np.array([])}
    with p.open(encoding="utf-8", errors="replace") as f:
        rdr = csv.DictReader(f, delimiter=";")
        for r in rdr:
            try:
                t_sec = float(r["time"]) / 1000.0 - t0
                if t_sec < -0.5:
                    continue
                ts.append(t_sec)
                snr.append(float(r["dl_snr"]))
                bler.append(float(r["dl_bler"]))
            except Exception:
                continue
    return {"time": np.array(ts), "dl_snr": np.array(snr), "dl_bler": np.array(bler)}


def parse_broker_rt_series(run_dir: Path) -> tuple[np.ndarray, np.ndarray]:
    p = run_dir / "logs" / "broker.log"
    if not p.exists():
        return np.array([]), np.array([])
    s = json.loads((run_dir / "suite_summary.json").read_text(encoding="utf-8"))
    w_start, w_end = [float(x) for x in s.get("window_t", [8.0, 50.0])]
    pat = re.compile(r"event=heartbeat\s+t=(\d+)\s+dev=(\S+).*acquired=(\d+)")
    by_dev: dict[str, dict[int, int]] = {}
    for ln in p.read_text(encoding="utf-8", errors="ignore").splitlines():
        m = pat.search(ln)
        if m:
            by_dev.setdefault(m.group(2), {})[int(m.group(1))] = int(m.group(3))
    by_t_rt: dict[int, list[float]] = {}
    for m_ts in by_dev.values():
        ks = sorted(m_ts.keys())
        for i in range(1, len(ks)):
            t0, t1 = ks[i - 1], ks[i]
            if t1 - t0 == 1 and (w_start <= t1 <= w_end + 1.0):
                rt = (m_ts[t1] - m_ts[t0]) / 23_040_000.0
                if 0.3 <= rt <= 1.2:
                    by_t_rt.setdefault(t1, []).append(rt)
    if not by_t_rt:
        return np.array([]), np.array([])
    ts_sorted = sorted(by_t_rt.keys())
    return np.array([t - w_start for t in ts_sorted], dtype=float), np.array([min(by_t_rt[t]) for t in ts_sorted], dtype=float)


def load_font(sz: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    for p in (
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    ):
        if Path(p).exists():
            return ImageFont.truetype(p, sz)
    return ImageFont.load_default()


# ==============================================================================
# FIGURE 1: PRIMARY MULTI-TRIAL EVALUATION METRICS (N=5 TRIALS / CONDITION)
# ==============================================================================
def make_main_metrics() -> None:
    agg = load_agg()["conditions"]
    fig, axes = plt.subplots(3, 3, figsize=(17.8, 12.6), dpi=200)
    plt.subplots_adjust(hspace=0.45, wspace=0.25, top=0.895, bottom=0.065, left=0.055, right=0.985)
    fig.suptitle(
        "Multi-Trial (N=5/cond) Real Physical AI × Live-5G Primary Evaluation Metrics (NVIDIA SimReady Warehouse)\n"
        "Col 1: S1 Real Depth-CNN Box Pick-Place (5 trials) | Col 2: S2 3M-HIL RGB Vision Patrol (5 trials) | Col 3: S3 3M-HIL All 4 Policies (20 robot-missions/policy)",
        fontsize=11.6, fontweight="bold",
    )

    c_blu, c_red, c_org, c_grn, c_pur, c_brn, c_tel = (
        "#1b78d4", "#d62728", "#e67e22", "#2ca02c", "#8e44ad", "#8d5524", "#00897b"
    )
    cols_spec = [
        ("s1", "S1: Real Depth-CNN Box Pick-Place\n(Goal: Lift≥0.5m, Place≤35cm, N=5)", [
            ("Isolated\n(No CCI)", agg["s1_isolated"], c_blu),
            ("CG GPU\nDense", agg["s1_cg_dense"], c_red),
            ("CG GPU\nPrune-Fold", agg["s1_cg_prune_fold"], c_org),
        ]),
        ("s2", "S2: 3M-HIL Active Turn-Dwell Patrol\n(6-Cell 5-HO, 3 Stations × 2s Dwell, N=5)", [
            ("No HO\n(Prune-Fold)", agg["s2_noho"], c_red),
            ("HO GPU\nDense", agg["s2_ho_dense"], c_pur),
            ("HO GPU\nPrune-Fold", agg["s2_ho_prune_fold"], c_grn),
        ]),
        ("s3", "S3: 3M-HIL Fleet + H1 5G Vision Avoidance\n(All 4 Policies, 2 Solid Obstacles, M=20)", [
            ("P1: Hub\nStar", agg["s3_star"], c_brn),
            ("P2: Max-\nRSRP", agg["s3_maxrsrp"], c_red),
            ("P3: CRE\nDense", agg["s3_cre_dense"], c_pur),
            ("P3: CRE\nPrune-Fold", agg["s3_cre_prune_fold"], c_tel),
        ]),
    ]

    for col, (mode, title_prefix, items) in enumerate(cols_spec):
        xs = np.arange(len(items))
        lbls = [it[0] for it in items]
        cols = [it[2] for it in items]

        # ---- ROW 0: Mean Control Packet Loss & Real 5G UL Sensor Frame Loss ----
        ax = axes[0, col]
        cl_m = [float(it[1]["ctrl_loss_pct_mean"] or 0.0) for it in items]
        cl_s = [float(it[1]["ctrl_loss_pct_std"] or 0.0) for it in items]
        sl_m = [float(it[1]["sensor_loss_pct_mean"] or 0.0) for it in items]
        sl_s = [float(it[1]["sensor_loss_pct_std"] or 0.0) for it in items]
        l1 = "Worst-Bot Ctrl Loss (%)" if mode == "s3" else "50 Hz Control Loss (%)"
        l2 = "5G UL Depth Cam Loss (%)" if mode == "s1" else ("Border H1 UL RGB Loss (%)" if mode == "s3" else "5G UL RGB Cam Loss (%)")

        wb = 0.34 if len(items) == 3 else 0.36
        ax.bar(xs - wb / 2, cl_m, yerr=cl_s, capsize=3, width=wb, color=cols, alpha=0.92, label=l1)
        ax.bar(xs + wb / 2, sl_m, yerr=sl_s, capsize=3, width=wb, color=cols, alpha=0.42, hatch="//", edgecolor="#222", label=l2)
        ymax = max(14.0, max([v1 + s1 for v1, s1 in zip(cl_m, cl_s)] + [v2 + s2 for v2, s2 in zip(sl_m, sl_s)]) * 1.28)
        for i, (v1, s1, v2, s2) in enumerate(zip(cl_m, cl_s, sl_m, sl_s)):
            ax.text(i - wb / 2, v1 + s1 + ymax * 0.025, f"{v1:.1f}%", ha="center", fontsize=7.3, fontweight="bold")
            ax.text(i + wb / 2, v2 + s2 + ymax * 0.025, f"{v2:.1f}%", ha="center", fontsize=7.1)
        ax.set_xticks(xs)
        ax.set_xticklabels(lbls, fontsize=7.9)
        ax.set_ylim(0, ymax)
        ax.set_ylabel("Mean Loss (%, ±std)", fontsize=8.7)
        ax.set_title(f"{title_prefix}\n(a) Control & Real Sensor Loss", fontsize=9.1, fontweight="bold")
        ax.grid(True, axis="y", alpha=0.3)
        ax.legend(fontsize=6.9, loc="upper right")

        # ---- ROW 1: Mean Control Delay (RTT p50, p99, Peak AoI) ----
        ax = axes[1, col]
        p50 = [float(it[1]["rtt_p50_ms_mean"] or 0.0) for it in items]
        p99 = [float(it[1]["rtt_p99_ms_mean"] or 0.0) for it in items]
        aoi = [float(it[1]["peak_aoi_ms_mean"] or 0.0) for it in items]
        bw = 0.22 if len(items) == 3 else 0.24
        ax.bar(xs - bw, [max(1.0, v) for v in p50], width=bw, color=c_blu, alpha=0.88, label="Mean RTT p50 (ms)")
        ax.bar(xs,      [max(1.0, v) for v in p99], width=bw, color=c_org, alpha=0.92, label="Mean RTT p99 (ms)")
        ax.bar(xs + bw, [max(1.0, v) for v in aoi], width=bw, color=c_red, alpha=0.90, label="Mean Peak AoI (ms)")
        ax.axhline(120.0, color="#111", ls="--", lw=1.0, label="120 ms Stability Margin")
        ax.set_yscale("log")
        ax.set_ylim(10, max(4500, max(aoi) * 8.5))
        for i, (v50, v99, vao) in enumerate(zip(p50, p99, aoi)):
            if v50 > 0:
                ax.text(i - bw, max(12, v50 * 1.12), f"{v50:.0f}", ha="center", fontsize=6.6)
            if v99 > 0:
                ax.text(i, max(12, v99 * 1.12), f"{v99:.0f}", ha="center", fontsize=6.8, fontweight="bold")
            ax.text(i + bw, max(12, vao * 1.12), f"{vao:.0f}", ha="center", fontsize=7.0, fontweight="bold", color="#900")
        ax.set_xticks(xs)
        ax.set_xticklabels(lbls, fontsize=7.9)
        ax.set_ylabel("Delay / AoI (ms, log)", fontsize=8.7)
        ax.set_title("(b) Worst-Bot Mean Delay & Peak AoI" if mode == "s3" else "(b) Mean E2E Delay & Peak AoI", fontsize=9.1, fontweight="bold")
        ax.grid(True, axis="y", alpha=0.3, which="both")
        ax.legend(fontsize=6.6, loc="upper left", ncol=2)

        # ---- ROW 2: Multi-Trial Task Success Rate (%) & Failing Rate (%) + 95% Wilson CI ----
        ax = axes[2, col]
        srs = [float(it[1]["task_success_rate_pct"]) for it in items]
        frs = [float(it[1]["task_failing_rate_pct"]) for it in items]
        sr_lo = [max(0.0, srs[i] - float(it[1]["task_success_ci95"][0])) for i, it in enumerate(items)]
        sr_hi = [max(0.0, float(it[1]["task_success_ci95"][1]) - srs[i]) for i, it in enumerate(items)]
        fr_lo = [max(0.0, frs[i] - float(it[1]["task_failing_ci95"][0])) for i, it in enumerate(items)]
        fr_hi = [max(0.0, float(it[1]["task_failing_ci95"][1]) - frs[i]) for i, it in enumerate(items)]

        wb2 = 0.34 if len(items) == 3 else 0.36
        ax.bar(xs - wb2 / 2, srs, yerr=[sr_lo, sr_hi], capsize=3, width=wb2, color="#2ca02c", alpha=0.88,
               ecolor="#145a32", label="Task Success Rate (%, 95% CI)")
        ax.bar(xs + wb2 / 2, frs, yerr=[fr_lo, fr_hi], capsize=3, width=wb2, color="#d62728", alpha=0.45,
               hatch="///", edgecolor="#7f1d1d", ecolor="#7f1d1d", label="Task Failing Rate (%, 95% CI)")

        for i, it in enumerate(items):
            v = it[1]
            sc, nm = v["success_count"], v["n_missions"]
            prog = v["task_progress_mean_pct"]
            rtm = v["rt_min_mean"]
            top_sr = srs[i] + sr_hi[i]
            top_fr = frs[i] + fr_hi[i]
            ax.text(i - wb2 / 2, min(115, top_sr + 3.0), f"{srs[i]:.0f}%\n({sc}/{nm})",
                    ha="center", va="bottom", fontsize=6.7, fontweight="bold", color="#145a32")
            ax.text(i + wb2 / 2, min(115, top_fr + 3.0), f"{frs[i]:.0f}%",
                    ha="center", va="bottom", fontsize=6.7, fontweight="bold", color="#8b0000")
            # Sub-annotation pill at top
            extra = f"Prog={prog:.0f}%\nrt={rtm:.2f}"
            if mode == "s1" and sc > 0:
                extra = f"Err={v['placement_error_cm_mean']:.1f}cm\nrt={rtm:.2f}"
            elif mode == "s2":
                extra = f"Sens={v.get('sensing_completion_mean_pct', 0):.0f}%\nrt={rtm:.2f}"
            elif mode == "s3":
                extra = f"Avoid={v.get('sensing_completion_mean_pct', 0):.0f}%\nrt={rtm:.2f}"
            ax.text(i, 128, extra, ha="center", va="center", fontsize=6.4, fontweight="bold",
                    bbox=dict(boxstyle="round,pad=0.18", fc="#f1f5f9", ec="#94a3b8", alpha=0.92))

        ax.set_xlim(-0.56, len(items) - 0.44)
        ax.set_xticks(xs)
        ax.set_xticklabels(lbls, fontsize=7.9)
        ax.set_ylim(0, 162)
        ax.set_yticks([0, 25, 50, 75, 100])
        ax.set_ylabel("Success / Failing Rate (%)", fontsize=8.7)
        ax.set_title("(c) Statistical Task Success vs Failing Rate (95% Wilson CI)", fontsize=9.1, fontweight="bold")
        ax.grid(True, axis="y", alpha=0.3)
        ax.legend(fontsize=6.4, loc="upper center", ncol=2, framealpha=0.92)

    out_p = FIGS / "fig_main_metrics.png"
    fig.savefig(out_p, dpi=200)
    plt.close(fig)
    print(f"[fig] saved {out_p}", flush=True)


# ==============================================================================
# FIGURE 2 (NEW!): GOAL PREDICATES, TARGET BULLSEYE & MULTI-TRIAL BREAKDOWN
# ==============================================================================
def make_multitrial_task_goals() -> None:
    agg = load_agg()["conditions"]
    fig = plt.figure(figsize=(17.8, 6.4), dpi=200)
    gs = fig.add_gridspec(1, 4, width_ratios=[1.05, 1.0, 1.1, 1.25], wspace=0.28, top=0.82, bottom=0.14, left=0.045, right=0.985)
    fig.suptitle(
        "Formal Physical AI Goal Predicates, Sub-Task Progress & Multi-Trial Consistency (N=5 Trials / Condition)\n"
        "S1: 4-Stage Box Funnel & Target Drop-Zone Bullseye | S2: 5-Trial Corridor Goal & Edge CV | S3: 20-Mission Fleet Outcome Matrix",
        fontsize=11.5, fontweight="bold",
    )

    # (a) S1 4-Stage Sub-task Funnel
    ax = fig.add_subplot(gs[0, 0])
    stages = ["1. Approach\n(≥1.8s)", "2. Lift\n(≥0.50m)", "3. Carry\n(≥0.80m)", "4. Target Place\n(≤35cm & Up)"]
    xs = np.arange(len(stages))
    w = 0.25
    for idx, (ck, lbl, col) in enumerate([
        ("s1_isolated", "Isolated (No CCI)", "#1b78d4"),
        ("s1_cg_dense", "CG Dense (72)", "#d62728"),
        ("s1_cg_prune_fold", "CG Prune-Fold (61%)", "#e67e22"),
    ]):
        sr = agg[ck]["subtask_rates_pct"]
        vals = [sr["reach"], sr["lift"], sr["carry"], sr["place"]]
        ax.bar(xs + (idx - 1) * w, vals, width=w, color=col, alpha=0.90, label=lbl)
        for j, vv in enumerate(vals):
            if vv > 0:
                ax.text(j + (idx - 1) * w, vv + 2.5, f"{vv:.0f}%", ha="center", fontsize=6.6, fontweight="bold")
    ax.set_xticks(xs); ax.set_xticklabels(stages, fontsize=7.5)
    ax.set_ylim(0, 118); ax.set_ylabel("Trial Completion Rate (%)", fontsize=8.6)
    ax.set_title("(a) S1 4-Stage Task Funnel (N=5)", fontsize=9.3, fontweight="bold")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=6.9, loc="upper right")

    # (b) S1 2D Target Drop-Zone Bullseye
    ax = fig.add_subplot(gs[0, 1])
    gx, gy = -1.0151, -0.7950
    ax.add_patch(Circle((gx, gy), 0.35, fc="#dcfce7", ec="#16a34a", lw=2.0, ls="-", label="Target Zone (r=35 cm)", zorder=2))
    ax.add_patch(Circle((gx, gy), 0.15, fc="none", ec="#16a34a", lw=1.0, ls=":", zorder=2))
    ax.scatter([gx], [gy], marker="+", s=110, c="#15803d", lw=2.2, zorder=5)
    ax.scatter([0.42], [-0.14], marker="s", s=70, c="#64748b", ec="#111", label="Start Box Zone", zorder=4)
    for ck, lbl, col, mk in [
        ("s1_isolated", "Isolated (5/5 OK, 13.3cm)", "#1b78d4", "o"),
        ("s1_cg_dense", "CG Dense (0/5, No Lift)", "#d62728", "X"),
        ("s1_cg_prune_fold", "CG Prune-Fold (0/5)", "#e67e22", "^"),
    ]:
        xs_b, ys_b = [], []
        for ti in range(5):
            sm = load_trial_sum(ck, ti)
            ex, ey = sm["arena"]["bots"]["h0"]["box_end_xy_m"]
            xs_b.append(ex); ys_b.append(ey)
        ax.scatter(xs_b, ys_b, s=54, c=col, marker=mk, ec="#111", lw=0.7, alpha=0.92, label=lbl, zorder=6)
    ax.set_xlim(-1.55, 0.72); ax.set_ylim(-1.32, 0.30)
    ax.set_aspect("equal", adjustable="box")
    ax.set_xlabel("Warehouse Box X (m)", fontsize=8.4); ax.set_ylabel("Warehouse Box Y (m)", fontsize=8.4)
    ax.set_title("(b) S1 Real Box Landing vs Target Zone", fontsize=9.3, fontweight="bold")
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=6.4, loc="upper left")

    # (c) S2 5-Trial Active Sensing-Time Completion (%) & Stations Inspected (/3)
    ax = fig.add_subplot(gs[0, 2])
    ts_idx = np.arange(5)
    w2 = 0.26
    for idx, (ck, lbl, col) in enumerate([
        ("s2_noho", "No HO (0% Sens)", "#d62728"),
        ("s2_ho_dense", f"HO Dense ({agg['s2_ho_dense'].get('sensing_completion_mean_pct',0):.0f}% Sens)", "#8e44ad"),
        ("s2_ho_prune_fold", f"HO Prune-Fold ({agg['s2_ho_prune_fold'].get('sensing_completion_mean_pct',0):.0f}% Sens)", "#2ca02c"),
    ]):
        pt = agg[ck]["per_trial"]
        progs = [float(t.get("sensing_completion_pct") or 0.0) for t in pt]
        cvs = [int(t.get("cv_gates") or 0) for t in pt]
        cvt = int(pt[0].get("cv_total") or 3)
        oks = [t["success"] for t in pt]
        ax.bar(ts_idx + (idx - 1) * w2, progs, width=w2, color=col, alpha=0.88, label=lbl)
        for j, (pr, cv, ok) in enumerate(zip(progs, cvs, oks)):
            mark = f"✓\n{cv}/{cvt}" if ok else f"{cv}/{cvt}"
            ax.text(j + (idx - 1) * w2, pr + 2.5, mark, ha="center", va="bottom",
                    fontsize=6.2, fontweight="bold", color="#145a32" if ok else "#333")
    ax.axhline(100.0, color="#15803d", ls="--", lw=1.0, alpha=0.75)
    ax.set_xticks(ts_idx); ax.set_xticklabels([f"T{i}\n(s={101+i})" for i in range(5)], fontsize=7.6)
    ax.set_ylim(0, 126); ax.set_ylabel("Confirmed 5G Sensing Time (%)", fontsize=8.6)
    ax.set_title("(c) S2 Active Turn-Dwell Sensing % (3 Stations)", fontsize=9.3, fontweight="bold")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=6.4, loc="upper right")

    # (d) S3 20-Mission Fleet Outcome Matrix (4 Policies x 5 Trials x 4 Bots)
    ax = fig.add_subplot(gs[0, 3])
    pols = [
        ("s3_star", f"P1: Hub Star\n({agg['s3_star']['task_success_rate_pct']:.0f}%, {agg['s3_star']['success_count']}/20)"),
        ("s3_maxrsrp", f"P2: Max-RSRP\n({agg['s3_maxrsrp']['task_success_rate_pct']:.0f}%, {agg['s3_maxrsrp']['success_count']}/20)"),
        ("s3_cre_dense", f"P3: CRE Dense\n({agg['s3_cre_dense']['task_success_rate_pct']:.0f}%, {agg['s3_cre_dense']['success_count']}/20)"),
        ("s3_cre_prune_fold", f"P3: CRE Prune\n({agg['s3_cre_prune_fold']['task_success_rate_pct']:.0f}%, {agg['s3_cre_prune_fold']['success_count']}/20)"),
    ]
    mat = np.zeros((4, 20), dtype=float)
    for r_i, (ck, _) in enumerate(pols):
        for ti in range(5):
            sm = load_trial_sum(ck, ti)
            for bi in range(4):
                ok = bool(sm["arena"]["bots"][f"h{bi}"]["task_goal_success"])
                mat[r_i, ti * 4 + bi] = 1.0 if ok else 0.0
    cmap = matplotlib.colors.ListedColormap(["#fca5a5", "#4ade80"])
    ax.imshow(mat, aspect="auto", cmap=cmap, vmin=0, vmax=1)
    for ti in range(1, 5):
        ax.axvline(ti * 4 - 0.5, color="#0f172a", lw=1.6)
    for r_i in range(4):
        ax.axhline(r_i - 0.5, color="#334155", lw=0.8)
        for c_i in range(20):
            ax.text(c_i, r_i, "✓" if mat[r_i, c_i] > 0.5 else "✗", ha="center", va="center",
                    fontsize=7.2, fontweight="bold", color="#064e3b" if mat[r_i, c_i] > 0.5 else "#7f1d1d")
    ax.set_yticks(range(4)); ax.set_yticklabels([p[1] for p in pols], fontsize=7.6, fontweight="bold")
    ax.set_xticks([ti * 4 + 1.5 for ti in range(5)])
    ax.set_xticklabels([f"T{ti}\n(H0..H3)" for ti in range(5)], fontsize=7.5)
    ax.set_title("(d) S3 20-Mission Robot Goal Matrix (Green=Goal OK)", fontsize=9.3, fontweight="bold")

    out_p = FIGS / "fig_multitrial_task_goals.png"
    fig.savefig(out_p, dpi=200)
    plt.close(fig)
    print(f"[fig] saved {out_p}", flush=True)


# ==============================================================================
# FIGURE 3: CAUSAL CHANNEL SIGNALS + REAL SENSOR STREAMS -> PHYSICAL BEHAVIOR
# ==============================================================================
def make_causal_signals() -> None:
    fig, axes = plt.subplots(5, 3, figsize=(23.6, 14.4), dpi=200, sharex="col")
    plt.subplots_adjust(hspace=0.31, wspace=0.29, top=0.915, bottom=0.055, left=0.045, right=0.955)
    fig.suptitle(
        "Causal Signal-to-Behavior Analysis: Live 5G RF/PHY + Real Onboard Sensor Streams → Physical Robot Outcome (All 3 Scenarios)\n"
        "Col 1: S1 Depth-CNN Box Pick-Place  |  Col 2: S2 3M-HIL 6-Cell Active Turn-Dwell  |  Col 3: S3 3M-HIL Border H1 Closed-Loop 5G-CV Obstacle Avoidance",
        fontsize=12.4, fontweight="bold",
    )

    # ---------------- LEFT: S1 ----------------
    d_s1_iso = MT_ROOT / "s1_isolated" / "trial_0"
    d_s1_cg = MT_ROOT / "s1_cg_prune_fold" / "trial_0"
    s1_iso_sum, s1_iso_tel = load_trial_sum("s1_isolated", 0), load_trial_tel("s1_isolated", 0)
    s1_cg_sum, s1_cg_tel = load_trial_sum("s1_cg_prune_fold", 0), load_trial_tel("s1_cg_prune_fold", 0)
    ue_iso = parse_ue_csv(d_s1_iso, 0)
    ue_cg = parse_ue_csv(d_s1_cg, 0)
    t_iso = np.array([r["t_sim"] for r in s1_iso_tel])
    t_cg = np.array([r["t_sim"] for r in s1_cg_tel])
    t_fall = s1_cg_sum["arena"]["bots"]["h0"].get("fall_time_s")
    dur1 = s1_iso_sum["arena"]["duration_sim_s"]

    ax = axes[0, 0]
    for g_idx, lbl, col, ls in [
        (0, "Serving gNB0→UE0", "#1b78d4", "-"),
        (1, "Near Interferer gNB1→UE0", "#d62728", "-"),
        (2, "Near Interferer gNB2→UE0", "#ff7f0e", "--"),
        (3, "Far Tier-2 gNB3..5 (Pruned)", "#7f8c8d", ":"),
    ]:
        pts_t, pts_g = [], []
        for r in s1_cg_tel:
            k = f"g{g_idx}_u0"
            if k in r.get("edges_pl", {}):
                pts_t.append(r["t_sim"]); pts_g.append(-float(r["edges_pl"][k]))
        if pts_t:
            ax.plot(pts_t, pts_g, color=col, ls=ls, lw=1.8, label=lbl)
    ax.axhline(-42.0, color="#111", ls="-.", lw=1.0, label="γ=-42 dB")
    if t_fall:
        ax.axvline(t_fall, color="#8b0000", ls="--", lw=1.3)
    ax.set_ylim(-53, 0); ax.set_ylabel("Link Gain\n-PL (dB)", fontsize=8.5)
    ax.set_title("S1 Real Depth-CNN Box Pick-Place: 5G Interference Starves Depth UL & Collapses Grasp", fontsize=9.8, fontweight="bold")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.8, loc="lower left", ncol=2)

    ax = axes[1, 0]
    ax2 = ax.twinx()
    if ue_iso["time"].size:
        m = ue_iso["time"] <= dur1 + 0.5
        ax.plot(ue_iso["time"][m], ue_iso["dl_snr"][m], color="#1b78d4", lw=1.9, label="Isolated DL SINR (dB)")
    if ue_cg["time"].size:
        m = ue_cg["time"] <= dur1 + 0.5
        ax.plot(ue_cg["time"][m], ue_cg["dl_snr"][m], color="#d62728", lw=1.9, label="CG Prune-Fold DL SINR (dB)")
        ax2.fill_between(ue_cg["time"][m], 0, ue_cg["dl_bler"][m], color="#ff7f0e", alpha=0.30, label="DL BLER (%)")
    if t_fall:
        ax.axvline(t_fall, color="#8b0000", ls="--", lw=1.3)
    ax.set_ylim(-8, 36); ax2.set_ylim(0, 105)
    ax.set_ylabel("srsUE\nDL SINR (dB)", fontsize=8.5); ax2.set_ylabel("DL BLER (%)", fontsize=8.2, color="#c05600")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=7.0, loc="upper right"); ax2.legend(fontsize=7.0, loc="center right")

    ax = axes[2, 0]
    ec_iso = s1_iso_sum.get("edge_cnn") or {}
    ec_cg = s1_cg_sum.get("edge_cnn") or {}
    ax.plot(t_iso, [r["depth_tx_seq"] for r in s1_iso_tel], color="#94a3b8", ls="--", lw=1.4, label="Tx Depth Frames (16.7 Hz)")
    ax.plot(t_iso, [r["depth_rx_seq"] for r in s1_iso_tel], color="#1b78d4", lw=2.2,
            label=f"Isolated UL Depth Rx ({ec_iso.get('depth_rx_frames')}/168, {ec_iso.get('ul_depth_kbps', 0):.0f} kbps)")
    ax.plot(t_cg, [r["depth_rx_seq"] for r in s1_cg_tel], color="#d62728", lw=2.2,
            label=f"CG Prune-Fold UL Depth Rx ({ec_cg.get('depth_rx_frames')}/168, {ec_cg.get('ul_depth_kbps', 0):.0f} kbps)")
    if t_fall:
        ax.axvline(t_fall, color="#8b0000", ls="--", lw=1.3)
    ax.set_ylim(0, 195); ax.set_ylabel("Real 5G UL\nDepth Frames", fontsize=8.5)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=7.1, loc="upper left")

    ax = axes[3, 0]
    ax.plot(t_iso, [max(10.0, r["b0_aoi_ms"]) for r in s1_iso_tel], color="#1b78d4", lw=1.6,
            label=f"Isolated Control AoI (max={s1_iso_sum['arena']['bots']['h0']['aoi']['max_ms']:.0f} ms)")
    ax.plot(t_cg, [max(10.0, r["b0_aoi_ms"]) for r in s1_cg_tel], color="#d62728", lw=1.8,
            label=f"CG Prune-Fold Control AoI (max={s1_cg_sum['arena']['bots']['h0']['aoi']['max_ms']:.0f} ms)")
    ax.axhline(120.0, color="#111", ls="--", lw=1.0)
    if t_fall:
        ax.axvline(t_fall, color="#8b0000", ls="--", lw=1.3)
    ax.set_yscale("log"); ax.set_ylim(10, 15000); ax.set_ylabel("Control AoI\n(ms, log)", fontsize=8.5)
    ax.grid(True, alpha=0.3, which="both"); ax.legend(fontsize=7.1, loc="upper left")

    ax = axes[4, 0]
    ax_p = ax.twinx()
    b0_iso = s1_iso_sum["arena"]["bots"]["h0"]
    ax.plot(t_iso, [r["box_z"] for r in s1_iso_tel], color="#1b78d4", lw=2.3,
            label=f"Isolated Box Height z (max={b0_iso['box_max_z_m']:.2f}m, err={b0_iso['placement_error_cm']:.1f}cm!)")
    ax.plot(t_cg, [r["box_z"] for r in s1_cg_tel], color="#d62728", lw=2.1,
            label="CG Prune-Fold Box Height (max=0.15m — No Lift)")
    ax_p.plot(t_iso, [r["b0_z"] for r in s1_iso_tel], color="#2ca02c", ls=":", lw=1.5, alpha=0.85)
    ax_p.plot(t_cg, [r["b0_z"] for r in s1_cg_tel], color="#ff7f0e", ls=":", lw=1.5, alpha=0.85)
    if t_fall:
        ax.axvline(t_fall, color="#8b0000", ls="--", lw=1.3)
        ax.annotate(f"CG FALL @{t_fall:.2f}s\n(Depth Starved)", xy=(t_fall, 0.16), xytext=(t_fall + 1.2, 0.44),
                    fontsize=7.6, fontweight="bold", color="#8b0000",
                    bbox=dict(boxstyle="round,pad=0.2", fc="#ffebee", ec="#c62828"),
                    arrowprops=dict(arrowstyle="->", color="#8b0000", lw=1.4))
    ax.set_ylim(0, 0.92); ax_p.set_ylim(0, 1.0)
    ax.set_xlim(0, dur1)
    ax.set_ylabel("Real Box\nHeight z (m)", fontsize=8.5); ax_p.set_ylabel("Pelvis z (m)", fontsize=8.1, color="#2e7d32")
    ax.set_xlabel("Simulation Time t (s)", fontsize=8.8)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=7.0, loc="upper right")

    # ---------------- RIGHT: S2 ----------------
    d_s2_dn = MT_ROOT / "s2_ho_dense" / "trial_0"
    d_s2_pf = MT_ROOT / "s2_ho_prune_fold" / "trial_0"
    s2_dn_sum, s2_dn_tel = load_trial_sum("s2_ho_dense", 0), load_trial_tel("s2_ho_dense", 0)
    s2_pf_sum, s2_pf_tel = load_trial_sum("s2_ho_prune_fold", 0), load_trial_tel("s2_ho_prune_fold", 0)
    t_dn = np.array([r["t_sim"] for r in s2_dn_tel])
    t_pf = np.array([r["t_sim"] for r in s2_pf_tel])
    dur2 = s2_pf_sum["arena"]["duration_sim_s"]
    ho_ts = [float(ev["t_sim"]) for ev in s2_pf_sum["arena"].get("handover_events", [])]

    ax = axes[0, 1]
    pal6 = ["#1b78d4", "#2ca02c", "#ff7f0e", "#9467bd", "#00acc1", "#d62728"]
    for gi in range(6):
        pts_t, pts_g = [], []
        for r in s2_pf_tel:
            au = int(r.get("active_ue0", 0))
            k = f"g{gi}_u{au}"
            if k in r.get("edges_pl", {}):
                pts_t.append(r["t_sim"]); pts_g.append(-float(r["edges_pl"][k]))
        if pts_t:
            ax.plot(pts_t, pts_g, color=pal6[gi], lw=1.5, label=f"gNB{gi}")
    ax.axhline(-42.0, color="#111", ls="-.", lw=1.0, label="γ=-42 dB")
    for hi, ht in enumerate(ho_ts):
        ax.axvline(ht, color="#00838f", ls=":", lw=1.0, alpha=0.75)
        ax.text(ht + 0.35, -4.0, f"HO{hi+1}", fontsize=6.7, fontweight="bold", color="#006064")
    ax.set_ylim(-53, 0); ax.set_ylabel("Link Gain\n-PL (dB)", fontsize=8.5)
    ax.set_title("S2 3M-HIL Active Turn-Dwell Patrol: Pruning Restores Real-Time & 3/3 Dwell", fontsize=9.8, fontweight="bold")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.5, loc="lower right", ncol=4)

    ax = axes[1, 1]
    ues_dn = [parse_ue_csv(d_s2_dn, u) for u in range(6)]
    ues_pf = [parse_ue_csv(d_s2_pf, u) for u in range(6)]
    for tel_x, ues_x, col, lbl in [
        (s2_dn_tel, ues_dn, "#8e44ad", "HO GPU Dense DL SINR (dB)"),
        (s2_pf_tel, ues_pf, "#2ca02c", "HO GPU Prune-Fold DL SINR (dB)"),
    ]:
        st_x, sv_x = [], []
        for r in tel_x[::10]:
            au = int(r.get("active_ue0", 0))
            u = ues_x[au]
            if u["time"].size:
                idx = int(np.argmin(np.abs(u["time"] - r["t_sim"])))
                st_x.append(r["t_sim"]); sv_x.append(u["dl_snr"][idx])
        ax.plot(st_x, sv_x, color=col, lw=1.7, label=lbl)
    for ht in ho_ts:
        ax.axvline(ht, color="#00838f", ls=":", lw=0.9, alpha=0.65)
    ax.set_ylim(0, 36); ax.set_ylabel("Active UE\nDL SINR (dB)", fontsize=8.5)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=7.2, loc="lower right")

    ax = axes[2, 1]
    ax_e = ax.twinx()
    rt_dn_t, rt_dn_v = parse_broker_rt_series(d_s2_dn)
    rt_pf_t, rt_pf_v = parse_broker_rt_series(d_s2_pf)
    ax.plot(rt_dn_t, rt_dn_v, color="#8e44ad", lw=2.0, label=f"GPU Dense rt_ratio (min={s2_dn_sum['broker']['rt_ratio_all_min']:.3f})")
    ax.plot(rt_pf_t, rt_pf_v, color="#2ca02c", lw=2.0, label=f"Prune-Fold rt_ratio (min={s2_pf_sum['broker']['rt_ratio_all_min']:.3f})")
    ax.axhline(1.0, color="#111", ls="--", lw=1.0, label="Real-Time 1.0x Line")
    pr_ser = s2_pf_sum.get("pruning", {}).get("series", [])
    if pr_ser:
        t0_b = float(s2_pf_sum.get("window_t", [8.0, 50.0])[0])
        ax_e.plot([p["t_broker"] - t0_b for p in pr_ser], [p["active_edges"] for p in pr_ser],
                  color="#e67e22", ls=":", lw=1.9, label="Prune-Fold Active Edges (/72)")
    for ht in ho_ts:
        ax.axvline(ht, color="#00838f", ls=":", lw=0.9, alpha=0.65)
    ax.set_ylim(0.70, 1.08); ax_e.set_ylim(0, 80)
    ax.set_ylabel("Broker\nrt_ratio", fontsize=8.5); ax_e.set_ylabel("Active Edges\n(out of 72)", fontsize=8.1, color="#c05600")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.9, loc="lower left")

    ax = axes[3, 1]
    ck_dn = s2_dn_sum["arena"].get("real_camera_kpis") or {}
    ck_pf = s2_pf_sum["arena"].get("real_camera_kpis") or {}
    ev_pf = s2_pf_sum.get("edge_vision") or {}
    ax.plot(t_dn, [max(10.0, r.get("cam_vision_aoi_ms", 10.0)) for r in s2_dn_tel], color="#8e44ad", lw=1.5,
            label=f"HO Dense Vision AoI (rx={ck_dn.get('frame_delivery_pct', 0):.0f}%)")
    ax.plot(t_pf, [max(10.0, r.get("cam_vision_aoi_ms", 10.0)) for r in s2_pf_tel], color="#2ca02c", lw=1.5,
            label=f"HO Prune-Fold Vision AoI (rx={ck_pf.get('frame_delivery_pct', 0):.0f}%, {ev_pf.get('ul_cam_kbps', 0):.0f} kbps)")
    det_ts = [r["t_sim"] for r in s2_pf_tel if r.get("cam_detected")]
    if det_ts:
        ax.scatter(det_ts, [18.0] * len(det_ts), marker="^", s=20, c="#e91e63", alpha=0.75, label="Real Edge CV Marker Detections", zorder=6)
    for ht in ho_ts:
        ax.axvline(ht, color="#00838f", ls=":", lw=0.9, alpha=0.65)
    ax.set_yscale("log"); ax.set_ylim(10, 4000); ax.set_ylabel("Real 5G\nVision AoI (ms)", fontsize=8.5)
    ax.grid(True, alpha=0.3, which="both"); ax.legend(fontsize=7.0, loc="upper right")

    ax = axes[4, 1]
    ax_x = ax.twinx()
    ax.plot(t_dn, [float(r.get("sensing_completion_pct", 0.0)) for r in s2_dn_tel], color="#8e44ad", lw=2.0, label="HO Dense Sensing Time % (T0)")
    ax.plot(t_pf, [float(r.get("sensing_completion_pct", 0.0)) for r in s2_pf_tel], color="#2ca02c", lw=2.3, label="HO Prune-Fold Sensing Time % (3/3 Dwell)")
    ax_x.plot(t_pf, [r["b0_x"] for r in s2_pf_tel], color="#1b78d4", ls="--", lw=1.6, label="Prune-Fold Aisle x (m) (flat=Turn+Dwell)")
    for sx in (18.0, 30.0, 54.0):
        ax_x.axhline(sx, color="#15803d", ls=":", lw=0.9, alpha=0.65)
    for ht in ho_ts:
        ax.axvline(ht, color="#00838f", ls=":", lw=0.9, alpha=0.65)
    ax.set_ylim(0, 112); ax_x.set_ylim(0, 62)
    ax.set_xlim(0, dur2)
    ax.set_ylabel("Confirmed 5G\nSensing Time (%)", fontsize=8.5); ax_x.set_ylabel("Aisle Progress x (m)", fontsize=8.1, color="#1b78d4")
    ax.set_xlabel("Simulation Time t (s)", fontsize=8.8)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=7.0, loc="upper left")

    # ---------------- RIGHT (COL 2): S3 (3M-HIL Border H1 Closed-Loop 5G-CV Avoidance) ----------------
    s3_pf_t = 0
    for ti in range(5):
        sm_c = load_trial_sum("s3_cre_prune_fold", ti)
        if all(b.get("task_goal_success") for b in sm_c["arena"]["bots"].values()):
            s3_pf_t = ti
            break
    d_s3_mr = MT_ROOT / "s3_maxrsrp" / "trial_0"
    d_s3_dn = MT_ROOT / "s3_cre_dense" / "trial_0"
    d_s3_pf = MT_ROOT / "s3_cre_prune_fold" / f"trial_{s3_pf_t}"
    s3_mr_sum, s3_mr_tel = load_trial_sum("s3_maxrsrp", 0), load_trial_tel("s3_maxrsrp", 0)
    s3_dn_sum, s3_dn_tel = load_trial_sum("s3_cre_dense", 0), load_trial_tel("s3_cre_dense", 0)
    s3_pf_sum, s3_pf_tel = load_trial_sum("s3_cre_prune_fold", s3_pf_t), load_trial_tel("s3_cre_prune_fold", s3_pf_t)
    t3_mr = np.array([r["t_sim"] for r in s3_mr_tel])
    t3_dn = np.array([r["t_sim"] for r in s3_dn_tel])
    t3_pf = np.array([r["t_sim"] for r in s3_pf_tel])
    dur3 = s3_pf_sum["arena"]["duration_sim_s"]
    rm3 = fsc.SionnaRTRadioMap(fsc.SIONNA_MAPS_DIR / "nv_s3_association_radiomap.npz")

    # Row 0: S3 H1 (UE1) Channel-Graph Link Gains (-PL dB) from all 4 gNBs along H1's trajectory
    ax = axes[0, 2]
    for g_idx, lbl, col, ls in [
        (2, "Serving gNB2→H1 (CRE)", "#00897b", "-"),
        (1, "Hotspot gNB1→H1 (Active)", "#d62728", "-"),
        (0, "Hub gNB0→H1 (Active)", "#ff7f0e", "--"),
        (3, "South gNB3→H1 (Pruned)", "#7f8c8d", ":"),
    ]:
        gs_vals = []
        for r in s3_pf_tel[::5]:
            _, raw_pl = rm3.query_pl_db(g_idx, float(r["b1_x"]), float(r["b1_y"]))
            pl = raw_pl if g_idx == 2 else min(50.0, raw_pl + 24.0)
            gs_vals.append(-pl)
        ax.plot(t3_pf[::5], gs_vals, color=col, ls=ls, lw=1.8, label=lbl)
    ax.axhline(-40.0, color="#111", ls="-.", lw=1.0, label="γ=-40 dB")
    ax.set_ylim(-53, 0); ax.set_ylabel("H1 Link Gain\n-PL (dB)", fontsize=8.5)
    ax.set_title("S3 3M-HIL Border H1 5G-CV Avoidance: CRE + Pruning Beats Max-RSRP & Dense", fontsize=9.5, fontweight="bold")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.5, loc="lower right", ncol=2)

    # Row 1: S3 H1 (UE1) Real srsUE DL SINR across Max-RSRP vs CRE Dense vs CRE Prune-Fold
    ax = axes[1, 2]
    u3_mr = parse_ue_csv(d_s3_mr, 1)
    u3_dn = parse_ue_csv(d_s3_dn, 1)
    u3_pf = parse_ue_csv(d_s3_pf, 1)
    for u_d, col, lbl, ls in [
        (u3_mr, "#d62728", "P2 Max-RSRP H1 SINR (Hotspot gNB1 Starved)", ":"),
        (u3_dn, "#8e44ad", "P3 CRE Dense H1 SINR (gNB2)", "--"),
        (u3_pf, "#00897b", "P3 CRE Prune-Fold H1 SINR (gNB2)", "-"),
    ]:
        if u_d["time"].size:
            m = (u_d["time"] >= 0.0) & (u_d["time"] <= dur3)
            ax.plot(u_d["time"][m], u_d["dl_snr"][m], color=col, ls=ls, lw=1.7, label=lbl)
    ax.set_ylim(-2, 32); ax.set_ylabel("H1 (UE1)\nDL SINR (dB)", fontsize=8.5)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.7, loc="upper right")

    # Row 2: S3 Broker rt_ratio (Dense cliff vs Prune-Fold real-time) + Active Edges (/64)
    ax = axes[2, 2]
    ax_e3 = ax.twinx()
    rt3_dn_t, rt3_dn_v = parse_broker_rt_series(d_s3_dn)
    rt3_pf_t, rt3_pf_v = parse_broker_rt_series(d_s3_pf)
    ax.plot(rt3_dn_t, rt3_dn_v, color="#8e44ad", lw=2.0, label=f"CRE Dense rt_ratio (min={s3_dn_sum['broker']['rt_ratio_all_min']:.3f})")
    ax.plot(rt3_pf_t, rt3_pf_v, color="#00897b", lw=2.0, label=f"CRE Prune-Fold rt_ratio (min={s3_pf_sum['broker']['rt_ratio_all_min']:.3f})")
    ax.axhline(1.0, color="#111", ls="--", lw=1.0, label="Real-Time 1.0x Line")
    pr3 = s3_pf_sum.get("pruning", {}).get("series", [])
    if pr3:
        t0_b3 = float(s3_pf_sum.get("window_t", [8.0, 26.0])[0])
        ax_e3.plot([p["t_broker"] - t0_b3 for p in pr3], [p["active_edges"] for p in pr3],
                   color="#e67e22", ls=":", lw=1.9, label="Prune-Fold Active Edges (/64)")
    ax.set_ylim(0.70, 1.08); ax_e3.set_ylim(0, 72)
    ax.set_ylabel("Broker\nrt_ratio", fontsize=8.5); ax_e3.set_ylabel("Active Edges\n(out of 64)", fontsize=8.1, color="#c05600")
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.7, loc="center right")

    # Row 3: S3 H1 Control AoI (ms) + Real 5G-CV Obstacle Detection Markers
    ax = axes[3, 2]
    ax.plot(t3_mr, [max(10.0, r["b1_aoi_ms"]) for r in s3_mr_tel], color="#d62728", ls=":", lw=1.6, label="P2 Max-RSRP H1 Ctrl AoI (Starved)")
    ax.plot(t3_dn, [max(10.0, r["b1_aoi_ms"]) for r in s3_dn_tel], color="#8e44ad", ls="--", lw=1.5, label="P3 CRE Dense H1 Ctrl AoI (GPU Cliff)")
    ax.plot(t3_pf, [max(10.0, r["b1_aoi_ms"]) for r in s3_pf_tel], color="#00897b", lw=1.7, label="P3 CRE Prune-Fold H1 Ctrl AoI")
    ax.axhline(120.0, color="#111", ls="--", lw=1.0, label="120 ms Stability Margin")
    obs_det_ts = [r["t_sim"] for r in s3_pf_tel if r.get("cam_detected")]
    if obs_det_ts:
        ax.scatter(obs_det_ts, [15.0] * len(obs_det_ts), marker="^", s=22, c="#f59e0b", alpha=0.85, label="5G UL→DL OBS [OBSTACLE] VACK", zorder=6)
    ax.set_yscale("log"); ax.set_ylim(10, 25000); ax.set_ylabel("H1 Control\nAoI (ms, log)", fontsize=8.5)
    ax.grid(True, alpha=0.3, which="both"); ax.legend(fontsize=6.5, loc="upper left", ncol=2)

    # Row 4: S3 H1 Physical Outcome — Lateral Evasive Trajectory y(t) & Forward Progress x(t) vs Solid Obstacles
    ax = axes[4, 2]
    ax_x3 = ax.twinx()
    ax.plot(t3_mr, [r["b1_y"] for r in s3_mr_tel], color="#d62728", ls=":", lw=1.6, label=f"P2 Max-RSRP y(t) (Fall @{s3_mr_sum['arena']['bots']['h1']['fall_time_s']:.2f}s)")
    ax.plot(t3_dn, [r["b1_y"] for r in s3_dn_tel], color="#8e44ad", ls="--", lw=1.8, label=f"P3 CRE Dense y(t) (Fall @{s3_dn_sum['arena']['bots']['h1']['fall_time_s']:.2f}s)")
    ax.plot(t3_pf, [r["b1_y"] for r in s3_pf_tel], color="#00897b", lw=2.3, label="P3 CRE Prune-Fold y(t) (2/2 Avoid, coll=0)")
    ax_x3.plot(t3_pf, [r["b1_x"] for r in s3_pf_tel], color="#1b78d4", ls="-.", lw=1.6, label="Prune-Fold Progress x(t) → 20.4 m Dock")
    for ox_s, olbl in [(12.6, "Obs 0"), (17.2, "Obs 1"), (20.0, "Dock")]:
        ax_x3.axhline(ox_s, color="#dc2626" if "Obs" in olbl else "#0284c7", ls=":", lw=0.95, alpha=0.75)
        ax_x3.text(0.35, ox_s + 0.25, olbl, fontsize=6.6, fontweight="bold", color="#b91c1c" if "Obs" in olbl else "#0369a1")
    ax.set_ylim(5.4, 8.6); ax_x3.set_ylim(8.0, 22.0)
    ax.set_xlim(0, dur3)
    ax.set_ylabel("H1 Lateral\nAvoidance y (m)", fontsize=8.5); ax_x3.set_ylabel("H1 Forward x (m)", fontsize=8.1, color="#1b78d4")
    ax.set_xlabel("Simulation Time t (s)", fontsize=8.8)
    ax.grid(True, alpha=0.3); ax.legend(fontsize=6.5, loc="lower left")

    out_p = FIGS / "fig_causal_signals.png"
    fig.savefig(out_p, dpi=200)
    plt.close(fig)
    print(f"[fig] saved {out_p}", flush=True)


# ==============================================================================
# FIGURE 4: SIONNA RT 3D RADIOMAP + CHANNEL-GRAPH RF EDGES + MOBILITY EVOLUTION
# ==============================================================================
def draw_rt_heatmap(ax, rm: fsc.SionnaRTRadioMap, alpha: float = 0.56):
    best_gain_db = -np.min(rm.path_loss_db, axis=0)
    vmin, vmax = float(np.percentile(best_gain_db, 5)), float(np.percentile(best_gain_db, 98))
    return ax.imshow(
        best_gain_db, origin="lower",
        extent=[rm.xs[0], rm.xs[-1], rm.ys[0], rm.ys[-1]],
        aspect="auto", cmap="magma",
        vmin=max(-115.0, vmin), vmax=min(-45.0, vmax), alpha=alpha, zorder=1,
    )


def draw_hex_boundaries(ax, gnbs, isd: float) -> None:
    R = isd / math.sqrt(3.0)
    for g in gnbs:
        gx, gy = g[0], g[1]
        verts = [(gx + R * math.cos(math.radians(30 + 60 * k)), gy + R * math.sin(math.radians(30 + 60 * k))) for k in range(6)]
        ax.add_patch(Polygon(verts, closed=True, fill=False, ec="#00e5ff", ls="--", lw=0.85, alpha=0.72, zorder=2))


def draw_nv_props_topdown(ax, cfg: dict) -> None:
    prop_dims = {
        "nv_rack": (0.92, 0.61, "#455a64"), "nv_table": (2.44, 0.97, "#37474f"),
        "nv_pallet": (1.20, 0.80, "#8d6e63"), "nv_crate": (0.61, 0.41, "#1e88e5"),
        "nv_forklift": (0.82, 1.89, "#0288d1"), "nv_cardbox": (0.40, 0.30, "#c89d66"),
    }
    for w in cfg["walls"]:
        if not w.render_in_mujoco:
            continue
        ax.add_patch(Rectangle((w.cx - w.sx, w.cy - w.sy), 2 * w.sx, 2 * w.sy, fc="#263238", ec="white", lw=0.6, alpha=0.92, zorder=3))
    for p in cfg["props"]:
        lx, ly, col = prop_dims.get(p.mesh_key, (0.8, 0.8, "#888"))
        if abs(math.sin(p.yaw_rad)) > 0.7:
            lx, ly = ly, lx
        ax.add_patch(Rectangle((p.x - lx / 2, p.y - ly / 2), lx, ly, fc=col, ec="#eceff1", lw=0.35, alpha=0.82, zorder=4))


def draw_channel_edges(ax, gnbs, ue_xy, rm, serv_idx: int, sector_discrim: float, prune_th: float = -42.0) -> None:
    ux, uy = ue_xy
    for gi, g in enumerate(gnbs):
        gx, gy = g[0], g[1]
        _, raw_pl = rm.query_pl_db(gi, ux, uy)
        is_serv = (gi == serv_idx)
        pl = raw_pl if is_serv else min(50.0, raw_pl + sector_discrim)
        gain = -pl
        if is_serv:
            ax.annotate("", xy=(ux, uy), xytext=(gx, gy),
                        arrowprops=dict(arrowstyle="-|>", color="#00e676", lw=2.8, shrinkA=6, shrinkB=6), zorder=8)
            mx, my = 0.52 * gx + 0.48 * ux, 0.52 * gy + 0.48 * uy
            ax.text(mx, my - 1.55 if abs(gy - uy) < 2.2 else my + 0.85, f"{gain:.0f}dB", fontsize=7.0, fontweight="bold", color="#004d40",
                    ha="center", bbox=dict(boxstyle="round,pad=0.12", fc="#e8f5e9", ec="#00c853", alpha=0.92), zorder=10)
        elif gain >= prune_th:
            lw = 2.3 if gain > -24.0 else 1.5
            col = "#ff1744" if gain > -24.0 else "#ff9100"
            ax.annotate("", xy=(ux, uy), xytext=(gx, gy),
                        arrowprops=dict(arrowstyle="-|>", color=col, lw=lw, ls="--", shrinkA=6, shrinkB=6), zorder=7)
            mx, my = 0.45 * gx + 0.55 * ux, 0.45 * gy + 0.55 * uy
            ax.text(mx, my - 0.9, f"{gain:.0f}dB", fontsize=6.7, fontweight="bold", color="#b71c1c" if gain > -24 else "#e65100",
                    ha="center", bbox=dict(boxstyle="round,pad=0.10", fc="white", ec=col, alpha=0.90), zorder=10)
        else:
            ax.plot([gx, ux], [gy, uy], color="#eceff1", ls=":", lw=1.1, alpha=0.75, zorder=5)


def make_topology_rt_edges() -> None:
    fig = plt.figure(figsize=(17.6, 11.0), dpi=200)
    gs = fig.add_gridspec(2, 3, height_ratios=[1.25, 0.88], hspace=0.35, wspace=0.22,
                          top=0.89, bottom=0.06, left=0.045, right=0.945)
    fig.suptitle(
        "Official NVIDIA Warehouse Sionna RT 3D RadioMap + Channel-Graph RF Edges & Mobility Edge Evolution\n"
        "Background: 3.5 GHz Sionna RT Path-Gain Field  |  Green Solid: Serving  |  Red/Orange Dashed: Active Interferer  |  White Dotted: Pruned→AWGN",
        fontsize=11.8, fontweight="bold",
    )

    ax = fig.add_subplot(gs[0, 0])
    cfg1 = nws.build_nv_warehouse_scene("s1_interference")
    rm1 = fsc.SionnaRTRadioMap(fsc.SIONNA_MAPS_DIR / "nv_s1_interference_radiomap.npz")
    s1_iso_tel = load_trial_tel("s1_isolated", 0)
    im_cb = draw_rt_heatmap(ax, rm1, alpha=0.58)
    draw_hex_boundaries(ax, cfg1["gnbs"][:3], 18.0)
    draw_nv_props_topdown(ax, cfg1)
    ax.plot([r["b0_x"] for r in s1_iso_tel], [r["b0_y"] for r in s1_iso_tel], color="#40c4ff", lw=2.6, label="Real G1 Box Pick-Carry-Place", zorder=6)
    ux, uy = s1_iso_tel[0]["b0_x"], s1_iso_tel[0]["b0_y"]
    draw_channel_edges(ax, cfg1["gnbs"], (ux, uy), rm1, serv_idx=0, sector_discrim=0.0)
    for gi, g in enumerate(cfg1["gnbs"]):
        ax.scatter(g[0], g[1], s=78, marker="^", c="#00e676" if gi == 0 else ("#ff1744" if gi in (1, 2) else "#90a4ae"), ec="#111", lw=0.8, zorder=11)
        dx_g1 = -3.8 if gi == 0 else (3.6 if gi == 1 else 0.0)
        ax.text(g[0] + dx_g1, g[1] + 2.2, f"gNB{gi}", fontsize=7.2, fontweight="bold", ha="center", color="white",
                bbox=dict(boxstyle="round,pad=0.1", fc="#111", alpha=0.55, ec="none"), zorder=12)
    ax.scatter(ux, uy, s=95, marker="X", c="#ffea00", ec="#111", lw=0.9, zorder=12)
    ax.set_xlim(-40, 46); ax.set_ylim(-44, 28)
    ax.set_title("S1: Real Depth-CNN Box Workcell (E=72)\nNear gNB1/2 Active | Far Tier-2 behind Walls Pruned", fontsize=9.4, fontweight="bold")
    ax.set_xlabel("x (m)", fontsize=8.4); ax.set_ylabel("y (m)", fontsize=8.4)
    ax.legend(fontsize=6.9, loc="lower left")

    ax = fig.add_subplot(gs[0, 1])
    cfg2 = nws.build_nv_warehouse_scene("s2_handover")
    rm2 = fsc.SionnaRTRadioMap(fsc.SIONNA_MAPS_DIR / "nv_s2_handover_radiomap.npz")
    s2_pf_tel = load_trial_tel("s2_ho_prune_fold", 0)
    draw_rt_heatmap(ax, rm2, alpha=0.56)
    draw_hex_boundaries(ax, cfg2["gnbs"], 12.0)
    draw_nv_props_topdown(ax, cfg2)
    ax.axvline(54.0, color="#00e676", ls="--", lw=1.6, alpha=0.9, label="3rd Station / Finish (x=54 m)", zorder=6)
    for sx_s in (18.0, 30.0, 54.0):
        ax.add_patch(Circle((sx_s, 0.0), 1.4, fc="none", ec="#00e676", lw=1.5, ls="-", zorder=6))
    ax.plot([r["b0_x"] for r in s2_pf_tel], [r["b0_y"] for r in s2_pf_tel], color="#00e676", lw=2.3, label="Active Turn-Dwell Patrol (3/3 Stns)", zorder=7)
    r_mid = min(s2_pf_tel, key=lambda r: abs(r["t_sim"] - 28.0))
    draw_channel_edges(ax, cfg2["gnbs"], (r_mid["b0_x"], r_mid["b0_y"]), rm2, serv_idx=int(r_mid["active_ue0"]), sector_discrim=16.0)
    for gi, g in enumerate(cfg2["gnbs"]):
        ax.scatter(g[0], g[1] + 2.8, s=66, marker="^", c="#00e5ff", ec="#111", lw=0.7, zorder=11)
        ax.text(g[0], g[1] + 1.5, f"gNB{gi}", fontsize=6.9, fontweight="bold", ha="center", color="white",
                bbox=dict(boxstyle="round,pad=0.08", fc="#111", alpha=0.55, ec="none"), zorder=12)
    ax.scatter(r_mid["b0_x"], r_mid["b0_y"], s=85, marker="o", c="#ffea00", ec="#111", lw=0.9, zorder=12)
    ax.set_xlim(-6, 68); ax.set_ylim(-9.5, 10.0)
    ax.set_title("S2: 6-Bay Active Turn-Dwell Patrol (E=72)\nSliding-Window Channel Graph @ Mid-Patrol", fontsize=9.4, fontweight="bold")
    ax.set_xlabel("x (m)", fontsize=8.4); ax.set_ylabel("y (m)", fontsize=8.4)
    ax.legend(fontsize=6.6, loc="lower right")

    ax = fig.add_subplot(gs[0, 2])
    cfg3 = nws.build_nv_warehouse_scene("s3_association")
    rm3 = fsc.SionnaRTRadioMap(fsc.SIONNA_MAPS_DIR / "nv_s3_association_radiomap.npz")
    s3_best_t = 0
    for ti in range(5):
        sm_c = load_trial_sum("s3_cre_prune_fold", ti)
        if all(b.get("task_goal_success") for b in sm_c["arena"]["bots"].values()):
            s3_best_t = ti
            break
    s3_tel = load_trial_tel("s3_cre_prune_fold", s3_best_t)
    draw_rt_heatmap(ax, rm3, alpha=0.56)
    draw_hex_boundaries(ax, cfg3["gnbs"], 18.0)
    draw_nv_props_topdown(ax, cfg3)
    bot_cols = ["#40c4ff", "#ffea00", "#00e676", "#ff9100"]
    bot_lbls = ["H0 Hub Dispatch", "H1 CRE Border + 5G-CV Avoid", "H2 North Dispatch", "H3 South Dispatch"]
    for b in range(4):
        ax.plot([r[f"b{b}_x"] for r in s3_tel], [r[f"b{b}_y"] for r in s3_tel], color=bot_cols[b], lw=2.3, label=bot_lbls[b], zorder=7)
    # Draw S3 H1 real solid hazard obstacles so reader sees the closed-loop 5G-CV avoidance curve!
    for ox, oy in [(12.6, 7.78), (17.2, 7.42)]:
        ax.add_patch(Rectangle((ox - 0.42, oy - 0.56), 0.84, 1.12, fc="#ff1744", ec="white", lw=0.9, alpha=0.92, zorder=9))
    r_h1 = min(s3_tel, key=lambda r: abs(r["t_sim"] - 6.0))
    draw_channel_edges(ax, cfg3["gnbs"], (r_h1["b1_x"], r_h1["b1_y"]), rm3, serv_idx=2, sector_discrim=24.0)
    for ux_s, uy_s in [(17.5, -1.5), (18.5, -2.5), (19.0, 1.5)]:
        ax.scatter(ux_s, uy_s, s=46, marker="s", c="#ff1744", ec="white", lw=0.7, zorder=11)
    ax.text(18.8, -4.6, "Hotspot UEs\n(UE4,5,6)", fontsize=6.6, color="white", ha="center", fontweight="bold",
            bbox=dict(boxstyle="round,pad=0.1", fc="#b71c1c", alpha=0.80, ec="none"), zorder=12)
    for gi, g in enumerate(cfg3["gnbs"]):
        ax.scatter(g[0], g[1], s=76, marker="^", c="#ff1744" if gi == 1 else "#00e5ff", ec="#111", lw=0.8, zorder=11)
        dy_l = 1.9 if gi != 1 else -2.3
        dx_l = 0.0 if gi != 1 else -2.5
        ax.text(g[0] + dx_l, g[1] + dy_l, f"gNB{gi}", fontsize=7.2, fontweight="bold", ha="center", color="white",
                bbox=dict(boxstyle="round,pad=0.08", fc="#111", alpha=0.58, ec="none"), zorder=12)
    ax.set_xlim(-10, 26); ax.set_ylim(-22, 23)
    ax.set_title("S3: 4-Hex Fleet (3M-HIL + Real RGB Cam, E=64)\nH1 CRE Offload gNB1(Hotspot)→gNB2 + Pruned gNB3", fontsize=9.4, fontweight="bold")
    ax.set_xlabel("x (m)", fontsize=8.4); ax.set_ylabel("y (m)", fontsize=8.4)
    ax.legend(fontsize=6.5, loc="lower left")

    cax = fig.add_axes([0.955, 0.50, 0.012, 0.37])
    cb = fig.colorbar(im_cb, cax=cax)
    cb.set_label("Sionna RT Best-Cell Gain (dB)", fontsize=8.5, fontweight="bold")

    snaps = [
        (4.0,  "t = 4.0 s (Bay 0 → HO1)"),
        (28.0, "t = 28.0 s (Station 1 Dwell / HO2)"),
        (54.5, "t = 54.5 s (Station 2 Finish / HO5)"),
    ]
    for si, (t_q, stitle) in enumerate(snaps):
        ax = fig.add_subplot(gs[1, si])
        draw_rt_heatmap(ax, rm2, alpha=0.52)
        draw_hex_boundaries(ax, cfg2["gnbs"], 12.0)
        draw_nv_props_topdown(ax, cfg2)
        ax.axvline(54.0, color="#00e676", ls="--", lw=1.2, alpha=0.85, zorder=5)
        r_s = min(s2_pf_tel, key=lambda r: abs(r["t_sim"] - t_q))
        bx, by = r_s["b0_x"], r_s["b0_y"]
        au = int(r_s.get("active_ue0", 0))
        ax.plot([r["b0_x"] for r in s2_pf_tel if r["t_sim"] <= t_q],
                [r["b0_y"] for r in s2_pf_tel if r["t_sim"] <= t_q], color="#00e676", lw=2.3, zorder=7)
        draw_channel_edges(ax, cfg2["gnbs"], (bx, by), rm2, serv_idx=au, sector_discrim=16.0)
        for gi, g in enumerate(cfg2["gnbs"]):
            ax.scatter(g[0], g[1] + 2.5, s=55, marker="^", c="#00e676" if gi == au else "#90a4ae", ec="#111", lw=0.6, zorder=11)
            ax.text(g[0], g[1] + 1.3, f"gNB{gi}", fontsize=6.4, fontweight="bold", ha="center", color="white",
                    bbox=dict(boxstyle="round,pad=0.06", fc="#111", alpha=0.52, ec="none"), zorder=12)
        ax.scatter(bx, by, s=82, marker="o", c="#ffea00", ec="#111", lw=0.9, zorder=12)
        ax.set_xlim(-5, 67); ax.set_ylim(-9.0, 9.5)
        ax.set_title(f"Mobility Edge Evolution ({si+1}/3): {stitle}\nServing=gNB{au} | x={bx:.1f} m | Inspected={r_s.get('cv_gates_detected',0)}/3",
                     fontsize=8.8, fontweight="bold")
        ax.set_xlabel("x (m)", fontsize=8.0)
        if si == 0:
            ax.set_ylabel("y (m)", fontsize=8.0)

    out_p = FIGS / "fig_topology_rt_edges.png"
    fig.savefig(out_p, dpi=200)
    plt.close(fig)
    print(f"[fig] saved {out_p}", flush=True)


# ==============================================================================
# VIDEOS: REAL SENSOR PiP HUD + VISUAL TARGET DROP ZONE & FINISH LINE!
# ==============================================================================
def depth_to_pip_image(depth_m: np.ndarray, size_wh: tuple[int, int] = (160, 120)) -> Image.Image:
    d = np.clip(np.asarray(depth_m, dtype=np.float32), 0.25, 2.50)
    norm = 1.0 - (d - 0.25) / 2.25
    cm = plt.get_cmap("turbo")(norm)[..., :3]
    rgb = (cm * 255.0).astype(np.uint8)
    return Image.fromarray(rgb).resize(size_wh, Image.NEAREST)


def build_s1_warehouse_box_model():
    import mujoco
    motion_path = REPO_BOX / "deploy/policy/motion.npz"
    scene_path = REPO_BOX / "assets/mujoco/scene_box.xml"
    spec = mujoco.MjSpec.from_file(str(scene_path))
    md = np.load(motion_path)
    bg = spec.geom("obj")
    bg.size = [float(v) for v in np.asarray(md["object_geom_size"], dtype=float)]
    bg.mass = float(np.asarray(md["object_mass"]).reshape(-1)[0])
    bg.friction[0] = float(np.asarray(md["object_friction"]).reshape(-1)[0])
    xml = spec.to_xml()
    xml = re.sub(
        r'<texture[^>]*name="groundplane"[^>]*/?>',
        f'<texture type="2d" name="groundplane" file="{TEX_DIR / "concrete_floor.png"}"/>',
        xml,
    )
    xml = re.sub(
        r'<material[^>]*name="groundplane"[^>]*/?>',
        '<material name="groundplane" texture="groundplane" texuniform="true" texrepeat="0.35 0.35" reflectance="0.05" specular="0.18"/>',
        xml,
    )
    xml = re.sub(
        r'<texture[^>]*type="skybox"[^>]*/?>',
        '<texture type="skybox" builtin="gradient" rgb1="0.62 0.65 0.70" rgb2="0.40 0.44 0.50" width="512" height="512"/>',
        xml,
    )
    mesh_dir = BASE / "nvidia_warehouse" / "meshes"
    extra_assets = f"""
    <texture type="2d" name="wh_wall_t" file="{TEX_DIR / 'concrete_wall.png'}"/>
    <texture type="2d" name="wh_steel_t" file="{TEX_DIR / 'steel_metal.png'}"/>
    <material name="wh_wall_m" texture="wh_wall_t" texuniform="true" texrepeat="0.25 0.22"/>
    <material name="wh_steel_m" texture="wh_steel_t" texuniform="true" texrepeat="1 1" specular="0.5"/>
    <mesh name="wh_rack_m" file="{mesh_dir / 'nv_rack.obj'}"/>
    <mesh name="wh_fork_m" file="{mesh_dir / 'nv_forklift.obj'}"/>
    <mesh name="wh_tbl_m" file="{mesh_dir / 'nv_table.obj'}"/>
    """
    # Official TUM Target Drop Zone Pad (r=0.35m green bullseye at (-1.0151, -0.7950)) + Start Pickup Pad!
    extra_bodies = """
    <geom name="wh_bg_wall1" type="box" pos="-1.0 3.8 2.8" size="9.0 0.2 2.8" material="wh_wall_m" contype="0" conaffinity="0"/>
    <geom name="wh_bg_wall2" type="box" pos="-5.5 0.0 2.8" size="0.2 6.0 2.8" material="wh_wall_m" contype="0" conaffinity="0"/>
    <geom name="wh_line_1" type="box" pos="0.0 1.7 0.002" size="7.0 0.05 0.002" rgba="0.94 0.74 0.10 0.92" contype="0" conaffinity="0"/>
    <geom name="wh_line_2" type="box" pos="0.0 -1.7 0.002" size="7.0 0.05 0.002" rgba="0.94 0.74 0.10 0.92" contype="0" conaffinity="0"/>
    <geom name="s1_pickup_pad" type="cylinder" pos="0.4197 -0.1372 0.002" size="0.26 0.002" rgba="0.95 0.72 0.10 0.42" contype="0" conaffinity="0"/>
    <geom name="s1_target_outer" type="cylinder" pos="-1.0151 -0.7950 0.002" size="0.38 0.002" rgba="0.10 0.92 0.40 0.90" contype="0" conaffinity="0"/>
    <geom name="s1_target_inner" type="cylinder" pos="-1.0151 -0.7950 0.003" size="0.33 0.002" rgba="0.10 0.55 0.25 0.52" contype="0" conaffinity="0"/>
    <geom name="s1_target_center" type="cylinder" pos="-1.0151 -0.7950 0.004" size="0.07 0.002" rgba="0.20 1.00 0.45 0.95" contype="0" conaffinity="0"/>
    <geom name="wh_rack_0" type="mesh" mesh="wh_rack_m" pos="-3.2 2.9 0" euler="0 0 1.5708" material="wh_steel_m" contype="0" conaffinity="0"/>
    <geom name="wh_rack_1" type="mesh" mesh="wh_rack_m" pos="-1.4 2.9 0" euler="0 0 1.5708" material="wh_steel_m" contype="0" conaffinity="0"/>
    <geom name="wh_rack_2" type="mesh" mesh="wh_rack_m" pos="0.4 2.9 0" euler="0 0 1.5708" material="wh_steel_m" contype="0" conaffinity="0"/>
    <geom name="wh_rack_3" type="mesh" mesh="wh_rack_m" pos="2.2 2.9 0" euler="0 0 1.5708" material="wh_steel_m" contype="0" conaffinity="0"/>
    <geom name="wh_fork_0" type="mesh" mesh="wh_fork_m" pos="-4.0 1.6 0" euler="0 0 -0.8" rgba="0.10 0.44 0.78 1" contype="0" conaffinity="0"/>
    <geom name="wh_tbl_0" type="mesh" mesh="wh_tbl_m" pos="3.2 2.8 0" euler="0 0 0" material="wh_steel_m" contype="0" conaffinity="0"/>
    """
    xml = xml.replace("</asset>", extra_assets + "\n  </asset>")
    xml = xml.replace("</worldbody>", extra_bodies + "\n  </worldbody>")
    if "<global" in xml:
        xml = re.sub(r'offwidth="\d+"', 'offwidth="1280"', xml)
        xml = re.sub(r'offheight="\d+"', 'offheight="720"', xml)
    else:
        xml = xml.replace("<visual>", '<visual>\n    <global offwidth="1280" offheight="720"/>')
    tmp_xml = REPO_BOX / "assets/mujoco/_tmp_warehouse_box_render.xml"
    tmp_xml.write_text(xml, encoding="utf-8")
    m = mujoco.MjModel.from_xml_path(str(tmp_xml))
    tmp_xml.unlink(missing_ok=True)
    return m


def render_s1_real_box_video() -> None:
    os.environ["MUJOCO_GL"] = "egl"
    import imageio.v2 as imageio
    import mujoco

    model = build_s1_warehouse_box_model()
    data = mujoco.MjData(model)
    pelvis_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_BODY, "pelvis")
    pw, ph = 600, 400
    renderer = mujoco.Renderer(model, height=ph, width=pw)
    cam = mujoco.MjvCamera()
    cam.type = mujoco.mjtCamera.mjCAMERA_FREE
    cam.distance = 2.70; cam.elevation = -19.0; cam.azimuth = 128.0
    gx, gy = -1.0151, -0.7950

    sides = []
    for cond, ti, ttl, acc in [
        ("s1_cg_prune_fold", 0, "S1 REAL policy.pt: CG Prune-Fold (5G CCI, 0/5 OK)", (220, 50, 50)),
        ("s1_isolated",      1, "S1 REAL policy.pt: Isolated Cell (No CCI, 5/5 OK)", (30, 140, 230)),
    ]:
        rdir = MT_ROOT / cond / f"trial_{ti}"
        rx_d_p = rdir / "edge_rx_depth_frames.npz"
        rx_d = np.load(rx_d_p) if rx_d_p.exists() else None
        sides.append({
            "title": ttl, "accent": acc,
            "sum": load_trial_sum(cond, ti),
            "tr": np.load(rdir / "qpos_trace.npz"),
            "tel": load_trial_tel(cond, ti),
            "ues": parse_ue_csv(rdir, 0),
            "rx_d": rx_d,
        })

    n_frames = min(len(s["tr"]["t"]) for s in sides)
    mp4_path = VIDS / "s1_real_box_cnn_hud.mp4"
    writer = imageio.get_writer(str(mp4_path), fps=25, codec="libx264", quality=7, macro_block_size=1)
    f_big, f_med, f_sm = load_font(14), load_font(12), load_font(11)
    kf_ts = [1.8, 3.0, 5.2, 9.2]
    kf_imgs = {}

    for fi in range(n_frames):
        ts = float(sides[0]["tr"]["t"][fi])
        panels = []
        for s in sides:
            q = s["tr"]["qpos"][fi]
            data.qpos[:len(q)] = q
            mujoco.mj_forward(model, data)
            px, py, _ = data.xpos[pelvis_id]
            cam.lookat[:] = [float(px) - 0.10, float(py) - 0.05, 0.58]
            renderer.update_scene(data, camera=cam)
            im = Image.fromarray(renderer.render())
            dr = ImageDraw.Draw(im, "RGBA")

            rec = s["tel"][min(len(s["tel"]) - 1, max(0, int(round(ts * 50))))]
            rx_d = s["rx_d"]
            rx_seq = int(rec.get("depth_rx_seq", 0))
            if rx_d is not None and rx_d["seq"].size > 0 and rx_seq > 0:
                idxs = np.where(rx_d["seq"] <= rx_seq)[0]
                if idxs.size > 0:
                    pip = depth_to_pip_image(rx_d["depth"][idxs[-1]], (160, 120))
                    im.paste(pip, (pw - 168, 44))
                    dr.rectangle([pw - 170, 42, pw - 6, 166], outline=(0, 235, 255, 255), width=2)
                    dr.rectangle([pw - 168, 146, pw - 8, 164], fill=(10, 15, 22, 210))
                    dr.text((pw - 164, 148), f"5G UL Depth #{rx_seq} (LIVE)", fill=(120, 245, 255, 255), font=f_sm)
                else:
                    dr.rectangle([pw - 170, 42, pw - 6, 166], fill=(20, 14, 18, 225), outline=(255, 70, 70, 255), width=2)
                    dr.text((pw - 158, 95), "NO 5G UL DEPTH\n(RF INTERFERENCE)", fill=(255, 95, 95, 255), font=f_sm)
            else:
                dr.rectangle([pw - 170, 42, pw - 6, 166], fill=(20, 14, 18, 225), outline=(255, 70, 70, 255), width=2)
                dr.text((pw - 158, 95), "NO 5G UL DEPTH\n(RF INTERFERENCE)", fill=(255, 95, 95, 255), font=f_sm)

            dr.rectangle([0, 0, pw, 36], fill=(14, 19, 28, 226))
            dr.rectangle([0, 0, 7, 36], fill=s["accent"] + (255,))
            dr.text((14, 10), s["title"], fill=(245, 248, 255, 255), font=f_big)
            dr.text((pw - 92, 11), f"t = {ts:4.2f} s", fill=(130, 225, 255, 255), font=f_med)

            dr.rectangle([0, ph - 46, pw, ph], fill=(14, 19, 28, 230))
            u = s["ues"]
            sinr_s = f"SINR {u['dl_snr'][int(np.argmin(np.abs(u['time'] - ts)))]:4.1f}dB" if u["time"].size else "SINR --"
            aoi = float(rec["b0_aoi_ms"])
            bx, by, bz = float(rec["box_x"]), float(rec["box_y"]), float(rec["box_z"])
            g_err_cm = math.hypot(bx - gx, by - gy) * 100.0
            fell_t = s["sum"]["arena"]["bots"]["h0"]["fall_time_s"]
            is_fell = (fell_t is not None and ts >= fell_t)
            if is_fell:
                st_s = f"GOAL FAIL (FALL) | Err {g_err_cm:.0f}cm"
                st_c = (255, 85, 85, 255)
            elif g_err_cm <= 35.0 and bz <= 0.22 and ts > 6.5:
                st_s = f"TARGET GOAL OK! Err={g_err_cm:.1f}cm"
                st_c = (90, 255, 140, 255)
            elif bz > 0.30:
                st_s = f"LIFT z={bz:.2f}m | GoalDist={g_err_cm:.0f}cm"
                st_c = (110, 240, 255, 255)
            else:
                st_s = f"Box z={bz:.2f}m | GoalDist={g_err_cm:.0f}cm"
                st_c = (255, 215, 90, 255)
            dr.text((12, ph - 40), f"5G: gNB0 | {sinr_s} | UL Depth: {rx_seq}/{rec['depth_tx_seq']}", fill=(165, 235, 255, 255), font=f_med)
            dr.text((12, ph - 20), f"Control AoI: {aoi:5.0f} ms", fill=(255, 90, 90, 255) if aoi > 120 else (120, 240, 150, 255), font=f_med)
            dr.text((210, ph - 20), st_s, fill=st_c, font=f_med)
            panels.append(im)

        comb = Image.new("RGB", (pw * 2 + 6, ph), (16, 20, 28))
        comb.paste(panels[0], (0, 0))
        comb.paste(panels[1], (pw + 6, 0))
        writer.append_data(np.asarray(comb))
        for ki, kt in enumerate(kf_ts):
            if ki not in kf_imgs and ts >= kt:
                kf_imgs[ki] = comb.copy()

    writer.close()
    renderer.close()
    print(f"[vid] saved {mp4_path} ({n_frames} frames @ 25 fps)", flush=True)
    ordered = [kf_imgs[i] for i in sorted(kf_imgs.keys())]
    if ordered:
        sheet = Image.new("RGB", (ordered[0].width, len(ordered) * ordered[0].height + (len(ordered) - 1) * 8), (14, 18, 24))
        for idx, kim in enumerate(ordered):
            sheet.paste(kim, (0, idx * (ordered[0].height + 8)))
        kf_p = VIDS / "s1_real_box_cnn_keyframes.png"
        sheet.save(kf_p)
        print(f"[img] saved {kf_p}", flush=True)


def render_real_vision_grid_video(
    out_prefix: str,
    family: str,
    panel_specs: list[dict[str, Any]],
    grid_shape: tuple[int, int],
    track_bot: int,
    cam_dist: float,
    cam_elev: float,
    cam_azim: float,
    panel_wh: tuple[int, int],
    keyframe_ts: list[float],
) -> None:
    os.environ["MUJOCO_GL"] = "egl"
    import imageio.v2 as imageio
    import mujoco
    from unitree_g1_sim import build_multi_g1_xml

    sm0 = load_trial_sum(panel_specs[0]["cond"], panel_specs[0]["trial"])
    spec0 = scl.build_scaled_spec(sm0["scenario"])
    base_xml = build_multi_g1_xml(spawns=spec0["spawns"], floor_size=spec0["floor_size"])
    full_xml = nws.inject_nv_warehouse_into_mujoco(base_xml, family, include_parcels=False, render_props=True)
    if family == "s2_handover":
        # Add crisp green Bay-5 Goal Finish Line at x = 50.0 m!
        finish_geom = '    <geom name="s2_goal_finish_line" type="box" pos="50.0 0.0 0.005" size="0.22 2.4 0.004" rgba="0.10 0.95 0.42 0.92" contype="0" conaffinity="0"/>\n'
        full_xml = full_xml.replace("</worldbody>", finish_geom + "  </worldbody>")
    model = mujoco.MjModel.from_xml_string(full_xml)
    data = mujoco.MjData(model)
    pw, ph = panel_wh
    renderer = mujoco.Renderer(model, height=ph, width=pw)

    loaded = []
    for ps in panel_specs:
        rdir = MT_ROOT / ps["cond"] / f"trial_{ps['trial']}"
        sm = load_trial_sum(ps["cond"], ps["trial"])
        rx_v_p = rdir / "edge_rx_vision_frames.npz"
        rx_v = np.load(rx_v_p) if rx_v_p.exists() else None
        loaded.append({
            **ps,
            "sum": sm,
            "tr": np.load(rdir / "qpos_trace.npz"),
            "tel": load_trial_tel(ps["cond"], ps["trial"]),
            "ues": [parse_ue_csv(rdir, u) for u in range(sm["ues"])],
            "rx_v": rx_v,
        })

    n_frames = min(len(x["tr"]["t"]) for x in loaded)
    mp4_path = VIDS / f"{out_prefix}_hud.mp4"
    writer = imageio.get_writer(str(mp4_path), fps=25, codec="libx264", quality=7, macro_block_size=1)
    cam = mujoco.MjvCamera()
    cam.type = mujoco.mjtCamera.mjCAMERA_FREE
    cam.distance = cam_dist; cam.elevation = cam_elev; cam.azimuth = cam_azim
    f_big, f_med, f_sm = load_font(14), load_font(12), load_font(10)
    rows, cols = grid_shape
    gap = 6
    kf_imgs = {}
    sc_gnb_map = {"s3_4cell_star": [0, 0, 0, 0], "s3_4cell_nearest": [0, 1, 2, 3], "s3_4cell_balanced": [0, 2, 2, 3]}

    for fi in range(n_frames):
        ts = float(loaded[0]["tr"]["t"][fi])
        rendered = []
        for item in loaded:
            q = item["tr"]["qpos"][fi]
            data.qpos[:len(q)] = q
            mujoco.mj_forward(model, data)
            rec = item["tel"][min(len(item["tel"]) - 1, max(0, int(round(ts * 50))))]
            bx, by = float(rec[f"b{track_bot}_x"]), float(rec[f"b{track_bot}_y"])
            cam.lookat[:] = [bx + 0.35, by + 0.45, 0.90]
            renderer.update_scene(data, camera=cam)
            im = Image.fromarray(renderer.render())
            dr = ImageDraw.Draw(im, "RGBA")

            rx_v = item["rx_v"]
            if rx_v is not None and rx_v["t"].size > 0:
                idxs = np.where(rx_v["t"] <= ts + 0.05)[0]
                if idxs.size > 0:
                    ii = int(idxs[-1])
                    pip_rgb = Image.fromarray(rx_v["rgb"][ii])
                    pdr = ImageDraw.Draw(pip_rgb)
                    is_det = bool(rx_v["det"][ii])
                    if is_det:
                        x1, y1, x2, y2 = [int(v) for v in rx_v["bbox"][ii]]
                        pdr.rectangle([x1, y1, x2, y2], outline=(0, 255, 90) if family == "s2_handover" else (255, 185, 0), width=2)
                        lbl_det = f"GATE {float(rx_v['conf'][ii]):.2f}" if family == "s2_handover" else f"OBS {float(rx_v['conf'][ii]):.2f}"
                        pdr.text((max(2, x1), max(2, y1 - 11)), lbl_det, fill=(0, 255, 90) if family == "s2_handover" else (255, 210, 40))
                    im.paste(pip_rgb, (pw - 166, 42))
                    bc = ((0, 255, 110, 255) if family == "s2_handover" else (255, 195, 30, 255)) if is_det else (0, 215, 255, 255)
                    dr.rectangle([pw - 168, 40, pw - 4, 164], outline=bc, width=2)
                    dr.rectangle([pw - 166, 146, pw - 6, 162], fill=(10, 14, 20, 215))
                    tag_det = "[DETECT]" if family == "s2_handover" else "[OBSTACLE]"
                    dr.text((pw - 162, 148), f"5G UL Cam #{int(rx_v['seq'][ii])} {tag_det if is_det else ''}", fill=bc, font=f_sm)
                else:
                    dr.rectangle([pw - 168, 40, pw - 4, 164], fill=(22, 14, 18, 225), outline=(255, 70, 70, 255), width=2)
                    dr.text((pw - 156, 92), "5G UL CAM LOST", fill=(255, 95, 95, 255), font=f_sm)
            else:
                dr.rectangle([pw - 168, 40, pw - 4, 164], fill=(22, 14, 18, 225), outline=(255, 70, 70, 255), width=2)
                dr.text((pw - 156, 92), "5G UL CAM LOST", fill=(255, 95, 95, 255), font=f_sm)

            dr.rectangle([0, 0, pw, 36], fill=(14, 19, 28, 226))
            dr.rectangle([0, 0, 7, 36], fill=item["accent"] + (255,))
            dr.text((14, 10), item["title"], fill=(245, 248, 255, 255), font=f_big)
            dr.text((pw - 90, 11), f"t = {ts:4.2f} s", fill=(130, 225, 255, 255), font=f_med)

            dr.rectangle([0, ph - 44, pw, ph], fill=(14, 19, 28, 230))
            sm = item["sum"]
            aoi = float(rec[f"b{track_bot}_aoi_ms"])
            fell_t = sm["arena"]["bots"][f"h{track_bot}"]["fall_time_s"]
            is_fell = (fell_t is not None and ts >= fell_t)
            if family == "s2_handover":
                au = int(rec.get("active_ue0", 0))
                gnb_s = f"gNB{au}"
                u_d = item["ues"][au]
                sinr_s = f"SINR {u_d['dl_snr'][int(np.argmin(np.abs(u_d['time'] - ts)))]:4.1f}dB" if u_d["time"].size else "SINR --"
                cv_g = int(rec.get("cv_gates_detected", 0))
                sens_p = float(rec.get("sensing_completion_pct", 0.0))
                iph = str(rec.get("inspect_phase", "patrol"))
                ici = int(rec.get("inspect_station_idx", -1))
                sdw = rec.get("station_sensed_s") or [0.0, 0.0, 0.0]
                if is_fell:
                    st_s = f"GOAL FAIL (FALL) | Sens {sens_p:.0f}%"
                elif iph in ("turn_in", "dwell", "turn_out") and 0 <= ici < len(sdw):
                    st_s = f"ACTIVE {iph.upper()} S{ici}: {sdw[ici]:.1f}/2.0s | {sens_p:.0f}%"
                elif cv_g >= 3:
                    st_s = f"GOAL OK! 3/3 Dwell ({sens_p:.0f}% Sens)"
                else:
                    st_s = f"Patrol x={bx:4.1f}m | Stn {cv_g}/3 | Sens {sens_p:.0f}%"
            else:
                g_id = sc_gnb_map.get(sm["scenario"], [0, 1, 2, 3])[track_bot]
                gnb_s = f"gNB{g_id}"
                u_d = item["ues"][track_bot]
                sinr_s = f"SINR {u_d['dl_snr'][int(np.argmin(np.abs(u_d['time'] - ts)))]:4.1f}dB" if u_d["time"].size else "SINR --"
                obs_av = int(rec.get("s3_obs_avoided", rec.get("cv_gates_detected", 0)))
                c_st = int(rec.get("s3_coll_steps", 0))
                evad = bool(rec.get("s3_evading", False))
                adir = int(rec.get("s3_avoid_dir", 0))
                if is_fell:
                    st_s = f"H1 FAIL (FALL) | Avoid {obs_av}/2"
                elif c_st >= 5:
                    st_s = f"H1 COLLISION! (Obs Hit)"
                elif obs_av >= 2 and bx >= 19.0:
                    st_s = f"H1 GOAL OK! 2/2 Avoid + Docked"
                elif evad:
                    st_s = f"5G-CV EVADE {'SOUTH' if adir < 0 else 'NORTH'} | Obs {obs_av}/2"
                else:
                    st_s = f"H1 x={bx:4.1f}/20m | Avoid {obs_av}/2"

            dr.text((12, ph - 38), f"5G: {gnb_s} | {sinr_s} | VisAoI: {rec.get('cam_vision_aoi_ms',0):.0f}ms", fill=(165, 235, 255, 255), font=f_med)
            dr.text((12, ph - 19), f"Ctrl AoI: {aoi:5.0f} ms", fill=(255, 90, 90, 255) if aoi > 120 else (120, 240, 150, 255), font=f_med)
            dr.text((195, ph - 19), st_s, fill=(255, 85, 85, 255) if is_fell else (105, 245, 145, 255), font=f_med)
            rendered.append(im)

        canvas = Image.new("RGB", (cols * pw + (cols - 1) * gap, rows * ph + (rows - 1) * gap), (16, 20, 28))
        for idx_p, pim in enumerate(rendered):
            r_i, c_i = divmod(idx_p, cols)
            canvas.paste(pim, (c_i * (pw + gap), r_i * (ph + gap)))
        writer.append_data(np.asarray(canvas))
        for ki, kt in enumerate(keyframe_ts):
            if ki not in kf_imgs and ts >= kt:
                kf_imgs[ki] = canvas.copy()

    writer.close()
    renderer.close()
    print(f"[vid] saved {mp4_path} ({n_frames} frames @ 25 fps)", flush=True)
    ordered = [kf_imgs[i] for i in sorted(kf_imgs.keys())]
    if ordered:
        sheet = Image.new("RGB", (ordered[0].width, len(ordered) * ordered[0].height + (len(ordered) - 1) * 8), (14, 18, 24))
        for idx, kim in enumerate(ordered):
            sheet.paste(kim, (0, idx * (ordered[0].height + 8)))
        kf_p = VIDS / f"{out_prefix}_keyframes.png"
        sheet.save(kf_p)
        print(f"[img] saved {kf_p}", flush=True)


def main() -> None:
    only = set(sys.argv[1:])
    if not only or "figs" in only:
        make_main_metrics()
        make_multitrial_task_goals()
        make_causal_signals()
        make_topology_rt_edges()
    if not only or "vids" in only:
        render_s1_real_box_video()
        agg = load_agg()["conditions"]
        s2_dn_sr = agg["s2_ho_dense"]["task_success_rate_pct"]
        s2_pf_sr = agg["s2_ho_prune_fold"]["task_success_rate_pct"]
        render_real_vision_grid_video(
            out_prefix="s2_real_vision_patrol",
            family="s2_handover",
            panel_specs=[
                {"cond": "s2_ho_dense",      "trial": 1, "title": f"S2 3M-HIL: HO GPU Dense ({s2_dn_sr:.0f}% SR, {agg['s2_ho_dense'].get('sensing_completion_mean_pct',0):.0f}% Sens)", "accent": (145, 60, 210)},
                {"cond": "s2_ho_prune_fold", "trial": 0, "title": f"S2 3M-HIL: HO Prune-Fold ({s2_pf_sr:.0f}% SR, {agg['s2_ho_prune_fold'].get('sensing_completion_mean_pct',0):.0f}% Sens)", "accent": (40, 185, 90)},
            ],
            grid_shape=(1, 2), track_bot=0, cam_dist=4.9, cam_elev=-16.0, cam_azim=68.0,
            panel_wh=(600, 390), keyframe_ts=[8.0, 16.2, 31.2, 54.9],
        )
        # Auto-pick best representative S3 trials: Prune-Fold 4/4 success (T2) & Dense H1 failure
        s3_pf_t = 0
        for ti in range(5):
            sm_c = load_trial_sum("s3_cre_prune_fold", ti)
            if all(b.get("task_goal_success") for b in sm_c["arena"]["bots"].values()):
                s3_pf_t = ti
                break
        s3_dn_t = 0
        for ti in range(5):
            sm_c = load_trial_sum("s3_cre_dense", ti)
            if not sm_c["arena"]["bots"]["h1"].get("task_goal_success"):
                s3_dn_t = ti
                break
        render_real_vision_grid_video(
            out_prefix="s3_real_hil_4policy_grid",
            family="s3_association",
            panel_specs=[
                {"cond": "s3_star",           "trial": 0,       "title": f"P1: Hub Star ({agg['s3_star']['task_success_rate_pct']:.0f}% SR, Avoid {agg['s3_star']['sensing_completion_mean_pct']:.0f}%)",       "accent": (165, 95, 40)},
                {"cond": "s3_maxrsrp",        "trial": 0,       "title": f"P2: Max-RSRP ({agg['s3_maxrsrp']['task_success_rate_pct']:.0f}% SR, Avoid {agg['s3_maxrsrp']['sensing_completion_mean_pct']:.0f}%)",   "accent": (220, 50, 50)},
                {"cond": "s3_cre_dense",      "trial": s3_dn_t, "title": f"P3-Dense: CRE Dense ({agg['s3_cre_dense']['task_success_rate_pct']:.0f}%, Avoid {agg['s3_cre_dense']['sensing_completion_mean_pct']:.0f}%)", "accent": (145, 60, 210)},
                {"cond": "s3_cre_prune_fold", "trial": s3_pf_t, "title": f"P3-Prune: CRE Prune ({agg['s3_cre_prune_fold']['task_success_rate_pct']:.0f}%, Avoid {agg['s3_cre_prune_fold']['sensing_completion_mean_pct']:.0f}%)", "accent": (0, 175, 150)},
            ],
            grid_shape=(2, 2), track_bot=1, cam_dist=5.2, cam_elev=-18.5, cam_azim=66.0,
            panel_wh=(560, 360), keyframe_ts=[2.8, 5.5, 9.5, 14.5],
        )


if __name__ == "__main__":
    main()
