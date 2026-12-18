// Phase 1 CPU parcels: solver-owned state, host-owned publication and lifetime.
#include "ParcelSolver.h"
#include "ParcelParameterSchema.h"
#include "ParcelDeposition.h"
#include "ParcelPorts.h"
#include "../SimulationField.h"
#include "../SimulationMesh.h"
#include "../SimulationPoints.h"
#include "../SimulationGrid.h"
#include "../SimulationPortAdapters.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>
#include <tuple>

namespace RISE {
namespace Simulation {
namespace {
using namespace Parcels;
using V = RISECBOR64::Value;
constexpr double Pi = 3.1415926535897932384626433832795;
constexpr const char* StateFormat = "dispersed.parcels.state.v2";
bool Fail(std::string& error, const std::string& text)
{
	error = text;
	return false;
}
bool Number(const V& v, double& out)
{
	if (v.GetType() == V::Float64)
		out = v.GetFloat();
	else if (v.GetType() == V::UnsignedInteger)
		out = static_cast<double>(v.GetIntegerArgument());
	else if (v.GetType() == V::NegativeInteger)
		out = -1 - static_cast<double>(v.GetIntegerArgument());
	else
		return false;
	if (out == 0) out = 0;
	return std::isfinite(out);
}
std::uint32_t F32(double value)
{
	float f = static_cast<float>(value);
	if (f == 0) f = 0;
	std::uint32_t word = 0;
	std::memcpy(&word, &f, 4);
	return word;
}
double FromF32(std::uint32_t word)
{
	float value = 0;
	std::memcpy(&value, &word, 4);
	return value;
}
void PackWord(Bytes& bytes, std::uint64_t word)
{
	for (unsigned k = 0; k < 8; ++k)
		bytes.push_back(static_cast<std::uint8_t>(word >> (8 * k)));
}
void PackDouble(Bytes& bytes, double x)
{
	std::uint64_t w = 0;
	std::memcpy(&w, &x, 8);
	PackWord(bytes, w);
}
struct Reader {
	const Bytes& bytes;
	std::size_t offset = 0;
	bool valid = true;
	std::uint64_t Word()
	{
		if (bytes.size() - std::min(offset, bytes.size()) < 8) {
			valid = false;
			return 0;
		}
		std::uint64_t w = 0;
		for (unsigned k = 0; k < 8; ++k)
			w |= std::uint64_t(bytes[offset++]) << (8 * k);
		return w;
	}
	double Real()
	{
		const auto w = Word();
		double x = 0;
		std::memcpy(&x, &w, 8);
		if (!std::isfinite(x)) valid = false;
		return x;
	}
	bool Done() const
	{
		return valid && offset == bytes.size();
	}
};
// Interpret each positive rate as its shortest round-trip decimal. Parse
// once at Configure so 3 * 20.1 and 60.3 agree, yet adjacent rates remain
// distinct. Scientific to_chars is independent of the process locale.
struct DecimalRate {
	std::uint64_t digits = 0;
	int exponent = 0;

	bool Set(double rate)
	{
		char buffer[32];
		const auto text = std::to_chars(buffer, buffer + sizeof(buffer), rate, std::chars_format::scientific);
		if (text.ec != std::errc()) return false;
		const char* p = buffer;
		digits = 0;
		int places = 0;
		for (; p != text.ptr && *p != 'e'; ++p) {
			if (*p == '.') continue;
			digits = 10 * digits + static_cast<unsigned>(*p - '0');
			++places;
		}
		if (p == text.ptr || !digits) return false;
		++p;
		if (p != text.ptr && *p == '+') ++p;
		const auto power = std::from_chars(p, text.ptr, exponent);
		if (power.ec != std::errc() || power.ptr != text.ptr) return false;
		exponent -= places - 1;
		return true;
	}

