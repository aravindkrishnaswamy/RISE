//////////////////////////////////////////////////////////////////////
//
//  FireCase.cpp - Canonical fire-case-v1 record and r54 derivations
//
//  Implements deterministic methane fire-case derivation (Heskestad
//  flame height, D* cell sizing, burner perturbation pattern, pilot
//  annulus & temperature ramp), r244/r246 domain studies, r270 floor
//  radiation, r271 inert-plume diagnostics, CFL timestep selection,
//  and byte-exact CBOR64 envelope validation.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireCase.h"
#include "FireProductionForce.h"
#include "FireSimulationRecords.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

#if defined(_MSC_VER)
#define RISE_FIRECASE_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define RISE_FIRECASE_NOINLINE __attribute__((noinline))
#else
#define RISE_FIRECASE_NOINLINE
#endif

using RISE::RISECBOR64::Value;

namespace
{
	// ------------------------------------------------------------------
	// Basic CBOR/validation helpers and r244/r246 doubled-domain baseline
	// ------------------------------------------------------------------
	bool Fail(std::string& error,const char* text) { error=text; return false; }
	bool FinitePositive(const double x) { return std::isfinite(x) && x>0.0; }
	std::uint64_t CeilCells(const double extent,const double dx)
	{
		return static_cast<std::uint64_t>(std::ceil(extent/dx));
	}
	Value FloatArray(const std::vector<double>& values)
	{
		Value::Values result; for(const double x:values) result.push_back(Value::Float(x));
		return Value::ArrayValue(result);
	}
	bool ExactKeys(const Value& value,const std::vector<std::string>& expected)
	{
		if(value.GetType()!=Value::Map || value.GetMap().size()!=expected.size()) return false;
		for(const std::string& key:expected) if(!value.Find(key.c_str())) return false;
		return true;
	}
	bool ReadFloat(const Value* value,double& result)
	{
		if(!value || value->GetType()!=Value::Float64 || !std::isfinite(value->GetFloat())) return false;
		result=value->GetFloat(); return true;
	}
	bool IsDigest(const std::string& value)
	{
		if(value.size()!=64u) return false;
		for(const char c:value) if(!((c>='0'&&c<='9')||(c>='a'&&c<='f'))) return false;
		return true;
	}
	// Recovers the canonical un-doubled tier-6 capstone grid so r244/r246 studies
	// can translate the exact source pattern and pilot mask into the doubled lattice.
	bool LateralStudyBaseline(const RISE::FireCase::AuthoredV1& authored,
		const RISE::FireCase::DerivedV1& derived,RISE::FireCase::DerivedV1& baseline,
		std::string& error)
	{
		if((authored.domainStudy!="r244-lateral-double-v1"&&
			authored.domainStudy!="r246-lateral-double-top-double-v1")||authored.sourceKind!="pool"||
			authored.poolDiameterM!=0.30||authored.intensityKind!="hrr"||
			authored.heatReleaseRateKW!=33.0||authored.quality!="dstar"||
			authored.numericDStarTier!=6.0||!authored.plumeLaw||
			!FinitePositive(derived.cellWidthM))
			return Fail(error,"r244 domain study requires the tier-6 capstone geometry");
		baseline=derived;
		baseline.nx=CeilCells(authored.poolDiameterM+6.0*authored.poolDiameterM,derived.cellWidthM);
		baseline.ny=baseline.nx;
		if(!baseline.nx||baseline.nx%2u||derived.nx!=2u*baseline.nx||derived.ny!=2u*baseline.ny)
			return Fail(error,"r244 domain study requires an integer translated doubled lattice");
		baseline.nz=CeilCells(5.0*derived.effectiveFlameHeightM,derived.cellWidthM);
		const bool topStudy=authored.domainStudy=="r246-lateral-double-top-double-v1";
		if(derived.nz!=(topStudy?2u:1u)*baseline.nz)
			return Fail(error,"domain study height does not match its selector");
		baseline.extentZM=baseline.nz*baseline.cellWidthM;
		baseline.flowThroughTimeS=baseline.extentZM/std::sqrt(9.80665*baseline.characteristicDiameterM);
		if(topStudy&&derived.matchedScheduleFlowThroughTimeS!=baseline.flowThroughTimeS)
			return Fail(error,"top study schedule must exactly match the original geometry");
		baseline.matchedScheduleFlowThroughTimeS=0.0;
		baseline.extentXM=baseline.nx*baseline.cellWidthM;
		baseline.extentYM=baseline.ny*baseline.cellWidthM;
		return true;
	}
}

// ==================================================================
// Source perturbation pattern and pilot annulus geometry
// ==================================================================
std::uint64_t RISE::FireCase::SplitMix64(std::uint64_t value)
{
	value += UINT64_C(0x9E3779B97F4A7C15);
	value = (value^(value>>30))*UINT64_C(0xBF58476D1CE4E5B9);
	value = (value^(value>>27))*UINT64_C(0x94D049BB133111EB);
	return value^(value>>31);
}

namespace
{
	// Appendix A §2.1 accepted-state bracket (not serialized).  Out of line for the
	// same reason as the helpers below: BuildMethaneV1's fast-math arithmetic must
	// not be perturbed by inlined new code.  V1 keeps today's [300, 2300] K.
	RISE_FIRECASE_NOINLINE void DeriveAcceptedTemperatureBracket(
		const RISE::FireSimulationMethaneRecord& fuel,RISE::FireCase::DerivedV1& d)
	{
		RISE::FireCase::AcceptedTemperatureBracket(fuel,d.maximumAcceptedTemperatureK,
			d.acceptedTemperatureMinK,d.acceptedTemperatureMaxK);
	}

	// fire-case-v1 is the V1 (schema 1) manifold's case; a Phase 3 V2 fuel record is refused.
	RISE_FIRECASE_NOINLINE bool FuelIsV1(const RISE::FireSimulationMethaneRecord& fuel)
	{
		return fuel.SchemaVersion()==1u;
	}

