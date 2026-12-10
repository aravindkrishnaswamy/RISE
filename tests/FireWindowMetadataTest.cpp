// Phase 0 slice 1f: FireRun::PlanProductionTemporalWindowMetadata against the launch plan it
// replaces in FireSolver::Configure (docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md, decision 1).
//
// PlanProductionTemporalLaunch runs RunFireMethaneDriver twice (a geometry probe and the launch
// case), and each probe allocates the full 3D solver state.  The metadata planner derives the
// same case records from FireCase alone.  For every fuel and pool the fire_simulation schema
// accepts, every tier (4, 6, 8, 10), the Metal and CPU backends, and the case-bearing options
// (none, Configure's v5 soot defaults, and those with the floor emissivity, sustained pilot,
// enclosure skirt and wood condensable yield), both return the same code, window plan,
// dimensions, cell width, case record ID, flow-through times, statistics start and refusal; so
// do the refusals (options, run settings, unknown fuel, invalid option values, the r244 domain
// study's scope, CPU-only option refusals) and the historical r244, r244+r245 and (with Metal)
// r246 study launches.  The options travel as FireCapstoneOptions::config (the library reads
// no environment); guards fail the test if a setting does not reach the library (the CPU
// backend is requested on every CPU row; the soot defaults and the other options change the
// case record ID).  Agreement is checked on every host, including the production owner's
// process-memory admission; that every case plans (code 0) only on a host with 64 GiB or more,
// where all of them fit (the r246 study runs only there).  No solver state: on a planned case the metadata planner's largest single
// heap allocation is at most one byte per cell (FireCase::BuildMethaneV1's own pilot-mask check)
// and all of it together under 16 bytes per cell, where the launch plan's largest allocation is
// at least 16 bytes per cell (its probes' state fields).
//
// No fire step runs; the r246 probe's device preflight queries Metal.
#include "../src/Library/Simulation/Fire/FireRun.h"
#include "../src/Library/Simulation/Fire/FireCPUBackend.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <new>
#include <sstream>
#include <string>
#include <vector>

// Allocation accounting for the zero-allocation claim (counted only while armed).
namespace {
std::atomic<bool> g_counting{false};
std::atomic<std::size_t> g_largestAllocation{0};
std::atomic<std::size_t> g_allocatedBytes{0};

void* CountedAllocate(std::size_t size)
{
	if (g_counting.load(std::memory_order_relaxed)) {
		g_allocatedBytes.fetch_add(size, std::memory_order_relaxed);
		std::size_t largest = g_largestAllocation.load(std::memory_order_relaxed);
		while (size > largest && !g_largestAllocation.compare_exchange_weak(largest, size, std::memory_order_relaxed)) {}
	}
	void* p = std::malloc(size == 0 ? 1 : size);
	if (!p) throw std::bad_alloc();
	return p;
}
}