	// At most 17 digits times a positive index <= 2^32 (including
	// one-past the last admitted birth). Split at 10^9 so each partial
	// product fits uint64_t, then normalize to 27 digits for ordering.
	auto Times(std::uint64_t index) const
	{
		constexpr std::uint64_t base = 1000000000;
		std::uint64_t low = (digits % base) * index;
		std::uint64_t high = (digits / base) * index + low / base;
		low %= base;
		int scale = exponent;
		while (high < 100000000000000000ULL) {
			low *= 10;
			high = high * 10 + low / base;
			low %= base;
			--scale;
		}
		return std::make_tuple(scale, high, low);
	}
};

struct Config {
	V effective;
	std::string key, emitterName, targetSpecies;
	MeshFrame emitterMesh;
	std::vector<double> emitterArea;
	SubstanceRecord substance;
	GridDomain grid;
	MediumSample ambient;
	Vec3 position{}, velocity{};
	std::uint64_t frames = 121, count = 1, substeps = 8, maximumCount = 1;
	double emissionRate = 0, emissionStart = 0, emissionEnd = 0, frameRate = 30;
	DecimalRate outputHz, emissionHz;
	double BirthTime(std::uint64_t sequence) const
	{
		if (sequence < count) return 0;
		const auto event = sequence - count + 1;
		const double offset = static_cast<double>(event) / emissionRate;
		if (emissionStart == 0 && emissionEnd == 0) {
			const double nominal = offset;
			const double frame = std::round(nominal / interval);
			if (!(frame > 0 && frame < static_cast<double>(frames))) return nominal;
			// The host stamps output i with i*(1/fps). Classify n/rate against
			// i/fps by exact cross products, even when binary timestamps alias.
			const auto birth = outputHz.Times(event);
			const auto output = emissionHz.Times(static_cast<std::uint64_t>(frame));
			const double boundary = frame * interval;
			if (birth == output) return boundary;
			if (birth < output && nominal >= boundary) return std::nextafter(boundary, 0.);
			if (birth > output && nominal <= boundary)
				return std::nextafter(boundary, std::numeric_limits<double>::infinity());
			return nominal;
		}
		const double nominal = emissionStart + offset;
		if (emissionEnd > 0 && nominal > emissionEnd) return std::numeric_limits<double>::infinity();
		return nominal;
	}
	bool ValidPopulation(std::uint64_t size, std::uint64_t breakupBirthCount, double time) const
	{
		if (!liquidCoupled && breakupBirthCount != 0) return false;
		if (breakupBirthCount > size || size > maximumCount) return false;
		const std::uint64_t scheduled = size - breakupBirthCount;
		if (scheduled < count) return false;
		if (emissionRate == 0) return scheduled == count;
		return (scheduled == count || BirthTime(scheduled - 1) <= time) && BirthTime(scheduled) > time;
	}
	unsigned workers = 1;
	std::uint8_t producerTag = 0;
	bool fireCoupled = false;
	bool hasBedPlane = false;
	bool hasLiquidFloor = false;
	bool liquidCoupled = false;
	bool surfaceCoupled = false;
	double bedPlaneZ = 0;
	double liquidFloorZ = 0;
	double interval = 1.0 / 30, radius = 1e-4, multiplicity = 1, temperature = 300, liquidFraction = 1,
	       headFloor = 200, carrierCp = 1006;
	std::size_t Cells() const
	{
		return std::size_t(grid.dimensions[0]) * grid.dimensions[1] * grid.dimensions[2];
	}
	double OutputTime(std::uint64_t i) const
	{
		return static_cast<double>(i) * interval;
	}
};
// Conservative peak estimate per run. Include next/current shadow state,
// both ledgers, CSR, work arrays and rollback/codec copies; cache cells
// need only their accumulated ledger and publication scratch.
constexpr std::uint64_t ParticleBytes = 2048;
constexpr std::uint64_t CoupledCellBytes = 1536;
constexpr std::uint64_t CachedCellBytes = 128;

bool AdmitGrid(const Config& config, const std::array<std::uint32_t, 3>& dimensions, std::string& error)
{
	std::uint64_t count = 1;
	for (auto extent : dimensions) {
		if (!extent || count > std::numeric_limits<std::uint32_t>::max() / extent)
			return Fail(error, "parcel memory admission exceeds 32-bit cell indexing");
		count *= extent;
	}
	// Check the configured product before evaluating Cells() on a 32-bit host.
	const auto bytes =
	    config.maximumCount * ParticleBytes + count * CoupledCellBytes + config.Cells() * CachedCellBytes;
	return bytes <= SimulationGridCodecBudget() ||
	       Fail(error, "parcel grid and particle state exceed host memory budget");
}

bool MatchesDomain(const GridChannel& channel, const GridDomain& domain)
{
	return channel.dimensions == domain.dimensions && channel.origin == domain.indexOrigin &&
	       channel.indexToWorld == domain.Transform();
}

bool ExchangeDomain(const GridFrame& frame, const PortDeclaration& declaration, const Config& config,
                    GridDomain& domain, std::string& error)
{
	if (frame.channels.size() != declaration.channels.size())
		return Fail(error, "parcel grid channel count differs");
	const auto& first = frame.channels.front();
	if (!AdmitGrid(config, first.dimensions, error)) return false;
	domain = config.grid;
	if (!MatchesDomain(first, domain)) {
		// grid.v1 maps absolute integer cell centers to world metres. Retain
		// the signed orientation for the inverse, but use |det| for densities.
		const auto& m = first.indexToWorld;
		const std::array<double, 9> adj{
		    {m[5] * m[10] - m[6] * m[9], m[2] * m[9] - m[1] * m[10], m[1] * m[6] - m[2] * m[5],
			 m[6] * m[8] - m[4] * m[10], m[0] * m[10] - m[2] * m[8], m[2] * m[4] - m[0] * m[6],
			 m[4] * m[9] - m[5] * m[8], m[1] * m[8] - m[0] * m[9], m[0] * m[5] - m[1] * m[4]}};
		const double det = m[0] * adj[0] + m[1] * adj[3] + m[2] * adj[6];
		if (!std::isfinite(det) || det == 0) return Fail(error, "parcel medium cell volume is not representable");
		domain.dimensions = first.dimensions;
		domain.indexOrigin = first.origin;
		domain.indexToWorld = m;
		domain.affineVolume = std::fabs(det);
		for (unsigned a = 0; a < 3; ++a) {
			domain.origin[a] = m[4 * a + 3];
			for (unsigned b = 0; b < 3; ++b) {
				domain.origin[a] += m[4 * a + b] * first.origin[b];
				domain.inverse[3 * a + b] = adj[3 * a + b] / det;
				if (!std::isfinite(domain.inverse[3 * a + b])) return Fail(error, "parcel medium inverse overflow");
			}
			if (!std::isfinite(domain.origin[a])) return Fail(error, "parcel medium origin overflow");
		}
	}
	for (std::size_t i = 0; i < frame.channels.size(); ++i) {
		const auto& ch = frame.channels[i];
		const auto& pc = declaration.channels[i];
		if (ch.name != pc.name || ch.units != pc.units || ch.components != pc.components ||
		    !MatchesDomain(ch, domain))
			return Fail(error, "parcel grid channel schema or shared affine domain differs");
	}
	return true;
}

bool AddDensity(CellLedger& total, const CellLedger& dose, double scale)
{
	total.mass += dose.mass * scale;
	total.enthalpy += dose.enthalpy * scale;
	total.radiationNet += dose.radiationNet * scale;
	total.radiationEmission += dose.radiationEmission * scale;
	total.absorption += dose.absorption * scale;
	for (unsigned a = 0; a < 3; ++a)
		total.momentum[a] += dose.momentum[a] * scale;
	return std::isfinite(total.mass) && std::isfinite(total.enthalpy) && std::isfinite(total.radiationNet) &&
	       std::isfinite(total.radiationEmission) && std::isfinite(total.absorption) &&
	       std::isfinite(total.momentum[0]) && std::isfinite(total.momentum[1]) && std::isfinite(total.momentum[2]);
}

// Scatter extensive amounts, never raw densities. The active medium is
// authoritative for the physics, including local thermal and mass budgets.
// Rebin only for the configured cache lattice, in deterministic cell order.
bool AccumulateCache(const GridDomain& medium, std::size_t index, const CellLedger& dose, const GridDomain& cache,
                     std::vector<CellLedger>& output, std::string& error)
{
	if (medium.affineVolume == 0)
		return AddDensity(output[index], dose, 1) || Fail(error, "parcel cache dose overflow");
	if (dose.mass == 0 && dose.enthalpy == 0 && dose.radiationNet == 0 && dose.radiationEmission == 0 &&
	    dose.absorption == 0 && dose.momentum == Vec3{})
		return true;
	Vec3 center = medium.origin;
	for (unsigned k = 0; k < 3; ++k) {
		const auto i = index % medium.dimensions[k];
		index /= medium.dimensions[k];
		for (unsigned a = 0; a < 3; ++a)
			center[a] += medium.indexToWorld[4 * a + k] * static_cast<double>(i);
	}
	ParcelStencil stencil;
	if (!CellStencil(cache, center, stencil, error)) return false;
	for (unsigned j = 0; j < stencil.count; ++j) {
		const auto& w = stencil.entries[j];
		if (!AddDensity(output[w.cell], dose, w.weight * medium.Volume() / cache.Volume()))
			return Fail(error, "parcel resampled cache dose overflow");
	}
	return true;
}

bool ConfigureValues(const V& authored, Config& c, std::string& error)
{
	if (authored.GetType() != V::Map) return Fail(error, "parcel parameters must be a map");
	if (!RegisterParcelParameterSchema(error)) return false;
	const auto* schema = FindSolverSchema(ParcelSolverId);
	if (!schema) return Fail(error, "parcel schema is unavailable");
	const auto* substance = authored.Find("substance");
	if (substance && substance->GetType() != V::Text) return Fail(error, "parcel substance must be text");
	if (!FindSubstance(substance ? substance->GetText() : "water", c.substance, error)) return false;
	std::set<std::string> keys;
	for (const auto& entry : authored.GetMap())
		if (!keys.insert(entry.first).second ||
		    (!FindSchemaParameter(*schema, entry.first) && entry.first != "emitter_input"))
			return Fail(error, "unknown or duplicate parcel parameter: " + entry.first);
	V::Members all, effective;
	for (const auto& p : schema->parameters) {
		V v;
		const V* a = authored.Find(p.name);
		if (a)
			v = *a;
		else if (p.name == "temperature")
			v = V::Float(std::min(300.0, c.substance.hasVaporPhase ? c.substance.boilingTemperature : 300.0));
		else if (p.name == "ambient_diffusivity")
			v = V::Float(c.substance.vaporDiffusivity);
		else if (p.name == "bed_plane_z" || p.name == "liquid_floor_z")
			v = V::String("");
		else if (!SchemaDefaultValue(p, v))
			return Fail(error, "missing parcel parameter: " + p.name);
		V canonical;
		if (p.type == SchemaType::Real || p.type == SchemaType::Count) {
			double x = 0;
			if (!Number(v, x) || x < p.minimum || x > p.maximum ||
			    (p.type == SchemaType::Count && x != std::floor(x)))
				return Fail(error, "invalid parcel parameter: " + p.name);
			canonical = p.type == SchemaType::Count ? V::Unsigned(static_cast<std::uint64_t>(x)) : V::Float(x);
		} else if (p.type == SchemaType::Vector3) {
			if (v.GetType() != V::Array || v.GetArray().size() != 3)
				return Fail(error, "parcel vector needs three numbers: " + p.name);
			V::Values values;
			for (const auto& value : v.GetArray()) {
				double x = 0;
				if (!Number(value, x)) return Fail(error, "nonfinite parcel vector: " + p.name);
				values.push_back(V::Float(x));
			}
			canonical = V::ArrayValue(values);
		} else if (p.type == SchemaType::Bool) {
			if (v.GetType() != V::Boolean) return Fail(error, "invalid parcel bool: " + p.name);
			canonical = v;
		} else if (p.type == SchemaType::Text) {
			if (v.GetType() == V::Text) {
				canonical = v;
			} else {
				double x = 0;
				if (!Number(v, x)) return Fail(error, "invalid parcel text/number: " + p.name);
				char buf[40];
				std::snprintf(buf, sizeof(buf), "%.17g", x);
				canonical = V::String(buf);
			}
		} else {
			if (v.GetType() != V::Text ||
			    std::find(p.values.begin(), p.values.end(), v.GetText()) == p.values.end())
				return Fail(error, "invalid parcel enum: " + p.name);
			canonical = v;
		}
		all.emplace_back(p.name, canonical);
		if (p.keyed && !(p.name == "emission_rate" && canonical.GetFloat() == 0) &&
		    !(p.name == "emission_start" && canonical.GetFloat() == 0) &&
		    !(p.name == "emission_end" && canonical.GetFloat() == 0) &&
		    !(p.name == "target_species" && canonical.GetText() == "native") &&
		    !(p.name == "fire_coupled" && !canonical.GetBoolean()) &&
		    !(p.name == "liquid_coupled" && !canonical.GetBoolean()) &&
		    !(p.name == "surface_coupled" && !canonical.GetBoolean()) &&
		    !(p.name == "bed_plane_z" && canonical.GetText().empty()) &&
		    !(p.name == "liquid_floor_z" && canonical.GetText().empty()))
			effective.emplace_back(p.name, canonical);
	}
	if (const auto* emitter = authored.Find("emitter_input")) {
		if (emitter->GetType() != V::Text || emitter->GetText().empty())
			return Fail(error, "emitter_input must name a scene object");
		c.emitterName = emitter->GetText();
		effective.emplace_back("emitter_input", *emitter);
	}
	const V values = V::MapValue(all);
	auto real = [&](const char* name) { return values.Find(name)->GetFloat(); };
	auto count = [&](const char* name) { return values.Find(name)->GetIntegerArgument(); };
	auto vector = [&](const char* name) {
		Vec3 result{};
		for (unsigned a = 0; a < 3; ++a)
			result[a] = values.Find(name)->GetArray()[a].GetFloat();
		return result;
	};
	if (!FindSubstance(values.Find("substance")->GetText(), c.substance, error)) return false;
	c.targetSpecies = values.Find("target_species")->GetText();
	if (!c.substance.RouteFuelVapor(c.targetSpecies, error)) return false;
	c.frames = count("frames");
	c.count = count("parcel_count");
	c.substeps = count("substeps");
	c.workers = static_cast<unsigned>(count("workers"));
	c.producerTag = static_cast<std::uint8_t>(count("producer_tag"));
	c.frameRate = real("frame_rate");
	c.interval = 1 / c.frameRate;
	c.radius = real("radius");
	c.multiplicity = real("multiplicity");
	c.temperature = real("temperature");
	c.liquidFraction = real("liquid_fraction");
	c.emissionRate = real("emission_rate");
	c.emissionStart = real("emission_start");
	c.emissionEnd = real("emission_end");
	if (c.emissionEnd > 0 && c.emissionEnd < c.emissionStart)
		return Fail(error, "parcel emission_end must be >= emission_start");
	if (c.emissionRate > 0 && (!c.outputHz.Set(c.frameRate) || !c.emissionHz.Set(c.emissionRate)))
		return Fail(error, "cannot represent parcel rates as round-trip decimals");
	// Burnt-out entries retain their stable IDs, so budget the entire run.
	const double runEnd = c.OutputTime(c.frames - 1);
	const double windowEnd = c.emissionEnd > 0 ? std::min(runEnd, c.emissionEnd) : runEnd;
	const double activeSpan = std::max(0.0, windowEnd - c.emissionStart);
	const double births = std::ceil(activeSpan * c.emissionRate) +
	                      ((c.emissionStart > 0 || c.emissionEnd > 0) && c.emissionRate > 0 ? 1.0 : 0.0);
	if (!(births >= 0 && births <= std::numeric_limits<std::uint32_t>::max() - c.count))
		return Fail(error, "parcel emission exceeds the 32-bit deposition index space");
	c.maximumCount = c.count + static_cast<std::uint64_t>(births);
	c.position = vector("position");
	c.velocity = vector("velocity");
	c.grid.origin = vector("grid_origin");
	c.grid.cellWidth = real("cell_width");
	c.grid.dimensions = {{static_cast<std::uint32_t>(count("grid_nx")),
	                      static_cast<std::uint32_t>(count("grid_ny")),
	                      static_cast<std::uint32_t>(count("grid_nz"))}};
	if (!AdmitGrid(c, c.grid.dimensions, error)) return false;
	c.ambient.temperature = real("ambient_temperature");
	c.ambient.density = real("ambient_density");
	c.ambient.molarMass = real("ambient_molar_mass");
	c.ambient.vaporMassFraction = real("ambient_vapor_fraction");
	c.ambient.velocity = vector("ambient_velocity");
	c.ambient.gravity = vector("gravity");
	c.ambient.viscosity = real("ambient_viscosity");
	c.ambient.conductivity = real("ambient_conductivity");
	c.carrierCp = real("ambient_cp");
	c.ambient.diffusivity = real("ambient_diffusivity");
	c.ambient.radiationG = real("radiation_G");
	c.ambient.pressure = real("pressure");
	c.fireCoupled = values.Find("fire_coupled")->GetBoolean();
	c.liquidCoupled = values.Find("liquid_coupled")->GetBoolean();
	c.surfaceCoupled = values.Find("surface_coupled")->GetBoolean();
	if (c.liquidCoupled) {
		constexpr std::uint64_t kBreakupHeadroom = 65536ULL;
		if (c.maximumCount > std::numeric_limits<std::uint32_t>::max() - kBreakupHeadroom)
			return Fail(error, "parcel liquid_coupled headroom exceeds 32-bit index space");
		c.maximumCount += kBreakupHeadroom;
		if (!AdmitGrid(c, c.grid.dimensions, error)) return false;
	}
	if (const auto* bedZ = values.Find("bed_plane_z"); bedZ && bedZ->GetType() == V::Text && !bedZ->GetText().empty()) {
		char* end = nullptr;
		const double zVal = std::strtod(bedZ->GetText().c_str(), &end);
		if (!end || *end != '\0' || !std::isfinite(zVal) || std::fabs(zVal) > 1e12)
			return Fail(error, "invalid bed_plane_z value");
		c.hasBedPlane = true;
		c.bedPlaneZ = zVal;
	}
	if (const auto* liqZ = values.Find("liquid_floor_z"); liqZ && liqZ->GetType() == V::Text && !liqZ->GetText().empty()) {
		char* end = nullptr;
		const double zVal = std::strtod(liqZ->GetText().c_str(), &end);
		if (!end || *end != '\0' || !std::isfinite(zVal) || std::fabs(zVal) > 1e12)
			return Fail(error, "invalid liquid_floor_z value");
		if (!c.liquidCoupled) return Fail(error, "liquid_floor_z requires liquid_coupled TRUE");
		c.hasLiquidFloor = true;
		c.liquidFloorZ = zVal;
	}
	c.headFloor = real("head_floor");
	if (c.fireCoupled && !authored.Find("head_floor")) {
		c.headFloor = 300.0;
		for (auto& entry : effective)
			if (entry.first == "head_floor") entry.second = V::Float(300.0);
	}
	if (c.fireCoupled && !(c.ambient.molarMass >= 16.0 && c.ambient.molarMass <= 45.0))
		return Fail(error, "fire_coupled parcels require ambient_molar_mass in [16, 45] kg/kmol");
	if (c.ambient.pressure != c.substance.referencePressure)
		return Fail(
		    error,
		    "parcel pressure must equal the substance reference pressure; variable-pressure boiling is not implemented");
	if (c.substance.hasVaporPhase && c.temperature > c.substance.boilingTemperature)
		return Fail(error, "initial volatile parcel temperature exceeds its boiling plateau");
	if (!std::isfinite(c.OutputTime(c.frames - 1)) || c.interval / static_cast<double>(c.substeps) <= 0)
		return Fail(error, "parcel time support is not finite");
	for (unsigned a = 0; a < 3; ++a) {
		const double edge = c.grid.origin[a] + c.grid.cellWidth * static_cast<double>(c.grid.dimensions[a]);
		if (!std::isfinite(edge) || std::fabs(c.position[a]) > 1e12 || std::fabs(c.velocity[a]) > 1e6 ||
		    std::fabs(c.ambient.gravity[a]) > 1e6 || std::fabs(c.ambient.velocity[a]) > 1e6)
			return Fail(error, "parcel world coordinate or kinematic input exceeds supported bounds");
	}
	const double y = c.substance.hasVaporPhase ? c.ambient.vaporMassFraction : 0;
	if (!c.substance.hasVaporPhase && c.ambient.vaporMassFraction != 0)
		return Fail(error, "inert parcels have no vapor fraction");
	c.ambient.cp = (1 - y) * c.carrierCp + y * c.substance.VaporCp(c.ambient.temperature);
	c.ambient.carrierMolarMass = CarrierMolarMass(
	    c.ambient.molarMass, y, c.substance.molarMass, 28.97,
	    c.fireCoupled ? 16.0 : 2.0, c.fireCoupled ? 45.0 : 200.0);
	c.effective = V::MapValue(effective);
	return MakeCacheKey(ParcelSolverId, "1", c.effective, {}, c.key, error);
}
struct BedLedgerCell {
	double mass = 0, enthalpy = 0;
	Vec3 momentum{};
};
struct State {
	GridDomain domain;
	ParcelState parcels;
	std::vector<CellShadow> cells;
	std::vector<CellLedger> ledger, outputLedger;
	std::vector<BedLedgerCell> bedLedger;
	double time = 0, macroStart = 0, macroEnd = 0, segmentStart = 0, segmentEnd = 0;
	std::uint64_t next = 0, segmentCount = 0, segmentIndex = 0;
	bool macroActive = false, finished = false;
	Bytes lastSources, lastBedDeposition;
	// Phase 4: liquid.mac bridge state (liquid_coupled).
	bool liquidBound = false;
	GridDomain liquidDomain;
	std::vector<float> liquidPhi;
	std::vector<float> liquidPuddleFlag;
	std::vector<double> liquidDepMass;
	std::vector<double> liquidDepEnthalpy;
	std::array<std::vector<double>, 3> liquidDepMomentum;
	Bytes lastLiquidDeposition;
	double lastConsumedBreakupTime = -1.0;
	bool hasHeldBreakup = false;
	double heldBreakupOfferTime = -1.0;
	std::vector<Parcel> heldBreakupParcels;
	// Phase 4: surface_state / surface_deposition state (surface_coupled).
	bool surfaceBound = false;
	std::string surfaceTopology;
	std::uint32_t surfaceVertexCount = 0;
	std::vector<double> surfacePositions;
	std::vector<double> surfaceVelocities;
	std::vector<std::uint32_t> surfaceIndices;
	Vec3 surfaceAabbMin{};
	Vec3 surfaceAabbMax{};
	std::vector<double> surfaceDepMass;
	std::vector<double> surfaceDepEnthalpy;
	std::array<std::vector<double>, 3> surfaceDepMomentum;
	Bytes lastSurfaceDeposition;
};
class ParcelSolver final : public ISimulationSolver {
  public:
	bool Configure(const V&, const ISceneInputs&, SolverDescription&, std::string&) override;
	bool Start(std::string&) override;
	bool Advance(const AdvanceRequest&, IFrameSink&, IPortExchange*, IProgress*, AdvanceResult&,
	             std::string&) override;
	bool Checkpoint(Bytes&, std::string&) override;
	bool Restore(const Bytes&, std::string&) override;
	SolverPosition Position() const override
	{
		return {s_.time, static_cast<std::int64_t>(s_.next), s_.finished};
	}
	void RequestStop() override
	{
		stop_.store(true);
	}
	bool SaveState(std::shared_ptr<const SolverStateToken>&, std::string&) override;
	bool RestoreState(const SolverStateToken&, std::string&) override;

