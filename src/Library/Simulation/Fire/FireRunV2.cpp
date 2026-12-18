//////////////////////////////////////////////////////////////////////
//
//  FireRunV2.cpp - see FireRunV2.h
//
//  Phase 3a: the V2 checkpoint codec (version 16), the runtime humid
//  ambient, path selection and the V2 step driver.  No V1 path calls any
//  function here except RunFireMethaneDriver's dispatch on
//  FireRunPersistenceOptions::manifoldV2 and the fast-mode conservation
//  closure (whose V1 arithmetic is the historical one).  Strict FP (no
//  fast-math, no contraction), like the rest of the fire run library.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireRunV2.h"
#include "FireCPUBackend.h"
#include "FireSixFluxRadiationV2.h"
#include "../../Utilities/FireFastMode.h"
#include "../../Utilities/FireProductionCompute.h"
#include "../../Utilities/FireProductionSourceV2.h"
#include "../../Utilities/FireSequence.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace RISE
{
	namespace FireRun
	{
		namespace
		{
			constexpr std::size_t V2Components=FireManifoldV2::ComponentCount;
			constexpr std::size_t V2Species=FireManifoldV2::SpeciesCount;
			constexpr std::size_t V2SpeciesBegin=FireManifoldV2::SpeciesBegin;
			// "RISEV2S1": the V2 section tag of a version-16 payload.
			constexpr std::uint64_t V2SectionTag=UINT64_C(0x3153325645534952);
			// The version-16 payload binding (V1's is 0x63b96d44f1a72ec8).
			constexpr std::uint64_t V2PayloadBindingKey=UINT64_C(0x7632f1a3c58e9d04);
			constexpr double UniversalGasConstant=8314.46261815324;

			bool Fail(std::string* error,const std::string& message)
			{
				if(error)*error=message;return false;
			}

			bool FiniteVector(const std::vector<double>& values)
			{
				for(const double value:values)if(!std::isfinite(value))return false;
				return true;
			}

			bool Binary32Representable(const std::vector<double>& values)
			{
				for(const double value:values)
					if(static_cast<double>(static_cast<float>(value))!=value)return false;
				return true;
			}

			// The structural invariants the codec guarantees on both sides.
			bool ValidV2CheckpointState(const FireRunV2CheckpointState& state,std::string* error)
			{
				const std::size_t cells=state.CellCount();
				if(state.conservativeV2.empty()||state.conservativeV2.size()%V2Components!=0u||cells==0u)
					return Fail(error,"V2 checkpoint tuple is empty or not 11 components per cell");
				if(state.producerPrecision!=FireStateProducerPrecision::Binary32&&
					state.producerPrecision!=FireStateProducerPrecision::Binary64)
					return Fail(error,"V2 checkpoint producer precision is invalid");
				if(!FiniteVector(state.conservativeV2))return Fail(error,"V2 checkpoint tuple is not finite");
				if(state.producerPrecision==FireStateProducerPrecision::Binary32&&
					!Binary32Representable(state.conservativeV2))
					return Fail(error,"V2 checkpoint binary32 tuple is not binary32-representable");
				if(state.temperatureK.size()!=cells)return Fail(error,"V2 checkpoint temperature count mismatch");
				for(const double t:state.temperatureK)
					if(!std::isfinite(t)||!(t>0.0))return Fail(error,"V2 checkpoint temperature is not positive");
				auto perCell=[cells](const std::vector<double>& values){
					return values.empty()||values.size()==cells;};
				if(!perCell(state.radSyncCarryJPerM3)||
					(!state.interphaseCarry.empty()&&state.interphaseCarry.size()!=V2Components*cells))
					return Fail(error,"V2 checkpoint carry does not match the cells");
				if(!FiniteVector(state.interphaseCarry)||!FiniteVector(state.radSyncCarryJPerM3))
					return Fail(error,"V2 checkpoint carry is not finite");
				if(!perCell(state.incidentRadiationWPerM2))
					return Fail(error,"V2 checkpoint incident radiation does not match the cells");
				for(const double g:state.incidentRadiationWPerM2)
					if(!std::isfinite(g)||g<0.0)return Fail(error,"V2 checkpoint incident radiation is not finite and >= 0");
				for(std::size_t i=0u;i<state.interphaseCarry.size();++i)
					if(i/cells!=FireManifoldV2::EnergyComponent&&state.interphaseCarry[i]>0.0)
						return Fail(error,"V2 checkpoint interphase carry has a positive mass component");
				const bool anyMomentum=!state.interphaseMomentumCarryKGPerM2S[0].empty()||
					!state.interphaseMomentumCarryKGPerM2S[1].empty()||!state.interphaseMomentumCarryKGPerM2S[2].empty();
				for(const auto& axis:state.interphaseMomentumCarryKGPerM2S){
					if(anyMomentum&&axis.empty())return Fail(error,"V2 checkpoint momentum carry is incomplete");
					if(!perCell(axis))return Fail(error,"V2 checkpoint momentum carry does not match the cells");
					if(!FiniteVector(axis))return Fail(error,"V2 checkpoint momentum carry is not finite");
				}
				if(state.bedState.enabled&&!state.bedState.Active())
					return Fail(error,"V2 checkpoint bed state is inconsistent");
				return true;
			}

			bool WriteBed(CheckpointWriter& writer,const FireSim::FireCharBedState& bed)
			{
				const unsigned char active=bed.Active()?1u:0u;
				if(!writer.Pod(active))return false;
				if(!active)return true;
				RISECBOR64::Value value;RISECBOR64::Bytes bytes;std::string error;
				if(!FireSim::EncodeCharBedState(bed,value,&error)||!RISECBOR64::Encode(value,bytes,&error))return false;
				const std::uint64_t size=static_cast<std::uint64_t>(bytes.size());
				return writer.Pod(size)&&(size==0u||writer.Bytes(bytes.data(),bytes.size()));
			}

			bool ReadBed(CheckpointReader& reader,FireSim::FireCharBedState& bed)
			{
				bed.Clear();
				unsigned char active=0u;
				if(!reader.Pod(active)||active>1u)return false;
				if(!active)return true;
				std::uint64_t size=0u;
				if(!reader.Pod(size)||size==0u||size>(std::uint64_t(1u)<<30u))return false;
				RISECBOR64::Bytes bytes(static_cast<std::size_t>(size));
				if(!reader.Bytes(bytes.data(),bytes.size()))return false;
				RISECBOR64::Value value;std::string error;
				return RISECBOR64::DecodeCanonical(bytes,value,&error)&&
					FireSim::DecodeCharBedState(value,bed,&error)&&bed.Active();
			}

			// The run prefix of a version-16 payload: every V1 prefix field except the
			// 9-component cell states and the Phase 2 / W2 companion sections.
			bool WriteRunPrefix(CheckpointWriter& writer,const MethaneRunCheckpoint& run)
			{
				if(!writer.String(run.caseRecordId)||!writer.String(run.producerBuildId))return false;
				for(const std::size_t dimension:run.dimensions){
					const std::uint64_t encoded=dimension;if(!writer.Pod(encoded))return false;}
				const SolverFrameValues& v=run.values;
				return writer.Pod(run.cellWidthM)&&
					WriteMACField(writer,run.momentum)&&WriteMACField(writer,run.velocity)&&
					WriteSolverFrameValues(writer,v)&&
					WriteArithmeticVector(writer,run.centerlineTemperatureIntegral)&&
					WriteArithmeticVector(writer,run.centerlineVelocityIntegral)&&
					WriteArithmeticVector(writer,run.planeHeatReleaseIntegral)&&
					writer.Pod(run.centerlineStatisticsDurationS)&&
					writer.Pod(run.simulationTimeS)&&writer.Pod(run.previousStepS)&&
					writer.Pod(run.lastAcceptedStepS)&&writer.Pod(run.acceptedSteps)&&
					WriteArithmeticVector(writer,v.acceptedMaximumTemperatureHistoryK)&&
					writer.String(v.migrationCertificateId)&&writer.String(v.migrationOldBuildId)&&
					writer.String(v.migrationNewBuildId)&&writer.Pod(v.migrationAcceptedStepCount)&&
					writer.Pod(v.migrationResumedFromStep)&&
					writer.String(v.activeSetAlgorithmVersion)&&
					writer.Pod(v.maximumActiveSetComplementarityDiscrepancyMPerS)&&
					writer.Pod(v.discontinuousActiveSetEvents)&&
					writer.Pod(v.maximumActiveSetCycleLength)&&
					writer.Pod(v.maximumActiveSetDifferingFaceCount)&&
					writer.Pod(v.activeSetThreadIdentity)&&
					writer.Pod(v.activeSetThreadIdentityChecked)&&
					writer.String(v.priorActiveSetAlgorithmVersion);
			}

			bool ReadRunPrefix(CheckpointReader& reader,MethaneRunCheckpoint& run)
			{
				if(!reader.String(run.caseRecordId)||!reader.String(run.producerBuildId))return false;
				for(std::size_t& dimension:run.dimensions){std::uint64_t encoded=0u;
					if(!reader.Pod(encoded)||encoded>(std::uint64_t(1u)<<20u))return false;
					dimension=static_cast<std::size_t>(encoded);}
				SolverFrameValues& v=run.values;
				return reader.Pod(run.cellWidthM)&&
					ReadMACField(reader,run.momentum)&&ReadMACField(reader,run.velocity)&&
					ReadSolverFrameValues(reader,v)&&
					ReadArithmeticVector(reader,run.centerlineTemperatureIntegral)&&
					ReadArithmeticVector(reader,run.centerlineVelocityIntegral)&&
					ReadArithmeticVector(reader,run.planeHeatReleaseIntegral)&&
					reader.Pod(run.centerlineStatisticsDurationS)&&
					reader.Pod(run.simulationTimeS)&&reader.Pod(run.previousStepS)&&
					reader.Pod(run.lastAcceptedStepS)&&reader.Pod(run.acceptedSteps)&&
					ReadArithmeticVector(reader,v.acceptedMaximumTemperatureHistoryK,1000000u)&&
					reader.String(v.migrationCertificateId)&&reader.String(v.migrationOldBuildId)&&
					reader.String(v.migrationNewBuildId)&&reader.Pod(v.migrationAcceptedStepCount)&&
					reader.Pod(v.migrationResumedFromStep)&&
					reader.String(v.activeSetAlgorithmVersion)&&
					reader.Pod(v.maximumActiveSetComplementarityDiscrepancyMPerS)&&
					reader.Pod(v.discontinuousActiveSetEvents)&&
					reader.Pod(v.maximumActiveSetCycleLength)&&
					reader.Pod(v.maximumActiveSetDifferingFaceCount)&&
					reader.Pod(v.activeSetThreadIdentity)&&
					reader.Pod(v.activeSetThreadIdentityChecked)&&
					reader.String(v.priorActiveSetAlgorithmVersion);
			}

			bool WriteBinding(CheckpointWriter& writer,const FireRunV2RunBinding& b)
			{
				const unsigned char enabled=static_cast<unsigned char>((b.bedEnabled?1u:0u)|(b.bedOnly?2u:0u));
				const unsigned char isothermal=b.bedIsothermalInit?1u:0u;
				return writer.String(b.fuelRecordIdV2)&&writer.Pod(b.ambientTemperatureK)&&
					writer.Pod(b.ambientRelativeHumidity)&&writer.Pod(enabled)&&writer.Pod(isothermal)&&
					writer.Pod(b.bedInitialTemperatureK)&&writer.Pod(b.bedInitialCharKGPerM2)&&
					writer.Pod(b.bedInitialWaterKGPerM2)&&writer.Pod(b.bedInitialFuelKGPerM2)&&
					writer.Pod(b.bedEmissivity)&&writer.Pod(b.bedConvectionWPerM2K);
			}

			bool ReadBinding(CheckpointReader& reader,FireRunV2RunBinding& b)
			{
				unsigned char enabled=0u,isothermal=0u;
				if(!reader.String(b.fuelRecordIdV2)||!reader.Pod(b.ambientTemperatureK)||
					!reader.Pod(b.ambientRelativeHumidity)||!reader.Pod(enabled)||enabled>3u||
					((enabled&2u)!=0u&&(enabled&1u)==0u)||
					!reader.Pod(isothermal)||isothermal>1u||!reader.Pod(b.bedInitialTemperatureK)||
					!reader.Pod(b.bedInitialCharKGPerM2)||!reader.Pod(b.bedInitialWaterKGPerM2)||
					!reader.Pod(b.bedInitialFuelKGPerM2)||!reader.Pod(b.bedEmissivity)||
					!reader.Pod(b.bedConvectionWPerM2K))return false;
				b.bedEnabled=(enabled&1u)!=0u;b.bedOnly=(enabled&2u)!=0u;b.bedIsothermalInit=isothermal!=0u;
				return true;
			}

			bool ValidBinding(const FireRunV2RunBinding& b)
			{
				return b.fuelRecordIdV2.size()==64u&&std::isfinite(b.ambientTemperatureK)&&b.ambientTemperatureK>0.0&&
					std::isfinite(b.ambientRelativeHumidity)&&b.ambientRelativeHumidity>=0.0&&
					b.ambientRelativeHumidity<=1.0&&std::isfinite(b.bedInitialTemperatureK)&&
					std::isfinite(b.bedInitialCharKGPerM2)&&std::isfinite(b.bedInitialWaterKGPerM2)&&
					std::isfinite(b.bedInitialFuelKGPerM2)&&std::isfinite(b.bedEmissivity)&&
					std::isfinite(b.bedConvectionWPerM2K)&&(b.bedEnabled||(!b.bedIsothermalInit&&!b.bedOnly));
			}

			// What the payload binds beyond the section's own invariants.
			bool ValidV2Checkpoint(const FireRunV2Checkpoint& checkpoint,std::string& error)
			{
				const MethaneRunCheckpoint& run=checkpoint.run;
				if(!run.states.empty()||run.condensableState.Active()||run.wetCompanionState.Active()||
					run.charBedState.Active()){
					error="a V2 checkpoint carries its state in the V2 section only (no V1 cells, "
						"condensable organics, wet companion or V1 bed)";return false;}
				if(!ValidV2CheckpointState(checkpoint.v2,&error))return false;
				if(!ValidBinding(checkpoint.binding)){error="V2 checkpoint run binding is invalid";return false;}
				if(checkpoint.binding.bedEnabled!=checkpoint.v2.bedState.Active()){
					error="V2 checkpoint bed state does not match its run binding";return false;}
				const std::size_t cells=run.dimensions[0]*run.dimensions[1]*run.dimensions[2];
				if(cells==0u||checkpoint.v2.CellCount()!=cells||!std::isfinite(run.cellWidthM)||!(run.cellWidthM>0.0)){
					error="V2 checkpoint dimensions do not match its tuple";return false;}
				const FireSim::FireCharBedState& bed=checkpoint.v2.bedState;
				if(bed.Active()&&(bed.nx!=run.dimensions[0]||bed.ny!=run.dimensions[1])){
					error="V2 checkpoint bed does not cover the floor";return false;}
				if(!AcceptedCheckpointTimelineValid(run)){
					error="V2 checkpoint accepted timeline is invalid";return false;}
				return true;
			}

			bool WriteV2Payload(CheckpointWriter& writer,const FireRunV2Checkpoint& checkpoint)
			{
				if(!WriteRunPrefix(writer,checkpoint.run)||!WriteBinding(writer,checkpoint.binding)||
					!WriteFireRunV2CheckpointState(writer,checkpoint.v2))
					return false;
				const std::uint64_t binding=writer.Checksum()^V2PayloadBindingKey;
				return writer.Pod(binding);
			}

			bool WriteV2File(CheckpointWriter& writer,const FireRunV2Checkpoint& checkpoint,std::string& error)
			{
				const char magic[16]={'R','I','S','E','F','I','R','E','C','H','K','P','T','1',0,0};
				const std::uint64_t version=FireRunCheckpointV2Version,endian=0x0102030405060708ull,zero=0u;
				if(!writer.HeaderBytes(magic,sizeof(magic))||!writer.HeaderBytes(&version,sizeof(version))||
					!writer.HeaderBytes(&endian,sizeof(endian))||!writer.HeaderBytes(&zero,sizeof(zero))||
					!writer.HeaderBytes(&zero,sizeof(zero))||!WriteV2Payload(writer,checkpoint)){
					error="cannot serialize complete V2 run checkpoint";return false;}
				const std::uint64_t payloadBytes=writer.PayloadBytes(),checksum=writer.Checksum();
				if(!writer.SeekHeader(32)||!writer.HeaderBytes(&payloadBytes,sizeof(payloadBytes))||
					!writer.HeaderBytes(&checksum,sizeof(checksum))||!writer.Finish()){
					error="cannot finalize V2 run checkpoint";return false;}
				return true;
			}
		}

		bool FireRunV2RunBinding::SameAs(const FireRunV2RunBinding& o) const
		{
			return fuelRecordIdV2==o.fuelRecordIdV2&&DoubleBits(ambientTemperatureK)==DoubleBits(o.ambientTemperatureK)&&
				DoubleBits(ambientRelativeHumidity)==DoubleBits(o.ambientRelativeHumidity)&&
				bedEnabled==o.bedEnabled&&bedOnly==o.bedOnly&&bedIsothermalInit==o.bedIsothermalInit&&
				DoubleBits(bedInitialTemperatureK)==DoubleBits(o.bedInitialTemperatureK)&&
				DoubleBits(bedInitialCharKGPerM2)==DoubleBits(o.bedInitialCharKGPerM2)&&
				DoubleBits(bedInitialWaterKGPerM2)==DoubleBits(o.bedInitialWaterKGPerM2)&&
				DoubleBits(bedInitialFuelKGPerM2)==DoubleBits(o.bedInitialFuelKGPerM2)&&
				DoubleBits(bedEmissivity)==DoubleBits(o.bedEmissivity)&&
				DoubleBits(bedConvectionWPerM2K)==DoubleBits(o.bedConvectionWPerM2K);
		}

		// ------------------------------------------------------------------ V2 section codec

		bool WriteFireRunV2CheckpointState(CheckpointWriter& writer,const FireRunV2CheckpointState& state)
		{
			if(!ValidV2CheckpointState(state,nullptr))return false;
			const std::uint64_t tag=V2SectionTag,components=V2Components,cells=state.CellCount();
			const unsigned char precision=static_cast<unsigned char>(state.producerPrecision);
			if(!writer.Pod(tag)||!writer.Pod(components)||!writer.Pod(cells)||!writer.Pod(precision)||
				!WriteArithmeticVector(writer,state.conservativeV2)||
				!WriteArithmeticVector(writer,state.temperatureK)||
				!WriteArithmeticVector(writer,state.interphaseCarry))return false;
			for(const auto& axis:state.interphaseMomentumCarryKGPerM2S)
				if(!WriteArithmeticVector(writer,axis))return false;
			return WriteArithmeticVector(writer,state.radSyncCarryJPerM3)&&WriteBed(writer,state.bedState)&&
				WriteArithmeticVector(writer,state.incidentRadiationWPerM2);
		}

		bool ReadFireRunV2CheckpointState(CheckpointReader& reader,FireRunV2CheckpointState& state)
		{
			state=FireRunV2CheckpointState();
			std::uint64_t tag=0u,components=0u,cells=0u;unsigned char precision=0u;
			if(!reader.Pod(tag)||tag!=V2SectionTag||!reader.Pod(components)||components!=V2Components||
				!reader.Pod(cells)||cells==0u||cells>100000000u||!reader.Pod(precision))return false;
			state.producerPrecision=static_cast<FireStateProducerPrecision>(precision);
			FireRunV2CheckpointState decoded;
			decoded.producerPrecision=state.producerPrecision;
			if(!ReadArithmeticVector(reader,decoded.conservativeV2,V2Components*cells)||
				decoded.conservativeV2.size()!=V2Components*cells||
				!ReadArithmeticVector(reader,decoded.temperatureK,cells)||
				!ReadArithmeticVector(reader,decoded.interphaseCarry,V2Components*cells))return false;
			for(auto& axis:decoded.interphaseMomentumCarryKGPerM2S)
				if(!ReadArithmeticVector(reader,axis,cells))return false;
			if(!ReadArithmeticVector(reader,decoded.radSyncCarryJPerM3,cells)||!ReadBed(reader,decoded.bedState)||
				!ReadArithmeticVector(reader,decoded.incidentRadiationWPerM2,cells)||
				!ValidV2CheckpointState(decoded,nullptr))return false;
			state=std::move(decoded);
			return true;
		}

		// ------------------------------------------------------------------ version-16 files

		bool SerializeFireRunV2Checkpoint(const FireRunV2Checkpoint& checkpoint,RISECBOR64::Bytes& file,
			std::string& error)
		{
			if(!ValidV2Checkpoint(checkpoint,error))return false;
			RISECBOR64::Bytes candidate;
			CheckpointWriter writer(InMemoryCheckpointFile{},candidate);
			if(!WriteV2File(writer,checkpoint,error))return false;
			file.swap(candidate);
			return true;
		}

		bool SaveFireRunV2Checkpoint(const std::filesystem::path& path,const FireRunV2Checkpoint& checkpoint,
			std::string& error)
		{
			if(!ValidV2Checkpoint(checkpoint,error))return false;
			if(path.has_parent_path())std::filesystem::create_directories(path.parent_path());
#if defined(_WIN32)
			const long long processId=static_cast<long long>(::_getpid());
#else
			const long long processId=static_cast<long long>(::getpid());
#endif
			const std::filesystem::path temporary=path.string()+".tmp."+std::to_string(processId);
			bool written=false;
			{
				CheckpointWriter writer(temporary);
				if(!writer.Good()){error="cannot open V2 run checkpoint";return false;}
				written=WriteV2File(writer,checkpoint,error);
			}
			if(!written||!DurableSyncFileAndDirectory(temporary,error)||
				!AtomicReplaceCheckpoint(temporary,path,error)){
				std::error_code ignored;std::filesystem::remove(temporary,ignored);return false;}
			return true;
		}

		std::uint64_t FireRunCheckpointFileVersion(const std::filesystem::path& path,std::string& error)
		{
			CheckpointReader reader(path);
			char magic[16]={};std::uint64_t version=0u;
			const char expected[16]={'R','I','S','E','F','I','R','E','C','H','K','P','T','1',0,0};
			if(!reader.Good()||!reader.HeaderBytes(magic,sizeof(magic))||
				std::memcmp(magic,expected,sizeof(magic))!=0||!reader.HeaderBytes(&version,sizeof(version))){
				error="not a fire run checkpoint";return 0u;}
			return version;
		}

		bool LoadFireRunV2Checkpoint(const std::filesystem::path& path,FireRunV2Checkpoint& checkpoint,
			std::string& error)
		{
			std::error_code sizeError;
			const std::uintmax_t exactFileBytes=std::filesystem::file_size(path,sizeError);
			CheckpointReader reader(path);
			if(!reader.Good()){error="cannot open V2 run checkpoint";return false;}
			char magic[16]={};std::uint64_t version=0u,endian=0u,payloadBytes=0u,checksum=0u;
			const char expected[16]={'R','I','S','E','F','I','R','E','C','H','K','P','T','1',0,0};
			if(!reader.HeaderBytes(magic,sizeof(magic))||std::memcmp(magic,expected,sizeof(magic))!=0||
				!reader.HeaderBytes(&version,sizeof(version))){
				error="V2 run checkpoint header is invalid";return false;}
			if(version!=FireRunCheckpointV2Version){
				error="run checkpoint version "+std::to_string(version)+" is not a V2 checkpoint (version 16); "
					"a V1 checkpoint is read by LoadMethaneRunCheckpoint";return false;}
			if(!reader.HeaderBytes(&endian,sizeof(endian))||endian!=0x0102030405060708ull||
				!reader.HeaderBytes(&payloadBytes,sizeof(payloadBytes))||
				!reader.HeaderBytes(&checksum,sizeof(checksum))||payloadBytes>64ull*1024ull*1024ull*1024ull||
				sizeError||exactFileBytes!=48ull+payloadBytes){
				error="V2 run checkpoint header is invalid or the file is truncated";return false;}
			if(!VerifyCheckpointPayloadChecksum(path,payloadBytes,checksum,error))return false;
			reader.SetLimit(payloadBytes);
			FireRunV2Checkpoint decoded;
			std::uint64_t binding=0u;
			if(!ReadRunPrefix(reader,decoded.run)||!ReadBinding(reader,decoded.binding)||
				!ReadFireRunV2CheckpointState(reader,decoded.v2)){
				error="V2 run checkpoint payload is incomplete or corrupt";return false;}
			// The binding is the FNV-1a of everything before it, keyed: computed from the
			// bytes read so far, before the binding itself enters the running checksum.
			{
				CheckpointWriter digest;
				if(!WriteRunPrefix(digest,decoded.run)||!WriteBinding(digest,decoded.binding)||
					!WriteFireRunV2CheckpointState(digest,decoded.v2)){
					error="V2 run checkpoint payload does not re-encode";return false;}
				if(!reader.Pod(binding)||binding!=(digest.Checksum()^V2PayloadBindingKey)||
					!reader.Finished(checksum)){
					error="V2 run checkpoint payload binding is invalid";return false;}
			}
			decoded.run.checkpointFormatVersion=version;
			if(!ValidV2Checkpoint(decoded,error))return false;
			checkpoint=std::move(decoded);
			return true;
		}

		// ------------------------------------------------------------------ path and records

		bool SelectFireRunManifoldPath(const bool manifoldV2,const bool cpuBackend,
			FireRunManifoldPath& path,std::string* error)
		{
			path=FireRunManifoldPath::V1;
			if(!manifoldV2)return true;
			if(cpuBackend){
				path=FireRunManifoldPath::V2CPU;
				return true;
			}
			FireProductionComputeCapability capability;
			QueryFireProductionComputeCapability(capability);
			if(!capability.available){
				return Fail(error,"the V2 manifold Metal backend is unavailable on this host: "+
					(capability.structuredError.empty()?std::string("no Metal device"):capability.structuredError));
			}
			path=FireRunManifoldPath::V2Metal;
			return true;
		}

		const FireSimulationMethaneRecord* FireRunFuelRecord(const std::string& fuelId,const bool manifoldV2)
		{
			if(manifoldV2)return FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelId);
			return fuelId.empty()?&FireSimulationMethaneRecord::PhysicalV1():
				FireSimulationMethaneRecord::FindPhysicalFuelById(fuelId);
		}

		// ------------------------------------------------------------------ humid ambient (§4.1.1)

		double FireRunV2TotalDensityKGPerM3(const double* state)
		{
			double total=0.0;
			for(std::size_t component=V2SpeciesBegin;component<V2SpeciesBegin+V2Species;++component)
				total+=state[component];
			return total;
		}

		double FireRunV2RepresentedTotalDensityKGPerM3(const double* state)
		{
			double total=0.0;
			for(std::size_t component=V2SpeciesBegin;component<V2SpeciesBegin+V2Species;++component)
				total+=static_cast<double>(static_cast<float>(state[component]));
			return total;
		}

		namespace
		{
			// One closed boundary state from mass fractions in record species order, with the
			// V1 driver's arithmetic (inverse mean weight over the gas species, the ideal-gas
			// density, then each constituent), so a V1-identical composition reproduces V1.
			bool CloseStateV2(const FireSimulationMethaneRecord& fuel,const std::vector<double>& massFractions,
				const double temperatureK,FireRunStateV2& result,std::string* error)
			{
				const std::vector<std::string>& order=fuel.SpeciesOrder();
				if(order.size()!=V2Species||massFractions.size()!=V2Species)
					return Fail(error,"V2 boundary state needs the 8-species V2 record order");
				result.state.fill(0.0);result.temperatureK=temperatureK;
				double inverseWeight=0.0;
				const std::size_t gasSpecies=FireManifoldV2::GasEnd-FireManifoldV2::GasBegin;
				for(std::size_t species=0u;species<gasSpecies;++species){
					const FireThermochemistrySpecies* record=fuel.FindSpecies(order[species].c_str());
					if(!record||!(record->molecularWeightKGPerKMol>0.0))
						return Fail(error,"V2 boundary state species "+order[species]+" has no molecular weight");
					inverseWeight+=massFractions[species]/record->molecularWeightKGPerKMol;
				}
				if(!(inverseWeight>0.0)||!std::isfinite(temperatureK)||!(temperatureK>0.0))
					return Fail(error,"V2 boundary state has no gas");
				const double density=fuel.ThermodynamicPressurePa()/(UniversalGasConstant*temperatureK*inverseWeight);
				std::array<double,V2Species> densities{};
				for(std::size_t species=0u;species<V2Species;++species){
					densities[species]=massFractions[species]*density;
					result.state[V2SpeciesBegin+species]=densities[species];
				}
				double energy=0.0;
				if(!fuel.MixtureSensibleEnergyBySpeciesOrderJPerM3(densities.data(),densities.size(),
					temperatureK,energy,error))return false;
				result.state[FireManifoldV2::EnergyComponent]=energy;
				result.gasDensityKGPerM3=0.0;
				for(std::size_t species=0u;species<gasSpecies;++species)
					result.gasDensityKGPerM3+=densities[species];
				result.totalDensityKGPerM3=FireRunV2TotalDensityKGPerM3(result.state.data());
				return true;
			}
		}

		bool BuildFireRunAmbientV2(const FireSimulationMethaneRecord& fuel,const double ambientTemperatureK,
			const double ambientRelativeHumidity,FireRunStateV2& ambient,std::string* error)
		{
			ambient=FireRunStateV2();
			if(!fuel.IsValid()||fuel.SchemaVersion()!=2u)
				return Fail(error,"the humid ambient needs a V2 (schema_version 2) fuel record");
			if(!std::isfinite(ambientRelativeHumidity)||ambientRelativeHumidity<0.0||ambientRelativeHumidity>1.0)
				return Fail(error,"ambient_rh must be a number in [0, 1]");
			if(!std::isfinite(ambientTemperatureK)||ambientTemperatureK<fuel.TemperatureMinK()||
				ambientTemperatureK>fuel.TemperatureMaxK())
				return Fail(error,"the ambient temperature lies outside the V2 record domain");
			const std::size_t water=FireManifoldV2::WaterVapourComponent-V2SpeciesBegin;
			const std::size_t liquid=FireManifoldV2::LiquidWaterComponent-V2SpeciesBegin;
			const std::vector<double>& dry=fuel.AmbientMassFractions();
			if(dry.size()!=V2Species||dry[water]!=0.0||dry[liquid]!=0.0)
				return Fail(error,"the V2 record's ambient is not dry air (Z_w = 0 needs no water in it)");
			std::vector<double> fractions=dry;
			if(ambientRelativeHumidity>0.0){
				double saturationPa=0.0;
				// The one saturation curve (Phase 3a integrator decision): the record's, as the
				// saturation adjustment evaluates it, so rh = 1 starts at equilibrium.
				if(!FireSim::LiquidWaterSaturationPressurePaV2(fuel,ambientTemperatureK,saturationPa,error))return false;
				const double moleFraction=ambientRelativeHumidity*saturationPa/fuel.ThermodynamicPressurePa();
				if(!(moleFraction<1.0))
					return Fail(error,"ambient_rh at this temperature exceeds the thermodynamic pressure (x_H2O >= 1)");
				// Isobaric mixing of dry air (mole fractions x_d) with vapour: x = (1 - x_w) x_d + x_w e_H2O.
				const std::vector<std::string>& order=fuel.SpeciesOrder();
				const std::size_t gasSpecies=FireManifoldV2::GasEnd-FireManifoldV2::GasBegin;
				std::array<double,V2Species> weight{};
				double dryMoles=0.0;
				for(std::size_t species=0u;species<gasSpecies;++species){
					const FireThermochemistrySpecies* record=fuel.FindSpecies(order[species].c_str());
					if(!record||!(record->molecularWeightKGPerKMol>0.0))
						return Fail(error,"V2 ambient species "+order[species]+" has no molecular weight");
					weight[species]=record->molecularWeightKGPerKMol;
					dryMoles+=dry[species]/weight[species];
				}
				double mass=0.0;
				std::array<double,V2Species> speciesMass{};
				for(std::size_t species=0u;species<gasSpecies;++species){
					const double mole=(1.0-moleFraction)*(dry[species]/weight[species])/dryMoles+
						(species==water?moleFraction:0.0);
					speciesMass[species]=mole*weight[species];
					mass+=speciesMass[species];
				}
				for(std::size_t species=0u;species<V2Species;++species)
					fractions[species]=species<gasSpecies?speciesMass[species]/mass:0.0;
				ambient.waterVapourMoleFraction=moleFraction;
				ambient.saturationPressurePa=saturationPa;
			}
			if(!CloseStateV2(fuel,fractions,ambientTemperatureK,ambient,error))return false;
			// Along (0, Z_w): no fuel stream, and every water molecule is the water stream's.
			ambient.state[FireManifoldV2::FuelMixtureFractionComponent]=0.0;
			ambient.state[FireManifoldV2::WaterMixtureFractionComponent]=
				ambient.state[FireManifoldV2::WaterVapourComponent];
			return true;
		}

		bool BuildFireRunRepresentedAmbientV2(const FireSimulationMethaneRecord& fuel,const double ambientTemperatureK,
			const double ambientRelativeHumidity,const double acceptedMinK,const double acceptedMaxK,
			FireRunStateV2& ambient,std::array<double,FireManifoldV2::ComponentCount>& represented,
			double& representedTemperatureK,std::string* error)
		{
			if(!BuildFireRunAmbientV2(fuel,ambientTemperatureK,ambientRelativeHumidity,ambient,error))return false;
			for(std::size_t component=0u;component<V2Components;++component)
				represented[component]=static_cast<double>(static_cast<float>(ambient.state[component]));
			// The represented ambient's own temperature (the initial field's, which resume
			// re-inverts) and the saturation adjustment's verdict on it: no spurious
			// condensation at rh <= 1.
			double pressureRatio=0.0;
			return FireSim::InvertAcceptedConservativeStateV2(fuel,represented.data(),V2Components,acceptedMinK,acceptedMaxK,
				FireStateProducerPrecision::Binary32,representedTemperatureK,pressureRatio,error)&&
				FireRunV2StateUndersaturated(fuel,represented.data(),representedTemperatureK,error);
		}

		bool FireRunV2StateUndersaturated(const FireSimulationMethaneRecord& fuel,const double* state,
			const double temperatureK,std::string* error)
		{
			if(!state)return Fail(error,"no V2 state");
			if(state[FireManifoldV2::LiquidWaterComponent]!=0.0)
				return Fail(error,"the state carries H2O(l)");
			FireSim::FireSaturationAdjustmentInputV2 input;
			for(std::size_t component=0u;component<V2Components;++component)
				input.state[component]=input.coneState[component]=state[component];
			double gas=0.0;
			for(std::size_t component=FireManifoldV2::GasBegin;component<FireManifoldV2::GasEnd;++component)
				gas+=state[component];
			input.temperatureK=temperatureK;input.beginningGasDensityKGPerM3=gas;
			input.timeStepS=1.0;input.saturationTimeScaleS=1.0;
			input.acceptedTemperatureMinK=FireManifoldV2::AcceptedTemperatureMinK;
			input.acceptedTemperatureMaxK=FireManifoldV2::AcceptedTemperatureMaxK;
			input.producerPrecision=FireStateProducerPrecision::Binary32;
			FireSim::FireSaturationAdjustmentResultV2 result;
			if(!FireSim::SaturationAdjustmentV2(fuel,input,result,error))return false;
			if(!result.fastExit||result.condensedWaterPhaseDeltaKGPerM3!=0.0)
				return Fail(error,"the state is supersaturated by the saturation adjustment's own test (f(0) > 0)");
			return true;
		}

		bool BuildFireRunInjectedV2(const FireSimulationMethaneRecord& fuel,FireRunStateV2& injected,
			std::string* error)
		{
			injected=FireRunStateV2();
			if(!fuel.IsValid()||fuel.SchemaVersion()!=2u)
				return Fail(error,"the V2 injected state needs a V2 (schema_version 2) fuel record");
			if(!CloseStateV2(fuel,fuel.InjectedMassFractions(),fuel.InjectedTemperatureK(),injected,error))return false;
			injected.state[FireManifoldV2::FuelMixtureFractionComponent]=injected.totalDensityKGPerM3;
			injected.state[FireManifoldV2::WaterMixtureFractionComponent]=0.0;
			return true;
		}

		double FireRunV2ReducedGravity(const double ambientTotalDensityKGPerM3,const double totalDensityKGPerM3)
		{
			if(!(totalDensityKGPerM3>0.0)||!std::isfinite(totalDensityKGPerM3)||
				!std::isfinite(ambientTotalDensityKGPerM3))return 0.0;
			return 9.80665*std::fabs(ambientTotalDensityKGPerM3-totalDensityKGPerM3)/totalDensityKGPerM3;
		}

		double FireRunV2ActiveCellSubstepS(const double dx,const double outflowSpeed,const double diffusivity,
			const double floorConvection,const double gasDensity,const double gasCp)
		{
			auto finitePositive=[](const double x){return std::isfinite(x)&&x>0.0;};
			if(!finitePositive(dx)||!std::isfinite(outflowSpeed)||outflowSpeed<0.0||
				!std::isfinite(diffusivity)||diffusivity<0.0||
				!std::isfinite(floorConvection)||floorConvection<0.0)return 0.0;
			double rate=outflowSpeed/dx+6.0*diffusivity/(dx*dx);
			if(floorConvection>0.0){
				if(!finitePositive(gasDensity)||!finitePositive(gasCp))return 0.0;
				rate+=floorConvection/(gasDensity*gasCp*dx);
			}
			if(!(rate>0.0))return std::numeric_limits<double>::infinity();
			const double bound=0.40/rate;
			return std::isfinite(bound)&&bound>0.0?bound:0.0;
		}

		bool FireRunV2CellHasPendingCarry(const FireRunV2CheckpointState& state,const std::size_t cell)
		{
			const std::size_t cells=state.CellCount();
			if(cell>=cells)return false;
			if(state.radSyncCarryJPerM3.size()==cells&&state.radSyncCarryJPerM3[cell]!=0.0)return true;
			if(state.interphaseCarry.size()==V2Components*cells)
				for(std::size_t component=0u;component<V2Components;++component)
					if(state.interphaseCarry[component*cells+cell]!=0.0)return true;
			for(const std::vector<double>& axis:state.interphaseMomentumCarryKGPerM2S)
				if(axis.size()==cells&&axis[cell]!=0.0)return true;
			return false;
		}

		float FireRunV2SteamFrameValue(const double liquidWaterKGPerM3)
		{
			const float q=static_cast<float>(liquidWaterKGPerM3);
			return q>0.0f?q:0.0f;
		}

		bool BuildFireRunV2InterphaseDelta(const FireSim::FireWetInterphaseInput& input,const std::size_t cells,
			const double timeStepS,std::vector<double>& delta,std::string* error)
		{
			delta.clear();
			if(!input.HasAnySource())return true;
			if(!input.HasData(cells))return Fail(error,"interphase sources do not cover the fire grid");
			if(!std::isfinite(timeStepS)||!(timeStepS>0.0))return Fail(error,"interphase substep is not positive");
			delta.assign(V2Components*cells,0.0);
			for(std::size_t cell=0u;cell<cells;++cell){
				const double fuel=input.massRateFuelKGPerM3S[cell]*timeStepS;
				const double water=input.massRateH2OKGPerM3S[cell]*timeStepS;
				const double energy=input.enthalpyRateWPerM3[cell]*timeStepS;
				if(!std::isfinite(fuel)||!std::isfinite(water)||!std::isfinite(energy))
					return Fail(error,"interphase sources are not finite");
				delta[FireManifoldV2::FuelMixtureFractionComponent*cells+cell]=fuel;
				delta[FireManifoldV2::FuelComponent*cells+cell]=fuel;
				delta[FireManifoldV2::WaterMixtureFractionComponent*cells+cell]=water;
				delta[FireManifoldV2::WaterVapourComponent*cells+cell]=water;
				delta[FireManifoldV2::EnergyComponent*cells+cell]=energy;
			}
			return true;
		}

		bool AddFireRunV2InterphaseCarry(const std::vector<double>& carry,const std::size_t cells,
			std::vector<double>& delta,std::string* error)
		{
			if(carry.empty())return true;
			if(carry.size()!=V2Components*cells)return Fail(error,"interphase carry does not match the cells");
			if(delta.empty())delta.assign(V2Components*cells,0.0);
			if(delta.size()!=carry.size())return Fail(error,"interphase delta does not match the cells");
			for(std::size_t i=0u;i<carry.size();++i)delta[i]+=carry[i];
			return true;
		}

		bool NextFireRunV2InterphaseCarry(const std::vector<double>& requested,const std::vector<double>& applied,
			const std::size_t cells,std::vector<double>& carry,std::string* error)
		{
			carry.clear();
			if(requested.empty()){
				if(!applied.empty())return Fail(error,"an interphase increment was applied without a request");
				return true;
			}
			if(requested.size()!=V2Components*cells||applied.size()!=requested.size())
				return Fail(error,"the admitted interphase increment does not match the request");
			std::vector<double> next(requested.size(),0.0);
			bool any=false;
			for(std::size_t i=0u;i<requested.size();++i){
				const double value=requested[i]-applied[i];
				if(!std::isfinite(value))return Fail(error,"the interphase carry is not finite");
				// The authority only withholds (part of) a withdrawal: a mass component's carry
				// lies in [requested, 0] for a withdrawal and is zero for an addition.
				if(i/cells!=FireManifoldV2::EnergyComponent&&
					(value>0.0||value<std::min(0.0,requested[i])))
					return Fail(error,"the authority admitted interphase mass it was not asked for");
				next[i]=value==0.0?0.0:value;
				any=any||value!=0.0;
			}
			if(any)carry.swap(next);
			return true;
		}

		// ------------------------------------------------------------------ Lane C seam		// ------------------------------------------------------------------ Lane C seam

		bool FillFireRunV2ScalarContract(const FireSimulationMethaneRecord& fuel,
			FireProductionScalarFCTV2Request& contract,std::string* error)
		{
			if(!fuel.IsValid()||fuel.SchemaVersion()!=2u)return Fail(error,"the V2 FCT contract needs a V2 record");
			const FireCertifiedNullspace& basis=fuel.ConservativeReconstruction();
			if(basis.nullity==0u||basis.orthonormalBasis.size()!=FireManifoldV2::MassStateDimension*basis.nullity)
				return Fail(error,"the V2 record's A_3s nullspace is invalid");
			contract.nullity=basis.nullity;
			contract.nullspaceBasis.clear();
			for(const double v:basis.orthonormalBasis)contract.nullspaceBasis.push_back(static_cast<float>(v));
			contract.coordinateProjector.assign(contract.nullity*contract.nullity,0.0f);
			for(std::size_t i=0u;i<contract.nullity;++i)contract.coordinateProjector[i*contract.nullity+i]=1.0f;
			std::array<double,V2Species> lower{},upper{};
			if(!fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(fuel.TemperatureMinK(),lower.data(),V2Species,error)||
				!fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(fuel.TemperatureMaxK(),upper.data(),V2Species,error))
				return false;
			for(std::size_t species=0u;species<V2Species;++species){
				contract.enthalpyBoundsJPerKG[species]=static_cast<float>(lower[species]);
				contract.enthalpyBoundsJPerKG[V2Species+species]=static_cast<float>(upper[species]);
			}
			contract.nuH2OMass=static_cast<float>(fuel.WaterProductMassPerFuelMass());
			// Owner-pending: the V2 records carry no feasibility envelope; the binary32
			// producer factors are the V1 record's (Phase 3a integrator decision).
			const FireAcceptedStateFeasibilityEnvelope& envelope=
				FireSimulationMethaneRecord::PhysicalV1().AcceptedStateFeasibilityEnvelope();
			contract.feasibilityFactor=static_cast<float>(envelope.kappaEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			contract.assemblyReserveFactor=static_cast<float>(envelope.remapFactorEpsilon32*
				static_cast<double>(std::numeric_limits<float>::epsilon()));
			return true;
		}

		bool FireRunV2TransportStep(const FireRunV2TransportStepRequest& request,
			FireRunV2TransportStepResult& result,std::string* error)
		{
			result=FireRunV2TransportStepResult();
			if(!request.manifold||!request.manifold->IsV2()||!request.fuel||
				request.fuel->RecordId()!=request.manifold->fuelRecordId)
				return Fail(error,"the V2 transport step needs the V2 manifold descriptor and its record");
			FireProductionProjectedHeunV2Request step;
			FireProductionScalarFCTV2Request& contract=step.scalarContract;
			contract.shape=request.shape;contract.timeStepS=request.timeStepS;contract.boundary=request.boundary;
			for(std::size_t component=0u;component<V2Components;++component){
				const float value=static_cast<float>(request.ambientState[component]);
				contract.ambient[component]=value==0.0f?0.0f:value;
			}
			contract.bottomBed=request.bottomBed;
			if(!FillFireRunV2ScalarContract(*request.fuel,contract,error))return false;
			step.beginningConservativeValues=request.beginningConservativeValues;
			step.beginningTemperatureK=request.beginningTemperatureK;
			step.sourceDelta=request.sourceDelta;
			step.divergenceTargetPerS=request.divergenceTargetPerS;
			step.beginningMomentumKGPerM2S=request.beginningMomentumKGPerM2S;
			step.externalMomentumRateKGPerM2S2=request.externalMomentumRateKGPerM2S2;
			step.bottomInjectionDensityKGPerM3=request.bottomInjectionDensityKGPerM3;
			step.forceContract.ambientDensityKGPerM3=request.forceAmbientDensityKGPerM3;
			step.forceContract.vremanCoefficient=0.07f;
			step.forceContract.gravityMPerS2={{0.0f,0.0f,-9.80665f}};
			step.ambientTemperatureK=request.ambientTemperatureK;
			step.projectionTolerancePerS=request.projectionTolerancePerS;
			step.fastAdaptiveVCycles=request.fastAdaptiveVCycles;
			step.captureAcceptedScalarFluxes=request.captureAcceptedScalarFluxes;
			step.fuelRecordId=request.fuel->RecordId();
			// Binds Lane A's increment, its target and the bed operands to this step.
			step.sourceIdentity=FireProductionV2SourceIdentity(step);
			std::string stepError;
			bool ok=false;
			if(request.useMetalBackend){
				ok=AttemptFireProductionProjectedHeunV2StepMetal(step,*request.manifold,request.fastMode,
					result.step,&stepError);
			}else{
				// The production EOS (Lane C over Lane A's predicate).
				const FireProductionV2TemperatureInversion eos=MakeFireProductionV2AcceptedStateEOS(
					*request.manifold,request.acceptedTemperatureMinK,request.acceptedTemperatureMaxK);
				ok=AttemptFireProductionProjectedHeunV2StepCPU(step,*request.manifold,eos,result.step,
					request.workerCount,&stepError);
			}
			if(ok&&result.step.accepted){
				result.accepted=true;
				result.conservativeValues=result.step.acceptedConservativeValues;
				result.temperatureK=result.step.acceptedTemperatureK;
				result.pressureRatio=result.step.acceptedPressureRatio;
				result.momentumKGPerM2S=result.step.acceptedMomentumKGPerM2S;
				result.velocityMPerS=result.step.acceptedVelocityMPerS;
				return true;
			}
			// Lane C's typed, step-size dependent rejections (FireProductionV2StepRejection);
			// any other failure, malformed or non-finite input included, is hard.
			if(!ok&&result.step.retryableRejection!=FireProductionV2StepRejection::None){
				result.retryable=true;
				if(error)*error="retryable V2 transport rejection: "+stepError;
				return true;
			}
			return Fail(error,stepError.empty()?std::string("the V2 transport step did not accept"):stepError);
		}

		namespace
		{
			void FillFireRunV2SubstepHostWorkingSet(const FireProductionProjectionShape& shape,
				const FireManifoldDescriptor& manifold,const bool bed,FireRunV2WorkingSet& w)
			{
				const std::uint64_t cells=shape.CellCount(),floor=static_cast<std::uint64_t>(shape.nx)*shape.ny;
				const std::uint64_t faces=FireProductionProjectionFaceCount(shape,0u)+
					FireProductionProjectionFaceCount(shape,1u)+FireProductionProjectionFaceCount(shape,2u);
				const std::uint64_t d=manifold.componentCount,f32=4u,f64=8u;
				const std::uint64_t str=sizeof(std::string);
				// The run's state (tuple, T, interphase carry [D], radiation sync carry) and the
				// substep's accepted copy; the binary64 MAC momentum and velocity, both copies.
				w.stateBytes=2u*cells*(2u*d*f64+2u*f64)+2u*2u*faces*f64;
				// Controls (mixing time, rho_g^n, each also copied into the request), the cell
				// velocity, the binary32 beginning tuple, the requested interphase delta (ports +
				// carry) and its copy, the pilot masks, Lane C's molecular transport result.
				w.controlBytes=cells*(4u*f64+3u*f32+d*f32+2u*d*f64+2u+(3u*f32+3u*f64));
				// Lane A's publication (live through the transport): source [D], S_div, chem rate,
				// condensed, two clips, admitted delta [D], thermal excess, four diagnostics, G,
				// radiation-sync carry, binary32 T, packets; the clip refunds per MAC face.
				w.authorityPublicationBytes=cells*(d*f32+2u*f32+f32+3u*f64+d*f64+f64+4u*f64+2u*f64+
					sizeof(FireSim::MethaneSourcePacketV2))+faces*f32;
				// Lane A's internals at the radiation stage: beginning, interphase, cone and plus
				// tuples [4D], T (binary64 and binary32), masks, the reaction steps, chem/plus T,
				// clips and admitted excess, cell momentum refunds, retry flags and messages, the
				// radiation increment and the 6-flux cell inputs (kappa, T*, H*), the expansion
				// pass's scaled target, flags and messages.
				w.authorityInternalBytes=cells*(4u*d*f64+f64+f32+4u+sizeof(FireSim::FireReactionStepV2)+
					2u*f64+3u*f64+3u*f64+1u+str+f64+3u*f64+f64+1u+str);
				// Lane B's sweep: 14 per-cell fields, the iterate (e, T_rad, residual, source,
				// lower bracket), the six directional fluxes, the final pass (residual, delta),
				// the cone totals, the publication (delta, G, e_E, T_rad, sync rate and clip,
				// carry) and two flag fields.
				w.radiationBytes=cells*(14u*f64+5u*f64+6u*f64+2u*f64+2u*f64+7u*f64+2u);
				// The bed per floor face: the column results (the sweep's, the published and the
				// clamped copy), the bed state (run, accepted and the sweep's view), the floor gas
				// inputs, the clamp's headroom, excess, banking and scale, the packed faces and
				// inlet, rho_inj, the column closures and messages.
				if(bed)w.bedBytes=floor*(3u*sizeof(FireSim::FireCharBedV2ColumnResult)+
					3u*sizeof(Simulation::CharBed::CellState)+2u*f64+4u*f64+sizeof(FireCharBedV2Face)+
					sizeof(FireCharBedV2InletFace)+4u*f32+1u+f32+128u+2u*str);
				// The driver's transport request and the inner step request (tuples [2D], T,
				// S_div, momentum and refund per face, each twice) and the result copies (tuple,
				// T, p/p0, momentum and velocity per face).
				w.transportWrapperBytes=2u*(cells*(2u*d*f32+2u*f32)+faces*2u*f32)+cells*(d*f32+2u*f32)+faces*2u*f32;
				const std::uint64_t before=w.stateBytes+w.controlBytes+w.authorityPublicationBytes+w.bedBytes;
				w.totalBytes=before+std::max(w.authorityInternalBytes+w.radiationBytes,
					w.transportWrapperBytes+w.transportStepBytes);
			}
		}

		bool FireRunV2SubstepWorkingSetBytes(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,const bool bed,FireRunV2WorkingSet& w)
		{
			w=FireRunV2WorkingSet();
			if(!FireCPUBackendWorkingSetBytesV2(shape,manifold,w.transportStepBytes))return false;
			FillFireRunV2SubstepHostWorkingSet(shape,manifold,bed,w);
			return true;
		}

		bool FireRunV2SubstepWorkingSetBytesMetal(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,const bool bed,const bool hasExternalRate,
			FireRunV2WorkingSet& w)
		{
			w=FireRunV2WorkingSet();
			if(!FireProductionProjectedHeunV2MetalWorkingSetBytes(shape,manifold,w.transportStepBytes,
				bed,hasExternalRate))return false;
			FillFireRunV2SubstepHostWorkingSet(shape,manifold,bed,w);
			return true;
		}

		bool FireRunV2AdmitsSubstep(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,const bool bed,std::string& reason)
		{
			FireRunV2WorkingSet w;
			if(!FireRunV2SubstepWorkingSetBytes(shape,manifold,bed,w)){
				reason="the V2 substep working set cannot be computed for this grid and manifold";return false;}
			const std::uint64_t ceiling=FireCPUBackendHostCeilingBytes();
			if(ceiling==0u){reason="the CPU fire backend needs the host memory size, unknown here";return false;}
			if(w.totalBytes>ceiling||ceiling-w.totalBytes<(UINT64_C(2)<<30u)){
				char text[256];
				std::snprintf(text,sizeof(text),"the V2 fire substep needs %.3g GiB plus 2 GiB of scratch, above this "
					"host's %.3g GiB ceiling (half of physical memory, at most 32 GiB)",
					static_cast<double>(w.totalBytes)/1073741824.0,static_cast<double>(ceiling)/1073741824.0);
				reason=text;return false;}
			reason.clear();return true;
		}

		bool FireRunV2AdmitsSubstepMetal(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,const bool bed,const bool hasExternalRate,
			const bool requireDevice,std::string& reason)
		{
			FireRunV2WorkingSet w;
			if(!FireRunV2SubstepWorkingSetBytesMetal(shape,manifold,bed,hasExternalRate,w)){
				reason="the V2 Metal substep working set cannot be computed for this grid and manifold";return false;}
			const std::uint64_t ceiling=FireCPUBackendHostCeilingBytes();
			if(ceiling==0u){reason="the V2 Metal fire backend needs the host memory size, unknown here";return false;}
			if(w.totalBytes>ceiling||ceiling-w.totalBytes<(UINT64_C(2)<<30u)){
				char text[256];
				std::snprintf(text,sizeof(text),"the V2 Metal fire substep needs %.3g GiB plus 2 GiB of scratch, above "
					"this host's %.3g GiB ceiling (half of physical memory, at most 32 GiB)",
					static_cast<double>(w.totalBytes)/1073741824.0,static_cast<double>(ceiling)/1073741824.0);
				reason=text;return false;}
			FireProductionComputeCapability capability;
			QueryFireProductionComputeCapability(capability);
			if(requireDevice||capability.available){
				std::uint64_t certifiedBytes=0u,deviceLimitBytes=0u;
				if(!FireProductionProjectedHeunV2MetalAdmitsWorkingSet(shape,manifold,bed,hasExternalRate,
					certifiedBytes,deviceLimitBytes,&reason)){
					if(reason.empty())reason="the V2 Metal substep exceeds the Metal device working-set limit";
					return false;
				}
			}
			reason.clear();return true;
		}

		double FireRunV2SaturationTimeScaleS(const double dx,const double pressurePa,const double ambientGasDensity)
		{
			return std::max(1.0e-3,2.0*dx/std::sqrt(1.4*pressurePa/ambientGasDensity));
		}

		bool FireRunV2Substep(const FireRunV2Domain& domain,const FireRunV2CheckpointState& state,
			const PeriodicMACField& momentum,const PeriodicMACField& velocity,
			const FireRunV2SubstepControls& controls,FireRunV2SubstepResult& result,std::string* error)
		{
			result=FireRunV2SubstepResult();
			auto retry=[&](const std::string& why){result.retryable=true;return Fail(error,why);};
			if(!domain.fuel||!domain.manifold||!domain.manifold->IsV2())
				return Fail(error,"the V2 substep needs its V2 record and descriptor");
			const FireSimulationMethaneRecord& fuel=*domain.fuel;
			const PeriodicMACShape& shape=domain.shape;
			const std::size_t cells=shape.CellCount(),floorFaces=shape.nx*shape.ny;
			const double dt=controls.timeStepS;
			if(!(dt>0.0)||!std::isfinite(dt)||static_cast<double>(static_cast<float>(dt))!=dt)
				return Fail(error,"the V2 substep is not a positive binary32 time step");
			if(state.CellCount()!=cells||state.temperatureK.size()!=cells||controls.mixingTimeS.size()!=cells||
				controls.macroStepGasDensityKGPerM3.size()!=cells||domain.pilotCommandMask.size()!=cells)
				return Fail(error,"the V2 substep inputs do not match the grid");
			for(unsigned int axis=0u;axis<3u;++axis)
				if(momentum.component[axis].size()!=OpenMACFaceCount3D(shape,axis)||
					velocity.component[axis].size()!=OpenMACFaceCount3D(shape,axis))
					return Fail(error,"the V2 substep MAC fields do not match the grid");
			// (A_{f->c} u_f^m)_c: the cell-centred velocity of the accepted MAC field.
			FireSim::FireSourceAuthorityV2Inputs inputs;
			for(unsigned int axis=0u;axis<3u;++axis){
				inputs.cellVelocityMPerS[axis].assign(cells,0.0f);
				for(std::size_t cell=0u;cell<cells;++cell){
					const float u=static_cast<float>(0.5*(velocity.component[axis][OpenLowerFaceForCell3D(shape,cell,axis)]+
						velocity.component[axis][OpenUpperFaceForCell3D(shape,cell,axis)]));
					inputs.cellVelocityMPerS[axis][cell]=u==0.0f?0.0f:u;
				}
			}
			const FireSim::FireWetInterphaseInput* ports=controls.ports&&controls.ports->HasAnySource()?controls.ports:nullptr;
			// The 6-flux configuration (§4.2.2); the authority fills the cell fields.
			FireSim::FireSixFluxRadiationV2Input radiation;
			radiation.ambientTemperatureK=domain.ambientTemperatureK;
			radiation.boundary=domain.radiationBoundary;
			radiation.wallEmissivity=domain.wallEmissivity;
			radiation.wallTemperatureK=domain.wallTemperatureK;
			radiation.staggeredPolicy=domain.staggeredPolicy;
			if(!state.radSyncCarryJPerM3.empty())radiation.radSyncCarryInJPerM3=&state.radSyncCarryJPerM3;
			if(ports&&ports->sprayKappaAbsPerM.size()==cells)radiation.sprayAbsorptionPerM=&ports->sprayKappaAbsPerM;
			if(ports&&ports->sprayRadEmitWPerM3.size()==cells)radiation.sprayRadEmitWPerM3=&ports->sprayRadEmitWPerM3;
			if(ports&&ports->sprayRadNetRateWPerM3.size()==cells)radiation.sprayRadNetRateWPerM3=&ports->sprayRadNetRateWPerM3;
			// The -z bed co-iterated with the 6-flux at one T_bed (§4.2.2/§4.4.2).
			FireSim::FireCharBedV2StepInput bedInput;
			std::vector<double> floorGasTemperature,floorGasDensity;
			const bool bed=state.bedState.Active();
			if(bed){
				if(state.bedState.cells.size()!=floorFaces)return Fail(error,"the V2 bed does not cover the floor");
				floorGasTemperature.assign(floorFaces,0.0);floorGasDensity.assign(floorFaces,0.0);
				for(std::size_t face=0u;face<floorFaces;++face){
					floorGasTemperature[face]=state.temperatureK[face];
					for(std::size_t component=FireManifoldV2::GasBegin;component<FireManifoldV2::GasEnd;++component)
						floorGasDensity[face]+=state.conservativeV2[component*cells+face];
				}
				bedInput.state=&state.bedState;bedInput.deposition=controls.deposition;
				bedInput.gasTemperatureK=&floorGasTemperature;bedInput.gasDensityKGPerM3=&floorGasDensity;
				bedInput.timeStepS=dt;
				bedInput.acceptedTemperatureMinK=domain.acceptedTemperatureMinK;
				bedInput.acceptedTemperatureMaxK=domain.acceptedTemperatureMaxK;
				bedInput.pressurePa=fuel.ThermodynamicPressurePa();bedInput.record=&fuel;
				radiation.bed=&bedInput;
				radiation.boundary[4]=FireSim::FireSixFluxBoundaryV2::Wall;
			}
			// Lane A: the sequential cone (chem, interphase, saturation, radiation).
			RISE::FireProductionFrozenMethaneSourceRequest sourceRequest;
			sourceRequest.shape.nx=shape.nx;sourceRequest.shape.ny=shape.ny;sourceRequest.shape.nz=shape.nz;
			sourceRequest.shape.cellWidthM=static_cast<float>(shape.cellWidthM);
			sourceRequest.shape.sideWallMinZ=domain.sideWallMinZ;
			sourceRequest.timeStepS=static_cast<float>(dt);
			sourceRequest.beginningTimeS=controls.beginningTimeS;
			sourceRequest.caseRecordEnvelope=domain.caseEnvelope;
			sourceRequest.pilotCommandMask=domain.pilotCommandMask;
			sourceRequest.sourceBoundaryContactMask=domain.sourceBoundaryContactMask;
			sourceRequest.mixingTimeS=controls.mixingTimeS;
			sourceRequest.pilotEstablished=controls.pilotEstablished;
			sourceRequest.workerCount=domain.workerCount;sourceRequest.runConfig=domain.runConfig;
			sourceRequest.symmetricExpansionBound=true;
			sourceRequest.suppressInertPlumeHeat=domain.suppressInertPlumeHeat;
			sourceRequest.attemptIdentity=controls.attemptIdentity==0u?1u:controls.attemptIdentity;
			inputs.manifold=domain.manifold;inputs.alphaSub=0.5;
			inputs.beginningConservativeValues.resize(state.conservativeV2.size());
			for(std::size_t i=0u;i<state.conservativeV2.size();++i){
				const float v=static_cast<float>(state.conservativeV2[i]);
				inputs.beginningConservativeValues[i]=v==0.0f?0.0f:v;
			}
			// Delta_interphase: this substep's port increments plus the withheld carry (§2.2.3).
			if(ports&&!BuildFireRunV2InterphaseDelta(*ports,cells,dt,inputs.interphaseDelta,error))return false;
			if(!AddFireRunV2InterphaseCarry(state.interphaseCarry,cells,inputs.interphaseDelta,error))return false;
			result.requestedInterphase=inputs.interphaseDelta;
			// The interphase momentum increment (§2.2.3): the ports' exchange over dt plus the
			// momentum the withheld mass kept in the gas (its carry, repaid with the mass).
			for(unsigned int axis=0u;axis<3u;++axis){
				const std::vector<double>& carry=state.interphaseMomentumCarryKGPerM2S[axis];
				if(!carry.empty()&&(carry.size()!=cells||inputs.interphaseDelta.empty()))
					return Fail(error,"interphase_failure:the momentum carry has no matching mass carry");
				if(inputs.interphaseDelta.empty())continue;
				std::vector<double>& increment=inputs.interphaseMomentumKGPerM2S[axis];
				increment.assign(cells,0.0);
				for(std::size_t cell=0u;cell<cells;++cell){
					const double value=(ports?ports->momentumRateKGPerM2S2[axis][cell]*dt:0.0)+
						(carry.empty()?0.0:carry[cell]);
					if(!std::isfinite(value))return Fail(error,"interphase_failure:the interphase momentum is not finite");
					increment[cell]=value;
				}
			}
			inputs.staggeredPolicy=domain.staggeredPolicy;
			for(unsigned int axis=0u;axis<3u;++axis)
				inputs.periodicAxes[axis]=domain.projectionBoundary[2u*axis]==FireProductionProjectionPeriodic;
			inputs.boundary=domain.interphaseBoundary;
			inputs.sideWallMinZ=domain.sideWallMinZ;
			inputs.macroStepGasDensityKGPerM3=controls.macroStepGasDensityKGPerM3;
			inputs.saturationTimeScaleS=domain.saturationTimeScaleS;
			inputs.radiation=&radiation;
			if(domain.radiationSolver)inputs.radiationSolver=domain.radiationSolver;
			std::string stage;
			const bool built=FireSim::BuildCanonicalSourceAuthorityV2(sourceRequest,inputs,result.authority,&stage);
			if(!built&&result.authority.outcome==FireSim::FireSourceAuthorityV2Outcome::RetryableSubstepRejection)
				return retry(stage.empty()?std::string("retryable source rejection"):stage);
			if(!built||result.authority.outcome!=FireSim::FireSourceAuthorityV2Outcome::Accepted)
				return Fail(error,"v2_source_authority_refused:"+(stage.empty()?std::string("no reason given"):stage));
			const FireSim::FireSourceAuthorityV2Result& authority=result.authority;
			// The bed: columns at T_bed^{m+1}, the §4.4.2 host clamp against each floor cell's
			// alpha_sub 250 K headroom and the admitted interphase thermal excess, the inlet faces.
			result.inlet=domain.burnerInlet;
			result.injectionDensityKGPerM3=domain.burnerInjectionDensityKGPerM3;
			if(bed){
				const bool hasBurner=domain.burnerInlet.Active();
				if(hasBurner&&(domain.burnerInlet.inletMask.size()!=floorFaces||
					domain.burnerInlet.fuelMassFluxKGPerM2S.size()!=floorFaces||
					domain.burnerInlet.waterMassFluxKGPerM2S.size()!=floorFaces||
					domain.burnerInlet.thermalFluxWPerM2.size()!=floorFaces||
					domain.burnerInjectionDensityKGPerM3.size()!=floorFaces))
					return Fail(error,"v2_bed_failure:burner inlet does not match the floor");
				result.bedColumns=authority.bedColumns;
				if(result.bedColumns.size()!=floorFaces)
					return Fail(error,"v2_bed_failure:the authority's bed columns do not cover the floor");
				std::vector<double> headroom(floorFaces,0.0),excess(floorFaces,0.0),banked,scale;
				for(std::size_t face=0u;face<floorFaces;++face){
					FireSim::FireStateV2 q{};
					for(std::size_t component=0u;component<V2Components;++component)
						q[component]=state.conservativeV2[component*cells+face];
					double floorEnergy=0.0;
					if(!FireSim::SignedSensibleEnergyV2(fuel,q,domain.acceptedTemperatureMinK,floorEnergy,&stage))
						return Fail(error,"v2_bed_failure:"+stage);
					headroom[face]=std::max(0.0,0.5*(q[FireManifoldV2::EnergyComponent]-floorEnergy));
					if(authority.interphaseThermalExcessJPerM3.size()==cells)
						excess[face]=authority.interphaseThermalExcessJPerM3[face];
				}
				bool retryable=false;
				if(!FireSim::ClampFireCharBedV2HostCooling(headroom,excess,dt,shape.cellWidthM,fuel,
					result.bedColumns,banked,scale,&stage,&retryable)){
					if(retryable)return retry("bed cooling clamp: "+stage);
					return Fail(error,"v2_bed_failure:"+stage);
				}
				// Interphase cooling the clamp would throttle is already in the sealed source: halve.
				for(std::size_t face=0u;face<floorFaces;++face)
					if(scale[face]<1.0&&excess[face]<0.0)
						return retry("the bed clamp would throttle sealed interphase cooling");
				std::vector<FireCharBedV2Face> faces;std::vector<FireCharBedV2InletFace> inletFaces;
				if(!FireSim::PackFireCharBedV2Faces(result.bedColumns,faces,&stage)||
					!FireSim::PackFireCharBedV2InletFaces(result.bedColumns,inletFaces,&stage)||
					faces.size()!=floorFaces||inletFaces.size()!=floorFaces)
					return Fail(error,"v2_bed_failure:"+stage);
				result.inlet=FireProductionBottomBedV2();
				result.inlet.inletMask.assign(floorFaces,0u);result.inlet.fuelMassFluxKGPerM2S.assign(floorFaces,0.0f);
				result.inlet.waterMassFluxKGPerM2S.assign(floorFaces,0.0f);
				result.inlet.thermalFluxWPerM2.assign(floorFaces,0.0f);
				result.injectionDensityKGPerM3.assign(floorFaces,0.0f);
				for(std::size_t face=0u;face<floorFaces;++face){
					const bool bActive=hasBurner&&domain.burnerInlet.inletMask[face]!=0u;
					double quenchScale=1.0;
					if(bActive&&domain.quenchBurnerWithBed&&face<state.bedState.cells.size()){
						const double tBed=state.bedState.cells[face].temperatureK;
						quenchScale=std::clamp((tBed-380.0)/(490.0-380.0),0.0,1.0);
					}
					const double bFuel=bActive?static_cast<double>(domain.burnerInlet.fuelMassFluxKGPerM2S[face])*quenchScale:0.0;
					const double bWater=bActive?static_cast<double>(domain.burnerInlet.waterMassFluxKGPerM2S[face])*quenchScale:0.0;
					const double bTherm=hasBurner?static_cast<double>(domain.burnerInlet.thermalFluxWPerM2[face])*quenchScale:0.0;
					const double bRho=bActive?static_cast<double>(domain.burnerInjectionDensityKGPerM3[face]):0.0;
					const double bedFuel=static_cast<double>(faces[face].fuelMassFluxKGPerM2S);
					const double bedWater=static_cast<double>(faces[face].waterMassFluxKGPerM2S);
					const double bedTherm=static_cast<double>(faces[face].wallThermalFluxWPerM2);
					const double bedRho=inletFaces[face].bottomInletMask!=0.0f?
						static_cast<double>(inletFaces[face].injectionDensityKGPerM3):0.0;
					const float totFuel=static_cast<float>(bFuel+bedFuel);
					const float totWater=static_cast<float>(bWater+bedWater);
					const float totTherm=static_cast<float>(bTherm+bedTherm);
					const bool active=totFuel>0.0f||totWater>0.0f;
					result.inlet.inletMask[face]=active?1u:0u;
					result.inlet.fuelMassFluxKGPerM2S[face]=totFuel==0.0f?0.0f:totFuel;
					result.inlet.waterMassFluxKGPerM2S[face]=totWater==0.0f?0.0f:totWater;
					result.inlet.thermalFluxWPerM2[face]=totTherm==0.0f?0.0f:totTherm;
					if(active){
						// Exact volume-flux-conserving merged injection density:
						// u_z = (m_burner + m_bed) / rho_inj = m_burner / rho_burner + m_bed / rho_bed.
						const double bMass=bFuel+bWater,bedMass=bedFuel+bedWater;
						double volFlux=0.0;
						if(bMass>0.0){
							if(!(bRho>0.0)||!std::isfinite(bRho))
								return Fail(error,"v2_bed_failure:burner injection density is not positive");
							volFlux+=bMass/bRho;
						}
						if(bedMass>0.0){
							if(!(bedRho>0.0)||!std::isfinite(bedRho))
								return Fail(error,"v2_bed_failure:bed injection density is not positive");
							volFlux+=bedMass/bedRho;
						}
						const float mergedRho=static_cast<float>((static_cast<double>(totFuel)+
							static_cast<double>(totWater))/volFlux);
						if(!(mergedRho>0.0f)||!std::isfinite(mergedRho))
							return Fail(error,"v2_bed_failure:merged injection density is not positive");
						result.injectionDensityKGPerM3[face]=mergedRho;
					}
				}
			}
			// rho_inj exactly when a face injects mass (Lane C's step contract).
			if(!std::any_of(result.inlet.inletMask.begin(),result.inlet.inletMask.end(),
				[](const unsigned char m){return m!=0u;}))result.injectionDensityKGPerM3.clear();
			// Lane C: the projected-Heun transport.
			FireRunV2TransportStepRequest step;
			step.manifold=domain.manifold;step.fuel=&fuel;
			step.shape.nx=shape.nx;step.shape.ny=shape.ny;step.shape.nz=shape.nz;
			step.shape.cellWidthM=static_cast<float>(shape.cellWidthM);step.shape.sideWallMinZ=domain.sideWallMinZ;
			step.boundary=domain.projectionBoundary;
			step.timeStepS=static_cast<float>(dt);
			step.acceptedTemperatureMinK=domain.acceptedTemperatureMinK;
			step.acceptedTemperatureMaxK=domain.acceptedTemperatureMaxK;
			step.beginningConservativeValues=inputs.beginningConservativeValues;
			step.beginningTemperatureK=authority.beginningTemperatureK;
			step.sourceDelta=authority.sourceDelta;step.divergenceTargetPerS=authority.divergenceTargetPerS;
			for(unsigned int axis=0u;axis<3u;++axis){
				step.beginningMomentumKGPerM2S[axis].resize(momentum.component[axis].size());
				for(std::size_t face=0u;face<momentum.component[axis].size();++face){
					const float m=static_cast<float>(momentum.component[axis][face]);
					step.beginningMomentumKGPerM2S[axis][face]=m==0.0f?0.0f:m;
				}
			}
			// The interphase momentum: all three MAC axes or none, each exactly the axis's faces.
			{
				const auto& rate=authority.externalMomentumRateKGPerM2S2;
				const bool none=rate[0].empty()&&rate[1].empty()&&rate[2].empty();
				if(!none)for(unsigned int axis=0u;axis<3u;++axis){
					if(rate[axis].size()!=momentum.component[axis].size())
						return Fail(error,"v2_source_authority_refused:the external momentum rate does not match the MAC faces");
					step.externalMomentumRateKGPerM2S2[axis]=rate[axis];
				}
			}
			step.ambientState=domain.ambientRepresented;
			step.ambientTemperatureK=static_cast<float>(domain.ambientTemperatureK);
			step.forceAmbientDensityKGPerM3=static_cast<float>(domain.ambientTotalDensityKGPerM3);
			step.bottomBed=result.inlet;
			step.bottomInjectionDensityKGPerM3=result.injectionDensityKGPerM3;
			step.projectionTolerancePerS=static_cast<float>(domain.projectionTolerancePerS);
			step.workerCount=domain.workerCount;
			step.useMetalBackend=domain.useMetalBackend;
			step.fastMode=domain.fastMode;
			step.fastAdaptiveVCycles=domain.fastAdaptiveVCycles;
			step.captureAcceptedScalarFluxes=domain.captureAcceptedScalarFluxes;
			const bool stepped=FireRunV2TransportStep(step,result.transport,&stage);
			if(!stepped)return Fail(error,"v2_transport_refused:"+(stage.empty()?std::string("no reason given"):stage));
			if(result.transport.retryable&&!result.transport.accepted)return retry(stage);
			if(!(result.transport.accepted&&!result.transport.retryable))
				return Fail(error,"v2_transport_refused:the transport step is neither accepted nor retryable");
			// The accepted tuple, its EOS validation and inversion (§2.1 bracket), MAC fields,
			// the bed, the carries.
			const FireRunV2TransportStepResult& transport=result.transport;
			if(transport.conservativeValues.size()!=state.conservativeV2.size())
				return Fail(error,"v2_transport_refused:accepted tuple has the wrong size");
			FireRunV2CheckpointState& next=result.next;
			next.producerPrecision=FireStateProducerPrecision::Binary32;
			next.conservativeV2.assign(transport.conservativeValues.begin(),transport.conservativeValues.end());
			next.temperatureK.assign(cells,0.0);
			for(std::size_t cell=0u;cell<cells;++cell){
				std::array<double,V2Components> tuple{};
				for(std::size_t component=0u;component<V2Components;++component)
					tuple[component]=next.conservativeV2[component*cells+cell];
				double pressureRatio=0.0;
				if(!FireSim::ValidateAcceptedConservativeStateV2(fuel,*domain.manifold,tuple.data(),tuple.size(),
					FireStateProducerPrecision::Binary32,&stage)||
					!FireSim::InvertAcceptedConservativeStateV2(fuel,tuple.data(),tuple.size(),
						domain.acceptedTemperatureMinK,domain.acceptedTemperatureMaxK,
						FireStateProducerPrecision::Binary32,next.temperatureK[cell],pressureRatio,&stage))
					return Fail(error,"v2_accepted_state_refused:cell "+std::to_string(cell)+": "+stage);
			}
			if(!NextFireRunV2InterphaseCarry(result.requestedInterphase,authority.interphaseAppliedDelta,cells,
				next.interphaseCarry,&stage))return Fail(error,"interphase_failure:"+stage);
			// The staggered radiation sync carry of the accepted sweep (Lane B; zeros when implicit).
			next.radSyncCarryJPerM3=authority.radSyncCarryJPerM3;
			if(!next.radSyncCarryJPerM3.empty()&&next.radSyncCarryJPerM3.size()!=cells)
				return Fail(error,"v2_radiation_failure:the radiation sync carry does not match the cells");
			if(std::all_of(next.radSyncCarryJPerM3.begin(),next.radSyncCarryJPerM3.end(),
				[](const double v){return v==0.0;}))next.radSyncCarryJPerM3.clear();
			// G_c^real of the accepted sweep (the medium_state port's radiation_G); without a
			// sweep the last accepted field stands.
			if(authority.incidentRadiationWPerM2.size()==cells)next.incidentRadiationWPerM2=authority.incidentRadiationWPerM2;
			else if(!authority.incidentRadiationWPerM2.empty())
				return Fail(error,"v2_radiation_failure:the incident radiation does not match the cells");
			else next.incidentRadiationWPerM2=state.incidentRadiationWPerM2;
			for(unsigned int axis=0u;axis<3u;++axis){
				if(transport.momentumKGPerM2S[axis].size()!=momentum.component[axis].size()||
					transport.velocityMPerS[axis].size()!=velocity.component[axis].size())
					return Fail(error,"v2_transport_refused:accepted MAC field has the wrong size");
				result.momentum.component[axis].assign(transport.momentumKGPerM2S[axis].begin(),
					transport.momentumKGPerM2S[axis].end());
				result.velocity.component[axis].assign(transport.velocityMPerS[axis].begin(),
					transport.velocityMPerS[axis].end());
			}
			// The momentum carry travels with the mass carry: kept only while a mass carry is.
			if(!next.interphaseCarry.empty())for(unsigned int axis=0u;axis<3u;++axis){
				const std::vector<double>& carry=authority.interphaseMomentumCarryKGPerM2S[axis];
				if(carry.size()!=cells)return Fail(error,"interphase_failure:the momentum carry does not match the cells");
				next.interphaseMomentumCarryKGPerM2S[axis]=carry;
			}
			next.bedState=state.bedState;
			for(std::size_t face=0u;face<result.bedColumns.size();++face)next.bedState.cells[face]=result.bedColumns[face].next;
			return true;
		}

		// ------------------------------------------------------------------ the V2 driver

		namespace
		{
			// The V2 cell mixing time: the design's section 3.3 form of ComputeMixingTimeS
			// (diffusive dx^2/D_eff, SGS turnover, buoyant sqrt(2 dx/g'), the record's chemical
			// time floor) on Lane C's V2 transport (D_eff and the Vreman nu_t).
			bool V2MixingTimeS(const FireSimulationTransportRecord& transport,const double dx,
				const double diffusivity,const double eddyViscosity,const double gasDensity,
				const double ambientGasDensity,double& result)
			{
				if(!(dx>0.0)||!(diffusivity>0.0)||!(gasDensity>0.0)||!(ambientGasDensity>0.0)||
					!(eddyViscosity>=0.0))return false;
				double fastest=dx*dx/diffusivity;
				// The SGS turnover dx/sqrt(2 k_sgs), k_sgs = (nu_t/(C_nu dx))^2 (Lane C's Vreman nu_t).
				if(eddyViscosity>0.0){
					const double kSgs=std::pow(eddyViscosity/(transport.VremanCnu()*dx),2.0);
					fastest=std::min(fastest,dx/std::sqrt(2.0*kSgs));
				}
				const double reducedGravity=std::max(0.0,9.80665*(ambientGasDensity-gasDensity)/gasDensity);
				if(reducedGravity>0.0)fastest=std::min(fastest,std::sqrt(2.0*dx/reducedGravity));
				result=std::max(transport.ChemicalTimeS(),fastest);
				return std::isfinite(result)&&result>0.0;
			}

			// tau_sat = max(tau_sat,min, 2 dt_acoustic) (§4.1.3): tau_sat,min 1 ms (owner-pending
			// constant) and the ambient sound crossing time of one cell (gamma 1.4).


			struct V2Cell
			{
				double gasDensity=0.0,totalDensity=0.0;
			};

			V2Cell CellDensities(const std::vector<double>& tuple,const std::size_t cells,const std::size_t cell)
			{
				V2Cell result;
				for(std::size_t component=FireManifoldV2::GasBegin;component<FireManifoldV2::GasEnd;++component)
					result.gasDensity+=tuple[component*cells+cell];
				for(std::size_t component=V2SpeciesBegin;component<V2SpeciesBegin+V2Species;++component)
					result.totalDensity+=tuple[component*cells+cell];
				return result;
			}
		}

		SolverFrameValues RunFireMethaneDriverV2(const unsigned int workerCount,
			const unsigned int minimumStepCount,const double targetTimeS,
			const double caseDurationS,const double caseFramesPerS,
			const double resolutionTier,const double poolDiameterM,
			const double heatReleaseRateKW,
			const FireRunPersistenceOptions& persistence)
		{
			SolverFrameValues values;
			const FireRunConfig& runConfig=persistence.config;
			std::string error;
			const bool steps=minimumStepCount>0u||targetTimeS>0.0;
			// Scope: the plain production owner and the solver adapter's options only.
			if(persistence.resume||persistence.isolatedEquivalenceProbe||persistence.r244LateralDouble||
				persistence.r245AcceptedBudget||persistence.r246TopDouble||persistence.r246FullWindow||
				persistence.compatibleMomentumDiagnostic||persistence.singleStageFCTDiagnostic||
				persistence.sealedLegacyMomentumReplay||persistence.sealedProjectedHeunReplay||
				persistence.sealedProjectedHeunContinuation||persistence.projectedHeunCostDiagnostic||
				persistence.projectedHeunEOSDiagnostic||persistence.projectedHeunCertificateDiagnostic||
				persistence.acceptedFuelBudgetDiagnostic||persistence.tier10RetainedContinuation||
				persistence.r217RefusalDiagnostic||persistence.r222RefusalDiagnostic||
				persistence.r225RefusalDiagnostic||persistence.r241RefusalDiagnostic||
				persistence.r220ResumeProbe||persistence.r221Retained||
				!persistence.oracleCompositionDirectory.empty()||persistence.maximumOracleCompositionStepS!=0.0||
				!persistence.equivalenceSnapshotDirectory.empty()||!persistence.resumeEquivalenceCertificatePath.empty()||
				persistence.stopAfterAdditionalAcceptedSteps!=0u||
				(persistence.testHooks&&!persistence.testHooks->OnlyV2Hooks())||
				runConfig.Get(FireRunSetting::RefusalClauses)){
				values.structuredError="manifold_v2_scope_conflict";return values;}
			if(persistence.coupling&&persistence.coupling->wetCompanionEnabled&&!persistence.coupling->charBedConfig.enabled){
				values.structuredError="manifold_v2_wet_companion_conflict:the V2 manifold carries water in its "
					"state; the Phase 2 wet companion is V1 only";return values;}
			if(!std::isfinite(persistence.ambientRelativeHumidity)||persistence.ambientRelativeHumidity<0.0||
				persistence.ambientRelativeHumidity>1.0){
				values.structuredError="ambient_rh_invalid";return values;}
			FireRunManifoldPath path=FireRunManifoldPath::V1;
			if(steps&&!SelectFireRunManifoldPath(true,persistence.cpuBackend,path,&error)){
				values.structuredError="manifold_v2_path_refused:"+error;return values;}
			if(persistence.generalResume!=!persistence.generalResumeCheckpointPath.empty()||
				persistence.generalResume!=static_cast<bool>(persistence.restoreValues)||
				!(persistence.windowEndTimeS>=0.0)||!std::isfinite(persistence.windowEndTimeS)||
				(persistence.finalCheckpointAtWindowEnd&&persistence.windowEndTimeS==0.0)){
				values.structuredError="general_resume_scope_conflict";return values;}
			// The case stays fire-case-v1 on the fuel's V1 record (Phase 3a case binding); the
			// manifold selects the V2 record of the same fuel for the state.
			const FireSimulationMethaneRecord* pFuel=FireRunFuelRecord(persistence.fuelId,true);
			const FireSimulationMethaneRecord* pCaseFuel=FireRunFuelRecord(persistence.fuelId,false);
			if(!pFuel||!pCaseFuel){values.structuredError="unknown_fuel_id:"+persistence.fuelId;return values;}
			const FireSimulationMethaneRecord& fuel=*pFuel;
			const FireSimulationTransportRecord& transportRecord=FireSimulationTransportRecord::ForFuel(fuel);
			FireManifoldDescriptor manifold;
			if(!FireManifoldDescriptor::Build(fuel,transportRecord,manifold,&error)||!manifold.IsV2()){
				values.structuredError="manifold_v2_descriptor_failure:"+error;return values;}
			FireCase::AuthoredV1 authored;
			FireCase::RecordV1 caseRecord;
			if(!BuildProductionCase(runConfig,*pCaseFuel,poolDiameterM,heatReleaseRateKW,caseDurationS,resolutionTier,
				caseFramesPerS,false,false,persistence.portedProductionTransport,authored,caseRecord,error,true)){
				values.structuredError="case_derivation_failure:"+error;return values;}
			const FireCase::DerivedV1& derived=caseRecord.derived;
			// The V2 accepted-state bracket [250, 5000] K (§2.1) of the V2 record.
			double acceptedMinK=0.0,acceptedMaxK=0.0;
			FireCase::AcceptedTemperatureBracket(fuel,derived.maximumAcceptedTemperatureK,acceptedMinK,acceptedMaxK);
			PeriodicMACShape shape;shape.nx=derived.nx;shape.ny=derived.ny;shape.nz=derived.nz;
			shape.cellWidthM=derived.cellWidthM;
			const std::size_t cells=shape.CellCount();
			values.caseRecordId=caseRecord.caseRecordId;
			values.dimensions={{shape.nx,shape.ny,shape.nz}};values.cellWidthM=shape.cellWidthM;
			values.statisticsStartS=derived.preRollOrDiscardS;
			values.characteristicDiameterM=derived.characteristicDiameterM;
			values.effectiveRadiativeFraction=derived.effectiveRadiativeFraction;
			values.matchedScheduleFlowThroughTimeS=FireCase::ScheduleFlowThroughTimeS(derived);
			values.flowThroughTimeS=derived.flowThroughTimeS;
			values.checkpointCadenceWallS=persistence.checkpointCadenceWallS;
			FireProductionProjectionShape v2Shape;
			v2Shape.nx=shape.nx;v2Shape.ny=shape.ny;v2Shape.nz=shape.nz;
			v2Shape.cellWidthM=static_cast<float>(shape.cellWidthM);
			if(persistence.cpuBackend){
				std::string reason;
				if(!FireCPUBackendOptionsSupported(runConfig,reason)){
					values.structuredError="cpu_backend_option_unsupported:"+reason;return values;}
				// With the bed's floor arrays, as the planner (which cannot know the bed) admits.
				if(!FireRunV2AdmitsSubstep(v2Shape,manifold,true,reason)){
					values.structuredError="host_memory_preflight_refused:"+reason;return values;}
			}else{
				std::string reason;
				if(!FireRunV2AdmitsSubstepMetal(v2Shape,manifold,true,true,steps,reason)){
					values.structuredError="host_memory_preflight_refused:"+reason;return values;}
			}
			// The runtime ambient (§4.1.1): the case's ambient temperature (the record's reference,
			// or the case's authored ambient_temperature_K, which the schema-3 manifest declares as
			// the temperature background) and ambient_rh along (0, Z_w).  The V1 isothermal bed
			// start would make the run ambient the bed's temperature behind the manifest's back, so
			// V2 refuses it: ambient_temperature_k sets the gas instead.
			const bool charBedEnabled=persistence.coupling&&persistence.coupling->charBedConfig.enabled;
			const bool bedOnly=charBedEnabled&&persistence.coupling->charBedConfig.bedOnly;
			if(charBedEnabled&&persistence.coupling->charBedConfig.isothermalInit){
				values.structuredError="manifold_v2_isothermal_start_refused:char_bed_isothermal_init is V1 only; with "
					"manifold v2 the case ambient (ambient_temperature_k) sets the gas temperature";return values;}
			const double ambientTemperatureK=authored.hasAmbientTemperatureK?derived.pilotAmbientTemperatureK:
				fuel.ReferenceTemperatureK();
			FireRunStateV2 ambient,injected;
			// The binary32 production state and the force contract read the represented tuple.
			std::array<double,V2Components> ambientRepresented{};
			double ambientRepresentedT=0.0;
			if(!BuildFireRunRepresentedAmbientV2(fuel,ambientTemperatureK,persistence.ambientRelativeHumidity,
					acceptedMinK,acceptedMaxK,ambient,ambientRepresented,ambientRepresentedT,&error)||
				!BuildFireRunInjectedV2(fuel,injected,&error)){
				values.structuredError="manifold_v2_ambient_failure:"+error;return values;}
			const double ambientTotalDensity=FireRunV2RepresentedTotalDensityKGPerM3(ambient.state.data());
			FireRunV2RunBinding binding;
			binding.fuelRecordIdV2=fuel.RecordId();
			binding.ambientTemperatureK=ambientTemperatureK;
			binding.ambientRelativeHumidity=persistence.ambientRelativeHumidity;
			if(charBedEnabled){
				const FireSim::FireCharBedConfig& bed=persistence.coupling->charBedConfig;
				binding.bedEnabled=true;binding.bedOnly=bed.bedOnly;binding.bedIsothermalInit=bed.isothermalInit;
				binding.bedInitialTemperatureK=bed.initialTemperatureK;binding.bedInitialCharKGPerM2=bed.initialCharKGPerM2;
				binding.bedInitialWaterKGPerM2=bed.initialWaterKGPerM2;binding.bedInitialFuelKGPerM2=bed.initialFuelKGPerM2;
				binding.bedEmissivity=bed.emissivity;binding.bedConvectionWPerM2K=bed.convectionWPerM2K;
			}
			OpenBoundaryConfig3D openBoundary;
			// The total-mixture ambient density of the represented tuple (§2.2.3 force contract).
			openBoundary.ambientDensityKGPerM3=ambientTotalDensity;
			openBoundary.injectedGasDensityKGPerM3=injected.gasDensityKGPerM3;
			openBoundary.fuelMassFluxKGPerM2S=0.0;
			if(authored.hasEnclosureSkirtM&&authored.enclosureSkirtM>0.0){
				openBoundary.kind[5]=AdiabaticWallBoundary3D;
				openBoundary.sideWallMinZ=static_cast<std::size_t>(derived.enclosureSideWallMinZ);
			}
			std::vector<double> sourcePattern;
			std::vector<std::uint8_t> canonicalPilotMask;
			if(!FireCase::BuildSourcePattern(authored,derived,sourcePattern,error)||
				!FireCase::BuildPilotMask(authored,derived,canonicalPilotMask,error)){
				values.structuredError="case_derivation_failure:"+error;return values;}
			openBoundary.bottomFuelMask.assign(shape.nx*shape.ny,false);
			openBoundary.bottomFuelMassFluxKGPerM2S.assign(shape.nx*shape.ny,0.0);
			// When char_bed_bed_only is TRUE, the V2 char bed is the sole floor source and the
			// burner and its pilot are off (the burner parameters only size the domain and key).
			// Otherwise, a V2 char bed runs beside the active burner via merged bottom inlets.
			if(!bedOnly)for(std::size_t face=0u;face<sourcePattern.size();++face)if(sourcePattern[face]!=0.0){
				openBoundary.bottomFuelMask[face]=true;
				openBoundary.bottomFuelMassFluxKGPerM2S[face]=derived.nominalFuelFluxKGPerM2S*sourcePattern[face];
			}
			if(bedOnly){
				std::fill(sourcePattern.begin(),sourcePattern.end(),0.0);
				std::fill(canonicalPilotMask.begin(),canonicalPilotMask.end(),static_cast<std::uint8_t>(0u));
			}
			const double scheduleFlowThroughTimeS=FireCase::ScheduleFlowThroughTimeS(derived);
			// No pilot in bed-only mode: no pilot step cap and no pilot-end event.
			const double pilotEndS=bedOnly?0.0:derived.pilotDurationMultiplier*scheduleFlowThroughTimeS;
			const double projectionReferenceVelocityMPerS=std::sqrt(9.80665*derived.characteristicDiameterM);
			const double projectionReferenceLengthM=std::max({derived.extentXM,derived.extentYM,derived.extentZM});
			const double projectionTolerancePerS=1.0e-3*projectionReferenceVelocityMPerS/projectionReferenceLengthM;
			openBoundary.velocityToleranceMPerS=1.0e-3*projectionReferenceVelocityMPerS;
			openBoundary.pressureTolerancePa=ambient.gasDensityKGPerM3*projectionReferenceVelocityMPerS*
				openBoundary.velocityToleranceMPerS;
			values.projectionReferenceLengthM=projectionReferenceLengthM;
			values.projectionTolerancePerS=projectionTolerancePerS;
			values.velocityToleranceMPerS=openBoundary.velocityToleranceMPerS;
			values.pressureTolerancePa=openBoundary.pressureTolerancePa;
			FireProductionProjectionShape projectionShape;
			projectionShape.nx=shape.nx;projectionShape.ny=shape.ny;projectionShape.nz=shape.nz;
			projectionShape.cellWidthM=static_cast<float>(shape.cellWidthM);
			projectionShape.sideWallMinZ=openBoundary.sideWallMinZ;
			std::array<FireProductionProjectionBoundary,6> projectionBoundary{};
			for(unsigned int side=0u;side<6u;++side)
				projectionBoundary[side]=openBoundary.kind[side]==AdiabaticWallBoundary3D?
					FireProductionProjectionWall:FireProductionProjectionPressureOpen;
			// The burner as a V2 PrescribedInlet (§4.4.2): j_f on the source pattern at the
			// injected temperature, rho_inj the injected stream's gas density.
			FireProductionBottomBedV2 burnerInlet;
			std::vector<float> burnerInjectionDensity;
			const bool burnerActive=std::any_of(sourcePattern.begin(),sourcePattern.end(),
				[](const double v){return v!=0.0;});
			if(burnerActive){
				double fuelEnthalpy=0.0;
				if(!fuel.SensibleEnthalpyBySpeciesOrderJPerKG(0u,fuel.InjectedTemperatureK(),fuelEnthalpy,&error)){
					values.structuredError="manifold_v2_ambient_failure:"+error;return values;}
				const std::size_t faces=shape.nx*shape.ny;
				burnerInlet.inletMask.assign(faces,0u);burnerInlet.fuelMassFluxKGPerM2S.assign(faces,0.0f);
				burnerInlet.waterMassFluxKGPerM2S.assign(faces,0.0f);burnerInlet.thermalFluxWPerM2.assign(faces,0.0f);
				burnerInjectionDensity.assign(faces,0.0f);
				for(std::size_t face=0u;face<faces&&face<sourcePattern.size();++face){
					const float flux=static_cast<float>(derived.nominalFuelFluxKGPerM2S*sourcePattern[face]);
					if(!(flux>0.0f))continue;
					burnerInlet.inletMask[face]=1u;burnerInlet.fuelMassFluxKGPerM2S[face]=flux;
					const float heat=static_cast<float>(static_cast<double>(flux)*fuelEnthalpy);
					burnerInlet.thermalFluxWPerM2[face]=heat==0.0f?0.0f:heat;
					burnerInjectionDensity[face]=static_cast<float>(injected.gasDensityKGPerM3);
				}
			}
			// The invariant domain of every substep.
			FireRunV2Domain domain;
			domain.fuel=&fuel;domain.manifold=&manifold;domain.shape=shape;
			domain.sideWallMinZ=openBoundary.sideWallMinZ;domain.projectionBoundary=projectionBoundary;
			for(unsigned int side=0u;side<6u;++side){
				const bool wall=openBoundary.kind[side]==AdiabaticWallBoundary3D;
				domain.interphaseBoundary[side]=wall?FireSim::FireCondensableBoundaryAdiabaticWall:
					FireSim::FireCondensableBoundaryPressureOpen;
				domain.radiationBoundary[side]=wall?FireSim::FireSixFluxBoundaryV2::Wall:FireSim::FireSixFluxBoundaryV2::Open;
				domain.wallEmissivity[side]=wall&&side==4u?derived.floorEmissivity:0.0;
				domain.wallTemperatureK[side]=ambientTemperatureK;
			}
			domain.acceptedTemperatureMinK=acceptedMinK;domain.acceptedTemperatureMaxK=acceptedMaxK;
			domain.ambientTemperatureK=ambientTemperatureK;domain.ambientRepresented=ambientRepresented;
			domain.ambientTotalDensityKGPerM3=ambientTotalDensity;domain.ambientGasDensityKGPerM3=ambient.gasDensityKGPerM3;
			domain.saturationTimeScaleS=FireRunV2SaturationTimeScaleS(shape.cellWidthM,fuel.ThermodynamicPressurePa(),
				ambient.gasDensityKGPerM3);
			domain.caseEnvelope=caseRecord.envelopeBytes;
			domain.pilotCommandMask.assign(cells,0u);domain.sourceBoundaryContactMask.assign(cells,0u);
			for(std::size_t cell=0u;cell<cells;++cell){
				domain.pilotCommandMask[cell]=ProductionPilotCommandCell(cell,shape.nx,shape.ny,
					canonicalPilotMask,sourcePattern)?1u:0u;
				domain.sourceBoundaryContactMask[cell]=ProductionSourceBoundaryContactCell(cell,
					shape.nx,shape.ny,canonicalPilotMask,sourcePattern)?1u:0u;
			}
			domain.suppressInertPlumeHeat=false;
			domain.quenchBurnerWithBed=charBedEnabled&&persistence.coupling->charBedConfig.quenchBurner;
			domain.burnerInlet=burnerInlet;domain.burnerInjectionDensityKGPerM3=burnerInjectionDensity;
			domain.projectionTolerancePerS=projectionTolerancePerS;
			domain.staggeredPolicy=!persistence.coupling||persistence.coupling->staggeredPolicy;
			domain.runConfig=&runConfig;domain.workerCount=workerCount;
			domain.useMetalBackend=(path==FireRunManifoldPath::V2Metal);
			domain.fastMode=domain.useMetalBackend&&FireSim::FireFastMode(runConfig);
			domain.fastAdaptiveVCycles=domain.useMetalBackend&&FireSim::FireFastAdaptiveVCycles(runConfig);
			if(steps&&domain.fastMode)FireSim::ReportFireFastMode(runConfig);
			if(persistence.testHooks&&persistence.testHooks->v2RadiationSolverForTest)
				domain.radiationSolver=persistence.testHooks->v2RadiationSolverForTest;
			values.maximumTemperatureK=ambientRepresentedT;

			// ---------------------------------------------------------- state
			FireRunV2CheckpointState v2;
			v2.producerPrecision=FireStateProducerPrecision::Binary32;
			v2.conservativeV2.assign(V2Components*cells,0.0);
			for(std::size_t component=0u;component<V2Components;++component)
				std::fill(v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>(component*cells),
					v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>((component+1u)*cells),
					ambientRepresented[component]);
			v2.temperatureK.assign(cells,ambientRepresentedT);
			// The ambient's blackbody incident radiation until the first sweep.
			v2.incidentRadiationWPerM2.assign(cells,4.0*5.670374419e-8*ambientTemperatureK*ambientTemperatureK*
				ambientTemperatureK*ambientTemperatureK);
			if(charBedEnabled)v2.bedState.Reset(shape.nx,shape.ny,shape.cellWidthM,persistence.coupling->charBedConfig);
			PeriodicMACField momentum,velocity;
			for(unsigned int axis=0u;axis<3u;++axis){
				momentum.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
				velocity.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
			}
			std::vector<double> centerlineTemperatureIntegral(shape.nz,0.0),centerlineVelocityIntegral(shape.nz,0.0),
				planeHeatReleaseIntegral(shape.nz,0.0);
			double centerlineStatisticsDurationS=0.0,simulationTimeS=0.0,previousStepS=0.0,lastAcceptedStepS=0.0;
			std::uint64_t acceptedSteps=0u;
			// A zero-step call derives the case, the geometry and the initial state only.
			if(!steps&&!persistence.generalResume){values.succeeded=true;return values;}
			RISECBOR64::Bytes currentBuildBytes;std::string currentBuildId;
			if(!Implementation::CurrentRendererBuildIdentity(currentBuildBytes,currentBuildId)){
				values.structuredError="checkpoint_build_identity_failure";return values;}
			if(persistence.generalResume){
				FireRunV2Checkpoint resumed;
				if(!LoadFireRunV2Checkpoint(persistence.generalResumeCheckpointPath,resumed,error)){
					values.structuredError="checkpoint_resume_failure:"+error;return values;}
				if(resumed.run.caseRecordId!=caseRecord.caseRecordId||resumed.run.producerBuildId!=currentBuildId||
					resumed.run.dimensions!=values.dimensions||resumed.run.cellWidthM!=shape.cellWidthM){
					values.structuredError="checkpoint_resume_failure:the V2 checkpoint is not this case or build";
					return values;}
				if(!resumed.binding.SameAs(binding)){
					values.structuredError="checkpoint_resume_failure:the V2 checkpoint's run binding (V2 record, ambient "
						"temperature, ambient_rh or bed configuration) is not this run's";return values;}
				if(resumed.v2.producerPrecision!=FireStateProducerPrecision::Binary32){
					values.structuredError="checkpoint_resume_failure:a V2 production checkpoint must be binary32";
					return values;}
				for(unsigned int axis=0u;axis<3u;++axis)
					if(resumed.run.momentum.component[axis].size()!=OpenMACFaceCount3D(shape,axis)||
						resumed.run.velocity.component[axis].size()!=OpenMACFaceCount3D(shape,axis)){
						values.structuredError="checkpoint_resume_failure:the V2 checkpoint's MAC fields do not fit the grid";
						return values;}
				if(resumed.run.centerlineTemperatureIntegral.size()!=shape.nz||
					resumed.run.centerlineVelocityIntegral.size()!=shape.nz||resumed.run.planeHeatReleaseIntegral.size()!=shape.nz){
					values.structuredError="checkpoint_resume_failure:the V2 checkpoint's centerline statistics do not fit the grid";
					return values;}
				for(std::size_t cell=0u;cell<cells;++cell){
					std::array<double,V2Components> tuple{};
					for(std::size_t component=0u;component<V2Components;++component)
						tuple[component]=resumed.v2.conservativeV2[component*cells+cell];
					double temperatureK=0.0,pressureRatio=0.0;
					if(!FireSim::ValidateAcceptedConservativeStateV2(fuel,manifold,tuple.data(),tuple.size(),
						FireStateProducerPrecision::Binary32,&error)||
						!FireSim::InvertAcceptedConservativeStateV2(fuel,tuple.data(),tuple.size(),acceptedMinK,acceptedMaxK,
							FireStateProducerPrecision::Binary32,temperatureK,pressureRatio,&error)){
						values.structuredError="checkpoint_resume_failure:V2 cell "+std::to_string(cell)+": "+error;
						return values;}
					if(DoubleBits(temperatureK)!=DoubleBits(resumed.v2.temperatureK[cell])){
						values.structuredError="checkpoint_resume_failure:V2 cell "+std::to_string(cell)+
							" temperature is not its tuple's inversion";return values;}
				}
				v2=std::move(resumed.v2);
				momentum=std::move(resumed.run.momentum);velocity=std::move(resumed.run.velocity);
				SolverFrameValues restored=std::move(resumed.run.values);
				centerlineTemperatureIntegral=std::move(resumed.run.centerlineTemperatureIntegral);
				centerlineVelocityIntegral=std::move(resumed.run.centerlineVelocityIntegral);
				planeHeatReleaseIntegral=std::move(resumed.run.planeHeatReleaseIntegral);
				centerlineStatisticsDurationS=resumed.run.centerlineStatisticsDurationS;
				simulationTimeS=resumed.run.simulationTimeS;previousStepS=resumed.run.previousStepS;
				lastAcceptedStepS=resumed.run.lastAcceptedStepS;acceptedSteps=resumed.run.acceptedSteps;
				restored.resumedFromCheckpoint=true;restored.resumedFromStep=acceptedSteps;
				values=std::move(restored);
				if(!persistence.restoreValues(values,error)){
					values.structuredError="checkpoint_resume_failure:"+error;return values;}
			}
			const std::size_t floorFaces=shape.nx*shape.ny;
			const double windowEndTimeS=persistence.windowEndTimeS>0.0?persistence.windowEndTimeS:
				(persistence.windowS>0.0?simulationTimeS+persistence.windowS:std::numeric_limits<double>::infinity());

			// ---------------------------------------------------------- frames and rendezvous
			std::uint64_t frameIndex=values.streamedFrameCount;
			const double frameOriginS=persistence.hasTemporalFrameOrigin?persistence.temporalFrameOriginS:
				values.statisticsStartS;
			const double cadenceS=persistence.temporalSnapshotCadenceS;
			double nextFrameS=frameOriginS+static_cast<double>(frameIndex)*cadenceS;
			const bool framesOn=!persistence.temporalSnapshotDirectory.empty()&&cadenceS>0.0;
			// The published reaction channel (V1's semantics, FireRunDriver's frame capture): the
			// gas-phase heat release rate (W/m3) of the last accepted substep's source authority,
			// zero before the first step.  It lives in values.reaction, updated every accepted
			// step, so the checkpoint carries it and a resume (even one taking no step) publishes it.
			if(values.reaction.size()!=cells){values.reaction.assign(cells,0.0f);values.reactionWPerM3=0.0f;}
			auto capture=[&](){
				values.dimensions={{shape.nx,shape.ny,shape.nz}};values.cellWidthM=shape.cellWidthM;
				values.caseRecordId=caseRecord.caseRecordId;
				values.temperature.assign(cells,0.0f);
				values.carbon.assign(cells,0.0f);values.steam.assign(cells,0.0f);
				values.condensed.clear();values.velocity.assign(cells,{{0.0f,0.0f,0.0f}});
				for(std::size_t cell=0u;cell<cells;++cell){
					values.temperature[cell]=static_cast<float>(v2.temperatureK[cell]);
					values.carbon[cell]=static_cast<float>(std::max(0.0,
						v2.conservativeV2[FireManifoldV2::CarbonComponent*cells+cell]));
					values.steam[cell]=FireRunV2SteamFrameValue(
						v2.conservativeV2[FireManifoldV2::LiquidWaterComponent*cells+cell]);
					if(acceptedSteps==0u)continue;
					for(unsigned int axis=0u;axis<3u;++axis)
						values.velocity[cell][axis]=static_cast<float>(0.5*(
							velocity.component[axis][OpenLowerFaceForCell3D(shape,cell,axis)]+
							velocity.component[axis][OpenUpperFaceForCell3D(shape,cell,axis)]));
				}
				if(v2.bedState.Active()){
					values.bedTemperatureK.resize(floorFaces);values.bedCharMassKGPerM2.resize(floorFaces);
					values.bedWaterMassKGPerM2.resize(floorFaces);values.bedFuelMassKGPerM2.resize(floorFaces);
					auto f32=[](const double v){const float f=static_cast<float>(v);return f==0.0f?0.0f:f;};
					for(std::size_t face=0u;face<floorFaces;++face){
						const auto& bed=v2.bedState.cells[face];
						values.bedTemperatureK[face]=f32(bed.temperatureK);
						values.bedCharMassKGPerM2[face]=f32(bed.charMassKGPerM2);
						values.bedWaterMassKGPerM2[face]=f32(bed.waterMassKGPerM2);
						values.bedFuelMassKGPerM2[face]=f32(bed.fuelMassKGPerM2);
					}
				}
				values.temperatureK=values.temperature.empty()?0.0f:
					*std::max_element(values.temperature.begin(),values.temperature.end());
			};
			auto publishFrame=[&]()->bool{
				capture();
				const std::uint64_t published=frameIndex;
				++frameIndex;++values.streamedFrameCount;
				nextFrameS=frameOriginS+static_cast<double>(frameIndex)*cadenceS;
				if(persistence.temporalFrameObserver&&!persistence.temporalFrameObserver(values,published))
					std::fprintf(stderr,"temporal frame observer failed for frame %llu (ignored)\n",
						static_cast<unsigned long long>(published));
				return true;
			};
			// The medium_state offer (Phase 2 ports) from the V2 tuple: gas-only density.
			auto captureMediumState=[&]()->bool{
				if(!persistence.coupling)return true;
				FireMediumStateSnapshot& ms=persistence.coupling->mediumState;
				ms.dimensions={{shape.nx,shape.ny,shape.nz}};ms.cellWidthM=shape.cellWidthM;
				ms.temperatureK.assign(cells,0.0f);ms.molarMassKGPerKMol.assign(cells,0.0f);
				ms.yFuel.assign(cells,0.0f);ms.yH2O.assign(cells,0.0f);ms.kG.assign(cells,0.0f);
				ms.muG.assign(cells,0.0f);ms.radiationG.assign(cells,0.0f);ms.rhoG.assign(cells,0.0f);
				ms.uG.assign(cells,{{0.0f,0.0f,0.0f}});
				const std::vector<std::string>& order=fuel.SpeciesOrder();
				std::array<double,V2Species> weight{};
				const std::size_t gasSpecies=FireManifoldV2::GasEnd-FireManifoldV2::GasBegin;
				for(std::size_t species=0u;species<gasSpecies;++species){
					const FireThermochemistrySpecies* record=fuel.FindSpecies(order[species].c_str());
					weight[species]=record?record->molecularWeightKGPerKMol:0.0;
					if(!(weight[species]>0.0)){error="medium_state species weight missing";return false;}
				}
				auto f32=[](const double v){const float f=static_cast<float>(v);return f==0.0f?0.0f:f;};
				for(std::size_t cell=0u;cell<cells;++cell){
					const V2Cell densities=CellDensities(v2.conservativeV2,cells,cell);
					if(!(densities.gasDensity>0.0)){error="medium_state cell has no gas";return false;}
					std::array<double,V2Species> fractions{};double moles=0.0;
					for(std::size_t species=0u;species<gasSpecies;++species){
						fractions[species]=std::max(0.0,v2.conservativeV2[(V2SpeciesBegin+species)*cells+cell])/
							densities.gasDensity;
						moles+=fractions[species]/weight[species];
					}
					const double t=v2.temperatureK[cell];
					double mu=0.0,k=0.0;std::string transportError;
					if(!FireMediumStateTransportProperties(transportRecord,fuel,fractions.data(),gasSpecies,
						t,mu,k,transportError)){error="medium_state transport properties failed: "+transportError;return false;}
					ms.temperatureK[cell]=f32(t);ms.molarMassKGPerKMol[cell]=f32(moles>0.0?1.0/moles:0.0);
					ms.yFuel[cell]=f32(std::clamp(fractions[0],0.0,1.0));
					ms.yH2O[cell]=f32(std::clamp(fractions[FireManifoldV2::WaterVapourComponent-V2SpeciesBegin],0.0,1.0));
					ms.kG[cell]=f32(std::max(1.0e-12,k));ms.muG[cell]=f32(std::max(1.0e-12,mu));
					ms.radiationG[cell]=f32(v2.incidentRadiationWPerM2.size()==cells?v2.incidentRadiationWPerM2[cell]:
						4.0*5.670374419e-8*t*t*t*t);
					ms.rhoG[cell]=f32(densities.gasDensity);
					if(acceptedSteps>0u)for(unsigned int axis=0u;axis<3u;++axis)
						ms.uG[cell][axis]=f32(0.5*(velocity.component[axis][OpenLowerFaceForCell3D(shape,cell,axis)]+
							velocity.component[axis][OpenUpperFaceForCell3D(shape,cell,axis)]));
				}
				return true;
			};
			auto assemble=[&](FireRunV2Checkpoint& checkpoint){
				checkpoint.run.fuelId=fuel.FuelId();checkpoint.run.caseRecordId=caseRecord.caseRecordId;
				checkpoint.run.producerBuildId=currentBuildId;
				checkpoint.run.dimensions={{shape.nx,shape.ny,shape.nz}};checkpoint.run.cellWidthM=shape.cellWidthM;
				checkpoint.run.momentum=momentum;checkpoint.run.velocity=velocity;checkpoint.run.values=values;
				checkpoint.run.centerlineTemperatureIntegral=centerlineTemperatureIntegral;
				checkpoint.run.centerlineVelocityIntegral=centerlineVelocityIntegral;
				checkpoint.run.planeHeatReleaseIntegral=planeHeatReleaseIntegral;
				checkpoint.run.centerlineStatisticsDurationS=centerlineStatisticsDurationS;
				checkpoint.run.simulationTimeS=simulationTimeS;checkpoint.run.previousStepS=previousStepS;
				checkpoint.run.lastAcceptedStepS=lastAcceptedStepS;checkpoint.run.acceptedSteps=acceptedSteps;
				checkpoint.binding=binding;
				checkpoint.v2=v2;
			};
			const std::function<bool(RISECBOR64::Bytes&,std::string&)> serializeAcceptedState=
				[&](RISECBOR64::Bytes& bytes,std::string& serializeError)->bool{
				FireRunV2Checkpoint checkpoint;assemble(checkpoint);
				return SerializeFireRunV2Checkpoint(checkpoint,bytes,serializeError);
			};
			if(framesOn&&frameIndex==0u&&simulationTimeS==0.0&&nextFrameS==0.0){
				if(!captureMediumState()){values.structuredError="medium_state_failure:"+error;return values;}
				publishFrame();
				if(persistence.acceptedStepRendezvous){
					FireRunStepRendezvous initial;initial.simulationTimeS=simulationTimeS;
					initial.framePublished=true;initial.values=&values;
					initial.macroBoundaryReached=persistence.coupling&&persistence.coupling->macroControl&&
						persistence.coupling->macroEndTimeS<=simulationTimeS;
					if(!persistence.acceptedStepRendezvous(initial)){
						values.structuredError="run abandoned by its host";return values;}
				}
			}

			// The staggered carries in flight, integrated over the domain, for the group ledger
			// (ISimulationSolver::CouplingCarry): constituent mass, H_s and the radiation sync.
			auto publishCarries=[&](){
				if(!persistence.coupling)return;
				const double volume=shape.cellWidthM*shape.cellWidthM*shape.cellWidthM;
				double mass=0.0,enthalpy=0.0,radiation=0.0;
				if(!v2.interphaseCarry.empty())for(std::size_t cell=0u;cell<cells;++cell){
					for(std::size_t component=V2SpeciesBegin;component<V2SpeciesBegin+V2Species;++component)
						mass+=v2.interphaseCarry[component*cells+cell];
					enthalpy+=v2.interphaseCarry[FireManifoldV2::EnergyComponent*cells+cell];
				}
				for(const double carry:v2.radSyncCarryJPerM3)radiation+=carry;
				std::array<double,3> momentumCarry{{0.0,0.0,0.0}};
				for(unsigned int axis=0u;axis<3u;++axis)
					for(const double carry:v2.interphaseMomentumCarryKGPerM2S[axis])momentumCarry[axis]+=carry;
				persistence.coupling->carriesValid=true;
				persistence.coupling->carryMassKG=mass*volume;
				persistence.coupling->carryEnthalpyJ=enthalpy*volume;
				persistence.coupling->carryRadiationJ=radiation*volume;
				persistence.coupling->carryMomentumKGMPerS={{momentumCarry[0]*volume,momentumCarry[1]*volume,
					momentumCarry[2]*volume}};
			};
			publishCarries();

			// ---------------------------------------------------------- the step loop
			bool cooperativeStop=false;
			std::vector<double> macroGasDensity;double macroEndRecordedS=0.0;
			while((acceptedSteps<minimumStepCount||simulationTimeS<targetTimeS)&&simulationTimeS<windowEndTimeS&&
				!cooperativeStop){
				// Timestep control (§2.2.3): advective CFL, the two-sided gravity-wave bound on
				// rho_tot, molecular diffusion, growth; then the active-cell substep bound.
				double maximumSpeed=0.0;
				for(unsigned int axis=0u;axis<3u;++axis)
					for(const double face:velocity.component[axis])maximumSpeed=std::max(maximumSpeed,std::fabs(face));
				double maximumReducedGravity=0.0,maximumDiffusivity=0.0,activeCap=std::numeric_limits<double>::infinity();
				std::vector<double> mixingTimeS(cells,0.0),cellGasDensity(cells,0.0);
				// Lane C's V2 transport (§2.2.3): mu, k, D_eff = mu/(rho_tot Sc) + nu_t/Sc_t and the
				// Vreman nu_t on the accepted velocity, for the diffusion bound and the mixing time.
				FireProductionMolecularTransportV2Result molecular;
				{
					FireProductionMolecularTransportV2Request transportRequest;
					transportRequest.shape=projectionShape;transportRequest.boundary=projectionBoundary;
					transportRequest.conservativeValues.assign(v2.conservativeV2.begin(),v2.conservativeV2.end());
					transportRequest.temperatureK.assign(v2.temperatureK.begin(),v2.temperatureK.end());
					for(unsigned int axis=0u;axis<3u;++axis)
						transportRequest.velocityMPerS[axis].assign(velocity.component[axis].begin(),
							velocity.component[axis].end());
					transportRequest.fuelRecordId=fuel.RecordId();transportRequest.workers=workerCount;
					if(!EvaluateFireProductionMolecularTransportV2CPU(transportRequest,molecular,&error)){
						values.structuredError="solver_failure:V2 transport: "+error;return values;}
				}
				for(std::size_t cell=0u;cell<cells;++cell){
					const V2Cell densities=CellDensities(v2.conservativeV2,cells,cell);
					if(!(densities.gasDensity>0.0)||!(densities.totalDensity>0.0)){
						values.structuredError="solver_failure:V2 cell "+std::to_string(cell)+" has no gas";return values;}
					maximumReducedGravity=std::max(maximumReducedGravity,
						FireRunV2ReducedGravity(ambientTotalDensity,densities.totalDensity));
					std::array<double,V2Species> fractions{},cp{};
					for(std::size_t species=0u;species+2u<V2Species;++species)
						fractions[species]=std::max(0.0,v2.conservativeV2[(V2SpeciesBegin+species)*cells+cell])/
							densities.gasDensity;
					const double t=v2.temperatureK[cell];
					double cpMixture=0.0,volumetricCp=0.0;
					if(!fuel.CpBySpeciesOrderJPerKGK(t,cp.data(),cp.size(),&error)){
						values.structuredError="solver_failure:V2 heat capacity in cell "+std::to_string(cell)+": "+error;
						return values;}
					for(std::size_t species=0u;species<V2Species;++species){
						cpMixture+=fractions[species]*cp[species];
						volumetricCp+=std::max(0.0,v2.conservativeV2[(V2SpeciesBegin+species)*cells+cell])*cp[species];
					}
					const double eddy=molecular.eddyViscosityM2PerS[cell];
					const double totalD=static_cast<double>(molecular.diffusivityM2PerS[cell]);
					const double diffusivity=std::max({totalD,
						static_cast<double>(molecular.molecularKinematicViscosityM2PerS[cell])+eddy,
						volumetricCp>0.0?static_cast<double>(molecular.conductivityWPerMK[cell])/volumetricCp:0.0});
					maximumDiffusivity=std::max(maximumDiffusivity,diffusivity);
					cellGasDensity[cell]=densities.gasDensity;
					if(!V2MixingTimeS(transportRecord,shape.cellWidthM,totalD,eddy,densities.gasDensity,
						ambient.gasDensityKGPerM3,mixingTimeS[cell])){
						values.structuredError="solver_failure:V2 mixing time in cell "+std::to_string(cell);return values;}
					// Saturation-, interphase- or bed-active cells bound the substep (§2.2.3).
					const std::size_t z=cell/(shape.nx*shape.ny);
					const bool liquid=v2.conservativeV2[FireManifoldV2::LiquidWaterComponent*cells+cell]>0.0;
					const bool interphase=persistence.coupling&&persistence.coupling->interphase.HasAnySource();
					const bool bed=v2.bedState.Active()&&z==0u;
					// A cell with only a pending carry (interphase mass/enthalpy or the radiation
					// sync) is repaid in this substep, so it is active too.
					const bool pendingCarry=FireRunV2CellHasPendingCarry(v2,cell);
					if(liquid||interphase||bed||pendingCarry){
						double outflow=0.0;
						for(unsigned int axis=0u;axis<3u;++axis){
							outflow+=std::max(0.0,-velocity.component[axis][OpenLowerFaceForCell3D(shape,cell,axis)]);
							outflow+=std::max(0.0,velocity.component[axis][OpenUpperFaceForCell3D(shape,cell,axis)]);
						}
						activeCap=std::min(activeCap,FireRunV2ActiveCellSubstepS(shape.cellWidthM,outflow,
							diffusivity,bed?v2.bedState.convectionWPerM2K:0.0,densities.gasDensity,cpMixture));
					}
				}
				double stepS=FireCase::SelectTimeStepS(shape.cellWidthM,maximumSpeed,maximumReducedGravity,
					maximumDiffusivity,previousStepS,FireCase::AdvectiveCFL(runConfig));
				if(!(stepS>0.0)&&maximumSpeed==0.0&&maximumReducedGravity==0.0&&maximumDiffusivity==0.0)
					stepS=FireCase::PilotCommandMaximumStepS(derived);
				if(!(stepS>0.0)){values.structuredError="solver_failure:V2 timestep is unbounded";return values;}
				if(std::isfinite(activeCap)){
					if(!(activeCap>0.0)){values.structuredError="solver_failure:V2 active-cell substep bound is zero";
						return values;}
					stepS=std::min(stepS,activeCap);
				}
				if(simulationTimeS<pilotEndS)stepS=std::min(stepS,FireCase::PilotCommandMaximumStepS(derived));
				const double physicalStepS=stepS;
				// Align binary32 step to an upcoming event without leaving a microscopic ~1e-10 s
				// rounding sliver (matches V1 LimitBinary32ProductionStepToEvent).
				auto limitToEvent=[&](const double event){
					if(!std::isfinite(event)||!(simulationTimeS<event))return;
					const double remaining=event-simulationTimeS;
					if(remaining>stepS&&remaining<2.0*stepS){
						float half=static_cast<float>(0.5*remaining);
						if(static_cast<double>(half)>0.5*remaining)half=std::nextafter(half,0.0f);
						if(half>0.0f)stepS=static_cast<double>(half);
						return;
					}
					if(!(remaining<=stepS))return;
					float rep=static_cast<float>(remaining);
					while(std::isfinite(rep)&&(static_cast<double>(rep)<remaining||
						simulationTimeS+static_cast<double>(rep)<event)){
						rep=std::nextafter(rep,std::numeric_limits<float>::infinity());
					}
					if(std::isfinite(rep)&&rep>0.0f&&static_cast<double>(rep)<=physicalStepS*(1.0+1.0e-5))
						stepS=static_cast<double>(rep);
				};
				limitToEvent(pilotEndS);
				if(framesOn)limitToEvent(nextFrameS);
				if(persistence.coupling&&persistence.coupling->macroControl)
					limitToEvent(persistence.coupling->macroEndTimeS);
				if(std::isfinite(windowEndTimeS))limitToEvent(windowEndTimeS);
				if(targetTimeS>0.0)limitToEvent(targetTimeS);
				const double representedStep=static_cast<double>(static_cast<float>(stepS));
				if(!(representedStep>0.0)||!std::isfinite(representedStep)){
					values.structuredError="solver_failure:V2 represented timestep is not positive";return values;}
				// rho_g^n of the macro step (§4.1.3 carrier floor): refreshed when a coupled macro
				// step begins, and every step without macro control.
				const bool macroControl=persistence.coupling&&persistence.coupling->macroControl;
				if(!macroControl||macroGasDensity.size()!=cells||
					DoubleBits(persistence.coupling->macroEndTimeS)!=DoubleBits(macroEndRecordedS)){
					macroGasDensity=cellGasDensity;
					macroEndRecordedS=macroControl?persistence.coupling->macroEndTimeS:0.0;
				}
				// The retryable halving (§2.2.3): only an explicit retryable rejection (the V2
				// authority, the bed clamp or the transport; never beside a hard failure) halves
				// trialStep, without shrinking the macro step; no premature break, no outer
				// projection retry.
				FireRunV2SubstepControls controls;
				controls.beginningTimeS=simulationTimeS;controls.pilotEstablished=simulationTimeS>=pilotEndS;
				controls.mixingTimeS=mixingTimeS;controls.macroStepGasDensityKGPerM3=macroGasDensity;
				if(persistence.coupling){
					controls.ports=&persistence.coupling->interphase;
					if(persistence.coupling->bedDeposition.HasData(floorFaces))
						controls.deposition=&persistence.coupling->bedDeposition;
				}
				double trialStep=representedStep;
				bool accepted=false;
				FireRunV2SubstepResult substep;
				for(unsigned int halving=0u;halving<=16u&&!accepted;++halving){
					if(!(trialStep>0.0)){values.structuredError="solver_failure:V2 substep halved to zero";return values;}
					controls.timeStepS=trialStep;
					controls.attemptIdentity=(acceptedSteps+1u)*UINT64_C(0x9E3779B97F4A7C15)^
						(static_cast<std::uint64_t>(halving)<<56u);
					error.clear();
					if(FireRunV2Substep(domain,v2,momentum,velocity,controls,substep,&error)){
						accepted=true;break;}
					if(!substep.retryable){
						values.structuredError=error.find(':')!=std::string::npos&&error.rfind("v2_",0)==0?error:
							"v2_step_refused:"+(error.empty()?std::string("no reason given"):error);
						return values;}
					trialStep=static_cast<double>(static_cast<float>(0.5*trialStep));
				}
				if(!accepted){values.structuredError="solver_failure:V2 substep did not converge after 16 halvings";
					return values;}
				if(persistence.testHooks&&persistence.testHooks->v2SubstepObserver)
					persistence.testHooks->v2SubstepObserver(v2,substep);
				const FireSim::FireSourceAuthorityV2Result& authority=substep.authority;
				if(authority.gasHeatReleaseWPerM3.size()!=cells){
					values.structuredError="solver_failure:the V2 authority published no per-cell heat release";return values;}
				for(std::size_t cell=0u;cell<cells;++cell){
					const float rate=static_cast<float>(authority.gasHeatReleaseWPerM3[cell]);
					values.reaction[cell]=rate==0.0f?0.0f:rate;
				}
				values.reactionWPerM3=*std::max_element(values.reaction.begin(),values.reaction.end());
				v2=std::move(substep.next);
				momentum=std::move(substep.momentum);velocity=std::move(substep.velocity);
				publishCarries();
				// The veto follows the group's policy: a staggered group banks the clip in the carries.
				if(persistence.coupling&&!persistence.coupling->staggeredPolicy&&authority.couplingVeto)
					persistence.coupling->couplingVeto=true;
				simulationTimeS+=trialStep;
				// Keep previousStepS == lastAcceptedStepS == acceptedTimeStepHistoryS.back() so
				// AcceptedCheckpointTimelineValid always holds across frame/macro checkpoints.
				// Two-step splitting in limitToEvent already prevents microscopic ~1e-10 s slivers.
				previousStepS=trialStep;
				lastAcceptedStepS=trialStep;++acceptedSteps;
				values.acceptedTimeStepHistoryS.push_back(trialStep);
				values.acceptedTimeStepS=trialStep;values.selectedTimeStepS=representedStep;
				values.simulatedTimeS=simulationTimeS;
				values.maximumTemperatureK=std::max(values.maximumTemperatureK,
					*std::max_element(v2.temperatureK.begin(),v2.temperatureK.end()));
				if(persistence.acceptedStepObserver)persistence.acceptedStepObserver(values,acceptedSteps);
				if(persistence.stopRequested&&persistence.stopRequested->load())cooperativeStop=true;
				const bool moreWork=!cooperativeStop&&(acceptedSteps<minimumStepCount||simulationTimeS<targetTimeS);
				const bool frameDue=framesOn&&(persistence.windowEndTimeS==0.0||nextFrameS<=windowEndTimeS)&&
					simulationTimeS>=nextFrameS;
				if(frameDue)publishFrame();
				const bool macroBoundaryReached=persistence.coupling&&persistence.coupling->macroControl&&
					simulationTimeS>=persistence.coupling->macroEndTimeS;
				if(persistence.coupling&&(frameDue||macroBoundaryReached||!moreWork||simulationTimeS>=windowEndTimeS)&&
					!captureMediumState()){values.structuredError="medium_state_failure:"+error;return values;}
				if(persistence.acceptedStepRendezvous){
					FireRunStepRendezvous rendezvous;
					rendezvous.acceptedSteps=acceptedSteps;rendezvous.simulationTimeS=simulationTimeS;
					rendezvous.framePublished=frameDue;rendezvous.frameIndex=frameDue?frameIndex-1u:0u;
					rendezvous.macroBoundaryReached=macroBoundaryReached;
					rendezvous.lastStep=!moreWork||simulationTimeS>=windowEndTimeS;
					rendezvous.values=&values;rendezvous.checkpoint=&serializeAcceptedState;
					if(!persistence.acceptedStepRendezvous(rendezvous)){
						values.structuredError="run abandoned by its host";return values;}
				}
				const bool finalDue=(!moreWork||(persistence.finalCheckpointAtWindowEnd&&simulationTimeS>=windowEndTimeS))&&
					!persistence.finalCheckpointPath.empty();
				if(finalDue||(moreWork&&!persistence.checkpointPath.empty()&&persistence.checkpointRequested&&
					persistence.checkpointRequested->exchange(false))){
					values.checkpointStepIndices.push_back(acceptedSteps);
					FireRunV2Checkpoint checkpoint;assemble(checkpoint);
					std::string checkpointError;
					if(!SaveFireRunV2Checkpoint(finalDue?persistence.finalCheckpointPath:persistence.checkpointPath,
						checkpoint,checkpointError)){
						values.structuredError="checkpoint_failure:"+checkpointError;return values;}
				}
			}
			capture();
			values.succeeded=true;
			return values;
		}
	}
}
