//////////////////////////////////////////////////////////////////////
//
//  FireSixFluxRadiationV2.h - Phase 3 V2 monotone 6-flux radiation
//  (Appendix A §4.2.2)
//
//  A pure function over frozen per-cell inputs; the V1 soot six-flux in
//  FireProductionSourceKernel.h is unchanged.
//
//  Model.  Six cardinal fluxes F_d (W/m^2), d in {+x,-x,+y,-y,+z,-z}.  A
//  cell of optical thickness tau = (kappa_Euler + kappa_spray) dx with
//  total emission e_tot (W/m^3) sends each direction F_out = T F_in + s,
//  T = exp(-tau), s = dx psi_0(tau) e_tot / 6, so a black isothermal state
//  has F_d = (2/3) sigma T^4 and G = sum_d F_d = 4 sigma T^4.  The cell
//  averages are G_c = psi_0 sum_d F_d,in + dx psi_1 e_tot with
//  psi_0 = (1 - e^-tau)/tau, psi_1 = (1 - psi_0)/tau (Taylor-guarded), so
//  kappa G - e summed over cells equals the net boundary inflow exactly.
//
//  Column closure.  Each 1D column is two O(N) passes plus the exact 2x2
//  closure F_in = rho F_out + B at its two ends (rho = 1 - eps,
//  B = eps (2/3) sigma T_w^4; an Open side is eps = 1 at the ambient, the
//  -z side with a bed is eps_bed at T_bed), with the cancellation-free
//  Delta_col = -expm1(-2 tau_col) + T^2 (eps_0 + eps_1 - eps_0 eps_1)
//  (> 1e-300, else (2/3) sigma T_col,mean^4), and periodic columns
//  F_in = E / Delta_per, Delta_per = -expm1(-tau_col) (> 1e-300, else the
//  same mean fallback).
//
//  Iteration.  The Euler emission starts from the sub-solution
//  e^(0) = 4 kappa_Euler Phi_floor and every flux from (2/3) Phi_floor,
//  Phi_floor = min(sigma T_floor^4, min_{kappa_spray>0} e_spray/(4 kappa_spray)),
//  T_floor = max(0, min(min_c T*_c, T_amb [Open sides], T_w [emitting walls],
//  T_bed^(0) [zero-irradiance bed root])).  Each sweep is three stages,
//  [x columns -> cell update] [y columns -> cell update]
//  [z columns + bed -> cell update]; a cell update solves on
//  [T_min,adm, T_max]
//    (H(T) - H*)/dt + alpha_esc 4 kappa_E sigma T^4 = R
//    R = kappa_E (psi_0 sum_d F_d,in + dx psi_1 e_spray)
//    alpha_esc = psi_0 + tau_spray psi_1
//  for the smallest binary64 T with a non-negative residual, and sets the
//  emission to 4 kappa_E sigma T^4 (interior), or to the energy-limited
//  (R - (H(T_bound) - H*)/dt)/alpha_esc at a bound (capped against the
//  bound's emission so the map stays monotone).  The root is an Illinois
//  (bracketed secant) iteration from the cell's warm lower bracket (its last
//  negative-residual T: R only rises), finished by bisection to adjacent
//  binary64 values, so the result does not depend on the path.  Every
//  operation of a sweep is monotone, so e^(k) >= e^(k-1) holds in binary64
//  for k >= 2; for k = 1 the seed carries a margin of 16 (N_max + 8) ulps
//  below Phi_floor (N_max the longest column), which covers one sweep's
//  transport round-off.  Columns and cells are independent within a stage,
//  so any worker count gives the same bits.
//
//  Conservative sweep.  After sweep k the (k+1) sweep runs every axis from
//  e^(k) + e_spray (the bed root solved against that sweep's closure, so bed
//  and radiation share T_bed^{m+1}), giving G and
//    Delta H_rad,c = dt (kappa_E G - e_E^(k)).
//
//  Stop rule (a deliberate deviation from §4.2.2).  The spec stops at the
//  first sweep M with dt |R^(M+1) - R^(M)| / max(1, C_T T^(M)) <= 1e-3
//  (C_T: chord heat capacity).  Here that test is necessary, and sweeping
//  then continues while the largest relative change of R and T_bed still
//  falls by at least 4x per sweep and is above 1e-14, up to M_max: weakly
//  coupled substeps publish the fixed point to round-off (stopping at 1e-3
//  leaves a spurious exchange of that order at Second-Law equilibrium, e.g.
//  over a bed seeded at T_bed^(0) < T), stiff ones stop as soon as the
//  criterion holds.  result.sweepsToCriterion and result.sweeps report both.
//  Acceptance is evaluated on the final, published iterate only:
//    the criterion (result.convergenceMeasure <= 1e-3),
//    H* + Delta H_rad < H(T_max), H* + Delta H_rad >= H(T_min,adm),
//    -coneLower <= Delta H_rad <= coneUpper (when supplied),
//    the bed root at the published closure.
//  Failing any, or not converging in M_max sweeps, is a retryable rejection
//  (halve trialStep; never a coupling veto).  Invalid input fails closed.
//
//  Spray sync.  delta q = (kappa_spray G - e_spray) - spray_rad_net_rate
//  (+ the staggered carry in / dt) is the radiation the spray did not take;
//  it is clamped so the cell's total change stays admissible (at or above
//  H(T_min,adm), strictly below H(T_max), inside the cone headroom when
//  supplied, which the sync must respect like any other source) and the
//  clamped part is added to the gas: radiationEnthalpyDelta =
//  Delta H_rad + dt delta q_eff, so gas + served spray + boundary close
//  exactly.  The clip is a coupling veto (implicit policy) or the
//  radSyncCarry (staggered policy).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_SIX_FLUX_RADIATION_V2_H
#define RISE_SIMULATION_FIRE_SIX_FLUX_RADIATION_V2_H