  private:
	struct Token : SolverStateToken {
		const ParcelSolver* owner = nullptr;
		std::uint64_t revision = 0;
		State state;
	};
	bool Emit(ParcelState&, double, std::string&) const;
	bool SpawnBreakupParcels(const std::vector<Parcel>&, std::string&);
	bool BindMedium(IPortExchange*, GridFrame&, std::string&);
	bool BindLiquid(IPortExchange*, std::string&);
	bool BindSurface(IPortExchange*, std::string&);
	bool AcceptBreakupParcels(IPortExchange*, std::string&);
	bool BeginMacro(double, IPortExchange*, std::string&);
	bool BuildSources(Bytes&, double, const std::vector<CellLedger>&, const GridDomain&, std::string&) const;
	bool BuildBedDeposition(Bytes&, double, const std::vector<BedLedgerCell>&, const GridDomain&, std::string&) const;
	bool BuildLiquidDeposition(Bytes&, double, const std::vector<double>&, const std::vector<double>&,
	                           const std::array<std::vector<double>, 3>&, const GridDomain&, std::string&) const;
	bool BuildSurfaceDeposition(Bytes&, double, const std::string&, std::uint32_t, const std::vector<double>&,
	                            const std::vector<double>&, const std::array<std::vector<double>, 3>&,
	                            std::string&) const;
	bool Publish(IFrameSink&, AdvanceResult&, std::string&);
	bool Offer(IPortExchange*, std::string&);
	bool Done(AdvanceResult& r, AdvanceResult::Status status)
	{
		r.position = Position();
		r.status = status;
		return true;
	}
	Config c_;
	State s_;
	bool configured_ = false, started_ = false;
	std::uint64_t revision_ = 0;
	std::atomic<bool> stop_{false};
};

bool ParcelSolver::Configure(const V& parameters, const ISceneInputs& inputs, SolverDescription& description,
                             std::string& error)
{
	configured_ = started_ = false;
	++revision_;
	stop_.store(false);
	s_ = State{};
	Config candidate;
	if (!ConfigureValues(parameters, candidate, error)) return false;
	if (!candidate.emitterName.empty()) {
		std::string hash, codec;
		std::shared_ptr<const Bytes> bytes;
		if (!inputs.Identity(candidate.emitterName, hash, error) ||
		    !inputs.Sample(candidate.emitterName, 0, bytes, codec, error))
			return false;
		if (!bytes || (codec != "mesh.v1" && codec != "mesh.v2"))
			return Fail(error, "parcel emitter requires a mesh input");
		auto resolver = [&inputs](const std::string& digest, std::size_t budget,
		                          std::shared_ptr<const Bytes>& payload, std::string& detail) {
			return inputs.ResolveStatic(digest, budget, payload, detail);
		};
		if (!DecodeMesh(*bytes, SimulationGridCodecBudget(), resolver, candidate.emitterMesh, error)) return false;
		const auto& mesh = candidate.emitterMesh;
		if (mesh.positionUnits != "m" || (!mesh.velocities.empty() && mesh.velocityUnits != "m/s"))
			return Fail(error, "parcel emitter mesh must use metres and metres per second");
		double total = 0;
		for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
			Vec3 a{}, b{};
			for (unsigned axis = 0; axis < 3; ++axis) {
				const double origin = FromF32(mesh.positions[3 * mesh.indices[i] + axis]);
				a[axis] = FromF32(mesh.positions[3 * mesh.indices[i + 1] + axis]) - origin;
				b[axis] = FromF32(mesh.positions[3 * mesh.indices[i + 2] + axis]) - origin;
			}
			const Vec3 cross{{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}};
			const double area = 0.5 * std::hypot(cross[0], cross[1], cross[2]);
			if (!std::isfinite(area)) return Fail(error, "parcel emitter triangle area is not finite");
			total += area;
			candidate.emitterArea.push_back(total);
		}
		if (!(total > 0) || !std::isfinite(total))
			return Fail(error, "parcel emitter must have finite nonzero surface area");
		if (!MakeCacheKey(ParcelSolverId, "1", candidate.effective, {{candidate.emitterName, hash}}, candidate.key,
		                  error))
			return false;
	}
	SolverDescription d;
	d.solverId = ParcelSolverId;
	d.version = "1";
	d.effectiveParameters = candidate.effective;
	d.cache.count = candidate.frames;
	d.cache.interval = candidate.interval;
	d.cache.outputs = {{"continuum_sources", "grid.v1", {}},
	                   {"parcels",
	                    "points.v1",
	                    {{"position", "m", "f32x3"}, {"radius", "m", "f32"}, {"velocity", "m/s", "f32x3"}}}};
	auto source = ContinuumSourcesPort();
	source.output = "continuum_sources";
	for (const char* mass : {"mass_rate_fuel", "mass_rate_h2o"})
		for (unsigned a = 0; a < 3; ++a)
			if (candidate.ambient.gravity[a] != 0)
				source.doseTransfers.push_back(
				    {mass, std::string("momentum_rate_") + "xyz"[a], 0, 0, candidate.ambient.gravity[a]});
	for (const auto& channel : source.channels)
		d.cache.outputs[0].channels.push_back(
		    {channel.name, channel.units, channel.components == 3 ? "f32x3" : "f32"});
	d.ports = {MediumStatePort(), source};
	if (candidate.hasBedPlane) {
		auto bed = BedDepositionPort(true, candidate.substance.id);
		for (unsigned a = 0; a < 3; ++a)
			if (candidate.ambient.gravity[a] != 0)
				bed.doseTransfers.push_back({"mass_rate", "momentum_rate", 0, static_cast<std::uint8_t>(a),
				                             candidate.ambient.gravity[a]});
		d.ports.push_back(std::move(bed));
	}
	if (candidate.liquidCoupled) {
		d.ports.push_back(LiquidStatePort(false));
		d.ports.push_back(BreakupParcelsPort(false));
		d.ports.push_back(LiquidDepositionPort(true));
	}
	if (candidate.surfaceCoupled) {
		PortDeclaration surf{"surface_state", "surface", "m", "mesh.v2", false, "",
		                     {{"normal", "normal", "1", 3},
		                      {"position", "position", "m", 3},
		                      {"velocity", "velocity", "m/s", 3}},
		                     ""};
		surf.startOfStep = true;
		d.ports.push_back(std::move(surf));
		d.ports.push_back(SurfaceDepositionPort(true));
	}
	if (!candidate.emitterName.empty()) d.inputs = {candidate.emitterName};
	auto& cap = d.capabilities;
	cap.backends = {{"cpu", BackendStatus::Experimental, true, "Deterministic Phase 1 parcel solver"}};
	cap.backend = "cpu";
	cap.deterministic = cap.resumable = cap.externalMacroStep = cap.rollback = cap.threadCountInvariant = true;
	cap.interactive = candidate.maximumCount <= 10000 && candidate.Cells() <= 4096;
	cap.modes = {"bake"};
	cap.earnableFidelity = {"preview"};
	cap.fidelityLimit =
	    "Phase 1 standalone parcel/continuum exchange; no qualified coupled fire evidence or scene surface deposition";
	cap.initialOfferUsesInputs = true;
	cap.memoryEstimate =
	    candidate.maximumCount * ParticleBytes + candidate.Cells() * (CachedCellBytes + CoupledCellBytes);
	d.evidence.fidelity = "preview";
	V::Members record = {{"format", V::String("dispersed.parcels.record.v1")},
	                     {"substance", V::String(candidate.substance.id)},
	                     {"vapor_species", V::String(candidate.substance.vaporSpeciesId)},
	                     {"density", V::Float(candidate.substance.density)}};
	if (!candidate.substance.routedVaporThermo.empty()) {
		record.emplace_back("target_species", V::String(candidate.targetSpecies));
		record.emplace_back("qualification", V::String("preview_only"));
		cap.fidelityLimit = "preview_only: surrogate fuel modeled with target vapor sensible enthalpy";
	}
	if (!RISECBOR64::Encode(V::MapValue(record), d.cache.physicalRecords, &error)) return false;
	c_ = std::move(candidate);
	configured_ = true;
	description = std::move(d);
	return true;
}
bool ParcelSolver::Emit(ParcelState& parcels, double offset, std::string& error) const
{
	Parcel p;
	p.position = c_.position;
	p.velocity = c_.velocity;
	p.multiplicity = c_.multiplicity;
	p.mass = (4.0 / 3) * Pi * c_.substance.density * c_.radius * c_.radius * c_.radius;
	p.specificEnthalpy = c_.substance.CondensedEnthalpy(c_.temperature, c_.liquidFraction);
	const auto i = parcels.Size() - parcels.breakupBirthCount;
	Parcel initial = p;
	if (!c_.emitterArea.empty()) {
		// Counter-based draws make placement independent of thread scheduling and replay.
		auto unit = [](std::uint64_t counter) {
			counter += 0x9e3779b97f4a7c15ULL;
			counter = (counter ^ (counter >> 30)) * 0xbf58476d1ce4e5b9ULL;
			counter = (counter ^ (counter >> 27)) * 0x94d049bb133111ebULL;
			counter ^= counter >> 31;
			return static_cast<double>(counter >> 11) * 0x1p-53;
		};
		const double draw = unit(3 * i) * c_.emitterArea.back();
		const auto found = std::upper_bound(c_.emitterArea.begin(), c_.emitterArea.end(), draw);
		const std::size_t triangle = std::min<std::size_t>(static_cast<std::size_t>(found - c_.emitterArea.begin()),
		                                                   c_.emitterArea.size() - 1);
		const double u = std::sqrt(unit(3 * i + 1)), v = unit(3 * i + 2);
		const std::array<double, 3> weight{{1 - u, u * (1 - v), u * v}};
		for (unsigned axis = 0; axis < 3; ++axis)
			for (unsigned vertex = 0; vertex < 3; ++vertex) {
				const auto index = 3 * c_.emitterMesh.indices[3 * triangle + vertex] + axis;
				initial.position[axis] += weight[vertex] * FromF32(c_.emitterMesh.positions[index]);
				if (!c_.emitterMesh.velocities.empty())
					initial.velocity[axis] += weight[vertex] * FromF32(c_.emitterMesh.velocities[index]);
			}
	}
	if (!parcels.Append(initial, error)) return false;
	if (offset > 0) {
		parcels.macroStartMass.push_back(initial.mass);
		for (auto& axis : parcels.macroGravityImpulse)
			axis.push_back(0);
		parcels.macroBirthOffset.resize(parcels.Size());
		parcels.macroBirthOffset.back() = offset;
	}
	return true;
}

bool ParcelSolver::SpawnBreakupParcels(const std::vector<Parcel>& incoming, std::string& error)
{
	if (incoming.empty()) return true;
	if (s_.parcels.Size() + incoming.size() > c_.maximumCount)
		return Fail(error, "breakup_parcels exceed parcel population budget");
	for (const Parcel& bp : incoming) {
		if (!s_.parcels.Append(bp, error)) return false;
		++s_.parcels.breakupBirthCount;
	}
	return true;
}

bool ParcelSolver::Start(std::string& error)
{
	started_ = false;
	if (!configured_) return Fail(error, "configure parcels before Start");
	State candidate;
	candidate.parcels.producerTag = c_.producerTag;
	for (std::uint64_t i = 0; i < c_.count; ++i)
		if (!Emit(candidate.parcels, 0, error)) return false;
	candidate.domain = c_.grid;
	candidate.outputLedger.resize(c_.Cells());
	s_ = std::move(candidate);
	if (!BuildSources(s_.lastSources, 0, s_.ledger, s_.domain, error)) return false;
	if (c_.hasBedPlane && !BuildBedDeposition(s_.lastBedDeposition, 0, s_.bedLedger, s_.domain, error)) return false;
	if (c_.liquidCoupled) {
		s_.liquidDomain = c_.grid;
		if (!BuildLiquidDeposition(s_.lastLiquidDeposition, 0, {}, {}, {}, s_.liquidDomain, error)) return false;
	}
	started_ = true;
	return true;
}

namespace {
void SegmentTriangleClosestOrHit(const Vec3& p0, const Vec3& p1, double radius,
                                 const double* a, const double* b, const double* c,
                                 bool& hit, double& tOut, std::array<double, 3>& wOut)
{
	hit = false;
	const double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
	const double e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
	const double d[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
	const double h[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
	const double det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
	auto normalizeWeights = [](double u, double v) -> std::array<double, 3> {
		double w0 = std::max(0.0, 1.0 - u - v);
		double w1 = std::max(0.0, u);
		double w2 = std::max(0.0, v);
		const double s = w0 + w1 + w2;
		if (s > 0.0) { w0 /= s; w1 /= s; w2 /= s; }
		else { w0 = 1.0; w1 = w2 = 0.0; }
		return {{w0, w1, w2}};
	};
	if (std::fabs(det) > 1e-18) {
		const double invDet = 1.0 / det;
		const double s[3] = {p0[0] - a[0], p0[1] - a[1], p0[2] - a[2]};
		const double u = invDet * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
		if (u >= -1e-7 && u <= 1.0 + 1e-7) {
			const double q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
			const double v = invDet * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
			if (v >= -1e-7 && u + v <= 1.0 + 1e-7) {
				const double t = invDet * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
				if (t >= -1e-9 && t <= 1.0 + 1e-9) {
					hit = true;
					tOut = std::clamp(t, 0.0, 1.0);
					wOut = normalizeWeights(u, v);
					return;
				}
			}
		}
	}
	// Fallback: point-to-triangle proximity check at p1 within max(radius, 1e-4).
	const double tol = std::max(radius, 1e-4);
	const double ap[3] = {p1[0] - a[0], p1[1] - a[1], p1[2] - a[2]};
	const double d1 = e1[0] * ap[0] + e1[1] * ap[1] + e1[2] * ap[2];
	const double d2 = e2[0] * ap[0] + e2[1] * ap[1] + e2[2] * ap[2];
	double w0 = 0.0, w1 = 0.0, w2 = 0.0;
	if (d1 <= 0.0 && d2 <= 0.0) {
		w0 = 1.0;
	} else {
		const double bp[3] = {p1[0] - b[0], p1[1] - b[1], p1[2] - b[2]};
		const double d3 = e1[0] * bp[0] + e1[1] * bp[1] + e1[2] * bp[2];
		const double d4 = e2[0] * bp[0] + e2[1] * bp[1] + e2[2] * bp[2];
		if (d3 >= 0.0 && d4 <= d3) {
			w1 = 1.0;
		} else {
			const double vc = d1 * d4 - d3 * d2;
			if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
				const double denomE = d1 - d3;
				const double v = denomE > 0.0 ? (d1 / denomE) : 0.0;
				w0 = 1.0 - v;
				w1 = v;
			} else {
				const double cp[3] = {p1[0] - c[0], p1[1] - c[1], p1[2] - c[2]};
				const double d5 = e1[0] * cp[0] + e1[1] * cp[1] + e1[2] * cp[2];
				const double d6 = e2[0] * cp[0] + e2[1] * cp[1] + e2[2] * cp[2];
				if (d6 >= 0.0 && d5 <= d6) {
					w2 = 1.0;
				} else {
					const double vb = d5 * d2 - d1 * d6;
					if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
						const double denomE = d2 - d6;
						const double w = denomE > 0.0 ? (d2 / denomE) : 0.0;
						w0 = 1.0 - w;
						w2 = w;
					} else {
						const double va = d3 * d6 - d5 * d4;
						if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
							const double denomE = (d4 - d3) + (d5 - d6);
							const double w = denomE > 0.0 ? ((d4 - d3) / denomE) : 0.0;
							w1 = 1.0 - w;
							w2 = w;
						} else {
							const double sumV = va + vb + vc;
							if (sumV > 0.0) {
								const double denom = 1.0 / sumV;
								w1 = vb * denom;
								w2 = vc * denom;
								w0 = 1.0 - w1 - w2;
							} else {
								w0 = 1.0;
							}
						}
					}
				}
			}
		}
	}
	double dist2 = 0.0;
	for (int k = 0; k < 3; ++k) {
		const double qk = w0 * a[k] + w1 * b[k] + w2 * c[k];
		const double dk = p1[static_cast<unsigned>(k)] - qk;
		dist2 += dk * dk;
	}
	if (dist2 <= tol * tol) {
		hit = true;
		tOut = 1.0;
		const double s = w0 + w1 + w2;
		wOut = s > 0.0 ? std::array<double, 3>{{w0 / s, w1 / s, w2 / s}} : std::array<double, 3>{{1.0, 0.0, 0.0}};
	}
}
} // namespace

bool ParcelSolver::BuildLiquidDeposition(Bytes& bytes, double duration, const std::vector<double>& mass,
                                         const std::vector<double>& enthalpy,
                                         const std::array<std::vector<double>, 3>& momentum,
                                         const GridDomain& domain, std::string& error) const
{
	GridFrame frame;
	const auto declaration = LiquidDepositionPort(true);
	const std::size_t cells = domain.Cells();
	for (const auto& pc : declaration.channels) {
		GridChannel ch;
		ch.name = pc.name;
		ch.units = pc.units;
		ch.components = pc.components;
		ch.dimensions = domain.dimensions;
		ch.indexToWorld = domain.Transform();
		ch.origin = domain.indexOrigin;
		if (duration > 0.0 && mass.size() == cells) {
			GridBlock block;
			block.origin = ch.origin;
			block.dimensions = ch.dimensions;
			block.active.assign((cells + 7) / 8, 255);
			if (cells % 8) block.active.back() = static_cast<std::uint8_t>((1u << (cells % 8)) - 1);
			block.values.reserve(cells * pc.components);
			bool nonzero = false;
			for (std::size_t i = 0; i < cells; ++i) {
				if (pc.components == 3) {
					for (unsigned a = 0; a < 3; ++a) {
						const double v = momentum[a][i] / duration;
						if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
							return Fail(error, "parcel liquid_deposition momentum overflows binary32");
						const auto w = F32(v);
						block.values.push_back(w);
						nonzero = nonzero || w != 0;
					}
				} else {
					const double v = (pc.name == "mass_rate" ? mass[i] : enthalpy[i]) / duration;
					if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
						return Fail(error, "parcel liquid_deposition overflows binary32");
					const auto w = F32(v);
					block.values.push_back(w);
					nonzero = nonzero || w != 0;
				}
			}
			if (nonzero) ch.blocks.push_back(std::move(block));
		}
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame, SimulationGridCodecBudget(), bytes, error);
}

bool ParcelSolver::BuildSurfaceDeposition(Bytes& bytes, double duration, const std::string& topology,
                                          std::uint32_t vertexCount, const std::vector<double>& mass,
                                          const std::vector<double>& enthalpy,
                                          const std::array<std::vector<double>, 3>& momentum,
                                          std::string& error) const
{
	FieldFrame frame;
	frame.domain = topology;
	frame.count = vertexCount;
	const auto declaration = SurfaceDepositionPort(true);
	for (const auto& pc : declaration.channels) {
		FieldChannel ch;
		ch.name = pc.name;
		ch.units = pc.units;
		ch.components = pc.components;
		ch.values.assign(std::size_t(vertexCount) * pc.components, 0u);
		if (duration > 0.0 && mass.size() == vertexCount) {
			for (std::uint32_t i = 0; i < vertexCount; ++i) {
				if (pc.components == 3) {
					for (unsigned a = 0; a < 3; ++a) {
						const double v = momentum[a][i] / duration;
						if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
							return Fail(error, "parcel surface_deposition momentum overflows binary32");
						ch.values[3u * i + a] = F32(v);
					}
				} else {
					const double v = (pc.name == "mass_rate" ? mass[i] : enthalpy[i]) / duration;
					if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
						return Fail(error, "parcel surface_deposition overflows binary32");
					ch.values[i] = F32(v);
				}
			}
		}
		frame.channels.push_back(std::move(ch));
	}
	return EncodeField(frame, SimulationGridCodecBudget(), bytes, error);
}

bool ParcelSolver::BuildBedDeposition(Bytes& bytes, double duration, const std::vector<BedLedgerCell>& ledger,
                                      const GridDomain& domain, std::string& error) const
{
	GridFrame frame;
	const auto declaration = BedDepositionPort(true);
	const std::uint32_t nx = domain.dimensions[0], ny = domain.dimensions[1];
	const std::size_t faces = std::size_t(nx) * ny;
	for (const auto& pc : declaration.channels) {
		GridChannel ch;
		ch.name = pc.name;
		ch.units = pc.units;
		ch.components = pc.components;
		ch.dimensions = {{nx, ny, 1u}};
		ch.indexToWorld = domain.Transform();
		ch.origin = {{domain.indexOrigin[0], domain.indexOrigin[1], 0}};
		if (duration > 0 && ledger.size() == faces) {
			GridBlock block;
			block.origin = ch.origin;
			block.dimensions = ch.dimensions;
			block.active.assign((faces + 7) / 8, 255);
			if (faces % 8) block.active.back() = static_cast<std::uint8_t>((1u << (faces % 8)) - 1);
			block.values.reserve(faces * pc.components);
			bool nonzero = false;
			for (const auto& l : ledger) {
				if (pc.components == 3) {
					for (unsigned a = 0; a < 3; ++a) {
						const double v = l.momentum[a] / duration;
						if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
							return Fail(error, "parcel bed momentum deposition overflows binary32");
						const auto w = F32(v);
						block.values.push_back(w);
						nonzero = nonzero || w != 0;
					}
				} else {
					const double v = (pc.name == "mass_rate" ? l.mass : l.enthalpy) / duration;
					if (!std::isfinite(v) || std::fabs(v) > std::numeric_limits<float>::max())
						return Fail(error, "parcel bed deposition overflows binary32");
					const auto w = F32(v);
					block.values.push_back(w);
					nonzero = nonzero || w != 0;
				}
			}
			if (nonzero) ch.blocks.push_back(std::move(block));
		}
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame, SimulationGridCodecBudget(), bytes, error);
}

bool ParcelSolver::BuildSources(Bytes& bytes, double duration, const std::vector<CellLedger>& ledger,
                                const GridDomain& domain, std::string& error) const
{
	GridFrame frame;
	const auto declaration = ContinuumSourcesPort();
	for (const auto& pc : declaration.channels) {
		GridChannel ch;
		ch.name = pc.name;
		ch.units = pc.units;
		ch.components = pc.components;
		ch.dimensions = domain.dimensions;
		ch.indexToWorld = domain.Transform();
		ch.origin = domain.indexOrigin;
		if (duration > 0 && !ledger.empty()) {
			GridBlock block;
			block.origin = ch.origin;
			block.dimensions = ch.dimensions;
			block.active.assign((domain.Cells() + 7) / 8, 255);
			if (domain.Cells() % 8)
				block.active.back() = static_cast<std::uint8_t>((1u << (domain.Cells() % 8)) - 1);
			block.values.reserve(domain.Cells());
			bool nonzero = false;
			for (const auto& l : ledger) {
				double value = 0;
				if (pc.name == "enthalpy_rate")
					value = l.enthalpy;
				else if (pc.name == "mass_rate_fuel" && c_.substance.vaporSpeciesId != "H2O")
					value = l.mass;
				else if (pc.name == "mass_rate_h2o" && c_.substance.vaporSpeciesId == "H2O")
					value = l.mass;
				else if (pc.name == "momentum_rate_x")
					value = l.momentum[0];
				else if (pc.name == "momentum_rate_y")
					value = l.momentum[1];
				else if (pc.name == "momentum_rate_z")
					value = l.momentum[2];
				else if (pc.name == "spray_kappa_abs")
					value = l.absorption;
				else if (pc.name == "spray_rad_emit")
					value = l.radiationEmission;
				else if (pc.name == "spray_rad_net_rate")
					value = l.radiationNet;
				value /= duration;
				if (!std::isfinite(value) || std::fabs(value) > std::numeric_limits<float>::max())
					return Fail(error, "parcel source cannot be represented as binary32");
				const auto word = F32(value);
				block.values.push_back(word);
				nonzero = nonzero || word != 0;
			}
			if (nonzero) ch.blocks.push_back(std::move(block));
		}
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame, SimulationGridCodecBudget(), bytes, error);
}

bool ParcelSolver::BindMedium(IPortExchange* ports, GridFrame& frame, std::string& error)
{
	GridDomain domain = c_.grid;
	if (ports) {
		std::shared_ptr<const Bytes> bytes;
		const auto status = ports->Accept("medium_state", s_.time, bytes, error);
		if (status == PortStatus::Failed) return false;
		if (status == PortStatus::Ready) {
			if (!bytes) return Fail(error, "medium_state offered a null payload");
			if (!DecodeGrid(*bytes, SimulationGridCodecBudget(), frame, error) ||
			    !ExchangeDomain(frame, MediumStatePort(), c_, domain, error))
				return false;
		}
	}
	if (domain.dimensions != s_.domain.dimensions || domain.indexOrigin != s_.domain.indexOrigin ||
	    domain.Transform() != s_.domain.Transform()) {
		// The old offer is already in the host. Seed the new layout with a
		// zero offer so even a checkpoint inside the first substep contains
		// the exact inverse's inputs, without changing the checkpoint format.
		s_.domain = domain;
		if (!BuildSources(s_.lastSources, 0, {}, s_.domain, error)) return false;
		if (c_.hasBedPlane && !BuildBedDeposition(s_.lastBedDeposition, 0, {}, s_.domain, error)) return false;
	}
	return true;
}

bool ParcelSolver::BindLiquid(IPortExchange* ports, std::string& error)
{
	if (!c_.liquidCoupled || !ports) return true;
	std::shared_ptr<const Bytes> bytes;
	std::string why;
	const auto status = ports->Accept("liquid_state", s_.time, bytes, why);
	if (status == PortStatus::Unbound || status == PortStatus::Unavailable) return true;
	if (status == PortStatus::Failed || !bytes)
		return Fail(error, "liquid_state accept failed" + (why.empty() ? std::string() : ": " + why));
	GridFrame frame;
	GridDomain domain;
	if (!DecodeGrid(*bytes, SimulationGridCodecBudget(), frame, error) ||
	    !ExchangeDomain(frame, LiquidStatePort(false), c_, domain, error))
		return false;
	const std::size_t cells = domain.Cells();
	s_.liquidPhi.assign(cells, 1.0f);
	s_.liquidPuddleFlag.assign(cells, 0.0f);
	for (const auto& ch : frame.channels) {
		if (ch.name != "phi" && ch.name != "puddle_flag") continue;
		const bool isPhi = (ch.name == "phi");
		std::vector<float>& dst = isPhi ? s_.liquidPhi : s_.liquidPuddleFlag;
		if (!ch.background.empty()) {
			const float bg = static_cast<float>(FromF32(ch.background[0]));
			if (!std::isfinite(bg)) return Fail(error, "nonfinite liquid_state background");
			std::fill(dst.begin(), dst.end(), bg);
		}
		for (const auto& b : ch.blocks) {
			for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
				for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
					for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
						const std::size_t local =
						    x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
						const bool active =
						    b.constant ? b.active[0] != 0 : (b.active[local / 8] & (1u << (local % 8))) != 0;
						const auto* tuple = active ? b.values.data() + (b.constant ? 0 : local * ch.components)
						                           : ch.background.data();
						const float v = static_cast<float>(FromF32(tuple[0]));
						if (!std::isfinite(v)) return Fail(error, "nonfinite liquid_state sample");
						const auto ox = static_cast<std::size_t>(std::int64_t(b.origin[0]) - ch.origin[0]);
						const auto oy = static_cast<std::size_t>(std::int64_t(b.origin[1]) - ch.origin[1]);
						const auto oz = static_cast<std::size_t>(std::int64_t(b.origin[2]) - ch.origin[2]);
						const std::size_t cell =
						    ox + x + domain.dimensions[0] * (oy + y + std::size_t(domain.dimensions[1]) * (oz + z));
						dst[cell] = v;
					}
		}
	}
	if (!s_.liquidBound || domain.dimensions != s_.liquidDomain.dimensions ||
	    domain.indexOrigin != s_.liquidDomain.indexOrigin || domain.Transform() != s_.liquidDomain.Transform()) {
		s_.liquidDomain = domain;
		s_.liquidBound = true;
		if (!BuildLiquidDeposition(s_.lastLiquidDeposition, 0, {}, {}, {}, s_.liquidDomain, error)) return false;
	}
	return true;
}

