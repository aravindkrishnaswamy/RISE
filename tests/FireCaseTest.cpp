#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Simulation/Fire/FireCondensableStream.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

using namespace RISE;

namespace
{
	int failures=0;
	void Check(bool ok,const char* text) { if(!ok){std::fprintf(stderr,"FAIL: %s\n",text);++failures;} }
	RISECBOR64::Value Replace(const RISECBOR64::Value& map,const char* key,
		const RISECBOR64::Value& value)
	{
		RISECBOR64::Value::Members members=map.GetMap();
		for(auto& member:members) if(member.first==key) member.second=value;
		return RISECBOR64::Value::MapValue(members);
	}
	void CheckLateralDomainStudy(const FireSimulationMethaneRecord& fuel)
	{
		using RISECBOR64::Value;
		FireCase::AuthoredV1 a;
		a.fuelRecordId=fuel.RecordId();a.poolDiameterM=0.30;a.heatReleaseRateKW=33.0;
		a.envelope={{0.0,1.0}};a.durationS=25.156864278900095;a.outputFramesPerS=16.0;
		a.quality="dstar";a.numericDStarTier=6.0;a.seed=1234u;a.plumeLaw=true;
		FireCase::RecordV1 base,wide,decoded;std::string error;
		if(!FireCase::BuildMethaneV1(a,fuel,{fuel.RecordId()},base,error)){
			Check(false,"r244 baseline derives");return;
		}
		const auto baselineAuthored=a;
		a.domainStudy="r244-lateral-double-v1";
		if(!FireCase::BuildMethaneV1(a,fuel,{fuel.RecordId()},wide,error)){
			Check(false,"r244 doubled domain derives");return;
		}
		Check(base.derived.nx==52u&&base.derived.ny==52u&&base.derived.nz==80u&&
			wide.derived.nx==104u&&wide.derived.ny==104u&&wide.derived.nz==80u&&
			wide.derived.cellWidthM==base.derived.cellWidthM&&
			wide.derived.extentXM==2.0*base.derived.extentXM&&
			wide.derived.extentYM==2.0*base.derived.extentYM&&
			wide.derived.extentZM==base.derived.extentZM,
			"r244 doubles only lateral extents at the unchanged tier-6 cell width");
		Check(wide.caseRecordId!=base.caseRecordId&&
			FireCase::ValidateMethaneEnvelopeV1(wide.envelopeBytes,fuel,decoded,error)&&
			decoded.envelopeBytes==wide.envelopeBytes&&decoded.authored.domainStudy==a.domainStudy,
			"r244 experiment has an identity-bearing, reproducible case record");
		Value basePayload,widePayload;
		const bool decodedPayloads=RISECBOR64::DecodeCanonical(base.payloadBytes,basePayload,&error)&&
			RISECBOR64::DecodeCanonical(wide.payloadBytes,widePayload,&error);
		Check(decodedPayloads,"r244 comparison decodes both payloads");
		if(decodedPayloads){
			const auto* b=basePayload.Find("derived");const auto* w=widePayload.Find("derived");
			const auto* baseAuthored=basePayload.Find("authored");
			Check(baseAuthored&&!baseAuthored->Find("domain_study"),
				"r244 leaves the canonical authored schema unchanged");
			if(b&&w&&b->Find("pilot")&&w->Find("pilot")){
				auto normalized=Replace(*w,"domain_cells",*b->Find("domain_cells"));
				normalized=Replace(normalized,"domain_extent_m",*b->Find("domain_extent_m"));
				normalized=Replace(normalized,"pilot",Replace(*w->Find("pilot"),"mask_rule",
					*b->Find("pilot")->Find("mask_rule")));
				RISECBOR64::Bytes expected,actual;
				Check(RISECBOR64::Encode(*b,expected,&error)&&RISECBOR64::Encode(normalized,actual,&error)&&
					expected==actual,"r244 preserves every other derived physical, source, pilot, and timing field");
			}else Check(false,"r244 derived comparison requires complete records");
		}
		std::vector<double> baseSource,wideSource;
		std::vector<std::uint8_t> basePilot,widePilot;
		if(!FireCase::BuildSourcePattern(baselineAuthored,base.derived,baseSource,error)||
			!FireCase::BuildSourcePattern(a,wide.derived,wideSource,error)||
			!FireCase::BuildPilotMask(baselineAuthored,base.derived,basePilot,error)||
			!FireCase::BuildPilotMask(a,wide.derived,widePilot,error)){
			Check(false,"r244 source and pilot arrays build");return;
		}
		bool sourceExact=wideSource.size()==104u*104u;
		bool pilotExact=widePilot.size()==104u*104u*80u;
		std::size_t activeSource=0u,activePilot=0u;
		if(sourceExact&&pilotExact){
			for(std::size_t k=0;k<80u;++k)for(std::size_t j=0;j<104u;++j)
				for(std::size_t i=0;i<104u;++i){
					const bool inside=i>=26u&&i<78u&&j>=26u&&j<78u;
					const std::size_t index=i+104u*(j+104u*k);
					const auto expectedPilot=inside?basePilot[i-26u+52u*(j-26u+52u*k)]:0u;
					pilotExact=pilotExact&&widePilot[index]==expectedPilot;
					activePilot+=widePilot[index]!=0u;
					if(k==0u){
						const double expected=inside?baseSource[i-26u+52u*(j-26u)]:0.0;
						sourceExact=sourceExact&&std::memcmp(&wideSource[index],&expected,sizeof(double))==0;
						activeSource+=wideSource[index]!=0.0;
					}
				}
		}
		Check(sourceExact&&pilotExact&&activeSource>1u&&activePilot>1u,
			"r244 embeds the exact source bytes and complete pilot mask with zero-filled margins");
		Check(base.derived.perturbationDigest==wide.derived.perturbationDigest,
			"r244 preserves the active source pattern digest");
		// Exact r246 record/clock foundation only; no launcher qualification.
		auto topAuthored=a;topAuthored.domainStudy="r246-lateral-double-top-double-v1";
		FireCase::RecordV1 top,topDecoded;
		if(!FireCase::BuildMethaneV1(topAuthored,fuel,{fuel.RecordId()},top,error)){
			Check(false,"r246 top-only experiment derives");return;
		}
		Check(top.derived.nx==104u&&top.derived.ny==104u&&top.derived.nz==160u&&
			top.derived.cellWidthM==wide.derived.cellWidthM&&
			top.derived.extentXM==wide.derived.extentXM&&top.derived.extentYM==wide.derived.extentYM&&
			top.derived.extentZM==2.0*wide.derived.extentZM&&
			top.derived.flowThroughTimeS==2.0*wide.derived.flowThroughTimeS&&
			FireCase::ScheduleFlowThroughTimeS(top.derived)==wide.derived.flowThroughTimeS&&
			top.derived.matchedScheduleFlowThroughTimeS==0x1.0d9da03060ef6p+1&&
			top.derived.preRollOrDiscardS==wide.derived.preRollOrDiscardS,
			"r246 separates doubled physical residence from exact original schedule bits");
		Check(top.caseRecordId!=wide.caseRecordId&&
			FireCase::ValidateMethaneEnvelopeV1(top.envelopeBytes,fuel,topDecoded,error)&&
			topDecoded.envelopeBytes==top.envelopeBytes&&
			topDecoded.derived.matchedScheduleFlowThroughTimeS==wide.derived.flowThroughTimeS,
			"r246 roundtrip binds geometry and experimental schedule");
		std::vector<double> topSource;std::vector<std::uint8_t> topPilot;
		const bool topArrays=FireCase::BuildSourcePattern(topAuthored,top.derived,topSource,error)&&
			FireCase::BuildPilotMask(topAuthored,top.derived,topPilot,error);
		bool arraysExact=topArrays&&topSource.size()==wideSource.size()&&
			std::memcmp(topSource.data(),wideSource.data(),wideSource.size()*sizeof(double))==0&&
			topPilot.size()==2u*widePilot.size();
		if(arraysExact)for(std::size_t n=0;n<topPilot.size();++n)
			arraysExact=arraysExact&&topPilot[n]==(n<widePilot.size()?widePilot[n]:0u);
		Check(arraysExact,"r246 preserves every common source/pilot value and zero upper pilot layers");
		Check(FireCase::PilotCommandMaximumStepS(top.derived)==
			FireCase::PilotCommandMaximumStepS(wide.derived),"r246 pilot maximum step uses original clock");
		for(const double time:{0.0,0.1,1.0,2.1063728557800188,4.0}){
			double original=0.0,taller=0.0;
			Check(FireCase::EvaluatePilotSetpointTemperatureK(wide.derived,true,time,time+0.01,original,error)&&
				FireCase::EvaluatePilotSetpointTemperatureK(top.derived,true,time,time+0.01,taller,error)&&
				original==taller,"r246 pilot ramp and deadline exactly match original schedule");
		}
		for(unsigned int mutation=0;mutation<3u;++mutation){
			auto bad=top.derived;
			if(mutation==0u)bad.nz=80u;
			if(mutation==1u)bad.matchedScheduleFlowThroughTimeS=std::nextafter(
				bad.matchedScheduleFlowThroughTimeS,3.0);
			if(mutation==2u)bad.matchedScheduleFlowThroughTimeS=-1.0;
			std::vector<double> refused;
			Check(!FireCase::BuildSourcePattern(topAuthored,bad,refused,error),
				"r246 refuses mismatched height and altered schedule reference");
		}
		Value topPayload;
		if(RISECBOR64::DecodeCanonical(top.payloadBytes,topPayload,&error)){
			const auto* derived=topPayload.Find("derived");
			const auto* schedule=derived?derived->Find("experimental_matched_schedule"):nullptr;
			Check(schedule!=nullptr,"r246 schedule exception is identity-bearing");
			if(schedule){
				const Value mutant=Replace(topPayload,"derived",Replace(*derived,"experimental_matched_schedule",
					Replace(*schedule,"reference_flow_through_time_s",Value::Float(2.106372855780019))));
				RISECBOR64::Bytes payload,resealed;
				Check(RISECBOR64::Encode(mutant,payload,&error)&&RISECBOR64::Encode(Value::MapValue({
					{"case_record_id",Value::String(RISECBOR64::SHA256Hex(payload))},{"payload",mutant}}),resealed,&error)&&
					!FireCase::ValidateMethaneEnvelopeV1(resealed,fuel,topDecoded,error),
					"r246 refuses a resealed one-ULP schedule substitution");
			}
		}else Check(false,"r246 payload decodes");

		for(unsigned int mutation=0;mutation<5u;++mutation){
			auto bad=a;
			if(mutation==0u)bad.domainStudy="unknown-study";
			if(mutation==1u)bad.numericDStarTier=8.0;
			if(mutation==2u)bad.seed=1235u;
			if(mutation==3u){bad.hasRadiativeFractionOverride=true;bad.radiativeFractionOverride=0.14;}
			if(mutation==4u)bad.envelope={{0.0,0.0},{1.0,1.0}};
			FireCase::RecordV1 refused;
			Check(!FireCase::BuildMethaneV1(bad,fuel,{fuel.RecordId()},refused,error),
				"r244 refuses a changed study name, tier, seed, chi_r, or pilot ignition envelope");
		}
	}

}

