//////////////////////////////////////////////////////////////////////
//
//  LiquidLevelSet.cpp - HJ-WENO5 level-set advection, TVD-RK3
//  reinitialization, curvature/volume tools, and Enright marker particles.
//  Conventions: phi < 0 liquid, phi >= 0 air; cell-centred uniform grid h;
//  thin axes (n[a] == 1) carry zero derivative.
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "LiquidLevelSet.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace RISE { namespace Simulation { namespace Liquid {

namespace {
constexpr double Pi = 3.14159265358979323846;
inline double Sq(double x) { return x*x; }

std::size_t Rows(const std::array<int,3>& d) { return std::size_t(d[1])*std::size_t(d[2]); }

// splitmix64: a reproducible hash of (cell, step, index) for seeding.
std::uint64_t Mix(std::uint64_t x)
{
	x += 0x9e3779b97f4a7c15ull;
	x = (x ^ (x >> 30))*0xbf58476d1ce4e5b9ull;
	x = (x ^ (x >> 27))*0x94d049bb133111ebull;
	return x ^ (x >> 31);
}
double Uniform(std::uint64_t& state)
{
	state = Mix(state);
	return double(state >> 11)*(1.0/9007199254740992.0);
}

// Smoothed Heaviside and delta, epsilon = 1.5 h.
double Heaviside(double x, double eps)
{
	if (x < -eps) return 0;
	if (x > eps) return 1;
	return 0.5*(1 + x/eps + std::sin(Pi*x/eps)/Pi);
}
double Delta(double x, double eps)
{
	if (std::fabs(x) > eps) return 0;
	return 0.5*(1 + std::cos(Pi*x/eps))/eps;
}

// |grad phi| by central differences (one-sided at the ends; 0 along thin axes).
// m7f: with a barrier, one-sided at a closed face too (0 between two).
double GradientNorm(const Grid& g, const std::vector<double>& phi, int i, int j, int k, const LevelSetBarrier* barrier = nullptr)
{
	const int idx[3] = {i, j, k};
	double s = 0;
	for (int a = 0; a < 3; ++a) {
		if (g.n[a] == 1) continue;
		int lo[3] = {i, j, k}, hi[3] = {i, j, k};
		double span = 2;
		if (barrier && !barrier->closed[std::size_t(a)].empty()) {
			lo[a] = barrier->Reach(g, idx, a, -1);
			hi[a] = barrier->Reach(g, idx, a, 1);
			span = hi[a] - lo[a];
			if (span == 0) continue;
		}
		else if (idx[a] == 0) { ++hi[a]; span = 1; }
		else if (idx[a] == g.n[a] - 1) { --lo[a]; span = 1; }
		else { --lo[a]; ++hi[a]; }
		s += Sq((phi[g.C(hi[0], hi[1], hi[2])] - phi[g.C(lo[0], lo[1], lo[2])])/(span*g.h));
	}
	return std::sqrt(s);
}

V3 Gradient(const Grid& g, const std::vector<double>& phi, const V3& x)
{
	V3 n{{0, 0, 0}};
	for (int a = 0; a < 3; ++a) {
		if (g.n[a] == 1) continue;
		V3 p = x, m = x;
		p[a] += 0.5*g.h; m[a] -= 0.5*g.h;
		n[a] = (SampleCells(g, phi, p) - SampleCells(g, phi, m))/g.h;
	}
	return n;
}

bool InDomain(const Grid& g, const V3& x)
{
	for (int a = 0; a < 3; ++a)
		if (!(x[a] >= g.origin[a] && x[a] <= g.origin[a] + g.h*g.n[a])) return false;
	return true;
}
} // namespace

// ------------------------------------------------------------------ WENO5 & barrier stencils

// 5th-order Jiang-Shu HJ-WENO derivative reconstruction from 5 finite-difference slopes.
double Weno5(double v1, double v2, double v3, double v4, double v5)
{
	const double s1 = 13.0/12.0*Sq(v1 - 2*v2 + v3) + 0.25*Sq(v1 - 4*v2 + 3*v3);
	const double s2 = 13.0/12.0*Sq(v2 - 2*v3 + v4) + 0.25*Sq(v2 - v4);
	const double s3 = 13.0/12.0*Sq(v3 - 2*v4 + v5) + 0.25*Sq(3*v3 - 4*v4 + v5);
	const double eps = 1e-6*std::max(std::max(std::max(Sq(v1), Sq(v2)), std::max(Sq(v3), Sq(v4))), Sq(v5)) + 1e-99;
	const double a1 = 0.1/Sq(s1 + eps), a2 = 0.6/Sq(s2 + eps), a3 = 0.3/Sq(s3 + eps);
	const double p1 = v1/3 - 7*v2/6 + 11*v3/6;
	const double p2 = -v2/6 + 5*v3/6 + v4/3;
	const double p3 = v3/3 + 5*v4/6 - v5/6;
	return (a1*p1 + a2*p2 + a3*p3)/(a1 + a2 + a3);
}

void LevelSetBarrier::Clear()
{
	for (int a = 0; a < 3; ++a) { closed[std::size_t(a)].clear(); cells[std::size_t(a)].clear(); samples[std::size_t(a)].clear(); }
	second = Second();
	reads = false;
}

void LevelSetBarrier::Second::IndexSlots(std::size_t gridCells)
{
	slotOf.assign(gridCells, -1);
	for (std::size_t k = 0; k < cells.size(); ++k) slotOf[cells[k]] = std::int32_t(k);
}

std::ptrdiff_t LevelSetBarrier::Second::Slot(std::size_t cell) const
{
	if (!slotOf.empty()) return cell < slotOf.size() ? std::ptrdiff_t(slotOf[cell]) : -1;
	const auto it = std::lower_bound(cells.begin(), cells.end(), cell);
	return it != cells.end() && *it == cell ? std::ptrdiff_t(it - cells.begin()) : -1;
}