bool ParcelSolver::BindSurface(IPortExchange* ports, std::string& error)
{
	if (!c_.surfaceCoupled || !ports) return true;
	std::shared_ptr<const Bytes> bytes;
	std::string why;
	const auto status = ports->Accept("surface_state", s_.time, bytes, why);
	if (status == PortStatus::Unbound || status == PortStatus::Unavailable) return true;
	if (status == PortStatus::Failed || !bytes)
		return Fail(error, "surface_state accept failed" + (why.empty() ? std::string() : ": " + why));
	MeshTopology top;
	MeshFrame mf;
	if (!PeekMeshTopology(*bytes, top, error) ||
	    !DecodeMesh(*bytes, SimulationGridCodecBudget(), ports->Resolver(), mf, error))
		return Fail(error, "surface_state decode failed: " + error);
	if (mf.positions.size() % 3 != 0) return Fail(error, "surface_state positions malformed");
	const std::uint32_t nVerts = static_cast<std::uint32_t>(mf.positions.size() / 3);
	s_.surfacePositions.resize(mf.positions.size());
	for (std::size_t k = 0; k < mf.positions.size(); ++k) s_.surfacePositions[k] = FromF32(mf.positions[k]);
	s_.surfaceVelocities.assign(mf.positions.size(), 0.0);
	if (mf.velocities.size() == mf.positions.size()) {
		for (std::size_t k = 0; k < mf.velocities.size(); ++k) s_.surfaceVelocities[k] = FromF32(mf.velocities[k]);
	}
	s_.surfaceIndices = mf.indices;
	if (nVerts > 0) {
		for (unsigned a = 0; a < 3; ++a) {
			s_.surfaceAabbMin[a] = s_.surfacePositions[a];
			s_.surfaceAabbMax[a] = s_.surfacePositions[a];
		}
		for (std::uint32_t i = 1; i < nVerts; ++i) {
			for (unsigned a = 0; a < 3; ++a) {
				const double x = s_.surfacePositions[3u * i + a];
				s_.surfaceAabbMin[a] = std::min(s_.surfaceAabbMin[a], x);
				s_.surfaceAabbMax[a] = std::max(s_.surfaceAabbMax[a], x);
			}
		}
	}
	if (!s_.surfaceBound || s_.surfaceTopology != top.digest || s_.surfaceVertexCount != nVerts) {
		s_.surfaceTopology = top.digest;
		s_.surfaceVertexCount = nVerts;
		s_.surfaceBound = true;
		if (!BuildSurfaceDeposition(s_.lastSurfaceDeposition, 0, s_.surfaceTopology, s_.surfaceVertexCount, {}, {}, {},
		                            error))
			return false;
	}
	return true;
}

