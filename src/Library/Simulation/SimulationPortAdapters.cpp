//////////////////////////////////////////////////////////////////////
//
//  SimulationPortAdapters.cpp - Built-in coupling port adapters and registry
//
//  Provides unit_scale, field_relabel, rigid_surface, aerodynamic_drag,
//  gas_sample and contact_reaction adapters, canonical CBOR parameter validation, trilinear
//  sparse grid sampling, gas_sample's time reconstruction and synthetic sub-grid turbulence,
//  and the adapter factory registry.
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

// Simulation M6: see SimulationPortAdapters.h.
#include "pch.h"
#include "SimulationPortAdapters.h"
#include "SimulationField.h"
#include "SimulationGrid.h"
#include "SimulationMesh.h"
#include "SimulationTransform.h"
#include "Rigid/RigidSolver.h"
#include "Fire/FireRunHostMemory.h"
#include <limits>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace RISE { namespace Simulation {

std::size_t SimulationGridCodecBudget()
{
 const std::uint64_t physical=FireRunHostMemory::PhysicalBytes();
 const std::uint64_t ceiling=physical ? std::min(physical/2,UINT64_C(32)<<30) : (UINT64_C(2)<<30);
 return static_cast<std::size_t>(std::min(ceiling,static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())));
}

namespace {
using V = RISECBOR64::Value;

bool Fail(std::string& error, const std::string& message) { error = message; return false; }

double FromF32(std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }
std::uint32_t F32(double x) { const float f = static_cast<float>(x); std::uint32_t b; std::memcpy(&b, &f, 4); return b; }

bool Number(const V& v, double& x)
{
	if (v.GetType() == V::Float64) x = v.GetFloat();
	else if (v.GetType() == V::UnsignedInteger) x = static_cast<double>(v.GetIntegerArgument());
	else if (v.GetType() == V::NegativeInteger) x = -1.0 - static_cast<double>(v.GetIntegerArgument());
	else return false;
	return std::isfinite(x);
}

struct FactoryRegistry {
	std::mutex mutex;
	std::vector<std::pair<std::string,PortAdapterFactory>> factories;
};
FactoryRegistry& Factories()
{
	static FactoryRegistry registry;
	return registry;
}

// Strict parameter map reader for adapters: unknown keys are refused, every
// key read is written back canonically (the identity's parameters).
class Params {
public:
	Params(const V& map, const char* where, std::string& error) : map_(map), where_(where), error_(error) {
		if (map.GetType() != V::Map) Bad("parameters must be a map");
	}
	double Real(const char* key, double fallback) {
		double x = fallback;
		if (const V* v = Use(key)) if (!Number(*v, x)) Bad(std::string(key) + " must be a finite number");
		out.emplace_back(key, V::Float(x));
		return x;
	}
	std::string Text(const char* key, const std::string& fallback) {
		std::string s = fallback;
		if (const V* v = Use(key)) {
			if (v->GetType() == V::Text) s = v->GetText();
			else Bad(std::string(key) + " must be text");
		}
		out.emplace_back(key, V::String(s));
		return s;
	}
	const V* Raw(const char* key) { return Use(key); }
	bool Finish() {
		if (!ok_) return false;
		if (map_.GetType() == V::Map)
			for (const auto& m : map_.GetMap())
				if (std::find(used_.begin(), used_.end(), m.first) == used_.end()) return Bad("unknown parameter " + m.first);
		return true;
	}
	bool Bad(const std::string& message) {
		if (ok_) error_ = std::string(where_) + ": " + message;
		ok_ = false;
		return false;
	}
	V Effective() const { return V::MapValue(out); }
	V::Members out;
private:
	const V* Use(const char* key) {
		used_.push_back(key);
		return ok_ && map_.GetType() == V::Map ? map_.Find(key) : nullptr;
	}
	const V& map_;
	const char* where_;
	std::string& error_;
	std::vector<std::string> used_;
	bool ok_ = true;
};

// ------------------------------------------------------------------ units

struct UnitRow { const char* quantity; const char* unit; double scale; }; // value in the quantity's base unit
const UnitRow Units[] = {
	{"length", "m", 1}, {"length", "cm", 1e-2}, {"length", "mm", 1e-3}, {"length", "km", 1e3},
	{"length", "in", 0.0254}, {"length", "ft", 0.3048},
	{"velocity", "m/s", 1}, {"velocity", "cm/s", 1e-2}, {"velocity", "mm/s", 1e-3}, {"velocity", "km/h", 1/3.6},
	{"mass", "kg", 1}, {"mass", "g", 1e-3},
	{"density", "kg/m^3", 1}, {"density", "kg/m3", 1}, {"density", "g/m^3", 1e-3}, {"density", "g/m3", 1e-3},
	{"density", "g/cm^3", 1e3}, {"density", "g/cm3", 1e3},
	{"force", "N", 1}, {"force", "kN", 1e3}, {"force", "mN", 1e-3},
	{"torque", "N m", 1}, {"torque", "N mm", 1e-3},
	{"pressure", "Pa", 1}, {"pressure", "kPa", 1e3}, {"pressure", "MPa", 1e6}, {"pressure", "bar", 1e5},
	{"temperature", "K", 1},
	{"angular velocity", "rad/s", 1},
	{"dimensionless", "1", 1},
 {"molar_mass", "kg/kmol", 1}, {"molar_mass", "g/mol", 1},
 {"specific_heat", "J/(kg*K)", 1}, {"specific_heat", "kJ/(kg*K)", 1000},
 {"conductivity", "W/(m*K)", 1}, {"viscosity", "Pa*s", 1},
 {"volumetric_mass_rate", "kg/(m3*s)", 1}, {"volumetric_mass_rate", "g/(m3*s)", 0.001},
 {"areal_mass_rate", "kg/(m2*s)", 1}, {"areal_mass_rate", "g/(m2*s)", 0.001},
 {"mass_rate", "kg/s", 1}, {"mass_rate", "g/s", 0.001},
 {"power_density", "W/m3", 1}, {"power_density", "kW/m3", 1000},
 {"power_area", "W/m2", 1}, {"power_area", "kW/m2", 1000},
 {"power", "W", 1}, {"power", "kW", 1000},
 {"momentum_rate_density", "kg/(m2*s2)", 1}, {"momentum_rate_density", "N/m3", 1},
 {"inverse_length", "1/m", 1}, {"inverse_length", "1/cm", 100}};
}

// Computes multiplicative scale factor between compatible units of the same physical quantity.
bool UnitFactor(const std::string& from, const std::string& to, double& factor)
{
	if (from == to) { factor = 1; return true; }
	const UnitRow *a = nullptr, *b = nullptr;
	for (const auto& r : Units) { if (from == r.unit) a = &r; if (to == r.unit) b = &r; }
	if (!a || !b || std::string(a->quantity) != b->quantity) return false;
	factor = a->scale/b->scale;
	return true;
}

// SHA-256 identity over CBOR ["rise.simulation.adapter.v1", id, version, effectiveParams].
std::string PortAdapterIdentity(const std::string& id, const std::string& version, const V& parameters)
{
	Bytes encoded;
	if (!RISECBOR64::Encode(V::ArrayValue({V::String("rise.simulation.adapter.v1"), V::String(id), V::String(version), parameters}),
		encoded, nullptr)) return std::string();
	return RISECBOR64::SHA256Hex(encoded);
}

namespace {

// ------------------------------------------------------------------ unit_scale

bool ScaleableCodec(const std::string& c) { return c == "field.v1" || c == "transform.v1" || c == "grid.v1"; }

// Scales field.v1, transform.v1 (position/velocity), or grid.v1 channels between compatible units.
class UnitScaleAdapter final : public IPortAdapter {
public:
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		if (!offer.offers || accept.offers || offer.codec != accept.codec || !ScaleableCodec(offer.codec)) return false;
		if (offer.quantity != accept.quantity || offer.channels.size() != accept.channels.size()) return false;
		if (!offer.domain.empty() && !accept.domain.empty() && offer.domain != accept.domain) return false;
		bool differs = offer.units != accept.units;
		double f = 1;
		if (!UnitFactor(offer.units, accept.units, f)) return false;
		for (std::size_t i = 0; i < offer.channels.size(); ++i) {
			const auto& a = offer.channels[i];
			const auto& b = accept.channels[i];
			if (a.name != b.name || a.quantity != b.quantity || a.components != b.components || !UnitFactor(a.units, b.units, f))
				return false;
			differs = differs || a.units != b.units;
		}
		return differs;
	}
	bool Convert(const PortDeclaration& offer, const PortDeclaration& accept, const Bytes& offered,
		const StaticPayloadResolver&, std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		auto out = std::make_shared<Bytes>();
		auto target = [&](const std::string& channel, const std::string& units, std::string& to, double& f) {
			for (const auto& c : accept.channels) if (c.name == channel) { to = c.units; return UnitFactor(units, to, f); }
			return false;
		};
		if (offer.codec == "field.v1") {
			FieldFrame f;
			if (!DecodeField(offered, SimulationGridCodecBudget(), f, error)) return false;
			for (auto& c : f.channels) {
				std::string to;
				double k = 1;
				if (!target(c.name, c.units, to, k)) return Fail(error, "unit_scale: no conversion for channel " + c.name + " [" + c.units + "]");
				if (k != 1) for (auto& w : c.values) w = F32(FromF32(w)*k);
				c.units = to;
			}
			if (!EncodeField(f, SimulationGridCodecBudget(), *out, error)) return false;
		} else if (offer.codec == "transform.v1") {
			TransformFrame f;
			if (!DecodeTransforms(offered, SimulationGridCodecBudget(), f, error)) return false;
			double k = 1;
			if (!UnitFactor(f.lengthUnits, accept.units, k)) return Fail(error, "unit_scale: no conversion from " + f.lengthUnits);
			for (auto& b : f.bodies) {
				for (double& x : b.position) x *= k;
				for (double& x : b.velocity) x *= k;
			}
			f.lengthUnits = accept.units;
			if (!EncodeTransforms(f, SimulationGridCodecBudget(), *out, error)) return false;
		} else {
			GridFrame g;
			if (!DecodeGrid(offered, SimulationGridCodecBudget(), g, error)) return false;
			for (auto& c : g.channels) {
				std::string to;
				double k = 1;
				if (!target(c.name, c.units, to, k)) return Fail(error, "unit_scale: no conversion for channel " + c.name + " [" + c.units + "]");
				if (k != 1) {
					for (auto& w : c.background) w = F32(FromF32(w)*k);
					for (auto& b : c.blocks) for (auto& w : b.values) w = F32(FromF32(w)*k);
				}
				c.units = to;
			}
			if (!EncodeGrid(g, SimulationGridCodecBudget(), *out, error)) return false;
		}
		accepted = std::move(out);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(UnitScaleAdapterId, "1", V::MapValue({})); }
	std::string Fidelity() const override { return "predictive"; }
	std::string Scope() const override {
		return "a scalar unit factor per channel from a fixed table; exact up to binary32 rounding of the samples";
	}
};

