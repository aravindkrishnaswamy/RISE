//////////////////////////////////////////////////////////////////////
//
//  ClothModel.h - The cloth model of simulation M3a: a structured sheet,
//  its energies and the implicit time integrators
//
//  Sheet: a rectangle in material coordinates (u = warp, v = weft) meshed
//  as a regular grid of nu x nv vertices, each cell split into two right
//  triangles.  Triangulation "alternating" flips the diagonal in a
//  checkerboard (the union-jack pattern); "consistent" uses the same
//  diagonal everywhere.  The choice matters for bending (see the hinge
//  calibration below and docs/SIMULATION_SOLVER_CONTRACT.md).
//
//  Energies (all in material coordinates, thickness-integrated):
//   * Membrane: orthotropic St. Venant-Kirchhoff on constant-strain
//     triangles.  F = Ds Dm^-1 (3x2), Green strain E = (F^T F - I)/2,
//     W = A0/2 e^T C e with e = (E11, E22, 2 E12) and the plane-stress
//     orthotropic C from E_warp, E_weft, G, nu_12.
//   * Bending, two discretisations on the structured mesh (hu, hv the cell
//     sides), both calibrated so that a quadratic surface
//     w = (a u^2 + 2 b u v + c v^2)/2 has energy density
//     (B_warp a^2 + B_weft c^2 + 2 sqrt(B_warp B_weft) b^2)/2, i.e. an
//     orthotropic plate with D11 = B_warp, D22 = B_weft, D66 =
//     sqrt(B_warp B_weft)/2 and D12 = 0 (no Poisson coupling in bending):
//     - "lines" (default): every vertex row and column is a discrete rod,
//       E = k |kappa b|^2 per interior vertex of the line with the curvature
//       binormal kappa b = 2 e1 x e2 / (|e1||e2| + e1.e2) (Bergou et al. 2008;
//       |kappa b| = 2 tan(psi/2), psi the turning angle), k = B_warp w_j/(2 hu)
//       along rows (w_j the row's share of the width: hv, hv/2 on the edges)
//       and B_weft w_i/(2 hv) along columns; twist from the diagonal hinges
//       below.  Rows and columns see total (normal plus in-plane) curvature.
//     - "hinges": discrete-shell hinges on every interior edge, E = k theta^2
//       (theta the dihedral angle), k = B_warp hv/(2 hu) on edges along v,
//       B_weft hu/(2 hv) on edges along u.  Consistent but not stable on
//       either structured triangulation (a grid-scale mode between rows
//       softens it; docs/SIMULATION_SOLVER_CONTRACT.md); kept for the record.
//     Diagonal hinges (both models): k = sqrt(B_warp B_weft) hu hv/(hu^2+hv^2).
//     Clamp correction: an element one of whose wings is entirely pinned
//     represents curvature over half a cell and gets twice the stiffness.
//     Gradients exact; Hessians Gauss-Newton (2k J^T J).
//   * Lumped mass: areal density times the vertex's tensor-product
//     trapezoid area (hu hv inside, halves on edges, quarters at corners).
//   * Gravity, a constant or per-vertex pressure (follower, frozen per step),
//     per-vertex traction, Rayleigh damping D = alpha M + beta K(x_n)
//     (calibrated), and air: m3a.9's quadratic normal drag (explicit, frozen
//     per step; AirModel::Normal) or m3a.11's inclined plate (AirModel::Plate):
//     a dissipation potential Phi(v(x)) / c in the step (v(x) = c (x - xtilde),
//     c the scheme's damping scale) and added mass m_a n n^T in the inertia
//     along the sheet's normal over the added-mass length (m3a.12), with its
//     configuration dependence (AddedMassForce) explicit.
//   * Contact: a C2 penalty in the depth d = thickness - signed distance
//     against planes, spheres and axis-aligned boxes, stiffness k = k_c A_i:
//     k d^3/(6 delta) for d < delta = thickness/2, then quadratic
//     (k d^2/2 - k delta d/2 + k delta^2/6).  Interactive quality only: no
//     continuous collision detection, no friction.
//   * Pins: Dirichlet vertices, fixed or following a prescribed rigid motion.
//
//  Time integration minimises an incremental potential per step,
//    Phi(x) = |x - xhat|^2_M / (2 hhat^2) + E(x) - f.(x - x_n) + c/2 |x - xtilde|^2_D,
//  by Newton with a backtracking line search.  Each solve first uses the
//  exact membrane Hessian (the inertia term usually keeps the total positive
//  definite); when the linear solver finds it indefinite or the direction is
//  not a descent direction it switches to the projected Hessian (the
//  membrane's stress in the geometric term clamped to its positive part).
//  Bending Hessians are Gauss-Newton and contact drops its curvature term in
//  both.  The gradient is always exact, so converged solutions are those of
//  the unmodified problem; the modifications change only the path.  Backward Euler, BDF2 with
//  variable steps (backward-Euler first step) and implicit midpoint share
//  this machinery.  A step that does not converge is retried as two half
//  steps (variable-step BDF2 keeps second order across the change).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_CLOTH_MODEL_H
#define RISE_SIMULATION_CLOTH_MODEL_H

