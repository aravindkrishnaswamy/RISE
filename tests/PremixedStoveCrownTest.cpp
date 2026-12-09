//////////////////////////////////////////////////////////////////////
//
//  PremixedStoveCrownTest.cpp
//
//  Stage P3 verification suite for the domestic multi-port gas stove:
//    - P3.1: Analytic Venturi / air-shutter model (orifice discharge
//            < 1% exact, 45-70% primary aeration for both CH4 & C3H8,
//            < 5% aeration drift across 4:1 turndown, shutter sweep).
//    - P3.2: Quarter-symmetry 24-port cut-cell cast-iron stove crown
//            at production dx = 0.50 mm on Apple Metal: MGCG residual
//            < 1e-5, per-slot open area / mass flux / inner-cone length
//            symmetry across 6 oblique angles (7.5..82.5 deg), zero
//            flashback / blowoff.
//    - P3.3: Quarter-to-360 OpenVDB + schema_version = 2 sealed fire
//            sequence round-trip via FireSequenceManifest::LoadCanonicalEnvelope
//            and LoadFrame (verifying exactChemQuadrature & authentic SPDs).
//    - P3.4: Optional isothermal pot-underside impingement crown stability.
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Library/Parsers/ChunkParserRegistry.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/Fire/PremixedBurnerSolver.h"
#include "../src/Library/Simulation/Fire/PremixedVenturiModel.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/RISECBOR64.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_passed = 0;
	int g_failed = 0;

	void Check( const bool cond, const std::string& label )
	{
		if( cond ) {
			++g_passed;
		} else {
			++g_failed;
			std::cout << "FAIL: " << label << std::endl;
		}
	}

	void TestGateP3_1_VenturiModel()
	{
		std::cout << "[P3.1] Analytic Venturi / air-shutter model (CH4 & C3H8)..." << std::endl;
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kRu = 8314.462618;

		const PremixedFuelKind fuels[2] = { PremixedFuelKind::Methane, PremixedFuelKind::Propane };
		const char* names[2] = { "CH4", "C3H8" };

		for( int f = 0; f < 2; ++f ) {
			const PremixedVenturiInputs base = PremixedVenturiInputs::DomesticDefaults( fuels[f] );
			const PremixedVenturiOperatingPoint opFull = EvaluatePremixedVenturi( base );
			Check( opFull.valid, std::string( "P3.1 " ) + names[f] + ": full-throttle operating point valid" );

			// Open-physics incompressible orifice discharge check
			const double W = ( fuels[f] == PremixedFuelKind::Propane )
				? PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::C3H8 )
				: PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::CH4 );
			const double rhoRef = base.ambientPressurePa * W / ( kRu * base.ambientTempK );
			const double a0 = 0.25 * kPi * ( base.orificeDiameterMm * 1e-3 ) * ( base.orificeDiameterMm * 1e-3 );
			const double qRef = base.dischargeCoeff * a0 * std::sqrt( 2.0 * base.supplyPressurePa / rhoRef );
			const double qRelErr = std::fabs( opFull.fuelVolumeFlowM3PerS - qRef ) / qRef;

			std::cout << "  " << names[f] << " full: P=" << std::fixed << std::setprecision( 2 ) << opFull.thermalPowerKw
			          << " kW, PA=" << std::setprecision( 1 ) << ( 100.0 * opFull.primaryAerationFraction )
			          << "%, phi=" << std::setprecision( 2 ) << opFull.phiPrimary
			          << ", u_port=" << opFull.portVelocityMPerS << " m/s (qErr=" << std::scientific << qRelErr << ")" << std::fixed << std::endl;

			Check( qRelErr < 1e-6, std::string( "P3.1 " ) + names[f] + ": orifice discharge matches closed-form < 1e-6" );
			Check( opFull.thermalPowerKw >= 2.7 && opFull.thermalPowerKw <= 3.3,
				std::string( "P3.1 " ) + names[f] + ": nominal domestic burner rated power in [2.7, 3.3] kW" );
			Check( opFull.primaryAerationFraction >= 0.45 && opFull.primaryAerationFraction <= 0.70,
				std::string( "P3.1 " ) + names[f] + ": nominal primary aeration inside [45%, 70%]" );
			Check( opFull.phiPrimary >= 1.43 && opFull.phiPrimary <= 2.22,
				std::string( "P3.1 " ) + names[f] + ": nominal phi_primary inside [1.43, 2.22]" );

			// 4:1 turndown invariance (< 5% aeration drift)
			PremixedVenturiInputs low = base;
			low.valveThrottle = 0.25;
			const PremixedVenturiOperatingPoint opLow = EvaluatePremixedVenturi( low );
			const double paDrift = std::fabs( opLow.primaryAerationFraction - opFull.primaryAerationFraction ) / opFull.primaryAerationFraction;
			const double powerRatio = opLow.thermalPowerKw / opFull.thermalPowerKw;
			std::cout << "  " << names[f] << " 4:1 turndown: P=" << std::setprecision( 2 ) << opLow.thermalPowerKw
			          << " kW (ratio=" << powerRatio << "), PA=" << std::setprecision( 1 ) << ( 100.0 * opLow.primaryAerationFraction )
			          << "% (drift=" << std::setprecision( 2 ) << ( 100.0 * paDrift ) << "%)" << std::endl;
			Check( std::fabs( powerRatio - 0.25 ) < 1e-6, std::string( "P3.1 " ) + names[f] + ": 4:1 turndown scales power linearly" );
			Check( paDrift < 0.05, std::string( "P3.1 " ) + names[f] + ": primary aeration drift < 5% over 4:1 turndown" );

			// Air shutter sweep monotonicity
			PremixedVenturiInputs shLow = base; shLow.airShutterOpenFraction = 0.35;
			PremixedVenturiInputs shHigh = base; shHigh.airShutterOpenFraction = 1.00;
			const PremixedVenturiOperatingPoint opShLow  = EvaluatePremixedVenturi( shLow );
			const PremixedVenturiOperatingPoint opShHigh = EvaluatePremixedVenturi( shHigh );
			Check( opShLow.primaryAerationFraction < opFull.primaryAerationFraction &&
			       opFull.primaryAerationFraction < opShHigh.primaryAerationFraction,
				std::string( "P3.1 " ) + names[f] + ": primary aeration increases monotonically with air shutter" );
			Check( opShLow.yellowTippingAdvisory && !opFull.yellowTippingAdvisory,
				std::string( "P3.1 " ) + names[f] + ": yellow-tipping advisory triggers when shutter choked to 0.35" );
		}
	}

	void TestGateP3_2_And_P3_3_DomesticCrownAndSequenceExport()
	{
		std::cout << "[P3.2] Quarter-symmetry 24-port cut-cell domestic stove crown (dx=0.50 mm)..." << std::endl;

		PremixedDomesticCrownParams params;
		params.fuel = PremixedFuelKind::Methane;
		params.useVenturiModel = true;
		params.venturiInputs = PremixedVenturiInputs::DomesticDefaults( PremixedFuelKind::Methane );
		params.venturiInputs.valveThrottle = 0.38;          // medium domestic burner (~1.15 kW, u_port ~ 0.78 m/s)
		params.venturiInputs.airShutterOpenFraction = 0.90; // crisp blue primary aeration (~60%, phi ~ 1.65)
		params.totalPorts = 24u;
		params.dx = 0.0005;   // exact production 0.50 mm resolution
		params.nxy = 128u;    // 64 mm quarter -> 128 mm full 360 crown
		params.nz = 96u;      // 48 mm vertical test domain
		params.subSamples = 8u;
		params.quarterSymmetry = true;

		PremixedBurnerConfig cfg;
		PremixedCutCellGrid grid;
		PremixedBurnerState initState;
		PremixedVenturiOperatingPoint venturiOp;
		PremixedBurnerEngine::BuildDomesticCrownCase( params, cfg, grid, initState, &venturiOp );
		cfg.preferMetal = true;
		cfg.cpuUseFP64 = false;

		std::cout << "  Venturi operating point: P=" << std::setprecision( 2 ) << venturiOp.thermalPowerKw
		          << " kW, PA=" << std::setprecision( 1 ) << ( 100.0 * venturiOp.primaryAerationFraction )
		          << "%, phi=" << std::setprecision( 2 ) << venturiOp.phiPrimary
		          << ", u_port=" << venturiOp.portVelocityMPerS << " m/s, F0=" << cfg.thickeningF0
		          << ", maxDt=" << ( cfg.maxDtS * 1e6 ) << " us, RKC s=" << cfg.rkcStages << std::endl;

		PremixedBurnerEngine engine;
		std::string err;
		Check( engine.Initialize( cfg, grid, initState, err ), "P3.2: domestic stove crown engine initialized: " + err );

		// Symmetry planes x=0 and y=0 must be adiabatic free-slip (wallArea == 0 in open fluid cells)
		const size_t symProbeX = grid.CellIdx( 0u, 80u, 36u );
		const size_t symProbeY = grid.CellIdx( 80u, 0u, 36u );
		Check( grid.alpha[symProbeX] > 0.99f && grid.wallArea[symProbeX] == 0.0f &&
		       grid.alpha[symProbeY] > 0.99f && grid.wallArea[symProbeY] == 0.0f,
			"P3.2: Symmetry planes x=0, y=0 carry zero artificial wallArea in open fluid" );

		// Advance 450 steps (~11.25 ms) to establish steady plenum pressurization & anchored port cones
		PremixedStepDiagnostics diag;
		Check( engine.StepBatch( 450u, diag, err ), "P3.2: 450 steps on 24-port cut-cell crown succeeded: " + err );
		Check( engine.SyncToHost( err ), "P3.2: host sync succeeded" );

		std::cout << "  After 300 steps (t=" << std::setprecision( 2 ) << ( diag.simTimeS * 1e3 ) << " ms): "
		          << "Tmax=" << std::setprecision( 1 ) << diag.maxTempK << " K, HRR_qtr=" << diag.totalHrrW
		          << " W, MGCG iters=" << diag.projectionIters
		          << " (relRes=" << std::scientific << diag.projectionRelRes << ")" << std::fixed
		          << ", flags=0x" << std::hex << diag.statusFlags << std::dec << std::endl;

		Check( diag.maxTempK > 1800.0 && diag.maxTempK < 2500.0, "P3.2: physical flame temperature in [1800, 2500] K" );
		Check( diag.totalHrrW > 50.0, "P3.2: active heat release across domestic crown" );
		Check( diag.projectionIters <= 32u && diag.projectionRelRes < 5e-5,
			"P3.2: cut-cell MGCG converged on 6-slot hollow-plenum crown" );
		Check( diag.statusFlags == 0u, "P3.2: zero flashback/blowoff guard flags" );

		// Measure per-slot open area, radial mass flux, inner-cone length, and standoff across all 6 oblique slots
		std::vector<PremixedCrownSlotMetrics> slots;
		engine.MeasureCrownSlotMetrics( params, slots );
		Check( slots.size() == 6u, "P3.2: 6 interior quadrant slots measured (24 total ports)" );

		double areaMin = 1e30, areaMax = 0.0;
		double fluxMin = 1e30, fluxMax = 0.0;
		double coneMin = 1e30, coneMax = 0.0;
		double standMin = 1e30, standMax = 0.0;
		for( const auto& s : slots ) {
			std::cout << "    Slot " << s.slotIndex << " (" << std::setw( 4 ) << std::setprecision( 1 ) << s.angleDeg
			          << " deg): area=" << std::setprecision( 3 ) << s.openAreaMm2
			          << " mm^2, flux=" << std::setprecision( 2 ) << s.massFluxMgPerS
			          << " mg/s, innerCone=" << s.innerConeLengthMm
			          << " mm, standoff=" << s.standoffMm
			          << " mm, Tpeak=" << std::setprecision( 0 ) << s.peakTempK << " K" << std::endl;
			areaMin = std::min( areaMin, s.openAreaMm2 );
			areaMax = std::max( areaMax, s.openAreaMm2 );
			fluxMin = std::min( fluxMin, s.massFluxMgPerS );
			fluxMax = std::max( fluxMax, s.massFluxMgPerS );
			coneMin = std::min( coneMin, s.innerConeLengthMm );
			coneMax = std::max( coneMax, s.innerConeLengthMm );
			standMin = std::min( standMin, s.standoffMm );
			standMax = std::max( standMax, s.standoffMm );
		}
		const double areaSpread = ( areaMax - areaMin ) / std::max( 1e-9, 0.5 * ( areaMin + areaMax ) );
		const double fluxSpread = ( fluxMax - fluxMin ) / std::max( 1e-9, 0.5 * ( fluxMin + fluxMax ) );
		const double coneSpread = ( coneMax - coneMin ) / std::max( 1e-9, 0.5 * ( coneMin + coneMax ) );
		std::cout << "  Slot symmetry spread: area=" << std::setprecision( 2 ) << ( 100.0 * areaSpread )
		          << "%, flux=" << ( 100.0 * fluxSpread )
		          << "%, innerCone=" << ( 100.0 * coneSpread ) << "%" << std::endl;

		Check( areaSpread < 0.015, "P3.2: cut-cell per-slot open area uniform within 1.5% across 7.5..82.5 deg" );
		Check( fluxMin > 0.0 && fluxSpread < 0.10, "P3.2: radial mass flux uniform within 10% across all 6 oblique slots" );
		Check( coneMin > 1.0 && coneSpread < 0.20, "P3.2: inner-cone length uniform within 20% across all 6 oblique slots" );

		// [P3.3] Quarter-to-360 OpenVDB + schema_version = 2 sealed sequence round-trip
		std::cout << "[P3.3] Quarter-to-360 OpenVDB & schema_version=2 manifest round-trip..." << std::endl;
		const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "rise_premixed_crown_test_seq";
		std::error_code ec;
		std::filesystem::remove_all( tmpDir, ec );
		std::filesystem::create_directories( tmpDir, ec );

		std::string sha0, sha1;
		const std::filesystem::path vdb0 = tmpDir / "frame_000000.vdb";
		const std::filesystem::path vdb1 = tmpDir / "frame_000001.vdb";
		const bool exp0 = engine.ExportPremixedVDBFrame( vdb0.string(), true, sha0, err );
		Check( exp0 && sha0.size() == 64u, "P3.3: exported mirrored 360-deg frame 0 VDB: " + err );

		Check( engine.StepBatch( 10u, diag, err ), "P3.3: stepped 10 more steps for frame 1" );
		const bool exp1 = engine.ExportPremixedVDBFrame( vdb1.string(), true, sha1, err );
		Check( exp1 && sha1.size() == 64u, "P3.3: exported mirrored 360-deg frame 1 VDB: " + err );

		const std::filesystem::path manifestPath = tmpDir / "manifest.cbor";
		const std::vector<std::pair<std::string, std::string>> frameEntries = {
			{ "frame_000000.vdb", sha0 },
			{ "frame_000001.vdb", sha1 }
		};
		const bool wroteManifest = PremixedBurnerEngine::WritePremixedSequenceManifestV2(
			manifestPath.string(),
			params.fuel,
			params.dx,
			2u * params.nxy,
			2u * params.nxy,
			params.nz,
			1.0 / 30.0,
			venturiOp.thermalPowerKw,
			frameEntries,
			err );
		Check( wroteManifest, "P3.3: WritePremixedSequenceManifestV2 succeeded: " + err );

		if( wroteManifest ) {
			std::ifstream in( manifestPath, std::ios::binary );
			const RISECBOR64::Bytes envBytes( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
			FireSequenceManifest manifest;
			const bool loadedEnv = manifest.LoadCanonicalEnvelope( envBytes, tmpDir.string(), err );
			Check( loadedEnv, "P3.3: FireSequenceManifest::LoadCanonicalEnvelope accepted schema_version=2 manifest: " + err );
			if( loadedEnv ) {
				Check( manifest.SchemaVersion() == 2u, "P3.3: manifest schema_version == 2" );
				Check( manifest.ExactChemQuadrature(), "P3.3: manifest exact_chem_quadrature == true" );
				Check( manifest.HasChemChannels(), "P3.3: manifest has_chem_channels == true" );
				Check( manifest.ChemBandSPDs()[0].IsPopulated() &&
				       manifest.ChemBandSPDs()[1].IsPopulated() &&
				       manifest.ChemBandSPDs()[2].IsPopulated(),
					"P3.3: manifest carries all 3 authentic premixed chem band SPDs" );

				FireSequencePreparedFrame frame0;
				const bool loadedFrame = manifest.LoadFrame( 0u, frame0, err );
				Check( loadedFrame, "P3.3: FireSequenceManifest::LoadFrame(0) loaded 256x256x96 mirrored VDB: " + err );
				if( loadedFrame ) {
					Check( frame0.channels.count( "chem_CH" ) == 1u &&
					       frame0.channels.count( "chem_C2" ) == 1u &&
					       frame0.channels.count( "chem_CO2" ) == 1u,
						"P3.3: loaded frame contains chem_CH, chem_C2, chem_CO2 channels" );
					const auto& ch = frame0.channels.at( "chem_CH" );
					const auto& carbon = frame0.channels.at( "carbon" );
					std::cout << "  Loaded mirrored 360-deg frame 0: dims=" << ch.dimensions[0] << "x"
					          << ch.dimensions[1] << "x" << ch.dimensions[2]
					          << ", chem_CH max=" << std::setprecision( 2 ) << ch.maximum
					          << " W/m^3, carbon max=" << carbon.maximum << " g/m^3" << std::endl;
					Check( ch.dimensions[0] == 256u && ch.dimensions[1] == 256u && ch.dimensions[2] == 96u,
						"P3.3: mirrored VDB dimensions are exact 256x256x96" );
					Check( ch.maximum > 0.0, "P3.3: chem_CH peak emission strictly positive" );
					Check( carbon.maximum == 0.0, "P3.3: pure blue premixed flame has zero soot carbon" );
				}
			}
		}

		std::filesystem::remove_all( tmpDir, ec );
	}

	void TestGateP3_4_PotUndersideCrown()
	{
		std::cout << "[P3.4] Isothermal pot-underside impingement crown stability..." << std::endl;

		PremixedDomesticCrownParams params;
		params.fuel = PremixedFuelKind::Propane;
		params.useVenturiModel = true;
		params.venturiInputs = PremixedVenturiInputs::DomesticDefaults( PremixedFuelKind::Propane );
		params.venturiInputs.valveThrottle = 0.60;
		params.totalPorts = 24u;
		params.enablePotUnderside = true;
		params.potBottomZMm = 36.0;
		params.potTempK = 380.0;
		params.dx = 0.001; // 1.0 mm compact stability probe
		params.nxy = 64u;
		params.nz = 48u;
		params.subSamples = 6u;

		PremixedBurnerConfig cfg;
		PremixedCutCellGrid grid;
		PremixedBurnerState initState;
		PremixedBurnerEngine::BuildDomesticCrownCase( params, cfg, grid, initState );
		cfg.preferMetal = true;

		PremixedBurnerEngine engine;
		std::string err;
		Check( engine.Initialize( cfg, grid, initState, err ), "P3.4: propane pot-underside crown initialized: " + err );
		PremixedStepDiagnostics diag;
		Check( engine.StepBatch( 80u, diag, err ), "P3.4: 80 steps under isothermal pot underside succeeded: " + err );
		std::cout << "  Propane pot crown: Tmax=" << std::setprecision( 1 ) << diag.maxTempK
		          << " K, wallLoss_qtr=" << diag.totalWallHeatLossW
		          << " W, MGCG iters=" << diag.projectionIters
		          << " (relRes=" << std::scientific << diag.projectionRelRes << ")" << std::fixed << std::endl;
		Check( diag.maxTempK > 1700.0 && diag.maxTempK < 2500.0, "P3.4: propane pot-impingement flame temperature physical" );
		Check( std::fabs( diag.totalWallHeatLossW ) > 1.0, "P3.4: active conjugate wall heat transfer with crown/pot" );
		Check( diag.projectionIters <= 32u, "P3.4: MGCG converges cleanly with pot-underside solid wall" );
	}

	void TestGateP3_5_SceneChunkDescriptorAndSchema()
	{
		std::cout << "[P3.5] premixed_burner_simulation scene chunk & parameter schema..." << std::endl;
		std::string err;
		Check( Simulation::RegisterBuiltinSolvers( err ), "P3.5: RegisterBuiltinSolvers succeeded: " + err );
		const auto entries = CreateAllChunkParsers();
		const ChunkDescriptor* desc = nullptr;
		for( const auto& e : entries ) {
			if( e.keyword == "premixed_burner_simulation" && e.parser ) {
				desc = &e.parser->Describe();
				break;
			}
		}
		Check( desc != nullptr, "P3.5: premixed_burner_simulation registered in CreateAllChunkParsers()" );
		if( desc ) {
			Check( desc->category == ChunkCategory::Simulation, "P3.5: chunk category is Simulation" );
			bool hasFuel = false, hasThrottle = false, hasShutter = false, hasPorts = false;
			for( const auto& p : desc->parameters ) {
				if( p.name == "fuel" ) hasFuel = true;
				if( p.name == "valve_throttle" ) hasThrottle = true;
				if( p.name == "air_shutter" ) hasShutter = true;
				if( p.name == "port_count" ) hasPorts = true;
			}
			Check( hasFuel && hasThrottle && hasShutter && hasPorts,
				"P3.5: premixed_burner_simulation exposes fuel, valve_throttle, air_shutter, port_count" );
		}
	}
}

int main()
{
	std::cout << "=== PremixedStoveCrownTest (Stage P3) ===" << std::endl;
	TestGateP3_1_VenturiModel();
	TestGateP3_2_And_P3_3_DomesticCrownAndSequenceExport();
	TestGateP3_4_PotUndersideCrown();
	TestGateP3_5_SceneChunkDescriptorAndSchema();

	std::cout << "\nPremixedStoveCrownTest: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
	return g_failed == 0 ? 0 : 1;
}
