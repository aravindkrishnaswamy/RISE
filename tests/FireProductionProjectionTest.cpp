//////////////////////////////////////////////////////////////////////
//
//  FireProductionProjectionTest.cpp - production P2 manufactured gates
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireProductionCompute.h"   // M8b: Metal availability skip
#include <cstdio>
#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireProductionProjection.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../tools/fire_simulator_core.h"
#include "FireRunConfigTestEnvironment.h"   // RISE_FIRE_* fixture variables -> the run configuration

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <new>
#include <sstream>
#include <string>

namespace
{
	// Per thread: Metal and system frameworks allocate on their own threads, and an
	// injected failure there ends the process.
	thread_local bool denyTestAllocations=false;
}

void* operator new( std::size_t bytes )
{
	if( denyTestAllocations ) throw std::bad_alloc();
	if( void* memory=std::malloc(bytes) ) return memory;
	throw std::bad_alloc();
}

void operator delete( void* memory ) noexcept {std::free(memory);}
void operator delete( void* memory, std::size_t ) noexcept {std::free(memory);}

namespace
{
	int failures=0;

	void Check( bool condition, const char* message )
	{
		if( !condition ) {std::cerr << "FAIL: " << message << '\n';++failures;}
	}

	std::size_t Cell( const RISE::FireProductionProjectionShape& shape,
		std::size_t x,std::size_t y,std::size_t z )
	{
		return (z*shape.ny+y)*shape.nx+x;
	}

	std::size_t Face( const RISE::FireProductionProjectionShape& shape,
		unsigned int axis,std::size_t x,std::size_t y,std::size_t z )
	{
		if( axis==0u ) return (z*shape.ny+y)*(shape.nx+1u)+x;
		if( axis==1u ) return (z*(shape.ny+1u)+y)*shape.nx+x;
		return (z*shape.ny+y)*shape.nx+x;
	}

	RISE::FireProductionProjectionRequest EmptyRequest( std::size_t nx,
		std::size_t ny,std::size_t nz )
	{
		RISE::FireProductionProjectionRequest request;
		request.shape.nx=nx;request.shape.ny=ny;request.shape.nz=nz;
		request.shape.cellWidthM=0.1f;request.timeStepS=0.01f;
		request.ambientDensityKGPerM3=1.0f;
		request.gasDensityKGPerM3.assign(request.shape.CellCount(),1.0f);
		request.divergenceTargetPerS.assign(request.shape.CellCount(),0.0f);
		for( unsigned int axis=0;axis<3u;++axis ) request.provisionalMomentumKGPerM2S[axis].
			assign(RISE::FireProductionProjectionFaceCount(request.shape,axis),0.0f);
		return request;
	}

	void SetBoundary( RISE::FireProductionProjectionRequest& request,
		RISE::FireProductionProjectionBoundary kind )
	{
		request.boundary.fill(kind);
	}

	float IndependentFaceDensity( const RISE::FireProductionProjectionRequest& request,
		unsigned int axis,std::size_t x,std::size_t y,std::size_t z )
	{
		const RISE::FireProductionProjectionShape& shape=request.shape;
		std::size_t lowX=x,lowY=y,lowZ=z,highX=x,highY=y,highZ=z;
		const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
		const std::size_t extent=axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
		if( coordinate>0u&&coordinate<extent ) {
			if( axis==0u ) --lowX;if( axis==1u ) --lowY;if( axis==2u ) --lowZ;
			return 0.5f*request.gasDensityKGPerM3[Cell(shape,lowX,lowY,lowZ)]+
				0.5f*request.gasDensityKGPerM3[Cell(shape,highX,highY,highZ)];
		}
		const unsigned int side=2u*axis+(coordinate?1u:0u);
		if( request.boundary[side]==RISE::FireProductionProjectionPeriodic ) {
			if( axis==0u ) {lowX=shape.nx-1u;highX=0u;}
			if( axis==1u ) {lowY=shape.ny-1u;highY=0u;}
			if( axis==2u ) {lowZ=shape.nz-1u;highZ=0u;}
			return 0.5f*request.gasDensityKGPerM3[Cell(shape,lowX,lowY,lowZ)]+
				0.5f*request.gasDensityKGPerM3[Cell(shape,highX,highY,highZ)];
		}
		if( axis==0u ) highX=coordinate?shape.nx-1u:0u;
		if( axis==1u ) highY=coordinate?shape.ny-1u:0u;
		if( axis==2u ) highZ=coordinate?shape.nz-1u:0u;
		return request.boundary[side]==RISE::FireProductionProjectionPressureOpen?
			0.5f*request.gasDensityKGPerM3[Cell(shape,highX,highY,highZ)]+
			0.5f*request.ambientDensityKGPerM3:
			request.gasDensityKGPerM3[Cell(shape,highX,highY,highZ)];
	}

	bool EveryZero( const RISE::FireProductionProjectionResult& result )
	{
		if( !std::all_of(result.pressurePa.begin(),result.pressurePa.end(),
			[](float value){return value==0.0f;}) ) return false;
		for( unsigned int axis=0;axis<3u;++axis ) {
			if( !std::all_of(result.velocityMPerS[axis].begin(),result.velocityMPerS[axis].end(),
				[](float value){return value==0.0f;}) ) return false;
			if( !std::all_of(result.momentumKGPerM2S[axis].begin(),result.momentumKGPerM2S[axis].end(),
				[](float value){return value==0.0f;}) ) return false;
		}
		for( const std::vector<unsigned char>& side : result.pressureOpenInflow )
			if( !std::all_of(side.begin(),side.end(),
				[](unsigned char value){return value==0u;}) ) return false;
		return result.maximumPreProjectionResidualPerS==0.0f&&
			result.maximumPostProjectionResidualPerS==0.0f&&
			result.maximumOpenComplementarityDiscrepancyMPerS==0.0f&&
			result.removedFineRightHandSideMean==0.0f;
	}

	bool SameProjectionEvidence( const RISE::FireProductionProjectionResult& a,
		const RISE::FireProductionProjectionResult& b )
	{
		return a.faceDensityKGPerM3==b.faceDensityKGPerM3&&
			a.velocityMPerS==b.velocityMPerS&&a.momentumKGPerM2S==b.momentumKGPerM2S&&
			a.pressurePa==b.pressurePa&&a.pressureOpenInflow==b.pressureOpenInflow&&
			a.maximumPreProjectionResidualPerS==b.maximumPreProjectionResidualPerS&&
			a.maximumPostProjectionResidualPerS==b.maximumPostProjectionResidualPerS&&
			a.maximumOpenComplementarityDiscrepancyMPerS==
				b.maximumOpenComplementarityDiscrepancyMPerS&&
			a.removedFineRightHandSideMean==b.removedFineRightHandSideMean&&
			a.executedVCycleCount==b.executedVCycleCount&&
			a.executedJacobiSweepCount==b.executedJacobiSweepCount&&
			a.residentUploadStagingCount==b.residentUploadStagingCount&&
			a.residentInterstageDeviceToHostTransferCount==
				b.residentInterstageDeviceToHostTransferCount&&
			a.residentTerminalStagingCount==b.residentTerminalStagingCount&&
			a.residentCommandCommitCount==b.residentCommandCommitCount&&
			a.residentProjectionInvocationCount==b.residentProjectionInvocationCount&&
			a.residentCertifiedWorkingSetBytes==b.residentCertifiedWorkingSetBytes&&
			a.residentActualMetalAllocationBytes==b.residentActualMetalAllocationBytes&&
			a.validationPassed==b.validationPassed;
	}

	bool EveryWallFaceOverwritten( const RISE::FireProductionProjectionRequest& request,
		const RISE::FireProductionProjectionResult& result )
	{
		for( unsigned int axis=0;axis<3u;++axis ) {
			const std::size_t ex=axis==0u?request.shape.nx+1u:request.shape.nx;
			const std::size_t ey=axis==1u?request.shape.ny+1u:request.shape.ny;
			const std::size_t ez=axis==2u?request.shape.nz+1u:request.shape.nz;
			const std::size_t extent=axis==0u?request.shape.nx:
				(axis==1u?request.shape.ny:request.shape.nz);
			for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
				for( std::size_t x=0;x<ex;++x ) {
				const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
				if( coordinate!=0u&&coordinate!=extent ) continue;
				const std::size_t face=Face(request.shape,axis,x,y,z);
				if( result.faceDensityKGPerM3[axis][face]!=2.0f||
					result.momentumKGPerM2S[axis][face]!=0.0f||
					result.velocityMPerS[axis][face]!=0.0f ) return false;
			}
		}
		return true;
	}

	bool WithinTwoULPs( float value, float reference )
	{
		float low=reference,high=reference;
		for( unsigned int step=0;step<2u;++step ) {
			low=std::nextafter(low,-std::numeric_limits<float>::infinity());
			high=std::nextafter(high,std::numeric_limits<float>::infinity());
		}
		return value>=low&&value<=high;
	}

	float IndependentResidual( const RISE::FireProductionProjectionRequest& request,
		const RISE::FireProductionProjectionResult& result )
	{
		float maximum=0.0f;
		for( std::size_t z=0;z<request.shape.nz;++z )
			for( std::size_t y=0;y<request.shape.ny;++y )
				for( std::size_t x=0;x<request.shape.nx;++x ) {
					const float residual=(result.velocityMPerS[0][Face(request.shape,0u,x+1u,y,z)]-
						result.velocityMPerS[0][Face(request.shape,0u,x,y,z)]+
						result.velocityMPerS[1][Face(request.shape,1u,x,y+1u,z)]-
						result.velocityMPerS[1][Face(request.shape,1u,x,y,z)]+
						result.velocityMPerS[2][Face(request.shape,2u,x,y,z+1u)]-
						result.velocityMPerS[2][Face(request.shape,2u,x,y,z)])/
						request.shape.cellWidthM-request.divergenceTargetPerS[Cell(request.shape,x,y,z)];
					maximum=std::max(maximum,std::fabs(residual));
				}
		return maximum;
	}

	float IndependentPreProjectionResidual( const RISE::FireProductionProjectionRequest& request )
	{
		std::array<std::vector<float>,3> velocity;
		for( unsigned int axis=0;axis<3u;++axis ) {
			velocity[axis].resize(request.provisionalMomentumKGPerM2S[axis].size());
			const std::size_t ex=axis==0u?request.shape.nx+1u:request.shape.nx;
			const std::size_t ey=axis==1u?request.shape.ny+1u:request.shape.ny;
			const std::size_t ez=axis==2u?request.shape.nz+1u:request.shape.nz;
			const std::size_t extent=axis==0u?request.shape.nx:
				(axis==1u?request.shape.ny:request.shape.nz);
			for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
				for( std::size_t x=0;x<ex;++x ) {
					const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
					const unsigned int side=2u*axis+(coordinate?1u:0u);
					const bool wall=(coordinate==0u||coordinate==extent)&&
						request.boundary[side]==RISE::FireProductionProjectionWall;
					const std::size_t face=Face(request.shape,axis,x,y,z);
					velocity[axis][face]=wall?0.0f:
						request.provisionalMomentumKGPerM2S[axis][face]/
						IndependentFaceDensity(request,axis,x,y,z);
				}
		}
		RISE::FireProductionProjectionResult provisional;
		provisional.velocityMPerS=std::move(velocity);
		return IndependentResidual(request,provisional);
	}

	float IndependentOpenComplementarity(
		const RISE::FireProductionProjectionRequest& request,
		const RISE::FireProductionProjectionResult& result )
	{
		float maximum=0.0f;
		for( unsigned int side=0;side<6u;++side ) {
			if( request.boundary[side]!=RISE::FireProductionProjectionPressureOpen ) continue;
			const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
			const std::size_t firstCount=axis==0u?request.shape.ny:request.shape.nx;
			const std::size_t secondCount=axis==2u?request.shape.ny:request.shape.nz;
			for( std::size_t second=0;second<secondCount;++second )
				for( std::size_t first=0;first<firstCount;++first ) {
					std::size_t x=0u,y=0u,z=0u;
					if( axis==0u ) {x=positive?request.shape.nx:0u;y=first;z=second;}
					if( axis==1u ) {x=first;y=positive?request.shape.ny:0u;z=second;}
					if( axis==2u ) {x=first;y=second;z=positive?request.shape.nz:0u;}
					const float outward=(positive?1.0f:-1.0f)*
						result.velocityMPerS[axis][Face(request.shape,axis,x,y,z)];
					const bool inflow=result.pressureOpenInflow[side][second*firstCount+first]!=0u;
					maximum=std::max(maximum,inflow?std::max(0.0f,outward):
						std::max(0.0f,-outward));
				}
		}
		return maximum;
	}

	bool MomentumVelocityIdentity( const RISE::FireProductionProjectionResult& result )
	{
		for( unsigned int axis=0;axis<3u;++axis )
			for( std::size_t face=0;face<result.velocityMPerS[axis].size();++face )
				if( result.velocityMPerS[axis][face]!=result.momentumKGPerM2S[axis][face]/
					result.faceDensityKGPerM3[axis][face] ) return false;
		return true;
	}

	bool EveryPeriodicSeamExact( const RISE::FireProductionProjectionShape& shape,
		const RISE::FireProductionProjectionResult& result )
	{
		for( unsigned int axis=0;axis<3u;++axis ) {
			const std::size_t firstCount=axis==0u?shape.ny:shape.nx;
			const std::size_t secondCount=axis==2u?shape.ny:shape.nz;
			for( std::size_t second=0;second<secondCount;++second )
				for( std::size_t first=0;first<firstCount;++first ) {
					std::size_t x0=0u,y0=0u,z0=0u,x1=0u,y1=0u,z1=0u;
					if( axis==0u ) {x1=shape.nx;y0=y1=first;z0=z1=second;}
					if( axis==1u ) {y1=shape.ny;x0=x1=first;z0=z1=second;}
					if( axis==2u ) {z1=shape.nz;x0=x1=first;y0=y1=second;}
					const std::size_t low=Face(shape,axis,x0,y0,z0);
					const std::size_t high=Face(shape,axis,x1,y1,z1);
					if( result.faceDensityKGPerM3[axis][low]!=result.faceDensityKGPerM3[axis][high]||
						result.momentumKGPerM2S[axis][low]!=result.momentumKGPerM2S[axis][high]||
						result.velocityMPerS[axis][low]!=result.velocityMPerS[axis][high] ) return false;
				}
		}
		return true;
	}

	struct DoubleLevel
	{
		std::size_t nx,ny,nz;
		double spacing[3];
		std::vector<double> density,rhs,pressure,temporary,residual,diagonal;
		std::array<std::vector<double>,3> beta;
	};

	std::size_t DoubleCell( const DoubleLevel& level,
		std::size_t x,std::size_t y,std::size_t z )
	{
		return (z*level.ny+y)*level.nx+x;
	}

	std::size_t DoubleFace( const DoubleLevel& level,unsigned int axis,
		std::size_t x,std::size_t y,std::size_t z )
	{
		if( axis==0u ) return (z*level.ny+y)*(level.nx+1u)+x;
		if( axis==1u ) return (z*(level.ny+1u)+y)*level.nx+x;
		return (z*level.ny+y)*level.nx+x;
	}

	void BuildDoubleWallCoefficients( DoubleLevel& level )
	{
		level.beta[0].assign((level.nx+1u)*level.ny*level.nz,0.0);
		level.beta[1].assign(level.nx*(level.ny+1u)*level.nz,0.0);
		level.beta[2].assign(level.nx*level.ny*(level.nz+1u),0.0);
		for( std::size_t z=0;z<level.nz;++z ) for( std::size_t y=0;y<level.ny;++y )
			for( std::size_t x=1u;x<level.nx;++x ) level.beta[0][DoubleFace(
				level,0u,x,y,z)]=1.0/(0.5*level.density[DoubleCell(level,x-1u,y,z)]+
				0.5*level.density[DoubleCell(level,x,y,z)]);
		for( std::size_t z=0;z<level.nz;++z ) for( std::size_t y=1u;y<level.ny;++y )
			for( std::size_t x=0;x<level.nx;++x ) level.beta[1][DoubleFace(
				level,1u,x,y,z)]=1.0/(0.5*level.density[DoubleCell(level,x,y-1u,z)]+
				0.5*level.density[DoubleCell(level,x,y,z)]);
		for( std::size_t z=1u;z<level.nz;++z ) for( std::size_t y=0;y<level.ny;++y )
			for( std::size_t x=0;x<level.nx;++x ) level.beta[2][DoubleFace(
				level,2u,x,y,z)]=1.0/(0.5*level.density[DoubleCell(level,x,y,z-1u)]+
				0.5*level.density[DoubleCell(level,x,y,z)]);
		level.diagonal.assign(level.nx*level.ny*level.nz,0.0);
		for( std::size_t z=0;z<level.nz;++z ) for( std::size_t y=0;y<level.ny;++y )
			for( std::size_t x=0;x<level.nx;++x ) {
				double value=0.0;
				for( unsigned int axis=0;axis<3u;++axis ) {
					std::size_t hx=x,hy=y,hz=z;
					if( axis==0u ) ++hx;if( axis==1u ) ++hy;if( axis==2u ) ++hz;
					const double scale=1.0/(level.spacing[axis]*level.spacing[axis]);
					value+=level.beta[axis][DoubleFace(level,axis,x,y,z)]*scale;
					value+=level.beta[axis][DoubleFace(level,axis,hx,hy,hz)]*scale;
				}
				level.diagonal[DoubleCell(level,x,y,z)]=value;
			}
	}