#include "ClothMaterial.h"
#include "ClothLinearAlgebra.h"
#include <atomic>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace RISE { namespace Simulation { namespace Cloth {

using V3 = std::array<double,3>;

enum class Triangulation { Alternating, Consistent };
enum class BendingModel { Lines, Hinges };
enum class Scheme { BackwardEuler, BDF2, ImplicitMidpoint };
enum class LinearSolver { Auto, ConjugateGradient, Direct, MultigridCG };
const char* TriangulationName(Triangulation t);
const char* BendingModelName(BendingModel b);
const char* SchemeName(Scheme s);
const char* LinearSolverName(LinearSolver s);

class BarrierContact;
struct ContactFrame;
struct ContactPair;
struct KinematicStage;

struct SheetSpec {
	double sizeU = 1, sizeV = 1;                 // rest size in material coordinates, m
	std::uint32_t verticesU = 51, verticesV = 51;
	Triangulation triangulation = Triangulation::Alternating;
	BendingModel bending = BendingModel::Lines;
	V3 origin{{0, 0, 0}};
	V3 axisU{{1, 0, 0}}, axisV{{0, 0, -1}};      // world directions of u and v (orthonormal)
	double stretchU = 1, stretchV = 1;           // initial placement stretch (prestress when pinned)
};

enum class HingeKind : std::uint8_t { Warp, Weft, Diagonal };
struct Hinge {
	std::uint32_t v[4];  // edge x0,x1; x2 opposite in (x0,x1,x2); x3 opposite in (x1,x0,x3)
	double stiffness = 0;
	HingeKind kind = HingeKind::Diagonal;
};
struct Rod {
	std::uint32_t v[3];  // consecutive vertices of a row (Warp) or column (Weft)
	double stiffness = 0;
	HingeKind kind = HingeKind::Warp;
};
struct Triangle {
	std::uint32_t v[3];  // counter-clockwise in (u, v)
	double dmInv[4];     // inverse of [X1-X0, X2-X0] in material coordinates, row-major
	double area = 0;     // rest area, m^2
};

struct Sheet {
	SheetSpec spec;
	double hu = 0, hv = 0;
	std::vector<double> materialU, materialV; // per vertex, m
	std::vector<Triangle> triangles;
	std::vector<Hinge> hinges;
	std::vector<Rod> rods;
	std::vector<double> mass, area;           // per vertex: kg, rest dual area m^2
	std::vector<double> initial;              // 3 per vertex, world positions
	std::uint32_t Vertices() const { return spec.verticesU*spec.verticesV; }
	std::uint32_t Index(std::uint32_t i, std::uint32_t j) const { return i + spec.verticesU*j; }
};
bool BuildSheet(const SheetSpec& spec, const Material& material, Sheet& sheet, std::string& error);

//! A rigid motion sampled from outside the model (the scene, through the
//! solver contract's ISceneInputs::SampleTransform). At never fails: a source
//! error is latched by the implementation and reported by the solver after
//! the step, which then fails.
class TransformTrack {
public:
	virtual ~TransformTrack() = default;
	//! The rigid map x -> R x + c at time t (R row-major, proper orthonormal).
	virtual void At(double t, double rotation[9], double translation[3]) const = 0;
};

//! A rigid motion sampled at the ends of `pieces` equal sub-intervals of [t0, t1]
//! (and at time 0) and interpolated between them: rotation at a constant rate
//! about the sampled relative rotation's axis, translation of the frame origin
//! linearly.  The within-stage path of a scene-transform motion in the kinematic
//! continuation (ClothSystem::KinematicStages), so that the many path
//! evaluations of the collision detection do not each sample the scene.
class SampledTrack final : public TransformTrack {
public:
	//! `start` (optional): the pose at t0 is taken from it instead of the source,
	//! so that consecutive stages join without a jump.
	SampledTrack(const TransformTrack& source, double t0, double t1, int pieces, const TransformTrack* start = nullptr);
	void At(double t, double rotation[9], double translation[3]) const override;
private:
	std::vector<double> times_;
	std::vector<std::array<double,12>> poses_; // rotation (row-major) then translation
	std::vector<std::array<double,4>> steps_;  // per piece: unit axis and angle of R_{k+1} R_k^T
	std::array<double,12> zero_;               // the pose at time 0
};

