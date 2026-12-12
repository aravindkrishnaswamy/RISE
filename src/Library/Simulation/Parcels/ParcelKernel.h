#ifndef RISE_PARCEL_KERNEL_H
#define RISE_PARCEL_KERNEL_H
#include "SubstanceRecord.h"
#include "ParcelState.h"
namespace RISE {
namespace Simulation {
namespace Parcels {
struct MediumSample {
	double temperature = 300, density = 1.1766, molarMass = 28.97, vaporMassFraction = 0;
	double pressure = 101325, viscosity = 1.846e-5, conductivity = 0.02624, cp = 1006;
	double diffusivity = 2.5e-5, radiationG = 0, carrierMolarMass = 28.97;
	Vec3 velocity{}, gravity{{0, 0, -9.80665}};
};
struct HeatPartition {
	double convection = 0, radiation = 0, radiationCap = 1;
};
struct DragFactors {
	double e1 = 0, phi2 = 0;
};
struct ParcelStep {
	Parcel parcel;
	// Thermal endpoint remains meaningful after zero-mass burnout.
	double temperature = 0;
	double aliveTime = 0, meanRadius = 0, meanRadiusSquared = 0;
	double radiationEnergy = 0, radiationCap = 1, emissionEnergy = 0;
	Vec3 gravityImpulse{};
};
HeatPartition ApportionCappedHeat(double convectionRaw, double radiationRaw, double target);
DragFactors EvaluateDragFactors(double x);
double CarrierMolarMass(double gasMolarMass, double vaporMassFraction, double vaporMolarMass,
                        double fallback = 28.97, double minimum = 2, double maximum = 200);
double SpaldingMassNumber(double surfaceMassFraction, double gasMassFraction);
double ParcelRadius(const SubstanceRecord&, double mass);
bool AdvanceParcel(const SubstanceRecord&, const Parcel&, const MediumSample&, double dt, ParcelStep&,
                   std::string& error);
// Locked-mass dual-endpoint heat solve used by Stage 2A. It must not apply drag.
bool ReevaluateParcelHeat(const SubstanceRecord&, const Parcel&, const MediumSample&, double dt, double finalMass,
                          ParcelStep&, std::string& error);
}
}
}
#endif
