#ifndef RISE_PARCEL_PARAMETER_SCHEMA_H
#define RISE_PARCEL_PARAMETER_SCHEMA_H
#include "../SimulationParameterSchema.h"
namespace RISE {
namespace Simulation {
const ParameterSchema& ParcelParameterSchema();
bool RegisterParcelParameterSchema(std::string& error);
}
}
#endif