struct Motion {
	enum class Type { Fixed, Translate, Rotate, Oscillate, Track };
	Type type = Type::Fixed;
	V3 vector{{0, 0, 0}};   // Translate: velocity (m/s); Oscillate: amplitude (m)
	V3 center{{0, 0, 0}};   // Rotate: point on the axis
	V3 axis{{0, 1, 0}};     // Rotate: unit axis
	double rate = 0;        // Rotate: rad/s
	double frequency = 0;   // Oscillate: Hz
	//! Track: rest positions (time 0) move by the track's map at t composed
	//! with the inverse of its map at time 0; velocities by a central
	//! difference over 2 microseconds.
	std::shared_ptr<const TransformTrack> track;
	V3 Position(const V3& rest, double t) const;
	V3 Velocity(const V3& rest, double t) const;
	//! The rigid map from time t0 to t1 applied to a point x (where a point
	//! at x at time t0 is at time t1).
	V3 Advance(const V3& x, double t0, double t1) const;
	//! Bound on the speed of a point at x at time t0 along the motion until t1,
	//! times (t1 - t0): the Lipschitz constant of the path in the stage
	//! parameter (exact bound for translate, rotate and oscillate; Track:
	//! estimated from 16 chords with a factor 1.5).
	double PathBound(const V3& x, double t0, double t1) const;
	bool Moving() const { return type != Type::Fixed; }
};
struct PinGroup {
	std::vector<std::uint32_t> vertices;
	Motion motion;
};
struct Collider {
	enum class Type { Plane, Sphere, Box, Cylinder };
	Type type = Type::Plane;
	V3 a{{0, 0, 0}}, b{{0, 1, 0}}; // plane: point, unit normal; sphere: centre; box: min, max;
	                               // cylinder (infinite): point on the axis, unit axis
	double radius = 0;
	//! Signed distance (positive outside), its gradient and, when `hessian` is
	//! given, its Hessian (3x3 row-major; valid outside the shape).
	double Distance(const V3& x, V3& gradient, double* hessian = nullptr) const;
};

//! A triangle-mesh collider: rest vertices moved by a rigid prescribed motion.
struct MeshCollider {
	std::vector<double> vertices;          // 3 per vertex, positions at motion time 0 (m)
	std::vector<std::uint32_t> triangles;  // 3 per triangle
	Motion motion;
	std::string sceneInput;                // the scene input it was sampled from at t = 0 (empty: inline)
};

enum class ContactModel { Penalty, Barrier };
const char* ContactModelName(ContactModel c);

//! Barrier contact (bake quality; ClothContact.h).
struct BarrierSettings {
	double stiffness = 1e5;          // kappa, N/m^3: energy kappa A b(z) per unit cloth area
	double activation = 1e-3;        // d-hat, m: the barrier acts for 0 < z < d-hat
	double friction = 0.3;           // Coulomb coefficient (static = kinetic)
	double frictionVelocity = 1e-3;  // eps_v, m/s: slip speed below which friction is smoothed (sticking)
	bool selfCollision = false;
	double selfFriction = 0.3;       // Coulomb coefficient between cloth layers (self-collision)
};

// m3a.9: the cloth solver's default air (cloth_simulation's drag_coefficient and air_density).
// C_d of a thin flat plate broadside to the flow at the Reynolds numbers of cloth (1e3-1e5),
// where separation is fixed at the sharp edges: 1.17-1.18 square or disc, rising to about 1.2
// at aspect ratio 5 (Hoerner, Fluid-Dynamic Drag, 1965, ch. 3; from memory, not checked);
// the aerodynamic_drag adapter's normal coefficient is the same 1.2.  rho: the ISA sea-level
// density at 15 C and 101325 Pa.
constexpr double StillAirDragCoefficient = 1.2;
constexpr double StillAirDensity = 1.225;   // kg/m^3

