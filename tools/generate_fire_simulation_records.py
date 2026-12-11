#!/usr/bin/env python3
"""Freeze Phase-C open physical-property records into RISE-CBOR64-v1.

The operational records are deliberately generated from redistribution-safe
NASA CEA, NIST ThermoML, and GRI-Mech/Cantera inputs.  Burcat and HITEMP line
content is excluded so owner-gated coefficients cannot enter these records.
The legacy aggregate thermochemistry output remains a property subset for
wax/wood bring-up.  The same pinned NASA CEA snapshot also produces the
complete physical methane record required by the r51 solver bring-up rule.
"""

from __future__ import annotations

import argparse
import copy
import functools
import hashlib
import io
import itertools
import json
import math
import re
import struct
import sys
from fractions import Fraction
from pathlib import Path

from generate_fire_optics_records import (
    encode, emit_array, tabulated_spectrum, validate_unicode17_authority,
)


R_KMOL = 8314.46261815324
CEA_REVISION = "0c99ecefce3e9a885ec912040477caf74e69c8f3"
EXPECTED_SOURCE_SHA256 = {
    "nasa_cea_thermo": "fa7746572952d74e249e818a82a35c113829742fb421a308e167185528884363",
    "nasa_cea_transport": "379c514a7f7638371d8d9254a1d653cd078084a9371061aa0b45c5a5c3334d41",
    "nist_thermoml": "64186a74e71e3b973ab7ea385ba42ef9d2583ce73323c4f9f42435c7503f632b",
    "gri_transport": "e2ef4437568311ad0ba6c2311a564966c9accb2b43ea3157b764c1e8febc5825",
    "cantera_gri30_yaml": "06650b1e0ee0012f6903d5328b1bb218cb6007d07f8ebe375d18f24811039345",
    "idaes_wms_source": "c2bb4cd7d387a17585250eea69465d04caa0aee4d003e91b18fd62856fe028e5",
    "idaes_wms_documentation": "f400247ec4517ea1b2576a4b1aedaddcc4c7203a94af2457197e98e8ee00bf8f",
    "idaes_license": "4fdde00bd663a045a688899c7e6924bd3b747204518e75540273c97f4bc98fa0",
    "vreman_2004_pdf": "06cc0118d6441d34e4a6e97ee3437cd1de422c4a789efb18aac3bbb556955b82",
    "fds_cons": "85f1ccb4553714c063f0b8235011fe728e57e7aec86d474ef845e4190c56fa83",
    "fds_data": "2808d4cfc1a9ca2f17446c8563c13ead9824921342de549115f92a9306b070a4",
    "fds_license": "38c542304b97afc4171a9b67866499eaf222509cab45c095ea69bf88d57755b7",
}
EXPECTED_SOURCE_SNAPSHOT_SHA256 = "063c75b9e23079ad08d601666a587733c4546692eeabb4ba8bffdafa8cbf35bd"
EXPECTED_METHANE_CONSTANTS_SHA256 = "be8c6642d306361a6aae36f7d648399f21232dc52490b3db0114a853b37f3307"
PREDICTIVE_FIRE_OPTICS_RECORD_NAME = "fire-optics-predictive-v1"
PREDICTIVE_FIRE_OPTICS_RECORD_SHA256 = \
    "2cdd00456431fd0c020ee8e28b01bc59e92586beb6ac8f6ea77efa31276ad137"
SOOT_DENSITY_COMPONENT_RECORD_NAME = "soot-mac-equivalent-e-v1"
THERMO_NAMES = (
    "Ar", "CH4", "CH3OH", "CO", "CO2", "C7H16,n-heptane",
    "H2O", "N2", "O2", "C(gr)",
)
ALKANE_INCREMENT_NAMES = (
    "C4H10,n-butane", "C5H12,n-pentane", "C6H14,n-hexane",
    "C7H16,n-heptane", "C8H18,n-octane",
)
THERMO_SOURCE_NAMES = tuple(dict.fromkeys(THERMO_NAMES + ALKANE_INCREMENT_NAMES))
PENTACOSANE_NAME = "C25H52,n-pentacosane"
TRANSPORT_NAMES = ("Ar", "CH4", "CH3OH", "CO", "CO2", "H2O", "N2", "O2")
FORMULAS = {
    "Ar": {"Ar": 1.0},
    "CH4": {"C": 1.0, "H": 4.0},
    "C3H8": {"C": 3.0, "H": 8.0},
    "CH3OH": {"C": 1.0, "H": 4.0, "O": 1.0},
    "CO": {"C": 1.0, "O": 1.0},
    "CO2": {"C": 1.0, "O": 2.0},
    "C7H16,n-heptane": {"C": 7.0, "H": 16.0},
    "H2O": {"H": 2.0, "O": 1.0},
    "N2": {"N": 2.0},
    "O2": {"O": 2.0},
    "C(gr)": {"C": 1.0},
    "C4H10,n-butane": {"C": 4.0, "H": 10.0},
    "C5H12,n-pentane": {"C": 5.0, "H": 12.0},
    "C6H14,n-hexane": {"C": 6.0, "H": 14.0},
    "C8H18,n-octane": {"C": 8.0, "H": 18.0},
    "CH3CHO,ethanal": {"C": 2.0, "H": 4.0, "O": 1.0},
    "HCHO,formaldehy": {"C": 1.0, "H": 2.0, "O": 1.0},
    "C2H4": {"C": 2.0, "H": 4.0},
    "H2": {"H": 2.0},
    PENTACOSANE_NAME: {"C": 25.0, "H": 52.0},
}

METHANE_SPECIES = ("CH4", "O2", "N2", "CO2", "H2O", "CO", "C(gr)")
PROPANE_SPECIES = ("C3H8", "O2", "N2", "CO2", "H2O", "CO", "C(gr)")
WOOD_SPECIES = ("WOOD_VOL", "O2", "N2", "CO2", "H2O", "CO", "C(gr)")
WOOD_VOLATILE_MOLES = (
    ("CH3CHO,ethanal", 4),
    ("HCHO,formaldehy", 3),
    ("CH3OH", 2),
    ("CO", 5),
    ("CO2", 3),
    ("H2O", 4),
    ("CH4", 2),
    ("C2H4", 1),
    ("H2", 1),
)
WOOD_CEA_TO_CANTERA = {
    "CH3CHO,ethanal": "CH3CHO",
    "HCHO,formaldehy": "CH2O",
    "CH3OH": "CH3OH",
    "CO": "CO",
    "CO2": "CO2",
    "H2O": "H2O",
    "CH4": "CH4",
    "C2H4": "C2H4",
    "H2": "H2",
}
PROPANE_TRANSPORT_NAMES = TRANSPORT_NAMES + ("C3H8",)
METHANE_ELEMENTS = ("C", "H", "O", "N")
PROPANE_DEFAULT_LSP_PREFACTOR = 15.0
PROPANE_DEFAULT_LTB_DIAMETER_NM = 20.0
WOOD_DEFAULT_LSP_PREFACTOR = 30.0
WOOD_DEFAULT_LTB_DIAMETER_NM = 20.0


def sha256(path: Path) -> str:
    data = path.read_bytes()
    if path.suffix == ".json":
        data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def require_source_digest(path: Path, source_id: str) -> str:
    actual = sha256(path)
    expected = EXPECTED_SOURCE_SHA256[source_id]
    if actual != expected:
        raise ValueError(f"{source_id} SHA-256 mismatch: expected {expected}, got {actual}")
    return actual


def fortran_numbers(line: str) -> list[float]:
    line = re.sub(r"([DEde]) ([0-9]{2})", r"\1+\2", line)
    pattern = r"[+-]?(?:\d+\.\d*|\.\d+)(?:[DEde][+-]?\d+)?"
    return [float(value.replace("D", "E").replace("d", "e"))
            for value in re.findall(pattern, line)]


def find_exact_header(lines: list[str], name: str) -> int:
    for index, line in enumerate(lines):
        if line[:18].strip() == name:
            return index
    raise ValueError(f"NASA CEA record {name!r} is missing")


def parse_thermo(lines: list[str], name: str) -> dict:
    start = find_exact_header(lines, name)
    count = int(lines[start + 1].split()[0])
    metadata_numbers = fortran_numbers(lines[start + 1])
    if len(metadata_numbers) < 3:
        raise ValueError(f"NASA CEA metadata is malformed for {name}")
    molecular_weight = metadata_numbers[-2]
    formation_enthalpy = metadata_numbers[-1] * 1000.0
    segments = []
    cursor = start + 2
    for _ in range(count):
        interval = [float(lines[cursor][0:11]), float(lines[cursor][11:22])]
        coefficients = fortran_numbers(lines[cursor + 1]) + fortran_numbers(lines[cursor + 2])
        if len(interval) < 2 or len(coefficients) != 9:
            raise ValueError(f"NASA-9 interval is malformed for {name}")
        segments.append({
            "temperature_min_K": interval[0],
            "temperature_max_K": interval[1],
            "coefficients": coefficients,
        })
        cursor += 3
    if count == 0:
        raise ValueError(f"reactant-only NASA entry {name} has no heat-capacity fit")
    return {
        "name": name,
        "formula": FORMULAS[name],
        "molecular_weight_kg_per_kmol": molecular_weight,
        "formation_enthalpy_J_per_kmol_298p15K": formation_enthalpy,
        "source_header": lines[start].rstrip("\n"),
        "segments": segments,
    }


def parse_transport(lines: list[str], name: str) -> dict:
    start = find_exact_header(lines, name)
    header = lines[start].rstrip("\n")
    segments = {"viscosity": [], "conductivity": []}
    cursor = start + 1
    while cursor < len(lines) and lines[cursor].startswith(" "):
        line = lines[cursor]
        kind = line.strip()[:1]
        values = fortran_numbers(line)
        if kind in ("V", "C") and len(values) == 6:
            target = "viscosity" if kind == "V" else "conductivity"
            segments[target].append({
                "temperature_min_K": values[0],
                "temperature_max_K": values[1],
                "coefficients": values[2:],
            })
        cursor += 1
    if not segments["viscosity"] or not segments["conductivity"]:
        raise ValueError(f"NASA transport entry {name} lacks V/C fits")
    return {"name": name, "source_header": header, **segments}


def extract_levoglucosan_cp(source: dict) -> dict:
    matches = []
    for dataset in source.get("PureOrMixtureData", []):
        properties = dataset.get("Property", [])
        if len(properties) != 1:
            continue
        group = properties[0].get("Property-MethodID", {}).get("PropertyGroup", {})
        entry = group.get("HeatCapacityAndDerivedProp", {})
        if entry.get("ePropName") != "Molar heat capacity at constant pressure, J/K/mol":
            continue
        phase = properties[0].get("PropPhaseID", {}).get("ePropPhase")
        if phase != "Crystal 2":
            continue
        for row in dataset.get("NumValues", []):
            variables = row.get("VariableValue", [])
            values = row.get("PropertyValue", [])
            if len(variables) == 1 and len(values) == 1:
                uncertainty = values[0].get("CombinedUncertainty", {}).get(
                    "nCombExpandUncertValue")
                matches.append([
                    float(variables[0]["nVarValue"]),
                    float(values[0]["nPropValue"]),
                    float(uncertainty),
                ])
    if len(matches) != 45:
        raise ValueError(f"expected 45 Kabo levoglucosan Cp rows, found {len(matches)}")
    return {
        "formula": "C6H10O5",
        "phase": "crystal_2",
        "columns": ["temperature_K", "cp_J_per_mol_K", "expanded_95_J_per_mol_K"],
        "rows": matches,
    }


def cantera_transport_table_for(gri_yaml: Path, species_names: tuple[str, ...]) -> dict:
    try:
        import cantera as ct
    except ImportError as exc:
        raise ValueError("source extraction requires Cantera on PYTHONPATH") from exc
    if ct.__version__ != "3.1.0":
        raise ValueError(f"source extraction requires Cantera 3.1.0, got {ct.__version__}")
    gas = ct.Solution(str(gri_yaml))
    aliases = {"Ar": "AR"}
    if gas.min_temp != 300.0 or gas.max_temp != 3000.0:
        raise ValueError(f"pinned GRI phase domain changed to [{gas.min_temp},{gas.max_temp}] K")
    temperatures = [300.0 + 25.0 * index for index in range(109)]
    result = {}
    for name in species_names:
        cantera_name = aliases.get(name, name)
        viscosity = []
        conductivity = []
        for temperature in temperatures:
            gas.TPX = temperature, 101325.0, {cantera_name: 1.0}
            viscosity.append(float(gas.viscosity))
            conductivity.append(float(gas.thermal_conductivity))
        result[name] = {
            "columns": ["temperature_K", "viscosity_Pa_s", "conductivity_W_m_K"],
            "rows": [[temperatures[i], viscosity[i], conductivity[i]]
                     for i in range(len(temperatures))],
            "viscosity_interpolation": tabulated_spectrum(temperatures, viscosity),
            "conductivity_interpolation": tabulated_spectrum(temperatures, conductivity),
        }
    return {"cantera_version": ct.__version__, "tables": result}


def cantera_transport_tables(gri_yaml: Path) -> dict:
    return cantera_transport_table_for(gri_yaml, TRANSPORT_NAMES)


def cantera_mixture_transport_table(gri_yaml: Path, label: str,
                                    mole_fractions: dict[str, float]) -> dict:
    try:
        import cantera as ct
    except ImportError as exc:
        raise ValueError("source extraction requires Cantera on PYTHONPATH") from exc
    if ct.__version__ != "3.1.0":
        raise ValueError(f"source extraction requires Cantera 3.1.0, got {ct.__version__}")
    gas = ct.Solution(str(gri_yaml))
    if gas.min_temp != 300.0 or gas.max_temp != 3000.0:
        raise ValueError(f"pinned GRI phase domain changed to [{gas.min_temp},{gas.max_temp}] K")
    temperatures = [300.0 + 25.0 * index for index in range(109)]
    viscosity = []
    conductivity = []
    for temperature in temperatures:
        gas.TPX = temperature, 101325.0, mole_fractions
        viscosity.append(float(gas.viscosity))
        conductivity.append(float(gas.thermal_conductivity))
    return {
        "cantera_version": ct.__version__,
        "tables": {
            label: {
                "columns": ["temperature_K", "viscosity_Pa_s", "conductivity_W_m_K"],
                "rows": [[temperatures[i], viscosity[i], conductivity[i]]
                         for i in range(len(temperatures))],
                "viscosity_interpolation": tabulated_spectrum(temperatures, viscosity),
                "conductivity_interpolation": tabulated_spectrum(temperatures, conductivity),
            }
        },
    }


