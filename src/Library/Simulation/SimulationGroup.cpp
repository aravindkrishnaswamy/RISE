//////////////////////////////////////////////////////////////////////
//
//  SimulationGroup.cpp - Multi-solver co-stepping group host supporting
//  explicit Jacobi/Gauss-Seidel, implicit Aitken-relaxed sub-iteration,
//  owned-implicit exchanges, cache recording, and checkpointing.
//
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

// Simulation M6: see SimulationGroup.h.
#include "pch.h"
#include "SimulationGroup.h"
#include "SimulationField.h"
#include "SimulationGrid.h"
#include "SimulationMesh.h"
#include "SimulationPortAdapters.h"
#include "SimulationTransform.h"
#include "Cloth/ClothSolver.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <limits>

namespace RISE { namespace Simulation {

const char* const kCouplingInput = "rise.coupling";
const char* const kGroupManifestName = "rise-sim.group.cbor";

namespace {
using V = RISECBOR64::Value;
namespace fs = std::filesystem;
constexpr const char* StateFormat = "rise.simulation.group.state.v1";
constexpr const char* StateFormatV2 = "rise.simulation.group.state.v2";
constexpr double SimQuantum = 0x1p-22;
double QuantizeTime(double t)
{
	return std::round(t / SimQuantum) * SimQuantum;
}

// A live solver may finish inside the requested macro interval. Its last
// offer then averages only the time it actually advanced, while the receiver
// still integrates over the whole group interval. Cached and warm-start
// rates retain their existing full-interval interpretation.
double OfferedDoseDuration(bool cached, double offerTime, double start, double end)
{
	return !cached && offerTime > start && offerTime < end ? offerTime - start : end - start;
}

bool Fail(std::string& error, const std::string& message) { error = message; return false; }

double FromF32(std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }
std::uint32_t F32(double x) { const float f = static_cast<float>(x); std::uint32_t b; std::memcpy(&b, &f, 4); return b; }

std::string Hash(const V& value)
{
	Bytes encoded;
	if (!RISECBOR64::Encode(value, encoded, nullptr)) return std::string();
	return RISECBOR64::SHA256Hex(encoded);
}

// ------------------------------------------------------------------ coupling evidence registry

struct EvidenceEntry {
	std::string kind;
	std::function<bool(Evidence&, std::string&)> compute;
	bool seed = false;   // the built-in fire+parcels placeholder: a registration replaces it
	bool done = false, ok = false;
	Evidence evidence;
	std::string error;
};
struct EvidenceRegistry {
	std::mutex mutex;
	std::vector<std::shared_ptr<EvidenceEntry>> entries;
};
// Phase 3 (spec Appendix A §7 Phase 3, RegisterCouplingEvidence): the fire
// (fire.methane) and dispersed.parcels exchange runs over the canonical
// multiphase port schemas (§5.2 item 3), which name the coupling kind of a
// direct connection (DirectCouplingKind).  Its evidence is registered here so
// every such group reports it.  No computed, digest-bound coupling case has
// been chosen by the owner yet, so the evidence carries no case and the
// coupling stays preview: predictive qualification fails closed.
const char* const kMultiphasePortKinds[] = {"bed_deposition", "continuum_sources", "medium_state"};
bool FireParcelsCouplingEvidence(Evidence& e, std::string&)
{
	e = Evidence();
	e.fidelity = "preview";
	e.conditions = {{"exchange", {"bed_deposition", "continuum_sources", "medium_state"}}};
	e.scope = "fire.methane with dispersed.parcels over medium_state, continuum_sources and bed_deposition; "
		"the evidence cases that let this coupling earn predictive are owner-pending (no computed, digest-bound "
		"case exists), so it stays preview";
	return true;
}
EvidenceRegistry& Registry()
{
	static EvidenceRegistry r;
	static std::once_flag seeded;
	std::call_once(seeded, [] {
		// Every non-empty set of the multiphase kinds, with or without the species router on
		// continuum_sources (the kind a member's closure reads, sorted and joined by '+').
		const std::vector<std::string> tokens = {"bed_deposition", "continuum_sources", "medium_state",
			"species_source_router"};
		for (unsigned mask = 1; mask < (1u << tokens.size()); ++mask) {
			if (mask == 8u) continue;   // the router alone is not this coupling
			std::string kind;
			for (std::size_t t = 0; t < tokens.size(); ++t)
				if (mask & (1u << t)) kind += (kind.empty() ? "" : "+") + tokens[t];
			auto entry = std::make_shared<EvidenceEntry>();
			entry->kind = kind;
			entry->compute = FireParcelsCouplingEvidence;
			entry->seed = true;
			r.entries.push_back(entry);
		}
	});
	return r;
}
// A direct connection's coupling kind: the canonical multiphase port quantity it
// carries, else "direct".
std::string DirectCouplingKind(const PortDeclaration& accept)
{
	for (const char* q : kMultiphasePortKinds) if (accept.quantity == q) return q;
	return "direct";
}

// ------------------------------------------------------------------ payload vectors (residuals, relaxation)

// The numbers a payload carries, in a fixed order (decode with the resolver).
// The numbers a payload carries, in a fixed order (decode with the resolver),
// and per number its group: one per field or grid channel, per transform
// quantity (position, orientation, velocity, angular velocity), per mesh
// array (positions, velocities).  Relaxation factors are per group.
bool PayloadVector(const std::string& codec, const Bytes& bytes, const StaticPayloadResolver& resolve,
	std::vector<double>& v, std::vector<int>& group, std::string& error)
{
	v.clear();
	group.clear();
	auto put = [&](double x, int g) { v.push_back(x); group.push_back(g); };
	if (codec == "field.v1") {
		FieldFrame f;
		if (!DecodeField(bytes, SimulationGridCodecBudget(), f, error)) return false;
		for (std::size_t c = 0; c < f.channels.size(); ++c) for (auto w : f.channels[c].values) put(FromF32(w), static_cast<int>(c));
	} else if (codec == TransformCodec) {
		TransformFrame f;
		if (!DecodeTransforms(bytes, SimulationGridCodecBudget(), f, error)) return false;
		for (const auto& b : f.bodies) {
			for (double x : b.position) put(x, 0);
			for (double x : b.orientation) put(x, 1);
			for (double x : b.velocity) put(x, 2);
			for (double x : b.angularVelocity) put(x, 3);
		}
	} else if (codec == "mesh.v1" || codec == "mesh.v2") {
		MeshFrame m;
		if (!DecodeMesh(bytes, SimulationGridCodecBudget(), resolve, m, error)) return false;
		for (auto w : m.positions) put(FromF32(w), 0);
		for (auto w : m.velocities) put(FromF32(w), 1);
	} else if (codec == "grid.v1") {
		GridFrame g;
		if (!DecodeGrid(bytes, SimulationGridCodecBudget(), g, error)) return false;
		for (std::size_t c = 0; c < g.channels.size(); ++c) {
			for (auto w : g.channels[c].background) put(FromF32(w), static_cast<int>(c));
			for (const auto& b : g.channels[c].blocks) for (auto w : b.values) put(FromF32(w), static_cast<int>(c));
		}
	} else return Fail(error, "no numeric view of codec " + codec);
	return true;
}

// The payload with its numbers replaced (same structure); false when the
// codec or the payload (a mesh referencing a static topology) cannot be rebuilt.
bool ReplaceVector(const std::string& codec, const Bytes& bytes, const std::vector<double>& v,
	std::shared_ptr<const Bytes>& out, std::string& error)
{
	auto result = std::make_shared<Bytes>();
	std::size_t k = 0;
	auto next = [&]() {
		const double x = k < v.size() ? v[k++] : 0.0;
		return x == 0 ? 0.0 : x;
	};
	if (codec == "field.v1") {
		FieldFrame f;
		if (!DecodeField(bytes, SimulationGridCodecBudget(), f, error)) return false;
		for (auto& c : f.channels) for (auto& w : c.values) w = F32(next());
		if (!EncodeField(f, SimulationGridCodecBudget(), *result, error)) return false;
	} else if (codec == TransformCodec) {
		TransformFrame f;
		if (!DecodeTransforms(bytes, SimulationGridCodecBudget(), f, error)) return false;
		for (auto& b : f.bodies) {
			for (double& x : b.position) x = next();
			for (double& x : b.orientation) x = next();
			for (double& x : b.velocity) x = next();
			for (double& x : b.angularVelocity) x = next();
			if (!CanonicalQuaternion(b.orientation)) return Fail(error, "relaxed orientation degenerate");
		}
		if (!EncodeTransforms(f, SimulationGridCodecBudget(), *result, error)) return false;
	} else if (codec == "mesh.v1" || codec == "mesh.v2") {
		MeshTopology top;
		if (!PeekMeshTopology(bytes, top, error) || !top.reference.empty()) return Fail(error, "only self-contained meshes are relaxed");
		MeshFrame m;
		if (!DecodeMesh(bytes, SimulationGridCodecBudget(), m, error)) return false;
		for (auto& w : m.positions) w = F32(next());
		for (auto& w : m.velocities) w = F32(next());
		if (codec == "mesh.v1") {
			if (!EncodeMesh(m, SimulationGridCodecBudget(), *result, error)) return false;
		} else {
			Bytes fixed;
			std::string digest;
			if (!EncodeMeshV2(m, MeshStaticLayout(), SimulationGridCodecBudget(), *result, fixed, digest, error))
				return false;
		}
	} else if (codec == "grid.v1") {
		GridFrame g;
		if (!DecodeGrid(bytes, SimulationGridCodecBudget(), g, error)) return false;
		for (auto& c : g.channels) {
			for (auto& w : c.background) w = F32(next());
			for (auto& b : c.blocks) for (auto& w : b.values) w = F32(next());
		}
		if (!EncodeGrid(g, SimulationGridCodecBudget(), *result, error)) return false;
	} else return Fail(error, "no numeric view of codec " + codec);
	if (k != v.size()) return Fail(error, "numeric payload layout changed during relaxation");
	out = std::move(result);
	return true;
}

struct GridDose {
	std::shared_ptr<const Bytes> layout;
	std::vector<double> values;
};
// Both inputs have dense canonical 8-cubed bricks. Expand the old numeric
// vector onto the union without ever rounding its binary64 doses to binary32.
bool RemapGridNumbers(const Bytes& oldBytes, const std::vector<double>& old, const Bytes& targetBytes,
                      std::vector<double>& result, std::string& error)
{
	GridFrame src, dst;
	if (!DecodeGrid(oldBytes, SimulationGridCodecBudget(), src, error) ||
	    !DecodeGrid(targetBytes, SimulationGridCodecBudget(), dst, error))
		return false;
	if (src.channels.size() != dst.channels.size()) return Fail(error, "dose channel count changed");
	std::size_t at = 0;
	result.clear();
	for (std::size_t c = 0; c < src.channels.size(); ++c) {
		const auto& a = src.channels[c];
		const auto& b = dst.channels[c];
		if (a.name != b.name || a.components != b.components || a.origin != b.origin ||
		    a.dimensions != b.dimensions || a.indexToWorld != b.indexToWorld)
			return Fail(error, "dose channel layout changed");
		if (at + 3 > old.size()) return Fail(error, "short dose background");
		const std::size_t background = at;
		result.insert(result.end(), old.begin() + at, old.begin() + at + 3);
		at += 3;
		std::map<std::array<std::int32_t, 3>, std::pair<const GridBlock*, std::size_t>> offsets;
		for (const auto& block : a.blocks) {
			offsets.emplace(block.origin, std::make_pair(&block, at));
			at += block.values.size();
		}
		if (at > old.size()) return Fail(error, "short dose block");
		for (const auto& block : b.blocks) {
			const auto i = offsets.find(block.origin);
			if (i != offsets.end()) {
				if (i->second.first->dimensions != block.dimensions || i->second.first->constant || block.constant)
					return Fail(error, "noncanonical dose brick");
				result.insert(result.end(), old.begin() + i->second.second,
				              old.begin() + i->second.second + block.values.size());
			} else
				for (std::size_t n = 0; n < block.values.size(); ++n)
					result.push_back(old[background + n % b.components]);
		}
	}
	return at == old.size() || Fail(error, "long dose vector");
}
// A discrete field already has dense, canonical element order. Equal vector
// lengths alone do not prove element identity: check both topology and count.
bool AlignDosePair(const PortDeclaration& port, const std::shared_ptr<const Bytes>& a,
                   const std::shared_ptr<const Bytes>& b, std::shared_ptr<const Bytes>& left,
                   std::shared_ptr<const Bytes>& right, std::string& error)
{
	if (port.codec == "grid.v1") return CanonicalizeSparseGridPair(*a, *b, left, right, error);
	std::string domainA, domainB;
	std::uint32_t countA = 0, countB = 0;
	if (!PeekFieldDomain(*a, domainA, countA, error) || !PeekFieldDomain(*b, domainB, countB, error)) return false;
	if (domainA != domainB || countA != countB) return Fail(error, "field dose element domain or count changed");
	left = a;
	right = b;
	return true;
}

bool ValidateDoseSchema(const PortDeclaration& port, const Bytes& bytes, std::string& error)
{
	auto matches = [&](const auto& frame) {
		if (frame.channels.size() != port.channels.size())
			return Fail(error, "dose channel count differs from its declaration");
		for (std::size_t i = 0; i < frame.channels.size(); ++i) {
			const auto& c = frame.channels[i];
			const auto& declared = port.channels[i];
			if (c.name != declared.name || c.units != declared.units || c.components != declared.components)
				return Fail(error, "dose channel schema differs from its declaration");
		}
		return true;
	};
	if (port.codec == "field.v1") {
		FieldFrame field;
		if (!DecodeField(bytes, SimulationGridCodecBudget(), field, error)) return false;
		if (!port.domain.empty() && field.domain != port.domain)
			return Fail(error, "surface dose differs from the declared field domain");
		return matches(field);
	}
	GridFrame grid;
	return DecodeGrid(bytes, SimulationGridCodecBudget(), grid, error) && matches(grid);
}

bool RemapDose(const PortDeclaration& port, const GridDose& carry, const Bytes& target, std::vector<double>& values,
               std::string& error)
{
	if (port.codec == "grid.v1") return RemapGridNumbers(*carry.layout, carry.values, target, values, error);
	// AlignDosePair has already checked element identity and order.
	if (carry.values.size() != values.size()) return Fail(error, "field dose vector length changed");
	values = carry.values;
	return true;
}

bool ApplyFieldDoseTransfers(const Bytes& bytes, const std::vector<DoseTransfer>& transfers,
                             const std::vector<double>& before, std::vector<double>& after, double dt,
                             std::string& error)
{
	if (transfers.empty()) return true;
	FieldFrame field;
	if (!DecodeField(bytes, SimulationGridCodecBudget(), field, error)) return false;
	struct Span {
		std::size_t begin, stride;
	};
	std::map<std::string, Span> layout;
	std::size_t offset = 0;
	for (const auto& c : field.channels) {
		layout.emplace(c.name, Span{offset, c.components});
		offset += c.values.size();
	}
	if (offset != after.size() || before.size() != after.size())
		return Fail(error, "field dose transfer vector mismatch");
	const auto untransferred = after;
	for (const auto& t : transfers) {
		const auto& src = layout.at(t.sourceChannel);
		const auto& dst = layout.at(t.targetChannel);
		for (std::size_t i = 0; i < field.count; ++i) {
			const auto q = src.begin + src.stride * i + t.sourceComponent;
			after[dst.begin + dst.stride * i + t.targetComponent] +=
			    0.5 * (before[q] + untransferred[q]) * t.ratePerSecond * dt;
		}
	}
	for (auto& x : after) {
		if (!std::isfinite(x)) return Fail(error, "field dose transfer overflow");
		if (std::fabs(x) <= 1e-30) x = 0;
	}
	return true;
}

bool PruneDose(const PortDeclaration& port, GridDose& dose, std::string& error)
{
	if (!dose.layout) return true;
	if (port.codec == "field.v1") {
		if (std::none_of(dose.values.begin(), dose.values.end(), [](double x) { return x != 0; })) {
			dose = {};
			return true;
		}
		const std::vector<double> zero(dose.values.size(), 0);
		return ReplaceVector(port.codec, *dose.layout, zero, dose.layout, error);
	}
	GridFrame grid;
	if (!DecodeGrid(*dose.layout, SimulationGridCodecBudget(), grid, error)) return false;
	std::vector<double> compact;
	std::size_t at = 0;
	bool any = false;
	for (auto& c : grid.channels) {
		std::array<double, 3> background{};
		for (unsigned k = 0; k < 3; ++k) {
			background[k] = dose.values[at++];
			compact.push_back(background[k]);
			any = any || background[k] != 0;
			c.background[k] = 0;
		}
		std::vector<GridBlock> kept;
		for (auto& block : c.blocks) {
			bool equal = true;
			for (std::size_t j = 0; j < block.values.size(); ++j)
				equal = equal && dose.values[at + j] == background[j % c.components];
			const auto count = block.values.size();
			if (!equal) {
				compact.insert(compact.end(), dose.values.begin() + at, dose.values.begin() + at + count);
				std::fill(block.values.begin(), block.values.end(), 0u);
				kept.push_back(std::move(block));
				any = true;
			}
			at += count;
		}
		c.blocks = std::move(kept);
	}
	if (!any) {
		dose = {};
		return true;
	}
	auto bytes = std::make_shared<Bytes>();
	if (!EncodeGrid(grid, SimulationGridCodecBudget(), *bytes, error)) return false;
	dose.layout = bytes;
	dose.values = std::move(compact);
	return true;
}

bool TransferSupport(const std::shared_ptr<const Bytes>& input, const std::vector<DoseTransfer>& transfers,
                     std::shared_ptr<const Bytes>& output, std::string& error)
{
	output = input;
	if (transfers.empty()) return true;
	std::shared_ptr<const Bytes> canonical, other;
	if (!CanonicalizeSparseGridPair(*input, *input, canonical, other, error)) return false;
	GridFrame support;
	if (!DecodeGrid(*canonical, SimulationGridCodecBudget(), support, error)) return false;
	const auto base = support;
	for (const auto& transfer : transfers) {
		const auto src = std::find_if(base.channels.begin(), base.channels.end(),
		                              [&](const GridChannel& c) { return c.name == transfer.sourceChannel; });
		auto dst = std::find_if(support.channels.begin(), support.channels.end(),
		                        [&](const GridChannel& c) { return c.name == transfer.targetChannel; });
		if (src == base.channels.end() || dst == support.channels.end() || src->origin != dst->origin ||
		    src->dimensions != dst->dimensions || src->indexToWorld != dst->indexToWorld)
			return Fail(error, "dose transfer channels must share a spatial domain");
		std::map<std::array<std::int32_t, 3>, GridBlock> blocks;
		for (const auto& b : dst->blocks)
			blocks.emplace(b.origin, b);
		for (const auto& b : src->blocks) {
			const auto existing = blocks.find(b.origin);
			if (existing != blocks.end()) {
				for (std::size_t q = 0; q < b.active.size(); ++q)
					existing->second.active[q] |= b.active[q];
			} else {
				GridBlock zero = b;
				zero.values.assign(b.values.size() / src->components * dst->components, 0);
				for (std::size_t q = 0; q < zero.values.size(); ++q)
					zero.values[q] = dst->background[q % dst->components];
				blocks.emplace(zero.origin, std::move(zero));
			}
		}
		dst->blocks.clear();
		for (auto& b : blocks)
			dst->blocks.push_back(std::move(b.second));
	}
	Bytes bytes;
	if (!EncodeGrid(support, SimulationGridCodecBudget(), bytes, error)) return false;
	return CanonicalizeSparseGridPair(*canonical, bytes, output, other, error);
}
bool ApplyDoseTransfers(const Bytes& bytes, const std::vector<DoseTransfer>& transfers,
                        const std::vector<double>& before, std::vector<double>& after, double dt,
                        std::string& error)
{
	if (transfers.empty()) return true;
	GridFrame grid;
	if (!DecodeGrid(bytes, SimulationGridCodecBudget(), grid, error)) return false;
	struct Layout {
		const GridChannel* channel = nullptr;
		std::size_t background = 0;
		std::map<std::array<std::int32_t, 3>, std::size_t> blocks;
	};
	std::map<std::string, Layout> layout;
	std::size_t offset = 0;
	for (const auto& c : grid.channels) {
		Layout l;
		l.channel = &c;
		l.background = offset;
		offset += 3;
		for (const auto& b : c.blocks) {
			l.blocks.emplace(b.origin, offset);
			offset += b.values.size();
		}
		layout.emplace(c.name, std::move(l));
	}
	if (offset != after.size() || before.size() != after.size())
		return Fail(error, "dose transfer vector mismatch");
	const auto untransferred = after;
	for (const auto& t : transfers) {
		const auto& a = layout.at(t.sourceChannel);
		const auto& b = layout.at(t.targetChannel);
		auto add = [&](std::size_t src, std::size_t dst) {
			after[dst] += 0.5 * (before[src] + untransferred[src]) * t.ratePerSecond * dt;
		};
		add(a.background + t.sourceComponent, b.background + t.targetComponent);
		for (const auto& block : b.channel->blocks) {
			const auto source = a.blocks.find(block.origin);
			const std::size_t dst = b.blocks.at(block.origin);
			const std::size_t count = block.values.size() / b.channel->components;
			for (std::size_t q = 0; q < count; ++q)
				add(source == a.blocks.end() ? a.background + t.sourceComponent
				                             : source->second + q * a.channel->components + t.sourceComponent,
				    dst + q * b.channel->components + t.targetComponent);
		}
	}
	for (auto& x : after) {
		if (!std::isfinite(x)) return Fail(error, "dose transfer overflow");
		if (std::fabs(x) <= 1e-30) x = 0;
	}
	return true;
}

double Norm(const std::vector<double>& v)
{
	double s = 0;
	for (double x : v) s += x*x;
	return std::sqrt(s);
}

// Scene inputs with the coupling identity added (the key input of a coupled member).
class CouplingInputs final : public ISceneInputs {
public:
	CouplingInputs(const ISceneInputs& base, std::string identity) : base_(base), identity_(std::move(identity)) {}
	bool Identity(const std::string& name, std::string& hash, std::string& error) const override {
		if (name == kCouplingInput) { hash = identity_; return true; }
		return base_.Identity(name, hash, error);
	}
	bool Sample(const std::string& name, double time, std::shared_ptr<const Bytes>& encoded, std::string& codec,
		std::string& error) const override { return base_.Sample(name, time, encoded, codec, error); }
	bool SampleTransform(const std::string& name, double time, RigidTransform& t, std::string& error) const override {
		return base_.SampleTransform(name, time, t, error);
	}
	bool ResolveStatic(const std::string& digest, std::size_t budget, std::shared_ptr<const Bytes>& payload,
		std::string& error) const override { return base_.ResolveStatic(digest, budget, payload, error); }
private:
	const ISceneInputs& base_;
	std::string identity_;
};

const char* OrderName(ExchangeOrder o) { return o == ExchangeOrder::Jacobi ? "jacobi" : "gauss-seidel"; }

V PolicyValue(const GroupPolicy& p, double macro, const std::vector<std::string>& order)
{
	V::Values names;
	for (const auto& n : order) names.push_back(V::String(n));
	V::Members m{{"absolute_tolerance", V::Float(p.absoluteTolerance)}, {"aitken", V::Bool(p.aitken)},
		{"macro_step", V::Float(macro)}, {"member_order", V::ArrayValue(names)},
		{"minimum_macro_step", V::Float(p.minimumMacroStep)},
		{"non_convergence", V::String(p.onNonConvergence == GroupPolicy::NonConvergence::Halve ? "halve" : "fail")},
		{"order", V::String(OrderName(p.order))}, {"relaxation", V::Float(p.relaxation)},
		{"sub_iterations", V::Unsigned(p.subIterations)}, {"tolerance", V::Float(p.convergenceTolerance)}};
	// M7 prerequisites: present only when used, so every earlier group keeps its identity.
	if (!p.ownedExchanges.empty()) {
		V::Values owned;
		for (const auto& e : p.ownedExchanges) {
			std::vector<std::string> partners = e.partners;
			std::sort(partners.begin(), partners.end());
			V::Values ps;
			for (const auto& q : partners) ps.push_back(V::String(q));
			owned.push_back(V::ArrayValue({V::String(e.owner), V::ArrayValue(ps)}));
		}
		m.push_back({"owned_exchanges", V::ArrayValue(owned)});
	}
	return V::MapValue(m);
}
} // namespace

bool RegisterCouplingEvidence(const std::string& kind, std::function<bool(Evidence&, std::string&)> compute,
	std::string& error)
{
	if (kind.empty() || !compute) return Fail(error, "invalid coupling evidence registration");
	auto& r = Registry();
	std::lock_guard<std::mutex> hold(r.mutex);
	// The seeded fire+parcels placeholder (no case, preview) gives way to a real registration:
	// the owner's evidence for a multiphase kind is registered like any other, before the
	// groups that need it are configured (a memoised placeholder result is discarded).
	for (auto& e : r.entries) {
		if (e->kind != kind) continue;
		if (!e->seed) return Fail(error, "coupling evidence already registered: " + kind);
		auto replacement = std::make_shared<EvidenceEntry>();
		replacement->kind = kind;
		replacement->compute = std::move(compute);
		e = replacement;
		return true;
	}
	auto e = std::make_shared<EvidenceEntry>();
	e->kind = kind;
	e->compute = std::move(compute);
	r.entries.push_back(e);
	return true;
}

// Lazily computes and memoizes coupling evidence by kind; a recursion guard
// ensures self-hosted evidence computations treat nested groups as preview.
bool CouplingEvidence(const std::string& kind, Evidence& evidence, std::string& error)
{
	std::shared_ptr<EvidenceEntry> entry;
	{
		auto& r = Registry();
		std::lock_guard<std::mutex> hold(r.mutex);
		for (const auto& e : r.entries) if (e->kind == kind) entry = e;
	}
	if (!entry) return Fail(error, "no coupling evidence is registered for " + kind);
	if (!entry->done && EvidenceDeferral::Skip()) return Fail(error, "the coupling evidence for " + kind + " was not computed here");
	// The computation may configure a group of the same kind itself: a nested
	// request while it runs finds no evidence (that inner group is preview).
	static std::recursive_mutex computing;
	static bool busy = false;
	std::lock_guard<std::recursive_mutex> hold(computing);
	if (busy && !entry->done) return Fail(error, "the coupling evidence for " + kind + " is being computed");
	if (!entry->done) {
		busy = true;
		entry->ok = entry->compute(entry->evidence, entry->error);
		busy = false;
		entry->done = true;
	}
	if (!entry->ok) return Fail(error, "coupling evidence for " + kind + " failed: " + entry->error);
	evidence = entry->evidence;
	return true;
}

std::future<void> PrefetchCouplingEvidence(const std::string& kind)
{
	bool pending = false;
	if (EvidenceDeferral::Active()) return std::future<void>();
	{
		auto& r = Registry();
		std::lock_guard<std::mutex> hold(r.mutex);
		for (const auto& e : r.entries) if (e->kind == kind) pending = !e->done;
	}
	if (!pending) return std::future<void>();
	return std::async(std::launch::async, [kind]() {
		Evidence ignored;
		std::string error;
		(void)CouplingEvidence(kind, ignored, error);   // memoised; a failure reaches the caller that needs it
	});
}

// ------------------------------------------------------------------ members and links

// Per-member runtime state: live solver or cached feed, port offers/statics,
// optional disk recorder and buffered frames during sub-iteration.
struct SimulationGroup::Member {
	std::string name;
	bool cached = false, foreign = false;
	std::unique_ptr<ISimulationSolver> solver;
	V parameters;
	const ISceneInputs* inputs = nullptr;
	std::unique_ptr<CouplingInputs> keyInputs;
	SolverDescription description;
	std::shared_ptr<const IReadOnlyCacheSnapshot> snapshot;
	std::unique_ptr<CachedPortFeed> feed;
	double timeOffset = 0;   // a cached member is read at cache time = group time + timeOffset
	MemoryPublisher publisher;
	std::unique_ptr<CacheWriter> recorder;
	fs::path recordRoot;
	std::map<std::string, std::vector<std::pair<double, std::shared_ptr<const Bytes>>>> offers;
	std::map<std::string, std::shared_ptr<const Bytes>> statics;   // by digest
	std::unique_ptr<Exchange> exchange;
	struct HeldFrame { std::int64_t index; std::string output; double time; std::shared_ptr<const Bytes> payload; Bytes receipt; };
	std::vector<HeldFrame> heldFrames;
	std::vector<std::pair<std::string, std::shared_ptr<const Bytes>>> heldStatics;
	std::string couplingLimit, baseIdentity;
	bool coupled = false;
	std::string detail;   // M7g: the last progress detail (MemberDetail)
	bool Finished() const { return cached || !solver || solver->Position().finished; }
};

namespace {
// M7g: keeps a member's progress detail (the group never stops a member through it).
class DetailProgress final : public IProgress {
public:
	explicit DetailProgress(std::string& out) : out_(out) {}
	bool Report(double, double, const std::string& detail) override { if (!detail.empty()) out_ = detail; return true; }
private:
	std::string& out_;
};
} // namespace

// Directed port connection with resolved adapter, auxiliary feeds, owned-exchange
// metadata, and last-input conversion memo.
struct SimulationGroup::Link {
	PortConnection c;
	std::size_t from = 0, to = 0;
	PortDeclaration offer, accept;
	std::shared_ptr<const IPortAdapter> adapter;
	std::vector<std::pair<std::size_t, std::string>> aux;
	bool fresh = false;                      // the source has always advanced first (or is a cache)
	std::shared_ptr<const Bytes> served, relaxed, accepted;
	bool owned = false;                      // M7 prerequisites: an owned implicit exchange
	std::size_t owner = 0;                   // its owner (a member index), when owned
	// Conversion memo: the last raw input pointers and their result.
	std::shared_ptr<const Bytes> memoRaw, memoOut;
	std::vector<std::shared_ptr<const Bytes>> memoAux;
	// m3a.11: a bracketing adapter's memo also holds the later payload and the times.
	std::shared_ptr<const Bytes> memoAfter;
	double memoTimes[3] = {0, 0, 0};
	std::string identity;
	bool hasConservedDose = false;
	double rawOfferTime = 0;
	GridDose carryDose;
};

// Per-member IPortExchange facade routing offers into sorted time tables and
// accepts through SimulationGroup::Serve.
class SimulationGroup::Exchange final : public IPortExchange {
public:
	Exchange(SimulationGroup& g, std::size_t member) : g_(g), m_(member) {}
	bool Offer(const std::string& port, double time, std::shared_ptr<const Bytes> encoded, std::string& error) override {
		if (!encoded || !std::isfinite(time)) return Fail(error, "invalid port offer");
		auto& list = g_.members_[m_]->offers[port];
		auto it = std::lower_bound(list.begin(), list.end(), time, [](const auto& e, double t) { return e.first < t; });
		if (it != list.end() && it->first == time) it->second = std::move(encoded);
		else list.insert(it, {time, std::move(encoded)});
		return true;
	}
	bool OfferStatic(const std::string&, std::shared_ptr<const Bytes> payload, std::string& error) override {
		if (!payload) return Fail(error, "invalid static payload offer");
		auto& statics = g_.members_[m_]->statics;
		for (const auto& s : statics) if (s.second == payload) return true;
		statics[RISECBOR64::SHA256Hex(*payload)] = std::move(payload);
		return true;
	}
	PortStatus Accept(const std::string& port, double time, std::shared_ptr<const Bytes>& encoded, std::string& error) override {
		double ignored = 0;
		return AcceptWithOfferTime(port, time, encoded, ignored, error);
	}
	PortStatus AcceptWithOfferTime(const std::string& port, double, std::shared_ptr<const Bytes>& encoded,
		double& offerTime, std::string& error) override {
		for (auto& l : g_.links_) {
			if (l->to != m_ || l->c.toPort != port) continue;
			std::shared_ptr<const Bytes> value;
			if (!g_.Serve(*l, value, error)) return PortStatus::Failed;
			if (!value) { error = "nothing offered yet on " + l->c.fromMember + "." + l->c.fromPort; return PortStatus::Unavailable; }
			l->served = value;
			offerTime = l->rawOfferTime;
			encoded = std::move(value);
			return PortStatus::Ready;
		}
		error = "port not connected: " + port;
		return PortStatus::Unbound;
	}
	PortStatus ResolveStatic(const std::string& digest, std::size_t budget, std::shared_ptr<const Bytes>& payload,
		std::string& error) override { return g_.ResolveStatic(digest, budget, payload, error); }
private:
	SimulationGroup& g_;
	std::size_t m_;
};

// Frames to the member's memory publisher and recording, or held back while sub-iterating.
class SimulationGroup::Sink final : public IFrameSink {
public:
	Sink(Member& m, bool held) : m_(m), held_(held) {}
	bool Publish(std::int64_t index, const std::string& output, double time, std::shared_ptr<const Bytes> payload,
		const Bytes& receipt, std::string& error) override {
		if (!payload) return Fail(error, "null frame payload");
		if (held_) { m_.heldFrames.push_back({index, output, time, std::move(payload), receipt}); return true; }
		return Commit(m_, index, output, time, std::move(payload), receipt, error);
	}
	bool PublishStatic(const std::string& type, std::shared_ptr<const Bytes> payload, std::string& digest,
		std::string& error) override {
		if (!payload) return Fail(error, "null static payload");
		if (held_) { digest = RISECBOR64::SHA256Hex(*payload); m_.heldStatics.emplace_back(type, std::move(payload)); return true; }
		return CommitStatic(m_, type, std::move(payload), digest, error);
	}
	static bool Commit(Member& m, std::int64_t index, const std::string& output, double time, std::shared_ptr<const Bytes> payload,
		const Bytes& receipt, std::string& error) {
		if (m.recorder && !m.recorder->Append(index, output, time, *payload, error, receipt)) return false;
		return m.publisher.Publish(index, output, time, std::move(payload), receipt, error);
	}
	static bool CommitStatic(Member& m, const std::string& type, std::shared_ptr<const Bytes> payload, std::string& digest,
		std::string& error) {
		if (m.recorder && !m.recorder->AppendStatic(type, *payload, digest, error)) return false;
		return m.publisher.PublishStatic(type, std::move(payload), digest, error);
	}
	static bool Flush(Member& m, std::string& error) {
		for (auto& s : m.heldStatics) {
			std::string digest;
			if (!CommitStatic(m, s.first, std::move(s.second), digest, error)) return false;
		}
		for (auto& f : m.heldFrames)
			if (!Commit(m, f.index, f.output, f.time, std::move(f.payload), f.receipt, error)) return false;
		m.heldStatics.clear();
		m.heldFrames.clear();
		return true;
	}
private:
	Member& m_;
	bool held_;
};

SimulationGroup::SimulationGroup() = default;
SimulationGroup::~SimulationGroup() = default;

bool SimulationGroup::AddMember(const std::string& name, std::unique_ptr<ISimulationSolver> solver, const V& parameters,
	std::string& error)
{
	if (configured_) return Fail(error, "add members before Configure");
	if (name.empty() || name.find('.') != std::string::npos || !solver) return Fail(error, "a member needs a name without '.' and a solver");
	for (const auto& m : members_) if (m->name == name) return Fail(error, "member named twice: " + name);
	auto m = std::make_unique<Member>();
	m->name = name;
	m->solver = std::move(solver);
	m->parameters = parameters;
	members_.push_back(std::move(m));
	return true;
}

bool SimulationGroup::AddCachedMember(const std::string& name, std::shared_ptr<const IReadOnlyCacheSnapshot> snapshot,
	std::string& error)
{
	return AddCachedMember(name, std::move(snapshot), false, error);
}

bool SimulationGroup::AddCachedMember(const std::string& name, std::shared_ptr<const IReadOnlyCacheSnapshot> snapshot,
	bool foreign, std::string& error)
{
	if (configured_) return Fail(error, "add members before Configure");
	if (name.empty() || name.find('.') != std::string::npos || !snapshot) return Fail(error, "a cached member needs a name and a snapshot");
	for (const auto& m : members_) if (m->name == name) return Fail(error, "member named twice: " + name);
	auto m = std::make_unique<Member>();
	m->name = name;
	m->cached = true;
	m->foreign = foreign;
	m->snapshot = snapshot;
	m->feed = std::make_unique<CachedPortFeed>(snapshot, SimulationGridCodecBudget());
	for (const auto& o : snapshot->Description().outputs) m->feed->Bind(o.name, o.name);
	members_.push_back(std::move(m));
	return true;
}

bool SimulationGroup::SetCachedTimeOffset(const std::string& name, double offset, std::string& error)
{
	if (configured_) return Fail(error, "set a cached member's time offset before Configure");
	if (!std::isfinite(offset)) return Fail(error, "invalid time offset");
	for (auto& m : members_) if (m->name == name && m->cached) { m->timeOffset = offset; return true; }
	return Fail(error, "no cached member named " + name);
}

bool SimulationGroup::SetMemberInputs(const std::string& name, const ISceneInputs& inputs, std::string& error)
{
	if (configured_) return Fail(error, "set member inputs before Configure");
	for (auto& m : members_) if (m->name == name && !m->cached) { m->inputs = &inputs; return true; }
	return Fail(error, "no live member named " + name);
}

bool SimulationGroup::Connect(const PortConnection& connection, std::string& error)
{
	if (configured_) return Fail(error, "connect before Configure");
	auto link = std::make_unique<Link>();
	link->c = connection;
	links_.push_back(std::move(link));
	return true;
}

// Configures all live members, validates stepping/rollback capabilities, resolves
// port adapters and owned exchanges, computes upstream-closure coupling keys,
// and assigns predictive vs. preview fidelity.
bool SimulationGroup::Configure(const GroupPolicy& policy, const ISceneInputs& inputs, std::string& error)
{
	if (configured_) return Fail(error, "the group is already configured");
	if (members_.empty()) return Fail(error, "a group needs members");
	policy_ = policy;
	inputs_ = &inputs;
	const bool implicit = policy.subIterations > 1;
	if (policy.subIterations == 0) return Fail(error, "subIterations must be at least 1");
	if (!(policy.relaxation > 0 && policy.relaxation <= 1)) return Fail(error, "relaxation must be in (0, 1]");
	if (!(policy.convergenceTolerance >= 0) || !(policy.absoluteTolerance >= 0)) return Fail(error, "tolerances must not be negative");
	auto index = [&](const std::string& name) -> std::size_t {
		for (std::size_t i = 0; i < members_.size(); ++i) if (members_[i]->name == name) return i;
		return members_.size();
	};
	// Members.
	double start = 0, smallest = 0;
	bool first = true;
	for (auto& m : members_) {
		if (m->cached) continue;
		if (!m->inputs) m->inputs = &inputs;
		ISimulationSolver::CouplingContext context;
		context.grouped = true;
		// An owned exchange is solved once, inside its owner (one pass): not a sub-iterated step.
		context.implicit = implicit && policy.ownedExchanges.empty();
		m->solver->SetCouplingContext(context);
		if (!m->solver->Configure(m->parameters, *m->inputs, m->description, error))
			return Fail(error, "member " + m->name + ": " + error);
		const auto& caps = m->description.capabilities;
		if (!caps.externalMacroStep) return Fail(error, "member " + m->name + " cannot honour an imposed macro step");
		if (implicit && !caps.rollback) return Fail(error, "member " + m->name + " does not support rollback (implicit coupling needs it)");
		const double s = m->description.cache.startTime, h = m->description.cache.interval;
		if (first) { start = s; smallest = h; first = false; }
		else if (s != start) return Fail(error, "live members must start at the same time");
		smallest = std::min(smallest, h);
		end_ = std::max(end_, s + static_cast<double>(m->description.cache.count ? m->description.cache.count - 1 : 0)*h);
	}
	if (first) return Fail(error, "a group needs at least one live member");
	macroStep_ = policy.macroStep > 0 ? policy.macroStep : smallest;
	if (!(macroStep_ > 0) || !std::isfinite(macroStep_)) return Fail(error, "invalid macro step");
	time_ = start;
	// Order.
	std::vector<std::string> orderNames;
	if (!policy.memberOrder.empty()) {
		for (const auto& n : policy.memberOrder) {
			const std::size_t i = index(n);
			if (i == members_.size() || members_[i]->cached) return Fail(error, "member order names no live member " + n);
			if (std::find(order_.begin(), order_.end(), i) != order_.end()) return Fail(error, "member order lists " + n + " twice");
			order_.push_back(i);
		}
		for (std::size_t i = 0; i < members_.size(); ++i)
			if (!members_[i]->cached && std::find(order_.begin(), order_.end(), i) == order_.end())
				return Fail(error, "member order leaves out " + members_[i]->name);
	} else for (std::size_t i = 0; i < members_.size(); ++i) if (!members_[i]->cached) order_.push_back(i);
	for (std::size_t i : order_) orderNames.push_back(members_[i]->name);
	auto position = [&](std::size_t member) {
		return static_cast<std::size_t>(std::find(order_.begin(), order_.end(), member) - order_.begin());
	};
	// Links.
	std::set<std::pair<std::size_t,std::string>> targets;
	for (auto& l : links_) {
		const auto& c = l->c;
		l->from = index(c.fromMember);
		l->to = index(c.toMember);
		if (l->from == members_.size() || l->to == members_.size()) return Fail(error, "connection names an unknown member: " + c.fromMember + " -> " + c.toMember);
		if (l->from == l->to) return Fail(error, "a member cannot feed itself: " + c.fromMember);
		Member& from = *members_[l->from];
		Member& to = *members_[l->to];
		if (to.cached) return Fail(error, "a cached member accepts nothing: " + to.name);
		if (!targets.insert({l->to, c.toPort}).second) return Fail(error, "two connections feed " + to.name + "." + c.toPort);
		const PortDeclaration* accept = nullptr;
		for (const auto& p : to.description.ports) if (p.name == c.toPort && !p.offers) accept = &p;
		if (!accept) return Fail(error, to.name + " accepts no port " + c.toPort);
		l->accept = *accept;
		// cloth.shell m3a.11: a cloth that cannot take a gas (air_model normal, or a vacuum) refuses a
		// connection to surface_air here, before any step (and before the scene bakes anything upstream:
		// SceneCouplingPreflight), not at its first Accept.
		if (c.toPort == ClothAirPortName && to.description.solverId == ClothSolverId) {
			std::string why;
			if (!ClothAcceptsGas(to.description.effectiveParameters, why)) return Fail(error, to.name + ": " + why);
		}
		const CacheDescription* offering = nullptr;
		if (from.cached) {
			// A cache frame averages dose over its own output interval. Holding
			// that rate across a group step can skip or duplicate production.
			if (std::any_of(l->accept.channels.begin(), l->accept.channels.end(),
			                [](const PortChannel& channel) { return channel.conserveIntegralDose; }))
				return Fail(error, "cached member " + from.name + " cannot supply integral dose to " + to.name +
				                       "." + c.toPort + ". Use a live producer.");
			const auto& outs = from.snapshot->Description().outputs;
			const auto o = std::find_if(outs.begin(), outs.end(), [&](const CacheOutput& x) { return x.name == c.fromPort; });
			if (o == outs.end()) return Fail(error, "cached member " + from.name + " has no output " + c.fromPort);
			l->offer.name = o->name; l->offer.codec = o->type; l->offer.offers = true; l->offer.output = o->name;
			l->offer.quantity = o->name; l->offer.units = "-";
			for (const auto& ch : o->channels) l->offer.channels.push_back({ch.name, ch.name, ch.units, 1});
			offering = &from.snapshot->Description();
		} else {
			const PortDeclaration* offer = nullptr;
			for (const auto& p : from.description.ports) if (p.name == c.fromPort && p.offers) offer = &p;
			if (!offer) return Fail(error, from.name + " offers no port " + c.fromPort);
			l->offer = *offer;
			offering = &from.description.cache;
		}
		PortAdapterContext context;
		context.offer = &l->offer; context.accept = &l->accept; context.offering = offering; context.accepting = &to.description.cache;
		std::string why;
		if (!c.adapter.empty()) {
			l->adapter = CreatePortAdapter(c.adapter, c.adapterParameters, context, why);
			if (!l->adapter) return Fail(error, c.fromMember + "." + c.fromPort + " -> " + c.toMember + "." + c.toPort + ": " + why);
		} else if (from.cached ? l->offer.codec != l->accept.codec : !PortsCompatible(l->offer, l->accept, why)) {
			l->adapter = FindPortAdapter(l->offer, l->accept);
			if (!l->adapter)
				return Fail(error, "ports " + c.fromMember + "." + c.fromPort + " -> " + c.toMember + "." + c.toPort +
					" are incompatible and no adapter converts them" + (why.empty() ? std::string() : ": " + why));
		}
		for (const auto& a : c.auxiliary) {
			const std::size_t m = index(a.first);
			if (m == members_.size()) return Fail(error, "auxiliary input names an unknown member " + a.first);
			l->aux.emplace_back(m, a.second);
		}
		l->fresh = from.cached || (policy.order == ExchangeOrder::GaussSeidel && position(l->from) < position(l->to));
		std::string adapterId = l->adapter ? l->adapter->Identity() : std::string("direct");
		if (adapterId.empty()) adapterId = "adapter:" + c.adapter;
		V::Values aux;
		for (const auto& a : c.auxiliary) aux.push_back(V::ArrayValue({V::String(a.first), V::String(a.second)}));
		l->identity = Hash(V::ArrayValue({V::String(c.fromMember), V::String(c.fromPort), V::String(c.toMember),
			V::String(c.toPort), V::String(adapterId), V::ArrayValue(aux)}));
		V::Values doseMask;
		for (const auto& channel : l->accept.channels) {
			l->hasConservedDose = l->hasConservedDose || channel.conserveIntegralDose;
			doseMask.push_back(V::ArrayValue({V::String(channel.name), V::Bool(channel.conserveIntegralDose)}));
		}
		if (!l->hasConservedDose && !l->accept.doseTransfers.empty())
			return Fail(error, "dose transfers require conserved channels");
		if (l->hasConservedDose) {
			if (!std::is_sorted(l->accept.channels.begin(), l->accept.channels.end(),
			                    [](const PortChannel& a, const PortChannel& b) { return a.name < b.name; }))
				return Fail(error, "dose channel declarations must be sorted");
			if (l->accept.codec != "grid.v1" && l->accept.codec != "field.v1")
				return Fail(error, "integral-dose group coupling requires grid.v1 or field.v1");
			l->identity = Hash(
			    V::ArrayValue({V::String(l->identity), V::String("integral-dose.v1"), V::ArrayValue(doseMask)}));
			if (!l->accept.doseTransfers.empty()) {
				V::Values transferIdentity;
				std::map<std::string, std::set<std::string>> edges;
				for (const auto& transfer : l->accept.doseTransfers) {
					const PortChannel* a = nullptr;
					const PortChannel* b = nullptr;
					for (const auto& channel : l->accept.channels) {
						if (channel.name == transfer.sourceChannel) a = &channel;
						if (channel.name == transfer.targetChannel) b = &channel;
					}
					if (!a || !b || !a->conserveIntegralDose || !b->conserveIntegralDose ||
					    transfer.sourceComponent >= a->components || transfer.targetComponent >= b->components ||
					    !std::isfinite(transfer.ratePerSecond))
						return Fail(error, "invalid integral dose transfer");
					const std::string from = a->name + ":" + std::to_string(transfer.sourceComponent),
					                  to = b->name + ":" + std::to_string(transfer.targetComponent);
					edges[from].insert(to);
					transferIdentity.push_back(V::ArrayValue(
					    {V::String(a->name), V::String(b->name), V::Unsigned(transfer.sourceComponent),
						 V::Unsigned(transfer.targetComponent), V::Float(transfer.ratePerSecond)}));
				}
				std::map<std::string, int> visited;
				std::function<bool(const std::string&)> visit = [&](const std::string& node) {
					if (visited[node] == 1) return false;
					if (visited[node] == 2) return true;
					visited[node] = 1;
					for (const auto& next : edges[node])
						if (!visit(next)) return false;
					visited[node] = 2;
					return true;
				};
				for (const auto& edge : edges)
					if (!visit(edge.first)) return Fail(error, "cyclic integral dose transfers");
				l->identity = Hash(V::ArrayValue({V::String(l->identity), V::ArrayValue(transferIdentity)}));
			}
			quantized_ = true;
		}
	}
	// Rollback support alone is common in legacy groups. Only dose and veto
	// retries need an atomic macro step spanning both halves of a split.
	transactional_ = quantized_ || std::any_of(order_.begin(), order_.end(), [&](std::size_t i) {
		                 return members_[i]->description.capabilities.couplingVeto;
	                 });
	if (transactional_) {
		for (std::size_t i : order_) {
			if (!members_[i]->description.capabilities.rollback)
				return Fail(error, quantized_ ? "integral dose groups need rollback on every live member"
				                              : "coupling vetoes need rollback on every live member");
		}
	}
	// M7 prerequisites: owned implicit exchanges.
	if (!policy.ownedExchanges.empty()) {
		if (policy.order != ExchangeOrder::GaussSeidel) return Fail(error, "an owned exchange needs Gauss-Seidel order");
		std::set<std::size_t> covered;
		for (const auto& e : policy.ownedExchanges) {
			const std::size_t o = index(e.owner);
			if (o == members_.size() || members_[o]->cached) return Fail(error, "owned exchange: no live member " + e.owner);
			if (e.partners.empty()) return Fail(error, "owned exchange of " + e.owner + " names no partner");
			covered.insert(o);
			for (const auto& name : e.partners) {
				const std::size_t q = index(name);
				if (q == members_.size() || members_[q]->cached || q == o)
					return Fail(error, "owned exchange of " + e.owner + ": invalid partner " + name);
				if (position(o) > position(q))
					return Fail(error, "owned exchange: the owner " + e.owner + " must step before its partner " + name);
				covered.insert(q);
				for (auto& l : links_) {
					if (!((l->from == o && l->to == q) || (l->from == q && l->to == o))) continue;
					if (l->owned && l->owner != o) return Fail(error, "a connection is owned by two members");
					l->owned = true;
					l->owner = o;
				}
				// Phase 4 (§6.5): when an owned exchange partner (cloth) also accepts
				// surface_deposition from a live producer (parcels), require parcels -> cloth
				// ordering so cloth's end-of-step wet deposition commit always receives
				// same-step deposition while LiquidSheets::Replay keeps untouched M^-.
				for (const auto& l : links_) {
					if (l->to != q || l->accept.quantity != "surface_deposition") continue;
					if (!members_[l->from]->cached && position(l->from) >= position(q))
						return Fail(error, "owned exchange partner " + name + " receiving surface_deposition from " +
							members_[l->from]->name + " requires " + members_[l->from]->name + " to step before " + name);
				}
			}
		}
		if (implicit)
			for (std::size_t i : order_)
				if (!covered.count(i))
					return Fail(error, "member " + members_[i]->name + " would sub-iterate beside an owned exchange "
						"(not supported: every live member must belong to an owned exchange when subIterations > 1)");
	}
	// Base identities.
	for (auto& m : members_) {
		if (m->cached) {
			const auto& d = m->snapshot->Description();
			V::Values id{V::String(m->name), V::String("cache"), V::String(d.key),
				V::String(m->foreign ? m->snapshot->Digest() : std::string())};
			if (m->timeOffset != 0) id.push_back(V::Float(m->timeOffset));   // absent at 0: the identity of earlier groups
			m->baseIdentity = Hash(V::ArrayValue(id));
			continue;
		}
		V::Values ids;
		for (const auto& name : m->description.inputs) {
			if (name == kCouplingInput) return Fail(error, "member " + m->name + " already reads an input named " + kCouplingInput);
			std::string hash;
			if (!m->inputs->Identity(name, hash, error)) return Fail(error, "member " + m->name + ": " + error);
			ids.push_back(V::ArrayValue({V::String(name), V::String(hash)}));
		}
		m->baseIdentity = Hash(V::ArrayValue({V::String(m->name), V::String("live"), V::String(m->description.solverId),
			V::String(m->description.version), m->description.effectiveParameters, V::ArrayValue(ids)}));
	}
	const V policyValue = PolicyValue(policy, macroStep_, orderNames);
	{
		V::Values ms, ls;
		for (const auto& m : members_) ms.push_back(V::String(m->baseIdentity));
		for (const auto& l : links_) ls.push_back(V::String(l->identity));
		identity_ = Hash(V::ArrayValue({V::String("rise.simulation.group.v1"), policyValue, V::ArrayValue(ms), V::ArrayValue(ls)}));
	}
	// Per live member: the upstream closure, its coupling identity and label.
	for (std::size_t mi = 0; mi < members_.size(); ++mi) {
		Member& m = *members_[mi];
		if (m.cached) continue;
		std::set<std::size_t> closure{mi};
		for (bool grew = true; grew;) {
			grew = false;
			for (const auto& l : links_) {
				if (!closure.count(l->to)) continue;
				if (closure.insert(l->from).second) grew = true;
				for (const auto& a : l->aux) if (closure.insert(a.first).second) grew = true;
			}
		}
		std::vector<const Link*> into;
		for (const auto& l : links_) if (closure.count(l->to)) into.push_back(l.get());
		if (into.empty()) {
			if (!PrepareCacheDescription(m.description, *m.inputs, "", error)) return Fail(error, "member " + m.name + ": " + error);
			m.publisher.Reset(m.description.cache);
			continue;
		}
		m.coupled = true;
		// cloth.shell m3a.9 is in still air by default; aerodynamic_drag already takes the drag on the
		// velocity relative to the gas, so with both the air is counted twice (m3a.11: gas_sample into
		// surface_air gives the cloth's own air model the gas instead, counted once by construction).
		for (const Link* l : into) {
			if (l->to != mi || l->c.adapter != AerodynamicDragAdapterId) continue;
			const V* drag = m.description.effectiveParameters.Find("drag_coefficient");
			if (drag && drag->GetType() == V::Float64 && drag->GetFloat() > 0) {
				m.description.notes.push_back("air counted twice: " + m.name + " has its own still-air drag (drag_coefficient) "
					"and is loaded through aerodynamic_drag, which takes the drag on the velocity relative to the gas; "
					"connect the gas to surface_air through gas_sample instead (cloth.shell m3a.11), or set drag_coefficient 0");
				break;
			}
		}
		std::vector<std::string> bases;
		for (std::size_t k : closure) bases.push_back(members_[k]->name + ":" + members_[k]->baseIdentity);
		std::sort(bases.begin(), bases.end());
		V::Values bv, lv;
		for (const auto& b : bases) bv.push_back(V::String(b));
		for (const Link* l : into) lv.push_back(V::String(l->identity));
		const std::string coupling = Hash(V::ArrayValue({V::String("rise.simulation.coupling.v1"), policyValue, V::ArrayValue(bv), V::ArrayValue(lv)}));
		// Label.
		std::set<std::string> kinds;
		bool exact = true;
		for (const Link* l : into) {
			kinds.insert(l->adapter ? (l->c.adapter.empty() ? std::string("auto") : l->c.adapter) : DirectCouplingKind(l->accept));
			if (l->adapter && l->adapter->Fidelity() != "predictive") exact = false;
		}
		std::string kind;
		for (const auto& k : kinds) kind += (kind.empty() ? "" : "+") + k;
		bool membersPredictive = true;
		for (std::size_t k : closure) {
			const Member& c = *members_[k];
			membersPredictive = membersPredictive && (c.cached ? c.snapshot->Description().fidelity == "predictive" :
				EffectiveFidelity(c.description.evidence) == "predictive");
		}
		// M7 prerequisites: owned implicit exchanges.  The owner's joint solve is
		// the implicit coupling when it declares every owned port on its side;
		// its own evidence (in the closure, so it must be predictive) stands in
		// for the coupling's.
		bool anyPlain = false;
		std::string undeclared;
		for (const Link* l : into) {
			if (!l->owned) { anyPlain = true; continue; }
			const Member& owner = *members_[l->owner];
			const std::string& port = l->to == l->owner ? l->c.toPort : l->c.fromPort;
			const auto& declared = owner.description.capabilities.ownedImplicitPorts;
			if (std::find(declared.begin(), declared.end(), port) == declared.end() && undeclared.empty())
				undeclared = owner.name + "." + port;
		}
		const bool ownedOnly = !anyPlain;
		if (ownedOnly) kind = "owned-implicit";
		Evidence coupled;
		std::string why;
		const bool haveEvidence = ownedOnly ? true : CouplingEvidence(kind, coupled, why) && EffectiveFidelity(coupled) == "predictive";
		if (!undeclared.empty())
			m.couplingLimit = "the owned exchange on " + undeclared + " is not declared by its owner as an implicit joint solve";
		// M7b: an owned exchange is implicit through the owner's solve, but the
		// member's results still depend on every member upstream of it (a partner
		// whose own model is preview, e.g. rigid.bodies with plane contact, makes
		// the coupled members preview too; the M7 prerequisites omitted this).
		else if (ownedOnly && !membersPredictive) m.couplingLimit = "a member of the coupling is not predictive";
		else if (ownedOnly) { /* implicit through the owner's solve */ }
		else if (!implicit) m.couplingLimit = "explicit staggered coupling is first order in the macro step and lags one partner by a step";
		else if (!(policy.convergenceTolerance > 0 && policy.convergenceTolerance <= kPredictiveCouplingTolerance))
			m.couplingLimit = "implicit coupling needs a convergence tolerance in (0, 1e-6] to be predictive";
		else if (!exact) m.couplingLimit = "a connection goes through a model adapter (preview)";
		else if (!membersPredictive) m.couplingLimit = "a member of the coupling is not predictive";
		else if (!haveEvidence) m.couplingLimit = "the coupling " + kind + " has no passing evidence" +
			(!why.empty() ? ": " + why : coupled.scope.empty() ? std::string() : ": " + coupled.scope);
		auto& ev = m.description.evidence;
		EvidenceConditions conditions = ev.conditions;
		conditions.push_back({"coupling", {ownedOnly ? std::string("owned-implicit") : implicit ? std::string("implicit-") + OrderName(policy.order) :
			std::string("staggered-") + OrderName(policy.order)}});
		if (haveEvidence && !ownedOnly) {
			for (const auto& c : coupled.conditions) conditions.push_back({"coupling_" + c.first, c.second});
			for (const auto& c : coupled.cases) ev.cases.push_back(c);
		}
		std::sort(conditions.begin(), conditions.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		ev.conditions = conditions;
		if (ownedOnly)
			ev.scope += std::string(ev.scope.empty() ? "" : " ") + "Coupled in a co-stepping group through exchanges owned by "
				"a member that solves the partner's motion inside its own step (one exchange per macro step); the coupling is "
				"covered by that member's own evidence.";
		else
			ev.scope += std::string(ev.scope.empty() ? "" : " ") + "Coupled in a co-stepping group (" + kind + ", " +
				(implicit ? "implicit" : "staggered") + " " + OrderName(policy.order) + ")" +
				(haveEvidence ? ": " + coupled.scope :
				 !coupled.scope.empty() ? ": the coupling's evidence is preview (" + coupled.scope + ")" :
				 std::string(": the coupling itself has no evidence")) + ".";
		if (!m.couplingLimit.empty()) {
			ev.fidelity = "preview";
			m.description.capabilities.fidelityLimit = m.couplingLimit;
			m.description.notes.push_back("coupling: " + m.couplingLimit);
		}
		m.description.inputs.push_back(kCouplingInput);
		m.keyInputs = std::make_unique<CouplingInputs>(*m.inputs, coupling);
		if (!PrepareCacheDescription(m.description, *m.keyInputs, "", error)) return Fail(error, "member " + m.name + ": " + error);
		m.publisher.Reset(m.description.cache);
	}
	for (std::size_t i = 0; i < members_.size(); ++i)
		if (!members_[i]->cached) members_[i]->exchange = std::make_unique<Exchange>(*this, i);
	configured_ = true;
	return true;
}

// Attaches a disk CacheWriter to a live member (starting a new epoch or resuming
// a matching partial cache). Must be called after Configure and before Start.
bool SimulationGroup::Record(const std::string& member, const fs::path& root, std::size_t budget, bool resume, std::string& error)
{
	if (!configured_ || started_) return Fail(error, "record after Configure and before Start");
	for (auto& m : members_) {
		if (m->name != member || m->cached) continue;
		if (m->recorder) return Fail(error, "member " + member + " is already recorded");
		std::string parent;
		std::error_code ec;
		auto cache = m->description.cache;
		if (fs::exists(root/"manifest.cbor", ec)) {
			CacheSnapshot old;
			if (!CacheSnapshot::Open(root, budget, old, error)) return false;
			if (resume) {
				if (old.Description().key != cache.key) return Fail(error, "resume: the cache at " + root.string() + " holds another key");
				cache.epoch = old.Description().epoch;
			} else cache.epoch = DeriveEpoch(cache.key, old.Digest());
			parent = old.Digest();
		} else if (resume) return Fail(error, "resume: no cache at " + root.string());
		auto writer = std::make_unique<CacheWriter>();
		if (!writer->Begin(root, cache, parent, resume, budget, error)) return false;
		m->description.cache = cache;
		m->publisher.Reset(cache);
		m->recorder = std::move(writer);
		m->recordRoot = root;
		return true;
	}
	return Fail(error, "no live member named " + member);
}

bool SimulationGroup::WriteGroupManifests(std::string& error)
{
	V::Values ms, cs;
	for (const auto& m : members_) {
		const CacheDescription& d = m->cached ? m->snapshot->Description() : m->description.cache;
		ms.push_back(V::MapValue({{"name", V::String(m->name)}, {"kind", V::String(m->cached ? "cache" : "live")},
			{"producer", V::String(d.producer)}, {"key", V::String(d.key)}, {"epoch", V::String(d.epoch)},
			{"fidelity", V::String(d.fidelity)}, {"solver", V::String(m->cached ? std::string() : m->description.solverId)},
			{"version", V::String(m->cached ? std::string() : m->description.version)},
			{"parameters", m->cached ? V::MapValue({}) : m->description.effectiveParameters}}));
	}
	for (const auto& l : links_)
		cs.push_back(V::MapValue({{"from", V::String(l->c.fromMember + "." + l->c.fromPort)},
			{"to", V::String(l->c.toMember + "." + l->c.toPort)}, {"adapter", V::String(l->c.adapter)},
			{"identity", V::String(l->identity)}}));
	std::vector<std::string> orderNames;
	for (std::size_t i : order_) orderNames.push_back(members_[i]->name);
	Bytes bytes;
	if (!RISECBOR64::Encode(V::MapValue({{"format", V::String("rise.simulation.group.v1")}, {"identity", V::String(identity_)},
		{"policy", PolicyValue(policy_, macroStep_, orderNames)}, {"members", V::ArrayValue(ms)}, {"connections", V::ArrayValue(cs)}}),
		bytes, &error)) return false;
	for (const auto& m : members_)
		if (m->recorder && !ReplaceFileDurably(m->recordRoot, kGroupManifestName, bytes, error)) return false;
	return true;
}

bool SimulationGroup::Start(std::string& error)
{
	if (!configured_ || started_) return Fail(error, "start once, after Configure");
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		if (!m.solver->Start(error)) return Fail(error, "member " + m.name + ": " + error);
	}
	if (!WriteGroupManifests(error)) return false;
	// Every member publishes its first frame and offers its initial state.
	if (quantized_ && QuantizeTime(time_) != time_)
		return Fail(error, "dose group start time must lie on simQuanta");
	stepStart_ = stepEnd_ = time_;
	iteration_ = 0;
	// A conserved source's zero offer must already share its receiver's
	// lattice, including when Jacobi consumes this offer on the first step.
	auto initialOrder = order_;
	std::stable_partition(initialOrder.begin(), initialOrder.end(), [&](std::size_t i) {
		return !members_[i]->description.capabilities.initialOfferUsesInputs;
	});
	for (std::size_t i : initialOrder) {
		Member& m = *members_[i];
		AdvanceRequest r;
		r.mode = AdvanceRequest::Mode::MacroStep;
		r.macroEnd = time_;
		AdvanceResult result;
		Sink sink(m, false);
		if (!m.solver->Advance(r, sink, m.exchange.get(), nullptr, result, error)) return Fail(error, "member " + m.name + ": " + error);
	}
	started_ = true;
	return true;
}

bool SimulationGroup::Latest(const Member& m, const std::string& port, double limit, std::shared_ptr<const Bytes>& value,
	double* offerTime) const
{
	value.reset();
	if (m.cached) {
		std::string ignored;
		double sampleTime = limit + m.timeOffset;
		if (m.feed->AcceptWithOfferTime(port, limit + m.timeOffset, value, sampleTime, ignored) != PortStatus::Ready)
			return false;
		if (offerTime) *offerTime = sampleTime - m.timeOffset;
		return true;
	}
	const auto it = m.offers.find(port);
	if (it == m.offers.end()) return false;
	for (auto e = it->second.rbegin(); e != it->second.rend(); ++e)
		if (e->first <= limit) {
			value = e->second;
			if (offerTime) *offerTime = e->first;
			return true;
		}
	return false;
}

PortStatus SimulationGroup::ResolveStatic(const std::string& digest, std::size_t budget, std::shared_ptr<const Bytes>& payload,
	std::string& error) const
{
	for (const auto& m : members_) {
		if (m->cached) {
			std::string why;
			if (m->feed->ResolveStatic(digest, budget, payload, why) == PortStatus::Ready) return PortStatus::Ready;
			continue;
		}
		const auto it = m->statics.find(digest);
		if (it == m->statics.end()) continue;
		if (it->second->size() > budget) { error = "static payload exceeds the budget"; return PortStatus::Failed; }
		payload = it->second;
		return PortStatus::Ready;
	}
	error = "static payload not offered: " + digest;
	return PortStatus::Unavailable;
}

// Delivers a link's current payload: relaxed iterate when sub-iterating, or the
// latest offer up to step-start/step-end, running and memoizing any port adapter.
bool SimulationGroup::Serve(Link& l, std::shared_ptr<const Bytes>& value, std::string& error)
{
	value.reset();
	if (l.relaxed) {
		value = l.relaxed;
		return true;
	}
	std::shared_ptr<const Bytes> raw;
	return ServeRawAdapted(l, raw, error) && ApplyCarryDose(l, raw, value, error);
}

bool SimulationGroup::ServeRawAdapted(Link& l, std::shared_ptr<const Bytes>& value, std::string& error,
                                      bool producerEndOfStep)
{
	value.reset();
	// Jacobi reads the step-start values on the first pass; Gauss-Seidel and the
	// later passes of an implicit step read the end-of-step offers.  A cache
	// stands in for a member that has always advanced (Gauss-Seidel) or not
	// yet (Jacobi), on every pass alike.
	const bool jacobi = policy_.order == ExchangeOrder::Jacobi;
	const double limit =
	    producerEndOfStep && !members_[l.from]->cached ? stepEnd_
		: members_[l.from]->cached
	        ? (jacobi ? stepStart_ : stepEnd_)
	        :
	        // M7e: a port that reads its source's state at the macro step's start gets it in any order.
	        l.accept.startOfStep ? stepStart_
	                             : (jacobi && iteration_ == 0 ? stepStart_ : stepEnd_);
	std::shared_ptr<const Bytes> raw;
	IPortAdapter::Bracket bracket;
	const bool bracketed = l.adapter && l.adapter->WantsBracket();
	if (bracketed) {
		// m3a.11 (contract Appendix C, additive): the payloads bracketing the middle of the macro step,
		// which the accepting member holds over [stepStart, stepEnd].  From a cache: its entries around
		// the midpoint in cache time (group time + the member's offset); from a live member: its latest
		// offer up to the usual limit, alone (no later value exists yet).
		const Member& src = *members_[l.from];
		if (src.cached) {
			bracket.time = 0.5*(stepStart_ + stepEnd_) + src.timeOffset;
			bracket.holdBegin = stepStart_ + src.timeOffset;
			bracket.holdEnd = stepEnd_ + src.timeOffset;
			std::string why;
			const PortStatus st = src.feed->AcceptBracket(l.c.fromPort, bracket.time, bracket.before, bracket.beforeTime,
				bracket.after, bracket.afterTime, why);
			if (st == PortStatus::Failed) return Fail(error, l.c.fromMember + "." + l.c.fromPort + ": " + why);
			if (st != PortStatus::Ready) return true;   // nothing at or before: Unavailable
		} else {
			const auto it = src.offers.find(l.c.fromPort);
			if (it == src.offers.end()) return true;
			for (auto e = it->second.rbegin(); e != it->second.rend(); ++e)
				if (e->first <= limit) { bracket.before = e->second; bracket.beforeTime = bracket.afterTime = e->first; break; }
			if (!bracket.before) return true;
			bracket.time = limit;
			bracket.holdBegin = stepStart_;
			bracket.holdEnd = stepEnd_;
		}
		raw = bracket.before;
		l.rawOfferTime = bracket.beforeTime;
	} else {
		double rawTime = limit;
		if (!Latest(*members_[l.from], l.c.fromPort, limit, raw, &rawTime)) return true;   // nothing yet: Unavailable
		l.rawOfferTime = rawTime;
	}
	if (!l.adapter) {
		l.memoRaw = raw;
		l.memoOut = raw;
		value = raw;
		return true;
	}
	std::vector<std::shared_ptr<const Bytes>> aux;
	for (const auto& a : l.aux) {
		std::shared_ptr<const Bytes> x;
		Latest(*members_[a.first], a.second, limit, x);
		aux.push_back(x);
	}
	if (l.memoOut && l.memoRaw == raw && l.memoAux == aux && (!bracketed || (l.memoAfter == bracket.after &&
		l.memoTimes[0] == bracket.time && l.memoTimes[1] == bracket.holdBegin && l.memoTimes[2] == bracket.holdEnd))) {
		value = l.memoOut;
		return true;
	}
	const StaticPayloadResolver resolve = [this](const std::string& d, std::size_t b, std::shared_ptr<const Bytes>& p, std::string& e) {
		return ResolveStatic(d, b, p, e) == PortStatus::Ready;
	};
	std::shared_ptr<const Bytes> out;
	if (bracketed ? !l.adapter->ConvertBracketed(l.offer, l.accept, bracket, aux, resolve, out, error) :
		!l.adapter->ConvertWithAuxiliary(l.offer, l.accept, *raw, aux, resolve, out, error))
		return Fail(error, l.c.fromMember + "." + l.c.fromPort + " -> " + l.c.toMember + "." + l.c.toPort + ": " + error);
	l.memoRaw = raw; l.memoAux = aux; l.memoOut = out;
	l.memoAfter = bracket.after;
	l.memoTimes[0] = bracket.time; l.memoTimes[1] = bracket.holdBegin; l.memoTimes[2] = bracket.holdEnd;
	value = out;
	return true;
}

bool SimulationGroup::ApplyCarryDose(Link& l, const std::shared_ptr<const Bytes>& raw,
                                     std::shared_ptr<const Bytes>& value, std::string& error)
{
	value = raw;
	const double dt = stepEnd_ - stepStart_;
	if (!raw || !l.hasConservedDose) return true;
	if (dt <= 0) return l.accept.codec != "field.v1" || ValidateDoseSchema(l.accept, *raw, error);
	std::shared_ptr<const Bytes> layout = raw, oldLayout;
	// Canonicalization is unconditional, including uniform inactive bricks.
	if (!AlignDosePair(l.accept, raw, l.carryDose.layout ? l.carryDose.layout : raw, layout, oldLayout, error))
		return false;
	std::vector<double> numbers, carry;
	std::vector<int> groups;
	if (!ValidateDoseSchema(l.accept, *layout, error) ||
	    !PayloadVector(l.accept.codec, *layout, {}, numbers, groups, error))
		return false;
	carry.assign(numbers.size(), 0);
	if (l.carryDose.layout && !RemapDose(l.accept, l.carryDose, *layout, carry, error)) return false;
	const bool multiPass = policy_.subIterations > 1 && policy_.ownedExchanges.empty();
	// A completed producer has no next iterate to replace a warm-start rate.
	const bool finishedAtStart = !members_[l.from]->cached && members_[l.from]->solver->Position().finished &&
	                             members_[l.from]->solver->Position().time <= stepStart_;
	const bool stale =
	    !members_[l.from]->cached &&
	    (((!multiPass || finishedAtStart) && l.rawOfferTime <= stepStart_) || l.rawOfferTime < stepStart_);
	const double sourceDt = OfferedDoseDuration(members_[l.from]->cached, l.rawOfferTime, stepStart_, stepEnd_);
	for (std::size_t q = 0; q < numbers.size(); ++q) {
		if (!l.accept.channels[static_cast<std::size_t>(groups[q])].conserveIntegralDose) continue;
		const double base = stale ? 0 : numbers[q], target = base * sourceDt + carry[q];
		float f = static_cast<float>(sourceDt == dt ? base + carry[q] / dt : target / dt);
		if (target == 0)
			f = 0;
		else if ((target > 0 && double(f) * dt > target) || (target < 0 && double(f) * dt < target))
			f = std::nextafter(f, 0.0f);
		if (f == 0) f = 0;
		if (!std::isfinite(f)) return Fail(error, "integral dose overflow");
		numbers[q] = f;
	}
	return ReplaceVector(l.accept.codec, *layout, numbers, value, error);
}

bool SimulationGroup::CommitCarryDose(std::string& error)
{
	const double dt = stepEnd_ - stepStart_;
	if (!(dt > 0)) return true;
	std::vector<GridDose> next;
	next.reserve(links_.size());
	for (auto& l : links_) {
		if (!l->hasConservedDose) {
			next.push_back(l->carryDose);
			continue;
		}
		// Account for what the producer generated even when the receiver deliberately
		// consumed its start-of-step state. That unserved fresh dose must be banked.
		std::shared_ptr<const Bytes> raw;
		const bool ok = ServeRawAdapted(*l, raw, error, true);
		if (!ok) return false;
		if (!raw) {
			next.push_back(l->carryDose);
			continue;
		}
		if (!ValidateDoseSchema(l->accept, *raw, error)) return false;
		const bool stale = !members_[l->from]->cached && l->rawOfferTime <= stepStart_;
		const double sourceDt =
		    OfferedDoseDuration(members_[l->from]->cached, l->rawOfferTime, stepStart_, stepEnd_);
		if (l->accept.codec == "grid.v1" && !TransferSupport(raw, l->accept.doseTransfers, raw, error))
			return false;
		std::shared_ptr<const Bytes> fresh, served;
		if (!AlignDosePair(l->accept, raw, l->served ? l->served : raw, fresh, served, error)) return false;
		if (l->carryDose.layout) {
			std::shared_ptr<const Bytes> ignored, expanded;
			if (!AlignDosePair(l->accept, fresh, l->carryDose.layout, expanded, ignored, error) ||
			    !AlignDosePair(l->accept, expanded, served, fresh, served, error))
				return false;
		}
		std::vector<double> a, b, d;
		std::vector<int> groups, ignored;
		if (!PayloadVector(l->accept.codec, *fresh, {}, a, groups, error) ||
		    !PayloadVector(l->accept.codec, *served, {}, b, ignored, error))
			return false;
		if (a.size() != b.size() || groups != ignored) return Fail(error, "delivered dose layout changed");
		d.assign(a.size(), 0);
		if (l->carryDose.layout && !RemapDose(l->accept, l->carryDose, *fresh, d, error)) return false;
		// A receiver can reach its last output partway through this interval.
		// Debit only what it integrated and keep any remainder in the ledger.
		const auto receiver = members_[l->to]->solver->Position();
		const double receivedDt = receiver.finished ? std::clamp(receiver.time - stepStart_, 0.0, dt) : dt;
		const auto oldDose = d;
		for (std::size_t q = 0; q < d.size(); ++q) {
			if (!l->accept.channels[static_cast<std::size_t>(groups[q])].conserveIntegralDose) {
				d[q] = 0;
				continue;
			}
			const double produced = stale ? 0 : a[q], delivered = l->served ? b[q] : 0;
			d[q] += sourceDt == receivedDt ? sourceDt * (produced - delivered)
			                              : produced * sourceDt - delivered * receivedDt;
			if (!std::isfinite(d[q])) return Fail(error, "nonfinite integral dose ledger");
			if (std::fabs(d[q]) <= 1e-30) d[q] = 0;
		}
		const auto apply = l->accept.codec == "grid.v1" ? ApplyDoseTransfers : ApplyFieldDoseTransfers;
		if (!apply(*fresh, l->accept.doseTransfers, oldDose, d, dt, error)) return false;
		GridDose carry{fresh, std::move(d)};
		if (!PruneDose(l->accept, carry, error)) return false;
		next.push_back(std::move(carry));
	}
	for (std::size_t i = 0; i < links_.size(); ++i)
		links_[i]->carryDose = std::move(next[i]);
	return true;
}

SimulationGroup::AdvanceOutcome SimulationGroup::AdvanceAll(double b, bool buffered, std::string& error,
	const std::function<bool(std::size_t)>* continueAfterVeto)
{
	bool vetoed = false;
	std::string vetoError;
	// A hard failure is a failure even after an earlier member vetoed and the pass went on.
	const auto failed = [&](const std::string& message) {
		couplingVeto_ = false;
		Fail(error, message);
		return AdvanceOutcome::Failed;
	};
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		if (m.Finished()) continue;
		AdvanceRequest r;
		r.mode = AdvanceRequest::Mode::MacroStep;
		r.macroEnd = b;
		AdvanceResult result;
		Sink sink(m, buffered);
		DetailProgress progress(m.detail);
		if (!m.solver->Advance(r, sink, m.exchange.get(), &progress, result, error))
			return failed("member " + m.name + " at t = " + std::to_string(b) + ": " + error);
		if (result.status == AdvanceResult::Status::Stopped)
			return failed("member " + m.name + " stopped inside a macro step");
		if (m.solver->HasCouplingVeto()) {
			couplingVeto_ = true;
			++report_.vetoes;
			if (!continueAfterVeto || !(*continueAfterVeto)(i)) {
				if (!continueAfterVeto) report_.vetoRule = 'c';   // a single pass: no pass left
				Fail(error, "member " + m.name + " vetoed the coupling attempt");
				return AdvanceOutcome::VetoStop;
			}
			if (!vetoed) vetoError = "member " + m.name + " vetoed the coupling attempt";
			vetoed = true;
		}
	}
	// A vetoed pass that went on is complete but not acceptable; the caller reads couplingVeto_.
	if (vetoed) error = vetoError;
	return AdvanceOutcome::Advanced;
}

// Phase 3: the group ledger of banked staggered interphase quantities, read
// after every accepted (sub)step from the members that report one.
void SimulationGroup::LedgerCarries()
{
	report_.carries.clear();
	report_.carryTotal = ISimulationSolver::CouplingCarries();
	for (std::size_t i : order_) {
		const Member& m = *members_[i];
		if (!m.solver) continue;
		ISimulationSolver::CouplingCarries c;
		if (!m.solver->CouplingCarry(c)) continue;
		report_.carries.emplace_back(m.name, c);
		report_.carryTotal.massKG += c.massKG;
		report_.carryTotal.enthalpyJ += c.enthalpyJ;
		for (int a = 0; a < 3; ++a) report_.carryTotal.momentumKGMPerS[a] += c.momentumKGMPerS[a];
		report_.carryTotal.radiationJ += c.radiationJ;
	}
}

void SimulationGroup::DropAfter(double t)
{
	for (auto& m : members_)
		for (auto& p : m->offers) {
			auto& list = p.second;
			list.erase(std::remove_if(list.begin(), list.end(), [t](const auto& e) { return e.first > t; }), list.end());
		}
}

void SimulationGroup::Prune(double t)
{
	for (auto& m : members_)
		for (auto& p : m->offers) {
			auto& list = p.second;
			std::size_t keep = 0;
			for (std::size_t k = 0; k < list.size(); ++k) if (list[k].first <= t) keep = k;
			if (keep > 0) list.erase(list.begin(), list.begin() + static_cast<std::ptrdiff_t>(keep));
		}
}

// One token per live solver for the interval. Repeated passes and a failed
// split both restore from it. Recursive halves have their own starting state.
struct SimulationGroup::IntervalState {
	std::vector<std::shared_ptr<const SolverStateToken>> states;
	std::vector<std::vector<Member::HeldFrame>> held;
};

bool SimulationGroup::StepInterval(double a, double b, int depth, std::string& error)
{
	stepStart_ = a;
	stepEnd_ = b;
	for (auto& l : links_) { l->served.reset(); l->relaxed.reset(); }
	// An owned exchange is solved inside its owner, in one pass.
	const bool multiPass = policy_.subIterations > 1 && policy_.ownedExchanges.empty();
	if (!transactional_ && !multiPass) {
		iteration_ = 0;
		couplingVeto_ = false;
		if (AdvanceAll(b, false, error) != AdvanceOutcome::Advanced) return false;
		for (auto& l : links_) l->accepted = l->served;
		report_.iterations = 1;
		++report_.totalIterations;
		report_.residual = 0;
		LedgerCarries();
		ObserveAcceptedStep(b);
		return true;
	}

	IntervalState initial;
	initial.states.resize(members_.size());
	for (const auto& m : members_)
		initial.held.push_back(m->heldFrames);
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		if (!m.Finished() && !m.solver->SaveState(initial.states[i], error))
			return Fail(error, "member " + m.name + ": " + error);
	}
	if (!transactional_) return StepIntervalAttempt(a, b, depth, initial, error);

