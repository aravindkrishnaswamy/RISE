//////////////////////////////////////////////////////////////////////
//
//  FireManifoldDescriptor.h - the fire.methane conservative manifold
//  layout as data (Appendix A §2.2.4)
//
//  Two views of one layout:
//   - compile-time traits FireManifoldV1 (D = 9, today's byte-frozen
//     constants, tied to FireProductionSourceKernel.h by static_asserts in
//     FireManifoldDescriptor.cpp) and FireManifoldV2 (D = 11,
//     Q = [rho Z_f, rho Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s]);
//   - a runtime FireManifoldDescriptor built from the loaded fuel and
//     transport records, which buffer and working-set accounting reads
//     instead of duplicating literal component counts.
//  Header-only traits and inline scale helpers; Build() is in the .cpp.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIREMANIFOLDDESCRIPTOR_
#define FIREMANIFOLDDESCRIPTOR_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	class FireSimulationMethaneRecord;
	class FireSimulationTransportRecord;

	enum class FireManifoldVersion : unsigned char
	{
		V1=1u,
		V2=2u
	};

	//! The byte-frozen V1 layout: [rho*Z, CH4.., O2, N2, CO2, H2O, CO, C(gr), H_s].
	//! Every value is today's constant (see the static_asserts in the .cpp).
	struct FireManifoldV1
	{
		static constexpr FireManifoldVersion Version=FireManifoldVersion::V1;
		static constexpr std::size_t ComponentCount=9u;          // D
		static constexpr std::size_t MassStateDimension=8u;      // M = D - 1
		static constexpr std::size_t SpeciesCount=7u;            // S
		static constexpr std::size_t MixtureFractionCount=1u;
		static constexpr std::size_t SpeciesBegin=1u;            // first constituent component
		static constexpr std::size_t GasBegin=1u, GasEnd=7u;     // gas components [1, 7)
		static constexpr std::size_t CondensedBegin=7u, CondensedEnd=8u;  // C(gr)
		static constexpr std::size_t EnergyComponent=8u;
		static constexpr std::size_t FuelMixtureFractionComponent=0u;
		static constexpr std::size_t FuelComponent=1u;
		static constexpr std::size_t WaterVapourComponent=5u;
		static constexpr std::size_t CarbonComponent=7u;
		static constexpr bool HasWaterMixtureFraction=false;
		static constexpr bool HasLiquidWater=false;
		static constexpr std::size_t AffineRows=3u;              // A: 3 x 8, rank 3
		static constexpr std::size_t AffineNullity=5u;
		static constexpr std::size_t FluxConstraintRows=4u;      // C: 4 x 8, rank 4
		static constexpr std::size_t FluxNullity=4u;
		static constexpr std::size_t MassInequalityRows=9u;      // -Q0, -q_k (7), closure
		static constexpr std::size_t InequalityRows=11u;         // + two enthalpy rows
		static constexpr std::size_t MaxThermoSegments=3u;
		static constexpr std::size_t ThermoWordsPerSpecies=2u+10u*MaxThermoSegments;  // 32
		static constexpr std::size_t AdvectiveBasisWords=MassStateDimension*AffineNullity;  // 40
		static constexpr std::size_t EnthalpyBoundWords=2u*SpeciesCount;  // 14
		static constexpr std::size_t BottomBedWordsPerFace=0u;   // V1: no bottom bed faces
		static constexpr std::size_t ProjectionInletWordsPerFace=2u; // (mask, j_f)
		static constexpr double RecordTemperatureMinK=300.0;
		static constexpr double AcceptedTemperatureMinK=300.0;
		static constexpr double AcceptedTemperatureMaxK=2300.0;
	};

	//! The Phase 3 V2 layout (Appendix A §2.2.4, §4.1.1):
	//! Q = [rho Z_f, rho Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s].
	struct FireManifoldV2
	{
		static constexpr FireManifoldVersion Version=FireManifoldVersion::V2;
		static constexpr std::size_t ComponentCount=11u;         // D
		static constexpr std::size_t MassStateDimension=10u;     // M
		static constexpr std::size_t SpeciesCount=8u;            // S
		static constexpr std::size_t MixtureFractionCount=2u;
		static constexpr std::size_t SpeciesBegin=2u;
		static constexpr std::size_t GasBegin=2u, GasEnd=8u;     // gas components [2, 8)
		static constexpr std::size_t CondensedBegin=8u, CondensedEnd=10u; // C(gr), H2O(l)
		static constexpr std::size_t EnergyComponent=10u;
		static constexpr std::size_t FuelMixtureFractionComponent=0u;
		static constexpr std::size_t WaterMixtureFractionComponent=1u;
		static constexpr std::size_t FuelComponent=2u;
		static constexpr std::size_t WaterVapourComponent=6u;
		static constexpr std::size_t CarbonComponent=8u;
		static constexpr std::size_t LiquidWaterComponent=9u;
		static constexpr bool HasWaterMixtureFraction=true;
		static constexpr bool HasLiquidWater=true;
		static constexpr std::size_t AffineRows=3u;              // A_3s: 3 x 10, rank 3
		static constexpr std::size_t AffineNullity=7u;
		static constexpr std::size_t FluxConstraintRows=4u;      // C_3s: 4 x 10, rank 4
		static constexpr std::size_t FluxNullity=6u;
		static constexpr std::size_t MassInequalityRows=11u;     // rows 0..10
		static constexpr std::size_t InequalityRows=13u;         // + rows 11..12 (enthalpy)
		static constexpr std::size_t MaxThermoSegments=4u;
		static constexpr std::size_t ThermoWordsPerSpecies=2u+10u*MaxThermoSegments;  // 42
		static constexpr std::size_t AdvectiveBasisWords=MassStateDimension*AffineNullity;  // 70
		static constexpr std::size_t EnthalpyBoundWords=2u*SpeciesCount;  // 16
		//! (bottomInletMask, j_fuel, m_dot_water, q_thermal) per bottom-bed face (§4.4.2).
		static constexpr std::size_t BottomBedWordsPerFace=4u;
		//! (bottomInletMask, j_fuel + m_dot_water, rho_inj) per projection inlet face (§4.4.2).
		static constexpr std::size_t ProjectionInletWordsPerFace=3u;
		static constexpr double RecordTemperatureMinK=250.0;
		static constexpr double AcceptedTemperatureMinK=250.0;
		static constexpr double AcceptedTemperatureMaxK=5000.0;
	};

	//! Runtime layout of one run's manifold, built from its loaded records.
	//! Component indices are into the D-component tuple; `npos` marks a
	//! component the version does not have.
	struct FireManifoldDescriptor
	{
		static constexpr std::size_t npos=static_cast<std::size_t>(-1);

		FireManifoldVersion version=FireManifoldVersion::V1;
		std::size_t componentCount=0u, massStateDimension=0u, speciesCount=0u;
		std::size_t mixtureFractionCount=0u, speciesBegin=0u;
		std::size_t gasBegin=0u, gasEnd=0u, condensedBegin=0u, condensedEnd=0u;
		std::size_t energyComponent=0u;
		std::size_t fuelMixtureFractionComponent=0u, waterMixtureFractionComponent=npos;
		std::size_t fuelComponent=0u, waterVapourComponent=0u, carbonComponent=0u;
		std::size_t liquidWaterComponent=npos;
		//! The record species order (S entries) and the D component names
		//! ("rho_tot_Z" or "rho_tot_Z_f"/"rho_tot_Z_w", "q:<species>", "H_s").
		std::vector<std::string> speciesOrder;
		std::vector<std::string> componentNames;
		std::string fuelRecordId, transportRecordId;
		//! nu_H2O,mass (kg H2O per kg fuel) and the V2 mass-block fuel weight
		//! max(1, nu) (1 in V1, whose mass block weights |rho Z| by one).
		double nuH2OMass=0.0, massBlockFuelScale=1.0;
		double referenceTemperatureK=0.0;
		double recordTemperatureMinK=0.0, recordTemperatureMaxK=0.0;
		//! The accepted-state inversion bracket (§2.1): V1 [300, 2300] K, V2 [250, 5000] K.
		double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
		double transportTemperatureMinK=0.0, transportTemperatureMaxK=0.0;
		double opacityTemperatureMinK=0.0, opacityTemperatureMaxK=0.0;
		std::size_t affineRows=0u, affineNullity=0u, fluxConstraintRows=0u, fluxNullity=0u;
		std::size_t massInequalityRows=0u, inequalityRows=0u;
		std::size_t maxThermoSegments=0u, transportKnotCount=0u;
		// Word counts (binary32 words) for buffer and working-set accounting.
		std::size_t thermoWordsPerSpecies=0u, advectiveBasisWords=0u, enthalpyBoundWords=0u;
		std::size_t bottomBedWordsPerFace=0u;
		//! §2.2.4 option flags that select optional per-cell / per-face buffers.
		bool hasInterphase=false, hasChemGasRate=false, hasExternalMomentum=false;
		bool hasBottomBed=false;
		std::size_t wordsPerInletFace=0u;

		bool IsV2() const { return version==FireManifoldVersion::V2; }
		//! D words per cell for one conservative tuple.
		std::uint64_t CellStateWords() const { return componentCount; }
		//! Ambient plus injected conservative tuples plus the bottom-bed faces.
		std::uint64_t BoundaryPackWords(std::uint64_t bottomBedFaces) const
		{
			return 2u*static_cast<std::uint64_t>(componentCount)+
				static_cast<std::uint64_t>(bottomBedWordsPerFace)*bottomBedFaces;
		}
		//! The EOS thermochemistry table (thermoWordsPerSpecies words per species).
		std::uint64_t ThermoTableWords() const
		{
			return static_cast<std::uint64_t>(thermoWordsPerSpecies)*speciesCount;
		}

		//! Builds the descriptor of a schema-1 (V1) or schema-2 (V2) fuel record
		//! and its transport record; fails closed on a mixed or invalid pair.
		static bool Build(
			const FireSimulationMethaneRecord& fuel,
			const FireSimulationTransportRecord& transport,
			FireManifoldDescriptor& result,
			std::string* error=0 );
		//! True when every layout field equals the compile-time traits.
		template<class Traits> bool Matches() const
		{
			return version==Traits::Version && componentCount==Traits::ComponentCount &&
				massStateDimension==Traits::MassStateDimension &&
				speciesCount==Traits::SpeciesCount &&
				mixtureFractionCount==Traits::MixtureFractionCount &&
				speciesBegin==Traits::SpeciesBegin && gasBegin==Traits::GasBegin &&
				gasEnd==Traits::GasEnd && condensedBegin==Traits::CondensedBegin &&
				condensedEnd==Traits::CondensedEnd && energyComponent==Traits::EnergyComponent &&
				fuelComponent==Traits::FuelComponent &&
				waterVapourComponent==Traits::WaterVapourComponent &&
				carbonComponent==Traits::CarbonComponent &&
				affineRows==Traits::AffineRows && affineNullity==Traits::AffineNullity &&
				fluxConstraintRows==Traits::FluxConstraintRows &&
				fluxNullity==Traits::FluxNullity &&
				massInequalityRows==Traits::MassInequalityRows &&
				inequalityRows==Traits::InequalityRows &&
				maxThermoSegments==Traits::MaxThermoSegments &&
				thermoWordsPerSpecies==Traits::ThermoWordsPerSpecies &&
				advectiveBasisWords==Traits::AdvectiveBasisWords &&
				enthalpyBoundWords==Traits::EnthalpyBoundWords &&
				bottomBedWordsPerFace==Traits::BottomBedWordsPerFace &&
				wordsPerInletFace==Traits::ProjectionInletWordsPerFace &&
				acceptedTemperatureMinK==Traits::AcceptedTemperatureMinK &&
				acceptedTemperatureMaxK==Traits::AcceptedTemperatureMaxK;
		}
	};

	//! §4.1.1 shared V2 mass-block scale, used identically by the FCT row
	//! scales, the scalar commit, the EOS candidates and the CPU EOS validation:
	//! max(1, max(1, nuH2OMass)*|Q0| + sum_{c=1}^{9} |Qc|), summed in component order.
	template<typename Real>
	inline Real FireManifoldV2MassBlockScale(const Real* state,const Real nuH2OMass)
	{
		Real sum=std::max(Real(1),nuH2OMass)*std::fabs(state[0]);
		for(std::size_t component=1u;component<FireManifoldV2::EnergyComponent;++component)
			sum+=std::fabs(state[component]);
		return std::max(Real(1),sum);
	}

	//! §4.1.1 r60 V2 energy-block scale for rows 11..12:
	//! max(1, |Q10| + sum_{s=0}^{7} (|lower[s]| + |upper[s]|)*|Q_{2+s}|), with
	//! enthalpyBounds = [h_s(T_min) for the 8 species, h_s(T_max) for the 8 species].
	template<typename Real>
	inline Real FireManifoldV2EnergyBlockScale(const Real* state,const Real* enthalpyBounds)
	{
		Real sum=std::fabs(state[FireManifoldV2::EnergyComponent]);
		for(std::size_t species=0u;species<FireManifoldV2::SpeciesCount;++species)
			sum+=(std::fabs(enthalpyBounds[species])+
				std::fabs(enthalpyBounds[FireManifoldV2::SpeciesCount+species]))*
				std::fabs(state[FireManifoldV2::SpeciesBegin+species]);
		return std::max(Real(1),sum);
	}
}

#endif