// Evaluates the extrapolated opposite-side phi value across a closed sheet face,
// clamping normal reach and enforcing a dry-side floor when the opposite side is air.
double LevelSetBarrier::Second::Value(std::size_t k, const std::vector<double>& f) const
{
	double v = 0, s = 0;
	for (std::uint32_t t = start[k]; t < start[k + 1]; ++t) { v += w0[t]*f[term[t]]; s += w1[t]*f[term[t]]; }
	const double r = reach[k], po = v;
	v += std::min(r, std::max(-r, -r*s));
	if (k + 1 < dryStart.size() && dryStart[k + 1] > dryStart[k] && po >= 0) {
		double least = std::numeric_limits<double>::infinity();
		for (std::uint32_t t = dryStart[k]; t < dryStart[k + 1]; ++t) least = std::min(least, f[dry[t]]);
		if (least >= dryLevel) v = std::max(v, least);
	}
	return v;
}

void LevelSetBarrier::Second::Evaluate(const std::vector<double>& f, std::vector<double>& out, Pool* pool) const
{
	out.assign(cells.size(), 0.0);
	ForRows(pool, cells.size(), 1024, [&](std::size_t a, std::size_t b) {
		for (std::size_t k = a; k < b; ++k) if (valid[k]) out[k] = Value(k, f);
	});
}

// Steps up to |offset| cells along `axis`, stopping at domain bounds or a closed barrier face.
int LevelSetBarrier::Reach(const Grid& g, const int idx[3], int axis, int offset) const
{
	const std::vector<std::uint8_t>& cl = closed[std::size_t(axis)];
	int f[3] = {idx[0], idx[1], idx[2]};
	int t = idx[axis];
	const int dir = offset > 0 ? 1 : -1;
	for (int step = 0; step < std::abs(offset); ++step) {
		const int nt = t + dir;
		if (nt < 0 || nt >= g.n[axis]) break;
		f[axis] = std::max(t, nt);
		if (!cl.empty() && cl[g.F(axis, f[0], f[1], f[2])] == 1) break;
		t = nt;
	}
	return t;
}

void LevelSetBarrier::Build(const Grid& g, const std::array<std::vector<std::pair<std::size_t, std::uint8_t>>,3>& faces)
{
	Build(g, faces, Second());
}

// Precomputes 7-point sided WENO stencils for all cells within 3 cells of any closed face,
// substituting across-sheet `Second` values when defined instead of crossing the barrier.
void LevelSetBarrier::Build(const Grid& g, const std::array<std::vector<std::pair<std::size_t, std::uint8_t>>,3>& faces, Second given)
{
	Clear();
	second = std::move(given);
	// m7l: a stencil from a cell of side s reads the second value of a cell across one closed face
	// when that cell is of side -s and its second value is defined.
	auto secondSlot = [&](std::size_t cell, std::int32_t own) -> std::ptrdiff_t {
		if (own == 0 || second.Empty()) return -1;
		const std::ptrdiff_t k = second.Slot(cell);
		return k >= 0 && second.valid[std::size_t(k)] && second.side[std::size_t(k)] == -own ? k : -1;
	};
	for (int a = 0; a < 3; ++a) {
		if (faces[std::size_t(a)].empty() || g.n[a] < 2) continue;
		closed[std::size_t(a)].assign(g.Faces(a), 0);
		for (const auto& f : faces[std::size_t(a)]) closed[std::size_t(a)][f.first] = f.second;
	}
	for (int a = 0; a < 3; ++a) {
		if (closed[std::size_t(a)].empty()) continue;
		const auto d = g.FaceDims(a);
		std::vector<std::size_t>& list = cells[std::size_t(a)];
		for (const auto& fe : faces[std::size_t(a)]) {
			const std::size_t f = fe.first;
			int idx[3] = {int(f % std::size_t(d[0])), int((f/std::size_t(d[0])) % std::size_t(d[1])), int(f/(std::size_t(d[0])*std::size_t(d[1])))};
			const int fa = idx[a];   // the face between cells fa - 1 and fa
			for (int t = fa - 3; t <= fa + 2; ++t) {
				if (t < 0 || t >= g.n[a]) continue;
				idx[a] = t;
				list.push_back(g.C(idx[0], idx[1], idx[2]));
			}
		}
		std::sort(list.begin(), list.end());
		list.erase(std::unique(list.begin(), list.end()), list.end());
		std::vector<Sample>& out = samples[std::size_t(a)];
		out.resize(7*list.size());
		const std::vector<std::uint8_t>& cl = closed[std::size_t(a)];
		for (std::size_t e = 0; e < list.size(); ++e) {
			const std::size_t c = list[e];
			const int idx[3] = {int(c % std::size_t(g.n[0])), int((c/std::size_t(g.n[0])) % std::size_t(g.n[1])),
				int(c/(std::size_t(g.n[0])*std::size_t(g.n[1])))};
			auto cellAt = [&](int t) { int q[3] = {idx[0], idx[1], idx[2]}; q[a] = t; return g.C(q[0], q[1], q[2]); };
			auto faceKind = [&](int t0, int t1) { int q[3] = {idx[0], idx[1], idx[2]}; q[a] = std::max(t0, t1); return cl[g.F(a, q[0], q[1], q[2])]; };
			std::int32_t own = 0;   // m7l: the stencil cell's side
			if (!second.Empty()) { const std::ptrdiff_t k = second.Slot(c); if (k >= 0) own = second.side[std::size_t(k)]; }
			for (int m = 0; m < 7; ++m) {
				const int o = m - 3;
				Sample& S = out[7*e + std::size_t(m)];
				int t = idx[a];
				S.i1 = S.i2 = c; S.s = 0;
				if (o == 0) continue;
				const int dir = o > 0 ? 1 : -1;
				bool done = false;
				std::ptrdiff_t across = -1;   // m7l: past the closed face, the slot of the last cell reached
				for (int step = 0; step < std::abs(o) && !done; ++step) {
					const int nt = t + dir;
					if (across >= 0) {
						// m7l: on the other side, its cells' second values until the domain's edge, another
						// closed face or a cell without one (then the last one reached: constant).
						const std::ptrdiff_t k = nt < 0 || nt >= g.n[a] || faceKind(t, nt) != 0 ? -1 : secondSlot(cellAt(nt), own);
						if (k < 0) done = true;
						else { across = k; t = nt; }
						continue;
					}
					if (nt < 0 || nt >= g.n[a]) {
						// Beyond the domain: the level set's linear extension from the edge (constant when
						// the edge's inner neighbour lies across a closed face).
						const int inner = t - dir;
						S.i1 = cellAt(t);
						S.outside = true;
						if (inner >= 0 && inner < g.n[a] && faceKind(inner, t) != 1) { S.i2 = cellAt(inner); S.s = double(std::abs(idx[a] + o - t)); }
						else S.i2 = S.i1;
						done = true;
					} else if (faceKind(t, nt) != 0) {
						const std::ptrdiff_t k = secondSlot(cellAt(nt), own);
						if (k >= 0) { across = k; t = nt; }
						else { S.i1 = S.i2 = cellAt(t); done = true; }
					}
					else t = nt;
				}
				if (across >= 0) { S.i1 = S.i2 = std::size_t(across); S.s = 0; S.outside = false; S.second = true; reads = true; }
				else if (!done) S.i1 = S.i2 = cellAt(t);
			}
		}
	}
}

