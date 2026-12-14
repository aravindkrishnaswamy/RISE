#!/usr/bin/env python3
"""Water-mist optics for PredictiveWithWaterMistV2 (Phase 3): a Mie computation.

Computes the bulk optical properties of a cloud of liquid-water droplets at the
wavelength rows of the FireOptics water-mist table (380, 450, 550, 633, 700 and
780 nm; FireOptics.cpp PredictiveWithWaterMistV2):

  k_ext  mass extinction coefficient per gram of liquid water (m^2/g)
  omega  single-scattering albedo
  g      asymmetry parameter

for spheres of liquid water with the Hale & Querry (1973) refractive index,
averaged over a lognormal number distribution of radii.  The Mie series is the
Bohren & Huffman (1983) BHMIE algorithm (Appendix A of "Absorption and
Scattering of Light by Small Particles"): Riccati-Bessel functions by upward
recurrence, the logarithmic derivative D_n(mx) by downward recurrence from
nmx = max(nstop, |mx|) + 15, and nstop = x + 4 x^(1/3) + 2 terms.

Data source owner-approved 2026-12-14: the Hale & Querry (1973) liquid-water
index (25 C) and a lognormal droplet distribution with effective radius 5 um
and geometric standard deviation 1.5.  The table is wired into FireOptics'
PredictiveWithWaterMistV2 through the generated FireWaterMistOpticsV2Data.inc
(rows and digest); the record still is not a qualified predictive record
(IsQualifiedPredictiveRecordId): which evidence lets a V2 run earn predictive
is owner-pending.

Usage:
  generate_water_mist_optics.py                   write the JSON table and the C++ .inc
  generate_water_mist_optics.py --check           regenerate and compare both (bytes and digest)

The table pins its own digest: "table_sha256" is the SHA-256 of the canonical
JSON (sorted keys, compact separators, UTF-8) of every other member.  Values
are rounded to 9 significant digits so the bytes do not depend on the last
ulps of the platform's libm.
"""
import argparse
import cmath
import hashlib
import json
import math
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OUTPUT = ROOT / 'docs' / 'data' / 'fire_water_mist_optics_v2.json'
DEFAULT_INC = ROOT / 'src' / 'Library' / 'Utilities' / 'FireWaterMistOpticsV2Data.inc'

# The FireOptics water-mist table rows (nm).  450/550/633 are the RGB proxy
# wavelengths (PelApproximate*: 550 and 633; extinction_angstrom_exponent_450_633).
WAVELENGTHS_NM = (380.0, 450.0, 550.0, 633.0, 700.0, 780.0)

# Hale, G. M. and Querry, M. R. (1973), "Optical constants of water in the
# 200-nm to 200-um wavelength region", Applied Optics 12(3):555-563, Table I
# (25 C): wavelength (um), n, k.  Transcribed from the paper's table.
HALE_QUERRY_1973 = (
    (0.350, 1.343, 2.32e-9),
    (0.375, 1.341, 1.94e-9),
    (0.400, 1.339, 1.86e-9),
    (0.425, 1.338, 1.30e-9),
    (0.450, 1.337, 1.02e-9),
    (0.475, 1.336, 9.35e-10),
    (0.500, 1.335, 1.00e-9),
    (0.525, 1.334, 1.32e-9),
    (0.550, 1.333, 1.96e-9),
    (0.575, 1.333, 3.60e-9),
    (0.600, 1.332, 1.09e-8),
    (0.625, 1.332, 1.39e-8),
    (0.650, 1.331, 1.64e-8),
    (0.675, 1.331, 2.23e-8),
    (0.700, 1.331, 3.35e-8),
    (0.725, 1.330, 9.15e-8),
    (0.750, 1.330, 1.56e-7),
    (0.775, 1.330, 1.48e-7),
    (0.800, 1.329, 1.25e-7),
)

# Droplet population (owner-approved 2026-12-14): lognormal number distribution
# n(r) dr = N / (sqrt(2 pi) ln(sigma_g) r) exp(-(ln r - ln r_g)^2 / (2 ln^2 sigma_g)) dr,
# effective radius r_eff = <r^3>/<r^2> = r_g exp(2.5 ln^2 sigma_g).
EFFECTIVE_RADIUS_M = 5.0e-6
SIGMA_G = 1.5
# Liquid water density at 25 C (kg/m^3), the temperature of the index table.
WATER_DENSITY_KG_PER_M3 = 997.05
# Quadrature: midpoint rule in ln r over +-QUAD_SIGMAS geometric standard deviations.
QUAD_SIGMAS = 6.0
QUAD_POINTS = 6400
SIGNIFICANT_DIGITS = 9