	const auto observationCount = observations_.size();
	std::vector<decltype(Member::offers)> offers;
	std::vector<std::shared_ptr<const Bytes>> accepted;
	std::vector<GridDose> doses;
	for (const auto& m : members_)
		offers.push_back(m->offers);
	for (const auto& l : links_) {
		doses.push_back(l->carryDose);
		accepted.push_back(l->accepted);
	}
	if (!StepIntervalAttempt(a, b, depth, initial, error)) {
		const std::string reason = error;
		observations_.resize(observationCount);
		for (std::size_t i : order_) {
			if (initial.states[i] && !members_[i]->solver->RestoreState(*initial.states[i], error)) return false;
		}
		for (std::size_t i = 0; i < members_.size(); ++i) {
			members_[i]->offers = std::move(offers[i]);
			members_[i]->heldFrames = std::move(initial.held[i]);
		}
		for (std::size_t i = 0; i < links_.size(); ++i) {
			links_[i]->carryDose = std::move(doses[i]);
			links_[i]->accepted = accepted[i];
			links_[i]->served.reset();
			links_[i]->relaxed.reset();
		}
		stepStart_ = a;
		stepEnd_ = b;
		error = reason;
		return false;
	}
	if (depth != 0) return true;

	// Publish only once the complete macro step is accepted. Replay diagnostics
	// after publication, retaining each accepted substep's report and inputs.
	for (std::size_t i : order_) {
		if (!Sink::Flush(*members_[i], error)) {
			observations_.resize(observationCount);
			return false;
		}
	}
	auto observations = std::move(observations_);
	observations_.clear();
	const auto finalReport = report_;
	std::vector<std::shared_ptr<const Bytes>> finalAccepted;
	for (const auto& l : links_)
		finalAccepted.push_back(l->accepted);
	for (const auto& observation : observations) {
		report_ = observation.report;
		for (std::size_t i = 0; i < links_.size(); ++i)
			links_[i]->accepted = observation.accepted[i];
		if (observer_) observer_(observation.time, *this);
	}
	report_ = finalReport;
	for (std::size_t i = 0; i < links_.size(); ++i)
		links_[i]->accepted = finalAccepted[i];
	return true;
}

