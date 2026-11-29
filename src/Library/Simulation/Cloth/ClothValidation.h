//////////////////////////////////////////////////////////////////////
//
//  ClothValidation.h - Analytic validation cases for the cloth model
//  (simulation M3a, docs/SIMULATION_SOLVER_CONTRACT.md)
//
//  Each runner builds a structured sheet with the given material,
//  triangulation and integrator, runs the model and compares it with a
//  reference computed here:
//    catenary     strip hanging between two supports at equal height, no
//                 bending; reference: the elastic catenary for the model's
//                 own 1-D stretch law (Irvine, Cable Structures, 1981, ch. 2,
//                 with Hooke's law replaced by St. Venant-Kirchhoff),
//                 integrated by composite Simpson quadrature.
//    cantilever   strip clamped at one end under its own weight; reference:
//                 the elastica B theta'' = -q (L - s) lambda cos theta,
//                 theta(0) = 0, theta'(L) = 0 (lambda: the model's axial
//                 stretch, about 1 + 1e-5), solved by shooting with RK4.
//    membrane     pretensioned rectangle, fixed edges, free (m,n) mode;
//                 reference: f = 1/2 sqrt((T_u (m/a)^2 + T_v (n/b)^2)/sigma).
//                 Frequency measured from zero crossings of the modal
//                 coordinate (cubic interpolation).
//    plate        square plate, simply supported or clamped, free
//                 fundamental mode; reference omega = lambda^2/a^2 sqrt(D/sigma)
//                 with lambda^2 = 2 pi^2 (simply supported) or 35.985
//                 (clamped; Leissa 1969 and later Ritz/superposition
//                 values 35.985-35.992), D = B (the model has no Poisson
//                 coupling in bending; see ClothModel.h).
//    energy       undamped membrane mode: energy change per period against
//                 the integrator's exact linear amplification factor.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_CLOTH_VALIDATION_H
#define RISE_SIMULATION_CLOTH_VALIDATION_H

#include "ClothModel.h"
#include <string>
#include <vector>

