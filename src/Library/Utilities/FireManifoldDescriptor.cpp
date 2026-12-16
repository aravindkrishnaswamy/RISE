//////////////////////////////////////////////////////////////////////
//
//  FireManifoldDescriptor.cpp - see FireManifoldDescriptor.h
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireManifoldDescriptor.h"
#include "FireSimulationRecords.h"
#include "FireProductionSourceKernel.h"

namespace RISE
{
	// FireManifoldV1 is today's layout, constant for constant.  A change to the
	// V1 kernel constants (or to these traits) fails the build here.
	static_assert(FireManifoldV1::ComponentCount==FireSim::MethaneConservativeDimension,
		"FireManifoldV1 D must be MethaneConservativeDimension");
	static_assert(FireManifoldV1::MassStateDimension==FireSim::MethaneMassStateDimension,
		"FireManifoldV1 M must be MethaneMassStateDimension");
	static_assert(FireManifoldV1::SpeciesCount==FireSim::MethaneSpeciesCount,
		"FireManifoldV1 S must be MethaneSpeciesCount");
	static_assert(FireManifoldV1::SpeciesBegin+FireManifoldV1::SpeciesCount==
		FireManifoldV1::EnergyComponent,"FireManifoldV1 constituents end at H_s");
	static_assert(FireManifoldV1::EnergyComponent==FireSim::MethaneConservativeDimension-1u,
		"FireManifoldV1 H_s is the last component");
	static_assert(FireManifoldV1::FuelComponent==1u+FireSim::MethaneCH4 &&
		FireManifoldV1::WaterVapourComponent==1u+FireSim::MethaneH2O &&
		FireManifoldV1::CarbonComponent==1u+FireSim::MethaneCarbon &&
		FireManifoldV1::GasEnd==1u+FireSim::MethaneCarbon,
		"FireManifoldV1 component indices follow MethaneSpeciesIndex");
	static_assert(FireManifoldV1::AffineRows+FireManifoldV1::AffineNullity==
		FireManifoldV1::MassStateDimension &&
		FireManifoldV1::FluxConstraintRows+FireManifoldV1::FluxNullity==
		FireManifoldV1::MassStateDimension,"FireManifoldV1 rank + nullity = M");
	static_assert(FireManifoldV1::MassInequalityRows==FireManifoldV1::SpeciesCount+2u &&
		FireManifoldV1::InequalityRows==FireManifoldV1::MassInequalityRows+2u,
		"FireManifoldV1 r60 rows: -Q0, -q_k, closure, two enthalpy rows (FCT inequalities 11)");
	// FireManifoldV2: Q = [rho Z_f, rho Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s].
	static_assert(FireManifoldV2::SpeciesBegin+FireManifoldV2::SpeciesCount==
		FireManifoldV2::EnergyComponent &&
		FireManifoldV2::EnergyComponent+1u==FireManifoldV2::ComponentCount &&
		FireManifoldV2::MassStateDimension+1u==FireManifoldV2::ComponentCount &&
		FireManifoldV2::MixtureFractionCount==FireManifoldV2::SpeciesBegin,
		"FireManifoldV2 layout is [Z_f, Z_w, 8 constituents, H_s]");
	static_assert(FireManifoldV2::FuelComponent==FireManifoldV2::SpeciesBegin+FireSim::MethaneCH4 &&
		FireManifoldV2::WaterVapourComponent==FireManifoldV2::SpeciesBegin+FireSim::MethaneH2O &&
		FireManifoldV2::CarbonComponent==FireManifoldV2::SpeciesBegin+FireSim::MethaneCarbon &&
		FireManifoldV2::LiquidWaterComponent==FireManifoldV2::CarbonComponent+1u &&
		FireManifoldV2::GasEnd==FireManifoldV2::CarbonComponent &&
		FireManifoldV2::CondensedEnd==FireManifoldV2::EnergyComponent,
		"FireManifoldV2 keeps the V1 constituent order and appends H2O(l)");
	static_assert(FireManifoldV2::AffineRows+FireManifoldV2::AffineNullity==
		FireManifoldV2::MassStateDimension &&
		FireManifoldV2::FluxConstraintRows+FireManifoldV2::FluxNullity==
		FireManifoldV2::MassStateDimension &&
		FireManifoldV2::InequalityRows==FireAdmissibilityBoundsV2::RowCount &&
		FireManifoldV2::MassInequalityRows==FireAdmissibilityBoundsV2::MassRowCount &&
		FireManifoldV2::ComponentCount==FireAdmissibilityBoundsV2::ColumnCount,
		"FireManifoldV2 ranks and the 13 admissibility rows");

	namespace
	{
		bool Fail(std::string* error,const char* message)
		{
			if(error)*error=message;
			return false;
		}

		template<class Traits>
		void AssignTraits(FireManifoldDescriptor& d)
		{
			d.version=Traits::Version;
			d.componentCount=Traits::ComponentCount;
			d.massStateDimension=Traits::MassStateDimension;
			d.speciesCount=Traits::SpeciesCount;
			d.mixtureFractionCount=Traits::MixtureFractionCount;
			d.speciesBegin=Traits::SpeciesBegin;
			d.gasBegin=Traits::GasBegin; d.gasEnd=Traits::GasEnd;
			d.condensedBegin=Traits::CondensedBegin; d.condensedEnd=Traits::CondensedEnd;
			d.energyComponent=Traits::EnergyComponent;
			d.fuelMixtureFractionComponent=Traits::FuelMixtureFractionComponent;
			d.fuelComponent=Traits::FuelComponent;
			d.waterVapourComponent=Traits::WaterVapourComponent;
			d.carbonComponent=Traits::CarbonComponent;
			d.affineRows=Traits::AffineRows; d.affineNullity=Traits::AffineNullity;
			d.fluxConstraintRows=Traits::FluxConstraintRows; d.fluxNullity=Traits::FluxNullity;
			d.massInequalityRows=Traits::MassInequalityRows;
			d.inequalityRows=Traits::InequalityRows;
			d.maxThermoSegments=Traits::MaxThermoSegments;
			d.thermoWordsPerSpecies=Traits::ThermoWordsPerSpecies;
			d.advectiveBasisWords=Traits::AdvectiveBasisWords;
			d.enthalpyBoundWords=Traits::EnthalpyBoundWords;
			d.bottomBedWordsPerFace=Traits::BottomBedWordsPerFace;
			d.wordsPerInletFace=Traits::ProjectionInletWordsPerFace;
			d.acceptedTemperatureMinK=Traits::AcceptedTemperatureMinK;
			d.acceptedTemperatureMaxK=Traits::AcceptedTemperatureMaxK;
		}
	}

