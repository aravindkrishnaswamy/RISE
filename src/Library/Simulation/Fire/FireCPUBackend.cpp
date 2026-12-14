//////////////////////////////////////////////////////////////////////
//
//  FireCPUBackend.cpp - the CPU backend of the fire.methane production step
//  (simulation M8, part A).  See FireCPUBackend.h.
//
//  Compiled without fast-math or FP contraction like the fire driver and the
//  CPU owner it calls (build/make/rise/Makefile per-file rules).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireCPUBackend.h"
#include "FireRunHostMemory.h"
#include "../../Utilities/FireCase.h"
#include "../../Utilities/FireFastMode.h"
#include "../../Utilities/FireProductionAdvection.h"
#include "../../Utilities/FireProductionTransport.h"
#include "../../Utilities/FireProductionSourceV2.h"
#include "../../Utilities/FireSimulationRecords.h"
#include "../../Utilities/RISECBOR64.h"
#include "../../../../tools/fire_simulator_core.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <sstream>
#include <iomanip>
#include <string>
#include <thread>
#include <vector>

namespace RISE
{
	namespace
	{
		bool Fail(std::string* error,const std::string& message)
		{
			if(error)*error=message;
			return false;
		}

		// Runs body(begin,end) over [0,count) in at most `workers` contiguous slices of at
		// least 4096 indices on the persistent fire CPU pool (FireProductionCPUParallelFor:
		// no thread is created per call; a call from inside a slice runs serially). Every
		// slice writes disjoint outputs, so the result does not depend on `workers`.
		template<class Body>
		void ParallelSlices(const std::size_t count,const unsigned int workers,const Body& body)
		{
			const FireProductionCPUParallelScope scope(workers==0u?1u:workers);
			FireProductionCPUParallelFor(count,[&body](const std::size_t begin,const std::size_t end){
				body(begin,end);},4096u);
		}

		// The resident transport authority on the CPU: Vreman eddy viscosity and the
		// effective diffusivity/conductivity of the stage state, plus the molecular
		// kinematic viscosity the stress operator consumes.  Same evaluation as the
		// r190 calibration reference (tests/FireSequenceTest.cpp ResidentOwnerTransportFP32),
		// which the Metal transport authority is qualified against.
		const FireSimulationMethaneRecord* ResolveCPUFuel(
			const RISECBOR64::Bytes& caseEnvelope,std::string* error)
		{
			FireCase::RecordV1 structuralCase;std::string structuralError;
			if(!FireCase::ValidateEnvelopeV1(caseEnvelope,structuralCase,structuralError)){
				if(error)*error="CPU fire owner case envelope is invalid: "+structuralError;
				return nullptr;
			}
			const FireSimulationMethaneRecord* fuel=
				FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
					structuralCase.authored.fuelRecordId);
			if(!fuel){
				if(error)*error="CPU fire owner fuel record is unknown";
				return nullptr;
			}
			return fuel;
		}

		class CPUTransportProvider final : public FireProductionProjectedHeunTransportProvider
		{
		public:
			CPUTransportProvider(const FireProductionResidentPhysicalFluxComparatorRequest& fixture,
				const FireSimulationMethaneRecord& fuel,
				const FireSimulationTransportRecord& transport,
				const unsigned int workers) : fixture_(fixture),fuel_(fuel),transport_(transport),
				workers_(workers==0u?1u:workers) {}
			bool Evaluate(const FireProductionProjectedHeunTransportContext& context,
				FireProductionProjectedHeunTransportCoefficients& result,std::string* error) const override
			{
				using namespace RISE::FireSim;
				const FireProductionProjectionShape& sourceShape=fixture_.transport.shape;
				const std::size_t cells=sourceShape.CellCount();
				if(!context.conservativeValues||context.conservativeValues->size()!=9u*cells||
					!context.temperatureK||context.temperatureK->size()!=cells||
					!context.projectedVelocityMPerS)return Fail(error,"CPU fire transport context is malformed");
				PeriodicMACShape shape;shape.nx=sourceShape.nx;shape.ny=sourceShape.ny;
				shape.nz=sourceShape.nz;shape.cellWidthM=sourceShape.cellWidthM;
				std::vector<ConservativeVector> state(cells);
				ParallelSlices(cells,workers_,[&](const std::size_t begin,const std::size_t end){
					for(std::size_t cell=begin;cell<end;++cell)for(std::size_t component=0u;component<9u;++component)
						state[cell][component]=(*context.conservativeValues)[component*cells+cell];});
				std::vector<double> temperature(context.temperatureK->begin(),context.temperatureK->end());
				OpenMACField3D velocity;for(unsigned int axis=0u;axis<3u;++axis)
					velocity.component[axis].assign((*context.projectedVelocityMPerS)[axis].begin(),
						(*context.projectedVelocityMPerS)[axis].end());
				OpenBoundaryConfig3D boundary;
				for(unsigned int side=0u;side<6u;++side)boundary.kind[side]=
					fixture_.transport.boundary[side]==FireProductionProjectionPressureOpen?
						PressureOpenBoundary3D:AdiabaticWallBoundary3D;
				boundary.sideWallMinZ=fixture_.transport.shape.sideWallMinZ;
				for(std::size_t component=0u;component<9u;++component){
					boundary.ambientState[component]=fixture_.ambient[component];
					boundary.injectedState[component]=fixture_.ambient[component];}
				boundary.ambientDensityKGPerM3=0.0;for(std::size_t component=1u;component<=6u;++component)
					boundary.ambientDensityKGPerM3+=fixture_.ambient[component];
				boundary.injectedGasDensityKGPerM3=boundary.ambientDensityKGPerM3;
				boundary.fuelMassFluxKGPerM2S=0.0;boundary.velocityToleranceMPerS=0.0;
				boundary.pressureTolerancePa=1.0e-3;
				if(boundary.kind[4]==AdiabaticWallBoundary3D){
					boundary.bottomFuelMask.resize(fixture_.transport.fuelInletBoundaryFace[4].size());
					for(std::size_t face=0u;face<boundary.bottomFuelMask.size();++face)
						boundary.bottomFuelMask[face]=fixture_.transport.fuelInletBoundaryFace[4][face]!=0u;
					boundary.bottomFuelMassFluxKGPerM2S.assign(boundary.bottomFuelMask.size(),0.0);}
				if(!fixture_.bottomFuelMassFluxKGPerM2S.empty()){
					boundary.bottomFuelMassFluxKGPerM2S.assign(fixture_.bottomFuelMassFluxKGPerM2S.begin(),
						fixture_.bottomFuelMassFluxKGPerM2S.end());
					boundary.injectedGasDensityKGPerM3=0.0;
					for(std::size_t component=0u;component<9u;++component){
						boundary.injectedState[component]=fixture_.injectedConservative[component];
						if(component>=1u&&component<=6u)boundary.injectedGasDensityKGPerM3+=
							fixture_.injectedConservative[component];}
				}
				std::vector<CellMolecularTransportEvaluation> molecular;
				std::vector<double> diffusivity,conductivity,effectiveViscosity;
				if(!BuildCellMolecularTransportEvaluations3D(state,temperature,
					fuel_,transport_,
					FireStateProducerPrecision::Binary32,molecular,error,workers_))return false;
				if(!BuildOpenStageTransport3D(shape,state,temperature,velocity,boundary,false,
					fuel_,transport_,
					FireStateProducerPrecision::Binary32,diffusivity,conductivity,effectiveViscosity,error,
					workers_,&molecular))return false;
				result.stage=context.stage;result.attemptIdentity=context.attemptIdentity;
				result.parentCandidateIdentity=context.parentCandidateIdentity;
				result.projectionIdentity=context.projectionIdentity;
				result.diffusivityM2PerS.resize(diffusivity.size());
				for(std::size_t i=0u;i<diffusivity.size();++i)
					result.diffusivityM2PerS[i]=static_cast<float>(diffusivity[i]);
				result.conductivityWPerMK.resize(conductivity.size());
				for(std::size_t i=0u;i<conductivity.size();++i)
					result.conductivityWPerMK[i]=static_cast<float>(conductivity[i]);
				result.molecularKinematicViscosityM2PerS.resize(cells);
				for(std::size_t cell=0u;cell<cells;++cell){double density=0.0;
					for(std::size_t component=1u;component<=6u;++component)density+=state[cell][component];
					result.molecularKinematicViscosityM2PerS[cell]=static_cast<float>(
						molecular[cell].molecularViscosityPaS/density);}
				result.publicationIdentity=FireProductionProjectedHeunTransportPublicationIdentity(
					context,result);
				if(error)error->clear();return true;
			}
		private:
			const FireProductionResidentPhysicalFluxComparatorRequest& fixture_;
			const FireSimulationMethaneRecord& fuel_;
			const FireSimulationTransportRecord& transport_;
			unsigned int workers_;
		};