def bhmie(x, m):
    """Bohren-Huffman BHMIE: returns (q_ext, q_sca, q_back, g) for size parameter x, index m.

    m is the refractive index relative to the medium (here air, 1.0).  The
    imaginary part is positive for absorption (m = n + i k).
    """
    if not (x > 0.0):
        raise ValueError('size parameter must be positive')
    m = complex(m)
    y = m * x
    xstop = x + 4.0 * x ** (1.0 / 3.0) + 2.0
    nstop = int(xstop)
    nmx = int(max(xstop, abs(y))) + 15
    # Logarithmic derivative D_n(y) by downward recurrence.
    d = [0j] * (nmx + 1)
    for n in range(nmx, 0, -1):
        en = n / y
        d[n - 1] = en - 1.0 / (d[n] + en)
    psi0 = math.cos(x)
    psi1 = math.sin(x)
    chi0 = -math.sin(x)
    chi1 = math.cos(x)
    xi1 = complex(psi1, -chi1)
    q_ext = 0.0
    q_sca = 0.0
    g_sum = 0.0
    back = 0j
    an_prev = bn_prev = 0j
    for n in range(1, nstop + 1):
        fn = (2.0 * n + 1.0) / (n * (n + 1.0))
        psi = (2.0 * n - 1.0) * psi1 / x - psi0
        chi = (2.0 * n - 1.0) * chi1 / x - chi0
        xi = complex(psi, -chi)
        an = ((d[n] / m + n / x) * psi - psi1) / ((d[n] / m + n / x) * xi - xi1)
        bn = ((m * d[n] + n / x) * psi - psi1) / ((m * d[n] + n / x) * xi - xi1)
        q_sca += (2.0 * n + 1.0) * (abs(an) ** 2 + abs(bn) ** 2)
        q_ext += (2.0 * n + 1.0) * (an.real + bn.real)
        g_sum += fn * (an.real * bn.real + an.imag * bn.imag)
        if n > 1:
            g_sum += ((n - 1.0) * (n + 1.0) / n) * (
                an_prev.real * an.real + an_prev.imag * an.imag +
                bn_prev.real * bn.real + bn_prev.imag * bn.imag)
        back += (2.0 * n + 1.0) * (-1.0) ** n * (an - bn)
        an_prev, bn_prev = an, bn
        psi0, psi1 = psi1, psi
        chi0, chi1 = chi1, chi
        xi1 = complex(psi1, -chi1)
    q_sca *= 2.0 / (x * x)
    q_ext *= 2.0 / (x * x)
    g = 4.0 * g_sum / (q_sca * x * x) if q_sca > 0.0 else 0.0
    q_back = abs(back) ** 2 / (x * x)
    return q_ext, q_sca, q_back, g


def refractive_index(wavelength_nm):
    """Hale & Querry (1973) n + i k at wavelength_nm: n linear and k log-linear in wavelength."""
    um = wavelength_nm / 1000.0
    table = HALE_QUERRY_1973
    if not (table[0][0] <= um <= table[-1][0]):
        raise ValueError('wavelength outside the transcribed Hale & Querry rows')
    for (l0, n0, k0), (l1, n1, k1) in zip(table, table[1:]):
        if l0 <= um <= l1:
            t = (um - l0) / (l1 - l0)
            n = n0 + t * (n1 - n0)
            k = math.exp(math.log(k0) + t * (math.log(k1) - math.log(k0)))
            return complex(n, k)
    raise AssertionError('unreachable')


def geometric_radius(effective_radius_m, sigma_g):
    s = math.log(sigma_g)
    return effective_radius_m * math.exp(-2.5 * s * s)


def bulk_optics(wavelength_nm, effective_radius_m=EFFECTIVE_RADIUS_M, sigma_g=SIGMA_G,
                points=QUAD_POINTS, sigmas=QUAD_SIGMAS, density=WATER_DENSITY_KG_PER_M3):
    """(k_ext m^2/g, omega, g) of the lognormal water cloud at one wavelength."""
    m = refractive_index(wavelength_nm)
    s = math.log(sigma_g)
    r_g = geometric_radius(effective_radius_m, sigma_g)
    lam = wavelength_nm * 1e-9
    lo = math.log(r_g) - sigmas * s
    step = 2.0 * sigmas * s / points
    ext = sca = gsca = volume = 0.0
    for i in range(points):
        ln_r = lo + (i + 0.5) * step
        r = math.exp(ln_r)
        # n(r) dr = w(ln r) d ln r with w the normal density in ln r.
        z = (ln_r - math.log(r_g)) / s
        w = math.exp(-0.5 * z * z) * step
        q_ext, q_sca, _, g = bhmie(2.0 * math.pi * r / lam, m)
        area = math.pi * r * r
        ext += w * q_ext * area
        sca += w * q_sca * area
        gsca += w * g * q_sca * area
        volume += w * (4.0 / 3.0) * math.pi * r ** 3
    mass_g = volume * density * 1000.0
    return ext / mass_g, sca / ext, gsca / sca


def significant(value, digits=SIGNIFICANT_DIGITS):
    return float(f'{value:.{digits - 1}e}')


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=False).encode('utf-8')


