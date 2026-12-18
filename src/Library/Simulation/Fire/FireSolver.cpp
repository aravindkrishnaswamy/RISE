//////////////////////////////////////////////////////////////////////
//
//  FireSolver.cpp - The production methane pool fire behind the generic
//  solver contract (simulation M2, track C).  See FireSolver.h.
//
//  Compiled without fast-math or FP contraction like the fire driver: the
//  frame-clock arithmetic below must round exactly as the driver's.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireSolver.h"
#include "../SimulationGrid.h"
#include "../SimulationPortAdapters.h"
#include "../Parcels/ParcelPorts.h"
#include "../../Utilities/FireProductionCompute.h"
#include "../../Utilities/FireSequence.h"
#include "../../Utilities/FireSimulationRecords.h"
#include "FireRun.h"
#include "FireParameterSchema.h"   // M5c: FireEstimateCapabilities
#include "FireCPUBackend.h"        // M8b
#include "FireStepRunner.h"        // Phase 0 slice 1c: the run's own state
#include "FireRunV2.h"             // Phase 3: the humid-ambient admission

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <mutex>
#include <sstream>
#include <system_error>
#if defined(_WIN32)
#include <process.h>
#else
#include <pthread.h>
#endif

namespace RISE { namespace Simulation {
namespace {
namespace fs = std::filesystem;
using V = RISECBOR64::Value;


bool Fail(std::string& error,const std::string& message)
{
	error=message;
	return false;
}

// ---------------------------------------------------------------- options
//
// Every run setting that changes results on the production path is a
// parameter (FireRunConfig.h; the settings keep their historical RISE_FIRE_*
// names).  The effective value of a text option is the exact setting text the
// library parses ("" = unset, the library default), so the run configuration
// built from it reproduces the historical behaviour byte for byte.  A JSON
// number is converted to its shortest round-trip decimal text.  The library
// never reads these settings from the process environment.

enum class Kind { Flag, Level, Text };
struct OptionSpec {
	const char* parameter;
	const char* environment;     // the run setting's documented name (FireRunConfig.h)
	Kind kind;
	unsigned maxLevel;           // Level: 0..maxLevel, 0 = unset
	const char* defaultText;     // Text: effective value when unset ("" = none)
	bool (*valid)(const std::string&);
};

bool ParseDouble(const std::string& text,double& value)
{
	if (text.empty()) return false;
	char* end=nullptr;
	value=std::strtod(text.c_str(),&end);
	return end && *end=='\0' && end!=text.c_str();
}
bool ParseFloat(const std::string& text,float& value)
{
	if (text.empty()) return false;
	char* end=nullptr;
	value=std::strtof(text.c_str(),&end);
	return end && *end=='\0' && end!=text.c_str();
}
bool PositiveCap(const std::string& t) { double x; return ParseDouble(t,x) && !std::isnan(x) && x>0.0; }
bool UnitInterval(const std::string& t) { double x; return ParseDouble(t,x) && std::isfinite(x) && x>0.0 && x<=1.0; }
bool OpenUnit(const std::string& t) { double x; return ParseDouble(t,x) && std::isfinite(x) && x>0.0 && x<1.0; }
bool SootYield(const std::string& t) { double x; return ParseDouble(t,x) && std::isfinite(x) && x>=0.0 && x<=0.5; }
bool SootRadiativeFractionCap(const std::string& t) { return t=="off" || UnitInterval(t); }
bool SootLspPrefactor(const std::string& t)
{
	if (t=="off") return true;
	double x;
	return ParseDouble(t,x) && std::isfinite(x) && x>0.0 && x<=1000.0;
}
bool SootLtbDiameterNM(const std::string& t) { double x; return ParseDouble(t,x) && std::isfinite(x) && x>=5.0 && x<=100.0; }
// The sustained pilot only lengthens the pilot (FireCase::SustainedPilotMaximumMultiplier).
bool PilotDuration(const std::string& t) { double x; return ParseDouble(t,x) && std::isfinite(x) && x>1.0 && x<=16.0; }
bool CondensableYield(const std::string& t)
{
	if (t=="off" || t=="0") return true;
	double x;
	return ParseDouble(t,x) && std::isfinite(x) && x>=0.0 && x<=0.10;
}
bool EnclosureSkirtM(const std::string& t)
{
	if (t=="off" || t=="0") return true;
	double x;
	return ParseDouble(t,x) && std::isfinite(x) && x>=0.0 && x<=1.5;
}
bool NonNegativeFloat(const std::string& t) { float x; return ParseFloat(t,x) && std::isfinite(x) && x>=0.0f; }
bool UnitFloat(const std::string& t) { float x; return ParseFloat(t,x) && std::isfinite(x) && x>0.0f && x<=1.0f; }
bool ZeroOrOne(const std::string& t) { return t=="0" || t=="1"; }
bool ScalarSlope(const std::string& t) { return t=="central" || t=="superbee"; }
bool WallSlope(const std::string& t) { return t=="linear"; }
std::string ShortestText(double x)
{
	if (std::isfinite(x) && x>=0.0 && x<1e15 && std::floor(x)==x)
		return std::to_string(static_cast<std::uint64_t>(x));
	char buffer[40];
	for (int precision=1;precision<=17;++precision) {
		std::snprintf(buffer,sizeof(buffer),"%.*g",precision,x);
		if (std::strtod(buffer,nullptr)==x) break;
	}
	return buffer;
}
bool IsSootClosureOption(const std::string& parameter)
{
	return parameter=="soot_lsp_prefactor" || parameter=="soot_ltb_mixing_cap" ||
		parameter=="soot_ltb_diameter_nm" || parameter=="soot_radiative_fraction_cap" ||
		parameter=="soot_self_absorption";
}
bool VremanZone(const std::string& t)
{
	// The two forms FireProductionForceMac.mm accepts, consumed completely.
	char side[8]={};
	unsigned layer=0, k0=0, k1=0;
	float scale=-1.0f;
	int used=0;
	if (std::sscanf(t.c_str(),"%7[a-z]:%u:%f%n",side,&layer,&scale,&used)==3 && used==static_cast<int>(t.size()))
		return (std::string(side)=="below" || std::string(side)=="above") && layer>0u &&
			std::isfinite(scale) && scale>=0.0f && scale<=4.0f;
	used=0; scale=-1.0f;
	if (std::sscanf(t.c_str(),"ramp:%u:%u:%f%n",&k0,&k1,&scale,&used)==3 && used==static_cast<int>(t.size()))
		return k1>k0 && std::isfinite(scale) && scale>=0.0f && scale<=4.0f;
	return false;
}

const std::vector<OptionSpec>& Options()
{
	static const std::vector<OptionSpec> options={
		{"source_step_cap_s","RISE_FIRE_SOURCE_STEP_CAP_S",Kind::Text,0,"",PositiveCap},
		{"floor_emissivity","RISE_FIRE_FLOOR_EMISSIVITY",Kind::Text,0,"",UnitInterval},
		{"inert_plume","RISE_FIRE_INERT_PLUME",Kind::Flag,0,"",nullptr},
		{"inert_seed","RISE_FIRE_INERT_SEED",Kind::Text,0,"",OpenUnit},
		{"advective_cfl","RISE_FIRE_ADVECTIVE_CFL",Kind::Text,0,"0.5",UnitInterval},
		{"fast_fixed_vcycles","RISE_FIRE_FAST_FIXED_VCYCLES",Kind::Flag,0,"",nullptr},
		{"fds_mixing_time","RISE_FIRE_FDS_MIXING_TIME",Kind::Flag,0,"",nullptr},
		{"methane_soot_yield","RISE_FIRE_METHANE_SOOT_YIELD",Kind::Text,0,"",SootYield},
		{"soot_radiative_fraction_cap","RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP",Kind::Text,0,"0.45",SootRadiativeFractionCap},
		{"soot_sheet_oxidation","RISE_FIRE_SOOT_SHEET_OXIDATION",Kind::Flag,0,"",nullptr},
		{"soot_self_absorption","RISE_FIRE_SOOT_SELF_ABSORPTION",Kind::Level,2,"2",nullptr},
		{"soot_lsp_prefactor","RISE_FIRE_SOOT_LSP_PREFACTOR",Kind::Text,0,"0.68",SootLspPrefactor},
		{"soot_ltb_mixing_cap","RISE_FIRE_SOOT_LTB_MIXING_CAP",Kind::Text,0,"1",ZeroOrOne},
		{"soot_ltb_diameter_nm","RISE_FIRE_SOOT_LTB_DIAMETER_NM",Kind::Text,0,"20",SootLtbDiameterNM},
		{"scalar_vreman_cv","RISE_FIRE_SCALAR_VREMAN_CV",Kind::Text,0,"",NonNegativeFloat},
		{"fct_alpha","RISE_FIRE_FCT_ALPHA_ONE",Kind::Text,0,"",ZeroOrOne},
		{"scalar_slope","RISE_FIRE_SCALAR_SLOPE",Kind::Text,0,"",ScalarSlope},
		{"wall_slope","RISE_FIRE_WALL_SLOPE",Kind::Text,0,"",WallSlope},
		{"limited_momentum_carrier","RISE_FIRE_LIMITED_MOMENTUM_CARRIER",Kind::Flag,0,"",nullptr},
		{"vreman_zone","RISE_FIRE_VREMAN_ZONE",Kind::Text,0,"",VremanZone},
		{"compact_viscous_stencil","RISE_FIRE_COMPACT_VISCOUS_STENCIL",Kind::Flag,0,"",nullptr},
		{"near_wall_wale","RISE_FIRE_NEAR_WALL_WALE",Kind::Flag,0,"",nullptr},
		{"hyper_vreman","RISE_FIRE_HYPER_VREMAN",Kind::Text,0,"",UnitFloat},
		{"pilot_duration","RISE_FIRE_PILOT_DURATION",Kind::Text,0,"",PilotDuration},
		{"condensable_yield","RISE_FIRE_CONDENSABLE_YIELD",Kind::Text,0,"",CondensableYield},
		{"enclosure_skirt_m","RISE_FIRE_ENCLOSURE_SKIRT_M",Kind::Text,0,"",EnclosureSkirtM},
	};
	return options;
}
using namespace RISE::FireRun;

// M8b: the CPU backend's status evidence (docs/SIMULATION_SOLVER_CONTRACT.md section 10).
std::string CPUBackendDetail()
{
	return "experimental (M8): the r190 projected-Heun CPU owner with the r264 centred momentum carrier, "
		"selected by parameter backend \"cpu\"; deterministic at any worker count (parameter workers); agrees with Metal "
		"to binary32 rounding over the first steps of a coarse case (not bit-identical; trajectories decorrelate "
		"later); refuses the Metal-only opt-in operators; built and tested on macOS with and without Metal "
		"and on Windows (no Metal, no OpenVDB)";
}

constexpr char legacyName[] = "legacy";
constexpr char restoreName[] = ".rise-sim.restore.checkpoint";
constexpr char checkpointMagic[] = "RISEFSA1";
constexpr char checkpointFormat[] = "rise.fire.methane.solver-checkpoint.v1";
constexpr double capstoneCadenceS = 0.0625;

// Setting text of an option value ("" = leave the setting unset).
std::string SettingText(const OptionSpec& o,const V& value)
{
	switch (o.kind) {
	case Kind::Flag: return value.GetBoolean() ? "1" : "";
	case Kind::Level: return value.GetIntegerArgument()==0 ? "" : std::to_string(value.GetIntegerArgument());
	case Kind::Text: {
		const std::string& text=value.GetText();
		if (text.empty() || text=="off") return {};
		// advective_cfl=0.5 is the fire library's own compiled-in default, so leave the variable unset.
		if (std::strcmp(o.parameter,"advective_cfl")==0 && text==o.defaultText) return {};
		return text;
	}
	}
	return {};
}

// Parameter value (CBOR from JSON or canonical CBOR) -> canonical value.
bool FromParameter(const OptionSpec& o,const V& input,V& value,std::string& error)
{
	const std::string name=std::string("parameter ")+o.parameter;
	switch (o.kind) {
	case Kind::Flag:
		if (input.GetType()==V::Boolean) { value=input; return true; }
		if (input.GetType()==V::UnsignedInteger && input.GetIntegerArgument()<=1) {
			value=V::Bool(input.GetIntegerArgument()==1); return true; }
		return Fail(error,name+" must be true or false");
	case Kind::Level:
		if (input.GetType()==V::UnsignedInteger && input.GetIntegerArgument()<=o.maxLevel) { value=input; return true; }
		return Fail(error,name+" must be an integer from 0 to "+std::to_string(o.maxLevel));
	case Kind::Text: {
		std::string text;
		if (input.GetType()==V::Text) text=input.GetText();
		else if (input.GetType()==V::UnsignedInteger) text=std::to_string(input.GetIntegerArgument());
		else if (input.GetType()==V::Float64 && std::isfinite(input.GetFloat())) text=ShortestText(input.GetFloat());
		else return Fail(error,name+" must be text or a number");
		if (!text.empty() && !o.valid(text)) return Fail(error,name+" has an invalid value '"+text+"'");
		value=V::String(text.empty() ? o.defaultText : text);
		return true;
	}
	}
	return Fail(error,name+" is not understood");
}

// The fire solver holds no process-wide state: each instance owns its run
// (FireRun::FireStepRunner: the run's FireRunConfig, its mutable state and,
// without a side-output directory, its working directory), so any number of
// fire solvers can exist, configure and run in one process.

// ---------------------------------------------------------------- little codecs

Bytes PackDoubles(const std::vector<double>& v)
{
	Bytes out(v.size()*8);
	for (std::size_t i=0;i<v.size();++i) {
		std::uint64_t w;
		std::memcpy(&w,&v[i],8);
		for (unsigned b=0;b<8;++b) out[8*i+b]=static_cast<unsigned char>(w>>(8*b));
	}
	return out;
}
bool UnpackDoubles(const V* value,std::vector<double>& v)
{
	if (!value || value->GetType()!=V::ByteString || value->GetBytes().size()%8) return false;
	const auto& b=value->GetBytes();
	v.assign(b.size()/8,0.0);
	for (std::size_t i=0;i<v.size();++i) {
		std::uint64_t w=0;
		for (unsigned k=0;k<8;++k) w|=std::uint64_t(b[8*i+k])<<(8*k);
		std::memcpy(&v[i],&w,8);
	}
	return true;
}
Bytes PackWords(const std::vector<std::uint32_t>& v)
{
	Bytes out(v.size()*4);
	for (std::size_t i=0;i<v.size();++i) for (unsigned b=0;b<4;++b) out[4*i+b]=static_cast<unsigned char>(v[i]>>(8*b));
	return out;
}
bool UnpackWords(const V* value,std::vector<std::uint32_t>& v)
{
	if (!value || value->GetType()!=V::ByteString || value->GetBytes().size()%4) return false;
	const auto& b=value->GetBytes();
	v.assign(b.size()/4,0u);
	for (std::size_t i=0;i<v.size();++i) for (unsigned k=0;k<4;++k) v[i]|=std::uint32_t(b[4*i+k])<<(8*k);
	return true;
}
bool Real(const V& map,const char* key,double& out)
{
	const V* v=map.Find(key);
	if (!v || v->GetType()!=V::Float64) return false;
	out=v->GetFloat();
	return true;
}
bool Count(const V& map,const char* key,std::uint64_t& out)
{
	const V* v=map.Find(key);
	if (!v || v->GetType()!=V::UnsignedInteger) return false;
	out=v->GetIntegerArgument();
	return true;
}
bool Text(const V& map,const char* key,std::string& out)
{
	const V* v=map.Find(key);
	if (!v || v->GetType()!=V::Text) return false;
	out=v->GetText();
	return true;
}
bool Number(const V* v,double& x)
{
	if (!v) return false;
	if (v->GetType()==V::Float64) x=v->GetFloat();
	else if (v->GetType()==V::UnsignedInteger) x=static_cast<double>(v->GetIntegerArgument());
	else return false;
	return std::isfinite(x);
}


// Run values the fire checkpoint format does not carry, written by the loop
// and read by the legacy finish (diagnostics, summary).  Carried in this
// adapter's checkpoint envelope; the fire checkpoint format is unchanged.
V SaveSupplement(const SolverFrameValues& v)
{
	return V::MapValue({
		{"device_ms",V::BytesValue(PackDoubles(v.productionDeviceHistoryMS))},
		{"external_fuel_kg",V::Float(v.externalFuelMassKG)},
		{"hard_bound_retries",V::Unsigned(v.productionHardBoundRetryCount)},
		{"matched_schedule_flow_through_s",V::Float(v.matchedScheduleFlowThroughTimeS)},
		{"monitored_max",V::BytesValue(PackDoubles(v.monitoredManifoldMaximumHistory))},
		{"monitored_p50",V::BytesValue(PackDoubles(v.monitoredManifoldP50History))},
		{"monitored_p95",V::BytesValue(PackDoubles(v.monitoredManifoldP95History))},
		{"physical_projection_retries",V::Unsigned(v.productionPhysicalProjectionRetryCount)},
		{"pressure_tolerance_pa",V::Float(v.pressureTolerancePa)},
		{"projection_reference_length_m",V::Float(v.projectionReferenceLengthM)},
		{"projection_tolerance_per_s",V::Float(v.projectionTolerancePerS)},
		{"r246_initial_fields",V::Bool(v.r246InitialFieldsAllocated)},
		{"r246_reserve_bytes",V::Unsigned(v.r246PreallocationReserveBytes)},
		{"tail_cells",V::BytesValue(PackWords(v.monitoredTailCellHistory))},
		{"tail_drained_m3",V::BytesValue(PackDoubles(v.monitoredTailDrainedVolumeHistoryM3))},
		{"velocity_tolerance_m_per_s",V::Float(v.velocityToleranceMPerS)},
		{"wall_ms",V::BytesValue(PackDoubles(v.productionWallHistoryMS))}});
}

bool RestoreSupplement(const V& s,SolverFrameValues& v,std::string& error)
{
	const V* initial=s.Find("r246_initial_fields");
	if (s.GetType()!=V::Map || s.GetMap().size()!=17 ||
		!UnpackDoubles(s.Find("device_ms"),v.productionDeviceHistoryMS) ||
		!Real(s,"external_fuel_kg",v.externalFuelMassKG) ||
		!Count(s,"hard_bound_retries",v.productionHardBoundRetryCount) ||
		!Real(s,"matched_schedule_flow_through_s",v.matchedScheduleFlowThroughTimeS) ||
		!UnpackDoubles(s.Find("monitored_max"),v.monitoredManifoldMaximumHistory) ||
		!UnpackDoubles(s.Find("monitored_p50"),v.monitoredManifoldP50History) ||
		!UnpackDoubles(s.Find("monitored_p95"),v.monitoredManifoldP95History) ||
		!Count(s,"physical_projection_retries",v.productionPhysicalProjectionRetryCount) ||
		!Real(s,"pressure_tolerance_pa",v.pressureTolerancePa) ||
		!Real(s,"projection_reference_length_m",v.projectionReferenceLengthM) ||
		!Real(s,"projection_tolerance_per_s",v.projectionTolerancePerS) ||
		!initial || initial->GetType()!=V::Boolean ||
		!Count(s,"r246_reserve_bytes",v.r246PreallocationReserveBytes) ||
		!UnpackWords(s.Find("tail_cells"),v.monitoredTailCellHistory) ||
		!UnpackDoubles(s.Find("tail_drained_m3"),v.monitoredTailDrainedVolumeHistoryM3) ||
		!Real(s,"velocity_tolerance_m_per_s",v.velocityToleranceMPerS) ||
		!UnpackDoubles(s.Find("wall_ms"),v.productionWallHistoryMS))
		return Fail(error,"fire solver checkpoint run values are invalid");
	v.r246InitialFieldsAllocated=initial->GetBoolean();
	const auto steps=v.acceptedTimeStepHistoryS.size();
	// V2 runs do not populate V1's per-step manifold/tail/timing diagnostic histories;
	// accept either all-matching V1 histories or all-empty V2 histories.
	const bool allEmpty=v.monitoredManifoldMaximumHistory.empty() && v.monitoredManifoldP95History.empty() &&
		v.monitoredManifoldP50History.empty() && v.monitoredTailCellHistory.empty() &&
		v.monitoredTailDrainedVolumeHistoryM3.empty() && v.productionDeviceHistoryMS.empty() &&
		v.productionWallHistoryMS.empty();
	if (!allEmpty && (v.monitoredManifoldMaximumHistory.size()!=steps || v.monitoredManifoldP95History.size()!=steps ||
		v.monitoredManifoldP50History.size()!=steps || v.monitoredTailCellHistory.size()!=steps ||
		v.monitoredTailDrainedVolumeHistoryM3.size()!=steps || v.productionDeviceHistoryMS.size()!=steps ||
		v.productionWallHistoryMS.size()!=steps))
		return Fail(error,"fire solver checkpoint run values do not cover the accepted steps");
	return true;
}

// Sequence envelope without a frame list: the capstone's sealed manifest for
// this case and frame clock, minus "frames", "frame_count", "first_frame_index"
// and "last_frame_index" (FireSequenceManifest::LoadFrameTemplate).
bool BuildFrameTemplate(const ProductionTemporalLaunch& launch,const FireCapstoneOptions& capstone,
	double originS,double cadenceS,bool includeSteam,Bytes& envelope,std::string& error)
{
	const auto& c=launch.launchCase;
	const std::array<std::uint64_t,3> dimensions={{c.dimensions[0],c.dimensions[1],c.dimensions[2]}};
	const Bytes manifest=ManifestBytes("","","hold",true,true,dimensions,c.cellWidthM,originS,cadenceS,1.0,0.0,
		true,capstone.poolDiameterM,capstone.heatReleaseRateKW,false,0.0,capstone.resolutionTier,true,
		{{"frames/frame_00000.vdb",std::string(64,'0')}},launch.window.targetTimeS,1.0/cadenceS,true,false,false,
		capstone.fuelId,capstone.config,includeSteam,capstone.manifoldV2);
	V root;
	if (manifest.empty() || !RISECBOR64::DecodeCanonical(manifest,root,&error) || root.GetType()!=V::Map ||
		!root.Find("payload") || root.Find("payload")->GetType()!=V::Map)
		return Fail(error,"cannot derive the fire sequence record: "+error);
	V::Members payload;
	for (const auto& m : root.Find("payload")->GetMap())
		if (m.first!="frames" && m.first!="frame_count" && m.first!="first_frame_index" && m.first!="last_frame_index")
			payload.push_back(m);
	Bytes payloadBytes;
	if (!RISECBOR64::Encode(V::MapValue(payload),payloadBytes,&error)) return false;
	return RISECBOR64::Encode(V::MapValue({{"payload",V::MapValue(payload)},
		{"sequence_id",V::String(RISECBOR64::SHA256Hex(payloadBytes))}}),envelope,&error);
}

std::uint32_t PackF32Word(float v)
{
	if (v==0.0f) v=0.0f;
	std::uint32_t w=0u;
	std::memcpy(&w,&v,4u);
	return w;
}

float UnpackF32Word(std::uint32_t w)
{
	float v=0.0f;
	std::memcpy(&v,&w,4u);
	return v;
}

// The coupling medium_state snapshot in a solver checkpoint: a restored solver
// re-offers exactly the medium_state it offered when the checkpoint was taken.
V MediumStateRecord(const FireRun::FireMediumStateSnapshot& ms)
{
	auto floats=[](const std::vector<float>& v){
		Bytes b(v.size()*4u);
		for (std::size_t i=0u;i<v.size();++i) {
			const std::uint32_t w=PackF32Word(v[i]);
			for (unsigned k=0u;k<4u;++k) b[i*4u+k]=static_cast<unsigned char>((w>>(8u*k))&0xffu);
		}
		return V::BytesValue(std::move(b));
	};
	std::vector<float> u;
	u.reserve(ms.uG.size()*3u);
	for (const auto& c : ms.uG) u.insert(u.end(),c.begin(),c.end());
	return V::MapValue({{"T",floats(ms.temperatureK)},{"W_g",floats(ms.molarMassKGPerKMol)},
		{"Y_FUEL",floats(ms.yFuel)},{"Y_H2O",floats(ms.yH2O)},{"cell_width_m",V::Float(ms.cellWidthM)},
		{"dimensions",V::ArrayValue({V::Unsigned(ms.dimensions[0]),V::Unsigned(ms.dimensions[1]),
			V::Unsigned(ms.dimensions[2])})},
		{"k_g",floats(ms.kG)},{"mu_g",floats(ms.muG)},{"radiation_G",floats(ms.radiationG)},
		{"rho_g",floats(ms.rhoG)},{"u_g",floats(u)}});
}

bool RestoreMediumStateRecord(const V& r,FireRun::FireMediumStateSnapshot& ms,std::string& error)
{
	ms=FireRun::FireMediumStateSnapshot();
	const V* d=r.GetType()==V::Map?r.Find("dimensions"):nullptr;
	const V* w=r.GetType()==V::Map?r.Find("cell_width_m"):nullptr;
	if (!d || d->GetType()!=V::Array || d->GetArray().size()!=3u || !w || w->GetType()!=V::Float64 ||
		!std::isfinite(w->GetFloat()) || !(w->GetFloat()>0.0))
		return Fail(error,"fire checkpoint medium_state is malformed");
	for (unsigned a=0u;a<3u;++a) {
		if (d->GetArray()[a].GetType()!=V::UnsignedInteger || d->GetArray()[a].GetIntegerArgument()==0u ||
			d->GetArray()[a].GetIntegerArgument()>65536u)
			return Fail(error,"fire checkpoint medium_state dimensions are invalid");
		ms.dimensions[a]=static_cast<std::size_t>(d->GetArray()[a].GetIntegerArgument());
	}
	ms.cellWidthM=w->GetFloat();
	const std::size_t cells=ms.dimensions[0]*ms.dimensions[1]*ms.dimensions[2];
	auto floats=[&](const char* key,std::vector<float>& out,std::size_t count)->bool{
		const V* v=r.Find(key);
		if (!v || v->GetType()!=V::ByteString || v->GetBytes().size()!=count*4u) return false;
		out.resize(count);
		for (std::size_t i=0u;i<count;++i) {
			std::uint32_t word=0u;
			for (unsigned k=0u;k<4u;++k) word|=std::uint32_t(v->GetBytes()[i*4u+k])<<(8u*k);
			out[i]=UnpackF32Word(word);
			if (!std::isfinite(out[i])) return false;
		}
		return true;
	};
	std::vector<float> u;
	if (!floats("T",ms.temperatureK,cells) || !floats("W_g",ms.molarMassKGPerKMol,cells) ||
		!floats("Y_FUEL",ms.yFuel,cells) || !floats("Y_H2O",ms.yH2O,cells) || !floats("k_g",ms.kG,cells) ||
		!floats("mu_g",ms.muG,cells) || !floats("radiation_G",ms.radiationG,cells) ||
		!floats("rho_g",ms.rhoG,cells) || !floats("u_g",u,3u*cells))
		return Fail(error,"fire checkpoint medium_state fields are malformed");
	ms.uG.resize(cells);
	for (std::size_t c=0u;c<cells;++c) ms.uG[c]={{u[3u*c],u[3u*c+1u],u[3u*c+2u]}};
	return true;
}

bool EncodeMediumStateGrid(const FireRun::FireMediumStateSnapshot& ms,const FireMediumStateBackground& ambient,Bytes& bytes,
	std::string& error)
{
	const std::size_t nx=ms.dimensions[0], ny=ms.dimensions[1], nz=ms.dimensions[2];
	const std::size_t cells=nx*ny*nz;
	if (cells==0u || !(ms.cellWidthM>0.0) || !std::isfinite(ms.cellWidthM) ||
		ms.temperatureK.size()!=cells || ms.molarMassKGPerKMol.size()!=cells ||
		ms.yFuel.size()!=cells || ms.yH2O.size()!=cells ||
		ms.kG.size()!=cells || ms.muG.size()!=cells ||
		ms.radiationG.size()!=cells || ms.rhoG.size()!=cells || ms.uG.size()!=cells)
		return Fail(error,"fire medium_state snapshot is incomplete");
	const double s=ms.cellWidthM;
	const std::array<double,16> xform={{s,0.0,0.0,0.0, 0.0,s,0.0,0.0, 0.0,0.0,s,0.0, 0.0,0.0,0.0,1.0}};
	const PortDeclaration port=Parcels::MediumStatePort(true);
	// Out of the domain: the run's ambient gas (FireSolverMediumStateBackground).
	GridFrame frame;
	frame.channels.reserve(port.channels.size());
	for (const PortChannel& pc : port.channels) {
		GridChannel ch;
		ch.name=pc.name;
		ch.units=pc.units;
		ch.components=pc.components;
		ch.origin={{0,0,0}};
		ch.dimensions={{static_cast<std::uint32_t>(nx),static_cast<std::uint32_t>(ny),static_cast<std::uint32_t>(nz)}};
		ch.indexToWorld=xform;
		if (pc.name=="T") ch.background[0]=PackF32Word(ambient.temperatureK);
		else if (pc.name=="W_g") ch.background[0]=PackF32Word(ambient.molarMassKGPerKMol);
		else if (pc.name=="k_g") ch.background[0]=PackF32Word(ambient.conductivityWPerMK);
		else if (pc.name=="mu_g") ch.background[0]=PackF32Word(ambient.viscosityPaS);
		else if (pc.name=="radiation_G") ch.background[0]=PackF32Word(ambient.radiationGWPerM2);
		else if (pc.name=="rho_g") ch.background[0]=PackF32Word(ambient.densityKGPerM3);
		for (std::size_t lx=0u;lx<nx;lx+=8u)
			for (std::size_t ly=0u;ly<ny;ly+=8u)
				for (std::size_t lz=0u;lz<nz;lz+=8u) {
					GridBlock b;
					b.origin={{static_cast<std::int32_t>(lx),static_cast<std::int32_t>(ly),static_cast<std::int32_t>(lz)}};
					b.dimensions={{static_cast<std::uint32_t>(std::min<std::size_t>(8u,nx-lx)),
						static_cast<std::uint32_t>(std::min<std::size_t>(8u,ny-ly)),
						static_cast<std::uint32_t>(std::min<std::size_t>(8u,nz-lz))}};
					const std::size_t bc=std::size_t(b.dimensions[0])*b.dimensions[1]*b.dimensions[2];
					b.constant=false;
					b.active.assign((bc+7u)/8u,0u);
					for (std::size_t o=0u;o<bc;++o) b.active[o/8u]|=static_cast<std::uint8_t>(1u<<(o%8u));
					b.values.resize(bc*pc.components);
					std::size_t o=0u;
					for (std::uint32_t z=0u;z<b.dimensions[2];++z)
						for (std::uint32_t y=0u;y<b.dimensions[1];++y)
							for (std::uint32_t x=0u;x<b.dimensions[0];++x,++o) {
								const std::size_t cell=((lz+z)*ny+(ly+y))*nx+(lx+x);
								if (pc.name=="T") b.values[o]=PackF32Word(ms.temperatureK[cell]);
								else if (pc.name=="W_g") b.values[o]=PackF32Word(ms.molarMassKGPerKMol[cell]);
								else if (pc.name=="Y_FUEL") b.values[o]=PackF32Word(ms.yFuel[cell]);
								else if (pc.name=="Y_H2O") b.values[o]=PackF32Word(ms.yH2O[cell]);
								else if (pc.name=="k_g") b.values[o]=PackF32Word(ms.kG[cell]);
								else if (pc.name=="mu_g") b.values[o]=PackF32Word(ms.muG[cell]);
								else if (pc.name=="radiation_G") b.values[o]=PackF32Word(ms.radiationG[cell]);
								else if (pc.name=="rho_g") b.values[o]=PackF32Word(ms.rhoG[cell]);
								else if (pc.name=="u_g") {
									for (unsigned a=0u;a<3u;++a)
										b.values[o*3u+a]=PackF32Word(ms.uG[cell][a]);
								}
							}
					ch.blocks.push_back(std::move(b));
				}
		std::sort(ch.blocks.begin(),ch.blocks.end(),
			[](const GridBlock& a,const GridBlock& b){return a.origin<b.origin;});
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame,SimulationGridCodecBudget(),bytes,error);
}

bool DecodeContinuumSourcesGrid(const Bytes& bytes,const std::array<std::size_t,3>& dims,double cellWidthM,
	FireSim::FireWetInterphaseInput& out,std::string& error)
{
	out.Clear();
	GridFrame frame;
	if (!DecodeGrid(bytes,SimulationGridCodecBudget(),frame,error)) return false;
	const PortDeclaration expected=Parcels::ContinuumSourcesPort(false);
	if (frame.channels.size()!=expected.channels.size())
		return Fail(error,"continuum_sources channel count differs from declaration");
	const std::size_t nx=dims[0], ny=dims[1], nz=dims[2], cells=nx*ny*nz;
	const std::array<double,16> xform={{cellWidthM,0.0,0.0,0.0, 0.0,cellWidthM,0.0,0.0,
		0.0,0.0,cellWidthM,0.0, 0.0,0.0,0.0,1.0}};
	for (std::size_t ci=0u;ci<frame.channels.size();++ci) {
		const GridChannel& ch=frame.channels[ci];
		const PortChannel& pc=expected.channels[ci];
		if (ch.name!=pc.name || ch.units!=pc.units || ch.components!=pc.components || ch.components!=1u)
			return Fail(error,"continuum_sources channel schema mismatch on "+ch.name);
		if (ch.dimensions[0]!=nx || ch.dimensions[1]!=ny || ch.dimensions[2]!=nz ||
			ch.origin!=std::array<std::int32_t,3>{{0,0,0}} || ch.indexToWorld!=xform)
			return Fail(error,"continuum_sources lattice differs from fire solver grid on "+ch.name);
		const float bg=UnpackF32Word(ch.background[0]);
		if (!std::isfinite(bg)) return Fail(error,"continuum_sources background is non-finite");
		std::vector<double> dense(cells,bg==0.0f?0.0:static_cast<double>(bg));
		bool anyNonZero=(bg!=0.0f);
		for (const GridBlock& b : ch.blocks) {
			for (std::uint32_t z=0u;z<b.dimensions[2];++z)
				for (std::uint32_t y=0u;y<b.dimensions[1];++y)
					for (std::uint32_t x=0u;x<b.dimensions[0];++x) {
						const std::size_t local=x+std::size_t(b.dimensions[0])*(y+std::size_t(b.dimensions[1])*z);
						const bool active=b.constant ? (b.active[0]!=0u)
							: ((b.active[local/8u] & static_cast<std::uint8_t>(1u<<(local%8u)))!=0u);
						const float v=active ? UnpackF32Word(b.values[b.constant?0u:local]) : bg;
						if (!std::isfinite(v)) return Fail(error,"continuum_sources sample is non-finite");
						const std::size_t gx=static_cast<std::size_t>(std::int64_t(b.origin[0])-ch.origin[0])+x;
						const std::size_t gy=static_cast<std::size_t>(std::int64_t(b.origin[1])-ch.origin[1])+y;
						const std::size_t gz=static_cast<std::size_t>(std::int64_t(b.origin[2])-ch.origin[2])+z;
						if (gx>=nx || gy>=ny || gz>=nz)
							return Fail(error,"continuum_sources voxel out of fire grid bounds");
						const std::size_t cell=(gz*ny+gy)*nx+gx;
						dense[cell]=(v==0.0f)?0.0:static_cast<double>(v);
						anyNonZero=anyNonZero || (dense[cell]!=0.0);
					}
		}
		if (!anyNonZero) continue;
		out.active=true;
		if (ch.name=="enthalpy_rate") out.enthalpyRateWPerM3=std::move(dense);
		else if (ch.name=="mass_rate_fuel") out.massRateFuelKGPerM3S=std::move(dense);
		else if (ch.name=="mass_rate_h2o") out.massRateH2OKGPerM3S=std::move(dense);
		else if (ch.name=="momentum_rate_x") out.momentumRateKGPerM2S2[0]=std::move(dense);
		else if (ch.name=="momentum_rate_y") out.momentumRateKGPerM2S2[1]=std::move(dense);
		else if (ch.name=="momentum_rate_z") out.momentumRateKGPerM2S2[2]=std::move(dense);
		else if (ch.name=="spray_kappa_abs") out.sprayKappaAbsPerM=std::move(dense);
		else if (ch.name=="spray_rad_emit") out.sprayRadEmitWPerM3=std::move(dense);
		else if (ch.name=="spray_rad_net_rate") out.sprayRadNetRateWPerM3=std::move(dense);
	}
	if (out.active) {
		out.dimensions=dims;
		out.cellWidthM=cellWidthM;
		if (out.enthalpyRateWPerM3.empty()) out.enthalpyRateWPerM3.assign(cells,0.0);
		if (out.massRateFuelKGPerM3S.empty()) out.massRateFuelKGPerM3S.assign(cells,0.0);
		if (out.massRateH2OKGPerM3S.empty()) out.massRateH2OKGPerM3S.assign(cells,0.0);
		for (unsigned a=0u;a<3u;++a)
			if (out.momentumRateKGPerM2S2[a].empty()) out.momentumRateKGPerM2S2[a].assign(cells,0.0);
	}
	return true;
}

bool EncodeCharBedGrid(const FireRun::SolverFrameValues& values,Bytes& bytes,std::string& error)
{
	const std::size_t nx=values.dimensions[0], ny=values.dimensions[1], faces=nx*ny;
	if (faces==0u || !(values.cellWidthM>0.0) || !std::isfinite(values.cellWidthM) ||
		values.bedTemperatureK.size()!=faces || values.bedCharMassKGPerM2.size()!=faces ||
		values.bedWaterMassKGPerM2.size()!=faces || values.bedFuelMassKGPerM2.size()!=faces)
		return Fail(error,"fire char-bed frame fields are incomplete");
	const double s=values.cellWidthM;
	const std::array<double,16> xform={{s,0.0,0.0,0.0, 0.0,s,0.0,0.0, 0.0,0.0,s,0.0, 0.0,0.0,0.0,1.0}};
	struct BedSpec { const char* name; const char* units; const std::vector<float>* data; float bg; };
	const BedSpec specs[4]={
		{"char_mass","kg/m2",&values.bedCharMassKGPerM2,0.0f},
		{"fuel_mass","kg/m2",&values.bedFuelMassKGPerM2,0.0f},
		{"temperature","K",&values.bedTemperatureK,300.0f},
		{"water_mass","kg/m2",&values.bedWaterMassKGPerM2,0.0f}
	};
	GridFrame frame;
	frame.channels.reserve(4u);
	for (const BedSpec& sp : specs) {
		GridChannel ch;
		ch.name=sp.name;
		ch.units=sp.units;
		ch.components=1u;
		ch.origin={{0,0,0}};
		ch.dimensions={{static_cast<std::uint32_t>(nx),static_cast<std::uint32_t>(ny),1u}};
		ch.indexToWorld=xform;
		ch.background[0]=PackF32Word(sp.bg);
		for (std::size_t lx=0u;lx<nx;lx+=8u)
			for (std::size_t ly=0u;ly<ny;ly+=8u) {
				GridBlock b;
				b.origin={{static_cast<std::int32_t>(lx),static_cast<std::int32_t>(ly),0}};
				b.dimensions={{static_cast<std::uint32_t>(std::min<std::size_t>(8u,nx-lx)),
					static_cast<std::uint32_t>(std::min<std::size_t>(8u,ny-ly)),1u}};
				const std::size_t bc=std::size_t(b.dimensions[0])*b.dimensions[1];
				b.constant=false;
				b.active.assign((bc+7u)/8u,0u);
				for (std::size_t o=0u;o<bc;++o) b.active[o/8u]|=static_cast<std::uint8_t>(1u<<(o%8u));
				b.values.resize(bc);
				std::size_t o=0u;
				for (std::uint32_t y=0u;y<b.dimensions[1];++y)
					for (std::uint32_t x=0u;x<b.dimensions[0];++x,++o)
						b.values[o]=PackF32Word((*sp.data)[(ly+y)*nx+(lx+x)]);
				ch.blocks.push_back(std::move(b));
			}
		std::sort(ch.blocks.begin(),ch.blocks.end(),
			[](const GridBlock& a,const GridBlock& b){return a.origin<b.origin;});
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame,SimulationGridCodecBudget(),bytes,error);
}

bool DecodeBedDepositionGrid(const Bytes& bytes,const std::array<std::size_t,3>& dims,double cellWidthM,
	FireSim::FireBedDepositionInput& out,std::string& error)
{
	out.Clear();
	GridFrame frame;
	if (!DecodeGrid(bytes,SimulationGridCodecBudget(),frame,error)) return false;
	const PortDeclaration expected=Parcels::BedDepositionPort(false);
	if (frame.channels.size()!=expected.channels.size())
		return Fail(error,"bed_deposition channel count differs from declaration");
	const std::size_t nx=dims[0], ny=dims[1], faces=nx*ny;
	const std::array<double,16> xform={{cellWidthM,0.0,0.0,0.0, 0.0,cellWidthM,0.0,0.0,
		0.0,0.0,cellWidthM,0.0, 0.0,0.0,0.0,1.0}};
	std::vector<double> mass(faces,0.0), enthalpy(faces,0.0);
	bool anyNonZero=false;
	for (std::size_t ci=0u;ci<frame.channels.size();++ci) {
		const GridChannel& ch=frame.channels[ci];
		const PortChannel& pc=expected.channels[ci];
		if (ch.name!=pc.name || ch.units!=pc.units || ch.components!=pc.components)
			return Fail(error,"bed_deposition channel schema mismatch on "+ch.name);
		if (ch.dimensions[0]!=nx || ch.dimensions[1]!=ny || ch.dimensions[2]!=1u ||
			ch.origin!=std::array<std::int32_t,3>{{0,0,0}} || ch.indexToWorld!=xform)
			return Fail(error,"bed_deposition lattice differs from fire floor on "+ch.name);
		if (ch.name!="mass_rate" && ch.name!="enthalpy_rate") continue;
		const float bg=UnpackF32Word(ch.background[0]);
		if (!std::isfinite(bg)) return Fail(error,"bed_deposition background is non-finite");
		std::vector<double>& target=(ch.name=="mass_rate") ? mass : enthalpy;
		if (bg!=0.0f) {
			target.assign(faces,static_cast<double>(bg));
			anyNonZero=true;
		}
		for (const GridBlock& b : ch.blocks) {
			for (std::uint32_t y=0u;y<b.dimensions[1];++y)
				for (std::uint32_t x=0u;x<b.dimensions[0];++x) {
					const std::size_t local=x+std::size_t(b.dimensions[0])*y;
					const bool active=b.constant ? (b.active[0]!=0u)
						: ((b.active[local/8u] & static_cast<std::uint8_t>(1u<<(local%8u)))!=0u);
					const float v=active ? UnpackF32Word(b.values[b.constant?0u:local]) : bg;
					if (!std::isfinite(v)) return Fail(error,"bed_deposition sample is non-finite");
					const std::size_t gx=static_cast<std::size_t>(std::int64_t(b.origin[0])-ch.origin[0])+x;
					const std::size_t gy=static_cast<std::size_t>(std::int64_t(b.origin[1])-ch.origin[1])+y;
					if (gx>=nx || gy>=ny) return Fail(error,"bed_deposition voxel out of fire floor bounds");
					const std::size_t face=gy*nx+gx;
					target[face]=(v==0.0f)?0.0:static_cast<double>(v);
					anyNonZero=anyNonZero || (target[face]!=0.0);
				}
		}
	}
	if (anyNonZero) {
		out.nx=nx; out.ny=ny; out.cellWidthM=cellWidthM; out.active=true;
		out.waterMassRateKGPerM2S=std::move(mass);
		out.fuelMassRateKGPerM2S.assign(faces,0.0);
		out.enthalpyRateWPerM2=std::move(enthalpy);
	}
	return true;
}

void RemoveWithSidecar(const fs::path& path)
{
	std::error_code ec;
	fs::remove(path,ec);
	fs::remove(path.string()+".payload-v2.json",ec);
}

// The driver thread's entry.  The driver keeps large frames on its stack, so
// the thread gets main-thread room (256 MiB) on every platform.
constexpr std::size_t driverStackBytes=std::size_t(256)<<20;
#if defined(_WIN32)
unsigned __stdcall FireSolverThreadEntry(void* argument)
{
	auto* body=static_cast<std::function<void()>*>(argument);
	(*body)();
	return 0u;
}
#else
extern "C" void* FireSolverThreadEntry(void* argument)
{
	auto* body=static_cast<std::function<void()>*>(argument);
	(*body)();
	return nullptr;
}
#endif


// ---------------------------------------------------------------- the solver

class FireSolver final : public ISimulationSolver {
public:
	FireSolver();
	~FireSolver() override;
	bool Configure(const RISECBOR64::Value& parameters,const ISceneInputs& inputs,SolverDescription& description,
		std::string& error) override;
	bool SetSideOutputDirectory(const fs::path& directory,std::string& error) override;
	bool Start(std::string& error) override;
	bool Restore(const Bytes& checkpoint,std::string& error) override;
	bool Advance(const AdvanceRequest& request,IFrameSink& sink,IPortExchange* ports,IProgress* progress,
		AdvanceResult& result,std::string& error) override;
	bool Checkpoint(Bytes& state,std::string& error) override;
	bool SaveState(std::shared_ptr<const SolverStateToken>& token,std::string& error) override;
	bool RestoreState(const SolverStateToken& token,std::string& error) override;
	bool HasCouplingVeto() const override;
	void SetCouplingContext(const CouplingContext& context) override;
	bool CouplingCarry(CouplingCarries& carries) const override;
	SolverPosition Position() const override;
	void RequestStop() override { stop_.store(true); }

private:
	enum class Phase { Unconfigured, Configured, Ready, Running, Parked, Returned, Finished, Failed };
	struct FireStateToken final : public SolverStateToken {
		const FireSolver* owner=nullptr;
		std::uint64_t revision=0;
		Bytes checkpoint;
		FireRun::FireMediumStateSnapshot mediumState;
		bool finished=false;
	};

