#ifndef RISE_PARCEL_SOLVER_H
#define RISE_PARCEL_SOLVER_H
#include "../SimulationSolver.h"
namespace RISE {
namespace Simulation {
constexpr const char* ParcelSolverId = "dispersed.parcels";
bool RegisterParcelSolver(std::string& error);
}
}
#endif
