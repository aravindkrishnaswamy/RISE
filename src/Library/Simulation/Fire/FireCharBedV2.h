//////////////////////////////////////////////////////////////////////
//
//  FireCharBedV2.h - Phase 3 V2 2D bed interface (Appendix A §4.4.2)
//
//  Interface skeleton (Phase 3a, Lane 0) for Lane B: the carrier-
//  subtracted PrescribedInlet bed of the V2 manifold.  Pure functions on a
//  frozen substep-start bed state; the V1 (Phase 2) bed in
//  FireWetCompanion.* is unchanged.  Until Lane B fills them, every
//  function fails closed with a "not implemented" error.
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
		//! Lane B (§4.4.2): one bottom-bed face as packed for the V2 inlet,
		//! FireManifoldV2::BottomBedWordsPerFace = 4 words:
		//! (bottomInletMask, j_fuel, m_dot_water, q_thermal).
		struct FireCharBedV2Face
		{
			float bottomInletMask=0.0f;          // (j_f > 0) || (m_dot_w,evap > 0)
			float fuelMassFluxKGPerM2S=0.0f;     // j_f
			float waterMassFluxKGPerM2S=0.0f;    // m_dot''_w,evap
			float wallThermalFluxWPerM2=0.0f;    // q_thermal on a non-inlet wall face
		};

		//! Lane B (§4.4.2): the frozen substep-start inputs of one bed update.
		struct FireCharBedV2StepInput
		{
			const FireCharBedState* state=nullptr;           // bedState^m (never mutated)
			const FireBedDepositionInput* deposition=nullptr; // bed_deposition port, or null
			const std::vector<double>* gasTemperatureK=nullptr;  // T_g,0^m per floor face
			const std::vector<double>* gasDensityKGPerM3=nullptr; // rho_g,(i,j,0) per floor face
			double timeStepS=0.0;                             // dt_sub
			double acceptedTemperatureMinK=0.0;               // T_min,adm (250 K)
			double fuelMolarMassKGPerKMol=0.0, waterMolarMassKGPerKMol=0.0;
			double pressurePa=101325.0;
		};

		//! Lane B (§4.4.2): one column's tentative update at the solved T_bed^{m+1}.
		struct FireCharBedV2ColumnResult
		{
			Simulation::CharBed::CellState next;      // tentative H''_bed(m''^m, T_bed^{m+1})
			double temperatureK=0.0;                  // T_bed^{m+1}
			double fuelMassFluxKGPerM2S=0.0;          // j_f
			double waterMassFluxKGPerM2S=0.0;         // m_dot''_w,evap
			double netRadiationWPerM2=0.0;            // q''_rad,net(T_bed^{m+1})
			double conductiveFluxWPerM2=0.0;          // q''_conv (after the host clamp)
			double vapourEnthalpyFluxWPerM2=0.0;      // q''_bed,vap
			double injectionTemperatureK=0.0;         // T_inj,eff = max(T_bed, T_min,adm)
			double injectionDensityKGPerM3=0.0;       // rho_inj (quenched fallback rho_g,0)
		};

		//! Lane B (§4.2.2/§4.4.2): q''_rad,net(T_bed) of the 6-flux column closure,
		//! supplied by the radiation sweep so bed and radiation share one T_bed.
		using FireBedRadiationClosureV2=std::function<double(double bedTemperatureK)>;

		//! Lane B (§4.4.2): the strictly monotone 1D bed energy root for floor face
		//! `face` against the radiation closure.
		bool SolveFireCharBedV2Column(
			const FireCharBedV2StepInput& input,
			std::size_t face,
			const FireBedRadiationClosureV2& netRadiationWPerM2,
			FireCharBedV2ColumnResult& result,
			std::string* error=nullptr );

		//! Lane B (§4.4.2): rho_inj = p0 (j_f + m_dot_w) / (R_u T_inj (j_f/W_f + m_dot_w/W_H2O))
		//! when j_f + m_dot_w > 1e-30, else the cell's gas density.
		bool FireCharBedV2InjectionDensityKGPerM3(
			double fuelMassFluxKGPerM2S, double waterMassFluxKGPerM2S,
			double injectionTemperatureK, double fuelMolarMassKGPerKMol,
			double waterMolarMassKGPerKMol, double pressurePa,
			double cellGasDensityKGPerM3, double& result,
			std::string* error=nullptr );

		//! Lane B (§4.4.2): the host clamp before ResidentProjectedHeunMetalOwner::Prepare():
		//! negative q''_conv is throttled jointly with cell (i,j,0)'s interphase thermal
		//! excess against its CFL-aware 250 K headroom; the throttled cooling is banked.
		bool ClampFireCharBedV2HostCooling(
			const std::vector<double>& cellHeadroomJPerM3,
			const std::vector<double>& interphaseThermalExcessJPerM3,
			double timeStepS, double cellWidthM,
			std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<double>& bankedCoolingJPerM2,
			std::string* error=nullptr );

		//! Lane B (§4.4.2): packs the columns into FireCharBedV2Face words, face-major.
		bool PackFireCharBedV2Faces(
			const std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<FireCharBedV2Face>& faces,
			std::string* error=nullptr );
	}
}

#endif
