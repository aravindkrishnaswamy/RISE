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

#include "../src/Library/Simulation/Fire/FireCPUBackend.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Simulation/Fire/FireRunV2.h"
#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Utilities/FireProductionForce.h"
#include "../src/Library/Utilities/FireProductionProjection.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Utilities/FireProductionTransport.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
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

	// Build a physically valid V2 conservative state tuple (satisfying 13 rows and A_3s)
	// at given temperatureK, fuel mass fraction Yf, liquid water mass fraction Yl, and total density rho.
	std::array<float,11> MakeValidV2State( const FireSimulationMethaneRecord& fuel,
		const double temperatureK, const double yFuel, const double yWaterVapour,
		const double yLiquidWater, const double rhoTot )
	{
		// Pure air + optional fuel + optional vapour/liquid water, all on A_3s exact affine manifold.
		const double yAir=std::max(0.0,1.0-yFuel-yWaterVapour-yLiquidWater);
		// Air composition matching V2 records: O2 = 0.233, N2 = 0.767 (exact oxidized air).
		double q[11]={};
		q[2]=rhoTot*yFuel;
		q[3]=rhoTot*yAir*0.233;
		q[4]=rhoTot*yAir*0.767;
		q[5]=0.0; // CO2
		q[6]=rhoTot*yWaterVapour;
		q[7]=0.0; // CO
		q[8]=0.0; // C(gr)
		q[9]=rhoTot*yLiquidWater;
		// Exact mixture fractions from species (Z_f = fuel stream, Z_w = external water stream).
		q[0]=q[2];
		q[1]=q[6]+q[9];
		std::array<double,8> h={};
		std::string err;
		fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(temperatureK,h.data(),h.size(),&err);
		double E=0.0;
		for( std::size_t s=0u;s<8u;++s ) E+=q[2u+s]*h[s];
		q[10]=E;
		std::array<float,11> out={};
		for( std::size_t c=0u;c<11u;++c ) out[c]=static_cast<float>(q[c]);
		return out;
	}

	void CheckStep4TransportAndEOSV2Parity()
	{
		std::string error;
		const FireSimulationMethaneRecord& methane=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const FireSimulationTransportRecord& methaneTr=FireSimulationTransportRecord::OpenMethaneV2();
		FireManifoldDescriptor v1Desc,v2Desc;
		Check(FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
			FireSimulationTransportRecord::OpenV1(),v1Desc,&error)&&
			FireManifoldDescriptor::Build(methane,methaneTr,v2Desc,&error),
			"Step 4: build descriptors for transport/FCT/EOS/target parity: "+error);

