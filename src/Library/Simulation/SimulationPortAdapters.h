// Simulation M6: port adapters (the contract's IPortAdapter, SimulationHost.h)
// and their factory registry.  An adapter converts what one solver offers into
// what another accepts; adapters are pure functions of their input bytes
// (deterministic), state the label their output may carry and what they
// cover, and their identity (name, version, parameters) enters the cache key
// of the member fed through them (SimulationGroup.h).
//
// Built-in adapters (RegisterBuiltinPortAdapters):
//   unit_scale        field.v1 / transform.v1 / grid.v1 -> the same codec with other
//                     units: one scalar factor per channel from a small explicit table
//                     (UnitFactor), no unit algebra.  Exact up to binary32 rounding.
//   field_relabel     field.v1 -> field.v1 on the identical domain: channel names
//                     (and quantities) relabelled, values copied.  Exact.
//   rigid_surface     transform.v1 (a body) + its surface mesh (body frame) ->
//                     mesh.v2 world positions and velocities (v + w x r), inline
//                     topology: a moving collider surface.  Exact placement.
//   aerodynamic_drag  grid.v1 gas velocity (and density, or temperature by the ideal
//                     gas law) + a surface_state mesh (auxiliary) -> field.v1 per-vertex
//                     traction: quadratic drag on the relative velocity, normal and
//                     tangential coefficients stated.  A MODEL: preview.  Kept for
//                     compatibility (explicit, held over the macro step); cloth.shell
//                     m3a.11 takes the gas through gas_sample instead.
//   gas_sample        grid.v1 gas velocity, temperature (and density, or the ideal gas law)
//                     + a surface_state mesh (auxiliary) -> field.v1 per-vertex gas
//                     (density, temperature, velocity: cloth.shell's surface_air).  No
//                     load model.  Version 2 (m3a.11 M2): from a cache, the frames that
//                     bracket the accepting member's macro step, interpolated in time
//                     (advected by default; linear; or held), and by default a SYNTHETIC
//                     sub-grid velocity from a Smagorinsky estimate (channel turbulence):
//                     preview then; `turbulence none` keeps it predictive.
//   contact_reaction  field.v1 per-collider reaction (force, point, torque) ->
//                     field.v1 body_load over a body set.  Exact transfer.
#ifndef RISE_SIMULATION_PORT_ADAPTERS_H
#define RISE_SIMULATION_PORT_ADAPTERS_H

#include "SimulationHost.h"
#include <cstdint>
#include <functional>
#include <vector>