// ------------------------------------------------------------------ field_relabel

// Renames field.v1 channels via explicit pairs or positional order and re-sorts canonically.
class FieldRelabelAdapter final : public IPortAdapter {
public:
	FieldRelabelAdapter() = default;
	explicit FieldRelabelAdapter(std::vector<std::pair<std::string,std::string>> map, V effective)
		: map_(std::move(map)), effective_(std::move(effective)) {}
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		if (!offer.offers || accept.offers || offer.codec != "field.v1" || accept.codec != "field.v1") return false;
		if (offer.channels.size() != accept.channels.size() || offer.units != accept.units) return false;
		if (!offer.domain.empty() && !accept.domain.empty() && offer.domain != accept.domain) return false;
		bool differs = offer.quantity != accept.quantity;
		for (std::size_t i = 0; i < offer.channels.size(); ++i) {
			const auto& a = offer.channels[i];
			const auto& b = accept.channels[i];
			const std::string target = Target(a.name, offer, accept);
			const PortChannel* t = nullptr;
			for (const auto& c : accept.channels) if (c.name == target) t = &c;
			if (!t || t->units != a.units || t->components != a.components) return false;
			differs = differs || a.name != b.name || a.quantity != b.quantity;
		}
		return differs;
	}
	bool Convert(const PortDeclaration& offer, const PortDeclaration& accept, const Bytes& offered,
		const StaticPayloadResolver&, std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		FieldFrame f;
		if (!DecodeField(offered, SimulationGridCodecBudget(), f, error)) return false;
		if (!accept.domain.empty() && f.domain != accept.domain) return Fail(error, "field_relabel: the payload's domain is not the accepted one");
		for (auto& c : f.channels) {
			c.name = Target(c.name, offer, accept);
			bool known = false;
			for (const auto& a : accept.channels) known = known || (a.name == c.name && a.units == c.units && a.components == c.components);
			if (!known) return Fail(error, "field_relabel: channel " + c.name + " is not accepted");
		}
		std::sort(f.channels.begin(), f.channels.end(), [](const FieldChannel& a, const FieldChannel& b) { return a.name < b.name; });
		auto out = std::make_shared<Bytes>();
		if (!EncodeField(f, SimulationGridCodecBudget(), *out, error)) return false;
		accepted = std::move(out);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(FieldRelabelAdapterId, "1", effective_); }
	std::string Fidelity() const override { return "predictive"; }
	std::string Scope() const override { return "channels renamed on the identical index space; values copied bit for bit"; }
private:
	// Explicit map, else positional (the i-th offered channel becomes the i-th accepted one).
	std::string Target(const std::string& name, const PortDeclaration& offer, const PortDeclaration& accept) const {
		for (const auto& m : map_) if (m.first == name) return m.second;
		if (!map_.empty()) return name;
		for (std::size_t i = 0; i < offer.channels.size() && i < accept.channels.size(); ++i)
			if (offer.channels[i].name == name) return accept.channels[i].name;
		return name;
	}
	std::vector<std::pair<std::string,std::string>> map_;
	V effective_ = V::MapValue({});
};

// ------------------------------------------------------------------ rigid_surface

// Places a rigid body's reference mesh in world meters (x = p + R*p_local, v_pt = v + w x r)
// with area-weighted unit vertex normals for mesh.v1 / mesh.v2 consumers.
class RigidSurfaceAdapter final : public IPortAdapter {
public:
	RigidSurfaceAdapter(std::string body, std::vector<double> vertices, std::vector<std::uint32_t> triangles, V effective)
		: body_(std::move(body)), vertices_(std::move(vertices)), triangles_(std::move(triangles)), effective_(std::move(effective)) {
		topology_ = MeshTopologyDigest(static_cast<std::uint32_t>(vertices_.size()/3), triangles_);
	}
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		return offer.offers && !accept.offers && offer.codec == TransformCodec && (accept.codec == "mesh.v2" || accept.codec == "mesh.v1") &&
			(accept.domain.empty() || accept.domain == topology_);
	}
	bool Convert(const PortDeclaration&, const PortDeclaration& accept, const Bytes& offered, const StaticPayloadResolver&,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		TransformFrame f;
		if (!DecodeTransforms(offered, SimulationGridCodecBudget(), f, error)) return false;
		const TransformBody* b = nullptr;
		for (const auto& x : f.bodies) if (x.name == body_) b = &x;
		if (!b) return Fail(error, "rigid_surface: no body named " + body_ + " in the offered transforms");
		double k = 1;
		if (!UnitFactor(f.lengthUnits, "m", k)) return Fail(error, "rigid_surface: transforms in unknown units " + f.lengthUnits);
		const auto R = QuaternionMatrix(b->orientation);
		const std::size_t n = vertices_.size()/3;
		MeshFrame m;
		m.positionUnits = "m";
		m.velocityUnits = "m/s";
		std::vector<double> world(3*n);
		for (std::size_t i = 0; i < n; ++i) {
			const double* p = &vertices_[3*i];
			double r[3];
			for (int a = 0; a < 3; ++a) r[a] = R[3*a]*p[0] + R[3*a + 1]*p[1] + R[3*a + 2]*p[2];
			const auto& w = b->angularVelocity;
			const double wr[3] = {w[1]*r[2] - w[2]*r[1], w[2]*r[0] - w[0]*r[2], w[0]*r[1] - w[1]*r[0]};
			for (int a = 0; a < 3; ++a) {
				world[3*i + a] = (b->position[a] + r[a])*k;
				m.positions.push_back(F32(world[3*i + a]));
			}
			for (int a = 0; a < 3; ++a) m.velocities.push_back(F32((b->velocity[a] + wr[a])*k));
		}
		// Area-weighted unit vertex normals.
		std::vector<double> nrm(3*n, 0.0);
		for (std::size_t t = 0; t + 2 < triangles_.size(); t += 3) {
			const double* a = &world[3*triangles_[t]];
			const double* c1 = &world[3*triangles_[t + 1]];
			const double* c2 = &world[3*triangles_[t + 2]];
			const double e1[3] = {c1[0] - a[0], c1[1] - a[1], c1[2] - a[2]}, e2[3] = {c2[0] - a[0], c2[1] - a[1], c2[2] - a[2]};
			const double cr[3] = {e1[1]*e2[2] - e1[2]*e2[1], e1[2]*e2[0] - e1[0]*e2[2], e1[0]*e2[1] - e1[1]*e2[0]};
			for (int v = 0; v < 3; ++v) for (int a = 0; a < 3; ++a) nrm[3*triangles_[t + v] + a] += cr[a];
		}
		for (std::size_t i = 0; i < n; ++i) {
			const double l = std::sqrt(nrm[3*i]*nrm[3*i] + nrm[3*i + 1]*nrm[3*i + 1] + nrm[3*i + 2]*nrm[3*i + 2]);
			for (int a = 0; a < 3; ++a) m.normals.push_back(F32(l > 0 ? nrm[3*i + a]/l : 0.0));
		}
		m.indices = triangles_;
		auto out = std::make_shared<Bytes>();
		if (accept.codec == "mesh.v1") {
			if (!EncodeMesh(m, SimulationGridCodecBudget(), *out, error)) return false;
		} else {
			Bytes fixed;
			std::string digest;
			if (!EncodeMeshV2(m, MeshStaticLayout(), SimulationGridCodecBudget(), *out, fixed, digest, error)) return false;
		}
		accepted = std::move(out);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(RigidSurfaceAdapterId, "1", effective_); }
	std::string Fidelity() const override { return "predictive"; }
	std::string Scope() const override {
		return "the body's surface placed rigidly by its transform, with rigid-motion vertex velocities; exact up to "
			"binary32 rounding of the positions";
	}
private:
	std::string body_;
	std::vector<double> vertices_;
	std::vector<std::uint32_t> triangles_;
	V effective_;
	std::string topology_;
};

// ------------------------------------------------------------------ grid sampling

