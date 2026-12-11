//////////////////////////////////////////////////////////////////////
//
//  ClothLinearAlgebra.cpp - Symmetric 3x3 block-sparse matrix (CSR +
//  contact extension), PCG (Jacobi/SGS/Cholesky/multigrid), geometric
//  line-smoothed multigrid, banded & RCM envelope Cholesky, and
//  corotated elements (deterministic chunked dot products).
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "ClothLinearAlgebra.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace RISE { namespace Simulation { namespace Cloth {

// ------------------------------------------------------------------ 3x3 block sparse matrix

// Builds symmetric CSR 3x3 block sparsity from vertex pairs (always includes diagonals).
void BlockMatrix::Build(std::uint32_t blocks, const std::vector<std::pair<std::uint32_t,std::uint32_t>>& pairs)
{
	n_ = blocks;
	std::vector<std::vector<std::uint32_t>> rows(blocks);
	for (std::uint32_t i = 0; i < blocks; ++i) rows[i].push_back(i);
	for (const auto& p : pairs) {
		if (p.first == p.second) continue;
		rows[p.first].push_back(p.second);
		rows[p.second].push_back(p.first);
	}
	rowStart_.assign(blocks + 1, 0);
	column_.clear();
	diagonal_.assign(blocks, 0);
	for (std::uint32_t i = 0; i < blocks; ++i) {
		auto& r = rows[i];
		std::sort(r.begin(), r.end());
		r.erase(std::unique(r.begin(), r.end()), r.end());
		rowStart_[i] = column_.size();
		for (std::uint32_t j : r) {
			if (j == i) diagonal_[i] = column_.size();
			column_.push_back(j);
		}
	}
	rowStart_[blocks] = column_.size();
	values_.assign(9*column_.size(), 0.0);
}

std::size_t BlockMatrix::Slot(std::uint32_t i, std::uint32_t j) const
{
	const auto begin = column_.begin() + static_cast<std::ptrdiff_t>(rowStart_[i]);
	const auto end = column_.begin() + static_cast<std::ptrdiff_t>(rowStart_[i+1]);
	const auto it = std::lower_bound(begin, end, j);
	if (it != end && *it == j) return static_cast<std::size_t>(it - column_.begin());
	// The extension, sorted by (row, column).
	std::size_t lo = 0, hi = extRow_.size();
	while (lo < hi) {
		const std::size_t mid = (lo + hi)/2;
		if (extRow_[mid] < i || (extRow_[mid] == i && extColumn_[mid] < j)) lo = mid + 1; else hi = mid;
	}
	return column_.size() + lo;
}

// Registers off-pattern symmetric pairs (e.g. dynamic self-collision blocks) in a sorted extension list.
void BlockMatrix::Extend(const std::vector<std::pair<std::uint32_t,std::uint32_t>>& pairs)
{
	std::vector<std::pair<std::uint32_t,std::uint32_t>> blocks;
	blocks.reserve(2*pairs.size());
	for (const auto& p : pairs) {
		if (p.first == p.second) continue;
		const auto begin = column_.begin() + static_cast<std::ptrdiff_t>(rowStart_[p.first]);
		const auto end = column_.begin() + static_cast<std::ptrdiff_t>(rowStart_[p.first + 1]);
		const auto it = std::lower_bound(begin, end, p.second);
		if (it != end && *it == p.second) continue;
		blocks.emplace_back(p.first, p.second);
		blocks.emplace_back(p.second, p.first);
	}
	std::sort(blocks.begin(), blocks.end());
	blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
	extRow_.resize(blocks.size());
	extColumn_.resize(blocks.size());
	for (std::size_t k = 0; k < blocks.size(); ++k) { extRow_[k] = blocks[k].first; extColumn_[k] = blocks[k].second; }
	values_.resize(9*(column_.size() + blocks.size()));
	std::fill(values_.begin() + static_cast<std::ptrdiff_t>(9*column_.size()), values_.end(), 0.0);
}

void BlockMatrix::Zero()
{
	std::fill(values_.begin(), values_.end(), 0.0);
}

// Parallel CSR SpMV over pattern blocks, followed by sequential accumulation of extension blocks.
void BlockMatrix::Multiply(const std::vector<double>& x, std::vector<double>& y, ParallelPool* pool) const
{
	MultiplyPattern(x, y, pool);
	const std::size_t base = column_.size();
	for (std::size_t k = 0; k < extRow_.size(); ++k) {
		const double* b = &values_[9*(base + k)];
		const double* v = &x[3*static_cast<std::size_t>(extColumn_[k])];
		double* out = &y[3*static_cast<std::size_t>(extRow_[k])];
		out[0] += b[0]*v[0] + b[1]*v[1] + b[2]*v[2];
		out[1] += b[3]*v[0] + b[4]*v[1] + b[5]*v[2];
		out[2] += b[6]*v[0] + b[7]*v[1] + b[8]*v[2];
	}
}

void BlockMatrix::MultiplyPattern(const std::vector<double>& x, std::vector<double>& y, ParallelPool* pool) const
{
	y.resize(3*static_cast<std::size_t>(n_));
	constexpr std::size_t rows = 256;
	ParallelFor(pool, Chunks(n_, rows), [&](std::size_t c) {
		const std::uint32_t end = static_cast<std::uint32_t>(std::min<std::size_t>(n_, (c + 1)*rows));
		for (std::uint32_t i = static_cast<std::uint32_t>(c*rows); i < end; ++i) {
			double s0 = 0, s1 = 0, s2 = 0;
			for (std::size_t k = rowStart_[i]; k < rowStart_[i+1]; ++k) {
				const double* b = &values_[9*k];
				const double* v = &x[3*static_cast<std::size_t>(column_[k])];
				s0 += b[0]*v[0] + b[1]*v[1] + b[2]*v[2];
				s1 += b[3]*v[0] + b[4]*v[1] + b[5]*v[2];
				s2 += b[6]*v[0] + b[7]*v[1] + b[8]*v[2];
			}
			y[3*i] = s0; y[3*i+1] = s1; y[3*i+2] = s2;
		}
	});
}

void BlockMatrix::AddScaled(const BlockMatrix& other, double s)
{
	const std::size_t count = 9*column_.size();
	for (std::size_t k = 0; k < count; ++k) values_[k] += s*other.values_[k];
}

namespace {
double Dot(const std::vector<double>& a, const std::vector<double>& b)
{
	double s = 0;
	for (std::size_t i = 0; i < a.size(); ++i) s += a[i]*b[i];
	return s;
}

// Inner product summed in chunks of 4096 entries (each in order), the chunk
// sums then added in order: the same for any pool.
constexpr std::size_t DotChunk = 4096;
double ChunkedDot(const std::vector<double>& a, const std::vector<double>& b, ParallelPool* pool, std::vector<double>& partial)
{
	const std::size_t chunks = Chunks(a.size(), DotChunk);
	partial.assign(chunks, 0.0);
	ParallelFor(pool, chunks, [&](std::size_t c) {
		const std::size_t end = std::min(a.size(), (c + 1)*DotChunk);
		double s = 0;
		for (std::size_t i = c*DotChunk; i < end; ++i) s += a[i]*b[i];
		partial[c] = s;
	});
	double s = 0;
	for (double p : partial) s += p;
	return s;
}

// Inverse of a symmetric 3x3 block (cofactors); false when not invertible.
bool Invert3(const double* m, double* inv)
{
	const double c00 = m[4]*m[8] - m[5]*m[7], c01 = m[5]*m[6] - m[3]*m[8], c02 = m[3]*m[7] - m[4]*m[6];
	const double det = m[0]*c00 + m[1]*c01 + m[2]*c02;
	if (!(std::fabs(det) > 0) || !std::isfinite(det)) return false;
	const double d = 1.0/det;
	inv[0] = c00*d; inv[1] = (m[2]*m[7] - m[1]*m[8])*d; inv[2] = (m[1]*m[5] - m[2]*m[4])*d;
	inv[3] = c01*d; inv[4] = (m[0]*m[8] - m[2]*m[6])*d; inv[5] = (m[2]*m[3] - m[0]*m[5])*d;
	inv[6] = c02*d; inv[7] = (m[1]*m[6] - m[0]*m[7])*d; inv[8] = (m[0]*m[4] - m[1]*m[3])*d;
	return true;
}
}

