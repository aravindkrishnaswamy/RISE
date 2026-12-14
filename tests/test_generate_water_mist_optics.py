#!/usr/bin/env python3
"""Gates for tools/generate_water_mist_optics.py (Phase 3 water-mist Mie table).

The Mie series is checked against references it does not compute itself:
published values (Bohren & Huffman's sample sphere; Wiscombe's MIEV0 test
case), closed forms (the Rayleigh limit, van de Hulst's anomalous diffraction
for m -> 1), the extinction-paradox limit Q_ext -> 2, and the asymmetry
parameter from an angular quadrature of the amplitude functions S1, S2 (a
different estimator from the series formula).  The distribution average is
checked against the definition of r_eff and the geometric-optics mass
extinction, and the table against --check.
"""
import cmath
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import generate_water_mist_optics as mist

TOOL = ROOT / 'tools' / 'generate_water_mist_optics.py'


def amplitude_g(x, m, samples=4000):
    """g = <cos theta> of |S1|^2 + |S2|^2 by midpoint quadrature in theta (independent of the series g)."""
    y = m * x
    xstop = x + 4.0 * x ** (1.0 / 3.0) + 2.0
    nstop = int(xstop)
    nmx = int(max(xstop, abs(y))) + 15
    d = [0j] * (nmx + 1)
    for n in range(nmx, 0, -1):
        d[n - 1] = n / y - 1.0 / (d[n] + n / y)
    psi0, psi1, chi0, chi1 = math.cos(x), math.sin(x), -math.sin(x), math.cos(x)
    xi1 = complex(psi1, -chi1)
    a, b = [], []
    for n in range(1, nstop + 1):
        psi = (2 * n - 1) * psi1 / x - psi0
        chi = (2 * n - 1) * chi1 / x - chi0
        xi = complex(psi, -chi)
        a.append(((d[n] / m + n / x) * psi - psi1) / ((d[n] / m + n / x) * xi - xi1))
        b.append(((m * d[n] + n / x) * psi - psi1) / ((m * d[n] + n / x) * xi - xi1))
        psi0, psi1, chi0, chi1 = psi1, psi, chi1, chi
        xi1 = complex(psi1, -chi1)
    num = den = 0.0
    for i in range(samples):
        theta = (i + 0.5) * math.pi / samples
        mu = math.cos(theta)
        pi0, pi1 = 0.0, 1.0
        s1 = s2 = 0j
        for k, (an, bn) in enumerate(zip(a, b)):
            n = k + 1
            tau = n * mu * pi1 - (n + 1) * pi0
            f = (2 * n + 1) / (n * (n + 1))
            s1 += f * (an * pi1 + bn * tau)
            s2 += f * (an * tau + bn * pi1)
            pi0, pi1 = pi1, ((2 * n + 1) * mu * pi1 - (n + 1) * pi0) / n
        p = (abs(s1) ** 2 + abs(s2) ** 2) * math.sin(theta)
        num += p * mu
        den += p
    return num / den


class MieSeries(unittest.TestCase):
    def test_bohren_huffman_sample_sphere(self):
        # Bohren & Huffman (1983) Appendix A sample: radius 0.525 um, wavelength 0.6328 um,
        # m = 1.55: Q_sca = Q_ext = 3.1054, Q_back = 2.9253.
        q_ext, q_sca, q_back, _ = mist.bhmie(2.0 * math.pi * 0.525 / 0.6328, 1.55)
        self.assertAlmostEqual(q_ext, 3.1054, delta=5e-5)
        self.assertAlmostEqual(q_sca, 3.1054, delta=5e-5)
        self.assertAlmostEqual(q_back, 2.9253, delta=5e-5)

    def test_wiscombe_nonabsorbing_case(self):
        # Wiscombe (1979) MIEV0 test case m = 1.5, x = 10: Q_ext = Q_sca = 2.881999.
        q_ext, q_sca, _, _ = mist.bhmie(10.0, 1.5)
        self.assertAlmostEqual(q_ext, 2.881999, delta=2e-6)
        self.assertAlmostEqual(q_sca, 2.881999, delta=2e-6)

    def test_rayleigh_limit(self):
        # x -> 0: Q_sca = 8/3 x^4 |a|^2, Q_abs = 4 x Im(a), a = (m^2 - 1)/(m^2 + 2).
        for m in (complex(1.33, 1e-9), complex(1.33, 0.01), complex(1.75, 0.5)):
            x = 1e-3
            a = (m * m - 1) / (m * m + 2)
            q_ext, q_sca, _, g = mist.bhmie(x, m)
            self.assertLess(abs(q_sca / (8.0 / 3.0 * x ** 4 * abs(a) ** 2) - 1.0), 1e-5)
            self.assertLess(abs((q_ext - q_sca) / (4.0 * x * a.imag) - 1.0), 1e-5)
            self.assertLess(abs(g), 1e-5)

    def test_extinction_paradox(self):
        # Large spheres extinguish twice their cross-section (geometric optics plus diffraction).
        for m in (complex(1.33, 0.0), complex(1.33, 1e-8)):
            q_ext, _, _, _ = mist.bhmie(2000.0, m)
            self.assertLess(abs(q_ext - 2.0), 0.02)

    def test_anomalous_diffraction(self):
        # van de Hulst: m -> 1, x >> 1: Q_ext = 2 - 4 sin(rho)/rho + 4 (1 - cos rho)/rho^2, rho = 2 x (m - 1).
        for x in (100.0, 300.0):
            m = 1.01
            rho = 2.0 * x * (m - 1.0)
            q_ada = 2.0 - 4.0 * math.sin(rho) / rho + 4.0 * (1.0 - math.cos(rho)) / rho ** 2
            q_ext, q_sca, _, _ = mist.bhmie(x, m)
            self.assertLess(abs(q_ext - q_ada), 0.02 * q_ada)
            self.assertAlmostEqual(q_ext, q_sca, delta=1e-9)

    def test_asymmetry_against_angular_quadrature(self):
        for x, m in ((5.213, 1.55), (10.0, 1.5), (3.0, complex(1.33, 0.01)), (40.0, complex(1.333, 2e-9))):
            g = mist.bhmie(x, m)[3]
            self.assertAlmostEqual(g, amplitude_g(x, m), delta=2e-5)