// Trilinear sampling of one grid channel at world points (sample centres at
// integer indices; outside every block: the background).
class GridSampler {
public:
	bool Bind(const GridChannel& c, std::string& error) {
		c_ = &c;
		const auto& m = c.indexToWorld;
		const double a[9] = {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]};
		const double det = a[0]*(a[4]*a[8] - a[5]*a[7]) - a[1]*(a[3]*a[8] - a[5]*a[6]) + a[2]*(a[3]*a[7] - a[4]*a[6]);
		if (!(std::fabs(det) > 0)) return Fail(error, "grid index transform is singular");
		inv_[0] = (a[4]*a[8] - a[5]*a[7])/det; inv_[1] = (a[2]*a[7] - a[1]*a[8])/det; inv_[2] = (a[1]*a[5] - a[2]*a[4])/det;
		inv_[3] = (a[5]*a[6] - a[3]*a[8])/det; inv_[4] = (a[0]*a[8] - a[2]*a[6])/det; inv_[5] = (a[2]*a[3] - a[0]*a[5])/det;
		inv_[6] = (a[3]*a[7] - a[4]*a[6])/det; inv_[7] = (a[1]*a[6] - a[0]*a[7])/det; inv_[8] = (a[0]*a[4] - a[1]*a[3])/det;
		t_[0] = m[3]; t_[1] = m[7]; t_[2] = m[11];
		// A block index when the blocks tile a regular lattice (the usual case); else a linear scan.
		tiled_ = !c.blocks.empty();
		if (tiled_) tile_ = c.blocks.front().dimensions;
		for (std::size_t i = 0; tiled_ && i < c.blocks.size(); ++i) {
			const auto& b = c.blocks[i];
			if (b.dimensions != tile_) { tiled_ = false; break; }
			for (int k = 0; k < 3; ++k) if (Mod(b.origin[k], tile_[k]) != 0) tiled_ = false;
			index_[Key(b.origin[0]/static_cast<std::int64_t>(tile_[0]), b.origin[1]/static_cast<std::int64_t>(tile_[1]),
				b.origin[2]/static_cast<std::int64_t>(tile_[2]))] = i;
		}
		return true;
	}
	void Sample(const double x[3], double* out) const { SampleCovered(x, out); }
	// Sample, and whether every sample the stencil weighs lies in a block (m3a.11: holds data).
	bool SampleCovered(const double x[3], double* out) const {
		const unsigned n = c_->components;
		std::int64_t i0[3];
		double f[3];
		Locate(x, i0, f);
		for (unsigned k = 0; k < n; ++k) out[k] = 0;
		double v[16];
		bool covered = true;
		for (int corner = 0; corner < 8; ++corner) {
			const int dx = corner & 1, dy = (corner >> 1) & 1, dz = (corner >> 2) & 1;
			const double w = (dx ? f[0] : 1 - f[0])*(dy ? f[1] : 1 - f[1])*(dz ? f[2] : 1 - f[2]);
			if (w == 0) continue;
			covered = Value(i0[0] + dx, i0[1] + dy, i0[2] + dz, v) && covered;
			for (unsigned k = 0; k < n; ++k) out[k] += w*v[k];
		}
		return covered;
	}
	// m3a.11: whether every sample the trilinear stencil at x weighs lies in a block (holds data).
	bool Covered(const double x[3]) const {
		std::int64_t i0[3];
		double f[3];
		Locate(x, i0, f);
		for (int corner = 0; corner < 8; ++corner) {
			const int dx = corner & 1, dy = (corner >> 1) & 1, dz = (corner >> 2) & 1;
			const double w = (dx ? f[0] : 1 - f[0])*(dy ? f[1] : 1 - f[1])*(dz ? f[2] : 1 - f[2]);
			if (w != 0 && !Find(i0[0] + dx, i0[1] + dy, i0[2] + dz)) return false;
		}
		return true;
	}
	// m3a.11: the value a sample outside every block takes instead of the channel's background
	// (components as the channel's; gas_sample: a temperature or density grid's "no data" background
	// must not blend into the gas as a cold or empty sample).
	void Fill(const double* value) {
		fill_.assign(value, value + c_->components);
	}
	// The grid's sample spacing (the cube root of the index cell's volume), metres of the world frame.
	double Spacing() const {
		const auto& m = c_->indexToWorld;
		const double det = m[0]*(m[5]*m[10] - m[6]*m[9]) - m[1]*(m[4]*m[10] - m[6]*m[8]) + m[2]*(m[4]*m[9] - m[5]*m[8]);
		return std::cbrt(std::fabs(det));
	}
private:
	void Locate(const double x[3], std::int64_t i0[3], double f[3]) const {
		double p[3];
		for (int r = 0; r < 3; ++r) {
			const double d[3] = {x[0] - t_[0], x[1] - t_[1], x[2] - t_[2]};
			p[r] = inv_[3*r]*d[0] + inv_[3*r + 1]*d[1] + inv_[3*r + 2]*d[2];
		}
		for (int r = 0; r < 3; ++r) { const double fl = std::floor(p[r]); i0[r] = static_cast<std::int64_t>(fl); f[r] = p[r] - fl; }
	}
	const GridBlock* Find(std::int64_t i, std::int64_t j, std::int64_t k) const {
		if (tiled_) {
			const auto it = index_.find(Key(FloorDiv(i, tile_[0]), FloorDiv(j, tile_[1]), FloorDiv(k, tile_[2])));
			return it != index_.end() ? &c_->blocks[it->second] : nullptr;
		}
		for (const auto& b : c_->blocks)
			if (i >= b.origin[0] && j >= b.origin[1] && k >= b.origin[2] && i < b.origin[0] + b.dimensions[0] &&
				j < b.origin[1] + b.dimensions[1] && k < b.origin[2] + b.dimensions[2]) return &b;
		return nullptr;
	}
	static std::int64_t Mod(std::int64_t a, std::uint32_t b) { const std::int64_t m = a % static_cast<std::int64_t>(b); return m < 0 ? m + b : m; }
	static std::int64_t FloorDiv(std::int64_t a, std::uint32_t b) { return (a - Mod(a, b))/static_cast<std::int64_t>(b); }
	static std::uint64_t Key(std::int64_t a, std::int64_t b, std::int64_t c) {
		return (static_cast<std::uint64_t>(a + (1 << 20)) << 42) ^ (static_cast<std::uint64_t>(b + (1 << 20)) << 21) ^
			static_cast<std::uint64_t>(c + (1 << 20));
	}
	// The sample's value; false when it lies outside every block (the fill or the background then).
	bool Value(std::int64_t i, std::int64_t j, std::int64_t k, double* v) const {
		const unsigned n = c_->components;
		const GridBlock* hit = Find(i, j, k);
		if (!hit) {
			if (!fill_.empty()) { for (unsigned q = 0; q < n; ++q) v[q] = fill_[q]; return false; }
			for (unsigned q = 0; q < n; ++q) v[q] = FromF32(c_->background[q < 3 ? q : 0]);
			return false;
		}
		if (hit->constant) { for (unsigned q = 0; q < n; ++q) v[q] = FromF32(hit->values[q]); return true; }
		const std::size_t cell = static_cast<std::size_t>((i - hit->origin[0]) + hit->dimensions[0]*((j - hit->origin[1]) +
			static_cast<std::int64_t>(hit->dimensions[1])*(k - hit->origin[2])));
		for (unsigned q = 0; q < n; ++q) v[q] = FromF32(hit->values[n*cell + q]);
		return true;
	}
	const GridChannel* c_ = nullptr;
	double inv_[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, t_[3] = {0, 0, 0};
	bool tiled_ = false;
	std::array<std::uint32_t,3> tile_{};
	std::map<std::uint64_t, std::size_t> index_;
	std::vector<double> fill_;
};

// ------------------------------------------------------------------ aerodynamic_drag

struct DragSettings {
	double normal = 1.2, tangential = 0.02, density = 1.2, pressure = 101325, molarMass = 0.028964, scale = 1;
	std::string velocity = "velocity", densityChannel, temperature;
};

// Unvalidated preview drag model: computes per-vertex quadratic traction
// 0.5*rho*scale*(Cn*|un|*un*n + Ct*|ut|*ut) from fluid grid velocity + auxiliary surface mesh.
class AerodynamicDragAdapter final : public IPortAdapter {
public:
	AerodynamicDragAdapter(DragSettings s, V effective) : s_(std::move(s)), effective_(std::move(effective)) {}
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		return offer.offers && !accept.offers && offer.codec == "grid.v1" && accept.codec == "field.v1";
	}
	bool Convert(const PortDeclaration& offer, const PortDeclaration& accept, const Bytes& offered, const StaticPayloadResolver& resolve,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		return ConvertWithAuxiliary(offer, accept, offered, {}, resolve, accepted, error);
	}
	bool ConvertWithAuxiliary(const PortDeclaration&, const PortDeclaration& accept, const Bytes& offered,
		const std::vector<std::shared_ptr<const Bytes>>& auxiliary, const StaticPayloadResolver& resolve,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		if (auxiliary.empty() || !auxiliary[0])
			return Fail(error, "aerodynamic_drag needs the loaded surface (its surface_state) as the connection's auxiliary port");
		MeshFrame mesh;
		if (!DecodeMesh(*auxiliary[0], SimulationGridCodecBudget(), resolve, mesh, error)) return Fail(error, "aerodynamic_drag: surface: " + error);
		if (mesh.velocities.empty() || mesh.normals.empty()) return Fail(error, "aerodynamic_drag: the surface needs velocities and normals");
		GridFrame g;
		if (!DecodeGrid(offered, SimulationGridCodecBudget(), g, error)) return false;
		const GridChannel *vel = nullptr, *rho = nullptr, *temp = nullptr;
		for (const auto& c : g.channels) {
			if (c.name == s_.velocity) vel = &c;
			if (!s_.densityChannel.empty() && c.name == s_.densityChannel) rho = &c;
			if (!s_.temperature.empty() && c.name == s_.temperature) temp = &c;
		}
		if (!vel || vel->components != 3) return Fail(error, "aerodynamic_drag: no 3-component velocity channel " + s_.velocity);
		double kv = 1, kr = 1;
		if (!UnitFactor(vel->units, "m/s", kv)) return Fail(error, "aerodynamic_drag: velocity in unknown units " + vel->units);
		if (!s_.densityChannel.empty() && (!rho || rho->components != 1 || !UnitFactor(rho->units, "kg/m^3", kr)))
			return Fail(error, "aerodynamic_drag: no scalar density channel " + s_.densityChannel + " in kg/m^3 (or a listed unit)");
		if (!s_.temperature.empty() && (!temp || temp->components != 1 || temp->units != "K"))
			return Fail(error, "aerodynamic_drag: no scalar temperature channel " + s_.temperature + " in K");
		GridSampler sv, sr, st;
		if (!sv.Bind(*vel, error) || (rho && !sr.Bind(*rho, error)) || (temp && !st.Bind(*temp, error))) return false;
		double kx = 1;
		if (!UnitFactor(mesh.positionUnits, "m", kx)) return Fail(error, "aerodynamic_drag: surface positions in unknown units");
		const std::size_t n = mesh.positions.size()/3;
		const double R = 8.314462618;
		FieldChannel traction{"traction", "Pa", 3, {}};
		traction.values.reserve(3*n);
		for (std::size_t i = 0; i < n; ++i) {
			double x[3], u[3], vc[3], nm[3];
			for (int a = 0; a < 3; ++a) {
				x[a] = FromF32(mesh.positions[3*i + a])*kx;
				vc[a] = FromF32(mesh.velocities[3*i + a])*kx;
				nm[a] = FromF32(mesh.normals[3*i + a]);
			}
			sv.Sample(x, u);
			double density = s_.density;
			if (rho) { sr.Sample(x, &density); density *= kr; }
			else if (temp) {
				double T = 0;
				st.Sample(x, &T);
				density = T > 1 ? s_.pressure*s_.molarMass/(R*T) : s_.density;
			}
			if (!(density >= 0) || !std::isfinite(density)) density = 0;
			double rel[3];
			for (int a = 0; a < 3; ++a) rel[a] = u[a]*kv - vc[a];
			const double un = rel[0]*nm[0] + rel[1]*nm[1] + rel[2]*nm[2];
			double ut[3];
			for (int a = 0; a < 3; ++a) ut[a] = rel[a] - un*nm[a];
			const double utn = std::sqrt(ut[0]*ut[0] + ut[1]*ut[1] + ut[2]*ut[2]);
			const double q = 0.5*density*s_.scale;
			for (int a = 0; a < 3; ++a) {
				const double t = q*(s_.normal*std::fabs(un)*un*nm[a] + s_.tangential*utn*ut[a]);
				traction.values.push_back(F32(std::isfinite(t) ? t : 0.0));
			}
		}
		FieldFrame out;
		out.domain = MeshTopologyDigest(static_cast<std::uint32_t>(n), mesh.indices);
		if (!accept.domain.empty() && out.domain != accept.domain) return Fail(error, "aerodynamic_drag: the surface is not the accepting sheet");
		out.count = static_cast<std::uint32_t>(n);
		out.channels.push_back(std::move(traction));
		auto bytes = std::make_shared<Bytes>();
		if (!EncodeField(out, SimulationGridCodecBudget(), *bytes, error)) return false;
		accepted = std::move(bytes);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(AerodynamicDragAdapterId, "1", effective_); }
	std::string Fidelity() const override { return "preview"; }
	std::string Scope() const override {
		return "a quadratic drag MODEL (normal and tangential coefficients stated, gas density from a channel, the ideal gas "
			"law or a constant), sampled trilinearly at the surface vertices; unvalidated";
	}