void SimulationGroup::ObserveAcceptedStep(double time)
{
	if (!observer_) return;
	if (!transactional_) {
		observer_(time, *this);
		return;
	}
	StepObservation observation;
	observation.time = time;
	observation.report = report_;
	for (const auto& l : links_)
		observation.accepted.push_back(l->accepted);
	observations_.push_back(std::move(observation));
}

bool SimulationGroup::StepIntervalAttempt(double a, double b, int depth, const IntervalState& initial,
                                          std::string& error)
{
	const bool multiPass = policy_.subIterations > 1 && policy_.ownedExchanges.empty();
	auto restore = [&]() {
		for (std::size_t i : order_) {
			Member& m = *members_[i];
			// Statics stay: they are immutable, and a solver that published one in a
			// repeated pass need not publish it again after RestoreState.
			m.heldFrames = initial.held[i];
			if (initial.states[i] && !m.solver->RestoreState(*initial.states[i], error))
				return Fail(error, "member " + m.name + ": " + error);
		}
		return true;
	};
	const StaticPayloadResolver resolve = [this](const std::string& d, std::size_t bud, std::shared_ptr<const Bytes>& p, std::string& e) {
		return ResolveStatic(d, bud, p, e) == PortStatus::Ready;
	};
	std::ostringstream diagnostic;
	struct Pending {
		Link* link;
		std::vector<double> served, r;
		std::vector<int> groups;
		std::shared_ptr<const Bytes> fresh, canonicalServed;
	};
	std::vector<Pending> pending;
	std::map<const Link*, std::map<int,double>> omega;
	std::map<const Link*, std::string> lastLayout;
	std::map<const Link*, std::vector<double>> lastR;
	const unsigned maxPasses = multiPass ? policy_.subIterations : 1;
	// Spec Appendix A §2.2.3 veto rules.  What each link served in the previous pass:
	// rule (b) asks whether another pass could change a vetoing member's inputs.
	std::map<const Link*, std::shared_ptr<const Bytes>> previousServed;
	std::string vetoDiagnostic;
	unsigned k = 0;
	auto sameServed = [](const std::shared_ptr<const Bytes>& x, const std::shared_ptr<const Bytes>& y) {
		return x == y || (x && y && *x == *y);
	};
	// (b), and (c) at the veto itself: stop the pass now (members after it need not advance).
	// (b) is a one-pass check: from k = 1 on, every link into the vetoing member is fresh and
	// served the same bytes as in the previous pass, so another pass would repeat this one.
	// A member with no inbound link meets it at k = 0 (nothing another pass could change).
	const std::function<bool(std::size_t)> continueAfterVeto = [&](std::size_t member) {
		if (k + 1 >= maxPasses) { report_.vetoRule = 'c'; return false; }
		bool fixed = true;
		for (const auto& l : links_) {
			if (l->to != member) continue;
			const auto previous = previousServed.find(l.get());
			fixed = fixed && k >= 1 && l->fresh && previous != previousServed.end() &&
			        sameServed(previous->second, l->served);
		}
		if (fixed) { report_.vetoRule = 'b'; return false; }
		return true;
	};
	for (; k < maxPasses; ++k) {
		iteration_ = k;
		if (k > 0 && !restore()) return false;
		for (auto& l : links_) l->served.reset();
		couplingVeto_ = false;
		const AdvanceOutcome outcome = AdvanceAll(b, true, error, &continueAfterVeto);
		if (outcome == AdvanceOutcome::Failed) return false;
		if (outcome == AdvanceOutcome::VetoStop) { ++report_.totalIterations; vetoDiagnostic = error; break; }
		if (couplingVeto_) { vetoDiagnostic = error; error.clear(); }
		for (const auto& l : links_) previousServed[l.get()] = l->served;
		++report_.totalIterations;
		// Residuals: what each connection would serve now (the end-of-step offers) against what it served.
		bool converged = true;
		double worst = 0;
		std::vector<std::pair<std::string,double>> residuals;
		diagnostic.str("");
		for (auto& l : links_) {
			if (!multiPass) break;
			if (!l->served) continue;
			const auto relaxed = l->relaxed;
			l->relaxed.reset();
			const unsigned saved = iteration_;
			iteration_ = 1;                 // the end-of-step value
			std::shared_ptr<const Bytes> fresh;
			const bool ok = Serve(*l, fresh, error);
			iteration_ = saved;
			l->relaxed = relaxed;
			if (!ok) return false;
			if (!fresh) continue;
			std::shared_ptr<const Bytes> canonicalServed = l->served;
			if ((l->accept.codec == "grid.v1" || l->hasConservedDose) &&
			    !AlignDosePair(l->accept, fresh, l->served, fresh, canonicalServed, error))
				return false;
			std::vector<double> vn, vs;
			std::vector<int> groups, ignoredGroups;
			if (!PayloadVector(l->accept.codec, *fresh, resolve, vn, groups, error) ||
			    !PayloadVector(l->accept.codec, *canonicalServed, resolve, vs, ignoredGroups, error))
				return Fail(error, "coupling residual: " + error);
			std::vector<double> r(vn.size());
			bool shape = vn.size() == vs.size();
			if (shape) for (std::size_t q = 0; q < vn.size(); ++q) r[q] = vn[q] - vs[q];
			const double rn = shape ? Norm(r) : INFINITY, nn = Norm(vn);
			double rel = rn / std::max(nn, 1e-300);
			bool channelConverged = true;
			if ((l->accept.codec == "grid.v1" || l->hasConservedDose) && shape) {
				std::map<int, std::pair<double, double>> norms;
				for (std::size_t q = 0; q < r.size(); ++q) {
					norms[groups[q]].first += r[q] * r[q];
					norms[groups[q]].second += vn[q] * vn[q];
				}
				rel = 0;
				for (const auto& n : norms) {
					const double nr = std::sqrt(n.second.first), nv = std::sqrt(n.second.second);
					rel = std::max(rel, nr / std::max(nv, 1e-300));
					channelConverged =
					    channelConverged && nr <= policy_.convergenceTolerance * nv + policy_.absoluteTolerance;
				}
			}
			const std::string name = l->c.fromMember + "." + l->c.fromPort + "->" + l->c.toMember + "." + l->c.toPort;
			residuals.emplace_back(name, rel);
			worst = std::max(worst, std::isfinite(rel) ? rel : 1e300);
			diagnostic << " " << name << " " << rn << " (relative " << rel << ")";
			const bool linkConverged =
			    policy_.convergenceTolerance > 0
			        ? ((l->accept.codec == "grid.v1" || l->hasConservedDose)
			               ? channelConverged && shape
			               : rn <= policy_.convergenceTolerance * nn + policy_.absoluteTolerance)
			        : false;
			converged = converged && linkConverged;
			// The next iterate: under-relaxed, unless the source always advances first.
			if (l->fresh || !shape) { l->relaxed.reset(); continue; }
			pending.push_back({l.get(), std::move(vs), std::move(r), std::move(groups), fresh, canonicalServed});
		}
		// Relaxation factors per (connection, group) -- a position and a velocity
		// beside it relax separately -- updated by Aitken's rule from the second
		// iterate on (either sign: a monotonically divergent map needs omega < 0;
		// |omega| in [1e-4, 2]).
		for (auto& p : pending) {
			std::map<int, std::pair<double,double>> sums;   // group -> (num, den)
			auto& last = lastR[p.link];
			if (p.link->accept.codec == "grid.v1") {
				GridFrame grid;
				if (!DecodeGrid(*p.canonicalServed, SimulationGridCodecBudget(), grid, error)) return false;
				V::Values channels;
				for (const auto& c : grid.channels) {
					V::Values blocks;
					for (const auto& b : c.blocks)
						blocks.push_back(
						    V::ArrayValue({V::Signed(b.origin[0]), V::Signed(b.origin[1]), V::Signed(b.origin[2]),
							               V::Unsigned(b.dimensions[0]), V::Unsigned(b.dimensions[1]),
							               V::Unsigned(b.dimensions[2])}));
					channels.push_back(V::ArrayValue({V::String(c.name), V::ArrayValue(blocks)}));
				}
				const std::string layout = Hash(V::ArrayValue(channels));
				if (lastLayout[p.link] != layout) {
					last.clear();
					omega[p.link].clear();
					lastLayout[p.link] = layout;
				}
			}
			const bool have = policy_.aitken && last.size() == p.r.size();
			if (have)
				for (std::size_t q = 0; q < p.r.size(); ++q) {
					const double d = p.r[q] - last[q];
					sums[p.groups[q]].first += last[q]*d;
					sums[p.groups[q]].second += d*d;
				}
			auto& w = omega[p.link];
			for (int g : p.groups) if (!w.count(g)) w[g] = policy_.relaxation;
			if (have)
				for (const auto& sgrp : sums)
					if (sgrp.second.second > 0 && std::isfinite(sgrp.second.first/sgrp.second.second))
					{
						const double f = -w[sgrp.first]*sgrp.second.first/sgrp.second.second;
						w[sgrp.first] = (p.link->accept.codec == "grid.v1" || p.link->hasConservedDose)
						                    ? std::min(1.0, std::max(1e-4, f > 0 ? f : policy_.relaxation))
						                    : std::copysign(std::min(2.0, std::max(1e-4, std::fabs(f))), f);
					}
			last = p.r;
			std::vector<double> rawVector, freshVector;
			std::vector<int> freshGroups;
			if (!PayloadVector(p.link->accept.codec, *p.fresh, resolve, freshVector, freshGroups, error))
				return false;
			if (p.link->hasConservedDose) {
				std::shared_ptr<const Bytes> raw, aligned, ignored;
				const unsigned prior = iteration_;
				iteration_ = 1;
				const bool ok = ServeRawAdapted(*p.link, raw, error);
				iteration_ = prior;
				std::vector<int> ignoredGroups;
				if (!ok || !raw ||
				    !AlignDosePair(p.link->accept, raw, p.canonicalServed, aligned, ignored, error) ||
				    !PayloadVector(p.link->accept.codec, *aligned, {}, rawVector, ignoredGroups, error))
					return false;
				if (rawVector.size() != p.served.size()) return Fail(error, "raw dose relaxation layout mismatch");
			}
			std::vector<double> next(p.served.size());
			bool all1 = true;
			for (std::size_t q = 0; q < next.size(); ++q) {
				const bool cease =
				    p.link->hasConservedDose &&
				    p.link->accept.channels[static_cast<std::size_t>(p.groups[q])].conserveIntegralDose &&
				    rawVector[q] == 0;
				const double f = cease ? 1.0 : w[p.groups[q]];
				all1 = all1 && f == 1;
				next[q] = f == 1 ? freshVector[q] : p.served[q] + f * p.r[q];
			}
			std::shared_ptr<const Bytes> relaxedNext;
			std::string why;
			if (!all1 && ReplaceVector(p.link->accept.codec, *p.canonicalServed, next, relaxedNext, why))
				p.link->relaxed = relaxedNext;
			else p.link->relaxed = p.fresh;
		}
		pending.clear();
		if (policy_.convergenceTolerance == 0 && k + 1 == policy_.subIterations) converged = true;
		if (couplingVeto_) {
			// A clipped iterate is never accepted.  (a): every link has converged, so another
			// pass would serve the same values and clip again.  (c): this was the last pass.
			// A fixed pass count (tolerance 0) forces converged on the last pass: that is (c).
			const bool forced = policy_.convergenceTolerance == 0 && k + 1 == policy_.subIterations;
			if (converged && !forced) { report_.vetoRule = 'a'; break; }
			if (k + 1 >= maxPasses) { report_.vetoRule = 'c'; break; }
			continue;
		}
		if (converged) {
			if (quantized_ && !CommitCarryDose(error)) return false;
			if (!transactional_) {
				for (std::size_t i : order_)
					if (!Sink::Flush(*members_[i], error)) return false;
			}
			for (auto& l : links_) { l->accepted = l->served; l->relaxed.reset(); }
			report_.iterations = k + 1;
			report_.residual = worst;
			report_.connectionResiduals = residuals;
			LedgerCarries();
			ObserveAcceptedStep(b);
			return true;
		}
	}
	if (!restore()) return false;
	for (auto& l : links_) l->relaxed.reset();
	const double floor = policy_.minimumMacroStep > 0 ? policy_.minimumMacroStep : macroStep_/64;
	if (policy_.onNonConvergence == GroupPolicy::NonConvergence::Halve && (b - a)/2 >= floor) {
		DropAfter(a);
		++report_.halvings;
		const double m = quantized_ ? a + std::floor((b - a) / SimQuantum / 2) * SimQuantum : a + (b - a) / 2;
		if (!(m > a && m < b) || m - a < floor || b - m < floor)
			return Fail(error, "simQuanta halving reached its minimum step");
		return StepInterval(a, m, depth + 1, error) && StepInterval(m, b, depth + 1, error);
	}
	std::ostringstream out;
	if (couplingVeto_)
		out << vetoDiagnostic << " on [" << a << ", " << b << "] s" << (depth ? " (after halving)" : "") << " (rule "
			<< (report_.vetoRule ? report_.vetoRule : '?') << ": "
			<< (report_.vetoRule == 'a' ? "every link converged and the veto remained"
			    : report_.vetoRule == 'b' ? "the vetoing member's inputs cannot change in another pass"
			                              : "no pass left") << ")";
	else
		out << "coupling did not converge in " << policy_.subIterations << " iterations on [" << a << ", " << b << "] s"
			<< (depth ? " (after halving)" : "") << ": residuals" << diagnostic.str();
	return Fail(error, out.str());
}

