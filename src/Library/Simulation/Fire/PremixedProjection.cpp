//////////////////////////////////////////////////////////////////////
//
//  PremixedProjection.cpp - Analytic 3D cut-cell rasterizer, small-cell
//  conservative redistribution, and Topology-Aware Galerkin MGCG
//  variable-density low-Mach pressure projection solver.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedProjection.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace RISE
{
	namespace
	{
		static inline float Clamp01F( double v )
		{
			if( v <= 0.0 ) return 0.0f;
			if( v >= 1.0 ) return 1.0f;
			return static_cast<float>( v );
		}

		// Exact 7-point SPD stencil on a 3D Cartesian level.
		// Row action: (A x)_c = diag[c]*x[c] - aXM*x[i-1] - aXP*x[i+1] - aYM*x[j-1] - aYP*x[j+1] - aZM*x[k-1] - aZP*x[k+1]
		struct MgLevel
		{
			uint32_t nx = 0u, ny = 0u, nz = 0u;
			bool periodicX = false, periodicY = false, periodicZ = false;
			std::vector<double> diag;
			std::vector<double> aXM, aXP, aYM, aYP, aZM, aZP;
			std::vector<uint8_t> active;
			// Map from fine cell (on level l) -> 1 if included in coarse block (l+1), 0 if isolated sliver.
			std::vector<uint8_t> prolongMask;

			// Scratch vectors for V-cycle
			std::vector<double> x, b, r;

			inline size_t NumCells() const { return static_cast<size_t>( nx ) * ny * nz; }
			inline size_t Idx( uint32_t i, uint32_t j, uint32_t k ) const
			{
				return ( static_cast<size_t>( k ) * ny + j ) * nx + i;
			}
		};

		static inline double Quantize( double v, bool fp32 )
		{
			return fp32 ? static_cast<double>( static_cast<float>( v ) ) : v;
		}

		static void ApplyA( const MgLevel& lvl, const std::vector<double>& x, std::vector<double>& y, bool fp32 )
		{
			const uint32_t nx = lvl.nx, ny = lvl.ny, nz = lvl.nz;
			const size_t n = lvl.NumCells();
			y.assign( n, 0.0 );
			for( uint32_t k = 0u; k < nz; ++k ) {
				const uint32_t km = ( k > 0u ) ? ( k - 1u ) : ( nz - 1u );
				const uint32_t kp = ( k + 1u < nz ) ? ( k + 1u ) : 0u;
				for( uint32_t j = 0u; j < ny; ++j ) {
					const uint32_t jm = ( j > 0u ) ? ( j - 1u ) : ( ny - 1u );
					const uint32_t jp = ( j + 1u < ny ) ? ( j + 1u ) : 0u;
					for( uint32_t i = 0u; i < nx; ++i ) {
						const size_t c = lvl.Idx( i, j, k );
						if( !lvl.active[c] ) continue;
						const uint32_t im = ( i > 0u ) ? ( i - 1u ) : ( nx - 1u );
						const uint32_t ip = ( i + 1u < nx ) ? ( i + 1u ) : 0u;
						double val = lvl.diag[c] * x[c];
						if( lvl.aXM[c] != 0.0 ) val -= lvl.aXM[c] * x[lvl.Idx( im, j, k )];
						if( lvl.aXP[c] != 0.0 ) val -= lvl.aXP[c] * x[lvl.Idx( ip, j, k )];
						if( lvl.aYM[c] != 0.0 ) val -= lvl.aYM[c] * x[lvl.Idx( i, jm, k )];
						if( lvl.aYP[c] != 0.0 ) val -= lvl.aYP[c] * x[lvl.Idx( i, jp, k )];
						if( lvl.aZM[c] != 0.0 ) val -= lvl.aZM[c] * x[lvl.Idx( i, j, km )];
						if( lvl.aZP[c] != 0.0 ) val -= lvl.aZP[c] * x[lvl.Idx( i, j, kp )];
						y[c] = Quantize( val, fp32 );
					}
				}
			}
		}

		// Red-Black Gauss-Seidel sweep for a single color (0 = red, 1 = black).
		// Note: periodic dimensions with odd sizes break strict 2-coloring, so for
		// periodic levels we use symmetric lexicographic Gauss-Seidel when odd.
		static void SmoothRBGS( MgLevel& lvl, uint32_t color, bool fp32 )
		{
			const uint32_t nx = lvl.nx, ny = lvl.ny, nz = lvl.nz;
			for( uint32_t k = 0u; k < nz; ++k ) {
				const uint32_t km = ( k > 0u ) ? ( k - 1u ) : ( nz - 1u );
				const uint32_t kp = ( k + 1u < nz ) ? ( k + 1u ) : 0u;
				for( uint32_t j = 0u; j < ny; ++j ) {
					const uint32_t jm = ( j > 0u ) ? ( j - 1u ) : ( ny - 1u );
					const uint32_t jp = ( j + 1u < ny ) ? ( j + 1u ) : 0u;
					for( uint32_t i = 0u; i < nx; ++i ) {
						if( ( ( i + j + k ) & 1u ) != color ) continue;
						const size_t c = lvl.Idx( i, j, k );
						if( !lvl.active[c] || lvl.diag[c] <= 0.0 ) continue;
						const uint32_t im = ( i > 0u ) ? ( i - 1u ) : ( nx - 1u );
						const uint32_t ip = ( i + 1u < nx ) ? ( i + 1u ) : 0u;
						double rhs = lvl.b[c];
						if( lvl.aXM[c] != 0.0 ) rhs += lvl.aXM[c] * lvl.x[lvl.Idx( im, j, k )];
						if( lvl.aXP[c] != 0.0 ) rhs += lvl.aXP[c] * lvl.x[lvl.Idx( ip, j, k )];
						if( lvl.aYM[c] != 0.0 ) rhs += lvl.aYM[c] * lvl.x[lvl.Idx( i, jm, k )];
						if( lvl.aYP[c] != 0.0 ) rhs += lvl.aYP[c] * lvl.x[lvl.Idx( i, jp, k )];
						if( lvl.aZM[c] != 0.0 ) rhs += lvl.aZM[c] * lvl.x[lvl.Idx( i, j, km )];
						if( lvl.aZP[c] != 0.0 ) rhs += lvl.aZP[c] * lvl.x[lvl.Idx( i, j, kp )];
						lvl.x[c] = Quantize( rhs / lvl.diag[c], fp32 );
					}
				}
			}
		}

		// Symmetric Gauss-Seidel sweep (forward = true: lex forward; forward = false: lex backward).
		static void SmoothSGS( MgLevel& lvl, bool forward, bool fp32 )
		{
			const uint32_t nx = lvl.nx, ny = lvl.ny, nz = lvl.nz;
			for( uint32_t kk = 0u; kk < nz; ++kk ) {
				const uint32_t k = forward ? kk : ( nz - 1u - kk );
				const uint32_t km = ( k > 0u ) ? ( k - 1u ) : ( nz - 1u );
				const uint32_t kp = ( k + 1u < nz ) ? ( k + 1u ) : 0u;
				for( uint32_t jj = 0u; jj < ny; ++jj ) {
					const uint32_t j = forward ? jj : ( ny - 1u - jj );
					const uint32_t jm = ( j > 0u ) ? ( j - 1u ) : ( ny - 1u );
					const uint32_t jp = ( j + 1u < ny ) ? ( j + 1u ) : 0u;
					for( uint32_t ii = 0u; ii < nx; ++ii ) {
						const uint32_t i = forward ? ii : ( nx - 1u - ii );
						const size_t c = lvl.Idx( i, j, k );
						if( !lvl.active[c] || lvl.diag[c] <= 0.0 ) continue;
						const uint32_t im = ( i > 0u ) ? ( i - 1u ) : ( nx - 1u );
						const uint32_t ip = ( i + 1u < nx ) ? ( i + 1u ) : 0u;
						double rhs = lvl.b[c];
						if( lvl.aXM[c] != 0.0 ) rhs += lvl.aXM[c] * lvl.x[lvl.Idx( im, j, k )];
						if( lvl.aXP[c] != 0.0 ) rhs += lvl.aXP[c] * lvl.x[lvl.Idx( ip, j, k )];
						if( lvl.aYM[c] != 0.0 ) rhs += lvl.aYM[c] * lvl.x[lvl.Idx( i, jm, k )];
						if( lvl.aYP[c] != 0.0 ) rhs += lvl.aYP[c] * lvl.x[lvl.Idx( i, jp, k )];
						if( lvl.aZM[c] != 0.0 ) rhs += lvl.aZM[c] * lvl.x[lvl.Idx( i, j, km )];
						if( lvl.aZP[c] != 0.0 ) rhs += lvl.aZP[c] * lvl.x[lvl.Idx( i, j, kp )];
						lvl.x[c] = Quantize( rhs / lvl.diag[c], fp32 );
					}
				}
			}
		}

		// Build exact topology-aware Galerkin coarse level A_c = P^T A_f P from `fine`.
		// Inside every 2x2x2 coarse block, an 8-bit face-connectivity BFS selects ONLY
		// the largest face-connected active component so P NEVER bridges a closed solid wall.
		static bool BuildTopologyAwareCoarseLevel( MgLevel& fine, MgLevel& coarse, bool fp32 )
		{
			if( fine.nx < 4u || fine.ny < 4u || fine.nz < 4u ) {
				return false;
			}
			// Require even dimensions on periodic axes so periodic wrap-around stays exact
			if( ( fine.periodicX && ( fine.nx & 1u ) ) ||
				( fine.periodicY && ( fine.ny & 1u ) ) ||
				( fine.periodicZ && ( fine.nz & 1u ) ) ) {
				return false;
			}

			coarse.nx = ( fine.nx + 1u ) / 2u;
			coarse.ny = ( fine.ny + 1u ) / 2u;
			coarse.nz = ( fine.nz + 1u ) / 2u;
			coarse.periodicX = fine.periodicX;
			coarse.periodicY = fine.periodicY;
			coarse.periodicZ = fine.periodicZ;

			const size_t nC = coarse.NumCells();
			coarse.diag.assign( nC, 0.0 );
			coarse.aXM.assign( nC, 0.0 );
			coarse.aXP.assign( nC, 0.0 );
			coarse.aYM.assign( nC, 0.0 );
			coarse.aYP.assign( nC, 0.0 );
			coarse.aZM.assign( nC, 0.0 );
			coarse.aZP.assign( nC, 0.0 );
			coarse.active.assign( nC, 0u );
			coarse.x.assign( nC, 0.0 );
			coarse.b.assign( nC, 0.0 );
			coarse.r.assign( nC, 0.0 );

			fine.prolongMask.assign( fine.NumCells(), 0u );

			// 1. Per-2x2x2-block connected-component selection (never bridges closed theta == 0 faces)
			size_t activeCoarseCount = 0u;
			for( uint32_t ck = 0u; ck < coarse.nz; ++ck ) {
				for( uint32_t cj = 0u; cj < coarse.ny; ++cj ) {
					for( uint32_t ci = 0u; ci < coarse.nx; ++ci ) {
						const uint32_t i0 = ci * 2u, j0 = cj * 2u, k0 = ck * 2u;
						const uint32_t diMax = std::min( 2u, fine.nx - i0 );
						const uint32_t djMax = std::min( 2u, fine.ny - j0 );
						const uint32_t dkMax = std::min( 2u, fine.nz - k0 );

						uint8_t activeMask = 0u;
						size_t fineIdx[8] = { 0u };
						for( uint32_t dk = 0u; dk < dkMax; ++dk ) {
							for( uint32_t dj = 0u; dj < djMax; ++dj ) {
								for( uint32_t di = 0u; di < diMax; ++di ) {
									const uint32_t bit = ( dk << 2u ) | ( dj << 1u ) | di;
									const size_t fc = fine.Idx( i0 + di, j0 + dj, k0 + dk );
									fineIdx[bit] = fc;
									if( fine.active[fc] ) {
										activeMask |= static_cast<uint8_t>( 1u << bit );
									}
								}
							}
						}
						if( activeMask == 0u ) continue;

						// Find largest face-connected component inside the 2x2x2 block
						uint8_t visited = 0u;
						uint8_t bestComp = 0u;
						int bestCount = 0;
						double bestDiagSum = -1.0;

						for( uint32_t seed = 0u; seed < 8u; ++seed ) {
							const uint8_t sBit = static_cast<uint8_t>( 1u << seed );
							if( !( activeMask & sBit ) || ( visited & sBit ) ) continue;
							uint8_t comp = sBit;
							uint8_t frontier = sBit;
							while( frontier ) {
								uint8_t next = 0u;
								for( uint32_t b = 0u; b < 8u; ++b ) {
									if( !( frontier & ( 1u << b ) ) ) continue;
									const uint32_t di = b & 1u, dj = ( b >> 1u ) & 1u, dk = ( b >> 2u ) & 1u;
									const size_t fc = fineIdx[b];
									// Check internal 2x2x2 neighbors across open (nonzero weight) faces only
									if( di == 0u && diMax == 2u && fine.aXP[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b | 1u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
									if( di == 1u && fine.aXM[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~1u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
									if( dj == 0u && djMax == 2u && fine.aYP[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b | 2u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
									if( dj == 1u && fine.aYM[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~2u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
									if( dk == 0u && dkMax == 2u && fine.aZP[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b | 4u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
									if( dk == 1u && fine.aZM[fc] > 0.0 ) {
										const uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~4u ) );
										if( ( activeMask & nb ) && !( comp & nb ) ) next |= nb;
									}
								}
								comp |= next;
								frontier = next;
							}
							visited |= comp;
							int count = 0;
							double diagSum = 0.0;
							for( uint32_t b = 0u; b < 8u; ++b ) {
								if( comp & ( 1u << b ) ) {
									++count;
									diagSum += fine.diag[fineIdx[b]];
								}
							}
							if( count > bestCount || ( count == bestCount && diagSum > bestDiagSum ) ) {
								bestCount = count;
								bestDiagSum = diagSum;
								bestComp = comp;
							}
						}

						if( bestComp != 0u ) {
							const size_t cc = coarse.Idx( ci, cj, ck );
							coarse.active[cc] = 1u;
							++activeCoarseCount;
							for( uint32_t b = 0u; b < 8u; ++b ) {
								if( bestComp & ( 1u << b ) ) {
									fine.prolongMask[fineIdx[b]] = 1u;
								}
							}
						}
					}
				}
			}
			if( activeCoarseCount == 0u ) return false;

			// 2. Exact Galerkin assembly A_c = P^T A_f P on the 7-point stencil
			const uint32_t fnx = fine.nx, fny = fine.ny, fnz = fine.nz;
			for( uint32_t fk = 0u; fk < fnz; ++fk ) {
				const uint32_t ck = fk / 2u;
				const uint32_t fkp = ( fk + 1u < fnz ) ? ( fk + 1u ) : 0u;
				const uint32_t fkm = ( fk > 0u ) ? ( fk - 1u ) : ( fnz - 1u );
				for( uint32_t fj = 0u; fj < fny; ++fj ) {
					const uint32_t cj = fj / 2u;
					const uint32_t fjp = ( fj + 1u < fny ) ? ( fj + 1u ) : 0u;
					const uint32_t fjm = ( fj > 0u ) ? ( fj - 1u ) : ( fny - 1u );
					for( uint32_t fi = 0u; fi < fnx; ++fi ) {
						const size_t fc = fine.Idx( fi, fj, fk );
						if( !fine.prolongMask[fc] ) continue;
						const uint32_t ci = fi / 2u;
						const size_t cc = coarse.Idx( ci, cj, ck );
						coarse.diag[cc] += fine.diag[fc];

						const uint32_t fip = ( fi + 1u < fnx ) ? ( fi + 1u ) : 0u;
						const uint32_t fim = ( fi > 0u ) ? ( fi - 1u ) : ( fnx - 1u );

						auto accumEdge = [&]( double w, uint32_t ni, uint32_t nj, uint32_t nk, double& coarseField ) {
							if( w <= 0.0 ) return;
							const size_t nfc = fine.Idx( ni, nj, nk );
							if( !fine.prolongMask[nfc] ) return;
							const uint32_t nci = ni / 2u, ncj = nj / 2u, nck = nk / 2u;
							if( nci == ci && ncj == cj && nck == ck ) {
								// Internal edge inside the same coarse cell: cancels out of diagonal!
								coarse.diag[cc] -= w;
							} else {
								coarseField += w;
							}
						};

						accumEdge( fine.aXM[fc], fim, fj, fk, coarse.aXM[cc] );
						accumEdge( fine.aXP[fc], fip, fj, fk, coarse.aXP[cc] );
						accumEdge( fine.aYM[fc], fi, fjm, fk, coarse.aYM[cc] );
						accumEdge( fine.aYP[fc], fi, fjp, fk, coarse.aYP[cc] );
						accumEdge( fine.aZM[fc], fi, fj, fkm, coarse.aZM[cc] );
						accumEdge( fine.aZP[fc], fi, fj, fkp, coarse.aZP[cc] );
					}
				}
			}

			// Quantize coarse matrix if fp32 mode
			if( fp32 ) {
				for( size_t cc = 0u; cc < nC; ++cc ) {
					if( !coarse.active[cc] ) continue;
					coarse.diag[cc] = Quantize( coarse.diag[cc], true );
					coarse.aXM[cc]  = Quantize( coarse.aXM[cc], true );
					coarse.aXP[cc]  = Quantize( coarse.aXP[cc], true );
					coarse.aYM[cc]  = Quantize( coarse.aYM[cc], true );
					coarse.aYP[cc]  = Quantize( coarse.aYP[cc], true );
					coarse.aZM[cc]  = Quantize( coarse.aZM[cc], true );
					coarse.aZP[cc]  = Quantize( coarse.aZP[cc], true );
				}
			}
			return true;
		}

		static void VCycle(
			std::vector<MgLevel>& levels,
			size_t lvlIdx,
			const PremixedProjectionSolver::Options& opts )
		{
			MgLevel& lvl = levels[lvlIdx];
			const bool fp32 = !opts.useFP64;
			const bool useRB = !( ( lvl.periodicX && ( lvl.nx & 1u ) ) ||
				( lvl.periodicY && ( lvl.ny & 1u ) ) ||
				( lvl.periodicZ && ( lvl.nz & 1u ) ) );

			if( lvlIdx + 1u == levels.size() ) {
				// Coarsest level: symmetric sweeps
				for( uint32_t s = 0u; s < opts.coarseSmoothSweeps; ++s ) {
					if( useRB ) {
						SmoothRBGS( lvl, 0u, fp32 );
						SmoothRBGS( lvl, 1u, fp32 );
						SmoothRBGS( lvl, 1u, fp32 );
						SmoothRBGS( lvl, 0u, fp32 );
					} else {
						SmoothSGS( lvl, true, fp32 );
						SmoothSGS( lvl, false, fp32 );
					}
				}
				return;
			}

			// Pre-smooth (Red -> Black or Forward SGS)
			for( uint32_t s = 0u; s < opts.preSmoothSweeps; ++s ) {
				if( useRB ) {
					SmoothRBGS( lvl, 0u, fp32 );
					SmoothRBGS( lvl, 1u, fp32 );
				} else {
					SmoothSGS( lvl, true, fp32 );
				}
			}

			// Residual r = b - A x
			ApplyA( lvl, lvl.x, lvl.r, fp32 );
			const size_t n = lvl.NumCells();
			for( size_t c = 0u; c < n; ++c ) {
				lvl.r[c] = lvl.active[c] ? Quantize( lvl.b[c] - lvl.r[c], fp32 ) : 0.0;
			}

			// Restrict r_c = P^T r_f (exact transpose of topology-aware prolongMask)
			MgLevel& coarse = levels[lvlIdx + 1u];
			coarse.b.assign( coarse.NumCells(), 0.0 );
			coarse.x.assign( coarse.NumCells(), 0.0 );
			for( uint32_t fk = 0u; fk < lvl.nz; ++fk ) {
				const uint32_t ck = fk / 2u;
				for( uint32_t fj = 0u; fj < lvl.ny; ++fj ) {
					const uint32_t cj = fj / 2u;
					for( uint32_t fi = 0u; fi < lvl.nx; ++fi ) {
						const size_t fc = lvl.Idx( fi, fj, fk );
						if( lvl.prolongMask[fc] ) {
							coarse.b[coarse.Idx( fi / 2u, cj, ck )] += lvl.r[fc];
						}
					}
				}
			}
			if( fp32 ) {
				for( double& v : coarse.b ) v = Quantize( v, true );
			}

			// Recurse on coarse level
			VCycle( levels, lvlIdx + 1u, opts );

			// Prolongate x_f += P x_c
			for( uint32_t fk = 0u; fk < lvl.nz; ++fk ) {
				const uint32_t ck = fk / 2u;
				for( uint32_t fj = 0u; fj < lvl.ny; ++fj ) {
					const uint32_t cj = fj / 2u;
					for( uint32_t fi = 0u; fi < lvl.nx; ++fi ) {
						const size_t fc = lvl.Idx( fi, fj, fk );
						if( lvl.prolongMask[fc] ) {
							lvl.x[fc] = Quantize( lvl.x[fc] + coarse.x[coarse.Idx( fi / 2u, cj, ck )], fp32 );
						}
					}
				}
			}

			// Post-smooth (exact adjoint order: Black -> Red or Backward SGS so V-cycle is strictly SPD!)
			for( uint32_t s = 0u; s < opts.postSmoothSweeps; ++s ) {
				if( useRB ) {
					SmoothRBGS( lvl, 1u, fp32 );
					SmoothRBGS( lvl, 0u, fp32 );
				} else {
					SmoothSGS( lvl, false, fp32 );
				}
			}
		}

		static bool FaceIsClosedBoundary( PremixedBoundaryKind bc )
		{
			return bc == PremixedBoundaryKind::SolidWall || bc == PremixedBoundaryKind::Symmetry;
		}
	}

	void PremixedCutCellGrid::InitializeOpen(
		uint32_t nxIn, uint32_t nyIn, uint32_t nzIn,
		double dxIn,
		double ox, double oy, double oz )
	{
		nx = nxIn; ny = nyIn; nz = nzIn;
		dx = dxIn;
		originX = ox; originY = oy; originZ = oz;

		const size_t n = NumCells();
		alpha.assign( n, 1.0f );
		wallArea.assign( n, 0.0f );
		wallDist.assign( n, static_cast<float>( dx ) );
		wallNx.assign( n, 0.0f );
		wallNy.assign( n, 0.0f );
		wallNz.assign( n, 1.0f );
		wallTempK.assign( n, 450.0f );
		solidDist.assign( n, 1.0f );
		cellFlags.assign( n, 1u );

		thetaX.assign( NumFacesX(), 1.0f );
		thetaY.assign( NumFacesY(), 1.0f );
		thetaZ.assign( NumFacesZ(), 1.0f );

		inflowMaskX.assign( NumFacesX(), 0u );
		inflowMaskY.assign( NumFacesY(), 0u );
		inflowMaskZ.assign( NumFacesZ(), 0u );
		inflowFaces.clear();
		smallCells.clear();

		// Stamp closed domain boundary faces (theta = 0 on SolidWall/Symmetry)
		if( FaceIsClosedBoundary( bcXMin ) ) {
			for( uint32_t k = 0u; k < nz; ++k )
				for( uint32_t j = 0u; j < ny; ++j )
					thetaX[FaceXIdx( 0u, j, k )] = 0.0f;
		}
		if( FaceIsClosedBoundary( bcXMax ) ) {
			for( uint32_t k = 0u; k < nz; ++k )
				for( uint32_t j = 0u; j < ny; ++j )
					thetaX[FaceXIdx( nx, j, k )] = 0.0f;
		}
		if( FaceIsClosedBoundary( bcYMin ) ) {
			for( uint32_t k = 0u; k < nz; ++k )
				for( uint32_t i = 0u; i < nx; ++i )
					thetaY[FaceYIdx( i, 0u, k )] = 0.0f;
		}
		if( FaceIsClosedBoundary( bcYMax ) ) {
			for( uint32_t k = 0u; k < nz; ++k )
				for( uint32_t i = 0u; i < nx; ++i )
					thetaY[FaceYIdx( i, ny, k )] = 0.0f;
		}
		if( FaceIsClosedBoundary( bcZMin ) ) {
			for( uint32_t j = 0u; j < ny; ++j )
				for( uint32_t i = 0u; i < nx; ++i )
					thetaZ[FaceZIdx( i, j, 0u )] = 0.0f;
		}
		if( FaceIsClosedBoundary( bcZMax ) ) {
			for( uint32_t j = 0u; j < ny; ++j )
				for( uint32_t i = 0u; i < nx; ++i )
					thetaZ[FaceZIdx( i, j, nz )] = 0.0f;
		}
	}

	void PremixedCutCellGrid::BuildFromSignedDistance(
		const std::function<double( double, double, double )>& sdfFluidPositive,
		const std::function<double( double, double, double )>& wallTempFn,
		uint32_t subSamples )
	{
		const uint32_t S = std::max( 2u, std::min( 8u, subSamples ) );
		const double invS = 1.0 / static_cast<double>( S );
		const double invS2 = invS * invS;
		const double invS3 = invS2 * invS;
		const double epsGrad = 0.25 * dx;

		// 1. Analytic cell volume fractions alpha, solidDist, wallTemp, wallNormal
		for( uint32_t k = 0u; k < nz; ++k ) {
			const double z0 = originZ + static_cast<double>( k ) * dx;
			for( uint32_t j = 0u; j < ny; ++j ) {
				const double y0 = originY + static_cast<double>( j ) * dx;
				for( uint32_t i = 0u; i < nx; ++i ) {
					const double x0 = originX + static_cast<double>( i ) * dx;
					const size_t c = CellIdx( i, j, k );
					const double xc = x0 + 0.5 * dx, yc = y0 + 0.5 * dx, zc = z0 + 0.5 * dx;
					const double dCenter = sdfFluidPositive( xc, yc, zc );
					solidDist[c] = static_cast<float>( std::max( 0.0, dCenter ) );
					wallTempK[c] = static_cast<float>( wallTempFn ? wallTempFn( xc, yc, zc ) : 450.0 );

					// Fast path: cell strictly far from the zero iso-surface
					if( dCenter > 0.90 * dx ) {
						alpha[c] = 1.0f;
						cellFlags[c] = 1u;
						wallArea[c] = 0.0f;
						wallDist[c] = static_cast<float>( dx );
						continue;
					}
					if( dCenter < -0.90 * dx ) {
						alpha[c] = 0.0f;
						cellFlags[c] = 0u;
						wallArea[c] = 0.0f;
						wallDist[c] = static_cast<float>( 0.25 * dx );
						continue;
					}

					uint32_t fluidCount = 0u;
					for( uint32_t sk = 0u; sk < S; ++sk ) {
						const double zs = z0 + ( static_cast<double>( sk ) + 0.5 ) * dx * invS;
						for( uint32_t sj = 0u; sj < S; ++sj ) {
							const double ys = y0 + ( static_cast<double>( sj ) + 0.5 ) * dx * invS;
							for( uint32_t si = 0u; si < S; ++si ) {
								const double xs = x0 + ( static_cast<double>( si ) + 0.5 ) * dx * invS;
								if( sdfFluidPositive( xs, ys, zs ) > 0.0 ) {
									++fluidCount;
								}
							}
						}
					}
					const float a = Clamp01F( static_cast<double>( fluidCount ) * invS3 );
					alpha[c] = ( a < 1e-4f ) ? 0.0f : a;
					cellFlags[c] = ( alpha[c] > 0.0f ) ? 1u : 0u;

					// Central-difference SDF gradient for unit wall normal (pointing solid -> fluid)
					const double gx = ( sdfFluidPositive( xc + epsGrad, yc, zc ) - sdfFluidPositive( xc - epsGrad, yc, zc ) ) / ( 2.0 * epsGrad );
					const double gy = ( sdfFluidPositive( xc, yc + epsGrad, zc ) - sdfFluidPositive( xc, yc - epsGrad, zc ) ) / ( 2.0 * epsGrad );
					const double gz = ( sdfFluidPositive( xc, yc, zc + epsGrad ) - sdfFluidPositive( xc, yc, zc - epsGrad ) ) / ( 2.0 * epsGrad );
					const double gn = std::sqrt( gx * gx + gy * gy + gz * gz );
					if( gn > 1e-12 ) {
						wallNx[c] = static_cast<float>( gx / gn );
						wallNy[c] = static_cast<float>( gy / gn );
						wallNz[c] = static_cast<float>( gz / gn );
					}
					wallDist[c] = static_cast<float>( std::max( 0.25 * dx, std::min( dx, std::max( 0.0, dCenter ) + 0.25 * dx ) ) );
				}
			}
		}

		// 2. Analytic face area fractions thetaX, thetaY, thetaZ
		// X faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			const double z0 = originZ + static_cast<double>( k ) * dx;
			for( uint32_t j = 0u; j < ny; ++j ) {
				const double y0 = originY + static_cast<double>( j ) * dx;
				for( uint32_t i = 0u; i <= nx; ++i ) {
					const size_t f = FaceXIdx( i, j, k );
					if( ( i == 0u && FaceIsClosedBoundary( bcXMin ) ) || ( i == nx && FaceIsClosedBoundary( bcXMax ) ) ) {
						thetaX[f] = 0.0f;
						continue;
					}
					// If either adjacent cell is fully solid (alpha == 0), face is closed
					if( i > 0u && i < nx ) {
						if( alpha[CellIdx( i - 1u, j, k )] == 0.0f || alpha[CellIdx( i, j, k )] == 0.0f ) {
							thetaX[f] = 0.0f;
							continue;
						}
					} else if( i == 0u && alpha[CellIdx( 0u, j, k )] == 0.0f ) {
						thetaX[f] = 0.0f; continue;
					} else if( i == nx && alpha[CellIdx( nx - 1u, j, k )] == 0.0f ) {
						thetaX[f] = 0.0f; continue;
					}
					const double xf = originX + static_cast<double>( i ) * dx;
					const double dF = sdfFluidPositive( xf, y0 + 0.5 * dx, z0 + 0.5 * dx );
					if( dF > 0.75 * dx ) { thetaX[f] = 1.0f; continue; }
					if( dF < -0.75 * dx ) { thetaX[f] = 0.0f; continue; }
					uint32_t cnt = 0u;
					for( uint32_t sk = 0u; sk < S; ++sk ) {
						const double zs = z0 + ( static_cast<double>( sk ) + 0.5 ) * dx * invS;
						for( uint32_t sj = 0u; sj < S; ++sj ) {
							const double ys = y0 + ( static_cast<double>( sj ) + 0.5 ) * dx * invS;
							if( sdfFluidPositive( xf, ys, zs ) > 0.0 ) ++cnt;
						}
					}
					const float th = Clamp01F( static_cast<double>( cnt ) * invS2 );
					thetaX[f] = ( th < 1e-4f ) ? 0.0f : th;
				}
			}
		}

		// Y faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			const double z0 = originZ + static_cast<double>( k ) * dx;
			for( uint32_t j = 0u; j <= ny; ++j ) {
				const double yf = originY + static_cast<double>( j ) * dx;
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t f = FaceYIdx( i, j, k );
					if( ( j == 0u && FaceIsClosedBoundary( bcYMin ) ) || ( j == ny && FaceIsClosedBoundary( bcYMax ) ) ) {
						thetaY[f] = 0.0f;
						continue;
					}
					if( j > 0u && j < ny ) {
						if( alpha[CellIdx( i, j - 1u, k )] == 0.0f || alpha[CellIdx( i, j, k )] == 0.0f ) {
							thetaY[f] = 0.0f; continue;
						}
					} else if( j == 0u && alpha[CellIdx( i, 0u, k )] == 0.0f ) {
						thetaY[f] = 0.0f; continue;
					} else if( j == ny && alpha[CellIdx( i, ny - 1u, k )] == 0.0f ) {
						thetaY[f] = 0.0f; continue;
					}
					const double x0 = originX + static_cast<double>( i ) * dx;
					const double dF = sdfFluidPositive( x0 + 0.5 * dx, yf, z0 + 0.5 * dx );
					if( dF > 0.75 * dx ) { thetaY[f] = 1.0f; continue; }
					if( dF < -0.75 * dx ) { thetaY[f] = 0.0f; continue; }
					uint32_t cnt = 0u;
					for( uint32_t sk = 0u; sk < S; ++sk ) {
						const double zs = z0 + ( static_cast<double>( sk ) + 0.5 ) * dx * invS;
						for( uint32_t si = 0u; si < S; ++si ) {
							const double xs = x0 + ( static_cast<double>( si ) + 0.5 ) * dx * invS;
							if( sdfFluidPositive( xs, yf, zs ) > 0.0 ) ++cnt;
						}
					}
					const float th = Clamp01F( static_cast<double>( cnt ) * invS2 );
					thetaY[f] = ( th < 1e-4f ) ? 0.0f : th;
				}
			}
		}

		// Z faces
		for( uint32_t k = 0u; k <= nz; ++k ) {
			const double zf = originZ + static_cast<double>( k ) * dx;
			for( uint32_t j = 0u; j < ny; ++j ) {
				const double y0 = originY + static_cast<double>( j ) * dx;
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t f = FaceZIdx( i, j, k );
					if( ( k == 0u && FaceIsClosedBoundary( bcZMin ) ) || ( k == nz && FaceIsClosedBoundary( bcZMax ) ) ) {
						thetaZ[f] = 0.0f;
						continue;
					}
					if( k > 0u && k < nz ) {
						if( alpha[CellIdx( i, j, k - 1u )] == 0.0f || alpha[CellIdx( i, j, k )] == 0.0f ) {
							thetaZ[f] = 0.0f; continue;
						}
					} else if( k == 0u && alpha[CellIdx( i, j, 0u )] == 0.0f ) {
						thetaZ[f] = 0.0f; continue;
					} else if( k == nz && alpha[CellIdx( i, j, nz - 1u )] == 0.0f ) {
						thetaZ[f] = 0.0f; continue;
					}
					const double x0 = originX + static_cast<double>( i ) * dx;
					const double dF = sdfFluidPositive( x0 + 0.5 * dx, y0 + 0.5 * dx, zf );
					if( dF > 0.75 * dx ) { thetaZ[f] = 1.0f; continue; }
					if( dF < -0.75 * dx ) { thetaZ[f] = 0.0f; continue; }
					uint32_t cnt = 0u;
					for( uint32_t sj = 0u; sj < S; ++sj ) {
						const double ys = y0 + ( static_cast<double>( sj ) + 0.5 ) * dx * invS;
						for( uint32_t si = 0u; si < S; ++si ) {
							const double xs = x0 + ( static_cast<double>( si ) + 0.5 ) * dx * invS;
							if( sdfFluidPositive( xs, ys, zf ) > 0.0 ) ++cnt;
						}
					}
					const float th = Clamp01F( static_cast<double>( cnt ) * invS2 );
					thetaZ[f] = ( th < 1e-4f ) ? 0.0f : th;
				}
			}
		}

		// 3. Exact embedded cut-wall surface area from divergence theorem:
		//    A_wall * n_wall = dx^2 * (theta_x+ - theta_x-, theta_y+ - theta_y-, theta_z+ - theta_z-)
		//    Also include axis-aligned solid neighbor faces (theta == 0 on a fluid cell).
		const double dx2 = dx * dx;
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = CellIdx( i, j, k );
					if( alpha[c] <= 0.0f ) {
						wallArea[c] = 0.0f;
						continue;
					}
					const double txM = thetaX[FaceXIdx( i, j, k )];
					const double txP = thetaX[FaceXIdx( i + 1u, j, k )];
					const double tyM = thetaY[FaceYIdx( i, j, k )];
					const double tyP = thetaY[FaceYIdx( i, j + 1u, k )];
					const double tzM = thetaZ[FaceZIdx( i, j, k )];
					const double tzP = thetaZ[FaceZIdx( i, j, k + 1u )];

					// Zero-out isolated fluid cells with zero open faces
					if( txM + txP + tyM + tyP + tzM + tzP <= 0.0 ) {
						alpha[c] = 0.0f;
						cellFlags[c] = 0u;
						wallArea[c] = 0.0f;
						continue;
					}

					// Divergence-theorem vector area of the embedded boundary inside the cell.
					// Ignore closed Symmetry domain boundaries (adiabatic free-slip mirror planes,
					// not solid walls) by substituting the opposite face's open aperture on the mirror plane.
					const double effTxM = ( i == 0u && bcXMin == PremixedBoundaryKind::Symmetry ) ? txP : txM;
					const double effTxP = ( i + 1u == nx && bcXMax == PremixedBoundaryKind::Symmetry ) ? txM : txP;
					const double effTyM = ( j == 0u && bcYMin == PremixedBoundaryKind::Symmetry ) ? tyP : tyM;
					const double effTyP = ( j + 1u == ny && bcYMax == PremixedBoundaryKind::Symmetry ) ? tyM : tyP;
					const double effTzM = ( k == 0u && bcZMin == PremixedBoundaryKind::Symmetry ) ? tzP : tzM;
					const double effTzP = ( k + 1u == nz && bcZMax == PremixedBoundaryKind::Symmetry ) ? tzM : tzP;
					const double bx = ( effTxP - effTxM ) * dx2;
					const double by = ( effTyP - effTyM ) * dx2;
					const double bz = ( effTzP - effTzM ) * dx2;

					const double area = std::sqrt( bx * bx + by * by + bz * bz );
					// Also account for cells whose opposite faces are both closed (e.g. 1-cell slot)
					double closedSolidArea = 0.0;
					auto isSolidFace = [&]( double th, bool isSym, bool isOpen ) {
						return ( !isSym && !isOpen && th < 0.9999 );
					};
					if( isSolidFace( txM, i == 0u && bcXMin == PremixedBoundaryKind::Symmetry, i == 0u && bcXMin == PremixedBoundaryKind::OpenOutflow ) &&
						isSolidFace( txP, i + 1u == nx && bcXMax == PremixedBoundaryKind::Symmetry, i + 1u == nx && bcXMax == PremixedBoundaryKind::OpenOutflow ) ) {
						closedSolidArea += ( ( 1.0 - txM ) + ( 1.0 - txP ) ) * dx2;
					}
					if( isSolidFace( tyM, j == 0u && bcYMin == PremixedBoundaryKind::Symmetry, j == 0u && bcYMin == PremixedBoundaryKind::OpenOutflow ) &&
						isSolidFace( tyP, j + 1u == ny && bcYMax == PremixedBoundaryKind::Symmetry, j + 1u == ny && bcYMax == PremixedBoundaryKind::OpenOutflow ) ) {
						closedSolidArea += ( ( 1.0 - tyM ) + ( 1.0 - tyP ) ) * dx2;
					}
					if( isSolidFace( tzM, k == 0u && bcZMin == PremixedBoundaryKind::Symmetry, k == 0u && bcZMin == PremixedBoundaryKind::OpenOutflow ) &&
						isSolidFace( tzP, k + 1u == nz && bcZMax == PremixedBoundaryKind::Symmetry, k + 1u == nz && bcZMax == PremixedBoundaryKind::OpenOutflow ) ) {
						closedSolidArea += ( ( 1.0 - tzM ) + ( 1.0 - tzP ) ) * dx2;
					}

					const double totalArea = std::max( area, closedSolidArea );
					wallArea[c] = static_cast<float>( totalArea );
					if( area > 1e-16 ) {
						wallNx[c] = static_cast<float>( bx / area );
						wallNy[c] = static_cast<float>( by / area );
						wallNz[c] = static_cast<float>( bz / area );
					}
				}
			}
		}

		BuildSmallCellRedistribution();
	}

	void PremixedCutCellGrid::SetInflowFaces( const std::vector<PremixedInflowFace>& faces )
	{
		inflowFaces = faces;
		inflowMaskX.assign( NumFacesX(), 0u );
		inflowMaskY.assign( NumFacesY(), 0u );
		inflowMaskZ.assign( NumFacesZ(), 0u );
		for( uint8_t& fl : cellFlags ) fl &= ~2u;

		for( const PremixedInflowFace& f : faces ) {
			if( f.axis == 0u && f.i <= nx && f.j < ny && f.k < nz ) {
				const size_t fi = FaceXIdx( f.i, f.j, f.k );
				inflowMaskX[fi] = 1u;
				if( thetaX[fi] < 1e-4f ) thetaX[fi] = 1.0f;
				const int ci = ( f.fluidSide > 0 ) ? static_cast<int>( f.i ) : ( static_cast<int>( f.i ) - 1 );
				if( ci >= 0 && ci < static_cast<int>( nx ) ) {
					cellFlags[CellIdx( static_cast<uint32_t>( ci ), f.j, f.k )] |= 2u;
				}
			} else if( f.axis == 1u && f.i < nx && f.j <= ny && f.k < nz ) {
				const size_t fi = FaceYIdx( f.i, f.j, f.k );
				inflowMaskY[fi] = 1u;
				if( thetaY[fi] < 1e-4f ) thetaY[fi] = 1.0f;
				const int cj = ( f.fluidSide > 0 ) ? static_cast<int>( f.j ) : ( static_cast<int>( f.j ) - 1 );
				if( cj >= 0 && cj < static_cast<int>( ny ) ) {
					cellFlags[CellIdx( f.i, static_cast<uint32_t>( cj ), f.k )] |= 2u;
				}
			} else if( f.axis == 2u && f.i < nx && f.j < ny && f.k <= nz ) {
				const size_t fi = FaceZIdx( f.i, f.j, f.k );
				inflowMaskZ[fi] = 1u;
				if( thetaZ[fi] < 1e-4f ) thetaZ[fi] = 1.0f;
				const int ck = ( f.fluidSide > 0 ) ? static_cast<int>( f.k ) : ( static_cast<int>( f.k ) - 1 );
				if( ck >= 0 && ck < static_cast<int>( nz ) ) {
					cellFlags[CellIdx( f.i, f.j, static_cast<uint32_t>( ck ) )] |= 2u;
				}
			}
		}
	}

	void PremixedCutCellGrid::BuildSmallCellRedistribution()
	{
		smallCells.clear();
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = CellIdx( i, j, k );
					const float a = alpha[c];
					if( a <= 0.0f || a >= kSmallCellAlphaThreshold ) continue;

					PremixedSmallCellRedist entry;
					entry.srcCell = static_cast<uint32_t>( c );
					double wSum = 0.0;

					auto tryNeighbor = [&]( uint32_t ni, uint32_t nj, uint32_t nk, float faceTheta ) {
						if( faceTheta <= 0.0f ) return;
						const size_t nc = CellIdx( ni, nj, nk );
						if( alpha[nc] < kSmallCellAlphaThreshold ) return;
						const double w = static_cast<double>( faceTheta ) * static_cast<double>( alpha[nc] );
						if( w > 0.0 && entry.numTargets < 6u ) {
							entry.dstCell[entry.numTargets] = static_cast<uint32_t>( nc );
							entry.weight[entry.numTargets]  = static_cast<float>( w );
							++entry.numTargets;
							wSum += w;
						}
					};

					if( i > 0u )      tryNeighbor( i - 1u, j, k, thetaX[FaceXIdx( i, j, k )] );
					if( i + 1u < nx ) tryNeighbor( i + 1u, j, k, thetaX[FaceXIdx( i + 1u, j, k )] );
					if( j > 0u )      tryNeighbor( i, j - 1u, k, thetaY[FaceYIdx( i, j, k )] );
					if( j + 1u < ny ) tryNeighbor( i, j + 1u, k, thetaY[FaceYIdx( i, j + 1u, k )] );
					if( k > 0u )      tryNeighbor( i, j, k - 1u, thetaZ[FaceZIdx( i, j, k )] );
					if( k + 1u < nz ) tryNeighbor( i, j, k + 1u, thetaZ[FaceZIdx( i, j, k + 1u )] );

					// Fallback: if all direct neighbors are also tiny, redistribute to any open neighbor
					if( entry.numTargets == 0u ) {
						auto tryAny = [&]( uint32_t ni, uint32_t nj, uint32_t nk, float faceTheta ) {
							if( faceTheta <= 0.0f ) return;
							const size_t nc = CellIdx( ni, nj, nk );
							if( alpha[nc] <= 0.0f ) return;
							const double w = static_cast<double>( faceTheta ) * static_cast<double>( alpha[nc] );
							if( w > 0.0 && entry.numTargets < 6u ) {
								entry.dstCell[entry.numTargets] = static_cast<uint32_t>( nc );
								entry.weight[entry.numTargets]  = static_cast<float>( w );
								++entry.numTargets;
								wSum += w;
							}
						};
						if( i > 0u )      tryAny( i - 1u, j, k, thetaX[FaceXIdx( i, j, k )] );
						if( i + 1u < nx ) tryAny( i + 1u, j, k, thetaX[FaceXIdx( i + 1u, j, k )] );
						if( j > 0u )      tryAny( i, j - 1u, k, thetaY[FaceYIdx( i, j, k )] );
						if( j + 1u < ny ) tryAny( i, j + 1u, k, thetaY[FaceYIdx( i, j + 1u, k )] );
						if( k > 0u )      tryAny( i, j, k - 1u, thetaZ[FaceZIdx( i, j, k )] );
						if( k + 1u < nz ) tryAny( i, j, k + 1u, thetaZ[FaceZIdx( i, j, k + 1u )] );
					}

					if( wSum > 0.0 ) {
						for( uint8_t t = 0u; t < entry.numTargets; ++t ) {
							entry.weight[t] = static_cast<float>( static_cast<double>( entry.weight[t] ) / wSum );
						}
						smallCells.push_back( entry );
					}
				}
			}
		}
	}

	PremixedProjectionResult PremixedProjectionSolver::SolvePoisson(
		const PremixedCutCellGrid& grid,
		const float* cellRho,
		const double* rhs,
		double* p,
		const Options& opts )
	{
		PremixedProjectionResult out;
		const uint32_t nx = grid.nx, ny = grid.ny, nz = grid.nz;
		const size_t n = grid.NumCells();
		if( n == 0u || !cellRho || !rhs || !p ) return out;

		const bool fp32 = !opts.useFP64;
		const double invDx2 = 1.0 / ( grid.dx * grid.dx );

		// 1. Assemble Level 0 SPD cut-cell Poisson matrix A
		std::vector<MgLevel> levels;
		levels.emplace_back();
		MgLevel& L0 = levels[0];
		L0.nx = nx; L0.ny = ny; L0.nz = nz;
		L0.periodicX = ( grid.bcXMin == PremixedBoundaryKind::Periodic && grid.bcXMax == PremixedBoundaryKind::Periodic );
		L0.periodicY = ( grid.bcYMin == PremixedBoundaryKind::Periodic && grid.bcYMax == PremixedBoundaryKind::Periodic );
		L0.periodicZ = ( grid.bcZMin == PremixedBoundaryKind::Periodic && grid.bcZMax == PremixedBoundaryKind::Periodic );

		L0.diag.assign( n, 0.0 );
		L0.aXM.assign( n, 0.0 ); L0.aXP.assign( n, 0.0 );
		L0.aYM.assign( n, 0.0 ); L0.aYP.assign( n, 0.0 );
		L0.aZM.assign( n, 0.0 ); L0.aZP.assign( n, 0.0 );
		L0.active.assign( n, 0u );
		L0.x.assign( n, 0.0 );
		L0.b.assign( n, 0.0 );
		L0.r.assign( n, 0.0 );

		for( size_t c = 0u; c < n; ++c ) {
			L0.active[c] = ( grid.alpha[c] > 0.0f ) ? 1u : 0u;
		}

		bool hasDirichletBoundary = false;

		// X faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i <= nx; ++i ) {
					const size_t fi = grid.FaceXIdx( i, j, k );
					const double th = static_cast<double>( grid.thetaX[fi] );
					if( th <= 0.0 || grid.inflowMaskX[fi] ) continue;

					if( i == 0u ) {
						const size_t cR = grid.CellIdx( 0u, j, k );
						if( !L0.active[cR] ) continue;
						if( L0.periodicX ) {
							const size_t cL = grid.CellIdx( nx - 1u, j, k );
							if( !L0.active[cL] ) continue;
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
							L0.aXM[cR] = w; L0.aXP[cL] = w;
							L0.diag[cR] += w; L0.diag[cL] += w;
						} else if( grid.bcXMin == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cR] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cR] += w;
							hasDirichletBoundary = true;
						}
					} else if( i == nx ) {
						const size_t cL = grid.CellIdx( nx - 1u, j, k );
						if( !L0.active[cL] ) continue;
						if( !L0.periodicX && grid.bcXMax == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cL] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cL] += w;
							hasDirichletBoundary = true;
						}
					} else {
						const size_t cL = grid.CellIdx( i - 1u, j, k );
						const size_t cR = grid.CellIdx( i, j, k );
						if( !L0.active[cL] || !L0.active[cR] ) continue;
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
						L0.aXP[cL] = w; L0.aXM[cR] = w;
						L0.diag[cL] += w; L0.diag[cR] += w;
					}
				}
			}
		}

		// Y faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j <= ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = grid.FaceYIdx( i, j, k );
					const double th = static_cast<double>( grid.thetaY[fi] );
					if( th <= 0.0 || grid.inflowMaskY[fi] ) continue;

					if( j == 0u ) {
						const size_t cR = grid.CellIdx( i, 0u, k );
						if( !L0.active[cR] ) continue;
						if( L0.periodicY ) {
							const size_t cL = grid.CellIdx( i, ny - 1u, k );
							if( !L0.active[cL] ) continue;
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
							L0.aYM[cR] = w; L0.aYP[cL] = w;
							L0.diag[cR] += w; L0.diag[cL] += w;
						} else if( grid.bcYMin == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cR] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cR] += w;
							hasDirichletBoundary = true;
						}
					} else if( j == ny ) {
						const size_t cL = grid.CellIdx( i, ny - 1u, k );
						if( !L0.active[cL] ) continue;
						if( !L0.periodicY && grid.bcYMax == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cL] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cL] += w;
							hasDirichletBoundary = true;
						}
					} else {
						const size_t cL = grid.CellIdx( i, j - 1u, k );
						const size_t cR = grid.CellIdx( i, j, k );
						if( !L0.active[cL] || !L0.active[cR] ) continue;
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
						L0.aYP[cL] = w; L0.aYM[cR] = w;
						L0.diag[cL] += w; L0.diag[cR] += w;
					}
				}
			}
		}

		// Z faces
		for( uint32_t k = 0u; k <= nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = grid.FaceZIdx( i, j, k );
					const double th = static_cast<double>( grid.thetaZ[fi] );
					if( th <= 0.0 || grid.inflowMaskZ[fi] ) continue;

					if( k == 0u ) {
						const size_t cR = grid.CellIdx( i, j, 0u );
						if( !L0.active[cR] ) continue;
						if( L0.periodicZ ) {
							const size_t cL = grid.CellIdx( i, j, nz - 1u );
							if( !L0.active[cL] ) continue;
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
							L0.aZM[cR] = w; L0.aZP[cL] = w;
							L0.diag[cR] += w; L0.diag[cL] += w;
						} else if( grid.bcZMin == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cR] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cR] += w;
							hasDirichletBoundary = true;
						}
					} else if( k == nz ) {
						const size_t cL = grid.CellIdx( i, j, nz - 1u );
						if( !L0.active[cL] ) continue;
						if( !L0.periodicZ && grid.bcZMax == PremixedBoundaryKind::OpenOutflow ) {
							const double w = Quantize( ( th / std::max( 1e-4, static_cast<double>( cellRho[cL] ) ) ) * invDx2 * 2.0, fp32 );
							L0.diag[cL] += w;
							hasDirichletBoundary = true;
						}
					} else {
						const size_t cL = grid.CellIdx( i, j, k - 1u );
						const size_t cR = grid.CellIdx( i, j, k );
						if( !L0.active[cL] || !L0.active[cR] ) continue;
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						const double w = Quantize( ( th / std::max( 1e-4, rhoF ) ) * invDx2, fp32 );
						L0.aZP[cL] = w; L0.aZM[cR] = w;
						L0.diag[cL] += w; L0.diag[cR] += w;
					}
				}
			}
		}

		// Deactivate any cell with zero diagonal (disconnected interior pocket with all closed faces)
		size_t firstActive = n;
		for( size_t c = 0u; c < n; ++c ) {
			if( L0.diag[c] <= 0.0 ) {
				L0.active[c] = 0u;
				p[c] = 0.0;
			} else if( firstActive == n ) {
				firstActive = c;
			}
		}
		if( firstActive == n ) {
			out.converged = true;
			return out;
		}
		// Pure Neumann fallback: pin one reference cell to remove constant nullspace
		if( !hasDirichletBoundary ) {
			L0.diag[firstActive] *= ( 1.0 + 1e-6 );
		}

		// 2. Build topology-aware Galerkin MG hierarchy (up to maxMgLevels)
		const uint32_t maxLvls = std::max( 1u, opts.maxMgLevels );
		while( levels.size() < maxLvls ) {
			MgLevel coarse;
			if( !BuildTopologyAwareCoarseLevel( levels.back(), coarse, fp32 ) ) {
				break;
			}
			levels.push_back( std::move( coarse ) );
		}
		out.mgLevelsUsed = static_cast<uint32_t>( levels.size() );

		// 3. Outer PCG with SPD V-cycle preconditioner
		std::vector<double> xVec( n, 0.0 );
		std::vector<double> bVec( n, 0.0 );
		std::vector<double> rVec( n, 0.0 );
		std::vector<double> zVec( n, 0.0 );
		std::vector<double> pDir( n, 0.0 );
		std::vector<double> Ap( n, 0.0 );

		double bNorm2 = 0.0;
		for( size_t c = 0u; c < n; ++c ) {
			if( levels[0].active[c] ) {
				xVec[c] = Quantize( p[c], fp32 );
				bVec[c] = Quantize( rhs[c], fp32 );
				bNorm2 += bVec[c] * bVec[c];
			}
		}
		const double bNorm = std::sqrt( bNorm2 );
		out.initialResidualNorm = bNorm;
		if( bNorm <= 1e-30 ) {
			out.converged = true;
			out.finalResidualNorm = 0.0;
			out.relativeResidual = 0.0;
			return out;
		}

		ApplyA( levels[0], xVec, Ap, fp32 );
		double rNorm2 = 0.0;
		for( size_t c = 0u; c < n; ++c ) {
			if( levels[0].active[c] ) {
				rVec[c] = Quantize( bVec[c] - Ap[c], fp32 );
				rNorm2 += rVec[c] * rVec[c];
			}
		}
		double rNorm = std::sqrt( rNorm2 );
		if( rNorm <= opts.relTolerance * bNorm ) {
			out.converged = true;
			out.finalResidualNorm = rNorm;
			out.relativeResidual = rNorm / bNorm;
			for( size_t c = 0u; c < n; ++c ) p[c] = xVec[c];
			return out;
		}

		auto applyPrecond = [&]( const std::vector<double>& rIn, std::vector<double>& zOut ) {
			levels[0].b = rIn;
			levels[0].x.assign( n, 0.0 );
			VCycle( levels, 0u, opts );
			zOut = levels[0].x;
		};

		applyPrecond( rVec, zVec );
		pDir = zVec;
		double rzOld = 0.0;
		for( size_t c = 0u; c < n; ++c ) rzOld += rVec[c] * zVec[c];

		for( uint32_t iter = 1u; iter <= opts.maxIterations; ++iter ) {
			out.iterations = iter;
			ApplyA( levels[0], pDir, Ap, fp32 );

			double pAp = 0.0;
			for( size_t c = 0u; c < n; ++c ) pAp += pDir[c] * Ap[c];
			if( pAp <= 1e-30 || !std::isfinite( pAp ) ) {
				break;
			}
			const double alphaStep = rzOld / pAp;

			rNorm2 = 0.0;
			for( size_t c = 0u; c < n; ++c ) {
				if( !levels[0].active[c] ) continue;
				xVec[c] = Quantize( xVec[c] + alphaStep * pDir[c], fp32 );
				rVec[c] = Quantize( rVec[c] - alphaStep * Ap[c], fp32 );
				rNorm2 += rVec[c] * rVec[c];
			}
			rNorm = std::sqrt( rNorm2 );
			if( rNorm <= opts.relTolerance * bNorm ) {
				// Verify true residual ||b - A x||_2 (catches fp32 CG recurrence drift);
				// if drifted above tolerance, refresh rVec from true residual and continue.
				ApplyA( levels[0], xVec, Ap, fp32 );
				double tr2 = 0.0;
				for( size_t c = 0u; c < n; ++c ) {
					if( levels[0].active[c] ) {
						const double rc = Quantize( bVec[c] - Ap[c], fp32 );
						rVec[c] = rc;
						tr2 += rc * rc;
					}
				}
				if( std::sqrt( tr2 ) <= opts.relTolerance * bNorm ) {
					out.converged = true;
					break;
				}
			}

			applyPrecond( rVec, zVec );
			double rzNew = 0.0;
			for( size_t c = 0u; c < n; ++c ) rzNew += rVec[c] * zVec[c];
			if( std::fabs( rzOld ) <= 1e-30 ) break;
			const double beta = rzNew / rzOld;
			for( size_t c = 0u; c < n; ++c ) {
				if( levels[0].active[c] ) {
					pDir[c] = Quantize( zVec[c] + beta * pDir[c], fp32 );
				}
			}
			rzOld = rzNew;
		}

		// Compute true residual norm ||b - A x||_2 / ||b||_2 (not just tracked CG recurrence)
		ApplyA( levels[0], xVec, Ap, fp32 );
		double trueR2 = 0.0;
		for( size_t c = 0u; c < n; ++c ) {
			if( levels[0].active[c] ) {
				const double rc = bVec[c] - Ap[c];
				trueR2 += rc * rc;
			}
		}
		out.finalResidualNorm = std::sqrt( trueR2 );
		out.relativeResidual = out.finalResidualNorm / bNorm;
		out.converged = ( out.relativeResidual <= opts.relTolerance );

		for( size_t c = 0u; c < n; ++c ) {
			p[c] = levels[0].active[c] ? xVec[c] : 0.0;
		}
		return out;
	}

	PremixedProjectionResult PremixedProjectionSolver::ProjectVelocity(
		const PremixedCutCellGrid& grid,
		const float* cellRho,
		const float* cellDivTarget,
		double dtS,
		float* uX,
		float* uY,
		float* uZ,
		float* pWarmStart,
		const Options& opts )
	{
		PremixedProjectionResult out;
		if( dtS <= 0.0 ) return out;
		const uint32_t nx = grid.nx, ny = grid.ny, nz = grid.nz;
		const size_t n = grid.NumCells();
		const double invDx = 1.0 / grid.dx;
		const double invDt = 1.0 / dtS;

		// 1. Build RHS = -(div_h(theta * u*) - alpha * S_div) / dt
		//    Note sign: u^{n+1} = u* - (dt / rho_f) * grad_h p'
		//    div(theta * u^{n+1}) = div(theta * u*) - dt * div((theta / rho_f) * grad_h p') = alpha * S_div
		//    => -div((theta / rho_f) * grad_h p') = -(div(theta * u*) - alpha * S_div) / dt.
		std::vector<double> rhs( n, 0.0 );
		std::vector<double> p( n, 0.0 );
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = grid.CellIdx( i, j, k );
					if( grid.alpha[c] <= 0.0f ) continue;
					const double fxM = static_cast<double>( grid.thetaX[grid.FaceXIdx( i, j, k )] ) * static_cast<double>( uX[grid.FaceXIdx( i, j, k )] );
					const double fxP = static_cast<double>( grid.thetaX[grid.FaceXIdx( i + 1u, j, k )] ) * static_cast<double>( uX[grid.FaceXIdx( i + 1u, j, k )] );
					const double fyM = static_cast<double>( grid.thetaY[grid.FaceYIdx( i, j, k )] ) * static_cast<double>( uY[grid.FaceYIdx( i, j, k )] );
					const double fyP = static_cast<double>( grid.thetaY[grid.FaceYIdx( i, j + 1u, k )] ) * static_cast<double>( uY[grid.FaceYIdx( i, j + 1u, k )] );
					const double fzM = static_cast<double>( grid.thetaZ[grid.FaceZIdx( i, j, k )] ) * static_cast<double>( uZ[grid.FaceZIdx( i, j, k )] );
					const double fzP = static_cast<double>( grid.thetaZ[grid.FaceZIdx( i, j, k + 1u )] ) * static_cast<double>( uZ[grid.FaceZIdx( i, j, k + 1u )] );
					const double divU = ( ( fxP - fxM ) + ( fyP - fyM ) + ( fzP - fzM ) ) * invDx;
					const double target = static_cast<double>( grid.alpha[c] ) * ( cellDivTarget ? static_cast<double>( cellDivTarget[c] ) : 0.0 );
					rhs[c] = -( divU - target ) * invDt;
					if( pWarmStart ) p[c] = static_cast<double>( pWarmStart[c] );
				}
			}
		}

		// 2. Solve SPD cut-cell Poisson via Topology-Aware MGCG
		out = SolvePoisson( grid, cellRho, rhs.data(), p.data(), opts );

		// 3. Correct velocities on all non-solid, non-inflow open faces:
		//    u <- u* - (dt / rho_f) * grad_h p'
		const bool perX = ( grid.bcXMin == PremixedBoundaryKind::Periodic && grid.bcXMax == PremixedBoundaryKind::Periodic );
		const bool perY = ( grid.bcYMin == PremixedBoundaryKind::Periodic && grid.bcYMax == PremixedBoundaryKind::Periodic );
		const bool perZ = ( grid.bcZMin == PremixedBoundaryKind::Periodic && grid.bcZMax == PremixedBoundaryKind::Periodic );

		// X faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i <= nx; ++i ) {
					const size_t fi = grid.FaceXIdx( i, j, k );
					if( grid.inflowMaskX[fi] ) continue;
					if( grid.thetaX[fi] <= 0.0f ) { uX[fi] = 0.0f; continue; }
					if( i == 0u ) {
						const size_t cR = grid.CellIdx( 0u, j, k );
						if( perX ) {
							const size_t cL = grid.CellIdx( nx - 1u, j, k );
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							uX[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
						} else if( grid.bcXMin == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cR] ) );
							uX[fi] -= static_cast<float>( ( dtS / rhoF ) * ( p[cR] - 0.0 ) * ( 2.0 * invDx ) );
						} else {
							uX[fi] = 0.0f;
						}
					} else if( i == nx ) {
						const size_t cL = grid.CellIdx( nx - 1u, j, k );
						if( perX ) {
							uX[fi] = uX[grid.FaceXIdx( 0u, j, k )];
						} else if( grid.bcXMax == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cL] ) );
							uX[fi] -= static_cast<float>( ( dtS / rhoF ) * ( 0.0 - p[cL] ) * ( 2.0 * invDx ) );
						} else {
							uX[fi] = 0.0f;
						}
					} else {
						const size_t cL = grid.CellIdx( i - 1u, j, k );
						const size_t cR = grid.CellIdx( i, j, k );
						if( grid.alpha[cL] <= 0.0f || grid.alpha[cR] <= 0.0f ) { uX[fi] = 0.0f; continue; }
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						uX[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
					}
				}
			}
		}

		// Y faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j <= ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = grid.FaceYIdx( i, j, k );
					if( grid.inflowMaskY[fi] ) continue;
					if( grid.thetaY[fi] <= 0.0f ) { uY[fi] = 0.0f; continue; }
					if( j == 0u ) {
						const size_t cR = grid.CellIdx( i, 0u, k );
						if( perY ) {
							const size_t cL = grid.CellIdx( i, ny - 1u, k );
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							uY[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
						} else if( grid.bcYMin == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cR] ) );
							uY[fi] -= static_cast<float>( ( dtS / rhoF ) * ( p[cR] - 0.0 ) * ( 2.0 * invDx ) );
						} else {
							uY[fi] = 0.0f;
						}
					} else if( j == ny ) {
						const size_t cL = grid.CellIdx( i, ny - 1u, k );
						if( perY ) {
							uY[fi] = uY[grid.FaceYIdx( i, 0u, k )];
						} else if( grid.bcYMax == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cL] ) );
							uY[fi] -= static_cast<float>( ( dtS / rhoF ) * ( 0.0 - p[cL] ) * ( 2.0 * invDx ) );
						} else {
							uY[fi] = 0.0f;
						}
					} else {
						const size_t cL = grid.CellIdx( i, j - 1u, k );
						const size_t cR = grid.CellIdx( i, j, k );
						if( grid.alpha[cL] <= 0.0f || grid.alpha[cR] <= 0.0f ) { uY[fi] = 0.0f; continue; }
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						uY[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
					}
				}
			}
		}

		// Z faces
		for( uint32_t k = 0u; k <= nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = grid.FaceZIdx( i, j, k );
					if( grid.inflowMaskZ[fi] ) continue;
					if( grid.thetaZ[fi] <= 0.0f ) { uZ[fi] = 0.0f; continue; }
					if( k == 0u ) {
						const size_t cR = grid.CellIdx( i, j, 0u );
						if( perZ ) {
							const size_t cL = grid.CellIdx( i, j, nz - 1u );
							const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
							uZ[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
						} else if( grid.bcZMin == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cR] ) );
							uZ[fi] -= static_cast<float>( ( dtS / rhoF ) * ( p[cR] - 0.0 ) * ( 2.0 * invDx ) );
						} else {
							uZ[fi] = 0.0f;
						}
					} else if( k == nz ) {
						const size_t cL = grid.CellIdx( i, j, nz - 1u );
						if( perZ ) {
							uZ[fi] = uZ[grid.FaceZIdx( i, j, 0u )];
						} else if( grid.bcZMax == PremixedBoundaryKind::OpenOutflow ) {
							const double rhoF = std::max( 1e-4, static_cast<double>( cellRho[cL] ) );
							uZ[fi] -= static_cast<float>( ( dtS / rhoF ) * ( 0.0 - p[cL] ) * ( 2.0 * invDx ) );
						} else {
							uZ[fi] = 0.0f;
						}
					} else {
						const size_t cL = grid.CellIdx( i, j, k - 1u );
						const size_t cR = grid.CellIdx( i, j, k );
						if( grid.alpha[cL] <= 0.0f || grid.alpha[cR] <= 0.0f ) { uZ[fi] = 0.0f; continue; }
						const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
						uZ[fi] -= static_cast<float>( ( dtS / std::max( 1e-4, rhoF ) ) * ( p[cR] - p[cL] ) * invDx );
					}
				}
			}
		}

		// Measure post-projection divergence error & save warm-start pressure
		double maxDiv = 0.0;
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = grid.CellIdx( i, j, k );
					if( pWarmStart ) pWarmStart[c] = static_cast<float>( p[c] );
					if( grid.alpha[c] <= 0.0f ) continue;
					const double fxM = static_cast<double>( grid.thetaX[grid.FaceXIdx( i, j, k )] ) * static_cast<double>( uX[grid.FaceXIdx( i, j, k )] );
					const double fxP = static_cast<double>( grid.thetaX[grid.FaceXIdx( i + 1u, j, k )] ) * static_cast<double>( uX[grid.FaceXIdx( i + 1u, j, k )] );
					const double fyM = static_cast<double>( grid.thetaY[grid.FaceYIdx( i, j, k )] ) * static_cast<double>( uY[grid.FaceYIdx( i, j, k )] );
					const double fyP = static_cast<double>( grid.thetaY[grid.FaceYIdx( i, j + 1u, k )] ) * static_cast<double>( uY[grid.FaceYIdx( i, j + 1u, k )] );
					const double fzM = static_cast<double>( grid.thetaZ[grid.FaceZIdx( i, j, k )] ) * static_cast<double>( uZ[grid.FaceZIdx( i, j, k )] );
					const double fzP = static_cast<double>( grid.thetaZ[grid.FaceZIdx( i, j, k + 1u )] ) * static_cast<double>( uZ[grid.FaceZIdx( i, j, k + 1u )] );
					const double divU = ( ( fxP - fxM ) + ( fyP - fyM ) + ( fzP - fzM ) ) * invDx;
					const double target = static_cast<double>( grid.alpha[c] ) * ( cellDivTarget ? static_cast<double>( cellDivTarget[c] ) : 0.0 );
					maxDiv = std::max( maxDiv, std::fabs( divU - target ) );
				}
			}
		}
		out.maxDivergenceAfter = maxDiv;
		return out;
	}
}
