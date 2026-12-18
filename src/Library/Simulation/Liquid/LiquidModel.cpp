//////////////////////////////////////////////////////////////////////
//
//  LiquidModel.cpp - see LiquidModel.h
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "LiquidModel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>

namespace RISE { namespace Simulation { namespace Liquid {

namespace {
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::uint32_t Bits(double x)
{
	const float f = static_cast<float>(x);
	std::uint32_t b;
	std::memcpy(&b, &f, 4);
	return b;
}

std::size_t Index(const std::array<int,3>& d, int i, int j, int k)
{
	return std::size_t(i) + std::size_t(d[0])*(std::size_t(j) + std::size_t(d[1])*std::size_t(k));
}

constexpr std::uint32_t None = std::numeric_limits<std::uint32_t>::max();

// m7j: the linearisation's own error in a corotated sheet's step ending at `end`: the elastic
// gradient at `end` with the rotations fitted there less the one with the held rotations is the
// force the held rotations left out; one more backward-Euler correction with the step's operator
// moves the vertices by dx = -dt^2 (S + F)^-1 (g_fit - g_held), and its largest edge strain
// (|(dx_b - dx_a) . e| / |e|^2, e = x_b - x_a, over the triangles' edges) is the strain the held
// rotations put into the step.  The rotations are restored, nothing else changes.
double LinearisationCorrection(SheetDynamics& d, const std::vector<std::uint32_t>& triangles, double dt, const std::vector<double>& end, Pool* pool)
{
	const std::size_t nv = d.Vertices();
	std::vector<double> held, fit, kept = d.elements.rotation;
	d.elements.Gradient(d.x0, end, held);
	d.elements.Rotate(d.x0, end, pool);
	d.elements.Gradient(d.x0, end, fit);
	d.elements.rotation.swap(kept);
	std::vector<double> r(3*nv), dv;
	for (std::size_t k = 0; k < r.size(); ++k) r[k] = -dt*(fit[k] - held[k]);
	d.Solve(r, dv);
	double worst = 0;
	for (std::size_t t = 0; t + 2 < triangles.size(); t += 3)
		for (int e = 0; e < 3; ++e) {
			const std::size_t a0 = triangles[t + std::size_t(e)], b0 = triangles[t + std::size_t((e + 1) % 3)];
			double len = 0, dd = 0;   // |e|^2 and (dx_b - dx_a) . e: the edge's stretch, not its turn
			for (int m = 0; m < 3; ++m) {
				const double e0 = end[3*b0 + std::size_t(m)] - end[3*a0 + std::size_t(m)];
				const double e1 = dt*(dv[3*b0 + std::size_t(m)] - dv[3*a0 + std::size_t(m)]);
				len += e0*e0;
				dd += e0*e1;
			}
			if (len > 0) worst = std::max(worst, std::fabs(dd)/len);
		}
	return worst;
}

// m7k: the band of the gap over which a coupled sheet's contact with a free surface fades (OpenUnwetted), cells.
constexpr double kContactBand = 0.25;

// m7l: a crossing's point (its lattice line at its coordinate).
V3 CrossingPoint(const Grid& g, const SheetCrossing& c)
{
	const auto d = g.FaceDims(c.axis);
	const int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])), int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
	V3 p;
	for (int a = 0; a < 3; ++a) p[std::size_t(a)] = a == c.axis ? c.s : g.origin[std::size_t(a)] + (idx[a] + 0.5)*g.h;
	return p;
}

// m7l: the trilinear weights of the cell-centred sample at x (LiquidGrid.cpp Trilinear's clamping), added
// to `out` (cell, weight) times `scale`: at most 8 entries at out + n (n advanced).  (An array, not a
// vector: these are built for every band cell of every sheet at every step; profiled, the allocations
// were most of LiquidModel::CloseSheetFaces.)
using Weight = std::pair<std::size_t, double>;
void TrilinearWeights(const Grid& g, const V3& x, double scale, Weight* out, int& n)
{
	int i0[3];
	double t[3];
	for (int a = 0; a < 3; ++a) {
		const double c = std::min(std::max((x[a] - g.origin[a])/g.h - 0.5, 0.0), double(g.n[a] - 1));
		int i = static_cast<int>(std::floor(c));
		if (i >= g.n[a] - 1) i = std::max(0, g.n[a] - 2);
		i0[a] = i;
		t[a] = g.n[a] == 1 ? 0.0 : c - i;
	}
	for (int m = 0; m < 8; ++m) {
		const int d[3] = {m & 1, (m >> 1) & 1, (m >> 2) & 1};
		double w = scale;
		int q[3];
		for (int a = 0; a < 3; ++a) { w *= d[a] ? t[a] : 1 - t[a]; q[a] = std::min(i0[a] + d[a], g.n[a] - 1); }
		if (w != 0) out[n++] = Weight(g.C(q[0], q[1], q[2]), w);
	}
}

// m7l: the recipe of a level set's value at the centre x of a cell, extended along a sheet's normal from
// the side `target` (+1 in front of the plane through p with unit normal n, -1 behind): the level set at
// x_o, `offset` beyond the plane on that side at the foot of x, continued linearly to x with its normal
// difference to x_o + h n_target (LevelSetBarrier::Second).  `side(cell)` gives a cell's side (0: none,
// 2: not beside the sheet); a recipe reading a cell of another side or of none is refused.  Appends the
// terms (merged by cell, in cell order); returns false (nothing appended) when refused.
template <class SideOf>
bool ExtensionRecipe(const Grid& g, const V3& x, const V3& p, const V3& n, int target, double offset, std::int32_t targetLabel,
	const SideOf& side, LevelSetBarrier::Second& out, double& reach)
{
	const double h = g.h;
	double d = 0;
	for (int a = 0; a < 3; ++a) d += (x[a] - p[a])*n[a];
	V3 xo, x1;
	for (int a = 0; a < 3; ++a) {
		xo[a] = x[a] - d*n[a] + target*offset*n[a];
		x1[a] = xo[a] + target*h*n[a];
	}
	reach = offset - target*d;   // |x - x_o| along the normal
	if (!(reach > 0)) return false;
	Weight w0[8], w1[16];
	int n0 = 0, n1 = 0;
	TrilinearWeights(g, xo, 1, w0, n0);
	TrilinearWeights(g, x1, 1/h, w1, n1);
	TrilinearWeights(g, xo, -1/h, w1, n1);
	for (int k = 0; k < n0; ++k) { const std::int32_t s = side(w0[k].first); if (s != 2 && s != targetLabel) return false; }
	for (int k = 0; k < n1; ++k) { const std::int32_t s = side(w1[k].first); if (s != 2 && s != targetLabel) return false; }
	// Merged by cell (each cell's sums in list order from zero, as a std::map of the pairs did), in cell order.
	std::size_t cell[24];
	double s0[24], s1[24];
	int m = 0;
	auto slot = [&](std::size_t c) {
		for (int k = 0; k < m; ++k) if (cell[k] == c) return k;
		cell[m] = c; s0[m] = 0.0; s1[m] = 0.0;
		return m++;
	};
	for (int k = 0; k < n0; ++k) s0[slot(w0[k].first)] += w0[k].second;
	for (int k = 0; k < n1; ++k) s1[slot(w1[k].first)] += w1[k].second;
	int order[24];
	for (int k = 0; k < m; ++k) {
		int j = k;
		for (; j > 0 && cell[order[j - 1]] > cell[k]; --j) order[j] = order[j - 1];
		order[j] = k;
	}
	for (int k = 0; k < m; ++k) {
		out.term.push_back(std::uint32_t(cell[order[k]]));
		out.w0.push_back(s0[order[k]]);
		out.w1.push_back(s1[order[k]]);
	}
	return true;
}

// Cube faces, corners counter-clockwise seen from outside (corner = x + 2y + 4z).
const int FaceCorners[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
} // namespace

// ------------------------------------------------------------------ marching cubes

void MarchingCubes(const std::array<int,3>& d, const std::vector<double>& values, const V3& origin, double h,
	IsoSurface& out, Pool* pool)
{
	out = IsoSurface();
	const std::size_t samples = std::size_t(d[0])*std::size_t(d[1])*std::size_t(d[2]);
	const std::size_t rows = std::size_t(d[1])*std::size_t(d[2]);
	const std::size_t grain = RowGrain(d[0]);
	const std::size_t strides[3] = {1, std::size_t(d[0]), std::size_t(d[0])*std::size_t(d[1])};
	auto neg = [&](std::size_t s) { return values[s] < 0; };
	// Pass 1: one vertex per crossing sample edge, numbered in (sample, axis) order.
	std::vector<std::uint32_t> vid(3*samples, None);
	const std::size_t chunks = Cloth::Chunks(rows, grain);
	std::vector<std::size_t> counts(chunks, 0);
	auto crossing = [&](int i, int j, int k, int a, std::size_t s) {
		const int idx[3] = {i, j, k};
		if (idx[a] + 1 >= d[a]) return false;
		return neg(s) != neg(s + strides[a]);
	};
	Cloth::ParallelFor(pool, chunks, [&](std::size_t c) {
		std::size_t n = 0;
		for (std::size_t r = c*grain; r < std::min(rows, (c + 1)*grain); ++r) {
			const int j = int(r % std::size_t(d[1])), k = int(r/std::size_t(d[1]));
			for (int i = 0; i < d[0]; ++i) {
				const std::size_t s = Index(d, i, j, k);
				for (int a = 0; a < 3; ++a) if (crossing(i, j, k, a, s)) ++n;
			}
		}
		counts[c] = n;
	});
	std::vector<std::size_t> first(chunks + 1, 0);
	for (std::size_t c = 0; c < chunks; ++c) first[c + 1] = first[c] + counts[c];
	const std::size_t vertices = first[chunks];
	out.positions.resize(3*vertices);
	out.edges.resize(vertices);
	out.t.resize(vertices);
	Cloth::ParallelFor(pool, chunks, [&](std::size_t c) {
		std::size_t v = first[c];
		for (std::size_t r = c*grain; r < std::min(rows, (c + 1)*grain); ++r) {
			const int j = int(r % std::size_t(d[1])), k = int(r/std::size_t(d[1]));
			for (int i = 0; i < d[0]; ++i) {
				const std::size_t s = Index(d, i, j, k);
				for (int a = 0; a < 3; ++a) {
					if (!crossing(i, j, k, a, s)) continue;
					const double va = values[s], vb = values[s + strides[a]];
					const double t = va/(va - vb);
					const int idx[3] = {i, j, k};
					for (int b = 0; b < 3; ++b) out.positions[3*v + std::size_t(b)] = origin[b] + h*(idx[b] + (b == a ? t : 0.0));
					out.edges[v] = 3*std::uint64_t(s) + std::uint64_t(a);
					out.t[v] = t;
					vid[3*s + std::size_t(a)] = std::uint32_t(v);
					++v;
				}
			}
		}
	});
	// Pass 2: triangles, cube by cube, per chunk of cube rows, joined in order.
	const std::array<int,3> cd{{std::max(0, d[0] - 1), std::max(0, d[1] - 1), std::max(0, d[2] - 1)}};
	const std::size_t cubeRows = std::size_t(cd[1])*std::size_t(cd[2]);
	if (cd[0] == 0 || cubeRows == 0) return;
	const std::size_t cgrain = RowGrain(cd[0]);
	const std::size_t cchunks = Cloth::Chunks(cubeRows, cgrain);
	std::vector<std::vector<std::uint32_t>> tris(cchunks), loops(cchunks), loopStarts(cchunks);
	constexpr std::uint32_t Centroid = 0x80000000u;   // chunk-local centroid ids, remapped below
	Cloth::ParallelFor(pool, cchunks, [&](std::size_t c) {
		std::vector<std::uint32_t>& out3 = tris[c];
		std::vector<std::uint32_t>& members = loops[c];
		std::vector<std::uint32_t>& starts = loopStarts[c];
		for (std::size_t r = c*cgrain; r < std::min(cubeRows, (c + 1)*cgrain); ++r) {
			const int j = int(r % std::size_t(cd[1])), k = int(r/std::size_t(cd[1]));
			for (int i = 0; i < cd[0]; ++i) {
				double v[8];
				std::size_t s[8];
				int mask = 0;
				for (int m = 0; m < 8; ++m) {
					s[m] = Index(d, i + (m & 1), j + ((m >> 1) & 1), k + ((m >> 2) & 1));
					v[m] = values[s[m]];
					if (v[m] < 0) mask |= 1 << m;
				}
				if (mask == 0 || mask == 255) continue;
				auto edgeVertex = [&](int a, int b) {
					const int lo = std::min(a, b), axis = (a ^ b) == 1 ? 0 : (a ^ b) == 2 ? 1 : 2;
					return vid[3*s[lo] + std::size_t(axis)];
				};
				// Segments start at a - to + crossing and end at a + to - crossing
				// (counter-clockwise around each face seen from outside).
				std::uint32_t segStart[12], segEnd[12];
				int segments = 0;
				for (int f = 0; f < 6; ++f) {
					const int* fc = FaceCorners[f];
					bool n4[4];
					for (int m = 0; m < 4; ++m) n4[m] = v[fc[m]] < 0;
					int starts[2], ends[2], ns = 0, ne = 0;
					for (int m = 0; m < 4; ++m) {
						const bool a = n4[m], b = n4[(m + 1) & 3];
						if (a && !b) starts[ns++] = m;
						else if (!a && b) ends[ne++] = m;
					}
					if (ns == 0) continue;
					if (ns == 1) {
						segStart[segments] = edgeVertex(fc[starts[0]], fc[(starts[0] + 1) & 3]);
						segEnd[segments] = edgeVertex(fc[ends[0]], fc[(ends[0] + 1) & 3]);
						++segments;
						continue;
					}
					// Ambiguous face: the asymptotic decider.  Corners 0 and 2 share a sign;
					// they are joined through the face when the bilinear saddle has it too.
					const double v0 = v[fc[0]], v1 = v[fc[1]], v2 = v[fc[2]], v3 = v[fc[3]];
					const double saddle = (v0*v2 - v1*v3)/(v0 + v2 - v1 - v3);
					const bool joined02 = (saddle < 0) == n4[0];
					// joined02: cut off corners 1 and 3 (edge pairs 0-1, 2-3); else corners 0 and 2 (3-0, 1-2).
					const int pairs[2][2] = {{joined02 ? 0 : 3, joined02 ? 1 : 0}, {joined02 ? 2 : 1, joined02 ? 3 : 2}};
					for (const auto& pr : pairs) {
						const int e0 = pr[0], e1 = pr[1];
						const bool e0start = n4[e0] && !n4[(e0 + 1) & 3];
						const int st = e0start ? e0 : e1, en = e0start ? e1 : e0;
						segStart[segments] = edgeVertex(fc[st], fc[(st + 1) & 3]);
						segEnd[segments] = edgeVertex(fc[en], fc[(en + 1) & 3]);
						++segments;
					}
				}
				// Chain into loops and fan-triangulate (reversed: the chained loops wind
				// around the negative side).
				bool used[12] = {false};
				for (int s0 = 0; s0 < segments; ++s0) {
					if (used[s0]) continue;
					std::uint32_t loop[12];
					int len = 0, cur = s0;
					while (cur >= 0 && !used[cur] && len < 12) {
						used[cur] = true;
						loop[len++] = segStart[cur];
						const std::uint32_t next = segEnd[cur];
						cur = -1;
						for (int q = 0; q < segments; ++q) if (!used[q] && segStart[q] == next) { cur = q; break; }
					}
					if (len < 3) continue;
					if (len == 3) { out3.push_back(loop[0]); out3.push_back(loop[2]); out3.push_back(loop[1]); continue; }
					const std::uint32_t centre = Centroid | std::uint32_t(starts.size());
					starts.push_back(std::uint32_t(members.size()));
					for (int m = 0; m < len; ++m) members.push_back(loop[m]);
					for (int m = 0; m < len; ++m) {
						out3.push_back(centre);
						out3.push_back(loop[(m + 1) % len]);
						out3.push_back(loop[m]);
					}
				}
			}
		}
	});
	std::size_t total = 0, centroids = 0;
	for (std::size_t c = 0; c < cchunks; ++c) { total += tris[c].size(); centroids += loopStarts[c].size(); }
	out.edgeVertices = vertices;
	out.triangles.reserve(total);
	out.positions.reserve(3*(vertices + centroids));
	std::size_t base = vertices;
	for (std::size_t c = 0; c < cchunks; ++c) {
		for (std::uint32_t v : tris[c]) out.triangles.push_back(v & Centroid ? std::uint32_t(base + (v & ~Centroid)) : v);
		for (std::size_t q = 0; q < loopStarts[c].size(); ++q) {
			const std::size_t b = loopStarts[c][q], e = q + 1 < loopStarts[c].size() ? loopStarts[c][q + 1] : loops[c].size();
			double x[3] = {0, 0, 0};
			out.loopStart.push_back(std::uint32_t(out.loopMembers.size()));
			for (std::size_t m = b; m < e; ++m) {
				const std::uint32_t v = loops[c][m];
				out.loopMembers.push_back(v);
				for (int a = 0; a < 3; ++a) x[a] += out.positions[3*std::size_t(v) + std::size_t(a)];
			}
			for (int a = 0; a < 3; ++a) out.positions.push_back(x[a]/double(e - b));
		}
		base += loopStarts[c].size();
	}
	out.loopStart.push_back(std::uint32_t(out.loopMembers.size()));
}

// ------------------------------------------------------------------ model

void LiquidModel::SetThreads(unsigned threads)
{
	if (!pool_ || pool_->Threads() != std::max(1u, threads)) pool_.reset(new Pool(std::max(1u, threads)));
}

bool LiquidModel::Initialize(const LiquidSetup& setup, const SolverOptions& options, unsigned threads, std::string& error)
{
	const Grid& g = setup.grid;
	if (g.n[0] < 1 || g.n[1] < 1 || g.n[2] < 1 || !(g.h > 0)) { error = "the grid needs at least one cell per axis and a positive cell size"; return false; }
	setup_ = setup;
	options_ = options;
	SetThreads(threads);
	Pool* pool = pool_.get();
	const double band = 4*g.h;
	if (setup.solids.empty()) solidNodes.assign(g.Nodes(), band);
	else SolidNodes(g, setup.solids, band, solidNodes, pool);
	FaceFractions(g, solidNodes, setup.openTop, 1, fraction, pool);
	// Cut faces less than `minFaceFraction` open are closed (default 0: none).  The
	// jets that closing faces below 1/2 had suppressed came from transporting the
	// velocities of narrow cut faces (LiquidFlow.h Project, minValidFraction); closing
	// locates the solid only to half a cell (docs/SIMULATION_SOLVER_CONTRACT.md section 13).
	if (options.minFaceFraction > 0)
		for (int a = 0; a < 3; ++a) for (double& f : fraction[a]) if (f < options.minFaceFraction) f = 0;
	CellOpenFractions(g, solidNodes, openCells, pool);
	// Rigid bodies (m7b): the static data above is kept, and the bodies' cut
	// cells are rebuilt from their poses at every step (LiquidBodies.h).
	bodies = setup.bodies;
	bodyImpulse.assign(bodies.size(), Vec6{{0, 0, 0, 0, 0, 0}});
	bodyAccumulated = bodyImpulse;
	wallImpulse = {{0, 0, 0}};
	if (!bodies.empty()) {
		for (LiquidBody& b : bodies) if (b.motion == BodyMotion::Prescribed) {
			V3 x, v, w;
			Quat q;
			b.PrescribedAt(0, x, q, v, w);
			b.state.x = x; b.state.q = q; b.state.v = v;
			const V3 wb = Rigid::ApplyT(Rigid::QMatrix(q), w);
			for (int a = 0; a < 3; ++a) b.state.pi[std::size_t(a)] = b.state.moments[std::size_t(a)]*wb[std::size_t(a)];
		}
		geometry_.Initialize(g, solidNodes, fraction, openCells, setup.openTop, band);
		geometry_.Update(bodies, solidNodes, fraction, openCells, pool);
		solidVelocity_.Resize(g);
		enclosedMark_.assign(g.Cells(), 0);
	}
	// Sheets (m7d, LiquidSheets.h): the faces they close at t = 0 (a Port sheet has
	// no geometry until its port delivers one).  Without sheets nothing runs.
	sheets = setup.sheets;
	sheetFaces_.clear();
	sheetSaved_.clear();
	sheetClosed_.clear();
	for (auto& w : sheetWall_) w.clear();
	for (auto& t : sheetTouched_) t.clear();
	sheetStepImpulse.assign(sheets.size(), V3{{0, 0, 0}});
	ResetSheetImpulses();
	if (!sheets.empty()) {
		// m7m: viscosity with prescribed and implicitly coupled sheets (a staggered or one-way sheet's load is
		// its pressure only: no viscous traction could reach its partner).
		if (setup.viscosity > 0)
			for (const LiquidSheet& sh : sheets)
				if (sh.motion == LiquidSheet::Motion::Port && !sh.implicit) {
					error = "viscosity with a staggered or one-way port sheet is not supported (its load carries the pressure only; couple it implicitly)";
					return false;
				}
		for (LiquidSheet& sh : sheets) if (sh.motion == LiquidSheet::Motion::Prescribed) sh.PrescribedAt(0);
		sheetSolid_.Resize(g);
		CloseSheetFaces();
		// m7e: implicitly coupled sheets project through the solid velocity field the bodies use.
		for (const LiquidSheet& sh : sheets) if (sh.implicit && solidVelocity_.u[0].size() != g.Faces(0)) solidVelocity_.Resize(g);
	}
	LiquidCells(g, setup.liquid, phi, pool);
	// phi is not extrapolated into solids: the velocity is (closed faces are
	// extrapolated from the liquid's), so the level set inside a solid's
	// boundary cells follows the liquid; an explicit extrapolation of phi
	// (mean or linear) perturbed a hydrostatic surface near a solid
	// (docs/SIMULATION_SOLVER_CONTRACT.md section 2).
	u.Resize(g);
	for (int a = 0; a < 3; ++a) if (g.n[a] > 1) std::fill(u.u[a].begin(), u.u[a].end(), setup.initialVelocity[a]);
	q_.assign(g.Cells(), 0.0);
	lastDt_ = 0;
	steps = 0;
	time_ = 0;
	clampedFaces = clampedSteps = 0;
	sheetCrossedCells = sheetUnfedCells = 0;
	sheetCrossedVolume = 0;
	sourceVolume.assign(setup.sources.size(), 0.0);   // M9
	sourceMeasured = sourceActive = sourceVolume;
	stepDrops_.clear();
	if (!bodies.empty()) ExtrapolateEnclosed();
	twoValued_ = false;   // m7l
	PrepareTwoValued();
	if (!ProjectState(error)) return false;
	targetVolume_ = Volume();
	if (options_.particles) particles.Seed(g, phi, options_.particle, 0, pool);
	else particles = MarkerParticles();
	const double gn = std::sqrt(setup.gravity[0]*setup.gravity[0] + setup.gravity[1]*setup.gravity[1] + setup.gravity[2]*setup.gravity[2]);
	depth_ = 0;
	if (gn > 0) for (int a = 0; a < 3; ++a) depth_ += std::fabs(setup.gravity[a])/gn*g.n[a]*g.h;
	return true;
}

double LiquidModel::MaxSpeed() const
{
	const Grid& g = setup_.grid;
	double m = 0;
	for (int a = 0; a < 3; ++a) {
		const auto& f = u.u[a];
		const auto& ok = valid[a];
		m = std::max(m, MaxRows(pool_.get(), f.size(), 4096, [&](std::size_t i0, std::size_t i1) {
			double x = 0;
			for (std::size_t i = i0; i < i1; ++i) if (ok[i]) x = std::max(x, std::fabs(f[i]));
			return x;
		}));
	}
	(void)g;
	return m;
}

double LiquidModel::Volume() const
{
	const double v = LiquidVolume(setup_.grid, phi, HasSolids() ? &openCells : nullptr, pool_.get());
	return CoupledSheets() ? v + SheetVolume() : v;
}

double LiquidModel::SheetVolume() const
{
	// m7l: the cell measure counts a cell beside a coupled sheet whole on its centre's side; the liquid
	// between the two centres of a face the sheet closes is the face's theta h (SheetFaceTheta: up to
	// the crossing on a wet side), so each such face adds n_a^2 h^2 (theta h - (h/2) w_L - (h/2) w_R),
	// w the cells' measure (1 - H(phi)), n_a^2 sharing the sheet's area among the three axes' faces
	// (sum n_a^2 = 1), its cover the closed part.  With it the measure follows a sheet's motion inside a
	// cell: without, a piston's descent of a fraction of a cell read as a loss that the volume correction
	// put back at the free surface (its acceleration 0.45% low, its momentum audit 0.7%).  m7f-m7k's
	// pinned values (the distance to the sheet) carried the sheet's position into the cell measure.
	const Grid& g = setup_.grid;
	const double h = g.h, eps = 1.5*h;
	auto w = [&](double x) { return x < -eps ? 1.0 : x > eps ? 0.0 : 1 - 0.5*(1 + x/eps + std::sin(3.14159265358979323846*x/eps)/3.14159265358979323846); };
	std::vector<double> theta;
	SheetFaceTheta(theta);
	double sum = 0;
	for (std::size_t k = 0; k < sheetFaces_.size(); ++k) {
		const SheetCrossing& c = sheetFaces_[k];
		if (!sheets[c.sheet].Coupled() || !c.Barrier()) continue;
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const std::size_t R = g.C(idx[0], idx[1], idx[2]);
		--idx[c.axis];
		const std::size_t L = g.C(idx[0], idx[1], idx[2]);
		const double na = c.normal[c.axis];
		sum += na*na*c.cover*(theta[k]*h - 0.5*h*(w(phi[L]) + w(phi[R])));
	}
	return sum*h*h;
}

double LiquidModel::MaxStep(double segment) const
{
	const Grid& g = setup_.grid;
	const double gn = std::sqrt(setup_.gravity[0]*setup_.gravity[0] + setup_.gravity[1]*setup_.gravity[1] +
		setup_.gravity[2]*setup_.gravity[2]);
	double dt = std::numeric_limits<double>::infinity();
	double base = bodies.empty() ? MaxSpeed() : std::max(MaxSpeed(), BodySpeed());
	if (!sheets.empty()) for (const LiquidSheet& sh : sheets) base = std::max(base, sh.SpeedBound());   // m7d
	for (const LiquidSource& s : setup_.sources)   // M9: a source's speed from its first step
		if (s.kind == LiquidSource::Kind::Source) base = std::max(base, s.speed*(s.Drops() ? 1.0 : s.MaxFactor()));
	const double speed = base + gn*segment;
	if (speed > 0) dt = std::min(dt, options_.cfl*g.h/speed);
	if (gn > 0 && depth_ > 0) dt = std::min(dt, options_.waveCfl*g.h/std::sqrt(gn*depth_));
	// m7c: the capillary limit sqrt(rho h^3 / (2 pi sigma)) with the liquid's density (the 2 pi
	// form is Denner and van Wachem 2015; Brackbill, Kothe and Zemach 1992 have 4 pi;
	// docs/SIMULATION_SOLVER_CONTRACT.md for the measured stability).
	if (setup_.viscosity > 0 && options_.viscousCfl > 0) dt = std::min(dt, options_.viscousCfl*g.h*g.h*setup_.density/setup_.viscosity);
	if (setup_.surfaceTension > 0)
		dt = std::min(dt, options_.capillaryCfl*std::sqrt(setup_.density*g.h*g.h*g.h/(2*3.14159265358979323846*setup_.surfaceTension)));
	return dt;
}

PressureOptions LiquidModel::FinalPressure() const
{
	PressureOptions po = options_.pressure;
	po.minValidFraction = options_.minTransportFraction;
	return po;
}

PressureOptions LiquidModel::WithJump(PressureOptions po, double dt, double weight) const
{
	if (!(setup_.surfaceTension > 0)) return po;
	po.curvature = &kappa_;
	po.jumpScale = setup_.surfaceTension*dt*weight/(setup_.density*setup_.grid.h);
	po.interpolateCurvature = options_.interpolateCurvature;
	return po;
}

void LiquidModel::SheetViscousGeometry(std::vector<ViscousSheetFace>& faces, std::vector<ViscousSheetCut>& cuts) const
{
	// m7m: the viscous solve's no-slip walls at the sheets: the faces they close (barriers), and the
	// differences of each component along the other axes whose segment crosses a sheet, found as the
	// closed faces of the grid shifted by half a cell along the component (its cells are that
	// component's faces).
	faces.clear();
	cuts.clear();
	const Grid& g = setup_.grid;
	auto point = [&](const SheetCrossing& c) {
		ViscousSheetPoint p;
		p.sheet = c.sheet;
		for (int m = 0; m < 3; ++m) { p.v[m] = sheets[c.sheet].triangles[3*std::size_t(c.triangle) + std::size_t(m)]; p.w[m] = c.w[m]; }
		return p;
	};
	for (const SheetCrossing& c : sheetFaces_) {
		if (!c.Barrier()) continue;
		ViscousSheetFace f;
		f.axis = c.axis;
		f.face = c.face;
		f.s = c.s;
		f.p = point(c);
		faces.push_back(f);
	}
	for (int b = 0; b < 3; ++b) {
		if (g.n[b] == 1) continue;
		Grid gb = g;
		gb.origin[std::size_t(b)] -= 0.5*g.h;
		gb.n[std::size_t(b)] += 1;
		std::vector<SheetCrossing> out;
		FindSheetCrossings(gb, sheets, out, pool_.get(), false);
		for (const SheetCrossing& c : out) {
			if (c.axis == b || !c.crossed) continue;
			const auto d = gb.FaceDims(c.axis);
			const int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
				int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
			if (idx[b] == 0 || idx[b] == g.n[b]) continue;   // the domain walls
			ViscousSheetCut k;
			k.comp = b;
			k.dir = c.axis;
			for (int q = 0; q < 3; ++q) k.hi[q] = idx[q];
			const double lo = g.origin[std::size_t(c.axis)] + (idx[c.axis] - 0.5)*g.h;
			k.t = std::min(1.0, std::max(0.0, (c.s - lo)/g.h));
			k.loSide = c.normal[c.axis] > 0 ? -1 : 1;
			for (int q = 0; q < 3; ++q) k.normal[q] = c.normal[q];
			k.p = point(c);
			cuts.push_back(k);
		}
	}
}

bool LiquidModel::Viscous(MacField& s, double dt, std::vector<Vec6>& w, std::vector<Vec6>& impulse, StepStats& stats, std::string& error,
	const std::vector<double>* qp, std::vector<std::vector<double>>* vStar, const std::vector<std::vector<SheetBlock>>* faceMass)
{
	const Grid& g = setup_.grid;
	Pool* pool = pool_.get();
	const double t0 = Now();
	ViscosityOptions vo;
	vo.kinematic = setup_.viscosity/setup_.density;
	vo.noSlip = setup_.noSlip;
	vo.openTop = setup_.openTop;
	vo.tolerance = options_.viscosityTolerance;
	vo.thetaMin = options_.viscousThetaMin;
	vo.cvSamples = options_.viscousSamples;
	vo.massThetaMin = options_.pressure.thetaMin;
	vo.abandon = options_.pressure.abandon;
	ViscosityInput in;
	std::vector<ViscousTwist> twists;
	if (HasSolids()) in.solidNodes = &solidNodes;
	if (!bodies.empty()) {
		geometry_.SolidVelocity(w, solidVelocity_);
		in.solid = &solidVelocity_;
		for (int a = 0; a < 3; ++a) owner_[a].assign(g.Faces(a), std::int16_t(-1));
		const auto& lists = geometry_.Faces();
		for (std::size_t i = 0; i < lists.size(); ++i) for (const BodyFace& f : lists[i]) owner_[f.axis][f.face] = std::int16_t(i);
		in.owner = &owner_;
		for (std::size_t i = 0; i < bodies.size(); ++i) {
			ViscousTwist t;
			t.x = bodies[i].state.x;
			t.v = {{w[i][0], w[i][1], w[i][2]}};
			t.w = {{w[i][3], w[i][4], w[i][5]}};
			// Bodies the liquid integrates are unknowns of the viscous solve (implicit coupling).
			t.coupled = bodies[i].Coupled();
			t.mass = bodies[i].state.mass;
			std::array<double,9> inverse;
			WorldInertia(bodies[i].state, t.inertia, inverse);
			t.free = bodies[i].free;
			twists.push_back(t);
		}
		in.bodies = &twists;
	}
	// m7m: sheets: no-slip walls; a coupled sheet's free vertex velocities are unknowns of the solve with its
	// step matrix S' (with the face liquid: the projection's) as their mass, about V* plus the counterpart
	// of the previous pressure (rho h^3 J q_prev, as a body's), so that only the viscous impulse moves it.
	std::vector<ViscousSheet> vsheets;
	std::vector<ViscousSheetFace> vfaces;
	std::vector<ViscousSheetCut> vcuts;
	std::vector<SheetDynamics> pre(sheets.size());
	std::vector<std::vector<double>> sheetVisc;
	if (!sheets.empty()) {
		SheetViscousGeometry(vfaces, vcuts);
		in.sheets = &vsheets;
		in.sheetFaces = &vfaces;
		in.sheetCuts = &vcuts;
		std::vector<std::vector<double>> J;
		if (qp && vStar && CoupledSheets()) {
			SheetCoupling c(g, sheetFaces_, sheets, setup_.density, &sheetUnwetted_);
			std::vector<std::uint8_t> active;
			ActiveCells(g, phi, fraction, active, pool);
			c.Begin(active);
			c.Measure(*qp, J);
		}
		for (std::size_t i = 0; i < sheets.size(); ++i) {
			ViscousSheet v;
			const LiquidSheet& sh = sheets[i];
			if (sh.Coupled() && vStar && i < vStar->size() && !(*vStar)[i].empty()) {
				v.coupled = true;
				v.fixed = sh.dyn.fixed;
				v.v = (*vStar)[i];
				if (i < J.size() && !J[i].empty()) {
					std::vector<double> d;
					sh.dyn.Solve(J[i], d);
					for (std::size_t k = 0; k < d.size(); ++k) v.v[k] += d[k];
				}
				const SheetDynamics* dyn = &sh.dyn;
				v.applyMass = [dyn](const std::vector<double>& x, std::vector<double>& y) {
					dyn->matrix.Multiply(x, y);
					for (std::size_t q = 0; q < dyn->fixed.size(); ++q) if (dyn->fixed[q]) y[3*q] = y[3*q + 1] = y[3*q + 2] = 0;
				};
				SheetDynamics* p = &pre[i];
				const LiquidSheet* shp = &sh;
				v.prepare = [p, shp, dt, faceMass, i](const std::vector<double>& diag, std::string& err) {
					*p = shp->dyn;
					std::vector<SheetBlock> blocks;
					if (faceMass && i < faceMass->size()) blocks = (*faceMass)[i];
					for (std::size_t q = 0; 3*q < diag.size(); ++q) {
						SheetBlock e;
						e.i = e.j = std::uint32_t(q);
						e.b[0] = diag[3*q]; e.b[4] = diag[3*q + 1]; e.b[8] = diag[3*q + 2];
						blocks.push_back(e);
					}
					return p->Prepare(dt, shp->v, blocks, shp->triangles, err);
				};
				v.precondition = [p](const std::vector<double>& r, std::vector<double>& z) { p->Solve(r, z); };
			} else v.v = sh.v;
			vsheets.push_back(std::move(v));
		}
	}
	std::vector<Impulse6> onBodies;
	if (!ViscousStep(g, phi, fraction, in, vo, dt, setup_.density, s, onBodies, viscousWallImpulse, stats.viscous, pool, error,
		sheets.empty() ? nullptr : &sheetVisc)) return false;
	if (!sheets.empty()) {
		// The coupled sheets' predicted velocities gain S'^-1 of their viscous impulse; the others' impulse is measured.
		sheetViscousImpulse.assign(sheets.size(), {});
		for (std::size_t i = 0; i < sheets.size(); ++i) {
			sheetViscousImpulse[i] = sheetVisc[i];
			if (!vsheets[i].coupled) continue;
			std::vector<double> d;
			sheets[i].dyn.Solve(sheetVisc[i], d);
			for (std::size_t k = 0; k < d.size(); ++k) (*vStar)[i][k] += d[k];
		}
	}
	impulse.assign(bodies.size(), Vec6{{0, 0, 0, 0, 0, 0}});
	bodyViscousImpulse = impulse;
	// Coupled bodies were unknowns of the solve (their impulse M (w - w*)); the caller
	// moves them by M^-1 of it before their pressure solve.
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		for (int m = 0; m < 6; ++m) impulse[i][std::size_t(m)] = onBodies[i][std::size_t(m)];
		bodyViscousImpulse[i] = impulse[i];
	}
	stats.viscosity += Now() - t0;
	return true;
}