def build_table():
    rows = []
    for nm in WAVELENGTHS_NM:
        k_ext, omega, g = bulk_optics(nm)
        m = refractive_index(nm)
        rows.append([nm, significant(k_ext), significant(omega), significant(g),
                     significant(m.real), significant(m.imag)])
    k450 = next(r[1] for r in rows if r[0] == 450.0)
    k633 = next(r[1] for r in rows if r[0] == 633.0)
    table = {
        'record_name': 'fire-water-mist-optics-mie-v2',
        'status': 'owner_approved_2026-12-14',
        'status_note': ('Water-mist data source owner-approved 2026-12-14: Hale & Querry (1973) liquid-water '
                        'index, lognormal droplets r_eff = 5 um, sigma_g = 1.5. Wired into FireOptics '
                        'PredictiveWithWaterMistV2, which is not a qualified predictive record (evidence '
                        'owner-pending).'),
        'method': 'Bohren-Huffman BHMIE Mie series, midpoint rule in ln r',
        'refractive_index_source': 'Hale, G. M. and Querry, M. R. (1973) Applied Optics 12(3):555-563, Table I (25 C)',
        'refractive_index_interpolation': 'n linear, k log-linear in wavelength between table rows',
        'refractive_index_rows_um_n_k': [list(r) for r in HALE_QUERRY_1973],
        'size_distribution': {
            'kind': 'lognormal_number',
            'effective_radius_m': EFFECTIVE_RADIUS_M,
            'geometric_standard_deviation': SIGMA_G,
            'geometric_radius_m': significant(geometric_radius(EFFECTIVE_RADIUS_M, SIGMA_G)),
            'quadrature': {'variable': 'ln r', 'rule': 'midpoint', 'points': QUAD_POINTS,
                           'half_width_ln_sigma': QUAD_SIGMAS},
        },
        'water_density_kg_per_m3': WATER_DENSITY_KG_PER_M3,
        'significant_digits': SIGNIFICANT_DIGITS,
        'row_columns': ['wavelength_nm', 'k_ext_m2_per_g', 'omega', 'g', 'n', 'k'],
        'rows': rows,
        'extinction_angstrom_exponent_450_633': significant(-math.log(k633 / k450) / math.log(633.0 / 450.0)),
    }
    out = dict(table)
    out['table_sha256'] = hashlib.sha256(canonical(table)).hexdigest()
    return out


def encode_file(table):
    return (json.dumps(table, indent=2, sort_keys=True) + '\n').encode('utf-8')


def encode_inc(table):
    """The C++ fragment FireOptics.cpp includes: rows (nm, k_ext m^2/g, omega, g), exponent, digest."""
    lines = ['// Generated by tools/generate_water_mist_optics.py from docs/data/fire_water_mist_optics_v2.json;',
             '// do not edit (generate_water_mist_optics.py --check). Owner-approved 2026-12-14.',
             f'const char kFireWaterMistOpticsV2TableSHA256[] = "{table["table_sha256"]}";',
             f'const char kFireWaterMistOpticsV2Source[] = "{table["refractive_index_source"]}; lognormal r_eff '
             f'{table["size_distribution"]["effective_radius_m"]!r} m, sigma_g {table["size_distribution"]["geometric_standard_deviation"]!r}; '
             f'{table["method"]}";',
             '// The Pel RGB proxy k(lambda) = k_633 (lambda/633)^-n needs n >= 0 (HeterogeneousMedium); the',
             '// Mie extinction rises slightly with wavelength (n < 0), so the proxy uses max(0, n): flat.',
             f'const double kFireWaterMistOpticsV2Angstrom450633 = {table["extinction_angstrom_exponent_450_633"]!r};',
             f'const double kFireWaterMistOpticsV2PelExponent = {max(0.0, table["extinction_angstrom_exponent_450_633"])!r};',
             f'const double kFireWaterMistOpticsV2Rows[{len(table["rows"])}][4] = {{']
    for r in table['rows']:
        lines.append(f'\t{{ {r[0]!r}, {r[1]!r}, {r[2]!r}, {r[3]!r} }},')
    lines.append('};')
    return ('\n'.join(lines) + '\n').encode('utf-8')


def verify_digest(table):
    body = {k: v for k, v in table.items() if k != 'table_sha256'}
    return hashlib.sha256(canonical(body)).hexdigest() == table.get('table_sha256')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true', help='regenerate and compare with the table on disk')
    parser.add_argument('table', nargs='?', type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument('inc', nargs='?', type=Path, default=DEFAULT_INC)
    args = parser.parse_args()
    table = build_table()
    generated, inc = encode_file(table), encode_inc(table)
    if args.check:
        existing = args.table.read_bytes()
        if not verify_digest(json.loads(existing)):
            print(f'{args.table}: table_sha256 does not match its contents', file=sys.stderr)
            return 1
        if existing != generated:
            print(f'{args.table}: differs from the regenerated table', file=sys.stderr)
            return 1
        if args.inc.read_bytes() != inc:
            print(f'{args.inc}: differs from the regenerated C++ table', file=sys.stderr)
            return 1
        return 0
    args.table.parent.mkdir(parents=True, exist_ok=True)
    args.table.write_bytes(generated)
    args.inc.write_bytes(inc)
    return 0


if __name__ == '__main__':
    sys.exit(main())