private:
	DragSettings s_;
	V effective_;
};

// ------------------------------------------------------------------ gas_sample

enum class GasTime { Advected, Linear, Hold };

struct GasSettings {
	std::string velocity = "velocity", temperature = "temperature", densityChannel;
	double ambientTemperature = 288.15, pressure = 101325, molarMass = 0.028964;
	GasTime time = GasTime::Advected;   // m3a.11 (adapter version 2): the time reconstruction of a cache
	bool turbulence = true;             // the Smagorinsky estimate and its synthetic sub-grid velocity
	double turbulenceTime = 0.1;        // s, the Lagrangian integral time of the eddies at the grid's cutoff
	std::uint64_t seed = 0;
};

constexpr double GasConstant = 8.314462618;

// One gas frame decoded and bound for sampling (the samplers point into the frame: not copyable).
class GasFrame {
public:
	GasFrame() = default;
	GasFrame(const GasFrame&) = delete;
	GasFrame& operator=(const GasFrame&) = delete;
	bool Bind(const Bytes& bytes, const GasSettings& s, std::string& error) {
		if (!DecodeGrid(bytes, SimulationGridCodecBudget(), g_, error)) return false;
		for (const auto& c : g_.channels) {
			if (c.name == s.velocity) vel_ = &c;
			if (!s.densityChannel.empty() && c.name == s.densityChannel) rho_ = &c;
			if (!s.temperature.empty() && c.name == s.temperature) temp_ = &c;
		}
		if (!vel_ || vel_->components != 3) return Fail(error, "gas_sample: no 3-component velocity channel " + s.velocity);
		if (!UnitFactor(vel_->units, "m/s", kv_)) return Fail(error, "gas_sample: velocity in unknown units " + vel_->units);
		if (!s.densityChannel.empty() && (!rho_ || rho_->components != 1 || !UnitFactor(rho_->units, "kg/m^3", kr_)))
			return Fail(error, "gas_sample: no scalar density channel " + s.densityChannel + " in kg/m^3 (or a listed unit)");
		if (!s.temperature.empty() && (!temp_ || temp_->components != 1 || temp_->units != "K"))
			return Fail(error, "gas_sample: no scalar temperature channel " + s.temperature + " in K (temperature_channel= for none)");
		if (!sv_.Bind(*vel_, error) || (rho_ && !sr_.Bind(*rho_, error)) || (temp_ && !st_.Bind(*temp_, error))) return false;
		// A sample outside every block holds no gas data: it takes the channel's background only when
		// that is a gas state (a temperature above 1 K, a positive density), else the ambient gas, so a
		// missing block never blends into a vertex's gas as a cold (dense) or empty sample.
		if (temp_) {
			const double bg = FromF32(temp_->background[0]);
			const double fill = bg > 1 && std::isfinite(bg) ? bg : s.ambientTemperature;
			st_.Fill(&fill);
		}
		if (rho_) {
			const double bg = FromF32(rho_->background[0]);
			const double fill = bg > 0 && std::isfinite(bg) ? bg : s.pressure*s.molarMass/(GasConstant*s.ambientTemperature)/kr_;
			sr_.Fill(&fill);
		}
		cell_ = sv_.Spacing();
		return true;
	}
	// The velocity (m/s) at x; true when its stencil lies in the data.
	bool Velocity(const double x[3], double u[3]) const {
		const bool covered = sv_.SampleCovered(x, u);
		for (int a = 0; a < 3; ++a) u[a] *= kv_;
		return covered;
	}
	bool Covered(const double x[3]) const { return sv_.Covered(x); }
	double Cell() const { return cell_; }
	// The temperature (K) and density (kg/m^3) at x: m3a.11's sampling exactly (the density by the
	// ideal gas law at the ambient pressure unless a channel gives it).
	void State(const double x[3], const GasSettings& s, double& T, double& d) const {
		T = s.ambientTemperature;
		if (temp_) { st_.Sample(x, &T); if (!(T > 1) || !std::isfinite(T)) T = s.ambientTemperature; }
		d = s.pressure*s.molarMass/(GasConstant*T);
		if (rho_) { sr_.Sample(x, &d); d *= kr_; }
	}
	// The Smagorinsky sub-grid kinetic energy at x from the resolved strain, by central differences one
	// cell apart (one-sided where a neighbour lies outside the data; none where both do).
	double SubgridEnergy(const double x[3]) const {
		if (!(cell_ > 0)) return 0;
		double g[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};   // g[i][j] = d u_i / d x_j
		double u0[3];
		const bool c0 = Velocity(x, u0);
		for (int j = 0; j < 3; ++j) {
			double xp[3] = {x[0], x[1], x[2]}, xm[3] = {x[0], x[1], x[2]};
			xp[j] += cell_; xm[j] -= cell_;
			double up[3], um[3];
			const bool cp = Velocity(xp, up), cm = Velocity(xm, um);
			for (int i = 0; i < 3; ++i) {
				if (cp && cm) g[i][j] = (up[i] - um[i])/(2*cell_);
				else if (cp && c0) g[i][j] = (up[i] - u0[i])/cell_;
				else if (cm && c0) g[i][j] = (u0[i] - um[i])/cell_;
			}
		}
		double ss = 0;
		for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { const double sij = 0.5*(g[i][j] + g[j][i]); ss += sij*sij; }
		const double k = SmagorinskySubgridEnergy(cell_, std::sqrt(2*ss));
		return std::isfinite(k) ? k : 0.0;
	}
private:
	GridFrame g_;
	const GridChannel *vel_ = nullptr, *rho_ = nullptr, *temp_ = nullptr;
	GridSampler sv_, sr_, st_;
	double kv_ = 1, kr_ = 1, cell_ = 0;
};