	bool Startable(std::string& error) const;
	//! The driver's run directory: the host's side-output directory, or the
	//! runner's private working directory when the host keeps none (`reset`
	//! empties the private one; a host directory is never emptied here).
	bool RunDirectory(fs::path& directory,std::string& error,bool reset=false);
	//! The legacy OpenVDB export runs only into a host side-output directory.
	bool LegacyExport() const { return !side_.empty() && !wetCompanion_ && !charBedConfig_.enabled && !manifoldV2_ &&
		FireRun::LegacyFrameExportAvailable(); }
	std::string ConfigurationDigest() const;
	void JoinThread();
	void WaitForDriverThread();
	SolverPosition PositionLocked() const { return SolverPosition{time_,next_,finished_}; }
	bool AppendTrailer(Bytes& state,const char* kind,const V& values,std::uint64_t fireBytes,std::string& error) const;
	bool PrepareLaunch(bool fresh,std::string& error);
	bool OnStep(const FireRun::FireRunStepRendezvous& step);
	bool LaunchThread(std::string& error);
	bool PublishFrame(std::uint64_t index,std::uint64_t steps,const FireRun::FireRunStepRendezvous& step,
		IFrameSink& sink,std::uint64_t& publishedOutputs,std::string& error);
	bool OfferMediumState(IPortExchange* ports,double atTime,std::string& error);
	FireRun::FireCapstoneOptions capstone_;
	FireRun::ProductionTemporalLaunch launch_;
	FireRun::SolverFrameValues returned_;
	FireRun::FireCouplingBridge coupling_;
	FireSim::FireCharBedConfig charBedConfig_;
	Implementation::FireSequenceManifest template_;
	// configuration
	std::unique_ptr<FireRun::FireStepRunner> runner_;   // the run (settings, state, working directory)
	V effective_;
	std::uint64_t configRevision_=0;
	double tier_=8, originS_=0, endS_=0, targetS_=0, statisticsStartS_=0;
	bool fast_=false, partialWindow_=false, metal_=false, cpu_=false, sustainedPilot_=false, wetCompanion_=false;
	// Phase 3: the 11-component V2 manifold (FireRunV2.h) and its ambient relative humidity.
	bool manifoldV2_=false;
	double ambientRelativeHumidity_=0.0;
	double ambientTemperatureK_=FireSolverAmbientTemperatureDefaultK;
	FireMediumStateBackground mediumBackground_;
	// The group's coupling resolution (SetCouplingContext, before Configure; kept across it).
	CouplingContext couplingContext_;
	// A V2 run in an implicit group vetoes clipped iterates; every other run banks them.
	bool V2Implicit() const { return manifoldV2_ && couplingContext_.grouped && couplingContext_.implicit; }
	// The Phase 2 V1 wet companion bridge (never with the V2 manifold, which carries its water).
	bool CompanionEnabled() const { return (wetCompanion_ || charBedConfig_.enabled) && !manifoldV2_; }
	std::string metalDetail_;
	std::uint64_t frames_=0;
	fs::path side_;