		// The Metal owner request (what the driver builds) -> the CPU owner request.
		// The scalar, physical and force contracts carry the same boundary, ambient,
		// burner and record-derived operands the Metal owner derives internally.
		bool BuildCPUOwnerRequest(const FireProductionProjectedHeunMetalOwnerRequest& metal,
			FireProductionProjectedHeunOwnerRequest& owner,std::string* error)
		{
			owner=FireProductionProjectedHeunOwnerRequest();
			const auto& eos=metal.lineage.eos;const auto& flux=eos.physicalFlux;
			const FireProductionProjectionShape& shape=flux.transport.shape;
			const FireSimulationMethaneRecord* pFuel=ResolveCPUFuel(eos.caseRecordEnvelope,error);
			if(!pFuel)return false;
			const FireSimulationMethaneRecord& fuel=*pFuel;
			owner.attemptIdentity=metal.lineage.frozenSource.AttemptIdentity();
			owner.source=metal.lineage.frozenSource;
			owner.caseRecordEnvelope=eos.caseRecordEnvelope;
			owner.physicalContract.fuelRecordId=fuel.RecordId();
			owner.beginningConservativeValues=flux.transport.conservativeValues;
			owner.scalarContract.shape=shape;owner.physicalContract.shape=shape;owner.forceContract.shape=shape;
			owner.scalarContract.timeStepS=eos.candidateTimeStepS;owner.forceContract.timeStepS=eos.candidateTimeStepS;
			owner.scalarContract.boundary=flux.transport.boundary;
			owner.physicalContract.boundary=flux.transport.boundary;
			owner.forceContract.boundary=flux.transport.boundary;
			owner.scalarContract.ambient=flux.ambient;owner.physicalContract.ambient=flux.ambient;
			owner.scalarContract.nullity=flux.nullity;
			owner.scalarContract.nullspaceBasis=flux.nullspaceBasis;
			owner.scalarContract.coordinateProjector=flux.coordinateProjector;
			std::array<double,7> minimum{},maximum{};std::string recordError;
			if(!fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(fuel.TemperatureMinK(),minimum.data(),
				minimum.size(),&recordError)||!fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(
				fuel.TemperatureMaxK(),maximum.data(),maximum.size(),&recordError))
				return Fail(error,"CPU fire owner enthalpy bounds are unavailable: "+recordError);
			for(std::size_t species=0u;species<7u;++species){
				owner.scalarContract.enthalpyBoundsJPerKG[species]=static_cast<float>(minimum[species]);
				owner.scalarContract.enthalpyBoundsJPerKG[7u+species]=static_cast<float>(maximum[species]);}
			const FireAcceptedStateFeasibilityEnvelope& envelope=fuel.AcceptedStateFeasibilityEnvelope();
			owner.scalarContract.feasibilityFactor=static_cast<float>(envelope.kappaEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			owner.scalarContract.assemblyReserveFactor=static_cast<float>(envelope.remapFactorEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			owner.physicalContract.ambientTemperatureK=flux.ambientTemperatureK;
			owner.forceContract.ambientDensityKGPerM3=metal.ambientDensityKGPerM3;
			owner.forceContract.vremanCoefficient=metal.vremanCoefficient;
			owner.forceContract.gravityMPerS2=metal.gravityMPerS2;
			owner.beginningMomentumKGPerM2S=metal.beginningMomentumKGPerM2S;
			owner.projectionTolerancePerS=metal.projectionTolerancePerS;
			owner.endpointVelocityToleranceMPerS=metal.endpointVelocityToleranceMPerS;
			owner.maximumPicardIterations=metal.maximumPicardIterations;
			owner.externalMomentumRateKGPerM2S2=metal.externalMomentumRateKGPerM2S2;
			if(!flux.bottomFuelMassFluxKGPerM2S.empty()){
				owner.scalarContract.bottomFuelMask=flux.transport.fuelInletBoundaryFace[4];
				owner.physicalContract.bottomFuelMask=owner.scalarContract.bottomFuelMask;
				owner.scalarContract.bottomFuelMassFluxKGPerM2S=flux.bottomFuelMassFluxKGPerM2S;
				owner.physicalContract.bottomFuelMassFluxKGPerM2S=flux.bottomFuelMassFluxKGPerM2S;
				owner.scalarContract.injectedConservative=flux.injectedConservative;
				owner.physicalContract.injectedConservative=flux.injectedConservative;
			}
			// r264: the Metal owner's default carrier; RISE_FIRE_LIMITED_MOMENTUM_CARRIER=1
			// selects the accepted (limited) carrier on both backends.
			const FireRunConfig& config=FireRunConfig::Or(metal.runConfig);
			owner.centeredMomentumCarrier=!FireSim::FireLimitedMomentumCarrier(config);
			// The resident owner's projection schedule (17 V-cycles with an open boundary,
			// doubled while validation fails), not the standalone 16.
			owner.residentProjectionSchedule=true;
			// Fast mode's early V-cycle stop, as the Metal owner's resident projection.
			owner.fastAdaptiveVCycles=FireSim::FireFastAdaptiveVCycles(config);
			// M8d: the canonical accepted-state inversion over the case bounds (solver spec
			// r74), as the source build and the Metal owner's EOS invert, in the EOS
			// acceptance and the R1 base target alike (results section 12.1).
			FireCase::RecordV1 sealedCase;std::string caseError;
			if(!FireCase::ValidateMethaneEnvelopeV1(eos.caseRecordEnvelope,fuel,sealedCase,caseError))
				return Fail(error,"CPU fire owner case record is invalid: "+caseError);
			owner.physicalContract.canonicalInversionLowerK=sealedCase.derived.pilotAmbientTemperatureK;
			owner.physicalContract.canonicalInversionUpperK=sealedCase.derived.maximumAcceptedTemperatureK;
			owner.workingSetLimitBytes=FireRun::FireCPUBackendHostCeilingBytes();
			if(owner.workingSetLimitBytes==0u)return Fail(error,"CPU fire owner: host memory size is unknown");
			return true;
		}

		bool HexToBytes(const std::string& hex,unsigned char* out)
		{
			if(hex.size()!=64u)return false;
			auto nibble=[](const char c)->int{return c>='0'&&c<='9'?c-'0':(c>='a'&&c<='f'?c-'a'+10:
				(c>='A'&&c<='F'?c-'A'+10:-1));};
			for(std::size_t i=0u;i<32u;++i){const int high=nibble(hex[2u*i]),low=nibble(hex[2u*i+1u]);
				if(high<0||low<0)return false;out[i]=static_cast<unsigned char>((high<<4)|low);}
			return true;
		}

		std::string FloatsSHA256(const std::vector<float>& values)
		{
			return RISECBOR64::SHA256Hex(reinterpret_cast<const unsigned char*>(values.data()),
				values.size()*sizeof(float));
		}

		// Diagnostic only (RISE_FIRE_CPU_BISECT=1; docs/SIMULATION_SOLVER_CONTRACT.md section 12):
		// the Metal owner is run on the same request with its qualification trace, and every
		// operand of every Picard-map evaluation is compared with the CPU owner's trace, as
		// FireSequenceTest --fire-production-burner-bisect does on its fixture.  Prints only;
		// the CPU result published is the one computed without reference to Metal.
		void PrintBisect(const FireRunConfig& config,const FireProductionProjectedHeunMetalOwnerRequest& request,
			const FireProductionProjectedHeunOwnerResult& owner)
		{
			const FireProductionProjectionShape& shape=request.lineage.eos.physicalFlux.transport.shape;
			const std::size_t cells=shape.CellCount();
			auto traced=request;traced.qualificationCaptureIterationTrace=true;
			traced.qualificationProductionStageTokens=true;
			FireProductionProjectedHeunMetalOwnerResult metal;std::string error;
			if(!AttemptFireProductionProjectedHeunMetalOwner(traced,metal,&error)){
				std::fprintf(stderr,"BISECT_CPU metal_trace_refused=%s\n",error.c_str());return;}
			std::fprintf(stderr,"BISECT_CPU final_state_equal=%d\n",metal.conservativeValues==owner.conservativeValues?1:0);
			const FireSimulationMethaneRecord* pBisectFuel=
				ResolveCPUFuel(request.lineage.eos.caseRecordEnvelope,nullptr);
			const FireSimulationMethaneRecord& bisectFuel=
				pBisectFuel?*pBisectFuel:FireSimulationMethaneRecord::PhysicalV1();
			FireCase::RecordV1 sealedCase;std::string caseError;
			FireCase::ValidateMethaneEnvelopeV1(request.lineage.eos.caseRecordEnvelope,
				bisectFuel,sealedCase,caseError);
			const double caseLowerK=sealedCase.derived.pilotAmbientTemperatureK,
				caseUpperK=sealedCase.derived.maximumAcceptedTemperatureK;
			const char* dumpName=config.Get(FireRunSetting::CPUBisectDump);
			const double dumpRel=config.IsSet(FireRunSetting::CPUBisectDumpRel)?
				std::atof(config.Get(FireRunSetting::CPUBisectDumpRel)):0.0;
			auto where=[&](const std::size_t index,const std::size_t size)->std::string{
				std::ostringstream out;
				if(size%cells==0u){const std::size_t c=index%cells;out<<"c"<<index/cells<<"("<<c%shape.nx<<","
					<<(c/shape.nx)%shape.ny<<","<<c/(shape.nx*shape.ny)<<")";}
				else out<<"i"<<index;
				return out.str();};
			auto faceWhere=[&](const unsigned int axis,const std::size_t face)->std::string{
				const std::size_t nx=shape.nx+(axis==0u?1u:0u),ny=shape.ny+(axis==1u?1u:0u);
				std::ostringstream out;out<<"a"<<axis<<"("<<face%nx<<","<<(face/nx)%ny<<","<<face/(nx*ny)<<")";
				return out.str();};
			const FireProductionProjectedHeunCoupledStageResult* stages[3]={&owner.r0,&owner.r1,&owner.r2};
			for(unsigned int stage=0u;stage<3u;++stage){
				const auto& mt=metal.qualificationIterationTrace[stage];const auto& ct=stages[stage]->qualificationIterationTrace;
				std::fprintf(stderr,"BISECT_CPU stage=R%u metal_iterations=%zu cpu_iterations=%zu metal_accepted=%u cpu_accepted=%u\n",
					stage,mt.size(),ct.size(),metal.acceptedPicardIterations[stage],stages[stage]->acceptedIterationCount);
				for(std::size_t k=0u;k<std::min(mt.size(),ct.size());++k){
					const auto& m=mt[k];const auto& c=ct[k];
					auto report=[&](const char* name,const std::vector<float>& a,const std::vector<float>& b,
						const std::function<std::string(std::size_t)>& at){
						if(a.empty()&&b.empty())return;
						if(a.size()!=b.size()){std::fprintf(stderr,"BISECT_CPU R%u it=%d %s size_metal=%zu size_cpu=%zu\n",
							stage,static_cast<int>(m.iteration),name,a.size(),b.size());return;}
						double diff=0.0,scale=0.0;std::size_t unequal=0u,worst=0u;
						for(std::size_t i=0u;i<a.size();++i){const double d=std::fabs(double(a[i])-double(b[i]));
							if(d>diff){diff=d;worst=i;}scale=std::max(scale,std::fabs(double(b[i])));
							if(std::memcmp(&a[i],&b[i],sizeof(float))!=0)++unequal;}
						std::fprintf(stderr,"BISECT_CPU R%u it=%d %-28s n=%7zu unequal=%7zu metal_cpu=%.3e scale=%.3e rel=%.3e at %s "
							"metal=%.9g cpu=%.9g\n",stage,static_cast<int>(m.iteration),name,a.size(),unequal,diff,scale,
							scale>0.0?diff/scale:0.0,unequal?at(worst).c_str():"-",a.empty()?0.0:double(a[worst]),
							b.empty()?0.0:double(b[worst]));
						if(dumpName&&std::strcmp(dumpName,name)==0){unsigned int shown=0u;
							for(std::size_t i=0u;i<a.size()&&shown<40u;++i)if(a[i]!=b[i]&&
								std::fabs(double(a[i])-double(b[i]))>dumpRel*scale){++shown;
								std::fprintf(stderr,"BISECT_CPU_DUMP R%u it=%d %s %s metal=%.9g cpu=%.9g\n",stage,
									static_cast<int>(m.iteration),name,at(i).c_str(),double(a[i]),double(b[i]));
								// A per-cell operand: also the cell's accepted tuple on both sides.
								if(a.size()==cells&&m.acceptedConservativeValues.size()==9u*cells&&
									c.acceptedConservativeValues.size()==9u*cells){
									std::fprintf(stderr,"BISECT_CPU_TUPLE metal");
									for(std::size_t q=0u;q<9u;++q)std::fprintf(stderr," %a",
										double(m.acceptedConservativeValues[q*cells+i]));
									std::fprintf(stderr,"\nBISECT_CPU_TUPLE cpu  ");
									for(std::size_t q=0u;q<9u;++q)std::fprintf(stderr," %a",
										double(c.acceptedConservativeValues[q*cells+i]));
									std::fprintf(stderr,"\n");
									// The canonical inversion of the CPU tuple over both brackets, and in binary64.
									std::array<double,9> tuple={{}};
									for(std::size_t q=0u;q<9u;++q)tuple[q]=double(c.acceptedConservativeValues[q*cells+i]);
									const FireSimulationMethaneRecord& fuel=bisectFuel;
									double t[2]={0.0,0.0},r[2]={0.0,0.0};
									fuel.InvertAcceptedConservativeStateByComponentOrder(tuple.data(),9u,fuel.TemperatureMinK(),
										fuel.TemperatureMaxK(),FireStateProducerPrecision::Binary32,t[0],r[0],0);
									fuel.InvertAcceptedConservativeStateByComponentOrder(tuple.data(),9u,caseLowerK,caseUpperK,
										FireStateProducerPrecision::Binary32,t[1],r[1],0);
									// The lower-endpoint snap band of each bracket: E <= E(lower) + kappa eps32 scale.
									auto band=[&](const double lower,const double upper){
										std::array<double,7> hl{},hu{};
										fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(lower,hl.data(),7u,0);
										fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(upper,hu.data(),7u,0);
										double el=0.0,scale=std::fabs(tuple[8]);
										for(std::size_t q=0u;q<7u;++q){el+=tuple[1u+q]*hl[q];
											scale+=std::fabs(hl[q]*tuple[1u+q])+std::fabs(hu[q]*tuple[1u+q]);}
										return el+fuel.AcceptedStateFeasibilityEnvelope().kappaEpsilon32*
											double(std::numeric_limits<float>::epsilon())*std::max(1.0,scale);};
									std::fprintf(stderr,"BISECT_CPU_INVERSION E=%.9g record32 T=%.9g ratio=%.9g snap_below=%.6g "
										"case32 T=%.9g ratio=%.9g snap_below=%.6g\n",tuple[8],t[0],r[0],
										band(fuel.TemperatureMinK(),fuel.TemperatureMaxK()),t[1],r[1],band(caseLowerK,caseUpperK));}}}};
					auto cell=[&](const char* name,const std::vector<float>& a,const std::vector<float>& b){
						report(name,a,b,[&](const std::size_t i){return where(i,a.size());});};
					auto face=[&](const char* name,const std::array<std::vector<float>,3>& a,
						const std::array<std::vector<float>,3>& b){
						for(unsigned int axis=0u;axis<3u;++axis){const std::string label=std::string(name)+"["+
							std::to_string(axis)+"]";report(label.c_str(),a[axis],b[axis],
							[&](const std::size_t i){return faceWhere(axis,i);});}};
					std::size_t classDiff=0u,nextDiff=0u;std::string classes;
					for(unsigned int side=0u;side<6u;++side){
						for(std::size_t f=0u;f<m.activeClass[side].size()&&f<c.activeClass[side].size();++f)
							if(m.activeClass[side][f]!=c.activeClass[side][f]){++classDiff;
								if(classes.size()<200u)classes+=" s"+std::to_string(side)+"f"+std::to_string(f);}
						for(std::size_t f=0u;f<m.nextActiveClass[side].size()&&f<c.nextActiveClass[side].size();++f)
							if(m.nextActiveClass[side][f]!=c.nextActiveClass[side][f])++nextDiff;}
					std::fprintf(stderr,"BISECT_CPU R%u it=%d activeClass differ=%zu next_differ=%zu%s\n",stage,
						static_cast<int>(m.iteration),classDiff,nextDiff,classes.c_str());
					cell("transportConservative",m.transportConservativeValues,c.transportConservativeValues);
					cell("transportTemperatureK",m.transportTemperatureK,c.transportTemperatureK);
					cell("gasDensity",m.gasDensityKGPerM3,c.gasDensityKGPerM3);
					cell("diffusivity",m.diffusivityM2PerS,c.diffusivityM2PerS);
					cell("conductivity",m.conductivityWPerMK,c.conductivityWPerMK);
					cell("molecularNu",m.molecularKinematicViscosityM2PerS,c.molecularKinematicViscosityM2PerS);
					cell("projectionTargetPerS",m.projectionTargetPerS,c.projectionTargetPerS);
					face("provisionalMomentum",m.provisionalMomentumKGPerM2S,c.provisionalMomentumKGPerM2S);
					face("projectedVelocity",m.projectedVelocityMPerS,c.projectedVelocityMPerS);
					face("faceDensity",m.faceDensityKGPerM3,c.faceDensityKGPerM3);
					cell("scalarLowFlux",m.scalarLowFlux,c.scalarLowFlux);
					cell("scalarFluxDelta",m.scalarFluxDelta,c.scalarFluxDelta);
					cell("physicalMassFlux",m.physicalMassFluxKGPerM2S,c.physicalMassFluxKGPerM2S);
					cell("physicalEnergyFlux",m.physicalEnergyFluxWPerM2,c.physicalEnergyFluxWPerM2);
					face("sharedFaceAlpha",m.sharedFaceAlpha,c.sharedFaceAlpha);
					cell("acceptedConservative",m.acceptedConservativeValues,c.acceptedConservativeValues);
					cell("representedPressureRatio",m.representedPressureRatio,c.representedPressureRatio);
					cell("producedTargetPerS",m.producedTargetPerS,c.producedTargetPerS);
					face("advectionMomentumRate",m.advectionMomentumRateKGPerM2S2,c.advectionMomentumRateKGPerM2S2);
					face("buoyancyMomentumRate",m.buoyancyMomentumRateKGPerM2S2,c.buoyancyMomentumRateKGPerM2S2);
					face("stressMomentumRate",m.stressMomentumRateKGPerM2S2,c.stressMomentumRateKGPerM2S2);
					face("phaseSourceMomentumRate",m.phaseSourceMomentumRateKGPerM2S2,c.phaseSourceMomentumRateKGPerM2S2);
					face("nextCandidateMomentum",m.nextCandidateMomentumKGPerM2S,c.nextCandidateMomentumKGPerM2S);
					face("heunR0AdvectionRate",m.heunR0AdvectionRateKGPerM2S2,c.heunR0AdvectionRateKGPerM2S2);
				}
			}
		}
	}

	namespace FireRun
	{
		bool FireCPUBackendRequested(const FireRunConfig& config)
		{
			return config.Is(FireRunSetting::Backend,"cpu");
		}

		bool FireCPUBackendOptionsSupported(const FireRunConfig& config,std::string& reason)
		{
			// The Metal parsers' own enabling values (FireProductionForceMac.mm,
			// FireProductionAdvectionMac.mm); any other value leaves Metal at its default.
			using S=FireRunSetting;
			if(config.Is(S::CompactViscousStencil,"1")){
				reason="the CPU fire backend does not implement the r271 compact viscous stencil "
					"(compact_viscous_stencil, and near_wall_wale, hyper_vreman, vreman_zone that need it)";
				return false;}
			if(FireCase::ProductionScalarVremanOverride(config)>=0.0f){
				reason="the CPU fire backend does not implement the scalar Vreman coefficient override (scalar_vreman_cv)";
				return false;}
			if(config.Is(S::FCTAlphaOne,"1")||config.Is(S::FCTAlphaOne,"0")){
				reason="the CPU fire backend does not implement the forced FCT alpha (fct_alpha)";return false;}
			if(config.Is(S::ScalarSlope,"central")||config.Is(S::ScalarSlope,"superbee")){
				reason="the CPU fire backend does not implement the scalar slope variants (scalar_slope)";return false;}
			if(config.Is(S::WallSlope,"linear")){
				reason="the CPU fire backend does not implement the linear wall slope (wall_slope)";return false;}
			reason.clear();return true;
		}

		bool FireCPUBackendWorkingSetBytes(const FireProductionProjectionShape& shape,std::uint64_t& bytes)
		{
			bytes=0u;std::uint64_t owner=0u;
			if(!FireProductionProjectedHeunCPUOwnerWorkingSetBytes(shape,owner,true))return false;
			const std::uint64_t cells=shape.CellCount();
			const std::uint64_t faces=FireProductionProjectionFaceCount(shape,0u)+
				FireProductionProjectionFaceCount(shape,1u)+FireProductionProjectionFaceCount(shape,2u);
			// The adapter's copy of the owner request (state, source seal and momentum), the
			// transport provider's binary64 stage copies (state, temperature, velocity,
			// three coefficient fields and the per-cell transport records), the published
			// result and the fast-mode budget packet.
			const std::uint64_t request=(9u*cells+40u*cells+3u*faces)*sizeof(float);
			const std::uint64_t transport=(9u+1u+3u)*cells*sizeof(double)+3u*faces*sizeof(double)+
				cells*256u;
			const std::uint64_t publication=(9u*cells+12u*faces+4u*cells)*sizeof(float)+
				(26u*faces)*sizeof(float);
			// M8d: the certified mode's exact stage-identity memo (three retained flux-stage
			// payload copies, FireProductionTransport.cpp HeunFluxStageIdentity).
			std::uint64_t stage=0u;
			if(!QueryFireProductionScalarHeunFluxStageCPUPayloadBytes(shape,stage,0,true)||stage>UINT64_MAX/3u)
				return false;
			const std::uint64_t memo=3u*stage;
			if(owner>UINT64_MAX-request-transport-publication-memo)return false;
			bytes=owner+request+transport+publication+memo;
			return true;
		}

		std::uint64_t FireCPUBackendHostCeilingBytes()
		{
			const std::uint64_t physical=FireRunHostMemory::PhysicalBytes();
			return physical==0u?0u:std::min(physical/2u,UINT64_C(32)<<30u);
		}

		bool FireCPUBackendAdmits(const FireProductionProjectionShape& shape,std::string& reason)
		{
			std::uint64_t bytes=0u;
			if(!FireCPUBackendWorkingSetBytes(shape,bytes)){reason="the CPU fire step working set cannot be "
				"computed for this grid";return false;}
			const std::uint64_t ceiling=FireCPUBackendHostCeilingBytes();
			if(ceiling==0u){reason="the CPU fire backend needs the host memory size, unknown here";return false;}
			// The production host policy also reserves 2 GiB for scratch and checkpoints.
			if(bytes>ceiling||ceiling-bytes<(UINT64_C(2)<<30u)){std::ostringstream out;
				out<<std::setprecision(3)<<"the CPU fire step needs "<<static_cast<double>(bytes)/1073741824.0
					<<" GiB plus 2 GiB of scratch, above this host's "<<static_cast<double>(ceiling)/1073741824.0
					<<" GiB ceiling (half of physical memory, at most 32 GiB)";
				reason=out.str();return false;}
			reason.clear();return true;
		}

		bool FireCPUBackendWorkingSetBytesV2(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,std::uint64_t& bytes)
		{
			bytes=0u;
			if(!manifold.IsV2()||!manifold.Matches<FireManifoldV2>()||shape.CellCount()==0u)return false;
			const std::uint64_t cells=shape.CellCount(),bedFaces=static_cast<std::uint64_t>(shape.nx)*shape.ny;
			const std::uint64_t faces=FireProductionProjectionFaceCount(shape,0u)+
				FireProductionProjectionFaceCount(shape,1u)+FireProductionProjectionFaceCount(shape,2u);
			const std::uint64_t d=manifold.CellStateWords(),m=manifold.massStateDimension,
				rows=manifold.inequalityRows;
			// Binary32 words live at the step's peak (the R2 endpoint stage, with
			// R0, R1, the averaged stage and the Heun solve retained):
			//  request   Q^n, source, T, S_div, rho_inj and bed, momentum, external rate;
			//  stage     (R0, R1, endpoint) per face: composite low/delta 2D, f_N M,
			//            energy, the four advective carriers and the two physical
			//            ones, the solve's own low/delta copy 2D, alpha and its gas and
			//            total fluxes, the projection (9 face fields), the stage
			//            velocity and the nonpressure rates (12); per cell: the
			//            scalar request copy and the solve's low/accepted (4D), the
			//            13 limiter ratios, transport (3 binary32 + 2 binary64),
			//            rho_tot, target, projection cells;
			//  averaged  one more flux stage; Heun solve 2D faces + 4D cells + rows;
			//  transient the compose's advective pair and f_N (2D + M + 3 faces)
			//            and the limiter's six correction fields (6D cells);
			//  result    Q^{n+1}, T, p/p0, endpoint projection and carrier.
			const std::uint64_t stageFaceWords=2u*d+m+1u+6u+2u+2u*d+5u+9u+3u+12u;
			const std::uint64_t stageCellWords=4u*d+rows+7u+2u+4u;
			const std::uint64_t requestWords=(2u*d+3u)*cells+6u*faces+bedFaces*(1u+manifold.bottomBedWordsPerFace);
			const std::uint64_t averagedWords=(2u*d+m+1u+12u)*faces;
			const std::uint64_t heunWords=(2u*d+5u)*faces+(4u*d+rows)*cells;
			const std::uint64_t transientWords=(2u*d+m+3u)*faces+6u*d*cells;
			const std::uint64_t resultWords=(d+3u)*cells+12u*faces;
			if(faces>UINT64_MAX/(4u*stageFaceWords)||cells>UINT64_MAX/(4u*(stageCellWords+6u*d)))return false;
			const std::uint64_t words=requestWords+3u*(stageFaceWords*faces+stageCellWords*cells)+
				averagedWords+heunWords+transientWords+resultWords;
			if(words>UINT64_MAX/sizeof(float))return false;
			std::uint64_t projection=0u;
			if(!FireProductionProjectionWorkingSetBytes(shape,projection,true))return false;
			bytes=words*sizeof(float)+projection;
			return true;
		}

		bool FireCPUBackendAdmitsV2(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,std::string& reason)
		{
			std::uint64_t bytes=0u;
			if(!FireCPUBackendWorkingSetBytesV2(shape,manifold,bytes)){reason="the V2 CPU fire step working set "
				"cannot be computed for this grid and manifold";return false;}
			const std::uint64_t ceiling=FireCPUBackendHostCeilingBytes();
			if(ceiling==0u){reason="the CPU fire backend needs the host memory size, unknown here";return false;}
			if(bytes>ceiling||ceiling-bytes<(UINT64_C(2)<<30u)){std::ostringstream out;
				out<<std::setprecision(3)<<"the V2 CPU fire step needs "<<static_cast<double>(bytes)/1073741824.0
					<<" GiB plus 2 GiB of scratch, above this host's "<<static_cast<double>(ceiling)/1073741824.0
					<<" GiB ceiling (half of physical memory, at most 32 GiB)";
				reason=out.str();return false;}
			reason.clear();return true;
		}

		FireProductionV2TemperatureInversion MakeFireProductionV2AcceptedStateEOS(
			const FireManifoldDescriptor& manifold,const double lowerTemperatureK,
			const double upperTemperatureK)
		{
			return [manifold,lowerTemperatureK,upperTemperatureK](const std::vector<float>& state,
				std::vector<float>& temperatureK,std::vector<float>& pressureRatio,std::string* error)->bool{
				temperatureK.clear();pressureRatio.clear();
				const FireSimulationMethaneRecord* fuel=
					FireSimulationMethaneRecord::FindPhysicalFuelV2ByRecordId(manifold.fuelRecordId);
				const std::size_t components=FireManifoldV2::ComponentCount;
				if(!fuel||!manifold.IsV2()||state.empty()||state.size()%components!=0u)
					return Fail(error,"V2 accepted-state EOS inputs are invalid");
				const std::size_t cells=state.size()/components;
				temperatureK.assign(cells,0.0f);pressureRatio.assign(cells,0.0f);
				std::array<double,FireManifoldV2::ComponentCount> tuple{};
				for(std::size_t cell=0u;cell<cells;++cell){
					for(std::size_t component=0u;component<components;++component)
						tuple[component]=static_cast<double>(state[component*cells+cell]);
					std::string cellError;std::size_t row=0u;
					double t=0.0,p=0.0;
					if(!FireSim::ValidateAcceptedConservativeStateV2(*fuel,manifold,tuple.data(),tuple.size(),
						FireStateProducerPrecision::Binary32,&cellError,&row)||
						!FireSim::InvertAcceptedConservativeStateV2(*fuel,tuple.data(),tuple.size(),
							lowerTemperatureK,upperTemperatureK,FireStateProducerPrecision::Binary32,t,p,&cellError)){
						std::ostringstream out;out<<"V2 accepted-state EOS refuses cell "<<cell<<" (row "<<row<<"): "<<cellError;
						temperatureK.clear();pressureRatio.clear();
						return Fail(error,out.str());
					}
					temperatureK[cell]=static_cast<float>(t);pressureRatio[cell]=static_cast<float>(p);
				}
				return true;
			};
		}

		bool AttemptFireProductionProjectedHeunV2StepCPU(
			const FireProductionProjectedHeunV2Request& request,
			const FireManifoldDescriptor& manifold,
			const FireProductionV2TemperatureInversion& inversion,
			FireProductionProjectedHeunV2Result& result,
			const unsigned int workers,std::string* error)
		{
			result=FireProductionProjectedHeunV2Result();
			const FireSimulationMethaneRecord* fuel=request.fuelRecordId.empty()?
				&FireSimulationMethaneRecord::PhysicalMethaneV2():
				FireSimulationMethaneRecord::FindPhysicalFuelV2ByRecordId(request.fuelRecordId);
			if(!fuel||!manifold.IsV2()||manifold.fuelRecordId!=fuel->RecordId())
				return Fail(error,"the V2 CPU fire step needs the V2 manifold descriptor of its fuel record");
			if(request.scalarContract.nuH2OMass!=static_cast<float>(manifold.nuH2OMass))
				return Fail(error,"the V2 CPU fire step's nuH2OMass is not the descriptor's");
			std::string reason;
			if(!FireCPUBackendAdmitsV2(request.scalarContract.shape,manifold,reason))return Fail(error,reason);
			FireProductionCPUParallelScope parallel(workers==0u?1u:workers);
			return AdvanceFireProductionProjectedHeunV2CPU(request,inversion,result,error);
		}
	}

	bool AttemptFireProductionProjectedHeunResidentStepCPU(
		const FireProductionProjectedHeunMetalOwnerRequest& request,
		FireProductionResidentStepResult& result,
		FireProductionProjectedHeunMetalOwnerResult* diagnostics,
		const unsigned int workers,std::string* error )
	{
		result=FireProductionResidentStepResult();
		if(diagnostics)*diagnostics=FireProductionProjectedHeunMetalOwnerResult();
		const auto wallStart=std::chrono::steady_clock::now();
		try{
			std::string reason;
			const FireRunConfig& config=FireRunConfig::Or(request.runConfig);
			if(!FireRun::FireCPUBackendOptionsSupported(config,reason))return Fail(error,reason);
			const FireProductionProjectionShape& shape=request.lineage.eos.physicalFlux.transport.shape;
			const std::size_t cells=shape.CellCount();
			if(!FireRun::FireCPUBackendAdmits(shape,reason))return Fail(error,reason);
			const FireSimulationMethaneRecord* pFuel=
				ResolveCPUFuel(request.lineage.eos.caseRecordEnvelope,error);
			if(!pFuel)return false;
			const FireSimulationMethaneRecord& fuel=*pFuel;
			const FireSimulationTransportRecord& transportRecord=
				FireSimulationTransportRecord::ForFuel(fuel);
			FireProductionProjectedHeunOwnerRequest ownerRequest;
			if(!BuildCPUOwnerRequest(request,ownerRequest,error))return false;
			const bool bisect=config.Is(FireRunSetting::CPUBisect,"1");
			ownerRequest.qualificationCaptureIterationTrace=bisect;
			CPUTransportProvider transport(request.lineage.eos.physicalFlux,fuel,transportRecord,workers);
			FireProductionProjectedHeunOwnerResult owner;
			{
				FireProductionProjectedHeunCPUOwner cpu;
				FireProductionCPUParallelScope parallel(workers);
				if(!cpu.Begin(ownerRequest,error)||!cpu.SolveR0(transport,error)||
					!cpu.SolveR1(transport,error)||!cpu.SolveR2(transport,owner,error))
					return false;
			}
			ownerRequest=FireProductionProjectedHeunOwnerRequest();
			if(bisect)PrintBisect(config,request,owner);
			// Diagnostic (RISE_FIRE_PICARD_TRACE, as the Metal owner): each stage's Picard
			// residuals, open-boundary cycle and limiter-certification outcome.
			if(config.IsSet(FireRunSetting::PicardTrace)){
				const FireProductionProjectedHeunCoupledStageResult* stages[3]={&owner.r0,&owner.r1,&owner.r2};
				for(unsigned int stage=0u;stage<3u;++stage){const auto& s=*stages[stage];
					std::fprintf(stderr,"PICARD_CPU stage=%u accepted_iterations=%u cycle_length=%u "
						"canonical_projections=%u limiter_discontinuous=%u active_set_discontinuous=%u residuals=",
						stage,s.acceptedIterationCount,s.activeSetCycleLength,s.activeSetCanonicalProjectionCount,
						s.limiterDiscontinuousClass?1u:0u,s.activeSetDiscontinuousClass?1u:0u);
					for(const float r:s.picardResidualPerS)std::fprintf(stderr," %.9g",static_cast<double>(r));
					std::fprintf(stderr,"\n");}
			}
			if(!owner.accepted||owner.OwnerIdentity()==0u||owner.conservativeValues.size()!=9u*cells)
				return Fail(error,"CPU projected-Heun owner terminal payload is invalid");
			// Represented pressure ratio and its absolute deviation from one, per cell, as the
			// Metal owner publishes them for the monitored manifold diagnostics (M8d: from the
			// inversion over the case bounds, as the Metal EOS and the owner's EOS acceptance).
			FireCase::RecordV1 sealedCase;std::string caseError;
			if(!FireCase::ValidateMethaneEnvelopeV1(request.lineage.eos.caseRecordEnvelope,
				fuel,sealedCase,caseError))
				return Fail(error,"CPU projected-Heun owner case record is invalid: "+caseError);
			const double caseLowerK=sealedCase.derived.pilotAmbientTemperatureK,
				caseUpperK=sealedCase.derived.maximumAcceptedTemperatureK;
			std::vector<float> ratio(cells),deviation(cells);bool ratioValid=true;
			std::vector<unsigned char> ratioOK(cells,1u);
			ParallelSlices(cells,workers,[&](const std::size_t begin,const std::size_t end){
				for(std::size_t cell=begin;cell<end;++cell){std::array<double,9> tuple={{}};
					for(std::size_t component=0u;component<9u;++component)tuple[component]=
						static_cast<double>(owner.conservativeValues[component*cells+cell]);
					double value=0.0,temperatureK=0.0;
					if(!fuel.InvertAcceptedConservativeStateByComponentOrder(
						tuple.data(),tuple.size(),caseLowerK,caseUpperK,FireStateProducerPrecision::Binary32,
						temperatureK,value,0)||!std::isfinite(value)){
						ratioOK[cell]=0u;continue;}
					ratio[cell]=static_cast<float>(value);deviation[cell]=std::fabs(ratio[cell]-1.0f);}});
			for(const unsigned char ok:ratioOK)ratioValid=ratioValid&&ok!=0u;
			if(!ratioValid)return Fail(error,"CPU projected-Heun owner represented pressure ratio is invalid");

			FireProductionResidentStepResult computed;
			computed.conservativeValues=owner.conservativeValues;
			computed.projection=owner.r2.projection;computed.physicalProjection=owner.r2.projection;
			computed.transportedDual.momentum=owner.heunProvisionalMomentumKGPerM2S;
			computed.transportedDual.auxiliaryFaceDensity=owner.r2.projection.faceDensityKGPerM3;
			computed.cellSubmapCount=2u;computed.dualSubmapCount=2u;computed.sourceCommandCommitCount=0u;
			// Bootstrap plus accepted iterations of R0, R1 and R2 (and any canonical cycle projections).
			computed.residentProjectionInvocationCount=3u+owner.r0.acceptedIterationCount+
				owner.r1.acceptedIterationCount+owner.r2.acceptedIterationCount+
				owner.r0.activeSetCanonicalProjectionCount+owner.r1.activeSetCanonicalProjectionCount+
				owner.r2.activeSetCanonicalProjectionCount;
			computed.interstageFullGridTransferCount=0u;computed.terminalStagingCount=1u;
			FireRun::FireCPUBackendWorkingSetBytes(shape,computed.combinedCertifiedWorkingSetBytes);
			computed.combinedActualMetalAllocationBytes=0u;
			computed.projectedHeunOwnerIdentity=owner.OwnerIdentity();
			computed.deviceElapsedMS=0.0;computed.deviceMakespanMS=0.0;
			computed.representedTimeStepS=request.lineage.eos.candidateTimeStepS;
			std::vector<double> signedDeviation(cells),ordered(cells);
			for(std::size_t cell=0u;cell<cells;++cell){const double magnitude=static_cast<double>(deviation[cell]);
				ordered[cell]=magnitude;signedDeviation[cell]=std::copysign(magnitude,
					static_cast<double>(ratio[cell])-1.0);}
			std::sort(ordered.begin(),ordered.end());
			computed.maximumAcceptedManifoldDeviation=ordered.empty()?0.0:ordered.back();
			computed.acceptedManifoldDeviationP50=ordered[(ordered.size()-1u)/2u];
			computed.acceptedManifoldDeviationP95=ordered[static_cast<std::size_t>(
				std::floor(0.95*static_cast<double>(ordered.size()-1u)))];
			FireProductionManifoldTailTarget tail;
			if(!DeriveFireProductionManifoldTailTarget(signedDeviation,
				static_cast<double>(computed.representedTimeStepS),shape.cellWidthM,tail,error))return false;
			computed.manifoldTailRestorationApplied=tail.outlierCellCount>0u;
			computed.manifoldTailCellCount=tail.outlierCellCount;
			computed.manifoldTailExcessSum=tail.excessSum;
			computed.manifoldTailDrainedVolumeM3=tail.drainedVolumeM3;
			computed.manifoldDynamicsBoundPassed=computed.maximumAcceptedManifoldDeviation<=0x1p-2;
			computed.maximumManifoldGeneration=0.0;computed.maximumPredictedAdvectiveManifoldAnomaly=0.0;
			computed.manifoldStageGeneration={{0.0,0.0,0.0}};
			computed.manifoldMapCellCount=static_cast<std::uint32_t>(cells);
			computed.manifoldScalarDeviceToHostTransferCount=1u;
			computed.manifoldFullGridDeviceToHostTransferCount=0u;
			computed.advectiveAnomalyClosurePassCount=0u;
			computed.manifoldDiagnosticsMonitored=true;computed.manifoldPlateauEnforced=false;
			computed.manifoldAllowanceExceeded=computed.maximumAcceptedManifoldDeviation>((1.0-0x1p-2)*0x1p-5);
			computed.manifoldCeilingExceeded=computed.maximumAcceptedManifoldDeviation>0x1p-5;
			computed.manifoldPlateauPassed=computed.manifoldDynamicsBoundPassed;
			computed.manifoldGenerationAuthoritative=false;
			computed.requiredRestorationDrainFraction=0.0;computed.deliveredRestorationDrainFraction=0.0;
			computed.restorationResidualBandPerS=0.0;computed.manifoldNextTimeStepAvailable=false;
			computed.suggestedManifoldTimeStepS=0.0;
			computed.conservativeProducerPrecision=FireStateProducerPrecision::Binary32;
			computed.acceptedShape=shape;
			if(!FireProductionResidentStepEligibleForAcceptedManifoldToken(computed)){
				std::ostringstream diagnostic;diagnostic<<std::setprecision(17)
					<<"CPU projected-Heun owner acceptance contract failed"
					<<" projection_valid="<<computed.projection.validationPassed
					<<" dynamics_valid="<<computed.manifoldDynamicsBoundPassed
					<<" max_deviation="<<computed.maximumAcceptedManifoldDeviation
					<<" tail_cells="<<computed.manifoldTailCellCount;
				return Fail(error,diagnostic.str());}
			// The publication root binds the accepted state the token carries.
			std::vector<float> published=computed.conservativeValues;
			for(unsigned int axis=0u;axis<3u;++axis){
				published.insert(published.end(),computed.projection.momentumKGPerM2S[axis].begin(),
					computed.projection.momentumKGPerM2S[axis].end());
				published.insert(published.end(),computed.projection.velocityMPerS[axis].begin(),
					computed.projection.velocityMPerS[axis].end());}
			const std::string publicationRoot=FloatsSHA256(published);
			published.clear();published.shrink_to_fit();
			const std::string inputRoot=FloatsSHA256(request.lineage.eos.physicalFlux.transport.conservativeValues);
			FireProductionAcceptedManifoldToken& token=computed.acceptedManifoldToken_;
			token.available_=true;
			token.representedTimeStepS_=computed.representedTimeStepS;
			token.maximumGeneration_=computed.maximumManifoldGeneration;
			token.maximumAcceptedDeviation_=computed.maximumAcceptedManifoldDeviation;
			token.acceptedDeviationP95_=computed.acceptedManifoldDeviationP95;
			token.acceptedDeviationP50_=computed.acceptedManifoldDeviationP50;
			token.tailRestorationApplied_=computed.manifoldTailRestorationApplied;
			token.tailCellCount_=computed.manifoldTailCellCount;
			token.tailExcessSum_=computed.manifoldTailExcessSum;
			token.tailDrainedVolumeM3_=computed.manifoldTailDrainedVolumeM3;
			token.dynamicsBoundPassed_=computed.manifoldDynamicsBoundPassed;
			token.requiredDrainFraction_=0.0;token.deliveredDrainFraction_=0.0;token.maximumPostResidualPerS_=0.0;
			token.physicalMaximumPreResidualPerS_=computed.physicalProjection.maximumPreProjectionResidualPerS;
			token.physicalMaximumPostResidualPerS_=computed.physicalProjection.maximumPostProjectionResidualPerS;
			token.fastMode_=FireSim::FireFastMode(config);
			token.payloadDigest_=token.fastMode_?UINT64_C(1):FireProductionAcceptedManifoldPayloadDigest(computed);
			token.acceptedStateDigest_=FireProductionAcceptedStatePayloadDigestFast(shape,computed.conservativeValues,
				computed.projection.momentumKGPerM2S,computed.projection.velocityMPerS);
			token.acceptedStateDigestVersion_=2u;
			token.publicationRoot_=publicationRoot;
			token.generationAuthoritative_=false;token.plateauEnforced_=false;
			if(!computed.AcceptedManifoldTokenMatchesCurrentPayload())
				return Fail(error,"CPU projected-Heun owner token publication failed");
			if(diagnostics){
				FireProductionProjectedHeunMetalOwnerResult& d=*diagnostics;
				d.intermediateSealFormat="cpu-owner-fnv64";d.intermediateDigestVersion=1u;
				d.qualifiedKernelSetSHA256="";d.inputPayloadRootSHA256=inputRoot;
				d.publicationPayloadRootSHA256=publicationRoot;
				d.conservativeValues=owner.conservativeValues;
				d.momentumKGPerM2S=owner.momentumKGPerM2S;d.velocityMPerS=owner.velocityMPerS;
				d.provisionalMomentumKGPerM2S=owner.heunProvisionalMomentumKGPerM2S;
				d.projection=owner.r2.projection;d.temperatureK=owner.committedEOS.temperatureK;
				d.representedPressureRatio=std::move(ratio);d.absoluteEOSDeviation=std::move(deviation);
				d.acceptedPicardIterations={{owner.r0.acceptedIterationCount,owner.r1.acceptedIterationCount,
					owner.r2.acceptedIterationCount}};
				d.activeSetCycleLength={{owner.r0.activeSetCycleLength,owner.r1.activeSetCycleLength,
					owner.r2.activeSetCycleLength}};
				d.activeSetCanonicalProjectionCount={{owner.r0.activeSetCanonicalProjectionCount,
					owner.r1.activeSetCanonicalProjectionCount,owner.r2.activeSetCanonicalProjectionCount}};
				d.activeSetDiscontinuousClass={{owner.r0.activeSetDiscontinuousClass,
					owner.r1.activeSetDiscontinuousClass,owner.r2.activeSetDiscontinuousClass}};
				d.limiterDiscontinuousClass={{owner.r0.limiterDiscontinuousClass,
					owner.r1.limiterDiscontinuousClass,owner.r2.limiterDiscontinuousClass}};
				d.candidatePublicationIdentity={{owner.r0.acceptedCandidateIdentity,
					owner.r1.acceptedCandidateIdentity,owner.r2.acceptedCandidateIdentity}};
				d.ownerPublicationIdentity=owner.OwnerIdentity();
				d.residentProjectionInvocationCount=computed.residentProjectionInvocationCount;
				d.terminalStagingCount=1u;d.certifiedWorkingSetBytes=computed.combinedCertifiedWorkingSetBytes;
				// The accepted scalar state is the Heun solve over the averaged stage fluxes
				// under the R1 alpha; its boundary fluxes are the fast-mode conservation ledger's
				// operands (FireProductionAcceptedStageBudget), in the Metal packet layout.
				const auto& pair=owner.averagedFlux.compositeFluxPair;
				const std::size_t allFaces=FireProductionProjectionFaceCount(shape,0u)+
					FireProductionProjectionFaceCount(shape,1u)+FireProductionProjectionFaceCount(shape,2u);
				for(unsigned int axis=0u;axis<3u;++axis)d.acceptedFaceAlpha.insert(d.acceptedFaceAlpha.end(),
					owner.heunSolve.scalar.sharedFaceAlpha[axis].begin(),owner.heunSolve.scalar.sharedFaceAlpha[axis].end());
				if(request.captureAcceptedBudgetFlux&&pair.lowFlux.size()==9u*allFaces&&
					pair.fluxDelta.size()==9u*allFaces&&d.acceptedFaceAlpha.size()==allFaces){
					std::vector<unsigned char>& payload=d.acceptedBudgetPayload;
					payload.assign(72u+26u*allFaces*sizeof(float),0u);
					if(!HexToBytes(inputRoot,payload.data())||!HexToBytes(publicationRoot,payload.data()+32u))
						return Fail(error,"CPU fire budget packet root is invalid");
					std::memcpy(payload.data()+64u,&d.candidatePublicationIdentity[1],sizeof(std::uint64_t));
					std::memcpy(payload.data()+72u,pair.lowFlux.data(),9u*allFaces*sizeof(float));
					std::memcpy(payload.data()+72u+9u*allFaces*sizeof(float),pair.fluxDelta.data(),
						9u*allFaces*sizeof(float));
					d.acceptedBudgetPayloadRootSHA256=RISECBOR64::SHA256Hex(payload.data(),payload.size());
				}
				d.wallElapsedMS=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-wallStart).count();
				d.accepted=true;
			}
			result=std::move(computed);
			if(error)error->clear();return true;
		}catch(const std::bad_alloc&){
			result=FireProductionResidentStepResult();
			if(error)try{*error="CPU projected-Heun step allocation failed";}catch(...){}
			return false;
		}
	}
}
