//////////////////////////////////////////////////////////////////////
//
//  FireProductionForceMac.mm - Metal frozen-force comparison wrapper
//
//  Apple Metal compute implementation of the staggered MAC nonpressure
//  momentum force kernels (face/cell velocity, Vreman/WALE/hyper-Vreman
//  stress tensor, viscous & relative-buoyancy face rates, phase-source
//  momentum rate, outward-rounded viscous stability Lambda reduction,
//  and explicit viscous substepping + gravity advance). Compiled with
//  MTLMathModeSafe + precise functions + fp contract(off) for CPU parity
//  with FireProductionForce.cpp. Non-Apple builds link the unsupported stub.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#if !__has_feature(objc_arc)
#error "Fire production Metal resource lifetime requires ARC"
#endif

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "FireProductionForce.h"
#include "RISECBOR64.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <tuple>

namespace RISE
{
	namespace
	{
		// --- Transfer audit counters, packed-face parameters, and gravity helper ---

		enum ResidentForceHostAccessKind
		{
			ResidentForceScalarAccess,
			ResidentForceInterstageFullGridAccess,
			ResidentForceTerminalAccess
		};
		enum ResidentForceTransferPhase
		{
			ResidentForceUploadTransfer,
			ResidentForceInterstageTransfer,
			ResidentForceTerminalTransfer
		};

		thread_local std::uint64_t residentForceCommandCommitCount=0u;
		thread_local std::uint64_t residentForceInterstageFullGridReadCount=0u;
		thread_local ResidentForceTransferPhase residentForceTransferPhase=
			ResidentForceInterstageTransfer;

		struct ResidentForceTransferScope
		{
			ResidentForceTransferPhase previous;
			explicit ResidentForceTransferScope( ResidentForceTransferPhase phase ) :
				previous(residentForceTransferPhase) {residentForceTransferPhase=phase;}
			~ResidentForceTransferScope() {residentForceTransferPhase=previous;}
		};

		void CommitResidentForceCommand( id<MTLCommandBuffer> command )
		{
			[command commit];++residentForceCommandCommitCount;
		}

		void* ResidentForceBufferContents( id<MTLBuffer> buffer,
			ResidentForceHostAccessKind kind )
		{
			if( kind==ResidentForceInterstageFullGridAccess )
				++residentForceInterstageFullGridReadCount;
			return [buffer contents];
		}

		void CopyResidentForceBuffer( id<MTLBlitCommandEncoder> encoder,
			id<MTLBuffer> source,std::size_t sourceOffset,id<MTLBuffer> destination,
			std::size_t destinationOffset,std::size_t size )
		{
			[encoder copyFromBuffer:source sourceOffset:sourceOffset toBuffer:destination
				destinationOffset:destinationOffset size:size];
			const bool sourceVisible=[source storageMode]!=MTLStorageModePrivate;
			const bool destinationVisible=[destination storageMode]!=MTLStorageModePrivate;
			if( residentForceTransferPhase==ResidentForceInterstageTransfer&&
				sourceVisible!=destinationVisible )
				++residentForceInterstageFullGridReadCount;
		}
		struct ForceParameters
		{
			std::uint32_t nx,ny,nz,burnerFaces;
			float cellWidthM,timeStepS,ambientDensityKGPerM3,vremanCoefficient;
			float gravity[3],padding1;
			std::uint32_t boundary[6],faceOffset[3],totalFaces;
			std::uint32_t sideWallMinZ,padding2;
		};
		static_assert(sizeof(ForceParameters)==96u,
			"force Metal resource certificate binds the parameter bytes");

		bool Fail( std::string* error, const char* message ) noexcept
		{
			if( error ) try { *error=message; } catch( const std::bad_alloc& ) {}
			return false;
		}

		void PublishDirectGravityRates(
			const FireProductionFrozenForceRequest& request,
			FireProductionFrozenForceResult& result )
		{
			const FireProductionProjectionShape& shape=request.shape;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const std::size_t extent=axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
				const std::size_t xEnd=shape.nx+(axis==0u?1u:0u);
				const std::size_t yEnd=shape.ny+(axis==1u?1u:0u);
				const std::size_t zEnd=shape.nz+(axis==2u?1u:0u);
				const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
				result.gravityMomentumRateKGPerM2S2[axis].resize(faces);
				for( std::size_t z=0u;z<zEnd;++z ) for( std::size_t y=0u;y<yEnd;++y )
					for( std::size_t x=0u;x<xEnd;++x ) {
						const std::size_t normal=axis==0u?x:(axis==1u?y:z);
						const std::size_t face=axis==0u?(z*shape.ny+y)*(shape.nx+1u)+x:
							(axis==1u?(z*(shape.ny+1u)+y)*shape.nx+x:
								(z*shape.ny+y)*shape.nx+x);
						const bool wall=(normal==0u&&EffectiveFireBoundary(request.boundary,2u*axis,z,shape.sideWallMinZ)==
							FireProductionProjectionWall)||(normal==extent&&
							EffectiveFireBoundary(request.boundary,2u*axis+1u,z,shape.sideWallMinZ)==FireProductionProjectionWall);
						result.gravityMomentumRateKGPerM2S2[axis][face]=wall?0.0f:
							(request.faceDensityKGPerM3[axis][face]-
								request.ambientDensityKGPerM3)*request.gravityMPerS2[axis];
					}
			}
		}

		std::string MetalError( const char* prefix, NSError* error )
		{
			std::string result(prefix);
			if( error ) result += " ["+std::string([[error domain] UTF8String])+" "+
				std::to_string(static_cast<long>([error code]))+"] "+
				std::string([[error localizedDescription] UTF8String]);
			return result;
		}