int main(int argc,char** argv)
{
	const FireSimulationMethaneRecord& fuel=FireSimulationMethaneRecord::PhysicalV1();
	CheckLateralDomainStudy(fuel);
	if(argc==2&&std::strcmp(argv[1],"--r244-domain-only")==0){
		std::printf("FireCaseTest r244 domain: %d failures\n",failures);
		return failures?1:0;
	}
	FireCase::AuthoredV1 authored;
	authored.fuelRecordId=fuel.RecordId(); authored.poolDiameterM=0.03;
	authored.heatReleaseRateKW=0.10; authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
	authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
	authored.outputFramesPerS=4.0;
	std::string error; FireCase::RecordV1 record;
	Check(FireCase::BuildMethaneV1(authored,fuel,{fuel.RecordId()},record,error),
		"r54 methane case derives and encodes");
	FireCase::RecordV1 decoded;
	Check(FireCase::ValidateEnvelopeV1(record.envelopeBytes,decoded,error) &&
		decoded.caseRecordId==record.caseRecordId,"case one-preimage envelope validates");
	Check(record.derived.resolutionTier==4.0 && record.derived.nx>0 && record.derived.nz>0 &&
		record.derived.extentXM>=7.0*authored.poolDiameterM &&
		record.derived.effectiveFlameHeightM>=authored.poolDiameterM,
		"r54 tier, upward extent rounding, and small-fire fallback hold");
	std::printf("case=%s grid=%llux%llux%llu dx=%.9g qref=%.9g\n",record.caseRecordId.c_str(),
		static_cast<unsigned long long>(record.derived.nx),static_cast<unsigned long long>(record.derived.ny),
		static_cast<unsigned long long>(record.derived.nz),record.derived.cellWidthM,
		record.derived.referenceHeatReleaseRateW);
	Check(record.derived.windowKind=="none" && record.derived.preRollOrDiscardS==0.0 &&
		record.derived.effectiveRadiativeFraction==fuel.DefaultRadiativeFraction()&&
		record.derived.maximumAcceptedTemperatureK==2300.0,
		"cold-start window, inherited methane chi_r, and r74 physical ceiling derive exactly");
	std::vector<std::uint8_t> pilotMask;
	Check(FireCase::BuildPilotMask(authored,record.derived,pilotMask,error),
		"r55 pilot mask derives from the canonical lattice");
	std::size_t pilotCells=0;
	bool pilotOnlyFirstLayer=true,pilotAnnulusExact=true;
	const double centerX=0.5*record.derived.extentXM;
	const double centerY=0.5*record.derived.extentYM;
	const double inner=0.5*authored.poolDiameterM;
	const double outer=inner+2.0*record.derived.cellWidthM;
	for(std::uint64_t k=0;k<record.derived.nz;++k)
		for(std::uint64_t j=0;j<record.derived.ny;++j)
			for(std::uint64_t i=0;i<record.derived.nx;++i) {
				const std::size_t index=static_cast<std::size_t>(i+record.derived.nx*(j+record.derived.ny*k));
				if(!pilotMask[index]) continue;
				++pilotCells;pilotOnlyFirstLayer=pilotOnlyFirstLayer&&k==0;
				const double x=(i+0.5)*record.derived.cellWidthM;
				const double y=(j+0.5)*record.derived.cellWidthM;
				const double radius=std::sqrt((x-centerX)*(x-centerX)+(y-centerY)*(y-centerY));
				pilotAnnulusExact=pilotAnnulusExact&&radius>=inner&&radius<=outer;
			}
	Check(pilotCells>0&&pilotOnlyFirstLayer&&pilotAnnulusExact&&
		record.derived.pilotModelVersion==
			"continuous_command_ramp_manifold_exact_acceptance_v6"&&
		record.derived.pilotMaskRule==
			"first_layer_center_annulus_D_over_2_to_D_over_2_plus_2dx"&&
		record.derived.pilotSetpointTemperatureK==900.0&&
		record.derived.pilotExpansionVolumeRatioCap==17.0/16.0&&
		record.derived.pilotDurationMultiplier==1.0&&
		record.derived.pilotAmbientTemperatureK==fuel.ReferenceTemperatureK()&&
		record.derived.pilotRampExponentPerFlowThrough==10.0,
		"r70 pilot block pins the command ramp, exact-pair annulus, expansion cap, and duration");
	Check(record.derived.limiterAcceptanceModelVersion=="two_class_face_infimum_v1",
		"r59 case identity echoes the canonical two-class limiter acceptance rule");
	Check(record.derived.reactionEnergyHeadroomModelVersion==
		"canonical_emitted_temperature_lower_bracket_v2",
		"r77 case identity echoes the canonical emitted-byte headroom bracket");
	Check(record.derived.pilotSetpointTemperatureK<
		record.derived.maximumAcceptedTemperatureK,
		"r77 case generation proves the pilot command lies below the physical ceiling");
	double pilotSetpoint=0.0;
	Check(FireCase::EvaluatePilotSetpointTemperatureK(record.derived,true,0.0,
		record.derived.flowThroughTimeS/20.0,pilotSetpoint,error)&&
		std::fabs(pilotSetpoint-std::sqrt(record.derived.pilotAmbientTemperatureK*
			record.derived.pilotSetpointTemperatureK))<=2.0e-15*pilotSetpoint,
		"r70 pilot follows its geometric command halfway through the ramp");
	Check(FireCase::EvaluatePilotSetpointTemperatureK(record.derived,false,0.0,
		record.derived.flowThroughTimeS/20.0,
		pilotSetpoint,error)&&pilotSetpoint==0.0,
		"r70 pilot leaves an unmasked cell inactive");
	Check(FireCase::EvaluatePilotSetpointTemperatureK(record.derived,true,
		record.derived.flowThroughTimeS,record.derived.flowThroughTimeS,
		pilotSetpoint,error)&&pilotSetpoint==0.0,
		"r70 pilot is off for a step beginning at the exact one-flow-through endpoint");
	std::vector<double> pattern;
	Check(FireCase::BuildSourcePattern(authored,record.derived,pattern,error),
		"SplitMix64 source pattern builds");
	double weighted=0.0; std::size_t active=0;
	for(double x:pattern) if(x!=0.0){weighted+=x;++active;}
	Check(active>1 && std::fabs(weighted*record.derived.cellWidthM*record.derived.cellWidthM-
		record.derived.sourceAreaM2)<=4.0*std::numeric_limits<double>::epsilon()*
		record.derived.sourceAreaM2,
		"mean-subtracted source pattern preserves authored mass flux");
	Check(record.derived.perturbationDigest==
		"e399780e495fd7495707a40190f9bf737d22c153aa006fad356b9d0bf87eb338",
		"seed 1234 has a frozen r57 source-pattern digest");
	FireCase::AuthoredV1 omittedEnvelope=authored; omittedEnvelope.envelope.clear();
	FireCase::RecordV1 steadyRecord;
	Check(FireCase::BuildMethaneV1(omittedEnvelope,fuel,{fuel.RecordId()},steadyRecord,error) &&
		steadyRecord.authored.envelope.size()==1u && steadyRecord.authored.envelope[0].timeS==0.0 &&
		steadyRecord.authored.envelope[0].value==1.0,
		"omitted envelope expands canonically to steady per schema v1");
	Check(steadyRecord.derived.preRollOrDiscardS==5.0*steadyRecord.derived.flowThroughTimeS&&
		steadyRecord.derived.pilotDurationMultiplier*steadyRecord.derived.flowThroughTimeS<
			steadyRecord.derived.preRollOrDiscardS,
		"r55 pilot is off before the exact five-flow-through statistics window begins");
	Check(FireCase::SelectTimeStepS(0.1,2.0,8.0,0.01,1.0)==0.025,
		"advective r54 timestep limit wins exactly");
	Check(std::fabs(FireCase::SelectTimeStepS(0.1,0.0,8.0,0.01,0.01)-0.011)<1e-17,
		"r54 timestep growth is capped at x1.1");
	FireCase::AuthoredV1 overrideCase=authored; overrideCase.hasRadiativeFractionOverride=true;
	overrideCase.radiativeFractionOverride=0.14; FireCase::RecordV1 overridden;
	Check(FireCase::BuildMethaneV1(overrideCase,fuel,{fuel.RecordId()},overridden,error) &&
		overridden.derived.effectiveRadiativeFraction==0.14 &&
		overridden.caseRecordId!=record.caseRecordId,"chi_r override is identity-bearing");
	Check(record.derived.floorEmissivity==0.0&&record.derived.floorRadiationModelVersion.empty(),
		"an unauthored floor keeps the gas-only adiabatic bed");
	FireCase::AuthoredV1 floorCase=authored; floorCase.hasFloorEmissivity=true;
	floorCase.floorEmissivity=1.0; FireCase::RecordV1 floored,floorParsed;
	Check(FireCase::BuildMethaneV1(floorCase,fuel,{fuel.RecordId()},floored,error) &&
		floored.derived.floorEmissivity==1.0 &&
		!floored.derived.floorRadiationModelVersion.empty() &&
		floored.caseRecordId!=record.caseRecordId,"r270 floor emissivity is identity-bearing");
	Check(FireCase::ValidateMethaneEnvelopeV1(floored.envelopeBytes,fuel,floorParsed,error) &&
		floorParsed.caseRecordId==floored.caseRecordId &&
		floorParsed.authored.hasFloorEmissivity&&floorParsed.authored.floorEmissivity==1.0,
		"r270 floor emissivity round-trips through the methane envelope");
	for(const double invalid:{0.0,-0.5,1.5}){
		FireCase::AuthoredV1 badFloor=authored; badFloor.hasFloorEmissivity=true;
		badFloor.floorEmissivity=invalid; FireCase::RecordV1 refused;
		Check(!FireCase::BuildMethaneV1(badFloor,fuel,{fuel.RecordId()},refused,error),
			"r270 floor emissivity outside (0,1] is refused");
	}
	// The sustained ignition pilot (scene option pilot_duration): identity-bearing, labelled
	// non-predictive in the record, and on past the canonical one-flow-through end.
	Check(!record.authored.hasPilotDurationMultiplier&&record.derived.pilotDurationMultiplier==1.0,
		"an unauthored pilot duration keeps the canonical one-flow-through pilot");
	{
		FireCase::AuthoredV1 pilotCase=authored; pilotCase.hasPilotDurationMultiplier=true;
		pilotCase.pilotDurationMultiplier=3.0; FireCase::RecordV1 sustained,sustainedParsed;
		Check(FireCase::BuildMethaneV1(pilotCase,fuel,{fuel.RecordId()},sustained,error) &&
			sustained.derived.pilotDurationMultiplier==3.0 &&
			sustained.caseRecordId!=record.caseRecordId &&
			sustained.derived.perturbationDigest==record.derived.perturbationDigest &&
			sustained.derived.nx==record.derived.nx && sustained.derived.nz==record.derived.nz &&
			sustained.derived.flowThroughTimeS==record.derived.flowThroughTimeS,
			"a sustained pilot is identity-bearing and changes nothing else of the case");
		Check(FireCase::ValidateMethaneEnvelopeV1(sustained.envelopeBytes,fuel,sustainedParsed,error) &&
			sustainedParsed.caseRecordId==sustained.caseRecordId &&
			sustainedParsed.authored.hasPilotDurationMultiplier &&
			sustainedParsed.authored.pilotDurationMultiplier==3.0,
			"a sustained pilot round-trips through the methane envelope");
		RISECBOR64::Value sustainedEnvelope;
		const RISECBOR64::Value* label=nullptr;
		if(RISECBOR64::DecodeCanonical(sustained.envelopeBytes,sustainedEnvelope,&error)) {
			const RISECBOR64::Value* p=sustainedEnvelope.Find("payload");
			const RISECBOR64::Value* d=p?p->Find("derived"):nullptr;
			const RISECBOR64::Value* s=d?d->Find("sustained_pilot"):nullptr;
			label=s?s->Find("record_class"):nullptr;
		}
		Check(label&&label->GetType()==RISECBOR64::Value::Text&&label->GetText()=="SYNTHETIC_NON_PREDICTIVE",
			"the sustained pilot is labelled SYNTHETIC_NON_PREDICTIVE in the case record");
		const double tFt=record.derived.flowThroughTimeS;
		double held=0.0,canonical=-1.0,ended=-1.0;
		Check(FireCase::EvaluatePilotSetpointTemperatureK(sustained.derived,true,1.5*tFt,1.5*tFt+0.001,held,error)&&
			held==sustained.derived.pilotSetpointTemperatureK&&
			FireCase::EvaluatePilotSetpointTemperatureK(record.derived,true,1.5*tFt,1.5*tFt+0.001,canonical,error)&&
			canonical==0.0&&
			FireCase::EvaluatePilotSetpointTemperatureK(sustained.derived,true,3.0*tFt,3.0*tFt,ended,error)&&
			ended==0.0,
			"the sustained pilot holds its 900 K setpoint at 1.5 flow-through times (the canonical one is off) and "
			"ends at its authored multiple");
		for(const double invalid:{1.0,0.5,16.5}){
			FireCase::AuthoredV1 badPilot=authored; badPilot.hasPilotDurationMultiplier=true;
			badPilot.pilotDurationMultiplier=invalid; FireCase::RecordV1 refused;
			Check(!FireCase::BuildMethaneV1(badPilot,fuel,{fuel.RecordId()},refused,error),
				"a pilot duration outside (1,16] is refused");
		}
	}
	// v5 soot closure lineage: active LSP/radiative/self-absorption options are identity-bearing
	// so checkpoints cannot silently cross closures, while unauthored cases keep r57 identity.
	Check(!record.authored.hasSootClosure && record.derived.sootClosureModelVersion.empty(),
		"an unauthored soot closure keeps the pre-v5 r57 case identity");
	{
		FireCase::AuthoredV1 v5=authored;
		v5.hasSootClosure=true;
		v5.hasSootLspPrefactor=true; v5.sootLspPrefactor=0.68;
		v5.sootLtbMixingCap=1; v5.sootLtbDiameterNM=20.0;
		v5.hasSootRadiativeFractionCap=true; v5.sootRadiativeFractionCap=0.45;
		v5.sootSelfAbsorption=2;
		FireCase::RecordV1 v5Rec,v5Parsed;
		Check(FireCase::BuildMethaneV1(v5,fuel,{fuel.RecordId()},v5Rec,error) &&
			v5Rec.caseRecordId!=record.caseRecordId &&
			!v5Rec.derived.sootClosureModelVersion.empty() &&
			v5Rec.derived.nx==record.derived.nx && v5Rec.derived.nz==record.derived.nz &&
			v5Rec.derived.flowThroughTimeS==record.derived.flowThroughTimeS,
			"v5 soot closure is identity-bearing and leaves case geometry/window unchanged");
		Check(FireCase::ValidateMethaneEnvelopeV1(v5Rec.envelopeBytes,fuel,v5Parsed,error) &&
			v5Parsed.caseRecordId==v5Rec.caseRecordId &&
			v5Parsed.authored.hasSootClosure &&
			v5Parsed.authored.hasSootLspPrefactor && v5Parsed.authored.sootLspPrefactor==0.68 &&
			v5Parsed.authored.sootLtbMixingCap==1 && v5Parsed.authored.sootLtbDiameterNM==20.0 &&
			v5Parsed.authored.hasSootRadiativeFractionCap && v5Parsed.authored.sootRadiativeFractionCap==0.45 &&
			v5Parsed.authored.sootSelfAbsorption==2,
			"v5 soot closure round-trips byte-identically through the methane envelope");
		auto distinctId=[&](auto mutate,const char* label){
			FireCase::AuthoredV1 mod=v5; mutate(mod);
			FireCase::RecordV1 modRec;
			Check(FireCase::BuildMethaneV1(mod,fuel,{fuel.RecordId()},modRec,error) &&
				modRec.caseRecordId!=v5Rec.caseRecordId && modRec.caseRecordId!=record.caseRecordId,label);
		};
		distinctId([](FireCase::AuthoredV1& a){a.sootLspPrefactor=6.8;},"soot_lsp_prefactor changes caseRecordId");
		distinctId([](FireCase::AuthoredV1& a){a.sootLtbMixingCap=0;},"soot_ltb_mixing_cap changes caseRecordId");
		distinctId([](FireCase::AuthoredV1& a){a.sootLtbDiameterNM=15.0;},"soot_ltb_diameter_nm changes caseRecordId");
		distinctId([](FireCase::AuthoredV1& a){a.sootRadiativeFractionCap=0.35;},"soot_radiative_fraction_cap changes caseRecordId");
		distinctId([](FireCase::AuthoredV1& a){a.sootSelfAbsorption=1;},"soot_self_absorption changes caseRecordId");
		auto refusedSoot=[&](auto mutate,const char* label){
			FireCase::AuthoredV1 bad=v5; mutate(bad);
			FireCase::RecordV1 refused;
			Check(!FireCase::BuildMethaneV1(bad,fuel,{fuel.RecordId()},refused,error),label);
		};
		refusedSoot([](FireCase::AuthoredV1& a){a.sootLspPrefactor=0.0;},"soot_lsp_prefactor=0 is refused in FireCase");
		refusedSoot([](FireCase::AuthoredV1& a){a.sootLtbMixingCap=2;},"soot_ltb_mixing_cap=2 is refused in FireCase");
		refusedSoot([](FireCase::AuthoredV1& a){a.sootLtbDiameterNM=2.0;},"soot_ltb_diameter_nm=2 is refused in FireCase");
		refusedSoot([](FireCase::AuthoredV1& a){a.hasSootRadiativeFractionCap=false;a.sootSelfAbsorption=2;},
			"soot_self_absorption without radiative cap is refused in FireCase");
		refusedSoot([](FireCase::AuthoredV1& a){a.hasSootLspPrefactor=false;a.hasSootRadiativeFractionCap=false;a.sootSelfAbsorption=0;},
			"empty hasSootClosure is refused in FireCase");
	}
	FireCase::AuthoredV1 patchCase=authored;
	patchCase.sourceKind="patch"; patchCase.patchXM=0.03; patchCase.patchZM=0.02;
	patchCase.poolDiameterM=0.0; patchCase.intensityKind="mass_flux";
	patchCase.fuelMassFluxKGPerM2S=0.01; patchCase.heatReleaseRateKW=0.0;
	patchCase.quality="dstar"; patchCase.numericDStarTier=12.5;
	FireCase::RecordV1 patchRecord;
	Check(FireCase::BuildMethaneV1(patchCase,fuel,{fuel.RecordId()},patchRecord,error) &&
		patchRecord.derived.resolutionTier==12.5 &&
		patchRecord.derived.sourceAreaM2==patchCase.patchXM*patchCase.patchZM &&
		patchRecord.derived.nominalFuelFluxKGPerM2S==0.01 &&
		FireCase::ValidateMethaneEnvelopeV1(patchRecord.envelopeBytes,fuel,decoded,error),
		"case schema v1 canonicalizes patch, mass-flux, and numeric dstar alternatives");
	FireCase::AuthoredV1 inadmissible=authored;
	inadmissible.poolDiameterM=0.01;inadmissible.heatReleaseRateKW=10.0;
	inadmissible.quality="dstar";inadmissible.numericDStarTier=6.0;
	FireCase::RecordV1 rejected;
	error.clear();
	Check(!FireCase::BuildMethaneV1(inadmissible,fuel,{fuel.RecordId()},rejected,error)&&
		error.find("smallest admissible dstar tier is")!=std::string::npos,
		"r57 rejects the archived 10 mm tier-6 extinguished case at generation and names the admissible tier");
	// Propane case derivation (0.30 m / 33 kW and NIST TN 2162r1 0.37 m / 34.4 kW).
	{
		const FireSimulationMethaneRecord& propane = FireSimulationMethaneRecord::PhysicalPropaneV1();
		const FireSimulationTransportRecord& propaneTransport =
			FireSimulationTransportRecord::ForFuel(propane);
		FireCase::AuthoredV1 pAuthored = authored;
		pAuthored.fuelRecordId = propane.RecordId();
		pAuthored.poolDiameterM = 0.30;
		pAuthored.heatReleaseRateKW = 33.0;
		pAuthored.quality = "dstar";
		pAuthored.numericDStarTier = 6.0;
		pAuthored.plumeLaw = true;
		FireCase::RecordV1 p30, p30Decoded, p30Struct;
		Check(FireCase::BuildMethaneV1(pAuthored, propane,
			{propane.RecordId(), propaneTransport.RecordId()}, p30, error) &&
			p30.caseRecordId != record.caseRecordId &&
			p30.derived.effectiveRadiativeFraction == propane.DefaultRadiativeFraction() &&
			FireCase::ValidateEnvelopeV1(p30.envelopeBytes, p30Struct, error) &&
			p30Struct.authored.fuelRecordId == propane.RecordId() &&
			FireCase::ValidateMethaneEnvelopeV1(p30.envelopeBytes, propane, p30Decoded, error) &&
			p30Decoded.caseRecordId == p30.caseRecordId &&
			!FireCase::ValidateMethaneEnvelopeV1(p30.envelopeBytes, fuel, p30Decoded, error),
			"propane 0.30 m / 33 kW case builds, round-trips, populates fuelRecordId in ValidateEnvelopeV1, and rejects methane cross-validation");
		FireCase::AuthoredV1 nist37 = pAuthored;
		nist37.poolDiameterM = 0.37;
		nist37.heatReleaseRateKW = 34.4;
		FireCase::RecordV1 p37, p37Decoded;
		Check(FireCase::BuildMethaneV1(nist37, propane,
			{propane.RecordId(), propaneTransport.RecordId()}, p37, error) &&
			p37.caseRecordId != p30.caseRecordId &&
			p37.derived.nx > 0 && p37.derived.ny > 0 && p37.derived.nz > 0 &&
			std::fabs(p37.derived.nominalFuelFluxKGPerM2S * p37.derived.sourceAreaM2 *
				propane.LowerHeatingValueJPerKG() - 34400.0) < 1.0e-6 &&
			FireCase::ValidateMethaneEnvelopeV1(p37.envelopeBytes, propane, p37Decoded, error) &&
			p37Decoded.caseRecordId == p37.caseRecordId,
			"NIST TN 2162r1 0.37 m / 34.4 kW propane case derives exact fuel mass flow and round-trips");
	}
	RISECBOR64::Bytes corrupt=record.envelopeBytes; if(!corrupt.empty()) corrupt.back()^=1;
	Check(!FireCase::ValidateEnvelopeV1(corrupt,decoded,error),"case byte mutation rejects");
	RISECBOR64::Value envelope;
	Check(RISECBOR64::DecodeCanonical(record.envelopeBytes,envelope,&error),
		"case semantic RED decodes the valid envelope");
	const RISECBOR64::Value* payload=envelope.Find("payload");
	const RISECBOR64::Value* derived=payload?payload->Find("derived"):nullptr;
	if(payload&&derived) {
		const RISECBOR64::Value changedDerived=Replace(*derived,"qdot_ref_W",
			RISECBOR64::Value::Float(record.derived.referenceHeatReleaseRateW+1.0));
		const RISECBOR64::Value changedPayload=Replace(*payload,"derived",changedDerived);
		RISECBOR64::Bytes payloadBytes,changed;
		Check(RISECBOR64::Encode(changedPayload,payloadBytes,&error) &&
			RISECBOR64::Encode(RISECBOR64::Value::MapValue({
				{"case_record_id",RISECBOR64::Value::String(RISECBOR64::SHA256Hex(payloadBytes))},
				{"payload",changedPayload}}),changed,&error),
			"self-consistent but false derived case mutation rehashes");
		Check(FireCase::ValidateEnvelopeV1(changed,decoded,error) &&
			!FireCase::ValidateMethaneEnvelopeV1(changed,fuel,decoded,error),
			"case hash integrity cannot certify false methane derivations");
		const RISECBOR64::Value changedPhysicalCeiling=Replace(*derived,
			"maximum_accepted_temperature_K",RISECBOR64::Value::Float(2500.0));
		const RISECBOR64::Value ceilingPayload=Replace(*payload,"derived",changedPhysicalCeiling);
		RISECBOR64::Bytes ceilingPayloadBytes,ceilingEnvelope;
		Check(RISECBOR64::Encode(ceilingPayload,ceilingPayloadBytes,&error)&&
			RISECBOR64::Encode(RISECBOR64::Value::MapValue({
				{"case_record_id",RISECBOR64::Value::String(
					RISECBOR64::SHA256Hex(ceilingPayloadBytes))},{"payload",ceilingPayload}}),
				ceilingEnvelope,&error)&&!FireCase::ValidateMethaneEnvelopeV1(
					ceilingEnvelope,fuel,decoded,error),
			"r74 rejects a self-consistent mutation that substitutes the opacity-domain ceiling");
		const RISECBOR64::Value* pilot=derived->Find("pilot");
		if(pilot) {
			const RISECBOR64::Value changedExpansionCap=Replace(*pilot,
				"maximum_eos_volume_ratio_per_step",RISECBOR64::Value::Float(3.0));
			const RISECBOR64::Value capDerived=Replace(*derived,"pilot",changedExpansionCap);
			const RISECBOR64::Value capPayload=Replace(*payload,"derived",capDerived);
			RISECBOR64::Bytes capPayloadBytes,capEnvelope;
			Check(RISECBOR64::Encode(capPayload,capPayloadBytes,&error)&&
				RISECBOR64::Encode(RISECBOR64::Value::MapValue({
					{"case_record_id",RISECBOR64::Value::String(
						RISECBOR64::SHA256Hex(capPayloadBytes))},{"payload",capPayload}}),
					capEnvelope,&error)&&!FireCase::ValidateMethaneEnvelopeV1(
						capEnvelope,fuel,decoded,error),
				"self-consistent pilot-cap mutation changes identity but fails r63 reproduction");
			const RISECBOR64::Value changedPilot=Replace(*pilot,"setpoint_temperature_K",
				RISECBOR64::Value::Float(901.0));
			const RISECBOR64::Value pilotDerived=Replace(*derived,"pilot",changedPilot);
			const RISECBOR64::Value pilotPayload=Replace(*payload,"derived",pilotDerived);
			RISECBOR64::Bytes pilotPayloadBytes,pilotEnvelope;
			Check(RISECBOR64::Encode(pilotPayload,pilotPayloadBytes,&error)&&
				RISECBOR64::Encode(RISECBOR64::Value::MapValue({
					{"case_record_id",RISECBOR64::Value::String(
						RISECBOR64::SHA256Hex(pilotPayloadBytes))},{"payload",pilotPayload}}),
					pilotEnvelope,&error)&&!FireCase::ValidateMethaneEnvelopeV1(
						pilotEnvelope,fuel,decoded,error),
				"self-consistent pilot setpoint mutation changes identity but fails r63 semantic reproduction");
			const RISECBOR64::Value changedThermostat=Replace(*pilot,
				"model_version",RISECBOR64::Value::String("retired_power_source_v1"));
			const RISECBOR64::Value thermostatDerived=Replace(*derived,"pilot",changedThermostat);
			const RISECBOR64::Value thermostatPayload=Replace(*payload,"derived",thermostatDerived);
			RISECBOR64::Bytes thermostatPayloadBytes,thermostatEnvelope;
			Check(RISECBOR64::Encode(thermostatPayload,thermostatPayloadBytes,&error)&&
				RISECBOR64::Encode(RISECBOR64::Value::MapValue({
					{"case_record_id",RISECBOR64::Value::String(
						RISECBOR64::SHA256Hex(thermostatPayloadBytes))},
					{"payload",thermostatPayload}}),thermostatEnvelope,&error)&&
				!FireCase::ValidateMethaneEnvelopeV1(thermostatEnvelope,fuel,decoded,error),
				"self-consistent pilot-model mutation changes identity but fails r63 semantic reproduction");
		}
		const RISECBOR64::Value* timestep=derived->Find("timestep_policy");
		if(timestep) {
			const RISECBOR64::Value changedTimestep=Replace(*timestep,"limiter_acceptance",
				RISECBOR64::Value::String("under_relaxation_rejected"));
			const RISECBOR64::Value timestepDerived=Replace(*derived,"timestep_policy",
				changedTimestep);
			const RISECBOR64::Value timestepPayload=Replace(*payload,"derived",timestepDerived);
			RISECBOR64::Bytes timestepPayloadBytes,timestepEnvelope;
			Check(RISECBOR64::Encode(timestepPayload,timestepPayloadBytes,&error)&&
				RISECBOR64::Encode(RISECBOR64::Value::MapValue({
					{"case_record_id",RISECBOR64::Value::String(
						RISECBOR64::SHA256Hex(timestepPayloadBytes))},
					{"payload",timestepPayload}}),timestepEnvelope,&error)&&
				!FireCase::ValidateMethaneEnvelopeV1(timestepEnvelope,fuel,decoded,error),
				"self-consistent limiter mutation changes identity but fails r59 semantic reproduction");
			const RISECBOR64::Value changedHeadroom=Replace(*timestep,
				"reaction_energy_headroom",RISECBOR64::Value::String("temperature_switch_rejected"));
			const RISECBOR64::Value headroomDerived=Replace(*derived,"timestep_policy",
				changedHeadroom);
			const RISECBOR64::Value headroomPayload=Replace(*payload,"derived",headroomDerived);
			RISECBOR64::Bytes headroomPayloadBytes,headroomEnvelope;
			Check(RISECBOR64::Encode(headroomPayload,headroomPayloadBytes,&error)&&
				RISECBOR64::Encode(RISECBOR64::Value::MapValue({
					{"case_record_id",RISECBOR64::Value::String(
						RISECBOR64::SHA256Hex(headroomPayloadBytes))},{"payload",headroomPayload}}),
					headroomEnvelope,&error)&&!FireCase::ValidateMethaneEnvelopeV1(
						headroomEnvelope,fuel,decoded,error),
				"r75 rejects a self-consistent reaction headroom model mutation");
		}
	}
	// Multi-fuel wood (WOOD_VOL) campfire case (0.40 m, 50 kW) builds and round-trips cleanly.
	{
		const FireSimulationMethaneRecord& wood = FireSimulationMethaneRecord::PhysicalWoodV1();
		FireCase::AuthoredV1 woodAuthored = authored;
		woodAuthored.fuelRecordId = wood.RecordId();
		woodAuthored.poolDiameterM = 0.40;
		woodAuthored.heatReleaseRateKW = 50.0;
		woodAuthored.numericDStarTier = 6.0;
		FireCase::RecordV1 woodRec, woodParsed;
		const double expectedArea = 0.25 * 3.14159265358979323846 * 0.40 * 0.40;
		const double expectedFlux = 50000.0 / (expectedArea * wood.LowerHeatingValueJPerKG());
		Check(FireCase::BuildMethaneV1(woodAuthored, wood, {wood.RecordId()}, woodRec, error) &&
			woodRec.caseRecordId != record.caseRecordId &&
			std::fabs(woodRec.derived.nominalFuelFluxKGPerM2S - expectedFlux) <= 1.0e-12 * expectedFlux &&
			FireCase::ValidateMethaneEnvelopeV1(woodRec.envelopeBytes, wood, woodParsed, error) &&
			woodParsed.caseRecordId == woodRec.caseRecordId &&
			woodParsed.authored.fuelRecordId == wood.RecordId(),
			"wood campfire (0.40 m, 50 kW) case derives flux from WOOD_VOL LHV and round-trips cleanly");
		// Cross-fuel validation must fail closed: methane record rejects wood case envelope.
		FireCase::RecordV1 wrongFuel;
		Check(!FireCase::ValidateMethaneEnvelopeV1(woodRec.envelopeBytes, fuel, wrongFuel, error),
			"methane fuel record refuses wood case envelope");

		// Stage W2 condensable organics (levoglucosan C6H10O5) case lineage & fail-closed validation.
		FireCase::AuthoredV1 woodSmokeAuthored = woodAuthored;
		woodSmokeAuthored.hasCondensableYield = true;
		woodSmokeAuthored.condensableYield = 0.015;
		FireCase::RecordV1 woodSmokeRec, woodSmokeParsed;
		Check(FireCase::BuildMethaneV1(woodSmokeAuthored, wood, {wood.RecordId()}, woodSmokeRec, error) &&
			woodSmokeRec.caseRecordId != woodRec.caseRecordId &&
			woodSmokeRec.derived.condensableOrganicsModelVersion == "condensable_organics_w2_v1" &&
			FireCase::ValidateMethaneEnvelopeV1(woodSmokeRec.envelopeBytes, wood, woodSmokeParsed, error) &&
			woodSmokeParsed.caseRecordId == woodSmokeRec.caseRecordId &&
			woodSmokeParsed.authored.hasCondensableYield &&
			woodSmokeParsed.authored.condensableYield == 0.015,
			"Stage W2 wood condensable_yield is identity-bearing and round-trips through FireCase");
		FireCase::AuthoredV1 badMethaneCond = authored;
		badMethaneCond.hasCondensableYield = true; badMethaneCond.condensableYield = 0.015;
		FireCase::AuthoredV1 badWoodCondHigh = woodAuthored;
		badWoodCondHigh.hasCondensableYield = true; badWoodCondHigh.condensableYield = 0.15;
		FireCase::RecordV1 badCondOut;
		Check(!FireCase::BuildMethaneV1(badMethaneCond, fuel, {fuel.RecordId()}, badCondOut, error) &&
			!FireCase::BuildMethaneV1(badWoodCondHigh, wood, {wood.RecordId()}, badCondOut, error),
			"FireCase refuses condensable_yield on non-wood fuels or above 0.10");

		// Opt-in vented-skirt clear enclosure: identity-bearing, round-trips, fails closed.
		FireCase::AuthoredV1 enclosedAuthored = woodSmokeAuthored;
		enclosedAuthored.hasEnclosureSkirtM = true;
		enclosedAuthored.enclosureSkirtM = 0.25;
		FireCase::RecordV1 enclosedRec, enclosedParsed;
		Check(FireCase::BuildMethaneV1(enclosedAuthored, wood, {wood.RecordId()}, enclosedRec, error) &&
			enclosedRec.caseRecordId != woodSmokeRec.caseRecordId &&
			enclosedRec.derived.enclosureModelVersion == "enclosure_vented_skirt_v1" &&
			enclosedRec.derived.enclosureSkirtM == 0.25 &&
			enclosedRec.derived.enclosureSideWallMinZ >= 1u &&
			enclosedRec.derived.enclosureSideWallMinZ < enclosedRec.derived.nz - 1u &&
			FireCase::ValidateMethaneEnvelopeV1(enclosedRec.envelopeBytes, wood, enclosedParsed, error) &&
			enclosedParsed.caseRecordId == enclosedRec.caseRecordId &&
			enclosedParsed.authored.hasEnclosureSkirtM &&
			enclosedParsed.authored.enclosureSkirtM == 0.25,
			"enclosure_skirt_m is identity-bearing, derives side_wall_min_z, and round-trips through FireCase");
		FireCase::AuthoredV1 badEncHigh = woodAuthored;
		badEncHigh.hasEnclosureSkirtM = true; badEncHigh.enclosureSkirtM = 2.0;
		FireCase::AuthoredV1 badEncZero = woodAuthored;
		badEncZero.hasEnclosureSkirtM = true; badEncZero.enclosureSkirtM = 0.0;
		FireCase::RecordV1 badEncOut;
		Check(!FireCase::BuildMethaneV1(badEncHigh, wood, {wood.RecordId()}, badEncOut, error) &&
			!FireCase::BuildMethaneV1(badEncZero, wood, {wood.RecordId()}, badEncOut, error),
			"FireCase refuses enclosure_skirt_m outside (0, 1.5]");

		// Stage W2 FireCondensableStream unit gates: Clausius-Clapeyron saturation,
		// cool->reheat->cool conservation, dt-halving convergence, 3D finite-volume conservation,
		// and Oxford ARIA mid-IR upper bound.
		using namespace RISE::FireSim;
		const FireCondensableSurrogateSpec& spec = FireCondensableSurrogateSpec::LevoglucosanPreviewV1();
		const double x300 = ComputeCondensableSaturationMoleFraction(300.0, spec);
		const double x400 = ComputeCondensableSaturationMoleFraction(400.0, spec);
		const double x650 = ComputeCondensableSaturationMoleFraction(650.0, spec);
		const double y1800 = ComputeCondensableSaturationMassFraction(1800.0, 28.97, spec);
		Check(x300 > 0.0 && x300 < 1.0e-7 &&
			std::fabs(x400 - spec.pSatRefPa / spec.referencePressurePa) < 1.0e-12 &&
			x650 == 1.0 && y1800 == 1.0,
			"Oja & Suuberg levoglucosan saturation curve hits p_sat,ref at 400 K, ~0 at 300 K, and 1.0 in flame");
		// Cool -> reheat -> cool conservation gate (FIRE_SMOKE_DESIGN.md §3.4).
		double qCv = 2.0e-3, cCond = 0.0, latentJ = 0.0, deltaC = 0.0;
		const double totalInit = qCv + cCond;
		for (int i = 0; i < 40; ++i)
			Check(ApplyCondensablePhaseStepCell(qCv, cCond, 1.0, 28.97, 350.0, 0.02, 0.005, spec, latentJ, deltaC, &error),
				"cool condensation step succeeds");
		const double cooledCond = cCond;
		const double errCool1 = std::fabs((qCv + cCond) - totalInit);
		for (int i = 0; i < 40; ++i)
			Check(ApplyCondensablePhaseStepCell(qCv, cCond, 0.4, 28.97, 900.0, 0.02, 0.005, spec, latentJ, deltaC, &error),
				"reheat evaporation step succeeds");
		const double reheatedCond = cCond;
		const double errReheat = std::fabs((qCv + cCond) - totalInit);
		for (int i = 0; i < 40; ++i)
			Check(ApplyCondensablePhaseStepCell(qCv, cCond, 1.0, 28.97, 350.0, 0.02, 0.005, spec, latentJ, deltaC, &error),
				"re-cool condensation step succeeds");
		const double recooledCond = cCond;
		const double errCool2 = std::fabs((qCv + cCond) - totalInit);
		Check(cooledCond > 1.9e-3 && reheatedCond < 1.0e-12 && recooledCond > 1.9e-3 &&
			errCool1 < 1.0e-15 && errReheat < 1.0e-15 && errCool2 < 1.0e-15,
			"cool->reheat->cool phase cycle condenses, re-evaporates completely, and conserves total mass to <1e-15");
		// Constant-T semigroup exactness + time-varying-T Lie-splitting dt-halving convergence (FIRE_SMOKE_DESIGN.md §3.4).
		auto runConstantT = [&](int nSteps) {
			double v = 2.0e-3, c = 0.0, lj = 0.0, dc = 0.0;
			const double dt = 0.02 / static_cast<double>(nSteps);
			for (int i = 0; i < nSteps; ++i)
				ApplyCondensablePhaseStepCell(v, c, 1.0, 28.97, 380.0, 0.03, dt, spec, lj, dc, nullptr);
			return c;
		};
		auto runCoolingLieSplit = [&](int nSteps) {
			double v = 2.0e-3, c = 0.0, lj = 0.0, dc = 0.0;
			const double totalT = 0.02;
			const double dt = totalT / static_cast<double>(nSteps);
			for (int i = 0; i < nSteps; ++i) {
				const double tStart = 470.0 - 100.0 * (static_cast<double>(i) * dt / totalT);
				ApplyCondensablePhaseStepCell(v, c, 1.0, 28.97, tStart, 0.01, dt, spec, lj, dc, nullptr);
			}
			return c;
		};
		const double cConst1 = runConstantT(1), cConst8 = runConstantT(8);
		const double cLie2 = runCoolingLieSplit(2), cLie4 = runCoolingLieSplit(4),
			cLie8 = runCoolingLieSplit(8), cLie16 = runCoolingLieSplit(16);
		Check(std::fabs(cConst1 - cConst8) < 1.0e-14 &&
			std::fabs(cLie8 - cLie16) < 0.6 * std::fabs(cLie4 - cLie8) &&
			std::fabs(cLie4 - cLie8) < 0.6 * std::fabs(cLie2 - cLie4),
			"condensable phase-transfer step is semigroup-exact at constant T and O(dt) Lie-splitting convergent across dew-point cooling");
		// 3D finite-volume advection + diffusion + phase transfer conservation & spatial separation.
		const std::array<std::size_t,3> dims = {{6u, 6u, 8u}};
		const std::size_t nCells = dims[0] * dims[1] * dims[2];
		const double dx = 0.05;
		FireCondensableFieldState field;
		field.Reset(dims, dx, 0.02);
		std::vector<double> uFace((dims[0] + 1u) * dims[1] * dims[2], 0.0);
		std::vector<double> vFace(dims[0] * (dims[1] + 1u) * dims[2], 0.0);
		std::vector<double> wFace(dims[0] * dims[1] * (dims[2] + 1u), 1.2);
		for (std::size_t y = 0; y < dims[1]; ++y)
			for (std::size_t x = 0; x < dims[0]; ++x)
				wFace[y * dims[0] + x] = 0.0;
		std::vector<double> diff(nCells, 0.004), tau(nCells, 0.02), rhoG(nCells, 0.7), wc(nCells, 28.97);
		std::vector<double> temp(nCells, 350.0), reacted(nCells, 0.0);
		for (std::size_t z = 0; z < dims[2]; ++z)
			for (std::size_t y = 0; y < dims[1]; ++y)
				for (std::size_t x = 0; x < dims[0]; ++x) {
					const std::size_t idx = (z * dims[1] + y) * dims[0] + x;
					temp[idx] = (z < 3u) ? 1600.0 : 360.0;
					rhoG[idx] = (z < 3u) ? 0.22 : 0.98;
					if (z == 1u && x >= 2u && x <= 3u && y >= 2u && y <= 3u) reacted[idx] = 0.05;
				}
		FireCondensableStepInput stepIn;
		stepIn.dimensions = dims; stepIn.cellWidthM = dx;
		stepIn.faceVelocityMPerS = {{&uFace, &vFace, &wFace}};
		stepIn.diffusivityM2PerS = &diff; stepIn.mixingTimeS = &tau;
		stepIn.carrierGasDensityKGPerM3 = &rhoG; stepIn.carrierMolarMassKGPerKMol = &wc;
		stepIn.temperatureK = &temp; stepIn.reactedFuelKGPerM3 = &reacted;
		stepIn.dtS = 0.01;
		bool advOk = true;
		for (int s = 0; s < 25 && advOk; ++s)
			advOk = AdvanceCondensableStreamStep(field, stepIn, spec, &error);
		double hotCondMax = 0.0, coolCondMax = 0.0;
		bool allNonNeg = true;
		for (std::size_t z = 0; z < dims[2]; ++z)
			for (std::size_t y = 0; y < dims[1]; ++y)
				for (std::size_t x = 0; x < dims[0]; ++x) {
					const std::size_t idx = (z * dims[1] + y) * dims[0] + x;
					if (field.vaporKGPerM3[idx] < 0.0 || field.condensedKGPerM3[idx] < 0.0) allNonNeg = false;
					if (z < 3u) hotCondMax = std::max(hotCondMax, field.condensedKGPerM3[idx]);
					else coolCondMax = std::max(coolCondMax, field.condensedKGPerM3[idx]);
				}
		const double irBoundW = EstimateCondensedOrganicsMidIRUpperBoundW(field, temp, 300.0);
		Check(advOk && allNonNeg && hotCondMax == 0.0 && coolCondMax > 1.0e-5 &&
			field.ConservationRelativeError() < 1.0e-12 &&
			std::isfinite(irBoundW) && irBoundW > 0.0 && irBoundW < 500.0,
			"3D condensable advection/diffusion/phase-transfer conserves mass (<1e-12), stays zero in 1600 K flame, condenses in 360 K plume, and bounds mid-IR cooling");
		// Mass-fraction diffusion (rho*D*grad(Y)) and zero-gradient open boundaries:
		// a uniform mass fraction Y = 1e-3 across a 1600 K / 300 K density jump with zero velocity
		// must stay uniform (zero drift) and produce zero open-boundary diffusive loss.
		{
			const std::array<std::size_t,3> dDims = {{4u, 4u, 6u}};
			const std::size_t dCells = dDims[0] * dDims[1] * dDims[2];
			FireCondensableFieldState uniField;
			uniField.Reset(dDims, 0.05, 0.02);
			std::vector<double> u0((dDims[0] + 1u) * dDims[1] * dDims[2], 0.0);
			std::vector<double> v0(dDims[0] * (dDims[1] + 1u) * dDims[2], 0.0);
			std::vector<double> w0(dDims[0] * dDims[1] * (dDims[2] + 1u), 0.0);
			std::vector<double> dDiff(dCells, 0.01), dTau(dCells, 1.0e9), dRho(dCells, 1.18), dWc(dCells, 28.97);
			std::vector<double> dTemp(dCells, 1600.0), dReact(dCells, 0.0);
			const double yUniform = 1.0e-3;
			for (std::size_t z = 0; z < dDims[2]; ++z)
				for (std::size_t y = 0; y < dDims[1]; ++y)
					for (std::size_t x = 0; x < dDims[0]; ++x) {
						const std::size_t idx = (z * dDims[1] + y) * dDims[0] + x;
						dTemp[idx] = (z < 3u) ? 1600.0 : 300.0;
						dRho[idx] = (z < 3u) ? 0.22 : 1.18;
						uniField.vaporKGPerM3[idx] = yUniform * dRho[idx];
					}
			uniField.cumulativeProducedKG = uniField.TotalVaporMassKG();
			FireCondensableStepInput dIn;
			dIn.dimensions = dDims; dIn.cellWidthM = 0.05;
			dIn.faceVelocityMPerS = {{&u0, &v0, &w0}};
			dIn.diffusivityM2PerS = &dDiff; dIn.mixingTimeS = &dTau;
			dIn.carrierGasDensityKGPerM3 = &dRho; dIn.carrierMolarMassKGPerKMol = &dWc;
			dIn.temperatureK = &dTemp; dIn.reactedFuelKGPerM3 = &dReact;
			dIn.dtS = 0.01;
			bool uniOk = true;
			for (int s = 0; s < 10 && uniOk; ++s)
				uniOk = AdvanceCondensableStreamStep(uniField, dIn, spec, &error);
			double maxYDrift = 0.0;
			for (std::size_t i = 0; i < dCells; ++i) {
				const double yVal = (uniField.vaporKGPerM3[i] + uniField.condensedKGPerM3[i]) / dRho[i];
				maxYDrift = std::max(maxYDrift, std::fabs(yVal - yUniform));
			}
			Check(uniOk && maxYDrift < 1.0e-12 &&
				uniField.cumulativeOutflowVaporKG == 0.0 && uniField.cumulativeOutflowCondensedKG == 0.0,
				"condensable rho*D*grad(Y) diffusion preserves uniform mass fraction across 1600/300 K density jump with zero open-boundary diffusive loss");
		}
		Check(std::fabs(spec.pSatRefPa - std::exp(31.19 - 12066.0 / 400.0)) < 1.0e-15,
			"levoglucosan p_sat,ref literal matches exp(31.19 - 12066/400) to IEEE-754 precision");
		// Vented-skirt enclosure in FireCondensableStream: solid ceiling + side walls for z >= 2
		// must trap 100% of upward/lateral smoke in the upper box with zero outflow.
		{
			const std::array<std::size_t,3> eDims = {{6u, 6u, 6u}};
			const std::size_t eCells = eDims[0] * eDims[1] * eDims[2];
			FireCondensableFieldState encField;
			encField.Reset(eDims, 0.05, 0.02);
			std::vector<double> eu((eDims[0] + 1u) * eDims[1] * eDims[2], 0.0);
			std::vector<double> ev(eDims[0] * (eDims[1] + 1u) * eDims[2], 0.0);
			std::vector<double> ew(eDims[0] * eDims[1] * (eDims[2] + 1u), 0.0);
			for (std::size_t z = 2u; z < eDims[2]; ++z)
				for (std::size_t y = 0; y < eDims[1]; ++y)
					for (std::size_t x = 0; x <= eDims[0]; ++x)
						eu[(z * eDims[1] + y) * (eDims[0] + 1u) + x] = (x >= eDims[0] / 2u) ? 0.4 : -0.4;
			for (std::size_t z = 1u; z < eDims[2]; ++z)
				for (std::size_t y = 0; y < eDims[1]; ++y)
					for (std::size_t x = 0; x < eDims[0]; ++x)
						ew[(z * eDims[1] + y) * eDims[0] + x] = 0.6;
			std::vector<double> eDiff(eCells, 0.005), eTau(eCells, 0.02), eRho(eCells, 1.0), eWc(eCells, 28.97);
			std::vector<double> eTemp(eCells, 340.0), eReact(eCells, 0.0);
			eReact[(3u * eDims[1] + 3u) * eDims[0] + 3u] = 0.05;
			FireCondensableStepInput eIn;
			eIn.dimensions = eDims; eIn.cellWidthM = 0.05;
			eIn.boundary[5] = FireCondensableBoundaryAdiabaticWall;
			eIn.sideWallMinZ = 2u;
			eIn.faceVelocityMPerS = {{&eu, &ev, &ew}};
			eIn.diffusivityM2PerS = &eDiff; eIn.mixingTimeS = &eTau;
			eIn.carrierGasDensityKGPerM3 = &eRho; eIn.carrierMolarMassKGPerKMol = &eWc;
			eIn.temperatureK = &eTemp; eIn.reactedFuelKGPerM3 = &eReact;
			eIn.dtS = 0.01;
			bool encOk = true;
			for (int s = 0; s < 15 && encOk; ++s)
				encOk = AdvanceCondensableStreamStep(encField, eIn, spec, &error);
			Check(encOk &&
				encField.cumulativeOutflowVaporKG == 0.0 &&
				encField.cumulativeOutflowCondensedKG == 0.0 &&
				encField.TotalCondensedMassKG() > 1.0e-7 &&
				encField.ConservationRelativeError() < 1.0e-12,
				"vented-skirt enclosure traps condensable smoke at ceiling and upper side walls with zero outflow");
		}
	}
	std::printf("FireCaseTest: %d failures\n",failures);
	return failures?1:0;
}