	// r270 floor radiation stays out of line: BuildMethaneV1 is compiled with
	// fast-math, and inlining new code there would perturb its historical
	// identity-bearing arithmetic.
	RISE_FIRECASE_NOINLINE bool DeriveFloorRadiationV1(const RISE::FireCase::AuthoredV1& a,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(!std::isfinite(a.floorEmissivity)||!(a.floorEmissivity>0.0)||a.floorEmissivity>1.0) {
			error="fire case floor emissivity is invalid"; return false;
		}
		d.floorEmissivity=a.floorEmissivity;
		d.floorRadiationModelVersion="r270_fds_adiabatic_gray_floor_thin_point_kernel_v1";
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendFloorAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"floor_emissivity",Value::Float(a.floorEmissivity)});
	}

	RISE_FIRECASE_NOINLINE void AppendFloorDerivedV1(const RISE::FireCase::DerivedV1& d,
		Value::Members& members)
	{
		members.push_back({"floor_radiation",Value::MapValue({
			{"emissivity",Value::Float(d.floorEmissivity)},
			{"model_version",Value::String(d.floorRadiationModelVersion)}})});
	}

	// The sustained pilot stays out of line for the same reason as the floor.
	// It only lengthens the r57 pilot (the ring, setpoint and ramp are the
	// canonical ones); the heat it adds is not from the fuel.
	RISE_FIRECASE_NOINLINE bool DeriveSustainedPilotV1(const RISE::FireCase::AuthoredV1& a,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(!std::isfinite(a.pilotDurationMultiplier)||!(a.pilotDurationMultiplier>1.0)||
			a.pilotDurationMultiplier>RISE::FireCase::SustainedPilotMaximumMultiplier) {
			error="fire case pilot duration multiplier is invalid (must lie in (1, 16])"; return false;
		}
		if(!a.domainStudy.empty()) {
			error="fire case domain studies keep the one-flow-through pilot"; return false;
		}
		d.pilotDurationMultiplier=a.pilotDurationMultiplier;
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendSustainedPilotAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"pilot_duration_multiplier_t_ft",Value::Float(a.pilotDurationMultiplier)});
	}

	RISE_FIRECASE_NOINLINE void AppendSustainedPilotDerivedV1(Value::Members& members)
	{
		members.push_back({"sustained_pilot",Value::MapValue({
			{"heat_source",Value::String("burner_rim_ring_held_at_pilot_setpoint_not_fuel")},
			{"model_version",Value::String("r57_pilot_held_past_one_flow_through_v1")},
			{"record_class",Value::String("SYNTHETIC_NON_PREDICTIVE")}})});
	}

	// v5 soot closure stays out of line for the same reason as the floor and sustained pilot:
	// absent keeps BuildMethaneV1's historical r57/r270 canonical bytes and case ID bit-identical.
	RISE_FIRECASE_NOINLINE bool DeriveSootClosureV1(const RISE::FireCase::AuthoredV1& a,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(a.hasSootLspPrefactor) {
			if(!std::isfinite(a.sootLspPrefactor)||!(a.sootLspPrefactor>0.0)||
				a.sootLspPrefactor>1000.0) {
				error="fire case soot LSP prefactor is invalid (must lie in (0, 1000])"; return false;
			}
			if(a.sootLtbMixingCap!=0&&a.sootLtbMixingCap!=1) {
				error="fire case soot LTB mixing cap must be 0 or 1"; return false;
			}
			if(!std::isfinite(a.sootLtbDiameterNM)||a.sootLtbDiameterNM<5.0||
				a.sootLtbDiameterNM>100.0) {
				error="fire case soot LTB spherule diameter must lie in [5, 100] nm"; return false;
			}
		}
		if(a.hasSootRadiativeFractionCap) {
			if(!std::isfinite(a.sootRadiativeFractionCap)||!(a.sootRadiativeFractionCap>0.0)||
				a.sootRadiativeFractionCap>1.0) {
				error="fire case soot radiative fraction cap must lie in (0, 1]"; return false;
			}
		}
		if(a.sootSelfAbsorption<0||a.sootSelfAbsorption>2) {
			error="fire case soot self-absorption level must be 0, 1 or 2"; return false;
		}
		if(a.sootSelfAbsorption>=1&&!a.hasSootRadiativeFractionCap) {
			error="fire case soot self-absorption requires soot radiative fraction cap"; return false;
		}
		if(!a.hasSootLspPrefactor&&!a.hasSootRadiativeFractionCap&&a.sootSelfAbsorption==0) {
			error="fire case soot closure flag set without any active soot parameter"; return false;
		}
		d.sootClosureModelVersion=a.hasSootLspPrefactor?
			"lsp_o2free_ltb_v1":"r273_soot_radiation_v1";
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendSootClosureAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"soot_closure",Value::MapValue({
			{"lsp_prefactor_m3_per_kg_s",a.hasSootLspPrefactor?Value::Float(a.sootLspPrefactor):Value()},
			{"ltb_diameter_nm",Value::Float(a.hasSootLspPrefactor?a.sootLtbDiameterNM:
				RISE::FireSimulationMethaneRecord::DefaultMethaneSootLtbDiameterNM)},
			{"ltb_mixing_cap",Value::Unsigned(static_cast<std::uint64_t>(a.hasSootLspPrefactor?a.sootLtbMixingCap:1))},
			{"radiative_fraction_cap",a.hasSootRadiativeFractionCap?Value::Float(a.sootRadiativeFractionCap):Value()},
			{"self_absorption",Value::Unsigned(static_cast<std::uint64_t>(a.sootSelfAbsorption))}})});
	}

	RISE_FIRECASE_NOINLINE void AppendSootClosureDerivedV1(const RISE::FireCase::AuthoredV1& a,
		const RISE::FireCase::DerivedV1& d,Value::Members& members)
	{
		members.push_back({"soot_closure",Value::MapValue({
			{"lsp_active",Value::Bool(a.hasSootLspPrefactor)},
			{"model_version",Value::String(d.sootClosureModelVersion)},
			{"self_absorption",Value::Unsigned(static_cast<std::uint64_t>(a.sootSelfAbsorption))}})});
	}

	RISE_FIRECASE_NOINLINE bool ParseSootClosureAuthoredV1(const Value& soot,
		RISE::FireCase::AuthoredV1& parsed,std::string& error)
	{
		if(!ExactKeys(soot,{"lsp_prefactor_m3_per_kg_s","ltb_diameter_nm","ltb_mixing_cap",
			"radiative_fraction_cap","self_absorption"})) {
			error="fire case soot_closure schema is malformed"; return false;
		}
		parsed.hasSootClosure=true;
		const Value* lsp=soot.Find("lsp_prefactor_m3_per_kg_s");
		if(lsp && lsp->GetType()!=Value::Null) {
			if(!ReadFloat(lsp,parsed.sootLspPrefactor)) {
				error="fire case soot_closure lsp_prefactor is malformed"; return false;
			}
			parsed.hasSootLspPrefactor=true;
		}
		if(!ReadFloat(soot.Find("ltb_diameter_nm"),parsed.sootLtbDiameterNM)) {
			error="fire case soot_closure ltb_diameter_nm is malformed"; return false;
		}
		const Value* cap=soot.Find("ltb_mixing_cap");
		if(!cap || cap->GetType()!=Value::UnsignedInteger || cap->GetIntegerArgument()>1u) {
			error="fire case soot_closure ltb_mixing_cap is malformed"; return false;
		}
		parsed.sootLtbMixingCap=static_cast<int>(cap->GetIntegerArgument());
		const Value* rad=soot.Find("radiative_fraction_cap");
		if(rad && rad->GetType()!=Value::Null) {
			if(!ReadFloat(rad,parsed.sootRadiativeFractionCap)) {
				error="fire case soot_closure radiative_fraction_cap is malformed"; return false;
			}
			parsed.hasSootRadiativeFractionCap=true;
		}
		const Value* sa=soot.Find("self_absorption");
		if(!sa || sa->GetType()!=Value::UnsignedInteger || sa->GetIntegerArgument()>2u) {
			error="fire case soot_closure self_absorption is malformed"; return false;
		}
		parsed.sootSelfAbsorption=static_cast<int>(sa->GetIntegerArgument());
		return true;
	}

	// Stage W2 companion condensable organics (out of line so absent retains bit-identical
	// BuildMethaneV1 bytes and case ID for methane, propane, and Stage W1 wood).
	RISE_FIRECASE_NOINLINE bool DeriveCondensableOrganicsV1(const RISE::FireCase::AuthoredV1& a,
		const RISE::FireSimulationMethaneRecord& fuel,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(fuel.FuelId()!="wood") {
			error="fire case condensable_yield requires fuel \"wood\""; return false;
		}
		if(!std::isfinite(a.condensableYield)||!(a.condensableYield>0.0)||
			a.condensableYield>0.10) {
			error="fire case condensable_yield must lie in (0, 0.10]"; return false;
		}
		d.condensableOrganicsModelVersion="condensable_organics_w2_v1";
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendCondensableOrganicsAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"condensable_organics",Value::MapValue({
			{"surrogate_id",Value::String("levoglucosan_clausius_clapeyron_preview_v1")},
			{"yield_kg_per_kg_fuel",Value::Float(a.condensableYield)}})});
	}

	RISE_FIRECASE_NOINLINE void AppendCondensableOrganicsDerivedV1(const RISE::FireCase::DerivedV1& d,
		Value::Members& members)
	{
		members.push_back({"condensable_organics",Value::MapValue({
			{"coupling",Value::String("one_way_companion_preview")},
			{"formula",Value::String("C6H10O5")},
			{"model_version",Value::String(d.condensableOrganicsModelVersion)}})});
	}

	RISE_FIRECASE_NOINLINE bool ParseCondensableOrganicsAuthoredV1(const Value& cond,
		RISE::FireCase::AuthoredV1& parsed,std::string& error)
	{
		if(!ExactKeys(cond,{"surrogate_id","yield_kg_per_kg_fuel"})) {
			error="fire case condensable_organics schema is malformed"; return false;
		}
		const Value* surrogate=cond.Find("surrogate_id");
		if(!surrogate || surrogate->GetType()!=Value::Text ||
			surrogate->GetText()!="levoglucosan_clausius_clapeyron_preview_v1") {
			error="fire case condensable_organics surrogate_id is unknown"; return false;
		}
		if(!ReadFloat(cond.Find("yield_kg_per_kg_fuel"),parsed.condensableYield)) {
			error="fire case condensable_organics yield is malformed"; return false;
		}
		parsed.hasCondensableYield=true;
		return true;
	}

	// Opt-in vented-skirt enclosure (out of line so absent retains bit-identical
	// BuildMethaneV1 bytes and case ID for all existing open-air runs).
	RISE_FIRECASE_NOINLINE bool DeriveEnclosureSkirtV1(const RISE::FireCase::AuthoredV1& a,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(!std::isfinite(a.enclosureSkirtM)||!(a.enclosureSkirtM>0.0)||
			a.enclosureSkirtM>1.5) {
			error="fire case enclosure_skirt_m must lie in (0, 1.5]"; return false;
		}
		if(!(d.cellWidthM>0.0)||d.nz<4u||a.enclosureSkirtM>=d.extentZM-2.0*d.cellWidthM) {
			error="fire case enclosure_skirt_m exceeds domain height margin"; return false;
		}
		const double rounded=std::floor(a.enclosureSkirtM/d.cellWidthM+0.5);
		const std::uint64_t raw=rounded<1.0?1u:static_cast<std::uint64_t>(rounded);
		d.enclosureSkirtM=a.enclosureSkirtM;
		d.enclosureSideWallMinZ=std::min<std::uint64_t>(std::max<std::uint64_t>(raw,1u),d.nz-2u);
		d.enclosureModelVersion="enclosure_vented_skirt_v1";
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendEnclosureSkirtAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"enclosure_skirt",Value::MapValue({
			{"skirt_height_m",Value::Float(a.enclosureSkirtM)}})});
	}

	RISE_FIRECASE_NOINLINE void AppendEnclosureSkirtDerivedV1(const RISE::FireCase::DerivedV1& d,
		Value::Members& members)
	{
		members.push_back({"enclosure",Value::MapValue({
			{"ceiling_kind",Value::String("adiabatic_wall")},
			{"model_version",Value::String(d.enclosureModelVersion)},
			{"side_wall_min_z",Value::Unsigned(d.enclosureSideWallMinZ)},
			{"skirt_height_m",Value::Float(d.enclosureSkirtM)}})});
	}

	// Phase 3 case ambient temperature (out of line like the other opt-in members, so
	// absent retains bit-identical BuildMethaneV1 bytes and case ID).
	RISE_FIRECASE_NOINLINE bool DeriveAmbientTemperatureV1(const RISE::FireCase::AuthoredV1& a,
		RISE::FireCase::DerivedV1& d,std::string& error)
	{
		if(!std::isfinite(a.ambientTemperatureK)||a.ambientTemperatureK<255.0||a.ambientTemperatureK>500.0||
			!(a.ambientTemperatureK<d.pilotSetpointTemperatureK)) {
			error="fire case ambient_temperature_K must lie in [255, 500] K"; return false;
		}
		// The fuel record's reference (d.pilotAmbientTemperatureK before this) is stated by
		// leaving the member out, as the sibling members refuse their defaults.
		if(a.ambientTemperatureK==d.pilotAmbientTemperatureK) {
			error="fire case ambient_temperature_K equal to the fuel record's reference is stated by leaving it out";
			return false;
		}
		d.pilotAmbientTemperatureK=a.ambientTemperatureK;
		return true;
	}

	RISE_FIRECASE_NOINLINE void AppendAmbientTemperatureAuthoredV1(const RISE::FireCase::AuthoredV1& a,
		Value::Members& members)
	{
		members.push_back({"ambient_temperature_K",Value::Float(a.ambientTemperatureK)});
	}

	RISE_FIRECASE_NOINLINE bool ParseAmbientTemperatureAuthoredV1(const Value& ambient,
		RISE::FireCase::AuthoredV1& parsed,std::string& error)
	{
		if(!ReadFloat(&ambient,parsed.ambientTemperatureK)) {
			error="fire case ambient temperature is malformed"; return false;
		}
		parsed.hasAmbientTemperatureK=true;
		return true;
	}

	RISE_FIRECASE_NOINLINE bool ParseEnclosureSkirtAuthoredV1(const Value& enc,
		RISE::FireCase::AuthoredV1& parsed,std::string& error)
	{
		if(!ExactKeys(enc,{"skirt_height_m"})) {
			error="fire case enclosure_skirt schema is malformed"; return false;
		}
		if(!ReadFloat(enc.Find("skirt_height_m"),parsed.enclosureSkirtM)) {
			error="fire case enclosure_skirt height is malformed"; return false;
		}
		parsed.hasEnclosureSkirtM=true;
		return true;
	}
}