bool LiquidModel::ProjectState(std::string& error)
{
	PressureStats stats;
	if (bodies.empty()) {
		if (sheets.empty()) return Project(setup_.grid, phi, fraction, nullptr, FinalPressure(), {}, u, q_, valid, stats, pool_.get(), error);
		ClearSheetVelocity(sheetSolid_);
		SetSheetVelocity(sheetSolid_);
		std::vector<FaceTheta> surface;   // m7l (coupled sheets)
		SheetFreeSurface(surface);
		PressureOptions po = FinalPressure();
		po.faceTheta = &surface;
		return Project(setup_.grid, phi, fraction, &sheetSolid_, po, {}, u, q_, valid, stats, pool_.get(), error);
	}
	// The bodies' current velocities as boundary conditions (kinematic: an impulsive start of the liquid);
	// bodyImpulse receives the impulse rho h^3 J q the liquid exerts on each.
	if (!sheets.empty()) ClearSheetVelocity(solidVelocity_);
	geometry_.SolidVelocity(BodyVelocities(), solidVelocity_);
	if (!sheets.empty()) SetSheetVelocity(solidVelocity_);
	std::vector<FaceTheta> surface;   // m7l (coupled sheets)
	SheetFreeSurface(surface);
	PressureOptions po = FinalPressure();
	po.faceTheta = &surface;
	if (!Project(setup_.grid, phi, fraction, &solidVelocity_, po, {}, u, q_, valid, stats, pool_.get(), error)) return false;
	std::vector<std::uint8_t> active;
	ActiveCells(setup_.grid, phi, fraction, active, pool_.get());
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		BodyCoupling c(setup_.grid, geometry_.Faces()[i], bodies[i], setup_.density, false);
		c.Begin(active);
		bodyImpulse[i] = c.Measure(q_);
	}
	return true;
}

bool LiquidModel::SetLevelSet(std::vector<double> levelSet, std::string& error)
{
	if (levelSet.size() != setup_.grid.Cells()) { error = "level set of the wrong size"; return false; }
	phi = std::move(levelSet);
	twoValued_ = false;   // m7l
	PrepareTwoValued();
	targetVolume_ = Volume();
	if (options_.particles) particles.Seed(setup_.grid, phi, options_.particle, 0, pool_.get());
	return ProjectState(error);
}

bool LiquidModel::Run(double duration, double segment, const std::function<void(double, const StepStats&)>& after, std::string& error)
{
	const double end = time_ + duration;
	while (time_ < end*(1 - 1e-14)) {
		const double len = std::min(segment, end - time_);
		const double start = time_;
		const double dtmax = MaxStep(len);
		const std::uint64_t n = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(len/dtmax*(1 - 1e-12))));
		for (std::uint64_t k = 0; k < n; ++k) {
			const double t1 = k + 1 == n ? start + len : start + len*double(k + 1)/double(n);
			StepStats stats;
			if (!Step(t1 - time_, stats, error)) return false;
			time_ = t1;
			if (after) after(time_, stats);
		}
	}
	return true;
}