namespace {
// Preconditioned CG from x = 0; `precondition(r, z)` applies the preconditioner.
template <class Precondition>
bool ConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, Precondition&& precondition)
{
	const std::size_t dofs = 3*static_cast<std::size_t>(a.Blocks());
	stats.Reset();
	x.assign(dofs, 0.0);
	const double bnorm = std::sqrt(Dot(b, b));
	if (bnorm == 0) { stats.converged = true; return true; }
	std::vector<double> r = b, z, p, ap;
	precondition(r, z);
	p = z;
	double rz = Dot(r, z);
	if (!(rz > 0) || !std::isfinite(rz)) { stats.residual = 1; return false; }
	for (int it = 0; it < maxIterations; ++it) {
		if (stats.Abandoned()) return false;
		a.Multiply(p, ap);
		const double pap = Dot(p, ap);
		if (!(pap > 0) || !std::isfinite(pap)) {
			stats.iterations = it;
			stats.residual = std::sqrt(Dot(r, r))/bnorm;
			return false;
		}
		const double alpha = rz/pap;
		for (std::size_t k = 0; k < dofs; ++k) { x[k] += alpha*p[k]; r[k] -= alpha*ap[k]; }
		const double rnorm = std::sqrt(Dot(r, r));
		stats.iterations = it + 1;
		stats.residual = rnorm/bnorm;
		if (stats.residual <= rtol) { stats.converged = true; return true; }
		precondition(r, z);
		const double rzNew = Dot(r, z);
		if (!(rzNew > 0) || !std::isfinite(rzNew)) return false;
		const double beta = rzNew/rz;
		rz = rzNew;
		for (std::size_t k = 0; k < dofs; ++k) p[k] = z[k] + beta*p[k];
	}
	return true;
}

// Block-diagonal inverses; a singular diagonal block falls back to its scalar diagonal.
void DiagonalInverses(const BlockMatrix& a, std::vector<double>& pre)
{
	const std::uint32_t n = a.Blocks();
	pre.assign(9*static_cast<std::size_t>(n), 0.0);
	for (std::uint32_t i = 0; i < n; ++i) {
		const double* d = a.Block(a.DiagonalSlot(i));
		double* p = &pre[9*static_cast<std::size_t>(i)];
		if (!Invert3(d, p)) {
			for (int k = 0; k < 9; ++k) p[k] = 0;
			for (int k = 0; k < 3; ++k) p[4*k] = d[4*k] > 0 ? 1.0/d[4*k] : 1.0;
		}
	}
}

inline void Apply3(const double* p, const double* v, double* out)
{
	out[0] = p[0]*v[0] + p[1]*v[1] + p[2]*v[2];
	out[1] = p[3]*v[0] + p[4]*v[1] + p[5]*v[2];
	out[2] = p[6]*v[0] + p[7]*v[1] + p[8]*v[2];
}
}

// ------------------------------------------------------------------ preconditioned conjugate gradient

// PCG from x = 0 with Block Jacobi or Block Symmetric Gauss-Seidel preconditioning.
bool SolveConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, Preconditioner preconditioner)
{
	const std::uint32_t n = a.Blocks();
	const std::size_t dofs = 3*static_cast<std::size_t>(n);
	std::vector<double> pre;
	DiagonalInverses(a, pre);
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	auto apply = [&](std::uint32_t i, const double* v, double* out) { Apply3(&pre[9*static_cast<std::size_t>(i)], v, out); };
	// Block symmetric Gauss-Seidel, M = (D + L) D^-1 (D + U): a forward then a
	// backward block sweep in vertex order (symmetric positive definite when A is).
	auto precondition = [&](const std::vector<double>& r, std::vector<double>& z) {
		z.assign(dofs, 0.0);
		if (preconditioner == Preconditioner::BlockJacobi) {
			for (std::uint32_t i = 0; i < n; ++i) apply(i, &r[3*static_cast<std::size_t>(i)], &z[3*static_cast<std::size_t>(i)]);
			return;
		}
		for (std::uint32_t i = 0; i < n; ++i) {
			double t[3] = {r[3*i], r[3*i+1], r[3*i+2]};
			for (std::size_t k = rs[i]; k < rs[i+1] && col[k] < i; ++k) {
				const double* b = a.Block(k);
				const double* v = &z[3*static_cast<std::size_t>(col[k])];
				t[0] -= b[0]*v[0] + b[1]*v[1] + b[2]*v[2];
				t[1] -= b[3]*v[0] + b[4]*v[1] + b[5]*v[2];
				t[2] -= b[6]*v[0] + b[7]*v[1] + b[8]*v[2];
			}
			apply(i, t, &z[3*static_cast<std::size_t>(i)]);
		}
		for (std::uint32_t ii = n; ii-- > 0;) {
			double t[3] = {0, 0, 0};
			for (std::size_t k = rs[ii+1]; k-- > rs[ii] && col[k] > ii;) {
				const double* b = a.Block(k);
				const double* v = &z[3*static_cast<std::size_t>(col[k])];
				t[0] += b[0]*v[0] + b[1]*v[1] + b[2]*v[2];
				t[1] += b[3]*v[0] + b[4]*v[1] + b[5]*v[2];
				t[2] += b[6]*v[0] + b[7]*v[1] + b[8]*v[2];
			}
			double c[3];
			apply(ii, t, c);
			z[3*ii] -= c[0]; z[3*ii+1] -= c[1]; z[3*ii+2] -= c[2];
		}
	};
	return ConjugateGradient(a, b, x, rtol, maxIterations, stats, precondition);
}

namespace {
// PCG with fixed-chunk inner products and vector updates on `pool`.
template <class Precondition>
bool PooledConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, ParallelPool* pool, Precondition&& precondition);
}

bool SolveConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, const BandedCholesky& factor, ParallelPool* pool)
{
	return PooledConjugateGradient(a, b, x, rtol, maxIterations, stats, pool,
		[&](const std::vector<double>& r, std::vector<double>& z) { factor.Solve(r, z); });
}

bool SolveConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, const EnvelopeCholesky& factor, ParallelPool* pool)
{
	return PooledConjugateGradient(a, b, x, rtol, maxIterations, stats, pool,
		[&](const std::vector<double>& r, std::vector<double>& z) { factor.Solve(r, z); });
}

bool SolveConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, GridMultigrid& multigrid)
{
	return PooledConjugateGradient(a, b, x, rtol, maxIterations, stats, multigrid.Pool(),
		[&](const std::vector<double>& r, std::vector<double>& z) { multigrid.Apply(r, z); });
}

namespace {
template <class Precondition>
bool PooledConjugateGradient(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& x,
	double rtol, int maxIterations, LinearSolveStats& stats, ParallelPool* pool, Precondition&& precondition)
{
	const std::size_t dofs = 3*static_cast<std::size_t>(a.Blocks());
	stats.Reset();
	x.assign(dofs, 0.0);
	std::vector<double> partial;
	auto dot = [&](const std::vector<double>& u, const std::vector<double>& v) { return ChunkedDot(u, v, pool, partial); };
	const double bnorm = std::sqrt(dot(b, b));
	if (bnorm == 0) { stats.converged = true; return true; }
	std::vector<double> r = b, z, p, ap;
	precondition(r, z);
	p = z;
	double rz = dot(r, z);
	if (!(rz > 0) || !std::isfinite(rz)) { stats.residual = 1; return false; }
	constexpr std::size_t span = 3*1024;
	const std::size_t chunks = Chunks(dofs, span);
	for (int it = 0; it < maxIterations; ++it) {
		if (stats.Abandoned()) return false;
		a.Multiply(p, ap, pool);
		const double pap = dot(p, ap);
		if (!(pap > 0) || !std::isfinite(pap)) {
			stats.iterations = it;
			stats.residual = std::sqrt(dot(r, r))/bnorm;
			return false;
		}
		const double alpha = rz/pap;
		ParallelFor(pool, chunks, [&](std::size_t c) {
			const std::size_t end = std::min(dofs, (c + 1)*span);
			for (std::size_t k = c*span; k < end; ++k) { x[k] += alpha*p[k]; r[k] -= alpha*ap[k]; }
		});
		const double rnorm = std::sqrt(dot(r, r));
		stats.iterations = it + 1;
		stats.residual = rnorm/bnorm;
		if (stats.residual <= rtol) { stats.converged = true; return true; }
		precondition(r, z);
		const double rzNew = dot(r, z);
		if (!(rzNew > 0) || !std::isfinite(rzNew)) return false;
		const double beta = rzNew/rz;
		rz = rzNew;
		ParallelFor(pool, chunks, [&](std::size_t c) {
			const std::size_t end = std::min(dofs, (c + 1)*span);
			for (std::size_t k = c*span; k < end; ++k) p[k] = z[k] + beta*p[k];
		});
	}
	return true;
}
}

// ------------------------------------------------------------------ multigrid

namespace {
// Coarse nodes of a line of n vertices: the even indices and the last one.
std::uint32_t CoarseCount(std::uint32_t n) { return n <= 2 ? n : (n % 2 ? (n + 1)/2 : n/2 + 1); }
// 1-D bilinear weights of fine index i: (coarse index, weight) pairs.
int Parents1D(std::uint32_t i, std::uint32_t n, std::uint32_t* idx, double* w)
{
	if (n <= 2) { idx[0] = i; w[0] = 1; return 1; }
	if (i % 2 == 0) { idx[0] = i/2; w[0] = 1; return 1; }
	if (i == n - 1) { idx[0] = CoarseCount(n) - 1; w[0] = 1; return 1; }
	idx[0] = (i - 1)/2; w[0] = 0.5;
	idx[1] = (i + 1)/2; w[1] = 0.5;
	return 2;
}
}