// Selects cell centers within the equivalent burner circle, applies zero-mean
// +-1% SplitMix64 variation, and nudges the last active cell via nextafter so
// the discrete sum matches sourceAreaM2 / dx^2 exactly.
bool RISE::FireCase::BuildSourcePattern(const AuthoredV1& authored,
	const DerivedV1& derived,std::vector<double>& result,std::string& error)
{
	if(!derived.nx || !derived.ny || !derived.nz || !FinitePositive(derived.cellWidthM))
		return Fail(error,"fire case source pattern has an invalid grid");
	if(!authored.domainStudy.empty()) {
		DerivedV1 baseline;
		if(!LateralStudyBaseline(authored,derived,baseline,error)) return false;
		AuthoredV1 canonical=authored; canonical.domainStudy.clear();
		std::vector<double> original;
		if(!BuildSourcePattern(canonical,baseline,original,error)) return false;
		result.assign(static_cast<std::size_t>(derived.nx*derived.ny),0.0);
		for(std::uint64_t j=0;j<baseline.ny;++j) for(std::uint64_t i=0;i<baseline.nx;++i)
			result[static_cast<std::size_t>(i+baseline.nx/2u+derived.nx*(j+baseline.ny/2u))]=
				original[static_cast<std::size_t>(i+baseline.nx*j)];
		return true;
	}
	result.assign(static_cast<std::size_t>(derived.nx*derived.ny),0.0);
	std::vector<std::size_t> mask;
	const double cx=0.5*derived.extentXM, cy=0.5*derived.extentYM;
	const double diameter=authored.sourceKind=="patch" ? 2.0*std::sqrt(
		authored.patchXM*authored.patchZM/3.141592653589793238462643383279502884) :
		authored.poolDiameterM;
	const double r2=0.25*diameter*diameter;
	double mean=0.0;
	for(std::uint64_t j=0;j<derived.ny;++j) for(std::uint64_t i=0;i<derived.nx;++i) {
		const double x=(static_cast<double>(i)+0.5)*derived.cellWidthM;
		const double y=(static_cast<double>(j)+0.5)*derived.cellWidthM;
		if((x-cx)*(x-cx)+(y-cy)*(y-cy)<=r2) {
			const std::uint64_t linear=i+derived.nx*j;
			const std::uint64_t bits=SplitMix64(authored.seed^linear);
			const double unit=static_cast<double>(bits>>11)*0x1.0p-53;
			result[static_cast<std::size_t>(linear)]=2.0*unit-1.0;
			mean+=result[static_cast<std::size_t>(linear)]; mask.push_back(static_cast<std::size_t>(linear));
		}
	}
	if(mask.empty()) return Fail(error,"fire case source mask contains no cell centres");
	mean/=static_cast<double>(mask.size());
	// The centre-selected mask generally does not have the exact authored
	// geometric area.  Normalize the multiplicative factors to that area so
	// sum(m''_nominal * factor * dx^2) is the authored total fuel flow.
	const double targetSum=derived.sourceAreaM2/
		(derived.cellWidthM*derived.cellWidthM);
	const double base=targetSum/static_cast<double>(mask.size());
	for(const std::size_t index:mask)
		result[index]=base*(1.0+0.01*(result[index]-mean));
	for(unsigned int correction=0;correction<64u;++correction) {
		double sum=0.0;
		for(const std::size_t index:mask) sum+=result[index];
		const double residual=targetSum-sum;
		if(residual==0.0) break;
		result[mask.back()]=std::nextafter(result[mask.back()],residual>0.0 ?
			std::numeric_limits<double>::infinity():-
			std::numeric_limits<double>::infinity());
	}
	RISECBOR64::Bytes bytes(mask.size()*sizeof(double));
	for(std::size_t n=0;n<mask.size();++n)
		std::memcpy(bytes.data()+n*sizeof(double),&result[mask[n]],sizeof(double));
	return true;
}

