//////////////////////////////////////////////////////////////////////
//
//  FireSolver.h - The production methane pool fire behind the generic
//  solver contract (simulation M2, track C)
//
//  Registered as "fire.methane".  The solver runs the production temporal
//  capstone's driver (FireRun.h) on its own thread and hands control across
//  at every published frame: Advance returns once the frame is in the sink,
//  with the driver blocked inside its accepted-step rendezvous.  Since
//  version 6 each native grid.v1 frame is built from the parked driver's
//  fields without OpenVDB (FireRun::BuildProductionTemporalGridFrame), so the
//  solver runs on every platform (Metal, or the CPU backend).  A build with
//  OpenVDB still writes the legacy run directory (VDB frames, sealed sequence
//  manifest, summary) into the cache's side-output directory "legacy" and
//  checks that each native frame equals its VDB's import bit for bit;
//  without OpenVDB that directory holds the launch receipt, budgets and
//  checkpoints only.  fire_medium reads the cache directly.  Checkpoint/Restore carry
//  the driver's own checkpoint bytes plus the run values its format omits,
//  and a restored run continues the same window exactly (frame numbering,
//  frame clock, statistics, manifests).
//
//  Any number of fire solvers can exist in one process: each owns its run
//  (FireStepRunner.h) -- its FireRunConfig, built here from the parameters
//  and passed down explicitly (the fire library never reads the process
//  environment), and the run's mutable state.  A host that sets no
//  side-output directory gets an in-memory run (no legacy OpenVDB export) in
//  the runner's private working directory.  The run-control parameter
//  `workers` sets the CPU worker count and never enters the cache key.
//
//  Parameters and the run settings they set (named after the historical
//  RISE_FIRE_* variables): docs/SIMULATION_SOLVER_CONTRACT.md.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_SOLVER_H
#define RISE_SIMULATION_FIRE_SOLVER_H

#include "../SimulationSolver.h"
#include <string>
#include <utility>
#include <vector>