	// run state; guarded by mutex_ once the driver thread exists
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	Phase phase_=Phase::Unconfigured;
	bool release_=false, abandon_=false, restored_=false;
	std::atomic<bool> stop_{false};
	const void* parked_=nullptr;     // the FireRunStepRendezvous the driver waits in
	bool parkedFrame_=false, parkedMacroBoundary_=false, parkedLastStep_=false;
	std::uint64_t parkedFrameIndex_=0, steps_=0;
	double time_=0;
	std::int64_t next_=0;
	bool finished_=false;
	Bytes supplement_;               // restored run values (canonical CBOR)
	std::chrono::steady_clock::time_point wallStart_;
	bool threadStarted_=false;
	std::function<void()> body_;
	// Pilot heat for the progress detail: the driver's cumulative pilot energy and heat
	// release at the last step, and the rates over the last >= 1/16 s of fire time.
	bool energySeen_=false;
	double pilotJ_=0, heatJ_=0, windowTime_=0, windowPilotJ_=0, windowHeatJ_=0;
	std::string pilotDetail_;
#if defined(_WIN32)
	HANDLE thread_=nullptr;
#else
	pthread_t thread_{};
#endif
};

FireSolver::FireSolver()
{
}

FireSolver::~FireSolver()
{
	JoinThread();
}

void FireSolver::JoinThread()
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!threadStarted_) return;
		abandon_=true;
	}
	wake_.notify_all();
	WaitForDriverThread();
	std::lock_guard<std::mutex> lock(mutex_);
	threadStarted_=false;
}