bool RISE::FireCase::BuildPilotMask(const AuthoredV1& authored,
	const DerivedV1& derived,std::vector<std::uint8_t>& result,std::string& error)
{
	if(!derived.nx || !derived.ny || !derived.nz || !FinitePositive(derived.cellWidthM))
		return Fail(error,"fire case pilot mask has an invalid grid");
	if(!authored.domainStudy.empty()) {
		DerivedV1 baseline;
		if(!LateralStudyBaseline(authored,derived,baseline,error)) return false;
		AuthoredV1 canonical=authored; canonical.domainStudy.clear();
		std::vector<std::uint8_t> original;
		if(!BuildPilotMask(canonical,baseline,original,error)) return false;
		result.assign(static_cast<std::size_t>(derived.nx*derived.ny*derived.nz),0u);
		for(std::uint64_t j=0;j<baseline.ny;++j) for(std::uint64_t i=0;i<baseline.nx;++i)
			result[static_cast<std::size_t>(i+baseline.nx/2u+derived.nx*(j+baseline.ny/2u))]=
				original[static_cast<std::size_t>(i+baseline.nx*j)];
		return true;
	}
	const double diameter=authored.sourceKind=="patch" ? 2.0*std::sqrt(
		authored.patchXM*authored.patchZM/3.141592653589793238462643383279502884) :
		authored.poolDiameterM;
	if(!FinitePositive(diameter)) return Fail(error,"fire case pilot mask has an invalid source");
	result.assign(static_cast<std::size_t>(derived.nx*derived.ny*derived.nz),0u);
	const double cx=0.5*derived.extentXM,cy=0.5*derived.extentYM;
	const double inner=0.5*diameter,outer=inner+2.0*derived.cellWidthM;
	const double inner2=inner*inner,outer2=outer*outer;
	std::size_t active=0;
	for(std::uint64_t j=0;j<derived.ny;++j) for(std::uint64_t i=0;i<derived.nx;++i) {
		const double x=(static_cast<double>(i)+0.5)*derived.cellWidthM;
		const double y=(static_cast<double>(j)+0.5)*derived.cellWidthM;
		const double radius2=(x-cx)*(x-cx)+(y-cy)*(y-cy);
		if(radius2>=inner2 && radius2<=outer2) {
			result[static_cast<std::size_t>(i+derived.nx*j)]=1u;
			++active;
		}
	}
	return active>0 || Fail(error,"fire case pilot annulus contains no cell centres");
}

// ==================================================================
// Inert-plume diagnostics, pilot temperature ramp, and CFL timestep
// ==================================================================
void RISE::FireCase::AcceptedTemperatureBracket(const FireSimulationMethaneRecord& fuel,
	const double maximumAcceptedTemperatureK,double& minimumK,double& maximumK)
{
	minimumK=fuel.TemperatureMinK();
	maximumK=fuel.SchemaVersion()==2u ? fuel.TemperatureMaxK() : maximumAcceptedTemperatureK;
}

double RISE::FireCase::ScheduleFlowThroughTimeS(const DerivedV1& derived)
{
	return derived.matchedScheduleFlowThroughTimeS==0.0 ?
		derived.flowThroughTimeS : derived.matchedScheduleFlowThroughTimeS;
}

RISE_FIRECASE_NOINLINE bool RISE::FireCase::InertPlumeSelected(const FireRunConfig& config)
{
	return config.Is(FireRunSetting::InertPlume,"1");
}

RISE_FIRECASE_NOINLINE double RISE::FireCase::InertPlumeFraction(const std::size_t layer)
{
	static const double fraction[InertPlumeLayers]={0.29275044241386805,0.15094146662912586,
		0.0844006732609355,0.058700586497278794,0.047024621256962995,0.04097938478458258,
		0.037912394570761614,0.03457648340326168,0.03269258574328498,0.031004103721329994,
		0.028354134582725933,0.0258953556234965,0.023199473576261072,0.020136765603255866,
		0.01742165804261253,0.014731486683972306,0.012373778719905509,0.010212516183986328,
		0.008288275384240696,0.006747521046522308,0.0054842188408049655,0.004386704977817099,
		0.0035405184893804007,0.002847464312458545,0.002234006857513744,0.001753092494177177,
		0.0014102862994772088};
	return layer<static_cast<std::size_t>(InertPlumeLayers)?fraction[layer]:0.0;
}

RISE_FIRECASE_NOINLINE double RISE::FireCase::InertPlumeLayerFraction(const std::size_t layer,
	const double cellWidthM,const double tier8CellWidthM)
{
	if(cellWidthM==tier8CellWidthM)return InertPlumeFraction(layer);
	if(!(cellWidthM>0.0)||!(tier8CellWidthM>0.0))return 0.0;
	const double low=static_cast<double>(layer)*cellWidthM,high=low+cellWidthM;
	double sum=0.0;
	for(std::size_t source=0u;source<static_cast<std::size_t>(InertPlumeLayers);++source){
		const double a=std::max(low,static_cast<double>(source)*tier8CellWidthM);
		const double b=std::min(high,static_cast<double>(source+1u)*tier8CellWidthM);
		if(b>a)sum+=InertPlumeFraction(source)*(b-a)/tier8CellWidthM;
	}
	return sum;
}

namespace
{
	// The historical pilot arithmetic, kept out of line so the r271 inert check below cannot perturb its fast-math code.
	RISE_FIRECASE_NOINLINE bool EvaluatePilotSetpointTemperatureKV1(const RISE::FireCase::DerivedV1& derived,
	const bool maskCell,const double beginningTimeS,const double endTimeS,
	double& result,std::string& error)
{
	using namespace RISE::FireCase;
	result=0.0;
	if(!FinitePositive(derived.pilotSetpointTemperatureK) ||
		!FinitePositive(derived.pilotExpansionVolumeRatioCap) ||
		derived.pilotExpansionVolumeRatioCap!=17.0/16.0 ||
		!FinitePositive(derived.pilotDurationMultiplier) ||
		!FinitePositive(derived.pilotAmbientTemperatureK) ||
		!FinitePositive(derived.pilotRampExponentPerFlowThrough) ||
		!FinitePositive(ScheduleFlowThroughTimeS(derived)) ||
		!std::isfinite(beginningTimeS) || beginningTimeS<0.0 ||
		!std::isfinite(endTimeS) || endTimeS<beginningTimeS)
		return Fail(error,"fire case pilot evaluation has invalid inputs");
	const double pilotEndS=derived.pilotDurationMultiplier*ScheduleFlowThroughTimeS(derived);
	if(!std::isfinite(pilotEndS)) return Fail(error,"fire case pilot duration is invalid");
	if(maskCell && beginningTimeS<pilotEndS && endTimeS>beginningTimeS) {
		const double commandTimeS=std::min(endTimeS,pilotEndS);
		const double exponent=std::min(1.0,derived.pilotRampExponentPerFlowThrough*
			commandTimeS/ScheduleFlowThroughTimeS(derived));
		result=derived.pilotAmbientTemperatureK*std::pow(
			derived.pilotSetpointTemperatureK/derived.pilotAmbientTemperatureK,exponent);
	}
	return true;
}
}

