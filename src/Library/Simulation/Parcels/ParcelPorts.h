#ifndef RISE_PARCEL_PORTS_H
#define RISE_PARCEL_PORTS_H
#include "../SimulationSolver.h"
namespace RISE {
namespace Simulation {
namespace Parcels {
PortDeclaration MediumStatePort(bool offers = false);
PortDeclaration ContinuumSourcesPort(bool offers = true);
// `substance`, when given, states the deposited liquid's SubstanceRecord id as the
// port domain (BedDepositionSubstanceDomain): a bed_deposition offer of one
// substance can then never bind an accept declared for another (fail closed).
PortDeclaration BedDepositionPort(bool offers = true, const std::string& substance = std::string());
std::string BedDepositionSubstanceDomain(const std::string& substance);
PortDeclaration SurfaceDepositionPort(bool offers = true);
// Phase 4: liquid.mac <-> dispersed.parcels molecular bridge ports (§6.5).
PortDeclaration LiquidStatePort(bool offers = false);
PortDeclaration BreakupParcelsPort(bool offers = true);
PortDeclaration LiquidDepositionPort(bool offers = true);
// Qualification only; a surrogate route remains preview-only.
bool SpeciesRouteIsPredictive(const std::string& vaporSpeciesId, const std::string& targetSpeciesId);
}
}
}
#endif
