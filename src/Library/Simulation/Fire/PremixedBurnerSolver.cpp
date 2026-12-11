//////////////////////////////////////////////////////////////////////
//
//  PremixedBurnerSolver.cpp - 3D Cartesian cut-cell low-Mach premixed /
//  partially-premixed combustion solver (CPU reference + Metal dispatch
//  + binary checkpoint/resume + "fire.premixed" contract registration).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedBurnerSolver.h"
#include "../SimulationParameterSchema.h"
#include "../SimulationSolver.h"
#include "../../Utilities/FireCase.h"
#include "../../Utilities/FireOptics.h"
#include "../../Utilities/FireSequence.h"
#include "../../Utilities/FireSimulationRecords.h"
#include "../../Utilities/RISECBOR64.h"

#if defined(RISE_ENABLE_OPENVDB)
#include <openvdb/openvdb.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>

namespace RISE
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kRu = PremixedConstants::kUniversalGasConstantJPerKmolK;
		constexpr double kAvogadro = 6.02214076e26; // molecules / kmol
		constexpr uint32_t kCheckpointMagic = 0x504D5843u; // "PMXC"
		constexpr uint32_t kCheckpointVersion = 1u;

		static inline double Smoothstep( double e0, double e1, double x )
		{
			if( x <= e0 ) return 0.0;
			if( x >= e1 ) return 1.0;
			const double t = ( x - e0 ) / ( e1 - e0 );
			return t * t * ( 3.0 - 2.0 * t );
		}

		static inline double McLimiter( double dl, double dr )
		{
			if( dl * dr <= 0.0 ) return 0.0;
			const double sgn = ( dl > 0.0 ) ? 1.0 : -1.0;
			const double a = std::fabs( dl );
			const double b = std::fabs( dr );
			return sgn * std::min( 0.5 * ( a + b ), 2.0 * std::min( a, b ) );
		}

		// Exact Verwer-Sommeijer (2004) RKC2 coefficients (eps = 2/13)
		struct Rkc2Coeffs
		{
			uint32_t s = 2u;
			std::vector<double> b, mu, nu, muTilde, gammaTilde;
		};

		static Rkc2Coeffs BuildRkc2( uint32_t sIn )
		{
			const uint32_t s = std::max( 2u, sIn );
			Rkc2Coeffs r;
			r.s = s;
			const double eps = 2.0 / 13.0;
			const double sd = static_cast<double>( s );
			const double w0 = 1.0 + eps / ( sd * sd );
			std::vector<double> T( s + 1u, 0.0 ), Tp( s + 1u, 0.0 ), Tpp( s + 1u, 0.0 );
			T[0] = 1.0; Tp[0] = 0.0; Tpp[0] = 0.0;
			T[1] = w0;  Tp[1] = 1.0; Tpp[1] = 0.0;
			for( uint32_t j = 2u; j <= s; ++j ) {
				T[j]   = 2.0 * w0 * T[j - 1u] - T[j - 2u];
				Tp[j]  = 2.0 * T[j - 1u] + 2.0 * w0 * Tp[j - 1u] - Tp[j - 2u];
				Tpp[j] = 4.0 * Tp[j - 1u] + 2.0 * w0 * Tpp[j - 1u] - Tpp[j - 2u];
			}
			const double w1 = Tp[s] / Tpp[s];
			r.b.assign( s + 1u, 0.0 );
			r.mu.assign( s + 1u, 0.0 );
			r.nu.assign( s + 1u, 0.0 );
			r.muTilde.assign( s + 1u, 0.0 );
			r.gammaTilde.assign( s + 1u, 0.0 );
			for( uint32_t j = 2u; j <= s; ++j ) {
				r.b[j] = Tpp[j] / ( Tp[j] * Tp[j] );
			}
			r.b[0] = r.b[2];
			r.b[1] = r.b[2];
			r.muTilde[1] = r.b[1] * w1;
			for( uint32_t j = 2u; j <= s; ++j ) {
				r.mu[j]         = 2.0 * w0 * r.b[j] / r.b[j - 1u];
				r.nu[j]         = -r.b[j] / r.b[j - 2u];
				r.muTilde[j]    = 2.0 * w1 * r.b[j] / r.b[j - 1u];
				r.gammaTilde[j] = -( 1.0 - r.b[j - 1u] * T[j - 1u] ) * r.muTilde[j];
			}
			return r;
		}

		// Lower heating value [J/kg_fuel] for nominal HRR / CH* anchoring
		static double FuelLowerHeatingValueJPerKg( PremixedFuelKind fuel )
		{
			// Computed exactly from NASA-9 300 K complete stoichiometric combustion enthalpy
			const double nC = static_cast<double>( PremixedChemistryRecords::FuelCarbonAtoms( fuel ) );
			const double nH = static_cast<double>( PremixedChemistryRecords::FuelHydrogenAtoms( fuel ) );
			const PremixedSpeciesId fId = PremixedChemistryRecords::SpeciesForSlot( fuel, PremixedStateIndex::kFuel );
			const double hF   = PremixedChemistryRecords::MolarEnthalpyJPerKmol( fId, 300.0 );
			const double hO2  = PremixedChemistryRecords::MolarEnthalpyJPerKmol( PremixedSpeciesId::O2, 300.0 );
			const double hCO2 = PremixedChemistryRecords::MolarEnthalpyJPerKmol( PremixedSpeciesId::CO2, 300.0 );
			const double hH2O = PremixedChemistryRecords::MolarEnthalpyJPerKmol( PremixedSpeciesId::H2O, 300.0 );
			const double wF   = PremixedChemistryRecords::MolecularWeightKgPerKmol( fId );
			const double qMol = ( hF + ( nC + 0.25 * nH ) * hO2 ) - ( nC * hCO2 + 0.5 * nH * hH2O );
			return qMol / wF;
		}

		// Interpolated Cantera delta_L(phi) [m] from Stage P0 pinned curves (fire_sim_premixed_sl_ref_v1.json)
		static double InterpDeltaL( const double phis[15], const double dLsMm[15], double phi )
		{
			if( phi <= phis[0] ) return dLsMm[0] * 1e-3;
			if( phi >= phis[14] ) return dLsMm[14] * 1e-3;
			for( int i = 0; i < 14; ++i ) {
				if( phi >= phis[i] && phi <= phis[i + 1] ) {
					const double t = ( phi - phis[i] ) / ( phis[i + 1] - phis[i] );
					return ( dLsMm[i] + t * ( dLsMm[i + 1] - dLsMm[i] ) ) * 1e-3;
				}
			}
			return dLsMm[4] * 1e-3;
		}

		static inline int WrapOrClamp( int idx, uint32_t dim, bool periodic )
		{
			if( periodic ) {
				const int n = static_cast<int>( dim );
				int r = idx % n;
				return ( r < 0 ) ? ( r + n ) : r;
			}
			if( idx < 0 ) return 0;
			if( idx >= static_cast<int>( dim ) ) return static_cast<int>( dim ) - 1;
			return idx;
		}

		template<typename T>
		static void WritePOD( std::ofstream& os, const T& val )
		{
			os.write( reinterpret_cast<const char*>( &val ), sizeof( T ) );
		}

		template<typename T>
		static bool ReadPOD( std::ifstream& is, T& val )
		{
			is.read( reinterpret_cast<char*>( &val ), sizeof( T ) );
			return static_cast<bool>( is );
		}
	}

	// ---- PremixedBurnerConfig static helpers ----

	double PremixedBurnerConfig::EstimateDeltaLM( PremixedFuelKind fuel, double phi )
	{
		static const double kPhis[15] = { 0.65, 0.75, 0.85, 0.95, 1.00, 1.05, 1.10, 1.20, 1.30, 1.40, 1.50, 1.60, 1.80, 2.00, 2.20 };
		static const double kCH4Mm[15] = { 0.782, 0.583, 0.491, 0.449, 0.439, 0.432, 0.429, 0.464, 0.621, 1.005, 1.338, 1.638, 2.347, 3.157, 4.121 };
		static const double kC3H8Mm[15] = { 0.627, 0.490, 0.424, 0.391, 0.380, 0.372, 0.366, 0.368, 0.408, 0.514, 0.740, 1.077, 1.866, 2.866, 4.066 };
		return InterpDeltaL( kPhis, ( fuel == PremixedFuelKind::Methane ) ? kCH4Mm : kC3H8Mm, phi );
	}

	double PremixedBurnerConfig::ComputeRecommendedF0( PremixedFuelKind fuel, double phi, double dx )
	{
		const double dL = EstimateDeltaLM( fuel, phi );
		return std::max( 1.0, ( 4.5 * dx ) / std::max( 1e-5, dL ) );
	}

	double PremixedBurnerConfig::ComputeMaxSafeRkcDtS( uint32_t rkcStages, double F0, double dx )
	{
		// Conservative D_{H2,N2}(2300 K, 1 atm) ~ 3.5e-3 m^2/s in 3D:
		// Forward Euler 3D diffusion limit: dx^2 / (6 * F0 * D_max)
		// Exact RKC2 (eps=2/13) stability radius: ~0.653 * (s^2 - 1) vs FE radius 2.0 => gain ~0.326*(s^2-1)
		const double dMax = PremixedChemistryRecords::SpeciesBinaryDiffN2M2S(
			PremixedSpeciesId::H2, 2300.0, PremixedConstants::kStandardPressurePa );
		const double dtFE = ( dx * dx ) / ( 6.0 * std::max( 1.0, F0 ) * std::max( 1e-5, dMax ) );
		const double s = static_cast<double>( std::max( 2u, rkcStages ) );
		const double rkcGain = 0.326 * ( s * s - 1.0 );
		return 0.85 * std::max( 1.0, rkcGain ) * dtFE;
	}

	uint32_t PremixedBurnerConfig::ComputeRecommendedRkcStages( double F0, double dx, double targetDtS )
	{
		for( uint32_t s = 4u; s <= 12u; ++s ) {
			if( ComputeMaxSafeRkcDtS( s, F0, dx ) >= targetDtS ) {
				return s;
			}
		}
		return 12u;
	}

	// ---- PremixedBurnerState ----

	void PremixedBurnerState::Allocate( const PremixedCutCellGrid& grid )
	{
		nx = grid.nx; ny = grid.ny; nz = grid.nz;
		stepIndex = 0u;
		simTimeS = 0.0;
		statusFlags = kPremixedStatusOk;
		const size_t n = grid.NumCells();
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			rhoY[k].assign( n, 0.0f );
		}
		H.assign( n, 0.0f );
		T.assign( n, static_cast<float>( PremixedConstants::kReferenceTempK ) );
		F.assign( n, 1.0f );
		omega1.assign( n, 0.0f );
		p.assign( n, 0.0f );
		uX.assign( grid.NumFacesX(), 0.0f );
		uY.assign( grid.NumFacesY(), 0.0f );
		uZ.assign( grid.NumFacesZ(), 0.0f );
	}

	void PremixedBurnerState::FillUniformState(
		const PremixedCutCellGrid& grid,
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK,
		double pressurePa )
	{
		Allocate( grid );
		const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, Y, temperatureK, pressurePa );
		const double h   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, Y, temperatureK );
		const size_t n = grid.NumCells();
		for( size_t c = 0u; c < n; ++c ) {
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				rhoY[k][c] = static_cast<float>( rho * Y[k] );
			}
			H[c] = static_cast<float>( rho * h );
			T[c] = static_cast<float>( temperatureK );
			F[c] = 1.0f;
		}
	}

	// ---- PremixedBurnerEngine ----

	PremixedBurnerEngine::PremixedBurnerEngine() = default;

	PremixedBurnerEngine::~PremixedBurnerEngine()
	{
		if( m_metalSession ) {
			PremixedMetalDestroy( m_metalSession );
			m_metalSession = nullptr;
		}
	}

	bool PremixedBurnerEngine::Initialize(
		const PremixedBurnerConfig& cfg,
		const PremixedCutCellGrid& grid,
		const PremixedBurnerState& initialState,
		std::string& error )
	{
		if( m_metalSession ) {
			PremixedMetalDestroy( m_metalSession );
			m_metalSession = nullptr;
		}
		if( grid.NumCells() == 0u || initialState.H.size() != grid.NumCells() ) {
			error = "PremixedBurnerEngine::Initialize: invalid grid or state dimensions";
			return false;
		}

		m_cfg = cfg;
		m_grid = grid;
		m_state = initialState;

		// Enforce prescribed inflow velocities on initial state
		for( const PremixedInflowFace& f : m_grid.inflowFaces ) {
			if( f.axis == 0u )      m_state.uX[m_grid.FaceXIdx( f.i, f.j, f.k )] = f.velocityMPerS;
			else if( f.axis == 1u ) m_state.uY[m_grid.FaceYIdx( f.i, f.j, f.k )] = f.velocityMPerS;
			else if( f.axis == 2u ) m_state.uZ[m_grid.FaceZIdx( f.i, f.j, f.k )] = f.velocityMPerS;
		}

		if( m_cfg.preferMetal && !m_cfg.cpuUseFP64 && PremixedMetalBackendAvailable() ) {
			m_metalSession = PremixedMetalCreate( m_cfg, m_grid, m_state, error );
			if( !m_metalSession ) {
				// Surface Metal init error cleanly rather than silently hiding it
				return false;
			}
		}

		m_lastDiag = ComputeHostDiagnostics();
		return true;
	}

	bool PremixedBurnerEngine::SyncToHost( std::string& error )
	{
		if( !m_metalSession ) return true;
		return PremixedMetalDownloadState( m_metalSession, m_state, error );
	}

	bool PremixedBurnerEngine::SyncFromHost( std::string& error )
	{
		if( !m_metalSession ) return true;
		return PremixedMetalUploadState( m_metalSession, m_state, error );
	}

	bool PremixedBurnerEngine::StepBatch(
		uint32_t numSteps,
		PremixedStepDiagnostics& outDiag,
		std::string& error )
	{
		if( numSteps == 0u ) {
			outDiag = m_lastDiag;
			return true;
		}

		if( m_metalSession ) {
			const double dtUse = ( m_cfg.fixedDtS > 0.0 )
				? m_cfg.fixedDtS
				: std::min( m_cfg.maxDtS, PremixedBurnerConfig::ComputeMaxSafeRkcDtS( m_cfg.rkcStages, m_cfg.thickeningF0, m_grid.dx ) );
			if( !PremixedMetalStepBatch( m_metalSession, numSteps, dtUse, outDiag, error ) ) {
				return false;
			}
			m_lastDiag = outDiag;
			return true;
		}

		for( uint32_t s = 0u; s < numSteps; ++s ) {
			double dtS = m_cfg.fixedDtS;
			if( dtS <= 0.0 ) {
				double uMax = 1e-3;
				for( float v : m_state.uX ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
				for( float v : m_state.uY ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
				for( float v : m_state.uZ ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
				const double dtAdv = m_cfg.cflAdv * m_grid.dx / uMax;
				const double dtRkc = PremixedBurnerConfig::ComputeMaxSafeRkcDtS( m_cfg.rkcStages, m_cfg.thickeningF0, m_grid.dx );
				dtS = std::min( m_cfg.maxDtS, std::min( dtAdv, dtRkc ) );
			}
			StepOneCPU( dtS, outDiag );
			if( outDiag.statusFlags & kPremixedStatusNonFinite ) {
				error = "PremixedBurnerEngine CPU backend encountered non-finite state";
				m_lastDiag = outDiag;
				return false;
			}
		}
		m_lastDiag = outDiag;
		return true;
	}

	void PremixedBurnerEngine::UpdateDynamicThickeningCPU()
	{
		const size_t n = m_grid.NumCells();
		const double F0 = std::max( 1.0, m_cfg.thickeningF0 );
		if( F0 <= 1.0001 ) {
			std::fill( m_state.F.begin(), m_state.F.end(), 1.0f );
			return;
		}
		if( !m_cfg.enableDynamicThickening ) {
			std::fill( m_state.F.begin(), m_state.F.end(), static_cast<float>( F0 ) );
			return;
		}

		const uint32_t nx = m_grid.nx, ny = m_grid.ny, nz = m_grid.nz;
		const bool perX = ( m_grid.bcXMin == PremixedBoundaryKind::Periodic && m_grid.bcXMax == PremixedBoundaryKind::Periodic );
		const bool perY = ( m_grid.bcYMin == PremixedBoundaryKind::Periodic && m_grid.bcYMax == PremixedBoundaryKind::Periodic );
		const bool perZ = ( m_grid.bcZMin == PremixedBoundaryKind::Periodic && m_grid.bcZMax == PremixedBoundaryKind::Periodic );

		// 1. Pre-saturated reaction core: S0 = min(1.0, 5 * omega1 / omega1_ref)
		const double invRef = 5.0 / std::max( 1e-6, m_cfg.omega1Ref );
		std::vector<float> bufA( n, 0.0f );
		std::vector<float> bufB( n, 0.0f );
		for( size_t c = 0u; c < n; ++c ) {
			if( m_grid.alpha[c] <= 0.0f ) continue;
			const double v = std::max( 0.0, static_cast<double>( m_state.omega1[c] ) ) * invRef;
			bufA[c] = static_cast<float>( std::min( 1.0, v ) );
		}

		// 2. Separable 3D morphological max-dilation over radius R = ceil(1.2 * F0 * delta_L / dx)
		const int rad = std::max( 1, std::min( 16, static_cast<int>( std::ceil( 1.2 * F0 * m_cfg.deltaLRefM / m_grid.dx ) ) ) );

		// X dilation
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					float mVal = 0.0f;
					for( int d = -rad; d <= rad; ++d ) {
						const uint32_t ni = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + d, nx, perX ) );
						mVal = std::max( mVal, bufA[m_grid.CellIdx( ni, j, k )] );
					}
					bufB[m_grid.CellIdx( i, j, k )] = mVal;
				}
			}
		}
		// Y dilation
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					float mVal = 0.0f;
					for( int d = -rad; d <= rad; ++d ) {
						const uint32_t nj = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + d, ny, perY ) );
						mVal = std::max( mVal, bufB[m_grid.CellIdx( i, nj, k )] );
					}
					bufA[m_grid.CellIdx( i, j, k )] = mVal;
				}
			}
		}
		// Z dilation
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					float mVal = 0.0f;
					for( int d = -rad; d <= rad; ++d ) {
						const uint32_t nk = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + d, nz, perZ ) );
						mVal = std::max( mVal, bufA[m_grid.CellIdx( i, j, nk )] );
					}
					bufB[m_grid.CellIdx( i, j, k )] = mVal;
				}
			}
		}

		// 3. One-cell 1-2-1 smoothing pass along each axis + wall damping w_wall(d_perp)
		for( uint32_t k = 0u; k < nz; ++k ) {
			const uint32_t km = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) - 1, nz, perZ ) );
			const uint32_t kp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + 1, nz, perZ ) );
			for( uint32_t j = 0u; j < ny; ++j ) {
				const uint32_t jm = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) - 1, ny, perY ) );
				const uint32_t jp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + 1, ny, perY ) );
				for( uint32_t i = 0u; i < nx; ++i ) {
					const uint32_t im = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) - 1, nx, perX ) );
					const uint32_t ip = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + 1, nx, perX ) );
					const size_t c = m_grid.CellIdx( i, j, k );
					if( m_grid.alpha[c] <= 0.0f ) {
						m_state.F[c] = 1.0f;
						continue;
					}
					const double omegaSmooth = ( 2.0 * bufB[c]
						+ bufB[m_grid.CellIdx( im, j, k )] + bufB[m_grid.CellIdx( ip, j, k )]
						+ bufB[m_grid.CellIdx( i, jm, k )] + bufB[m_grid.CellIdx( i, jp, k )]
						+ bufB[m_grid.CellIdx( i, j, km )] + bufB[m_grid.CellIdx( i, j, kp )] ) / 8.0;
					const double wWall = Smoothstep( m_cfg.wallDampMinM, m_cfg.wallDampMaxM, static_cast<double>( m_grid.solidDist[c] ) );
					const double fRaw = 1.0 + ( F0 - 1.0 ) * omegaSmooth * wWall;
					const double fEff = std::max( std::min( F0, m_cfg.wallThickeningFloor ), fRaw );
					m_state.F[c] = static_cast<float>( fEff );
				}
			}
		}
	}

	void PremixedBurnerEngine::ApplySmallCellRedistributionCPU(
		std::vector<float> rhoYArr[PremixedStateIndex::kCount],
		std::vector<float>& hArr ) const
	{
		// Blend tiny cut cells (0 < alpha < 0.25) conservatively with face-connected neighbors
		// to prevent small-cell CFL blowup while conserving total mass & total enthalpy identically.
		constexpr unsigned int kS = PremixedStateIndex::kCount;
		for( const PremixedSmallCellRedist& sc : m_grid.smallCells ) {
			const uint32_t s = sc.srcCell;
			const double aSrc = static_cast<double>( m_grid.alpha[s] );
			if( aSrc <= 0.0 || sc.numTargets == 0u ) continue;
			const double blend = 1.0 - ( aSrc / static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ) );
			if( blend <= 0.0 ) continue;

			// Compute weighted neighbor average state
			double avgRhoY[kS] = { 0.0 };
			double avgH = 0.0;
			for( uint8_t t = 0u; t < sc.numTargets; ++t ) {
				const uint32_t d = sc.dstCell[t];
				const double w = static_cast<double>( sc.weight[t] );
				for( unsigned int k = 0u; k < kS; ++k ) avgRhoY[k] += w * static_cast<double>( rhoYArr[k][d] );
				avgH += w * static_cast<double>( hArr[d] );
			}

			// Conservative exchange delta = blend * aSrc * (src - avg) distributed to targets
			for( unsigned int k = 0u; k < kS; ++k ) {
				const double dM = blend * aSrc * ( static_cast<double>( rhoYArr[k][s] ) - avgRhoY[k] );
				rhoYArr[k][s] = static_cast<float>( static_cast<double>( rhoYArr[k][s] ) - dM / aSrc );
				for( uint8_t t = 0u; t < sc.numTargets; ++t ) {
					const uint32_t d = sc.dstCell[t];
					const double aDst = static_cast<double>( m_grid.alpha[d] );
					rhoYArr[k][d] = static_cast<float>( static_cast<double>( rhoYArr[k][d] ) + ( dM * static_cast<double>( sc.weight[t] ) ) / aDst );
				}
			}
			{
				const double dH = blend * aSrc * ( static_cast<double>( hArr[s] ) - avgH );
				hArr[s] = static_cast<float>( static_cast<double>( hArr[s] ) - dH / aSrc );
				for( uint8_t t = 0u; t < sc.numTargets; ++t ) {
					const uint32_t d = sc.dstCell[t];
					const double aDst = static_cast<double>( m_grid.alpha[d] );
					hArr[d] = static_cast<float>( static_cast<double>( hArr[d] ) + ( dH * static_cast<double>( sc.weight[t] ) ) / aDst );
				}
			}
		}
	}

	void PremixedBurnerEngine::EvalDiffusionRhsCPU(
		const std::vector<float> inRhoY[PremixedStateIndex::kCount],
		const std::vector<float>& inH,
		const std::vector<float>& inT,
		std::vector<float> outRhsRhoY[PremixedStateIndex::kCount],
		std::vector<float>& outRhsH,
		double& outWallHeatLossW ) const
	{
		(void)inH;
		constexpr unsigned int kS = PremixedStateIndex::kCount;
		const uint32_t nx = m_grid.nx, ny = m_grid.ny, nz = m_grid.nz;
		const size_t n = m_grid.NumCells();
		const double dx = m_grid.dx;
		const double invDx = 1.0 / dx;
		const double dx3 = dx * dx * dx;

		for( unsigned int k = 0u; k < kS; ++k ) outRhsRhoY[k].assign( n, 0.0f );
		outRhsH.assign( n, 0.0f );
		outWallHeatLossW = 0.0;

		double W[kS];
		for( unsigned int k = 0u; k < kS; ++k ) {
			W[k] = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( m_cfg.fuel, k ) );
		}

		// Precompute cell rho, Y, X, meanW, k_cond, D_{k,N2} for active cells
		std::vector<double> cellRho( n, 0.0 );
		std::vector<double> cellMeanW( n, 28.0 );
		std::vector<double> cellCond( n, 0.025 );
		std::vector<double> cellY( n * kS, 0.0 );
		std::vector<double> cellX( n * kS, 0.0 );
		std::vector<double> cellD( n * kS, 0.0 );

		for( size_t c = 0u; c < n; ++c ) {
			if( m_grid.alpha[c] <= 0.0f ) continue;
			double rho = 0.0;
			for( unsigned int k = 0u; k < kS; ++k ) rho += std::max( 0.0, static_cast<double>( inRhoY[k][c] ) );
			rho = std::max( 1e-6, rho );
			cellRho[c] = rho;
			double Y[kS], X[kS];
			for( unsigned int k = 0u; k < kS; ++k ) {
				Y[k] = std::max( 0.0, static_cast<double>( inRhoY[k][c] ) ) / rho;
				cellY[c * kS + k] = Y[k];
			}
			double meanW = 28.0;
			PremixedChemistryRecords::MassToMoleFractions( m_cfg.fuel, Y, X, meanW );
			cellMeanW[c] = meanW;
			for( unsigned int k = 0u; k < kS; ++k ) cellX[c * kS + k] = X[k];

			double mu = 0.0, cond = 0.0, diff[kS];
			PremixedChemistryRecords::MixtureTransport( m_cfg.fuel, Y, static_cast<double>( inT[c] ), m_cfg.pressurePa, mu, cond, diff );
			cellCond[c] = cond;
			for( unsigned int k = 0u; k < kS; ++k ) cellD[c * kS + k] = diff[k];
		}

		// Helper: compute conservative face diffusive flux (cL -> cR) across an open interior/periodic face
		auto accumInteriorFace = [&]( size_t cL, size_t cR, double theta ) {
			if( theta <= 0.0 ) return;
			const double aL = static_cast<double>( m_grid.alpha[cL] );
			const double aR = static_cast<double>( m_grid.alpha[cR] );
			if( aL <= 0.0 || aR <= 0.0 ) return;

			const double fFace = 0.5 * ( static_cast<double>( m_state.F[cL] ) + static_cast<double>( m_state.F[cR] ) );
			const double tFace = 0.5 * ( static_cast<double>( inT[cL] ) + static_cast<double>( inT[cR] ) );
			const double rhoF  = 0.5 * ( cellRho[cL] + cellRho[cR] );
			const double wBarF = 0.5 * ( cellMeanW[cL] + cellMeanW[cR] );
			const double kFace = 0.5 * ( cellCond[cL] + cellCond[cR] );

			double jRaw[kS];
			double sumJ = 0.0;
			for( unsigned int k = 0u; k < kS; ++k ) {
				const double dFace = 0.5 * ( cellD[cL * kS + k] + cellD[cR * kS + k] );
				const double gradX = ( cellX[cR * kS + k] - cellX[cL * kS + k] ) * invDx;
				jRaw[k] = -fFace * rhoF * ( W[k] / wBarF ) * dFace * gradX;
				sumJ += jRaw[k];
			}

			double qSpeciesH = 0.0;
			const double effAL = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), aL );
			const double effAR = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), aR );
			const double scaleL = ( theta * invDx ) / effAL;
			const double scaleR = ( theta * invDx ) / effAR;

			for( unsigned int k = 0u; k < kS; ++k ) {
				const double yFace = 0.5 * ( cellY[cL * kS + k] + cellY[cR * kS + k] );
				const double jk = jRaw[k] - yFace * sumJ; // Exact Hirschfelder-Curtiss: sum_k jk == 0
				const double hk = PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg(
					PremixedChemistryRecords::SpeciesForSlot( m_cfg.fuel, k ), tFace );
				qSpeciesH += hk * jk;
				// Flux from L to R removes jk from L and adds jk to R
				outRhsRhoY[k][cL] = static_cast<float>( static_cast<double>( outRhsRhoY[k][cL] ) - jk * scaleL );
				outRhsRhoY[k][cR] = static_cast<float>( static_cast<double>( outRhsRhoY[k][cR] ) + jk * scaleR );
			}
			const double qCond = -fFace * kFace * ( static_cast<double>( inT[cR] ) - static_cast<double>( inT[cL] ) ) * invDx;
			const double qH = qCond + qSpeciesH;
			outRhsH[cL] = static_cast<float>( static_cast<double>( outRhsH[cL] ) - qH * scaleL );
			outRhsH[cR] = static_cast<float>( static_cast<double>( outRhsH[cR] ) + qH * scaleR );
		};

		const bool perX = ( m_grid.bcXMin == PremixedBoundaryKind::Periodic && m_grid.bcXMax == PremixedBoundaryKind::Periodic );
		const bool perY = ( m_grid.bcYMin == PremixedBoundaryKind::Periodic && m_grid.bcYMax == PremixedBoundaryKind::Periodic );
		const bool perZ = ( m_grid.bcZMin == PremixedBoundaryKind::Periodic && m_grid.bcZMax == PremixedBoundaryKind::Periodic );

		// X interior + periodic faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 1u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceXIdx( i, j, k );
					if( m_grid.inflowMaskX[fi] ) continue;
					accumInteriorFace( m_grid.CellIdx( i - 1u, j, k ), m_grid.CellIdx( i, j, k ), static_cast<double>( m_grid.thetaX[fi] ) );
				}
				if( perX ) {
					const size_t fi = m_grid.FaceXIdx( 0u, j, k );
					accumInteriorFace( m_grid.CellIdx( nx - 1u, j, k ), m_grid.CellIdx( 0u, j, k ), static_cast<double>( m_grid.thetaX[fi] ) );
				}
			}
		}

		// Y interior + periodic faces
		for( uint32_t k = 0u; k < nz; ++k ) {
			for( uint32_t j = 1u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceYIdx( i, j, k );
					if( m_grid.inflowMaskY[fi] ) continue;
					accumInteriorFace( m_grid.CellIdx( i, j - 1u, k ), m_grid.CellIdx( i, j, k ), static_cast<double>( m_grid.thetaY[fi] ) );
				}
			}
			if( perY ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceYIdx( i, 0u, k );
					accumInteriorFace( m_grid.CellIdx( i, ny - 1u, k ), m_grid.CellIdx( i, 0u, k ), static_cast<double>( m_grid.thetaY[fi] ) );
				}
			}
		}

		// Z interior + periodic faces
		for( uint32_t k = 1u; k < nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceZIdx( i, j, k );
					if( m_grid.inflowMaskZ[fi] ) continue;
					accumInteriorFace( m_grid.CellIdx( i, j, k - 1u ), m_grid.CellIdx( i, j, k ), static_cast<double>( m_grid.thetaZ[fi] ) );
				}
			}
		}
		if( perZ ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceZIdx( i, j, 0u );
					accumInteriorFace( m_grid.CellIdx( i, j, nz - 1u ), m_grid.CellIdx( i, j, 0u ), static_cast<double>( m_grid.thetaZ[fi] ) );
				}
			}
		}

		// Isothermal cut-wall conductive heat flux q_wall = -k(T) * (T - T_wall) * A_wall / (V_cell * d_perp)
		for( size_t c = 0u; c < n; ++c ) {
			const double a = static_cast<double>( m_grid.alpha[c] );
			const double area = static_cast<double>( m_grid.wallArea[c] );
			if( a <= 0.0 || area <= 0.0 ) continue;
			const double dPerp = std::max( 0.25 * dx, static_cast<double>( m_grid.wallDist[c] ) );
			const double dT = static_cast<double>( inT[c] ) - static_cast<double>( m_grid.wallTempK[c] );
			const double qLossW = cellCond[c] * dT * area / dPerp;
			const double effV = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), a ) * dx3;
			outRhsH[c] = static_cast<float>( static_cast<double>( outRhsH[c] ) - qLossW / effV );
			outWallHeatLossW += qLossW;
		}
	}

	void PremixedBurnerEngine::StepOneCPU( double dtS, PremixedStepDiagnostics& outDiag )
	{
		constexpr unsigned int kS = PremixedStateIndex::kCount;
		const uint32_t nx = m_grid.nx, ny = m_grid.ny, nz = m_grid.nz;
		const size_t n = m_grid.NumCells();
		const double dx = m_grid.dx;
		const double invDx = 1.0 / dx;
		const double dx3 = dx * dx * dx;
		const bool useFP32Reg = !m_cfg.cpuUseFP64;

		// Inlet & ambient reference compositions
		double yInlet[kS], yAmbient[kS];
		PremixedChemistryRecords::BuildFuelAirMassFractions( m_cfg.fuel, m_cfg.phiPrimary, yInlet );
		PremixedChemistryRecords::BuildFuelAirMassFractions( m_cfg.fuel, 0.0, yAmbient );
		const double rhoInlet = PremixedChemistryRecords::IdealGasDensityKgPerM3( m_cfg.fuel, yInlet, m_cfg.inletTempK, m_cfg.pressurePa );
		const double hInlet   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( m_cfg.fuel, yInlet, m_cfg.inletTempK );
		const double rhoAmb   = PremixedChemistryRecords::IdealGasDensityKgPerM3( m_cfg.fuel, yAmbient, m_cfg.ambientTempK, m_cfg.pressurePa );
		const double hAmb     = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( m_cfg.fuel, yAmbient, m_cfg.ambientTempK );

		// 1. Update dynamic thickening field F(x) from previous step's omega1
		UpdateDynamicThickeningCPU();

		// 2. Fixed-stage RKC2 conservative diffusion + cut-wall heat loss
		const Rkc2Coeffs rkc = BuildRkc2( m_cfg.rkcStages );
		std::vector<float> rhoY0[kS], rhoYJm1[kS], rhoYJm2[kS], rhoYCur[kS], F0_RY[kS], Fcur_RY[kS];
		for( unsigned int k = 0u; k < kS; ++k ) {
			rhoY0[k] = m_state.rhoY[k];
			rhoYJm1[k].resize( n );
			rhoYJm2[k] = rhoY0[k];
			rhoYCur[k].resize( n );
		}
		std::vector<float> H0 = m_state.H;
		std::vector<float> HJm1( n ), HJm2 = H0, HCur( n ), F0_H( n ), Fcur_H( n );

		double wallHeatLossW = 0.0;
		EvalDiffusionRhsCPU( rhoY0, H0, m_state.T, F0_RY, F0_H, wallHeatLossW );

		std::vector<float> TStage = m_state.T;
		auto updateStageT = [&]( const std::vector<float> ryArr[kS], const std::vector<float>& hArr, std::vector<float>& tOut ) {
			for( size_t c = 0u; c < n; ++c ) {
				if( m_grid.alpha[c] <= 0.0f ) continue;
				double rho = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) rho += std::max( 0.0, static_cast<double>( ryArr[k][c] ) );
				if( rho <= 1e-6 ) continue;
				double Y[kS];
				for( unsigned int k = 0u; k < kS; ++k ) Y[k] = std::max( 0.0, static_cast<double>( ryArr[k][c] ) ) / rho;
				double tVal = static_cast<double>( tOut[c] );
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( m_cfg.fuel, Y, static_cast<double>( hArr[c] ) / rho, tVal, tVal );
				tOut[c] = static_cast<float>( tVal );
			}
		};

		for( size_t c = 0u; c < n; ++c ) {
			for( unsigned int k = 0u; k < kS; ++k ) {
				rhoYJm1[k][c] = static_cast<float>( static_cast<double>( rhoY0[k][c] ) + rkc.muTilde[1] * dtS * static_cast<double>( F0_RY[k][c] ) );
			}
			HJm1[c] = static_cast<float>( static_cast<double>( H0[c] ) + rkc.muTilde[1] * dtS * static_cast<double>( F0_H[c] ) );
		}
		updateStageT( rhoYJm1, HJm1, TStage );

		double stageWallLoss = 0.0;
		for( uint32_t j = 2u; j <= rkc.s; ++j ) {
			EvalDiffusionRhsCPU( rhoYJm1, HJm1, TStage, Fcur_RY, Fcur_H, stageWallLoss );
			const double c0 = 1.0 - rkc.mu[j] - rkc.nu[j];
			for( size_t c = 0u; c < n; ++c ) {
				for( unsigned int k = 0u; k < kS; ++k ) {
					rhoYCur[k][c] = static_cast<float>(
						c0 * static_cast<double>( rhoY0[k][c] )
						+ rkc.mu[j] * static_cast<double>( rhoYJm1[k][c] )
						+ rkc.nu[j] * static_cast<double>( rhoYJm2[k][c] )
						+ rkc.muTilde[j] * dtS * static_cast<double>( Fcur_RY[k][c] )
						+ rkc.gammaTilde[j] * dtS * static_cast<double>( F0_RY[k][c] ) );
				}
				HCur[c] = static_cast<float>(
					c0 * static_cast<double>( H0[c] )
					+ rkc.mu[j] * static_cast<double>( HJm1[c] )
					+ rkc.nu[j] * static_cast<double>( HJm2[c] )
					+ rkc.muTilde[j] * dtS * static_cast<double>( Fcur_H[c] )
					+ rkc.gammaTilde[j] * dtS * static_cast<double>( F0_H[c] ) );
			}
			for( unsigned int k = 0u; k < kS; ++k ) {
				rhoYJm2[k].swap( rhoYJm1[k] );
				rhoYJm1[k].swap( rhoYCur[k] );
			}
			HJm2.swap( HJm1 );
			HJm1.swap( HCur );
			if( j < rkc.s ) {
				updateStageT( rhoYJm1, HJm1, TStage );
			}
		}
		for( unsigned int k = 0u; k < kS; ++k ) m_state.rhoY[k].swap( rhoYJm1[k] );
		m_state.H.swap( HJm1 );
		ApplySmallCellRedistributionCPU( m_state.rhoY, m_state.H );

		// 3. Precompute gradient-weighted Takeno w_premixed from Y_fuel and Y_O2
		const bool perX = ( m_grid.bcXMin == PremixedBoundaryKind::Periodic && m_grid.bcXMax == PremixedBoundaryKind::Periodic );
		const bool perY = ( m_grid.bcYMin == PremixedBoundaryKind::Periodic && m_grid.bcYMax == PremixedBoundaryKind::Periodic );
		const bool perZ = ( m_grid.bcZMin == PremixedBoundaryKind::Periodic && m_grid.bcZMax == PremixedBoundaryKind::Periodic );

		std::vector<float> yFuelField( n, 0.0f );
		std::vector<float> yO2Field( n, 0.0f );
		for( size_t c = 0u; c < n; ++c ) {
			if( m_grid.alpha[c] <= 0.0f ) continue;
			double rho = 0.0;
			for( unsigned int k = 0u; k < kS; ++k ) rho += std::max( 0.0, static_cast<double>( m_state.rhoY[k][c] ) );
			if( rho > 1e-6 ) {
				yFuelField[c] = static_cast<float>( std::max( 0.0, static_cast<double>( m_state.rhoY[PremixedStateIndex::kFuel][c] ) ) / rho );
				yO2Field[c]   = static_cast<float>( std::max( 0.0, static_cast<double>( m_state.rhoY[PremixedStateIndex::kO2][c] ) ) / rho );
			}
		}

		// 4. Fixed-substep stiff chemistry + optically thin HITEMP radiation + dilatation target S_div
		std::vector<float> cellRho( n, static_cast<float>( rhoAmb ) );
		std::vector<float> cellDivTarget( n, 0.0f );
		std::vector<float> cellMu( n, 1.8e-5f );

		double totalFuelConsumedKgPerS = 0.0;
		double totalHrrW = 0.0;
		const double lhvJPerKg = FuelLowerHeatingValueJPerKg( m_cfg.fuel );
		const double wFuel = PremixedChemistryRecords::MolecularWeightKgPerKmol(
			PremixedChemistryRecords::SpeciesForSlot( m_cfg.fuel, PremixedStateIndex::kFuel ) );
		constexpr double kGRef4 = 1e-32; // g_ref = 1e-8 m^-1 => g_ref^4 = 1e-32 > FLT_MIN

		for( uint32_t k = 0u; k < nz; ++k ) {
			const uint32_t km = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) - 1, nz, perZ ) );
			const uint32_t kp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + 1, nz, perZ ) );
			for( uint32_t j = 0u; j < ny; ++j ) {
				const uint32_t jm = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) - 1, ny, perY ) );
				const uint32_t jp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + 1, ny, perY ) );
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = m_grid.CellIdx( i, j, k );
					if( m_grid.alpha[c] <= 0.0f ) {
						m_state.omega1[c] = 0.0f;
						continue;
					}
					const uint32_t im = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) - 1, nx, perX ) );
					const uint32_t ip = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + 1, nx, perX ) );

					// Gradient-weighted Takeno premixed weight w_premixed
					const double gxF = ( yFuelField[m_grid.CellIdx( ip, j, k )] - yFuelField[m_grid.CellIdx( im, j, k )] ) * ( 0.5 * invDx );
					const double gyF = ( yFuelField[m_grid.CellIdx( i, jp, k )] - yFuelField[m_grid.CellIdx( i, jm, k )] ) * ( 0.5 * invDx );
					const double gzF = ( yFuelField[m_grid.CellIdx( i, j, kp )] - yFuelField[m_grid.CellIdx( i, j, km )] ) * ( 0.5 * invDx );
					const double gxO = ( yO2Field[m_grid.CellIdx( ip, j, k )] - yO2Field[m_grid.CellIdx( im, j, k )] ) * ( 0.5 * invDx );
					const double gyO = ( yO2Field[m_grid.CellIdx( i, jp, k )] - yO2Field[m_grid.CellIdx( i, jm, k )] ) * ( 0.5 * invDx );
					const double gzO = ( yO2Field[m_grid.CellIdx( i, j, kp )] - yO2Field[m_grid.CellIdx( i, j, km )] ) * ( 0.5 * invDx );
					const double dotFO = gxF * gxO + gyF * gyO + gzF * gzO;
					const double nF2 = gxF * gxF + gyF * gyF + gzF * gzF;
					const double nO2 = gxO * gxO + gyO * gyO + gzO * gzO;
					const double wPremixed = 0.5 * ( 1.0 + dotFO / std::sqrt( nF2 * nO2 + kGRef4 ) );

					double rho = 0.0;
					for( unsigned int s = 0u; s < kS; ++s ) rho += std::max( 0.0, static_cast<double>( m_state.rhoY[s][c] ) );
					rho = std::max( 1e-6, rho );
					double Y[kS];
					for( unsigned int s = 0u; s < kS; ++s ) Y[s] = std::max( 0.0, static_cast<double>( m_state.rhoY[s][c] ) ) / rho;
					const double yFuelBefore = Y[PremixedStateIndex::kFuel];

					double hCell = static_cast<double>( m_state.H[c] ) / rho;
					double tCell = static_cast<double>( m_state.T[c] );
					PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( m_cfg.fuel, Y, hCell, tCell, tCell );

					// Optically thin 2-T HITEMP radiation
					if( m_cfg.enableRadiation && tCell > m_cfg.ambientTempK ) {
						const double qRad = PremixedChemistry::EvaluateOpticallyThinGasRadiationWPerM3(
							m_cfg.fuel, Y, tCell, m_cfg.ambientTempK, m_cfg.pressurePa );
						const double hNew = static_cast<double>( m_state.H[c] ) - dtS * qRad;
						m_state.H[c] = static_cast<float>( hNew );
						hCell = hNew / rho;
						PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( m_cfg.fuel, Y, hCell, tCell, tCell );
					}

					// Advance 4-step chemistry at constant (h, p0) divided by local F(x)
					const double fLoc = std::max( 1.0, static_cast<double>( m_state.F[c] ) );
					double yBeforeSens[kS];
					for( unsigned int s = 0u; s < kS; ++s ) yBeforeSens[s] = Y[s];
					PremixedChemistry::AdvanceCellChemistryConstantHP(
						m_cfg.kinetics, Y, tCell, hCell, m_cfg.pressurePa,
						dtS, m_cfg.chemSubsteps, wPremixed, fLoc, useFP32Reg );

					// Record primary fuel consumption rate omega1 [kmol/(m^3*s)] and HRR
					const double dFuelKgM3 = std::max( 0.0, ( yFuelBefore - Y[PremixedStateIndex::kFuel] ) * rho );
					const double omega1Cell = ( dFuelKgM3 / wFuel ) / dtS;
					m_state.omega1[c] = static_cast<float>( omega1Cell );
					const double cellVol = static_cast<double>( m_grid.alpha[c] ) * dx3;
					totalFuelConsumedKgPerS += ( dFuelKgM3 / dtS ) * cellVol;

					// Chemical HRR from formation enthalpy change at 300 K
					double dhForm = 0.0;
					for( unsigned int s = 0u; s < kS; ++s ) {
						const double hf = PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg(
							PremixedChemistryRecords::SpeciesForSlot( m_cfg.fuel, s ), 300.0 );
						dhForm -= ( Y[s] - yBeforeSens[s] ) * hf;
					}
					totalHrrW += std::max( 0.0, ( rho * dhForm / dtS ) ) * cellVol;
					(void)lhvJPerKg;

					for( unsigned int s = 0u; s < kS; ++s ) {
						m_state.rhoY[s][c] = static_cast<float>( rho * Y[s] );
					}
					m_state.T[c] = static_cast<float>( tCell );

					// Low-Mach dilatation + Day & Bell volume-discrepancy relaxation
					const double rhoEos = PremixedChemistryRecords::IdealGasDensityKgPerM3( m_cfg.fuel, Y, tCell, m_cfg.pressurePa );
					cellRho[c] = static_cast<float>( rhoEos );
					cellDivTarget[c] = static_cast<float>( ( rho / std::max( 1e-6, rhoEos ) - 1.0 ) / dtS );

					double mu = 0.0, cond = 0.0, diff[kS];
					PremixedChemistryRecords::MixtureTransport( m_cfg.fuel, Y, tCell, m_cfg.pressurePa, mu, cond, diff );
					cellMu[c] = static_cast<float>( mu );
				}
			}
		}

		// 5. Optional Vreman SGS eddy viscosity mu_sgs
		if( m_cfg.enableVremanSGS ) {
			const double cVreman = 2.5 * m_cfg.vremanCoeff * m_cfg.vremanCoeff;
			const double dx2 = dx * dx;
			for( uint32_t k = 0u; k < nz; ++k ) {
				const uint32_t km = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) - 1, nz, perZ ) );
				const uint32_t kp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + 1, nz, perZ ) );
				for( uint32_t j = 0u; j < ny; ++j ) {
					const uint32_t jm = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) - 1, ny, perY ) );
					const uint32_t jp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + 1, ny, perY ) );
					for( uint32_t i = 0u; i < nx; ++i ) {
						const size_t c = m_grid.CellIdx( i, j, k );
						if( m_grid.alpha[c] <= 0.0f ) continue;
						const uint32_t im = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) - 1, nx, perX ) );
						const uint32_t ip = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + 1, nx, perX ) );

						auto uCell = [&]( uint32_t ci, uint32_t cj, uint32_t ck, double& ux, double& uy, double& uz ) {
							ux = 0.5 * ( m_state.uX[m_grid.FaceXIdx( ci, cj, ck )] + m_state.uX[m_grid.FaceXIdx( ci + 1u, cj, ck )] );
							uy = 0.5 * ( m_state.uY[m_grid.FaceYIdx( ci, cj, ck )] + m_state.uY[m_grid.FaceYIdx( ci, cj + 1u, ck )] );
							uz = 0.5 * ( m_state.uZ[m_grid.FaceZIdx( ci, cj, ck )] + m_state.uZ[m_grid.FaceZIdx( ci, cj, ck + 1u )] );
						};
						double uXm, vXm, wXm, uXp, vXp, wXp;
						double uYm, vYm, wYm, uYp, vYp, wYp;
						double uZm, vZm, wZm, uZp, vZp, wZp;
						uCell( im, j, k, uXm, vXm, wXm ); uCell( ip, j, k, uXp, vXp, wXp );
						uCell( i, jm, k, uYm, vYm, wYm ); uCell( i, jp, k, uYp, vYp, wYp );
						uCell( i, j, km, uZm, vZm, wZm ); uCell( i, j, kp, uZp, vZp, wZp );

						double a[3][3] = {
							{ ( uXp - uXm ) * 0.5 * invDx, ( vXp - vXm ) * 0.5 * invDx, ( wXp - wXm ) * 0.5 * invDx },
							{ ( uYp - uYm ) * 0.5 * invDx, ( vYp - vYm ) * 0.5 * invDx, ( wYp - wYm ) * 0.5 * invDx },
							{ ( uZp - uZm ) * 0.5 * invDx, ( vZp - vZm ) * 0.5 * invDx, ( wZp - wZm ) * 0.5 * invDx }
						};
						double alpha2 = 0.0;
						double beta[3][3] = { { 0.0 } };
						for( int pIdx = 0; pIdx < 3; ++pIdx ) {
							for( int qIdx = 0; qIdx < 3; ++qIdx ) {
								alpha2 += a[pIdx][qIdx] * a[pIdx][qIdx];
								double bSum = 0.0;
								for( int mIdx = 0; mIdx < 3; ++mIdx ) bSum += dx2 * a[mIdx][pIdx] * a[mIdx][qIdx];
								beta[pIdx][qIdx] = bSum;
							}
						}
						if( alpha2 > 1e-16 ) {
							const double B =
								beta[0][0] * beta[1][1] - beta[0][1] * beta[0][1] +
								beta[0][0] * beta[2][2] - beta[0][2] * beta[0][2] +
								beta[1][1] * beta[2][2] - beta[1][2] * beta[1][2];
							if( B > 0.0 ) {
								const double nuSgs = cVreman * std::sqrt( B / alpha2 );
								cellMu[c] = static_cast<float>( static_cast<double>( cellMu[c] ) + static_cast<double>( cellRho[c] ) * nuSgs );
							}
						}
					}
				}
			}
		}

		// 6. Staggered MAC momentum predictor: advection + viscosity + buoyancy + cut-wall no-slip shear
		std::vector<float> uXStar = m_state.uX;
		std::vector<float> uYStar = m_state.uY;
		std::vector<float> uZStar = m_state.uZ;

		// X-momentum predictor
		for( uint32_t k = 0u; k < nz; ++k ) {
			const uint32_t km = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) - 1, nz, perZ ) );
			const uint32_t kp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + 1, nz, perZ ) );
			for( uint32_t j = 0u; j < ny; ++j ) {
				const uint32_t jm = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) - 1, ny, perY ) );
				const uint32_t jp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + 1, ny, perY ) );
				for( uint32_t i = 0u; i <= nx; ++i ) {
					const size_t fi = m_grid.FaceXIdx( i, j, k );
					if( m_grid.inflowMaskX[fi] || m_grid.thetaX[fi] <= 0.0f ) continue;
					if( ( i == 0u || i == nx ) && !perX ) {
						const double uC = static_cast<double>( m_state.uX[fi] );
						if( i == 0u && m_grid.bcXMin == PremixedBoundaryKind::OpenOutflow ) {
							if( uC > 0.0 ) {
								// Inward flow from stagnant ambient: Bernoulli total-pressure head loss du/dt = -u*|u|/dx
								uXStar[fi] = static_cast<float>( uC / ( 1.0 + dtS * uC * invDx ) );
							} else if( uC < 0.0 ) {
								const double uR = static_cast<double>( m_state.uX[m_grid.FaceXIdx( 1u, j, k )] );
								uXStar[fi] = static_cast<float>( uC - dtS * uC * ( uR - uC ) * invDx );
							}
						} else if( i == nx && m_grid.bcXMax == PremixedBoundaryKind::OpenOutflow ) {
							if( uC < 0.0 ) {
								uXStar[fi] = static_cast<float>( uC / ( 1.0 + dtS * ( -uC ) * invDx ) );
							} else if( uC > 0.0 ) {
								const double uL = static_cast<double>( m_state.uX[m_grid.FaceXIdx( nx - 1u, j, k )] );
								uXStar[fi] = static_cast<float>( uC - dtS * uC * ( uC - uL ) * invDx );
							}
						}
						continue;
					}

					const uint32_t cLi = ( i == 0u ) ? ( nx - 1u ) : ( i - 1u );
					const uint32_t cRi = ( i == nx ) ? 0u : i;
					const size_t cL = m_grid.CellIdx( cLi, j, k );
					const size_t cR = m_grid.CellIdx( cRi, j, k );
					const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
					const double muF  = 0.5 * ( static_cast<double>( cellMu[cL] )  + static_cast<double>( cellMu[cR] ) );

					const double uC = static_cast<double>( m_state.uX[fi] );
					const uint32_t iM = ( i > 0u ) ? ( i - 1u ) : ( nx - 1u );
					const uint32_t iP = ( i < nx ) ? ( i + 1u ) : 1u;
					auto sampleUX = [&]( uint32_t ii, uint32_t jj, uint32_t kk ) {
						const size_t nf = m_grid.FaceXIdx( ii, jj, kk );
						return ( m_grid.thetaX[nf] > 0.0f ) ? static_cast<double>( m_state.uX[nf] ) : uC;
					};
					const double uL = sampleUX( iM, j, k );
					const double uR = sampleUX( iP, j, k );
					const double uD = sampleUX( i, jm, k );
					const double uU = sampleUX( i, jp, k );
					const double uB = sampleUX( i, j, km );
					const double uT = sampleUX( i, j, kp );

					const double vAtX = 0.25 * (
						m_state.uY[m_grid.FaceYIdx( cLi, j, k )] + m_state.uY[m_grid.FaceYIdx( cLi, j + 1u, k )] +
						m_state.uY[m_grid.FaceYIdx( cRi, j, k )] + m_state.uY[m_grid.FaceYIdx( cRi, j + 1u, k )] );
					const double wAtX = 0.25 * (
						m_state.uZ[m_grid.FaceZIdx( cLi, j, k )] + m_state.uZ[m_grid.FaceZIdx( cLi, j, k + 1u )] +
						m_state.uZ[m_grid.FaceZIdx( cRi, j, k )] + m_state.uZ[m_grid.FaceZIdx( cRi, j, k + 1u )] );

					const double advX = ( uC >= 0.0 ) ? uC * ( uC - uL ) * invDx : uC * ( uR - uC ) * invDx;
					const double advY = ( vAtX >= 0.0 ) ? vAtX * ( uC - uD ) * invDx : vAtX * ( uU - uC ) * invDx;
					const double advZ = ( wAtX >= 0.0 ) ? wAtX * ( uC - uB ) * invDx : wAtX * ( uT - uC ) * invDx;
					const double nuF  = muF / std::max( 1e-4, rhoF );
					const double lapOff = ( uL + uR + uD + uU + uB + uT ) * ( invDx * invDx );
					const double buoy = ( ( rhoF - rhoAmb ) / std::max( 1e-4, rhoF ) ) * m_cfg.gravityX;

					// Cut-wall no-slip tangential shear + unconditionally stable point-implicit viscous diagonal
					double wallDampRate = 0.0;
					const double wArea = 0.5 * ( static_cast<double>( m_grid.wallArea[cL] ) + static_cast<double>( m_grid.wallArea[cR] ) );
					if( wArea > 0.0 ) {
						const double dP = std::max( 0.25 * dx, 0.5 * ( static_cast<double>( m_grid.wallDist[cL] ) + static_cast<double>( m_grid.wallDist[cR] ) ) );
						const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ),
							0.5 * ( static_cast<double>( m_grid.alpha[cL] ) + static_cast<double>( m_grid.alpha[cR] ) ) );
						wallDampRate = ( muF * wArea ) / ( std::max( 1e-4, rhoF ) * effA * dx3 * dP );
					}

					const double uNew = ( uC + dtS * ( -( advX + advY + advZ ) + nuF * lapOff + buoy ) )
						/ ( 1.0 + dtS * ( 6.0 * nuF * ( invDx * invDx ) + wallDampRate ) );
					uXStar[fi] = static_cast<float>( uNew );
				}
			}
		}

		// Y-momentum predictor
		for( uint32_t k = 0u; k < nz; ++k ) {
			const uint32_t km = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) - 1, nz, perZ ) );
			const uint32_t kp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( k ) + 1, nz, perZ ) );
			for( uint32_t j = 0u; j <= ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceYIdx( i, j, k );
					if( m_grid.inflowMaskY[fi] || m_grid.thetaY[fi] <= 0.0f ) continue;
					if( ( j == 0u || j == ny ) && !perY ) {
						const double vC = static_cast<double>( m_state.uY[fi] );
						if( j == 0u && m_grid.bcYMin == PremixedBoundaryKind::OpenOutflow ) {
							if( vC > 0.0 ) {
								uYStar[fi] = static_cast<float>( vC / ( 1.0 + dtS * vC * invDx ) );
							} else if( vC < 0.0 ) {
								const double vU = static_cast<double>( m_state.uY[m_grid.FaceYIdx( i, 1u, k )] );
								uYStar[fi] = static_cast<float>( vC - dtS * vC * ( vU - vC ) * invDx );
							}
						} else if( j == ny && m_grid.bcYMax == PremixedBoundaryKind::OpenOutflow ) {
							if( vC < 0.0 ) {
								uYStar[fi] = static_cast<float>( vC / ( 1.0 + dtS * ( -vC ) * invDx ) );
							} else if( vC > 0.0 ) {
								const double vD = static_cast<double>( m_state.uY[m_grid.FaceYIdx( i, ny - 1u, k )] );
								uYStar[fi] = static_cast<float>( vC - dtS * vC * ( vC - vD ) * invDx );
							}
						}
						continue;
					}

					const uint32_t im = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) - 1, nx, perX ) );
					const uint32_t ip = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + 1, nx, perX ) );
					const uint32_t cLj = ( j == 0u ) ? ( ny - 1u ) : ( j - 1u );
					const uint32_t cRj = ( j == ny ) ? 0u : j;
					const size_t cL = m_grid.CellIdx( i, cLj, k );
					const size_t cR = m_grid.CellIdx( i, cRj, k );
					const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
					const double muF  = 0.5 * ( static_cast<double>( cellMu[cL] )  + static_cast<double>( cellMu[cR] ) );

					const double vC = static_cast<double>( m_state.uY[fi] );
					const uint32_t jM = ( j > 0u ) ? ( j - 1u ) : ( ny - 1u );
					const uint32_t jP = ( j < ny ) ? ( j + 1u ) : 1u;
					auto sampleUY = [&]( uint32_t ii, uint32_t jj, uint32_t kk ) {
						const size_t nf = m_grid.FaceYIdx( ii, jj, kk );
						return ( m_grid.thetaY[nf] > 0.0f ) ? static_cast<double>( m_state.uY[nf] ) : vC;
					};
					const double vL = sampleUY( im, j, k );
					const double vR = sampleUY( ip, j, k );
					const double vD = sampleUY( i, jM, k );
					const double vU = sampleUY( i, jP, k );
					const double vB = sampleUY( i, j, km );
					const double vT = sampleUY( i, j, kp );

					const double uAtY = 0.25 * (
						m_state.uX[m_grid.FaceXIdx( i, cLj, k )] + m_state.uX[m_grid.FaceXIdx( i + 1u, cLj, k )] +
						m_state.uX[m_grid.FaceXIdx( i, cRj, k )] + m_state.uX[m_grid.FaceXIdx( i + 1u, cRj, k )] );
					const double wAtY = 0.25 * (
						m_state.uZ[m_grid.FaceZIdx( i, cLj, k )] + m_state.uZ[m_grid.FaceZIdx( i, cLj, k + 1u )] +
						m_state.uZ[m_grid.FaceZIdx( i, cRj, k )] + m_state.uZ[m_grid.FaceZIdx( i, cRj, k + 1u )] );

					const double advX = ( uAtY >= 0.0 ) ? uAtY * ( vC - vL ) * invDx : uAtY * ( vR - vC ) * invDx;
					const double advY = ( vC >= 0.0 ) ? vC * ( vC - vD ) * invDx : vC * ( vU - vC ) * invDx;
					const double advZ = ( wAtY >= 0.0 ) ? wAtY * ( vC - vB ) * invDx : wAtY * ( vT - vC ) * invDx;
					const double nuF  = muF / std::max( 1e-4, rhoF );
					const double lapOff = ( vL + vR + vD + vU + vB + vT ) * ( invDx * invDx );
					const double buoy = ( ( rhoF - rhoAmb ) / std::max( 1e-4, rhoF ) ) * m_cfg.gravityY;

					double wallDampRate = 0.0;
					const double wArea = 0.5 * ( static_cast<double>( m_grid.wallArea[cL] ) + static_cast<double>( m_grid.wallArea[cR] ) );
					if( wArea > 0.0 ) {
						const double dP = std::max( 0.25 * dx, 0.5 * ( static_cast<double>( m_grid.wallDist[cL] ) + static_cast<double>( m_grid.wallDist[cR] ) ) );
						const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ),
							0.5 * ( static_cast<double>( m_grid.alpha[cL] ) + static_cast<double>( m_grid.alpha[cR] ) ) );
						wallDampRate = ( muF * wArea ) / ( std::max( 1e-4, rhoF ) * effA * dx3 * dP );
					}

					const double vNew = ( vC + dtS * ( -( advX + advY + advZ ) + nuF * lapOff + buoy ) )
						/ ( 1.0 + dtS * ( 6.0 * nuF * ( invDx * invDx ) + wallDampRate ) );
					uYStar[fi] = static_cast<float>( vNew );
				}
			}
		}

		// Z-momentum predictor
		for( uint32_t k = 0u; k <= nz; ++k ) {
			for( uint32_t j = 0u; j < ny; ++j ) {
				const uint32_t jm = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) - 1, ny, perY ) );
				const uint32_t jp = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( j ) + 1, ny, perY ) );
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t fi = m_grid.FaceZIdx( i, j, k );
					if( m_grid.inflowMaskZ[fi] || m_grid.thetaZ[fi] <= 0.0f ) continue;
					if( ( k == 0u || k == nz ) && !perZ ) {
						const double wC = static_cast<double>( m_state.uZ[fi] );
						if( k == 0u && m_grid.bcZMin == PremixedBoundaryKind::OpenOutflow ) {
							if( wC > 0.0 ) {
								uZStar[fi] = static_cast<float>( wC / ( 1.0 + dtS * wC * invDx ) );
							} else if( wC < 0.0 ) {
								const double wT = static_cast<double>( m_state.uZ[m_grid.FaceZIdx( i, j, 1u )] );
								uZStar[fi] = static_cast<float>( wC - dtS * wC * ( wT - wC ) * invDx );
							}
						} else if( k == nz && m_grid.bcZMax == PremixedBoundaryKind::OpenOutflow ) {
							if( wC < 0.0 ) {
								uZStar[fi] = static_cast<float>( wC / ( 1.0 + dtS * ( -wC ) * invDx ) );
							} else if( wC > 0.0 ) {
								const double wB = static_cast<double>( m_state.uZ[m_grid.FaceZIdx( i, j, nz - 1u )] );
								uZStar[fi] = static_cast<float>( wC - dtS * wC * ( wC - wB ) * invDx );
							}
						}
						continue;
					}

					const uint32_t im = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) - 1, nx, perX ) );
					const uint32_t ip = static_cast<uint32_t>( WrapOrClamp( static_cast<int>( i ) + 1, nx, perX ) );
					const uint32_t cLk = ( k == 0u ) ? ( nz - 1u ) : ( k - 1u );
					const uint32_t cRk = ( k == nz ) ? 0u : k;
					const size_t cL = m_grid.CellIdx( i, j, cLk );
					const size_t cR = m_grid.CellIdx( i, j, cRk );
					const double rhoF = 0.5 * ( static_cast<double>( cellRho[cL] ) + static_cast<double>( cellRho[cR] ) );
					const double muF  = 0.5 * ( static_cast<double>( cellMu[cL] )  + static_cast<double>( cellMu[cR] ) );

					const double wC = static_cast<double>( m_state.uZ[fi] );
					const uint32_t kM = ( k > 0u ) ? ( k - 1u ) : ( nz - 1u );
					const uint32_t kP = ( k < nz ) ? ( k + 1u ) : 1u;
					auto sampleUZ = [&]( uint32_t ii, uint32_t jj, uint32_t kk ) {
						const size_t nf = m_grid.FaceZIdx( ii, jj, kk );
						return ( m_grid.thetaZ[nf] > 0.0f ) ? static_cast<double>( m_state.uZ[nf] ) : wC;
					};
					const double wL = sampleUZ( im, j, k );
					const double wR = sampleUZ( ip, j, k );
					const double wD = sampleUZ( i, jm, k );
					const double wU = sampleUZ( i, jp, k );
					const double wB = sampleUZ( i, j, kM );
					const double wT = sampleUZ( i, j, kP );

					const double uAtZ = 0.25 * (
						m_state.uX[m_grid.FaceXIdx( i, j, cLk )] + m_state.uX[m_grid.FaceXIdx( i + 1u, j, cLk )] +
						m_state.uX[m_grid.FaceXIdx( i, j, cRk )] + m_state.uX[m_grid.FaceXIdx( i + 1u, j, cRk )] );
					const double vAtZ = 0.25 * (
						m_state.uY[m_grid.FaceYIdx( i, j, cLk )] + m_state.uY[m_grid.FaceYIdx( i, j + 1u, cLk )] +
						m_state.uY[m_grid.FaceYIdx( i, j, cRk )] + m_state.uY[m_grid.FaceYIdx( i, j + 1u, cRk )] );

					const double advX = ( uAtZ >= 0.0 ) ? uAtZ * ( wC - wL ) * invDx : uAtZ * ( wR - wC ) * invDx;
					const double advY = ( vAtZ >= 0.0 ) ? vAtZ * ( wC - wD ) * invDx : vAtZ * ( wU - wC ) * invDx;
					const double advZ = ( wC >= 0.0 ) ? wC * ( wC - wB ) * invDx : wC * ( wT - wC ) * invDx;
					const double nuF  = muF / std::max( 1e-4, rhoF );
					const double lapOff = ( wL + wR + wD + wU + wB + wT ) * ( invDx * invDx );
					const double buoy = ( ( rhoF - rhoAmb ) / std::max( 1e-4, rhoF ) ) * m_cfg.gravityZ;

					double wallDampRate = 0.0;
					const double wArea = 0.5 * ( static_cast<double>( m_grid.wallArea[cL] ) + static_cast<double>( m_grid.wallArea[cR] ) );
					if( wArea > 0.0 ) {
						const double dP = std::max( 0.25 * dx, 0.5 * ( static_cast<double>( m_grid.wallDist[cL] ) + static_cast<double>( m_grid.wallDist[cR] ) ) );
						const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ),
							0.5 * ( static_cast<double>( m_grid.alpha[cL] ) + static_cast<double>( m_grid.alpha[cR] ) ) );
						wallDampRate = ( muF * wArea ) / ( std::max( 1e-4, rhoF ) * effA * dx3 * dP );
					}

					const double wNew = ( wC + dtS * ( -( advX + advY + advZ ) + nuF * lapOff + buoy ) )
						/ ( 1.0 + dtS * ( 6.0 * nuF * ( invDx * invDx ) + wallDampRate ) );
					uZStar[fi] = static_cast<float>( wNew );
				}
			}
		}

		// Re-stamp prescribed inflow velocities before projection
		for( const PremixedInflowFace& f : m_grid.inflowFaces ) {
			if( f.axis == 0u )      uXStar[m_grid.FaceXIdx( f.i, f.j, f.k )] = f.velocityMPerS;
			else if( f.axis == 1u ) uYStar[m_grid.FaceYIdx( f.i, f.j, f.k )] = f.velocityMPerS;
			else if( f.axis == 2u ) uZStar[m_grid.FaceZIdx( f.i, f.j, f.k )] = f.velocityMPerS;
		}

		// 7. Topology-Aware Cut-Cell MGCG Pressure Projection
		PremixedProjectionSolver::Options pOpts;
		pOpts.useFP64 = m_cfg.cpuUseFP64;
		pOpts.maxIterations = m_cfg.mgMaxIterations;
		pOpts.maxMgLevels = m_cfg.mgMaxLevels;
		pOpts.relTolerance = m_cfg.mgRelTol;
		const PremixedProjectionResult projRes = PremixedProjectionSolver::ProjectVelocity(
			m_grid, cellRho.data(), cellDivTarget.data(), dtS,
			uXStar.data(), uYStar.data(), uZStar.data(), m_state.p.data(), pOpts );

		m_state.uX.swap( uXStar );
		m_state.uY.swap( uYStar );
		m_state.uZ.swap( uZStar );

		// 8. Conservative 2nd-order MUSCL advection of rhoY[0..6] and H
		auto advectField = [&]( const std::vector<float>& inArr, double inletVal, double ambVal, std::vector<float>& outArr ) {
			outArr = inArr;
			const double dtInvDx = dtS * invDx;

			// X fluxes
			for( uint32_t k = 0u; k < nz; ++k ) {
				for( uint32_t j = 0u; j < ny; ++j ) {
					for( uint32_t i = 0u; i <= nx; ++i ) {
						const size_t fi = m_grid.FaceXIdx( i, j, k );
						const double th = static_cast<double>( m_grid.thetaX[fi] );
						if( th <= 0.0 ) continue;
						const double uf = static_cast<double>( m_state.uX[fi] );
						if( uf == 0.0 ) continue;

						double qFace = 0.0;
						if( m_grid.inflowMaskX[fi] ) {
							qFace = inletVal;
						} else if( i == 0u ) {
							if( perX ) {
								const double qL = inArr[m_grid.CellIdx( nx - 1u, j, k )];
								const double qR = inArr[m_grid.CellIdx( 0u, j, k )];
								qFace = ( uf >= 0.0 ) ? qL : qR;
							} else {
								qFace = ( uf >= 0.0 ) ? ambVal : static_cast<double>( inArr[m_grid.CellIdx( 0u, j, k )] );
							}
						} else if( i == nx ) {
							if( perX ) continue; // handled at i == 0
							qFace = ( uf >= 0.0 ) ? static_cast<double>( inArr[m_grid.CellIdx( nx - 1u, j, k )] ) : ambVal;
						} else {
							const double qL = static_cast<double>( inArr[m_grid.CellIdx( i - 1u, j, k )] );
							const double qR = static_cast<double>( inArr[m_grid.CellIdx( i, j, k )] );
							if( uf >= 0.0 ) {
								const double qLL = ( i >= 2u && m_grid.alpha[m_grid.CellIdx( i - 2u, j, k )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i - 2u, j, k )] ) : qL;
								qFace = qL + 0.5 * McLimiter( qL - qLL, qR - qL );
							} else {
								const double qRR = ( i + 1u < nx && m_grid.alpha[m_grid.CellIdx( i + 1u, j, k )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i + 1u, j, k )] ) : qR;
								qFace = qR - 0.5 * McLimiter( qR - qL, qRR - qR );
							}
						}

						const double flux = th * uf * qFace * dtInvDx;
						if( i > 0u ) {
							const size_t cL = m_grid.CellIdx( i - 1u, j, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						} else if( perX ) {
							const size_t cL = m_grid.CellIdx( nx - 1u, j, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						}
						if( i < nx ) {
							const size_t cR = m_grid.CellIdx( i, j, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cR] ) );
							if( m_grid.alpha[cR] > 0.0f ) outArr[cR] = static_cast<float>( static_cast<double>( outArr[cR] ) + flux / effA );
						}
					}
				}
			}

			// Y fluxes
			for( uint32_t k = 0u; k < nz; ++k ) {
				for( uint32_t j = 0u; j <= ny; ++j ) {
					for( uint32_t i = 0u; i < nx; ++i ) {
						const size_t fi = m_grid.FaceYIdx( i, j, k );
						const double th = static_cast<double>( m_grid.thetaY[fi] );
						if( th <= 0.0 ) continue;
						const double vf = static_cast<double>( m_state.uY[fi] );
						if( vf == 0.0 ) continue;

						double qFace = 0.0;
						if( m_grid.inflowMaskY[fi] ) {
							qFace = inletVal;
						} else if( j == 0u ) {
							if( perY ) {
								const double qL = inArr[m_grid.CellIdx( i, ny - 1u, k )];
								const double qR = inArr[m_grid.CellIdx( i, 0u, k )];
								qFace = ( vf >= 0.0 ) ? qL : qR;
							} else {
								qFace = ( vf >= 0.0 ) ? ambVal : static_cast<double>( inArr[m_grid.CellIdx( i, 0u, k )] );
							}
						} else if( j == ny ) {
							if( perY ) continue;
							qFace = ( vf >= 0.0 ) ? static_cast<double>( inArr[m_grid.CellIdx( i, ny - 1u, k )] ) : ambVal;
						} else {
							const double qL = static_cast<double>( inArr[m_grid.CellIdx( i, j - 1u, k )] );
							const double qR = static_cast<double>( inArr[m_grid.CellIdx( i, j, k )] );
							if( vf >= 0.0 ) {
								const double qLL = ( j >= 2u && m_grid.alpha[m_grid.CellIdx( i, j - 2u, k )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i, j - 2u, k )] ) : qL;
								qFace = qL + 0.5 * McLimiter( qL - qLL, qR - qL );
							} else {
								const double qRR = ( j + 1u < ny && m_grid.alpha[m_grid.CellIdx( i, j + 1u, k )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i, j + 1u, k )] ) : qR;
								qFace = qR - 0.5 * McLimiter( qR - qL, qRR - qR );
							}
						}

						const double flux = th * vf * qFace * dtInvDx;
						if( j > 0u ) {
							const size_t cL = m_grid.CellIdx( i, j - 1u, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						} else if( perY ) {
							const size_t cL = m_grid.CellIdx( i, ny - 1u, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						}
						if( j < ny ) {
							const size_t cR = m_grid.CellIdx( i, j, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cR] ) );
							if( m_grid.alpha[cR] > 0.0f ) outArr[cR] = static_cast<float>( static_cast<double>( outArr[cR] ) + flux / effA );
						}
					}
				}
			}

			// Z fluxes
			for( uint32_t k = 0u; k <= nz; ++k ) {
				for( uint32_t j = 0u; j < ny; ++j ) {
					for( uint32_t i = 0u; i < nx; ++i ) {
						const size_t fi = m_grid.FaceZIdx( i, j, k );
						const double th = static_cast<double>( m_grid.thetaZ[fi] );
						if( th <= 0.0 ) continue;
						const double wf = static_cast<double>( m_state.uZ[fi] );
						if( wf == 0.0 ) continue;

						double qFace = 0.0;
						if( m_grid.inflowMaskZ[fi] ) {
							qFace = inletVal;
						} else if( k == 0u ) {
							if( perZ ) {
								const double qL = inArr[m_grid.CellIdx( i, j, nz - 1u )];
								const double qR = inArr[m_grid.CellIdx( i, j, 0u )];
								qFace = ( wf >= 0.0 ) ? qL : qR;
							} else {
								qFace = ( wf >= 0.0 ) ? ambVal : static_cast<double>( inArr[m_grid.CellIdx( i, j, 0u )] );
							}
						} else if( k == nz ) {
							if( perZ ) continue;
							qFace = ( wf >= 0.0 ) ? static_cast<double>( inArr[m_grid.CellIdx( i, j, nz - 1u )] ) : ambVal;
						} else {
							const double qL = static_cast<double>( inArr[m_grid.CellIdx( i, j, k - 1u )] );
							const double qR = static_cast<double>( inArr[m_grid.CellIdx( i, j, k )] );
							if( wf >= 0.0 ) {
								const double qLL = ( k >= 2u && m_grid.alpha[m_grid.CellIdx( i, j, k - 2u )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i, j, k - 2u )] ) : qL;
								qFace = qL + 0.5 * McLimiter( qL - qLL, qR - qL );
							} else {
								const double qRR = ( k + 1u < nz && m_grid.alpha[m_grid.CellIdx( i, j, k + 1u )] > 0.0f )
									? static_cast<double>( inArr[m_grid.CellIdx( i, j, k + 1u )] ) : qR;
								qFace = qR - 0.5 * McLimiter( qR - qL, qRR - qR );
							}
						}

						const double flux = th * wf * qFace * dtInvDx;
						if( k > 0u ) {
							const size_t cL = m_grid.CellIdx( i, j, k - 1u );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						} else if( perZ ) {
							const size_t cL = m_grid.CellIdx( i, j, nz - 1u );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cL] ) );
							if( m_grid.alpha[cL] > 0.0f ) outArr[cL] = static_cast<float>( static_cast<double>( outArr[cL] ) - flux / effA );
						}
						if( k < nz ) {
							const size_t cR = m_grid.CellIdx( i, j, k );
							const double effA = std::max( static_cast<double>( PremixedCutCellGrid::kSmallCellAlphaThreshold ), static_cast<double>( m_grid.alpha[cR] ) );
							if( m_grid.alpha[cR] > 0.0f ) outArr[cR] = static_cast<float>( static_cast<double>( outArr[cR] ) + flux / effA );
						}
					}
				}
			}
		};

		std::vector<float> nextRY[kS], nextH;
		for( unsigned int s = 0u; s < kS; ++s ) {
			advectField( m_state.rhoY[s], rhoInlet * yInlet[s], rhoAmb * yAmbient[s], nextRY[s] );
		}
		advectField( m_state.H, rhoInlet * hInlet, rhoAmb * hAmb, nextH );
		for( unsigned int s = 0u; s < kS; ++s ) m_state.rhoY[s].swap( nextRY[s] );
		m_state.H.swap( nextH );
		ApplySmallCellRedistributionCPU( m_state.rhoY, m_state.H );

		// Refresh cell temperature T from updated conservative (rhoY, H)
		for( size_t c = 0u; c < n; ++c ) {
			if( m_grid.alpha[c] <= 0.0f ) continue;
			double rho = 0.0;
			for( unsigned int s = 0u; s < kS; ++s ) {
				if( m_state.rhoY[s][c] < 0.0f ) m_state.rhoY[s][c] = 0.0f;
				rho += static_cast<double>( m_state.rhoY[s][c] );
			}
			if( rho > 1e-6 ) {
				double Y[kS];
				for( unsigned int s = 0u; s < kS; ++s ) Y[s] = static_cast<double>( m_state.rhoY[s][c] ) / rho;
				double tVal = static_cast<double>( m_state.T[c] );
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( m_cfg.fuel, Y, static_cast<double>( m_state.H[c] ) / rho, tVal, tVal );
				m_state.T[c] = static_cast<float>( tVal );
			}
		}

		// 9. Advance clocks and collect diagnostics + anchoring safety guards
		++m_state.stepIndex;
		m_state.simTimeS += dtS;

		outDiag = ComputeHostDiagnostics();
		outDiag.dtS = dtS;
		outDiag.totalHrrW = totalHrrW;
		outDiag.totalFuelConsumedKgPerS = totalFuelConsumedKgPerS;
		outDiag.totalWallHeatLossW = wallHeatLossW;
		outDiag.projectionIters = projRes.iterations;
		outDiag.projectionRelRes = projRes.relativeResidual;

		// Check BLOWOFF_DETECTED after ignition grace window
		if( m_state.simTimeS >= m_cfg.ignitionGraceTimeS ) {
			const bool hrrCollapsed = ( m_cfg.nominalInflowHrrW > 0.0 && totalHrrW < 0.10 * m_cfg.nominalInflowHrrW );
			const bool baseLifted = ( m_cfg.portHydraulicDiamM > 0.0 &&
				outDiag.flameBaseMinZM > m_cfg.portExitZ + 3.0 * m_cfg.portHydraulicDiamM );
			if( hrrCollapsed || baseLifted ) {
				m_state.statusFlags |= kPremixedStatusBlowoffDetected;
			}
		}
		outDiag.statusFlags = m_state.statusFlags;
	}

	PremixedStepDiagnostics PremixedBurnerEngine::ComputeHostDiagnostics() const
	{
		PremixedStepDiagnostics d;
		d.stepIndex = m_state.stepIndex;
		d.simTimeS = m_state.simTimeS;
		d.statusFlags = m_state.statusFlags;

		double uMax = 0.0;
		for( float v : m_state.uX ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
		for( float v : m_state.uY ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
		for( float v : m_state.uZ ) uMax = std::max( uMax, std::fabs( static_cast<double>( v ) ) );
		d.maxVelocityMPerS = uMax;

		double tMax = 0.0;
		double zMinFlame = std::numeric_limits<double>::infinity();
		double zMaxFlame = -std::numeric_limits<double>::infinity();
		bool anyNonFinite = false;
		bool flashback = false;

		const uint32_t nx = m_grid.nx, ny = m_grid.ny, nz = m_grid.nz;
		for( uint32_t k = 0u; k < nz; ++k ) {
			const double zc = m_grid.originZ + ( static_cast<double>( k ) + 0.5 ) * m_grid.dx;
			for( uint32_t j = 0u; j < ny; ++j ) {
				for( uint32_t i = 0u; i < nx; ++i ) {
					const size_t c = m_grid.CellIdx( i, j, k );
					if( m_grid.alpha[c] <= 0.0f ) continue;
					const double tVal = static_cast<double>( m_state.T[c] );
					const double om1  = static_cast<double>( m_state.omega1[c] );
					if( !std::isfinite( tVal ) || !std::isfinite( static_cast<double>( m_state.H[c] ) ) ) {
						anyNonFinite = true;
					}
					tMax = std::max( tMax, tVal );
					if( tVal > 1200.0 || om1 > m_cfg.flashbackOmega1Threshold ) {
						zMinFlame = std::min( zMinFlame, zc );
						zMaxFlame = std::max( zMaxFlame, zc );
					}
					if( ( m_grid.cellFlags[c] & 2u ) && om1 > m_cfg.flashbackOmega1Threshold ) {
						flashback = true;
					}
				}
			}
		}

		d.maxTempK = tMax;
		d.flameBaseMinZM = std::isfinite( zMinFlame ) ? zMinFlame : 1e9;
		d.flameTipMaxZM  = std::isfinite( zMaxFlame ) ? zMaxFlame : 0.0;
		if( anyNonFinite ) d.statusFlags |= kPremixedStatusNonFinite;
		if( flashback )    d.statusFlags |= kPremixedStatusFlashbackInlet;
		return d;
	}

	void PremixedBurnerEngine::ComputeChemiluminescenceFields(
		std::vector<float>& outChemCH,
		std::vector<float>& outChemC2,
		std::vector<float>& outChemCO2 ) const
	{
		constexpr unsigned int kS = PremixedStateIndex::kCount;
		const size_t n = m_grid.NumCells();
		outChemCH.assign( n, 0.0f );
		outChemC2.assign( n, 0.0f );
		outChemCO2.assign( n, 0.0f );

		const double lhvJPerKg = FuelLowerHeatingValueJPerKg( m_cfg.fuel );
		const double wFuel = PremixedChemistryRecords::MolecularWeightKgPerKmol(
			PremixedChemistryRecords::SpeciesForSlot( m_cfg.fuel, PremixedStateIndex::kFuel ) );
		const double wCO = PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::CO );
		const double wO2 = PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::O2 );
		const double qPerKmolFuel = lhvJPerKg * wFuel; // J / kmol fuel

		// Slack-Grillo (1985) visible [380, 600] nm broadband CO2* rate coefficient in SI:
		// Includes N_A * (h*c/lambda_vis) = 2.78e8 J/kmol_photons and partial-equilibrium
		// [O]/[O]_eq radical overshoot in the CO/H2 diffusion mantle (preview_only,
		// yielding ~4-6e-6 W/W_HRR visible CO2* continuum matching FIRE_CHEM_RECORDS_V1.md §1.7).
		constexpr double kSlackGrilloVisPrefactor = 4.5e13; // W * m^3 / kmol^2 in [380, 600] nm
		constexpr double kSlackGrilloEaJPerKmol   = 1.046e7;

		for( size_t c = 0u; c < n; ++c ) {
			if( m_grid.alpha[c] <= 0.0f ) continue;
			const double tVal = static_cast<double>( m_state.T[c] );
			if( tVal < 600.0 ) continue;

			double rho = 0.0;
			for( unsigned int s = 0u; s < kS; ++s ) rho += std::max( 0.0, static_cast<double>( m_state.rhoY[s][c] ) );
			if( rho <= 1e-6 ) continue;
			double Y[kS];
			for( unsigned int s = 0u; s < kS; ++s ) Y[s] = std::max( 0.0, static_cast<double>( m_state.rhoY[s][c] ) ) / rho;

			const double om1 = std::max( 0.0, static_cast<double>( m_state.omega1[c] ) );
			const double hrr1WPerM3 = om1 * qPerKmolFuel;
			const double phiLoc = std::max( 0.0, std::min( 3.0, PremixedChemistryRecords::LocalEquivalenceRatioFromBilger( m_cfg.fuel, Y ) ) );

			// 1. CH* (431.4 nm A-X band, anchored to 1.9e-6 W/W_HRR at phi=1)
			outChemCH[c] = static_cast<float>( m_cfg.chemScaleCH * hrr1WPerM3 );

			// 2. C2* (Swan bands 473/516.5/563.5 nm, 2-parameter preview_only scaling
			//    c_C2 * hrr1 * max(0, phi - phi_LFL)^gamma with fixed lean threshold phi_LFL = 0.50)
			const double phiExcess = std::max( 0.0, phiLoc - 0.50 );
			outChemC2[c] = ( phiExcess > 0.0 )
				? static_cast<float>( m_cfg.chemScaleC2 * hrr1WPerM3 * std::pow( phiExcess, m_cfg.chemGammaC2 ) )
				: 0.0f;

			// 3. CO2* visible [380, 600] nm continuum from [CO] * [O]_eq with [O]_eq = KcO(T) * sqrt([O2])
			const double cCO = rho * Y[PremixedStateIndex::kCO] / wCO;
			const double cO2 = rho * Y[PremixedStateIndex::kO2] / wO2;
			if( cCO > 0.0 && cO2 > 0.0 ) {
				const double cOEq = PremixedChemistryRecords::EquilibriumKcOAtom( tVal ) * std::sqrt( cO2 );
				const double kVis = kSlackGrilloVisPrefactor * std::exp( -kSlackGrilloEaJPerKmol / ( kRu * tVal ) );
				outChemCO2[c] = static_cast<float>( m_cfg.chemScaleCO2 * kVis * cCO * cOEq );
			}
		}
		(void)kAvogadro;
	}

	bool PremixedBurnerEngine::SaveCheckpoint( const std::string& path, std::string& error ) const
	{
		if( m_metalSession ) {
			std::string syncErr;
			if( !const_cast<PremixedBurnerEngine*>( this )->SyncToHost( syncErr ) ) {
				error = "PremixedBurnerEngine::SaveCheckpoint: GPU sync failed: " + syncErr;
				return false;
			}
		}
		std::ofstream os( path, std::ios::binary | std::ios::trunc );
		if( !os ) {
			error = "PremixedBurnerEngine::SaveCheckpoint: cannot open " + path;
			return false;
		}
		WritePOD( os, kCheckpointMagic );
		WritePOD( os, kCheckpointVersion );
		WritePOD( os, m_state.nx );
		WritePOD( os, m_state.ny );
		WritePOD( os, m_state.nz );
		WritePOD( os, m_state.stepIndex );
		WritePOD( os, m_state.simTimeS );
		WritePOD( os, m_state.statusFlags );

		auto writeVec = [&]( const std::vector<float>& v ) {
			const uint64_t sz = static_cast<uint64_t>( v.size() );
			WritePOD( os, sz );
			if( sz > 0u ) os.write( reinterpret_cast<const char*>( v.data() ), static_cast<std::streamsize>( sz * sizeof( float ) ) );
		};
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) writeVec( m_state.rhoY[k] );
		writeVec( m_state.H );
		writeVec( m_state.T );
		writeVec( m_state.F );
		writeVec( m_state.omega1 );
		writeVec( m_state.p );
		writeVec( m_state.uX );
		writeVec( m_state.uY );
		writeVec( m_state.uZ );
		if( !os ) {
			error = "PremixedBurnerEngine::SaveCheckpoint: write failed";
			return false;
		}
		return true;
	}

	bool PremixedBurnerEngine::LoadCheckpoint( const std::string& path, std::string& error )
	{
		std::ifstream is( path, std::ios::binary );
		if( !is ) {
			error = "PremixedBurnerEngine::LoadCheckpoint: cannot open " + path;
			return false;
		}
		uint32_t magic = 0u, ver = 0u;
		uint32_t nx = 0u, ny = 0u, nz = 0u;
		if( !ReadPOD( is, magic ) || !ReadPOD( is, ver ) || magic != kCheckpointMagic || ver != kCheckpointVersion ) {
			error = "PremixedBurnerEngine::LoadCheckpoint: invalid magic or version";
			return false;
		}
		if( !ReadPOD( is, nx ) || !ReadPOD( is, ny ) || !ReadPOD( is, nz ) ||
			nx != m_grid.nx || ny != m_grid.ny || nz != m_grid.nz ) {
			error = "PremixedBurnerEngine::LoadCheckpoint: grid dimension mismatch";
			return false;
		}
		if( !ReadPOD( is, m_state.stepIndex ) || !ReadPOD( is, m_state.simTimeS ) || !ReadPOD( is, m_state.statusFlags ) ) {
			error = "PremixedBurnerEngine::LoadCheckpoint: header truncated";
			return false;
		}

		auto readVec = [&]( std::vector<float>& v, size_t expected ) -> bool {
			uint64_t sz = 0u;
			if( !ReadPOD( is, sz ) || sz != expected ) return false;
			v.resize( expected );
			if( expected > 0u ) {
				is.read( reinterpret_cast<char*>( v.data() ), static_cast<std::streamsize>( expected * sizeof( float ) ) );
			}
			return static_cast<bool>( is );
		};
		const size_t n = m_grid.NumCells();
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			if( !readVec( m_state.rhoY[k], n ) ) { error = "checkpoint rhoY truncated"; return false; }
		}
		if( !readVec( m_state.H, n ) || !readVec( m_state.T, n ) || !readVec( m_state.F, n ) ||
			!readVec( m_state.omega1, n ) || !readVec( m_state.p, n ) ||
			!readVec( m_state.uX, m_grid.NumFacesX() ) ||
			!readVec( m_state.uY, m_grid.NumFacesY() ) ||
			!readVec( m_state.uZ, m_grid.NumFacesZ() ) ) {
			error = "PremixedBurnerEngine::LoadCheckpoint: payload truncated";
			return false;
		}
		if( m_metalSession ) {
			return SyncFromHost( error );
		}
		m_lastDiag = ComputeHostDiagnostics();
		return true;
	}

	// ---- Canonical Stage P1 Case Builders ----

	void PremixedBurnerEngine::BuildPlanarFlameCase(
		PremixedFuelKind fuel,
		double phi,
		double dx,
		uint32_t nxy,
		uint32_t nz,
		double thickeningF0,
		bool enableDynamicDTF,
		PremixedBurnerConfig& outCfg,
		PremixedCutCellGrid& outGrid,
		PremixedBurnerState& outState )
	{
		outCfg = PremixedBurnerConfig();
		outCfg.fuel = fuel;
		outCfg.kinetics = PremixedKineticsParams::DefaultFor( fuel );
		outCfg.phiPrimary = phi;
		outCfg.thickeningF0 = std::max( 1.0, thickeningF0 );
		outCfg.enableDynamicThickening = enableDynamicDTF;
		outCfg.deltaLRefM = PremixedBurnerConfig::EstimateDeltaLM( fuel, phi );
		outCfg.wallDampMinM = 0.0;
		outCfg.wallDampMaxM = 0.0; // No walls in planar test
		outCfg.gravityZ = 0.0;
		outCfg.enableRadiation = false;
		outCfg.enableVremanSGS = false;
		outCfg.rkcStages = PremixedBurnerConfig::ComputeRecommendedRkcStages( outCfg.thickeningF0, dx, 12e-6 );
		outCfg.nominalInflowHrrW = 0.0;

		outGrid = PremixedCutCellGrid();
		outGrid.bcXMin = outGrid.bcXMax = PremixedBoundaryKind::Periodic;
		outGrid.bcYMin = outGrid.bcYMax = PremixedBoundaryKind::Periodic;
		outGrid.bcZMin = PremixedBoundaryKind::SolidWall; // overridden by inflow faces
		outGrid.bcZMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.InitializeOpen( nxy, nxy, nz, dx, 0.0, 0.0, 0.0 );

		// Estimate inflow velocity ~ expected S_L
		PremixedOneDConfig oneDCfg;
		oneDCfg.phi = phi;
		oneDCfg.domainLengthM = 0.024;
		oneDCfg.numCells = 160u;
		oneDCfg.dtS = 10e-6;
		oneDCfg.rkcStages = 6u;
		oneDCfg.maxSteps = 1u; // just use rough speed guess to initialize velocity
		(void)oneDCfg;
		const double uInGuess = ( phi <= 1.25 ) ? 0.35 : ( ( phi <= 1.6 ) ? 0.12 : 0.05 );

		std::vector<PremixedInflowFace> inflows;
		inflows.reserve( static_cast<size_t>( nxy ) * nxy );
		for( uint32_t j = 0u; j < nxy; ++j ) {
			for( uint32_t i = 0u; i < nxy; ++i ) {
				PremixedInflowFace f;
				f.axis = 2u; f.i = i; f.j = j; f.k = 0u;
				f.velocityMPerS = static_cast<float>( uInGuess );
				f.fluidSide = +1;
				inflows.push_back( f );
			}
		}
		outGrid.SetInflowFaces( inflows );

		// Initialize smooth tanh transition between unburnt (z < 0.45*L) and 7-species equilibrium burnt (z > 0.45*L)
		double yUnburnt[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, phi, yUnburnt );
		const PremixedEquilibriumResult eqBurnt = PremixedChemistry::SolveRestrictedEquilibriumHP(
			fuel, yUnburnt, outCfg.inletTempK, outCfg.pressurePa );
		const double rhoU = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, yUnburnt, outCfg.inletTempK, outCfg.pressurePa );
		const double hU   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, yUnburnt, outCfg.inletTempK );

		outState.Allocate( outGrid );
		const double Lz = static_cast<double>( nz ) * dx;
		const double zMid = 0.45 * Lz;
		const double wInit = std::max( 2.0 * dx, outCfg.thickeningF0 * outCfg.deltaLRefM );
		for( uint32_t k = 0u; k < nz; ++k ) {
			const double zc = ( static_cast<double>( k ) + 0.5 ) * dx;
			const double s = 0.5 * ( 1.0 + std::tanh( ( zc - zMid ) / wInit ) );
			double Y[PremixedStateIndex::kCount];
			for( unsigned int sp = 0u; sp < PremixedStateIndex::kCount; ++sp ) {
				Y[sp] = ( 1.0 - s ) * yUnburnt[sp] + s * eqBurnt.Y[sp];
			}
			double tVal = outCfg.inletTempK + s * ( eqBurnt.temperatureK - outCfg.inletTempK );
			PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( fuel, Y, hU, tVal, tVal );
			const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, Y, tVal, outCfg.pressurePa );
			const double uLoc = uInGuess * ( rhoU / rho );
			for( uint32_t j = 0u; j < nxy; ++j ) {
				for( uint32_t i = 0u; i < nxy; ++i ) {
					const size_t c = outGrid.CellIdx( i, j, k );
					for( unsigned int sp = 0u; sp < PremixedStateIndex::kCount; ++sp ) {
						outState.rhoY[sp][c] = static_cast<float>( rho * Y[sp] );
					}
					outState.H[c] = static_cast<float>( rho * hU );
					outState.T[c] = static_cast<float>( tVal );
					outState.F[c] = static_cast<float>( enableDynamicDTF ? 1.0 : outCfg.thickeningF0 );
					outState.uZ[outGrid.FaceZIdx( i, j, k )] = static_cast<float>( uLoc );
				}
			}
		}
		for( uint32_t j = 0u; j < nxy; ++j ) {
			for( uint32_t i = 0u; i < nxy; ++i ) {
				outState.uZ[outGrid.FaceZIdx( i, j, 0u )] = static_cast<float>( uInGuess );
				outState.uZ[outGrid.FaceZIdx( i, j, nz )] = outState.uZ[outGrid.FaceZIdx( i, j, nz - 1u )];
			}
		}
	}

	void PremixedBurnerEngine::BuildLaiBunsenCase(
		PremixedFuelKind fuel,
		double phi,
		double fuelFlowLMin,
		double dx,
		uint32_t nxy,
		uint32_t nz,
		PremixedBurnerConfig& outCfg,
		PremixedCutCellGrid& outGrid,
		PremixedBurnerState& outState )
	{
		// Lai et al. (2025) Bunsen burner: 14.5 mm ID nozzle, 1.0 mm wall thickness, 10 mm stub
		constexpr double kNozzleRadiusM = 0.00725;
		constexpr double kWallThickM    = 0.00100;
		constexpr double kNozzleHeightM = 0.01000;

		outCfg = PremixedBurnerConfig();
		outCfg.fuel = fuel;
		outCfg.kinetics = PremixedKineticsParams::DefaultFor( fuel );
		outCfg.phiPrimary = phi;
		outCfg.thickeningF0 = PremixedBurnerConfig::ComputeRecommendedF0( fuel, phi, dx );
		outCfg.enableDynamicThickening = true;
		outCfg.deltaLRefM = PremixedBurnerConfig::EstimateDeltaLM( fuel, phi );
		outCfg.rkcStages = PremixedBurnerConfig::ComputeRecommendedRkcStages( outCfg.thickeningF0, dx, 20e-6 );
		outCfg.portHydraulicDiamM = 2.0 * kNozzleRadiusM;
		outCfg.portExitZ = kNozzleHeightM;

		const double Lxy = static_cast<double>( nxy ) * dx;
		outGrid = PremixedCutCellGrid();
		outGrid.bcXMin = outGrid.bcXMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.bcYMin = outGrid.bcYMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.bcZMin = PremixedBoundaryKind::OpenOutflow;
		outGrid.bcZMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.InitializeOpen( nxy, nxy, nz, dx, -0.5 * Lxy, -0.5 * Lxy, 0.0 );

		// Solid annular nozzle wall: kNozzleRadiusM <= r <= kNozzleRadiusM + kWallThickM, z <= kNozzleHeightM
		auto sdf = [=]( double x, double y, double z ) -> double {
			const double r = std::sqrt( x * x + y * y );
			const double dRIn  = kNozzleRadiusM - r;                     // > 0 inside bore
			const double dROut = r - ( kNozzleRadiusM + kWallThickM );   // > 0 outside tube
			const double dZ    = z - kNozzleHeightM;                     // > 0 above rim
			const double dAnnulus = std::max( dRIn, dROut );             // > 0 outside solid annulus
			return std::max( dAnnulus, dZ );
		};
		auto wallT = []( double, double, double ) -> double { return 420.0; };
		outGrid.BuildFromSignedDistance( sdf, wallT, 4u );

		// Total mixture volumetric flow rate from fuel flow [L/min] and stoichiometric molar ratio
		const double qFuelM3S = fuelFlowLMin * ( 1e-3 / 60.0 );
		const double stoichO2 = PremixedChemistryRecords::StoichiometricO2MolesPerMoleFuel( fuel );
		const double airMolesPerFuel = ( stoichO2 / PremixedConstants::kAirO2MoleFraction ) / std::max( 0.1, phi );
		const double qMixM3S = qFuelM3S * ( 1.0 + airMolesPerFuel );
		const double areaNozzle = kPi * kNozzleRadiusM * kNozzleRadiusM;
		const double uMean = qMixM3S / areaNozzle;

		// Compute nominal inflow HRR [W]
		double yInlet[PremixedStateIndex::kCount], yAmb[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, phi, yInlet );
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, 0.0, yAmb );
		const double rhoIn = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, yInlet, outCfg.inletTempK, outCfg.pressurePa );
		outCfg.nominalInflowHrrW = qMixM3S * rhoIn * yInlet[PremixedStateIndex::kFuel] * FuelLowerHeatingValueJPerKg( fuel );

		// Developing top-hat / boundary-layer inflow at z = 0 inside nozzle bore
		std::vector<PremixedInflowFace> inflows;
		for( uint32_t j = 0u; j < nxy; ++j ) {
			const double yc = outGrid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
			for( uint32_t i = 0u; i < nxy; ++i ) {
				const double xc = outGrid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
				const double r = std::sqrt( xc * xc + yc * yc );
				if( r < kNozzleRadiusM - 0.1 * dx ) {
					const double rn = std::min( 1.0, r / kNozzleRadiusM );
					// Smooth developing profile (n=4 power law -> mean = 4/6 = 2/3 of peak, peak = 1.5*uMean)
					const double uProf = 1.5 * uMean * std::max( 0.15, 1.0 - rn * rn * rn * rn );
					PremixedInflowFace f;
					f.axis = 2u; f.i = i; f.j = j; f.k = 0u;
					f.velocityMPerS = static_cast<float>( uProf );
					f.fluidSide = +1;
					inflows.push_back( f );
				}
			}
		}
		outGrid.SetInflowFaces( inflows );

		// Initialize ambient air everywhere, premixed fuel inside nozzle, and hot ignition kernel just above rim
		outState.FillUniformState( outGrid, fuel, yAmb, outCfg.ambientTempK, outCfg.pressurePa );
		const PremixedEquilibriumResult eqHot = PremixedChemistry::SolveRestrictedEquilibriumHP(
			fuel, yInlet, outCfg.inletTempK, outCfg.pressurePa );
		const double hIn = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, yInlet, outCfg.inletTempK );
		const double rhoHot = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, eqHot.Y, eqHot.temperatureK, outCfg.pressurePa );

		for( uint32_t k = 0u; k < nz; ++k ) {
			const double zc = ( static_cast<double>( k ) + 0.5 ) * dx;
			for( uint32_t j = 0u; j < nxy; ++j ) {
				const double yc = outGrid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
				for( uint32_t i = 0u; i < nxy; ++i ) {
					const size_t c = outGrid.CellIdx( i, j, k );
					if( outGrid.alpha[c] <= 0.0f ) continue;
					const double xc = outGrid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
					const double r = std::sqrt( xc * xc + yc * yc );
					if( zc < kNozzleHeightM && r < kNozzleRadiusM ) {
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s ) {
							outState.rhoY[s][c] = static_cast<float>( rhoIn * yInlet[s] );
						}
						outState.H[c] = static_cast<float>( rhoIn * hIn );
						outState.T[c] = static_cast<float>( outCfg.inletTempK );
						outState.uZ[outGrid.FaceZIdx( i, j, k )] = static_cast<float>( uMean );
					} else if( zc >= kNozzleHeightM + 0.001 && zc <= kNozzleHeightM + 0.014 && r < kNozzleRadiusM * 1.15 ) {
						// Hot equilibrium ignition kernel anchored above nozzle exit
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s ) {
							outState.rhoY[s][c] = static_cast<float>( rhoHot * eqHot.Y[s] );
						}
						outState.H[c] = static_cast<float>( rhoHot * hIn );
						outState.T[c] = static_cast<float>( eqHot.temperatureK );
					}
				}
			}
		}
	}

	void PremixedBurnerEngine::BuildSingleSlotCase(
		PremixedFuelKind fuel,
		double phi,
		double slotVelocityMPerS,
		double dx,
		uint32_t nxy,
		uint32_t nz,
		double rotationDeg,
		double wallTempK,
		PremixedBurnerConfig& outCfg,
		PremixedCutCellGrid& outGrid,
		PremixedBurnerState& outState )
	{
		// Single domestic production burner slot: 2.5 mm wide x 5.0 mm long, 3.0 mm deep wall plate
		constexpr double kHalfW = 0.00125; // 2.5 mm / 2
		constexpr double kHalfL = 0.00250; // 5.0 mm / 2
		constexpr double kWallZ = 0.00300; // 3.0 mm deep port channel (6 cells at 0.5 mm)

		outCfg = PremixedBurnerConfig();
		outCfg.fuel = fuel;
		outCfg.kinetics = PremixedKineticsParams::DefaultFor( fuel );
		outCfg.phiPrimary = phi;
		outCfg.thickeningF0 = PremixedBurnerConfig::ComputeRecommendedF0( fuel, phi, dx );
		outCfg.enableDynamicThickening = true;
		outCfg.deltaLRefM = PremixedBurnerConfig::EstimateDeltaLM( fuel, phi );
		outCfg.rkcStages = PremixedBurnerConfig::ComputeRecommendedRkcStages( outCfg.thickeningF0, dx, 20e-6 );
		outCfg.portHydraulicDiamM = ( 2.0 * ( 2.0 * kHalfW ) * ( 2.0 * kHalfL ) ) / ( 2.0 * kHalfW + 2.0 * kHalfL );
		outCfg.portExitZ = kWallZ;

		const double Lxy = static_cast<double>( nxy ) * dx;
		outGrid = PremixedCutCellGrid();
		outGrid.bcXMin = outGrid.bcXMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.bcYMin = outGrid.bcYMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.bcZMin = PremixedBoundaryKind::SolidWall;
		outGrid.bcZMax = PremixedBoundaryKind::OpenOutflow;
		outGrid.InitializeOpen( nxy, nxy, nz, dx, -0.5 * Lxy, -0.5 * Lxy, 0.0 );

		const double rad = rotationDeg * ( kPi / 180.0 );
		const double cR = std::cos( rad ), sR = std::sin( rad );

		// Solid burner deck occupies z <= kWallZ EXCEPT inside the rotated 2.5 x 5.0 mm rectangular slot!
		auto sdf = [=]( double x, double y, double z ) -> double {
			const double xr =  cR * x + sR * y;
			const double yr = -sR * x + cR * y;
			// Positive inside slot rectangle
			const double dSlot = std::min( kHalfW - std::fabs( xr ), kHalfL - std::fabs( yr ) );
			const double dAboveDeck = z - kWallZ;
			return std::max( dSlot, dAboveDeck );
		};
		auto wallT = [=]( double, double, double ) -> double { return wallTempK; };
		outGrid.BuildFromSignedDistance( sdf, wallT, 8u );

		// Inflow faces at bottom of slot channel (z = 0)
		std::vector<PremixedInflowFace> inflows;
		double openAreaM2 = 0.0;
		for( uint32_t j = 0u; j < nxy; ++j ) {
			for( uint32_t i = 0u; i < nxy; ++i ) {
				const size_t c0 = outGrid.CellIdx( i, j, 0u );
				if( outGrid.alpha[c0] > 0.05f ) {
					// Use the z=1 interior face area fraction as the inflow slot aperture
					const float th = outGrid.thetaZ[outGrid.FaceZIdx( i, j, 1u )];
					if( th > 0.05f ) {
						outGrid.thetaZ[outGrid.FaceZIdx( i, j, 0u )] = th;
						PremixedInflowFace f;
						f.axis = 2u; f.i = i; f.j = j; f.k = 0u;
						f.velocityMPerS = static_cast<float>( slotVelocityMPerS );
						f.fluidSide = +1;
						inflows.push_back( f );
						openAreaM2 += static_cast<double>( th ) * dx * dx;
					}
				}
			}
		}
		outGrid.SetInflowFaces( inflows );

		double yInlet[PremixedStateIndex::kCount], yAmb[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, phi, yInlet );
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, 0.0, yAmb );
		const double rhoIn = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, yInlet, outCfg.inletTempK, outCfg.pressurePa );
		const double hIn   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, yInlet, outCfg.inletTempK );
		outCfg.nominalInflowHrrW = openAreaM2 * slotVelocityMPerS * rhoIn * yInlet[PremixedStateIndex::kFuel] * FuelLowerHeatingValueJPerKg( fuel );

		outState.FillUniformState( outGrid, fuel, yAmb, outCfg.ambientTempK, outCfg.pressurePa );
		const PremixedEquilibriumResult eqHot = PremixedChemistry::SolveRestrictedEquilibriumHP(
			fuel, yInlet, outCfg.inletTempK, outCfg.pressurePa );
		const double rhoHot = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, eqHot.Y, eqHot.temperatureK, outCfg.pressurePa );

		for( uint32_t k = 0u; k < nz; ++k ) {
			const double zc = ( static_cast<double>( k ) + 0.5 ) * dx;
			for( uint32_t j = 0u; j < nxy; ++j ) {
				const double yc = outGrid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
				for( uint32_t i = 0u; i < nxy; ++i ) {
					const size_t c = outGrid.CellIdx( i, j, k );
					if( outGrid.alpha[c] <= 0.0f ) continue;
					const double xc = outGrid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
					const double xr =  cR * xc + sR * yc;
					const double yr = -sR * xc + cR * yc;
					if( zc < kWallZ ) {
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s ) {
							outState.rhoY[s][c] = static_cast<float>( rhoIn * yInlet[s] );
						}
						outState.H[c] = static_cast<float>( rhoIn * hIn );
						outState.T[c] = static_cast<float>( outCfg.inletTempK );
						outState.uZ[outGrid.FaceZIdx( i, j, k )] = static_cast<float>( slotVelocityMPerS );
					} else if( zc >= kWallZ + 0.0005 && zc <= kWallZ + 0.0080 &&
						std::fabs( xr ) <= kHalfW * 1.5 && std::fabs( yr ) <= kHalfL * 1.5 ) {
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s ) {
							outState.rhoY[s][c] = static_cast<float>( rhoHot * eqHot.Y[s] );
						}
						outState.H[c] = static_cast<float>( rhoHot * hIn );
						outState.T[c] = static_cast<float>( eqHot.temperatureK );
					}
				}
			}
		}
	}

	void PremixedBurnerEngine::BuildDomesticCrownCase(
		const PremixedDomesticCrownParams& params,
		PremixedBurnerConfig& outCfg,
		PremixedCutCellGrid& outGrid,
		PremixedBurnerState& outState,
		PremixedVenturiOperatingPoint* outVenturi )
	{
		const PremixedFuelKind fuel = params.fuel;
		const uint32_t totalPorts = std::max( 4u, params.quarterSymmetry ? ( ( params.totalPorts + 3u ) & ~3u ) : params.totalPorts );
		const double slotAreaMm2 = params.slotWidthMm * params.slotHeightMm;
		const double totalPortAreaMm2 = static_cast<double>( totalPorts ) * slotAreaMm2;

		double phi = params.overridePhi;
		double uPort = params.overridePortVelocityMPerS;
		PremixedVenturiOperatingPoint venturiOp;
		if( params.useVenturiModel ) {
			PremixedVenturiInputs vin = params.venturiInputs;
			vin.fuel = fuel;
			vin.totalPortAreaMm2 = totalPortAreaMm2;
			venturiOp = EvaluatePremixedVenturi( vin );
			if( venturiOp.valid ) {
				phi = venturiOp.phiPrimary;
				uPort = venturiOp.portVelocityMPerS;
			}
		}
		if( outVenturi ) *outVenturi = venturiOp;

		const double dx = params.dx;
		const uint32_t nxy = params.nxy;
		const uint32_t nz  = params.nz;

		const double rCrown = 0.5 * params.crownDiameterMm * 1e-3;
		const double rCap   = 0.5 * params.capDiameterMm * 1e-3;
		const double rIn    = 0.5 * params.plenumInnerDiameterMm * 1e-3;
		const double rTube  = std::min( rIn - 2.0 * dx, 0.5 * params.mixingTubeDiameterMm * 1e-3 );
		const double wSlot  = params.slotWidthMm * 1e-3;
		const double hSlot  = params.slotHeightMm * 1e-3;
		const double zSlot0 = params.slotBottomZMm * 1e-3;
		const double zSlotMid = zSlot0 + 0.5 * hSlot;
		const double zCrownTop = zSlot0 + hSlot + params.crownRimThicknessMm * 1e-3;
		const double zCapTop   = zCrownTop + params.capThicknessMm * 1e-3;
		const double tiltRad   = params.portTiltDeg * kPi / 180.0;
		const double tanTilt   = std::tan( tiltRad );
		const double zPot      = params.potBottomZMm * 1e-3;

		outCfg = PremixedBurnerConfig();
		outCfg.fuel = fuel;
		outCfg.phiPrimary = phi;
		outCfg.pressurePa = 101325.0;
		outCfg.inletTempK = 300.0;
		outCfg.ambientTempK = 300.0;
		outCfg.kinetics = PremixedKineticsParams::DefaultFor( fuel );
		outCfg.thickeningF0 = PremixedBurnerConfig::ComputeRecommendedF0( fuel, phi, dx );
		outCfg.enableDynamicThickening = true;
		outCfg.deltaLRefM = PremixedBurnerConfig::EstimateDeltaLM( fuel, phi );
		outCfg.enableRadiation = true;
		outCfg.enableVremanSGS = true;
		const double targetDt = std::min( 25e-6, 0.35 * dx / std::max( 1.0, uPort * 2.5 ) );
		outCfg.rkcStages = PremixedBurnerConfig::ComputeRecommendedRkcStages( outCfg.thickeningF0, dx, targetDt );
		outCfg.maxDtS = std::min( targetDt, 0.90 * PremixedBurnerConfig::ComputeMaxSafeRkcDtS( outCfg.rkcStages, outCfg.thickeningF0, dx ) );
		outCfg.portHydraulicDiamM = 2.0 * wSlot * hSlot / std::max( 1e-6, wSlot + hSlot );
		outCfg.portExitZ = zSlot0;
		outCfg.mgMaxIterations = 32u;
		outCfg.mgMaxLevels = 5u;
		outCfg.mgRelTol = 1e-5;

		outGrid = PremixedCutCellGrid();
		double ox = 0.0, oy = 0.0;
		if( params.quarterSymmetry ) {
			outGrid.bcXMin = PremixedBoundaryKind::Symmetry;
			outGrid.bcYMin = PremixedBoundaryKind::Symmetry;
			outGrid.bcXMax = PremixedBoundaryKind::OpenOutflow;
			outGrid.bcYMax = PremixedBoundaryKind::OpenOutflow;
			ox = 0.0;
			oy = 0.0;
		} else {
			outGrid.bcXMin = outGrid.bcXMax = PremixedBoundaryKind::OpenOutflow;
			outGrid.bcYMin = outGrid.bcYMax = PremixedBoundaryKind::OpenOutflow;
			ox = -0.5 * static_cast<double>( nxy ) * dx;
			oy = -0.5 * static_cast<double>( nxy ) * dx;
		}
		outGrid.bcZMin = PremixedBoundaryKind::SolidWall;
		outGrid.bcZMax = params.enablePotUnderside ? PremixedBoundaryKind::SolidWall : PremixedBoundaryKind::OpenOutflow;
		outGrid.InitializeOpen( nxy, nxy, nz, dx, ox, oy, 0.0 );

		// Precompute port angles (for quarter symmetry: N/4 interior slots cleanly away from x=0 and y=0)
		const uint32_t domainPorts = params.quarterSymmetry ? ( totalPorts / 4u ) : totalPorts;
		const double dTheta = ( params.quarterSymmetry ? ( 0.5 * kPi ) : ( 2.0 * kPi ) ) / static_cast<double>( domainPorts );
		std::vector<double> cosT( domainPorts ), sinT( domainPorts );
		for( uint32_t p = 0u; p < domainPorts; ++p ) {
			const double th = ( static_cast<double>( p ) + 0.5 ) * dTheta;
			cosT[p] = std::cos( th );
			sinT[p] = std::sin( th );
		}

		const double zPlenumTop = zCrownTop - 0.5 * params.crownRimThicknessMm * 1e-3;
		const double sRadMin = rIn - 1.5 * dx;
		const double sRadMax = rCrown + 1.5 * dx;
		const double halfW = 0.5 * wSlot;
		const double halfH = 0.5 * hSlot;

		auto sdf = [&]( double x, double y, double z ) -> double {
			const double r = std::hypot( x, y );
			// Solid burner body (negative inside solid, positive in fluid)
			const double dCrown = std::max( r - rCrown, z - zCrownTop );
			const double dCap   = std::max( r - rCap, std::max( zCrownTop - z, z - zCapTop ) );
			double d = std::min( dCrown, dCap );

			// Carve hollow central plenum (fluid-positive inside r < rIn, z < zPlenumTop)
			const double dPlenum = std::min( rIn - r, zPlenumTop - z );
			d = std::max( d, dPlenum );

			// Carve radial flame slots through crown wall
			if( r >= sRadMin - dx && r <= sRadMax + dx && z >= zSlot0 - 2.0 * dx && z <= zCrownTop + 2.0 * dx ) {
				for( uint32_t p = 0u; p < domainPorts; ++p ) {
					const double sRad = x * cosT[p] + y * sinT[p];
					if( sRad < sRadMin - dx || sRad > sRadMax + dx ) continue;
					const double sTan = -x * sinT[p] + y * cosT[p];
					const double zLoc = ( z - zSlotMid ) - tanTilt * ( sRad - rIn );
					const double dSlot = std::min(
						std::min( sRad - sRadMin, sRadMax - sRad ),
						std::min( halfW - std::fabs( sTan ), halfH - std::fabs( zLoc ) ) );
					d = std::max( d, dSlot );
				}
			}

			// Optional flat pot underside above zPot
			if( params.enablePotUnderside ) {
				d = std::min( d, zPot - z );
			}
			return d;
		};

		auto wallTempFn = [&]( double /*x*/, double /*y*/, double z ) -> double {
			if( params.enablePotUnderside && z >= zPot - 1.5 * dx ) return params.potTempK;
			if( z <= 1.5 * dx ) return params.deckTempK;
			return params.wallTempK;
		};

		outGrid.BuildFromSignedDistance( sdf, wallTempFn, std::max( 2u, params.subSamples ) );

		// Mixing-tube inflow disk at z = 0 feeding the hollow plenum uniformly.
		// Match total volumetric flow through the domain's ports: Q_domain = domainPorts * slotArea * uPort.
		std::vector<PremixedInflowFace> inflows;
		double inflowAreaM2 = 0.0;
		for( uint32_t j = 0u; j < nxy; ++j ) {
			for( uint32_t i = 0u; i < nxy; ++i ) {
				const double cx = outGrid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
				const double cy = outGrid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
				if( cx * cx + cy * cy <= rTube * rTube ) {
					const size_t c = outGrid.CellIdx( i, j, 0u );
					if( outGrid.alpha[c] > 0.5f ) {
						const float th = outGrid.thetaZ[outGrid.FaceZIdx( i, j, 1u )];
						if( th > 0.5f ) {
							outGrid.thetaZ[outGrid.FaceZIdx( i, j, 0u )] = th;
							PremixedInflowFace f;
							f.axis = 2u;
							f.i = i;
							f.j = j;
							f.k = 0u;
							f.fluidSide = +1;
							f.portId = 0u;
							inflows.push_back( f );
							inflowAreaM2 += static_cast<double>( th ) * dx * dx;
						}
					}
				}
			}
		}
		const double qDomainM3PerS = static_cast<double>( domainPorts ) * ( wSlot * hSlot ) * uPort;
		const double uTube = ( inflowAreaM2 > 0.0 ) ? ( qDomainM3PerS / inflowAreaM2 ) : uPort;
		for( auto& f : inflows ) f.velocityMPerS = static_cast<float>( uTube );
		outGrid.SetInflowFaces( inflows );

		// Compute unburnt premixed state, ambient air, and hot equilibrium pilot ring
		double yUnb[PremixedStateIndex::kCount], yAmb[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, phi, yUnb );
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, 0.0, yAmb );
		const double rhoUnb = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, yUnb, outCfg.inletTempK, outCfg.pressurePa );
		const double hUnb   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, yUnb, outCfg.inletTempK );

		outCfg.nominalInflowHrrW = rhoUnb * yUnb[PremixedStateIndex::kFuel] * qDomainM3PerS * FuelLowerHeatingValueJPerKg( fuel );
		outCfg.omega1Ref = ( fuel == PremixedFuelKind::Propane ) ? 2.0 : 3.5;

		// Use phi = min(phi, 1.35) for pilot ring so even very rich domestic mixtures ignite cleanly on step 0
		double yPilotIn[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, std::min( phi, 1.35 ), yPilotIn );
		const PremixedEquilibriumResult eqHot = PremixedChemistry::SolveRestrictedEquilibriumHP(
			fuel, yPilotIn, outCfg.inletTempK, outCfg.pressurePa );
		const double tPilot = std::max( 1650.0, 0.90 * eqHot.temperatureK );
		const double rhoHot = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, eqHot.Y, tPilot, outCfg.pressurePa );
		const double hHot   = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, eqHot.Y, tPilot );

		outState.FillUniformState( outGrid, fuel, yAmb, outCfg.ambientTempK, outCfg.pressurePa );

		for( uint32_t k = 0u; k < nz; ++k ) {
			const double cz = outGrid.originZ + ( static_cast<double>( k ) + 0.5 ) * dx;
			for( uint32_t j = 0u; j < nxy; ++j ) {
				const double cy = outGrid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
				for( uint32_t i = 0u; i < nxy; ++i ) {
					const double cx = outGrid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
					const size_t c = outGrid.CellIdx( i, j, k );
					if( outGrid.alpha[c] <= 0.0f ) continue;

					const double r = std::hypot( cx, cy );
					const bool inPlenumOrSlot = ( r <= rCrown + 0.5 * dx && cz <= zCrownTop );
					const bool inPilotRing =
						( r > rCrown + 0.5 * dx && r <= rCrown + 0.0085 &&
						  cz >= zSlot0 - 0.001 && cz <= zSlot0 + hSlot + 0.007 );

					if( inPlenumOrSlot ) {
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s )
							outState.rhoY[s][c] = static_cast<float>( rhoUnb * yUnb[s] );
						outState.H[c] = static_cast<float>( rhoUnb * hUnb );
						outState.T[c] = static_cast<float>( outCfg.inletTempK );
					} else if( inPilotRing ) {
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s )
							outState.rhoY[s][c] = static_cast<float>( rhoHot * eqHot.Y[s] );
						outState.H[c] = static_cast<float>( rhoHot * hHot );
						outState.T[c] = static_cast<float>( tPilot );
					}
				}
			}
		}
	}

	void PremixedBurnerEngine::MeasureCrownSlotMetrics(
		const PremixedDomesticCrownParams& params,
		std::vector<PremixedCrownSlotMetrics>& outSlots ) const
	{
		outSlots.clear();
		const uint32_t totalPorts = std::max( 4u, params.quarterSymmetry ? ( ( params.totalPorts + 3u ) & ~3u ) : params.totalPorts );
		const uint32_t domainPorts = params.quarterSymmetry ? ( totalPorts / 4u ) : totalPorts;
		const double dTheta = ( params.quarterSymmetry ? ( 0.5 * kPi ) : ( 2.0 * kPi ) ) / static_cast<double>( domainPorts );
		const double rCrown = 0.5 * params.crownDiameterMm * 1e-3;
		const double rIn    = 0.5 * params.plenumInnerDiameterMm * 1e-3;
		const double wSlot  = params.slotWidthMm * 1e-3;
		const double hSlot  = params.slotHeightMm * 1e-3;
		const double zSlotMid = params.slotBottomZMm * 1e-3 + 0.5 * hSlot;
		const double tanTilt  = std::tan( params.portTiltDeg * kPi / 180.0 );
		const double dx = m_grid.dx;
		const uint32_t nx = m_grid.nx, ny = m_grid.ny, nz = m_grid.nz;

		// Global peak omega1 outside crown for consistent reaction-front threshold
		double maxOm1 = 0.0;
		for( size_t c = 0u; c < m_grid.NumCells(); ++c ) {
			if( m_grid.alpha[c] > 0.0f ) {
				maxOm1 = std::max( maxOm1, static_cast<double>( m_state.omega1[c] ) );
			}
		}
		const double omThresh = std::max( 0.02, 0.12 * maxOm1 );

		auto sampleTrilin = [&]( const std::vector<float>& field, double x, double y, double z ) -> double {
			const double fx = ( x - m_grid.originX ) / dx - 0.5;
			const double fy = ( y - m_grid.originY ) / dx - 0.5;
			const double fz = ( z - m_grid.originZ ) / dx - 0.5;
			const int ix0 = std::max( 0, std::min( static_cast<int>( nx ) - 1, static_cast<int>( std::floor( fx ) ) ) );
			const int iy0 = std::max( 0, std::min( static_cast<int>( ny ) - 1, static_cast<int>( std::floor( fy ) ) ) );
			const int iz0 = std::max( 0, std::min( static_cast<int>( nz ) - 1, static_cast<int>( std::floor( fz ) ) ) );
			const int ix1 = std::min( static_cast<int>( nx ) - 1, ix0 + 1 );
			const int iy1 = std::min( static_cast<int>( ny ) - 1, iy0 + 1 );
			const int iz1 = std::min( static_cast<int>( nz ) - 1, iz0 + 1 );
			const double tx = std::max( 0.0, std::min( 1.0, fx - ix0 ) );
			const double ty = std::max( 0.0, std::min( 1.0, fy - iy0 ) );
			const double tz = std::max( 0.0, std::min( 1.0, fz - iz0 ) );
			auto at = [&]( int i, int j, int k ) { return static_cast<double>( field[m_grid.CellIdx( static_cast<uint32_t>( i ), static_cast<uint32_t>( j ), static_cast<uint32_t>( k ) )] ); };
			const double c00 = at( ix0, iy0, iz0 ) * ( 1.0 - tx ) + at( ix1, iy0, iz0 ) * tx;
			const double c10 = at( ix0, iy1, iz0 ) * ( 1.0 - tx ) + at( ix1, iy1, iz0 ) * tx;
			const double c01 = at( ix0, iy0, iz1 ) * ( 1.0 - tx ) + at( ix1, iy0, iz1 ) * tx;
			const double c11 = at( ix0, iy1, iz1 ) * ( 1.0 - tx ) + at( ix1, iy1, iz1 ) * tx;
			const double c0  = c00 * ( 1.0 - ty ) + c10 * ty;
			const double c1  = c01 * ( 1.0 - ty ) + c11 * ty;
			return c0 * ( 1.0 - tz ) + c1 * tz;
		};

		outSlots.resize( domainPorts );
		for( uint32_t p = 0u; p < domainPorts; ++p ) {
			const double th = ( static_cast<double>( p ) + 0.5 ) * dTheta;
			const double ct = std::cos( th );
			const double st = std::sin( th );

			PremixedCrownSlotMetrics m;
			m.slotIndex = p;
			m.angleDeg = th * 180.0 / kPi;

			// 1. Cut-cell integrated open cross-section & radial mass flux at mid-channel r = 0.5*(rIn + rCrown).
			//    Use a smooth C1 tent kernel in sRad over [rIn + 0.25*dx, rCrown - 0.25*dx] so integer
			//    cell-center snapping does not jitter oblique 37.5/52.5-deg vs 7.5/82.5-deg slots.
			const double rMid = 0.5 * ( rIn + rCrown );
			const double halfSpan = std::max( dx, 0.5 * ( rCrown - rIn ) - 0.25 * dx );
			const double zSlot0 = params.slotBottomZMm * 1e-3;
			const double zCrownTop = zSlot0 + hSlot + params.crownRimThicknessMm * 1e-3;
			double openVol = 0.0;
			double fluxVolSum = 0.0;
			for( uint32_t k = 0u; k < nz; ++k ) {
				const double cz = m_grid.originZ + ( static_cast<double>( k ) + 0.5 ) * dx;
				if( cz < zSlot0 - 1.5 * dx || cz > zCrownTop - 0.25 * dx ) continue;
				for( uint32_t j = 0u; j < ny; ++j ) {
					const double cy = m_grid.originY + ( static_cast<double>( j ) + 0.5 ) * dx;
					for( uint32_t i = 0u; i < nx; ++i ) {
						const double cx = m_grid.originX + ( static_cast<double>( i ) + 0.5 ) * dx;
						const double sRad = cx * ct + cy * st;
						const double distMid = std::fabs( sRad - rMid );
						if( distMid >= halfSpan ) continue;
						const double sTan = -cx * st + cy * ct;
						if( std::fabs( sTan ) > 0.5 * wSlot + 1.5 * dx ) continue;
						const size_t c = m_grid.CellIdx( i, j, k );
						const double a = static_cast<double>( m_grid.alpha[c] );
						if( a <= 0.0 ) continue;
						// Normalized tent kernel: integral_{-halfSpan}^{+halfSpan} (1 - |u|/halfSpan) / halfSpan du == 1
						const double wRad = ( 1.0 - distMid / halfSpan ) / halfSpan;
						const double wVol = a * dx * dx * dx * wRad;
						openVol += wVol;
						double rho = 0.0;
						for( unsigned int s = 0u; s < PremixedStateIndex::kCount; ++s )
							rho += std::max( 0.0, static_cast<double>( m_state.rhoY[s][c] ) );
						const double ux = 0.5 * ( m_state.uX[m_grid.FaceXIdx( i, j, k )] + m_state.uX[m_grid.FaceXIdx( i + 1u, j, k )] );
						const double uy = 0.5 * ( m_state.uY[m_grid.FaceYIdx( i, j, k )] + m_state.uY[m_grid.FaceYIdx( i, j + 1u, k )] );
						const double uRad = ux * ct + uy * st;
						fluxVolSum += rho * uRad * wVol;
					}
				}
			}
			m.openAreaMm2 = openVol * 1e6;
			m.massFluxMgPerS = fluxVolSum * 1e6; // kg/s -> mg/s

			// 2. Ray-march outward along slot centerline (searching vertical +/- 3 mm to follow buoyant lift)
			//    to measure quenching standoff, inner-cone length, and peak temperature.
			double firstHitMm = -1.0;
			double lastHitMm = 0.0;
			double peakT = 300.0;
			const double dr = 0.25 * dx;
			const double maxReach = std::min( 0.035, static_cast<double>( nx ) * dx - rCrown - dx );
			for( double dist = 0.0; dist <= maxReach; dist += dr ) {
				const double rr = rCrown + dist;
				const double rx = rr * ct;
				const double ry = rr * st;
				const double zCenter = zSlotMid + tanTilt * ( rr - rIn );
				double localOm = 0.0;
				for( int dz = -6; dz <= 24; ++dz ) {
					const double rz = zCenter + static_cast<double>( dz ) * 0.5 * dx;
					if( rz < 0.0 || rz >= static_cast<double>( nz ) * dx ) continue;
					localOm = std::max( localOm, sampleTrilin( m_state.omega1, rx, ry, rz ) );
					peakT   = std::max( peakT,   sampleTrilin( m_state.T, rx, ry, rz ) );
				}
				if( localOm >= omThresh ) {
					if( firstHitMm < 0.0 ) firstHitMm = dist * 1e3;
					lastHitMm = dist * 1e3;
				}
			}
			m.standoffMm = ( firstHitMm >= 0.0 ) ? firstHitMm : 0.0;
			m.innerConeLengthMm = lastHitMm;
			m.peakTempK = peakT;
			outSlots[p] = m;
		}
	}

	bool PremixedBurnerEngine::ExportPremixedVDBFrame(
		const std::string& vdbPath,
		const bool mirrorQuarterToFull360,
		std::string& outSha256,
		std::string& error ) const
	{
		outSha256.clear();
#if !defined(RISE_ENABLE_OPENVDB)
		(void)vdbPath;
		(void)mirrorQuarterToFull360;
		error = "ExportPremixedVDBFrame: RISE built without OpenVDB support";
		return false;
#else
		if( m_metalSession ) {
			std::string syncErr;
			if( !const_cast<PremixedBurnerEngine*>( this )->SyncToHost( syncErr ) ) {
				error = "ExportPremixedVDBFrame: GPU sync failed: " + syncErr;
				return false;
			}
		}
		if( m_grid.nx == 0u || m_grid.ny == 0u || m_grid.nz == 0u ) {
			error = "ExportPremixedVDBFrame: uninitialized solver grid";
			return false;
		}

		std::vector<float> chemCH, chemC2, chemCO2;
		ComputeChemiluminescenceFields( chemCH, chemC2, chemCO2 );

		const uint32_t qnx = m_grid.nx, qny = m_grid.ny, qnz = m_grid.nz;
		const uint32_t fnx = mirrorQuarterToFull360 ? ( 2u * qnx ) : qnx;
		const uint32_t fny = mirrorQuarterToFull360 ? ( 2u * qny ) : qny;
		const uint32_t fnz = qnz;
		const double dx = m_grid.dx;
		const double qPerKmolFuel = ( m_cfg.fuel == PremixedFuelKind::Propane )
			? ( 46.357e6 * PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::C3H8 ) )
			: ( 50.009e6 * PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::CH4 ) );

		openvdb::initialize();
		const openvdb::math::Transform::Ptr transform = openvdb::math::Transform::createLinearTransform( dx );
		openvdb::FloatGrid::Ptr carbon      = openvdb::FloatGrid::create( 0.0f );
		openvdb::FloatGrid::Ptr temperature = openvdb::FloatGrid::create( 300.0f );
		openvdb::FloatGrid::Ptr reaction    = openvdb::FloatGrid::create( 0.0f );
		openvdb::FloatGrid::Ptr gChemCH     = openvdb::FloatGrid::create( 0.0f );
		openvdb::FloatGrid::Ptr gChemC2     = openvdb::FloatGrid::create( 0.0f );
		openvdb::FloatGrid::Ptr gChemCO2    = openvdb::FloatGrid::create( 0.0f );
		openvdb::Vec3fGrid::Ptr velocity    = openvdb::Vec3fGrid::create( openvdb::Vec3f( 0.0f ) );

		for( const auto& g : { openvdb::GridBase::Ptr( carbon ), openvdb::GridBase::Ptr( temperature ),
			openvdb::GridBase::Ptr( reaction ), openvdb::GridBase::Ptr( gChemCH ),
			openvdb::GridBase::Ptr( gChemC2 ), openvdb::GridBase::Ptr( gChemCO2 ) } ) {
			g->setTransform( transform->copy() );
		}
		openvdb::math::Transform::Ptr velTransform = transform->copy();
		velTransform->postTranslate( openvdb::Vec3d( -dx ) );
		velocity->setTransform( velTransform );

		carbon->setName( "carbon" );
		temperature->setName( "temperature" );
		reaction->setName( "reaction" );
		gChemCH->setName( "chem_CH" );
		gChemC2->setName( "chem_C2" );
		gChemCO2->setName( "chem_CO2" );
		velocity->setName( "velocity" );

		auto tAcc  = temperature->getAccessor();
		auto rAcc  = reaction->getAccessor();
		auto chAcc = gChemCH->getAccessor();
		auto c2Acc = gChemC2->getAccessor();
		auto coAcc = gChemCO2->getAccessor();
		auto vAcc  = velocity->getAccessor();

		// Stamp one active zero voxel on carbon so grid bounds are well-formed (pure blue premixed flame: zero soot).
		carbon->tree().setValueOn( openvdb::Coord( 0, 0, 0 ), 0.0f );

		for( uint32_t k = 0u; k < qnz; ++k ) {
			for( uint32_t j = 0u; j < qny; ++j ) {
				for( uint32_t i = 0u; i < qnx; ++i ) {
					const size_t c = m_grid.CellIdx( i, j, k );
					if( m_grid.alpha[c] <= 0.0f ) continue;

					const float tVal = std::max( 300.0f, std::min( 3500.0f, m_state.T[c] ) );
					const float hrr  = static_cast<float>( std::max( 0.0, static_cast<double>( m_state.omega1[c] ) * qPerKmolFuel ) );
					const float vCH  = std::max( 0.0f, chemCH[c] );
					const float vC2  = std::max( 0.0f, chemC2[c] );
					const float vCO2 = std::max( 0.0f, chemCO2[c] );
					const float ux   = 0.5f * ( m_state.uX[m_grid.FaceXIdx( i, j, k )] + m_state.uX[m_grid.FaceXIdx( i + 1u, j, k )] );
					const float uy   = 0.5f * ( m_state.uY[m_grid.FaceYIdx( i, j, k )] + m_state.uY[m_grid.FaceYIdx( i, j + 1u, k )] );
					const float uz   = 0.5f * ( m_state.uZ[m_grid.FaceZIdx( i, j, k )] + m_state.uZ[m_grid.FaceZIdx( i, j, k + 1u )] );

					const bool activeT  = ( tVal > 300.5f );
					const bool activeR  = ( hrr > 1.0f );
					const bool activeCH = ( vCH > 1e-6f );
					const bool activeC2 = ( vC2 > 1e-6f );
					const bool activeCO = ( vCO2 > 1e-6f );
					const bool activeV  = ( ux * ux + uy * uy + uz * uz > 1e-6f );
					if( !activeT && !activeR && !activeCH && !activeC2 && !activeCO && !activeV ) continue;

					auto writeOne = [&]( int ox, int oy, int oz, float sx, float sy ) {
						const openvdb::Coord crd( ox, oy, oz );
						if( activeT )  tAcc.setValueOn( crd, tVal );
						if( activeR )  rAcc.setValueOn( crd, hrr );
						if( activeCH ) chAcc.setValueOn( crd, vCH );
						if( activeC2 ) c2Acc.setValueOn( crd, vC2 );
						if( activeCO ) coAcc.setValueOn( crd, vCO2 );
						if( activeV )  vAcc.setValueOn( openvdb::Coord( ox + 1, oy + 1, oz + 1 ), openvdb::Vec3f( sx * ux, sy * uy, uz ) );
					};

					if( mirrorQuarterToFull360 ) {
						const int ixPos = static_cast<int>( qnx + i );
						const int ixNeg = static_cast<int>( qnx - 1u - i );
						const int iyPos = static_cast<int>( qny + j );
						const int iyNeg = static_cast<int>( qny - 1u - j );
						const int iz    = static_cast<int>( k );
						writeOne( ixPos, iyPos, iz, +1.0f, +1.0f );
						writeOne( ixNeg, iyPos, iz, -1.0f, +1.0f );
						writeOne( ixPos, iyNeg, iz, +1.0f, -1.0f );
						writeOne( ixNeg, iyNeg, iz, -1.0f, -1.0f );
					} else {
						writeOne( static_cast<int>( i ), static_cast<int>( j ), static_cast<int>( k ), +1.0f, +1.0f );
					}
				}
			}
		}
		(void)fnx;
		(void)fny;
		(void)fnz;

		std::filesystem::path outP( vdbPath );
		if( outP.has_parent_path() ) {
			std::error_code ec;
			std::filesystem::create_directories( outP.parent_path(), ec );
		}
		openvdb::GridPtrVec grids{ carbon, temperature, reaction, velocity, gChemCH, gChemC2, gChemCO2 };
		openvdb::io::File file( vdbPath );
		file.write( grids );
		file.close();

		if( !Implementation::CanonicalizeOpenVDBFileIdentity( vdbPath, error ) ) {
			return false;
		}
		std::ifstream in( vdbPath, std::ios::binary );
		if( !in ) {
			error = "ExportPremixedVDBFrame: failed to reopen " + vdbPath;
			return false;
		}
		const RISECBOR64::Bytes bytes( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
		outSha256 = RISECBOR64::SHA256Hex( bytes );
		return true;
#endif
	}

	bool PremixedBurnerEngine::WritePremixedSequenceManifestV2(
		const std::string& manifestPath,
		const PremixedFuelKind fuel,
		const double voxelSizeM,
		const uint32_t fullNx,
		const uint32_t fullNy,
		const uint32_t fullNz,
		const double frameStepSeconds,
		const double referencePowerKw,
		const std::vector<std::pair<std::string, std::string>>& relativeFramePathsAndSha256,
		std::string& error )
	{
		using RISECBOR64::Value;
		if( relativeFramePathsAndSha256.empty() || voxelSizeM <= 0.0 ||
			fullNx < 2u || fullNy < 2u || fullNz < 2u || frameStepSeconds <= 0.0 ) {
			error = "WritePremixedSequenceManifestV2: invalid manifest parameters";
			return false;
		}

		const FireSimulationMethaneRecord* pFuelRecord = ( fuel == PremixedFuelKind::Propane )
			? FireSimulationMethaneRecord::FindPhysicalFuelById( "propane" )
			: &FireSimulationMethaneRecord::PhysicalV1();
		if( !pFuelRecord ) pFuelRecord = &FireSimulationMethaneRecord::PhysicalV1();
		const FireSimulationMethaneRecord& fuelRecord = *pFuelRecord;

		RISECBOR64::Bytes buildBytes;
		std::string buildId;
		if( !Implementation::CurrentRendererBuildIdentity( buildBytes, buildId ) ) {
			error = "WritePremixedSequenceManifestV2: failed to capture current renderer build identity";
			return false;
		}

		const RISECBOR64::Bytes optics    = FireOpticsPreset::PredictiveV1().RecordBytes();
		const RISECBOR64::Bytes thermo    = FireSimulationThermochemistryRecord::OpenSubsetV1().RecordBytes();
		const RISECBOR64::Bytes transport = FireSimulationTransportRecord::ForFuel( fuelRecord ).RecordBytes();
		const RISECBOR64::Bytes opacity   = FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1().RecordBytes();
		const RISECBOR64::Bytes fuelBytes = fuelRecord.RecordBytes();

		RISECBOR64::Bytes chemBytes;
		if( !Implementation::FireSequenceManifest::BuildPremixedChemRecordV1( chemBytes, error ) ) {
			return false;
		}

		const bool isMethaneFuel = ( fuelRecord.FuelId() == "methane" );
		RISECBOR64::Bytes aerosolBytes;
		const Value aerosolVal = Value::MapValue({
			{ "carbon_phase", Value::MapValue({
				{ "common_T_ref_K", Value::Float( fuelRecord.ReferenceTemperatureK() ) },
				{ "interpolation", Value::String( "nasa9_piecewise_cp_hs" ) },
				{ "phase", Value::String( "solid" ) },
				{ "source_fuel_record_id", Value::String( fuelRecord.RecordId() ) },
				{ "species_id", Value::String( "C(gr)" ) }
			}) },
			{ "condensable_stream", Value::MapValue({
				{ "kind", Value::String( "none" ) },
				{ "reason", Value::String( isMethaneFuel ? "methane_has_no_condensable_organic_stream" : "gaseous_fuel_has_no_condensable_organic_stream" ) }
			}) },
			{ "record_kind", Value::String( "fire-aerosol-thermochemistry-v1" ) },
			{ "schema_version", Value::Unsigned( 1u ) },
			{ "status", Value::String( isMethaneFuel ? "preview_methane_zero_yield" : "preview_gas_zero_condensable" ) },
			{ "temperature_domain_K", Value::ArrayValue({
				Value::Float( fuelRecord.TemperatureMinK() ),
				Value::Float( fuelRecord.TemperatureMaxK() )
			}) }
		});
		if( !RISECBOR64::Encode( aerosolVal, aerosolBytes, &error ) ) return false;

		FireCase::AuthoredV1 caseAuthored;
		caseAuthored.fuelRecordId = fuelRecord.RecordId();
		caseAuthored.poolDiameterM = 0.065;
		caseAuthored.heatReleaseRateKW = std::max( 0.1, referencePowerKw );
		caseAuthored.envelope = { { 0.0, 1.0 } };
		caseAuthored.durationS = std::max( frameStepSeconds, static_cast<double>( relativeFramePathsAndSha256.size() ) * frameStepSeconds );
		caseAuthored.quality = "standard";
		caseAuthored.numericDStarTier = 0.0;
		caseAuthored.seed = 1234;
		caseAuthored.outputFramesPerS = 1.0 / frameStepSeconds;
		const double exactFrameStepS = 1.0 / caseAuthored.outputFramesPerS;
		caseAuthored.plumeLaw = false;

		std::vector<std::string> caseRefs = {
			RISECBOR64::SHA256Hex( thermo ),
			RISECBOR64::SHA256Hex( transport ),
			RISECBOR64::SHA256Hex( opacity ),
			RISECBOR64::SHA256Hex( optics ),
			RISECBOR64::SHA256Hex( aerosolBytes ),
			RISECBOR64::SHA256Hex( chemBytes ),
			RISECBOR64::SHA256Hex( fuelBytes )
		};
		FireCase::RecordV1 caseRecord;
		if( !FireCase::BuildMethaneV1( caseAuthored, fuelRecord, caseRefs, caseRecord, error ) ) {
			return false;
		}
		const double qdotRefW = caseAuthored.heatReleaseRateKW * 1000.0;

		auto makeChannel = [&]( const char* name, const char* type, const char* units,
			const char* semantics, const std::vector<double>& bgVals ) -> Value {
			Value::Values bg;
			for( double v : bgVals ) bg.push_back( Value::Float( v ) );
			const bool isVel = ( std::strcmp( name, "velocity" ) == 0 );
			const double origin = isVel ? -voxelSizeM : 0.0;
			const double lower = -0.5 * voxelSizeM;
			return Value::MapValue({
				{ "background_value", Value::ArrayValue( std::move( bg ) ) },
				{ "core_face_bounds_m", Value::ArrayValue({
					Value::Float( lower ), Value::Float( lower ), Value::Float( lower ),
					Value::Float( ( static_cast<double>( fullNx ) - 0.5 ) * voxelSizeM ),
					Value::Float( ( static_cast<double>( fullNy ) - 0.5 ) * voxelSizeM ),
					Value::Float( ( static_cast<double>( fullNz ) - 0.5 ) * voxelSizeM )
				}) },
				{ "dimensions", Value::ArrayValue({
					Value::Unsigned( static_cast<uint64_t>( fullNx ) + ( isVel ? 2u : 0u ) ),
					Value::Unsigned( static_cast<uint64_t>( fullNy ) + ( isVel ? 2u : 0u ) ),
					Value::Unsigned( static_cast<uint64_t>( fullNz ) + ( isVel ? 2u : 0u ) )
				}) },
				{ "name", Value::String( name ) },
				{ "origin_m", Value::ArrayValue({ Value::Float( origin ), Value::Float( origin ), Value::Float( origin ) }) },
				{ "temporal_semantics", Value::String( semantics ) },
				{ "units", Value::String( units ) },
				{ "value_type", Value::String( type ) },
				{ "voxel_size_m", Value::ArrayValue({ Value::Float( voxelSizeM ), Value::Float( voxelSizeM ), Value::Float( voxelSizeM ) }) }
			});
		};

		Value::Values channels = {
			makeChannel( "carbon",      "float32",      "g/m3", "frozen_material_advection", { 0.0 } ),
			makeChannel( "temperature", "float32",      "K",    "frozen_material_advection", { fuelRecord.ReferenceTemperatureK() } ),
			makeChannel( "reaction",    "float32",      "W/m3", "derived_eulerian_source",   { 0.0 } ),
			makeChannel( "velocity",    "vec3_float32", "m/s",  "frozen_material_advection", { 0.0, 0.0, 0.0 } ),
			makeChannel( "chem_CH",     "float32",      "W/m3", "derived_eulerian_source",   { 0.0 } ),
			makeChannel( "chem_C2",     "float32",      "W/m3", "derived_eulerian_source",   { 0.0 } ),
			makeChannel( "chem_CO2",    "float32",      "W/m3", "derived_eulerian_source",   { 0.0 } )
		};

		Value::Values frames;
		frames.reserve( relativeFramePathsAndSha256.size() );
		for( std::size_t idx = 0u; idx < relativeFramePathsAndSha256.size(); ++idx ) {
			frames.push_back( Value::MapValue({
				{ "index", Value::Unsigned( static_cast<uint64_t>( idx ) ) },
				{ "path", Value::String( relativeFramePathsAndSha256[idx].first ) },
				{ "sha256", Value::String( relativeFramePathsAndSha256[idx].second ) }
			}) );
		}

		// Center X,Y around 0 and align Z bottom face at z = 0 in scene meters
		const double transX = -0.5 * static_cast<double>( fullNx - 1u ) * voxelSizeM;
		const double transY = -0.5 * static_cast<double>( fullNy - 1u ) * voxelSizeM;
		const double transZ =  0.5 * voxelSizeM;

		const Value payload = Value::MapValue({
			{ "aerosol_thermochemistry_record", Value::BytesValue( aerosolBytes ) },
			{ "aerosol_thermochemistry_record_id", Value::String( RISECBOR64::SHA256Hex( aerosolBytes ) ) },
			{ "case_record", Value::BytesValue( caseRecord.envelopeBytes ) },
			{ "case_record_id", Value::String( caseRecord.caseRecordId ) },
			{ "channels", Value::ArrayValue( std::move( channels ) ) },
			{ "chem_record", Value::BytesValue( chemBytes ) },
			{ "chem_record_id", Value::String( RISECBOR64::SHA256Hex( chemBytes ) ) },
			{ "end_policy", Value::String( "hold" ) },
			{ "first_frame_index", Value::Unsigned( 0u ) },
			{ "frame_count", Value::Unsigned( static_cast<uint64_t>( relativeFramePathsAndSha256.size() ) ) },
			{ "frame_encoding", Value::String( "openvdb-v1" ) },
			{ "frames", Value::ArrayValue( std::move( frames ) ) },
			{ "fuel_record", Value::BytesValue( fuelBytes ) },
			{ "fuel_record_id", Value::String( RISECBOR64::SHA256Hex( fuelBytes ) ) },
			{ "gas_opacity_record", Value::BytesValue( opacity ) },
			{ "gas_opacity_record_id", Value::String( RISECBOR64::SHA256Hex( opacity ) ) },
			{ "gas_thermochemistry_record", Value::BytesValue( thermo ) },
			{ "gas_thermochemistry_record_id", Value::String( RISECBOR64::SHA256Hex( thermo ) ) },
			{ "gate_evidence_ids", Value::ArrayValue({}) },
			{ "last_frame_index", Value::Unsigned( static_cast<uint64_t>( relativeFramePathsAndSha256.size() - 1u ) ) },
			{ "optical_record", Value::BytesValue( optics ) },
			{ "optical_record_id", Value::String( RISECBOR64::SHA256Hex( optics ) ) },
			{ "outside_halo_policy", Value::String( "reject_outside_declared_halo" ) },
			{ "physical_mapping", Value::String( "absolute_si" ) },
			{ "producer_build_id", Value::String( buildId ) },
			{ "producer_build_v1", Value::BytesValue( buildBytes ) },
			{ "producer_reason_codes", Value::ArrayValue({
				Value::String( "premixed_chem_closure_preview" ),
				Value::String( "premixed_kinetics_preview" ),
				Value::String( "premixed_venturi_preview" )
			}) },
			{ "qdot_ref_W", Value::Float( qdotRefW ) },
			{ "scene_translation_m", Value::ArrayValue({ Value::Float( transX ), Value::Float( transY ), Value::Float( transZ ) }) },
			{ "scene_unit_meters", Value::Float( 1.0 ) },
			{ "schema_version", Value::Unsigned( 2u ) },
			{ "source_kind", Value::String( "rise_simulation" ) },
			{ "source_qualification", Value::String( "preview_only" ) },
			{ "temperature_domain_K", Value::ArrayValue({
				Value::Float( 300.0 ),
				Value::Float( 2500.0 )
			}) },
			{ "time_map", Value::MapValue({
				{ "alpha", Value::Float( 1.0 ) },
				{ "delta_t_frame", Value::Float( exactFrameStepS ) },
				{ "i0", Value::Unsigned( 0u ) },
				{ "t0", Value::Float( 0.0 ) },
				{ "t_scene_0", Value::Float( 0.0 ) }
			}) },
			{ "transport_closure_record", Value::BytesValue( transport ) },
			{ "transport_closure_record_id", Value::String( RISECBOR64::SHA256Hex( transport ) ) },
			{ "velocity_halo_width_m", Value::Float( voxelSizeM ) }
		});

		RISECBOR64::Bytes payloadBytes;
		if( !RISECBOR64::Encode( payload, payloadBytes, &error ) ) return false;
		const std::string seqId = RISECBOR64::SHA256Hex( payloadBytes );
		const Value envelope = Value::MapValue({
			{ "payload", payload },
			{ "sequence_id", Value::String( seqId ) }
		});
		RISECBOR64::Bytes envBytes;
		if( !RISECBOR64::Encode( envelope, envBytes, &error ) ) return false;

		std::filesystem::path mp( manifestPath );
		if( mp.has_parent_path() ) {
			std::error_code ec;
			std::filesystem::create_directories( mp.parent_path(), ec );
		}
		std::ofstream os( manifestPath, std::ios::binary | std::ios::trunc );
		if( !os ) {
			error = "WritePremixedSequenceManifestV2: cannot write " + manifestPath;
			return false;
		}
		os.write( reinterpret_cast<const char*>( envBytes.data() ), static_cast<std::streamsize>( envBytes.size() ) );
		if( !os.good() ) {
			error = "WritePremixedSequenceManifestV2: write error on " + manifestPath;
			return false;
		}
		return true;
	}

	// ---- RISE::Simulation::ISimulationSolver wrapper for "fire.premixed" ----

	namespace Simulation
	{
		namespace
		{
			class PremixedBurnerSimulationSolver final : public ISimulationSolver
			{
			public:
				bool Configure(
					const RISECBOR64::Value& parameters,
					const ISceneInputs& inputs,
					SolverDescription& description,
					std::string& error ) override
				{
					(void)inputs;
					(void)error;
					m_configured = false;

					std::string fuelStr = "methane";
					std::string geomMode = "domestic_crown";
					double valveThrottle = 0.60;
					double airShutter = 0.70;
					double supplyPressurePa = 0.0;   // 0 = use fuel domestic default (1740 CH4 / 2740 C3H8)
					double orificeDiameterMm = 0.0;  // 0 = use fuel domestic default (1.40 CH4 / 1.00 C3H8)
					uint32_t portCount = 24u;
					double crownDiameterMm = 65.0;
					double potHeightMm = 0.0;        // 0 = free-burning crown (no pot underside)
					double dxMm = 0.50;
					double phiOverride = 0.0;        // 0 = use Venturi operating point
					double velOverride = 0.0;        // 0 = use Venturi operating point
					uint32_t nxy = 128u, nz = 192u;
					if( parameters.GetType() == RISECBOR64::Value::Type::Map ) {
						for( const auto& kv : parameters.GetMap() ) {
							const std::string& key = kv.first;
							if( key == "fuel" && kv.second.GetType() == RISECBOR64::Value::Type::Text ) fuelStr = kv.second.GetText();
							else if( key == "geometry_mode" && kv.second.GetType() == RISECBOR64::Value::Type::Text ) geomMode = kv.second.GetText();
							else if( key == "valve_throttle" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) valveThrottle = kv.second.GetFloat();
							else if( key == "air_shutter" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) airShutter = kv.second.GetFloat();
							else if( key == "supply_pressure_pa" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) supplyPressurePa = kv.second.GetFloat();
							else if( key == "orifice_diameter_mm" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) orificeDiameterMm = kv.second.GetFloat();
							else if( key == "port_count" && kv.second.GetType() == RISECBOR64::Value::Type::UnsignedInteger ) portCount = static_cast<uint32_t>( kv.second.GetIntegerArgument() );
							else if( key == "crown_diameter_mm" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) crownDiameterMm = kv.second.GetFloat();
							else if( key == "pot_height_mm" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) potHeightMm = kv.second.GetFloat();
							else if( key == "dx_mm" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) dxMm = kv.second.GetFloat();
							else if( key == "dx_m" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) dxMm = kv.second.GetFloat() * 1e3;
							else if( key == "phi_primary" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) phiOverride = kv.second.GetFloat();
							else if( key == "port_velocity_m_per_s" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) velOverride = kv.second.GetFloat();
							else if( key == "slot_velocity_m_per_s" && kv.second.GetType() == RISECBOR64::Value::Type::Float64 ) velOverride = kv.second.GetFloat();
							else if( key == "nxy" && kv.second.GetType() == RISECBOR64::Value::Type::UnsignedInteger ) nxy = static_cast<uint32_t>( kv.second.GetIntegerArgument() );
							else if( key == "nz" && kv.second.GetType() == RISECBOR64::Value::Type::UnsignedInteger ) nz = static_cast<uint32_t>( kv.second.GetIntegerArgument() );
						}
					}

					const PremixedFuelKind fk = ( fuelStr == "propane" ) ? PremixedFuelKind::Propane : PremixedFuelKind::Methane;
					const double dxM = std::max( 0.0001, dxMm * 1e-3 );
					if( geomMode == "single_slot" ) {
						const double usePhi = ( phiOverride > 0.0 ) ? phiOverride : 1.60;
						const double useVel = ( velOverride > 0.0 ) ? velOverride : 1.00;
						PremixedBurnerEngine::BuildSingleSlotCase( fk, usePhi, useVel, dxM, std::min( nxy, 128u ), std::min( nz, 256u ), 0.0, 450.0, m_cfg, m_grid, m_initState );
					} else if( geomMode == "lai_bunsen" ) {
						const double usePhi = ( phiOverride > 0.0 ) ? phiOverride : 1.25;
						PremixedBurnerEngine::BuildLaiBunsenCase( fk, usePhi, 0.50, dxM, nxy, nz, m_cfg, m_grid, m_initState );
					} else {
						PremixedDomesticCrownParams cp;
						cp.fuel = fk;
						cp.venturiInputs = PremixedVenturiInputs::DomesticDefaults( fk );
						cp.venturiInputs.valveThrottle = valveThrottle;
						cp.venturiInputs.airShutterOpenFraction = airShutter;
						if( supplyPressurePa > 0.0 ) cp.venturiInputs.supplyPressurePa = supplyPressurePa;
						if( orificeDiameterMm > 0.0 ) cp.venturiInputs.orificeDiameterMm = orificeDiameterMm;
						cp.useVenturiModel = ( phiOverride <= 0.0 && velOverride <= 0.0 );
						if( phiOverride > 0.0 ) cp.overridePhi = phiOverride;
						if( velOverride > 0.0 ) cp.overridePortVelocityMPerS = velOverride;
						cp.totalPorts = portCount;
						cp.crownDiameterMm = crownDiameterMm;
						cp.capDiameterMm = crownDiameterMm + 3.0;
						cp.plenumInnerDiameterMm = std::max( 20.0, crownDiameterMm - 7.0 );
						cp.enablePotUnderside = ( potHeightMm > 0.0 );
						if( potHeightMm > 0.0 ) cp.potBottomZMm = potHeightMm;
						cp.dx = dxM;
						cp.nxy = nxy;
						cp.nz = nz;
						PremixedBurnerEngine::BuildDomesticCrownCase( cp, m_cfg, m_grid, m_initState );
					}

					description = SolverDescription();
					description.solverId = PremixedBurnerSolverId;
					description.version = "1";
					description.effectiveParameters = parameters;
					BackendInfo cpuInfo;
					cpuInfo.name = "cpu";
					cpuInfo.status = BackendStatus::Supported;
					cpuInfo.available = true;
					cpuInfo.detail = "Strict IEEE-754 CPU reference backend";
					description.capabilities.backends.push_back( cpuInfo );
					BackendInfo metalInfo;
					metalInfo.name = "metal";
					metalInfo.status = PremixedMetalBackendAvailable() ? BackendStatus::Supported : BackendStatus::Unsupported;
					metalInfo.available = PremixedMetalBackendAvailable();
					metalInfo.detail = PremixedMetalBackendAvailable() ? "Apple Metal GPU-resident backend" : "Not available on this platform";
					description.capabilities.backends.push_back( metalInfo );
					description.capabilities.backend = metalInfo.available ? "metal" : "cpu";
					description.capabilities.deterministic = true;
					description.capabilities.resumable = true;
					description.capabilities.modes = { "fast" };
					description.capabilities.earnableFidelity = { "preview" };
					description.capabilities.fidelityLimit = "In-house 4-step reduced kinetics & preview_only radical chem closures";
					description.evidence.fidelity = "preview";

					m_configured = true;
					return true;
				}

				bool Start( std::string& error ) override
				{
					if( !m_configured ) {
						error = "fire.premixed: Start called before Configure";
						return false;
					}
					m_stopRequested.store( false );
					m_pos = SolverPosition();
					return m_engine.Initialize( m_cfg, m_grid, m_initState, error );
				}

				bool Restore( const Bytes& checkpoint, std::string& error ) override
				{
					if( !m_configured ) {
						error = "fire.premixed: Restore called before Configure";
						return false;
					}
					if( !m_engine.Initialize( m_cfg, m_grid, m_initState, error ) ) return false;
					// Write checkpoint to memory-compatible temporary file or parse directly
					if( checkpoint.size() < 32u ) {
						error = "fire.premixed: checkpoint payload too small";
						return false;
					}
					const uint8_t* ptr = checkpoint.data();
					const uint8_t* end = ptr + checkpoint.size();
					auto readBytes = [&]( void* dst, size_t sz ) -> bool {
						if( static_cast<size_t>( end - ptr ) < sz ) return false;
						std::memcpy( dst, ptr, sz );
						ptr += sz;
						return true;
					};
					uint32_t magic = 0u, ver = 0u;
					if( !readBytes( &magic, 4u ) || !readBytes( &ver, 4u ) || magic != kCheckpointMagic || ver != kCheckpointVersion ) {
						error = "fire.premixed: bad checkpoint header";
						return false;
					}
					PremixedBurnerState& st = m_engine.MutableState();
					if( !readBytes( &st.stepIndex, sizeof( st.stepIndex ) ) ||
						!readBytes( &st.simTimeS, sizeof( st.simTimeS ) ) ||
						!readBytes( &st.statusFlags, sizeof( st.statusFlags ) ) ) {
						error = "fire.premixed: truncated checkpoint metadata";
						return false;
					}
					auto readVec = [&]( std::vector<float>& v ) -> bool {
						return readBytes( v.data(), v.size() * sizeof( float ) );
					};
					for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
						if( !readVec( st.rhoY[k] ) ) { error = "truncated rhoY"; return false; }
					}
					if( !readVec( st.H ) || !readVec( st.T ) || !readVec( st.F ) || !readVec( st.omega1 ) || !readVec( st.p ) ||
						!readVec( st.uX ) || !readVec( st.uY ) || !readVec( st.uZ ) ) {
						error = "fire.premixed: truncated state arrays";
						return false;
					}
					m_pos.time = st.simTimeS;
					m_pos.nextIndex = static_cast<std::int64_t>( st.stepIndex );
					return m_engine.SyncFromHost( error );
				}

				bool Advance(
					const AdvanceRequest& request,
					IFrameSink& sink,
					IPortExchange* ports,
					IProgress* progress,
					AdvanceResult& result,
					std::string& error ) override
				{
					(void)sink; (void)ports; (void)progress;
					result = AdvanceResult();
					const double targetT = ( request.mode == AdvanceRequest::Mode::MacroStep )
						? request.macroEnd
						: ( m_engine.State().simTimeS + m_cfg.maxDtS );
					while( m_engine.State().simTimeS < targetT ) {
						if( m_stopRequested.exchange( false ) ) {
							result.status = AdvanceResult::Status::Stopped;
							result.position = m_pos;
							return true;
						}
						PremixedStepDiagnostics diag;
						if( !m_engine.StepBatch( 1u, diag, error ) ) return false;
						m_pos.time = diag.simTimeS;
						m_pos.nextIndex = static_cast<std::int64_t>( diag.stepIndex );
					}
					result.status = AdvanceResult::Status::Advanced;
					result.position = m_pos;
					return true;
				}

				bool Checkpoint( Bytes& state, std::string& error ) override
				{
					if( !m_engine.SyncToHost( error ) ) return false;
					const PremixedBurnerState& st = m_engine.State();
					state.clear();
					auto appendBytes = [&]( const void* src, size_t sz ) {
						const uint8_t* b = reinterpret_cast<const uint8_t*>( src );
						state.insert( state.end(), b, b + sz );
					};
					appendBytes( &kCheckpointMagic, 4u );
					appendBytes( &kCheckpointVersion, 4u );
					appendBytes( &st.stepIndex, sizeof( st.stepIndex ) );
					appendBytes( &st.simTimeS, sizeof( st.simTimeS ) );
					appendBytes( &st.statusFlags, sizeof( st.statusFlags ) );
					auto appendVec = [&]( const std::vector<float>& v ) {
						appendBytes( v.data(), v.size() * sizeof( float ) );
					};
					for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) appendVec( st.rhoY[k] );
					appendVec( st.H ); appendVec( st.T ); appendVec( st.F ); appendVec( st.omega1 ); appendVec( st.p );
					appendVec( st.uX ); appendVec( st.uY ); appendVec( st.uZ );
					return true;
				}

				SolverPosition Position() const override { return m_pos; }
				void RequestStop() override { m_stopRequested.store( true ); }

			private:
				bool m_configured = false;
				PremixedBurnerConfig m_cfg;
				PremixedCutCellGrid m_grid;
				PremixedBurnerState m_initState;
				PremixedBurnerEngine m_engine;
				SolverPosition m_pos;
				std::atomic<bool> m_stopRequested{ false };
			};
		}

		bool RegisterPremixedBurnerSolver( std::string& error )
		{
			static std::mutex regMutex;
			static bool registered = false;
			std::lock_guard<std::mutex> lock( regMutex );
			if( registered ) return true;
			const bool ok = RegisterSolver(
				PremixedBurnerSolverId,
				[]() -> std::unique_ptr<ISimulationSolver> {
					return std::make_unique<PremixedBurnerSimulationSolver>();
				},
				error );
			if( ok ) registered = true;
			return ok;
		}

		const ParameterSchema& PremixedBurnerParameterSchema()
		{
			static const ParameterSchema schema = []() {
				ParameterSchema s;
				s.solverId = PremixedBurnerSolverId;
				s.summary = "3D cut-cell low-Mach premixed / partially-premixed gas burner simulation (Methane / Propane) "
				            "with analytic Venturi air-shutter model, 4-step reduced kinetics, dynamic flame thickening, "
				            "and spectral CH*/C2*/CO2* chemiluminescence output (schema_version 2, preview_only).";

				auto addReal = [&]( const char* name, const char* def, double lo, double hi, const char* units, const char* doc ) {
					SchemaParameter p;
					p.name = name; p.type = SchemaType::Real; p.defaultText = def;
					p.hasRange = true; p.minimum = lo; p.maximum = hi;
					p.units = units; p.doc = doc;
					s.parameters.push_back( std::move( p ) );
				};
				auto addCount = [&]( const char* name, const char* def, double lo, double hi, const char* units, const char* doc ) {
					SchemaParameter p;
					p.name = name; p.type = SchemaType::Count; p.defaultText = def;
					p.hasRange = true; p.minimum = lo; p.maximum = hi;
					p.units = units; p.doc = doc;
					s.parameters.push_back( std::move( p ) );
				};
				auto addEnum = [&]( const char* name, const char* def, std::vector<std::string> vals, const char* doc ) {
					SchemaParameter p;
					p.name = name; p.type = SchemaType::Enum; p.defaultText = def;
					p.values = std::move( vals ); p.doc = doc;
					s.parameters.push_back( std::move( p ) );
				};

				addEnum( "fuel", "methane", { "methane", "propane" }, "Premixed fuel gas species (natural gas CH4 or LPG C3H8)" );
				addEnum( "geometry_mode", "domestic_crown", { "domestic_crown", "single_slot", "lai_bunsen" },
					"Cut-cell burner geometry preset (24-port stove crown, isolated slot, or 14.5 mm Lai Bunsen)" );
				addReal( "valve_throttle", "0.6", 0.1, 1.0, "", "Burner knob valve throttle (scales fuel flow linearly across 4:1 turndown)" );
				addReal( "air_shutter", "0.7", 0.15, 1.0, "", "Venturi primary air-shutter open fraction (0.7 nominal domestic blue flame)" );
				addReal( "supply_pressure_pa", "0.0", 0.0, 10000.0, "Pa", "Supply manifold gauge pressure (0 = fuel default: 1740 Pa CH4, 2740 Pa C3H8)" );
				addReal( "orifice_diameter_mm", "0.0", 0.0, 5.0, "mm", "Brass injector spud orifice diameter (0 = fuel default: 1.40 mm CH4, 1.00 mm C3H8)" );
				addCount( "port_count", "24", 4, 64, "", "Total burner crown radial flame ports (rounded up to multiple of 4 for quarter symmetry)" );
				addReal( "crown_diameter_mm", "65.0", 25.0, 150.0, "mm", "Outer cast-iron burner crown diameter" );
				addReal( "pot_height_mm", "0.0", 0.0, 120.0, "mm", "Optional isothermal pot underside height above deck (0 = free-burning crown)" );
				addReal( "dx_mm", "0.5", 0.1, 2.0, "mm", "Uniform Cartesian cell spacing" );
				addCount( "nxy", "128", 32, 256, "", "Quarter-domain horizontal resolution (mirrors 2x to full 360 crown)" );
				addCount( "nz", "192", 32, 384, "", "Vertical grid resolution" );
				addReal( "phi_primary", "0.0", 0.0, 3.0, "", "Optional direct primary equivalence ratio override (0 = derive from Venturi)" );
				addReal( "port_velocity_m_per_s", "0.0", 0.0, 10.0, "m/s", "Optional direct port exit velocity override (0 = derive from Venturi)" );
				addReal( "duration_s", "0.25", 0.001, 10.0, "s", "Simulated physical burn duration" );
				addReal( "frames_per_s", "60.0", 1.0, 240.0, "Hz", "Exported OpenVDB fire sequence frame rate" );

				SchemaOutput vol;
				vol.name = "volume";
				vol.codec = "grid.v1";
				vol.doc = "Sealed schema_version=2 premixed fire sequence (temperature, carbon=0, reaction, velocity, chem_CH, chem_C2, chem_CO2)";
				s.outputs.push_back( std::move( vol ) );
				// Configure builds the cut-cell grid: 32 ns and 110 bytes a cell (measured: 25.2 million cells, 0.8 s, 2.7 GB).
				s.estimateSetup = []( const RISECBOR64::Value& parameters, std::uint64_t ) {
					const double nxy = EstimateParameter( parameters, "nxy", 128 ), cells = nxy * nxy * EstimateParameter( parameters, "nz", 192 );
					SetupEstimate e;
					e.seconds = e.configureSeconds = 3.2e-8 * cells;
					e.bytes = e.configureBytes = static_cast<std::uint64_t>( 110 * cells );
					e.interactive = false;
					e.size = std::to_string( static_cast<std::uint64_t>( cells ) ) + " cells";
					return e;
				};
				return s;
			}();
			return schema;
		}
	}
}