bool LiquidModel::Step(double dt, StepStats& stats, std::string& error)
{
	stats = StepStats();
	stats.dt = dt;
	if (steps == 0) PrepareTwoValued();   // m7l (when the sheets' barrier came after the level set)
	const Grid& g = setup_.grid;
	Pool* pool = pool_.get();
	const bool hasBodies = !bodies.empty();
	const bool solids = HasSolids();
	const std::vector<double>* open = solids ? &openCells : nullptr;
	double t0 = Now();
	// m7d: faces a sheet closes carry its normal velocity as known values (the
	// projection left them invalid), so both extrapolations and the transport
	// see the sheet's motion there.
	// m7i: a face mostly open (cover below 1/2) keeps the liquid's velocity the projection gave it.
	for (const SheetCrossing& c : sheetFaces_) {
		if (!c.Barrier()) continue;
		u.u[c.axis][c.face] = c.velocity;
		valid[c.axis][c.face] = 1;
	}
	// M9: a source's velocity inside it, so the level set leaves it at that velocity.
	if (!setup_.sources.empty()) ImposeSources(u, &valid, time_, dt, false);
	// Two extrapolations of the step-start velocity: for the interface
	// (level set, particles) linear in the first `linearExtrapolationLayers`
	// layers, which makes the surface velocity second-order accurate; for
	// momentum advection constant, which keeps under-resolved films stable
	// (a linear extrapolation ahead of a dam-break front made its film
	// accelerate without bound; docs/SIMULATION_SOLVER_CONTRACT.md section 2).
	// The step's big temporaries come from scratch_ (given back as they go out of use).
	Scratch* scratch = &scratch_;
	const std::vector<double> none;
	ScratchArray<double> phiStartArray(scratch, sheets.empty() ? none : phi);   // m7d
	const std::vector<double>& phiStart = phiStartArray.v;
	sweptCells_.clear();
	ScratchField uiField(scratch, u);
	MacField& ui = uiField.field;
	{
		ScratchFaces<std::uint8_t> known(scratch, valid);
		ExtrapolateVelocity(g, ui, known.f, options_.interfaceExtrapolationLayers, InterfaceLinearLayers(), pool);
	}
	// m7c, no slip: in the momentum field, closed faces and cut faces too narrow
	// to be transported (minTransportFraction) take the solids' velocity (at rest,
	// or the bodies' rigid velocity) instead of the liquid's extrapolated one, so
	// the advection beside a no-slip wall carries the wall's momentum
	// (docs/SIMULATION_SOLVER_CONTRACT.md, circular Couette).  The interface field
	// keeps the m7b extension.
	if (setup_.viscosity > 0 && setup_.noSlip && solids) {
		if (hasBodies) geometry_.SolidVelocity(BodyVelocities(), solidVelocity_);
		for (int a = 0; a < 3; ++a) {
			if (g.n[a] == 1) continue;
			const auto d = g.FaceDims(a);
			for (int k = 0; k < d[2]; ++k) for (int j = 0; j < d[1]; ++j) for (int i = 0; i < d[0]; ++i) {
				const int idx[3] = {i, j, k};
				if (idx[a] == 0 || idx[a] == g.n[a]) continue;
				const std::size_t f = g.F(a, i, j, k);
				if (valid[a][f]) continue;
				const double A = fraction[a][f];
				if (A >= options_.minTransportFraction) continue;
				u.u[a][f] = hasBodies ? solidVelocity_.u[a][f] : 0.0;
				valid[a][f] = 1;
			}
		}
	}
	ExtrapolateVelocity(g, u, valid, options_.extrapolationLayers, 0, pool);
	double t1 = Now();
	stats.extrapolate = t1 - t0;
	if (options_.particles) {
		// With sheets, the positions before the step (Advect's stage array).
		ScratchArray<V3> beforeArray(scratch, ScratchRoom(), sheetFaces_.empty() ? 0 : particles.Particles().size());
		std::vector<V3>& before = beforeArray.v;
		particles.Advect(g, [&](double) -> const MacField& { return ui; }, 0.0, dt, pool, scratch, sheetFaces_.empty() ? nullptr : &before);
		if (!sheetFaces_.empty()) {
			// m7d: marker particles carried through a sheet are removed (on the far side they
			// corrected the level set there and seeded liquid on a dry side).  Each particle's
			// test is its own (in parallel); the survivors keep their order.
			auto& ps = particles.Particles();
			ScratchArray<std::uint8_t> keepArray(scratch, ps.size());
			std::vector<std::uint8_t>& keep = keepArray.v;
			ForRows(pool, ps.size(), 4096, [&](std::size_t a, std::size_t b) {
				for (std::size_t i = a; i < b; ++i) keep[i] = i >= before.size() || !CrossesSheets(g, sheetFaces_, before[i], ps[i].x);
			});
			std::size_t out = 0;
			for (std::size_t i = 0; i < ps.size(); ++i) if (keep[i]) ps[out++] = ps[i];
			stats.sheetParticlesRemoved = ps.size() - out;
			ps.resize(out);
		}
		t0 = Now();
		stats.particles += t0 - t1;
		t1 = t0;
	}
	{
		if (stageHook) stageHook("guards");   // m7i diagnostic: the previous step's guards and the macro start, apart from the advection
		// The cell velocity once, into AdvectLevelSet's arrays (the same at its three stages).
		bool filled = false;
		AdvectLevelSet(g, phi, [&](double, std::array<std::vector<double>,3>& v) {
			if (!filled) CellVelocity(g, ui, v, pool);
			filled = true;
		}, 0.0, dt, pool, &barrier_, scratch);
		uiField.Release();
	}
	if (stageHook) stageHook("advected");
	t0 = Now();
	stats.levelSet += t0 - t1;
	t1 = t0;
	// m7d: the faces the sheets closed open again before the bodies' cut cells
	// are rebuilt (which write the fractions in their regions).
	const std::vector<SheetCrossing> facesBefore = CoupledSheets() ? sheetFaces_ : std::vector<SheetCrossing>();   // m7e
	if (!sheets.empty()) RestoreSheetFaces();
	// Bodies (m7b): new poses (drifted with the step-start velocity, as the
	// interface), the cut cells rebuilt there, the level set in the cells
	// they enclose extrapolated from the liquid around them, and marker
	// particles inside them removed.
	if (hasBodies) {
		MoveBodies(dt);
		geometry_.Update(bodies, solidNodes, fraction, openCells, pool);
		ExtrapolateEnclosed();
		if (options_.particles) {
			auto& ps = particles.Particles();
			std::vector<Rigid::M3> R;
			for (const LiquidBody& b : bodies) R.push_back(Rigid::QMatrix(b.state.q));
			// Each particle's test in parallel; the survivors keep their order (as remove_if's).
			ScratchArray<std::uint8_t> insideArray(scratch, ps.size());
			std::vector<std::uint8_t>& inside = insideArray.v;
			ForRows(pool, ps.size(), 4096, [&](std::size_t a, std::size_t b) {
				for (std::size_t k = a; k < b; ++k) {
					const MarkerParticles::Particle& p = ps[k];
					std::uint8_t in = 0;
					for (std::size_t i = 0; i < bodies.size() && !in; ++i) {
						const V3 d{{p.x[0] - bodies[i].state.x[0], p.x[1] - bodies[i].state.x[1], p.x[2] - bodies[i].state.x[2]}};
						in = bodies[i].shape.Distance(Rigid::ApplyT(R[i], d)) < 0;
					}
					inside[k] = in;
				}
			});
			std::size_t out = 0;
			for (std::size_t k = 0; k < ps.size(); ++k) if (!inside[k]) ps[out++] = ps[k];
			ps.resize(out);
		}
		t0 = Now();
		stats.bodies += t0 - t1;
		t1 = t0;
	}
	// m7d: the sheets at the step's end (prescribed: their motion; port: drifted
	// with the accepted velocity), the faces they cross closed with their velocity.
	MacField* sheetSolid = nullptr;
	const bool coupledSheets = CoupledSheets();   // m7e
	if (!sheets.empty()) {
		MoveSheets(dt);
		CloseSheetFaces();
		if (coupledSheets) {
			if (stageHook) stageHook("closed");
			const std::pair<std::size_t, std::size_t> n = SweepSheetCells(facesBefore);
			if (stageHook) stageHook("swept");
			stats.sheetCellsKept += n.first;
			stats.sheetParticlesRemoved += n.second;
		}

		if (!hasBodies && !coupledSheets) {
			ClearSheetVelocity(sheetSolid_);
			SetSheetVelocity(sheetSolid_);
			sheetSolid = &sheetSolid_;
		}
		t0 = Now();
		stats.bodies += t0 - t1;
		t1 = t0;
	}
	const MacField& un = u;   // the extrapolated step-start velocity (advected below; u is replaced only at the step's end)
	if (options_.particles) stats.escaped = particles.Correct(g, phi, pool, scratch);
	t0 = Now();
	stats.particles += t0 - t1;
	stats.reinitialised = options_.reinit != ReinitScheme::None &&
		(options_.reinitThreshold <= 0 || GradientDeviation(g, phi, 3, pool, &barrier_) > options_.reinitThreshold);
	if (stageHook) stageHook("corrected");
	// m7g: with coupled sheets the reinitialisation's ghosts at the domain walls are constant
	// (LiquidLevelSet.h Reinitialize): with the linear ones a false interface spread along the
	// walls below a sagging sheet.  Other runs keep m7a's linear ghosts (their bytes).
	if (stats.reinitialised) Reinitialize(g, phi, options_.reinit, options_.reinitIterations, options_.reinitCfl, pool, &barrier_,
		coupledSheets ? Extension::Constant : Extension::Linear, scratch);
	if (stageHook) stageHook("reinitialised");
	t1 = Now();
	stats.levelSet += t1 - t0;
	if (options_.particles) {
		particles.Correct(g, phi, pool, scratch);
		particles.AdjustRadii(g, phi, pool, scratch);
		if ((steps + 1) % std::uint64_t(std::max(1, options_.particle.reseedInterval)) == 0) particles.Reseed(g, phi, steps + 1, pool, scratch);
	}
	t0 = Now();
	stats.particles += t0 - t1;
	// m7l: with coupled sheets every cell's value is its own side's level set (no boundary values at
	// the sheet); the correction measures Volume (with SheetVolume) and its area is one-sided at the
	// sheets' closed faces.  m7f-m7k pinned
	// the cells beside a one-sided sheet at its distance here and left them out of the correction.
	if (coupledSheets && stageHook) stageHook("particles");
	if (options_.volumeCorrection) {
		if (!coupledSheets) stats.volumeShift = CorrectVolume(g, phi, targetVolume_, open, pool);
		else {
			const double v = Volume(), area = InterfaceArea(g, phi, open, pool, nullptr, &barrier_);
			if (area > 0) {
				stats.volumeShift = (v - targetVolume_)/area;
				ForRows(pool, phi.size(), 4096, [&](std::size_t a, std::size_t b) { for (std::size_t c = a; c < b; ++c) phi[c] += stats.volumeShift; });
			}
		}
	}
	// m7d: no cell beside a sheet fills across it (LiquidSheets.h BlockSheetLeaks).
	if (!sheets.empty() && !coupledSheets) stats.sheetCellsKept = BlockSheetLeaks(g, sheetFaces_, fraction, phiStart, phi, pool);
	if (coupledSheets) CountSheetCrossings(phiStart, facesBefore);   // m7g, before the guard holds them
	if (coupledSheets) {
		// m7e: beside a coupled sheet the creep rule would hold a dry cell's level set while the
		// sheet approaches it (the false interface could not follow a membrane sagging inside a
		// cell gap: its oscillation came out stiffer with every step taken); m7l: the two-valued
		// level set keeps each side's values apart there.  The rule elsewhere (cells that fill
		// without a wet neighbour) stays.
		std::vector<SheetCrossing> others;
		for (const SheetCrossing& c : sheetFaces_) if (!sheets[c.sheet].Coupled()) others.push_back(c);
		stats.sheetCellsKept += BlockSheetLeaks(g, others, fraction, phiStart, phi, pool);
	}
	phiStartArray.Release();   // its last use
	if (coupledSheets && stageHook) stageHook("held");   // m7l diagnostic: after the guards that hold cells
	// M9: the sources refill their regions and the drains empty theirs; the target volume follows.
	if (!setup_.sources.empty()) ApplySources(time_, dt);
	// m7c: the curvature of the new interface for the surface-tension jump.
	if (setup_.surfaceTension > 0) Curvature(g, phi, kappa_, pool);
	if (coupledSheets) OpenUnwetted();   // m7g
	t1 = Now();
	stats.levelSet += t1 - t0;
	const bool viscous = setup_.viscosity > 0;
	std::vector<Vec6> viscousImpulse;
	// m7c: the viscous step with an incremental pressure.  Splitting the implicit
	// viscous step from the projection, u = P(V(u*)), has the steady state of
	// minimising the strain energy without the incompressibility constraint
	// and then projecting, which is not Stokes flow once nu dt / h^2 is large:
	// the 2-D Stokes drag on a cylinder in a concentric container came out at 26%
	// of the exact value at nu dt / h^2 = 30 (docs/SIMULATION_SOLVER_CONTRACT.md).  The
	// viscous solve therefore sees the step's gravity and the previous step's
	// pressure gradient (scaled to this dt; `stagePart` the part of it this
	// projection carries), s - G q_prev + w dt g, and G q_prev is added back
	// before the projection, which then solves for the whole pressure (the
	// incremental pressure-correction scheme): a steady Stokes flow is its fixed
	// point.  Without viscosity the arithmetic is m7b's.
	const ScratchArray<double> qPrevArray(scratch, viscous && lastDt_ > 0 ? q_ : none);
	const std::vector<double>& qPrev = qPrevArray.v;
	const double prevDt = lastDt_;
	// m7m: the coupled sheets' face liquid (their step matrices' blocks F and right-hand sides) of the step.
	std::vector<std::vector<SheetBlock>> sheetFaceMass;
	std::vector<std::vector<double>> sheetFaceRhs;
	auto viscousStep = [&](MacField& s, std::vector<Vec6>& w, double gravityWeight, const std::vector<double>* stagePart,
		const std::vector<Vec6>* stageImpulse, std::vector<std::vector<double>>* vStar) -> bool {
		const double tv = Now();
		ScratchArray<double> qpArray(scratch, qPrev);
		std::vector<double>& qp = qpArray.v;
		// The predictor's gradient carries the surface-tension jump of this stage's share
		// (a drop's Laplace pressure is no gradient at its surface).
		const PressureOptions pg = WithJump(options_.pressure, dt, stagePart ? 0.5 : 1.0);
		if (!qPrev.empty()) {
			const double r = dt/prevDt;
			for (std::size_t c = 0; c < qp.size(); ++c) qp[c] = qp[c]*r - (stagePart ? (*stagePart)[c] : 0.0);
			SubtractPressureGradient(g, phi, fraction, pg, qp, 1.0, s, pool, true);
		}
		for (int a = 0; a < 3; ++a) {
			if (g.n[a] == 1) continue;
			const double dv = gravityWeight*dt*setup_.gravity[a];
			std::vector<double>& x = s.u[a];
			ForRows(pool, x.size(), 16384, [&](std::size_t c0, std::size_t c1) { for (std::size_t c = c0; c < c1; ++c) x[c] += dv; });
		}
		// Coupled bodies are unknowns of the viscous solve (implicit), starting from their
		// predicted velocity with the previous step's pressure impulse (less the part
		// this stage already holds): the body's counterpart of G q_prev, so that at a
		// terminal velocity the drag is evaluated at the body's velocity (without it a
		// settling sphere's drag was evaluated about g dt off, which at low Reynolds
		// number is the terminal velocity itself).  Only the viscous impulse moves w.
		std::vector<Vec6> wall = w;
		if (!qPrev.empty() && bodyImpulse.size() == bodies.size() && bodyViscousImpulse.size() == bodies.size())
			for (std::size_t i = 0; i < bodies.size(); ++i) {
				if (!bodies[i].Coupled()) continue;
				Vec6 I = bodyImpulse[i];
				for (int m = 0; m < 6; ++m)
					I[std::size_t(m)] = (I[std::size_t(m)] - bodyViscousImpulse[i][std::size_t(m)])*dt/prevDt - (stageImpulse ? 0.5*(*stageImpulse)[i][std::size_t(m)] : 0.0);
				BodyCoupling c(g, geometry_.Faces()[i], bodies[i], setup_.density, true);
				const Vec6 dw = c.InverseMass(I);
				for (int m = 0; m < 6; ++m) wall[i][std::size_t(m)] += dw[std::size_t(m)];
			}
		if (!Viscous(s, dt, wall, viscousImpulse, stats, error, qp.empty() ? nullptr : &qp, vStar, &sheetFaceMass)) return false;
		for (std::size_t i = 0; i < bodies.size(); ++i) {
			if (!bodies[i].Coupled()) continue;
			BodyCoupling c(g, geometry_.Faces()[i], bodies[i], setup_.density, true);
			const Vec6 dw = c.InverseMass(viscousImpulse[i]);
			for (int m = 0; m < 6; ++m) w[i][std::size_t(m)] += dw[std::size_t(m)];
		}
		if (!qp.empty()) SubtractPressureGradient(g, phi, fraction, pg, qp, -1.0, s, pool, true);
		stats.momentum -= Now() - tv;   // counted in stats.viscosity
		return true;
	};
	// Momentum (step 3 of LiquidModel.h) with the new interface.
	auto addGravity = [&](MacField& f, double scale) {
		for (int a = 0; a < 3; ++a) {
			if (g.n[a] == 1) continue;
			const double dv = scale*dt*setup_.gravity[a];
			std::vector<double>& x = f.u[a];
			ForRows(pool, x.size(), 16384, [&](std::size_t c0, std::size_t c1) { for (std::size_t c = c0; c < c1; ++c) x[c] += dv; });
		}
	};
	const bool weno = options_.momentum == MomentumScheme::Weno5;
	ScratchField s1Field(scratch);
	MacField& s1 = s1Field.field;
	s1Field.Room(g);
	if (options_.momentumStages <= 1) AdvectVelocity(g, un, dt, options_.momentum, s1, pool, scratch);
	else if (weno) LimitedAdvectionStage(g, un, dt, s1, pool, scratch);
	else AdvectFieldAlong(g, un, un, dt, options_.momentum, s1, pool);
	// Bodies: predicted velocities w* (free degrees of freedom gain dt F_ext / m).
	std::vector<Vec6> w0, w1star, impulse1, impulse2;
	if (hasBodies) {
		w0 = BodyVelocities();
		w1star = w0;
		for (std::size_t i = 0; i < bodies.size(); ++i) {
			const LiquidBody& b = bodies[i];
			if (!b.Coupled()) continue;
			for (int a = 0; a < 3; ++a) if (b.free[std::size_t(a)]) w1star[i][std::size_t(a)] += dt*b.externalForce[std::size_t(a)]/b.state.mass;
		}
	}
	std::vector<std::vector<double>> v1star(sheets.size()), sheetImp1, sheetImp2;
	// The sheet velocities after the step's projections (empty: not coupled).
	std::vector<std::vector<double>> sheetNew(sheets.size());
	auto sheetUpdate = [&](const std::vector<std::vector<double>>& star, const std::vector<std::vector<double>>& imp, double w,
		std::vector<std::vector<double>>& out) {
		out.assign(sheets.size(), {});
		for (std::size_t i = 0; i < sheets.size(); ++i) {
			if (!sheets[i].Coupled()) continue;
			std::vector<double> r = imp[i], dv;
			for (double& x : r) x *= w;
			sheets[i].dyn.Solve(r, dv);
			out[i] = star[i];
			for (std::size_t k = 0; k < dv.size(); ++k) out[i][k] += dv[k];
		}
	};
	// m7c: viscosity once per step, implicit over dt, before the step's last
	// projection and before gravity's increment (a uniform field, which the
	// hydrostatic pressure balances; diffused at a no-slip wall it would leave
	// a splitting error there).
	// m7e: the implicitly coupled sheets' predicted velocities: their linearised
	// backward-Euler step with the liquid on the faces they close moving with
	// them (LiquidSheets.h), from the stage's predicted face velocities.
	auto predictSheets = [&](const MacField& s) -> bool {
		SheetFaceMass(s, sheetFaceMass, sheetFaceRhs);
		for (std::size_t i = 0; i < sheets.size(); ++i) {
			if (!sheets[i].Coupled()) continue;
			sheets[i].dyn.Rotate(dt, sheets[i].v);   // m7h: the corotational model's rotations for this step
			if (!sheets[i].dyn.Prepare(dt, sheets[i].v, sheetFaceMass[i], sheets[i].triangles, error)) return false;
			sheets[i].dyn.Predict(dt, sheets[i].v, sheetFaceRhs[i], v1star[i]);
		}
		return true;
	};
	const bool viscousFirst = viscous && options_.momentumStages <= 1;
	if (viscousFirst) {
		// m7m: the coupled sheets' prediction before the viscous solve (whose unknowns they are), from the
		// stage's face velocities with gravity (the viscous solve leaves the faces they close unchanged).
		if (coupledSheets) {
			MacField sg = s1;
			addGravity(sg, 1);
			if (!predictSheets(sg)) return false;
		}
		if (!viscousStep(s1, w1star, 1.0, nullptr, nullptr, coupledSheets ? &v1star : nullptr)) return false;
	} else addGravity(s1, 1);
	t0 = Now();
	stats.momentum += t0 - t1;
	// The step's last projection leaves cut faces narrower than minTransportFraction invalid
	// (replaced by extrapolation before the next step transports them); the
	// first stage's keeps every updated face for the second stage.
	PressureOptions po = WithJump(options_.momentumStages <= 1 ? FinalPressure() : options_.pressure, dt, 1.0);
	if (!stepDrops_.empty()) ImposeSources(s1, nullptr, time_, dt, true);   // M9: the step's new drops
	if (coupledSheets) {
		if (!viscousFirst && !predictSheets(s1)) return false;
		if (!ProjectCoupled(s1, po, w1star, v1star, impulse1, sheetImp1, stats.pressure, error)) return false;
	} else if (hasBodies) {
		if (!ProjectBodies(s1, po, w1star, impulse1, stats.pressure, error)) return false;
	} else if (!Project(g, phi, fraction, sheetSolid, po, {}, s1, q_, valid, stats.pressure, pool, error, scratch)) return false;
	t1 = Now();
	stats.project += t1 - t0;
	if (options_.momentumStages <= 1) {
		std::swap(u, s1);   // the step-start field's arrays go back to the scratch with s1Field
		if (coupledSheets) sheetUpdate(v1star, sheetImp1, 1.0, sheetNew);
		if (hasBodies)
			for (std::size_t i = 0; i < bodies.size(); ++i) {
				bodyImpulse[i] = impulse1[i];
				if (viscous) for (int m = 0; m < 6; ++m) bodyImpulse[i][std::size_t(m)] += viscousImpulse[i][std::size_t(m)];
				if (!bodies[i].Coupled()) continue;
				BodyCoupling c(g, geometry_.Faces()[i], bodies[i], setup_.density, true);
				const Vec6 dw = c.InverseMass(impulse1[i]);
				Vec6 w = w1star[i];
				for (int m = 0; m < 6; ++m) w[std::size_t(m)] += dw[std::size_t(m)];
				SetBodyVelocity(i, w);
			}
	} else {
		ExtrapolateVelocity(g, s1, valid, options_.extrapolationLayers, 0, pool);
		ScratchField s2Field(scratch);
		MacField& s2 = s2Field.field;
		s2Field.Room(g);
		if (weno) {
			LimitedAdvectionStage(g, s1, dt, s2, pool, scratch);
			for (int a = 0; a < 3; ++a) if (g.n[a] > 1) {
				std::vector<double>& x = s2.u[a];
				const std::vector<double>& x0 = un.u[a];
				ForRows(pool, x.size(), 16384, [&](std::size_t c0, std::size_t c1) { for (std::size_t c = c0; c < c1; ++c) x[c] = 0.5*x0[c] + 0.5*x[c]; });
			}
		} else {
			MacField mid;
			mid.Resize(g);
			for (int a = 0; a < 3; ++a) for (std::size_t c = 0; c < mid.u[a].size(); ++c) mid.u[a][c] = 0.5*(un.u[a][c] + s1.u[a][c]);
			AdvectFieldAlong(g, un, mid, dt, options_.momentum, s2, pool);
		}
		s1Field.Release();   // its last use (its arrays serve the second projection)
		// Bodies: w*2 = w*1 + M^-1 I1 / 2 for coupled bodies under Heun (the midpoint scheme: w*1).
		std::vector<Vec6> w2star = w1star;
		if (hasBodies)
			for (std::size_t i = 0; i < bodies.size(); ++i) {
				if (!bodies[i].Coupled() || !weno) continue;
				BodyCoupling c(g, geometry_.Faces()[i], bodies[i], setup_.density, true);
				Vec6 half = impulse1[i];
				for (double& x : half) x *= 0.5;
				const Vec6 dw = c.InverseMass(half);
				for (int m = 0; m < 6; ++m) w2star[i][std::size_t(m)] += dw[std::size_t(m)];
			}
		// m7e: coupled sheets likewise, V*2 = V*1 + S^-1 I1 / 2 (Heun) or V*1 (midpoint).
		std::vector<std::vector<double>> v2star = v1star;
		if (coupledSheets && weno) sheetUpdate(v1star, sheetImp1, 0.5, v2star);
		if (viscous) {
			// Heun: s2 holds q1 / 2 already (through s1); the midpoint scheme none.
			ScratchArray<double> halfArray(scratch, weno ? q_ : none);
			std::vector<double>& half = halfArray.v;
			if (weno) for (double& x : half) x *= 0.5;
			if (!viscousStep(s2, w2star, weno ? 0.5 : 1.0, weno ? &half : nullptr, weno && hasBodies ? &impulse1 : nullptr,
				coupledSheets ? &v2star : nullptr)) return false;
		} else addGravity(s2, weno ? 0.5 : 1.0);
		if (!stepDrops_.empty()) ImposeSources(s2, nullptr, time_, dt, true);   // M9
		t0 = Now();
		stats.momentum += t0 - t1;
		// The step's pressure impulse is q1/2 + q2 (Heun) or q2 (midpoint);
		// q2 starts from q1/2 (Heun) or q1.
		const ScratchArray<double> q1Array(scratch, q_);
		const std::vector<double>& q1 = q1Array.v;
		for (double& x : q_) x *= weno ? 0.5 : 1.0;
		po = WithJump(FinalPressure(), dt, weno ? 0.5 : 1.0);
		po.warmStart = true;
		PressureStats second;
		if (hasBodies || coupledSheets) {
			if (coupledSheets) { if (!ProjectCoupled(s2, po, w2star, v2star, impulse2, sheetImp2, second, error)) return false; }
			else if (!ProjectBodies(s2, po, w2star, impulse2, second, error)) return false;
			// m7e: the coupled sheets' new velocities V*2 + S^-1 I2 (their impulse: SheetDynamics::ApplyS below).
			if (coupledSheets) sheetUpdate(v2star, sheetImp2, 1.0, sheetNew);
			// The step's impulse: I1 / 2 + I2 (Heun) or I2 (midpoint), and the viscous
			// impulse; new velocities w*2 + M^-1 I2 (w*2 already holds the viscous part).
			for (std::size_t i = 0; i < bodies.size(); ++i) {
				Vec6 I = impulse2[i];
				if (weno) for (int m = 0; m < 6; ++m) I[std::size_t(m)] += 0.5*impulse1[i][std::size_t(m)];
				if (viscous) for (int m = 0; m < 6; ++m) I[std::size_t(m)] += viscousImpulse[i][std::size_t(m)];
				bodyImpulse[i] = I;
				if (!bodies[i].Coupled()) continue;
				BodyCoupling c(g, geometry_.Faces()[i], bodies[i], setup_.density, true);
				const Vec6 dw = c.InverseMass(impulse2[i]);
				Vec6 w = w2star[i];
				for (int m = 0; m < 6; ++m) w[std::size_t(m)] += dw[std::size_t(m)];
				SetBodyVelocity(i, w);
			}
		} else if (!Project(g, phi, fraction, sheetSolid, po, {}, s2, q_, valid, second, pool, error, scratch)) return false;
		if (weno) for (std::size_t c = 0; c < q_.size(); ++c) q_[c] += 0.5*q1[c];
		stats.pressure.iterations += second.iterations;
		stats.pressure.residual = std::max(stats.pressure.residual, second.residual);
		stats.pressure.seconds += second.seconds;
		std::swap(u, s2);   // the step-start field's arrays go back to the scratch with s2Field
		t1 = t0;
	}
	if (coupledSheets) CloseUnwetted();   // m7g
	// Safeguard (not part of the validated model): valid face speeds above
	// speedLimit sqrt(2 |g| D) are clamped and counted (none in the robustness
	// sweep since m7a.2: docs/SIMULATION_SOLVER_CONTRACT.md section 13; invalid faces
	// are replaced by the extrapolation before any use); a non-finite state fails.
	{
		const double gn = std::sqrt(setup_.gravity[0]*setup_.gravity[0] + setup_.gravity[1]*setup_.gravity[1] +
			setup_.gravity[2]*setup_.gravity[2]);
		const double u0 = std::sqrt(setup_.initialVelocity[0]*setup_.initialVelocity[0] + setup_.initialVelocity[1]*setup_.initialVelocity[1] +
			setup_.initialVelocity[2]*setup_.initialVelocity[2]);
		const double limit = options_.speedLimit*std::max(std::sqrt(2*gn*depth_), u0);
		// Each face's clamp is its own; the counts are integers (in parallel chunks, the same result).
		bool finite = true;
		for (int a = 0; a < 3; ++a) {
			std::vector<double>& f = u.u[a];
			const std::vector<std::uint8_t>& ok = valid[a];
			constexpr std::size_t Grain = 16384;
			std::vector<std::size_t> clamped(Cloth::Chunks(f.size(), Grain), 0);
			std::vector<std::uint8_t> bad(clamped.size(), 0);
			Cloth::ParallelFor(pool, clamped.size(), [&](std::size_t ch) {
				for (std::size_t c = ch*Grain; c < std::min(f.size(), (ch + 1)*Grain); ++c) {
					double& x = f[c];
					if (!std::isfinite(x)) { bad[ch] = 1; continue; }
					if (limit > 0 && ok[c] && std::fabs(x) > limit) { x = x > 0 ? limit : -limit; ++clamped[ch]; }
				}
			});
			for (std::size_t ch = 0; ch < clamped.size(); ++ch) { stats.clamped += clamped[ch]; finite = finite && !bad[ch]; }
		}
		if (finite) finite = MaxRows(pool, phi.size(), 16384, [&](std::size_t a, std::size_t b) {
			for (std::size_t c = a; c < b; ++c) if (!std::isfinite(phi[c])) return 1.0;
			return 0.0;
		}) == 0;
		if (!finite) { error = "the liquid simulation diverged (non-finite velocity or level set) at step " + std::to_string(steps + 1); return false; }
		clampedFaces += stats.clamped;
		clampedSteps += stats.clamped > 0;
	}
	lastDt_ = dt;
	++steps;
	if (!sheets.empty()) AccumulateSheetImpulse();
	if (coupledSheets) {
		// m7e: the coupled sheets' new velocities, elastic positions and the step's impulse;
		// their closed faces carry the new velocity into the next step's transport.
		for (std::size_t i = 0; i < sheets.size(); ++i) {
			if (!sheets[i].Coupled()) continue;
			LiquidSheet& sh = sheets[i];
			// The impulse on the sheet itself: S V_new - (M v + dt (f0 - K (xe - x0))), its
			// momentum change in the linearised step beyond its own forces (the pressure's
			// impulse and the exchange with the liquid on its faces).
			std::vector<double> sv, rhs;
			sh.dyn.ApplyS(dt, sheetNew[i], sv);
			sh.dyn.Rhs(dt, sh.v, rhs);
			V3 total{{0, 0, 0}};
			for (std::size_t q = 0; q < sh.dyn.Vertices(); ++q) {
				if (sh.dyn.fixed[q]) continue;
				for (int a = 0; a < 3; ++a) {
					const std::size_t k = 3*q + std::size_t(a);
					const double I = sv[k] - rhs[k];
					sheetImpulse[i][k] += I;
					total[std::size_t(a)] += I;
				}
			}
			const std::size_t at = sheetHistory[i].size();
			sheetHistory[i].resize(at + 3*sh.dyn.Vertices(), 0.0);
			for (std::size_t q = 0; q < sh.dyn.Vertices(); ++q)
				if (!sh.dyn.fixed[q]) for (int a = 0; a < 3; ++a) sheetHistory[i][at + 3*q + std::size_t(a)] = sv[3*q + std::size_t(a)] - rhs[3*q + std::size_t(a)];
			sheetStepImpulse[i] = total;
			std::vector<double> end = sh.dyn.xe;   // the step's end (the diagnostics below)
			for (std::size_t k = 0; k < end.size(); ++k) end[k] += dt*sheetNew[i][k];
			if (sh.dyn.Corotated()) {
				// m7k: the partner's own step (cloth.shell) takes this step's impulse in binary32, with its
				// own state's rotations and without the face liquid; the copy's velocities are the ones
				// that step gives (SheetDynamics::Replay), so the two stay equal to the rounding of their
				// own arithmetic.  They differ from the step's by the binary32 rounding of the impulse.
				// Kept at the step's own unrounded velocities (m7h-m7j), the copies parted by the rounding
				// of each step's impulse, which the rotations fitted from the states fed back (M7i: up to
				// 0.67 m/s within a macro step at a light free edge).
				std::vector<double> step(sheetHistory[i].begin() + std::ptrdiff_t(at), sheetHistory[i].end());
				for (double& x : step) x = static_cast<double>(static_cast<float>(x));
				std::copy(step.begin(), step.end(), sheetHistory[i].begin() + std::ptrdiff_t(at));
				// m7h: how far the elements turned beyond the step's predicted rotations (the corotational
				// model's remaining rotation error) and m7j: the linearisation's own error in the step
				// (LinearisationCorrection); diagnostics, never change results.  With the step's own
				// operator (the face liquid's mass in it): before the replay.
				sh.dyn.rotationLag = std::max(sh.dyn.rotationLag, sh.dyn.elements.Deviation(sh.dyn.x0, end, pool));
				sh.dyn.linearisationError = std::max(sh.dyn.linearisationError, LinearisationCorrection(sh.dyn, sh.triangles, dt, end, pool));
				if (!sh.dyn.Replay(dt, sh.v, step, sh.triangles, sheetNew[i], error)) return false;
			}
			sh.v = sheetNew[i];
			for (std::size_t k = 0; k < sh.v.size(); ++k) sh.dyn.xe[k] += dt*sh.v[k];
			// The geometry follows the linearised step's positions (it drifted with the step-start
			// velocity); the next step's closing sweeps the difference (SweepSheetCells).
			// Record the pre-update positions where sheetFaces_/barrier_ remain closed so checkpoint
			// restore rebuilds the identical pre-sweep barrier before the next step sweeps it.
			if (sh.x != sh.dyn.xe) sh.xClosed = sh.x;
			else sh.xClosed.clear();
			sh.x = sh.dyn.xe;
		}
		SheetCrossingVelocities(sheets, sheetNew, sheetFaces_);
	}
	if (hasBodies) {
		for (std::size_t i = 0; i < bodies.size(); ++i)
			for (int m = 0; m < 6; ++m) bodyAccumulated[i][std::size_t(m)] += bodyImpulse[i][std::size_t(m)];
		if (audit) {
			AuditWalls();
			if (viscous) for (int a = 0; a < 3; ++a) wallImpulse[std::size_t(a)] += viscousWallImpulse[std::size_t(a)];
		}
	}
	time_ += dt;
	stats.project += Now() - t1;
	return true;
}

