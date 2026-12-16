//////////////////////////////////////////////////////////////////////
//
//  FireV2MetalParityTest.cpp - Phase 3b Metal V2 parity & contract gates
//
//  Verifies Metal V2 kernels and resident step against the CPU V2
//  reference (FireProductionForce.cpp, FireProductionTransport.cpp,
//  FireProductionProjection.cpp, FireCPUBackend.cpp).
//
//  Rounding-analysis tolerance policy:
//  All V2 Metal kernels compile with MTLMathModeSafe, precise functions,
//  and #pragma clang fp contract(off) (no FMA contraction).  Individual
//  fp32 kernels share the exact IEEE-754 binary32 operation order of CPU
//  V2; tolerances below are derived from per-kernel ULP/conditioning
//  bounds, never arbitrarily widened.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireProductionForce.h"
#include "../src/Library/Utilities/FireProductionProjection.h"
#include "../src/Library/Utilities/FireProductionTransport.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace RISE;

namespace
{
	int failures=0;

	void Check( const bool condition, const std::string& message )
	{
		if( !condition ) {
			std::cerr << "FAIL: " << message << '\n';
			++failures;
		}
	}

	std::size_t CellIndex( const FireProductionProjectionShape& s,
		std::size_t x, std::size_t y, std::size_t z )
	{
		return (z*s.ny+y)*s.nx+x;
	}

	std::size_t FaceIndex( const FireProductionProjectionShape& s,
		unsigned int axis, std::size_t x, std::size_t y, std::size_t z )
	{
		if( axis==0u ) return (z*s.ny+y)*(s.nx+1u)+x;
		if( axis==1u ) return (z*(s.ny+1u)+y)*s.nx+x;
		return (z*s.ny+y)*s.nx+x;
	}

	float MaxRelDiff( const std::vector<float>& a, const std::vector<float>& b )
	{
		if( a.size()!=b.size() ) return 1.0e30f;
		float worst=0.0f;
		for( std::size_t i=0u;i<a.size();++i ) {
			const float scale=std::max(1.0f,std::max(std::fabs(a[i]),std::fabs(b[i])));
			worst=std::max(worst,std::fabs(a[i]-b[i])/scale);
		}
		return worst;
	}