// The gas at a surface's vertices (cloth.shell's surface_air): the grid's velocity, temperature and
// density (a density channel, or the ideal gas law at the ambient pressure from the temperature), sampled
// trilinearly at the auxiliary surface's positions.  No load model: the cloth's air model turns the gas into
// a load.  Where the grid holds no temperature (its background, at or below 1 K) the ambient temperature.
// m3a.11, adapter version 2 (docs/SIMULATION_SOLVER_CONTRACT.md Appendix C):
//   time_interpolation  advected (default): between the cached frames bracketing the middle of the
//                       accepting member's macro step, frozen-turbulence (Taylor) reconstruction: frame k
//                       sampled at x - a tau, frame k+1 at x + a (D - tau), blended linearly in time (a: the
//                       linear blend of the two frames' velocities at x; exact for a uniformly translating
//                       field, second order otherwise); plain linear at x where a displaced sample leaves the
//                       data.  linear: the two frames at x, blended.  hold: m3a.11's latest frame.  Past the
//                       last frame (and from a live source): the latest frame, held; nothing extrapolated.
//   turbulence          synthetic (default): the Smagorinsky sub-grid kinetic energy (channel `turbulence`,
//                       m^2/s^2) and a synthetic divergence-free sub-grid velocity with that energy, a
//                       Kolmogorov spectrum above the grid's cutoff filtered by the vertex's patch, swept by
//                       the resolved velocity and renewed over each scale's Lagrangian time
//                       (turbulence_time at the cutoff), deterministic from `seed`; added to `velocity` as
//                       its mean over the member's hold.  A synthetic field: preview.  none: no channel.
class GasSampleAdapter final : public IPortAdapter {
public:
	GasSampleAdapter(GasSettings s, V effective) : s_(std::move(s)), effective_(std::move(effective)) {}
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		return offer.offers && !accept.offers && offer.codec == "grid.v1" && accept.codec == "field.v1";
	}
	bool Convert(const PortDeclaration& offer, const PortDeclaration& accept, const Bytes& offered, const StaticPayloadResolver& resolve,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		return ConvertWithAuxiliary(offer, accept, offered, {}, resolve, accepted, error);
	}
	// Without a bracket (a host that does not bracket): the payload alone, at time 0, held over no window.
	bool ConvertWithAuxiliary(const PortDeclaration& offer, const PortDeclaration& accept, const Bytes& offered,
		const std::vector<std::shared_ptr<const Bytes>>& auxiliary, const StaticPayloadResolver& resolve,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		Bracket b;
		b.before = std::shared_ptr<const Bytes>(&offered, [](const Bytes*) {});
		return ConvertBracketed(offer, accept, b, auxiliary, resolve, accepted, error);
	}
	// m3a.11's sample and hold, unchanged, needs no bracket.
	bool WantsBracket() const override { return s_.time != GasTime::Hold || s_.turbulence; }
	bool ConvertBracketed(const PortDeclaration&, const PortDeclaration& accept, const Bracket& bracket,
		const std::vector<std::shared_ptr<const Bytes>>& auxiliary, const StaticPayloadResolver& resolve,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		if (auxiliary.empty() || !auxiliary[0])
			return Fail(error, "gas_sample needs the sampled surface (its surface_state) as the connection's auxiliary port");
		if (!bracket.before) return Fail(error, "gas_sample: nothing to sample");
		MeshFrame mesh;
		if (!DecodeMesh(*auxiliary[0], SimulationGridCodecBudget(), resolve, mesh, error)) return Fail(error, "gas_sample: surface: " + error);
		GasFrame a, b;
		if (!a.Bind(*bracket.before, s_, error)) return false;
		const double span = bracket.afterTime - bracket.beforeTime;
		const bool two = s_.time != GasTime::Hold && bracket.after && span > 0 && std::isfinite(span);
		if (two && !b.Bind(*bracket.after, s_, error)) return false;
		const double tau = two ? std::min(span, std::max(0.0, bracket.time - bracket.beforeTime)) : 0.0;
		const double w = two ? tau/span : 0.0;
		double kx = 1;
		if (!UnitFactor(mesh.positionUnits, "m", kx)) return Fail(error, "gas_sample: surface positions in unknown units");
		const std::size_t n = mesh.positions.size()/3;
		// The synthetic field's modes for this hold window (shared by every vertex), the cutoff from the
		// earlier frame's spacing, the patch from the surface's mean edge length.
		std::unique_ptr<SubgridVelocityField> field;
		if (s_.turbulence && a.Cell() > 0) {
			double edges = 0;
			std::size_t count = 0;
			for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3)
				for (int e = 0; e < 3; ++e) {
					const std::uint32_t i = mesh.indices[t + e], j = mesh.indices[t + (e + 1)%3];
					if (3*std::size_t(i) + 2 >= mesh.positions.size() || 3*std::size_t(j) + 2 >= mesh.positions.size()) continue;
					double l2 = 0;
					for (int c = 0; c < 3; ++c) { const double d = (FromF32(mesh.positions[3*i + c]) - FromF32(mesh.positions[3*j + c]))*kx; l2 += d*d; }
					edges += std::sqrt(l2);
					++count;
				}
			const double spacing = count ? edges/static_cast<double>(count) : 0.0;
			field = std::make_unique<SubgridVelocityField>(3.14159265358979323846/a.Cell(), spacing, s_.turbulenceTime, s_.seed,
				bracket.holdBegin, std::max(bracket.holdBegin, bracket.holdEnd));
		}
		const bool normals = mesh.normals.size() == mesh.positions.size();
		FieldChannel density{"density", "kg/m^3", 1, {}}, temperature{"temperature", "K", 1, {}}, velocity{"velocity", "m/s", 3, {}},
			turbulence{"turbulence", "m^2/s^2", 1, {}};
		density.values.reserve(n); temperature.values.reserve(n); velocity.values.reserve(3*n);
		if (field) turbulence.values.reserve(n);
		for (std::size_t i = 0; i < n; ++i) {
			double x[3], u[3], T = 0, d = 0, k = 0;
			for (int c = 0; c < 3; ++c) x[c] = FromF32(mesh.positions[3*i + c])*kx;
			if (!two) {
				a.Velocity(x, u);
				a.State(x, s_, T, d);
				if (field) k = a.SubgridEnergy(x);
			} else {
				// The departure point in the earlier frame and the arrival point in the later one.
				double xa[3] = {x[0], x[1], x[2]}, xb[3] = {x[0], x[1], x[2]};
				if (s_.time == GasTime::Advected) {
					double ua[3], ub[3];
					a.Velocity(x, ua);
					b.Velocity(x, ub);
					for (int c = 0; c < 3; ++c) {
						const double adv = (1 - w)*ua[c] + w*ub[c];
						xa[c] = x[c] - adv*tau;
						xb[c] = x[c] + adv*(span - tau);
					}
					if (!a.Covered(xa) || !b.Covered(xb)) for (int c = 0; c < 3; ++c) xa[c] = xb[c] = x[c];
				}
				double ua[3], ub[3], Ta, da, Tb, db;
				a.Velocity(xa, ua);
				b.Velocity(xb, ub);
				a.State(xa, s_, Ta, da);
				b.State(xb, s_, Tb, db);
				for (int c = 0; c < 3; ++c) u[c] = (1 - w)*ua[c] + w*ub[c];
				T = (1 - w)*Ta + w*Tb;
				// The ideal gas at the blended temperature, or the blended density channel.
				d = s_.densityChannel.empty() ? s_.pressure*s_.molarMass/(GasConstant*T) : (1 - w)*da + w*db;
				if (field) k = (1 - w)*a.SubgridEnergy(xa) + w*b.SubgridEnergy(xb);
			}
			if (!(d >= 0) || !std::isfinite(d)) d = 0;
			for (int c = 0; c < 3; ++c) if (!std::isfinite(u[c])) u[c] = 0;
			if (field) {
				double nm[3] = {0, 0, 0}, up[3];
				if (normals) for (int c = 0; c < 3; ++c) nm[c] = FromF32(mesh.normals[3*i + c]);
				field->Velocity(x, u, normals ? nm : nullptr, k, up);
				for (int c = 0; c < 3; ++c) u[c] += std::isfinite(up[c]) ? up[c] : 0.0;
				turbulence.values.push_back(F32(k));
			}
			density.values.push_back(F32(d));
			temperature.values.push_back(F32(T));
			for (int c = 0; c < 3; ++c) velocity.values.push_back(F32(u[c]));
		}
		FieldFrame out;
		out.domain = MeshTopologyDigest(static_cast<std::uint32_t>(n), mesh.indices);
		if (!accept.domain.empty() && out.domain != accept.domain) return Fail(error, "gas_sample: the surface is not the accepting sheet");
		out.count = static_cast<std::uint32_t>(n);
		out.channels = {std::move(density), std::move(temperature)};
		if (field) out.channels.push_back(std::move(turbulence));
		out.channels.push_back(std::move(velocity));
		auto bytes = std::make_shared<Bytes>();
		if (!EncodeField(out, SimulationGridCodecBudget(), *bytes, error)) return false;
		accepted = std::move(bytes);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(GasSampleAdapterId, "2", effective_); }
	std::string Fidelity() const override { return s_.turbulence ? "preview" : "predictive"; }
	std::string Scope() const override {
		std::string scope = "the gas's velocity, temperature and density (a channel, or the ideal gas law at the stated pressure and "
			"molar mass) sampled trilinearly at the surface vertices";
		scope += s_.time == GasTime::Advected ? ", between cached frames by frozen-turbulence (advected) time interpolation" :
			s_.time == GasTime::Linear ? ", between cached frames by linear time interpolation" : ", the latest frame held";
		scope += s_.turbulence ? "; plus a SYNTHETIC sub-grid velocity (Smagorinsky energy, Kolmogorov spectrum, random phases): "
			"statistically plausible, not a prediction of the unresolved flow" :
			"; exact up to the interpolation and binary32 rounding";
		return scope + " (no load model: the accepting solver's air model is labelled on its own)";
	}
private:
	GasSettings s_;
	V effective_;
};

// ------------------------------------------------------------------ contact_reaction

// Sums per-collider contact (force, point, torque) onto sorted rigid bodies, shifting
// each collider's torque to the body's first contact point via (p_k - p_body) x F_k.
class ContactReactionAdapter final : public IPortAdapter {
public:
	ContactReactionAdapter(std::vector<std::string> targets, std::vector<std::string> bodies, V effective)
		: targets_(std::move(targets)), bodies_(std::move(bodies)), effective_(std::move(effective)) {
		domain_ = TransformBodyDomain(bodies_);
	}
	bool Handles(const PortDeclaration& offer, const PortDeclaration& accept) const override {
		return offer.offers && !accept.offers && offer.codec == "field.v1" && accept.codec == "field.v1" &&
			(accept.domain.empty() || accept.domain == domain_);
	}
	bool Convert(const PortDeclaration&, const PortDeclaration&, const Bytes& offered, const StaticPayloadResolver&,
		std::shared_ptr<const Bytes>& accepted, std::string& error) const override {
		FieldFrame f;
		if (!DecodeField(offered, SimulationGridCodecBudget(), f, error)) return false;
		if (f.count != targets_.size()) return Fail(error, "contact_reaction: the reaction has " + std::to_string(f.count) +
			" colliders, the adapter maps " + std::to_string(targets_.size()));
		const FieldChannel *force = nullptr, *point = nullptr, *torque = nullptr;
		for (const auto& c : f.channels) {
			if (c.components != 3) return Fail(error, "contact_reaction: channels have 3 components");
			if (c.name == "force" && c.units == "N") force = &c;
			else if (c.name == "point" && c.units == "m") point = &c;
			else if (c.name == "torque" && c.units == "N m") torque = &c;
			else return Fail(error, "contact_reaction: unexpected channel " + c.name + " [" + c.units + "]");
		}
		if (!force) return Fail(error, "contact_reaction: no force channel");
		const std::size_t nb = bodies_.size();
		std::vector<double> F(3*nb, 0.0), P(3*nb, 0.0), T(3*nb, 0.0);
		std::vector<bool> seen(nb, false);
		for (std::size_t k = 0; k < targets_.size(); ++k) {
			const std::size_t j = static_cast<std::size_t>(std::find(bodies_.begin(), bodies_.end(), targets_[k]) - bodies_.begin());
			double fk[3], pk[3] = {0, 0, 0}, tk[3] = {0, 0, 0};
			for (int a = 0; a < 3; ++a) {
				fk[a] = FromF32(force->values[3*k + a]);
				if (point) pk[a] = FromF32(point->values[3*k + a]);
				if (torque) tk[a] = FromF32(torque->values[3*k + a]);
			}
			if (!seen[j]) { for (int a = 0; a < 3; ++a) P[3*j + a] = pk[a]; seen[j] = true; }
			// Moved to the body's first point: tau + (p_k - p_j) x F_k.
			const double d[3] = {pk[0] - P[3*j], pk[1] - P[3*j + 1], pk[2] - P[3*j + 2]};
			const double c[3] = {d[1]*fk[2] - d[2]*fk[1], d[2]*fk[0] - d[0]*fk[2], d[0]*fk[1] - d[1]*fk[0]};
			for (int a = 0; a < 3; ++a) { F[3*j + a] += fk[a]; T[3*j + a] += tk[a] + c[a]; }
		}
		FieldFrame out;
		out.domain = domain_;
		out.count = static_cast<std::uint32_t>(nb);
		FieldChannel cf{"force", "N", 3, {}}, cp{"point", "m", 3, {}}, ct{"torque", "N m", 3, {}};
		for (std::size_t i = 0; i < 3*nb; ++i) { cf.values.push_back(F32(F[i])); cp.values.push_back(F32(P[i])); ct.values.push_back(F32(T[i])); }
		out.channels = {cf, cp, ct};
		auto bytes = std::make_shared<Bytes>();
		if (!EncodeField(out, SimulationGridCodecBudget(), *bytes, error)) return false;
		accepted = std::move(bytes);
		return true;
	}
	std::string Identity() const override { return PortAdapterIdentity(ContactReactionAdapterId, "1", effective_); }
	std::string Fidelity() const override { return "predictive"; }
	std::string Scope() const override {
		return "per-collider contact reactions summed onto their bodies, torques moved to a common point; exact up to "
			"binary32 rounding";
	}
private:
	std::vector<std::string> targets_, bodies_;
	V effective_;
	std::string domain_;
};

