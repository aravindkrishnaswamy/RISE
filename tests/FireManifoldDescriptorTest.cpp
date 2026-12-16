//////////////////////////////////////////////////////////////////////
//
//  FireManifoldDescriptorTest.cpp - Phase 3 FireManifoldDescriptor gates
//
//  FireManifoldV1 reproduces today's constants (the V1 kernel constants,
//  the V1 FCT request arrays, the V1 records); FireManifoldV2 is the
//  Appendix A §2.2.4 / §4.1.1 layout, built from each V2 record; the
//  shared V2 block scales equal hand-evaluated sums; FireCase derives the
//  accepted-temperature bracket (V1 unchanged, V2 the record domain).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireProductionSourceKernel.h"
#include "../src/Library/Utilities/FireProductionTransport.h"
#include "../src/Library/Utilities/FireCase.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

using namespace RISE;

namespace
{
	int failures = 0;

	void Check( const bool condition, const std::string& message )
	{
		if( !condition ) {
			std::printf("FAIL: %s\n",message.c_str());
			++failures;
		}
	}

	template<class Array>
	constexpr std::size_t ArraySize() { return std::tuple_size<Array>::value; }

	void TraitsMatchTodaysConstants()
	{
		// The V1 kernel and FCT request arrays are the reference (they predate the traits).
		Check(FireManifoldV1::ComponentCount == FireSim::MethaneConservativeDimension &&
			FireManifoldV1::MassStateDimension == FireSim::MethaneMassStateDimension &&
			FireManifoldV1::SpeciesCount == FireSim::MethaneSpeciesCount &&
			FireManifoldV1::FuelComponent == 1u+FireSim::MethaneCH4 &&
			FireManifoldV1::WaterVapourComponent == 1u+FireSim::MethaneH2O &&
			FireManifoldV1::CarbonComponent == 1u+FireSim::MethaneCarbon &&
			FireManifoldV1::EnergyComponent == FireSim::MethaneConservativeDimension-1u,
			"FireManifoldV1 equals the V1 kernel constants (D 9, M 8, S 7, component indices)");
		Check(ArraySize<decltype(FireProductionScalarFCTRequest::ambient)>() == FireManifoldV1::ComponentCount &&
			ArraySize<decltype(FireProductionScalarFCTRequest::enthalpyBoundsJPerKG)>() ==
				FireManifoldV1::EnthalpyBoundWords &&
			ArraySize<decltype(FireProductionScalarPhysicalFluxPrerequisiteRequest::injectedConservative)>() ==
				FireManifoldV1::ComponentCount &&
			ArraySize<decltype(FireSim::ConservativeVector::value)>() == FireManifoldV1::ComponentCount,
			"FireManifoldV1 equals the V1 FCT/flux request arrays (ambient[9], enthalpy bounds[14])");
		Check(FireManifoldV1::ThermoWordsPerSpecies == 32u && FireManifoldV1::AdvectiveBasisWords == 40u &&
			FireManifoldV1::InequalityRows == 11u && FireManifoldV1::MassInequalityRows == 9u &&
			FireManifoldV1::MaxThermoSegments == 3u && FireManifoldV1::AcceptedTemperatureMinK == 300.0 &&
			FireManifoldV1::AcceptedTemperatureMaxK == 2300.0,
			"FireManifoldV1 word counts and rows: 32-word EOS species, 40-word basis, 11 FCT inequalities, [300, 2300] K");
		Check(FireManifoldV2::ComponentCount == 11u && FireManifoldV2::MassStateDimension == 10u &&
			FireManifoldV2::SpeciesCount == 8u && FireManifoldV2::SpeciesBegin == 2u &&
			FireManifoldV2::GasBegin == 2u && FireManifoldV2::GasEnd == 8u &&
			FireManifoldV2::CondensedBegin == 8u && FireManifoldV2::CondensedEnd == 10u &&
			FireManifoldV2::LiquidWaterComponent == 9u && FireManifoldV2::EnergyComponent == 10u &&
			FireManifoldV2::AffineNullity == 7u && FireManifoldV2::AdvectiveBasisWords == 70u &&
			FireManifoldV2::InequalityRows == 13u && FireManifoldV2::MaxThermoSegments == 4u &&
			FireManifoldV2::ThermoWordsPerSpecies == 42u && FireManifoldV2::BottomBedWordsPerFace == 4u &&
			FireManifoldV1::ProjectionInletWordsPerFace == 2u &&
			FireManifoldV2::ProjectionInletWordsPerFace == 3u,
			"FireManifoldV2 is the §2.2.4 layout: D 11, M 10, S 8, gas [2..7], condensed [8..9], 3x10 A (nullity 7, 70 words), 13 rows, 4 segments, 3 inlet words");
	}