namespace RISE { namespace Simulation {

//! Registers the fire solver factory under "fire.methane".  Idempotent: a
//! second call succeeds without registering again.  Builds without OpenVDB or
//! Metal still register; such a solver refuses to configure or start with an
//! error naming what is missing.
bool RegisterFireSolver(std::string& error);

//! M4 (not part of the solver contract): each result-affecting option as the
//! solver reads it -- its parameter name, legacy variable, kind ("flag",
//! "level" or "text"), the largest level, the value that means "the library
//! default" and the validator of a text value -- so the fire parameter schema
//! (FireParameterSchema.h) is generated from the solver's own table.
struct FireSolverOptionInfo {
	std::string parameter, environment, kind, defaultText;
	unsigned maxLevel = 0;
	bool (*valid)(const std::string&) = nullptr;
};
std::vector<FireSolverOptionInfo> FireSolverOptionInfos();

//! An option that enters the effective parameters (and so the cache key) only when
//! set: unset, it is left out, so configurations from before it keep their keys
//! (pilot_duration; the schema's completion leaves it out the same way).
bool FireSolverOptionKeyedOnlyWhenSet(const std::string& parameter);

//! The Phase 2 parameters' effective-parameter form, shared by FireSolver::Configure
//! and FireParameterSchema's completion so a predicted key equals the configured one:
//! wet_companion / char_bed / char_bed_isothermal_init (Bool or Unsigned 0/1) become
//! Bool(true) or are left out (`keep` false); char_bed_* numbers (Text, Float64 or
//! Unsigned) become the shortest round-trip text of their value; empty text is left
//! out.  False (with `error`) for any other name or an unparsable value.
bool FireSolverCanonicalPhase2Parameter(const std::string& parameter,const RISECBOR64::Value& authored,
	RISECBOR64::Value& canonical,bool& keep,std::string& error);
bool FireSolverIsPhase2Parameter(const std::string& parameter);

//! Phase 3 parameters (Appendix A §4.1.1, docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md
//! "Phase 3 plan"): `manifold` ("v1", the default, or "v2") and `ambient_rh` (ambient
//! relative humidity in [0, 1], default 0).  Their effective-parameter form, shared by
//! FireSolver::Configure and FireParameterSchema's completion: `manifold` keeps
//! String("v2") only for v2, `ambient_rh` keeps Float(value) only when > 0, so the
//! defaults (stated or left out) never enter a cache key.  False (with `error`) for
//! any other name or an invalid value.
bool FireSolverIsPhase3Parameter(const std::string& parameter);
bool FireSolverCanonicalPhase3Parameter(const std::string& parameter,const RISECBOR64::Value& authored,
	RISECBOR64::Value& canonical,bool& keep,std::string& error);
//! Phase 3 admission of (manifold, backend, ambient_rh), shared by Configure and the
//! completion: ambient_rh > 0 needs manifold v2; manifold v2 is admitted on both
//! Metal (Phase 3b) and CPU (Phase 3a) once FireSolverManifoldV2Available() holds
//! (Start still fails closed if backend metal is selected on a host without Metal).
bool FireSolverAdmitManifold(bool manifoldV2,bool cpuBackend,double ambientRelativeHumidity,
	std::string& error);
//! Phase 3: `ambient_temperature_k` (K, default 300 = the fuel records' reference) is the
//! V2 case ambient: keyed (Float) only when not 300, refused with manifold v1, and bounded to
//! [250, 500] K (the V2 record domain's floor; below the 900 K pilot setpoint).  Starts at the
//! floor work since the binary32 inversion stopped snapping in-bracket states within its
//! roundoff band to the bracket ends (it had made 250-250.7 K starts fail the 6-flux
//! start-state check).  With manifold
//! v2 a char bed replaces the burner, so char_bed_isothermal_init (a V1 inert-plume start) is
//! refused there; the ambient temperature sets the gas instead.  Shared by Configure and the
//! schema completion.
constexpr double FireSolverAmbientTemperatureDefaultK=300.0;
//! The medium_state port's out-of-domain backgrounds: the ambient gas.  The defaults are the
//! historical 300 K dry-air constants (V1, and V2 at 300 K with ambient_rh 0, bit for bit).
struct FireMediumStateBackground {
	float temperatureK = 300.0f;
	float radiationGWPerM2 = static_cast<float>(4.0*5.670374419e-8*300.0*300.0*300.0*300.0);
	float molarMassKGPerKMol = 28.97f;
	float conductivityWPerMK = 0.02624f;
	float viscosityPaS = 1.846e-5f;
	float densityKGPerM3 = 1.176f;
};
//! The backgrounds of a run: the defaults unless manifold v2 has a non-default ambient
//! (ambient_temperature_k != 300 or ambient_rh > 0); then the represented V2 humid ambient
//! (BuildFireRunRepresentedAmbientV2) at T_amb: its gas density, molar mass, the transport
//! record's mu and k at T_amb, T_amb and 4 sigma T_amb^4.  False with `error` on a refusal.
bool FireSolverMediumStateBackground(bool manifoldV2,const std::string& fuelId,double ambientTemperatureK,
	double ambientRelativeHumidity,FireMediumStateBackground& background,std::string& error);
constexpr double FireSolverAmbientTemperatureMinimumK=250.0;
constexpr double FireSolverAmbientTemperatureMaximumK=500.0;
//! With v2 it also builds the humid ambient the run will (record-curve saturation: rh p_sat(T)
//! < p0), so a (temperature, rh) pair the run would refuse at start is refused at admission.
//! Refuses char_bed_bed_only unless manifold v2 and char_bed TRUE are both active.
bool FireSolverAdmitCharBedBedOnly(bool manifoldV2,bool charBed,bool charBedBedOnly,std::string& error);
//! Refuses pilot_duration on a bed-only V2 case (manifold v2 + char_bed_bed_only: the bed
//! replaces the burner and its pilot), as the inert plume refuses it.  Shared by Configure and
//! the completion.  When char_bed runs beside an active V2 burner, pilot_duration is admitted.
bool FireSolverAdmitBedOnlyPilot(bool manifoldV2,bool charBedBedOnly,bool pilotDuration,std::string& error);
bool FireSolverAdmitAmbientTemperature(bool manifoldV2,double ambientTemperatureK,double ambientRelativeHumidity,
	bool charBedIsothermalInit,const std::string& fuelId,std::string& error);
//! False until Lane E wires the V2 CPU path (Phase 3a integration).
bool FireSolverManifoldV2Available();
//! Refuses manifold v2 with the Phase 2 wet companion (V1 only; the V2 manifold carries its
//! water in the state), shared by Configure and the schema completion, before the
//! availability refusal so the reason is the conflict.
bool FireSolverAdmitManifoldCompanion(bool manifoldV2,bool wetCompanion,std::string& error);

//! Canonical v5 soot-closure default resolution shared by FireSolver::Configure and
//! FireParameterSchema::Complete so scene key prediction and solver configuration
//! produce identical effective parameters.
struct FireSootOptionResolution {
	std::string fuelId = "methane";
	bool inertPlume = false;
	bool sootSheetOxidation = false;
	bool nonzeroMethaneSootYield = false;
	bool hasSootLspPrefactor = false;
	std::string sootLspPrefactor;
	bool hasSootLtbMixingCap = false;
	std::string sootLtbMixingCap;
	bool hasSootLtbDiameterNM = false;
	std::string sootLtbDiameterNM;
	bool hasSootRadiativeFractionCap = false;
	std::string sootRadiativeFractionCap;
	bool hasSootSelfAbsorption = false;
	std::uint64_t sootSelfAbsorption = 0;
	//! Manifold v2: the 6-flux transport replaces the escape factor the radiative cap and
	//! soot self-absorption act on, so both default off (and, with the LSP fallback, off).
	bool manifoldV2 = false;
};
bool ResolveFireSootDefaults(FireSootOptionResolution& resolution);
//! Manifold v2 refuses the V1-only settings its source authority does not carry (inert
//! plume, floor emissivity, soot sheet oxidation, an active radiative cap, soot
//! self-absorption), at Configure and in the schema's completion alike.
bool FireSolverAdmitManifoldSoot(bool manifoldV2, const FireSootOptionResolution& soot,
	const std::string& floorEmissivity, std::string& error);

//! Validates the authored (fuel, pool_diameter_m, heat_release_rate_kw) triple.
//! Shared by FireParameterSchema::Complete (scene parse and status) and FireSolver::Configure.
bool FireFuelPoolCaseSupported(const std::string& fuelId, double poolDiameterM, double heatReleaseRateKW,
	std::string& error);

} }

#endif