	void CheckForceV2Parity()
	{
		std::string error;
		FireManifoldDescriptor v1Desc,v2Desc;
		Check(FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
			FireSimulationTransportRecord::OpenV1(),v1Desc,&error)&&
			FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalMethaneV2(),
				FireSimulationTransportRecord::OpenMethaneV2(),v2Desc,&error),
			"Step 3: build V1 and V2 descriptors for Metal force parity: "+error);

		// 1. Working-set certificate checks.
		{
			FireProductionProjectionShape shape;
			shape.nx=16u;shape.ny=12u;shape.nz=10u;shape.cellWidthM=0.05f;
			std::uint64_t base=0u,withInlet=0u,withExt=0u,withBoth=0u,bad=7u;
			Check(FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,v2Desc,base,false,false)&&
				FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,v2Desc,withInlet,true,false)&&
				FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,v2Desc,withExt,false,true)&&
				FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,v2Desc,withBoth,true,true)&&
				withInlet>base&&withExt>base&&withBoth-base==(withInlet-base)+(withExt-base),
				"Step 3: V2 Metal force working-set certificate accounts for inlet mask and external rate additively");
			auto tampered=v2Desc;tampered.componentCount=9u;
			Check(!FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,v1Desc,bad,false,false)&&bad==0u&&
				!FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(shape,tampered,bad,false,false)&&bad==0u,
				"Step 3: V2 Metal force working-set certificate refuses V1 and tampered descriptors");
		}

		// Build a rich V2 force fixture: open sides/top, bottom wall with bed inlet,
		// heavy mist column (rho_tot > rho_amb => negative z buoyancy under g_z = -9.81),
		// 3D velocity shear (excites Vreman eddy viscosity + all 9 stress components),
		// and nonzero external momentum rate (including wall faces to test canonicalization).
		auto buildFixture=[&](const bool periodicXY, const std::size_t sideWallMinZ){
			FireProductionNonpressureMomentumRHSRequest req;
			auto& s=req.force.shape;
			s.nx=8u;s.ny=7u;s.nz=6u;s.cellWidthM=0.05f;s.sideWallMinZ=sideWallMinZ;
			req.force.timeStepS=0.005f;
			req.force.ambientDensityKGPerM3=1.18f;
			req.force.vremanCoefficient=0.07f;
			req.force.gravityMPerS2={{0.0f,0.0f,-9.81f}};
			if( periodicXY ) {
				req.force.boundary={{FireProductionProjectionPeriodic,FireProductionProjectionPeriodic,
					FireProductionProjectionPeriodic,FireProductionProjectionPeriodic,
					FireProductionProjectionWall,FireProductionProjectionPressureOpen}};
			} else {
				req.force.boundary={{FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
					FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
					FireProductionProjectionWall,FireProductionProjectionPressureOpen}};
			}
			const std::size_t cells=s.CellCount();
			req.force.cellGasDensityKGPerM3.resize(cells);
			req.force.molecularKinematicViscosityM2PerS.resize(cells);
			req.cellGasPhaseSourceRateKGPerM3S.assign(cells,0.0f);
			for( std::size_t z=0u;z<s.nz;++z )
				for( std::size_t y=0u;y<s.ny;++y )
					for( std::size_t x=0u;x<s.nx;++x ) {
						const std::size_t c=CellIndex(s,x,y,z);
						const bool mistColumn=(x>=2u&&x<=4u&&y>=2u&&y<=4u&&z>=2u);
						const bool hotPlume=(x==6u&&y==5u);
						// Total mixture density rho_tot: heavy mist (1.55) vs ambient (1.18) vs hot (0.42).
						req.force.cellGasDensityKGPerM3[c]=mistColumn?1.55f:(hotPlume?0.42f:
							1.18f+0.03f*static_cast<float>((x+2u*y+z)%5u));
						req.force.molecularKinematicViscosityM2PerS[c]=1.6e-5f*(1.0f+0.25f*static_cast<float>(z));
					}
			req.bottomFuelMask.assign(s.nx*s.ny,0u);
			req.bottomFuelMask[2u*s.nx+3u]=1u;
			req.bottomFuelMask[4u*s.nx+2u]=1u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const std::size_t ex=s.nx+(axis==0u?1u:0u);
				const std::size_t ey=s.ny+(axis==1u?1u:0u);
				const std::size_t ez=s.nz+(axis==2u?1u:0u);
				const std::size_t faces=FireProductionProjectionFaceCount(s,axis);
				req.force.faceDensityKGPerM3[axis].resize(faces,1.18f);
				req.force.beginningMomentumKGPerM2S[axis].resize(faces,0.0f);
				req.externalMomentumRateKGPerM2S2[axis].resize(faces,0.0f);
				for( std::size_t z=0u;z<ez;++z )
					for( std::size_t y=0u;y<ey;++y )
						for( std::size_t x=0u;x<ex;++x ) {
							const std::size_t f=FaceIndex(s,axis,x,y,z);
							const std::size_t normal=axis==0u?x:(axis==1u?y:z);
							const std::size_t ext=axis==0u?s.nx:(axis==1u?s.ny:s.nz);
							const bool periodic=req.force.boundary[2u*axis]==FireProductionProjectionPeriodic;
							float rhoF=1.18f;
							if( normal>0u&&normal<ext ) {
								std::size_t lx=x,ly=y,lz=z;
								if( axis==0u ) --lx;if( axis==1u ) --ly;if( axis==2u ) --lz;
								rhoF=0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,lx,ly,lz)]+
									0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,x,y,z)];
							} else if( periodic ) {
								std::size_t lx=x,ly=y,lz=z,hx=x,hy=y,hz=z;
								if( axis==0u ) {lx=s.nx-1u;hx=0u;}
								if( axis==1u ) {ly=s.ny-1u;hy=0u;}
								if( axis==2u ) {lz=s.nz-1u;hz=0u;}
								rhoF=0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,lx,ly,lz)]+
									0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,hx,hy,hz)];
							} else {
								const std::size_t cx=axis==0u?(normal?s.nx-1u:0u):x;
								const std::size_t cy=axis==1u?(normal?s.ny-1u:0u):y;
								const std::size_t cz=axis==2u?(normal?s.nz-1u:0u):z;
								const unsigned int side=2u*axis+(normal?1u:0u);
								const bool inlet=axis==2u&&normal==0u&&req.bottomFuelMask[y*s.nx+x]!=0u;
								if( inlet ) rhoF=0.5f*0.45f+0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,cx,cy,0u)];
								else if( EffectiveFireBoundary(req.force.boundary,side,z,s.sideWallMinZ)==FireProductionProjectionPressureOpen )
									rhoF=0.5f*req.force.ambientDensityKGPerM3+0.5f*req.force.cellGasDensityKGPerM3[CellIndex(s,cx,cy,cz)];
								else rhoF=req.force.cellGasDensityKGPerM3[CellIndex(s,cx,cy,cz)];
							}
							req.force.faceDensityKGPerM3[axis][f]=rhoF;
							const bool inlet=axis==2u&&normal==0u&&req.bottomFuelMask[y*s.nx+x]!=0u;
							const bool wall=!inlet&&((normal==0u&&EffectiveFireBoundary(req.force.boundary,2u*axis,z,s.sideWallMinZ)==FireProductionProjectionWall)||
								(normal==ext&&EffectiveFireBoundary(req.force.boundary,2u*axis+1u,z,s.sideWallMinZ)==FireProductionProjectionWall));
							const float vel=wall?0.0f:(inlet?0.35f:
								0.4f*std::sin(0.5f*static_cast<float>(x+1u)+0.3f*static_cast<float>(y+2u*z)+0.7f*static_cast<float>(axis)));
							req.force.beginningMomentumKGPerM2S[axis][f]=rhoF*vel;
							// Intentionally populate wall and high periodic faces too: canonicalization
							// must zero prescribed walls and copy low -> high periodic seam.
							req.externalMomentumRateKGPerM2S2[axis][f]=
								-0.25f*std::cos(0.4f*static_cast<float>(x+3u*y+5u*z+axis+1u))+0.1f;
						}
				// Make provisional momentum canonical on periodic seams (required by FrozenForce validation).
				if( req.force.boundary[2u*axis]==FireProductionProjectionPeriodic ) {
					const std::size_t ext=axis==0u?s.nx:(axis==1u?s.ny:s.nz);
					for( std::size_t z=0u;z<ez;++z ) for( std::size_t y=0u;y<ey;++y ) for( std::size_t x=0u;x<ex;++x ) {
						const std::size_t normal=axis==0u?x:(axis==1u?y:z);
						if( normal!=ext ) continue;
						std::size_t lx=x,ly=y,lz=z;
						if( axis==0u ) lx=0u;if( axis==1u ) ly=0u;if( axis==2u ) lz=0u;
						const std::size_t lo=FaceIndex(s,axis,lx,ly,lz),hi=FaceIndex(s,axis,x,y,z);
						req.force.faceDensityKGPerM3[axis][hi]=req.force.faceDensityKGPerM3[axis][lo];
						req.force.beginningMomentumKGPerM2S[axis][hi]=req.force.beginningMomentumKGPerM2S[axis][lo];
					}
				}
			}
			return req;
		};

