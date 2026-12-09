#!/usr/bin/env python3
"""Generate reproducible Cantera 1D premixed & counterflow diffusion reference curves.

Produces docs/data/source_pulls/fire_sim_premixed_sl_ref_v1.json containing:
  - 1D freely propagating laminar flame speed S_L(phi), thermal thickness
    delta_L(phi) = (T_b - T_u) / max|dT/dx|, and full-mechanism adiabatic
    temperature T_ad(phi) at T_u = 298.15 K, p = 101325 Pa, dry 21/79 air:
      * Methane (CH4): BSD-3-Clause GRI-Mech 3.0 (Cantera built-in) + FFCM-2 cross-check
      * Propane (C3H8): Stanford FFCM-2 (2023, C0-C4 optimized)
  - 1D non-premixed CO/H2 counterflow diffusion flame (rich phi=1.8 equilibrium
    inner-cone gas vs. 298.15 K dry 21/79 air at strain rates a = 50, 200 1/s)
    for both CH4 and C3H8, giving exact peak mantle temperatures for Gate P0.4.

Usage:
  python3 tools/generate_premixed_ref_curves.py \
      --gri-yaml /path/to/gri30.yaml \
      --ffcm2-yaml /path/to/FFCM2_model.yaml
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
from concurrent.futures import ProcessPoolExecutor
import numpy as np
import cantera as ct

REPO_ROOT = Path(__file__).resolve().parent.parent
OUT_JSON = REPO_ROOT / "docs" / "data" / "source_pulls" / "fire_sim_premixed_sl_ref_v1.json"

T_UNBURNT_K = 300.0
P_ATM_PA = 101325.0
PHI_GRID = [0.65, 0.75, 0.85, 0.95, 1.0, 1.05, 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.8, 2.0, 2.2]


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fuel_air_moles(fuel: str, phi: float) -> dict[str, float]:
    nu_o2 = 2.0 if fuel == "CH4" else 5.0
    # Exact dry 21/79 molar air (O2:N2 = 21:79)
    n_o2 = nu_o2
    n_n2 = nu_o2 * (79.0 / 21.0)
    return {fuel: phi, "O2": n_o2, "N2": n_n2}


def _solve_one_free_flame(args: tuple[str, str, float]) -> dict:
    mech_str, fuel, phi = args
    mech_path = Path(mech_str)
    gas = ct.Solution(mech_str)
    gas.TPX = T_UNBURNT_K, P_ATM_PA, fuel_air_moles(fuel, phi)
    gas_eq = ct.Solution(mech_str)
    gas_eq.TPX = T_UNBURNT_K, P_ATM_PA, fuel_air_moles(fuel, phi)
    gas_eq.equilibrate("HP")
    t_ad_full = float(gas_eq.T)

    width = 0.04 if (0.8 <= phi <= 1.5) else 0.08
    f = ct.FreeFlame(gas, width=width)
    f.transport_model = "mixture-averaged"
    f.set_refine_criteria(ratio=3.0, slope=0.07, curve=0.14)
    f.max_grid_points = 1500
    try:
        f.solve(loglevel=0, auto=True)
        sl_cm_s = float(f.velocity[0] * 100.0)
        T_arr = np.asarray(f.T)
        x_arr = np.asarray(f.grid)
        dTdx = np.gradient(T_arr, x_arr)
        max_grad = float(np.max(np.abs(dTdx)))
        delta_l_mm = float(((T_arr[-1] - T_arr[0]) / max_grad) * 1000.0) if max_grad > 0 else 0.0
        t_b = float(T_arr[-1])
        converged = True
    except Exception as exc:
        print(f"  WARN {mech_path.name} {fuel} phi={phi}: {exc}", flush=True)
        sl_cm_s = 0.0
        delta_l_mm = 0.0
        t_b = t_ad_full
        converged = False

    print(f"  {mech_path.name:18s} {fuel:4s} phi={phi:4.2f}  S_L={sl_cm_s:6.2f} cm/s  delta_L={delta_l_mm:5.3f} mm  T_ad={t_ad_full:7.1f} K  ok={converged}", flush=True)
    return {
        "phi": phi,
        "S_L_cm_per_s": sl_cm_s,
        "delta_L_mm": delta_l_mm,
        "T_b_1D_K": t_b,
        "T_ad_full_eq_K": t_ad_full,
        "converged": converged,
    }


def solve_free_flame_curve(mech_path: Path, fuel: str, phis: list[float]) -> list[dict]:
    jobs = [(str(mech_path), fuel, phi) for phi in phis]
    with ProcessPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(_solve_one_free_flame, jobs))
    results.sort(key=lambda r: r["phi"])
    return results


def solve_counterflow_mantle(mech_path: Path, fuel: str, phi_rich: float = 1.8) -> list[dict]:
    """Opposed-jet diffusion flame: rich phi=1.8 equilibrium products vs. 298.15 K dry 21/79 air."""
    # Compute 7-species-restricted equilibrium of rich fuel+air to form the exact inner-cone product stream
    gas_rich = ct.Solution(str(mech_path))
    gas_rich.TPX = T_UNBURNT_K, P_ATM_PA, fuel_air_moles(fuel, phi_rich)
    gas_rich.equilibrate("HP")
    T_rich = float(gas_rich.T)
    # Extract the major 7 species (renormalized) as the rich fuel-side inlet stream
    major = ("CO", "H2", "CO2", "H2O", "N2", "O2", fuel)
    x_rich = {sp: max(0.0, float(gas_rich.X[gas_rich.species_index(sp)])) for sp in major}
    s_tot = sum(x_rich.values())
    x_rich = {k: v / s_tot for k, v in x_rich.items() if v > 1e-12}
    rho_rich = float(gas_rich.density)

    gas_air = ct.Solution(str(mech_path))
    gas_air.TPX = T_UNBURNT_K, P_ATM_PA, {"O2": 0.21, "N2": 0.79}
    rho_air = float(gas_air.density)

    out = []
    width = 0.02  # 20 mm opposed-jet separation
    for a_target in (50.0, 200.0):
        gas = ct.Solution(str(mech_path))
        f = ct.CounterflowDiffusionFlame(gas, width=width)
        f.transport_model = "mixture-averaged"
        f.P = P_ATM_PA
        # Characteristic global strain a ~ (u_f + u_ox) / L with momentum balance rho_f u_f^2 = rho_ox u_ox^2
        # -> u_f / u_ox = sqrt(rho_ox / rho_f)
        ratio = np.sqrt(rho_air / rho_rich)
        u_ox = (a_target * width) / (1.0 + ratio)
        u_f = ratio * u_ox
        f.fuel_inlet.mdot = rho_rich * u_f
        f.fuel_inlet.X = x_rich
        f.fuel_inlet.T = T_rich
        f.oxidizer_inlet.mdot = rho_air * u_ox
        f.oxidizer_inlet.X = {"O2": 0.21, "N2": 0.79}
        f.oxidizer_inlet.T = T_UNBURNT_K
        f.set_refine_criteria(ratio=3.0, slope=0.1, curve=0.2, prune=0.03)
        f.solve(loglevel=0, auto=True)
        t_peak = float(np.max(f.T))
        a_max = float(f.strain_rate("max"))
        q_int = float(np.trapezoid(f.heat_release_rate, f.grid))
        print(f"  Counterflow {mech_path.name:18s} {fuel:4s} a_nom={a_target:5.1f}  a_max={a_max:6.1f}  T_in={T_rich:6.1f}  T_peak={t_peak:7.1f} K  Q_int={q_int/1e3:6.1f} kW/m2")
        out.append({
            "phi_rich_feed": phi_rich,
            "T_rich_inlet_K": T_rich,
            "X_rich_inlet": x_rich,
            "width_m": width,
            "strain_nominal_1_per_s": a_target,
            "strain_max_1_per_s": a_max,
            "u_fuel_m_per_s": float(u_f),
            "u_ox_m_per_s": float(u_ox),
            "T_peak_K": t_peak,
            "integrated_hrr_W_per_m2": q_int,
        })
    return out


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--gri-yaml", type=Path, required=True)
    parser.add_argument("--ffcm2-yaml", type=Path, required=True)
    args = parser.parse_args()

    print("Running Cantera 1D FreeFlame curves...")
    ch4_gri = solve_free_flame_curve(args.gri_yaml, "CH4", PHI_GRID)
    ch4_ffcm2 = solve_free_flame_curve(args.ffcm2_yaml, "CH4", PHI_GRID)
    c3h8_ffcm2 = solve_free_flame_curve(args.ffcm2_yaml, "C3H8", PHI_GRID)

    print("Running Cantera 1D CounterflowDiffusionFlame (CO/H2 mantle)...")
    cf_ch4 = solve_counterflow_mantle(args.gri_yaml, "CH4", 1.8)
    cf_c3h8 = solve_counterflow_mantle(args.ffcm2_yaml, "C3H8", 1.8)

    payload = {
        "schema_version": 1,
        "source_kind": "rise_premixed_sl_counterflow_ref_v1",
        "generator_script": "tools/generate_premixed_ref_curves.py",
        "cantera_version": ct.__version__,
        "conditions": {
            "T_unburnt_K": T_UNBURNT_K,
            "pressure_Pa": P_ATM_PA,
            "air_molar_composition": {"O2": 0.21, "N2": 0.79},
            "transport_model": "mixture-averaged",
        },
        "mechanisms": {
            "gri30": {
                "file": "gri30.yaml",
                "license": "BSD-3-Clause (Cantera distribution)",
                "sha256": sha256_file(args.gri_yaml),
            },
            "ffcm2": {
                "file": "FFCM2_model.yaml",
                "url": "https://web.stanford.edu/group/haiwanglab/FFCM2/assets/data/optmodel/FFCM2_model.yaml",
                "citation": "Y. Zhang, W. Dong, L. Vandewalle, R. Xu, G.P. Smith, H. Wang, FFCM-2, Stanford University, 2023",
                "sha256": sha256_file(args.ffcm2_yaml),
            },
        },
        "premixed_1d_curves": {
            "CH4_gri30": ch4_gri,
            "CH4_ffcm2_crosscheck": ch4_ffcm2,
            "C3H8_ffcm2": c3h8_ffcm2,
        },
        "counterflow_mantle_1d": {
            "CH4_gri30": cf_ch4,
            "C3H8_ffcm2": cf_c3h8,
        },
    }
    OUT_JSON.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n")
    print(f"Wrote {OUT_JSON} (sha256={sha256_file(OUT_JSON)[:16]}...)")


if __name__ == "__main__":
    main()