RISE_FIRECASE_NOINLINE double RISE::FireCase::InertPlumeSeedAmplitude(const FireRunConfig& config)
{
	const char* value=config.Get(FireRunSetting::InertSeed);if(!value)return 0.0;
	char* end=nullptr;const double parsed=std::strtod(value,&end);
	return end!=value&&*end==0&&std::isfinite(parsed)&&parsed>0.0&&parsed<1.0?parsed:-1.0;
}

bool RISE::FireCase::EvaluatePilotSetpointTemperatureK(const DerivedV1& derived,
	const bool maskCell,const double beginningTimeS,const double endTimeS,
	double& result,std::string& error,const bool inertPlume)
{
	// The r271 inert plume has no pilot.
	if(inertPlume){result=0.0;return true;}
	return EvaluatePilotSetpointTemperatureKV1(derived,maskCell,beginningTimeS,endTimeS,result,error);
}

double RISE::FireCase::PilotCommandMaximumStepS(const DerivedV1& derived)
{
	if(!FinitePositive(derived.pilotSetpointTemperatureK)||
		!FinitePositive(derived.pilotAmbientTemperatureK)||
		derived.pilotSetpointTemperatureK<=derived.pilotAmbientTemperatureK||
		!FinitePositive(derived.pilotExpansionVolumeRatioCap)||
		derived.pilotExpansionVolumeRatioCap<=1.0||
		!FinitePositive(derived.pilotRampExponentPerFlowThrough)||
		!FinitePositive(ScheduleFlowThroughTimeS(derived)))return 0.0;
	return ScheduleFlowThroughTimeS(derived)*std::log(derived.pilotExpansionVolumeRatioCap)/
		(derived.pilotRampExponentPerFlowThrough*std::log(
			derived.pilotSetpointTemperatureK/derived.pilotAmbientTemperatureK));
}

float RISE::FireCase::ProductionScalarVremanOverride(const FireRunConfig& config)
{
	const char* text=config.Get(FireRunSetting::ScalarVremanCv);
	if(!text||!*text)return -1.0f;
	char* end=nullptr;
	const float value=std::strtof(text,&end);
	return *end=='\0'&&std::isfinite(value)&&value>=0.0f?value:-1.0f;
}

// r271 diagnostic opt-in (RISE_FIRE_ADVECTIVE_CFL=<c>, 0 < c <= 1) replaces the advective CFL
// number 0.5; unset or invalid keeps 0.5.
double RISE::FireCase::AdvectiveCFL(const FireRunConfig& config)
{
	const char* option=config.Get(FireRunSetting::AdvectiveCFL);
	if(!option)return 0.5;char* end=nullptr;const double value=std::strtod(option,&end);
	return end!=option&&*end=='\0'&&std::isfinite(value)&&value>0.0&&value<=1.0?value:0.5;
}

// Minimum of advective CFL (0.5 default), buoyant gravity-wave, diffusive
// (dx^2 / 8D), and 1.1x growth-rate caps; returns 0 on invalid/unconstrained inputs.
double RISE::FireCase::SelectTimeStepS(const double dx,const double speed,
	const double reducedGravity,const double diffusivity,const double previous,
	const double advectiveCFL)
{
	if(!FinitePositive(dx)||!std::isfinite(speed)||speed<0.0||
		!std::isfinite(reducedGravity)||reducedGravity<0.0||
		!std::isfinite(diffusivity)||diffusivity<0.0||
		!std::isfinite(previous)||previous<0.0)return 0.0;
	double selected=std::numeric_limits<double>::infinity();
	if(speed>0.0)selected=std::min(selected,advectiveCFL*dx/speed);
	if(reducedGravity>0.0)selected=std::min(selected,
		0.5*std::sqrt(2.0*dx/reducedGravity));
	if(diffusivity>0.0)selected=std::min(selected,dx*dx/(8.0*diffusivity));
	if(previous>0.0)selected=std::min(selected,1.1*previous);
	return selected>0.0&&!std::isnan(selected)?selected:0.0;
}

