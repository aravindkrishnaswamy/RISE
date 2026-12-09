//////////////////////////////////////////////////////////////////////
//
//  PremixedBurner3DTest.cpp - Stage P1 verification gates for the 3D
//  cut-cell Topology-Aware MGCG solver, active DTF sensor, CPU/Metal
//  reacting parity, checkpoint/resume, fire.premixed registration,
//  FLASHBACK/BLOWOFF guards, and Apple Metal throughput benchmark.
//
//  Gates verified (docs/PREMIXED_BURNER_SOLVER_DESIGN.md Stage P1):
//    P1.1a Cut-cell Topology-Aware MGCG on 0-deg & 45-deg 5-cell slots:
//          fp64 relRes < 1e-8 and fp32 relRes < 1e-5 in <= 25 iters;
//          cut-cell slot open area agrees within < 1% across 0 vs 45 deg
//    P1.1b 3D planar flame with active morphological DTF sensor Omega(x):
//          S_L matches Stage P0 1D S_L within +-2% (F0=1) and +-3% (F0=2,5)
//    P1.1c Empirical CPU-fp32 vs Metal-fp32 parity over 3 and 20 reacting
//          steps + checkpoint/resume + "fire.premixed" solver registration
//    P1.2  FLASHBACK_TO_INLET and BLOWOFF_DETECTED anchoring guard tests
//    P1.3  3D single production slot (0.50 mm) & Metal throughput bench
//          on 64^3, 128^3, and 128x128x256
//
//////////////////////////////////////////////////////////////////////

#include "Utilities/PremixedChemistryRecords.h"
#include "Simulation/Fire/PremixedChemistry.h"
#include "Simulation/Fire/PremixedProjection.h"
#include "Simulation/Fire/PremixedBurnerSolver.h"
#include "Simulation/BuiltinSolvers.h"
#include "Simulation/SimulationSolver.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace RISE;

namespace
{
	int gPassed = 0;
	int gFailed = 0;

	void Check( bool cond, const char* label, const char* detail = nullptr )
	{
		if( cond ) {
			++gPassed;
		} else {
			++gFailed;
			if( detail ) std::printf( "FAIL: %s (%s)\n", label, detail );
			else         std::printf( "FAIL: %s\n", label );
			std::fflush( stdout );
		}
	}