bool SimulationGroup::StepMacro(std::string& error)
{
	if (!started_) return Fail(error, "start or restore the group first");
	if (Finished()) return true;
	// A finished receiver cannot accept another step.  Dose its producer
	// delivered after that is dropped and recorded, not an error: a producer
	// may legitimately outlive the simulation it feeds.
	if (quantized_) {
		for (auto& l : links_) {
			if (!l->carryDose.layout || !members_[l->to]->Finished()) continue;
			DroppedDose d;
			d.connection = l->c.fromMember + "." + l->c.fromPort + " -> " + l->c.toMember + "." + l->c.toPort;
			for (double x : l->carryDose.values)
				if (x != 0) { d.total += x; ++d.values; }
			dropped_.push_back(std::move(d));
			l->carryDose = {};
		}
		if (Finished()) return true;
	}
	const double a = time_;
	double b = members_[order_.front()]->description.cache.startTime + static_cast<double>(steps_ + 1)*macroStep_;
	// M7e: a macro end within 1e-6 of a macro step of an output time is that output time.
	// A macro step that should divide the frame interval but is written a few ulp short (or
	// long) otherwise leaves a sliver segment between the two at every frame (a sheet's
	// load over it was enormous, and the cloth's step after it tiny: the M7d demo slowed a
	// hundredfold).  Exact multiples are unchanged.
	for (std::size_t i : order_) {
		const CacheDescription& d = members_[i]->description.cache;
		if (!(d.interval > 0)) continue;
		const double k = std::nearbyint((b - d.startTime)/d.interval);
		if (k < 0 || k >= static_cast<double>(d.count)) continue;
		const double t = d.startTime + k*d.interval;
		if (t != b && t > a && std::fabs(t - b) <= 1e-6*macroStep_) { b = t; break; }
	}
	if (quantized_) b = QuantizeTime(b);
	if (!(b > a)) return Fail(error, "macro step is smaller than one simulation quantum");
	report_ = StepReport();
	if (!StepInterval(a, b, 0, error)) return false;
	time_ = b;
	++steps_;
	Prune(b);
	return true;
}

