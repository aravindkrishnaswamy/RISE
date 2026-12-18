//////////////////////////////////////////////////////////////////////
//
//  FireWetCompanion.cpp - Phase 2 (V1 byte-frozen) staggered wet
//  companion adapter (preview_only).
//
//  Compiled without fast-math or FP contraction (strict IEEE-754),
//  matching FireRunDriver.cpp and FireCondensableStream.cpp.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireWetCompanion.h"
#include "../Parcels/SubstanceRecord.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			constexpr double kReferenceTempK = 300.0;
			constexpr double kReferencePressurePa = 101325.0;
			constexpr double kUniversalGasConstant = 8314.46261815324;
			constexpr double kTauSatMinS = 1.0e-3;
			constexpr double kAlphaSub = 0.50;
			constexpr double kSatDivCap = 0.25;
			constexpr double kCarryFlushTol = 1.0e-30;

			const Simulation::Parcels::SubstanceRecord& WaterRecord()
			{
				static const Simulation::Parcels::SubstanceRecord record = []() {
					Simulation::Parcels::SubstanceRecord w;
					std::string ignored;
					Simulation::Parcels::FindSubstance("water", w, ignored);
					return w;
				}();
				return record;
			}

			const Simulation::CharBed::Materials& BedMaterials()
			{
				static const Simulation::CharBed::Materials materials = []() {
					Simulation::CharBed::Materials m;
					std::string ignored;
					Simulation::CharBed::DefaultMaterials(m, ignored);
					return m;
				}();
				return materials;
			}

			inline std::size_t CellIndex(
				const std::size_t x, const std::size_t y, const std::size_t z,
				const std::size_t nx, const std::size_t ny)
			{
				return (z * ny + y) * nx + x;
			}

			inline std::size_t FaceIndexX(
				const std::size_t fx, const std::size_t y, const std::size_t z,
				const std::size_t nx, const std::size_t ny)
			{
				return (z * ny + y) * (nx + 1u) + fx;
			}

			inline std::size_t FaceIndexY(
				const std::size_t x, const std::size_t fy, const std::size_t z,
				const std::size_t nx, const std::size_t ny)
			{
				return (z * (ny + 1u) + fy) * nx + x;
			}

			inline std::size_t FaceIndexZ(
				const std::size_t x, const std::size_t y, const std::size_t fz,
				const std::size_t nx, const std::size_t ny)
			{
				return (fz * ny + y) * nx + x;
			}

			inline float CanonicalFloat(const double v)
			{
				const float f = static_cast<float>(v);
				return (f == 0.0f) ? 0.0f : f;
			}

			inline double CanonicalDouble(const double v)
			{
				return (v == 0.0) ? 0.0 : v;
			}

			bool GasSpeciesMolarMasses(
				const FireSimulationMethaneRecord& fuel,
				std::array<double, MethaneCarbon>& molarMass,
				std::string* error)
			{
				const auto& order = fuel.SpeciesOrder();
				if( order.size() < MethaneSpeciesCount ) {
					return Fail(error, "wet companion: fuel record lacks complete species order");
				}
				for( std::size_t s = 0u; s < MethaneCarbon; ++s ) {
					const FireThermochemistrySpecies* sp = fuel.FindSpecies(order[s].c_str());
					if( !sp || !(sp->molecularWeightKGPerKMol > 0.0) ) {
						return Fail(error, "wet companion: missing gas species molar mass");
					}
					molarMass[s] = sp->molecularWeightKGPerKMol;
				}
				return true;
			}

			//! Evaluates total wet sensible enthalpy [J/m^3] at temperature T for
			//! core species + companion (qV, qL).
			bool EvaluateWetMixtureEnthalpy(
				const MethaneCellState& coreState,
				const FireSimulationMethaneRecord& fuel,
				const double qV,
				const double qL,
				const double T,
				double& enthalpyJPerM3,
				std::string* error)
			{
				const double tEval = std::clamp(T, fuel.TemperatureMinK(), fuel.TemperatureMaxK());
				std::array<double, MethaneSpeciesCount> h;
				if( !fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(tEval, h.data(), h.size(), error) ) {
					return false;
				}
				double sum = 0.0;
				for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
					sum += coreState.constituent[s] * h[s];
				}
				const double hL = WetCompanionLiquidSensibleEnthalpyJPerKG(tEval, fuel);
				sum += std::max(0.0, qV) * h[MethaneH2O] + std::max(0.0, qL) * hL;
				enthalpyJPerM3 = sum;
				return std::isfinite(sum);
			}

			//! Monotone bisection for T in [tMin, tMax] solving H_wet(T; qV, qL) = targetH.
			bool InvertWetMixtureTemperature(
				const MethaneCellState& coreState,
				const FireSimulationMethaneRecord& fuel,
				const double qV,
				const double qL,
				const double targetH,
				const double tMin,
				const double tMax,
				double& outT,
				std::string* error)
			{
				double hLo = 0.0, hHi = 0.0;
				if( !EvaluateWetMixtureEnthalpy(coreState, fuel, qV, qL, tMin, hLo, error) ||
					!EvaluateWetMixtureEnthalpy(coreState, fuel, qV, qL, tMax, hHi, error) ) {
					return false;
				}
				if( targetH <= hLo ) { outT = tMin; return true; }
				if( targetH >= hHi ) { outT = tMax; return true; }
				double lo = tMin, hi = tMax;
				for( unsigned int iter = 0u; iter < 64u; ++iter ) {
					const double mid = 0.5 * (lo + hi);
					if( mid == lo || mid == hi ) break;
					double hMid = 0.0;
					if( !EvaluateWetMixtureEnthalpy(coreState, fuel, qV, qL, mid, hMid, error) ) {
						return false;
					}
					if( hMid < targetH ) lo = mid;
					else hi = mid;
				}
				outT = 0.5 * (lo + hi);
				return std::isfinite(outT);
			}

			//! Conservative positivity-preserving Zalesak FCT substep for one nonnegative
			//! companion field phi [kg/m^3] carried as a mass fraction Y = phi / rho on
			//! the core's accepted gas mass flux F [kg/(m^2*s)], plus mass-fraction
			//! central diffusion.  `rho` is the carrier gas density at the start of this
			//! substep.  Positivity clips (round-off once the caller's CFL holds) are
			//! accumulated in clipKG so the inventory ledger stays exact.
			void AdvanceScalarZalesakFCTSubstep(
				const std::array<std::size_t, 3>& dims,
				const double dx,
				const double subDt,
				const std::array<FireCondensableBoundaryKind, 6>& boundary,
				const std::size_t sideWallMinZ,
				const std::array<const std::vector<double>*, 3>& massFlux,
				const std::vector<double>& rho,
				const std::vector<double>& diff,
				std::vector<double>& phi,
				std::vector<double>& lowPhi,
				std::vector<double>& lowX, std::vector<double>& lowY, std::vector<double>& lowZ,
				std::vector<double>& antiX, std::vector<double>& antiY, std::vector<double>& antiZ,
				std::vector<double>& pPlus, std::vector<double>& pMinus,
				std::vector<double>& rPlus, std::vector<double>& rMinus,
				double& outflowKG,
				double& clipKG)
			{
				const std::size_t nx = dims[0], ny = dims[1], nz = dims[2];
				const std::size_t cells = nx * ny * nz;
				const double invDx = 1.0 / dx;
				const double dtOverDx = subDt * invDx;
				const double faceArea = dx * dx;
				const double cellVol = faceArea * dx;
				const std::vector<double>& fxs = *massFlux[0];
				const std::vector<double>& fys = *massFlux[1];
				const std::vector<double>& fzs = *massFlux[2];
				auto Y = [&](const std::size_t c) { return (rho[c] > 0.0) ? (phi[c] / rho[c]) : 0.0; };
				// One interior face: upwind mass-fraction flux, centered high-order flux,
				// and rho-weighted mass-fraction diffusion.
				auto interiorFace = [&](const double f, const std::size_t cL, const std::size_t cR,
					double& low, double& anti) {
					const double yL = Y(cL), yR = Y(cR);
					const double fUp = (f >= 0.0) ? (f * yL) : (f * yR);
					const double fHigh = f * 0.5 * (yL + yR);
					const double dFace = 0.5 * (diff[cL] + diff[cR]);
					const double rhoFace = 0.5 * (rho[cL] + rho[cR]);
					const double fDiff = -rhoFace * dFace * (yR - yL) * invDx;
					low = fUp + fDiff;
					anti = fHigh - fUp;
				};

				// 1. Low-order monotone upwind + diffusion fluxes and antidiffusive fluxes.
				//    Open boundaries carry companion mass out only (inflowing air is dry).
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						const bool skirt = (sideWallMinZ > 0u && z >= sideWallMinZ);
						{
							const std::size_t fi = FaceIndexX(0u, y, z, nx, ny);
							const bool wall = boundary[0] == FireCondensableBoundaryAdiabaticWall || skirt;
							lowX[fi] = (!wall && fxs[fi] < 0.0) ? (fxs[fi] * Y(CellIndex(0u, y, z, nx, ny))) : 0.0;
							antiX[fi] = 0.0;
						}
						for( std::size_t fx = 1u; fx < nx; ++fx ) {
							const std::size_t fi = FaceIndexX(fx, y, z, nx, ny);
							interiorFace(fxs[fi], CellIndex(fx - 1u, y, z, nx, ny), CellIndex(fx, y, z, nx, ny),
								lowX[fi], antiX[fi]);
						}
						{
							const std::size_t fi = FaceIndexX(nx, y, z, nx, ny);
							const bool wall = boundary[1] == FireCondensableBoundaryAdiabaticWall || skirt;
							lowX[fi] = (!wall && fxs[fi] > 0.0) ? (fxs[fi] * Y(CellIndex(nx - 1u, y, z, nx, ny))) : 0.0;
							antiX[fi] = 0.0;
						}
					}
				}
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						const bool skirt = (sideWallMinZ > 0u && z >= sideWallMinZ);
						{
							const std::size_t fi = FaceIndexY(x, 0u, z, nx, ny);
							const bool wall = boundary[2] == FireCondensableBoundaryAdiabaticWall || skirt;
							lowY[fi] = (!wall && fys[fi] < 0.0) ? (fys[fi] * Y(CellIndex(x, 0u, z, nx, ny))) : 0.0;
							antiY[fi] = 0.0;
						}
						for( std::size_t fy = 1u; fy < ny; ++fy ) {
							const std::size_t fi = FaceIndexY(x, fy, z, nx, ny);
							interiorFace(fys[fi], CellIndex(x, fy - 1u, z, nx, ny), CellIndex(x, fy, z, nx, ny),
								lowY[fi], antiY[fi]);
						}
						{
							const std::size_t fi = FaceIndexY(x, ny, z, nx, ny);
							const bool wall = boundary[3] == FireCondensableBoundaryAdiabaticWall || skirt;
							lowY[fi] = (!wall && fys[fi] > 0.0) ? (fys[fi] * Y(CellIndex(x, ny - 1u, z, nx, ny))) : 0.0;
							antiY[fi] = 0.0;
						}
					}
				}
				for( std::size_t y = 0u; y < ny; ++y ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						{
							const std::size_t fi = FaceIndexZ(x, y, 0u, nx, ny);
							const bool wall = boundary[4] == FireCondensableBoundaryAdiabaticWall;
							lowZ[fi] = (!wall && fzs[fi] < 0.0) ? (fzs[fi] * Y(CellIndex(x, y, 0u, nx, ny))) : 0.0;
							antiZ[fi] = 0.0;
						}
						for( std::size_t fz = 1u; fz < nz; ++fz ) {
							const std::size_t fi = FaceIndexZ(x, y, fz, nx, ny);
							interiorFace(fzs[fi], CellIndex(x, y, fz - 1u, nx, ny), CellIndex(x, y, fz, nx, ny),
								lowZ[fi], antiZ[fi]);
						}
						{
							const std::size_t fi = FaceIndexZ(x, y, nz, nx, ny);
							const bool wall = boundary[5] == FireCondensableBoundaryAdiabaticWall;
							lowZ[fi] = (!wall && fzs[fi] > 0.0) ? (fzs[fi] * Y(CellIndex(x, y, nz - 1u, nx, ny))) : 0.0;
							antiZ[fi] = 0.0;
						}
					}
				}

				// 2. Low-order predictor.  Nonnegative whenever subDt * (outflow mass flux / rho_i
				//    + sum_f D_f rho_f / rho_i / dx) / dx <= 1 (CommitAndAdvanceWetCompanionFCT keeps
				//    it <= 0.40); any residual round-off clip is ledgered.
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						for( std::size_t x = 0u; x < nx; ++x ) {
							const std::size_t ci = CellIndex(x, y, z, nx, ny);
							const double div =
								(lowX[FaceIndexX(x + 1u, y, z, nx, ny)] - lowX[FaceIndexX(x, y, z, nx, ny)]) +
								(lowY[FaceIndexY(x, y + 1u, z, nx, ny)] - lowY[FaceIndexY(x, y, z, nx, ny)]) +
								(lowZ[FaceIndexZ(x, y, z + 1u, nx, ny)] - lowZ[FaceIndexZ(x, y, z, nx, ny)]);
							const double raw = phi[ci] - dtOverDx * div;
							if( raw < 0.0 ) clipKG += -raw * cellVol;
							lowPhi[ci] = std::max(0.0, raw);
						}
					}
				}

				// 3. Zalesak FCT antidiffusive sums P_i^+ and P_i^-.
				pPlus.assign(cells, 0.0);
				pMinus.assign(cells, 0.0);
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						for( std::size_t fx = 1u; fx < nx; ++fx ) {
							const double a = dtOverDx * antiX[FaceIndexX(fx, y, z, nx, ny)];
							const std::size_t cL = CellIndex(fx - 1u, y, z, nx, ny);
							const std::size_t cR = CellIndex(fx, y, z, nx, ny);
							if( a > 0.0 ) { pMinus[cL] += a; pPlus[cR] += a; }
							else if( a < 0.0 ) { pPlus[cL] -= a; pMinus[cR] -= a; }
						}
					}
				}
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						for( std::size_t fy = 1u; fy < ny; ++fy ) {
							const double a = dtOverDx * antiY[FaceIndexY(x, fy, z, nx, ny)];
							const std::size_t cL = CellIndex(x, fy - 1u, z, nx, ny);
							const std::size_t cR = CellIndex(x, fy, z, nx, ny);
							if( a > 0.0 ) { pMinus[cL] += a; pPlus[cR] += a; }
							else if( a < 0.0 ) { pPlus[cL] -= a; pMinus[cR] -= a; }
						}
					}
				}
				for( std::size_t y = 0u; y < ny; ++y ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						for( std::size_t fz = 1u; fz < nz; ++fz ) {
							const double a = dtOverDx * antiZ[FaceIndexZ(x, y, fz, nx, ny)];
							const std::size_t cL = CellIndex(x, y, fz - 1u, nx, ny);
							const std::size_t cR = CellIndex(x, y, fz, nx, ny);
							if( a > 0.0 ) { pMinus[cL] += a; pPlus[cR] += a; }
							else if( a < 0.0 ) { pPlus[cL] -= a; pMinus[cR] -= a; }
						}
					}
				}

				// 4. Cell allowable bounds [phiMin, phiMax] with strict positivity (>= 0) -> R_i^+, R_i^-.
				rPlus.assign(cells, 0.0);
				rMinus.assign(cells, 0.0);
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						for( std::size_t x = 0u; x < nx; ++x ) {
							const std::size_t ci = CellIndex(x, y, z, nx, ny);
							double loVal = std::min(phi[ci], lowPhi[ci]);
							double hiVal = std::max(phi[ci], lowPhi[ci]);
							auto consider = [&](const std::size_t nb) {
								loVal = std::min(loVal, std::min(phi[nb], lowPhi[nb]));
								hiVal = std::max(hiVal, std::max(phi[nb], lowPhi[nb]));
							};
							if( x > 0u ) consider(CellIndex(x - 1u, y, z, nx, ny));
							if( x + 1u < nx ) consider(CellIndex(x + 1u, y, z, nx, ny));
							if( y > 0u ) consider(CellIndex(x, y - 1u, z, nx, ny));
							if( y + 1u < ny ) consider(CellIndex(x, y + 1u, z, nx, ny));
							if( z > 0u ) consider(CellIndex(x, y, z - 1u, nx, ny));
							if( z + 1u < nz ) consider(CellIndex(x, y, z + 1u, nx, ny));
							loVal = std::max(0.0, loVal);
							const double qPlus = std::max(0.0, hiVal - lowPhi[ci]);
							const double qMinus = std::max(0.0, lowPhi[ci] - loVal);
							rPlus[ci] = (pPlus[ci] > 0.0) ? std::min(1.0, qPlus / pPlus[ci]) : 0.0;
							rMinus[ci] = (pMinus[ci] > 0.0) ? std::min(1.0, qMinus / pMinus[ci]) : 0.0;
						}
					}
				}

				// 5. Apply limited antidiffusive fluxes conservatively.
				phi = lowPhi;
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						for( std::size_t fx = 1u; fx < nx; ++fx ) {
							const double a = dtOverDx * antiX[FaceIndexX(fx, y, z, nx, ny)];
							const std::size_t cL = CellIndex(fx - 1u, y, z, nx, ny);
							const std::size_t cR = CellIndex(fx, y, z, nx, ny);
							const double cLim = (a > 0.0) ? std::min(rMinus[cL], rPlus[cR])
							                              : std::min(rPlus[cL], rMinus[cR]);
							const double corr = cLim * a;
							phi[cL] -= corr;
							phi[cR] += corr;
						}
					}
				}
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						for( std::size_t fy = 1u; fy < ny; ++fy ) {
							const double a = dtOverDx * antiY[FaceIndexY(x, fy, z, nx, ny)];
							const std::size_t cL = CellIndex(x, fy - 1u, z, nx, ny);
							const std::size_t cR = CellIndex(x, fy, z, nx, ny);
							const double cLim = (a > 0.0) ? std::min(rMinus[cL], rPlus[cR])
							                              : std::min(rPlus[cL], rMinus[cR]);
							const double corr = cLim * a;
							phi[cL] -= corr;
							phi[cR] += corr;
						}
					}
				}
				for( std::size_t y = 0u; y < ny; ++y ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						for( std::size_t fz = 1u; fz < nz; ++fz ) {
							const double a = dtOverDx * antiZ[FaceIndexZ(x, y, fz, nx, ny)];
							const std::size_t cL = CellIndex(x, y, fz - 1u, nx, ny);
							const std::size_t cR = CellIndex(x, y, fz, nx, ny);
							const double cLim = (a > 0.0) ? std::min(rMinus[cL], rPlus[cR])
							                              : std::min(rPlus[cL], rMinus[cR]);
							const double corr = cLim * a;
							phi[cL] -= corr;
							phi[cR] += corr;
						}
					}
				}
				// Zalesak keeps phi >= loVal >= 0 up to round-off; ledger any clip.
				for( double& vCell : phi ) {
					if( vCell < 0.0 ) {
						clipKG += -vCell * cellVol;
						vCell = 0.0;
					}
					vCell = CanonicalDouble(vCell);
				}

				// 6. Boundary outflow ledger [kg].
				const double scale = subDt * faceArea;
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t y = 0u; y < ny; ++y ) {
						outflowKG += scale * (-lowX[FaceIndexX(0u, y, z, nx, ny)] + lowX[FaceIndexX(nx, y, z, nx, ny)]);
					}
				}
				for( std::size_t z = 0u; z < nz; ++z ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						outflowKG += scale * (-lowY[FaceIndexY(x, 0u, z, nx, ny)] + lowY[FaceIndexY(x, ny, z, nx, ny)]);
					}
				}
				for( std::size_t y = 0u; y < ny; ++y ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						outflowKG += scale * (-lowZ[FaceIndexZ(x, y, 0u, nx, ny)] + lowZ[FaceIndexZ(x, y, nz, nx, ny)]);
					}
				}
			}

			RISECBOR64::Bytes PackDoubleVector(const std::vector<double>& values)
			{
				RISECBOR64::Bytes out(values.size() * 8u);
				for( std::size_t i = 0u; i < values.size(); ++i ) {
					std::uint64_t bits = 0u;
					const double v = CanonicalDouble(values[i]);
					std::memcpy(&bits, &v, 8u);
					for( unsigned int k = 0u; k < 8u; ++k ) {
						out[i * 8u + k] = static_cast<unsigned char>((bits >> (8u * k)) & 0xffu);
					}
				}
				return out;
			}

			bool UnpackDoubleVector(const RISECBOR64::Bytes& bytes, std::vector<double>& out)
			{
				if( bytes.size() % 8u != 0u ) return false;
				const std::size_t count = bytes.size() / 8u;
				out.resize(count);
				for( std::size_t i = 0u; i < count; ++i ) {
					std::uint64_t bits = 0u;
					for( unsigned int k = 0u; k < 8u; ++k ) {
						bits |= static_cast<std::uint64_t>(bytes[i * 8u + k]) << (8u * k);
					}
					double v = 0.0;
					std::memcpy(&v, &bits, 8u);
					if( !std::isfinite(v) ) return false;
					out[i] = CanonicalDouble(v);
				}
				return true;
			}
		}

		void FireWetCompanionState::Reset(const std::array<std::size_t, 3>& dims, const double dxM)
		{
			dimensions = dims;
			cellWidthM = dxM;
			enabled = true;
			const std::size_t cells = dims[0] * dims[1] * dims[2];
			vaporKGPerM3.assign(cells, 0.0);
			liquidKGPerM3.assign(cells, 0.0);
			carryFuelMassKGPerM3.assign(cells, 0.0);
			carryH2OMassKGPerM3.assign(cells, 0.0);
			carryEnthalpyJPerM3.assign(cells, 0.0);
			for( auto& axis : carryMomentumKGPerM2S ) axis.assign(cells, 0.0);
			cumulativeInjectedVaporKG = 0.0;
			cumulativeOutflowVaporKG = 0.0;
			cumulativeOutflowLiquidKG = 0.0;
			cumulativeNetCondensedKG = 0.0;
			cumulativePositivityClipKG = 0.0;
		}

		void FireWetCompanionState::Clear()
		{
			dimensions = {{0u, 0u, 0u}};
			cellWidthM = 0.0;
			enabled = false;
			vaporKGPerM3.clear();
			liquidKGPerM3.clear();
			carryFuelMassKGPerM3.clear();
			carryH2OMassKGPerM3.clear();
			carryEnthalpyJPerM3.clear();
			for( auto& axis : carryMomentumKGPerM2S ) axis.clear();
			cumulativeInjectedVaporKG = 0.0;
			cumulativeOutflowVaporKG = 0.0;
			cumulativeOutflowLiquidKG = 0.0;
			cumulativeNetCondensedKG = 0.0;
			cumulativePositivityClipKG = 0.0;
		}

		double FireWetCompanionState::TotalVaporMassKG() const
		{
			const double cellVol = cellWidthM * cellWidthM * cellWidthM;
			double sum = 0.0;
			for( const double v : vaporKGPerM3 ) sum += v;
			return sum * cellVol;
		}

		double FireWetCompanionState::TotalLiquidMassKG() const
		{
			const double cellVol = cellWidthM * cellWidthM * cellWidthM;
			double sum = 0.0;
			for( const double v : liquidKGPerM3 ) sum += v;
			return sum * cellVol;
		}

		double WetCompanionLatentHeatRefJPerKG()
		{
			return WaterRecord().latentHeatAtReference;
		}

		double WetCompanionLiquidSpecificHeatJPerKGK(
			const double temperatureK,
			const FireSimulationMethaneRecord& fuel)
		{
			const double cpLiq = WaterRecord().liquidCp;
			if( temperatureK <= WaterRecord().boilingTemperature ) return cpLiq;
			const double tEval = std::clamp(temperatureK, fuel.TemperatureMinK(), fuel.TemperatureMaxK());
			std::array<double, MethaneSpeciesCount> cp;
			if( fuel.CpBySpeciesOrderJPerKGK(tEval, cp.data(), cp.size(), nullptr) && cp[MethaneH2O] > 0.0 ) {
				return cp[MethaneH2O];
			}
			return cpLiq;
		}

		double WetCompanionLiquidSensibleEnthalpyJPerKG(
			const double temperatureK,
			const FireSimulationMethaneRecord& fuel)
		{
			const double cpLiq = WaterRecord().liquidCp;
			const double boilingK = WaterRecord().boilingTemperature;
			if( temperatureK <= boilingK ) {
				return cpLiq * (temperatureK - kReferenceTempK);
			}
			const double hBoilLiq = cpLiq * (boilingK - kReferenceTempK);
			double hBoilVap = 0.0, hTVap = 0.0;
			const double tEval = std::clamp(temperatureK, fuel.TemperatureMinK(), fuel.TemperatureMaxK());
			if( fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, boilingK, hBoilVap, nullptr) &&
				fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, tEval, hTVap, nullptr) ) {
				return hBoilLiq + (hTVap - hBoilVap);
			}
			return cpLiq * (temperatureK - kReferenceTempK);
		}

		double PreviewWetHeatCapacityRatio(
			const MethaneCellState& coreState,
			const FireSimulationMethaneRecord& fuel,
			const double companionVaporKGPerM3,
			const double companionLiquidKGPerM3)
		{
			const double qV = std::max(0.0, companionVaporKGPerM3);
			const double qL = std::max(0.0, companionLiquidKGPerM3);
			if( qV == 0.0 && qL == 0.0 ) return 1.0;
			const double tEval = std::clamp(coreState.temperatureK, fuel.TemperatureMinK(), fuel.TemperatureMaxK());
			std::array<double, MethaneSpeciesCount> cp;
			if( !fuel.CpBySpeciesOrderJPerKGK(tEval, cp.data(), cp.size(), nullptr) ) return 1.0;
			double ctCore = 0.0;
			for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
				ctCore += std::max(0.0, coreState.constituent[s]) * cp[s];
			}
			if( !(ctCore > 0.0) || !std::isfinite(ctCore) ) return 1.0;
			const double cpLiq = WetCompanionLiquidSpecificHeatJPerKGK(tEval, fuel);
			const double ctExt = qV * cp[MethaneH2O] + qL * cpLiq;
			const double ratio = (ctCore + ctExt) / ctCore;
			return (std::isfinite(ratio) && ratio >= 1.0) ? ratio : 1.0;
		}

		double WetCompanionLiquidCpRefJPerKGK()
		{
			return WaterRecord().liquidCp;
		}

		double WetCompanionBoilingTemperatureK()
		{
			return WaterRecord().boilingTemperature;
		}

		bool SolveWetCompanionSaturationCell(
			const MethaneCellState& coreStateAfterChemAndInterphase,
			const FireSimulationMethaneRecord& fuel,
			const double companionVaporKGPerM3,
			const double companionLiquidKGPerM3,
			const double minimumTemperatureK,
			const double maximumTemperatureK,
			const double alphaSub,
			const double dtS,
			const double cellWidthM,
			WetSaturationCellResult& out,
			std::string* error)
		{
			out = WetSaturationCellResult();
			if( !fuel.IsValid() || !(dtS >= 0.0) || !(cellWidthM > 0.0) ||
				!(alphaSub > 0.0 && alphaSub <= 1.0) ) {
				return Fail(error, "wet companion saturation input is invalid");
			}
			const double qV = std::max(0.0, companionVaporKGPerM3);
			const double qL = std::max(0.0, companionLiquidKGPerM3);
			if( qV == 0.0 && qL == 0.0 ) return true;

			std::array<double, MethaneCarbon> molarMass;
			if( !GasSpeciesMolarMasses(fuel, molarMass, error) ) return false;
			const double wH2O = molarMass[MethaneH2O];
			const double lvRef = WetCompanionLatentHeatRefJPerKG();
			const Simulation::Parcels::SubstanceRecord& water = WaterRecord();

			const double rhoH2OCore = std::max(0.0, coreStateAfterChemAndInterphase.constituent[MethaneH2O]);
			const double rhoVTot = rhoH2OCore + qV;
			double nNonH2O = 0.0;
			double rhoNonH2O = 0.0;
			for( std::size_t s = 0u; s < MethaneCarbon; ++s ) {
				if( s == MethaneH2O ) continue;
				const double rhoS = std::max(0.0, coreStateAfterChemAndInterphase.constituent[s]);
				rhoNonH2O += rhoS;
				nNonH2O += rhoS / molarMass[s];
			}
			const double rhoGTot = rhoNonH2O + rhoVTot;
			if( !(rhoGTot > 0.0) ) return true;

			const double tMin = std::max(minimumTemperatureK, fuel.TemperatureMinK());
			const double tMax = std::min(maximumTemperatureK, fuel.TemperatureMaxK());
			const double t0 = std::clamp(coreStateAfterChemAndInterphase.temperatureK, tMin, tMax);

			double hWet0 = 0.0, hWetMin = 0.0, hWetMax = 0.0;
			if( !EvaluateWetMixtureEnthalpy(coreStateAfterChemAndInterphase, fuel, qV, qL, t0, hWet0, error) ||
				!EvaluateWetMixtureEnthalpy(coreStateAfterChemAndInterphase, fuel, qV, qL, tMin, hWetMin, error) ||
				!EvaluateWetMixtureEnthalpy(coreStateAfterChemAndInterphase, fuel, qV, qL, tMax, hWetMax, error) ) {
				return false;
			}

			auto chiSat = [&](const double T) {
				return std::min(2.0, water.SaturationPressure(T, 1.0) / kReferencePressurePa);
			};

			// Fast O(1) check at delta_rho == 0 (Appendix A §4.1 item 3).
			const double chi0 = chiSat(t0);
			const double f0 = (rhoVTot / wH2O) * (1.0 - chi0) - nNonH2O * chi0;
			if( f0 <= 0.0 && qL <= 0.0 ) return true;
			if( f0 >= 0.0 && qV <= 0.0 ) return true;

			// Compute L_v(tMin) and L_v(tMax) for headroom bounds.
			double hVMin = 0.0, hVMax = 0.0;
			if( !fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, tMin, hVMin, error) ||
				!fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, tMax, hVMax, error) ) {
				return false;
			}
			const double lvMin = std::max(1.0e5, lvRef + hVMin - WetCompanionLiquidSensibleEnthalpyJPerKG(tMin, fuel));
			const double lvMax = std::max(1.0e5, lvRef + hVMax - WetCompanionLiquidSensibleEnthalpyJPerKG(tMax, fuel));

			double lo = 0.0, hi = 0.0;
			if( f0 <= 0.0 ) {
				// Undersaturated with qL > 0: evaporate liquid into companion vapor (delta_rho < 0).
				const double evapHeadroom = alphaSub * std::max(0.0, hWet0 - hWetMin) / lvMin;
				lo = -std::min(alphaSub * qL, evapHeadroom);
				hi = 0.0;
			} else {
				// Supersaturated with qV > 0: condense companion vapor into liquid (delta_rho > 0).
				const double gasReserve = std::max(0.0, rhoGTot - std::max(0.5 * rhoGTot, 1.0e-6));
				const double condHeadroom = alphaSub * std::max(0.0, hWetMax - hWet0) / lvMax;
				lo = 0.0;
				hi = std::min({alphaSub * qV, gasReserve, condHeadroom});
			}
			if( !(hi > lo) ) return true;

			auto residualAt = [&](const double deltaRho, double& fVal) -> bool {
				const double targetH = hWet0 + deltaRho * lvRef;
				double T = t0;
				if( !InvertWetMixtureTemperature(coreStateAfterChemAndInterphase, fuel,
					qV - deltaRho, qL + deltaRho, targetH, tMin, tMax, T, error) ) {
					return false;
				}
				const double chi = chiSat(T);
				fVal = ((rhoVTot - deltaRho) / wH2O) * (1.0 - chi) - nNonH2O * chi;
				return std::isfinite(fVal);
			};

			double fLo = 0.0, fHi = 0.0;
			if( !residualAt(lo, fLo) || !residualAt(hi, fHi) ) return false;

			double deltaEq = 0.0;
			// f(deltaRho) is strictly decreasing in deltaRho.
			if( f0 > 0.0 ) {
				// Seeking root on [0, hi] with fLo == f0 > 0.
				if( fHi >= 0.0 ) {
					deltaEq = hi;
				} else {
					double a = lo, b = hi;
					for( unsigned int iter = 0u; iter < 56u; ++iter ) {
						const double mid = 0.5 * (a + b);
						if( mid == a || mid == b ) break;
						double fMid = 0.0;
						if( !residualAt(mid, fMid) ) return false;
						if( fMid > 0.0 ) a = mid;
						else b = mid;
					}
					deltaEq = 0.5 * (a + b);
				}
			} else {
				// Seeking root on [lo, 0] with fHi == f0 <= 0.
				if( fLo <= 0.0 ) {
					deltaEq = lo;
				} else {
					double a = lo, b = hi;
					for( unsigned int iter = 0u; iter < 56u; ++iter ) {
						const double mid = 0.5 * (a + b);
						if( mid == a || mid == b ) break;
						double fMid = 0.0;
						if( !residualAt(mid, fMid) ) return false;
						if( fMid > 0.0 ) a = mid;
						else b = mid;
					}
					deltaEq = 0.5 * (a + b);
				}
			}

			out.equilibriumDeltaRhoKGPerM3 = CanonicalDouble(deltaEq);
			if( deltaEq == 0.0 || dtS == 0.0 ) return true;

			// Finite-timescale relaxation tau_sat = max(tau_sat,min, 2 * dt_acoustic).
			const double nTot = nNonH2O + rhoVTot / wH2O;
			const double wBar = (nTot > 0.0) ? (rhoGTot / nTot) : 28.97;
			const double soundSpeed = std::sqrt(std::max(1.0, 1.4 * (kUniversalGasConstant / wBar) * t0));
			const double dtAcoustic = cellWidthM / soundSpeed;
			const double tauSat = std::max(kTauSatMinS, 2.0 * dtAcoustic);
			const double relax = -std::expm1(-dtS / tauSat);
			double deltaCond = relax * deltaEq;

			// Cap |Delta(dt * S_div)_sat| <= 0.25.
			// S_div change per unit deltaCond: - (wBar / (rhoGTot * wH2O)) + L_v(T_0) / (C_{T,wet} * T_0).
			std::array<double, MethaneSpeciesCount> cp;
			if( !fuel.CpBySpeciesOrderJPerKGK(t0, cp.data(), cp.size(), error) ) return false;
			double ctWet = 0.0;
			for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
				ctWet += std::max(0.0, coreStateAfterChemAndInterphase.constituent[s]) * cp[s];
			}
			ctWet += qV * cp[MethaneH2O] + qL * WetCompanionLiquidSpecificHeatJPerKGK(t0, fuel);
			double hV0 = 0.0;
			if( !fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, t0, hV0, error) ) return false;
			const double lv0 = lvRef + hV0 - WetCompanionLiquidSensibleEnthalpyJPerKG(t0, fuel);
			const double divPerKGPerM3 =
				-(wBar / (rhoGTot * wH2O)) + ((ctWet > 0.0 && t0 > 0.0) ? (lv0 / (ctWet * t0)) : 0.0);
			const double rawDiv = deltaCond * divPerKGPerM3;
			if( std::fabs(rawDiv) > kSatDivCap ) {
				deltaCond *= (kSatDivCap / std::fabs(rawDiv));
			}

			out.deltaRhoCondKGPerM3 = CanonicalDouble(deltaCond);
			out.latentEnthalpyDeltaJPerM3 = CanonicalDouble(deltaCond * lvRef);
			out.scaledDivergenceDelta = CanonicalDouble(deltaCond * divPerKGPerM3);
			return true;
		}

		void RestrictCellMomentumRateToMACFaces(
			const std::array<std::size_t, 3>& dims,
			const std::array<FireCondensableBoundaryKind, 6>& boundary,
			const std::size_t sideWallMinZ,
			const std::array<std::vector<double>, 3>& cellMomentumRateKGPerM2S2,
			std::array<std::vector<float>, 3>& faceMomentumRateKGPerM2S2)
		{
			const std::size_t nx = dims[0], ny = dims[1], nz = dims[2];
			faceMomentumRateKGPerM2S2[0].assign((nx + 1u) * ny * nz, 0.0f);
			faceMomentumRateKGPerM2S2[1].assign(nx * (ny + 1u) * nz, 0.0f);
			faceMomentumRateKGPerM2S2[2].assign(nx * ny * (nz + 1u), 0.0f);

			const auto& px = cellMomentumRateKGPerM2S2[0];
			const auto& py = cellMomentumRateKGPerM2S2[1];
			const auto& pz = cellMomentumRateKGPerM2S2[2];

			// X faces
			for( std::size_t z = 0u; z < nz; ++z ) {
				const bool skirtWall = (sideWallMinZ > 0u && z >= sideWallMinZ);
				for( std::size_t y = 0u; y < ny; ++y ) {
					if( boundary[0] == FireCondensableBoundaryPressureOpen && !skirtWall ) {
						faceMomentumRateKGPerM2S2[0][FaceIndexX(0u, y, z, nx, ny)] =
							CanonicalFloat(px[CellIndex(0u, y, z, nx, ny)]);
					}
					for( std::size_t fx = 1u; fx < nx; ++fx ) {
						const double avg = 0.5 * (px[CellIndex(fx - 1u, y, z, nx, ny)] +
							px[CellIndex(fx, y, z, nx, ny)]);
						faceMomentumRateKGPerM2S2[0][FaceIndexX(fx, y, z, nx, ny)] = CanonicalFloat(avg);
					}
					if( boundary[1] == FireCondensableBoundaryPressureOpen && !skirtWall ) {
						faceMomentumRateKGPerM2S2[0][FaceIndexX(nx, y, z, nx, ny)] =
							CanonicalFloat(px[CellIndex(nx - 1u, y, z, nx, ny)]);
					}
				}
			}

			// Y faces
			for( std::size_t z = 0u; z < nz; ++z ) {
				const bool skirtWall = (sideWallMinZ > 0u && z >= sideWallMinZ);
				for( std::size_t x = 0u; x < nx; ++x ) {
					if( boundary[2] == FireCondensableBoundaryPressureOpen && !skirtWall ) {
						faceMomentumRateKGPerM2S2[1][FaceIndexY(x, 0u, z, nx, ny)] =
							CanonicalFloat(py[CellIndex(x, 0u, z, nx, ny)]);
					}
					for( std::size_t fy = 1u; fy < ny; ++fy ) {
						const double avg = 0.5 * (py[CellIndex(x, fy - 1u, z, nx, ny)] +
							py[CellIndex(x, fy, z, nx, ny)]);
						faceMomentumRateKGPerM2S2[1][FaceIndexY(x, fy, z, nx, ny)] = CanonicalFloat(avg);
					}
					if( boundary[3] == FireCondensableBoundaryPressureOpen && !skirtWall ) {
						faceMomentumRateKGPerM2S2[1][FaceIndexY(x, ny, z, nx, ny)] =
							CanonicalFloat(py[CellIndex(x, ny - 1u, z, nx, ny)]);
					}
				}
			}

			// Z faces
			for( std::size_t y = 0u; y < ny; ++y ) {
				for( std::size_t x = 0u; x < nx; ++x ) {
					if( boundary[4] == FireCondensableBoundaryPressureOpen ) {
						faceMomentumRateKGPerM2S2[2][FaceIndexZ(x, y, 0u, nx, ny)] =
							CanonicalFloat(pz[CellIndex(x, y, 0u, nx, ny)]);
					}
					for( std::size_t fz = 1u; fz < nz; ++fz ) {
						const double avg = 0.5 * (pz[CellIndex(x, y, fz - 1u, nx, ny)] +
							pz[CellIndex(x, y, fz, nx, ny)]);
						faceMomentumRateKGPerM2S2[2][FaceIndexZ(x, y, fz, nx, ny)] = CanonicalFloat(avg);
					}
					if( boundary[5] == FireCondensableBoundaryPressureOpen ) {
						faceMomentumRateKGPerM2S2[2][FaceIndexZ(x, y, nz, nx, ny)] =
							CanonicalFloat(pz[CellIndex(x, y, nz - 1u, nx, ny)]);
					}
				}
			}
		}

		bool EvaluateWetCompanionSubstep(
			const std::array<std::size_t, 3>& dims,
			const double cellWidthM,
			const std::array<FireCondensableBoundaryKind, 6>& boundary,
			const std::size_t sideWallMinZ,
			const std::vector<MethaneCellState>& beginningCore,
			const std::vector<std::array<double, 3>>& cellVelocityMPerS,
			const FireSimulationMethaneRecord& fuel,
			const double minimumTemperatureK,
			const double maximumTemperatureK,
			const double dtS,
			const bool staggeredPolicy,
			const FireWetCompanionState& state,
			const FireWetInterphaseInput* interphase,
			const std::vector<double>* bedWaterVaporRateKGPerM3S,
			const std::vector<double>* bedFuelVaporRateKGPerM3S,
			const std::vector<double>* bedFloorHeatingWPerM3,
			const std::vector<double>* bedVaporEnthalpyWPerM3,
			std::vector<MethaneSourcePacket>& packets,
			std::vector<double>& fuelZ0DeltaKGPerM3,
			WetCompanionSubstepResult& result,
			std::string* error)
		{
			const std::size_t cells = dims[0] * dims[1] * dims[2];
			if( cells == 0u || beginningCore.size() != cells || packets.size() != cells ||
				cellVelocityMPerS.size() != cells || state.vaporKGPerM3.size() != cells ||
				state.liquidKGPerM3.size() != cells || !(dtS > 0.0) || !(cellWidthM > 0.0) ) {
				return Fail(error, "wet companion substep inputs have mismatched dimensions");
			}
			std::array<double, MethaneCarbon> molarMass;
			if( !GasSpeciesMolarMasses(fuel, molarMass, error) ) return false;
			const double wH2O = molarMass[MethaneH2O];

			const bool hasInterphase = interphase && interphase->HasData(cells);
			const bool hasBedWater = bedWaterVaporRateKGPerM3S && bedWaterVaporRateKGPerM3S->size() == cells;
			const bool hasBedFuel = bedFuelVaporRateKGPerM3S && bedFuelVaporRateKGPerM3S->size() == cells;
			const bool hasBedHeat = bedFloorHeatingWPerM3 && bedFloorHeatingWPerM3->size() == cells;
			const bool hasBedVapH = bedVaporEnthalpyWPerM3 && bedVaporEnthalpyWPerM3->size() == cells;

			result = WetCompanionSubstepResult();
			result.deltaVaporKGPerM3.assign(cells, 0.0);
			result.deltaLiquidKGPerM3.assign(cells, 0.0);
			result.companionScaledDivDelta.assign(cells, 0.0);
			result.bedUnappliedEnthalpyJPerM3.assign(cells, 0.0);
			result.nextCarryFuelMassKGPerM3 = state.carryFuelMassKGPerM3.size() == cells
				? state.carryFuelMassKGPerM3 : std::vector<double>(cells, 0.0);
			result.nextCarryH2OMassKGPerM3 = state.carryH2OMassKGPerM3.size() == cells
				? state.carryH2OMassKGPerM3 : std::vector<double>(cells, 0.0);
			result.nextCarryEnthalpyJPerM3 = state.carryEnthalpyJPerM3.size() == cells
				? state.carryEnthalpyJPerM3 : std::vector<double>(cells, 0.0);
			for( unsigned int a = 0u; a < 3u; ++a ) {
				result.nextCarryMomentumKGPerM2S[a] = state.carryMomentumKGPerM2S[a].size() == cells
					? state.carryMomentumKGPerM2S[a] : std::vector<double>(cells, 0.0);
			}
			fuelZ0DeltaKGPerM3.assign(cells, 0.0);

			std::array<std::vector<double>, 3> cellMomentumRate;
			for( unsigned int a = 0u; a < 3u; ++a ) cellMomentumRate[a].assign(cells, 0.0);

			const double tMin = std::max(minimumTemperatureK, fuel.TemperatureMinK());
			const double tMax = std::min(maximumTemperatureK, fuel.TemperatureMaxK());
			std::array<double, MethaneSpeciesCount> hMin, hMax;
			if( !fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(tMin, hMin.data(), hMin.size(), error) ||
				!fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(tMax, hMax.data(), hMax.size(), error) ) {
				return false;
			}

			for( std::size_t c = 0u; c < cells; ++c ) {
				const MethaneCellState& begin = beginningCore[c];
				MethaneSourcePacket& pkt = packets[c];
				const double qV0 = std::max(0.0, state.vaporKGPerM3[c]);
				const double qL0 = std::max(0.0, state.liquidKGPerM3[c]);

				// Post-chemistry core state (inside alpha_sub cone).
				MethaneCellState postChem = begin;
				for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
					postChem.constituent[s] = std::max(0.0, begin.constituent[s] + pkt.constituentDelta[s]);
				}
				postChem.sensibleEnergyJPerM3 = begin.sensibleEnergyJPerM3 + pkt.sensibleEnergyDeltaJPerM3;
				double tChem = begin.temperatureK;
				{
					double hLo = 0.0, hHi = 0.0;
					for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
						hLo += postChem.constituent[s] * hMin[s];
						hHi += postChem.constituent[s] * hMax[s];
					}
					if( postChem.sensibleEnergyJPerM3 <= hLo ) tChem = tMin;
					else if( postChem.sensibleEnergyJPerM3 >= hHi ) tChem = tMax;
					else if( !fuel.InvertMixtureTemperatureBySpeciesOrderK(
						postChem.constituent.data(), MethaneSpeciesCount,
						postChem.sensibleEnergyJPerM3, tChem, error) ) {
						tChem = std::clamp(begin.temperatureK, tMin, tMax);
					}
					tChem = std::clamp(tChem, tMin, tMax);
				}
				postChem.temperatureK = tChem;

				std::array<double, MethaneSpeciesCount> hChem;
				if( !fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(tChem, hChem.data(), hChem.size(), error) ) {
					return false;
				}

				// 1. Interphase + bed mass increments (with carry in staggered mode).
				const double reqFuelInterphase = (hasInterphase ? interphase->massRateFuelKGPerM3S[c] * dtS : 0.0)
					+ (staggeredPolicy ? result.nextCarryFuelMassKGPerM3[c] : 0.0);
				const double reqFuelBed = hasBedFuel ? (*bedFuelVaporRateKGPerM3S)[c] * dtS : 0.0;
				const double reqH2OInterphase = (hasInterphase ? interphase->massRateH2OKGPerM3S[c] * dtS : 0.0)
					+ (staggeredPolicy ? result.nextCarryH2OMassKGPerM3[c] : 0.0);
				const double reqH2OBed = hasBedWater ? (*bedWaterVaporRateKGPerM3S)[c] * dtS : 0.0;

				// Clamp negative fuel withdrawal against -alpha_sub * Q[CH4] + chem delta.
				const double minFuelDelta = -(kAlphaSub * std::max(0.0, begin.constituent[MethaneCH4]) +
					pkt.constituentDelta[MethaneCH4]);
				double effFuelInterphase = reqFuelInterphase;
				double clipFuel = 0.0;
				if( effFuelInterphase + reqFuelBed < minFuelDelta ) {
					effFuelInterphase = minFuelDelta - reqFuelBed;
					clipFuel = effFuelInterphase - reqFuelInterphase; // >= 0
				}
				const double totalFuelDelta = effFuelInterphase + reqFuelBed;

				// Clamp negative companion H2O withdrawal against -alpha_sub * q_H2O,v.
				const double minH2ODelta = -(kAlphaSub * qV0);
				double effH2OInterphase = reqH2OInterphase;
				double clipH2O = 0.0;
				if( effH2OInterphase + reqH2OBed < minH2ODelta ) {
					effH2OInterphase = minH2ODelta - reqH2OBed;
					clipH2O = effH2OInterphase - reqH2OInterphase; // >= 0
				}
				const double totalH2OInterphaseDelta = effH2OInterphase + reqH2OBed;
				if( clipFuel != 0.0 || clipH2O != 0.0 ) result.couplingClipped = true;

				// 2. Interphase + bed enthalpy (isothermal mass-carried + pure thermal excess).
				double reqEnthalpyInterphase = (hasInterphase ? interphase->enthalpyRateWPerM3[c] * dtS : 0.0)
					+ (staggeredPolicy ? result.nextCarryEnthalpyJPerM3[c] : 0.0);
				// Refund enthalpy carried by clipped vapor mass at T_chem.
				reqEnthalpyInterphase += clipFuel * hChem[MethaneCH4] + clipH2O * hChem[MethaneH2O];
				const double bedEnthalpyTotal =
					(hasBedHeat ? (*bedFloorHeatingWPerM3)[c] * dtS : 0.0) +
					(hasBedVapH ? (*bedVaporEnthalpyWPerM3)[c] * dtS : 0.0);

				// Separate isothermal mass-carried enthalpy from pure thermal excess, per
				// source class: Delta_interphase and the Phase 2 volumetric bed share the
				// single alpha_sub cone below, but a clip of the bed's share is banked in
				// the tentative bed (§4.4 item 2) while only an interphase clip is carried
				// and raises the coupling veto (§2.2.3 item 1).
				const double isoFuelEnthalpy = totalFuelDelta * hChem[MethaneCH4];
				const double interphaseThermalReq = reqEnthalpyInterphase -
					(effFuelInterphase * hChem[MethaneCH4] + effH2OInterphase * hChem[MethaneH2O]);
				const double bedThermalReq = bedEnthalpyTotal -
					(reqFuelBed * hChem[MethaneCH4] + reqH2OBed * hChem[MethaneH2O]);
				const double thermalExcessReq = interphaseThermalReq + bedThermalReq;

				// Scale pure thermal excess into core Q[8] by PreviewWetHeatCapacityRatio^-1
				// so V1 core EOS recovers the wet mixture's dT.
				const double qVAfterMass = std::max(0.0, qV0 + totalH2OInterphaseDelta);
				const double cpRatio = PreviewWetHeatCapacityRatio(postChem, fuel, qVAfterMass, qL0);
				const double coreThermalExcessReq = thermalExcessReq / cpRatio;

				// Check alpha_sub core enthalpy cone [H_lo(alpha*Q + dQ), H_hi(alpha*Q + dQ)].
				double coneBaseEnergy = kAlphaSub * begin.sensibleEnergyJPerM3 + pkt.sensibleEnergyDeltaJPerM3 + isoFuelEnthalpy;
				double coneHMin = 0.0, coneHMax = 0.0;
				for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
					const double rhoCone = kAlphaSub * begin.constituent[s] + pkt.constituentDelta[s] +
						(s == MethaneCH4 ? totalFuelDelta : 0.0);
					coneHMin += rhoCone * hMin[s];
					coneHMax += rhoCone * hMax[s];
				}
				// Leave a small safety margin below T_max so binary32 inversion stays strictly < T_max.
				const double safeUpperEnergy = coneHMin + 0.98 * std::max(0.0, coneHMax - coneHMin);
				double lambdaThermal = 1.0;
				if( coreThermalExcessReq < 0.0 ) {
					const double availCool = std::max(0.0, coneBaseEnergy - coneHMin);
					if( -coreThermalExcessReq > availCool ) {
						lambdaThermal = availCool / (-coreThermalExcessReq);
					}
				} else if( coreThermalExcessReq > 0.0 ) {
					const double availHeat = std::max(0.0, safeUpperEnergy - coneBaseEnergy);
					if( coreThermalExcessReq > availHeat ) {
						lambdaThermal = availHeat / coreThermalExcessReq;
					}
				}
				const double effCoreThermalExcess = lambdaThermal * coreThermalExcessReq;
				const double clipInterphaseThermal = (1.0 - lambdaThermal) * interphaseThermalReq;
				const double clipBedThermal = (1.0 - lambdaThermal) * bedThermalReq;
				// The interphase share is a veto only when it pushes the same way as the breach.
				if( lambdaThermal < 1.0 && interphaseThermalReq != 0.0 &&
					((interphaseThermalReq < 0.0) == (coreThermalExcessReq < 0.0)) ) {
					result.couplingClipped = true;
				}
				if( clipBedThermal != 0.0 ) result.bedUnappliedEnthalpyJPerM3[c] = CanonicalDouble(clipBedThermal);

				// Update staggered carries (or clear when drained below 1e-30).  The enthalpy
				// carry pairs with the mass carry (§2.2.3): the clipped vapor's enthalpy was
				// refunded above at h_s(T_chem), so the deferred withdrawal must take it back
				// when the carry is repaid; otherwise the repaid mass leaves with no enthalpy.
				if( staggeredPolicy ) {
					const double nextFuelCarry = -clipFuel;
					const double nextH2OCarry = -clipH2O;
					const double nextHCarry = clipInterphaseThermal -
						clipFuel * hChem[MethaneCH4] - clipH2O * hChem[MethaneH2O];
					result.nextCarryFuelMassKGPerM3[c] = (std::fabs(nextFuelCarry) <= kCarryFlushTol) ? 0.0 : nextFuelCarry;
					result.nextCarryH2OMassKGPerM3[c] = (std::fabs(nextH2OCarry) <= kCarryFlushTol) ? 0.0 : nextH2OCarry;
					result.nextCarryEnthalpyJPerM3[c] = (std::fabs(nextHCarry) <= kCarryFlushTol) ? 0.0 : nextHCarry;
				}

				// Galilean-invariant momentum rate + clip refunds.  Interphase H2O vapor joins
				// the external companion, not the V1 core's rho_g, so it enters the core at
				// the local gas velocity: subtract m_dot_H2O * u_g from the parcel impulse
				// (uniform flow with u_p = u_g then receives exactly zero).  Only fuel mass
				// enters the core continuity, so only clipped fuel is refunded and carried.
				for( unsigned int a = 0u; a < 3u; ++a ) {
					const double reqMom = (hasInterphase ? (interphase->momentumRateKGPerM2S2[a][c] -
							interphase->massRateH2OKGPerM3S[c] * cellVelocityMPerS[c][a]) : 0.0) +
						(staggeredPolicy ? result.nextCarryMomentumKGPerM2S[a][c] / dtS : 0.0);
					const double refund = (clipFuel / dtS) * cellVelocityMPerS[c][a];
					cellMomentumRate[a][c] = CanonicalDouble(reqMom + refund);
					if( staggeredPolicy ) {
						const double nextMomCarry = -clipFuel * cellVelocityMPerS[c][a];
						result.nextCarryMomentumKGPerM2S[a][c] =
							(std::fabs(nextMomCarry) <= kCarryFlushTol) ? 0.0 : nextMomCarry;
					}
				}

				// Apply fuel + interphase/bed enthalpy to core packet.
				double coreEnergyAdd = isoFuelEnthalpy + effCoreThermalExcess;
				if( totalFuelDelta != 0.0 ) {
					pkt.constituentDelta[MethaneCH4] = CanonicalDouble(pkt.constituentDelta[MethaneCH4] + totalFuelDelta);
					fuelZ0DeltaKGPerM3[c] = CanonicalDouble(totalFuelDelta);
				}

				// 3. Implicit wet-bulb saturation second (within remaining headroom cone).
				MethaneCellState postInterphase = postChem;
				postInterphase.constituent[MethaneCH4] = std::max(0.0, postChem.constituent[MethaneCH4] + totalFuelDelta);
				postInterphase.sensibleEnergyJPerM3 = postChem.sensibleEnergyJPerM3 + coreEnergyAdd;
				double tPostInter = tChem;
				{
					double hLo = 0.0, hHi = 0.0;
					for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
						hLo += postInterphase.constituent[s] * hMin[s];
						hHi += postInterphase.constituent[s] * hMax[s];
					}
					if( postInterphase.sensibleEnergyJPerM3 <= hLo ) tPostInter = tMin;
					else if( postInterphase.sensibleEnergyJPerM3 >= hHi ) tPostInter = tMax;
					else if( !fuel.InvertMixtureTemperatureBySpeciesOrderK(
						postInterphase.constituent.data(), MethaneSpeciesCount,
						postInterphase.sensibleEnergyJPerM3, tPostInter, error) ) {
						tPostInter = tChem;
					}
					tPostInter = std::clamp(tPostInter, tMin, tMax);
				}
				postInterphase.temperatureK = tPostInter;

				WetSaturationCellResult sat;
				if( !SolveWetCompanionSaturationCell(
					postInterphase, fuel, qVAfterMass, qL0, tMin, tMax,
					kAlphaSub, dtS, cellWidthM, sat, error) ) {
					return false;
				}
				// Scale latent heat release into core Q[8] by PreviewWetHeatCapacityRatio^-1,
				// clamped to the remaining post-interphase cone headroom.
				const double cpRatioSat = PreviewWetHeatCapacityRatio(postInterphase, fuel, qVAfterMass, qL0);
				double coreLatentAdd = sat.latentEnthalpyDeltaJPerM3 / cpRatioSat;
				{
					const double afterInterEnergy = coneBaseEnergy + effCoreThermalExcess;
					if( coreLatentAdd < 0.0 ) {
						const double remCool = std::max(0.0, afterInterEnergy - coneHMin);
						if( -coreLatentAdd > remCool ) {
							const double s = remCool / (-coreLatentAdd);
							sat.deltaRhoCondKGPerM3 *= s;
							sat.latentEnthalpyDeltaJPerM3 *= s;
							sat.scaledDivergenceDelta *= s;
							coreLatentAdd = -remCool;
						}
					} else if( coreLatentAdd > 0.0 ) {
						const double remHeat = std::max(0.0, safeUpperEnergy - afterInterEnergy);
						if( coreLatentAdd > remHeat ) {
							const double s = remHeat / coreLatentAdd;
							sat.deltaRhoCondKGPerM3 *= s;
							sat.latentEnthalpyDeltaJPerM3 *= s;
							sat.scaledDivergenceDelta *= s;
							coreLatentAdd = remHeat;
						}
					}
				}
				coreEnergyAdd += coreLatentAdd;

				if( totalFuelDelta != 0.0 || coreEnergyAdd != 0.0 ) {
					pkt.sensibleEnergyDeltaJPerM3 = CanonicalDouble(pkt.sensibleEnergyDeltaJPerM3 + coreEnergyAdd);
					RepresentMethaneSourcePacketBinary32(pkt);
					if( !CertifiedBinary32SourcePacket(pkt, fuel) ) {
						return Fail(error, "wet companion augmented source packet failed Binary32 certificate");
					}
				}

				const double netCompanionVaporDelta = totalH2OInterphaseDelta - sat.deltaRhoCondKGPerM3;
				result.deltaVaporKGPerM3[c] = CanonicalDouble(netCompanionVaporDelta);
				result.deltaLiquidKGPerM3[c] = CanonicalDouble(sat.deltaRhoCondKGPerM3);

				// 4. Companion molar expansion in S_div:
				// Core DivergenceFromDiscreteIncrement already includes core Q[8] thermal
				// expansion and core fuel molar expansion; add external companion vapor
				// molar expansion (delta q_H2O,v / rho_g,tot) * (W_bar,tot / W_H2O).
				// Known limit (owner): the V1 core refers its divergence to its own p0
				// manifold, (V_core - 1) / dt, so on later steps it undoes most of this
				// expansion; referring the companion's whole volume instead collapses the
				// V1 step (see the 2026-12-13 report), which needs V1 envelope changes.
				if( netCompanionVaporDelta != 0.0 ) {
					double nCore = 0.0, rhoCoreGas = 0.0;
					for( std::size_t s = 0u; s < MethaneCarbon; ++s ) {
						const double rhoS = std::max(0.0, begin.constituent[s]);
						rhoCoreGas += rhoS;
						nCore += rhoS / molarMass[s];
					}
					const double rhoGTot = rhoCoreGas + qV0;
					const double nTot = nCore + qV0 / wH2O;
					if( rhoGTot > 0.0 && nTot > 0.0 ) {
						const double wBarTot = rhoGTot / nTot;
						result.companionScaledDivDelta[c] = CanonicalDouble(
							(netCompanionVaporDelta / rhoGTot) * (wBarTot / wH2O));
					}
				}
			}

			RestrictCellMomentumRateToMACFaces(
				dims, boundary, sideWallMinZ, cellMomentumRate, result.externalMomentumRateKGPerM2S2);
			return true;
		}

		bool CommitAndAdvanceWetCompanionFCT(
			FireWetCompanionState& state,
			const WetCompanionSubstepResult& acceptedSubstep,
			const FireWetCompanionTransportInput& transport,
			std::string* error)
		{
			if( !state.Active() ) return true;
			const std::size_t nx = transport.dimensions[0];
			const std::size_t ny = transport.dimensions[1];
			const std::size_t nz = transport.dimensions[2];
			const std::size_t cells = nx * ny * nz;
			if( cells == 0u || state.dimensions != transport.dimensions ||
				acceptedSubstep.deltaVaporKGPerM3.size() != cells ||
				acceptedSubstep.deltaLiquidKGPerM3.size() != cells ||
				!transport.faceMassFluxKGPerM2S[0] || !transport.faceMassFluxKGPerM2S[1] ||
				!transport.faceMassFluxKGPerM2S[2] || !transport.diffusivityM2PerS ||
				!transport.carrierGasDensityKGPerM3 ||
				transport.faceMassFluxKGPerM2S[0]->size() != (nx + 1u) * ny * nz ||
				transport.faceMassFluxKGPerM2S[1]->size() != nx * (ny + 1u) * nz ||
				transport.faceMassFluxKGPerM2S[2]->size() != nx * ny * (nz + 1u) ||
				transport.diffusivityM2PerS->size() != cells ||
				transport.carrierGasDensityKGPerM3->size() != cells ||
				!(transport.cellWidthM > 0.0) || !(transport.dtS >= 0.0) ) {
				return Fail(error, "wet companion FCT transport input is malformed");
			}

			const double cellVol = transport.cellWidthM * transport.cellWidthM * transport.cellWidthM;
			// 1. Commit accepted substep interphase/bed/saturation deltas and carries.
			for( std::size_t c = 0u; c < cells; ++c ) {
				const double dv = acceptedSubstep.deltaVaporKGPerM3[c];
				const double dl = acceptedSubstep.deltaLiquidKGPerM3[c];
				const double v = state.vaporKGPerM3[c] + dv;
				const double l = state.liquidKGPerM3[c] + dl;
				if( v < 0.0 ) state.cumulativePositivityClipKG += -v * cellVol;
				if( l < 0.0 ) state.cumulativePositivityClipKG += -l * cellVol;
				state.vaporKGPerM3[c] = CanonicalDouble(std::max(0.0, v));
				state.liquidKGPerM3[c] = CanonicalDouble(std::max(0.0, l));
				state.cumulativeInjectedVaporKG += (dv + dl) * cellVol;
				state.cumulativeNetCondensedKG += dl * cellVol;
			}
			state.carryFuelMassKGPerM3 = acceptedSubstep.nextCarryFuelMassKGPerM3;
			state.carryH2OMassKGPerM3 = acceptedSubstep.nextCarryH2OMassKGPerM3;
			state.carryEnthalpyJPerM3 = acceptedSubstep.nextCarryEnthalpyJPerM3;
			state.carryMomentumKGPerM2S = acceptedSubstep.nextCarryMomentumKGPerM2S;

			if( transport.dtS == 0.0 ) return true;

			const double dx = transport.cellWidthM;
			const double invDx = 1.0 / dx;
			const std::vector<double>& fx = *transport.faceMassFluxKGPerM2S[0];
			const std::vector<double>& fy = *transport.faceMassFluxKGPerM2S[1];
			const std::vector<double>& fz = *transport.faceMassFluxKGPerM2S[2];
			const std::vector<double>& diff = *transport.diffusivityM2PerS;
			const std::vector<double>& rho0 = *transport.carrierGasDensityKGPerM3;
			auto netOut = [&](const std::size_t x, const std::size_t y, const std::size_t z) {
				return (fx[FaceIndexX(x + 1u, y, z, nx, ny)] - fx[FaceIndexX(x, y, z, nx, ny)]) +
					(fy[FaceIndexY(x, y + 1u, z, nx, ny)] - fy[FaceIndexY(x, y, z, nx, ny)]) +
					(fz[FaceIndexZ(x, y, z + 1u, nx, ny)] - fz[FaceIndexZ(x, y, z, nx, ny)]);
			};

			// 2. The carrier density follows the core's own flux-form continuity,
			//    rho^{k+1} = rho^k - (subDt/dx) div F, linear in the substep index (F is
			//    the step's accepted flux), so its extremes over the step are its ends.
			std::vector<double> rhoEnd(cells, 0.0), rhoMin(cells, 0.0), rhoMax(cells, 0.0);
			for( std::size_t f = 0u; f < fx.size(); ++f ) if( !std::isfinite(fx[f]) )
				return Fail(error, "wet companion carrier mass flux is nonfinite");
			for( std::size_t f = 0u; f < fy.size(); ++f ) if( !std::isfinite(fy[f]) )
				return Fail(error, "wet companion carrier mass flux is nonfinite");
			for( std::size_t f = 0u; f < fz.size(); ++f ) if( !std::isfinite(fz[f]) )
				return Fail(error, "wet companion carrier mass flux is nonfinite");
			for( std::size_t z = 0u; z < nz; ++z )
				for( std::size_t y = 0u; y < ny; ++y )
					for( std::size_t x = 0u; x < nx; ++x ) {
						const std::size_t ci = CellIndex(x, y, z, nx, ny);
						rhoEnd[ci] = rho0[ci] - transport.dtS * invDx * netOut(x, y, z);
						if( !(rho0[ci] > 0.0) || !(rhoEnd[ci] > 0.0) || !std::isfinite(rhoEnd[ci]) ||
							!std::isfinite(diff[ci]) || diff[ci] < 0.0 ) {
							return Fail(error, "wet companion carrier density leaves (0, inf) over the step");
						}
						rhoMin[ci] = std::min(rho0[ci], rhoEnd[ci]);
						rhoMax[ci] = std::max(rho0[ci], rhoEnd[ci]);
					}

			// 3. Positivity CFL (<= 0.40) for the low-order predictor of Y = q / rho:
			//    q_i' >= q_i (1 - dt [sum_out F_f / rho_i + sum_f D_f rho_f / (rho_i dx)] / dx).
			//    The diffusion term carries the rho_face / rho_cell weighting: a hot (light)
			//    cell beside cold (dense) cells diffuses out rho_f/rho_i times faster.
			double maxRate = 0.0;
			for( std::size_t z = 0u; z < nz; ++z ) {
				for( std::size_t y = 0u; y < ny; ++y ) {
					for( std::size_t x = 0u; x < nx; ++x ) {
						const std::size_t ci = CellIndex(x, y, z, nx, ny);
						const double out =
							std::max(0.0, -fx[FaceIndexX(x, y, z, nx, ny)]) +
							std::max(0.0, fx[FaceIndexX(x + 1u, y, z, nx, ny)]) +
							std::max(0.0, -fy[FaceIndexY(x, y, z, nx, ny)]) +
							std::max(0.0, fy[FaceIndexY(x, y + 1u, z, nx, ny)]) +
							std::max(0.0, -fz[FaceIndexZ(x, y, z, nx, ny)]) +
							std::max(0.0, fz[FaceIndexZ(x, y, z + 1u, nx, ny)]);
						double diffOut = 0.0;
						auto face = [&](const std::size_t nb) {
							diffOut += 0.5 * (diff[ci] + diff[nb]) * 0.5 * (rhoMax[ci] + rhoMax[nb]);
						};
						if( x > 0u ) face(CellIndex(x - 1u, y, z, nx, ny));
						if( x + 1u < nx ) face(CellIndex(x + 1u, y, z, nx, ny));
						if( y > 0u ) face(CellIndex(x, y - 1u, z, nx, ny));
						if( y + 1u < ny ) face(CellIndex(x, y + 1u, z, nx, ny));
						if( z > 0u ) face(CellIndex(x, y, z - 1u, nx, ny));
						if( z + 1u < nz ) face(CellIndex(x, y, z + 1u, nx, ny));
						const double rate = (out + diffOut * invDx) * invDx / rhoMin[ci];
						maxRate = std::max(maxRate, rate);
					}
				}
			}
			const double totalCFL = maxRate * transport.dtS;
			if( !std::isfinite(totalCFL) ) return Fail(error, "wet companion transport CFL is nonfinite");
			if( totalCFL > 0.40 * 65536.0 ) return Fail(error, "wet companion transport needs more than 65536 subcycles");
			const unsigned int substeps = (totalCFL > 0.40)
				? static_cast<unsigned int>(std::ceil(totalCFL / 0.40)) : 1u;
			const double subDt = transport.dtS / static_cast<double>(substeps);

			std::vector<double> lowPhi(cells, 0.0);
			std::vector<double> lowX((nx + 1u) * ny * nz, 0.0), antiX((nx + 1u) * ny * nz, 0.0);
			std::vector<double> lowY(nx * (ny + 1u) * nz, 0.0), antiY(nx * (ny + 1u) * nz, 0.0);
			std::vector<double> lowZ(nx * ny * (nz + 1u), 0.0), antiZ(nx * ny * (nz + 1u), 0.0);
			std::vector<double> pPlus(cells, 0.0), pMinus(cells, 0.0), rPlus(cells, 0.0), rMinus(cells, 0.0);
			std::vector<double> rho = rho0;

			for( unsigned int s = 0u; s < substeps; ++s ) {
				AdvanceScalarZalesakFCTSubstep(
					transport.dimensions, dx, subDt, transport.boundary, transport.sideWallMinZ,
					transport.faceMassFluxKGPerM2S, rho, diff,
					state.vaporKGPerM3, lowPhi, lowX, lowY, lowZ, antiX, antiY, antiZ,
					pPlus, pMinus, rPlus, rMinus, state.cumulativeOutflowVaporKG,
					state.cumulativePositivityClipKG);
				AdvanceScalarZalesakFCTSubstep(
					transport.dimensions, dx, subDt, transport.boundary, transport.sideWallMinZ,
					transport.faceMassFluxKGPerM2S, rho, diff,
					state.liquidKGPerM3, lowPhi, lowX, lowY, lowZ, antiX, antiY, antiZ,
					pPlus, pMinus, rPlus, rMinus, state.cumulativeOutflowLiquidKG,
					state.cumulativePositivityClipKG);
				for( std::size_t z = 0u; z < nz; ++z )
					for( std::size_t y = 0u; y < ny; ++y )
						for( std::size_t x = 0u; x < nx; ++x ) {
							const std::size_t ci = CellIndex(x, y, z, nx, ny);
							rho[ci] = (s + 1u == substeps) ? rhoEnd[ci] : (rho[ci] - subDt * invDx * netOut(x, y, z));
						}
			}
			return true;
		}

		bool EncodeWetCompanionState(
			const FireWetCompanionState& state,
			RISECBOR64::Value& out,
			std::string* error)
		{
			using V = RISECBOR64::Value;
			if( !state.Active() ) {
				out = V::MapValue({{"enabled", V::Bool(false)}});
				return true;
			}
			const std::size_t cells = state.CellCount();
			auto validCarry = [&](const std::vector<double>& v) { return v.empty() || v.size() == cells; };
			if( cells == 0u || state.vaporKGPerM3.size() != cells || state.liquidKGPerM3.size() != cells ||
				!validCarry(state.carryFuelMassKGPerM3) || !validCarry(state.carryH2OMassKGPerM3) ||
				!validCarry(state.carryEnthalpyJPerM3) ||
				!validCarry(state.carryMomentumKGPerM2S[0]) ||
				!validCarry(state.carryMomentumKGPerM2S[1]) ||
				!validCarry(state.carryMomentumKGPerM2S[2]) ) {
				return Fail(error, "wet companion state vectors do not match grid cell count");
			}
			out = V::MapValue({
				{"carry_enthalpy", V::BytesValue(PackDoubleVector(state.carryEnthalpyJPerM3))},
				{"carry_fuel", V::BytesValue(PackDoubleVector(state.carryFuelMassKGPerM3))},
				{"carry_h2o", V::BytesValue(PackDoubleVector(state.carryH2OMassKGPerM3))},
				{"carry_mom_x", V::BytesValue(PackDoubleVector(state.carryMomentumKGPerM2S[0]))},
				{"carry_mom_y", V::BytesValue(PackDoubleVector(state.carryMomentumKGPerM2S[1]))},
				{"carry_mom_z", V::BytesValue(PackDoubleVector(state.carryMomentumKGPerM2S[2]))},
				{"cell_width_m", V::Float(state.cellWidthM)},
				{"cum_injected_kg", V::Float(state.cumulativeInjectedVaporKG)},
				{"cum_clip_kg", V::Float(state.cumulativePositivityClipKG)},
				{"cum_net_cond_kg", V::Float(state.cumulativeNetCondensedKG)},
				{"cum_out_liq_kg", V::Float(state.cumulativeOutflowLiquidKG)},
				{"cum_out_vap_kg", V::Float(state.cumulativeOutflowVaporKG)},
				{"dimensions", V::ArrayValue({
					V::Unsigned(state.dimensions[0]),
					V::Unsigned(state.dimensions[1]),
					V::Unsigned(state.dimensions[2])})},
				{"enabled", V::Bool(true)},
				{"liquid", V::BytesValue(PackDoubleVector(state.liquidKGPerM3))},
				{"vapor", V::BytesValue(PackDoubleVector(state.vaporKGPerM3))}
			});
			return true;
		}

		bool DecodeWetCompanionState(
			const RISECBOR64::Value& value,
			FireWetCompanionState& state,
			std::string* error)
		{
			using V = RISECBOR64::Value;
			state.Clear();
			if( value.GetType() != V::Map ) {
				return Fail(error, "wet companion checkpoint is not a map");
			}
			const V* en = value.Find("enabled");
			if( !en || en->GetType() != V::Boolean ) {
				return Fail(error, "wet companion checkpoint lacks enabled flag");
			}
			if( !en->GetBoolean() ) return true;

			const V* dims = value.Find("dimensions");
			if( !dims || dims->GetType() != V::Array || dims->GetArray().size() != 3u ) {
				return Fail(error, "wet companion checkpoint dimensions are invalid");
			}
			std::array<std::size_t, 3> d = {{0u, 0u, 0u}};
			for( unsigned int a = 0u; a < 3u; ++a ) {
				if( dims->GetArray()[a].GetType() != V::UnsignedInteger ) {
					return Fail(error, "wet companion checkpoint dimension is not unsigned");
				}
				d[a] = static_cast<std::size_t>(dims->GetArray()[a].GetIntegerArgument());
			}
			if( d[0] == 0u || d[1] == 0u || d[2] == 0u ||
				d[0] > (std::size_t(1u) << 16u) || d[1] > (std::size_t(1u) << 16u) || d[2] > (std::size_t(1u) << 16u) ) {
				return Fail(error, "wet companion checkpoint dimensions are invalid");
			}
			const std::size_t cells = d[0] * d[1] * d[2];
			auto readDouble = [&](const char* key, double& dest) -> bool {
				const V* v = value.Find(key);
				if( !v || v->GetType() != V::Float64 || !std::isfinite(v->GetFloat()) ) return false;
				dest = v->GetFloat();
				return true;
			};
			auto readVec = [&](const char* key, std::vector<double>& dest, bool allowEmpty) -> bool {
				const V* v = value.Find(key);
				if( !v || v->GetType() != V::ByteString ) return false;
				if( !UnpackDoubleVector(v->GetBytes(), dest) ) return false;
				return dest.size() == cells || (allowEmpty && dest.empty());
			};
			double dx = 0.0;
			if( !readDouble("cell_width_m", dx) || !(dx > 0.0) ) {
				return Fail(error, "wet companion checkpoint cell width is invalid");
			}
			state.Reset(d, dx);
			if( !readVec("vapor", state.vaporKGPerM3, false) ||
				!readVec("liquid", state.liquidKGPerM3, false) ||
				!readVec("carry_fuel", state.carryFuelMassKGPerM3, true) ||
				!readVec("carry_h2o", state.carryH2OMassKGPerM3, true) ||
				!readVec("carry_enthalpy", state.carryEnthalpyJPerM3, true) ||
				!readVec("carry_mom_x", state.carryMomentumKGPerM2S[0], true) ||
				!readVec("carry_mom_y", state.carryMomentumKGPerM2S[1], true) ||
				!readVec("carry_mom_z", state.carryMomentumKGPerM2S[2], true) ||
				!readDouble("cum_injected_kg", state.cumulativeInjectedVaporKG) ||
				!readDouble("cum_out_vap_kg", state.cumulativeOutflowVaporKG) ||
				!readDouble("cum_out_liq_kg", state.cumulativeOutflowLiquidKG) ||
				!readDouble("cum_net_cond_kg", state.cumulativeNetCondensedKG) ||
				!readDouble("cum_clip_kg", state.cumulativePositivityClipKG) ) {
				state.Clear();
				return Fail(error, "wet companion checkpoint payload is malformed");
			}
			// The transported fields are nonnegative by construction (positivity clips
			// are ledgered); a negative density is a corrupt or foreign checkpoint.
			for( std::size_t c = 0u; c < cells; ++c ) {
				if( state.vaporKGPerM3[c] < 0.0 || state.liquidKGPerM3[c] < 0.0 ) {
					state.Clear();
					return Fail(error, "wet companion checkpoint holds a negative vapor or liquid density");
				}
			}
			return true;
		}

		// ------------------------------------------------------------------
		// Phase 2 2D Char-Bed Column State, Substep Evaluator & Codec
		// ------------------------------------------------------------------

		void FireCharBedState::Reset(
			const std::size_t inNx,
			const std::size_t inNy,
			const double dxM,
			const FireCharBedConfig& cfg)
		{
			nx = inNx;
			ny = inNy;
			cellWidthM = dxM;
			emissivity = cfg.emissivity;
			convectionWPerM2K = cfg.convectionWPerM2K;
			enabled = cfg.enabled && inNx > 0u && inNy > 0u && dxM > 0.0;
			cells.clear();
			if( !enabled ) return;
			Simulation::CharBed::CellState initCell;
			initCell.charMassKGPerM2 = cfg.initialCharKGPerM2;
			initCell.waterMassKGPerM2 = cfg.initialWaterKGPerM2;
			initCell.fuelMassKGPerM2 = cfg.initialFuelKGPerM2;
			initCell.temperatureK = cfg.initialTemperatureK;
			initCell.pendingCoolingJPerM2 = 0.0;
			if( !(cfg.radiusM > 0.0) ) {
				cells.assign(inNx * inNy, initCell);
				return;
			}
			Simulation::CharBed::CellState coldCell;
			coldCell.charMassKGPerM2 = 0.01; // minimum inert ground mass required by V2 bed validator
			coldCell.waterMassKGPerM2 = 0.0;
			coldCell.fuelMassKGPerM2 = 0.0;
			coldCell.temperatureK = std::max(250.0, cfg.ambientTemperatureK);
			coldCell.pendingCoolingJPerM2 = 0.0;
			cells.resize(inNx * inNy);
			const double cx0 = 0.5 * static_cast<double>(inNx) * dxM;
			const double cy0 = 0.5 * static_cast<double>(inNy) * dxM;
			for( std::size_t y = 0u; y < inNy; ++y ) {
				const double dy = (static_cast<double>(y) + 0.5) * dxM - cy0;
				for( std::size_t x = 0u; x < inNx; ++x ) {
					const double dx = (static_cast<double>(x) + 0.5) * dxM - cx0;
					cells[y * inNx + x] = (std::hypot(dx, dy) <= cfg.radiusM) ? initCell : coldCell;
				}
			}
		}

		void FireCharBedState::Clear()
		{
			nx = 0u;
			ny = 0u;
			cellWidthM = 0.0;
			emissivity = 0.92;
			convectionWPerM2K = 15.0;
			enabled = false;
			cells.clear();
		}

		double FireCharBedState::TotalCharMassKG() const
		{
			if( !Active() ) return 0.0;
			const double area = cellWidthM * cellWidthM;
			double s = 0.0;
			for( const auto& c : cells ) s += std::max(0.0, c.charMassKGPerM2);
			return s * area;
		}

		double FireCharBedState::TotalWaterMassKG() const
		{
			if( !Active() ) return 0.0;
			const double area = cellWidthM * cellWidthM;
			double s = 0.0;
			for( const auto& c : cells ) s += std::max(0.0, c.waterMassKGPerM2);
			return s * area;
		}

		double FireCharBedState::TotalFuelMassKG() const
		{
			if( !Active() ) return 0.0;
			const double area = cellWidthM * cellWidthM;
			double s = 0.0;
			for( const auto& c : cells ) s += std::max(0.0, c.fuelMassKGPerM2);
			return s * area;
		}

		bool EvaluateCharBedSubstep(
			const std::array<std::size_t, 3>& dims,
			const double cellWidthM,
			const double topBoundaryTemperatureK,
			const double minimumTemperatureK,
			const double maximumTemperatureK,
			const double dtS,
			const std::vector<MethaneCellState>& beginningCore,
			const FireSimulationMethaneRecord& fuel,
			const FireWetCompanionState* wetCompanion,
			const FireWetInterphaseInput* interphase,
			const FireBedDepositionInput* bedDeposition,
			const FireCharBedState& bedState,
			FireCharBedSubstepResult& result,
			std::string* error)
		{
			const std::size_t nx = dims[0], ny = dims[1], nz = dims[2];
			const std::size_t faces = nx * ny;
			const std::size_t cellCount = faces * nz;
			if( !bedState.Active() || bedState.nx != nx || bedState.ny != ny ||
				!(cellWidthM > 0.0) || !(dtS > 0.0) || beginningCore.size() != cellCount ) {
				return Fail(error, "char-bed substep input dimensions or state are invalid");
			}

			const Simulation::CharBed::Materials& materials = BedMaterials();

			const FireSimulationGasOpacityRecord& opacity = FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
			const FireThermochemistrySpecies* co2Species = fuel.FindSpecies("CO2");
			const FireThermochemistrySpecies* h2oSpecies = fuel.FindSpecies("H2O");
			if( !co2Species || !h2oSpecies ) {
				return Fail(error, "char-bed optical sweep lacks CO2 or H2O thermochemistry");
			}
			constexpr double kAvogadro = 6.02214076e23;
			constexpr double kSigmaSB = 5.670374419e-8;
			const double co2ToMolecules = 1000.0 * kAvogadro / co2Species->molecularWeightKGPerKMol;
			const double h2oToMolecules = 1000.0 * kAvogadro / h2oSpecies->molecularWeightKGPerKMol;

			const bool hasWet = wetCompanion && wetCompanion->Active() &&
				wetCompanion->vaporKGPerM3.size() == cellCount;
			const bool hasSprayKappa = interphase && interphase->sprayKappaAbsPerM.size() == cellCount;

			Simulation::CharBed::ColumnGrid column;
			column.nx = nx;
			column.ny = ny;
			column.nz = nz;
			column.cellHeightM = cellWidthM;
			column.topTemperatureK = std::clamp(topBoundaryTemperatureK, 0.0, 5000.0);
			column.cells.resize(cellCount);

			std::string opErr;
			for( std::size_t c = 0u; c < cellCount; ++c ) {
				const MethaneCellState& st = beginningCore[c];
				const double T = std::clamp(st.temperatureK, 0.0, 5000.0);
				const double tOpac = std::clamp(T, opacity.TemperatureMinK(), opacity.TemperatureMaxK());
				auto& oc = column.cells[c];
				oc.temperatureK = T;

				const double rhoCO2 = std::max(0.0, st.constituent[MethaneCO2]);
				const double rhoH2OCore = std::max(0.0, st.constituent[MethaneH2O]);
				const double rhoH2OComp = hasWet ? std::max(0.0, wetCompanion->vaporKGPerM3[c]) : 0.0;

				if( rhoCO2 > 0.0 ) {
					double xs = 0.0, d1 = 0.0, d2 = 0.0;
					if( !opacity.PlanckMeanCrossSectionM2PerMolecule("CO2", tOpac, tOpac, xs, d1, d2, &opErr) ) {
						return Fail(error, "char-bed CO2 opacity failed: " + opErr);
					}
					oc.co2AbsorptionPerM = std::max(0.0, rhoCO2 * co2ToMolecules * xs);
				}
				if( rhoH2OCore > 0.0 || rhoH2OComp > 0.0 ) {
					double xs = 0.0, d1 = 0.0, d2 = 0.0;
					if( !opacity.PlanckMeanCrossSectionM2PerMolecule("H2O", tOpac, tOpac, xs, d1, d2, &opErr) ) {
						return Fail(error, "char-bed H2O opacity failed: " + opErr);
					}
					oc.coreWaterAbsorptionPerM = std::max(0.0, rhoH2OCore * h2oToMolecules * xs);
					oc.companionWaterAbsorptionPerM = std::max(0.0, rhoH2OComp * h2oToMolecules * xs);
				}
				const double rhoSoot = std::max(0.0, st.constituent[MethaneCarbon]);
				if( rhoSoot > 0.0 ) {
					const double coeff = MethaneSootExchangeCoefficientWPerM3K5(st);
					oc.sootAbsorptionPerM = std::max(0.0, (coeff / (4.0 * kSigmaSB)) * T);
				}
				if( hasSprayKappa ) {
					oc.sprayAbsorptionPerM = std::max(0.0, interphase->sprayKappaAbsPerM[c]);
				}
			}

			std::string bedErr;
			if( !Simulation::CharBed::SweepFloorIrradiance(column, result.floorIrradianceWPerM2, bedErr) ) {
				return Fail(error, "char-bed irradiance sweep failed: " + bedErr);
			}

			const double tMin = std::max(minimumTemperatureK, fuel.TemperatureMinK());
			const double tMax = std::min(maximumTemperatureK, fuel.TemperatureMaxK());
			std::array<double, MethaneSpeciesCount> hMin{};
			if( !fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(tMin, hMin.data(), hMin.size(), error) ) {
				return false;
			}

			Simulation::CharBed::Options bedOptions;
			bedOptions.emissivity = bedState.emissivity;
			bedOptions.minimumTemperatureK = tMin;
			bedOptions.maximumTemperatureK = tMax;
			bedOptions.solveSaturation = true;

			result.nextState = bedState;
			result.bedWaterVaporRateKGPerM3S.assign(cellCount, 0.0);
			result.bedFuelVaporRateKGPerM3S.assign(cellCount, 0.0);
			result.bedFloorHeatingWPerM3.assign(cellCount, 0.0);
			result.bedVaporEnthalpyWPerM3.assign(cellCount, 0.0);

			const bool hasDep = bedDeposition && bedDeposition->HasData(faces);
			for( std::size_t face = 0u; face < faces; ++face ) {
				const MethaneCellState& gasCell = beginningCore[face]; // z = 0 layer
				const double tGas = std::max(tMin, gasCell.temperatureK);
				double hFloorCore = 0.0;
				for( std::size_t s = 0u; s < MethaneSpeciesCount; ++s ) {
					hFloorCore += std::max(0.0, gasCell.constituent[s]) * hMin[s];
				}
				const double headroomJPerM3 = (tGas <= tMin)
					? 0.0
					: kAlphaSub * std::max(0.0, gasCell.sensibleEnergyJPerM3 - hFloorCore);

				Simulation::CharBed::CellForcing forcing;
				forcing.incidentRadiationWPerM2 = result.floorIrradianceWPerM2[face];
				forcing.gasTemperatureK = tGas;
				forcing.convectionWPerM2K = bedState.convectionWPerM2K;
				if( hasDep ) {
					forcing.waterDepositionKGPerM2S = std::max(0.0, bedDeposition->waterMassRateKGPerM2S[face]);
					forcing.fuelDepositionKGPerM2S = std::max(0.0, bedDeposition->fuelMassRateKGPerM2S[face]);
					forcing.depositionEnthalpyWPerM2 = bedDeposition->enthalpyRateWPerM2[face];
				}
				forcing.cellHeightM = cellWidthM;
				forcing.gasHeadroomAboveFloorJPerM3 = headroomJPerM3;

				Simulation::CharBed::StepResult stepRes;
				if( !Simulation::CharBed::AdvanceCell(
					materials, bedState.cells[face], forcing, bedOptions, dtS, stepRes, bedErr) ) {
					return Fail(error, "char-bed cell advance failed: " + bedErr);
				}
				result.nextState.cells[face] = stepRes.state;
				result.bedWaterVaporRateKGPerM3S[face] = stepRes.waterVaporSourceKGPerM3S;
				result.bedFuelVaporRateKGPerM3S[face] = stepRes.fuelVaporSourceKGPerM3S;
				result.bedFloorHeatingWPerM3[face] = stepRes.floorHeatingWPerM3;
				result.bedVaporEnthalpyWPerM3[face] =
					stepRes.waterVaporEnthalpyWPerM3 + stepRes.fuelVaporEnthalpyWPerM3;
			}
			return true;
		}

		bool BankUnappliedBedEnthalpy(
			Simulation::CharBed::CellState& cell,
			const double unappliedJPerM2,
			const double minimumTemperatureK,
			std::string* error)
		{
			if( unappliedJPerM2 == 0.0 ) return true;
			if( !std::isfinite(unappliedJPerM2) ) return Fail(error, "unapplied bed enthalpy is nonfinite");
			const Simulation::CharBed::Materials& m = BedMaterials();
			const double target = Simulation::CharBed::Enthalpy(m, cell) + unappliedJPerM2;
			// Retained liquid pins the upper bound at its boiling point.
			double hiT = 5000.0;
			if( cell.waterMassKGPerM2 > 0.0 ) hiT = std::min(hiT, m.water.boilingTemperature);
			if( cell.fuelMassKGPerM2 > 0.0 ) hiT = std::min(hiT, m.fuel.boilingTemperature);
			double loT = std::min(minimumTemperatureK, cell.temperatureK);
			hiT = std::max(hiT, cell.temperatureK);
			Simulation::CharBed::CellState probe = cell;
			auto h = [&](const double t) { probe.temperatureK = t; return Simulation::CharBed::Enthalpy(m, probe); };
			if( target < h(loT) || target > h(hiT) ) {
				return Fail(error, "unapplied bed enthalpy has no admissible bed temperature at fixed inventory");
			}
			for( unsigned int it = 0u; it < 200u; ++it ) {
				const double mid = 0.5 * (loT + hiT);
				if( mid == loT || mid == hiT ) break;
				if( h(mid) < target ) loT = mid;
				else hiT = mid;
			}
			cell.temperatureK = std::fabs(h(loT) - target) <= std::fabs(h(hiT) - target) ? loT : hiT;
			// Gas cooling that did not happen is owed to the bed (repaid by later steps).
			if( unappliedJPerM2 < 0.0 ) cell.pendingCoolingJPerM2 += -unappliedJPerM2;
			return true;
		}

		bool EncodeCharBedState(
			const FireCharBedState& state,
			RISECBOR64::Value& out,
			std::string* error)
		{
			using V = RISECBOR64::Value;
			if( !state.Active() ) {
				out = V::MapValue({{"enabled", V::Bool(false)}});
				return true;
			}
			const std::size_t faces = state.FaceCount();
			if( faces == 0u || state.cells.size() != faces ) {
				return Fail(error, "char-bed state vector does not match grid face count");
			}
			std::vector<double> ch(faces), wa(faces), fu(faces), te(faces), pc(faces);
			for( std::size_t i = 0u; i < faces; ++i ) {
				ch[i] = state.cells[i].charMassKGPerM2;
				wa[i] = state.cells[i].waterMassKGPerM2;
				fu[i] = state.cells[i].fuelMassKGPerM2;
				te[i] = state.cells[i].temperatureK;
				pc[i] = state.cells[i].pendingCoolingJPerM2;
			}
			out = V::MapValue({
				{"cell_width_m", V::Float(state.cellWidthM)},
				{"char_mass", V::BytesValue(PackDoubleVector(ch))},
				{"convection", V::Float(state.convectionWPerM2K)},
				{"dimensions", V::ArrayValue({V::Unsigned(state.nx), V::Unsigned(state.ny)})},
				{"emissivity", V::Float(state.emissivity)},
				{"enabled", V::Bool(true)},
				{"fuel_mass", V::BytesValue(PackDoubleVector(fu))},
				{"pending_cooling", V::BytesValue(PackDoubleVector(pc))},
				{"temperature", V::BytesValue(PackDoubleVector(te))},
				{"water_mass", V::BytesValue(PackDoubleVector(wa))}
			});
			return true;
		}

		bool DecodeCharBedState(
			const RISECBOR64::Value& value,
			FireCharBedState& state,
			std::string* error)
		{
			using V = RISECBOR64::Value;
			state.Clear();
			if( value.GetType() != V::Map ) {
				return Fail(error, "char-bed checkpoint is not a map");
			}
			const V* en = value.Find("enabled");
			if( !en || en->GetType() != V::Boolean ) {
				return Fail(error, "char-bed checkpoint lacks enabled flag");
			}
			if( !en->GetBoolean() ) return true;
			const V* dims = value.Find("dimensions");
			if( !dims || dims->GetType() != V::Array || dims->GetArray().size() != 2u ||
				dims->GetArray()[0].GetType() != V::UnsignedInteger ||
				dims->GetArray()[1].GetType() != V::UnsignedInteger ) {
				return Fail(error, "char-bed checkpoint dimensions are invalid");
			}
			const std::size_t nx = static_cast<std::size_t>(dims->GetArray()[0].GetIntegerArgument());
			const std::size_t ny = static_cast<std::size_t>(dims->GetArray()[1].GetIntegerArgument());
			const std::size_t faces = nx * ny;
			auto readDouble = [&](const char* key, double& dest) -> bool {
				const V* v = value.Find(key);
				if( !v || v->GetType() != V::Float64 || !std::isfinite(v->GetFloat()) ) return false;
				dest = v->GetFloat();
				return true;
			};
			auto readVec = [&](const char* key, std::vector<double>& dest) -> bool {
				const V* v = value.Find(key);
				if( !v || v->GetType() != V::ByteString ) return false;
				return UnpackDoubleVector(v->GetBytes(), dest) && dest.size() == faces;
			};
			double dx = 0.0, eps = 0.92, conv = 15.0;
			std::vector<double> ch, wa, fu, te, pc;
			if( !readDouble("cell_width_m", dx) || !(dx > 0.0) ||
				!readDouble("emissivity", eps) || !readDouble("convection", conv) ||
				!readVec("char_mass", ch) || !readVec("water_mass", wa) ||
				!readVec("fuel_mass", fu) || !readVec("temperature", te) ||
				!readVec("pending_cooling", pc) ) {
				return Fail(error, "char-bed checkpoint payload is malformed");
			}
			if( faces == 0u || !(eps >= 0.0 && eps <= 1.0) || !(conv >= 0.0) ) {
				return Fail(error, "char-bed checkpoint dimensions or surface coefficients are invalid");
			}
			for( std::size_t i = 0u; i < faces; ++i ) {
				if( ch[i] < 0.0 || wa[i] < 0.0 || fu[i] < 0.0 || pc[i] < 0.0 ||
					!(ch[i] + wa[i] + fu[i] > 0.0) || !(te[i] >= 0.0 && te[i] <= 5000.0) ) {
					return Fail(error, "char-bed checkpoint holds a negative inventory or invalid temperature");
				}
			}
			state.nx = nx;
			state.ny = ny;
			state.cellWidthM = dx;
			state.emissivity = eps;
			state.convectionWPerM2K = conv;
			state.enabled = true;
			state.cells.resize(faces);
			for( std::size_t i = 0u; i < faces; ++i ) {
				state.cells[i].charMassKGPerM2 = ch[i];
				state.cells[i].waterMassKGPerM2 = wa[i];
				state.cells[i].fuelMassKGPerM2 = fu[i];
				state.cells[i].temperatureK = te[i];
				state.cells[i].pendingCoolingJPerM2 = pc[i];
			}
			return true;
		}
	}
}