		// --- Embedded Metal shading source (hashed verbatim by KernelSourceSHA256) ---
		// Packed MAC faces [x,y,z] use faceOffset[axis] + local index; cells use
		// (z*ny+y)*nx+x. Kernels enforce #pragma clang fp contract(off) for strict
		// parity with FireProductionForce.cpp and support opt-in compact/WALE/hyper-Vreman.
		const char* ForceSource()
		{
			return R"METAL(
#include <metal_stdlib>
#pragma clang fp contract(off)
// Arithmetic contract: precise elementary functions, uncontracted operations.
using namespace metal;
struct Params {
 uint nx,ny,nz,burnerFaces;float dx,dt,ambient,cv;float3 gravity;
 uint boundary[6];uint faceOffset[3];uint totalFaces;
 uint sideWallMinZ,padding2;
};
inline uint eff_boundary(constant Params& p,uint side,uint z){
 return (p.sideWallMinZ>0u&&side<4u&&z>=p.sideWallMinZ&&p.boundary[side]==1u)?2u:p.boundary[side];
}
inline uint cell_index(constant Params& p,uint x,uint y,uint z){return (z*p.ny+y)*p.nx+x;}
inline uint extent(constant Params& p,uint axis){return axis==0u?p.nx:(axis==1u?p.ny:p.nz);}
inline uint face_count(constant Params& p,uint axis){
 return axis==0u?(p.nx+1u)*p.ny*p.nz:(axis==1u?p.nx*(p.ny+1u)*p.nz:p.nx*p.ny*(p.nz+1u));
}
inline uint face_index(constant Params& p,uint axis,uint x,uint y,uint z){
 uint local=axis==0u?(z*p.ny+y)*(p.nx+1u)+x:
  (axis==1u?(z*(p.ny+1u)+y)*p.nx+x:(z*p.ny+y)*p.nx+x);
 return p.faceOffset[axis]+local;
}
inline void face_coordinate(constant Params& p,uint axis,uint local,
 thread uint& x,thread uint& y,thread uint& z){
 if(axis==0u){x=local%(p.nx+1u);uint r=local/(p.nx+1u);y=r%p.ny;z=r/p.ny;return;}
 if(axis==1u){x=local%p.nx;uint r=local/p.nx;y=r%(p.ny+1u);z=r/(p.ny+1u);return;}
 x=local%p.nx;uint r=local/p.nx;y=r%p.ny;z=r/p.ny;
}
inline uint face_axis(constant Params& p,uint packed){
 return packed<p.faceOffset[1]?0u:(packed<p.faceOffset[2]?1u:2u);
}
kernel void setup_face_velocity(device const float* density [[buffer(0)]],
 device const float* momentum [[buffer(1)]],device float* velocity [[buffer(2)]],
 constant Params& p [[buffer(3)]],device const uchar* burner [[buffer(4)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint axis=face_axis(p,gid),local=gid-p.faceOffset[axis];
 uint x,y,z;face_coordinate(p,axis,local,x,y,z);uint c=axis==0u?x:(axis==1u?y:z);
 bool wall=(c==0u&&eff_boundary(p,2u*axis,z)==2u)||(c==extent(p,axis)&&eff_boundary(p,2u*axis+1u,z)==2u);
 bool inlet=p.burnerFaces!=0u&&axis==2u&&c==0u&&burner[y*p.nx+x]!=0u;
 velocity[gid]=wall&&!inlet?0.0f:momentum[gid]/density[gid];
}
kernel void build_cell_velocity(device const float* faceVelocity [[buffer(0)]],
 device float* cellVelocity [[buffer(1)]],constant Params& p [[buffer(2)]],
 uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;
 uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 cellVelocity[gid]=0.5f*(faceVelocity[face_index(p,0u,x,y,z)]+faceVelocity[face_index(p,0u,x+1u,y,z)]);
 cellVelocity[cells+gid]=0.5f*(faceVelocity[face_index(p,1u,x,y,z)]+faceVelocity[face_index(p,1u,x,y+1u,z)]);
 cellVelocity[2u*cells+gid]=0.5f*(faceVelocity[face_index(p,2u,x,y,z)]+faceVelocity[face_index(p,2u,x,y,z+1u)]);
}
inline float neighbor_velocity(device const float* velocity,constant Params& p,uint component,
 uint x,uint y,uint z,uint derivative,int direction){
 uint coordinate=derivative==0u?x:(derivative==1u?y:z),n=extent(p,derivative);
 if(direction<0&&coordinate>0u){if(derivative==0u)--x;if(derivative==1u)--y;if(derivative==2u)--z;}
 else if(direction>0&&coordinate+1u<n){if(derivative==0u)++x;if(derivative==1u)++y;if(derivative==2u)++z;}
 else {uint side=2u*derivative+(direction>0?1u:0u),b=eff_boundary(p,side,z);
  uint cell=cell_index(p,x,y,z),cells=p.nx*p.ny*p.nz;
  if(b==2u)return -velocity[component*cells+cell];if(b==1u)return velocity[component*cells+cell];
  if(derivative==0u)x=direction<0?p.nx-1u:0u;if(derivative==1u)y=direction<0?p.ny-1u:0u;
  if(derivative==2u)z=direction<0?p.nz-1u:0u;}
 return velocity[component*(p.nx*p.ny*p.nz)+cell_index(p,x,y,z)];
}
kernel void build_stress(device const float* cellVelocity [[buffer(0)]],
 device const float* cellDensity [[buffer(1)]],device const float* molecularNu [[buffer(2)]],
 device float* eddy [[buffer(3)]],device float* muOut [[buffer(4)]],
 device float* stress [[buffer(5)]],constant Params& p [[buffer(6)]],
 device const float* faceVelocity [[buffer(7)]],device const uchar* burner [[buffer(8)]],
 uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 float gradient[3][3];float divergence=0.0f;
 for(uint d=0u;d<3u;++d){for(uint c=0u;c<3u;++c){
  float previous=neighbor_velocity(cellVelocity,p,c,x,y,z,d,-1);
  float next=neighbor_velocity(cellVelocity,p,c,x,y,z,d,1);
  if(p.burnerFaces!=0u&&d==2u&&c==2u&&z==0u&&burner[y*p.nx+x]!=0u)
   previous=2.0f*faceVelocity[face_index(p,2u,x,y,0u)]-cellVelocity[2u*cells+gid];
  gradient[d][c]=(next-previous)/(2.0f*p.dx);
 } divergence+=gradient[d][d];}
 float alphaSquared=0.0f,beta[3][3]={{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f}};
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)alphaSquared+=gradient[i][j]*gradient[i][j];
 float widthSquared=p.dx*p.dx;
 for(uint m=0u;m<3u;++m)for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)
  beta[i][j]+=widthSquared*gradient[m][i]*gradient[m][j];
 float raw=beta[0][0]*beta[1][1]-beta[0][1]*beta[0][1]+
  beta[0][0]*beta[2][2]-beta[0][2]*beta[0][2]+
  beta[1][1]*beta[2][2]-beta[1][2]*beta[1][2];
 float nuEddy=alphaSquared==0.0f?0.0f:p.cv*sqrt(max(0.0f,raw)/alphaSquared);
 float mu=cellDensity[gid]*(molecularNu[gid]+nuEddy);eddy[gid]=nuEddy;muOut[gid]=mu;
 for(uint c=0u;c<3u;++c)for(uint d=0u;d<3u;++d)
  stress[(3u*c+d)*cells+gid]=mu*(gradient[d][c]+gradient[c][d]-(c==d?(2.0f/3.0f)*divergence:0.0f));
}
inline uint shifted_cell(constant Params& p,uint x,uint y,uint z,uint axis,int direction,
 thread bool& exists){
 uint coordinate=axis==0u?x:(axis==1u?y:z),n=extent(p,axis);exists=true;
 if(direction<0&&coordinate>0u){if(axis==0u)--x;if(axis==1u)--y;if(axis==2u)--z;}
 else if(direction>0&&coordinate+1u<n){if(axis==0u)++x;if(axis==1u)++y;if(axis==2u)++z;}
 else {uint b=p.boundary[2u*axis+(direction>0?1u:0u)];if(b!=0u){exists=false;return cell_index(p,x,y,z);}
  if(axis==0u)x=direction<0?p.nx-1u:0u;if(axis==1u)y=direction<0?p.ny-1u:0u;
  if(axis==2u)z=direction<0?p.nz-1u:0u;}
 return cell_index(p,x,y,z);
}
kernel void build_face_force(device const float* faceDensity [[buffer(0)]],
 device const float* stress [[buffer(1)]],device float* viscous [[buffer(2)]],
 device float* gravity [[buffer(3)]],constant Params& p [[buffer(4)]],
 device const uchar* burner [[buffer(5)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint component=face_axis(p,gid),local=gid-p.faceOffset[component];
 uint x,y,z;face_coordinate(p,component,local,x,y,z);uint xyz[3]={x,y,z};
 uint normal=xyz[component],n=extent(p,component);bool periodic=p.boundary[2u*component]==0u;
 if(periodic&&normal==n)return;bool wall=(normal==0u&&eff_boundary(p,2u*component,z)==2u)||
  (normal==n&&eff_boundary(p,2u*component+1u,z)==2u);
 bool inlet=p.burnerFaces!=0u&&component==2u&&normal==0u&&burner[y*p.nx+x]!=0u;
 float gravityValue=wall&&!inlet?0.0f:p.dt*(faceDensity[gid]-p.ambient)*p.gravity[component];gravity[gid]=gravityValue;
 float value=0.0f;
 if((normal!=0u||periodic)&&normal!=n){uint leftXYZ[3]={x,y,z};leftXYZ[component]=normal==0u?n-1u:normal-1u;
  uint left=cell_index(p,leftXYZ[0],leftXYZ[1],leftXYZ[2]),right=cell_index(p,x,y,z),cells=p.nx*p.ny*p.nz;
  value=(stress[(3u*component+component)*cells+right]-stress[(3u*component+component)*cells+left])/p.dx;
  for(uint d=0u;d<3u;++d)if(d!=component){bool lpExists,rpExists,lnExists,rnExists;
   uint lp=shifted_cell(p,leftXYZ[0],leftXYZ[1],leftXYZ[2],d,-1,lpExists);
   uint rp=shifted_cell(p,x,y,z,d,-1,rpExists);
   uint ln=shifted_cell(p,leftXYZ[0],leftXYZ[1],leftXYZ[2],d,1,lnExists);
   uint rn=shifted_cell(p,x,y,z,d,1,rnExists);
   uint leftPrevious=lpExists?lp:left,rightPrevious=rpExists?rp:right;
   uint leftNext=lnExists?ln:left,rightNext=rnExists?rn:right;
   float distance=(lpExists&&rpExists&&lnExists&&rnExists)?4.0f*p.dx:2.0f*p.dx;
   uint base=(3u*component+d)*cells;
   value+=(stress[base+leftNext]+stress[base+rightNext]-stress[base+leftPrevious]-stress[base+rightPrevious])/distance;
  }
 }
 viscous[gid]=value;
 if(periodic&&normal==0u){uint highXYZ[3]={x,y,z};highXYZ[component]=n;
 uint high=face_index(p,component,highXYZ[0],highXYZ[1],highXYZ[2]);viscous[high]=value;gravity[high]=gravityValue;}
}
kernel void build_phase_source_rate(device const float* cellPhaseSource [[buffer(0)]],
 device const float* faceVelocity [[buffer(1)]],device const float* viscous [[buffer(2)]],
 device const float* gravity [[buffer(3)]],device float* phase [[buffer(4)]],
 device float* combined [[buffer(5)]],constant Params& p [[buffer(6)]],
 device const uchar* burner [[buffer(7)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint axis=face_axis(p,gid),local=gid-p.faceOffset[axis];
 uint x,y,z;face_coordinate(p,axis,local,x,y,z);uint xyz[3]={x,y,z};
 uint normal=xyz[axis],n=extent(p,axis);bool periodic=p.boundary[2u*axis]==0u;
 if(periodic&&normal==n)return;bool wall=(normal==0u&&eff_boundary(p,2u*axis,z)==2u)||
  (normal==n&&eff_boundary(p,2u*axis+1u,z)==2u);float restricted=0.0f;
 if(p.burnerFaces!=0u&&axis==2u&&normal==0u&&burner[y*p.nx+x]!=0u)wall=false;
 if(!wall){if(normal>0u){uint left[3]={x,y,z};left[axis]=normal-1u;
   restricted+=0.5f*cellPhaseSource[cell_index(p,left[0],left[1],left[2])];}
  else if(periodic){uint left[3]={x,y,z};left[axis]=n-1u;
   restricted+=0.5f*cellPhaseSource[cell_index(p,left[0],left[1],left[2])];}
  if(normal<n){uint right[3]={x,y,z};right[axis]=normal;
   restricted+=0.5f*cellPhaseSource[cell_index(p,right[0],right[1],right[2])];}}
 float value=wall?0.0f:faceVelocity[gid]*restricted;
 float total=gravity[gid]+viscous[gid]+value;phase[gid]=value;combined[gid]=total;
 if(periodic&&normal==0u){uint highXYZ[3]={x,y,z};highXYZ[axis]=n;
  uint high=face_index(p,axis,highXYZ[0],highXYZ[1],highXYZ[2]);phase[high]=value;combined[high]=total;}
}
kernel void build_stress_fixed_mu(device const float* cellVelocity [[buffer(0)]],
 device const float* mu [[buffer(1)]],device float* stress [[buffer(2)]],
 constant Params& p [[buffer(3)]],uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 float gradient[3][3];float divergence=0.0f;
 for(uint d=0u;d<3u;++d){for(uint c=0u;c<3u;++c){
  float previous=neighbor_velocity(cellVelocity,p,c,x,y,z,d,-1);
  float next=neighbor_velocity(cellVelocity,p,c,x,y,z,d,1);
  gradient[d][c]=(next-previous)/(2.0f*p.dx);
 } divergence+=gradient[d][d];}
 float dynamicViscosity=mu[gid];
 for(uint c=0u;c<3u;++c)for(uint d=0u;d<3u;++d)
  stress[(3u*c+d)*cells+gid]=dynamicViscosity*(gradient[d][c]+gradient[c][d]-
   (c==d?(2.0f/3.0f)*divergence:0.0f));
}
// r271: compact MAC viscous stencil (opt-in A/B), transcribing FDS 6.11 velo.f90.
// Diagonal gradients are compact face differences; normal stresses live at cell
// centers and shear stresses on cell edges with the mean mu of adjacent cells.
inline void compact_gradient(device const float* cellVelocity,device const float* faceVelocity,
 constant Params& p,uint x,uint y,uint z,thread float (&gradient)[3][3],thread float& divergence){
 divergence=0.0f;
 for(uint d=0u;d<3u;++d){for(uint c=0u;c<3u;++c){
  if(c==d){uint hi[3]={x,y,z};++hi[c];
   gradient[d][c]=(faceVelocity[face_index(p,c,hi[0],hi[1],hi[2])]-faceVelocity[face_index(p,c,x,y,z)])/p.dx;}
  else gradient[d][c]=(neighbor_velocity(cellVelocity,p,c,x,y,z,d,1)-
   neighbor_velocity(cellVelocity,p,c,x,y,z,d,-1))/(2.0f*p.dx);
 } divergence+=gradient[d][d];}
}
// r271 opt-in (RISE_FIRE_NEAR_WALL_WALE=1): FDS 6.11's default near-wall model (velo.f90 WALL_LOOP,
// turb.f90 WALE_VISCOSITY, C_WALE 0.60) replaces Vreman in every cell with a no-slip wall face.
inline float near_wall_wale_nu(thread const float (&g)[3][3],float dx){
 float s[3][3],o[3][3],s2=0.0f,o2=0.0f,iv=0.0f;
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j){s[i][j]=0.5f*(g[i][j]+g[j][i]);o[i][j]=0.5f*(g[i][j]-g[j][i]);
  s2+=s[i][j]*s[i][j];o2+=o[i][j]*o[i][j];}
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)for(uint k=0u;k<3u;++k)for(uint l=0u;l<3u;++l)
  iv+=s[i][k]*s[k][j]*o[j][l]*o[l][i];
 float sd2=max(0.0f,(1.0f/6.0f)*(s2*s2+o2*o2)+(2.0f/3.0f)*s2*o2+2.0f*iv);
 float denominator=pow(s2,2.5f)+pow(sd2,1.25f);float width=0.60f*dx;
 return denominator>0.0f?width*width*pow(sd2,1.5f)/denominator:0.0f;
}
inline bool near_wall_cell(constant Params& p,uint x,uint y,uint z){uint xyz[3]={x,y,z};
 for(uint a=0u;a<3u;++a){if(xyz[a]==0u&&eff_boundary(p,2u*a,z)==2u)return true;
  if(xyz[a]+1u==extent(p,a)&&eff_boundary(p,2u*a+1u,z)==2u)return true;}return false;}
inline void stress_compact_cell(device const float* cellVelocity,device const float* cellDensity,
 device const float* molecularNu,device float* eddy,device float* muOut,device float* stress,
 constant Params& p,device const float* faceVelocity,uint gid,bool nearWallWale){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 float gradient[3][3];float divergence;compact_gradient(cellVelocity,faceVelocity,p,x,y,z,gradient,divergence);
 float alphaSquared=0.0f,beta[3][3]={{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f}};
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)alphaSquared+=gradient[i][j]*gradient[i][j];
 float widthSquared=p.dx*p.dx;
 for(uint m=0u;m<3u;++m)for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)
  beta[i][j]+=widthSquared*gradient[m][i]*gradient[m][j];
 float raw=beta[0][0]*beta[1][1]-beta[0][1]*beta[0][1]+
  beta[0][0]*beta[2][2]-beta[0][2]*beta[0][2]+
  beta[1][1]*beta[2][2]-beta[1][2]*beta[1][2];
 float nuEddy=alphaSquared==0.0f?0.0f:p.cv*sqrt(max(0.0f,raw)/alphaSquared);
 if(nearWallWale&&near_wall_cell(p,x,y,z))nuEddy=near_wall_wale_nu(gradient,p.dx);
#ifdef RISE_VREMAN_ZONE_K
 // r271 candidate opt-in (RISE_FIRE_VREMAN_ZONE=<below|above>:<k>:<scale>): momentum eddy viscosity
 // scaled in cell layers z < k (below) or z >= k (above) only. Unset = production. The r271 default
 // candidate uses below:<layer at 1.0 m>:0.2857 (C_v 0.02 under 1 m) with the limited momentum carrier.
 if((RISE_VREMAN_ZONE_BELOW!=0)==(z<RISE_VREMAN_ZONE_K))nuEddy*=RISE_VREMAN_ZONE_SCALE;
#endif
#ifdef RISE_VREMAN_RAMP_K0
 // r271 diagnostic opt-in (RISE_FIRE_VREMAN_ZONE=ramp:<k0>:<k1>:<scale>): momentum eddy viscosity scaled by
 // <scale> in cell layers below k0, rising linearly to 1 at layer k1. Unset = production.
 nuEddy*=mix(RISE_VREMAN_RAMP_SCALE,1.0f,clamp((float(z)+0.5f-float(RISE_VREMAN_RAMP_K0))/
  float(RISE_VREMAN_RAMP_K1-RISE_VREMAN_RAMP_K0),0.0f,1.0f));
#endif
 float mu=cellDensity[gid]*(molecularNu[gid]+nuEddy);eddy[gid]=nuEddy;muOut[gid]=mu;
 for(uint c=0u;c<3u;++c)for(uint d=0u;d<3u;++d)
  stress[(3u*c+d)*cells+gid]=c==d?mu*(2.0f*gradient[c][c]-(2.0f/3.0f)*divergence):0.0f;
}
kernel void build_stress_compact(device const float* cellVelocity [[buffer(0)]],
 device const float* cellDensity [[buffer(1)]],device const float* molecularNu [[buffer(2)]],
 device float* eddy [[buffer(3)]],device float* muOut [[buffer(4)]],
 device float* stress [[buffer(5)]],constant Params& p [[buffer(6)]],
 device const float* faceVelocity [[buffer(7)]],device const uchar* burner [[buffer(8)]],
 uint gid [[thread_position_in_grid]]){
 stress_compact_cell(cellVelocity,cellDensity,molecularNu,eddy,muOut,stress,p,faceVelocity,gid,false);}
kernel void build_stress_compact_wale(device const float* cellVelocity [[buffer(0)]],
 device const float* cellDensity [[buffer(1)]],device const float* molecularNu [[buffer(2)]],
 device float* eddy [[buffer(3)]],device float* muOut [[buffer(4)]],
 device float* stress [[buffer(5)]],constant Params& p [[buffer(6)]],
 device const float* faceVelocity [[buffer(7)]],device const uchar* burner [[buffer(8)]],
 uint gid [[thread_position_in_grid]]){
 stress_compact_cell(cellVelocity,cellDensity,molecularNu,eddy,muOut,stress,p,faceVelocity,gid,true);}
kernel void build_stress_fixed_mu_compact(device const float* cellVelocity [[buffer(0)]],
 device const float* mu [[buffer(1)]],device float* stress [[buffer(2)]],
 constant Params& p [[buffer(3)]],device const float* faceVelocity [[buffer(4)]],
 uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 float gradient[3][3];float divergence;compact_gradient(cellVelocity,faceVelocity,p,x,y,z,gradient,divergence);
 float dynamicViscosity=mu[gid];
 for(uint c=0u;c<3u;++c)for(uint d=0u;d<3u;++d)
  stress[(3u*c+d)*cells+gid]=c==d?dynamicViscosity*(2.0f*gradient[c][c]-(2.0f/3.0f)*divergence):0.0f;
}
// Shear stress tau_cd on the edge at d-index e of the c-face whose adjacent cells
// along c are left[c] and right[c]. Ghosts: wall -u (no slip), open u, periodic wrap.
// On a wall edge du_d/dx_c is zero, as in FDS (velo.f90 DUIDXJ_USE=0 at walls).
inline float compact_edge_shear(device const float* faceVelocity,device const float* mu,
 constant Params& p,uint c,uint d,thread const uint (&right)[3],thread const uint (&left)[3],uint e){
 uint n=extent(p,d),bLow=eff_boundary(p,2u*d,right[2]),bHigh=eff_boundary(p,2u*d+1u,right[2]);
 uint plusXYZ[3]={right[0],right[1],right[2]},minusXYZ[3]={right[0],right[1],right[2]};
 bool plusExists=e<n||bHigh==0u,minusExists=e>0u||bLow==0u;
 plusXYZ[d]=e<n?e:0u;minusXYZ[d]=e>0u?e-1u:n-1u;
 float plus=plusExists?faceVelocity[face_index(p,c,plusXYZ[0],plusXYZ[1],plusXYZ[2])]:0.0f;
 float minus=minusExists?faceVelocity[face_index(p,c,minusXYZ[0],minusXYZ[1],minusXYZ[2])]:0.0f;
 if(!plusExists)plus=bHigh==2u?-minus:minus;
 if(!minusExists)minus=bLow==2u?-plus:plus;
 uint rightFace[3]={right[0],right[1],right[2]},leftFace[3]={left[0],left[1],left[2]};
 uint faceE=e==n&&bHigh==0u?0u:e;rightFace[d]=faceE;leftFace[d]=faceE;
 bool wallEdge=(e==0u&&bLow==2u)||(e==n&&bHigh==2u);
 float transverse=wallEdge?0.0f:(faceVelocity[face_index(p,d,rightFace[0],rightFace[1],rightFace[2])]-
  faceVelocity[face_index(p,d,leftFace[0],leftFace[1],leftFace[2])])/p.dx;
 float viscosity=0.0f,count=0.0f;
 if(plusExists){viscosity+=mu[cell_index(p,plusXYZ[0],plusXYZ[1],plusXYZ[2])];
  uint l[3]={left[0],left[1],left[2]};l[d]=plusXYZ[d];viscosity+=mu[cell_index(p,l[0],l[1],l[2])];count+=2.0f;}
 if(minusExists){viscosity+=mu[cell_index(p,minusXYZ[0],minusXYZ[1],minusXYZ[2])];
  uint l[3]={left[0],left[1],left[2]};l[d]=minusXYZ[d];viscosity+=mu[cell_index(p,l[0],l[1],l[2])];count+=2.0f;}
 return (viscosity/count)*((plus-minus)/p.dx+transverse);
}
kernel void build_face_force_compact(device const float* faceDensity [[buffer(0)]],
 device const float* stress [[buffer(1)]],device float* viscous [[buffer(2)]],
 device float* gravity [[buffer(3)]],constant Params& p [[buffer(4)]],
 device const uchar* burner [[buffer(5)]],device const float* faceVelocity [[buffer(6)]],
 device const float* mu [[buffer(7)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint component=face_axis(p,gid),local=gid-p.faceOffset[component];
 uint x,y,z;face_coordinate(p,component,local,x,y,z);uint xyz[3]={x,y,z};
 uint normal=xyz[component],n=extent(p,component);bool periodic=p.boundary[2u*component]==0u;
 if(periodic&&normal==n)return;bool wall=(normal==0u&&eff_boundary(p,2u*component,z)==2u)||
  (normal==n&&eff_boundary(p,2u*component+1u,z)==2u);
 bool inlet=p.burnerFaces!=0u&&component==2u&&normal==0u&&burner[y*p.nx+x]!=0u;
 float gravityValue=wall&&!inlet?0.0f:p.dt*(faceDensity[gid]-p.ambient)*p.gravity[component];gravity[gid]=gravityValue;
 float value=0.0f;
 if((normal!=0u||periodic)&&normal!=n){uint leftXYZ[3]={x,y,z};leftXYZ[component]=normal==0u?n-1u:normal-1u;
  uint left=cell_index(p,leftXYZ[0],leftXYZ[1],leftXYZ[2]),right=cell_index(p,x,y,z),cells=p.nx*p.ny*p.nz;
  value=(stress[(3u*component+component)*cells+right]-stress[(3u*component+component)*cells+left])/p.dx;
  for(uint d=0u;d<3u;++d)if(d!=component)
   value+=(compact_edge_shear(faceVelocity,mu,p,component,d,xyz,leftXYZ,xyz[d]+1u)-
    compact_edge_shear(faceVelocity,mu,p,component,d,xyz,leftXYZ,xyz[d]))/p.dx;
#ifdef RISE_HYPER_VREMAN
  // r271 opt-in (RISE_FIRE_HYPER_VREMAN=<c_h>): scale-selective biharmonic viscosity,
  // -mu_f c_h dx^2 sum_a delta_a^4 u / dx^4, with mu_f the face mean of the cell mu
  // (molecular + Vreman). It damps 2dx 16x and 8dx 0.34x as strongly as 4dx; it is
  // left out along an axis within two faces of a non-periodic boundary.
  {float sum=0.0f;
   for(uint a=0u;a<3u;++a){uint last=a==component?n:extent(p,a)-1u,c0=xyz[a];
    if(c0<2u||c0+2u>last)continue;uint q[3]={x,y,z};float u[5];
    for(uint k=0u;k<5u;++k){q[a]=c0+k-2u;u[k]=faceVelocity[face_index(p,component,q[0],q[1],q[2])];}
    sum+=u[0]-4.0f*u[1]+6.0f*u[2]-4.0f*u[3]+u[4];}
   value-=RISE_HYPER_VREMAN*0.5f*(mu[left]+mu[right])*sum/(p.dx*p.dx);}
#endif
 }
 viscous[gid]=value;
 if(periodic&&normal==0u){uint highXYZ[3]={x,y,z};highXYZ[component]=n;
 uint high=face_index(p,component,highXYZ[0],highXYZ[1],highXYZ[2]);viscous[high]=value;gravity[high]=gravityValue;}
}
kernel void prepare_max_mu(device const float* mu [[buffer(0)]],device float* scratch [[buffer(1)]],
 constant Params& p [[buffer(2)]],uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;scratch[gid]=gid<cells?mu[gid]:0.0f;
}
kernel void prepare_max_inverse_density(device const float* density [[buffer(0)]],
 device float* scratch [[buffer(1)]],constant Params& p [[buffer(2)]],
 uint gid [[thread_position_in_grid]]){
 scratch[gid]=gid<p.totalFaces?nextafter(1.0f/density[gid],INFINITY):0.0f;
}
kernel void reduce_max_pair(device const float* source [[buffer(0)]],device float* target [[buffer(1)]],
 constant uint& sourceCount [[buffer(2)]],uint gid [[thread_position_in_grid]]){
 uint first=2u*gid;if(first>=sourceCount)return;float value=source[first];
 if(first+1u<sourceCount)value=max(value,source[first+1u]);target[gid]=value;
}
kernel void store_maximum(device const float* source [[buffer(0)]],device float* maxima [[buffer(1)]],
 constant uint& slot [[buffer(2)]]){maxima[slot]=source[0];}
inline float outward_multiply(float a,float b){return nextafter(a*b,INFINITY);}
kernel void build_lambda(device const float* maxima [[buffer(0)]],device float* diagnostic [[buffer(1)]],
 constant Params& p [[buffer(2)]]){
 float invDx=nextafter(1.0f/p.dx,INFINITY);float invDx2=outward_multiply(invDx,invDx);
 float value=outward_multiply(maxima[0],maxima[1]);value=outward_multiply(value,invDx2);
#ifdef RISE_HYPER_VREMAN
 diagnostic[0]=outward_multiply(24.0f+48.0f*RISE_HYPER_VREMAN,value);
#else
 diagnostic[0]=outward_multiply(24.0f,value);
#endif
 diagnostic[1]=maxima[0];diagnostic[2]=maxima[1];
}
kernel void update_viscous_momentum(device float* momentum [[buffer(0)]],
 device const float* rate [[buffer(1)]],constant Params& p [[buffer(2)]],
 constant float& dtSub [[buffer(3)]],uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint axis=face_axis(p,gid),local=gid-p.faceOffset[axis];
 uint x,y,z;face_coordinate(p,axis,local,x,y,z);uint coordinate=axis==0u?x:(axis==1u?y:z);
 uint n=extent(p,axis);bool periodic=p.boundary[2u*axis]==0u;if(periodic&&coordinate==n)return;
 bool wall=(coordinate==0u&&eff_boundary(p,2u*axis,z)==2u)||(coordinate==n&&eff_boundary(p,2u*axis+1u,z)==2u);
 float value=wall?0.0f:momentum[gid]+dtSub*rate[gid];momentum[gid]=value;
 if(periodic&&coordinate==0u){uint xyz[3]={x,y,z};xyz[axis]=n;
  momentum[face_index(p,axis,xyz[0],xyz[1],xyz[2])]=value;}
}
kernel void add_gravity_momentum(device float* momentum [[buffer(0)]],
 device const float* gravity [[buffer(1)]],constant Params& p [[buffer(2)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint axis=face_axis(p,gid),local=gid-p.faceOffset[axis];
 uint x,y,z;face_coordinate(p,axis,local,x,y,z);uint coordinate=axis==0u?x:(axis==1u?y:z);
 uint n=extent(p,axis);bool periodic=p.boundary[2u*axis]==0u;if(periodic&&coordinate==n)return;
 bool wall=(coordinate==0u&&eff_boundary(p,2u*axis,z)==2u)||(coordinate==n&&eff_boundary(p,2u*axis+1u,z)==2u);
 float value=wall?0.0f:momentum[gid]+gravity[gid];momentum[gid]=value;
 if(periodic&&coordinate==0u){uint xyz[3]={x,y,z};xyz[axis]=n;
  momentum[face_index(p,axis,xyz[0],xyz[1],xyz[2])]=value;}
}
kernel void snapshot_momentum(device const float* momentum [[buffer(0)]],device float* snapshots [[buffer(1)]],
 constant Params& p [[buffer(2)]],constant uint& slot [[buffer(3)]],
 uint gid [[thread_position_in_grid]]){if(gid<p.totalFaces)snapshots[slot*p.totalFaces+gid]=momentum[gid];}
)METAL";
		}

		// --- Cached Metal force pipeline context and diagnostic trace builder ---

		std::atomic<std::uint64_t> ForceContextConstructionAttempts{0u};

		// The force kernels' r271 opt-ins of one run (FireRunConfig.h).  Each distinct
		// variant compiles its own library once and keeps it for the process: a cache
		// of immutable compiled pipelines keyed by what they compile, not run state.
		struct ForceKernelVariant
		{
			bool compactViscousStencil=false,nearWallWale=false;
			float hyperVreman=0.0f;
			//! RISE_FIRE_VREMAN_ZONE text; it prefixes the source only with the compact stencil.
			std::string vremanZone;
			bool operator<(const ForceKernelVariant& other) const
			{
				return std::tie(compactViscousStencil,nearWallWale,hyperVreman,vremanZone)<
					std::tie(other.compactViscousStencil,other.nearWallWale,other.hyperVreman,
						other.vremanZone);
			}
		};
		ForceKernelVariant ForceVariant(const FireRunConfig& config)
		{
			ForceKernelVariant variant;
			variant.compactViscousStencil=config.Is(FireRunSetting::CompactViscousStencil,"1");
			variant.nearWallWale=FireProductionForceMetalNearWallWale(config);
			variant.hyperVreman=FireProductionForceMetalHyperVreman(config);
			if(const char* zone=config.Get(FireRunSetting::VremanZone))variant.vremanZone=zone;
			return variant;
		}

		struct ForceContext
		{
			id<MTLDevice> device;
			id<MTLCommandQueue> queue;
			id<MTLComputePipelineState> setupFace,cellVelocity,stress,faceForce,phaseSource,fixedStress,
				prepareMu,prepareInverseDensity,reduceMax,storeMaximum,buildLambda,
				updateViscous,addGravity,snapshot;
			bool compactViscousStencil;
			std::string error;

			explicit ForceContext(const ForceKernelVariant& variant) : device(nil),compactViscousStencil(false)
			{
				ForceContextConstructionAttempts.fetch_add(1u,std::memory_order_relaxed);
				device=MTLCreateSystemDefaultDevice();
				if( !device ) {error="production frozen-force has no Metal device";return;}
				queue=[device newCommandQueue];if( !queue ) {error="production frozen-force queue failed";return;}
				MTLCompileOptions* options=[[MTLCompileOptions alloc] init];
				if(![options respondsToSelector:@selector(setMathMode:)]||
					![options respondsToSelector:@selector(setMathFloatingPointFunctions:)]){
					error="production frozen-force precise arithmetic unavailable";return;}
				if( [options respondsToSelector:@selector(setMathMode:)] ) options.mathMode=MTLMathModeSafe;
				options.mathFloatingPointFunctions=MTLMathFloatingPointFunctionsPrecise;
				std::string librarySource=ForceSource();
				if( variant.hyperVreman>0.0f ) {char prefix[96];
					std::snprintf(prefix,sizeof(prefix),"#define RISE_HYPER_VREMAN ((float)%.9g)\n",
						static_cast<double>(variant.hyperVreman));
					librarySource=prefix+librarySource;}
				if( !variant.vremanZone.empty() ) {
					const char* zone=variant.vremanZone.c_str();
					const bool compact=variant.compactViscousStencil;
					char side[8]={};unsigned int layer=0u;float scale=-1.0f;
					if( compact&&std::sscanf(zone,"%7[a-z]:%u:%f",side,&layer,&scale)==3&&
						(std::string(side)=="below"||std::string(side)=="above")&&layer>0u&&
						std::isfinite(scale)&&scale>=0.0f&&scale<=4.0f ) {char prefix[160];
						std::snprintf(prefix,sizeof(prefix),"#define RISE_VREMAN_ZONE_K %uu\n#define RISE_VREMAN_ZONE_BELOW %d\n"
							"#define RISE_VREMAN_ZONE_SCALE ((float)%.9g)\n",layer,std::string(side)=="below"?1:0,
							static_cast<double>(scale));
						librarySource=prefix+librarySource;}
					unsigned int k0=0u,k1=0u;float rampScale=-1.0f;
					if( compact&&std::sscanf(zone,"ramp:%u:%u:%f",&k0,&k1,&rampScale)==3&&
						k1>k0&&std::isfinite(rampScale)&&rampScale>=0.0f&&rampScale<=4.0f ) {char prefix[160];
						std::snprintf(prefix,sizeof(prefix),"#define RISE_VREMAN_RAMP_K0 %d\n#define RISE_VREMAN_RAMP_K1 %d\n"
							"#define RISE_VREMAN_RAMP_SCALE ((float)%.9g)\n",static_cast<int>(k0),static_cast<int>(k1),
							static_cast<double>(rampScale));
						librarySource=prefix+librarySource;}}
				NSError* libraryError=nil;id<MTLLibrary> library=[device newLibraryWithSource:
					[NSString stringWithUTF8String:librarySource.c_str()] options:options error:&libraryError];
				if( !library ) {error=MetalError("production frozen-force library failed",libraryError);return;}
				auto pipeline=[&](const char* name) -> id<MTLComputePipelineState> {
					id<MTLFunction> function=[library newFunctionWithName:[NSString stringWithUTF8String:name]];
					if( !function ) return nil;NSError* pipelineError=nil;
					id<MTLComputePipelineState> result=[device newComputePipelineStateWithFunction:
						function error:&pipelineError];
					if( !result&&error.empty() ) error=MetalError("production frozen-force pipeline failed",pipelineError);
					return result;
				};
				setupFace=pipeline("setup_face_velocity");cellVelocity=pipeline("build_cell_velocity");
				stress=pipeline("build_stress");faceForce=pipeline("build_face_force");
				phaseSource=pipeline("build_phase_source_rate");
				fixedStress=pipeline("build_stress_fixed_mu");prepareMu=pipeline("prepare_max_mu");
				prepareInverseDensity=pipeline("prepare_max_inverse_density");
				reduceMax=pipeline("reduce_max_pair");storeMaximum=pipeline("store_maximum");
				buildLambda=pipeline("build_lambda");updateViscous=pipeline("update_viscous_momentum");
				addGravity=pipeline("add_gravity_momentum");snapshot=pipeline("snapshot_momentum");
				// r271 A/B: the opt-in compact MAC stencil replaces the stress and
				// face-force kernels; the selection is fixed for the variant.
				compactViscousStencil=variant.compactViscousStencil;
				if( compactViscousStencil ) {
					stress=pipeline(variant.nearWallWale?"build_stress_compact_wale":
						"build_stress_compact");faceForce=pipeline("build_face_force_compact");
					fixedStress=pipeline("build_stress_fixed_mu_compact");
				}
			}
			bool Valid() const {return device&&queue&&setupFace&&cellVelocity&&stress&&faceForce&&phaseSource&&
				fixedStress&&prepareMu&&prepareInverseDensity&&reduceMax&&storeMaximum&&buildLambda&&
				updateViscous&&addGravity&&snapshot;}
		};

		ForceContext& Context(const FireRunConfig& config)
		{
			static std::mutex mutex;
			static std::map<ForceKernelVariant,std::unique_ptr<ForceContext>> contexts;
			const ForceKernelVariant variant=ForceVariant(config);
			std::lock_guard<std::mutex> lock(mutex);
			std::unique_ptr<ForceContext>& context=contexts[variant];
			if( !context ) context.reset(new ForceContext(variant));
			return *context;
		}

		// Qualification clone from the exact production source, with stores only.
		// It never replaces the production pipeline or writes its buffers.
		id<MTLComputePipelineState> StressTracePipeline(ForceContext& context,unsigned int mode,std::string* error)
		{
			std::string source=ForceSource();
			const std::string begin="kernel void build_stress(";
			const auto start=source.find(begin);
			const auto end=source.find("\n}\ninline uint shifted_cell",start);
			const std::string signature="uint gid [[thread_position_in_grid]]){";
			const auto parameter=source.find(signature,start);
			if(start==std::string::npos||end==std::string::npos||parameter>=end){
				Fail(error,"force stress trace source anchors changed");return nil;}
			const std::string stores=R"METAL(
 for(uint d=0u;d<3u;++d)for(uint c=0u;c<3u;++c)
  trace[(3u*d+c)*cells+gid]=gradient[d][c];
 trace[9u*cells+gid]=alphaSquared;
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)
  trace[(10u+3u*i+j)*cells+gid]=beta[i][j];
 trace[19u*cells+gid]=raw;
 trace[20u*cells+gid]=alphaSquared==0.0f?0.0f:max(0.0f,raw)/alphaSquared;
 trace[21u*cells+gid]=alphaSquared==0.0f?0.0f:sqrt(max(0.0f,raw)/alphaSquared);
 trace[22u*cells+gid]=nuEddy;
)METAL";
			source.insert(end,stores);
			source.insert(parameter,"device float* trace [[buffer(9)]],\n ");
			source.replace(start,begin.size(),"kernel void build_stress_trace(");
			// 0 = production; 1 = precise but contracted; 2 = historical
			// fast-functions/contracted mutant. Neither mutant is a live pipeline.
			if(mode!=0u){const std::string pin="#pragma clang fp contract(off)";
				const auto at=source.find(pin);
				if(at==std::string::npos){Fail(error,"force arithmetic pin missing");return nil;}
				source.replace(at,pin.size(),"#pragma clang fp contract(on)");}
			MTLCompileOptions* options=[[MTLCompileOptions alloc] init];
			if([options respondsToSelector:@selector(setMathMode:)])options.mathMode=MTLMathModeSafe;
			if(mode!=2u){
				if(![options respondsToSelector:@selector(setMathFloatingPointFunctions:)]){
					Fail(error,"force precise-function diagnostic unavailable");return nil;}
				options.mathFloatingPointFunctions=MTLMathFloatingPointFunctionsPrecise;}
			NSError* detail=nil;
			id<MTLLibrary> library=[context.device newLibraryWithSource:
				[NSString stringWithUTF8String:source.c_str()] options:options error:&detail];
			if(!library){Fail(error,MetalError("force stress trace compilation failed",detail).c_str());return nil;}
			id<MTLFunction> function=[library newFunctionWithName:@"build_stress_trace"];
			if(!function){Fail(error,"force stress trace function missing");return nil;}
			id<MTLComputePipelineState> pipeline=[context.device newComputePipelineStateWithFunction:function error:&detail];
			if(!pipeline)Fail(error,MetalError("force stress trace pipeline failed",detail).c_str());
			return pipeline;
		}

		void Dispatch( id<MTLComputeCommandEncoder> encoder,
			id<MTLComputePipelineState> pipeline, std::size_t count )
		{
			[encoder setComputePipelineState:pipeline];
			const NSUInteger width=std::min<NSUInteger>([pipeline maxTotalThreadsPerThreadgroup],256u);
			[encoder dispatchThreads:MTLSizeMake(count,1u,1u)
				threadsPerThreadgroup:MTLSizeMake(width,1u,1u)];
		}

		bool AllFinite( const std::vector<float>& values )
		{
			return std::all_of(values.begin(),values.end(),[](float value){return std::isfinite(value);});
		}

		// The run's force fault injection (RISE_FIRE_FORCE_TEST_FAILURE=<stage>).
		bool InjectedFailure( const FireProductionFrozenForceRequest& request,const char* stage )
		{
			return FireRunConfig::Or(request.runConfig).Is(FireRunSetting::ForceTestFailure,stage);
		}

		std::size_t NextPowerOfTwo( std::size_t value )
		{
			std::size_t result=1u;while( result<value ) result*=2u;return result;
		}

		std::uint64_t PackedMomentumByteDigest( const float* values, std::size_t count )
		{
			std::uint64_t digest=UINT64_C(14695981039346656037);
			for( std::size_t index=0u;index<count;++index ) {
				std::uint32_t bits=0u;std::memcpy(&bits,values+index,sizeof(bits));
				for( unsigned int byte=0u;byte<4u;++byte ) {
					digest^=static_cast<unsigned char>(bits>>(8u*byte));
					digest*=UINT64_C(1099511628211);
				}
			}
			return digest;
		}
	}