bool TextList(const V* v, std::vector<std::string>& out)
{
	out.clear();
	if (!v || v->GetType() != V::Array) return false;
	for (const V& e : v->GetArray()) {
		if (e.GetType() != V::Text || e.GetText().empty()) return false;
		out.push_back(e.GetText());
	}
	return true;
}

V TextArray(const std::vector<std::string>& list)
{
	V::Values out;
	for (const auto& s : list) out.push_back(V::String(s));
	return V::ArrayValue(out);
}

bool RecordBodyNames(const CacheDescription* d, std::vector<std::string>& names)
{
	names.clear();
	if (!d || d->physicalRecords.empty()) return false;
	V v;
	std::string error;
	if (!RISECBOR64::DecodeCanonical(d->physicalRecords, v, &error) || v.GetType() != V::Map) return false;
	const V* list = v.Find("bodies");
	if (!list || list->GetType() != V::Array) return false;
	for (const V& b : list->GetArray()) {
		const V* n = b.Find("name");
		if (!n || n->GetType() != V::Text) return false;
		names.push_back(n->GetText());
	}
	return true;
}

// Exact species identity is a qualification gate, not a thermochemistry model.
// A nine-channel aggregate cannot recover the substep temperatures needed
// to retarget h_s. Require a producer that already solved against the target
// gas, then preserve its heat and mass bytes through dose accounting.
class SpeciesSourceRouter final : public IPortAdapter {
public:
 SpeciesSourceRouter(V parameters,bool surrogate):parameters_(std::move(parameters)),surrogate_(surrogate) {}
 bool Handles(const PortDeclaration& offer,const PortDeclaration& accept) const override {
  std::string error;return offer.codec=="grid.v1" && PortsCompatible(offer,accept,error);
 }
 bool Convert(const PortDeclaration& offer,const PortDeclaration& accept,const Bytes& offered,
  const StaticPayloadResolver&,std::shared_ptr<const Bytes>& accepted,std::string& error) const override {
  if(!Handles(offer,accept))return Fail(error,"species_source_router: incompatible port declarations");
  GridFrame grid;if(!DecodeGrid(offered,SimulationGridCodecBudget(),grid,error))return false;
  if(grid.channels.size()!=accept.channels.size())return Fail(error,"species_source_router: channel count differs from declaration");
  for(const auto& c:grid.channels) {
   const auto channel=std::find_if(accept.channels.begin(),accept.channels.end(),[&](const PortChannel& p){return p.name==c.name;});
   if(channel==accept.channels.end()||channel->units!=c.units||channel->components!=c.components)
    return Fail(error,"species_source_router: payload channel differs from declaration");
  }
  accepted=std::make_shared<const Bytes>(offered);return true;
 }
 std::string Identity() const override {return PortAdapterIdentity(SpeciesSourceRouterAdapterId,"1",parameters_);}
 std::string Fidelity() const override {return surrogate_?"preview":"predictive";}
 std::string Scope() const override {
  return surrogate_?"preview_only: producer uses target fuel sensible enthalpy":
   "byte-identical source transfer between explicitly identical vapor species";
 }
private:
 V parameters_;
 bool surrogate_;
};
std::shared_ptr<const IPortAdapter> MakeSpeciesSourceRouter(const V& parameters,const PortAdapterContext& context,std::string& error)
{
 Params p(parameters,SpeciesSourceRouterAdapterId,error);
 const auto source=p.Text("source_species",""),target=p.Text("target_species","");
 if(!p.Finish())return nullptr;
 if(source.empty()||target.empty()){error="species_source_router: explicit nonempty source_species and target_species are required";return nullptr;}
 const bool surrogate=source!=target;
 bool anchored=false;
 if(context.offering && !context.offering->physicalRecords.empty()) {
  V record;
  if(!RISECBOR64::DecodeCanonical(context.offering->physicalRecords,record,&error))return nullptr;
  const auto text=[&](const char* key) {
   const auto* v=record.GetType()==V::Map?record.Find(key):nullptr;
   return v && v->GetType()==V::Text?v->GetText():std::string();
  };
  if(text("format")=="dispersed.parcels.record.v1") {
   const auto native=text("vapor_species");
   const auto routed=text("target_species");
   if(native!=source || (routed.empty()?native:routed)!=target) {
    error="species_source_router: route disagrees with parcel source or target species";
    return nullptr;
   }
   anchored=!routed.empty() && text("qualification")=="preview_only";
  }
 }
 if(surrogate) {
  const auto fuel=[](const std::string& id){return id=="CH4" || id=="C3H8" || id=="C7H16,n-heptane";};
  if(!anchored || !fuel(source) || !fuel(target) || !context.offer || context.offer->quantity!="continuum_sources") {
   error="species_source_router: surrogate transfer requires target-anchored preview_only fuel records";
   return nullptr;
  }
 }
 auto router=std::make_shared<SpeciesSourceRouter>(p.Effective(),surrogate);
 if(!context.offer||!context.accept||!router->Handles(*context.offer,*context.accept)){error="species_source_router: compatible source and target schemas are required";return nullptr;}
 return router;
}

std::shared_ptr<const IPortAdapter> MakeUnitScale(const V& p, const PortAdapterContext&, std::string& error)
{
	Params r(p, "unit_scale", error);
	if (!r.Finish()) return nullptr;
	return std::make_shared<UnitScaleAdapter>();
}

std::shared_ptr<const IPortAdapter> MakeRelabel(const V& p, const PortAdapterContext&, std::string& error)
{
	Params r(p, "field_relabel", error);
	std::vector<std::pair<std::string,std::string>> map;
	if (const V* m = r.Raw("channels")) {
		if (m->GetType() != V::Array) { r.Bad("channels must be an array of [offered, accepted] name pairs"); return nullptr; }
		V::Values out;
		for (const V& e : m->GetArray()) {
			std::vector<std::string> pair;
			if (!TextList(&e, pair) || pair.size() != 2) { r.Bad("channels must be an array of [offered, accepted] name pairs"); return nullptr; }
			map.emplace_back(pair[0], pair[1]);
			out.push_back(TextArray(pair));
		}
		r.out.emplace_back("channels", V::ArrayValue(out));
	}
	if (!r.Finish()) return nullptr;
	return std::make_shared<FieldRelabelAdapter>(std::move(map), r.Effective());
}

std::shared_ptr<const IPortAdapter> MakeRigidSurface(const V& p, const PortAdapterContext& context, std::string& error)
{
	Params r(p, "rigid_surface", error);
	const std::string body = r.Text("body", "");
	std::vector<double> vertices;
	std::vector<std::uint32_t> triangles;
	const V* vs = r.Raw("vertices");
	const V* ts = r.Raw("triangles");
	if (!r.Finish()) return nullptr;
	if (body.empty()) { error = "rigid_surface needs the body's name"; return nullptr; }
	if (vs || ts) {
		if (!vs || !ts || vs->GetType() != V::Array || ts->GetType() != V::Array) { error = "rigid_surface: vertices and triangles go together"; return nullptr; }
		for (const V& e : vs->GetArray()) { double x = 0; if (!Number(e, x)) { error = "rigid_surface: vertices must be finite numbers"; return nullptr; } vertices.push_back(x); }
		for (const V& e : ts->GetArray()) {
			if (e.GetType() != V::UnsignedInteger || e.GetIntegerArgument() >= vertices.size()/3) { error = "rigid_surface: triangle index out of range"; return nullptr; }
			triangles.push_back(static_cast<std::uint32_t>(e.GetIntegerArgument()));
		}
		if (vertices.empty() || vertices.size() % 3 || triangles.empty() || triangles.size() % 3) { error = "rigid_surface: malformed surface"; return nullptr; }
	} else if (!context.offering || !RigidBodySurface(context.offering->physicalRecords, body, vertices, triangles, error)) {
		error = "rigid_surface: the body's surface is neither given nor in the offering member's record (" + error + ")";
		return nullptr;
	}
	// The identity carries the surface itself (a digest of it), whichever way it came.
	Bytes surface;
	V::Values vv, tv;
	for (double x : vertices) vv.push_back(V::Float(x));
	for (std::uint32_t k : triangles) tv.push_back(V::Unsigned(k));
	RISECBOR64::Encode(V::ArrayValue({V::ArrayValue(vv), V::ArrayValue(tv)}), surface, nullptr);
	const V effective = V::MapValue({{"body", V::String(body)}, {"surface", V::String(RISECBOR64::SHA256Hex(surface))}});
	auto adapter = std::make_shared<RigidSurfaceAdapter>(body, std::move(vertices), std::move(triangles), effective);
	if (context.offer && context.accept && !adapter->Handles(*context.offer, *context.accept)) {
		error = "rigid_surface: the accepted port is not a mesh on this body's surface (topology)";
		return nullptr;
	}
	return adapter;
}

std::shared_ptr<const IPortAdapter> MakeDrag(const V& p, const PortAdapterContext&, std::string& error)
{
	Params r(p, "aerodynamic_drag", error);
	DragSettings s;
	s.normal = r.Real("normal_coefficient", 1.2);
	s.tangential = r.Real("tangential_coefficient", 0.02);
	s.velocity = r.Text("velocity_channel", "velocity");
	s.densityChannel = r.Text("density_channel", "");
	s.temperature = r.Text("temperature_channel", "");
	s.density = r.Real("density", 1.2);
	s.pressure = r.Real("ambient_pressure", 101325);
	s.molarMass = r.Real("molar_mass", 0.028964);
	s.scale = r.Real("scale", 1);
	if (!r.Finish()) return nullptr;
	if (!(s.normal >= 0) || !(s.tangential >= 0) || !(s.density >= 0) || !(s.pressure > 0) || !(s.molarMass > 0) || !(s.scale >= 0)) {
		error = "aerodynamic_drag: coefficients, density and scale must not be negative; pressure and molar mass positive";
		return nullptr;
	}
	return std::make_shared<AerodynamicDragAdapter>(s, r.Effective());
}