#ifdef __APPLE__
		const std::string fctSha=FireProductionSingleStageFCTV2MetalKernelSourceSHA256();
		const std::string trSha=FireProductionTransportV2MetalKernelSourceSHA256();
		Check(fctSha.size()==64u&&trSha.size()==64u&&fctSha!=trSha,
			"Step 4: V2 FCT and Transport Metal kernel sources have distinct 64-hex SHA256s");

		FireProductionProjectionShape shape;
		shape.nx=6u;shape.ny=5u;shape.nz=4u;shape.cellWidthM=0.05f;
		const std::size_t cells=shape.CellCount();
		const auto ambState=MakeValidV2State(methane,300.0,0.0,0.005,0.0,1.18);

		// Build a heterogeneous 3D state field spanning [250.3 K .. 3800 K], mist, fuel, and air.
		std::vector<float> state(11u*cells,0.0f),temp(cells,300.0f);
		for( std::size_t z=0u;z<shape.nz;++z )
			for( std::size_t y=0u;y<shape.ny;++y )
				for( std::size_t x=0u;x<shape.nx;++x ) {
					const std::size_t c=CellIndex(shape,x,y,z);
					double T=300.0+120.0*static_cast<double>(x)+40.0*static_cast<double>(y)+200.0*static_cast<double>(z);
					double yf=0.02*static_cast<double>((x+y)%3u);
					double yv=0.01+0.015*static_cast<double>(z);
					double yl=(x==2u&&y==2u&&z>=1u)?0.08:0.0;
					double rho=1.18/(T/300.0)+yl*0.5;
					if( x==0u&&y==0u&&z==0u ) { T=250.35; yf=0.0; yv=0.001; yl=0.0; rho=1.40; }
					if( x==5u&&y==4u&&z==3u ) { T=3800.0; yf=0.04; yv=0.05; yl=0.0; rho=0.12; } // tests [250,3000] clamp!
					const auto st=MakeValidV2State(methane,T,yf,yv,yl,rho);
					for( std::size_t k=0u;k<11u;++k ) state[k*cells+c]=st[k];
					temp[c]=static_cast<float>(T);
				}

		std::array<std::vector<float>,3> vel;
		for( unsigned int a=0u;a<3u;++a ) {
			const std::size_t cnt=FireProductionProjectionFaceCount(shape,a);
			vel[a].resize(cnt,0.0f);
			for( std::size_t i=0u;i<cnt;++i )
				vel[a][i]=0.35f*std::sin(0.25f*static_cast<float>(i+1u+7u*a));
		}
		std::array<FireProductionProjectionBoundary,6> openB={{
			FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
			FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
			FireProductionProjectionWall,FireProductionProjectionPressureOpen}};
		std::array<std::vector<unsigned char>,6> inflow;
		for( unsigned int side=0u;side<6u;++side ) {
			const std::size_t sc=side<2u?shape.ny*shape.nz:(side<4u?shape.nx*shape.nz:shape.nx*shape.ny);
			inflow[side].assign(sc,0u);
			if( openB[side]==FireProductionProjectionPressureOpen )
				for( std::size_t i=0u;i<sc;++i ) inflow[side][i]=(i%2u==0u)?1u:0u;
		}
		FireProductionBottomBedV2 bed;
		bed.inletMask.assign(shape.nx*shape.ny,0u);
		bed.fuelMassFluxKGPerM2S.assign(shape.nx*shape.ny,0.0f);
		bed.waterMassFluxKGPerM2S.assign(shape.nx*shape.ny,0.0f);
		bed.thermalFluxWPerM2.assign(shape.nx*shape.ny,0.0f);
		const std::size_t fFuelWater=2u*shape.nx+2u,fWaterOnly=1u*shape.nx+4u,fCondWall=0u*shape.nx+1u;
		bed.inletMask[fFuelWater]=1u;bed.fuelMassFluxKGPerM2S[fFuelWater]=0.025f;
		bed.waterMassFluxKGPerM2S[fFuelWater]=0.012f;bed.thermalFluxWPerM2[fFuelWater]=450.0f;
		bed.inletMask[fWaterOnly]=1u;bed.fuelMassFluxKGPerM2S[fWaterOnly]=0.0f;
		bed.waterMassFluxKGPerM2S[fWaterOnly]=0.018f;bed.thermalFluxWPerM2[fWaterOnly]=200.0f;
		bed.thermalFluxWPerM2[fCondWall]=-125.0f; // unmasked conductive wall!

		// 1. V2 Molecular Transport parity (LES and DNS, including T=3800 K clamped to 3000 K).
		FireProductionMolecularTransportV2Result trCPU,trMetal;
		{
			FireProductionMolecularTransportV2Request req;
			req.shape=shape;req.boundary=openB;req.conservativeValues=state;
			req.temperatureK=temp;req.velocityMPerS=vel;req.fuelRecordId=methane.RecordId();
			req.dns=false;
			const bool okC=EvaluateFireProductionMolecularTransportV2CPU(req,trCPU,&error);
			const bool okM=EvaluateFireProductionMolecularTransportV2Metal(req,v2Desc,trMetal,&error);
			if( !okM ) std::cerr<<"Step 4 Metal transport detail: "<<error<<'\n';
			Check(okC&&okM&&
				MaxRelDiff(trCPU.diffusivityM2PerS,trMetal.diffusivityM2PerS)<=2.0e-5f&&
				MaxRelDiff(trCPU.conductivityWPerMK,trMetal.conductivityWPerMK)<=2.0e-5f&&
				MaxRelDiff(trCPU.molecularKinematicViscosityM2PerS,trMetal.molecularKinematicViscosityM2PerS)<=2.0e-5f,
				"Step 4: Metal V2 molecular+Vreman transport matches CPU V2 (including T>3000K clamp & 8-species cp)");
			req.dns=true;
			FireProductionMolecularTransportV2Result dnsC,dnsM;
			Check(EvaluateFireProductionMolecularTransportV2CPU(req,dnsC,&error)&&
				EvaluateFireProductionMolecularTransportV2Metal(req,v2Desc,dnsM,&error)&&
				MaxRelDiff(dnsC.diffusivityM2PerS,dnsM.diffusivityM2PerS)<=2.0e-5f&&
				MaxRelDiff(dnsC.conductivityWPerMK,dnsM.conductivityWPerMK)<=2.0e-5f,
				"Step 4: Metal V2 DNS molecular transport matches CPU V2");
		}

		// 2. V2 Physical Flux parity (bed inlet carrier subtraction, conductive wall, ker(C_3s) FMDF projection).
		FireProductionScalarPhysicalFluxPrerequisiteV2Request pfReq;
		pfReq.shape=shape;pfReq.boundary=openB;pfReq.conservativeValues=state;
		pfReq.temperatureK=temp;pfReq.diffusivityM2PerS=trCPU.diffusivityM2PerS;
		pfReq.conductivityWPerMK=trCPU.conductivityWPerMK;pfReq.frozenVelocityMPerS=vel;
		pfReq.pressureOpenInflow=inflow;pfReq.ambient=ambState;pfReq.ambientTemperatureK=300.0f;
		pfReq.bottomBed=bed;pfReq.fuelRecordId=methane.RecordId();
		FireProductionScalarPhysicalFluxPrerequisiteV2Result pfCPU,pfMetal;
		{
			const bool okC=BuildFireProductionScalarPhysicalFluxPrerequisiteV2CPU(pfReq,pfCPU,&error);
			const bool okM=BuildFireProductionScalarPhysicalFluxPrerequisiteV2Metal(pfReq,v2Desc,pfMetal,&error);
			if( !okM ) std::cerr<<"Step 4 Metal physical flux detail: "<<error<<'\n';
			float worstGas=0.0f,worstTot=0.0f;
			if( okC&&okM ) for( unsigned int a=0u;a<3u;++a ) {
				worstGas=std::max(worstGas,MaxRelDiff(pfCPU.physicalGasFluxKGPerM2S[a],pfMetal.physicalGasFluxKGPerM2S[a]));
				worstTot=std::max(worstTot,MaxRelDiff(pfCPU.physicalTotalMassFluxKGPerM2S[a],pfMetal.physicalTotalMassFluxKGPerM2S[a]));
			}
			const std::size_t zOff=pfMetal.packedFaceOffset[2];
			Check(okC&&okM&&
				MaxRelDiff(pfCPU.physicalMassFluxKGPerM2S,pfMetal.physicalMassFluxKGPerM2S)<=2.0e-5f&&
				MaxRelDiff(pfCPU.physicalEnergyFluxWPerM2,pfMetal.physicalEnergyFluxWPerM2)<=2.0e-5f&&
				worstGas<=2.0e-5f&&worstTot<=2.0e-5f&&
				pfMetal.physicalEnergyFluxWPerM2[zOff+fCondWall]==-125.0f,
				"Step 4: Metal V2 physical flux matches CPU V2 (bed inlets, conductive walls, ker(C_3s) FMDF projection)");
		}

		// 3. V2 13-row Scalar FCT parity (active limiter, shared mass/energy scales, methane & wood nu<1).
		FireProductionScalarFCTV2Request fctReq;
		{
			fctReq.shape=shape;fctReq.timeStepS=0.002f;fctReq.boundary=openB;
			fctReq.beginning=state;fctReq.sourceDelta.assign(11u*cells,0.0f);
			fctReq.frozenVelocityMPerS=vel;fctReq.pressureOpenInflow=inflow;
			fctReq.ambient=ambState;fctReq.bottomBed=bed;
			const FireCertifiedNullspace& advNull=methane.ConservativeReconstruction();
			fctReq.nullity=advNull.nullity;
			fctReq.nullspaceBasis.assign(advNull.orthonormalBasis.begin(),advNull.orthonormalBasis.end());
			fctReq.coordinateProjector.assign(advNull.nullity*advNull.nullity,0.0f);
			for( std::size_t i=0u;i<advNull.nullity;++i ) fctReq.coordinateProjector[i*advNull.nullity+i]=1.0f;
			const auto& ab=methane.AdmissibilityBoundsV2().coefficients;
			for( std::size_t s=0u;s<8u;++s ) {
				fctReq.enthalpyBoundsJPerKG[s]=static_cast<float>(ab[11u*11u+2u+s]);
				fctReq.enthalpyBoundsJPerKG[8u+s]=static_cast<float>(-ab[12u*11u+2u+s]);
			}
			fctReq.nuH2OMass=static_cast<float>(methane.WaterProductMassPerFuelMass());
			fctReq.feasibilityFactor=static_cast<float>(FireSim::kFireV2AcceptedStateKappaEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			fctReq.assemblyReserveFactor=0.5f*fctReq.feasibilityFactor;

			FireProductionScalarFCTV2Result fCPU,fMetal;
			const bool okC=EvaluateFireProductionScalarFCTV2CPU(fctReq,fCPU,&error);
			const bool okM=EvaluateFireProductionScalarFCTV2Metal(fctReq,v2Desc,fMetal,&error);
			if( !okM ) std::cerr<<"Step 4 Metal FCT detail: "<<error<<'\n';
			float worstAlpha=0.0f,worstGas=0.0f,worstTot=0.0f;
			if( okC&&okM ) for( unsigned int a=0u;a<3u;++a ) {
				worstAlpha=std::max(worstAlpha,MaxRelDiff(fCPU.sharedFaceAlpha[a],fMetal.sharedFaceAlpha[a]));
				worstGas=std::max(worstGas,MaxRelDiff(fCPU.acceptedGasFluxKGPerM2S[a],fMetal.acceptedGasFluxKGPerM2S[a]));
				worstTot=std::max(worstTot,MaxRelDiff(fCPU.acceptedTotalMassFluxKGPerM2S[a],fMetal.acceptedTotalMassFluxKGPerM2S[a]));
			}
			Check(okC&&okM&&
				MaxRelDiff(fCPU.lowFlux,fMetal.lowFlux)<=2.0e-6f&&
				MaxRelDiff(fCPU.fluxDelta,fMetal.fluxDelta)<=2.0e-6f&&
				MaxRelDiff(fCPU.lowState,fMetal.lowState)<=2.0e-6f&&
				MaxRelDiff(fCPU.limiterRatio,fMetal.limiterRatio)<=2.0e-6f&&
				MaxRelDiff(fCPU.accepted,fMetal.accepted)<=2.0e-6f&&
				worstAlpha<=2.0e-6f&&worstGas<=2.0e-6f&&worstTot<=2.0e-6f,
				"Step 4: Metal V2 13-row scalar FCT matches CPU V2 within binary32 rounding bound");

			// Low-state envelope refusal check (poison sourceDelta to drive Q[2] strongly negative).
			auto badLow=fctReq;badLow.sourceDelta[2u*cells+0u]=-5.0f;
			FireProductionScalarFCTV2Result badCPU,badMetal;
			Check(!EvaluateFireProductionScalarFCTV2CPU(badLow,badCPU,&error)&&badCPU.lowStateEnvelopeRefusal&&
				!EvaluateFireProductionScalarFCTV2Metal(badLow,v2Desc,badMetal,&error)&&badMetal.lowStateEnvelopeRefusal,
				"Step 4: Metal V2 FCT reports retryable lowStateEnvelopeRefusal matching CPU V2");
		}

		// 4. V2 Certified EOS parity (all 3 V2 fuels + fixed InvertEnergy endpoint rules [250, 250.7] & [4999, 5000]).
		{
			const char* fuels[3]={"methane","propane","wood"};
			const double testTemps[12]={250.0, 250.05, 250.35, 250.65, 300.0, 373.15,
				1200.0, 2300.0, 3500.0, 4999.2, 4999.7, 5000.0};
			for( const char* fid : fuels ) {
				const FireSimulationMethaneRecord& fuel=*FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fid);
				FireManifoldDescriptor desc;
				Check(FireManifoldDescriptor::Build(fuel,FireSimulationTransportRecord::ForFuel(fuel),desc,&error),
					std::string("Step 4: build V2 descriptor for ")+fid);
				FireProductionProjectionShape eosShape;
				eosShape.nx=4u;eosShape.ny=4u;eosShape.nz=4u;eosShape.cellWidthM=0.05f;
				const std::size_t nCells=eosShape.CellCount();
				std::vector<float> eosState(11u*nCells,0.0f);
				std::vector<float> cpuT(nCells,0.0f),cpuP(nCells,0.0f);
				for( std::size_t c=0u;c<nCells;++c ) {
					const double T=testTemps[c%12u];
					const double yl=(c%4u==1u&&T<370.0)?0.05:0.0;
					const auto st=MakeValidV2State(fuel,T,0.03,0.02,yl,1.10);
					for( std::size_t k=0u;k<11u;++k ) eosState[k*nCells+c]=st[k];
					double q64[11];for( std::size_t k=0u;k<11u;++k ) q64[k]=static_cast<double>(st[k]);
					double tOut=0.0,pOut=0.0;
					Check(FireSim::InvertAcceptedConservativeStateV2(fuel,q64,11u,250.0,5000.0,
						FireStateProducerPrecision::Binary32,tOut,pOut,&error),
						std::string("Step 4: CPU V2 EOS accepts valid state for ")+fid);
					cpuT[c]=static_cast<float>(tOut);cpuP[c]=static_cast<float>(pOut);
				}
				std::vector<float> metalT,metalP;
				std::uint32_t failMask=99u;
				const bool okM=EvaluateFireProductionEOSV2Metal(eosShape,eosState,fuel.RecordId(),
					250.0f,5000.0f,desc,false,metalT,metalP,&failMask,&error);
				if( !okM ) std::cerr<<"Step 4 Metal EOS ("<<fid<<") detail: "<<error<<" mask="<<failMask<<'\n';
				// Check interior near-endpoint states are NOT snapped to 250 K or 5000 K!
				const bool noSnap=okM&&metalT[1]>250.02f&&metalT[2]>250.30f&&metalT[3]>250.60f&&
					metalT[9]<4999.5f&&metalT[10]<4999.9f;
				Check(okM&&failMask==0u&&noSnap&&
					MaxRelDiff(cpuT,metalT)<=1.0e-5f&&MaxRelDiff(cpuP,metalP)<=2.0e-6f,
					std::string("Step 4: Metal V2 certified EOS matches CPU V2 across [250, 5000] K without endpoint snapping for ")+fid);

				// Refusal checks: out-of-bracket energy -> bit 1 (StateRefused); NaN -> bit 0 (hard).
				auto outOfBracket=eosState;outOfBracket[10u*nCells+0u]-=5.0e6f;
				std::uint32_t maskRef=0u;
				Check(!EvaluateFireProductionEOSV2Metal(eosShape,outOfBracket,fuel.RecordId(),
					250.0f,5000.0f,desc,false,metalT,metalP,&maskRef,&error)&&(maskRef&2u)!=0u&&(maskRef&1u)==0u,
					std::string("Step 4: Metal V2 EOS classifies out-of-bracket state as StateRefused (bit 1) for ")+fid);
				auto nanState=eosState;nanState[10u*nCells+0u]=std::numeric_limits<float>::quiet_NaN();
				std::uint32_t maskNan=0u;
				Check(!EvaluateFireProductionEOSV2Metal(eosShape,nanState,fuel.RecordId(),
					250.0f,5000.0f,desc,false,metalT,metalP,&maskNan,&error)&&(maskNan&1u)!=0u,
					std::string("Step 4: Metal V2 EOS classifies NaN candidate as hard failure (bit 0) for ")+fid);
			}
		}

		// 5. V2 Divergence Target parity (S_src + D(f_N) + r70 drain + open & closed-box mean removal).
		{
			FireProductionScalarHeunFluxStageV2 stage;
			Check(ComposeFireProductionScalarHeunFluxStageV2CPU(FireProductionScalarHeunFluxRole::R0,
				fctReq,pfReq,stage,&error),
				"Step 4: compose CPU flux stage for divergence target parity");
			std::vector<float> srcDiv(cells,0.0f),candPR(cells,1.0f);
			for( std::size_t c=0u;c<cells;++c ) {
				srcDiv[c]=0.2f*std::sin(0.3f*static_cast<float>(c+1u));
				// Exercise bulk (|p/p0-1|<=0.0625), positive tail (1.12), and negative tail (0.85).
				candPR[c]=(c%7u==0u)?1.12f:((c%7u==3u)?0.85f:1.02f);
			}
			const float dt=0.002f;
			// Open box (no mean removal).
			std::vector<float> baseC,corrC,baseM,corrM;
			Check(ComposeFireProductionBaseDivergenceTargetV2CPU(stage,state,temp,srcDiv,baseC,&error)&&
				CorrectFireProductionDivergenceTargetV2CPU(baseC,candPR,dt,openB,corrC,&error)&&
				ComposeAndCorrectFireProductionDivergenceTargetV2Metal(stage,state,temp,srcDiv,candPR,dt,
					v2Desc,false,baseM,corrM,&error)&&
				MaxRelDiff(baseC,baseM)<=2.0e-6f&&MaxRelDiff(corrC,corrM)<=2.0e-6f,
				"Step 4: Metal V2 divergence target + r70 drain matches CPU V2 on open box");

			// Closed box (DF mean removal).
			auto closedStage=stage;
			closedStage.compositeFluxPair.boundary.fill(FireProductionProjectionWall);
			std::vector<float> cBaseC,cCorrC,cBaseM,cCorrM;
			Check(ComposeFireProductionBaseDivergenceTargetV2CPU(closedStage,state,temp,srcDiv,cBaseC,&error)&&
				CorrectFireProductionDivergenceTargetV2CPU(cBaseC,candPR,dt,closedStage.compositeFluxPair.boundary,cCorrC,&error)&&
				ComposeAndCorrectFireProductionDivergenceTargetV2Metal(closedStage,state,temp,srcDiv,candPR,dt,
					v2Desc,false,cBaseM,cCorrM,&error)&&
				MaxRelDiff(cBaseC,cBaseM)<=2.0e-6f&&MaxRelDiff(cCorrC,cCorrM)<=2.0e-6f,
				"Step 4: Metal V2 closed-box divergence target + r70 drain + DF mean removal matches CPU V2");
			double meanM=0.0;for( const float v : cCorrM ) meanM+=static_cast<double>(v);
			meanM/=static_cast<double>(cells);
			Check(std::fabs(meanM)<=1.0e-4,
				"Step 4: Metal V2 closed-box corrected divergence target has near-zero mean");
		}
