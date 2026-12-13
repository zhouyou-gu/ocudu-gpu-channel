"""Standard 3GPP TR 38.901 Wall-Free Multi-Cell Path-Loss Engine (InF-DH / UMi).

Computes real-time per-edge path loss (dB) purely from the running Unitree G1 humanoids'
live 3D Euclidean distances to standard-ISD (14-20 m) 5G gNB sites — ZERO arbitrary walls.

Path-loss model (3GPP TR 38.901 Table 7.4.1-1, Indoor Factory / Urban Micro at fc = 3.5 GHz):
    PL_3GPP(d_3D) = 32.4 + 10 * n * log10(d_3D) + 20 * log10(fc_GHz)
with standard clutter exponent n = 3.2 (3GPP InF-DH = 3.19, UMi NLoS = 3.53).
"""

from __future__ import annotations

import math

import numpy as np


def compute_3gpp_distance_pl_db(
    p_tx: tuple[float, float, float],
    p_rx: tuple[float, float, float],
    fc_ghz: float = 3.5,
    path_loss_exp: float = 3.2,
    ref_gain_offset_db: float = 49.0,
) -> tuple[float, float, float]:
    """Compute wall-free 3GPP TR 38.901 distance path loss and calibrated broker path_loss_db.

    Returns:
      (d_3d_m, pl_3gpp_db, pl_broker_db)
    """
    a = np.array(p_tx, dtype=np.float64)
    b = np.array(p_rx, dtype=np.float64)
    d_3d = max(1.0, float(np.linalg.norm(b - a)))

    pl_3gpp = 32.4 + 10.0 * path_loss_exp * math.log10(d_3d) + 20.0 * math.log10(fc_ghz)
    # Control API scalar path_loss_db valid range is [-200, 50] dB
    pl_broker = max(2.0, min(50.0, pl_3gpp - ref_gain_offset_db))
    return round(d_3d, 3), round(pl_3gpp, 2), round(pl_broker, 2)


if __name__ == "__main__":
    # Verify wall-free 3GPP ISD = 20 m (gNB0 @ x=0 m, gNB1 @ x=20 m)
    gnb0 = (0.0, 0.0, 3.0)
    gnb1 = (20.0, 0.0, 3.0)
    print(f"{'x_UE0(m)':8s} | {'d0(m)':6s} {'PL0_3gpp':9s} {'PL0_brk':8s} | {'d1(m)':6s} {'PL1_3gpp':9s} {'PL1_brk':8s} | {'SIR(dB)':8s}")
    print("-" * 82)
    for x in [1.5, 4.0, 7.0, 10.0, 12.0, 14.0, 17.0, 20.0, 23.0]:
        ue = (float(x), 0.0, 1.4)
        d0, p0_3, p0_b = compute_3gpp_distance_pl_db(gnb0, ue)
        d1, p1_3, p1_b = compute_3gpp_distance_pl_db(gnb1, ue)
        print(f"{x:8.1f} | {d0:6.2f} {p0_3:9.2f} {p0_b:8.2f} | {d1:6.2f} {p1_3:9.2f} {p1_b:8.2f} | {p1_3-p0_3:+8.2f}")