bool ParcelSolver::AcceptBreakupParcels(IPortExchange* ports, std::string& error)
{
	s_.hasHeldBreakup = false;
	s_.heldBreakupOfferTime = -1.0;
	s_.heldBreakupParcels.clear();
	if (!c_.liquidCoupled || !ports) return true;
	std::shared_ptr<const Bytes> bytes;
	double offerTime = s_.time;
	std::string why;
	const auto status = ports->AcceptWithOfferTime("breakup_parcels", s_.time, bytes, offerTime, why);
	if (status == PortStatus::Unbound || status == PortStatus::Unavailable) return true;
	if (status == PortStatus::Failed || !bytes)
		return Fail(error, "breakup_parcels accept failed" + (why.empty() ? std::string() : ": " + why));
	if (offerTime <= s_.lastConsumedBreakupTime) return true;
	PointsFrame pf;
	if (!DecodePoints(*bytes, SimulationGridCodecBudget(), pf, error))
		return Fail(error, "breakup_parcels decode failed: " + error);
	const std::size_t n = pf.Count();
	std::vector<Parcel> incoming;
	if (n > 0) {
		const PointAttribute *massAttr = nullptr, *multAttr = nullptr, *tempAttr = nullptr;
		for (const auto& a : pf.attributes) {
			if (a.name == "mass" && a.components == 1) massAttr = &a;
			else if (a.name == "multiplicity" && a.components == 1) multAttr = &a;
			else if (a.name == "temperature" && a.components == 1) tempAttr = &a;
		}
		if (!massAttr || !multAttr || !tempAttr)
			return Fail(error, "breakup_parcels missing mass, multiplicity, or temperature attribute");
		incoming.reserve(n);
		for (std::size_t k = 0; k < n; ++k) {
			Parcel bp;
			for (unsigned a = 0; a < 3; ++a) {
				bp.position[a] = FromF32(pf.positions[3 * k + a]);
				bp.velocity[a] = pf.velocities.size() == 3 * n ? FromF32(pf.velocities[3 * k + a]) : 0.0;
				if (!std::isfinite(bp.position[a]) || !std::isfinite(bp.velocity[a]))
					return Fail(error, "breakup_parcels carries nonfinite position or velocity");
			}
			bp.mass = FromF32(massAttr->values[k]);
			bp.multiplicity = FromF32(multAttr->values[k]);
			const double temp = FromF32(tempAttr->values[k]);
			if (!std::isfinite(bp.mass) || !(bp.mass > 0.0) || !std::isfinite(bp.multiplicity) ||
			    !(bp.multiplicity >= 1.0 && bp.multiplicity <= 1e12) || !std::isfinite(temp))
				return Fail(error, "breakup_parcels carries nonphysical parcel entry");
			const double maxT = c_.substance.hasVaporPhase ? c_.substance.boilingTemperature : c_.substance.maximumTemperature;
			const double clampedT = std::clamp(temp, c_.substance.minimumTemperature, maxT);
			const double liqFrac = c_.substance.phase == SubstancePhase::MeltableSolid
			                           ? (clampedT >= c_.substance.meltingTemperature ? 1.0 : 0.0)
			                           : 1.0;
			bp.specificEnthalpy = c_.substance.CondensedEnthalpy(clampedT, liqFrac);
			incoming.push_back(bp);
		}
	}
	if (offerTime <= s_.macroStart) {
		// Lagged offer (e.g. parcels -> liquid or initial t=0): spawn at macroStart^+ before substeps.
		if (!SpawnBreakupParcels(incoming, error)) return false;
		s_.lastConsumedBreakupTime = offerTime;
	} else {
		// Same-step offer (e.g. liquid -> parcels): hold and spawn at macroEnd^- after substeps.
		s_.heldBreakupParcels = std::move(incoming);
		s_.heldBreakupOfferTime = offerTime;
		s_.hasHeldBreakup = true;
	}
	return true;
}

bool ParcelSolver::BeginMacro(double end, IPortExchange* ports, std::string& error)
{
	GridFrame frame;
	if (!BindMedium(ports, frame, error)) return false;
	const auto& domain = s_.domain;
	s_.cells.assign(domain.Cells(), CellShadow{});
	s_.ledger.assign(domain.Cells(), CellLedger{});
	if (c_.hasBedPlane)
		s_.bedLedger.assign(std::size_t(domain.dimensions[0]) * domain.dimensions[1], BedLedgerCell{});
	else
		s_.bedLedger.clear();
	for (auto& cell : s_.cells)
		cell.medium = c_.ambient;
	for (const auto& ch : frame.channels) {
		auto install = [&](std::size_t i, const std::uint32_t* tuple) -> bool {
			auto& m = s_.cells[i].medium;
			double v = FromF32(tuple[0]);
			if (!std::isfinite(v)) return false;
			if (ch.name == "T")
				m.temperature = v;
			else if (ch.name == "W_g")
				m.molarMass = v;
			else if ((ch.name == "Y_H2O" && c_.substance.vaporSpeciesId == "H2O") ||
			         (ch.name == "Y_FUEL" && c_.substance.vaporSpeciesId != "H2O" && c_.substance.hasVaporPhase))
				m.vaporMassFraction = v;
			else if (ch.name == "mu_g")
				m.viscosity = v;
			else if (ch.name == "k_g")
				m.conductivity = v;
			else if (ch.name == "rho_g")
				m.density = v;
			else if (ch.name == "radiation_G")
				m.radiationG = v;
			else if (ch.name == "u_g")
				for (unsigned a = 0; a < 3; ++a) {
					m.velocity[a] = FromF32(tuple[a]);
					if (!std::isfinite(m.velocity[a])) return false;
				}
			return true;
		};
		for (std::size_t i = 0; i < domain.Cells(); ++i)
			if (!install(i, ch.background.data())) return Fail(error, "nonfinite medium_state background");
		for (const auto& b : ch.blocks)
			for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
				for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
					for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
						const std::size_t local =
						    x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
						const bool active =
						    b.constant ? b.active[0] != 0 : (b.active[local / 8] & (1u << (local % 8))) != 0;
						const auto* tuple = active ? b.values.data() + (b.constant ? 0 : local * ch.components)
						                           : ch.background.data();
						const auto offset = [&](unsigned a) {
							return static_cast<std::size_t>(std::int64_t(b.origin[a]) - ch.origin[a]);
						};
						const std::size_t cell =
						    offset(0) + x +
						    domain.dimensions[0] *
						        (offset(1) + y + std::size_t(domain.dimensions[1]) * (offset(2) + z));
						if (!install(cell, tuple)) return Fail(error, "nonfinite medium_state sample");
					}
	}
	const double minW = c_.fireCoupled ? 16.0 : 2.0;
	const double maxW = c_.fireCoupled ? 45.0 : 200.0;
	for (auto& cell : s_.cells) {
		auto& m = cell.medium;
		if (!(m.temperature >= 200 && m.temperature <= 5000 && m.density > 0 && m.molarMass >= minW &&
		      m.molarMass <= maxW && m.vaporMassFraction >= 0 && m.vaporMassFraction <= 1 && m.viscosity > 0 &&
		      m.conductivity > 0 && m.radiationG >= 0))
			return Fail(error, "medium_state has a nonphysical sample");
		const double y = c_.substance.hasVaporPhase ? m.vaporMassFraction : 0;
		m.cp = (1 - y) * c_.carrierCp + y * c_.substance.VaporCp(m.temperature);
		m.carrierMolarMass = CarrierMolarMass(m.molarMass, y, c_.substance.molarMass, 28.97, minW, maxW);
	}
	if (!InitializeCellShadows(c_.substance, s_.cells, c_.headFloor, error, c_.fireCoupled)) return false;
	s_.macroStart = s_.time;
	s_.macroEnd = end;
	s_.macroActive = true;
	s_.segmentCount = s_.segmentIndex = 0;
	s_.parcels.macroElapsed = 0;
	s_.parcels.macroStartMass.clear();
	for (auto& g : s_.parcels.macroGravityImpulse) g.clear();
	s_.parcels.macroBirthOffset.clear();
	s_.parcels.macroDepositedMass.clear();
	for (auto& g : s_.parcels.macroDepositedRemainingGravity) g.clear();
	if (c_.liquidCoupled) {
		if (!BindLiquid(ports, error)) return false;
		const std::size_t lCells = s_.liquidBound ? s_.liquidDomain.Cells() : s_.domain.Cells();
		s_.liquidDepMass.assign(lCells, 0.0);
		s_.liquidDepEnthalpy.assign(lCells, 0.0);
		for (unsigned a = 0; a < 3; ++a) s_.liquidDepMomentum[a].assign(lCells, 0.0);
		if (!AcceptBreakupParcels(ports, error)) return false;
	}
	if (c_.surfaceCoupled) {
		if (!BindSurface(ports, error)) return false;
		const std::size_t nVerts = s_.surfaceBound ? std::size_t(s_.surfaceVertexCount) : 0u;
		s_.surfaceDepMass.assign(nVerts, 0.0);
		s_.surfaceDepEnthalpy.assign(nVerts, 0.0);
		for (unsigned a = 0; a < 3; ++a) s_.surfaceDepMomentum[a].assign(nVerts, 0.0);
	}
	return true;
}

