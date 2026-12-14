//////////////////////////////////////////////////////////////////////
//
//  FireSimulationRecordsTest.cpp - Phase-C physical-record gates
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireCase.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace RISE;

namespace
{
	int failures = 0;

	void Check( const bool condition, const char* message )
	{
		if( !condition ) {
			std::printf("FAIL: %s\n",message);
			++failures;
		}
	}

	void Check( const bool condition, const std::string& message )
	{
		Check(condition,message.c_str());
	}

	bool NearRelative( const double actual, const double expected, const double relative )
	{
		return std::fabs(actual-expected) <= relative*std::max(1.0,std::fabs(expected));
	}

	RISECBOR64::Value ReplaceMember(
		const RISECBOR64::Value& map,
		const char* key,
		const RISECBOR64::Value& replacement
		)
	{
		RISECBOR64::Value::Members members = map.GetMap();
		for( auto& member : members ) {
			if( member.first == key ) member.second = replacement;
		}
		return RISECBOR64::Value::MapValue(members);
	}

	RISECBOR64::Value RemoveMember(
		const RISECBOR64::Value& map,
		const char* key
		)
	{
		RISECBOR64::Value::Members members;
		for( const auto& member : map.GetMap() ) {
			if( member.first != key ) members.push_back(member);
		}
		return RISECBOR64::Value::MapValue(members);
	}

	RISECBOR64::Value ReplaceEnvelopeValue(
		const RISECBOR64::Value& record,
		const char* key,
		const char* value
		)
	{
		RISECBOR64::Value envelope = *record.Find(key);
		envelope = ReplaceMember(envelope,"value",RISECBOR64::Value::String(value));
		return ReplaceMember(record,key,envelope);
	}

	RISECBOR64::Value ReplaceFirstThermoSegmentMember(
		const RISECBOR64::Value& record,
		const char* key,
		const RISECBOR64::Value& replacement
		)
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		RISECBOR64::Value model = *species[0].Find("cp_hs_model");
		RISECBOR64::Value::Values segments = model.Find("segments")->GetArray();
		segments[0] = ReplaceMember(segments[0],key,replacement);
		model = ReplaceMember(model,"segments",RISECBOR64::Value::ArrayValue(segments));
		species[0] = ReplaceMember(species[0],"cp_hs_model",model);
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	RISECBOR64::Value ReplaceThermoSpeciesMember(
		const RISECBOR64::Value& record,
		const char* speciesId,
		const char* key,
		const RISECBOR64::Value& replacement
		)
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		for( auto& entry : species ) {
			const RISECBOR64::Value* id = entry.Find("species_id");
			if( id && id->GetText() == speciesId ) {
				entry = ReplaceMember(entry,key,replacement);
			}
		}
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	RISECBOR64::Value HugeFiniteThermoDomain( const RISECBOR64::Value& record )
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		for( auto& entry : species ) {
			const RISECBOR64::Value* id = entry.Find("species_id");
			if( !id || id->GetText() != "N2" ) continue;
			const double molecularWeight = 28.0134;
			RISECBOR64::Value model = *entry.Find("cp_hs_model");
			RISECBOR64::Value segment = model.Find("segments")->GetArray()[0];
			RISECBOR64::Value::Values coefficients(9,RISECBOR64::Value::Float(0.0));
			coefficients[2] = RISECBOR64::Value::Float(1.0);
			segment = ReplaceMember(segment,"temperature_min_K",RISECBOR64::Value::Float(200.0));
			segment = ReplaceMember(segment,"temperature_max_K",RISECBOR64::Value::Float(1.0e307));
			segment = ReplaceMember(segment,"coefficients",
				RISECBOR64::Value::ArrayValue(coefficients));
			segment = ReplaceMember(segment,"hs_offset_J_per_kg",RISECBOR64::Value::Float(
				-8314.46261815324*300.0/molecularWeight));
			segment = ReplaceMember(segment,"certified_cp_lower_J_per_kg_K",
				RISECBOR64::Value::Float(1.0));
			model = ReplaceMember(model,"temperature_domain_K",
				RISECBOR64::Value::ArrayValue({RISECBOR64::Value::Float(200.0),
					RISECBOR64::Value::Float(1.0e307)}));
			model = ReplaceMember(model,"segments",
				RISECBOR64::Value::ArrayValue({segment}));
			entry = ReplaceMember(entry,"cp_hs_model",model);
		}
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	RISECBOR64::Value ReplaceFirstTransportPolicy(
		const RISECBOR64::Value& record,
		const char* policy
		)
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		RISECBOR64::Value model = *species[0].Find("viscosity_model");
		RISECBOR64::Value metadata = *model.Find("table_metadata");
		metadata = ReplaceMember(metadata,"out_of_domain_policy",RISECBOR64::Value::String(policy));
		model = ReplaceMember(model,"table_metadata",metadata);
		species[0] = ReplaceMember(species[0],"viscosity_model",model);
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	RISECBOR64::Value UnderstateFirstDerivativeEnclosure(
		const RISECBOR64::Value& record
		)
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		RISECBOR64::Value model = *species[0].Find("viscosity_model");
		RISECBOR64::Value interpolation = *model.Find("interpolation");
		RISECBOR64::Value::Values enclosures = interpolation.Find(
			"derivative_enclosures")->GetArray();
		RISECBOR64::Value::Values first = enclosures[0].GetArray();
		first[2] = RISECBOR64::Value::Float(0.0);
		first[3] = RISECBOR64::Value::Float(0.0);
		enclosures[0] = RISECBOR64::Value::ArrayValue(first);
		interpolation = ReplaceMember(interpolation,"derivative_enclosures",
			RISECBOR64::Value::ArrayValue(enclosures));
		model = ReplaceMember(model,"interpolation",interpolation);
		species[0] = ReplaceMember(species[0],"viscosity_model",model);
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	RISECBOR64::Value TwoKnotFirstTransportCurve(
		const RISECBOR64::Value& record
		)
	{
		RISECBOR64::Value::Values species = record.Find("species")->GetArray();
		RISECBOR64::Value model = *species[0].Find("viscosity_model");
		RISECBOR64::Value::Values rows = model.Find("rows")->GetArray();
		rows.resize(2);
		RISECBOR64::Value interpolation = *model.Find("interpolation");
		RISECBOR64::Value::Values slopes = interpolation.Find("slopes")->GetArray();
		RISECBOR64::Value::Values enclosures = interpolation.Find(
			"derivative_enclosures")->GetArray();
		slopes.resize(2);
		enclosures.resize(1);
		interpolation = ReplaceMember(interpolation,"slopes",
			RISECBOR64::Value::ArrayValue(slopes));
		interpolation = ReplaceMember(interpolation,"derivative_enclosures",
			RISECBOR64::Value::ArrayValue(enclosures));
		model = ReplaceMember(model,"rows",RISECBOR64::Value::ArrayValue(rows));
		model = ReplaceMember(model,"interpolation",interpolation);
		species[0] = ReplaceMember(species[0],"viscosity_model",model);
		return ReplaceMember(record,"species",RISECBOR64::Value::ArrayValue(species));
	}

	template<class Record>
	bool Rejects( const RISECBOR64::Value& value )
	{
		RISECBOR64::Bytes bytes;
		std::string error;
		Record record;
		return RISECBOR64::Encode(value,bytes,&error) &&
			!record.LoadCanonicalRecord(bytes,&error) && !error.empty();
	}

	// Replaces the value at `path` (map keys, or "#n" for array element n).
	RISECBOR64::Value SetPath(
		const RISECBOR64::Value& value,
		const std::vector<std::string>& path,
		const RISECBOR64::Value& replacement,
		const std::size_t depth = 0 )
	{
		if( depth == path.size() ) return replacement;
		const std::string& step = path[depth];
		if( step[0] == '#' ) {
			RISECBOR64::Value::Values items = value.GetArray();
			const std::size_t index = static_cast<std::size_t>(std::stoul(step.substr(1)));
			items[index] = SetPath(items[index],path,replacement,depth+1);
			return RISECBOR64::Value::ArrayValue(items);
		}
		return ReplaceMember(value,step.c_str(),SetPath(*value.Find(step.c_str()),path,replacement,depth+1));
	}

	const RISECBOR64::Value& GetPath( const RISECBOR64::Value& value, const std::vector<std::string>& path )
	{
		const RISECBOR64::Value* current = &value;
		for( const std::string& step : path ) current = step[0] == '#' ?
			&current->GetArray()[static_cast<std::size_t>(std::stoul(step.substr(1)))] :
			current->Find(step.c_str());
		return *current;
	}

	RISECBOR64::Value AddMember( const RISECBOR64::Value& map, const char* key, const RISECBOR64::Value& value )
	{
		RISECBOR64::Value::Members members = map.GetMap();
		members.emplace_back(key,value);
		return RISECBOR64::Value::MapValue(members);
	}

	RISECBOR64::Value Rational( const char* numerator, const char* denominator )
	{
		return RISECBOR64::Value::MapValue({
			{"denominator",RISECBOR64::Value::String(denominator)},
			{"numerator",RISECBOR64::Value::String(numerator)}});
	}

