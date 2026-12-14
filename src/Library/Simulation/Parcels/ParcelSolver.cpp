// Phase 1 CPU parcels: solver-owned state, host-owned publication and lifetime.
#include "ParcelSolver.h"
#include "ParcelParameterSchema.h"
#include "ParcelDeposition.h"
#include "ParcelPorts.h"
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
	double emissionRate = 0, frameRate = 30;
	DecimalRate outputHz, emissionHz;
	double BirthTime(std::uint64_t sequence) const
	{
		if (sequence < count) return 0;
		const auto event = sequence - count + 1;
		const double nominal = static_cast<double>(event) / emissionRate;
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
	bool ValidPopulation(std::uint64_t size, double time) const
	{
		if (size < count || size > maximumCount) return false;
		if (emissionRate == 0) return size == count;
		return (size == count || BirthTime(size - 1) <= time) && BirthTime(size) > time;
	}
	unsigned workers = 1;
	std::uint8_t producerTag = 0;
	bool fireCoupled = false;
	bool hasBedPlane = false;
	double bedPlaneZ = 0;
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
		else if (p.name == "bed_plane_z")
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
		    !(p.name == "target_species" && canonical.GetText() == "native") &&
		    !(p.name == "fire_coupled" && !canonical.GetBoolean()) &&
		    !(p.name == "bed_plane_z" && canonical.GetText().empty()))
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
	if (c.emissionRate > 0 && (!c.outputHz.Set(c.frameRate) || !c.emissionHz.Set(c.emissionRate)))
		return Fail(error, "cannot represent parcel rates as round-trip decimals");
	// Burnt-out entries retain their stable IDs, so budget the entire run.
	const double births = std::ceil(c.OutputTime(c.frames - 1) * c.emissionRate);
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
	if (const auto* bedZ = values.Find("bed_plane_z"); bedZ && bedZ->GetType() == V::Text && !bedZ->GetText().empty()) {
		char* end = nullptr;
		const double zVal = std::strtod(bedZ->GetText().c_str(), &end);
		if (!end || *end != '\0' || !std::isfinite(zVal) || std::fabs(zVal) > 1e12)
			return Fail(error, "invalid bed_plane_z value");
		c.hasBedPlane = true;
		c.bedPlaneZ = zVal;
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
	bool BindMedium(IPortExchange*, GridFrame&, std::string&);
	bool BeginMacro(double, IPortExchange*, std::string&);
	bool BuildSources(Bytes&, double, const std::vector<CellLedger>&, const GridDomain&, std::string&) const;
	bool BuildBedDeposition(Bytes&, double, const std::vector<BedLedgerCell>&, const GridDomain&, std::string&) const;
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
	const auto i = parcels.nextSequence;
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
	started_ = true;
	return true;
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
	}
	for (;;) {
		if (s_.macroActive && s_.time == s_.macroEnd) {
			if (!BuildSources(s_.lastSources, s_.macroEnd - s_.macroStart, s_.ledger, s_.domain, error))
				return false;
			if (c_.hasBedPlane &&
			    !BuildBedDeposition(s_.lastBedDeposition, s_.macroEnd - s_.macroStart, s_.bedLedger, s_.domain, error))
				return false;
			s_.macroActive = false;
			s_.segmentCount = s_.segmentIndex = 0;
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
			return c_.emissionRate > 0 ? c_.BirthTime(s_.parcels.nextSequence) : std::numeric_limits<double>::max();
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
		if (!AdvanceDepositedParcels(c_.substance, s_.domain, s_.parcels, s_.cells, dt, macroDt, increment,
		                             c_.workers, error, lag, c_.fireCoupled))
			return false;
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
					s_.bedLedger[face].momentum[a] += totalM * s_.parcels.velocity[a][i] * invArea;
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
bool ReadParcels(const Bytes& bytes, const Config& c, ParcelState& p, double time, double macroStart)
{
	Reader r{bytes};
	const auto count = r.Word();
	if (!c.ValidPopulation(count, time) || count > bytes.size() / 80) return false;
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
		if (i >= c.count && c.BirthTime(i) > macroStart) {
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
	return RISECBOR64::Encode(V::MapValue(std::move(fields)), state, &error);
}
bool ParcelSolver::Restore(const Bytes& bytes, std::string& error)
{
	started_ = false;
	if (!configured_) return Fail(error, "configure parcels before Restore");
	V value;
	const std::size_t expectedFields = 17u + (c_.fireCoupled ? 1u : 0u) + (c_.hasBedPlane ? 2u : 0u);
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
	if (!ReadParcels(parcels->GetBytes(), c_, candidate.parcels, candidate.time, candidate.macroStart) ||
	    !ReadCells(cells->GetBytes(), c_, candidate.domain, candidate.cells) ||
	    !ReadLedger(ledger->GetBytes(), candidate.domain, candidate.ledger) ||
	    !ReadLedger(outputLedger->GetBytes(), c_.grid, candidate.outputLedger) ||
	    candidate.outputLedger.size() != c_.Cells() || candidate.cells.size() != candidate.ledger.size() ||
	    (candidate.macroActive && candidate.cells.size() != candidate.domain.Cells()))
		return Fail(error, "invalid parcel checkpoint physics state");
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
