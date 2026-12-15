//////////////////////////////////////////////////////////////////////
//
//  FireRunFrames.cpp - Fire run case records, legacy frames and manifest
//
//  Moved verbatim from tests/FireSequenceTest.cpp (simulation M2, track B).
//  The invalid-frame mutations stay in the test, behind
//  FireLegacyFrameTestMutation.  Compiled without fast-math or FP
//  contraction (see the per-file rules in build/make/rise/Makefile).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireRunFrames.h"
#include "FireCondensableStream.h"
#include "../../Utilities/FireSequence.h"
#include "../../Utilities/FireOptics.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <system_error>
#if defined(RISE_ENABLE_OPENVDB)
#include <openvdb/io/File.h>
#endif

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE
{
	namespace FireRun
	{
	namespace
	{
		// The production frame's derived voxel values, shared by the legacy OpenVDB writer and
		// the native grid.v1 builder (fire solver version 6) so the two cannot drift.
		// Solver/checkpoint density is kg/m3; the canonical optical sequence channel is g/m3.
		float ProductionFrameGramsPerM3(const float kgPerM3)
		{
			return 1000.0f*kgPerM3;
		}
		// Fire solver version 4 (docs/FIRE_SMOKE_STATUS.md; the r272 look, its "r272 soot"
		// entry): the chemistry-light channels are still a SYNTHETIC_NON_PREDICTIVE preview, but
		// they follow the local heat release only, at a fixed absolute scale: chem_CH = 3e-6 W/m3
		// of band power per W/m3 of reaction, C2 and CO2 at 50/120 and 8/120 of it (the r272
		// chem_from_reaction fractions).
		float ProductionFrameChemBand(const unsigned int band,const float reaction)
		{
			const double chemFractionOfReaction[3]={3.0e-6,3.0e-6*50.0/120.0,3.0e-6*8.0/120.0};
			const double reactionWPerM3=reaction>0.0f?static_cast<double>(reaction):0.0;
			return static_cast<float>(chemFractionOfReaction[band]*reactionWPerM3);
		}

		// Invariant checks carried over verbatim from the test translation unit.
		void Check(const bool condition,const char* message)
		{
			ReportFireRunCheck(condition,message);
		}
	}

	// ------------------------------------------------------------------ burner policy and auxiliary records

	// Canonical numerical-policy preimage embedded into production manifests and case references.
	const RISECBOR64::Bytes& ProductionBurnerPolicyBytes()
	{
		static const std::string preimage="rise.fire.production.burner.v5:"
			"wall-bed;prescribed-shared-fct-inlet;chemistry-at-Q0;no-volumetric-fuel;"
			"accepted-represented-flux-ledger;canonical-source-temperature;segment-anchored-physical-enthalpy;"
			"parcel-cft;seeded-one-cell-warm-edge-v1;balanced-output-event-pair-v1";
		static const RISECBOR64::Bytes bytes(preimage.begin(),preimage.end());
		return bytes;
	}

	const std::string& ProductionBurnerPolicyId()
	{
		static const std::string digest=RISECBOR64::SHA256Hex(ProductionBurnerPolicyBytes());
		return digest;
	}

	// r270: the radiatively adiabatic floor is opt-in and identity-bearing, so
	// every derivation of the production case (the run and its manifest) reads
	// the same option.
	bool BuildProductionCase(const FireRunConfig& config,const FireSimulationMethaneRecord& fuel,
		double poolDiameterM,double heatReleaseRateKW,double durationS,double resolutionTier,
		double framesPerS,bool lateralDouble,bool topDouble,bool prescribedBurner,
		FireCase::AuthoredV1& authored,FireCase::RecordV1& record,std::string& error,const bool manifoldV2)
	{
		authored=FireCase::AuthoredV1();
		authored.fuelRecordId=fuel.RecordId();authored.poolDiameterM=poolDiameterM;
		authored.heatReleaseRateKW=heatReleaseRateKW;authored.envelope={{0.0,1.0}};
		authored.durationS=durationS;authored.quality="dstar";
		authored.numericDStarTier=resolutionTier;authored.seed=1234;
		authored.outputFramesPerS=framesPerS;authored.plumeLaw=true;
		if(lateralDouble)authored.domainStudy=topDouble?
			"r246-lateral-double-top-double-v1":"r244-lateral-double-v1";
		if(!ApplyFloorEmissivityOption(config,authored)){error="floor emissivity is invalid";return false;}
		if(!ApplyPilotDurationOption(config,authored)){error="pilot duration is invalid";return false;}
		if(!ApplySootClosureOptions(config,authored)){error="soot closure options are invalid";return false;}
		if(!ApplyCondensableYieldOption(config,authored)){error="condensable yield option is invalid";return false;}
		if(!ApplyEnclosureSkirtOption(config,authored)){error="enclosure skirt option is invalid";return false;}
		if(!ApplyAmbientTemperatureOption(config,authored,fuel.ReferenceTemperatureK(),manifoldV2,&error))return false;
		if(manifoldV2){
			const FireSimulationMethaneRecord* v2=FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuel.FuelId());
			if(!v2||fuel.SchemaVersion()!=1u){error="the V2 case needs the fuel's V1 record and its V2 counterpart";return false;}
			const RISECBOR64::Bytes aerosolV2=AerosolRecord(*v2,
				authored.hasCondensableYield?authored.condensableYield:0.0,true);
			std::vector<std::string> references={RISECBOR64::SHA256Hex(fuel.RecordBytes()),
				RISECBOR64::SHA256Hex(v2->RecordBytes()),
				RISECBOR64::SHA256Hex(FireSimulationPhaseThermochemistryRecordV2::GasV2(v2->FuelId()).RecordBytes()),
				RISECBOR64::SHA256Hex(FireSimulationTransportRecord::ForFuel(*v2).RecordBytes()),
				RISECBOR64::SHA256Hex(FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1().RecordBytes()),
				RISECBOR64::SHA256Hex(FireOpticsPreset::PredictiveV1().RecordBytes()),RISECBOR64::SHA256Hex(aerosolV2),
				RISECBOR64::SHA256Hex(SyntheticChemRecord())};
			if(prescribedBurner)references.push_back(ProductionBurnerPolicyId());
			return FireCase::BuildMethaneV1(authored,fuel,references,record,error);
		}
		const RISECBOR64::Bytes aerosol=AerosolRecord(fuel,
			authored.hasCondensableYield?authored.condensableYield:0.0);
		const RISECBOR64::Bytes chem=SyntheticChemRecord();
		std::vector<std::string> references={RISECBOR64::SHA256Hex(fuel.RecordBytes()),
			RISECBOR64::SHA256Hex(FireSimulationThermochemistryRecord::OpenSubsetV1().RecordBytes()),
			RISECBOR64::SHA256Hex(FireSimulationTransportRecord::ForFuel(fuel).RecordBytes()),
			RISECBOR64::SHA256Hex(FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1().RecordBytes()),
			RISECBOR64::SHA256Hex(FireOpticsPreset::PredictiveV1().RecordBytes()),RISECBOR64::SHA256Hex(aerosol),
			RISECBOR64::SHA256Hex(chem)};
		if(prescribedBurner)references.push_back(ProductionBurnerPolicyId());
		return FireCase::BuildMethaneV1(authored,fuel,references,record,error);
	}

	bool ApplyFloorEmissivityOption(const FireRunConfig& config,FireCase::AuthoredV1& authored)
	{
		const char* floorOption=config.Get(FireRunSetting::FloorEmissivity);
		if(!floorOption)return true;
		char* end=nullptr;const double emissivity=std::strtod(floorOption,&end);
		if(end==floorOption||*end!='\0'||!std::isfinite(emissivity)||!(emissivity>0.0)||
			emissivity>1.0)return false;
		authored.hasFloorEmissivity=true;authored.floorEmissivity=emissivity;
		return true;
	}

	// The sustained ignition pilot (fire_simulation pilot_duration): identity-bearing like the
	// floor, applied wherever the floor is. Unset keeps the canonical one-flow-through pilot.
	bool ApplyPilotDurationOption(const FireRunConfig& config,FireCase::AuthoredV1& authored)
	{
		const char* pilotOption=config.Get(FireRunSetting::PilotDuration);
		if(!pilotOption)return true;
		char* end=nullptr;const double multiplier=std::strtod(pilotOption,&end);
		if(end==pilotOption||*end!='\0'||!std::isfinite(multiplier)||!(multiplier>1.0)||
			multiplier>FireCase::SustainedPilotMaximumMultiplier)return false;
		authored.hasPilotDurationMultiplier=true;authored.pilotDurationMultiplier=multiplier;
		return true;
	}

	// v5 soot closure lineage: any active LSP prefactor, radiative cap, or self-absorption
	// option is identity-bearing in the case record so checkpoints cannot cross closures.
	bool ApplySootClosureOptions(const FireRunConfig& config,FireCase::AuthoredV1& authored)
	{
		const double lsp=MethaneSootLspPrefactorSetting(config);
		if(std::isnan(lsp))return false;
		const int mixcap=MethaneSootLtbMixingCapSetting(config);
		if(mixcap<0)return false;
		const double dp=MethaneSootLtbDiameterNMSetting(config);
		if(std::isnan(dp))return false;
		const double radCap=MethaneSootRadiativeFractionCapSetting(config);
		if(std::isnan(radCap))return false;
		const int selfAbs=MethaneSootSelfAbsorptionSetting(config);
		if(selfAbs<0)return false;
		if(selfAbs>=1&&!(radCap>0.0))return false;
		if(!(lsp>0.0)&&!(radCap>0.0)&&selfAbs==0)return true;
		authored.hasSootClosure=true;
		if(lsp>0.0){
			authored.hasSootLspPrefactor=true;
			authored.sootLspPrefactor=lsp;
			authored.sootLtbMixingCap=mixcap;
			authored.sootLtbDiameterNM=dp;
		}
		if(radCap>0.0){
			authored.hasSootRadiativeFractionCap=true;
			authored.sootRadiativeFractionCap=radCap;
		}
		authored.sootSelfAbsorption=selfAbs;
		return true;
	}

	bool ApplyCondensableYieldOption(const FireRunConfig& config,FireCase::AuthoredV1& authored)
	{
		double y=0.0;
		bool explicitlySet=false;
		std::string err;
		if(!ReadCondensableYieldSetting(config,y,explicitlySet,&err))return false;
		if(y>0.0){
			authored.hasCondensableYield=true;
			authored.condensableYield=y;
		}
		return true;
	}

	bool ApplyEnclosureSkirtOption(const FireRunConfig& config,FireCase::AuthoredV1& authored)
	{
		const char* env=config.Get(FireRunSetting::EnclosureSkirtM);
		if(!env||!*env)return true;
		const std::string txt(env);
		if(txt=="off")return true;
		char* end=nullptr;
		const double skirt=std::strtod(txt.c_str(),&end);
		if(end==txt.c_str()||*end!='\0'||!std::isfinite(skirt)||skirt<0.0||skirt>1.5)return false;
		if(skirt>0.0){
			authored.hasEnclosureSkirtM=true;
			authored.enclosureSkirtM=skirt;
		}
		return true;
	}

	bool ReadAmbientTemperatureSetting(const FireRunConfig& config,bool& set,double& ambientTemperatureK)
	{
		set=false;ambientTemperatureK=0.0;
		const char* text=config.Get(FireRunSetting::AmbientTemperatureK);
		if(!text||!*text)return true;
		char* end=nullptr;
		const double value=std::strtod(text,&end);
		if(end==text||*end!='\0'||!std::isfinite(value))return false;
		set=true;ambientTemperatureK=value;
		return true;
	}

	bool ApplyAmbientTemperatureOption(const FireRunConfig& config,FireCase::AuthoredV1& authored,
		const double referenceTemperatureK,const bool manifoldV2,std::string* error)
	{
		bool set=false;double ambient=0.0;
		if(!ReadAmbientTemperatureSetting(config,set,ambient)){
			if(error)*error="the ambient temperature setting is unparsable";return false;}
		if(!set||ambient==referenceTemperatureK)return true;
		if(!manifoldV2){
			if(error)*error="ambient_temperature_k requires manifold v2 (the V1 case keeps the record's ambient)";
			return false;}
		authored.hasAmbientTemperatureK=true;
		authored.ambientTemperatureK=ambient;
		return true;
	}

	// Canonical CBOR64 record describing the solid C(gr) soot phase (and optional Stage W2
	// preview_only levoglucosan condensable organics stream for fuel wood).
	RISECBOR64::Bytes AerosolRecord(
		const FireSimulationMethaneRecord& fuel,
		const double condensableYieldKGPerKGFuel,const bool waterMistPhase)
	{
		RISECBOR64::Bytes bytes; std::string error;
		const bool hasWoodCondensable = (fuel.FuelId() == "wood") && (condensableYieldKGPerKGFuel > 0.0);
		const bool isMethane = fuel.FuelId().empty() || fuel.FuelId() == "methane";
		const char* reason = isMethane
			? "methane_has_no_condensable_organic_stream"
			: "gaseous_fuel_has_no_condensable_organic_stream";
		const char* status = hasWoodCondensable
			? "preview_wood_condensable_w2"
			: (isMethane ? "preview_methane_zero_yield" : "preview_gas_zero_condensable");
		const FireCondensableSurrogateSpec& spec = FireCondensableSurrogateSpec::LevoglucosanPreviewV1();
		const RISECBOR64::Value condensableMap = hasWoodCondensable
			? RISECBOR64::Value::MapValue({
				{"coupling",RISECBOR64::Value::String("one_way_companion_preview")},
				{"formula",RISECBOR64::Value::String(spec.formula)},
				{"kind",RISECBOR64::Value::String(spec.id)},
				{"latent_heat_J_per_kg",RISECBOR64::Value::Float(spec.latentHeatJPerKG)},
				{"molar_mass_kg_per_kmol",RISECBOR64::Value::Float(spec.molarMassKGPerKMol)},
				{"p_sat_ref_Pa",RISECBOR64::Value::Float(spec.pSatRefPa)},
				{"t_sat_ref_K",RISECBOR64::Value::Float(spec.tSatRefK)},
				{"yield_kg_per_kg_fuel",RISECBOR64::Value::Float(condensableYieldKGPerKGFuel)}
			})
			: RISECBOR64::Value::MapValue({
				{"kind",RISECBOR64::Value::String("none")},
				{"reason",RISECBOR64::Value::String(reason)}
			});
		RISECBOR64::Value::Members members={
			{"carbon_phase",RISECBOR64::Value::MapValue({
				{"common_T_ref_K",RISECBOR64::Value::Float(fuel.ReferenceTemperatureK())},
				{"interpolation",RISECBOR64::Value::String("nasa9_piecewise_cp_hs")},
				{"phase",RISECBOR64::Value::String("solid")},
				{"source_fuel_record_id",RISECBOR64::Value::String(fuel.RecordId())},
				{"species_id",RISECBOR64::Value::String("C(gr)")}
			})},
			{"condensable_stream",condensableMap},
			{"record_kind",RISECBOR64::Value::String("fire-aerosol-thermochemistry-v1")},
			{"schema_version",RISECBOR64::Value::Unsigned(1)},
			{"status",RISECBOR64::Value::String(status)},
			{"temperature_domain_K",RISECBOR64::Value::ArrayValue({
				RISECBOR64::Value::Float(fuel.TemperatureMinK()),
				RISECBOR64::Value::Float(fuel.TemperatureMaxK())})}};
		// Schema 3 (V2): the Eulerian re-condensed water H2O(l), described like the carbon phase.
		if(waterMistPhase)members.push_back({"water_mist_phase",RISECBOR64::Value::MapValue({
			{"common_T_ref_K",RISECBOR64::Value::Float(fuel.ReferenceTemperatureK())},
			{"interpolation",RISECBOR64::Value::String("nasa9_piecewise_cp_hs")},
			{"phase",RISECBOR64::Value::String("aerosol_liquid")},
			{"source_fuel_record_id",RISECBOR64::Value::String(fuel.RecordId())},
			{"species_id",RISECBOR64::Value::String("H2O(l)")}})});
		Check(RISECBOR64::Encode(RISECBOR64::Value::MapValue(members),bytes,&error),"aerosol record encodes");
		return bytes;
	}

	RISECBOR64::Bytes ChemNoneRecord()
	{
		RISECBOR64::Bytes bytes; std::string error;
		Check(RISECBOR64::Encode(RISECBOR64::Value::MapValue({
			{"chem_model",RISECBOR64::Value::String("none")},
			{"provenance",RISECBOR64::Value::String("methane r52 no adopted chem record")},
			{"record_kind",RISECBOR64::Value::String("fire-chem-none-v1")},
			{"schema_version",RISECBOR64::Value::Unsigned(1)}
		}),bytes,&error),"chem-none record encodes");
		return bytes;
	}

	RISECBOR64::Bytes SyntheticChemRecord()
	{
		using RISECBOR64::Value;
		RISECBOR64::Bytes bytes; std::string error;
		Value::Values bands;
		const char* names[3]={"CH","C2","CO2"};
		const double limits[3][2]={{390.0,440.0},{450.0,570.0},{380.0,780.0}};
		for( unsigned int band=0; band<3u; ++band ) bands.push_back(Value::MapValue({
			{"band",Value::String(names[band])},
			{"normalization_interval_nm",Value::ArrayValue({
				Value::Float(limits[band][0]),Value::Float(limits[band][1])})},
			{"normalization_rule",Value::String("trapezoid_1nm_then_divide_once")},
			{"spd_shape",Value::String("uniform_unit_shape")}
		}));
		Check(RISECBOR64::Encode(Value::MapValue({
			{"absolute_calibration",Value::String("input_absolute_band_power_W_per_m3")},
			{"bands",Value::ArrayValue(bands)},
			{"provenance",Value::String("test-only analytic uniform-SPD estimator fixture")},
			{"record_class",Value::String("SYNTHETIC_NON_PREDICTIVE")},
			{"record_kind",Value::String("fire-chem-synthetic-fixture-v1")},
			{"schema_version",Value::Unsigned(1)},
			{"state_domain",Value::String("finite_nonnegative_absolute_channel_values")},
			{"wavelength_unit",Value::String("nm")}
		}),bytes,&error),"synthetic chem fixture record encodes");
		return bytes;
	}

	// ------------------------------------------------------------------ sequence manifest and partial observer

	// Encodes one channel descriptor (velocity gets a 1-voxel halo on each side).
	RISECBOR64::Value Channel( const char* name, const char* type,
		const char* units, const char* semantics, const std::vector<double>& background,
		const std::array<std::uint64_t,3> scalarDimensions={{2u,2u,2u}},
		const double voxelSize=0.5 )
	{
		using RISECBOR64::Value;
		Value::Values bg;
		for( const double value : background ) bg.push_back(Value::Float(value));
		const bool velocity = std::strcmp(name,"velocity") == 0;
		const double origin=velocity?-voxelSize:0.0;
		const double lower=-0.5*voxelSize;
		return Value::MapValue({
			{"background_value",Value::ArrayValue(bg)},
			{"core_face_bounds_m",Value::ArrayValue({Value::Float(lower),Value::Float(lower),
				Value::Float(lower),Value::Float((scalarDimensions[0]-0.5)*voxelSize),
				Value::Float((scalarDimensions[1]-0.5)*voxelSize),
				Value::Float((scalarDimensions[2]-0.5)*voxelSize)})},
			{"dimensions",Value::ArrayValue({Value::Unsigned(scalarDimensions[0]+(velocity?2u:0u)),
				Value::Unsigned(scalarDimensions[1]+(velocity?2u:0u)),
				Value::Unsigned(scalarDimensions[2]+(velocity?2u:0u))})},
			{"name",Value::String(name)},
			{"origin_m",Value::ArrayValue({Value::Float(origin),Value::Float(origin),Value::Float(origin)})},
			{"temporal_semantics",Value::String(semantics)},
			{"units",Value::String(units)},
			{"value_type",Value::String(type)},
			{"voxel_size_m",Value::ArrayValue({Value::Float(voxelSize),Value::Float(voxelSize),
				Value::Float(voxelSize)})}
		});
	}

	// Builds a canonical CBOR64 fire sequence manifest envelope (payload + SHA-256 sequence_id)
	// embedding build, thermochemistry, transport, optics, case, channel, and frame records.
	RISECBOR64::Bytes ManifestBytes( const std::string& firstDigest,
		const std::string& secondDigest, const char* endPolicy,
		const bool useProductionOptics, const bool syntheticChem,
		const std::array<std::uint64_t,3> scalarDimensions,
		const double voxelSize,
		const double simulationTimeOrigin, const double frameStepSeconds,
		const double sceneToSimulationScale, const double sceneTimeOrigin,
		const bool caseGridBound, const double casePoolDiameterM,
		const double caseHeatReleaseRateKW,
		const bool caseHasRadiativeFractionOverride,
		const double caseRadiativeFractionOverride,
		const double caseResolutionTier,const bool casePlumeLaw,
		const std::vector<std::pair<std::string,std::string> >& sequenceFrames,
		const double authoredCaseDurationS,const double authoredCaseFramesPerS,
		const bool prescribedProductionBurner,const bool r244LateralDouble,
		const bool r246TopDouble,const std::string& fuelId,const FireRunConfig& config,
		const bool includeSteam,const bool manifoldV2)
	{
		using RISECBOR64::Value;
		std::string error;
		// A V2 run's case stays fire-case-v1 on the fuel's V1 record (Phase 3a case binding).
		const FireSimulationMethaneRecord* pFuelRecord = fuelId.empty()
			? &FireSimulationMethaneRecord::PhysicalV1()
			: FireSimulationMethaneRecord::FindPhysicalFuelById(fuelId);
		if(!pFuelRecord)return {};
		const FireSimulationMethaneRecord& fuelRecord = *pFuelRecord;
		// Phase 3a V2 manifest shape: "fuel_record" stays the V1 record (the case is validated
		// against it) and "fuel_record_v2" adds its V2 counterpart, whose gas thermochemistry,
		// transport and aerosol (with the water_mist_phase) records are embedded.
		const FireSimulationMethaneRecord* pFuelV2 = manifoldV2 ?
			FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelRecord.FuelId()) : nullptr;
		if(manifoldV2&&(!pFuelV2||!includeSteam))return {};
		RISECBOR64::Bytes build; std::string buildId;
		Check(CurrentRendererBuildIdentity(build,buildId),
			"sequence producer embeds the current executable build identity");
		const RISECBOR64::Bytes optics = FireOpticsPreset::PredictiveV1().RecordBytes();
		const RISECBOR64::Bytes thermo = pFuelV2 ?
			FireSimulationPhaseThermochemistryRecordV2::GasV2(pFuelV2->FuelId()).RecordBytes() :
			FireSimulationThermochemistryRecord::OpenSubsetV1().RecordBytes();
		const RISECBOR64::Bytes transport =
			FireSimulationTransportRecord::ForFuel(pFuelV2 ? *pFuelV2 : fuelRecord).RecordBytes();
		const RISECBOR64::Bytes opacity =
			FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1().RecordBytes();
		const RISECBOR64::Bytes chem = syntheticChem ? SyntheticChemRecord() : ChemNoneRecord();
		const RISECBOR64::Bytes fuel = fuelRecord.RecordBytes();
		const RISECBOR64::Bytes gateEvidenceBytes={'p','h','a','s','e','_','c','_','r','5','3'};
		const std::string gateEvidenceId=RISECBOR64::SHA256Hex(gateEvidenceBytes);
		FireCase::AuthoredV1 caseAuthored;
		caseAuthored.fuelRecordId=fuelRecord.RecordId();
		caseAuthored.poolDiameterM=casePoolDiameterM;
		caseAuthored.heatReleaseRateKW=caseHeatReleaseRateKW;
		caseAuthored.envelope={{0.0,1.0}};
		caseAuthored.durationS=authoredCaseDurationS>0.0?authoredCaseDurationS:std::max(1.0,frameStepSeconds);
		caseAuthored.quality=caseGridBound?"dstar":"standard";
		caseAuthored.numericDStarTier=caseGridBound?caseResolutionTier:0.0; caseAuthored.seed=1234;
		caseAuthored.outputFramesPerS=authoredCaseFramesPerS>0.0?authoredCaseFramesPerS:1.0/frameStepSeconds;
		caseAuthored.plumeLaw=casePlumeLaw;
		if(r246TopDouble&&!r244LateralDouble)return {};
		if(r244LateralDouble)caseAuthored.domainStudy=r246TopDouble?
			"r246-lateral-double-top-double-v1":"r244-lateral-double-v1";
		caseAuthored.hasRadiativeFractionOverride=caseHasRadiativeFractionOverride;
		caseAuthored.radiativeFractionOverride=caseRadiativeFractionOverride;
		// The production manifest must carry the run's case, floor included;
		// non-production callers never derive the floor case.
		if(prescribedProductionBurner&&(!ApplyFloorEmissivityOption(config,caseAuthored)||
			!ApplyPilotDurationOption(config,caseAuthored)||
			!ApplySootClosureOptions(config,caseAuthored)||
			!ApplyCondensableYieldOption(config,caseAuthored)||
			!ApplyEnclosureSkirtOption(config,caseAuthored)||
			!ApplyAmbientTemperatureOption(config,caseAuthored,fuelRecord.ReferenceTemperatureK(),manifoldV2)))return {};
		const bool hasCondensable=caseAuthored.hasCondensableYield&&caseAuthored.condensableYield>0.0;
		const bool hasEnclosure=caseAuthored.hasEnclosureSkirtM&&caseAuthored.enclosureSkirtM>0.0;
		const RISECBOR64::Bytes aerosol = AerosolRecord(
			pFuelV2 ? *pFuelV2 : fuelRecord,hasCondensable?caseAuthored.condensableYield:0.0,pFuelV2!=nullptr);
		FireCase::RecordV1 caseRecord;
		std::vector<std::string> caseReferences={RISECBOR64::SHA256Hex(thermo),RISECBOR64::SHA256Hex(transport),
			 RISECBOR64::SHA256Hex(opacity),RISECBOR64::SHA256Hex(optics),
			 RISECBOR64::SHA256Hex(aerosol),RISECBOR64::SHA256Hex(chem),
			 RISECBOR64::SHA256Hex(fuel)};
		if(pFuelV2)caseReferences.push_back(RISECBOR64::SHA256Hex(pFuelV2->RecordBytes()));
		if(prescribedProductionBurner)caseReferences.push_back(ProductionBurnerPolicyId());
		const bool caseBuilt=FireCase::BuildMethaneV1(caseAuthored,
			fuelRecord,caseReferences,caseRecord,error);
		Check(caseBuilt,"test sequence case record derives canonically");
		Value::Values channels={
			Channel("carbon","float32","g/m3","frozen_material_advection",{0.0},scalarDimensions,voxelSize),
			// Schema 3 declares the case's own ambient (Appendix A §4.2 item 1; 300 K unless a
			// V2 case authors ambient_temperature_K), schema 1 and 2 the record's 300 K.
			Channel("temperature","float32","K","frozen_material_advection",
				{includeSteam&&caseBuilt?caseRecord.derived.pilotAmbientTemperatureK:300.0},scalarDimensions,voxelSize),
			Channel("reaction","float32","W/m3","derived_eulerian_source",{0.0},scalarDimensions,voxelSize),
			Channel("velocity","vec3_float32","m/s","frozen_material_advection",{0.0,0.0,0.0},scalarDimensions,voxelSize)
		};
		if( hasCondensable ) {
			channels.push_back(Channel("condensed","float32","g/m3","frozen_material_advection",{0.0},scalarDimensions,voxelSize));
		}
		if( includeSteam ) {
			channels.push_back(Channel("steam","float32","g/m3","frozen_material_advection",{0.0},scalarDimensions,voxelSize));
		}
		if( syntheticChem ) {
			channels.push_back(Channel("chem_CH","float32","W/m3","derived_eulerian_source",{0.0},scalarDimensions,voxelSize));
			channels.push_back(Channel("chem_C2","float32","W/m3","derived_eulerian_source",{0.0},scalarDimensions,voxelSize));
			channels.push_back(Channel("chem_CO2","float32","W/m3","derived_eulerian_source",{0.0},scalarDimensions,voxelSize));
		}
		const bool preview=useProductionOptics || syntheticChem || hasCondensable || hasEnclosure || includeSteam;
		Value::Values encodedFrames;
		std::uint64_t firstFrameIndex=4u,lastFrameIndex=5u;
		if(sequenceFrames.empty()){
			encodedFrames={
				Value::MapValue({{"index",Value::Unsigned(4)},
					{"path",Value::String("frame4.vdb")},{"sha256",Value::String(firstDigest)}}),
				Value::MapValue({{"index",Value::Unsigned(5)},
					{"path",Value::String("frame5.vdb")},{"sha256",Value::String(secondDigest)}})};
		}else{
			firstFrameIndex=0u;lastFrameIndex=sequenceFrames.size()-1u;
			encodedFrames.reserve(sequenceFrames.size());
			for(std::size_t frame=0u;frame<sequenceFrames.size();++frame)
				encodedFrames.push_back(Value::MapValue({
					{"index",Value::Unsigned(frame)},
					{"path",Value::String(sequenceFrames[frame].first)},
					{"sha256",Value::String(sequenceFrames[frame].second)}}));
		}
		Value payload = Value::MapValue({
			{"aerosol_thermochemistry_record",Value::BytesValue(aerosol)},
			{"aerosol_thermochemistry_record_id",Value::String(RISECBOR64::SHA256Hex(aerosol))},
			{"case_record",Value::BytesValue(caseRecord.envelopeBytes)},
			{"case_record_id",Value::String(caseRecord.caseRecordId)},
			{"channels",Value::ArrayValue(channels)},
			{"chem_record",Value::BytesValue(chem)},
			{"chem_record_id",Value::String(RISECBOR64::SHA256Hex(chem))},
			{"end_policy",Value::String(endPolicy)},
			{"first_frame_index",Value::Unsigned(firstFrameIndex)},
			{"frame_count",Value::Unsigned(encodedFrames.size())},
			{"frame_encoding",Value::String(includeSteam?"grid.v1":"openvdb-v1")},
			{"frames",Value::ArrayValue(encodedFrames)},
			{"fuel_record",Value::BytesValue(fuel)},
			{"fuel_record_id",Value::String(RISECBOR64::SHA256Hex(fuel))},
			{"gas_opacity_record",Value::BytesValue(opacity)},
			{"gas_opacity_record_id",Value::String(RISECBOR64::SHA256Hex(opacity))},
			{"gas_thermochemistry_record",Value::BytesValue(thermo)},
			{"gas_thermochemistry_record_id",Value::String(RISECBOR64::SHA256Hex(thermo))},
			{"gate_evidence_ids",Value::ArrayValue({Value::String(gateEvidenceId)})},
			{"last_frame_index",Value::Unsigned(lastFrameIndex)},
			{"optical_record",Value::BytesValue(optics)},
			{"optical_record_id",Value::String(RISECBOR64::SHA256Hex(optics))},
			{"outside_halo_policy",Value::String("reject_outside_declared_halo")},
			{"physical_mapping",Value::String("absolute_si")},
			{"producer_build_id",Value::String(buildId)},
			{"producer_build_v1",Value::BytesValue(build)},
			{"producer_reason_codes",Value::ArrayValue(preview ? (caseGridBound ? Value::Values{
				Value::String("case_grid_bound"),Value::String(syntheticChem ? "synthetic_chem_fixture" :
					"open_subset_records_preview")} : Value::Values{Value::String(syntheticChem ?
					"synthetic_chem_fixture":"open_subset_records_preview")}) : Value::Values{})},
			{"scene_translation_m",Value::ArrayValue({Value::Float(0),Value::Float(0),Value::Float(0)})},
			{"qdot_ref_W",Value::Float(caseRecord.derived.referenceHeatReleaseRateW)},
			{"scene_unit_meters",Value::Float(1.0)},
			{"schema_version",Value::Unsigned(includeSteam?3u:1u)},
			{"source_kind",Value::String("rise_simulation")},
			{"source_qualification",Value::String(preview ? "preview_only" : "predictive_qualified")},
			{"temperature_domain_K",Value::ArrayValue({Value::Float(includeSteam?std::max((pFuelV2?*pFuelV2:fuelRecord).
				TemperatureMinK(),pFuelV2?FireSimulationPhaseThermochemistryRecordV2::GasV2(pFuelV2->FuelId()).TemperatureMinK():0.0):300.0),
				Value::Float(includeSteam?std::min({(pFuelV2?*pFuelV2:fuelRecord).TemperatureMaxK(),5000.0,
				pFuelV2?FireSimulationPhaseThermochemistryRecordV2::GasV2(pFuelV2->FuelId()).TemperatureMaxK():5000.0}):2500.0)})},
			{"time_map",Value::MapValue({
				{"alpha",Value::Float(sceneToSimulationScale)},
				{"delta_t_frame",Value::Float(frameStepSeconds)},
				{"i0",Value::Unsigned(firstFrameIndex)},
				{"t0",Value::Float(simulationTimeOrigin)},
				{"t_scene_0",Value::Float(sceneTimeOrigin)}
			})},
			{"transport_closure_record",Value::BytesValue(transport)},
			{"transport_closure_record_id",Value::String(RISECBOR64::SHA256Hex(transport))},
			{"velocity_halo_width_m",Value::Float(voxelSize)}
		});
		if(pFuelV2){
			auto members=payload.GetMap();
			members.push_back({"fuel_record_v2",Value::BytesValue(pFuelV2->RecordBytes())});
			members.push_back({"fuel_record_v2_id",Value::String(RISECBOR64::SHA256Hex(pFuelV2->RecordBytes()))});
			payload=Value::MapValue(members);
		}
		if(prescribedProductionBurner){
			auto members=payload.GetMap();
			members.push_back({"producer_numerical_policy",Value::BytesValue(ProductionBurnerPolicyBytes())});
			members.push_back({"producer_numerical_policy_id",Value::String(ProductionBurnerPolicyId())});
			payload=Value::MapValue(members);
		}
		RISECBOR64::Bytes payloadBytes, envelope;
		Check(RISECBOR64::Encode(payload,payloadBytes,&error),"sequence payload encodes");
		Check(RISECBOR64::Encode(Value::MapValue({
			{"payload",payload},
			{"sequence_id",Value::String(RISECBOR64::SHA256Hex(payloadBytes))}
		}),envelope,&error),"sequence envelope encodes");
		return envelope;
	}

	bool PartialTemporalManifestEnabled(const FireRunConfig& config)
	{
		const char* value=config.Get(FireRunSetting::PartialManifest);
		return !value||std::strcmp(value,"0")!=0;
	}
	// Returns an observer that atomically publishes a rolling partial sequence manifest
	// after each streamed temporal frame (disabled when RISE_FIRE_PARTIAL_MANIFEST=0).
	std::function<bool(const SolverFrameValues&,std::uint64_t)> MakePartialTemporalManifestObserver(
		const FireRunConfig& config,
		const std::filesystem::path& runDirectory,const std::filesystem::path& frameDirectory,
		const double resolutionTier,const double frameCadenceS,const double targetTimeS,
		const bool r244LateralDouble,const bool r246TopDouble,
		const double poolDiameterM,const double heatReleaseRateKW,const std::string& fuelId)
	{
		if(!PartialTemporalManifestEnabled(config))return std::function<bool(const SolverFrameValues&,std::uint64_t)>();
		return [=](const SolverFrameValues& values,const std::uint64_t frameIndex)->bool{
			if(frameIndex<1u)return true;
			std::vector<double> frameTimesS;
			std::vector<std::pair<std::string,std::string> > manifestFrames;
			for(std::uint64_t frame=0u;frame<=frameIndex;++frame){
				std::ostringstream stem;stem<<"frame_"<<std::setw(5)<<std::setfill('0')<<frame;
				std::ifstream timeRecord(frameDirectory/(stem.str()+".time"));
				double timeS=0.0;std::string digest;
				if(!(timeRecord>>timeS>>digest)||digest.size()!=64u||!std::isfinite(timeS))return false;
				frameTimesS.push_back(timeS);
				manifestFrames.push_back({(std::filesystem::path(frameDirectory.filename())/
					(stem.str()+".vdb")).generic_string(),digest});
			}
			const std::array<std::uint64_t,3> dimensions={{values.dimensions[0],values.dimensions[1],
				values.dimensions[2]}};
			const RISECBOR64::Bytes manifest=ManifestBytes("","","hold",true,true,dimensions,
				values.cellWidthM,frameTimesS.front(),frameCadenceS,1.0,0.0,true,poolDiameterM,
				heatReleaseRateKW,false,0.0,resolutionTier,true,manifestFrames,targetTimeS,
				1.0/frameCadenceS,true,r244LateralDouble,r246TopDouble,fuelId,config);
			if(manifest.empty())return false;
			FireSequenceManifest verified;std::string error;
			if(!verified.LoadCanonicalEnvelope(manifest,runDirectory.string(),error)||
				verified.CaseRecordId()!=values.caseRecordId){
				std::fprintf(stderr,"partial manifest refused: %s\n",error.c_str());return false;
			}
			const std::filesystem::path temporary=runDirectory/(std::string(PartialTemporalManifestName)+".tmp");
			const std::filesystem::path published=runDirectory/PartialTemporalManifestName;
			{
				std::ofstream output(temporary,std::ios::binary|std::ios::trunc);
				output.write(reinterpret_cast<const char*>(manifest.data()),
					static_cast<std::streamsize>(manifest.size()));
				output.close();
				if(!output)return false;
			}
			std::error_code renameError;
			std::filesystem::rename(temporary,published,renameError);
			return !renameError;
		};
	}

	bool CurrentExecutableDigest(const RISECBOR64::Bytes& buildRecord,
		std::string& digest,std::string& error)
	{
		RISECBOR64::Value decoded;
		if(!RISECBOR64::DecodeCanonical(buildRecord,decoded,&error)||
			decoded.GetType()!=RISECBOR64::Value::Map)return false;
		const RISECBOR64::Value* renderer=decoded.Find("renderer_binary");
		const RISECBOR64::Value* sha=renderer&&renderer->GetType()==RISECBOR64::Value::Map?
			renderer->Find("sha256"):nullptr;
		if(!sha||sha->GetType()!=RISECBOR64::Value::Text||sha->GetText().size()!=64u){
			error="renderer build record has no executable SHA-256";return false;
		}
		digest=sha->GetText();return true;
	}