// m3a.11: the inclined-plate air model (AirModel::Plate; the solver's default).  Per vertex, with the
// unit normal n and the gas velocity u frozen at the step's start, the relative velocity r = u - v is
// split into its normal part w = r.n and tangential part r_t; the air load is
//   F = 1/2 rho A (C_La |r_t,0| w + C_D |w| w) n  +  rho A C_f(Re) |r_t| r_t
// (normal force: attached-flow lift, linear in the tilt and the cross-flow, plus broadside drag, so that
// C_N(alpha) = C_La sin(alpha) cos(alpha) + C_D sin^2(alpha); skin friction on both faces), with |r_t,0| the
// tangential speed at the step's start (the lift's skew dependence on r_t lagged per step).  It is the
// gradient of the convex dissipation potential PlateAirPotential, minimised implicitly with the step's
// other terms.  Added air mass m_a n n^T per vertex (the same frozen n) joins the inertia.
enum class AirModel { Normal, Plate };
const char* AirModelName(AirModel a);
constexpr double StillAirViscosity = 1.789e-5;       // Pa s: ISA dynamic viscosity at 288.15 K
constexpr double StillAirTemperature = 288.15;       // K: ISA sea level
constexpr double MaxLiftSlope = 6.283185307179586;   // 1/rad: the thin aerofoil's 2 pi, a flat plate's upper bound (m3a.11)
constexpr double MaxSkinFriction = 0.1;             // Blasius 1.328 / sqrt(Re) at Re 176 (m3a.11 bound)
constexpr double SutherlandTemperature = 110.4;      // K: Sutherland's constant for air
constexpr double FrictionTransitionReynolds = 5e5;   // laminar -> turbulent mean skin friction
//! Sutherland's law: mu(T) = mu_288 (T/288.15)^(3/2) (288.15 + S)/(T + S).
double SutherlandViscosity(double temperature, double viscosity288);
//! Lift slope (per radian) of a flat wing of aspect ratio AR (Helmbold): 2 pi AR / (2 + sqrt(AR^2 + 4));
//! pi AR / 2 for AR -> 0 (slender wing), 2 pi for AR -> infinity (thin aerofoil).
double HelmboldLiftSlope(double aspectRatio);
//! Mean skin-friction coefficient of one face of a flat plate at Re = U L / nu: laminar Blasius
//! 1.328 / sqrt(Re) up to FrictionTransitionReynolds, then 0.074 Re^-0.2 - K / Re with K chosen so the
//! two meet at the transition (the Prandtl-Schlichting mixed boundary layer).
double SkinFrictionCoefficient(double reynolds);
//! The fraction of a thin aerofoil's lift carried ahead of the chord fraction xi (0 = leading edge):
//! the integral of the chordwise loading (2/pi) sqrt((1 - xi)/xi) (mean 1 over the chord, centre of
//! pressure at the quarter chord), (2/pi) (asin(sqrt(xi)) + sqrt(xi (1 - xi))).
double ThinAerofoilLoading(double xi);
//! One vertex's air over a step (frozen at its start).
struct PlateAir {
	V3 normal{{0, 0, 1}};    // unit normal
	V3 massNormal{{0, 0, 1}}; // m3a.12: the added mass's direction, the sheet's normal over the added-mass length
	V3 gas{{0, 0, 0}};       // gas velocity, m/s
	double lift = 0;         // 1/2 rho A C_La |r_t,0|, N s/m
	double drag = 0;         // 1/2 rho A C_D, N s^2/m^2
	double friction = 0;     // rho A, kg/m (both faces: 2 x 1/2 rho A C_f)
	double nuOverL = 0;      // kinematic viscosity / chord, m/s (Re = |r_t| / nuOverL)
	double cf = -1;          // a constant C_f per face (>= 0), or -1: SkinFrictionCoefficient(Re)
};
//! The dissipation potential Phi(v) of the plate air load at cloth velocity v (J/s): its negative
//! gradient is the force F above, `gradient` = dPhi/dv, `hessian` (row-major 3x3) = d2Phi/dv2, symmetric
//! positive semidefinite (Phi is convex in v); either may be null.
double PlateAirPotential(const PlateAir& air, const V3& velocity, V3* gradient, double* hessian);

struct ModelConfig {
	Material material;
	V3 gravity{{0, -9.81, 0}};
	std::vector<PinGroup> pins;
	std::vector<Collider> colliders;
	std::vector<MeshCollider> meshColliders; // barrier contact only
	ContactModel contact = ContactModel::Penalty;
	BarrierSettings barrier;
	double contactStiffness = 1e5;  // penalty: N/m^3 (per unit vertex area per unit depth)
	double contactThickness = 0.002; // m: penalty offset; barrier: the cloth's distance offset xi
	double pressure = 0;            // Pa on the front face, pushing along -normal
	// Quadratic normal air drag against still air, -1/2 rho C_d |A_q| (v.n)|v.n| n per vertex (A_q the
	// vertex's area vector).  0 here (a model in vacuum, as the validation cases build it); the
	// solver's default is still air (StillAirDragCoefficient, StillAirDensity).
	double dragCoefficient = 0, airDensity = 1.2;
	// m3a.11: Normal is m3a.9's explicit drag above; Plate the implicit inclined-plate model (the
	// solver's default; here Normal so that a model built with only dragCoefficient behaves as before).
	// Neither acts without air (dragCoefficient 0 or airDensity 0: a vacuum).
	AirModel airModel = AirModel::Normal;
	double liftSlope = -1;          // C_La per radian; negative: HelmboldLiftSlope of the local aspect ratio
	double skinFriction = -1;       // C_f per face; negative: SkinFrictionCoefficient(Re)
	double airViscosity = StillAirViscosity;   // Pa s at 288.15 K (Sutherland's law at a gas port's temperature)
	double addedMass = 0;           // scale of the local added-mass estimate (Plate only; the solver's default is 1)
	bool damping = true;            // apply the material's Rayleigh damping
};

//! One Newton iteration, for diagnostics (NewtonOptions::trace).
struct NewtonTrace {
	double time = 0, h = 0;        // the step's start and length
	int iteration = 0, lineSearch = 0; // backtracking halvings of the accepted trial (-1: none accepted)
	double residual = 0, phi = 0, slope = 0;
	double ccdAlpha = 1, alpha = 0; // CCD bound and the accepted fraction of the Newton direction
	bool projected = false, gradientStep = false;
	std::size_t candidates = 0, active = 0; // contact pairs in the segment's list, pairs within the barrier's reach
	double gap = 0;                // smallest gap d - xi at the iterate
	std::uint32_t worst = 0;       // the vertex with the largest residual
};