namespace {
// In-place banded Cholesky of an n x n band (row i: entries (i, i-d) at i*(bw+1)+d).
bool FactorBand(double* band, std::size_t n, std::size_t bw)
{
	const std::size_t w = bw + 1;
	for (std::size_t j = 0; j < n; ++j) {
		const std::size_t k0 = j > bw ? j - bw : 0;
		double s = band[j*w];
		for (std::size_t k = k0; k < j; ++k) { const double l = band[j*w + (j-k)]; s -= l*l; }
		if (!(s > 0) || !std::isfinite(s)) return false;
		const double ljj = std::sqrt(s);
		band[j*w] = ljj;
		const std::size_t iEnd = std::min(n - 1, j + bw);
		for (std::size_t i = j + 1; i <= iEnd; ++i) {
			const std::size_t m0 = i > bw ? i - bw : 0;
			double t = band[i*w + (i-j)];
			for (std::size_t k = std::max(k0, m0); k < j; ++k) t -= band[i*w + (i-k)]*band[j*w + (j-k)];
			band[i*w + (i-j)] = t/ljj;
		}
	}
	return true;
}

}

// Extracts per-line banded submatrix gather tables along axis d (0 = u, 1 = v) and computes
// conflict-free line coloring (colors = max cross-line reach + 1) for parallel Gauss-Seidel sweeps.
void GridMultigrid::BuildLines(Level& level, const BlockMatrix& a, int d)
{
	LineSet& set = level.lineSet[d];
	const std::uint32_t nu = level.nu, nv = level.nv;
	set.lines = d == 0 ? nv : nu;
	set.length = d == 0 ? nu : nv;
	auto pos = [&](std::uint32_t q) { return d == 0 ? q % nu : q / nu; };
	auto line = [&](std::uint32_t q) { return d == 0 ? q / nu : q % nu; };
	auto vertex = [&](std::uint32_t l, std::uint32_t p) { return d == 0 ? p + nu*l : l + nu*p; };
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	std::uint32_t w = 0;
	for (std::uint32_t q = 0; q < nu*nv; ++q)
		for (std::size_t k = rs[q]; k < rs[q+1]; ++k)
			if (line(col[k]) == line(q)) w = std::max(w, pos(q) > pos(col[k]) ? pos(q) - pos(col[k]) : pos(col[k]) - pos(q));
	set.bw = 3*w + 2;
	std::uint32_t reach = 0; // largest line distance of a coupling
	for (std::uint32_t q = 0; q < nu*nv; ++q)
		for (std::size_t k = rs[q]; k < rs[q+1]; ++k) {
			const std::uint32_t a0 = line(q), a1 = line(col[k]);
			reach = std::max(reach, a0 > a1 ? a0 - a1 : a1 - a0);
		}
	set.colors = std::min(set.lines, reach + 1);
	const std::size_t width = set.bw + 1;
	set.entrySlot.clear(); set.entryPos.clear(); set.entryComponent.clear();
	set.entryStart.assign(1, 0);
	for (std::uint32_t l = 0; l < set.lines; ++l) {
		for (std::uint32_t p = 0; p < set.length; ++p) {
			const std::uint32_t q = vertex(l, p);
			for (std::size_t k = rs[q]; k < rs[q+1]; ++k) {
				const std::uint32_t c = col[k];
				if (line(c) != l || pos(c) > p) continue;
				for (int r = 0; r < 3; ++r) for (int cc = 0; cc < 3; ++cc) {
					const std::size_t R = 3*static_cast<std::size_t>(p) + r, C = 3*static_cast<std::size_t>(pos(c)) + cc;
					if (C > R) continue;
					set.entrySlot.push_back(static_cast<std::uint32_t>(k));
					set.entryPos.push_back(static_cast<std::uint32_t>(R*width + (R - C)));
					set.entryComponent.push_back(static_cast<std::uint8_t>(3*r + cc));
				}
			}
		}
		set.entryStart.push_back(static_cast<std::uint32_t>(set.entrySlot.size()));
	}
	set.band.assign(static_cast<std::size_t>(set.lines)*3*set.length*width, 0.0);
	set.offStart.assign(1, 0);
	set.offSlot.clear(); set.offColumn.clear();
	for (std::uint32_t q = 0; q < nu*nv; ++q) {
		for (std::size_t k = rs[q]; k < rs[q+1]; ++k)
			if (line(col[k]) != line(q)) { set.offSlot.push_back(static_cast<std::uint32_t>(k)); set.offColumn.push_back(col[k]); }
		set.offStart.push_back(static_cast<std::uint32_t>(set.offSlot.size()));
	}
}

// Cholesky-factors each line's banded submatrix in parallel and stores diagonal reciprocals.
bool GridMultigrid::FactorLines(Level& level, const BlockMatrix& a, int d)
{
	LineSet& set = level.lineSet[d];
	const std::size_t n = 3*static_cast<std::size_t>(set.length), width = set.bw + 1;
	std::vector<char> ok(set.lines, 1);
	ParallelFor(LevelPool(level), set.lines, [&](std::size_t l) {
		double* band = &set.band[l*n*width];
		std::fill(band, band + n*width, 0.0);
		for (std::uint32_t e = set.entryStart[l]; e < set.entryStart[l+1]; ++e)
			band[set.entryPos[e]] = a.Block(set.entrySlot[e])[set.entryComponent[e]];
		if (!FactorBand(band, n, set.bw)) { ok[l] = 0; return; }
		for (std::size_t i = 0; i < n; ++i) band[i*width] = 1/band[i*width];
	});
	return std::all_of(ok.begin(), ok.end(), [](char c) { return c != 0; });
}

// Line Gauss-Seidel in direction d: the lines are visited by colour (l mod
// colors, ascending when forward, descending when not).  The lines of one
// colour do not couple, so they are relaxed independently (in groups of
// four whose band solves are interleaved, which hides the latency of the
// triangular solves; the groups may run in parallel).  Each line solve is
// exact, so the backward sweep is the adjoint of the forward one.
void GridMultigrid::LineSweep(Level& level, const BlockMatrix& a, int d, bool forward)
{
	LineSet& set = level.lineSet[d];
	const std::uint32_t nu = level.nu;
	const std::size_t n = 3*static_cast<std::size_t>(set.length), width = set.bw + 1, bw = set.bw;
	std::vector<double>& x = level.x;
	const std::vector<double>& b = level.b;
	std::vector<double>& y = level.r; // scratch: line l at 3 length l
	constexpr std::uint32_t group = 4;
	for (std::uint32_t step = 0; step < set.colors; ++step) {
		const std::uint32_t color = forward ? step : set.colors - 1 - step;
		const std::uint32_t count = color < set.lines ? (set.lines - color + set.colors - 1)/set.colors : 0;
		ParallelFor(LevelPool(level), Chunks(count, group), [&](std::size_t chunk) {
			std::uint32_t lines[group];
			std::uint32_t m = 0;
			for (std::uint32_t g = 0; g < group; ++g) {
				const std::size_t index = chunk*group + g;
				if (index < count) lines[m++] = color + static_cast<std::uint32_t>(index)*set.colors;
			}
			for (std::uint32_t g = 0; g < m; ++g) {
				const std::uint32_t l = lines[g];
				for (std::uint32_t p = 0; p < set.length; ++p) {
					const std::uint32_t q = d == 0 ? p + nu*l : l + nu*p;
					double t[3] = {b[3*static_cast<std::size_t>(q)], b[3*static_cast<std::size_t>(q)+1], b[3*static_cast<std::size_t>(q)+2]};
					for (std::uint32_t e = set.offStart[q]; e < set.offStart[q+1]; ++e) {
						const double* mm = a.Block(set.offSlot[e]);
						const double* v = &x[3*static_cast<std::size_t>(set.offColumn[e])];
						t[0] -= mm[0]*v[0] + mm[1]*v[1] + mm[2]*v[2];
						t[1] -= mm[3]*v[0] + mm[4]*v[1] + mm[5]*v[2];
						t[2] -= mm[6]*v[0] + mm[7]*v[1] + mm[8]*v[2];
					}
					double* yl = &y[n*l + 3*static_cast<std::size_t>(p)];
					yl[0] = t[0]; yl[1] = t[1]; yl[2] = t[2];
				}
			}
			// L L^T y = t on each line of the group (diagonal entries hold reciprocals).
			for (std::size_t i = 0; i < n; ++i) {
				const std::size_t k0 = i > bw ? i - bw : 0;
				for (std::uint32_t g = 0; g < m; ++g) {
					const double* band = &set.band[static_cast<std::size_t>(lines[g])*n*width];
					double* yl = &y[n*lines[g]];
					double sum = yl[i];
					for (std::size_t k = k0; k < i; ++k) sum -= band[i*width + (i-k)]*yl[k];
					yl[i] = sum*band[i*width];
				}
			}
			for (std::size_t ii = n; ii-- > 0;) {
				const std::size_t kEnd = std::min(n - 1, ii + bw);
				for (std::uint32_t g = 0; g < m; ++g) {
					const double* band = &set.band[static_cast<std::size_t>(lines[g])*n*width];
					double* yl = &y[n*lines[g]];
					double sum = yl[ii];
					for (std::size_t k = ii + 1; k <= kEnd; ++k) sum -= band[k*width + (k-ii)]*yl[k];
					yl[ii] = sum*band[ii*width];
				}
			}
			for (std::uint32_t g = 0; g < m; ++g) {
				const std::uint32_t l = lines[g];
				for (std::uint32_t p = 0; p < set.length; ++p) {
					const std::uint32_t q = d == 0 ? p + nu*l : l + nu*p;
					for (int r = 0; r < 3; ++r) x[3*static_cast<std::size_t>(q) + r] = y[n*l + 3*static_cast<std::size_t>(p) + r];
				}
			}
		});
	}
}

