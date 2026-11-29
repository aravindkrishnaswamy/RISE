// Simulation M6: one-way coupling from a cached fire grid to a cloth banner
// (no fire solver runs).  The banner above the plume is loaded by the
// aerodynamic_drag adapter from the cache's velocity and temperature through
// the group's cached member (CachedPortFeed).  When RISE_M6_FIRE_CACHE is
// unset, synthesizes a compact self-contained grid.v1 updraft cache so the
// test always executes in CI across all platforms rather than silently skipping.
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Simulation/Cloth/ClothSolver.h"
#include "TestTempDir.h"

#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>

namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t Budget = std::size_t(1) << 30;
int failures = 0;
void Check(bool c, const std::string& what, const std::string& detail = {})
{
	if (!c) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Float(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
std::uint32_t FloatBits(float f) { std::uint32_t b; std::memcpy(&b, &f, 4); return b; }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }

double CentreHeight(const IReadOnlyCacheSnapshot& s, std::int64_t index)
{
	std::shared_ptr<const Bytes> bytes;
	std::string error;
	MeshFrame m;
	if (s.Read(index, "surface", Budget, bytes, error) != FrameStatus::Ready || !DecodeMesh(*bytes, Budget, s.Resolver(), m, error)) return -1.0e30;
	// The centre vertex of the 11 x 11 banner.
	return m.positions.size() == 3*121 ? Float(m.positions[3*60 + 1]) : -1.0e30;
}

bool CreateSyntheticUpdraftCache(const std::filesystem::path& dir, std::string& error)
{
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir.parent_path(), ec);
	AddTrustedCacheRoot(dir.parent_path(), error);
	error.clear();

	CacheDescription desc;
	desc.key = std::string(64, 'a');
	desc.epoch = std::string(64, 'b');
	desc.producer = "synthetic.updraft";
	desc.producerVersion = "v1";
	desc.firstIndex = 0;
	desc.count = 15;
	desc.startTime = 0.0;
	desc.interval = 1.0 / 30.0;
	desc.fidelity = "preview";
	desc.outputs = {{"volume", "grid.v1", {{"velocity", "m/s", "f32x3"}, {"temperature", "K", "f32"}}}};

	CacheWriter writer;
	if (!writer.Begin(dir, desc, "", false, Budget, error)) return false;

	// 4x4x4 grid spanning [-1, 1] x [0, 2] x [-1, 1] m with uniform upward velocity 2.5 m/s and 450 K temperature.
	// Channels must be sorted by name ("temperature" before "velocity"); constant blocks have 1 activity byte + 1 tuple.
	GridFrame g;
	{
		GridChannel temp;
		temp.name = "temperature";
		temp.units = "K";
		temp.components = 1;
		temp.origin = {{0, 0, 0}};
		temp.dimensions = {{4, 4, 4}};
		temp.indexToWorld = {{0.5, 0, 0, -1.0,  0, 0.5, 0, 0.0,  0, 0, 0.5, -1.0,  0, 0, 0, 1.0}};
		temp.background = {{FloatBits(450.0f), 0, 0}};
		GridBlock b;
		b.origin = {{0, 0, 0}};
		b.dimensions = {{4, 4, 4}};
		b.constant = true;
		b.active = {1};
		b.values = {FloatBits(450.0f)};
		temp.blocks.push_back(b);
		g.channels.push_back(temp);
	}
	{
		GridChannel vel;
		vel.name = "velocity";
		vel.units = "m/s";
		vel.components = 3;
		vel.origin = {{0, 0, 0}};
		vel.dimensions = {{4, 4, 4}};
		vel.indexToWorld = {{0.5, 0, 0, -1.0,  0, 0.5, 0, 0.0,  0, 0, 0.5, -1.0,  0, 0, 0, 1.0}};
		vel.background = {{0, FloatBits(2.5f), 0}};
		GridBlock b;
		b.origin = {{0, 0, 0}};
		b.dimensions = {{4, 4, 4}};
		b.constant = true;
		b.active = {1};
		b.values = {0, FloatBits(2.5f), 0};
		vel.blocks.push_back(b);
		g.channels.push_back(vel);
	}
	Bytes payload;
	if (!EncodeGrid(g, Budget, payload, error)) return false;
	for (std::int64_t idx = 0; idx < 15; ++idx) {
		if (!writer.Append(idx, "volume", idx * desc.interval, payload, error)) return false;
	}
	return writer.Seal(error);
}