// Computes row-wise WENO5 one-sided derivatives (D^-, D^+) along `axis` with linear or
// constant ghost extension and optional barrier-stencil overrides near closed faces.
void OneSidedDerivatives(const std::array<int,3>& d, double h, const std::vector<double>& f, int axis,
	const std::array<Extension,3>& ext, Pool* pool,
	const std::function<void(std::size_t row, const double* dm, const double* dp)>& emit,
	const LevelSetBarrier* barrier, const std::vector<double>* second, const std::vector<std::int32_t>* spans)
{
	const int n0 = d[0];
	const double inv = 1/h;
	const int na = d[axis];
	const bool linear = ext[axis] == Extension::Linear && na > 1;
	const bool patched = barrier && !barrier->cells[std::size_t(axis)].empty();
	std::vector<double> own;   // m7l: the second values, when the caller did not evaluate them
	if (patched && barrier->ReadsSecond() && !second) { barrier->second.Evaluate(f, own, pool); second = &own; }
	ForRows(pool, Rows(d), RowGrain(n0), [&](std::size_t r0, std::size_t r1) {
		std::vector<double> line(axis == 0 ? std::size_t(n0) + 6 : 0), ghost(axis == 0 ? 0 : 7*std::size_t(n0));
		std::vector<double> dm(static_cast<std::size_t>(n0)), dp(static_cast<std::size_t>(n0));
		const double* P[7];
		for (std::size_t r = r0; r < r1; ++r) {
			const int lo = spans ? (*spans)[2*r] : 0, hi = spans ? (*spans)[2*r + 1] : n0;
			if (lo >= hi) continue;
			const std::size_t base = std::size_t(n0)*r;
			const double* row = &f[base];
			if (axis == 0) {
				for (int i = 0; i < n0; ++i) line[std::size_t(i) + 3] = row[i];
				for (int s = 1; s <= 3; ++s) {
					line[std::size_t(3 - s)] = linear ? row[0] + s*(row[0] - row[1]) : row[0];
					line[std::size_t(n0 + 2 + s)] = linear ? row[n0 - 1] + s*(row[n0 - 1] - row[n0 - 2]) : row[n0 - 1];
				}
				for (int m = 0; m < 7; ++m) P[m] = line.data() + m;
			} else {
				const int j = int(r % std::size_t(d[1])), k = int(r/std::size_t(d[1]));
				const int t = axis == 1 ? j : k;
				const std::ptrdiff_t stride = axis == 1 ? std::ptrdiff_t(n0) : std::ptrdiff_t(n0)*std::ptrdiff_t(d[1]);
				for (int m = 0; m < 7; ++m) {
					const int o = m - 3, tt = t + o;
					if (tt >= 0 && tt < na) { P[m] = row + o*stride; continue; }
					double* gr = &ghost[std::size_t(m)*std::size_t(n0)];
					const int edge = tt < 0 ? 0 : na - 1;
					const double* fe = row + (edge - t)*stride;
					if (!linear) for (int i = 0; i < n0; ++i) gr[i] = fe[i];
					else {
						const double* fi = row + ((tt < 0 ? 1 : na - 2) - t)*stride;
						const double s = tt < 0 ? -tt : tt - (na - 1);
						for (int i = 0; i < n0; ++i) gr[i] = fe[i] + s*(fe[i] - fi[i]);
					}
					P[m] = gr;
				}
			}
			for (int i = lo; i < hi; ++i) {
				const double q0 = (P[1][i] - P[0][i])*inv, q1 = (P[2][i] - P[1][i])*inv, q2 = (P[3][i] - P[2][i])*inv;
				const double q3 = (P[4][i] - P[3][i])*inv, q4 = (P[5][i] - P[4][i])*inv, q5 = (P[6][i] - P[5][i])*inv;
				dm[std::size_t(i)] = Weno5(q0, q1, q2, q3, q4);
				dp[std::size_t(i)] = Weno5(q5, q4, q3, q2, q1);
			}
			if (patched) {
				// m7f: the cells whose stencil reaches past a closed face, with their sided samples.
				const std::vector<std::size_t>& cl = barrier->cells[std::size_t(axis)];
				for (auto it = std::lower_bound(cl.begin(), cl.end(), base); it != cl.end() && *it < base + std::size_t(n0); ++it) {
					const LevelSetBarrier::Sample* S = &barrier->samples[std::size_t(axis)][7*std::size_t(it - cl.begin())];
					double v[7];
					for (int m = 0; m < 7; ++m)
						v[m] = S[m].second ? (*second)[S[m].i1] : !linear && S[m].outside ? f[S[m].i1] : f[S[m].i1] + S[m].s*(f[S[m].i1] - f[S[m].i2]);
					const double q0 = (v[1] - v[0])*inv, q1 = (v[2] - v[1])*inv, q2 = (v[3] - v[2])*inv;
					const double q3 = (v[4] - v[3])*inv, q4 = (v[5] - v[4])*inv, q5 = (v[6] - v[5])*inv;
					const std::size_t i = *it - base;
					dm[i] = Weno5(q0, q1, q2, q3, q4);
					dp[i] = Weno5(q5, q4, q3, q2, q1);
				}
			}
			emit(base, dm.data(), dp.data());
		}
	});
}