bool SimulationGroup::Finished() const
{
	for (std::size_t i : order_) if (!members_[i]->Finished()) return false;
	for (const auto& l : links_)
		if (l->carryDose.layout) return false;
	return true;
}

bool SimulationGroup::Run(std::string& error)
{
	while (!Finished()) {
		if (stop_) return true;
		if (!StepMacro(error)) return false;
	}
	return true;
}

bool SimulationGroup::SealRecordings(std::string& error)
{
	for (auto& m : members_) if (m->recorder && !m->recorder->Seal(error)) return Fail(error, "member " + m->name + ": " + error);
	return true;
}

// ------------------------------------------------------------------ checkpointing and streaming restore

bool SimulationGroup::CarryDoseValue(V& value, std::string& error) const
{
	V::Values entries;
	for (const auto& l : links_)
		if (l->carryDose.layout) {
			Bytes packed;
			packed.reserve(l->carryDose.values.size() * 8);
			for (double x : l->carryDose.values) {
				if (!std::isfinite(x)) return Fail(error, "nonfinite checkpoint dose");
				std::uint64_t w;
				std::memcpy(&w, &x, 8);
				for (unsigned b = 0; b < 8; ++b)
					packed.push_back(static_cast<std::uint8_t>(w >> (8 * b)));
			}
			entries.push_back(V::ArrayValue(
			    {V::String(l->identity), V::BytesValue(*l->carryDose.layout), V::BytesValue(packed)}));
		}
	value = V::ArrayValue(entries);
	return true;
}