void* operator new(std::size_t size) { return CountedAllocate(size); }
void* operator new[](std::size_t size) { return CountedAllocate(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {
using namespace RISE;
using namespace RISE::FireRun;

int failures = 0, checks = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	++checks;
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << (detail.empty() ? "" : ": ") << detail << "\n"; }
}

// The run settings a configuration passes in FireCapstoneOptions::config, by their documented
// names (FireRunConfig::Name, the former environment variables); the library reads no
// environment.  An unknown name fails the test rather than silently comparing defaults.
using Settings = std::vector<std::pair<const char*, std::string>>;

FireRunConfig ConfigOf(const Settings& settings)
{
	FireRunConfig config;
	for (const auto& e : settings) {
		FireRunSetting setting;
		const bool known = FireRunConfig::Find(e.first, setting);
		Check(known, std::string("a known run setting: ") + e.first);
		if (known) config.Set(setting, e.second);
	}
	return config;
}

FireCapstoneOptions With(FireCapstoneOptions options, const Settings& settings)
{
	options.config = ConfigOf(settings);
	return options;
}

std::string Hex(double value)
{
	char text[64];
	std::snprintf(text, sizeof(text), "%a", value);
	return text;
}

std::string Text(double value)
{
	char text[64];
	std::snprintf(text, sizeof(text), "%.17g", value);
	return text;
}

bool Same(double a, double b) { return DoubleBits(a) == DoubleBits(b); }

bool SameWindow(const ProductionTemporalWindowPlan& a, const ProductionTemporalWindowPlan& b)
{
	return Same(a.scheduleFlowThroughTimeS, b.scheduleFlowThroughTimeS) && Same(a.statisticsStartS, b.statisticsStartS) &&
		Same(a.statisticsDurationS, b.statisticsDurationS) && Same(a.targetTimeS, b.targetTimeS) &&
		Same(a.frameCadenceS, b.frameCadenceS);
}

struct Tally
{
	int compared = 0, succeeded = 0;
	double launchS = 0, metadataS = 0;
	double metadataLargestPerCell = 0, metadataTotalPerCell = 0, launchLargestPerCell = 1e300;
};

struct Allocations { std::size_t largest = 0, total = 0; };

template<class F> Allocations Counted(F&& call)
{
	g_largestAllocation.store(0);
	g_allocatedBytes.store(0);
	g_counting.store(true);
	call();
	g_counting.store(false);
	return {g_largestAllocation.load(), g_allocatedBytes.load()};
}

// One configuration: both planners with the same run settings, every field compared.
// Returns the code both gave (or -1 when they differ); `caseRecordId` receives the planned case.
int Compare(const std::string& label, const FireCapstoneOptions& base, const Settings& settings, Tally& tally,
	std::string* caseRecordId = nullptr)
{
	const FireCapstoneOptions options = With(base, settings);
	ProductionTemporalLaunch launch;
	int launchCode = -1, metadataCode = -1;
	const auto t0 = std::chrono::steady_clock::now();
	const Allocations launchAllocations = Counted([&] { launchCode = PlanProductionTemporalLaunch(options, launch); });
	const auto t1 = std::chrono::steady_clock::now();
	ProductionTemporalWindowMetadata metadata;
	const Allocations metadataAllocations =
		Counted([&] { metadataCode = PlanProductionTemporalWindowMetadata(options, metadata); });
	const auto t2 = std::chrono::steady_clock::now();
	tally.launchS += std::chrono::duration<double>(t1 - t0).count();
	tally.metadataS += std::chrono::duration<double>(t2 - t1).count();
	++tally.compared;
	const SolverFrameValues& c = launch.launchCase;
	Check(launchCode == metadataCode, label + ": code", std::to_string(launchCode) + " vs " + std::to_string(metadataCode) +
		" (launch error '" + c.structuredError + "', metadata error '" + metadata.structuredError + "')");
	Check(c.structuredError == metadata.structuredError, label + ": structured error",
		"'" + c.structuredError + "' vs '" + metadata.structuredError + "'");
	Check(SameWindow(launch.window, metadata.window), label + ": window plan",
		Hex(launch.window.targetTimeS) + " vs " + Hex(metadata.window.targetTimeS));
	if (caseRecordId) *caseRecordId = metadata.caseRecordId;
	if (launchCode == 0 && metadataCode == 0) {
		++tally.succeeded;
		// No solver state: FireCase's one-byte-per-cell pilot mask is the largest thing it builds.
		const double cells = static_cast<double>(c.dimensions[0] * c.dimensions[1] * c.dimensions[2]);
		const double largest = static_cast<double>(metadataAllocations.largest) / cells;
		const double total = static_cast<double>(metadataAllocations.total) / cells;
		const double launchLargest = static_cast<double>(launchAllocations.largest) / cells;
		tally.metadataLargestPerCell = std::max(tally.metadataLargestPerCell, largest);
		tally.metadataTotalPerCell = std::max(tally.metadataTotalPerCell, total);
		tally.launchLargestPerCell = std::min(tally.launchLargestPerCell, launchLargest);
		Check(largest <= 1.0 && total < 16.0 && launchLargest >= 16.0, label + ": no solver state",
			"metadata largest " + std::to_string(metadataAllocations.largest) + " bytes, total " +
			std::to_string(metadataAllocations.total) + "; launch plan largest " +
			std::to_string(launchAllocations.largest) + " bytes; " + std::to_string(cells) + " cells");
		Check(c.dimensions == metadata.dimensions, label + ": dimensions");
		Check(Same(c.cellWidthM, metadata.cellWidthM), label + ": cell width",
			Hex(c.cellWidthM) + " vs " + Hex(metadata.cellWidthM));
		Check(!c.caseRecordId.empty() && c.caseRecordId == metadata.caseRecordId, label + ": case record ID",
			c.caseRecordId + " vs " + metadata.caseRecordId);
		Check(Same(c.flowThroughTimeS, metadata.flowThroughTimeS), label + ": flow-through time",
			Hex(c.flowThroughTimeS) + " vs " + Hex(metadata.flowThroughTimeS));
		Check(Same(c.matchedScheduleFlowThroughTimeS, metadata.matchedScheduleFlowThroughTimeS),
			label + ": schedule flow-through time");
		Check(Same(c.statisticsStartS, metadata.statisticsStartS), label + ": statistics start");
	}
	return launchCode == metadataCode ? launchCode : -1;
}

struct FuelCase { const char* fuel; double poolDiameterM, heatReleaseRateKW; };

// The fuel and pool pairs FireFuelPoolCaseSupported (fire_simulation's schema) accepts.
const FuelCase fuelCases[] = {
	{"methane", 0.30, 33.0},
	{"propane", 0.30, 33.0}, {"propane", 0.37, 20.7}, {"propane", 0.37, 34.4}, {"propane", 0.37, 50.1},
	{"wood", 0.30, 33.0}, {"wood", 0.37, 34.4}, {"wood", 0.40, 50.0}};

// Configure's resolved v5 soot closure for a fuel (ResolveFireSootDefaults: the radiative cap
// 0.45 with self-absorption 2, the fuel's LSP prefactor and LTB diameter, mixing cap 1).
Settings SootDefaults(const std::string& fuelId)
{
	const FireSimulationMethaneRecord* fuel = FireSimulationMethaneRecord::FindPhysicalFuelById(fuelId);
	if (!fuel) return {};
	return {{"RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP", "0.45"}, {"RISE_FIRE_SOOT_SELF_ABSORPTION", "2"},
		{"RISE_FIRE_SOOT_LSP_PREFACTOR", Text(fuel->DefaultSootLspPrefactorM3PerKGS())},
		{"RISE_FIRE_SOOT_LTB_MIXING_CAP", "1"},
		{"RISE_FIRE_SOOT_LTB_DIAMETER_NM", Text(fuel->DefaultSootLtbDiameterNM())}};
}

// Every configuration: both planners give the same code and refusal (Compare).  A case plans
// (code 0) only where the production owner's memory admission fits the host: on a host with
// 64 GiB or more every case here fits (the tier-10 reserve under the 32 GiB ceiling), so there it
// must plan; a smaller host may refuse the larger tiers (host_memory_preflight_refused), in
// both planners alike.
bool PlansOnThisHost() { return FireRunHostMemory::PhysicalBytes() >= (UINT64_C(64) << 30); }

void ExpectPlan(const int code, const std::string& what)
{
	Check(code != -1 && (!PlansOnThisHost() || code == 0), what,
		"code " + std::to_string(code) + (PlansOnThisHost() ? " (this host plans every case)" : ""));
}

FireCapstoneOptions Options(const FuelCase& f, double tier)
{
	FireCapstoneOptions o;
	o.resolutionTier = tier;
	o.outputDirectory = "unbound-side-output";
	o.fuelId = f.fuel;
	o.poolDiameterM = f.poolDiameterM;
	o.heatReleaseRateKW = f.heatReleaseRateKW;
	return o;
}
}