std::shared_ptr<const IPortAdapter> MakeGasSample(const V& p, const PortAdapterContext&, std::string& error)
{
	Params r(p, "gas_sample", error);
	GasSettings s;
	s.velocity = r.Text("velocity_channel", "velocity");
	s.temperature = r.Text("temperature_channel", "temperature");
	s.densityChannel = r.Text("density_channel", "");
	s.ambientTemperature = r.Real("ambient_temperature", 288.15);
	s.pressure = r.Real("ambient_pressure", 101325);
	s.molarMass = r.Real("molar_mass", 0.028964);
	// Version 2 (m3a.11 M2): the time reconstruction and the sub-grid turbulence.
	const std::string time = r.Text("time_interpolation", "advected");
	const std::string turbulence = r.Text("turbulence", "synthetic");
	s.turbulenceTime = r.Real("turbulence_time", 0.1);
	const double seed = r.Real("seed", 0);
	if (!r.Finish()) return nullptr;
	if (s.velocity.empty() || !(s.ambientTemperature > 1) || !(s.pressure > 0) || !(s.molarMass > 0)) {
		error = "gas_sample: a velocity channel, an ambient temperature above 1 K and a positive pressure and molar mass";
		return nullptr;
	}
	if (time != "advected" && time != "linear" && time != "hold") { error = "gas_sample: time_interpolation is advected, linear or hold"; return nullptr; }
	if (turbulence != "synthetic" && turbulence != "none") { error = "gas_sample: turbulence is synthetic or none"; return nullptr; }
	if (!(s.turbulenceTime > 0) || !(s.turbulenceTime <= 100)) { error = "gas_sample: turbulence_time is a time in (0, 100] s"; return nullptr; }
	if (!(seed >= 0) || seed != std::floor(seed) || !(seed < 9007199254740992.0)) { error = "gas_sample: seed is a whole number from 0 to 2^53"; return nullptr; }
	s.time = time == "advected" ? GasTime::Advected : time == "linear" ? GasTime::Linear : GasTime::Hold;
	s.turbulence = turbulence == "synthetic";
	s.seed = static_cast<std::uint64_t>(seed);
	return std::make_shared<GasSampleAdapter>(s, r.Effective());
}

std::shared_ptr<const IPortAdapter> MakeContactReaction(const V& p, const PortAdapterContext& context, std::string& error)
{
	Params r(p, "contact_reaction", error);
	std::vector<std::string> targets, bodies;
	const V* tv = r.Raw("targets");
	if (tv && tv->GetType() == V::Text && !tv->GetText().empty()) targets = {tv->GetText()};   // one collider
	else if (!TextList(tv, targets) || targets.empty()) { r.Bad("targets must list the body each collider belongs to"); return nullptr; }
	r.out.emplace_back("targets", TextArray(targets));
	if (const V* b = r.Raw("bodies")) {
		if (!TextList(b, bodies)) { r.Bad("bodies must be the sorted body names of the accepting set"); return nullptr; }
	} else if (!RecordBodyNames(context.accepting, bodies)) {
		r.Bad("bodies not given and the accepting member has no rigid.bodies record");
		return nullptr;
	}
	r.out.emplace_back("bodies", TextArray(bodies));
	if (!r.Finish()) return nullptr;
	if (!std::is_sorted(bodies.begin(), bodies.end()) || std::adjacent_find(bodies.begin(), bodies.end()) != bodies.end()) {
		error = "contact_reaction: bodies must be sorted and unique"; return nullptr;
	}
	for (const auto& t : targets)
		if (std::find(bodies.begin(), bodies.end(), t) == bodies.end()) { error = "contact_reaction: no body named " + t; return nullptr; }
	auto adapter = std::make_shared<ContactReactionAdapter>(targets, bodies, r.Effective());
	if (context.offer && context.accept && !adapter->Handles(*context.offer, *context.accept)) {
		error = "contact_reaction: the accepted port is not a field over this body set";
		return nullptr;
	}
	return adapter;
}
} // namespace

// ------------------------------------------------------------------ sub-grid turbulence (gas_sample, m3a.11)

namespace {
constexpr double Pi = 3.14159265358979323846;
constexpr double KolmogorovConstant = 1.6;    // C_K of E(k) = C_K eps^(2/3) k^(-5/3)
constexpr double SmagorinskyConstant = 0.17;  // C_s; Lilly's (1/pi) (3 C_K / 2)^(-3/4) = 0.165 for C_K 1.6

// SplitMix64 (Steele, Lea & Flood 2014): a counter-based hash, so a mode's draw depends only on its
// integer identity (seed, shell, direction, window), never on an order of evaluation or a thread.
std::uint64_t Mix(std::uint64_t z)
{
	z += 0x9e3779b97f4a7c15ULL;
	z = (z ^ (z >> 30))*0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27))*0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}
double Uniform(std::uint64_t& state)
{
	state = Mix(state);
	return static_cast<double>(state >> 11)*(1.0/9007199254740992.0);   // [0, 1), 53 bits
}
// sin(x)/x, 1 at 0.
double Sinc(double x) { return std::fabs(x) < 1e-8 ? 1 - x*x/6 : std::sin(x)/x; }
// The integral of sin(a s + c) over [s0, s1].
double SinIntegral(double a, double c, double s0, double s1)
{
	const double l = s1 - s0;
	return l*Sinc(0.5*a*l)*std::sin(0.5*a*(s0 + s1) + c);
}
} // namespace

double SmagorinskySubgridEnergy(double cell, double strainNorm)
{
	// Lilly's equilibrium: eps = nu_t |S|^2 with nu_t = (C_s cell)^2 |S|; the Kolmogorov spectrum above the
	// cutoff pi/cell holds k = (3/2) C_K eps^(2/3) (pi/cell)^(-2/3) = (3/2) C_K C_s^(4/3) pi^(-2/3) cell^2 |S|^2.
	static const double c = 1.5*KolmogorovConstant*std::pow(SmagorinskyConstant, 4.0/3.0)*std::pow(Pi, -2.0/3.0);
	return c*cell*cell*strainNorm*strainNorm;
}

SubgridVelocityField::SubgridVelocityField(double cutoff, double spacing, double integralTime, std::uint64_t seed, double t0, double t1)
	: spacing_(spacing), t0_(t0), t1_(std::max(t0, t1))
{
	if (!(cutoff > 0) || !(integralTime > 0) || !std::isfinite(cutoff) || !std::isfinite(t0_) || !std::isfinite(t1_)) return;
	const double ratio = std::pow(Band, 1.0/Shells);
	for (int s = 0; s < Shells; ++s) {
		// Shell s spans [r^s, r^(s+1)] cutoffs; its share of k is the -5/3 spectrum's integral over it (the
		// last shell also takes the tail beyond the band, so the shares sum to 1).
		const double lo = std::pow(ratio, s), hi = std::pow(ratio, s + 1);
		const double share = std::pow(lo, -2.0/3.0) - (s + 1 == Shells ? 0.0 : std::pow(hi, -2.0/3.0));
		const double kappa = cutoff*std::sqrt(lo*hi);
		// Each realisation lives over [jT, (j + 2) T] with the weight sin(pi s / 2T) (two overlap at any time,
		// their squared weights summing to 1); the correlation of that renewal integrates to 8 T / pi^2, so T
		// makes the scale's Lagrangian integral time integralTime (kappa_c / kappa)^(2/3).
		const double T = Pi*Pi/8*integralTime*std::pow(lo*hi, -1.0/3.0);
		const double amplitude = 2*std::sqrt(share/Directions);   // per unit energy: (a^2 / 4) per mode
		const double first = std::floor(t0_/T) - 1, last = std::floor(t1_/T);
		for (double jw = first; jw <= last; jw += 1) {
			const double start = jw*T;
			const double s0 = std::max(t0_, start) - start, s1 = std::min(t1_, start + 2*T) - start;
			if (t1_ > t0_ ? !(s1 > s0) : !(s0 >= 0 && s0 < 2*T)) continue;
			const auto window = static_cast<std::int64_t>(jw);
			for (int m = 0; m < Directions; ++m) {
				std::uint64_t state = Mix(Mix(Mix(seed) ^ static_cast<std::uint64_t>(s)) ^ static_cast<std::uint64_t>(m)) ^
					static_cast<std::uint64_t>(window);
				Mode md;
				// A direction uniform on the sphere, a polarisation uniform in the plane normal to it (each
				// mode is divergence-free), a phase uniform.
				const double mu = 2*Uniform(state) - 1, az = 2*Pi*Uniform(state), psi = 2*Pi*Uniform(state);
				md.phase = 2*Pi*Uniform(state);
				const double rho = std::sqrt(std::max(0.0, 1 - mu*mu));
				const double d[3] = {rho*std::cos(az), rho*std::sin(az), mu};
				const double ref[3] = {std::fabs(d[2]) < 0.9 ? 0.0 : 1.0, 0.0, std::fabs(d[2]) < 0.9 ? 1.0 : 0.0};
				double e1[3] = {d[1]*ref[2] - d[2]*ref[1], d[2]*ref[0] - d[0]*ref[2], d[0]*ref[1] - d[1]*ref[0]};
				const double l1 = std::sqrt(e1[0]*e1[0] + e1[1]*e1[1] + e1[2]*e1[2]);
				for (double& c : e1) c /= l1;
				const double e2[3] = {d[1]*e1[2] - d[2]*e1[1], d[2]*e1[0] - d[0]*e1[2], d[0]*e1[1] - d[1]*e1[0]};
				for (int c = 0; c < 3; ++c) {
					md.wave[c] = kappa*d[c];
					md.polarisation[c] = std::cos(psi)*e1[c] + std::sin(psi)*e2[c];
				}
				md.amplitude = amplitude;
				md.rate = Pi/(2*T);
				md.s0 = s0;
				md.s1 = s1;
				modes_.push_back(md);
			}
		}
	}
}