// Assembles upwind advection RHS (-u . grad phi) using D^- for v > 0 and D^+ for v <= 0.
void UpwindAdvectionRhs(const std::array<int,3>& d, double h, const std::vector<double>& f,
	const std::array<const std::vector<double>*,3>& c, const std::array<Extension,3>& ext,
	std::vector<double>& rhs, Pool* pool, const LevelSetBarrier* barrier, const std::vector<std::int32_t>* spans)
{
	rhs.assign(f.size(), 0.0);
	const int n0 = d[0];
	std::vector<double> second;   // m7l: evaluated once for the three axes
	if (barrier && barrier->ReadsSecond()) barrier->second.Evaluate(f, second, pool);
	for (int axis = 0; axis < 3; ++axis) {
		if (d[axis] == 1) continue;   // thin axis: no variation
		const std::vector<double>& s = *c[axis];
		OneSidedDerivatives(d, h, f, axis, ext, pool, [&](std::size_t base, const double* dm, const double* dp) {
			const std::size_t r = base/std::size_t(n0);
			const int lo = spans ? (*spans)[2*r] : 0, hi = spans ? (*spans)[2*r + 1] : n0;
			for (int i = lo; i < hi; ++i) {
				const double v = s[base + std::size_t(i)];
				rhs[base + std::size_t(i)] -= v*(v > 0 ? dm[i] : dp[i]);
			}
		}, barrier, barrier && barrier->ReadsSecond() ? &second : nullptr, spans);
	}
}

// Advances phi over dt with 3-stage SSP/TVD Runge-Kutta (Shu-Osher) over WENO5 upwinding.
void AdvectLevelSet(const Grid& g, std::vector<double>& phi, const CellVelocityAt& velocity, double t, double dt, Pool* pool,
	const LevelSetBarrier* barrier, Scratch* scratch)
{
	if (barrier && barrier->Empty()) barrier = nullptr;
	const std::array<Extension,3> ext{{Extension::Linear, Extension::Linear, Extension::Linear}};
	const std::size_t n = phi.size();
	ScratchFaces<double> velocityArrays(scratch, ScratchRoom(), std::array<std::size_t,3>{{n, n, n}});   // sized by the caller
	std::array<std::vector<double>,3>& c = velocityArrays.f;
	ScratchArray<double> rhsArray(scratch, ScratchRoom(), n), p1Array(scratch, n), p2Array(scratch, n);
	std::vector<double>& rhs = rhsArray.v;
	std::vector<double>& p1 = p1Array.v;
	std::vector<double>& p2 = p2Array.v;
	const std::array<const std::vector<double>*,3> cp{{&c[0], &c[1], &c[2]}};
	velocity(t, c);
	UpwindAdvectionRhs(g.n, g.h, phi, cp, ext, rhs, pool, barrier);
	ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) { for (std::size_t i = a; i < b; ++i) p1[i] = phi[i] + dt*rhs[i]; });
	velocity(t + dt, c);
	UpwindAdvectionRhs(g.n, g.h, p1, cp, ext, rhs, pool, barrier);
	ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) {
		for (std::size_t i = a; i < b; ++i) p2[i] = 0.75*phi[i] + 0.25*(p1[i] + dt*rhs[i]);
	});
	velocity(t + 0.5*dt, c);
	UpwindAdvectionRhs(g.n, g.h, p2, cp, ext, rhs, pool, barrier);
	ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) {
		for (std::size_t i = a; i < b; ++i) phi[i] = phi[i]/3 + 2.0/3.0*(p2[i] + dt*rhs[i]);
	});
}

// ------------------------------------------------------------------ reinitialization & geometry