void FireSolver::WaitForDriverThread()
{
#if defined(_WIN32)
	WaitForSingleObject(thread_,INFINITE);
	CloseHandle(thread_);
	thread_=nullptr;
#else
	pthread_join(thread_,nullptr);
#endif
}

std::string FireSolver::ConfigurationDigest() const
{
	Bytes bytes;
	std::string ignored;
	RISECBOR64::Encode(V::MapValue({{"parameters",effective_},{"solver",V::String(Implementation::FireMethaneSolverId)},
		{"version",V::String(Implementation::FireMethaneSolverVersion)}}),bytes,&ignored);
	return RISECBOR64::SHA256Hex(bytes);
}

bool FireSolver::Configure(const V& parameters,const ISceneInputs&,SolverDescription& d,std::string& error)
{
	if (phase_!=Phase::Unconfigured && phase_!=Phase::Configured) return Fail(error,"fire solver is already running");
	// Contract section 3: a failed Configure leaves the solver unconfigured.  The earlier
	// configuration ends here, so no refusal below can leave it startable half replaced.
	phase_=Phase::Unconfigured;
	++configRevision_;
	runner_.reset();
	side_.clear();
	coupling_=FireRun::FireCouplingBridge();
	charBedConfig_=FireSim::FireCharBedConfig();
	wetCompanion_=false;
	manifoldV2_=false;
	ambientRelativeHumidity_=0.0;
	ambientTemperatureK_=FireSolverAmbientTemperatureDefaultK;
	mediumBackground_=FireMediumStateBackground();
	if (parameters.GetType()!=V::Map) return Fail(error,"parameters must be a map");
	std::vector<std::string> known={"tier","frame_cadence_s","frame_origin_s","end_time_s","pool_diameter_m",
		"heat_release_rate_kw","mode","backend","fuel","workers","wet_companion",
		"char_bed","char_bed_temperature_k","char_bed_char_kg_m2","char_bed_water_kg_m2",
		"char_bed_emissivity","char_bed_convection_w_m2k","char_bed_radius_m","char_bed_quench_burner",
		"char_bed_isothermal_init",
		"manifold","ambient_rh","ambient_temperature_k","char_bed_bed_only"};
	for (const auto& o : Options()) known.emplace_back(o.parameter);
	for (const auto& m : parameters.GetMap())
		if (std::find(known.begin(),known.end(),m.first)==known.end()) return Fail(error,"unknown parameter "+m.first);
	auto given=[&](const char* key) { return parameters.Find(key); };

	// The fuel record. Absent or "methane" keeps historical keys unchanged; non-default fuels enter effective parameters.
	std::string fuelId="methane";
	if (const V* v=given("fuel")) {
		if (v->GetType()!=V::Text || v->GetText().empty() || !FireSimulationMethaneRecord::FindPhysicalFuelById(v->GetText()))
			return Fail(error,"parameter fuel must be \"methane\", \"propane\", or \"wood\"");
		fuelId=v->GetText();
	}

	// The case.
	double x=8;
	// M8b: tier 4 is a coarse smoke tier (35 x 35 x 53 cells) for the CPU backend's tests and the
	// Metal/CPU agreement check; it is not a capstone tier and scenes do not offer it.
	if (const V* v=given("tier"); v && (!Number(v,x) || (x!=4 && x!=6 && x!=8 && x!=10)))
		return Fail(error,"parameter tier must be 6, 8 or 10 (or 4, the coarse smoke tier)");
	tier_=x;
	double cadence=capstoneCadenceS;
	if (const V* v=given("frame_cadence_s"); v && (!Number(v,cadence) || cadence!=capstoneCadenceS))
		return Fail(error,"parameter frame_cadence_s must be 0.0625 (the production frame cadence)");
	double diameter=0.30, hrr=33.0;
	if (const V* v=given("pool_diameter_m"); v && !Number(v,diameter))
		return Fail(error,"parameter pool_diameter_m must be a finite number");
	if (const V* v=given("heat_release_rate_kw"); v && !Number(v,hrr))
		return Fail(error,"parameter heat_release_rate_kw must be a finite number");
	if (!FireFuelPoolCaseSupported(fuelId,diameter,hrr,error)) return false;
	std::string mode="certified";
	if (const V* v=given("mode")) {
		if (v->GetType()!=V::Text || (v->GetText()!="certified" && v->GetText()!="fast"))
			return Fail(error,"parameter mode must be \"certified\" or \"fast\"");
		mode=v->GetText();
	}
	fast_=mode=="fast";
	sustainedPilot_=false;
	// M8b: the backend the step runs on. Absent = "metal" (unchanged keys); "cpu" selects the
	// experimental CPU backend and enters the effective parameters (the bytes differ).
	cpu_=false;
	if (const V* v=given("backend")) {
		if (v->GetType()!=V::Text || (v->GetText()!="metal" && v->GetText()!="cpu"))
			return Fail(error,"parameter backend must be \"metal\" or \"cpu\"");
		cpu_=v->GetText()=="cpu";
	}
	// Phase 2 parameters: one canonicalization (FireSolverCanonicalPhase2Parameter) for
	// both the value used here and the keyed form, shared with the schema completion,
	// so a predicted key equals the configured one by construction.
	V::Members phase2Keyed;
	auto phase2=[&](const char* name,V& canonical,bool& keep)->bool{
		keep=false;
		const V* v=given(name);
		if (!v) return true;
		if (!FireSolverCanonicalPhase2Parameter(name,*v,canonical,keep,error)) return false;
		if (keep) phase2Keyed.emplace_back(name,canonical);
		return true;
	};
	auto phase2Flag=[&](const char* name,bool& dest)->bool{
		V canonical;bool keep=false;
		if (!phase2(name,canonical,keep)) return false;
		dest=keep;
		return true;
	};
	auto parseBedDouble=[&](const char* name,double& dest,double lo,double hi,bool& wasSet)->bool{
		V canonical;
		if (!phase2(name,canonical,wasSet)) return false;
		if (!wasSet) return true;
		double val=0.0;
		if (!ParseDouble(canonical.GetText(),val) || !std::isfinite(val) || val<lo || val>hi)
			return Fail(error,std::string("parameter ")+name+" out of range");
		dest=val;
		return true;
	};
	if (!phase2Flag("wet_companion",wetCompanion_) || !phase2Flag("char_bed",charBedConfig_.enabled)) return false;
	bool bedTempSet=false, bedCharSet=false, bedWaterSet=false, bedEpsSet=false, bedConvSet=false, bedRadiusSet=false;
	if (!parseBedDouble("char_bed_temperature_k",charBedConfig_.initialTemperatureK,300.0,2300.0,bedTempSet) ||
		!parseBedDouble("char_bed_char_kg_m2",charBedConfig_.initialCharKGPerM2,0.01,500.0,bedCharSet) ||
		!parseBedDouble("char_bed_water_kg_m2",charBedConfig_.initialWaterKGPerM2,0.0,500.0,bedWaterSet) ||
		!parseBedDouble("char_bed_emissivity",charBedConfig_.emissivity,0.0,1.0,bedEpsSet) ||
		!parseBedDouble("char_bed_convection_w_m2k",charBedConfig_.convectionWPerM2K,0.0,500.0,bedConvSet) ||
		!parseBedDouble("char_bed_radius_m",charBedConfig_.radiusM,0.01,50.0,bedRadiusSet) ||
		!phase2Flag("char_bed_quench_burner",charBedConfig_.quenchBurner) ||
		!phase2Flag("char_bed_isothermal_init",charBedConfig_.isothermalInit))
		return false;
	if (!charBedConfig_.enabled && (bedTempSet || bedCharSet || bedWaterSet || bedEpsSet || bedConvSet || bedRadiusSet || charBedConfig_.quenchBurner || charBedConfig_.isothermalInit))
		return Fail(error,"char_bed_* parameters require char_bed TRUE");
	if (charBedConfig_.enabled && charBedConfig_.initialWaterKGPerM2>0.0 && charBedConfig_.initialTemperatureK>373.15)
		return Fail(error,"char_bed_water_kg_m2 > 0 requires char_bed_temperature_k <= 373.15 K");
	// Phase 3 parameters: keyed only when non-default (manifold v2, ambient_rh > 0), in the
	// one canonical form the schema completion also uses.
	V::Members phase3Keyed;
	bool manifoldV2=false;
	double ambientRelativeHumidity=0.0;
	double ambientTemperatureK=FireSolverAmbientTemperatureDefaultK;
	for (const char* name : {"manifold","ambient_rh","ambient_temperature_k","char_bed_bed_only"}) {
		const V* v=given(name);
		if (!v) continue;
		V canonical;
		bool keep=false;
		if (!FireSolverCanonicalPhase3Parameter(name,*v,canonical,keep,error)) return false;
		if (!keep) continue;
		if (std::strcmp(name,"manifold")==0) manifoldV2=true;
		else if (std::strcmp(name,"ambient_rh")==0) ambientRelativeHumidity=canonical.GetFloat();
		else if (std::strcmp(name,"ambient_temperature_k")==0) ambientTemperatureK=canonical.GetFloat();
		else charBedConfig_.bedOnly=true;
		phase3Keyed.emplace_back(name,canonical);
	}
	// The V2 manifold carries water vapour and H2O(l) in its own state, so the Phase 2 wet
	// companion (a V1-only preview) cannot run beside it; char_bed with v2 runs the V2 bed
	// beside the active burner (or bed-only when char_bed_bed_only is TRUE).
	if (!FireSolverAdmitManifoldCompanion(manifoldV2,wetCompanion_,error)) return false;
	if (!FireSolverAdmitManifold(manifoldV2,cpu_,ambientRelativeHumidity,error)) return false;
	if (!FireSolverAdmitAmbientTemperature(manifoldV2,ambientTemperatureK,ambientRelativeHumidity,
		charBedConfig_.isothermalInit,fuelId,error))
		return false;
	if (!FireSolverAdmitCharBedBedOnly(manifoldV2,charBedConfig_.enabled,charBedConfig_.bedOnly,error))
		return false;
	if (charBedConfig_.quenchBurner && (!manifoldV2 || charBedConfig_.bedOnly))
		return Fail(error,"parameter char_bed_quench_burner requires manifold v2, char_bed TRUE, and char_bed_bed_only FALSE");
	manifoldV2_=manifoldV2;
	ambientRelativeHumidity_=ambientRelativeHumidity;
	ambientTemperatureK_=ambientTemperatureK;
	charBedConfig_.ambientTemperatureK=ambientTemperatureK;
	if (!FireSolverMediumStateBackground(manifoldV2,fuelId,ambientTemperatureK,ambientRelativeHumidity,
		mediumBackground_,error)) return false;
	// V1 keeps the staggered (banking) policy in every group; V2 follows the group's.
	coupling_.staggeredPolicy=!V2Implicit();
	// Result-affecting options: explicit > v5/library default.  (The process
	// environment no longer supplies defaults: it never changes a scene's fire.)
	V::Members options;
	std::vector<std::string> notes;
	FireSootOptionResolution soot;
	soot.fuelId=fuelId;
	soot.manifoldV2=manifoldV2;
	for (const auto& o : Options()) {
		V value;
		bool explicitValue=false;
		if (const V* v=given(o.parameter)) {
			if (IsSootClosureOption(o.parameter) && o.kind==Kind::Text &&
				v->GetType()==V::Text && v->GetText().empty()) {
				// Empty text for a soot closure option means "use the v5 default".
				value=V::String("");
			} else {
				if (!FromParameter(o,*v,value,error)) return false;
				explicitValue=true;
			}
		} else {
			value=o.kind==Kind::Flag ? V::Bool(false) : o.kind==Kind::Level ? V::Unsigned(0) : V::String(o.defaultText);
		}
		if (std::strcmp(o.parameter,"condensable_yield")==0) {
			const std::string& txt=value.GetText();
			double yv=0.0;
			if (txt=="off" || (!txt.empty() && ParseDouble(txt,yv) && yv==0.0))
				value=V::String("");
		}
		if (std::strcmp(o.parameter,"enclosure_skirt_m")==0) {
			const std::string& txt=value.GetText();
			double sv=0.0;
			if (txt=="off" || (!txt.empty() && ParseDouble(txt,sv) && sv==0.0))
				value=V::String("");
		}
		if (std::strcmp(o.parameter,"inert_plume")==0) soot.inertPlume=value.GetBoolean();
		else if (std::strcmp(o.parameter,"soot_sheet_oxidation")==0) soot.sootSheetOxidation=value.GetBoolean();
		else if (std::strcmp(o.parameter,"methane_soot_yield")==0) {
			double yieldVal=0.0;
			soot.nonzeroMethaneSootYield=!value.GetText().empty() &&
				(!ParseDouble(value.GetText(),yieldVal) || yieldVal!=0.0);
		} else if (std::strcmp(o.parameter,"soot_lsp_prefactor")==0 && explicitValue) {
			soot.hasSootLspPrefactor=true; soot.sootLspPrefactor=value.GetText();
		} else if (std::strcmp(o.parameter,"soot_ltb_mixing_cap")==0 && explicitValue) {
			soot.hasSootLtbMixingCap=true; soot.sootLtbMixingCap=value.GetText();
		} else if (std::strcmp(o.parameter,"soot_ltb_diameter_nm")==0 && explicitValue) {
			soot.hasSootLtbDiameterNM=true; soot.sootLtbDiameterNM=value.GetText();
		} else if (std::strcmp(o.parameter,"soot_radiative_fraction_cap")==0 && explicitValue) {
			soot.hasSootRadiativeFractionCap=true; soot.sootRadiativeFractionCap=value.GetText();
		} else if (std::strcmp(o.parameter,"soot_self_absorption")==0 && explicitValue) {
			soot.hasSootSelfAbsorption=true; soot.sootSelfAbsorption=value.GetIntegerArgument();
		}
		options.emplace_back(o.parameter,value);
	}
	if (!ResolveFireSootDefaults(soot))
		return Fail(error,"parameter fuel must be \"methane\", \"propane\", or \"wood\"");
	{
		std::string floorEmissivity;
		for (const auto& m : options) if (m.first=="floor_emissivity") floorEmissivity=m.second.GetText();
		if (!FireSolverAdmitManifoldSoot(manifoldV2,soot,floorEmissivity,error)) return false;
	}
	for (auto& m : options) {
		if (m.first=="soot_lsp_prefactor") m.second=V::String(soot.sootLspPrefactor);
		else if (m.first=="soot_ltb_mixing_cap") m.second=V::String(soot.sootLtbMixingCap);
		else if (m.first=="soot_ltb_diameter_nm") m.second=V::String(soot.sootLtbDiameterNM);
		else if (m.first=="soot_radiative_fraction_cap") m.second=V::String(soot.sootRadiativeFractionCap);
		else if (m.first=="soot_self_absorption") m.second=V::Unsigned(soot.sootSelfAbsorption);
	}
	// The run's settings: each option's setting text (unset where "" = the library
	// default), fast mode and the backend.  Passed down explicitly (FireRunConfig.h).
	FireRunConfig runConfig;
	for (std::size_t i=0;i<Options().size();++i) {
		FireRunSetting setting;
		if (!FireRunConfig::Find(Options()[i].environment,setting))
			return Fail(error,std::string("fire option ")+Options()[i].parameter+" has no run setting");
		const std::string text=SettingText(Options()[i],options[i].second);
		if (!text.empty()) runConfig.Set(setting,text);
	}
	if (fast_) runConfig.Set(FireRunSetting::FastMode,"1");
	if (cpu_) runConfig.Set(FireRunSetting::Backend,"cpu");
	// Phase 3: the V2 case ambient (the case record, the humid ambient, the open boundary,
	// the force contract and the temperature channel's background all read it).
	if (ambientTemperatureK!=FireSolverAmbientTemperatureDefaultK)
		runConfig.Set(FireRunSetting::AmbientTemperatureK,ShortestText(ambientTemperatureK));
	// Run control, never keyed: the CPU worker count (RISE_FIRE_WORKERS; default eight).
	// Every worker-parallel reduction is fixed-order, so it never changes a frame byte.
	// A count above this host's hardware threads is clamped to them (a scene bakes the
	// same on every machine); 0 and non-integers are refused.
	if (const V* v=given("workers")) {
		double count=0;
		if (!Number(v,count) || !(count>=1) || std::floor(count)!=count || count>1e9)
			return Fail(error,"parameter workers must be a positive integer");
		const unsigned capacity=FireSim::FireWorkerCapacity();
		unsigned workers=static_cast<unsigned>(count);
		if (workers>capacity) {
			// A configuration note: hosts show SolverDescription::notes (rise-sim prints them).
			notes.push_back("workers "+std::to_string(workers)+" exceeds this host's "+std::to_string(capacity)+
				" hardware threads; using "+std::to_string(capacity));
			workers=capacity;
		}
		runConfig.Set(FireRunSetting::Workers,std::to_string(workers));
	}
	auto option=[&](const char* name) -> const V& {
		for (const auto& m : options) if (m.first==name) return m.second;
		return options.front().second;
	};
	const bool compact=option("compact_viscous_stencil").GetBoolean();
	if (option("fast_fixed_vcycles").GetBoolean() && !fast_) return Fail(error,"fast_fixed_vcycles needs mode \"fast\"");
	if (!compact && (!option("vreman_zone").GetText().empty() || option("near_wall_wale").GetBoolean() ||
		!option("hyper_vreman").GetText().empty()))
		return Fail(error,"vreman_zone, near_wall_wale and hyper_vreman need compact_viscous_stencil");
	const std::string pilotDuration=option("pilot_duration").GetText();
	sustainedPilot_=!pilotDuration.empty();
	if (!pilotDuration.empty() && option("inert_plume").GetBoolean())
		return Fail(error,"pilot_duration has no effect on the inert plume (it has no pilot)");
	if (!FireSolverAdmitBedOnlyPilot(manifoldV2_,charBedConfig_.bedOnly,!pilotDuration.empty(),error)) return false;
	const std::string condYield=option("condensable_yield").GetText();
	if (!condYield.empty()) {
		if (fuelId!="wood")
			return Fail(error,"condensable_yield requires fuel \"wood\"");
		if (option("inert_plume").GetBoolean())
			return Fail(error,"condensable_yield has no effect on the inert plume");
	}
	const std::string sootLsp=option("soot_lsp_prefactor").GetText();
	const bool lspActive=!sootLsp.empty() && sootLsp!="off";
	const std::string sootRadCap=option("soot_radiative_fraction_cap").GetText();
	const bool radCapActive=!sootRadCap.empty() && sootRadCap!="off";
	const std::uint64_t sootSelfAbs=option("soot_self_absorption").GetIntegerArgument();
	if (sootSelfAbs>=1 && !radCapActive)
		return Fail(error,"soot_self_absorption requires soot_radiative_fraction_cap");
	if (!lspActive && (!option("soot_ltb_mixing_cap").GetText().empty() ||
		!option("soot_ltb_diameter_nm").GetText().empty()))
		return Fail(error,"soot_ltb_mixing_cap and soot_ltb_diameter_nm require soot_lsp_prefactor");
	if (lspActive) {
		if (option("inert_plume").GetBoolean())
			return Fail(error,"soot_lsp_prefactor has no effect on the inert plume");
		if (option("soot_sheet_oxidation").GetBoolean())
			return Fail(error,"soot_lsp_prefactor cannot be combined with soot_sheet_oxidation");
		const std::string yieldText=option("methane_soot_yield").GetText();
		double yieldVal=0.0;
		if (!yieldText.empty() && (!ParseDouble(yieldText,yieldVal) || yieldVal!=0.0))
			return Fail(error,"soot_lsp_prefactor cannot be combined with nonzero methane_soot_yield");
		if (!radCapActive)
			return Fail(error,"soot_lsp_prefactor requires soot_radiative_fraction_cap");
	}

	if (charBedConfig_.isothermalInit && !option("inert_plume").GetBoolean())
		return Fail(error,"char_bed_isothermal_init requires inert_plume TRUE");
	if (!pilotDuration.empty())
		notes.push_back("SYNTHETIC_NON_PREDICTIVE: pilot_duration "+pilotDuration+" holds the ignition pilot (the "
			"burner-rim ring of floor cells at 900 K) for "+pilotDuration+" flow-through times instead of 1. It is a "
			"numerical ignition aid kept on, not a burner feature: it heats the entrained air by about 15 kW at tier 6 "
			"(half the fire's own heat release), heat that is not from the fuel. The case (its ID) is not the certified 33 kW case and the flame is "
			"not a prediction of one; the progress detail reports the pilot's heat");

	FireProductionComputeCapability capability;
	QueryFireProductionComputeCapability(capability);
	metal_=capability.available;
	metalDetail_=capability.available ? capability.deviceName : capability.structuredError;

	runner_.reset(new FireRun::FireStepRunner(runConfig));
	capstone_=FireRun::FireCapstoneOptions();
	capstone_.config=runner_->Config();
	capstone_.resolutionTier=tier_;
	capstone_.frameCadenceS=cadence;
	capstone_.outputDirectory=fs::path("unbound-side-output");
	capstone_.fuelId=fuelId;
	capstone_.manifoldV2=manifoldV2_;
	capstone_.ambientRelativeHumidity=ambientRelativeHumidity_;
	capstone_.poolDiameterM=diameter;
	capstone_.heatReleaseRateKW=hrr;
	// Phase 0 slice 1f: the case and window come from FireCase alone, with no driver
	// probe and no solver state; Start (PrepareLaunch) still plans the full launch and
	// refuses a case that differs from this one.
	FireRun::ProductionTemporalWindowMetadata metadata;
	const int planned=FireRun::PlanProductionTemporalWindowMetadata(capstone_,metadata);
	if (planned==91) return Fail(error,"the production fire launch refuses this tier or these run settings");
	if (planned!=0) return Fail(error,"the production fire case could not be derived: "+metadata.structuredError);
	// What Configure, BuildFrameTemplate and PrepareLaunch read of the launch.
	launch_=FireRun::ProductionTemporalLaunch();
	launch_.window=metadata.window;
	launch_.persistence.config=capstone_.config;
	launch_.launchCase.succeeded=true;
	launch_.launchCase.dimensions=metadata.dimensions;
	launch_.launchCase.cellWidthM=metadata.cellWidthM;
	launch_.launchCase.caseRecordId=metadata.caseRecordId;
	launch_.launchCase.flowThroughTimeS=metadata.flowThroughTimeS;
	launch_.launchCase.matchedScheduleFlowThroughTimeS=metadata.matchedScheduleFlowThroughTimeS;
	launch_.launchCase.statisticsStartS=metadata.statisticsStartS;
	statisticsStartS_=launch_.window.statisticsStartS;
	targetS_=launch_.window.targetTimeS;
	originS_=statisticsStartS_;
	if (const V* v=given("frame_origin_s"); v && (!Number(v,originS_) || originS_<0 || !(originS_<targetS_)))
		return Fail(error,"parameter frame_origin_s must be a time in [0, target time)");
	endS_=targetS_;
	if (const V* v=given("end_time_s"); v && (!Number(v,endS_) || !(endS_>0) || endS_>targetS_ || endS_<originS_))
		return Fail(error,"parameter end_time_s must lie in [frame_origin_s, target time]");
	// The frame clock exactly as the driver advances it: origin + index * cadence.
	frames_=0;
	while (frames_<(std::uint64_t(1)<<24) && originS_+static_cast<double>(frames_)*cadence<=endS_) ++frames_;
	if (frames_==0) return Fail(error,"no frame lies in [frame_origin_s, end_time_s]");
	partialWindow_=endS_!=targetS_ || originS_!=statisticsStartS_;

	V::Members members={
		{"end_time_s",V::Float(endS_)},{"frame_cadence_s",V::Float(cadence)},{"frame_origin_s",V::Float(originS_)},
		{"heat_release_rate_kw",V::Float(hrr)},{"mode",V::String(mode)},{"pool_diameter_m",V::Float(diameter)},
		{"tier",V::Unsigned(static_cast<std::uint64_t>(tier_))}};
	if (cpu_) members.emplace_back("backend",V::String("cpu"));
	if (fuelId!="methane") members.emplace_back("fuel",V::String(fuelId));
	// Keyed exactly as canonicalized (char_bed_* are refused above unless char_bed is TRUE).
	for (auto& m : phase2Keyed) members.push_back(std::move(m));
	for (auto& m : phase3Keyed) members.push_back(std::move(m));
	// An option keyed only when set (pilot_duration) is left out unset, so every
	// existing fire configuration keeps its effective parameters and key.
	for (auto& m : options)
		if (!(FireSolverOptionKeyedOnlyWhenSet(m.first) && m.second.GetText().empty())) members.push_back(m);
	effective_=V::MapValue(members);

	// The V2 manifold always carries H2O(l) (Q9), published as the steam channel (§2.2.3).
	const bool includeSteam=wetCompanion_ || charBedConfig_.enabled || manifoldV2_;
	Bytes envelope;
	if (!BuildFrameTemplate(launch_,capstone_,originS_,cadence,includeSteam,envelope,error)) return false;
	if (!template_.LoadFrameTemplate(envelope,error)) return Fail(error,"fire sequence record refused: "+error);

	SolverDescription out;
	out.solverId=Implementation::FireMethaneSolverId;
	out.version=Implementation::FireMethaneSolverVersion;
	out.effectiveParameters=effective_;
	auto& c=out.cache;
	c.firstIndex=0;
	c.count=frames_;
	c.startTime=originS_;
	c.interval=cadence;
	c.sceneOrigin=0;
	c.timeScale=1;
	c.hold=true;
	CacheOutput volume{"volume","grid.v1",{}};
	for (const auto& ch : template_.Channels()) volume.channels.push_back({ch.name,ch.units,ch.valueType});
	c.outputs={volume};
	if (charBedConfig_.enabled) {
		CacheOutput bed{"bed","grid.v1",{
			{"char_mass","kg/m2","float32"},
			{"fuel_mass","kg/m2","float32"},
			{"temperature","K","float32"},
			{"water_mass","kg/m2","float32"}}};
		c.outputs.push_back(std::move(bed));
	}
	c.physicalRecords=envelope;
	// In-flight mass dose gains weight under the FIRE's gravity: the V1 fire case's
	// gravity is frozen at (0, 0, -9.80665) m/s^2 (FireRunDriver config.gravityMPerS2,
	// asserted there), so the accepting fire states exactly that vector.
	constexpr double kFireGravityZ=-9.80665;
	PortDeclaration continuumAccept=Parcels::ContinuumSourcesPort(false);
	continuumAccept.doseTransfers.push_back({"mass_rate_fuel","momentum_rate_z",0,0,kFireGravityZ});
	continuumAccept.doseTransfers.push_back({"mass_rate_h2o","momentum_rate_z",0,0,kFireGravityZ});
	out.ports={Parcels::MediumStatePort(true),continuumAccept};
	if (charBedConfig_.enabled) {
		// The 2D bed carries deposited liquid as water (CharBed water inventory, water's
		// enthalpy reference): the accept states the water substance domain, so a
		// bed_deposition offer of any other substance is refused at Connect.
		PortDeclaration bedAccept=Parcels::BedDepositionPort(false,"water");
		bedAccept.doseTransfers.push_back({"mass_rate","momentum_rate",0,2,kFireGravityZ});
		out.ports.push_back(std::move(bedAccept));
	}
	std::string cpuDetail;
	const bool cpuAvailable=FireRun::FireCPUBackendOptionsSupported(runConfig,cpuDetail);
	out.capabilities.backends={
		{"metal",BackendStatus::Supported,metal_,metalDetail_},
		{"cpu",BackendStatus::Experimental,cpuAvailable,cpuAvailable ? CPUBackendDetail() :
			CPUBackendDetail()+"; not available with these options: "+cpuDetail}};
	out.capabilities.interactive=false;
	// Certified mode is bit-reproducible (r274/M0 identity checks); Metal fast mode is
	// not claimed to be (FireFastMode.h: "not bit-reproducible"). The CPU backend runs
	// the same strict binary32 C++ in both modes, identical at any worker count (M8b).
	out.capabilities.deterministic=cpu_ || !fast_;
	out.capabilities.resumable=true;
	out.capabilities.externalMacroStep=true;
	// SaveState/RestoreState snapshot the whole run (the driver checkpoint plus the
	// offered medium_state), so rollback is real for every configuration.  A coupling
	// veto needs a non-staggered interphase policy; every run is staggered (clips are
	// banked in the interphase carry, FireCouplingBridge::staggeredPolicy), so no
	// configuration can raise one, and declaring it would make every group holding a
	// fire transactional (SimulationGroup) for nothing.
	out.capabilities.rollback=true;
	// Phase 3: a V2 run's coupling ports carry clipped interphase withdrawal and spray-sync
	// rates (Appendix A §2.2.3, §4.2.2); under a group's implicit policy (SetCouplingContext)
	// those raise a veto (HasCouplingVeto), so only V2 in an implicit group declares it.
	out.capabilities.couplingVeto=V2Implicit();
	out.capabilities.threadCountInvariant=cpu_ || !fast_;
	out.capabilities.modes={"certified","fast"};
	out.capabilities.backend=cpu_ ? "cpu" : "metal";   // M4: the backend this configuration runs on (not keyed)
	FireEstimateCapabilities(tier_,fast_,launch_.launchCase.dimensions,out.capabilities,cpu_,manifoldV2_);   // M5c: not keyed
	out.capabilities.earnableFidelity={"preview"};
	out.capabilities.fidelityLimit=manifoldV2_ ?
		"manifold v2 is preview: which computed, digest-bound evidence cases qualify a V2 run as predictive "
		"is an owner decision still pending (Phase 3), so predictive stays refused" :
		"no computed, digest-bound validation case exists for a fire configuration yet";
	if (manifoldV2_) notes.push_back(std::string("manifold v2: the 11-component (Z_f, Z_w) manifold with Eulerian H2O(l) on "
		"[250, 5000] K (")+(cpu_ ? "CPU backend" : "Metal backend")+")"+std::string(ambientRelativeHumidity_>0.0 ?
		"; humid ambient along Z_w" : "")+std::string(charBedConfig_.enabled ?
		(charBedConfig_.bedOnly ? "; the char bed replaces the burner and its pilot (bed-only case)" :
		"; 2D char bed beside active burner (merged bottom inlets)") : ""));
	// The sealed fire sequences are preview_only; no computed, digest-bound
	// validation case exists for a fire configuration yet.
	out.evidence.fidelity="preview";
	out.sideOutput=legacyName;
	out.notes=notes;
	d=std::move(out);
	phase_=Phase::Configured;
	return true;
}