// ------------------------------------------------------------------ sources and drains (M9)

namespace {
std::uint64_t SourceMix(std::uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30))*0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27))*0x94D049BB133111EBull;
	return x ^ (x >> 31);
}
// A number in [0, 1) that is a function of its four arguments only (splitmix64 chained; no state).
double SourceUnit(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d)
{
	std::uint64_t x = SourceMix(a);
	x = SourceMix(x ^ b);
	x = SourceMix(x ^ c);
	x = SourceMix(x ^ d);
	return double(x >> 11)*(1.0/9007199254740992.0);
}
constexpr double SourcePi = 3.14159265358979323846;
}

double LiquidSource::Distance(const V3& x) const
{
	const V3 d{{x[0] - center[0], x[1] - center[1], x[2] - center[2]}};
	if (type == Type::Sphere) return std::sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]) - radius;
	if (type == Type::Cylinder) {
		const double along = d[0]*axis[0] + d[1]*axis[1] + d[2]*axis[2];
		const V3 r{{d[0] - along*axis[0], d[1] - along*axis[1], d[2] - along*axis[2]}};
		const double qr = std::sqrt(r[0]*r[0] + r[1]*r[1] + r[2]*r[2]) - radius, qa = std::fabs(along) - 0.5*height;
		return std::sqrt(std::max(qr, 0.0)*std::max(qr, 0.0) + std::max(qa, 0.0)*std::max(qa, 0.0)) + std::min(std::max(qr, qa), 0.0);
	}
	double outside = 0, inside = -1e300;
	for (int a = 0; a < 3; ++a) {
		const double p = R[std::size_t(a)]*d[0] + R[std::size_t(3 + a)]*d[1] + R[std::size_t(6 + a)]*d[2];   // R^T d
		const double q = std::fabs(p) - half[std::size_t(a)];
		outside += std::max(q, 0.0)*std::max(q, 0.0);
		inside = std::max(inside, q);
	}
	return std::sqrt(outside) + std::min(inside, 0.0);
}

double LiquidSource::Factor(double t) const
{
	if (schedule.size() < 2) return 1;
	const std::size_t n = schedule.size()/2;
	if (t <= schedule[0]) return schedule[1];
	if (t >= schedule[2*(n - 1)]) return schedule[2*(n - 1) + 1];
	for (std::size_t k = 0; k + 1 < n; ++k) {
		const double ta = schedule[2*k], tb = schedule[2*k + 2];
		if (t < tb) return schedule[2*k + 1] + (schedule[2*k + 3] - schedule[2*k + 1])*(t - ta)/(tb - ta);
	}
	return schedule[2*(n - 1) + 1];
}

double LiquidSource::MaxFactor() const
{
	if (schedule.size() < 2) return 1;
	double m = 0;
	for (std::size_t k = 1; k < schedule.size(); k += 2) m = std::max(m, schedule[k]);
	return m;
}

bool LiquidSource::Active(double t0, double dt) const
{
	const double tm = t0 + 0.5*dt;
	if (!(tm >= start && tm < end)) return false;
	return kind == Kind::Drain || speed*Factor(tm) > 0;
}

double LiquidSource::ExitArea() const
{
	if (type == Type::Sphere) return SourcePi*radius*radius;
	if (type == Type::Cylinder) {
		const double c = std::min(1.0, std::fabs(direction[0]*axis[0] + direction[1]*axis[1] + direction[2]*axis[2]));
		return SourcePi*radius*radius*c + 2*radius*height*std::sqrt(std::max(0.0, 1 - c*c));
	}
	double area = 0;
	for (int a = 0; a < 3; ++a) {
		const double along = std::fabs(direction[0]*R[std::size_t(a)] + direction[1]*R[std::size_t(3 + a)] + direction[2]*R[std::size_t(6 + a)]);
		area += 4*half[std::size_t((a + 1) % 3)]*half[std::size_t((a + 2) % 3)]*along;
	}
	return area;
}

double LiquidSource::Support() const
{
	if (type == Type::Sphere) return radius;
	if (type == Type::Cylinder) {
		const double c = std::min(1.0, std::fabs(direction[0]*axis[0] + direction[1]*axis[1] + direction[2]*axis[2]));
		return 0.5*height*c + radius*std::sqrt(std::max(0.0, 1 - c*c));
	}
	double e = 0;
	for (int a = 0; a < 3; ++a)
		e += std::fabs(direction[0]*R[std::size_t(a)] + direction[1]*R[std::size_t(3 + a)] + direction[2]*R[std::size_t(6 + a)])*half[std::size_t(a)];
	return e;
}

double LiquidSource::RegionVolume() const
{
	if (type == Type::Sphere) return 4.0/3.0*SourcePi*radius*radius*radius;
	if (type == Type::Cylinder) return SourcePi*radius*radius*height;
	return 8*half[0]*half[1]*half[2];
}

void LiquidSource::Bounds(V3& lo, V3& hi) const
{
	for (int w = 0; w < 3; ++w) {
		double e = radius;
		if (type == Type::Box) e = std::fabs(R[std::size_t(3*w)])*half[0] + std::fabs(R[std::size_t(3*w + 1)])*half[1] + std::fabs(R[std::size_t(3*w + 2)])*half[2];
		else if (type == Type::Cylinder)
			e = std::fabs(axis[std::size_t(w)])*0.5*height + radius*std::sqrt(std::max(0.0, 1 - axis[std::size_t(w)]*axis[std::size_t(w)]));
		lo[std::size_t(w)] = center[std::size_t(w)] - e;
		hi[std::size_t(w)] = center[std::size_t(w)] + e;
	}
}

void LiquidSource::DropsIn(std::size_t index, double t0, double t1, std::vector<std::pair<V3, double>>& out) const
{
	out.clear();
	if (!Drops() || !(dropPeriod > 0) || type != Type::Box) return;
	const double hi = std::min(t1, end);
	const double wx = 2*half[0]/dropsX, wz = 2*half[2]/dropsZ;
	for (int k = 0; k < dropsZ; ++k) for (int i = 0; i < dropsX; ++i) {
		const std::uint64_t col = std::uint64_t(i) + std::uint64_t(dropsX)*std::uint64_t(k);
		const double base = start + SourceUnit(index, col, 0x5EEDull, 0)*dropPeriod;
		if (!(base < hi)) continue;
		double m = std::max(0.0, std::ceil((t0 - base)/dropPeriod));
		for (;; m += 1) {
			const double ts = base + m*dropPeriod;
			if (ts < t0) continue;
			if (!(ts < hi)) break;
			const std::uint64_t mi = static_cast<std::uint64_t>(m);
			// The schedule's factor is the chance that a drop is released (rain that strengthens or eases).
			if (!(SourceUnit(index, col, mi, 4) < Factor(ts))) continue;
			const V3 l{{-half[0] + (i + 0.5)*wx + (SourceUnit(index, col, mi, 1) - 0.5)*std::max(0.0, wx - 2*dropRadius),
				(SourceUnit(index, col, mi, 3) - 0.5)*std::max(0.0, 2*half[1] - 2*dropRadius),
				-half[2] + (k + 0.5)*wz + (SourceUnit(index, col, mi, 2) - 0.5)*std::max(0.0, wz - 2*dropRadius)}};
			V3 x;
			for (int w = 0; w < 3; ++w)
				x[std::size_t(w)] = center[std::size_t(w)] + R[std::size_t(3*w)]*l[0] + R[std::size_t(3*w + 1)]*l[1] + R[std::size_t(3*w + 2)]*l[2];
			out.emplace_back(x, ts);
		}
	}
}

double LiquidSource::Nominal(std::size_t index, double t) const
{
	if (kind != Kind::Source) return 0;
	const double b = std::min(t, end);
	if (!(b > start)) return 0;
	if (Drops()) {
		std::vector<std::pair<V3, double>> drops;
		DropsIn(index, start, b, drops);
		return double(drops.size())*4.0/3.0*SourcePi*dropRadius*dropRadius*dropRadius;
	}
	// The integral of the piecewise-linear factor over [start, b] (held outside the table).
	double integral = 0;
	if (schedule.size() < 2) integral = b - start;
	else {
		const std::size_t n = schedule.size()/2;
		auto piece = [&](double ta, double tb) {   // trapezoid on [ta, tb] clipped to [start, b]: exact for the linear pieces
			const double a0 = std::max(ta, start), b0 = std::min(tb, b);
			if (b0 > a0) integral += 0.5*(Factor(a0) + Factor(b0))*(b0 - a0);
		};
		piece(-1e300, schedule[0]);
		for (std::size_t k = 0; k + 1 < n; ++k) piece(schedule[2*k], schedule[2*k + 2]);
		piece(schedule[2*(n - 1)], 1e300);
	}
	return ExitArea()*speed*integral;
}

void LiquidModel::ApplySources(double t0, double dt)
{
	stepDrops_.clear();
	const Grid& g = setup_.grid;
	const double band = 4*g.h;
	double before = -1;
	for (std::size_t i = 0; i < setup_.sources.size(); ++i) {
		const LiquidSource& s = setup_.sources[i];
		std::vector<std::pair<V3, double>> drops;
		V3 lo, hi;
		if (s.kind == LiquidSource::Kind::Source && s.Drops()) {
			s.DropsIn(i, t0, t0 + dt, drops);
			if (drops.empty()) continue;
			lo = hi = drops[0].first;
			for (const auto& d : drops) for (int a = 0; a < 3; ++a) {
				lo[std::size_t(a)] = std::min(lo[std::size_t(a)], d.first[std::size_t(a)] - s.dropRadius);
				hi[std::size_t(a)] = std::max(hi[std::size_t(a)], d.first[std::size_t(a)] + s.dropRadius);
			}
		} else {
			if (!s.Active(t0, dt)) { sourceActive[i] = 0; continue; }
			s.Bounds(lo, hi);
		}
		auto dist = [&](const V3& x) {
			if (drops.empty()) return s.Distance(x);
			double d = 1e300;
			for (const auto& p : drops) {
				const double dx = x[0] - p.first[0], dy = x[1] - p.first[1], dz = x[2] - p.first[2];
				d = std::min(d, std::sqrt(dx*dx + dy*dy + dz*dz) - s.dropRadius);
			}
			return d;
		};
		int c0[3], c1[3];
		for (int a = 0; a < 3; ++a) {
			c0[a] = std::max(0, int(std::floor((lo[std::size_t(a)] - band - g.origin[std::size_t(a)])/g.h)));
			c1[a] = std::min(g.n[a] - 1, int(std::floor((hi[std::size_t(a)] + band - g.origin[std::size_t(a)])/g.h)));
		}
		if (c0[0] > c1[0] || c0[1] > c1[1] || c0[2] > c1[2]) continue;
		if (before < 0) before = Volume();
		const bool source = s.kind == LiquidSource::Kind::Source;
		// A continuous source leaves the level set beyond its exit plane alone (the jet that left it): its
		// distance there would widen the accelerating, thinning jet back to the region's width each step
		// and so pump liquid through the exit (measured: 22% above the nominal flux at a 2.7-cell nozzle).
		const double exit = drops.empty() && source ? s.Support() : 1e300;
		for (int k = c0[2]; k <= c1[2]; ++k) for (int j = c0[1]; j <= c1[1]; ++j) for (int ii = c0[0]; ii <= c1[0]; ++ii) {
			const std::size_t c = g.C(ii, j, k);
			const V3 x = g.CellCentre(ii, j, k);
			const double d = dist(x);
			if (source && d > 0 && (x[0] - s.center[0])*s.direction[0] + (x[1] - s.center[1])*s.direction[1] + (x[2] - s.center[2])*s.direction[2] > exit)
				continue;
			phi[c] = source ? std::min(phi[c], d) : std::max(phi[c], -d);
		}
		if (options_.particles) {
			// Marker particles of the other side inside the region would undo the change.
			auto& ps = particles.Particles();
			ps.erase(std::remove_if(ps.begin(), ps.end(), [&](const MarkerParticles::Particle& p) {
				if ((source && p.sign < 0) || (!source && p.sign > 0)) return false;
				for (int a = 0; a < 3; ++a) if (p.x[std::size_t(a)] < lo[std::size_t(a)] || p.x[std::size_t(a)] > hi[std::size_t(a)]) return false;
				return dist(p.x) < 0;
			}), ps.end());
		}
		const double after = Volume(), delta = after - before;
		before = after;
		// The target gains the nominal volume (see LiquidModel.h sourceVolume): the measured refill
		// also replaces what the transport eroded inside the region, which the correction restores anyway.
		double accounted = delta;
		if (source && !drops.empty()) accounted = double(drops.size())*4.0/3.0*SourcePi*s.dropRadius*s.dropRadius*s.dropRadius;
		else if (source && sourceActive[i] != 0) accounted = s.Nominal(i, t0 + dt) - s.Nominal(i, t0);
		if (source && drops.empty()) sourceActive[i] = 1;
		targetVolume_ += accounted;
		sourceVolume[i] += source ? accounted : -accounted;
		sourceMeasured[i] += source ? delta : -delta;
		for (const auto& d : drops) stepDrops_.push_back({i, d.first, d.second});
	}
}

std::vector<double> LiquidModel::SourceState() const
{
	std::vector<double> out = sourceVolume;
	out.insert(out.end(), sourceMeasured.begin(), sourceMeasured.end());
	out.insert(out.end(), sourceActive.begin(), sourceActive.end());
	return out;
}

bool LiquidModel::SetSourceState(const std::vector<double>& state)
{
	const std::size_t n = setup_.sources.size();
	if (state.size() != 3*n) return false;
	sourceVolume.assign(state.begin(), state.begin() + std::ptrdiff_t(n));
	sourceMeasured.assign(state.begin() + std::ptrdiff_t(n), state.begin() + std::ptrdiff_t(2*n));
	sourceActive.assign(state.begin() + std::ptrdiff_t(2*n), state.end());
	return true;
}

void LiquidModel::ImposeSources(MacField& f, FaceMask* known, double t0, double dt, bool drops) const
{
	// `drops`: the step's new drops (before its projections); else the continuous sources (at the step's start:
	// held through the projections too, the nozzle's liquid was measured to hold back the stretching jet below it).

	const Grid& g = setup_.grid;
	for (std::size_t i = 0; i < setup_.sources.size(); ++i) {
		const LiquidSource& s = setup_.sources[i];
		if (s.kind != LiquidSource::Kind::Source) continue;
		std::vector<V3> centres;
		V3 lo, hi, vel;
		if (s.Drops() != drops) continue;
		if (s.Drops()) {
			for (const StepDrop& d : stepDrops_) if (d.source == i) centres.push_back(d.centre);
			if (centres.empty()) continue;
			lo = hi = centres[0];
			for (const V3& c : centres) for (int a = 0; a < 3; ++a) {
				lo[std::size_t(a)] = std::min(lo[std::size_t(a)], c[std::size_t(a)] - s.dropRadius);
				hi[std::size_t(a)] = std::max(hi[std::size_t(a)], c[std::size_t(a)] + s.dropRadius);
			}
			for (int a = 0; a < 3; ++a) vel[std::size_t(a)] = s.speed*s.direction[std::size_t(a)];
		} else {
			if (!s.Active(t0, dt)) continue;
			s.Bounds(lo, hi);
			const double v = s.speed*s.Factor(t0 + 0.5*dt);
			for (int a = 0; a < 3; ++a) vel[std::size_t(a)] = v*s.direction[std::size_t(a)];
		}
		auto inside = [&](const V3& x) {
			if (centres.empty()) return s.Distance(x) < 0;
			for (const V3& c : centres) {
				const double dx = x[0] - c[0], dy = x[1] - c[1], dz = x[2] - c[2];
				if (dx*dx + dy*dy + dz*dz < s.dropRadius*s.dropRadius) return true;
			}
			return false;
		};
		for (int a = 0; a < 3; ++a) {
			if (g.n[a] == 1) continue;
			const auto d = g.FaceDims(a);
			int f0[3], f1[3];
			for (int b = 0; b < 3; ++b) {
				const double shift = b == a ? 0.0 : 0.5;   // face centres: integer along a, half-integer across
				f0[b] = std::max(0, int(std::floor((lo[std::size_t(b)] - g.origin[std::size_t(b)])/g.h - shift)));
				f1[b] = std::min(d[b] - 1, int(std::ceil((hi[std::size_t(b)] - g.origin[std::size_t(b)])/g.h - shift)));
			}
			for (int k = f0[2]; k <= f1[2]; ++k) for (int j = f0[1]; j <= f1[1]; ++j) for (int ii = f0[0]; ii <= f1[0]; ++ii) {
				const std::size_t face = g.F(a, ii, j, k);
				if (!(fraction[std::size_t(a)][face] > 0) || !inside(g.FaceCentre(a, ii, j, k))) continue;
				f.u[std::size_t(a)][face] = vel[std::size_t(a)];
				if (known) (*known)[std::size_t(a)][face] = 1;
			}
		}
	}
}

// ------------------------------------------------------------------ bodies (m7b)

void LiquidModel::ResetBodyImpulses()
{
	bodyAccumulated.assign(bodies.size(), Vec6{{0, 0, 0, 0, 0, 0}});
}

double LiquidModel::BodySpeed() const
{
	double s = 0;
	for (const LiquidBody& b : bodies) {
		if (b.motion == BodyMotion::Prescribed) {
			double v = 0, a = 0, w = 0;
			for (int k = 0; k < 3; ++k) {
				v += b.v0[std::size_t(k)]*b.v0[std::size_t(k)];
				a += b.amplitude[std::size_t(k)]*b.amplitude[std::size_t(k)];
				w += b.spin[std::size_t(k)]*b.spin[std::size_t(k)];
			}
			s = std::max(s, std::sqrt(v) + std::sqrt(a)*2*3.14159265358979323846*b.frequency + std::sqrt(w)*b.shape.BoundingRadius());
		} else s = std::max(s, b.SurfaceSpeed());
	}
	return s;
}

std::vector<Vec6> LiquidModel::BodyVelocities() const
{
	std::vector<Vec6> w(bodies.size());
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		const V3 om = bodies[i].Omega();
		w[i] = {{bodies[i].state.v[0], bodies[i].state.v[1], bodies[i].state.v[2], om[0], om[1], om[2]}};
	}
	return w;
}

void LiquidModel::SetBodyVelocity(std::size_t i, const Vec6& w)
{
	LiquidBody& b = bodies[i];
	for (int a = 0; a < 3; ++a) b.state.v[std::size_t(a)] = w[std::size_t(a)];
	if (!b.free[3]) { b.state.pi = {{0, 0, 0}}; return; }
	const V3 wb = Rigid::ApplyT(Rigid::QMatrix(b.state.q), V3{{w[3], w[4], w[5]}});
	for (int a = 0; a < 3; ++a) b.state.pi[std::size_t(a)] = b.state.moments[std::size_t(a)]*wb[std::size_t(a)];
}

void LiquidModel::MoveBodies(double dt)
{
	for (LiquidBody& b : bodies) {
		if (b.motion == BodyMotion::Prescribed) {
			V3 x, v, w;
			Quat q;
			b.PrescribedAt(time_ + dt, x, q, v, w);
			b.state.x = x; b.state.q = q; b.state.v = v;
			const V3 wb = Rigid::ApplyT(Rigid::QMatrix(q), w);
			for (int a = 0; a < 3; ++a) b.state.pi[std::size_t(a)] = b.state.moments[std::size_t(a)]*wb[std::size_t(a)];
			continue;
		}
		for (int a = 0; a < 3; ++a) b.state.x[std::size_t(a)] += dt*b.state.v[std::size_t(a)];
		if (b.Coupled()) {
			if (b.free[3]) Rigid::FreeRotation(b.state, dt);
			continue;
		}
		// A kinematic port body: a constant angular velocity over the step.
		const V3 w = b.Omega();
		const double rate = std::sqrt(w[0]*w[0] + w[1]*w[1] + w[2]*w[2]);
		if (rate > 0) {
			const double half = 0.5*rate*dt, k = std::sin(half)/rate;
			b.state.q = Rigid::QMul(Quat{{std::cos(half), w[0]*k, w[1]*k, w[2]*k}}, b.state.q);
			Rigid::QNormalize(b.state.q);
			const V3 wb = Rigid::ApplyT(Rigid::QMatrix(b.state.q), w);
			for (int a = 0; a < 3; ++a) b.state.pi[std::size_t(a)] = b.state.moments[std::size_t(a)]*wb[std::size_t(a)];
		}
	}
}

void LiquidModel::UpdateBodyGeometry(bool extrapolate)
{
	if (bodies.empty()) return;
	if (!sheets.empty()) RestoreSheetFaces();
	geometry_.Update(bodies, solidNodes, fraction, openCells, pool_.get());
	if (!sheets.empty()) CloseSheetFaces();
	if (extrapolate) ExtrapolateEnclosed();
}

// ------------------------------------------------------------------ sheets (m7d)

void LiquidModel::ResetSheetImpulses()
{
	sheetImpulse.resize(sheets.size());
	for (std::size_t i = 0; i < sheets.size(); ++i) sheetImpulse[i].assign(3*sheets[i].Vertices(), 0.0);
	sheetHistory.assign(sheets.size(), {});
}

void LiquidModel::UpdateSheetGeometry(bool sweep)
{
	if (sheets.empty()) return;
	const std::vector<SheetCrossing> before = sweep && CoupledSheets() ? sheetFaces_ : std::vector<SheetCrossing>();
	RestoreSheetFaces();
	CloseSheetFaces();
	if (sweep && CoupledSheets()) SweepSheetCells(before);
}

void LiquidModel::RestoreSheetGeometry()
{
	if (sheets.empty()) return;
	std::vector<std::vector<double>> savedX(sheets.size());
	for (std::size_t i = 0; i < sheets.size(); ++i) {
		if (sheets[i].xClosed.size() == sheets[i].x.size() && !sheets[i].xClosed.empty()) {
			savedX[i] = std::move(sheets[i].x);
			sheets[i].x = std::move(sheets[i].xClosed);
		}
	}
	UpdateSheetGeometry(false);
	for (std::size_t i = 0; i < sheets.size(); ++i) {
		if (!savedX[i].empty()) {
			sheets[i].xClosed = std::move(sheets[i].x);
			sheets[i].x = std::move(savedX[i]);
		}
	}
}

void LiquidModel::MoveSheets(double dt)
{
	for (LiquidSheet& sh : sheets) {
		if (sh.motion == LiquidSheet::Motion::Prescribed) { sh.PrescribedAt(time_ + dt); continue; }
		for (std::size_t k = 0; k < sh.x.size(); ++k) sh.x[k] += dt*sh.v[k];
	}
}

void LiquidModel::RestoreSheetFaces()
{
	for (std::size_t i = 0; i < sheetFaces_.size(); ++i) fraction[sheetFaces_[i].axis][sheetFaces_[i].face] = sheetSaved_[i];
	sheetFaces_.clear();
	sheetSaved_.clear();
	sheetClosed_.clear();
	for (auto& w : sheetWall_) w.clear();
	// m7l: the sides of the cells beside the sheets before they move (SweepSheetCells).
	sidesBefore_.first.swap(barrier_.second.cells);
	sidesBefore_.second.swap(barrier_.second.side);
	barrier_.Clear();
}

void LiquidModel::CloseSheetFaces()
{
	for (LiquidSheet& sh : sheets) sh.xClosed.clear();
	FindSheetCrossings(setup_.grid, sheets, sheetFaces_, pool_.get());
	// m7i: a face beside a free edge that a solid already cuts is left to the solid (its closed part
	// moves with the solid).
	sheetFaces_.erase(std::remove_if(sheetFaces_.begin(), sheetFaces_.end(), [&](const SheetCrossing& c) {
		return !c.crossed && !(fraction[c.axis][c.face] == 1); }), sheetFaces_.end());
	sheetSaved_.resize(sheetFaces_.size());
	sheetClosed_.resize(sheetFaces_.size());
	for (std::size_t i = 0; i < sheetFaces_.size(); ++i) {
		SheetCrossing& c = sheetFaces_[i];
		double& f = fraction[c.axis][c.face];
		sheetSaved_[i] = f;
		// m7i: a face a free edge covers in part keeps the open fraction A (1 - c) (a face already
		// cut by a solid closes whole, as before).
		if (c.cover < 1 && !(f == 1)) c.cover = 1;
		f = c.cover < 1 ? f*(1 - c.cover) : 0.0;
		sheetClosed_[i] = f;
		if (f > 0 && c.Barrier()) {
			std::vector<std::uint8_t>& w = sheetWall_[std::size_t(c.axis)];
			if (w.empty()) w.assign(setup_.grid.Faces(c.axis), 0);
			w[c.face] = 1;
		}
	}
	BuildBarrier();
	if (steps == 0) PrepareTwoValued();   // m7l
}

