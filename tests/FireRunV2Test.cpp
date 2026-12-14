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
//    probe derives a V2 case distinct from V1's.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireRunV2.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Simulation/Fire/FireRunCheckpoint.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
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
		c.v2.interphaseMassCarryKGPerM3.assign(cells,-1.0e-6);c.v2.interphaseMassCarryKGPerM3[1]=0.0;
		c.v2.interphaseEnthalpyCarryJPerM3.assign(cells,2.5);
		for(unsigned int axis=0u;axis<3u;++axis)
			c.v2.interphaseMomentumCarryKGPerM2S[axis].assign(c.run.momentum.component[axis].size(),1.0e-3*(axis+1));
		c.v2.radSyncCarryJPerM3.assign(cells,-0.75);
		if(withBed){
			FireSim::FireCharBedConfig bed;bed.enabled=true;bed.initialTemperatureK=310.0;
			bed.initialCharKGPerM2=4.0;bed.initialWaterKGPerM2=0.5;
			c.v2.bedState.Reset(shape.nx,shape.ny,shape.cellWidthM,bed);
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
			a.v2.interphaseMassCarryKGPerM3==b.v2.interphaseMassCarryKGPerM3&&
			a.v2.interphaseEnthalpyCarryJPerM3==b.v2.interphaseEnthalpyCarryJPerM3&&
			a.v2.radSyncCarryJPerM3==b.v2.radSyncCarryJPerM3&&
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
			bad.v2.interphaseMassCarryKGPerM3[0]=1.0e-9;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a positive interphase mass carry is refused");
			bad=SampleV2Checkpoint(false);bad.v2.conservativeV2[3]=0.1;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a binary32 V2 tuple that is not binary32 is refused");
			bad=SampleV2Checkpoint(false);bad.v2.conservativeV2.pop_back();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a tuple that is not 11 components per cell is refused");
			bad=SampleV2Checkpoint(false);bad.run.dimensions[2]=3u;
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"dimensions that do not match the tuple are refused");
			bad=SampleV2Checkpoint(false);bad.v2.interphaseMomentumCarryKGPerM2S[1].pop_back();
			Check(!SerializeFireRunV2Checkpoint(bad,bytes,error),"a momentum carry off the MAC faces is refused");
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

	void SaturationPressure()
	{
		std::string error;
		// IAPWS-95 saturation table (Wagner and Pruss 2002, Table 13.1), five significant figures.
		const std::array<std::array<double,2>,4> table={{{{273.16,611.655}},{{300.0,3536.8}},
			{{350.0,41682.0}},{{373.124,101325.0}}}};
		for(const auto& row:table){
			double p=0.0;
			Check(FireRunLiquidWaterSaturationPressurePa(row[0],p,&error)&&std::fabs(p/row[1]-1.0)<=1.0e-4,
				"p_sat,l("+std::to_string(row[0])+" K) = "+std::to_string(p)+" Pa matches the IAPWS-95 table "+
				std::to_string(row[1])+" Pa");
		}
		// The Magnus form (an independent empirical fit over liquid water, -40..50 C).
		for(double t=255.0;t<=320.0;t+=5.0){
			double p=0.0;
			const double tolerance=t<273.16?1.0e-2:5.0e-3;
			Check(FireRunLiquidWaterSaturationPressurePa(t,p,&error)&&std::fabs(p/Magnus(t)-1.0)<=tolerance,
				"p_sat,l("+std::to_string(t)+" K) agrees with Magnus: "+std::to_string(p)+" vs "+std::to_string(Magnus(t)));
		}
		double p=0.0;
		Check(!FireRunLiquidWaterSaturationPressurePa(249.0,p,&error)&&
			!FireRunLiquidWaterSaturationPressurePa(700.0,p,&error),"p_sat,l refuses outside [250, 647.096] K");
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
				double psat=0.0;FireRunLiquidWaterSaturationPressurePa(t,psat,&error);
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
		std::string error;
		FireRunManifoldPath path=FireRunManifoldPath::V2CPU;
		Check(SelectFireRunManifoldPath(false,false,path,&error)&&path==FireRunManifoldPath::V1&&
			SelectFireRunManifoldPath(false,true,path,&error)&&path==FireRunManifoldPath::V1,"V1 is always selectable");
		Check(!SelectFireRunManifoldPath(true,false,path,&error)&&error.find("backend cpu")!=std::string::npos,
			"V2 with Metal is refused until Phase 3b");
		Check(SelectFireRunManifoldPath(true,true,path,&error)&&path==FireRunManifoldPath::V2CPU,"V2 with cpu selects V2CPU");
		Check(!Simulation::FireSolverManifoldV2Available(),"manifold v2 stays unavailable until the integration round");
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

	void Driver()
	{
		FireRunPersistenceOptions p;
		p.cpuBackend=true;p.productionMetal=true;p.portedProductionTransport=true;
		p.manifoldV2=true;p.fuelId="methane";
		const double tier=4.0,pool=0.3,hrr=33.0;
		// The zero-step probe derives the V2 case (bound to the schema-2 record), distinct from V1's.
		const SolverFrameValues probe=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,p);
		FireRunPersistenceOptions v1=p;v1.manifoldV2=false;
		const SolverFrameValues probeV1=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,v1);
		Check(probe.succeeded&&probeV1.succeeded&&probe.caseRecordId.size()==64u&&probe.caseRecordId!=probeV1.caseRecordId&&
			probe.dimensions==probeV1.dimensions&&Same(probe.cellWidthM,probeV1.cellWidthM)&&
			Same(probe.flowThroughTimeS,probeV1.flowThroughTimeS)&&Same(probe.statisticsStartS,probeV1.statisticsStartS),
			"the V2 probe derives the case geometry of V1 with a V2 identity: "+probe.structuredError+probeV1.structuredError);
		// One step: the V2 path runs to the V2 source authority and refuses with its reason.
		const SolverFrameValues stepped=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,p);
		Check(!stepped.succeeded&&stepped.structuredError.rfind("v2_source_authority_refused:",0)==0&&
			stepped.structuredError.find("BuildCanonicalSourceAuthorityV2 is not implemented yet")!=std::string::npos,
			"a V2 step refuses cleanly with the skeleton authority's reason: "+stepped.structuredError);
		FireRunPersistenceOptions humid=p;humid.ambientRelativeHumidity=0.5;
		const SolverFrameValues humidStep=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,humid);
		Check(humidStep.structuredError.rfind("v2_source_authority_refused:",0)==0,
			"a humid V2 step reaches the authority too: "+humidStep.structuredError);
		// Scope: V2 + Metal, ambient_rh on V1, the wet companion, a diagnostic.
		FireRunPersistenceOptions metal=p;metal.cpuBackend=false;
		Check(RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,metal).structuredError.rfind("manifold_v2_path_refused:",0)==0,
			"a V2 step on Metal is refused");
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
		// char_bed with v2 takes the V2 bed path (it, too, stops at the skeleton authority).
		FireCouplingBridge bed;bed.charBedConfig.enabled=true;bed.charBedConfig.initialWaterKGPerM2=0.2;
		FireRunPersistenceOptions charBed=p;charBed.coupling=&bed;
		const SolverFrameValues bedStep=RunFireMethaneDriver(2u,1u,0.0,1.0,1.0,tier,pool,hrr,charBed);
		Check(bedStep.structuredError.rfind("v2_source_authority_refused:",0)==0,
			"char_bed with v2 runs the V2 path: "+bedStep.structuredError);
	}
}

int main()
{
	const std::filesystem::path root=ScratchRunDir("FireRunV2Test_","checkpoints");
	std::error_code ec;std::filesystem::create_directories(root,ec);
	CheckpointCodec(root);
	SaturationPressure();
	HumidAmbient();
	SmallPieces();
	Driver();
	std::filesystem::remove_all(ScratchTestRoot("FireRunV2Test_"),ec);
	if(failures){std::printf("FireRunV2Test: %d of %d checks failed\n",failures,checks);return 1;}
	std::printf("FireRunV2Test: all %d checks passed\n",checks);
	return 0;
}