bool FireSolver::SetSideOutputDirectory(const fs::path& directory,std::string& error)
{
	if (phase_!=Phase::Configured) return Fail(error,"side output directory set outside Configure..Start");
	side_=directory;
	return true;
}

bool FireSolver::Startable(std::string& error) const
{
	if (phase_!=Phase::Configured || !runner_) return Fail(error,"fire solver must be configured once before Start or Restore");
	// Slice 1c: a side-output directory is needed only for the legacy OpenVDB export
	// (LegacyExport); without one the run works in the runner's private directory.
	if (cpu_) {
		std::string why;
		if (!FireRun::FireCPUBackendOptionsSupported(capstone_.config,why)) return Fail(error,why);
	} else if (!metal_) return Fail(error,"the fire solver needs its Metal backend, unavailable here: "+metalDetail_+
		" (parameter backend \"cpu\" selects the experimental CPU backend)");
	return true;
}

bool FireSolver::RunDirectory(fs::path& directory,std::string& error,const bool reset)
{
	if (!side_.empty()) { directory=side_; return true; }
	if (!runner_) return Fail(error,"fire solver is not configured");
	return runner_->ScratchDirectory(directory,error,reset);
}

bool FireSolver::PrepareLaunch(bool fresh,std::string& error)
{
	fs::path run;
	// A fresh in-memory run starts from an empty private directory, whatever an
	// earlier failed Restore left there.
	if (!RunDirectory(run,error,fresh)) return false;
	capstone_.outputDirectory=run;
	capstone_.sealPartialWindow=partialWindow_;
	const auto configured=launch_;
	FireRun::ProductionTemporalLaunch launch;
	// The full launch plan makes the r246 preallocation and samples the process's memory
	// again: a refusal here is reported as itself, not as a changed case.
	const int planned=FireRun::PlanProductionTemporalLaunch(capstone_,launch);
	const std::string refusal=FireRun::ProductionTemporalStartRefusal(planned,launch,
		configured.launchCase.caseRecordId,configured.window.targetTimeS);
	if (!refusal.empty()) return Fail(error,refusal);
	auto& p=launch.persistence;
	// No wall-clock checkpoints inside the driver: the host checkpoints through
	// Checkpoint, and a wall-time cadence would make the run's checkpoint step
	// list depend on timing.
	p.checkpointPath.clear();
	p.retainedCheckpointDirectory.clear();
	p.hasTemporalFrameOrigin=originS_!=statisticsStartS_;
	p.temporalFrameOriginS=p.hasTemporalFrameOrigin ? originS_ : 0.0;
	if (endS_!=targetS_) { p.windowEndTimeS=endS_; p.finalCheckpointAtWindowEnd=true; }
	p.acceptedStepRendezvous=[this](const FireRun::FireRunStepRendezvous& step) { return OnStep(step); };
	// Version 6: native frames come from the rendezvous.  The legacy OpenVDB
	// run directory (frames, partial and sealed manifests) is still written
	// where this build can write it and the host keeps a side-output directory.
	p.legacyFrameExport=LegacyExport();
	if (!p.legacyFrameExport) p.temporalFrameObserver=nullptr;
	coupling_.charBedConfig=charBedConfig_;
	coupling_.wetCompanionEnabled=CompanionEnabled();
	p.coupling=(wetCompanion_ || charBedConfig_.enabled || manifoldV2_) ? &coupling_ : nullptr;
	runner_->Bind(p);
	std::error_code ec;
	// The runner's private directory starts empty for a restore too: it holds only
	// the staged checkpoint, so the run directory is laid out afresh around it.
	const bool privateRestore=!fresh && side_.empty();
	if (fresh || privateRestore) {
		if (fresh && (fs::directory_iterator(run,ec)!=fs::directory_iterator() || ec))
			return Fail(error,side_.empty() ? "the fire run's private working directory is not empty: "+run.string()
				: "the legacy side-output directory is not empty: "+run.string());
		for (const char* sub : {"checkpoints","frames","budgets"}) fs::create_directories(run/sub,ec);
		if (ec) return Fail(error,"cannot create the legacy run directory: "+ec.message());
		if (FireRun::WriteProductionTemporalLaunchReceipt(capstone_,launch)!=0)
			return Fail(error,"cannot publish the legacy launch receipt");
		if (fresh) { launch_=launch; return true; }
	}
	if (!fs::is_regular_file(run/"window_launch.v1") || !fs::is_directory(run/"checkpoints"))
		return Fail(error,"the legacy run directory of this cache is missing or incomplete: "+run.string());
	if (fs::exists(run/"sequence_manifest.rise-fire.cbor") || fs::exists(run/"production_capstone_summary.txt"))
		return Fail(error,"the legacy export was already sealed but the cache was not; rebake with --force");
	// Outputs past the restored state belong to the interrupted continuation
	// and are produced again (identically in certified mode).
	for (std::uint64_t index=static_cast<std::uint64_t>(next_);;++index) {
		std::ostringstream stem;
		stem<<"frame_"<<std::setw(5)<<std::setfill('0')<<index;
		const auto vdb=run/"checkpoints"/(stem.str()+".vdb");
		if (!fs::exists(vdb) && !fs::exists(run/"checkpoints"/(stem.str()+".time"))) break;
		RemoveWithSidecar(vdb);
		RemoveWithSidecar(run/"checkpoints"/(stem.str()+".time"));
	}
	RemoveWithSidecar(run/"production_final.checkpoint");
	p.generalResume=true;
	p.generalResumeCheckpointPath=run/restoreName;
	p.restoreValues=[this,run](FireRun::SolverFrameValues& values,std::string& why) {
		std::error_code ignored;
		fs::remove(run/restoreName,ignored);
		V supplement;
		if (!RISECBOR64::DecodeCanonical(supplement_,supplement,&why) || !RestoreSupplement(supplement,values,why))
			return false;
		if (values.streamedFrameCount!=static_cast<std::uint64_t>(next_) || values.simulatedTimeS!=time_)
			return Fail(why,"restored fire state disagrees with the solver checkpoint header");
		return true;
	};
	launch_=launch;
	return true;
}

