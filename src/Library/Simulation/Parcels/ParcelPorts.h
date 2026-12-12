#ifndef RISE_PARCEL_PORTS_H
#define RISE_PARCEL_PORTS_H
#include "../SimulationSolver.h"
namespace RISE {
namespace Simulation {
namespace Parcels {
PortDeclaration MediumStatePort(bool offers = false);
PortDeclaration ContinuumSourcesPort(bool offers = true);
PortDeclaration BedDepositionPort(bool offers = true);
PortDeclaration SurfaceDepositionPort(bool offers = true);
// Qualification only; a surrogate route remains preview-only.
bool SpeciesRouteIsPredictive(const std::string& vaporSpeciesId, const std::string& targetSpeciesId);
}
}
}
#endif