#if defined(RISE_ENABLE_OPENVDB)
	// ------------------------------------------------------------------ OpenVDB frame export and publication

	// Exports carbon (kg/m3 -> g/m3), temperature (K), reaction (W/m3), haloed velocity (m/s),
	// and optional preview chemiluminescence bands to a canonicalized, fsynced OpenVDB file.
	bool WriteLegacyFireFrame(const std::filesystem::path& path,const float carbonValue,
		const bool includeChem,const SolverFrameValues solver,const float chemScale,
		const FireLegacyFrameTestMutation* mutation,const bool capstonePublication)
	{
		const bool syntheticColdChemistry=mutation&&mutation->SyntheticColdChemistry();
		// Synthetic light is a unit-render input, never a solver output. Reject
		// the opt-in on the durable capstone publication path, including mistakes
		// in a future caller. The solver fields below remain byte-for-byte intact.
		if(syntheticColdChemistry&&
			(!includeChem||capstonePublication))return false;
		openvdb::initialize();
		const bool solverGrid=solver.dimensions[0]&&solver.dimensions[1]&&solver.dimensions[2];
		const double voxelSize=solverGrid?solver.cellWidthM:0.5;
		const openvdb::math::Transform::Ptr transform =
			openvdb::math::Transform::createLinearTransform(voxelSize);
		openvdb::FloatGrid::Ptr carbon = openvdb::FloatGrid::create(0.0f);
		openvdb::FloatGrid::Ptr temperature = openvdb::FloatGrid::create(300.0f);
		openvdb::FloatGrid::Ptr reaction = openvdb::FloatGrid::create(0.0f);
		openvdb::FloatGrid::Ptr condensed = openvdb::FloatGrid::create(0.0f);
		openvdb::FloatGrid::Ptr chemCH = openvdb::FloatGrid::create(0.0f);
		openvdb::FloatGrid::Ptr chemC2 = openvdb::FloatGrid::create(0.0f);
		openvdb::FloatGrid::Ptr chemCO2 = openvdb::FloatGrid::create(0.0f);
		openvdb::Vec3fGrid::Ptr velocity = openvdb::Vec3fGrid::create(openvdb::Vec3f(0));
		for( const auto& grid : {openvdb::GridBase::Ptr(carbon),openvdb::GridBase::Ptr(temperature),
			openvdb::GridBase::Ptr(reaction),openvdb::GridBase::Ptr(condensed),
			openvdb::GridBase::Ptr(chemCH),
			openvdb::GridBase::Ptr(chemC2),openvdb::GridBase::Ptr(chemCO2)} ) {
			grid->setTransform(transform->copy());
		}
		openvdb::math::Transform::Ptr velocityTransform = transform->copy();
		velocityTransform->postTranslate(openvdb::Vec3d(-voxelSize));
		velocity->setTransform(velocityTransform);
		carbon->setName("carbon"); temperature->setName("temperature");
		reaction->setName("reaction"); condensed->setName("condensed"); velocity->setName("velocity");
		chemCH->setName("chem_CH"); chemC2->setName("chem_C2"); chemCO2->setName("chem_CO2");
		const bool includeCondensed = solverGrid &&
			solver.condensed.size() == solver.dimensions[0]*solver.dimensions[1]*solver.dimensions[2];
		if(solverGrid && solver.temperature.size()==solver.dimensions[0]*solver.dimensions[1]*
			solver.dimensions[2] && solver.reaction.size()==solver.temperature.size() &&
			solver.carbon.size()==solver.temperature.size() &&
			solver.velocity.size()==solver.temperature.size()) {
			for(std::size_t z=0;z<solver.dimensions[2];++z)
				for(std::size_t y=0;y<solver.dimensions[1];++y)
				for(std::size_t x=0;x<solver.dimensions[0];++x) {
					const std::size_t index=(z*solver.dimensions[1]+y)*solver.dimensions[0]+x;
					const openvdb::Coord scalar(static_cast<int>(x),static_cast<int>(y),
						static_cast<int>(z));
					// Solver/checkpoint density is kg/m3; the canonical optical
					// sequence channel is g/m3. Convert once, only at export.
					carbon->tree().setValueOn(scalar,ProductionFrameGramsPerM3(solver.carbon[index]));
					temperature->tree().setValueOn(scalar,solver.temperature[index]);
					reaction->tree().setValueOn(scalar,solver.reaction[index]);
					if( includeCondensed ) {
						condensed->tree().setValueOn(scalar,ProductionFrameGramsPerM3(solver.condensed[index]));
					}
					const std::array<float,3>& v=solver.velocity[index];
					velocity->tree().setValueOn(openvdb::Coord(static_cast<int>(x+1),
						static_cast<int>(y+1),static_cast<int>(z+1)),openvdb::Vec3f(v[0],v[1],v[2]));
				}
		} else {
			carbon->tree().setValueOn(openvdb::Coord(0,0,0),carbonValue);
			temperature->tree().setValueOn(openvdb::Coord(0,0,0),solver.temperatureK);
			reaction->tree().setValueOn(openvdb::Coord(0,0,0),solver.reactionWPerM3);
		}
		if( includeChem ) {
			// The chemistry-light preview bands (ProductionFrameChemBand).  The old
			// max(reaction/reaction_max, (T-300)/(T_max-300)) weight lit the whole warm plume
			// (the "blue column") and renormalised every frame.  The unit-render cold fixture keeps
			// its uniform light.
			if(solverGrid) for(std::size_t z=0;z<solver.dimensions[2];++z)
				for(std::size_t y=0;y<solver.dimensions[1];++y)
					for(std::size_t x=0;x<solver.dimensions[0];++x) {
						const std::size_t index=(z*solver.dimensions[1]+y)*solver.dimensions[0]+x;
						const openvdb::Coord fixture(static_cast<int>(x),static_cast<int>(y),
							static_cast<int>(z));
						if( syntheticColdChemistry ) {
							chemCH->tree().setValueOn(fixture,chemScale*120.0f);
							chemC2->tree().setValueOn(fixture,chemScale*50.0f);
							chemCO2->tree().setValueOn(fixture,chemScale*8.0f);
							continue;
						}
						chemCH->tree().setValueOn(fixture,ProductionFrameChemBand(0u,solver.reaction[index]));
						chemC2->tree().setValueOn(fixture,ProductionFrameChemBand(1u,solver.reaction[index]));
						chemCO2->tree().setValueOn(fixture,ProductionFrameChemBand(2u,solver.reaction[index]));
					}
			else {
				chemCH->tree().setValueOn(openvdb::Coord(0,0,0),chemScale*120.0f);
				chemC2->tree().setValueOn(openvdb::Coord(0,0,0),chemScale*50.0f);
				chemCO2->tree().setValueOn(openvdb::Coord(0,0,0),chemScale*8.0f);
			}
		}
		if(mutation)mutation->Mutate(FireLegacyFrameGrids{carbon,temperature,reaction,velocity,
			chemCH,chemC2,chemCO2});
		openvdb::GridPtrVec grids{carbon,temperature,reaction,velocity};
		if( includeCondensed ) {
			grids.push_back(condensed);
		}
		if( includeChem ) {
			grids.push_back(chemCH); grids.push_back(chemC2); grids.push_back(chemCO2);
		}
		openvdb::io::File file(path.string());
		file.write(grids);
		file.close();
		std::string canonicalError;
		const bool canonical=CanonicalizeOpenVDBFileIdentity(path.string(),canonicalError);
		Check(canonical,
			"producer replaces OpenVDB's random UUID with a content-derived identity");
		const bool durable=canonical&&DurableSyncFileAndDirectory(path,canonicalError);
		Check(durable,
			"produced sequence frame is durable before the next simulation step");
		return canonical&&durable;
	}