#endif
	}

	void CheckStep5FastAndResidentStepV2Parity()
	{
		std::string error;
		const FireSimulationMethaneRecord& methane=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const FireSimulationTransportRecord& methaneTr=FireSimulationTransportRecord::OpenMethaneV2();
		FireManifoldDescriptor v1Desc,v2Desc;
		Check(FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
			FireSimulationTransportRecord::OpenV1(),v1Desc,&error)&&
			FireManifoldDescriptor::Build(methane,methaneTr,v2Desc,&error),
			"Step 5: build V1 and V2 descriptors");

		// 1. Working-set certificate & admission checks.
		{
			FireProductionProjectionShape s64;s64.nx=64u;s64.ny=64u;s64.nz=64u;s64.cellWidthM=0.05f;
			FireProductionProjectionShape sBig;sBig.nx=256u;sBig.ny=256u;sBig.nz=256u;sBig.cellWidthM=0.05f;
			std::uint64_t bytes64=0u,bad=9u;
			Check(FireProductionProjectedHeunV2MetalWorkingSetBytes(s64,v2Desc,bytes64,true,true)&&
				bytes64>0u&&bytes64<(UINT64_C(2)<<30u),
				"Step 5: 64^3 Metal V2 projected-Heun working set fits well under 2 GiB");
			Check(!FireProductionProjectedHeunV2MetalWorkingSetBytes(s64,v1Desc,bad,false,false)&&bad==0u,
				"Step 5: Metal V2 working-set certificate refuses V1 descriptor");
#ifdef __APPLE__
			std::uint64_t cert=0u,limit=0u;
			Check(FireProductionProjectedHeunV2MetalAdmitsWorkingSet(s64,v2Desc,true,true,cert,limit,&error)&&
				cert==bytes64&&cert<=limit,
				"Step 5: Metal V2 admission admits 64^3 within device recommendedMaxWorkingSetSize");
			Check(!FireProductionProjectedHeunV2MetalAdmitsWorkingSet(sBig,v2Desc,false,false,cert,limit,&error),
				"Step 5: Metal V2 admission refuses oversized 256^3 working set (> 2 GiB)");
#endif
		}