void LiquidModel::PrepareTwoValued()
{
	// m7l: the level set a scene starts with is one-valued: where its liquid ends at a coupled sheet it
	// holds the distance to the sheet on both sides (a zero at the sheet that is no free surface).  Once,
	// before the first step, the cells beside the sheets take their own side's level set extended from
	// 2 h beyond the sheet's plane (ExtensionRecipe; deeper only) where they are wet, and at least 1.5 h
	// where they are dry with no wet cell within two steps on their side; the target volume is then
	// measured.  Left as it was, the two sides relaxed to their own level sets over the first steps
	// (the dry side's values rising away from the sheet, the wet side's falling), which the smoothed
	// volume measure read as a change of volume: the volume correction then moved the free surface
	// (a piston's acceleration 0.54% high, against 0.03% without the correction).
	if (twoValued_ || steps != 0 || barrier_.second.Empty() || phi.size() != setup_.grid.Cells()) return;
	twoValued_ = true;
	const Grid& g = setup_.grid;
	const LevelSetBarrier::Second& S = barrier_.second;
	const std::vector<double> old = phi;
	auto sideOf = [&](std::size_t cell) -> std::int32_t { const std::ptrdiff_t k = S.Slot(cell); return k < 0 ? 2 : S.side[std::size_t(k)]; };
	auto wetNear = [&](std::size_t c0) {
		std::vector<std::size_t> front{c0}, next;
		for (int depth = 0; depth < 2; ++depth) {
			next.clear();
			for (std::size_t c : front) {
				const int idx[3] = {int(c % std::size_t(g.n[0])), int((c/std::size_t(g.n[0])) % std::size_t(g.n[1])), int(c/(std::size_t(g.n[0])*std::size_t(g.n[1])))};
				for (int a = 0; a < 3; ++a) for (int side = 0; side < 2; ++side) {
					int f[3] = {idx[0], idx[1], idx[2]}, q[3] = {idx[0], idx[1], idx[2]};
					f[a] += side;
					q[a] += side ? 1 : -1;
					if (q[a] < 0 || q[a] >= g.n[a]) continue;
					const std::size_t face = g.F(a, f[0], f[1], f[2]);
					if (barrier_.Closed(a, face) || !(fraction[std::size_t(a)][face] > 0)) continue;
					const std::size_t n = g.C(q[0], q[1], q[2]);
					if (old[n] < 0) return true;
					next.push_back(n);
				}
			}
			front.swap(next);
		}
		return false;
	};
	for (std::size_t k = 0; k < S.cells.size(); ++k) {
		const std::int32_t own = S.side[k];
		if (own == 0) continue;
		const std::size_t cell = S.cells[k];
		if (old[cell] < 0) {
			const SheetCrossing& x = sheetFaces_[secondRef_[k]];
			const V3 centre = g.CellCentre(int(cell % std::size_t(g.n[0])), int((cell/std::size_t(g.n[0])) % std::size_t(g.n[1])),
				int(cell/(std::size_t(g.n[0])*std::size_t(g.n[1]))));
			LevelSetBarrier::Second r;
			r.start = {0};
			double reach = 0;
			if (ExtensionRecipe(g, centre, CrossingPoint(g, x), V3{{x.normal[0], x.normal[1], x.normal[2]}}, own > 0 ? 1 : -1, 2*g.h, own, sideOf, r, reach)) {
				r.start.push_back(std::uint32_t(r.term.size()));
				r.reach = {reach};
				phi[cell] = std::min(old[cell], r.Value(0, old));
			}
		} else if (!wetNear(cell)) phi[cell] = std::max(old[cell], 1.5*g.h);
	}
	targetVolume_ = Volume();
}

void LiquidModel::BuildBarrier()
{
	// m7f: the faces of the implicitly coupled sheets are not read across by the level set's
	// stencils (LiquidLevelSet.h LevelSetBarrier).  Other sheets keep m7d's stencils and guards.
	// m7l: the level set is two-valued at them.  The cells within a stencil's reach of a closed face
	// along its axis (offsets -3..2 of the face) are the band; each is on one side of every crossing
	// whose line holds it (in front of the crossed triangle or behind it); a cell given two sides (a
	// fold, two sheets) has none.  The band cells' second value is the other side's level set
	// extended to them along the normal of the nearest such crossing (ExtensionRecipe, from 1.5 h
	// beyond its plane).
	std::vector<std::int32_t> slots = std::move(barrier_.second.slotOf);   // its array reused (refilled below)
	barrier_.Clear();
	secondRef_.clear();
	if (!CoupledSheets()) return;
	const Grid& g = setup_.grid;
	const double h = g.h;
	std::array<std::vector<std::pair<std::size_t, std::uint8_t>>,3> faces;
	struct Candidate { std::size_t cell; double dist2; std::uint32_t crossing; std::int32_t side; };
	std::vector<Candidate> candidates;
	for (std::size_t k = 0; k < sheetFaces_.size(); ++k) {
		const SheetCrossing& c = sheetFaces_[k];
		if (!sheets[c.sheet].Coupled() || !c.Barrier()) continue;   // m7i: a face mostly open is read across
		faces[std::size_t(c.axis)].emplace_back(c.face, std::uint8_t(1));
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const int fa = idx[c.axis];
		const V3 p = CrossingPoint(g, c);
		const std::int32_t label = std::int32_t(c.sheet) + 1;
		for (int t = fa - 3; t <= fa + 2; ++t) {
			if (t < 0 || t >= g.n[c.axis]) continue;
			int q[3] = {idx[0], idx[1], idx[2]};
			q[c.axis] = t;
			const V3 x = g.CellCentre(q[0], q[1], q[2]);
			double d2 = 0;
			for (int a = 0; a < 3; ++a) d2 += (x[a] - p[a])*(x[a] - p[a]);
			// The plus cells (t >= fa) are in front of the triangle when its normal points along +axis.
			const bool front = (t >= fa) == (c.normal[c.axis] >= 0);
			candidates.push_back({g.C(q[0], q[1], q[2]), d2, std::uint32_t(k), front ? label : -label});
		}
	}
	std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
		return a.cell != b.cell ? a.cell < b.cell : a.dist2 != b.dist2 ? a.dist2 < b.dist2 : a.crossing < b.crossing; });
	LevelSetBarrier::Second second;
	for (std::size_t i = 0; i < candidates.size();) {
		std::size_t j = i;
		bool single = true;
		for (; j < candidates.size() && candidates[j].cell == candidates[i].cell; ++j) single = single && candidates[j].side == candidates[i].side;
		second.cells.push_back(candidates[i].cell);
		second.side.push_back(single ? candidates[i].side : 0);
		secondRef_.push_back(candidates[i].crossing);   // the nearest crossing
		i = j;
	}
	const std::size_t nb = second.cells.size();
	second.slotOf = std::move(slots);
	second.IndexSlots(g.Cells());
	second.valid.assign(nb, 0);
	second.reach.assign(nb, 0.0);
	second.start.assign(nb + 1, 0);
	auto sideOf = [&](std::size_t cell) -> std::int32_t {
		const std::ptrdiff_t k = second.Slot(cell);
		return k < 0 ? 2 : second.side[std::size_t(k)];
	};
	second.dryStart.assign(nb + 1, 0);
	second.dryLevel = 0.25*h;
	for (std::size_t k = 0; k < nb; ++k) {
		second.start[k] = std::uint32_t(second.term.size());
		second.dryStart[k] = std::uint32_t(second.dry.size());
		const std::int32_t own = second.side[k];
		if (own == 0) continue;
		{
			// The dry-side test (LevelSetBarrier::Second): the other side's cells of the trilinear stencil at
			// the foot of the cell's centre on the crossing's plane (moved a quarter cell to that side).
			const SheetCrossing& c = sheetFaces_[secondRef_[k]];
			const std::size_t cell = second.cells[k];
			const V3 x = g.CellCentre(int(cell % std::size_t(g.n[0])), int((cell/std::size_t(g.n[0])) % std::size_t(g.n[1])),
				int(cell/(std::size_t(g.n[0])*std::size_t(g.n[1]))));
			const V3 p = CrossingPoint(g, c);
			const double tgt = own > 0 ? -1.0 : 1.0;
			double dd = 0;
			for (int a = 0; a < 3; ++a) dd += (x[a] - p[a])*c.normal[a];
			V3 foot;
			for (int a = 0; a < 3; ++a) foot[a] = x[a] - dd*c.normal[a] + tgt*0.25*h*c.normal[a];
			Weight w[8];
			int nw = 0;
			TrilinearWeights(g, foot, 1, w, nw);
			for (int q = 0; q < nw; ++q) {
				const Weight& e = w[q];
				const V3 y = g.CellCentre(int(e.first % std::size_t(g.n[0])), int((e.first/std::size_t(g.n[0])) % std::size_t(g.n[1])),
					int(e.first/(std::size_t(g.n[0])*std::size_t(g.n[1]))));
				double dy = 0;
				for (int a = 0; a < 3; ++a) dy += (y[a] - p[a])*c.normal[a];
				const std::int32_t s = sideOf(e.first);
				if (tgt*dy > 0 && (s == 2 || s == -own)) second.dry.push_back(std::uint32_t(e.first));
			}
			std::sort(second.dry.begin() + std::ptrdiff_t(second.dryStart[k]), second.dry.end());
			second.dry.erase(std::unique(second.dry.begin() + std::ptrdiff_t(second.dryStart[k]), second.dry.end()), second.dry.end());
		}
		const SheetCrossing& c = sheetFaces_[secondRef_[k]];
		const std::size_t cell = second.cells[k];
		const V3 x = g.CellCentre(int(cell % std::size_t(g.n[0])), int((cell/std::size_t(g.n[0])) % std::size_t(g.n[1])),
			int(cell/(std::size_t(g.n[0])*std::size_t(g.n[1]))));
		const int target = own > 0 ? -1 : 1;
		double reach = 0;
		if (ExtensionRecipe(g, x, CrossingPoint(g, c), V3{{c.normal[0], c.normal[1], c.normal[2]}}, target, 1.5*h, -own, sideOf, second, reach)) {
			second.valid[k] = 1;
			second.reach[k] = reach;
		}
	}
	second.start[nb] = std::uint32_t(second.term.size());
	second.dryStart[nb] = std::uint32_t(second.dry.size());
	barrier_.Build(g, faces, std::move(second));
}

void LiquidModel::ClearSheetVelocity(MacField& solid)
{
	for (int a = 0; a < 3; ++a) {
		if (solid.u[a].size() != setup_.grid.Faces(a)) solid.u[a].assign(setup_.grid.Faces(a), 0.0);
		for (std::size_t f : sheetTouched_[a]) solid.u[a][f] = 0;
		sheetTouched_[a].clear();
	}
}

void LiquidModel::SetSheetVelocity(MacField& solid)
{
	for (const SheetCrossing& c : sheetFaces_) {
		solid.u[c.axis][c.face] = c.velocity;
		sheetTouched_[c.axis].push_back(c.face);
	}
}

void LiquidModel::AccumulateSheetImpulse()
{
	// A closed face of axis a between cells L (minus side) and R: rho h^3 (q_L - q_R) e_a
	// on the sheet (q = 0 in air), spread to the crossed triangle's vertices.
	const Grid& g = setup_.grid;
	const double scale = setup_.density*g.h*g.h*g.h;
	for (V3& x : sheetStepImpulse) x = {{0, 0, 0}};
	for (const SheetCrossing& c : sheetFaces_) {
		if (sheets[c.sheet].Coupled()) continue;   // m7e: their impulse comes from the coupled solve
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const std::size_t R = g.C(idx[0], idx[1], idx[2]);
		--idx[c.axis];
		const std::size_t L = g.C(idx[0], idx[1], idx[2]);
		const double imp = scale*(q_[L] - q_[R]);
		const LiquidSheet& sh = sheets[c.sheet];
		std::vector<double>& acc = sheetImpulse[c.sheet];
		for (int m = 0; m < 3; ++m) acc[3*std::size_t(sh.triangles[3*std::size_t(c.triangle) + std::size_t(m)]) + std::size_t(c.axis)] += c.w[m]*imp;
		sheetStepImpulse[c.sheet][std::size_t(c.axis)] += imp;
	}
	// m7m: the viscous impulse on sheets that are not coupled (a coupled sheet's is in its step's impulse).
	if (setup_.viscosity > 0)
		for (std::size_t i = 0; i < sheets.size() && i < sheetViscousImpulse.size(); ++i) {
			if (sheets[i].Coupled() || sheetViscousImpulse[i].size() != sheetImpulse[i].size()) continue;
			for (std::size_t k = 0; k < sheetViscousImpulse[i].size(); ++k) {
				sheetImpulse[i][k] += sheetViscousImpulse[i][k];
				sheetStepImpulse[i][k % 3] += sheetViscousImpulse[i][k];
			}
		}
}

void LiquidModel::CountSheetCrossings(const std::vector<double>& phiStart, const std::vector<SheetCrossing>& facesBefore)
{
	// m7g: a through-sheet measure for any scene (an open sheet has no inside, so liquid on its
	// two sides is not defined).  Liquid reaches a cell through its faces: a cell that turns wet
	// in a step had a wet neighbour across an open face at the step's start, or a coupled sheet
	// swept over it (it changed sides with the sheet).  A cell that turned wet otherwise, with a
	// neighbour wet at the start across a face a coupled sheet closes (now or at the start), is
	// liquid that would have passed the sheet; one with no wet neighbour at all is an artefact of
	// the level set's corrections.  Both are counted before the guard holds them.
	const Grid& g = setup_.grid;
	ScratchArray<std::uint8_t> sweptArray(&scratch_, g.Cells(), 0);
	std::vector<std::uint8_t>& swept = sweptArray.v;
	for (std::size_t c : sweptCells_) swept[c] = 1;
	std::array<std::vector<std::uint8_t>,3> sheetFace;
	for (const std::vector<SheetCrossing>* list : {&facesBefore, static_cast<const std::vector<SheetCrossing>*>(&sheetFaces_)})
		for (const SheetCrossing& c : *list) {
			if (!sheets[c.sheet].Coupled() || !c.Barrier()) continue;   // m7i: a face mostly open feeds
			if (sheetFace[std::size_t(c.axis)].empty()) sheetFace[std::size_t(c.axis)].assign(g.Faces(c.axis), 0);
			sheetFace[std::size_t(c.axis)][c.face] = 1;
		}
	const double cell = g.h*g.h*g.h;
	for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
		const std::size_t c = g.C(i, j, k);
		if (!(phiStart[c] >= 0) || !(phi[c] < 0) || swept[c]) continue;
		bool fed = false, across = false;
		for (int a = 0; a < 3 && !fed; ++a) for (int side = 0; side < 2; ++side) {
			int f[3] = {i, j, k}, nb[3] = {i, j, k};
			f[a] += side;
			nb[a] += side ? 1 : -1;
			if (nb[a] < 0 || nb[a] >= g.n[a] || !(phiStart[g.C(nb[0], nb[1], nb[2])] < 0)) continue;
			const std::size_t face = g.F(a, f[0], f[1], f[2]);
			const bool closedBySheet = !sheetFace[std::size_t(a)].empty() && sheetFace[std::size_t(a)][face];
			if (closedBySheet) across = true;
			else if (fraction[std::size_t(a)][face] > 0 && !SheetWall(a, face)) { fed = true; break; }
		}
		if (fed) continue;
		if (across) { ++sheetCrossedCells; sheetCrossedVolume += std::min(1.0, std::max(0.0, 0.5 - phi[c]/g.h))*cell; }
		else ++sheetUnfedCells;
	}
}

long long LiquidModel::SheetBarrierHoles(long long* unjudged) const
{
	if (unjudged) *unjudged = 0;
	const Grid& g = setup_.grid;
	std::array<std::vector<std::uint8_t>,3> closed;
	for (const SheetCrossing& c : sheetFaces_) {
		if (closed[std::size_t(c.axis)].empty()) closed[std::size_t(c.axis)].assign(g.Faces(c.axis), 0);
		closed[std::size_t(c.axis)][c.face] = 1;
	}
	long long holes = -1;
	for (std::size_t s = 0; s < sheets.size(); ++s) {
		const LiquidSheet& sh = sheets[s];
		if (!sh.Coupled()) continue;
		// The boundary: edges of one triangle.  Every boundary vertex must be pinned.
		std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
		for (std::size_t t = 0; t + 2 < sh.triangles.size(); t += 3)
			for (int a = 0; a < 3; ++a) {
				const std::uint32_t p = sh.triangles[t + std::size_t(a)], q = sh.triangles[t + std::size_t((a + 1) % 3)];
				++edges[{std::min(p, q), std::max(p, q)}];
			}
		std::vector<std::uint8_t> rim(sh.Vertices(), 0);
		for (const auto& e : edges) if (e.second == 1) rim[e.first.first] = rim[e.first.second] = 1;
		bool pinned = true;
		for (std::size_t q = 0; q < rim.size(); ++q) if (rim[q] && !(q < sh.dyn.fixed.size() && sh.dyn.fixed[q])) pinned = false;
		if (!pinned) continue;
		if (holes < 0) holes = 0;
		// Sides: the two cells of each closed face of an interior triangle (no rim vertex), front
		// (+, along the triangle's normal) or back (-); a cell given both (a fold) is left out.  The
		// fill may also pass through those cells' face neighbours (unlabelled): a gap in the closed
		// faces lies between such cells.  Reaching a back cell without crossing a closed face is a
		// path of open faces through the sheet.
		// M9: a face's two cells take sides only when the segment between their centres crosses the
		// sheet once (counted against the crossed triangle's one-ring): where a sagging sheet's lowest
		// point lies within a cell of a lattice line, a segment crosses it twice, both cells are on the
		// same side and the crossed triangle's normal named one of them wrongly (862 "holes" in the
		// rain-staged cascade showcase, then named monsoon: no path through the sheet, the check
		// misjudging such faces; the faces stay closed).  Rim
		// triangles' faces crossed once mark a cell they contradict as both (they label no cell).
		std::vector<std::vector<std::uint32_t>> around(sh.Vertices());
		for (std::size_t t = 0; 3*t + 2 < sh.triangles.size(); ++t)
			for (int a = 0; a < 3; ++a) around[sh.triangles[3*t + std::size_t(a)]].push_back(std::uint32_t(t));
		auto hits = [&](const V3& p, const V3& q, std::uint32_t t) {
			const std::uint32_t* v = &sh.triangles[3*std::size_t(t)];
			const double* A = &sh.x[3*std::size_t(v[0])];
			const double* B = &sh.x[3*std::size_t(v[1])];
			const double* C = &sh.x[3*std::size_t(v[2])];
			const double e1[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]}, e2[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
			const double d[3] = {q[0] - p[0], q[1] - p[1], q[2] - p[2]};
			const double hv[3] = {d[1]*e2[2] - d[2]*e2[1], d[2]*e2[0] - d[0]*e2[2], d[0]*e2[1] - d[1]*e2[0]};
			const double det = e1[0]*hv[0] + e1[1]*hv[1] + e1[2]*hv[2];
			if (!(std::fabs(det) > 0)) return false;
			const double f = 1/det, sv[3] = {p[0] - A[0], p[1] - A[1], p[2] - A[2]};
			const double u = f*(sv[0]*hv[0] + sv[1]*hv[1] + sv[2]*hv[2]);
			if (u < 0 || u > 1) return false;
			const double qv[3] = {sv[1]*e1[2] - sv[2]*e1[1], sv[2]*e1[0] - sv[0]*e1[2], sv[0]*e1[1] - sv[1]*e1[0]};
			const double w = f*(d[0]*qv[0] + d[1]*qv[1] + d[2]*qv[2]);
			if (w < 0 || u + w > 1) return false;
			const double tt = f*(e2[0]*qv[0] + e2[1]*qv[1] + e2[2]*qv[2]);
			return tt >= 0 && tt <= 1;
		};
		std::map<std::size_t, int> side;   // 1 front, -1 back, 0 both, 2 a neighbour (no side)
		std::vector<std::pair<std::size_t, int>> rimSides;
		for (const SheetCrossing& c : sheetFaces_) {
			if (c.sheet != s) continue;
			const std::uint32_t* v = &sh.triangles[3*std::size_t(c.triangle)];
			const bool rimTriangle = rim[v[0]] || rim[v[1]] || rim[v[2]];
			const auto d = g.FaceDims(c.axis);
			int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
				int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
			const std::size_t R = g.C(idx[0], idx[1], idx[2]);
			const V3 xR = g.CellCentre(idx[0], idx[1], idx[2]);
			--idx[c.axis];
			const std::size_t L = g.C(idx[0], idx[1], idx[2]);
			const V3 xL = g.CellCentre(idx[0], idx[1], idx[2]);
			// The segment's crossings with the crossed triangle's one-ring (triangles that close no face skipped).
			std::vector<std::uint32_t> ring;
			for (int m = 0; m < 3; ++m) ring.insert(ring.end(), around[v[m]].begin(), around[v[m]].end());
			std::sort(ring.begin(), ring.end());
			ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
			int crossings = 0;
			for (std::uint32_t t : ring) if ((sh.open.empty() || !sh.open[t]) && hits(xL, xR, t)) ++crossings;
			const bool single = c.crossed && crossings == 1;
			if (!single && unjudged && !rimTriangle) ++*unjudged;
			const int sR = c.normal[c.axis] > 0 ? 1 : -1;
			if (single && rimTriangle) { rimSides.emplace_back(R, sR); rimSides.emplace_back(L, -sR); }
			if (rimTriangle) continue;
			if (single)
				for (const auto& cs : {std::make_pair(R, sR), std::make_pair(L, -sR)}) {
					auto it = side.find(cs.first);
					if (it == side.end() || it->second == 2) side[cs.first] = cs.second;
					else if (it->second != cs.second) it->second = 0;
				}
			else for (std::size_t cell : {R, L}) side.emplace(cell, 2);
			for (int q = 0; q < 12; ++q) {
				int nb[3] = {idx[0], idx[1], idx[2]};
				if (q >= 6) ++nb[c.axis];   // around the plus cell
				nb[(q % 6)/2] += q % 2 ? 1 : -1;
				bool inside = true;
				for (int m = 0; m < 3; ++m) inside = inside && nb[m] >= 0 && nb[m] < g.n[m];
				if (inside) side.emplace(g.C(nb[0], nb[1], nb[2]), 2);
			}
		}
		for (const auto& cs : rimSides) {
			auto it = side.find(cs.first);
			if (it != side.end() && (it->second == 1 || it->second == -1) && it->second != cs.second) it->second = 0;
		}
		// Flood fill from the front cells through open faces, among those cells only.
		std::vector<std::size_t> queue;
		std::map<std::size_t, std::uint8_t> seen;
		for (const auto& e : side) if (e.second == 1) { queue.push_back(e.first); seen[e.first] = 1; }
		for (std::size_t head = 0; head < queue.size(); ++head) {
			const std::size_t c = queue[head];
			const int i = int(c % std::size_t(g.n[0])), j = int((c/std::size_t(g.n[0])) % std::size_t(g.n[1])), k = int(c/(std::size_t(g.n[0])*std::size_t(g.n[1])));
			for (int a = 0; a < 3; ++a) for (int dir = 0; dir < 2; ++dir) {
				int f[3] = {i, j, k}, nb[3] = {i, j, k};
				f[a] += dir;
				nb[a] += dir ? 1 : -1;
				if (nb[a] < 0 || nb[a] >= g.n[a]) continue;
				const std::size_t face = g.F(a, f[0], f[1], f[2]);
				if ((!closed[std::size_t(a)].empty() && closed[std::size_t(a)][face]) || !(fraction[std::size_t(a)][face] > 0)) continue;
				const std::size_t n = g.C(nb[0], nb[1], nb[2]);
				const auto it = side.find(n);
				if (it == side.end() || it->second == 0 || seen.count(n)) continue;
				seen[n] = 1;
				if (it->second == -1) ++holes;
				queue.push_back(n);
			}
		}
	}
	return holes;
}