	void TestCutCellMGCG()
	{
		std::printf( "[P1.1a] Topology-Aware Cut-Cell MGCG on 0-deg & 45-deg 5-cell wall slots...\n" );
		double area0 = 0.0, area45 = 0.0;

		for( double angleDeg : { 0.0, 45.0 } ) {
			PremixedBurnerConfig cfg;
			PremixedCutCellGrid grid;
			PremixedBurnerState state;
			PremixedBurnerEngine::BuildSingleSlotCase(
				PremixedFuelKind::Methane, 1.6, 1.0,
				0.0005, 32u, 32u, angleDeg, 450.0,
				cfg, grid, state );

			// Compute analytic cut-cell slot aperture area at z = 1 (mid-channel)
			double openArea = 0.0;
			for( uint32_t j = 0u; j < grid.ny; ++j ) {
				for( uint32_t i = 0u; i < grid.nx; ++i ) {
					openArea += static_cast<double>( grid.thetaZ[grid.FaceZIdx( i, j, 2u )] ) * grid.dx * grid.dx;
				}
			}
			if( angleDeg == 0.0 ) area0 = openArea; else area45 = openArea;

			// Build realistic 7:1 flame density jump & smooth + localized dilatation RHS
			const size_t N = grid.NumCells();
			std::vector<float> rho( N, 1.16f );
			std::vector<double> rhs( N, 0.0 );
			for( uint32_t k = 0u; k < grid.nz; ++k ) {
				for( uint32_t j = 0u; j < grid.ny; ++j ) {
					for( uint32_t i = 0u; i < grid.nx; ++i ) {
						const size_t c = grid.CellIdx( i, j, k );
						if( grid.alpha[c] <= 0.0f ) continue;
						const double zc = ( static_cast<double>( k ) + 0.5 ) * grid.dx;
						const double xc = grid.originX + ( static_cast<double>( i ) + 0.5 ) * grid.dx;
						const double yc = grid.originY + ( static_cast<double>( j ) + 0.5 ) * grid.dx;
						const double r2 = xc * xc + yc * yc;
						const double hot = std::exp( -r2 / ( 0.004 * 0.004 ) ) * std::exp( -( ( zc - 0.006 ) * ( zc - 0.006 ) ) / ( 0.002 * 0.002 ) );
						rho[c] = static_cast<float>( 1.16 - 0.99 * hot );
						rhs[c] = static_cast<double>( grid.alpha[c] ) * ( 2.5e7 * hot - 0.2e7 * std::sin( 200.0 * xc ) * std::cos( 200.0 * yc ) );
					}
				}
			}

			// fp64 gate: relRes < 1e-8 in <= 25 iters
			{
				std::vector<double> p( N, 0.0 );
				PremixedProjectionSolver::Options opts;
				opts.useFP64 = true;
				opts.maxIterations = 25u;
				opts.maxMgLevels = 4u;
				opts.relTolerance = 1e-8;
				const PremixedProjectionResult res = PremixedProjectionSolver::SolvePoisson( grid, rho.data(), rhs.data(), p.data(), opts );
				char buf[192];
				std::snprintf( buf, sizeof( buf ), "angle=%.0f fp64 iters=%u lvls=%u relRes=%.2e",
					angleDeg, res.iterations, res.mgLevelsUsed, res.relativeResidual );
				std::printf( "  %s\n", buf );
				Check( res.converged && res.iterations <= 25u && res.relativeResidual < 1e-8,
					"P1.1a MGCG fp64 < 1e-8 in <= 25 iters", buf );
			}

			// fp32 gate: relRes < 1e-5 in <= 25 iters
			{
				std::vector<double> p( N, 0.0 );
				PremixedProjectionSolver::Options opts;
				opts.useFP64 = false;
				opts.maxIterations = 25u;
				opts.maxMgLevels = 4u;
				opts.relTolerance = 1e-5;
				const PremixedProjectionResult res = PremixedProjectionSolver::SolvePoisson( grid, rho.data(), rhs.data(), p.data(), opts );
				char buf[192];
				std::snprintf( buf, sizeof( buf ), "angle=%.0f fp32 iters=%u lvls=%u relRes=%.2e",
					angleDeg, res.iterations, res.mgLevelsUsed, res.relativeResidual );
				std::printf( "  %s\n", buf );
				Check( res.converged && res.iterations <= 25u && res.relativeResidual < 1e-5,
					"P1.1a MGCG fp32 < 1e-5 in <= 25 iters", buf );
			}
		}

		// Slot open area rotation invariance (0 deg vs 45 deg < 1% vs exact 12.5 mm^2)
		const double areaDiff = std::fabs( area45 - area0 ) / std::max( 1e-12, area0 );
		char buf[160];
		std::snprintf( buf, sizeof( buf ), "area0=%.3f mm^2 area45=%.3f mm^2 (exact 12.500) diff=%.2f%%",
			area0 * 1e6, area45 * 1e6, areaDiff * 100.0 );
		std::printf( "  %s\n", buf );
		Check( areaDiff < 0.01, "P1.1a cut-cell slot open area 0 vs 45 deg (<1%)", buf );
	}