// cloth.shell m3a.11 M2 (gas_sample version 2): an unsteady cache with 16 Hz frames: a uniform temperature rising
// linearly in time (T = 400 + 200 t K) in a sheared updraft (u = (0, 2.5 + 2 x, 0) m/s: |S| = 2 /s), 17^3 samples
// 0.125 m apart over [-1, 1] x [0, 2] x [-1, 1].
bool CreateUnsteadyCache(const std::filesystem::path& dir, std::string& error)
{
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir.parent_path(), ec);
	AddTrustedCacheRoot(dir.parent_path(), error);
	error.clear();
	CacheDescription desc;
	desc.key = std::string(64, 'c');
	desc.epoch = std::string(64, 'd');
	desc.producer = "synthetic.unsteady";
	desc.producerVersion = "v1";
	desc.firstIndex = 0;
	desc.count = 15;
	desc.startTime = 0.0;
	desc.interval = 1.0/16.0;
	desc.fidelity = "preview";
	desc.outputs = {{"volume", "grid.v1", {{"temperature", "K", "f32"}, {"velocity", "m/s", "f32x3"}}}};
	CacheWriter writer;
	if (!writer.Begin(dir, desc, "", false, Budget, error)) return false;
	const unsigned n = 17;
	const double h = 0.125;
	for (std::int64_t idx = 0; idx < 15; ++idx) {
		const double t = static_cast<double>(idx)*desc.interval;
		GridFrame g;
		for (int which = 0; which < 2; ++which) {
			GridChannel c;
			c.name = which ? "velocity" : "temperature";
			c.units = which ? "m/s" : "K";
			c.components = which ? 3 : 1;
			c.dimensions = {{n, n, n}};
			c.indexToWorld = {{h, 0, 0, -1.0, 0, h, 0, 0.0, 0, 0, h, -1.0, 0, 0, 0, 1.0}};
			GridBlock b;
			b.dimensions = c.dimensions;
			const std::size_t cells = std::size_t(n)*n*n;
			b.active.assign((cells + 7)/8, 0xff);
			if (cells % 8) b.active.back() = static_cast<std::uint8_t>((1u << (cells % 8)) - 1);
			for (unsigned k = 0; k < n; ++k) for (unsigned j = 0; j < n; ++j) for (unsigned i = 0; i < n; ++i) {
				const double x = -1.0 + h*i;
				if (which) { b.values.push_back(FloatBits(0.0f)); b.values.push_back(FloatBits(static_cast<float>(2.5 + 2*x))); b.values.push_back(FloatBits(0.0f)); }
				else b.values.push_back(FloatBits(static_cast<float>(400 + 200*t)));
			}
			c.blocks.push_back(b);
			g.channels.push_back(c);
		}
		Bytes payload;
		if (!EncodeGrid(g, Budget, payload, error) || !writer.Append(idx, "volume", t, payload, error)) return false;
	}
	return writer.Seal(error);
}
std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}
}