bool SimulationGroup::RestoreCarryDose(const V* value, std::string& error)
{
	if (!value) {
		for (auto& l : links_)
			l->carryDose = {};
		return true;
	}
	if (value->GetType() != V::Array || value->GetArray().empty()) return Fail(error, "invalid group dose list");
	std::vector<GridDose> pending(links_.size());
	std::set<std::size_t> seen;
	for (const auto& entry : value->GetArray()) {
		if (entry.GetType() != V::Array || entry.GetArray().size() != 3)
			return Fail(error, "invalid group dose entry");
		const auto& a = entry.GetArray();
		if (a[0].GetType() != V::Text || a[1].GetType() != V::ByteString || a[2].GetType() != V::ByteString)
			return Fail(error, "invalid group dose types");
		std::size_t index = links_.size();
		for (std::size_t i = 0; i < links_.size(); ++i)
			if (links_[i]->identity == a[0].GetText()) index = i;
		if (index == links_.size() || !links_[index]->hasConservedDose || !seen.insert(index).second)
			return Fail(error, "unknown or duplicate dose connection");
		auto& d = pending[index];
		d.layout = std::make_shared<const Bytes>(a[1].GetBytes());
		std::vector<double> numeric;
		std::vector<int> groups;
		const auto& port = links_[index]->accept;
		if (!ValidateDoseSchema(port, *d.layout, error) ||
		    !PayloadVector(port.codec, *d.layout, {}, numeric, groups, error))
			return false;
		const auto& bits = a[2].GetBytes();
		if (numeric.size() > SimulationGridCodecBudget() / 8 || bits.size() != numeric.size() * 8)
			return Fail(error, "invalid dose vector size");
		d.values.resize(numeric.size());
		for (std::size_t i = 0; i < d.values.size(); ++i) {
			std::uint64_t w = 0;
			for (unsigned b = 0; b < 8; ++b)
				w |= std::uint64_t(bits[8 * i + b]) << (8 * b);
			std::memcpy(&d.values[i], &w, 8);
			if (!std::isfinite(d.values[i]) || (d.values[i] == 0 && std::signbit(d.values[i])))
				return Fail(error, "invalid binary64 dose");
			if (!links_[index]->accept.channels[static_cast<std::size_t>(groups[i])].conserveIntegralDose &&
			    d.values[i] != 0)
				return Fail(error, "state channel carries an integral dose");
		}
		std::shared_ptr<const Bytes> canonical, other;
		if (!AlignDosePair(port, d.layout, d.layout, canonical, other, error) || *canonical != *d.layout)
			return Fail(error, "dose checkpoint layout is not canonical");
		if (!PruneDose(port, d, error) || !d.layout) return Fail(error, "empty dose entry must use v1");
	}
	for (std::size_t i = 0; i < links_.size(); ++i)
		links_[i]->carryDose = std::move(pending[i]);
	return true;
}

