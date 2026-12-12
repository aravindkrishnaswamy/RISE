//////////////////////////////////////////////////////////////////////
//
//  FireCondensableStream.cpp - Stage W2 companion condensable-organics
//  transport and Clausius-Clapeyron phase-transfer implementation.
//
//  Compiled without fast-math or FP contraction (strict IEEE-754),
//  matching FireRunDriver.cpp and FireRunCheckpoint.cpp.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireCondensableStream.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			bool Fail(std::string* error, const std::string& message)
			{
				if( error ) *error = message;
				return false;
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

			inline double MinMod3(const double a, const double b, const double c)
			{
				if( a > 0.0 && b > 0.0 && c > 0.0 ) {
					return std::min(a, std::min(b, c));
				}
				if( a < 0.0 && b < 0.0 && c < 0.0 ) {
					return std::max(a, std::max(b, c));
				}
				return 0.0;
			}

			//! Monotonized-Central (MC) slope limiter over (phi_m, phi_0, phi_p).
			inline double MCSlope(const double phiM, const double phi0, const double phiP)
			{
				const double dL = phi0 - phiM;
				const double dR = phiP - phi0;
				const double dC = 0.5 * (phiP - phiM);
				return MinMod3(2.0 * dL, dC, 2.0 * dR);
			}

			//! Advances a single nonnegative conservative scalar field `phi` [kg/m^3]
			//! over `subDtS` using finite-volume MC-limited advection + mass-fraction
			//! central diffusion (`rho * D * grad(phi / rho)`, matching the core solver)
			//! with zero-gradient open-boundary diffusion, exact flux conservation, and
			//! strict positivity preservation. Accumulates net outward boundary mass [kg]
			//! into `outflowKG`.
			void AdvectDiffuseScalarSubstep(
				const std::array<std::size_t,3>& dims,
				const double dx,
				const double subDtS,
				const std::array<FireCondensableBoundaryKind,6>& boundary,
				const std::size_t sideWallMinZ,
				const std::array<const std::vector<double>*,3>& vel,
				const std::vector<double>& rho,
				const std::vector<double>& diff,
				std::vector<double>& phi,
				std::vector<double>& fluxX,
				std::vector<double>& fluxY,
				std::vector<double>& fluxZ,
				std::vector<double>& outFluxSum,
				double& outflowKG)
			{
				const std::size_t nx = dims[0], ny = dims[1], nz = dims[2];
				const std::size_t cells = nx * ny * nz;
				const double invDx = 1.0 / dx;
				const double faceArea = dx * dx;
				const double cellVol = dx * dx * dx;
				const double dtOverDx = subDtS * invDx;

				const std::vector<double>& u = *vel[0];
				const std::vector<double>& v = *vel[1];
				const std::vector<double>& w = *vel[2];

				// 1. Compute candidate face fluxes (kg / (m^2 * s)), positive in +axis direction.
				// X faces
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						// Left boundary fx = 0 (outward normal is -x); open boundaries use zero-gradient diffusion.
						{
							const std::size_t fi = FaceIndexX(0, y, z, nx, ny);
							const std::size_t ci = CellIndex(0, y, z, nx, ny);
							if( boundary[0] == FireCondensableBoundaryAdiabaticWall ||
								(sideWallMinZ > 0u && z >= sideWallMinZ) ) {
								fluxX[fi] = 0.0;
							} else {
								const double uf = u[fi];
								fluxX[fi] = (uf < 0.0) ? (uf * phi[ci]) : 0.0;
							}
						}
						// Interior faces fx = 1 .. nx-1
						for( std::size_t fx = 1; fx < nx; ++fx ) {
							const std::size_t fi = FaceIndexX(fx, y, z, nx, ny);
							const std::size_t cL = CellIndex(fx - 1, y, z, nx, ny);
							const std::size_t cR = CellIndex(fx, y, z, nx, ny);
							const double uf = u[fi];
							double phiFace = 0.0;
							if( uf >= 0.0 ) {
								const double phiM = (fx >= 2) ? phi[CellIndex(fx - 2, y, z, nx, ny)] : phi[cL];
								const double slope = MCSlope(phiM, phi[cL], phi[cR]);
								phiFace = std::max(0.0, phi[cL] + 0.5 * slope);
							} else {
								const double phiP = (fx + 1 < nx) ? phi[CellIndex(fx + 1, y, z, nx, ny)] : phi[cR];
								const double slope = MCSlope(phi[cL], phi[cR], phiP);
								phiFace = std::max(0.0, phi[cR] - 0.5 * slope);
							}
							const double dFace = 0.5 * (diff[cL] + diff[cR]);
							const double rhoL = rho[cL];
							const double rhoR = rho[cR];
							const double rhoFace = 0.5 * (rhoL + rhoR);
							const double yL = rhoL > 0.0 ? (phi[cL] / rhoL) : 0.0;
							const double yR = rhoR > 0.0 ? (phi[cR] / rhoR) : 0.0;
							fluxX[fi] = uf * phiFace - rhoFace * dFace * (yR - yL) * invDx;
						}
						// Right boundary fx = nx (outward normal is +x)
						{
							const std::size_t fi = FaceIndexX(nx, y, z, nx, ny);
							const std::size_t ci = CellIndex(nx - 1, y, z, nx, ny);
							if( boundary[1] == FireCondensableBoundaryAdiabaticWall ||
								(sideWallMinZ > 0u && z >= sideWallMinZ) ) {
								fluxX[fi] = 0.0;
							} else {
								const double uf = u[fi];
								fluxX[fi] = (uf > 0.0) ? (uf * phi[ci]) : 0.0;
							}
						}
					}
				}

				// Y faces
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t x = 0; x < nx; ++x ) {
						// South boundary fy = 0 (outward normal -y)
						{
							const std::size_t fi = FaceIndexY(x, 0, z, nx, ny);
							const std::size_t ci = CellIndex(x, 0, z, nx, ny);
							if( boundary[2] == FireCondensableBoundaryAdiabaticWall ||
								(sideWallMinZ > 0u && z >= sideWallMinZ) ) {
								fluxY[fi] = 0.0;
							} else {
								const double vf = v[fi];
								fluxY[fi] = (vf < 0.0) ? (vf * phi[ci]) : 0.0;
							}
						}
						// Interior faces fy = 1 .. ny-1
						for( std::size_t fy = 1; fy < ny; ++fy ) {
							const std::size_t fi = FaceIndexY(x, fy, z, nx, ny);
							const std::size_t cL = CellIndex(x, fy - 1, z, nx, ny);
							const std::size_t cR = CellIndex(x, fy, z, nx, ny);
							const double vf = v[fi];
							double phiFace = 0.0;
							if( vf >= 0.0 ) {
								const double phiM = (fy >= 2) ? phi[CellIndex(x, fy - 2, z, nx, ny)] : phi[cL];
								const double slope = MCSlope(phiM, phi[cL], phi[cR]);
								phiFace = std::max(0.0, phi[cL] + 0.5 * slope);
							} else {
								const double phiP = (fy + 1 < ny) ? phi[CellIndex(x, fy + 1, z, nx, ny)] : phi[cR];
								const double slope = MCSlope(phi[cL], phi[cR], phiP);
								phiFace = std::max(0.0, phi[cR] - 0.5 * slope);
							}
							const double dFace = 0.5 * (diff[cL] + diff[cR]);
							const double rhoL = rho[cL];
							const double rhoR = rho[cR];
							const double rhoFace = 0.5 * (rhoL + rhoR);
							const double yL = rhoL > 0.0 ? (phi[cL] / rhoL) : 0.0;
							const double yR = rhoR > 0.0 ? (phi[cR] / rhoR) : 0.0;
							fluxY[fi] = vf * phiFace - rhoFace * dFace * (yR - yL) * invDx;
						}
						// North boundary fy = ny (outward normal +y)
						{
							const std::size_t fi = FaceIndexY(x, ny, z, nx, ny);
							const std::size_t ci = CellIndex(x, ny - 1, z, nx, ny);
							if( boundary[3] == FireCondensableBoundaryAdiabaticWall ||
								(sideWallMinZ > 0u && z >= sideWallMinZ) ) {
								fluxY[fi] = 0.0;
							} else {
								const double vf = v[fi];
								fluxY[fi] = (vf > 0.0) ? (vf * phi[ci]) : 0.0;
							}
						}
					}
				}

				// Z faces
				for( std::size_t y = 0; y < ny; ++y ) {
					for( std::size_t x = 0; x < nx; ++x ) {
						// Bottom boundary fz = 0 (outward normal -z)
						{
							const std::size_t fi = FaceIndexZ(x, y, 0, nx, ny);
							const std::size_t ci = CellIndex(x, y, 0, nx, ny);
							if( boundary[4] == FireCondensableBoundaryAdiabaticWall ) {
								fluxZ[fi] = 0.0;
							} else {
								const double wf = w[fi];
								fluxZ[fi] = (wf < 0.0) ? (wf * phi[ci]) : 0.0;
							}
						}
						// Interior faces fz = 1 .. nz-1
						for( std::size_t fz = 1; fz < nz; ++fz ) {
							const std::size_t fi = FaceIndexZ(x, y, fz, nx, ny);
							const std::size_t cL = CellIndex(x, y, fz - 1, nx, ny);
							const std::size_t cR = CellIndex(x, y, fz, nx, ny);
							const double wf = w[fi];
							double phiFace = 0.0;
							if( wf >= 0.0 ) {
								const double phiM = (fz >= 2) ? phi[CellIndex(x, y, fz - 2, nx, ny)] : phi[cL];
								const double slope = MCSlope(phiM, phi[cL], phi[cR]);
								phiFace = std::max(0.0, phi[cL] + 0.5 * slope);
							} else {
								const double phiP = (fz + 1 < nz) ? phi[CellIndex(x, y, fz + 1, nx, ny)] : phi[cR];
								const double slope = MCSlope(phi[cL], phi[cR], phiP);
								phiFace = std::max(0.0, phi[cR] - 0.5 * slope);
							}
							const double dFace = 0.5 * (diff[cL] + diff[cR]);
							const double rhoL = rho[cL];
							const double rhoR = rho[cR];
							const double rhoFace = 0.5 * (rhoL + rhoR);
							const double yL = rhoL > 0.0 ? (phi[cL] / rhoL) : 0.0;
							const double yR = rhoR > 0.0 ? (phi[cR] / rhoR) : 0.0;
							fluxZ[fi] = wf * phiFace - rhoFace * dFace * (yR - yL) * invDx;
						}
						// Top boundary fz = nz (outward normal +z)
						{
							const std::size_t fi = FaceIndexZ(x, y, nz, nx, ny);
							const std::size_t ci = CellIndex(x, y, nz - 1, nx, ny);
							if( boundary[5] == FireCondensableBoundaryAdiabaticWall ) {
								fluxZ[fi] = 0.0;
							} else {
								const double wf = w[fi];
								fluxZ[fi] = (wf > 0.0) ? (wf * phi[ci]) : 0.0;
							}
						}
					}
				}

				// 2. Conservative flux-limiting positivity safeguard:
				// Sum total outgoing mass density per cell across all 6 faces; if any cell's
				// total outgoing flux exceeds its available mass `phi[c]`, scale down its
				// outgoing face fluxes symmetrically so conservation is exact and phi >= 0.
				std::fill(outFluxSum.begin(), outFluxSum.end(), 0.0);
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						for( std::size_t x = 0; x < nx; ++x ) {
							const std::size_t ci = CellIndex(x, y, z, nx, ny);
							const double fxL = fluxX[FaceIndexX(x, y, z, nx, ny)];
							const double fxR = fluxX[FaceIndexX(x + 1, y, z, nx, ny)];
							const double fyL = fluxY[FaceIndexY(x, y, z, nx, ny)];
							const double fyR = fluxY[FaceIndexY(x, y + 1, z, nx, ny)];
							const double fzL = fluxZ[FaceIndexZ(x, y, z, nx, ny)];
							const double fzR = fluxZ[FaceIndexZ(x, y, z + 1, nx, ny)];
							double out = 0.0;
							if( fxL < 0.0 ) out += -fxL;
							if( fxR > 0.0 ) out += fxR;
							if( fyL < 0.0 ) out += -fyL;
							if( fyR > 0.0 ) out += fyR;
							if( fzL < 0.0 ) out += -fzL;
							if( fzR > 0.0 ) out += fzR;
							outFluxSum[ci] = out * dtOverDx;
						}
					}
				}
				// Scale outgoing face fluxes where outFluxSum[donor] > phi[donor]
				auto scaleForDonor = [&](const std::size_t donor) -> double {
					if( outFluxSum[donor] <= phi[donor] || outFluxSum[donor] <= 0.0 ) return 1.0;
					return std::max(0.0, std::min(1.0, phi[donor] / outFluxSum[donor]));
				};
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						for( std::size_t fx = 0; fx <= nx; ++fx ) {
							const std::size_t fi = FaceIndexX(fx, y, z, nx, ny);
							const double f = fluxX[fi];
							if( f > 0.0 && fx > 0 ) {
								fluxX[fi] = f * scaleForDonor(CellIndex(fx - 1, y, z, nx, ny));
							} else if( f < 0.0 && fx < nx ) {
								fluxX[fi] = f * scaleForDonor(CellIndex(fx, y, z, nx, ny));
							}
						}
					}
				}
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t fy = 0; fy <= ny; ++fy ) {
						for( std::size_t x = 0; x < nx; ++x ) {
							const std::size_t fi = FaceIndexY(x, fy, z, nx, ny);
							const double f = fluxY[fi];
							if( f > 0.0 && fy > 0 ) {
								fluxY[fi] = f * scaleForDonor(CellIndex(x, fy - 1, z, nx, ny));
							} else if( f < 0.0 && fy < ny ) {
								fluxY[fi] = f * scaleForDonor(CellIndex(x, fy, z, nx, ny));
							}
						}
					}
				}
				for( std::size_t fz = 0; fz <= nz; ++fz ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						for( std::size_t x = 0; x < nx; ++x ) {
							const std::size_t fi = FaceIndexZ(x, y, fz, nx, ny);
							const double f = fluxZ[fi];
							if( f > 0.0 && fz > 0 ) {
								fluxZ[fi] = f * scaleForDonor(CellIndex(x, y, fz - 1, nx, ny));
							} else if( f < 0.0 && fz < nz ) {
								fluxZ[fi] = f * scaleForDonor(CellIndex(x, y, fz, nx, ny));
							}
						}
					}
				}

				// 3. Apply conservative divergence update and accumulate exact boundary outflow.
				double stepOutflowKG = 0.0;
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						stepOutflowKG += (-fluxX[FaceIndexX(0, y, z, nx, ny)] +
							fluxX[FaceIndexX(nx, y, z, nx, ny)]) * faceArea * subDtS;
					}
				}
				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t x = 0; x < nx; ++x ) {
						stepOutflowKG += (-fluxY[FaceIndexY(x, 0, z, nx, ny)] +
							fluxY[FaceIndexY(x, ny, z, nx, ny)]) * faceArea * subDtS;
					}
				}
				for( std::size_t y = 0; y < ny; ++y ) {
					for( std::size_t x = 0; x < nx; ++x ) {
						stepOutflowKG += (-fluxZ[FaceIndexZ(x, y, 0, nx, ny)] +
							fluxZ[FaceIndexZ(x, y, nz, nx, ny)]) * faceArea * subDtS;
					}
				}
				outflowKG += stepOutflowKG;

				for( std::size_t z = 0; z < nz; ++z ) {
					for( std::size_t y = 0; y < ny; ++y ) {
						for( std::size_t x = 0; x < nx; ++x ) {
							const std::size_t ci = CellIndex(x, y, z, nx, ny);
							const double divF =
								(fluxX[FaceIndexX(x + 1, y, z, nx, ny)] - fluxX[FaceIndexX(x, y, z, nx, ny)]) +
								(fluxY[FaceIndexY(x, y + 1, z, nx, ny)] - fluxY[FaceIndexY(x, y, z, nx, ny)]) +
								(fluxZ[FaceIndexZ(x, y, z + 1, nx, ny)] - fluxZ[FaceIndexZ(x, y, z, nx, ny)]);
							const double updated = phi[ci] - dtOverDx * divF;
							phi[ci] = updated > 0.0 ? updated : 0.0;
						}
					}
				}
				(void)cells;
				(void)cellVol;
			}
		}

		const FireCondensableSurrogateSpec& FireCondensableSurrogateSpec::LevoglucosanPreviewV1()
		{
			// Exact atomic weights matching tools/generate_fire_simulation_records.py:
			// C = 12.011, H = 1.00794, O = 15.9994 -> W(C6H10O5) = 162.1424 kg/kmol.
			// Vapor pressure: Oja & Suuberg (1999) J. Chem. Eng. Data 44:26-29, crystal II
			// (386-405 K; extrapolated below 386 K where crystal I applies, ~3.6x above crystal I at ~330 K):
			// ln(P/Pa) = 31.19 - 12066/T, so at T_ref = 400 K:
			// p_sat,ref = exp(31.19 - 12066/400) = 2.7870954605658569 Pa,
			// L_cv = 12066 * R / W_cv = 618729.605410... J/kg (100.32 kJ/mol).
			// Reference metadata (unused by the one-way preview companion step):
			// - Kabo et al. (2015) J. Chem. Thermodyn. 85:101-110 Delta_f H(g) = -843.0 +/- 2.5 kJ/mol
			//   with pinned NASA CEA CO2 (-393.510) & H2O (-241.826) -> Delta h_cv = 16.8197 MJ/kg.
			// - Kabo et al. (2015) ThermoML 370 K value 244.0 J/(mol*K) -> 1504.849 J/(kg*K)
			//   (archived ThermoML Cp table extends to 384 K).
			static const FireCondensableSurrogateSpec spec = {
				"levoglucosan_clausius_clapeyron_preview_v1",
				"C6H10O5",
				162.1424,
				72.066 / 162.1424,
				10.0794 / 162.1424,
				79.997 / 162.1424,
				(6.0 * 31.9988) / 162.1424,
				16819700.0,
				400.0,
				2.7870954605658569,
				(12066.0 * 8314.46261815324) / 162.1424,
				244.0 / 0.1621424,
				101325.0,
				8314.46261815324,
				0.10
			};
			return spec;
		}

		void FireCondensableFieldState::Reset(
			const std::array<std::size_t,3>& dims, const double dxM, const double yield)
		{
			dimensions = dims;
			cellWidthM = dxM;
			yieldKGPerKGFuel = yield;
			const std::size_t count = CellCount();
			if( yield > 0.0 && count > 0u ) {
				vaporKGPerM3.assign(count, 0.0);
				condensedKGPerM3.assign(count, 0.0);
			} else {
				vaporKGPerM3.clear();
				condensedKGPerM3.clear();
			}
			cumulativeProducedKG = 0.0;
			cumulativeOutflowVaporKG = 0.0;
			cumulativeOutflowCondensedKG = 0.0;
			cumulativeNetCondensedKG = 0.0;
			lastConservationResidualRel = 0.0;
		}

		void FireCondensableFieldState::Clear()
		{
			dimensions = {{0u, 0u, 0u}};
			cellWidthM = 0.0;
			yieldKGPerKGFuel = 0.0;
			vaporKGPerM3.clear();
			condensedKGPerM3.clear();
			cumulativeProducedKG = 0.0;
			cumulativeOutflowVaporKG = 0.0;
			cumulativeOutflowCondensedKG = 0.0;
			cumulativeNetCondensedKG = 0.0;
			lastConservationResidualRel = 0.0;
		}

		double FireCondensableFieldState::TotalVaporMassKG() const
		{
			const double cellVol = cellWidthM * cellWidthM * cellWidthM;
			long double sum = 0.0L;
			for( const double v : vaporKGPerM3 ) sum += static_cast<long double>(v);
			return static_cast<double>(sum) * cellVol;
		}

		double FireCondensableFieldState::TotalCondensedMassKG() const
		{
			const double cellVol = cellWidthM * cellWidthM * cellWidthM;
			long double sum = 0.0L;
			for( const double v : condensedKGPerM3 ) sum += static_cast<long double>(v);
			return static_cast<double>(sum) * cellVol;
		}

		double FireCondensableFieldState::ConservationRelativeError() const
		{
			const double accounted = TotalInventoryMassKG() +
				cumulativeOutflowVaporKG + cumulativeOutflowCondensedKG;
			const double denom = std::max(cumulativeProducedKG, 1.0e-12);
			return std::fabs(accounted - cumulativeProducedKG) / denom;
		}

		double ComputeCondensableSaturationMoleFraction(
			const double temperatureK,
			const FireCondensableSurrogateSpec& spec)
		{
			if( !std::isfinite(temperatureK) || temperatureK <= 0.0 ) return 0.0;
			const double coeff = (spec.latentHeatJPerKG * spec.molarMassKGPerKMol) /
				spec.universalGasConstantJPerKMolK;
			const double exponent = -coeff * (1.0 / temperatureK - 1.0 / spec.tSatRefK);
			if( exponent > 700.0 ) return 1.0;
			if( exponent < -700.0 ) return 0.0;
			const double xSat = (spec.pSatRefPa / spec.referencePressurePa) * std::exp(exponent);
			if( !std::isfinite(xSat) ) return xSat > 0.0 ? 1.0 : 0.0;
			return std::max(0.0, std::min(1.0, xSat));
		}

		double ComputeCondensableSaturationMassFraction(
			const double temperatureK,
			const double carrierMolarMassKGPerKMol,
			const FireCondensableSurrogateSpec& spec)
		{
			if( !std::isfinite(carrierMolarMassKGPerKMol) || carrierMolarMassKGPerKMol <= 0.0 ) return 0.0;
			const double xSat = ComputeCondensableSaturationMoleFraction(temperatureK, spec);
			if( xSat <= 0.0 ) return 0.0;
			if( xSat >= 1.0 ) return 1.0;
			const double num = xSat * spec.molarMassKGPerKMol;
			const double den = num + (1.0 - xSat) * carrierMolarMassKGPerKMol;
			return den > 0.0 ? std::max(0.0, std::min(1.0, num / den)) : 0.0;
		}

		bool ApplyCondensablePhaseStepCell(
			double& qCvKGPerM3,
			double& cCondensedKGPerM3,
			const double carrierGasDensityKGPerM3,
			const double carrierMolarMassKGPerKMol,
			const double temperatureK,
			const double mixingTimeS,
			const double dtS,
			const FireCondensableSurrogateSpec& spec,
			double& latentHeatDeltaJPerM3,
			double& transferredMassKGPerM3,
			std::string* error)
		{
			latentHeatDeltaJPerM3 = 0.0;
			transferredMassKGPerM3 = 0.0;
			if( !std::isfinite(qCvKGPerM3) || !std::isfinite(cCondensedKGPerM3) ||
				!std::isfinite(carrierGasDensityKGPerM3) || !std::isfinite(carrierMolarMassKGPerKMol) ||
				!std::isfinite(temperatureK) || !std::isfinite(mixingTimeS) || !std::isfinite(dtS) ||
				carrierGasDensityKGPerM3 <= 0.0 || carrierMolarMassKGPerKMol <= 0.0 ||
				temperatureK <= 0.0 || dtS < 0.0 ) {
				return Fail(error, "condensable phase-step input is non-finite or out of domain");
			}
			if( qCvKGPerM3 < 0.0 ) qCvKGPerM3 = 0.0;
			if( cCondensedKGPerM3 < 0.0 ) cCondensedKGPerM3 = 0.0;
			if( dtS == 0.0 || mixingTimeS <= 0.0 || (qCvKGPerM3 == 0.0 && cCondensedKGPerM3 == 0.0) ) {
				return true;
			}
			const double rhoG = carrierGasDensityKGPerM3 + qCvKGPerM3;
			const double yCv = rhoG > 0.0 ? std::max(0.0, std::min(1.0, qCvKGPerM3 / rhoG)) : 0.0;
			const double ySat = ComputeCondensableSaturationMassFraction(
				temperatureK, carrierMolarMassKGPerKMol, spec);
			const double ratio = dtS / mixingTimeS;
			const double r = ratio > 700.0 ? 1.0 : -std::expm1(-ratio);
			const double yStar = yCv + r * (ySat - yCv);

			if( yCv > yStar && qCvKGPerM3 > 0.0 ) {
				// Condensation: q_cv -> c_condensed
				const double denom = 1.0 - yStar;
				const double candidate = denom > 1.0e-30 ? (rhoG * (yCv - yStar) / denom) : qCvKGPerM3;
				const double deltaC = std::max(0.0, std::min(qCvKGPerM3, candidate));
				qCvKGPerM3 -= deltaC;
				cCondensedKGPerM3 += deltaC;
				transferredMassKGPerM3 = deltaC;
				latentHeatDeltaJPerM3 = spec.latentHeatJPerKG * deltaC;
			} else if( yStar > yCv && cCondensedKGPerM3 > 0.0 ) {
				// Evaporation: c_condensed -> q_cv (capped by available c_condensed)
				const double denom = 1.0 - yStar;
				const double candidate = denom > 1.0e-30 ? (rhoG * (yStar - yCv) / denom) : cCondensedKGPerM3;
				const double deltaC = std::max(0.0, std::min(cCondensedKGPerM3, candidate));
				qCvKGPerM3 += deltaC;
				cCondensedKGPerM3 -= deltaC;
				transferredMassKGPerM3 = -deltaC;
				latentHeatDeltaJPerM3 = -spec.latentHeatJPerKG * deltaC;
			}
			return true;
		}

		bool AdvanceCondensableStreamStep(
			FireCondensableFieldState& state,
			const FireCondensableStepInput& input,
			const FireCondensableSurrogateSpec& spec,
			std::string* error)
		{
			if( !state.Active() ) return true;
			const std::size_t nx = input.dimensions[0];
			const std::size_t ny = input.dimensions[1];
			const std::size_t nz = input.dimensions[2];
			const std::size_t cells = nx * ny * nz;
			if( state.dimensions != input.dimensions || cells == 0u ||
				!(input.cellWidthM > 0.0) || !(input.dtS > 0.0) ||
				state.vaporKGPerM3.size() != cells || state.condensedKGPerM3.size() != cells ||
				!input.faceVelocityMPerS[0] || !input.faceVelocityMPerS[1] || !input.faceVelocityMPerS[2] ||
				input.faceVelocityMPerS[0]->size() != (nx + 1u) * ny * nz ||
				input.faceVelocityMPerS[1]->size() != nx * (ny + 1u) * nz ||
				input.faceVelocityMPerS[2]->size() != nx * ny * (nz + 1u) ||
				!input.diffusivityM2PerS || input.diffusivityM2PerS->size() != cells ||
				!input.mixingTimeS || input.mixingTimeS->size() != cells ||
				!input.carrierGasDensityKGPerM3 || input.carrierGasDensityKGPerM3->size() != cells ||
				!input.carrierMolarMassKGPerKMol || input.carrierMolarMassKGPerKMol->size() != cells ||
				!input.temperatureK || input.temperatureK->size() != cells ||
				!input.reactedFuelKGPerM3 || input.reactedFuelKGPerM3->size() != cells ) {
				return Fail(error, "condensable stream step inputs are malformed or mismatched");
			}

			const double dx = input.cellWidthM;
			const double cellVol = dx * dx * dx;

			// 1. Production: q_cv += y_cond * delta_m_F
			double stepProducedKG = 0.0;
			const std::vector<double>& reacted = *input.reactedFuelKGPerM3;
			for( std::size_t cell = 0; cell < cells; ++cell ) {
				const double dm = reacted[cell] > 0.0 ? reacted[cell] : 0.0;
				if( dm > 0.0 ) {
					const double produced = state.yieldKGPerKGFuel * dm;
					state.vaporKGPerM3[cell] += produced;
					stepProducedKG += produced * cellVol;
				}
			}
			state.cumulativeProducedKG += stepProducedKG;

			// 2. Determine positivity-safe advection+diffusion subcycle count.
			const std::vector<double>& u = *input.faceVelocityMPerS[0];
			const std::vector<double>& v = *input.faceVelocityMPerS[1];
			const std::vector<double>& w = *input.faceVelocityMPerS[2];
			const std::vector<double>& diff = *input.diffusivityM2PerS;
			const std::vector<double>& rhoG = *input.carrierGasDensityKGPerM3;
			double maxRatePerS = 0.0;
			for( std::size_t z = 0; z < nz; ++z ) {
				for( std::size_t y = 0; y < ny; ++y ) {
					for( std::size_t x = 0; x < nx; ++x ) {
						const std::size_t ci = CellIndex(x, y, z, nx, ny);
						const double uMax = std::max(
							std::fabs(u[FaceIndexX(x, y, z, nx, ny)]),
							std::fabs(u[FaceIndexX(x + 1, y, z, nx, ny)]));
						const double vMax = std::max(
							std::fabs(v[FaceIndexY(x, y, z, nx, ny)]),
							std::fabs(v[FaceIndexY(x, y + 1, z, nx, ny)]));
						const double wMax = std::max(
							std::fabs(w[FaceIndexZ(x, y, z, nx, ny)]),
							std::fabs(w[FaceIndexZ(x, y, z + 1, nx, ny)]));
						const double dVal = diff[ci] > 0.0 ? diff[ci] : 0.0;
						const double rhoC = rhoG[ci];
						double diffRate = 0.0;
						if( rhoC > 0.0 ) {
							const double invRhoC = 1.0 / rhoC;
							const auto addFace = [&](const std::size_t cn) {
								const double dN = diff[cn] > 0.0 ? diff[cn] : 0.0;
								const double dFace = 0.5 * (dVal + dN);
								const double rhoFace = 0.5 * (rhoC + rhoG[cn]);
								diffRate += (rhoFace * invRhoC) * dFace;
							};
							if( x > 0 ) addFace(CellIndex(x - 1, y, z, nx, ny));
							if( x + 1 < nx ) addFace(CellIndex(x + 1, y, z, nx, ny));
							if( y > 0 ) addFace(CellIndex(x, y - 1, z, nx, ny));
							if( y + 1 < ny ) addFace(CellIndex(x, y + 1, z, nx, ny));
							if( z > 0 ) addFace(CellIndex(x, y, z - 1, nx, ny));
							if( z + 1 < nz ) addFace(CellIndex(x, y, z + 1, nx, ny));
						}
						const double rate = (uMax + vMax + wMax) / dx + diffRate / (dx * dx);
						if( rate > maxRatePerS ) maxRatePerS = rate;
					}
				}
			}
			unsigned int substeps = 1u;
			if( maxRatePerS > 0.0 ) {
				const double required = std::ceil((input.dtS * maxRatePerS) / 0.45);
				if( !std::isfinite(required) || required > 256.0 ) {
					return Fail(error, "condensable stream transport CFL substeps exceeded bound");
				}
				substeps = std::max(1u, static_cast<unsigned int>(required));
			}
			const double subDt = input.dtS / static_cast<double>(substeps);

			std::vector<double> fluxX(u.size(), 0.0);
			std::vector<double> fluxY(v.size(), 0.0);
			std::vector<double> fluxZ(w.size(), 0.0);
			std::vector<double> outFluxSum(cells, 0.0);
			for( unsigned int s = 0u; s < substeps; ++s ) {
				AdvectDiffuseScalarSubstep(
					input.dimensions, dx, subDt, input.boundary, input.sideWallMinZ, input.faceVelocityMPerS,
					rhoG, diff, state.vaporKGPerM3, fluxX, fluxY, fluxZ, outFluxSum,
					state.cumulativeOutflowVaporKG);
				AdvectDiffuseScalarSubstep(
					input.dimensions, dx, subDt, input.boundary, input.sideWallMinZ, input.faceVelocityMPerS,
					rhoG, diff, state.condensedKGPerM3, fluxX, fluxY, fluxZ, outFluxSum,
					state.cumulativeOutflowCondensedKG);
			}

			// 3. Exact §3.4 Clausius-Clapeyron mixing-limited condensation / evaporation.
			const std::vector<double>& wc = *input.carrierMolarMassKGPerKMol;
			const std::vector<double>& tempK = *input.temperatureK;
			const std::vector<double>& tauMix = *input.mixingTimeS;
			double stepNetCondensedKG = 0.0;
			for( std::size_t cell = 0; cell < cells; ++cell ) {
				if( state.vaporKGPerM3[cell] == 0.0 && state.condensedKGPerM3[cell] == 0.0 ) continue;
				double latentJ = 0.0, deltaC = 0.0;
				if( !ApplyCondensablePhaseStepCell(
						state.vaporKGPerM3[cell], state.condensedKGPerM3[cell],
						rhoG[cell], wc[cell], tempK[cell], tauMix[cell], input.dtS,
						spec, latentJ, deltaC, error) ) {
					return false;
				}
				stepNetCondensedKG += deltaC * cellVol;
			}
			state.cumulativeNetCondensedKG += stepNetCondensedKG;
			state.lastConservationResidualRel = state.ConservationRelativeError();
			if( !std::isfinite(state.lastConservationResidualRel) ||
				(state.cumulativeProducedKG > 1.0e-12 && state.lastConservationResidualRel > 1.0e-6) ) {
				return Fail(error, "condensable stream mass conservation residual exceeded tolerance");
			}
			return true;
		}

		bool ParseCondensableYieldString(
			const std::string& text,
			double& yieldKGPerKGFuel,
			std::string* error)
		{
			yieldKGPerKGFuel = 0.0;
			if( text.empty() || text == "off" || text == "0" ) {
				return true;
			}
			char* end = nullptr;
			const double value = std::strtod(text.c_str(), &end);
			const double maxYield = FireCondensableSurrogateSpec::LevoglucosanPreviewV1().maxAllowedYieldKGPerKGFuel;
			if( !end || *end != '\0' || !std::isfinite(value) || value < 0.0 || value > maxYield ) {
				std::ostringstream out;
				out << "condensable_yield must be \"off\" or a number in [0, " << maxYield << "]";
				return Fail(error, out.str());
			}
			yieldKGPerKGFuel = value;
			return true;
		}

		bool ReadCondensableYieldSetting(
			const FireRunConfig& config,
			double& yieldKGPerKGFuel,
			bool& explicitlySet,
			std::string* error)
		{
			yieldKGPerKGFuel = 0.0;
			explicitlySet = false;
			const char* raw = config.Get(FireRunSetting::CondensableYield);
			if( !raw || !*raw ) return true;
			explicitlySet = true;
			return ParseCondensableYieldString(raw, yieldKGPerKGFuel, error);
		}

		double EstimateCondensedOrganicsMidIRUpperBoundW(
			const FireCondensableFieldState& state,
			const std::vector<double>& temperatureK,
			const double ambientTemperatureK)
		{
			if( !state.Active() || temperatureK.size() != state.condensedKGPerM3.size() ) return 0.0;
			// Stefan-Boltzmann constant [W/(m^2*K^4)].
			static const double sigmaSB = 5.670374419e-8;
			// Conservative upper bound on Planck-mean mid-IR mass absorption [m^2/kg]
			// derived from Oxford ARIA (Sutherland & Khanna 1991, 2-19 um): the narrowband
			// Rayleigh spectrum reaches ~340 m^2/kg near 5.71 um, while the Planck-mean over
			// 300-500 K is ~47-94 m^2/kg, so 250 m^2/kg (0.25 m^2/g) is a >2.5x conservative
			// Planck-mean upper bound.
			static const double kappaMassUpperM2PerKG = 250.0;
			const double cellVol = state.cellWidthM * state.cellWidthM * state.cellWidthM;
			const double tAmb4 = ambientTemperatureK * ambientTemperatureK *
				ambientTemperatureK * ambientTemperatureK;
			long double powerW = 0.0L;
			for( std::size_t i = 0; i < state.condensedKGPerM3.size(); ++i ) {
				const double c = state.condensedKGPerM3[i];
				if( c <= 0.0 ) continue;
				const double t = temperatureK[i];
				if( t <= ambientTemperatureK ) continue;
				const double t4 = t * t * t * t;
				const double kappa = kappaMassUpperM2PerKG * c;
				powerW += static_cast<long double>(4.0 * sigmaSB * kappa * (t4 - tAmb4) * cellVol);
			}
			return static_cast<double>(powerW);
		}
	}
}