#ifdef __APPLE__
		const std::string fastSha=FireProductionFastModeV2MetalKernelSourceSHA256();
		const std::string certSha=FireProductionTransportV2MetalKernelSourceSHA256();
		Check(fastSha.size()==64u&&fastSha!=certSha,
			"Step 5: FastModeV2Source has a distinct 64-hex SHA256 (certified SourceV2 untouched)");

		// 2. Fast-mode EOS parity across all 3 fuels (including [250.05..250.65] and [4999.2..4999.7] K).
		{
			const char* fuels[3]={"methane","propane","wood"};
			const double testTemps[12]={250.0, 250.05, 250.35, 250.65, 300.0, 373.15,
				1200.0, 2300.0, 3500.0, 4999.2, 4999.7, 5000.0};
			for( const char* fid : fuels ) {
				const FireSimulationMethaneRecord& fuel=*FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fid);
				FireManifoldDescriptor desc;
				FireManifoldDescriptor::Build(fuel,FireSimulationTransportRecord::ForFuel(fuel),desc,&error);
				FireProductionProjectionShape eosShape;
				eosShape.nx=4u;eosShape.ny=4u;eosShape.nz=4u;eosShape.cellWidthM=0.05f;
				const std::size_t nCells=eosShape.CellCount();
				std::vector<float> eosState(11u*nCells,0.0f),cpuT(nCells,0.0f),cpuP(nCells,0.0f);
				for( std::size_t c=0u;c<nCells;++c ) {
					const double T=testTemps[c%12u];
					const double yl=(c%4u==1u&&T<370.0)?0.05:0.0;
					const auto st=MakeValidV2State(fuel,T,0.03,0.02,yl,1.10);
					for( std::size_t k=0u;k<11u;++k ) eosState[k*nCells+c]=st[k];
					double q64[11];for( std::size_t k=0u;k<11u;++k ) q64[k]=static_cast<double>(st[k]);
					double tOut=0.0,pOut=0.0;
					FireSim::InvertAcceptedConservativeStateV2(fuel,q64,11u,250.0,5000.0,
						FireStateProducerPrecision::Binary32,tOut,pOut,&error);
					cpuT[c]=static_cast<float>(tOut);cpuP[c]=static_cast<float>(pOut);
				}
				std::vector<float> fastT,fastP;
				std::uint32_t mask=99u;
				const bool okF=EvaluateFireProductionEOSV2Metal(eosShape,eosState,fuel.RecordId(),
					250.0f,5000.0f,desc,true,fastT,fastP,&mask,&error);
				const bool noSnap=okF&&fastT[1]>250.02f&&fastT[2]>250.30f&&fastT[3]>250.60f&&
					fastT[9]<4999.5f&&fastT[10]<4999.9f;
				Check(okF&&mask==0u&&noSnap&&
					MaxRelDiff(cpuT,fastT)<=2.0e-5f&&MaxRelDiff(cpuP,fastP)<=5.0e-6f,
					std::string("Step 5: Metal V2 fast-mode EOS matches CPU V2 without endpoint snapping for ")+fid);
			}
		}

		// Helper to build a complete FireProductionProjectedHeunV2Request.
		auto buildStepReq=[&](const FireProductionProjectionShape& shape,
			const std::array<FireProductionProjectionBoundary,6>& boundary,
			const bool withMistAndBed, const bool withExternal, const bool centered){
			const std::size_t cells=shape.CellCount();
			const auto amb=MakeValidV2State(methane,300.0,0.0,0.005,0.0,1.18);
			FireProductionProjectedHeunV2Request req;
			req.scalarContract.shape=shape;
			req.scalarContract.timeStepS=0.002f;
			req.scalarContract.boundary=boundary;
			req.scalarContract.ambient=amb;
			const FireCertifiedNullspace& advNull=methane.ConservativeReconstruction();
			req.scalarContract.nullity=advNull.nullity;
			req.scalarContract.nullspaceBasis.assign(advNull.orthonormalBasis.begin(),advNull.orthonormalBasis.end());
			req.scalarContract.coordinateProjector.assign(advNull.nullity*advNull.nullity,0.0f);
			for( std::size_t i=0u;i<advNull.nullity;++i ) req.scalarContract.coordinateProjector[i*advNull.nullity+i]=1.0f;
			const auto& ab=methane.AdmissibilityBoundsV2().coefficients;
			for( std::size_t s=0u;s<8u;++s ) {
				req.scalarContract.enthalpyBoundsJPerKG[s]=static_cast<float>(ab[11u*11u+2u+s]);
				req.scalarContract.enthalpyBoundsJPerKG[8u+s]=static_cast<float>(-ab[12u*11u+2u+s]);
			}
			req.scalarContract.nuH2OMass=static_cast<float>(methane.WaterProductMassPerFuelMass());
			req.scalarContract.feasibilityFactor=static_cast<float>(FireSim::kFireV2AcceptedStateKappaEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			req.scalarContract.assemblyReserveFactor=0.5f*req.scalarContract.feasibilityFactor;

			req.beginningConservativeValues.assign(11u*cells,0.0f);
			req.beginningTemperatureK.assign(cells,300.0f);
			for( std::size_t z=0u;z<shape.nz;++z )
				for( std::size_t y=0u;y<shape.ny;++y )
					for( std::size_t x=0u;x<shape.nx;++x ) {
						const std::size_t c=CellIndex(shape,x,y,z);
						double T=300.0,yf=0.0,yv=0.005,yl=0.0,rho=1.18;
						if( withMistAndBed ) {
							if( x>=2u&&x<=3u&&y>=2u&&y<=3u&&z>=2u ) { T=295.0; yv=0.015; yl=0.12; rho=1.35; }
							else if( x==4u&&y==3u&&z>=1u ) { T=650.0; yf=0.02; yv=0.02; rho=0.55; }
						}
						const auto st=MakeValidV2State(methane,T,yf,yv,yl,rho);
						for( std::size_t k=0u;k<11u;++k ) req.beginningConservativeValues[k*cells+c]=st[k];
						req.beginningTemperatureK[c]=static_cast<float>(T);
					}
			req.sourceDelta.assign(11u*cells,0.0f);
			req.divergenceTargetPerS.assign(cells,0.0f);
			for( unsigned int a=0u;a<3u;++a )
				req.beginningMomentumKGPerM2S[a].assign(FireProductionProjectionFaceCount(shape,a),0.0f);
			if( withExternal ) {
				for( unsigned int a=0u;a<3u;++a ) {
					const std::size_t fc=FireProductionProjectionFaceCount(shape,a);
					req.externalMomentumRateKGPerM2S2[a].assign(fc,0.0f);
					if( a==2u ) for( std::size_t f=0u;f<fc;++f ) req.externalMomentumRateKGPerM2S2[a][f]=-0.05f;
				}
			}
			if( withMistAndBed && boundary[4]==FireProductionProjectionWall ) {
				const std::size_t bf=shape.nx*shape.ny;
				req.scalarContract.bottomBed.inletMask.assign(bf,0u);
				req.scalarContract.bottomBed.fuelMassFluxKGPerM2S.assign(bf,0.0f);
				req.scalarContract.bottomBed.waterMassFluxKGPerM2S.assign(bf,0.0f);
				req.scalarContract.bottomBed.thermalFluxWPerM2.assign(bf,0.0f);
				req.bottomInjectionDensityKGPerM3.assign(bf,0.0f);
				const std::size_t fIn=2u*shape.nx+2u;
				req.scalarContract.bottomBed.inletMask[fIn]=1u;
				req.scalarContract.bottomBed.fuelMassFluxKGPerM2S[fIn]=0.015f;
				req.scalarContract.bottomBed.waterMassFluxKGPerM2S[fIn]=0.008f;
				req.scalarContract.bottomBed.thermalFluxWPerM2[fIn]=150.0f;
				req.bottomInjectionDensityKGPerM3[fIn]=0.62f;
				req.scalarContract.bottomBed.thermalFluxWPerM2[0u]=-20.0f; // conductive wall
			}
			req.forceContract.shape=shape;
			req.forceContract.timeStepS=req.scalarContract.timeStepS;
			req.forceContract.ambientDensityKGPerM3=1.18f;
			req.forceContract.vremanCoefficient=0.07f;
			req.forceContract.gravityMPerS2={{0.0f,0.0f,-9.81f}};
			req.forceContract.boundary=boundary;
			req.ambientTemperatureK=300.0f;
			req.projectionTolerancePerS=1.0e-3f;
			req.centeredMomentumCarrier=centered;
			req.fuelRecordId=methane.RecordId();
			req.sourceIdentity=FireProductionV2SourceIdentity(req);
			return req;
		};

		const auto cpuEOS=FireRun::MakeFireProductionV2AcceptedStateEOS(v2Desc,250.0,5000.0);

		// 3. Quiescent closed mist box: zero-drift parity (certified & fast).
		{
			FireProductionProjectionShape sh;sh.nx=6u;sh.ny=6u;sh.nz=6u;sh.cellWidthM=0.05f;
			std::array<FireProductionProjectionBoundary,6> closedB;closedB.fill(FireProductionProjectionWall);
			auto req=buildStepReq(sh,closedB,false,false,true);
			FireProductionProjectedHeunV2Result cpuRes,metalCert,metalFast;
			Check(AdvanceFireProductionProjectedHeunV2CPU(req,cpuEOS,cpuRes,&error),
				"Step 5: quiescent closed CPU V2 step succeeds: "+error);
			const bool okCert=AttemptFireProductionProjectedHeunV2StepMetal(req,v2Desc,false,metalCert,&error);
			if( !okCert ) std::cerr<<"Step 5 quiescent cert detail: "<<error<<'\n';
			const bool okFast=AttemptFireProductionProjectedHeunV2StepMetal(req,v2Desc,true,metalFast,&error);
			if( !okFast ) std::cerr<<"Step 5 quiescent fast detail: "<<error<<'\n';
			Check(okCert&&okFast&&metalCert.accepted&&metalFast.accepted&&
				metalCert.commutingIdentityPassed&&metalCert.carrierIdentityPassed&&
				metalFast.commutingIdentityPassed&&metalFast.carrierIdentityPassed&&
				metalCert.residentInterstageDeviceToHostTransferCount==0u&&
				metalCert.residentActualMetalAllocationBytes<=metalCert.residentCertifiedWorkingSetBytes&&
				MaxRelDiff(cpuRes.acceptedConservativeValues,metalCert.acceptedConservativeValues)<=2.0e-5f&&
				MaxRelDiff(cpuRes.acceptedTemperatureK,metalCert.acceptedTemperatureK)<=2.0e-5f&&
				MaxRelDiff(cpuRes.acceptedConservativeValues,metalFast.acceptedConservativeValues)<=5.0e-5f,
				"Step 5: quiescent closed-box Metal V2 (certified & fast) matches CPU V2 with zero interstage D2H");
		}

		// 4. Open box with sinking mist column + hot plume + V2 bed inlet + external momentum rate
		//    (both centeredMomentumCarrier=true and false, both certified & fast, plus 5-step run!).
		for( const bool centered : {true, false} ) {
			FireProductionProjectionShape sh;sh.nx=6u;sh.ny=6u;sh.nz=6u;sh.cellWidthM=0.05f;
			std::array<FireProductionProjectionBoundary,6> openB={{
				FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
				FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
				FireProductionProjectionWall,FireProductionProjectionPressureOpen}};
			auto req=buildStepReq(sh,openB,true,true,centered);
			FireProductionProjectedHeunV2Result cpuRes,metalCert,metalFast;
			const bool okC=AdvanceFireProductionProjectedHeunV2CPU(req,cpuEOS,cpuRes,&error);
			const bool okMC=AttemptFireProductionProjectedHeunV2StepMetal(req,v2Desc,false,metalCert,&error);
			if( !okMC ) std::cerr<<"Step 5 open cert (centered="<<centered<<") detail: "<<error<<'\n';
			const bool okMF=AttemptFireProductionProjectedHeunV2StepMetal(req,v2Desc,true,metalFast,&error);
			if( !okMF ) std::cerr<<"Step 5 open fast (centered="<<centered<<") detail: "<<error<<'\n';
			float maxVelC=0.0f,maxVelF=0.0f;
			if( okC&&okMC&&okMF ) for( unsigned int a=0u;a<3u;++a ) {
				maxVelC=std::max(maxVelC,MaxRelDiff(cpuRes.acceptedVelocityMPerS[a],metalCert.acceptedVelocityMPerS[a]));
				maxVelF=std::max(maxVelF,MaxRelDiff(cpuRes.acceptedVelocityMPerS[a],metalFast.acceptedVelocityMPerS[a]));
			}
			// Rounding analysis for full 3-stage projected-Heun step:
			// Transport runs PCHIP/Wilke in fp32 on Metal vs double on CPU (~1e-5); coupled
			// through R0->R1->Heun->R2 projections and FCT, single-step state/T/u agree within <= 2e-4.
			Check(okC&&okMC&&okMF&&
				metalCert.accepted&&metalFast.accepted&&
				metalCert.commutingIdentityPassed&&metalCert.carrierIdentityPassed&&
				metalFast.commutingIdentityPassed&&metalFast.carrierIdentityPassed&&
				metalCert.residentInterstageDeviceToHostTransferCount==0u&&
				metalCert.residentActualMetalAllocationBytes<=metalCert.residentCertifiedWorkingSetBytes&&
				MaxRelDiff(cpuRes.acceptedConservativeValues,metalCert.acceptedConservativeValues)<=2.0e-4f&&
				MaxRelDiff(cpuRes.acceptedTemperatureK,metalCert.acceptedTemperatureK)<=2.0e-4f&&
				MaxRelDiff(cpuRes.acceptedPressureRatio,metalCert.acceptedPressureRatio)<=2.0e-4f&&
				maxVelC<=2.0e-4f&&
				MaxRelDiff(cpuRes.acceptedConservativeValues,metalFast.acceptedConservativeValues)<=2.0e-4f&&
				MaxRelDiff(cpuRes.acceptedTemperatureK,metalFast.acceptedTemperatureK)<=2.0e-4f&&
				maxVelF<=2.0e-4f,
				std::string("Step 5: open mist+plume+bed+external Metal V2 (centered=")+(centered?"1":"0")+
				") matches CPU V2 in certified & fast modes");

			// Multi-step short run (5 steps) for production default centered=true.
			if( centered ) {
				auto reqC=req,reqMC=req,reqMF=req;
				bool allOK=true;
				for( int step=0;step<5&&allOK;++step ) {
					FireProductionProjectedHeunV2Result rC,rMC,rMF;
					allOK=AdvanceFireProductionProjectedHeunV2CPU(reqC,cpuEOS,rC,&error)&&
						AttemptFireProductionProjectedHeunV2StepMetal(reqMC,v2Desc,false,rMC,&error)&&
						AttemptFireProductionProjectedHeunV2StepMetal(reqMF,v2Desc,true,rMF,&error);
					if( !allOK ) break;
					reqC.beginningConservativeValues=rC.acceptedConservativeValues;
					reqC.beginningTemperatureK=rC.acceptedTemperatureK;
					reqC.beginningMomentumKGPerM2S=rC.acceptedMomentumKGPerM2S;
					reqMC.beginningConservativeValues=rMC.acceptedConservativeValues;
					reqMC.beginningTemperatureK=rMC.acceptedTemperatureK;
					reqMC.beginningMomentumKGPerM2S=rMC.acceptedMomentumKGPerM2S;
					reqMF.beginningConservativeValues=rMF.acceptedConservativeValues;
					reqMF.beginningTemperatureK=rMF.acceptedTemperatureK;
					reqMF.beginningMomentumKGPerM2S=rMF.acceptedMomentumKGPerM2S;
				}
				// Verify mist column actually sinks (negative z-velocity at mist face (2,2,2)) and
				// 5-step CPU vs Metal trajectories stay tightly aligned (<= 1e-3 relative).
				const std::size_t mistZ=FaceIndex(sh,2u,2u,2u,2u);
				const bool mistSinks=reqMC.beginningMomentumKGPerM2S[2][mistZ]<0.0f&&
					reqMF.beginningMomentumKGPerM2S[2][mistZ]<0.0f;
				Check(allOK&&mistSinks&&
					MaxRelDiff(reqC.beginningConservativeValues,reqMC.beginningConservativeValues)<=1.0e-3f&&
					MaxRelDiff(reqC.beginningTemperatureK,reqMC.beginningTemperatureK)<=1.0e-3f&&
					MaxRelDiff(reqC.beginningConservativeValues,reqMF.beginningConservativeValues)<=1.0e-3f&&
					MaxRelDiff(reqC.beginningTemperatureK,reqMF.beginningTemperatureK)<=1.0e-3f,
					"Step 5: 5-step V2 Metal short run (certified & fast) matches CPU V2 and sinks mist column");
			}
		}

		// 5. Typed retryable rejections: LowStateEnvelope, StateRefused, and hard sourceIdentity mismatch.
		{
			FireProductionProjectionShape sh;sh.nx=4u;sh.ny=4u;sh.nz=4u;sh.cellWidthM=0.05f;
			std::array<FireProductionProjectionBoundary,6> closedB;closedB.fill(FireProductionProjectionWall);
			auto lowRej=buildStepReq(sh,closedB,false,false,true);
			lowRej.sourceDelta[2u*sh.CellCount()+0u]=-5.0f;
			lowRej.sourceIdentity=FireProductionV2SourceIdentity(lowRej);
			FireProductionProjectedHeunV2Result resLow;
			Check(!AttemptFireProductionProjectedHeunV2StepMetal(lowRej,v2Desc,false,resLow,&error)&&
				resLow.retryableRejection==FireProductionV2StepRejection::LowStateEnvelope,
				"Step 5: Metal V2 step classifies FCT low-state violation as retryable LowStateEnvelope");

			auto eosRej=buildStepReq(sh,closedB,false,false,true);
			// Violate A_3s affine rows while keeping 13-row FCT bounds satisfied -> finite EOS StateRefused.
			eosRej.sourceDelta[0u*sh.CellCount()+0u]=0.05f;
			eosRej.sourceDelta[2u*sh.CellCount()+0u]=0.0f;
			eosRej.sourceDelta[3u*sh.CellCount()+0u]=0.05f;
			eosRej.sourceIdentity=FireProductionV2SourceIdentity(eosRej);
			FireProductionProjectedHeunV2Result resEOS;
			Check(!AttemptFireProductionProjectedHeunV2StepMetal(eosRej,v2Desc,false,resEOS,&error)&&
				resEOS.retryableRejection==FireProductionV2StepRejection::StateRefused,
				"Step 5: Metal V2 step classifies finite EOS refusal as retryable StateRefused");

			auto badId=buildStepReq(sh,closedB,false,false,true);
			badId.sourceIdentity^=UINT64_C(1);
			FireProductionProjectedHeunV2Result resHard;
			Check(!AttemptFireProductionProjectedHeunV2StepMetal(badId,v2Desc,false,resHard,&error)&&
				resHard.retryableRejection==FireProductionV2StepRejection::None,
				"Step 5: Metal V2 step classifies sourceIdentity mismatch as hard failure (None)");
		}
#endif
	}

	void CheckStep6DriverParityAndStopResumeV2()
	{
#if defined(__APPLE__)
		FireProductionComputeCapability cap;
		QueryFireProductionComputeCapability(cap);
		if( !cap.available ) return;
		using namespace RISE::FireRun;
		const std::filesystem::path scratch=TestSupport::ScratchRunDir("FireV2MetalParityTest_","step6");
		std::error_code ec;
		std::filesystem::create_directories(scratch,ec);
		const double tier=4.0,pool=0.3,hrr=33.0;

		auto makeOpts=[&](const bool cpu,const bool fast){
			FireRunPersistenceOptions p;
			p.cpuBackend=cpu;p.productionMetal=true;p.portedProductionTransport=true;
			p.manifoldV2=true;p.fuelId="methane";p.ambientRelativeHumidity=0.5;
			if( fast ) p.config.Set(FireRunSetting::FastMode,"1");
			return p;
		};

		// 1. 4-step tier-4 driver parity: CPU V2 vs Metal V2 (certified and fast).
		const std::filesystem::path ckptCPU=scratch/"cpu_4.checkpoint";
		const std::filesystem::path ckptMetCert=scratch/"metal_cert_4.checkpoint";
		const std::filesystem::path ckptMetFast=scratch/"metal_fast_4.checkpoint";
		FireRunPersistenceOptions pCPU=makeOpts(true,false);pCPU.finalCheckpointPath=ckptCPU;
		FireRunPersistenceOptions pMetCert=makeOpts(false,false);pMetCert.finalCheckpointPath=ckptMetCert;
		FireRunPersistenceOptions pMetFast=makeOpts(false,true);pMetFast.finalCheckpointPath=ckptMetFast;
		const SolverFrameValues vCPU=RunFireMethaneDriver(4u,4u,0.0,1.0,1.0,tier,pool,hrr,pCPU);
		const SolverFrameValues vMetCert=RunFireMethaneDriver(4u,4u,0.0,1.0,1.0,tier,pool,hrr,pMetCert);
		const SolverFrameValues vMetFast=RunFireMethaneDriver(4u,4u,0.0,1.0,1.0,tier,pool,hrr,pMetFast);
		FireRunV2Checkpoint cCPU,cMetCert,cMetFast;
		std::string err;
		const bool loadedAll=vCPU.succeeded&&vMetCert.succeeded&&vMetFast.succeeded&&
			LoadFireRunV2Checkpoint(ckptCPU,cCPU,err)&&
			LoadFireRunV2Checkpoint(ckptMetCert,cMetCert,err)&&
			LoadFireRunV2Checkpoint(ckptMetFast,cMetFast,err);
		auto maxRelD=[](const std::vector<double>& a,const std::vector<double>& b){
			if( a.size()!=b.size() ) return 1.0e30;
			double mx=0.0;
			for( std::size_t i=0u;i<a.size();++i )
				mx=std::max(mx,std::fabs(a[i]-b[i])/std::max(1.0,std::max(std::fabs(a[i]),std::fabs(b[i]))));
			return mx;
		};
		const double qCertDiff=loadedAll?maxRelD(cCPU.v2.conservativeV2,cMetCert.v2.conservativeV2):1.0;
		const double tCertDiff=loadedAll?maxRelD(cCPU.v2.temperatureK,cMetCert.v2.temperatureK):1.0;
		const double qFastDiff=loadedAll?maxRelD(cCPU.v2.conservativeV2,cMetFast.v2.conservativeV2):1.0;
		const double tFastDiff=loadedAll?maxRelD(cCPU.v2.temperatureK,cMetFast.v2.temperatureK):1.0;
		std::printf("  [Step 6] 4-step tier-4 driver parity: cert maxRel(Q)=%.3e maxRel(T)=%.3e; fast maxRel(Q)=%.3e maxRel(T)=%.3e\n",
			qCertDiff,tCertDiff,qFastDiff,tFastDiff);
		Check(loadedAll&&qCertDiff<=1.0e-3&&tCertDiff<=1.0e-3&&qFastDiff<=2.0e-3&&tFastDiff<=2.0e-3,
			"Step 6: 4-step tier-4 V2 driver matches CPU on Metal (certified & fast)");

		// 2. Stop/resume exact byte identity on Metal V2 (certified):
		//    4 steps uninterrupted vs 2 steps + save version-16 checkpoint + resume 2 steps.
		const std::filesystem::path ckptMet2=scratch/"metal_cert_2.checkpoint";
		const std::filesystem::path ckptMetResumed=scratch/"metal_cert_resumed_4.checkpoint";
		FireRunPersistenceOptions pMet2=makeOpts(false,false);pMet2.finalCheckpointPath=ckptMet2;
		const SolverFrameValues vMet2=RunFireMethaneDriver(4u,2u,0.0,1.0,1.0,tier,pool,hrr,pMet2);
		FireRunPersistenceOptions pMetResume=makeOpts(false,false);
		pMetResume.generalResume=true;
		pMetResume.generalResumeCheckpointPath=ckptMet2;
		pMetResume.finalCheckpointPath=ckptMetResumed;
		pMetResume.restoreValues=[](SolverFrameValues&,std::string&){return true;};
		const SolverFrameValues vMetResumed=RunFireMethaneDriver(4u,4u,0.0,1.0,1.0,tier,pool,hrr,pMetResume);
		FireRunV2Checkpoint cResumed;
		const bool resumeLoaded=vMet2.succeeded&&vMetResumed.succeeded&&
			LoadFireRunV2Checkpoint(ckptMetResumed,cResumed,err);
		bool byteIdentical=resumeLoaded&&
			cMetCert.run.acceptedSteps==4u&&cResumed.run.acceptedSteps==4u&&
			cMetCert.run.simulationTimeS==cResumed.run.simulationTimeS&&
			cMetCert.run.values.acceptedTimeStepHistoryS==cResumed.run.values.acceptedTimeStepHistoryS&&
			cMetCert.v2.conservativeV2==cResumed.v2.conservativeV2&&
			cMetCert.v2.temperatureK==cResumed.v2.temperatureK&&
			cMetCert.v2.interphaseCarry==cResumed.v2.interphaseCarry&&
			cMetCert.v2.interphaseMomentumCarryKGPerM2S==cResumed.v2.interphaseMomentumCarryKGPerM2S&&
			cMetCert.v2.radSyncCarryJPerM3==cResumed.v2.radSyncCarryJPerM3&&
			cMetCert.binding.SameAs(cResumed.binding);
		for( unsigned int a=0u;byteIdentical&&a<3u;++a )
			byteIdentical=byteIdentical&&
				cMetCert.run.momentum.component[a]==cResumed.run.momentum.component[a]&&
				cMetCert.run.velocity.component[a]==cResumed.run.velocity.component[a];
		Check(byteIdentical,
			"Step 6: Metal V2 stop/resume at step 2->4 is exact byte-identical to uninterrupted 4-step Metal run");
		std::filesystem::remove_all(TestSupport::ScratchTestRoot("FireV2MetalParityTest_"),ec);
#endif
	}
}

int main()
{
	CheckForceV2Parity();
	CheckStep4TransportAndEOSV2Parity();
	CheckStep5FastAndResidentStepV2Parity();
	CheckStep6DriverParityAndStopResumeV2();
	if( failures ) {
		std::cerr << "FireV2MetalParityTest: " << failures << " failure(s)\n";
		return 1;
	}
	std::cout << "FireV2MetalParityTest: all checks passed\n";
	return 0;
}