int main()
{
	std::string error;
	Check(RegisterBuiltinSolvers(error), "register", error);
	const char* env = std::getenv("RISE_M6_FIRE_CACHE");
	std::filesystem::path syntheticDir;
	std::filesystem::path root;
	if (env && *env) {
		root = env;
	} else {
		syntheticDir = std::filesystem::path(RISE::TestSupport::ScratchPath("rise_plume_banner_cache"));
		Check(CreateSyntheticUpdraftCache(syntheticDir, error), "create synthetic updraft cache", error);
		root = syntheticDir;
	}
	auto fire = std::make_shared<CacheSnapshot>();
	if (!CacheSnapshot::Open(root, std::size_t(256) << 20, *fire, error)) {
		Check(false, "open fire cache", error);
		return 1;
	}
	std::int64_t first = -1;
	double firstTime = 0;
	for (const auto& e : fire->Entries()) if (e.output == "volume" && (first < 0 || e.index < first)) { first = e.index; firstTime = e.time; }
	std::shared_ptr<const Bytes> bytes;
	GridFrame g;
	Check(first >= 0 && fire->Read(first, "volume", Budget, bytes, error) == FrameStatus::Ready && DecodeGrid(*bytes, Budget, g, error),
		"read a fire frame", error);
	const GridChannel* vel = nullptr;
	for (const auto& c : g.channels) {
		if (c.name == "velocity") vel = &c;
	}
	Check(vel && vel->components == 3, "a velocity channel");
	if (!vel) return 1;
	const auto& m = vel->indexToWorld;
	double best = -1, bx = 0, bz = 0, ylo = 1e30, yhi = -1e30, sw = 0, sx = 0, sz = 0;
	for (const auto& b : vel->blocks) for (std::uint32_t k = 0; k < b.dimensions[2]; ++k) for (std::uint32_t j = 0; j < b.dimensions[1]; ++j) {
		const double I[3] = {double(b.origin[0]), double(b.origin[1] + int(j)), double(b.origin[2] + int(k))};
		const double y = m[4]*I[0] + m[5]*I[1] + m[6]*I[2] + m[7];
		ylo = std::min(ylo, y); yhi = std::max(yhi, y);
	}
	const double spacing = std::fabs(m[5]) + std::fabs(m[4]) + std::fabs(m[6]);
	const double y = ylo + 0.55*(yhi - ylo), size = 0.4;
	for (const auto& b : vel->blocks) {
		for (std::uint32_t k = 0; k < b.dimensions[2]; ++k) for (std::uint32_t j = 0; j < b.dimensions[1]; ++j) for (std::uint32_t i = 0; i < b.dimensions[0]; ++i) {
			const std::size_t cell = b.constant ? 0 : i + b.dimensions[0]*(j + std::size_t(b.dimensions[1])*k);
			const double vy = Float(b.values[3*cell + 1]);
			const double I[3] = {double(b.origin[0] + int(i)), double(b.origin[1] + int(j)), double(b.origin[2] + int(k))};
			const double yc = m[4]*I[0] + m[5]*I[1] + m[6]*I[2] + m[7];
			if (std::fabs(yc - y) > spacing) continue;
			if (vy > best) best = vy;
			if (vy > 0) {
				const double w = vy*vy;
				sw += w; sx += w*(m[0]*I[0] + m[1]*I[1] + m[2]*I[2] + m[3]); sz += w*(m[8]*I[0] + m[9]*I[1] + m[10]*I[2] + m[11]);
			}
		}
	}
	if (sw > 0) { bx = sx/sw; bz = sz/sw; }
	// The legacy explicit coupling (aerodynamic_drag into surface_load) is tested with m3a.10's still-air model, as
	// it was written (cloth.shell m3a.11's default plate model takes the gas through gas_sample: below).
	auto banner = [&](bool) {
		return V::MapValue({{"mode", V::String("bake")}, {"vertices_u", V::Unsigned(11)}, {"vertices_v", V::Unsigned(11)},
			{"size_u", V::Float(size)}, {"size_v", V::Float(size)}, {"origin", Vec(bx - size/2, y, bz + size/2)},
			{"frames", V::Unsigned(13)}, {"material", V::String("silk-lightweight")}, {"air_model", V::String("normal")},
			{"pins", V::ArrayValue({V::MapValue({{"select", V::String("u0")}}), V::MapValue({{"select", V::String("u1")}})})}});
	};
	GroupPolicy p;
	auto build = [&](SimulationGroup& group, const V& drag) {
		PortConnection c;
		c.fromMember = "fire"; c.fromPort = "volume"; c.toMember = "banner"; c.toPort = "surface_load";
		c.adapter = AerodynamicDragAdapterId;
		c.adapterParameters = drag;
		c.auxiliary = {{"banner", "surface_state"}};
		return group.AddCachedMember("fire", fire, true, error) && group.SetCachedTimeOffset("fire", firstTime, error) &&
			group.AddMember("banner", CreateSolver(ClothSolverId, error), banner(true), error) && group.Connect(c, error) &&
			group.Configure(p, EmptySceneInputs(), error);
	};
	const V drag = V::MapValue({{"temperature_channel", V::String("temperature")}});
	SimulationGroup run;
	double upward = 0;
	int steps = 0;
	run.SetStepObserver([&](double, const SimulationGroup& grp) {
		FieldFrame f;
		std::string e;
		if (!grp.ServedValue(0) || !DecodeField(*grp.ServedValue(0), Budget, f, e)) return;
		double ty = 0;
		for (std::size_t k = 1; k < f.channels[0].values.size(); k += 3) ty += Float(f.channels[0].values[k]);
		upward += ty/static_cast<double>(f.channels[0].values.size()/3);
		++steps;
	});
	Check(build(run, drag) && run.Start(error) && run.Run(error), "the banner over the cached plume", error);
	upward /= std::max(1, steps);
	Check(run.MemberFidelity("banner") == "preview" && !run.CouplingLimit("banner").empty(),
		"a drag model through a port is preview", run.CouplingLimit("banner"));
	{
		SimulationGroup imp;
		GroupPolicy q; q.subIterations = 4; q.convergenceTolerance = 1e-6;
		PortConnection c;
		c.fromMember = "fire"; c.fromPort = "volume"; c.toMember = "banner"; c.toPort = "surface_load";
		c.adapter = AerodynamicDragAdapterId; c.adapterParameters = drag; c.auxiliary = {{"banner", "surface_state"}};
		Check(imp.AddCachedMember("fire", fire, true, error) && imp.AddMember("banner", CreateSolver(ClothSolverId, error), banner(true), error) &&
			imp.Connect(c, error) && imp.Configure(q, EmptySceneInputs(), error) && imp.MemberFidelity("banner") == "preview" &&
			imp.CouplingLimit("banner").find("model") != std::string::npos, "the drag model keeps an implicit coupling preview", imp.CouplingLimit("banner"));
	}
	SimulationGroup other;
	Check(build(other, V::MapValue({{"temperature_channel", V::String("temperature")}, {"normal_coefficient", V::Float(2)}})),
		"configure with another coefficient", error);
	SolverDescription alone;
	Check(CreateSolver(ClothSolverId, error)->Configure(banner(false), EmptySceneInputs(), alone, error) &&
		PrepareCacheDescription(alone, EmptySceneInputs(), "", error), "standalone banner", error);
	Check(run.Description("banner")->cache.key != other.Description("banner")->cache.key &&
		run.Description("banner")->cache.key != alone.cache.key, "the cache feed and the adapter's identity enter the banner's key");

	InProcessHost still(CreateSolver(ClothSolverId, error));
	Check(still.Configure(banner(false), EmptySceneInputs(), error) && still.Start(error) && still.StepToIndex(100, error), "still air", error);
	SimulationGroup ten;
	Check(build(ten, V::MapValue({{"temperature_channel", V::String("temperature")}, {"scale", V::Float(10)}})) && ten.Start(error) &&
		ten.Run(error), "ten times the drag", error);
	const double lifted = CentreHeight(*run.Snapshot("banner"), 12), sagged = CentreHeight(*still.Snapshot(), 12),
		strong = CentreHeight(*ten.Snapshot("banner"), 12);
	Check(upward > 0, "the plume's drag on the banner points up on average");
	Check(lifted > -1e20 && sagged > -1e20 && lifted != sagged, "the cached plume changes the banner");
	Check(strong > sagged, "a ten-times drag lifts the banner's centre above its still-air sag");
	// m3a.11: the plate air model fed by gas_sample on surface_air (the gas, not a load): the plume's updraft
	// lifts the banner above its sag in still air, both in the plate model; the link is keyed and preview.
	{
		auto plate = [&]() {
			return V::MapValue({{"mode", V::String("bake")}, {"vertices_u", V::Unsigned(11)}, {"vertices_v", V::Unsigned(11)},
				{"size_u", V::Float(size)}, {"size_v", V::Float(size)}, {"origin", Vec(bx - size/2, y, bz + size/2)},
				{"frames", V::Unsigned(13)}, {"material", V::String("silk-lightweight")},
				{"pins", V::ArrayValue({V::MapValue({{"select", V::String("u0")}}), V::MapValue({{"select", V::String("u1")}})})}});
		};
		SimulationGroup gas;
		PortConnection c;
		c.fromMember = "fire"; c.fromPort = "volume"; c.toMember = "banner"; c.toPort = "surface_air";
		c.adapter = GasSampleAdapterId;
		c.adapterParameters = V::MapValue({});
		c.auxiliary = {{"banner", "surface_state"}};
		Check(gas.AddCachedMember("fire", fire, true, error) && gas.SetCachedTimeOffset("fire", firstTime, error) &&
			gas.AddMember("banner", CreateSolver(ClothSolverId, error), plate(), error) && gas.Connect(c, error) &&
			gas.Configure(p, EmptySceneInputs(), error) && gas.Start(error) && gas.Run(error), "the plate banner in the cached plume's gas", error);
		InProcessHost calm(CreateSolver(ClothSolverId, error));
		Check(calm.Configure(plate(), EmptySceneInputs(), error) && calm.Start(error) && calm.StepToIndex(100, error), "the plate banner in still air", error);
		const double inGas = CentreHeight(*gas.Snapshot("banner"), 12), inStill = CentreHeight(*calm.Snapshot(), 12);
		std::printf("plate banner centre at 0.4 s: %.4f m in the plume's gas, %.4f m in still air\n", inGas, inStill);
		Check(inGas > inStill, "the plume's updraft, through gas_sample, lifts the plate banner above its still-air sag");
		Check(gas.MemberFidelity("banner") == "preview" && gas.Description("banner")->cache.key != calm.Description().cache.key,
			"the gas link is keyed and the plate model preview");
	}
	// cloth.shell m3a.11 M2 (gas_sample version 2) through a group from a cached member: the served gas is the frames
	// bracketing each macro step's midpoint, interpolated (a uniform T = 400 + 200 t: exactly T at the midpoint), with the
	// Smagorinsky energy of the cache's shear in its turbulence channel; the bake does not depend on the thread count and
	// resumes from a group checkpoint byte for byte.
	{
		const std::filesystem::path udir = RISE::TestSupport::ScratchPath("rise_plume_banner_unsteady");
		Check(CreateUnsteadyCache(udir, error), "create the unsteady cache", error);
		auto unsteady = std::make_shared<CacheSnapshot>();
		Check(CacheSnapshot::Open(udir, std::size_t(256) << 20, *unsteady, error), "open the unsteady cache", error);
		auto sheet = [&](unsigned vertices, unsigned threads) {
			return V::MapValue({{"mode", V::String("bake")}, {"vertices_u", V::Unsigned(vertices)}, {"vertices_v", V::Unsigned(vertices)},
				{"size_u", V::Float(0.4)}, {"size_v", V::Float(0.4)}, {"origin", Vec(-0.2, 1.0, 0.2)}, {"frames", V::Unsigned(13)},
				{"material", V::String("silk-lightweight")}, {"threads", V::Unsigned(threads)},
				{"pins", V::ArrayValue({V::MapValue({{"select", V::String("u0")}}), V::MapValue({{"select", V::String("u1")}})})}});
		};
		auto make = [&](SimulationGroup& group, unsigned vertices, unsigned threads, const V& params) {
			PortConnection c;
			c.fromMember = "fire"; c.fromPort = "volume"; c.toMember = "banner"; c.toPort = "surface_air";
			c.adapter = GasSampleAdapterId;
			c.adapterParameters = params;
			c.auxiliary = {{"banner", "surface_state"}};
			return group.AddCachedMember("fire", unsteady, true, error) && group.AddMember("banner", CreateSolver(ClothSolverId, error),
				sheet(vertices, threads), error) && group.Connect(c, error) && group.Configure(p, EmptySceneInputs(), error);
		};
		const double kExpected = SmagorinskySubgridEnergy(0.125, 2.0), dt = 1.0/30;
		SimulationGroup g1;
		double worstT = 0, worstK = 0;
		int served = 0;
		g1.SetStepObserver([&](double t, const SimulationGroup& grp) {
			FieldFrame f;
			std::string e;
			if (!grp.ServedValue(0) || !DecodeField(*grp.ServedValue(0), Budget, f, e) || f.channels.size() != 4) return;
			const double mid = t - 0.5*dt;   // the observer sees the step's end
			for (std::size_t q = 0; q < f.count; ++q) {
				worstT = std::max(worstT, std::fabs(Float(f.channels[1].values[q]) - (400 + 200*mid)));
				worstK = std::max(worstK, std::fabs(Float(f.channels[2].values[q]) - kExpected)/kExpected);
			}
			++served;
		});
		Check(make(g1, 11, 1, V::MapValue({})) && g1.Start(error) && g1.Run(error), "the banner in the unsteady cached gas", error);
		std::printf("unsteady cache through gas_sample: %d macro steps served; worst temperature error at the midpoint %.2e K, "
			"worst turbulence error %.2e (k = %.4e m^2/s^2)\n", served, worstT, worstK, kExpected);
		Check(served >= 12 && worstT < 1e-3, "the group serves the cached gas interpolated to each macro step's midpoint", std::to_string(worstT));
		Check(served >= 12 && worstK < 1e-5, "the served turbulence is the cache's Smagorinsky energy", std::to_string(worstK));
		{
			std::string e;
			auto synthetic = CreatePortAdapter(GasSampleAdapterId, V::MapValue({}), PortAdapterContext{}, e);
			auto exact = CreatePortAdapter(GasSampleAdapterId, V::MapValue({{"turbulence", V::String("none")}}), PortAdapterContext{}, e);
			Check(g1.MemberFidelity("banner") == "preview" && synthetic && synthetic->Fidelity() == "preview" && exact &&
				exact->Fidelity() == "predictive", "the synthetic turbulence makes the gas link a model (preview); without it exact", e);
		}
		// Thread counts (a 25 x 25 banner: the pool splits it) and a group checkpoint after 5 macro steps.
		SimulationGroup one, four, head, tail;
		Check(make(one, 25, 1, V::MapValue({})) && one.Start(error) && one.Run(error) &&
			make(four, 25, 4, V::MapValue({})) && four.Start(error) && four.Run(error), "1 and 4 threads in the unsteady gas", error);
		Check(Digests(*one.Snapshot("banner")) == Digests(*four.Snapshot("banner")) && one.Snapshot("banner")->EntryCount() == 13,
			"1 and 4 threads give identical frames in the interpolated, turbulent gas");
		Bytes state;
		bool stepped = make(head, 25, 4, V::MapValue({})) && head.Start(error);
		for (int k = 0; stepped && k < 5; ++k) stepped = head.StepMacro(error);
		Check(stepped && head.Checkpoint(state, error) && make(tail, 25, 4, V::MapValue({})) && tail.Restore(state, error) && tail.Run(error),
			"checkpoint the group after 5 macro steps and resume", error);
		auto a = Digests(*one.Snapshot("banner")), b = Digests(*head.Snapshot("banner")), c = Digests(*tail.Snapshot("banner"));
		b.insert(c.begin(), c.end());
		Check(a == b, "a group checkpoint resumes the interpolated, turbulent gas byte for byte");
		// m3a.11's sample and hold (time_interpolation hold, turbulence none) takes the unbracketed path, unchanged.
		SimulationGroup held, other;
		Check(make(held, 11, 1, V::MapValue({{"time_interpolation", V::String("hold")}, {"turbulence", V::String("none")}})) &&
			held.Start(error) && held.Run(error) && make(other, 11, 1, V::MapValue({{"turbulence", V::String("none")}})) &&
			other.Start(error) && other.Run(error), "held and interpolated gas without turbulence", error);
		Check(Digests(*held.Snapshot("banner")) != Digests(*other.Snapshot("banner")) &&
			held.Description("banner")->cache.key != other.Description("banner")->cache.key &&
			other.Description("banner")->cache.key != g1.Description("banner")->cache.key,
			"the time reconstruction and the turbulence change the gas and enter the key");
		// A cloth that cannot take a gas refuses surface_air at Configure (before any step).
		SimulationGroup normal;
		PortConnection cn;
		cn.fromMember = "fire"; cn.fromPort = "volume"; cn.toMember = "banner"; cn.toPort = "surface_air";
		cn.adapter = GasSampleAdapterId; cn.auxiliary = {{"banner", "surface_state"}};
		V::Members np = sheet(11, 1).GetMap();
		np.emplace_back("air_model", V::String("normal"));
		Check(normal.AddCachedMember("fire", unsteady, true, error) && normal.AddMember("banner", CreateSolver(ClothSolverId, error),
			V::MapValue(np), error) && normal.Connect(cn, error) && !normal.Configure(p, EmptySceneInputs(), error) &&
			error.find("air_model plate") != std::string::npos, "air_model normal refuses surface_air at the group's Configure", error);
		std::error_code ec;
		std::filesystem::remove_all(udir, ec);
	}
	if (!syntheticDir.empty()) {
		std::error_code ec;
		std::filesystem::remove_all(syntheticDir, ec);
	}
	if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulationPlumeBannerTest: all checks passed\n";
	return 0;
}