void SubgridVelocityField::Velocity(const double x[3], const double mean[3], const double* normal, double energy, double out[3]) const
{
	out[0] = out[1] = out[2] = 0;
	if (!(energy > 0) || !std::isfinite(energy)) return;
	const double scale = std::sqrt(energy);
	const double window = t1_ - t0_;
	for (const Mode& md : modes_) {
		const double kk = md.wave[0]*md.wave[0] + md.wave[1]*md.wave[1] + md.wave[2]*md.wave[2];
		// The vertex carries the load of its patch (side `spacing`): the mode averaged over it, a Gaussian
		// with the patch's second moment (h^2 / 12) along the surface (in 3-D without a normal).
		double kt = kk;
		if (normal) { const double kn = md.wave[0]*normal[0] + md.wave[1]*normal[1] + md.wave[2]*normal[2]; kt = std::max(0.0, kk - kn*kn); }
		const double attenuation = kt*spacing_*spacing_/24;
		if (attenuation > 27.631021115928547) continue;   // a filter below 1e-12
		const double filter = std::exp(-attenuation);
		// The realisation is swept by the resolved velocity: phase k . (x - U s) + phase0 at window time s.
		const double theta = md.wave[0]*x[0] + md.wave[1]*x[1] + md.wave[2]*x[2] + md.phase;
		const double omega = -(md.wave[0]*mean[0] + md.wave[1]*mean[1] + md.wave[2]*mean[2]);
		double value;
		if (window > 0) {
			// The mean over the hold of sin(a s) cos(theta + omega s) (the window's weight times the mode).
			value = 0.5*(SinIntegral(md.rate + omega, theta, md.s0, md.s1) + SinIntegral(md.rate - omega, -theta, md.s0, md.s1))/window;
		} else value = std::sin(md.rate*md.s0)*std::cos(theta + omega*md.s0);
		const double a = scale*md.amplitude*filter*value;
		for (int c = 0; c < 3; ++c) out[c] += a*md.polarisation[c];
	}
}

// ------------------------------------------------------------------ adapter factory registry

// Registers a named factory for parameterized port adapters (thread-safe, unique NFC IDs).
bool RegisterPortAdapterFactory(const std::string& id, PortAdapterFactory factory, std::string& error)
{
	if (id.empty() || !RISECBOR64::IsUTF8NFC(id) || !factory) return Fail(error, "invalid port adapter factory id or factory");
	auto& r = Factories();
	std::lock_guard<std::mutex> hold(r.mutex);
	for (const auto& f : r.factories) if (f.first == id) return Fail(error, "port adapter factory already registered: " + id);
	r.factories.emplace_back(id, std::move(factory));
	return true;
}

std::shared_ptr<const IPortAdapter> CreatePortAdapter(const std::string& id, const V& parameters,
	const PortAdapterContext& context, std::string& error)
{
	PortAdapterFactory factory;
	{
		auto& r = Factories();
		std::lock_guard<std::mutex> hold(r.mutex);
		for (const auto& f : r.factories) if (f.first == id) factory = f.second;
	}
	if (!factory) { error = "unknown port adapter: " + id; return nullptr; }
	auto adapter = factory(parameters, context, error);
	if (adapter && context.offer && context.accept && !adapter->Handles(*context.offer, *context.accept)) {
		error = "port adapter " + id + " does not convert " + context.offer->name + " [" + context.offer->codec + "] to " +
			context.accept->name + " [" + context.accept->codec + "]";
		return nullptr;
	}
	return adapter;
}

std::vector<std::string> RegisteredPortAdapterFactories()
{
	auto& r = Factories();
	std::lock_guard<std::mutex> hold(r.mutex);
	std::vector<std::string> ids;
	for (const auto& f : r.factories) ids.push_back(f.first);
	std::sort(ids.begin(), ids.end());
	return ids;
}

// Idempotently registers the built-in factories plus automatic unit_scale/field_relabel instances.
bool RegisterBuiltinPortAdapters(std::string& error)
{
	static std::mutex once;
	static bool done = false;
	std::lock_guard<std::mutex> hold(once);
	if (done) return true;
	if (!RegisterPortAdapterFactory(SpeciesSourceRouterAdapterId, MakeSpeciesSourceRouter, error) ||
     !RegisterPortAdapterFactory(UnitScaleAdapterId, MakeUnitScale, error) ||
		!RegisterPortAdapterFactory(FieldRelabelAdapterId, MakeRelabel, error) ||
		!RegisterPortAdapterFactory(RigidSurfaceAdapterId, MakeRigidSurface, error) ||
		!RegisterPortAdapterFactory(AerodynamicDragAdapterId, MakeDrag, error) ||
		!RegisterPortAdapterFactory(GasSampleAdapterId, MakeGasSample, error) ||
		!RegisterPortAdapterFactory(ContactReactionAdapterId, MakeContactReaction, error)) return false;
	// The parameterless exact ones are also found automatically (FindPortAdapter).
	if (!RegisterPortAdapter(UnitScaleAdapterId, std::make_shared<UnitScaleAdapter>(), error) ||
		!RegisterPortAdapter(FieldRelabelAdapterId, std::make_shared<FieldRelabelAdapter>(), error)) return false;
	done = true;
	return true;
}

namespace {
using BrickOrigin=std::array<std::int32_t,3>;
std::int64_t BrickFloor(std::int64_t x) { return x>=0 ? (x/8)*8 : -((7-x)/8)*8; }
bool CanonicalGridPair(GridFrame& a,GridFrame& b,std::size_t budget,std::string& error)
{
 if(a.channels.size()!=b.channels.size()) return Fail(error,"grid coupling channel count changed");
 std::uint64_t required=0;
 for(std::size_t c=0;c<a.channels.size();++c) {
  auto& x=a.channels[c];auto& y=b.channels[c];
  if(x.name!=y.name || x.units!=y.units || x.components!=y.components || x.origin!=y.origin ||
     x.dimensions!=y.dimensions || x.indexToWorld!=y.indexToWorld)
   return Fail(error,"grid coupling schema or transform changed");
  std::map<BrickOrigin,std::array<std::uint32_t,3>> bricks;
  for(const auto* src:{&x,&y}) for(const auto& block:src->blocks) {
   const auto& o=block.origin;const auto& d=block.dimensions;
   for(std::int64_t z=BrickFloor(o[2]);z<std::int64_t(o[2])+d[2];z+=8)
    for(std::int64_t v=BrickFloor(o[1]);v<std::int64_t(o[1])+d[1];v+=8)
     for(std::int64_t u=BrickFloor(o[0]);u<std::int64_t(o[0])+d[0];u+=8) {
      const std::int64_t start[3]={u,v,z};BrickOrigin key;std::array<std::uint32_t,3> size;
      std::uint64_t cells=1;
      for(unsigned k=0;k<3;++k) {const auto lo=std::max(start[k],std::int64_t(x.origin[k]));const auto hi=std::min(start[k]+8,std::int64_t(x.origin[k])+x.dimensions[k]);key[k]=static_cast<std::int32_t>(lo);size[k]=static_cast<std::uint32_t>(hi-lo);cells*=size[k];}
      if(bricks.emplace(key,size).second) {
       // Two dense candidates, retained inputs/outputs, and numeric residuals.
       const std::uint64_t cost=cells*(32*x.components+2)+2*sizeof(GridBlock);
       if(cost>budget || required>budget-cost)return Fail(error,"canonical grid pair exceeds host codec budget");
       required+=cost;
      }
     }
  }
  auto expand=[&](GridChannel& channel) {
   std::vector<GridBlock> out;out.reserve(bricks.size());std::map<BrickOrigin,std::size_t> index;
   for(const auto& entry:bricks) {
    GridBlock block;block.origin=entry.first;block.dimensions=entry.second;
    const std::size_t n=std::size_t(block.dimensions[0])*block.dimensions[1]*block.dimensions[2];
    block.active.assign((n+7)/8,0);block.values.resize(n*channel.components);
    for(std::size_t j=0;j<n;++j)for(unsigned k=0;k<channel.components;++k)block.values[j*channel.components+k]=channel.background[k];
    index[entry.first]=out.size();out.push_back(std::move(block));
   }
   for(const auto& block:channel.blocks) {
    for(std::uint32_t z=0;z<block.dimensions[2];++z)for(std::uint32_t y=0;y<block.dimensions[1];++y)for(std::uint32_t x=0;x<block.dimensions[0];++x) {
     const std::int64_t at[3]={std::int64_t(block.origin[0])+x,std::int64_t(block.origin[1])+y,std::int64_t(block.origin[2])+z};
     BrickOrigin key;for(unsigned k=0;k<3;++k)key[k]=static_cast<std::int32_t>(std::max(BrickFloor(at[k]),std::int64_t(channel.origin[k])));
     auto& dst=out[index.at(key)];
     const std::size_t src=std::size_t(x)+block.dimensions[0]*(std::size_t(y)+std::size_t(block.dimensions[1])*z);
     const std::size_t q=std::size_t(at[0]-dst.origin[0])+dst.dimensions[0]*(std::size_t(at[1]-dst.origin[1])+dst.dimensions[1]*std::size_t(at[2]-dst.origin[2]));
     const bool active=block.constant ? block.active[0]!=0 : (block.active[src/8]&(1u<<(src%8)))!=0;
     if(active)dst.active[q/8]|=std::uint8_t(1u<<(q%8));
     for(unsigned k=0;k<channel.components;++k)dst.values[q*channel.components+k]=active ? block.values[(block.constant?0:src)*channel.components+k] : channel.background[k];
    }
   }
   channel.blocks=std::move(out);
  };
  expand(x);expand(y);
  // The common support must retain cells newly activated by either iterate.
  for(std::size_t i=0;i<x.blocks.size();++i)for(std::size_t j=0;j<x.blocks[i].active.size();++j)
   x.blocks[i].active[j]=y.blocks[i].active[j]=x.blocks[i].active[j]|y.blocks[i].active[j];
 }
 return true;
}
}
bool CanonicalizeSparseGridPair(const Bytes& left,const Bytes& right,
 std::shared_ptr<const Bytes>& canonicalLeft,std::shared_ptr<const Bytes>& canonicalRight,std::string& error)
{
 GridFrame a,b;const auto budget=SimulationGridCodecBudget();
 if(!DecodeGrid(left,budget,a,error)||!DecodeGrid(right,budget,b,error)||!CanonicalGridPair(a,b,budget,error))return false;
 auto x=std::make_shared<Bytes>(),y=std::make_shared<Bytes>();
 if(!EncodeGrid(a,budget,*x,error)||!EncodeGrid(b,budget,*y,error))return false;
 canonicalLeft=std::move(x);canonicalRight=std::move(y);return true;
}

} }
