// Phase 1 deterministic standalone population and continuum exchange.
#include "ParcelParameterSchema.h"
#include "ParcelSolver.h"
namespace RISE {
namespace Simulation {
namespace {
ParameterSchema BuildSchema()
{
	ParameterSchema s;
	s.solverId = ParcelSolverId;
	s.summary =
	    "CPU dispersed parcels with per-droplet thermodynamics, deterministic continuum-source deposition and replayable points. Initial and continuous births use the authored position or a static mesh sampled at time zero.";
	auto add = [&](const char* name, SchemaType type, const char* def, const char* units, const char* doc,
	               double lo, double hi) -> SchemaParameter& {
		s.parameters.emplace_back();
		auto& p = s.parameters.back();
		p.name = name;
		p.type = type;
		p.defaultText = def;
		p.units = units;
		p.doc = doc;
		if (type == SchemaType::Real || type == SchemaType::Count) {
			p.hasRange = true;
			p.minimum = lo;
			p.maximum = hi;
		}
		return p;
	};
	add("backend", SchemaType::Enum, "cpu", "", "Portable CPU backend", 0, 0).values = {"cpu"};
	add("substance", SchemaType::Enum, "water", "", "One physical substance for this parcel population", 0, 0)
	    .values = {"water", "propane", "heptane", "ice", "char_ember"};
	add("target_species", SchemaType::Enum, "native", "",
	    "Eulerian fuel used for preview sensible enthalpy and thermal limits; native preserves physical identity",
	    0, 0)
	    .values = {"native", "CH4", "C3H8", "C7H16,n-heptane", "H2O"};
	add("frames", SchemaType::Count, "121", "", "Number of output frames including time zero", 1, 1000000);
	add("frame_rate", SchemaType::Real, "30", "Hz", "Output rate; frame i is at i / frame_rate", 1e-6, 1000000);
	add("substeps", SchemaType::Count, "8", "", "Synchronized substeps per output interval", 1, 100000);
	add("workers", SchemaType::Count, "1", "", "CPU run-control count; never part of the cache key", 1, 256).keyed =
	    false;
	add("parcel_count", SchemaType::Count, "1", "", "Number of initially co-located super-parcels", 0, 1000000);
	add("emission_rate", SchemaType::Real, "0", "1/s",
	    "Super-parcels emitted per second after the initial population, first at emission_start + 1/rate", 0, 1000000);
	add("emission_start", SchemaType::Real, "0", "s",
	    "Time when continuous emission begins (keyed only when > 0)", 0, 1e9);
	add("emission_end", SchemaType::Real, "0", "s",
	    "Optional time when continuous emission stops; 0 means unlimited (keyed only when > 0)", 0, 1e9);
	add("producer_tag", SchemaType::Count, "0", "", "Low eight bits of stable parcel IDs", 0, 255);
	add("radius", SchemaType::Real, "0.0001", "m", "Physical radius of one droplet", 1e-9, 10);
	add("multiplicity", SchemaType::Real, "1", "1", "Droplets represented by one parcel", 1, 1e12);
	add("temperature", SchemaType::Real, "", "K",
	    "Initial condensed temperature; volatile substances must not exceed boiling", 200, 5000);
	add("liquid_fraction", SchemaType::Real, "1", "1", "Initial liquid fraction at the melt plateau", 0, 1);
	add("position", SchemaType::Vector3, "0 0 0", "m", "Initial parcel position", 0, 0);
	add("velocity", SchemaType::Vector3, "0 0 0", "m/s", "Initial parcel velocity", 0, 0);
	add("gravity", SchemaType::Vector3, "0 0 -9.80665", "m/s^2", "Uniform gravitational acceleration", 0, 0);
	add("grid_nx", SchemaType::Count, "1", "", "Continuum grid cells in x", 1, 2147483647);
	add("grid_ny", SchemaType::Count, "1", "", "Continuum grid cells in y", 1, 2147483647);
	add("grid_nz", SchemaType::Count, "1", "", "Continuum grid cells in z", 1, 2147483647);
	add("grid_origin", SchemaType::Vector3, "0 0 0", "m", "Center of the first continuum cell", 0, 0);
	add("cell_width", SchemaType::Real, "1", "m", "Continuum cell width", 1e-8, 1000000);
	add("ambient_temperature", SchemaType::Real, "300", "K", "Unbound medium temperature", 200, 5000);
	add("ambient_density", SchemaType::Real, "1.1766", "kg/m3", "Unbound gas density", 1e-12, 1e6);
	add("ambient_molar_mass", SchemaType::Real, "28.97", "kg/kmol", "Unbound gas EOS mean molar mass", 2, 200);
	add("ambient_vapor_fraction", SchemaType::Real, "0", "1", "Unbound mass fraction of this substance's vapor", 0,
	    1);
	add("ambient_velocity", SchemaType::Vector3, "0 0 0", "m/s", "Unbound gas velocity", 0, 0);
	add("ambient_viscosity", SchemaType::Real, "0.00001846", "Pa*s", "Unbound dynamic viscosity", 1e-12, 10);
	add("ambient_conductivity", SchemaType::Real, "0.02624", "W/(m*K)", "Unbound thermal conductivity", 1e-12, 1e6);
	add("ambient_cp", SchemaType::Real, "1006", "J/(kg*K)", "Carrier heat capacity used by the parcel shadow solve",
	    1, 1e6);
	add("ambient_diffusivity", SchemaType::Real, "", "m2/s", "Vapor diffusivity", 1e-12, 100);
	add("radiation_G", SchemaType::Real, "0", "W/m2", "Incident radiative irradiance", 0, 1e12);
	add("pressure", SchemaType::Real, "101325", "Pa",
	    "Ambient pressure; currently the substance record reference pressure", 1, 1e9);
	add("head_floor", SchemaType::Real, "200", "K",
	    "Macro-step thermal headroom floor. Defaults to the substance minimum.", 200, 5000);
	add("fire_coupled", SchemaType::Bool, "FALSE", "",
	    "Enable fire-manifold carrier molar-mass bounds [16, 45] kg/kmol and |dt_macro * S_div| <= 0.45 macro divergence cap when two-way coupled to fire.methane",
	    0, 0);
	add("bed_plane_z", SchemaType::Text, "", "m",
	    "Optional horizontal floor z-coordinate for 2D bed_deposition capture (empty = disabled)", 0, 0);
	add("liquid_floor_z", SchemaType::Text, "", "m",
	    "Optional floor z-coordinate for dry-floor puddle nucleation into liquid_deposition (empty = existing puddles only; keyed only when set)",
	    0, 0);
	add("liquid_coupled", SchemaType::Bool, "FALSE", "",
	    "Phase 4: enable liquid_state puddle re-absorption, breakup_parcels ingestion, and liquid_deposition offer (keyed only when TRUE)",
	    0, 0);
	add("surface_coupled", SchemaType::Bool, "FALSE", "",
	    "Phase 4: enable surface_state mesh collision capture and surface_deposition offer (keyed only when TRUE)",
	    0, 0);
	s.chunkFields.push_back(
	    {"emitter",
		 SchemaChunkField::Kind::ObjectReference,
		 false,
		 "",
		 {},
		 "Static mesh sampled at time zero, with deterministic area-weighted placement for each initial and emitted parcel."});
	s.translate = [](const SchemaFieldValues& fields, SchemaTranslation& out, std::string& error) {
		const auto found = fields.find("emitter");
		if (found == fields.end() || found->second.empty()) return true;
		if (found->second.size() != 1 || found->second[0].empty()) {
			error = "emitter requires one scene object";
			return false;
		}
		out.parameters.emplace_back("emitter_input", RISECBOR64::Value::String(found->second[0]));
		out.sceneInputs.push_back(found->second[0]);
		return true;
	};
	s.outputs = {{"parcels", "points.v1",
	              "Stable IDs, centers, velocities, effective radii, temperature, mass and multiplicity"},
	             {"continuum_sources", "grid.v1", "Nine signed source-rate and optical-state channels"}};
	return s;
}
const ParameterSchema& Schema()
{
	static const ParameterSchema schema = BuildSchema();
	return schema;
}
}
const ParameterSchema& ParcelParameterSchema()
{
	return Schema();
}
bool RegisterParcelParameterSchema(std::string& error)
{
	return RegisterSolverSchema(ParcelSolverId, &Schema, error);
}
}
}
