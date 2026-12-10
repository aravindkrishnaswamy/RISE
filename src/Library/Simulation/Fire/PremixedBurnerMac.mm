//////////////////////////////////////////////////////////////////////
//
//  PremixedBurnerMac.mm - 100% GPU-resident Apple Metal backend for the
//  RISE fire.premixed 3D cut-cell low-Mach combustion solver.
//
//  All state arrays (rhoY[7], H, T, F, omega1, p, uX/Y/Z), RKC2 scratch
//  buffers, and Topology-Aware Galerkin MGCG buffers remain resident on
//  the GPU across batched steps with zero per-step CPU/GPU host sync.
//  Compiled with strict IEEE-754 Metal arithmetic (fastMathEnabled = NO).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#if !__has_feature(objc_arc)
#error "PremixedBurnerMac.mm must be compiled with ARC (-fobjc-arc)"
#endif

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "PremixedBurnerSolver.h"
#include "../../Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace RISE
{
	namespace
	{
		constexpr uint32_t kLutKnots = 381u; // T in [200 K, 4000 K], step = 10 K
		constexpr float kLutTMin = 200.0f;
		constexpr uint32_t kMaxMgLevels = 4u;
		constexpr uint32_t kReduceGroups = 256u;

		// Packed uniform struct uploaded to Metal constant address space
		struct MetalSimUniforms
		{
			uint32_t nx, ny, nz;
			uint32_t numCells;
			uint32_t bcFlags;       // bits 0..5: perX, perY, perZ, openXMin, openXMax, openYMin, openYMax, openZMin, openZMax
			uint32_t bcOpenMask;    // bit0:xMin, 1:xMax, 2:yMin, 3:yMax, 4:zMin, 5:zMax
			uint32_t chemSubsteps;
			uint32_t rkcStages;
			uint32_t dilateRadius;
			uint32_t flags;         // bit0: dynamicDTF, bit1: radiation, bit2: vreman, bit3: isPropane
			uint32_t numInflows;
			uint32_t numSmallCells;

			float dx;
			float invDx;
			float invDx2;
			float dt;
			float pressurePa;
			float ambientTempK;
			float rhoAmb;
			float hAmb;
			float rhoInlet;
			float hInlet;
			float F0;
			float wallDampMinM;
			float wallDampMaxM;
			float wallThickFloor;
			float invOmega1Ref5;
			float gravX, gravY, gravZ;
			float cVreman;
			float lhvFuelJPerKg;
			float originZ;
			float flashbackOmega1Thresh;

			// 7 species MW [kg/kmol], inlet Y, ambient Y, 300 K formation enthalpy [J/kg]
			float W[7];
			float invW[7];
			float yInlet[7];
			float yAmb[7];
			float hf300[7];
			float nC_fuel;
			float nH_fuel;
			float zStoich;
			float pad0;

			// Kinetics parameters (4-step non-negative-order)
			float A1, Ea1, nFuel1, nO2_1;
			float A2, Ea2;
			float A3, Ea3;
			float A4, Ea4;
			float f1Amp[5];
			float f1Center[5];
			float f1Width[5];
			float f1ClampLo;
			float f1ClampHi;
			float f1ClampTaper;
			float pad1;
		};

		struct MetalRkcStageParams
		{
			float c0;
			float mu;
			float nu;
			float muTildeDt;
			float gammaTildeDt;
			float pad[3];
		};

		struct MetalMgLevelParams
		{
			uint32_t nx, ny, nz;
			uint32_t numCells;
			uint32_t fineNx, fineNy, fineNz;
			uint32_t periodicMask; // bit0:X, 1:Y, 2:Z
			uint32_t color;
			uint32_t pad[3];
		};

		struct MetalInflowGPU
		{
			uint32_t axis;
			uint32_t i, j, k;
			float vel;
			int32_t fluidSide;
			uint32_t pad[2];
		};

		struct MetalSmallCellGPU
		{
			uint32_t srcCell;
			uint32_t numTargets;
			uint32_t dstCell[6];
			float weight[6];
			float pad[2];
		};

		struct MetalPcgScalars
		{
			float rzOld;
			float rzNew;
			float pAp;
			float alpha;
			float beta;
			float bNorm2;
			float rNorm2;
			float pad;
		};

		struct MetalDiagAccum
		{
			float maxTempK;
			float maxVel;
			float totalHrrW;
			float totalFuelKgS;
			float totalWallLossW;
			float flameBaseMinZ;
			float flameTipMaxZ;
			uint32_t statusFlags;
		};

		// Host-side precomputed topology-aware MG level buffers on GPU
		struct MetalMgLevelBuffers
		{
			uint32_t nx = 0u, ny = 0u, nz = 0u;
			id<MTLBuffer> diag = nil;
			id<MTLBuffer> aXM = nil, aXP = nil, aYM = nil, aYP = nil, aZM = nil, aZP = nil;
			id<MTLBuffer> active = nil;
			id<MTLBuffer> prolongMask = nil; // on level l -> maps to level l+1
			id<MTLBuffer> x = nil, b = nil, r = nil;
		};

		// ---- Embedded strict-IEEE Metal Shading Language source (split under 64 KB literal limit) ----
		static const char* kPremixedMetalShaderPart1 = R"MSL(
#include <metal_stdlib>
using namespace metal;

constant uint kS = 7;
constant uint kLutKnots = 381;
constant float kLutTMin = 200.0f;
constant float kLutInvStep = 0.1f;
constant float kRu = 8314.462618f;
constant float kSmallAlpha = 0.25f;

struct MetalSimUniforms {
	uint nx, ny, nz;
	uint numCells;
	uint bcFlags;
	uint bcOpenMask;
	uint chemSubsteps;
	uint rkcStages;
	uint dilateRadius;
	uint flags;
	uint numInflows;
	uint numSmallCells;

	float dx, invDx, invDx2, dt;
	float pressurePa, ambientTempK, rhoAmb, hAmb, rhoInlet, hInlet;
	float F0, wallDampMinM, wallDampMaxM, wallThickFloor, invOmega1Ref5;
	float gravX, gravY, gravZ, cVreman, lhvFuelJPerKg, originZ, flashbackOmega1Thresh;

	float W[7];
	float invW[7];
	float yInlet[7];
	float yAmb[7];
	float hf300[7];
	float nC_fuel, nH_fuel, zStoich, pad0;

	float A1, Ea1, nFuel1, nO2_1;
	float A2, Ea2;
	float A3, Ea3;
	float A4, Ea4;
	float f1Amp[5];
	float f1Center[5];
	float f1Width[5];
	float f1ClampLo, f1ClampHi, f1ClampTaper, pad1;
};

struct MetalRkcStageParams {
	float c0, mu, nu, muTildeDt, gammaTildeDt;
	float pad[3];
};

struct MetalMgLevelParams {
	uint nx, ny, nz, numCells;
	uint fineNx, fineNy, fineNz;
	uint periodicMask;
	uint color;
	uint pad[3];
};

struct MetalInflowGPU {
	uint axis, i, j, k;
	float vel;
	int fluidSide;
	uint pad[2];
};

struct MetalSmallCellGPU {
	uint srcCell, numTargets;
	uint dstCell[6];
	float weight[6];
	float pad[2];
};

struct MetalPcgScalars {
	float rzOld, rzNew, pAp, alpha, beta, bNorm2, rNorm2, pad;
};

struct MetalDiagAccum {
	float maxTempK, maxVel, totalHrrW, totalFuelKgS, totalWallLossW, flameBaseMinZ, flameTipMaxZ;
	uint statusFlags;
};

inline uint cellIdx(uint i, uint j, uint k, uint nx, uint ny) { return (k * ny + j) * nx + i; }
inline uint faceXIdx(uint i, uint j, uint k, uint nx, uint ny) { return (k * ny + j) * (nx + 1) + i; }
inline uint faceYIdx(uint i, uint j, uint k, uint nx, uint ny) { return (k * (ny + 1) + j) * nx + i; }
inline uint faceZIdx(uint i, uint j, uint k, uint nx, uint ny) { return (k * ny + j) * nx + i; }

inline uint wrapOrClamp(int idx, uint dim, bool per) {
	if (per) {
		int n = int(dim);
		int r = idx % n;
		return uint(r < 0 ? r + n : r);
	}
	return uint(clamp(idx, 0, int(dim) - 1));
}

inline float smoothstep_f(float e0, float e1, float x) {
	if (x <= e0) return 0.0f;
	if (x >= e1) return 1.0f;
	float t = (x - e0) / (e1 - e0);
	return t * t * (3.0f - 2.0f * t);
}

inline float mcLimiter(float dl, float dr) {
	if (dl * dr <= 0.0f) return 0.0f;
	float sgn = (dl > 0.0f) ? 1.0f : -1.0f;
	float a = fabs(dl);
	float b = fabs(dr);
	return sgn * min(0.5f * (a + b), 2.0f * min(a, b));
}

inline float lookupLut(device const float* lut, uint row, float T) {
	float pos = clamp((T - kLutTMin) * kLutInvStep, 0.0f, float(kLutKnots - 1));
	uint idx = min(uint(pos), kLutKnots - 2);
	float f = pos - float(idx);
	uint base = row * kLutKnots + idx;
	return lut[base] * (1.0f - f) + lut[base + 1] * f;
}

// Lookup table row layout (total 33 rows x 381 floats):
//   rows 0..6:   h_k(T)     [J/kg]
//   rows 7..13:  cp_k(T)    [J/(kg*K)]
//   rows 14..20: D_{k,N2}(T,p0) [m^2/s]
//   rows 21..27: mu_k(T)    [Pa*s]
//   rows 28..34: k_k(T)     [W/(m*K)]
//   row 35:      ln(Kc3(T))
//   row 36:      ln(Kc4(T))
//   row 37:      qRadCO2(T) [W / (m^3 * X_CO2)] at p0, T_inf=300K
//   row 38:      qRadH2O(T) [W / (m^3 * X_H2O)] at p0, T_inf=300K

inline float invertEnthalpy(float targetH, thread const float Y[7], float guessT, device const float* lut) {
	float lo = 210.0f, hi = 3990.0f;
	float T = clamp(guessT, lo, hi);
	for (int it = 0; it < 16; ++it) {
		float h = 0.0f, cp = 0.0f;
		for (uint s = 0; s < kS; ++s) {
			h  += Y[s] * lookupLut(lut, s, T);
			cp += Y[s] * lookupLut(lut, 7 + s, T);
		}
		float err = h - targetH;
		if (err < 0.0f) lo = T; else hi = T;
		if (fabs(err) <= 1e-5f * max(1.0f, cp * T)) break;
		float nextT = (cp > 1.0f) ? (T - err / cp) : (0.5f * (lo + hi));
		if (!(nextT > lo && nextT < hi)) nextT = 0.5f * (lo + hi);
		if (fabs(nextT - T) <= 1e-4f) { T = nextT; break; }
		T = nextT;
	}
	return T;
}

inline float evalPhiCorrection(constant MetalSimUniforms& u, float phiLoc) {
	if (!isfinite(phiLoc) || phiLoc <= u.f1ClampLo - u.f1ClampTaper || phiLoc >= u.f1ClampHi + u.f1ClampTaper) {
		return 1.0f;
	}
	float phiEval = clamp(phiLoc, u.f1ClampLo, 2.25f);
	float logD = 0.0f;
	for (uint m = 0; m < 5; ++m) {
		float z = (phiEval - u.f1Center[m]) / u.f1Width[m];
		logD += u.f1Amp[m] * exp(-z * z);
	}
	float wLo = smoothstep_f(u.f1ClampLo - u.f1ClampTaper, u.f1ClampLo, phiLoc);
	float wHi = 1.0f - smoothstep_f(u.f1ClampHi, u.f1ClampHi + u.f1ClampTaper, phiLoc);
	return exp(clamp((wLo * wHi) * logD, -10.0f, 8.0f));
}

inline void evalRegPower(float C, float n, float eps, float cCut, thread float& val, thread float& dVal) {
	if (C <= cCut) { val = 0.0f; dVal = 0.0f; return; }
	float hi = 10.0f * cCut;
	float ramp = smoothstep_f(cCut, hi, C);
	float dRamp = 0.0f;
	if (C > cCut && C < hi) {
		float t = (C - cCut) / (hi - cCut);
		dRamp = 6.0f * t * (1.0f - t) / (hi - cCut);
	}
	float cReg = sqrt(C * C + eps * eps);
	float p = pow(cReg, n);
	float dP = n * (p / cReg) * (C / cReg);
	val = ramp * p;
	dVal = dRamp * p + ramp * dP;
}

inline bool solve4x4(thread float A[4][4], thread float b[4], thread float x[4]) {
	for (int col = 0; col < 4; ++col) {
		int piv = col;
		float maxA = fabs(A[col][col]);
		for (int row = col + 1; row < 4; ++row) {
			float v = fabs(A[row][col]);
			if (v > maxA) { maxA = v; piv = row; }
		}
		if (maxA <= 1e-28f || !isfinite(maxA)) return false;
		if (piv != col) {
			for (int k = col; k < 4; ++k) { float tmp = A[col][k]; A[col][k] = A[piv][k]; A[piv][k] = tmp; }
			float tb = b[col]; b[col] = b[piv]; b[piv] = tb;
		}
		float invD = 1.0f / A[col][col];
		for (int row = col + 1; row < 4; ++row) {
			float fac = A[row][col] * invD;
			for (int k = col + 1; k < 4; ++k) A[row][k] -= fac * A[col][k];
			b[row] -= fac * b[col];
		}
	}
	for (int row = 3; row >= 0; --row) {
		float sum = b[row];
		for (int k = row + 1; k < 4; ++k) sum -= A[row][k] * x[k];
		x[row] = sum / A[row][row];
		if (!isfinite(x[row])) return false;
	}
	return true;
}

// ---- Kernel 1: DTF sensor (pre-saturated core, separable X/Y/Z max-dilation, smooth + wall damp) ----

kernel void k_dtf_core(
	constant MetalSimUniforms& u [[buffer(0)]],
	device const float* alpha    [[buffer(1)]],
	device const float* omega1   [[buffer(2)]],
	device float* bufA           [[buffer(3)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= u.numCells) return;
	if (alpha[gid] <= 0.0f) { bufA[gid] = 0.0f; return; }
	bufA[gid] = min(1.0f, max(0.0f, omega1[gid]) * u.invOmega1Ref5);
}

kernel void k_dtf_dilate_axis(
	constant MetalSimUniforms& u [[buffer(0)]],
	constant uint& axis          [[buffer(1)]],
	device const float* src      [[buffer(2)]],
	device float* dst            [[buffer(3)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	int rad = int(u.dilateRadius);
	bool per = ((u.bcFlags >> axis) & 1u) != 0u;
	float mVal = 0.0f;
	for (int d = -rad; d <= rad; ++d) {
		uint ni = tid.x, nj = tid.y, nk = tid.z;
		if (axis == 0)      ni = wrapOrClamp(int(tid.x) + d, u.nx, per);
		else if (axis == 1) nj = wrapOrClamp(int(tid.y) + d, u.ny, per);
		else                nk = wrapOrClamp(int(tid.z) + d, u.nz, per);
		mVal = max(mVal, src[cellIdx(ni, nj, nk, u.nx, u.ny)]);
	}
	dst[cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny)] = mVal;
}

kernel void k_dtf_smooth_wall(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* solidDist [[buffer(2)]],
	device const float* dilBuf    [[buffer(3)]],
	device float* Fout            [[buffer(4)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	if (u.F0 <= 1.0001f || alpha[c] <= 0.0f) { Fout[c] = 1.0f; return; }
	if ((u.flags & 1u) == 0u) { Fout[c] = u.F0; return; }

	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;
	uint im = wrapOrClamp(int(tid.x) - 1, u.nx, perX);
	uint ip = wrapOrClamp(int(tid.x) + 1, u.nx, perX);
	uint jm = wrapOrClamp(int(tid.y) - 1, u.ny, perY);
	uint jp = wrapOrClamp(int(tid.y) + 1, u.ny, perY);
	uint km = wrapOrClamp(int(tid.z) - 1, u.nz, perZ);
	uint kp = wrapOrClamp(int(tid.z) + 1, u.nz, perZ);

	float om = (2.0f * dilBuf[c]
		+ dilBuf[cellIdx(im, tid.y, tid.z, u.nx, u.ny)] + dilBuf[cellIdx(ip, tid.y, tid.z, u.nx, u.ny)]
		+ dilBuf[cellIdx(tid.x, jm, tid.z, u.nx, u.ny)] + dilBuf[cellIdx(tid.x, jp, tid.z, u.nx, u.ny)]
		+ dilBuf[cellIdx(tid.x, tid.y, km, u.nx, u.ny)] + dilBuf[cellIdx(tid.x, tid.y, kp, u.nx, u.ny)]) * 0.125f;
	float wWall = (u.wallDampMaxM > u.wallDampMinM)
		? smoothstep_f(u.wallDampMinM, u.wallDampMaxM, solidDist[c])
		: 1.0f;
	float fRaw = 1.0f + (u.F0 - 1.0f) * om * wWall;
	Fout[c] = max(min(u.F0, u.wallThickFloor), fRaw);
}

// ---- Kernel 2: Precompute cell transport (rho, meanW, k_cond) and evaluate conservative diffusion RHS ----
// Cell-centered gather: each cell sums fluxes across its 6 faces (zero atomics, zero race conditions!)

kernel void k_diffusion_rhs(
	constant MetalSimUniforms& u   [[buffer(0)]],
	device const float* lut        [[buffer(1)]],
	device const float* alpha      [[buffer(2)]],
	device const float* thetaX     [[buffer(3)]],
	device const float* thetaY     [[buffer(4)]],
	device const float* thetaZ     [[buffer(5)]],
	device const uchar* inMaskX    [[buffer(6)]],
	device const uchar* inMaskY    [[buffer(7)]],
	device const uchar* inMaskZ    [[buffer(8)]],
	device const float* wallArea   [[buffer(9)]],
	device const float* wallDist   [[buffer(10)]],
	device const float* wallTempK  [[buffer(11)]],
	device const float* Ffield     [[buffer(12)]],
	device const float* Tfield     [[buffer(13)]],
	device const float* inRhoY     [[buffer(14)]], // packed [7 * numCells]
	device float* outRhsRY         [[buffer(15)]], // packed [7 * numCells]
	device float* outRhsH          [[buffer(16)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint N = u.numCells;
	float aC = alpha[c];
	if (aC <= 0.0f) {
		for (uint s = 0; s < kS; ++s) outRhsRY[s * N + c] = 0.0f;
		outRhsH[c] = 0.0f;
		return;
	}

	// Helper to load cell (rho, Y, X, meanW, kCond, D_k)
	float rhoC = 0.0f, YC[7], XC[7], DC[7];
	for (uint s = 0; s < kS; ++s) { float v = max(0.0f, inRhoY[s * N + c]); YC[s] = v; rhoC += v; }
	rhoC = max(1e-6f, rhoC);
	float invMeanWC = 0.0f;
	for (uint s = 0; s < kS; ++s) { YC[s] /= rhoC; invMeanWC += YC[s] * u.invW[s]; }
	float meanWC = 1.0f / max(1e-6f, invMeanWC);
	float TC = Tfield[c];
	float sumK1 = 0.0f, sumK2 = 0.0f;
	for (uint s = 0; s < kS; ++s) {
		XC[s] = YC[s] * u.invW[s] * meanWC;
		DC[s] = lookupLut(lut, 14 + s, TC);
		float ks = lookupLut(lut, 28 + s, TC);
		sumK1 += XC[s] * ks;
		sumK2 += XC[s] / max(1e-6f, ks);
	}
	float kC = 0.5f * (sumK1 + 1.0f / max(1e-6f, sumK2));
	float FC = Ffield[c];

	float rhsY[7] = { 0,0,0,0,0,0,0 };
	float rhsH = 0.0f;
	float effA = max(kSmallAlpha, aC);
	float scale = u.invDx / effA;

	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;

	// Loop over 6 neighbor faces (dir 0..5: -X, +X, -Y, +Y, -Z, +Z)
	for (int d = 0; d < 6; ++d) {
		uint ni = tid.x, nj = tid.y, nk = tid.z;
		float theta = 0.0f;
		uchar isIn = 0;
		bool valid = true;

		if (d == 0) {
			uint fi = faceXIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
			theta = thetaX[fi]; isIn = inMaskX[fi];
			if (tid.x > 0) ni = tid.x - 1; else if (perX) ni = u.nx - 1; else valid = false;
		} else if (d == 1) {
			uint fi = faceXIdx(tid.x + 1, tid.y, tid.z, u.nx, u.ny);
			theta = thetaX[fi]; isIn = inMaskX[fi];
			if (tid.x + 1 < u.nx) ni = tid.x + 1; else if (perX) ni = 0; else valid = false;
		} else if (d == 2) {
			uint fi = faceYIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
			theta = thetaY[fi]; isIn = inMaskY[fi];
			if (tid.y > 0) nj = tid.y - 1; else if (perY) nj = u.ny - 1; else valid = false;
		} else if (d == 3) {
			uint fi = faceYIdx(tid.x, tid.y + 1, tid.z, u.nx, u.ny);
			theta = thetaY[fi]; isIn = inMaskY[fi];
			if (tid.y + 1 < u.ny) nj = tid.y + 1; else if (perY) nj = 0; else valid = false;
		} else if (d == 4) {
			uint fi = faceZIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
			theta = thetaZ[fi]; isIn = inMaskZ[fi];
			if (tid.z > 0) nk = tid.z - 1; else if (perZ) nk = u.nz - 1; else valid = false;
		} else {
			uint fi = faceZIdx(tid.x, tid.y, tid.z + 1, u.nx, u.ny);
			theta = thetaZ[fi]; isIn = inMaskZ[fi];
			if (tid.z + 1 < u.nz) nk = tid.z + 1; else if (perZ) nk = 0; else valid = false;
		}

		if (!valid || theta <= 0.0f || isIn != 0) continue;
		uint nc = cellIdx(ni, nj, nk, u.nx, u.ny);
		if (alpha[nc] <= 0.0f) continue;

		float rhoN = 0.0f, YN[7], XN[7], DN[7];
		for (uint s = 0; s < kS; ++s) { float v = max(0.0f, inRhoY[s * N + nc]); YN[s] = v; rhoN += v; }
		rhoN = max(1e-6f, rhoN);
		float invMeanWN = 0.0f;
		for (uint s = 0; s < kS; ++s) { YN[s] /= rhoN; invMeanWN += YN[s] * u.invW[s]; }
		float meanWN = 1.0f / max(1e-6f, invMeanWN);
		float TN = Tfield[nc];
		float sK1 = 0.0f, sK2 = 0.0f;
		for (uint s = 0; s < kS; ++s) {
			XN[s] = YN[s] * u.invW[s] * meanWN;
			DN[s] = lookupLut(lut, 14 + s, TN);
			float ks = lookupLut(lut, 28 + s, TN);
			sK1 += XN[s] * ks;
			sK2 += XN[s] / max(1e-6f, ks);
		}
		float kN = 0.5f * (sK1 + 1.0f / max(1e-6f, sK2));

		float fFace = 0.5f * (FC + Ffield[nc]);
		float tFace = 0.5f * (TC + TN);
		float rhoF  = 0.5f * (rhoC + rhoN);
		float wBarF = 0.5f * (meanWC + meanWN);
		float kFace = 0.5f * (kC + kN);

		// Outward flux jOut (positive = leaving cell c toward neighbor nc)
		float jRaw[7];
		float sumJ = 0.0f;
		for (uint s = 0; s < kS; ++s) {
			float dF = 0.5f * (DC[s] + DN[s]);
			jRaw[s] = -fFace * rhoF * (u.W[s] / wBarF) * dF * ((XN[s] - XC[s]) * u.invDx);
			sumJ += jRaw[s];
		}
		float qSpH = 0.0f;
		float fScale = theta * scale;
		for (uint s = 0; s < kS; ++s) {
			float yF = 0.5f * (YC[s] + YN[s]);
			float jk = jRaw[s] - yF * sumJ;
			float hk = lookupLut(lut, s, tFace);
			qSpH += hk * jk;
			rhsY[s] -= jk * fScale;
		}
		float qCond = -fFace * kFace * ((TN - TC) * u.invDx);
		rhsH -= (qCond + qSpH) * fScale;
	}

	// Cut-wall isothermal heat loss
	float wArea = wallArea[c];
	if (wArea > 0.0f) {
		float dP = max(0.25f * u.dx, wallDist[c]);
		float qLossW = kC * (TC - wallTempK[c]) * wArea / dP;
		float effV = effA * (u.dx * u.dx * u.dx);
		rhsH -= qLossW / effV;
	}

	for (uint s = 0; s < kS; ++s) outRhsRY[s * N + c] = rhsY[s];
	outRhsH[c] = rhsH;
}

kernel void k_rkc_stage1(
	constant MetalSimUniforms& u       [[buffer(0)]],
	constant MetalRkcStageParams& st   [[buffer(1)]],
	device const float* lut            [[buffer(2)]],
	device const float* alpha          [[buffer(3)]],
	device const float* ry0            [[buffer(4)]],
	device const float* h0             [[buffer(5)]],
	device const float* t0             [[buffer(6)]],
	device const float* f0RY           [[buffer(7)]],
	device const float* f0H            [[buffer(8)]],
	device float* ryJm1                [[buffer(9)]],
	device float* hJm1                 [[buffer(10)]],
	device float* ryJm2                [[buffer(11)]],
	device float* hJm2                 [[buffer(12)]],
	device float* tStageOut            [[buffer(13)]],
	uint gid [[thread_position_in_grid]])
{
	uint N = u.numCells;
	if (gid >= N) return;
	float rho = 0.0f, Y[7];
	for (uint s = 0; s < kS; ++s) {
		uint idx = s * N + gid;
		ryJm2[idx] = ry0[idx];
		float v = ry0[idx] + st.muTildeDt * f0RY[idx];
		ryJm1[idx] = v;
		float vp = max(0.0f, v);
		Y[s] = vp;
		rho += vp;
	}
	hJm2[gid] = h0[gid];
	float hNew = h0[gid] + st.muTildeDt * f0H[gid];
	hJm1[gid] = hNew;
	if (alpha[gid] > 0.0f && rho > 1e-6f) {
		float invR = 1.0f / rho;
		for (uint s = 0; s < kS; ++s) Y[s] *= invR;
		tStageOut[gid] = invertEnthalpy(hNew * invR, Y, t0[gid], lut);
	} else {
		tStageOut[gid] = t0[gid];
	}
}

kernel void k_rkc_stage_j(
	constant MetalSimUniforms& u       [[buffer(0)]],
	constant MetalRkcStageParams& st   [[buffer(1)]],
	device const float* lut            [[buffer(2)]],
	device const float* alpha          [[buffer(3)]],
	device const float* ry0            [[buffer(4)]],
	device const float* h0             [[buffer(5)]],
	device const float* ryJm1          [[buffer(6)]],
	device const float* hJm1           [[buffer(7)]],
	device const float* ryJm2          [[buffer(8)]],
	device const float* hJm2           [[buffer(9)]],
	device const float* f0RY           [[buffer(10)]],
	device const float* f0H            [[buffer(11)]],
	device const float* fCurRY         [[buffer(12)]],
	device const float* fCurH          [[buffer(13)]],
	device float* ryOut                [[buffer(14)]],
	device float* hOut                 [[buffer(15)]],
	device float* tStage               [[buffer(16)]],
	uint gid [[thread_position_in_grid]])
{
	uint N = u.numCells;
	if (gid >= N) return;
	float rho = 0.0f, Y[7];
	for (uint s = 0; s < kS; ++s) {
		uint idx = s * N + gid;
		float v = st.c0 * ry0[idx] + st.mu * ryJm1[idx] + st.nu * ryJm2[idx]
			+ st.muTildeDt * fCurRY[idx] + st.gammaTildeDt * f0RY[idx];
		ryOut[idx] = v;
		float vp = max(0.0f, v);
		Y[s] = vp;
		rho += vp;
	}
	float hNew = st.c0 * h0[gid] + st.mu * hJm1[gid] + st.nu * hJm2[gid]
		+ st.muTildeDt * fCurH[gid] + st.gammaTildeDt * f0H[gid];
	hOut[gid] = hNew;
	if (alpha[gid] > 0.0f && rho > 1e-6f) {
		float invR = 1.0f / rho;
		for (uint s = 0; s < kS; ++s) Y[s] *= invR;
		tStage[gid] = invertEnthalpy(hNew * invR, Y, tStage[gid], lut);
	}
}

// ---- Kernel 3: Fixed-substep 4x4 extent-space stiff chemistry + HITEMP radiation + dilatation ----

kernel void k_chemistry_and_div(
	constant MetalSimUniforms& u [[buffer(0)]],
	device const float* lut      [[buffer(1)]],
	device const float* alpha    [[buffer(2)]],
	device const float* Ffield   [[buffer(3)]],
	device float* rhoY           [[buffer(4)]],
	device float* Hfield         [[buffer(5)]],
	device float* Tfield         [[buffer(6)]],
	device float* omega1Out      [[buffer(7)]],
	device float* cellRhoOut     [[buffer(8)]],
	device float* cellDivOut     [[buffer(9)]],
	device float* cellMuOut      [[buffer(10)]],
	device float* cellHrrOut     [[buffer(11)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint N = u.numCells;
	if (alpha[c] <= 0.0f) {
		omega1Out[c] = 0.0f;
		cellRhoOut[c] = u.rhoAmb;
		cellDivOut[c] = 0.0f;
		cellMuOut[c] = 1.8e-5f;
		cellHrrOut[c] = 0.0f;
		return;
	}

	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;
	uint im = wrapOrClamp(int(tid.x) - 1, u.nx, perX);
	uint ip = wrapOrClamp(int(tid.x) + 1, u.nx, perX);
	uint jm = wrapOrClamp(int(tid.y) - 1, u.ny, perY);
	uint jp = wrapOrClamp(int(tid.y) + 1, u.ny, perY);
	uint km = wrapOrClamp(int(tid.z) - 1, u.nz, perZ);
	uint kp = wrapOrClamp(int(tid.z) + 1, u.nz, perZ);

	auto loadYF_YO = [&](uint idx, thread float& yf, thread float& yo) {
		float r = 0.0f;
		for (uint s = 0; s < kS; ++s) r += max(0.0f, rhoY[s * N + idx]);
		if (r > 1e-6f) {
			yf = max(0.0f, rhoY[0 * N + idx]) / r;
			yo = max(0.0f, rhoY[1 * N + idx]) / r;
		} else { yf = 0.0f; yo = 0.0f; }
	};

	float yfXm, yoXm, yfXp, yoXp, yfYm, yoYm, yfYp, yoYp, yfZm, yoZm, yfZp, yoZp;
	loadYF_YO(cellIdx(im, tid.y, tid.z, u.nx, u.ny), yfXm, yoXm);
	loadYF_YO(cellIdx(ip, tid.y, tid.z, u.nx, u.ny), yfXp, yoXp);
	loadYF_YO(cellIdx(tid.x, jm, tid.z, u.nx, u.ny), yfYm, yoYm);
	loadYF_YO(cellIdx(tid.x, jp, tid.z, u.nx, u.ny), yfYp, yoYp);
	loadYF_YO(cellIdx(tid.x, tid.y, km, u.nx, u.ny), yfZm, yoZm);
	loadYF_YO(cellIdx(tid.x, tid.y, kp, u.nx, u.ny), yfZp, yoZp);

	float gxF = (yfXp - yfXm) * (0.5f * u.invDx);
	float gyF = (yfYp - yfYm) * (0.5f * u.invDx);
	float gzF = (yfZp - yfZm) * (0.5f * u.invDx);
	float gxO = (yoXp - yoXm) * (0.5f * u.invDx);
	float gyO = (yoYp - yoYm) * (0.5f * u.invDx);
	float gzO = (yoZp - yoZm) * (0.5f * u.invDx);
	float dotFO = gxF * gxO + gyF * gyO + gzF * gzO;
	float nF2 = gxF * gxF + gyF * gyF + gzF * gzF;
	float nO2 = gxO * gxO + gyO * gyO + gzO * gzO;
	float wPremixed = 0.5f * (1.0f + dotFO / sqrt(nF2 * nO2 + 1e-32f));

	float rho = 0.0f, Y[7], YBefore[7];
	for (uint s = 0; s < kS; ++s) { float v = max(0.0f, rhoY[s * N + c]); Y[s] = v; rho += v; }
	rho = max(1e-6f, rho);
	for (uint s = 0; s < kS; ++s) { Y[s] /= rho; YBefore[s] = Y[s]; }

	float hCell = Hfield[c] / rho;
	float T = invertEnthalpy(hCell, Y, Tfield[c], lut);

	// Optically thin 2-T HITEMP radiation (CO2 + H2O)
	if ((u.flags & 2u) != 0u && T > u.ambientTempK) {
		float invWBar = 0.0f;
		for (uint s = 0; s < kS; ++s) invWBar += Y[s] * u.invW[s];
		float wBar = 1.0f / max(1e-6f, invWBar);
		float xCO2 = Y[3] * u.invW[3] * wBar;
		float xH2O = Y[4] * u.invW[4] * wBar;
		float qRad = max(0.0f, xCO2 * lookupLut(lut, 37, T) + xH2O * lookupLut(lut, 38, T));
		float hNew = Hfield[c] - u.dt * qRad;
		Hfield[c] = hNew;
		hCell = hNew / rho;
		T = invertEnthalpy(hCell, Y, T, lut);
	}

	// Bilger local equivalence ratio phi_local
	float nC = u.nC_fuel, nH = u.nH_fuel;
	float zC = Y[0] * (nC * 12.0107f * u.invW[0]) + Y[3] * (12.0107f * u.invW[3]) + Y[5] * (12.0107f * u.invW[5]);
	float zH = Y[0] * (nH * 1.00794f * u.invW[0]) + Y[4] * (2.01588f * u.invW[4]) + Y[6];
	float zO = Y[1] + Y[3] * (31.9988f * u.invW[3]) + Y[4] * (15.9994f * u.invW[4]) + Y[5] * (15.9994f * u.invW[5]);
	float betaAir = -0.2329172f / 15.9994f;
	float betaFuel = 2.0f * (nC * 12.0107f * u.invW[0]) / 12.0107f + 0.5f * (nH * 1.00794f * u.invW[0]) / 1.00794f;
	float betaVal = 2.0f * zC / 12.0107f + 0.5f * zH / 1.00794f - zO / 15.9994f;
	float Z = clamp((betaVal - betaAir) / (betaFuel - betaAir), 0.0f, 0.999999f);
	float phiLoc = (Z / max(1e-9f, 1.0f - Z)) * ((1.0f - u.zStoich) / max(1e-9f, u.zStoich));

	// Fixed-substep 4x4 extent-space linearly-implicit chemistry
	float invF = 1.0f / max(1.0f, Ffield[c]);
	float dtSub = u.dt / float(max(1u, u.chemSubsteps));

	// Stoichiometry nu[4][7]
	float nu[4][7] = {
		{ -1.0f, -0.5f * nC, 0.0f, 0.0f, 0.0f, nC, 0.5f * nH },
		{ -1.0f, 0.0f, 0.0f, 0.0f, -nC, nC, nC + 0.5f * nH },
		{ 0.0f, -0.5f, 0.0f, 0.0f, 1.0f, 0.0f, -1.0f },
		{ 0.0f, 0.0f, 0.0f, 1.0f, -1.0f, -1.0f, 1.0f }
	};

	float f1Base = evalPhiCorrection(u, phiLoc);
	float f1Eff = 1.0f + wPremixed * (f1Base - 1.0f);

	for (uint sub = 0; sub < u.chemSubsteps; ++sub) {
		float invWBar = 0.0f;
		for (uint s = 0; s < kS; ++s) invWBar += Y[s] * u.invW[s];
		float wBar = 1.0f / max(1e-6f, invWBar);
		float rhoNow = (u.pressurePa * wBar) / (kRu * T);
		float C[7];
		for (uint s = 0; s < kS; ++s) C[s] = max(0.0f, rhoNow * Y[s] * u.invW[s]);

		float invRT = 1.0f / (kRu * clamp(T, 250.0f, 4500.0f));
		float r[4];
		float drdC[4][7];
		for (int rr = 0; rr < 4; ++rr) for (uint s = 0; s < kS; ++s) drdC[rr][s] = 0.0f;

		// Step 1 (fp32 regularized fractional orders)
		{
			float kf1 = f1Eff * u.A1 * exp(-u.Ea1 * invRT);
			float pF, dPF, pO, dPO;
			evalRegPower(C[0], u.nFuel1, 1e-6f, 1e-7f, pF, dPF);
			evalRegPower(C[1], u.nO2_1,  1e-6f, 1e-7f, pO, dPO);
			r[0] = kf1 * pF * pO;
			drdC[0][0] = kf1 * dPF * pO;
			drdC[0][1] = kf1 * pF * dPO;
		}
		// Step 2 (exact integer orders 1, 1)
		{
			float kf2 = f1Eff * u.A2 * exp(-u.Ea2 * invRT);
			r[1] = kf2 * C[0] * C[4];
			drdC[1][0] = kf2 * C[4];
			drdC[1][4] = kf2 * C[0];
		}
		// Step 3 (FTZ-safe hypot(C_O2, 1e-18f))
		{
			float kf3 = u.A3 * exp(-u.Ea3 * invRT);
			float invKc3 = exp(-lookupLut(lut, 35, T));
			float cO2Reg = sqrt(C[1] * C[1] + 1e-36f);
			float sqO2 = sqrt(cO2Reg);
			r[2] = kf3 * (C[6] * C[1] - C[4] * sqO2 * invKc3);
			drdC[2][6] = kf3 * C[1];
			drdC[2][1] = kf3 * (C[6] - C[4] * invKc3 * (0.5f * C[1] / (cO2Reg * sqO2)));
			drdC[2][4] = -kf3 * sqO2 * invKc3;
		}
		// Step 4 (exact integer orders 1,1,1,1)
		{
			float kf4 = u.A4 * exp(-u.Ea4 * invRT);
			float invKc4 = exp(-lookupLut(lut, 36, T));
			r[3] = kf4 * (C[5] * C[4] - C[3] * C[6] * invKc4);
			drdC[3][5] =  kf4 * C[4];
			drdC[3][4] =  kf4 * C[5];
			drdC[3][3] = -kf4 * C[6] * invKc4;
			drdC[3][6] = -kf4 * C[3] * invKc4;
		}

		float maxRate = max(max(fabs(r[0]), fabs(r[1])), max(fabs(r[2]), fabs(r[3])));
		if (maxRate < 1e-18f) break;

		float A[4][4], rhs[4], dXi[4];
		for (int i = 0; i < 4; ++i) {
			rhs[i] = dtSub * invF * r[i];
			for (int j = 0; j < 4; ++j) {
				float Jij = 0.0f;
				for (uint s = 0; s < kS; ++s) Jij += drdC[i][s] * nu[j][s];
				A[i][j] = ((i == j) ? 1.0f : 0.0f) - dtSub * invF * Jij;
			}
		}
		if (!solve4x4(A, rhs, dXi)) break;

		// Positivity-preserving line search on molar extents dXi
		float scale = 1.0f;
		for (int it = 0; it < 20; ++it) {
			bool neg = false;
			for (uint s = 0; s < kS; ++s) {
				float dC = 0.0f;
				for (int j = 0; j < 4; ++j) dC += nu[j][s] * (scale * dXi[j]);
				if (C[s] + dC < -1e-22f) { neg = true; break; }
			}
			if (!neg) break;
			scale *= 0.5f;
		}
		float ySum = 0.0f;
		for (uint s = 0; s < kS; ++s) {
			float dC = 0.0f;
			for (int j = 0; j < 4; ++j) dC += nu[j][s] * (scale * dXi[j]);
			float cNew = max(0.0f, C[s] + dC);
			Y[s] = max(0.0f, cNew * u.W[s] / rhoNow);
			ySum += Y[s];
		}
		if (ySum > 0.0f) {
			float invSum = 1.0f / ySum;
			for (uint s = 0; s < kS; ++s) Y[s] *= invSum;
		}
		T = invertEnthalpy(hCell, Y, T, lut);
	}

	float dFuel = max(0.0f, (YBefore[0] - Y[0]) * rho);
	omega1Out[c] = (dFuel * u.invW[0]) / u.dt;

	float dhForm = 0.0f;
	for (uint s = 0; s < kS; ++s) dhForm -= (Y[s] - YBefore[s]) * u.hf300[s];
	cellHrrOut[c] = max(0.0f, rho * dhForm / u.dt);

	float invWBar = 0.0f;
	for (uint s = 0; s < kS; ++s) {
		rhoY[s * N + c] = rho * Y[s];
		invWBar += Y[s] * u.invW[s];
	}
	float wBar = 1.0f / max(1e-6f, invWBar);
	float rhoEos = (u.pressurePa * wBar) / (kRu * T);
	Tfield[c] = T;
	cellRhoOut[c] = rhoEos;
	cellDivOut[c] = (rho / max(1e-6f, rhoEos) - 1.0f) / u.dt;

	// Mixture viscosity (mole-weighted fast smooth approximation matching Wilke within ~2%)
	float muSum = 0.0f;
	for (uint s = 0; s < kS; ++s) muSum += (Y[s] * u.invW[s] * wBar) * lookupLut(lut, 21 + s, T);
	cellMuOut[c] = max(1e-6f, muSum);
}

)MSL";
		static const char* kPremixedMetalShaderPart2 = R"MSL(
// ---- Kernel 4: Staggered MAC Momentum Predictor (X, Y, Z) ----

kernel void k_momentum_x(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaX    [[buffer(2)]],
	device const uchar* inMaskX   [[buffer(3)]],
	device const float* wallArea  [[buffer(4)]],
	device const float* wallDist  [[buffer(5)]],
	device const float* cellRho   [[buffer(6)]],
	device const float* cellMu    [[buffer(7)]],
	device const float* uX        [[buffer(8)]],
	device const float* uY        [[buffer(9)]],
	device const float* uZ        [[buffer(10)]],
	device float* uXStar          [[buffer(11)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x > u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint fi = faceXIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uXStar[fi] = uX[fi];
	if (inMaskX[fi] != 0 || thetaX[fi] <= 0.0f) return;
	bool perX = (u.bcFlags & 1u) != 0u;
	if ((tid.x == 0 || tid.x == u.nx) && !perX) {
		float uC = uX[fi];
		if (tid.x == 0 && (u.bcOpenMask & 1u) != 0u) {
			if (uC > 0.0f) uXStar[fi] = uC / (1.0f + u.dt * uC * u.invDx);
			else if (uC < 0.0f) {
				float uR = uX[faceXIdx(1, tid.y, tid.z, u.nx, u.ny)];
				uXStar[fi] = uC - u.dt * uC * (uR - uC) * u.invDx;
			}
		} else if (tid.x == u.nx && (u.bcOpenMask & 2u) != 0u) {
			if (uC < 0.0f) uXStar[fi] = uC / (1.0f + u.dt * (-uC) * u.invDx);
			else if (uC > 0.0f) {
				float uL = uX[faceXIdx(u.nx - 1, tid.y, tid.z, u.nx, u.ny)];
				uXStar[fi] = uC - u.dt * uC * (uC - uL) * u.invDx;
			}
		}
		return;
	}
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;

	uint cLi = (tid.x == 0) ? (u.nx - 1) : (tid.x - 1);
	uint cRi = (tid.x == u.nx) ? 0 : tid.x;
	uint cL = cellIdx(cLi, tid.y, tid.z, u.nx, u.ny);
	uint cR = cellIdx(cRi, tid.y, tid.z, u.nx, u.ny);
	float rhoF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
	float muF  = 0.5f * (cellMu[cL] + cellMu[cR]);

	uint iM = (tid.x > 0) ? (tid.x - 1) : (u.nx - 1);
	uint iP = (tid.x < u.nx) ? (tid.x + 1) : 1;
	uint jm = wrapOrClamp(int(tid.y) - 1, u.ny, perY);
	uint jp = wrapOrClamp(int(tid.y) + 1, u.ny, perY);
	uint km = wrapOrClamp(int(tid.z) - 1, u.nz, perZ);
	uint kp = wrapOrClamp(int(tid.z) + 1, u.nz, perZ);

	float uC = uX[fi];
	uint fL = faceXIdx(iM, tid.y, tid.z, u.nx, u.ny);
	uint fR = faceXIdx(iP, tid.y, tid.z, u.nx, u.ny);
	uint fD = faceXIdx(tid.x, jm, tid.z, u.nx, u.ny);
	uint fU = faceXIdx(tid.x, jp, tid.z, u.nx, u.ny);
	uint fB = faceXIdx(tid.x, tid.y, km, u.nx, u.ny);
	uint fT = faceXIdx(tid.x, tid.y, kp, u.nx, u.ny);
	float uL = (thetaX[fL] > 0.0f) ? uX[fL] : uC;
	float uR = (thetaX[fR] > 0.0f) ? uX[fR] : uC;
	float uD = (thetaX[fD] > 0.0f) ? uX[fD] : uC;
	float uU = (thetaX[fU] > 0.0f) ? uX[fU] : uC;
	float uB = (thetaX[fB] > 0.0f) ? uX[fB] : uC;
	float uT = (thetaX[fT] > 0.0f) ? uX[fT] : uC;

	float vAtX = 0.25f * (
		uY[faceYIdx(cLi, tid.y, tid.z, u.nx, u.ny)] + uY[faceYIdx(cLi, tid.y + 1, tid.z, u.nx, u.ny)] +
		uY[faceYIdx(cRi, tid.y, tid.z, u.nx, u.ny)] + uY[faceYIdx(cRi, tid.y + 1, tid.z, u.nx, u.ny)]);
	float wAtX = 0.25f * (
		uZ[faceZIdx(cLi, tid.y, tid.z, u.nx, u.ny)] + uZ[faceZIdx(cLi, tid.y, tid.z + 1, u.nx, u.ny)] +
		uZ[faceZIdx(cRi, tid.y, tid.z, u.nx, u.ny)] + uZ[faceZIdx(cRi, tid.y, tid.z + 1, u.nx, u.ny)]);

	float advX = (uC >= 0.0f) ? uC * (uC - uL) * u.invDx : uC * (uR - uC) * u.invDx;
	float advY = (vAtX >= 0.0f) ? vAtX * (uC - uD) * u.invDx : vAtX * (uU - uC) * u.invDx;
	float advZ = (wAtX >= 0.0f) ? wAtX * (uC - uB) * u.invDx : wAtX * (uT - uC) * u.invDx;
	float nuF  = muF / rhoF;
	float lapOff = (uL + uR + uD + uU + uB + uT) * u.invDx2;
	float buoy = ((rhoF - u.rhoAmb) / rhoF) * u.gravX;

	float damp = 0.0f;
	float wA = 0.5f * (wallArea[cL] + wallArea[cR]);
	if (wA > 0.0f) {
		float dP = max(0.25f * u.dx, 0.5f * (wallDist[cL] + wallDist[cR]));
		float effA = max(kSmallAlpha, 0.5f * (alpha[cL] + alpha[cR]));
		damp = (muF * wA) / (rhoF * effA * (u.dx * u.dx * u.dx) * dP);
	}
	uXStar[fi] = (uC + u.dt * (-(advX + advY + advZ) + nuF * lapOff + buoy)) / (1.0f + u.dt * (6.0f * nuF * u.invDx2 + damp));
}

kernel void k_momentum_y(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaY    [[buffer(2)]],
	device const uchar* inMaskY   [[buffer(3)]],
	device const float* wallArea  [[buffer(4)]],
	device const float* wallDist  [[buffer(5)]],
	device const float* cellRho   [[buffer(6)]],
	device const float* cellMu    [[buffer(7)]],
	device const float* uX        [[buffer(8)]],
	device const float* uY        [[buffer(9)]],
	device const float* uZ        [[buffer(10)]],
	device float* uYStar          [[buffer(11)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y > u.ny || tid.z >= u.nz) return;
	uint fi = faceYIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uYStar[fi] = uY[fi];
	if (inMaskY[fi] != 0 || thetaY[fi] <= 0.0f) return;
	bool perY = (u.bcFlags & 2u) != 0u;
	if ((tid.y == 0 || tid.y == u.ny) && !perY) {
		float vC = uY[fi];
		if (tid.y == 0 && (u.bcOpenMask & 4u) != 0u) {
			if (vC > 0.0f) uYStar[fi] = vC / (1.0f + u.dt * vC * u.invDx);
			else if (vC < 0.0f) {
				float vU = uY[faceYIdx(tid.x, 1, tid.z, u.nx, u.ny)];
				uYStar[fi] = vC - u.dt * vC * (vU - vC) * u.invDx;
			}
		} else if (tid.y == u.ny && (u.bcOpenMask & 8u) != 0u) {
			if (vC < 0.0f) uYStar[fi] = vC / (1.0f + u.dt * (-vC) * u.invDx);
			else if (vC > 0.0f) {
				float vD = uY[faceYIdx(tid.x, u.ny - 1, tid.z, u.nx, u.ny)];
				uYStar[fi] = vC - u.dt * vC * (vC - vD) * u.invDx;
			}
		}
		return;
	}
	bool perX = (u.bcFlags & 1u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;

	uint cLj = (tid.y == 0) ? (u.ny - 1) : (tid.y - 1);
	uint cRj = (tid.y == u.ny) ? 0 : tid.y;
	uint cL = cellIdx(tid.x, cLj, tid.z, u.nx, u.ny);
	uint cR = cellIdx(tid.x, cRj, tid.z, u.nx, u.ny);
	float rhoF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
	float muF  = 0.5f * (cellMu[cL] + cellMu[cR]);

	uint im = wrapOrClamp(int(tid.x) - 1, u.nx, perX);
	uint ip = wrapOrClamp(int(tid.x) + 1, u.nx, perX);
	uint jM = (tid.y > 0) ? (tid.y - 1) : (u.ny - 1);
	uint jP = (tid.y < u.ny) ? (tid.y + 1) : 1;
	uint km = wrapOrClamp(int(tid.z) - 1, u.nz, perZ);
	uint kp = wrapOrClamp(int(tid.z) + 1, u.nz, perZ);

	float vC = uY[fi];
	uint fL = faceYIdx(im, tid.y, tid.z, u.nx, u.ny);
	uint fR = faceYIdx(ip, tid.y, tid.z, u.nx, u.ny);
	uint fD = faceYIdx(tid.x, jM, tid.z, u.nx, u.ny);
	uint fU = faceYIdx(tid.x, jP, tid.z, u.nx, u.ny);
	uint fB = faceYIdx(tid.x, tid.y, km, u.nx, u.ny);
	uint fT = faceYIdx(tid.x, tid.y, kp, u.nx, u.ny);
	float vL = (thetaY[fL] > 0.0f) ? uY[fL] : vC;
	float vR = (thetaY[fR] > 0.0f) ? uY[fR] : vC;
	float vD = (thetaY[fD] > 0.0f) ? uY[fD] : vC;
	float vU = (thetaY[fU] > 0.0f) ? uY[fU] : vC;
	float vB = (thetaY[fB] > 0.0f) ? uY[fB] : vC;
	float vT = (thetaY[fT] > 0.0f) ? uY[fT] : vC;

	float uAtY = 0.25f * (
		uX[faceXIdx(tid.x, cLj, tid.z, u.nx, u.ny)] + uX[faceXIdx(tid.x + 1, cLj, tid.z, u.nx, u.ny)] +
		uX[faceXIdx(tid.x, cRj, tid.z, u.nx, u.ny)] + uX[faceXIdx(tid.x + 1, cRj, tid.z, u.nx, u.ny)]);
	float wAtY = 0.25f * (
		uZ[faceZIdx(tid.x, cLj, tid.z, u.nx, u.ny)] + uZ[faceZIdx(tid.x, cLj, tid.z + 1, u.nx, u.ny)] +
		uZ[faceZIdx(tid.x, cRj, tid.z, u.nx, u.ny)] + uZ[faceZIdx(tid.x, cRj, tid.z + 1, u.nx, u.ny)]);

	float advX = (uAtY >= 0.0f) ? uAtY * (vC - vL) * u.invDx : uAtY * (vR - vC) * u.invDx;
	float advY = (vC >= 0.0f) ? vC * (vC - vD) * u.invDx : vC * (vU - vC) * u.invDx;
	float advZ = (wAtY >= 0.0f) ? wAtY * (vC - vB) * u.invDx : wAtY * (vT - vC) * u.invDx;
	float nuF  = muF / rhoF;
	float lapOff = (vL + vR + vD + vU + vB + vT) * u.invDx2;
	float buoy = ((rhoF - u.rhoAmb) / rhoF) * u.gravY;

	float damp = 0.0f;
	float wA = 0.5f * (wallArea[cL] + wallArea[cR]);
	if (wA > 0.0f) {
		float dP = max(0.25f * u.dx, 0.5f * (wallDist[cL] + wallDist[cR]));
		float effA = max(kSmallAlpha, 0.5f * (alpha[cL] + alpha[cR]));
		damp = (muF * wA) / (rhoF * effA * (u.dx * u.dx * u.dx) * dP);
	}
	uYStar[fi] = (vC + u.dt * (-(advX + advY + advZ) + nuF * lapOff + buoy)) / (1.0f + u.dt * (6.0f * nuF * u.invDx2 + damp));
}

kernel void k_momentum_z(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaZ    [[buffer(2)]],
	device const uchar* inMaskZ   [[buffer(3)]],
	device const float* wallArea  [[buffer(4)]],
	device const float* wallDist  [[buffer(5)]],
	device const float* cellRho   [[buffer(6)]],
	device const float* cellMu    [[buffer(7)]],
	device const float* uX        [[buffer(8)]],
	device const float* uY        [[buffer(9)]],
	device const float* uZ        [[buffer(10)]],
	device float* uZStar          [[buffer(11)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z > u.nz) return;
	uint fi = faceZIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uZStar[fi] = uZ[fi];
	if (inMaskZ[fi] != 0 || thetaZ[fi] <= 0.0f) return;
	bool perZ = (u.bcFlags & 4u) != 0u;
	if ((tid.z == 0 || tid.z == u.nz) && !perZ) {
		float wC = uZ[fi];
		if (tid.z == 0 && (u.bcOpenMask & 16u) != 0u) {
			if (wC > 0.0f) uZStar[fi] = wC / (1.0f + u.dt * wC * u.invDx);
			else if (wC < 0.0f) {
				float wT = uZ[faceZIdx(tid.x, tid.y, 1, u.nx, u.ny)];
				uZStar[fi] = wC - u.dt * wC * (wT - wC) * u.invDx;
			}
		} else if (tid.z == u.nz && (u.bcOpenMask & 32u) != 0u) {
			if (wC < 0.0f) uZStar[fi] = wC / (1.0f + u.dt * (-wC) * u.invDx);
			else if (wC > 0.0f) {
				float wB = uZ[faceZIdx(tid.x, tid.y, u.nz - 1, u.nx, u.ny)];
				uZStar[fi] = wC - u.dt * wC * (wC - wB) * u.invDx;
			}
		}
		return;
	}
	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;

	uint cLk = (tid.z == 0) ? (u.nz - 1) : (tid.z - 1);
	uint cRk = (tid.z == u.nz) ? 0 : tid.z;
	uint cL = cellIdx(tid.x, tid.y, cLk, u.nx, u.ny);
	uint cR = cellIdx(tid.x, tid.y, cRk, u.nx, u.ny);
	float rhoF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
	float muF  = 0.5f * (cellMu[cL] + cellMu[cR]);

	uint im = wrapOrClamp(int(tid.x) - 1, u.nx, perX);
	uint ip = wrapOrClamp(int(tid.x) + 1, u.nx, perX);
	uint jm = wrapOrClamp(int(tid.y) - 1, u.ny, perY);
	uint jp = wrapOrClamp(int(tid.y) + 1, u.ny, perY);
	uint kM = (tid.z > 0) ? (tid.z - 1) : (u.nz - 1);
	uint kP = (tid.z < u.nz) ? (tid.z + 1) : 1;

	float wC = uZ[fi];
	uint fL = faceZIdx(im, tid.y, tid.z, u.nx, u.ny);
	uint fR = faceZIdx(ip, tid.y, tid.z, u.nx, u.ny);
	uint fD = faceZIdx(tid.x, jm, tid.z, u.nx, u.ny);
	uint fU = faceZIdx(tid.x, jp, tid.z, u.nx, u.ny);
	uint fB = faceZIdx(tid.x, tid.y, kM, u.nx, u.ny);
	uint fT = faceZIdx(tid.x, tid.y, kP, u.nx, u.ny);
	float wL = (thetaZ[fL] > 0.0f) ? uZ[fL] : wC;
	float wR = (thetaZ[fR] > 0.0f) ? uZ[fR] : wC;
	float wD = (thetaZ[fD] > 0.0f) ? uZ[fD] : wC;
	float wU = (thetaZ[fU] > 0.0f) ? uZ[fU] : wC;
	float wB = (thetaZ[fB] > 0.0f) ? uZ[fB] : wC;
	float wT = (thetaZ[fT] > 0.0f) ? uZ[fT] : wC;

	float uAtZ = 0.25f * (
		uX[faceXIdx(tid.x, tid.y, cLk, u.nx, u.ny)] + uX[faceXIdx(tid.x + 1, tid.y, cLk, u.nx, u.ny)] +
		uX[faceXIdx(tid.x, tid.y, cRk, u.nx, u.ny)] + uX[faceXIdx(tid.x + 1, tid.y, cRk, u.nx, u.ny)]);
	float vAtZ = 0.25f * (
		uY[faceYIdx(tid.x, tid.y, cLk, u.nx, u.ny)] + uY[faceYIdx(tid.x, tid.y + 1, cLk, u.nx, u.ny)] +
		uY[faceYIdx(tid.x, tid.y, cRk, u.nx, u.ny)] + uY[faceYIdx(tid.x, tid.y + 1, cRk, u.nx, u.ny)]);

	float advX = (uAtZ >= 0.0f) ? uAtZ * (wC - wL) * u.invDx : uAtZ * (wR - wC) * u.invDx;
	float advY = (vAtZ >= 0.0f) ? vAtZ * (wC - wD) * u.invDx : vAtZ * (wU - wC) * u.invDx;
	float advZ = (wC >= 0.0f) ? wC * (wC - wB) * u.invDx : wC * (wT - wC) * u.invDx;
	float nuF  = muF / rhoF;
	float lapOff = (wL + wR + wD + wU + wB + wT) * u.invDx2;
	float buoy = ((rhoF - u.rhoAmb) / rhoF) * u.gravZ;

	float damp = 0.0f;
	float wA = 0.5f * (wallArea[cL] + wallArea[cR]);
	if (wA > 0.0f) {
		float dP = max(0.25f * u.dx, 0.5f * (wallDist[cL] + wallDist[cR]));
		float effA = max(kSmallAlpha, 0.5f * (alpha[cL] + alpha[cR]));
		damp = (muF * wA) / (rhoF * effA * (u.dx * u.dx * u.dx) * dP);
	}
	uZStar[fi] = (wC + u.dt * (-(advX + advY + advZ) + nuF * lapOff + buoy)) / (1.0f + u.dt * (6.0f * nuF * u.invDx2 + damp));
}

kernel void k_stamp_inflows(
	constant MetalSimUniforms& u      [[buffer(0)]],
	device const MetalInflowGPU* inf  [[buffer(1)]],
	device float* uX                  [[buffer(2)]],
	device float* uY                  [[buffer(3)]],
	device float* uZ                  [[buffer(4)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= u.numInflows) return;
	MetalInflowGPU f = inf[gid];
	if (f.axis == 0)      uX[faceXIdx(f.i, f.j, f.k, u.nx, u.ny)] = f.vel;
	else if (f.axis == 1) uY[faceYIdx(f.i, f.j, f.k, u.nx, u.ny)] = f.vel;
	else                  uZ[faceZIdx(f.i, f.j, f.k, u.nx, u.ny)] = f.vel;
}

// ---- Kernel 5: 100% GPU-Resident Topology-Aware Galerkin MGCG Pressure Projection ----

kernel void k_mg_assemble_l0(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaX    [[buffer(2)]],
	device const float* thetaY    [[buffer(3)]],
	device const float* thetaZ    [[buffer(4)]],
	device const uchar* inMaskX   [[buffer(5)]],
	device const uchar* inMaskY   [[buffer(6)]],
	device const uchar* inMaskZ   [[buffer(7)]],
	device const float* cellRho   [[buffer(8)]],
	device const float* cellDiv   [[buffer(9)]],
	device const float* uX        [[buffer(10)]],
	device const float* uY        [[buffer(11)]],
	device const float* uZ        [[buffer(12)]],
	device float* diag            [[buffer(13)]],
	device float* aXM             [[buffer(14)]],
	device float* aXP             [[buffer(15)]],
	device float* aYM             [[buffer(16)]],
	device float* aYP             [[buffer(17)]],
	device float* aZM             [[buffer(18)]],
	device float* aZP             [[buffer(19)]],
	device float* rhsOut          [[buffer(20)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	if (alpha[c] <= 0.0f) {
		diag[c] = 0.0f; aXM[c] = aXP[c] = aYM[c] = aYP[c] = aZM[c] = aZP[c] = 0.0f; rhsOut[c] = 0.0f;
		return;
	}
	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;
	float rC = max(1e-4f, cellRho[c]);
	float dSum = 0.0f;

	// X-
	uint fXM = faceXIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	float thXM = thetaX[fXM];
	float wXM = 0.0f;
	if (thXM > 0.0f && inMaskX[fXM] == 0) {
		if (tid.x > 0 || perX) {
			uint nc = cellIdx(tid.x > 0 ? tid.x - 1 : u.nx - 1, tid.y, tid.z, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wXM = (thXM / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wXM;
			}
		} else if ((u.bcOpenMask & 1u) != 0u) {
			dSum += (thXM / rC) * u.invDx2 * 2.0f;
		}
	}
	aXM[c] = wXM;

	// X+
	uint fXP = faceXIdx(tid.x + 1, tid.y, tid.z, u.nx, u.ny);
	float thXP = thetaX[fXP];
	float wXP = 0.0f;
	if (thXP > 0.0f && inMaskX[fXP] == 0) {
		if (tid.x + 1 < u.nx || perX) {
			uint nc = cellIdx(tid.x + 1 < u.nx ? tid.x + 1 : 0, tid.y, tid.z, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wXP = (thXP / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wXP;
			}
		} else if ((u.bcOpenMask & 2u) != 0u) {
			dSum += (thXP / rC) * u.invDx2 * 2.0f;
		}
	}
	aXP[c] = wXP;

	// Y-
	uint fYM = faceYIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	float thYM = thetaY[fYM];
	float wYM = 0.0f;
	if (thYM > 0.0f && inMaskY[fYM] == 0) {
		if (tid.y > 0 || perY) {
			uint nc = cellIdx(tid.x, tid.y > 0 ? tid.y - 1 : u.ny - 1, tid.z, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wYM = (thYM / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wYM;
			}
		} else if ((u.bcOpenMask & 4u) != 0u) {
			dSum += (thYM / rC) * u.invDx2 * 2.0f;
		}
	}
	aYM[c] = wYM;

	// Y+
	uint fYP = faceYIdx(tid.x, tid.y + 1, tid.z, u.nx, u.ny);
	float thYP = thetaY[fYP];
	float wYP = 0.0f;
	if (thYP > 0.0f && inMaskY[fYP] == 0) {
		if (tid.y + 1 < u.ny || perY) {
			uint nc = cellIdx(tid.x, tid.y + 1 < u.ny ? tid.y + 1 : 0, tid.z, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wYP = (thYP / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wYP;
			}
		} else if ((u.bcOpenMask & 8u) != 0u) {
			dSum += (thYP / rC) * u.invDx2 * 2.0f;
		}
	}
	aYP[c] = wYP;

	// Z-
	uint fZM = faceZIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	float thZM = thetaZ[fZM];
	float wZM = 0.0f;
	if (thZM > 0.0f && inMaskZ[fZM] == 0) {
		if (tid.z > 0 || perZ) {
			uint nc = cellIdx(tid.x, tid.y, tid.z > 0 ? tid.z - 1 : u.nz - 1, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wZM = (thZM / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wZM;
			}
		} else if ((u.bcOpenMask & 16u) != 0u) {
			dSum += (thZM / rC) * u.invDx2 * 2.0f;
		}
	}
	aZM[c] = wZM;

	// Z+
	uint fZP = faceZIdx(tid.x, tid.y, tid.z + 1, u.nx, u.ny);
	float thZP = thetaZ[fZP];
	float wZP = 0.0f;
	if (thZP > 0.0f && inMaskZ[fZP] == 0) {
		if (tid.z + 1 < u.nz || perZ) {
			uint nc = cellIdx(tid.x, tid.y, tid.z + 1 < u.nz ? tid.z + 1 : 0, u.nx, u.ny);
			if (alpha[nc] > 0.0f) {
				wZP = (thZP / max(1e-4f, 0.5f * (rC + cellRho[nc]))) * u.invDx2;
				dSum += wZP;
			}
		} else if ((u.bcOpenMask & 32u) != 0u) {
			dSum += (thZP / rC) * u.invDx2 * 2.0f;
		}
	}
	aZP[c] = wZP;
	diag[c] = dSum;

	float divU = ((thXP * uX[fXP] - thXM * uX[fXM])
		+ (thYP * uY[fYP] - thYM * uY[fYM])
		+ (thZP * uZ[fZP] - thZM * uZ[fZM])) * u.invDx;
	rhsOut[c] = -(divU - alpha[c] * cellDiv[c]) / u.dt;
}

kernel void k_mg_coarsen(
	constant MetalMgLevelParams& lp [[buffer(0)]],
	device const uchar* fMask       [[buffer(1)]],
	device const float* fDiag       [[buffer(2)]],
	device const float* fXM         [[buffer(3)]],
	device const float* fXP         [[buffer(4)]],
	device const float* fYM         [[buffer(5)]],
	device const float* fYP         [[buffer(6)]],
	device const float* fZM         [[buffer(7)]],
	device const float* fZP         [[buffer(8)]],
	device float* cDiag             [[buffer(9)]],
	device float* cXM               [[buffer(10)]],
	device float* cXP               [[buffer(11)]],
	device float* cYM               [[buffer(12)]],
	device float* cYP               [[buffer(13)]],
	device float* cZM               [[buffer(14)]],
	device float* cZP               [[buffer(15)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= lp.nx || tid.y >= lp.ny || tid.z >= lp.nz) return;
	uint cc = cellIdx(tid.x, tid.y, tid.z, lp.nx, lp.ny);
	uint i0 = tid.x * 2, j0 = tid.y * 2, k0 = tid.z * 2;
	float dS = 0.0f, wXM = 0.0f, wXP = 0.0f, wYM = 0.0f, wYP = 0.0f, wZM = 0.0f, wZP = 0.0f;

	for (uint dk = 0; dk < 2 && k0 + dk < lp.fineNz; ++dk) {
		for (uint dj = 0; dj < 2 && j0 + dj < lp.fineNy; ++dj) {
			for (uint di = 0; di < 2 && i0 + di < lp.fineNx; ++di) {
				uint fi = i0 + di, fj = j0 + dj, fk = k0 + dk;
				uint fc = cellIdx(fi, fj, fk, lp.fineNx, lp.fineNy);
				if (fMask[fc] == 0) continue;
				dS += fDiag[fc];

				// X-
				if (fXM[fc] > 0.0f) {
					uint ni = (fi > 0) ? (fi - 1) : (lp.fineNx - 1);
					uint nfc = cellIdx(ni, fj, fk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (ni / 2 == tid.x) dS -= fXM[fc]; else wXM += fXM[fc]; }
				}
				// X+
				if (fXP[fc] > 0.0f) {
					uint ni = (fi + 1 < lp.fineNx) ? (fi + 1) : 0;
					uint nfc = cellIdx(ni, fj, fk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (ni / 2 == tid.x) dS -= fXP[fc]; else wXP += fXP[fc]; }
				}
				// Y-
				if (fYM[fc] > 0.0f) {
					uint nj = (fj > 0) ? (fj - 1) : (lp.fineNy - 1);
					uint nfc = cellIdx(fi, nj, fk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (nj / 2 == tid.y) dS -= fYM[fc]; else wYM += fYM[fc]; }
				}
				// Y+
				if (fYP[fc] > 0.0f) {
					uint nj = (fj + 1 < lp.fineNy) ? (fj + 1) : 0;
					uint nfc = cellIdx(fi, nj, fk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (nj / 2 == tid.y) dS -= fYP[fc]; else wYP += fYP[fc]; }
				}
				// Z-
				if (fZM[fc] > 0.0f) {
					uint nk = (fk > 0) ? (fk - 1) : (lp.fineNz - 1);
					uint nfc = cellIdx(fi, fj, nk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (nk / 2 == tid.z) dS -= fZM[fc]; else wZM += fZM[fc]; }
				}
				// Z+
				if (fZP[fc] > 0.0f) {
					uint nk = (fk + 1 < lp.fineNz) ? (fk + 1) : 0;
					uint nfc = cellIdx(fi, fj, nk, lp.fineNx, lp.fineNy);
					if (fMask[nfc] != 0) { if (nk / 2 == tid.z) dS -= fZP[fc]; else wZP += fZP[fc]; }
				}
			}
		}
	}
	cDiag[cc] = dS;
	cXM[cc] = wXM; cXP[cc] = wXP;
	cYM[cc] = wYM; cYP[cc] = wYP;
	cZM[cc] = wZM; cZP[cc] = wZP;
}

kernel void k_mg_rbgs(
	constant MetalMgLevelParams& lp [[buffer(0)]],
	device const float* diag        [[buffer(1)]],
	device const float* aXM         [[buffer(2)]],
	device const float* aXP         [[buffer(3)]],
	device const float* aYM         [[buffer(4)]],
	device const float* aYP         [[buffer(5)]],
	device const float* aZM         [[buffer(6)]],
	device const float* aZP         [[buffer(7)]],
	device const float* b           [[buffer(8)]],
	device float* x                 [[buffer(9)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= lp.nx || tid.y >= lp.ny || tid.z >= lp.nz) return;
	if (((tid.x + tid.y + tid.z) & 1u) != lp.color) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, lp.nx, lp.ny);
	float d = diag[c];
	if (d <= 0.0f) { x[c] = 0.0f; return; }

	uint im = (tid.x > 0) ? (tid.x - 1) : (lp.nx - 1);
	uint ip = (tid.x + 1 < lp.nx) ? (tid.x + 1) : 0;
	uint jm = (tid.y > 0) ? (tid.y - 1) : (lp.ny - 1);
	uint jp = (tid.y + 1 < lp.ny) ? (tid.y + 1) : 0;
	uint km = (tid.z > 0) ? (tid.z - 1) : (lp.nz - 1);
	uint kp = (tid.z + 1 < lp.nz) ? (tid.z + 1) : 0;

	float rhs = b[c];
	if (aXM[c] > 0.0f) rhs += aXM[c] * x[cellIdx(im, tid.y, tid.z, lp.nx, lp.ny)];
	if (aXP[c] > 0.0f) rhs += aXP[c] * x[cellIdx(ip, tid.y, tid.z, lp.nx, lp.ny)];
	if (aYM[c] > 0.0f) rhs += aYM[c] * x[cellIdx(tid.x, jm, tid.z, lp.nx, lp.ny)];
	if (aYP[c] > 0.0f) rhs += aYP[c] * x[cellIdx(tid.x, jp, tid.z, lp.nx, lp.ny)];
	if (aZM[c] > 0.0f) rhs += aZM[c] * x[cellIdx(tid.x, tid.y, km, lp.nx, lp.ny)];
	if (aZP[c] > 0.0f) rhs += aZP[c] * x[cellIdx(tid.x, tid.y, kp, lp.nx, lp.ny)];
	x[c] = rhs / d;
}

kernel void k_mg_apply_a(
	constant MetalMgLevelParams& lp [[buffer(0)]],
	device const float* diag        [[buffer(1)]],
	device const float* aXM         [[buffer(2)]],
	device const float* aXP         [[buffer(3)]],
	device const float* aYM         [[buffer(4)]],
	device const float* aYP         [[buffer(5)]],
	device const float* aZM         [[buffer(6)]],
	device const float* aZP         [[buffer(7)]],
	device const float* x           [[buffer(8)]],
	device float* yOut              [[buffer(9)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= lp.nx || tid.y >= lp.ny || tid.z >= lp.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, lp.nx, lp.ny);
	if (diag[c] <= 0.0f) { yOut[c] = 0.0f; return; }
	uint im = (tid.x > 0) ? (tid.x - 1) : (lp.nx - 1);
	uint ip = (tid.x + 1 < lp.nx) ? (tid.x + 1) : 0;
	uint jm = (tid.y > 0) ? (tid.y - 1) : (lp.ny - 1);
	uint jp = (tid.y + 1 < lp.ny) ? (tid.y + 1) : 0;
	uint km = (tid.z > 0) ? (tid.z - 1) : (lp.nz - 1);
	uint kp = (tid.z + 1 < lp.nz) ? (tid.z + 1) : 0;

	float val = diag[c] * x[c];
	if (aXM[c] > 0.0f) val -= aXM[c] * x[cellIdx(im, tid.y, tid.z, lp.nx, lp.ny)];
	if (aXP[c] > 0.0f) val -= aXP[c] * x[cellIdx(ip, tid.y, tid.z, lp.nx, lp.ny)];
	if (aYM[c] > 0.0f) val -= aYM[c] * x[cellIdx(tid.x, jm, tid.z, lp.nx, lp.ny)];
	if (aYP[c] > 0.0f) val -= aYP[c] * x[cellIdx(tid.x, jp, tid.z, lp.nx, lp.ny)];
	if (aZM[c] > 0.0f) val -= aZM[c] * x[cellIdx(tid.x, tid.y, km, lp.nx, lp.ny)];
	if (aZP[c] > 0.0f) val -= aZP[c] * x[cellIdx(tid.x, tid.y, kp, lp.nx, lp.ny)];
	yOut[c] = val;
}

kernel void k_mg_residual_restrict(
	constant MetalMgLevelParams& lp [[buffer(0)]],
	device const uchar* fMask       [[buffer(1)]],
	device const float* fDiag       [[buffer(2)]],
	device const float* fXM         [[buffer(3)]],
	device const float* fXP         [[buffer(4)]],
	device const float* fYM         [[buffer(5)]],
	device const float* fYP         [[buffer(6)]],
	device const float* fZM         [[buffer(7)]],
	device const float* fZP         [[buffer(8)]],
	device const float* fX          [[buffer(9)]],
	device const float* fB          [[buffer(10)]],
	device float* cB                [[buffer(11)]],
	device float* cX                [[buffer(12)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= lp.nx || tid.y >= lp.ny || tid.z >= lp.nz) return;
	uint cc = cellIdx(tid.x, tid.y, tid.z, lp.nx, lp.ny);
	uint i0 = tid.x * 2, j0 = tid.y * 2, k0 = tid.z * 2;
	float sumR = 0.0f;
	for (uint dk = 0; dk < 2 && k0 + dk < lp.fineNz; ++dk) {
		for (uint dj = 0; dj < 2 && j0 + dj < lp.fineNy; ++dj) {
			for (uint di = 0; di < 2 && i0 + di < lp.fineNx; ++di) {
				uint fi = i0 + di, fj = j0 + dj, fk = k0 + dk;
				uint fc = cellIdx(fi, fj, fk, lp.fineNx, lp.fineNy);
				if (fMask[fc] == 0 || fDiag[fc] <= 0.0f) continue;
				uint im = (fi > 0) ? (fi - 1) : (lp.fineNx - 1);
				uint ip = (fi + 1 < lp.fineNx) ? (fi + 1) : 0;
				uint jm = (fj > 0) ? (fj - 1) : (lp.fineNy - 1);
				uint jp = (fj + 1 < lp.fineNy) ? (fj + 1) : 0;
				uint km = (fk > 0) ? (fk - 1) : (lp.fineNz - 1);
				uint kp = (fk + 1 < lp.fineNz) ? (fk + 1) : 0;

				float ax = fDiag[fc] * fX[fc];
				if (fXM[fc] > 0.0f) ax -= fXM[fc] * fX[cellIdx(im, fj, fk, lp.fineNx, lp.fineNy)];
				if (fXP[fc] > 0.0f) ax -= fXP[fc] * fX[cellIdx(ip, fj, fk, lp.fineNx, lp.fineNy)];
				if (fYM[fc] > 0.0f) ax -= fYM[fc] * fX[cellIdx(fi, jm, fk, lp.fineNx, lp.fineNy)];
				if (fYP[fc] > 0.0f) ax -= fYP[fc] * fX[cellIdx(fi, jp, fk, lp.fineNx, lp.fineNy)];
				if (fZM[fc] > 0.0f) ax -= fZM[fc] * fX[cellIdx(fi, fj, km, lp.fineNx, lp.fineNy)];
				if (fZP[fc] > 0.0f) ax -= fZP[fc] * fX[cellIdx(fi, fj, kp, lp.fineNx, lp.fineNy)];
				sumR += (fB[fc] - ax);
			}
		}
	}
	cB[cc] = sumR;
	cX[cc] = 0.0f;
}

kernel void k_mg_prolong(
	constant MetalMgLevelParams& lp [[buffer(0)]],
	device const uchar* fMask       [[buffer(1)]],
	device const float* cX          [[buffer(2)]],
	device float* fX                [[buffer(3)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= lp.fineNx || tid.y >= lp.fineNy || tid.z >= lp.fineNz) return;
	uint fc = cellIdx(tid.x, tid.y, tid.z, lp.fineNx, lp.fineNy);
	if (fMask[fc] != 0) {
		fX[fc] += cX[cellIdx(tid.x / 2, tid.y / 2, tid.z / 2, lp.nx, lp.ny)];
	}
}

// GPU-resident PCG vector kernels (zero host sync!)
kernel void k_pcg_init_r(
	constant uint& N        [[buffer(0)]],
	device const float* b   [[buffer(1)]],
	device const float* Ax  [[buffer(2)]],
	device float* r         [[buffer(3)]],
	device float* mgX       [[buffer(4)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= N) return;
	r[gid] = b[gid] - Ax[gid];
	mgX[gid] = 0.0f;
}

kernel void k_pcg_copy_zero(
	constant uint& N        [[buffer(0)]],
	device const float* src [[buffer(1)]],
	device float* dst       [[buffer(2)]],
	device float* zeroBuf   [[buffer(3)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= N) return;
	dst[gid] = src[gid];
	zeroBuf[gid] = 0.0f;
}

kernel void k_reduce_dot_part(
	constant uint& N         [[buffer(0)]],
	device const float* a    [[buffer(1)]],
	device const float* b    [[buffer(2)]],
	device float* partials   [[buffer(3)]],
	uint gid [[thread_position_in_grid]],
	uint tid [[thread_index_in_threadgroup]],
	uint tgid [[threadgroup_position_in_grid]],
	uint tgSize [[threads_per_threadgroup]],
	uint gridSize [[threads_per_grid]])
{
	threadgroup float sh[256];
	float sum = 0.0f;
	for (uint idx = gid; idx < N; idx += gridSize) {
		sum += a[idx] * b[idx];
	}
	sh[tid] = sum;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	for (uint s = tgSize >> 1; s > 0; s >>= 1) {
		if (tid < s) sh[tid] += sh[tid + s];
		threadgroup_barrier(mem_flags::mem_threadgroup);
	}
	if (tid == 0) partials[tgid] = sh[0];
}

kernel void k_reduce_finalize(
	constant uint& count      [[buffer(0)]],
	constant uint& mode       [[buffer(1)]], // 0: rzOld, 1: pAp & alpha, 2: rzNew & beta, 3: bNorm2, 4: rNorm2
	device const float* parts [[buffer(2)]],
	device MetalPcgScalars* s [[buffer(3)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid != 0) return;
	float total = 0.0f;
	for (uint i = 0; i < count; ++i) total += parts[i];
	if (mode == 0) {
		s->rzOld = total;
	} else if (mode == 1) {
		s->pAp = total;
		s->alpha = (total > 1e-28f && isfinite(total)) ? (s->rzOld / total) : 0.0f;
	} else if (mode == 2) {
		s->rzNew = total;
		s->beta = (fabs(s->rzOld) > 1e-28f && isfinite(total)) ? (total / s->rzOld) : 0.0f;
		s->rzOld = total;
	} else if (mode == 3) {
		s->bNorm2 = total;
	} else if (mode == 4) {
		s->rNorm2 = total;
	}
}

kernel void k_pcg_update_xr(
	constant uint& N                    [[buffer(0)]],
	device const MetalPcgScalars* sc    [[buffer(1)]],
	device const float* pDir            [[buffer(2)]],
	device const float* Ap              [[buffer(3)]],
	device float* x                     [[buffer(4)]],
	device float* r                     [[buffer(5)]],
	device float* mgX                   [[buffer(6)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= N) return;
	float al = sc->alpha;
	x[gid] += al * pDir[gid];
	r[gid] -= al * Ap[gid];
	mgX[gid] = 0.0f;
}

kernel void k_pcg_update_p(
	constant uint& N                    [[buffer(0)]],
	device const MetalPcgScalars* sc    [[buffer(1)]],
	device const float* z               [[buffer(2)]],
	device float* pDir                  [[buffer(3)]],
	uint gid [[thread_position_in_grid]])
{
	if (gid >= N) return;
	pDir[gid] = z[gid] + sc->beta * pDir[gid];
}

// Velocity correction kernels
kernel void k_project_u_x(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaX    [[buffer(2)]],
	device const uchar* inMaskX   [[buffer(3)]],
	device const float* cellRho   [[buffer(4)]],
	device const float* p         [[buffer(5)]],
	device float* uX              [[buffer(6)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x > u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint fi = faceXIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	if (inMaskX[fi] != 0) return;
	if (thetaX[fi] <= 0.0f) { uX[fi] = 0.0f; return; }
	bool perX = (u.bcFlags & 1u) != 0u;
	if (tid.x == 0) {
		uint cR = cellIdx(0, tid.y, tid.z, u.nx, u.ny);
		if (perX) {
			uint cL = cellIdx(u.nx - 1, tid.y, tid.z, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uX[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 1u) != 0u) {
			uX[fi] -= (u.dt / max(1e-4f, cellRho[cR])) * p[cR] * (2.0f * u.invDx);
		} else uX[fi] = 0.0f;
	} else if (tid.x == u.nx) {
		uint cL = cellIdx(u.nx - 1, tid.y, tid.z, u.nx, u.ny);
		if (perX) {
			uint cR = cellIdx(0, tid.y, tid.z, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uX[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 2u) != 0u) {
			uX[fi] -= (u.dt / max(1e-4f, cellRho[cL])) * (-p[cL]) * (2.0f * u.invDx);
		} else uX[fi] = 0.0f;
	} else {
		uint cL = cellIdx(tid.x - 1, tid.y, tid.z, u.nx, u.ny);
		uint cR = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
		if (alpha[cL] <= 0.0f || alpha[cR] <= 0.0f) { uX[fi] = 0.0f; return; }
		float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
		uX[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
	}
}

kernel void k_project_u_y(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaY    [[buffer(2)]],
	device const uchar* inMaskY   [[buffer(3)]],
	device const float* cellRho   [[buffer(4)]],
	device const float* p         [[buffer(5)]],
	device float* uY              [[buffer(6)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y > u.ny || tid.z >= u.nz) return;
	uint fi = faceYIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	if (inMaskY[fi] != 0) return;
	if (thetaY[fi] <= 0.0f) { uY[fi] = 0.0f; return; }
	bool perY = (u.bcFlags & 2u) != 0u;
	if (tid.y == 0) {
		uint cR = cellIdx(tid.x, 0, tid.z, u.nx, u.ny);
		if (perY) {
			uint cL = cellIdx(tid.x, u.ny - 1, tid.z, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uY[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 4u) != 0u) {
			uY[fi] -= (u.dt / max(1e-4f, cellRho[cR])) * p[cR] * (2.0f * u.invDx);
		} else uY[fi] = 0.0f;
	} else if (tid.y == u.ny) {
		uint cL = cellIdx(tid.x, u.ny - 1, tid.z, u.nx, u.ny);
		if (perY) {
			uint cR = cellIdx(tid.x, 0, tid.z, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uY[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 8u) != 0u) {
			uY[fi] -= (u.dt / max(1e-4f, cellRho[cL])) * (-p[cL]) * (2.0f * u.invDx);
		} else uY[fi] = 0.0f;
	} else {
		uint cL = cellIdx(tid.x, tid.y - 1, tid.z, u.nx, u.ny);
		uint cR = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
		if (alpha[cL] <= 0.0f || alpha[cR] <= 0.0f) { uY[fi] = 0.0f; return; }
		float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
		uY[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
	}
}

kernel void k_project_u_z(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* alpha     [[buffer(1)]],
	device const float* thetaZ    [[buffer(2)]],
	device const uchar* inMaskZ   [[buffer(3)]],
	device const float* cellRho   [[buffer(4)]],
	device const float* p         [[buffer(5)]],
	device float* uZ              [[buffer(6)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z > u.nz) return;
	uint fi = faceZIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	if (inMaskZ[fi] != 0) return;
	if (thetaZ[fi] <= 0.0f) { uZ[fi] = 0.0f; return; }
	bool perZ = (u.bcFlags & 4u) != 0u;
	if (tid.z == 0) {
		uint cR = cellIdx(tid.x, tid.y, 0, u.nx, u.ny);
		if (perZ) {
			uint cL = cellIdx(tid.x, tid.y, u.nz - 1, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uZ[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 16u) != 0u) {
			uZ[fi] -= (u.dt / max(1e-4f, cellRho[cR])) * p[cR] * (2.0f * u.invDx);
		} else uZ[fi] = 0.0f;
	} else if (tid.z == u.nz) {
		uint cL = cellIdx(tid.x, tid.y, u.nz - 1, u.nx, u.ny);
		if (perZ) {
			uint cR = cellIdx(tid.x, tid.y, 0, u.nx, u.ny);
			float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
			uZ[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
		} else if ((u.bcOpenMask & 32u) != 0u) {
			uZ[fi] -= (u.dt / max(1e-4f, cellRho[cL])) * (-p[cL]) * (2.0f * u.invDx);
		} else uZ[fi] = 0.0f;
	} else {
		uint cL = cellIdx(tid.x, tid.y, tid.z - 1, u.nx, u.ny);
		uint cR = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
		if (alpha[cL] <= 0.0f || alpha[cR] <= 0.0f) { uZ[fi] = 0.0f; return; }
		float rF = max(1e-4f, 0.5f * (cellRho[cL] + cellRho[cR]));
		uZ[fi] -= (u.dt / rF) * (p[cR] - p[cL]) * u.invDx;
	}
}

// ---- Kernel 6: Conservative 2nd-order MUSCL advection (fused across 7 rhoY + H, zero atomics!) ----

inline float musclFaceVal(
	device const float* arr, uint baseOff,
	device const float* alpha,
	uint nx, uint ny, uint nz,
	uint i, uint j, uint k, int axis,
	float uFace, uchar isIn, float inVal, float ambVal, bool per)
{
	if (isIn != 0) return inVal;
	uint dim = (axis == 0) ? nx : ((axis == 1) ? ny : nz);
	uint idx = (axis == 0) ? i : ((axis == 1) ? j : k);
	if (idx == 0) {
		if (per) {
			uint cL = (axis == 0) ? cellIdx(nx - 1, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, ny - 1, k, nx, ny) : cellIdx(i, j, nz - 1, nx, ny));
			uint cR = (axis == 0) ? cellIdx(0, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, 0, k, nx, ny) : cellIdx(i, j, 0, nx, ny));
			return (uFace >= 0.0f) ? arr[baseOff + cL] : arr[baseOff + cR];
		}
		uint cR = (axis == 0) ? cellIdx(0, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, 0, k, nx, ny) : cellIdx(i, j, 0, nx, ny));
		return (uFace >= 0.0f) ? ambVal : arr[baseOff + cR];
	}
	if (idx == dim) {
		if (per) {
			uint cL = (axis == 0) ? cellIdx(nx - 1, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, ny - 1, k, nx, ny) : cellIdx(i, j, nz - 1, nx, ny));
			uint cR = (axis == 0) ? cellIdx(0, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, 0, k, nx, ny) : cellIdx(i, j, 0, nx, ny));
			return (uFace >= 0.0f) ? arr[baseOff + cL] : arr[baseOff + cR];
		}
		uint cL = (axis == 0) ? cellIdx(nx - 1, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, ny - 1, k, nx, ny) : cellIdx(i, j, nz - 1, nx, ny));
		return (uFace >= 0.0f) ? arr[baseOff + cL] : ambVal;
	}
	uint cL = (axis == 0) ? cellIdx(i - 1, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, j - 1, k, nx, ny) : cellIdx(i, j, k - 1, nx, ny));
	uint cR = cellIdx(i, j, k, nx, ny);
	float qL = arr[baseOff + cL];
	float qR = arr[baseOff + cR];
	if (uFace >= 0.0f) {
		float qLL = qL;
		if (idx >= 2) {
			uint cLL = (axis == 0) ? cellIdx(i - 2, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, j - 2, k, nx, ny) : cellIdx(i, j, k - 2, nx, ny));
			if (alpha[cLL] > 0.0f) qLL = arr[baseOff + cLL];
		}
		return qL + 0.5f * mcLimiter(qL - qLL, qR - qL);
	} else {
		float qRR = qR;
		if (idx + 1 < dim) {
			uint cRR = (axis == 0) ? cellIdx(i + 1, j, k, nx, ny) : ((axis == 1) ? cellIdx(i, j + 1, k, nx, ny) : cellIdx(i, j, k + 1, nx, ny));
			if (alpha[cRR] > 0.0f) qRR = arr[baseOff + cRR];
		}
		return qR - 0.5f * mcLimiter(qR - qL, qRR - qR);
	}
}

kernel void k_advect_and_refresh(
	constant MetalSimUniforms& u  [[buffer(0)]],
	device const float* lut       [[buffer(1)]],
	device const float* alpha     [[buffer(2)]],
	device const float* thetaX    [[buffer(3)]],
	device const float* thetaY    [[buffer(4)]],
	device const float* thetaZ    [[buffer(5)]],
	device const uchar* inMaskX   [[buffer(6)]],
	device const uchar* inMaskY   [[buffer(7)]],
	device const uchar* inMaskZ   [[buffer(8)]],
	device const float* uX        [[buffer(9)]],
	device const float* uY        [[buffer(10)]],
	device const float* uZ        [[buffer(11)]],
	device const float* inRhoY    [[buffer(12)]],
	device const float* inH       [[buffer(13)]],
	device float* outRhoY         [[buffer(14)]],
	device float* outH            [[buffer(15)]],
	device float* Tfield          [[buffer(16)]],
	uint3 tid [[thread_position_in_grid]])
{
	if (tid.x >= u.nx || tid.y >= u.ny || tid.z >= u.nz) return;
	uint c = cellIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint N = u.numCells;
	float aC = alpha[c];
	if (aC <= 0.0f) return;

	bool perX = (u.bcFlags & 1u) != 0u;
	bool perY = (u.bcFlags & 2u) != 0u;
	bool perZ = (u.bcFlags & 4u) != 0u;

	uint fXM = faceXIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint fXP = faceXIdx(tid.x + 1, tid.y, tid.z, u.nx, u.ny);
	uint fYM = faceYIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint fYP = faceYIdx(tid.x, tid.y + 1, tid.z, u.nx, u.ny);
	uint fZM = faceZIdx(tid.x, tid.y, tid.z, u.nx, u.ny);
	uint fZP = faceZIdx(tid.x, tid.y, tid.z + 1, u.nx, u.ny);

	float scale = (u.dt * u.invDx) / max(kSmallAlpha, aC);

	float rhoNew = 0.0f;
	float Y[7];
	for (uint s = 0; s < kS; ++s) {
		uint off = s * N;
		float inVal  = u.rhoInlet * u.yInlet[s];
		float ambVal = u.rhoAmb   * u.yAmb[s];
		float flX = thetaX[fXP] * uX[fXP] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x + 1, tid.y, tid.z, 0, uX[fXP], inMaskX[fXP], inVal, ambVal, perX)
		          - thetaX[fXM] * uX[fXM] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x,     tid.y, tid.z, 0, uX[fXM], inMaskX[fXM], inVal, ambVal, perX);
		float flY = thetaY[fYP] * uY[fYP] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x, tid.y + 1, tid.z, 1, uY[fYP], inMaskY[fYP], inVal, ambVal, perY)
		          - thetaY[fYM] * uY[fYM] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x, tid.y,     tid.z, 1, uY[fYM], inMaskY[fYM], inVal, ambVal, perY);
		float flZ = thetaZ[fZP] * uZ[fZP] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x, tid.y, tid.z + 1, 2, uZ[fZP], inMaskZ[fZP], inVal, ambVal, perZ)
		          - thetaZ[fZM] * uZ[fZM] * musclFaceVal(inRhoY, off, alpha, u.nx, u.ny, u.nz, tid.x, tid.y, tid.z,     2, uZ[fZM], inMaskZ[fZM], inVal, ambVal, perZ);
		float v = max(0.0f, inRhoY[off + c] - scale * (flX + flY + flZ));
		outRhoY[off + c] = v;
		Y[s] = v;
		rhoNew += v;
	}

	float hIn = u.rhoInlet * u.hInlet;
	float hAm = u.rhoAmb   * u.hAmb;
	float hFlX = thetaX[fXP] * uX[fXP] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x + 1, tid.y, tid.z, 0, uX[fXP], inMaskX[fXP], hIn, hAm, perX)
	           - thetaX[fXM] * uX[fXM] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x,     tid.y, tid.z, 0, uX[fXM], inMaskX[fXM], hIn, hAm, perX);
	float hFlY = thetaY[fYP] * uY[fYP] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x, tid.y + 1, tid.z, 1, uY[fYP], inMaskY[fYP], hIn, hAm, perY)
	           - thetaY[fYM] * uY[fYM] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x, tid.y,     tid.z, 1, uY[fYM], inMaskY[fYM], hIn, hAm, perY);
	float hFlZ = thetaZ[fZP] * uZ[fZP] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x, tid.y, tid.z + 1, 2, uZ[fZP], inMaskZ[fZP], hIn, hAm, perZ)
	           - thetaZ[fZM] * uZ[fZM] * musclFaceVal(inH, 0, alpha, u.nx, u.ny, u.nz, tid.x, tid.y, tid.z,     2, uZ[fZM], inMaskZ[fZM], hIn, hAm, perZ);
	float hNew = inH[c] - scale * (hFlX + hFlY + hFlZ);
	outH[c] = hNew;

	if (rhoNew > 1e-6f) {
		float invR = 1.0f / rhoNew;
		for (uint s = 0; s < kS; ++s) Y[s] *= invR;
		Tfield[c] = invertEnthalpy(hNew * invR, Y, Tfield[c], lut);
	}
}
)MSL";
	}

	struct PremixedMetalSession
	{
		id<MTLDevice> device = nil;
		id<MTLCommandQueue> queue = nil;
		id<MTLLibrary> library = nil;

		// Compute pipelines
		id<MTLComputePipelineState> pDtfCore = nil;
		id<MTLComputePipelineState> pDtfDilate = nil;
		id<MTLComputePipelineState> pDtfSmooth = nil;
		id<MTLComputePipelineState> pDiffRhs = nil;
		id<MTLComputePipelineState> pRkc1 = nil;
		id<MTLComputePipelineState> pRkcJ = nil;
		id<MTLComputePipelineState> pChemDiv = nil;
		id<MTLComputePipelineState> pMomX = nil;
		id<MTLComputePipelineState> pMomY = nil;
		id<MTLComputePipelineState> pMomZ = nil;
		id<MTLComputePipelineState> pStampInflow = nil;
		id<MTLComputePipelineState> pMgAssemble = nil;
		id<MTLComputePipelineState> pMgCoarsen = nil;
		id<MTLComputePipelineState> pMgRbgs = nil;
		id<MTLComputePipelineState> pMgApplyA = nil;
		id<MTLComputePipelineState> pMgRestrict = nil;
		id<MTLComputePipelineState> pMgProlong = nil;
		id<MTLComputePipelineState> pPcgInitR = nil;
		id<MTLComputePipelineState> pPcgCopyZero = nil;
		id<MTLComputePipelineState> pReduceDot = nil;
		id<MTLComputePipelineState> pReduceFinal = nil;
		id<MTLComputePipelineState> pPcgUpdateXR = nil;
		id<MTLComputePipelineState> pPcgUpdateP = nil;
		id<MTLComputePipelineState> pProjUX = nil;
		id<MTLComputePipelineState> pProjUY = nil;
		id<MTLComputePipelineState> pProjUZ = nil;
		id<MTLComputePipelineState> pAdvect = nil;

		// Static config, grid, and LUT buffers
		PremixedBurnerConfig cfg;
		PremixedCutCellGrid grid;
		MetalSimUniforms uniforms{};
		std::vector<MetalRkcStageParams> rkcStages;
		uint64_t stepIndex = 0u;
		double simTimeS = 0.0;
		uint32_t statusFlags = kPremixedStatusOk;

		id<MTLBuffer> bLut = nil;
		id<MTLBuffer> bAlpha = nil;
		id<MTLBuffer> bThetaX = nil, bThetaY = nil, bThetaZ = nil;
		id<MTLBuffer> bInMaskX = nil, bInMaskY = nil, bInMaskZ = nil;
		id<MTLBuffer> bWallArea = nil, bWallDist = nil, bWallTempK = nil, bSolidDist = nil;
		id<MTLBuffer> bInflows = nil;

		// Primary state buffers (shared unified memory on Apple Silicon for zero-copy readback)
		id<MTLBuffer> bRhoY = nil;      // 7 * N floats
		id<MTLBuffer> bRhoYNext = nil;  // 7 * N floats
		id<MTLBuffer> bH = nil;         // N floats
		id<MTLBuffer> bHNext = nil;     // N floats
		id<MTLBuffer> bT = nil;
		id<MTLBuffer> bF = nil;
		id<MTLBuffer> bOmega1 = nil;
		id<MTLBuffer> bP = nil;
		id<MTLBuffer> bUX = nil, bUY = nil, bUZ = nil;
		id<MTLBuffer> bUXStar = nil, bUYStar = nil, bUZStar = nil;

		// RKC2 & DTF & per-step auxiliary scratch buffers
		id<MTLBuffer> bDtfA = nil, bDtfB = nil;
		id<MTLBuffer> bRYJm1 = nil, bRYJm2 = nil, bRYCur = nil, bF0RY = nil, bFCurRY = nil;
		id<MTLBuffer> bHJm1 = nil, bHJm2 = nil, bHCur = nil, bF0H = nil, bFCurH = nil;
		id<MTLBuffer> bTStage = nil;
		id<MTLBuffer> bCellRho = nil, bCellDiv = nil, bCellMu = nil, bCellHrr = nil;

		// MGCG hierarchy & PCG buffers
		std::vector<MetalMgLevelBuffers> mg;
		id<MTLBuffer> bPcgR = nil, bPcgP = nil, bPcgAp = nil;
		id<MTLBuffer> bDotPartials = nil;
		id<MTLBuffer> bPcgScalars = nil;
	};

	namespace
	{
		static id<MTLComputePipelineState> MakePipe( id<MTLDevice> dev, id<MTLLibrary> lib, const char* name, std::string& error )
		{
			NSString* nsName = [NSString stringWithUTF8String:name];
			id<MTLFunction> fn = [lib newFunctionWithName:nsName];
			if( !fn ) {
				error = std::string( "PremixedBurnerMac: missing MSL function " ) + name;
				return nil;
			}
			NSError* nsErr = nil;
			id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&nsErr];
			if( !pso ) {
				error = std::string( "PremixedBurnerMac: pipeline creation failed for " ) + name + ": " +
					( nsErr ? [[nsErr localizedDescription] UTF8String] : "unknown" );
				return nil;
			}
			return pso;
		}

		static void Dispatch3D( id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> pso, uint32_t gx, uint32_t gy, uint32_t gz )
		{
			[enc setComputePipelineState:pso];
			MTLSize tg = MTLSizeMake( 8, 8, 4 );
			MTLSize gr = MTLSizeMake( gx, gy, gz );
			[enc dispatchThreads:gr threadsPerThreadgroup:tg];
		}

		static void Dispatch1D( id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> pso, uint32_t n )
		{
			if( n == 0u ) return;
			[enc setComputePipelineState:pso];
			NSUInteger w = std::min<NSUInteger>( 256u, [pso maxTotalThreadsPerThreadgroup] );
			[enc dispatchThreads:MTLSizeMake( n, 1, 1 ) threadsPerThreadgroup:MTLSizeMake( w, 1, 1 )];
		}

		static void DispatchReduceDot(
			id<MTLComputeCommandEncoder> enc,
			PremixedMetalSession* s,
			uint32_t n,
			id<MTLBuffer> bufA,
			id<MTLBuffer> bufB,
			uint32_t mode )
		{
			[enc setComputePipelineState:s->pReduceDot];
			[enc setBytes:&n length:sizeof( n ) atIndex:0];
			[enc setBuffer:bufA offset:0 atIndex:1];
			[enc setBuffer:bufB offset:0 atIndex:2];
			[enc setBuffer:s->bDotPartials offset:0 atIndex:3];
			[enc dispatchThreadgroups:MTLSizeMake( kReduceGroups, 1, 1 ) threadsPerThreadgroup:MTLSizeMake( 256, 1, 1 )];

			uint32_t cnt = kReduceGroups;
			[enc setComputePipelineState:s->pReduceFinal];
			[enc setBytes:&cnt length:sizeof( cnt ) atIndex:0];
			[enc setBytes:&mode length:sizeof( mode ) atIndex:1];
			[enc setBuffer:s->bDotPartials offset:0 atIndex:2];
			[enc setBuffer:s->bPcgScalars offset:0 atIndex:3];
			[enc dispatchThreads:MTLSizeMake( 1, 1, 1 ) threadsPerThreadgroup:MTLSizeMake( 1, 1, 1 )];
		}

		static void BuildStaticMgTopology(
			const PremixedCutCellGrid& grid,
			uint32_t maxLevels,
			id<MTLDevice> dev,
			std::vector<MetalMgLevelBuffers>& outMg )
		{
			outMg.clear();
			const bool perX = ( grid.bcXMin == PremixedBoundaryKind::Periodic && grid.bcXMax == PremixedBoundaryKind::Periodic );
			const bool perY = ( grid.bcYMin == PremixedBoundaryKind::Periodic && grid.bcYMax == PremixedBoundaryKind::Periodic );
			const bool perZ = ( grid.bcZMin == PremixedBoundaryKind::Periodic && grid.bcZMax == PremixedBoundaryKind::Periodic );

			// Host-side static connectivity tracking to precompute exact 2x2x2 connected-component prolongMask
			struct HostLvl
			{
				uint32_t nx, ny, nz;
				std::vector<uint8_t> active;
				std::vector<uint8_t> openXM, openXP, openYM, openYP, openZM, openZP;
				std::vector<uint8_t> prolongMask;
				size_t Idx( uint32_t i, uint32_t j, uint32_t k ) const { return ( static_cast<size_t>( k ) * ny + j ) * nx + i; }
			};

			std::vector<HostLvl> hLvls;
			HostLvl h0;
			h0.nx = grid.nx; h0.ny = grid.ny; h0.nz = grid.nz;
			const size_t n0 = grid.NumCells();
			h0.active.assign( n0, 0u );
			h0.openXM.assign( n0, 0u ); h0.openXP.assign( n0, 0u );
			h0.openYM.assign( n0, 0u ); h0.openYP.assign( n0, 0u );
			h0.openZM.assign( n0, 0u ); h0.openZP.assign( n0, 0u );

			for( uint32_t k = 0u; k < h0.nz; ++k ) {
				for( uint32_t j = 0u; j < h0.ny; ++j ) {
					for( uint32_t i = 0u; i < h0.nx; ++i ) {
						const size_t c = h0.Idx( i, j, k );
						if( grid.alpha[c] <= 0.0f ) continue;
						h0.active[c] = 1u;
						if( i > 0u && grid.thetaX[grid.FaceXIdx( i, j, k )] > 0.0f && !grid.inflowMaskX[grid.FaceXIdx( i, j, k )] ) h0.openXM[c] = 1u;
						if( i + 1u < h0.nx && grid.thetaX[grid.FaceXIdx( i + 1u, j, k )] > 0.0f && !grid.inflowMaskX[grid.FaceXIdx( i + 1u, j, k )] ) h0.openXP[c] = 1u;
						if( j > 0u && grid.thetaY[grid.FaceYIdx( i, j, k )] > 0.0f && !grid.inflowMaskY[grid.FaceYIdx( i, j, k )] ) h0.openYM[c] = 1u;
						if( j + 1u < h0.ny && grid.thetaY[grid.FaceYIdx( i, j + 1u, k )] > 0.0f && !grid.inflowMaskY[grid.FaceYIdx( i, j + 1u, k )] ) h0.openYP[c] = 1u;
						if( k > 0u && grid.thetaZ[grid.FaceZIdx( i, j, k )] > 0.0f && !grid.inflowMaskZ[grid.FaceZIdx( i, j, k )] ) h0.openZM[c] = 1u;
						if( k + 1u < h0.nz && grid.thetaZ[grid.FaceZIdx( i, j, k + 1u )] > 0.0f && !grid.inflowMaskZ[grid.FaceZIdx( i, j, k + 1u )] ) h0.openZP[c] = 1u;
					}
				}
			}
			hLvls.push_back( std::move( h0 ) );

			while( hLvls.size() < std::max( 1u, std::min( kMaxMgLevels, maxLevels ) ) ) {
				HostLvl& fine = hLvls.back();
				if( fine.nx < 4u || fine.ny < 4u || fine.nz < 4u ) break;
				if( ( perX && ( fine.nx & 1u ) ) || ( perY && ( fine.ny & 1u ) ) || ( perZ && ( fine.nz & 1u ) ) ) break;

				HostLvl coarse;
				coarse.nx = ( fine.nx + 1u ) / 2u;
				coarse.ny = ( fine.ny + 1u ) / 2u;
				coarse.nz = ( fine.nz + 1u ) / 2u;
				const size_t nC = static_cast<size_t>( coarse.nx ) * coarse.ny * coarse.nz;
				coarse.active.assign( nC, 0u );
				coarse.openXM.assign( nC, 0u ); coarse.openXP.assign( nC, 0u );
				coarse.openYM.assign( nC, 0u ); coarse.openYP.assign( nC, 0u );
				coarse.openZM.assign( nC, 0u ); coarse.openZP.assign( nC, 0u );
				fine.prolongMask.assign( fine.active.size(), 0u );

				for( uint32_t ck = 0u; ck < coarse.nz; ++ck ) {
					for( uint32_t cj = 0u; cj < coarse.ny; ++cj ) {
						for( uint32_t ci = 0u; ci < coarse.nx; ++ci ) {
							const uint32_t i0 = ci * 2u, j0 = cj * 2u, k0 = ck * 2u;
							const uint32_t diM = std::min( 2u, fine.nx - i0 );
							const uint32_t djM = std::min( 2u, fine.ny - j0 );
							const uint32_t dkM = std::min( 2u, fine.nz - k0 );
							uint8_t aMask = 0u;
							size_t fIdx[8] = { 0u };
							for( uint32_t dk = 0u; dk < dkM; ++dk )
								for( uint32_t dj = 0u; dj < djM; ++dj )
									for( uint32_t di = 0u; di < diM; ++di ) {
										const uint32_t b = ( dk << 2u ) | ( dj << 1u ) | di;
										const size_t fc = fine.Idx( i0 + di, j0 + dj, k0 + dk );
										fIdx[b] = fc;
										if( fine.active[fc] ) aMask |= static_cast<uint8_t>( 1u << b );
									}
							if( !aMask ) continue;
							uint8_t visited = 0u, bestComp = 0u;
							int bestCnt = 0;
							for( uint32_t seed = 0u; seed < 8u; ++seed ) {
								const uint8_t sb = static_cast<uint8_t>( 1u << seed );
								if( !( aMask & sb ) || ( visited & sb ) ) continue;
								uint8_t comp = sb, fr = sb;
								while( fr ) {
									uint8_t nxt = 0u;
									for( uint32_t b = 0u; b < 8u; ++b ) {
										if( !( fr & ( 1u << b ) ) ) continue;
										const uint32_t di = b & 1u, dj = ( b >> 1u ) & 1u, dk = ( b >> 2u ) & 1u;
										const size_t fc = fIdx[b];
										if( di == 0u && diM == 2u && fine.openXP[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b | 1u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
										if( di == 1u && fine.openXM[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~1u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
										if( dj == 0u && djM == 2u && fine.openYP[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b | 2u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
										if( dj == 1u && fine.openYM[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~2u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
										if( dk == 0u && dkM == 2u && fine.openZP[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b | 4u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
										if( dk == 1u && fine.openZM[fc] ) { uint8_t nb = static_cast<uint8_t>( 1u << ( b & ~4u ) ); if( ( aMask & nb ) && !( comp & nb ) ) nxt |= nb; }
									}
									comp |= nxt; fr = nxt;
								}
								visited |= comp;
								int cnt = __builtin_popcount( comp );
								if( cnt > bestCnt ) { bestCnt = cnt; bestComp = comp; }
							}
							if( bestComp ) {
								coarse.active[coarse.Idx( ci, cj, ck )] = 1u;
								for( uint32_t b = 0u; b < 8u; ++b )
									if( bestComp & ( 1u << b ) ) fine.prolongMask[fIdx[b]] = 1u;
							}
						}
					}
				}

				// Propagate coarse open faces
				for( uint32_t fk = 0u; fk < fine.nz; ++fk ) {
					for( uint32_t fj = 0u; fj < fine.ny; ++fj ) {
						for( uint32_t fi = 0u; fi < fine.nx; ++fi ) {
							const size_t fc = fine.Idx( fi, fj, fk );
							if( !fine.prolongMask[fc] ) continue;
							const uint32_t ci = fi / 2u, cj = fj / 2u, ck = fk / 2u;
							const size_t cc = coarse.Idx( ci, cj, ck );
							if( fi > 0u && fine.openXM[fc] && ( fi - 1u ) / 2u != ci && fine.prolongMask[fine.Idx( fi - 1u, fj, fk )] ) coarse.openXM[cc] = 1u;
							if( fi + 1u < fine.nx && fine.openXP[fc] && ( fi + 1u ) / 2u != ci && fine.prolongMask[fine.Idx( fi + 1u, fj, fk )] ) coarse.openXP[cc] = 1u;
							if( fj > 0u && fine.openYM[fc] && ( fj - 1u ) / 2u != cj && fine.prolongMask[fine.Idx( fi, fj - 1u, fk )] ) coarse.openYM[cc] = 1u;
							if( fj + 1u < fine.ny && fine.openYP[fc] && ( fj + 1u ) / 2u != cj && fine.prolongMask[fine.Idx( fi, fj + 1u, fk )] ) coarse.openYP[cc] = 1u;
							if( fk > 0u && fine.openZM[fc] && ( fk - 1u ) / 2u != ck && fine.prolongMask[fine.Idx( fi, fj, fk - 1u )] ) coarse.openZM[cc] = 1u;
							if( fk + 1u < fine.nz && fine.openZP[fc] && ( fk + 1u ) / 2u != ck && fine.prolongMask[fine.Idx( fi, fj, fk + 1u )] ) coarse.openZP[cc] = 1u;
						}
					}
				}
				hLvls.push_back( std::move( coarse ) );
			}

			// Allocate Metal buffers per level
			for( size_t li = 0u; li < hLvls.size(); ++li ) {
				MetalMgLevelBuffers mb;
				mb.nx = hLvls[li].nx; mb.ny = hLvls[li].ny; mb.nz = hLvls[li].nz;
				const size_t n = static_cast<size_t>( mb.nx ) * mb.ny * mb.nz;
				const size_t fBytes = n * sizeof( float );
				mb.diag = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aXM  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aXP  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aYM  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aYP  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aZM  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.aZP  = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.x    = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.b    = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				mb.r    = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
				if( !hLvls[li].prolongMask.empty() ) {
					mb.prolongMask = [dev newBufferWithBytes:hLvls[li].prolongMask.data()
													  length:hLvls[li].prolongMask.size()
													 options:MTLResourceStorageModeShared];
				}
				outMg.push_back( mb );
			}
		}

		static void EncodeVCycle(
			id<MTLComputeCommandEncoder> enc,
			PremixedMetalSession* s,
			size_t lvlIdx,
			uint32_t periodicMask )
		{
			MetalMgLevelBuffers& lvl = s->mg[lvlIdx];
			MetalMgLevelParams lp{};
			lp.nx = lvl.nx; lp.ny = lvl.ny; lp.nz = lvl.nz;
			lp.numCells = lvl.nx * lvl.ny * lvl.nz;
			lp.periodicMask = periodicMask;

			auto rbSweep = [&]( uint32_t col ) {
				lp.color = col;
				[enc setComputePipelineState:s->pMgRbgs];
				[enc setBytes:&lp length:sizeof( lp ) atIndex:0];
				[enc setBuffer:lvl.diag offset:0 atIndex:1];
				[enc setBuffer:lvl.aXM  offset:0 atIndex:2];
				[enc setBuffer:lvl.aXP  offset:0 atIndex:3];
				[enc setBuffer:lvl.aYM  offset:0 atIndex:4];
				[enc setBuffer:lvl.aYP  offset:0 atIndex:5];
				[enc setBuffer:lvl.aZM  offset:0 atIndex:6];
				[enc setBuffer:lvl.aZP  offset:0 atIndex:7];
				[enc setBuffer:lvl.b    offset:0 atIndex:8];
				[enc setBuffer:lvl.x    offset:0 atIndex:9];
				[enc dispatchThreads:MTLSizeMake( lvl.nx, lvl.ny, lvl.nz ) threadsPerThreadgroup:MTLSizeMake( 8, 8, 4 )];
			};

			if( lvlIdx + 1u == s->mg.size() ) {
				const uint32_t maxDim = std::max( lvl.nx, std::max( lvl.ny, lvl.nz ) );
				const int coarseSweeps = ( maxDim > 16u ) ? 32 : 12;
				for( int k = 0; k < coarseSweeps; ++k ) {
					rbSweep( 0u ); rbSweep( 1u );
					rbSweep( 1u ); rbSweep( 0u );
				}
				return;
			}

			// Pre-smooth (2 Red->Black sweeps)
			for( int k = 0; k < 2; ++k ) { rbSweep( 0u ); rbSweep( 1u ); }

			// Residual + restrict to coarse level
			MetalMgLevelBuffers& coarse = s->mg[lvlIdx + 1u];
			MetalMgLevelParams clp{};
			clp.nx = coarse.nx; clp.ny = coarse.ny; clp.nz = coarse.nz;
			clp.numCells = coarse.nx * coarse.ny * coarse.nz;
			clp.fineNx = lvl.nx; clp.fineNy = lvl.ny; clp.fineNz = lvl.nz;
			clp.periodicMask = periodicMask;

			[enc setComputePipelineState:s->pMgRestrict];
			[enc setBytes:&clp length:sizeof( clp ) atIndex:0];
			[enc setBuffer:lvl.prolongMask offset:0 atIndex:1];
			[enc setBuffer:lvl.diag offset:0 atIndex:2];
			[enc setBuffer:lvl.aXM  offset:0 atIndex:3];
			[enc setBuffer:lvl.aXP  offset:0 atIndex:4];
			[enc setBuffer:lvl.aYM  offset:0 atIndex:5];
			[enc setBuffer:lvl.aYP  offset:0 atIndex:6];
			[enc setBuffer:lvl.aZM  offset:0 atIndex:7];
			[enc setBuffer:lvl.aZP  offset:0 atIndex:8];
			[enc setBuffer:lvl.x    offset:0 atIndex:9];
			[enc setBuffer:lvl.b    offset:0 atIndex:10];
			[enc setBuffer:coarse.b offset:0 atIndex:11];
			[enc setBuffer:coarse.x offset:0 atIndex:12];
			[enc dispatchThreads:MTLSizeMake( coarse.nx, coarse.ny, coarse.nz ) threadsPerThreadgroup:MTLSizeMake( 8, 8, 4 )];

			// Recurse
			EncodeVCycle( enc, s, lvlIdx + 1u, periodicMask );

			// Prolongate x_f += P x_c
			[enc setComputePipelineState:s->pMgProlong];
			[enc setBytes:&clp length:sizeof( clp ) atIndex:0];
			[enc setBuffer:lvl.prolongMask offset:0 atIndex:1];
			[enc setBuffer:coarse.x offset:0 atIndex:2];
			[enc setBuffer:lvl.x    offset:0 atIndex:3];
			[enc dispatchThreads:MTLSizeMake( lvl.nx, lvl.ny, lvl.nz ) threadsPerThreadgroup:MTLSizeMake( 8, 8, 4 )];

			// Post-smooth (adjoint Black->Red order for SPD PCG preconditioner!)
			for( int k = 0; k < 2; ++k ) { rbSweep( 1u ); rbSweep( 0u ); }
		}
	}

	bool PremixedMetalBackendAvailable()
	{
		@autoreleasepool {
			id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
			return dev != nil;
		}
	}

	PremixedMetalSession* PremixedMetalCreate(
		const PremixedBurnerConfig& cfg,
		const PremixedCutCellGrid& grid,
		const PremixedBurnerState& initialState,
		std::string& error )
	{
		@autoreleasepool {
			id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
			if( !dev ) {
				error = "PremixedMetalCreate: no Metal device available";
				return nullptr;
			}
			id<MTLCommandQueue> queue = [dev newCommandQueue];
			if( !queue ) {
				error = "PremixedMetalCreate: failed to create MTLCommandQueue";
				return nullptr;
			}

			// Compile strict IEEE-754 Metal library (no fast-math!)
			MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
			if( @available( macOS 15.0, * ) ) {
				opts.mathMode = MTLMathModeSafe;
			} else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
				opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
			}
			NSString* src = [NSString stringWithFormat:@"%s%s", kPremixedMetalShaderPart1, kPremixedMetalShaderPart2];
			NSError* nsErr = nil;
			id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&nsErr];
			if( !lib ) {
				error = std::string( "PremixedMetalCreate: MSL compile error: " ) +
					( nsErr ? [[nsErr localizedDescription] UTF8String] : "unknown" );
				return nullptr;
			}

			auto* s = new PremixedMetalSession();
			s->device = dev;
			s->queue = queue;
			s->library = lib;
			s->cfg = cfg;
			s->grid = grid;
			s->stepIndex = initialState.stepIndex;
			s->simTimeS = initialState.simTimeS;
			s->statusFlags = initialState.statusFlags;

			// Build all compute pipelines
			auto loadAllPipes = [&]() -> bool {
				if( !( s->pDtfCore     = MakePipe( dev, lib, "k_dtf_core", error ) ) ) return false;
				if( !( s->pDtfDilate   = MakePipe( dev, lib, "k_dtf_dilate_axis", error ) ) ) return false;
				if( !( s->pDtfSmooth   = MakePipe( dev, lib, "k_dtf_smooth_wall", error ) ) ) return false;
				if( !( s->pDiffRhs     = MakePipe( dev, lib, "k_diffusion_rhs", error ) ) ) return false;
				if( !( s->pRkc1        = MakePipe( dev, lib, "k_rkc_stage1", error ) ) ) return false;
				if( !( s->pRkcJ        = MakePipe( dev, lib, "k_rkc_stage_j", error ) ) ) return false;
				if( !( s->pChemDiv     = MakePipe( dev, lib, "k_chemistry_and_div", error ) ) ) return false;
				if( !( s->pMomX        = MakePipe( dev, lib, "k_momentum_x", error ) ) ) return false;
				if( !( s->pMomY        = MakePipe( dev, lib, "k_momentum_y", error ) ) ) return false;
				if( !( s->pMomZ        = MakePipe( dev, lib, "k_momentum_z", error ) ) ) return false;
				if( !( s->pStampInflow = MakePipe( dev, lib, "k_stamp_inflows", error ) ) ) return false;
				if( !( s->pMgAssemble  = MakePipe( dev, lib, "k_mg_assemble_l0", error ) ) ) return false;
				if( !( s->pMgCoarsen   = MakePipe( dev, lib, "k_mg_coarsen", error ) ) ) return false;
				if( !( s->pMgRbgs      = MakePipe( dev, lib, "k_mg_rbgs", error ) ) ) return false;
				if( !( s->pMgApplyA    = MakePipe( dev, lib, "k_mg_apply_a", error ) ) ) return false;
				if( !( s->pMgRestrict  = MakePipe( dev, lib, "k_mg_residual_restrict", error ) ) ) return false;
				if( !( s->pMgProlong   = MakePipe( dev, lib, "k_mg_prolong", error ) ) ) return false;
				if( !( s->pPcgInitR    = MakePipe( dev, lib, "k_pcg_init_r", error ) ) ) return false;
				if( !( s->pPcgCopyZero = MakePipe( dev, lib, "k_pcg_copy_zero", error ) ) ) return false;
				if( !( s->pReduceDot   = MakePipe( dev, lib, "k_reduce_dot_part", error ) ) ) return false;
				if( !( s->pReduceFinal = MakePipe( dev, lib, "k_reduce_finalize", error ) ) ) return false;
				if( !( s->pPcgUpdateXR = MakePipe( dev, lib, "k_pcg_update_xr", error ) ) ) return false;
				if( !( s->pPcgUpdateP  = MakePipe( dev, lib, "k_pcg_update_p", error ) ) ) return false;
				if( !( s->pProjUX      = MakePipe( dev, lib, "k_project_u_x", error ) ) ) return false;
				if( !( s->pProjUY      = MakePipe( dev, lib, "k_project_u_y", error ) ) ) return false;
				if( !( s->pProjUZ      = MakePipe( dev, lib, "k_project_u_z", error ) ) ) return false;
				if( !( s->pAdvect      = MakePipe( dev, lib, "k_advect_and_refresh", error ) ) ) return false;
				return true;
			};
			if( !loadAllPipes() ) {
				delete s;
				return nullptr;
			}

			// Precompute exact NASA-9 + Cantera transport + HITEMP radiation 1D LUT (39 rows x 381 knots)
			std::vector<float> lut( 39u * kLutKnots, 0.0f );
			const FireSimulationGasOpacityRecord& gasOp = FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
			constexpr double kSigmaSB = 5.670374419e-8;
			constexpr double kAvogadro = 6.02214076e26;
			const double tInf = std::max( 300.0, cfg.ambientTempK );
			const double tInf4 = tInf * tInf * tInf * tInf;

			for( uint32_t ki = 0u; ki < kLutKnots; ++ki ) {
				const double T = static_cast<double>( kLutTMin ) + 10.0 * static_cast<double>( ki );
				for( unsigned int sp = 0u; sp < PremixedStateIndex::kCount; ++sp ) {
					const PremixedSpeciesId id = PremixedChemistryRecords::SpeciesForSlot( cfg.fuel, sp );
					lut[( 0u + sp ) * kLutKnots + ki]  = static_cast<float>( PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg( id, T ) );
					lut[( 7u + sp ) * kLutKnots + ki]  = static_cast<float>( PremixedChemistryRecords::SpecificCpJPerKgK( id, T ) );
					lut[( 14u + sp ) * kLutKnots + ki] = static_cast<float>( PremixedChemistryRecords::SpeciesBinaryDiffN2M2S( id, T, cfg.pressurePa ) );
					lut[( 21u + sp ) * kLutKnots + ki] = static_cast<float>( PremixedChemistryRecords::SpeciesViscosityPaS( id, T ) );
					lut[( 28u + sp ) * kLutKnots + ki] = static_cast<float>( PremixedChemistryRecords::SpeciesConductivityWMK( id, T ) );
				}
				lut[35u * kLutKnots + ki] = static_cast<float>( std::log( std::max( 1e-300, PremixedChemistryRecords::EquilibriumKcStep3( T ) ) ) );
				lut[36u * kLutKnots + ki] = static_cast<float>( std::log( std::max( 1e-300, PremixedChemistryRecords::EquilibriumKcStep4( T ) ) ) );

				// Per-mole-fraction HITEMP radiation [W / (m^3 * X_i)]
				if( T > tInf && gasOp.IsValid() ) {
					const double tLook = std::max( 300.0, std::min( 2500.0, T ) );
					const double nTot = ( cfg.pressurePa / ( PremixedConstants::kUniversalGasConstantJPerKmolK * T ) ) * kAvogadro;
					const double t4 = T * T * T * T;
					double sE = 0.0, sA = 0.0, d1 = 0.0, d2 = 0.0;
					if( gasOp.PlanckMeanCrossSectionM2PerMolecule( "CO2", tLook, tLook, sE, d1, d2 ) &&
						gasOp.PlanckMeanCrossSectionM2PerMolecule( "CO2", tLook, tInf, sA, d1, d2 ) ) {
						lut[37u * kLutKnots + ki] = static_cast<float>( std::max( 0.0, 4.0 * kSigmaSB * nTot * ( sE * t4 - sA * tInf4 ) ) );
					}
					if( gasOp.PlanckMeanCrossSectionM2PerMolecule( "H2O", tLook, tLook, sE, d1, d2 ) &&
						gasOp.PlanckMeanCrossSectionM2PerMolecule( "H2O", tLook, tInf, sA, d1, d2 ) ) {
						lut[38u * kLutKnots + ki] = static_cast<float>( std::max( 0.0, 4.0 * kSigmaSB * nTot * ( sE * t4 - sA * tInf4 ) ) );
					}
				}
			}
			s->bLut = [dev newBufferWithBytes:lut.data() length:lut.size() * sizeof( float ) options:MTLResourceStorageModeShared];

			// Populate MetalSimUniforms
			MetalSimUniforms& u = s->uniforms;
			std::memset( &u, 0, sizeof( u ) );
			u.nx = grid.nx; u.ny = grid.ny; u.nz = grid.nz;
			u.numCells = static_cast<uint32_t>( grid.NumCells() );
			const bool perX = ( grid.bcXMin == PremixedBoundaryKind::Periodic && grid.bcXMax == PremixedBoundaryKind::Periodic );
			const bool perY = ( grid.bcYMin == PremixedBoundaryKind::Periodic && grid.bcYMax == PremixedBoundaryKind::Periodic );
			const bool perZ = ( grid.bcZMin == PremixedBoundaryKind::Periodic && grid.bcZMax == PremixedBoundaryKind::Periodic );
			u.bcFlags = ( perX ? 1u : 0u ) | ( perY ? 2u : 0u ) | ( perZ ? 4u : 0u );
			u.bcOpenMask =
				( ( grid.bcXMin == PremixedBoundaryKind::OpenOutflow ) ? 1u : 0u ) |
				( ( grid.bcXMax == PremixedBoundaryKind::OpenOutflow ) ? 2u : 0u ) |
				( ( grid.bcYMin == PremixedBoundaryKind::OpenOutflow ) ? 4u : 0u ) |
				( ( grid.bcYMax == PremixedBoundaryKind::OpenOutflow ) ? 8u : 0u ) |
				( ( grid.bcZMin == PremixedBoundaryKind::OpenOutflow ) ? 16u : 0u ) |
				( ( grid.bcZMax == PremixedBoundaryKind::OpenOutflow ) ? 32u : 0u );
			u.chemSubsteps = std::max( 1u, cfg.chemSubsteps );
			u.rkcStages = std::max( 2u, cfg.rkcStages );
			u.dilateRadius = static_cast<uint32_t>( std::max( 1, std::min( 16, static_cast<int>( std::ceil( 1.2 * std::max( 1.0, cfg.thickeningF0 ) * cfg.deltaLRefM / grid.dx ) ) ) ) );
			u.flags = ( cfg.enableDynamicThickening ? 1u : 0u ) | ( cfg.enableRadiation ? 2u : 0u ) | ( cfg.enableVremanSGS ? 4u : 0u ) | ( cfg.fuel == PremixedFuelKind::Propane ? 8u : 0u );
			u.numInflows = static_cast<uint32_t>( grid.inflowFaces.size() );
			u.numSmallCells = static_cast<uint32_t>( grid.smallCells.size() );
			u.dx = static_cast<float>( grid.dx );
			u.invDx = static_cast<float>( 1.0 / grid.dx );
			u.invDx2 = static_cast<float>( 1.0 / ( grid.dx * grid.dx ) );
			u.pressurePa = static_cast<float>( cfg.pressurePa );
			u.ambientTempK = static_cast<float>( cfg.ambientTempK );
			u.F0 = static_cast<float>( std::max( 1.0, cfg.thickeningF0 ) );
			u.wallDampMinM = static_cast<float>( cfg.wallDampMinM );
			u.wallDampMaxM = static_cast<float>( cfg.wallDampMaxM );
			u.wallThickFloor = static_cast<float>( cfg.wallThickeningFloor );
			u.invOmega1Ref5 = static_cast<float>( 5.0 / std::max( 1e-6, cfg.omega1Ref ) );
			u.gravX = static_cast<float>( cfg.gravityX );
			u.gravY = static_cast<float>( cfg.gravityY );
			u.gravZ = static_cast<float>( cfg.gravityZ );
			u.cVreman = static_cast<float>( 2.5 * cfg.vremanCoeff * cfg.vremanCoeff );
			u.originZ = static_cast<float>( grid.originZ );
			u.flashbackOmega1Thresh = static_cast<float>( cfg.flashbackOmega1Threshold );

			double yIn[7], yAm[7];
			PremixedChemistryRecords::BuildFuelAirMassFractions( cfg.fuel, cfg.phiPrimary, yIn );
			PremixedChemistryRecords::BuildFuelAirMassFractions( cfg.fuel, 0.0, yAm );
			u.rhoInlet = static_cast<float>( PremixedChemistryRecords::IdealGasDensityKgPerM3( cfg.fuel, yIn, cfg.inletTempK, cfg.pressurePa ) );
			u.hInlet   = static_cast<float>( PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( cfg.fuel, yIn, cfg.inletTempK ) );
			u.rhoAmb   = static_cast<float>( PremixedChemistryRecords::IdealGasDensityKgPerM3( cfg.fuel, yAm, cfg.ambientTempK, cfg.pressurePa ) );
			u.hAmb     = static_cast<float>( PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( cfg.fuel, yAm, cfg.ambientTempK ) );
			for( unsigned int sp = 0u; sp < 7u; ++sp ) {
				const PremixedSpeciesId id = PremixedChemistryRecords::SpeciesForSlot( cfg.fuel, sp );
				const double w = PremixedChemistryRecords::MolecularWeightKgPerKmol( id );
				u.W[sp] = static_cast<float>( w );
				u.invW[sp] = static_cast<float>( 1.0 / w );
				u.yInlet[sp] = static_cast<float>( yIn[sp] );
				u.yAmb[sp]   = static_cast<float>( yAm[sp] );
				u.hf300[sp]  = static_cast<float>( PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg( id, 300.0 ) );
			}
			u.nC_fuel = static_cast<float>( PremixedChemistryRecords::FuelCarbonAtoms( cfg.fuel ) );
			u.nH_fuel = static_cast<float>( PremixedChemistryRecords::FuelHydrogenAtoms( cfg.fuel ) );
			u.zStoich = static_cast<float>( PremixedChemistryRecords::StoichiometricMixtureFraction( cfg.fuel ) );

			u.A1 = static_cast<float>( cfg.kinetics.A1 ); u.Ea1 = static_cast<float>( cfg.kinetics.Ea1 );
			u.nFuel1 = static_cast<float>( cfg.kinetics.nFuel1 ); u.nO2_1 = static_cast<float>( cfg.kinetics.nO2_1 );
			u.A2 = static_cast<float>( cfg.kinetics.A2 ); u.Ea2 = static_cast<float>( cfg.kinetics.Ea2 );
			u.A3 = static_cast<float>( cfg.kinetics.A3 ); u.Ea3 = static_cast<float>( cfg.kinetics.Ea3 );
			u.A4 = static_cast<float>( cfg.kinetics.A4 ); u.Ea4 = static_cast<float>( cfg.kinetics.Ea4 );
			for( unsigned int m = 0u; m < 5u; ++m ) {
				u.f1Amp[m]    = static_cast<float>( cfg.kinetics.f1.amp[m] );
				u.f1Center[m] = static_cast<float>( cfg.kinetics.f1.center[m] );
				u.f1Width[m]  = static_cast<float>( cfg.kinetics.f1.width[m] );
			}
			u.f1ClampLo = static_cast<float>( cfg.kinetics.f1.clampLo );
			u.f1ClampHi = static_cast<float>( cfg.kinetics.f1.clampHi );
			u.f1ClampTaper = static_cast<float>( cfg.kinetics.f1.clampTaper );

			// Upload static cut-cell geometry buffers
			const size_t N = grid.NumCells();
			s->bAlpha     = [dev newBufferWithBytes:grid.alpha.data() length:N * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bThetaX    = [dev newBufferWithBytes:grid.thetaX.data() length:grid.thetaX.size() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bThetaY    = [dev newBufferWithBytes:grid.thetaY.data() length:grid.thetaY.size() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bThetaZ    = [dev newBufferWithBytes:grid.thetaZ.data() length:grid.thetaZ.size() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bInMaskX   = [dev newBufferWithBytes:grid.inflowMaskX.data() length:grid.inflowMaskX.size() options:MTLResourceStorageModeShared];
			s->bInMaskY   = [dev newBufferWithBytes:grid.inflowMaskY.data() length:grid.inflowMaskY.size() options:MTLResourceStorageModeShared];
			s->bInMaskZ   = [dev newBufferWithBytes:grid.inflowMaskZ.data() length:grid.inflowMaskZ.size() options:MTLResourceStorageModeShared];
			s->bWallArea  = [dev newBufferWithBytes:grid.wallArea.data() length:N * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bWallDist  = [dev newBufferWithBytes:grid.wallDist.data() length:N * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bWallTempK = [dev newBufferWithBytes:grid.wallTempK.data() length:N * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bSolidDist = [dev newBufferWithBytes:grid.solidDist.data() length:N * sizeof( float ) options:MTLResourceStorageModeShared];

			if( !grid.inflowFaces.empty() ) {
				std::vector<MetalInflowGPU> infs( grid.inflowFaces.size() );
				for( size_t i = 0u; i < grid.inflowFaces.size(); ++i ) {
					infs[i].axis = grid.inflowFaces[i].axis;
					infs[i].i = grid.inflowFaces[i].i;
					infs[i].j = grid.inflowFaces[i].j;
					infs[i].k = grid.inflowFaces[i].k;
					infs[i].vel = grid.inflowFaces[i].velocityMPerS;
					infs[i].fluidSide = grid.inflowFaces[i].fluidSide;
				}
				s->bInflows = [dev newBufferWithBytes:infs.data() length:infs.size() * sizeof( MetalInflowGPU ) options:MTLResourceStorageModeShared];
			} else {
				MetalInflowGPU dummy{};
				s->bInflows = [dev newBufferWithBytes:&dummy length:sizeof( dummy ) options:MTLResourceStorageModeShared];
			}

			// Allocate primary state buffers (shared unified memory for fast zero-copy host readback)
			const size_t fBytes = N * sizeof( float );
			const size_t ryBytes = 7u * fBytes;
			s->bRhoY     = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModeShared];
			s->bRhoYNext = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bH        = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];
			s->bHNext    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bT        = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];
			s->bF        = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];
			s->bOmega1   = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];
			s->bP        = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];

			s->bUX     = [dev newBufferWithLength:grid.NumFacesX() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bUY     = [dev newBufferWithLength:grid.NumFacesY() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bUZ     = [dev newBufferWithLength:grid.NumFacesZ() * sizeof( float ) options:MTLResourceStorageModeShared];
			s->bUXStar = [dev newBufferWithLength:grid.NumFacesX() * sizeof( float ) options:MTLResourceStorageModePrivate];
			s->bUYStar = [dev newBufferWithLength:grid.NumFacesY() * sizeof( float ) options:MTLResourceStorageModePrivate];
			s->bUZStar = [dev newBufferWithLength:grid.NumFacesZ() * sizeof( float ) options:MTLResourceStorageModePrivate];

			// Scratch buffers (GPU-private)
			s->bDtfA    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bDtfB    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bRYJm1   = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bRYJm2   = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bRYCur   = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bF0RY    = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bFCurRY  = [dev newBufferWithLength:ryBytes options:MTLResourceStorageModePrivate];
			s->bHJm1    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bHJm2    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bHCur    = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bF0H     = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bFCurH   = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bTStage  = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bCellRho = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bCellDiv = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bCellMu  = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModePrivate];
			s->bCellHrr = [dev newBufferWithLength:fBytes  options:MTLResourceStorageModeShared];

			// MGCG hierarchy & PCG buffers
			BuildStaticMgTopology( grid, cfg.mgMaxLevels, dev, s->mg );
			s->bPcgR        = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
			s->bPcgP        = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
			s->bPcgAp       = [dev newBufferWithLength:fBytes options:MTLResourceStorageModePrivate];
			s->bDotPartials = [dev newBufferWithLength:kReduceGroups * sizeof( float ) options:MTLResourceStorageModePrivate];
			s->bPcgScalars  = [dev newBufferWithLength:sizeof( MetalPcgScalars ) options:MTLResourceStorageModeShared];

			// Upload initial state into shared buffers
			if( !PremixedMetalUploadState( s, initialState, error ) ) {
				delete s;
				return nullptr;
			}
			return s;
		}
	}

	bool PremixedMetalUploadState(
		PremixedMetalSession* s,
		const PremixedBurnerState& st,
		std::string& error )
	{
		if( !s ) { error = "null Metal session"; return false; }
		const size_t N = s->grid.NumCells();
		float* ryPtr = reinterpret_cast<float*>( [s->bRhoY contents] );
		for( unsigned int k = 0u; k < 7u; ++k ) {
			std::memcpy( ryPtr + k * N, st.rhoY[k].data(), N * sizeof( float ) );
		}
		std::memcpy( [s->bH contents],      st.H.data(),      N * sizeof( float ) );
		std::memcpy( [s->bT contents],      st.T.data(),      N * sizeof( float ) );
		std::memcpy( [s->bF contents],      st.F.data(),      N * sizeof( float ) );
		std::memcpy( [s->bOmega1 contents], st.omega1.data(), N * sizeof( float ) );
		std::memcpy( [s->bP contents],      st.p.data(),      N * sizeof( float ) );
		std::memcpy( [s->bUX contents],     st.uX.data(),     st.uX.size() * sizeof( float ) );
		std::memcpy( [s->bUY contents],     st.uY.data(),     st.uY.size() * sizeof( float ) );
		std::memcpy( [s->bUZ contents],     st.uZ.data(),     st.uZ.size() * sizeof( float ) );
		s->stepIndex = st.stepIndex;
		s->simTimeS = st.simTimeS;
		s->statusFlags = st.statusFlags;
		return true;
	}

	bool PremixedMetalDownloadState(
		PremixedMetalSession* s,
		PremixedBurnerState& st,
		std::string& error )
	{
		if( !s ) { error = "null Metal session"; return false; }
		const size_t N = s->grid.NumCells();
		st.Allocate( s->grid );
		const float* ryPtr = reinterpret_cast<const float*>( [s->bRhoY contents] );
		for( unsigned int k = 0u; k < 7u; ++k ) {
			std::memcpy( st.rhoY[k].data(), ryPtr + k * N, N * sizeof( float ) );
		}
		std::memcpy( st.H.data(),      [s->bH contents],      N * sizeof( float ) );
		std::memcpy( st.T.data(),      [s->bT contents],      N * sizeof( float ) );
		std::memcpy( st.F.data(),      [s->bF contents],      N * sizeof( float ) );
		std::memcpy( st.omega1.data(), [s->bOmega1 contents], N * sizeof( float ) );
		std::memcpy( st.p.data(),      [s->bP contents],      N * sizeof( float ) );
		std::memcpy( st.uX.data(),     [s->bUX contents],     st.uX.size() * sizeof( float ) );
		std::memcpy( st.uY.data(),     [s->bUY contents],     st.uY.size() * sizeof( float ) );
		std::memcpy( st.uZ.data(),     [s->bUZ contents],     st.uZ.size() * sizeof( float ) );
		st.stepIndex = s->stepIndex;
		st.simTimeS = s->simTimeS;
		st.statusFlags = s->statusFlags;
		return true;
	}

	bool PremixedMetalStepBatch(
		PremixedMetalSession* s,
		uint32_t numSteps,
		double fixedDtS,
		PremixedStepDiagnostics& outLastDiag,
		std::string& error )
	{
		if( !s ) { error = "null Metal session"; return false; }
		@autoreleasepool {
			const uint32_t nx = s->grid.nx, ny = s->grid.ny, nz = s->grid.nz;
			const uint32_t N = static_cast<uint32_t>( s->grid.NumCells() );
			s->uniforms.dt = static_cast<float>( fixedDtS );

			// Precompute RKC2 coefficients for this dt
			const uint32_t rkcS = std::max( 2u, s->cfg.rkcStages );
			const double eps = 2.0 / 13.0;
			const double w0 = 1.0 + eps / ( static_cast<double>( rkcS ) * static_cast<double>( rkcS ) );
			std::vector<double> T( rkcS + 1u ), Tp( rkcS + 1u ), Tpp( rkcS + 1u ), b( rkcS + 1u );
			T[0] = 1.0; Tp[0] = 0.0; Tpp[0] = 0.0;
			T[1] = w0;  Tp[1] = 1.0; Tpp[1] = 0.0;
			for( uint32_t j = 2u; j <= rkcS; ++j ) {
				T[j]   = 2.0 * w0 * T[j - 1u] - T[j - 2u];
				Tp[j]  = 2.0 * T[j - 1u] + 2.0 * w0 * Tp[j - 1u] - Tp[j - 2u];
				Tpp[j] = 4.0 * Tp[j - 1u] + 2.0 * w0 * Tpp[j - 1u] - Tpp[j - 2u];
				b[j]   = Tpp[j] / ( Tp[j] * Tp[j] );
			}
			const double w1 = Tp[rkcS] / Tpp[rkcS];
			b[0] = b[2]; b[1] = b[2];

			std::vector<MetalRkcStageParams> stParams( rkcS + 1u );
			stParams[1].muTildeDt = static_cast<float>( b[1] * w1 * fixedDtS );
			for( uint32_t j = 2u; j <= rkcS; ++j ) {
				const double mu = 2.0 * w0 * b[j] / b[j - 1u];
				const double nu = -b[j] / b[j - 2u];
				const double muT = 2.0 * w1 * b[j] / b[j - 1u];
				const double gamT = -( 1.0 - b[j - 1u] * T[j - 1u] ) * muT;
				stParams[j].c0 = static_cast<float>( 1.0 - mu - nu );
				stParams[j].mu = static_cast<float>( mu );
				stParams[j].nu = static_cast<float>( nu );
				stParams[j].muTildeDt = static_cast<float>( muT * fixedDtS );
				stParams[j].gammaTildeDt = static_cast<float>( gamT * fixedDtS );
			}

			// Submit in chunks of <= 16 steps per command buffer so GPU watchdog never fires,
			// with ZERO waitUntilCompleted between steps inside the batch!
			constexpr uint32_t kStepsPerCmdBuf = 16u;
			id<MTLCommandBuffer> lastCmdBuf = nil;

			for( uint32_t baseStep = 0u; baseStep < numSteps; baseStep += kStepsPerCmdBuf ) {
				const uint32_t chunk = std::min( kStepsPerCmdBuf, numSteps - baseStep );
				id<MTLCommandBuffer> cmd = [s->queue commandBuffer];
				id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];

				for( uint32_t st = 0u; st < chunk; ++st ) {
					// 1. Dynamic thickening F(x)
					if( s->uniforms.F0 > 1.0001f && ( s->uniforms.flags & 1u ) != 0u ) {
						[enc setComputePipelineState:s->pDtfCore];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBuffer:s->bAlpha offset:0 atIndex:1];
						[enc setBuffer:s->bOmega1 offset:0 atIndex:2];
						[enc setBuffer:s->bDtfA offset:0 atIndex:3];
						Dispatch1D( enc, s->pDtfCore, N );

						uint32_t ax0 = 0u, ax1 = 1u, ax2 = 2u;
						[enc setComputePipelineState:s->pDtfDilate];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBytes:&ax0 length:sizeof( ax0 ) atIndex:1];
						[enc setBuffer:s->bDtfA offset:0 atIndex:2];
						[enc setBuffer:s->bDtfB offset:0 atIndex:3];
						Dispatch3D( enc, s->pDtfDilate, nx, ny, nz );

						[enc setBytes:&ax1 length:sizeof( ax1 ) atIndex:1];
						[enc setBuffer:s->bDtfB offset:0 atIndex:2];
						[enc setBuffer:s->bDtfA offset:0 atIndex:3];
						Dispatch3D( enc, s->pDtfDilate, nx, ny, nz );

						[enc setBytes:&ax2 length:sizeof( ax2 ) atIndex:1];
						[enc setBuffer:s->bDtfA offset:0 atIndex:2];
						[enc setBuffer:s->bDtfB offset:0 atIndex:3];
						Dispatch3D( enc, s->pDtfDilate, nx, ny, nz );

						[enc setComputePipelineState:s->pDtfSmooth];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBuffer:s->bAlpha offset:0 atIndex:1];
						[enc setBuffer:s->bSolidDist offset:0 atIndex:2];
						[enc setBuffer:s->bDtfB offset:0 atIndex:3];
						[enc setBuffer:s->bF offset:0 atIndex:4];
						Dispatch3D( enc, s->pDtfSmooth, nx, ny, nz );
					}

					// 2. Fixed-stage RKC2 conservative diffusion + wall heat loss (updating T_stage each stage!)
					auto encodeDiff = [&]( id<MTLBuffer> inRY, id<MTLBuffer> inT, id<MTLBuffer> outRY, id<MTLBuffer> outH ) {
						[enc setComputePipelineState:s->pDiffRhs];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBuffer:s->bLut offset:0 atIndex:1];
						[enc setBuffer:s->bAlpha offset:0 atIndex:2];
						[enc setBuffer:s->bThetaX offset:0 atIndex:3];
						[enc setBuffer:s->bThetaY offset:0 atIndex:4];
						[enc setBuffer:s->bThetaZ offset:0 atIndex:5];
						[enc setBuffer:s->bInMaskX offset:0 atIndex:6];
						[enc setBuffer:s->bInMaskY offset:0 atIndex:7];
						[enc setBuffer:s->bInMaskZ offset:0 atIndex:8];
						[enc setBuffer:s->bWallArea offset:0 atIndex:9];
						[enc setBuffer:s->bWallDist offset:0 atIndex:10];
						[enc setBuffer:s->bWallTempK offset:0 atIndex:11];
						[enc setBuffer:s->bF offset:0 atIndex:12];
						[enc setBuffer:inT offset:0 atIndex:13];
						[enc setBuffer:inRY offset:0 atIndex:14];
						[enc setBuffer:outRY offset:0 atIndex:15];
						[enc setBuffer:outH offset:0 atIndex:16];
						Dispatch3D( enc, s->pDiffRhs, nx, ny, nz );
					};

					encodeDiff( s->bRhoY, s->bT, s->bF0RY, s->bF0H );

					[enc setComputePipelineState:s->pRkc1];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBytes:&stParams[1] length:sizeof( MetalRkcStageParams ) atIndex:1];
					[enc setBuffer:s->bLut offset:0 atIndex:2];
					[enc setBuffer:s->bAlpha offset:0 atIndex:3];
					[enc setBuffer:s->bRhoY offset:0 atIndex:4];
					[enc setBuffer:s->bH offset:0 atIndex:5];
					[enc setBuffer:s->bT offset:0 atIndex:6];
					[enc setBuffer:s->bF0RY offset:0 atIndex:7];
					[enc setBuffer:s->bF0H offset:0 atIndex:8];
					[enc setBuffer:s->bRYJm1 offset:0 atIndex:9];
					[enc setBuffer:s->bHJm1 offset:0 atIndex:10];
					[enc setBuffer:s->bRYJm2 offset:0 atIndex:11];
					[enc setBuffer:s->bHJm2 offset:0 atIndex:12];
					[enc setBuffer:s->bTStage offset:0 atIndex:13];
					Dispatch1D( enc, s->pRkc1, N );

					id<MTLBuffer> jm1RY = s->bRYJm1, jm2RY = s->bRYJm2, curRY = s->bRYCur;
					id<MTLBuffer> jm1H  = s->bHJm1,  jm2H  = s->bHJm2,  curH  = s->bHCur;
					for( uint32_t j = 2u; j <= rkcS; ++j ) {
						encodeDiff( jm1RY, s->bTStage, s->bFCurRY, s->bFCurH );
						id<MTLBuffer> dstRY = ( j == rkcS ) ? s->bRhoYNext : curRY;
						id<MTLBuffer> dstH  = ( j == rkcS ) ? s->bHNext    : curH;
						[enc setComputePipelineState:s->pRkcJ];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBytes:&stParams[j] length:sizeof( MetalRkcStageParams ) atIndex:1];
						[enc setBuffer:s->bLut offset:0 atIndex:2];
						[enc setBuffer:s->bAlpha offset:0 atIndex:3];
						[enc setBuffer:s->bRhoY offset:0 atIndex:4];
						[enc setBuffer:s->bH offset:0 atIndex:5];
						[enc setBuffer:jm1RY offset:0 atIndex:6];
						[enc setBuffer:jm1H offset:0 atIndex:7];
						[enc setBuffer:jm2RY offset:0 atIndex:8];
						[enc setBuffer:jm2H offset:0 atIndex:9];
						[enc setBuffer:s->bF0RY offset:0 atIndex:10];
						[enc setBuffer:s->bF0H offset:0 atIndex:11];
						[enc setBuffer:s->bFCurRY offset:0 atIndex:12];
						[enc setBuffer:s->bFCurH offset:0 atIndex:13];
						[enc setBuffer:dstRY offset:0 atIndex:14];
						[enc setBuffer:dstH offset:0 atIndex:15];
						[enc setBuffer:s->bTStage offset:0 atIndex:16];
						Dispatch1D( enc, s->pRkcJ, N );
						if( j < rkcS ) {
							id<MTLBuffer> tmpRY = jm2RY; jm2RY = jm1RY; jm1RY = curRY; curRY = tmpRY;
							id<MTLBuffer> tmpH  = jm2H;  jm2H  = jm1H;  jm1H  = curH;  curH  = tmpH;
						}
					}

					// 3. Stiff 4x4 chemistry + HITEMP radiation + low-Mach dilatation (operates in-place on bRhoYNext/bHNext)
					[enc setComputePipelineState:s->pChemDiv];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBuffer:s->bLut offset:0 atIndex:1];
					[enc setBuffer:s->bAlpha offset:0 atIndex:2];
					[enc setBuffer:s->bF offset:0 atIndex:3];
					[enc setBuffer:s->bRhoYNext offset:0 atIndex:4];
					[enc setBuffer:s->bHNext offset:0 atIndex:5];
					[enc setBuffer:s->bT offset:0 atIndex:6];
					[enc setBuffer:s->bOmega1 offset:0 atIndex:7];
					[enc setBuffer:s->bCellRho offset:0 atIndex:8];
					[enc setBuffer:s->bCellDiv offset:0 atIndex:9];
					[enc setBuffer:s->bCellMu offset:0 atIndex:10];
					[enc setBuffer:s->bCellHrr offset:0 atIndex:11];
					Dispatch3D( enc, s->pChemDiv, nx, ny, nz );

					// 4. Staggered MAC Momentum Predictor
					[enc setComputePipelineState:s->pMomX];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBuffer:s->bAlpha offset:0 atIndex:1];
					[enc setBuffer:s->bThetaX offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskX offset:0 atIndex:3];
					[enc setBuffer:s->bWallArea offset:0 atIndex:4];
					[enc setBuffer:s->bWallDist offset:0 atIndex:5];
					[enc setBuffer:s->bCellRho offset:0 atIndex:6];
					[enc setBuffer:s->bCellMu offset:0 atIndex:7];
					[enc setBuffer:s->bUX offset:0 atIndex:8];
					[enc setBuffer:s->bUY offset:0 atIndex:9];
					[enc setBuffer:s->bUZ offset:0 atIndex:10];
					[enc setBuffer:s->bUXStar offset:0 atIndex:11];
					Dispatch3D( enc, s->pMomX, nx + 1u, ny, nz );

					[enc setComputePipelineState:s->pMomY];
					[enc setBuffer:s->bThetaY offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskY offset:0 atIndex:3];
					[enc setBuffer:s->bUYStar offset:0 atIndex:11];
					Dispatch3D( enc, s->pMomY, nx, ny + 1u, nz );

					[enc setComputePipelineState:s->pMomZ];
					[enc setBuffer:s->bThetaZ offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskZ offset:0 atIndex:3];
					[enc setBuffer:s->bUZStar offset:0 atIndex:11];
					Dispatch3D( enc, s->pMomZ, nx, ny, nz + 1u );

					if( s->uniforms.numInflows > 0u ) {
						[enc setComputePipelineState:s->pStampInflow];
						[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
						[enc setBuffer:s->bInflows offset:0 atIndex:1];
						[enc setBuffer:s->bUXStar offset:0 atIndex:2];
						[enc setBuffer:s->bUYStar offset:0 atIndex:3];
						[enc setBuffer:s->bUZStar offset:0 atIndex:4];
						Dispatch1D( enc, s->pStampInflow, s->uniforms.numInflows );
					}

					// 5. 100% GPU-Resident Topology-Aware Galerkin MGCG Pressure Projection
					MetalMgLevelBuffers& L0 = s->mg[0];
					[enc setComputePipelineState:s->pMgAssemble];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBuffer:s->bAlpha offset:0 atIndex:1];
					[enc setBuffer:s->bThetaX offset:0 atIndex:2];
					[enc setBuffer:s->bThetaY offset:0 atIndex:3];
					[enc setBuffer:s->bThetaZ offset:0 atIndex:4];
					[enc setBuffer:s->bInMaskX offset:0 atIndex:5];
					[enc setBuffer:s->bInMaskY offset:0 atIndex:6];
					[enc setBuffer:s->bInMaskZ offset:0 atIndex:7];
					[enc setBuffer:s->bCellRho offset:0 atIndex:8];
					[enc setBuffer:s->bCellDiv offset:0 atIndex:9];
					[enc setBuffer:s->bUXStar offset:0 atIndex:10];
					[enc setBuffer:s->bUYStar offset:0 atIndex:11];
					[enc setBuffer:s->bUZStar offset:0 atIndex:12];
					[enc setBuffer:L0.diag offset:0 atIndex:13];
					[enc setBuffer:L0.aXM offset:0 atIndex:14];
					[enc setBuffer:L0.aXP offset:0 atIndex:15];
					[enc setBuffer:L0.aYM offset:0 atIndex:16];
					[enc setBuffer:L0.aYP offset:0 atIndex:17];
					[enc setBuffer:L0.aZM offset:0 atIndex:18];
					[enc setBuffer:L0.aZP offset:0 atIndex:19];
					[enc setBuffer:L0.r offset:0 atIndex:20]; // L0.r temporarily holds RHS b
					Dispatch3D( enc, s->pMgAssemble, nx, ny, nz );

					// Coarsen A_c = P^T A_f P through static topology hierarchy
					for( size_t li = 1u; li < s->mg.size(); ++li ) {
						MetalMgLevelBuffers& f = s->mg[li - 1u];
						MetalMgLevelBuffers& c = s->mg[li];
						MetalMgLevelParams clp{};
						clp.nx = c.nx; clp.ny = c.ny; clp.nz = c.nz;
						clp.numCells = c.nx * c.ny * c.nz;
						clp.fineNx = f.nx; clp.fineNy = f.ny; clp.fineNz = f.nz;
						clp.periodicMask = s->uniforms.bcFlags;
						[enc setComputePipelineState:s->pMgCoarsen];
						[enc setBytes:&clp length:sizeof( clp ) atIndex:0];
						[enc setBuffer:f.prolongMask offset:0 atIndex:1];
						[enc setBuffer:f.diag offset:0 atIndex:2];
						[enc setBuffer:f.aXM offset:0 atIndex:3];
						[enc setBuffer:f.aXP offset:0 atIndex:4];
						[enc setBuffer:f.aYM offset:0 atIndex:5];
						[enc setBuffer:f.aYP offset:0 atIndex:6];
						[enc setBuffer:f.aZM offset:0 atIndex:7];
						[enc setBuffer:f.aZP offset:0 atIndex:8];
						[enc setBuffer:c.diag offset:0 atIndex:9];
						[enc setBuffer:c.aXM offset:0 atIndex:10];
						[enc setBuffer:c.aXP offset:0 atIndex:11];
						[enc setBuffer:c.aYM offset:0 atIndex:12];
						[enc setBuffer:c.aYP offset:0 atIndex:13];
						[enc setBuffer:c.aZM offset:0 atIndex:14];
						[enc setBuffer:c.aZP offset:0 atIndex:15];
						Dispatch3D( enc, s->pMgCoarsen, c.nx, c.ny, c.nz );
					}

					// Initialize PCG residual r = rhs - A * pWarmStart
					MetalMgLevelParams lp0{};
					lp0.nx = nx; lp0.ny = ny; lp0.nz = nz; lp0.numCells = N; lp0.periodicMask = s->uniforms.bcFlags;
					[enc setComputePipelineState:s->pMgApplyA];
					[enc setBytes:&lp0 length:sizeof( lp0 ) atIndex:0];
					[enc setBuffer:L0.diag offset:0 atIndex:1];
					[enc setBuffer:L0.aXM offset:0 atIndex:2];
					[enc setBuffer:L0.aXP offset:0 atIndex:3];
					[enc setBuffer:L0.aYM offset:0 atIndex:4];
					[enc setBuffer:L0.aYP offset:0 atIndex:5];
					[enc setBuffer:L0.aZM offset:0 atIndex:6];
					[enc setBuffer:L0.aZP offset:0 atIndex:7];
					[enc setBuffer:s->bP offset:0 atIndex:8];
					[enc setBuffer:s->bPcgAp offset:0 atIndex:9];
					Dispatch3D( enc, s->pMgApplyA, nx, ny, nz );

					// bNorm2 for final diagnostic
					if( baseStep + st + 1u == numSteps ) {
						DispatchReduceDot( enc, s, N, L0.r, L0.r, 3u );
					}

					// s->bPcgR = rhs - A*p, L0.x = 0, L0.b = s->bPcgR
					[enc setComputePipelineState:s->pPcgInitR];
					[enc setBytes:&N length:sizeof( N ) atIndex:0];
					[enc setBuffer:L0.r offset:0 atIndex:1];
					[enc setBuffer:s->bPcgAp offset:0 atIndex:2];
					[enc setBuffer:s->bPcgR offset:0 atIndex:3];
					[enc setBuffer:L0.x offset:0 atIndex:4];
					Dispatch1D( enc, s->pPcgInitR, N );

					// Copy s->bPcgR -> L0.b and zero L0.x for first V-cycle
					[enc setComputePipelineState:s->pPcgCopyZero];
					[enc setBytes:&N length:sizeof( N ) atIndex:0];
					[enc setBuffer:s->bPcgR offset:0 atIndex:1];
					[enc setBuffer:L0.b offset:0 atIndex:2];
					[enc setBuffer:L0.x offset:0 atIndex:3];
					Dispatch1D( enc, s->pPcgCopyZero, N );

					EncodeVCycle( enc, s, 0u, s->uniforms.bcFlags );

					// pDir = z (L0.x)
					[enc setComputePipelineState:s->pPcgCopyZero];
					[enc setBytes:&N length:sizeof( N ) atIndex:0];
					[enc setBuffer:L0.x offset:0 atIndex:1];
					[enc setBuffer:s->bPcgP offset:0 atIndex:2];
					[enc setBuffer:s->bPcgAp offset:0 atIndex:3];
					Dispatch1D( enc, s->pPcgCopyZero, N );

					DispatchReduceDot( enc, s, N, s->bPcgR, L0.x, 0u ); // rzOld = r . z

					// Fixed-count GPU-resident PCG loop (zero host sync!)
					const uint32_t pcgIters = std::max( 4u, std::min( 40u, s->cfg.mgMaxIterations ) );
					for( uint32_t pi = 0u; pi < pcgIters; ++pi ) {
						[enc setComputePipelineState:s->pMgApplyA];
						[enc setBytes:&lp0 length:sizeof( lp0 ) atIndex:0];
						[enc setBuffer:L0.diag offset:0 atIndex:1];
						[enc setBuffer:L0.aXM offset:0 atIndex:2];
						[enc setBuffer:L0.aXP offset:0 atIndex:3];
						[enc setBuffer:L0.aYM offset:0 atIndex:4];
						[enc setBuffer:L0.aYP offset:0 atIndex:5];
						[enc setBuffer:L0.aZM offset:0 atIndex:6];
						[enc setBuffer:L0.aZP offset:0 atIndex:7];
						[enc setBuffer:s->bPcgP offset:0 atIndex:8];
						[enc setBuffer:s->bPcgAp offset:0 atIndex:9];
						Dispatch3D( enc, s->pMgApplyA, nx, ny, nz );

						DispatchReduceDot( enc, s, N, s->bPcgP, s->bPcgAp, 1u ); // pAp & alpha

						[enc setComputePipelineState:s->pPcgUpdateXR];
						[enc setBytes:&N length:sizeof( N ) atIndex:0];
						[enc setBuffer:s->bPcgScalars offset:0 atIndex:1];
						[enc setBuffer:s->bPcgP offset:0 atIndex:2];
						[enc setBuffer:s->bPcgAp offset:0 atIndex:3];
						[enc setBuffer:s->bP offset:0 atIndex:4];
						[enc setBuffer:s->bPcgR offset:0 atIndex:5];
						[enc setBuffer:L0.x offset:0 atIndex:6];
						Dispatch1D( enc, s->pPcgUpdateXR, N );

						if( pi + 1u < pcgIters ) {
							[enc setComputePipelineState:s->pPcgCopyZero];
							[enc setBytes:&N length:sizeof( N ) atIndex:0];
							[enc setBuffer:s->bPcgR offset:0 atIndex:1];
							[enc setBuffer:L0.b offset:0 atIndex:2];
							[enc setBuffer:L0.x offset:0 atIndex:3];
							Dispatch1D( enc, s->pPcgCopyZero, N );

							EncodeVCycle( enc, s, 0u, s->uniforms.bcFlags );
							DispatchReduceDot( enc, s, N, s->bPcgR, L0.x, 2u ); // rzNew & beta

							[enc setComputePipelineState:s->pPcgUpdateP];
							[enc setBytes:&N length:sizeof( N ) atIndex:0];
							[enc setBuffer:s->bPcgScalars offset:0 atIndex:1];
							[enc setBuffer:L0.x offset:0 atIndex:2];
							[enc setBuffer:s->bPcgP offset:0 atIndex:3];
							Dispatch1D( enc, s->pPcgUpdateP, N );
						}
					}

					if( baseStep + st + 1u == numSteps ) {
						DispatchReduceDot( enc, s, N, s->bPcgR, s->bPcgR, 4u );
					}

					// Project velocities uStar -> u (copy uStar -> u after correcting uStar in place)
					[enc setComputePipelineState:s->pProjUX];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBuffer:s->bAlpha offset:0 atIndex:1];
					[enc setBuffer:s->bThetaX offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskX offset:0 atIndex:3];
					[enc setBuffer:s->bCellRho offset:0 atIndex:4];
					[enc setBuffer:s->bP offset:0 atIndex:5];
					[enc setBuffer:s->bUXStar offset:0 atIndex:6];
					Dispatch3D( enc, s->pProjUX, nx + 1u, ny, nz );

					[enc setComputePipelineState:s->pProjUY];
					[enc setBuffer:s->bThetaY offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskY offset:0 atIndex:3];
					[enc setBuffer:s->bUYStar offset:0 atIndex:6];
					Dispatch3D( enc, s->pProjUY, nx, ny + 1u, nz );

					[enc setComputePipelineState:s->pProjUZ];
					[enc setBuffer:s->bThetaZ offset:0 atIndex:2];
					[enc setBuffer:s->bInMaskZ offset:0 atIndex:3];
					[enc setBuffer:s->bUZStar offset:0 atIndex:6];
					Dispatch3D( enc, s->pProjUZ, nx, ny, nz + 1u );

					// 6. Conservative MUSCL advection (bRhoYNext/bHNext -> bRhoY/bH) + T refresh
					[enc setComputePipelineState:s->pAdvect];
					[enc setBytes:&s->uniforms length:sizeof( s->uniforms ) atIndex:0];
					[enc setBuffer:s->bLut offset:0 atIndex:1];
					[enc setBuffer:s->bAlpha offset:0 atIndex:2];
					[enc setBuffer:s->bThetaX offset:0 atIndex:3];
					[enc setBuffer:s->bThetaY offset:0 atIndex:4];
					[enc setBuffer:s->bThetaZ offset:0 atIndex:5];
					[enc setBuffer:s->bInMaskX offset:0 atIndex:6];
					[enc setBuffer:s->bInMaskY offset:0 atIndex:7];
					[enc setBuffer:s->bInMaskZ offset:0 atIndex:8];
					[enc setBuffer:s->bUXStar offset:0 atIndex:9];
					[enc setBuffer:s->bUYStar offset:0 atIndex:10];
					[enc setBuffer:s->bUZStar offset:0 atIndex:11];
					[enc setBuffer:s->bRhoYNext offset:0 atIndex:12];
					[enc setBuffer:s->bHNext offset:0 atIndex:13];
					[enc setBuffer:s->bRhoY offset:0 atIndex:14];
					[enc setBuffer:s->bH offset:0 atIndex:15];
					[enc setBuffer:s->bT offset:0 atIndex:16];
					Dispatch3D( enc, s->pAdvect, nx, ny, nz );

					// End compute encoder briefly only to blit uStar -> u
					[enc endEncoding];
					id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
					[blit copyFromBuffer:s->bUXStar sourceOffset:0 toBuffer:s->bUX destinationOffset:0 size:s->grid.NumFacesX() * sizeof( float )];
					[blit copyFromBuffer:s->bUYStar sourceOffset:0 toBuffer:s->bUY destinationOffset:0 size:s->grid.NumFacesY() * sizeof( float )];
					[blit copyFromBuffer:s->bUZStar sourceOffset:0 toBuffer:s->bUZ destinationOffset:0 size:s->grid.NumFacesZ() * sizeof( float )];
					[blit endEncoding];
					if( st + 1u < chunk ) {
						enc = [cmd computeCommandEncoder];
					}
				}

				[cmd commit];
				lastCmdBuf = cmd;
			}

			// Single synchronization point at the end of the entire batch!
			if( lastCmdBuf ) {
				[lastCmdBuf waitUntilCompleted];
				if( [lastCmdBuf status] == MTLCommandBufferStatusError ) {
					NSError* e = [lastCmdBuf error];
					error = std::string( "PremixedMetalStepBatch GPU error: " ) +
						( e ? [[e localizedDescription] UTF8String] : "unknown" );
					return false;
				}
			}

			s->stepIndex += numSteps;
			s->simTimeS += static_cast<double>( numSteps ) * fixedDtS;

			// Compute diagnostics directly from shared unified memory (zero copy on Apple Silicon!)
			outLastDiag = PremixedStepDiagnostics();
			outLastDiag.stepIndex = s->stepIndex;
			outLastDiag.simTimeS = s->simTimeS;
			outLastDiag.dtS = fixedDtS;
			outLastDiag.projectionIters = std::max( 4u, std::min( 40u, s->cfg.mgMaxIterations ) );
			const MetalPcgScalars* sc = reinterpret_cast<const MetalPcgScalars*>( [s->bPcgScalars contents] );
			outLastDiag.projectionRelRes = ( sc->bNorm2 > 1e-30f ) ? std::sqrt( static_cast<double>( sc->rNorm2 / sc->bNorm2 ) ) : 0.0;

			const float* tPtr = reinterpret_cast<const float*>( [s->bT contents] );
			const float* oPtr = reinterpret_cast<const float*>( [s->bOmega1 contents] );
			const float* hrrPtr = reinterpret_cast<const float*>( [s->bCellHrr contents] );
			const double dx3 = s->grid.dx * s->grid.dx * s->grid.dx;
			const double wFuel = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( s->cfg.fuel, PremixedStateIndex::kFuel ) );

			double tMax = 0.0, totalHrr = 0.0, totalFuel = 0.0, totalWallLoss = 0.0;
			double zMin = 1e9, zMax = 0.0;
			bool anyNaN = false, flashback = false;
			for( uint32_t k = 0u; k < nz; ++k ) {
				const double zc = s->grid.originZ + ( static_cast<double>( k ) + 0.5 ) * s->grid.dx;
				for( uint32_t j = 0u; j < ny; ++j ) {
					for( uint32_t i = 0u; i < nx; ++i ) {
						const size_t c = s->grid.CellIdx( i, j, k );
						const float a = s->grid.alpha[c];
						if( a <= 0.0f ) continue;
						const float tv = tPtr[c];
						const float ov = oPtr[c];
						if( !std::isfinite( tv ) || !std::isfinite( ov ) ) anyNaN = true;
						tMax = std::max( tMax, static_cast<double>( tv ) );
						const double vol = static_cast<double>( a ) * dx3;
						totalHrr += static_cast<double>( hrrPtr[c] ) * vol;
						totalFuel += static_cast<double>( ov ) * wFuel * vol;
						const float wA = s->grid.wallArea[c];
						if( wA > 0.0f ) {
							const double dW = std::max( 0.25 * s->grid.dx, static_cast<double>( s->grid.wallDist[c] ) );
							const double tWall = static_cast<double>( s->grid.wallTempK[c] );
							const double kApprox = PremixedChemistryRecords::SpeciesConductivityWMK(
								PremixedSpeciesId::N2, 0.5 * ( static_cast<double>( tv ) + tWall ) );
							totalWallLoss += kApprox * static_cast<double>( wA ) * ( static_cast<double>( tv ) - tWall ) / dW;
						}
						if( tv > 1200.0f || ov > s->uniforms.flashbackOmega1Thresh ) {
							zMin = std::min( zMin, zc );
							zMax = std::max( zMax, zc );
						}
						if( ( s->grid.cellFlags[c] & 2u ) && ov > s->uniforms.flashbackOmega1Thresh ) {
							flashback = true;
						}
					}
				}
			}

			double uMax = 0.0;
			const float* uxPtr = reinterpret_cast<const float*>( [s->bUX contents] );
			const float* uyPtr = reinterpret_cast<const float*>( [s->bUY contents] );
			const float* uzPtr = reinterpret_cast<const float*>( [s->bUZ contents] );
			for( size_t i = 0u; i < s->grid.NumFacesX(); ++i ) uMax = std::max( uMax, std::fabs( static_cast<double>( uxPtr[i] ) ) );
			for( size_t i = 0u; i < s->grid.NumFacesY(); ++i ) uMax = std::max( uMax, std::fabs( static_cast<double>( uyPtr[i] ) ) );
			for( size_t i = 0u; i < s->grid.NumFacesZ(); ++i ) uMax = std::max( uMax, std::fabs( static_cast<double>( uzPtr[i] ) ) );

			outLastDiag.maxTempK = tMax;
			outLastDiag.maxVelocityMPerS = uMax;
			outLastDiag.totalHrrW = totalHrr;
			outLastDiag.totalFuelConsumedKgPerS = totalFuel;
			outLastDiag.totalWallHeatLossW = totalWallLoss;
			outLastDiag.flameBaseMinZM = zMin;
			outLastDiag.flameTipMaxZM = zMax;
			if( anyNaN ) s->statusFlags |= kPremixedStatusNonFinite;
			if( flashback ) s->statusFlags |= kPremixedStatusFlashbackInlet;
			if( s->simTimeS >= s->cfg.ignitionGraceTimeS ) {
				const bool hrrLow = ( s->cfg.nominalInflowHrrW > 0.0 && totalHrr < 0.10 * s->cfg.nominalInflowHrrW );
				const bool lifted = ( s->cfg.portHydraulicDiamM > 0.0 && zMin > s->cfg.portExitZ + 3.0 * s->cfg.portHydraulicDiamM );
				if( hrrLow || lifted ) s->statusFlags |= kPremixedStatusBlowoffDetected;
			}
			outLastDiag.statusFlags = s->statusFlags;
			return true;
		}
	}

	void PremixedMetalDestroy( PremixedMetalSession* s )
	{
		if( !s ) return;
		@autoreleasepool {
			delete s;
		}
	}
}