// Restores |grad phi| = 1 via TVD-RK3 pseudo-time integration of the Godunov upwind Eikonal
// PDE; supports Sussman, Russo-Smereka, Min-Gibou subcell crossing fixes, and frozen cells.
void Reinitialize(const Grid& g, std::vector<double>& phi, ReinitScheme scheme, int iterations, double cfl, Pool* pool,
	const LevelSetBarrier* barrier, Extension wall, Scratch* scratch)
{
	if (barrier && barrier->Empty()) barrier = nullptr;
	if (scheme == ReinitScheme::None || iterations <= 0) return;
	const std::size_t n = phi.size();
	const ScratchArray<double> phi0Array(scratch, phi);
	const std::vector<double>& phi0 = phi0Array.v;
	const double h = g.h;
	ScratchArray<double> sgnArray(scratch, n), dtauArray(scratch, n, cfl*h);
	std::vector<double>& sgn = sgnArray.v;
	std::vector<double>& dtau = dtauArray.v;
	// Cells with a sign change to a face neighbour: their index into `nearData`.
	struct Near {
		double dist = 0;        // Russo-Smereka distance estimate
		double dm[3], dp[3];    // Subcell: distance to the crossing on the minus / plus side (0: none)
	};
	ScratchArray<std::int32_t> nearIdArray(scratch, n, -1);
	std::vector<std::int32_t>& nearId = nearIdArray.v;
	std::vector<Near> nearData;
	for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
		const std::size_t c = g.C(i, j, k);
		const double p = phi0[c];
		sgn[c] = p/std::sqrt(p*p + h*h);
		if (scheme == ReinitScheme::Sussman) continue;
		const int idx[3] = {i, j, k};
		Near d;
		bool crossing = false;
		double grad2 = 0, central2 = 0, closest = h;
		for (int a = 0; a < 3; ++a) {
			d.dm[a] = d.dp[a] = 0;
			if (g.n[a] == 1) continue;
			double fm = 0, fp = 0;
			// m7f: a neighbour across a closed face is absent.
			const bool hm = barrier ? barrier->Reach(g, idx, a, -1) != idx[a] : idx[a] > 0;
			const bool hp = barrier ? barrier->Reach(g, idx, a, 1) != idx[a] : idx[a] < g.n[a] - 1;
			if (hm) { int q[3] = {i, j, k}; --q[a]; fm = phi0[g.C(q[0], q[1], q[2])]; }
			if (hp) { int q[3] = {i, j, k}; ++q[a]; fp = phi0[g.C(q[0], q[1], q[2])]; }
			const bool cm = hm && (fm < 0) != (p < 0), cp = hp && (fp < 0) != (p < 0);
			crossing = crossing || cm || cp;
			// Crossings of the quadratic ENO interpolant (Min and Gibou 2007): the
			// second difference of smaller magnitude of the two stencils that
			// contain the cell pair; kept at least 1e-3 h from the centre.
			auto at = [&](int o) {
				int q[3] = {i, j, k};
				q[a] = barrier ? barrier->Reach(g, idx, a, o) : std::max(0, std::min(g.n[a] - 1, idx[a] + o));
				return phi0[g.C(q[0], q[1], q[2])];
			};
			auto crossingTo = [&](int dir) {
				const double f0 = p, f1 = at(dir);
				const double d2a = at(-dir) - 2*f0 + f1, d2b = f0 - 2*f1 + at(2*dir);
				const double c2 = 0.5*((d2a*d2b <= 0) ? 0.0 : (std::fabs(d2a) < std::fabs(d2b) ? d2a : d2b));
				double t = f0/(f0 - f1);   // linear root, s in [0, 1]
				if (std::fabs(c2) > 1e-14*(std::fabs(f0) + std::fabs(f1))) {
					// f(s) = f0 + (f1 - f0 - c2) s + c2 s^2 on s in [0, 1] (s = distance / h).
					const double b = f1 - f0 - c2, disc = b*b - 4*c2*f0;
					if (disc >= 0) {
						const double sq = std::sqrt(disc);
						const double r1 = (-b - sq)/(2*c2), r2 = (-b + sq)/(2*c2);
						if (r1 >= 0 && r1 <= 1) t = r1;
						else if (r2 >= 0 && r2 <= 1) t = r2;
					}
				}
				return std::max(1e-3*h, h*t);
			};
			if (cm) { d.dm[a] = crossingTo(-1); closest = std::min(closest, d.dm[a]); }
			if (cp) { d.dp[a] = crossingTo(+1); closest = std::min(closest, d.dp[a]); }
			// Russo and Smereka: the largest of the one-sided and central differences;
			// the central (one-sided at a wall) difference for RussoSmerekaCentral.
			double slope = 1e-12;
			if (hm) slope = std::max(slope, std::fabs(p - fm)/h);
			if (hp) slope = std::max(slope, std::fabs(fp - p)/h);
			if (hm && hp) slope = std::max(slope, std::fabs(fp - fm)/(2*h));
			grad2 += slope*slope;
			const double central = hm && hp ? (fp - fm)/(2*h) : hm ? (p - fm)/h : hp ? (fp - p)/h : 0.0;
			central2 += central*central;
		}
		if (!crossing) continue;
		// The central estimate unless it collapses (a kink or an extremum across
		// the cell): then Russo and Smereka's maximum.
		d.dist = scheme == ReinitScheme::RussoSmerekaCentral && central2 >= 0.25*grad2 ? p/std::sqrt(central2) : p/std::sqrt(grad2);
		nearId[c] = std::int32_t(nearData.size());
		nearData.push_back(d);
		// Subcell: the interface is a boundary at distance `closest`; the local
		// pseudo-time step keeps the update stable (dtau / d <= 1/2).
		if (scheme == ReinitScheme::Subcell) dtau[c] = std::min(cfl*h, 0.5*closest);
		// Frozen: the interface cells keep their values (the zero contour cannot move).
		if (scheme == ReinitScheme::Frozen) dtau[c] = 0;
	}
	const std::array<Extension,3> ext{{wall, wall, wall}};
	ScratchArray<double> g2Array(scratch, n), rhsArray(scratch, n), p1Array(scratch, n), p2Array(scratch, n);
	std::vector<double>& g2 = g2Array.v;
	std::vector<double>& rhs = rhsArray.v;
	std::vector<double>& p1 = p1Array.v;
	std::vector<double>& p2 = p2Array.v;
	std::vector<double> second;
	const bool subcell = scheme == ReinitScheme::Subcell, frozen = scheme == ReinitScheme::RussoSmereka || scheme == ReinitScheme::RussoSmerekaCentral;
	const bool reads = barrier && barrier->ReadsSecond();
	auto L = [&](const std::vector<double>& f) {
		std::fill(g2.begin(), g2.end(), 0.0);
		const int n0 = g.n[0];
		if (reads) barrier->second.Evaluate(f, second, pool);   // m7l: the stage's second values
		for (int axis = 0; axis < 3; ++axis) {
			if (g.n[axis] == 1) continue;
			OneSidedDerivatives(g.n, h, f, axis, ext, pool, [&](std::size_t base, const double* dm, const double* dp) {
				for (int i = 0; i < n0; ++i) {
					const std::size_t c = base + std::size_t(i);
					double a = dm[i], b = dp[i];
					if (subcell && nearId[c] >= 0) {
						// One-sided differences to the interface (phi = 0 there).
						const Near& d = nearData[std::size_t(nearId[c])];
						if (d.dm[axis] > 0) a = f[c]/d.dm[axis];
						if (d.dp[axis] > 0) b = -f[c]/d.dp[axis];
					}
					g2[c] += sgn[c] > 0 ? std::max(Sq(std::max(a, 0.0)), Sq(std::min(b, 0.0)))
						: std::max(Sq(std::min(a, 0.0)), Sq(std::max(b, 0.0)));
				}
			}, barrier, reads ? &second : nullptr);
		}
		ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) {
			for (std::size_t c = a; c < b; ++c) {
				if (frozen && nearId[c] >= 0)
					rhs[c] = -((phi0[c] < 0 ? -std::fabs(f[c]) : std::fabs(f[c])) - nearData[std::size_t(nearId[c])].dist)/h;
				else rhs[c] = -sgn[c]*(std::sqrt(g2[c]) - 1);
			}
		});
	};
	for (int it = 0; it < iterations; ++it) {
		L(phi);
		ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) { for (std::size_t c = a; c < b; ++c) p1[c] = phi[c] + dtau[c]*rhs[c]; });
		L(p1);
		ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) {
			for (std::size_t c = a; c < b; ++c) p2[c] = 0.75*phi[c] + 0.25*(p1[c] + dtau[c]*rhs[c]);
		});
		L(p2);
		ForRows(pool, n, 4096, [&](std::size_t a, std::size_t b) {
			for (std::size_t c = a; c < b; ++c) phi[c] = phi[c]/3 + 2.0/3.0*(p2[c] + dtau[c]*rhs[c]);
		});
	}
}

