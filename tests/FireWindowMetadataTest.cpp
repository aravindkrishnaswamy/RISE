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
#include "../src/Library/Simulation/Fire/FireRunCheckpoint.h"
#include "../src/Library/Simulation/Fire/FireCPUBackend.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/SimulationSolver.h"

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
	// The metadata planner first: the launch plan's fields stay in the process's memory
	// sample after it returns, and would hide a laxer admission in the metadata planner.
	const auto t0 = std::chrono::steady_clock::now();
	ProductionTemporalWindowMetadata metadata;
	const Allocations metadataAllocations =
		Counted([&] { metadataCode = PlanProductionTemporalWindowMetadata(options, metadata); });
	const auto t1 = std::chrono::steady_clock::now();
	const Allocations launchAllocations = Counted([&] { launchCode = PlanProductionTemporalLaunch(options, launch); });
	const auto t2 = std::chrono::steady_clock::now();
	tally.metadataS += std::chrono::duration<double>(t1 - t0).count();
	tally.launchS += std::chrono::duration<double>(t2 - t1).count();
	++tally.compared;
	const SolverFrameValues& c = launch.launchCase;
	Check(launchCode == metadataCode, label + ": code", std::to_string(launchCode) + " vs " + std::to_string(metadataCode) +
		" (launch error '" + c.structuredError + "', metadata error '" + metadata.structuredError + "')");
	Check(c.structuredError == metadata.structuredError, label + ": structured error",
		"'" + c.structuredError + "' vs '" + metadata.structuredError + "'");
	Check(SameWindow(launch.window, metadata.window), label + ": window plan",
		Hex(launch.window.targetTimeS) + " vs " + Hex(metadata.window.targetTimeS));
	if (caseRecordId) *caseRecordId = metadata.caseRecordId;
	// Identity pins captured from the unfactored driver/planner before this refactor.
	const std::pair<const char*,const char*> identityPins[]={
		{"methane 0.3 m 33 kW tier 4 cpu bare","b119f383b90a320887f474174d82b142919eae5f802316661b0af5b691b9c6a1"},
		{"methane 0.3 m 33 kW tier 4 cpu soot defaults","9bb29a1dce270ecc5dd4b85b88f531f422645793d914e4c3fda8e868ec6bc3fc"},
		{"methane 0.3 m 33 kW tier 4 cpu all options","21f0ee0a9f130a1fefad36bed743a486ead91d6a922d11815b59fe8331748633"},
		{"propane 0.3 m 33 kW tier 4 cpu bare","5516cb1a2a86c71693b7f028fb2266db400b8b09687565e70be48b66a0b46de7"},
		{"propane 0.3 m 33 kW tier 4 cpu soot defaults","97cea4954dfcac55ddb57a8b2f4d053b1cd7ba01ae6fcd6c6d9fff75e41c4a31"},
		{"propane 0.3 m 33 kW tier 4 cpu all options","70ec5c532cfb3f66d8ccdb939f89cbdba4c76a1e7402ce1d975aac17bfded01c"},
		{"wood 0.3 m 33 kW tier 4 cpu bare","a2fa031f2851a38f42d5b7bccb701e5129b0964fd5909b484b1b34942447bdc9"},
		{"wood 0.3 m 33 kW tier 4 cpu soot defaults","575219c99b5084052b346f9978ee0821342de1b98ca369049842f4dd16fe2f80"},
		{"wood 0.3 m 33 kW tier 4 cpu all options","c9739449eb8e478d694a41d2f0f0f68e37b70c32621369fd03fc26798f8d3479"},
	};
	for(const auto& pin:identityPins)if(label==pin.first)
		Check(metadata.caseRecordId==pin.second,label+": pre-refactor case identity");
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

// Admission parity, host-independent.  A fixed host size and a sample offset (the
// FireRunHostMemory test seam) put each planner's memory admission on either side of its
// threshold.  Each check runs in a fresh process: the launch plan's probes allocate their
// fields before they sample the process's memory, and in a process that has already run a
// launch plan the allocator hands them memory it kept, which would hide the difference.
// In the child the metadata planner's threshold offset is found by bisection (it allocates
// no field, so the process stays fresh); then one launch plan runs:
//   below: 3 MiB below that threshold the launch plan must plan, so wherever the launch plan
//          refuses the metadata planner refuses too (to within that sampling tolerance);
//   above: 64 MiB past it the launch plan must refuse, so the metadata planner is not much
//          stricter than the launch plan.
struct AdmissionCase { FuelCase fuel; double tier; bool cpu; const char* condensable; };
const AdmissionCase admissionCases[] = {
	{{"methane", 0.30, 33.0}, 4.0, true, nullptr}, {{"methane", 0.30, 33.0}, 8.0, false, nullptr},
	{{"methane", 0.30, 33.0}, 10.0, false, nullptr}, {{"methane", 0.30, 33.0}, 10.0, true, nullptr},
	{{"wood", 0.40, 50.0}, 10.0, false, "0.1"}, {{"propane", 0.37, 50.1}, 10.0, false, nullptr}};

