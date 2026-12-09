//////////////////////////////////////////////////////////////////////
//
//  PremixedFlame1DTest.cpp - Stage P0 verification gates for the
//  7-species 4-step premixed burner chemistry & 0D/1D flame stack.
//
//  Gates verified (docs/PREMIXED_BURNER_SOLVER_DESIGN.md Stage P0):
//    P0.0  NASA-9 thermo/transport/radiation/Bilger/Takeno integrity
//    P0.1  CPU fp64 elemental (<1e-12), enthalpy (<1e-12), mass-sum (<1e-13)
//          conservation; fp32 Steps 1-2 S_L parity (<1%) & fp32 Step 3
//          equilibrium [O2] parity (<1%) at phi=1.8 and 2.2
//    P0.2  0D constant-HP steady-state T_ad(phi) within +-15 K of exact
//          7-species-restricted NASA CEA equilibrium across [0.65, 2.20]
//    P0.3  Full 15-point 1D planar S_L(phi) across [0.65, 2.20] within
//          max(8%, 2.0 cm/s) on [0.65, 1.50] and +-2.0 cm/s on (1.50, 2.20]
//          for both CH4 (GRI-Mech 3.0) and C3H8 (FFCM-2), plus HITEMP radiation
//    P0.4  1D non-premixed CO/H2 counterflow diffusion flame (phi_rich=1.8,
//          a=50 & 200 1/s) peak temperature within +-60 K of Cantera for
//          both CH4 and C3H8
//    P0.5  Fixed-stage RKC2 stability at s=5 and s=8 (including F0=2, 5)
//
//////////////////////////////////////////////////////////////////////

#include "Utilities/PremixedChemistryRecords.h"
#include "Simulation/Fire/PremixedChemistry.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace RISE;

namespace
{
	int gPassed = 0;
	int gFailed = 0;
	std::mutex gLogMutex;

	void Check( bool cond, const char* label, const char* detail = nullptr )
	{
		std::lock_guard<std::mutex> lock( gLogMutex );
		if( cond ) {
			++gPassed;
		} else {
			++gFailed;
			if( detail ) {
				std::printf( "FAIL: %s (%s)\n", label, detail );
			} else {
				std::printf( "FAIL: %s\n", label );
			}
			std::fflush( stdout );
		}
	}

	struct RefPoint
	{
		double phi;
		double slCmPerS;
		double tAdFullEqK;
	};

	// Pinned reference curves from docs/data/source_pulls/fire_sim_premixed_sl_ref_v1.json
	// (Cantera 3.2.0, T_u = 300.0 K, p = 101325 Pa, dry 21/79 molar air).
	static const RefPoint kRefCH4[15] = {
		{ 0.65, 15.455635, 1753.50 },
		{ 0.75, 23.562413, 1919.30 },
		{ 0.85, 31.057545, 2068.53 },
		{ 0.95, 36.605903, 2188.53 },
		{ 1.00, 38.231007, 2225.13 },
		{ 1.05, 38.907445, 2231.95 },
		{ 1.10, 38.500168, 2209.92 },
		{ 1.20, 33.799186, 2136.04 },
		{ 1.30, 23.683960, 2056.84 },
		{ 1.40, 14.076147, 1979.34 },
		{ 1.50, 10.345961, 1904.38 },
		{ 1.60,  8.242432, 1831.95 },
		{ 1.80,  5.598708, 1694.08 },
		{ 2.00,  4.018447, 1564.59 },
		{ 2.20,  3.001711, 1442.56 }
	};