bool FireSolver::Start(std::string& error)
{
	if (!Startable(error) || !PrepareLaunch(true,error)) return false;
	std::lock_guard<std::mutex> lock(mutex_);
	time_=0; next_=0; steps_=0; finished_=false; restored_=false;
	phase_=Phase::Ready;
	return true;
}

bool FireSolver::Restore(const Bytes& checkpoint,std::string& error)
{
	if (!Startable(error)) return false;
	if (checkpoint.size()<16 || std::memcmp(checkpoint.data()+checkpoint.size()-8,checkpointMagic,8)!=0)
		return Fail(error,"not a fire solver checkpoint");
	std::uint64_t length=0;
	for (unsigned i=0;i<8;++i) length|=std::uint64_t(checkpoint[checkpoint.size()-16+i])<<(8*i);
	if (length>checkpoint.size()-16) return Fail(error,"truncated fire solver checkpoint");
	const std::size_t fireBytes=checkpoint.size()-16-static_cast<std::size_t>(length);
	const Bytes trailer(checkpoint.begin()+static_cast<std::ptrdiff_t>(fireBytes),checkpoint.end()-16);
	V t;
	std::string format,configuration,kind,digest;
	std::uint64_t next=0,steps=0,size=0;
	double time=0;
	if (!RISECBOR64::DecodeCanonical(trailer,t,&error) || t.GetType()!=V::Map || !Text(t,"format",format) ||
		format!=checkpointFormat || !Text(t,"configuration",configuration) || !Text(t,"state",kind) ||
		!Count(t,"next",next) || !Count(t,"steps",steps) || !Real(t,"time",time) || !Count(t,"fire_size",size) ||
		!Text(t,"fire_sha256",digest) || !t.Find("values"))
		return Fail(error,"invalid fire solver checkpoint header");
	if (configuration!=ConfigurationDigest()) return Fail(error,"the checkpoint belongs to another fire configuration");
	if (size!=fireBytes || RISECBOR64::SHA256Hex(checkpoint.data(),fireBytes)!=digest)
		return Fail(error,"fire solver checkpoint state digest mismatch");
	if (kind=="initial") {
		if (fireBytes!=0 || steps!=0 || time!=0.0 || (next!=0 && !(originS_==0.0 && next==1)))
			return Fail(error,"invalid initial fire solver checkpoint");
		// Nothing was accepted yet: begin the run again from an empty directory.
		fs::path run;
		if (!RunDirectory(run,error)) return false;
		std::error_code ec;
		for (const auto& entry : fs::directory_iterator(run,ec)) fs::remove_all(entry.path(),ec);
		if (!Start(error)) return false;
		std::lock_guard<std::mutex> lock(mutex_);
		next_=static_cast<std::int64_t>(next);
		return true;
	}
	if (kind!="running" || fireBytes==0 || next>frames_) return Fail(error,"invalid fire solver checkpoint state");
	if (!RISECBOR64::Encode(*t.Find("values"),supplement_,&error)) return false;
	FireRun::FireMediumStateSnapshot restoredMedium;
	if (const V* medium=t.Find("medium_state")) {
		if (!RestoreMediumStateRecord(*medium,restoredMedium,error)) return false;
		const auto& c=launch_.launchCase;
		if (restoredMedium.dimensions!=std::array<std::size_t,3>{{c.dimensions[0],c.dimensions[1],c.dimensions[2]}} ||
			restoredMedium.cellWidthM!=c.cellWidthM)
			return Fail(error,"fire checkpoint medium_state does not match the fire grid");
	}
	fs::path run;
	if (!RunDirectory(run,error)) return false;
	{
		std::ofstream out(run/restoreName,std::ios::binary|std::ios::trunc);
		out.write(reinterpret_cast<const char*>(checkpoint.data()),static_cast<std::streamsize>(fireBytes));
		out.close();
		if (!out) return Fail(error,"cannot stage the fire checkpoint for the driver");
	}
	next_=static_cast<std::int64_t>(next); time_=time; steps_=steps; finished_=false;
	if (!PrepareLaunch(false,error)) {
		std::error_code ignored;
		fs::remove(run/restoreName,ignored);
		return false;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	coupling_.mediumState=std::move(restoredMedium);
	restored_=true;
	phase_=Phase::Ready;
	return true;
}

// Driver thread, after every accepted step.  Parks at every published frame
// and, on a stop request, at the next step that is not the last.
bool FireSolver::OnStep(const FireRun::FireRunStepRendezvous& step)
{
	std::unique_lock<std::mutex> lock(mutex_);
	time_=step.simulationTimeS;
	steps_=step.acceptedSteps;
	if (step.values) {
		pilotJ_=step.values->pilotEnergyJ;
		heatJ_=step.values->runHeatReleaseJ;
		if (!energySeen_ || heatJ_<windowHeatJ_) {   // first step, or a resume restarted the heat sum
			energySeen_=true; windowTime_=time_; windowPilotJ_=pilotJ_; windowHeatJ_=heatJ_;
		} else if (time_-windowTime_>=capstoneCadenceS) {
			const double span=time_-windowTime_, pilotW=(pilotJ_-windowPilotJ_)/span, heatW=(heatJ_-windowHeatJ_)/span;
			std::ostringstream detail;
			detail<<std::fixed<<std::setprecision(1);
			if (pilotW>0.0) {
				detail<<"; pilot "<<pilotW/1000.0<<" kW";
				if (heatW>0.0) detail<<" = "<<std::setprecision(0)<<100.0*pilotW/heatW<<"% of the fire's "
					<<std::setprecision(1)<<heatW/1000.0<<" kW";
				detail<<" (last "<<std::setprecision(3)<<span<<" s; "<<std::setprecision(0)<<pilotJ_/1000.0<<
					" kJ in all; not from the fuel)";
			} else if (sustainedPilot_) detail<<"; pilot off";
			pilotDetail_=detail.str();
			windowTime_=time_; windowPilotJ_=pilotJ_; windowHeatJ_=heatJ_;
		}
	}
	if (abandon_) return false;
	// Rebuilding from the seed recreates the legacy file. The cache already owns this frame.
	const bool frameToPublish=step.framePublished && !(step.acceptedSteps==0 && next_==1);
	if (!frameToPublish && !step.macroBoundaryReached && !(stop_.load() && !step.lastStep)) return true;
	parked_=&step;
	parkedFrame_=frameToPublish;
	parkedMacroBoundary_=step.macroBoundaryReached;
	parkedLastStep_=step.lastStep;
	parkedFrameIndex_=step.frameIndex;
	phase_=Phase::Parked;
	wake_.notify_all();
	wake_.wait(lock,[&]{ return release_ || abandon_; });
	release_=false;
	parked_=nullptr;
	parkedFrame_=false;
	parkedMacroBoundary_=false;
	parkedLastStep_=false;
	if (phase_==Phase::Parked) phase_=Phase::Running;
	return !abandon_;
}

bool FireSolver::LaunchThread(std::string& error)
{
	body_=[this]{
		const double cadence=capstone_.frameCadenceS;
		// The runner drives this run synchronously on the driver thread.
		auto result=runner_->Run(launch_,targetS_,1.0/cadence,tier_,
			capstone_.poolDiameterM,capstone_.heatReleaseRateKW);
		std::lock_guard<std::mutex> lock(mutex_);
		returned_=std::move(result);
		phase_=Phase::Returned;
		wake_.notify_all();
	};
	wallStart_=std::chrono::steady_clock::now();
#if defined(_WIN32)
	const std::uintptr_t handle=_beginthreadex(nullptr,static_cast<unsigned>(driverStackBytes),FireSolverThreadEntry,
		&body_,STACK_SIZE_PARAM_IS_A_RESERVATION,nullptr);
	if (handle==0u) return Fail(error,"cannot start the fire driver thread");
	thread_=reinterpret_cast<HANDLE>(handle);
#else
	pthread_attr_t attributes;
	if (pthread_attr_init(&attributes)!=0) return Fail(error,"cannot create the fire driver thread");
	pthread_attr_setstacksize(&attributes,driverStackBytes);
	const int rc=pthread_create(&thread_,&attributes,FireSolverThreadEntry,&body_);
	pthread_attr_destroy(&attributes);
	if (rc!=0) return Fail(error,"cannot start the fire driver thread");
#endif
	threadStarted_=true;
	return true;
}

// Version 6: the native frame is built from the solver fields the parked
// driver holds (FireRun::BuildProductionTemporalGridFrame), with no OpenVDB.
// Where the legacy export is also written, its import must equal the native
// frame bit for bit: the version-5 identity, checked on every frame.
bool FireSolver::PublishFrame(std::uint64_t index,std::uint64_t steps,const FireRun::FireRunStepRendezvous& step,
	IFrameSink& sink,std::uint64_t& publishedOutputs,std::string& error)
{
	publishedOutputs=0u;
	const std::string frame="frame "+std::to_string(index)+": ";
	if (!step.values) return Fail(error,frame+"the driver published no frame fields");
	const double time=step.simulationTimeS;
	if (!std::isfinite(time)) return Fail(error,frame+"the frame time is not finite");
	GridFrame grid;
	const std::size_t frameBudget = SimulationGridCodecBudget();
	Bytes payload,receipt;
	if (!FireRun::BuildProductionTemporalGridFrame(*step.values,template_.Channels(),grid,error) ||
		!EncodeGrid(grid,frameBudget,payload,error))
		return Fail(error,frame+error);
	if (launch_.persistence.legacyFrameExport) {
		std::ostringstream stem;
		stem<<"frame_"<<std::setw(5)<<std::setfill('0')<<index;
		double legacyTime=0;
		std::string digest;
		{
			std::ifstream record(side_/"checkpoints"/(stem.str()+".time"));
			if (!(record>>legacyTime>>digest) || digest.size()!=64)
				return Fail(error,frame+"legacy frame record missing for "+stem.str());
		}
		GridFrame legacy;
		Bytes legacyPayload;
		if (!template_.LoadVDBFileGrid((side_/"checkpoints"/(stem.str()+".vdb")).string(),digest,legacy,error) ||
			!EncodeGrid(legacy,frameBudget,legacyPayload,error))
			return Fail(error,frame+"legacy import failed: "+error);
		if (legacyPayload!=payload || legacyTime!=time)
			return Fail(error,frame+"the native frame differs from the import of its legacy OpenVDB frame");
	}
	if (!RISECBOR64::Encode(V::MapValue({{"accepted_step",V::Unsigned(steps)},
			{"format",V::String(Implementation::FireMethaneFrameReceiptFormatV2)},
			{"grid_sha256",V::String(RISECBOR64::SHA256Hex(payload))}}),receipt,&error))
		return Fail(error,frame+error);
	if (!sink.Publish(static_cast<std::int64_t>(index),"volume",time,
		std::make_shared<const Bytes>(std::move(payload)),receipt,error)) return false;
	++publishedOutputs;
	if (charBedConfig_.enabled) {
		Bytes bedPayload;
		if (!EncodeCharBedGrid(*step.values,bedPayload,error)) return Fail(error,frame+error);
		if (!sink.Publish(static_cast<std::int64_t>(index),"bed",time,
			std::make_shared<const Bytes>(std::move(bedPayload)),{},error)) return false;
		++publishedOutputs;
	}
	return true;
}

bool FireSolver::OfferMediumState(IPortExchange* ports,double atTime,std::string& error)
{
	if (!ports) return true;
	auto payload=std::make_shared<Bytes>();
	if (!EncodeMediumStateGrid(coupling_.mediumState,mediumBackground_,*payload,error)) return false;
	return ports->Offer("medium_state",atTime,std::move(payload),error);
}

bool FireSolver::Advance(const AdvanceRequest& request,IFrameSink& sink,IPortExchange* ports,IProgress* progress,
	AdvanceResult& result,std::string& error)
{
	const bool macro=request.mode==AdvanceRequest::Mode::MacroStep;
	if (!macro && request.mode!=AdvanceRequest::Mode::NextOutput)
		return Fail(error,"unsupported fire solver advance mode");
	std::unique_lock<std::mutex> lock(mutex_);
	result=AdvanceResult();
	if (phase_==Phase::Finished) {
		result.status=AdvanceResult::Status::Finished;
		result.position=PositionLocked();
		if (macro && ports && !coupling_.mediumState.temperatureK.empty()) {
			const double offerTime=time_;
			lock.unlock();
			std::string why;
			const bool offered=OfferMediumState(ports,offerTime,why);
			lock.lock();
			if (!offered) return Fail(error,why);
		}
		return true;
	}
	if (phase_!=Phase::Ready && phase_!=Phase::Parked) return Fail(error,"Advance needs Start or Restore (or follows a failure)");
	if (macro && (!std::isfinite(request.macroEnd) || request.macroEnd<time_-1.0e-12))
		return Fail(error,"fire macro step end time must be finite and >= current time");
	if (side_.empty() && runner_) runner_->TouchScratch();   // a long run's private directory is never "stale"
	// RequestStop is sticky: a request made between calls stops this one; it
	// is cleared only where an Advance returns Stopped (below).
	auto failed=[&](const std::string& message) { phase_=Phase::Failed; return Fail(error,message); };

	if (macro) {
		const double clampedEnd=std::min(request.macroEnd,endS_);
		if (phase_==Phase::Parked && clampedEnd<=time_+1.0e-12) {
			const double offerTime=time_;
			lock.unlock();
			std::string why;
			const bool offered=OfferMediumState(ports,offerTime,why);
			lock.lock();
			if (!offered) return failed(why);
			result.status=AdvanceResult::Status::Advanced;
			result.position=PositionLocked();
			return true;
		}
		coupling_.wetCompanionEnabled=CompanionEnabled();
		coupling_.charBedConfig=charBedConfig_;
		coupling_.couplingVeto=false;
		coupling_.macroControl=true;
		coupling_.macroEndTimeS=clampedEnd;
		coupling_.interphase.Clear();
		coupling_.bedDeposition.Clear();
		if (ports && clampedEnd>time_) {
			const double acceptTime=time_;
			const auto dims=launch_.launchCase.dimensions;
			const double dx=launch_.launchCase.cellWidthM;
			const bool bedEnabled=charBedConfig_.enabled;
			lock.unlock();
			std::shared_ptr<const Bytes> bytes;
			std::string why;
			const PortStatus status=ports->Accept("continuum_sources",acceptTime,bytes,why);
			bool decoded=true;
			FireSim::FireWetInterphaseInput accepted;
			if (status==PortStatus::Failed) {
				decoded=false;
			} else if (status==PortStatus::Ready) {
				if (!bytes) { decoded=false; why="continuum_sources offered a null payload"; }
				else decoded=DecodeContinuumSourcesGrid(*bytes,dims,dx,accepted,why);
			}
			FireSim::FireBedDepositionInput acceptedBed;
			if (decoded && bedEnabled) {
				std::shared_ptr<const Bytes> bedBytes;
				const PortStatus bedStatus=ports->Accept("bed_deposition",acceptTime,bedBytes,why);
				if (bedStatus==PortStatus::Failed) {
					decoded=false;
				} else if (bedStatus==PortStatus::Ready) {
					if (!bedBytes) { decoded=false; why="bed_deposition offered a null payload"; }
					else decoded=DecodeBedDepositionGrid(*bedBytes,dims,dx,acceptedBed,why);
				}
			}
			lock.lock();
			if (!decoded) return failed(why);
			// V2 carries water vapour and H2O(l) in its own state: its ports feed the authority.
			if (!wetCompanion_ && !charBedConfig_.enabled && !manifoldV2_ && accepted.HasAnySource())
				return failed("fire.methane received nonzero continuum_sources without wet_companion TRUE");
			coupling_.interphase=std::move(accepted);
			coupling_.bedDeposition=std::move(acceptedBed);
		}
	} else {
		coupling_.wetCompanionEnabled=CompanionEnabled();
		coupling_.charBedConfig=charBedConfig_;
		coupling_.macroControl=false;
		coupling_.macroEndTimeS=0.0;
		coupling_.interphase.Clear();
		coupling_.bedDeposition.Clear();
		coupling_.couplingVeto=false;
	}

	if (phase_==Phase::Ready) {
		launch_.persistence.coupling=(macro || wetCompanion_ || charBedConfig_.enabled || manifoldV2_) ? &coupling_ : nullptr;
		phase_=Phase::Running;
		lock.unlock();
		std::string why;
		const bool launched=LaunchThread(why);
		lock.lock();
		if (!launched) return failed(why);
	} else {
		release_=true;
		phase_=Phase::Running;
		wake_.notify_all();
	}
	for (;;) {
		wake_.wait_for(lock,std::chrono::milliseconds(250),[&]{ return phase_==Phase::Parked || phase_==Phase::Returned; });
		if (phase_==Phase::Running) {
			if (progress) {
				std::ostringstream detail;
				detail<<"accepted step "<<steps_<<", t="<<std::setprecision(6)<<time_<<" s, frame "<<next_<<"/"<<frames_
					<<pilotDetail_;
				const double now=time_;
				lock.unlock();
				const bool go=progress->Report(now,endS_,detail.str());
				lock.lock();
				if (!go) stop_.store(true);
			}
			continue;
		}
		if (phase_==Phase::Parked) {
			if (!parkedFrame_ && !parkedMacroBoundary_) {
				stop_.store(false); // the stop request is consumed here
				result.status=AdvanceResult::Status::Stopped;
				result.position=PositionLocked();
				return true;
			}
			const bool atMacro=parkedMacroBoundary_;
			const bool atLast=parkedLastStep_;
			if (parkedFrame_) {
				const std::uint64_t index=parkedFrameIndex_, steps=steps_;
				if (index!=static_cast<std::uint64_t>(next_) || index>=frames_)
					return failed("the fire run published frame "+std::to_string(index)+" where frame "+std::to_string(next_)+
						" of "+std::to_string(frames_)+" was due (an end time just before a frame time can produce one "
						"frame past the window)");
				// The driver stays blocked in OnStep until released: its step and fields may be read unlocked.
				const auto* step=static_cast<const FireRun::FireRunStepRendezvous*>(parked_);
				lock.unlock();
				std::string why;
				std::uint64_t publishedCount=0u;
				const bool published=PublishFrame(index,steps,*step,sink,publishedCount,why);
				lock.lock();
				if (!published) return failed(why);
				parkedFrame_=false;
				next_=static_cast<std::int64_t>(index+1);
				result.framesPublished+=publishedCount;
			}
			if (macro) {
				if (atMacro && !atLast && static_cast<std::uint64_t>(next_)<frames_) {
					parkedMacroBoundary_=false;
					const double offerTime=time_;
					lock.unlock();
					std::string why;
					const bool offered=OfferMediumState(ports,offerTime,why);
					lock.lock();
					if (!offered) return failed(why);
					result.status=AdvanceResult::Status::Advanced;
					result.position=PositionLocked();
					return true;
				}
				if (atMacro && !atLast && static_cast<std::uint64_t>(next_)>=frames_ && time_<endS_) {
					parkedMacroBoundary_=false;
					const double offerTime=time_;
					lock.unlock();
					std::string why;
					const bool offered=OfferMediumState(ports,offerTime,why);
					lock.lock();
					if (!offered) return failed(why);
					result.status=AdvanceResult::Status::Advanced;
					result.position=PositionLocked();
					return true;
				}
				// Either intermediate frame inside the macro step, or atLast: release driver.
				release_=true;
				phase_=Phase::Running;
				wake_.notify_all();
				continue;
			}
			if (static_cast<std::uint64_t>(next_)<frames_) {
				result.status=AdvanceResult::Status::Advanced;
				result.position=PositionLocked();
				return true;
			}
			// Every frame is out: finish the window (statistics, final state).
			release_=true;
			phase_=Phase::Running;
			wake_.notify_all();
			continue;
		}
		// The driver returned.
		lock.unlock();
		WaitForDriverThread();
		lock.lock();
		threadStarted_=false;
		if (!returned_.succeeded) return failed("fire run failed: "+returned_.structuredError);
		if (static_cast<std::uint64_t>(next_)!=frames_)
			return failed("fire run ended after "+std::to_string(next_)+" of "+std::to_string(frames_)+" frames");
		if (launch_.persistence.legacyFrameExport) {
			const double wallS=std::chrono::duration<double>(std::chrono::steady_clock::now()-wallStart_).count();
			const int finished=FireRun::FinishProductionTemporalRun(capstone_,launch_,returned_,wallS);
			if (finished!=0) return failed("legacy export finish failed with code "+std::to_string(finished));
		}
		time_=returned_.simulatedTimeS;
		finished_=true;
		phase_=Phase::Finished;
		if (macro && ports && !coupling_.mediumState.temperatureK.empty()) {
			const double offerTime=time_;
			lock.unlock();
			std::string why;
			const bool offered=OfferMediumState(ports,offerTime,why);
			lock.lock();
			if (!offered) return failed(why);
		}
		result.status=AdvanceResult::Status::Finished;
		result.position=PositionLocked();
		return true;
	}
}

bool FireSolver::AppendTrailer(Bytes& state,const char* kind,const V& values,std::uint64_t fireBytes,
	std::string& error) const
{
	Bytes trailer;
	V::Members members={{"configuration",V::String(ConfigurationDigest())},
		{"fire_sha256",V::String(RISECBOR64::SHA256Hex(state.data(),static_cast<std::size_t>(fireBytes)))},
		{"fire_size",V::Unsigned(fireBytes)},{"format",V::String(checkpointFormat)},
		{"next",V::Unsigned(static_cast<std::uint64_t>(next_))},{"state",V::String(kind)},{"steps",V::Unsigned(steps_)},
		{"time",V::Float(time_)},{"values",values}};
	// Coupled runs: the offered medium_state survives a disk checkpoint (absent on uncoupled runs).
	if (std::string(kind)=="running" && !coupling_.mediumState.temperatureK.empty())
		members.emplace_back("medium_state",MediumStateRecord(coupling_.mediumState));
	if (!RISECBOR64::Encode(V::MapValue(members),trailer,&error)) return false;
	state.insert(state.end(),trailer.begin(),trailer.end());
	for (unsigned i=0;i<8;++i) state.push_back(static_cast<unsigned char>(std::uint64_t(trailer.size())>>(8*i)));
	state.insert(state.end(),checkpointMagic,checkpointMagic+8);
	return true;
}

bool FireSolver::Checkpoint(Bytes& state,std::string& error)
{
	std::lock_guard<std::mutex> lock(mutex_);
	state.clear();
	if ((phase_==Phase::Ready && !restored_) || (phase_==Phase::Parked && steps_==0))
		return AppendTrailer(state,"initial",V::MapValue({}),0,error);
	if (phase_==Phase::Ready) {
		// Restored but not advanced yet: the staged bytes are the state.
		fs::path run;
		if (!RunDirectory(run,error)) return false;
		std::ifstream in(run/restoreName,std::ios::binary);
		state.assign(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());
		V supplement;
		if (state.empty() || !RISECBOR64::DecodeCanonical(supplement_,supplement,&error))
			return Fail(error,"restored fire state is no longer staged");
		const auto size=state.size();
		return AppendTrailer(state,"running",supplement,size,error);
	}
	if (phase_!=Phase::Parked || !parked_) return Fail(error,"fire checkpoint is valid only between Advance calls");
	// The driver thread is blocked in OnStep: its state may be read here.
	const auto* step=static_cast<const FireRun::FireRunStepRendezvous*>(parked_);
	const V supplement=SaveSupplement(*step->values);
	if (!(*step->checkpoint)(state,error)) return Fail(error,"fire checkpoint failed: "+error);
	const auto size=state.size();
	return AppendTrailer(state,"running",supplement,size,error);
}

bool FireSolver::SaveState(std::shared_ptr<const SolverStateToken>& token,std::string& error)
{
	auto saved=std::make_shared<FireStateToken>();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (phase_==Phase::Unconfigured || phase_==Phase::Configured || phase_==Phase::Failed)
			return Fail(error,"fire SaveState requires an active solver state");
		saved->owner=this;
		saved->revision=configRevision_;
		saved->mediumState=coupling_.mediumState;
		if (phase_==Phase::Finished) {
			saved->finished=true;
			token=std::move(saved);
			return true;
		}
	}
	if (!Checkpoint(saved->checkpoint,error)) return false;
	token=std::move(saved);
	return true;
}

