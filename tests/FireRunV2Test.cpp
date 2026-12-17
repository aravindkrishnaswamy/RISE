//////////////////////////////////////////////////////////////////////
//
//  FireRunV2Test.cpp - Phase 3a Lane E: the V2 run integration
//
//  - Checkpoint codec version 16 (FireRunV2.h): an exact round trip of
//    the V2 section (tuple, temperatures, interphase carries, radiation
//    sync carry, V2 bed) and the run prefix, in memory and on disk; the
//    refusals (truncated, corrupt, re-checksummed payload, wrong version,
//    the V1 loader on V2 data and the V2 loader on a genuine V1 file,
//    inconsistent states).
//  - The runtime humid ambient along (0, Z_w) (Appendix A §4.1.1) against
//    independent references: the IAPWS-95 saturation table and the
//    Magnus (Alduchov-Eskridge) formula for p_sat, the partial-pressure
//    form of the ideal-gas mixture worked by hand, the V1 ambient at
//    rh = 0 bit for bit, the 13 V2 admissibility rows, and hydrostatic
//    equilibrium of the uniform initial field.
//  - Path selection, the two-sided gravity-wave bound, the steam frame,
//    the interphase delta, the active-cell substep bound and the D/S
//    fast-mode conservation closure (V1 layout = the historical one).
//  - The V2 driver end to end against the Phase 3a skeletons: a V2 run
//    refuses cleanly with the V2 source authority's reason; the zero-step
//    probe derives V1's fire-case-v1 case (Phase 3a case binding); the
//    version-16 resume binding (ambient_rh, ambient T, bed) and state checks;
//    the staggered interphase carry against the real V2 authority.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireRunV2.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Simulation/Fire/FireRunCheckpoint.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Fire/FireSixFluxRadiationV2.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "TestTempDir.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::FireRun;
using namespace RISE::TestSupport;

namespace
{
	int failures=0,checks=0;

	void Check(const bool condition,const std::string& message)
	{
		++checks;
		if(!condition){std::printf("FAIL: %s\n",message.c_str());++failures;}
	}

	bool Same(const double a,const double b){return DoubleBits(a)==DoubleBits(b);}