	static const RefPoint kRefC3H8[15] = {
		{ 0.65, 18.256928, 1797.32 },
		{ 0.75, 26.189398, 1969.82 },
		{ 0.85, 33.228081, 2121.24 },
		{ 0.95, 38.398225, 2236.71 },
		{ 1.00, 40.113788, 2271.70 },
		{ 1.05, 41.174619, 2282.99 },
		{ 1.10, 41.381174, 2268.45 },
		{ 1.20, 39.384616, 2201.15 },
		{ 1.30, 33.547525, 2123.86 },
		{ 1.40, 25.161978, 2047.23 },
		{ 1.50, 16.474767, 1972.75 },
		{ 1.60, 10.784165, 1900.57 },
		{ 1.80,  5.817171, 1762.70 },
		{ 2.00,  3.628326, 1632.59 },
		{ 2.20,  2.480348, 1509.28 }
	};

	static constexpr double kRefCH4CF50K   = 2099.4262;
	static constexpr double kRefCH4CF200K  = 2000.6658;
	static constexpr double kRefC3H8CF50K  = 2105.9836;
	static constexpr double kRefC3H8CF200K = 2007.8999;

	// Run a batch of independent tasks on at most kMaxWorkers threads.
	template<typename Fn>
	void RunBoundedParallel( size_t count, unsigned int maxWorkers, Fn&& fn )
	{
		std::atomic<size_t> nextIdx( 0u );
		const unsigned int workers = std::max( 1u, std::min( maxWorkers, static_cast<unsigned int>( count ) ) );
		std::vector<std::thread> threads;
		threads.reserve( workers );
		for( unsigned int w = 0u; w < workers; ++w ) {
			threads.emplace_back( [&]() {
				for( ;; ) {
					const size_t i = nextIdx.fetch_add( 1u );
					if( i >= count ) break;
					fn( i );
				}
			} );
		}
		for( auto& t : threads ) t.join();
	}