void LiquidModel::OpenUnwetted()
{
	// m7g: a face a coupled sheet closes between a wet cell W and a dry cell D is a contact of the
	// liquid with the sheet only if the liquid reaches the sheet: the free surface, at theta h from
	// W's centre (theta = phi_W / (phi_W - phi_D), the projection's own ghost-fluid position), lies
	// at or beyond the crossing.  Where it lies short of it, air separates the liquid from the
	// sheet there, and the face is the liquid's free surface (open, p = 0 at theta), not a wall
	// carrying the sheet: closed, the wet cell's pressure acted on the sheet across the air gap
	// (a flap's light edge 3 cm above still water was kicked to 1.15 m/s in one step by the
	// pressure of the cell below a face it closed 1.2 cm above the water;
	// docs/SIMULATION_SOLVER_CONTRACT.md).  The face stays a barrier of the level set and of the
	// sweeps; it is closed again after the step's projections (CloseUnwetted).  So the rule acts
	// where a free surface meets the sheet (cells with an interface of their own): beside a sheet
	// holding liquid on one side the level set is the distance to the sheet, contact by definition.
	sheetUnwetted_.clear();
	const Grid& g = setup_.grid;
	const double h = g.h, tol = 1e-2*g.h;
	std::vector<double> second;   // m7l: the free surface's position from the wet side's own level set
	barrier_.second.Evaluate(phi, second, pool_.get());
	for (std::size_t k = 0; k < sheetFaces_.size(); ++k) {
		const SheetCrossing& c = sheetFaces_[k];
		if (!sheets[c.sheet].Coupled()) continue;
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const std::size_t R = g.C(idx[0], idx[1], idx[2]);
		const double xR = g.origin[std::size_t(c.axis)] + (idx[c.axis] + 0.5)*h;
		--idx[c.axis];
		const std::size_t L = g.C(idx[0], idx[1], idx[2]);
		if ((phi[L] < 0) == (phi[R] < 0)) continue;
		// m7l: the wet cell's own side's level set on both cells (the dry cell's second value), so the
		// free surface lies where that side's liquid ends (m7g-m7k: the dry cell's own value, the other
		// side's, and the cells beside a one-sided sheet, pinned, were contact).
		const double pl = phi[L] < 0 ? phi[L] : Across(R, L, second), pr = phi[R] < 0 ? phi[R] : Across(L, R, second);
		if ((pl < 0) == (pr < 0)) continue;   // the wet side's liquid reaches past the sheet: contact
		// Only a free surface below the sheet (the dry cell above the wet one against gravity): liquid
		// on a sheet, with the level set's zero short of the crossing by a fraction of a cell (thin
		// films, where the cells beside the sheet hold the free surface's values), rests on it under
		// gravity and its weight must reach the sheet (opened there, a 3 cm layer drained into the
		// faces and the correction put back a third of its volume per second).
		const double up = setup_.gravity[std::size_t(c.axis)]*(pl < 0 ? 1.0 : -1.0);   // g . (dry - wet)
		if (!(up < 0)) continue;
		const double theta = pl < 0 ? pl/(pl - pr) : pr/(pr - pl);   // from the wet cell
		const double reach = pl < 0 ? c.s - (xR - h) : xR - c.s;   // the wet cell's centre to the crossing
		// m7k: the contact fades over a band of the gap between the free surface and the crossing
		// (kContactBand h beyond m7g's tolerance) instead of switching: in the band the face is split
		// as a free edge's partly covered face is (LiquidSheets.h SheetCrossing::cover), the part r c
		// closed and moving with the sheet (its J and face mass scaled by it), A (1 - r c) open, r
		// falling linearly from 1 at the tolerance to 0 a band beyond it.  Switched (m7g-m7j), the
		// liquid on a light free edge's faces came and went whole from one step to the next (0 to
		// 3.6 g on a 34 mg vertex; docs/SIMULATION_SOLVER_CONTRACT.md section 2.4).
		const double gap = reach - theta*h, band = kContactBand*h;
		if (!(gap > tol)) continue;
		const double r = std::max(0.0, 1 - (gap - tol)/band);
		if (sheetUnwetted_.empty()) { sheetUnwetted_.assign(sheetFaces_.size(), 0); sheetCoverSaved_.assign(sheetFaces_.size(), 0.0); }
		sheetCoverSaved_[k] = c.cover;
		if (r > 0) {
			sheetUnwetted_[k] = 2;
			sheetFaces_[k].cover = c.cover*r;
			fraction[std::size_t(c.axis)][c.face] = sheetSaved_[k]*(1 - sheetFaces_[k].cover);
		} else {
			sheetUnwetted_[k] = 1;
			fraction[std::size_t(c.axis)][c.face] = sheetSaved_[k];
		}
	}
}

void LiquidModel::CloseUnwetted()
{
	for (std::size_t k = 0; k < sheetUnwetted_.size(); ++k)
		if (sheetUnwetted_[k]) {
			fraction[std::size_t(sheetFaces_[k].axis)][sheetFaces_[k].face] = sheetClosed_[k];
			sheetFaces_[k].cover = sheetCoverSaved_[k];
		}
	sheetUnwetted_.clear();
}

void LiquidModel::ExtrapolateEnclosed()
{
	// Cells a body encloses (every face closed) take no part in the pressure
	// solve, but the level-set stencils read them, and the body's motion
	// carries their values into the cut cells beside it.  Each takes the
	// liquid's level set extended from outside the body along its normal: at
	// x_o = x + (1.5 h - d) n (d < 0 the body's distance, n its outward
	// normal), phi_o + (x - x_o) . grad phi_o, the correction limited to
	// |x - x_o| (exact for a plane; the trilinear stencil at x_o lies outside
	// the enclosed cells).  Left as advected, the inside of a moving body
	// turned the liquid under it into air within a few steps
	// (docs/SIMULATION_SOLVER_CONTRACT.md section 3).
	const Grid& g = setup_.grid;
	const auto& E = geometry_.EnclosedCells();
	if (E.empty()) return;
	const ScratchArray<double> oldArray(&scratch_, phi);
	const std::vector<double>& old = oldArray.v;
	std::vector<Rigid::M3> R;
	for (const LiquidBody& b : bodies) R.push_back(Rigid::QMatrix(b.state.q));
	auto distance = [&](std::size_t i, const V3& p) {
		const V3 d{{p[0] - bodies[i].state.x[0], p[1] - bodies[i].state.x[1], p[2] - bodies[i].state.x[2]}};
		return bodies[i].shape.Distance(Rigid::ApplyT(R[i], d));
	};
	ForRows(pool_.get(), E.size(), 64, [&](std::size_t e0, std::size_t e1) {
		for (std::size_t e = e0; e < e1; ++e) {
			const std::size_t c = E[e];
			const int idx[3] = {int(c % std::size_t(g.n[0])), int((c/std::size_t(g.n[0])) % std::size_t(g.n[1])),
				int(c/(std::size_t(g.n[0])*std::size_t(g.n[1])))};
			const V3 x = g.CellCentre(idx[0], idx[1], idx[2]);
			std::size_t best = 0;
			double d = 1e300;
			for (std::size_t i = 0; i < bodies.size(); ++i) { const double di = distance(i, x); if (di < d) { d = di; best = i; } }
			if (!(d < 0)) continue;
			V3 n;
			const double eps = 1e-3*g.h;
			for (int a = 0; a < 3; ++a) {
				V3 p = x, q = x;
				p[std::size_t(a)] += eps; q[std::size_t(a)] -= eps;
				n[std::size_t(a)] = (distance(best, p) - distance(best, q))/(2*eps);
			}
			const double len = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
			if (!(len > 0)) continue;
			for (double& v : n) v /= len;
			const double reach = 1.5*g.h - d;
			const V3 xo{{x[0] + reach*n[0], x[1] + reach*n[1], x[2] + reach*n[2]}};
			const double po = SampleCells(g, old, xo);
			double slope = 0;
			for (int a = 0; a < 3; ++a) {
				if (g.n[a] == 1) continue;
				V3 p = xo, q = xo;
				p[std::size_t(a)] += 0.5*g.h; q[std::size_t(a)] -= 0.5*g.h;
				slope += (x[std::size_t(a)] - xo[std::size_t(a)])*(SampleCells(g, old, p) - SampleCells(g, old, q))/g.h;
			}
			phi[c] = po + std::min(reach, std::max(-reach, slope));
		}
	});
}

bool LiquidModel::ProjectBodies(MacField& s, const PressureOptions& po, const std::vector<Vec6>& wStar, std::vector<Vec6>& impulse,
	PressureStats& stats, std::string& error)
{
	const Grid& g = setup_.grid;
	Pool* pool = pool_.get();
	if (!sheets.empty()) ClearSheetVelocity(solidVelocity_);
	geometry_.SolidVelocity(wStar, solidVelocity_);
	if (!sheets.empty()) SetSheetVelocity(solidVelocity_);
	std::vector<std::unique_ptr<BodyCoupling>> couplings;
	std::vector<IPressureCoupling*> coupled;
	bool kinematic = false;
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		couplings.emplace_back(new BodyCoupling(g, geometry_.Faces()[i], bodies[i], setup_.density, bodies[i].Coupled()));
		if (bodies[i].Coupled()) coupled.push_back(couplings.back().get());
		else kinematic = true;
	}
	if (!Project(g, phi, fraction, &solidVelocity_, po, coupled, s, q_, valid, stats, pool, error, &scratch_)) return false;
	std::vector<std::uint8_t> active;
	if (kinematic) ActiveCells(g, phi, fraction, active, pool);
	impulse.assign(bodies.size(), Vec6{{0, 0, 0, 0, 0, 0}});
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		if (bodies[i].Coupled()) impulse[i] = couplings[i]->Impulse();
		else { couplings[i]->Begin(active); impulse[i] = couplings[i]->Measure(q_); }
	}
	return true;
}

bool LiquidModel::ProjectCoupled(MacField& s, const PressureOptions& po, const std::vector<Vec6>& wStar,
	const std::vector<std::vector<double>>& vStar, std::vector<Vec6>& impulse, std::vector<std::vector<double>>& sheetImp,
	PressureStats& stats, std::string& error)
{
	const Grid& g = setup_.grid;
	Pool* pool = pool_.get();
	ClearSheetVelocity(solidVelocity_);
	if (!bodies.empty()) geometry_.SolidVelocity(wStar, solidVelocity_);
	SheetCrossingVelocities(sheets, vStar, sheetFaces_);
	SetSheetVelocity(solidVelocity_);
	std::vector<std::unique_ptr<BodyCoupling>> couplings;
	std::vector<IPressureCoupling*> coupled;
	bool kinematic = false;
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		couplings.emplace_back(new BodyCoupling(g, geometry_.Faces()[i], bodies[i], setup_.density, bodies[i].Coupled()));
		if (bodies[i].Coupled()) coupled.push_back(couplings.back().get());
		else kinematic = true;
	}
	SheetCoupling sheet(g, sheetFaces_, sheets, setup_.density, &sheetUnwetted_);
	coupled.push_back(&sheet);
	std::vector<FaceTheta> surface;   // m7l
	SheetFreeSurface(surface);
	PressureOptions pt = po;
	pt.faceTheta = &surface;
	if (!Project(g, phi, fraction, &solidVelocity_, pt, coupled, s, q_, valid, stats, pool, error, &scratch_)) return false;
	std::vector<std::uint8_t> active;
	if (kinematic) ActiveCells(g, phi, fraction, active, pool);
	impulse.assign(bodies.size(), Vec6{{0, 0, 0, 0, 0, 0}});
	for (std::size_t i = 0; i < bodies.size(); ++i) {
		if (bodies[i].Coupled()) impulse[i] = couplings[i]->Impulse();
		else { couplings[i]->Begin(active); impulse[i] = couplings[i]->Measure(q_); }
	}
	sheetImp = sheet.Impulse();
	return true;
}

void LiquidModel::SheetFreeSurface(std::vector<FaceTheta>& out) const
{
	// m7l: a face a coupled sheet closes that is open in part (a free edge's partly covered face, or a
	// face opened where the liquid ends short of the sheet, OpenUnwetted) between a wet cell W and a
	// dry cell D of the sheet's other side: its free surface lies where W's own side's liquid ends
	// along the segment (D's second value), at the crossing at most.  The two cells' own values are of
	// two sides' level sets; m7f-m7k's pinned values put it at the crossing.
	out.clear();
	if (!CoupledSheets()) return;
	const Grid& g = setup_.grid;
	std::vector<double> second;
	barrier_.second.Evaluate(phi, second, pool_.get());
	for (const SheetCrossing& c : sheetFaces_) {
		if (!sheets[c.sheet].Coupled() || !c.Barrier() || !(fraction[std::size_t(c.axis)][c.face] > 0)) continue;
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const std::size_t R = g.C(idx[0], idx[1], idx[2]);
		const double xR = g.origin[std::size_t(c.axis)] + (idx[c.axis] + 0.5)*g.h;
		--idx[c.axis];
		const std::size_t L = g.C(idx[0], idx[1], idx[2]);
		if ((phi[L] < 0) == (phi[R] < 0)) continue;
		const bool wL = phi[L] < 0;
		const std::size_t W = wL ? L : R, D = wL ? R : L;
		const double reach = std::max(0.0, wL ? c.s - (xR - g.h) : xR - c.s);
		const double q = Across(W, D, second);
		const double t = q < 0 ? reach : std::min(reach, phi[W]/(phi[W] - q)*g.h);
		out.push_back({c.axis, c.face, t/g.h});
	}
}

void LiquidModel::SheetFaceTheta(std::vector<double>& theta) const
{
	// m7l: the liquid on a face a coupled sheet closes is the part of the segment between the two
	// centres that each side's own level set fills on its side of the crossing (the other cell's
	// second value: that side's level set across the sheet), clamped to [theta_min, 1] when either
	// cell is wet.  m7e-m7k: the segment's fraction from the two cells' own values, which with a
	// one-sided sheet's pinned values was the wet side's part.
	const Grid& g = setup_.grid;
	const double thetaMin = options_.pressure.thetaMin;
	std::vector<double> second;
	barrier_.second.Evaluate(phi, second, pool_.get());
	theta.assign(sheetFaces_.size(), 0.0);
	auto wet = [&](std::size_t own, std::size_t other, double reach) {
		const double p = phi[own];
		if (!(p < 0)) return 0.0;
		const double q = Across(own, other, second);
		return q < 0 ? reach : std::min(reach, p/(p - q)*g.h);
	};
	for (std::size_t k = 0; k < sheetFaces_.size(); ++k) {
		const SheetCrossing& c = sheetFaces_[k];
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		const std::size_t R = g.C(idx[0], idx[1], idx[2]);
		const double xR = g.origin[std::size_t(c.axis)] + (idx[c.axis] + 0.5)*g.h;
		--idx[c.axis];
		const std::size_t L = g.C(idx[0], idx[1], idx[2]);
		if (phi[L] < 0 || phi[R] < 0)
			theta[k] = std::min(1.0, std::max(thetaMin, (wet(L, R, std::max(0.0, c.s - (xR - g.h))) + wet(R, L, std::max(0.0, xR - c.s)))/g.h));
	}
}

void LiquidModel::SheetFaceMass(const MacField& s, std::vector<std::vector<SheetBlock>>& blocks, std::vector<std::vector<double>>& rhs) const
{
	// The liquid on a face a coupled sheet closes moves with the sheet's normal velocity
	// G_f V: its kinetic energy rho h^3 w_f (G_f V - u*_f)^2 / 2, w_f = A_f theta_f the
	// projection's weight (A_f the face's fraction before the sheet closed it), joins the
	// sheet's step: F = rho h^3 sum w_f G_f^T G_f, right-hand side rho h^3 sum w_f G_f^T u*_f.
	// Without it the weight of that liquid would not be carried: across a closed face the
	// pressure jumps by its hydrostatic difference over the cell, which acted on the sheet as
	// a buoyancy of rho g h n_a^2 per area (as if it were a slab a cell thick).
	// m7g: the face's liquid moves with the sheet along the sheet's normal only, its normal
	// velocity the normal part of its velocity along the axis: energy rho h^3 w_f (n_w . V - n_a u*_f)^2 / 2,
	// n_w . V = sum_m w_m V_m . n.  F = rho h^3 sum w_f (w n)(w n)^T; the right-hand side (the
	// momentum it brings, rho h^3 w_f u*_f n_a n per vertex weight) is m7e's.  m7e's energy
	// rho h^3 w_f ((n_w . V) n_a - u*_f)^2 / 2 made the sheet's normal velocity u*_f / n_a: on a
	// face whose axis lies nearly in the sheet (n_a small, the staircase's faces beside tangential
	// flow) the liquid sliding along the sheet drove a light cloth's vertex across it at 1 / n_a
	// times its speed (a 0.05 kg/m^2 flap's edge at 10 m/s in a 2 m/s surge, n_a = 0.16;
	// docs/SIMULATION_SOLVER_CONTRACT.md).  The two agree for an axis-aligned sheet.
	const Grid& g = setup_.grid;
	const double scale = setup_.density*g.h*g.h*g.h;
	blocks.assign(sheets.size(), {});
	rhs.assign(sheets.size(), {});
	for (std::size_t i = 0; i < sheets.size(); ++i) if (sheets[i].Coupled()) rhs[i].assign(3*sheets[i].dyn.Vertices(), 0.0);
	std::vector<double> thetas;   // m7l
	SheetFaceTheta(thetas);
	for (std::size_t k = 0; k < sheetFaces_.size(); ++k) {
		const SheetCrossing& c = sheetFaces_[k];
		const LiquidSheet& sh = sheets[c.sheet];
		if (!sh.Coupled() || (!sheetUnwetted_.empty() && sheetUnwetted_[k] == 1)) continue;   // m7k: 2, in the contact's band (cover scaled)
		const double theta = thetas[k];
		const double w = scale*theta*sheetSaved_[k]*c.cover;   // m7i: the closed part's liquid
		if (!(w > 0)) continue;
		double cv[3][3], cn[3][3];
		std::uint32_t v[3];
		for (int m = 0; m < 3; ++m) {
			v[m] = sh.triangles[3*std::size_t(c.triangle) + std::size_t(m)];
			for (int a = 0; a < 3; ++a) {
				cv[m][a] = c.w[m]*c.normal[c.axis]*c.normal[a];
				cn[m][a] = c.w[m]*c.normal[a];
			}
		}
		const double us = s.u[c.axis][c.face];
		for (int m = 0; m < 3; ++m) {
			for (int a = 0; a < 3; ++a) rhs[c.sheet][3*std::size_t(v[m]) + std::size_t(a)] += w*cv[m][a]*us;
			for (int n = m; n < 3; ++n) {
				SheetBlock e;
				const int p = v[m] <= v[n] ? m : n, q = v[m] <= v[n] ? n : m;
				e.i = v[p]; e.j = v[q];
				for (int r = 0; r < 3; ++r) for (int cc = 0; cc < 3; ++cc) {
					e.b[3*r + cc] = w*cn[p][r]*cn[q][cc];
					if (m != n && e.i == e.j) e.b[3*r + cc] += w*cn[q][r]*cn[p][cc];   // a repeated vertex
				}
				blocks[c.sheet].push_back(e);
			}
		}
	}
}

double LiquidModel::Across(std::size_t own, std::size_t other, const std::vector<double>& second) const
{
	// m7l: own's side's level set at the cell `other` across a sheet: other's second value when other's
	// side is the opposite of own's (and the value defined), else other's own value.
	const LevelSetBarrier::Second& s = barrier_.second;
	if (second.size() != s.cells.size()) return phi[other];
	const std::ptrdiff_t a = s.Slot(own), b = s.Slot(other);
	if (a < 0 || b < 0 || s.side[std::size_t(a)] == 0 || s.side[std::size_t(b)] != -s.side[std::size_t(a)] || !s.valid[std::size_t(b)]) return phi[other];
	return second[std::size_t(b)];
}

std::pair<std::size_t, std::size_t> LiquidModel::SweepSheetCells(const std::vector<SheetCrossing>& facesBefore)
{
	// m7e: a cell whose centre a coupled sheet swept over changed sides.  Its level set is
	// that of its new side (the cell beyond the sheet's old crossing) extended to it (m7f: as a
	// constant; m7e extended a zero contour at the sheet with unit slope, which the sided level
	// set no longer has); and the marker particles of every cell beside a coupled sheet's closed face,
	// before or now, go (a particle the sheet moved over without its cell's centre changing
	// sides is on the wrong side of it).  Left as they were, a membrane holding a layer
	// leaked half of it within 0.4 s as it oscillated across cell centres.
	const Grid& g = setup_.grid;
	std::vector<SweptCell> swept;
	SweptSheetCells(facesBefore, swept);
	{
		// m7l: and every cell beside the sheet before and now whose side flipped (the sheet passed its
		// centre), which the pairing of crossings along lattice lines misses where a line's crossings
		// appear or vanish (a sagging sheet's sides, folds); its fallback value is its own.
		const LevelSetBarrier::Second& now = barrier_.second;
		std::vector<std::size_t> listed;
		for (const SweptCell& c : swept) listed.push_back(c.cell);
		std::sort(listed.begin(), listed.end());
		const auto& before = sidesBefore_;
		for (std::size_t k = 0; k < before.first.size(); ++k) {
			const std::int32_t s0 = before.second[k];
			if (s0 == 0) continue;
			const std::ptrdiff_t j = now.Slot(before.first[k]);
			if (j < 0 || now.side[std::size_t(j)] != -s0 || std::binary_search(listed.begin(), listed.end(), before.first[k])) continue;
			SweptCell w;
			w.cell = w.ref = before.first[k];
			swept.push_back(w);
		}
		std::sort(swept.begin(), swept.end(), [](const SweptCell& p, const SweptCell& q) { return p.cell < q.cell; });
	}
	const ScratchArray<double> oldArray(&scratch_, phi);
	const std::vector<double>& old = oldArray.v;
	for (const SweptCell& c : swept) sweptCells_.push_back(c.cell);   // m7g (CountSheetCrossings)
	// m7l: a swept cell takes its new side's level set extended to it along the normal of the sheet's
	// new nearest crossing (ExtensionRecipe from 2 h beyond the plane on that side, which no cell the
	// sheet swept in a step reaches), from the step's values; where that is refused, the new side's
	// value beyond the old crossing (m7f: constant extension).  A cell's two values are its two
	// sides' level sets, so the sweep is the exchange of its own value for the other side's.  m7f-m7k
	// then pinned the cells beside the sheet's new position at its distance and re-distanced the cells
	// it left from their own side.
	std::vector<std::size_t> sweptSorted;
	for (const SweptCell& c : swept) sweptSorted.push_back(c.cell);
	std::sort(sweptSorted.begin(), sweptSorted.end());
	const LevelSetBarrier::Second& labels = barrier_.second;
	auto sideOf = [&](std::size_t cell) -> std::int32_t {
		if (std::binary_search(sweptSorted.begin(), sweptSorted.end(), cell)) return 0;
		const std::ptrdiff_t k = labels.Slot(cell);
		return k < 0 ? 2 : labels.side[std::size_t(k)];
	};
	for (const SweptCell& c : swept) {
		double v = old[c.ref];
		const std::ptrdiff_t k = labels.Slot(c.cell);
		if (k >= 0 && labels.side[std::size_t(k)] != 0) {
			const std::int32_t own = labels.side[std::size_t(k)];
			const SheetCrossing& x = sheetFaces_[secondRef_[std::size_t(k)]];
			const V3 centre = g.CellCentre(int(c.cell % std::size_t(g.n[0])), int((c.cell/std::size_t(g.n[0])) % std::size_t(g.n[1])),
				int(c.cell/(std::size_t(g.n[0])*std::size_t(g.n[1]))));
			LevelSetBarrier::Second r;
			r.start = {0};
			double reach = 0;
			if (ExtensionRecipe(g, centre, CrossingPoint(g, x), V3{{x.normal[0], x.normal[1], x.normal[2]}}, own > 0 ? 1 : -1, 2*g.h, own, sideOf, r, reach)) {
				r.start.push_back(std::uint32_t(r.term.size()));
				r.reach = {reach};
				v = r.Value(0, old);
			}
		}
		phi[c.cell] = v;
	}
	std::size_t removed = 0;
	if (options_.particles) {
		// The cells whose particles go, as flags (a sorted list of them with duplicates was a few percent
		// of a coupled step).
		ScratchArray<std::uint8_t> dropArray(&scratch_, g.Cells(), 0);
		std::vector<std::uint8_t>& drop = dropArray.v;
		for (const SweptCell& c : swept) drop[c.cell] = 1;
		for (const std::vector<SheetCrossing>* list : {&facesBefore, static_cast<const std::vector<SheetCrossing>*>(&sheetFaces_)})
			for (const SheetCrossing& c : *list) {
				if (!sheets[c.sheet].Coupled()) continue;
				const auto d = g.FaceDims(c.axis);
				int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
					int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
				// m7f: the cells within two steps of the two (a particle's trilinear stencil reaches a
				// diagonal neighbour, which may lie across the sheet, and its corrections near the
				// sheet's boundary values fought them: a pinned bag at rest gained 12% of its volume
				// per second that the correction then took from the free surface).
				for (int side = 0; side < 2; ++side) {
					if (side) --idx[c.axis];
					for (int a = -2; a <= 2; ++a) for (int b = -2; b <= 2; ++b) for (int e = -2; e <= 2; ++e) {
						if (std::abs(a) + std::abs(b) + std::abs(e) > 2) continue;
						const int q[3] = {idx[0] + a, idx[1] + b, idx[2] + e};
						if (q[0] >= 0 && q[0] < g.n[0] && q[1] >= 0 && q[1] < g.n[1] && q[2] >= 0 && q[2] < g.n[2]) drop[g.C(q[0], q[1], q[2])] = 1;
					}
				}
			}
		auto& ps = particles.Particles();
		std::size_t out = 0;
		for (std::size_t i = 0; i < ps.size(); ++i) {
			int idx[3];
			for (int a = 0; a < 3; ++a)
				idx[a] = std::min(g.n[a] - 1, std::max(0, int(std::floor((ps[i].x[std::size_t(a)] - g.origin[std::size_t(a)])/g.h))));
			if (!drop[g.C(idx[0], idx[1], idx[2])]) ps[out++] = ps[i];
		}
		removed = ps.size() - out;
		ps.resize(out);
	}
	return {swept.size(), removed};
}