// Builds geometric coarse-grid hierarchy: bilinear prolongation P (zero on fine Dirichlet pins),
// transpose restriction R = P^T, Galerkin coarse pattern P^T A P, line smoothers, and coarse solver.
void GridMultigrid::Build(const BlockMatrix& fine, std::uint32_t nu, std::uint32_t nv, const std::vector<char>& fixed,
	std::uint32_t coarsest)
{
	fine_ = &fine;
	levels_.clear();
	levels_.emplace_back();
	levels_[0].nu = nu; levels_[0].nv = nv;
	const BlockMatrix* pattern = &fine;
	for (std::size_t l = 0;; ++l) {
		const std::uint32_t fu = levels_[l].nu, fv = levels_[l].nv;
		const std::uint32_t cu = CoarseCount(fu), cv = CoarseCount(fv);
		if (fu*fv <= coarsest || (cu == fu && cv == fv)) break;
		Level& f = levels_[l];
		// Prolongation (zero rows on the finest level's Dirichlet vertices).
		f.pStart.assign(1, 0);
		f.pIndex.clear(); f.pWeight.clear();
		for (std::uint32_t j = 0; j < fv; ++j) for (std::uint32_t i = 0; i < fu; ++i) {
			const std::uint32_t q = i + fu*j;
			if (!(l == 0 && q < fixed.size() && fixed[q])) {
				std::uint32_t ia[2], ja[2];
				double wa[2], wb[2];
				const int na = Parents1D(i, fu, ia, wa), nb = Parents1D(j, fv, ja, wb);
				for (int b = 0; b < nb; ++b) for (int a = 0; a < na; ++a) {
					f.pIndex.push_back(ia[a] + cu*ja[b]);
					f.pWeight.push_back(wa[a]*wb[b]);
				}
			}
			f.pStart.push_back(static_cast<std::uint32_t>(f.pIndex.size()));
		}
		// Restriction: the transpose, per coarse vertex in ascending fine order.
		{
			std::vector<std::uint32_t> count(static_cast<std::size_t>(cu)*cv + 1, 0);
			for (std::uint32_t e = 0; e < f.pIndex.size(); ++e) ++count[f.pIndex[e] + 1];
			for (std::size_t k = 1; k < count.size(); ++k) count[k] += count[k-1];
			f.rStart = count;
			f.rIndex.assign(f.pIndex.size(), 0); f.rWeight.assign(f.pIndex.size(), 0.0);
			for (std::uint32_t i = 0; i < fu*fv; ++i)
				for (std::uint32_t e = f.pStart[i]; e < f.pStart[i+1]; ++e) {
					const std::uint32_t at = count[f.pIndex[e]]++;
					f.rIndex[at] = i; f.rWeight[at] = f.pWeight[e];
				}
		}
		// Coarse pattern from P^T A P.
		std::vector<std::pair<std::uint32_t,std::uint32_t>> pairs;
		const auto& rs = pattern->RowStart();
		const auto& col = pattern->Column();
		for (std::uint32_t i = 0; i < fu*fv; ++i)
			for (std::size_t k = rs[i]; k < rs[i+1]; ++k) {
				const std::uint32_t j = col[k];
				if (j < i) continue;
				for (std::uint32_t a = f.pStart[i]; a < f.pStart[i+1]; ++a)
					for (std::uint32_t b = f.pStart[j]; b < f.pStart[j+1]; ++b) pairs.emplace_back(f.pIndex[a], f.pIndex[b]);
			}
		Level c;
		c.nu = cu; c.nv = cv;
		c.a.Build(cu*cv, pairs);
		// Galerkin gather lists: per coarse slot, its (fine slot, weight) terms in ascending fine slot order.
		{
			std::vector<std::uint32_t> target;
			std::vector<std::uint32_t> source;
			std::vector<double> weight;
			for (std::uint32_t i = 0; i < fu*fv; ++i)
				for (std::size_t k = rs[i]; k < rs[i+1]; ++k) {
					const std::uint32_t j = col[k];
					for (std::uint32_t a = f.pStart[i]; a < f.pStart[i+1]; ++a)
						for (std::uint32_t b = f.pStart[j]; b < f.pStart[j+1]; ++b) {
							target.push_back(static_cast<std::uint32_t>(c.a.Slot(f.pIndex[a], f.pIndex[b])));
							source.push_back(static_cast<std::uint32_t>(k));
							weight.push_back(f.pWeight[a]*f.pWeight[b]);
						}
				}
			std::vector<std::uint32_t> count(c.a.Column().size() + 1, 0);
			for (std::uint32_t t : target) ++count[t + 1];
			for (std::size_t k = 1; k < count.size(); ++k) count[k] += count[k-1];
			f.cStart = count;
			f.cSlot.assign(target.size(), 0); f.cWeight.assign(target.size(), 0.0);
			for (std::size_t e = 0; e < target.size(); ++e) {
				const std::uint32_t at = count[target[e]]++;
				f.cSlot[at] = source[e]; f.cWeight[at] = weight[e];
			}
		}
		levels_.push_back(std::move(c));
		pattern = &levels_.back().a;
	}
	for (auto& level : levels_) {
		const std::size_t dofs = 3*static_cast<std::size_t>(level.nu)*level.nv;
		level.b.assign(dofs, 0.0); level.x.assign(dofs, 0.0); level.r.assign(dofs, 0.0);
	}
	for (std::size_t l = 0; l + 1 < levels_.size(); ++l) {
		BuildLines(levels_[l], Matrix(l), 0);
		BuildLines(levels_[l], Matrix(l), 1);
	}
	// m3a.8: the coarsest level under reverse Cuthill-McKee or the grid order, whichever factors with less work.
	std::vector<std::uint32_t> gridOrder(static_cast<std::size_t>(levels_.back().nu)*levels_.back().nv);
	for (std::uint32_t k = 0; k < gridOrder.size(); ++k) gridOrder[k] = k;
	coarse_.Prepare({}, {gridOrder});
}

// Numerically assembles Galerkin coarse operators and factors all line smoothers + coarse Cholesky.
bool GridMultigrid::Setup(const BlockMatrix& fine)
{
	fine_ = &fine;
	for (std::size_t l = 0; l + 1 < levels_.size(); ++l) {
		const BlockMatrix& a = Matrix(l);
		BlockMatrix& c = levels_[l+1].a;
		const Level& f = levels_[l];
		const auto& rs = c.RowStart();
		constexpr std::size_t rows = 64;
		ParallelFor(LevelPool(f), Chunks(c.Blocks(), rows), [&](std::size_t chunk) {
			const std::uint32_t end = static_cast<std::uint32_t>(std::min<std::size_t>(c.Blocks(), (chunk + 1)*rows));
			for (std::uint32_t i = static_cast<std::uint32_t>(chunk*rows); i < end; ++i) {
				for (std::size_t k = rs[i]; k < rs[i+1]; ++k) {
					double* dst = c.Block(k);
					for (int q = 0; q < 9; ++q) dst[q] = 0;
					for (std::uint32_t e = f.cStart[k]; e < f.cStart[k+1]; ++e) {
						const double* blk = a.Block(f.cSlot[e]);
						const double w = f.cWeight[e];
						for (int q = 0; q < 9; ++q) dst[q] += w*blk[q];
					}
				}
				// A coarse vertex whose fine children are all Dirichlet has no entries.
				double* d = c.Block(c.DiagonalSlot(i));
				bool zero = true;
				for (int q = 0; q < 9; ++q) zero = zero && d[q] == 0;
				if (zero) d[0] = d[4] = d[8] = 1;
			}
		});
	}
	for (std::size_t l = 0; l + 1 < levels_.size(); ++l)
		if (!FactorLines(levels_[l], Matrix(l), 0) || !FactorLines(levels_[l], Matrix(l), 1)) return false;
	return coarse_.Factor(Matrix(levels_.size() - 1));
}