	void TestRecordsAndHelpers()
	{
		std::printf( "[P0.0] Thermochemistry, transport, HITEMP radiation, Bilger & Takeno checks...\n" );
		Check( PremixedChemistryRecords::PremixedSourcePullSha256() != nullptr &&
			std::strlen( PremixedChemistryRecords::PremixedSourcePullSha256() ) == 64u,
			"P0.0 source pull SHA-256 present" );
		Check( PremixedChemistryRecords::ThermoInpSha256() != nullptr &&
			std::strlen( PremixedChemistryRecords::ThermoInpSha256() ) == 64u,
			"P0.0 CEA thermo SHA-256 present" );
		Check( PremixedChemistryRecords::Gri30YamlSha256() != nullptr &&
			std::strlen( PremixedChemistryRecords::Gri30YamlSha256() ) == 64u,
			"P0.0 Cantera gri30 SHA-256 present" );

		// Enthalpy inversion round-trip and positive transport across [300, 2800] K
		for( PremixedFuelKind fuel : { PremixedFuelKind::Methane, PremixedFuelKind::Propane } ) {
			double Y[PremixedStateIndex::kCount];
			PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, 1.35, Y );
			const double phiBack = PremixedChemistryRecords::LocalEquivalenceRatioFromBilger( fuel, Y );
			Check( std::fabs( phiBack - 1.35 ) < 1e-12, "P0.0 Bilger phi exact round-trip" );

			for( double T : { 300.0, 800.0, 1500.0, 2200.0, 2800.0 } ) {
				const double h = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, Y, T );
				double tInv = 0.0;
				const bool ok = PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( fuel, Y, h, 1000.0, tInv );
				Check( ok && std::fabs( tInv - T ) < 1e-8, "P0.0 NASA-9 h->T inversion < 1e-8 K" );

				double mu = 0.0, k = 0.0;
				double diff[PremixedStateIndex::kCount];
				PremixedChemistryRecords::MixtureTransport( fuel, Y, T, PremixedConstants::kStandardPressurePa, mu, k, diff );
				const double dH2 = PremixedChemistryRecords::SpeciesBinaryDiffN2M2S( PremixedSpeciesId::H2, T, PremixedConstants::kStandardPressurePa );
				Check( std::isfinite( mu ) && mu > 1e-6 && mu < 1e-3, "P0.0 mixture viscosity range" );
				Check( std::isfinite( k ) && k > 1e-2 && k < 1.0, "P0.0 mixture conductivity range" );
				Check( std::isfinite( dH2 ) && dH2 > 5e-5 && dH2 < 1e-2, "P0.0 D_{H2,N2} range" );
			}
		}

		// Equilibrium constants strictly positive & finite across [300, 3000] K
		for( double T : { 300.0, 1000.0, 1800.0, 2500.0, 3000.0 } ) {
			const double kc3 = PremixedChemistryRecords::EquilibriumKcStep3( T );
			const double kc4 = PremixedChemistryRecords::EquilibriumKcStep4( T );
			const double kco = PremixedChemistryRecords::EquilibriumKcOAtom( T );
			Check( std::isfinite( kc3 ) && kc3 > 0.0, "P0.0 Kc3 positive finite" );
			Check( std::isfinite( kc4 ) && kc4 > 0.0, "P0.0 Kc4 positive finite" );
			Check( std::isfinite( kco ) && kco > 0.0, "P0.0 KcO positive finite" );
		}

		// HITEMP optically thin radiation at 300 K (0.0) and burnt states (positive, no domain failures)
		{
			double yBurnt[PremixedStateIndex::kCount] = { 0.0, 0.0, 0.72, 0.14, 0.12, 0.01, 0.01 };
			const double q300  = PremixedChemistry::EvaluateOpticallyThinGasRadiationWPerM3( PremixedFuelKind::Methane, yBurnt, 300.0, 300.0, 101325.0 );
			const double q2000 = PremixedChemistry::EvaluateOpticallyThinGasRadiationWPerM3( PremixedFuelKind::Methane, yBurnt, 2000.0, 300.0, 101325.0 );
			const double q2600 = PremixedChemistry::EvaluateOpticallyThinGasRadiationWPerM3( PremixedFuelKind::Methane, yBurnt, 2600.0, 300.0, 101325.0 );
			Check( q300 == 0.0, "P0.0 HITEMP radiation == 0 at 300 K" );
			Check( std::isfinite( q2000 ) && q2000 > 1e4 && q2000 < 5e7, "P0.0 HITEMP radiation positive at 2000 K" );
			Check( std::isfinite( q2600 ) && q2600 >= q2000, "P0.0 HITEMP radiation clamps cleanly above 2500 K" );
		}

		// Takeno wPremixed == 0 disables f1/f2 completely (non-premixed sheets untouched)
		{
			const PremixedKineticsParams p = PremixedKineticsParams::DefaultFor( PremixedFuelKind::Methane );
			PremixedKineticsParams pUnity = p;
			for( unsigned int m = 0u; m < PremixedPhiCorrection::kNumTerms; ++m ) {
				pUnity.f1.amp[m] = 0.0;
				pUnity.f2.amp[m] = 0.0;
			}
			const double C[PremixedStateIndex::kCount] = { 1e-3, 2e-3, 4e-3, 5e-4, 5e-4, 5e-4, 5e-4 };
			double rA[4], rB[4];
			PremixedChemistry::EvaluateRates( p, C, 1600.0, 1.8, 0.0, false, rA, nullptr );
			PremixedChemistry::EvaluateRates( pUnity, C, 1600.0, 1.8, 0.0, false, rB, nullptr );
			double maxDiff = 0.0;
			for( int r = 0; r < 4; ++r ) maxDiff = std::max( maxDiff, std::fabs( rA[r] - rB[r] ) );
			Check( maxDiff == 0.0, "P0.0 wPremixed=0 disables f1/f2 identically" );
		}
	}

	void TestZeroDAndFP32Equilibrium()
	{
		std::printf( "[P0.1/P0.2] 0D constant-HP equilibrium reactor & fp32 Step 3 [O2] parity...\n" );
		const double phis[8] = { 0.65, 0.85, 1.00, 1.20, 1.50, 1.80, 2.00, 2.20 };
		const double ch4FullEq[8]  = { 1753.50, 2068.53, 2225.13, 2136.04, 1904.38, 1694.08, 1564.59, 1442.56 };
		const double c3h8FullEq[8] = { 1797.32, 2121.24, 2271.70, 2201.15, 1972.75, 1762.70, 1632.59, 1509.28 };

		for( int fi = 0; fi < 2; ++fi ) {
			const PremixedFuelKind fuel = ( fi == 0 ) ? PremixedFuelKind::Methane : PremixedFuelKind::Propane;
			const char* fname = ( fi == 0 ) ? "CH4" : "C3H8";
			const PremixedKineticsParams p = PremixedKineticsParams::DefaultFor( fuel );

			for( int i = 0; i < 8; ++i ) {
				const double phi = phis[i];
				double yUnburnt[PremixedStateIndex::kCount];
				PremixedChemistryRecords::BuildFuelAirMassFractions( fuel, phi, yUnburnt );
				const PremixedEquilibriumResult eq7 = PremixedChemistry::SolveRestrictedEquilibriumHP(
					fuel, yUnburnt, PremixedConstants::kReferenceTempK, PremixedConstants::kStandardPressurePa );

				const PremixedZeroDResult r64 = PremixedChemistry::RunZeroDReactorHP(
					p, phi, PremixedConstants::kReferenceTempK, PremixedConstants::kStandardPressurePa, false );

				const double dT7 = std::fabs( r64.temperatureK - eq7.temperatureK );
				const double fullEqDelta = eq7.temperatureK - ( ( fi == 0 ) ? ch4FullEq[i] : c3h8FullEq[i] );
				char buf[256];
				std::snprintf( buf, sizeof( buf ), "%s phi=%.2f T0D=%.2f eq7=%.2f dT7=%.3fK (fullEqDelta=%+.1fK) elErr=%.2e hErr=%.2e mErr=%.2e",
					fname, phi, r64.temperatureK, eq7.temperatureK, dT7, fullEqDelta,
					r64.maxElementRelError, r64.enthalpyRelError, r64.maxMassSumError );
				Check( r64.converged, "P0.2 0D reactor converged", buf );
				Check( dT7 <= 15.0, "P0.2 0D T_ad within +-15 K of 7-sp CEA", buf );
				Check( r64.maxElementRelError < 1e-12, "P0.1 0D elemental conservation < 1e-12", buf );
				Check( r64.enthalpyRelError < 1e-12, "P0.1 0D enthalpy conservation < 1e-12", buf );
				Check( r64.maxMassSumError < 1e-13, "P0.1 0D mass sum error < 1e-13", buf );

				if( phi == 1.80 || phi == 2.20 ) {
					const PremixedZeroDResult r32 = PremixedChemistry::RunZeroDReactorHP(
						p, phi, PremixedConstants::kReferenceTempK, PremixedConstants::kStandardPressurePa, true );
					const double cO2_64 = r64.C_kmolPerM3[PremixedStateIndex::kO2];
					const double cO2_32 = r32.C_kmolPerM3[PremixedStateIndex::kO2];
					const double relO2 = std::fabs( cO2_32 - cO2_64 ) / std::max( 1e-30, cO2_64 );
					std::snprintf( buf, sizeof( buf ), "%s phi=%.2f cO2_64=%.4e cO2_32=%.4e relErr=%.4f%%",
						fname, phi, cO2_64, cO2_32, relO2 * 100.0 );
					Check( r32.converged && relO2 < 0.01, "P0.1 fp32 Step 3 equilibrium [O2] < 1%", buf );
				}
			}
		}
	}

	void TestOneDCurvesAndGates()
	{
		std::printf( "[P0.1/P0.3/P0.4/P0.5] 1D planar curves (30 points), counterflow (4 points), fp32/rad/RKC2...\n" );
		const PremixedKineticsParams pCH4  = PremixedKineticsParams::DefaultFor( PremixedFuelKind::Methane );
		const PremixedKineticsParams pC3H8 = PremixedKineticsParams::DefaultFor( PremixedFuelKind::Propane );

		struct JobSpec
		{
			enum Kind { PlanarCH4, PlanarC3H8, CounterflowCH4, CounterflowC3H8, FP32Parity, Radiation, Rkc2Thick } kind;
			size_t idx = 0u;
			double paramA = 0.0;
			double paramB = 0.0;
		};

		std::vector<JobSpec> jobs;
		for( size_t i = 0; i < 15; ++i ) jobs.push_back( { JobSpec::PlanarCH4, i, kRefCH4[i].phi, 0.0 } );
		for( size_t i = 0; i < 15; ++i ) jobs.push_back( { JobSpec::PlanarC3H8, i, kRefC3H8[i].phi, 0.0 } );
		jobs.push_back( { JobSpec::CounterflowCH4,  0,  50.0, kRefCH4CF50K } );
		jobs.push_back( { JobSpec::CounterflowCH4,  1, 200.0, kRefCH4CF200K } );
		jobs.push_back( { JobSpec::CounterflowC3H8, 0,  50.0, kRefC3H8CF50K } );
		jobs.push_back( { JobSpec::CounterflowC3H8, 1, 200.0, kRefC3H8CF200K } );
		// fp32 vs fp64 S_L parity at phi=1.0 and phi=1.6
		jobs.push_back( { JobSpec::FP32Parity, 4, 1.00, 0.0 } );
		jobs.push_back( { JobSpec::FP32Parity, 11, 1.60, 0.0 } );
		// Optically thin HITEMP radiation check at T_u = 300 K
		jobs.push_back( { JobSpec::Radiation, 0, 1.00, 0.0 } );
		// Fixed-stage RKC2 stability at s=5 (F0=1) and s=8 (F0=2, F0=5)
		jobs.push_back( { JobSpec::Rkc2Thick, 0, 2.0, 8.0 } );
		jobs.push_back( { JobSpec::Rkc2Thick, 1, 5.0, 8.0 } );

		std::vector<double> ch4SL( 15, 0.0 );
		std::vector<double> c3h8SL( 15, 0.0 );
		std::vector<double> fp32SL( 2, 0.0 );
		std::vector<double> rkcSL( 2, 0.0 );

		auto makeOneDCfg = []( double phi ) {
			PremixedOneDConfig cfg;
			cfg.phi = phi;
			const bool wide = ( phi >= 1.5 || phi <= 0.70 );
			cfg.domainLengthM = wide ? 0.045 : 0.024;
			cfg.numCells = wide ? 240u : 200u;
			cfg.dtS = wide ? 14e-6 : 7.5e-6;
			cfg.rkcStages = 6u;
			cfg.chemSubsteps = 4u;
			cfg.maxSteps = 8000u;
			return cfg;
		};

		RunBoundedParallel( jobs.size(), 4u, [&]( size_t j ) {
			const JobSpec& spec = jobs[j];
			if( spec.kind == JobSpec::PlanarCH4 || spec.kind == JobSpec::PlanarC3H8 ) {
				const bool isCH4 = ( spec.kind == JobSpec::PlanarCH4 );
				const PremixedKineticsParams& p = isCH4 ? pCH4 : pC3H8;
				const RefPoint& rp = isCH4 ? kRefCH4[spec.idx] : kRefC3H8[spec.idx];
				const PremixedOneDConfig cfg = makeOneDCfg( rp.phi );
				const PremixedOneDResult r = PremixedChemistry::SolveOneDPlanarFlame( p, cfg );
				const double slCm = r.laminarFlameSpeedMPerS * 100.0;
				if( isCH4 ) ch4SL[spec.idx] = slCm; else c3h8SL[spec.idx] = slCm;

				const double tol = ( rp.phi <= 1.50 ) ? std::max( 0.08 * rp.slCmPerS, 2.0 ) : 2.0;
				const double err = std::fabs( slCm - rp.slCmPerS );
				char buf[256];
				std::snprintf( buf, sizeof( buf ), "%s phi=%.2f sim=%.2f ref=%.2f err=%.2f tol=%.2f elErr=%.2e hErr=%.2e mErr=%.2e",
					isCH4 ? "CH4" : "C3H8", rp.phi, slCm, rp.slCmPerS, err, tol,
					r.maxElementRelError, r.maxEnthalpyRelError, r.maxMassSumError );
				Check( std::isfinite( slCm ) && err <= tol, "P0.3 1D S_L within gate", buf );
				Check( r.maxElementRelError < 1e-12, "P0.1 1D elemental conservation < 1e-12", buf );
				Check( r.maxEnthalpyRelError < 1e-12, "P0.1 1D enthalpy conservation < 1e-12", buf );
				Check( r.maxMassSumError < 1e-13, "P0.1 1D mass sum error < 1e-13", buf );
			} else if( spec.kind == JobSpec::CounterflowCH4 || spec.kind == JobSpec::CounterflowC3H8 ) {
				const bool isCH4 = ( spec.kind == JobSpec::CounterflowCH4 );
				const PremixedKineticsParams& p = isCH4 ? pCH4 : pC3H8;
				PremixedCounterflowConfig ccfg;
				ccfg.phiRichFeed = 1.8;
				ccfg.strainRateNominal1PerS = spec.paramA;
				ccfg.numCells = 160u;
				ccfg.dtS = 20e-6;
				ccfg.rkcStages = 5u;
				ccfg.maxSteps = 8000u;
				const PremixedCounterflowResult r = PremixedChemistry::SolveOneDCounterflowDiffusion( p, ccfg );
				const double errK = std::fabs( r.peakTempK - spec.paramB );
				char buf[256];
				std::snprintf( buf, sizeof( buf ), "%s a=%.0f Tpk=%.1f ref=%.1f err=%.1fK Tin=%.1fK",
					isCH4 ? "CH4" : "C3H8", spec.paramA, r.peakTempK, spec.paramB, errK, r.richInletTempK );
				Check( r.peakTempK > r.richInletTempK + 200.0, "P0.4 counterflow burning (no extinction)", buf );
				Check( errK <= 60.0, "P0.4 counterflow T_peak within +-60 K", buf );
			} else if( spec.kind == JobSpec::FP32Parity ) {
				PremixedOneDConfig cfg = makeOneDCfg( spec.paramA );
				cfg.useFP32Rates = true;
				const PremixedOneDResult r = PremixedChemistry::SolveOneDPlanarFlame( pCH4, cfg );
				const size_t slot = ( spec.idx == 4u ) ? 0u : 1u;
				fp32SL[slot] = r.laminarFlameSpeedMPerS * 100.0;
				Check( std::isfinite( fp32SL[slot] ) && fp32SL[slot] > 1.0, "P0.1 fp32 1D S_L finite positive" );
			} else if( spec.kind == JobSpec::Radiation ) {
				PremixedOneDConfig cfg = makeOneDCfg( 1.00 );
				cfg.enableRadiation = true;
				cfg.rkcStages = 5u;
				const PremixedOneDResult r = PremixedChemistry::SolveOneDPlanarFlame( pCH4, cfg );
				char buf[192];
				std::snprintf( buf, sizeof( buf ), "CH4 rad phi=1.00 SL=%.2f Tpk=%.1f Tb=%.1f",
					r.laminarFlameSpeedMPerS * 100.0, r.peakTempK, r.burntTempK );
				Check( std::isfinite( r.laminarFlameSpeedMPerS ) && r.laminarFlameSpeedMPerS > 0.25 &&
					r.burntTempK < r.peakTempK, "P0.3/P0.5 HITEMP radiation + RKC2 s=5 stable cooling", buf );
			} else if( spec.kind == JobSpec::Rkc2Thick ) {
				PremixedOneDConfig cfg;
				cfg.phi = 1.00;
				const double F0 = spec.paramA;
				cfg.domainLengthM = 0.024 * F0;
				cfg.numCells = 200u;
				cfg.dtS = 10e-6 * F0;
				cfg.rkcStages = static_cast<unsigned int>( spec.paramB );
				cfg.chemSubsteps = 4u;
				cfg.thickeningF0 = F0;
				cfg.maxSteps = 8000u;
				const PremixedOneDResult r = PremixedChemistry::SolveOneDPlanarFlame( pCH4, cfg );
				rkcSL[spec.idx] = r.laminarFlameSpeedMPerS * 100.0;
				char buf[192];
				std::snprintf( buf, sizeof( buf ), "RKC2 s=%.0f F0=%.1f SL=%.2f dL=%.3fmm",
					spec.paramB, F0, rkcSL[spec.idx], r.thermalThicknessM * 1000.0 );
				Check( r.converged && std::isfinite( rkcSL[spec.idx] ), "P0.5 RKC2 s=8 thickened flame converged", buf );
			}
		} );

		// Cross-check fp32 vs fp64 S_L parity (< 1%)
		{
			const double rel10 = std::fabs( fp32SL[0] - ch4SL[4] ) / std::max( 1e-6, ch4SL[4] );
			const double rel16 = std::fabs( fp32SL[1] - ch4SL[11] ) / std::max( 1e-6, ch4SL[11] );
			char buf[192];
			std::snprintf( buf, sizeof( buf ), "phi=1.00: %.4f vs %.4f (%.3f%%); phi=1.60: %.4f vs %.4f (%.3f%%)",
				fp32SL[0], ch4SL[4], rel10 * 100.0, fp32SL[1], ch4SL[11], rel16 * 100.0 );
			Check( rel10 < 0.01 && rel16 < 0.01, "P0.1 fp32 vs fp64 1D S_L < 1%", buf );
		}

		// Cross-check RKC2 s=8 static thickening F0=2 & F0=5 invariance vs F0=1 (< 3%)
		{
			const double relF2 = std::fabs( rkcSL[0] - ch4SL[4] ) / std::max( 1e-6, ch4SL[4] );
			const double relF5 = std::fabs( rkcSL[1] - ch4SL[4] ) / std::max( 1e-6, ch4SL[4] );
			char buf[192];
			std::snprintf( buf, sizeof( buf ), "F0=1: %.2f, F0=2 (s=8): %.2f (%.2f%%), F0=5 (s=8): %.2f (%.2f%%)",
				ch4SL[4], rkcSL[0], relF2 * 100.0, rkcSL[1], relF5 * 100.0 );
			Check( relF2 < 0.03 && relF5 < 0.03, "P0.5 RKC2 s=8 thickened S_L invariance < 3%", buf );
		}

		// Print concise summary table
		std::printf( "\n  phi   | CH4 sim  (ref)   | C3H8 sim (ref)\n" );
		std::printf( "  ------+------------------+-----------------\n" );
		for( size_t i = 0; i < 15; ++i ) {
			std::printf( "  %4.2f  | %6.2f (%6.2f) | %6.2f (%6.2f)\n",
				kRefCH4[i].phi, ch4SL[i], kRefCH4[i].slCmPerS, c3h8SL[i], kRefC3H8[i].slCmPerS );
		}
	}
}

int main()
{
	std::printf( "=== PremixedFlame1DTest (Stage P0 Gates) ===\n" );
	TestRecordsAndHelpers();
	TestZeroDAndFP32Equilibrium();
	TestOneDCurvesAndGates();

	std::printf( "\nPremixedFlame1DTest: %d passed, %d failed\n", gPassed, gFailed );
	return ( gFailed == 0 ) ? 0 : 1;
}