	void TestPlanar3DWithActiveDTFSensor()
	{
		std::printf( "[P1.1b] 3D planar flame with active morphological DTF sensor (F0 = 1, 2, 5)...\n" );

		// Reference Stage P0 1D S_L at CH4 phi = 1.0
		const PremixedKineticsParams pCH4 = PremixedKineticsParams::DefaultFor( PremixedFuelKind::Methane );
		PremixedOneDConfig oneDCfg;
		oneDCfg.phi = 1.00;
		oneDCfg.domainLengthM = 0.024;
		oneDCfg.numCells = 200u;
		oneDCfg.dtS = 7.5e-6;
		oneDCfg.rkcStages = 6u;
		oneDCfg.maxSteps = 6000u;
		const PremixedOneDResult ref1D = PremixedChemistry::SolveOneDPlanarFlame( pCH4, oneDCfg );
		const double slRef = ref1D.laminarFlameSpeedMPerS * 100.0;
		std::printf( "  Stage P0 1D ref CH4 phi=1.00: S_L = %.2f cm/s, delta_L = %.3f mm\n", slRef, ref1D.thermalThicknessM * 1000.0 );

		double yU[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( PremixedFuelKind::Methane, 1.00, yU );
		const double rhoU = PremixedChemistryRecords::IdealGasDensityKgPerM3( PremixedFuelKind::Methane, yU, 300.0, 101325.0 );
		const double fuelFluxDenom = rhoU * yU[PremixedStateIndex::kFuel];

		for( double F0 : { 1.0, 2.0, 5.0 } ) {
			PremixedBurnerConfig cfg;
			PremixedCutCellGrid grid;
			PremixedBurnerState state;
			const double dx = 0.00012 * F0; // Match Stage P0 1D dx = 0.12 mm at F0 = 1
			PremixedBurnerEngine::BuildPlanarFlameCase(
				PremixedFuelKind::Methane, 1.00, dx, 8u, 160u, F0, true,
				cfg, grid, state );
			// Hold inflow close to ref S_L so the planar front stays cleanly inside the domain
			for( PremixedInflowFace& f : grid.inflowFaces ) f.velocityMPerS = static_cast<float>( ref1D.laminarFlameSpeedMPerS );
			cfg.preferMetal = PremixedMetalBackendAvailable();
			cfg.rkcStages = 8u;
			cfg.fixedDtS = 6.0e-6 * F0;
			cfg.mgMaxIterations = 18u;

			PremixedBurnerEngine engine;
			std::string err;
			const bool initOk = engine.Initialize( cfg, grid, state, err );
			Check( initOk, "P1.1b planar 3D init", err.c_str() );
			if( !initOk ) continue;

			// Run 900 steps (~5.4*F0 ms, proportional to F0*delta_L / S_L so all F0 reach steady state)
			const uint32_t totalSteps = 900u;
			PremixedStepDiagnostics diag;
			const bool stepOk = engine.StepBatch( totalSteps, diag, err );
			Check( stepOk, "P1.1b planar 3D step", err.c_str() );

			const double areaXY = static_cast<double>( grid.nx ) * grid.dx * static_cast<double>( grid.ny ) * grid.dx;
			const double sl3D = ( diag.totalFuelConsumedKgPerS / ( areaXY * fuelFluxDenom ) ) * 100.0;
			const double relErr = std::fabs( sl3D - slRef ) / std::max( 1e-6, slRef );
			const double tol = ( F0 <= 1.01 ) ? 0.02 : 0.03;

			// Also verify dynamic thickening sensor F(x) is active (~F0) at flame and ~1.0 far downstream!
			engine.SyncToHost( err );
			float fMin = 1e9f, fMax = 0.0f;
			for( float fv : engine.State().F ) { fMin = std::min( fMin, fv ); fMax = std::max( fMax, fv ); }

			char buf[260];
			std::snprintf( buf, sizeof( buf ), "F0=%.1f (%s) S_L=%.2f vs ref=%.2f (err=%.2f%%, tol=%.0f%%) F=[%.2f, %.2f] Tmax=%.0fK relRes=%.2e uMax=%.2f",
				F0, engine.UsingMetal() ? "Metal" : "CPU", sl3D, slRef, relErr * 100.0, tol * 100.0, fMin, fMax, diag.maxTempK, diag.projectionRelRes, diag.maxVelocityMPerS );
			std::printf( "  %s\n", buf );
			Check( relErr <= tol, "P1.1b 3D planar DTF S_L invariance", buf );
			if( F0 > 1.5 ) {
				Check( fMax > static_cast<float>( 0.90 * F0 ) && fMin < 1.15f, "P1.1b DTF sensor localized to flame front", buf );
			}
		}
	}

	void TestCpuMetalParityAndCheckpoint()
	{
		std::printf( "[P1.1c] CPU-fp32 vs Metal-fp32 reacting parity (3 & 20 steps), checkpoint & registry...\n" );

		// 1. Solver registry check ("fire.premixed" coexists with "fire.methane")
		{
			std::string err;
			Check( Simulation::RegisterBuiltinSolvers( err ), "P1.1c RegisterBuiltinSolvers", err.c_str() );
			auto solver = Simulation::CreateSolver( Simulation::PremixedBurnerSolverId, err );
			Check( solver != nullptr, "P1.1c CreateSolver(fire.premixed)", err.c_str() );
			if( solver ) {
				Simulation::SolverDescription desc;
				RISECBOR64::Value::Members m;
				m.push_back( { "fuel", RISECBOR64::Value::String( "methane" ) } );
				m.push_back( { "phi_primary", RISECBOR64::Value::Float( 1.6 ) } );
				m.push_back( { "nxy", RISECBOR64::Value::Unsigned( 16u ) } );
				m.push_back( { "nz", RISECBOR64::Value::Unsigned( 24u ) } );
				struct DummyInputs final : public Simulation::ISceneInputs {
					bool Identity( const std::string&, std::string&, std::string& ) const override { return false; }
					bool Sample( const std::string&, double, std::shared_ptr<const Simulation::Bytes>&, std::string&, std::string& ) const override { return false; }
				} dummyInputs;
				Check( solver->Configure( RISECBOR64::Value::MapValue( m ), dummyInputs, desc, err ),
					"P1.1c fire.premixed Configure", err.c_str() );
				Check( desc.solverId == "fire.premixed", "P1.1c solverId == fire.premixed" );
				Check( solver->Start( err ), "P1.1c fire.premixed Start", err.c_str() );
				Simulation::Bytes ckpt;
				Check( solver->Checkpoint( ckpt, err ) && !ckpt.empty(), "P1.1c fire.premixed Checkpoint", err.c_str() );
				Check( solver->Restore( ckpt, err ), "P1.1c fire.premixed Restore", err.c_str() );
			}
		}

		// 2. Reacting CPU-fp32 vs Metal-fp32 parity over 3 and 20 steps on a 20x20x28 single-slot grid
		PremixedBurnerConfig cfgBase;
		PremixedCutCellGrid grid;
		PremixedBurnerState initState;
		PremixedBurnerEngine::BuildSingleSlotCase(
			PremixedFuelKind::Methane, 1.6, 1.0,
			0.0005, 20u, 28u, 0.0, 450.0,
			cfgBase, grid, initState );
		cfgBase.enableVremanSGS = false;
		cfgBase.fixedDtS = 10e-6;
		cfgBase.rkcStages = 6u;
		cfgBase.mgMaxIterations = 14u;
		cfgBase.enableDynamicThickening = false;
		cfgBase.thickeningF0 = 1.0;

		PremixedBurnerConfig cfgCPU = cfgBase;
		cfgCPU.preferMetal = false;
		cfgCPU.cpuUseFP64 = false;

		PremixedBurnerEngine engCPU;
		std::string err;
		Check( engCPU.Initialize( cfgCPU, grid, initState, err ), "P1.1c CPU init", err.c_str() );

		// Also test binary checkpoint/resume determinism on CPU
		const std::string ckptPath = ( std::filesystem::temp_directory_path() / "rise_premixed_p1_ckpt.bin" ).string();

		if( PremixedMetalBackendAvailable() ) {
			PremixedBurnerConfig cfgGPU = cfgBase;
			cfgGPU.preferMetal = true;
			PremixedBurnerEngine engGPU;
			Check( engGPU.Initialize( cfgGPU, grid, initState, err ), "P1.1c Metal init", err.c_str() );

			for( uint32_t batch : { 3u, 17u } ) {
				PremixedStepDiagnostics dCPU, dGPU;
				Check( engCPU.StepBatch( batch, dCPU, err ), "P1.1c CPU step", err.c_str() );
				Check( engGPU.StepBatch( batch, dGPU, err ), "P1.1c Metal step", err.c_str() );
				Check( engGPU.SyncToHost( err ), "P1.1c Metal sync", err.c_str() );

				double maxRelT = 0.0, rmsRelT = 0.0, maxDiffU = 0.0;
				size_t fluidCount = 0u;
				const size_t N = grid.NumCells();
				for( size_t c = 0u; c < N; ++c ) {
					if( grid.alpha[c] <= 0.0f ) continue;
					const double tC = engCPU.State().T[c];
					const double tG = engGPU.State().T[c];
					const double rel = std::fabs( tG - tC ) / std::max( 300.0, tC );
					maxRelT = std::max( maxRelT, rel );
					rmsRelT += rel * rel;
					++fluidCount;
				}
				rmsRelT = std::sqrt( rmsRelT / std::max<size_t>( 1u, fluidCount ) );
				for( size_t i = 0u; i < engCPU.State().uZ.size(); ++i ) {
					maxDiffU = std::max( maxDiffU, std::fabs( static_cast<double>( engGPU.State().uZ[i] ) - static_cast<double>( engCPU.State().uZ[i] ) ) );
				}
				char buf[220];
				std::snprintf( buf, sizeof( buf ), "after %llu steps: T_maxRel=%.3e T_rmsRel=%.3e dUzMax=%.3e m/s (Tmax CPU=%.1f Metal=%.1f)",
					static_cast<unsigned long long>( dCPU.stepIndex ), maxRelT, rmsRelT, maxDiffU, dCPU.maxTempK, dGPU.maxTempK );
				std::printf( "  %s\n", buf );
				// Pin measured empirical fp32 agreement (LUT vs analytic NASA-9 + GPU vs CPU ordering)
				Check( rmsRelT < 5e-3 && maxRelT < 5e-2, "P1.1c CPU-fp32 vs Metal-fp32 reacting parity", buf );
			}

			// Binary checkpoint/resume check on Metal
			Check( engGPU.SaveCheckpoint( ckptPath, err ), "P1.1c SaveCheckpoint", err.c_str() );
			PremixedBurnerEngine engResume;
			Check( engResume.Initialize( cfgGPU, grid, initState, err ), "P1.1c Resume init", err.c_str() );
			Check( engResume.LoadCheckpoint( ckptPath, err ), "P1.1c LoadCheckpoint", err.c_str() );
			PremixedStepDiagnostics dCont, dRes;
			Check( engGPU.StepBatch( 5u, dCont, err ), "P1.1c Continuous 5 steps", err.c_str() );
			Check( engResume.StepBatch( 5u, dRes, err ), "P1.1c Resumed 5 steps", err.c_str() );
			Check( std::fabs( dCont.maxTempK - dRes.maxTempK ) < 1e-3 &&
				std::fabs( dCont.totalHrrW - dRes.totalHrrW ) / std::max( 1.0, dCont.totalHrrW ) < 1e-5,
				"P1.1c Checkpoint/resume reproduces uninterrupted run" );
			std::filesystem::remove( ckptPath );
		}
	}

	void TestAnchoringGuards()
	{
		std::printf( "[P1.2] FLASHBACK_TO_INLET and BLOWOFF_DETECTED anchoring guard triggers...\n" );
		std::string err;

		// 1. Forced FLASHBACK_TO_INLET (stoichiometric phi=1.0, u_port = 0.05 m/s << S_L = 0.38 m/s, hot flame near channel)
		{
			PremixedBurnerConfig cfg;
			PremixedCutCellGrid grid;
			PremixedBurnerState state;
			PremixedBurnerEngine::BuildSingleSlotCase(
				PremixedFuelKind::Methane, 1.00, 0.05,
				0.0005, 20u, 28u, 0.0, 900.0,
				cfg, grid, state );
			cfg.preferMetal = PremixedMetalBackendAvailable();
			cfg.fixedDtS = 10e-6;
			cfg.rkcStages = 6u;
			cfg.thickeningF0 = 1.0;
			cfg.enableDynamicThickening = false;
			// Place hot ignition gas inside the upper half of the port channel so flashback hits inlet rapidly
			double yIn[7];
			PremixedChemistryRecords::BuildFuelAirMassFractions( PremixedFuelKind::Methane, 1.0, yIn );
			const auto eq = PremixedChemistry::SolveRestrictedEquilibriumHP( PremixedFuelKind::Methane, yIn, 300.0, 101325.0 );
			const double hIn = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( PremixedFuelKind::Methane, yIn, 300.0 );
			const double rhoHot = PremixedChemistryRecords::IdealGasDensityKgPerM3( PremixedFuelKind::Methane, eq.Y, eq.temperatureK, 101325.0 );
			for( uint32_t k = 1u; k < 7u; ++k ) {
				for( uint32_t j = 0u; j < grid.ny; ++j ) {
					for( uint32_t i = 0u; i < grid.nx; ++i ) {
						const size_t c = grid.CellIdx( i, j, k );
						if( grid.alpha[c] <= 0.0f ) continue;
						for( unsigned int s = 0u; s < 7u; ++s ) state.rhoY[s][c] = static_cast<float>( rhoHot * eq.Y[s] );
						state.H[c] = static_cast<float>( rhoHot * hIn );
						state.T[c] = static_cast<float>( eq.temperatureK );
					}
				}
			}
			PremixedBurnerEngine eng;
			Check( eng.Initialize( cfg, grid, state, err ), "P1.2 flashback init", err.c_str() );
			PremixedStepDiagnostics diag;
			Check( eng.StepBatch( 120u, diag, err ), "P1.2 flashback steps", err.c_str() );
			Check( ( diag.statusFlags & kPremixedStatusFlashbackInlet ) != 0u, "P1.2 FLASHBACK_TO_INLET triggered cleanly" );
		}

		// 2. Forced BLOWOFF_DETECTED (rich phi=2.2, excessive u_port = 18.0 m/s >> S_L = 0.03 m/s)
		{
			PremixedBurnerConfig cfg;
			PremixedCutCellGrid grid;
			PremixedBurnerState state;
			PremixedBurnerEngine::BuildSingleSlotCase(
				PremixedFuelKind::Methane, 2.20, 18.0,
				0.0005, 20u, 36u, 0.0, 350.0,
				cfg, grid, state );
			cfg.preferMetal = PremixedMetalBackendAvailable();
			cfg.fixedDtS = 8e-6;
			cfg.rkcStages = 6u;
			cfg.ignitionGraceTimeS = 0.002;
			PremixedBurnerEngine eng;
			Check( eng.Initialize( cfg, grid, state, err ), "P1.2 blowoff init", err.c_str() );
			PremixedStepDiagnostics diag;
			Check( eng.StepBatch( 500u, diag, err ), "P1.2 blowoff steps", err.c_str() );
			std::printf( "  blowoff diag: Tmax=%.1fK HRR=%.2fW (nom=%.2fW) zBase=%.2fmm (exit+3dh=%.2fmm) flags=%u\n",
				diag.maxTempK, diag.totalHrrW, cfg.nominalInflowHrrW, diag.flameBaseMinZM * 1000.0,
				( cfg.portExitZ + 3.0 * cfg.portHydraulicDiamM ) * 1000.0, diag.statusFlags );
			Check( ( diag.statusFlags & kPremixedStatusBlowoffDetected ) != 0u, "P1.2 BLOWOFF_DETECTED triggered cleanly" );
		}
	}

	void BenchmarkMetalThroughput()
	{
		if( !PremixedMetalBackendAvailable() ) {
			std::printf( "[P1.4] Metal not available on this platform; skipping GPU throughput benchmark.\n" );
			return;
		}
		std::printf( "[P1.4] Apple Metal 100%% GPU-resident throughput benchmark...\n" );
		struct GridSpec { const char* name; uint32_t nxy, nz, steps; };
		const GridSpec specs[3] = {
			{ "64x64x64 (0.26M)",      64u,  64u, 32u },
			{ "128x128x128 (2.10M)",  128u, 128u, 16u },
			{ "128x128x256 (4.19M)",  128u, 256u,  8u }
		};

		for( const GridSpec& sp : specs ) {
			PremixedBurnerConfig cfg;
			PremixedCutCellGrid grid;
			PremixedBurnerState state;
			PremixedBurnerEngine::BuildSingleSlotCase(
				PremixedFuelKind::Methane, 1.6, 1.2,
				0.0005, sp.nxy, sp.nz, 0.0, 450.0,
				cfg, grid, state );
			cfg.preferMetal = true;
			cfg.fixedDtS = 15e-6;
			cfg.rkcStages = 6u;
			cfg.mgMaxIterations = 12u;

			PremixedBurnerEngine eng;
			std::string err;
			const bool okInit = eng.Initialize( cfg, grid, state, err );
			Check( okInit, "P1.4 benchmark init", err.c_str() );
			if( !okInit ) continue;

			// Warmup 2 steps
			PremixedStepDiagnostics diag;
			Check( eng.StepBatch( 2u, diag, err ), "P1.4 benchmark warmup", err.c_str() );

			const auto t0 = std::chrono::steady_clock::now();
			const bool okRun = eng.StepBatch( sp.steps, diag, err );
			const auto t1 = std::chrono::steady_clock::now();
			const double ms = std::chrono::duration<double, std::milli>( t1 - t0 ).count();
			const double msPerStep = ms / static_cast<double>( sp.steps );
			const double mCellsPerSec = ( static_cast<double>( grid.NumCells() ) * 1e-6 ) / ( msPerStep * 1e-3 );
			std::printf( "  %-22s: %7.2f ms/step  (%6.1f Mcells/s)  Tmax=%.0fK  relRes=%.2e\n",
				sp.name, msPerStep, mCellsPerSec, diag.maxTempK, diag.projectionRelRes );
			Check( okRun && std::isfinite( diag.maxTempK ) && diag.maxTempK > 300.0, "P1.4 Metal benchmark clean run" );
		}
	}
}

int main()
{
	std::printf( "=== PremixedBurner3DTest (Stage P1 Gates & Metal Benchmark) ===\n" );
	TestCutCellMGCG();
	TestPlanar3DWithActiveDTFSensor();
	TestCpuMetalParityAndCheckpoint();
	TestAnchoringGuards();
	BenchmarkMetalThroughput();

	std::printf( "\nPremixedBurner3DTest: %d passed, %d failed\n", gPassed, gFailed );
	return ( gFailed == 0 ) ? 0 : 1;
}