	RISECBOR64::Bytes ReadBytes(const std::filesystem::path& path)
	{
		std::ifstream input(path,std::ios::binary);
		return RISECBOR64::Bytes((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
	}

	void WriteBytes(const std::filesystem::path& path,const RISECBOR64::Bytes& bytes)
	{
		std::ofstream output(path,std::ios::binary|std::ios::trunc);
		output.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
	}

	// FNV-1a 64 of the payload: the header's checksum, recomputed independently.
	std::uint64_t PayloadFNV(const RISECBOR64::Bytes& file)
	{
		std::uint64_t hash=1469598103934665603ull;
		for(std::size_t i=48u;i<file.size();++i){hash^=file[i];hash*=1099511628211ull;}
		return hash;
	}

	void SetHeaderWord(RISECBOR64::Bytes& file,const std::size_t offset,const std::uint64_t value)
	{
		std::memcpy(file.data()+offset,&value,sizeof(value));
	}

	PeriodicMACShape Shape(const std::size_t nx,const std::size_t ny,const std::size_t nz)
	{
		PeriodicMACShape shape;shape.nx=nx;shape.ny=ny;shape.nz=nz;shape.cellWidthM=0.25;return shape;
	}

	// A version-16 checkpoint with every section populated by distinct, binary32 values.
	FireRunV2Checkpoint SampleV2Checkpoint(const bool withBed)
	{
		const PeriodicMACShape shape=Shape(3u,2u,2u);
		const std::size_t cells=shape.CellCount();
		FireRunV2Checkpoint c;
		c.run.caseRecordId=std::string(64,'a');c.run.producerBuildId=std::string(64,'b');
		c.run.dimensions={{shape.nx,shape.ny,shape.nz}};c.run.cellWidthM=shape.cellWidthM;
		for(unsigned int axis=0u;axis<3u;++axis){
			const std::size_t faces=OpenMACFaceCount3D(shape,axis);
			c.run.momentum.component[axis].resize(faces);c.run.velocity.component[axis].resize(faces);
			for(std::size_t f=0u;f<faces;++f){
				c.run.momentum.component[axis][f]=static_cast<double>(static_cast<float>(0.01*(f+1.0)*(axis+1.0)));
				c.run.velocity.component[axis][f]=static_cast<double>(static_cast<float>(-0.02*(f+0.5)));
			}
		}
		c.run.values.acceptedTimeStepHistoryS={0.0078125,0.00390625};
		c.run.simulationTimeS=0.01171875;c.run.previousStepS=0.00390625;c.run.lastAcceptedStepS=0.00390625;
		c.run.acceptedSteps=2u;
		c.run.values.streamedFrameCount=3u;c.run.values.statisticsStartS=0.5;
		c.run.values.acceptedMaximumTemperatureHistoryK={300.0,301.5};
		c.run.centerlineTemperatureIntegral.assign(shape.nz,1.25);
		c.run.centerlineVelocityIntegral.assign(shape.nz,-0.5);
		c.run.planeHeatReleaseIntegral.assign(shape.nz,7.0);
		c.run.centerlineStatisticsDurationS=0.125;
		c.v2.producerPrecision=FireStateProducerPrecision::Binary32;
		c.v2.conservativeV2.resize(FireManifoldV2::ComponentCount*cells);
		for(std::size_t i=0u;i<c.v2.conservativeV2.size();++i)
			c.v2.conservativeV2[i]=static_cast<double>(static_cast<float>(0.001*(i%37+1)));
		c.v2.temperatureK.resize(cells);
		for(std::size_t cell=0u;cell<cells;++cell)c.v2.temperatureK[cell]=300.0+0.125*cell;
		c.v2.interphaseCarry.assign(FireManifoldV2::ComponentCount*cells,0.0);
		for(std::size_t cell=0u;cell<cells;cell+=2u){
			c.v2.interphaseCarry[FireManifoldV2::WaterVapourComponent*cells+cell]=-1.0e-6;
			c.v2.interphaseCarry[FireManifoldV2::WaterMixtureFractionComponent*cells+cell]=-1.0e-6;
			c.v2.interphaseCarry[FireManifoldV2::EnergyComponent*cells+cell]=2.5;
		}
		c.binding.fuelRecordIdV2=FireSimulationMethaneRecord::PhysicalMethaneV2().RecordId();
		c.binding.ambientTemperatureK=300.0;c.binding.ambientRelativeHumidity=0.5;
		for(unsigned int axis=0u;axis<3u;++axis)
			c.v2.interphaseMomentumCarryKGPerM2S[axis].assign(cells,1.0e-3*(axis+1));
		c.v2.radSyncCarryJPerM3.assign(cells,-0.75);
		c.v2.incidentRadiationWPerM2.assign(cells,0.0);
		for(std::size_t cell=0u;cell<cells;++cell)c.v2.incidentRadiationWPerM2[cell]=1837.0+0.5*static_cast<double>(cell);
		if(withBed){
			FireSim::FireCharBedConfig bed;bed.enabled=true;bed.initialTemperatureK=310.0;
			bed.initialCharKGPerM2=4.0;bed.initialWaterKGPerM2=0.5;
			c.v2.bedState.Reset(shape.nx,shape.ny,shape.cellWidthM,bed);
			c.binding.bedEnabled=true;c.binding.bedInitialTemperatureK=310.0;c.binding.bedInitialCharKGPerM2=4.0;
			c.binding.bedInitialWaterKGPerM2=0.5;c.binding.bedEmissivity=bed.emissivity;
			c.binding.bedConvectionWPerM2K=bed.convectionWPerM2K;
		}
		return c;
	}

	bool SameCheckpoint(const FireRunV2Checkpoint& a,const FireRunV2Checkpoint& b)
	{
		bool same=a.run.caseRecordId==b.run.caseRecordId&&a.run.producerBuildId==b.run.producerBuildId&&
			a.run.dimensions==b.run.dimensions&&Same(a.run.cellWidthM,b.run.cellWidthM)&&
			a.run.acceptedSteps==b.run.acceptedSteps&&Same(a.run.simulationTimeS,b.run.simulationTimeS)&&
			Same(a.run.previousStepS,b.run.previousStepS)&&Same(a.run.lastAcceptedStepS,b.run.lastAcceptedStepS)&&
			a.run.values.acceptedTimeStepHistoryS==b.run.values.acceptedTimeStepHistoryS&&
			a.run.values.streamedFrameCount==b.run.values.streamedFrameCount&&
			a.run.values.acceptedMaximumTemperatureHistoryK==b.run.values.acceptedMaximumTemperatureHistoryK&&
			a.run.centerlineTemperatureIntegral==b.run.centerlineTemperatureIntegral&&
			a.run.planeHeatReleaseIntegral==b.run.planeHeatReleaseIntegral&&
			a.v2.producerPrecision==b.v2.producerPrecision&&
			a.v2.conservativeV2==b.v2.conservativeV2&&a.v2.temperatureK==b.v2.temperatureK&&
			a.v2.interphaseCarry==b.v2.interphaseCarry&&a.binding.SameAs(b.binding)&&
			a.v2.radSyncCarryJPerM3==b.v2.radSyncCarryJPerM3&&
			a.v2.incidentRadiationWPerM2==b.v2.incidentRadiationWPerM2&&
			a.v2.bedState.Active()==b.v2.bedState.Active();
		for(unsigned int axis=0u;axis<3u;++axis)
			same=same&&a.run.momentum.component[axis]==b.run.momentum.component[axis]&&
				a.run.velocity.component[axis]==b.run.velocity.component[axis]&&
				a.v2.interphaseMomentumCarryKGPerM2S[axis]==b.v2.interphaseMomentumCarryKGPerM2S[axis];
		if(same&&a.v2.bedState.Active())
			for(std::size_t face=0u;face<a.v2.bedState.cells.size();++face)
				same=same&&Same(a.v2.bedState.cells[face].temperatureK,b.v2.bedState.cells[face].temperatureK)&&
					Same(a.v2.bedState.cells[face].charMassKGPerM2,b.v2.bedState.cells[face].charMassKGPerM2)&&
					Same(a.v2.bedState.cells[face].waterMassKGPerM2,b.v2.bedState.cells[face].waterMassKGPerM2);
		return same;
	}

	void CheckpointCodec(const std::filesystem::path& root)
	{
		std::string error;
		for(const bool withBed:{false,true}){
			const std::string tag=withBed?" (with V2 bed)":" (no bed)";
			const FireRunV2Checkpoint sample=SampleV2Checkpoint(withBed);
			RISECBOR64::Bytes memory;
			const std::filesystem::path path=root/(withBed?"bed.checkpoint":"plain.checkpoint");
			Check(SerializeFireRunV2Checkpoint(sample,memory,error),"V2 checkpoint serializes"+tag+": "+error);
			Check(SaveFireRunV2Checkpoint(path,sample,error),"V2 checkpoint saves"+tag+": "+error);
			const RISECBOR64::Bytes file=ReadBytes(path);
			Check(file==memory&&file.size()>48u,"the in-memory V2 checkpoint is the file byte for byte"+tag);
			std::uint64_t version=0u,payload=0u,checksum=0u;
			if(file.size()>48u){std::memcpy(&version,file.data()+16,8);std::memcpy(&payload,file.data()+32,8);
				std::memcpy(&checksum,file.data()+40,8);}
			Check(version==16u&&payload+48u==file.size()&&checksum==PayloadFNV(file),
				"the V2 file is version 16 with the V1 header layout and an FNV-1a payload checksum"+tag);
			FireRunV2Checkpoint loaded;
			Check(LoadFireRunV2Checkpoint(path,loaded,error)&&SameCheckpoint(sample,loaded)&&
				loaded.run.checkpointFormatVersion==16u,"the V2 checkpoint round-trips exactly"+tag+": "+error);
			RISECBOR64::Bytes again;
			Check(SerializeFireRunV2Checkpoint(loaded,again,error)&&again==file,
				"a loaded V2 checkpoint re-serializes to the same bytes"+tag);
			Check(FireRunCheckpointFileVersion(path,error)==16u,"the header names version 16"+tag);
			// The V1 loader refuses V2 data, with the V2 reason.
			MethaneRunCheckpoint v1;error.clear();
			Check(!LoadMethaneRunCheckpoint(path,v1,error)&&error.find("V2 manifold")!=std::string::npos,
				"the V1 loader refuses a version-16 file as V2 data: "+error);
			// Truncated: the last byte, and half the payload.
			for(const std::size_t cut:{std::size_t(1u),file.size()/2u}){
				RISECBOR64::Bytes truncated(file.begin(),file.end()-static_cast<std::ptrdiff_t>(cut));
				const std::filesystem::path broken=root/"truncated.checkpoint";
				WriteBytes(broken,truncated);error.clear();
				Check(!LoadFireRunV2Checkpoint(broken,loaded,error)&&error.find("truncated")!=std::string::npos,
					"a truncated V2 checkpoint is refused ("+std::to_string(cut)+" bytes cut)"+tag+": "+error);
			}
			// Wrong version in an otherwise valid file: 15 (a V1 version) and 17 (unknown).
			for(const std::uint64_t wrong:{std::uint64_t(15u),std::uint64_t(17u),std::uint64_t(13u)}){
				RISECBOR64::Bytes patched=file;SetHeaderWord(patched,16u,wrong);
				const std::filesystem::path broken=root/"version.checkpoint";
				WriteBytes(broken,patched);error.clear();
				Check(!LoadFireRunV2Checkpoint(broken,loaded,error)&&error.find("not a V2 checkpoint")!=std::string::npos,
					"the V2 loader refuses version "+std::to_string(wrong)+tag+": "+error);
			}
			// A flipped payload byte: refused by the checksum; with the checksum recomputed, by the
			// keyed payload binding (or the section's own validation).
			{
				RISECBOR64::Bytes corrupt=file;corrupt[file.size()-40u]^=0x10u;
				const std::filesystem::path broken=root/"corrupt.checkpoint";
				WriteBytes(broken,corrupt);error.clear();
				Check(!LoadFireRunV2Checkpoint(broken,loaded,error)&&error.find("checksum")!=std::string::npos,
					"a corrupt V2 payload is refused by its checksum"+tag+": "+error);
				const std::size_t tupleByte=file.size()/2u;
				corrupt=file;corrupt[tupleByte]^=0x01u;SetHeaderWord(corrupt,40u,PayloadFNV(corrupt));
				WriteBytes(broken,corrupt);error.clear();
				Check(!LoadFireRunV2Checkpoint(broken,loaded,error),
					"a re-checksummed corrupt V2 payload is refused by its binding"+tag+": "+error);
			}
		}
		// Inconsistent states never reach a file.
		{
			FireRunV2Checkpoint bad=SampleV2Checkpoint(false);RISECBOR64::Bytes bytes;
			bad.v2.interphaseCarry[FireManifoldV2::WaterVapourComponent*12u+1u]=1.0e-9;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a positive interphase mass carry is refused");
			bad=SampleV2Checkpoint(false);bad.v2.interphaseCarry.pop_back();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"an interphase carry off the tuple layout is refused");
			bad=SampleV2Checkpoint(false);bad.binding.ambientRelativeHumidity=1.5;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"an invalid run binding is refused");
			bad=SampleV2Checkpoint(false);bad.binding.bedEnabled=true;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a binding naming a bed the state lacks is refused");
			bad=SampleV2Checkpoint(false);bad.v2.conservativeV2[3]=0.1;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a binary32 V2 tuple that is not binary32 is refused");
			bad=SampleV2Checkpoint(false);bad.v2.conservativeV2.pop_back();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a tuple that is not 11 components per cell is refused");
			bad=SampleV2Checkpoint(false);bad.run.dimensions[2]=3u;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"dimensions that do not match the tuple are refused");
			bad=SampleV2Checkpoint(false);bad.v2.interphaseMomentumCarryKGPerM2S[1].pop_back();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a momentum carry that is not one value per cell is refused");
			bad=SampleV2Checkpoint(false);bad.run.values.acceptedTimeStepHistoryS.back()=0.5;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"an inconsistent accepted timeline is refused");
			bad=SampleV2Checkpoint(false);bad.run.states.resize(1u);
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"V1 cell states in a V2 checkpoint are refused");
			bad=SampleV2Checkpoint(false);bad.v2.conservativeV2.clear();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"an inactive V2 state is refused");
		}
		// A genuine V1 checkpoint (binary64, version 13): the V1 loader reads it, the V2 loader refuses it.
		{
			FireSim::MethaneCellState ambient,injected;
			Check(ProductionStep::AmbientAndInjected(ambient,injected,error),"V1 ambient closes: "+error);
			const PeriodicMACShape shape=Shape(2u,2u,2u);
			MethaneRunCheckpoint v1;
			v1.caseRecordId=std::string(64,'c');v1.producerBuildId=std::string(64,'d');
			v1.dimensions={{2u,2u,2u}};v1.cellWidthM=shape.cellWidthM;v1.states.assign(8u,ambient);
			for(unsigned int axis=0u;axis<3u;++axis){
				v1.momentum.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
				v1.velocity.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
			}
			v1.values.acceptedTimeStepHistoryS={0.015625};v1.simulationTimeS=0.015625;
			v1.previousStepS=0.015625;v1.lastAcceptedStepS=0.015625;v1.acceptedSteps=1u;
			const std::filesystem::path path=root/"v1.checkpoint";
			Check(IssueBinary64CheckpointAuthority(v1)&&SaveMethaneRunCheckpoint(path,v1,error),
				"a V1 binary64 checkpoint saves (version 13): "+error);
			MethaneRunCheckpoint back;
			Check(LoadMethaneRunCheckpoint(path,back,error)&&back.checkpointFormatVersion==13u,
				"the V1 loader reads its own version-13 file (positive control): "+error);
			FireRunV2Checkpoint refused;error.clear();
			Check(!LoadFireRunV2Checkpoint(path,refused,error)&&error.find("version 13 is not a V2")!=std::string::npos,
				"the V2 loader refuses a genuine V1 checkpoint: "+error);
		}
	}

	// ------------------------------------------------------------------ humid ambient

	double Magnus(const double temperatureK)
	{
		const double t=temperatureK-273.15;
		return 610.94*std::exp(17.625*t/(t+243.04));
	}

	// Independent references (not the run's curve): the IAPWS-95 auxiliary equation (Wagner
	// and Pruss 2002) at and above 273.16 K and Murphy and Koop (2005) supercooled liquid below.
	double IAPWSLiquidSaturationPa(const double t)
	{
		if(t>=273.16){
			const double tc=647.096,th=1.0-t/tc;
			return 22.064e6*std::exp(tc/t*(-7.85951783*th+1.84408259*std::pow(th,1.5)-11.7866497*std::pow(th,3.0)+
				22.6807411*std::pow(th,3.5)-15.9618719*std::pow(th,4.0)+1.80122502*std::pow(th,7.5)));
		}
		return std::exp(54.842763-6763.22/t-4.210*std::log(t)+0.000367*t+
			std::tanh(0.0415*(t-218.8))*(53.878-1331.22/t-9.44523*std::log(t)+0.014025*t));
	}

	// The run's one saturation curve is the record's (LiquidWaterSaturationPressurePaV2, Lane A);
	// it is cross-checked here against IAPWS-95 / Murphy-Koop, the IAPWS table and Magnus.
	void SaturationPressure()
	{
		std::string error;
		const FireSimulationMethaneRecord& v2=FireSimulationMethaneRecord::PhysicalMethaneV2();
		double worst=0.0,worstT=0.0;
		for(double t=250.0;t<=373.0;t+=1.0){
			double p=0.0;
			if(!FireSim::LiquidWaterSaturationPressurePaV2(v2,t,p,&error)){Check(false,"record p_sat evaluates: "+error);break;}
			const double deviation=std::fabs(p/IAPWSLiquidSaturationPa(t)-1.0);
			if(deviation>worst){worst=deviation;worstT=t;}
		}
		std::printf("record p_sat,l vs IAPWS-95/Murphy-Koop on [250, 373] K: worst relative %.3e at %.0f K\n",worst,worstT);
		Check(worst<=2.0e-2,"the record's p_sat,l agrees with IAPWS-95 / Murphy-Koop within 2% on [250, 373] K");
		// IAPWS-95 saturation table (Wagner and Pruss 2002, Table 13.1): the independent reference
		// itself reproduces it, and the record curve is within the loose cross-check.
		const std::array<std::array<double,2>,4> table={{{{273.16,611.655}},{{300.0,3536.8}},
			{{350.0,41682.0}},{{373.124,101325.0}}}};
		for(const auto& row:table){
			double p=0.0;
			Check(std::fabs(IAPWSLiquidSaturationPa(row[0])/row[1]-1.0)<=1.0e-4&&
				FireSim::LiquidWaterSaturationPressurePaV2(v2,row[0],p,&error)&&std::fabs(p/row[1]-1.0)<=2.0e-2,
				"p_sat,l("+std::to_string(row[0])+" K): record "+std::to_string(p)+" Pa, IAPWS table "+
				std::to_string(row[1])+" Pa");
		}
		// N4 (an accepted limit, reported, not asserted): the parcels' own Clausius-Clapeyron
		// p_sat (SubstanceRecord "water") against the record curve and IAPWS-95.
		{
			Simulation::Parcels::SubstanceRecord water;
			if(Simulation::Parcels::FindSubstance("water",water,error))
				for(const double t:{300.0,350.0}){
					double p=0.0;FireSim::LiquidWaterSaturationPressurePaV2(v2,t,p,&error);
					const double parcel=water.SaturationPressure(t);
					std::printf("N4 p_sat at %.0f K: parcels %.6g Pa, record %.6g Pa (parcels/record - 1 = %+.4f), "
						"IAPWS %.6g Pa (parcels/IAPWS - 1 = %+.4f)\n",t,parcel,p,parcel/p-1.0,IAPWSLiquidSaturationPa(t),
						parcel/IAPWSLiquidSaturationPa(t)-1.0);
				}
		}
		for(double t=255.0;t<=320.0;t+=5.0){
			double p=0.0;
			Check(FireSim::LiquidWaterSaturationPressurePaV2(v2,t,p,&error)&&std::fabs(p/Magnus(t)-1.0)<=2.5e-2,
				"record p_sat,l("+std::to_string(t)+" K) agrees with Magnus: "+std::to_string(p)+" vs "+std::to_string(Magnus(t)));
		}
	}

	void HumidAmbient()
	{
		std::string error;
		const FireSimulationMethaneRecord& v2=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const std::vector<std::string>& order=v2.SpeciesOrder();
		Check(order.size()==8u&&order[4]=="H2O"&&order[7]=="H2O(l)","V2 species order has H2O at 4 and H2O(l) at 7");
		const double p0=v2.ThermodynamicPressurePa(),r=8314.46261815324;
		// By hand: dry air mole fractions from the record, then partial pressures.
		for(const double t:{300.0,320.0,280.0}){
			for(const double rh:{0.25,0.5,1.0}){
				FireRunStateV2 humid;
				const std::string tag=" (T "+std::to_string(t)+" K, rh "+std::to_string(rh)+")";
				if(!BuildFireRunAmbientV2(v2,t,rh,humid,&error)){Check(false,"humid ambient builds"+tag+": "+error);continue;}
				double psat=0.0;FireSim::LiquidWaterSaturationPressurePaV2(v2,t,psat,&error);
				const double xw=rh*psat/p0;
				double dryMoles=0.0;std::array<double,6> weight{};
				for(std::size_t k=0u;k<6u;++k){weight[k]=v2.FindSpecies(order[k].c_str())->molecularWeightKGPerKMol;
					dryMoles+=v2.AmbientMassFractions()[k]/weight[k];}
				double worst=0.0;
				for(std::size_t k=0u;k<6u;++k){
					const double xd=(v2.AmbientMassFractions()[k]/weight[k])/dryMoles;
					const double partial=(k==4u?xw:(1.0-xw)*xd)*p0;
					const double expected=partial*weight[k]/(r*t);
					const double got=humid.state[2u+k];
					worst=std::max(worst,expected==0.0?std::fabs(got):std::fabs(got/expected-1.0));
				}
				Check(worst<=1.0e-13,"humid ambient densities equal the hand partial-pressure mixture"+tag+
					" (worst relative "+std::to_string(worst)+")");
				Check(Same(humid.waterVapourMoleFraction,xw)&&humid.state[0]==0.0&&
					Same(humid.state[1],humid.state[6])&&humid.state[6]>0.0&&humid.state[8]==0.0&&humid.state[9]==0.0,
					"along (0, Z_w): Q0 = 0, Q1 = rho_H2O exactly, no C(gr) or H2O(l)"+tag);
				// Ideal gas: p = R T sum rho_k / W_k = p0.
				double moles=0.0;for(std::size_t k=0u;k<6u;++k)moles+=humid.state[2u+k]/weight[k];
				Check(std::fabs(r*t*moles/p0-1.0)<=1.0e-14,"the humid ambient is at the thermodynamic pressure"+tag);
				// Energy: sum rho_k h_k(T) with the record's species enthalpies.
				double energy=0.0;
				for(std::size_t k=0u;k<8u;++k){double h=0.0;v2.SensibleEnthalpyBySpeciesOrderJPerKG(k,t,h,&error);
					energy+=humid.state[2u+k]*h;}
				Check(std::fabs(humid.state[10]-energy)<=1.0e-12*std::max(1.0,std::fabs(energy)),
					"the humid ambient's H_s is its mixture's sensible enthalpy"+tag);
				// The 13 explicit V2 rows (Appendix A §4.1.1) hold.
				std::array<double,13> rows{};
				Check(v2.AdmissibilityRowValuesV2(humid.state.data(),humid.state.size(),rows.data(),rows.size(),&error),
					"V2 admissibility rows evaluate"+tag+": "+error);
				bool admissible=true;for(std::size_t row=0u;row<11u;++row)admissible=admissible&&rows[row]<=0.0;
				Check(admissible,"the humid ambient satisfies V2 mass rows 0..10"+tag);
				// Humid air is lighter than dry air at the same T and p.
				FireRunStateV2 dry;BuildFireRunAmbientV2(v2,t,0.0,dry,&error);
				Check(humid.totalDensityKGPerM3<dry.totalDensityKGPerM3,"humid air is lighter than dry air"+tag);
				// Hydrostatic equilibrium: the uniform initial field is the represented ambient, and the
				// force contract's ambient density is that field's rho_tot, so no cell is buoyant.
				std::array<double,11> represented{};
				for(std::size_t c=0u;c<11u;++c)represented[c]=static_cast<double>(static_cast<float>(humid.state[c]));
				double cellTotal=0.0;for(std::size_t c=2u;c<10u;++c)cellTotal+=represented[c];
				Check(Same(cellTotal,FireRunV2RepresentedTotalDensityKGPerM3(humid.state.data()))&&
					FireRunV2ReducedGravity(FireRunV2RepresentedTotalDensityKGPerM3(humid.state.data()),cellTotal)==0.0,
					"the uniform humid initial field is in exact hydrostatic equilibrium"+tag);
				// One saturation curve: the represented ambient at its own inverted temperature is
				// not supersaturated by the saturation adjustment's test (no spurious condensation),
				// and 2 K colder the same air at rh = 1 is (the check can fail).
				double tr=0.0,pr=0.0;
				Check(FireSim::InvertAcceptedConservativeStateV2(v2,represented.data(),11u,250.0,5000.0,
					FireStateProducerPrecision::Binary32,tr,pr,&error)&&
					FireRunV2StateUndersaturated(v2,represented.data(),tr,&error),
					"the represented ambient starts without spurious condensation"+tag+": "+error);
				if(rh==1.0){
					error.clear();
					Check(!FireRunV2StateUndersaturated(v2,represented.data(),tr-2.0,&error),
						"saturated air 2 K below its temperature is supersaturated"+tag);
				}
			}
		}
		// rh = 0 reproduces the V1 driver's ambient bit for bit.
		FireSim::MethaneCellState v1Ambient,v1Injected;
		Check(ProductionStep::AmbientAndInjected(v1Ambient,v1Injected,error),"V1 ambient: "+error);
		FireRunStateV2 dry;
		Check(BuildFireRunAmbientV2(v2,300.0,0.0,dry,&error),"dry V2 ambient builds: "+error);
		bool same=dry.state[0]==0.0&&dry.state[1]==0.0&&dry.state[9]==0.0&&Same(dry.state[10],v1Ambient.sensibleEnergyJPerM3);
		for(std::size_t k=0u;k<7u;++k)same=same&&Same(dry.state[2u+k],v1Ambient.constituent[k]);
		Check(same,"the dry 300 K V2 ambient is the V1 ambient bit for bit (seven densities, H_s)");
		// Refusals.
		FireRunStateV2 refused;
		Check(!BuildFireRunAmbientV2(FireSimulationMethaneRecord::PhysicalV1(),300.0,0.5,refused,&error),
			"the humid ambient refuses a V1 record");
		Check(!BuildFireRunAmbientV2(v2,300.0,1.5,refused,&error)&&!BuildFireRunAmbientV2(v2,300.0,-0.1,refused,&error),
			"ambient_rh outside [0, 1] is refused");
		Check(!BuildFireRunAmbientV2(v2,375.0,1.0,refused,&error)&&error.find("x_H2O >= 1")!=std::string::npos,
			"saturated air above the boiling point is refused: "+error);
		FireRunStateV2 injected;
		Check(BuildFireRunInjectedV2(v2,injected,&error)&&Same(injected.state[0],injected.totalDensityKGPerM3)&&
			injected.state[1]==0.0,"the V2 injected stream has Z_f = 1, Z_w = 0: "+error);
	}

	// ------------------------------------------------------------------ small pieces

	void SmallPieces()
	{
		// N3: a cell with only a pending carry bounds the next substep.
		{
			FireRunV2CheckpointState st;
			const std::size_t cells=8u;
			st.conservativeV2.assign(11u*cells,0.0);st.temperatureK.assign(cells,300.0);
			bool none=true;
			for(std::size_t cell=0u;cell<cells;++cell)none=none&&!FireRunV2CellHasPendingCarry(st,cell);
			st.interphaseCarry.assign(11u*cells,0.0);st.interphaseCarry[6u*cells+2u]=-1.0e-9;
			st.radSyncCarryJPerM3.assign(cells,0.0);st.radSyncCarryJPerM3[4u]=-3.0;
			st.interphaseMomentumCarryKGPerM2S[1].assign(cells,0.0);st.interphaseMomentumCarryKGPerM2S[1][6u]=1.0e-12;
			for(auto& axis:st.interphaseMomentumCarryKGPerM2S)if(axis.empty())axis.assign(cells,0.0);
			Check(none&&FireRunV2CellHasPendingCarry(st,2u)&&FireRunV2CellHasPendingCarry(st,4u)&&
				FireRunV2CellHasPendingCarry(st,6u)&&!FireRunV2CellHasPendingCarry(st,0u)&&
				!FireRunV2CellHasPendingCarry(st,7u)&&!FireRunV2CellHasPendingCarry(st,8u),
				"a pending mass, radiation or momentum carry marks exactly its cell active");
		}
		std::string error;
		FireRunManifoldPath path=FireRunManifoldPath::V2CPU;
		Check(SelectFireRunManifoldPath(false,false,path,&error)&&path==FireRunManifoldPath::V1&&
			SelectFireRunManifoldPath(false,true,path,&error)&&path==FireRunManifoldPath::V1,"V1 is always selectable");
		{
			FireProductionComputeCapability cap;
			QueryFireProductionComputeCapability(cap);
			if(cap.available){
				Check(SelectFireRunManifoldPath(true,false,path,&error)&&path==FireRunManifoldPath::V2Metal,
					"V2 with Metal selects V2Metal when Metal is available");
			}else{
				Check(!SelectFireRunManifoldPath(true,false,path,&error)&&error.find("unavailable")!=std::string::npos,
					"V2 with Metal fails closed when Metal is unavailable");
			}
		}
		Check(SelectFireRunManifoldPath(true,true,path,&error)&&path==FireRunManifoldPath::V2CPU,"V2 with cpu selects V2CPU");
		Check(Simulation::FireSolverManifoldV2Available(),"manifold v2 is available after Phase 3a/3b integration");
		Check(FireRunFuelRecord("propane",true)==&FireSimulationMethaneRecord::PhysicalPropaneV2()&&
			FireRunFuelRecord("",false)==&FireSimulationMethaneRecord::PhysicalV1()&&!FireRunFuelRecord("coal",true),
			"the run's fuel record follows the manifold");
		// Two-sided gravity-wave bound: a 10% denser (cold, misty) cell is buoyancy-limited too.
		Check(Same(FireRunV2ReducedGravity(1.0,1.1),9.80665*0.10000000000000009/1.1)&&
			Same(FireRunV2ReducedGravity(1.1,1.0),9.80665*0.10000000000000009/1.0)&&FireRunV2ReducedGravity(1.0,0.0)==0.0,
			"the V2 reduced gravity is two-sided on rho_tot");
		const float negativeZero=FireRunV2SteamFrameValue(-0.0);
		Check(FireRunV2SteamFrameValue(2.5e-3)==2.5e-3f&&FireRunV2SteamFrameValue(-1.0)==0.0f&&
			!std::signbit(negativeZero),"the steam frame is (q9 > 0) ? q9 : +0");
		// Interphase delta: fuel on FUEL and Z_f, water on H2O and Z_w, enthalpy on H_s.
		FireSim::FireWetInterphaseInput input;input.active=true;input.dimensions={{2u,1u,1u}};
		input.massRateFuelKGPerM3S={1.0,0.0};input.massRateH2OKGPerM3S={0.0,-2.0};input.enthalpyRateWPerM3={4.0,8.0};
		for(auto& m:input.momentumRateKGPerM2S2)m.assign(2u,0.0);
		std::vector<double> delta;
		Check(BuildFireRunV2InterphaseDelta(input,2u,0.5,delta,&error)&&delta.size()==22u&&
			delta[0]==0.5&&delta[4]==0.5&&delta[3]==-1.0&&delta[13]==-1.0&&delta[20]==2.0&&delta[21]==4.0&&
			delta[2]==0.0&&delta[17]==0.0,"the interphase ports map onto the V2 tuple: "+error);
		// §2.2.3 active-cell substep bound: dt (u/dx + 6D/dx^2 + h/(rho cp dx)) = 0.40.
		const double bound=FireRunV2ActiveCellSubstepS(0.1,2.0,1.0e-4,15.0,1.2,1000.0);
		const double rate=2.0/0.1+6.0*1.0e-4/0.01+15.0/(1.2*1000.0*0.1);
		Check(std::fabs(bound*rate-0.40)<=1.0e-15&&std::isinf(FireRunV2ActiveCellSubstepS(0.1,0.0,0.0,0.0,0.0,0.0))&&
			FireRunV2ActiveCellSubstepS(0.0,1.0,0.0,0.0,1.0,1.0)==0.0,"the active-cell substep bound is 0.40/rate");
		// D/S fast-mode closure: V1 rows (D 9, S 7) and V2 rows (D 11, S 8), hand-made budgets.
		for(const std::size_t d:{std::size_t(9u),std::size_t(11u)}){
			const std::size_t s=d==9u?7u:8u;
			std::vector<FireProductionAcceptedStageBudget::Row> rows(d+1u);
			for(auto& row:rows){row.beginning=10.0L;row.ending=10.0L;row.source=0.0L;row.closure=0.0L;}
			const std::size_t speciesBegin=d-s-1u;
			rows[speciesBegin+2u].closure=2.0e-4L;       // one leaking species, scale 10 + 0 + 0 = 10
			rows[d].closure=1.0e-6L;                     // the total-mass row
			std::vector<double> elements(4u*s,0.25);
			FastModeConservationClosure closure;
			Check(EvaluateFastModeConservationClosure(rows.data(),rows.size(),d,s,elements,closure,error)&&
				closure.worstSpecies==2u&&std::fabs(closure.speciesRelative-2.0e-5)<=1.0e-18&&
				std::fabs(closure.massRelative-1.0e-7)<=1.0e-20&&closure.energyRelative==0.0&&
				std::fabs(closure.worstElement-(0.25*2.0e-4)/(0.25*10.0*static_cast<double>(s)))<=1.0e-18&&!closure.passed,
				"the fast-mode closure reads species ["+std::to_string(speciesBegin)+", "+std::to_string(d-1u)+
				"), energy "+std::to_string(d-1u)+", total mass "+std::to_string(d)+": "+error);
			Check(!EvaluateFastModeConservationClosure(rows.data(),rows.size()-1u,d,s,elements,closure,error)&&
				!EvaluateFastModeConservationClosure(rows.data(),rows.size(),d,s,std::vector<double>(28u+4u*(s-7u)+4u),closure,error),
				"a budget or element matrix of the wrong layout is refused");
		}
	}

	// ------------------------------------------------------------------ the V2 driver against the skeletons

	// The radiation stub: zero exchange, or a stiffness rejection (counted).
	struct RadiationStub
	{
		bool retry=false;unsigned int calls=0u;
		FireRunTestHooks Hooks()
		{
			FireRunTestHooks hooks;
			hooks.v2RadiationSolverForTest=[this](const FireSim::FireSixFluxRadiationV2Input& in,
				FireSim::FireSixFluxRadiationV2Result& out,std::string*){
				++calls;out=FireSim::FireSixFluxRadiationV2Result();
				out.radiationEnthalpyDeltaJPerM3.assign(in.dims[0]*in.dims[1]*in.dims[2],0.0);
				out.retryableRejection=retry;return true;};
			return hooks;
		}
	};

	FireRunPersistenceOptions V2Options()
	{
		FireRunPersistenceOptions p;
		p.cpuBackend=true;p.productionMetal=true;p.portedProductionTransport=true;
		p.manifoldV2=true;p.fuelId="methane";
		return p;
	}

	// The V2 reaction channel (V1's semantics: the last accepted substep's gas-phase heat release
	// rate, W/m3), as the run publishes it (the frame capture; here the run's final capture, after
	// 17 steps, 0.196 s, when the tier-4 methane fire has burned since about 0.15 s).  Checked against
	// the authority's own per-cell ledger summed independently, (reacted fuel * LHV - gross soot
	// carbon * H_soot) / dt: the published field integrates to that total, is zero in every cell that
	// began the substep without fuel, and is nonzero wherever fuel reacted.
	void ReactionChannel(const std::filesystem::path& root)
	{
		const FireSimulationMethaneRecord& fuel=FireSimulationMethaneRecord::PhysicalMethaneV2();
		FireRunPersistenceOptions p=V2Options();
		struct Last{std::vector<double> independent,beginningFuel,reacted;}last;
		FireRunTestHooks hooks;
		hooks.v2SubstepObserver=[&](const FireRunV2CheckpointState& before,const FireRunV2SubstepResult& r){
			const std::size_t cells=r.authority.reactedFuelKGPerM3.size();
			last.independent.assign(cells,0.0);last.beginningFuel.assign(cells,0.0);last.reacted.assign(cells,0.0);
			for(std::size_t cell=0u;cell<cells&&cell<r.authority.packets.size();++cell){
				last.independent[cell]=r.authority.reactedFuelKGPerM3[cell]*fuel.LowerHeatingValueJPerKG()-
					r.authority.packets[cell].grossCarbonFormedKGPerM3*fuel.SootHeatReleaseJPerKGCarbon();
				last.reacted[cell]=r.authority.reactedFuelKGPerM3[cell];
				last.beginningFuel[cell]=before.conservativeV2[FireManifoldV2::SpeciesBegin*cells+cell];
			}
		};
		p.testHooks=&hooks;
		// The step-17 checkpoint, for the zero-step resume below.
		RISECBOR64::Bytes checkpoint17;
		p.acceptedStepRendezvous=[&](const FireRunStepRendezvous& step)->bool{
			if(step.acceptedSteps==17u&&step.checkpoint){std::string e;return (*step.checkpoint)(checkpoint17,e);}
			return true;
		};
		const SolverFrameValues v=RunFireMethaneDriver(8u,17u,0.0,1.0,1.0,4.0,0.3,33.0,p);
		const std::size_t cells=v.reaction.size();
		const double volume=v.cellWidthM*v.cellWidthM*v.cellWidthM,dt=v.acceptedTimeStepS;
		double published=0.0,independent=0.0,scale=0.0,maxReaction=0.0;
		bool fuelFreeZero=true,reactedNonzero=true;
		std::size_t burning=0u,fuelFree=0u;
		for(std::size_t cell=0u;cell<cells&&cell<last.independent.size();++cell){
			published+=static_cast<double>(v.reaction[cell])*volume;
			independent+=last.independent[cell]/dt*volume;
			scale+=std::fabs(last.independent[cell])/dt*volume;
			maxReaction=std::max(maxReaction,static_cast<double>(v.reaction[cell]));
			if(last.beginningFuel[cell]<=0.0){++fuelFree;if(v.reaction[cell]!=0.0f)fuelFreeZero=false;}
			if(last.reacted[cell]>0.0){++burning;if(!(v.reaction[cell]>0.0f))reactedNonzero=false;}
		}
		const double residual=scale>0.0?std::fabs(published-independent)/scale:1.0;
		std::printf("V2 reaction channel at t %.4f s: %zu burning and %zu fuel-free of %zu cells, max %.6g W/m3, "
			"integral %.9g W (independent %.9g W, residual %.3g)\n",v.simulatedTimeS,burning,fuelFree,cells,maxReaction,
			published,independent,residual);
		Check(v.succeeded&&cells==last.independent.size()&&burning>0u&&fuelFree>0u&&maxReaction>0.0&&residual<=1.0e-6&&
			fuelFreeZero&&reactedNonzero,"a V2 methane fire publishes its reaction field: nonzero where fuel burns, zero "
			"in fuel-free cells, integrating to the authority's total heat release (independent sum): "+v.structuredError);
		Check(v.succeeded&&static_cast<double>(v.reactionWPerM3)==maxReaction,
			"the V2 run's reactionWPerM3 summary is the published field's maximum, as V1's");
		// A resume from the step-17 checkpoint that takes no step publishes the checkpointed field
		// (the checkpoint carries it), not zeros.
		const std::filesystem::path path=root/"reaction17.checkpoint";
		WriteBytes(path,checkpoint17);
		FireRunPersistenceOptions q=V2Options();
		q.generalResume=true;q.generalResumeCheckpointPath=path;
		q.restoreValues=[](SolverFrameValues&,std::string&){return true;};
		const SolverFrameValues resumed=RunFireMethaneDriver(8u,0u,0.0,1.0,1.0,4.0,0.3,33.0,q);
		Check(!checkpoint17.empty()&&resumed.succeeded&&resumed.acceptedTimeStepHistoryS.size()==17u&&
			resumed.reaction==v.reaction&&resumed.reactionWPerM3==v.reactionWPerM3,
			"a zero-step resume from the step-17 checkpoint publishes the checkpointed reaction field: "+
			resumed.structuredError);
	}

	// A V2 bed-only case as FireSolver configures it (manifold v2, char_bed, ambient_temperature_k;
	// no isothermal start, no inert plume): the bed replaces the burner.  The V2 bed releases
	// water only at its boiling point, so a wet bed at 373.15 K boils under a hot ambient (500 K)
	// and makes steam, with the bed ledgers of FireV2IntegrationGateTest's wet-bed gate holding
	// per substep: the bed loses exactly the water its inlet releases (1e-6) and the gas gains the
	// inlet's water less what crosses the open boundaries (1x steam, 1e-5).  Under cold humid air
	// (270 K, rh 0.9) the same bed only cools: nothing heats it to boiling, so it releases nothing.
	void BedOnlyAmbient()
	{
		struct Outcome{bool ok=false;std::string error;double bedLoss=0.0,inlet=0.0,gasGain=0.0,boundaryOut=0.0,
			maxLiquid=0.0,maxVapourExcess=0.0,scale=0.0;std::uint64_t steps=0u;};
		auto run=[&](const char* ambientK,const double rh,const unsigned int steps)->Outcome{
			Outcome o;
			FireRunPersistenceOptions p=V2Options();
			if(ambientK)p.config.Set(FireRunSetting::AmbientTemperatureK,ambientK);
			p.ambientRelativeHumidity=rh;
			FireCouplingBridge bed;bed.charBedConfig.enabled=true;bed.charBedConfig.bedOnly=true;
			bed.charBedConfig.initialTemperatureK=373.15;
			bed.charBedConfig.initialWaterKGPerM2=0.5;
			p.coupling=&bed;
			std::vector<double> inletRate,outRate,gasBefore,gasAfter,bedBefore,bedAfter;
			double vapour0=-1.0;
			FireRunTestHooks hooks;
			hooks.v2SubstepObserver=[&](const FireRunV2CheckpointState& before,const FireRunV2SubstepResult& r){
				const auto& scalar=r.transport.step.scalar;
				const std::size_t cells=before.temperatureK.size();
				const std::size_t allFaces=scalar.lowFlux.size()/11u;
				const std::size_t W=FireManifoldV2::WaterMixtureFractionComponent;
				// Grid from the face counts: cells = nx ny nz; the packed z faces are nx ny (nz+1).
				const std::size_t zFaces=allFaces-scalar.packedFaceOffset[2];
				std::size_t n2=0u,nz=0u;
				for(std::size_t candidate=1u;candidate<=cells;++candidate)
					if(cells%candidate==0u&&zFaces==(cells/candidate+1u)*candidate){n2=candidate;nz=cells/candidate;break;}
				double inlet=0.0,out=0.0,gas0=0.0,gas1=0.0;
				for(const float flux:r.inlet.waterMassFluxKGPerM2S)inlet+=static_cast<double>(flux);
				auto face=[&](const unsigned int axis,const std::size_t local){
					const std::size_t packed=scalar.packedFaceOffset[axis]+local;
					return scalar.lowFlux[W*allFaces+packed]+scalar.sharedFaceAlpha[axis][local]*
						scalar.fluxDelta[W*allFaces+packed];
				};
				// x and y faces from the packed offsets: nx+1 by ny and nx by ny+1 per layer.
				const std::size_t xFaces=scalar.packedFaceOffset[1]-scalar.packedFaceOffset[0];
				const std::size_t yFaces=scalar.packedFaceOffset[2]-scalar.packedFaceOffset[1];
				std::size_t nx=0u,ny=0u;
				for(std::size_t candidate=1u;candidate<=n2;++candidate)
					if(n2%candidate==0u&&xFaces==(candidate+1u)*(n2/candidate)*nz&&yFaces==candidate*(n2/candidate+1u)*nz){
						nx=candidate;ny=n2/candidate;break;}
				if(!nx||!nz){o.error="face layout not recognised";return;}
				for(std::size_t z=0u;z<nz;++z)for(std::size_t y=0u;y<ny;++y){
					out+=face(0u,(z*ny+y)*(nx+1u)+nx)-face(0u,(z*ny+y)*(nx+1u));}
				for(std::size_t z=0u;z<nz;++z)for(std::size_t x=0u;x<nx;++x){
					out+=face(1u,(z*(ny+1u)+ny)*nx+x)-face(1u,(z*(ny+1u))*nx+x);}
				for(std::size_t f=0u;f<n2;++f)out+=face(2u,nz*n2+f);
				// The floor's faces carry the inlet (counted as inflow there, not as outflow).
				double floor=0.0;for(std::size_t f=0u;f<n2;++f)floor+=face(2u,f);
				out-=floor-inlet;
				for(std::size_t cell=0u;cell<cells;++cell){gas0+=before.conservativeV2[W*cells+cell];
					gas1+=r.next.conservativeV2[W*cells+cell];}
				if(vapour0<0.0)vapour0=before.conservativeV2[FireManifoldV2::WaterVapourComponent*cells];
				for(std::size_t cell=0u;cell<cells;++cell)
					o.maxVapourExcess=std::max(o.maxVapourExcess,r.next.conservativeV2[FireManifoldV2::WaterVapourComponent*
						cells+cell]+r.next.conservativeV2[FireManifoldV2::LiquidWaterComponent*cells+cell]-vapour0);
				inletRate.push_back(inlet);outRate.push_back(out);gasBefore.push_back(gas0);gasAfter.push_back(gas1);
				bedBefore.push_back(before.bedState.TotalWaterMassKG());bedAfter.push_back(r.next.bedState.TotalWaterMassKG());
			};
			p.testHooks=&hooks;
			const SolverFrameValues v=RunFireMethaneDriver(2u,steps,0.0,1.0,1.0,4.0,0.3,33.0,p);
			o.steps=v.acceptedTimeStepHistoryS.size();
			if(!v.succeeded||!o.error.empty()||inletRate.size()!=o.steps){o.error+=v.structuredError;return o;}
			const double area=v.cellWidthM*v.cellWidthM,volume=area*v.cellWidthM;
			for(std::size_t step=0u;step<o.steps;++step){
				const double dt=v.acceptedTimeStepHistoryS[step];
				o.inlet+=inletRate[step]*area*dt;o.boundaryOut+=outRate[step]*area*dt;
				o.gasGain+=(gasAfter[step]-gasBefore[step])*volume;o.bedLoss+=bedBefore[step]-bedAfter[step];
				o.scale+=std::fabs(outRate[step])*area*dt;
			}
			for(const float liquid:v.steam)o.maxLiquid=std::max(o.maxLiquid,static_cast<double>(liquid));
			o.ok=true;
			return o;
		};
		const Outcome hot=run("500",0.0,6u),cold=run("270",0.9,6u);
		for(const Outcome* o:{&hot,&cold})
			std::printf("V2 bed-only %s: %s, %llu steps, bed loss %.9e kg, inlet %.9e kg, gas gain %.9e kg, boundary out "
				"%.9e kg, max liquid %.6g, max water excess %.6g kg/m3\n",o==&hot?"500 K dry":"270 K rh 0.9",
				o->ok?"ok":o->error.c_str(),static_cast<unsigned long long>(o->steps),o->bedLoss,o->inlet,o->gasGain,
				o->boundaryOut,o->maxLiquid,o->maxVapourExcess);
		const double scale=std::max(hot.inlet,hot.scale);
		Check(hot.ok&&hot.steps==6u&&hot.inlet>0.0&&hot.maxVapourExcess>0.0&&
			std::fabs(hot.bedLoss-hot.inlet)<=1.0e-6*hot.inlet&&
			std::fabs(hot.gasGain-(hot.inlet-hot.boundaryOut))<=1.0e-5*scale,
			"bed-only V2 under a 500 K ambient: the bed boils, makes steam, and the bed ledgers close (bed loss = "
			"inlet water, 1x steam into the gas): "+hot.error);
		const double coldScale=std::max(1.0e-12,cold.scale);
		Check(cold.ok&&cold.steps==6u&&cold.inlet==0.0&&cold.bedLoss==0.0&&
			std::fabs(cold.gasGain+cold.boundaryOut)<=1.0e-5*coldScale,
			"bed-only V2 under cold humid air: the bed releases nothing and the gas water ledger closes: "+cold.error);
	}

	void Driver(const std::filesystem::path& root)
	{
		std::string error;
		FireRunPersistenceOptions p;
		p.cpuBackend=true;p.productionMetal=true;p.portedProductionTransport=true;
		p.manifoldV2=true;p.fuelId="methane";
		const double tier=4.0,pool=0.3,hrr=33.0;
		// The zero-step probe: the case is fire-case-v1 on the V1 record for both manifolds
		// (Phase 3a case binding); V2's references the V2 records its cache embeds.
		const SolverFrameValues probe=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,p);
		FireRunPersistenceOptions v1=p;v1.manifoldV2=false;
		const SolverFrameValues probeV1=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,v1);
		FireRunPersistenceOptions unnamed=p;unnamed.fuelId.clear();
		const SolverFrameValues probeUnnamed=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,unnamed);
		Check(probe.succeeded&&probeV1.succeeded&&probe.caseRecordId.size()==64u&&probe.caseRecordId!=probeV1.caseRecordId&&
			probe.dimensions==probeV1.dimensions&&Same(probe.cellWidthM,probeV1.cellWidthM)&&
			Same(probe.flowThroughTimeS,probeV1.flowThroughTimeS)&&Same(probe.statisticsStartS,probeV1.statisticsStartS)&&
			probeUnnamed.succeeded&&probeUnnamed.caseRecordId==probe.caseRecordId,
			"the V2 probe derives a fire-case-v1 case of V1's geometry referencing the V2 records (and an empty "
			"fuel id is methane): "+
			probe.structuredError+probeV1.structuredError+probeUnnamed.structuredError);
		// Steps end to end: Lane A's authority with Lane B's 6-flux, Lane C's transport.
		for(const double rh:{0.0,0.5,1.0}){
			FireRunPersistenceOptions q=p;q.ambientRelativeHumidity=rh;
			const SolverFrameValues r=RunFireMethaneDriver(2u,3u,0.0,1.0,1.0,tier,pool,hrr,q);
			std::printf("V2 3 steps rh %.2f: %s dt %.6g t %.6g Tmax %.3f\n",rh,r.succeeded?"ok":r.structuredError.c_str(),
				r.acceptedTimeStepS,r.simulatedTimeS,r.maximumTemperatureK);
			Check(r.succeeded&&r.acceptedTimeStepHistoryS.size()==3u&&r.steam.size()==
				probe.dimensions[0]*probe.dimensions[1]*probe.dimensions[2],
				"a V2 run takes three steps end to end (rh "+std::to_string(rh)+"): "+r.structuredError);
		}
		// Retryable rejections halve trialStep (17 attempts, then a refusal with a reason).
		{
			RadiationStub stub;stub.retry=true;const FireRunTestHooks hooks=stub.Hooks();
			FireRunPersistenceOptions q=p;q.testHooks=&hooks;
			const SolverFrameValues r=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,q);
			Check(r.structuredError=="solver_failure:V2 substep did not converge after 16 halvings"&&stub.calls==17u,
				"a retryable rejection halves trialStep 16 times before refusing: "+r.structuredError+
				" ("+std::to_string(stub.calls)+" attempts)");
		}
		// V1 hooks are refused with V2.
		{
			FireRunTestHooks hooks;hooks.injectSolverFailure=true;
			FireRunPersistenceOptions q=p;q.testHooks=&hooks;
			Check(RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,q).structuredError=="manifold_v2_scope_conflict",
				"V1 test hooks are refused with V2");
		}
		// Scope: V2 + Metal (runs when Metal is available, fails closed otherwise), ambient_rh on V1,
		// the wet companion, a diagnostic.
		{
			FireRunPersistenceOptions metal=p;metal.cpuBackend=false;
			FireProductionComputeCapability cap;
			QueryFireProductionComputeCapability(cap);
			const SolverFrameValues mr=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,metal);
			if(cap.available){
				Check(mr.succeeded,"a V2 step on Metal succeeds when Metal is available: "+mr.structuredError);
			}else{
				Check(mr.structuredError.rfind("manifold_v2_path_refused:",0)==0,
					"a V2 step on Metal fails closed when Metal is unavailable");
			}
		}
		FireRunPersistenceOptions humidV1=v1;humidV1.ambientRelativeHumidity=0.5;
		Check(RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,humidV1).structuredError=="ambient_rh_requires_manifold_v2",
			"ambient_rh on the V1 driver is refused");
		FireCouplingBridge wet;wet.wetCompanionEnabled=true;
		FireRunPersistenceOptions companion=p;companion.coupling=&wet;
		Check(RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,companion).structuredError.rfind(
			"manifold_v2_wet_companion_conflict:",0)==0,"the V1 wet companion is refused with V2");
		FireRunPersistenceOptions diagnostic=p;diagnostic.projectedHeunCostDiagnostic=true;
		Check(RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,diagnostic).structuredError=="manifold_v2_scope_conflict",
			"historical diagnostics are refused with V2");
		// char_bed with v2: bedOnly=true takes the bed-only V2 path (no pilot step cap);
		// bedOnly=false (default) runs the 2D char bed beside the active burner & pilot via
		// merged bottom inlets (pilot step cap active, burning + bed water inventory tracked).
		{
			const SolverFrameValues burner=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,p);
			FireCouplingBridge bed;bed.charBedConfig.enabled=true;bed.charBedConfig.bedOnly=true;
			bed.charBedConfig.initialWaterKGPerM2=0.2;
			FireRunPersistenceOptions charBed=p;charBed.coupling=&bed;
			const SolverFrameValues bedOnly=RunFireMethaneDriver(2u,2u,0.0,1.0,1.0,tier,pool,hrr,charBed);
			std::printf("V2 bed-only first step %.9g s, burner (pilot-capped) first step %.9g s\n",
				bedOnly.acceptedTimeStepHistoryS.empty()?0.0:bedOnly.acceptedTimeStepHistoryS[0],burner.acceptedTimeStepS);
			Check(bedOnly.succeeded&&burner.succeeded&&bedOnly.bedWaterMassKGPerM2.size()==probe.dimensions[0]*probe.dimensions[1]&&
				bedOnly.acceptedTimeStepHistoryS.size()==2u&&bedOnly.acceptedTimeStepHistoryS[0]>burner.acceptedTimeStepS,
				"char_bed with bedOnly runs the bed-only V2 path without the pilot step cap: "+bedOnly.structuredError+
				burner.structuredError);

			// Merged V2 char bed beside active burner (both CPU and Metal when available):
			FireCouplingBridge mergedBed;mergedBed.charBedConfig.enabled=true;mergedBed.charBedConfig.bedOnly=false;
			mergedBed.charBedConfig.initialTemperatureK=373.15;mergedBed.charBedConfig.initialWaterKGPerM2=0.2;
			FireRunPersistenceOptions mergedOpts=p;mergedOpts.coupling=&mergedBed;
			const SolverFrameValues mergedCPU=RunFireMethaneDriver(2u,3u,0.0,1.0,1.0,tier,pool,hrr,mergedOpts);
			Check(mergedCPU.succeeded&&mergedCPU.bedWaterMassKGPerM2.size()==probe.dimensions[0]*probe.dimensions[1]&&
				mergedCPU.acceptedTimeStepHistoryS.size()==3u&&
				mergedCPU.acceptedTimeStepHistoryS[0]<=burner.acceptedTimeStepS*(1.0+1.0e-6)&&
				mergedCPU.maximumTemperatureK>310.0,
				"char_bed beside active V2 burner runs with pilot step cap and heats gas (CPU): "+mergedCPU.structuredError);
			FireProductionComputeCapability cap;
			QueryFireProductionComputeCapability(cap);
			if(cap.available){
				FireRunPersistenceOptions mergedMetOpts=mergedOpts;mergedMetOpts.cpuBackend=false;
				const SolverFrameValues mergedMet=RunFireMethaneDriver(2u,3u,0.0,1.0,1.0,tier,pool,hrr,mergedMetOpts);
				Check(mergedMet.succeeded&&mergedMet.bedWaterMassKGPerM2.size()==probe.dimensions[0]*probe.dimensions[1]&&
					std::fabs(mergedMet.maximumTemperatureK-mergedCPU.maximumTemperatureK)<=1.0e-2*mergedCPU.maximumTemperatureK,
					"char_bed beside active V2 burner runs and matches CPU on Metal: "+mergedMet.structuredError);
			}

			// Event-aligned binary32 stepping: multi-frame 16 fps run must never take a microscopic
			// < 1e-6 s sliver step or restart its step limiter from a tiny sliver after a frame cut.
			{
				FireRunPersistenceOptions framed=p;
				framed.temporalSnapshotCadenceS=0.0625;
				framed.windowEndTimeS=0.125;
				const SolverFrameValues fRun=RunFireMethaneDriver(4u,0u,0.125,1.0,16.0,tier,pool,hrr,framed);
				double minDt=1.0e30;
				for(const double dt:fRun.acceptedTimeStepHistoryS)minDt=std::min(minDt,dt);
				Check(fRun.succeeded&&fRun.simulatedTimeS>=0.125&&!fRun.acceptedTimeStepHistoryS.empty()&&
					minDt>=1.0e-4&&fRun.acceptedTimeStepHistoryS.size()<=40u,
					"V2 16 fps framed run has zero <1e-4 s sliver steps and no post-frame limiter restart (steps="+
					std::to_string(fRun.acceptedTimeStepHistoryS.size())+", minDt="+std::to_string(minDt)+"): "+
					fRun.structuredError);
			}

			bed.charBedConfig.isothermalInit=true;bed.charBedConfig.initialTemperatureK=330.0;
			const SolverFrameValues refused=RunFireMethaneDriver(2u,2u,0.0,1.0,1.0,tier,pool,hrr,charBed);
			Check(refused.structuredError.rfind("manifold_v2_isothermal_start_refused:",0)==0,
				"the V1 isothermal bed start is refused with v2: "+refused.structuredError);
		}
		// The ambient temperature (ambient_temperature_k): the record's 300 K stated keeps the
		// default case; another temperature is a V2 case of its own (authored in the case
		// record); the V1 driver refuses it (its case keeps the record's ambient); one strict
		// parser refuses unparsable text on both paths; a case cannot author the reference.
		{
			FireRunPersistenceOptions stated=p;stated.config.Set(FireRunSetting::AmbientTemperatureK,"300");
			FireRunPersistenceOptions cold=p;cold.config.Set(FireRunSetting::AmbientTemperatureK,"270");
			FireRunPersistenceOptions coldV1=v1;coldV1.config.Set(FireRunSetting::AmbientTemperatureK,"270");
			FireRunPersistenceOptions hot=p;hot.config.Set(FireRunSetting::AmbientTemperatureK,"600");
			FireRunPersistenceOptions junk=p;junk.config.Set(FireRunSetting::AmbientTemperatureK,"270K");
			FireRunPersistenceOptions junkV1=v1;junkV1.config.Set(FireRunSetting::AmbientTemperatureK,"300x");
			const SolverFrameValues a=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,stated);
			const SolverFrameValues b=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,cold);
			const SolverFrameValues c=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,coldV1);
			const SolverFrameValues d=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,hot);
			const SolverFrameValues e=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,junk);
			const SolverFrameValues f=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,junkV1);
			Check(a.succeeded&&a.caseRecordId==probe.caseRecordId&&b.succeeded&&b.caseRecordId.size()==64u&&
				b.caseRecordId!=probe.caseRecordId&&b.dimensions==probe.dimensions&&
				std::fabs(b.maximumTemperatureK-270.0)<1.0e-3&&
				c.structuredError=="ambient_temperature_requires_manifold_v2"&&
				d.structuredError.find("ambient_temperature_K must lie in [250, 500] K")!=std::string::npos&&
				e.structuredError.find("the ambient temperature setting is unparsable")!=std::string::npos&&
				f.structuredError=="ambient_temperature_unparsable",
				"ambient T: 300 K keeps the default case, 270 K is its own V2 case at 270 K, V1, 600 K and unparsable "
				"text are refused: "+a.structuredError+b.structuredError+" | "+c.structuredError+" | "+d.structuredError+
				" | "+e.structuredError+" | "+f.structuredError);
			FireCase::AuthoredV1 authored;
			const FireSimulationMethaneRecord& caseFuel=FireSimulationMethaneRecord::PhysicalV1();
			authored.fuelRecordId=caseFuel.RecordId();authored.poolDiameterM=0.03;authored.heatReleaseRateKW=0.10;
			authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};authored.durationS=1.0;authored.quality="draft";
			authored.seed=1234;authored.outputFramesPerS=4.0;
			authored.hasAmbientTemperatureK=true;authored.ambientTemperatureK=caseFuel.ReferenceTemperatureK();
			FireCase::RecordV1 record;std::string caseError;
			const bool reference=FireCase::BuildMethaneV1(authored,caseFuel,{caseFuel.RecordId()},record,caseError);
			authored.ambientTemperatureK=280.0;std::string coldError;
			const bool authoredCold=FireCase::BuildMethaneV1(authored,caseFuel,{caseFuel.RecordId()},record,coldError)&&
				record.derived.pilotAmbientTemperatureK==280.0;
			Check(!reference&&caseError.find("stated by leaving it out")!=std::string::npos&&authoredCold,
				"a case authoring the reference ambient is refused; 280 K is the pilot's ambient: "+caseError+coldError);
		}
		// Starts at the V2 bracket's floor: 250 K and 250.25 K ambients (dry and rh 0.5) step (the
		// binary32 inversion no longer snaps (250, ~250.7] K to 250 K, which failed the 6-flux
		// start-state check); 249 K is refused by the case.
		{
			for(const char* t:{"250","250.25"})for(const double rh:{0.0,0.5}){
				FireRunPersistenceOptions floor=p;floor.config.Set(FireRunSetting::AmbientTemperatureK,t);
				floor.ambientRelativeHumidity=rh;
				const SolverFrameValues r=RunFireMethaneDriver(2u,2u,0.0,1.0,1.0,tier,pool,hrr,floor);
				Check(r.succeeded&&r.acceptedTimeStepHistoryS.size()==2u,std::string("a ")+t+" K ambient (rh "+
					std::to_string(rh)+") starts and steps: "+r.structuredError);
			}
			FireRunPersistenceOptions below=p;below.config.Set(FireRunSetting::AmbientTemperatureK,"249");
			const SolverFrameValues refused=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,below);
			Check(refused.structuredError.find("[250, 500] K")!=std::string::npos,"249 K is refused: "+refused.structuredError);
		}
		// Cells cooling through ~250.5 K: a 251 K dry ambient under a uniform enthalpy sink (the
		// interphase port, -18 kW/m3) for four steps; the coldest cell passes below 250.5 K and
		// the run keeps stepping (the snapped inversion failed the 6-flux hard there).
		{
			const std::size_t cells=probe.dimensions[0]*probe.dimensions[1]*probe.dimensions[2];
			FireCouplingBridge sink;
			FireSim::FireWetInterphaseInput& in=sink.interphase;
			in.dimensions={{probe.dimensions[0],probe.dimensions[1],probe.dimensions[2]}};in.cellWidthM=probe.cellWidthM;
			in.active=true;in.enthalpyRateWPerM3.assign(cells,-1.8e4);in.massRateFuelKGPerM3S.assign(cells,0.0);
			in.massRateH2OKGPerM3S.assign(cells,0.0);
			for(auto& m:in.momentumRateKGPerM2S2)m.assign(cells,0.0);
			in.sprayKappaAbsPerM.assign(cells,0.0);in.sprayRadEmitWPerM3.assign(cells,0.0);in.sprayRadNetRateWPerM3.assign(cells,0.0);
			FireRunPersistenceOptions cooling=p;cooling.config.Set(FireRunSetting::AmbientTemperatureK,"251");
			cooling.coupling=&sink;
			double coldest=1.0e9;
			FireRunTestHooks hooks;
			hooks.v2SubstepObserver=[&](const FireRunV2CheckpointState&,const FireRunV2SubstepResult& r){
				for(const double t:r.next.temperatureK)coldest=std::min(coldest,t);};
			cooling.testHooks=&hooks;
			const SolverFrameValues r=RunFireMethaneDriver(2u,4u,0.0,1.0,1.0,tier,pool,hrr,cooling);
			std::printf("V2 cooling through 250.5 K: %s, %zu steps, coldest %.4f K\n",r.succeeded?"ok":r.structuredError.c_str(),
				r.acceptedTimeStepHistoryS.size(),coldest);
			Check(r.succeeded&&r.acceptedTimeStepHistoryS.size()==4u&&coldest<250.5&&coldest>=250.0,
				"cells cooling through 250.5 K keep stepping: "+r.structuredError);
		}

		// S1: the medium_state port's radiation_G is the 6-flux's G_c^real: 4 sigma T_amb^4 before
		// the first sweep (a 270 K case), then the accepted sweep's incident radiation.
		{
			FireRunPersistenceOptions q=p;q.config.Set(FireRunSetting::AmbientTemperatureK,"270");
			FireCouplingBridge bridge;q.coupling=&bridge;
			q.temporalSnapshotDirectory=root/"g_frames";q.temporalSnapshotCadenceS=10.0;
			q.hasTemporalFrameOrigin=true;q.temporalFrameOriginS=0.0;
			std::vector<float> initialG;std::vector<double> sweptG;
			q.acceptedStepRendezvous=[&](const FireRunStepRendezvous& step)->bool{
				if(step.acceptedSteps==0u)initialG=bridge.mediumState.radiationG;return true;};
			FireRunTestHooks hooks;
			hooks.v2SubstepObserver=[&](const FireRunV2CheckpointState&,const FireRunV2SubstepResult& r){
				sweptG=r.authority.incidentRadiationWPerM2;};
			q.testHooks=&hooks;
			const SolverFrameValues r=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,q);
			const float ambientG=static_cast<float>(4.0*5.670374419e-8*270.0*270.0*270.0*270.0);
			bool initial=!initialG.empty(),swept=!sweptG.empty()&&bridge.mediumState.radiationG.size()==sweptG.size();
			for(const float g:initialG)initial=initial&&g==ambientG;
			bool differs=false;
			for(std::size_t c=0u;swept&&c<sweptG.size();++c){
				const float g=static_cast<float>(sweptG[c]);
				swept=swept&&bridge.mediumState.radiationG[c]==(g==0.0f?0.0f:g);
				const double t=bridge.mediumState.temperatureK[c];
				differs=differs||std::fabs(sweptG[c]-4.0*5.670374419e-8*t*t*t*t)>1.0e-3*sweptG[c];
			}
			Check(r.succeeded&&initial&&swept&&differs,
				"medium_state radiation_G is 4 sigma T_amb^4 before the first sweep and the 6-flux G after it (not the "
				"local 4 sigma T^4): "+r.structuredError);
		}

		// Stop/resume byte identity: a run stopped after 2 steps (its rendezvous checkpoint) and
		// resumed to step 4 ends with the uninterrupted run's state byte for byte (the V2
		// section, the MAC fields and the accepted timeline).
		{
			auto runTo=[&](const std::filesystem::path* resumeFrom,const std::filesystem::path& saveAt2,
				RISECBOR64::Bytes& final)->std::string{
				FireRunPersistenceOptions q=p;q.ambientRelativeHumidity=0.5;
				q.acceptedStepRendezvous=[&](const FireRunStepRendezvous& step)->bool{
					if(!step.checkpoint)return true;
					RISECBOR64::Bytes bytes;std::string e;
					if(!(*step.checkpoint)(bytes,e))return false;
					if(step.acceptedSteps==2u&&!saveAt2.empty()){
						std::ofstream out(saveAt2,std::ios::binary|std::ios::trunc);
						out.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
					}
					if(step.acceptedSteps==4u)final=bytes;
					return true;
				};
				if(resumeFrom){q.generalResume=true;q.generalResumeCheckpointPath=*resumeFrom;
					q.restoreValues=[](SolverFrameValues&,std::string&){return true;};}
				const SolverFrameValues r=RunFireMethaneDriver(2u,4u,0.0,1.0,1.0,tier,pool,hrr,q);
				return r.succeeded?std::string():r.structuredError;
			};
			const std::filesystem::path at2=root/"stop_at_2.checkpoint";
			RISECBOR64::Bytes straight,resumed,ignored;
			const std::string first=runTo(nullptr,at2,straight);
			const std::string second=first.empty()?runTo(&at2,std::filesystem::path(),resumed):first;
			auto state=[&](const RISECBOR64::Bytes& file,RISECBOR64::Bytes& section,FireRunV2Checkpoint& c)->bool{
				const std::filesystem::path path=root/"compare.checkpoint";
				{std::ofstream out(path,std::ios::binary|std::ios::trunc);
					out.write(reinterpret_cast<const char*>(file.data()),static_cast<std::streamsize>(file.size()));}
				std::string e;
				if(!LoadFireRunV2Checkpoint(path,c,e))return false;
				CheckpointWriter writer(section);
				return WriteFireRunV2CheckpointState(writer,c.v2);
			};
			RISECBOR64::Bytes sectionA,sectionB;FireRunV2Checkpoint a,b;
			const bool loaded=first.empty()&&second.empty()&&state(straight,sectionA,a)&&state(resumed,sectionB,b);
			bool same=loaded&&sectionA==sectionB&&a.run.acceptedSteps==4u&&b.run.acceptedSteps==4u&&
				a.run.values.acceptedTimeStepHistoryS==b.run.values.acceptedTimeStepHistoryS&&
				Same(a.run.simulationTimeS,b.run.simulationTimeS)&&a.binding.SameAs(b.binding);
			for(unsigned int axis=0u;same&&axis<3u;++axis)
				same=a.run.momentum.component[axis]==b.run.momentum.component[axis]&&
					a.run.velocity.component[axis]==b.run.velocity.component[axis];
			Check(same,"a V2 run stopped at step 2 and resumed ends byte-identical to the uninterrupted run at step 4: "+
				first+second);
		}
		// General resume from a version-16 checkpoint: the run binding (ambient_rh, ambient T,
		// bed, V2 record) and the state are checked, as V1 checks its own.
		{
			const FireSimulationMethaneRecord& v2=FireSimulationMethaneRecord::PhysicalMethaneV2();
			FireRunStateV2 humid;
			Check(BuildFireRunAmbientV2(v2,v2.ReferenceTemperatureK(),0.5,humid,&error),"resume ambient: "+error);
			std::array<double,11> represented{};
			for(std::size_t c=0u;c<11u;++c)represented[c]=static_cast<double>(static_cast<float>(humid.state[c]));
			double t=0.0,pr=0.0;
			FireSim::InvertAcceptedConservativeStateV2(v2,represented.data(),11u,250.0,5000.0,
				FireStateProducerPrecision::Binary32,t,pr,&error);
			PeriodicMACShape shape;shape.nx=probe.dimensions[0];shape.ny=probe.dimensions[1];shape.nz=probe.dimensions[2];
			shape.cellWidthM=probe.cellWidthM;
			const std::size_t cells=shape.CellCount();
			RISECBOR64::Bytes build;std::string buildId;
			Implementation::CurrentRendererBuildIdentity(build,buildId);
			FireRunV2Checkpoint c;
			c.run.caseRecordId=probe.caseRecordId;c.run.producerBuildId=buildId;
			c.run.dimensions=probe.dimensions;c.run.cellWidthM=probe.cellWidthM;
			for(unsigned int axis=0u;axis<3u;++axis){
				c.run.momentum.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
				c.run.velocity.component[axis].assign(OpenMACFaceCount3D(shape,axis),0.0);
			}
			c.run.centerlineTemperatureIntegral.assign(shape.nz,0.0);c.run.centerlineVelocityIntegral.assign(shape.nz,0.0);
			c.run.planeHeatReleaseIntegral.assign(shape.nz,0.0);
			c.run.values.statisticsStartS=probe.statisticsStartS;
			c.run.values.acceptedTimeStepHistoryS={1.0e-3};c.run.simulationTimeS=1.0e-3;
			c.run.previousStepS=1.0e-3;c.run.lastAcceptedStepS=1.0e-3;c.run.acceptedSteps=1u;
			c.binding.fuelRecordIdV2=v2.RecordId();c.binding.ambientTemperatureK=v2.ReferenceTemperatureK();
			c.binding.ambientRelativeHumidity=0.5;
			c.v2.conservativeV2.resize(11u*cells);
			for(std::size_t k=0u;k<11u;++k)
				std::fill(c.v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>(k*cells),
					c.v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>((k+1u)*cells),represented[k]);
			c.v2.temperatureK.assign(cells,t);
			auto resume=[&](const FireRunV2Checkpoint& checkpoint,const double rh){
				const std::filesystem::path path=root/"resume.checkpoint";
				std::string saveError;
				if(!SaveFireRunV2Checkpoint(path,checkpoint,saveError))return "save failed: "+saveError;
				FireRunPersistenceOptions q=p;q.ambientRelativeHumidity=rh;
				q.generalResume=true;q.generalResumeCheckpointPath=path;
				q.restoreValues=[](SolverFrameValues&,std::string&){return true;};
				return RunFireMethaneDriver(2u,2u,0.0,1.0,1.0,tier,pool,hrr,q).structuredError;
			};
			const std::string good=resume(c,0.5);
			Check(good.empty(),"a matching V2 checkpoint resumes and steps on: "+good);
			const std::string dry=resume(c,0.0);
			Check(dry.find("run binding")!=std::string::npos,"an rh 0.5 checkpoint does not resume as rh 0: "+dry);
			FireRunV2Checkpoint bad=c;bad.binding.ambientTemperatureK=310.0;
			Check(resume(bad,0.5).find("run binding")!=std::string::npos,"another ambient temperature is refused");
			bad=c;bad.v2.temperatureK[3]=std::nextafter(t,1000.0);
			Check(resume(bad,0.5).find("temperature is not its tuple's inversion")!=std::string::npos,
				"a stored temperature that is not the tuple's inversion is refused");
			bad=c;bad.v2.producerPrecision=FireStateProducerPrecision::Binary64;
			Check(resume(bad,0.5).find("binary32")!=std::string::npos,"a binary64 V2 checkpoint is refused");
			bad=c;bad.run.planeHeatReleaseIntegral.push_back(0.0);
			Check(resume(bad,0.5).find("centerline")!=std::string::npos,"centerline statistics off the grid are refused");
			bad=c;bad.run.caseRecordId=std::string(64,'f');
			Check(resume(bad,0.5).find("not this case")!=std::string::npos,"another case is refused");
			// ambient_temperature_k: a 270 K run binds 270 K.  Its own checkpoint resumes; the same
			// state bound to the 300 K ambient is refused by the run binding (the case alone would
			// not tell them apart here: both name the 270 K case).
			{
				FireRunPersistenceOptions coldP=p;coldP.config.Set(FireRunSetting::AmbientTemperatureK,"270");
				const SolverFrameValues coldProbe=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,coldP);
				FireRunStateV2 coldHumid;
				Check(BuildFireRunAmbientV2(v2,270.0,0.5,coldHumid,&error),"cold resume ambient: "+error);
				std::array<double,11> coldRepresented{};
				for(std::size_t k=0u;k<11u;++k)coldRepresented[k]=static_cast<double>(static_cast<float>(coldHumid.state[k]));
				double tc=0.0,prc=0.0;
				FireSim::InvertAcceptedConservativeStateV2(v2,coldRepresented.data(),11u,250.0,5000.0,
					FireStateProducerPrecision::Binary32,tc,prc,&error);
				FireRunV2Checkpoint cold=c;
				cold.run.caseRecordId=coldProbe.caseRecordId;cold.binding.ambientTemperatureK=270.0;
				for(std::size_t k=0u;k<11u;++k)
					std::fill(cold.v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>(k*cells),
						cold.v2.conservativeV2.begin()+static_cast<std::ptrdiff_t>((k+1u)*cells),coldRepresented[k]);
				cold.v2.temperatureK.assign(cells,tc);
				auto resumeCold=[&](const FireRunV2Checkpoint& checkpoint)->std::string{
					const std::filesystem::path path=root/"resume_cold.checkpoint";
					std::string saveError;
					if(!SaveFireRunV2Checkpoint(path,checkpoint,saveError))return "save failed: "+saveError;
					FireRunPersistenceOptions q=coldP;q.ambientRelativeHumidity=0.5;
					q.generalResume=true;q.generalResumeCheckpointPath=path;
					q.restoreValues=[](SolverFrameValues&,std::string&){return true;};
					return RunFireMethaneDriver(2u,2u,0.0,1.0,1.0,tier,pool,hrr,q).structuredError;
				};
				const std::string coldGood=resumeCold(cold);
				FireRunV2Checkpoint warmBinding=cold;warmBinding.binding.ambientTemperatureK=v2.ReferenceTemperatureK();
				const std::string coldBad=resumeCold(warmBinding);
				Check(coldProbe.succeeded&&coldGood.empty()&&coldBad.find("run binding")!=std::string::npos,
					"a 270 K run resumes its own checkpoint and refuses one bound to the 300 K ambient: "+
					coldProbe.structuredError+coldGood+" | "+coldBad);
			}
		}
	}

	// The staggered interphase carry against Lane A's real authority: a withdrawal beyond
	// alpha_sub rho_v is clipped; requested - admitted is carried into the next substep and
	// nothing leaks (sum admitted + final carry = sum of port increments, component by component).
	void InterphaseCarryLedger()
	{
		std::string error;
		const FireSimulationMethaneRecord& v2=FireSimulationMethaneRecord::PhysicalMethaneV2();
		FireCase::AuthoredV1 authored;
		authored.poolDiameterM=0.03;authored.heatReleaseRateKW=0.10;authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
		authored.durationS=1.0;authored.quality="draft";authored.seed=1234;authored.outputFramesPerS=4.0;
		const FireSimulationMethaneRecord& caseFuel=FireSimulationMethaneRecord::PhysicalV1();
		authored.fuelRecordId=caseFuel.RecordId();
		FireCase::RecordV1 record;
		FireManifoldDescriptor manifold;
		Check(FireCase::BuildMethaneV1(authored,caseFuel,{caseFuel.RecordId()},record,error)&&
			FireManifoldDescriptor::Build(v2,FireSimulationTransportRecord::ForFuel(v2),manifold,&error),
			"carry ledger case and descriptor: "+error);
		const std::size_t cells=64u,target=21u;
		FireRunStateV2 humid;BuildFireRunAmbientV2(v2,300.0,0.5,humid,&error);
		RISE::FireProductionFrozenMethaneSourceRequest request;
		request.shape.nx=request.shape.ny=request.shape.nz=4;request.shape.cellWidthM=0.01f;
		request.timeStepS=1.0e-4f;request.attemptIdentity=7u;request.caseRecordEnvelope=record.envelopeBytes;
		request.pilotCommandMask.assign(cells,0u);request.mixingTimeS.assign(cells,1.0e-3);request.workerCount=1u;
		FireSim::FireSourceAuthorityV2Inputs inputs;
		inputs.manifold=&manifold;inputs.saturationTimeScaleS=1.0e-2;
		inputs.beginningConservativeValues.assign(11u*cells,0.0f);inputs.macroStepGasDensityKGPerM3.assign(cells,0.0);
		for(std::size_t cell=0u;cell<cells;++cell){
			double gas=0.0;
			for(std::size_t k=0u;k<11u;++k){const float v=static_cast<float>(humid.state[k]);
				inputs.beginningConservativeValues[k*cells+cell]=v;if(k>=2u&&k<8u)gas+=v;}
			inputs.macroStepGasDensityKGPerM3[cell]=gas;
		}
		for(unsigned int axis=0u;axis<3u;++axis)inputs.cellVelocityMPerS[axis].assign(cells,0.0f);
		// Port increments per substep: withdraw 0.9 rho_v from one cell (with its vapour enthalpy).
		const double rv=static_cast<double>(static_cast<float>(humid.state[6]));
		double hv=0.0;v2.SensibleEnthalpyBySpeciesOrderJPerKG(4u,300.0,hv,&error);
		std::vector<double> ports(11u*cells,0.0);
		ports[6u*cells+target]=-0.9*rv;ports[1u*cells+target]=-0.9*rv;ports[10u*cells+target]=-0.9*rv*hv;
		std::vector<double> carry,appliedSum(11u*cells,0.0),portSum(11u*cells,0.0);
		bool ok=true,clipSeen=false,carryMatchesClip=true;
		for(unsigned int substep=0u;substep<3u&&ok;++substep){
			inputs.interphaseDelta=ports;
			ok=AddFireRunV2InterphaseCarry(carry,cells,inputs.interphaseDelta,&error);
			const std::vector<double> requested=inputs.interphaseDelta;
			FireSim::FireSourceAuthorityV2Result result;
			ok=ok&&FireSim::BuildCanonicalSourceAuthorityV2(request,inputs,result,&error)&&
				result.interphaseAppliedDelta.size()==11u*cells;
			if(!ok)break;
			ok=NextFireRunV2InterphaseCarry(requested,result.interphaseAppliedDelta,cells,carry,&error);
			for(std::size_t i=0u;i<ports.size();++i){appliedSum[i]+=result.interphaseAppliedDelta[i];portSum[i]+=ports[i];}
			const double clip=result.interphaseMassClipKGPerM3[target];
			clipSeen=clipSeen||clip>0.0;
			// Independent of the carry arithmetic: the H2O carry is minus Lane A's own clip.
			const double h2oCarry=carry.empty()?0.0:carry[6u*cells+target];
			carryMatchesClip=carryMatchesClip&&std::fabs(h2oCarry+clip)<=1.0e-15*rv;
		}
		Check(ok&&clipSeen&&!carry.empty()&&carryMatchesClip,
			"the authority clips the withdrawal and the H2O carry is minus its clip: "+error);
		// B1: the veto follows the policy.  The same clipped withdrawal under the staggered
		// policy (the default) is banked without a veto; under the implicit policy it vetoes.
		{
			FireSim::FireSourceAuthorityV2Inputs policy=inputs;
			policy.interphaseDelta=ports;
			FireSim::FireSourceAuthorityV2Result staggered,implicit;
			policy.staggeredPolicy=true;
			const bool a=FireSim::BuildCanonicalSourceAuthorityV2(request,policy,staggered,&error);
			policy.staggeredPolicy=false;
			const bool b=FireSim::BuildCanonicalSourceAuthorityV2(request,policy,implicit,&error);
			Check(a&&b&&staggered.interphaseMassClipKGPerM3[target]>0.0&&!staggered.couplingVeto&&
				implicit.interphaseMassClipKGPerM3[target]>0.0&&implicit.couplingVeto,
				"a clipped withdrawal vetoes only under the implicit policy (staggered banks it): "+error);
		}
		// B2: the interphase momentum and the momentum carry.  The gas moves at u_c; the
		// parcels' exchange is m_dot u_p plus a drag.  The authority publishes (exchange + clipped
		// mass u_c)/dt on the faces (the clipped withdrawal's momentum stays in the gas) and
		// carries (requested - admitted) u_c.
		{
			FireSim::FireSourceAuthorityV2Inputs moving=inputs;
			moving.interphaseDelta=ports;
			const float uc=0.75f;
			moving.cellVelocityMPerS[0].assign(cells,uc);
			for(auto& axis:moving.interphaseMomentumKGPerM2S)axis.assign(cells,0.0);
			const double requested=-0.9*rv,drag=2.0e-6;
			moving.interphaseMomentumKGPerM2S[0][target]=requested*1.5+drag;   // u_p = 1.5 m/s
			FireSim::FireSourceAuthorityV2Result result;
			const bool built=FireSim::BuildCanonicalSourceAuthorityV2(request,moving,result,&error);
			const double dt=static_cast<double>(request.timeStepS);
			const double clip=built?result.interphaseMassClipKGPerM3[target]:0.0;
			const double admitted=requested+clip;
			// Independent of the restriction: an interior x face's rate is the mean of its two
			// cells' rates (cell 21 = (1,1,1) on the 4^3 grid; its lower x face is (1,1,1)).
			const double cellRate=(requested*1.5+drag+clip*uc)/dt;
			const std::size_t lowerFace=(1u*4u+1u)*5u+1u,upperFace=lowerFace+1u;
			const bool faces=built&&result.externalMomentumRateKGPerM2S2[0].size()==5u*4u*4u&&
				std::fabs(result.externalMomentumRateKGPerM2S2[0][lowerFace]-0.5*cellRate)<=1.0e-6*std::fabs(cellRate)&&
				std::fabs(result.externalMomentumRateKGPerM2S2[0][upperFace]-0.5*cellRate)<=1.0e-6*std::fabs(cellRate);
			const bool carry=built&&result.interphaseMomentumCarryKGPerM2S[0].size()==cells&&
				std::fabs(result.interphaseMomentumCarryKGPerM2S[0][target]-(requested-admitted)*uc)<=
					1.0e-12*std::fabs(requested*uc)&&clip>0.0;
			Check(faces&&carry,"the faces carry the exchange plus the clipped mass at u_c, and (requested - admitted) u_c "
				"is carried: "+error);
		}
		double worst=0.0;
		for(std::size_t i=0u;i<portSum.size()&&!carry.empty();++i){
			const double scale=std::max(1.0e-30,std::fabs(portSum[i]));
			worst=std::max(worst,std::fabs(appliedSum[i]+carry[i]-portSum[i])/scale);
		}
		Check(ok&&worst<=1.0e-14,"no interphase mass or enthalpy leaks: admitted + carry = requested ports "
			"(worst relative "+std::to_string(worst)+")");
		// A substep with no ports and no carry leaves no carry.
		std::vector<double> none;
		Check(NextFireRunV2InterphaseCarry({},{},cells,none,&error)&&none.empty()&&
			NextFireRunV2InterphaseCarry(ports,ports,cells,none,&error)&&none.empty(),
			"a fully admitted (or absent) increment clears the carry");
		// S3: a large served spray rate (the spray takes far more radiation than reaches it) cools
		// one cell by dt q = 45 kJ/m^3: inside the [T_min,adm, T_max] bracket (about 58 kJ/m^3 of
		// headroom) but beyond the alpha_sub cone (about half of it).  With the cone headroom passed
		// to the 6-flux, the spray sync clips at the cone: staggered carries the clip, implicit
		// vetoes; the substep is accepted either way (no halving).
		{
			std::vector<double> served(cells,0.0);
			served[target]=45.0e3/static_cast<double>(request.timeStepS);
			FireSim::FireSixFluxRadiationV2Input radiation;
			radiation.ambientTemperatureK=300.0;
			for(auto& side:radiation.boundary)side=FireSim::FireSixFluxBoundaryV2::Wall;
			radiation.sprayRadNetRateWPerM3=&served;
			FireSim::FireSourceAuthorityV2Inputs spray=inputs;
			spray.interphaseDelta.clear();spray.radiation=&radiation;
			FireSim::FireSourceAuthorityV2Result staggered,implicit;
			radiation.staggeredPolicy=true;spray.staggeredPolicy=true;
			std::string e1,e2;
			const bool a=FireSim::BuildCanonicalSourceAuthorityV2(request,spray,staggered,&e1);
			radiation.staggeredPolicy=false;spray.staggeredPolicy=false;
			const bool b=FireSim::BuildCanonicalSourceAuthorityV2(request,spray,implicit,&e2);
			const double carry=a&&staggered.radSyncCarryJPerM3.size()==cells?staggered.radSyncCarryJPerM3[target]:0.0;
			std::printf("spray sync at the cone: staggered %s carry %.6g J/m^3 veto %d; implicit %s veto %d\n",
				a?"accepted":e1.c_str(),carry,staggered.couplingVeto?1:0,b?"accepted":e2.c_str(),implicit.couplingVeto?1:0);
			Check(a&&!staggered.couplingVeto&&carry<-1.0e3,
				"staggered: a large served spray clips at the alpha_sub cone and carries the rest (no halving, no veto): "+e1);
			Check(b&&implicit.couplingVeto&&(implicit.radSyncCarryJPerM3.empty()||implicit.radSyncCarryJPerM3[target]==0.0),
				"implicit: the same spray clip vetoes (no halving, no carry): "+e2);
		}
		std::vector<double> requestedAddition(11u*cells,0.0),admittedMore(11u*cells,0.0);
		admittedMore[6u*cells]=1.0;
		Check(!NextFireRunV2InterphaseCarry(requestedAddition,admittedMore,cells,none,&error),
			"an admission beyond the request is refused");
	}
}

int main(int argc,char** argv)
{
	const std::filesystem::path root=ScratchRunDir("FireRunV2Test_","checkpoints");
	std::error_code ec;std::filesystem::create_directories(root,ec);
	setvbuf(stdout,nullptr,_IOLBF,0);
	const std::string only=argc==3&&std::strcmp(argv[1],"--only")==0?argv[2]:"";
	if(only.empty()){
		CheckpointCodec(root);
		SaturationPressure();
		HumidAmbient();
		SmallPieces();
		InterphaseCarryLedger();
		Driver(root);
	}
	if(only.empty()||only=="reaction")ReactionChannel(root);
	if(only.empty()||only=="bed")BedOnlyAmbient();
	std::filesystem::remove_all(ScratchTestRoot("FireRunV2Test_"),ec);
	if(failures){std::printf("FireRunV2Test: %d of %d checks failed\n",failures,checks);return 1;}
	std::printf("FireRunV2Test: all %d checks passed\n",checks);
	return 0;
}