// Symmetric multigrid V-cycle: forward u/v line smooth -> restrict residual -> coarse solve ->
// prolongate correction -> backward v/u line smooth (adjoint of pre-smooth, keeping M SPD).
void GridMultigrid::Cycle(std::size_t l)
{
	Level& f = levels_[l];
	if (l + 1 == levels_.size()) { coarse_.Solve(f.b, f.x); return; }
	const BlockMatrix& a = Matrix(l);
	const std::uint32_t n = a.Blocks();
	ParallelPool* pool = LevelPool(f);
	std::vector<double>& x = f.x;
	const std::vector<double>& b = f.b;
	std::fill(x.begin(), x.end(), 0.0);
	LineSweep(f, a, 0, true);
	LineSweep(f, a, 1, true);
	a.MultiplyPattern(x, f.r, pool); // the preconditioner is built on the pattern part only
	Level& c = levels_[l+1];
	constexpr std::size_t span = 256;
	ParallelFor(pool, Chunks(static_cast<std::size_t>(c.nu)*c.nv, span), [&](std::size_t chunk) {
		const std::size_t end = std::min<std::size_t>(static_cast<std::size_t>(c.nu)*c.nv, (chunk + 1)*span);
		for (std::size_t I = chunk*span; I < end; ++I) {
			double s0 = 0, s1 = 0, s2 = 0;
			for (std::uint32_t e = f.rStart[I]; e < f.rStart[I+1]; ++e) {
				const double w = f.rWeight[e];
				const std::size_t q = 3*static_cast<std::size_t>(f.rIndex[e]);
				s0 += w*(b[q] - f.r[q]); s1 += w*(b[q+1] - f.r[q+1]); s2 += w*(b[q+2] - f.r[q+2]);
			}
			c.b[3*I] = s0; c.b[3*I+1] = s1; c.b[3*I+2] = s2;
		}
	});
	Cycle(l + 1);
	ParallelFor(pool, Chunks(n, span), [&](std::size_t chunk) {
		const std::uint32_t end = static_cast<std::uint32_t>(std::min<std::size_t>(n, (chunk + 1)*span));
		for (std::uint32_t i = static_cast<std::uint32_t>(chunk*span); i < end; ++i)
			for (std::uint32_t e = f.pStart[i]; e < f.pStart[i+1]; ++e) {
				const double w = f.pWeight[e];
				const std::size_t I = 3*static_cast<std::size_t>(f.pIndex[e]), q = 3*static_cast<std::size_t>(i);
				x[q] += w*c.x[I]; x[q+1] += w*c.x[I+1]; x[q+2] += w*c.x[I+2];
			}
	});
	LineSweep(f, a, 1, false);
	LineSweep(f, a, 0, false);
}

void GridMultigrid::Apply(const std::vector<double>& r, std::vector<double>& z)
{
	levels_[0].b = r;
	Cycle(0);
	z = levels_[0].x;
}

// ------------------------------------------------------------------ banded Cholesky

std::size_t BandedCholesky::Bandwidth(const BlockMatrix& a, const std::vector<std::uint32_t>& order)
{
	std::vector<std::uint32_t> position(order.size());
	for (std::size_t k = 0; k < order.size(); ++k) position[order[k]] = static_cast<std::uint32_t>(k);
	std::size_t bw = 0;
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	for (std::uint32_t i = 0; i < a.Blocks(); ++i)
		for (std::size_t k = rs[i]; k < rs[i+1]; ++k) {
			const std::size_t pi = position[i], pj = position[col[k]];
			bw = std::max(bw, pi > pj ? pi - pj : pj - pi);
		}
	return 3*bw + 2;
}

// Permutes A by `order` into lower-triangle band layout i*(bw+1)+(i-j) and computes L L^T in place.
bool BandedCholesky::Factor(const BlockMatrix& a, const std::vector<std::uint32_t>& order)
{
	const std::uint32_t nb = a.Blocks();
	n_ = 3*static_cast<std::size_t>(nb);
	position_.assign(nb, 0);
	for (std::size_t k = 0; k < order.size(); ++k) position_[order[k]] = static_cast<std::uint32_t>(k);
	bw_ = Bandwidth(a, order);
	const std::size_t w = bw_ + 1;
	band_.assign(n_*w, 0.0);
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	for (std::uint32_t i = 0; i < nb; ++i)
		for (std::size_t k = rs[i]; k < rs[i+1]; ++k) {
			const double* b = a.Block(k);
			for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) {
				const std::size_t gi = 3*static_cast<std::size_t>(position_[i]) + r;
				const std::size_t gj = 3*static_cast<std::size_t>(position_[col[k]]) + c;
				if (gj > gi) continue; // lower triangle only
				band_[gi*w + (gi - gj)] = b[3*r + c];
			}
		}
	// Entry (i, c) of L: t = A_ic - sum_k L_ik L_ck over k ascending from the band's start, then
	// t / L_cc; the diagonal s = A_cc - sum_k L_ck^2.  Every entry is that one serial sum, in that
	// order, so the factor is bitwise the loop's of one column and one row at a time.  The work is
	// arranged for the core, not for the arithmetic: two columns (a, a + 1) per pass share each
	// load of L_ik (column a + 1's sum takes the term k = a last, from the entry just computed),
	// and four rows run side by side (eight independent sums instead of one dependent chain).
	double* const L = band_.data();
	auto first = [&](std::size_t i) { return i > bw_ ? i - bw_ : std::size_t(0); };
	auto entry = [&](std::size_t i, std::size_t c, std::size_t from, double d) {
		double* const Li = L + i*w;
		const double* const Lc = L + c*w;
		double t = Li[i-c];
		for (std::size_t k = from; k < c; ++k) t -= Li[i-k]*Lc[c-k];
		Li[i-c] = t/d;
	};
	auto diagonal = [&](std::size_t c) {
		double* const Lc = L + c*w;
		double s = Lc[0];
		for (std::size_t k = first(c); k < c; ++k) { const double l = Lc[c-k]; s -= l*l; }
		if (!(s > 0) || !std::isfinite(s)) return false;
		Lc[0] = std::sqrt(s);
		return true;
	};
	std::size_t j = 0;
	for (; bw_ >= 2 && j + 1 < n_; j += 2) {
		const std::size_t a = j, b = j + 1, ka = first(a), kb = first(b);
		if (!diagonal(a)) return false;
		const double la = L[a*w];
		entry(b, a, std::max(ka, first(b)), la);
		if (!diagonal(b)) return false;
		const double lb = L[b*w];
		const double* const La = L + a*w;   // La[a - k] = L_ak
		const double* const Lb = L + b*w;
		const std::size_t endA = std::min(n_ - 1, a + bw_), endB = std::min(n_ - 1, b + bw_);
		std::size_t i = b + 1;
		for (; i + 3 <= endA; i += 4) {
			double* R[4];          // R[r][b - k] = L_(i+r)k (based at column b, so every index is >= 0)
			std::size_t from[4];   // the row's first k in column a
			double ta[4], tb[4];
			for (int r = 0; r < 4; ++r) {
				R[r] = L + (i + std::size_t(r))*w + (i + std::size_t(r) - b);
				from[r] = std::max(ka, first(i + std::size_t(r)));
				ta[r] = R[r][b-a];
				tb[r] = R[r][0];
			}
			// Leading terms the four rows and two columns do not all have; then the shared ones.
			const std::size_t shared = std::max(kb, from[3]);
			for (int r = 0; r < 4; ++r) {
				for (std::size_t k = from[r]; k < shared; ++k) ta[r] -= R[r][b-k]*La[a-k];
				for (std::size_t k = std::max(kb, from[r]); k < shared; ++k) tb[r] -= R[r][b-k]*Lb[b-k];
			}
			for (std::size_t k = shared; k < a; ++k) {
				const double xa = La[a-k], xb = Lb[b-k];
				for (int r = 0; r < 4; ++r) {
					const double l = R[r][b-k];
					ta[r] -= l*xa;
					tb[r] -= l*xb;
				}
			}
			for (int r = 0; r < 4; ++r) {
				const double lia = ta[r]/la;
				R[r][b-a] = lia;
				tb[r] -= lia*Lb[b-a];
				R[r][0] = tb[r]/lb;
			}
		}
		for (; i <= endA; ++i) {
			entry(i, a, std::max(ka, first(i)), la);
			entry(i, b, std::max(kb, first(i)), lb);
		}
		for (; i <= endB; ++i) entry(i, b, std::max(kb, first(i)), lb);
	}
	for (; j < n_; ++j) {
		if (!diagonal(j)) return false;
		const double lj = L[j*w];
		for (std::size_t i = j + 1; i <= std::min(n_ - 1, j + bw_); ++i) entry(i, j, std::max(first(j), first(i)), lj);
	}
	return true;
}