	// --- Standalone frozen-force comparison entry point ---

	// Uploads beginning cell/face fields, dispatches setup_face_velocity ->
	// build_cell_velocity -> build_stress -> build_face_force in one command,
	// and publishes cell viscosities plus staggered face force rates/increments.
	bool BuildFireProductionFrozenForceFieldsMetal(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceResult& result,
		double& deviceElapsedMS,
		std::string* error )
	{
		result=FireProductionFrozenForceResult();deviceElapsedMS=0.0;
		try {
			const FireProductionProjectionShape& shape=request.shape;
			if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
				!std::isfinite(shape.cellWidthM)||!(request.timeStepS>0.0f)||
				!std::isfinite(request.timeStepS)||!(request.ambientDensityKGPerM3>0.0f)||
				!std::isfinite(request.ambientDensityKGPerM3)||
				!(request.vremanCoefficient>=0.0f)||!std::isfinite(request.vremanCoefficient) )
				return Fail(error,"production frozen-force Metal shape or scalar is invalid");
			for( const float gravity : request.gravityMPerS2 ) if( !std::isfinite(gravity) )
				return Fail(error,"production frozen-force Metal gravity is nonfinite");
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const FireProductionProjectionBoundary lower=request.boundary[2u*axis];
				const FireProductionProjectionBoundary upper=request.boundary[2u*axis+1u];
				if( lower<FireProductionProjectionPeriodic||lower>FireProductionProjectionWall||
					upper<FireProductionProjectionPeriodic||upper>FireProductionProjectionWall||
					((lower==FireProductionProjectionPeriodic)!=(upper==FireProductionProjectionPeriodic)) )
					return Fail(error,"production frozen-force Metal boundary pairing is invalid");
			}
			const std::size_t cells=shape.CellCount();
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {faceCounts[axis]=
				FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];}
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionFrozenForceMetalWorkingSetBytes(shape,certifiedBytes)||
				certifiedBytes>(UINT64_C(1)<<31u) )
				return Fail(error,"production frozen-force Metal working set exceeds two GiB");
			if( request.cellGasDensityKGPerM3.size()!=cells||
				request.molecularKinematicViscosityM2PerS.size()!=cells )
				return Fail(error,"production frozen-force Metal cell shape is invalid");
			for( const float value : request.cellGasDensityKGPerM3 )
				if( !(value>0.0f)||!std::isfinite(value) ) return Fail(error,
					"production frozen-force Metal cell density is invalid");
			for( const float value : request.molecularKinematicViscosityM2PerS )
				if( !(value>=0.0f)||!std::isfinite(value) ) return Fail(error,
					"production frozen-force Metal viscosity is invalid");
			std::vector<float> packedDensity(faces),packedMomentum(faces);
			std::size_t offset=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				if( request.faceDensityKGPerM3[axis].size()!=faceCounts[axis]||
					request.beginningMomentumKGPerM2S[axis].size()!=faceCounts[axis] )
					return Fail(error,"production frozen-force Metal face shape is invalid");
				for( std::size_t face=0u;face<faceCounts[axis];++face ) {
					const float density=request.faceDensityKGPerM3[axis][face];
					const float momentum=request.beginningMomentumKGPerM2S[axis][face];
					if( !(density>0.0f)||!std::isfinite(density)||!std::isfinite(momentum) )
						return Fail(error,"production frozen-force Metal face state is invalid");
					packedDensity[offset+face]=density;packedMomentum[offset+face]=momentum;
				}
				if( request.boundary[2u*axis]==FireProductionProjectionPeriodic ) {
					const std::size_t plane=faceCounts[axis]/(axis==0u?shape.nx+1u:
						(axis==1u?shape.ny+1u:shape.nz+1u));
					const std::size_t extent=axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
					for( std::size_t line=0u;line<plane;++line ) {
						const std::size_t low=axis==0u?line*(extent+1u):
							(axis==1u?(line/shape.nx)*(extent+1u)*shape.nx+line%shape.nx:
								line);
						const std::size_t high=axis==0u?low+extent:
							(axis==1u?low+extent*shape.nx:low+extent*shape.nx*shape.ny);
						if( std::memcmp(&request.faceDensityKGPerM3[axis][low],
							&request.faceDensityKGPerM3[axis][high],sizeof(float))!=0||
							std::memcmp(&request.beginningMomentumKGPerM2S[axis][low],
								&request.beginningMomentumKGPerM2S[axis][high],sizeof(float))!=0 )
							return Fail(error,"production frozen-force Metal periodic seam differs");
					}
				}
				offset+=faceCounts[axis];
			}
			ForceContext& context=Context(FireRunConfig::Or(request.runConfig));if( !context.Valid() ) return Fail(error,context.error.c_str());
			@autoreleasepool {
				const std::size_t cellBytes=cells*sizeof(float),faceBytes=faces*sizeof(float);
				ForceParameters p={static_cast<std::uint32_t>(shape.nx),static_cast<std::uint32_t>(shape.ny),
					static_cast<std::uint32_t>(shape.nz),0u,shape.cellWidthM,request.timeStepS,
					request.ambientDensityKGPerM3,request.vremanCoefficient,
					{request.gravityMPerS2[0],request.gravityMPerS2[1],request.gravityMPerS2[2]},0.0f,
					{}, {0u,static_cast<std::uint32_t>(faceCounts[0]),
						static_cast<std::uint32_t>(faceCounts[0]+faceCounts[1])},
					static_cast<std::uint32_t>(faces),static_cast<std::uint32_t>(shape.sideWallMinZ),0u};
				for( unsigned int side=0u;side<6u;++side ) p.boundary[side]=request.boundary[side];
				id<MTLBuffer> rho=[context.device newBufferWithBytes:request.cellGasDensityKGPerM3.data()
					length:cellBytes options:MTLResourceStorageModeShared];
				id<MTLBuffer> nu=[context.device newBufferWithBytes:request.molecularKinematicViscosityM2PerS.data()
					length:cellBytes options:MTLResourceStorageModeShared];
				id<MTLBuffer> faceRho=[context.device newBufferWithBytes:packedDensity.data()
					length:faceBytes options:MTLResourceStorageModeShared];
				id<MTLBuffer> momentum=[context.device newBufferWithBytes:packedMomentum.data()
					length:faceBytes options:MTLResourceStorageModeShared];
				id<MTLBuffer> faceVelocity=[context.device newBufferWithLength:faceBytes
					options:MTLResourceStorageModePrivate];
				id<MTLBuffer> cellVelocity=[context.device newBufferWithLength:3u*cellBytes
					options:MTLResourceStorageModePrivate];
				id<MTLBuffer> stress=[context.device newBufferWithLength:9u*cellBytes
					options:MTLResourceStorageModePrivate];
				id<MTLBuffer> eddy=[context.device newBufferWithLength:cellBytes
					options:MTLResourceStorageModeShared];
				id<MTLBuffer> mu=[context.device newBufferWithLength:cellBytes
					options:MTLResourceStorageModeShared];
				id<MTLBuffer> viscous=[context.device newBufferWithLength:faceBytes
					options:MTLResourceStorageModeShared];
				id<MTLBuffer> gravity=[context.device newBufferWithLength:faceBytes
					options:MTLResourceStorageModeShared];
				id<MTLBuffer> parameters=[context.device newBufferWithBytes:&p length:sizeof(p)
					options:MTLResourceStorageModeShared];
				if( InjectedFailure(request,"buffer") ) faceVelocity=nil;
				if( !rho||!nu||!faceRho||!momentum||!faceVelocity||!cellVelocity||!stress||
					!eddy||!mu||!viscous||!gravity||!parameters )
					return Fail(error,"production frozen-force Metal buffer allocation failed");
				std::uint64_t actual=(4u*cells+6u*faces)*sizeof(float);
				const id<MTLBuffer> buffers[]={rho,nu,faceRho,momentum,faceVelocity,cellVelocity,
					stress,eddy,mu,viscous,gravity,parameters};
				static_assert(sizeof(buffers)/sizeof(buffers[0])==12u,
					"force Metal actual-allocation certificate binds every live buffer");
				for( id<MTLBuffer> buffer : buffers ) {
					const std::uint64_t allocated=[buffer allocatedSize];
					if( actual>std::numeric_limits<std::uint64_t>::max()-allocated )
						return Fail(error,"production frozen-force Metal allocation overflowed");
					actual+=allocated;
				}
				if( actual>certifiedBytes||actual>(UINT64_C(1)<<31u) )
					return Fail(error,"production frozen-force Metal actual allocation exceeds certificate");
				id<MTLCommandBuffer> command=InjectedFailure(request,"command-allocation")?
					nil:[context.queue commandBuffer];
				if( !command ) return Fail(error,"production frozen-force Metal command allocation failed");
				auto encode=[&](id<MTLComputePipelineState> pipeline,
					const id<MTLBuffer>* bound,std::size_t boundCount,std::size_t count) -> bool {
					id<MTLComputeCommandEncoder> encoder=InjectedFailure(request,"encoder")?
						nil:[command computeCommandEncoder];if( !encoder ) return false;
					for( std::size_t i=0u;i<boundCount;++i ) [encoder setBuffer:bound[i] offset:0 atIndex:i];
					Dispatch(encoder,pipeline,count);[encoder endEncoding];return true;
				};
				const id<MTLBuffer> setupBuffers[]={faceRho,momentum,faceVelocity,parameters,faceRho};
				const id<MTLBuffer> cellBuffers[]={faceVelocity,cellVelocity,parameters};
				const id<MTLBuffer> stressBuffers[]={cellVelocity,rho,nu,eddy,mu,stress,parameters,faceVelocity,faceRho};
				const id<MTLBuffer> forceBuffers[]={faceRho,stress,viscous,gravity,parameters,faceRho,faceVelocity,mu};
				if( !encode(context.setupFace,setupBuffers,5u,faces)||
					!encode(context.cellVelocity,cellBuffers,3u,cells)||
					!encode(context.stress,stressBuffers,9u,cells)||
					!encode(context.faceForce,forceBuffers,8u,faces) )
					return Fail(error,"production frozen-force Metal encoder allocation failed");
				[command commit];[command waitUntilCompleted];
				if( InjectedFailure(request,"command")||[command status]!=MTLCommandBufferStatusCompleted ) {
					const std::string detail=MetalError("production frozen-force Metal command failed",[command error]);
					return Fail(error,detail.c_str());
				}
				FireProductionFrozenForceResult computed;
				const float* eddyValues=static_cast<const float*>([eddy contents]);
				const float* muValues=static_cast<const float*>([mu contents]);
				const float* viscousValues=static_cast<const float*>([viscous contents]);
				const float* gravityValues=static_cast<const float*>([gravity contents]);
				computed.eddyKinematicViscosityM2PerS.assign(eddyValues,eddyValues+cells);
				computed.effectiveDynamicViscosityPaS.assign(muValues,muValues+cells);
				offset=0u;for( unsigned int axis=0u;axis<3u;++axis ) {
					computed.beginningViscousMomentumRateKGPerM2S2[axis].assign(
						viscousValues+offset,viscousValues+offset+faceCounts[axis]);
					computed.gravityMomentumIncrementKGPerM2S[axis].assign(
						gravityValues+offset,gravityValues+offset+faceCounts[axis]);offset+=faceCounts[axis];
				}
				PublishDirectGravityRates(request,computed);
				if( !AllFinite(computed.eddyKinematicViscosityM2PerS)||
					!AllFinite(computed.effectiveDynamicViscosityPaS) )
					return Fail(error,"production frozen-force Metal output is nonfinite");
				for( unsigned int axis=0u;axis<3u;++axis ) if( !AllFinite(
					computed.beginningViscousMomentumRateKGPerM2S2[axis])||!AllFinite(
					computed.gravityMomentumRateKGPerM2S2[axis])||!AllFinite(
					computed.gravityMomentumIncrementKGPerM2S[axis]) )
					return Fail(error,"production frozen-force Metal output is nonfinite");
				if( InjectedFailure(request,"output")&&
					!computed.beginningViscousMomentumRateKGPerM2S2[0].empty() )
					computed.beginningViscousMomentumRateKGPerM2S2[0][0]=
						std::numeric_limits<float>::quiet_NaN();
				if( !AllFinite(computed.beginningViscousMomentumRateKGPerM2S2[0]) )
					return Fail(error,"production frozen-force Metal output is nonfinite");
				deviceElapsedMS=([command GPUEndTime]-[command GPUStartTime])*1000.0;
				if( !std::isfinite(deviceElapsedMS) ) return Fail(error,
					"production frozen-force Metal timing is nonfinite");
				result=std::move(computed);
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionFrozenForceResult();deviceElapsedMS=0.0;
			return Fail(error,"production frozen-force Metal allocation failed");
		}
	}

	// --- Resident and comparator nonpressure momentum RHS evaluators ---

	// Encodes the 5-kernel stage RHS (buoyancy + Vreman stress + phase source)
	// directly onto caller-owned Private buffers with dt=1.0f (pure rates).
	bool EvaluateFireProductionNonpressureMomentumRHSMetalResident(
		const FireProductionMetalNonpressureMomentumRHSResidentInput& input,
		FireProductionMetalNonpressureMomentumRHSResidentResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionMetalNonpressureMomentumRHSResidentResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		try {
			const FireProductionProjectionShape& shape=input.shape;
			if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
				!std::isfinite(shape.cellWidthM)||!(input.ambientDensityKGPerM3>0.0f)||
				!std::isfinite(input.ambientDensityKGPerM3)||!(input.vremanCoefficient>=0.0f)||
				!std::isfinite(input.vremanCoefficient)||!input.commandBuffer ) return Fail(error,
					"production resident nonpressure momentum scalar is invalid");
			for( const float gravity : input.gravityMPerS2 ) if( !std::isfinite(gravity) )
				return Fail(error,"production resident nonpressure momentum gravity is nonfinite");
			for( unsigned int axis=0u;axis<3u;++axis ) if(
				input.boundary[2u*axis]<FireProductionProjectionPeriodic||
				input.boundary[2u*axis]>FireProductionProjectionWall||
				input.boundary[2u*axis+1u]<FireProductionProjectionPeriodic||
				input.boundary[2u*axis+1u]>FireProductionProjectionWall||
				((input.boundary[2u*axis]==FireProductionProjectionPeriodic)!=
				 (input.boundary[2u*axis+1u]==FireProductionProjectionPeriodic)) ) return Fail(error,
					"production resident nonpressure momentum boundary is invalid");
			const std::size_t cells=shape.CellCount(),cellBytes=cells*sizeof(float);
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(shape,certifiedBytes,
				input.bottomFuelMask!=nil)||
				certifiedBytes>(UINT64_C(1)<<31u) ) return Fail(error,
					"production resident nonpressure momentum working set exceeds two GiB");
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				faceCounts[axis]=FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];
			}
			const std::size_t faceBytes=faces*sizeof(float);
			const id<MTLBuffer> inputs[]={input.cellGasDensityKGPerM3,
				input.molecularKinematicViscosityM2PerS,input.cellGasPhaseSourceRateKGPerM3S,
				input.packedFaceDensityKGPerM3,input.packedMomentumKGPerM2S};
			const std::size_t inputBytes[]={cellBytes,cellBytes,cellBytes,faceBytes,faceBytes};
			ForceContext& context=Context(FireRunConfig::Or(input.runConfig));
			if( !context.Valid() ) return Fail(error,context.error.c_str());
			id<MTLCommandQueue> callerQueue=[input.commandBuffer commandQueue];
			if(input.bottomFuelMask&&(input.boundary[4]!=FireProductionProjectionWall||
				[input.bottomFuelMask storageMode]!=MTLStorageModePrivate||
				[input.bottomFuelMask device]!=context.device||
				[input.bottomFuelMask length]!=shape.nx*shape.ny))return Fail(error,
					"production resident nonpressure momentum burner buffer is invalid");
			if(!callerQueue||[callerQueue device]!=context.device)return Fail(error,
				"production resident nonpressure momentum command device is invalid");
			for( std::size_t index=0u;index<5u;++index ) if( !inputs[index]||
				[inputs[index] storageMode]!=MTLStorageModePrivate||
				[inputs[index] device]!=context.device||
				[inputs[index] length]<inputBytes[index] ) return Fail(error,
					"production resident nonpressure momentum input buffer is invalid");
			@autoreleasepool {
				auto privateBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];};
				FireProductionMetalNonpressureMomentumRHSResidentResult computed;
				computed.faceVelocityMPerS=privateBuffer(faceBytes);
				computed.cellVelocityMPerS=privateBuffer(3u*cellBytes);
				computed.stressTensorPa=privateBuffer(9u*cellBytes);
				computed.eddyKinematicViscosityM2PerS=privateBuffer(cellBytes);
				computed.effectiveDynamicViscosityPaS=privateBuffer(cellBytes);
				computed.stressMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				computed.buoyancyMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				computed.phaseSourceMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				computed.combinedMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				const id<MTLBuffer> outputs[]={computed.faceVelocityMPerS,computed.cellVelocityMPerS,
					computed.stressTensorPa,computed.eddyKinematicViscosityM2PerS,
					computed.effectiveDynamicViscosityPaS,computed.stressMomentumRateKGPerM2S2,
					computed.buoyancyMomentumRateKGPerM2S2,
					computed.phaseSourceMomentumRateKGPerM2S2,
					computed.combinedMomentumRateKGPerM2S2};
				std::uint64_t actual=0u;
				for( id<MTLBuffer> buffer : outputs ) {
					if( !buffer||[buffer storageMode]!=MTLStorageModePrivate ) return Fail(error,
						"production resident nonpressure momentum output allocation failed");
					const std::uint64_t allocation=[buffer allocatedSize];
					if( actual>std::numeric_limits<std::uint64_t>::max()-allocation ) return Fail(error,
						"production resident nonpressure momentum allocation overflowed");
					actual+=allocation;
				}
				ForceParameters p={static_cast<std::uint32_t>(shape.nx),
					static_cast<std::uint32_t>(shape.ny),static_cast<std::uint32_t>(shape.nz),0u,
					shape.cellWidthM,1.0f,input.ambientDensityKGPerM3,input.vremanCoefficient,
					{input.gravityMPerS2[0],input.gravityMPerS2[1],input.gravityMPerS2[2]},0.0f,{},
					{0u,static_cast<std::uint32_t>(faceCounts[0]),
						static_cast<std::uint32_t>(faceCounts[0]+faceCounts[1])},
					static_cast<std::uint32_t>(faces),static_cast<std::uint32_t>(shape.sideWallMinZ),0u};
				for( unsigned int side=0u;side<6u;++side ) p.boundary[side]=input.boundary[side];
				p.burnerFaces=input.bottomFuelMask?static_cast<std::uint32_t>(shape.nx*shape.ny):0u;
				id<MTLBuffer> parameters=[context.device newBufferWithBytes:&p length:sizeof(p)
					options:MTLResourceStorageModeShared];
				if( !parameters ) return Fail(error,
					"production resident nonpressure momentum parameter allocation failed");
				computed.parameterBuffer=parameters;
				const std::uint64_t parameterAllocation=[parameters allocatedSize];
				if( actual>std::numeric_limits<std::uint64_t>::max()-parameterAllocation )
					return Fail(error,
						"production resident nonpressure momentum allocation overflowed");
				actual+=parameterAllocation;
				auto encode=[&](id<MTLComputePipelineState> pipeline,
					const id<MTLBuffer>* bound,std::size_t count,std::size_t threads) -> bool {
					id<MTLComputeCommandEncoder> encoder=[input.commandBuffer computeCommandEncoder];
					if( !encoder ) return false;
					for( std::size_t index=0u;index<count;++index )
						[encoder setBuffer:bound[index] offset:0 atIndex:index];
					Dispatch(encoder,pipeline,threads);[encoder endEncoding];return true;};
				id<MTLBuffer> burner=input.bottomFuelMask?input.bottomFuelMask:input.packedFaceDensityKGPerM3;
				const id<MTLBuffer> setupBuffers[]={input.packedFaceDensityKGPerM3,
					input.packedMomentumKGPerM2S,computed.faceVelocityMPerS,parameters,burner};
				const id<MTLBuffer> cellBuffers[]={computed.faceVelocityMPerS,
					computed.cellVelocityMPerS,parameters};
				const id<MTLBuffer> stressBuffers[]={computed.cellVelocityMPerS,
					input.cellGasDensityKGPerM3,input.molecularKinematicViscosityM2PerS,
					computed.eddyKinematicViscosityM2PerS,computed.effectiveDynamicViscosityPaS,
					computed.stressTensorPa,parameters,computed.faceVelocityMPerS,burner};
				const id<MTLBuffer> forceBuffers[]={input.packedFaceDensityKGPerM3,
					computed.stressTensorPa,computed.stressMomentumRateKGPerM2S2,
					computed.buoyancyMomentumRateKGPerM2S2,parameters,burner,
					computed.faceVelocityMPerS,computed.effectiveDynamicViscosityPaS};
				const id<MTLBuffer> phaseBuffers[]={input.cellGasPhaseSourceRateKGPerM3S,
					computed.faceVelocityMPerS,computed.stressMomentumRateKGPerM2S2,
					computed.buoyancyMomentumRateKGPerM2S2,
					computed.phaseSourceMomentumRateKGPerM2S2,
					computed.combinedMomentumRateKGPerM2S2,parameters,burner};
				if( !encode(context.setupFace,setupBuffers,5u,faces)||
					!encode(context.cellVelocity,cellBuffers,3u,cells)||
					!encode(context.stress,stressBuffers,9u,cells)||
					!encode(context.faceForce,forceBuffers,8u,faces)||
					!encode(context.phaseSource,phaseBuffers,8u,faces) ) return Fail(error,
						"production resident nonpressure momentum encoder failed");
				computed.privateAllocationBytes=actual;result=computed;
				diagnostics.commandCommitCount=0u;
				diagnostics.interstageFullGridTransferCount=0u;
				diagnostics.terminalStagingCount=0u;
				diagnostics.certifiedWorkingSetBytes=certifiedBytes;
				diagnostics.actualMetalAllocationBytes=actual;
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionMetalNonpressureMomentumRHSResidentResult();
			diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
			return Fail(error,"production resident nonpressure momentum allocation failed");
		}
	}

	static bool EvaluateNonpressureMomentumMetalComparator(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error,FireProductionForceVelocityTrace* velocityTrace )
	{
		result=FireProductionNonpressureMomentumRHSResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		if(velocityTrace)*velocityTrace=FireProductionForceVelocityTrace();
		try {
			if( !ValidateFireProductionFrozenForceRequest(request.force,error) ) return false;
			const FireProductionProjectionShape& shape=request.force.shape;
			const std::size_t cells=shape.CellCount();
			if(!request.bottomFuelMask.empty()){
				if(request.bottomFuelMask.size()!=shape.nx*shape.ny||
					request.force.boundary[4]!=FireProductionProjectionWall)return Fail(error,
						"production nonpressure momentum Metal burner shape or bed is invalid");
				for(const unsigned char value:request.bottomFuelMask)if(value>1u)return Fail(error,
					"production nonpressure momentum Metal burner mask is nonbinary");
			}
			if( request.cellGasPhaseSourceRateKGPerM3S.size()!=cells )
				return Fail(error,"production nonpressure momentum Metal phase-source shape is invalid");
			for( const float value : request.cellGasPhaseSourceRateKGPerM3S )
				if( !std::isfinite(value) ) return Fail(error,
					"production nonpressure momentum Metal phase-source rate is nonfinite");
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(shape,certifiedBytes,
				!request.bottomFuelMask.empty())||
				certifiedBytes>(UINT64_C(1)<<31u) ) return Fail(error,
					"production nonpressure momentum Metal working set exceeds two GiB");
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				faceCounts[axis]=FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];
			}
			const std::uint64_t traceHostBytes=(faces+72u*cells)*sizeof(float);
			const std::uint64_t traceQuantum=UINT64_C(16384);
			const std::uint64_t tracePrivateBudget=
				((102u*cells*sizeof(float)+traceQuantum-1u)/traceQuantum)*traceQuantum;
			const std::uint64_t traceStagingBudget=
				((traceHostBytes+traceQuantum-1u)/traceQuantum)*traceQuantum;
			if(velocityTrace&&traceHostBytes+traceStagingBudget+tracePrivateBudget>(UINT64_C(1)<<31u)-certifiedBytes)
				return Fail(error,"force velocity trace host and device working set exceeds two GiB");
			std::vector<float> packedDensity(faces),packedMomentum(faces);
			std::size_t offset=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				std::copy(request.force.faceDensityKGPerM3[axis].begin(),
					request.force.faceDensityKGPerM3[axis].end(),packedDensity.begin()+offset);
				std::copy(request.force.beginningMomentumKGPerM2S[axis].begin(),
					request.force.beginningMomentumKGPerM2S[axis].end(),packedMomentum.begin()+offset);
				offset+=faceCounts[axis];
			}
			ForceContext& context=Context(FireRunConfig::Or(request.force.runConfig));if( !context.Valid() ) return Fail(error,context.error.c_str());
			@autoreleasepool {
				const std::size_t cellBytes=cells*sizeof(float),faceBytes=faces*sizeof(float);
				auto sharedBytes=[&](const void* source,std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithBytes:source length:bytes
						options:MTLResourceStorageModeShared];};
				auto sharedBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];};
				auto privateBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];};
				id<MTLBuffer> rhoUpload=sharedBytes(request.force.cellGasDensityKGPerM3.data(),cellBytes);
				id<MTLBuffer> nuUpload=sharedBytes(
					request.force.molecularKinematicViscosityM2PerS.data(),cellBytes);
				id<MTLBuffer> sourceUpload=sharedBytes(
					request.cellGasPhaseSourceRateKGPerM3S.data(),cellBytes);
				id<MTLBuffer> faceRhoUpload=sharedBytes(packedDensity.data(),faceBytes);
				id<MTLBuffer> momentumUpload=sharedBytes(packedMomentum.data(),faceBytes);
				id<MTLBuffer> rho=privateBuffer(cellBytes),nu=privateBuffer(cellBytes);
				id<MTLBuffer> source=privateBuffer(cellBytes),faceRho=privateBuffer(faceBytes);
				id<MTLBuffer> momentum=privateBuffer(faceBytes);
				const std::size_t burnerBytes=request.bottomFuelMask.size();
				id<MTLBuffer> burner=burnerBytes?privateBuffer(burnerBytes):nil;
				id<MTLBuffer> burnerUpload=burnerBytes?
					sharedBytes(request.bottomFuelMask.data(),burnerBytes):nil;
				if(burnerBytes&&(!burner||!burnerUpload))return Fail(error,
					"production nonpressure momentum Metal burner allocation failed");
				id<MTLBuffer> stageEddy=sharedBuffer(cellBytes),stageMu=sharedBuffer(cellBytes);
				id<MTLBuffer> stageViscous=sharedBuffer(faceBytes),stageGravity=sharedBuffer(faceBytes);
				id<MTLBuffer> stagePhase=sharedBuffer(faceBytes),stageCombined=sharedBuffer(faceBytes);
				const id<MTLBuffer> buffers[]={rhoUpload,nuUpload,sourceUpload,faceRhoUpload,
					momentumUpload,rho,nu,source,faceRho,momentum,stageEddy,stageMu,stageViscous,
					stageGravity,stagePhase,stageCombined};
				std::uint64_t actual=0u;
				for( id<MTLBuffer> buffer : buffers ) {
					if( !buffer ) return Fail(error,
						"production nonpressure momentum Metal buffer allocation failed");
					const std::uint64_t allocation=[buffer allocatedSize];
					if( actual>std::numeric_limits<std::uint64_t>::max()-allocation ) return Fail(error,
						"production nonpressure momentum Metal allocation overflowed");
					actual+=allocation;
				}
				if(burnerBytes)for(id<MTLBuffer> buffer:{burner,burnerUpload}){
					const std::uint64_t allocation=[buffer allocatedSize];
					if(actual>std::numeric_limits<std::uint64_t>::max()-allocation)return Fail(error,
						"production nonpressure momentum Metal burner allocation overflowed");
					actual+=allocation;
				}
				if( actual>certifiedBytes ) return Fail(error,
					"production nonpressure momentum Metal allocation exceeds certificate");
				id<MTLCommandBuffer> command=[context.queue commandBufferWithUnretainedReferences];
				if( !command ) return Fail(error,
					"production nonpressure momentum Metal command allocation failed");
				id<MTLBlitCommandEncoder> upload=[command blitCommandEncoder];
				if( !upload ) return Fail(error,
					"production nonpressure momentum Metal upload encoder failed");
				const id<MTLBuffer> uploadSource[]={rhoUpload,nuUpload,sourceUpload,
					faceRhoUpload,momentumUpload};
				const id<MTLBuffer> uploadTarget[]={rho,nu,source,faceRho,momentum};
				const std::size_t uploadSize[]={cellBytes,cellBytes,cellBytes,faceBytes,faceBytes};
				{
					ResidentForceTransferScope transferScope(ResidentForceUploadTransfer);
					for( std::size_t index=0u;index<5u;++index ) CopyResidentForceBuffer(upload,
						uploadSource[index],0u,uploadTarget[index],0u,uploadSize[index]);
					if(burnerBytes)CopyResidentForceBuffer(upload,burnerUpload,0u,burner,0u,burnerBytes);
				}
				[upload endEncoding];
				FireProductionMetalNonpressureMomentumRHSResidentInput residentInput;
				residentInput.shape=shape;
				residentInput.ambientDensityKGPerM3=request.force.ambientDensityKGPerM3;
				residentInput.vremanCoefficient=request.force.vremanCoefficient;
				residentInput.gravityMPerS2=request.force.gravityMPerS2;
				residentInput.boundary=request.force.boundary;residentInput.commandBuffer=command;
				residentInput.cellGasDensityKGPerM3=rho;
				residentInput.molecularKinematicViscosityM2PerS=nu;
				residentInput.cellGasPhaseSourceRateKGPerM3S=source;
				residentInput.packedFaceDensityKGPerM3=faceRho;
				residentInput.packedMomentumKGPerM2S=momentum;
				residentInput.bottomFuelMask=burner;
				FireProductionMetalNonpressureMomentumRHSResidentResult residentResult;
				FireProductionNonpressureMomentumRHSMetalDiagnostics residentDiagnostics;
				if( !EvaluateFireProductionNonpressureMomentumRHSMetalResident(residentInput,
					residentResult,residentDiagnostics,error) ) return false;
				if( residentDiagnostics.commandCommitCount!=0u||
					residentDiagnostics.interstageFullGridTransferCount!=0u||
					residentDiagnostics.terminalStagingCount!=0u ) return Fail(error,
						"production resident nonpressure momentum transfer audit failed");
				if( actual>std::numeric_limits<std::uint64_t>::max()-
					residentDiagnostics.actualMetalAllocationBytes ) return Fail(error,
						"production nonpressure momentum Metal allocation overflowed");
				actual+=residentDiagnostics.actualMetalAllocationBytes;
				if( actual>certifiedBytes ) return Fail(error,
					"production nonpressure momentum Metal allocation exceeds certificate");
				// Only this qualification entry point runs the isolated diagnostic
				// clone and terminal copies. Resident execution is untouched.
				FireProductionForceVelocityTrace capturedVelocity;
				id<MTLBuffer> velocityStaging=nil;
				// The command has unretained references: keep diagnostic GPU objects
				// alive through waitUntilCompleted, not merely their last encode use.
				__attribute__((objc_precise_lifetime)) id<MTLBuffer> stressTrace=nil;
				__attribute__((objc_precise_lifetime)) id<MTLComputePipelineState> tracePipeline=nil;
				__attribute__((objc_precise_lifetime)) id<MTLComputePipelineState> preciseTracePipeline=nil;
				__attribute__((objc_precise_lifetime)) id<MTLComputePipelineState> legacyTracePipeline=nil;
				if(velocityTrace){const std::size_t bytes=faceBytes+72u*cellBytes;
					velocityStaging=sharedBuffer(bytes);
					stressTrace=privateBuffer(102u*cellBytes);
					if(!velocityStaging||!stressTrace)return Fail(error,"force velocity trace allocation failed");
					capturedVelocity.additionalMetalAllocationBytes=[velocityStaging allocatedSize]+[stressTrace allocatedSize];
					if(capturedVelocity.additionalMetalAllocationBytes>
						(UINT64_C(1)<<31u)-certifiedBytes-traceHostBytes)
						return Fail(error,"force velocity trace allocated peak exceeds two GiB");
					tracePipeline=StressTracePipeline(context,0u,error);
					if(!tracePipeline)return false;
					preciseTracePipeline=StressTracePipeline(context,1u,error);
					if(!preciseTracePipeline)return false;
					legacyTracePipeline=StressTracePipeline(context,2u,error);
					if(!legacyTracePipeline)return false;
					const id<MTLBuffer> bound[]={residentResult.cellVelocityMPerS,rho,nu,
						stressTrace,stressTrace,stressTrace,residentResult.parameterBuffer,
						residentResult.faceVelocityMPerS,burner?burner:faceRho,stressTrace};
					for(unsigned int mode=0u;mode<3u;++mode){const NSUInteger base=mode*34u*cellBytes;
						const NSUInteger offsets[]={0u,0u,0u,base,base+cellBytes,base+2u*cellBytes,0u,0u,0u,base+11u*cellBytes};
						id<MTLComputeCommandEncoder> encoder=[command computeCommandEncoder];
						if(!encoder)return Fail(error,"force stress trace encoder failed");
						for(NSUInteger index=0u;index<10u;++index)[encoder setBuffer:bound[index] offset:offsets[index] atIndex:index];
						Dispatch(encoder,mode==0u?tracePipeline:(mode==1u?preciseTracePipeline:legacyTracePipeline),cells);[encoder endEncoding];}}
				id<MTLBlitCommandEncoder> staging=[command blitCommandEncoder];
				if( !staging ) return Fail(error,
					"production nonpressure momentum Metal staging encoder failed");
				const id<MTLBuffer> stageSource[]={residentResult.eddyKinematicViscosityM2PerS,
					residentResult.effectiveDynamicViscosityPaS,
					residentResult.stressMomentumRateKGPerM2S2,
					residentResult.buoyancyMomentumRateKGPerM2S2,
					residentResult.phaseSourceMomentumRateKGPerM2S2,
					residentResult.combinedMomentumRateKGPerM2S2};
				const id<MTLBuffer> stageTarget[]={stageEddy,stageMu,stageViscous,stageGravity,
					stagePhase,stageCombined};
				const std::size_t stageSize[]={cellBytes,cellBytes,faceBytes,faceBytes,faceBytes,faceBytes};
				{
					ResidentForceTransferScope transferScope(ResidentForceTerminalTransfer);
					for( std::size_t index=0u;index<6u;++index ) CopyResidentForceBuffer(staging,
						stageSource[index],0u,stageTarget[index],0u,stageSize[index]);
					if(velocityTrace){
						CopyResidentForceBuffer(staging,residentResult.faceVelocityMPerS,0u,
							velocityStaging,0u,faceBytes);
						CopyResidentForceBuffer(staging,residentResult.cellVelocityMPerS,0u,
							velocityStaging,faceBytes,3u*cellBytes);
						CopyResidentForceBuffer(staging,stressTrace,11u*cellBytes,
							velocityStaging,faceBytes+3u*cellBytes,23u*cellBytes);
						CopyResidentForceBuffer(staging,stressTrace,45u*cellBytes,
							velocityStaging,faceBytes+26u*cellBytes,23u*cellBytes);
						CopyResidentForceBuffer(staging,stressTrace,79u*cellBytes,
							velocityStaging,faceBytes+49u*cellBytes,23u*cellBytes);}
				}
				[staging endEncoding];[command commit];[command waitUntilCompleted];
				if( [command status]!=MTLCommandBufferStatusCompleted ) {
					const std::string detail=MetalError(
						"production nonpressure momentum Metal command failed",[command error]);
					return Fail(error,detail.c_str());
				}
				FireProductionNonpressureMomentumRHSResult computed;
				const float* eddyValues=static_cast<const float*>([stageEddy contents]);
				const float* muValues=static_cast<const float*>([stageMu contents]);
				const float* viscousValues=static_cast<const float*>([stageViscous contents]);
				const float* gravityValues=static_cast<const float*>([stageGravity contents]);
				const float* phaseValues=static_cast<const float*>([stagePhase contents]);
				const float* combinedValues=static_cast<const float*>([stageCombined contents]);
				computed.eddyKinematicViscosityM2PerS.assign(eddyValues,eddyValues+cells);
				computed.effectiveDynamicViscosityPaS.assign(muValues,muValues+cells);
				if(velocityTrace){const float* values=static_cast<const float*>([velocityStaging contents]);
					capturedVelocity.packedFaceVelocityMPerS.assign(values,values+faces);
					capturedVelocity.componentMajorCellVelocityMPerS.assign(values+faces,values+faces+3u*cells);
					capturedVelocity.stressArithmetic.assign(values+faces+3u*cells,values+faces+26u*cells);
					capturedVelocity.preciseStressArithmetic.assign(values+faces+26u*cells,values+faces+49u*cells);
					capturedVelocity.legacyStressArithmetic.assign(values+faces+49u*cells,values+faces+72u*cells);
					if(!AllFinite(capturedVelocity.packedFaceVelocityMPerS)||
						!AllFinite(capturedVelocity.componentMajorCellVelocityMPerS)||!AllFinite(capturedVelocity.stressArithmetic)||
						!AllFinite(capturedVelocity.preciseStressArithmetic)||!AllFinite(capturedVelocity.legacyStressArithmetic))
						return Fail(error,"force velocity trace is nonfinite");
					if(std::memcmp(capturedVelocity.stressArithmetic.data()+22u*cells,eddyValues,cellBytes)!=0)
						return Fail(error,"force stress instrumentation changed eddy output");}
				offset=0u;
				for( unsigned int axis=0u;axis<3u;++axis ) {
					computed.stressMomentumRateKGPerM2S2[axis].assign(viscousValues+offset,
						viscousValues+offset+faceCounts[axis]);
					computed.buoyancyMomentumRateKGPerM2S2[axis].assign(gravityValues+offset,
						gravityValues+offset+faceCounts[axis]);
					computed.phaseSourceMomentumRateKGPerM2S2[axis].assign(phaseValues+offset,
						phaseValues+offset+faceCounts[axis]);
					computed.combinedMomentumRateKGPerM2S2[axis].assign(combinedValues+offset,
						combinedValues+offset+faceCounts[axis]);offset+=faceCounts[axis];
				}
				if( !AllFinite(computed.eddyKinematicViscosityM2PerS)||
					!AllFinite(computed.effectiveDynamicViscosityPaS) ) return Fail(error,
						"production nonpressure momentum Metal output is nonfinite");
				for( unsigned int axis=0u;axis<3u;++axis ) if(
					!AllFinite(computed.stressMomentumRateKGPerM2S2[axis])||
					!AllFinite(computed.buoyancyMomentumRateKGPerM2S2[axis])||
					!AllFinite(computed.phaseSourceMomentumRateKGPerM2S2[axis])||
					!AllFinite(computed.combinedMomentumRateKGPerM2S2[axis]) ) return Fail(error,
						"production nonpressure momentum Metal output is nonfinite");
				diagnostics.commandCommitCount=1u;
				diagnostics.interstageFullGridTransferCount=0u;
				diagnostics.terminalStagingCount=1u;
				diagnostics.certifiedWorkingSetBytes=certifiedBytes;
				diagnostics.actualMetalAllocationBytes=actual;
				diagnostics.deviceElapsedMS=([command GPUEndTime]-[command GPUStartTime])*1000.0;
				if( !std::isfinite(diagnostics.deviceElapsedMS)||diagnostics.deviceElapsedMS<0.0 )
					return Fail(error,"production nonpressure momentum Metal timing is nonfinite");
				result=std::move(computed);
				if(velocityTrace)*velocityTrace=std::move(capturedVelocity);
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionNonpressureMomentumRHSResult();
			diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
			return Fail(error,"production nonpressure momentum Metal allocation failed");
		}
	}

	bool EvaluateFireProductionNonpressureMomentumRHSMetal(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,std::string* error)
	{return EvaluateNonpressureMomentumMetalComparator(request,result,diagnostics,error,nullptr);}

	bool EvaluateFireProductionNonpressureMomentumRHSMetalWithVelocityTrace(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		FireProductionForceVelocityTrace& trace,std::string* error)
	{
		// The trace clones the legacy stress kernel, so it cannot observe the r271 stencil.
		if( Context(FireRunConfig::Or(request.force.runConfig)).compactViscousStencil )
			return Fail(error,"production force velocity trace has no compact viscous stencil clone");
		return EvaluateNonpressureMomentumMetalComparator(request,result,diagnostics,error,&trace);
	}

	// --- Resident explicit viscous substepping + gravity (+ optional P2 projection) ---

	// Two-command resident advance: (1) upload + preflight Vreman mu & outward
	// max(mu)*max(1/rho)/dx^2 Lambda reduction, (2) host substep schedule selection
	// (1..8 substeps), (3) Private viscous substep loop + gravity (+ optional
	// Private handoff to ProjectFireProductionMetalResident or terminal staging).
	bool AdvanceFireProductionFrozenForceMetalImpl(
		const FireProductionFrozenForceRequest& request,
		bool captureIntermediateStates,
		const std::vector<float>* projectionTarget,
		FireProductionResidentForceProjectionResult* composedResult,
		FireProductionMetalFrozenForceResidentState* residentState,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionFrozenForceAdvanceResult();
		diagnostics=FireProductionResidentForceDiagnostics();
		if( composedResult ) *composedResult=FireProductionResidentForceProjectionResult();
		if( residentState ) *residentState=FireProductionMetalFrozenForceResidentState();
		try {
			const char* activeFailurePhase="production resident force preflight failed";
			bool forceCompleted=false;
			struct ForceFailurePhaseGuard
			{
				std::string* error;
				const char*& phase;
				bool& completed;
				~ForceFailurePhaseGuard(){if(!completed&&error&&error->empty())*error=phase;}
			} failurePhaseGuard={error,activeFailurePhase,forceCompleted};
			auto markPhase=[&](const char* phase){activeFailurePhase=phase;
				if(error)*error=phase;};
			FireProductionResidentForceDiagnostics observed;
			FireProductionViscousSchedule selectedSchedule;
			const std::uint64_t beginningCommandCommits=residentForceCommandCommitCount;
			const std::uint64_t beginningInterstageReads=residentForceInterstageFullGridReadCount;
			const FireProductionProjectionShape& shape=request.shape;
			if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
				!std::isfinite(shape.cellWidthM)||!(request.timeStepS>0.0f)||
				!std::isfinite(request.timeStepS)||!(request.ambientDensityKGPerM3>0.0f)||
				!std::isfinite(request.ambientDensityKGPerM3)||
				!(request.vremanCoefficient>=0.0f)||!std::isfinite(request.vremanCoefficient) )
				return Fail(error,"production resident force shape or scalar is invalid");
			for( const float gravity : request.gravityMPerS2 ) if( !std::isfinite(gravity) )
				return Fail(error,"production resident force gravity is nonfinite");
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const FireProductionProjectionBoundary lower=request.boundary[2u*axis];
				const FireProductionProjectionBoundary upper=request.boundary[2u*axis+1u];
				if( lower<FireProductionProjectionPeriodic||lower>FireProductionProjectionWall||
					upper<FireProductionProjectionPeriodic||upper>FireProductionProjectionWall||
					((lower==FireProductionProjectionPeriodic)!=(upper==FireProductionProjectionPeriodic)) )
					return Fail(error,"production resident force boundary pairing is invalid");
			}
			const std::size_t cells=shape.CellCount();
			std::uint64_t combinedPreflightCertificate=0u;
			if( projectionTarget&&(!FireProductionResidentForceProjectionWorkingSetBytes(
				shape,combinedPreflightCertificate)||
				combinedPreflightCertificate>(UINT64_C(1)<<31u)) )
				return Fail(error,
					"production resident force-projection working set exceeds two GiB");
			if( projectionTarget&&(projectionTarget->size()!=cells||
				!AllFinite(*projectionTarget)) )
				return Fail(error,"production resident projection target is invalid");
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				faceCounts[axis]=FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];
			}
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionResidentForceMetalWorkingSetBytes(
				shape,captureIntermediateStates,certifiedBytes)||certifiedBytes>(UINT64_C(1)<<31u) )
				return Fail(error,"production resident force working set exceeds two GiB");
			if( projectionTarget ) {
				const std::uint64_t cellBytes=static_cast<std::uint64_t>(cells)*sizeof(float);
				const std::uint64_t allocation=(cellBytes+UINT64_C(16383))&~UINT64_C(16383);
				if( certifiedBytes>std::numeric_limits<std::uint64_t>::max()-2u*allocation )
					return Fail(error,"production resident projection target certificate overflowed");
				certifiedBytes+=2u*allocation;
			}
			if( request.cellGasDensityKGPerM3.size()!=cells||
				request.molecularKinematicViscosityM2PerS.size()!=cells )
				return Fail(error,"production resident force cell shape is invalid");
			for( std::size_t cell=0u;cell<cells;++cell ) if(
				!(request.cellGasDensityKGPerM3[cell]>0.0f)||
				!std::isfinite(request.cellGasDensityKGPerM3[cell])||
				!(request.molecularKinematicViscosityM2PerS[cell]>=0.0f)||
				!std::isfinite(request.molecularKinematicViscosityM2PerS[cell]) )
				return Fail(error,"production resident force cell state is invalid");
			std::vector<float> packedDensity(faces),packedMomentum(faces);std::size_t offset=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				if( request.faceDensityKGPerM3[axis].size()!=faceCounts[axis]||
					request.beginningMomentumKGPerM2S[axis].size()!=faceCounts[axis] )
					return Fail(error,"production resident force face shape is invalid");
				for( std::size_t face=0u;face<faceCounts[axis];++face ) {
					const float density=request.faceDensityKGPerM3[axis][face];
					const float momentum=request.beginningMomentumKGPerM2S[axis][face];
					if( !(density>0.0f)||!std::isfinite(density)||!std::isfinite(momentum) )
						return Fail(error,"production resident force face state is invalid");
					packedDensity[offset+face]=density;packedMomentum[offset+face]=momentum;
				}
				if( request.boundary[2u*axis]==FireProductionProjectionPeriodic ) {
					const std::size_t plane=faceCounts[axis]/(axis==0u?shape.nx+1u:
						(axis==1u?shape.ny+1u:shape.nz+1u));
					const std::size_t extent=axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
					for( std::size_t line=0u;line<plane;++line ) {
						const std::size_t low=axis==0u?line*(extent+1u):
							(axis==1u?(line/shape.nx)*(extent+1u)*shape.nx+line%shape.nx:line);
						const std::size_t high=axis==0u?low+extent:
							(axis==1u?low+extent*shape.nx:low+extent*shape.nx*shape.ny);
						if( std::memcmp(&request.faceDensityKGPerM3[axis][low],
							&request.faceDensityKGPerM3[axis][high],sizeof(float))!=0||
							std::memcmp(&request.beginningMomentumKGPerM2S[axis][low],
								&request.beginningMomentumKGPerM2S[axis][high],sizeof(float))!=0 )
							return Fail(error,"production resident force periodic seam differs");
					}
				}
				offset+=faceCounts[axis];
			}
			ForceContext& context=Context(FireRunConfig::Or(request.runConfig));if( !context.Valid() ) return Fail(error,context.error.c_str());
			@autoreleasepool {
				const std::size_t cellBytes=cells*sizeof(float),faceBytes=faces*sizeof(float);
				const std::size_t padded=NextPowerOfTwo(std::max(cells,faces));
				ForceParameters p={static_cast<std::uint32_t>(shape.nx),static_cast<std::uint32_t>(shape.ny),
					static_cast<std::uint32_t>(shape.nz),0u,shape.cellWidthM,request.timeStepS,
					request.ambientDensityKGPerM3,request.vremanCoefficient,
					{request.gravityMPerS2[0],request.gravityMPerS2[1],request.gravityMPerS2[2]},0.0f,
					{}, {0u,static_cast<std::uint32_t>(faceCounts[0]),
						static_cast<std::uint32_t>(faceCounts[0]+faceCounts[1])},
					static_cast<std::uint32_t>(faces),static_cast<std::uint32_t>(shape.sideWallMinZ),0u};
				for( unsigned int side=0u;side<6u;++side ) p.boundary[side]=request.boundary[side];
				std::uint64_t trackedAllocationBytes=0u,trackedAllocationCount=0u;
				auto recordAllocation=[&](id<MTLBuffer> buffer) -> id<MTLBuffer> {
					if( !buffer ) return nil;
					const std::uint64_t bytes=[buffer allocatedSize];
					if( trackedAllocationCount==std::numeric_limits<std::uint64_t>::max()||
						trackedAllocationBytes>std::numeric_limits<std::uint64_t>::max()-bytes )
						return nil;
					++trackedAllocationCount;trackedAllocationBytes+=bytes;return buffer;};
				auto sharedBytes=[&](const void* source,std::size_t bytes) -> id<MTLBuffer> {
					id<MTLBuffer> buffer=[context.device newBufferWithBytes:source length:bytes
						options:MTLResourceStorageModeShared];
					return buffer&&[buffer storageMode]==MTLStorageModeShared?
						recordAllocation(buffer):nil;};
				auto privateBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					id<MTLBuffer> buffer=[context.device newBufferWithLength:bytes
						options:MTLResourceStorageModePrivate];
					return buffer&&[buffer storageMode]==MTLStorageModePrivate?
						recordAllocation(buffer):nil;};
				auto sharedBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					id<MTLBuffer> buffer=[context.device newBufferWithLength:bytes
						options:MTLResourceStorageModeShared];
					return buffer&&[buffer storageMode]==MTLStorageModeShared?
						recordAllocation(buffer):nil;};
				id<MTLBuffer> rhoUpload=sharedBytes(request.cellGasDensityKGPerM3.data(),cellBytes);
				id<MTLBuffer> nuUpload=sharedBytes(request.molecularKinematicViscosityM2PerS.data(),cellBytes);
				id<MTLBuffer> faceRhoUpload=sharedBytes(packedDensity.data(),faceBytes);
				id<MTLBuffer> momentumUpload=sharedBytes(packedMomentum.data(),faceBytes);
				id<MTLBuffer> projectionTargetUpload=projectionTarget?
					sharedBytes(projectionTarget->data(),cellBytes):nil;
				id<MTLBuffer> rho=privateBuffer(cellBytes),nu=privateBuffer(cellBytes);
				id<MTLBuffer> faceRho=privateBuffer(faceBytes),momentum=privateBuffer(faceBytes);
				id<MTLBuffer> faceVelocity=privateBuffer(faceBytes),cellVelocity=privateBuffer(3u*cellBytes);
				id<MTLBuffer> stress=InjectedFailure(request,"resident-local-shared")?
					sharedBuffer(9u*cellBytes):privateBuffer(9u*cellBytes);
				id<MTLBuffer> eddy=privateBuffer(cellBytes);
				id<MTLBuffer> mu=privateBuffer(cellBytes),viscous=privateBuffer(faceBytes);
				id<MTLBuffer> beginningViscous=privateBuffer(faceBytes);
				id<MTLBuffer> gravity=privateBuffer(faceBytes),scratchA=privateBuffer(padded*sizeof(float));
				id<MTLBuffer> scratchB=privateBuffer(padded*sizeof(float)),maxima=privateBuffer(2u*sizeof(float));
				id<MTLBuffer> lambda=sharedBuffer(3u*sizeof(float)),parameters=sharedBytes(&p,sizeof(p));
				id<MTLBuffer> privateProjectionTarget=projectionTarget?privateBuffer(cellBytes):nil;
				id<MTLBuffer> snapshots=nil;
				const id<MTLBuffer> uploads[]={rhoUpload,nuUpload,faceRhoUpload,momentumUpload};
				const id<MTLBuffer> privateRequired[]={rho,nu,faceRho,momentum,faceVelocity,
					cellVelocity,stress,eddy,mu,viscous,beginningViscous,gravity,scratchA,scratchB,maxima};
				const id<MTLBuffer> sharedRequired[]={lambda,parameters};
				for( id<MTLBuffer> buffer : uploads ) if( !buffer||
					[buffer storageMode]!=MTLStorageModeShared )
					return Fail(error,"production resident force upload allocation failed");
				if( projectionTarget&&(!projectionTargetUpload||!privateProjectionTarget) )
					return Fail(error,"production resident projection target allocation failed");
				if( projectionTarget&&([projectionTargetUpload storageMode]!=MTLStorageModeShared||
					[privateProjectionTarget storageMode]!=MTLStorageModePrivate) )
					return Fail(error,"production resident projection target storage mode changed");
				for( id<MTLBuffer> buffer : privateRequired ) if( !buffer||
					[buffer storageMode]!=MTLStorageModePrivate )
					return Fail(error,"production resident force buffer allocation failed");
				for( id<MTLBuffer> buffer : sharedRequired ) if( !buffer||
					[buffer storageMode]!=MTLStorageModeShared )
					return Fail(error,"production resident force diagnostic storage mode changed");
				const std::uint64_t hostBytes=(4u*cells+7u*faces)*sizeof(float);
				auto allocatedSum=[&](const id<MTLBuffer>* buffers,std::size_t count,
					std::uint64_t& sum)->bool {sum=0u;for( std::size_t i=0u;i<count;++i ) {
					const std::uint64_t allocation=[buffers[i] allocatedSize];
					if( sum>std::numeric_limits<std::uint64_t>::max()-allocation ) return false;
					sum+=allocation;}return true;};
				std::uint64_t residentBytes=0u,uploadBytes=0u;
				if( !allocatedSum(privateRequired,sizeof(privateRequired)/sizeof(privateRequired[0]),
					residentBytes)||!allocatedSum(uploads,sizeof(uploads)/sizeof(uploads[0]),uploadBytes) )
					return Fail(error,"production resident force allocation overflowed");
				for( id<MTLBuffer> buffer:sharedRequired ) {
					const std::uint64_t allocation=[buffer allocatedSize];
					if( residentBytes>std::numeric_limits<std::uint64_t>::max()-allocation )
						return Fail(error,"production resident force allocation overflowed");
					residentBytes+=allocation;
				}
				if( projectionTarget ) {
					const std::uint64_t residentAllocation=[privateProjectionTarget allocatedSize];
					const std::uint64_t uploadAllocation=[projectionTargetUpload allocatedSize];
					if( residentBytes>std::numeric_limits<std::uint64_t>::max()-residentAllocation||
						uploadBytes>std::numeric_limits<std::uint64_t>::max()-uploadAllocation )
						return Fail(error,"production resident projection target allocation overflowed");
					residentBytes+=residentAllocation;uploadBytes+=uploadAllocation;
				}
				if( hostBytes>std::numeric_limits<std::uint64_t>::max()-residentBytes||
					hostBytes+residentBytes>std::numeric_limits<std::uint64_t>::max()-uploadBytes )
					return Fail(error,"production resident force allocation overflowed");
				std::uint64_t actual=hostBytes+residentBytes+uploadBytes;
				if( actual>certifiedBytes||actual>(UINT64_C(1)<<31u) )
					return Fail(error,"production resident force preflight allocation exceeds certificate");
				observed.certifiedWorkingSetBytes=certifiedBytes;
				observed.actualMetalAllocationBytes=actual;
				auto begin=[&](id<MTLCommandBuffer> command,id<MTLComputePipelineState> pipeline,
					const id<MTLBuffer>* buffers,std::size_t bufferCount,std::size_t count,
					const void* bytes=0,std::size_t byteCount=0u)->bool {
					id<MTLComputeCommandEncoder> encoder=[command computeCommandEncoder];if( !encoder ) return false;
					for( std::size_t i=0u;i<bufferCount;++i ) [encoder setBuffer:buffers[i] offset:0 atIndex:i];
					if( bytes&&byteCount ) [encoder setBytes:bytes length:byteCount atIndex:bufferCount];
					Dispatch(encoder,pipeline,count);[encoder endEncoding];return true;};
				id<MTLCommandBuffer> preflight=[context.queue commandBuffer];if( !preflight )
					return Fail(error,"production resident force preflight command allocation failed");
				id<MTLBlitCommandEncoder> upload=[preflight blitCommandEncoder];if( !upload )
					return Fail(error,"production resident force upload encoder failed");
				{
					ResidentForceTransferScope transferScope(ResidentForceUploadTransfer);
					CopyResidentForceBuffer(upload,rhoUpload,0u,rho,0u,cellBytes);
					CopyResidentForceBuffer(upload,nuUpload,0u,nu,0u,cellBytes);
					CopyResidentForceBuffer(upload,faceRhoUpload,0u,faceRho,0u,faceBytes);
					CopyResidentForceBuffer(upload,momentumUpload,0u,momentum,0u,faceBytes);
					if( projectionTarget ) CopyResidentForceBuffer(upload,projectionTargetUpload,0u,
						privateProjectionTarget,0u,cellBytes);
				}
				[upload endEncoding];
				const id<MTLBuffer> setupBuffers[]={faceRho,momentum,faceVelocity,parameters,faceRho};
				const id<MTLBuffer> cellBuffers[]={faceVelocity,cellVelocity,parameters};
				const id<MTLBuffer> stressBuffers[]={cellVelocity,rho,nu,eddy,mu,stress,parameters,faceVelocity,faceRho};
				const id<MTLBuffer> forceBuffers[]={faceRho,stress,viscous,gravity,parameters,faceRho,faceVelocity,mu};
				if( !begin(preflight,context.setupFace,setupBuffers,5u,faces)||
					!begin(preflight,context.cellVelocity,cellBuffers,3u,cells)||
					!begin(preflight,context.stress,stressBuffers,9u,cells)||
					!begin(preflight,context.faceForce,forceBuffers,8u,faces) )
					return Fail(error,"production resident force preflight encoder failed");
				const std::uint32_t beginningSlot=0u;
				const id<MTLBuffer> beginningBuffers[]={viscous,beginningViscous,parameters};
				if( !begin(preflight,context.snapshot,beginningBuffers,3u,faces,
					&beginningSlot,sizeof(beginningSlot)) )
					return Fail(error,"production resident force beginning-rate copy failed");
				auto reduce=[&](id<MTLBuffer> input,id<MTLBuffer> other,
					std::size_t count,std::uint32_t slot)->bool {
					id<MTLBuffer> source=input,target=other;std::uint32_t sourceCount=static_cast<std::uint32_t>(count);
					while( sourceCount>1u ) {const std::uint32_t targetCount=(sourceCount+1u)/2u;
						const id<MTLBuffer> pair[]={source,target};
						if( !begin(preflight,context.reduceMax,pair,2u,targetCount,&sourceCount,sizeof(sourceCount)) ) return false;
						std::swap(source,target);sourceCount=targetCount;}
					const id<MTLBuffer> store[]={source,maxima};
					return begin(preflight,context.storeMaximum,store,2u,1u,&slot,sizeof(slot));};
				const id<MTLBuffer> muPrepare[]={mu,scratchA,parameters};
				if( !begin(preflight,context.prepareMu,muPrepare,3u,padded)||!reduce(scratchA,scratchB,padded,0u) )
					return Fail(error,"production resident force viscosity reduction failed");
				const id<MTLBuffer> rhoPrepare[]={faceRho,scratchA,parameters};
				if( !begin(preflight,context.prepareInverseDensity,rhoPrepare,3u,padded)||
					!reduce(scratchA,scratchB,padded,1u) )
					return Fail(error,"production resident force density reduction failed");
				const id<MTLBuffer> lambdaBuffers[]={maxima,lambda,parameters};
				if( !begin(preflight,context.buildLambda,lambdaBuffers,3u,1u) )
					return Fail(error,"production resident force lambda encoder failed");
				CommitResidentForceCommand(preflight);[preflight waitUntilCompleted];
				if( [preflight status]!=MTLCommandBufferStatusCompleted )
					return Fail(error,"production resident force preflight command failed");
				observed.preflightDeviceElapsedMS=([preflight GPUEndTime]-[preflight GPUStartTime])*1000.0;
				observed.deviceStartTimeS=[preflight GPUStartTime];
				observed.outwardLambdaPerS=*static_cast<const float*>(ResidentForceBufferContents(
					lambda,ResidentForceScalarAccess));
				observed.scalarDiagnosticTransferCount=1u;
				rhoUpload=nil;nuUpload=nil;faceRhoUpload=nil;momentumUpload=nil;
				projectionTargetUpload=nil;
				markPhase("production resident force schedule selection failed");
				if(!(observed.outwardLambdaPerS>=0.0f)||
					!std::isfinite(observed.outwardLambdaPerS)){
					const float* diagnostic=static_cast<const float*>(ResidentForceBufferContents(
						lambda,ResidentForceScalarAccess));
					const std::string message="production resident force outward lambda is invalid: max_mu="+
						std::to_string(diagnostic[1])+" max_inverse_density="+
						std::to_string(diagnostic[2]);
					return Fail(error,message.c_str());
				}
				if(!SelectFireProductionViscousSchedule(request.timeStepS,
					observed.outwardLambdaPerS,selectedSchedule,error))return false;
				if( captureIntermediateStates ) {snapshots=InjectedFailure(request,"resident-snapshot")?
					nil:privateBuffer(8u*faceBytes);
					if( !snapshots ) return Fail(error,"production resident force snapshot allocation failed");
					const std::uint64_t snapshotBytes=[snapshots allocatedSize];
					if( hostBytes+residentBytes>std::numeric_limits<std::uint64_t>::max()-snapshotBytes )
						return Fail(error,"production resident force allocation overflowed");
					actual=std::max(actual,hostBytes+residentBytes+snapshotBytes);}
				if( actual>certifiedBytes||actual>(UINT64_C(1)<<31u) )
					return Fail(error,"production resident force advance allocation exceeds certificate");
				markPhase("production resident force advance failed");
				id<MTLCommandBuffer> advance=InjectedFailure(request,"resident-command-allocation")?
					nil:[context.queue commandBuffer];if( !advance )
					return Fail(error,"production resident force advance command allocation failed");
				for( std::uint32_t substep=0u;substep<selectedSchedule.substepCount;++substep ) {
					if( !begin(advance,context.setupFace,setupBuffers,5u,faces)||
						!begin(advance,context.cellVelocity,cellBuffers,3u,cells) )
						return Fail(error,"production resident force substep velocity encoder failed");
					const id<MTLBuffer> fixedStressBuffers[]={cellVelocity,mu,stress,parameters,faceVelocity};
					if( !begin(advance,context.fixedStress,fixedStressBuffers,5u,cells)||
						!begin(advance,context.faceForce,forceBuffers,8u,faces) )
						return Fail(error,"production resident force substep operator encoder failed");
					const id<MTLBuffer> updateBuffers[]={momentum,viscous,parameters};
					if( !begin(advance,context.updateViscous,updateBuffers,3u,faces,
						&selectedSchedule.substepTimeS,sizeof(float)) )
						return Fail(error,"production resident force substep update encoder failed");
					if( captureIntermediateStates ) {const id<MTLBuffer> snapshotBuffers[]={momentum,snapshots,parameters};
						if( !begin(advance,context.snapshot,snapshotBuffers,3u,faces,&substep,sizeof(substep)) )
							return Fail(error,"production resident force snapshot encoder failed");}
				}
				const id<MTLBuffer> gravityBuffers[]={momentum,gravity,parameters};
				if( !begin(advance,context.addGravity,gravityBuffers,3u,faces) )
					return Fail(error,"production resident force gravity encoder failed");
				id<MTLBuffer> injectedInterstageStage=nil;
				if( InjectedFailure(request,"resident-interstage-transfer") ) {
					injectedInterstageStage=sharedBuffer(faceBytes);
					id<MTLBlitCommandEncoder> injectedBlit=injectedInterstageStage?
						[advance blitCommandEncoder]:nil;
					if( !injectedBlit ) return Fail(error,
						"production resident force injected staging allocation failed");
					CopyResidentForceBuffer(injectedBlit,momentum,0u,injectedInterstageStage,0u,
						faceBytes);
					[injectedBlit endEncoding];
				}
				id<MTLBuffer> injectedInterstageUpload=nil;
				if( InjectedFailure(request,"resident-interstage-upload") ) {
					injectedInterstageUpload=sharedBuffer(faceBytes);
					id<MTLBlitCommandEncoder> injectedBlit=injectedInterstageUpload?
						[advance blitCommandEncoder]:nil;
					if( !injectedBlit ) return Fail(error,
						"production resident force injected upload allocation failed");
					CopyResidentForceBuffer(injectedBlit,injectedInterstageUpload,0u,momentum,0u,
						faceBytes);
					[injectedBlit endEncoding];
				}
				CommitResidentForceCommand(advance);[advance waitUntilCompleted];
				if( InjectedFailure(request,"resident-command")||
					[advance status]!=MTLCommandBufferStatusCompleted )
					return Fail(error,"production resident force advance command failed");
				observed.advanceDeviceElapsedMS=([advance GPUEndTime]-[advance GPUStartTime])*1000.0;
				observed.deviceEndTimeS=[advance GPUEndTime];
				if( residentForceCommandCommitCount<beginningCommandCommits||
					residentForceInterstageFullGridReadCount<beginningInterstageReads )
					return Fail(error,"production resident force audit counter regressed");
				observed.commandCommitCount=static_cast<std::uint32_t>(
					residentForceCommandCommitCount-beginningCommandCommits);
				observed.substepLoopDeviceToHostTransferCount=static_cast<std::uint32_t>(
					residentForceInterstageFullGridReadCount-beginningInterstageReads);
				if( observed.substepLoopDeviceToHostTransferCount!=0u )
					return Fail(error,"production resident force interstage transfer observed");
				markPhase("production resident force-state publication failed");
				if( residentState ) {
					if( trackedAllocationCount!=21u||
						residentBytes>std::numeric_limits<std::uint64_t>::max()-uploadBytes||
						trackedAllocationBytes!=residentBytes+uploadBytes )
						return Fail(error,"production resident force-state allocation topology changed");
					FireProductionMetalFrozenForceResidentState computed;
					computed.cellGasDensityKGPerM3=rho;
					computed.packedFaceDensityKGPerM3=faceRho;
					computed.packedMomentumKGPerM2S=momentum;
					std::size_t faceOffset=0u;
					for( unsigned int axis=0u;axis<3u;++axis ) {
						computed.faceByteOffset[axis]=faceOffset*sizeof(float);
						faceOffset+=faceCounts[axis];
					}
					computed.schedule=selectedSchedule;computed.diagnostics=observed;
					computed.diagnostics.terminalStagingCount=0u;
					computed.diagnostics.actualMetalAllocationBytes=actual;
					*residentState=std::move(computed);
					diagnostics=observed;if( error ) error->clear();forceCompleted=true;return true;
				}
				if( composedResult ) {
					if( trackedAllocationCount!=23u||
						residentBytes>std::numeric_limits<std::uint64_t>::max()-uploadBytes||
						trackedAllocationBytes!=residentBytes+uploadBytes )
						return Fail(error,"production resident force allocation topology changed");
					FireProductionProjectionRequest projectionRequest;
					projectionRequest.runConfig=request.runConfig;
					projectionRequest.shape=request.shape;projectionRequest.timeStepS=request.timeStepS;
					projectionRequest.ambientDensityKGPerM3=request.ambientDensityKGPerM3;
					projectionRequest.boundary=request.boundary;
					projectionRequest.gasDensityKGPerM3=request.cellGasDensityKGPerM3;
					projectionRequest.provisionalMomentumKGPerM2S=request.beginningMomentumKGPerM2S;
					projectionRequest.divergenceTargetPerS=*projectionTarget;
					FireProductionMetalProjectionResidentInput residentProjection;
					residentProjection.gasDensityKGPerM3=rho;
					residentProjection.divergenceTargetPerS=privateProjectionTarget;
					std::size_t momentumOffset=0u;
					for( unsigned int axis=0u;axis<3u;++axis ) {
						residentProjection.provisionalMomentumKGPerM2S[axis]=momentum;
						residentProjection.provisionalMomentumByteOffset[axis]=
							momentumOffset*sizeof(float);
						momentumOffset+=faceCounts[axis];
					}
					id<MTLBuffer> injectedResidentInput=nil;
					if( InjectedFailure(request,"resident-shared-input") ) {
						injectedResidentInput=sharedBuffer(cellBytes);
						residentProjection.divergenceTargetPerS=injectedResidentInput;
					} else if( InjectedFailure(request,"resident-short-input") ) {
						injectedResidentInput=privateBuffer(sizeof(float));
						residentProjection.divergenceTargetPerS=injectedResidentInput;
					} else if( InjectedFailure(request,"resident-alias-input") ) {
						residentProjection.provisionalMomentumKGPerM2S[1]=faceRho;
					}
					FireProductionProjectionResult projected;
					if( !ProjectFireProductionMetalResident(projectionRequest,residentProjection,
						projected,error) ) return false;
					if( certifiedBytes>std::numeric_limits<std::uint64_t>::max()-
						projected.residentCertifiedWorkingSetBytes||
						actual>std::numeric_limits<std::uint64_t>::max()-
						projected.residentActualMetalAllocationBytes )
						return Fail(error,"production resident force-projection accounting overflowed");
					FireProductionResidentForceProjectionResult computed;
					computed.forceSchedule=selectedSchedule;computed.projection=std::move(projected);
					computed.forceDiagnostics=observed;
					computed.forceToProjectionDeviceToHostTransferCount=
						observed.substepLoopDeviceToHostTransferCount;
					computed.residentProjectionInvocationCount=
						computed.projection.residentProjectionInvocationCount;
					computed.combinedCertifiedWorkingSetBytes=combinedPreflightCertificate;
					computed.combinedActualMetalAllocationBytes=actual+
						computed.projection.residentActualMetalAllocationBytes;
					if( computed.combinedActualMetalAllocationBytes>
						computed.combinedCertifiedWorkingSetBytes||
						computed.combinedActualMetalAllocationBytes>(UINT64_C(1)<<31u) )
						return Fail(error,"production resident force-projection working set exceeds two GiB");
					if( trackedAllocationCount!=23u||
						residentBytes>std::numeric_limits<std::uint64_t>::max()-uploadBytes||
						trackedAllocationBytes!=residentBytes+uploadBytes )
						return Fail(error,"production resident force allocation topology changed");
					*composedResult=std::move(computed);diagnostics=observed;
					if( error ) error->clear();forceCompleted=true;return true;
				}
				id<MTLBuffer> stageEddy=InjectedFailure(request,"resident-staging")?
					nil:sharedBuffer(cellBytes),stageMu=sharedBuffer(cellBytes);
				id<MTLBuffer> stageViscous=sharedBuffer(faceBytes),stageGravity=sharedBuffer(faceBytes);
				id<MTLBuffer> stageMomentum=sharedBuffer(faceBytes);
				id<MTLBuffer> stageSnapshots=captureIntermediateStates?sharedBuffer(8u*faceBytes):nil;
				const id<MTLBuffer> stages[]={stageEddy,stageMu,stageViscous,stageGravity,stageMomentum};
				for( id<MTLBuffer> buffer : stages ) if( !buffer||
					[buffer storageMode]!=MTLStorageModeShared )
					return Fail(error,"production resident force staging allocation failed");
				if( captureIntermediateStates&&(!stageSnapshots||
					[stageSnapshots storageMode]!=MTLStorageModeShared||
					[snapshots storageMode]!=MTLStorageModePrivate) )
					return Fail(error,"production resident force snapshot staging allocation failed");
				std::uint64_t stageBytes=0u;
				if( !allocatedSum(stages,sizeof(stages)/sizeof(stages[0]),stageBytes) )
					return Fail(error,"production resident force staging allocation overflowed");
				if( captureIntermediateStates ) {const std::uint64_t allocation=[stageSnapshots allocatedSize];
					if( stageBytes>std::numeric_limits<std::uint64_t>::max()-allocation )
						return Fail(error,"production resident force staging allocation overflowed");
					stageBytes+=allocation;}
				const std::uint64_t snapshotBytes=captureIntermediateStates?[snapshots allocatedSize]:0u;
				if( hostBytes+residentBytes>std::numeric_limits<std::uint64_t>::max()-snapshotBytes||
					hostBytes+residentBytes+snapshotBytes>std::numeric_limits<std::uint64_t>::max()-stageBytes )
					return Fail(error,"production resident force staging allocation overflowed");
				actual=std::max(actual,hostBytes+residentBytes+snapshotBytes+stageBytes);
				if( actual>certifiedBytes||actual>(UINT64_C(1)<<31u) )
					return Fail(error,"production resident force staging allocation exceeds certificate");
				const std::uint64_t expectedAllocationCount=captureIntermediateStates?28u:26u;
				if( residentBytes>std::numeric_limits<std::uint64_t>::max()-uploadBytes||
					residentBytes+uploadBytes>std::numeric_limits<std::uint64_t>::max()-snapshotBytes||
					residentBytes+uploadBytes+snapshotBytes>
						std::numeric_limits<std::uint64_t>::max()-stageBytes||
					trackedAllocationCount!=expectedAllocationCount||
					trackedAllocationBytes!=residentBytes+uploadBytes+snapshotBytes+stageBytes )
					return Fail(error,"production resident force allocation topology changed");
				id<MTLCommandBuffer> staging=InjectedFailure(request,"resident-staging-command")?
					nil:[context.queue commandBuffer];if( !staging )
					return Fail(error,"production resident force staging command allocation failed");
				id<MTLBlitCommandEncoder> blit=[staging blitCommandEncoder];if( !blit )
					return Fail(error,"production resident force terminal staging encoder failed");
				{
					ResidentForceTransferScope transferScope(ResidentForceTerminalTransfer);
					CopyResidentForceBuffer(blit,eddy,0u,stageEddy,0u,cellBytes);
					CopyResidentForceBuffer(blit,mu,0u,stageMu,0u,cellBytes);
					CopyResidentForceBuffer(blit,beginningViscous,0u,stageViscous,0u,faceBytes);
					CopyResidentForceBuffer(blit,gravity,0u,stageGravity,0u,faceBytes);
					CopyResidentForceBuffer(blit,momentum,0u,stageMomentum,0u,faceBytes);
					if( captureIntermediateStates ) CopyResidentForceBuffer(blit,snapshots,0u,
						stageSnapshots,0u,8u*faceBytes);
				}
				[blit endEncoding];CommitResidentForceCommand(staging);[staging waitUntilCompleted];
				observed.terminalStagingCount=1u;
				if( [staging status]!=MTLCommandBufferStatusCompleted )
					return Fail(error,"production resident force staging command failed");
				observed.commandCommitCount=static_cast<std::uint32_t>(
					residentForceCommandCommitCount-beginningCommandCommits);
				observed.actualMetalAllocationBytes=actual;
				FireProductionFrozenForceAdvanceResult computed;computed.schedule=selectedSchedule;
				const float* eddyValues=static_cast<const float*>(ResidentForceBufferContents(
					stageEddy,ResidentForceTerminalAccess));
				const float* muValues=static_cast<const float*>(ResidentForceBufferContents(
					stageMu,ResidentForceTerminalAccess));
				computed.frozenFields.eddyKinematicViscosityM2PerS.assign(eddyValues,eddyValues+cells);
				computed.frozenFields.effectiveDynamicViscosityPaS.assign(muValues,muValues+cells);
				const float* viscousValues=static_cast<const float*>(ResidentForceBufferContents(
					stageViscous,ResidentForceTerminalAccess));
				const float* gravityValues=static_cast<const float*>(ResidentForceBufferContents(
					stageGravity,ResidentForceTerminalAccess));
				const float* momentumValues=static_cast<const float*>(ResidentForceBufferContents(
					stageMomentum,ResidentForceTerminalAccess));
				offset=0u;for( unsigned int axis=0u;axis<3u;++axis ) {
					computed.frozenFields.beginningViscousMomentumRateKGPerM2S2[axis].assign(
						viscousValues+offset,viscousValues+offset+faceCounts[axis]);
					computed.frozenFields.gravityMomentumIncrementKGPerM2S[axis].assign(
						gravityValues+offset,gravityValues+offset+faceCounts[axis]);
					computed.momentumKGPerM2S[axis].assign(momentumValues+offset,
						momentumValues+offset+faceCounts[axis]);offset+=faceCounts[axis];
				}
				PublishDirectGravityRates(request,computed.frozenFields);
				computed.executedViscousSubstepCount=selectedSchedule.substepCount;
				if( captureIntermediateStates ) {const float* values=static_cast<const float*>(
					ResidentForceBufferContents(stageSnapshots,ResidentForceTerminalAccess));
					computed.intermediateMomentumDigestCount=selectedSchedule.substepCount;
					for( std::uint32_t step=0u;step<selectedSchedule.substepCount;++step )
						computed.intermediateMomentumByteDigests[step]=
							PackedMomentumByteDigest(values+step*faces,faces);}
				if( !AllFinite(computed.frozenFields.eddyKinematicViscosityM2PerS)||
					!AllFinite(computed.frozenFields.effectiveDynamicViscosityPaS) )
					return Fail(error,"production resident force output is nonfinite");
				for( unsigned int axis=0u;axis<3u;++axis ) if( !AllFinite(
					computed.frozenFields.beginningViscousMomentumRateKGPerM2S2[axis])||!AllFinite(
					computed.frozenFields.gravityMomentumIncrementKGPerM2S[axis])||
					!AllFinite(computed.momentumKGPerM2S[axis]) )
					return Fail(error,"production resident force output is nonfinite");
				result=std::move(computed);diagnostics=observed;
			}
			if( error ) error->clear();forceCompleted=true;return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionFrozenForceAdvanceResult();
			diagnostics=FireProductionResidentForceDiagnostics();
			return Fail(error,"production resident force allocation failed");
		}
	}

	bool AdvanceFireProductionFrozenForceMetal(
		const FireProductionFrozenForceRequest& request,
		bool captureIntermediateStates,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error )
	{
		return AdvanceFireProductionFrozenForceMetalImpl(request,captureIntermediateStates,
			0,0,0,result,diagnostics,error);
	}

	bool AdvanceFireProductionFrozenForceMetalResidentState(
		const FireProductionFrozenForceRequest& request,
		FireProductionMetalFrozenForceResidentState& state,
		std::string* error )
	{
		FireProductionFrozenForceAdvanceResult unpublished;
		FireProductionResidentForceDiagnostics diagnostics;
		return AdvanceFireProductionFrozenForceMetalImpl(request,false,0,0,&state,
			unpublished,diagnostics,error);
	}

	bool AdvanceFireProductionFrozenForceMetalResidentStateComparator(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionFrozenForceAdvanceResult();
		diagnostics=FireProductionResidentForceDiagnostics();
		try {
			FireProductionMetalFrozenForceResidentState state;
			if( !AdvanceFireProductionFrozenForceMetalResidentState(request,state,error) ) return false;
			ForceContext& context=Context(FireRunConfig::Or(request.runConfig));
			const std::size_t faces=FireProductionProjectionFaceCount(request.shape,0u)+
				FireProductionProjectionFaceCount(request.shape,1u)+
				FireProductionProjectionFaceCount(request.shape,2u);
			@autoreleasepool {
				id<MTLBuffer> stage=[context.device newBufferWithLength:faces*sizeof(float)
					options:MTLResourceStorageModeShared];
				id<MTLCommandBuffer> command=[context.queue commandBuffer];
				id<MTLBlitCommandEncoder> blit=command?[command blitCommandEncoder]:nil;
				if( !stage||!blit ) return Fail(error,
					"production resident force-state comparator staging allocation failed");
				{
					ResidentForceTransferScope transferScope(ResidentForceTerminalTransfer);
					CopyResidentForceBuffer(blit,state.packedMomentumKGPerM2S,0u,stage,0u,
						faces*sizeof(float));
				}
				[blit endEncoding];CommitResidentForceCommand(command);[command waitUntilCompleted];
				if( [command status]!=MTLCommandBufferStatusCompleted ) return Fail(error,
					"production resident force-state comparator staging command failed");
				const float* values=static_cast<const float*>(ResidentForceBufferContents(
					stage,ResidentForceTerminalAccess));
				FireProductionFrozenForceAdvanceResult computed;computed.schedule=state.schedule;
				std::size_t offset=0u;
				for( unsigned int axis=0u;axis<3u;++axis ) {
					const std::size_t count=FireProductionProjectionFaceCount(request.shape,axis);
					computed.momentumKGPerM2S[axis].assign(values+offset,values+offset+count);
					offset+=count;
				}
				computed.executedViscousSubstepCount=state.schedule.substepCount;
				result=std::move(computed);diagnostics=state.diagnostics;
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionFrozenForceAdvanceResult();
			diagnostics=FireProductionResidentForceDiagnostics();
			return Fail(error,"production resident force-state comparator allocation failed");
		}
	}

	bool AdvanceFireProductionForceProjectionMetal(
		const FireProductionFrozenForceRequest& forceRequest,
		const std::vector<float>& divergenceTargetPerS,
		FireProductionResidentForceProjectionResult& result,
		std::string* error )
	{
		FireProductionFrozenForceAdvanceResult unpublishedForce;
		FireProductionResidentForceDiagnostics unpublishedDiagnostics;
		return AdvanceFireProductionFrozenForceMetalImpl(forceRequest,false,&divergenceTargetPerS,
			&result,0,unpublishedForce,unpublishedDiagnostics,error);
	}
	bool FireProductionForceMetalNearWallWale(const FireRunConfig& config)
	{
		return config.Is(FireRunSetting::NearWallWale,"1")&&config.Is(FireRunSetting::CompactViscousStencil,"1");
	}
	float FireProductionForceMetalHyperVreman(const FireRunConfig& config)
	{
		const char* option=config.Get(FireRunSetting::HyperVreman);
		if( !option||!config.Is(FireRunSetting::CompactViscousStencil,"1") ) return 0.0f;
		char* end=nullptr;const float value=std::strtof(option,&end);
		return end!=option&&*end=='\0'&&std::isfinite(value)&&value>0.0f&&value<=1.0f?value:0.0f;
	}
	bool FireProductionForceMetalCompactViscousStencil(const FireRunConfig& config)
	{
		ForceContext& context=Context(config);return context.Valid()&&context.compactViscousStencil;
	}
	std::string FireProductionForceMetalKernelSourceSHA256()
	{
		const char* source=ForceSource();
		return RISECBOR64::SHA256Hex(reinterpret_cast<const unsigned char*>(source),std::strlen(source));
	}
	// Actual existing adapter factory observation only; no field buffers/commands.
	bool FireProductionForceContextResourceQualification(const unsigned int mode)
	{
		FireProductionPreconstructionResourceSample before,after;
		const std::uint64_t initial=ForceContextConstructionAttempts.load(std::memory_order_relaxed);
		std::uint64_t registry=0u,staticMaximum=0u,deviceLimit=0u,threadMinimum=UINT64_MAX;
		unsigned int slots=0u,refusal=0u;
		bool entered=false,telemetry=false,slotsKnown=false,worked=false;
		@autoreleasepool {
			try {
				worked=[&](){
					if(mode>3u){refusal=2u;return false;}
					const FireProductionFrozenSourcePacketSeal empty;
					CaptureFireProductionPreconstructionResources(empty,before);
					auto known=[](const FireProductionPreconstructionResourceSample& sample){
						return sample.hostTelemetryKnown&&sample.peakTelemetryKnown&&sample.deviceTelemetryKnown;};
					if(!known(before)){refusal=3u;return false;}
					const std::uint64_t ceiling=mode==1u?2u:(UINT64_C(2)<<30u);
					const std::uint64_t reserve=mode==1u?1u:(UINT64_C(32)<<20u);
					if(std::max(before.currentRSSBytes,before.physicalFootprintBytes)>=ceiling-reserve){
						refusal=1u;after=before;telemetry=true;return false;}
					if(mode>=2u){
						entered=true;auto& context=Context(FireRunConfig::Default());
						if(!context.Valid()){refusal=5u;return false;}
						registry=[context.device registryID];deviceLimit=[context.device maxThreadgroupMemoryLength];
						const std::array<id<MTLComputePipelineState>,14> pipelines={{context.setupFace,context.cellVelocity,context.stress,context.faceForce,context.phaseSource,context.fixedStress,context.prepareMu,context.prepareInverseDensity,context.reduceMax,context.storeMaximum,context.buildLambda,context.updateViscous,context.addGravity,context.snapshot}};
						for(id<MTLComputePipelineState> pipeline:pipelines){
							if(!pipeline){refusal=5u;return false;}++slots;
							const auto threads=static_cast<std::uint64_t>([pipeline maxTotalThreadsPerThreadgroup]);
							threadMinimum=std::min(threadMinimum,threads);
							staticMaximum=std::max(staticMaximum,static_cast<std::uint64_t>([pipeline staticThreadgroupMemoryLength]));
							if(threads==0u){refusal=6u;return false;}
						}
						slotsKnown=registry!=0u&&deviceLimit>0u&&staticMaximum<=deviceLimit;
						if(!slotsKnown){refusal=6u;return false;}
					}
					CaptureFireProductionPreconstructionResources(empty,after);telemetry=known(after);
					return telemetry&&(mode==0u||slotsKnown)&&after.processPeakRSSBytes<ceiling&&
						std::max(after.currentRSSBytes,after.physicalFootprintBytes)<ceiling-reserve;
				}();
			}catch(const std::bad_alloc&){refusal=4u;worked=false;}
		}
		const auto final=ForceContextConstructionAttempts.load(std::memory_order_relaxed);
		if(threadMinimum==UINT64_MAX)threadMinimum=0u;
		const bool published=std::printf("{\"kind\":\"force\",\"mode\":%u,\"passed\":%s,\"refusal\":%u,\"before_attempts\":%llu,\"after_attempts\":%llu,\"pipeline_slots\":%u,\"slots_known\":%s,\"telemetry_known\":%s,\"factory_entered\":%s,\"registry\":%llu,\"static_threadgroup_max\":%llu,\"device_threadgroup_limit\":%llu,\"pipeline_thread_limit_min\":%llu,\"before_rss\":%llu,\"after_rss\":%llu,\"before_footprint\":%llu,\"after_footprint\":%llu,\"before_device\":%llu,\"after_device\":%llu,\"peak\":%llu}\n",
			mode,worked?"true":"false",refusal,static_cast<unsigned long long>(initial),static_cast<unsigned long long>(final),
			slots,slotsKnown?"true":"false",telemetry?"true":"false",entered?"true":"false",static_cast<unsigned long long>(registry),
			static_cast<unsigned long long>(staticMaximum),static_cast<unsigned long long>(deviceLimit),static_cast<unsigned long long>(threadMinimum),
			static_cast<unsigned long long>(before.currentRSSBytes),static_cast<unsigned long long>(after.currentRSSBytes),
			static_cast<unsigned long long>(before.physicalFootprintBytes),static_cast<unsigned long long>(after.physicalFootprintBytes),
			static_cast<unsigned long long>(before.deviceAllocatedBytes),static_cast<unsigned long long>(after.deviceAllocatedBytes),
			static_cast<unsigned long long>(after.processPeakRSSBytes))>=0&&std::fflush(stdout)==0;
		return worked&&published;
	}

	// =========================================================================
	// Phase 3b: Metal V2 nonpressure momentum RHS (ForceV2Source)
	// Total-mixture rho_tot inertia & buoyancy, zero mixture phase source,
	// optional bottom inlet mask, and optional canonicalized external momentum
	// rate.  V1 ForceSource() above is frozen and untouched.
	// =========================================================================
	namespace
	{
		struct ForceParametersV2
		{
			std::uint32_t nx,ny,nz,burnerFaces;
			float cellWidthM,timeStepS,ambientDensityKGPerM3,vremanCoefficient;
			float gravity[3],padding1;
			std::uint32_t boundary[6],faceOffset[3],totalFaces;
			std::uint32_t sideWallMinZ,hasExternal;
		};
		static_assert(sizeof(ForceParametersV2)==96u,
			"V2 force Metal resource certificate binds the parameter bytes");

		const char* ForceV2Source()
		{
			return R"METAL(
#include <metal_stdlib>
#pragma clang fp contract(off)
// V2 Force arithmetic contract: precise elementary functions, uncontracted operations.
// Total-mixture rho_tot inertia & buoyancy (§2.2.3), zero mixture phase source,
// canonicalized optional external momentum rate folded into combined output.
using namespace metal;
struct ParamsV2 {
 uint nx,ny,nz,burnerFaces;float dx,dt,ambient,cv;float3 gravity;
 uint boundary[6];uint faceOffset[3];uint totalFaces;
 uint sideWallMinZ,hasExternal;
};
inline uint eff_boundary_v2(constant ParamsV2& p,uint side,uint z){
 return (p.sideWallMinZ>0u&&side<4u&&z>=p.sideWallMinZ&&p.boundary[side]==1u)?2u:p.boundary[side];
}
inline uint cell_index_v2(constant ParamsV2& p,uint x,uint y,uint z){return (z*p.ny+y)*p.nx+x;}
inline uint extent_v2(constant ParamsV2& p,uint axis){return axis==0u?p.nx:(axis==1u?p.ny:p.nz);}
inline uint face_index_v2(constant ParamsV2& p,uint axis,uint x,uint y,uint z){
 uint local=axis==0u?(z*p.ny+y)*(p.nx+1u)+x:
  (axis==1u?(z*(p.ny+1u)+y)*p.nx+x:(z*p.ny+y)*p.nx+x);
 return p.faceOffset[axis]+local;
}
inline void face_coordinate_v2(constant ParamsV2& p,uint axis,uint local,
 thread uint& x,thread uint& y,thread uint& z){
 if(axis==0u){x=local%(p.nx+1u);uint r=local/(p.nx+1u);y=r%p.ny;z=r/p.ny;return;}
 if(axis==1u){x=local%p.nx;uint r=local/p.nx;y=r%(p.ny+1u);z=r/(p.ny+1u);return;}
 x=local%p.nx;uint r=local/p.nx;y=r%p.ny;z=r/p.ny;
}
inline uint face_axis_v2(constant ParamsV2& p,uint packed){
 return packed<p.faceOffset[1]?0u:(packed<p.faceOffset[2]?1u:2u);
}
kernel void setup_face_velocity_v2(device const float* faceTotalDensity [[buffer(0)]],
 device const float* momentum [[buffer(1)]],device float* velocity [[buffer(2)]],
 constant ParamsV2& p [[buffer(3)]],device const uchar* burner [[buffer(4)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint axis=face_axis_v2(p,gid),local=gid-p.faceOffset[axis];
 uint x,y,z;face_coordinate_v2(p,axis,local,x,y,z);uint c=axis==0u?x:(axis==1u?y:z);
 bool wall=(c==0u&&eff_boundary_v2(p,2u*axis,z)==2u)||(c==extent_v2(p,axis)&&eff_boundary_v2(p,2u*axis+1u,z)==2u);
 bool inlet=p.burnerFaces!=0u&&axis==2u&&c==0u&&burner[y*p.nx+x]!=0u;
 velocity[gid]=wall&&!inlet?0.0f:momentum[gid]/faceTotalDensity[gid];
}
kernel void build_cell_velocity_v2(device const float* faceVelocity [[buffer(0)]],
 device float* cellVelocity [[buffer(1)]],constant ParamsV2& p [[buffer(2)]],
 uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;
 uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 cellVelocity[gid]=0.5f*(faceVelocity[face_index_v2(p,0u,x,y,z)]+faceVelocity[face_index_v2(p,0u,x+1u,y,z)]);
 cellVelocity[cells+gid]=0.5f*(faceVelocity[face_index_v2(p,1u,x,y,z)]+faceVelocity[face_index_v2(p,1u,x,y+1u,z)]);
 cellVelocity[2u*cells+gid]=0.5f*(faceVelocity[face_index_v2(p,2u,x,y,z)]+faceVelocity[face_index_v2(p,2u,x,y,z+1u)]);
}
inline float neighbor_velocity_v2(device const float* velocity,constant ParamsV2& p,uint component,
 uint x,uint y,uint z,uint derivative,int direction){
 uint coordinate=derivative==0u?x:(derivative==1u?y:z),n=extent_v2(p,derivative);
 if(direction<0&&coordinate>0u){if(derivative==0u)--x;if(derivative==1u)--y;if(derivative==2u)--z;}
 else if(direction>0&&coordinate+1u<n){if(derivative==0u)++x;if(derivative==1u)++y;if(derivative==2u)++z;}
 else {uint side=2u*derivative+(direction>0?1u:0u),b=eff_boundary_v2(p,side,z);
  uint cell=cell_index_v2(p,x,y,z),cells=p.nx*p.ny*p.nz;
  if(b==2u)return -velocity[component*cells+cell];if(b==1u)return velocity[component*cells+cell];
  if(derivative==0u)x=direction<0?p.nx-1u:0u;if(derivative==1u)y=direction<0?p.ny-1u:0u;
  if(derivative==2u)z=direction<0?p.nz-1u:0u;}
 return velocity[component*(p.nx*p.ny*p.nz)+cell_index_v2(p,x,y,z)];
}
kernel void build_stress_v2(device const float* cellVelocity [[buffer(0)]],
 device const float* cellTotalDensity [[buffer(1)]],device const float* molecularNu [[buffer(2)]],
 device float* eddy [[buffer(3)]],device float* muOut [[buffer(4)]],
 device float* stress [[buffer(5)]],constant ParamsV2& p [[buffer(6)]],
 device const float* faceVelocity [[buffer(7)]],device const uchar* burner [[buffer(8)]],
 uint gid [[thread_position_in_grid]]){
 uint cells=p.nx*p.ny*p.nz;if(gid>=cells)return;uint x=gid%p.nx,r=gid/p.nx,y=r%p.ny,z=r/p.ny;
 float gradient[3][3];float divergence=0.0f;
 for(uint d=0u;d<3u;++d){for(uint c=0u;c<3u;++c){
  float previous=neighbor_velocity_v2(cellVelocity,p,c,x,y,z,d,-1);
  float next=neighbor_velocity_v2(cellVelocity,p,c,x,y,z,d,1);
  if(p.burnerFaces!=0u&&d==2u&&c==2u&&z==0u&&burner[y*p.nx+x]!=0u)
   previous=2.0f*faceVelocity[face_index_v2(p,2u,x,y,0u)]-cellVelocity[2u*cells+gid];
  gradient[d][c]=(next-previous)/(2.0f*p.dx);
 } divergence+=gradient[d][d];}
 float alphaSquared=0.0f,beta[3][3]={{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f}};
 for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)alphaSquared+=gradient[i][j]*gradient[i][j];
 float widthSquared=p.dx*p.dx;
 for(uint m=0u;m<3u;++m)for(uint i=0u;i<3u;++i)for(uint j=0u;j<3u;++j)
  beta[i][j]+=widthSquared*gradient[m][i]*gradient[m][j];
 float raw=beta[0][0]*beta[1][1]-beta[0][1]*beta[0][1]+
  beta[0][0]*beta[2][2]-beta[0][2]*beta[0][2]+
  beta[1][1]*beta[2][2]-beta[1][2]*beta[1][2];
 float nuEddy=alphaSquared==0.0f?0.0f:p.cv*sqrt(max(0.0f,raw)/alphaSquared);
 float mu=cellTotalDensity[gid]*(molecularNu[gid]+nuEddy);eddy[gid]=nuEddy;muOut[gid]=mu;
 for(uint c=0u;c<3u;++c)for(uint d=0u;d<3u;++d)
  stress[(3u*c+d)*cells+gid]=mu*(gradient[d][c]+gradient[c][d]-(c==d?(2.0f/3.0f)*divergence:0.0f));
}
inline uint shifted_cell_v2(constant ParamsV2& p,uint x,uint y,uint z,uint axis,int direction,
 thread bool& exists){
 uint coordinate=axis==0u?x:(axis==1u?y:z),n=extent_v2(p,axis);exists=true;
 if(direction<0&&coordinate>0u){if(axis==0u)--x;if(axis==1u)--y;if(axis==2u)--z;}
 else if(direction>0&&coordinate+1u<n){if(axis==0u)++x;if(axis==1u)++y;if(axis==2u)++z;}
 else {uint b=p.boundary[2u*axis+(direction>0?1u:0u)];if(b!=0u){exists=false;return cell_index_v2(p,x,y,z);}
  if(axis==0u)x=direction<0?p.nx-1u:0u;if(axis==1u)y=direction<0?p.ny-1u:0u;
  if(axis==2u)z=direction<0?p.nz-1u:0u;}
 return cell_index_v2(p,x,y,z);
}
kernel void build_face_force_and_combined_v2(device const float* faceTotalDensity [[buffer(0)]],
 device const float* stress [[buffer(1)]],device float* viscous [[buffer(2)]],
 device float* gravity [[buffer(3)]],device float* combined [[buffer(4)]],
 constant ParamsV2& p [[buffer(5)]],device const uchar* burner [[buffer(6)]],
 device const float* externalRate [[buffer(7)]],
 uint gid [[thread_position_in_grid]]){
 if(gid>=p.totalFaces)return;uint component=face_axis_v2(p,gid),local=gid-p.faceOffset[component];
 uint x,y,z;face_coordinate_v2(p,component,local,x,y,z);uint xyz[3]={x,y,z};
 uint normal=xyz[component],n=extent_v2(p,component);bool periodic=p.boundary[2u*component]==0u;
 if(periodic&&normal==n)return;
 bool wall=(normal==0u&&eff_boundary_v2(p,2u*component,z)==2u)||
  (normal==n&&eff_boundary_v2(p,2u*component+1u,z)==2u);
 bool inlet=p.burnerFaces!=0u&&component==2u&&normal==0u&&burner[y*p.nx+x]!=0u;
 float gravityValue=wall&&!inlet?0.0f:(faceTotalDensity[gid]-p.ambient)*p.gravity[component];
 float viscousValue=0.0f;
 if((normal!=0u||periodic)&&normal!=n){uint leftXYZ[3]={x,y,z};leftXYZ[component]=normal==0u?n-1u:normal-1u;
  uint left=cell_index_v2(p,leftXYZ[0],leftXYZ[1],leftXYZ[2]),right=cell_index_v2(p,x,y,z),cells=p.nx*p.ny*p.nz;
  viscousValue=(stress[(3u*component+component)*cells+right]-stress[(3u*component+component)*cells+left])/p.dx;
  for(uint d=0u;d<3u;++d)if(d!=component){bool lpExists,rpExists,lnExists,rnExists;
   uint lp=shifted_cell_v2(p,leftXYZ[0],leftXYZ[1],leftXYZ[2],d,-1,lpExists);
   uint rp=shifted_cell_v2(p,x,y,z,d,-1,rpExists);
   uint ln=shifted_cell_v2(p,leftXYZ[0],leftXYZ[1],leftXYZ[2],d,1,lnExists);
   uint rn=shifted_cell_v2(p,x,y,z,d,1,rnExists);
   uint leftPrevious=lpExists?lp:left,rightPrevious=rpExists?rp:right;
   uint leftNext=lnExists?ln:left,rightNext=rnExists?rn:right;
   float distance=(lpExists&&rpExists&&lnExists&&rnExists)?4.0f*p.dx:2.0f*p.dx;
   uint base=(3u*component+d)*cells;
   viscousValue+=(stress[base+leftNext]+stress[base+rightNext]-stress[base+leftPrevious]-stress[base+rightPrevious])/distance;
  }
 }
 float total=(gravityValue+viscousValue)+0.0f;
 if(p.hasExternal!=0u)total+=externalRate[gid];
 viscous[gid]=viscousValue;gravity[gid]=gravityValue;combined[gid]=total;
 if(periodic&&normal==0u){uint highXYZ[3]={x,y,z};highXYZ[component]=n;
  uint high=face_index_v2(p,component,highXYZ[0],highXYZ[1],highXYZ[2]);
  viscous[high]=viscousValue;gravity[high]=gravityValue;combined[high]=total;}
}
)METAL";
		}

		struct ForceV2Context
		{
			id<MTLDevice> device;
			id<MTLCommandQueue> queue;
			id<MTLComputePipelineState> setupFace;
			id<MTLComputePipelineState> cellVelocity;
			id<MTLComputePipelineState> stress;
			id<MTLComputePipelineState> faceForceAndCombined;
			std::string error;

			ForceV2Context() : device(nil),queue(nil),setupFace(nil),cellVelocity(nil),
				stress(nil),faceForceAndCombined(nil)
			{
				@autoreleasepool {
					device=MTLCreateSystemDefaultDevice();
					if( !device ) { error="V2 Metal force unavailable: no default device"; return; }
					queue=[device newCommandQueue];
					if( !queue ) { error="V2 Metal force unavailable: command queue failed"; return; }
					MTLCompileOptions* options=[[MTLCompileOptions alloc] init];
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
					if( @available(macOS 15.0,*) ) {
						options.mathMode=MTLMathModeSafe;
						options.mathFloatingPointFunctions=MTLMathFloatingPointFunctionsPrecise;
					} else
#endif
					{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
						options.fastMathEnabled=NO;
#pragma clang diagnostic pop
					}
					NSError* compileError=nil;
					NSString* source=[NSString stringWithUTF8String:ForceV2Source()];
					id<MTLLibrary> library=[device newLibraryWithSource:source options:options error:&compileError];
					if( !library ) { error=MetalError("V2 Metal force library compile failed",compileError); return; }
					auto makePipeline=[&](const char* name) -> id<MTLComputePipelineState> {
						id<MTLFunction> fn=[library newFunctionWithName:[NSString stringWithUTF8String:name]];
						if( !fn ) { error=std::string("V2 Metal force kernel missing: ")+name; return nil; }
						NSError* pipeError=nil;
						id<MTLComputePipelineState> p=[device newComputePipelineStateWithFunction:fn error:&pipeError];
						if( !p ) error=MetalError("V2 Metal force pipeline compile failed",pipeError);
						return p;
					};
					setupFace=makePipeline("setup_face_velocity_v2");
					cellVelocity=makePipeline("build_cell_velocity_v2");
					stress=makePipeline("build_stress_v2");
					faceForceAndCombined=makePipeline("build_face_force_and_combined_v2");
				}
			}

			bool Valid() const
			{
				return device&&queue&&setupFace&&cellVelocity&&stress&&faceForceAndCombined&&error.empty();
			}
		};

		ForceV2Context& ContextV2()
		{
			static ForceV2Context context;
			return context;
		}
	}

	std::string FireProductionForceV2MetalKernelSourceSHA256()
	{
		const char* source=ForceV2Source();
		return RISECBOR64::SHA256Hex(reinterpret_cast<const unsigned char*>(source),std::strlen(source));
	}

	bool EvaluateFireProductionNonpressureMomentumRHSV2MetalResident(
		const FireProductionMetalNonpressureMomentumRHSV2ResidentInput& input,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionMetalNonpressureMomentumRHSV2ResidentResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionMetalNonpressureMomentumRHSV2ResidentResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		try {
			if( !manifold.IsV2()||!manifold.Matches<RISE::FireManifoldV2>() )
				return Fail(error,"V2 Metal force requires a valid V2 FireManifoldDescriptor");
			const FireProductionProjectionShape& shape=input.shape;
			if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!std::isfinite(shape.cellWidthM)||!(shape.cellWidthM>0.0f)||
				!std::isfinite(input.ambientDensityKGPerM3)||!(input.ambientDensityKGPerM3>0.0f)||
				!std::isfinite(input.vremanCoefficient)||!(input.vremanCoefficient>=0.0f)||
				!input.commandBuffer )
				return Fail(error,"V2 resident nonpressure momentum inputs are invalid");
			for( const float g : input.gravityMPerS2 ) if( !std::isfinite(g) )
				return Fail(error,"V2 resident nonpressure momentum gravity is nonfinite");
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const bool low=input.boundary[2u*axis]==FireProductionProjectionPeriodic;
				const bool high=input.boundary[2u*axis+1u]==FireProductionProjectionPeriodic;
				if( low!=high ) return Fail(error,"V2 resident nonpressure momentum periodic boundary is unpaired");
			}
			const bool hasInlet=input.bottomInletMask!=nil;
			const bool hasExternal=input.packedExternalMomentumRateKGPerM2S2!=nil;
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(
				shape,manifold,certifiedBytes,hasInlet,hasExternal)||
				certifiedBytes>(UINT64_C(1)<<31u) )
				return Fail(error,"V2 resident nonpressure momentum working set exceeds two GiB");
			const std::size_t cells=shape.CellCount(),cellBytes=cells*sizeof(float);
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				faceCounts[axis]=FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];
			}
			const std::size_t faceBytes=faces*sizeof(float);
			ForceV2Context& context=ContextV2();
			if( !context.Valid() ) return Fail(error,context.error.c_str());
			id<MTLCommandQueue> callerQueue=[input.commandBuffer commandQueue];
			if( !callerQueue||[callerQueue device]!=context.device )
				return Fail(error,"V2 resident nonpressure momentum command device is invalid");
			if( hasInlet&&(input.boundary[4]!=FireProductionProjectionWall||
				[input.bottomInletMask storageMode]!=MTLStorageModePrivate||
				[input.bottomInletMask device]!=context.device||
				[input.bottomInletMask length]!=shape.nx*shape.ny) )
				return Fail(error,"V2 resident nonpressure momentum inlet mask buffer is invalid");
			if( hasExternal&&([input.packedExternalMomentumRateKGPerM2S2 storageMode]!=MTLStorageModePrivate||
				[input.packedExternalMomentumRateKGPerM2S2 device]!=context.device||
				[input.packedExternalMomentumRateKGPerM2S2 length]<faceBytes) )
				return Fail(error,"V2 resident nonpressure momentum external rate buffer is invalid");
			const id<MTLBuffer> inputs[]={input.cellTotalDensityKGPerM3,
				input.molecularKinematicViscosityM2PerS,input.packedFaceTotalDensityKGPerM3,
				input.packedMomentumKGPerM2S};
			const std::size_t inputBytes[]={cellBytes,cellBytes,faceBytes,faceBytes};
			for( std::size_t i=0u;i<4u;++i ) if( !inputs[i]||
				[inputs[i] storageMode]!=MTLStorageModePrivate||
				[inputs[i] device]!=context.device||[inputs[i] length]<inputBytes[i] )
				return Fail(error,"V2 resident nonpressure momentum input buffer is invalid");
			@autoreleasepool {
				auto privateBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];};
				FireProductionMetalNonpressureMomentumRHSV2ResidentResult computed;
				computed.faceVelocityMPerS=privateBuffer(faceBytes);
				computed.cellVelocityMPerS=privateBuffer(3u*cellBytes);
				computed.stressTensorPa=privateBuffer(9u*cellBytes);
				computed.eddyKinematicViscosityM2PerS=privateBuffer(cellBytes);
				computed.effectiveDynamicViscosityPaS=privateBuffer(cellBytes);
				computed.stressMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				computed.buoyancyMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				computed.combinedMomentumRateKGPerM2S2=privateBuffer(faceBytes);
				const id<MTLBuffer> outputs[]={computed.faceVelocityMPerS,computed.cellVelocityMPerS,
					computed.stressTensorPa,computed.eddyKinematicViscosityM2PerS,
					computed.effectiveDynamicViscosityPaS,computed.stressMomentumRateKGPerM2S2,
					computed.buoyancyMomentumRateKGPerM2S2,computed.combinedMomentumRateKGPerM2S2};
				std::uint64_t actual=0u;
				for( id<MTLBuffer> buffer : outputs ) {
					if( !buffer||[buffer storageMode]!=MTLStorageModePrivate )
						return Fail(error,"V2 resident nonpressure momentum output allocation failed");
					const std::uint64_t alloc=[buffer allocatedSize];
					if( actual>std::numeric_limits<std::uint64_t>::max()-alloc )
						return Fail(error,"V2 resident nonpressure momentum allocation overflowed");
					actual+=alloc;
				}
				ForceParametersV2 p={static_cast<std::uint32_t>(shape.nx),
					static_cast<std::uint32_t>(shape.ny),static_cast<std::uint32_t>(shape.nz),
					hasInlet?static_cast<std::uint32_t>(shape.nx*shape.ny):0u,
					shape.cellWidthM,1.0f,input.ambientDensityKGPerM3,input.vremanCoefficient,
					{input.gravityMPerS2[0],input.gravityMPerS2[1],input.gravityMPerS2[2]},0.0f,{},
					{0u,static_cast<std::uint32_t>(faceCounts[0]),
						static_cast<std::uint32_t>(faceCounts[0]+faceCounts[1])},
					static_cast<std::uint32_t>(faces),static_cast<std::uint32_t>(shape.sideWallMinZ),
					hasExternal?1u:0u};
				for( unsigned int side=0u;side<6u;++side ) p.boundary[side]=input.boundary[side];
				id<MTLBuffer> parameters=[context.device newBufferWithBytes:&p length:sizeof(p)
					options:MTLResourceStorageModeShared];
				if( !parameters ) return Fail(error,"V2 resident nonpressure momentum parameter allocation failed");
				computed.parameterBuffer=parameters;
				actual+=[parameters allocatedSize];
				auto encode=[&](id<MTLComputePipelineState> pipeline,
					const id<MTLBuffer>* bound,std::size_t count,std::size_t threads) -> bool {
					id<MTLComputeCommandEncoder> encoder=[input.commandBuffer computeCommandEncoder];
					if( !encoder ) return false;
					for( std::size_t idx=0u;idx<count;++idx )
						[encoder setBuffer:bound[idx] offset:0 atIndex:idx];
					Dispatch(encoder,pipeline,threads);[encoder endEncoding];return true;
				};
				id<MTLBuffer> burner=hasInlet?input.bottomInletMask:input.packedFaceTotalDensityKGPerM3;
				id<MTLBuffer> ext=hasExternal?input.packedExternalMomentumRateKGPerM2S2:input.packedFaceTotalDensityKGPerM3;
				const id<MTLBuffer> setupBufs[]={input.packedFaceTotalDensityKGPerM3,
					input.packedMomentumKGPerM2S,computed.faceVelocityMPerS,parameters,burner};
				const id<MTLBuffer> cellBufs[]={computed.faceVelocityMPerS,computed.cellVelocityMPerS,parameters};
				const id<MTLBuffer> stressBufs[]={computed.cellVelocityMPerS,input.cellTotalDensityKGPerM3,
					input.molecularKinematicViscosityM2PerS,computed.eddyKinematicViscosityM2PerS,
					computed.effectiveDynamicViscosityPaS,computed.stressTensorPa,parameters,
					computed.faceVelocityMPerS,burner};
				const id<MTLBuffer> forceBufs[]={input.packedFaceTotalDensityKGPerM3,computed.stressTensorPa,
					computed.stressMomentumRateKGPerM2S2,computed.buoyancyMomentumRateKGPerM2S2,
					computed.combinedMomentumRateKGPerM2S2,parameters,burner,ext};
				if( !encode(context.setupFace,setupBufs,5u,faces)||
					!encode(context.cellVelocity,cellBufs,3u,cells)||
					!encode(context.stress,stressBufs,9u,cells)||
					!encode(context.faceForceAndCombined,forceBufs,8u,faces) )
					return Fail(error,"V2 resident nonpressure momentum encoder failed");
				computed.privateAllocationBytes=actual;result=computed;
				diagnostics.commandCommitCount=0u;
				diagnostics.interstageFullGridTransferCount=0u;
				diagnostics.terminalStagingCount=0u;
				diagnostics.certifiedWorkingSetBytes=certifiedBytes;
				diagnostics.actualMetalAllocationBytes=actual;
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionMetalNonpressureMomentumRHSV2ResidentResult();
			diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
			return Fail(error,"V2 resident nonpressure momentum allocation failed");
		}
	}

	bool EvaluateFireProductionNonpressureMomentumRHSV2Metal(
		const FireProductionNonpressureMomentumRHSRequest& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionNonpressureMomentumRHSResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		try {
			if( !manifold.IsV2()||!manifold.Matches<RISE::FireManifoldV2>() )
				return Fail(error,"V2 Metal force requires a valid V2 FireManifoldDescriptor");
			if( !ValidateFireProductionFrozenForceRequest(request.force,error) ) return false;
			const FireProductionProjectionShape& shape=request.force.shape;
			const std::size_t cells=shape.CellCount();
			if( !request.bottomFuelMask.empty() ) {
				if( request.bottomFuelMask.size()!=shape.nx*shape.ny||
					request.force.boundary[4]!=FireProductionProjectionWall )
					return Fail(error,"V2 Metal force inlet mask shape or bed is invalid");
				for( const unsigned char v : request.bottomFuelMask ) if( v>1u )
					return Fail(error,"V2 Metal force inlet mask is nonbinary");
			}
			// V2 total-mixture conservation has identically zero phase source rate.
			if( !request.cellGasPhaseSourceRateKGPerM3S.empty() ) {
				if( request.cellGasPhaseSourceRateKGPerM3S.size()!=cells )
					return Fail(error,"V2 Metal force phase-source shape is invalid");
				for( const float v : request.cellGasPhaseSourceRateKGPerM3S )
					if( v!=0.0f ) return Fail(error,"V2 Metal force requires zero mixture phase-source rate");
			}
			const bool hasExternal=!request.externalMomentumRateKGPerM2S2[0].empty()||
				!request.externalMomentumRateKGPerM2S2[1].empty()||
				!request.externalMomentumRateKGPerM2S2[2].empty();
			std::array<std::vector<float>,3> canonicalExternal;
			if( hasExternal&&!CanonicalFireProductionExternalMomentumRate(shape,request.force.boundary,
				request.bottomFuelMask,request.externalMomentumRateKGPerM2S2,canonicalExternal,error) )
				return false;
			const bool hasInlet=!request.bottomFuelMask.empty();
			std::uint64_t certifiedBytes=0u;
			if( !FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(
				shape,manifold,certifiedBytes,hasInlet,hasExternal)||
				certifiedBytes>(UINT64_C(1)<<31u) )
				return Fail(error,"V2 Metal force working set exceeds two GiB");
			std::array<std::size_t,3> faceCounts={};std::size_t faces=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				faceCounts[axis]=FireProductionProjectionFaceCount(shape,axis);faces+=faceCounts[axis];
			}
			std::vector<float> packedDensity(faces),packedMomentum(faces),packedExternal;
			if( hasExternal ) packedExternal.resize(faces);
			std::size_t offset=0u;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				std::copy(request.force.faceDensityKGPerM3[axis].begin(),
					request.force.faceDensityKGPerM3[axis].end(),packedDensity.begin()+offset);
				std::copy(request.force.beginningMomentumKGPerM2S[axis].begin(),
					request.force.beginningMomentumKGPerM2S[axis].end(),packedMomentum.begin()+offset);
				if( hasExternal ) std::copy(canonicalExternal[axis].begin(),
					canonicalExternal[axis].end(),packedExternal.begin()+offset);
				offset+=faceCounts[axis];
			}
			ForceV2Context& context=ContextV2();
			if( !context.Valid() ) return Fail(error,context.error.c_str());
			@autoreleasepool {
				const std::size_t cellBytes=cells*sizeof(float),faceBytes=faces*sizeof(float);
				auto sharedBytes=[&](const void* src,std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithBytes:src length:bytes options:MTLResourceStorageModeShared];};
				auto sharedBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];};
				auto privateBuffer=[&](std::size_t bytes) -> id<MTLBuffer> {
					return [context.device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];};
				id<MTLBuffer> rhoUpload=sharedBytes(request.force.cellGasDensityKGPerM3.data(),cellBytes);
				id<MTLBuffer> nuUpload=sharedBytes(request.force.molecularKinematicViscosityM2PerS.data(),cellBytes);
				id<MTLBuffer> faceRhoUpload=sharedBytes(packedDensity.data(),faceBytes);
				id<MTLBuffer> momentumUpload=sharedBytes(packedMomentum.data(),faceBytes);
				id<MTLBuffer> rho=privateBuffer(cellBytes),nu=privateBuffer(cellBytes);
				id<MTLBuffer> faceRho=privateBuffer(faceBytes),momentum=privateBuffer(faceBytes);
				id<MTLBuffer> extUpload=hasExternal?sharedBytes(packedExternal.data(),faceBytes):nil;
				id<MTLBuffer> ext=hasExternal?privateBuffer(faceBytes):nil;
				const std::size_t burnerBytes=request.bottomFuelMask.size();
				id<MTLBuffer> burnerUpload=hasInlet?sharedBytes(request.bottomFuelMask.data(),burnerBytes):nil;
				id<MTLBuffer> burner=hasInlet?privateBuffer(burnerBytes):nil;
				id<MTLBuffer> stageEddy=sharedBuffer(cellBytes),stageMu=sharedBuffer(cellBytes);
				id<MTLBuffer> stageViscous=sharedBuffer(faceBytes),stageGravity=sharedBuffer(faceBytes);
				id<MTLBuffer> stageCombined=sharedBuffer(faceBytes);
				const id<MTLBuffer> baseBufs[]={rhoUpload,nuUpload,faceRhoUpload,momentumUpload,
					rho,nu,faceRho,momentum,stageEddy,stageMu,stageViscous,stageGravity,stageCombined};
				std::uint64_t actual=0u;
				for( id<MTLBuffer> b : baseBufs ) {
					if( !b ) return Fail(error,"V2 Metal force buffer allocation failed");
					actual+=[b allocatedSize];
				}
				if( hasExternal ) {
					if( !extUpload||!ext ) return Fail(error,"V2 Metal force external rate allocation failed");
					actual+=[extUpload allocatedSize]+[ext allocatedSize];
				}
				if( hasInlet ) {
					if( !burnerUpload||!burner ) return Fail(error,"V2 Metal force inlet mask allocation failed");
					actual+=[burnerUpload allocatedSize]+[burner allocatedSize];
				}
				id<MTLCommandBuffer> command=[context.queue commandBufferWithUnretainedReferences];
				if( !command ) return Fail(error,"V2 Metal force command allocation failed");
				const std::uint64_t beginningCommits=residentForceCommandCommitCount;
				const std::uint64_t beginningInterstage=residentForceInterstageFullGridReadCount;
				id<MTLBlitCommandEncoder> upload=[command blitCommandEncoder];
				if( !upload ) return Fail(error,"V2 Metal force upload encoder failed");
				{
					ResidentForceTransferScope transferScope(ResidentForceUploadTransfer);
					CopyResidentForceBuffer(upload,rhoUpload,0u,rho,0u,cellBytes);
					CopyResidentForceBuffer(upload,nuUpload,0u,nu,0u,cellBytes);
					CopyResidentForceBuffer(upload,faceRhoUpload,0u,faceRho,0u,faceBytes);
					CopyResidentForceBuffer(upload,momentumUpload,0u,momentum,0u,faceBytes);
					if( hasExternal ) CopyResidentForceBuffer(upload,extUpload,0u,ext,0u,faceBytes);
					if( hasInlet ) CopyResidentForceBuffer(upload,burnerUpload,0u,burner,0u,burnerBytes);
				}
				[upload endEncoding];
				FireProductionMetalNonpressureMomentumRHSV2ResidentInput rIn;
				rIn.shape=shape;rIn.ambientDensityKGPerM3=request.force.ambientDensityKGPerM3;
				rIn.vremanCoefficient=request.force.vremanCoefficient;
				rIn.gravityMPerS2=request.force.gravityMPerS2;rIn.boundary=request.force.boundary;
				rIn.commandBuffer=command;rIn.cellTotalDensityKGPerM3=rho;
				rIn.molecularKinematicViscosityM2PerS=nu;rIn.packedFaceTotalDensityKGPerM3=faceRho;
				rIn.packedMomentumKGPerM2S=momentum;rIn.bottomInletMask=burner;
				rIn.packedExternalMomentumRateKGPerM2S2=ext;
				FireProductionMetalNonpressureMomentumRHSV2ResidentResult rOut;
				FireProductionNonpressureMomentumRHSMetalDiagnostics rDiag;
				if( !EvaluateFireProductionNonpressureMomentumRHSV2MetalResident(rIn,manifold,rOut,rDiag,error) )
					return false;
				actual+=rDiag.actualMetalAllocationBytes;
				if( actual>certifiedBytes )
					return Fail(error,"V2 Metal force allocation exceeds working-set certificate");
				id<MTLBlitCommandEncoder> staging=[command blitCommandEncoder];
				if( !staging ) return Fail(error,"V2 Metal force staging encoder failed");
				{
					ResidentForceTransferScope transferScope(ResidentForceTerminalTransfer);
					CopyResidentForceBuffer(staging,rOut.eddyKinematicViscosityM2PerS,0u,stageEddy,0u,cellBytes);
					CopyResidentForceBuffer(staging,rOut.effectiveDynamicViscosityPaS,0u,stageMu,0u,cellBytes);
					CopyResidentForceBuffer(staging,rOut.stressMomentumRateKGPerM2S2,0u,stageViscous,0u,faceBytes);
					CopyResidentForceBuffer(staging,rOut.buoyancyMomentumRateKGPerM2S2,0u,stageGravity,0u,faceBytes);
					CopyResidentForceBuffer(staging,rOut.combinedMomentumRateKGPerM2S2,0u,stageCombined,0u,faceBytes);
				}
				[staging endEncoding];
				CommitResidentForceCommand(command);[command waitUntilCompleted];
				if( [command status]!=MTLCommandBufferStatusCompleted )
					return Fail(error,MetalError("V2 Metal force command failed",[command error]).c_str());
				FireProductionNonpressureMomentumRHSResult computed;
				const float* eddyPtr=static_cast<const float*>(ResidentForceBufferContents(stageEddy,ResidentForceTerminalAccess));
				const float* muPtr=static_cast<const float*>(ResidentForceBufferContents(stageMu,ResidentForceTerminalAccess));
				const float* viscPtr=static_cast<const float*>(ResidentForceBufferContents(stageViscous,ResidentForceTerminalAccess));
				const float* gravPtr=static_cast<const float*>(ResidentForceBufferContents(stageGravity,ResidentForceTerminalAccess));
				const float* combPtr=static_cast<const float*>(ResidentForceBufferContents(stageCombined,ResidentForceTerminalAccess));
				computed.eddyKinematicViscosityM2PerS.assign(eddyPtr,eddyPtr+cells);
				computed.effectiveDynamicViscosityPaS.assign(muPtr,muPtr+cells);
				offset=0u;
				for( unsigned int axis=0u;axis<3u;++axis ) {
					const std::size_t count=faceCounts[axis];
					computed.stressMomentumRateKGPerM2S2[axis].assign(viscPtr+offset,viscPtr+offset+count);
					computed.buoyancyMomentumRateKGPerM2S2[axis].assign(gravPtr+offset,gravPtr+offset+count);
					computed.phaseSourceMomentumRateKGPerM2S2[axis].assign(count,0.0f);
					computed.combinedMomentumRateKGPerM2S2[axis].assign(combPtr+offset,combPtr+offset+count);
					offset+=count;
				}
				auto allFinite=[](const std::vector<float>& v){
					for( const float x : v ) if( !std::isfinite(x) ) return false;
					return true;
				};
				if( !allFinite(computed.eddyKinematicViscosityM2PerS)||
					!allFinite(computed.effectiveDynamicViscosityPaS) )
					return Fail(error,"V2 Metal force produced nonfinite viscosity");
				for( unsigned int axis=0u;axis<3u;++axis ) if(
					!allFinite(computed.stressMomentumRateKGPerM2S2[axis])||
					!allFinite(computed.buoyancyMomentumRateKGPerM2S2[axis])||
					!allFinite(computed.combinedMomentumRateKGPerM2S2[axis]) )
					return Fail(error,"V2 Metal force produced nonfinite momentum rate");
				diagnostics.commandCommitCount=static_cast<std::uint32_t>(
					residentForceCommandCommitCount-beginningCommits);
				diagnostics.interstageFullGridTransferCount=static_cast<std::uint32_t>(
					residentForceInterstageFullGridReadCount-beginningInterstage);
				diagnostics.terminalStagingCount=1u;
				diagnostics.certifiedWorkingSetBytes=certifiedBytes;
				diagnostics.actualMetalAllocationBytes=actual;
				diagnostics.deviceElapsedMS=([command GPUEndTime]-[command GPUStartTime])*1000.0;
				if( diagnostics.interstageFullGridTransferCount!=0u )
					return Fail(error,"V2 Metal force recorded unexpected interstage transfer");
				result=std::move(computed);
			}
			if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionNonpressureMomentumRHSResult();
			diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
			return Fail(error,"V2 Metal force allocation failed");
		}
	}

}