#ifdef __APPLE__
		const std::string v1Sha=FireProductionForceMetalKernelSourceSHA256();
		const std::string v2Sha=FireProductionForceV2MetalKernelSourceSHA256();
		Check(v2Sha.size()==64u&&v2Sha!=v1Sha,
			"Step 3: V2 Metal force kernel has a distinct 64-hex SHA256 (V1 ForceSource untouched)");

		// Rounding-analysis tolerance: identical binary32 operations with fp contract(off);
		// only Vreman sqrt/div can differ by <= 1 ULP -> <= 2e-6 relative.
		for( const int variant : {0, 1, 2} ) {
			const bool periodicXY=(variant==1);
			const std::size_t sideWallMinZ=(variant==2?3u:0u);
			auto req=buildFixture(periodicXY,sideWallMinZ);
			FireProductionNonpressureMomentumRHSResult cpu,metal;
			FireProductionNonpressureMomentumRHSMetalDiagnostics diag;
			const bool cpuOK=EvaluateFireProductionNonpressureMomentumRHSCPU(req,cpu,&error);
			const bool metalOK=EvaluateFireProductionNonpressureMomentumRHSV2Metal(req,v2Desc,metal,diag,&error);
			if( !metalOK ) std::cerr<<"Step 3 Metal force variant "<<variant<<" detail: "<<error<<'\n';
			float worstEddy=cpuOK&&metalOK?MaxRelDiff(cpu.eddyKinematicViscosityM2PerS,metal.eddyKinematicViscosityM2PerS):1.0f;
			float worstMu=cpuOK&&metalOK?MaxRelDiff(cpu.effectiveDynamicViscosityPaS,metal.effectiveDynamicViscosityPaS):1.0f;
			float worstBuoy=0.0f,worstStress=0.0f,worstComb=0.0f,worstPhase=0.0f;
			if( cpuOK&&metalOK ) for( unsigned int a=0u;a<3u;++a ) {
				worstBuoy=std::max(worstBuoy,MaxRelDiff(cpu.buoyancyMomentumRateKGPerM2S2[a],metal.buoyancyMomentumRateKGPerM2S2[a]));
				worstStress=std::max(worstStress,MaxRelDiff(cpu.stressMomentumRateKGPerM2S2[a],metal.stressMomentumRateKGPerM2S2[a]));
				worstComb=std::max(worstComb,MaxRelDiff(cpu.combinedMomentumRateKGPerM2S2[a],metal.combinedMomentumRateKGPerM2S2[a]));
				for( const float p : metal.phaseSourceMomentumRateKGPerM2S2[a] ) worstPhase=std::max(worstPhase,std::fabs(p));
			}
			// Physics: heavy mist face z=3, x=3, y=3 has rho_tot=1.55 > rho_amb=1.18 -> negative z buoyancy.
			const std::size_t mistFace=FaceIndex(req.force.shape,2u,3u,3u,3u);
			const float mistBuoy=metalOK?metal.buoyancyMomentumRateKGPerM2S2[2][mistFace]:0.0f;
			// Prescribed bottom wall (unmasked face (0,0,0)) must have exact 0 buoyancy and 0 combined rate.
			const std::size_t wallFace=FaceIndex(req.force.shape,2u,0u,0u,0u);
			const bool wallZero=metalOK&&metal.buoyancyMomentumRateKGPerM2S2[2][wallFace]==0.0f&&
				metal.combinedMomentumRateKGPerM2S2[2][wallFace]==0.0f;
			// Masked bed inlet face (3,2,0) must keep non-zero buoyancy and external rate.
			const std::size_t inletFace=FaceIndex(req.force.shape,2u,3u,2u,0u);
			const bool inletLive=metalOK&&metal.buoyancyMomentumRateKGPerM2S2[2][inletFace]!=0.0f&&
				metal.combinedMomentumRateKGPerM2S2[2][inletFace]!=0.0f;
			Check(cpuOK&&metalOK&&
				worstEddy<=2.0e-6f&&worstMu<=2.0e-6f&&worstBuoy==0.0f&&
				worstStress<=2.0e-6f&&worstComb<=2.0e-6f&&worstPhase==0.0f&&
				mistBuoy<-3.0f&&wallZero&&inletLive&&
				diag.interstageFullGridTransferCount==0u&&
				diag.actualMetalAllocationBytes<=diag.certifiedWorkingSetBytes,
				"Step 3: Metal V2 force variant "+std::to_string(variant)+
				" matches CPU V2 (total-mixture buoyancy, Vreman stress, bed inlet, canonicalized external rate)");

			// Also verify without external rate (empty externalMomentumRateKGPerM2S2).
			if( variant==0 ) {
				auto noExt=req;
				for( auto& v : noExt.externalMomentumRateKGPerM2S2 ) v.clear();
				FireProductionNonpressureMomentumRHSResult cpuNoExt,metalNoExt;
				FireProductionNonpressureMomentumRHSMetalDiagnostics diagNoExt;
				const bool okC=EvaluateFireProductionNonpressureMomentumRHSCPU(noExt,cpuNoExt,&error);
				const bool okM=EvaluateFireProductionNonpressureMomentumRHSV2Metal(noExt,v2Desc,metalNoExt,diagNoExt,&error);
				float worstC=0.0f;
				if( okC&&okM ) for( unsigned int a=0u;a<3u;++a )
					worstC=std::max(worstC,MaxRelDiff(cpuNoExt.combinedMomentumRateKGPerM2S2[a],
						metalNoExt.combinedMomentumRateKGPerM2S2[a]));
				Check(okC&&okM&&worstC<=2.0e-6f&&
					diagNoExt.actualMetalAllocationBytes<=diagNoExt.certifiedWorkingSetBytes,
					"Step 3: Metal V2 force without external rate matches CPU V2");
			}
		}

		// Fail-closed refusals.
		{
			auto req=buildFixture(false,0u);
			FireProductionNonpressureMomentumRHSResult res;
			FireProductionNonpressureMomentumRHSMetalDiagnostics diag;
			Check(!EvaluateFireProductionNonpressureMomentumRHSV2Metal(req,v1Desc,res,diag,&error)&&
				res.eddyKinematicViscosityM2PerS.empty(),
				"Step 3: Metal V2 force refuses V1 manifold descriptor");
			auto nonzeroPhase=req;nonzeroPhase.cellGasPhaseSourceRateKGPerM3S[0]=0.01f;
			Check(!EvaluateFireProductionNonpressureMomentumRHSV2Metal(nonzeroPhase,v2Desc,res,diag,&error)&&
				res.eddyKinematicViscosityM2PerS.empty(),
				"Step 3: Metal V2 force refuses nonzero mixture phase-source rate");
			auto nanExt=req;nanExt.externalMomentumRateKGPerM2S2[0][0]=std::numeric_limits<float>::quiet_NaN();
			Check(!EvaluateFireProductionNonpressureMomentumRHSV2Metal(nanExt,v2Desc,res,diag,&error)&&
				res.eddyKinematicViscosityM2PerS.empty(),
				"Step 3: Metal V2 force refuses nonfinite external momentum rate");
		}
#else
		{
			auto req=buildFixture(false,0u);
			FireProductionNonpressureMomentumRHSResult res;
			FireProductionNonpressureMomentumRHSMetalDiagnostics diag;
			Check(!EvaluateFireProductionNonpressureMomentumRHSV2Metal(req,v2Desc,res,diag,&error)&&
				res.eddyKinematicViscosityM2PerS.empty()&&!error.empty()&&
				FireProductionForceV2MetalKernelSourceSHA256().empty(),
				"Step 3: non-Apple Metal V2 force fails closed with no CPU fallback");
		}
#endif
	}
}

int main()
{
	CheckForceV2Parity();
	if( failures ) {
		std::cerr << "FireV2MetalParityTest: " << failures << " failure(s)\n";
		return 1;
	}
	std::cout << "FireV2MetalParityTest: all checks passed\n";
	return 0;
}
