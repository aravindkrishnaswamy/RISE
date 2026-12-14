#include "pch.h"
#include "SceneSimulation.h"
#include "SimulationHost.h"
#include "SimulationWorker.h"
#include "SimulationParameterSchema.h"
#include "SimulationGroup.h"
#include "Cloth/ClothSolver.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>

#include <algorithm>
#include <functional>
#include <future>
#include <set>

namespace RISE { namespace Simulation {
namespace {
using V = RISECBOR64::Value;
namespace fs = std::filesystem;
constexpr std::size_t manifestBudget = std::size_t(256) << 20;

bool Fail(std::string& error, const std::string& message)
{
	error = message;
	return false;
}

// ------------------------------------------------------------------ M6: coupling syntax

std::vector<std::string> Tokens(const std::string& text)
{
	std::istringstream in(text);
	std::vector<std::string> out;
	std::string t;
	while (in >> t) out.push_back(t);
	return out;
}

bool SplitDotted(const std::string& s, std::string& a, std::string& b)
{
	const auto dot = s.find('.');
	if (dot == std::string::npos || dot == 0 || dot + 1 == s.size()) return false;
	a = s.substr(0, dot);
	b = s.substr(dot + 1);
	return true;
}

// `key=value` adapter parameters: a number, TRUE/FALSE, a comma list of
// names, or text.
V ParameterValue(const std::string& v)
{
	char* end = nullptr;
	const double x = std::strtod(v.c_str(), &end);
	if (!v.empty() && end && *end == '\0') return V::Float(x);
	if (v == "TRUE" || v == "true") return V::Bool(true);
	if (v == "FALSE" || v == "false") return V::Bool(false);
	if (v.find(',') != std::string::npos) {
		V::Values list;
		std::string item;
		std::istringstream in(v);
		while (std::getline(in, item, ',')) if (!item.empty()) list.push_back(V::String(item));
		return V::ArrayValue(list);
	}
	return V::String(v);
}

// The tail of a connection: [via <adapter> [key=value ...]] [aux <member>.<port> ...]
// [time_offset <s>] (port_source: the upstream cache is read at its time = this one's + s).
bool ParseVia(const std::vector<std::string>& t, std::size_t i, PortConnection& c, const std::string& where, std::string& error)
{
	V::Members params;
	while (i < t.size()) {
		if (t[i] == "via") {
			if (i + 1 >= t.size() || !c.adapter.empty()) return Fail(error, where + ": `via` names one adapter");
			c.adapter = t[i + 1];
			i += 2;
			while (i < t.size() && t[i] != "aux" && t[i] != "via" && t[i] != "time_offset") {
				const auto eq = t[i].find('=');
				if (eq == std::string::npos || eq == 0) return Fail(error, where + ": adapter parameters are key=value, not `" + t[i] + "`");
				params.emplace_back(t[i].substr(0, eq), ParameterValue(t[i].substr(eq + 1)));
				++i;
			}
		} else if (t[i] == "time_offset") {
			char* end = nullptr;
			if (i + 1 >= t.size()) return Fail(error, where + ": `time_offset` takes seconds");
			(void)std::strtod(t[i + 1].c_str(), &end);
			if (!end || *end != '\0') return Fail(error, where + ": `time_offset` takes seconds");
			i += 2;   // read by TimeOffsetOf
		} else if (t[i] == "aux") {
			std::string m, port;
			if (i + 1 >= t.size() || !SplitDotted(t[i + 1], m, port)) return Fail(error, where + ": `aux` names <member>.<port>");
			c.auxiliary.emplace_back(m, port);
			i += 2;
		} else return Fail(error, where + ": unexpected `" + t[i] + "`");
	}
	c.adapterParameters = V::MapValue(params);
	return true;
}

double TimeOffsetOf(const std::string& text)
{
	const auto t = Tokens(text);
	for (std::size_t i = 0; i + 1 < t.size(); ++i) if (t[i] == "time_offset") return std::strtod(t[i + 1].c_str(), nullptr);
	return 0;
}

// `connect <a>.<port> -> <b>.<port> [via ...] [aux ...]`
bool ParseConnect(const std::string& text, PortConnection& c, std::string& error)
{
	const auto t = Tokens(text);
	const std::string where = "connect `" + text + "`";
	if (t.size() < 3 || t[1] != "->" || !SplitDotted(t[0], c.fromMember, c.fromPort) || !SplitDotted(t[2], c.toMember, c.toPort))
		return Fail(error, where + ": expected `<member>.<port> -> <member>.<port> [via <adapter> [key=value ...]] [aux <member>.<port>]`");
	return ParseVia(t, 3, c, where, error);
}

// `port_source <port> from <simulation>.<output> [via ...] [aux ...]` on `downstream`.
bool ParsePortSource(const std::string& text, const std::string& downstream, PortConnection& c, std::string& error)
{
	const auto t = Tokens(text);
	const std::string where = "port_source `" + text + "`";
	if (t.size() < 3 || t[1] != "from" || !SplitDotted(t[2], c.fromMember, c.fromPort))
		return Fail(error, where + ": expected `<port> from <simulation>.<output> [via <adapter> [key=value ...]] [aux <member>.<port>]`");
	c.toMember = downstream;
	c.toPort = t[0];
	if (!ParseVia(t, 3, c, where, error)) return false;
	// The drag model (and m3a.11's gas_sample) reads the loaded surface: the downstream's own state unless stated.
	if ((c.adapter == "aerodynamic_drag" || c.adapter == "gas_sample") && c.auxiliary.empty())
		c.auxiliary.emplace_back(downstream, "surface_state");
	return true;
}

std::vector<std::string> TextList(const V* v)
{
	std::vector<std::string> out;
	if (v && v->GetType() == V::Array) for (const V& e : v->GetArray()) if (e.GetType() == V::Text) out.push_back(e.GetText());
	return out;
}
double RealOf(const V& m, const char* key, double fallback)
{
	const V* v = m.Find(key);
	return v && v->GetType() == V::Float64 ? v->GetFloat() : v && v->GetType() == V::UnsignedInteger ?
		static_cast<double>(v->GetIntegerArgument()) : fallback;
}
std::string TextOf(const V& m, const char* key, const std::string& fallback)
{
	const V* v = m.Find(key);
	return v && v->GetType() == V::Text ? v->GetText() : fallback;
}

bool GroupPolicyOf(const V& m, GroupPolicy& p, std::string& error)
{
	const std::string kind = TextOf(m, "policy", "staggered"), order = TextOf(m, "order", "gauss-seidel");
	if (kind != "staggered" && kind != "implicit") return Fail(error, "policy is staggered or implicit");
	if (order != "gauss-seidel" && order != "jacobi") return Fail(error, "order is gauss-seidel or jacobi");
	p.order = order == "jacobi" ? ExchangeOrder::Jacobi : ExchangeOrder::GaussSeidel;
	p.macroStep = RealOf(m, "macro_step", 0);
	p.memberOrder = Tokens(TextOf(m, "member_order", ""));
	// M7b: `owned <owner> <partner> [<partner> ...]` (GroupPolicy::ownedExchanges).
	for (const std::string& line : TextList(m.Find("owned"))) {
		const auto t = Tokens(line);
		if (t.size() < 2) return Fail(error, "owned names an owner and at least one partner: `" + line + "`");
		GroupPolicy::OwnedExchange e;
		e.owner = t[0];
		e.partners.assign(t.begin() + 1, t.end());
		p.ownedExchanges.push_back(e);
	}
	if (kind == "implicit") {
		p.subIterations = static_cast<unsigned>(RealOf(m, "sub_iterations", 30));
		p.convergenceTolerance = RealOf(m, "tolerance", 1e-6);
		p.relaxation = RealOf(m, "relaxation", 1);
		const V* a = m.Find("aitken");
		p.aitken = a && a->GetType() == V::Boolean ? a->GetBoolean() : true;
		p.onNonConvergence = TextOf(m, "on_non_convergence", "fail") == "halve" ? GroupPolicy::NonConvergence::Halve :
			GroupPolicy::NonConvergence::Fail;
		p.minimumMacroStep = RealOf(m, "minimum_macro_step", 0);
		p.absoluteTolerance = RealOf(m, "absolute_tolerance", 0);
		if (p.subIterations < 2) return Fail(error, "an implicit group needs sub_iterations of at least 2");
	}
	return true;
}
} // namespace

const char* const kSimulationGroupKeyword = "simulation_group";

std::vector<std::string> SceneGroupLiveMembers(const SceneSimulationSpec& spec)
{
	if (spec.keyword == kSimulationGroupKeyword) return TextList(spec.parameters.Find("members"));
	if (!spec.portSources.empty()) return {spec.name};
	return {};
}

const SceneSimulationSpec* SceneGroupOf(const std::vector<SceneSimulationSpec>& specs, const std::string& simulation)
{
	for (const auto& s : specs) {
		if (s.keyword != kSimulationGroupKeyword) continue;
		const auto members = SceneGroupLiveMembers(s);
		if (std::find(members.begin(), members.end(), simulation) != members.end()) return &s;
	}
	return nullptr;
}

bool SceneSimulationCoupled(const std::vector<SceneSimulationSpec>& specs, const SceneSimulationSpec& spec)
{
	return SceneGroupOf(specs, spec.name) != nullptr || !spec.portSources.empty();
}

const SceneSimulationSpec* SceneCoupledRunOf(const std::vector<SceneSimulationSpec>& specs, const SceneSimulationSpec& spec)
{
	if (spec.keyword == kSimulationGroupKeyword) return &spec;
	if (const SceneSimulationSpec* group = SceneGroupOf(specs, spec.name)) return group;
	return spec.portSources.empty() ? nullptr : &spec;
}

bool BuildSceneGroup(const SceneSimulationSpec& spec, const std::vector<SceneSimulationPlan>& plans, SimulationGroup& group,
	std::string& error)
{
	auto planOf = [&](const std::string& name) -> const SceneSimulationPlan* {
		for (const auto& p : plans) if (p.spec && p.spec->name == name) return &p;
		return nullptr;
	};
	auto live = [&](const std::string& name) -> bool {
		const SceneSimulationPlan* p = planOf(name);
		if (!p) return Fail(error, "no simulation named " + name);
		if (p->spec->solverId.empty()) return Fail(error, name + " has no solver to run");
		if (!p->configured || !p->inputs) return Fail(error, name + " is not configured: " + p->error);
		V parameters;
		if (!SceneSimulationParameters(*p->spec, parameters, error)) return false;
		auto solver = CreateSolver(p->spec->solverId, error);
		return solver && group.AddMember(name, std::move(solver), parameters, error) && group.SetMemberInputs(name, *p->inputs, error);
	};
	GroupPolicy policy;
	std::vector<PortConnection> connections;
	if (spec.keyword == kSimulationGroupKeyword) {
		const auto members = SceneGroupLiveMembers(spec);
		if (members.empty()) return Fail(error, "simulation_group " + spec.name + " names no members");
		for (const auto& m : members) {
			// One coupled run per simulation (SceneCoupledRunOf): a member couples only
			// through the group's connect lines, and a port_source line of its own would
			// be a second coupling the group's run does not make.
			const SceneSimulationPlan* p = planOf(m);
			if (p && p->spec && !p->spec->portSources.empty())
				return Fail(error, "simulation_group " + spec.name + ": member " + m + " has port_source lines; a "
					"group member is coupled only through the group's connect lines");
			if (!live(m)) return Fail(error, "simulation_group " + spec.name + ": " + error);
		}
		for (const auto& line : TextList(spec.parameters.Find("connect"))) {
			PortConnection c;
			if (!ParseConnect(line, c, error)) return false;
			connections.push_back(c);
		}
		if (!GroupPolicyOf(spec.parameters, policy, error)) return Fail(error, "simulation_group " + spec.name + ": " + error);
	} else {
		// The caller passes SceneCoupledRunOf's run: here, a simulation with port_source lines.
		if (spec.portSources.empty()) return Fail(error, spec.name + " is not coupled");
		if (!live(spec.name)) return false;
		std::set<std::string> cached;
		for (const auto& line : spec.portSources) {
			PortConnection c;
			if (!ParsePortSource(line, spec.name, c, error)) return Fail(error, spec.name + ": " + error);
			if (!cached.count(c.fromMember)) {
				const SceneSimulationPlan* up = planOf(c.fromMember);
				if (!up) return Fail(error, spec.name + ": port_source reads an unknown simulation " + c.fromMember);
				auto snapshot = std::make_shared<CacheSnapshot>();
				if (!CacheSnapshot::Open(up->spec->cacheDir, manifestBudget, *snapshot, error) || !snapshot->Complete())
					return Fail(error, spec.name + ": the cache of " + c.fromMember + " is not complete (" + error + ")");
				if (!group.AddCachedMember(c.fromMember, snapshot, up->spec->solverId.empty(), error) ||
					!group.SetCachedTimeOffset(c.fromMember, TimeOffsetOf(line), error)) return false;
				cached.insert(c.fromMember);
			}
			connections.push_back(c);
		}
	}
	for (const auto& c : connections) if (!group.Connect(c, error)) return false;
	return group.Configure(policy, EmptySceneInputs(), error);
}

bool SceneCouplingPreflight(const SceneSimulationSpec& spec, const std::vector<SceneSimulationSpec>& specs, std::string& error)
{
	std::vector<PortConnection> connections;
	if (spec.keyword == kSimulationGroupKeyword) {
		for (const auto& line : TextList(spec.parameters.Find("connect"))) {
			PortConnection c;
			if (ParseConnect(line, c, error)) connections.push_back(c);   // a malformed line fails where the group is built
		}
	} else for (const auto& line : spec.portSources) {
		PortConnection c;
		if (ParsePortSource(line, spec.name, c, error)) connections.push_back(c);
	}
	error.clear();
	for (const auto& c : connections) {
		if (c.toPort != ClothAirPortName) continue;
		const SceneSimulationSpec* to = nullptr;
		for (const auto& s : specs) if (s.name == c.toMember) to = &s;
		if (!to || to->solverId != ClothSolverId) continue;
		V parameters;
		std::string why;
		if (!SceneSimulationParameters(*to, parameters, why)) continue;   // refused when it is configured
		if (!ClothAcceptsGas(parameters, why)) return Fail(error, to->name + ": " + why);
	}
	return true;
}

const char* SceneSimulationStateName(SceneSimulationState s)
{
	switch (s) {
	case SceneSimulationState::Missing: return "missing";
	case SceneSimulationState::Baking: return "baking";
	case SceneSimulationState::Partial: return "partial";
	case SceneSimulationState::Complete: return "complete";
	case SceneSimulationState::Stale: return "stale";
	case SceneSimulationState::Unchecked: return "unchecked";
	case SceneSimulationState::Failed: break;
	}
	return "failed";
}

bool SceneSimulationParameters(const SceneSimulationSpec& spec, V& parameters, std::string& error)
{
	const ParameterSchema* schema = FindSolverSchema(spec.solverId);
	if (schema && schema->completeParameters) return schema->completeParameters(spec.parameters, parameters, error);
	parameters = spec.parameters;
	return true;
}

namespace {
// SceneSimulationStatus::configuration.
std::string ConfigurationDigest(const SceneSimulationSpec& spec, const ISceneInputs* inputs)
{
	Bytes parameters, encoded;
	std::string ignored;
	if (!RISECBOR64::Encode(spec.parameters, parameters, &ignored)) return std::string();
	V::Values names, sources;
	for (const auto& n : spec.sceneInputs) names.push_back(V::String(n));
	for (const auto& p : spec.portSources) sources.push_back(V::String(p));
	const ParameterSchema* schema = FindSolverSchema(spec.solverId);
	const std::string version = schema ? schema->solverVersion : std::string();
	if (!RISECBOR64::Encode(V::ArrayValue({V::String("rise.scene-simulation.configuration.v1"), V::String(spec.keyword),
		V::String(spec.solverId), V::String(version), V::BytesValue(parameters), V::ArrayValue(names), V::ArrayValue(sources)}), encoded, &ignored)) return std::string();
	std::string digest = RISECBOR64::SHA256Hex(encoded);
	if (version.empty() || !spec.portSources.empty() || (!inputs && !spec.sceneInputs.empty())) return digest;
	V::Values identities;
	for (const auto& n : spec.sceneInputs) {
		std::string hash;
		if (!inputs->Identity(n, hash, ignored)) return digest;
		identities.push_back(V::String(hash));
	}
	if (!RISECBOR64::Encode(V::ArrayValue(identities), encoded, &ignored)) return digest;
	return digest + "." + RISECBOR64::SHA256Hex(encoded);
}

}

bool SameConfiguration(const std::string& requested, const std::string& now)
{
	return CompleteConfiguration(requested) ? requested == now : !requested.empty() && now.substr(0, now.find('.')) == requested;
}

namespace {
// The description of a simulation whose cache says it was baked for `configuration`: what the cache
// and its job record hold, without Configure.
bool DescribeFromCache(const SceneSimulationSpec& spec, const std::string& configuration, const V& parameters, SolverDescription& d)
{
	std::string recorded, key, jobKey, ignored;
	CacheSnapshot snapshot;
	if (!CompleteConfiguration(configuration) || !ReadSceneConfigurationRecord(spec.cacheDir, recorded, key, ignored) ||
		recorded != configuration || !CacheSnapshot::Open(spec.cacheDir, manifestBudget, snapshot, ignored) ||
		snapshot.Description().key != key ||
		!ReadWorkerJobRecord(spec.cacheDir, d.solverId, d.version, d.effectiveParameters, jobKey, ignored) || jobKey != key) return false;
	d.cache = snapshot.Description();
	const ParameterSchema* schema = FindSolverSchema(spec.solverId);
	d.capabilities.interactive = schema && schema->estimateSetup && schema->estimateSetup(parameters, 0).interactive;
	return true;
}
}

namespace { constexpr char notYet[] = "not evaluated yet"; }

// Whether an Interactive call may configure these simulations (together: a group's members) now; their
// estimated seconds count against the window's allowance.  No estimate: free (fire, whose key is
// predicted without Configure).
bool SceneSimulationGraph::MayConfigureNow(const std::vector<const SceneSimulationPlan*>& plans, std::string& why)
{
	double seconds = 0;
	std::uint64_t bytes = 0;
	std::string size;
	for (const SceneSimulationPlan* plan : plans) {
		const SceneSimulationSpec& spec = *plan->spec;
		const ParameterSchema* schema = FindSolverSchema(spec.solverId);
		if (!schema || !schema->estimateSetup) continue;
		V parameters;
		if (!SceneSimulationParameters(spec, parameters, why)) return false;
		std::uint64_t inputBytes = 0;
		for (const auto& n : spec.sceneInputs) {
			std::shared_ptr<const Bytes> sample;
			std::string codec, ignored;
			if (plan->inputs && plan->inputs->Sample(n, 0.0, sample, codec, ignored) && sample) inputBytes += sample->size();
		}
		const SetupEstimate e = schema->estimateSetup(parameters, inputBytes);
		seconds += e.configureSeconds;
		bytes += e.configureBytes;
		size += (size.empty() ? "" : " + ") + e.size;
	}
	std::lock_guard<std::mutex> hold(mutex_);
	if (!(seconds <= limitSeconds_) || bytes > limitBytes_) {
		char text[160];
		std::snprintf(text, sizeof(text), "about %.0f s and %.1f GiB; the limits are %.0f s and %.0f GiB", std::max(1.0, seconds),
			static_cast<double>(bytes)/1073741824.0, limitSeconds_, static_cast<double>(limitBytes_)/1073741824.0);
		why = "too large to evaluate here (" + size + ": " + text + "); sim_bake works it out";
		return false;
	}
	const auto now = std::chrono::steady_clock::now();
	if (now - windowStart_ > window_) { windowStart_ = now; windowSeconds_ = 0; }
	if (windowSeconds_ > 0 && windowSeconds_ + seconds > limitSeconds_) {
		why = std::string(notYet) + " (" + size + "): several simulations here are large, and they are worked out a few at a time; ask again in ten seconds";
		return false;
	}
	windowSeconds_ += seconds;
	return true;
}

bool SceneSimulationGraph::ConfigureGroup(const SceneSimulationSpec& spec, const std::vector<SceneSimulationPlan>& plans,
	const SimulationEffort effort, GroupMemo& out, bool& notEvaluated, std::string& error)
{
	notEvaluated = false;
	const std::vector<std::string> live = SceneGroupLiveMembers(spec);
	// Everything the coupled run's description depends on: the couplings as authored, each live
	// member's own key, each cached one's manifest.
	Bytes encoded;
	V::Values sources, members;
	std::vector<const SceneSimulationPlan*> configured;
	for (const auto& line : spec.portSources) sources.push_back(V::String(line));
	for (const auto& p : plans) {
		const std::string& name = p.spec->name;
		if (std::find(live.begin(), live.end(), name) != live.end()) {
			members.push_back(V::ArrayValue({V::String(name), V::String(p.configured ? p.description.cache.key : std::string())}));
			configured.push_back(&p);
			continue;
		}
		bool coupled = false;
		for (const auto& line : spec.portSources) {
			PortConnection c;
			std::string ignored;
			coupled = coupled || (ParsePortSource(line, spec.name, c, ignored) && c.fromMember == name);
		}
		if (!coupled) continue;
		CacheSnapshot snapshot;
		std::string ignored;
		members.push_back(V::ArrayValue({V::String(name), V::String("cache"),
			V::String(CacheSnapshot::Open(p.spec->cacheDir, manifestBudget, snapshot, ignored) ? snapshot.Digest() : std::string())}));
	}
	if (!RISECBOR64::Encode(V::ArrayValue({V::String(spec.name), V::String(spec.keyword), spec.keyword == kSimulationGroupKeyword ?
		spec.parameters : V::MapValue({}), V::ArrayValue(sources), V::ArrayValue(members)}), encoded, &error)) return false;
	const std::string key = RISECBOR64::SHA256Hex(encoded);
	{
		std::lock_guard<std::mutex> hold(mutex_);
		const auto it = groupMemo_.find(key);
		if (it != groupMemo_.end() && (effort != SimulationEffort::Full || !it->second.deferred)) { out = it->second; return true; }
	}
	if (effort == SimulationEffort::Interactive) {
		if (Refused(key, error)) return false;
		if (!MayConfigureNow(configured, error)) { notEvaluated = true; return false; }
	}
	const EvidenceDeferral deferral(effort != SimulationEffort::Full);
	SimulationGroup group;
	if (!BuildSceneGroup(spec, plans, group, error)) { Refuse(key, error); return false; }
	GroupMemo result;
	for (const auto& name : live)
		if (const SolverDescription* d = group.Description(name)) result.members[name] = *d;
	result.identity = group.GroupIdentity();
	result.deferred = deferral.Skipped();
	for (auto& m : result.members) m.second.evidenceDeferred = result.deferred;
	std::lock_guard<std::mutex> hold(mutex_);
	groupMemo_[key] = result;
	out = std::move(result);
	return true;
}

bool SceneSimulationGraph::Configure(const SceneSimulationSpec& spec, const ISceneInputs& inputs,
	const std::string& configuration, const SimulationEffort effort, SolverDescription& d, bool& keyUnknown, bool& notEvaluated, std::string& error)
{
	keyUnknown = notEvaluated = false;
	const ParameterSchema* schema = FindSolverSchema(spec.solverId);
	V parameters;
	if (!SceneSimulationParameters(spec, parameters, error)) return false;
	// A solver keyed by prediction (no in-process Configure) also depends on
	// what its last bake derived.
	V baked;
	bool haveBaked = false;
	if (schema && schema->predictEffectiveParameters) {
		std::string solver, version, key, ignored;
		haveBaked = ReadWorkerJobRecord(spec.cacheDir, solver, version, baked, key, ignored) &&
			solver == spec.solverId && version == schema->solverVersion;
	}
	// Memo key: solver, the parameters, the identity of every scene input the
	// spec names (which is everything the solver can read), and a prediction's
	// baked values.
	Bytes params;
	if (!RISECBOR64::Encode(parameters, params, &error)) return false;
	V::Values identities;
	for (const auto& name : spec.sceneInputs) {
		std::string hash;
		if (!inputs.Identity(name, hash, error)) return Fail(error, "scene input `" + name + "`: " + error);
		identities.push_back(V::ArrayValue({V::String(name), V::String(hash)}));
	}
	Bytes memo, bakedBytes;
	if (haveBaked && !RISECBOR64::Encode(baked, bakedBytes, &error)) return false;
	if (!RISECBOR64::Encode(V::ArrayValue({V::String(spec.solverId), V::BytesValue(params),
		V::ArrayValue(identities), V::BytesValue(bakedBytes)}), memo, &error)) return false;
	const std::string memoKey = RISECBOR64::SHA256Hex(memo);
	{
		std::lock_guard<std::mutex> hold(mutex_);
		// A description whose evidence was left out does not serve a Full request.
		const auto it = memo_.find(memoKey);
		if (it != memo_.end() && (effort != SimulationEffort::Full || !it->second.evidenceDeferred)) { d = it->second; return true; }
	}
	SolverDescription candidate;
	const EvidenceDeferral deferral(effort != SimulationEffort::Full);
	if (schema && schema->predictEffectiveParameters) {
		// Keyed without Configure (the schema's prediction); the worker's
		// Configure remains authoritative, so a wrong prediction reads as stale.
		std::uint64_t frames = 0;
		if (!schema->predictEffectiveParameters(parameters, haveBaked ? &baked : nullptr, candidate.effectiveParameters,
			frames, error)) {
			keyUnknown = !haveBaked;
			return false;
		}
		candidate.solverId = spec.solverId;
		candidate.version = schema->solverVersion;
		candidate.cache.count = frames;
		for (const auto& o : schema->outputs) candidate.cache.outputs.push_back({o.name, o.codec, {}});
		if (!MakeCacheKey(candidate.solverId, candidate.version, candidate.effectiveParameters, {}, candidate.cache.key, error))
			return false;
		if (schema->describeUnkeyed) schema->describeUnkeyed(candidate.effectiveParameters, candidate);   // M5c
	} else {
		if (effort == SimulationEffort::Interactive) {
			if (Refused(memoKey, error)) return false;
			SceneSimulationPlan self;
			self.spec = &spec;
			self.inputs = std::shared_ptr<const ISceneInputs>(std::shared_ptr<const ISceneInputs>(), &inputs);   // not owned
			if (!MayConfigureNow({&self}, error)) {
				if (DescribeFromCache(spec, configuration, parameters, candidate)) { error.clear(); d = std::move(candidate); return true; }
				notEvaluated = true;
				d.capabilities.interactive = schema->estimateSetup(parameters, 0).interactive;   // it may be run live all the same
				return false;
			}
		}
		auto solver = CreateSolver(spec.solverId, error);
		if (!solver) return false;
		if (!solver->Configure(parameters, inputs, candidate, error) || !PrepareCacheDescription(candidate, inputs, "", error)) {
			Refuse(memoKey, error);
			return false;
		}
		candidate.evidenceDeferred = deferral.Skipped();
	}
	std::lock_guard<std::mutex> hold(mutex_);
	++configures_;
	memo_[memoKey] = candidate;
	d = std::move(candidate);
	return true;
}

SceneSimulationGraph::SceneSimulationGraph() : limitSeconds_(kInProcessConfigureSeconds), limitBytes_(kInProcessConfigureBytes) {}

void SceneSimulationGraph::ForTest_SetInteractiveLimits(const double seconds, const std::uint64_t bytes, const unsigned windowMilliseconds)
{
	std::lock_guard<std::mutex> hold(mutex_);
	limitSeconds_ = seconds;
	limitBytes_ = bytes;
	window_ = std::chrono::milliseconds(windowMilliseconds);
}

bool SceneSimulationGraph::Refused(const std::string& key, std::string& error) const
{
	std::lock_guard<std::mutex> hold(mutex_);
	const auto it = refused_.find(key);
	if (it == refused_.end() || std::chrono::steady_clock::now() >= it->second.until) return false;
	error = it->second.error;
	return true;
}

void SceneSimulationGraph::Refuse(const std::string& key, const std::string& error)
{
	std::lock_guard<std::mutex> hold(mutex_);
	Refusal& r = refused_[key];
	r.error = error;
	r.until = std::chrono::steady_clock::now() + window_*(6u << std::min(r.times, 8u));
	++r.times;
}

std::size_t SceneSimulationGraph::MemoSize() const
{
	std::lock_guard<std::mutex> hold(mutex_);
	return memo_.size();
}

std::uint64_t SceneSimulationGraph::ConfigureCount() const
{
	std::lock_guard<std::mutex> hold(mutex_);
	return configures_;
}

void SceneSimulationGraph::ClearMemo()
{
	std::lock_guard<std::mutex> hold(mutex_);
	memo_.clear();
	groupMemo_.clear();
	refused_.clear();
}

bool SceneSimulationGraph::Plan(const std::vector<SceneSimulationSpec>& specs, const ISceneInputProvider& provider,
	std::vector<SceneSimulationPlan>& plans, std::string& error, const SimulationEffort effort)
{
	const EvidenceDeferral deferral(effort != SimulationEffort::Full);   // no coupling evidence is prefetched either
	plans.clear();
	std::map<std::string, std::size_t> byName;
	for (std::size_t i = 0; i < specs.size(); ++i) {
		if (!byName.emplace(specs[i].name, i).second) return Fail(error, "two simulations are named " + specs[i].name);
	}
	// Direct dependencies of each simulation, through its scene inputs.
	std::vector<std::vector<std::string>> upstream(specs.size());
	for (std::size_t i = 0; i < specs.size(); ++i) {
		for (const auto& input : specs[i].sceneInputs) {
			std::vector<std::string> deps;
			if (!provider.InputDependencies(input, deps, error))
				return Fail(error, "simulation " + specs[i].name + ", scene input `" + input + "`: " + error);
			for (const auto& d : deps) {
				if (!byName.count(d)) return Fail(error, "simulation " + specs[i].name + " reads `" + input +
					"`, which depends on an unknown simulation " + d);
				if (std::find(upstream[i].begin(), upstream[i].end(), d) == upstream[i].end()) upstream[i].push_back(d);
			}
		}
	}
	// M6: a group depends on its members; a port_source on the simulation it reads.
	for (std::size_t i = 0; i < specs.size(); ++i) {
		std::vector<std::string> deps;
		if (specs[i].keyword == kSimulationGroupKeyword) deps = SceneGroupLiveMembers(specs[i]);
		for (const auto& line : specs[i].portSources) {
			PortConnection c;
			if (!ParsePortSource(line, specs[i].name, c, error)) return Fail(error, "simulation " + specs[i].name + ": " + error);
			deps.push_back(c.fromMember);
		}
		for (const auto& d : deps) {
			if (!byName.count(d)) return Fail(error, "simulation " + specs[i].name + " couples with an unknown simulation " + d);
			if (std::find(upstream[i].begin(), upstream[i].end(), d) == upstream[i].end()) upstream[i].push_back(d);
		}
	}
	// Depth-first topological order (upstream first), refusing cycles.
	std::vector<int> mark(specs.size(), 0);   // 0 new, 1 on the stack, 2 done
	std::vector<std::size_t> order;
	std::function<bool(std::size_t, std::vector<std::string>&)> visit =
		[&](std::size_t i, std::vector<std::string>& path) -> bool {
		if (mark[i] == 2) return true;
		path.push_back(specs[i].name);
		if (mark[i] == 1) {
			std::string cycle;
			for (const auto& p : path) cycle += (cycle.empty() ? "" : " -> ") + p;
			return Fail(error, "simulation dependency cycle: " + cycle);
		}
		mark[i] = 1;
		for (const auto& d : upstream[i]) if (!visit(byName[d], path)) return false;
		mark[i] = 2;
		path.pop_back();
		order.push_back(i);
		return true;
	};
	for (std::size_t i = 0; i < specs.size(); ++i) {
		std::vector<std::string> path;
		if (!visit(i, path)) return false;
	}
	// A1 (docs/SIMULATION_PERFORMANCE.md): the coupling evidence of each group's kind (the sorted
	// adapters of its connections) is computed on another thread while the members are configured.
	// The futures wait in their destructors, so nothing outlives the plan.
	std::vector<std::future<void>> prefetch;
	for (const auto& spec : specs) {
		if (spec.keyword != kSimulationGroupKeyword) continue;
		std::set<std::string> adapters;
		bool known = true;
		for (const auto& line : TextList(spec.parameters.Find("connect"))) {
			PortConnection c;
			std::string ignored;
			if (!ParseConnect(line, c, ignored) || c.adapter.empty()) { known = false; break; }
			adapters.insert(c.adapter);
		}
		if (!known || adapters.empty()) continue;
		std::string kind;
		for (const auto& a : adapters) kind += (kind.empty() ? "" : "+") + a;
		std::future<void> f = PrefetchCouplingEvidence(kind);
		if (f.valid()) prefetch.push_back(std::move(f));
	}
	std::map<std::string, std::string> keys;   // expected key by simulation
	for (const std::size_t i : order) {
		const SceneSimulationSpec& spec = specs[i];
		SceneSimulationPlan plan;
		plan.spec = &spec;
		plan.upstream = upstream[i];
		plan.configuration = ConfigurationDigest(spec, nullptr);
		if (spec.keyword == kSimulationGroupKeyword) {
			// M6: the members' keys and labels are the group's.
			GroupMemo group;
			std::string why;
			const auto members = SceneGroupLiveMembers(spec);
			const auto memberOf = [&members](const SceneSimulationPlan& p) {
				return std::find(members.begin(), members.end(), p.spec->name) != members.end(); };
			// A member with port_source lines of its own is refused whatever the sizes (BuildSceneGroup's
			// refusal, made before the limits of a status can leave the group `unchecked`).
			for (const auto& m : members)
				for (const auto& p : plans)
					if (p.spec->name == m && !p.spec->portSources.empty() && why.empty())
						why = "simulation_group " + spec.name + ": member " + m + " has port_source lines; a "
							"group member is coupled only through the group's connect lines";
			if (!why.empty()) {
				plan.error = why;
				plans.push_back(std::move(plan));
				continue;
			}
			for (const auto& p : plans)
				if (memberOf(p) && p.notEvaluated && why.empty()) why = p.spec->name + " is " + p.error;
			plan.notEvaluated = !why.empty();
			if (!plan.notEvaluated && ConfigureGroup(spec, plans, effort, group, plan.notEvaluated, why)) {
				for (auto& p : plans) {
					const auto d = group.members.find(p.spec->name);
					if (d == group.members.end()) continue;
					const bool deferred = p.description.evidenceDeferred || d->second.evidenceDeferred;
					p.description = d->second;
					p.description.evidenceDeferred = deferred;
					keys[p.spec->name] = d->second.cache.key;
				}
				plan.configured = true;
				plan.description.solverId = kSimulationGroupKeyword;
				plan.description.cache.key = group.identity;
				keys[spec.name] = group.identity;
			} else {
				plan.error = why;
				// A member's key is the coupled run's: without the group, no member's is known.
				if (plan.notEvaluated) for (auto& p : plans) {
					if (!memberOf(p) || !p.configured) continue;
					p.notEvaluated = true;
					p.configured = false;
					p.error = "coupled in " + spec.name + ": " + why;
					keys.erase(p.spec->name);
				}
			}
			plans.push_back(std::move(plan));
			continue;
		}
		if (spec.solverId.empty()) {
			// A foreign producer: its key is whatever its cache says.
			CacheSnapshot snapshot;
			std::string ignored;
			if (CacheSnapshot::Open(spec.cacheDir, manifestBudget, snapshot, ignored))
				keys[spec.name] = snapshot.Description().key;
			plan.configured = true;
			plans.push_back(std::move(plan));
			continue;
		}
		std::map<std::string, std::string> upstreamKeys;
		bool upstreamOk = true;
		for (const auto& d : plan.upstream) {
			const auto k = keys.find(d);
			const SceneSimulationPlan* up = nullptr;
			for (const auto& p : plans) if (p.spec->name == d) up = &p;
			SceneSimulationStatus upState;
			if (up) InspectSceneSimulation(*up, upState);
			if (up && (up->notEvaluated || upState.notEvaluated)) {
				upstreamOk = false;
				plan.notEvaluated = true;
				plan.error = "reads " + d + ", which is " + up->error;
				break;
			}
			if (k == keys.end() || k->second.empty() || !up || upState.state != SceneSimulationState::Complete) {
				upstreamOk = false;
				plan.waitingForUpstream = true;
				plan.error = "waits for upstream simulation " + d + " (" +
					(up ? SceneSimulationStateName(upState.state) : "unplanned") + ")";
				break;
			}
			upstreamKeys[d] = k->second;
		}
		if (upstreamOk) {
			std::string why;
			plan.inputs = provider.Capture(spec.sceneInputs, upstreamKeys, why);
			if (plan.inputs) plan.configuration = ConfigurationDigest(spec, plan.inputs.get());
			if (!plan.inputs) plan.error = "scene inputs: " + why;
			else if (!Configure(spec, *plan.inputs, plan.configuration, effort, plan.description, plan.keyUnknown, plan.notEvaluated, why))
				plan.error = (plan.keyUnknown ? "key unknown until the first bake: " : plan.notEvaluated ? "" : "configure: ") + why;
			else {
				plan.configured = true;
				keys[spec.name] = plan.description.cache.key;
			}
		}
		const SceneSimulationSpec* coupledRun = SceneCoupledRunOf(specs, spec);
		if (coupledRun && coupledRun != &spec && !spec.portSources.empty()) {
			// A group member with port_source lines of its own: its group refuses it
			// (BuildSceneGroup), and it has no key of its own to show meanwhile.  The refusal is
			// the reason whatever its size: not `unchecked` (doc 93 P5), which a bake would clear.
			plan.configured = false;
			plan.waitingForUpstream = false;
			plan.keyUnknown = false;
			plan.notEvaluated = false;
			plan.error = "coupling: a member of simulation_group " + coupledRun->name + " cannot have port_source "
				"lines; a group member is coupled only through the group's connect lines";
			keys.erase(spec.name);
		}
		if (plan.configured && coupledRun == &spec) {
			// M6: fed one-way from caches (its own port_source run, not a group member's,
			// which its group keys): the key covers each upstream cache and adapter.
			std::vector<SceneSimulationPlan> view;
			for (const auto& p : plans) {
				SceneSimulationPlan q;
				q.spec = p.spec; q.configured = p.configured; q.inputs = p.inputs; q.error = p.error;
				view.push_back(q);
			}
			SceneSimulationPlan self;
			self.spec = plan.spec; self.configured = true; self.inputs = plan.inputs;
			self.description.cache.key = plan.description.cache.key;
			view.push_back(self);
			GroupMemo group;
			std::string why;
			if (!ConfigureGroup(spec, view, effort, group, plan.notEvaluated, why)) {
				plan.configured = false;
				plan.error = plan.notEvaluated ? why : "coupling: " + why;
				keys.erase(spec.name);
			} else {
				const bool deferred = plan.description.evidenceDeferred || group.deferred;
				plan.description = group.members[spec.name];
				plan.description.evidenceDeferred = deferred;
				keys[spec.name] = plan.description.cache.key;
			}
		}
		plans.push_back(std::move(plan));
	}
	return true;
}

namespace {
// "parameters changed (<members>)" naming the top-level effective-parameter
// members that differ (a collider shows as the solver's derived member, e.g.
// cloth's `colliders`); "" when equal; "configuration changed" when they
// cannot be compared.
std::string ParameterChange(const V& baked, const V& now)
{
	std::string ignored;
	Bytes a, b;
	if (!RISECBOR64::Encode(baked, a, &ignored) || !RISECBOR64::Encode(now, b, &ignored)) return "configuration changed";
	if (a == b) return std::string();
	std::string names;
	if (baked.GetType() == V::Map && now.GetType() == V::Map) {
		std::set<std::string> keys;
		for (const auto& m : baked.GetMap()) keys.insert(m.first);
		for (const auto& m : now.GetMap()) keys.insert(m.first);
		for (const auto& k : keys) {
			const V* x = baked.Find(k);
			const V* y = now.Find(k);
			Bytes ex, ey;
			if (x) RISECBOR64::Encode(*x, ex, &ignored);
			if (y) RISECBOR64::Encode(*y, ey, &ignored);
			if (!x || !y || ex != ey) names += (names.empty() ? "" : ", ") + k;
		}
	}
	return names.empty() ? "parameters changed" : "parameters changed (" + names + ")";
}

// What a group's member recorded when the group baked (the manifest each
// recorded member's directory holds, SimulationGroup::WriteGroupManifests).
struct GroupMemberRecord {
	std::string solver, version;
	V parameters;
	bool haveParameters = false;
	std::string key;
};
struct GroupRecord {
	std::string identity;
	std::map<std::string, GroupMemberRecord> members;
};
bool ReadGroupRecord(const fs::path& directory, GroupRecord& record)
{
	Bytes bytes;
	std::string error;
	V v;
	if (!ReadSidecarFile(directory, kGroupManifestName, std::size_t(16) << 20, bytes, error) ||
		!RISECBOR64::DecodeCanonical(bytes, v, &error) || v.GetType() != V::Map) return false;
	const V* identity = v.Find("identity");
	const V* members = v.Find("members");
	if (!identity || identity->GetType() != V::Text || !members || members->GetType() != V::Array) return false;
	record.identity = identity->GetText();
	for (const auto& m : members->GetArray()) {
		const V* name = m.Find("name");
		if (m.GetType() != V::Map || !name || name->GetType() != V::Text) continue;
		GroupMemberRecord r;
		if (const V* x = m.Find("solver")) if (x->GetType() == V::Text) r.solver = x->GetText();
		if (const V* x = m.Find("version")) if (x->GetType() == V::Text) r.version = x->GetText();
		if (const V* x = m.Find("key")) if (x->GetType() == V::Text) r.key = x->GetText();
		if (const V* x = m.Find("parameters")) { r.parameters = *x; r.haveParameters = true; }
		record.members[name->GetText()] = std::move(r);
	}
	return true;
}

// Why one member's own configuration differs from what the group baked: ""
// when its solver, version and effective parameters are the same.
std::string MemberOwnChange(const GroupMemberRecord& baked, const SceneSimulationPlan& plan)
{
	if (baked.solver != plan.description.solverId || baked.version != plan.description.version) return "solver version changed";
	if (!baked.haveParameters) return "configuration changed";
	return ParameterChange(baked.parameters, plan.description.effectiveParameters);
}

// The specific reason a member of a group is stale (the job record a single
// simulation has does not exist for it): its own solver, version or
// parameters; another member's; the coupling (connections, policy, adapters);
// its scene inputs.  "configuration changed" when the cache predates the
// record of parameters.
std::string GroupMemberStaleReason(const SceneSimulationPlan& plan, const SceneSimulationSpec& group,
	const std::vector<SceneSimulationPlan>& plans)
{
	GroupRecord record;
	if (!ReadGroupRecord(plan.spec->cacheDir, record)) return "configuration changed";
	const auto self = record.members.find(plan.spec->name);
	if (self == record.members.end()) return "configuration changed";
	if (self->second.solver.empty() && !self->second.haveParameters) return "configuration changed";   // baked before parameters were recorded
	const std::string own = MemberOwnChange(self->second, plan);
	if (!own.empty()) return own;
	for (const auto& other : record.members) {
		if (other.first == plan.spec->name) continue;
		for (const auto& p : plans) {
			if (!p.spec || p.spec->name != other.first || !p.configured) continue;
			const std::string why = MemberOwnChange(other.second, p);
			if (!why.empty() && why != "configuration changed") return "member " + other.first + ": " + why;
		}
	}
	for (const auto& p : plans) {
		if (p.spec != &group) continue;
		if (p.configured && p.description.cache.key != record.identity) return "coupling changed (connections, policy or adapters)";
	}
	if (!plan.spec->sceneInputs.empty()) {
		std::string names;
		for (const auto& n : plan.spec->sceneInputs) names += (names.empty() ? "" : ", ") + n;
		return "scene input changed (" + names + ")";
	}
	return "configuration changed";
}
} // namespace

namespace {
// M5c: why the cache's key differs from the configuration's, from the job
// record the worker wrote beside the cache (solver, version, effective
// parameters).  The key covers exactly those plus the scene inputs'
// identities, so equal parameters mean an input changed.
std::string StaleReason(const SceneSimulationSpec& spec, const SceneSimulationPlan& plan)
{
	std::string solver, version, key, ignored;
	V baked;
	if (!ReadWorkerJobRecord(spec.cacheDir, solver, version, baked, key, ignored)) return "configuration changed";
	if (solver != plan.description.solverId || version != plan.description.version) return "solver version changed";
	const std::string changed = ParameterChange(baked, plan.description.effectiveParameters);
	if (!changed.empty()) return changed;
	if (spec.sceneInputs.empty()) return "configuration changed";
	std::string names;
	for (const auto& n : spec.sceneInputs) names += (names.empty() ? "" : ", ") + n;
	return "scene input changed (" + names + ")";
}
} // namespace

std::string FormatSimulationEstimate(const SceneSimulationStatus& status)
{
	std::string out;
	if (status.wallEstimate > 0) {
		const double t = status.wallEstimate;
		char buf[64];
		if (t < 90) std::snprintf(buf, sizeof(buf), "%.0f s", std::max(1.0, t));
		else if (t < 5400) std::snprintf(buf, sizeof(buf), "%.0f min", t / 60);
		else if (t < 48 * 3600) std::snprintf(buf, sizeof(buf), "%.0f h", t / 3600);
		else std::snprintf(buf, sizeof(buf), "%.0f d", t / 86400);
		out = std::string("\u2248 ") + buf;
	}
	if (status.memoryEstimate > 0) {
		const double m = static_cast<double>(status.memoryEstimate);
		char buf[64];
		if (m >= 1e9) std::snprintf(buf, sizeof(buf), "%.1f GB", m / 1e9);
		else std::snprintf(buf, sizeof(buf), "%.0f MB", std::max(1.0, m / 1e6));
		out += (out.empty() ? std::string("\u2248 ") : std::string(", ")) + buf;
	}
	return out;
}

void InspectSceneSimulation(const SceneSimulationPlan& plan, SceneSimulationStatus& s)
{
	const SceneSimulationSpec& spec = *plan.spec;
	s = SceneSimulationStatus();
	s.name = spec.name;
	s.keyword = spec.keyword;
	s.solverId = spec.solverId;
	s.cacheDir = spec.cacheDir;
	s.upstream = plan.upstream;
	s.inputs = spec.sceneInputs;
	s.configuration = plan.configuration;
	s.notEvaluated = plan.notEvaluated;
	s.pending = plan.notEvaluated && plan.error.find(notYet) != std::string::npos;   // also what reads such a one
	// GUI status pass: the couplings as authored (a group's connect lines and
	// ownership, then any port_source lines).
	if (spec.keyword == kSimulationGroupKeyword) {
		for (const auto& line : TextList(spec.parameters.Find("connect"))) s.connections.push_back(line);
		for (const auto& line : TextList(spec.parameters.Find("owned"))) s.connections.push_back("owned " + line);
	}
	for (const auto& line : spec.portSources) s.connections.push_back("port_source " + line);
	if (plan.configured && !spec.solverId.empty()) {
		const auto& d = plan.description;
		s.fidelityLimit = d.capabilities.fidelityLimit;
		// A coupled member's reason is worked out from evidence too.
		const bool coupled = std::find(d.inputs.begin(), d.inputs.end(), std::string(kCouplingInput)) != d.inputs.end();
		if (d.evidenceDeferred && (s.fidelityLimit.empty() || coupled))
			s.fidelityLimit = "no label yet: the validation cases for these settings have not been run here (a bake runs them)";
		s.expectedKey = d.cache.key;
		s.interactive = d.capabilities.interactive;
		s.backend = d.capabilities.backend;
		s.memoryEstimate = d.capabilities.memoryEstimate;
		s.costEstimate = d.capabilities.costEstimate;
		s.framesTotal = d.cache.count;
		s.startTime = d.cache.startTime;
		s.interval = d.cache.interval;
		if (s.costEstimate > 0 && s.framesTotal > 0)   // M5c: a bake simulates from 0 to the last frame
			s.wallEstimate = s.costEstimate * (std::max(0.0, s.startTime) +
				s.interval * static_cast<double>(s.framesTotal - 1));
	}
	std::string error;
	const CacheState disk = InspectCache(spec.cacheDir, manifestBudget, error);
	if (disk == CacheState::Corrupt) {
		s.state = SceneSimulationState::Failed;
		s.error = "cache " + spec.cacheDir.string() + " is corrupt: " + error;
		return;
	}
	CacheSnapshot snapshot;
	bool open = false;
	if (disk != CacheState::Missing) {
		std::string why;
		open = CacheSnapshot::Open(spec.cacheDir, manifestBudget, snapshot, why);
		if (!open && disk != CacheState::Baking) {
			s.state = SceneSimulationState::Failed;
			s.error = "cache " + spec.cacheDir.string() + ": " + why;
			return;
		}
	}
	if (open) {
		const auto& d = snapshot.Description();
		s.cacheKey = d.key;
		s.fidelity = d.fidelity;
		s.evidenceScope = d.evidenceScope;
		s.evidenceCases = static_cast<std::uint32_t>(d.evidence.size());
		if (plan.description.evidenceDeferred && s.fidelityLimit.rfind("no label yet", 0) == 0)
			s.fidelityLimit = d.fidelity == "predictive" ? std::string() : "`rise-sim status` of the scene works out why (its validation cases have not been run here)";
		const auto outputs = d.outputs.size();
		s.framesAvailable = outputs ? snapshot.Entries().size() / outputs : 0;
		if (spec.solverId.empty()) {
			s.expectedKey = d.key;
			s.framesTotal = d.count;
			s.startTime = d.startTime;
			s.interval = d.interval;
		}
	}
	if (plan.notEvaluated) {
		s.interactive = plan.description.capabilities.interactive;
		s.state = disk == CacheState::Missing ? SceneSimulationState::Missing :
			disk == CacheState::Baking ? SceneSimulationState::Baking : SceneSimulationState::Unchecked;
		s.error = plan.error;
		if (open && s.framesTotal == 0) {   // what the cache holds, for a display
			s.framesTotal = snapshot.Description().count;
			s.startTime = snapshot.Description().startTime;
			s.interval = snapshot.Description().interval;
		}
		return;
	}
	if (plan.keyUnknown) {
		s.state = disk == CacheState::Missing ? SceneSimulationState::Missing :
			disk == CacheState::Baking ? SceneSimulationState::Baking : SceneSimulationState::Stale;
		s.error = plan.error;
		if (s.state == SceneSimulationState::Stale) s.staleReason = plan.error;
		return;
	}
	if (plan.waitingForUpstream) {
		s.state = disk == CacheState::Missing ? SceneSimulationState::Missing :
			disk == CacheState::Baking ? SceneSimulationState::Baking : SceneSimulationState::Stale;
		s.upstreamOutOfDate = true;
		s.error = plan.error;
		if (s.state == SceneSimulationState::Stale) s.staleReason = "upstream out of date";
		return;
	}
	if (!plan.configured) {
		s.state = SceneSimulationState::Failed;
		s.error = plan.error;
		return;
	}
	if (disk == CacheState::Missing) {
		s.state = SceneSimulationState::Missing;
		return;
	}
	if (disk == CacheState::Baking) { s.state = SceneSimulationState::Baking; return; }
	if (!spec.solverId.empty() && s.cacheKey != s.expectedKey) {
		s.state = SceneSimulationState::Stale;
		s.staleReason = StaleReason(spec, plan);
		return;
	}
	if (disk == CacheState::Complete) { s.state = SceneSimulationState::Complete; return; }
	// Partial: a bake that failed (and was not resumed) says so in its status sidecar.
	WorkerStatus worker;
	std::string ignored;
	if (ReadWorkerStatus(spec.cacheDir, worker, ignored) && worker.state == "failed") {
		s.state = SceneSimulationState::Failed;
		s.error = "the last bake failed: " + worker.lastError;
		return;
	}
	s.state = SceneSimulationState::Partial;
}

bool SceneSimulationGraph::Describe(const std::vector<SceneSimulationSpec>& specs,
	const ISceneInputProvider& provider, std::vector<SceneSimulationStatus>& statuses, std::string& error, const SimulationEffort effort)
{
	statuses.clear();
	std::vector<SceneSimulationPlan> plans;
	if (!Plan(specs, provider, plans, error, effort)) return false;
	std::vector<SceneSimulationStatus> ordered;
	ordered.reserve(plans.size());
	for (const auto& plan : plans) {
		SceneSimulationStatus s;
		InspectSceneSimulation(plan, s);
		ordered.push_back(std::move(s));
	}
	// A member of a simulation_group has no job record (the group baked it), so
	// its reason comes from the group manifest beside its cache.
	for (std::size_t i = 0; i < ordered.size(); ++i) {
		if (ordered[i].state != SceneSimulationState::Stale || ordered[i].staleReason != "configuration changed") continue;
		if (plans[i].spec->keyword == kSimulationGroupKeyword) continue;
		const SceneSimulationSpec* run = SceneCoupledRunOf(specs, *plans[i].spec);
		if (run && run->keyword == kSimulationGroupKeyword)
			ordered[i].staleReason = GroupMemberStaleReason(plans[i], *run, plans);
	}
	// Phase 0 slice 1f: live playback refuses a coupled simulation (it runs only in its
	// coupled run), so the status does not offer one as interactive.
	for (std::size_t i = 0; i < ordered.size(); ++i)
		if (SceneSimulationCoupled(specs, *plans[i].spec)) ordered[i].interactive = false;
	// Propagation: plans are in dependency order, so each upstream is final.
	for (std::size_t i = 0; i < ordered.size(); ++i) {
		for (const auto& u : ordered[i].upstream) {
			for (std::size_t j = 0; j < i; ++j) {
				if (ordered[j].name != u) continue;
				if (ordered[i].notEvaluated) continue;   // unknown, not out of date
				if (ordered[j].state != SceneSimulationState::Complete || ordered[j].upstreamOutOfDate) {
					ordered[i].upstreamOutOfDate = true;
					// M5c: an input that changed because its upstream did is the upstream's doing.
					if (ordered[i].staleReason.rfind("scene input changed", 0) == 0)
						ordered[i].staleReason = "upstream out of date";
				}
			}
		}
	}
	// M6: a group's state is its members' (complete only when all are).
	for (auto& g : ordered) {
		if (g.keyword != kSimulationGroupKeyword) continue;
		if (g.state == SceneSimulationState::Failed && !g.error.empty()) continue;
		bool all = true, any = false, stale = false, baking = false, failed = false, unchecked = false;
		for (const auto& m : g.upstream)
			for (const auto& s : ordered) if (s.name == m) {
				all = all && s.state == SceneSimulationState::Complete;
				any = any || s.state != SceneSimulationState::Missing;
				stale = stale || s.state == SceneSimulationState::Stale;
				unchecked = unchecked || s.state == SceneSimulationState::Unchecked;
				baking = baking || s.state == SceneSimulationState::Baking;
				failed = failed || s.state == SceneSimulationState::Failed;
				g.framesAvailable = std::max(g.framesAvailable, s.framesAvailable);
				g.framesTotal = std::max(g.framesTotal, s.framesTotal);
				if (g.fidelity.empty() || s.fidelity == "preview") {
					g.fidelity = s.fidelity;
					g.evidenceScope = s.evidenceScope;
					g.evidenceCases = s.evidenceCases;
					g.fidelityLimit = s.fidelityLimit;
				}
			}
		if (stale) {
			// The group's own reason: each stale member's, by name.
			g.staleReason.clear();
			for (const auto& m : g.upstream)
				for (const auto& s : ordered)
					if (s.name == m && s.state == SceneSimulationState::Stale)
						g.staleReason += (g.staleReason.empty() ? "" : "; ") + m + ": " + s.staleReason;
		}
		g.state = all ? SceneSimulationState::Complete : failed ? SceneSimulationState::Failed : baking ? SceneSimulationState::Baking :
			stale ? SceneSimulationState::Stale : unchecked ? SceneSimulationState::Unchecked : any ? SceneSimulationState::Partial : SceneSimulationState::Missing;
		g.upstreamOutOfDate = false;
	}
	// Report in declaration order.
	for (const auto& spec : specs)
		for (auto& s : ordered) if (s.name == spec.name) statuses.push_back(s);
	return true;
}

} }