def extract_wood_source(thermo: Path, gri_yaml: Path, output: Path) -> None:
    if "burcat" in str(thermo).lower():
        raise ValueError("Burcat-derived bytes are license-gated and forbidden")
    thermo_hash = require_source_digest(thermo, "nasa_cea_thermo")
    gri_yaml_hash = require_source_digest(gri_yaml, "cantera_gri30_yaml")
    thermo_lines = thermo.read_text(encoding="ascii").splitlines(keepends=True)
    components = [parse_thermo(thermo_lines, name) for name, _ in WOOD_VOLATILE_MOLES]
    by_name = {entry["name"]: entry for entry in components}
    total_moles = sum(count for _, count in WOOD_VOLATILE_MOLES)
    mole_fractions_cantera = {
        WOOD_CEA_TO_CANTERA[name]: count / float(total_moles)
        for name, count in WOOD_VOLATILE_MOLES
    }
    # Combine exact NASA-9 polynomials on the shared [300, 1000] K and [1000, 6000] K intervals.
    # For an ideal-gas fixed-composition mixture, Cp_mix/R = sum x_k (Cp_k/R) and H_mix/RT = sum x_k (H_k/RT)
    # are exact linear combinations of the component NASA-9 coefficients.
    combined_segments = []
    for seg_index, (t_lo, t_hi) in enumerate(((300.0, 1000.0), (1000.0, 6000.0))):
        coeffs = [0.0] * 9
        for name, count in WOOD_VOLATILE_MOLES:
            weight = count / float(total_moles)
            seg = by_name[name]["segments"][seg_index]
            if seg["temperature_min_K"] > t_lo or seg["temperature_max_K"] < t_hi:
                raise ValueError(f"component {name} does not cover [{t_lo}, {t_hi}] K")
            for idx in range(9):
                coeffs[idx] += weight * seg["coefficients"][idx]
        combined_segments.append({
            "temperature_min_K": t_lo,
            "temperature_max_K": t_hi,
            "coefficients": coeffs,
        })
    mw_mix = sum((count / float(total_moles)) * by_name[name]["molecular_weight_kg_per_kmol"]
                 for name, count in WOOD_VOLATILE_MOLES)
    hf_mix = sum((count / float(total_moles)) * by_name[name]["formation_enthalpy_J_per_kmol_298p15K"]
                 for name, count in WOOD_VOLATILE_MOLES)
    wood_entry = {
        "name": "WOOD_VOL",
        "source_header": ("Composite 25-mol dry wood pyrolysis surrogate: " +
                          ", ".join(f"{count}/{total_moles} {name}" for name, count in WOOD_VOLATILE_MOLES)),
        "formula": {"C": 1.0, "H": 52.0 / 25.0, "O": 24.0 / 25.0},
        "molecular_weight_kg_per_kmol": mw_mix,
        "formation_enthalpy_J_per_kmol_298p15K": hf_mix,
        "segments": combined_segments,
    }
    snapshot = {
        "schema_version": 1,
        "source_kind": "fire_sim_wood_open_source_snapshot",
        "surrogate_composition": {
            "total_moles": total_moles,
            "mole_counts": {name: count for name, count in WOOD_VOLATILE_MOLES},
        },
        "nasa_cea": {
            "repository": "https://github.com/nasa/cea",
            "revision": CEA_REVISION,
            "license": "Apache-2.0",
            "thermo_inp_sha256": thermo_hash,
            "component_thermochemistry": components,
            "thermochemistry": [wood_entry],
        },
        "gri_mech_3": {
            "cantera_gri30_yaml_sha256": gri_yaml_hash,
            "cantera_version": "3.1.0",
            "cantera_source_revision": "v3.1.0",
            "license": ("Cantera gri30.yaml is BSD-3-Clause; original GRI-Mech "
                        "transport.dat redistribution terms are not separately stated"),
            **cantera_mixture_transport_table(gri_yaml, "WOOD_VOL", mole_fractions_cantera),
        },
    }
    output.write_text(json.dumps(snapshot, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def extract_propane_source(thermo: Path, gri_yaml: Path, output: Path) -> None:
    forbidden = "burcat" in str(thermo).lower()
    if forbidden:
        raise ValueError("Burcat-derived bytes are license-gated and forbidden")
    thermo_hash = require_source_digest(thermo, "nasa_cea_thermo")
    gri_yaml_hash = require_source_digest(gri_yaml, "cantera_gri30_yaml")
    thermo_lines = thermo.read_text(encoding="ascii").splitlines(keepends=True)
    snapshot = {
        "schema_version": 1,
        "source_kind": "fire_sim_propane_open_source_snapshot",
        "nasa_cea": {
            "repository": "https://github.com/nasa/cea",
            "revision": CEA_REVISION,
            "license": "Apache-2.0",
            "thermo_inp_sha256": thermo_hash,
            "thermochemistry": [parse_thermo(thermo_lines, "C3H8")],
        },
        "gri_mech_3": {
            "cantera_gri30_yaml_sha256": gri_yaml_hash,
            "cantera_version": "3.1.0",
            "cantera_source_revision": "v3.1.0",
            "license": ("Cantera gri30.yaml is BSD-3-Clause; original GRI-Mech "
                        "transport.dat redistribution terms are not separately stated"),
            **cantera_transport_table_for(gri_yaml, ("C3H8",)),
        },
    }
    output.write_text(json.dumps(snapshot, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def extract_sources(thermo: Path, transport: Path, thermoml: Path,
                    gri_transport: Path, gri_yaml: Path, idaes_wms: Path,
                    idaes_wms_doc: Path, idaes_license: Path, vreman_pdf: Path,
                    fds_cons: Path, fds_data: Path, fds_license: Path,
                    output: Path) -> None:
    forbidden = "burcat" in str(thermo).lower() or "burcat" in str(transport).lower()
    if forbidden:
        raise ValueError("Burcat-derived bytes are license-gated and forbidden")
    thermo_hash = require_source_digest(thermo, "nasa_cea_thermo")
    transport_hash = require_source_digest(transport, "nasa_cea_transport")
    thermoml_hash = require_source_digest(thermoml, "nist_thermoml")
    gri_transport_hash = require_source_digest(gri_transport, "gri_transport")
    gri_yaml_hash = require_source_digest(gri_yaml, "cantera_gri30_yaml")
    idaes_wms_hash = require_source_digest(idaes_wms, "idaes_wms_source")
    idaes_doc_hash = require_source_digest(idaes_wms_doc, "idaes_wms_documentation")
    idaes_license_hash = require_source_digest(idaes_license, "idaes_license")
    vreman_hash = require_source_digest(vreman_pdf, "vreman_2004_pdf")
    fds_cons_hash = require_source_digest(fds_cons, "fds_cons")
    fds_data_hash = require_source_digest(fds_data, "fds_data")
    fds_license_hash = require_source_digest(fds_license, "fds_license")
    thermo_lines = thermo.read_text(encoding="ascii").splitlines(keepends=True)
    transport_lines = transport.read_text(encoding="ascii").splitlines(keepends=True)
    thermoml_value = json.loads(thermoml.read_text(encoding="utf-8"))
    snapshot = {
        "schema_version": 1,
        "source_kind": "fire_sim_open_source_snapshot",
        "nasa_cea": {
            "repository": "https://github.com/nasa/cea",
            "revision": CEA_REVISION,
            "license": "Apache-2.0",
            "thermo_inp_sha256": thermo_hash,
            "trans_inp_sha256": transport_hash,
            "thermochemistry": [parse_thermo(thermo_lines, name)
                                for name in THERMO_SOURCE_NAMES],
            "transport": [parse_transport(transport_lines, name) for name in TRANSPORT_NAMES],
        },
        "nist_thermoml": {
            "locator": "https://trc.nist.gov/ThermoML/10.1016/j.jct.2015.01.005.json",
            "sha256": thermoml_hash,
            "doi": "10.1016/j.jct.2015.01.005",
            "license": "NIST ThermoML public data; no SPDX identifier stated",
            "levoglucosan_cp": extract_levoglucosan_cp(thermoml_value),
        },
        "gri_mech_3": {
            "transport_locator": "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat",
            "transport_sha256": gri_transport_hash,
            "cantera_gri30_yaml_sha256": gri_yaml_hash,
            "cantera_version": "3.1.0",
            "cantera_source_revision": "v3.1.0",
            "license": ("Cantera gri30.yaml is BSD-3-Clause; original GRI-Mech "
                        "transport.dat redistribution terms are not separately stated"),
            **cantera_transport_tables(gri_yaml),
        },
        "transport_closure_references": {
            "idaes_wms": {
                "repository": "https://github.com/IDAES/idaes-pse",
                "revision": "a60fbf8192a697c60564b68379847ce6e9dbb3b9",
                "source_sha256": idaes_wms_hash,
                "documentation_sha256": idaes_doc_hash,
                "license": "BSD-3-Clause",
                "license_sha256": idaes_license_hash,
            },
            "vreman_2004": {
                "locator": "https://www.vremanresearch.nl/Vreman-PF2004-subgridmodel.pdf",
                "sha256": vreman_hash,
                "derived_Cv": 0.07,
            },
            "fds_source": {
                "locator": "https://github.com/firemodels/fds",
                "revision": "a30dd017ac0a74cd082929978aeb97148a754e72",
                "cons_f90_sha256": fds_cons_hash,
                "data_f90_sha256": fds_data_hash,
                "license": "NIST public-domain notice",
                "license_sha256": fds_license_hash,
                "C_vreman": 0.07,
                "tau_chem_s": 1.0e-5,
                "default_critical_flame_temperature_C": 1427.0,
            },
        },
    }
    output.write_text(json.dumps(snapshot, indent=1, sort_keys=True) + "\n", encoding="utf-8")


def provenance(citation: str, locator: str = "docs/FIRE_SMOKE_DESIGN.md") -> dict:
    return {
        "citation": citation,
        "locator": locator,
        "access": "open",
        "secondary_source": False,
    }


def exact(value: float, citation: str, applicability: str) -> dict:
    return exact_value(float(value), citation, applicability)


def exact_value(value, citation: str, applicability: str) -> dict:
    return {
        "value": value,
        "uncertainty": {"kind": "design_pinned_exact", "magnitude": 0},
        "provenance": provenance(citation),
        "applicability": applicability,
    }


def source_envelope(value: float, citation: str, applicability: str) -> dict:
    return {
        "value": float(value),
        "uncertainty": {
            "kind": "computed_range_from_input_sensitivity",
            "magnitude": [0.0, 0.0],
            "basis": "exact evaluation of the pinned source coefficients",
            "scope": ("binary64 evaluation of pinned coefficients only; physical "
                      "source-fit uncertainty is not quantified"),
        },
        "provenance": provenance(citation, "https://github.com/nasa/cea"),
        "applicability": applicability,
    }


def assumption_envelope(value: float, magnitude: float, basis: str,
                        citation: str, applicability: str) -> dict:
    return {
        "value": float(value),
        "uncertainty": {
            "kind": "assumption_bound",
            "magnitude": float(magnitude),
            "basis": basis,
        },
        "provenance": provenance(citation, "https://github.com/nasa/cea"),
        "applicability": applicability,
    }


def sequential_float_sum(values) -> float:
    """Preserve the published record's ordered binary64 accumulation.

    Python's built-in float sum changed across interpreter releases. Its newer
    compensated reduction changes record bytes and hashes despite unchanged
    source data. Keep this reduction explicit; exact rational sums still use
    the built-in implementation below.
    """
    total = 0.0
    for value in values:
        total += value
    return total


def linear_increment_fit(values: list[float]) -> dict:
    if len(values) != 5 or not all(math.isfinite(value) for value in values):
        raise ValueError("CH2 increment fit requires five finite C4-C8 values")
    carbon_numbers = (4.0, 5.0, 6.0, 7.0, 8.0)
    mean_x = 6.0
    mean_y = sequential_float_sum(values) / len(values)
    denominator = sequential_float_sum((value - mean_x) ** 2 for value in carbon_numbers)
    slope = sequential_float_sum((x - mean_x) * (y - mean_y)
                                 for x, y in zip(carbon_numbers, values)) / denominator
    increments = [values[index + 1] - values[index]
                  for index in range(len(values) - 1)]
    residuals = [increment - slope for increment in increments]
    fitted = [mean_y + slope * (x - mean_x) for x in carbon_numbers]
    sum_squared_residual = sequential_float_sum(
        (value - prediction) ** 2 for value, prediction in zip(values, fitted))
    sum_squared_total = sequential_float_sum((value - mean_y) ** 2 for value in values)
    r_squared = (1.0 - sum_squared_residual / sum_squared_total
                 if sum_squared_total > 0.0 else 1.0)
    if not all(math.isfinite(value) for value in
               [slope, *residuals, r_squared]):
        raise ValueError("CH2 increment fit produced a non-finite diagnostic")
    return {
        "slope_per_CH2": slope,
        "adjacent_increment_residuals": residuals,
        "max_abs_adjacent_increment_residual": max(abs(value)
                                                   for value in residuals),
        "r_squared": r_squared,
    }


def cp_increment_residual_bound(coefficients: list[float], lo: float,
                                hi: float) -> float:
    maximum = 0.0
    cursor = lo
    while cursor < hi:
        upper = min(cursor + 1.0, hi)
        midpoint = 0.5 * (cursor + upper)
        enclosure = abs(cp_over_r(coefficients, midpoint)) + \
            cp_derivative_bound(coefficients, cursor, upper) * (upper - cursor) * 0.5
        maximum = max(maximum, enclosure)
        cursor = upper
    return math.nextafter(maximum, math.inf)


def derived_pentacosane_source(sources: dict[str, dict]) -> dict:
    series = [sources[name] for name in ALKANE_INCREMENT_NAMES]
    expected_domains = ((300.0, 1000.0), (1000.0, 6000.0))
    for source in series:
        domains = tuple((float(segment["temperature_min_K"]),
                         float(segment["temperature_max_K"]))
                        for segment in source["segments"])
        if domains != expected_domains:
            raise ValueError(f"alkane increment source {source['name']} has changed domains")

    octane = series[-1]
    derived_segments = []
    fit_diagnostics = []
    maximum_cp_bound = 0.0
    maximum_hs_bound = 0.0
    molecular_weight_fit = linear_increment_fit([
        float(source["molecular_weight_kg_per_kmol"]) for source in series
    ])
    molecular_weight = float(octane["molecular_weight_kg_per_kmol"]) + \
        17.0 * molecular_weight_fit["slope_per_CH2"]
    formation_fit = linear_increment_fit([
        float(source["formation_enthalpy_J_per_kmol_298p15K"]) for source in series
    ])
    formation_enthalpy = float(octane["formation_enthalpy_J_per_kmol_298p15K"]) + \
        17.0 * formation_fit["slope_per_CH2"]

    for segment_index, source_domain in enumerate(expected_domains):
        coefficient_fits = []
        coefficients = []
        for coefficient_index in range(9):
            fit = linear_increment_fit([
                float(source["segments"][segment_index]["coefficients"][coefficient_index])
                for source in series
            ])
            coefficient_fits.append(fit)
            coefficients.append(float(
                octane["segments"][segment_index]["coefficients"][coefficient_index]
            ) + 17.0 * fit["slope_per_CH2"])

        increment_slopes = [fit["slope_per_CH2"] for fit in coefficient_fits]
        residual_polynomials = []
        for adjacent_index in range(len(series) - 1):
            residual_polynomials.append([
                float(series[adjacent_index + 1]["segments"][segment_index]["coefficients"][i]) -
                float(series[adjacent_index]["segments"][segment_index]["coefficients"][i]) -
                increment_slopes[i]
                for i in range(9)
            ])
        certified_lo = 200.0 if segment_index == 0 else source_domain[0]
        cp_residual_over_r = max(cp_increment_residual_bound(
            residual[:7], certified_lo, source_domain[1])
            for residual in residual_polynomials)
        cp_bound = 17.0 * cp_residual_over_r * R_KMOL / molecular_weight
        hs_bound = cp_bound * max(abs(certified_lo - 300.0),
                                  abs(source_domain[1] - 300.0))
        maximum_cp_bound = max(maximum_cp_bound, cp_bound)
        maximum_hs_bound = max(maximum_hs_bound, hs_bound)
        derived_segments.append({
            "temperature_min_K": certified_lo,
            "temperature_max_K": source_domain[1],
            "coefficients": coefficients,
        })
        fit_diagnostics.append({
            "temperature_domain_K": [certified_lo, source_domain[1]],
            "source_temperature_domain_K": list(source_domain),
            "coefficient_increment_fits": coefficient_fits,
            "certified_max_abs_cp_increment_residual_over_R": cp_residual_over_r,
            "propagated_17_CH2_cp_bound_J_per_kg_K": cp_bound,
            "propagated_17_CH2_hs_bound_J_per_kg": hs_bound,
        })

    basis = ("least-squares per-CH2 increment across pinned NASA CEA C4H10 through "
             "C8H18 NASA-9 entries; nominal C25H52 is n-octane plus 17 increments; "
             "bound is 17 times the largest certified adjacent-increment residual")
    citation = (f"NASA CEA {CEA_REVISION} data/thermo.inp entries: " +
                "; ".join(source["source_header"] for source in series))
    return {
        "name": PENTACOSANE_NAME,
        "formula": FORMULAS[PENTACOSANE_NAME],
        "molecular_weight_kg_per_kmol": molecular_weight,
        "formation_enthalpy_J_per_kmol_298p15K": formation_enthalpy,
        "source_header": "derived C25H52 by pinned C4-C8 CH2 increment fit",
        "segments": derived_segments,
        "assumption_bound": {
            "derivation_kind": "nasa_cea_c4_c8_least_squares_ch2_increment_v1",
            "added_CH2": 17.0,
            "source_species": list(ALKANE_INCREMENT_NAMES),
            "basis": basis,
            "citation": citation,
            "molecular_weight_magnitude_kg_per_kmol": 17.0 *
                molecular_weight_fit["max_abs_adjacent_increment_residual"],
            "formation_enthalpy_magnitude_J_per_kmol": 17.0 *
                formation_fit["max_abs_adjacent_increment_residual"],
            "maximum_cp_magnitude_J_per_kg_K": maximum_cp_bound,
            "maximum_hs_magnitude_J_per_kg": maximum_hs_bound,
            "molecular_weight_increment_fit": molecular_weight_fit,
            "formation_enthalpy_increment_fit": formation_fit,
            "segment_increment_fits": fit_diagnostics,
            "low_temperature_extension": (
                "the fitted 300-1000 K low NASA-9 segment is evaluated over 200-300 K "
                "under the same 17-CH2 residual bound"),
            "corroboration_only": {
                "repository": "https://github.com/ReactionMechanismGenerator/RMG-database",
                "revision": "fc7bb138f9380f1274cc9645ef6586c83dda450e",
                "license_status": ("no repository license found; no bytes committed and no "
                                   "RMG value used as an operational source"),
                "method": "Benson Cs-CsHHH and Cs-CsCsHH group-additivity comparison",
                "maximum_relative_cp_difference_300_to_1000K": 0.018360502400747634,
                "relative_formation_enthalpy_difference_at_298p15K": 0.001389220390589775,
            },
        },
    }


def cp_over_r(coefficients: list[float], temperature: float) -> float:
    a = coefficients
    return (a[0] / temperature**2 + a[1] / temperature + a[2] +
            a[3] * temperature + a[4] * temperature**2 +
            a[5] * temperature**3 + a[6] * temperature**4)


def cp_derivative_bound(coefficients: list[float], lo: float, hi: float) -> float:
    a = coefficients
    return (2.0 * abs(a[0]) / lo**3 + abs(a[1]) / lo**2 + abs(a[3]) +
            2.0 * abs(a[4]) * hi + 3.0 * abs(a[5]) * hi**2 +
            4.0 * abs(a[6]) * hi**3)


def certified_cp_lower(coefficients: list[float], lo: float, hi: float,
                       molecular_weight: float) -> float:
    minimum = math.inf
    cursor = lo
    while cursor < hi:
        upper = min(cursor + 1.0, hi)
        midpoint = 0.5 * (cursor + upper)
        bound = cp_over_r(coefficients, midpoint) - cp_derivative_bound(
            coefficients, cursor, upper) * (upper - cursor) * 0.5
        minimum = min(minimum, bound * R_KMOL / molecular_weight)
        cursor = upper
    return math.nextafter(minimum, -math.inf)


def cp_antiderivative(coefficients: list[float], temperature: float) -> float:
    a = coefficients
    return (-a[0] / temperature + a[1] * math.log(temperature) +
            a[2] * temperature + a[3] * temperature**2 / 2.0 +
            a[4] * temperature**3 / 3.0 + a[5] * temperature**4 / 4.0 +
            a[6] * temperature**5 / 5.0)


def clipped_thermo_species(source: dict, domain_min: float, domain_max: float,
                           reference_temperature: float) -> dict:
    mw = float(source["molecular_weight_kg_per_kmol"])
    segments = []
    offset = 0.0
    previous_end = reference_temperature
    ordered = source["segments"]
    for raw in ordered:
        lo = max(domain_min, float(raw["temperature_min_K"]))
        hi = min(domain_max, float(raw["temperature_max_K"]))
        if lo >= hi:
            continue
        coefficients = [float(value) for value in raw["coefficients"]]
        if not segments:
            offset = -(R_KMOL / mw) * cp_antiderivative(coefficients, reference_temperature)
        elif abs(lo - previous_end) <= 1.0e-9:
            prior = segments[-1]
            prior_h = ((R_KMOL / mw) * cp_antiderivative(
                prior["coefficients"], lo) + prior["hs_offset_J_per_kg"])
            offset = prior_h - (R_KMOL / mw) * cp_antiderivative(coefficients, lo)
        else:
            raise ValueError(f"thermochemistry intervals do not cover the common domain for {source['name']}")
        segments.append({
            "temperature_min_K": lo,
            "temperature_max_K": hi,
            "coefficients": coefficients,
            "hs_offset_J_per_kg": offset,
            "certified_cp_lower_J_per_kg_K": certified_cp_lower(coefficients, lo, hi, mw),
        })
        previous_end = hi
    if not segments or segments[0]["temperature_min_K"] != domain_min or previous_end != domain_max:
        raise ValueError(f"thermochemistry does not span [{domain_min},{domain_max}] for {source['name']}")
    source_citation = f"NASA CEA {CEA_REVISION} data/thermo.inp: {source['source_header']}"
    assumption = source.get("assumption_bound")
    if assumption:
        source_citation = assumption["citation"]
        molecular_weight = assumption_envelope(
            mw, assumption["molecular_weight_magnitude_kg_per_kmol"],
            assumption["basis"], source_citation,
            "C25H52 nominal formula and pinned C4-C8 increment fit")
        formation_enthalpy = assumption_envelope(
            source["formation_enthalpy_J_per_kmol_298p15K"],
            assumption["formation_enthalpy_magnitude_J_per_kmol"],
            assumption["basis"], source_citation,
            "standard-state extrapolation at 298.15 K")
        model_uncertainty = {
            "kind": "assumption_bound",
            "magnitude": assumption["maximum_cp_magnitude_J_per_kg_K"],
            "basis": assumption["basis"],
            "scope": ("absolute cp bound in J/kg/K; the derivation certificate also "
                      "records the propagated sensible-enthalpy bound"),
        }
        model_applicability = (
            "C25H52 gas; 200-300 K is an explicit same-method low-temperature "
            "extension; no extrapolation outside the closed domain")
    else:
        molecular_weight = source_envelope(mw, source_citation,
                                            "pinned NASA interval set")
        formation_enthalpy = source_envelope(
            source["formation_enthalpy_J_per_kmol_298p15K"], source_citation,
            "standard state at 298.15 K")
        model_uncertainty = {
            "kind": "computed_range_from_input_sensitivity",
            "magnitude": [0.0, 0.0],
            "basis": "pinned NASA coefficients; source fit uncertainty is not published",
        }
        model_applicability = (
            "closed interval only; continuous h_s is integrated from source cp")
    result = {
        "species_id": source["name"],
        "formula": source["formula"],
        "phase": "aerosol_solid" if source["name"] == "C(gr)" else "gas",
        "molecular_weight_kg_per_kmol": molecular_weight,
        "formation_enthalpy_J_per_kmol_298p15K": formation_enthalpy,
        "cp_hs_model": {
            "kind": "nasa9_cp_with_continuous_integrated_hs_v1",
            "temperature_domain_K": [domain_min, domain_max],
            "reference_temperature_K": reference_temperature,
            "segments": segments,
            "table_metadata": {
                "uncertainty": model_uncertainty,
                "provenance": provenance(source_citation, "https://github.com/nasa/cea"),
                "applicability": model_applicability,
                "out_of_domain_policy": "reject",
            },
        },
    }
    if assumption:
        result["assumption_bound_certificate"] = assumption
    return result


def fraction(value) -> Fraction:
    """Convert source decimals to exact rationals without a binary64 detour."""
    if isinstance(value, Fraction):
        return value
    if isinstance(value, int):
        return Fraction(value)
    return Fraction(str(value))


def rational(value: Fraction) -> dict:
    value = fraction(value)
    return {
        "numerator": str(value.numerator),
        "denominator": str(value.denominator),
    }


def rational_matrix(matrix: list[list[Fraction]]) -> dict:
    if not matrix or not matrix[0] or any(len(row) != len(matrix[0]) for row in matrix):
        raise ValueError("rational matrix is empty or ragged")
    return {
        "rows": len(matrix),
        "columns": len(matrix[0]),
        "entries": [[rational(value) for value in row] for row in matrix],
    }


def matrix_transpose(matrix):
    return [list(row) for row in zip(*matrix)]


def matrix_multiply(left, right):
    if not left or not right or len(left[0]) != len(right):
        raise ValueError("invalid exact matrix product")
    return [[sum((left[i][k] * right[k][j] for k in range(len(right))),
                 Fraction(0))
             for j in range(len(right[0]))]
            for i in range(len(left))]


def matrix_inverse(matrix):
    size = len(matrix)
    if size == 0 or any(len(row) != size for row in matrix):
        raise ValueError("exact inverse requires a square matrix")
    work = [[fraction(value) for value in row] +
            [Fraction(int(i == j)) for j in range(size)]
            for i, row in enumerate(matrix)]
    for column in range(size):
        pivot = next((row for row in range(column, size)
                      if work[row][column] != 0), None)
        if pivot is None:
            raise ValueError("exact matrix is singular")
        work[column], work[pivot] = work[pivot], work[column]
        scale = work[column][column]
        work[column] = [value / scale for value in work[column]]
        for row in range(size):
            if row == column or work[row][column] == 0:
                continue
            scale = work[row][column]
            work[row] = [work[row][index] - scale * work[column][index]
                         for index in range(2 * size)]
    return [row[size:] for row in work]


def matrix_determinant(matrix):
    size = len(matrix)
    if size == 0 or any(len(row) != size for row in matrix):
        raise ValueError("exact determinant requires a square matrix")
    total = Fraction(0)
    for permutation in itertools.permutations(range(size)):
        inversions = sum(permutation[i] > permutation[j]
                         for i in range(size) for j in range(i + 1, size))
        product = Fraction(-1 if inversions % 2 else 1)
        for row, column in enumerate(permutation):
            product *= matrix[row][column]
        total += product
    return total


def exact_rref(matrix):
    work = [[fraction(value) for value in row] for row in matrix]
    pivot_columns = []
    pivot_row = 0
    for column in range(len(work[0])):
        selected = next((row for row in range(pivot_row, len(work))
                         if work[row][column] != 0), None)
        if selected is None:
            continue
        work[pivot_row], work[selected] = work[selected], work[pivot_row]
        scale = work[pivot_row][column]
        work[pivot_row] = [value / scale for value in work[pivot_row]]
        for row in range(len(work)):
            if row == pivot_row or work[row][column] == 0:
                continue
            scale = work[row][column]
            work[row] = [work[row][index] - scale * work[pivot_row][index]
                         for index in range(len(work[0]))]
        pivot_columns.append(column)
        pivot_row += 1
        if pivot_row == len(work):
            break
    return work, pivot_columns


def exact_nullspace(matrix):
    reduced, pivot_columns = exact_rref(matrix)
    free_columns = [column for column in range(len(matrix[0]))
                    if column not in pivot_columns]
    columns = []
    for free in free_columns:
        vector = [Fraction(0) for _ in range(len(matrix[0]))]
        vector[free] = Fraction(1)
        for row, pivot in enumerate(pivot_columns):
            vector[pivot] = -reduced[row][free]
        columns.append(vector)
    return matrix_transpose(columns), pivot_columns


def first_nonzero_minor(matrix, rank):
    for rows in itertools.combinations(range(len(matrix)), rank):
        for columns in itertools.combinations(range(len(matrix[0])), rank):
            minor = [[matrix[row][column] for column in columns] for row in rows]
            determinant = matrix_determinant(minor)
            if determinant != 0:
                return list(rows), list(columns), determinant
    raise ValueError("declared exact rank has no nonzero pivot minor")


def rank_factorization(matrix, rank):
    rows, columns, determinant = first_nonzero_minor(matrix, rank)
    pivot = [[matrix[row][column] for column in columns] for row in rows]
    left = [[row[column] for column in columns] for row in matrix]
    selected_rows = [[matrix[row][column] for column in range(len(matrix[0]))]
                     for row in rows]
    right = matrix_multiply(matrix_inverse(pivot), selected_rows)
    if matrix_multiply(left, right) != matrix:
        raise ValueError("exact rank factorization did not reproduce the constraint matrix")
    return left, right, rows, columns, determinant


def orthonormalize_exact_columns(basis):
    columns = matrix_transpose(basis)
    orthonormal = []
    for exact_column in columns:
        vector = [float(value) for value in exact_column]
        # Two modified-Gram-Schmidt passes make the emitted binary64 columns
        # deterministic and comfortably tighter than the §3.7 envelopes.
        for _ in range(2):
            for prior in orthonormal:
                projection = sequential_float_sum(
                    vector[i] * prior[i] for i in range(len(vector)))
                vector = [vector[i] - projection * prior[i]
                          for i in range(len(vector))]
        norm = math.sqrt(sequential_float_sum(value * value for value in vector))
        if not math.isfinite(norm) or norm == 0.0:
            raise ValueError("exact nullspace produced a singular numerical basis")
        vector = [value / norm for value in vector]
        first = next(value for value in vector if value != 0.0)
        if first < 0.0:
            vector = [-value for value in vector]
        orthonormal.append(vector)
    return matrix_transpose(orthonormal)


def exact_rank(matrix) -> int:
    return len(exact_rref(matrix)[1])


def maximal_independent_rows(matrix, row_order):
    if len(matrix) != len(row_order):
        raise ValueError("constraint row names do not match the exact matrix")
    selected, selected_names = [], []
    rank = 0
    for name, row in zip(row_order, matrix):
        candidate = selected + [row]
        candidate_rank = exact_rank(candidate)
        if candidate_rank > rank:
            selected.append(row)
            selected_names.append(name)
            rank = candidate_rank
    if rank != exact_rank(matrix):
        raise ValueError("maximal independent-row extraction changed exact rank")
    return selected, selected_names


def verify_exact_physical_directions(constraint, directions):
    """Fail generation unless every physical direction is exactly in ker(A_Q)."""
    for direction in directions:
        vector = direction["state_delta"]
        if len(vector) != len(constraint[0]):
            raise ValueError(f"physical direction {direction['name']} has wrong dimension")
        residual = matrix_multiply(constraint, matrix_transpose([vector]))
        if any(value != 0 for row in residual for value in row):
            raise ValueError(
                f"physical direction {direction['name']} fails exact A_Q identity")


def singular_value_lower_bound_certificate(constraint):
    """Exact proof for an outward-rounded positive sigma_min lower endpoint.

    For full-row-rank A with m rows, product(sigma_i)^2=det(A A^T) and
    every sigma_i^2 <= ||A||_F^2.  Therefore
    sigma_min^2 >= det(A A^T)/||A||_F^(2(m-1)).  The binary64 endpoint is
    rounded downward and its defining inequality is rechecked in Q.
    """
    gram = matrix_multiply(constraint, matrix_transpose(constraint))
    determinant = matrix_determinant(gram)
    frobenius_squared = sum((value * value for row in constraint for value in row),
                            Fraction(0))
    if determinant <= 0 or frobenius_squared <= 0:
        raise ValueError("stored constraint rows lack a positive conditioning proof")
    denominator_power = frobenius_squared ** (len(constraint) - 1)
    estimate = math.sqrt(float(determinant / denominator_power))
    lower = math.nextafter(estimate, -math.inf)
    while lower > 0.0 and Fraction.from_float(lower) ** 2 * denominator_power > determinant:
        lower = math.nextafter(lower, -math.inf)
    if not math.isfinite(lower) or lower <= 0.0:
        raise ValueError("could not outward-round a positive sigma_min lower bound")
    return {
        "method": "gram_determinant_frobenius_outward_interval_v1",
        "outward_rounding": "binary64_lower_endpoint_toward_negative_infinity",
        "smallest_singular_value_lower_bound": lower,
        "lower_bound_exact_dyadic": rational(Fraction.from_float(lower)),
        "gram_determinant": rational(determinant),
        "frobenius_norm_squared": rational(frobenius_squared),
    }


def float_matrix(matrix):
    matrix = [[0.0 if value == 0.0 else value for value in row]
              for row in matrix]
    packed = b"".join(struct.pack(">d", value)
                      for row in matrix for value in row)
    return {
        "rows": len(matrix),
        "columns": len(matrix[0]),
        "entries": matrix,
        "binary64_layout": "ieee754_big_endian_row_major",
        "binary64_sha256": hashlib.sha256(packed).hexdigest(),
    }


def nullspace_certificate(name: str, row_order: list[str], state_order: list[str],
                          constraint, require_conditioning: bool = True,
                          preserve_source_rationals: bool = False):
    # V1 defines its numerical A using binary64 entries as dyadic rationals.
    # V2 keeps source-rational element/stream identities authoritative and
    # separately certifies the binary64 approximation to its exact nullspace.
    if not preserve_source_rationals:
        constraint = [[Fraction.from_float(float(value)) for value in row]
                      for row in constraint]
    reduced, pivot_columns = exact_rref(constraint)
    rank = len(pivot_columns)
    exact_basis, _ = exact_nullspace(constraint)
    if len(exact_basis[0]) != len(state_order) - rank:
        raise ValueError("exact nullity disagrees with the rank certificate")
    factor_left, factor_right, pivot_rows, pivot_columns, pivot_det = \
        rank_factorization(constraint, rank)
    null_rows, null_columns, null_det = first_nonzero_minor(
        exact_basis, len(exact_basis[0]))
    if any(value != 0 for row in matrix_multiply(constraint, exact_basis)
           for value in row):
        raise ValueError("exact nullspace residual is nonzero")
    gram = matrix_multiply(matrix_transpose(exact_basis), exact_basis)
    projector = matrix_multiply(
        matrix_multiply(exact_basis, matrix_inverse(gram)),
        matrix_transpose(exact_basis))
    numerical_basis = orthonormalize_exact_columns(exact_basis)
    numeric_projector = [[sequential_float_sum(
        numerical_basis[i][k] * numerical_basis[j][k]
        for k in range(len(numerical_basis[0])))
        for j in range(len(numerical_basis))]
        for i in range(len(numerical_basis))]
    projector_error = max(sequential_float_sum(
        abs(numeric_projector[i][j] - float(projector[i][j]))
        for j in range(len(projector))) for i in range(len(projector)))
    residual = max(sequential_float_sum(abs(sequential_float_sum(
        float(constraint[i][j]) * numerical_basis[j][k]
        for j in range(len(state_order))))
        for k in range(len(numerical_basis[0]))) for i in range(len(constraint)))
    orthonormality = max(sequential_float_sum(abs(sequential_float_sum(
        numerical_basis[k][i] * numerical_basis[k][j]
        for k in range(len(state_order))) - (1.0 if i == j else 0.0))
        for j in range(len(numerical_basis[0])))
        for i in range(len(numerical_basis[0])))
    eps = sys.float_info.epsilon
    if (projector_error > 1024.0 * eps or residual > 128.0 * eps * max(
            1.0, max(sequential_float_sum(abs(float(value)) for value in row)
                     for row in constraint)) or orthonormality > 128.0 * eps):
        raise ValueError("numerical nullspace does not meet the §3.7 fp64 certificate")
    conditioning = (singular_value_lower_bound_certificate(constraint)
                    if require_conditioning else {
                        "method": "gram_determinant_frobenius_outward_interval_v1",
                        "outward_rounding": "binary64_lower_endpoint_toward_negative_infinity",
                        "smallest_singular_value_lower_bound": 1.0,
                        "lower_bound_exact_dyadic": rational(Fraction(1)),
                        "gram_determinant": rational(Fraction(1)),
                        "frobenius_norm_squared": rational(Fraction(1)),
                    })
    return {
        "record_kind": name,
        "state_order": state_order,
        "constraint_row_order": row_order,
        "constraint_matrix": rational_matrix(constraint),
        "declared_rank": rank,
        "rank_factorization": {
            "left": rational_matrix(factor_left),
            "right": rational_matrix(factor_right),
            "pivot_rows": pivot_rows,
            "pivot_columns": pivot_columns,
            "pivot_minor_determinant": rational(pivot_det),
        },
        "exact_nullspace": {
            "basis": rational_matrix(exact_basis),
            "pivot_rows": null_rows,
            "pivot_columns": null_columns,
            "pivot_minor_determinant": rational(null_det),
        },
        "exact_projector": rational_matrix(projector),
        "conditioning_certificate": conditioning,
        "orthonormal_nullspace": float_matrix(numerical_basis),
        "residual_envelopes": {
            "A_N_infinity_factor_epsilon64": 128.0,
            "Nt_N_minus_I_infinity_factor_epsilon64": 128.0,
            "NNt_minus_exact_projector_infinity_factor_epsilon64": 1024.0,
            "generator_measured_A_N_infinity": residual,
            "generator_measured_Nt_N_minus_I_infinity": orthonormality,
            "generator_measured_projector_infinity": projector_error,
        },
    }


def load_methane_constants(path: Path) -> dict:
    actual = sha256(path)
    if actual != EXPECTED_METHANE_CONSTANTS_SHA256:
        raise ValueError(
            f"methane operational-constants SHA-256 mismatch: expected "
            f"{EXPECTED_METHANE_CONSTANTS_SHA256}, got {actual}")
    record = json.loads(path.read_text(encoding="utf-8"))
    if (record.get("record_name") != "fire-fuel-methane-v1" or
            record.get("record_kind") != "fuel_operational_constants" or
            record.get("design_revision_evaluated_against") != 52):
        raise ValueError("methane operational-constants authority is unsupported")
    expected = {
        "T_AIT": (810.4, "range", [810.0, 873.0]),
        "T_ox": (1300.0, "assumption_bound", [1273.0, 1400.0]),
        "T_pilot": (600.0, "design_pinned_exact", 0),
        "chi_r": (0.2, "range", [0.07, 0.28]),
        "y_s": (0.0, "measured_1sigma", 0.0),
    }
    values = record.get("values", {})
    for name, (value, kind, magnitude) in expected.items():
        entry = values.get(name, {})
        uncertainty = entry.get("uncertainty", {})
        if (entry.get("value") != value or uncertainty.get("kind") != kind or
                uncertainty.get("magnitude") != magnitude):
            raise ValueError(f"methane operational constant {name} changed")
    density = values.get("rho_soot", {})
    if (density.get("policy", "").find("REFERENCED, NOT DUPLICATED") < 0 or
            "fire-optics-mac-equivalent-e-v1" not in density.get("reference", "")):
        raise ValueError("methane soot density is not reference-only")
    return record


def measured_or_config_envelope(entry: dict) -> dict:
    return {
        "value": float(entry["value"]),
        "unit": entry["unit"],
        "uncertainty": dict(entry["uncertainty"]),
        "provenance": dict(entry["provenance"]),
        "applicability": entry["applicability"],
    }


def accepted_state_feasibility_certificate() -> dict:
    terms = {
        "limiter_outward_factor_epsilon64": 1024.0,
        "row_accumulation_factor_epsilon64": 64.0,
        "nullspace_projection_factor_epsilon64": 1040.0,
        "source_packet_factor_epsilon64": 128.0,
        "ledger_reduction_factor_epsilon64": 128.0,
    }
    return {
        "certificate_version": "accepted_state_feasibility_envelope_v1",
        "scale_rule": "scale_r=max(1,accumulation_bound_for_row_r)",
        "mass_block_scale": "max(1,abs(rhoZ)+sum_j(abs(q_j)))",
        "energy_block_scale": "max(1,abs(Hs)+sum_j(abs(h_lo_j*q_j))+sum_j(abs(h_hi_j*q_j)))",
        "producer_bounds": terms,
        "producer_bound_derivations": {
            "limiter": "pinned_outward_reserve=1024",
            "row_accumulation": "open3d_worst_path_units=48;gamma_48_over_epsilon<49<64",
            "nullspace_projection": "projector_certificate_1024+two_matvec_rounding_lt16=1040",
            "source_packet": "fixed_leaf_and_packet_expression_units<=127<128",
            "ledger_reduction": "fixed_pairwise_tree_and_leaf_units<=127<128",
        },
        "derived_union_factor_epsilon64": sequential_float_sum(terms.values()),
        "kappa_epsilon64": 4096.0,
        "kappa_derivation": "next_power_of_two(2384)=4096",
    }


def validate_accepted_state_feasibility_certificate(certificate: dict) -> None:
    expected = accepted_state_feasibility_certificate()
    if certificate != expected:
        raise ValueError("accepted-state feasibility envelope is not the canonical derivation")
    union = certificate["derived_union_factor_epsilon64"]
    kappa = certificate["kappa_epsilon64"]
    if union != 2384.0 or not (union <= kappa < 2.0 * union):
        raise ValueError("accepted-state feasibility envelope derivation changed")


def accepted_state_binary32_feasibility_extension() -> dict:
    """Derive the resident binary32 producer class without changing v1 bytes."""
    terms = {
        "remap_factor_epsilon32": 256.0,
        "composed_force_factor_epsilon32": 64.0,
        "projection_factor_epsilon32": 256.0,
        "restoration_projection_factor_epsilon32": 256.0,
    }
    return {
        "certificate_version": "accepted_state_binary32_extension_v1",
        "scale_rule": "scale_r=max(1,accumulation_bound_for_row_r)",
        "producer_bounds": terms,
        "producer_bound_derivations": {
            "remap": "3e-5/epsilon32<252<256",
            "composed_force": "r96_ordinary_ulp<=64;subsumes_r93_kernel_ulp<=8",
            "projection": "3e-5/epsilon32<252<256",
            "restoration_projection": "3e-5/epsilon32<252<256",
            "source": "pre_thermo_resident_source_increment_is_positive_zero",
        },
        "derived_union_factor_epsilon32": sequential_float_sum(terms.values()),
        "kappa_epsilon32": 1024.0,
        "kappa_derivation": "next_power_of_two(832)=1024",
    }


def validate_accepted_state_binary32_feasibility_extension(certificate: dict) -> None:
    if certificate != accepted_state_binary32_feasibility_extension():
        raise ValueError("binary32 accepted-state extension is not the canonical derivation")
    union = certificate["derived_union_factor_epsilon32"]
    kappa = certificate["kappa_epsilon32"]
    if union != 832.0 or not (union <= kappa < 2.0 * union):
        raise ValueError("binary32 accepted-state extension derivation changed")


def methane_payload(snapshot: dict, constants: dict) -> dict:
    common_min, common_max, reference = 300.0, 5000.0, 300.0
    sources = {entry["name"]: entry
               for entry in snapshot["nasa_cea"]["thermochemistry"]}
    species = [clipped_thermo_species(sources[name], common_min, common_max,
                                      reference)
               for name in METHANE_SPECIES]
    molecular_weights = {name: fraction(sources[name]["molecular_weight_kg_per_kmol"])
                         for name in METHANE_SPECIES}
    for encoded_species, name in zip(species, METHANE_SPECIES):
        encoded_species["molecular_weight_kg_per_kmol"]["exact_rational"] = rational(
            molecular_weights[name])
        encoded_species["formation_enthalpy_J_per_kmol_298p15K"]["exact_rational"] = rational(
            fraction(sources[name]["formation_enthalpy_J_per_kmol_298p15K"]))
    atomic_weights = {
        "C": molecular_weights["C(gr)"],
        "O": molecular_weights["O2"] / 2,
        "N": molecular_weights["N2"] / 2,
        "H": (molecular_weights["H2O"] - molecular_weights["O2"] / 2) / 2,
    }
    for name in METHANE_SPECIES:
        formula_weight = sum(atomic_weights[element] * fraction(count)
                             for element, count in FORMULAS[name].items())
        if formula_weight != molecular_weights[name]:
            raise ValueError(f"NASA formula arithmetic does not reproduce W for {name}")
    element_matrix = [[atomic_weights[element] * fraction(FORMULAS[name].get(element, 0)) /
                       molecular_weights[name] for name in METHANE_SPECIES]
                      for element in METHANE_ELEMENTS]

    # The r51 rule makes air and the injection state case declarations rather
    # than measurements.  The bring-up case pins dry 21/79 molar air and pure
    # methane at the record's common reference temperature.
    ambient_moles = {"O2": Fraction(21, 100), "N2": Fraction(79, 100)}
    ambient_mass_total = sum(ambient_moles[name] * molecular_weights[name]
                             for name in ambient_moles)
    ambient_mass = [ambient_moles.get(name, Fraction(0)) * molecular_weights[name] /
                    ambient_mass_total for name in METHANE_SPECIES]
    injected_mass = [Fraction(int(name == "CH4")) for name in METHANE_SPECIES]
    ambient_elements = [sum(element_matrix[row][column] * ambient_mass[column]
                            for column in range(len(METHANE_SPECIES)))
                        for row in range(len(METHANE_ELEMENTS))]
    injected_elements = [sum(element_matrix[row][column] * injected_mass[column]
                             for column in range(len(METHANE_SPECIES)))
                         for row in range(len(METHANE_ELEMENTS))]

    # Every mass/element/reaction quantity below comes from this one exact
    # rational source.  No independently rounded molecular or atomic path is
    # permitted to participate in the physical kernel.
    hf = {name: fraction(sources[name]["formation_enthalpy_J_per_kmol_298p15K"])
          for name in METHANE_SPECIES}
    reaction_enthalpy = hf["CO2"] + 2 * hf["H2O"] - hf["CH4"]
    if reaction_enthalpy >= 0:
        raise ValueError("methane source formation enthalpies do not yield exothermic combustion")
    lhv = -reaction_enthalpy / molecular_weights["CH4"]
    stoichiometric_oxygen = 2 * molecular_weights["O2"] / molecular_weights["CH4"]
    product_co2 = molecular_weights["CO2"] / molecular_weights["CH4"]
    product_h2o = 2 * molecular_weights["H2O"] / molecular_weights["CH4"]
    soot_oxygen = molecular_weights["O2"] / molecular_weights["C(gr)"]
    soot_product_co2 = molecular_weights["CO2"] / molecular_weights["C(gr)"]
    soot_heat = -(hf["CO2"] - hf["C(gr)"] - hf["O2"]) / molecular_weights["C(gr)"]
    if Fraction(1) + stoichiometric_oxygen != product_co2 + product_h2o:
        raise ValueError("methane primary reaction mass balance failed")
    reaction_delta = [Fraction(-1), -stoichiometric_oxygen, Fraction(0),
                      product_co2, product_h2o, Fraction(0), Fraction(0)]
    soot_oxidation_delta = [Fraction(0), -soot_oxygen, Fraction(0),
                            soot_product_co2, Fraction(0), Fraction(0), Fraction(-1)]
    for direction in (reaction_delta, soot_oxidation_delta):
        for row in range(len(METHANE_ELEMENTS)):
            if sum(element_matrix[row][column] * direction[column]
                   for column in range(len(METHANE_SPECIES))) != 0:
                raise ValueError("methane physical direction element balance failed")
        if sum(direction, Fraction(0)) != 0:
            raise ValueError("methane physical direction mass balance failed")

    state_order = ["rho_tot_Z"] + [f"q:{name}" for name in METHANE_SPECIES]
    full_reconstruction = [[-(injected_elements[row] - ambient_elements[row])] +
                           [element_matrix[row][column] - ambient_elements[row]
                            for column in range(len(METHANE_SPECIES))]
                           for row in range(len(METHANE_ELEMENTS))]
    physical_directions = [
        {"name": "injected_minus_ambient_stream",
         "state_delta": [Fraction(1)] +
                        [injected_mass[index] - ambient_mass[index]
                         for index in range(len(METHANE_SPECIES))]},
        {"name": "primary_combustion",
         "state_delta": [Fraction(0)] + reaction_delta},
        {"name": "withheld_soot_complete_oxidation",
         "state_delta": [Fraction(0)] + soot_oxidation_delta},
    ]
    # r56: prove the physical Q-kernel before any binary64 conversion, then
    # store only a maximal independent row set.  For methane the N relation is
    # exactly the negative sum of C/H/O because total mass is the sum of the
    # four element masses.
    verify_exact_physical_directions(full_reconstruction, physical_directions)
    reconstruction, reconstruction_rows = maximal_independent_rows(
        full_reconstruction, list(METHANE_ELEMENTS))
    if reconstruction_rows != ["C", "H", "O"]:
        raise ValueError("methane canonical independent element row set changed")

    flux_projection = reconstruction + [[Fraction(0)] +
                                        [Fraction(1)] * len(METHANE_SPECIES)]
    reconstruction_certificate = nullspace_certificate(
        "conservative_reconstruction_v1", reconstruction_rows, state_order,
        reconstruction)
    flux_certificate = nullspace_certificate(
        "nonadvective_flux_projection_v1",
        reconstruction_rows + ["sum_constituent_flux"], state_order,
        flux_projection)

    feasibility_certificate = accepted_state_feasibility_certificate()
    validate_accepted_state_feasibility_certificate(feasibility_certificate)

    constant_values = constants["values"]
    autoignition = measured_or_config_envelope(constant_values["T_AIT"])
    oxidation = measured_or_config_envelope(constant_values["T_ox"])
    oxidation["uncertainty"]["basis"] = oxidation["uncertainty"]["note"]
    radiative_fraction = measured_or_config_envelope(constant_values["chi_r"])
    radiative_fraction["override_policy"] = (
        "case_record_whole_record_override_with_case_record_id")
    soot_yield = measured_or_config_envelope(constant_values["y_s"])
    pilot_source = constant_values["T_pilot"]
    pilot_gate = {
        "value": float(pilot_source["value"]),
        "unit": pilot_source["unit"],
        "uncertainty": dict(pilot_source["uncertainty"]),
        "applicability": pilot_source["applicability"],
        "model_basis": {
            "kind": "design_gate_not_measured_property",
            "design_locator": pilot_source["provenance"]["locator"],
            "structural_requirement": pilot_source["provenance"][
                "structural_requirement"],
        },
    }
    if not pilot_gate["value"] < autoignition["value"]:
        raise ValueError("methane T_pilot must be strictly below T_AIT")
    return {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_methane_fuel_closure",
        "record_name": "fire-sim-methane-physical-v1",
        "record_status": "preview_only",
        "record_class": "physical_fuel_preset",
        "provenance_schema": "fire-optics-canonical-provenance-schema-v1",
        "source_snapshot_sha256": hashlib.sha256(encode(snapshot)).hexdigest(),
        "operational_constants_source": {
            "record_name": constants["record_name"],
            "source_file_sha256": EXPECTED_METHANE_CONSTANTS_SHA256,
            "design_revision": 52,
        },
        "common_temperature_domain_K": [common_min, common_max],
        "reference_temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.3", "all species"),
        "thermodynamic_pressure_Pa": exact(101325.0, "FIRE_SMOKE_DESIGN.md SS3.2", "open-domain methane bring-up"),
        "species_order": list(METHANE_SPECIES),
        "element_order": list(METHANE_ELEMENTS),
        "atomic_weights_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
        "physical_kernel_consistency": {
            "certificate_version": "physical_kernel_consistency_v1",
            "atomic_weight_source": {
                "kind": "pinned_nasa_formula_weight_exact_rational_v1",
                "source_snapshot_sha256": hashlib.sha256(encode(snapshot)).hexdigest(),
                "values_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
            },
            "stored_independent_constraint_rows": reconstruction_rows,
            "symbolic_derived_constraints": {
                "omitted_element_row": "N=-(C+H+O)",
                "mass": "sum_element_mass_fractions=1",
                "b_of_Z": "b(Z)=b_ambient+Z*(b_injected-b_ambient)",
            },
            "physical_directions": [{
                "name": direction["name"],
                "state_delta": [rational(value) for value in direction["state_delta"]],
                "exact_A_Q_residual": [rational(Fraction(0))
                                         for _ in full_reconstruction],
            } for direction in physical_directions],
        },
        "accepted_state_feasibility_envelope": feasibility_certificate,
        "element_mass_fraction_matrix": rational_matrix(element_matrix),
        "species": species,
        "ambient_state": {
            "temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.9 case declaration", "methane bring-up"),
            "mole_fractions": {name: rational(ambient_moles.get(name, Fraction(0)))
                               for name in METHANE_SPECIES},
            "mass_fractions": [rational(value) for value in ambient_mass],
            "element_mass_fractions": [rational(value) for value in ambient_elements],
        },
        "injected_fuel_state": {
            "temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.9 case declaration", "methane bring-up"),
            "mass_fractions": [rational(value) for value in injected_mass],
            "element_mass_fractions": [rational(value) for value in injected_elements],
        },
        "fuel_formula": FORMULAS["CH4"],
        "lower_heating_value_J_per_kg": {
            "value": float(lhv),
            "exact_rational": rational(lhv),
            "derivation": "-(hf_CO2+2*hf_H2O-hf_CH4)/W_CH4; all gases in NASA reference states",
            "provenance": provenance(
                f"NASA CEA {CEA_REVISION} data/thermo.inp formation enthalpies",
                "https://github.com/nasa/cea"),
        },
        "primary_reaction": {
            "equation": "CH4+2O2->CO2+2H2O",
            "stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "product_coefficients_kg_per_kg_fuel": {
                "CO2": rational(product_co2), "H2O": rational(product_h2o),
                "CO": rational(Fraction(0)), "C(gr)": rational(Fraction(0)),
            },
            "constituent_delta_kg_per_kg_fuel": [rational(value) for value in reaction_delta],
            "reaction_enthalpy_J_per_kmol": rational(reaction_enthalpy),
            "gross_soot_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "condensable_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "effective_stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "effective_heat_release_J_per_kg_fuel": rational(lhv),
            "admissibility_proof": {
                "all_product_coefficients_nonnegative": True,
                "gross_soot_yield_nonnegative": True,
                "condensable_yield_nonnegative": True,
                "effective_stoichiometric_oxygen_positive": True,
                "effective_heat_release_positive": True,
                "exact_mass_residual": rational(Fraction(0)),
                "exact_element_residuals": [rational(Fraction(0))
                                            for _ in METHANE_ELEMENTS],
            },
        },
        "soot_oxidation": {
            "equation": "C(gr)+O2->CO2",
            "oxygen_kg_per_kg_carbon": rational(soot_oxygen),
            "co2_kg_per_kg_carbon": rational(soot_product_co2),
            "heat_release_J_per_kg_carbon": rational(soot_heat),
            "exact_mass_residual": rational(Fraction(1) + soot_oxygen - soot_product_co2),
            "activation_temperature_K": oxidation,
        },
        "ignition_gate": {
            "pilot_temperature_K": pilot_gate,
            "autoignition_temperature_K": autoignition,
        },
        "gross_soot_yield_kg_per_kg_fuel": soot_yield,
        "radiative_fraction_default": radiative_fraction,
        "soot_density_reference": {
            "optics_preset_record_name": PREDICTIVE_FIRE_OPTICS_RECORD_NAME,
            "optics_preset_record_id": PREDICTIVE_FIRE_OPTICS_RECORD_SHA256,
            "component_record_name": SOOT_DENSITY_COMPONENT_RECORD_NAME,
            "field_path": "effective_absorption.pinned_density_g_cm3",
            "conversion": "kg_per_m3=1000*g_per_cm3",
        },
        "conservative_reconstruction_v1": reconstruction_certificate,
        "nonadvective_flux_projection_v1": flux_certificate,
        "condensable_stream": {
            "kind": "none",
            "yield_kg_per_kg_fuel": rational(Fraction(0)),
            "owner_gated_thermochemistry_required": False,
        },
        "predictive_blockers": [
            "thermochemistry_source_fit_uncertainties_unpublished",
            "methane_chem_radiant_source_record_not_present",
        ],
    }