// Serializes all live members, active offers, and statics into one CBOR blob.
bool SimulationGroup::Checkpoint(Bytes& state, std::string& error)
{
	if (!started_) return Fail(error, "nothing to checkpoint");
	V::Values ms, offers, statics;
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		Bytes s;
		if (!m.solver->Checkpoint(s, error)) return Fail(error, "member " + m.name + ": " + error);
		ms.push_back(V::ArrayValue({V::String(m.name), V::BytesValue(s)}));
	}
	for (const auto& m : members_) {
		for (const auto& p : m->offers)
			for (const auto& e : p.second)
				offers.push_back(V::ArrayValue({V::String(m->name), V::String(p.first), V::Float(e.first), V::BytesValue(*e.second)}));
		for (const auto& s : m->statics) statics.push_back(V::ArrayValue({V::String(m->name), V::BytesValue(*s.second)}));
	}
	V dose;
	if (!CarryDoseValue(dose, error)) return false;
	const bool carries = !dose.GetArray().empty();
	V::Members fields{{"format", V::String(carries ? StateFormatV2 : StateFormat)},
	                  {"identity", V::String(identity_)},
	                  {"time", V::Float(time_)},
	                  {"steps", V::Unsigned(steps_)},
	                  {"members", V::ArrayValue(ms)},
	                  {"offers", V::ArrayValue(offers)},
	                  {"statics", V::ArrayValue(statics)}};
	if (carries) fields.push_back({"carry_dose", dose});
	return RISECBOR64::Encode(V::MapValue(fields), state, &error);
}