struct NewtonOptions {
	//! Diagnostics only (never changes results): called after every Newton iteration.
	std::function<void(const NewtonTrace&)> trace;
	//! When it becomes true the step fails at its next Newton or CG iteration, without halving (the
	//! solver is being thrown away).  Never changes a step that finishes.
	const std::atomic<bool>* abandon = nullptr;
	int maxIterations = 50;
	double tolerance = 1e-6;        // converged when max_i |grad_i| / m_i <= tolerance (m/s^2)
	double cgTolerance = 1e-5;      // relative CG residual
	int cgIterations = 4000;
	LinearSolver solver = LinearSolver::Auto;
	bool requireConvergence = true; // false: accept the iterate after maxIterations (interactive)
	bool exactHessianFirst = true;  // try the unprojected Hessian before the projected one
	bool lagHessian = false;        // modified Newton: keep the first iteration's Hessian (and its
	                                // preconditioner) for the whole solve (interactive)
	int maxHalvings = 4;
};

struct StepStats {
	int newtonIterations = 0, cgIterations = 0, directSolves = 0, halvings = 0, unconverged = 0, projections = 0;
	int solves = 0;                 // Newton solves finished
	int ccdLimited = 0;             // line searches whose first trial CCD shortened
	int carried = 0;                // steps that carried vertices with a moving collider
	int stages = 0;                 // kinematic stages (moving pins or colliders with barrier contact)
	int preconditionerFallbacks = 0; // m3a.10: projected solves by block-Jacobi CG (no multigrid on the pattern part)
	double residual = 0;            // last residual (m/s^2)
	double residualSum = 0;         // sum of the final residuals of finished solves
	std::string lastHalving;        // why the latest halved step failed, and when (log)
	void Add(const StepStats& o) {
		newtonIterations += o.newtonIterations; cgIterations += o.cgIterations; directSolves += o.directSolves;
		halvings += o.halvings; unconverged += o.unconverged; projections += o.projections; residual = o.residual;
		solves += o.solves; residualSum += o.residualSum; ccdLimited += o.ccdLimited; carried += o.carried;
		stages += o.stages; preconditionerFallbacks += o.preconditionerFallbacks;
		if (!o.lastHalving.empty()) lastHalving = o.lastHalving;
	}
};

class ClothSystem {
public:
	bool Initialize(const Sheet& sheet, const ModelConfig& config, std::string& error);
	const Sheet& GetSheet() const { return sheet_; }
	const ModelConfig& Config() const { return config_; }
	std::uint32_t Vertices() const { return sheet_.Vertices(); }
	bool Fixed(std::uint32_t v) const { return fixed_[v] != 0; }

	//! Threads for assembly and the linear solver (1: the caller only).  Results
	//! are bitwise the same for any count (ClothParallel.h).
	void SetThreads(unsigned threads);
	unsigned Threads() const { return pool_ ? pool_->Threads() : 1; }

	//! x = initial placement (pins at time t), v = pin velocities, history cleared.
	void Reset(double t);
	//! One step of length h from `time` (pins, loads and collider state at the
	//! step's times).  Returns false only when the step and its halvings fail.
	bool Step(double h, Scheme scheme, const NewtonOptions& options, StepStats& stats, std::string& error);
	//! Static equilibrium from the current x by damped pseudo-time continuation
	//! (stages with a mass term |x - x_k|^2_M / (2 tau^2), tau growing by 4) then
	//! full Newton (unless `finish` is false: a problem with free rigid modes,
	//! such as a sheet on a frictionless plane, keeps the last stage's mass
	//! term).  Leaves v = 0.
	bool SolveStatic(const NewtonOptions& options, StepStats& stats, std::string& error,
		double tau0 = 0.01, int stages = 8, bool finish = true, int stageIterations = 25);