// Maximum ||grad phi| - 1| inside the narrow band |phi| < band*h (reinitialization trigger).
double GradientDeviation(const Grid& g, const std::vector<double>& phi, double band, Pool* pool, const LevelSetBarrier* barrier)
{
	if (barrier && barrier->Empty()) barrier = nullptr;
	const std::size_t rows = Rows(g.n);
	return MaxRows(pool, rows, RowGrain(g.n[0]), [&](std::size_t r0, std::size_t r1) {
		double m = 0;
		for (std::size_t r = r0; r < r1; ++r) {
			const int j = int(r % std::size_t(g.n[1])), k = int(r/std::size_t(g.n[1]));
			for (int i = 0; i < g.n[0]; ++i)
				if (std::fabs(phi[g.C(i, j, k)]) < band*g.h) m = std::max(m, std::fabs(GradientNorm(g, phi, i, j, k, barrier) - 1));
		}
		return m;
	});
}

// Liquid volume via smoothed Heaviside integral (eps = 1.5 h), weighted by open cell fractions.
double LiquidVolume(const Grid& g, const std::vector<double>& phi, const std::vector<double>* open, Pool* pool)
{
	const double eps = 1.5*g.h, cell = g.h*g.h*g.h;
	return cell*SumRows(pool, phi.size(), 4096, [&](std::size_t a, std::size_t b) {
		double s = 0;
		for (std::size_t c = a; c < b; ++c) s += (1 - Heaviside(phi[c], eps))*(open ? (*open)[c] : 1.0);
		return s;
	});
}

// Free-surface area via smoothed delta(phi) * |grad phi| integral over non-excluded open cells.
double InterfaceArea(const Grid& g, const std::vector<double>& phi, const std::vector<double>* open, Pool* pool,
	const std::vector<std::uint8_t>* exclude, const LevelSetBarrier* barrier)
{
	if (barrier && barrier->Empty()) barrier = nullptr;
	const double eps = 1.5*g.h, cell = g.h*g.h*g.h;
	const std::size_t rows = Rows(g.n);
	return cell*SumRows(pool, rows, RowGrain(g.n[0]), [&](std::size_t r0, std::size_t r1) {
		double s = 0;
		for (std::size_t r = r0; r < r1; ++r) {
			const int j = int(r % std::size_t(g.n[1])), k = int(r/std::size_t(g.n[1]));
			for (int i = 0; i < g.n[0]; ++i) {
				const std::size_t c = g.C(i, j, k);
				if (exclude && (*exclude)[c]) continue;
				const double d = Delta(phi[c], eps);
				if (d == 0) continue;
				s += d*GradientNorm(g, phi, i, j, k, barrier)*(open ? (*open)[c] : 1.0);
			}
		}
		return s;
	});
}

// Global uniform level-set shift (V - target) / A to restore liquid volume conservation.
double CorrectVolume(const Grid& g, std::vector<double>& phi, double target, const std::vector<double>* open, Pool* pool)
{
	const double v = LiquidVolume(g, phi, open, pool), area = InterfaceArea(g, phi, open, pool);
	if (!(area > 0)) return 0;
	const double shift = (v - target)/area;
	ForRows(pool, phi.size(), 4096, [&](std::size_t a, std::size_t b) { for (std::size_t c = a; c < b; ++c) phi[c] += shift; });
	return shift;
}