bool FireSolver::RestoreState(const SolverStateToken& token,std::string& error)
{
	const auto* saved=dynamic_cast<const FireStateToken*>(&token);
	if (!saved || saved->owner!=this || saved->revision!=configRevision_)
		return Fail(error,"fire state token belongs to another solver or configuration");
	JoinThread();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		abandon_=false;
		release_=false;
		stop_.store(false);
		parked_=nullptr;
		parkedFrame_=false;
		parkedMacroBoundary_=false;
		parkedLastStep_=false;
		coupling_.couplingVeto=false;
		coupling_.interphase.Clear();
		coupling_.bedDeposition.Clear();
		coupling_.mediumState=saved->mediumState;
		if (saved->finished) {
			finished_=true;
			phase_=Phase::Finished;
			return true;
		}
		phase_=Phase::Configured;
	}
	if (side_.empty()) {
		fs::path run;
		if (RunDirectory(run,error)) {
			std::error_code ec;
			for (const auto& entry : fs::directory_iterator(run,ec)) fs::remove_all(entry.path(),ec);
		}
	}
	return Restore(saved->checkpoint,error);
}

void FireSolver::SetCouplingContext(const CouplingContext& context)
{
	std::lock_guard<std::mutex> lock(mutex_);
	couplingContext_=context;
	// A context set after Configure applies too: V2 follows the group's policy.
	coupling_.staggeredPolicy=!V2Implicit();
}

bool FireSolver::CouplingCarry(CouplingCarries& carries) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (!manifoldV2_ || !coupling_.carriesValid) return false;
	carries=CouplingCarries();
	carries.massKG=coupling_.carryMassKG;
	carries.enthalpyJ=coupling_.carryEnthalpyJ;
	carries.radiationJ=coupling_.carryRadiationJ;
	for (int axis=0;axis<3;++axis) carries.momentumKGMPerS[axis]=coupling_.carryMomentumKGMPerS[static_cast<std::size_t>(axis)];
	return true;
}

bool FireSolver::HasCouplingVeto() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	// Consistent with capabilities.couplingVeto: only a V2 run in an implicit group vetoes;
	// a staggered run banks every clip in its carries.
	return V2Implicit() && coupling_.couplingVeto;
}

SolverPosition FireSolver::Position() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return PositionLocked();
}

} // namespace

std::vector<FireSolverOptionInfo> FireSolverOptionInfos()
{
	std::vector<FireSolverOptionInfo> out;
	for (const auto& o : Options())
		out.push_back({o.parameter,o.environment,o.kind==Kind::Flag ? "flag" : o.kind==Kind::Level ? "level" : "text",
			o.defaultText,o.maxLevel,o.valid});
	return out;
}

bool FireSolverOptionKeyedOnlyWhenSet(const std::string& parameter)
{
	return parameter=="pilot_duration" || parameter=="condensable_yield" ||
		parameter=="manifold" || parameter=="ambient_rh" || parameter=="ambient_temperature_k" ||
		parameter=="char_bed_bed_only" || parameter=="enclosure_skirt_m" || parameter=="wet_companion" ||
		parameter=="char_bed" || parameter=="char_bed_temperature_k" ||
		parameter=="char_bed_char_kg_m2" || parameter=="char_bed_water_kg_m2" ||
		parameter=="char_bed_emissivity" || parameter=="char_bed_convection_w_m2k" ||
		parameter=="char_bed_radius_m" || parameter=="char_bed_quench_burner" ||
		parameter=="char_bed_isothermal_init";
}

bool FireSolverIsPhase2Parameter(const std::string& parameter)
{
	return parameter=="wet_companion" || parameter=="char_bed" || parameter=="char_bed_isothermal_init" ||
		parameter=="char_bed_temperature_k" || parameter=="char_bed_char_kg_m2" ||
		parameter=="char_bed_water_kg_m2" || parameter=="char_bed_emissivity" ||
		parameter=="char_bed_convection_w_m2k" || parameter=="char_bed_radius_m" ||
		parameter=="char_bed_quench_burner";
}

bool FireSolverIsPhase3Parameter(const std::string& parameter)
{
	return parameter=="manifold" || parameter=="ambient_rh" || parameter=="ambient_temperature_k" ||
		parameter=="char_bed_bed_only";
}

