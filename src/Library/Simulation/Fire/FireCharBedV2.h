//////////////////////////////////////////////////////////////////////
//
//  FireCharBedV2.h - Phase 3 V2 2D bed (Appendix A §4.4.2)
//
//  The carrier-subtracted PrescribedInlet bed of the V2 manifold.  Pure
//  functions on a frozen substep-start bed state bedState^m: the caller
//  (the V2 source authority, inside the trialStep halving loop) commits
//  the tentative columns only after the substep is accepted.  The V1
//  (Phase 2) bed in FireWetCompanion.* and Bed/CharBedColumn.* is not
//  touched: the V2 column root below is its own function, with the Phase 2
//  char record and fuel liquid proxy (CharBed::DefaultMaterials), WATER
//  thermo from the V2 record (h_v = h_s,H2O, h_l = h_s,H2O(l) - L_v(T_ref)),
//  and the same saturation walk, but with
//    - a general monotone radiation closure q''_rad,net(T_bed) supplied by
//      the 6-flux sweep (FireSixFluxRadiationV2), so bed and radiation share
//      one T_bed^{m+1};
//    - the unclamped convective exchange (the gas-side 250 K throttle is the
//      host clamp ClampFireCharBedV2HostCooling, applied afterwards);
//    - a bed temperature interval reaching below T_min,adm = 250 K (a
//      quenched or cryogenic bed, down to the bed records' 200 K), with the
//      vapour injected at T_inj,eff = max(T_bed, T_min,adm).  There is no
//      ice model: retained liquid water below 273.15 K is a retryable
//      rejection (an invalid start state if it is already there).
//
//  Failures are either invalid input (fail closed) or physical and
//  retryable (`retryable` set): no root above 200 K, above T_max, no
//  liquid-retaining interval, wet bed below 273.15 K, banking below the
//  floor.  Halving the substep is the caller's response to the latter.
//
//  Energy convention.  q''_bed,tot is the energy the bed actually gives the
//  gas: conduction plus the bed-record vapour enthalpy of what leaves at
//  T_bed.  q''_bed,vap = j_f h_s,f(T_inj) + m''_w h_s,H2O(T_inj) uses the V2
//  record (F_imposed).  The fuel proxy's vapour enthalpy differs from the V2
//  fuel species': that difference j_f (h_v,proxy(T_bed) - h_s,f(T_inj)) is
//  published as fuelRecordMismatch and kept OUT of q''_conv (so the cooling
//  clamp never throttles it), and
//    q''_bed,tot = q''_conv + q''_bed,vap + fuelRecordMismatch,
//  with q''_conv = conduction + m''_w (h_v(T_bed) - h_s,H2O(T_inj)) (the
//  water's sensible warming to T_inj, zero above 250 K).  Bed + gas energy
//  closes exactly when the gas receives q''_bed,tot.  The column root's bisection residual is
//  folded into the published conduction, so the bed's own ledger
//    H''(next) - H''(start) = dt (q''_rad - conduction + q''_dep
//                                 - outgoing vapour enthalpy - reaction)
//  closes to binary64 round-off.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_CHAR_BED_V2_H
#define RISE_SIMULATION_FIRE_CHAR_BED_V2_H