bool ParcelSolver::Publish(IFrameSink& sink, AdvanceResult& result, std::string& error)
{
	PointsFrame frame;
	PointAttribute mass{"mass", "kg", 1, {}}, multiplicity{"multiplicity", "1", 1, {}},
	    temperature{"temperature", "K", 1, {}};
	for (std::size_t i = 0; i < s_.parcels.Size(); ++i) {
		const Parcel p = s_.parcels.Get(i);
		if (p.mass == 0) continue;
		frame.ids.push_back(p.id);
		for (unsigned a = 0; a < 3; ++a) {
			frame.positions.push_back(F32(p.position[a]));
			frame.velocities.push_back(F32(p.velocity[a]));
		}
		const double r = ParcelRadius(c_.substance, p.mass) *
		                 (c_.substance.hasVaporPhase ? std::cbrt(p.multiplicity) : std::sqrt(p.multiplicity));
		frame.radii.push_back(F32(r));
		mass.values.push_back(F32(p.mass));
		multiplicity.values.push_back(F32(p.multiplicity));
		double fraction = 0;
		temperature.values.push_back(F32(c_.substance.TemperatureFromEnthalpy(p.specificEnthalpy, fraction)));
	}
	if (!frame.velocities.empty()) frame.velocityUnits = "m/s";
	frame.attributes = {std::move(mass), std::move(multiplicity), std::move(temperature)};
	auto points = std::make_shared<Bytes>();
	if (!EncodePoints(frame, SimulationGridCodecBudget(), *points, error)) return false;
	Bytes sources;
	if (!BuildSources(sources, s_.next ? s_.time - c_.OutputTime(s_.next - 1) : 0, s_.outputLedger, c_.grid, error))
		return false;
	auto grid = std::make_shared<Bytes>(std::move(sources));
	if (!sink.Publish(static_cast<std::int64_t>(s_.next), "parcels", s_.time, points, {}, error)) return false;
	++result.framesPublished;
	if (!sink.Publish(static_cast<std::int64_t>(s_.next), "continuum_sources", s_.time, grid, {}, error))
		return false;
	s_.outputLedger.assign(c_.Cells(), CellLedger{});
	++result.framesPublished;
	++s_.next;
	s_.finished = s_.next == c_.frames;
	return true;
}
bool ParcelSolver::Offer(IPortExchange* ports, std::string& error)
{
	if (!ports) return true;
	// Interior output offers observe the accumulated dose without committing or
	// resetting the held macro state. The final offer still uses the whole dose.
	Bytes sources;
	if (s_.macroActive) {
		if (!BuildSources(sources, s_.time - s_.macroStart, s_.ledger, s_.domain, error)) return false;
	} else
		sources = s_.lastSources;
	if (!ports->Offer("continuum_sources", s_.time, std::make_shared<Bytes>(std::move(sources)), error))
		return false;
	if (c_.hasBedPlane) {
		Bytes bed;
		if (s_.macroActive) {
			if (!BuildBedDeposition(bed, s_.time - s_.macroStart, s_.bedLedger, s_.domain, error)) return false;
		} else
			bed = s_.lastBedDeposition;
		if (!ports->Offer("bed_deposition", s_.time, std::make_shared<Bytes>(std::move(bed)), error)) return false;
	}
	if (c_.liquidCoupled) {
		Bytes liq;
		if (s_.macroActive) {
			if (!BuildLiquidDeposition(liq, s_.time - s_.macroStart, s_.liquidDepMass, s_.liquidDepEnthalpy,
			                           s_.liquidDepMomentum, s_.liquidDomain, error))
				return false;
		} else
			liq = s_.lastLiquidDeposition;
		if (!ports->Offer("liquid_deposition", s_.time, std::make_shared<Bytes>(std::move(liq)), error)) return false;
	}
	if (c_.surfaceCoupled && s_.surfaceBound) {
		Bytes surf;
		if (s_.macroActive) {
			if (!BuildSurfaceDeposition(surf, s_.time - s_.macroStart, s_.surfaceTopology, s_.surfaceVertexCount,
			                            s_.surfaceDepMass, s_.surfaceDepEnthalpy, s_.surfaceDepMomentum, error))
				return false;
		} else
			surf = s_.lastSurfaceDeposition;
		if (!ports->Offer("surface_deposition", s_.time, std::make_shared<Bytes>(std::move(surf)), error)) return false;
	}
	return true;
}
bool ParcelSolver::Advance(const AdvanceRequest& request, IFrameSink& sink, IPortExchange* ports,
                           IProgress* progress, AdvanceResult& result, std::string& error)
{
	result = AdvanceResult{};
	if (!started_) return Fail(error, "start or restore parcels before Advance");
	const bool macro = request.mode == AdvanceRequest::Mode::MacroStep;
	if (macro && (!std::isfinite(request.macroEnd) || request.macroEnd < s_.time))
		return Fail(error, "parcel macro end is nonfinite or in the past");
	if (stop_.exchange(false)) return Done(result, AdvanceResult::Status::Stopped);
	if (s_.finished) return Done(result, AdvanceResult::Status::Finished);
	if (s_.macroActive && macro && request.macroEnd != s_.macroEnd)
		return Fail(error, "resume the interrupted parcel macro step at the same end time");
	const double target = s_.macroActive ? s_.macroEnd
	                                     : (macro ? std::min(request.macroEnd, c_.OutputTime(c_.frames - 1))
	                                              : c_.OutputTime(s_.next));
	if (macro && target == 0 && !s_.next && ports) {
		GridFrame initial;
		if (!BindMedium(ports, initial, error)) return false;
		if (c_.liquidCoupled && !BindLiquid(ports, error)) return false;
		if (c_.surfaceCoupled && !BindSurface(ports, error)) return false;
	}
	for (;;) {
		if (s_.macroActive && s_.time == s_.macroEnd) {
			if (!BuildSources(s_.lastSources, s_.macroEnd - s_.macroStart, s_.ledger, s_.domain, error))
				return false;
			if (c_.hasBedPlane &&
			    !BuildBedDeposition(s_.lastBedDeposition, s_.macroEnd - s_.macroStart, s_.bedLedger, s_.domain, error))
				return false;
			if (c_.liquidCoupled &&
			    !BuildLiquidDeposition(s_.lastLiquidDeposition, s_.macroEnd - s_.macroStart, s_.liquidDepMass,
			                           s_.liquidDepEnthalpy, s_.liquidDepMomentum, s_.liquidDomain, error))
				return false;
			if (c_.surfaceCoupled && s_.surfaceBound &&
			    !BuildSurfaceDeposition(s_.lastSurfaceDeposition, s_.macroEnd - s_.macroStart, s_.surfaceTopology,
			                            s_.surfaceVertexCount, s_.surfaceDepMass, s_.surfaceDepEnthalpy,
			                            s_.surfaceDepMomentum, error))
				return false;
			s_.macroActive = false;
			s_.segmentCount = s_.segmentIndex = 0;
			s_.parcels.macroStartMass.clear();
			for (auto& g : s_.parcels.macroGravityImpulse) g.clear();
			s_.parcels.macroBirthOffset.clear();
			s_.parcels.macroDepositedMass.clear();
			for (auto& g : s_.parcels.macroDepositedRemainingGravity) g.clear();
			if (c_.liquidCoupled && s_.hasHeldBreakup) {
				if (!SpawnBreakupParcels(s_.heldBreakupParcels, error)) return false;
				s_.lastConsumedBreakupTime = s_.heldBreakupOfferTime;
				s_.hasHeldBreakup = false;
				s_.heldBreakupParcels.clear();
			}
			if (!Offer(ports, error)) return false;
		}
		if (s_.time == c_.OutputTime(s_.next)) {
			if (!Publish(sink, result, error) || !Offer(ports, error)) return false;
			if (!macro)
				return Done(result,
				            s_.finished ? AdvanceResult::Status::Finished : AdvanceResult::Status::Advanced);
		}
		if (s_.finished) return Done(result, AdvanceResult::Status::Finished);
		if (s_.time == target && !s_.macroActive) {
			if (!Offer(ports, error)) return false;
			return Done(result, AdvanceResult::Status::Advanced);
		}
		if (!s_.macroActive && !BeginMacro(target, ports, error)) return false;
		if (s_.segmentCount == 0) {
			s_.segmentStart = s_.time;
			s_.segmentEnd = std::min(s_.macroEnd, c_.OutputTime(s_.next));
			const double nominal = c_.interval / static_cast<double>(c_.substeps);
			const double steps = std::ceil((s_.segmentEnd - s_.time) / nominal);
			if (!(steps >= 1 && steps <= 1000000))
				return Fail(error, "parcel macro segment exceeds substep work limit");
			s_.segmentCount = static_cast<std::uint64_t>(steps);
			s_.segmentIndex = 0;
		}
		if (stop_.exchange(false) ||
		    (progress && !progress->Report(s_.time, c_.OutputTime(c_.frames - 1), "dispersed parcels")))
			return Done(result, AdvanceResult::Status::Stopped);
		const double boundary = s_.segmentIndex + 1 == s_.segmentCount
		                            ? s_.segmentEnd
		                            : s_.segmentStart + (s_.segmentEnd - s_.segmentStart) *
		                                                    static_cast<double>(s_.segmentIndex + 1) /
		                                                    static_cast<double>(s_.segmentCount);
		// Births keep their exact absolute event times, which avoids accumulated
		// phase error or repeated births across accepted outputs, macro retries
		// and checkpoint restores.  A parcel born inside the substep joins it at
		// once and advances only from its birth, so the substep is stepped once
		// whatever the birth rate (splitting it at every birth re-stepped the
		// whole population per birth: quadratic in the parcel count).
		const auto birth = [&]() {
			return c_.emissionRate > 0 ? c_.BirthTime(s_.parcels.Size() - s_.parcels.breakupBirthCount)
			                           : std::numeric_limits<double>::max();
		};
		const double next = boundary;
		if (!(next > s_.time)) return Fail(error, "parcel substep cannot advance representable time");
		// Deposition returns this substep's dose. Accumulate independently over the
		// held coupling macro and the cache output interval, whose boundaries differ.
		std::vector<CellLedger> increment;
		const double macroDt = s_.macroEnd - s_.macroStart;
		const double dt = next == s_.macroEnd ? macroDt - s_.parcels.macroElapsed : next - s_.time;
		std::vector<double> lag;
		for (double b = birth(); b < next && dt - (b - s_.time) > 0; b = birth()) {
			if (!(b > s_.time)) return Fail(error, "parcel birth precedes its substep");
			if (!Emit(s_.parcels, b - s_.macroStart, error)) return false;
			lag.resize(s_.parcels.Size(), 0);
			lag.back() = b - s_.time;
		}
		std::vector<Vec3> prevPositions;
		if (c_.surfaceCoupled && s_.surfaceBound && !s_.surfaceIndices.empty()) {
			prevPositions.resize(s_.parcels.Size());
			for (std::size_t i = 0; i < s_.parcels.Size(); ++i) {
				prevPositions[i] = {{s_.parcels.position[0][i], s_.parcels.position[1][i], s_.parcels.position[2][i]}};
			}
		}
		if (!AdvanceDepositedParcels(c_.substance, s_.domain, s_.parcels, s_.cells, dt, macroDt, increment,
		                             c_.workers, error, lag, c_.fireCoupled))
			return false;
		const double remDt = std::max(0.0, s_.macroEnd - next);
		auto recordDeposition = [&](std::size_t idx) {
			if (s_.parcels.macroDepositedMass.size() < s_.parcels.Size())
				s_.parcels.macroDepositedMass.resize(s_.parcels.Size(), 0.0);
			s_.parcels.macroDepositedMass[idx] += s_.parcels.mass[idx];
			for (unsigned a = 0; a < 3; ++a) {
				if (s_.parcels.macroDepositedRemainingGravity[a].size() < s_.parcels.Size())
					s_.parcels.macroDepositedRemainingGravity[a].resize(s_.parcels.Size(), 0.0);
				s_.parcels.macroDepositedRemainingGravity[a][idx] +=
				    s_.parcels.mass[idx] * c_.ambient.gravity[a] * remDt;
			}
		};
		if (c_.surfaceCoupled && s_.surfaceBound && !s_.surfaceIndices.empty() && !s_.surfaceDepMass.empty()) {
			const std::size_t nTris = s_.surfaceIndices.size() / 3;
			for (std::size_t i = 0; i < s_.parcels.Size(); ++i) {
				if (!(s_.parcels.mass[i] > 0.0)) continue;
				const Vec3 p0 = i < prevPositions.size()
				                    ? prevPositions[i]
				                    : Vec3{{s_.parcels.position[0][i], s_.parcels.position[1][i],
				                            s_.parcels.position[2][i]}};
				const Vec3 p1{{s_.parcels.position[0][i], s_.parcels.position[1][i], s_.parcels.position[2][i]}};
				const double rad = ParcelRadius(c_.substance, s_.parcels.mass[i]);
				const double pad = std::max(rad, 1e-4);
				bool inBox = true;
				for (unsigned a = 0; a < 3; ++a) {
					const double lo = std::min(p0[a], p1[a]) - pad;
					const double hi = std::max(p0[a], p1[a]) + pad;
					if (hi < s_.surfaceAabbMin[a] || lo > s_.surfaceAabbMax[a]) {
						inBox = false;
						break;
					}
				}
				if (!inBox) continue;
				bool bestHit = false;
				double bestT = 2.0;
				std::size_t bestTri = 0;
				std::array<double, 3> bestW{{1.0, 0.0, 0.0}};
				for (std::size_t t = 0; t < nTris; ++t) {
					const std::uint32_t i0 = s_.surfaceIndices[3 * t];
					const std::uint32_t i1 = s_.surfaceIndices[3 * t + 1];
					const std::uint32_t i2 = s_.surfaceIndices[3 * t + 2];
					bool hit = false;
					double tHit = 0.0;
					std::array<double, 3> w{{1.0, 0.0, 0.0}};
					SegmentTriangleClosestOrHit(p0, p1, rad, &s_.surfacePositions[3u * i0],
					                            &s_.surfacePositions[3u * i1], &s_.surfacePositions[3u * i2],
					                            hit, tHit, w);
					if (hit && (!bestHit || tHit < bestT)) {
						bestHit = true;
						bestT = tHit;
						bestTri = t;
						bestW = w;
					}
				}
				if (!bestHit) continue;
				const double totalM = s_.parcels.multiplicity[i] * s_.parcels.mass[i];
				for (unsigned k = 0; k < 3; ++k) {
					const std::uint32_t vk = s_.surfaceIndices[3 * bestTri + k];
					const double wk = bestW[k];
					s_.surfaceDepMass[vk] += wk * totalM;
					s_.surfaceDepEnthalpy[vk] += wk * totalM * s_.parcels.specificEnthalpy[i];
					for (unsigned a = 0; a < 3; ++a)
						s_.surfaceDepMomentum[a][vk] +=
						    wk * totalM * (s_.parcels.velocity[a][i] + c_.ambient.gravity[a] * remDt);
				}
				recordDeposition(i);
				s_.parcels.mass[i] = 0.0;
				s_.parcels.specificEnthalpy[i] = 0.0;
			}
		}
		if (c_.liquidCoupled && s_.liquidBound && !s_.liquidPhi.empty() &&
		    s_.liquidDepMass.size() == s_.liquidDomain.Cells()) {
			const auto& ld = s_.liquidDomain;
			const std::int64_t nx = ld.dimensions[0], ny = ld.dimensions[1], nz = ld.dimensions[2];
			const double invVol = 1.0 / ld.Volume();
			for (std::size_t i = 0; i < s_.parcels.Size(); ++i) {
				if (!(s_.parcels.mass[i] > 0.0)) continue;
				double fx = 0.0, fy = 0.0, fz = 0.0;
				if (ld.affineVolume > 0.0) {
					const double dx = s_.parcels.position[0][i] - ld.origin[0];
					const double dy = s_.parcels.position[1][i] - ld.origin[1];
					const double dz = s_.parcels.position[2][i] - ld.origin[2];
					fx = ld.inverse[0] * dx + ld.inverse[1] * dy + ld.inverse[2] * dz;
					fy = ld.inverse[3] * dx + ld.inverse[4] * dy + ld.inverse[5] * dz;
					fz = ld.inverse[6] * dx + ld.inverse[7] * dy + ld.inverse[8] * dz;
				} else {
					const double invH = 1.0 / ld.cellWidth;
					fx = (s_.parcels.position[0][i] - ld.origin[0]) * invH;
					fy = (s_.parcels.position[1][i] - ld.origin[1]) * invH;
					fz = (s_.parcels.position[2][i] - ld.origin[2]) * invH;
				}
				const std::int64_t ix = static_cast<std::int64_t>(std::floor(fx + 0.5));
				const std::int64_t iy = static_cast<std::int64_t>(std::floor(fy + 0.5));
				std::int64_t iz = static_cast<std::int64_t>(std::floor(fz + 0.5));
				if (ix < 0 || ix >= nx || iy < 0 || iy >= ny) continue;
				bool capture = false;
				if (iz >= 0 && iz < nz) {
					const std::size_t cell =
					    static_cast<std::size_t>(ix) +
					    static_cast<std::size_t>(nx) *
					        (static_cast<std::size_t>(iy) + static_cast<std::size_t>(ny) * static_cast<std::size_t>(iz));
					if (s_.liquidPhi[cell] <= 0.0f && s_.liquidPuddleFlag[cell] >= 0.5f) capture = true;
				}
				if (!capture && c_.hasLiquidFloor && s_.parcels.position[2][i] <= c_.liquidFloorZ) {
					// Dry-floor puddle nucleation: if bed_deposition is also active in a hot
					// hearth cell (local gas T > 340 K), deterministically route 1/8 of the
					// heavy downpour to bed_deposition (wetting & flash-boiling steam without
					// over-driving the char-bed clamp) and 7/8 to liquid_deposition (runoff &
					// pooling around the stones); on cool floor cells (T <= 340 K), 100% pool.
					bool routeToBed = false;
					if (c_.hasBedPlane && !s_.cells.empty()) {
						const double gCellH = s_.domain.affineVolume > 0 ? std::cbrt(s_.domain.affineVolume) : s_.domain.cellWidth;
						const std::size_t gnx = s_.domain.dimensions[0], gny = s_.domain.dimensions[1];
						const std::size_t gix = static_cast<std::size_t>(std::clamp(
						    std::floor((s_.parcels.position[0][i] - s_.domain.origin[0]) / gCellH + 0.5),
						    0.0, static_cast<double>(gnx - 1u)));
						const std::size_t giy = static_cast<std::size_t>(std::clamp(
						    std::floor((s_.parcels.position[1][i] - s_.domain.origin[1]) / gCellH + 0.5),
						    0.0, static_cast<double>(gny - 1u)));
						const double localGasT = s_.cells[giy * gnx + gix].medium.temperature;
						if (localGasT > 340.0 && ((s_.parcels.ids[i] >> 8) & 7ULL) == 0ULL) routeToBed = true;
					}
					if (!routeToBed) {
						iz = std::clamp<std::int64_t>(iz, 0, nz - 1);
						capture = true;
					}
				}
				if (!capture) continue;
				const std::size_t cell =
				    static_cast<std::size_t>(ix) +
				    static_cast<std::size_t>(nx) *
				        (static_cast<std::size_t>(iy) + static_cast<std::size_t>(ny) * static_cast<std::size_t>(iz));
				const double totalM = s_.parcels.multiplicity[i] * s_.parcels.mass[i];
				s_.liquidDepMass[cell] += totalM * invVol;
				s_.liquidDepEnthalpy[cell] += totalM * s_.parcels.specificEnthalpy[i] * invVol;
				for (unsigned a = 0; a < 3; ++a)
					s_.liquidDepMomentum[a][cell] +=
					    totalM * (s_.parcels.velocity[a][i] + c_.ambient.gravity[a] * remDt) * invVol;
				recordDeposition(i);
				s_.parcels.mass[i] = 0.0;
				s_.parcels.specificEnthalpy[i] = 0.0;
			}
		}
		if (c_.hasBedPlane && !s_.bedLedger.empty()) {
			const std::size_t nx = s_.domain.dimensions[0], ny = s_.domain.dimensions[1];
			const double cellH = s_.domain.affineVolume > 0 ? std::cbrt(s_.domain.affineVolume) : s_.domain.cellWidth;
			const double faceArea = cellH * cellH;
			for (std::size_t i = 0; i < s_.parcels.Size(); ++i) {
				if (!(s_.parcels.mass[i] > 0.0) || s_.parcels.position[2][i] > c_.bedPlaneZ) continue;
				const double fx = (s_.parcels.position[0][i] - s_.domain.origin[0]) / cellH;
				const double fy = (s_.parcels.position[1][i] - s_.domain.origin[1]) / cellH;
				const std::size_t ix = static_cast<std::size_t>(
				    std::clamp(std::floor(fx + 0.5), 0.0, static_cast<double>(nx - 1u)));
				const std::size_t iy = static_cast<std::size_t>(
				    std::clamp(std::floor(fy + 0.5), 0.0, static_cast<double>(ny - 1u)));
				const std::size_t face = iy * nx + ix;
				const double totalM = s_.parcels.multiplicity[i] * s_.parcels.mass[i];
				const double invArea = 1.0 / faceArea;
				s_.bedLedger[face].mass += totalM * invArea;
				s_.bedLedger[face].enthalpy += totalM * s_.parcels.specificEnthalpy[i] * invArea;
				for (unsigned a = 0; a < 3; ++a)
					s_.bedLedger[face].momentum[a] +=
					    totalM * (s_.parcels.velocity[a][i] + c_.ambient.gravity[a] * remDt) * invArea;
				recordDeposition(i);
				s_.parcels.mass[i] = 0.0;
				s_.parcels.specificEnthalpy[i] = 0.0;
			}
		}
		// A birth at the substep end (or within rounding of it) starts at rest there.
		for (double b = birth(); b <= next; b = birth())
			if (!Emit(s_.parcels, b - s_.macroStart, error)) return false;
		for (std::size_t i = 0; i < increment.size(); ++i) {
			if (!AddDensity(s_.ledger[i], increment[i], 1))
				return Fail(error, "parcel accumulated source dose overflow");
			if (!AccumulateCache(s_.domain, i, increment[i], c_.grid, s_.outputLedger, error)) return false;
		}
		s_.time = next;
		if (next == boundary && ++s_.segmentIndex == s_.segmentCount) s_.segmentCount = s_.segmentIndex = 0;
	}
}