namespace RISE { namespace Simulation { namespace Cloth {

struct CaseResult {
	bool ok = false;              // the run completed
	std::string failure;          // why not
	double error = 0;             // relative error against the reference
	double measured = 0, reference = 0;
	double secondary = 0;         // case-specific (shape error, predicted value, ...)
	int resolution = 0;           // segments or cells across
	std::string detail;
	StepStats stats;
};

// ---------------------------------------------------------------- references

//! Elastica of a cantilever (clamped at s = 0, free at L) under a uniform
//! load q per unit area (weight) and rigidity B per unit width; axial
//! stretch from the model's St. Venant-Kirchhoff law with stiffness E (N/m),
//! or inextensible when E = 0.  Positions (x along the clamp direction, drop
//! downwards) at the requested reference arc lengths (ascending, in [0, L]).
bool ElasticaCantilever(double q, double rigidity, double length, double stretchStiffness, const std::vector<double>& s,
	std::vector<double>& x, std::vector<double>& drop, std::string& error);

//! Elastic catenary of unstretched length L0 between supports at equal
//! height, span S, weight w0 per unstretched length, axial law
//! T = EA lambda (lambda^2 - 1)/2.  Positions (x from the left support,
//! sag downwards) at material coordinates s in [0, L0].  Also returns H.
bool ElasticCatenary(double L0, double span, double w0, double EA, const std::vector<double>& s,
	std::vector<double>& x, std::vector<double>& sag, double& horizontal, std::string& error);

//! Energy ratio per oscillation period predicted by the linear analysis of
//! a scheme at omega*dt with N steps per period (implicit midpoint: 1).
double PredictedEnergyRatio(Scheme scheme, double omegaDt, double stepsPerPeriod);
//! Clamped square plate fundamental frequency parameter used as reference.
constexpr double ClampedSquarePlateLambda2 = 35.985;

// ---------------------------------------------------------------- cases

struct CaseSettings {
	Material material;
	Triangulation triangulation = Triangulation::Alternating;
	BendingModel bending = BendingModel::Lines;
	Scheme scheme = Scheme::BDF2;
	NewtonOptions newton;        // tolerance is overridden per case where the scale demands it
	int resolution = 20;         // segments along the strip or cells across the sheet
	double stepsPerPeriod = 0;   // 0: 2.5 * resolution
	double periods = 3;
};

CaseResult RunCatenary(const CaseSettings& settings);
CaseResult RunCantilever(const CaseSettings& settings, bool weft);
CaseResult RunMembraneMode(const CaseSettings& settings, int m, int n);
CaseResult RunPlate(const CaseSettings& settings, bool clamped);
//! Energy drift per period of the undamped (1,1) membrane mode: measured
//! = 1 - (energy ratio per period), reference = predicted loss; error is
//! |measured - reference| (absolute, in units of the oscillation energy).
CaseResult RunEnergyDrift(const CaseSettings& settings);

// ---------------------------------------------------------------- air drag cases (m3a.9)
//
// Quadratic normal drag against still air (ModelConfig::dragCoefficient), the
// material's Rayleigh damping on, no contact:
//   flat       square sheet (0.5 m) released from rest broadside to gravity:
//              m'' dv/dt = m'' g - rho C_d v^2 / 2 - alpha m'' v, in closed form
//              (v -> the terminal velocity, the positive root); error = |v(T) -
//              closed form| / terminal at T = max(1.5 s, 12 v_t / g) (`measured` v(T), `reference`
//              the terminal velocity, `secondary` the largest tilt of a vertex
//              normal, rad).
//   edge       the same sheet released edge-on (gravity in its plane): the drag
//              is along the normal only, so it falls as without air,
//              v = g/alpha (1 - e^(-alpha t)); error = relative velocity error at
//              T = 1 s (`secondary` the largest normal velocity, m/s).
//   swing      a square sheet pinned along one edge, released level: `measured`
//              the angle past vertical of the first swing, `secondary` the
//              second's, degrees (no analytic reference; the solver tests compare
//              it with and without air).
CaseResult RunDragFall(const CaseSettings& settings, double dragCoefficient, double airDensity, bool edgeOn);
CaseResult RunDragSwing(const CaseSettings& settings, double dragCoefficient, double airDensity, double duration);

// ---------------------------------------------------------------- plate air cases (m3a.11)
//
// The inclined-plate air model (ModelConfig::airModel Plate) in still air, the material's Rayleigh
// damping on, no contact, the same 0.5 m square sheet released from rest:
//   flat       broadside, the lift off (with it a sheet released flat glides off and tumbles, the falling
//              leaf): the terminal state sigma g = rho C_D v^2 / 2 + alpha sigma v (no tangential flow, so
//              no skin friction; the added mass slows the approach and cups the sheet on the way); error =
//              |v(T) - v_t| / v_t at T = max(1.5 s, 24 v_t / g_eff), g_eff = g sigma / (sigma + the largest
//              vertex added mass per area), steps of 1/240 s.
//   edge       edge-on (gravity in its plane) in a uniform updraft of 0.95 U_t (so that it sinks slowly and
//              stays near the origin): the terminal state of skin friction on both faces,
//              sigma g = rho C_f(U L / nu) U^2 + alpha sigma (U - 0.95 U_t) with U the speed relative to the gas
//              (the mass damping acts on the sheet's own speed) and L the side (EdgeOnTerminalSpeed); error = |U(T) - U_t| / U_t at T = ceil(24 U_t / g), steps of
//              1/60 s (`measured` U(T), `secondary` the largest normal velocity, m/s).
struct AirSettings {
	double dragCoefficient = StillAirDragCoefficient, density = StillAirDensity, viscosity = StillAirViscosity;
	double liftSlope = -1, skinFriction = -1, addedMass = 1;
};
//! The edge-on terminal speed above, relative to a gas rising at `updraft` (bisection on the monotone law).
double EdgeOnTerminalSpeed(double sigma, double alpha, double chord, const AirSettings& air, double updraft = 0);
CaseResult RunPlateFall(const CaseSettings& settings, const AirSettings& air, bool edgeOn);

//! Observed order from errors at successive refinements by a factor 2.
double ObservedOrder(double coarse, double fine);

// ---------------------------------------------------------------- contact cases
//
// Barrier contact (ClothContact.h), bake integrators (BDF2, backward Euler):
//   rest       strip lying on a frictionless plane (static): the barrier
//              forces against the weight, each vertex's gap against the
//              barrier law kappa |b'(z)| = sigma g, and gap > 0 everywhere;
//              `measured` is the gap z (above the offset), which tends to 0
//              (the gap to the offset) as dhat -> 0.
//   cylinder   heavy strip draped over a frictionless cylinder (static):
//              the wrapped elastica (contact arc of radius rho = R + xi + z*,
//              free parts B theta'' = -q (L/2 - s) cos theta with theta' = 1/rho
//              at lift-off and 0 at the free end; shooting on the lift-off
//              point).  error = max centre-line position error / (L/2).
//   incline    square sheet on a plane with gravity tilted by `angle`
//              (no damping): below the friction angle the sheet sticks, which
//              under smoothed friction is a creep at v = eps_v (1 - sqrt(1 -
//              tan(angle)/mu)) (error = |v - that| / eps_v, and v < eps_v); above it
//              slides with acceleration g (sin a - mu cos a) (error = relative
//              acceleration error over the second half of the run).
//   mesh       sheet falling and tumbling over a tilted cube given as a
//              triangle mesh (static, or rotating about the vertical): every
//              accepted step checked exactly for intersections along its
//              straight path, and the end gap > 0; error = violations.
//   bounce     sheet dropped flat onto a frictionless plane, undamped: the
//              largest rise of the total energy (kinetic + gravity + elastic
//              + barrier) above its initial value, over the drop energy.
struct ContactSettings {
	BarrierSettings barrier;
	double thickness = 0.002;    // xi, m
};
//! Gap z > 0 of the barrier equilibrium kappa |b'(z)| = pressure.
double BarrierEquilibriumGap(double pressure, double kappa, double dhat);
CaseResult RunContactRest(const CaseSettings& settings, const ContactSettings& contact);
CaseResult RunContactCylinder(const CaseSettings& settings, const ContactSettings& contact);
CaseResult RunContactIncline(const CaseSettings& settings, const ContactSettings& contact, double angle);
CaseResult RunContactMesh(const CaseSettings& settings, const ContactSettings& contact, bool rotating, double duration);
CaseResult RunContactBounce(const CaseSettings& settings, const ContactSettings& contact);
// ---------------------------------------------------------------- self-collision cases
//
// Cloth-cloth barrier contact (self_collision), bake integrators:
//   stack      two square layers (the upper a quarter cell off in plan) on a
//              frictionless plane, no friction between them, static: the plane
//              carries both weights and the lower layer the upper's (force
//              balance to the Newton tolerance; error = the larger relative
//              imbalance), and the gap between the layers above the offset lies
//              in (0, dhat) (`measured`: its mean, which tends to 0 with dhat).
//   incline    the upper layer resting on the lower (pinned) one, gravity
//              tilted by `angle`: sticks below atan(self_friction) as the
//              smoothed law's creep, slides above it at g (sin a - mu cos a)
//              (errors as for the contact incline).
//   hairpin    strip (16 bending lengths) folded over itself on a frictionless
//              plane, static: `measured` the loop height, `secondary` the
//              fold's reach past the free ends (for self-convergence studies;
//              no analytic reference, see docs/SIMULATION_SOLVER_CONTRACT.md).
//   fold       every accepted step checked exactly for intersections, cloth
//              against colliders and against itself, along its straight path
//              (scenario 0: a sheet dropped corner-first onto a sphere; 1: a
//              strip on a plane pushed into a fold by pins at its ends moving
//              toward each other); error = violations; `secondary` = steps with
//              cloth-cloth pairs within reach.
CaseResult RunSelfStack(const CaseSettings& settings, const ContactSettings& contact);
CaseResult RunSelfIncline(const CaseSettings& settings, const ContactSettings& contact, double angle);
CaseResult RunSelfHairpin(const CaseSettings& settings, const ContactSettings& contact);
CaseResult RunSelfFold(const CaseSettings& settings, const ContactSettings& contact, int scenario, double duration);
//! The elastica draped over a cylinder (see "cylinder" above): positions (x
//! from the top, y down from the top of the arc) at arc lengths s from the
//! centre; also the lift-off arc length.
bool ElasticaOverCylinder(double q, double rigidity, double halfLength, double rho, const std::vector<double>& s,
	std::vector<double>& x, std::vector<double>& y, double& liftOff, std::string& error);

} } }

#endif