#endif

#if defined(RISE_ENABLE_OPENVDB)
	// Stages a temporal VDB frame and atomically publishes it with an immutable .payload-v2.json seal.
	bool WriteProductionTemporalFrame(const std::filesystem::path& path,
		const SolverFrameValues& values)
	{
		std::string error;
		const std::filesystem::path prepared=path.string()+".preparation.pending";
		const std::filesystem::path preparedSeal=prepared.string()+".payload-v2.json";
		if(std::filesystem::exists(prepared)||std::filesystem::exists(preparedSeal)||
			std::filesystem::is_symlink(prepared)||std::filesystem::is_symlink(preparedSeal))return false;
		const bool saved=WriteLegacyFireFrame(prepared,0.0f,true,values,0.8f)&&
			PublishPreparedPayload(prepared,path,values.caseRecordId,PayloadPublicationPolicy::Immutable,error);
		CleanupPreparedPayload(prepared,saved);return saved;
	}
#endif

	// ------------------------------------------------------------------ native grid.v1 frame (version 6)

	bool BuildProductionTemporalGridFrame(const SolverFrameValues& values,
		const std::vector<FireSequenceChannelDescriptor>& channels,
		Simulation::GridFrame& frame,std::string& error)
	{
		auto fail=[&](const std::string& why){error="native fire frame: "+why;return false;};
		const std::array<std::size_t,3>& n=values.dimensions;
		// The legacy writer addresses voxels with int coordinates (velocity at +1).
		constexpr std::size_t maximumExtent=std::size_t(1)<<24;
		if(n[0]==0u||n[1]==0u||n[2]==0u||n[0]>maximumExtent||n[1]>maximumExtent||n[2]>maximumExtent)
			return fail("the solver grid is empty or too large");
		const std::size_t cells=n[0]*n[1]*n[2];
		if(values.temperature.size()!=cells||values.reaction.size()!=cells||values.carbon.size()!=cells||
			values.velocity.size()!=cells)return fail("the solver fields do not cover the grid");
		const double s=values.cellWidthM;
		if(!(s>0.0)||!std::isfinite(s))return fail("the solver cell width is invalid");
		Simulation::GridFrame out;
		for(const FireSequenceChannelDescriptor& d:channels){
			const bool velocity=d.name=="velocity";
			const unsigned int components=velocity?3u:1u;
			// What each channel carries: the expressions WriteLegacyFireFrame stores.
			std::function<void(std::size_t,float*)> voxel;
			if(d.name=="carbon")voxel=[&](std::size_t i,float* v){v[0]=ProductionFrameGramsPerM3(values.carbon[i]);};
			else if(d.name=="temperature")voxel=[&](std::size_t i,float* v){v[0]=values.temperature[i];};
			else if(d.name=="reaction")voxel=[&](std::size_t i,float* v){v[0]=values.reaction[i];};
			else if(d.name=="condensed"){
				if(values.condensed.size()!=cells)return fail("condensed is declared but the solver has no condensed field");
				voxel=[&](std::size_t i,float* v){v[0]=ProductionFrameGramsPerM3(values.condensed[i]);};
			}
			else if(d.name=="steam"){
				if(values.steam.size()!=cells)return fail("steam is declared but the solver has no steam field");
				voxel=[&](std::size_t i,float* v){
					const float q=values.steam[i];
					v[0]=(q>0.0f)?ProductionFrameGramsPerM3(q):0.0f;
				};
			}
			else if(d.name=="chem_CH")voxel=[&](std::size_t i,float* v){v[0]=ProductionFrameChemBand(0u,values.reaction[i]);};
			else if(d.name=="chem_C2")voxel=[&](std::size_t i,float* v){v[0]=ProductionFrameChemBand(1u,values.reaction[i]);};
			else if(d.name=="chem_CO2")voxel=[&](std::size_t i,float* v){v[0]=ProductionFrameChemBand(2u,values.reaction[i]);};
			else if(velocity)voxel=[&](std::size_t i,float* v){for(unsigned int a=0u;a<3u;++a)v[a]=values.velocity[i][a];};
			else return fail("unknown channel "+d.name);
			// The record's lattice: the scalar grid, the velocity with a one-voxel halo at -voxelSize.
			const std::int64_t halo=velocity?1:0;
			const double translation=velocity?-s:0.0;
			if(d.valueType!=(velocity?"vec3_float32":"float32")||d.background.size()!=components)
				return fail("channel "+d.name+" has an unexpected type");
			for(unsigned int a=0u;a<3u;++a)
				if(d.dimensions[a]!=n[a]+2u*static_cast<std::uint64_t>(halo)||d.voxelSizeMeters[a]!=s||
					d.originMeters[a]!=translation)return fail("channel "+d.name+" lattice differs from the solver grid");
			Simulation::GridChannel c;
			c.name=d.name;c.units=d.units;c.components=static_cast<std::uint8_t>(components);
			c.origin={{0,0,0}};
			for(unsigned int a=0u;a<3u;++a)c.dimensions[a]=static_cast<std::uint32_t>(d.dimensions[a]);
			// OpenVDB's linear transform (uniform scale, postTranslate for the halo), column vectors.
			c.indexToWorld={{s,0.0,0.0,translation, 0.0,s,0.0,translation, 0.0,0.0,s,translation, 0.0,0.0,0.0,1.0}};
			for(unsigned int k=0u;k<components;++k){
				const float background=static_cast<float>(d.background[k]);
				std::memcpy(&c.background[k],&background,4u);
			}
			// Written voxels [lo, hi] in index space; one block per 8^3 leaf they touch.
			const std::int64_t lo=halo;
			const std::array<std::int64_t,3> hi={{halo+static_cast<std::int64_t>(n[0])-1,
				halo+static_cast<std::int64_t>(n[1])-1,halo+static_cast<std::int64_t>(n[2])-1}};
			const std::int64_t first=(lo/8)*8;
			float tuple[3]={0.0f,0.0f,0.0f};
			for(std::int64_t lx=first;lx<=hi[0];lx+=8)
				for(std::int64_t ly=first;ly<=hi[1];ly+=8)
					for(std::int64_t lz=first;lz<=hi[2];lz+=8){
						Simulation::GridBlock b;
						const std::array<std::int64_t,3> leaf={{lx,ly,lz}};
						std::size_t blockCells=1u;
						for(unsigned int a=0u;a<3u;++a){
							const std::int64_t begin=std::max(leaf[a],lo),end=std::min(leaf[a]+7,hi[a]);
							b.origin[a]=static_cast<std::int32_t>(begin);
							b.dimensions[a]=static_cast<std::uint32_t>(end-begin+1);
							blockCells*=b.dimensions[a];
						}
						b.constant=false;
						b.active.assign((blockCells+7u)/8u,0u);
						for(std::size_t ordinal=0u;ordinal<blockCells;++ordinal)
							b.active[ordinal/8u]|=static_cast<std::uint8_t>(1u<<(ordinal%8u));
						b.values.resize(blockCells*components);
						std::size_t ordinal=0u;
						for(std::uint32_t z=0u;z<b.dimensions[2];++z)
							for(std::uint32_t y=0u;y<b.dimensions[1];++y)
								for(std::uint32_t x=0u;x<b.dimensions[0];++x,++ordinal){
									const std::size_t cx=static_cast<std::size_t>(b.origin[0]-halo)+x;
									const std::size_t cy=static_cast<std::size_t>(b.origin[1]-halo)+y;
									const std::size_t cz=static_cast<std::size_t>(b.origin[2]-halo)+z;
									voxel((cz*n[1]+cy)*n[0]+cx,tuple);
									std::memcpy(&b.values[ordinal*components],tuple,4u*components);
								}
						c.blocks.push_back(std::move(b));
					}
			std::sort(c.blocks.begin(),c.blocks.end(),
				[](const Simulation::GridBlock& a,const Simulation::GridBlock& b){return a.origin<b.origin;});
			out.channels.push_back(std::move(c));
		}
		std::sort(out.channels.begin(),out.channels.end(),
			[](const Simulation::GridChannel& a,const Simulation::GridChannel& b){return a.name<b.name;});
		for(std::size_t i=1u;i<out.channels.size();++i)
			if(out.channels[i].name==out.channels[i-1u].name)return fail("duplicate channel "+out.channels[i].name);
		frame=std::move(out);
		error.clear();
		return true;
	}
	}
}