	// State (public for the solver's checkpoint and for validation).
	std::vector<double> x, v, xPrev, vPrev;
	double hPrev = 0, time = 0;
	bool havePrev = false;
	std::vector<double> portPressure;  // per vertex, Pa (empty: none)
	std::vector<double> portTraction;  // 3 per vertex, Pa (empty: none)
	std::vector<double> portForce;     // M7e: 3 per vertex, N (empty: none)
	//! m3a.11: the gas at each vertex for the plate air model (the cloth's surface_air port): density
	//! kg/m^3, temperature K, velocity m/s (3 per vertex).  Empty: still air (airDensity, airViscosity).
	std::vector<double> portAirDensity, portAirTemperature, portAirVelocity;
	//! m3a.11 (gas_sample version 2): the sub-grid kinetic energy (m^2/s^2) the gas carries at each vertex,
	//! when its `turbulence` channel is present (empty: none).  Held and checkpointed with the gas, not
	//! read by the air model: a synthetic sub-grid velocity is already part of portAirVelocity.
	std::vector<double> portAirTurbulence;
	//! m3a.11: the plate air model acts on this system's steps (Plate, with air, outside the linear model).
	bool PlateAirActive() const;
	//! m3a.11 (diagnostics and validation): each vertex's air over a step that starts at (pos, vel), and
	//! its added mass (kg; zero without the plate model or with addedMass 0) along air[q].massNormal (m3a.12:
	//! the normal of q's added-mass patch, the mass m_a,q s, AddedMassForce).  Pinned vertices get none.
	void PlateAirTerms(const std::vector<double>& pos, const std::vector<double>& vel, std::vector<PlateAir>& air,
		std::vector<double>& addedMass) const;
	//! The plate air force (3 per vertex, N) at cloth velocity `vel` with the air frozen at (pos, vel0).
	void PlateAirForce(const std::vector<double>& pos, const std::vector<double>& vel0, const std::vector<double>& vel,
		std::vector<double>& force) const;
	//! m3a.11: the added mass's dependence on the configuration.  The air's kinetic energy is
	//! T_a = sum_q 1/2 m_a,q s(|abar_q| / P_q) (nbar_q . v_q)^2 (m3a.12): abar_q the vector area of q's patch
	//! (the grid's vertices within half its added-mass length along u and v, clipped to the sheet),
	//! nbar_q = abar_q / |abar_q|, P_q the patch's area at the start and s = PatchCoherence.  The step holds
	//! that mass along nbar at its start, and this is what that leaves out of Lagrange's equations,
	//! G = dT_a/dx - (dM/dt) v (3 per vertex, N), evaluated at (pos, vel) and applied explicitly over the
	//! step (the distributed counterpart of a plate's Munk moment): with it the air's inertia exchanges
	//! energy with the sheet's motion instead of creating it.  A patch's vector area depends only on its
	//! boundary, so G turns at the patch's rate, not a cell's: explicit, it is stable for steps up to about
	//! m''/(rho |v . n|) whatever the mesh (m3a.11's per-vertex normals turned at the cell's rate and limited
	//! the step to the cell's crossing time over the added-to-cloth mass ratio).
	void AddedMassForce(const std::vector<double>& pos, const std::vector<double>& vel, std::vector<double>& force) const;
	//! The local added-mass length per vertex (m): added mass = addedMass rho A this.
	const std::vector<double>& AddedMassLength() const { return addedMassLength_; }
	//! M7e (coupling): the cloth's linearised response for a partner that solves its
	//! motion implicitly (liquid.mac's coupled sheets): `force` (3 per vertex, N) is
	//! the force at the current state without the port loads (gravity, the
	//! configured pressure and drag at v, contact, minus the elastic gradient);
	//! `stiffness` is the projected elastic Hessian at x (membrane and bending, the
	//! matrix the Rayleigh damping scales; pinned rows and columns kept, contact
	//! curvature left out).  Never changes results.
	void Mechanics(std::vector<double>& force, BlockMatrix& stiffness) const;
	//! The pattern Mechanics' stiffness has (values zero).
	const BlockMatrix& StiffnessPattern() const { return pattern_; }
	//! M7e (coupling): until EndLinear, the membrane and bending energies are the
	//! quadratic model about the current x, E0 + g0 . d + d^T K0 d / 2 (d = x - x0;
	//! g0 the elastic gradient, K0 the projected Hessian of Mechanics, both rounded
	//! to binary32 as surface_mechanics and surface_stiffness carry them), and the
	//! Rayleigh damping uses K0: the dynamics a partner's linearised copy of the
	//! cloth integrates (liquid.mac's implicit sheets), so the cloth and that copy
	//! take the same steps.  Contact stays exact.
	//! M7h: by default the model is corotational (CorotatedElements in
	//! ClothLinearAlgebra.h): each element's g0 and K0 (rounded to binary32 as
	//! surface_elements carries them) turn with the element's rotation, set at
	//! each step's start from the predicted positions x + h v; SetCorotated(false)
	//! keeps m7e's rotation-blind model (for the measured contrast).
	void BeginLinear();
	//! m7i: rounds x and v to binary32 (the precision of the offered state; with a partner's copy of
	//! the linear model, so that the cloth and the copy continue from the same values).
	void RoundState();
	void EndLinear() { linear_ = false; }
	bool Linear() const { return linear_; }
	const std::vector<double>& LinearOrigin() const { return linearX0_; }
	//! Restores the linear model about `x0` (a checkpoint taken inside it).
	void BeginLinearAt(const std::vector<double>& x0);
	void SetCorotated(bool corotated) { corotated_ = corotated; }
	bool Corotated() const { return corotated_; }
	//! M7h: the elements of the corotational model about `pos` (binary32 values,
	//! frames built, rotations the identity): what surface_elements carries.
	void LinearElements(const std::vector<double>& pos, CorotatedElements& out) const;
	//! The same elements in the same order, connectivity only (kind, vertices, count): O(elements).
	template <class Visit> void VisitElements(Visit&& visit) const
	{
		for (const Triangle& t : sheet_.triangles) visit(CorotatedElements::Membrane, t.v, 3);
		for (const Hinge& h : sheet_.hinges) visit(CorotatedElements::Hinge, h.v, 4);
		for (const Rod& r : sheet_.rods) visit(CorotatedElements::Rod, r.v, 3);
	}
	//! M7h: the largest angle (rad) between the last step's element rotations and
	//! the rotations at the current x (0 outside the corotational model).
	double RotationLag() const;
	//! Phase 4 (§6.5): conservatively apply end-of-macro-step wet mass (kg) and
	//! momentum impulse (kg*m/s) per vertex, with exact BDF2 history shift and
	//! per-triangle compression-allowance refresh.
	bool ApplySurfaceDeposition(const std::vector<double>& dm, const std::vector<double>& dP, std::string& error);
	//! M6 (coupling): called after every accepted step (each part of a halved one)
	//! with the contact frame of its final Newton solve, the new positions and the
	//! step length (the cloth solver's collider_reaction port); never changes results.
	std::function<void(const ContactFrame&, const std::vector<double>&, double)> stepObserver;