	void DescriptorsFromRecords()
	{
		FireManifoldDescriptor v1;
		std::string error;
		Check(FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
			FireSimulationTransportRecord::OpenV1(),v1,&error) && v1.Matches<FireManifoldV1>() && !v1.IsV2(),
			"the V1 methane descriptor matches FireManifoldV1: "+error);
		Check(v1.componentNames == std::vector<std::string>({"rho_tot_Z","q:CH4","q:O2","q:N2","q:CO2",
			"q:H2O","q:CO","q:C(gr)","H_s"}) && v1.liquidWaterComponent == FireManifoldDescriptor::npos &&
			v1.waterMixtureFractionComponent == FireManifoldDescriptor::npos &&
			v1.acceptedTemperatureMinK == 300.0 && v1.acceptedTemperatureMaxK == 2300.0 &&
			v1.recordTemperatureMinK == 300.0 && v1.transportTemperatureMinK == 300.0 &&
			v1.transportTemperatureMaxK == 3000.0 && v1.transportKnotCount == 109u &&
			v1.massBlockFuelScale == 1.0 && v1.CellStateWords() == 9u && v1.BoundaryPackWords(100u) == 18u &&
			v1.wordsPerInletFace == 2u,
			"the V1 descriptor names today's 9 components, [300, 2300] K accepted, 109 transport knots, 2 inlet words");
		const char* fuels[3] = {"methane","propane","wood"};
		for( const char* fuelId : fuels ) {
			const FireSimulationMethaneRecord& fuel = *FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelId);
			const FireSimulationTransportRecord& transport = FireSimulationTransportRecord::ForFuel(fuel);
			FireManifoldDescriptor v2;
			const std::string label = std::string("V2 ")+fuelId;
			Check(FireManifoldDescriptor::Build(fuel,transport,v2,&error) && v2.Matches<FireManifoldV2>() &&
				v2.IsV2(),label+" descriptor matches FireManifoldV2: "+error);
			std::vector<std::string> names = {"rho_tot_Z_f","rho_tot_Z_w"};
			for( const std::string& species : fuel.SpeciesOrder() ) names.push_back("q:"+species);
			names.push_back("H_s");
			Check(v2.componentNames == names && v2.componentNames[9] == "q:H2O(l)" &&
				v2.componentNames[v2.waterVapourComponent] == "q:H2O" &&
				v2.componentNames[v2.carbonComponent] == "q:C(gr)" &&
				v2.waterMixtureFractionComponent == 1u && v2.liquidWaterComponent == 9u,
				label+" component layout is [Z_f, Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s]");
			Check(v2.nuH2OMass == fuel.WaterProductMassPerFuelMass() &&
				v2.massBlockFuelScale == std::max(1.0,v2.nuH2OMass) &&
				v2.acceptedTemperatureMinK == 250.0 && v2.acceptedTemperatureMaxK == 5000.0 &&
				v2.recordTemperatureMinK == 250.0 && v2.transportTemperatureMinK == 250.0 &&
				v2.transportTemperatureMaxK == 3000.0 && v2.transportKnotCount == 111u &&
				v2.opacityTemperatureMinK == 300.0 && v2.opacityTemperatureMaxK == 2500.0 &&
				v2.fuelRecordId == fuel.RecordId() && v2.transportRecordId == transport.RecordId(),
				label+" descriptor carries nuH2OMass, [250, 5000] K accepted, [250, 3000] K transport (111 knots)");
			Check(v2.ThermoTableWords() == 8u*42u && v2.BoundaryPackWords(10u) == 22u+40u &&
				v2.CellStateWords() == 11u && v2.wordsPerInletFace == 3u,
				label+" word counts: 336-word EOS table, ambient+injected 22 words + 4 per bed face, 3 inlet words");
			FireManifoldDescriptor mixed;
			const FireSimulationTransportRecord& otherTransport = std::string(fuelId) == "methane" ?
				FireSimulationTransportRecord::OpenPropaneV2() : FireSimulationTransportRecord::OpenMethaneV2();
			std::string mixedError;
			Check(!FireManifoldDescriptor::Build(fuel,otherTransport,mixed,&mixedError) &&
				mixedError == "fire manifold descriptor transport record is not the fuel's own" &&
				!FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
					FireSimulationTransportRecord::OpenPropaneV1(),mixed),
				label+": another fuel's transport record is refused: "+mixedError);
			Check(v2.massBlockFuelScale == std::max(1.0,v2.nuH2OMass) &&
				fuel.AdmissibilityBoundsV2().coefficients[11] == -v2.nuH2OMass &&
				(std::string(fuelId) != "wood" || (v2.nuH2OMass < 1.0 && v2.massBlockFuelScale == 1.0)),
				label+": one nu: row-1 coefficient -nu and mass-block weight max(1, nu) (wood: nu < 1, weight 1)");
			Check(!FireManifoldDescriptor::Build(fuel,FireSimulationTransportRecord::OpenV1(),mixed) &&
				!FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),transport,mixed) &&
				!FireManifoldDescriptor::Build(FireSimulationMethaneRecord(),transport,mixed),
				label+": a V1/V2 record mix or an invalid record is refused");
		}
	}

	void SharedScales()
	{
		// Hand-evaluated §4.1.1 sums on a state with every component nonzero.
		const double state[11] = {0.1,-0.02,0.03,0.2,0.7,0.05,0.04,0.01,0.002,0.003,-1.5e5};
		const double nu = 2.25;
		const double mass = 2.25*0.1+0.02+0.03+0.2+0.7+0.05+0.04+0.01+0.002+0.003;
		Check(std::fabs(FireManifoldV2MassBlockScale(state,nu)-mass) <= 1.0e-15 &&
			std::fabs(FireManifoldV2MassBlockScale(state,0.5)-std::max(1.0,0.1+mass-2.25*0.1)) <= 1.0e-15,
			"V2 mass-block scale is max(1, max(1, nu)|Q0| + sum_{c=1..9}|Qc|)");
		double bounds[16];
		for( int s=0; s<8; ++s ) { bounds[s] = -1.0e5*(s+1); bounds[8+s] = 1.0e7*(s+1); }
		double energy = 1.5e5;
		for( int s=0; s<8; ++s ) energy += (1.0e5*(s+1)+1.0e7*(s+1))*std::fabs(state[2+s]);
		Check(std::fabs(FireManifoldV2EnergyBlockScale(state,bounds)-energy) <= 1.0e-9*energy,
			"V2 energy-block scale is max(1, |Q10| + sum_s (|h_lo,s| + |h_hi,s|)|Q_{2+s}|)");
		const float stateF[11] = {0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f};
		const float boundsF[16] = {};
		Check(FireManifoldV2MassBlockScale(stateF,2.0f) == 1.0f &&
			FireManifoldV2EnergyBlockScale(stateF,boundsF) == 1.0f,
			"V2 block scales are floored at one in binary32");
	}

	void AcceptedTemperatureBracket()
	{
		const FireSimulationMethaneRecord& v1 = FireSimulationMethaneRecord::PhysicalV1();
		const FireSimulationMethaneRecord& v2 = FireSimulationMethaneRecord::PhysicalMethaneV2();
		FireCase::AuthoredV1 authored;
		authored.poolDiameterM=0.03; authored.heatReleaseRateKW=0.10;
		authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
		authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
		authored.outputFramesPerS=4.0;
		std::string error;
		FireCase::RecordV1 recordV1, rebuilt;
		authored.fuelRecordId=v1.RecordId();
		Check(FireCase::BuildMethaneV1(authored,v1,{v1.RecordId()},recordV1,error) &&
			recordV1.derived.acceptedTemperatureMinK == 300.0 &&
			recordV1.derived.acceptedTemperatureMaxK == 2300.0 &&
			recordV1.derived.acceptedTemperatureMaxK == recordV1.derived.maximumAcceptedTemperatureK &&
			recordV1.derived.acceptedTemperatureMinK == recordV1.derived.pilotAmbientTemperatureK,
			"V1 case: accepted bracket [300, 2300] K is today's (pilot ambient, maximum accepted): "+error);
		Check(FireCase::ValidateMethaneEnvelopeV1(recordV1.envelopeBytes,v1,rebuilt,error) &&
			rebuilt.caseRecordId == recordV1.caseRecordId &&
			rebuilt.derived.acceptedTemperatureMinK == 300.0 && rebuilt.derived.acceptedTemperatureMaxK == 2300.0,
			"V1 case: the bracket is derived, not serialized (the envelope revalidates bit for bit): "+error);
		// fire-case-v1 refuses a V2 fuel; the bracket of a V2 record is its domain.
		FireCase::RecordV1 recordV2;
		authored.fuelRecordId=v2.RecordId();
		error.clear();
		double minimumK=0.0, maximumK=0.0, v1MinimumK=0.0, v1MaximumK=0.0;
		FireCase::AcceptedTemperatureBracket(v2,2300.0,minimumK,maximumK);
		FireCase::AcceptedTemperatureBracket(v1,2300.0,v1MinimumK,v1MaximumK);
		Check(!FireCase::BuildMethaneV1(authored,v2,{v2.RecordId()},recordV2,error) &&
			minimumK == 250.0 && maximumK == 5000.0 && v1MinimumK == 300.0 && v1MaximumK == 2300.0,
			"V2 fuel: BuildMethaneV1 refuses it, and its accepted bracket is the record domain [250, 5000] K: "+error);
	}
}

int main()
{
	TraitsMatchTodaysConstants();
	DescriptorsFromRecords();
	SharedScales();
	AcceptedTemperatureBracket();
	if( failures ) {
		std::printf("FireManifoldDescriptorTest: %d failure(s)\n",failures);
		return 1;
	}
	std::printf("FireManifoldDescriptorTest: all checks passed\n");
	return 0;
}