// Mean curvature div(grad phi / |grad phi|) by central differences, clamped to (dims - 1) / h.
void Curvature(const Grid& g, const std::vector<double>& phi, std::vector<double>& kappa, Pool* pool)
{
	const auto& n = g.n;
	kappa.assign(g.Cells(), 0.0);
	int dims = 0;
	for (int a = 0; a < 3; ++a) dims += n[a] > 1;
	const double limit = double(std::max(1, dims - 1))/g.h;
	const double h = g.h, ih2 = 1/(h*h);
	ForRows(pool, Rows(n), RowGrain(n[0]), [&](std::size_t r0, std::size_t r1) {
		for (std::size_t r = r0; r < r1; ++r) {
			const int j = int(r % std::size_t(n[1])), k = int(r/std::size_t(n[1]));
			for (int i = 0; i < n[0]; ++i) {
				// phi at offsets (-1, 0, +1) along each axis with clamped (mirrored) indices.
				auto at = [&](int di, int dj, int dk) {
					const int q[3] = {std::min(std::max(i + di, 0), n[0] - 1), std::min(std::max(j + dj, 0), n[1] - 1),
						std::min(std::max(k + dk, 0), n[2] - 1)};
					return phi[g.C(q[0], q[1], q[2])];
				};
				const double c = phi[g.C(i, j, k)];
				double d1[3], d2[3], dm[3];   // first, second, mixed (xy, xz, yz)
				const int e[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
				for (int a = 0; a < 3; ++a) {
					if (n[a] == 1) { d1[a] = d2[a] = 0; continue; }
					const double p = at(e[a][0], e[a][1], e[a][2]), m = at(-e[a][0], -e[a][1], -e[a][2]);
					d1[a] = (p - m)/(2*h);
					d2[a] = (p - 2*c + m)*ih2;
				}
				const int pairs[3][2] = {{0, 1}, {0, 2}, {1, 2}};
				for (int q = 0; q < 3; ++q) {
					const int a = pairs[q][0], b = pairs[q][1];
					if (n[a] == 1 || n[b] == 1) { dm[q] = 0; continue; }
					int pp[3] = {0, 0, 0}, pm[3] = {0, 0, 0}, mp[3] = {0, 0, 0}, mm[3] = {0, 0, 0};
					pp[a] = 1; pp[b] = 1; pm[a] = 1; pm[b] = -1; mp[a] = -1; mp[b] = 1; mm[a] = -1; mm[b] = -1;
					dm[q] = (at(pp[0], pp[1], pp[2]) - at(pm[0], pm[1], pm[2]) - at(mp[0], mp[1], mp[2]) + at(mm[0], mm[1], mm[2]))*0.25*ih2;
				}
				const double gx = d1[0], gy = d1[1], gz = d1[2];
				const double g2 = gx*gx + gy*gy + gz*gz;
				const double gn = std::sqrt(g2);
				if (!(gn >= 1e-6)) continue;
				const double num = gx*gx*(d2[1] + d2[2]) + gy*gy*(d2[0] + d2[2]) + gz*gz*(d2[0] + d2[1])
					- 2*gx*gy*dm[0] - 2*gx*gz*dm[1] - 2*gy*gz*dm[2];
				const double kv = num/(g2*gn);
				kappa[g.C(i, j, k)] = std::min(limit, std::max(-limit, kv));
			}
		}
	});
}

// ------------------------------------------------------------------ marker particles

// Deterministically seeds signed marker particles in [rmin*h, band*h] via damped normal projection.
void MarkerParticles::SeedCells(const Grid& g, const std::vector<double>& phi, const std::vector<std::size_t>& cells,
	const std::vector<int>& counts, std::uint64_t step, std::vector<Particle>& out) const
{
	const double h = g.h, bmin = options_.rmin*h, bmax = options_.band*h;
	for (std::size_t q = 0; q < cells.size(); ++q) {
		const std::size_t c = cells[q];
		const int i = int(c % std::size_t(g.n[0])), j = int((c/std::size_t(g.n[0])) % std::size_t(g.n[1]));
		const int k = int(c/(std::size_t(g.n[0])*std::size_t(g.n[1])));
		for (int m = 0; m < counts[q]; ++m) {
			std::uint64_t state = Mix(Mix(std::uint64_t(c)) ^ Mix(step*0x51ed27ull + std::uint64_t(m)));
			V3 x = g.Node(i, j, k);
			for (int a = 0; a < 3; ++a) x[a] += (g.n[a] == 1 ? 0.5 : Uniform(state))*h;
			const double sign = SampleCells(g, phi, x) < 0 ? -1.0 : 1.0;
			const double goal = sign*(bmin + Uniform(state)*(bmax - bmin));
			bool ok = false;
			double lambda = 1;
			for (int it = 0; it < 15; ++it) {
				const double f = SampleCells(g, phi, x);
				if (sign*f >= bmin && sign*f <= bmax && InDomain(g, x)) { ok = true; break; }
				V3 n = Gradient(g, phi, x);
				const double len = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
				if (!(len > 0)) break;
				for (int a = 0; a < 3; ++a) x[a] += lambda*(goal - f)*n[a]/len;
				lambda *= 0.8;
			}
			if (!ok) continue;
			const double f = SampleCells(g, phi, x);
			Particle p;
			p.x = x;
			p.sign = sign;
			p.radius = std::min(std::max(sign*f, options_.rmin*h), options_.rmax*h);
			p.id = 0;
			out.push_back(p);
		}
	}
}

void MarkerParticles::Seed(const Grid& g, const std::vector<double>& phi, const ParticleOptions& options, std::uint64_t step, Pool* pool)
{
	(void)pool;
	options_ = options;
	particles_.clear();
	nextId_ = 1;
	std::vector<std::size_t> cells;
	for (std::size_t c = 0; c < phi.size(); ++c) if (std::fabs(phi[c]) < options.band*g.h) cells.push_back(c);
	std::vector<int> counts(cells.size(), options.perCell);
	std::vector<Particle> seeded;
	SeedCells(g, phi, cells, counts, step, seeded);
	for (auto& p : seeded) { p.id = nextId_++; particles_.push_back(p); }
}

// Advects marker particles over dt using 3-stage TVD-RK3 with trilinear MAC velocity sampling.
void MarkerParticles::Advect(const Grid& g, const std::function<const MacField&(double)>& velocityAt, double t, double dt, Pool* pool,
	Scratch* scratch, std::vector<V3>* start)
{
	const std::size_t n = particles_.size();
	// One array for the stages: the second stage's positions overwrite the first's in place (each
	// particle's from its own).  With `start` it is the caller's, and each particle's start position
	// replaces its second-stage position once the last stage has read that.
	ScratchArray<V3> stageArray(scratch, start ? 0 : n);
	if (start) start->resize(n);
	std::vector<V3>& x1 = start ? *start : stageArray.v;
	std::vector<V3>& x2 = x1;
	{
		const MacField& u = velocityAt(t);
		ForRows(pool, n, 1024, [&](std::size_t a, std::size_t b) {
			for (std::size_t p = a; p < b; ++p) {
				const V3 v = SampleVelocity(g, u, particles_[p].x);
				for (int d = 0; d < 3; ++d) x1[p][d] = particles_[p].x[d] + dt*v[d];
			}
		});
	}
	{
		const MacField& u = velocityAt(t + dt);
		ForRows(pool, n, 1024, [&](std::size_t a, std::size_t b) {
			for (std::size_t p = a; p < b; ++p) {
				const V3 v = SampleVelocity(g, u, x1[p]);
				for (int d = 0; d < 3; ++d) x2[p][d] = 0.75*particles_[p].x[d] + 0.25*(x1[p][d] + dt*v[d]);
			}
		});
	}
	{
		const MacField& u = velocityAt(t + 0.5*dt);
		ForRows(pool, n, 1024, [&](std::size_t a, std::size_t b) {
			for (std::size_t p = a; p < b; ++p) {
				const V3 v = SampleVelocity(g, u, x2[p]);
				const V3 x0 = particles_[p].x;
				for (int d = 0; d < 3; ++d) particles_[p].x[d] = x0[d]/3 + 2.0/3.0*(x2[p][d] + dt*v[d]);
				if (start) x2[p] = x0;
			}
		});
	}
}

// Enright particle-level-set error correction: escaped particles splat sphere SDFs into
// separate plus/minus buffers and each touched cell keeps the smaller-magnitude value.
std::size_t MarkerParticles::Correct(const Grid& g, std::vector<double>& phi, Pool* pool, Scratch* scratch) const
{
	const std::size_t n = particles_.size();
	ScratchArray<std::uint8_t> escapedArray(scratch, n, 0);
	std::vector<std::uint8_t>& escaped = escapedArray.v;
	ForRows(pool, n, 1024, [&](std::size_t a, std::size_t b) {
		for (std::size_t p = a; p < b; ++p) {
			const Particle& q = particles_[p];
			escaped[p] = q.sign*SampleCells(g, phi, q.x) < -q.radius;
		}
	});
	ScratchArray<double> plusArray(scratch, ScratchRoom(), phi.size()), minusArray(scratch, ScratchRoom(), phi.size());
	std::vector<double>& plus = plusArray.v;
	std::vector<double>& minus = minusArray.v;
	std::vector<std::size_t> touched;
	std::size_t count = 0;
	for (std::size_t p = 0; p < n; ++p) {
		if (!escaped[p]) continue;
		if (count == 0) { plus.assign(phi.begin(), phi.end()); minus.assign(phi.begin(), phi.end()); }
		++count;
		const Particle& q = particles_[p];
		int i0[3];
		for (int a = 0; a < 3; ++a) {
			const double s = (q.x[a] - g.origin[a])/g.h - 0.5;
			i0[a] = std::max(0, std::min(g.n[a] - 1, static_cast<int>(std::floor(s))));
		}
		for (int m = 0; m < 8; ++m) {
			int c3[3] = {i0[0] + (m & 1), i0[1] + ((m >> 1) & 1), i0[2] + ((m >> 2) & 1)};
			bool inside = true;
			for (int a = 0; a < 3; ++a) if (c3[a] >= g.n[a]) inside = false;
			if (!inside) continue;
			const V3 xc = g.CellCentre(c3[0], c3[1], c3[2]);
			const double d = std::sqrt(Sq(xc[0] - q.x[0]) + Sq(xc[1] - q.x[1]) + Sq(xc[2] - q.x[2]));
			const double phip = q.sign*(q.radius - d);
			const std::size_t c = g.C(c3[0], c3[1], c3[2]);
			if (q.sign > 0) { if (phip > plus[c]) plus[c] = phip; }
			else if (phip < minus[c]) minus[c] = phip;
			touched.push_back(c);
		}
	}
	for (std::size_t c : touched) phi[c] = std::fabs(plus[c]) <= std::fabs(minus[c]) ? plus[c] : minus[c];
	return count;
}

// Updates particle radii to |phi(x)| clamped to [rmin*h, rmax*h] and culls escaped/outside particles.
void MarkerParticles::AdjustRadii(const Grid& g, const std::vector<double>& phi, Pool* pool, Scratch* scratch)
{
	const std::size_t n = particles_.size();
	ScratchArray<std::uint8_t> keepArray(scratch, n, 1);
	std::vector<std::uint8_t>& keep = keepArray.v;
	const double rmin = options_.rmin*g.h, rmax = options_.rmax*g.h;
	ForRows(pool, n, 1024, [&](std::size_t a, std::size_t b) {
		for (std::size_t p = a; p < b; ++p) {
			Particle& q = particles_[p];
			if (!InDomain(g, q.x)) { keep[p] = 0; continue; }
			const double s = q.sign*SampleCells(g, phi, q.x);
			if (s < -1.5*q.radius) { keep[p] = 0; continue; }
			q.radius = std::min(std::max(s, rmin), rmax);
		}
	});
	std::size_t w = 0;
	for (std::size_t p = 0; p < n; ++p) if (keep[p]) particles_[w++] = particles_[p];
	particles_.resize(w);
}

// Prunes far-band particles and replenishes narrow-band cells with fewer than perCell / 2 particles.
void MarkerParticles::Reseed(const Grid& g, const std::vector<double>& phi, std::uint64_t step, Pool* pool, Scratch* scratch)
{
	(void)pool;
	const double band = options_.band*g.h;
	ScratchArray<std::int32_t> countArray(scratch, phi.size(), 0);
	std::vector<std::int32_t>& count = countArray.v;
	ScratchArray<std::uint8_t> keepArray(scratch, particles_.size(), 1);
	std::vector<std::uint8_t>& keep = keepArray.v;
	for (std::size_t p = 0; p < particles_.size(); ++p) {
		const Particle& q = particles_[p];
		int c3[3];
		for (int a = 0; a < 3; ++a)
			c3[a] = std::max(0, std::min(g.n[a] - 1, static_cast<int>(std::floor((q.x[a] - g.origin[a])/g.h))));
		const std::size_t c = g.C(c3[0], c3[1], c3[2]);
		const double f = SampleCells(g, phi, q.x);
		const bool escapedNow = q.sign*f < -q.radius;
		if (!escapedNow && std::fabs(phi[c]) > band + g.h) { keep[p] = 0; continue; }
		++count[c];
	}
	std::size_t w = 0;
	for (std::size_t p = 0; p < particles_.size(); ++p) if (keep[p]) particles_[w++] = particles_[p];
	particles_.resize(w);
	std::vector<std::size_t> cells;
	std::vector<int> add;
	for (std::size_t c = 0; c < phi.size(); ++c)
		if (std::fabs(phi[c]) < band && count[c] < options_.perCell/2) { cells.push_back(c); add.push_back(options_.perCell - count[c]); }
	std::vector<Particle> seeded;
	SeedCells(g, phi, cells, add, step, seeded);
	for (auto& p : seeded) { p.id = nextId_++; particles_.push_back(p); }
}

} } }