	// The V2 fuel and phase records are SHA-pinned, so a mutated byte never reaches
	// their semantic checks through LoadCanonicalRecord.  The test hooks run the same
	// semantic validation on decoded values: each mutation below must be refused by
	// the check that owns it, with that check's text.
	void TestV2SemanticMutations()
	{
		const FireSimulationMethaneRecord& methane = FireSimulationMethaneRecord::PhysicalMethaneV2();
		RISECBOR64::Value record;
		std::string error;
		Check(RISECBOR64::DecodeCanonical(methane.RecordBytes(),record,&error),"V2 methane record decodes");
		Check(FireSimulationMethaneRecord::ValidateSemanticRecordForTest(record,FireRecordSchema::V2,&error),
			"V2 semantic hook accepts the unmodified methane record: "+error);
		error.clear();
		Check(!FireSimulationMethaneRecord::ValidateSemanticRecordForTest(record,FireRecordSchema::V1,&error) &&
			error == "fire-simulation fuel record schema is not the requested one",
			"V2 semantic hook refuses the V2 record on the V1 path: "+error);
		auto nudged = [&]( const std::vector<std::string>& path ) {
			const double value = GetPath(record,path).GetFloat();
			return RISECBOR64::Value::Float(std::nextafter(value,std::numeric_limits<double>::max()));
		};
		const double certified = GetPath(record,{"species","#0","cp_hs_model","segments","#0",
			"certified_cp_lower_J_per_kg_K"}).GetFloat();
		struct Mutation { const char* what; RISECBOR64::Value value; const char* expected; };
		const std::vector<Mutation> mutations = {
			{"row-1 fuel coefficient",
				SetPath(record,{"admissibility_bounds_v2","rows","#1","coefficients","#0"},Rational("-1","1")),
				"V2 admissibility mass row is not the §4.1.1 row"},
			{"enthalpy_lower H2O(l) bound by one ulp",
				SetPath(record,{"admissibility_bounds_v2","rows","#11","coefficients_binary64","#9"},
					nudged({"admissibility_bounds_v2","rows","#11","coefficients_binary64","#9"})),
				"V2 admissibility enthalpy bound does not match h_k(T)"},
			{"enthalpy_upper fuel bound by one ulp",
				SetPath(record,{"admissibility_bounds_v2","rows","#12","coefficients_binary64","#2"},
					nudged({"admissibility_bounds_v2","rows","#12","coefficients_binary64","#2"})),
				"V2 admissibility enthalpy bound does not match h_k(T)"},
			{"mass-block fuel scale by one ulp",
				SetPath(record,{"admissibility_bounds_v2","mass_block_fuel_scale"},
					nudged({"admissibility_bounds_v2","mass_block_fuel_scale"})),
				"V2 mass-block fuel scale is not max(1, nu_H2O,mass)"},
			{"H2O(l) element column",
				SetPath(record,{"element_mass_fraction_matrix","entries","#0","#7"},Rational("1","2")),
				"V2 H2O(l) element column is not H2O's"},
			{"H2O(l) bridge quartic term",
				SetPath(record,{"species","#7","cp_hs_model","segments","#1","coefficients","#6"},
					RISECBOR64::Value::Float(1.0e-20)),
				"V2 H2O(l) bridge is not a cubic in T"},
			{"H2O(l) latent heat reference",
				SetPath(record,{"species","#7","latent_heat_reference_J_per_kg"},RISECBOR64::Value::Float(2438001.0)),
				"V2 H2O(l) aerosol-liquid record is malformed"},
			{"fuel certified cp lower bound raised past the replay",
				SetPath(record,{"species","#0","cp_hs_model","segments","#0","certified_cp_lower_J_per_kg_K"},
					RISECBOR64::Value::Float(certified+1.0)),
				"methane cp lower-bound certificate is false"},
			{"water_minus_ambient_stream Z_w column",
				SetPath(record,{"physical_kernel_consistency","physical_directions","#3","state_delta","#1"},
					Rational("2","1")),
				"fire-simulation physical direction is not record-derived"},
			{"water_condensation direction",
				SetPath(record,{"physical_kernel_consistency","physical_directions","#4","state_delta","#9"},
					Rational("2","1")),
				"fire-simulation physical direction is not record-derived"},
			{"transport lookup subdomain",
				SetPath(record,{"lookup_subdomains","transport_K","#1"},RISECBOR64::Value::Float(3500.0)),
				"V2 fuel record lookup subdomains are not [250, 3000] K / [300, 2500] K"},
			{"C(gr) continuation claimed as a source fit",
				SetPath(record,{"species","#6","v2_continuation","source_fit_below_300K"},RISECBOR64::Value::Bool(true)),
				"V2 low-temperature continuation metadata is invalid"},
			{"C(gr) continuation made nonlinear",
				SetPath(record,{"species","#6","cp_hs_model","segments","#0","coefficients","#4"},
					RISECBOR64::Value::Float(1.0e-30)),
				"V2 low-temperature continuation is not linear in T"},
			{"V1 feasibility envelope added",
				AddMember(record,"accepted_state_feasibility_envelope",RISECBOR64::Value::MapValue(RISECBOR64::Value::Members())),
				"V2 fuel record carries the V1 accepted-state feasibility envelope"},
		};
		for( const Mutation& mutation : mutations ) {
			std::string why;
			const bool accepted = FireSimulationMethaneRecord::ValidateSemanticRecordForTest(
				mutation.value,FireRecordSchema::V2,&why);
			Check(!accepted && why == mutation.expected,
				std::string("V2 fuel semantic check refuses ")+mutation.what+" with '"+mutation.expected+
				"' (got '"+(accepted ? std::string("accepted") : why)+"')");
		}
		// Phase records.
		RISECBOR64::Value gas, aerosol;
		const FireSimulationPhaseThermochemistryRecordV2& gasRecord =
			FireSimulationPhaseThermochemistryRecordV2::GasV2("methane");
		const FireSimulationPhaseThermochemistryRecordV2& aerosolRecord =
			FireSimulationPhaseThermochemistryRecordV2::AerosolV2("methane");
		Check(RISECBOR64::DecodeCanonical(gasRecord.RecordBytes(),gas,&error) &&
			RISECBOR64::DecodeCanonical(aerosolRecord.RecordBytes(),aerosol,&error) &&
			FireSimulationPhaseThermochemistryRecordV2::ValidateSemanticRecordForTest(gas,&error) &&
			FireSimulationPhaseThermochemistryRecordV2::ValidateSemanticRecordForTest(aerosol,&error),
			"V2 phase semantic hook accepts the unmodified gas and aerosol records: "+error);
		RISECBOR64::Value::Values gasSpecies = gas.Find("species")->GetArray();
		gasSpecies.push_back(aerosol.Find("species")->GetArray()[1]);
		const std::vector<Mutation> phaseMutations = {
			{"H2O(l) in the gas record",
				ReplaceMember(gas,"species",RISECBOR64::Value::ArrayValue(gasSpecies)),
				"V2 phase thermochemistry species is duplicated or in the wrong phase"},
			{"H2O(l) declared gas",
				SetPath(aerosol,{"species","#1","phase"},RISECBOR64::Value::String("gas")),
				"methane thermochemistry species metadata is invalid"},
			{"aerosol domain",
				SetPath(aerosol,{"common_temperature_domain_K","#0"},RISECBOR64::Value::Float(300.0)),
				"V2 phase thermochemistry record header is invalid"},
			{"gas certified cp raised",
				SetPath(gas,{"species","#0","cp_hs_model","segments","#0","certified_cp_lower_J_per_kg_K"},
					RISECBOR64::Value::Float(certified+1.0)),
				"methane cp lower-bound certificate is false"},
		};
		for( const Mutation& mutation : phaseMutations ) {
			std::string why;
			const bool accepted = FireSimulationPhaseThermochemistryRecordV2::ValidateSemanticRecordForTest(
				mutation.value,&why);
			Check(!accepted && why == mutation.expected,
				std::string("V2 phase semantic check refuses ")+mutation.what+" with '"+mutation.expected+
				"' (got '"+(accepted ? std::string("accepted") : why)+"')");
		}
	}