// Permutes RHS b, solves L y = P b and L^T z = y within the band, then unpermutes into x.
void BandedCholesky::Solve(const std::vector<double>& b, std::vector<double>& x) const
{
	const std::size_t w = bw_ + 1;
	std::vector<double> y(n_);
	for (std::uint32_t v = 0; v < position_.size(); ++v)
		for (int c = 0; c < 3; ++c) y[3*static_cast<std::size_t>(position_[v]) + c] = b[3*static_cast<std::size_t>(v) + c];
	// L y = P b: row i's sum over k ascending, then the division.  Four rows at a time share
	// the terms whose y is known (each row's own sum in the same order, so y is bitwise the
	// same), then finish in turn with the block's own earlier rows.
	const double* const L = band_.data();
	auto first = [&](std::size_t i) { return i > bw_ ? i - bw_ : std::size_t(0); };
	std::size_t i = 0;
	if (bw_ >= 4)
		for (; i + 4 <= n_; i += 4) {
			const double* const L0 = L + i*w;
			const double* const L1 = L0 + w;
			const double* const L2 = L1 + w;
			const double* const L3 = L2 + w;
			const std::size_t f3 = first(i + 3);   // <= i (bw_ >= 3)
			double s0 = y[i], s1 = y[i+1], s2 = y[i+2], s3 = y[i+3];
			for (std::size_t k = first(i); k < f3; ++k) s0 -= L0[i-k]*y[k];
			for (std::size_t k = first(i + 1); k < f3; ++k) s1 -= L1[i+1-k]*y[k];
			for (std::size_t k = first(i + 2); k < f3; ++k) s2 -= L2[i+2-k]*y[k];
			for (std::size_t k = f3; k < i; ++k) {
				const double yk = y[k];
				s0 -= L0[i-k]*yk;
				s1 -= L1[i+1-k]*yk;
				s2 -= L2[i+2-k]*yk;
				s3 -= L3[i+3-k]*yk;
			}
			y[i] = s0/L0[0];
			s1 -= L1[1]*y[i];
			y[i+1] = s1/L1[0];
			s2 -= L2[2]*y[i];
			s2 -= L2[1]*y[i+1];
			y[i+2] = s2/L2[0];
			s3 -= L3[3]*y[i];
			s3 -= L3[2]*y[i+1];
			s3 -= L3[1]*y[i+2];
			y[i+3] = s3/L3[0];
		}
	for (; i < n_; ++i) {
		const std::size_t k0 = first(i);
		double s = y[i];
		for (std::size_t k = k0; k < i; ++k) s -= band_[i*w + (i-k)]*y[k];
		y[i] = s/band_[i*w];
	}
	for (std::size_t ii = n_; ii-- > 0;) {
		const std::size_t kEnd = std::min(n_ - 1, ii + bw_);
		double s = y[ii];
		for (std::size_t k = ii + 1; k <= kEnd; ++k) s -= band_[k*w + (k-ii)]*y[k];
		y[ii] = s/band_[ii*w];
	}
	x.assign(n_, 0.0);
	for (std::uint32_t v = 0; v < position_.size(); ++v)
		for (int c = 0; c < 3; ++c) x[3*static_cast<std::size_t>(v) + c] = y[3*static_cast<std::size_t>(position_[v]) + c];
}

// ------------------------------------------------------------------ m3a.8: envelope Cholesky

void EnvelopeCholesky::Prepare(const std::vector<char>& decoupled, const std::vector<std::vector<std::uint32_t>>& candidates)
{
	decoupled_ = decoupled;
	candidates_ = candidates;
	analysed_ = false;
}

// Computes George-Liu pseudo-peripheral Reverse Cuthill-McKee ordering on the active block graph.
std::vector<std::uint32_t> EnvelopeCholesky::ReverseCuthillMcKee(const BlockMatrix& a, const std::vector<char>& decoupled)
{
	const std::uint32_t n = a.Blocks();
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	auto off = [&](std::uint32_t v) { return v < decoupled.size() && decoupled[v]; };
	// The graph: pattern neighbours (columns are sorted), without decoupled vertices' edges.
	std::vector<std::uint32_t> start(n + 1, 0), adjacent;
	adjacent.reserve(col.size());
	for (std::uint32_t i = 0; i < n; ++i) {
		if (!off(i))
			for (std::size_t k = rs[i]; k < rs[i + 1]; ++k)
				if (col[k] != i && !off(col[k])) adjacent.push_back(col[k]);
		start[i + 1] = static_cast<std::uint32_t>(adjacent.size());
	}
	auto degree = [&](std::uint32_t v) { return start[v + 1] - start[v]; };
	std::vector<std::uint32_t> order, level(n, 0);
	order.reserve(n);
	std::vector<char> placed(n, 0);
	std::vector<std::uint32_t> mark(n, 0), queue;
	std::uint32_t stamp = 0;
	// Breadth-first level structure of v's component; returns its depth and the last level's vertices.
	auto levels = [&](std::uint32_t root, std::vector<std::uint32_t>& last) {
		++stamp;
		queue.assign(1, root);
		mark[root] = stamp;
		level[root] = 0;
		std::uint32_t depth = 0;
		for (std::size_t h = 0; h < queue.size(); ++h) {
			const std::uint32_t v = queue[h];
			depth = std::max(depth, level[v]);
			for (std::uint32_t e = start[v]; e < start[v + 1]; ++e) {
				const std::uint32_t u = adjacent[e];
				if (mark[u] == stamp) continue;
				mark[u] = stamp;
				level[u] = level[v] + 1;
				queue.push_back(u);
			}
		}
		last.clear();
		for (std::uint32_t v : queue) if (level[v] == depth) last.push_back(v);
		return depth;
	};
	std::vector<std::uint32_t> last, neighbours;
	for (std::uint32_t seed = 0; seed < n; ++seed) {
		if (placed[seed]) continue;
		// Pseudo-peripheral root (George and Liu): move to the lowest-degree vertex
		// of the deepest level (lowest index among equals) while the depth grows.
		std::uint32_t root = seed;
		std::uint32_t depth = levels(root, last);
		for (;;) {
			std::uint32_t best = last.front();
			for (std::uint32_t v : last) if (degree(v) < degree(best) || (degree(v) == degree(best) && v < best)) best = v;
			std::vector<std::uint32_t> next;
			const std::uint32_t d = levels(best, next);
			if (d <= depth) break;
			root = best; depth = d; last.swap(next);
		}
		// Cuthill-McKee: breadth first, each vertex's new neighbours by (degree, index).
		std::size_t head = order.size();
		order.push_back(root);
		placed[root] = 1;
		while (head < order.size()) {
			const std::uint32_t v = order[head++];
			neighbours.clear();
			for (std::uint32_t e = start[v]; e < start[v + 1]; ++e)
				if (!placed[adjacent[e]]) { neighbours.push_back(adjacent[e]); placed[adjacent[e]] = 1; }
			std::sort(neighbours.begin(), neighbours.end(), [&](std::uint32_t x, std::uint32_t y) {
				return degree(x) != degree(y) ? degree(x) < degree(y) : x < y; });
			order.insert(order.end(), neighbours.begin(), neighbours.end());
		}
	}
	std::reverse(order.begin(), order.end());
	return order;
}

// Selects lowest-operation ordering among RCM and caller candidates and allocates skyline envelope storage.
void EnvelopeCholesky::Analyse(const BlockMatrix& a, bool useDecoupled)
{
	const std::uint32_t nb = a.Blocks();
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	const std::vector<char> none;
	const std::vector<char>& decoupled = useDecoupled ? decoupled_ : none;
	auto off = [&](std::uint32_t v) { return v < decoupled.size() && decoupled[v]; };
	n_ = 3*static_cast<std::size_t>(nb);
	// Per vertex position: the first coupled position; per scalar row: the envelope's start.
	auto envelope = [&](const std::vector<std::uint32_t>& order, std::vector<std::uint32_t>& position,
		std::vector<std::size_t>& first, std::size_t& bw) {
		position.assign(nb, 0);
		for (std::size_t k = 0; k < order.size(); ++k) position[order[k]] = static_cast<std::uint32_t>(k);
		first.assign(n_, 0);
		std::size_t widest = 0;
		for (std::uint32_t i = 0; i < nb; ++i) {
			std::uint32_t f = position[i];
			if (!off(i))
				for (std::size_t k = rs[i]; k < rs[i + 1]; ++k)
					if (!off(col[k])) f = std::min(f, position[col[k]]);
			widest = std::max<std::size_t>(widest, position[i] - f);
			for (int r = 0; r < 3; ++r) first[3*static_cast<std::size_t>(position[i]) + r] = 3*static_cast<std::size_t>(f);
		}
		bw = 3*widest + 2;
		// Multiply-adds of the row-oriented factorisation below.
		double ops = 0;
		for (std::size_t i = 0; i < n_; ++i)
			for (std::size_t j = first[i]; j <= i; ++j) ops += static_cast<double>(j - std::max(first[i], first[j]));
		return ops;
	};
	order_ = ReverseCuthillMcKee(a, decoupled);
	operations_ = envelope(order_, position_, first_, bw_);
	for (const auto& c : candidates_) {
		if (c.size() != nb) continue;
		std::vector<std::uint32_t> position;
		std::vector<std::size_t> first;
		std::size_t bw = 0;
		const double ops = envelope(c, position, first, bw);
		if (ops < operations_) { operations_ = ops; order_ = c; position_.swap(position); first_.swap(first); bw_ = bw; }
	}
	rowStart_.assign(n_ + 1, 0);
	for (std::size_t i = 0; i < n_; ++i) rowStart_[i + 1] = rowStart_[i] + (i - first_[i] + 1);
	envelope_ = rowStart_[n_] - n_;
	values_.assign(rowStart_[n_], 0.0);
	patternRowStart_ = rs;
	patternColumn_ = col;
	usedDecoupled_ = useDecoupled;
	analysed_ = true;
}