std::string AdmissionName(const AdmissionCase& a)
{
	std::ostringstream name;
	name << a.fuel.fuel << " " << a.fuel.poolDiameterM << "/" << a.fuel.heatReleaseRateKW << " tier " << a.tier
		<< (a.cpu ? " cpu" : " metal") << (a.condensable ? " condensable" : "");
	return name.str();
}

int AdmissionChild(const std::size_t index, const std::string& mode)
{
	if (index >= sizeof(admissionCases) / sizeof(admissionCases[0]) || (mode != "below" && mode != "above")) return 2;
	const AdmissionCase& a = admissionCases[index];
	const std::string name = AdmissionName(a);
	auto& overrides = FireRunHostMemory::Overrides();
	overrides.physicalBytes.store(UINT64_C(64) << 30);   // ceiling min(RAM/2, 32 GiB) = 32 GiB
	Settings settings;
	if (a.cpu) settings.push_back({"RISE_FIRE_BACKEND", "cpu"});
	const Settings withoutYield = settings;
	if (a.condensable) settings.push_back({"RISE_FIRE_CONDENSABLE_YIELD", a.condensable});
	const FireCapstoneOptions o = With(Options(a.fuel, a.tier), settings);
	// Guards: the run settings reach the library (a dropped setting fails, not compares defaults).
	if (FireCPUBackendRequested(o.config) != a.cpu) { std::cout << "FAIL: " << name << ": the backend setting is lost\n"; return 1; }
	if (a.condensable) {
		ProductionTemporalWindowMetadata with, without;
		if (PlanProductionTemporalWindowMetadata(o, with) != 0 ||
			PlanProductionTemporalWindowMetadata(With(Options(a.fuel, a.tier), withoutYield), without) != 0 ||
			with.caseRecordId == without.caseRecordId) {
			std::cout << "FAIL: " << name << ": the condensable yield does not reach the case\n"; return 1; }
	}
	auto metadataRefuses = [&](std::int64_t offset, std::string* why = nullptr) {
		overrides.sampleOffsetBytes.store(offset);
		ProductionTemporalWindowMetadata m;
		const int code = PlanProductionTemporalWindowMetadata(o, m);
		if (why) *why = m.structuredError;
		return code != 0;
	};
	const std::int64_t mib = std::int64_t(1) << 20;
	std::string why;
	if (metadataRefuses(0, &why)) { std::cout << "FAIL: " << name << ": the metadata planner refuses with no offset: " << why << "\n"; return 1; }
	std::int64_t accepted = 0, refused = std::int64_t(32) << 30;
	if (!metadataRefuses(refused, &why) || why != "host_memory_preflight_refused") {
		std::cout << "FAIL: " << name << ": the metadata planner does not refuse past the ceiling: " << why << "\n"; return 1; }
	while (refused - accepted > mib) {
		const std::int64_t middle = accepted + (refused - accepted) / 2;
		(metadataRefuses(middle) ? refused : accepted) = middle;
	}
	// `below` allows 3 MiB.  The bisection and the launch plan run in this same fresh process,
	// but the launch plan samples after its geometry probe has allocated and freed its fields,
	// so its sample can carry a little allocator retention and page rounding the metadata
	// planner's earlier samples do not.  Measured (review round 3, both planners bisected to
	// 0.25 MiB in fresh processes for these six cases): the metadata planner refuses 0 to
	// 2.5 MiB before the launch plan, never after; 3 MiB covers jitter of that size.  The planner itself
	// carries no slack.  What this check catches: the probe's large fields (cell states,
	// reaction steps, momentum and velocity faces: about 13 MiB at tier 4, 200 MiB at tier
	// 10), the geometry frame at tiers 8 and 10 (about 12 and 22 MiB) and the
	// condensable companion (18 MiB at wood tier 10).  What it cannot catch, being under the
	// tolerance: the pilot mask, the source/fuel planes, the centerline integrals and the
	// FCT inflow flags (together about 1.2 MiB at tier 10) and the tier-4 geometry frame
	// (about 1.5 MiB); ProbeFieldBytes counts them from the driver's own types and shapes.
	const std::int64_t tolerance = 3 * mib;
	const std::int64_t offset = mode == "below" ? accepted - tolerance : refused + 64 * mib;
	overrides.sampleOffsetBytes.store(offset);
	ProductionTemporalLaunch l;
	const int code = PlanProductionTemporalLaunch(o, l);
	const bool ok = mode == "below" ? code == 0 : (code == 93 && l.launchCase.structuredError == "host_memory_preflight_refused");
	std::cout << (ok ? "ok: " : "FAIL: ") << name << " (" << mode << "): the metadata planner refuses from offset "
		<< refused / mib << " MiB; at " << offset / mib << " MiB the launch plan gives " << code << " '"
		<< l.launchCase.structuredError << "'\n";
	return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
	if (argc == 4 && std::string(argv[1]) == "--admission-child")
		return AdmissionChild(static_cast<std::size_t>(std::strtoul(argv[2], nullptr, 10)), argv[3]);
	std::cout << "FireWindowMetadataTest: PlanProductionTemporalWindowMetadata vs PlanProductionTemporalLaunch\n";
	Tally tally;
	// Warm the process-wide record tables (each fuel's thermochemistry, transport, aerosol and
	// optics records, built on first use) once, so the allocation accounting below sees the
	// planner's own allocations only.
	for (const FuelCase& f : fuelCases)
		for (const bool cpu : {false, true})
			for (const bool v2 : {false, true}) {
				// The V2 (schema-2) records are process-wide tables too (Phase 3 manifold v2).
				ProductionTemporalWindowMetadata warm;
				FireCapstoneOptions o = With(Options(f, 4.0), cpu ? Settings{{"RISE_FIRE_BACKEND", "cpu"}} : Settings{});
				o.manifoldV2 = v2;
				PlanProductionTemporalWindowMetadata(o, warm);
			}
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
				// Required at tier 4 (it plans even on a 16 GiB host, about 3.3 GiB under the memory
				// admission) and on hosts where every case plans; elsewhere a larger tier may be
				// refused by both planners' memory admission and has no case to compare.
				const bool requireIds = tier == 4.0 || PlansOnThisHost();
				if (requireIds || (!bareId.empty() && !sootId.empty()))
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
				if (requireIds || (!allId.empty() && !bareId.empty() && !sootId.empty()))
					Check(!allId.empty() && !bareId.empty() && allId != bareId && allId != sootId,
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
		static unsigned driverFailures = 0;
		SetFireRunCheckHandler([](bool ok, const char* what) {
			if (!ok) {
				Check(std::string(what).find("canonical r57 methane case") != std::string::npos,
					"invalid case raises the expected check", what);
				++driverFailures;
			}
		});
		Check(Compare("floor emissivity 2", o, {{"RISE_FIRE_FLOOR_EMISSIVITY", "2"}}, tally) == 93,
			"an invalid floor emissivity refuses the case (93)");
		Check(driverFailures == 1, "driver reports failed case derivation to its check handler");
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
		SetFireRunCheckHandler(nullptr);
		Check(driverFailures == 4, "all four case derivation failures reach the check handler");
	}

	// Phase 3 manifold v2 (Lane E): the metadata planner derives the V2 case (fire-case-v1 on
	// the fuel's V1 record) exactly as the launch plan's V2 driver does, at tiers 4 and 6
	// on the CPU backend, with and without a humid ambient; the V2 case differs from V1's.
	for (const FuelCase& f : {fuelCases[0], fuelCases[1], fuelCases[5]}) {
		for (const double tier : {4.0, 6.0}) {
			const std::string name = std::string(f.fuel) + " tier " + Text(tier) + " cpu manifold v2";
			FireCapstoneOptions o = Options(f, tier);
			std::string v1Id, v2Id, humidId;
			const Settings cpu = {{"RISE_FIRE_BACKEND", "cpu"}};
			ExpectPlan(Compare(name + " (V1 reference)", o, cpu, tally, &v1Id), name + ": V1 reference plans");
			o.manifoldV2 = true;
			ExpectPlan(Compare(name, o, cpu, tally, &v2Id), name + ": plans");
			o.ambientRelativeHumidity = 0.5;
			ExpectPlan(Compare(name + " ambient_rh 0.5", o, cpu, tally, &humidId), name + " ambient_rh 0.5: plans");
			if (tier == 4.0 || PlansOnThisHost())
				Check(!v1Id.empty() && !v2Id.empty() && v2Id != v1Id && humidId == v2Id,
					name + ": the V2 case is fire-case-v1 on the V1 record referencing the V2 records the cache "
					"embeds (so its own id), and the humid ambient is not a case input (it is bound in the run's "
					"checkpoints and its key)",
					v1Id + " / " + v2Id + " / " + humidId);
		}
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
	// Admission parity, host-independent (AdmissionChild): each case in fresh processes.
	for (std::size_t index = 0; index < sizeof(admissionCases) / sizeof(admissionCases[0]); ++index)
		for (const char* mode : {"below", "above"}) {
			const std::string command = "\"" + std::string(argv[0]) + "\" --admission-child " + std::to_string(index) + " " + mode;
			std::cout.flush();
			const int status = std::system(command.c_str());
			Check(status == 0, std::string("admission parity ") + AdmissionName(admissionCases[index]) + " (" + mode + ")",
				"child status " + std::to_string(status));
		}

	// FireSolver Start's check of its launch plan against Configure's case.
	{
		ProductionTemporalLaunch launch;
		launch.launchCase.caseRecordId = "case";
		launch.window.targetTimeS = 25.0;
		Check(ProductionTemporalStartRefusal(0, launch, "case", 25.0).empty(), "Start: the same case launches");
		Check(ProductionTemporalStartRefusal(0, launch, "other", 25.0) == "the fire case changed between Configure and Start",
			"Start: another case ID is a changed case");
		Check(ProductionTemporalStartRefusal(0, launch, "case", 24.0) == "the fire case changed between Configure and Start",
			"Start: another target is a changed case");
		launch.launchCase.structuredError = "host_memory_preflight_refused";
		const std::string refused = ProductionTemporalStartRefusal(93, launch, "case", 25.0);
		Check(refused == "the production fire launch was refused at Start: host_memory_preflight_refused",
			"Start: a refused launch plan is reported as itself, not as a changed case", refused);
		Check(ProductionTemporalStartRefusal(91, launch, "case", 25.0) == "the production fire launch refuses this tier or these run settings",
			"Start: refused run settings are reported as such");
	}
	// End to end through the solver: Configure plans, then the memory admission refuses at
	// Start, which says so.
	{
		std::string error;
		Check(Simulation::RegisterFireSolver(error), "register the fire solver", error);
		auto solver = Simulation::CreateSolver("fire.methane", error);
		Simulation::SolverDescription description;
		const RISECBOR64::Value parameters = RISECBOR64::Value::MapValue({{"tier", RISECBOR64::Value::Unsigned(4)},
			{"backend", RISECBOR64::Value::String("cpu")}});
		const bool configured = solver && solver->Configure(parameters, Simulation::EmptySceneInputs(), description, error);
		Check(configured, "Configure a tier-4 CPU fire", error);
		const std::filesystem::path side = std::filesystem::temp_directory_path() /
			("rise_fire_window_metadata_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
		std::error_code ec;
		std::filesystem::create_directories(side, ec);
		if (configured && solver->SetSideOutputDirectory(side, error)) {
			FireRunHostMemory::Overrides().sampleOffsetBytes.store(std::int64_t(1) << 50);
			error.clear();
			Check(!solver->Start(error) &&
				error == "the production fire launch was refused at Start: host_memory_preflight_refused",
				"Start reports its refused memory admission as itself", error);
			FireRunHostMemory::Overrides().sampleOffsetBytes.store(0);
			Check(std::filesystem::is_empty(side, ec), "and wrote nothing");
		}
		std::filesystem::remove_all(side, ec);
	}

	std::cout << "compared " << tally.compared << " configurations (" << tally.succeeded << " planned); launch plan "
		<< tally.launchS << " s, metadata planner " << tally.metadataS << " s\n"
		<< "bytes per cell: metadata planner largest allocation " << tally.metadataLargestPerCell << ", total "
		<< tally.metadataTotalPerCell << "; launch plan largest allocation at least " << tally.launchLargestPerCell << "\n";
	std::cout << checks - failures << " checks passed, " << failures << " failed\n";
	return failures == 0 ? 0 : 1;
}