bool FireSolverCanonicalPhase3Parameter(const std::string& parameter,const V& authored,V& canonical,bool& keep,
	std::string& error)
{
	keep=false;
	if (parameter=="char_bed_bed_only") {
		bool flag=false;
		if (authored.GetType()==V::Boolean) flag=authored.GetBoolean();
		else if (authored.GetType()==V::UnsignedInteger && authored.GetIntegerArgument()<=1u)
			flag=authored.GetIntegerArgument()!=0u;
		else if (authored.GetType()==V::Text) {
			const std::string& s=authored.GetText();
			if (s.empty() || s=="false" || s=="FALSE" || s=="0") flag=false;
			else if (s=="true" || s=="TRUE" || s=="1") flag=true;
			else return Fail(error,"parameter char_bed_bed_only must be boolean");
		} else return Fail(error,"parameter char_bed_bed_only must be boolean");
		keep=flag;
		if (keep) canonical=V::Bool(true);
		return true;
	}
	if (parameter=="manifold") {
		if (authored.GetType()!=V::Text || (authored.GetText()!="v1" && authored.GetText()!="v2"))
			return Fail(error,"parameter manifold must be \"v1\" or \"v2\"");
		keep=authored.GetText()=="v2";
		if (keep) canonical=V::String("v2");
		return true;
	}
	if (parameter=="ambient_temperature_k") {
		const char* range="parameter ambient_temperature_k must be a number in [250, 500] K";
		double value=0.0;
		if (authored.GetType()==V::Float64) value=authored.GetFloat();
		else if (authored.GetType()==V::UnsignedInteger) value=static_cast<double>(authored.GetIntegerArgument());
		else if (authored.GetType()==V::Text) {
			if (authored.GetText().empty()) return true;
			if (!ParseDouble(authored.GetText(),value)) return Fail(error,range);
		} else return Fail(error,range);
		if (!std::isfinite(value) || value<FireSolverAmbientTemperatureMinimumK || value>FireSolverAmbientTemperatureMaximumK)
			return Fail(error,range);
		keep=value!=FireSolverAmbientTemperatureDefaultK;
		if (keep) canonical=V::Float(value);
		return true;
	}
	if (parameter!="ambient_rh") return Fail(error,"parameter "+parameter+" is not a Phase 3 fire parameter");
	double value=0.0;
	if (authored.GetType()==V::Float64) value=authored.GetFloat();
	else if (authored.GetType()==V::UnsignedInteger) value=static_cast<double>(authored.GetIntegerArgument());
	else if (authored.GetType()==V::Text) {
		if (authored.GetText().empty()) return true;
		if (!ParseDouble(authored.GetText(),value)) return Fail(error,"parameter ambient_rh must be a number in [0, 1]");
	} else return Fail(error,"parameter ambient_rh must be a number in [0, 1]");
	if (!std::isfinite(value) || value<0.0 || value>1.0)
		return Fail(error,"parameter ambient_rh must be a number in [0, 1]");
	keep=value>0.0;
	if (keep) canonical=V::Float(value);
	return true;
}

bool FireSolverManifoldV2Available()
{
	// Phase 3a/3b: CPU V2 and Metal V2 paths are integrated; predictive stays refused.
	return true;
}

bool FireSolverAdmitManifoldCompanion(const bool manifoldV2,const bool wetCompanion,std::string& error)
{
	if (manifoldV2 && wetCompanion)
		return Fail(error,"parameter manifold v2 cannot be combined with wet_companion (the V2 manifold carries "
			"its water in the state; the wet companion is V1 only)");
	return true;
}

bool FireSolverAdmitManifold(bool manifoldV2,bool cpuBackend,double ambientRelativeHumidity,std::string& error)
{
	(void)cpuBackend;
	if (!std::isfinite(ambientRelativeHumidity) || ambientRelativeHumidity<0.0 || ambientRelativeHumidity>1.0)
		return Fail(error,"parameter ambient_rh must be a number in [0, 1]");
	if (ambientRelativeHumidity>0.0 && !manifoldV2)
		return Fail(error,"parameter ambient_rh > 0 requires manifold v2 (the V1 manifold carries no water mixture fraction)");
	if (manifoldV2 && !FireSolverManifoldV2Available())
		return Fail(error,"parameter manifold v2 is not available yet");
	return true;
}

bool FireSolverAdmitAmbientTemperature(const bool manifoldV2,const double ambientTemperatureK,
	const double ambientRelativeHumidity,const bool charBedIsothermalInit,const std::string& fuelId,std::string& error)
{
	const bool authored=ambientTemperatureK!=FireSolverAmbientTemperatureDefaultK;
	if (authored && !manifoldV2)
		return Fail(error,"parameter ambient_temperature_k other than 300 requires manifold v2 (the V1 case keeps "
			"the record's 300 K ambient)");
	if (manifoldV2 && charBedIsothermalInit)
		return Fail(error,"parameter char_bed_isothermal_init is V1 only (it needs the inert plume); with manifold "
			"v2 the char bed replaces the burner, and ambient_temperature_k sets the gas temperature");
	// The start ambient the run will build (BuildFireRunRepresentedAmbientV2: the record-curve
	// saturation pressure, x_H2O = rh p_sat(T) / p0 < 1, the V2 record domain, the binary32
	// tuple's inversion and undersaturation), so a pair the run would refuse at start is
	// refused here.
	if (manifoldV2) {
		const FireSimulationMethaneRecord* fuelV2=FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelId);
		if (!fuelV2) return Fail(error,"parameter manifold v2 has no V2 record for fuel "+fuelId);
		FireRun::FireRunStateV2 ambient;
		std::array<double,FireManifoldV2::ComponentCount> represented{};
		double representedT=0.0, minK=0.0, maxK=0.0;
		FireCase::AcceptedTemperatureBracket(*fuelV2,0.0,minK,maxK);
		std::string why;
		if (!FireRun::BuildFireRunRepresentedAmbientV2(*fuelV2,ambientTemperatureK,ambientRelativeHumidity,minK,maxK,
			ambient,represented,representedT,&why))
			return Fail(error,"parameters ambient_temperature_k and ambient_rh do not make an admissible humid ambient: "+why);
	}
	return true;
}

bool FireSolverMediumStateBackground(const bool manifoldV2,const std::string& fuelId,const double ambientTemperatureK,
	const double ambientRelativeHumidity,FireMediumStateBackground& background,std::string& error)
{
	background=FireMediumStateBackground();
	if (!manifoldV2 || (ambientTemperatureK==FireSolverAmbientTemperatureDefaultK && ambientRelativeHumidity==0.0))
		return true;
	const FireSimulationMethaneRecord* fuel=FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelId);
	if (!fuel) return Fail(error,"medium_state background: no V2 record for fuel "+fuelId);
	FireRun::FireRunStateV2 ambient;
	std::array<double,FireManifoldV2::ComponentCount> represented{};
	double representedT=0.0, minK=0.0, maxK=0.0;
	FireCase::AcceptedTemperatureBracket(*fuel,0.0,minK,maxK);
	std::string why;
	if (!FireRun::BuildFireRunRepresentedAmbientV2(*fuel,ambientTemperatureK,ambientRelativeHumidity,minK,maxK,
		ambient,represented,representedT,&why)) return Fail(error,"medium_state background: "+why);
	// The six gas constituents of the represented tuple, as the per-cell capture reads them.
	const std::size_t gasSpecies=FireManifoldV2::GasEnd-FireManifoldV2::GasBegin;
	const std::vector<std::string>& order=fuel->SpeciesOrder();
	double gas=0.0;
	for (std::size_t s=0u;s<gasSpecies;++s) gas+=std::max(0.0,represented[FireManifoldV2::GasBegin+s]);
	if (!(gas>0.0)) return Fail(error,"medium_state background: the ambient has no gas");
	std::array<double,FireManifoldV2::SpeciesCount> fractions{};
	double moles=0.0;
	for (std::size_t s=0u;s<gasSpecies;++s) {
		const FireThermochemistrySpecies* species=fuel->FindSpecies(order[s].c_str());
		if (!species || !(species->molecularWeightKGPerKMol>0.0))
			return Fail(error,"medium_state background: species weight missing");
		fractions[s]=std::max(0.0,represented[FireManifoldV2::GasBegin+s])/gas;
		moles+=fractions[s]/species->molecularWeightKGPerKMol;
	}
	double mu=0.0, k=0.0;
	if (!FireRun::FireMediumStateTransportProperties(FireSimulationTransportRecord::ForFuel(*fuel),*fuel,
		fractions.data(),gasSpecies,ambientTemperatureK,mu,k,why))
		return Fail(error,"medium_state background: "+why);
	const double t=ambientTemperatureK;
	background.temperatureK=static_cast<float>(t);
	background.radiationGWPerM2=static_cast<float>(4.0*5.670374419e-8*t*t*t*t);
	background.molarMassKGPerKMol=static_cast<float>(1.0/moles);
	background.conductivityWPerMK=static_cast<float>(k);
	background.viscosityPaS=static_cast<float>(mu);
	background.densityKGPerM3=static_cast<float>(gas);
	return true;
}

bool FireSolverAdmitCharBedBedOnly(const bool manifoldV2,const bool charBed,const bool charBedBedOnly,std::string& error)
{
	if (!charBedBedOnly) return true;
	if (!manifoldV2)
		return Fail(error,"parameter char_bed_bed_only requires manifold v2");
	if (!charBed)
		return Fail(error,"parameter char_bed_bed_only requires char_bed TRUE");
	return true;
}

bool FireSolverAdmitBedOnlyPilot(const bool manifoldV2,const bool charBedBedOnly,const bool pilotDuration,std::string& error)
{
	if (manifoldV2 && charBedBedOnly && pilotDuration)
		return Fail(error,"pilot_duration has no effect on the bed-only V2 case (the char bed replaces the burner; "
			"it has no pilot)");
	return true;
}

bool FireSolverCanonicalPhase2Parameter(const std::string& parameter,const V& authored,V& canonical,bool& keep,
	std::string& error)
{
	keep=false;
	if (!FireSolverIsPhase2Parameter(parameter)) return Fail(error,"parameter "+parameter+" is not a Phase 2 fire parameter");
	if (parameter=="wet_companion" || parameter=="char_bed" || parameter=="char_bed_isothermal_init" ||
		parameter=="char_bed_quench_burner") {
		bool on=false;
		if (authored.GetType()==V::Boolean) on=authored.GetBoolean();
		else if (authored.GetType()==V::UnsignedInteger && authored.GetIntegerArgument()<=1) on=authored.GetIntegerArgument()==1;
		else return Fail(error,"parameter "+parameter+" must be true or false");
		keep=on;
		if (on) canonical=V::Bool(true);
		return true;
	}
	double value=0.0;
	if (authored.GetType()==V::Text) {
		if (authored.GetText().empty()) return true;
		if (!ParseDouble(authored.GetText(),value)) return Fail(error,"parameter "+parameter+" must be a finite number");
	} else if (authored.GetType()==V::Float64) {
		value=authored.GetFloat();
	} else if (authored.GetType()==V::UnsignedInteger) {
		value=static_cast<double>(authored.GetIntegerArgument());
	} else {
		return Fail(error,"parameter "+parameter+" must be a finite number");
	}
	if (!std::isfinite(value)) return Fail(error,"parameter "+parameter+" must be a finite number");
	keep=true;
	canonical=V::String(ShortestText(value));
	return true;
}

bool FireFuelPoolCaseSupported(const std::string& fuelId, double poolDiameterM, double heatReleaseRateKW,
	std::string& error)
{
	if (fuelId.empty() || !FireSimulationMethaneRecord::FindPhysicalFuelById(fuelId))
		return Fail(error,"parameter fuel must be \"methane\", \"propane\", or \"wood\"");
	if (!std::isfinite(poolDiameterM))
		return Fail(error,"parameter pool_diameter_m must be a finite number");
	if (!std::isfinite(heatReleaseRateKW))
		return Fail(error,"parameter heat_release_rate_kw must be a finite number");
	if (fuelId=="methane") {
		if (poolDiameterM!=0.30)
			return Fail(error,"parameter pool_diameter_m: only the certified 0.30 m pool is supported for methane");
		if (heatReleaseRateKW!=33.0)
			return Fail(error,"parameter heat_release_rate_kw: only the certified 33 kW fire is supported for methane");
		return true;
	}
	if (fuelId=="propane") {
		const bool standardCase = (poolDiameterM==0.30 && heatReleaseRateKW==33.0);
		const bool nist37Case = (poolDiameterM==0.37 &&
			(heatReleaseRateKW==20.7 || heatReleaseRateKW==34.4 || heatReleaseRateKW==50.1));
		if (!standardCase && !nist37Case)
			return Fail(error,"parameter pool_diameter_m / heat_release_rate_kw for propane: supported pairs are "
				"(0.30 m, 33 kW) or NIST TN 2162r1 (0.37 m, 20.7 / 34.4 / 50.1 kW)");
		return true;
	}
	if (fuelId=="wood") {
		const bool standardCase = (poolDiameterM==0.30 && heatReleaseRateKW==33.0);
		const bool nist37Case = (poolDiameterM==0.37 && heatReleaseRateKW==34.4);
		const bool crib40Case = (poolDiameterM==0.40 && heatReleaseRateKW==50.0);
		if (!standardCase && !nist37Case && !crib40Case)
			return Fail(error,"parameter pool_diameter_m / heat_release_rate_kw for wood: supported pairs are "
				"(0.30 m, 33 kW), (0.37 m, 34.4 kW), or (0.40 m, 50 kW)");
		return true;
	}
	return Fail(error,"parameter fuel must be \"methane\", \"propane\", or \"wood\"");
}

bool ResolveFireSootDefaults(FireSootOptionResolution& r)
{
	const FireSimulationMethaneRecord* pFuel=r.fuelId.empty()
		? &FireSimulationMethaneRecord::PhysicalV1()
		: FireSimulationMethaneRecord::FindPhysicalFuelById(r.fuelId);
	if (!pFuel) return false;
	const FireSimulationMethaneRecord& fuel=*pFuel;
	const std::string defaultLsp=ShortestText(fuel.DefaultSootLspPrefactorM3PerKGS());
	const std::string defaultDp=ShortestText(fuel.DefaultSootLtbDiameterNM());

	if (!r.hasSootRadiativeFractionCap)
		r.sootRadiativeFractionCap=(r.inertPlume || r.manifoldV2) ? "off" : "0.45";
	const bool radCapOff=r.sootRadiativeFractionCap.empty() || r.sootRadiativeFractionCap=="off";

	if (!r.hasSootSelfAbsorption)
		r.sootSelfAbsorption=(r.inertPlume || radCapOff) ? 0u : 2u;

	if (!r.hasSootLspPrefactor) {
		const bool fallbackOff=r.inertPlume || r.sootSheetOxidation || r.nonzeroMethaneSootYield || radCapOff;
		r.sootLspPrefactor=fallbackOff ? "off" : defaultLsp;
	}
	const bool lspActive=!r.sootLspPrefactor.empty() && r.sootLspPrefactor!="off";

	if (!r.hasSootLtbMixingCap)
		r.sootLtbMixingCap=lspActive ? "1" : "";
	if (!r.hasSootLtbDiameterNM)
		r.sootLtbDiameterNM=lspActive ? defaultDp : "";
	return true;
}

bool FireSolverAdmitManifoldSoot(bool manifoldV2, const FireSootOptionResolution& soot,
	const std::string& floorEmissivity, std::string& error)
{
	if (!manifoldV2) return true;
	double floor=0.0;
	const bool floorOn=!floorEmissivity.empty() && floorEmissivity!="off" &&
		!(ParseDouble(floorEmissivity,floor) && floor==0.0);
	const bool radCapOn=!soot.sootRadiativeFractionCap.empty() && soot.sootRadiativeFractionCap!="off";
	if (soot.inertPlume || soot.sootSheetOxidation || floorOn || radCapOn || soot.sootSelfAbsorption!=0u)
		return Fail(error,"parameter manifold v2 cannot be combined with the V1-only inert_plume, floor_emissivity, "
			"soot_sheet_oxidation, soot_radiative_fraction_cap or soot_self_absorption (the 6-flux radiation "
			"and the V2 bed replace them)");
	return true;
}

bool RegisterFireSolver(std::string& error)
{
	static std::mutex once;
	static bool registered=false;
	std::lock_guard<std::mutex> hold(once);
	if (registered) return true;
	if (!RegisterSolver(Implementation::FireMethaneSolverId,[]{ return std::unique_ptr<ISimulationSolver>(new FireSolver()); },error))
		return false;
	registered=true;
	return true;
}

} }