// Row-oriented skyline/envelope Cholesky L L^T; falls back to full pattern if a decoupled vertex couples.
bool EnvelopeCholesky::Factor(const BlockMatrix& a, const std::atomic<bool>* abandon)
{
	if (!analysed_ || a.RowStart() != patternRowStart_ || a.Column() != patternColumn_) Analyse(a, true);
	const std::uint32_t nb = a.Blocks();
	const auto& rs = a.RowStart();
	const auto& col = a.Column();
	for (int attempt = 0; attempt < 2; ++attempt) {
		std::fill(values_.begin(), values_.end(), 0.0);
		bool outside = false;
		for (std::uint32_t i = 0; i < nb; ++i)
			for (std::size_t k = rs[i]; k < rs[i + 1]; ++k) {
				const double* b = a.Block(k);
				for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) {
					const std::size_t gi = 3*static_cast<std::size_t>(position_[i]) + r;
					const std::size_t gj = 3*static_cast<std::size_t>(position_[col[k]]) + c;
					if (gj > gi) continue; // lower triangle only
					if (gj < first_[gi]) { outside = outside || b[3*r + c] != 0; continue; }
					values_[rowStart_[gi] + (gj - first_[gi])] = b[3*r + c];
				}
			}
		if (!outside) break;
		if (!usedDecoupled_) break; // cannot happen: the full pattern is inside the envelope
		Analyse(a, false);          // a decoupled vertex is coupled after all
	}
	for (std::size_t i = 0; i < n_; ++i) {
		if (abandon && abandon->load(std::memory_order_relaxed)) return false;
		const std::size_t fi = first_[i];
		double* li = &values_[rowStart_[i]] - fi; // li[j] = L(i, j)
		for (std::size_t j = fi; j < i; ++j) {
			const std::size_t fj = first_[j];
			const double* lj = &values_[rowStart_[j]] - fj;
			double t = li[j];
			for (std::size_t k = std::max(fi, fj); k < j; ++k) t -= li[k]*lj[k];
			li[j] = t/lj[j];
		}
		double s = li[i];
		for (std::size_t k = fi; k < i; ++k) s -= li[k]*li[k];
		if (!(s > 0) || !std::isfinite(s)) return false;
		li[i] = std::sqrt(s);
	}
	return true;
}

void EnvelopeCholesky::Solve(const std::vector<double>& b, std::vector<double>& x) const
{
	std::vector<double> y(n_);
	for (std::uint32_t v = 0; v < position_.size(); ++v)
		for (int c = 0; c < 3; ++c) y[3*static_cast<std::size_t>(position_[v]) + c] = b[3*static_cast<std::size_t>(v) + c];
	for (std::size_t i = 0; i < n_; ++i) {
		const std::size_t fi = first_[i];
		const double* li = &values_[rowStart_[i]] - fi;
		double s = y[i];
		for (std::size_t k = fi; k < i; ++k) s -= li[k]*y[k];
		y[i] = s/li[i];
	}
	for (std::size_t i = n_; i-- > 0;) {
		const std::size_t fi = first_[i];
		const double* li = &values_[rowStart_[i]] - fi;
		const double xi = y[i]/li[i];
		y[i] = xi;
		for (std::size_t k = fi; k < i; ++k) y[k] -= li[k]*xi;
	}
	x.assign(n_, 0.0);
	for (std::uint32_t v = 0; v < position_.size(); ++v)
		for (int c = 0; c < 3; ++c) x[3*static_cast<std::size_t>(v) + c] = y[3*static_cast<std::size_t>(position_[v]) + c];
}

// ------------------------------------------------------------------ M7h: corotated elements

namespace {
using M3x3 = std::array<double, 9>;
double Det3(const M3x3& a)
{
	return a[0]*(a[4]*a[8] - a[5]*a[7]) - a[1]*(a[3]*a[8] - a[5]*a[6]) + a[2]*(a[3]*a[7] - a[4]*a[6]);
}
// The polar factor of a (det a > 0) by Higham's scaled Newton iteration; false if it does not converge.
bool Polar3(const M3x3& a, M3x3& r)
{
	M3x3 x = a;
	for (int it = 0; it < 60; ++it) {
		const double det = Det3(x);
		if (!(det > 0) || !std::isfinite(det)) return false;
		// The inverse transpose: the cofactor matrix over the determinant.
		M3x3 c;
		c[0] = (x[4]*x[8] - x[5]*x[7])/det; c[1] = (x[5]*x[6] - x[3]*x[8])/det; c[2] = (x[3]*x[7] - x[4]*x[6])/det;
		c[3] = (x[2]*x[7] - x[1]*x[8])/det; c[4] = (x[0]*x[8] - x[2]*x[6])/det; c[5] = (x[1]*x[6] - x[0]*x[7])/det;
		c[6] = (x[1]*x[5] - x[2]*x[4])/det; c[7] = (x[2]*x[3] - x[0]*x[5])/det; c[8] = (x[0]*x[4] - x[1]*x[3])/det;
		double nx = 0, nc = 0;
		for (int k = 0; k < 9; ++k) { nx += x[k]*x[k]; nc += c[k]*c[k]; }
		const double gamma = std::sqrt(std::sqrt(nc/nx));
		double change = 0;
		for (int k = 0; k < 9; ++k) {
			const double y = 0.5*(gamma*x[k] + c[k]/gamma);
			change += (y - x[k])*(y - x[k]);
			x[k] = y;
		}
		if (change < 1e-28) { r = x; return true; }
	}
	return false;
}
// The fan normal sum_k (f_k - f_0) x (f_{k+1} - f_0) of a frame and its centroid.
void Frame(const CorotatedElements::Element& e, const std::vector<double>& p, double centre[3], double normal[3])
{
	centre[0] = centre[1] = centre[2] = 0;
	normal[0] = normal[1] = normal[2] = 0;
	for (int k = 0; k < e.frames; ++k) for (int a = 0; a < 3; ++a) centre[a] += p[3*std::size_t(e.f[k]) + std::size_t(a)]/e.frames;
	const double* o = &p[3*std::size_t(e.f[0])];
	for (int k = 1; k + 1 < e.frames; ++k) {
		const double* s = &p[3*std::size_t(e.f[k])];
		const double* t = &p[3*std::size_t(e.f[k + 1])];
		const double u[3] = {s[0] - o[0], s[1] - o[1], s[2] - o[2]}, w[3] = {t[0] - o[0], t[1] - o[1], t[2] - o[2]};
		normal[0] += u[1]*w[2] - u[2]*w[1];
		normal[1] += u[2]*w[0] - u[0]*w[2];
		normal[2] += u[0]*w[1] - u[1]*w[0];
	}
}
M3x3 Fit(const CorotatedElements::Element& e, const std::vector<double>& x0, const std::vector<double>& p)
{
	const M3x3 identity{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
	double c0[3], n0[3], c[3], n[3];
	Frame(e, x0, c0, n0);
	Frame(e, p, c, n);
	const double l0 = std::sqrt(n0[0]*n0[0] + n0[1]*n0[1] + n0[2]*n0[2]), l = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
	if (!(l0 > 0) || !(l > 0)) return identity;
	M3x3 a{{0, 0, 0, 0, 0, 0, 0, 0, 0}};
	double s = 0;
	for (int k = 0; k < e.frames; ++k) {
		const double* q = &p[3*std::size_t(e.f[k])];
		const double* q0 = &x0[3*std::size_t(e.f[k])];
		const double d[3] = {q[0] - c[0], q[1] - c[1], q[2] - c[2]}, d0[3] = {q0[0] - c0[0], q0[1] - c0[1], q0[2] - c0[2]};
		for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) a[std::size_t(3*i + j)] += d[i]*d0[j];
		s += (d0[0]*d0[0] + d0[1]*d0[1] + d0[2]*d0[2])/e.frames;
	}
	for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) a[std::size_t(3*i + j)] += s*(n[i]/l)*(n0[j]/l0);
	M3x3 r;
	if (!(Det3(a) > 0) || !Polar3(a, r)) return identity;
	return r;
}
} // namespace