	void ApplyDoubleWallOperator( const DoubleLevel& level,
		const std::vector<double>& pressure,std::vector<double>& output )
	{
		output.assign(level.nx*level.ny*level.nz,0.0);
		for( std::size_t z=0;z<level.nz;++z ) for( std::size_t y=0;y<level.ny;++y )
			for( std::size_t x=0;x<level.nx;++x ) {
				const std::size_t cell=DoubleCell(level,x,y,z);double value=0.0;
				const std::size_t coordinate[3]={x,y,z};
				const std::size_t extent[3]={level.nx,level.ny,level.nz};
				for( unsigned int axis=0;axis<3u;++axis ) {
					const double scale=1.0/(level.spacing[axis]*level.spacing[axis]);
					if( coordinate[axis]>0u ) {
						std::size_t px=x,py=y,pz=z;
						if( axis==0u ) --px;if( axis==1u ) --py;if( axis==2u ) --pz;
						value+=level.beta[axis][DoubleFace(level,axis,x,y,z)]*scale*
							(pressure[cell]-pressure[DoubleCell(level,px,py,pz)]);
					}
					if( coordinate[axis]+1u<extent[axis] ) {
						std::size_t px=x,py=y,pz=z,hx=x,hy=y,hz=z;
						if( axis==0u ) {++px;++hx;}if( axis==1u ) {++py;++hy;}
						if( axis==2u ) {++pz;++hz;}
						value+=level.beta[axis][DoubleFace(level,axis,hx,hy,hz)]*scale*
							(pressure[cell]-pressure[DoubleCell(level,px,py,pz)]);
					}
				}
				output[cell]=value;
			}
	}

	double DoubleTreeSum( const std::vector<double>& values )
	{
		std::size_t width=1u;while( width<values.size() ) width<<=1u;
		std::vector<double> scratch(width,0.0);
		std::copy(values.begin(),values.end(),scratch.begin());
		for( std::size_t offset=1u;offset<width;offset<<=1u )
			for( std::size_t index=2u*offset-1u;index<width;index+=2u*offset )
				scratch[index]+=scratch[index-offset];
		return scratch.back();
	}

	void RemoveDoubleMean( std::vector<double>& values )
	{
		const double mean=DoubleTreeSum(values)/static_cast<double>(values.size());
		for( double& value : values ) value-=mean;
	}

	void SmoothDoubleWall( DoubleLevel& level,unsigned int sweeps )
	{
		const double omega=static_cast<double>(2.0f/3.0f);
		for( unsigned int sweep=0;sweep<sweeps;++sweep ) {
			ApplyDoubleWallOperator(level,level.pressure,level.temporary);
			for( std::size_t cell=0;cell<level.pressure.size();++cell )
				level.residual[cell]=level.pressure[cell]+omega*
					(level.rhs[cell]-level.temporary[cell])/level.diagonal[cell];
			level.pressure.swap(level.residual);RemoveDoubleMean(level.pressure);
		}
	}

	std::size_t DoubleCoarseCoordinate( std::size_t fine,std::size_t fineExtent,
		std::size_t coarseExtent )
	{
		return coarseExtent==fineExtent?fine:std::min(coarseExtent-1u,fine/2u);
	}

	void RestrictDouble( const DoubleLevel& fine,DoubleLevel& coarse,
		const std::vector<double>& values,std::vector<double>& result )
	{
		result.assign(coarse.nx*coarse.ny*coarse.nz,0.0);
		std::vector<unsigned int> count(result.size(),0u);
		for( std::size_t z=0;z<fine.nz;++z ) for( std::size_t y=0;y<fine.ny;++y )
			for( std::size_t x=0;x<fine.nx;++x ) {
				const std::size_t cell=DoubleCell(coarse,DoubleCoarseCoordinate(x,fine.nx,
					coarse.nx),DoubleCoarseCoordinate(y,fine.ny,coarse.ny),
					DoubleCoarseCoordinate(z,fine.nz,coarse.nz));
				result[cell]+=values[DoubleCell(fine,x,y,z)];++count[cell];
			}
		for( std::size_t cell=0;cell<result.size();++cell )
			result[cell]/=static_cast<double>(count[cell]);
	}

	void DoubleInterpolation( std::size_t fine,std::size_t fineExtent,
		std::size_t coarseExtent,std::size_t& first,std::size_t& second,double& weight )
	{
		if( fineExtent==coarseExtent ) {first=second=fine;weight=0.0;return;}
		const double position=(static_cast<double>(fine)+0.5)*
			static_cast<double>(coarseExtent)/static_cast<double>(fineExtent)-0.5;
		if( position<=0.0 ) {first=second=0u;weight=0.0;return;}
		if( position>=static_cast<double>(coarseExtent-1u) ) {
			first=second=coarseExtent-1u;weight=0.0;return;
		}
		first=static_cast<std::size_t>(std::floor(position));second=first+1u;
		weight=position-static_cast<double>(first);
	}

	void ProlongateDouble( const DoubleLevel& coarse,DoubleLevel& fine )
	{
		for( std::size_t z=0;z<fine.nz;++z ) for( std::size_t y=0;y<fine.ny;++y )
			for( std::size_t x=0;x<fine.nx;++x ) {
				std::size_t x0=0,x1=0,y0=0,y1=0,z0=0,z1=0;
				double wx=0.0,wy=0.0,wz=0.0;
				DoubleInterpolation(x,fine.nx,coarse.nx,x0,x1,wx);
				DoubleInterpolation(y,fine.ny,coarse.ny,y0,y1,wy);
				DoubleInterpolation(z,fine.nz,coarse.nz,z0,z1,wz);
				double value=0.0;
				for( unsigned int iz=0;iz<2u;++iz ) for( unsigned int iy=0;iy<2u;++iy )
					for( unsigned int ix=0;ix<2u;++ix ) value+=(ix?wx:1.0-wx)*
						(iy?wy:1.0-wy)*(iz?wz:1.0-wz)*coarse.pressure[DoubleCell(
							coarse,ix?x1:x0,iy?y1:y0,iz?z1:z0)];
				fine.pressure[DoubleCell(fine,x,y,z)]+=value;
			}
	}

	void DoubleVCycle( std::vector<DoubleLevel>& levels,std::size_t levelIndex )
	{
		DoubleLevel& level=levels[levelIndex];
		if( levelIndex+1u==levels.size() ) {SmoothDoubleWall(level,32u);return;}
		SmoothDoubleWall(level,3u);ApplyDoubleWallOperator(level,level.pressure,level.temporary);
		for( std::size_t cell=0;cell<level.rhs.size();++cell )
			level.residual[cell]=level.rhs[cell]-level.temporary[cell];
		DoubleLevel& coarse=levels[levelIndex+1u];
		RestrictDouble(level,coarse,level.residual,coarse.rhs);RemoveDoubleMean(coarse.rhs);
		std::fill(coarse.pressure.begin(),coarse.pressure.end(),0.0);
		DoubleVCycle(levels,levelIndex+1u);ProlongateDouble(coarse,level);
		SmoothDoubleWall(level,3u);
	}

	double IndependentFixed12WallResidual(
		const RISE::FireProductionProjectionRequest& request )
	{
		DoubleLevel fine;fine.nx=request.shape.nx;fine.ny=request.shape.ny;
		fine.nz=request.shape.nz;fine.spacing[0]=request.shape.cellWidthM;
		fine.spacing[1]=request.shape.cellWidthM;fine.spacing[2]=request.shape.cellWidthM;
		fine.density.assign(request.gasDensityKGPerM3.begin(),request.gasDensityKGPerM3.end());
		BuildDoubleWallCoefficients(fine);const std::size_t cells=fine.nx*fine.ny*fine.nz;
		fine.rhs.assign(cells,0.0);fine.pressure.assign(cells,0.0);
		fine.temporary.assign(cells,0.0);fine.residual.assign(cells,0.0);
		for( std::size_t z=0;z<fine.nz;++z ) for( std::size_t y=0;y<fine.ny;++y )
			for( std::size_t x=0;x<fine.nx;++x ) {
				double divergence=0.0;
				for( unsigned int axis=0;axis<3u;++axis ) {
					std::size_t hx=x,hy=y,hz=z;if( axis==0u ) ++hx;
					if( axis==1u ) ++hy;if( axis==2u ) ++hz;
					const std::size_t low=DoubleFace(fine,axis,x,y,z);
					const std::size_t high=DoubleFace(fine,axis,hx,hy,hz);
					const double lowVelocity=fine.beta[axis][low]==0.0?0.0:
						static_cast<double>(request.provisionalMomentumKGPerM2S[axis][low])*
						fine.beta[axis][low];
					const double highVelocity=fine.beta[axis][high]==0.0?0.0:
						static_cast<double>(request.provisionalMomentumKGPerM2S[axis][high])*
						fine.beta[axis][high];
					divergence+=(highVelocity-lowVelocity)/fine.spacing[axis];
				}
				const std::size_t cell=DoubleCell(fine,x,y,z);
				fine.rhs[cell]=-(divergence-request.divergenceTargetPerS[cell])/
					static_cast<double>(request.timeStepS);
			}
		RemoveDoubleMean(fine.rhs);std::vector<DoubleLevel> levels;levels.push_back(fine);
		while( levels.back().nx>4u||levels.back().ny>4u||levels.back().nz>4u ) {
			const DoubleLevel& parent=levels.back();DoubleLevel coarse;
			coarse.nx=parent.nx>4u?(parent.nx+1u)/2u:parent.nx;
			coarse.ny=parent.ny>4u?(parent.ny+1u)/2u:parent.ny;
			coarse.nz=parent.nz>4u?(parent.nz+1u)/2u:parent.nz;
			coarse.spacing[0]=parent.spacing[0]*parent.nx/coarse.nx;
			coarse.spacing[1]=parent.spacing[1]*parent.ny/coarse.ny;
			coarse.spacing[2]=parent.spacing[2]*parent.nz/coarse.nz;
			RestrictDouble(parent,coarse,parent.density,coarse.density);
			BuildDoubleWallCoefficients(coarse);const std::size_t count=coarse.nx*coarse.ny*coarse.nz;
			coarse.rhs.assign(count,0.0);coarse.pressure.assign(count,0.0);
			coarse.temporary.assign(count,0.0);coarse.residual.assign(count,0.0);
			levels.push_back(coarse);
		}
		for( unsigned int cycle=0;cycle<12u;++cycle ) {
			DoubleVCycle(levels,0u);RemoveDoubleMean(levels[0].pressure);
		}
		double maximum=0.0;
		for( std::size_t z=0;z<fine.nz;++z ) for( std::size_t y=0;y<fine.ny;++y )
			for( std::size_t x=0;x<fine.nx;++x ) {
				double divergence=0.0;
				for( unsigned int axis=0;axis<3u;++axis ) {
					std::size_t hx=x,hy=y,hz=z;if( axis==0u ) ++hx;
					if( axis==1u ) ++hy;if( axis==2u ) ++hz;
					auto corrected=[&](std::size_t fx,std::size_t fy,std::size_t fz){
						const std::size_t face=DoubleFace(fine,axis,fx,fy,fz);
						if( fine.beta[axis][face]==0.0 ) return 0.0;
						std::size_t lx=fx,ly=fy,lz=fz;
						if( axis==0u ) --lx;if( axis==1u ) --ly;if( axis==2u ) --lz;
						const double gradient=(levels[0].pressure[DoubleCell(fine,fx,fy,fz)]-
							levels[0].pressure[DoubleCell(fine,lx,ly,lz)])/fine.spacing[axis];
						return (static_cast<double>(request.provisionalMomentumKGPerM2S[axis][face])-
							static_cast<double>(request.timeStepS)*gradient)*fine.beta[axis][face];};
					const double low=corrected(x,y,z);const double high=corrected(hx,hy,hz);
					divergence+=(high-low)/fine.spacing[axis];
				}
				maximum=std::max(maximum,std::fabs(divergence-
					request.divergenceTargetPerS[DoubleCell(fine,x,y,z)]));
			}
		return maximum;
	}

	// Phase 3 (Appendix A §4.3, §4.4.2): the in-place multiphase escalation, the
	// open-boundary guard of a mass-injecting bed, and the V2 bed faces.  V1's
	// 19/12/16 schedule is checked unchanged alongside.
	std::size_t Phase3Hash( std::size_t value )
	{
		value^=value>>17u;value*=0xed5ad4bbu;value^=value>>11u;value*=0xac4c1b51u;
		value^=value>>15u;return value;
	}

	// A hard multiphase projection: a 1000:1 mist/gas density contrast in a
	// layered checker pattern and a pseudo-random provisional momentum.
	RISE::FireProductionProjectionRequest Phase3HardRequest( std::size_t n,
		RISE::FireProductionProjectionBoundary kind )
	{
		auto request=EmptyRequest(n,n,n);
		SetBoundary(request,kind);
		for( std::size_t z=0;z<n;++z ) for( std::size_t y=0;y<n;++y )
			for( std::size_t x=0;x<n;++x )
				request.gasDensityKGPerM3[Cell(request.shape,x,y,z)]=
					((x/2u+y/2u+z/2u)%2u)?1000.0f:1.0f;
		for( unsigned int axis=0;axis<3u;++axis ) {
			std::vector<float>& momentum=request.provisionalMomentumKGPerM2S[axis];
			for( std::size_t face=0;face<momentum.size();++face )
				momentum[face]=static_cast<float>(static_cast<int>(
					Phase3Hash(face*3u+axis)%2001u)-1000)*1.0e-3f;
		}
		if( kind==RISE::FireProductionProjectionPeriodic ) {
			// Periodic seams carry equal momenta.
			const auto& shape=request.shape;
			for( std::size_t a=0;a<n;++a ) for( std::size_t b=0;b<n;++b ) {
				request.provisionalMomentumKGPerM2S[0][Face(shape,0u,n,a,b)]=
					request.provisionalMomentumKGPerM2S[0][Face(shape,0u,0u,a,b)];
				request.provisionalMomentumKGPerM2S[1][Face(shape,1u,a,n,b)]=
					request.provisionalMomentumKGPerM2S[1][Face(shape,1u,a,0u,b)];
				request.provisionalMomentumKGPerM2S[2][Face(shape,2u,a,b,n)]=
					request.provisionalMomentumKGPerM2S[2][Face(shape,2u,a,b,0u)];
			}
		}
		return request;
	}

	void Phase3ProjectionChecks()
	{
		using namespace RISE;
		std::string error;
		// V1 schedule unchanged (multiphaseEscalation false): closed 12, open
		// standalone 16, resident physical the caller's 19.
		{
			auto closed=Phase3HardRequest(8u,FireProductionProjectionWall);
			auto open=Phase3HardRequest(8u,FireProductionProjectionPressureOpen);
			FireProductionProjectionResult closedResult,openResult,residentResult;
			const bool closedOK=ProjectFireProductionCPU(closed,closedResult,&error);
			const bool openOK=ProjectFireProductionCPU(open,openResult,&error);
			open.residentPhysicalOpenVCycleCount=19u;
			const bool residentOK=ProjectFireProductionResidentPhysicalCPU(open,residentResult,&error);
			Check(closedOK&&openOK&&residentOK&&closedResult.executedVCycleCount==12u&&
				openResult.executedVCycleCount==16u&&residentResult.executedVCycleCount==19u,
				"Phase 3: the dry V1 projection schedule stays 12/16/19 V-cycles");
		}
		// §4.3 in place 19 -> 38 -> 64: a multiphase solve that misses the band after
		// 19 cycles continues on the same pressure field.  It must equal, bit for
		// bit, one uninterrupted fixed-count solve of the cycle count it reports
		// (the independent reference: the V1 resident schedule at that count).
		{
			auto hard=Phase3HardRequest(40u,FireProductionProjectionPressureOpen);
			hard.boundary[4]=FireProductionProjectionWall;
			hard.multiphaseEscalation=true;
			hard.cpuResidentSchedule=true;
			FireProductionProjectionResult escalated;
			const bool escalatedOK=ProjectFireProductionCPU(hard,escalated,&error);
			if( !escalatedOK ) std::cerr<<"Phase 3 escalation detail: "<<error<<'\n';
			auto fixed=hard;fixed.multiphaseEscalation=false;fixed.cpuResidentSchedule=false;
			fixed.residentPhysicalOpenVCycleCount=escalated.executedVCycleCount;
			FireProductionProjectionResult reference;
			const bool referenceOK=escalated.executedVCycleCount>=1u&&
				escalated.executedVCycleCount<=64u&&
				ProjectFireProductionResidentPhysicalCPU(fixed,reference,&error);
			Check(escalatedOK&&escalated.executedVCycleCount>19u&&
				(escalated.executedVCycleCount==38u||escalated.executedVCycleCount==64u),
				"Phase 3: a hard multiphase projection escalates in place past 19 V-cycles");
			Check(referenceOK&&reference.pressurePa==escalated.pressurePa&&
				reference.momentumKGPerM2S==escalated.momentumKGPerM2S&&
				reference.executedJacobiSweepCount==escalated.executedJacobiSweepCount,
				"Phase 3: in-place escalation equals one uninterrupted solve of the same cycle count");
			// The band includes the S_max and tolerance floors.
			float maximumVelocity=0.0f;
			for( unsigned int axis=0;axis<3u;++axis ) {
				for( const float value:escalated.velocityMPerS[axis] )
					maximumVelocity=std::max(maximumVelocity,std::fabs(value));
				for( std::size_t face=0;face<hard.provisionalMomentumKGPerM2S[axis].size();++face )
					maximumVelocity=std::max(maximumVelocity,std::fabs(
						hard.provisionalMomentumKGPerM2S[axis][face]/escalated.faceDensityKGPerM3[axis][face]));
			}
			Check(escalatedOK&&escalated.validationBandPerS==0.005f*maximumVelocity/
				(hard.shape.cellWidthM*40.0f),
				"Phase 3: the multiphase band is 0.005 U/L when S_max and the tolerance are zero");
			// projectionTolerancePerS raises the band floor: a loose tolerance passes
			// after the first 19-cycle batch.
			auto loose=hard;loose.projectionTolerancePerS=1.0e6f;
			FireProductionProjectionResult looseResult;
			Check(ProjectFireProductionCPU(loose,looseResult,&error)&&
				looseResult.executedVCycleCount==19u&&looseResult.validationPassed&&
				looseResult.validationBandPerS==1.0e6f,
				"Phase 3: projectionTolerancePerS floors the band and stops after 19 V-cycles");
		}
		// §4.3 closed and periodic domains also start at 19 V-cycles (V1: 12).
		{
			auto closed=Phase3HardRequest(8u,FireProductionProjectionWall);
			closed.multiphaseEscalation=true;closed.projectionTolerancePerS=1.0e6f;
			auto periodic=Phase3HardRequest(8u,FireProductionProjectionPeriodic);
			periodic.multiphaseEscalation=true;periodic.projectionTolerancePerS=1.0e6f;
			FireProductionProjectionResult closedResult,periodicResult;
			Check(ProjectFireProductionCPU(closed,closedResult,&error)&&
				ProjectFireProductionCPU(periodic,periodicResult,&error)&&
				closedResult.executedVCycleCount==19u&&periodicResult.executedVCycleCount==19u,
				"Phase 3: multiphase closed and periodic projections start at 19 V-cycles");
		}
		// §4.3 fail-closed guard and §4.4.2 V2 bed faces.
		{
			auto bed=EmptyRequest(8u,6u,4u);
			SetBoundary(bed,FireProductionProjectionWall);
			bed.multiphaseEscalation=true;
			bed.bottomFuelMask.assign(48u,0u);
			bed.bottomFuelMassFluxKGPerM2S.assign(48u,0.0f);
			bed.bottomWaterMassFluxKGPerM2S.assign(48u,0.0f);
			bed.bottomInjectionDensityKGPerM3.assign(48u,0.0f);
			const std::size_t face=2u*8u+3u;
			bed.bottomFuelMask[face]=1u;
			bed.bottomFuelMassFluxKGPerM2S[face]=0.03125f;
			bed.bottomWaterMassFluxKGPerM2S[face]=0.015625f;
			bed.bottomInjectionDensityKGPerM3[face]=0.375f;
			FireProductionProjectionResult refused;
			const bool closedAccepted=ProjectFireProductionCPU(bed,refused,&error);
			Check(!closedAccepted&&error.find("open boundary")!=std::string::npos,
				"Phase 3: a mass-injecting bed in a closed multiphase domain fails closed");
			auto quiet=bed;quiet.bottomFuelMassFluxKGPerM2S[face]=0.0f;
			quiet.bottomWaterMassFluxKGPerM2S[face]=0.0f;
			FireProductionProjectionResult quietResult;
			Check(ProjectFireProductionCPU(quiet,quietResult,&error),
				"Phase 3: a zero-mass-flux bed face is admitted in a closed multiphase domain");
			auto open=bed;
			for( unsigned int side=0;side<6u;++side ) if( side!=4u )
				open.boundary[side]=FireProductionProjectionPressureOpen;
			open.provisionalMomentumKGPerM2S[2][face]=-0.25f;
			FireProductionProjectionResult projected;
			const bool openOK=ProjectFireProductionCPU(open,projected,&error);
			if( !openOK ) std::cerr<<"Phase 3 bed detail: "<<error<<'\n';
			// Hand computation: rho_face = (rho_inj + rho_cell)/2 = (0.375 + 1)/2 = 0.6875,
			// m = j_f + m_w = 0.046875, u = 0.046875/0.6875 (all exact binary32 values
			// except the quotient, rounded once).
			Check(openOK&&projected.faceDensityKGPerM3[2][face]==0.6875f&&
				projected.momentumKGPerM2S[2][face]==0.046875f&&
				projected.velocityMPerS[2][face]==static_cast<float>(0.046875/0.6875)&&
				projected.pressureOpenInflow[4][face]==0u,
				"Phase 3: a V2 bed face imposes j_f + m_w at the per-face injection density");
			// V2 operands are refused outside a multiphase solve.
			auto v1=open;v1.multiphaseEscalation=false;
			FireProductionProjectionResult v1Result;
			Check(!ProjectFireProductionCPU(v1,v1Result,&error),
				"Phase 3: V2 bed operands are refused on a V1 projection");
		}
	}

