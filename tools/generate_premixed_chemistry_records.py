#!/usr/bin/env python3
"""Generate pinned premixed burner thermochemistry & transport records.

Produces:
  1. docs/data/source_pulls/fire_sim_premixed_source_v1.json
     - Apache-2.0 NASA CEA 9-coefficient thermo for H2 and O
     - BSD-3-Clause Cantera gri30.yaml molecular viscosity & conductivity for H2
     - BSD-3-Clause Cantera gri30.yaml binary diffusion coefficients into N2
       D_{k,N2}(T) at p_ref = 101325 Pa over 300..3000 K (25 K steps, 109 knots)
       for all 8 gas species (CH4, C3H8, O2, N2, CO2, H2O, CO, H2)
  2. src/Library/Utilities/PremixedChemistryRecordData.inc
     - Self-contained C++ data tables combining the existing pinned NASA CEA
       9-coefficient segments (fire_sim_open_sources_v1.json +
       fire_sim_propane_source_v1.json) and transport tables with
       fire_sim_premixed_source_v1.json, with zero modification to
       FireSimulationRecords / FireSimulationRecordData.inc.

Usage:
  # Extract source pull + generate C++ .inc (requires Cantera + pinned upstream files):
  python3 tools/generate_premixed_chemistry_records.py \
      --thermo-inp /path/to/thermo.inp \
      --gri-yaml /path/to/gri30.yaml

  # Regenerate C++ .inc strictly from committed docs/data/source_pulls/*.json:
  python3 tools/generate_premixed_chemistry_records.py --from-json-only
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SOURCE_PULLS_DIR = REPO_ROOT / "docs" / "data" / "source_pulls"
OPEN_SOURCES_JSON = SOURCE_PULLS_DIR / "fire_sim_open_sources_v1.json"
PROPANE_SOURCE_JSON = SOURCE_PULLS_DIR / "fire_sim_propane_source_v1.json"
PREMIXED_SOURCE_JSON = SOURCE_PULLS_DIR / "fire_sim_premixed_source_v1.json"
INC_OUT_PATH = REPO_ROOT / "src" / "Library" / "Utilities" / "PremixedChemistryRecordData.inc"

EXPECTED_THERMO_SHA256 = "fa7746572952d74e249e818a82a35c113829742fb421a308e167185528884363"
EXPECTED_GRI30_SHA256 = "06650b1e0ee0012f6903d5328b1bb218cb6007d07f8ebe375d18f24811039345"

# Order matches PremixedSpeciesId enum in PremixedChemistryRecords.h
ALL_THERMO_SPECIES = ("CH4", "C3H8", "O2", "N2", "CO2", "H2O", "CO", "H2", "O")
ALL_GAS_SPECIES = ("CH4", "C3H8", "O2", "N2", "CO2", "H2O", "CO", "H2")

FORMULAS = {
    "H2": {"H": 2.0},
    "O": {"O": 1.0},
}

TEMPERATURES_K = [300.0 + 25.0 * i for i in range(109)]  # 300..3000 K inclusive
P_REF_PA = 101325.0


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fortran_numbers(line: str) -> list[float]:
    pattern = r"[+-]?(?:\d+\.\d*|\.\d+|\d+)(?:[DdEe][+-]?\d+)?"
    return [float(v.replace("D", "E").replace("d", "e")) for v in re.findall(pattern, line)]


def find_exact_header(lines: list[str], name: str) -> int:
    for idx, line in enumerate(lines):
        if line[:18].strip() == name:
            return idx
    raise ValueError(f"NASA CEA record {name!r} not found")


def parse_nasa9_thermo(lines: list[str], name: str) -> dict:
    start = find_exact_header(lines, name)
    count = int(lines[start + 1].split()[0])
    meta = fortran_numbers(lines[start + 1])
    if len(meta) < 3 or count <= 0:
        raise ValueError(f"Malformed NASA CEA header for {name}")
    mw = meta[-2]
    hf298_j_per_kmol = meta[-1] * 1000.0
    segments = []
    cursor = start + 2
    for _ in range(count):
        tmin = float(lines[cursor][0:11])
        tmax = float(lines[cursor][11:22])
        coeffs = fortran_numbers(lines[cursor + 1]) + fortran_numbers(lines[cursor + 2])
        if len(coeffs) != 9:
            raise ValueError(f"Expected 9 NASA-9 coefficients for {name}, got {len(coeffs)}")
        segments.append({
            "temperature_min_K": tmin,
            "temperature_max_K": tmax,
            "coefficients": coeffs,
        })
        cursor += 3
    return {
        "name": name,
        "formula": FORMULAS[name],
        "molecular_weight_kg_per_kmol": mw,
        "formation_enthalpy_J_per_kmol_298p15K": hf298_j_per_kmol,
        "source_header": lines[start].rstrip("\n"),
        "segments": segments,
    }


def extract_premixed_source_json(thermo_inp: Path, gri_yaml: Path) -> dict:
    import cantera as ct

    thermo_sha = sha256_file(thermo_inp)
    if thermo_sha != EXPECTED_THERMO_SHA256:
        raise ValueError(f"thermo.inp SHA-256 mismatch: {thermo_sha} != {EXPECTED_THERMO_SHA256}")
    gri_sha = sha256_file(gri_yaml)
    if gri_sha != EXPECTED_GRI30_SHA256:
        raise ValueError(f"gri30.yaml SHA-256 mismatch: {gri_sha} != {EXPECTED_GRI30_SHA256}")

    thermo_lines = thermo_inp.read_text(encoding="latin-1").splitlines(keepends=True)
    nasa_entries = [parse_nasa9_thermo(thermo_lines, sp) for sp in ("H2", "O")]

    gas = ct.Solution(str(gri_yaml))
    idx_n2 = gas.species_index("N2")

    # 1) Pure-species viscosity and thermal conductivity for H2
    h2_rows = []
    for T in TEMPERATURES_K:
        gas.TPX = T, P_REF_PA, {"H2": 1.0}
        h2_rows.append([T, float(gas.viscosity), float(gas.thermal_conductivity)])

    # 2) Binary diffusion coefficients D_{k,N2}(T) at p_ref = 101325 Pa
    diff_tables = {}
    for sp in ALL_GAS_SPECIES:
        idx_sp = gas.species_index(sp)
        rows = []
        for T in TEMPERATURES_K:
            gas.TPX = T, P_REF_PA, {"N2": 1.0}
            D_mat = gas.binary_diff_coeffs
            d_k_n2 = float(D_mat[idx_sp, idx_n2])
            rows.append([T, d_k_n2])
        diff_tables[sp] = {
            "columns": ["temperature_K", "D_k_N2_m2_per_s"],
            "rows": rows,
        }

    payload = {
        "schema_version": 1,
        "source_kind": "rise_premixed_source_pull_v1",
        "nasa_cea": {
            "license": "Apache-2.0",
            "repository": "https://github.com/nasa/cea",
            "revision": "a60fbf8192a697c60564b68379847ce6e9dbb3b9",
            "thermo_inp_sha256": thermo_sha,
            "thermochemistry": nasa_entries,
        },
        "gri_mech_3": {
            "license": "BSD-3-Clause (Cantera gri30.yaml)",
            "cantera_version": ct.__version__,
            "cantera_gri30_yaml_sha256": gri_sha,
            "reference_pressure_Pa": P_REF_PA,
            "tables": {
                "H2": {
                    "columns": ["temperature_K", "viscosity_Pa_s", "conductivity_W_m_K"],
                    "rows": h2_rows,
                }
            },
            "binary_diffusion_into_N2": diff_tables,
        },
    }
    return payload


def load_all_species_data() -> tuple[dict, dict, dict, dict]:
    open_d = json.loads(OPEN_SOURCES_JSON.read_text())
    prop_d = json.loads(PROPANE_SOURCE_JSON.read_text())
    prem_d = json.loads(PREMIXED_SOURCE_JSON.read_text())

    thermo_map = {}
    for src in (open_d, prop_d, prem_d):
        for entry in src["nasa_cea"]["thermochemistry"]:
            thermo_map[entry["name"]] = entry

    transport_map = {}
    for src in (open_d, prop_d, prem_d):
        for sp, tbl in src["gri_mech_3"]["tables"].items():
            transport_map[sp] = tbl["rows"]

    diff_map = {}
    for sp, tbl in prem_d["gri_mech_3"]["binary_diffusion_into_N2"].items():
        diff_map[sp] = tbl["rows"]

    digests = {
        "open_sources_json_sha256": sha256_file(OPEN_SOURCES_JSON),
        "propane_source_json_sha256": sha256_file(PROPANE_SOURCE_JSON),
        "premixed_source_json_sha256": sha256_file(PREMIXED_SOURCE_JSON),
        "thermo_inp_sha256": prem_d["nasa_cea"]["thermo_inp_sha256"],
        "gri30_yaml_sha256": prem_d["gri_mech_3"]["cantera_gri30_yaml_sha256"],
    }
    return thermo_map, transport_map, diff_map, digests


def emit_cpp_inc(thermo_map: dict, transport_map: dict, diff_map: dict, digests: dict) -> str:
    lines: list[str] = []
    lines.append("// AUTO-GENERATED by tools/generate_premixed_chemistry_records.py -- DO NOT EDIT BY HAND.")
    lines.append("// Pinned NASA CEA (Apache-2.0) 9-coefficient thermochemistry (a0..a6, b1, b2)")
    lines.append("// and Cantera gri30.yaml (BSD-3-Clause) viscosity, conductivity, and binary-into-N2")
    lines.append("// diffusion tables over 300..3000 K (25 K uniform grid, 109 knots) at p_ref = 101325 Pa.")
    lines.append("")
    lines.append(f'static constexpr const char* kPremixedThermoInpSha256 = "{digests["thermo_inp_sha256"]}";')
    lines.append(f'static constexpr const char* kPremixedGri30YamlSha256 = "{digests["gri30_yaml_sha256"]}";')
    lines.append(f'static constexpr const char* kPremixedOpenSourcesSha256 = "{digests["open_sources_json_sha256"]}";')
    lines.append(f'static constexpr const char* kPremixedPropaneSourceSha256 = "{digests["propane_source_json_sha256"]}";')
    lines.append(f'static constexpr const char* kPremixedSourcePullSha256 = "{digests["premixed_source_json_sha256"]}";')
    lines.append("")

    # Emit NASA-9 segments per species (up to 4 segments each; NASA-9 has 2-3 segments)
    max_segs = max(len(thermo_map[sp]["segments"]) for sp in ALL_THERMO_SPECIES)
    lines.append(f"static constexpr unsigned int kPremixedMaxNasa9Segments = {max_segs}u;")
    lines.append("static constexpr unsigned int kPremixedTransportKnots = 109u;")
    lines.append("static constexpr double kPremixedTransportTMinK = 300.0;")
    lines.append("static constexpr double kPremixedTransportTMaxK = 3000.0;")
    lines.append("static constexpr double kPremixedTransportDTStepK = 25.0;")
    lines.append("static constexpr double kPremixedDiffusionRefPressurePa = 101325.0;")
    lines.append("")

    lines.append("struct RawPremixedNasa9Segment {")
    lines.append("\tdouble tMinK;")
    lines.append("\tdouble tMaxK;")
    lines.append("\tdouble a[9]; // a0..a6, b1 (enthalpy), b2 (entropy)")
    lines.append("};")
    lines.append("")
    lines.append("struct RawPremixedSpeciesThermo {")
    lines.append("\tconst char* name;")
    lines.append("\tdouble molecularWeightKgPerKmol;")
    lines.append("\tdouble formationEnthalpyJPerKmol298;")
    lines.append("\tunsigned int segmentCount;")
    lines.append("\tRawPremixedNasa9Segment segments[kPremixedMaxNasa9Segments];")
    lines.append("};")
    lines.append("")
    lines.append("static constexpr RawPremixedSpeciesThermo kRawPremixedThermo[9] = {")
    for sp in ALL_THERMO_SPECIES:
        entry = thermo_map[sp]
        segs = entry["segments"]
        lines.append("\t{")
        lines.append(f'\t\t"{sp}", {entry["molecular_weight_kg_per_kmol"]:.17g}, {entry["formation_enthalpy_J_per_kmol_298p15K"]:.17g}, {len(segs)}u,')
        lines.append("\t\t{")
        for s_idx in range(max_segs):
            if s_idx < len(segs):
                seg = segs[s_idx]
                c_str = ", ".join(f"{c:.17g}" for c in seg["coefficients"])
                lines.append(f'\t\t\t{{ {seg["temperature_min_K"]:.17g}, {seg["temperature_max_K"]:.17g}, {{ {c_str} }} }},')
            else:
                lines.append("\t\t\t{ 0.0, 0.0, { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } },")
        lines.append("\t\t}")
        lines.append("\t},")
    lines.append("};")
    lines.append("")

    # Emit transport tables (mu, k, D_{k,N2}) for the 8 gas species
    def emit_table(var_name: str, getter):
        lines.append(f"static constexpr double {var_name}[8][kPremixedTransportKnots] = {{")
        for sp in ALL_GAS_SPECIES:
            vals = getter(sp)
            assert len(vals) == 109, f"{sp} expected 109 knots, got {len(vals)}"
            lines.append(f"\t{{ // {sp}")
            for i in range(0, 109, 6):
                chunk = ", ".join(f"{v:.17g}" for v in vals[i : i + 6])
                lines.append(f"\t\t{chunk},")
            lines.append("\t},")
        lines.append("};")
        lines.append("")

    emit_table("kRawPremixedViscosityPaS", lambda sp: [r[1] for r in transport_map[sp]])
    emit_table("kRawPremixedConductivityWMK", lambda sp: [r[2] for r in transport_map[sp]])
    emit_table("kRawPremixedBinaryDiffN2M2S", lambda sp: [r[1] for r in diff_map[sp]])
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--thermo-inp", type=Path)
    parser.add_argument("--gri-yaml", type=Path)
    parser.add_argument("--from-json-only", action="store_true")
    args = parser.parse_args()

    if not args.from_json_only:
        if not args.thermo_inp or not args.gri_yaml:
            raise SystemExit("Provide --thermo-inp and --gri-yaml, or --from-json-only")
        payload = extract_premixed_source_json(args.thermo_inp, args.gri_yaml)
        PREMIXED_SOURCE_JSON.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n")
        print(f"Wrote {PREMIXED_SOURCE_JSON} (sha256={sha256_file(PREMIXED_SOURCE_JSON)[:16]}...)")

    thermo_map, transport_map, diff_map, digests = load_all_species_data()
    cpp_text = emit_cpp_inc(thermo_map, transport_map, diff_map, digests)
    INC_OUT_PATH.write_text(cpp_text)
    print(f"Wrote {INC_OUT_PATH} ({len(cpp_text)} bytes)")


if __name__ == "__main__":
    main()