class WaterCloud(unittest.TestCase):
    def test_refractive_index_rows(self):
        n = mist.refractive_index(550.0)   # a table row: exact n, k up to the log-linear round trip
        self.assertEqual(n.real, 1.333)
        self.assertLess(abs(n.imag / 1.96e-9 - 1.0), 1e-12)
        n = mist.refractive_index(633.0)
        self.assertTrue(1.331 < n.real < 1.332 and 1.39e-8 < n.imag < 1.64e-8)

    def test_effective_radius(self):
        # The quadrature's <r^3>/<r^2> is the declared effective radius, up to the truncated
        # tails: the r^3-weighted lognormal is centred 3 ln(sigma_g) above r_g, so a +-6 sigma
        # window drops about 1e-6 of its weight.
        s = math.log(mist.SIGMA_G)
        r_g = mist.geometric_radius(mist.EFFECTIVE_RADIUS_M, mist.SIGMA_G)
        lo = math.log(r_g) - mist.QUAD_SIGMAS * s
        step = 2.0 * mist.QUAD_SIGMAS * s / mist.QUAD_POINTS
        m2 = m3 = 0.0
        for i in range(mist.QUAD_POINTS):
            ln_r = lo + (i + 0.5) * step
            w = math.exp(-0.5 * ((ln_r - math.log(r_g)) / s) ** 2)
            m2 += w * math.exp(2 * ln_r)
            m3 += w * math.exp(3 * ln_r)
        self.assertLess(abs(m3 / m2 / mist.EFFECTIVE_RADIUS_M - 1.0), 5e-6)

    def test_bulk_optics_limits(self):
        # Geometric optics: k_ext = 3 <Q_ext> / (4 rho r_eff) with <Q_ext> near 2 (x_eff ~ 50-80).
        geometric = 3.0 * 2.0 / (4.0 * mist.WATER_DENSITY_KG_PER_M3 * 1000.0 * mist.EFFECTIVE_RADIUS_M)
        for nm in (450.0, 550.0, 633.0):
            k_ext, omega, g = mist.bulk_optics(nm)
            self.assertLess(abs(k_ext / geometric - 1.0), 0.10)
            self.assertTrue(0.99999 < omega < 1.0)
            self.assertTrue(0.8 < g < 0.9)

    def test_quadrature_converged(self):
        for nm in (450.0, 633.0):
            a = mist.bulk_optics(nm)
            b = mist.bulk_optics(nm, points=4 * mist.QUAD_POINTS, sigmas=mist.QUAD_SIGMAS + 1.0)
            for u, v in zip(a, b):
                self.assertLess(abs(u - v) / v, 1e-4)


class Table(unittest.TestCase):
    def test_check_and_digest(self):
        subprocess.run([sys.executable, str(TOOL), '--check'], check=True, cwd=str(ROOT))
        table = json.loads(mist.DEFAULT_OUTPUT.read_text(encoding='utf-8'))
        self.assertTrue(mist.verify_digest(table))
        self.assertEqual(table['status'], 'owner_approved_2026-12-14')
        self.assertEqual([r[0] for r in table['rows']], list(mist.WAVELENGTHS_NM))
        with tempfile.TemporaryDirectory() as tmp:
            tampered = dict(table)
            tampered['rows'] = [list(r) for r in table['rows']]
            tampered['rows'][3][1] *= 1.001
            path = Path(tmp) / 'table.json'
            path.write_bytes(mist.encode_file(tampered))
            result = subprocess.run([sys.executable, str(TOOL), '--check', str(path)], cwd=str(ROOT),
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('table_sha256', result.stderr)


if __name__ == '__main__':
    unittest.main()