namespace RISE { namespace Simulation {

constexpr const char* SpeciesSourceRouterAdapterId = "species_source_router";
constexpr const char* UnitScaleAdapterId = "unit_scale";
constexpr const char* FieldRelabelAdapterId = "field_relabel";
constexpr const char* RigidSurfaceAdapterId = "rigid_surface";
constexpr const char* AerodynamicDragAdapterId = "aerodynamic_drag";
constexpr const char* GasSampleAdapterId = "gas_sample";
constexpr const char* ContactReactionAdapterId = "contact_reaction";

//! Host codec ceiling: min(half physical RAM, 32 GiB), 2 GiB when unknown.
//! Codec validation accounts for input, output and expansion within this ceiling.
std::size_t SimulationGridCodecBudget();
//! Semantically equivalent dense 8-cubed bricks on the union layout. Inactive
//! samples use the channel's raw background words. Failure preserves outputs.
bool CanonicalizeSparseGridPair(const Bytes& left, const Bytes& right,
 std::shared_ptr<const Bytes>& canonicalLeft, std::shared_ptr<const Bytes>& canonicalRight, std::string& error);

//! What a factory may read besides its parameters: the two port
//! declarations and the cache descriptions of the offering and accepting
//! members (their physical records, e.g. a rigid body's surface).
struct PortAdapterContext {
	const PortDeclaration* offer = nullptr;
	const PortDeclaration* accept = nullptr;
	const CacheDescription* offering = nullptr;
	const CacheDescription* accepting = nullptr;
};
using PortAdapterFactory = std::function<std::shared_ptr<const IPortAdapter>(const RISECBOR64::Value& parameters,
	const PortAdapterContext& context, std::string& error)>;

//! Process-wide, thread-safe; a duplicate id is refused.
bool RegisterPortAdapterFactory(const std::string& id, PortAdapterFactory factory, std::string& error);
//! An adapter instance for a connection (null with an error when the id is
//! unknown, the parameters are refused or the declarations do not fit).
std::shared_ptr<const IPortAdapter> CreatePortAdapter(const std::string& id, const RISECBOR64::Value& parameters,
	const PortAdapterContext& context, std::string& error);
std::vector<std::string> RegisteredPortAdapterFactories();
//! The built-in factories, and the parameterless ones (unit_scale,
//! field_relabel) also with RegisterPortAdapter so FindPortAdapter finds
//! them.  Idempotent.
bool RegisterBuiltinPortAdapters(std::string& error);

//! gas_sample's Smagorinsky estimate (m3a.11): the sub-grid kinetic energy (m^2/s^2) below a grid of
//! spacing `cell` (m) for the resolved strain-rate norm |S| = sqrt(2 S_ij S_ij) (1/s): Lilly's
//! equilibrium with C_s 0.17 and the Kolmogorov spectrum (C_K 1.6) above the cutoff pi / cell,
//! k = (3/2) C_K C_s^(4/3) pi^(-2/3) cell^2 |S|^2 (about 0.105 cell^2 |S|^2).
double SmagorinskySubgridEnergy(double cell, double strainNorm);

//! gas_sample's synthetic sub-grid velocity (m3a.11): random Fourier modes (Kraichnan's kinematic
//! turbulence), each divergence-free, on Shells logarithmic shells over [kc, Band kc] (kc = the grid's
//! cutoff pi / cell, rad/m) with the Kolmogorov -5/3 spectrum's shares (the last shell takes the tail),
//! Directions modes per shell; swept by the local resolved velocity and renewed over each shell's
//! Lagrangian integral time integralTime (kc / k)^(2/3) by overlapping realisations (sin^2 + cos^2
//! weights, so the variance is constant); each mode filtered by the vertex's patch (side `spacing`)
//! along the surface.  Every draw comes from a counter-based hash of (seed, shell, direction, window):
//! stateless, deterministic, independent of evaluation order and thread count.  Constructed for one
//! hold window [t0, t1] (a point in time when t1 <= t0); Velocity gives the field's mean over it (m/s)
//! at x for a sub-grid energy `energy` (m^2/s^2), the resolved velocity `mean` (m/s) and the surface's
//! unit normal (null: filter in 3-D).  A synthetic field: its statistics are the model's, its phases
//! are random (not a prediction of the unresolved flow).
class SubgridVelocityField {
public:
	static constexpr int Shells = 24;
	static constexpr int Directions = 4;
	static constexpr double Band = 64;
	SubgridVelocityField(double cutoff, double spacing, double integralTime, std::uint64_t seed, double t0, double t1);
	void Velocity(const double x[3], const double mean[3], const double* normal, double energy, double out[3]) const;
	std::size_t Modes() const { return modes_.size(); }
private:
	struct Mode {
		double wave[3], polarisation[3];
		double phase, amplitude, rate, s0, s1;
	};
	std::vector<Mode> modes_;
	double spacing_ = 0, t0_ = 0, t1_ = 0;
};

//! SHA-256 of canonical CBOR ["rise.simulation.adapter.v1", id, version, parameters].
std::string PortAdapterIdentity(const std::string& id, const std::string& version, const RISECBOR64::Value& parameters);

//! The scalar factor from one unit to another of the same quantity, from a
//! small explicit table (length m cm mm km in ft; velocity m/s cm/s mm/s km/h;
//! mass kg g; density kg/m^3 g/m^3 g/cm^3; force N kN mN; torque N m N mm;
//! pressure Pa kPa MPa bar; temperature K only; dimensionless 1).  Identical
//! units give 1.  False when the pair is not in the table.
bool UnitFactor(const std::string& from, const std::string& to, double& factor);

} }
#endif