void CorotatedElements::Resize(std::size_t count)
{
	elements.assign(count, Element{});
	stiffness.assign(144*count, 0.0);
	gradient.assign(12*count, 0.0);
	rotation.assign(9*count, 0.0);
	for (std::size_t e = 0; e < count; ++e) rotation[9*e] = rotation[9*e + 4] = rotation[9*e + 8] = 1;
}

void CorotatedElements::Mirror()
{
	for (std::size_t e = 0; e < elements.size(); ++e) {
		double* k = &stiffness[144*e];
		for (int a = 0; a < elements[e].count; ++a) for (int b = a + 1; b < elements[e].count; ++b)
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) k[(3*b + j)*12 + 3*a + i] = k[(3*a + i)*12 + 3*b + j];
	}
}

// Projects element gradients and stiffnesses to zero row/column sums (exact rigid-translation invariance).
void CorotatedElements::Balance()
{
	for (std::size_t e = 0; e < elements.size(); ++e) {
		const int n = elements[e].count;
		if (n < 2) continue;
		double* g = &gradient[12*e];
		for (int i = 0; i < 3; ++i) {
			double m = 0;
			for (int a = 0; a < n; ++a) m += g[3*a + i];
			m /= n;
			for (int a = 0; a < n; ++a) g[3*a + i] -= m;
		}
		double* k = &stiffness[144*e];
		// r_a = mean_b K_ab (3 x 3), s = mean_a r_a; K'_ab = K_ab - r_a - r_b^T + s.
		double r[4][9], s0[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
		for (int a = 0; a < n; ++a)
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
				double m = 0;
				for (int b = 0; b < n; ++b) m += k[(3*a + i)*12 + 3*b + j];
				r[a][3*i + j] = m/n;
			}
		for (int q = 0; q < 9; ++q) { for (int a = 0; a < n; ++a) s0[q] += r[a][q]; s0[q] /= n; }
		for (int q = 0; q < 9; ++q) if (q % 4 != 0) { const int i = q/3, j = q % 3; s0[3*i + j] = s0[3*j + i] = 0.5*(s0[3*i + j] + s0[3*j + i]); }
		for (int a = 0; a < n; ++a) for (int b = a; b < n; ++b)
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j)
				k[(3*a + i)*12 + 3*b + j] = k[(3*a + i)*12 + 3*b + j] - r[a][3*i + j] - r[b][3*j + i] + s0[3*i + j];
		for (int a = 0; a < n; ++a) for (int b = a + 1; b < n; ++b)
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) k[(3*b + j)*12 + 3*a + i] = k[(3*a + i)*12 + 3*b + j];
	}
}

bool CorotatedElements::BuildFrames(const std::vector<std::uint32_t>& triangles)
{
	for (Element& e : elements) {
		if (e.kind == Hinge) {
			e.frames = 4;
			e.f[0] = e.v[0]; e.f[1] = e.v[2]; e.f[2] = e.v[1]; e.f[3] = e.v[3];
		} else if (e.kind == Rod) {
			std::size_t t = 0;
			for (; t + 2 < triangles.size(); t += 3) {
				int hits = 0;
				for (int a = 0; a < 3; ++a) hits += triangles[t + std::size_t(a)] == e.v[0] || triangles[t + std::size_t(a)] == e.v[1];
				if (hits == 2) break;
			}
			if (t + 2 >= triangles.size()) return false;
			std::uint32_t w = triangles[t];
			for (int a = 0; a < 3; ++a) if (triangles[t + std::size_t(a)] != e.v[0] && triangles[t + std::size_t(a)] != e.v[1]) w = triangles[t + std::size_t(a)];
			e.frames = 4;
			e.f[0] = e.v[0]; e.f[1] = e.v[1]; e.f[2] = e.v[2]; e.f[3] = w;
			// The fan (v0, v1, v2) is degenerate on a straight rod; (v0, v2, w) gives the normal.
		} else {
			e.frames = 3;
			for (int a = 0; a < 3; ++a) e.f[a] = e.v[a];
		}
	}
	return true;
}

void CorotatedElements::Rotate(const std::vector<double>& x0, const std::vector<double>& p, ParallelPool* pool)
{
	// m7i: the rotations are fitted to the positions rounded to binary32 (the precision of the
	// state the cloth and its partner exchange), so that the two copies, which start a macro step
	// from the same binary32 state and differ within it by the rounding of the exchanged impulses
	// (far below a binary32 step), take the same rotations.  Taken from their own double values,
	// the rotations fed those differences back as an explicit geometric stiffness: at a light free
	// edge in a dam break the cloth's own steps, driven by the partner's impulses alone (without the
	// liquid's mass on its faces), grew them fourfold per step, to 7 m/s in a macro step
	// (docs/SIMULATION_SOLVER_CONTRACT.md).
	std::vector<double> x0r(x0.size()), pr(p.size());
	for (std::size_t k = 0; k < x0.size(); ++k) x0r[k] = static_cast<double>(static_cast<float>(x0[k]));
	for (std::size_t k = 0; k < p.size(); ++k) pr[k] = static_cast<double>(static_cast<float>(p[k]));
	constexpr std::size_t span = 256;
	ParallelFor(pool, Chunks(elements.size(), span), [&](std::size_t chunk) {
		for (std::size_t e = chunk*span; e < std::min(elements.size(), (chunk + 1)*span); ++e) {
			const M3x3 r = Fit(elements[e], x0r, pr);
			std::copy(r.begin(), r.end(), rotation.begin() + std::ptrdiff_t(9*e));
		}
	});
}

double CorotatedElements::Deviation(const std::vector<double>& x0, const std::vector<double>& p, ParallelPool* pool) const
{
	constexpr std::size_t span = 256;
	std::vector<double> part(Chunks(elements.size(), span), 0.0);
	ParallelFor(pool, part.size(), [&](std::size_t chunk) {
		for (std::size_t e = chunk*span; e < std::min(elements.size(), (chunk + 1)*span); ++e) {
			const M3x3 r = Fit(elements[e], x0, p);
			const double* h = &rotation[9*e];
			// trace(H^T R) = 1 + 2 cos(angle)
			double tr = 0;
			for (int k = 0; k < 9; ++k) tr += h[k]*r[std::size_t(k)];
			part[chunk] = std::max(part[chunk], std::acos(std::max(-1.0, std::min(1.0, 0.5*(tr - 1)))));
		}
	});
	double worst = 0;
	for (double x : part) worst = std::max(worst, x);
	return worst;
}

// Assembles rotated element stiffnesses R K_ab R^T into the global 3x3 block matrix.
void CorotatedElements::Assemble(BlockMatrix& k) const
{
	k.Zero();
	for (std::size_t e = 0; e < elements.size(); ++e) {
		const Element& el = elements[e];
		const double* r = &rotation[9*e];
		const double* ke = &stiffness[144*e];
		for (int a = 0; a < el.count; ++a) for (int b = 0; b < el.count; ++b) {
			// B = R K_ab R^T
			double t[9], blk[9];
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
				double s = 0;
				for (int m = 0; m < 3; ++m) s += r[3*i + m]*ke[(3*a + m)*12 + 3*b + j];
				t[3*i + j] = s;
			}
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
				double s = 0;
				for (int m = 0; m < 3; ++m) s += t[3*i + m]*r[3*j + m];
				blk[3*i + j] = s;
			}
			k.Add(k.Slot(el.v[a], el.v[b]), blk);
		}
	}
}

// Evaluates corotational elastic energy and global gradient via unrotated displacements R^T p - x0.
double CorotatedElements::Gradient(const std::vector<double>& x0, const std::vector<double>& p, std::vector<double>& g) const
{
	g.assign(p.size(), 0.0);
	double energy = 0;
	for (std::size_t e = 0; e < elements.size(); ++e) {
		const Element& el = elements[e];
		const double* r = &rotation[9*e];
		const double* ke = &stiffness[144*e];
		const double* ge = &gradient[12*e];
		const int n = 3*el.count;
		double d[12], y[12];
		for (int a = 0; a < el.count; ++a) {
			const double* q = &p[3*std::size_t(el.v[a])];
			const double* q0 = &x0[3*std::size_t(el.v[a])];
			for (int i = 0; i < 3; ++i) d[3*a + i] = r[i]*q[0] + r[3 + i]*q[1] + r[6 + i]*q[2] - q0[i];
		}
		for (int i = 0; i < n; ++i) {
			double s = 0;
			for (int j = 0; j < n; ++j) s += ke[i*12 + j]*d[j];
			energy += d[i]*(ge[i] + 0.5*s);
			y[i] = ge[i] + s;
		}
		for (int a = 0; a < el.count; ++a)
			for (int i = 0; i < 3; ++i)
				g[3*std::size_t(el.v[a]) + std::size_t(i)] += r[3*i]*y[3*a] + r[3*i + 1]*y[3*a + 1] + r[3*i + 2]*y[3*a + 2];
	}
	return energy;
}

double CorotatedElements::Energy(const std::vector<double>& x0, const std::vector<double>& p) const
{
	std::vector<double> g;
	return Gradient(x0, p, g);
}

} } }