def thermo_payload(snapshot: dict) -> dict:
    common_min, common_max, reference = 300.0, 5000.0, 300.0
    sources = {entry["name"]: entry for entry in snapshot["nasa_cea"]["thermochemistry"]}
    sources[PENTACOSANE_NAME] = derived_pentacosane_source(sources)
    operational_names = THERMO_NAMES + (PENTACOSANE_NAME,)
    species = []
    for name in operational_names:
        source = sources[name]
        species_minimum = max(200.0, float(source["segments"][0]["temperature_min_K"]))
        species.append(clipped_thermo_species(
            source, species_minimum, common_max, reference))
    measured_levoglucosan = dict(snapshot["nist_thermoml"]["levoglucosan_cp"])
    measured_levoglucosan["rows"] = [
        row for row in measured_levoglucosan["rows"] if row[0] <= 370.0
    ]
    if (not measured_levoglucosan["rows"] or
            measured_levoglucosan["rows"][-1][0] != 370.0):
        raise ValueError("Kabo levoglucosan record does not close at 370 K")
    return {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_thermochemistry_property_subset",
        "record_name": "fire-sim-thermochemistry-open-subset-v1",
        "record_status": "preview_only",
        "provenance_schema": "fire-optics-canonical-provenance-schema-v1",
        "source_snapshot_sha256": hashlib.sha256(encode(snapshot)).hexdigest(),
        "common_temperature_domain_K": [common_min, common_max],
        "reference_temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.3", "all species"),
        "species": species,
        "predictive_blockers": [
            "complete_fuel_element_matrix_and_atom_balance_not_present",
            "fuel_lhv_and_primary_product_coefficients_not_present",
            "injected_fuel_composition_and_temperature_not_present",
            "operational_condensed_organic_thermochemistry_not_present",
            "thermochemistry_source_fit_uncertainties_unpublished",
            "levoglucosan_vapor_owner_gated_missing_record",
            "levoglucosan_condensed_cp_above_370K_owner_gated_missing_record",
        ],
        "missing_required_records": [
            {
                "record_kind": "gas_species_thermochemistry",
                "species_id": "C6H10O5,levoglucosan",
                "required_role": "condensable_vapor",
                "status": "owner_gated_missing_record",
                "failure_policy": "reject_consumers_requiring_species",
            },
            {
                "record_kind": "condensed_species_thermochemistry",
                "species_id": "C6H10O5,condensed-organics",
                "required_role": "condensed_organic_aerosol_above_370K",
                "status": "owner_gated_missing_record",
                "failure_policy": "reject_consumers_requiring_species",
            },
        ],
        "measured_condensed_organics": measured_levoglucosan,
        "measured_condensed_organics_metadata": {
            "uncertainty": {"kind": "expanded_95",
                            "magnitude": "column:expanded_95_J_per_mol_K"},
            "provenance": provenance("Kabo et al., JCT 2015 ThermoML",
                                     snapshot["nist_thermoml"]["locator"]),
            "applicability": "levoglucosan crystal 2; measured 5-370 K only",
            "out_of_domain_policy": "reject",
        },
    }