	void Phase3bMetalProjectionChecks()
	{
		using namespace RISE;
		std::string error;
		FireManifoldDescriptor v1Desc,v2Desc;
		Check(FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalV1(),
			FireSimulationTransportRecord::OpenV1(),v1Desc,&error)&&
			FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalMethaneV2(),
				FireSimulationTransportRecord::OpenMethaneV2(),v2Desc,&error),
			"Phase 3b: build V1 and V2 manifold descriptors for Metal projection tests");

		// Descriptor-driven working-set certificate: V2 inlet uses 3 words/face vs V1's 2 words/face.
		{
			FireProductionProjectionShape shape;
			shape.nx=64u;shape.ny=64u;shape.nz=64u;shape.cellWidthM=0.05f;
			std::uint64_t v1NoInlet=0u,v2NoInlet=0u,v1Inlet=0u,v2Inlet=0u,badBytes=9u;
			Check(FireProductionProjectionWorkingSetBytes(shape,v1NoInlet,false)&&
				FireProductionProjectionWorkingSetBytesV2(shape,v2Desc,v2NoInlet,false)&&
				v1NoInlet==v2NoInlet,
				"Phase 3b: V2 projection working-set matches V1 when no bottom inlet is active");
			Check(FireProductionProjectionWorkingSetBytes(shape,v1Inlet,true)&&
				FireProductionProjectionWorkingSetBytesV2(shape,v2Desc,v2Inlet,true)&&
				v2Inlet>v1Inlet,
				"Phase 3b: V2 projection working-set accounts for 3-word bed inlet faces (> V1 2-word)");
			// 64*64 = 4096 faces: host delta = (3-2)*4096*4 (packed) + (3-1)*4096*4 (water+rho_inj)
			// = 49152 B; Metal upload + private buffers each grow from 32 KiB to 48 KiB (+32768 B).
			const std::uint64_t expectedDelta=4096u*3u*sizeof(float)+2u*16384u;
			Check(v2Inlet-v1Inlet==expectedDelta,
				"Phase 3b: V2 projection working-set delta equals exact 3-word inlet host + Metal buffers");
			auto tampered=v2Desc;tampered.wordsPerInletFace=2u;
			Check(!FireProductionProjectionWorkingSetBytesV2(shape,v1Desc,badBytes,true)&&badBytes==0u&&
				!FireProductionProjectionWorkingSetBytesV2(shape,tampered,badBytes,true)&&badBytes==0u,
				"Phase 3b: V2 projection working-set refuses V1 or tampered manifold descriptor");
		}

		// Rounding-analysis tolerance derivation for CPU vs Metal V2 projection parity:
		// Both CPU and ProjectionV2Source() execute identical IEEE-754 binary32 arithmetic with
		// FMA contraction disabled (#pragma clang fp contract(off)), identical face stencils,
		// identical Blelloch reduction tree depth (ceil(log2(N))), and identical damped-Jacobi
		// V-cycle hierarchy.  The only possible difference between CPU and Metal is 0..1 ULP
		// rounding in reciprocal/division paths amplified by at most the multigrid condition
		// factor across <= 64 V-cycles (<= ~1e-5 relative on O(1) pressure and velocity).
		// Tight bounds below catch any stencil, indexing, boundary, or bed-face bug immediately.
		auto maxAbsDiff=[](const std::vector<float>& a,const std::vector<float>& b){
			float m=0.0f;
			for( std::size_t i=0u;i<a.size();++i ) m=std::max(m,std::fabs(a[i]-b[i]));
			return m;
		};

#ifdef __APPLE__
		const std::string v1Sha=FireProductionProjectionMetalKernelSourceSHA256();
		const std::string v2Sha=FireProductionProjectionV2MetalKernelSourceSHA256();
		Check(v2Sha.size()==64u&&v2Sha!=v1Sha,
			"Phase 3b: V2 Metal projection kernel has a distinct 64-hex SHA256 (V1 untouched)");

		// 1. Open domain with multi-face V2 3-word bed inlet (distinct j_f, m_dot_w, rho_inj).
		{
			auto req=EmptyRequest(8u,6u,4u);
			SetBoundary(req,FireProductionProjectionPressureOpen);
			req.boundary[4]=FireProductionProjectionWall;
			req.multiphaseEscalation=true;
			req.cpuResidentSchedule=true;
			for( std::size_t c=0u;c<req.shape.CellCount();++c )
				req.gasDensityKGPerM3[c]=0.65f+0.05f*static_cast<float>(c%9u);
			req.bottomFuelMask.assign(48u,0u);
			req.bottomFuelMassFluxKGPerM2S.assign(48u,0.0f);
			req.bottomWaterMassFluxKGPerM2S.assign(48u,0.0f);
			req.bottomInjectionDensityKGPerM3.assign(48u,0.0f);
			// Face A: fuel + water at rho_inj=0.375; Face B: fuel only at rho_inj=0.55;
			// Face C: water only at rho_inj=0.80; all with opposed provisional momentum.
			const std::size_t fA=2u*8u+3u,fB=1u*8u+5u,fC=4u*8u+1u;
			req.bottomFuelMask[fA]=1u;req.bottomFuelMassFluxKGPerM2S[fA]=0.03125f;
			req.bottomWaterMassFluxKGPerM2S[fA]=0.015625f;req.bottomInjectionDensityKGPerM3[fA]=0.375f;
			req.bottomFuelMask[fB]=1u;req.bottomFuelMassFluxKGPerM2S[fB]=0.025f;
			req.bottomWaterMassFluxKGPerM2S[fB]=0.0f;req.bottomInjectionDensityKGPerM3[fB]=0.55f;
			req.bottomFuelMask[fC]=1u;req.bottomFuelMassFluxKGPerM2S[fC]=0.0f;
			req.bottomWaterMassFluxKGPerM2S[fC]=0.02f;req.bottomInjectionDensityKGPerM3[fC]=0.80f;
			req.provisionalMomentumKGPerM2S[2][fA]=-0.25f;
			req.provisionalMomentumKGPerM2S[2][fB]=-0.18f;
			req.provisionalMomentumKGPerM2S[2][fC]=-0.12f;

			FireProductionProjectionResult cpu,metal,metalRepeat;
			const bool cpuOK=ProjectFireProductionCPU(req,cpu,&error);
			const bool metalOK=ProjectFireProductionV2Metal(req,v2Desc,metal,&error);
			if( !metalOK ) std::cerr<<"Phase 3b Metal V2 bed detail: "<<error<<'\n';
			const bool repeatOK=ProjectFireProductionV2Metal(req,v2Desc,metalRepeat,&error);
			float maxP=cpuOK&&metalOK?maxAbsDiff(cpu.pressurePa,metal.pressurePa):1.0f;
			float maxU=0.0f;
			if( cpuOK&&metalOK ) for( unsigned int a=0u;a<3u;++a )
				maxU=std::max(maxU,maxAbsDiff(cpu.velocityMPerS[a],metal.velocityMPerS[a]));
			Check(cpuOK&&metalOK&&repeatOK&&
				metal.validationPassed&&cpu.validationPassed&&
				metal.executedVCycleCount==cpu.executedVCycleCount&&
				metal.executedJacobiSweepCount==cpu.executedJacobiSweepCount&&
				metal.faceDensityKGPerM3==cpu.faceDensityKGPerM3&&
				metal.momentumKGPerM2S[2][fA]==0.046875f&&
				metal.momentumKGPerM2S[2][fB]==0.025f&&
				metal.momentumKGPerM2S[2][fC]==0.02f&&
				metal.velocityMPerS[2][fA]==0.046875f/metal.faceDensityKGPerM3[2][fA]&&
				metal.velocityMPerS[2][fB]==0.025f/metal.faceDensityKGPerM3[2][fB]&&
				metal.velocityMPerS[2][fC]==0.02f/metal.faceDensityKGPerM3[2][fC]&&
				metal.pressureOpenInflow[4][fA]==0u&&
				metal.pressureOpenInflow[4][fB]==0u&&
				metal.pressureOpenInflow[4][fC]==0u&&
				maxP<=1.0e-5f&&maxU<=1.0e-5f&&
				metal.residentInterstageDeviceToHostTransferCount==0u&&
				metal.residentActualMetalAllocationBytes<=metal.residentCertifiedWorkingSetBytes&&
				SameProjectionEvidence(metal,metalRepeat),
				"Phase 3b: Metal V2 3-word bed inlet matches CPU V2, enforces per-face (j_f+m_w, rho_inj), and repeats byte-identically");

			// Descriptor and flag refusals.
			FireProductionProjectionResult refused;
			Check(!ProjectFireProductionV2Metal(req,v1Desc,refused,&error)&&refused.pressurePa.empty(),
				"Phase 3b: Metal V2 projection refuses V1 manifold descriptor");
			auto tampered=v2Desc;tampered.wordsPerInletFace=2u;
			Check(!ProjectFireProductionV2Metal(req,tampered,refused,&error)&&refused.pressurePa.empty(),
				"Phase 3b: Metal V2 projection refuses tampered manifold descriptor");
			auto noEsc=req;noEsc.multiphaseEscalation=false;
			Check(!ProjectFireProductionV2Metal(noEsc,v2Desc,refused,&error)&&refused.pressurePa.empty(),
				"Phase 3b: Metal V2 projection refuses multiphaseEscalation=false");

			// Fail-closed guard: closed domain + mass-injecting bed refused; zero-flux bed admitted.
			auto closedBed=req;SetBoundary(closedBed,FireProductionProjectionWall);
			Check(!ProjectFireProductionV2Metal(closedBed,v2Desc,refused,&error)&&
				error.find("open boundary")!=std::string::npos,
				"Phase 3b: Metal V2 refuses mass-injecting bed in closed domain");
			auto quietBed=closedBed;
			std::fill(quietBed.bottomFuelMassFluxKGPerM2S.begin(),quietBed.bottomFuelMassFluxKGPerM2S.end(),0.0f);
			std::fill(quietBed.bottomWaterMassFluxKGPerM2S.begin(),quietBed.bottomWaterMassFluxKGPerM2S.end(),0.0f);
			FireProductionProjectionResult quietCPU,quietMetal;
			Check(ProjectFireProductionCPU(quietBed,quietCPU,&error)&&
				ProjectFireProductionV2Metal(quietBed,v2Desc,quietMetal,&error)&&
				quietMetal.executedVCycleCount==quietCPU.executedVCycleCount&&
				maxAbsDiff(quietCPU.pressurePa,quietMetal.pressurePa)<=1.0e-5f,
				"Phase 3b: Metal V2 admits zero-flux bed in closed domain matching CPU");
		}

		// 2. Hard 40^3 multiphase escalation (19 -> 38 -> 64) + tolerance + S_max floor (d[4]).
		{
			auto hard=Phase3HardRequest(40u,FireProductionProjectionPressureOpen);
			hard.boundary[4]=FireProductionProjectionWall;
			hard.multiphaseEscalation=true;
			hard.cpuResidentSchedule=true;
			FireProductionProjectionResult cpu,metal;
			const bool cpuOK=ProjectFireProductionCPU(hard,cpu,&error);
			const bool metalOK=ProjectFireProductionV2Metal(hard,v2Desc,metal,&error);
			if( !metalOK ) std::cerr<<"Phase 3b Metal V2 escalation detail: "<<error<<'\n';
			float maxP=cpuOK&&metalOK?maxAbsDiff(cpu.pressurePa,metal.pressurePa):1.0f;
			float maxU=0.0f;
			if( cpuOK&&metalOK ) for( unsigned int a=0u;a<3u;++a )
				maxU=std::max(maxU,maxAbsDiff(cpu.velocityMPerS[a],metal.velocityMPerS[a]));
			Check(cpuOK&&metalOK&&
				metal.executedVCycleCount>19u&&
				metal.executedVCycleCount==cpu.executedVCycleCount&&
				metal.executedJacobiSweepCount==cpu.executedJacobiSweepCount&&
				metal.validationPassed==cpu.validationPassed&&
				std::fabs(metal.validationBandPerS-cpu.validationBandPerS)<=1.0e-6f*std::max(1.0f,cpu.validationBandPerS)&&
				maxP<=2.5e-4f&&maxU<=3.0e-5f&&
				metal.residentInterstageDeviceToHostTransferCount==0u&&
				metal.residentActualMetalAllocationBytes<=metal.residentCertifiedWorkingSetBytes,
				"Phase 3b: Metal V2 40^3 hard case escalates in-place 19->38->64 matching CPU with zero interstage D2H");

			auto loose=hard;loose.projectionTolerancePerS=1.0e6f;
			FireProductionProjectionResult looseMetal;
			Check(ProjectFireProductionV2Metal(loose,v2Desc,looseMetal,&error)&&
				looseMetal.executedVCycleCount==19u&&looseMetal.validationPassed&&
				looseMetal.validationBandPerS==1.0e6f,
				"Phase 3b: Metal V2 projectionTolerancePerS floors band and stops at 19 V-cycles");

			// Nonzero S_max floor (d[4]) check: set divergenceTargetPerS so 0.005 * S_max dominates.
			auto targetFloor=EmptyRequest(8u,8u,8u);
			SetBoundary(targetFloor,FireProductionProjectionPressureOpen);
			targetFloor.multiphaseEscalation=true;targetFloor.cpuResidentSchedule=true;
			for( std::size_t c=0u;c<targetFloor.shape.CellCount();++c )
				targetFloor.divergenceTargetPerS[c]=(c%2u==0u?12.0f:-12.0f);
			FireProductionProjectionResult tfCPU,tfMetal;
			Check(ProjectFireProductionCPU(targetFloor,tfCPU,&error)&&
				ProjectFireProductionV2Metal(targetFloor,v2Desc,tfMetal,&error)&&
				tfMetal.executedVCycleCount==tfCPU.executedVCycleCount&&
				tfMetal.validationBandPerS==tfCPU.validationBandPerS&&
				tfMetal.validationBandPerS>=0.005f*12.0f&&
				maxAbsDiff(tfCPU.pressurePa,tfMetal.pressurePa)<=2.0e-5f,
				"Phase 3b: Metal V2 computes d[4] S_max floor on device matching CPU band and fields");
		}

		// 3. Closed and periodic domains start at 19 V-cycles + fastAdaptiveVCycles parity.
		{
			auto closed=Phase3HardRequest(8u,FireProductionProjectionWall);
			closed.multiphaseEscalation=true;closed.cpuResidentSchedule=true;
			closed.projectionTolerancePerS=1.0e6f;
			auto periodic=Phase3HardRequest(8u,FireProductionProjectionPeriodic);
			periodic.multiphaseEscalation=true;periodic.cpuResidentSchedule=true;
			periodic.projectionTolerancePerS=1.0e6f;
			FireProductionProjectionResult cCPU,cMetal,pCPU,pMetal;
			Check(ProjectFireProductionCPU(closed,cCPU,&error)&&
				ProjectFireProductionV2Metal(closed,v2Desc,cMetal,&error)&&
				cMetal.executedVCycleCount==19u&&cMetal.executedVCycleCount==cCPU.executedVCycleCount&&
				maxAbsDiff(cCPU.pressurePa,cMetal.pressurePa)<=1.0e-5f&&
				ProjectFireProductionCPU(periodic,pCPU,&error)&&
				ProjectFireProductionV2Metal(periodic,v2Desc,pMetal,&error)&&
				pMetal.executedVCycleCount==19u&&pMetal.executedVCycleCount==pCPU.executedVCycleCount&&
				EveryPeriodicSeamExact(periodic.shape,pMetal)&&
				maxAbsDiff(pCPU.pressurePa,pMetal.pressurePa)<=1.0e-5f,
				"Phase 3b: Metal V2 closed and periodic domains start at 19 V-cycles with exact seams");

			// fastAdaptiveVCycles early stop (< 19) parity.
			auto adaptive=EmptyRequest(8u,8u,8u);
			SetBoundary(adaptive,FireProductionProjectionPressureOpen);
			adaptive.boundary[4]=FireProductionProjectionWall;
			adaptive.multiphaseEscalation=true;
			adaptive.cpuResidentSchedule=true;
			adaptive.fastAdaptiveVCycles=true;
			for( std::size_t c=0u;c<adaptive.shape.CellCount();++c )
				adaptive.gasDensityKGPerM3[c]=0.9f+0.02f*static_cast<float>(c%5u);
			for( std::size_t f=0u;f<adaptive.provisionalMomentumKGPerM2S[2].size();++f )
				adaptive.provisionalMomentumKGPerM2S[2][f]=0.05f;
			FireProductionProjectionResult aCPU,aMetal;
			Check(ProjectFireProductionCPU(adaptive,aCPU,&error)&&
				ProjectFireProductionV2Metal(adaptive,v2Desc,aMetal,&error)&&
				aCPU.executedVCycleCount<19u&&
				aMetal.executedVCycleCount==aCPU.executedVCycleCount&&
				aMetal.validationPassed&&aCPU.validationPassed&&
				maxAbsDiff(aCPU.pressurePa,aMetal.pressurePa)<=1.0e-5f,
				"Phase 3b: Metal V2 fastAdaptiveVCycles stops early at the exact same V-cycle count as CPU");
		}
