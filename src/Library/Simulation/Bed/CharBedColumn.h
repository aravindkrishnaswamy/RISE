#ifndef RISE_CHAR_BED_COLUMN_H
#define RISE_CHAR_BED_COLUMN_H
#include <cstddef>
#include <string>
#include <vector>
#include "../Parcels/SubstanceRecord.h"
namespace RISE { namespace Simulation { namespace CharBed {
// Standalone preview kernel. It does not mutate V1 fire state or kernels.
struct OpticalCell {
 double temperatureK=300;
 double co2AbsorptionPerM=0, coreWaterAbsorptionPerM=0, companionWaterAbsorptionPerM=0;
 double sootAbsorptionPerM=0, sprayAbsorptionPerM=0;
};
struct ColumnGrid {
 std::size_t nx=1, ny=1, nz=1;
 double cellHeightM=1, topTemperatureK=300;
 // x + nx*(y + ny*z); z=0 is the floor, z=nz-1 the top.
 std::vector<OpticalCell> cells;
};
bool SweepFloorIrradiance(const ColumnGrid&, std::vector<double>& wattsPerM2, std::string& error);
struct Materials {
 Parcels::SubstanceRecord charcoal, water, fuel;
};
bool DefaultMaterials(Materials&, std::string& error); // graphite, water, heptane liquid proxy
struct CellState {
 double charMassKGPerM2=1, waterMassKGPerM2=0, fuelMassKGPerM2=0, temperatureK=300;
 // Gas cooling deferred by the floor. This energy enters the thermal
 // enthalpy only when a subsequent tentative step can actually extract it.
 // It is cleared once the bed reaches the gas temperature: the deferred
 // gas-to-bed transfer is then moot and must not heat the bed later.
 double pendingCoolingJPerM2=0;
};
struct CellForcing {
 double incidentRadiationWPerM2=0, gasTemperatureK=300, convectionWPerM2K=0;
 double waterDepositionKGPerM2S=0, fuelDepositionKGPerM2S=0, depositionEnthalpyWPerM2=0;
 double requestedWaterEvaporationKGPerM2S=0, requestedPyrolysisKGPerM2S=0;
 // Additional endothermic pyrolysis burden beyond the fuel vaporization enthalpy.
 double pyrolysisExcessJPerKG=0;
 double cellHeightM=1;
 // Exact bottom-cell sensible enthalpy above minimumTemperatureK, frozen at step start.
 double gasHeadroomAboveFloorJPerM3=0;
};
struct Options {
 // The shared bed/gas floor defaults to V1's 300 K. V2 may use 250 K.
 double emissivity=0.92, minimumTemperatureK=300, maximumTemperatureK=5000;
 // Solve evaporation and fuel outgassing at saturation instead of prescribing
 // rates. Both requested rates must be zero when this option is enabled.
 bool solveSaturation=false;
};
struct StepResult {
 CellState state;
 double initialEnthalpyJPerM2=0, finalEnthalpyJPerM2=0;
 double waterEvaporationKGPerM2S=0, fuelOutgassingKGPerM2S=0;
 double waterVaporSourceKGPerM3S=0, fuelVaporSourceKGPerM3S=0;
 double floorHeatingWPerM3=0, waterVaporEnthalpyWPerM3=0, fuelVaporEnthalpyWPerM3=0;
 double radiationNetWPerM2=0, pyrolysisReactionWPerM2=0;
 double unextractedCoolingJPerM2=0; // new deferral in this step only
 double clearedCoolingJPerM2=0;     // deferral dropped because the bed reached the gas temperature
};
double Enthalpy(const Materials&, const CellState&);
// Frozen input snapshot -> tentative output; no caller mutation on refusal.
// By default, inventory-cap the prescribed rates. In saturation mode each
// liquid boils at its record's reference pressure until exhausted, in order
// of increasing boiling point (water first for a tie).
// Refuses a missing physical root or retained volatile inventory above its boiling point.
bool AdvanceCell(const Materials&, const CellState&, const CellForcing&, const Options&,
 double dt, StepResult&, std::string& error);
} } }
#endif