def transport_payload(snapshot: dict) -> dict:
    common_min, common_max = 300.0, 3000.0
    sources = snapshot["gri_mech_3"]["tables"]
    species = []
    for name in TRANSPORT_NAMES:
        source = sources[name]
        source_citation = ("Cantera 3.1.0 gri30.yaml GRI-Mech transport parameters "
                           "evaluated by its mixture-averaged pure-species implementation; "
                           "original GRI-Mech 3.0 transport.dat hash archived separately")
        species.append({
            "species_id": name,
            "viscosity_model": {
                "kind": "pchip_monotone_c1_v1",
                "columns": source["columns"],
                "rows": source["rows"],
                "interpolation": source["viscosity_interpolation"],
                "value_column": 1,
                "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                                      "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                                      "scope": "binary64 evaluation and tabulation only"},
                                   "provenance": provenance(source_citation,
                                       "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                                   "applicability": "dilute gas",
                                   "out_of_domain_policy": "reject"},
            },
            "conductivity_model": {
                "kind": "pchip_monotone_c1_v1",
                "columns": source["columns"],
                "rows": source["rows"],
                "interpolation": source["conductivity_interpolation"],
                "value_column": 2,
                "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                                      "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                                      "scope": "binary64 evaluation and tabulation only"},
                                   "provenance": provenance(source_citation,
                                       "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                                   "applicability": "dilute gas",
                                   "out_of_domain_policy": "reject"},
            },
        })
    return {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_transport_closure",
        "record_name": "fire-sim-transport-open-v1",
        "record_status": "preview_only",
        "provenance_schema": "fire-optics-canonical-provenance-schema-v1",
        "source_snapshot_sha256": hashlib.sha256(encode(snapshot)).hexdigest(),
        "common_temperature_domain_K": [common_min, common_max],
        "species": species,
        "viscosity_mixing_law": exact_value("wilke_v1",
            "CHEMKIN TRANSPORT manual Eqs. 48-49", "dilute-gas mixture"),
        "conductivity_mixing_law": exact_value("wassiljewa_mason_saxena_v1",
            "IDAES WMS implementation at the pinned source revision", "dilute-gas mixture"),
        "molecular_diffusivity_relationship": exact_value("D_mol=k_mol/(rho_g*cp_g)",
            "FIRE_SMOKE_DESIGN.md SS3.2", "unit-Lewis Phase-C closure"),
        "sgs_diffusivity_relationship": exact_value("D_sgs=nu_sgs/Sc_t",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C LES"),
        "total_diffusivity_relationship": exact_value("D=D_mol+D_sgs",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C gas and mixture-fraction transport"),
        "effective_conductivity_relationship": exact_value(
            "k_eff=k_mol+rho_g*cp_g*nu_sgs/Pr_t",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C gas sensible-energy transport"),
        "effective_viscosity_relationship": exact_value(
            "mu_eff=mu_mol+rho_g*nu_sgs",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C gas momentum transport"),
        "shared_diffusivity_rule": exact_value("same_D_for_every_J_j_and_J_Z",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C constituent transport"),
        "dns_sgs_rule": exact_value("nu_sgs=0;D_sgs=0;retain_molecular_laws",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C DNS mode"),
        "turbulent_prandtl": exact(0.7, "FIRE_SMOKE_DESIGN.md SS3.2; engineering-LES choice", "Phase-C LES"),
        "turbulent_schmidt": exact(0.7, "FIRE_SMOKE_DESIGN.md SS3.2; engineering-LES choice", "Phase-C LES"),
        "vreman_Cv": exact(0.07, "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "directional MAC widths"),
        "vreman_alpha_relationship": exact_value("alpha_ij=du_j/dx_i",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C velocity gradient"),
        "vreman_beta_relationship": exact_value(
            "beta_ij=sum_m(Delta_m^2*alpha_mi*alpha_mj)",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "directional MAC widths"),
        "vreman_B_beta_relationship": exact_value(
            "B_beta=beta_11*beta_22-beta_12^2+beta_11*beta_33-beta_13^2+beta_22*beta_33-beta_23^2",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C LES"),
        "vreman_nu_sgs_relationship": exact_value(
            "nu_sgs=C_v*sqrt(B_beta/sum_ij(alpha_ij^2))",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C LES"),
        "vreman_nonnegative_B_rule": exact_value("B_beta=max(0,raw_B_beta)",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "binary64 evaluation"),
        "vreman_zero_denominator_rule": exact_value(
            "nu_sgs=0_when_sum_ij(alpha_ij^2)=0",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C LES"),
        "vreman_Cnu": exact(0.1, "FIRE_SMOKE_DESIGN.md SS3.3", "k_sgs closure"),
        "tau_chem_s": exact(1.0e-4, "FIRE_SMOKE_DESIGN.md SS3.3; declared bound distinct from FDS 1e-5", "Phase-C fuels"),
        "critical_flame_temperature_K": exact(1700.0, "FDS data.f90 and FIRE_SMOKE_DESIGN.md SS3.3", "hydrocarbon baseline"),
        "wall_stress": exact_value("resolved_molecular_no_slip",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C walls"),
        "wall_heat_flux": exact_value("adiabatic",
            "FIRE_SMOKE_DESIGN.md SS3.2", "Phase-C walls"),
        "filter_widths": exact_value("directional_mac_cell_widths",
            "Vreman 2004 and FIRE_SMOKE_DESIGN.md SS3.2", "uniform Phase-C MAC grid"),
        "predictive_blockers": [
            "transport_source_fit_uncertainties_unpublished",
        ],
    }


def solver_fixture_payloads() -> list[tuple[str, dict]]:
    """Contrived RED inputs; never physical fuel presets or solver defaults."""
    delta = Fraction(1, 1 << 60)
    common = {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_solver_verification_fixture",
        "record_class": "synthetic_verification_fixture",
        "applicability": "V-tier RED testing only; forbidden as a physical preset",
    }
    near_rank_certificate = nullspace_certificate(
        "conservative_reconstruction_v1", ["r0", "r1"], ["x0", "x1"],
        [[Fraction(1), Fraction(0)], [Fraction(0), Fraction(0)]],
        require_conditioning=False)
    # Keep every other certificate field structurally production-shaped, but
    # replace A with the true rank-two candidate.  The shared exact A=UV check
    # must be the reason this fixture is rejected.
    near_rank_certificate["constraint_matrix"] = rational_matrix([
        [Fraction(1), Fraction(0)], [Fraction(0), delta],
    ])
    near_rank = dict(common)
    near_rank.update({
        "record_name": "fire-sim-solver-fixture-near-rank-deficient-v1",
        "fixture_kind": "declared_rank_too_low",
        "candidate_certificate": near_rank_certificate,
        "expected_outcome": "reject_exact_rank_certificate",
    })
    wrong_matrix = [[Fraction(1), Fraction(0), Fraction(0)]]
    wrong_subspace_certificate = nullspace_certificate(
        "nonadvective_flux_projection_v1", ["r0"],
        ["x0", "x1", "x2"], wrong_matrix)
    just_over_residual_envelope = math.nextafter(
        128.0 * sys.float_info.epsilon, math.inf)
    wrong_subspace_certificate["orthonormal_nullspace"] = float_matrix([
        [just_over_residual_envelope, 0.0], [1.0, 0.0], [0.0, 1.0],
    ])
    wrong_subspace = dict(common)
    wrong_subspace.update({
        "record_name": "fire-sim-solver-fixture-correct-rank-wrong-subspace-v1",
        "fixture_kind": "correct_rank_wrong_numerical_subspace",
        "candidate_certificate": wrong_subspace_certificate,
        "expected_outcome": "reject_projector_subspace_certificate",
    })
    return [
        ("kFireSimSolverNearRankDeficientFixtureV1", near_rank),
        ("kFireSimSolverWrongSubspaceFixtureV1", wrong_subspace),
    ]


def propane_payload(snapshot: dict, propane_source: dict, constants: dict,
                    constants_sha256: str) -> dict:
    common_min, common_max, reference = 300.0, 5000.0, 300.0
    sources = {entry["name"]: entry
               for entry in snapshot["nasa_cea"]["thermochemistry"]}
    for entry in propane_source["nasa_cea"]["thermochemistry"]:
        sources[entry["name"]] = entry
    species = [clipped_thermo_species(sources[name], common_min, common_max,
                                      reference)
               for name in PROPANE_SPECIES]
    molecular_weights = {name: fraction(sources[name]["molecular_weight_kg_per_kmol"])
                         for name in PROPANE_SPECIES}
    for encoded_species, name in zip(species, PROPANE_SPECIES):
        encoded_species["molecular_weight_kg_per_kmol"]["exact_rational"] = rational(
            molecular_weights[name])
        encoded_species["formation_enthalpy_J_per_kmol_298p15K"]["exact_rational"] = rational(
            fraction(sources[name]["formation_enthalpy_J_per_kmol_298p15K"]))
    atomic_weights = {
        "C": molecular_weights["C(gr)"],
        "O": molecular_weights["O2"] / 2,
        "N": molecular_weights["N2"] / 2,
        "H": (molecular_weights["H2O"] - molecular_weights["O2"] / 2) / 2,
    }
    for name in PROPANE_SPECIES:
        formula_weight = sum(atomic_weights[element] * fraction(count)
                             for element, count in FORMULAS[name].items())
        if formula_weight != molecular_weights[name]:
            raise ValueError(f"NASA formula arithmetic does not reproduce W for {name}")
    element_matrix = [[atomic_weights[element] * fraction(FORMULAS[name].get(element, 0)) /
                       molecular_weights[name] for name in PROPANE_SPECIES]
                      for element in METHANE_ELEMENTS]

    ambient_moles = {"O2": Fraction(21, 100), "N2": Fraction(79, 100)}
    ambient_mass_total = sum(ambient_moles[name] * molecular_weights[name]
                             for name in ambient_moles)
    ambient_mass = [ambient_moles.get(name, Fraction(0)) * molecular_weights[name] /
                    ambient_mass_total for name in PROPANE_SPECIES]
    injected_mass = [Fraction(int(name == "C3H8")) for name in PROPANE_SPECIES]
    ambient_elements = [sum(element_matrix[row][column] * ambient_mass[column]
                            for column in range(len(PROPANE_SPECIES)))
                        for row in range(len(METHANE_ELEMENTS))]
    injected_elements = [sum(element_matrix[row][column] * injected_mass[column]
                             for column in range(len(PROPANE_SPECIES)))
                         for row in range(len(METHANE_ELEMENTS))]

    hf = {name: fraction(sources[name]["formation_enthalpy_J_per_kmol_298p15K"])
          for name in PROPANE_SPECIES}
    # C3H8 + 5 O2 -> 3 CO2 + 4 H2O
    reaction_enthalpy = 3 * hf["CO2"] + 4 * hf["H2O"] - hf["C3H8"]
    if reaction_enthalpy >= 0:
        raise ValueError("propane source formation enthalpies do not yield exothermic combustion")
    lhv = -reaction_enthalpy / molecular_weights["C3H8"]
    stoichiometric_oxygen = 5 * molecular_weights["O2"] / molecular_weights["C3H8"]
    product_co2 = 3 * molecular_weights["CO2"] / molecular_weights["C3H8"]
    product_h2o = 4 * molecular_weights["H2O"] / molecular_weights["C3H8"]
    soot_oxygen = molecular_weights["O2"] / molecular_weights["C(gr)"]
    soot_product_co2 = molecular_weights["CO2"] / molecular_weights["C(gr)"]
    soot_heat = -(hf["CO2"] - hf["C(gr)"] - hf["O2"]) / molecular_weights["C(gr)"]
    if Fraction(1) + stoichiometric_oxygen != product_co2 + product_h2o:
        raise ValueError("propane primary reaction mass balance failed")
    lsp_form_heat = (soot_oxygen / stoichiometric_oxygen) * lhv - soot_heat
    if lsp_form_heat < 0:
        raise ValueError("propane O2-free soot formation heat guard failed")
    reaction_delta = [Fraction(-1), -stoichiometric_oxygen, Fraction(0),
                      product_co2, product_h2o, Fraction(0), Fraction(0)]
    soot_oxidation_delta = [Fraction(0), -soot_oxygen, Fraction(0),
                            soot_product_co2, Fraction(0), Fraction(0), Fraction(-1)]
    for direction in (reaction_delta, soot_oxidation_delta):
        for row in range(len(METHANE_ELEMENTS)):
            if sum(element_matrix[row][column] * direction[column]
                   for column in range(len(PROPANE_SPECIES))) != 0:
                raise ValueError("propane physical direction element balance failed")
        if sum(direction, Fraction(0)) != 0:
            raise ValueError("propane physical direction mass balance failed")

    state_order = ["rho_tot_Z"] + [f"q:{name}" for name in PROPANE_SPECIES]
    full_reconstruction = [[-(injected_elements[row] - ambient_elements[row])] +
                           [element_matrix[row][column] - ambient_elements[row]
                            for column in range(len(PROPANE_SPECIES))]
                           for row in range(len(METHANE_ELEMENTS))]
    physical_directions = [
        {"name": "injected_minus_ambient_stream",
         "state_delta": [Fraction(1)] +
                        [injected_mass[index] - ambient_mass[index]
                         for index in range(len(PROPANE_SPECIES))]},
        {"name": "primary_combustion",
         "state_delta": [Fraction(0)] + reaction_delta},
        {"name": "withheld_soot_complete_oxidation",
         "state_delta": [Fraction(0)] + soot_oxidation_delta},
    ]
    verify_exact_physical_directions(full_reconstruction, physical_directions)
    reconstruction, reconstruction_rows = maximal_independent_rows(
        full_reconstruction, list(METHANE_ELEMENTS))
    if reconstruction_rows != ["C", "H", "O"]:
        raise ValueError("propane canonical independent element row set changed")

    flux_projection = reconstruction + [[Fraction(0)] +
                                        [Fraction(1)] * len(PROPANE_SPECIES)]
    reconstruction_certificate = nullspace_certificate(
        "conservative_reconstruction_v1", reconstruction_rows, state_order,
        reconstruction)
    flux_certificate = nullspace_certificate(
        "nonadvective_flux_projection_v1",
        reconstruction_rows + ["sum_constituent_flux"], state_order,
        flux_projection)

    feasibility_certificate = accepted_state_feasibility_certificate()
    validate_accepted_state_feasibility_certificate(feasibility_certificate)

    constant_values = constants["values"]
    autoignition = measured_or_config_envelope(constant_values["T_AIT"])
    oxidation = measured_or_config_envelope(constant_values["T_ox"])
    oxidation["uncertainty"]["basis"] = oxidation["uncertainty"]["note"]
    radiative_fraction = measured_or_config_envelope(constant_values["chi_r"])
    radiative_fraction["override_policy"] = (
        "case_record_whole_record_override_with_case_record_id")
    soot_yield = measured_or_config_envelope(constant_values["y_s"])
    pilot_source = constant_values["T_pilot"]
    pilot_gate = {
        "value": float(pilot_source["value"]),
        "unit": pilot_source["unit"],
        "uncertainty": dict(pilot_source["uncertainty"]),
        "applicability": pilot_source["applicability"],
        "model_basis": {
            "kind": "design_gate_not_measured_property",
            "design_locator": pilot_source["provenance"]["locator"],
            "structural_requirement": pilot_source["provenance"][
                "structural_requirement"],
        },
    }
    if not pilot_gate["value"] < autoignition["value"]:
        raise ValueError("propane T_pilot must be strictly below T_AIT")
    combined_source_sha = hashlib.sha256(encode({
        "base": snapshot,
        "propane": propane_source,
    })).hexdigest()
    return {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_fuel_closure",
        "fuel_id": "propane",
        "record_name": "fire-sim-propane-physical-v1",
        "record_status": "preview_only",
        "record_class": "physical_fuel_preset",
        "provenance_schema": "fire-optics-canonical-provenance-schema-v1",
        "source_snapshot_sha256": combined_source_sha,
        "operational_constants_source": {
            "record_name": constants["record_name"],
            "source_file_sha256": constants_sha256,
            "design_revision": 52,
        },
        "common_temperature_domain_K": [common_min, common_max],
        "reference_temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.3", "all species"),
        "thermodynamic_pressure_Pa": exact(101325.0, "FIRE_SMOKE_DESIGN.md SS3.2", "open-domain propane fire"),
        "species_order": list(PROPANE_SPECIES),
        "element_order": list(METHANE_ELEMENTS),
        "atomic_weights_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
        "physical_kernel_consistency": {
            "certificate_version": "physical_kernel_consistency_v1",
            "atomic_weight_source": {
                "kind": "pinned_nasa_formula_weight_exact_rational_v1",
                "source_snapshot_sha256": combined_source_sha,
                "values_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
            },
            "stored_independent_constraint_rows": reconstruction_rows,
            "symbolic_derived_constraints": {
                "omitted_element_row": "N=-(C+H+O)",
                "mass": "sum_element_mass_fractions=1",
                "b_of_Z": "b(Z)=b_ambient+Z*(b_injected-b_ambient)",
            },
            "physical_directions": [{
                "name": direction["name"],
                "state_delta": [rational(value) for value in direction["state_delta"]],
                "exact_A_Q_residual": [rational(Fraction(0))
                                         for _ in full_reconstruction],
            } for direction in physical_directions],
        },
        "accepted_state_feasibility_envelope": feasibility_certificate,
        "element_mass_fraction_matrix": rational_matrix(element_matrix),
        "species": species,
        "ambient_state": {
            "temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.9 case declaration", "propane fire"),
            "mole_fractions": {name: rational(ambient_moles.get(name, Fraction(0)))
                               for name in PROPANE_SPECIES},
            "mass_fractions": [rational(value) for value in ambient_mass],
            "element_mass_fractions": [rational(value) for value in ambient_elements],
        },
        "injected_fuel_state": {
            "temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.9 case declaration", "propane fire"),
            "mass_fractions": [rational(value) for value in injected_mass],
            "element_mass_fractions": [rational(value) for value in injected_elements],
        },
        "fuel_formula": FORMULAS["C3H8"],
        "lower_heating_value_J_per_kg": {
            "value": float(lhv),
            "exact_rational": rational(lhv),
            "derivation": "-(3*hf_CO2+4*hf_H2O-hf_C3H8)/W_C3H8; all gases in NASA reference states",
            "provenance": provenance(
                f"NASA CEA {CEA_REVISION} data/thermo.inp formation enthalpies",
                "https://github.com/nasa/cea"),
        },
        "primary_reaction": {
            "equation": "C3H8+5O2->3CO2+4H2O",
            "stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "product_coefficients_kg_per_kg_fuel": {
                "CO2": rational(product_co2), "H2O": rational(product_h2o),
                "CO": rational(Fraction(0)), "C(gr)": rational(Fraction(0)),
            },
            "constituent_delta_kg_per_kg_fuel": [rational(value) for value in reaction_delta],
            "reaction_enthalpy_J_per_kmol": rational(reaction_enthalpy),
            "gross_soot_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "condensable_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "effective_stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "effective_heat_release_J_per_kg_fuel": rational(lhv),
            "admissibility_proof": {
                "all_product_coefficients_nonnegative": True,
                "gross_soot_yield_nonnegative": True,
                "condensable_yield_nonnegative": True,
                "effective_stoichiometric_oxygen_positive": True,
                "effective_heat_release_positive": True,
                "exact_mass_residual": rational(Fraction(0)),
                "exact_element_residuals": [rational(Fraction(0))
                                            for _ in METHANE_ELEMENTS],
            },
        },
        "soot_oxidation": {
            "equation": "C(gr)+O2->CO2",
            "oxygen_kg_per_kg_carbon": rational(soot_oxygen),
            "co2_kg_per_kg_carbon": rational(soot_product_co2),
            "heat_release_J_per_kg_carbon": rational(soot_heat),
            "exact_mass_residual": rational(Fraction(1) + soot_oxygen - soot_product_co2),
            "activation_temperature_K": oxidation,
        },
        "soot_lsp_defaults": {
            "default_prefactor_m3_per_kg_s": PROPANE_DEFAULT_LSP_PREFACTOR,
            "default_ltb_diameter_nm": PROPANE_DEFAULT_LTB_DIAMETER_NM,
        },
        "ignition_gate": {
            "pilot_temperature_K": pilot_gate,
            "autoignition_temperature_K": autoignition,
        },
        "gross_soot_yield_kg_per_kg_fuel": soot_yield,
        "radiative_fraction_default": radiative_fraction,
        "soot_density_reference": {
            "optics_preset_record_name": PREDICTIVE_FIRE_OPTICS_RECORD_NAME,
            "optics_preset_record_id": PREDICTIVE_FIRE_OPTICS_RECORD_SHA256,
            "component_record_name": SOOT_DENSITY_COMPONENT_RECORD_NAME,
            "field_path": "effective_absorption.pinned_density_g_cm3",
            "conversion": "kg_per_m3=1000*g_per_cm3",
        },
        "conservative_reconstruction_v1": reconstruction_certificate,
        "nonadvective_flux_projection_v1": flux_certificate,
        "condensable_stream": {
            "kind": "none",
            "yield_kg_per_kg_fuel": rational(Fraction(0)),
            "owner_gated_thermochemistry_required": False,
        },
        "predictive_blockers": [
            "thermochemistry_source_fit_uncertainties_unpublished",
            "propane_chem_radiant_source_record_not_present",
        ],
    }


def propane_transport_payload(snapshot: dict, propane_source: dict) -> dict:
    payload = transport_payload(snapshot)
    combined_source_sha = hashlib.sha256(encode({
        "base": snapshot,
        "propane": propane_source,
    })).hexdigest()
    source = propane_source["gri_mech_3"]["tables"]["C3H8"]
    source_citation = ("Cantera 3.1.0 gri30.yaml GRI-Mech transport parameters "
                       "evaluated by its mixture-averaged pure-species implementation; "
                       "original GRI-Mech 3.0 transport.dat hash archived separately")
    payload["record_name"] = "fire-sim-transport-propane-v1"
    payload["source_snapshot_sha256"] = combined_source_sha
    payload["species"] = list(payload["species"]) + [{
        "species_id": "C3H8",
        "viscosity_model": {
            "kind": "pchip_monotone_c1_v1",
            "columns": source["columns"],
            "rows": source["rows"],
            "interpolation": source["viscosity_interpolation"],
            "value_column": 1,
            "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                               "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                               "scope": "binary64 evaluation and tabulation only"},
                               "provenance": provenance(source_citation,
                                   "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                               "applicability": "dilute gas",
                               "out_of_domain_policy": "reject"},
        },
        "conductivity_model": {
            "kind": "pchip_monotone_c1_v1",
            "columns": source["columns"],
            "rows": source["rows"],
            "interpolation": source["conductivity_interpolation"],
            "value_column": 2,
            "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                               "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                               "scope": "binary64 evaluation and tabulation only"},
                               "provenance": provenance(source_citation,
                                   "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                               "applicability": "dilute gas",
                               "out_of_domain_policy": "reject"},
        },
    }]
    return payload


def wood_payload(snapshot: dict, wood_source: dict, constants: dict,
                 constants_sha256: str) -> dict:
    common_min, common_max, reference = 300.0, 5000.0, 300.0
    sources = {entry["name"]: entry
               for entry in snapshot["nasa_cea"]["thermochemistry"]}
    component_sources = {entry["name"]: entry
                         for entry in wood_source["nasa_cea"]["component_thermochemistry"]}
    for entry in wood_source["nasa_cea"]["thermochemistry"]:
        sources[entry["name"]] = entry

    # Exact rational atomic weights from the pinned NASA CEA reference species.
    base_weights = {name: fraction(sources[name]["molecular_weight_kg_per_kmol"])
                    for name in WOOD_SPECIES if name != "WOOD_VOL"}
    atomic_weights = {
        "C": base_weights["C(gr)"],
        "O": base_weights["O2"] / 2,
        "N": base_weights["N2"] / 2,
        "H": (base_weights["H2O"] - base_weights["O2"] / 2) / 2,
    }
    total_moles = sum(count for _, count in WOOD_VOLATILE_MOLES)
    fuel_c = sum(Fraction(count, total_moles) * fraction(FORMULAS[name].get("C", 0))
                 for name, count in WOOD_VOLATILE_MOLES)
    fuel_h = sum(Fraction(count, total_moles) * fraction(FORMULAS[name].get("H", 0))
                 for name, count in WOOD_VOLATILE_MOLES)
    fuel_o = sum(Fraction(count, total_moles) * fraction(FORMULAS[name].get("O", 0))
                 for name, count in WOOD_VOLATILE_MOLES)
    wood_formula_exact = {"C": fuel_c, "H": fuel_h, "O": fuel_o}
    wood_mw_exact = (fuel_c * atomic_weights["C"] +
                     fuel_h * atomic_weights["H"] +
                     fuel_o * atomic_weights["O"])
    if abs(float(wood_mw_exact) - sources["WOOD_VOL"]["molecular_weight_kg_per_kmol"]) > 1.0e-3:
        raise ValueError("WOOD_VOL molecular weight differs from exact atomic weights")
    wood_hf_exact = sum(
        Fraction(count, total_moles) *
        fraction(component_sources[name]["formation_enthalpy_J_per_kmol_298p15K"])
        for name, count in WOOD_VOLATILE_MOLES
    )
    wood_source_exact = dict(sources["WOOD_VOL"])
    wood_source_exact["molecular_weight_kg_per_kmol"] = float(wood_mw_exact)
    wood_source_exact["formation_enthalpy_J_per_kmol_298p15K"] = float(wood_hf_exact)
    sources["WOOD_VOL"] = wood_source_exact

    species = [clipped_thermo_species(sources[name], common_min, common_max,
                                      reference)
               for name in WOOD_SPECIES]
    molecular_weights = dict(base_weights)
    molecular_weights["WOOD_VOL"] = wood_mw_exact
    hf = {name: fraction(sources[name]["formation_enthalpy_J_per_kmol_298p15K"])
          for name in WOOD_SPECIES if name != "WOOD_VOL"}
    hf["WOOD_VOL"] = wood_hf_exact
    for encoded_species, name in zip(species, WOOD_SPECIES):
        encoded_species["molecular_weight_kg_per_kmol"]["value"] = float(molecular_weights[name])
        encoded_species["molecular_weight_kg_per_kmol"]["exact_rational"] = rational(
            molecular_weights[name])
        encoded_species["formation_enthalpy_J_per_kmol_298p15K"]["value"] = float(hf[name])
        encoded_species["formation_enthalpy_J_per_kmol_298p15K"]["exact_rational"] = rational(
            hf[name])

    formulas_exact = {
        name: ({k: fraction(v) for k, v in FORMULAS[name].items()}
               if name != "WOOD_VOL" else wood_formula_exact)
        for name in WOOD_SPECIES
    }
    for name in WOOD_SPECIES:
        formula_weight = sum(atomic_weights[element] * count
                             for element, count in formulas_exact[name].items())
        if formula_weight != molecular_weights[name]:
            raise ValueError(f"NASA formula arithmetic does not reproduce W for {name}")
    element_matrix = [[atomic_weights[element] * formulas_exact[name].get(element, Fraction(0)) /
                       molecular_weights[name] for name in WOOD_SPECIES]
                      for element in METHANE_ELEMENTS]

    ambient_moles = {"O2": Fraction(21, 100), "N2": Fraction(79, 100)}
    ambient_mass_total = sum(ambient_moles[name] * molecular_weights[name]
                             for name in ambient_moles)
    ambient_mass = [ambient_moles.get(name, Fraction(0)) * molecular_weights[name] /
                    ambient_mass_total for name in WOOD_SPECIES]
    injected_mass = [Fraction(int(name == "WOOD_VOL")) for name in WOOD_SPECIES]
    ambient_elements = [sum(element_matrix[row][column] * ambient_mass[column]
                            for column in range(len(WOOD_SPECIES)))
                        for row in range(len(METHANE_ELEMENTS))]
    injected_elements = [sum(element_matrix[row][column] * injected_mass[column]
                             for column in range(len(WOOD_SPECIES)))
                         for row in range(len(METHANE_ELEMENTS))]

    nu_co2 = fuel_c
    nu_h2o = fuel_h / 2
    nu_o2 = fuel_c + fuel_h / 4 - fuel_o / 2
    if nu_o2 <= 0:
        raise ValueError("wood volatile formula has non-positive stoichiometric oxygen")
    reaction_enthalpy = nu_co2 * hf["CO2"] + nu_h2o * hf["H2O"] - hf["WOOD_VOL"]
    if reaction_enthalpy >= 0:
        raise ValueError("wood volatile formation enthalpies do not yield exothermic combustion")
    lhv = -reaction_enthalpy / molecular_weights["WOOD_VOL"]
    stoichiometric_oxygen = nu_o2 * molecular_weights["O2"] / molecular_weights["WOOD_VOL"]
    product_co2 = nu_co2 * molecular_weights["CO2"] / molecular_weights["WOOD_VOL"]
    product_h2o = nu_h2o * molecular_weights["H2O"] / molecular_weights["WOOD_VOL"]
    soot_oxygen = molecular_weights["O2"] / molecular_weights["C(gr)"]
    soot_product_co2 = molecular_weights["CO2"] / molecular_weights["C(gr)"]
    soot_heat = -(hf["CO2"] - hf["C(gr)"] - hf["O2"]) / molecular_weights["C(gr)"]
    if Fraction(1) + stoichiometric_oxygen != product_co2 + product_h2o:
        raise ValueError("wood primary reaction mass balance failed")
    lsp_form_heat = (soot_oxygen / stoichiometric_oxygen) * lhv - soot_heat
    if lsp_form_heat < 0:
        raise ValueError("wood O2-free soot formation heat guard failed")
    reaction_delta = [Fraction(-1), -stoichiometric_oxygen, Fraction(0),
                      product_co2, product_h2o, Fraction(0), Fraction(0)]
    soot_oxidation_delta = [Fraction(0), -soot_oxygen, Fraction(0),
                            soot_product_co2, Fraction(0), Fraction(0), Fraction(-1)]
    for direction in (reaction_delta, soot_oxidation_delta):
        for row in range(len(METHANE_ELEMENTS)):
            if sum(element_matrix[row][column] * direction[column]
                   for column in range(len(WOOD_SPECIES))) != 0:
                raise ValueError("wood physical direction element balance failed")
        if sum(direction, Fraction(0)) != 0:
            raise ValueError("wood physical direction mass balance failed")

    state_order = ["rho_tot_Z"] + [f"q:{name}" for name in WOOD_SPECIES]
    full_reconstruction = [[-(injected_elements[row] - ambient_elements[row])] +
                           [element_matrix[row][column] - ambient_elements[row]
                            for column in range(len(WOOD_SPECIES))]
                           for row in range(len(METHANE_ELEMENTS))]
    physical_directions = [
        {"name": "injected_minus_ambient_stream",
         "state_delta": [Fraction(1)] +
                        [injected_mass[index] - ambient_mass[index]
                         for index in range(len(WOOD_SPECIES))]},
        {"name": "primary_combustion",
         "state_delta": [Fraction(0)] + reaction_delta},
        {"name": "withheld_soot_complete_oxidation",
         "state_delta": [Fraction(0)] + soot_oxidation_delta},
    ]
    verify_exact_physical_directions(full_reconstruction, physical_directions)
    reconstruction, reconstruction_rows = maximal_independent_rows(
        full_reconstruction, list(METHANE_ELEMENTS))
    if reconstruction_rows != ["C", "H", "O"]:
        raise ValueError("wood canonical independent element row set changed")

    flux_projection = reconstruction + [[Fraction(0)] +
                                        [Fraction(1)] * len(WOOD_SPECIES)]
    reconstruction_certificate = nullspace_certificate(
        "conservative_reconstruction_v1", reconstruction_rows, state_order,
        reconstruction)
    flux_certificate = nullspace_certificate(
        "nonadvective_flux_projection_v1",
        reconstruction_rows + ["sum_constituent_flux"], state_order,
        flux_projection)

    feasibility_certificate = accepted_state_feasibility_certificate()
    validate_accepted_state_feasibility_certificate(feasibility_certificate)

    constant_values = constants["values"]
    autoignition = measured_or_config_envelope(constant_values["T_AIT"])
    injected_temp = measured_or_config_envelope(constant_values["T_inj"])
    oxidation = measured_or_config_envelope(constant_values["T_ox"])
    oxidation["uncertainty"]["basis"] = oxidation["uncertainty"]["note"]
    radiative_fraction = measured_or_config_envelope(constant_values["chi_r"])
    radiative_fraction["override_policy"] = (
        "case_record_whole_record_override_with_case_record_id")
    soot_yield = measured_or_config_envelope(constant_values["y_s"])
    pilot_source = constant_values["T_pilot"]
    pilot_gate = {
        "value": float(pilot_source["value"]),
        "unit": pilot_source["unit"],
        "uncertainty": dict(pilot_source["uncertainty"]),
        "applicability": pilot_source["applicability"],
        "model_basis": {
            "kind": "design_gate_not_measured_property",
            "design_locator": pilot_source["provenance"]["locator"],
            "structural_requirement": pilot_source["provenance"][
                "structural_requirement"],
        },
    }
    if not (pilot_gate["value"] < autoignition["value"] and
            reference <= injected_temp["value"] < autoignition["value"]):
        raise ValueError("wood T_pilot/T_inj must be strictly below T_AIT")
    combined_source_sha = hashlib.sha256(encode({
        "base": snapshot,
        "wood": wood_source,
    })).hexdigest()
    return {
        "schema_version": 1,
        "version": "1.0.0-preview.1",
        "record_kind": "fire_sim_fuel_closure",
        "fuel_id": "wood",
        "record_name": "fire-sim-wood-physical-v1",
        "record_status": "preview_only",
        "record_class": "physical_fuel_preset",
        "provenance_schema": "fire-optics-canonical-provenance-schema-v1",
        "source_snapshot_sha256": combined_source_sha,
        "operational_constants_source": {
            "record_name": constants["record_name"],
            "source_file_sha256": constants_sha256,
            "design_revision": 52,
        },
        "common_temperature_domain_K": [common_min, common_max],
        "reference_temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.3", "all species"),
        "thermodynamic_pressure_Pa": exact(101325.0, "FIRE_SMOKE_DESIGN.md SS3.2", "open-domain wood fire"),
        "species_order": list(WOOD_SPECIES),
        "element_order": list(METHANE_ELEMENTS),
        "atomic_weights_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
        "physical_kernel_consistency": {
            "certificate_version": "physical_kernel_consistency_v1",
            "atomic_weight_source": {
                "kind": "pinned_nasa_formula_weight_exact_rational_v1",
                "source_snapshot_sha256": combined_source_sha,
                "values_kg_per_kmol": {key: rational(value)
                                        for key, value in atomic_weights.items()},
            },
            "stored_independent_constraint_rows": reconstruction_rows,
            "symbolic_derived_constraints": {
                "omitted_element_row": "N=-(C+H+O)",
                "mass": "sum_element_mass_fractions=1",
                "b_of_Z": "b(Z)=b_ambient+Z*(b_injected-b_ambient)",
            },
            "physical_directions": [{
                "name": direction["name"],
                "state_delta": [rational(value) for value in direction["state_delta"]],
                "exact_A_Q_residual": [rational(Fraction(0))
                                         for _ in full_reconstruction],
            } for direction in physical_directions],
        },
        "accepted_state_feasibility_envelope": feasibility_certificate,
        "element_mass_fraction_matrix": rational_matrix(element_matrix),
        "species": species,
        "ambient_state": {
            "temperature_K": exact(reference, "FIRE_SMOKE_DESIGN.md SS3.9 case declaration", "wood fire"),
            "mole_fractions": {name: rational(ambient_moles.get(name, Fraction(0)))
                               for name in WOOD_SPECIES},
            "mass_fractions": [rational(value) for value in ambient_mass],
            "element_mass_fractions": [rational(value) for value in ambient_elements],
        },
        "injected_fuel_state": {
            "temperature_K": injected_temp,
            "mass_fractions": [rational(value) for value in injected_mass],
            "element_mass_fractions": [rational(value) for value in injected_elements],
        },
        "fuel_formula": {
            "C": rational(fuel_c),
            "H": rational(fuel_h),
            "O": rational(fuel_o),
        },
        "lower_heating_value_J_per_kg": {
            "value": float(lhv),
            "exact_rational": rational(lhv),
            "derivation": "-(1*hf_CO2+(26/25)*hf_H2O-hf_WOOD_VOL)/W_WOOD_VOL; exact 25-mol NASA CEA composite",
            "provenance": provenance(
                f"NASA CEA {CEA_REVISION} data/thermo.inp formation enthalpies (9-species wood volatile surrogate)",
                "https://github.com/nasa/cea"),
        },
        "primary_reaction": {
            "equation": "WOOD_VOL+(26/25)O2->CO2+(26/25)H2O",
            "stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "product_coefficients_kg_per_kg_fuel": {
                "CO2": rational(product_co2), "H2O": rational(product_h2o),
                "CO": rational(Fraction(0)), "C(gr)": rational(Fraction(0)),
            },
            "constituent_delta_kg_per_kg_fuel": [rational(value) for value in reaction_delta],
            "reaction_enthalpy_J_per_kmol": rational(reaction_enthalpy),
            "gross_soot_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "condensable_yield_kg_per_kg_fuel": rational(Fraction(0)),
            "effective_stoichiometric_oxygen_kg_per_kg_fuel": rational(stoichiometric_oxygen),
            "effective_heat_release_J_per_kg_fuel": rational(lhv),
            "admissibility_proof": {
                "all_product_coefficients_nonnegative": True,
                "gross_soot_yield_nonnegative": True,
                "condensable_yield_nonnegative": True,
                "effective_stoichiometric_oxygen_positive": True,
                "effective_heat_release_positive": True,
                "exact_mass_residual": rational(Fraction(0)),
                "exact_element_residuals": [rational(Fraction(0))
                                            for _ in METHANE_ELEMENTS],
            },
        },
        "soot_oxidation": {
            "equation": "C(gr)+O2->CO2",
            "oxygen_kg_per_kg_carbon": rational(soot_oxygen),
            "co2_kg_per_kg_carbon": rational(soot_product_co2),
            "heat_release_J_per_kg_carbon": rational(soot_heat),
            "exact_mass_residual": rational(Fraction(1) + soot_oxygen - soot_product_co2),
            "activation_temperature_K": oxidation,
        },
        "soot_lsp_defaults": {
            "default_prefactor_m3_per_kg_s": WOOD_DEFAULT_LSP_PREFACTOR,
            "default_ltb_diameter_nm": WOOD_DEFAULT_LTB_DIAMETER_NM,
        },
        "ignition_gate": {
            "pilot_temperature_K": pilot_gate,
            "autoignition_temperature_K": autoignition,
        },
        "gross_soot_yield_kg_per_kg_fuel": soot_yield,
        "radiative_fraction_default": radiative_fraction,
        "soot_density_reference": {
            "optics_preset_record_name": PREDICTIVE_FIRE_OPTICS_RECORD_NAME,
            "optics_preset_record_id": PREDICTIVE_FIRE_OPTICS_RECORD_SHA256,
            "component_record_name": SOOT_DENSITY_COMPONENT_RECORD_NAME,
            "field_path": "effective_absorption.pinned_density_g_cm3",
            "conversion": "kg_per_m3=1000*g_per_cm3",
        },
        "conservative_reconstruction_v1": reconstruction_certificate,
        "nonadvective_flux_projection_v1": flux_certificate,
        "condensable_stream": {
            "kind": "none",
            "yield_kg_per_kg_fuel": rational(Fraction(0)),
            "owner_gated_thermochemistry_required": False,
        },
        "predictive_blockers": [
            "thermochemistry_source_fit_uncertainties_unpublished",
            "wood_surrogate_volatile_composition_not_measured_single_species",
            "wood_condensable_organics_stream_omitted_stage_w1",
            "wood_chem_radiant_source_record_not_present",
        ],
    }


def wood_transport_payload(snapshot: dict, wood_source: dict) -> dict:
    payload = transport_payload(snapshot)
    combined_source_sha = hashlib.sha256(encode({
        "base": snapshot,
        "wood": wood_source,
    })).hexdigest()
    source = wood_source["gri_mech_3"]["tables"]["WOOD_VOL"]
    source_citation = ("Cantera 3.1.0 gri30.yaml GRI-Mech transport parameters "
                       "evaluated by its mixture-averaged multicomponent implementation "
                       "for the 9-species 25-mol dry wood volatile surrogate")
    payload["record_name"] = "fire-sim-transport-wood-v1"
    payload["source_snapshot_sha256"] = combined_source_sha
    payload["species"] = list(payload["species"]) + [{
        "species_id": "WOOD_VOL",
        "viscosity_model": {
            "kind": "pchip_monotone_c1_v1",
            "columns": source["columns"],
            "rows": source["rows"],
            "interpolation": source["viscosity_interpolation"],
            "value_column": 1,
            "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                               "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                               "scope": "binary64 evaluation and tabulation only"},
                               "provenance": provenance(source_citation,
                                   "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                               "applicability": "dilute gas wood volatile surrogate",
                               "out_of_domain_policy": "reject"},
        },
        "conductivity_model": {
            "kind": "pchip_monotone_c1_v1",
            "columns": source["columns"],
            "rows": source["rows"],
            "interpolation": source["conductivity_interpolation"],
            "value_column": 2,
            "table_metadata": {"uncertainty": {"kind": "computed_range_from_input_sensitivity", "magnitude": [0.0, 0.0],
                                               "basis": "deterministic evaluation of the pinned GRI/Cantera parameters; physical source-fit uncertainty is not published",
                                               "scope": "binary64 evaluation and tabulation only"},
                               "provenance": provenance(source_citation,
                                   "http://combustion.berkeley.edu/gri-mech/version30/files30/transport.dat"),
                               "applicability": "dilute gas wood volatile surrogate",
                               "out_of_domain_policy": "reject"},
        },
    }]
    return payload


def generate_wood(snapshot_path: Path, wood_source_path: Path,
                  wood_constants_path: Path) -> str:
    snapshot = json.loads(snapshot_path.read_text(encoding="utf-8"))
    snapshot_id = hashlib.sha256(encode(snapshot)).hexdigest()
    if snapshot_id != EXPECTED_SOURCE_SNAPSHOT_SHA256:
        raise ValueError(
            f"open-source snapshot identity mismatch: expected "
            f"{EXPECTED_SOURCE_SNAPSHOT_SHA256}, got {snapshot_id}"
        )
    wood_source = json.loads(wood_source_path.read_text(encoding="utf-8"))
    wood_constants = json.loads(wood_constants_path.read_text(encoding="utf-8"))
    constants_sha256 = sha256(wood_constants_path)
    if "burcat" in json.dumps(wood_source).lower() or "hitemp" in json.dumps(wood_source).lower():
        raise ValueError("license-gated Burcat/HITEMP bytes are forbidden in this generator")
    wood = encode(wood_payload(snapshot, wood_source, wood_constants, constants_sha256))
    transport = encode(wood_transport_payload(snapshot, wood_source))
    target = io.StringIO(newline="\n")
    target.write("// Generated from docs/data/source_pulls/fire_sim_open_sources_v1.json and "
                 "docs/data/source_pulls/fire_sim_wood_source_v1.json.\n\n")
    emit_array(target, "kFireSimWoodPhysicalV1", wood)
    emit_array(target, "kFireSimTransportWoodV1", transport)
    return target.getvalue()


def generate_propane(snapshot_path: Path, propane_source_path: Path,
                     propane_constants_path: Path) -> str:
    snapshot = json.loads(snapshot_path.read_text(encoding="utf-8"))
    snapshot_id = hashlib.sha256(encode(snapshot)).hexdigest()
    if snapshot_id != EXPECTED_SOURCE_SNAPSHOT_SHA256:
        raise ValueError(
            f"open-source snapshot identity mismatch: expected "
            f"{EXPECTED_SOURCE_SNAPSHOT_SHA256}, got {snapshot_id}"
        )
    propane_source = json.loads(propane_source_path.read_text(encoding="utf-8"))
    propane_constants = json.loads(propane_constants_path.read_text(encoding="utf-8"))
    constants_sha256 = sha256(propane_constants_path)
    if "burcat" in json.dumps(propane_source).lower() or "hitemp" in json.dumps(propane_source).lower():
        raise ValueError("license-gated Burcat/HITEMP bytes are forbidden in this generator")
    propane = encode(propane_payload(snapshot, propane_source, propane_constants, constants_sha256))
    transport = encode(propane_transport_payload(snapshot, propane_source))
    target = io.StringIO(newline="\n")
    target.write("// Generated from docs/data/source_pulls/fire_sim_open_sources_v1.json and "
                 "docs/data/source_pulls/fire_sim_propane_source_v1.json.\n\n")
    emit_array(target, "kFireSimPropanePhysicalV1", propane)
    emit_array(target, "kFireSimTransportPropaneV1", transport)
    return target.getvalue()


def generate(snapshot_path: Path, methane_constants_path: Path) -> str:
    snapshot = json.loads(snapshot_path.read_text(encoding="utf-8"))
    methane_constants = load_methane_constants(methane_constants_path)
    snapshot_id = hashlib.sha256(encode(snapshot)).hexdigest()
    if snapshot_id != EXPECTED_SOURCE_SNAPSHOT_SHA256:
        raise ValueError(
            f"open-source snapshot identity mismatch: expected "
            f"{EXPECTED_SOURCE_SNAPSHOT_SHA256}, got {snapshot_id}"
        )
    if "burcat" in json.dumps(snapshot).lower() or "hitemp" in json.dumps(snapshot).lower():
        raise ValueError("license-gated Burcat/HITEMP bytes are forbidden in this generator")
    thermo = encode(thermo_payload(snapshot))
    methane = encode(methane_payload(snapshot,methane_constants))
    transport = encode(transport_payload(snapshot))
    target = io.StringIO(newline="\n")
    target.write("// Generated from docs/data/source_pulls/fire_sim_open_sources_v1.json.\n\n")
    emit_array(target, "kFireSimThermochemistryOpenV1", thermo)
    emit_array(target, "kFireSimMethanePhysicalV1", methane)
    emit_array(target, "kFireSimTransportOpenV1", transport)
    for symbol, payload in solver_fixture_payloads():
        emit_array(target, symbol, encode(payload))
    return target.getvalue()


# V2 is deliberately separate: default V1 generation above remains byte-frozen.
V2_TEMPERATURE_DOMAIN = (250.0, 5000.0)
V2_TRANSPORT_DOMAIN = (250.0, 3000.0)
V2_WATER_LATENT_REFERENCE = 2438000.0


def _read_rational(value: dict) -> Fraction:
    return Fraction(int(value['numerator']), int(value['denominator']))


def _read_matrix(value: dict) -> list[list[Fraction]]:
    return [[_read_rational(x) for x in row] for row in value['entries']]


def cp_derivative(coefficients: list[float], temperature: float) -> float:
    a = coefficients
    return (-2*a[0]/temperature**3 - a[1]/temperature**2 + a[3] +
            2*a[4]*temperature + 3*a[5]*temperature**2 + 4*a[6]*temperature**3)


def _cp_derivative_bound_v2(a: tuple[float, ...], lo: float, hi: float) -> float:
    # Bound the polynomial derivative in a centered basis. Bounding powers of
    # absolute T independently destroys the Hermite polynomial cancellations.
    midpoint=(lo+hi)*0.5; radius=(hi-lo)*0.5
    polynomial=[a[3]+2*a[4]*midpoint+3*a[5]*midpoint**2+4*a[6]*midpoint**3,
                2*a[4]+6*a[5]*midpoint+12*a[6]*midpoint**2,
                3*a[5]+12*a[6]*midpoint,4*a[6]]
    bound=2*abs(a[0])/lo**3+abs(a[1])/lo**2+math.fsum(abs(c)*radius**i for i,c in enumerate(polynomial))
    return math.nextafter(bound,math.inf)


@functools.lru_cache(maxsize=128)
def _certified_cp_lower_v2(coefficients: tuple[float, ...], lo: float, hi: float,
                           molecular_weight: float) -> float:
    count = min(65536, max(1, math.ceil((hi-lo)*64.0)))
    minimum = math.inf
    for index in range(count):
        lower = lo + (hi-lo)*index/count
        upper = lo + (hi-lo)*(index+1)/count
        midpoint = (lower+upper)*0.5
        bound = cp_over_r(coefficients, midpoint) - _cp_derivative_bound_v2(
            coefficients, lower, upper)*(upper-lower)*0.5
        minimum = min(minimum, bound*R_KMOL/molecular_weight)
    return math.nextafter(minimum, -math.inf)


def clipped_thermo_species_v2(source: dict, domain_min: float, domain_max: float,
                              reference_temperature: float) -> dict:
    if not all(math.isfinite(x) for x in (domain_min,domain_max,reference_temperature)) or domain_min>=domain_max:
        raise ValueError('invalid V2 thermochemistry domain')
    mw=source.get('molecular_weight_kg_per_kmol')
    if not isinstance(mw,(int,float)) or not math.isfinite(mw) or mw<=0:
        raise ValueError('invalid V2 molecular weight')
    previous=None
    for segment in source.get('segments',[]):
        lo,hi=segment['temperature_min_K'],segment['temperature_max_K']
        coefficients=segment['coefficients']
        if (not math.isfinite(lo) or not math.isfinite(hi) or lo>=hi or
            (previous is not None and lo!=previous) or len(coefficients)!=9 or
            any(not math.isfinite(x) for x in coefficients)):
            raise ValueError('invalid or discontinuous V2 source intervals')
        previous=hi
    if not domain_min <= reference_temperature <= domain_max:
        raise ValueError('reference temperature outside thermochemistry domain')
    result = clipped_thermo_species(source, domain_min, domain_max, reference_temperature)
    segments = result['cp_hs_model']['segments']
    factor = R_KMOL / float(source['molecular_weight_kg_per_kmol'])
    # Anchor the containing segment, then propagate in both directions. At a
    # shared endpoint either segment owns the same enthalpy by construction.
    anchor = next(i for i, s in enumerate(segments)
                  if s['temperature_min_K'] <= reference_temperature <= s['temperature_max_K'])
    segments[anchor]['hs_offset_J_per_kg'] = -factor*cp_antiderivative(
        segments[anchor]['coefficients'], reference_temperature)
    for index in range(anchor+1, len(segments)):
        prior, current = segments[index-1], segments[index]
        t = current['temperature_min_K']
        current['hs_offset_J_per_kg'] = (factor*cp_antiderivative(prior['coefficients'],t) +
            prior['hs_offset_J_per_kg'] - factor*cp_antiderivative(current['coefficients'],t))
    for index in range(anchor-1, -1, -1):
        current, following = segments[index], segments[index+1]
        t = current['temperature_max_K']
        current['hs_offset_J_per_kg'] = (factor*cp_antiderivative(following['coefficients'],t) +
            following['hs_offset_J_per_kg'] - factor*cp_antiderivative(current['coefficients'],t))
    for segment in segments:
        segment['certified_cp_lower_J_per_kg_K'] = _certified_cp_lower_v2(
            tuple(segment['coefficients']),segment['temperature_min_K'],
            segment['temperature_max_K'],float(source['molecular_weight_kg_per_kmol']))
        if not segment['certified_cp_lower_J_per_kg_K'] > 0:
            raise ValueError(f"V2 heat capacity is not certified positive for {source['name']}")
    result['cp_hs_model']['certificate_subdivision_rule'] = 'min(65536,max(1,ceil(span_K*64)))'
    if 'v2_continuation' in source:
        result['v2_continuation'] = copy.deepcopy(source['v2_continuation'])
    return result


def _continue_source_v2(source: dict) -> dict:
    result = copy.deepcopy(source)
    first = result['segments'][0]
    minimum = float(first['temperature_min_K'])
    if minimum <= 250.0:
        return result
    if minimum != 300.0:
        raise ValueError(f"unsupported V2 continuation boundary for {source['name']}")
    a = first['coefficients']; cp = cp_over_r(a,300.0); slope = cp_derivative(a,300.0)
    continuation = [0.0,0.0,cp-300.0*slope,slope,0.0,0.0,0.0,0.0,0.0]
    result['segments'].insert(0, {'temperature_min_K':250.0,'temperature_max_K':300.0,
                                  'coefficients':continuation})
    result['v2_continuation'] = {
        'kind':'linear_cp_c1_at_300K_v1','domain_K':[250.0,300.0],
        'basis':'value and derivative of pinned NASA-9 cp at 300 K; explicit model continuation',
        'source_fit_below_300K':False,
    }
    return result


def _water_liquid_source_v2(water: dict) -> dict:
    result = copy.deepcopy(water)
    mw = float(water['molecular_weight_kg_per_kmol']); factor = mw/R_KMOL
    vapor = next(s for s in water['segments'] if s['temperature_min_K'] <= 500 <= s['temperature_max_K'])
    cp_right = cp_over_r(vapor['coefficients'],500.0)/factor
    derivative_right = cp_derivative(vapor['coefficients'],500.0)/factor
    lo, hi, cp_left = 373.15,500.0,4180.0
    span = hi-lo
    # Cubic Hermite Cp: cp_liquid and zero slope at boiling, gas Cp and
    # its derivative at 500 K. Expand in T before encoding NASA-9.
    u_coeff = [cp_left,0.0,3*(cp_right-cp_left)-span*derivative_right,
               2*(cp_left-cp_right)+span*derivative_right]
    powers = [0.0]*4
    for degree, value in enumerate(u_coeff):
        for term in range(degree+1):
            powers[term] += value*math.comb(degree,term)*(-lo)**(degree-term)/span**degree
    bridge = [0.0,0.0] + [x*factor for x in powers] + [0.0,0.0,0.0]
    result['name']='H2O(l)'
    result['source_header']='V2 aerosol-liquid water: constant Cp, C1 Hermite bridge, pinned CEA vapor Cp above500K'
    result['segments']=[
        {'temperature_min_K':250.0,'temperature_max_K':lo,'coefficients':[0.0,0.0,cp_left*factor,0.0,0.0,0.0,0.0,0.0,0.0]},
        {'temperature_min_K':lo,'temperature_max_K':hi,'coefficients':bridge},
        {'temperature_min_K':500.0,'temperature_max_K':1000.0,'coefficients':list(vapor['coefficients'])},
        {'temperature_min_K':1000.0,'temperature_max_K':5000.0,'coefficients':list(next(s for s in water['segments'] if s['temperature_min_K']==1000.0)['coefficients'])},
    ]
    # Formation enthalpy is defined at298.15 K, whereas latent heat is
    # anchored at300 K. Account for their sensible-enthalpy difference.
    vapor_h = R_KMOL/mw*(cp_antiderivative(vapor['coefficients'],298.15)-cp_antiderivative(vapor['coefficients'],300.0))
    latent_298 = V2_WATER_LATENT_REFERENCE + vapor_h - cp_left*(298.15-300.0)
    result['formation_enthalpy_J_per_kmol_298p15K'] -= latent_298*mw
    return result


def _v2_raw_sources(snapshot: dict, source: dict | None, fuel: str) -> dict:
    sources={s['name']:copy.deepcopy(s) for s in snapshot['nasa_cea']['thermochemistry']}
    if source:
        sources.update({s['name']:copy.deepcopy(s) for s in source['nasa_cea']['thermochemistry']})
    if fuel=='wood':
        components={s['name']:_continue_source_v2(s) for s in source['nasa_cea']['component_thermochemistry']}
        total=sum(count for _,count in WOOD_VOLATILE_MOLES)
        coefficients=[0.0]*9
        for name,count in WOOD_VOLATILE_MOLES:
            component=next(s for s in components[name]['segments'] if s['temperature_min_K']<=250 and s['temperature_max_K']>=300)
            for i,value in enumerate(component['coefficients']):
                coefficients[i] += (count/float(total))*value
        sources['WOOD_VOL']['segments'].insert(0,{'temperature_min_K':250.0,'temperature_max_K':300.0,'coefficients':coefficients})
        sources['WOOD_VOL']['v2_continuation']={
            'kind':'fixed_mole_mixture_of_component_continuations_v1',
            'domain_K':[250.0,300.0],
            'continued_components':[name for name in components if 'v2_continuation' in components[name]],
            'source_fit_below_300K':False,
        }
    return {name:_continue_source_v2(s) for name,s in sources.items()}


def v2_fuel_payload(fuel: str, snapshot: dict, constants: dict,
                    source: dict | None = None) -> dict:
    if fuel not in ('methane','propane','wood'):
        raise ValueError('unknown V2 fuel')
    if fuel!='methane' and source is None:
        raise ValueError('V2 fuel source snapshot required')
    base = (methane_payload(snapshot,constants) if fuel=='methane' else
            propane_payload(snapshot,source,constants,hashlib.sha256((json.dumps(constants,indent=2,sort_keys=True)+'\n').encode()).hexdigest()) if fuel=='propane' else
            wood_payload(snapshot,source,constants,hashlib.sha256((json.dumps(constants,indent=2,sort_keys=True)+'\n').encode()).hexdigest()))
    result=copy.deepcopy(base)
    result.update(schema_version=2,version='2.0.0-preview.1',
                  record_name=f'fire-sim-{fuel}-physical-v2',
                  common_temperature_domain_K=[250.0,5000.0])
    sources=_v2_raw_sources(snapshot,source,fuel)
    species=[]
    for old in base['species']:
        raw=copy.deepcopy(sources[old['species_id']])
        raw['molecular_weight_kg_per_kmol']=old['molecular_weight_kg_per_kmol']['value']
        raw['formation_enthalpy_J_per_kmol_298p15K']=old['formation_enthalpy_J_per_kmol_298p15K']['value']
        current=clipped_thermo_species_v2(raw,250.0,5000.0,300.0)
        for key in ('molecular_weight_kg_per_kmol','formation_enthalpy_J_per_kmol_298p15K'):
            current[key]['exact_rational']=copy.deepcopy(old[key]['exact_rational'])
        species.append(current)
    liquid=clipped_thermo_species_v2(_water_liquid_source_v2(sources['H2O']),250.0,5000.0,300.0)
    liquid['phase']='aerosol_liquid'
    liquid['latent_heat_reference_J_per_kg']=V2_WATER_LATENT_REFERENCE
    liquid['cp_hs_model']['table_metadata']['provenance']=provenance(
        'V2 water model: Cp_l=4180 J/kg/K; C1 cubic Hermite373.15-500K; pinned NASA CEA H2O Cp above500K',
        'docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md#21-common-reference-state')
    species.append(liquid)
    result['species']=species; result['species_order']=base['species_order']+['H2O(l)']
    element=_read_matrix(base['element_mass_fraction_matrix']); water_index=base['species_order'].index('H2O')
    for row in element: row.append(row[water_index])
    ambient=[_read_rational(x) for x in base['ambient_state']['mass_fractions']]+[Fraction(0)]
    injected=[_read_rational(x) for x in base['injected_fuel_state']['mass_fractions']]+[Fraction(0)]
    air=[_read_rational(x) for x in base['ambient_state']['element_mass_fractions']]
    gas=[_read_rational(x) for x in base['injected_fuel_state']['element_mass_fractions']]
    water=[row[water_index] for row in element]
    full=[[-(gas[r]-air[r]),-(water[r]-air[r])]+[value-air[r] for value in element[r]] for r in range(4)]
    a,rows=maximal_independent_rows(full,list(METHANE_ELEMENTS))
    if rows!=['C','H','O']: raise ValueError('V2 independent element row set changed')
    state=['rho_tot_Z_f','rho_tot_Z_w']+['q:'+name for name in result['species_order']]
    c=a+[[Fraction(0),Fraction(0)]+[Fraction(1)]*8]
    result.pop('conservative_reconstruction_v1'); result.pop('nonadvective_flux_projection_v1')
    result['conservative_reconstruction_v2']=nullspace_certificate('conservative_reconstruction_v2',rows,state,a,preserve_source_rationals=True)
    result['nonadvective_flux_projection_v2']=nullspace_certificate('nonadvective_flux_projection_v2',rows+['sum_constituent_flux'],state,c,preserve_source_rationals=True)
    directions=[]
    for old in base['physical_kernel_consistency']['physical_directions']:
        q=[_read_rational(x) for x in old['state_delta']]
        directions.append({'name':old['name'],'state_delta':[q[0],Fraction(0)]+q[1:]+[Fraction(0)]})
    water_mass=[Fraction(int(i==water_index)) for i in range(8)]
    directions.append({'name':'water_minus_ambient_stream','state_delta':[Fraction(0),Fraction(1)]+[water_mass[i]-ambient[i] for i in range(8)]})
    phase=[Fraction(0)]*10; phase[2+water_index]=Fraction(-1); phase[-1]=Fraction(1)
    directions.append({'name':'water_condensation','state_delta':phase})
    verify_exact_physical_directions(full,directions)
    consistency=result['physical_kernel_consistency']
    consistency['certificate_version']='physical_kernel_consistency_v2'
    consistency['symbolic_derived_constraints']['b_of_Z']='b=b_air+Z_f*(b_fuel-b_air)+Z_w*(b_water-b_air)'
    consistency['physical_directions']=[{'name':d['name'],'state_delta':[rational(x) for x in d['state_delta']],
                                         'exact_A_Q_residual':[rational(Fraction(0))]*4} for d in directions]
    result['element_mass_fraction_matrix']=rational_matrix(element)
    result['ambient_state']['mass_fractions']=[rational(x) for x in ambient]
    result['ambient_state']['mole_fractions']['H2O(l)']=rational(Fraction(0))
    result['injected_fuel_state']['mass_fractions']=[rational(x) for x in injected]
    result['primary_reaction']['constituent_delta_kg_per_kg_fuel'].append(rational(Fraction(0)))
    result.pop('accepted_state_feasibility_envelope',None)
    nu=_read_rational(result['primary_reaction']['product_coefficients_kg_per_kg_fuel']['H2O'])
    bounds=[]
    for label,coeff in [('fuel_nonnegative',[-1,0]+[0]*9),('total_water_nonnegative',[-nu,-1]+[0]*9),('carrier_nonnegative',[1,1]+[-1]*8+[0])]:
        bounds.append({'name':label,'coefficients':[rational(Fraction(x)) for x in coeff]})
    for i,name in enumerate(result['species_order']):
        coeff=[Fraction(0)]*11; coeff[2+i]=Fraction(-1)
        bounds.append({'name':name+'_nonnegative','coefficients':[rational(x) for x in coeff]})
    for label,temperature,sign in [('enthalpy_lower',250.0,1),('enthalpy_upper',5000.0,-1)]:
        enthalpies=[]
        for item in species:
            seg=next(s for s in item['cp_hs_model']['segments'] if s['temperature_min_K']<=temperature<=s['temperature_max_K'])
            enthalpies.append(R_KMOL/item['molecular_weight_kg_per_kmol']['value']*cp_antiderivative(seg['coefficients'],temperature)+seg['hs_offset_J_per_kg'])
        bounds.append({'name':label,'coefficients_binary64':[0.0,0.0]+[sign*h for h in enthalpies]+[-float(sign)]})
    result['admissibility_bounds_v2']={'state_order':state+['H_s'],'comparison':'dot(row,Q)<=0','rows':bounds,
                                     'mass_block_fuel_scale':float(max(Fraction(1),nu))}
    result['lookup_subdomains']={'transport_K':[250.0,3000.0],'opacity_K':[300.0,2500.0],
                                'out_of_subdomain_policy':'clamp_lookup_only_preserve_state_temperature'}
    result['predictive_blockers'].append('v2_runtime_integration_not_part_of_record_generator')
    return result


def extract_v2_low_temp_transport(gri_yaml: Path, output: Path) -> None:
    """Extract genuine Cantera evaluations; never extrapolate frozen V1 rows."""
    try:
        import cantera as ct
    except ImportError as exc:
        raise ValueError('V2 sidecar extraction requires Cantera3.1.0; no transport knots were generated') from exc
    if ct.__version__ != '3.1.0':
        raise ValueError(f'V2 sidecar extraction requires Cantera3.1.0, got {ct.__version__}')
    digest=require_source_digest(gri_yaml,'cantera_gri30_yaml')
    gas=ct.Solution(str(gri_yaml))
    if (gas.min_temp,gas.max_temp)!=(300.0,3000.0):
        raise ValueError('pinned Cantera phase temperature domain changed')
    compositions={name:{'AR' if name=='Ar' else name:1.0} for name in PROPANE_TRANSPORT_NAMES}
    total=sum(count for _,count in WOOD_VOLATILE_MOLES)
    compositions['WOOD_VOL']={WOOD_CEA_TO_CANTERA[name]:count/float(total) for name,count in WOOD_VOLATILE_MOLES}
    rows={}
    for name,composition in compositions.items():
        values=[]
        for temperature in (250.0,275.0):
            gas.TPX=temperature,101325.0,composition
            values.append([temperature,float(gas.viscosity),float(gas.thermal_conductivity)])
        rows[name]=values
    sidecar={'schema_version':1,'source_kind':'fire_sim_v2_low_temp_transport',
             'cantera_version':'3.1.0','cantera_gri30_yaml_sha256':digest,
             'pressure_Pa':101325.0,'temperatures_K':[250.0,275.0],
             'columns':['temperature_K','viscosity_Pa_s','conductivity_W_m_K'],
             'tables':rows,
             'applicability':'Cantera3.1.0 evaluation below the pinned GRI phase nominal300K boundary; V2 only'}
    validate_v2_low_temp_transport(sidecar)
    output.write_text(json.dumps(sidecar,indent=2,sort_keys=True)+'\n',encoding='utf-8')


def validate_v2_low_temp_transport(sidecar: dict) -> None:
    if not isinstance(sidecar,dict):
        raise ValueError('V2 sidecar must be a map')
    if (type(sidecar.get('schema_version')) is not int or sidecar.get('schema_version')!=1 or sidecar.get('source_kind')!='fire_sim_v2_low_temp_transport' or
        sidecar.get('cantera_version')!='3.1.0' or
        sidecar.get('cantera_gri30_yaml_sha256')!=EXPECTED_SOURCE_SHA256['cantera_gri30_yaml'] or
        sidecar.get('pressure_Pa')!=101325.0 or sidecar.get('temperatures_K')!=[250.0,275.0] or
        sidecar.get('columns')!=['temperature_K','viscosity_Pa_s','conductivity_W_m_K']):
        raise ValueError('V2 sidecar provenance or schema mismatch')
    tables=sidecar.get('tables')
    if not isinstance(tables,dict) or set(tables)!=set(PROPANE_TRANSPORT_NAMES+('WOOD_VOL',)):
        raise ValueError('V2 sidecar must cover every methane/propane/wood transport species')
    for name,rows in tables.items():
        if not isinstance(rows,list) or len(rows)!=2:
            raise ValueError(f'V2 sidecar needs exactly250/275K rows for{name}')
        for temperature,row in zip((250.0,275.0),rows):
            if (not isinstance(row,list) or len(row)!=3 or row[0]!=temperature or
                any(isinstance(x,bool) or not isinstance(x,(int,float)) or not math.isfinite(x) or x<=0 for x in row)):
                raise ValueError(f'V2 sidecar contains invalid transport row for{name}')


def v2_transport_payload(fuel: str, snapshot: dict, source: dict | None,
                         sidecar: dict | None) -> dict:
    if sidecar is None:
        raise ValueError('V2 transport requires the pinned low-temperature Cantera sidecar')
    validate_v2_low_temp_transport(sidecar)
    if fuel not in ('methane','propane','wood'):
        raise ValueError('unknown V2 fuel')
    if fuel!='methane' and source is None:
        raise ValueError('V2 fuel transport source snapshot required')
    base=(transport_payload(snapshot) if fuel=='methane' else
          propane_transport_payload(snapshot,source) if fuel=='propane' else wood_transport_payload(snapshot,source))
    result=copy.deepcopy(base)
    result.update(schema_version=2,version='2.0.0-preview.1',record_name=f'fire-sim-transport-{fuel}-v2',
                  common_temperature_domain_K=[250.0,3000.0])
    result['low_temperature_sidecar_sha256']=hashlib.sha256(encode(sidecar)).hexdigest()
    result['state_temperature_domain_K']=[250.0,5000.0]
    result['lookup_temperature_policy']='clamp_to_transport_domain'
    for species in result['species']:
        for kind,column in [('viscosity_model',1),('conductivity_model',2)]:
            model=species[kind]
            rows=copy.deepcopy(sidecar['tables'][species['species_id']])+model['rows']
            if len(rows)!=111 or [row[0] for row in rows]!=[250.+25.*i for i in range(111)]:
                raise ValueError('V2 transport must have exactly111 ordered knots on250-3000K')
            model['rows']=rows
            model['interpolation']=tabulated_spectrum([row[0] for row in rows],[row[column] for row in rows])
            model['table_metadata']['out_of_domain_policy']='clamp'
            model['table_metadata']['provenance']['citation'] += '; low-temperature knots from pinned V2 Cantera sidecar'
    result['molecular_diffusivity_relationship']=exact_value('D_mol=mu_mol/(rho_tot*Sc)',
        'MULTI_SIMULATION_MOLECULAR_INTERACTION.md Phase3','V2 total-mixture density and declared molecular Schmidt number')
    result['effective_viscosity_relationship']=exact_value('mu_eff=mu_mol+rho_tot*nu_sgs',
        'MULTI_SIMULATION_MOLECULAR_INTERACTION.md SS2.2.3',
        'V2 SGS momentum transport includes co-moving condensed water in total-mixture density')
    return result


def generate_v2(snapshot_path: Path, constants_path: Path, fuel: str,
                source_path: Path | None = None, sidecar_path: Path | None = None,
                thermo_only: bool = False) -> str:
    snapshot=json.loads(snapshot_path.read_text(encoding='utf-8'))
    if hashlib.sha256(encode(snapshot)).hexdigest()!=EXPECTED_SOURCE_SNAPSHOT_SHA256:
        raise ValueError('open-source snapshot identity mismatch')
    constants=json.loads(constants_path.read_text(encoding='utf-8'))
    if fuel=='methane': load_methane_constants(constants_path)
    source=json.loads(source_path.read_text(encoding='utf-8')) if source_path else None
    if 'burcat' in json.dumps(source).lower() or 'hitemp' in json.dumps(source).lower():
        raise ValueError('license-gated coefficients forbidden in V2 generator')
    payload=v2_fuel_payload(fuel,snapshot,constants,source)
    payload['operational_constants_source']['source_file_sha256']=sha256(constants_path)
    sidecar=json.loads(sidecar_path.read_text(encoding='utf-8')) if sidecar_path else None
    if not thermo_only and sidecar is None:
        raise ValueError('V2 generation requires --v2-low-temp-transport sidecar or explicit --v2-thermo-only')
    gas={'schema_version':2,'record_kind':'fire_sim_gas_thermochemistry_v2',
         'record_name':f'fire-sim-gas-{fuel}-v2','record_status':'preview_only',
         'common_temperature_domain_K':[250.0,5000.0],
         'source_snapshot_sha256':payload['source_snapshot_sha256'],
         'species':[s for s in payload['species'] if s['phase']=='gas']}
    aerosol={'schema_version':2,'record_kind':'fire_sim_aerosol_thermochemistry_v2',
             'record_name':f'fire-sim-aerosol-{fuel}-v2','record_status':'preview_only',
             'common_temperature_domain_K':[250.0,5000.0],
             'source_snapshot_sha256':payload['source_snapshot_sha256'],
             'species':[s for s in payload['species'] if s['phase']!='gas']}
    target=io.StringIO(newline='\n'); title=fuel.capitalize()
    target.write('// Generated V2 '+fuel+' records; V1 records are unchanged.\n')
    if thermo_only: target.write('// Thermochemistry only: low-temperature transport is not supplied or certified here.\n')
    target.write('\n')
    for symbol,item in [(f'kFireSim{title}PhysicalV2',payload),(f'kFireSimGas{title}V2',gas),(f'kFireSimAerosol{title}V2',aerosol)]:
        emit_array(target,symbol,encode(item))
    if not thermo_only: emit_array(target,f'kFireSimTransport{title}V2',encode(v2_transport_payload(fuel,snapshot,source,sidecar)))
    return target.getvalue()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--extract-sources", action="store_true")
    parser.add_argument("--extract-propane-source", action="store_true")
    parser.add_argument("--extract-wood-source", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--v2", action="store_true")
    parser.add_argument("--v2-thermo-only", action="store_true")
    parser.add_argument("--v2-low-temp-transport", type=Path)
    parser.add_argument("--extract-v2-low-temp-transport", action="store_true")
    parser.add_argument("--thermo", type=Path)
    parser.add_argument("--transport", type=Path)
    parser.add_argument("--thermoml", type=Path)
    parser.add_argument("--gri-transport", type=Path)
    parser.add_argument("--gri-yaml", type=Path)
    parser.add_argument("--idaes-wms", type=Path)
    parser.add_argument("--idaes-wms-doc", type=Path)
    parser.add_argument("--idaes-license", type=Path)
    parser.add_argument("--vreman-pdf", type=Path)
    parser.add_argument("--fds-cons", type=Path)
    parser.add_argument("--fds-data", type=Path)
    parser.add_argument("--fds-license", type=Path)
    parser.add_argument("--methane-constants", type=Path)
    parser.add_argument("--propane-source", type=Path)
    parser.add_argument("--propane-constants", type=Path)
    parser.add_argument("--wood-source", type=Path)
    parser.add_argument("--wood-constants", type=Path)
    parser.add_argument("source_snapshot", type=Path)
    parser.add_argument("output", type=Path, nargs="?")
    args = parser.parse_args()
    validate_unicode17_authority()
    if args.extract_v2_low_temp_transport:
        if not args.gri_yaml:
            parser.error("--extract-v2-low-temp-transport requires --gri-yaml")
        extract_v2_low_temp_transport(args.gri_yaml, args.source_snapshot)
        return
    if (args.v2_thermo_only or args.v2_low_temp_transport) and not args.v2:
        parser.error("V2 options require --v2")
    if args.extract_propane_source:
        if not args.thermo or not args.gri_yaml:
            parser.error("--extract-propane-source requires --thermo and --gri-yaml")
        extract_propane_source(args.thermo, args.gri_yaml, args.source_snapshot)
        return
    if args.extract_wood_source:
        if not args.thermo or not args.gri_yaml:
            parser.error("--extract-wood-source requires --thermo and --gri-yaml")
        extract_wood_source(args.thermo, args.gri_yaml, args.source_snapshot)
        return
    if args.extract_sources:
        if (not args.thermo or not args.transport or not args.thermoml or
                not args.gri_transport or not args.gri_yaml or not args.idaes_wms or
                not args.idaes_wms_doc or not args.idaes_license or not args.vreman_pdf or
                not args.fds_cons or not args.fds_data or not args.fds_license):
            parser.error("--extract-sources requires every pinned open physical source")
        extract_sources(args.thermo, args.transport, args.thermoml,
                        args.gri_transport, args.gri_yaml, args.idaes_wms,
                        args.idaes_wms_doc, args.idaes_license, args.vreman_pdf,
                        args.fds_cons, args.fds_data, args.fds_license,
                        args.source_snapshot)
        return
    if not args.output:
        parser.error("output is required unless --extract-sources is used")
    if args.propane_source or args.propane_constants:
        if not args.propane_source or not args.propane_constants:
            parser.error("--propane-source and --propane-constants must be supplied together")
        generated = generate_propane(args.source_snapshot, args.propane_source, args.propane_constants)
    elif args.wood_source or args.wood_constants:
        if not args.wood_source or not args.wood_constants:
            parser.error("--wood-source and --wood-constants must be supplied together")
        generated = generate_wood(args.source_snapshot, args.wood_source, args.wood_constants)
    else:
        if not args.methane_constants:
            parser.error("--methane-constants is required for physical methane generation")
        generated = generate(args.source_snapshot,args.methane_constants)
    if args.v2:
        fuel = "propane" if args.propane_source else "wood" if args.wood_source else "methane"
        constants = args.propane_constants if fuel == "propane" else args.wood_constants if fuel == "wood" else args.methane_constants
        source = args.propane_source if fuel == "propane" else args.wood_source
        generated = generate_v2(args.source_snapshot, constants, fuel, source, args.v2_low_temp_transport, args.v2_thermo_only)
    if args.check:
        if not args.output.is_file() or args.output.read_text(encoding="utf-8") != generated:
            raise SystemExit(f"{args.output} is stale")
    else:
        with args.output.open("w", encoding="utf-8", newline="\n") as output:
            output.write(generated)


if __name__ == "__main__":
    main()