	// Barrier contact (null without it) and diagnostics for validation.
	const BarrierContact* Barrier() const { return barrier_.get(); }
	//! Smallest gap d - xi over the barrier's pairs at x with colliders at time t (infinity without contact).
	double ContactGap(const std::vector<double>& x, double t) const;
	//! Total barrier force on the cloth at x (N), colliders at time t.
	V3 ContactForce(const std::vector<double>& x, double t) const;
	//! Barrier energy at x (no friction), colliders at time t.
	double ContactEnergy(const std::vector<double>& x, double t) const;
	//! Exact check of the straight path x0 -> x1 against the colliders at time t.
	bool PathIntersectionFree(const std::vector<double>& x0, const std::vector<double>& x1, double t, std::string& detail) const;
	//! Exact check of a step: the cloth on the straight path x0 -> x1 while each
	//! mesh collider vertex moves on its chord from its position at t0 to t1
	//! (and, with self-collision, cloth against cloth).
	bool PathIntersectionFree(const std::vector<double>& x0, const std::vector<double>& x1, double t0, double t1,
		std::string& detail) const;
	//! Cloth-cloth pairs within the barrier's reach at x (0 without self-collision).
	std::size_t SelfContactPairs(const std::vector<double>& x) const;
	//! Barrier force on each cloth vertex (3 per vertex, N; no friction), colliders at time t.
	void ContactForces(const std::vector<double>& x, double t, std::vector<double>& forces) const;

	// Diagnostics.
	double ElasticEnergy(const std::vector<double>& positions) const; // membrane + bending
	void ElasticGradient(const std::vector<double>& positions, std::vector<double>& gradient) const;
	double KineticEnergy(const std::vector<double>& velocities) const;
	double GravityPotential(const std::vector<double>& positions) const;
	void VertexNormals(const std::vector<double>& positions, std::vector<double>& normals) const;
	//! Projected elastic Hessian (membrane + bending) at `positions`, pinned rows/cols
	//! replaced by identity.  Equals the linearised operator at a flat unstressed state.
	void ElasticHessian(const std::vector<double>& positions, BlockMatrix& h) const;
	//! Solves A x = b with the configured solver policy (for validation).
	//! `reuse`: `a` is the matrix of the previous call, unchanged (keeps its factor or preconditioner).
	bool Solve(const BlockMatrix& a, const std::vector<double>& b, std::vector<double>& solution,
		const NewtonOptions& options, bool preferDirect, StepStats& stats, bool* indefinite = nullptr,
		bool reuse = false) const;

private:
	struct Potential {
		double inertia = 0;                 // 1/hhat^2 (0: none)
		std::vector<double> xHat;
		double dampingScale = 0;            // c (0: no damping term)
		std::vector<double> xTilde;
		std::vector<double> force, xRef;    // constant external force and its reference point
		bool useDamping = false;
		std::shared_ptr<ContactFrame> contact; // barrier contact state (null: none)
		double traceH = 0;                  // the step's length (diagnostics)
		// m3a.11: the plate air load (empty: none) as a dissipation potential in the velocity
		// v(x) = dampingScale (x - xTilde) of every scheme, and the added mass along each air normal.
		std::vector<PlateAir> air;
		std::vector<double> addedMass;
	};
	double Evaluate(const Potential& p, const std::vector<double>& pos, std::vector<double>* gradient,
		BlockMatrix* hessian, bool project) const;
	double ElementEnergies(const std::vector<double>& pos, std::vector<double>* gradient, BlockMatrix* hessian,
		bool contact, double allowance, bool perTriInertia = false, double inertia = 0.0) const;
	void UpdateTriangleMinDensity();
	bool Newton(const Potential& p, std::vector<double>& pos, const NewtonOptions& options, bool preferDirect,
		StepStats& stats, std::string& error) const;
	bool StepOnce(double h, Scheme scheme, const NewtonOptions& options, StepStats& stats, std::string& error);
	bool Kinematic() const;  // barrier contact with moving pins or mesh colliders
	bool KinematicStages(Potential& p, double tNext, std::vector<double>& guess, const NewtonOptions& options,
		StepStats& stats, std::string& error);
	std::string DescribeBlock(const ContactFrame& f, const std::vector<double>& pos, const KinematicStage& stage,
		const ContactPair& blocking, double t) const;
	bool StepRecursive(double h, Scheme scheme, const NewtonOptions& options, int depth, StepStats& stats,
		std::string& error);
	//! h > 0: the step the force is held over; the drag on a vertex is then limited to what stops its
	//! normal motion in that step (m3a.9; inactive unless h rho C_d |v.n| / (2 m''_q) > 1).
	//! m3a.11: `normalDrag` false leaves m3a.9's explicit drag out (the plate model replaces it).
	void ExternalForce(const std::vector<double>& pos, const std::vector<double>& vel, std::vector<double>& f, bool ports = true,
		double h = 0, bool normalDrag = true) const;
	void PinTargets(double t, std::vector<double>& pos, std::vector<double>* vel) const;
	void MaskFixed(BlockMatrix& h) const;