#else
		{
			auto req=EmptyRequest(4u,4u,4u);
			req.multiphaseEscalation=true;
			FireProductionProjectionResult res;res.pressurePa.push_back(1.0f);
			Check(!ProjectFireProductionV2Metal(req,v2Desc,res,&error)&&
				res.pressurePa.empty()&&!error.empty()&&
				FireProductionProjectionV2MetalKernelSourceSHA256().empty(),
				"Phase 3b: non-Apple Metal V2 projection fails closed with no CPU fallback");
		}
#endif
	}
}

int main()
{
	Phase3ProjectionChecks();
	Phase3bMetalProjectionChecks();
	using namespace RISE;
	std::string error;
	{
		// r239: a prescribed burner is a constraint, not an initial momentum.
		// Asymmetric location distinguishes x-fast indexing from a transpose.
		auto inlet=EmptyRequest(8u,6u,4u);
		SetBoundary(inlet,FireProductionProjectionPressureOpen);
		inlet.boundary[4]=FireProductionProjectionWall;
		inlet.injectedGasDensityKGPerM3=0.5f;
		inlet.bottomFuelMask.assign(48u,0u);
		inlet.bottomFuelMassFluxKGPerM2S.assign(48u,0.0f);
		const std::size_t burner=2u*8u+3u;
		inlet.bottomFuelMask[burner]=1u;
		inlet.bottomFuelMassFluxKGPerM2S[burner]=0.0625f;
		inlet.provisionalMomentumKGPerM2S[2][burner]=-0.25f;
		inlet.residentPhysicalOpenVCycleCount=64u;
		std::uint64_t baseBytes=0u,burnerBytes=0u;
		Check(FireProductionProjectionWorkingSetBytes(inlet.shape,baseBytes)&&
			FireProductionProjectionWorkingSetBytes(inlet.shape,burnerBytes,true)&&
			burnerBytes-baseBytes==48u*(sizeof(unsigned char)+3u*sizeof(float))+2u*16384u,
			"r239 optional operands add exact host payload plus two rounded Metal buffers");
		FireProductionProjectionResult projected;
		Check(ProjectFireProductionResidentPhysicalCPU(inlet,projected,&error),
			"r239 mixed burner projection completes");
		if(projected.faceDensityKGPerM3[2].size()>burner){
			const float density=0.5f*inlet.gasDensityKGPerM3[burner]+0.25f;
			Check(projected.faceDensityKGPerM3[2][burner]==density&&
				projected.momentumKGPerM2S[2][burner]==0.0625f&&
				projected.velocityMPerS[2][burner]==0.0625f/density&&
				projected.pressureOpenInflow[4][burner]==0u,
				"r239 prescribed face uses arithmetic density and resists reversed provisional momentum");
			Check(projected.validationPassed,
				"r239 prescribed face participates in projection RHS and existing residual gate");
		}
#ifdef __APPLE__
		FireProductionProjectionResult metalBurner;
		const bool metalBurnerOK=ProjectFireProductionMetal(inlet,metalBurner,&error);
		if(!metalBurnerOK)std::cerr<<"r239 Metal burner detail: "<<error<<'\n';
		Check(metalBurnerOK&&metalBurner.validationPassed&&
			metalBurner.momentumKGPerM2S[2][burner]==0.0625f&&
			metalBurner.faceDensityKGPerM3[2][burner]==0.75f&&
			metalBurner.velocityMPerS[2][burner]==0.0625f/0.75f,
			"r239 device burner honors fixed momentum and existing residual gate");
#endif
		{
			using namespace FireSim;
			PeriodicMACShape shape;shape.nx=8u;shape.ny=6u;shape.nz=4u;
			shape.cellWidthM=inlet.shape.cellWidthM;
			OpenBoundaryConfig3D boundary;
			boundary.ambientDensityKGPerM3=1.0;boundary.injectedGasDensityKGPerM3=0.5;
			for(std::size_t component=0u;component<MethaneConservativeDimension;++component){
				boundary.ambientState[component]=0.0;boundary.injectedState[component]=0.0;
			}
			boundary.ambientState[1]=1.0;boundary.injectedState[1]=0.5;
			boundary.pressureTolerancePa=1e-10;
			boundary.bottomFuelMask.assign(inlet.bottomFuelMask.begin(),inlet.bottomFuelMask.end());
			boundary.bottomFuelMassFluxKGPerM2S.assign(inlet.bottomFuelMassFluxKGPerM2S.begin(),
				inlet.bottomFuelMassFluxKGPerM2S.end());
			OpenMACField3D momentum;
			for(unsigned int axis=0u;axis<3u;++axis)momentum.component[axis].assign(
				inlet.provisionalMomentumKGPerM2S[axis].begin(),inlet.provisionalMomentumKGPerM2S[axis].end());
			OpenMACProjection3DResult reference;
			const bool solved=ProjectPressureOpenMACVelocity3D(shape,
				std::vector<double>(shape.CellCount(),1.0),momentum,
				std::vector<double>(shape.CellCount(),0.0),boundary,inlet.timeStepS,
				1e-10,reference,&error);
			Check(solved,"r239 live fp64 oracle solves the same opposed-inlet input");
			if(solved&&projected.faceDensityKGPerM3[2].size()>burner){
				Check(projected.faceDensityKGPerM3[2][burner]==
					static_cast<float>(reference.faceDensityKGPerM3.component[2][burner])&&
					projected.velocityMPerS[2][burner]==
					static_cast<float>(reference.velocityMPerS.component[2][burner]),
					"r239 burner face bit-matches live fp64 oracle binary32 projection");
			}
		}
		auto oldOpen=inlet;oldOpen.bottomFuelMask.clear();oldOpen.bottomFuelMassFluxKGPerM2S.clear();
		oldOpen.injectedGasDensityKGPerM3=0.0f;
		oldOpen.boundary[4]=FireProductionProjectionPressureOpen;
		FireProductionProjectionResult oldResult;
		Check(ProjectFireProductionResidentPhysicalCPU(oldOpen,oldResult,&error)&&
			oldResult.momentumKGPerM2S[2][burner]!=0.0625f,
			"r239 old pressure-open mutant fails the prescribed-momentum identity");
		auto correction=inlet;
		correction.openHeadMode=FireProductionProjectionUseSealedOpenHead;
		for(unsigned int side=0u;side<6u;++side)correction.sealedPressureOpenDynamicPressurePa[side].assign(
			side<2u?24u:(side<4u?32u:48u),side==4u?0.0f:-1.0f);
		FireProductionProjectionResult restored;
		Check(ProjectFireProductionRestorationCPU(correction,restored,&error)&&
			restored.maximumPostProjectionResidualPerS==0.0f&&
			restored.momentumKGPerM2S[2][burner]==0.0625f&&
			restored.velocityMPerS[2][burner]==0.0625f/0.75f,
			"r239 zero correction ignores physical head and preserves imposed burner");
		inlet.bottomFuelMassFluxKGPerM2S[burner]=0.0f;
		Check(ProjectFireProductionResidentPhysicalCPU(inlet,projected,&error)&&
			projected.momentumKGPerM2S[2][burner]==0.0f&&
			projected.velocityMPerS[2][burner]==0.0f,
			"r239 zero-flux masked burner remains fixed");
#ifdef __APPLE__
		FireProductionProjectionResult metalZero;
		Check(ProjectFireProductionMetal(inlet,metalZero,&error)&&
			metalZero.momentumKGPerM2S[2][burner]==0.0f&&
			metalZero.velocityMPerS[2][burner]==0.0f,
			"r239 device zero-flux mask overrides reversed provisional momentum");
#endif
		inlet.bottomFuelMask[burner]=2u;
		Check(!ValidateFireProductionProjectionRequest(inlet,&error),
			"r239 refuses nonbinary burner mask");
		inlet.bottomFuelMask[burner]=0u;inlet.bottomFuelMassFluxKGPerM2S[burner]=0.0625f;
		Check(!ValidateFireProductionProjectionRequest(inlet,&error),
			"r239 refuses imposed flux outside mask");
		std::fill(inlet.bottomFuelMask.begin(),inlet.bottomFuelMask.end(),0u);
		std::fill(inlet.bottomFuelMassFluxKGPerM2S.begin(),inlet.bottomFuelMassFluxKGPerM2S.end(),0.0f);
		auto noMask=inlet;noMask.bottomFuelMask.clear();noMask.bottomFuelMassFluxKGPerM2S.clear();
		noMask.injectedGasDensityKGPerM3=0.0f;
		FireProductionProjectionResult emptyMaskResult,absentMaskResult;
		Check(ProjectFireProductionResidentPhysicalCPU(inlet,emptyMaskResult,&error)&&
			ProjectFireProductionResidentPhysicalCPU(noMask,absentMaskResult,&error)&&
			emptyMaskResult.pressurePa==absentMaskResult.pressurePa&&
			emptyMaskResult.velocityMPerS==absentMaskResult.velocityMPerS&&
			emptyMaskResult.momentumKGPerM2S==absentMaskResult.momentumKGPerM2S&&
			emptyMaskResult.faceDensityKGPerM3==absentMaskResult.faceDensityKGPerM3,
			"r239 empty classification has exact no-inlet collapse");
#ifdef __APPLE__
		FireProductionProjectionResult metalEmpty,metalAbsent;
		Check(ProjectFireProductionMetal(inlet,metalEmpty,&error)&&
			ProjectFireProductionMetal(noMask,metalAbsent,&error)&&
			metalEmpty.pressurePa==metalAbsent.pressurePa&&
			metalEmpty.velocityMPerS==metalAbsent.velocityMPerS&&
			metalEmpty.momentumKGPerM2S==metalAbsent.momentumKGPerM2S&&
			metalEmpty.faceDensityKGPerM3==metalAbsent.faceDensityKGPerM3&&
			metalEmpty.pressureOpenInflow==metalAbsent.pressureOpenInflow,
			"r239 device empty classification has exact no-inlet collapse");
#endif
	}
	{
		// Analytic zero-pressure solution, not a CPU/device agreement heuristic.
		// The authored target equals the divergence of fixed bottom velocities.
		// Opposed input momentum must be replaced BEFORE the RHS is assembled.
		auto inlet=EmptyRequest(7u,5u,4u);
		SetBoundary(inlet,FireProductionProjectionPressureOpen);
		inlet.boundary[4]=FireProductionProjectionWall;
		inlet.injectedGasDensityKGPerM3=0.5f;
		inlet.bottomFuelMask.assign(35u,0u);
		inlet.bottomFuelMassFluxKGPerM2S.assign(35u,0.0f);
		for(std::size_t cell=0u;cell<inlet.shape.CellCount();++cell)
			inlet.gasDensityKGPerM3[cell]=0.5f+static_cast<float>(cell%13u)*0.0625f;
		const std::array<std::size_t,4> imposed={{0u,11u,26u,34u}};
		for(std::size_t index=0u;index<imposed.size();++index){
			const std::size_t face=imposed[index];
			inlet.bottomFuelMask[face]=1u;
			const float flux=static_cast<float>(index)*0.015625f;
			inlet.bottomFuelMassFluxKGPerM2S[face]=flux;
			inlet.provisionalMomentumKGPerM2S[2][face]=-0.25f;
			const float density=0.5f*inlet.gasDensityKGPerM3[face]+0.25f;
			inlet.divergenceTargetPerS[face]=-(flux/density)/inlet.shape.cellWidthM;
		}
		auto analyticCheck=[&](const FireProductionProjectionResult& result){
			if(result.pressurePa.size()!=inlet.shape.CellCount()||!result.validationPassed||
				result.maximumPreProjectionResidualPerS!=0.0f||
				result.maximumPostProjectionResidualPerS!=0.0f)return false;
			for(const float pressure:result.pressurePa)if(pressure!=0.0f)return false;
			for(unsigned int axis=0u;axis<3u;++axis){
				const std::size_t count=FireProductionProjectionFaceCount(inlet.shape,axis);
				if(result.velocityMPerS[axis].size()!=count||
					result.momentumKGPerM2S[axis].size()!=count||
					result.faceDensityKGPerM3[axis].size()!=count)return false;
				for(std::size_t face=0u;face<count;++face){
					const bool masked=axis==2u&&face<35u&&inlet.bottomFuelMask[face]!=0u;
					const float flux=masked?inlet.bottomFuelMassFluxKGPerM2S[face]:0.0f;
					const float density=masked?0.5f*inlet.gasDensityKGPerM3[face]+0.25f:1.0f;
					if(result.momentumKGPerM2S[axis][face]!=flux||
						result.velocityMPerS[axis][face]!=flux/density||
						(masked&&result.faceDensityKGPerM3[axis][face]!=density))return false;
				}
			}
			return true;
		};
		FireProductionProjectionResult cpu;
		const bool cpuOK=ProjectFireProductionResidentPhysicalCPU(inlet,cpu,&error);
		if(!cpuOK||!analyticCheck(cpu))std::cerr<<"r239 analytic CPU: "<<error<<
			" pre="<<cpu.maximumPreProjectionResidualPerS<<" post="<<cpu.maximumPostProjectionResidualPerS<<'\n';
		Check(cpuOK&&analyticCheck(cpu),
			"r239 heterogeneous corner inlets have the analytic zero-pressure solution on CPU");
#ifdef __APPLE__
		FireProductionProjectionResult metal;
		const bool metalOK=ProjectFireProductionMetal(inlet,metal,&error);
		if(!metalOK||!analyticCheck(metal))std::cerr<<"r239 analytic Metal: "<<error<<
			" pre="<<metal.maximumPreProjectionResidualPerS<<" post="<<metal.maximumPostProjectionResidualPerS<<'\n';
		Check(metalOK&&analyticCheck(metal),
			"r239 heterogeneous corner inlets have the analytic zero-pressure solution on Metal");
#endif
	}
	{
		FireProductionRestorationPlateauValidation burning;
		Check(FireProductionRestorationPlateauWithinBand(
			0.0025328069638265172,0.00021371165348682553,
			9.9716544355032966e-6,burning)&&
			burning.requiredDrainFraction==0.0&&burning.mechanismPassed&&
			burning.maximumPostResidualPerS==0.00021371165348682553,
			"r160 restoration mechanism records drain without inheriting an EOS ceiling");
		FireProductionRestorationPlateauValidation nonamplifying;
		const double generation=0.085895776748657227,pre=0.01;
		Check(FireProductionRestorationPlateauWithinBand(generation,pre,pre,
			nonamplifying)&&nonamplifying.mechanismPassed&&
			nonamplifying.requiredDrainFraction==0.0&&
			nonamplifying.maximumPostResidualPerS==pre&&
			FireProductionRestorationPlateauWithinBand(generation,pre,
				std::nextafter(pre,std::numeric_limits<double>::infinity()),nonamplifying)&&
			!nonamplifying.mechanismPassed,
			"r160 restoration mechanism straddles the exact non-amplification boundary");
		FireProductionRestorationPlateauValidation zero;
		Check(FireProductionRestorationPlateauWithinBand(0.0,0.0,0.0,zero)&&
			zero.requiredDrainFraction==0.0&&zero.deliveredDrainFraction==1.0&&
			zero.mechanismPassed&&
			!FireProductionRestorationPlateauWithinBand(0.0,0.0,
				std::numeric_limits<double>::denorm_min(),zero),
			"r143 exact-rest mechanism is total and rejects a generated residual");
	}
	for( const FireProductionProjectionBoundary boundary : {
		FireProductionProjectionPeriodic,FireProductionProjectionWall,
		FireProductionProjectionPressureOpen} ) {
		FireProductionProjectionRequest rest=EmptyRequest(9u,7u,5u);
		SetBoundary(rest,boundary);
		FireProductionProjectionResult result;
		Check(ProjectFireProductionCPU(rest,result,&error)&&EveryZero(result)&&
			result.validationPassed&&result.maximumPreProjectionResidualPerS==0.0f&&
			result.maximumPostProjectionResidualPerS==0.0f,
			"P2 periodic, wall, and pressure-open rest states are byte exact");
		FireProductionProjectionResult metalResult,metalRepeat;
#ifdef __APPLE__
		const bool metalOK=ProjectFireProductionMetal(rest,metalResult,&error);
		const bool metalRepeatOK=ProjectFireProductionMetal(rest,metalRepeat,&error);
		if( !metalOK ) std::cerr << "Metal rest detail: " << error << '\n';
		Check(metalOK&&metalRepeatOK&&EveryZero(metalResult)&&metalResult.validationPassed&&
			metalResult.maximumPreProjectionResidualPerS==0.0f&&
			metalResult.maximumPostProjectionResidualPerS==0.0f&&
			metalResult.executedVCycleCount==
				(boundary==FireProductionProjectionPressureOpen?16u:12u)&&
			SameProjectionEvidence(metalResult,metalRepeat),
			"P2 Metal periodic, wall, and pressure-open rest states are byte exact");
#else
		metalResult.pressurePa.push_back(7.0f);
		Check(!ProjectFireProductionMetal(rest,metalResult,&error)&&
			metalResult.pressurePa.empty()&&!error.empty(),
			"P2 unsupported platform rejects Metal projection without CPU fallback");
#endif
	}

#ifndef __APPLE__
	FireProductionProjectionRequest unsupportedRequest=EmptyRequest(4u,4u,4u);
	FireProductionProjectionResult unsupportedResult;unsupportedResult.pressurePa.push_back(7.0f);
	error.clear();error.shrink_to_fit();denyTestAllocations=true;
	const bool unsupportedReturned=ProjectFireProductionMetal(
		unsupportedRequest,unsupportedResult,&error);
	denyTestAllocations=false;
	Check(!unsupportedReturned&&unsupportedResult.pressurePa.empty(),
		"P2 unsupported Metal seam contains persistent diagnostic allocation failure");
#endif

	FireProductionProjectionRequest sinusoid=EmptyRequest(16u,8u,4u);
	SetBoundary(sinusoid,FireProductionProjectionPeriodic);
	const float pi=static_cast<float>(std::acos(-1.0));
	std::vector<float> sinusoidPressure(sinusoid.shape.CellCount(),0.0f);
	for( std::size_t z=0;z<sinusoid.shape.nz;++z )
		for( std::size_t y=0;y<sinusoid.shape.ny;++y )
			for( std::size_t x=0;x<sinusoid.shape.nx;++x )
				sinusoidPressure[Cell(sinusoid.shape,x,y,z)]=std::sin(2.0f*pi*
					(static_cast<float>(x)+0.5f)/static_cast<float>(sinusoid.shape.nx));
	for( std::size_t z=0;z<sinusoid.shape.nz;++z )
		for( std::size_t y=0;y<sinusoid.shape.ny;++y )
			for( std::size_t x=0;x<=sinusoid.shape.nx;++x ) {
				const std::size_t low=x==0u||x==sinusoid.shape.nx?sinusoid.shape.nx-1u:x-1u;
				const std::size_t high=x==0u||x==sinusoid.shape.nx?0u:x;
				sinusoid.provisionalMomentumKGPerM2S[0][Face(sinusoid.shape,0u,x,y,z)]=
					sinusoid.timeStepS*(sinusoidPressure[Cell(sinusoid.shape,high,y,z)]-
					sinusoidPressure[Cell(sinusoid.shape,low,y,z)])/sinusoid.shape.cellWidthM;
			}
	FireProductionProjectionResult sinusoidResult;
	Check(ProjectFireProductionCPU(sinusoid,sinusoidResult,&error)&&
		sinusoidResult.validationPassed&&sinusoidResult.maximumPostProjectionResidualPerS<=5.0e-5f,
		"P2 constant-density sinusoidal pressure is recovered within the fixed schedule");
#ifdef __APPLE__
	FireProductionProjectionResult sinusoidMetal;
	Check(ProjectFireProductionMetal(sinusoid,sinusoidMetal,&error)&&
		sinusoidMetal.validationPassed==sinusoidResult.validationPassed&&
		sinusoidMetal.maximumPostProjectionResidualPerS<=5.0e-5f,
		"P2 Metal validation uses the same provisional-plus-corrected velocity scale as the comparator");
#endif

	FireProductionProjectionRequest densityBytes=EmptyRequest(4u,4u,4u);
	densityBytes.ambientDensityKGPerM3=0.04f;
	densityBytes.boundary={{FireProductionProjectionPeriodic,FireProductionProjectionPeriodic,
		FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
		FireProductionProjectionWall,FireProductionProjectionWall}};
	for( std::size_t z=0;z<densityBytes.shape.nz;++z )
		for( std::size_t y=0;y<densityBytes.shape.ny;++y )
			for( std::size_t x=0;x<densityBytes.shape.nx;++x )
				densityBytes.gasDensityKGPerM3[Cell(densityBytes.shape,x,y,z)]=
					x==0u?0.01f:(x==1u?0.02f:(x==2u?0.08f:0.16f));
	for( std::size_t z=0;z<densityBytes.shape.nz;++z )
		for( std::size_t y=0;y<densityBytes.shape.ny;++y )
			for( std::size_t x=0;x<=densityBytes.shape.nx;++x )
				densityBytes.provisionalMomentumKGPerM2S[0][Face(
					densityBytes.shape,0u,x,y,z)]=IndependentFaceDensity(
						densityBytes,0u,x,y,z)*0.1f;
	FireProductionProjectionResult densityBytesResult;
	const bool densityBytesOK=ProjectFireProductionCPU(densityBytes,densityBytesResult,&error);
	Check(densityBytesOK&&
		densityBytesResult.faceDensityKGPerM3[0][Face(densityBytes.shape,0u,1u,0u,0u)]==
			0.5f*0.01f+0.5f*0.02f&&
		densityBytesResult.faceDensityKGPerM3[0][Face(densityBytes.shape,0u,0u,0u,0u)]==
			0.5f*0.16f+0.5f*0.01f&&
		densityBytesResult.faceDensityKGPerM3[1][Face(densityBytes.shape,1u,0u,0u,0u)]==
			0.5f*0.01f+0.5f*densityBytes.ambientDensityKGPerM3&&
		densityBytesResult.faceDensityKGPerM3[2][Face(densityBytes.shape,2u,2u,0u,0u)]==0.08f&&
		densityBytesResult.velocityMPerS[0][Face(densityBytes.shape,0u,1u,0u,0u)]==
			((0.5f*0.01f+0.5f*0.02f)*0.1f)/(0.5f*0.01f+0.5f*0.02f),
		"P2 stores exact arithmetic-mean interior, periodic, open, and wall face densities");
	Check(densityBytesOK&&
		densityBytesResult.faceDensityKGPerM3[0][Face(densityBytes.shape,0u,0u,0u,0u)]==
			densityBytesResult.faceDensityKGPerM3[0][Face(densityBytes.shape,0u,4u,0u,0u)]&&
		densityBytesResult.momentumKGPerM2S[0][Face(densityBytes.shape,0u,0u,0u,0u)]==
			densityBytesResult.momentumKGPerM2S[0][Face(densityBytes.shape,0u,4u,0u,0u)]&&
		densityBytesResult.velocityMPerS[0][Face(densityBytes.shape,0u,0u,0u,0u)]==
			densityBytesResult.velocityMPerS[0][Face(densityBytes.shape,0u,4u,0u,0u)],
		"P2 publishes the positive periodic seam as an exact canonical byte duplicate");

	FireProductionProjectionRequest wallOverwrite=EmptyRequest(4u,4u,4u);
	SetBoundary(wallOverwrite,FireProductionProjectionWall);
	std::fill(wallOverwrite.gasDensityKGPerM3.begin(),wallOverwrite.gasDensityKGPerM3.end(),2.0f);
	for( unsigned int axis=0;axis<3u;++axis ) {
		const std::size_t ex=axis==0u?wallOverwrite.shape.nx+1u:wallOverwrite.shape.nx;
		const std::size_t ey=axis==1u?wallOverwrite.shape.ny+1u:wallOverwrite.shape.ny;
		const std::size_t ez=axis==2u?wallOverwrite.shape.nz+1u:wallOverwrite.shape.nz;
		const std::size_t extent=axis==0u?wallOverwrite.shape.nx:
			(axis==1u?wallOverwrite.shape.ny:wallOverwrite.shape.nz);
		for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
			for( std::size_t x=0;x<ex;++x ) {
			const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
			if( coordinate!=0u&&coordinate!=extent ) continue;
			wallOverwrite.provisionalMomentumKGPerM2S[axis][Face(
				wallOverwrite.shape,axis,x,y,z)]=7.0f+static_cast<float>(2u*axis)+
					static_cast<float>(coordinate!=0u);
		}
	}
	FireProductionProjectionResult wallOverwriteResult;
	const bool everyWallOverwritten=ProjectFireProductionCPU(
		wallOverwrite,wallOverwriteResult,&error)&&
		EveryWallFaceOverwritten(wallOverwrite,wallOverwriteResult);
	Check(everyWallOverwritten,
		"P2 wall output preserves adjacent density and overwrites nonzero normal momentum exactly");
#ifdef __APPLE__
	FireProductionProjectionResult wallOverwriteMetal;
	Check(ProjectFireProductionMetal(wallOverwrite,wallOverwriteMetal,&error)&&
		EveryWallFaceOverwritten(wallOverwrite,wallOverwriteMetal),
		"P2 Metal overwrites all six nonzero wall-normal faces exactly");
#endif

	FireProductionProjectionRequest discardedWallVelocity=wallOverwrite;
	std::fill(discardedWallVelocity.divergenceTargetPerS.begin(),
		discardedWallVelocity.divergenceTargetPerS.end(),0.4f);
	for( unsigned int axis=0;axis<3u;++axis )
		for( float& momentum : discardedWallVelocity.provisionalMomentumKGPerM2S[axis] )
			momentum=0.0f;
	for( unsigned int axis=0;axis<3u;++axis ) {
		const std::size_t ex=axis==0u?discardedWallVelocity.shape.nx+1u:
			discardedWallVelocity.shape.nx;
		const std::size_t ey=axis==1u?discardedWallVelocity.shape.ny+1u:
			discardedWallVelocity.shape.ny;
		const std::size_t ez=axis==2u?discardedWallVelocity.shape.nz+1u:
			discardedWallVelocity.shape.nz;
		const std::size_t extent=axis==0u?discardedWallVelocity.shape.nx:
			(axis==1u?discardedWallVelocity.shape.ny:discardedWallVelocity.shape.nz);
		for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
			for( std::size_t x=0;x<ex;++x ) {
				const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
				if( coordinate!=0u&&coordinate!=extent ) continue;
				discardedWallVelocity.provisionalMomentumKGPerM2S[axis][Face(
					discardedWallVelocity.shape,axis,x,y,z)]=1.0e20f;
			}
	}
	FireProductionProjectionResult discardedWallVelocityCPU;
	const bool discardedWallVelocityCPUOK=ProjectFireProductionCPU(
		discardedWallVelocity,discardedWallVelocityCPU,&error);
	Check(discardedWallVelocityCPUOK&&!discardedWallVelocityCPU.validationPassed&&
		discardedWallVelocityCPU.maximumPostProjectionResidualPerS==0.4f&&
		discardedWallVelocityCPU.removedFineRightHandSideMean==40.0f&&
		EveryWallFaceOverwritten(discardedWallVelocity,discardedWallVelocityCPU),
		"P2 validation scale excludes prescribed-away wall-normal velocity");
#ifdef __APPLE__
	FireProductionProjectionResult discardedWallVelocityMetal;
	Check(ProjectFireProductionMetal(discardedWallVelocity,discardedWallVelocityMetal,&error)&&
		!discardedWallVelocityMetal.validationPassed&&
		discardedWallVelocityMetal.maximumPostProjectionResidualPerS==
			discardedWallVelocityCPU.maximumPostProjectionResidualPerS&&
		discardedWallVelocityMetal.removedFineRightHandSideMean==
			discardedWallVelocityCPU.removedFineRightHandSideMean&&
		EveryWallFaceOverwritten(discardedWallVelocity,discardedWallVelocityMetal),
		"P2 Metal excludes discarded wall-normal velocity from monitored acceptance");
#endif

	FireProductionProjectionRequest manufactured=EmptyRequest(17u,9u,7u);
	SetBoundary(manufactured,FireProductionProjectionPeriodic);
	std::vector<float> knownPressure(manufactured.shape.CellCount(),0.0f);
	for( std::size_t z=0;z<manufactured.shape.nz;++z )
		for( std::size_t y=0;y<manufactured.shape.ny;++y )
			for( std::size_t x=0;x<manufactured.shape.nx;++x ) {
				const float phaseX=2.0f*pi*(static_cast<float>(x)+0.5f)/
					static_cast<float>(manufactured.shape.nx);
				const float phaseY=2.0f*pi*(static_cast<float>(y)+0.5f)/
					static_cast<float>(manufactured.shape.ny);
				knownPressure[Cell(manufactured.shape,x,y,z)]=0.7f*std::sin(phaseX)+
					0.2f*std::cos(phaseY);
				manufactured.gasDensityKGPerM3[Cell(manufactured.shape,x,y,z)]=
					1.0f+0.2f*std::sin(phaseX)*std::cos(phaseY);
			}
	for( unsigned int axis=0;axis<3u;++axis ) {
		const std::size_t ex=axis==0u?manufactured.shape.nx+1u:manufactured.shape.nx;
		const std::size_t ey=axis==1u?manufactured.shape.ny+1u:manufactured.shape.ny;
		const std::size_t ez=axis==2u?manufactured.shape.nz+1u:manufactured.shape.nz;
		for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
			for( std::size_t x=0;x<ex;++x ) {
				const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
				const std::size_t extent=axis==0u?manufactured.shape.nx:
					(axis==1u?manufactured.shape.ny:manufactured.shape.nz);
				std::size_t lx=x,ly=y,lz=z,hx=x,hy=y,hz=z;
				if( coordinate==0u||coordinate==extent ) {
					if( axis==0u ) {lx=manufactured.shape.nx-1u;hx=0u;}
					if( axis==1u ) {ly=manufactured.shape.ny-1u;hy=0u;}
					if( axis==2u ) {lz=manufactured.shape.nz-1u;hz=0u;}
				} else {
					if( axis==0u ) --lx;if( axis==1u ) --ly;if( axis==2u ) --lz;
				}
				const float gradient=(knownPressure[Cell(manufactured.shape,hx,hy,hz)]-
					knownPressure[Cell(manufactured.shape,lx,ly,lz)])/manufactured.shape.cellWidthM;
				float baseVelocity=axis==0u?0.12f:(axis==1u?-0.07f:0.03f);
				const std::size_t periodicCoordinate=coordinate==extent?0u:coordinate;
				if( axis==0u ) baseVelocity+=0.04f*std::sin(2.0f*pi*
					static_cast<float>(periodicCoordinate)/static_cast<float>(extent));
				if( axis==1u ) baseVelocity+=0.02f*std::cos(2.0f*pi*
					static_cast<float>(periodicCoordinate)/static_cast<float>(extent));
				const float density=IndependentFaceDensity(manufactured,axis,x,y,z);
				manufactured.provisionalMomentumKGPerM2S[axis][Face(
					manufactured.shape,axis,x,y,z)]=density*baseVelocity+
					manufactured.timeStepS*gradient;
			}
	}
	for( std::size_t z=0;z<manufactured.shape.nz;++z )
		for( std::size_t y=0;y<manufactured.shape.ny;++y )
			for( std::size_t x=0;x<manufactured.shape.nx;++x ) {
				const float ux0=0.12f+0.04f*std::sin(2.0f*pi*static_cast<float>(x)/
					static_cast<float>(manufactured.shape.nx));
				const float ux1=0.12f+0.04f*std::sin(2.0f*pi*static_cast<float>((x+1u)%manufactured.shape.nx)/
					static_cast<float>(manufactured.shape.nx));
				const float uy0=-0.07f+0.02f*std::cos(2.0f*pi*static_cast<float>(y)/
					static_cast<float>(manufactured.shape.ny));
				const float uy1=-0.07f+0.02f*std::cos(2.0f*pi*static_cast<float>((y+1u)%manufactured.shape.ny)/
					static_cast<float>(manufactured.shape.ny));
				manufactured.divergenceTargetPerS[Cell(manufactured.shape,x,y,z)]=
					(ux1-ux0+uy1-uy0)/manufactured.shape.cellWidthM;
			}
	FireProductionProjectionResult manufacturedResult,repeatedResult;
	const bool manufacturedOK=ProjectFireProductionCPU(manufactured,manufacturedResult,&error);
	const bool repeatedOK=ProjectFireProductionCPU(manufactured,repeatedResult,&error);
	float maximumPressureError=0.0f;
	if( manufacturedOK ) {
		float pressureMean=0.0f;
		for( const float value : manufacturedResult.pressurePa ) pressureMean+=value;
		pressureMean/=static_cast<float>(manufacturedResult.pressurePa.size());
		for( std::size_t cell=0;cell<knownPressure.size();++cell )
			maximumPressureError=std::max(maximumPressureError,std::fabs(
				(manufacturedResult.pressurePa[cell]-pressureMean)-knownPressure[cell]));
	}
	if( !manufacturedOK||!manufacturedResult.validationPassed )
		std::cerr << "Manufactured projection detail: " << error << " post=" <<
			manufacturedResult.maximumPostProjectionResidualPerS << " pressure_error=" <<
			maximumPressureError << '\n';
	const float independentlyMeasuredResidual=manufacturedOK?
		IndependentResidual(manufactured,manufacturedResult):0.0f;
	Check(manufacturedOK&&repeatedOK&&manufacturedResult.validationPassed&&
		maximumPressureError<=0.025f&&
		manufacturedResult.maximumPostProjectionResidualPerS==independentlyMeasuredResidual&&
		manufacturedResult.executedVCycleCount==12u&&
		manufacturedResult.executedJacobiSweepCount==600u&&
		manufacturedResult.pressurePa==repeatedResult.pressurePa&&
		manufacturedResult.velocityMPerS==repeatedResult.velocityMPerS&&
		EveryPeriodicSeamExact(manufactured.shape,manufacturedResult),
		"P2 odd-grid variable-density manufactured projection is accurate and byte deterministic");
	float maximumMetalPressureDifference=0.0f;
	float maximumMetalVelocityDifference=0.0f;
#ifdef __APPLE__
	FireProductionProjectionResult manufacturedMetal,manufacturedMetalRepeat;
	const bool manufacturedMetalOK=ProjectFireProductionMetal(
		manufactured,manufacturedMetal,&error);
	const bool manufacturedMetalRepeatOK=ProjectFireProductionMetal(
		manufactured,manufacturedMetalRepeat,&error);
	if( !manufacturedMetalOK||!manufacturedMetalRepeatOK )
		std::cerr << "Metal manufactured detail: " << error << '\n';
	const float metalResidual=manufacturedMetalOK?
		IndependentResidual(manufactured,manufacturedMetal):0.0f;
	if( manufacturedMetalOK ) for( std::size_t cell=0;cell<manufacturedResult.pressurePa.size();++cell )
		maximumMetalPressureDifference=std::max(maximumMetalPressureDifference,std::fabs(
			manufacturedMetal.pressurePa[cell]-manufacturedResult.pressurePa[cell]));
	if( manufacturedMetalOK ) for( unsigned int axis=0;axis<3u;++axis )
		for( std::size_t face=0;face<manufacturedResult.velocityMPerS[axis].size();++face )
			maximumMetalVelocityDifference=std::max(maximumMetalVelocityDifference,std::fabs(
				manufacturedMetal.velocityMPerS[axis][face]-
				manufacturedResult.velocityMPerS[axis][face]));
	if( manufacturedMetalOK&&(
		manufacturedMetal.faceDensityKGPerM3!=manufacturedResult.faceDensityKGPerM3||
		!MomentumVelocityIdentity(manufacturedMetal)||
		!WithinTwoULPs(manufacturedMetal.maximumPreProjectionResidualPerS,
			IndependentPreProjectionResidual(manufactured))) )
		std::cerr << "Metal evidence detail: density=" <<
			(manufacturedMetal.faceDensityKGPerM3==manufacturedResult.faceDensityKGPerM3) <<
			" momentum_velocity=" << MomentumVelocityIdentity(manufacturedMetal) <<
			" pre=" << manufacturedMetal.maximumPreProjectionResidualPerS <<
			" independent_pre=" << IndependentPreProjectionResidual(manufactured) << '\n';
	Check(manufacturedMetalOK&&manufacturedMetalRepeatOK&&
		manufacturedMetal.validationPassed&&
		manufacturedMetal.faceDensityKGPerM3==manufacturedResult.faceDensityKGPerM3&&
		MomentumVelocityIdentity(manufacturedMetal)&&
		WithinTwoULPs(manufacturedMetal.maximumPreProjectionResidualPerS,
			IndependentPreProjectionResidual(manufactured))&&
		manufacturedMetal.maximumPostProjectionResidualPerS==metalResidual&&
		manufacturedMetal.executedVCycleCount==12u&&
		manufacturedMetal.executedJacobiSweepCount==600u&&
		manufacturedMetal.residentUploadStagingCount==1u&&
		manufacturedMetal.residentInterstageDeviceToHostTransferCount==0u&&
		manufacturedMetal.residentTerminalStagingCount==1u&&
		manufacturedMetal.residentCommandCommitCount==3u&&
		manufacturedMetal.residentProjectionInvocationCount==1u&&
		manufacturedMetal.residentActualMetalAllocationBytes<=
			manufacturedMetal.residentCertifiedWorkingSetBytes&&
		maximumMetalPressureDifference<=2.5e-4f&&
		maximumMetalVelocityDifference<=3.0e-5f&&
		SameProjectionEvidence(manufacturedMetal,manufacturedMetalRepeat)&&
		EveryPeriodicSeamExact(manufactured.shape,manufacturedMetal)&&
		std::isfinite(manufacturedMetal.deviceElapsedMS)&&
		manufacturedMetal.deviceElapsedMS>0.0,
		"P2 Metal odd-grid variable-density projection matches the comparator and repeats byte exactly");
#endif
	FireSim::PeriodicMACShape oracleShape;oracleShape.nx=manufactured.shape.nx;
	oracleShape.ny=manufactured.shape.ny;oracleShape.nz=manufactured.shape.nz;
	oracleShape.cellWidthM=manufactured.shape.cellWidthM;
	std::vector<double> oracleDensity(manufactured.gasDensityKGPerM3.begin(),
		manufactured.gasDensityKGPerM3.end());
	std::vector<double> oracleTarget(manufactured.divergenceTargetPerS.begin(),
		manufactured.divergenceTargetPerS.end());
	FireSim::PeriodicMACField oracleMomentum;
	for( unsigned int axis=0;axis<3u;++axis ) {
		oracleMomentum.component[axis].assign(oracleShape.CellCount(),0.0);
		for( std::size_t z=0;z<manufactured.shape.nz;++z )
			for( std::size_t y=0;y<manufactured.shape.ny;++y )
				for( std::size_t x=0;x<manufactured.shape.nx;++x ) {
					const std::size_t fx=axis==0u?x+1u:x;
					const std::size_t fy=axis==1u?y+1u:y;
					const std::size_t fz=axis==2u?z+1u:z;
					oracleMomentum.component[axis][oracleShape.Index(x,y,z)]=
						manufactured.provisionalMomentumKGPerM2S[axis][Face(
							manufactured.shape,axis,fx,fy,fz)];
				}
	}
	FireSim::PeriodicMACProjection3DResult oracleResult;
	// U_ref=0.2 m/s is a predeclared upper bound on the fixture's independently
	// authored provisional velocity (the measured maximum is below 0.185 m/s).
	const double oracleReferenceVelocity=0.2;
	const double oracleTolerance=0.005*oracleReferenceVelocity/
		(static_cast<double>(manufactured.shape.cellWidthM)*manufactured.shape.nx);
	const bool oracleOK=FireSim::ProjectPeriodicMACVelocity3D(oracleShape,oracleDensity,oracleMomentum,
		oracleTarget,manufactured.timeStepS,oracleTolerance,oracleResult,&error);
	double oracleMaximumResidual=0.0;
	if( oracleOK ) for( std::size_t cell=0;cell<oracleShape.CellCount();++cell )
		oracleMaximumResidual=std::max(oracleMaximumResidual,std::fabs(
			FireSim::PeriodicMACDivergence3D(oracleShape,oracleResult.velocityMPerS,cell)-
			oracleTarget[cell]));
	Check(oracleOK&&oracleMaximumResidual>0.0&&oracleMaximumResidual<=oracleTolerance&&
		independentlyMeasuredResidual<=
		1.25f*static_cast<float>(oracleMaximumResidual)
#ifdef __APPLE__
		&&metalResidual<=1.25f*static_cast<float>(oracleMaximumResidual)
#endif
		,
		"P2 manufactured residual is no worse than 1.25 times the fp64 oracle error");

	FireProductionProjectionRequest fixedWork=EmptyRequest(17u,9u,7u);
	SetBoundary(fixedWork,FireProductionProjectionWall);
	std::vector<float> fixedPressure(fixedWork.shape.CellCount(),0.0f);
	for( std::size_t z=0;z<fixedWork.shape.nz;++z )
		for( std::size_t y=0;y<fixedWork.shape.ny;++y )
			for( std::size_t x=0;x<fixedWork.shape.nx;++x ) {
				const float px=pi*(static_cast<float>(x)+0.5f)/
					static_cast<float>(fixedWork.shape.nx);
				const float py=pi*(static_cast<float>(y)+0.5f)/
					static_cast<float>(fixedWork.shape.ny);
				const float pz=pi*(static_cast<float>(z)+0.5f)/
					static_cast<float>(fixedWork.shape.nz);
				fixedPressure[Cell(fixedWork.shape,x,y,z)]=0.7f*std::cos(px)+
					0.2f*std::cos(py)+0.1f*std::cos(pz);
				fixedWork.gasDensityKGPerM3[Cell(fixedWork.shape,x,y,z)]=
					1.0f+0.15f*std::sin(px)*std::cos(py);
			}
	for( unsigned int axis=0;axis<3u;++axis ) {
		const std::size_t ex=axis==0u?fixedWork.shape.nx+1u:fixedWork.shape.nx;
		const std::size_t ey=axis==1u?fixedWork.shape.ny+1u:fixedWork.shape.ny;
		const std::size_t ez=axis==2u?fixedWork.shape.nz+1u:fixedWork.shape.nz;
		for( std::size_t z=0;z<ez;++z ) for( std::size_t y=0;y<ey;++y )
			for( std::size_t x=0;x<ex;++x ) {
				const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
				const std::size_t extent=axis==0u?fixedWork.shape.nx:
					(axis==1u?fixedWork.shape.ny:fixedWork.shape.nz);
				if( coordinate==0u||coordinate==extent ) continue;
				std::size_t lx=x,ly=y,lz=z;
				if( axis==0u ) --lx;if( axis==1u ) --ly;if( axis==2u ) --lz;
				fixedWork.provisionalMomentumKGPerM2S[axis][Face(fixedWork.shape,
					axis,x,y,z)]=fixedWork.timeStepS*(fixedPressure[Cell(fixedWork.shape,x,y,z)]-
					fixedPressure[Cell(fixedWork.shape,lx,ly,lz)])/fixedWork.shape.cellWidthM;
			}
	}
	FireProductionProjectionResult fixedWorkResult;
	const bool fixedWorkOK=ProjectFireProductionCPU(fixedWork,fixedWorkResult,&error);
	const double fixedWorkOracleResidual=IndependentFixed12WallResidual(fixedWork);
	Check(fixedWorkOK&&fixedWorkResult.validationPassed&&fixedWorkOracleResidual>0.0&&
		fixedWorkResult.maximumPostProjectionResidualPerS<=
			1.25f*static_cast<float>(fixedWorkOracleResidual),
		"P2 fp32 fixed schedule stays within 1.25 times an independent fp64 fixed-work mirror");
#ifdef __APPLE__
	FireProductionProjectionResult fixedWorkMetal;
	const bool fixedWorkMetalOK=ProjectFireProductionMetal(fixedWork,fixedWorkMetal,&error);
	const float fixedWorkMetalIndependent=fixedWorkMetalOK?
		IndependentResidual(fixedWork,fixedWorkMetal):0.0f;
	if( !fixedWorkMetalOK||
		!WithinTwoULPs(fixedWorkMetal.maximumPostProjectionResidualPerS,
			fixedWorkMetalIndependent)||
		fixedWorkMetal.maximumPostProjectionResidualPerS>
			1.25f*static_cast<float>(fixedWorkOracleResidual) )
		std::cerr << "P2 Metal fixed schedule detail: ok=" << (fixedWorkMetalOK?1:0)
			<< " metal=" << fixedWorkMetal.maximumPostProjectionResidualPerS
			<< " indep=" << fixedWorkMetalIndependent
			<< " oracle=" << fixedWorkOracleResidual
			<< " error=" << error << '\n';
	Check(fixedWorkMetalOK&&
		WithinTwoULPs(fixedWorkMetal.maximumPostProjectionResidualPerS,
			fixedWorkMetalIndependent)&&
		fixedWorkMetal.maximumPostProjectionResidualPerS<=
			1.25f*static_cast<float>(fixedWorkOracleResidual),
		"P2 Metal fixed schedule stays within 1.25 times the independent fp64 wall mirror");
#endif

	FireProductionProjectionRequest expansion=EmptyRequest(11u,7u,5u);
	SetBoundary(expansion,FireProductionProjectionPressureOpen);
	const float expansionRate=0.4f;
	const float length=expansion.shape.cellWidthM*static_cast<float>(expansion.shape.nx);
	for( std::size_t z=0;z<expansion.shape.nz;++z ) for( std::size_t y=0;y<expansion.shape.ny;++y )
		for( std::size_t x=0;x<=expansion.shape.nx;++x )
			expansion.provisionalMomentumKGPerM2S[0][Face(expansion.shape,0u,x,y,z)]=
				expansionRate*(static_cast<float>(x)*expansion.shape.cellWidthM-0.5f*length);
	std::fill(expansion.divergenceTargetPerS.begin(),expansion.divergenceTargetPerS.end(),
		expansionRate);
	FireProductionProjectionResult expansionResult;
	const bool expansionOK=ProjectFireProductionCPU(expansion,expansionResult,&error);
	float expansionMaximumPressure=0.0f;
	for( const float value : expansionResult.pressurePa )
		expansionMaximumPressure=std::max(expansionMaximumPressure,std::fabs(value));
	if( !expansionOK||!expansionResult.validationPassed||
		expansionResult.maximumPostProjectionResidualPerS>1.0e-5f||
		expansionMaximumPressure>1.0e-6f )
		std::cerr << "Expansion projection detail: " << error << " pre=" <<
			expansionResult.maximumPreProjectionResidualPerS << " post=" <<
			expansionResult.maximumPostProjectionResidualPerS << " complementarity=" <<
			expansionResult.maximumOpenComplementarityDiscrepancyMPerS << " pressure=" <<
			expansionMaximumPressure << '\n';
	Check(expansionOK&&
		expansionResult.validationPassed&&expansionResult.maximumPostProjectionResidualPerS<=1.0e-5f&&
		expansionMaximumPressure<=1.0e-6f&&
		std::all_of(expansionResult.pressureOpenInflow.begin(),
			expansionResult.pressureOpenInflow.end(),[](const std::vector<unsigned char>& side){
				return std::all_of(side.begin(),side.end(),
					[](unsigned char value){return value==0u;});}),
		"P2 pressure-open expansion preserves the independent x-linear target field");
#ifdef __APPLE__
	FireProductionProjectionResult expansionMetal;
	const bool expansionMetalOK=ProjectFireProductionMetal(expansion,expansionMetal,&error);
	float expansionMetalPressure=0.0f;
	if( expansionMetalOK ) for( const float value : expansionMetal.pressurePa )
		expansionMetalPressure=std::max(expansionMetalPressure,std::fabs(value));
	Check(expansionMetalOK&&expansionMetal.validationPassed&&
		expansionMetal.maximumPreProjectionResidualPerS==
			IndependentPreProjectionResidual(expansion)&&
		expansionMetal.maximumPostProjectionResidualPerS<=1.0e-5f&&
		expansionMetal.maximumOpenComplementarityDiscrepancyMPerS==
			IndependentOpenComplementarity(expansion,expansionMetal)&&
		expansionMetalPressure<=1.0e-6f&&
		std::all_of(expansionMetal.pressureOpenInflow.begin(),
			expansionMetal.pressureOpenInflow.end(),[](const std::vector<unsigned char>& side){
				return std::all_of(side.begin(),side.end(),
					[](unsigned char value){return value==0u;});}),
		"P2 Metal preserves the independent pressure-open expansion field");
#endif

	for( const float normalVelocity : {0.3f,-0.3f} ) {
		FireProductionProjectionRequest totalHead=EmptyRequest(11u,7u,5u);
		totalHead.boundary={{FireProductionProjectionPressureOpen,
			FireProductionProjectionPressureOpen,FireProductionProjectionPeriodic,
			FireProductionProjectionPeriodic,FireProductionProjectionPeriodic,
			FireProductionProjectionPeriodic}};
		for( float& value : totalHead.provisionalMomentumKGPerM2S[0] ) value=normalVelocity;
		for( float& value : totalHead.provisionalMomentumKGPerM2S[1] ) value=0.4f;
		for( float& value : totalHead.provisionalMomentumKGPerM2S[2] ) value=-0.2f;
		float speed2=normalVelocity*normalVelocity;
		speed2+=0.4f*0.4f;speed2+=(-0.2f)*(-0.2f);
		const float inflowPressure=-0.5f*totalHead.ambientDensityKGPerM3*speed2;
		const float lowPressure=normalVelocity>0.0f?inflowPressure:0.0f;
		const float highPressure=normalVelocity<0.0f?inflowPressure:0.0f;
		const float gradient=(highPressure-lowPressure)/
			(totalHead.shape.cellWidthM*static_cast<float>(totalHead.shape.nx));
		FireProductionProjectionResult totalHeadResult;
		const bool totalHeadOK=ProjectFireProductionCPU(totalHead,totalHeadResult,&error);
		float totalHeadPressureError=0.0f,totalHeadVelocityError=0.0f;
		if( totalHeadOK ) {
			for( std::size_t z=0;z<totalHead.shape.nz;++z )
				for( std::size_t y=0;y<totalHead.shape.ny;++y )
					for( std::size_t x=0;x<totalHead.shape.nx;++x ) {
						const float expected=lowPressure+(static_cast<float>(x)+0.5f)*
							totalHead.shape.cellWidthM*gradient;
						totalHeadPressureError=std::max(totalHeadPressureError,std::fabs(
							totalHeadResult.pressurePa[Cell(totalHead.shape,x,y,z)]-expected));
					}
			const float expectedVelocity=normalVelocity-totalHead.timeStepS*gradient;
			for( const float value : totalHeadResult.velocityMPerS[0] )
				totalHeadVelocityError=std::max(totalHeadVelocityError,
					std::fabs(value-expectedVelocity));
		}
		const unsigned char lowInflow=normalVelocity>0.0f?1u:0u;
		const unsigned char highInflow=normalVelocity<0.0f?1u:0u;
		if( !totalHeadOK||!totalHeadResult.validationPassed||
			totalHeadPressureError>2.0e-4f||totalHeadVelocityError>3.0e-5f )
			std::cerr << "Total-head detail: u=" << normalVelocity << " error=" << error <<
				" residual=" << totalHeadResult.maximumPostProjectionResidualPerS <<
				" pressure=" << totalHeadPressureError << " velocity=" <<
				totalHeadVelocityError << '\n';
		Check(totalHeadOK&&totalHeadResult.validationPassed&&
			totalHeadResult.maximumPostProjectionResidualPerS<=2.5e-4f&&
			totalHeadPressureError<=2.0e-4f&&totalHeadVelocityError<=3.0e-5f&&
			std::all_of(totalHeadResult.pressureOpenInflow[0].begin(),
				totalHeadResult.pressureOpenInflow[0].end(),[&](unsigned char value){
					return value==lowInflow;})&&
			std::all_of(totalHeadResult.pressureOpenInflow[1].begin(),
				totalHeadResult.pressureOpenInflow[1].end(),[&](unsigned char value){
					return value==highInflow;}),
			"P2 total-head manufactured field binds factor-two faces, tangents, and reversed roles");
#ifdef __APPLE__
		FireProductionProjectionResult totalHeadMetal;
		const bool totalHeadMetalOK=ProjectFireProductionMetal(totalHead,totalHeadMetal,&error);
		float metalPressureError=0.0f,metalVelocityError=0.0f;
		if( totalHeadMetalOK ) {
			for( std::size_t z=0;z<totalHead.shape.nz;++z )
				for( std::size_t y=0;y<totalHead.shape.ny;++y )
					for( std::size_t x=0;x<totalHead.shape.nx;++x ) {
						const float expected=lowPressure+(static_cast<float>(x)+0.5f)*
							totalHead.shape.cellWidthM*gradient;
						metalPressureError=std::max(metalPressureError,std::fabs(
							totalHeadMetal.pressurePa[Cell(totalHead.shape,x,y,z)]-expected));
					}
			const float expectedVelocity=normalVelocity-totalHead.timeStepS*gradient;
			for( const float value : totalHeadMetal.velocityMPerS[0] )
				metalVelocityError=std::max(metalVelocityError,
					std::fabs(value-expectedVelocity));
		}
		Check(totalHeadMetalOK&&totalHeadMetal.validationPassed&&
			totalHeadMetal.maximumPreProjectionResidualPerS==
				IndependentPreProjectionResidual(totalHead)&&
			totalHeadMetal.maximumPostProjectionResidualPerS<=2.5e-4f&&
			totalHeadMetal.maximumOpenComplementarityDiscrepancyMPerS==
				IndependentOpenComplementarity(totalHead,totalHeadMetal)&&
			metalPressureError<=2.0e-4f&&metalVelocityError<=3.0e-5f&&
			std::all_of(totalHeadMetal.pressureOpenInflow[0].begin(),
				totalHeadMetal.pressureOpenInflow[0].end(),[&](unsigned char value){
					return value==lowInflow;})&&
			std::all_of(totalHeadMetal.pressureOpenInflow[1].begin(),
				totalHeadMetal.pressureOpenInflow[1].end(),[&](unsigned char value){
					return value==highInflow;}),
			"P2 Metal total-head field binds factor-two faces, tangents, and reversed roles");
#endif
	}

	FireProductionProjectionRequest roles=EmptyRequest(8u,6u,4u);
	SetBoundary(roles,FireProductionProjectionPressureOpen);
	for( std::size_t z=0;z<roles.shape.nz;++z ) for( std::size_t y=0;y<roles.shape.ny;++y ) {
		roles.provisionalMomentumKGPerM2S[0][Face(roles.shape,0u,0u,y,z)]=0.2f;
		roles.provisionalMomentumKGPerM2S[0][Face(roles.shape,0u,roles.shape.nx,y,z)]=0.2f;
	}
	FireProductionProjectionResult rolesResult;
	Check(ProjectFireProductionCPU(roles,rolesResult,&error)&&
		std::all_of(rolesResult.pressureOpenInflow[0].begin(),
			rolesResult.pressureOpenInflow[0].end(),[](unsigned char value){return value==1u;})&&
		std::all_of(rolesResult.pressureOpenInflow[1].begin(),
			rolesResult.pressureOpenInflow[1].end(),[](unsigned char value){return value==0u;}),
		"P2 frozen pressure-open total-head roles distinguish inflow and outflow signs");
	Check(rolesResult.maximumOpenComplementarityDiscrepancyMPerS>0.09f&&
		rolesResult.maximumOpenComplementarityDiscrepancyMPerS==
			IndependentOpenComplementarity(roles,rolesResult),
		"P2 role reversal publishes independently recomputed nonzero complementarity");
	FireProductionProjectionRequest sealedRoles=roles;
	sealedRoles.openClassificationMode=
		FireProductionProjectionUseSealedOpenClassification;
	for(unsigned int side=0u;side<6u;++side){
		const std::size_t count=side<2u?sealedRoles.shape.ny*sealedRoles.shape.nz:
			(side<4u?sealedRoles.shape.nx*sealedRoles.shape.nz:
			 sealedRoles.shape.nx*sealedRoles.shape.ny);
		sealedRoles.sealedPressureOpenInflow[side].assign(count,0u);
	}
	std::fill(sealedRoles.sealedPressureOpenInflow[1].begin(),
		sealedRoles.sealedPressureOpenInflow[1].end(),1u);
	FireProductionProjectionResult sealedRolesResult;
	Check(ProjectFireProductionCPU(sealedRoles,sealedRolesResult,&error)&&
		sealedRolesResult.pressureOpenInflow==sealedRoles.sealedPressureOpenInflow&&
		sealedRolesResult.pressurePa!=rolesResult.pressurePa&&
		sealedRolesResult.velocityMPerS!=rolesResult.velocityMPerS,
		"P2 sealed pressure-open class controls the Bernoulli head and solve instead of being echoed");
	FireProductionProjectionRequest endpointRoles=sealedRoles;
	endpointRoles.openHeadMode=FireProductionProjectionUseSealedOpenHead;
	endpointRoles.outputClassificationMode=
		FireProductionProjectionDeriveEndpointOpenClassification;
	endpointRoles.endpointVelocityToleranceMPerS=1024.0f;
	for(unsigned int side=0u;side<6u;++side)
		endpointRoles.sealedPressureOpenDynamicPressurePa[side].assign(
			endpointRoles.sealedPressureOpenInflow[side].size(),-0.125f);
	FireProductionProjectionResult endpointRolesResult;
	const bool endpointRolesOK=ProjectFireProductionCPU(
		endpointRoles,endpointRolesResult,&error);
	FireProductionProjectionRequest zeroHeadEndpointRoles=endpointRoles;
	for(auto& side:zeroHeadEndpointRoles.sealedPressureOpenDynamicPressurePa)
		std::fill(side.begin(),side.end(),0.0f);
	FireProductionProjectionResult zeroHeadEndpointRolesResult;
	const bool zeroHeadEndpointRolesOK=ProjectFireProductionCPU(
		zeroHeadEndpointRoles,zeroHeadEndpointRolesResult,&error);
	FireProductionProjectionRequest oppositeEndpointRoles=endpointRoles;
	for(unsigned int side=0u;side<6u;++side)if(
		oppositeEndpointRoles.boundary[side]==FireProductionProjectionPressureOpen)
		for(unsigned char& value:oppositeEndpointRoles.sealedPressureOpenInflow[side])
			value=value?0u:1u;
	FireProductionProjectionResult oppositeEndpointRolesResult;
	const bool oppositeEndpointRolesOK=ProjectFireProductionCPU(
		oppositeEndpointRoles,oppositeEndpointRolesResult,&error);
	Check(endpointRolesOK&&zeroHeadEndpointRolesOK&&oppositeEndpointRolesOK&&
		endpointRolesResult.pressurePa!=zeroHeadEndpointRolesResult.pressurePa&&
		endpointRolesResult.velocityMPerS!=zeroHeadEndpointRolesResult.velocityMPerS&&
		endpointRolesResult.pressureOpenInflow==endpointRoles.sealedPressureOpenInflow&&
		oppositeEndpointRolesResult.pressureOpenInflow==
			oppositeEndpointRoles.sealedPressureOpenInflow&&
		endpointRolesResult.faceDensityKGPerM3==oppositeEndpointRolesResult.faceDensityKGPerM3&&
		endpointRolesResult.velocityMPerS==oppositeEndpointRolesResult.velocityMPerS&&
		endpointRolesResult.momentumKGPerM2S==oppositeEndpointRolesResult.momentumKGPerM2S&&
		endpointRolesResult.pressurePa==oppositeEndpointRolesResult.pressurePa,
		"P2 R2 consumes caller-sealed integrated head independently of its deadband endpoint seed");
	FireProductionProjectionRequest classifiedEndpointRoles=endpointRoles;
	classifiedEndpointRoles.endpointVelocityToleranceMPerS=0.0f;
	FireProductionProjectionResult classifiedEndpointRolesResult;
	const bool classifiedEndpointRolesOK=ProjectFireProductionCPU(
		classifiedEndpointRoles,classifiedEndpointRolesResult,&error);
	bool endpointClassMatches=classifiedEndpointRolesOK;
	bool endpointChangedSeed=false;
	for(unsigned int side=0u;side<6u&&endpointClassMatches;++side){
		if(classifiedEndpointRoles.boundary[side]!=FireProductionProjectionPressureOpen)continue;
		const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
		const std::size_t firstCount=axis==0u?classifiedEndpointRoles.shape.ny:
			classifiedEndpointRoles.shape.nx;
		const std::size_t secondCount=axis==2u?classifiedEndpointRoles.shape.ny:
			classifiedEndpointRoles.shape.nz;
		for(std::size_t second=0u;second<secondCount;++second)
			for(std::size_t first=0u;first<firstCount;++first){
				std::size_t x=0u,y=0u,z=0u;
				if(axis==0u){x=positive?classifiedEndpointRoles.shape.nx:0u;y=first;z=second;}
				if(axis==1u){x=first;y=positive?classifiedEndpointRoles.shape.ny:0u;z=second;}
				if(axis==2u){x=first;y=second;z=positive?classifiedEndpointRoles.shape.nz:0u;}
				const std::size_t face=Face(classifiedEndpointRoles.shape,axis,x,y,z);
				const std::size_t index=second*firstCount+first;
				const float outward=(positive?1.0f:-1.0f)*
					classifiedEndpointRolesResult.velocityMPerS[axis][face];
				const unsigned char seed=classifiedEndpointRoles.sealedPressureOpenInflow[side][index];
				const unsigned char expected=outward<0.0f?1u:(outward>0.0f?0u:seed);
				endpointClassMatches=endpointClassMatches&&
					classifiedEndpointRolesResult.pressureOpenInflow[side][index]==expected;
				endpointChangedSeed=endpointChangedSeed||expected!=seed;
			}
	}
	Check(endpointClassMatches&&endpointChangedSeed,
		"P2 R2 endpoint classifier follows corrected outward velocity outside its deadband");
	FireProductionProjectionRequest derivedClassSealedHead=endpointRoles;
	derivedClassSealedHead.openClassificationMode=
		FireProductionProjectionDeriveOpenClassification;
	derivedClassSealedHead.outputClassificationMode=
		FireProductionProjectionPreserveOpenClassification;
	for(auto& side:derivedClassSealedHead.sealedPressureOpenInflow)side.clear();
	FireProductionProjectionResult derivedClassSealedHeadResult;
	Check(ProjectFireProductionCPU(derivedClassSealedHead,derivedClassSealedHeadResult,&error)&&
		derivedClassSealedHeadResult.pressureOpenInflow==rolesResult.pressureOpenInflow,
		"P2 derives the stage class independently while consuming a sealed integrated head");
	FireProductionProjectionRequest staleDerived=roles;
	staleDerived.sealedPressureOpenInflow[0].assign(
		staleDerived.shape.ny*staleDerived.shape.nz,0u);
	FireProductionProjectionResult staleDerivedResult;
	Check(!ProjectFireProductionCPU(staleDerived,staleDerivedResult,&error)&&
		staleDerivedResult.pressurePa.empty(),
		"P2 derived classification refuses a stale sealed active set before work");
#ifdef __APPLE__
	FireProductionProjectionResult rolesMetal;
	Check(ProjectFireProductionMetal(roles,rolesMetal,&error)&&
		rolesMetal.maximumOpenComplementarityDiscrepancyMPerS>0.09f&&
		rolesMetal.maximumOpenComplementarityDiscrepancyMPerS==
			IndependentOpenComplementarity(roles,rolesMetal),
		"P2 Metal publishes independently recomputed nonzero role-reversal complementarity");
	FireProductionProjectionResult sealedRolesMetal;
	Check(ProjectFireProductionMetal(sealedRoles,sealedRolesMetal,&error)&&
		sealedRolesMetal.pressureOpenInflow==sealedRoles.sealedPressureOpenInflow&&
		sealedRolesMetal.pressurePa!=rolesMetal.pressurePa&&
		sealedRolesMetal.velocityMPerS!=rolesMetal.velocityMPerS,
		"P2 Metal sealed pressure-open class controls the Bernoulli head and solve");
	FireProductionProjectionResult endpointRolesMetal,oppositeEndpointRolesMetal;
	Check(ProjectFireProductionMetal(endpointRoles,endpointRolesMetal,&error)&&
		ProjectFireProductionMetal(oppositeEndpointRoles,oppositeEndpointRolesMetal,&error)&&
		endpointRolesMetal.pressureOpenInflow==endpointRoles.sealedPressureOpenInflow&&
		oppositeEndpointRolesMetal.pressureOpenInflow==
			oppositeEndpointRoles.sealedPressureOpenInflow&&
		endpointRolesMetal.faceDensityKGPerM3==oppositeEndpointRolesMetal.faceDensityKGPerM3&&
		endpointRolesMetal.velocityMPerS==oppositeEndpointRolesMetal.velocityMPerS&&
		endpointRolesMetal.momentumKGPerM2S==oppositeEndpointRolesMetal.momentumKGPerM2S&&
		endpointRolesMetal.pressurePa==oppositeEndpointRolesMetal.pressurePa,
		"P2 Metal R2 keeps integrated head independent of endpoint-class deadband seed");
	FireProductionProjectionResult classifiedEndpointRolesMetal,derivedClassSealedHeadMetal;
	Check(ProjectFireProductionMetal(classifiedEndpointRoles,classifiedEndpointRolesMetal,&error)&&
		classifiedEndpointRolesMetal.pressureOpenInflow==
			classifiedEndpointRolesResult.pressureOpenInflow&&
		ProjectFireProductionMetal(derivedClassSealedHead,derivedClassSealedHeadMetal,&error)&&
		derivedClassSealedHeadMetal.pressureOpenInflow==rolesMetal.pressureOpenInflow,
		"P2 Metal independently derives endpoint and stage classes with a sealed head");
#endif

	FireProductionProjectionRequest incompatible=EmptyRequest(6u,5u,4u);
	SetBoundary(incompatible,FireProductionProjectionWall);
	std::fill(incompatible.divergenceTargetPerS.begin(),
		incompatible.divergenceTargetPerS.end(),0.4f);
	FireProductionProjectionResult incompatibleResult;
	Check(ProjectFireProductionCPU(incompatible,incompatibleResult,&error)&&
		!incompatibleResult.validationPassed&&
		incompatibleResult.maximumPostProjectionResidualPerS==0.4f&&
		!incompatibleResult.pressurePa.empty(),
		"P2 finite validation miss publishes diagnostics without retry or structural abort");
	bool justBelow=false,justAbove=true;
	const float exactBand=0.005f*2.0f/4.0f;
	Check(FireProductionProjectionResidualWithinBand(std::nextafter(exactBand,0.0f),
		2.0f,4.0f,justBelow)&&justBelow&&
		FireProductionProjectionResidualWithinBand(std::nextafter(exactBand,
			std::numeric_limits<float>::infinity()),2.0f,4.0f,justAbove)&&!justAbove,
		"P2 validation band straddles the exact 0.005 U/L boundary");
	bool restorationBelow=false,restorationAbove=true,restorationZero=false;
	const float exactRestorationBand=0.005f*0.125f;
	Check(FireProductionRestorationProjectionResidualWithinBand(
		std::nextafter(exactRestorationBand,0.0f),0.125f,restorationBelow)&&
		restorationBelow&&FireProductionRestorationProjectionResidualWithinBand(
		std::nextafter(exactRestorationBand,std::numeric_limits<float>::infinity()),
		0.125f,restorationAbove)&&!restorationAbove&&
		FireProductionRestorationProjectionResidualWithinBand(0.0f,0.0f,
			restorationZero)&&restorationZero,
		"restoration P2 owns its target-relative band and exact-zero target rule");
	for( const float speed : {47.0f,49.0f} ) {
		FireProductionProjectionRequest wiredBand=EmptyRequest(6u,5u,4u);
		SetBoundary(wiredBand,FireProductionProjectionPeriodic);
		std::fill(wiredBand.provisionalMomentumKGPerM2S[0].begin(),
			wiredBand.provisionalMomentumKGPerM2S[0].end(),speed);
		std::fill(wiredBand.divergenceTargetPerS.begin(),
			wiredBand.divergenceTargetPerS.end(),0.4f);
		FireProductionProjectionResult wiredBandResult;
		const bool wiredBandOK=ProjectFireProductionCPU(wiredBand,wiredBandResult,&error);
		const float wiredResidual=wiredBandOK?IndependentResidual(wiredBand,wiredBandResult):0.0f;
		float wiredMaximumVelocity=0.0f;
		if( wiredBandOK ) for( unsigned int axis=0;axis<3u;++axis )
			for( const float value : wiredBandResult.velocityMPerS[axis] )
				wiredMaximumVelocity=std::max(wiredMaximumVelocity,std::fabs(value));
		const float wiredLength=wiredBand.shape.cellWidthM*static_cast<float>(
			std::max(wiredBand.shape.nx,std::max(wiredBand.shape.ny,wiredBand.shape.nz)));
		const bool independentlyAccepted=wiredResidual<=
			0.005f*wiredMaximumVelocity/wiredLength;
		Check(wiredBandOK&&wiredResidual==0.4f&&wiredMaximumVelocity==speed&&
			wiredBandResult.maximumPostProjectionResidualPerS==wiredResidual&&
			wiredBandResult.validationPassed==independentlyAccepted&&
			independentlyAccepted==(speed==49.0f),
			"P2 production wiring straddles the independently computed nonzero 0.005 U/L band");
	}
	FireProductionProjectionRequest cancellation=EmptyRequest(4u,4u,4u);
	SetBoundary(cancellation,FireProductionProjectionPeriodic);
	cancellation.divergenceTargetPerS[0]=1.0e6f;
	cancellation.divergenceTargetPerS[1]=0.01f;
	cancellation.divergenceTargetPerS[2]=-1.0e6f;
	cancellation.divergenceTargetPerS[3]=0.01f;
	FireProductionProjectionResult cancellationResult;
	Check(ProjectFireProductionCPU(cancellation,cancellationResult,&error)&&
		cancellationResult.removedFineRightHandSideMean==0.0f,
		"P2 nullspace mean uses the cancellation-sensitive pinned Blelloch tree");
#ifdef __APPLE__
	FireProductionProjectionResult cancellationMetal;
	Check(ProjectFireProductionMetal(cancellation,cancellationMetal,&error)&&
		cancellationMetal.removedFineRightHandSideMean==
			cancellationResult.removedFineRightHandSideMean&&
		cancellationMetal.maximumPreProjectionResidualPerS==
			IndependentPreProjectionResidual(cancellation),
		"P2 Metal publishes the independently bound cancellation-sensitive diagnostics");
#endif
	FireProductionProjectionRequest toleranceOverflow=EmptyRequest(4u,4u,4u);
	SetBoundary(toleranceOverflow,FireProductionProjectionPeriodic);
	toleranceOverflow.shape.cellWidthM=1.0e-18f;toleranceOverflow.timeStepS=1.0f;
	for( unsigned int axis=0;axis<3u;++axis )
		std::fill(toleranceOverflow.provisionalMomentumKGPerM2S[axis].begin(),
			toleranceOverflow.provisionalMomentumKGPerM2S[axis].end(),1.0e30f);
	FireProductionProjectionResult toleranceOverflowResult;
	Check(!ProjectFireProductionCPU(toleranceOverflow,toleranceOverflowResult,&error)&&
		toleranceOverflowResult.pressurePa.empty()&&
		error.find("validation band overflowed")!=std::string::npos,
		"P2 finite inputs fail structurally when the derived validation band overflows");
#ifdef __APPLE__
	FireProductionProjectionResult toleranceOverflowMetal;
	Check(!ProjectFireProductionMetal(toleranceOverflow,toleranceOverflowMetal,&error)&&
		toleranceOverflowMetal.pressurePa.empty()&&
		error.find("validation band overflowed")!=std::string::npos,
		"P2 Metal fails structurally when finite inputs overflow the derived validation band");
#endif

	FireProductionProjectionRequest invalid=manufactured;
	invalid.gasDensityKGPerM3[0]=std::numeric_limits<float>::quiet_NaN();
	FireProductionProjectionResult invalidResult;invalidResult.pressurePa.push_back(9.0f);
	Check(!ProjectFireProductionCPU(invalid,invalidResult,&error)&&
		invalidResult.pressurePa.empty()&&!error.empty(),
		"P2 structural input failure returns no partial projection");
#ifdef __APPLE__
	FireProductionProjectionResult invalidMetal;invalidMetal.pressurePa.push_back(9.0f);
	Check(!ProjectFireProductionMetal(invalid,invalidMetal,&error)&&
		invalidMetal.pressurePa.empty()&&!error.empty(),
		"P2 Metal structural input failure returns no partial projection");
#endif
	FireProductionProjectionRequest allocationFailure=EmptyRequest(4u,4u,4u);
	FireProductionProjectionResult allocationFailureResult;
	allocationFailureResult.pressurePa.push_back(7.0f);error.clear();error.shrink_to_fit();
	denyTestAllocations=true;
	const bool allocationFailureReturned=ProjectFireProductionCPU(
		allocationFailure,allocationFailureResult,&error);
	denyTestAllocations=false;
	Check(!allocationFailureReturned&&allocationFailureResult.pressurePa.empty(),
		"P2 persistent allocator denial returns false with no partial result or escaped exception");
#ifdef __APPLE__
	FireProductionProjectionResult metalAllocationFailure;metalAllocationFailure.pressurePa.push_back(7.0f);
	error.clear();error.shrink_to_fit();denyTestAllocations=true;
	const bool metalAllocationReturned=ProjectFireProductionMetal(
		allocationFailure,metalAllocationFailure,&error);
	denyTestAllocations=false;
	Check(!metalAllocationReturned&&metalAllocationFailure.pressurePa.empty(),
		"P2 Metal persistent allocator denial returns false with no partial result or escaped exception");
	for( const char* injectedStage : {"buffer","upload_command","upload_encoder",
		"command_buffer","command","staging_buffer","staging_command","staging_encoder","output",
		"interstage_transfer","interstage_upload","second_projection","local_shared"} ) {
		setenv("RISE_FIRE_PROJECTION_TEST_FAILURE",injectedStage,1);
		FireProductionProjectionResult injectedResult;injectedResult.pressurePa.push_back(7.0f);
		error.clear();
		const bool injectedReturned=ProjectFireProductionMetal(
			FireTestEnvironment::WithEnvironment(allocationFailure),injectedResult,&error);
		unsetenv("RISE_FIRE_PROJECTION_TEST_FAILURE");
		const bool topology=std::string(injectedStage)=="interstage_transfer"||
			std::string(injectedStage)=="interstage_upload"||
			std::string(injectedStage)=="second_projection";
		const bool expectedDiagnostic=topology?
			error.find("resident topology changed")!=std::string::npos:
		(std::string(injectedStage)=="local_shared"?
			error.find("storage topology changed")!=std::string::npos:
		(std::string(injectedStage)=="buffer"?
			error.find("buffer allocation failed")!=std::string::npos:
			(std::string(injectedStage)=="upload_command"?
				error.find("upload command allocation failed")!=std::string::npos:
			(std::string(injectedStage)=="upload_encoder"?
				error.find("upload encoder allocation failed")!=std::string::npos:
			(std::string(injectedStage)=="command_buffer"?
				error.find("command allocation failed")!=std::string::npos:
				(std::string(injectedStage)=="command"?
					error.find("command failed")!=std::string::npos:
				(std::string(injectedStage)=="staging_buffer"?
					error.find("staging allocation failed")!=std::string::npos:
				(std::string(injectedStage)=="staging_command"||
					std::string(injectedStage)=="staging_encoder"?
					error.find("staging encoder allocation failed")!=std::string::npos:
					error.find("nonfinite output")!=std::string::npos))))))));
		Check(!injectedReturned&&injectedResult.pressurePa.empty()&&expectedDiagnostic,
			"P2 Metal buffer, committed-command, and output failures return no partial result");
	}
#endif
	FireProductionProjectionRequest seam=EmptyRequest(4u,4u,4u);
	SetBoundary(seam,FireProductionProjectionPeriodic);
	seam.provisionalMomentumKGPerM2S[0][Face(seam.shape,0u,4u,0u,0u)]=1.0f;
	Check(!ValidateFireProductionProjectionRequest(seam,&error)&&
		error.find("seam differs")!=std::string::npos,
		"P2 rejects a noncanonical periodic momentum seam");
	FireProductionProjectionRequest unpaired=EmptyRequest(4u,4u,4u);
	unpaired.boundary[0]=FireProductionProjectionPeriodic;
	Check(!ValidateFireProductionProjectionRequest(unpaired,&error)&&
		error.find("unpaired")!=std::string::npos,
		"P2 rejects an unpaired periodic boundary");
	FireProductionProjectionRequest oversized;
	oversized.shape.nx=1024u;oversized.shape.ny=1024u;oversized.shape.nz=1024u;
	oversized.shape.cellWidthM=0.1f;oversized.timeStepS=0.01f;
	oversized.ambientDensityKGPerM3=1.0f;
	Check(!ValidateFireProductionProjectionRequest(oversized,&error)&&
		error.find("2 GiB")!=std::string::npos,
		"P2 rejects the complete peak working set before allocating arrays");
	FireProductionProjectionShape nearUnder,nearOver;
	nearUnder.nx=124u;nearUnder.ny=206u;nearUnder.nz=419u;nearUnder.cellWidthM=0.1f;
	nearOver.nx=128u;nearOver.ny=207u;nearOver.nz=404u;nearOver.cellWidthM=0.1f;
	std::uint64_t nearUnderBytes=0u,nearOverBytes=0u;
	Check(FireProductionProjectionWorkingSetBytes(nearUnder,nearUnderBytes)&&
		FireProductionProjectionWorkingSetBytes(nearOver,nearOverBytes)&&
		nearUnderBytes==UINT64_C(2147471816)&&nearOverBytes==UINT64_C(2147503312)&&
		nearUnderBytes<=(UINT64_C(1)<<31u)&&nearOverBytes>(UINT64_C(1)<<31u),
		"P2 complete rounded Metal working-set accounting binds the independent cap boundary pair");
	FireProductionProjectionRequest underAdmission,overAdmission;
	underAdmission.shape=nearUnder;underAdmission.timeStepS=0.01f;
	underAdmission.ambientDensityKGPerM3=1.0f;
	overAdmission.shape=nearOver;overAdmission.timeStepS=0.01f;
	overAdmission.ambientDensityKGPerM3=1.0f;
	Check(!ValidateFireProductionProjectionRequest(overAdmission,&error)&&
		error.find("2 GiB")!=std::string::npos&&
		!ValidateFireProductionProjectionRequest(underAdmission,&error)&&
		error.find("2 GiB")==std::string::npos,
		"the public P2 admission path applies the rounded cap before payload access");
	FireProductionProjectionShape malformedWorkingSet=nearUnder;
	malformedWorkingSet.nx=std::numeric_limits<std::size_t>::max();
	std::uint64_t malformedBytes=9u;
	Check(!FireProductionProjectionWorkingSetBytes(malformedWorkingSet,malformedBytes)&&
		malformedBytes==0u,
		"P2 working-set query rejects SIZE_MAX dimensions without wrapped arithmetic");
	malformedWorkingSet.nx=1025u;malformedBytes=9u;
	Check(!FireProductionProjectionWorkingSetBytes(malformedWorkingSet,malformedBytes)&&
		malformedBytes==0u,
		"P2 working-set query is total only over the production 4..1024 shape domain");

	double projectionWallP95=0.0,projectionDeviceP95=0.0;
#ifdef __APPLE__
	FireProductionProjectionRequest tier10Shape=EmptyRequest(86u,86u,132u);
	SetBoundary(tier10Shape,FireProductionProjectionPressureOpen);
	FireProductionProjectionResult tier10ShapeResult;
	Check(ProjectFireProductionMetal(tier10Shape,tier10ShapeResult,&error)&&
		tier10ShapeResult.validationPassed,
		"P2 Metal executes the 976272-cell tier-10 shape before timing");
	std::vector<double> projectionWallMS;
	std::vector<double> projectionDeviceMS;
	for( unsigned int trial=0;trial<1u;++trial ) {
		const auto beginning=std::chrono::steady_clock::now();
		const bool projected=ProjectFireProductionMetal(tier10Shape,tier10ShapeResult,&error);
		const auto ending=std::chrono::steady_clock::now();
		Check(projected&&tier10ShapeResult.validationPassed&&
			tier10ShapeResult.residentUploadStagingCount==1u&&
			tier10ShapeResult.residentInterstageDeviceToHostTransferCount==0u&&
			tier10ShapeResult.residentTerminalStagingCount==1u&&
			tier10ShapeResult.residentCommandCommitCount==3u&&
			tier10ShapeResult.residentProjectionInvocationCount==1u&&
			tier10ShapeResult.residentActualMetalAllocationBytes<=
				tier10ShapeResult.residentCertifiedWorkingSetBytes,
			"P2 Metal tier-10 structural trial remains valid");
		projectionWallMS.push_back(std::chrono::duration<double,std::milli>(ending-beginning).count());
		projectionDeviceMS.push_back(tier10ShapeResult.deviceElapsedMS);
	}
	projectionWallP95=projectionWallMS.back();
	projectionDeviceP95=projectionDeviceMS.back();
	Check(std::isfinite(projectionWallP95)&&std::isfinite(projectionDeviceP95),
		"P2 Metal tier-10 device and completed-call timings are finite");
#endif

	// Vented-skirt clear enclosure projection gate (solid ceiling + side walls for z >= sideWallMinZ,
	// bottom rim z < sideWallMinZ pressure-open): CPU and Metal must agree and enforce zero normal
	// velocity across the entire ceiling and upper side walls while allowing intake/exhaust at the rim.
	{
		FireProductionProjectionRequest encReq=EmptyRequest(12u,12u,16u);
		SetBoundary(encReq,FireProductionProjectionPressureOpen);
		encReq.boundary[4]=FireProductionProjectionWall;
		encReq.boundary[5]=FireProductionProjectionWall;
		encReq.shape.sideWallMinZ=4u;
		for( std::size_t z=0;z<encReq.shape.nz;++z )
			for( std::size_t y=0;y<encReq.shape.ny;++y )
				for( std::size_t x=0;x<encReq.shape.nx;++x ) {
					const float dx=static_cast<float>(x)-5.5f;
					const float dy=static_cast<float>(y)-5.5f;
					const float r2=dx*dx+dy*dy;
					encReq.gasDensityKGPerM3[Cell(encReq.shape,x,y,z)]=
						r2<9.0f?0.45f:1.15f;
					if( z>0u && z<encReq.shape.nz )
						encReq.provisionalMomentumKGPerM2S[2][Face(encReq.shape,2u,x,y,z)]=
							r2<9.0f?1.2f:0.05f;
				}
		FireProductionProjectionResult encCPU;
		Check(ProjectFireProductionCPU(encReq,encCPU,&error)&&encCPU.validationPassed,
			"vented-skirt enclosure CPU projection converges and passes validation");
		float maxWallNormalCPU=0.0f,maxRimNormalCPU=0.0f;
		for( std::size_t y=0;y<encReq.shape.ny;++y )
			for( std::size_t x=0;x<encReq.shape.nx;++x )
				maxWallNormalCPU=std::max(maxWallNormalCPU,
					std::fabs(encCPU.velocityMPerS[2][Face(encReq.shape,2u,x,y,encReq.shape.nz)]));
		for( std::size_t z=0;z<encReq.shape.nz;++z ) {
			for( std::size_t y=0;y<encReq.shape.ny;++y ) {
				const float u0=std::fabs(encCPU.velocityMPerS[0][Face(encReq.shape,0u,0u,y,z)]);
				const float u1=std::fabs(encCPU.velocityMPerS[0][Face(encReq.shape,0u,encReq.shape.nx,y,z)]);
				if( z>=encReq.shape.sideWallMinZ ) maxWallNormalCPU=std::max({maxWallNormalCPU,u0,u1});
				else maxRimNormalCPU=std::max({maxRimNormalCPU,u0,u1});
			}
			for( std::size_t x=0;x<encReq.shape.nx;++x ) {
				const float v0=std::fabs(encCPU.velocityMPerS[1][Face(encReq.shape,1u,x,0u,z)]);
				const float v1=std::fabs(encCPU.velocityMPerS[1][Face(encReq.shape,1u,x,encReq.shape.ny,z)]);
				if( z>=encReq.shape.sideWallMinZ ) maxWallNormalCPU=std::max({maxWallNormalCPU,v0,v1});
				else maxRimNormalCPU=std::max({maxRimNormalCPU,v0,v1});
			}
		}
		Check(maxWallNormalCPU==0.0f && maxRimNormalCPU>1.0e-3f,
			"vented-skirt CPU projection seals ceiling and upper side walls (u.n == 0) while venting bottom rim");
#ifdef __APPLE__
		FireProductionProjectionResult encMetal;
		Check(ProjectFireProductionMetal(encReq,encMetal,&error)&&encMetal.validationPassed,
			"vented-skirt enclosure Metal projection converges and passes validation");
		float maxPDelta=0.0f,maxUDelta=0.0f,maxWallNormalMetal=0.0f;
		for( std::size_t i=0;i<encCPU.pressurePa.size();++i )
			maxPDelta=std::max(maxPDelta,std::fabs(encCPU.pressurePa[i]-encMetal.pressurePa[i]));
		for( unsigned int a=0;a<3u;++a )
			for( std::size_t i=0;i<encCPU.velocityMPerS[a].size();++i )
				maxUDelta=std::max(maxUDelta,std::fabs(encCPU.velocityMPerS[a][i]-encMetal.velocityMPerS[a][i]));
		for( std::size_t y=0;y<encReq.shape.ny;++y )
			for( std::size_t x=0;x<encReq.shape.nx;++x )
				maxWallNormalMetal=std::max(maxWallNormalMetal,
					std::fabs(encMetal.velocityMPerS[2][Face(encReq.shape,2u,x,y,encReq.shape.nz)]));
		for( std::size_t z=encReq.shape.sideWallMinZ;z<encReq.shape.nz;++z ) {
			for( std::size_t y=0;y<encReq.shape.ny;++y )
				maxWallNormalMetal=std::max({maxWallNormalMetal,
					std::fabs(encMetal.velocityMPerS[0][Face(encReq.shape,0u,0u,y,z)]),
					std::fabs(encMetal.velocityMPerS[0][Face(encReq.shape,0u,encReq.shape.nx,y,z)])});
			for( std::size_t x=0;x<encReq.shape.nx;++x )
				maxWallNormalMetal=std::max({maxWallNormalMetal,
					std::fabs(encMetal.velocityMPerS[1][Face(encReq.shape,1u,x,0u,z)]),
					std::fabs(encMetal.velocityMPerS[1][Face(encReq.shape,1u,x,encReq.shape.ny,z)])});
		}
		Check(maxWallNormalMetal==0.0f && maxPDelta<1.0e-3f && maxUDelta<1.0e-4f,
			"vented-skirt Metal projection matches CPU and seals ceiling and upper side walls (u.n == 0)");
#endif
	}

	if( failures==0 ) {
		std::cout << "FireProductionProjectionTest passed: post_residual=" <<
			manufacturedResult.maximumPostProjectionResidualPerS <<
			" oracle_residual=" << oracleMaximumResidual << " oracle_ratio=" <<
			manufacturedResult.maximumPostProjectionResidualPerS/oracleMaximumResidual <<
			" fixed12_fp64_residual=" << fixedWorkOracleResidual <<
			" pressure_error=" << maximumPressureError <<
			" metal_pressure_delta=" << maximumMetalPressureDifference <<
			" metal_velocity_delta=" << maximumMetalVelocityDifference <<
			" metal_device_p95_ms=" << projectionDeviceP95 <<
			" metal_wall_p95_ms=" << projectionWallP95 << '\n';
		return 0;
	}
	std::cerr << failures << " FireProductionProjectionTest failure(s)\n";
	return 1;
}