	// Phase 3 V2 substance records (Appendix A §2.1, §4.1.1, §4.2.1).  The
	// references are independent of the loader: formula molar masses from the
	// IUPAC/CEA atomic weights, published water properties, dense sampling of
	// cp against the replayed cp lower bounds, and the §4.1.1 row semantics on
	// hand-built states.
	void TestV2Records(
		const FireSimulationMethaneRecord& methaneV1,
		const FireSimulationMethaneRecord& propaneV1,
		const FireSimulationMethaneRecord& woodV1,
		const FireSimulationTransportRecord& transportV1 )
	{
		struct Fuel { const char* id; const char* species; double c, h, o; };
		const Fuel fuels[3] = {
			{"methane","CH4",1.0,4.0,0.0},
			{"propane","C3H8",3.0,8.0,0.0},
			{"wood","WOOD_VOL",1.0,52.0/25.0,24.0/25.0}
		};
		const FireSimulationMethaneRecord* v1[3] = {&methaneV1,&propaneV1,&woodV1};
		const FireSimulationMethaneRecord* v2[3] = {
			&FireSimulationMethaneRecord::PhysicalMethaneV2(),
			&FireSimulationMethaneRecord::PhysicalPropaneV2(),
			&FireSimulationMethaneRecord::PhysicalWoodV2()
		};
		// IUPAC 2007 / NASA CEA standard atomic weights (kg/kmol).
		const double atomicC = 12.0107, atomicH = 1.00794, atomicO = 15.9994;
		const double waterMolarMass = 2.0*atomicH+atomicO;
		for( std::size_t fuel=0; fuel<3; ++fuel ) {
			const FireSimulationMethaneRecord& record = *v2[fuel];
			const std::string label = std::string("V2 ")+fuels[fuel].id;
			Check(record.IsValid() && record.SchemaVersion() == 2u &&
				record.FuelId() == fuels[fuel].id &&
				record.SpeciesOrder() == std::vector<std::string>({
					fuels[fuel].species,"O2","N2","CO2","H2O","CO","C(gr)","H2O(l)"}) &&
				!record.IsPredictiveQualified() &&
				record.RecordId() != v1[fuel]->RecordId() && record.RecordId().size() == 64 &&
				FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuels[fuel].id) == &record &&
				FireSimulationMethaneRecord::FindPhysicalFuelV2ByRecordId(record.RecordId()) == &record &&
				FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(record.RecordId()) == nullptr,
				(label+" record loads with the 8-species (Z_f, Z_w) order and its own ID").c_str());
			Check(v1[fuel]->SchemaVersion() == 1u && v1[fuel]->TemperatureMinK() == 300.0 &&
				v1[fuel]->SpeciesOrder().size() == 7u && v1[fuel]->AdmissibilityBoundsV2().rowNames.empty(),
				(label+": the V1 record is still schema 1 on [300, 5000] K with 7 species").c_str());
			FireSimulationMethaneRecord reloaded, v1Reader, v2Reader;
			Check(reloaded.LoadCanonicalRecord(record.RecordBytes(),nullptr,FireRecordSchema::V2) &&
				reloaded.RecordId() == record.RecordId() && reloaded.SchemaVersion() == 2u,
				(label+" record round-trips through the V2 LoadCanonicalRecord").c_str());
			// The V1 readers (the default schema) refuse the V2 record, and the V2
			// reader refuses the V1 record; FireCase v1 refuses a V2 fuel.
			std::string v1Error, v2Error, caseError;
			Check(!v1Reader.LoadCanonicalRecord(record.RecordBytes(),&v1Error) && !v1Reader.IsValid() &&
				v1Error.find("Phase 3 V2 record; this reader admits V1 only") != std::string::npos &&
				!v2Reader.LoadCanonicalRecord(v1[fuel]->RecordBytes(),&v2Error,FireRecordSchema::V2) &&
				v2Error.find("V1 record; this reader admits V2 only") != std::string::npos &&
				reloaded.LoadCanonicalRecord(record.RecordBytes(),nullptr,FireRecordSchema::Any) &&
				reloaded.LoadCanonicalRecord(v1[fuel]->RecordBytes(),nullptr,FireRecordSchema::Any),
				(label+": the V1 reader refuses it, the V2 reader refuses V1, Any admits both: "+
					v1Error+" | "+v2Error).c_str());
			FireCase::AuthoredV1 authored;
			authored.fuelRecordId=record.RecordId(); authored.poolDiameterM=0.03;
			authored.heatReleaseRateKW=0.10; authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
			authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
			authored.outputFramesPerS=4.0;
			FireCase::RecordV1 caseRecord, validated;
			authored.fuelRecordId=v1[fuel]->RecordId();
			const bool v1Case = FireCase::BuildMethaneV1(authored,*v1[fuel],{v1[fuel]->RecordId()},
				caseRecord,caseError);
			std::string envelopeError;
			Check(v1Case && !FireCase::ValidateMethaneEnvelopeV1(caseRecord.envelopeBytes,record,validated,
					envelopeError) && envelopeError.find("not a Phase 3 V2 record") != std::string::npos &&
				FireCase::ValidateMethaneEnvelopeV1(caseRecord.envelopeBytes,*v1[fuel],validated,caseError),
				(label+": ValidateMethaneEnvelopeV1 refuses a V2 fuel (a V1 case stays valid): "+envelopeError).c_str());
			authored.fuelRecordId=record.RecordId();
			caseError.clear();
			Check(!FireCase::BuildMethaneV1(authored,record,{record.RecordId()},caseRecord,caseError) &&
				caseError.find("not a Phase 3 V2 record") != std::string::npos,
				(label+": BuildMethaneV1 refuses a V2 fuel: "+caseError).c_str());
			// Domain endpoints [250, 5000] K: every species evaluates at both
			// ends and rejects outside; V1 still rejects 250 K.
			Check(record.TemperatureMinK() == 250.0 && record.TemperatureMaxK() == 5000.0 &&
				record.ReferenceTemperatureK() == 300.0,
				(label+" thermo domain is [250, 5000] K anchored at 300 K").c_str());
			bool endpoints = true;
			for( const std::string& species : record.SpeciesOrder() ) {
				double cp = 0.0, hs = 0.0;
				endpoints = endpoints && record.CpJPerKGK(species.c_str(),250.0,cp) && cp > 0.0 &&
					record.CpJPerKGK(species.c_str(),5000.0,cp) && cp > 0.0 &&
					!record.CpJPerKGK(species.c_str(),249.999,cp) &&
					!record.CpJPerKGK(species.c_str(),5000.001,cp) &&
					record.SensibleEnthalpyJPerKG(species.c_str(),300.0,hs) && std::fabs(hs) <= 1.0e-8;
			}
			double cpV1 = 0.0;
			Check(endpoints && !v1[fuel]->CpJPerKGK("N2",250.0,cpV1),
				(label+" species evaluate at 250 K and 5000 K, h_s(300 K) = 0, and reject outside").c_str());
			// nu_H2O,mass from the formula: (H/2) W_H2O / W_fuel.
			const double fuelMolarMass = fuels[fuel].c*atomicC+fuels[fuel].h*atomicH+fuels[fuel].o*atomicO;
			const double nu = 0.5*fuels[fuel].h*waterMolarMass/fuelMolarMass;
			// The record's exact nu is an integer ratio (kg/kmol x 1e5 scaled); one IEEE
			// division of the two exactly representable integers is the correctly rounded
			// binary64 the loader must hold, bit for bit (and -nu in row 1).
			const double exactRatio[3][2] = {{1801528.0,802123.0},{3603056.0,2204781.0},
				{23419864.0,36833299.0}};
			const double rounded = exactRatio[fuel][0]/exactRatio[fuel][1];
			Check(record.WaterProductMassPerFuelMass() == rounded &&
				record.AdmissibilityBoundsV2().coefficients.size() == 143u &&
				record.AdmissibilityBoundsV2().coefficients[11] == -rounded,
				label+": nuH2OMass is the correctly rounded exact ratio, and row 1 holds -nu bitwise");
			Check(NearRelative(record.WaterProductMassPerFuelMass(),nu,1.0e-14) &&
				record.WaterProductMassPerFuelMass() == v1[fuel]->WaterProductMassPerFuelMass() &&
				record.AdmissibilityBoundsV2().massBlockFuelScale == std::max(1.0,
					record.WaterProductMassPerFuelMass()),
				(label+" nuH2OMass equals (H/2) W_H2O / W_fuel from atomic weights; mass-block scale max(1, nu)").c_str());
			// The 13 rows.
			const FireAdmissibilityBoundsV2& bounds = record.AdmissibilityBoundsV2();
			Check(bounds.rowNames.size() == 13u && bounds.coefficients.size() == 13u*11u &&
				bounds.stateOrder.size() == 11u && bounds.stateOrder[1] == "rho_tot_Z_w" &&
				bounds.stateOrder[10] == "H_s" && bounds.rowNames[1] == "total_water_nonnegative" &&
				bounds.rowNames[2] == "carrier_nonnegative" && bounds.rowNames[10] == "H2O(l)_nonnegative" &&
				bounds.rowNames[11] == "enthalpy_lower" && bounds.rowNames[12] == "enthalpy_upper",
				(label+" carries the 13 explicit admissibility rows").c_str());
			// Humid air at 300 K (1.17 kg/m3, Z_w = 0.01): admissible (every row <= 0).
			const std::vector<double>& ambient = record.AmbientMassFractions();
			std::array<double,11> humid{{}};
			const double rho = 1.17, zw = 0.01;
			humid[1] = rho*zw;
			for( std::size_t k=0; k<8u && k<ambient.size(); ++k ) humid[2u+k] = rho*(1.0-zw)*ambient[k];
			humid[2u+4u] += rho*zw;
			humid[10] = 0.0;
			std::array<double,13> values{{}};
			bool admissible = record.AdmissibilityRowValuesV2(humid.data(),11u,values.data(),13u);
			for( const double value : values ) admissible = admissible && value <= 1.0e-15;
			Check(admissible && values[1] < 0.0 && values[11] < 0.0 && values[12] < 0.0,
				(label+": humid 300 K air satisfies all 13 rows").c_str());
			// Each mass row fires on its own violation.
			std::array<double,11> state = humid;
			state[0] = -1.0e-6;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) &&
				NearRelative(values[0],1.0e-6,1.0e-12),
				(label+": row 0 rejects negative rho_tot Z_f").c_str());
			state = humid; state[0] = 0.1; state[1] = -1.01*nu*0.1;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) &&
				NearRelative(values[1],0.01*nu*0.1,1.0e-10),
				(label+": row 1 rejects nu Q0 + Q1 < 0 (negative non-combustion water)").c_str());
			state = humid; state[1] = 2.0*rho;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) && values[2] > 0.0,
				(label+": row 2 rejects a stream mass exceeding the constituents (negative carrier)").c_str());
			state = humid; state[9] = -1.0e-9;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) &&
				values[10] == 1.0e-9,
				(label+": row 10 rejects negative H2O(l)").c_str());
			// Enthalpy rows: H_s below sum q h(250 K) or above sum q h(5000 K).
			double lower = 0.0, upper = 0.0;
			for( std::size_t k=0; k<8u; ++k ) {
				double hLow = 0.0, hHigh = 0.0;
				record.SensibleEnthalpyBySpeciesOrderJPerKG(k,250.0,hLow);
				record.SensibleEnthalpyBySpeciesOrderJPerKG(k,5000.0,hHigh);
				lower += humid[2u+k]*hLow; upper += humid[2u+k]*hHigh;
			}
			state = humid; state[10] = lower-1.0;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) &&
				NearRelative(values[11],1.0,1.0e-6) && values[12] < 0.0,
				(label+": row 11 rejects H_s below the 250 K enthalpy").c_str());
			state = humid; state[10] = upper+1.0;
			Check(record.AdmissibilityRowValuesV2(state.data(),11u,values.data(),13u) &&
				NearRelative(values[12],1.0,1.0e-6) && values[11] < 0.0,
				(label+": row 12 rejects H_s above the 5000 K enthalpy").c_str());
			Check(!record.AdmissibilityRowValuesV2(humid.data(),9u,values.data(),13u) &&
				!v1[fuel]->AdmissibilityRowValuesV2(humid.data(),11u,values.data(),13u),
				(label+": row evaluation refuses a 9-component tuple and V1 records").c_str());
			// The replayed cp lower bounds are true lower bounds: dense sampling at
			// 0.01 K never falls below a segment's certified lower.
			bool certified = true;
			for( const std::string& name : record.SpeciesOrder() ) {
				const FireThermochemistrySpecies* species = record.FindSpecies(name.c_str());
				if( !species ) { certified = false; continue; }
				for( const FireThermochemistrySegment& segment : species->segments ) {
					const std::size_t samples = static_cast<std::size_t>(
						(segment.temperatureMaxK-segment.temperatureMinK)*100.0);
					for( std::size_t n=0; n<=samples; ++n ) {
						const double t = std::min(segment.temperatureMaxK,
							segment.temperatureMinK+0.01*static_cast<double>(n));
						double cp = 0.0;
						const double* a = segment.coefficients;
						cp = (a[0]/(t*t)+a[1]/t+a[2]+a[3]*t+a[4]*t*t+a[5]*t*t*t+a[6]*t*t*t*t)*
							8314.46261815324/species->molecularWeightKGPerKMol;
						certified = certified && cp >= segment.certifiedCpLowerJPerKGK;
					}
				}
			}
			Check(certified,(label+": dense cp sampling never undercuts a certified lower bound").c_str());
			// H2O(l): 4 segments, Appendix A §2.1 water values.
			const FireThermochemistrySpecies* liquid = record.FindSpecies("H2O(l)");
			Check(liquid && liquid->segments.size() == 4u &&
				liquid->segments[1].temperatureMinK == 373.15 && liquid->segments[1].temperatureMaxK == 500.0 &&
				liquid->segments[1].certifiedCpLowerJPerKGK >= 1948.1 &&
				record.LiquidWaterLatentHeatReferenceJPerKG() == 2438000.0,
				(label+": H2O(l) has 4 segments and certifies cp >= 1948.1 J/(kg K) on [373.15, 500] K").c_str());
			double lv300 = 0.0, lv373 = 0.0, lvMinimum = 1.0e300, cpLiquid = 0.0;
			bool latent = record.LatentHeatOfVaporizationJPerKG(300.0,lv300) &&
				record.LatentHeatOfVaporizationJPerKG(373.15,lv373) &&
				record.CpJPerKGK("H2O(l)",300.0,cpLiquid);
			for( double t=250.0; latent && t<=5000.0; t+=0.5 ) {
				double lv = 0.0;
				latent = record.LatentHeatOfVaporizationJPerKG(t,lv);
				lvMinimum = std::min(lvMinimum,lv);
			}
			// Steam tables (IAPWS-95): L_v(373.15 K) = 2.2565 MJ/kg; cp_l(300 K) ~ 4180 J/(kg K).
			Check(latent && std::fabs(lv300-2.438e6) <= 1.0e-6 &&
				std::fabs(lv373-2.2565e6) <= 0.02e6 && lvMinimum >= 2.11e6 &&
				std::fabs(cpLiquid-4180.0) <= 1.0e-9,
				(label+": L_v(300 K) = 2.438 MJ/kg, L_v(373.15 K) ~ 2.257 MJ/kg, L_v >= 2.11 MJ/kg on [250, 5000] K").c_str());
			Check(record.TransportLookupTemperatureMinK() == 250.0 &&
				record.TransportLookupTemperatureMaxK() == 3000.0 &&
				record.OpacityLookupTemperatureMinK() == 300.0 &&
				record.OpacityLookupTemperatureMaxK() == 2500.0,
				(label+" declares the clamped transport [250, 3000] K and opacity [300, 2500] K subdomains").c_str());
			// Gas and aerosol split records.
			const FireSimulationPhaseThermochemistryRecordV2& gas =
				FireSimulationPhaseThermochemistryRecordV2::GasV2(fuels[fuel].id);
			const FireSimulationPhaseThermochemistryRecordV2& aerosol =
				FireSimulationPhaseThermochemistryRecordV2::AerosolV2(fuels[fuel].id);
			bool gasSpecies = gas.IsValid() && gas.Species().size() == 6u;
			for( std::size_t k=0; gasSpecies && k<6u; ++k )
				gasSpecies = k < record.SpeciesOrder().size() && gas.Species()[k].id == record.SpeciesOrder()[k];
			Check(gasSpecies && gas.RecordPhase() == FireSimulationPhaseThermochemistryRecordV2::Phase::Gas &&
				aerosol.IsValid() && aerosol.RecordPhase() ==
					FireSimulationPhaseThermochemistryRecordV2::Phase::Aerosol &&
				aerosol.Species().size() == 2u && aerosol.FindSpecies("C(gr)") &&
				aerosol.FindSpecies("H2O(l)") && !aerosol.FindSpecies("H2O") &&
				gas.TemperatureMinK() == 250.0 && aerosol.TemperatureMaxK() == 5000.0 &&
				gas.RecordId() != aerosol.RecordId(),
				(label+" gas (6 species) and aerosol (C(gr), H2O(l)) records load on [250, 5000] K").c_str());
			// Transport: 111 knots on [250, 3000] K, clamped above.
			const FireSimulationTransportRecord& transport = FireSimulationTransportRecord::ForFuel(record);
			double mu3000 = 0.0, mu4500 = 0.0, k3000 = 0.0, k4500 = 0.0, muLow = 0.0;
			Check(transport.IsValid() && transport.SchemaVersion() == 2u &&
				&transport != &FireSimulationTransportRecord::ForFuel(*v1[fuel]) &&
				transport.TemperatureMinK() == 250.0 && transport.TemperatureMaxK() == 3000.0 &&
				transport.StateTemperatureMinK() == 250.0 && transport.StateTemperatureMaxK() == 5000.0 &&
				transport.TemperatureKnotCount() == 111u && transport.FindSpecies(fuels[fuel].species) &&
				transport.LowTemperatureSidecarSHA256().size() == 64u,
				(label+" transport: 111 knots on [250, 3000] K inside the [250, 5000] K state domain").c_str());
			Check(transport.ViscosityPaS("N2",3000.0,mu3000) && transport.ViscosityPaS("N2",4500.0,mu4500) &&
				transport.ConductivityWPerMK("N2",3000.0,k3000) && transport.ConductivityWPerMK("N2",4500.0,k4500) &&
				mu3000 == mu4500 && k3000 == k4500 && transport.ViscosityPaS("N2",5000.0,mu4500) &&
				!transport.ViscosityPaS("N2",5000.5,mu4500) && !transport.ViscosityPaS("N2",249.5,muLow) &&
				transport.ViscosityPaS("N2",250.0,muLow),
				(label+" transport clamps lookups above 3000 K and rejects outside [250, 5000] K").c_str());
			std::array<double,6> fractions{{0.0,0.23,0.77,0.0,0.0,0.0}};
			double mixMu3000 = 0.0, mixK3000 = 0.0, mixMuHot = 0.0, mixKHot = 0.0;
			Check(transport.MixturePropertiesBySpeciesOrder(fractions.data(),6u,record,3000.0,mixMu3000,mixK3000) &&
				transport.MixturePropertiesBySpeciesOrder(fractions.data(),6u,record,4200.0,mixMuHot,mixKHot) &&
				mixMu3000 == mixMuHot && mixK3000 == mixKHot,
				(label+" ordered mixture transport clamps at 3000 K").c_str());
			// Published N2 at 250 K (Lemmon & Jacobsen 2004): mu = 15.5 uPa s, k = 22.3 mW/(m K).
			double kLow = 0.0;
			Check(transport.ConductivityWPerMK("N2",250.0,kLow) &&
				std::fabs(muLow-15.5e-6) <= 0.5e-6 && std::fabs(kLow-22.3e-3) <= 1.5e-3,
				(label+" N2 transport at 250 K matches published values").c_str());
		}
		// V1 transport keeps rejecting out of [300, 3000] K (no clamp).
		double mu = 0.0;
		Check(transportV1.SchemaVersion() == 1u && !transportV1.ViscosityPaS("N2",3500.0,mu) &&
			!transportV1.ViscosityPaS("N2",250.0,mu) && transportV1.ViscosityPaS("N2",3000.0,mu),
			"V1 transport still rejects lookups outside [300, 3000] K");
		Check(!FireSimulationPhaseThermochemistryRecordV2::GasV2("hydrogen").IsValid() &&
			FireSimulationMethaneRecord::FindPhysicalFuelV2ById("hydrogen") == nullptr,
			"unknown V2 fuels fail closed");
		// The V2 transport validator is live: a V2 record with a reject policy,
		// fewer knots, or a lost clamp policy is refused.
		const FireSimulationTransportRecord& methaneTransport = FireSimulationTransportRecord::OpenMethaneV2();
		RISECBOR64::Value transportValue;
		std::string error;
		Check(RISECBOR64::DecodeCanonical(methaneTransport.RecordBytes(),transportValue,&error),
			"V2 transport record decodes");
		FireSimulationTransportRecord reloadedTransport, v1TransportReader;
		std::string transportV1Error;
		Check(reloadedTransport.LoadCanonicalRecord(methaneTransport.RecordBytes(),nullptr,FireRecordSchema::V2) &&
			reloadedTransport.SchemaVersion() == 2u,"V2 transport record round-trips through the V2 reader");
		Check(!v1TransportReader.LoadCanonicalRecord(methaneTransport.RecordBytes(),&transportV1Error) &&
			transportV1Error.find("Phase 3 V2 record; this reader admits V1 only") != std::string::npos &&
			!v1TransportReader.LoadCanonicalRecord(transportV1.RecordBytes(),nullptr,FireRecordSchema::V2),
			"the V1 transport reader (default) refuses a V2 record, the V2 reader a V1 record: "+transportV1Error);
		auto transportRefusal = [&]( const RISECBOR64::Value& mutated ) {
			RISECBOR64::Bytes bytes;
			std::string why;
			FireSimulationTransportRecord candidate;
			if( !RISECBOR64::Encode(mutated,bytes,&why) ) return std::string("encode failed");
			if( candidate.LoadCanonicalRecord(bytes,&why,FireRecordSchema::V2) ) return std::string("accepted");
			return why;
		};
		const std::string policyError = transportRefusal(ReplaceFirstTransportPolicy(transportValue,"reject"));
		Check(policyError == "fire-simulation transport species is invalid",
			"V2 transport refuses a curve without the clamp policy: "+policyError);
		const std::string knotError = transportRefusal(TwoKnotFirstTransportCurve(transportValue));
		Check(knotError == "fire-simulation transport species is invalid",
			"V2 transport refuses a curve without its 111 knots: "+knotError);
		const std::string lookupError = transportRefusal(ReplaceMember(transportValue,
			"lookup_temperature_policy",RISECBOR64::Value::String("reject")));
		Check(lookupError == "V2 transport domains or clamp policy are invalid",
			"V2 transport refuses a record without the clamp lookup policy: "+lookupError);
		const std::string domainError = transportRefusal(ReplaceMember(transportValue,
			"state_temperature_domain_K",RISECBOR64::Value::ArrayValue({
				RISECBOR64::Value::Float(250.0),RISECBOR64::Value::Float(3000.0)})));
		Check(domainError == "V2 transport domains or clamp policy are invalid",
			"V2 transport refuses a state domain other than [250, 5000] K: "+domainError);
		const std::string sidecarError = transportRefusal(ReplaceMember(transportValue,
			"low_temperature_sidecar_sha256",RISECBOR64::Value::String(std::string(64,'a'))));
		Check(sidecarError == "V2 transport low-temperature sidecar is not the committed sidecar",
			"V2 transport refuses a sidecar digest other than the committed sidecar's: "+sidecarError);
		TestV2SemanticMutations();
	}

	template<class Record>
	std::string RejectionError( const RISECBOR64::Value& value )
	{
		RISECBOR64::Bytes bytes;
		std::string error;
		Record record;
		if( !RISECBOR64::Encode(value,bytes,&error) ) return error;
		if( record.LoadCanonicalRecord(bytes,&error) ) return std::string();
		return error;
	}

	double WilkePhi(
		const double propertyI,
		const double propertyJ,
		const double molecularWeightI,
		const double molecularWeightJ
		)
	{
		const double numerator = 1.0+std::sqrt(propertyI/propertyJ)*
			std::pow(molecularWeightJ/molecularWeightI,0.25);
		return numerator*numerator/std::sqrt(8.0*(1.0+molecularWeightI/molecularWeightJ));
	}

	double BinaryMixture(
		const double mass0, const double mass1,
		const double molecularWeight0, const double molecularWeight1,
		const double property0, const double property1,
		const double phiProperty0, const double phiProperty1
		)
	{
		const double mole0 = mass0/molecularWeight0;
		const double mole1 = mass1/molecularWeight1;
		const double x0 = mole0/(mole0+mole1);
		const double x1 = 1.0-x0;
		const double denominator0 = x0+x1*WilkePhi(
			phiProperty0,phiProperty1,molecularWeight0,molecularWeight1);
		const double denominator1 = x0*WilkePhi(
			phiProperty1,phiProperty0,molecularWeight1,molecularWeight0)+x1;
		return x0*property0/denominator0+x1*property1/denominator1;
	}
}