// ==================================================================
// Canonical fire-case-v1 builder and envelope validators
// ==================================================================
// Validates authored inputs (including envelope knot spacing >= one puffing
// period sqrt(D)/1.5 and dx <= D/4), computes Heskestad L_f, D*, grid dims,
// discard/pre-roll window, and emits canonical CBOR64 payload + envelope.
bool RISE::FireCase::BuildMethaneV1(const AuthoredV1& a,
	const FireSimulationMethaneRecord& fuel,const std::vector<std::string>& recordIds,
	RecordV1& output,std::string& error)
{
	output=RecordV1();
	if(!FuelIsV1(fuel))
		return Fail(error,"fire case v1 requires a V1 (schema 1) fuel record, not a Phase 3 V2 record");
	if(!fuel.IsValid() || a.fuelRecordId!=fuel.RecordId() || !FinitePositive(a.durationS) ||
		!FinitePositive(a.outputFramesPerS))
		return Fail(error,"fire case authored fields are invalid");
	std::vector<EnvelopeKnot> envelope=a.envelope;
	if(envelope.empty()) envelope.push_back({0.0,1.0});
	double diameter=0.0,sourceArea=0.0;
	if(a.sourceKind=="pool" && FinitePositive(a.poolDiameterM)) {
		diameter=a.poolDiameterM;
		sourceArea=0.25*3.141592653589793238462643383279502884*diameter*diameter;
	} else if(a.sourceKind=="patch" && FinitePositive(a.patchXM) && FinitePositive(a.patchZM)) {
		sourceArea=a.patchXM*a.patchZM;
		diameter=2.0*std::sqrt(sourceArea/3.141592653589793238462643383279502884);
	} else return Fail(error,"fire case source is invalid");
	double nominalHeatReleaseKW=0.0,nominalFuelFlux=0.0;
	if(a.intensityKind=="hrr" && FinitePositive(a.heatReleaseRateKW)) {
		nominalHeatReleaseKW=a.heatReleaseRateKW;
		nominalFuelFlux=1000.0*nominalHeatReleaseKW/(sourceArea*fuel.LowerHeatingValueJPerKG());
	} else if(a.intensityKind=="mass_flux" && FinitePositive(a.fuelMassFluxKGPerM2S)) {
		nominalFuelFlux=a.fuelMassFluxKGPerM2S;
		nominalHeatReleaseKW=sourceArea*nominalFuelFlux*fuel.LowerHeatingValueJPerKG()/1000.0;
	} else return Fail(error,"fire case intensity is invalid");
	double tierValue=0.0;
	if(a.quality=="draft") tierValue=4; else if(a.quality=="standard") tierValue=10;
	else if(a.quality=="high") tierValue=16;
	else if(a.quality=="dstar" && a.numericDStarTier>=4.0 && a.numericDStarTier<=16.0 &&
		std::isfinite(a.numericDStarTier)) tierValue=a.numericDStarTier;
	else return Fail(error,"fire case quality is unknown or candle DNS is outside the LES capstone");
	double peak=0.0, previous=-1.0;
	for(const EnvelopeKnot& knot:envelope) {
		if(!std::isfinite(knot.timeS)||!std::isfinite(knot.value)||knot.timeS<0.0||
			knot.value<0.0||knot.value>1.0||knot.timeS<=previous)
			return Fail(error,"fire case envelope is not strictly ordered in [0,1]");
		peak=std::max(peak,knot.value); previous=knot.timeS;
	}
	if(envelope.front().timeS!=0.0 || envelope.back().timeS>a.durationS || peak<=0.0)
		return Fail(error,"fire case envelope does not cover a valid output interval");
	const double puffPeriod=std::sqrt(diameter)/1.5;
	for(std::size_t i=1;i<envelope.size();++i)
		if(envelope[i].timeS-envelope[i-1].timeS<puffPeriod)
			return Fail(error,"fire case envelope knots are closer than one puffing period");

	DerivedV1 d; d.resolutionTier=tierValue; d.peakEnvelope=peak;
	d.maximumAcceptedTemperatureK=2300.0;
	d.limiterAcceptanceModelVersion="two_class_face_infimum_v1";
	d.reactionEnergyHeadroomModelVersion="canonical_emitted_temperature_lower_bracket_v2";
	d.pilotModelVersion="continuous_command_ramp_manifold_exact_acceptance_v6";
	d.pilotMaskRule="first_layer_center_annulus_D_over_2_to_D_over_2_plus_2dx";
	d.pilotSetpointTemperatureK=900.0;
	d.pilotExpansionVolumeRatioCap=17.0/16.0;
	d.pilotDurationMultiplier=1.0;
	d.pilotAmbientTemperatureK=fuel.ReferenceTemperatureK();
	d.pilotRampExponentPerFlowThrough=10.0;
	DeriveAcceptedTemperatureBracket(fuel,d);
	if(!(d.pilotSetpointTemperatureK<d.maximumAcceptedTemperatureK))
		return Fail(error,"fire case pilot setpoint is not below its physical temperature ceiling");
	d.sourceAreaM2=sourceArea;
	d.referenceHeatReleaseRateW=1000.0*nominalHeatReleaseKW*peak;
	d.nominalFuelFluxKGPerM2S=nominalFuelFlux;
	d.effectiveRadiativeFraction=a.hasRadiativeFractionOverride ?
		a.radiativeFractionOverride:fuel.DefaultRadiativeFraction();
	if(!(d.effectiveRadiativeFraction>=0.0 && d.effectiveRadiativeFraction<=1.0) ||
		!std::isfinite(d.effectiveRadiativeFraction)) return Fail(error,"fire case chi_r is invalid");
	const double ambientT=fuel.ReferenceTemperatureK();
	d.ambientCpJPerKGK=0.0;
	for(std::size_t i=0;i<fuel.SpeciesOrder().size();++i) {
		double cp=0.0; if(!fuel.CpJPerKGK(fuel.SpeciesOrder()[i].c_str(),ambientT,cp,&error)) return false;
		d.ambientCpJPerKGK+=fuel.AmbientMassFractions()[i]*cp;
	}
	double invW=0.0;
	for(std::size_t i=0;i<fuel.SpeciesOrder().size();++i) {
		const FireThermochemistrySpecies* species=fuel.FindSpecies(fuel.SpeciesOrder()[i].c_str());
		if(species && fuel.SpeciesOrder()[i]!="C(gr)")
			invW+=fuel.AmbientMassFractions()[i]/species->molecularWeightKGPerKMol;
	}
	d.ambientDensityKGPerM3=fuel.ThermodynamicPressurePa()/(8314.46261815324*ambientT*invW);
	d.flameHeightM=0.235*std::pow(nominalHeatReleaseKW*peak,0.4)-1.02*diameter;
	d.effectiveFlameHeightM=std::max(d.flameHeightM,diameter);
	d.characteristicDiameterM=std::pow(d.referenceHeatReleaseRateW/
		(d.ambientDensityKGPerM3*d.ambientCpJPerKGK*ambientT*std::sqrt(9.80665)),0.4);
	d.cellWidthM=d.characteristicDiameterM/tierValue;
	if(d.cellWidthM>0.25*diameter) {
		const std::uint64_t smallestTier=static_cast<std::uint64_t>(
			std::ceil(4.0*d.characteristicDiameterM/diameter));
		std::ostringstream message;
		message << "fire case cell width exceeds D/4; smallest admissible dstar tier is "
			<< smallestTier;
		return Fail(error,message.str().c_str());
	}
	const double sourceX=a.sourceKind=="patch"?a.patchXM:diameter;
	const double sourceY=a.sourceKind=="patch"?a.patchZM:diameter;
	const double requiredX=sourceX+6.0*diameter;
	const double requiredY=sourceY+6.0*diameter;
	const double requiredZ=(a.plumeLaw?5.0:2.0)*d.effectiveFlameHeightM;
	d.nx=CeilCells(requiredX,d.cellWidthM); d.ny=CeilCells(requiredY,d.cellWidthM);
	d.nz=CeilCells(requiredZ,d.cellWidthM);
	if(!a.domainStudy.empty()) {
		if((a.domainStudy!="r244-lateral-double-v1"&&
			a.domainStudy!="r246-lateral-double-top-double-v1")||a.sourceKind!="pool"||
			a.poolDiameterM!=0.30||a.intensityKind!="hrr"||a.heatReleaseRateKW!=33.0||
			a.quality!="dstar"||a.numericDStarTier!=6.0||!a.plumeLaw||
			envelope.size()!=1u||envelope.front().value!=1.0||a.seed!=1234u||
			a.hasRadiativeFractionOverride||d.nx%2u||d.ny%2u)
			return Fail(error,"r244 domain study is confined to the unchanged steady tier-6 capstone");
		if(a.domainStudy=="r246-lateral-double-top-double-v1") {
			d.matchedScheduleFlowThroughTimeS=(d.nz*d.cellWidthM)/
				std::sqrt(9.80665*d.characteristicDiameterM);
			d.nz*=2u;
		}
		d.nx*=2u; d.ny*=2u;
		d.pilotMaskRule="r244_integer_translation_of_canonical_first_layer_annulus";
	}
	d.extentXM=d.nx*d.cellWidthM; d.extentYM=d.ny*d.cellWidthM; d.extentZM=d.nz*d.cellWidthM;
	d.flowThroughTimeS=d.extentZM/std::sqrt(9.80665*d.characteristicDiameterM);
	const bool constant=std::all_of(envelope.begin(),envelope.end(),
		[peak](const EnvelopeKnot& k){return k.value==peak;});
	if(constant) { d.windowKind="discard"; d.preRollOrDiscardS=5.0*ScheduleFlowThroughTimeS(d); }
	else if(envelope.front().value>0.0) { d.windowKind="pre_roll"; d.preRollOrDiscardS=5.0*ScheduleFlowThroughTimeS(d); }
	else { d.windowKind="none"; d.preRollOrDiscardS=0.0; }
	std::vector<double> pattern;
	if(!BuildSourcePattern(a,d,pattern,error)) return false;
	std::vector<std::uint8_t> pilotMask;
	if(!BuildPilotMask(a,d,pilotMask,error)) return false;
	Value::Values activePattern;
	for(const double value:pattern) if(value!=0.0) activePattern.push_back(Value::Float(value));
	RISECBOR64::Bytes patternBytes;
	if(!RISECBOR64::Encode(Value::ArrayValue(activePattern),patternBytes,&error)) return false;
	d.perturbationDigest=RISECBOR64::SHA256Hex(patternBytes);
	if(a.hasFloorEmissivity&&!DeriveFloorRadiationV1(a,d,error)) return false;
	if(a.hasPilotDurationMultiplier&&!DeriveSustainedPilotV1(a,d,error)) return false;
	if(a.hasSootClosure&&!DeriveSootClosureV1(a,d,error)) return false;
	if(a.hasCondensableYield&&!DeriveCondensableOrganicsV1(a,fuel,d,error)) return false;
	if(a.hasEnclosureSkirtM&&!DeriveEnclosureSkirtV1(a,d,error)) return false;
	if(a.hasAmbientTemperatureK&&!DeriveAmbientTemperatureV1(a,d,error)) return false;

	Value::Values knots; for(const EnvelopeKnot& k:envelope) knots.push_back(Value::MapValue({
		{"time_s",Value::Float(k.timeS)},{"value",Value::Float(k.value)}}));
	std::vector<std::string> sortedRecordIds=recordIds;
	sortedRecordIds.push_back(fuel.RecordId());
	std::sort(sortedRecordIds.begin(),sortedRecordIds.end());
	sortedRecordIds.erase(std::unique(sortedRecordIds.begin(),sortedRecordIds.end()),
		sortedRecordIds.end());
	Value::Values refs;
	for(const std::string& id:sortedRecordIds) {
		if(!IsDigest(id)) return Fail(error,"fire case referenced record ID is not SHA-256");
		refs.push_back(Value::String(id));
	}
	const Value source=Value::MapValue({
		{"diameter_m",a.sourceKind=="pool"?Value::Float(a.poolDiameterM):Value()},
		{"kind",Value::String(a.sourceKind)},
		{"x_m",a.sourceKind=="patch"?Value::Float(a.patchXM):Value()},
		{"z_m",a.sourceKind=="patch"?Value::Float(a.patchZM):Value()}});
	const Value intensity=Value::MapValue({
		{"kind",Value::String(a.intensityKind)},
		{"value",Value::Float(a.intensityKind=="mass_flux"?a.fuelMassFluxKGPerM2S:
			a.heatReleaseRateKW)}});
	const Value quality=Value::MapValue({
		{"dstar_tier",a.quality=="dstar"?Value::Float(a.numericDStarTier):Value()},
		{"kind",Value::String(a.quality)}});
	Value::Members authoredMembers={
		{"chi_r",a.hasRadiativeFractionOverride?Value::Float(a.radiativeFractionOverride):Value()},
		{"duration_s",Value::Float(a.durationS)}, {"envelope",Value::ArrayValue(knots)},
		{"fuel_record_id",Value::String(a.fuelRecordId)}, {"intensity",intensity},
		{"output_frames_per_s",Value::Float(a.outputFramesPerS)}, {"plume_law",Value::Bool(a.plumeLaw)},
		{"quality",quality}, {"seed",Value::Unsigned(a.seed)}, {"source",source} };
	if(!a.domainStudy.empty()) authoredMembers.push_back({"domain_study",Value::String(a.domainStudy)});
	if(a.hasFloorEmissivity) AppendFloorAuthoredV1(a,authoredMembers);
	if(a.hasPilotDurationMultiplier) AppendSustainedPilotAuthoredV1(a,authoredMembers);
	if(a.hasSootClosure) AppendSootClosureAuthoredV1(a,authoredMembers);
	if(a.hasCondensableYield) AppendCondensableOrganicsAuthoredV1(a,authoredMembers);
	if(a.hasEnclosureSkirtM) AppendEnclosureSkirtAuthoredV1(a,authoredMembers);
	if(a.hasAmbientTemperatureK) AppendAmbientTemperatureAuthoredV1(a,authoredMembers);
	const Value authored=Value::MapValue(authoredMembers);
	Value::Members derivedMembers={
		{"ambient_cp_J_per_kg_K",Value::Float(d.ambientCpJPerKGK)},
		{"ambient_density_kg_per_m3",Value::Float(d.ambientDensityKGPerM3)},
		{"cell_width_m",Value::Float(d.cellWidthM)}, {"chi_r_effective",Value::Float(d.effectiveRadiativeFraction)},
		{"d_star_m",Value::Float(d.characteristicDiameterM)},
		{"domain_cells",Value::ArrayValue({Value::Unsigned(d.nx),Value::Unsigned(d.ny),Value::Unsigned(d.nz)})},
		{"domain_extent_m",FloatArray({d.extentXM,d.extentYM,d.extentZM})},
		{"flame_height_effective_m",Value::Float(d.effectiveFlameHeightM)},
		{"flame_height_heskestad_m",Value::Float(d.flameHeightM)},
		{"flow_through_time_s",Value::Float(d.flowThroughTimeS)},
		{"fuel_mass_flux_kg_per_m2_s",Value::Float(d.nominalFuelFluxKGPerM2S)},
		{"maximum_accepted_temperature_K",Value::Float(d.maximumAcceptedTemperatureK)},
		{"pre_roll_or_discard_s",Value::Float(d.preRollOrDiscardS)},
		{"pilot",Value::MapValue({
			{"ambient_temperature_K",Value::Float(d.pilotAmbientTemperatureK)},
			{"command_exponent_per_t_ft",Value::Float(d.pilotRampExponentPerFlowThrough)},
			{"duration_multiplier_t_ft",Value::Float(d.pilotDurationMultiplier)},
			{"mask_rule",Value::String(d.pilotMaskRule)},
			{"maximum_eos_volume_ratio_per_step",Value::Float(
				d.pilotExpansionVolumeRatioCap)},
			{"model_version",Value::String(d.pilotModelVersion)},
			{"setpoint_temperature_K",Value::Float(d.pilotSetpointTemperatureK)}})},
		{"qdot_ref_W",Value::Float(d.referenceHeatReleaseRateW)},
		{"resolution_tier",Value::Float(d.resolutionTier)}, {"source_area_m2",Value::Float(d.sourceAreaM2)},
		{"source_pattern_sha256",Value::String(d.perturbationDigest)},
		{"timestep_policy",Value::MapValue({{"advective_cfl",Value::Float(0.5)},
			{"buoyant_coefficient",Value::Float(0.5)},{"diffusive_denominator",Value::Float(8.0)},
			{"growth_limit",Value::Float(1.1)},
			{"limiter_acceptance",Value::String(d.limiterAcceptanceModelVersion)},
			{"reaction_energy_headroom",Value::String(
				d.reactionEnergyHeadroomModelVersion)}})},
		{"window_kind",Value::String(d.windowKind)} };
	if(a.domainStudy=="r246-lateral-double-top-double-v1")
		derivedMembers.push_back({"experimental_matched_schedule",Value::MapValue({
			{"policy",Value::String("r246_original_80_layer_schedule_v1")},
			{"reference_domain_cells",Value::ArrayValue({Value::Unsigned(d.nx),
				Value::Unsigned(d.ny),Value::Unsigned(d.nz/2u)})},
			{"reference_flow_through_time_s",Value::Float(d.matchedScheduleFlowThroughTimeS)}
		})});
	if(a.hasFloorEmissivity) AppendFloorDerivedV1(d,derivedMembers);
	if(a.hasPilotDurationMultiplier) AppendSustainedPilotDerivedV1(derivedMembers);
	if(a.hasSootClosure) AppendSootClosureDerivedV1(a,d,derivedMembers);
	if(a.hasCondensableYield) AppendCondensableOrganicsDerivedV1(d,derivedMembers);
	if(a.hasEnclosureSkirtM) AppendEnclosureSkirtDerivedV1(d,derivedMembers);
	const Value derived=Value::MapValue(derivedMembers);
	const Value payload=Value::MapValue({{"authored",authored},{"derived",derived},
		{"record_kind",Value::String("fire-case-v1")},{"referenced_record_ids",Value::ArrayValue(refs)},
		{"schema_version",Value::Unsigned(1)}});
	if(!RISECBOR64::Encode(payload,output.payloadBytes,&error)) return false;
	output.caseRecordId=RISECBOR64::SHA256Hex(output.payloadBytes);
	if(!RISECBOR64::Encode(Value::MapValue({{"case_record_id",Value::String(output.caseRecordId)},
		{"payload",payload}}),output.envelopeBytes,&error)) return false;
	output.authored=a; output.authored.envelope=envelope; output.derived=d;
	output.referencedRecordIds=sortedRecordIds; return true;
}

