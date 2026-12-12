// Phase 1 substance thermodynamics; all enthalpies in J/kg, T in K.
#ifndef RISE_PARCEL_SUBSTANCE_RECORD_H
#define RISE_PARCEL_SUBSTANCE_RECORD_H
#include <array>
#include <string>
#include <vector>
namespace RISE {
namespace Simulation {
namespace Parcels {
enum class SubstancePhase { Liquid, MeltableSolid, InertSolid };
// cp(T) = sum cp[i]*(T-referenceTemperature)^i. Integrals are analytic.
struct ThermalSegment {
	double minimumTemperature = 200, maximumTemperature = 5000, referenceTemperature = 300;
	std::array<double, 5> cp{{0, 0, 0, 0, 0}};
	double referenceEnthalpy = 0;
	bool nasa9 = false;
	std::array<double, 7> nasaCp{};
	double gasConstantPerMass = 0;
};
struct SubstanceRecord {
	std::string id, vaporSpeciesId;
	SubstancePhase phase = SubstancePhase::Liquid;
	bool hasVaporPhase = true;
	double density = 1000, molarMass = 18.01528, liquidCp = 4180, solidCp = 2100;
	double latentHeatAtReference = 2438000, meltingTemperature = 273.15, fusionHeat = 333550;
	double boilingTemperature = 373.15, referencePressure = 101325, absorptionEfficiency = 1;
	double minimumTemperature = 200, maximumTemperature = 5000;
	double vaporDiffusivity = 2.5e-5;
	std::vector<ThermalSegment> vaporThermo, solidThermo;
	// A surrogate changes gas-phase sensible heat, including Stage 2B. The
	// liquid, molecular transport and saturation curve remain the source's.
	std::vector<ThermalSegment> routedVaporThermo;
	bool RouteFuelVapor(const std::string& targetSpecies, std::string& error);
	double VaporEnthalpy(double temperature) const;
	double VaporCp(double temperature) const;
	double LiquidEnthalpy(double temperature) const;
	double CondensedEnthalpy(double temperature, double liquidFraction = 1) const;
	double TemperatureFromEnthalpy(double enthalpy, double& liquidFraction) const;
	double SaturationPressure(double temperature, double liquidFraction = 1) const;
	double LatentHeat(double temperature) const;
	bool Validate(std::string& error) const;
};
bool FindSubstance(const std::string& id, SubstanceRecord& record, std::string& error);
}
}
}
#endif