void LiquidModel::SweptSheetCells(const std::vector<SheetCrossing>& before, std::vector<SweptCell>& swept) const
{
	const Grid& g = setup_.grid;
	swept.clear();
	// Per (axis, line): the coupled sheets' crossing coordinates, before and now.
	using Key = std::tuple<int, std::size_t>;   // axis, the face index with the axis coordinate zeroed
	auto key = [&](const SheetCrossing& c, int& along) {
		const auto d = g.FaceDims(c.axis);
		int idx[3] = {int(c.face % std::size_t(d[0])), int((c.face/std::size_t(d[0])) % std::size_t(d[1])),
			int(c.face/(std::size_t(d[0])*std::size_t(d[1])))};
		along = idx[c.axis];
		idx[c.axis] = 0;
		return Key(c.axis, g.F(c.axis, idx[0], idx[1], idx[2]));
	};
	std::map<Key, std::pair<std::vector<double>, std::vector<double>>> lines;
	int along = 0;
	for (const SheetCrossing& c : before) if (sheets[c.sheet].Coupled()) lines[key(c, along)].first.push_back(c.s);
	for (const SheetCrossing& c : sheetFaces_) if (sheets[c.sheet].Coupled()) lines[key(c, along)].second.push_back(c.s);
	for (auto& e : lines) {
		auto& a = e.second.first;
		auto& b = e.second.second;
		if (a.size() != b.size() || a.empty()) continue;   // a fold appeared or vanished: not paired
		std::sort(a.begin(), a.end());
		std::sort(b.begin(), b.end());
		const int axis = std::get<0>(e.first);
		const auto d = g.FaceDims(axis);
		const std::size_t f0 = std::get<1>(e.first);
		int idx[3] = {int(f0 % std::size_t(d[0])), int((f0/std::size_t(d[0])) % std::size_t(d[1])), int(f0/(std::size_t(d[0])*std::size_t(d[1])))};
		for (std::size_t m = 0; m < a.size(); ++m) {
			const double s0 = a[m], s1 = b[m];
			if (s0 == s1) continue;
			const double o = g.origin[std::size_t(axis)];
			// Cells with centres strictly between s0 and s1; the new side lies beyond s0, away from s1.
			const int dir = s0 > s1 ? 1 : -1;
			int lo = int(std::ceil((std::min(s0, s1) - o)/g.h - 0.5)), hi = int(std::floor((std::max(s0, s1) - o)/g.h - 0.5));
			lo = std::max(0, lo); hi = std::min(g.n[axis] - 1, hi);
			int ref = dir > 0 ? hi + 1 : lo - 1;
			if (ref < 0 || ref >= g.n[axis]) continue;
			for (int i = lo; i <= hi; ++i) {
				const double centre = o + (i + 0.5)*g.h;
				if (!((centre - s0)*(centre - s1) < 0)) continue;
				int c[3] = {idx[0], idx[1], idx[2]}, r[3] = {idx[0], idx[1], idx[2]};
				c[axis] = i; r[axis] = ref;
				SweptCell w;
				w.cell = g.C(c[0], c[1], c[2]);
				w.ref = g.C(r[0], r[1], r[2]);
				w.distance = std::fabs(centre - s1);
				w.span = std::abs(ref - i)*g.h;
				swept.push_back(w);
			}
		}
	}
	std::sort(swept.begin(), swept.end(), [](const SweptCell& p, const SweptCell& q) {
		return p.cell != q.cell ? p.cell < q.cell : p.distance < q.distance; });
	swept.erase(std::unique(swept.begin(), swept.end(), [](const SweptCell& p, const SweptCell& q) { return p.cell == q.cell; }), swept.end());
}

bool LiquidModel::CoupledSheets() const
{
	for (const LiquidSheet& sh : sheets) if (sh.Coupled()) return true;
	return false;
}

void LiquidModel::ResetSheetDynamics()
{
	std::vector<std::vector<double>> v(sheets.size());
	for (std::size_t i = 0; i < sheets.size(); ++i) {
		if (!sheets[i].Coupled()) continue;
		sheets[i].dyn.x0 = sheets[i].x;
		sheets[i].dyn.xe = sheets[i].x;
		sheets[i].dyn.ResetElements();   // m7h

		v[i] = sheets[i].v;
	}
	SheetCrossingVelocities(sheets, v, sheetFaces_);
}

void LiquidModel::AuditWalls()
{
	// The impulse on the liquid from the closed parts of the faces of its cells
	// that belong to the walls and static solids: -rho h^3 sum_c q_c sum_f s (1 - A) e_a.
	const Grid& g = setup_.grid;
	std::array<std::vector<std::size_t>,3> bodyFaces;
	for (const auto& list : geometry_.Faces()) for (const BodyFace& f : list) bodyFaces[f.axis].push_back(f.face);
	for (const SheetCrossing& c : sheetFaces_) bodyFaces[c.axis].push_back(c.face);   // m7d: the sheets' impulse is theirs
	for (auto& v : bodyFaces) std::sort(v.begin(), v.end());
	std::vector<std::uint8_t> active;
	ActiveCells(g, phi, fraction, active, pool_.get());
	V3 sum{{0, 0, 0}};
	for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
		const std::size_t c = g.C(i, j, k);
		if (!active[c]) continue;
		const int idx[3] = {i, j, k};
		for (int a = 0; a < 3; ++a) for (int side = 0; side < 2; ++side) {
			int f3[3] = {idx[0], idx[1], idx[2]};
			f3[a] += side;
			const std::size_t f = g.F(a, f3[0], f3[1], f3[2]);
			if (std::binary_search(bodyFaces[a].begin(), bodyFaces[a].end(), f)) continue;
			const double closed = 1 - fraction[a][f];
			if (closed == 0) continue;
			sum[std::size_t(a)] -= (side ? 1.0 : -1.0)*closed*q_[c];
		}
	}
	const double scale = setup_.density*g.h*g.h*g.h;
	for (double& x : sum) x *= scale;
	wallImpulse = sum;
}

V3 LiquidModel::FluidMomentum() const
{
	V3 p{{0, 0, 0}};
	const Grid& g = setup_.grid;
	std::vector<FaceTheta> surface;   // m7l: the projection's free surface at the coupled sheets
	SheetFreeSurface(surface);
	PressureOptions po;
	po.thetaMin = options_.pressure.thetaMin;
	po.faceTheta = &surface;
	for (int a = 0; a < 3; ++a) {
		if (g.n[a] == 1) continue;
		double s = 0;
		const auto d = g.FaceDims(a);
		for (int k = 0; k < d[2]; ++k) for (int j = 0; j < d[1]; ++j) for (int i = 0; i < d[0]; ++i) {
			const int idx[3] = {i, j, k};
			if (idx[a] == 0 || idx[a] == g.n[a]) continue;
			const std::size_t f = g.F(a, i, j, k);
			const double A = fraction[a][f];
			if (!(A > 0)) continue;
			int lo[3] = {i, j, k};
			--lo[a];
			const double pl = phi[g.C(lo[0], lo[1], lo[2])], pr = phi[g.C(i, j, k)];
			double w = 0;
			if (pl < 0 && pr < 0) w = A;
			else if (pl < 0) w = A*GhostTheta(po, a, f, pl, pr);
			else if (pr < 0) w = A*GhostTheta(po, a, f, pr, pl);
			s += w*u.u[a][f];
		}
		p[std::size_t(a)] = s*setup_.density*g.h*g.h*g.h;
	}
	return p;
}

double LiquidModel::FluidMass(int axis) const
{
	const Grid& g = setup_.grid;
	double s = 0;
	std::vector<FaceTheta> surface;   // m7l: the projection's free surface at the coupled sheets
	SheetFreeSurface(surface);
	PressureOptions po;
	po.thetaMin = options_.pressure.thetaMin;
	po.faceTheta = &surface;
	const auto d = g.FaceDims(axis);
	for (int k = 0; k < d[2]; ++k) for (int j = 0; j < d[1]; ++j) for (int i = 0; i < d[0]; ++i) {
		const int idx[3] = {i, j, k};
		if (idx[axis] == 0 || idx[axis] == g.n[axis]) continue;
		const std::size_t f = g.F(axis, i, j, k);
		const double A = fraction[axis][f];
		if (!(A > 0)) continue;
		int lo[3] = {i, j, k};
		--lo[axis];
		const double pl = phi[g.C(lo[0], lo[1], lo[2])], pr = phi[g.C(i, j, k)];
		if (pl < 0 && pr < 0) s += A;
		else if (pl < 0) s += A*GhostTheta(po, axis, f, pl, pr);
		else if (pr < 0) s += A*GhostTheta(po, axis, f, pr, pl);
	}
	return s*setup_.density*g.h*g.h*g.h;
}

// ------------------------------------------------------------------ outputs

void LiquidModel::OutputVelocity(MacField& v) const
{
	// The field the next step's interface moves with: invalid faces (air, and
	// narrow cut faces whose projected speed is not transported) re-extrapolated.
	ScratchFaces<std::uint8_t> known(&scratch_, valid);
	ExtrapolateVelocity(setup_.grid, v, known.f, options_.interfaceExtrapolationLayers, InterfaceLinearLayers(), pool_.get());
}

bool LiquidModel::Surface(MeshFrame& frame, std::string& error) const
{
	const Grid& g = setup_.grid;
	Pool* pool = pool_.get();
	const std::array<int,3> d{{g.n[0] + 2, g.n[1] + 2, g.n[2] + 2}};
	ScratchArray<double> fArray(&scratch_, std::size_t(d[0])*std::size_t(d[1])*std::size_t(d[2]));
	std::vector<double>& f = fArray.v;
	const bool solids = HasSolids();
	// Interior: phi with the solids carved out half a cell inside their surface;
	// the ghost layer |phi| of the nearest cell closes the surface on the walls.
	ForRows(pool, std::size_t(d[1])*std::size_t(d[2]), RowGrain(d[0]), [&](std::size_t r0, std::size_t r1) {
		for (std::size_t r = r0; r < r1; ++r) {
			const int J = int(r % std::size_t(d[1])), K = int(r/std::size_t(d[1]));
			for (int I = 0; I < d[0]; ++I) {
				const int i = std::min(std::max(I - 1, 0), g.n[0] - 1), j = std::min(std::max(J - 1, 0), g.n[1] - 1),
					k = std::min(std::max(K - 1, 0), g.n[2] - 1);
				double v = phi[g.C(i, j, k)];
				if (solids) {
					double s = 0;
					for (int m = 0; m < 8; ++m) s += solidNodes[g.N(i + (m & 1), j + ((m >> 1) & 1), k + ((m >> 2) & 1))];
					v = std::max(v, -(0.125*s + 0.5*g.h));
				}
				const bool ghost = I == 0 || J == 0 || K == 0 || I == d[0] - 1 || J == d[1] - 1 || K == d[2] - 1;
				f[Index(d, I, J, K)] = ghost ? std::fabs(v) + 1e-12*g.h : v;
			}
		}
	});
	IsoSurface iso;
	const V3 origin{{g.origin[0] - 0.5*g.h, g.origin[1] - 0.5*g.h, g.origin[2] - 0.5*g.h}};
	MarchingCubes(d, f, origin, g.h, iso, pool);
	if (CoupledSheets()) ClearSheets(d, f, iso);   // m7i
	const std::size_t ne = iso.edgeVertices, nv = iso.positions.size()/3;
	frame = MeshFrame();
	frame.positionUnits = "m";
	frame.velocityUnits = "m/s";
	frame.positions.resize(3*nv);
	frame.velocities.resize(3*nv);
	frame.normals.resize(3*nv);
	ScratchField vfField(&scratch_, u);
	OutputVelocity(vfField.field);
	const MacField& vf = vfField.field;
	const std::size_t strides[3] = {1, std::size_t(d[0]), std::size_t(d[0])*std::size_t(d[1])};
	auto gradient = [&](std::size_t s, V3& gr) {
		const int idx[3] = {int(s % std::size_t(d[0])), int((s/std::size_t(d[0])) % std::size_t(d[1])),
			int(s/(std::size_t(d[0])*std::size_t(d[1])))};
		for (int a = 0; a < 3; ++a) {
			const std::size_t lo = idx[a] > 0 ? s - strides[a] : s, hi = idx[a] + 1 < d[a] ? s + strides[a] : s;
			const double span = double((idx[a] > 0) + (idx[a] + 1 < d[a]));
			gr[a] = span > 0 ? (f[hi] - f[lo])/(span*g.h) : 0.0;
		}
	};
	auto edgeNormal = [&](std::size_t v) {
		const std::size_t s = std::size_t(iso.edges[v]/3);
		const int a = int(iso.edges[v] % 3);
		V3 ga, gb;
		gradient(s, ga);
		gradient(s + strides[a], gb);
		const double t = iso.t[v];
		return V3{{ga[0] + t*(gb[0] - ga[0]), ga[1] + t*(gb[1] - ga[1]), ga[2] + t*(gb[2] - ga[2])}};
	};
	ForRows(pool, nv, 1024, [&](std::size_t v0, std::size_t v1) {
		for (std::size_t v = v0; v < v1; ++v) {
			V3 n{{0, 0, 0}};
			if (v < ne) n = edgeNormal(v);
			else {
				// A centroid: the mean gradient of its loop.
				const std::size_t q = v - ne;
				for (std::uint32_t m = iso.loopStart[q]; m < iso.loopStart[q + 1]; ++m) {
					const V3 e = edgeNormal(iso.loopMembers[m]);
					for (int b = 0; b < 3; ++b) n[b] += e[b];
				}
			}
			const double len = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
			if (len > 0) for (double& x : n) x /= len;
			else n = {{0, 1, 0}};
			const V3 x{{iso.positions[3*v], iso.positions[3*v + 1], iso.positions[3*v + 2]}};
			const V3 vel = SampleVelocity(g, vf, x);
			for (int b = 0; b < 3; ++b) {
				frame.positions[3*v + std::size_t(b)] = Bits(x[b]);
				frame.velocities[3*v + std::size_t(b)] = Bits(vel[b]);
				frame.normals[3*v + std::size_t(b)] = Bits(n[b]);
			}
		}
	});
	frame.indices = std::move(iso.triangles);
	if (nv == 0) { frame.velocityUnits.clear(); frame.normals.clear(); }   // an empty surface (no liquid) is a valid empty mesh
	(void)error;
	return true;
}

void LiquidModel::ClearSheets(const std::array<int,3>& d, const std::vector<double>& f, IsoSurface& iso) const
{
	// m7i: the surface's vertices on the sample edges a coupled sheet crosses lie at the sheet (the
	// level set beside it is the distance to it) or past it, and the surface's facets, chords between
	// them over a cell, cross the sheet's own facets, chords between its vertices: seen from the dry
	// side the liquid's surface showed through the zero-thickness sheet in a fine speckle
	// (docs/SIMULATION_SOLVER_CONTRACT.md: a third of the surface vertices over a bag lay below the sheet,
	// by up to 0.045 h).  Each such vertex is moved towards the wet sample until it lies at least
	// 0.1 h from the crossed triangle's plane on the wet side (along the edge: 0.1 h / |n_a|, at most
	// 0.45 h, and never past the wet sample); the fans' centroids follow.  Output only.
	// m7l: the vertex lies where the wet side's own level set ends along the edge (the dry cell's second
	// value; at the sheet when that side's liquid reaches past it), at most up to that clearance: the
	// surface of a layer on a sheet lines the sheet (m7i-m7k: from the two cells' own values, pinned at
	// the sheet's distance on a one-sided sheet).
	const Grid& g = setup_.grid;
	const double h = g.h, clear = 0.1*h;
	const std::size_t strides[3] = {1, std::size_t(d[0]), std::size_t(d[0])*std::size_t(d[1])};
	bool moved = false;
	std::vector<double> second;
	barrier_.second.Evaluate(phi, second, pool_.get());
	for (std::size_t v = 0; v < iso.edgeVertices; ++v) {
		const std::size_t smp = std::size_t(iso.edges[v]/3);
		const int a = int(iso.edges[v] % 3);
		const int I[3] = {int(smp % std::size_t(d[0])), int((smp/std::size_t(d[0])) % std::size_t(d[1])), int(smp/(std::size_t(d[0])*std::size_t(d[1])))};
		// Samples I (cell I - 1) and I + e_a (cell I): interior cells only (not the ghost layer).
		bool inside = true;
		for (int m = 0; m < 3; ++m) inside = inside && I[m] >= 1 && I[m] <= g.n[m] - (m == a ? 1 : 0);
		if (!inside) continue;
		const std::size_t face = g.F(a, I[0] - (a == 0 ? 0 : 1), I[1] - (a == 1 ? 0 : 1), I[2] - (a == 2 ? 0 : 1));
		const auto it = std::lower_bound(sheetFaces_.begin(), sheetFaces_.end(), SheetCrossing{a, face}, [](const SheetCrossing& p, const SheetCrossing& q) {
			return p.axis != q.axis ? p.axis < q.axis : p.face < q.face; });
		if (it == sheetFaces_.end() || it->axis != a || it->face != face || !it->Barrier() || !sheets[it->sheet].Coupled()) continue;
		const double f0 = f[smp], f1 = f[smp + strides[a]];
		if ((f0 < 0) == (f1 < 0)) continue;
		const double na = std::fabs(it->normal[a]);
		const double reach = na > 0 ? std::min(0.45*h, clear/na) : 0.45*h;
		const double lo = g.origin[std::size_t(a)] + (I[a] - 0.5)*h, hi = lo + h;   // the two samples' coordinates along a
		const std::size_t lower = g.C(I[0] - 1, I[1] - 1, I[2] - 1), upper = lower + (a == 0 ? 1 : a == 1 ? std::size_t(g.n[0]) : std::size_t(g.n[0])*std::size_t(g.n[1]));
		double x = iso.positions[3*v + std::size_t(a)];
		if (f0 < 0) {   // wet at the lower sample
			const double q = Across(lower, upper, second);
			x = std::max(lo, std::min(q < 0 ? hi : lo + f0/(f0 - q)*h, it->s - reach));
		} else {
			const double q = Across(upper, lower, second);
			x = std::min(hi, std::max(q < 0 ? lo : hi - f1/(f1 - q)*h, it->s + reach));
		}
		if (x != iso.positions[3*v + std::size_t(a)]) {
			iso.positions[3*v + std::size_t(a)] = x;
			iso.t[v] = (x - lo)/h;
			moved = true;
		}
	}
	if (!moved) return;
	for (std::size_t q = 0; q + 1 < iso.loopStart.size(); ++q) {
		double x[3] = {0, 0, 0};
		const std::uint32_t b = iso.loopStart[q], e = iso.loopStart[q + 1];
		for (std::uint32_t m = b; m < e; ++m) for (int a = 0; a < 3; ++a) x[a] += iso.positions[3*std::size_t(iso.loopMembers[m]) + std::size_t(a)];
		for (int a = 0; a < 3; ++a) iso.positions[3*(iso.edgeVertices + q) + std::size_t(a)] = x[a]/double(e - b);
	}
}

bool LiquidModel::Fields(GridFrame& frame, std::string& error) const
{
	const Grid& g = setup_.grid;
	const std::size_t n = g.Cells();
	frame = GridFrame();
	auto channel = [&](const char* name, const char* units, std::uint8_t components, const std::function<double(std::size_t, int)>& value) {
		GridChannel c;
		c.name = name;
		c.units = units;
		c.components = components;
		c.origin = {{0, 0, 0}};
		c.dimensions = {{std::uint32_t(g.n[0]), std::uint32_t(g.n[1]), std::uint32_t(g.n[2])}};
		c.indexToWorld = {{g.h, 0, 0, g.origin[0] + 0.5*g.h, 0, g.h, 0, g.origin[1] + 0.5*g.h, 0, 0, g.h, g.origin[2] + 0.5*g.h, 0, 0, 0, 1}};
		c.background = {{0, 0, 0}};
		GridBlock b;
		b.origin = {{0, 0, 0}};
		b.dimensions = c.dimensions;
		b.constant = false;
		b.active.assign((n + 7)/8, 0xff);
		if (n % 8) b.active.back() = std::uint8_t((1u << (n % 8)) - 1);
		b.values.resize(n*components);
		for (std::size_t i = 0; i < n; ++i) for (int m = 0; m < components; ++m) b.values[components*i + std::size_t(m)] = Bits(value(i, m));
		c.blocks.push_back(std::move(b));
		frame.channels.push_back(std::move(c));
	};
	channel("phi", "m", 1, [&](std::size_t i, int) { return phi[i]; });
	channel("pressure", "Pa", 1, [&](std::size_t i, int) { return Pressure(i); });
	ScratchFaces<double> cArrays(&scratch_, ScratchRoom(), std::array<std::size_t,3>{{n, n, n}});   // sized by CellVelocity
	std::array<std::vector<double>,3>& c = cArrays.f;
	{
		ScratchField vf(&scratch_, u);
		OutputVelocity(vf.field);
		CellVelocity(g, vf.field, c, pool_.get());
	}
	channel("velocity", "m/s", 3, [&](std::size_t i, int m) { return c[std::size_t(m)][i]; });
	(void)error;
	return true;
}

namespace {
constexpr double kLiquidPi = 3.14159265358979323846;

// Connected components of wet cells (phi < 0 and open if solids exist), 6-connected.
struct WetComponent {
	std::vector<std::size_t> cells;
	double volume = 0.0;
	double effectiveDiameter = 0.0;
	bool touchesSource = false;
	bool touchesFloor = false;
};

void FindWetComponents(const Grid& g, const std::vector<double>& phi, const std::vector<double>* openCells,
	const std::vector<LiquidSource>& sources, std::vector<WetComponent>& components,
	std::vector<int>& cellComponent)
{
	const std::size_t nCells = g.Cells();
	const double h = g.h, cellVol = h*h*h;
	const double eps = 1.5*h;
	auto smoothFill = [&](double p) -> double {
		if (p < -eps) return 1.0;
		if (p > eps) return 0.0;
		return 1.0 - 0.5*(1.0 + p/eps + std::sin(kLiquidPi*p/eps)/kLiquidPi);
	};
	components.clear();
	cellComponent.assign(nCells, -1);
	std::vector<std::size_t> queue;
	queue.reserve(256);
	for (int k = 0; k < g.n[2]; ++k)
		for (int j = 0; j < g.n[1]; ++j)
			for (int i = 0; i < g.n[0]; ++i) {
				const std::size_t start = g.C(i, j, k);
				if (cellComponent[start] >= 0 || !(phi[start] < 0.0)) continue;
				if (openCells && !openCells->empty() && !((*openCells)[start] > 0.0)) continue;
				const int cid = static_cast<int>(components.size());
				components.emplace_back();
				WetComponent& comp = components.back();
				cellComponent[start] = cid;
				queue.clear();
				queue.push_back(start);
				std::size_t head = 0;
				while (head < queue.size()) {
					const std::size_t c = queue[head++];
					comp.cells.push_back(c);
					const int cx = static_cast<int>(c % std::size_t(g.n[0]));
					const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
					const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
					if (cz == 0 || (openCells && !openCells->empty() && cz > 0 &&
					                !((*openCells)[g.C(cx, cy, cz - 1)] > 0.0)))
						comp.touchesFloor = true;
					const double frac = (openCells && !openCells->empty()) ? (*openCells)[c] : 1.0;
					comp.volume += smoothFill(phi[c]) * frac * cellVol;
					if (!sources.empty() && !comp.touchesSource) {
						const V3 pos = g.CellCentre(cx, cy, cz);
						for (const LiquidSource& src : sources) {
							if (src.kind == LiquidSource::Kind::Drain) continue;
							if (src.Distance(pos) <= h) {
								comp.touchesSource = true;
								break;
							}
						}
					}
					const int nbrs[6][3] = {{cx - 1, cy, cz}, {cx + 1, cy, cz},
						{cx, cy - 1, cz}, {cx, cy + 1, cz}, {cx, cy, cz - 1}, {cx, cy, cz + 1}};
					for (int dir = 0; dir < 6; ++dir) {
						const int nx = nbrs[dir][0], ny = nbrs[dir][1], nz = nbrs[dir][2];
						if (nx < 0 || nx >= g.n[0] || ny < 0 || ny >= g.n[1] || nz < 0 || nz >= g.n[2]) continue;
						const std::size_t nb = g.C(nx, ny, nz);
						if (cellComponent[nb] >= 0 || !(phi[nb] < 0.0)) continue;
						if (openCells && !openCells->empty() && !((*openCells)[nb] > 0.0)) continue;
						cellComponent[nb] = cid;
						queue.push_back(nb);
					}
				}
				comp.effectiveDiameter = comp.volume > 0.0 ? std::cbrt(6.0 * comp.volume / kLiquidPi) : 0.0;
			}
}
} // namespace