bool SimulationGroup::Restore(const Bytes& state, std::string& error)
{
	if (!configured_ || started_) return Fail(error, "restore once, after Configure, instead of Start");
	V v;
	if (!CanDecodeCanonicalRecord(state, std::size_t(4) << 30) || !RISECBOR64::DecodeCanonical(state, v, &error) || v.GetType() != V::Map)
		return Fail(error, "invalid group state");
	const V *format = v.Find("format"), *identity = v.Find("identity"), *time = v.Find("time"), *steps = v.Find("steps"),
		*ms = v.Find("members"), *offers = v.Find("offers"), *statics = v.Find("statics");
	if (!format || format->GetType() != V::Text ||
	    (format->GetText() != StateFormat && format->GetText() != StateFormatV2) || !identity ||
	    identity->GetType() != V::Text || !time || time->GetType() != V::Float64 || !steps ||
	    steps->GetType() != V::UnsignedInteger || !ms || ms->GetType() != V::Array || !offers ||
	    offers->GetType() != V::Array || !statics || statics->GetType() != V::Array)
		return Fail(error, "invalid group state fields");
	if (identity->GetText() != identity_) return Fail(error, "the group state belongs to another group configuration");
	const V* carry = v.Find("carry_dose");
	if ((format->GetText() == StateFormatV2) != (carry != nullptr))
		return Fail(error, "group state version disagrees with carry dose");
	if (!RestoreCarryDose(carry, error)) return false;
	auto member = [&](const std::string& name) -> Member* {
		for (auto& m : members_) if (m->name == name) return m.get();
		return nullptr;
	};
	for (const V& e : ms->GetArray()) {
		if (e.GetType() != V::Array || e.GetArray().size() != 2 || e.GetArray()[0].GetType() != V::Text ||
			e.GetArray()[1].GetType() != V::ByteString) return Fail(error, "invalid group member state");
		Member* m = member(e.GetArray()[0].GetText());
		if (!m || m->cached) return Fail(error, "group state names an unknown member");
		if (!m->solver->Restore(e.GetArray()[1].GetBytes(), error)) return Fail(error, "member " + m->name + ": " + error);
	}
	for (const V& e : offers->GetArray()) {
		const auto& a = e.GetArray();
		if (e.GetType() != V::Array || a.size() != 4 || a[0].GetType() != V::Text || a[1].GetType() != V::Text ||
			a[2].GetType() != V::Float64 || a[3].GetType() != V::ByteString) return Fail(error, "invalid group offer");
		Member* m = member(a[0].GetText());
		if (!m) return Fail(error, "group state names an unknown member");
		m->offers[a[1].GetText()].emplace_back(a[2].GetFloat(), std::make_shared<const Bytes>(a[3].GetBytes()));
	}
	for (const V& e : statics->GetArray()) {
		const auto& a = e.GetArray();
		if (e.GetType() != V::Array || a.size() != 2 || a[0].GetType() != V::Text || a[1].GetType() != V::ByteString)
			return Fail(error, "invalid group static");
		Member* m = member(a[0].GetText());
		if (!m) return Fail(error, "group state names an unknown member");
		auto bytes = std::make_shared<const Bytes>(a[1].GetBytes());
		m->statics[RISECBOR64::SHA256Hex(*bytes)] = bytes;
	}
	time_ = time->GetFloat();
	steps_ = steps->GetIntegerArgument();
	if (!WriteGroupManifests(error)) return false;
	started_ = true;
	return true;
}

namespace {
constexpr const char* StreamFormat = "rise.simulation.group.stream.v1";
constexpr const char* StreamFormatV2 = "rise.simulation.group.stream.v2";

class CountingSink final : public ICheckpointSink {
public:
	bool Write(const std::uint8_t*, std::size_t size, std::string&) override { length += size; return true; }
	std::uint64_t length = 0;
};

class CountedSink final : public ICheckpointSink {
public:
	CountedSink(ICheckpointSink& inner) : inner_(inner) {}
	bool Write(const std::uint8_t* data, std::size_t size, std::string& error) override
	{
		length += size;
		return inner_.Write(data, size, error);
	}
	std::uint64_t length = 0;
private:
	ICheckpointSink& inner_;
};

class LimitedSource final : public ICheckpointSource {
public:
	LimitedSource(ICheckpointSource& inner, std::uint64_t length) : inner_(inner), left_(length) {}
	bool Read(std::uint8_t* data, std::size_t size, std::string& error) override
	{
		if (size > left_) { error = "member read past its checkpoint stream"; return false; }
		if (!inner_.Read(data, size, error)) return false;
		left_ -= size;
		return true;
	}
	std::uint64_t Remaining() const override { return left_; }
private:
	ICheckpointSource& inner_;
	std::uint64_t left_;
};
}

// Two-pass streamed checkpoint: pass 1 measures each member's byte length to
// write a length-indexed CBOR header, pass 2 streams member states directly.
bool SimulationGroup::CheckpointTo(ICheckpointSink& sink, std::string& error)
{
	if (!started_) return Fail(error, "nothing to checkpoint");
	V::Values ms, offers, statics;
	std::vector<std::uint64_t> lengths;
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		CountingSink count;
		if (!m.solver->CheckpointTo(count, error)) return Fail(error, "member " + m.name + ": " + error);
		lengths.push_back(count.length);
		ms.push_back(V::ArrayValue({V::String(m.name), V::Unsigned(count.length)}));
	}
	for (const auto& m : members_) {
		for (const auto& p : m->offers)
			for (const auto& e : p.second)
				offers.push_back(V::ArrayValue({V::String(m->name), V::String(p.first), V::Float(e.first), V::BytesValue(*e.second)}));
		for (const auto& s : m->statics) statics.push_back(V::ArrayValue({V::String(m->name), V::BytesValue(*s.second)}));
	}
	Bytes index;
	V dose;
	if (!CarryDoseValue(dose, error)) return false;
	const bool carries = !dose.GetArray().empty();
	V::Members fields{{"format", V::String(carries ? StreamFormatV2 : StreamFormat)},
	                  {"identity", V::String(identity_)},
	                  {"time", V::Float(time_)},
	                  {"steps", V::Unsigned(steps_)},
	                  {"members", V::ArrayValue(ms)},
	                  {"offers", V::ArrayValue(offers)},
	                  {"statics", V::ArrayValue(statics)}};
	if (carries) fields.push_back({"carry_dose", dose});
	if (!RISECBOR64::Encode(V::MapValue(fields), index, &error)) return false;
	std::uint8_t size[8];
	for (unsigned k = 0; k < 8; ++k) size[k] = static_cast<std::uint8_t>(std::uint64_t(index.size()) >> (8*k));
	if (!sink.Write(size, 8, error) || !sink.Write(index.data(), index.size(), error)) return false;
	std::size_t at = 0;
	for (std::size_t i : order_) {
		Member& m = *members_[i];
		CountedSink counted(sink);
		if (!m.solver->CheckpointTo(counted, error)) return Fail(error, "member " + m.name + ": " + error);
		if (counted.length != lengths[at++]) return Fail(error, "member " + m.name + ": its checkpoint stream changed length between passes");
	}
	return true;
}

bool SimulationGroup::RestoreFrom(ICheckpointSource& source, std::string& error)
{
	if (!configured_ || started_) return Fail(error, "restore once, after Configure, instead of Start");
	std::uint8_t size[8];
	if (!source.Read(size, 8, error)) return Fail(error, "invalid group stream");
	std::uint64_t n = 0;
	for (unsigned k = 0; k < 8; ++k) n |= std::uint64_t(size[k]) << (8*k);
	if (n > source.Remaining() || n > (std::uint64_t(1) << 32)) return Fail(error, "invalid group stream index");
	Bytes index(static_cast<std::size_t>(n));
	if (!source.Read(index.data(), index.size(), error)) return false;
	V v;
	if (!CanDecodeCanonicalRecord(index, std::size_t(4) << 30) || !RISECBOR64::DecodeCanonical(index, v, &error) || v.GetType() != V::Map)
		return Fail(error, "invalid group stream index");
	const V *format = v.Find("format"), *identity = v.Find("identity"), *time = v.Find("time"), *steps = v.Find("steps"),
		*ms = v.Find("members"), *offers = v.Find("offers"), *statics = v.Find("statics");
	if (!format || format->GetType() != V::Text ||
	    (format->GetText() != StreamFormat && format->GetText() != StreamFormatV2) || !identity ||
	    identity->GetType() != V::Text || !time || time->GetType() != V::Float64 || !steps ||
	    steps->GetType() != V::UnsignedInteger || !ms || ms->GetType() != V::Array || !offers ||
	    offers->GetType() != V::Array || !statics || statics->GetType() != V::Array)
		return Fail(error, "invalid group stream fields");
	if (identity->GetText() != identity_) return Fail(error, "the group state belongs to another group configuration");
	const V* carry = v.Find("carry_dose");
	if ((format->GetText() == StreamFormatV2) != (carry != nullptr))
		return Fail(error, "group state version disagrees with carry dose");
	if (!RestoreCarryDose(carry, error)) return false;
	auto member = [&](const std::string& name) -> Member* {
		for (auto& m : members_) if (m->name == name) return m.get();
		return nullptr;
	};
	for (const V& e : ms->GetArray()) {
		if (e.GetType() != V::Array || e.GetArray().size() != 2 || e.GetArray()[0].GetType() != V::Text ||
			e.GetArray()[1].GetType() != V::UnsignedInteger) return Fail(error, "invalid group member entry");
		Member* m = member(e.GetArray()[0].GetText());
		if (!m || m->cached) return Fail(error, "group state names an unknown member");
		LimitedSource limited(source, e.GetArray()[1].GetIntegerArgument());
		if (limited.Remaining() > source.Remaining()) return Fail(error, "group stream is truncated");
		if (!m->solver->RestoreFrom(limited, error)) return Fail(error, "member " + m->name + ": " + error);
		if (limited.Remaining() != 0) return Fail(error, "member " + m->name + ": did not consume its checkpoint stream");
	}
	for (const V& e : offers->GetArray()) {
		const auto& a = e.GetArray();
		if (e.GetType() != V::Array || a.size() != 4 || a[0].GetType() != V::Text || a[1].GetType() != V::Text ||
			a[2].GetType() != V::Float64 || a[3].GetType() != V::ByteString) return Fail(error, "invalid group offer");
		Member* m = member(a[0].GetText());
		if (!m) return Fail(error, "group state names an unknown member");
		m->offers[a[1].GetText()].emplace_back(a[2].GetFloat(), std::make_shared<const Bytes>(a[3].GetBytes()));
	}
	for (const V& e : statics->GetArray()) {
		const auto& a = e.GetArray();
		if (e.GetType() != V::Array || a.size() != 2 || a[0].GetType() != V::Text || a[1].GetType() != V::ByteString)
			return Fail(error, "invalid group static");
		Member* m = member(a[0].GetText());
		if (!m) return Fail(error, "group state names an unknown member");
		auto bytes = std::make_shared<const Bytes>(a[1].GetBytes());
		m->statics[RISECBOR64::SHA256Hex(*bytes)] = bytes;
	}
	if (source.Remaining() != 0) return Fail(error, "trailing bytes after the group stream");
	time_ = time->GetFloat();
	steps_ = steps->GetIntegerArgument();
	if (!WriteGroupManifests(error)) return false;
	started_ = true;
	return true;
}

std::shared_ptr<const IReadOnlyCacheSnapshot> SimulationGroup::Snapshot(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member) return m->cached ? m->snapshot : m->publisher.Current();
	return nullptr;
}

const SolverDescription* SimulationGroup::Description(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member && !m->cached) return &m->description;
	return nullptr;
}

std::vector<std::string> SimulationGroup::Members() const
{
	std::vector<std::string> names;
	for (const auto& m : members_) names.push_back(m->name);
	return names;
}

bool SimulationGroup::IsCached(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member) return m->cached;
	return false;
}

std::string SimulationGroup::MemberFidelity(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member) return m->cached ? m->snapshot->Description().fidelity : m->description.cache.fidelity;
	return std::string();
}

std::string SimulationGroup::MemberDetail(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member) return m->detail;
	return std::string();
}

std::string SimulationGroup::CouplingLimit(const std::string& member) const
{
	for (const auto& m : members_) if (m->name == member) return m->couplingLimit;
	return std::string();
}

std::shared_ptr<const Bytes> SimulationGroup::ServedValue(std::size_t connection) const
{
	return connection < links_.size() ? links_[connection]->accepted : nullptr;
}

std::size_t SimulationGroup::ConnectionCount() const { return links_.size(); }

} }
