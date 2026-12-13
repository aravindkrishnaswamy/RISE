#ifndef RISE_PARCEL_DEPOSITION_H
#define RISE_PARCEL_DEPOSITION_H
#include "ParcelKernel.h"
#include <cstdint>
namespace RISE {
namespace Simulation {
namespace Parcels {
// origin is the center of the first cell, as in grid.v1.
struct GridDomain {
	std::array<std::uint32_t, 3> dimensions{{1, 1, 1}};
	Vec3 origin{};
	double cellWidth = 1;
	// An imported medium uses its actual affine cell basis. The original
	// scalar-width path remains exact when the configured basis matches.
	std::array<std::int32_t, 3> indexOrigin{};
	std::array<double, 16> indexToWorld{};
	std::array<double, 9> inverse{};
	double affineVolume = 0;
	double Volume() const
	{
		return affineVolume > 0 ? affineVolume : cellWidth * cellWidth * cellWidth;
	}
	std::size_t Cells() const
	{
		return std::size_t(dimensions[0]) * dimensions[1] * dimensions[2];
	}
	std::array<double, 16> Transform() const
	{
		if (affineVolume > 0) return indexToWorld;
		return {{cellWidth, 0, 0, origin[0], 0, cellWidth, 0, origin[1], 0, 0, cellWidth, origin[2], 0, 0, 0, 1}};
	}
};
struct CellParcelPair {
	std::uint32_t cell = 0, parcel = 0;
};
static_assert(sizeof(CellParcelPair) == 8, "CSR entries must remain 8 bytes");
struct CellWeight {
	std::uint32_t cell = 0;
	double weight = 0;
};
struct ParcelStencil {
	std::array<CellWeight, 8> entries{};
	std::uint8_t count = 0;
};
struct DepositionCSR {
	std::vector<CellParcelPair> pairs;
	std::vector<std::size_t> offsets;
	std::vector<ParcelStencil> stencils;
};
// Integrated densities; divide by macro dt exactly once at publication.
struct CellLedger {
	double mass = 0, enthalpy = 0, radiationNet = 0, radiationEmission = 0, absorption = 0;
	Vec3 momentum{};
};
struct CellShadow {
	bool initialized = false;
	double carrierHeatCapacity = 0, vaporDensity = 0, macroElapsed = 0;
	MediumSample medium;
	double anchorTemperature = 300, headroom = 0, anchorEnergy = 0, secantCapacity = 0, minimumCapacity = 0;
	double remainingThermalBudget = 0;
	double macroDivIntegral = 0;
};
bool InitializeCellShadows(const SubstanceRecord&, std::vector<CellShadow>&, double headFloor, std::string& error,
                           bool fireCoupled = false);
bool CellStencil(const GridDomain&, const Vec3&, ParcelStencil&, std::string& error);
bool BuildDepositionCSR(const GridDomain&, const ParcelState&, DepositionCSR&, std::string& error);
// Fixed cell/parcel order, binary64 accumulation, independent of worker count.
// birthLag (empty, or one entry per parcel) delays a parcel born inside this
// substep: parcel p advances substep - birthLag[p], with 0 <= birthLag[p] < substep.
bool AdvanceDepositedParcels(const SubstanceRecord&, const GridDomain&, ParcelState&, std::vector<CellShadow>&,
                             double substep, double macroStep, std::vector<CellLedger>&, unsigned workers,
                             std::string& error, const std::vector<double>& birthLag = {},
                             bool fireCoupled = false);
Vec3 CommitParcelMomentum(const Parcel& before, double finalMass, const MediumSample&, double dt,
                          const DragFactors&, double momentumTheta, const Vec3& gravityImpulse);
}
}
}
#endif