bool RISE::FireCase::ValidateEnvelopeV1(const RISECBOR64::Bytes& bytes,
	RecordV1& output,std::string& error)
{
	output=RecordV1(); Value envelope;
	if(!RISECBOR64::DecodeCanonical(bytes,envelope,&error) ||
		!ExactKeys(envelope,{"case_record_id","payload"})) return Fail(error,"fire case envelope is not exact v1");
	const Value* payload=envelope.Find("payload"); const Value* id=envelope.Find("case_record_id");
	if(!payload || !id || id->GetType()!=Value::Text || payload->Find("case_record_id") ||
		!ExactKeys(*payload,{"authored","derived","record_kind","referenced_record_ids","schema_version"}) ||
		!payload->Find("record_kind") || payload->Find("record_kind")->GetText()!="fire-case-v1")
		return Fail(error,"fire case payload is outside schema v1");
	if(!RISECBOR64::Encode(*payload,output.payloadBytes,&error) ||
		RISECBOR64::SHA256Hex(output.payloadBytes)!=id->GetText()) return Fail(error,"fire case identity mismatch");
	if(const Value* authored=payload->Find("authored"))
		if(const Value* fuelId=authored->Find("fuel_record_id"); fuelId && fuelId->GetType()==Value::Text)
			output.authored.fuelRecordId=fuelId->GetText();
	output.envelopeBytes=bytes; output.caseRecordId=id->GetText(); return true;
}