int main()
{
	std::cout << "FireWindowMetadataTest: PlanProductionTemporalWindowMetadata vs PlanProductionTemporalLaunch\n";
	Tally tally;
	const double tiers[] = {4.0, 6.0, 8.0, 10.0};

	// The schema's fuels, pools and tiers on both backends, with no option, with Configure's
	// soot defaults, and with every other case-bearing option set.
	for (const FuelCase& f : fuelCases) {
		for (const double tier : tiers) {
			for (const bool cpu : {false, true}) {
				Settings backend;
				if (cpu) backend.push_back({"RISE_FIRE_BACKEND", "cpu"});
				std::ostringstream name;
				name << f.fuel << " " << f.poolDiameterM << " m " << f.heatReleaseRateKW << " kW tier " << tier
					<< (cpu ? " cpu" : " metal");
				const FireCapstoneOptions o = Options(f, tier);
				// Guards: a dropped run setting fails here rather than comparing two default plans.
				Check(FireCPUBackendRequested(With(o, backend).config) == cpu, name.str() + ": the backend setting reaches the library");
				std::string bareId, sootId, allId;
				ExpectPlan(Compare(name.str() + " bare", o, backend, tally, &bareId), name.str() + " bare: plans");
				Settings soot = SootDefaults(f.fuel);
				soot.insert(soot.end(), backend.begin(), backend.end());
				ExpectPlan(Compare(name.str() + " soot defaults", o, soot, tally, &sootId), name.str() + " soot defaults: plans");
				Check(!bareId.empty() && !sootId.empty() && sootId != bareId,
					name.str() + ": the soot defaults reach the case (its record ID changes)");
				// The other identity-bearing options cost a tier-10 launch plan each; tiers 4 and 6 cover them.
				if (tier > 6.0) continue;
				Settings all = soot;
				all.push_back({"RISE_FIRE_FLOOR_EMISSIVITY", "0.8"});
				all.push_back({"RISE_FIRE_PILOT_DURATION", "3"});
				all.push_back({"RISE_FIRE_ENCLOSURE_SKIRT_M", "0.5"});
				if (std::string(f.fuel) == "wood") all.push_back({"RISE_FIRE_CONDENSABLE_YIELD", "0.1"});
				ExpectPlan(Compare(name.str() + " all options", o, all, tally, &allId), name.str() + " all options: plans");
				Check(!allId.empty() && allId != bareId && allId != sootId,
					name.str() + ": the other options reach the case (its record ID changes)");
			}
		}
	}

	// Refusals: both refuse, with the same code and reason.
	const FuelCase methane = fuelCases[0];
	{
		FireCapstoneOptions o = Options(methane, 7.0);
		Check(Compare("tier 7", o, {}, tally) == 91, "tier 7 refuses the options (91)");
		o = Options(methane, 8.0);
		o.frameCadenceS = 0.125;
		Check(Compare("cadence 0.125", o, {}, tally) == 91, "a 0.125 s cadence refuses the options (91)");
		o = Options(methane, 8.0);
		Check(Compare("RISE_FIRE_PROFILE", o, {{"RISE_FIRE_PROFILE", "1"}}, tally) == 91,
			"a diagnostic variable refuses the environment (91)");
		o = Options(methane, 6.0);
		o.r245AcceptedBudget = true;
		Check(Compare("r245 at tier 6 alone", o, {}, tally) == 91, "r245 without r244 at tier 6 refuses (91)");
		o = Options(methane, 8.0);
		o.fuelId = "hydrogen";
		Check(Compare("unknown fuel", o, {}, tally) == 93, "an unknown fuel refuses the case (93)");
		o = Options(methane, 8.0);
		Check(Compare("floor emissivity 2", o, {{"RISE_FIRE_FLOOR_EMISSIVITY", "2"}}, tally) == 93,
			"an invalid floor emissivity refuses the case (93)");
		Check(Compare("pilot duration 0.5", o, {{"RISE_FIRE_PILOT_DURATION", "0.5"}}, tally) == 93,
			"an invalid pilot duration refuses the case (93)");
		Check(Compare("enclosure skirt 2", o, {{"RISE_FIRE_ENCLOSURE_SKIRT_M", "2"}}, tally) == 93,
			"an invalid enclosure skirt refuses the case (93)");
		Check(Compare("self-absorption without cap", o, {{"RISE_FIRE_SOOT_SELF_ABSORPTION", "2"}}, tally) == 93,
			"soot self-absorption without a radiative cap refuses the case (93)");
		Check(Compare("cpu compact stencil", o, {{"RISE_FIRE_BACKEND", "cpu"},
			{"RISE_FIRE_COMPACT_VISCOUS_STENCIL", "1"}}, tally) == 93,
			"a Metal-only operator refuses the CPU launch case (93, with the driver's reason)");
		o = Options(methane, 6.0);
		o.r244LateralDouble = true;
		o.poolDiameterM = 0.37;
		Check(Compare("r244 with another pool", o, {}, tally) == 93, "the r244 study refuses another pool (93)");
	}

	// The historical r244 and r244+r245 domain studies (tier 6).
	{
		FireCapstoneOptions o = Options(methane, 6.0);
		o.r244LateralDouble = true;
		ExpectPlan(Compare("r244", o, {}, tally), "r244 lateral-double study: plans");
		ExpectPlan(Compare("r244 soot defaults", o, SootDefaults("methane"), tally), "r244 with soot defaults: plans");
		o.r245AcceptedBudget = true;
		ExpectPlan(Compare("r244+r245", o, {}, tally), "r244+r245 study: plans");
		o = Options(methane, 8.0);
		o.r245AcceptedBudget = true;
		ExpectPlan(Compare("r245 tier 8", o, {}, tally), "r245 accepted budget at tier 8: plans");
	}

	// The r246 top-double study: its probes run the production Metal owner's device preflight.
	FireProductionComputeCapability capability;
	QueryFireProductionComputeCapability(capability);
	// Only where every case fits: elsewhere the launch plan's r246 preallocation (a memory and
	// device check the metadata planner does not make) can refuse first, with its own reason.
	if (capability.available && PlansOnThisHost()) {
		FireCapstoneOptions o = Options(methane, 6.0);
		o.r244LateralDouble = o.r245AcceptedBudget = o.r246TopDouble = true;
		ExpectPlan(Compare("r246", o, {}, tally), "r246 top-double study: plans");
		Check(Compare("r246 cpu", o, {{"RISE_FIRE_BACKEND", "cpu"}}, tally) == 93,
			"r246 refuses the CPU backend (93, with the driver's reason)");
	} else {
		std::cout << "skip: r246 study (" << (capability.available ? std::string("host under 64 GiB") :
			"no Metal device: " + capability.structuredError) << ")\n";
	}

	std::cout << "compared " << tally.compared << " configurations (" << tally.succeeded << " planned); launch plan "
		<< tally.launchS << " s, metadata planner " << tally.metadataS << " s\n"
		<< "bytes per cell: metadata planner largest allocation " << tally.metadataLargestPerCell << ", total "
		<< tally.metadataTotalPerCell << "; launch plan largest allocation at least " << tally.launchLargestPerCell << "\n";
	std::cout << checks - failures << " checks passed, " << failures << " failed\n";
	return failures == 0 ? 0 : 1;
}