// Checkpoints keep binary64 field words rather than canonical CBOR floats so
// substep arithmetic resumes from the exact accepted state.
void PackMedium(Bytes& bytes, const MediumSample& m)
{
	for (double v : {m.temperature, m.density, m.molarMass, m.vaporMassFraction, m.pressure, m.viscosity,
	                 m.conductivity, m.cp, m.diffusivity, m.radiationG, m.carrierMolarMass})
		PackDouble(bytes, v);
	for (double v : m.velocity)
		PackDouble(bytes, v);
	for (double v : m.gravity)
		PackDouble(bytes, v);
}
void ReadMedium(Reader& reader, MediumSample& m)
{
	double* fields[] = {&m.temperature, &m.density,    &m.molarMass,       &m.vaporMassFraction,
	                    &m.pressure,    &m.viscosity,  &m.conductivity,    &m.cp,
	                    &m.diffusivity, &m.radiationG, &m.carrierMolarMass};
	for (auto* field : fields)
		*field = reader.Real();
	for (auto& v : m.velocity)
		v = reader.Real();
	for (auto& v : m.gravity)
		v = reader.Real();
}
Bytes PackParcels(const ParcelState& p)
{
	Bytes out;
	PackWord(out, p.Size());
	PackWord(out, p.nextSequence);
	PackWord(out, p.producerTag);
	PackDouble(out, p.macroElapsed);
	for (std::size_t i = 0; i < p.Size(); ++i) {
		const auto v = p.Get(i);
		PackWord(out, v.id);
		for (double x : v.position)
			PackDouble(out, x);
		for (double x : v.velocity)
			PackDouble(out, x);
		PackDouble(out, v.mass);
		PackDouble(out, v.specificEnthalpy);
		PackDouble(out, v.multiplicity);
	}
	PackWord(out, p.macroStartMass.size());
	for (double x : p.macroStartMass)
		PackDouble(out, x);
	for (const auto& axis : p.macroGravityImpulse) {
		PackWord(out, axis.size());
		for (double x : axis)
			PackDouble(out, x);
	}
	return out;
}
bool ReadParcels(const Bytes& bytes, const Config& c, ParcelState& p, double time, double macroStart,
                 std::uint64_t breakupBirthCount = 0)
{
	Reader r{bytes};
	const auto count = r.Word();
	if (!c.ValidPopulation(count, breakupBirthCount, time) || count > bytes.size() / 80) return false;
	p.breakupBirthCount = breakupBirthCount;
	p.nextSequence = r.Word();
	const auto tag = r.Word();
	p.producerTag = static_cast<std::uint8_t>(tag);
	p.macroElapsed = r.Real();
	if (p.nextSequence != count || tag != c.producerTag || p.macroElapsed < 0) return false;
	p.ids.resize(static_cast<std::size_t>(count));
	p.mass.resize(p.ids.size());
	p.specificEnthalpy.resize(p.ids.size());
	p.multiplicity.resize(p.ids.size());
	for (unsigned a = 0; a < 3; ++a) {
		p.position[a].resize(p.ids.size());
		p.velocity[a].resize(p.ids.size());
	}
	for (std::size_t i = 0; i < p.Size(); ++i) {
		Parcel v;
		v.id = r.Word();
		for (auto& x : v.position)
			x = r.Real();
		for (auto& x : v.velocity)
			x = r.Real();
		v.mass = r.Real();
		v.specificEnthalpy = r.Real();
		v.multiplicity = r.Real();
		if (v.id != (std::uint64_t(i) << 8 | c.producerTag) || v.mass < 0 || v.multiplicity < 1 ||
		    v.multiplicity > 1e12)
			return false;
		if (v.mass > 0) {
			double fraction = 0;
			const double t = c.substance.TemperatureFromEnthalpy(v.specificEnthalpy, fraction);
			if (!std::isfinite(t) || t < c.substance.minimumTemperature || t > c.substance.maximumTemperature)
				return false;
		}
		if (!c.liquidCoupled && i >= c.count && c.BirthTime(i) > macroStart) {
			if (p.macroBirthOffset.empty()) p.macroBirthOffset.resize(p.Size());
			p.macroBirthOffset[i] = c.BirthTime(i) - macroStart;
		}
		p.Set(i, v);
	}
	auto vector = [&](std::vector<double>& dest) {
		const auto size = r.Word();
		if (size != 0 && size != count) return false;
		dest.resize(static_cast<std::size_t>(size));
		for (auto& x : dest)
			x = r.Real();
		return r.valid;
	};
	if (!vector(p.macroStartMass)) return false;
	for (auto& a : p.macroGravityImpulse)
		if (!vector(a) || a.size() != p.macroStartMass.size()) return false;
	return r.Done();
}
Bytes PackCells(const std::vector<CellShadow>& cells)
{
	Bytes out;
	PackWord(out, cells.size());
	for (const auto& c : cells) {
		PackWord(out, c.initialized ? 1 : 0);
		for (double v : {c.carrierHeatCapacity, c.vaporDensity, c.macroElapsed, c.anchorTemperature, c.headroom,
		                 c.anchorEnergy, c.secantCapacity, c.minimumCapacity, c.remainingThermalBudget})
			PackDouble(out, v);
		PackMedium(out, c.medium);
	}
	return out;
}
bool ReadCells(const Bytes& bytes, const Config& config, const GridDomain& domain, std::vector<CellShadow>& cells)
{
	Reader r{bytes};
	const auto n = r.Word();
	if ((n != 0 && n != domain.Cells()) || n > bytes.size() / 216) return false;
	cells.resize(static_cast<std::size_t>(n));
	for (auto& c : cells) {
		const auto initialized = r.Word();
		if (initialized > 1) return false;
		c.initialized = initialized == 1;
		double* fields[] = {&c.carrierHeatCapacity, &c.vaporDensity,    &c.macroElapsed,
		                    &c.anchorTemperature,   &c.headroom,        &c.anchorEnergy,
		                    &c.secantCapacity,      &c.minimumCapacity, &c.remainingThermalBudget};
		for (auto* f : fields)
			*f = r.Real();
		ReadMedium(r, c.medium);
		const auto& m = c.medium;
		if (c.carrierHeatCapacity < 0 || c.vaporDensity < 0 || c.macroElapsed < 0 || c.headroom < 0 ||
		    c.remainingThermalBudget < 0 || !(m.density > 0) || m.vaporMassFraction < 0 ||
		    m.vaporMassFraction > 1 || !(m.cp > 0) || m.gravity != config.ambient.gravity)
			return false;
	}
	return r.Done();
}
Bytes PackLedger(const std::vector<CellLedger>& ledger)
{
	Bytes out;
	PackWord(out, ledger.size());
	for (const auto& l : ledger) {
		for (double v : {l.mass, l.enthalpy, l.radiationNet, l.radiationEmission, l.absorption})
			PackDouble(out, v);
		for (double v : l.momentum)
			PackDouble(out, v);
	}
	return out;
}
bool ReadLedger(const Bytes& bytes, const GridDomain& c, std::vector<CellLedger>& ledger)
{
	Reader r{bytes};
	const auto n = r.Word();
	if ((n != 0 && n != c.Cells()) || n > bytes.size() / 64) return false;
	ledger.resize(static_cast<std::size_t>(n));
	for (auto& l : ledger) {
		l.mass = r.Real();
		l.enthalpy = r.Real();
		l.radiationNet = r.Real();
		l.radiationEmission = r.Real();
		l.absorption = r.Real();
		for (auto& v : l.momentum)
			v = r.Real();
		if (l.radiationEmission < 0 || l.absorption < 0) return false;
	}
	return r.Done();
}
bool ParcelSolver::Checkpoint(Bytes& state, std::string& error)
{
	if (!started_) return Fail(error, "no parcel state to checkpoint");
	V::Members fields = {{"format", V::String(StateFormat)},
	                     {"configuration", V::String(c_.key)},
	                     {"time", V::Float(s_.time)},
	                     {"next", V::Unsigned(s_.next)},
	                     {"finished", V::Bool(s_.finished)},
	                     {"macro_active", V::Bool(s_.macroActive)},
	                     {"macro_start", V::Float(s_.macroStart)},
	                     {"macro_end", V::Float(s_.macroEnd)},
	                     {"segment_start", V::Float(s_.segmentStart)},
	                     {"segment_end", V::Float(s_.segmentEnd)},
	                     {"segment_count", V::Unsigned(s_.segmentCount)},
	                     {"segment_index", V::Unsigned(s_.segmentIndex)},
	                     {"parcels", V::BytesValue(PackParcels(s_.parcels))},
	                     {"cells", V::BytesValue(PackCells(s_.cells))},
	                     {"ledger", V::BytesValue(PackLedger(s_.ledger))},
	                     {"output_ledger", V::BytesValue(PackLedger(s_.outputLedger))},
	                     {"last_sources", V::BytesValue(s_.lastSources)}};
	if (c_.fireCoupled) {
		Bytes divBytes;
		PackWord(divBytes, s_.cells.size());
		for (const auto& cell : s_.cells) PackDouble(divBytes, cell.macroDivIntegral);
		fields.emplace_back("macro_div", V::BytesValue(std::move(divBytes)));
	}
	if (c_.hasBedPlane) {
		Bytes bedBytes;
		PackWord(bedBytes, s_.bedLedger.size());
		for (const auto& b : s_.bedLedger) {
			PackDouble(bedBytes, b.mass);
			PackDouble(bedBytes, b.enthalpy);
			for (double v : b.momentum) PackDouble(bedBytes, v);
		}
		fields.emplace_back("bed_ledger", V::BytesValue(std::move(bedBytes)));
		fields.emplace_back("last_bed", V::BytesValue(s_.lastBedDeposition));
	}
	if (c_.hasBedPlane || c_.liquidCoupled || c_.surfaceCoupled) {
		Bytes depBytes;
		auto packVec = [&](const std::vector<double>& v) {
			PackWord(depBytes, v.size());
			for (double x : v) PackDouble(depBytes, x);
		};
		packVec(s_.parcels.macroBirthOffset);
		packVec(s_.parcels.macroDepositedMass);
		for (const auto& g : s_.parcels.macroDepositedRemainingGravity) packVec(g);
		fields.emplace_back("macro_dep", V::BytesValue(std::move(depBytes)));
	}
	if (c_.liquidCoupled) {
		Bytes lb;
		PackWord(lb, s_.liquidBound ? 1u : 0u);
		PackWord(lb, s_.parcels.breakupBirthCount);
		PackDouble(lb, s_.lastConsumedBreakupTime);
		PackWord(lb, s_.hasHeldBreakup ? 1u : 0u);
		PackDouble(lb, s_.heldBreakupOfferTime);
		PackWord(lb, s_.heldBreakupParcels.size());
		for (const Parcel& bp : s_.heldBreakupParcels) {
			for (double x : bp.position) PackDouble(lb, x);
			for (double x : bp.velocity) PackDouble(lb, x);
			PackDouble(lb, bp.mass);
			PackDouble(lb, bp.specificEnthalpy);
			PackDouble(lb, bp.multiplicity);
		}
		PackWord(lb, s_.liquidPhi.size());
		for (float v : s_.liquidPhi) PackDouble(lb, static_cast<double>(v));
		PackWord(lb, s_.liquidPuddleFlag.size());
		for (float v : s_.liquidPuddleFlag) PackDouble(lb, static_cast<double>(v));
		PackWord(lb, s_.liquidDepMass.size());
		for (double v : s_.liquidDepMass) PackDouble(lb, v);
		PackWord(lb, s_.liquidDepEnthalpy.size());
		for (double v : s_.liquidDepEnthalpy) PackDouble(lb, v);
		for (unsigned a = 0; a < 3; ++a) {
			PackWord(lb, s_.liquidDepMomentum[a].size());
			for (double v : s_.liquidDepMomentum[a]) PackDouble(lb, v);
		}
		fields.emplace_back("liquid_bridge", V::BytesValue(std::move(lb)));
		fields.emplace_back("last_liquid_dep", V::BytesValue(s_.lastLiquidDeposition));
	}
	if (c_.surfaceCoupled) {
		Bytes sb;
		PackWord(sb, s_.surfaceBound ? 1u : 0u);
		PackWord(sb, s_.surfaceVertexCount);
		PackWord(sb, s_.surfacePositions.size());
		for (double v : s_.surfacePositions) PackDouble(sb, v);
		PackWord(sb, s_.surfaceVelocities.size());
		for (double v : s_.surfaceVelocities) PackDouble(sb, v);
		PackWord(sb, s_.surfaceIndices.size());
		for (std::uint32_t idx : s_.surfaceIndices) PackWord(sb, idx);
		for (double v : s_.surfaceAabbMin) PackDouble(sb, v);
		for (double v : s_.surfaceAabbMax) PackDouble(sb, v);
		PackWord(sb, s_.surfaceDepMass.size());
		for (double v : s_.surfaceDepMass) PackDouble(sb, v);
		PackWord(sb, s_.surfaceDepEnthalpy.size());
		for (double v : s_.surfaceDepEnthalpy) PackDouble(sb, v);
		for (unsigned a = 0; a < 3; ++a) {
			PackWord(sb, s_.surfaceDepMomentum[a].size());
			for (double v : s_.surfaceDepMomentum[a]) PackDouble(sb, v);
		}
		fields.emplace_back("surface_bridge", V::BytesValue(std::move(sb)));
		fields.emplace_back("surface_topology", V::String(s_.surfaceTopology));
		fields.emplace_back("last_surface_dep", V::BytesValue(s_.lastSurfaceDeposition));
	}
	return RISECBOR64::Encode(V::MapValue(std::move(fields)), state, &error);
}
bool ParcelSolver::Restore(const Bytes& bytes, std::string& error)
{
	started_ = false;
	if (!configured_) return Fail(error, "configure parcels before Restore");
	V value;
	const bool hasDepMeta = c_.hasBedPlane || c_.liquidCoupled || c_.surfaceCoupled;
	const std::size_t expectedFields = 17u + (c_.fireCoupled ? 1u : 0u) + (c_.hasBedPlane ? 2u : 0u) +
	                                   (hasDepMeta ? 1u : 0u) + (c_.liquidCoupled ? 2u : 0u) +
	                                   (c_.surfaceCoupled ? 3u : 0u);
	if (!CanDecodeCanonicalRecord(bytes, SimulationGridCodecBudget()) ||
	    !RISECBOR64::DecodeCanonical(bytes, value, &error) || value.GetType() != V::Map ||
	    value.GetMap().size() != expectedFields)
		return Fail(error, "invalid parcel checkpoint");
	auto field = [&](const char* name, V::Type type) -> const V* {
		const V* v = value.Find(name);
		return v && v->GetType() == type ? v : nullptr;
	};
	const auto* format = field("format", V::Text);
	const auto* key = field("configuration", V::Text);
	if (!format || format->GetText() != StateFormat || !key || key->GetText() != c_.key)
		return Fail(error, "parcel checkpoint configuration differs");
	State candidate;
	auto real = [&](const char* name, double& x) {
		const V* v = field(name, V::Float64);
		if (!v) return false;
		x = v->GetFloat();
		return std::isfinite(x);
	};
	auto count = [&](const char* name, std::uint64_t& n) {
		const V* v = field(name, V::UnsignedInteger);
		if (!v) return false;
		n = v->GetIntegerArgument();
		return true;
	};
	const auto* finished = field("finished", V::Boolean);
	const auto* active = field("macro_active", V::Boolean);
	const auto* outputLedger = field("output_ledger", V::ByteString);
	const auto* parcels = field("parcels", V::ByteString);
	const auto* cells = field("cells", V::ByteString);
	const auto* ledger = field("ledger", V::ByteString);
	const auto* sources = field("last_sources", V::ByteString);
	if (!finished || !active || !outputLedger || !parcels || !cells || !ledger || !sources ||
	    !real("time", candidate.time) || !real("macro_start", candidate.macroStart) ||
	    !real("macro_end", candidate.macroEnd) || !real("segment_start", candidate.segmentStart) ||
	    !real("segment_end", candidate.segmentEnd) || !count("next", candidate.next) ||
	    !count("segment_count", candidate.segmentCount) || !count("segment_index", candidate.segmentIndex))
		return Fail(error, "missing parcel checkpoint fields");
	candidate.finished = finished->GetBoolean();
	candidate.macroActive = active->GetBoolean();
	if (candidate.next > c_.frames || candidate.finished != (candidate.next == c_.frames) || candidate.time < 0 ||
	    candidate.time > c_.OutputTime(c_.frames - 1) || (candidate.next == 0 && candidate.time != 0) ||
	    (candidate.next > 0 && candidate.time < c_.OutputTime(candidate.next - 1)) ||
	    (candidate.next < c_.frames && candidate.time > c_.OutputTime(candidate.next)) ||
	    candidate.segmentIndex > candidate.segmentCount || candidate.segmentCount > 1000000 ||
	    (candidate.macroActive &&
	     !(candidate.macroStart <= candidate.time && candidate.time <= candidate.macroEnd &&
	       candidate.macroStart < candidate.macroEnd)) ||
	    (candidate.segmentCount &&
	     !(candidate.macroActive && candidate.segmentStart <= candidate.time &&
	       candidate.time <= candidate.segmentEnd && candidate.segmentEnd <= candidate.macroEnd)) ||
	    (!candidate.macroActive &&
	     (candidate.segmentCount || candidate.segmentIndex || candidate.time != candidate.macroEnd)))
		return Fail(error, "inconsistent parcel checkpoint time state");
	GridFrame grid;
	if (!DecodeGrid(sources->GetBytes(), SimulationGridCodecBudget(), grid, error) ||
	    !ExchangeDomain(grid, ContinuumSourcesPort(), c_, candidate.domain, error))
		return Fail(error, "invalid parcel checkpoint source frame");
	std::uint64_t breakupBirthCount = 0;
	if (c_.liquidCoupled) {
		const auto* lbField = field("liquid_bridge", V::ByteString);
		const auto* lastLiqField = field("last_liquid_dep", V::ByteString);
		if (!lbField || !lastLiqField) return Fail(error, "missing liquid_coupled checkpoint fields");
		GridFrame liqGrid;
		if (!DecodeGrid(lastLiqField->GetBytes(), SimulationGridCodecBudget(), liqGrid, error) ||
		    !ExchangeDomain(liqGrid, LiquidDepositionPort(true), c_, candidate.liquidDomain, error))
			return Fail(error, "invalid liquid_coupled checkpoint deposition frame");
		Reader r{lbField->GetBytes()};
		const auto bound = r.Word();
		if (bound > 1) return Fail(error, "invalid liquid_bridge bound flag");
		candidate.liquidBound = bound == 1;
		breakupBirthCount = r.Word();
		candidate.lastConsumedBreakupTime = r.Real();
		const auto held = r.Word();
		if (held > 1) return Fail(error, "invalid liquid_bridge held flag");
		candidate.hasHeldBreakup = held == 1;
		candidate.heldBreakupOfferTime = r.Real();
		const auto nHeld = r.Word();
		if (nHeld > c_.maximumCount) return Fail(error, "invalid liquid_bridge held breakup count");
		candidate.heldBreakupParcels.resize(static_cast<std::size_t>(nHeld));
		for (Parcel& bp : candidate.heldBreakupParcels) {
			for (double& x : bp.position) x = r.Real();
			for (double& x : bp.velocity) x = r.Real();
			bp.mass = r.Real();
			bp.specificEnthalpy = r.Real();
			bp.multiplicity = r.Real();
		}
		auto readFloats = [&](std::vector<float>& dst) {
			const auto n = r.Word();
			if (n != 0 && n != candidate.liquidDomain.Cells()) return false;
			dst.resize(static_cast<std::size_t>(n));
			for (float& x : dst) x = static_cast<float>(r.Real());
			return r.valid;
		};
		auto readDoubles = [&](std::vector<double>& dst) {
			const auto n = r.Word();
			if (n != 0 && n != candidate.liquidDomain.Cells() && n != candidate.domain.Cells()) return false;
			dst.resize(static_cast<std::size_t>(n));
			for (double& x : dst) x = r.Real();
			return r.valid;
		};
		if (!readFloats(candidate.liquidPhi) || !readFloats(candidate.liquidPuddleFlag) ||
		    !readDoubles(candidate.liquidDepMass) || !readDoubles(candidate.liquidDepEnthalpy))
			return Fail(error, "malformed liquid_bridge payload");
		if (candidate.liquidPhi.size() != candidate.liquidPuddleFlag.size())
			return Fail(error, "mismatched liquid_bridge phi/puddle_flag lengths");
		for (float x : candidate.liquidPhi)
			if (!std::isfinite(x)) return Fail(error, "nonfinite liquid_bridge phi");
		for (float x : candidate.liquidPuddleFlag)
			if (!std::isfinite(x)) return Fail(error, "nonfinite liquid_bridge puddle_flag");
		const std::size_t depLen = candidate.liquidDepMass.size();
		if (candidate.liquidDepEnthalpy.size() != depLen)
			return Fail(error, "mismatched liquid_bridge deposition lengths");
		for (double x : candidate.liquidDepMass)
			if (!std::isfinite(x) || x < 0.0) return Fail(error, "invalid liquid_bridge deposition mass");
		for (double x : candidate.liquidDepEnthalpy)
			if (!std::isfinite(x)) return Fail(error, "nonfinite liquid_bridge deposition enthalpy");
		for (unsigned a = 0; a < 3; ++a) {
			if (!readDoubles(candidate.liquidDepMomentum[a]) || candidate.liquidDepMomentum[a].size() != depLen)
				return Fail(error, "malformed liquid_bridge momentum");
			for (double x : candidate.liquidDepMomentum[a])
				if (!std::isfinite(x)) return Fail(error, "nonfinite liquid_bridge deposition momentum");
		}
		if (!r.Done()) return Fail(error, "trailing bytes in liquid_bridge payload");
		candidate.lastLiquidDeposition = lastLiqField->GetBytes();
	}
	if (!ReadParcels(parcels->GetBytes(), c_, candidate.parcels, candidate.time, candidate.macroStart,
	                 breakupBirthCount) ||
	    !ReadCells(cells->GetBytes(), c_, candidate.domain, candidate.cells) ||
	    !ReadLedger(ledger->GetBytes(), candidate.domain, candidate.ledger) ||
	    !ReadLedger(outputLedger->GetBytes(), c_.grid, candidate.outputLedger) ||
	    candidate.outputLedger.size() != c_.Cells() || candidate.cells.size() != candidate.ledger.size() ||
	    (candidate.macroActive && candidate.cells.size() != candidate.domain.Cells()))
		return Fail(error, "invalid parcel checkpoint physics state");
	if (hasDepMeta) {
		const auto* depField = field("macro_dep", V::ByteString);
		if (!depField) return Fail(error, "missing macro_dep checkpoint field");
		Reader r{depField->GetBytes()};
		auto readOptVec = [&](std::vector<double>& dst) {
			const auto n = r.Word();
			if (n > candidate.parcels.Size()) return false;
			dst.resize(static_cast<std::size_t>(n));
			for (double& x : dst) x = r.Real();
			return r.valid;
		};
		if (!readOptVec(candidate.parcels.macroBirthOffset) || !readOptVec(candidate.parcels.macroDepositedMass))
			return Fail(error, "malformed macro_dep payload");
		for (unsigned a = 0; a < 3; ++a)
			if (!readOptVec(candidate.parcels.macroDepositedRemainingGravity[a]))
				return Fail(error, "malformed macro_dep gravity payload");
		if (!r.Done()) return Fail(error, "trailing bytes in macro_dep payload");
	}
	if (c_.surfaceCoupled) {
		const auto* sbField = field("surface_bridge", V::ByteString);
		const auto* topField = field("surface_topology", V::Text);
		const auto* lastSurfField = field("last_surface_dep", V::ByteString);
		if (!sbField || !topField || !lastSurfField) return Fail(error, "missing surface_coupled checkpoint fields");
		candidate.surfaceTopology = topField->GetText();
		candidate.lastSurfaceDeposition = lastSurfField->GetBytes();
		Reader r{sbField->GetBytes()};
		const auto bound = r.Word();
		if (bound > 1) return Fail(error, "invalid surface_bridge bound flag");
		candidate.surfaceBound = bound == 1;
		const auto nVerts = r.Word();
		if (nVerts > (std::uint64_t(1) << 28)) return Fail(error, "invalid surface_bridge vertex count");
		candidate.surfaceVertexCount = static_cast<std::uint32_t>(nVerts);
		auto readD = [&](std::vector<double>& dst, std::size_t maxN) {
			const auto n = r.Word();
			if (n > maxN) return false;
			dst.resize(static_cast<std::size_t>(n));
			for (double& x : dst) x = r.Real();
			return r.valid;
		};
		const std::size_t maxV3 = 3u * static_cast<std::size_t>(nVerts);
		if (!readD(candidate.surfacePositions, maxV3) || !readD(candidate.surfaceVelocities, maxV3))
			return Fail(error, "malformed surface_bridge vertex arrays");
		const std::size_t expectedV3 = candidate.surfaceBound ? maxV3 : 0u;
		if (candidate.surfacePositions.size() != expectedV3 || candidate.surfaceVelocities.size() != expectedV3)
			return Fail(error, "surface_bridge vertex array length mismatch");
		for (double x : candidate.surfacePositions)
			if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge position");
		for (double x : candidate.surfaceVelocities)
			if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge velocity");
		const auto nIdx = r.Word();
		if (nIdx > (std::uint64_t(1) << 28) || (nIdx > 0 && nVerts == 0))
			return Fail(error, "invalid surface_bridge index count");
		candidate.surfaceIndices.resize(static_cast<std::size_t>(nIdx));
		for (std::uint32_t& idx : candidate.surfaceIndices) {
			const auto v = r.Word();
			if (v >= nVerts) return Fail(error, "surface_bridge index out of range");
			idx = static_cast<std::uint32_t>(v);
		}
		for (double& x : candidate.surfaceAabbMin) {
			x = r.Real();
			if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge aabb min");
		}
		for (double& x : candidate.surfaceAabbMax) {
			x = r.Real();
			if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge aabb max");
		}
		if (!readD(candidate.surfaceDepMass, static_cast<std::size_t>(nVerts)) ||
		    !readD(candidate.surfaceDepEnthalpy, static_cast<std::size_t>(nVerts)))
			return Fail(error, "malformed surface_bridge deposition arrays");
		const std::size_t sDepLen = candidate.surfaceDepMass.size();
		if ((sDepLen != 0 && sDepLen != static_cast<std::size_t>(nVerts)) ||
		    candidate.surfaceDepEnthalpy.size() != sDepLen)
			return Fail(error, "mismatched surface_bridge deposition array lengths");
		for (double x : candidate.surfaceDepMass)
			if (!std::isfinite(x) || x < 0.0) return Fail(error, "invalid surface_bridge deposition mass");
		for (double x : candidate.surfaceDepEnthalpy)
			if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge deposition enthalpy");
		for (unsigned a = 0; a < 3; ++a) {
			if (!readD(candidate.surfaceDepMomentum[a], static_cast<std::size_t>(nVerts)) ||
			    candidate.surfaceDepMomentum[a].size() != sDepLen)
				return Fail(error, "malformed surface_bridge momentum arrays");
			for (double x : candidate.surfaceDepMomentum[a])
				if (!std::isfinite(x)) return Fail(error, "nonfinite surface_bridge deposition momentum");
		}
		if (!r.Done()) return Fail(error, "trailing bytes in surface_bridge payload");
	}
	if (c_.fireCoupled) {
		const auto* divField = field("macro_div", V::ByteString);
		if (!divField) return Fail(error, "missing fire_coupled macro_div checkpoint field");
		Reader r{divField->GetBytes()};
		const auto n = r.Word();
		if (n != candidate.cells.size()) return Fail(error, "invalid fire_coupled macro_div length");
		for (std::size_t i = 0; i < candidate.cells.size(); ++i) candidate.cells[i].macroDivIntegral = r.Real();
		if (!r.Done()) return Fail(error, "malformed fire_coupled macro_div payload");
	}
	if (c_.hasBedPlane) {
		const auto* bedField = field("bed_ledger", V::ByteString);
		const auto* lastBedField = field("last_bed", V::ByteString);
		if (!bedField || !lastBedField) return Fail(error, "missing bed_plane_z checkpoint fields");
		Reader r{bedField->GetBytes()};
		const auto n = r.Word();
		const std::size_t faces = std::size_t(candidate.domain.dimensions[0]) * candidate.domain.dimensions[1];
		if (n != 0 && n != faces) return Fail(error, "invalid bed_ledger checkpoint length");
		candidate.bedLedger.resize(static_cast<std::size_t>(n));
		for (auto& b : candidate.bedLedger) {
			b.mass = r.Real();
			b.enthalpy = r.Real();
			for (auto& v : b.momentum) v = r.Real();
		}
		if (!r.Done()) return Fail(error, "malformed bed_ledger checkpoint payload");
		candidate.lastBedDeposition = lastBedField->GetBytes();
	}
	candidate.lastSources = sources->GetBytes();
	s_ = std::move(candidate);
	started_ = true;
	return true;
}
bool ParcelSolver::SaveState(std::shared_ptr<const SolverStateToken>& token, std::string& error)
{
	if (!started_) return Fail(error, "no parcel state to snapshot");
	auto t = std::make_shared<Token>();
	t->owner = this;
	t->revision = revision_;
	t->state = s_;
	token = std::move(t);
	return true;
}
bool ParcelSolver::RestoreState(const SolverStateToken& token, std::string& error)
{
	const auto* t = dynamic_cast<const Token*>(&token);
	if (!configured_ || !t || t->owner != this || t->revision != revision_)
		return Fail(error, "parcel token belongs to another instance or configuration");
	s_ = t->state;
	started_ = true;
	return true;
}
} // namespace
bool RegisterParcelSolver(std::string& error)
{
	static std::mutex mutex;
	static bool registered = false;
	std::lock_guard<std::mutex> hold(mutex);
	if (registered) return true;
	if (!RegisterSolver(ParcelSolverId, [] { return std::unique_ptr<ISimulationSolver>(new ParcelSolver); }, error))
		return false;
	registered = true;
	return true;
}
}
}