void LiquidModel::ComputePuddleFlags(std::vector<float>& flags) const
{
	const Grid& g = setup_.grid;
	flags.assign(g.Cells(), 0.0f);
	std::vector<WetComponent> components;
	std::vector<int> cellComponent;
	FindWetComponents(g, phi, HasSolids() ? &openCells : nullptr, setup_.sources, components, cellComponent);
	const double puddleMinDiameter = 2.5 * g.h;
	for (std::size_t c = 0; c < g.Cells(); ++c) {
		const int cid = cellComponent[c];
		if (cid >= 0 && components[std::size_t(cid)].effectiveDiameter >= puddleMinDiameter)
			flags[c] = 1.0f;
	}
}

bool LiquidModel::LiquidStateFrame(GridFrame& frame, std::string& error) const
{
	const Grid& g = setup_.grid;
	const std::size_t n = g.Cells();
	std::vector<float> puddleFlags;
	ComputePuddleFlags(puddleFlags);
	frame = GridFrame();
	auto channel = [&](const char* name, const char* units, std::uint8_t components, const std::function<double(std::size_t, int)>& value) {
		GridChannel c;
		c.name = name;
		c.units = units;
		c.components = components;
		c.origin = {{0, 0, 0}};
		c.dimensions = {{std::uint32_t(g.n[0]), std::uint32_t(g.n[1]), std::uint32_t(g.n[2])}};
		c.indexToWorld = {{g.h, 0, 0, g.origin[0] + 0.5*g.h, 0, g.h, 0, g.origin[1] + 0.5*g.h, 0, 0, g.h, g.origin[2] + 0.5*g.h, 0, 0, 0, 1}};
		c.background = {{0, 0, 0}};
		GridBlock b;
		b.origin = {{0, 0, 0}};
		b.dimensions = c.dimensions;
		b.constant = false;
		b.active.assign((n + 7)/8, 0xff);
		if (n % 8) b.active.back() = std::uint8_t((1u << (n % 8)) - 1);
		b.values.resize(n*components);
		for (std::size_t i = 0; i < n; ++i) for (int m = 0; m < components; ++m) b.values[components*i + std::size_t(m)] = Bits(value(i, m));
		c.blocks.push_back(std::move(b));
		frame.channels.push_back(std::move(c));
	};
	channel("phi", "m", 1, [&](std::size_t i, int) { return phi[i]; });
	channel("puddle_flag", "1", 1, [&](std::size_t i, int) { return static_cast<double>(puddleFlags[i]); });
	ScratchFaces<double> cArrays(&scratch_, ScratchRoom(), std::array<std::size_t,3>{{n, n, n}});
	std::array<std::vector<double>,3>& c = cArrays.f;
	{
		ScratchField vf(&scratch_, u);
		OutputVelocity(vf.field);
		CellVelocity(g, vf.field, c, pool_.get());
	}
	channel("velocity", "m/s", 3, [&](std::size_t i, int m) { return c[std::size_t(m)][i]; });
	(void)error;
	return true;
}

void LiquidModel::ExtractBreakupParcels(std::vector<BreakupParcel>& out, double& extractedVolume,
	V3& extractedMomentum, double temperatureK)
{
	out.clear();
	extractedVolume = 0.0;
	extractedMomentum = {{0.0, 0.0, 0.0}};
	const Grid& g = setup_.grid;
	const double h = g.h;
	const double breakupMaxDiameter = 1.5 * h;
	std::vector<WetComponent> components;
	std::vector<int> cellComponent;
	FindWetComponents(g, phi, HasSolids() ? &openCells : nullptr, setup_.sources, components, cellComponent);

	std::vector<std::size_t> selected;
	for (std::size_t cid = 0; cid < components.size(); ++cid) {
		const WetComponent& comp = components[cid];
		if (!comp.touchesSource && !comp.touchesFloor && comp.volume > 0.0 && comp.effectiveDiameter < breakupMaxDiameter)
			selected.push_back(cid);
	}
	if (selected.empty()) return;

	const double vBefore = Volume();
	const V3 pBefore = FluidMomentum();

	// Compute per-component centroid and local velocity before clearing.
	std::vector<std::uint8_t> removedCell(g.Cells(), 0u);
	std::vector<V3> centroids(selected.size(), V3{{0.0, 0.0, 0.0}});
	std::vector<V3> velocities(selected.size(), V3{{0.0, 0.0, 0.0}});
	std::vector<double> rawVolumes(selected.size(), 0.0);
	double rawVolumeSum = 0.0;
	for (std::size_t s = 0; s < selected.size(); ++s) {
		const WetComponent& comp = components[selected[s]];
		rawVolumes[s] = comp.volume;
		rawVolumeSum += comp.volume;
		V3 posSum{{0.0, 0.0, 0.0}}, velSum{{0.0, 0.0, 0.0}};
		double wSum = 0.0;
		for (std::size_t c : comp.cells) {
			removedCell[c] = 1u;
			const int cx = static_cast<int>(c % std::size_t(g.n[0]));
			const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
			const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
			const V3 pos = g.CellCentre(cx, cy, cz);
			const double w = std::max(1.0e-12, -phi[c]);
			wSum += w;
			for (int a = 0; a < 3; ++a) posSum[std::size_t(a)] += w * pos[std::size_t(a)];
			const double vx = 0.5 * (u.u[0][g.F(0, cx, cy, cz)] + u.u[0][g.F(0, cx + 1, cy, cz)]);
			const double vy = 0.5 * (u.u[1][g.F(1, cx, cy, cz)] + u.u[1][g.F(1, cx, cy + 1, cz)]);
			const double vz = 0.5 * (u.u[2][g.F(2, cx, cy, cz)] + u.u[2][g.F(2, cx, cy, cz + 1)]);
			velSum[0] += w * vx; velSum[1] += w * vy; velSum[2] += w * vz;
		}
		for (int a = 0; a < 3; ++a) {
			centroids[s][std::size_t(a)] = posSum[std::size_t(a)] / wSum;
			velocities[s][std::size_t(a)] = velSum[std::size_t(a)] / wSum;
		}
		// Clear component cells well past the 1.5*h smooth Heaviside band.
		for (std::size_t c : comp.cells)
			phi[c] = std::max(std::fabs(phi[c]), 1.6 * h);
	}
	// Clear face validity on air-air faces touching removed cells so OutputVelocity
	// does not seed extrapolation from stale extracted-droplet velocities.
	for (int a = 0; a < 3; ++a) {
		if (g.n[a] == 1) continue;
		const auto d = g.FaceDims(a);
		for (int k = 0; k < d[2]; ++k)
			for (int j = 0; j < d[1]; ++j)
				for (int i = 0; i < d[0]; ++i) {
					const int idx[3] = {i, j, k};
					if (idx[a] == 0 || idx[a] == g.n[a]) continue;
					int lo[3] = {i, j, k};
					--lo[a];
					const std::size_t cL = g.C(lo[0], lo[1], lo[2]), cR = g.C(i, j, k);
					if ((removedCell[cL] || removedCell[cR]) && phi[cL] >= 0.0 && phi[cR] >= 0.0) {
						valid[a][g.F(a, i, j, k)] = 0u;
					}
				}
	}

	// Remove negative (liquid) marker particles inside cleared cells so particle
	// level-set correction cannot resurrect an extracted breakup droplet.
	if (options_.particles) {
		const auto& oldPs = particles.Particles();
		std::vector<MarkerParticles::Particle> kept;
		kept.reserve(oldPs.size());
		for (const auto& pt : oldPs) {
			if (pt.sign < 0.0) {
				const int ix = static_cast<int>(std::floor((pt.x[0] - g.origin[0]) / h));
				const int iy = static_cast<int>(std::floor((pt.x[1] - g.origin[1]) / h));
				const int iz = static_cast<int>(std::floor((pt.x[2] - g.origin[2]) / h));
				if (ix >= 0 && ix < g.n[0] && iy >= 0 && iy < g.n[1] && iz >= 0 && iz < g.n[2] &&
					removedCell[g.C(ix, iy, iz)])
					continue;
			}
			kept.push_back(pt);
		}
		particles.SetState(std::move(kept), particles.NextId(), options_.particle);
	}

	const double vAfter = Volume();
	const V3 pAfter = FluidMomentum();
	extractedVolume = std::max(0.0, vBefore - vAfter);
	for (int a = 0; a < 3; ++a)
		extractedMomentum[std::size_t(a)] = pBefore[std::size_t(a)] - pAfter[std::size_t(a)];
	targetVolume_ = std::max(0.0, targetVolume_ - extractedVolume);

	if (!(extractedVolume > 0.0) || !(rawVolumeSum > 0.0)) return;
	const double totalMass = setup_.density * extractedVolume;
	out.resize(selected.size());
	V3 rawMomentum{{0.0, 0.0, 0.0}};
	for (std::size_t s = 0; s < selected.size(); ++s) {
		const double m = totalMass * (rawVolumes[s] / rawVolumeSum);
		out[s].position = centroids[s];
		out[s].velocity = velocities[s];
		out[s].mass = m;
		out[s].radius = std::cbrt(3.0 * m / (4.0 * kLiquidPi * setup_.density));
		out[s].temperatureK = temperatureK;
		for (int a = 0; a < 3; ++a) rawMomentum[std::size_t(a)] += m * velocities[s][std::size_t(a)];
	}
	// Exact momentum closure: adjust parcel velocities uniformly by the small
	// subcell/ghost-fluid residual so sum(m_s v_s) == dP_MAC to machine precision.
	for (int a = 0; a < 3; ++a) {
		const double dv = (extractedMomentum[std::size_t(a)] - rawMomentum[std::size_t(a)]) / totalMass;
		for (auto& bp : out) bp.velocity[std::size_t(a)] += dv;
	}
}

bool LiquidModel::AbsorbLiquidDeposition(const std::vector<double>& cellMassKG,
	const std::array<std::vector<double>, 3>& cellMomentumKGMPerS,
	double& absorbedVolume, V3& absorbedMomentum, std::string& error)
{
	absorbedVolume = 0.0;
	absorbedMomentum = {{0.0, 0.0, 0.0}};
	const Grid& g = setup_.grid;
	const std::size_t nCells = g.Cells();
	if (cellMassKG.size() != nCells || cellMomentumKGMPerS[0].size() != nCells ||
		cellMomentumKGMPerS[1].size() != nCells || cellMomentumKGMPerS[2].size() != nCells) {
		error = "liquid_deposition arrays do not match liquid grid";
		return false;
	}
	auto openCell = [&](std::size_t c) { return !HasSolids() || openCells[c] > 0.0; };
	auto isTerrainFloor = [&](std::size_t c) {
		const int cx = static_cast<int>(c % std::size_t(g.n[0]));
		const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
		const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
		return cz == 0 || (HasSolids() && cz > 0 && !openCell(g.C(cx, cy, cz - 1)));
	};
	double totalMass = 0.0;
	V3 totalMom{{0.0, 0.0, 0.0}};
	std::vector<std::uint8_t> depCell(nCells, 0u);
	for (std::size_t c = 0; c < nCells; ++c) {
		if (!std::isfinite(cellMassKG[c]) || cellMassKG[c] < 0.0) {
			error = "liquid_deposition mass is negative or non-finite";
			return false;
		}
		for (int a = 0; a < 3; ++a) {
			if (!std::isfinite(cellMomentumKGMPerS[std::size_t(a)][c])) {
				error = "liquid_deposition momentum is non-finite";
				return false;
			}
			totalMom[std::size_t(a)] += cellMomentumKGMPerS[std::size_t(a)][c];
		}
		if (cellMassKG[c] > 0.0) {
			totalMass += cellMassKG[c];
			std::size_t targetC = c;
			if (!openCell(targetC)) {
				const int cx = static_cast<int>(c % std::size_t(g.n[0]));
				const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
				const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
				for (int kz = cz + 1; kz < g.n[2]; ++kz) {
					const std::size_t up = g.C(cx, cy, kz);
					if (openCell(up)) {
						targetC = up;
						break;
					}
				}
			}
			depCell[targetC] = 1u;
		}
	}
	if (!(totalMass > 0.0)) return true;

	const double dV = totalMass / setup_.density;
	const double vBefore = Volume();
	const V3 pBefore = FluidMomentum();
	const double targetV = vBefore + dV;
	const double h = g.h;
	const double eps = 1.5 * h;

	// Build interface support near deposited cells (including dry deposited floor
	// cells so rain can nucleate puddles locally on a dry floor without flooding
	// the entire domain).
	std::vector<std::size_t> support;
	std::vector<std::uint8_t> inSupport(nCells, 0u);
	for (int k = 0; k < g.n[2]; ++k)
		for (int j = 0; j < g.n[1]; ++j)
			for (int i = 0; i < g.n[0]; ++i) {
				const std::size_t c = g.C(i, j, k);
				if (!openCell(c) || std::fabs(phi[c]) >= eps) continue;
				bool nearDep = false;
				for (int dk = -2; dk <= 2 && !nearDep; ++dk)
					for (int dj = -2; dj <= 2 && !nearDep; ++dj)
						for (int di = -2; di <= 2 && !nearDep; ++di) {
							const int x = i + di, y = j + dj, z = k + dk;
							if (x >= 0 && x < g.n[0] && y >= 0 && y < g.n[1] && z >= 0 && z < g.n[2] &&
								depCell[g.C(x, y, z)])
								nearDep = true;
						}
				if (nearDep) {
					support.push_back(c);
					inSupport[c] = 1u;
				}
			}
	// Also include dry deposited cells (and their immediate floor-layer neighbors when
	// nucleating a fresh puddle) so dry-floor rain nucleates smoothly where it lands.
	bool anyFloorDep = false;
	for (std::size_t c = 0; c < nCells; ++c) {
		if (!depCell[c]) continue;
		if (isTerrainFloor(c)) anyFloorDep = true;
		if (inSupport[c] || !openCell(c)) continue;
		support.push_back(c);
		inSupport[c] = 1u;
	}
	if (support.empty()) {
		for (std::size_t c = 0; c < nCells; ++c)
			if (openCell(c) && std::fabs(phi[c]) < eps) support.push_back(c);
	}
	if (support.empty() && HasSolids()) {
		for (int k = 0; k < g.n[2]; ++k)
			for (int j = 0; j < g.n[1]; ++j)
				for (int i = 0; i < g.n[0]; ++i) {
					const std::size_t c = g.C(i, j, k);
					if (!openCell(c) || inSupport[c]) continue;
					bool adj = false;
					const int nbrs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
					for (int d = 0; d < 4 && !adj; ++d) {
						const int nx = i + nbrs[d][0], ny = j + nbrs[d][1];
						if (nx >= 0 && nx < g.n[0] && ny >= 0 && ny < g.n[1] &&
							depCell[g.C(nx, ny, k)])
							adj = true;
					}
					if (adj) {
						support.push_back(c);
						inSupport[c] = 1u;
						if (isTerrainFloor(c)) anyFloorDep = true;
					}
				}
	}
	if (support.empty()) {
		error = "liquid_deposition has no open cells to absorb water";
		return false;
	}

	const std::vector<double> phiOrig = phi;
	std::vector<double> phiBase = phi;
	// Clamp dry support cells to eps (where H(-eps) == 0 exactly) so evalShift(delta)
	// nucleates dry cells in sync with existing free-surface cells while remaining
	// strictly monotone and preserving evalShift(0) == vBefore.
	for (std::size_t c : support)
		if (phiBase[c] > eps) phiBase[c] = eps;
	auto evalShift = [&](double delta) -> double {
		for (std::size_t c : support) phi[c] = phiBase[c] - delta;
		return Volume();
	};
	double lo = 0.0, hi = 0.25 * h;
	while (hi < 8.0 * h && evalShift(hi) < targetV) hi *= 2.0;
	if (evalShift(hi) < targetV) {
		// Progressively expand local support around deposited/interface cells (horizontally
		// first so floor puddles spread outward, then vertically) before falling back to
		// all open cells in the domain.
		std::vector<std::size_t> frontier = support;
		while (evalShift(8.0 * h) < targetV && !frontier.empty()) {
			std::vector<std::size_t> next;
			auto expandDir = [&](int di, int dj, int dk) {
				for (std::size_t c : frontier) {
					const int cx = static_cast<int>(c % std::size_t(g.n[0]));
					const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
					const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
					const int nx = cx + di, ny = cy + dj, nz = cz + dk;
					if (nx < 0 || nx >= g.n[0] || ny < 0 || ny >= g.n[1] || nz < 0 || nz >= g.n[2]) continue;
					const std::size_t nb = g.C(nx, ny, nz);
					if (inSupport[nb] || !openCell(nb)) continue;
					inSupport[nb] = 1u;
					if (phiBase[nb] > eps) phiBase[nb] = eps;
					support.push_back(nb);
					next.push_back(nb);
				}
			};
			expandDir(-1, 0, 0);
			expandDir(1, 0, 0);
			expandDir(0, -1, 0);
			expandDir(0, 1, 0);
			if (next.empty()) {
				expandDir(0, 0, 1);
				expandDir(0, 0, -1);
			}
			frontier.swap(next);
		}
		hi = 0.25 * h;
		while (hi < 8.0 * h && evalShift(hi) < targetV) hi *= 2.0;
		if (evalShift(hi) < targetV) {
			support.clear();
			double maxPhi = 0.0;
			for (std::size_t c = 0; c < nCells; ++c) {
				if (openCell(c)) {
					support.push_back(c);
					if (phiOrig[c] > maxPhi) maxPhi = phiOrig[c];
				}
			}
			phi = phiOrig;
			phiBase = phiOrig;
			const double hiCap = std::max(32.0 * h, maxPhi + 2.0 * eps);
			hi = 0.25 * h;
			while (hi < hiCap && evalShift(hi) < targetV) hi = std::min(hiCap, hi * 2.0);
			if (evalShift(hi) < targetV) {
				phi = phiOrig;
				error = "liquid_deposition exceeds open domain liquid capacity";
				return false;
			}
		}
	}
	for (int iter = 0; iter < 56; ++iter) {
		const double mid = 0.5 * (lo + hi);
		if (evalShift(mid) < targetV) lo = mid;
		else hi = mid;
	}
	const double vAfter = evalShift(0.5 * (lo + hi));
	absorbedVolume = vAfter - vBefore;
	const double targetVolBefore = targetVolume_;
	targetVolume_ += absorbedVolume;

	// If dry floor cells were newly nucleated, pull far-away sentinel phi values (+domainDiag)
	// on immediate neighbors of newly wet cells down to 2*h (> eps = 1.5*h so Volume() is
	// unchanged by even 1 ULP, while GhostTheta and Marching Cubes see a clean distance gradient).
	if (anyFloorDep) {
		for (std::size_t c : support) {
			if (!(phi[c] < 0.0)) continue;
			const int cx = static_cast<int>(c % std::size_t(g.n[0]));
			const int cy = static_cast<int>((c / std::size_t(g.n[0])) % std::size_t(g.n[1]));
			const int cz = static_cast<int>(c / (std::size_t(g.n[0]) * std::size_t(g.n[1])));
			const int nbrs[6][3] = {{cx - 1, cy, cz}, {cx + 1, cy, cz},
			                        {cx, cy - 1, cz}, {cx, cy + 1, cz},
			                        {cx, cy, cz - 1}, {cx, cy, cz + 1}};
			for (int dir = 0; dir < 6; ++dir) {
				const int nx = nbrs[dir][0], ny = nbrs[dir][1], nz = nbrs[dir][2];
				if (nx < 0 || nx >= g.n[0] || ny < 0 || ny >= g.n[1] || nz < 0 || nz >= g.n[2]) continue;
				const std::size_t nb = g.C(nx, ny, nz);
				if (phi[nb] > 2.0 * h) phi[nb] = 2.0 * h;
			}
		}
	}

	// Clear any positive (air) marker particles that became submerged so particle
	// correction does not erode the newly absorbed water on the next step.
	if (options_.particles) {
		const auto& oldPs = particles.Particles();
		std::vector<MarkerParticles::Particle> kept;
		kept.reserve(oldPs.size());
		for (const auto& pt : oldPs) {
			if (pt.sign > 0.0) {
				const int ix = static_cast<int>(std::floor((pt.x[0] - g.origin[0]) / h));
				const int iy = static_cast<int>(std::floor((pt.x[1] - g.origin[1]) / h));
				const int iz = static_cast<int>(std::floor((pt.x[2] - g.origin[2]) / h));
				if (ix >= 0 && ix < g.n[0] && iy >= 0 && iy < g.n[1] && iz >= 0 && iz < g.n[2] &&
					phi[g.C(ix, iy, iz)] < 0.0)
					continue;
			}
			kept.push_back(pt);
		}
		particles.SetState(std::move(kept), particles.NextId(), options_.particle);
	}

	// Mark newly wetted interior faces valid and apply exact momentum impulse so
	// FluidMomentum() == pBefore + totalMom to machine precision.
	std::vector<FaceTheta> surface;
	SheetFreeSurface(surface);
	PressureOptions po;
	po.thetaMin = options_.pressure.thetaMin;
	po.faceTheta = &surface;
	const V3 pMid = FluidMomentum();
	const double cellMassScale = setup_.density * h * h * h;
	for (int a = 0; a < 3; ++a) {
		if (g.n[a] == 1) continue;
		const double residual = (pBefore[std::size_t(a)] + totalMom[std::size_t(a)]) - pMid[std::size_t(a)];
		const auto d = g.FaceDims(a);
		std::vector<std::size_t> localFaces, allFaces;
		double localMass = 0.0, allMass = 0.0;
		for (int k = 0; k < d[2]; ++k)
			for (int j = 0; j < d[1]; ++j)
				for (int i = 0; i < d[0]; ++i) {
					const int idx[3] = {i, j, k};
					if (idx[a] == 0 || idx[a] == g.n[a]) continue;
					const std::size_t f = g.F(a, i, j, k);
					const double A = fraction[a][f];
					if (!(A > 0.0)) continue;
					int loIdx[3] = {i, j, k};
					--loIdx[a];
					const std::size_t cL = g.C(loIdx[0], loIdx[1], loIdx[2]), cR = g.C(i, j, k);
					const double pl = phi[cL], pr = phi[cR];
					double w = 0.0;
					if (pl < 0.0 && pr < 0.0) w = A;
					else if (pl < 0.0) w = A * GhostTheta(po, a, f, pl, pr);
					else if (pr < 0.0) w = A * GhostTheta(po, a, f, pr, pl);
					if (!(w > 0.0)) continue;
					valid[a][f] = 1u;
					const double fm = w * cellMassScale;
					allMass += fm;
					allFaces.push_back(f);
					if (depCell[cL] || depCell[cR]) {
						localMass += fm;
						localFaces.push_back(f);
					}
				}
		if (anyFloorDep) {
			// Rain impacting the solid floor (cz == 0) or a shallow floor puddle transfers
			// its downward normal impulse (a == 2) into the floor wall; tangential impulse
			// is capped by physical mass so thin ghost-theta faces never suffer 1/thetaMin
			// velocity spikes that blow the puddle out of the domain or stall CFL substepping.
			if (a != 2 && localMass > 0.0) {
				const double du = residual / std::max(localMass, totalMass);
				for (std::size_t f : localFaces) u.u[a][f] += du;
			}
		} else if (localMass > 1.0e-12 * totalMass) {
			const double du = residual / localMass;
			for (std::size_t f : localFaces) u.u[a][f] += du;
		} else if (allMass > 0.0) {
			const double du = residual / allMass;
			for (std::size_t f : allFaces) u.u[a][f] += du;
		} else if (std::fabs(residual) > 1.0e-12) {
			phi = phiOrig;
			targetVolume_ = targetVolBefore;
			absorbedVolume = 0.0;
			error = "liquid_deposition has no wet face support to carry deposited momentum";
			return false;
		}
	}
	const V3 pAfter = FluidMomentum();
	for (int a = 0; a < 3; ++a)
		absorbedMomentum[std::size_t(a)] = pAfter[std::size_t(a)] - pBefore[std::size_t(a)];
	return true;
}

bool LiquidModel::Points(PointsFrame& frame, std::string& error) const
{
	const Grid& g = setup_.grid;
	frame = PointsFrame();
	frame.lengthUnits = "m";
	const auto& ps = particles.Particles();
	if (ps.empty()) { (void)error; return true; }
	frame.velocityUnits = "m/s";
	PointAttribute sign{"sign", "1", 1, {}};
	ScratchField vfField(&scratch_, u);
	OutputVelocity(vfField.field);
	const MacField& vf = vfField.field;
	for (const auto& p : ps) {
		const V3 v = SampleVelocity(g, vf, p.x);
		for (int a = 0; a < 3; ++a) { frame.positions.push_back(Bits(p.x[a])); frame.velocities.push_back(Bits(v[a])); }
		frame.radii.push_back(Bits(p.radius));
		frame.ids.push_back(p.id);
		sign.values.push_back(Bits(p.sign));
	}
	frame.attributes.push_back(std::move(sign));
	(void)error;
	return true;
}

} } }