	bool FireManifoldDescriptor::Build(
		const FireSimulationMethaneRecord& fuel,
		const FireSimulationTransportRecord& transport,
		FireManifoldDescriptor& result,
		std::string* error )
	{
		result=FireManifoldDescriptor();
		const unsigned int schema=fuel.SchemaVersion();
		if(!fuel.IsValid()||!transport.IsValid()||(schema!=1u&&schema!=2u)||
			transport.SchemaVersion()!=schema)
			return Fail(error,"fire manifold descriptor needs a valid fuel and transport record of one schema");
		// The transport record must be the fuel's own (FireSimulationTransportRecord::ForFuel).
		const FireSimulationTransportRecord& own=FireSimulationTransportRecord::ForFuel(fuel);
		if(!own.IsValid()||own.RecordId()!=transport.RecordId())
			return Fail(error,"fire manifold descriptor transport record is not the fuel's own");
		FireManifoldDescriptor d;
		if(schema==2u){
			AssignTraits<FireManifoldV2>(d);
			d.waterMixtureFractionComponent=FireManifoldV2::WaterMixtureFractionComponent;
			d.liquidWaterComponent=FireManifoldV2::LiquidWaterComponent;
			// §4.1.1: one nu everywhere: the record's correctly rounded nu, its row-1
			// coefficient -nu and its mass-block weight max(1, nu) must agree bitwise.
			const FireAdmissibilityBoundsV2& bounds=fuel.AdmissibilityBoundsV2();
			const double nu=fuel.WaterProductMassPerFuelMass();
			if(bounds.coefficients.size()!=FireAdmissibilityBoundsV2::RowCount*
					FireAdmissibilityBoundsV2::ColumnCount||
				bounds.coefficients[FireAdmissibilityBoundsV2::ColumnCount]!=-nu||
				bounds.massBlockFuelScale!=std::max(1.0,nu))
				return Fail(error,"fire manifold V2 nu_H2O,mass is not one value across its sites");
			d.massBlockFuelScale=bounds.massBlockFuelScale;
		} else {
			AssignTraits<FireManifoldV1>(d);
		}
		d.speciesOrder=fuel.SpeciesOrder();
		if(d.speciesOrder.size()!=d.speciesCount)
			return Fail(error,"fire manifold species count does not match its record");
		d.componentNames.clear();
		if(schema==2u){
			d.componentNames.push_back("rho_tot_Z_f");
			d.componentNames.push_back("rho_tot_Z_w");
		} else d.componentNames.push_back("rho_tot_Z");
		for(const std::string& species:d.speciesOrder)d.componentNames.push_back("q:"+species);
		d.componentNames.push_back("H_s");
		d.fuelRecordId=fuel.RecordId();
		d.transportRecordId=transport.RecordId();
		d.nuH2OMass=fuel.WaterProductMassPerFuelMass();
		d.referenceTemperatureK=fuel.ReferenceTemperatureK();
		d.recordTemperatureMinK=fuel.TemperatureMinK();
		d.recordTemperatureMaxK=fuel.TemperatureMaxK();
		// V2 accepts the whole record domain; V1 keeps its pilot-ambient floor and the
		// case ceiling of FireCase::BuildMethaneV1 (maximumAcceptedTemperatureK).
		if(schema==2u){
			d.acceptedTemperatureMinK=fuel.TemperatureMinK();
			d.acceptedTemperatureMaxK=fuel.TemperatureMaxK();
		}
		d.transportTemperatureMinK=transport.TemperatureMinK();
		d.transportTemperatureMaxK=transport.TemperatureMaxK();
		d.opacityTemperatureMinK=fuel.OpacityLookupTemperatureMinK();
		d.opacityTemperatureMaxK=fuel.OpacityLookupTemperatureMaxK();
		d.transportKnotCount=transport.TemperatureKnotCount();
		if(d.componentNames.size()!=d.componentCount||
			d.recordTemperatureMinK!=(schema==2u?FireManifoldV2::RecordTemperatureMinK:
				FireManifoldV1::RecordTemperatureMinK)||
			d.acceptedTemperatureMinK<d.recordTemperatureMinK||
			d.acceptedTemperatureMaxK>d.recordTemperatureMaxK||
			!(d.nuH2OMass>0.0)||!std::isfinite(d.nuH2OMass)||
			d.transportKnotCount==0u||d.transportKnotCount>128u)
			return Fail(error,"fire manifold descriptor records are inconsistent with the layout");
		for(const std::string& species:d.speciesOrder){
			const FireThermochemistrySpecies* entry=fuel.FindSpecies(species.c_str());
			if(!entry||entry->segments.empty()||entry->segments.size()>d.maxThermoSegments)
				return Fail(error,"fire manifold species exceeds the layout's thermochemistry segments");
		}
		result=d;
		return true;
	}
}
