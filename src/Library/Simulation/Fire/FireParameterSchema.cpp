//////////////////////////////////////////////////////////////////////
//
//  FireParameterSchema.cpp - see FireParameterSchema.h
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireParameterSchema.h"
#include "FireSolver.h"
#include "../SimulationSolver.h"
#include "../../Utilities/FireSequence.h"
#include "../../Utilities/FireProductionForce.h"   // M5c: the owner working-set certificate
#include "FireCPUBackend.h"                          // M8b
#include "FireRunV2.h"                               // Phase 3b: V2 working-set estimate
#include "../../Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <cstdlib>

namespace RISE { namespace Simulation {
namespace {
using V = RISECBOR64::Value;

bool Fail(std::string& error, const std::string& message)
{
	error = message;
	return false;
}

bool Number(const V* v, double& x)
{
	if (!v) return false;
	if (v->GetType() == V::Float64) x = v->GetFloat();
	else if (v->GetType() == V::UnsignedInteger) x = static_cast<double>(v->GetIntegerArgument());
	else return false;
	return true;
}

bool IsSootClosureTextOption(const std::string& name)
{
	return name == "soot_lsp_prefactor" || name == "soot_ltb_mixing_cap" ||
		name == "soot_ltb_diameter_nm" || name == "soot_radiative_fraction_cap";
}

// Every default the schema states, made explicit.
bool Complete(const ParameterSchema& schema, const V& authored, V& completed, std::string& error)
{
	if (authored.GetType() != V::Map) return Fail(error, "fire parameters must be a map");
	// M8d: `backend` enters the key only as "cpu" (FireSolver::Configure omits "metal"): left
	// out, or stated as its default, it is not completed, so every existing fire scene keeps
	// its key (docs/SIMULATION_SOLVER_CONTRACT.md section 12.4).
	// pilot_duration enters it only when set (FireSolverOptionKeyedOnlyWhenSet), the same way.
	// Empty text on a soot closure option means "use the v5 default", matching FireSolver::Configure.
	V::Members m;
	for (const auto& member : authored.GetMap()) {
		if (member.first == "condensable_yield") {
			if (member.second.GetType() == V::Text) {
				const std::string& txt = member.second.GetText();
				char* end = nullptr;
				const double yv = txt.empty() ? 0.0 : std::strtod(txt.c_str(), &end);
				if (txt.empty() || txt == "off" || (end && *end == '\0' && yv == 0.0)) continue;
			}
		}
		if (member.first == "enclosure_skirt_m") {
			if (member.second.GetType() == V::Text) {
				const std::string& txt = member.second.GetText();
				char* end = nullptr;
				const double sv = txt.empty() ? 0.0 : std::strtod(txt.c_str(), &end);
				if (txt.empty() || txt == "off" || (end && *end == '\0' && sv == 0.0)) continue;
			}
		}
		// Phase 2 parameters take exactly the form FireSolver::Configure keys them in
		// (Bool(true) flags, shortest round-trip number text), so the predicted cache key
		// equals the configured one ("300.0" -> "300", Unsigned 1 -> Bool(true)).
		if (FireSolverIsPhase2Parameter(member.first)) {
			V canonical;
			bool keep = false;
			if (!FireSolverCanonicalPhase2Parameter(member.first, member.second, canonical, keep, error)) return false;
			if (keep) m.emplace_back(member.first, canonical);
			continue;
		}
		// Phase 3 (manifold, ambient_rh): the same single canonical form, keyed only
		// when non-default (manifold v2, ambient_rh > 0), so V1 scenes keep their keys.
		if (FireSolverIsPhase3Parameter(member.first)) {
			V canonical;
			bool keep = false;
			if (!FireSolverCanonicalPhase3Parameter(member.first, member.second, canonical, keep, error)) return false;
			if (keep) m.emplace_back(member.first, canonical);
			continue;
		}
		if (!(member.first == "backend" && member.second.GetType() == V::Text && member.second.GetText() == "metal") &&
			!(member.first == "fuel" && member.second.GetType() == V::Text && member.second.GetText() == "methane") &&
			!(FireSolverOptionKeyedOnlyWhenSet(member.first) && member.second.GetType() == V::Text &&
				member.second.GetText().empty()) &&
			!(IsSootClosureTextOption(member.first) && member.second.GetType() == V::Text &&
				member.second.GetText().empty()))
			m.push_back(member);
	}
	// Validate fuel and (pool_diameter_m, heat_release_rate_kw) pair before completing so
	// scene load and `rise-sim status` fail closed on unsupported combinations just like Configure.
	std::string fuelId = "methane";
	if (const V* v = authored.Find("fuel")) {
		if (v->GetType() != V::Text || v->GetText().empty() ||
			!FireSimulationMethaneRecord::FindPhysicalFuelById(v->GetText()))
			return Fail(error, "parameter fuel must be \"methane\", \"propane\", or \"wood\"");
		fuelId = v->GetText();
	}
	double diameter = 0.30, hrr = 33.0;
	if (const V* v = authored.Find("pool_diameter_m"); v && !Number(v, diameter))
		return Fail(error, "parameter pool_diameter_m must be a finite number");
	if (const V* v = authored.Find("heat_release_rate_kw"); v && !Number(v, hrr))
		return Fail(error, "parameter heat_release_rate_kw must be a finite number");
	if (!FireFuelPoolCaseSupported(fuelId, diameter, hrr, error)) return false;
	// Phase 3a admission, exactly as FireSolver::Configure refuses it.
	bool manifoldV2 = false;
	{
		double ambientRelativeHumidity = 0.0;
		double ambientTemperatureK = FireSolverAmbientTemperatureDefaultK;
		bool charBedBedOnly = false;
		for (const char* name : {"manifold", "ambient_rh", "ambient_temperature_k", "char_bed_bed_only"}) {
			const V* v = authored.Find(name);
			if (!v) continue;
			V canonical;
			bool keep = false;
			if (!FireSolverCanonicalPhase3Parameter(name, *v, canonical, keep, error)) return false;
			if (!keep) continue;
			if (std::string(name) == "manifold") manifoldV2 = true;
			else if (std::string(name) == "ambient_rh") ambientRelativeHumidity = canonical.GetFloat();
			else if (std::string(name) == "ambient_temperature_k") ambientTemperatureK = canonical.GetFloat();
			else charBedBedOnly = true;
		}
		bool isothermalInit = false;
		if (const V* v = authored.Find("char_bed_isothermal_init")) {
			V canonical;
			if (!FireSolverCanonicalPhase2Parameter("char_bed_isothermal_init", *v, canonical, isothermalInit, error))
				return false;
		}
		bool wetCompanion = false;
		if (const V* v = authored.Find("wet_companion")) {
			V canonical;
			if (!FireSolverCanonicalPhase2Parameter("wet_companion", *v, canonical, wetCompanion, error)) return false;
		}
		if (!FireSolverAdmitManifoldCompanion(manifoldV2, wetCompanion, error)) return false;
		const V* backend = authored.Find("backend");
		const bool cpu = backend && backend->GetType() == V::Text && backend->GetText() == "cpu";
		if (!FireSolverAdmitManifold(manifoldV2, cpu, ambientRelativeHumidity, error)) return false;
		if (!FireSolverAdmitAmbientTemperature(manifoldV2, ambientTemperatureK, ambientRelativeHumidity, isothermalInit,
			fuelId, error)) return false;
		bool charBed = false;
		if (const V* v = authored.Find("char_bed")) {
			V canonical;
			if (!FireSolverCanonicalPhase2Parameter("char_bed", *v, canonical, charBed, error)) return false;
		}
		if (!FireSolverAdmitCharBedBedOnly(manifoldV2, charBed, charBedBedOnly, error)) return false;
		bool quenchBurner = false;
		if (const V* v = authored.Find("char_bed_quench_burner")) {
			V canonical;
			if (!FireSolverCanonicalPhase2Parameter("char_bed_quench_burner", *v, canonical, quenchBurner, error))
				return false;
		}
		if (quenchBurner && (!charBed || !manifoldV2 || charBedBedOnly))
			return Fail(error, "parameter char_bed_quench_burner requires manifold v2, char_bed TRUE, and char_bed_bed_only FALSE");
		if (const V* v = authored.Find("char_bed_radius_m")) {
			V canonical;
			bool hasRadius = false;
			if (!FireSolverCanonicalPhase2Parameter("char_bed_radius_m", *v, canonical, hasRadius, error))
				return false;
			if (hasRadius) {
				if (!charBed) return Fail(error, "char_bed_* parameters require char_bed TRUE");
				const double rv = std::strtod(canonical.GetText().c_str(), nullptr);
				if (!std::isfinite(rv) || rv < 0.01 || rv > 50.0)
					return Fail(error, "parameter char_bed_radius_m must be in [0.01, 50]");
			}
		}
		const V* pilot = authored.Find("pilot_duration");
		const bool pilotSet = pilot && !(pilot->GetType() == V::Text && pilot->GetText().empty());
		if (!FireSolverAdmitBedOnlyPilot(manifoldV2, charBedBedOnly, pilotSet, error)) return false;
	}
	if (const V* v = authored.Find("condensable_yield"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		const std::string& txt = v->GetText();
		char* end = nullptr;
		const double yv = std::strtod(txt.c_str(), &end);
		const bool isOff = (txt == "off") || (end && *end == '\0' && yv == 0.0);
		if (!isOff) {
			if (!end || *end != '\0' || !std::isfinite(yv) || yv < 0.0 || yv > 0.10)
				return Fail(error, "parameter condensable_yield must be \"off\" or a number in [0, 0.10]");
			if (fuelId != "wood")
				return Fail(error, "parameter condensable_yield requires fuel \"wood\"");
			if (const V* inert = authored.Find("inert_plume"); inert && inert->GetType() == V::Boolean && inert->GetBoolean())
				return Fail(error, "parameter condensable_yield has no effect on the inert plume");
		}
	}
	if (const V* v = authored.Find("enclosure_skirt_m"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		const std::string& txt = v->GetText();
		char* end = nullptr;
		const double sv = std::strtod(txt.c_str(), &end);
		const bool isOff = (txt == "off") || (end && *end == '\0' && sv == 0.0);
		if (!isOff) {
			if (!end || *end != '\0' || !std::isfinite(sv) || !(sv > 0.0) || sv > 1.5)
				return Fail(error, "parameter enclosure_skirt_m must be \"off\" or a number in (0, 1.5]");
		}
	}

	// Resolve v5 soot-closure defaults with the exact same rule FireSolver::Configure uses.
	FireSootOptionResolution soot;
	soot.fuelId = fuelId;
	soot.manifoldV2 = manifoldV2;
	if (const V* v = authored.Find("inert_plume"); v && v->GetType() == V::Boolean)
		soot.inertPlume = v->GetBoolean();
	if (const V* v = authored.Find("soot_sheet_oxidation"); v && v->GetType() == V::Boolean)
		soot.sootSheetOxidation = v->GetBoolean();
	if (const V* v = authored.Find("methane_soot_yield"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		char* end = nullptr;
		const double y = std::strtod(v->GetText().c_str(), &end);
		soot.nonzeroMethaneSootYield = (!end || *end != '\0' || y != 0.0);
	}
	if (const V* v = authored.Find("soot_lsp_prefactor"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		soot.hasSootLspPrefactor = true; soot.sootLspPrefactor = v->GetText();
	}
	if (const V* v = authored.Find("soot_ltb_mixing_cap"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		soot.hasSootLtbMixingCap = true; soot.sootLtbMixingCap = v->GetText();
	}
	if (const V* v = authored.Find("soot_ltb_diameter_nm"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		soot.hasSootLtbDiameterNM = true; soot.sootLtbDiameterNM = v->GetText();
	}
	if (const V* v = authored.Find("soot_radiative_fraction_cap"); v && v->GetType() == V::Text && !v->GetText().empty()) {
		soot.hasSootRadiativeFractionCap = true; soot.sootRadiativeFractionCap = v->GetText();
	}
	if (const V* v = authored.Find("soot_self_absorption"); v && v->GetType() == V::UnsignedInteger) {
		soot.hasSootSelfAbsorption = true; soot.sootSelfAbsorption = v->GetIntegerArgument();
	}
	if (!ResolveFireSootDefaults(soot))
		return Fail(error, "parameter fuel must be \"methane\", \"propane\", or \"wood\"");
	{
		std::string floorEmissivity;
		if (const V* v = authored.Find("floor_emissivity"); v && v->GetType() == V::Text) floorEmissivity = v->GetText();
		if (!FireSolverAdmitManifoldSoot(manifoldV2, soot, floorEmissivity, error)) return false;
	}
	for (const auto& p : schema.parameters) {
		if (p.name == "backend" || p.name == "fuel" || p.name == "wet_companion" ||
			FireSolverOptionKeyedOnlyWhenSet(p.name)) continue;
		// Run control (workers): passed to Configure only when authored, never defaulted.
		if (!p.keyed) continue;
		if (p.name == "soot_lsp_prefactor") { if (!soot.hasSootLspPrefactor) m.emplace_back(p.name, V::String(soot.sootLspPrefactor)); continue; }
		if (p.name == "soot_ltb_mixing_cap") { if (!soot.hasSootLtbMixingCap) m.emplace_back(p.name, V::String(soot.sootLtbMixingCap)); continue; }
		if (p.name == "soot_ltb_diameter_nm") { if (!soot.hasSootLtbDiameterNM) m.emplace_back(p.name, V::String(soot.sootLtbDiameterNM)); continue; }
		if (p.name == "soot_radiative_fraction_cap") { if (!soot.hasSootRadiativeFractionCap) m.emplace_back(p.name, V::String(soot.sootRadiativeFractionCap)); continue; }
		if (p.name == "soot_self_absorption") { if (!soot.hasSootSelfAbsorption) m.emplace_back(p.name, V::Unsigned(soot.sootSelfAbsorption)); continue; }
		if (authored.Find(p.name)) continue;
		V value;
		if (SchemaDefaultValue(p, value)) m.emplace_back(p.name, value);
		else if (p.type == SchemaType::Text) m.emplace_back(p.name, V::String(""));   // unset: the library default
	}
	completed = V::MapValue(m);
	RISECBOR64::Bytes probe;
	return RISECBOR64::Encode(completed, probe, &error);
}

// What FireSolver::Configure returns for completed parameters: the same map,
// with the frame window the solver derives (frame_origin_s, end_time_s) taken
// from the cache's last bake when the scene does not state it.
bool Predict(const V& completed, const V* baked, V& effective, std::uint64_t& frames, std::string& error)
{
	// Run-control parameters (workers) never enter the effective parameters or the key.
	V::Members m;
	for (const auto& member : completed.GetMap()) {
		const SchemaParameter* parameter = FindSchemaParameter(FireParameterSchema(), member.first);
		if (!parameter || parameter->keyed) m.push_back(member);
	}
	for (const char* derived : {"frame_origin_s", "end_time_s"}) {
		if (completed.Find(derived)) continue;
		const V* b = baked ? baked->Find(derived) : nullptr;
		if (!b) return Fail(error, std::string(derived) + " is derived by the fire solver; state it, or bake once, "
			"for the scene to key this simulation");
		m.emplace_back(derived, *b);
	}
	effective = V::MapValue(m);
	double origin = 0, end = 0, cadence = 0;
	if (!Number(effective.Find("frame_origin_s"), origin) || !Number(effective.Find("end_time_s"), end) ||
		!Number(effective.Find("frame_cadence_s"), cadence) || !(cadence > 0))
		return Fail(error, "fire frame window is invalid");
	frames = 0;
	while (frames < (std::uint64_t(1) << 24) && origin + static_cast<double>(frames)*cadence <= end) ++frames;
	RISECBOR64::Bytes probe;
	return RISECBOR64::Encode(effective, probe, &error);
}

// M5c: the shared EOS bisection-prefix table, as FireProductionAdvectionMac.mm
// sizes it (EOSPrefixTableBytes): 24 levels certified, 10 in fast mode.
constexpr std::uint64_t EOSPrefixTableBytes(std::uint64_t nodes) { return (14u + nodes*8u)*4u*sizeof(float); }

// The unkeyed description fields a prediction can know: the time support
// Configure states (origin, cadence) and the estimates.
void DescribeUnkeyed(const V& effective, SolverDescription& d)
{
	double origin = 0, cadence = 0, tier = 8;
	if (Number(effective.Find("frame_origin_s"), origin) && Number(effective.Find("frame_cadence_s"), cadence) &&
		cadence > 0) {
		d.cache.startTime = origin;
		d.cache.interval = cadence;
	}
	Number(effective.Find("tier"), tier);
	const V* mode = effective.Find("mode");
	const bool fast = mode && mode->GetType() == V::Text && mode->GetText() == "fast";
	const V* backend = effective.Find("backend");
	const bool cpu = backend && backend->GetType() == V::Text && backend->GetText() == "cpu";
	const V* manifold = effective.Find("manifold");
	const bool manifoldV2 = manifold && manifold->GetType() == V::Text && manifold->GetText() == "v2";
	FireEstimateCapabilities(tier, fast, {{0, 0, 0}}, d.capabilities, cpu, manifoldV2);
}

ParameterSchema Build()
{
	ParameterSchema s;
	s.solverId = Implementation::FireMethaneSolverId;
	s.solverVersion = Implementation::FireMethaneSolverVersion;
	s.summary = "A methane, propane, or dry flaming wood fire simulated by the fire.methane solver (default: "
		"methane 0.30 m pool at 33 kW; propane also supports NIST TN 2162r1 0.37 m at 20.7 / 34.4 / 50.1 kW; "
		"wood supports 0.30 m / 33 kW, 0.37 m / 34.4 kW, or 0.40 m / 50 kW; Metal, or the "
		"experimental CPU backend with `backend cpu`; baked by `rise-sim bake <scene>`, never live).  Publishes `volume` "
		"(grid.v1: carbon, temperature and the chemistry channels a fire_medium binds).  Parameters and the "
		"historical RISE_FIRE_* run settings they set: docs/SIMULATION_SOLVER_CONTRACT.md.  The fire library "
		"never reads the process environment, so only the scene's parameters shape its fire.";
	auto P = [&s](const char* name, SchemaType type, const char* def, const char* units, const std::string& doc)
		-> SchemaParameter& {
		s.parameters.emplace_back();
		SchemaParameter& p = s.parameters.back();
		p.name = name; p.type = type; p.defaultText = def; p.units = units; p.doc = doc;
		return p;
	};
	auto range = [](SchemaParameter& p, double lo, double hi) { p.hasRange = true; p.minimum = lo; p.maximum = hi; };
	{ auto& p = P("tier", SchemaType::Count, "8", "", "Resolution tier: 6, 8 or 10 (the capstone tiers)"); range(p, 6, 10); }
	{ auto& p = P("frame_cadence_s", SchemaType::Real, "0.0625", "s", "Output frame cadence (only 0.0625)"); range(p, 0.0625, 0.0625); }
	P("frame_origin_s", SchemaType::Real, "", "s", "Frame clock origin, in fire time (default: the statistics start, "
		"5 flow-through times, derived by the solver)");
	P("end_time_s", SchemaType::Real, "", "s", "Absolute end of the window, in fire time (default: the window target, "
		"derived by the solver); shorter = a bounded window");
	{ auto& p = P("pool_diameter_m", SchemaType::Real, "0.3", "m",
		"Pool/bed diameter (0.30 m for methane; 0.30 m or 0.37 m for propane; 0.30 m, 0.37 m, or 0.40 m for wood)");
	  range(p, 0.3, 0.4); }
	{ auto& p = P("heat_release_rate_kw", SchemaType::Real, "33", "kW",
		"Heat release rate (33 kW for methane; 33 kW at 0.30 m or 20.7 / 34.4 / 50.1 kW at 0.37 m for propane; "
		"33 kW at 0.30 m, 34.4 kW at 0.37 m, or 50 kW at 0.40 m for wood)");
	  range(p, 20.7, 50.1); }
	{ auto& p = P("fuel", SchemaType::Enum, "methane", "",
		"Gaseous/volatile fuel: methane (default, CH4), propane (C3H8), or wood (Stage W1 dry flaming wood "
		"pyrolysis volatiles surrogate WOOD_VOL at T_inj=623.15 K, pinned NASA CEA + Cantera 3.1.0, preview_only). "
		"Enters the cache key only when non-default");
	  p.values = {"methane", "propane", "wood"}; }
	{ auto& p = P("mode", SchemaType::Enum, "certified", "", "certified (bit-reproducible) or fast (r275 uncertified fast mode)");
	  p.values = {"certified", "fast"}; }
	// M8d: scene selection of the backend; keyed only when cpu (Complete above).
	{ auto& p = P("backend", SchemaType::Enum, "metal", "", "The step's backend: metal (default) or cpu (the "
		"experimental CPU backend, docs/SIMULATION_SOLVER_CONTRACT.md sections 10-12; different bytes, its own cache). "
		"Enters the cache key only as cpu");
	  p.values = {"metal", "cpu"}; }
	P("wet_companion", SchemaType::Bool, "FALSE", "",
		"Phase 2 preview_only staggered wet companion adapter: advances water vapor (q_H2O,v) and re-condensed steam "
		"mist (q_H2O,l) via FCT while keeping the V1 core manifold byte-frozen, exports the schema-3 `steam` channel "
		"(g/m3), and couples two-way interphase sources from dispersed.parcels. Enters the cache key only when TRUE");
	P("char_bed", SchemaType::Bool, "FALSE", "",
		"Phase 2 preview_only 2D volumetric char-bed column on the floor z=0: couples 1D -z total-species irradiance "
		"sweep, saturation evaporation into companion water vapor, cooling-bank floor heating, bed_deposition input, "
		"and 2D `bed` grid.v1 output. Enters the cache key only when TRUE.  With manifold v2 the bed replaces the "
		"burner and its pilot (a bed-only case): pool_diameter_m and heat_release_rate_kw then only size the domain "
		"(grid, D*, flow-through time, frame window) and key it; the bed boils its water at 373.15 K and has no "
		"ignition source (no authored bed fuel, no deposition source)");
	P("char_bed_temperature_k", SchemaType::Text, "", "K",
		"Initial 2D char-bed temperature in [300, 2300] K (default 300 K; keyed only when char_bed is TRUE)");
	P("char_bed_char_kg_m2", SchemaType::Text, "", "kg/m2",
		"Initial 2D char-bed char areal mass in [0.01, 500] kg/m2 (default 5.0; keyed only when char_bed is TRUE)");
	P("char_bed_water_kg_m2", SchemaType::Text, "", "kg/m2",
		"Initial 2D char-bed liquid water areal mass in [0, 500] kg/m2 (default 0.0; keyed only when char_bed is TRUE)");
	P("char_bed_emissivity", SchemaType::Text, "", "1",
		"2D char-bed radiative emissivity in [0, 1] (default 0.92; keyed only when char_bed is TRUE)");
	P("char_bed_convection_w_m2k", SchemaType::Text, "", "W/(m2*K)",
		"2D char-bed convective heat transfer coefficient in [0, 500] W/(m2*K) (default 15.0; keyed only when char_bed is TRUE)");
	P("char_bed_radius_m", SchemaType::Text, "", "m",
		"Optional circular hot char-bed radius centered on the fire floor (empty = full floor; cells outside initialize cold at ambient_temperature_k; keyed only when set)");
	P("char_bed_quench_burner", SchemaType::Bool, "FALSE", "",
		"With manifold v2 and char_bed TRUE, ramp local burner pyrolysis inflow down to 0 as char-bed cells quench below 490..380 K (keyed only when TRUE)");
	P("char_bed_isothermal_init", SchemaType::Bool, "FALSE", "",
		"Initialize uniform isothermal gas and top boundary at char_bed_temperature_k with zero burner/pilot inflow "
		"(requires char_bed TRUE and inert_plume TRUE, so manifold v1 only; keyed only when TRUE).  With manifold v2, "
		"char_bed_bed_only turns off the burner and pilot while ambient_temperature_k sets the gas");
	P("char_bed_bed_only", SchemaType::Bool, "FALSE", "",
		"With manifold v2 and char_bed TRUE, turn off the burner and pilot so the char bed is the sole floor source "
		"(keyed only when TRUE; default FALSE runs the 2D char bed beside the active burner)");
	// Phase 3: the conservative manifold and the humid ambient (keyed only when non-default).
	{ auto& p = P("manifold", SchemaType::Enum, "v1", "",
		"Conservative manifold: v1 (default; the 9-component dry methane manifold, byte-frozen) or v2 (Phase 3 "
		"preview: the 11-component (Z_f, Z_w) manifold with Eulerian H2O(l), on [250, 5000] K; runs on Metal or "
		"CPU).  Enters the cache key only as v2");
	  p.values = {"v1", "v2"}; }
	{ auto& p = P("ambient_rh", SchemaType::Real, "0", "1",
		"Ambient relative humidity in [0, 1] (default 0, dry air): the ambient and inflow carry water vapour along "
		"the water mixture fraction Z_w.  Requires manifold v2; enters the cache key only when > 0");
	  range(p, 0, 1); }
	{ auto& p = P("ambient_temperature_k", SchemaType::Real, "300", "K",
		"Ambient temperature in [250, 500] K (default 300, the fuel records' reference): the V2 case ambient (the "
		"humid ambient ambient_rh is relative to, the open boundary, the buoyancy reference, the pilot's ambient and "
		"the temperature channel's background).  Requires manifold v2 when not 300; enters the cache key only then");
	  range(p, 250, 500); }
	// Run control (Phase 0 slice 1b): the CPU worker count (RISE_FIRE_WORKERS).  Never keyed.
	{ auto& p = P("workers", SchemaType::Count, "", "", "CPU worker threads for the fire library's CPU work (the "
		"source and divergence-target reductions; the whole step with backend cpu): 1 to 256, default 8; a "
		"count above the host's hardware threads is clamped to them.  Run control: every reduction is "
		"fixed-order, so it never changes a frame byte, and it never enters the cache key");
	  range(p, 1, 256); p.keyed = false; }
	for (const FireSolverOptionInfo& o : FireSolverOptionInfos()) {
		std::string doc = "Result-affecting fire option (legacy " + o.environment + ")";
		if (o.parameter == "pilot_duration")
			doc = "Sustained ignition pilot, in flow-through times (1 = 2.106 s, the certified case's pilot; 1 < x <= 16, "
				"16 = the whole case window).  Holds the burner-rim ring at 900 K longer: a non-physical heat input of "
				"about 15 kW at tier 6, half the fire's own (not from the fuel), that keeps the bright pilot-phase flame; labelled "
				"SYNTHETIC_NON_PREDICTIVE "
				"and a different case ID.  Unset = the certified pilot; keyed only when set (legacy " + o.environment + ")";
		else if (o.parameter == "methane_soot_yield")
			doc = "Legacy fixed gross soot yield override in [0, 0.5] kg carbon per kg fuel (applies to any fuel; "
				"mutually exclusive with active soot_lsp_prefactor; unset = 0 when soot_lsp_prefactor is off; "
				"legacy " + o.environment + ")";
		else if (o.parameter == "soot_radiative_fraction_cap")
			doc = "Soot-plus-gas radiative fraction cap in (0, 1], or \"off\" (v5 default \"0.45\" for reacting "
				"methane; \"off\" for inert_plume).  Required when soot_lsp_prefactor or soot_self_absorption "
				"is active (legacy " + o.environment + ")";
		else if (o.parameter == "soot_self_absorption")
			doc = "Six-flux soot radiative self-absorption level (0 = optically thin / off, 1 = attenuated loss, "
				"2 = attenuated loss + deposition; v5 default 2 when soot_radiative_fraction_cap is active, "
				"0 when off or inert_plume; legacy " + o.environment + ")";
		else if (o.parameter == "soot_lsp_prefactor")
			doc = "Laminar Smoke Point rich-window soot formation prefactor A_f in (0, 1000] m^3/(kg*s), or \"off\" "
				"(v5 default \"0.68\" for reacting methane, \"15\" for reacting propane, \"30\" for reacting wood; "
				"O2-free nullspace formation paired with mixing-capped Lee-Thring-Beer 1962 oxidation; "
				"docs/FIRE_SMOKE_SOOT_LSP_ANALYSIS.md).  "
				"Requires soot_radiative_fraction_cap; mutually exclusive with nonzero methane_soot_yield and "
				"soot_sheet_oxidation (defaults to \"off\" when those or inert_plume are set).  "
				"Note: soot inventory and luminous intensity are resolution-tier-dependent (tier 6 carries less soot "
				"than tiers 8 and 10; legacy " + o.environment + ")";
		else if (o.parameter == "soot_ltb_mixing_cap")
			doc = "Lee-Thring-Beer soot oxidation mixing-rate cap (\"0\" = uncapped k_LTB, \"1\" = min(k_LTB, 1/tau_mix); "
				"v5 default \"1\" when soot_lsp_prefactor is active, empty when \"off\").  "
				"Requires active soot_lsp_prefactor (legacy " + o.environment + ")";
		else if (o.parameter == "soot_ltb_diameter_nm")
			doc = "Primary soot spherule diameter in nm for Lee-Thring-Beer oxidation ([5, 100]; "
				"v5 default \"20\" when soot_lsp_prefactor is active, empty when \"off\").  "
				"Requires active soot_lsp_prefactor (legacy " + o.environment + ")";
		else if (o.parameter == "condensable_yield")
			doc = "Stage W2 wood-smoke condensable organic yield y_cond [kg vapor / kg fuel reacted] "
				"(\"off\"/\"0\" = disabled, or (0, 0.10] for fuel \"wood\" only; preview_only "
				"one-way companion levoglucosan C6H10O5 Clausius-Clapeyron stream exporting the "
				"`condensed` VDB channel; legacy " + o.environment + ")";
		else if (o.parameter == "enclosure_skirt_m")
			doc = "Vented-skirt clear enclosure height in meters (\"off\"/\"0\" = open-air default, or "
				"(0, 1.5] m: seals the top ceiling and all four side walls at z >= enclosure_skirt_m "
				"as adiabatic no-slip walls while leaving the bottom rim z < enclosure_skirt_m open "
				"for fresh air intake; keyed only when set; legacy " + o.environment + ")";
		if (o.kind == "flag") {
			P(o.parameter.c_str(), SchemaType::Bool, "FALSE", "", doc);
		} else if (o.kind == "level") {
			const char* def = o.defaultText.empty() ? "0" : o.defaultText.c_str();
			auto& p = P(o.parameter.c_str(), SchemaType::Count, def, "", doc + "; 0 = off");
			range(p, 0, o.maxLevel);
		} else {
			auto& p = P(o.parameter.c_str(), SchemaType::Text, o.defaultText.c_str(), "",
				doc + (o.defaultText.empty() ? "; unset = the library default" : ""));
			p.validText = o.valid;
		}
	}
	s.outputs = {{"volume", "grid.v1", "The fire's sparse grid: carbon, temperature, the chemistry channels, velocity"},
		{"bed", "grid.v1", "The 2D floor char bed (char_mass, fuel_mass, temperature, water_mass); published only when "
			"char_bed is TRUE"}};
	// Called after the schema exists (the scene keys and bakes use it).
	s.completeParameters = [](const V& authored, V& completed, std::string& error) {
		return Complete(FireParameterSchema(), authored, completed, error);
	};
	s.predictEffectiveParameters = Predict;
	s.describeUnkeyed = DescribeUnkeyed;   // M5c
	return s;
}
} // namespace

void FireEstimateCapabilities(double tier, bool fast, std::array<std::size_t, 3> grid, Capabilities& caps,
	bool cpu, bool manifoldV2)
{
	if (grid[0] == 0 || grid[1] == 0 || grid[2] == 0) {
		if (tier == 6) grid = {{52, 52, 80}};
		else if (tier == 8) grid = {{69, 69, 106}};
		else if (tier == 10) grid = {{86, 86, 132}};
		else return;
	}
	FireProductionProjectionShape shape;
	shape.nx = grid[0]; shape.ny = grid[1]; shape.nz = grid[2];
	shape.cellWidthM = static_cast<float>(0.2448/tier);   // D*/tier; the byte counts do not depend on it
	if (manifoldV2) {
		const FireSimulationMethaneRecord& fuelV2 = FireSimulationMethaneRecord::PhysicalMethaneV2();
		FireManifoldDescriptor desc;
		if (FireManifoldDescriptor::Build(fuelV2, FireSimulationTransportRecord::ForFuel(fuelV2), desc)) {
			FireRun::FireRunV2WorkingSet w;
			const bool ok = cpu ?
				FireRun::FireRunV2SubstepWorkingSetBytes(shape, desc, true, w) :
				FireRun::FireRunV2SubstepWorkingSetBytesMetal(shape, desc, true, true, w);
			if (ok && w.totalBytes > 0)
				caps.memoryEstimate = w.totalBytes + (std::uint64_t(2) << 30);
		}
		caps.costEstimate = 0.0;
		return;
	}
	std::uint64_t owner = 0;
	if (cpu) {
		// M8b: the CPU step's host certificate plus the driver's 2 GiB scratch reserve;
		// no reference cost is measured for a full CPU window.
		if (FireRun::FireCPUBackendWorkingSetBytes(shape, owner) && owner > 0)
			caps.memoryEstimate = owner + (std::uint64_t(2) << 30);
		caps.costEstimate = 0.0;
		return;
	}
	// The scene bake's admission: ProductionOwnerObservationReserveBytes(shape,
	// observe=false) + 2 GiB (FireRunDriver.cpp, FireRunHostMemory.h).
	if (FireProductionProjectedHeunMetalObserverWorkingSetBytes(shape, owner, true, false) && owner > 0) {
		std::uint64_t bytes = owner + (std::uint64_t(2) << 30);
		const std::uint64_t table = EOSPrefixTableBytes((std::uint64_t(1) << 24) - 1) - EOSPrefixTableBytes(1023);
		if (fast && bytes > table) bytes -= table;
		caps.memoryEstimate = bytes;
	}
	const double tier8 = fast ? 1121.0 : 2324.0;
	caps.costEstimate = tier == 8 ? tier8 : tier == 10 ? 1.29*tier8 : 0.0;
}

const ParameterSchema& FireParameterSchema()
{
	static const ParameterSchema schema = Build();
	return schema;
}

} }