int main()
{
	const FireSimulationThermochemistryRecord& thermo =
		FireSimulationThermochemistryRecord::OpenSubsetV1();
	const FireSimulationMethaneRecord& methane =
		FireSimulationMethaneRecord::PhysicalV1();
	const FireSimulationTransportRecord& transport =
		FireSimulationTransportRecord::OpenV1();
	const FireSimulationGasOpacityRecord& opacity =
		FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
	Check(thermo.IsValid(),"embedded thermochemistry record loads");
	Check(methane.IsValid(),"complete physical methane record loads");
	Check(transport.IsValid(),"embedded transport record loads");
	Check(opacity.IsValid(),"embedded HITEMP Planck-mean record loads");
	Check(!thermo.IsPredictiveQualified(),"open thermochemistry subset remains preview-only");
	Check(!methane.IsPredictiveQualified(),
		"physical methane substrate retains only its explicit predictive-label blockers");
	Check(methane.SpeciesOrder() == std::vector<std::string>({
		"CH4","O2","N2","CO2","H2O","CO","C(gr)"}),
		"methane record owns the exact r51 species order");
	Check(methane.ElementOrder() == std::vector<std::string>({"C","H","O","N"}),
		"methane record carries every conserved element");
	Check(methane.ConservativeReconstruction().declaredRank == 3 &&
		methane.ConservativeReconstruction().nullity == 5 &&
		methane.NonadvectiveFluxProjection().declaredRank == 4 &&
		methane.NonadvectiveFluxProjection().nullity == 4,
		"real methane r56 independent-row A and C carry their exact ranks");
	const FireAcceptedStateFeasibilityEnvelope& feasibility=
		methane.AcceptedStateFeasibilityEnvelope();
	Check(feasibility.derivedUnionFactorEpsilon64==2384.0&&
		feasibility.kappaEpsilon64==4096.0&&
		feasibility.remapFactorEpsilon32==256.0&&
		feasibility.composedForceFactorEpsilon32==64.0&&
		feasibility.projectionFactorEpsilon32==256.0&&
		feasibility.sourcePacketFactorEpsilon32==128.0&&
		feasibility.derivedUnionFactorEpsilon32==960.0&&
		feasibility.kappaEpsilon32==1024.0&&
		feasibility.limiterOutwardFactorEpsilon64+
		feasibility.rowAccumulationFactorEpsilon64+
		feasibility.nullspaceProjectionFactorEpsilon64+
		feasibility.sourcePacketFactorEpsilon64+
		feasibility.ledgerReductionFactorEpsilon64==
			feasibility.derivedUnionFactorEpsilon64,
		"methane record carries r60 plus the derived resident binary32 precision class");
	std::vector<double> physicalReactionDelta(1,0.0);
	physicalReactionDelta.insert(physicalReactionDelta.end(),
		methane.PrimaryReactionDelta().begin(),methane.PrimaryReactionDelta().end());
	std::vector<double> projectedReactionDelta;
	double projectionDisplacement = 0.0;
	Check(methane.ConservativeReconstruction().Project(
		physicalReactionDelta,projectedReactionDelta) &&
		projectedReactionDelta.size() == physicalReactionDelta.size(),
		"r56 physical reaction direction projects through the certified kernel");
	if( projectedReactionDelta.size() == physicalReactionDelta.size() ) {
		for( std::size_t index=0; index<physicalReactionDelta.size(); ++index ) {
			projectionDisplacement = std::max(projectionDisplacement,
				std::fabs(projectedReactionDelta[index]-physicalReactionDelta[index]));
		}
	}
	Check(projectionDisplacement <= 8.0*std::numeric_limits<double>::epsilon(),
		"r56 physical reaction projection is a rounding-level no-op, never a repair");
	Check(std::fabs(methane.LowerHeatingValueJPerKG()-50027364.88044851) < 0.1 &&
		std::fabs(methane.StoichiometricOxygenKGPerKGFuel()-3.989263492008084) < 1.0e-12,
		"methane LHV and oxygen coefficient derive from the pinned CEA formation data");
	double defaultRadiativeFraction = 0.0, overriddenRadiativeFraction = 0.0;
	double referencedSootDensity = 0.0;
	Check(methane.PilotTemperatureK() == 600.0 &&
		methane.AutoignitionTemperatureK() == 810.4 &&
		methane.SootOxidationTemperatureK() == 1300.0 &&
		methane.SootYieldKGPerKGFuel() == 0.0,
		"methane exposes the r52 operational constants by their distinct taxonomy");
	Check(methane.ResolveRadiativeFraction(0,false,0.0,defaultRadiativeFraction) &&
		defaultRadiativeFraction == 0.2 &&
		methane.ResolveRadiativeFraction(
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
			true,0.14,overriddenRadiativeFraction) && overriddenRadiativeFraction == 0.14 &&
		!methane.ResolveRadiativeFraction("not-a-case-record",true,0.14,
			overriddenRadiativeFraction),
		"radiative fraction defaults from fuel and overrides only through a hashed case record");
	Check(methane.ResolveSootDensityKGPerM3(FireOpticsPreset::PredictiveV1(),
		referencedSootDensity) && referencedSootDensity == 1800.0 &&
		!methane.ResolveSootDensityKGPerM3(FireOpticsPreset::SyntheticRegressionV1(),
			referencedSootDensity),
		"methane soot density resolves only through the adopted optics record identity");
	std::vector<double> arbitraryFlux = {0.13,-0.22,0.31,-0.17,0.19,-0.07,0.11,-0.09};
	std::vector<double> projectedFlux;
	Check(methane.NonadvectiveFluxProjection().Project(arbitraryFlux,projectedFlux),
		"certified methane N_C projects an arbitrary raw flux");
	if( projectedFlux.size() == 8 ) {
		const FireCertifiedNullspace& closure = methane.NonadvectiveFluxProjection();
		for( std::size_t row=0; row<closure.constraintRows; ++row ) {
			double residual = 0.0;
			for( std::size_t column=0; column<closure.stateDimension; ++column ) {
				residual += closure.constraintMatrix[row*closure.stateDimension+column]*
					projectedFlux[column];
			}
			Check(std::fabs(residual) <= 2.0e-14,
				"projected methane flux satisfies every A plus sum-J row");
		}
	}
	RISECBOR64::Value nearRankFixture, wrongSubspaceFixture;
	std::string fixtureError;
	const RISECBOR64::Bytes& nearRankBytes =
		FireSimulationSolverFixtureRecords::NearRankDeficientV1();
	const RISECBOR64::Bytes& wrongSubspaceBytes =
		FireSimulationSolverFixtureRecords::CorrectRankWrongSubspaceV1();
	Check(RISECBOR64::DecodeCanonical(nearRankBytes,nearRankFixture,&fixtureError) &&
		RISECBOR64::DecodeCanonical(wrongSubspaceBytes,wrongSubspaceFixture,&fixtureError),
		"synthetic solver RED records decode canonically");
	Check(nearRankFixture.Find("record_class") &&
		nearRankFixture.Find("record_class")->GetText() == "synthetic_verification_fixture" &&
		wrongSubspaceFixture.Find("record_class") &&
		wrongSubspaceFixture.Find("record_class")->GetText() == "synthetic_verification_fixture" &&
		RISECBOR64::SHA256Hex(nearRankBytes) != RISECBOR64::SHA256Hex(wrongSubspaceBytes),
		"contrived rank and wrong-subspace fixtures have distinct non-preset identities");
	FireSimulationMethaneRecord fixtureAsPreset;
	Check(!fixtureAsPreset.LoadCanonicalRecord(nearRankBytes) &&
		!fixtureAsPreset.LoadCanonicalRecord(wrongSubspaceBytes),
		"synthetic solver fixtures can never load as the physical methane preset");
	std::string nearRankRejection, wrongSubspaceRejection;
	Check(FireSimulationSolverFixtureRecords::RejectsCandidateCertificate(
		nearRankBytes,&nearRankRejection) &&
		FireSimulationSolverFixtureRecords::RejectsCandidateCertificate(
			wrongSubspaceBytes,&wrongSubspaceRejection),
		"synthetic RED candidates reach and fail the shared production certificate validator");
	double methaneCp = 0.0, methaneHs = 0.0, methaneRecoveredTemperature = 0.0;
	const std::vector<std::pair<std::string,double> > methaneMixture = {
		{"CH4",0.1},{"O2",0.2},{"N2",0.7}
	};
	const double orderedMethaneMixture[7]={0.1,0.2,0.7,0.0,0.0,0.0,0.0};
	double orderedMethaneCp[7]={};
	double methaneEnergy = 0.0,orderedMethaneEnergy=0.0,orderedMethaneTemperature=0.0;
	Check(methane.CpJPerKGK("CH4",1000.0,methaneCp) && methaneCp > 0.0 &&
		methane.CpBySpeciesOrderJPerKGK(1000.0,orderedMethaneCp,7) &&
		orderedMethaneCp[0]==methaneCp &&
		methane.SensibleEnthalpyJPerKG("CO2",1000.0,methaneHs) && methaneHs > 0.0 &&
		methane.MixtureSensibleEnergyJPerM3(methaneMixture,1000.0,methaneEnergy) &&
		methane.InvertMixtureTemperatureK(methaneMixture,methaneEnergy,
			methaneRecoveredTemperature) &&
		methane.MixtureSensibleEnergyBySpeciesOrderJPerM3(orderedMethaneMixture,7,
			1000.0,orderedMethaneEnergy) && orderedMethaneEnergy==methaneEnergy &&
		methane.InvertMixtureTemperatureBySpeciesOrderK(orderedMethaneMixture,7,
			orderedMethaneEnergy,orderedMethaneTemperature) &&
		orderedMethaneTemperature==methaneRecoveredTemperature &&
		std::fabs(methaneRecoveredTemperature-1000.0) < 1.0e-9,
		"the physical methane record's ordered and named cp, h_s and inversion paths agree bitwise");
	double namedMethaneMu=0.0,namedMethaneK=0.0,orderedMethaneMu=0.0,orderedMethaneK=0.0;
	Check(transport.MixtureViscosityPaS(methaneMixture,methane,1000.0,namedMethaneMu)&&
		transport.MixtureConductivityWPerMK(methaneMixture,methane,1000.0,namedMethaneK)&&
		transport.MixturePropertiesBySpeciesOrder(orderedMethaneMixture,6,methane,1000.0,
			orderedMethaneMu,orderedMethaneK)&&orderedMethaneMu==namedMethaneMu&&
		orderedMethaneK==namedMethaneK,
		"the methane transport record's ordered Wilke/WMS path is bitwise identical");
	Check(!transport.IsPredictiveQualified(),"transport fit uncertainty remains preview-only");
	Check(thermo.PredictiveBlockers().size() == 7,
		"thermochemistry exposes every unresolved licensed/estimation field");
	Check(transport.PredictiveBlockers().size() == 1,
		"transport exposes its unpublished-fit uncertainty blocker");
	Check(!thermo.RecordId().empty() && !transport.RecordId().empty(),
		"canonical records have content identities");
	Check(thermo.TemperatureMinK() == 300.0 && thermo.TemperatureMaxK() == 5000.0,
		"thermochemistry common domain is frozen");
	Check(transport.TemperatureMinK() == 300.0 && transport.TemperatureMaxK() == 3000.0,
		"transport common domain is frozen");
	Check(opacity.TemperatureMinK() == 300.0 && opacity.TemperatureMaxK() == 2500.0,
		"Planck-mean record exposes its certified continuous temperature domain");
	Check(opacity.FindSpecies("H2O") && opacity.FindSpecies("CO2") &&
		!opacity.FindSpecies("N2"),"Planck-mean record has the exact adopted species inventory");
	double opacityValue = 0.0, opacityGasDerivative = 0.0;
	double opacityRadiationDerivative = 0.0;
	Check(opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",300.0,300.0,
		opacityValue,opacityGasDerivative,opacityRadiationDerivative) &&
		std::fabs(opacityValue-2.1374710395e-24) <= 2.0e-12*2.1374710395e-24,
		"H2O Planck-mean anchor matches the committed full HITEMP table");
	Check(opacity.PlanckMeanCrossSectionM2PerMolecule("CO2",300.0,300.0,
		opacityValue,opacityGasDerivative,opacityRadiationDerivative) &&
		std::fabs(opacityValue-1.0756050218e-24) <= 2.0e-12*1.0756050218e-24,
		"CO2 Planck-mean anchor matches the committed full HITEMP table");
	const double interiorGasTemperature = 923.25;
	const double interiorRadiationTemperature = 1476.75;
	Check(opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",interiorGasTemperature,
		interiorRadiationTemperature,opacityValue,opacityGasDerivative,
		opacityRadiationDerivative),
		"Planck-mean record evaluates arbitrary interior solver temperatures");
	const double derivativeStepK = 1.0e-2;
	double plusValue = 0.0, minusValue = 0.0, derivativeScratch0 = 0.0;
	double derivativeScratch1 = 0.0;
	opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",
		interiorGasTemperature+derivativeStepK,interiorRadiationTemperature,
		plusValue,derivativeScratch0,derivativeScratch1);
	opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",
		interiorGasTemperature-derivativeStepK,interiorRadiationTemperature,
		minusValue,derivativeScratch0,derivativeScratch1);
	const double differencedGasDerivative =
		(plusValue-minusValue)/(2.0*derivativeStepK);
	Check(std::fabs(opacityGasDerivative-differencedGasDerivative) <=
		2.0e-8*std::max(std::fabs(opacityGasDerivative),1.0e-300),
		"analytic gas-temperature partial matches an independent central difference");
	opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",interiorGasTemperature,
		interiorRadiationTemperature+derivativeStepK,plusValue,
		derivativeScratch0,derivativeScratch1);
	opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",interiorGasTemperature,
		interiorRadiationTemperature-derivativeStepK,minusValue,
		derivativeScratch0,derivativeScratch1);
	const double differencedRadiationDerivative =
		(plusValue-minusValue)/(2.0*derivativeStepK);
	Check(std::fabs(opacityRadiationDerivative-differencedRadiationDerivative) <=
		2.0e-8*std::max(std::fabs(opacityRadiationDerivative),1.0e-300),
		"analytic radiation-temperature partial matches an independent central difference");
	double gasDerivativeMinimum = 0.0, gasDerivativeMaximum = 0.0;
	double radiationDerivativeMinimum = 0.0, radiationDerivativeMaximum = 0.0;
	Check(opacity.PlanckMeanDerivativeEnclosure("H2O",900.0,950.0,1450.0,1500.0,
		gasDerivativeMinimum,gasDerivativeMaximum,radiationDerivativeMinimum,
		radiationDerivativeMaximum) &&
		opacityGasDerivative >= gasDerivativeMinimum &&
		opacityGasDerivative <= gasDerivativeMaximum &&
		opacityRadiationDerivative >= radiationDerivativeMinimum &&
		opacityRadiationDerivative <= radiationDerivativeMaximum,
		"certified derivative enclosure contains the interior analytic partials");
	Check(!opacity.PlanckMeanCrossSectionM2PerMolecule("H2O",299.999,300.0,
		opacityValue,opacityGasDerivative,opacityRadiationDerivative) &&
		!opacity.PlanckMeanCrossSectionM2PerMolecule("CO2",2500.001,2500.0,
		opacityValue,opacityGasDerivative,opacityRadiationDerivative),
		"Planck-mean lookup rejects both sides of its certified domain");
	Check(transport.TurbulentPrandtl() == 0.7 && transport.TurbulentSchmidt() == 0.7,
		"turbulent transport constants come from the record");
	Check(transport.VremanCv() == 0.07 && transport.VremanCnu() == 0.1,
		"Vreman constants come from the record");
	Check(transport.ChemicalTimeS() == 1.0e-4 &&
		transport.CriticalFlameTemperatureK() == 1700.0,
		"reaction closure constants come from the record");
	const double zeroGradient[3][3] = {};
	const double directionalWidths[3] = {0.5,0.25,0.125};
	double eddyViscosity = -1.0;
	Check(transport.VremanEddyViscosityM2PerS(
		zeroGradient,directionalWidths,eddyViscosity) && eddyViscosity == 0.0,
		"Vreman zero-gradient rule returns zero without division");
	const double directionalGradient[3][3] = {
		{1.0,0.0,0.0},
		{0.0,2.0,0.0},
		{0.0,0.0,0.0}
	};
	Check(transport.VremanEddyViscosityM2PerS(
		directionalGradient,directionalWidths,eddyViscosity) &&
		NearRelative(eddyViscosity,0.07*std::sqrt(0.0625/5.0),1.0e-14),
		"directional linear gradient matches an independent Vreman evaluation");
	double molecularD = 0.0, sgsD = 0.0, totalD = 0.0;
	double effectiveMu = 0.0, effectiveK = 0.0;
	Check(transport.EffectiveTransport(1.8e-5,0.03,1.2,1000.0,eddyViscosity,false,
		molecularD,sgsD,totalD,effectiveMu,effectiveK) &&
		NearRelative(molecularD,0.03/1200.0,1.0e-14) &&
		NearRelative(sgsD,eddyViscosity/0.7,1.0e-14) &&
		NearRelative(totalD,molecularD+sgsD,1.0e-14) &&
		NearRelative(effectiveMu,1.8e-5+1.2*eddyViscosity,1.0e-14) &&
		NearRelative(effectiveK,0.03+1200.0*eddyViscosity/0.7,1.0e-14),
		"LES effective transport follows the record-owned relationships");
	Check(transport.EffectiveTransport(1.8e-5,0.03,1.2,1000.0,eddyViscosity,true,
		molecularD,sgsD,totalD,effectiveMu,effectiveK) && sgsD == 0.0 &&
		NearRelative(totalD,0.03/1200.0,1.0e-14) && effectiveMu == 1.8e-5 &&
		effectiveK == 0.03,
		"DNS retains molecular transport and zeros SGS transport");
	const FireThermochemistrySpecies* pentacosane = thermo.FindSpecies(
		"C25H52,n-pentacosane");
	Check(pentacosane &&
		pentacosane->molecularWeightKGPerKMol == 352.68038 &&
		pentacosane->formationEnthalpyJPerKMol == -560548000.0,
		"pentacosane uses the frozen C4-C8 CH2-increment extrapolation");
	Check(!thermo.FindSpecies("C6H10O5,levoglucosan"),
		"owner-gated levoglucosan vapor has no placeholder species values");
	double pentacosaneCp = 0.0, unused = 0.0;
	Check(thermo.CpJPerKGK("C25H52,n-pentacosane",200.0,pentacosaneCp) &&
		NearRelative(pentacosaneCp,1234.0330224466995,1.0e-12),
		"pentacosane low-temperature extension matches the frozen fit");
	Check(thermo.CpJPerKGK("C25H52,n-pentacosane",5000.0,pentacosaneCp) &&
		NearRelative(pentacosaneCp,4146.221423899239,1.0e-12),
		"pentacosane high-temperature endpoint matches the frozen fit");
	Check(!thermo.CpJPerKGK("C25H52,n-pentacosane",199.999,unused) &&
		!thermo.CpJPerKGK("C25H52,n-pentacosane",5000.001,unused),
		"pentacosane rejects both sides of its certified domain");
	Check(!thermo.CpJPerKGK("C6H10O5,levoglucosan",300.0,unused),
		"owner-gated levoglucosan vapor fails closed at lookup");
	const std::vector<std::pair<std::string,double> > waxOnly = {
		{"C25H52,n-pentacosane",1.0}
	};
	for( const double expectedTemperature : {200.0,250.0,5000.0} ) {
		double energy = 0.0, recovered = 0.0;
		Check(thermo.MixtureSensibleEnergyJPerM3(
			waxOnly,expectedTemperature,energy) &&
			thermo.InvertMixtureTemperatureK(waxOnly,energy,recovered) &&
			NearRelative(recovered,expectedTemperature,2.0e-13),
			"pentacosane dynamic-domain energy inversion round trips");
	}

	struct CpAnchor { const char* id; double value; };
	const CpAnchor cpAnchors[] = {
		{"N2",1039.681805865883}, {"O2",918.3889267122223},
		{"CO2",845.7241586606975}, {"CH4",2229.1012890483366},
		{"C(gr)",715.3172165262429}
	};
	for( const CpAnchor& anchor : cpAnchors ) {
		double cp = 0.0, enthalpy = 1.0;
		Check(thermo.CpJPerKGK(anchor.id,300.0,cp),"cp anchor evaluates");
		Check(NearRelative(cp,anchor.value,1.0e-12),"cp anchor matches frozen NASA-9 input");
		Check(thermo.SensibleEnthalpyJPerKG(anchor.id,300.0,enthalpy),
			"reference sensible enthalpy evaluates");
		Check(std::fabs(enthalpy) <= 1.0e-8,"h_s(T_ref) is zero");
	}
	Check(thermo.CpJPerKGK("N2",200.0,unused),
		"NASA species retains its certified 200 K lower endpoint");
	Check(!thermo.CpJPerKGK("N2",199.999,unused),"cp rejects below-domain lookup");
	Check(!thermo.CpJPerKGK("N2",5000.001,unused),"cp rejects above-domain lookup");

	const std::vector<std::pair<std::string,double> > densities = {
		{"N2",0.8}, {"O2",0.2}, {"C(gr)",0.001}
	};
	for( const double expectedTemperature : {300.0,1000.0,5000.0} ) {
		double energy = 0.0, recovered = 0.0;
		Check(thermo.MixtureSensibleEnergyJPerM3(densities,expectedTemperature,energy),
			"mixture sensible energy evaluates");
		Check(thermo.InvertMixtureTemperatureK(densities,energy,recovered),
			"bracketed temperature inversion succeeds");
		Check(NearRelative(recovered,expectedTemperature,2.0e-13),
			"bracketed inversion recovers the source temperature");
	}
	double lowEnergy = 0.0, highEnergy = 0.0;
	thermo.MixtureSensibleEnergyJPerM3(densities,300.0,lowEnergy);
	thermo.MixtureSensibleEnergyJPerM3(densities,5000.0,highEnergy);
	Check(!thermo.InvertMixtureTemperatureK(densities,lowEnergy-1.0,unused),
		"temperature inversion rejects energy below its certified bracket");
	Check(!thermo.InvertMixtureTemperatureK(densities,highEnergy+1.0,unused),
		"temperature inversion rejects energy above its certified bracket");

	double n2Mu = 0.0, n2K = 0.0, o2Mu = 0.0, o2K = 0.0, waterMu = 0.0;
	Check(transport.ViscosityPaS("N2",300.0,n2Mu),"N2 viscosity evaluates");
	Check(transport.ConductivityWPerMK("N2",300.0,n2K),"N2 conductivity evaluates");
	Check(transport.ViscosityPaS("O2",300.0,o2Mu),"O2 viscosity evaluates");
	Check(transport.ConductivityWPerMK("O2",300.0,o2K),"O2 conductivity evaluates");
	Check(transport.ViscosityPaS("H2O",300.0,waterMu),
		"water-vapor transport covers the common lower bound");
	Check(NearRelative(n2Mu,1.8085469882167593e-5,1.0e-12) &&
		NearRelative(n2K,0.026450903656755405,1.0e-12),
		"transport anchors match the frozen GRI/Cantera evaluation");
	Check(!transport.ViscosityPaS("N2",299.999,unused),
		"transport rejects below-domain lookup");
	Check(!transport.ConductivityWPerMK("N2",3000.001,unused),
		"transport rejects above-domain lookup");

	const std::vector<std::pair<std::string,double> > pure = {{"N2",4.0}};
	double mixtureMu = 0.0, mixtureK = 0.0;
	Check(transport.MixtureViscosityPaS(pure,thermo,300.0,mixtureMu) &&
		NearRelative(mixtureMu,n2Mu,1.0e-14),"Wilke pure-component limit is exact");
	Check(transport.MixtureConductivityWPerMK(pure,thermo,300.0,mixtureK) &&
		NearRelative(mixtureK,n2K,1.0e-14),"WMS pure-component limit is exact");
	const std::vector<std::pair<std::string,double> > binary = {{"N2",0.7},{"O2",0.3}};
	const std::vector<std::pair<std::string,double> > permuted = {{"O2",3.0},{"N2",7.0}};
	double permutedMu = 0.0, permutedK = 0.0;
	Check(transport.MixtureViscosityPaS(binary,thermo,300.0,mixtureMu) &&
		transport.MixtureViscosityPaS(permuted,thermo,300.0,permutedMu) &&
		NearRelative(mixtureMu,permutedMu,1.0e-14),
		"Wilke mixing is permutation and scale invariant");
	Check(transport.MixtureConductivityWPerMK(binary,thermo,300.0,mixtureK) &&
		transport.MixtureConductivityWPerMK(permuted,thermo,300.0,permutedK) &&
		NearRelative(mixtureK,permutedK,1.0e-14),
		"WMS mixing is permutation and scale invariant");
	const FireThermochemistrySpecies* n2 = thermo.FindSpecies("N2");
	const FireThermochemistrySpecies* o2 = thermo.FindSpecies("O2");
	Check(n2 && o2,"transport mixture species have thermochemistry weights");
	if( n2 && o2 ) {
		const double expectedMu = BinaryMixture(0.7,0.3,n2->molecularWeightKGPerKMol,
			o2->molecularWeightKGPerKMol,n2Mu,o2Mu,n2Mu,o2Mu);
		const double expectedK = BinaryMixture(0.7,0.3,n2->molecularWeightKGPerKMol,
			o2->molecularWeightKGPerKMol,n2K,o2K,n2Mu,o2Mu);
		Check(NearRelative(mixtureMu,expectedMu,1.0e-14),
			"Wilke mixture matches an independent equation evaluation");
		Check(NearRelative(mixtureK,expectedK,1.0e-14),
			"WMS mixture matches an independent equation evaluation");
	}

	RISECBOR64::Value thermoValue, methaneValue, transportValue, opacityRecordValue;
	std::string error;
	Check(RISECBOR64::DecodeCanonical(thermo.RecordBytes(),thermoValue,&error),
		"thermochemistry record decodes canonically");
	Check(RISECBOR64::DecodeCanonical(methane.RecordBytes(),methaneValue,&error),
		"physical methane record decodes canonically");
	Check(RISECBOR64::DecodeCanonical(transport.RecordBytes(),transportValue,&error),
		"transport record decodes canonically");
	Check(RISECBOR64::DecodeCanonical(opacity.RecordBytes(),opacityRecordValue,&error),
		"Planck-mean record decodes canonically");
	RISECBOR64::Value encodedPentacosane;
	for( const auto& species : thermoValue.Find("species")->GetArray() ) {
		if( species.Find("species_id") &&
			species.Find("species_id")->GetText() == "C25H52,n-pentacosane" ) {
			encodedPentacosane = species;
		}
	}
	const RISECBOR64::Value* pentacosaneCertificate =
		encodedPentacosane.Find("assumption_bound_certificate");
	Check(pentacosaneCertificate &&
		pentacosaneCertificate->Find("source_species") &&
		pentacosaneCertificate->Find("source_species")->GetArray().size() == 5 &&
		pentacosaneCertificate->Find("maximum_cp_magnitude_J_per_kg_K") &&
		pentacosaneCertificate->Find("maximum_cp_magnitude_J_per_kg_K")->GetFloat() > 0.0,
		"pentacosane record carries its nonzero C4-C8 residual certificate");
	if( pentacosaneCertificate ) {
		RISECBOR64::Value mutatedCertificate = ReplaceMember(*pentacosaneCertificate,
			"added_CH2",RISECBOR64::Value::Float(16.0));
		Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
			thermoValue,"C25H52,n-pentacosane","assumption_bound_certificate",
			mutatedCertificate)),
			"pentacosane rejects a mutated CH2 extrapolation certificate");
		mutatedCertificate = RemoveMember(*pentacosaneCertificate,"corroboration_only");
		Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
			thermoValue,"C25H52,n-pentacosane","assumption_bound_certificate",
			mutatedCertificate)),
			"pentacosane requires the corroboration-only audit marker");
	}
	const RISECBOR64::Value pentacosaneMW = *encodedPentacosane.Find(
		"molecular_weight_kg_per_kmol");
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","molecular_weight_kg_per_kmol",
		ReplaceMember(pentacosaneMW,"value",RISECBOR64::Value::Float(352.0)))),
		"pentacosane operational molecular weight is bound to its derivation");
	RISECBOR64::Value pentacosaneMWUncertainty = *pentacosaneMW.Find("uncertainty");
	pentacosaneMWUncertainty = ReplaceMember(pentacosaneMWUncertainty,"magnitude",
		RISECBOR64::Value::Float(0.0));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","molecular_weight_kg_per_kmol",
		ReplaceMember(pentacosaneMW,"uncertainty",pentacosaneMWUncertainty))),
		"pentacosane rejects a zeroed operational uncertainty magnitude");
	pentacosaneMWUncertainty = ReplaceMember(*pentacosaneMW.Find("uncertainty"),"basis",
		RISECBOR64::Value::String("mutated basis"));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","molecular_weight_kg_per_kmol",
		ReplaceMember(pentacosaneMW,"uncertainty",pentacosaneMWUncertainty))),
		"pentacosane binds its operational uncertainty basis");
	RISECBOR64::Value pentacosaneMWProvenance = *pentacosaneMW.Find("provenance");
	pentacosaneMWProvenance = ReplaceMember(pentacosaneMWProvenance,"citation",
		RISECBOR64::Value::String("mutated citation"));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","molecular_weight_kg_per_kmol",
		ReplaceMember(pentacosaneMW,"provenance",pentacosaneMWProvenance))),
		"pentacosane binds its operational CEA provenance");
	const RISECBOR64::Value pentacosaneFormation = *encodedPentacosane.Find(
		"formation_enthalpy_J_per_kmol_298p15K");
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","formation_enthalpy_J_per_kmol_298p15K",
		ReplaceMember(pentacosaneFormation,"value",RISECBOR64::Value::Float(-1.0)))),
		"pentacosane formation enthalpy is bound to its derivation");
	RISECBOR64::Value pentacosaneModel = *encodedPentacosane.Find("cp_hs_model");
	RISECBOR64::Value pentacosaneMetadata = *pentacosaneModel.Find("table_metadata");
	RISECBOR64::Value pentacosaneModelUncertainty = *pentacosaneMetadata.Find("uncertainty");
	pentacosaneModelUncertainty = ReplaceMember(pentacosaneModelUncertainty,"magnitude",
		RISECBOR64::Value::Float(0.0));
	pentacosaneMetadata = ReplaceMember(pentacosaneMetadata,"uncertainty",
		pentacosaneModelUncertainty);
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","cp_hs_model",
		ReplaceMember(pentacosaneModel,"table_metadata",pentacosaneMetadata))),
		"pentacosane cp model rejects a zeroed residual uncertainty");
	RISECBOR64::Value::Values pentacosaneSegments = pentacosaneModel.Find(
		"segments")->GetArray();
	RISECBOR64::Value::Values unusedNasaCoefficients = pentacosaneSegments[0].Find(
		"coefficients")->GetArray();
	unusedNasaCoefficients[8] = RISECBOR64::Value::Float(0.0);
	pentacosaneSegments[0] = ReplaceMember(pentacosaneSegments[0],"coefficients",
		RISECBOR64::Value::ArrayValue(unusedNasaCoefficients));
	pentacosaneModel = ReplaceMember(pentacosaneModel,"segments",
		RISECBOR64::Value::ArrayValue(pentacosaneSegments));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceThermoSpeciesMember(
		thermoValue,"C25H52,n-pentacosane","cp_hs_model",pentacosaneModel)),
		"pentacosane binds even non-operational NASA-9 provenance coefficients");
	RISECBOR64::Value::Values withoutPentacosane;
	for( const auto& species : thermoValue.Find("species")->GetArray() ) {
		if( species.Find("species_id")->GetText() != "C25H52,n-pentacosane" ) {
			withoutPentacosane.push_back(species);
		}
	}
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"species",RISECBOR64::Value::ArrayValue(withoutPentacosane))),
		"the approved pentacosane species is mandatory in this record version");
	RISECBOR64::Value::Values missingStubs = thermoValue.Find(
		"missing_required_records")->GetArray();
	RISECBOR64::Value::Members placeholderStub = missingStubs[0].GetMap();
	placeholderStub.push_back(std::make_pair(std::string("cp_placeholder"),
		RISECBOR64::Value::Float(1.0)));
	missingStubs[0] = RISECBOR64::Value::MapValue(placeholderStub);
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"missing_required_records",RISECBOR64::Value::ArrayValue(missingStubs))),
		"owner-gated species stub rejects placeholder physical values");
	missingStubs = thermoValue.Find("missing_required_records")->GetArray();
	std::reverse(missingStubs.begin(),missingStubs.end());
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"missing_required_records",RISECBOR64::Value::ArrayValue(missingStubs))),
		"owner-gated missing-record stubs have a frozen role order");
	missingStubs = thermoValue.Find("missing_required_records")->GetArray();
	missingStubs[1] = ReplaceMember(missingStubs[1],"status",
		RISECBOR64::Value::String("available"));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"missing_required_records",RISECBOR64::Value::ArrayValue(missingStubs))),
		"owner-gated condensed stub cannot claim availability");
	missingStubs = thermoValue.Find("missing_required_records")->GetArray();
	missingStubs[0] = ReplaceMember(missingStubs[0],"failure_policy",
		RISECBOR64::Value::String("use_placeholder"));
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"missing_required_records",RISECBOR64::Value::ArrayValue(missingStubs))),
		"owner-gated vapor stub cannot weaken fail-closed policy");
	const char* closureRelationshipFields[] = {
		"molecular_diffusivity_relationship",
		"sgs_diffusivity_relationship",
		"total_diffusivity_relationship",
		"effective_conductivity_relationship",
		"effective_viscosity_relationship",
		"shared_diffusivity_rule",
		"dns_sgs_rule",
		"vreman_alpha_relationship",
		"vreman_beta_relationship",
		"vreman_B_beta_relationship",
		"vreman_nu_sgs_relationship",
		"vreman_nonnegative_B_rule",
		"vreman_zero_denominator_rule"
	};
	for( const char* field : closureRelationshipFields ) {
		const RISECBOR64::Value mutated = ReplaceEnvelopeValue(
			transportValue,field,"mutated");
		Check(mutated.Find(field) && mutated.Find(field)->Find("value") &&
			mutated.Find(field)->Find("value")->GetText() == "mutated",
			"transport closure mutation fixture changes the intended field");
		RISECBOR64::Bytes mutatedBytes;
		std::string mutationError;
		FireSimulationTransportRecord mutatedRecord;
		const bool mutationEncoded = RISECBOR64::Encode(
			mutated,mutatedBytes,&mutationError);
		Check(mutationEncoded,"transport closure mutation encodes canonically");
		Check(mutationEncoded &&
			!mutatedRecord.LoadCanonicalRecord(mutatedBytes,&mutationError),
			"transport rejects a mutated closure relationship");
	}
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"predictive_blockers",RISECBOR64::Value::ArrayValue({}))),
		"preview record rejects an empty blocker list");
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceFirstThermoSegmentMember(
		thermoValue,"certified_cp_lower_J_per_kg_K",RISECBOR64::Value::Float(1.0e30))),
		"thermochemistry rejects a false cp certificate");
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceFirstThermoSegmentMember(
		thermoValue,"hs_offset_J_per_kg",RISECBOR64::Value::Float(1.0))),
		"thermochemistry rejects a broken h_s reference/continuity constraint");
	RISECBOR64::Value::Values overflowingCoefficients = thermoValue.Find("species")->
		GetArray()[0].Find("cp_hs_model")->Find("segments")->GetArray()[0].Find(
			"coefficients")->GetArray();
	overflowingCoefficients[6] = RISECBOR64::Value::Float(
		std::numeric_limits<double>::max());
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceFirstThermoSegmentMember(
		thermoValue,"coefficients",RISECBOR64::Value::ArrayValue(overflowingCoefficients))),
		"thermochemistry rejects finite coefficients with non-finite evaluated properties");
	Check(Rejects<FireSimulationTransportRecord>(ReplaceFirstTransportPolicy(
		transportValue,"clamp")),"transport rejects a non-reject out-of-domain policy");
	Check(Rejects<FireSimulationTransportRecord>(UnderstateFirstDerivativeEnclosure(
		transportValue)),"transport rejects a false derivative enclosure");
	Check(Rejects<FireSimulationTransportRecord>(TwoKnotFirstTransportCurve(
		transportValue)),"two-knot transport input is handled without out-of-bounds access");
	RISECBOR64::Value extremeSegment = ReplaceFirstThermoSegmentMember(thermoValue,
		"temperature_min_K",RISECBOR64::Value::Float(1.0e16));
	extremeSegment = ReplaceFirstThermoSegmentMember(extremeSegment,
		"temperature_max_K",RISECBOR64::Value::Float(1.0e16+4.0));
	Check(Rejects<FireSimulationThermochemistryRecord>(extremeSegment),
		"extreme malformed segment rejects before certificate iteration");
	const RISECBOR64::Value hugeDomain = HugeFiniteThermoDomain(thermoValue);
	double hugeDomainMaximum = 0.0;
	for( const auto& species : hugeDomain.Find("species")->GetArray() ) {
		if( species.Find("species_id")->GetText() == "N2" ) {
			hugeDomainMaximum = species.Find("cp_hs_model")->Find(
				"temperature_domain_K")->GetArray()[1].GetFloat();
		}
	}
	Check(hugeDomainMaximum == 1.0e307,
		"huge-domain mutation fixture changes the intended species endpoint");
	RISECBOR64::Bytes hugeDomainBytes;
	std::string hugeDomainError;
	FireSimulationThermochemistryRecord hugeDomainRecord;
	const bool hugeDomainEncoded = RISECBOR64::Encode(
		hugeDomain,hugeDomainBytes,&hugeDomainError);
	Check(hugeDomainEncoded,"huge-domain mutation encodes canonically");
	const bool hugeDomainRejected = hugeDomainEncoded &&
		!hugeDomainRecord.LoadCanonicalRecord(hugeDomainBytes,&hugeDomainError) &&
		!hugeDomainError.empty();
	Check(hugeDomainRejected,
		"thermochemistry rejects a finite huge domain whose endpoint enthalpy overflows");
	const std::vector<std::pair<std::string,double> > overflowingDensities = {
		{"N2",std::numeric_limits<double>::max()},
		{"O2",std::numeric_limits<double>::max()}
	};
	Check(!thermo.MixtureSensibleEnergyJPerM3(overflowingDensities,300.0,unused),
		"mixture energy rejects overflowing mass accumulation");
	FireSimulationThermochemistryRecord invalidatedThermo;
	Check(invalidatedThermo.LoadCanonicalRecord(thermo.RecordBytes()),
		"reload regression starts from a valid thermochemistry record");
	const RISECBOR64::Bytes malformedBytes(1,0xff);
	Check(!invalidatedThermo.LoadCanonicalRecord(malformedBytes) &&
		!invalidatedThermo.IsValid() && invalidatedThermo.RecordBytes().empty() &&
		!invalidatedThermo.FindSpecies("N2"),
		"failed reload clears all previously valid thermochemistry state");
	Check(!transport.MixtureViscosityPaS(binary,invalidatedThermo,300.0,unused),
		"transport rejects an invalid thermochemistry dependency");
	Check(Rejects<FireSimulationThermochemistryRecord>(RemoveMember(thermoValue,"version")),
		"thermochemistry requires an aggregate record version");
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,"version",
		RISECBOR64::Value::String("2.0.0"))),
		"thermochemistry rejects an unsupported aggregate record version");
	Check(Rejects<FireSimulationTransportRecord>(ReplaceMember(transportValue,"version",
		RISECBOR64::Value::String("2.0.0"))),
		"transport rejects an unsupported aggregate record version");
	RISECBOR64::Value referenceTemperature = *thermoValue.Find("reference_temperature_K");
	RISECBOR64::Value referenceUncertainty = *referenceTemperature.Find("uncertainty");
	referenceUncertainty = ReplaceMember(referenceUncertainty,"magnitude",
		RISECBOR64::Value::Bool(false));
	referenceTemperature = ReplaceMember(referenceTemperature,"uncertainty",referenceUncertainty);
	Check(Rejects<FireSimulationThermochemistryRecord>(ReplaceMember(thermoValue,
		"reference_temperature_K",referenceTemperature)),
		"uncertainty magnitude type is fail-closed");
	FireSimulationTransportRecord invalidatedTransport;
	Check(invalidatedTransport.LoadCanonicalRecord(transport.RecordBytes()),
		"reload regression starts from a valid transport record");
	Check(!invalidatedTransport.LoadCanonicalRecord(malformedBytes) &&
		!invalidatedTransport.IsValid() && invalidatedTransport.RecordBytes().empty() &&
		!invalidatedTransport.FindSpecies("N2"),
		"failed reload clears all previously valid transport state");
	RISECBOR64::Value reconstruction = *methaneValue.Find("conservative_reconstruction_v1");
	RISECBOR64::Value exactConstraint = *reconstruction.Find("constraint_matrix");
	RISECBOR64::Value::Values constraintRows = exactConstraint.Find("entries")->GetArray();
	RISECBOR64::Value::Values firstConstraintRow = constraintRows[0].GetArray();
	firstConstraintRow[0] = ReplaceMember(firstConstraintRow[0],"numerator",
		RISECBOR64::Value::String("123456789"));
	constraintRows[0] = RISECBOR64::Value::ArrayValue(firstConstraintRow);
	exactConstraint = ReplaceMember(exactConstraint,"entries",
		RISECBOR64::Value::ArrayValue(constraintRows));
	reconstruction = ReplaceMember(reconstruction,"constraint_matrix",exactConstraint);
	const std::string falseRankError = RejectionError<FireSimulationMethaneRecord>(
		ReplaceMember(methaneValue,"conservative_reconstruction_v1",reconstruction));
	Check(falseRankError.find("not the adopted physical preset") != std::string::npos,
		"mutating physical A is rejected at the adopted-record identity boundary");
	RISECBOR64::Value fluxClosure = *methaneValue.Find("nonadvective_flux_projection_v1");
	RISECBOR64::Value numericalBasis = *fluxClosure.Find("orthonormal_nullspace");
	RISECBOR64::Value::Values basisRows = numericalBasis.Find("entries")->GetArray();
	RISECBOR64::Value::Values basisFirstRow = basisRows[0].GetArray();
	basisFirstRow[0] = RISECBOR64::Value::Float(basisFirstRow[0].GetFloat()+0.125);
	basisRows[0] = RISECBOR64::Value::ArrayValue(basisFirstRow);
	numericalBasis = ReplaceMember(numericalBasis,"entries",
		RISECBOR64::Value::ArrayValue(basisRows));
	fluxClosure = ReplaceMember(fluxClosure,"orthonormal_nullspace",numericalBasis);
	const std::string falseBasisError = RejectionError<FireSimulationMethaneRecord>(
		ReplaceMember(methaneValue,"nonadvective_flux_projection_v1",fluxClosure));
	Check(falseBasisError.find("not the adopted physical preset") != std::string::npos,
		"mutating N_C bytes is rejected at the adopted-record identity boundary");
	RISECBOR64::Value reaction = *methaneValue.Find("primary_reaction");
	RISECBOR64::Value::Values reactionDelta = reaction.Find(
		"constituent_delta_kg_per_kg_fuel")->GetArray();
	reactionDelta[3] = ReplaceMember(reactionDelta[3],"numerator",
		RISECBOR64::Value::String("1"));
	reaction = ReplaceMember(reaction,"constituent_delta_kg_per_kg_fuel",
		RISECBOR64::Value::ArrayValue(reactionDelta));
	const std::string falseBalanceError = RejectionError<FireSimulationMethaneRecord>(
		ReplaceMember(methaneValue,"primary_reaction",reaction));
	Check(falseBalanceError.find("not the adopted physical preset") != std::string::npos,
		"mutating a physical methane product coefficient fails the adopted identity");
	Check(Rejects<FireSimulationMethaneRecord>(ReplaceMember(methaneValue,"record_name",
		RISECBOR64::Value::String("recertified methane mutation"))),
		"semantically valid methane metadata mutation is rejected by adopted preset identity");
	FireSimulationMethaneRecord invalidatedMethane;
	Check(invalidatedMethane.LoadCanonicalRecord(methane.RecordBytes()),
		"reload regression starts from a valid methane record");
	Check(!invalidatedMethane.LoadCanonicalRecord(malformedBytes) &&
		!invalidatedMethane.IsValid() && invalidatedMethane.RecordBytes().empty(),
		"failed reload clears all previously valid methane state");
	Check(Rejects<FireSimulationGasOpacityRecord>(ReplaceMember(opacityRecordValue,
		"record_name",RISECBOR64::Value::String("recertified mutation"))),
		"Planck-mean record identity rejects a canonically recertified mutation");
	FireSimulationGasOpacityRecord invalidatedOpacity;
	Check(invalidatedOpacity.LoadCanonicalRecord(opacity.RecordBytes()),
		"reload regression starts from a valid Planck-mean record");
	Check(!invalidatedOpacity.LoadCanonicalRecord(malformedBytes) &&
		!invalidatedOpacity.IsValid() && invalidatedOpacity.RecordBytes().empty() &&
		!invalidatedOpacity.FindSpecies("H2O"),
		"failed reload clears all previously valid Planck-mean state");

	// Propane (C3H8) physical fuel and Cantera 3.1.0 transport records + multi-fuel dispatch.
	const FireSimulationMethaneRecord& propane = FireSimulationMethaneRecord::PhysicalPropaneV1();
	Check(propane.IsValid() && propane.FuelId() == "propane" &&
		propane.FuelSpeciesName() == "C3H8" && propane.SpeciesOrder().size() == 7 &&
		propane.SpeciesOrder()[0] == "C3H8" && propane.RecordId() != methane.RecordId(),
		"physical propane record loads with distinct canonical ID and C3H8 species order");
	auto nearVal = [](double a, double b, double tol) { return std::fabs(a - b) <= tol; };
	Check(nearVal(propane.LowerHeatingValueJPerKG(), 46.3346246e6, 1.0e4) &&
		nearVal(propane.StoichiometricOxygenKGPerKGFuel(), 5.0 * 31.9988 / 44.09562, 1.0e-5) &&
		propane.SootLspFormationHeatJPerKGCarbon() > 1.0e6 &&
		nearVal(propane.DefaultRadiativeFraction(), 0.20, 1.0e-9) &&
		nearVal(propane.DefaultSootLspPrefactorM3PerKGS(), 15.0, 1.0e-9) &&
		nearVal(propane.DefaultSootLtbDiameterNM(), 20.0, 1.0e-9),
		"propane LHV, stoichiometry, positive O2-free formation heat (+1.26 MJ/kg C), and defaults match pinned sources");
	Check(FireSimulationMethaneRecord::FindPhysicalFuelById("") == &methane &&
		FireSimulationMethaneRecord::FindPhysicalFuelById("methane") == &methane &&
		FireSimulationMethaneRecord::FindPhysicalFuelById("propane") == &propane &&
		FireSimulationMethaneRecord::FindPhysicalFuelById("kerosene") == nullptr &&
		FireSimulationMethaneRecord::FindPhysicalFuelByRecordId("") == &methane &&
		FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(methane.RecordId()) == &methane &&
		FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(propane.RecordId()) == &propane &&
		FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(std::string(64,'0')) == nullptr,
		"multi-fuel physical record lookup resolves methane/propane and fails closed on unknown ids");
	FireSimulationMethaneRecord reloadedPropane;
	Check(reloadedPropane.LoadCanonicalRecord(propane.RecordBytes()) &&
		reloadedPropane.RecordId() == propane.RecordId() &&
		reloadedPropane.FuelId() == "propane",
		"propane physical record round-trips through LoadCanonicalRecord");
	const FireSimulationTransportRecord& propaneTransport =
		FireSimulationTransportRecord::OpenPropaneV1();
	FireSimulationMethaneRecord unknownFuel;
	Check(propaneTransport.IsValid() &&
		propaneTransport.RecordId() != transport.RecordId() &&
		&FireSimulationTransportRecord::ForFuel(methane) == &transport &&
		&FireSimulationTransportRecord::ForFuel(propane) == &propaneTransport &&
		!FireSimulationTransportRecord::ForFuel(unknownFuel).IsValid() &&
		propaneTransport.FindSpecies("C3H8") != nullptr &&
		propaneTransport.FindSpecies("O2") != nullptr &&
		propaneTransport.FindSpecies("N2") != nullptr,
		"propane transport record loads with C3H8 curves, dispatches via ForFuel, and fails closed on unknown fuel");
	double c3h8Mu300 = 0.0, c3h8K300 = 0.0, c3h8Cp300 = 0.0;
	Check(propaneTransport.ViscosityPaS("C3H8", 300.0, c3h8Mu300) &&
		propaneTransport.ConductivityWPerMK("C3H8", 300.0, c3h8K300) &&
		nearVal(c3h8Mu300, 8.21e-6, 3.0e-7) && nearVal(c3h8K300, 0.0183, 1.5e-3) &&
		propane.CpJPerKGK("C3H8", 300.0, c3h8Cp300) && nearVal(c3h8Cp300, 1679.0, 25.0),
		"C3H8 300 K viscosity, conductivity, and cp match NASA CEA / Cantera physical values");
	std::array<double,7> propaneEnth300{{}}, propaneEnth1500{{}};
	Check(propane.SensibleEnthalpiesBySpeciesOrderJPerKG(300.0, propaneEnth300.data(), 7) &&
		propane.SensibleEnthalpiesBySpeciesOrderJPerKG(1500.0, propaneEnth1500.data(), 7) &&
		propaneEnth1500[0] > 3.0e6,
		"propane species-order sensible enthalpy evaluation succeeds across temperature range");

	// Stage W1 dry flaming wood volatiles surrogate (WOOD_VOL) physical & transport records.
	const FireSimulationMethaneRecord& wood = FireSimulationMethaneRecord::PhysicalWoodV1();
	Check(wood.IsValid() && wood.FuelId() == "wood" &&
		wood.FuelSpeciesName() == "WOOD_VOL" && wood.SpeciesOrder().size() == 7 &&
		wood.SpeciesOrder()[0] == "WOOD_VOL" &&
		wood.RecordId() != methane.RecordId() && wood.RecordId() != propane.RecordId() &&
		FireSimulationMethaneRecord::FindPhysicalFuelById("wood") == &wood &&
		FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(wood.RecordId()) == &wood,
		"physical wood record loads with distinct canonical ID and WOOD_VOL species order");
	Check(nearVal(wood.LowerHeatingValueJPerKG(), 16.202e6, 1.0e4) &&
		nearVal(wood.StoichiometricOxygenKGPerKGFuel(), 1.1294, 5.0e-4) &&
		nearVal(wood.InjectedTemperatureK(), 623.15, 1.0e-9) &&
		nearVal(methane.InjectedTemperatureK(), 300.0, 1.0e-9) &&
		nearVal(propane.InjectedTemperatureK(), 300.0, 1.0e-9) &&
		wood.SootLspFormationHeatJPerKGCarbon() > 5.0e6 &&
		nearVal(wood.DefaultRadiativeFraction(), 0.20, 1.0e-9) &&
		nearVal(wood.DefaultSootLspPrefactorM3PerKGS(), 30.0, 1.0e-9) &&
		nearVal(wood.DefaultSootLtbDiameterNM(), 20.0, 1.0e-9),
		"wood LHV (16.20 MJ/kg), stoichiometry, T_inj (623.15 K), positive O2-free formation heat (+5.46 MJ/kg C), and defaults match pinned sources");
	FireSimulationMethaneRecord reloadedWood;
	Check(reloadedWood.LoadCanonicalRecord(wood.RecordBytes()) &&
		reloadedWood.RecordId() == wood.RecordId() &&
		reloadedWood.FuelId() == "wood" &&
		reloadedWood.InjectedTemperatureK() == 623.15,
		"wood physical record round-trips through LoadCanonicalRecord");
	const FireSimulationTransportRecord& woodTransport = FireSimulationTransportRecord::OpenWoodV1();
	Check(woodTransport.IsValid() &&
		woodTransport.RecordId() != transport.RecordId() &&
		woodTransport.RecordId() != propaneTransport.RecordId() &&
		&FireSimulationTransportRecord::ForFuel(wood) == &woodTransport &&
		woodTransport.FindSpecies("WOOD_VOL") != nullptr,
		"wood transport record loads with WOOD_VOL curves and dispatches cleanly via ForFuel");
	double woodMu300 = 0.0, woodK300 = 0.0, woodCp300 = 0.0;
	Check(woodTransport.ViscosityPaS("WOOD_VOL", 300.0, woodMu300) &&
		woodTransport.ConductivityWPerMK("WOOD_VOL", 300.0, woodK300) &&
		nearVal(woodMu300, 1.207e-5, 5.0e-7) && nearVal(woodK300, 0.0250, 2.0e-3) &&
		wood.CpJPerKGK("WOOD_VOL", 300.0, woodCp300) && nearVal(woodCp300, 1292.0, 25.0),
		"WOOD_VOL 300 K viscosity, conductivity, and cp match NASA CEA / Cantera physical values");
	std::array<double,7> woodEnth300{{}}, woodEnth1500{{}};
	Check(wood.SensibleEnthalpiesBySpeciesOrderJPerKG(300.0, woodEnth300.data(), 7) &&
		wood.SensibleEnthalpiesBySpeciesOrderJPerKG(1500.0, woodEnth1500.data(), 7) &&
		woodEnth1500[0] > 2.0e6,
		"wood species-order sensible enthalpy evaluation succeeds across temperature range");

	TestV2Records(methane,propane,wood,transport);

	if( failures ) {
		std::printf("FireSimulationRecordsTest: %d failure(s)\n",failures);
		return 1;
	}
	std::printf("FireSimulationRecordsTest: all checks passed\n");
	return 0;
}