#include "FireWetCompanion.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! (§4.4.2): one bottom-bed face as packed for the V2 inlet,
		//! FireManifoldV2::BottomBedWordsPerFace = 4 words:
		//! (bottomInletMask, j_fuel, m_dot_water, q_thermal).  q_thermal is the
		//! total energy flux into the gas, q''_bed,tot: on a masked (mass-
		//! injecting) face it is the energy component of F_imposed, on an
		//! unmasked face it is the conductive wall flux (no vapour leaves).
		struct FireCharBedV2Face
		{
			float bottomInletMask=0.0f;          // (j_f > 0) || (m_dot_w,evap > 0)
			float fuelMassFluxKGPerM2S=0.0f;     // j_f
			float waterMassFluxKGPerM2S=0.0f;    // m_dot''_w,evap
			float wallThermalFluxWPerM2=0.0f;    // q''_bed,tot
		};

		//! (§4.4.2): one PrescribedInlet projection face, wordsPerInletFace = 3:
		//! (bottomInletMask, j_f + m_dot_w, rho_inj), for CPU BurnerFace and
		//! Metal build_faces_v2.
		struct FireCharBedV2InletFace
		{
			float bottomInletMask=0.0f;
			float massFluxKGPerM2S=0.0f;         // j_f + m_dot''_w,evap
			float injectionDensityKGPerM3=0.0f;  // rho_inj > 0
		};

		//! (§4.4.2): the frozen substep-start inputs of one bed update.
		struct FireCharBedV2StepInput
		{
			const FireCharBedState* state=nullptr;           // bedState^m (never mutated)
			const FireBedDepositionInput* deposition=nullptr; // bed_deposition port, or null
			const std::vector<double>* gasTemperatureK=nullptr;  // T_g,0^m per floor face
			const std::vector<double>* gasDensityKGPerM3=nullptr; // rho_g,(i,j,0) per floor face
			double timeStepS=0.0;                             // dt_sub
			double acceptedTemperatureMinK=0.0;               // T_min,adm (250 K)
			double acceptedTemperatureMaxK=0.0;               // T_max (5000 K)
			double pressurePa=101325.0;                       // p0 (> 0)
			//! Endothermic pyrolysis burden beyond the fuel vaporization enthalpy
			//! (Delta h_pyr, J/kg); a reaction sink, never handed to the gas.
			double pyrolysisExcessJPerKG=0.0;
			//! The run's V2 fuel record (schema 2): water thermo (H2O, H2O(l)), the
			//! fuel species' gas enthalpy for q''_bed,vap, and the molar masses for
			//! rho_inj.  Its const queries are called from several workers.
			const FireSimulationMethaneRecord* record=nullptr;
		};

		//! (§4.4.2): one column's tentative update at the solved T_bed^{m+1}.
		struct FireCharBedV2ColumnResult
		{
			Simulation::CharBed::CellState next;      // tentative H''_bed(m''^{m+1}, T_bed^{m+1})
			double temperatureK=0.0;                  // T_bed^{m+1} (the radiation temperature)
			double fuelMassFluxKGPerM2S=0.0;          // j_f
			double waterMassFluxKGPerM2S=0.0;         // m_dot''_w,evap
			double netRadiationWPerM2=0.0;            // q''_rad,net(T_bed^{m+1})
			double conductionWPerM2=0.0;              // bed -> gas conduction (incl. root residual)
			double totalEnergyFluxWPerM2=0.0;         // q''_bed,tot (bed -> gas, all of it)
			double conductiveFluxWPerM2=0.0;          // q''_conv (after the host clamp)
			double vapourEnthalpyFluxWPerM2=0.0;      // q''_bed,vap (V2 record, at T_inj,eff)
			double fuelRecordMismatchWPerM2=0.0;      // j_f (h_v,proxy(T_bed) - h_s,f(T_inj)), not in q''_conv
			double pyrolysisReactionWPerM2=0.0;       // j_f Delta h_pyr (reaction sink)
			double injectionTemperatureK=0.0;         // T_inj,eff = max(T_bed, T_min,adm)
			double injectionDensityKGPerM3=0.0;       // rho_inj (quenched fallback rho_g,0)
			double initialEnthalpyJPerM2=0.0;         // H''_bed(bedState^m)
			double finalEnthalpyJPerM2=0.0;           // H''_bed(next), before any banking
		};

		//! (§4.2.2/§4.4.2): q''_rad,net(T_bed) of the 6-flux column closure,
		//! supplied by the radiation sweep so bed and radiation share one T_bed.
		//! Must be non-increasing in T_bed.
		using FireBedRadiationClosureV2=std::function<double(double bedTemperatureK)>;

		//! The bed records' lower temperature (the SubstanceRecord domain, 200 K).
		//! The records' NASA segments start at 300 K; below it V2 continues char
		//! and vapour enthalpy linearly with their 300 K heat capacity.
		double FireCharBedV2MinimumTemperatureK();

		//! The V2 bed enthalpy H''_bed (J/m^2) and bed vapour enthalpy (J/kg; water
		//! from the V2 record, or the fuel proxy): the bed ledger's terms (NaN on
		//! a record failure).
		double FireCharBedV2EnthalpyJPerM2(const Simulation::CharBed::CellState& cell,
			const FireSimulationMethaneRecord& record);
		double FireCharBedV2VapourEnthalpyJPerKG(bool water,double temperatureK,
			const FireSimulationMethaneRecord& record);

		//! (§4.4.2): the strictly monotone 1D bed energy root for floor face
		//! `face` against the radiation closure, with non-negative outgassing
		//! intervals m''_w,evap in [0, m''_w/dt + m''_w,dep] and
		//! j_f in [0, m''_f/dt + m''_f,dep] (saturation walk in boiling order).
		//! The root is the smallest binary64 T with a non-negative residual, so it
		//! is non-decreasing in the closure.  On failure `retryable` tells a
		//! physical rejection (no root above 200 K, above T_max, wet below
		//! 273.15 K, no liquid interval) from invalid input.
		bool SolveFireCharBedV2Column(
			const FireCharBedV2StepInput& input,
			std::size_t face,
			const FireBedRadiationClosureV2& netRadiationWPerM2,
			FireCharBedV2ColumnResult& result,
			std::string* error=nullptr,
			bool* retryable=nullptr );

		//! (§4.2.2): the zero-irradiance lower bound T_bed^(0) of face `face`:
		//! the bed root against q''_rad,net = -eps (2/3) sigma T^4, clamped at
		//! FireCharBedV2MinimumTemperatureK() (a seed, never published).
		bool FireCharBedV2ZeroIrradianceTemperatureK(
			const FireCharBedV2StepInput& input,
			std::size_t face,
			double& temperatureK,
			std::string* error=nullptr,
			bool* retryable=nullptr );

		//! (§4.2.2): the bed root against `netRadiationWPerM2` clamped at
		//! FireCharBedV2MinimumTemperatureK(): the same arithmetic as
		//! SolveFireCharBedV2Column (bit-identical T whenever that has a root), used
		//! for sub-solution iterates; never published.
		bool FireCharBedV2LowerBoundTemperatureK(
			const FireCharBedV2StepInput& input,
			std::size_t face,
			const FireBedRadiationClosureV2& netRadiationWPerM2,
			double& temperatureK,
			std::string* error=nullptr,
			bool* retryable=nullptr );

		//! The 6-flux directional blackbody flux (2/3) sigma T^4 (W/m^2), the one
		//! expression every V2 bed and radiation closure uses.
		double FireSixFluxDirectionalBlackbodyWPerM2(double temperatureK);

		//! (§4.4.2): rho_inj = p0 (j_f + m_dot_w) / (R_u T_inj (j_f/W_f + m_dot_w/W_H2O))
		//! when j_f + m_dot_w > 1e-30, else the cell's gas density.
		bool FireCharBedV2InjectionDensityKGPerM3(
			double fuelMassFluxKGPerM2S, double waterMassFluxKGPerM2S,
			double injectionTemperatureK, double fuelMolarMassKGPerKMol,
			double waterMolarMassKGPerKMol, double pressurePa,
			double cellGasDensityKGPerM3, double& result,
			std::string* error=nullptr );

		//! (§4.4.2): the host clamp before ResidentProjectedHeunMetalOwner::Prepare()
		//! (and the CPU equivalent).  Per floor face, the gas cooling of cell
		//! (i,j,0) by the bed, max(0, -dt q''_conv / dz), and by the interphase
		//! thermal excess, max(0, -excess), share one scale
		//!   lambda = min(1, headroom / (bed cooling + interphase cooling))
		//! against the cell's CFL-aware pre-step 250 K headroom (J/m^3, >= 0).
		//! The bed's q''_conv (and q''_bed,tot) become lambda q''_conv; the
		//! throttled (1 - lambda) cooling is banked in the tentative bed (it did
		//! not receive that heat: its enthalpy is lowered at fixed inventory) and
		//! reported in bankedCoolingJPerM2.  coolingScale[face] = lambda is for the
		//! caller to apply to the interphase thermal excess.  fuelRecordMismatch
		//! is never clamped.  Banking below the bed floor (200 K, 273.15 K wet) is
		//! a retryable failure.
		bool ClampFireCharBedV2HostCooling(
			const std::vector<double>& cellHeadroomJPerM3,
			const std::vector<double>& interphaseThermalExcessJPerM3,
			double timeStepS, double cellWidthM,
			const FireSimulationMethaneRecord& record,
			std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<double>& bankedCoolingJPerM2,
			std::vector<double>& coolingScale,
			std::string* error=nullptr,
			bool* retryable=nullptr );

		//! (§4.4.2): packs the columns into FireCharBedV2Face words, face-major;
		//! bottomInletMask is evaluated on the binary32 words; every word is a
		//! canonical +0.0f when zero.
		bool PackFireCharBedV2Faces(
			const std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<FireCharBedV2Face>& faces,
			std::string* error=nullptr );

		//! (§4.4.2): packs the PrescribedInlet projection faces (mask, j_f + m_dot_w,
		//! rho_inj) with the same mask as PackFireCharBedV2Faces.
		bool PackFireCharBedV2InletFaces(
			const std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<FireCharBedV2InletFace>& faces,
			std::string* error=nullptr );
	}
}

#endif