	Sheet sheet_;
	ModelConfig config_;
	double c11_ = 0, c12_ = 0, c22_ = 0, c66_ = 0;
	bool hasWetMass_ = false;
	std::vector<double> triMinDensity_;
	std::vector<char> fixed_;
	std::vector<int> pinGroup_;               // per vertex: group index or -1
	BlockMatrix pattern_, damping_;
	std::vector<std::array<std::size_t,9>> triSlots_;
	std::vector<std::array<std::size_t,16>> hingeSlots_;
	std::vector<std::array<std::size_t,9>> rodSlots_;
	std::vector<double> hingeScale_, rodScale_; // clamp correction (1 or 2)
	std::vector<double> addedMassLength_;     // m3a.11: per vertex, m (Initialize)
	std::vector<double> restThirds_;          // m3a.11: per vertex, the rest triangles' thirds, m^2
	std::vector<std::uint32_t> massPatch_;    // m3a.12: per vertex i0, i1, j0, j1 of its added-mass patch
	std::vector<double> massPatchArea_;       // m3a.12: per vertex the patch's sum of |a_j| at the start, m^2
	//! m3a.12: per vertex area vectors a_q = sum of the incident triangles' e1 x e2 / 6 at pos (and their
	//! rates at vel when `rate` is given).
	void AreaVectors(const std::vector<double>& pos, const std::vector<double>* vel, std::vector<double>& area,
		std::vector<double>* rate) const;
	//! m3a.12: out_q = sum over q's patch of in_j (3 per vertex), and its transpose (out_j = sum over the
	//! patches that contain j of in_q).
	void PatchSum(const std::vector<double>& in, std::vector<double>& out) const;
	void PatchSpread(const std::vector<double>& in, std::vector<double>& out) const;
	//! m3a.12: vertex q's added mass before the coherence (kg): addedMass rho length area; 0 when pinned.
	double BaseAddedMass(std::uint32_t q) const;
	//! m3a.12: a patch's share of its added mass by r = |abar| / P (1 for r >= 1/2, 4 r (1 - r) below), and
	//! its slope ds/dr.
	static double PatchCoherence(double r, double* slope);
	std::vector<std::uint32_t> order_;        // banded ordering
	double directCost_ = 0;                   // dofs * bandwidth^2 under order_
	mutable GridMultigrid multigrid_;         // CG preconditioner on the sheet's grid
	std::shared_ptr<ParallelPool> pool_;
	std::shared_ptr<BarrierContact> barrier_;
	// Elements by colour (greedy, in element order): the elements of one colour
	// share no vertex, so they assemble in parallel without conflicts.
	std::vector<std::vector<std::uint32_t>> triColors_, hingeColors_, rodColors_;
	mutable std::vector<double> elementEnergy_; // per element: triangles, hinges, rods
	mutable EnvelopeCholesky factor_;         // the last direct factorisation (m3a.8)
	mutable bool factorValid_ = false;
	bool fatal_ = false;                      // the last StepOnce failed in a way halving cannot cure
	// M7e: the linear model (BeginLinear).
	bool linear_ = false;
	std::vector<double> linearX0_, linearG0_;
	BlockMatrix linearK0_;
	// M7h: the corotational model (the default) and its stiffness at the step's rotations.
	bool corotated_ = true;
	CorotatedElements elements_;
	BlockMatrix rotatedK_;
	const BlockMatrix& LinearStiffness() const { return corotated_ ? rotatedK_ : linearK0_; }
	void PenaltyContact(const std::vector<double>& pos, std::vector<double>* gradient, BlockMatrix* hessian, double& energy) const;
};

} } }

#endif