#include "FireCharBedV2.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! (§4.2.2): Taylor-guarded cell escape moments
		//! psi_0(tau) = (1 - e^-tau)/tau, psi_1(tau) = (1 - psi_0(tau))/tau
		//! (psi_0(0) = 1, psi_1(0) = 1/2); NaN for a negative or NaN tau.
		double FireSixFluxPsi0(double opticalThickness);
		double FireSixFluxPsi1(double opticalThickness);

		//! (§4.2.2): per-side column closure.  Sides are ordered
		//! -x, +x, -y, +y, -z, +z; Periodic must be set on both sides of an axis.
		enum class FireSixFluxBoundaryV2 : std::uint8_t
		{
			Open=0u,       // transparent to the ambient at ambientTemperatureK
			Wall=1u,       // F_in = (1 - eps_w) F_out + eps_w (2/3) sigma T_w^4
			Periodic=2u    // Delta_per = -expm1(-tau_col)
		};

		//! (§4.2.2): the frozen inputs of one substep's sweep, cell-major
		//! (z*ny+y)*nx+x.  `cellEnthalpy` evaluates H_s,c(T) at the cell's frozen
		//! composition (Lane A supplies it from the V2 record); it must be
		//! non-decreasing in T and thread-safe, and H*_c must equal
		//! cellEnthalpy(T*_c) to 1e-8 of H(T_max) - H(T_min).  Spray emission
		//! needs spray absorption (Kirchhoff).  A bed must use the same accepted
		//! bracket and substep.
		struct FireSixFluxRadiationV2Input
		{
			std::array<std::size_t,3> dims{{0u,0u,0u}};
			double cellWidthM=0.0;
			double timeStepS=0.0;
			double ambientTemperatureK=0.0;
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
			std::array<FireSixFluxBoundaryV2,6> boundary{{FireSixFluxBoundaryV2::Open,
				FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open,
				FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open}};
			std::array<double,6> wallEmissivity{{0.0,0.0,0.0,0.0,0.0,0.0}};
			std::array<double,6> wallTemperatureK{{0.0,0.0,0.0,0.0,0.0,0.0}};
			const std::vector<double>* eulerAbsorptionPerM=nullptr;     // kappa*_Euler,c (HITEMP + soot)
			const std::vector<double>* sprayAbsorptionPerM=nullptr;     // kappa*_spray,c (null: 0)
			const std::vector<double>* sprayRadEmitWPerM3=nullptr;      // e^real_spray,c (null: 0)
			const std::vector<double>* sprayRadNetRateWPerM3=nullptr;   // served spray_rad_net_rate (null: 0)
			const std::vector<double>* startTemperatureK=nullptr;       // T*_c
			const std::vector<double>* startSensibleEnthalpyJPerM3=nullptr; // H*_s,c
			std::function<bool(std::size_t cell,double temperatureK,double& enthalpyJPerM3)> cellEnthalpy;
			//! §2.2.3 step 3: the remaining alpha_sub enthalpy headroom of each cell
			//! after chem + interphase + saturation (J/m^3, >= 0; null: only the
			//! [T_min,adm, T_max] bracket is checked).
			const std::vector<double>* coneLowerHeadroomJPerM3=nullptr;
			const std::vector<double>* coneUpperHeadroomJPerM3=nullptr;
			//! Staggered policy: the spray-sync clip becomes radSyncCarry (no veto);
			//! implicit policy: any clip raises couplingVeto.
			bool staggeredPolicy=false;
			//! radSyncCarryJPerM3 from the previous substep, drained first (null: 0).
			const std::vector<double>* radSyncCarryInJPerM3=nullptr;
			//! The -z floor bed co-iterated at the same T_bed (null: no bed).  With a
			//! bed, boundary[4] must be Wall; the bed's emissivity replaces wallEmissivity[4].
			const FireCharBedV2StepInput* bed=nullptr;
			unsigned int maximumSweeps=64u;                             // M_max
			unsigned int workerCount=1u;
			//! Diagnostics: called after the seed (sweep 0) and after every
			//! Gauss-Seidel sweep k with the Euler emission e_E^(k).
			std::function<void(unsigned int sweep,const std::vector<double>& eulerEmissionWPerM3)> sweepObserver;
		};

		//! (§4.2.2): the conservative (M+1) sweep's publication.
		struct FireSixFluxRadiationV2Result
		{
			std::vector<double> radiationEnthalpyDeltaJPerM3;  // dt (kappa_E G - e_E) + dt delta q_eff, per cell
			std::vector<double> incidentRadiationWPerM2;       // G_c^real (radiation_G)
			std::vector<double> eulerEmissionWPerM3;           // e_E^(M)
			std::vector<double> radiationTemperatureK;         // T_c^(M) of the last cell update
			std::vector<double> spraySyncRateWPerM3;           // delta q_spray-sync^eff
			std::vector<double> spraySyncClipWPerM3;           // delta q - delta q^eff (carry / veto)
			std::vector<double> radSyncCarryJPerM3;            // staggered: dt * clip; implicit: zeros
			std::vector<FireCharBedV2ColumnResult> bedColumns; // at T_bed^{m+1}; empty without a bed
			//! Net radiant power into the domain through each side (W; -x,+x,-y,+y,-z,+z;
			//! the -z entry includes the bed), sum_faces (F_in - F_out) dA.
			std::array<double,6> boundaryNetInflowW{{0.0,0.0,0.0,0.0,0.0,0.0}};
			unsigned int sweeps=0u;                            // M (sweeps used)
			unsigned int sweepsToCriterion=0u;                 // first sweep meeting the 1e-3 test (0: never)
			double convergenceMeasure=0.0;                     // the 1e-3 test's value on the published iterate
			unsigned int workersUsed=0u;                       // min(workerCount, FireWorkerCapacity())
			bool retryableRejection=false;                     // stiffness or cone breach: halve trialStep
			bool couplingVeto=false;                           // a clipped spray-sync rate (policy implicit)
			std::string rejectionReason;
		};

		//! (§4.2.2): the monotone sub-solution 6-flux solve.  Returns false (with
		//! `error`) only for invalid input; a retryable rejection returns true with
		//! retryableRejection set and the publication vectors empty.
		bool SolveFireSixFluxRadiationV2(
			const FireSixFluxRadiationV2Input& input,
			FireSixFluxRadiationV2Result& result,
			std::string* error=nullptr );
	}
}

#endif