// Parses authored fields and referenced record IDs, re-derives the full record
// via BuildMethaneV1, and requires byte-identical canonical envelope reproduction.
bool RISE::FireCase::ValidateMethaneEnvelopeV1(const RISECBOR64::Bytes& bytes,
	const FireSimulationMethaneRecord& fuel,RecordV1& output,std::string& error)
{
	if(!FuelIsV1(fuel))
		return Fail(error,"fire case v1 requires a V1 (schema 1) fuel record, not a Phase 3 V2 record");
	RecordV1 structural;
	if(!ValidateEnvelopeV1(bytes,structural,error)) return false;
	Value envelope;
	if(!RISECBOR64::DecodeCanonical(bytes,envelope,&error)) return false;
	const Value* payload=envelope.Find("payload");
	const Value* authored=payload?payload->Find("authored"):nullptr;
	const Value* refs=payload?payload->Find("referenced_record_ids"):nullptr;
	std::vector<std::string> authoredKeys={"chi_r","duration_s","envelope","fuel_record_id",
		"intensity","output_frames_per_s","plume_law","quality","seed","source"};
	if(authored&&authored->Find("domain_study")) authoredKeys.push_back("domain_study");
	if(authored&&authored->Find("floor_emissivity")) authoredKeys.push_back("floor_emissivity");
	if(authored&&authored->Find("pilot_duration_multiplier_t_ft"))
		authoredKeys.push_back("pilot_duration_multiplier_t_ft");
	if(authored&&authored->Find("soot_closure")) authoredKeys.push_back("soot_closure");
	if(authored&&authored->Find("condensable_organics")) authoredKeys.push_back("condensable_organics");
	if(authored&&authored->Find("enclosure_skirt")) authoredKeys.push_back("enclosure_skirt");
	if(authored&&authored->Find("ambient_temperature_K")) authoredKeys.push_back("ambient_temperature_K");
	if(!authored || !ExactKeys(*authored,authoredKeys) ||
		!refs || refs->GetType()!=Value::Array) return Fail(error,
		"fire case methane authored schema is not exact v1");
	AuthoredV1 parsed;
	if(const Value* study=authored->Find("domain_study")) {
		if(study->GetType()!=Value::Text||(study->GetText()!="r244-lateral-double-v1"&&
			study->GetText()!="r246-lateral-double-top-double-v1"))
			return Fail(error,"fire case domain study is unknown");
		parsed.domainStudy=study->GetText();
	}
	const Value* fuelId=authored->Find("fuel_record_id");
	const Value* quality=authored->Find("quality");
	const Value* seed=authored->Find("seed");
	const Value* plume=authored->Find("plume_law");
	const Value* source=authored->Find("source");
	const Value* intensity=authored->Find("intensity");
	if(!fuelId || fuelId->GetType()!=Value::Text || !quality ||
		!ExactKeys(*quality,{"dstar_tier","kind"}) || !quality->Find("kind") ||
		quality->Find("kind")->GetType()!=Value::Text || !intensity ||
		!ExactKeys(*intensity,{"kind","value"}) || !intensity->Find("kind") ||
		intensity->Find("kind")->GetType()!=Value::Text ||
		!seed || seed->GetType()!=Value::UnsignedInteger || !plume || plume->GetType()!=Value::Boolean ||
		!source || !ExactKeys(*source,{"diameter_m","kind","x_m","z_m"}) || !source->Find("kind") ||
		source->Find("kind")->GetType()!=Value::Text ||
		!ReadFloat(intensity->Find("value"),parsed.heatReleaseRateKW) ||
		!ReadFloat(authored->Find("duration_s"),parsed.durationS) ||
		!ReadFloat(authored->Find("output_frames_per_s"),parsed.outputFramesPerS)) return Fail(error,
		"fire case methane authored values are malformed");
	parsed.fuelRecordId=fuelId->GetText(); parsed.quality=quality->Find("kind")->GetText();
	parsed.sourceKind=source->Find("kind")->GetText();
	if(parsed.sourceKind=="pool") {
		if(!ReadFloat(source->Find("diameter_m"),parsed.poolDiameterM)) return Fail(error,
			"fire case methane pool source is malformed");
	} else if(parsed.sourceKind=="patch") {
		if(!ReadFloat(source->Find("x_m"),parsed.patchXM) ||
			!ReadFloat(source->Find("z_m"),parsed.patchZM)) return Fail(error,
			"fire case methane patch source is malformed");
	} else return Fail(error,"fire case methane source kind is unknown");
	parsed.intensityKind=intensity->Find("kind")->GetText();
	if(parsed.intensityKind=="mass_flux") {
		parsed.fuelMassFluxKGPerM2S=parsed.heatReleaseRateKW; parsed.heatReleaseRateKW=0.0;
	} else if(parsed.intensityKind!="hrr") return Fail(error,
		"fire case methane intensity kind is unknown");
	if(parsed.quality=="dstar") {
		if(!ReadFloat(quality->Find("dstar_tier"),parsed.numericDStarTier)) return Fail(error,
			"fire case methane numeric quality is malformed");
	}
	parsed.seed=seed->GetIntegerArgument(); parsed.plumeLaw=plume->GetBoolean();
	const Value* chi=authored->Find("chi_r");
	if(chi && chi->GetType()!=Value::Null) {
		if(!ReadFloat(chi,parsed.radiativeFractionOverride)) return Fail(error,
			"fire case methane chi_r is malformed");
		parsed.hasRadiativeFractionOverride=true;
	}
	if(const Value* floor=authored->Find("floor_emissivity")) {
		if(!ReadFloat(floor,parsed.floorEmissivity)) return Fail(error,
			"fire case methane floor emissivity is malformed");
		parsed.hasFloorEmissivity=true;
	}
	if(const Value* pilot=authored->Find("pilot_duration_multiplier_t_ft")) {
		if(!ReadFloat(pilot,parsed.pilotDurationMultiplier)) return Fail(error,
			"fire case methane pilot duration is malformed");
		parsed.hasPilotDurationMultiplier=true;
	}
	if(const Value* soot=authored->Find("soot_closure")) {
		if(!ParseSootClosureAuthoredV1(*soot,parsed,error)) return false;
	}
	if(const Value* cond=authored->Find("condensable_organics")) {
		if(!ParseCondensableOrganicsAuthoredV1(*cond,parsed,error)) return false;
	}
	if(const Value* enc=authored->Find("enclosure_skirt")) {
		if(!ParseEnclosureSkirtAuthoredV1(*enc,parsed,error)) return false;
	}
	if(const Value* ambient=authored->Find("ambient_temperature_K")) {
		if(!ParseAmbientTemperatureAuthoredV1(*ambient,parsed,error)) return false;
	}
	const Value* knots=authored->Find("envelope");
	if(!knots || knots->GetType()!=Value::Array) return Fail(error,
		"fire case methane envelope is malformed");
	for(const Value& knot:knots->GetArray()) {
		EnvelopeKnot parsedKnot;
		if(!ExactKeys(knot,{"time_s","value"}) || !ReadFloat(knot.Find("time_s"),parsedKnot.timeS) ||
			!ReadFloat(knot.Find("value"),parsedKnot.value)) return Fail(error,
			"fire case methane envelope knot is malformed");
		parsed.envelope.push_back(parsedKnot);
	}
	std::vector<std::string> recordIds;
	for(const Value& id:refs->GetArray()) {
		if(id.GetType()!=Value::Text) return Fail(error,"fire case referenced record ID is malformed");
		recordIds.push_back(id.GetText());
	}
	RecordV1 rebuilt;
	if(!BuildMethaneV1(parsed,fuel,recordIds,rebuilt,error)) return false;
	if(rebuilt.envelopeBytes!=bytes) return Fail(error,
		"fire case authored and derived bytes do not reproduce from the methane records");
	output=std::move(rebuilt); return true;
}
