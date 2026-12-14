//////////////////////////////////////////////////////////////////////
//
// FireProductionSource.cpp - compiled canonical methane source authority
//
// Implements FireProductionCanonicalSourceAuthority (the sole issuer of
// sealed FireProductionFrozenSourcePacketSeal objects). Converts fp32
// cell-centered conservative states Q[9][cells] (x-fast (z*ny+y)*nx+x)
// to binary64, runs canonical EOS inversion, ignition BFS + rim CFT
// eligibility, two-pass EDC reaction + backward-Euler radiation, optional
// radiatively adiabatic floor / inert-plume doses, and seals FNV-1a
// lineage identities for both CPU and Metal step owners.
//
// License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionTransport.h"
#include "FireProductionSourceKernel.h"
#include "FireCase.h"

#include <cstdio>
#include <cmath>
#include <new>
#include <system_error>

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			bool SourceAuthorityFailWithoutThrow(std::string* error,const char* message) noexcept
			{
				if(error)try{*error=message;}catch(...){}
				return false;
			}
			//! Run an independent per-cell check over contiguous, dynamically scheduled
			//! cell chunks. On failure, report the message of the lowest failing cell: the
			//! same cell, and the same message, the serial cell-order loop stopped at.
			template<typename CellFunction>
			bool ParallelSourceCells(const std::size_t cells,const unsigned int workerCount,
				const CellFunction& function,std::string* error)
			{
				const unsigned int workers=std::max(1u,std::min(workerCount,
					std::min(static_cast<unsigned int>(std::min<std::size_t>(cells,
						std::numeric_limits<unsigned int>::max())),FireWorkerCapacity())));
				const std::size_t noFailure=std::numeric_limits<std::size_t>::max();
				const std::size_t chunks=FireChunkCount(cells,workers);
				std::vector<std::size_t> failureCell(chunks,noFailure);
				std::vector<std::string> failureMessage(chunks);
				ParallelFireChunks(chunks,workers,[&](const std::size_t chunk){
					const std::size_t first=cells*chunk/chunks,last=cells*(chunk+1u)/chunks;
					std::string cellError;
					for(std::size_t cell=first;cell<last;++cell)if(!function(cell,&cellError)){
						failureCell[chunk]=cell;failureMessage[chunk]=cellError;return;}
				});
				// Chunks are contiguous and increasing: the first failing chunk holds the
				// lowest failing cell.
				for(std::size_t chunk=0u;chunk<chunks;++chunk)if(failureCell[chunk]!=noFailure){
					if(error)*error=failureMessage[chunk];return false;}
				return true;
			}
		}
		// --- FNV-1a lineage hashing helpers for source packet seals ---

		//! The only authority allowed to mint a production frozen-source seal.  It
		//! wraps the already qualified canonical grid producer; callers cannot seal
		//! a precomputed delta, pilot pair, or radiation factor.
		void FireProductionCanonicalSourceAuthority::HashByte(
			std::uint64_t& hash,const unsigned char value)
			{
				hash^=value;hash*=UINT64_C(1099511628211);
			}
		void FireProductionCanonicalSourceAuthority::HashUInt64(
			std::uint64_t& hash,const std::uint64_t value)
			{
				for(unsigned int byte=0u;byte<8u;++byte)
					HashByte(hash,static_cast<unsigned char>(value>>(8u*byte)));
			}
		void FireProductionCanonicalSourceAuthority::HashDouble(
			std::uint64_t& hash,const double value)
			{
				std::uint64_t bits=0u;std::memcpy(&bits,&value,sizeof(bits));HashUInt64(hash,bits);
			}
		void FireProductionCanonicalSourceAuthority::HashFloat(
			std::uint64_t& hash,const float value)
			{
				HashDouble(hash,static_cast<double>(value));
			}
		void FireProductionCanonicalSourceAuthority::HashString(
			std::uint64_t& hash,const std::string& value)
			{
				HashUInt64(hash,value.size());for(const unsigned char byte:value)HashByte(hash,byte);
			}
		void FireProductionCanonicalSourceAuthority::HashFloatValues(std::uint64_t& hash,
				const std::vector<float>& values)
			{
				HashUInt64(hash,values.size());for(const float value:values)HashFloat(hash,value);
			}
		void FireProductionCanonicalSourceAuthority::HashDoubleValues(std::uint64_t& hash,
				const std::vector<double>& values)
			{
				HashUInt64(hash,values.size());for(const double value:values)HashDouble(hash,value);
			}
		void FireProductionCanonicalSourceAuthority::HashByteValues(std::uint64_t& hash,
				const std::vector<unsigned char>& values)
			{
				HashUInt64(hash,values.size());for(const unsigned char value:values)HashByte(hash,value);
			}
		void FireProductionCanonicalSourceAuthority::HashDomain(
			std::uint64_t& hash,const char* domain)
			{
				for(const unsigned char* value=reinterpret_cast<const unsigned char*>(domain);
					*value;++value)HashByte(hash,*value);
			}

		// --- Working-set certification and canonical frozen-source builder ---

		bool FireProductionCanonicalSourceAuthority::WorkingSetBytes(
			const FireProductionProjectionShape& shape,const unsigned int workerCount,
			std::uint64_t& bytes,std::string* error )
		{
			bytes=0u;
			if(shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
				!std::isfinite(shape.cellWidthM)||workerCount==0u||
				workerCount>FireWorkerCapacity())return Fail(error,
					"production canonical source working-set shape is invalid");
			const std::uint64_t cells=static_cast<std::uint64_t>(shape.nx)*shape.ny*shape.nz;
			// Request Q/mixing/mask, sealed 11F+8D result, and the simultaneously
			// live canonical two-pass reaction/radiation scratch. vector<bool> is
			// deliberately charged as one full byte for each of its three maps.
			const std::uint64_t bytesPerCell=29u*sizeof(float)+
				12u*sizeof(double)+5u*sizeof(MethaneCellState)+
				sizeof(MethaneReactionStep)+3u*sizeof(MethaneSourcePacket)+5u;
			// The persistent pool is topology-bounded.  Charge an explicit conservative
			// stack reservation for every admitted worker; sizeof(std::thread) alone is
			// not an allocation certificate for an OS thread.
			// The process-global pool retains its high-water worker set.  Charge the
			// complete topology capacity on every query so a later low-worker request
			// cannot understate stacks retained by an earlier high-worker build.
			const std::uint64_t workerBytes=static_cast<std::uint64_t>(
				FireWorkerCapacity())*
				(UINT64_C(8)<<20u);
			const std::uint64_t fixedRecordScratch=UINT64_C(1048576);
			if(bytesPerCell&&cells>(std::numeric_limits<std::uint64_t>::max()-
				fixedRecordScratch-workerBytes)/bytesPerCell)return Fail(error,
					"production canonical source working set overflows");
			bytes=fixedRecordScratch+workerBytes+cells*bytesPerCell;
			if(error)error->clear();return true;
		}

		// Builds and seals one step's frozen source packet: validates records and
		// 2 GiB cap, inverts beginning/eligibility EOS in parallel, builds ignition
		// eligibility + reaction/radiation packets (+ optional floor/inert doses),
		// derives dt*S_div <= 0.5 divergence targets, and finalizes lineage hashes.
		bool FireProductionCanonicalSourceAuthority::Build(
				const FireProductionFrozenMethaneSourceRequest& request,
				FireProductionFrozenSourcePacketSeal& result,
				std::string* error )
			{
				result=FireProductionFrozenSourcePacketSeal();
				try {
				const FireRunConfig& config=FireRunConfig::Or(request.runConfig);
				if(request.caseRecordEnvelope.size()>UINT64_C(1048576))return Fail(error,
					"production canonical source case envelope exceeds one MiB");
				std::uint64_t workingSetBytes=0u;
				if(!WorkingSetBytes(request.shape,request.workerCount,workingSetBytes,error))
					return false;
				if(workingSetBytes>(UINT64_C(2)<<30u))return Fail(error,
					"production canonical source working set exceeds two GiB");
				const std::size_t cells=request.shape.CellCount();
				if(request.shape.nx<4u||request.shape.nx>1024u||
					request.shape.ny<4u||request.shape.ny>1024u||
					request.shape.nz<4u||request.shape.nz>1024u||
					!(request.shape.cellWidthM>0.0f)||!std::isfinite(request.shape.cellWidthM)||
					!(request.timeStepS>0.0f)||!std::isfinite(request.timeStepS)||
					!std::isfinite(request.beginningTimeS)||request.beginningTimeS<0.0||
					request.attemptIdentity==0u||request.workerCount==0u||
					request.workerCount>FireWorkerCapacity()||
					request.beginningConservativeValues.size()!=9u*cells||
					(!request.sourceEvaluationTemperatureK.empty()&&
					 request.sourceEvaluationTemperatureK.size()!=cells)||
					(!request.eligibilityBeginningConservativeValues.empty()&&
					 request.eligibilityBeginningConservativeValues.size()!=9u*cells)||
					request.pilotCommandMask.size()!=cells||
					(!request.sourceBoundaryContactMask.empty()&&
					 request.sourceBoundaryContactMask.size()!=cells)||
					request.mixingTimeS.size()!=cells)
					return Fail(error,"production canonical source request is malformed");
				FireCase::RecordV1 structuralCase;std::string structuralError;
				if(!FireCase::ValidateEnvelopeV1(request.caseRecordEnvelope,structuralCase,structuralError))
					return Fail(error,"production canonical source records are invalid");
				const FireSimulationMethaneRecord* pFuel=
					FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
						structuralCase.authored.fuelRecordId);
				if(!pFuel)return Fail(error,"production canonical source fuel record is unknown");
				const FireSimulationMethaneRecord& fuel=*pFuel;
				const FireSimulationTransportRecord& transport=
					FireSimulationTransportRecord::ForFuel(fuel);
				const FireSimulationGasOpacityRecord& opacity=
					FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
				FireCase::RecordV1 fireCase;std::string caseError;
				if(!fuel.IsValid()||!transport.IsValid()||!opacity.IsValid()||
					!FireCase::ValidateMethaneEnvelopeV1(request.caseRecordEnvelope,fuel,
						fireCase,caseError))return Fail(error,
						"production canonical source records are invalid");
				auto hasReference=[&](const std::string& identity){return std::find(
					fireCase.referencedRecordIds.begin(),fireCase.referencedRecordIds.end(),
					identity)!=fireCase.referencedRecordIds.end();};
				if(!hasReference(fuel.RecordId())||!hasReference(transport.RecordId())||
					!hasReference(opacity.RecordId()))return Fail(error,
						"production canonical source case omits a required record identity");
				std::vector<MethaneCellState> beginning(cells),sourceBeginning(cells),
					eligibilityBeginning(cells);
				std::vector<float> canonicalTemperatureK(cells,0.0f);
				const std::vector<float>& eligibilityValues=
					request.eligibilityBeginningConservativeValues.empty()?
					request.beginningConservativeValues:
					request.eligibilityBeginningConservativeValues;
				// r271 diagnostic (opt-in RISE_FIRE_NONCANONICAL_DETAIL=1): context for a negative-zero sensible energy.
				// The previous beginning's energy is the run's memory (request.noncanonicalDetail); a
				// request without one reports no previous values.
				const bool noncanonicalDetail=config.IsSet(FireRunSetting::NoncanonicalDetail);
				if(noncanonicalDetail){
					FireProductionNoncanonicalDetail scratch;
					FireProductionNoncanonicalDetail& memory=request.noncanonicalDetail?
						*request.noncanonicalDetail:scratch;
					std::vector<float>& previousEnergy=memory.previousEnergy;
					std::vector<float>& currentEnergy=memory.currentEnergy;
					const float* energy=request.beginningConservativeValues.data()+8u*cells;
					if(request.beginningTimeS!=memory.currentTimeS){previousEnergy.swap(currentEnergy);
						currentEnergy.assign(energy,energy+cells);memory.currentTimeS=request.beginningTimeS;}
					std::size_t negativeZeros=0u,positiveZeros=0u,tiny=0u,first=cells;
					float smallestPositive=0.0f,smallestNegative=0.0f;
					for(std::size_t cell=0u;cell<cells;++cell){const float v=energy[cell];
						if(v==0.0f){if(std::signbit(v)){if(first==cells)first=cell;++negativeZeros;}else ++positiveZeros;continue;}
						if(std::fabs(v)<1.0e-30f)++tiny;
						if(v>0.0f&&(smallestPositive==0.0f||v<smallestPositive))smallestPositive=v;
						if(v<0.0f&&(smallestNegative==0.0f||v>smallestNegative))smallestNegative=v;}
					if(first!=cells){
						const std::size_t nx=request.shape.nx,ny=request.shape.ny,nz=request.shape.nz;
						const std::size_t x=first%nx,y=(first/nx)%ny,z=first/(nx*ny);
						std::fprintf(stderr,"NEGATIVE_ZERO_DETAIL time=%.17g cell=%zu x=%zu y=%zu z=%zu of %zux%zux%zu negative_zeros=%zu "
							"positive_zeros=%zu tiny_nonzero=%zu smallest_positive=%.9g smallest_negative=%.9g previous=%.9g previous_signbit=%d\n",
							request.beginningTimeS,first,x,y,z,nx,ny,nz,negativeZeros,positiveZeros,tiny,
							static_cast<double>(smallestPositive),static_cast<double>(smallestNegative),
							previousEnergy.size()==cells?static_cast<double>(previousEnergy[first]):0.0,
							previousEnergy.size()==cells?static_cast<int>(std::signbit(previousEnergy[first])):-1);
						for(int dz=-2;dz<=2;++dz)for(int dy=-2;dy<=2;++dy)for(int dx=-2;dx<=2;++dx){
							const long long X=static_cast<long long>(x)+dx,Y=static_cast<long long>(y)+dy,Z=static_cast<long long>(z)+dz;
							if(X<0||Y<0||Z<0||X>=static_cast<long long>(nx)||Y>=static_cast<long long>(ny)||Z>=static_cast<long long>(nz))continue;
							const std::size_t n=static_cast<std::size_t>(X)+nx*(static_cast<std::size_t>(Y)+ny*static_cast<std::size_t>(Z));
							std::fprintf(stderr,"NEGATIVE_ZERO_NEIGHBOUR d=%d,%d,%d now=%.9g previous=%.9g rho=%.9g\n",dx,dy,dz,
								static_cast<double>(energy[n]),previousEnergy.size()==cells?static_cast<double>(previousEnergy[n]):0.0,
								static_cast<double>(request.beginningConservativeValues[n]));}
					}
				}
				// Per-cell canonical inversion and admissibility are independent; they run on the
				// source worker pool. The lowest failing cell reports, exactly as the serial loop did.
				auto canonicalCell=[&](const std::size_t cell,std::string* cellError)->bool{
					ConservativeVector tuple,eligibilityTuple;
					for(std::size_t component=0u;component<9u;++component){
						const float value=request.beginningConservativeValues[component*cells+cell];
						const float eligibilityValue=eligibilityValues[component*cells+cell];
						if(!std::isfinite(value)||(value==0.0f&&std::signbit(value)))return Fail(cellError,
							"production canonical source beginning state is noncanonical"+(noncanonicalDetail?
							" (component "+std::to_string(component)+" cell "+std::to_string(cell)+" value "+std::to_string(value)+")":std::string()));
						if(!std::isfinite(eligibilityValue)||(eligibilityValue==0.0f&&
							std::signbit(eligibilityValue)))return Fail(cellError,
							"production canonical source eligibility state is noncanonical");
						tuple[component]=static_cast<double>(value);
						eligibilityTuple[component]=static_cast<double>(eligibilityValue);
					}
					beginning[cell]=FromConservativeVector(tuple,FireStateProducerPrecision::Binary32);
					double invertedTemperatureK=0.0,pressureRatio=0.0;
					if(!fuel.InvertAcceptedConservativeStateByComponentOrder(tuple.value.data(),
						tuple.value.size(),fireCase.derived.pilotAmbientTemperatureK,
						fireCase.derived.maximumAcceptedTemperatureK,
						FireStateProducerPrecision::Binary32,invertedTemperatureK,
						pressureRatio,cellError))return false;
					canonicalTemperatureK[cell]=static_cast<float>(invertedTemperatureK);
					if(!std::isfinite(canonicalTemperatureK[cell])||
						canonicalTemperatureK[cell]>=fireCase.derived.maximumAcceptedTemperatureK){
						std::ostringstream message;message<<
							"production canonical source temperature reaches the strict case ceiling: cell="
							<<cell<<" inverted="<<invertedTemperatureK<<" published="<<
							canonicalTemperatureK[cell]<<" energy="<<tuple[8u];
						return Fail(cellError,message.str());
					}
					beginning[cell].temperatureK=static_cast<double>(canonicalTemperatureK[cell]);
					sourceBeginning[cell]=beginning[cell];
					if(!request.sourceEvaluationTemperatureK.empty()){
						const double evaluationTemperatureK=
							request.sourceEvaluationTemperatureK[cell];
						if(!std::isfinite(evaluationTemperatureK)||
							evaluationTemperatureK<fuel.TemperatureMinK()||
							evaluationTemperatureK>fuel.TemperatureMaxK())return Fail(cellError,
							"production canonical source evaluation temperature is invalid");
						sourceBeginning[cell].temperatureK=evaluationTemperatureK;
						double representedEnergy=0.0;
						if(!SignedMixtureSensibleEnergy(sourceBeginning[cell],evaluationTemperatureK,
							fuel,representedEnergy,cellError)||static_cast<float>(representedEnergy)!=
								request.beginningConservativeValues[8u*cells+cell]){
							std::ostringstream message;message.precision(17);
							message<<"production canonical source evaluation temperature fails forward EOS closure"
								<<" cell="<<cell<<" evaluation_T_K="<<evaluationTemperatureK
								<<" inverted_T_K="<<invertedTemperatureK<<" canonical_T_K="<<canonicalTemperatureK[cell]
								<<" forward_energy_J_m3="<<representedEnergy
								<<" rounded_forward_energy_J_m3="<<static_cast<float>(representedEnergy)
								<<" stored_energy_J_m3="<<tuple[8u]<<" tuple=";
							for(std::size_t component=0u;component<9u;++component)message<<tuple[component]<<',';
							return Fail(cellError,message.str());
						}
					}
					eligibilityBeginning[cell]=FromConservativeVector(eligibilityTuple,
						FireStateProducerPrecision::Binary32);
					double eligibilityTemperatureK=0.0,eligibilityPressureRatio=0.0;
					if(!fuel.InvertAcceptedConservativeStateByComponentOrder(
						eligibilityTuple.value.data(),eligibilityTuple.value.size(),
						fireCase.derived.pilotAmbientTemperatureK,
						fireCase.derived.maximumAcceptedTemperatureK,
						FireStateProducerPrecision::Binary32,eligibilityTemperatureK,
						eligibilityPressureRatio,cellError))return false;
					eligibilityBeginning[cell].temperatureK=eligibilityTemperatureK;
					if(!ValidateCellState(beginning[cell],cellError)||
						!AcceptedMethaneCellStateAdmissible(beginning[cell],fuel,
							FireStateProducerPrecision::Binary32,cellError)||
						!ValidateCellState(sourceBeginning[cell],cellError)||
						!ValidateCellState(eligibilityBeginning[cell],cellError)||
						!AcceptedMethaneCellStateAdmissible(eligibilityBeginning[cell],fuel,
							FireStateProducerPrecision::Binary32,cellError))return false;
					if((request.pilotCommandMask[cell]!=0u&&request.pilotCommandMask[cell]!=1u)||
						(!request.sourceBoundaryContactMask.empty()&&
						 request.sourceBoundaryContactMask[cell]!=0u&&
						 request.sourceBoundaryContactMask[cell]!=1u)||
						!std::isfinite(request.mixingTimeS[cell])||request.mixingTimeS[cell]<=0.0)
						return Fail(cellError,"production canonical source control is invalid");
					return true;
				};
				if(!ParallelSourceCells(cells,request.workerCount,canonicalCell,error))return false;
				IgnitionGrid ignition;ignition.nx=request.shape.nx;ignition.ny=request.shape.ny;
				ignition.nz=request.shape.nz;ignition.cells=eligibilityBeginning;
				ignition.pilotMask.resize(cells,false);
				for(std::size_t cell=0u;cell<cells;++cell)
					ignition.pilotMask[cell]=request.pilotCommandMask[cell]!=0u;
				if(request.externalWaterVaporKGPerM3&&request.externalWaterVaporKGPerM3->size()==cells)
					ignition.companionWaterVaporKGPerM3=*request.externalWaterVaporKGPerM3;
				if(request.externalWaterLiquidKGPerM3&&request.externalWaterLiquidKGPerM3->size()==cells)
					ignition.companionWaterLiquidKGPerM3=*request.externalWaterLiquidKGPerM3;
				ignition.companionWater.latentHeatRefJPerKG=request.externalWaterLatentHeatRefJPerKG;
				ignition.companionWater.liquidCpJPerKGK=request.externalWaterLiquidCpJPerKGK;
				ignition.companionWater.boilingTemperatureK=request.externalWaterBoilingTemperatureK;
				std::vector<bool> eligible;
				if(!BuildIgnitionEligibility(ignition,fuel,fuel,transport,eligible,error))return false;
				if(!request.sourceBoundaryContactMask.empty()){
					const std::vector<double>& ambientMassFraction=fuel.AmbientMassFractions();
					const double ambientProductMassFraction=ambientMassFraction[MethaneCO2]+
						ambientMassFraction[MethaneH2O];
					// Re-baseline (M8 results 12.2): a product fraction above binary32 residue, not the ambient zero.
					const double productWitness=std::max(FireCase::RimIgnitionProductWitness,
						std::nextafter(ambientProductMassFraction,std::numeric_limits<double>::infinity()));
					for(std::size_t cell=0u;cell<cells;++cell){
						if(request.sourceBoundaryContactMask[cell]==0u)continue;
						const MethaneCellState& candidate=sourceBeginning[cell];
						const double gasDensity=candidate.GasDensity();
						if(!(gasDensity>0.0)||candidate.constituent[MethaneCH4]<=0.0||
							candidate.constituent[MethaneO2]<=0.0)continue;
						if(!request.pilotEstablished&&
							(candidate.constituent[MethaneCO2]+candidate.constituent[MethaneH2O])/
								gasDensity<productWitness)continue;
						bool passes=false;
						const double qV=cell<ignition.companionWaterVaporKGPerM3.size()?
							ignition.companionWaterVaporKGPerM3[cell]:0.0;
						const double qL=cell<ignition.companionWaterLiquidKGPerM3.size()?
							ignition.companionWaterLiquidKGPerM3[cell]:0.0;
						if(!StoichiometricParcelPassesCFT(candidate,fuel,fuel,
							transport.CriticalFlameTemperatureK(),passes,error,qV,qL,&ignition.companionWater))return false;
						if(passes)eligible[cell]=true;
					}
				}
				// r271 inert plume (RISE_FIRE_INERT_PLUME=1): nothing reacts; the heat comes from a frozen source below.
				const bool inertPlume=FireCase::InertPlumeSelected(config);
				if(inertPlume)eligible.assign(cells,false);
				std::vector<MethaneReactionStep> reactions(cells);
				for(std::size_t cell=0u;cell<cells;++cell){
					reactions[cell].deltaTimeS=static_cast<double>(request.timeStepS);
					reactions[cell].mixingTimeS=request.mixingTimeS[cell];
					reactions[cell].maximumAcceptedTemperatureK=
						fireCase.derived.maximumAcceptedTemperatureK;
					reactions[cell].primaryEligible=eligible[cell];
					reactions[cell].sootOxidationEnabled=!inertPlume;
					if(!FireCase::EvaluatePilotSetpointTemperatureK(fireCase.derived,
						request.pilotCommandMask[cell]!=0u,request.beginningTimeS,
						request.beginningTimeS+static_cast<double>(request.timeStepS),
						reactions[cell].pilotSetpointTemperatureK,caseError,inertPlume))return Fail(error,
							"production canonical source pilot command is invalid");
					reactions[cell].pilotExpansionVolumeRatioCap=
						reactions[cell].pilotSetpointTemperatureK>0.0?
						fireCase.derived.pilotExpansionVolumeRatioCap:0.0;
				}
				const double volume=std::pow(static_cast<double>(request.shape.cellWidthM),3.0);
				std::vector<double> cellVolume(cells,volume);
				std::vector<MethaneSourcePacket> packets;RadiationEscapeFactor factor;
				const bool floorRadiation=fireCase.derived.floorEmissivity>0.0;
				MethaneFloorRadiationSources floorSources;
				if(!BuildFrozenMethaneSourcePackets(sourceBeginning,reactions,cellVolume,
					fireCase.derived.pilotAmbientTemperatureK,
					fireCase.derived.referenceHeatReleaseRateW,
					fireCase.derived.effectiveRadiativeFraction,request.predictiveRadiation,
					fuel,fuel,opacity,packets,factor,error,request.workerCount,!inertPlume,
					MethaneSootRadiativeFractionCapSetting(config),MethaneSootSheetOxidationSetting(config),0,
					MethaneSootSelfAbsorptionSetting(config),request.shape.nx,request.shape.ny,
					request.shape.nz,floorRadiation?&floorSources:nullptr,
					MethaneSootLspPrefactorSetting(config),MethaneSootLtbMixingCapSetting(config),
					MethaneSootLtbDiameterNMSetting(config),
					MethaneGrossSootYieldOverrideKGPerKGFuel(config)))return false;
				// r270: the radiatively adiabatic floor returns its convective flux
				// to the first gas layer as a frozen energy dose, q/dz, before the
				// expansion target is derived from the packet.
				const std::size_t floorFaces=request.shape.nx*request.shape.ny;
				std::vector<double> floorHeating,floorIrradiance,floorWall,floorFlux;
				if(!floorRadiation){
					if(!request.floorAbsorbingFaceMask.empty()||
						!request.floorTangentialSpeedMPerS.empty())return Fail(error,
						"production canonical source has floor inputs without floor radiation");
				} else {
					if(request.floorAbsorbingFaceMask.size()!=floorFaces||
						request.floorTangentialSpeedMPerS.size()!=floorFaces)return Fail(error,
						"production canonical source floor radiation inputs are malformed");
					std::vector<double> emission=std::move(floorSources.gasExchangeWPerM3);
					if(emission.empty()){
						emission.resize(cells);
						for(std::size_t cell=0u;cell<cells;++cell)
							emission[cell]=packets[cell].radiativeCoolingWPerM3;
					}
					const double width=static_cast<double>(request.shape.cellWidthM);
					if(!ComputeFloorIrradianceWPerM2(request.shape.nx,request.shape.ny,
						request.shape.nz,width,emission,request.workerCount,floorIrradiance,error))
						return false;
					for(std::size_t face=0;face<floorSources.downwardSootWPerM2.size();++face)
						floorIrradiance[face]+=floorSources.downwardSootWPerM2[face];
					floorHeating.assign(cells,0.0);floorWall.assign(floorFaces,0.0);
					floorFlux.assign(floorFaces,0.0);
					std::vector<unsigned char> faceFailed(floorFaces,0u);
					std::vector<std::string> faceError(floorFaces);
					ParallelFireSlices(floorFaces,request.workerCount,[&](const std::size_t face){
						const unsigned char mask=request.floorAbsorbingFaceMask[face];
						const MethaneCellState& gas=sourceBeginning[face];
						floorWall[face]=gas.temperatureK;
						if(mask==0u)return;
						const float speed=request.floorTangentialSpeedMPerS[face];
						if(mask!=1u||!std::isfinite(speed)||speed<0.0f){
							faceFailed[face]=1u;faceError[face]="floor radiation face input is invalid";return;}
						const double gasDensity=gas.GasDensity();
						std::array<double,MethaneCarbon> massFractions;
						for(std::size_t species=0u;species<MethaneCarbon;++species)
							massFractions[species]=std::max(0.0,gas.constituent[species])/gasDensity;
						auto properties=[&](const double temperatureK,double& viscosity,double& conductivity){
							return transport.MixturePropertiesBySpeciesOrder(massFractions.data(),
								massFractions.size(),fuel,temperatureK,viscosity,conductivity,&faceError[face]);
						};
						FloorRadiationFace solved;
						if(!SolveFloorSurfaceBalance(floorIrradiance[face],gas.temperatureK,gasDensity,
							static_cast<double>(speed),fireCase.derived.floorEmissivity,
							fireCase.derived.pilotAmbientTemperatureK,width,properties,solved,
							&faceError[face])){faceFailed[face]=1u;return;}
						floorWall[face]=solved.wallTemperatureK;
						floorFlux[face]=solved.convectiveFluxWPerM2+0.0;
						floorHeating[face]=solved.convectiveFluxWPerM2/width+0.0;
					});
					for(std::size_t face=0u;face<floorFaces;++face)if(faceFailed[face])
						return Fail(error,"production canonical source floor radiation failed: "+faceError[face]);
					for(std::size_t face=0u;face<floorFaces;++face){
						if(floorHeating[face]==0.0){floorHeating[face]=0.0;floorFlux[face]=0.0;continue;}
						packets[face].sensibleEnergyDeltaJPerM3+=
							floorHeating[face]*static_cast<double>(request.timeStepS);
						// The divergence target must derive from the dose the resident
						// update applies, so the floor-augmented packet is re-represented.
						RepresentMethaneSourcePacketBinary32(packets[face]);
						if(!CertifiedBinary32SourcePacket(packets[face],fuel))return Fail(error,
							"production canonical source floor dose failed its Binary32 certificate");
					}
				}
				// r271 inert plume: the frozen volumetric heat source, uniform over the burner-masked cells of each
				// layer, enters the energy dose before the expansion target is derived from the packet (as the floor).
				if(inertPlume&&!request.suppressInertPlumeHeat){
					if(floorRadiation)return Fail(error,"production canonical source inert plume excludes floor radiation");
					std::vector<double> pattern;
					if(!FireCase::BuildSourcePattern(fireCase.authored,fireCase.derived,pattern,caseError)||
						pattern.size()!=floorFaces)return Fail(error,"production canonical source inert plume pattern is invalid");
					double masked=0.0;for(const double value:pattern)if(value!=0.0)masked+=1.0;
					if(!(masked>0.0))return Fail(error,"production canonical source inert plume has no burner cells");
					const double seed=FireCase::InertPlumeSeedAmplitude(config);
					if(seed<0.0)return Fail(error,"production canonical source inert plume seed is invalid");
					const std::uint64_t bucket=static_cast<std::uint64_t>(std::floor(request.beginningTimeS/FireCase::InertPlumeSeedBucketS));
					std::vector<double> weight(cells,1.0);
					const double tier8CellWidthM=fireCase.derived.characteristicDiameterM/8.0;
					for(std::size_t z=0u;z<request.shape.nz;++z){
						const double layerFraction=FireCase::InertPlumeLayerFraction(z,fireCase.derived.cellWidthM,tier8CellWidthM);
						if(layerFraction==0.0)continue;
						if(seed>0.0){double sum=0.0;
							for(std::size_t face=0u;face<floorFaces;++face){if(pattern[face]==0.0)continue;
								const std::uint64_t h=FireCase::SplitMix64(bucket*UINT64_C(0x9E3779B97F4A7C15)^static_cast<std::uint64_t>(z*floorFaces+face));
								weight[z*floorFaces+face]=1.0+seed*(2.0*static_cast<double>(h>>11)*0x1p-53-1.0);sum+=weight[z*floorFaces+face];}
							for(std::size_t face=0u;face<floorFaces;++face)if(pattern[face]!=0.0)weight[z*floorFaces+face]*=masked/sum;}
						const double heatWPerM3=FireCase::InertPlumeHeatW*layerFraction/(masked*volume);
						for(std::size_t face=0u;face<floorFaces;++face){
							if(pattern[face]==0.0)continue;MethaneSourcePacket& packet=packets[z*floorFaces+face];
							packet.sensibleEnergyDeltaJPerM3+=weight[z*floorFaces+face]*heatWPerM3*static_cast<double>(request.timeStepS);
							RepresentMethaneSourcePacketBinary32(packet);
							if(!CertifiedBinary32SourcePacket(packet,fuel))return Fail(error,
								"production canonical source inert plume dose failed its Binary32 certificate");
						}
					}
				}
				std::vector<float> chemGasSourceRate;
				std::vector<double> fuelZ0Delta,companionScaledDiv;
				if(request.postReactionAugment){
					chemGasSourceRate.assign(cells,0.0f);
					const double invDt=1.0/static_cast<double>(request.timeStepS);
					for(std::size_t cell=0u;cell<cells;++cell){
						double sumGas=0.0;
						for(std::size_t s=0u;s<MethaneCarbon;++s)
							sumGas+=packets[cell].constituentDelta[s];
						float r=static_cast<float>(sumGas*invDt);
						if(r==0.0f)r=0.0f;
						chemGasSourceRate[cell]=r;
					}
					if(!request.postReactionAugment(sourceBeginning,packets,fuelZ0Delta,
						companionScaledDiv,error))return false;
				}
				FireProductionFrozenSourcePacketSeal candidate;
				candidate.shape_=request.shape;candidate.timeStepS_=request.timeStepS;
				candidate.beginningTimeS_=request.beginningTimeS;
				candidate.attemptIdentity_=request.attemptIdentity;
				candidate.methaneRecordId_=fuel.RecordId();
				candidate.transportRecordId_=transport.RecordId();
				candidate.opacityRecordId_=opacity.RecordId();
				candidate.caseRecordId_=fireCase.caseRecordId;
				candidate.sourceDelta_.assign(9u*cells,0.0f);
				candidate.divergenceTargetPerS_.resize(cells);
				candidate.reactedFuelKGPerM3_.resize(cells);
				candidate.oxidizedCarbonKGPerM3_.resize(cells);
				candidate.grossCarbonFormedKGPerM3_.resize(cells);
				candidate.gasHeatReleaseWPerM3_.resize(cells);
				candidate.sootHeatReleaseWPerM3_.resize(cells);
				candidate.pilotEnergyDeltaJPerM3_.resize(cells);
				candidate.pilotExpansionIntegral_.resize(cells);
				candidate.radiativeCoolingWPerM3_.resize(cells);
				candidate.maximumScaledExpansion_=-std::numeric_limits<double>::infinity();
				std::vector<double> scaledExpansion(cells,0.0);
				auto canonicalF32=[](const double v){
					float f=static_cast<float>(v);
					return (f==0.0f)?0.0f:f;
				};
				auto packetCell=[&](const std::size_t cell,std::string* cellError)->bool{
					if(cell<fuelZ0Delta.size())
						candidate.sourceDelta_[cell]=canonicalF32(fuelZ0Delta[cell]);
					for(std::size_t species=0u;species<MethaneSpeciesCount;++species)
						candidate.sourceDelta_[(1u+species)*cells+cell]=
							canonicalF32(packets[cell].constituentDelta[species]);
					candidate.sourceDelta_[8u*cells+cell]=
						canonicalF32(packets[cell].sensibleEnergyDeltaJPerM3);
					candidate.reactedFuelKGPerM3_[cell]=packets[cell].reactedFuelKGPerM3;
					candidate.oxidizedCarbonKGPerM3_[cell]=packets[cell].oxidizedCarbonKGPerM3;
					candidate.grossCarbonFormedKGPerM3_[cell]=packets[cell].grossCarbonFormedKGPerM3;
					candidate.gasHeatReleaseWPerM3_[cell]=packets[cell].gasHeatReleaseWPerM3;
					candidate.sootHeatReleaseWPerM3_[cell]=packets[cell].sootHeatReleaseWPerM3;
					candidate.pilotEnergyDeltaJPerM3_[cell]=packets[cell].pilotEnergyDeltaJPerM3;
					candidate.pilotExpansionIntegral_[cell]=packets[cell].pilotExpansionIntegral;
					candidate.radiativeCoolingWPerM3_[cell]=packets[cell].radiativeCoolingWPerM3;
					const double extraDiv=cell<companionScaledDiv.size()?companionScaledDiv[cell]:0.0;
					double scaled=0.0;
					if(!FrozenSourcePacketExpansionAdmissible(ToConservativeVector(sourceBeginning[cell]),
						sourceBeginning[cell].temperatureK,packets[cell],request.timeStepS,fuel,
						FireStateProducerPrecision::Binary32,&scaled,cellError,extraDiv,
						request.symmetricExpansionBound))return false;
					scaledExpansion[cell]=scaled;
					float divergenceTargetPerS=static_cast<float>(scaled/
						static_cast<double>(request.timeStepS));
					if(divergenceTargetPerS==0.0f)divergenceTargetPerS=0.0f;
					if(!std::isfinite(divergenceTargetPerS))
						return Fail(cellError,
							"production canonical source divergence target is noncanonical");
					candidate.divergenceTargetPerS_[cell]=divergenceTargetPerS;
					return true;
				};
				if(!ParallelSourceCells(cells,request.workerCount,packetCell,error))return false;
				// The maximum is reduced serially in cell order, as before.
				for(std::size_t cell=0u;cell<cells;++cell)
					candidate.maximumScaledExpansion_=std::max(
						candidate.maximumScaledExpansion_,scaledExpansion[cell]);
				candidate.floorHeatingWPerM3_=std::move(floorHeating);
				candidate.floorIrradianceWPerM2_=std::move(floorIrradiance);
				candidate.floorWallTemperatureK_=std::move(floorWall);
				candidate.floorConvectiveFluxWPerM2_=std::move(floorFlux);
				candidate.chemGasSourceRateKGPerM3S_=std::move(chemGasSourceRate);
				candidate.radiationBeta_=factor.beta;candidate.radiationGamma_=factor.gamma;
				candidate.radiationEscapeFactor_=factor.accepted;
				candidate.beginningStateIdentity_=UINT64_C(14695981039346656037);
				HashDomain(candidate.beginningStateIdentity_,
					"RISE canonical frozen source beginning v1");
				HashUInt64(candidate.beginningStateIdentity_,request.shape.nx);
				HashUInt64(candidate.beginningStateIdentity_,request.shape.ny);
				HashUInt64(candidate.beginningStateIdentity_,request.shape.nz);
				HashFloat(candidate.beginningStateIdentity_,request.shape.cellWidthM);
				// Fast mode: identities are lineage tokens (the attempt identity already digests
				// the beginning state), not byte-wise content hashes of the full grids.
				const bool fastIdentities=FireFastMode(config);
				candidate.fastMode_=fastIdentities;
				if(fastIdentities)HashUInt64(candidate.beginningStateIdentity_,request.attemptIdentity);
				else{
				HashFloatValues(candidate.beginningStateIdentity_,
					request.beginningConservativeValues);
				HashFloatValues(candidate.beginningStateIdentity_,canonicalTemperatureK);}
				candidate.beginningTemperatureK_=std::move(canonicalTemperatureK);
				candidate.reactionControlIdentity_=UINT64_C(14695981039346656037);
				HashDomain(candidate.reactionControlIdentity_,
					"RISE canonical frozen source reaction control v2");
				if(fastIdentities)HashUInt64(candidate.reactionControlIdentity_,request.attemptIdentity);
				else{
				HashDoubleValues(candidate.reactionControlIdentity_,request.mixingTimeS);
				HashByteValues(candidate.reactionControlIdentity_,request.pilotCommandMask);
				HashDoubleValues(candidate.reactionControlIdentity_,
					request.sourceEvaluationTemperatureK);
				HashFloatValues(candidate.reactionControlIdentity_,eligibilityValues);
				HashByteValues(candidate.reactionControlIdentity_,request.sourceBoundaryContactMask);}
				HashUInt64(candidate.reactionControlIdentity_,request.pilotEstablished?1u:0u);
				HashDouble(candidate.reactionControlIdentity_,
					fireCase.derived.maximumAcceptedTemperatureK);
				HashDouble(candidate.reactionControlIdentity_,
					fireCase.derived.pilotExpansionVolumeRatioCap);
				if(!fastIdentities)for(const MethaneReactionStep& reaction:reactions){
					HashDouble(candidate.reactionControlIdentity_,reaction.pilotSetpointTemperatureK);
					HashUInt64(candidate.reactionControlIdentity_,reaction.primaryEligible?1u:0u);
				}
				HashString(candidate.reactionControlIdentity_,transport.RecordId());
				candidate.sourceInputIdentity_=UINT64_C(14695981039346656037);
				HashDomain(candidate.sourceInputIdentity_,
					"RISE canonical frozen source raw input v2");
				HashUInt64(candidate.sourceInputIdentity_,request.attemptIdentity);
				HashFloat(candidate.sourceInputIdentity_,request.timeStepS);
				HashDouble(candidate.sourceInputIdentity_,request.beginningTimeS);
				HashUInt64(candidate.sourceInputIdentity_,candidate.beginningStateIdentity_);
				HashUInt64(candidate.sourceInputIdentity_,candidate.reactionControlIdentity_);
				HashString(candidate.sourceInputIdentity_,fuel.RecordId());
				HashString(candidate.sourceInputIdentity_,transport.RecordId());
				HashString(candidate.sourceInputIdentity_,opacity.RecordId());
				HashString(candidate.sourceInputIdentity_,fireCase.caseRecordId);
				HashDouble(candidate.sourceInputIdentity_,volume);
				HashDouble(candidate.sourceInputIdentity_,
					fireCase.derived.pilotAmbientTemperatureK);
				HashDouble(candidate.sourceInputIdentity_,
					fireCase.derived.referenceHeatReleaseRateW);
				HashDouble(candidate.sourceInputIdentity_,
					fireCase.derived.effectiveRadiativeFraction);
				HashUInt64(candidate.sourceInputIdentity_,request.predictiveRadiation?1u:0u);
				if(floorRadiation){
					HashDomain(candidate.sourceInputIdentity_,"RISE canonical frozen source floor input v1");
					HashDouble(candidate.sourceInputIdentity_,fireCase.derived.floorEmissivity);
					if(!fastIdentities){
					HashByteValues(candidate.sourceInputIdentity_,request.floorAbsorbingFaceMask);
					HashFloatValues(candidate.sourceInputIdentity_,request.floorTangentialSpeedMPerS);}
				}
				if(inertPlume&&!request.suppressInertPlumeHeat){
					HashDomain(candidate.sourceInputIdentity_,"RISE canonical frozen source r271 inert plume v1");
					HashDouble(candidate.sourceInputIdentity_,FireCase::InertPlumeHeatW);
					for(std::size_t z=0u;z<static_cast<std::size_t>(FireCase::InertPlumeLayers);++z)
						HashDouble(candidate.sourceInputIdentity_,FireCase::InertPlumeFraction(z));
					if(FireCase::InertPlumeSeedAmplitude(config)!=0.0){
						HashDomain(candidate.sourceInputIdentity_,"RISE canonical frozen source r271 inert seed v1");
						HashDouble(candidate.sourceInputIdentity_,FireCase::InertPlumeSeedAmplitude(config));}
				}
				const double sootLsp=MethaneSootLspPrefactorSetting(config);
				const double sootRadCap=MethaneSootRadiativeFractionCapSetting(config);
				const int sootSelfAbs=MethaneSootSelfAbsorptionSetting(config);
				if((sootLsp>0.0)||(sootRadCap>0.0)||(sootSelfAbs>0)){
					HashDomain(candidate.sourceInputIdentity_,"RISE canonical frozen source soot closure v1");
					HashDouble(candidate.sourceInputIdentity_,sootLsp);
					HashUInt64(candidate.sourceInputIdentity_,
						static_cast<std::uint64_t>(sootLsp>0.0?MethaneSootLtbMixingCapSetting(config):0));
					HashDouble(candidate.sourceInputIdentity_,
						sootLsp>0.0?MethaneSootLtbDiameterNMSetting(config):0.0);
					HashDouble(candidate.sourceInputIdentity_,sootRadCap);
					HashUInt64(candidate.sourceInputIdentity_,static_cast<std::uint64_t>(sootSelfAbs));
				}
				candidate.sourceMemos_=request.sourceMemos;
				candidate.FinalizeIdentities();
				if(!candidate.Matches(error))return false;
				result=std::move(candidate);return true;
				} catch(const std::bad_alloc&) {
					result=FireProductionFrozenSourcePacketSeal();
					return SourceAuthorityFailWithoutThrow(error,
						"production canonical source allocation failed");
				} catch(const std::system_error&) {
					result=FireProductionFrozenSourcePacketSeal();
					return SourceAuthorityFailWithoutThrow(error,
						"production canonical source worker creation failed");
				} catch(const std::exception&) {
					result=FireProductionFrozenSourcePacketSeal();
					return SourceAuthorityFailWithoutThrow(error,
						"production canonical source worker task failed");
				} catch(...) {
					result=FireProductionFrozenSourcePacketSeal();
					return SourceAuthorityFailWithoutThrow(error,
						"production canonical source failed with an unknown exception");
				}
			}

	}
}
