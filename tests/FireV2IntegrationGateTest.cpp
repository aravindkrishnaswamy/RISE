//////////////////////////////////////////////////////////////////////
//
//  FireV2IntegrationGateTest.cpp - Phase 3 V2 integration gates
//  (Appendix A §7 Phase 3; docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md
//  "Phase 3 plan (2026-12-14)").
//
//  Every gate steps a small box through the production V2 substep
//  (FireRun::FireRunV2Substep: Lane A's sequential cone with Lane B's
//  6-flux and bed, the §4.4.2 host clamp, Lane C's projected-Heun
//  transport, the accepted-state EOS) and checks it against independent
//  references: initial-state integrals (closed ledgers), closed-form
//  isobaric equilibrium from the record's own functions solved here by
//  bisection, a numerically integrated mixture entropy, and the bed's own
//  inventory.  The binary32 ledgers use the fast-mode conservation
//  tolerance (1e-5 of the row's magnitude: binary32 state rounding alone
//  is about 1e-7); the binary64 bed ledger uses 1e-6.
//
//  Gates:
//   1. Isobaric open-domain CV at 250 K: supersaturated air condenses to
//      the exact adiabatic-isobaric equilibrium (T_eq, Y_v, Y_l, V_eq/V0).
//   2. Closed reflective 3D First/Second Law (8^3).
//   3. Periodic thin/transparent 3D First/Second Law (8x8x4).
//   4. Moving-plume hail: a 360 K steam plume into 260 K dry air; the
//      commuting and carrier identities hold every step, no refusal, the
//      water ledger closes and mist forms.
//   5. Condense-advect-reevaporate 3D (8^3 closed): liquid forms and
//      re-evaporates; water and E = H_s - L_v(T_ref) rho_l close.
//   6. 16^3 fuel-free wet bed: 1x steam ledger (bed water lost = gas water
//      gained = sum dt m_w A) and the working-set certificate.
//   7. 16^3 mixed pyrolysis + wet char: the same plus the fuel ledger on Q0.
//   8. 64^3 wet bed, 32 steps, only under RISE_TEST_EXTENDED=1.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireRunV2.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Simulation/Fire/FireCharBedV2.h"
#include "../src/Library/Simulation/Fire/FireSixFluxRadiationV2.h"
#include "../src/Library/Simulation/Fire/FireCPUBackend.h"
#include "../src/Library/Simulation/Fire/FireRunHostMemory.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "TestTempDir.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <new>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <vector>

// Exact heap accounting for the working-set certificate: every operator new records its size
// in a 16-byte header; the live total and its peak are tracked while a gate measures.
namespace
{
	std::atomic<std::uint64_t> g_liveHeap{0u},g_peakHeap{0u};
	void* CountedNew(const std::size_t size)
	{
		void* raw=std::malloc(size+16u);
		if(!raw)throw std::bad_alloc();
		*static_cast<std::size_t*>(raw)=size;
		const std::uint64_t live=g_liveHeap.fetch_add(size)+size;
		std::uint64_t peak=g_peakHeap.load();
		while(live>peak&&!g_peakHeap.compare_exchange_weak(peak,live)){}
		return static_cast<char*>(raw)+16;
	}
	void CountedDelete(void* p)
	{
		if(!p)return;
		void* raw=static_cast<char*>(p)-16;
		g_liveHeap.fetch_sub(*static_cast<std::size_t*>(raw));
		std::free(raw);
	}
}
void* operator new(std::size_t size){ return CountedNew(size); }
void* operator new[](std::size_t size){ return CountedNew(size); }
void operator delete(void* p) noexcept { CountedDelete(p); }
void operator delete[](void* p) noexcept { CountedDelete(p); }
void operator delete(void* p,std::size_t) noexcept { CountedDelete(p); }
void operator delete[](void* p,std::size_t) noexcept { CountedDelete(p); }

using namespace RISE;
using namespace RISE::FireRun;

namespace
{
	int passed=0,failed=0,skipped=0,checks=0,failures=0;
	bool g_useMetal=false;
	bool g_fastMode=false;
	constexpr std::size_t D=FireManifoldV2::ComponentCount;
	constexpr double Ru=8314.46261815324;

	bool Check(const bool condition,const std::string& message)
	{
		++checks;
		if(!condition){++failures;std::printf("  FAIL: %s\n",message.c_str());}
		return condition;
	}

	const FireSimulationMethaneRecord& Fuel(){ return FireSimulationMethaneRecord::PhysicalMethaneV2(); }

	enum Side { Wall=0, Open=1, Periodic=2 };

	// A V2 box stepped by the production substep.
	struct Box
	{
		FireManifoldDescriptor manifold;
		FireCase::RecordV1 caseRecord;
		FireRunV2Domain domain;
		FireRunV2CheckpointState state;
		PeriodicMACField momentum,velocity;
		double timeS=0.0;
		std::uint64_t steps=0u,halvings=0u;
		std::function<void(const FireRunV2CheckpointState&,const FireRunV2SubstepResult&,double)> observe;
		const FireSim::FireWetInterphaseInput* ports=nullptr;   // coupling ports, or null

		std::size_t Cells() const { return domain.shape.CellCount(); }
		double Volume() const { return domain.shape.cellWidthM*domain.shape.cellWidthM*domain.shape.cellWidthM; }

		bool Init(const std::size_t nx,const std::size_t ny,const std::size_t nz,const double dx,
			const std::array<Side,6>& sides,const std::array<double,D>& ambient,const double ambientT,std::string& error)
		{
			const FireSimulationMethaneRecord& fuel=Fuel();
			if(!FireManifoldDescriptor::Build(fuel,FireSimulationTransportRecord::ForFuel(fuel),manifold,&error))return false;
			// A fire-case-v1 envelope on the V1 record (the authority validates it; the box's
			// geometry is its own).
			FireCase::AuthoredV1 authored;
			authored.poolDiameterM=0.03;authored.heatReleaseRateKW=0.10;
			authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
			authored.durationS=1.0;authored.quality="draft";authored.seed=1234;authored.outputFramesPerS=4.0;
			const FireSimulationMethaneRecord& caseFuel=FireSimulationMethaneRecord::PhysicalV1();
			authored.fuelRecordId=caseFuel.RecordId();
			if(!FireCase::BuildMethaneV1(authored,caseFuel,{caseFuel.RecordId()},caseRecord,error))return false;
			domain=FireRunV2Domain();
			domain.fuel=&fuel;domain.manifold=&manifold;
			domain.shape.nx=nx;domain.shape.ny=ny;domain.shape.nz=nz;domain.shape.cellWidthM=dx;
			for(unsigned int side=0u;side<6u;++side){
				domain.projectionBoundary[side]=sides[side]==Wall?FireProductionProjectionWall:
					sides[side]==Open?FireProductionProjectionPressureOpen:FireProductionProjectionPeriodic;
				domain.interphaseBoundary[side]=sides[side]==Open?FireSim::FireCondensableBoundaryPressureOpen:
					FireSim::FireCondensableBoundaryAdiabaticWall;
				domain.radiationBoundary[side]=sides[side]==Wall?FireSim::FireSixFluxBoundaryV2::Wall:
					sides[side]==Open?FireSim::FireSixFluxBoundaryV2::Open:FireSim::FireSixFluxBoundaryV2::Periodic;
				domain.wallTemperatureK[side]=ambientT;   // emissivity 0: reflective walls
			}
			domain.acceptedTemperatureMinK=250.0;domain.acceptedTemperatureMaxK=5000.0;
			domain.ambientTemperatureK=ambientT;
			double gas=0.0;
			for(std::size_t k=0u;k<D;++k){
				domain.ambientRepresented[k]=static_cast<double>(static_cast<float>(ambient[k]));
				if(k>=FireManifoldV2::GasBegin&&k<FireManifoldV2::GasEnd)gas+=ambient[k];
			}
			domain.ambientTotalDensityKGPerM3=FireRunV2RepresentedTotalDensityKGPerM3(ambient.data());
			domain.ambientGasDensityKGPerM3=gas;
			domain.saturationTimeScaleS=FireRunV2SaturationTimeScaleS(dx,fuel.ThermodynamicPressurePa(),gas);
			domain.caseEnvelope=caseRecord.envelopeBytes;
			const std::size_t cells=Cells();
			domain.pilotCommandMask.assign(cells,0u);domain.sourceBoundaryContactMask.assign(cells,0u);
			domain.workerCount=4u;
			domain.useMetalBackend=g_useMetal;
			domain.fastMode=g_useMetal&&g_fastMode;
			domain.fastAdaptiveVCycles=g_useMetal&&g_fastMode;
			state=FireRunV2CheckpointState();
			state.producerPrecision=FireStateProducerPrecision::Binary32;
			state.conservativeV2.assign(D*cells,0.0);state.temperatureK.assign(cells,0.0);
			for(std::size_t cell=0u;cell<cells;++cell)SetCell(cell,ambient);
			for(unsigned int axis=0u;axis<3u;++axis){
				momentum.component[axis].assign(OpenMACFaceCount3D(domain.shape,axis),0.0);
				velocity.component[axis].assign(OpenMACFaceCount3D(domain.shape,axis),0.0);
			}
			return true;
		}

		void SetCell(const std::size_t cell,const std::array<double,D>& q)
		{
			for(std::size_t k=0u;k<D;++k){
				const float v=static_cast<float>(q[k]);
				state.conservativeV2[k*Cells()+cell]=v==0.0f?0.0:static_cast<double>(v);
			}
		}

		bool Invert(std::string& error)
		{
			for(std::size_t cell=0u;cell<Cells();++cell){
				std::array<double,D> q{};
				for(std::size_t k=0u;k<D;++k)q[k]=state.conservativeV2[k*Cells()+cell];
				double p=0.0;
				if(!FireSim::InvertAcceptedConservativeStateV2(Fuel(),q.data(),D,250.0,5000.0,
					FireStateProducerPrecision::Binary32,state.temperatureK[cell],p,&error))return false;
			}
			return true;
		}

		double Q(const std::size_t component,const std::size_t cell) const { return state.conservativeV2[component*Cells()+cell]; }

		double Total(const std::size_t component) const
		{
			double total=0.0;
			for(std::size_t cell=0u;cell<Cells();++cell)total+=Q(component,cell);
			return total*Volume();
		}

		bool Step(const double dt,std::string& error)
		{
			const std::size_t cells=Cells();
			FireRunV2SubstepControls controls;
			controls.beginningTimeS=timeS;controls.mixingTimeS.assign(cells,1.0e-3);controls.ports=ports;
			controls.macroStepGasDensityKGPerM3.assign(cells,0.0);
			for(std::size_t cell=0u;cell<cells;++cell)
				for(std::size_t k=FireManifoldV2::GasBegin;k<FireManifoldV2::GasEnd;++k)
					controls.macroStepGasDensityKGPerM3[cell]+=Q(k,cell);
			double trial=static_cast<double>(static_cast<float>(dt));
			for(unsigned int halving=0u;halving<=16u;++halving){
				controls.timeStepS=trial;
				controls.attemptIdentity=(steps+1u)*UINT64_C(0x9E3779B97F4A7C15)^(static_cast<std::uint64_t>(halving)<<56u);
				FireRunV2SubstepResult result;
				error.clear();
				if(FireRunV2Substep(domain,state,momentum,velocity,controls,result,&error)){
					if(observe)observe(state,result,trial);
					state=std::move(result.next);
					momentum=std::move(result.momentum);velocity=std::move(result.velocity);
					timeS+=trial;++steps;halvings+=halving;
					return true;
				}
				if(!result.retryable)return false;
				trial=static_cast<double>(static_cast<float>(0.5*trial));
			}
			error="the substep did not converge after 16 halvings";
			return false;
		}
	};

	// The binary32 ledger scale of a component: the sum of its magnitudes times V.
	double Magnitude(const Box& box,const std::size_t component)
	{
		double total=0.0;
		for(std::size_t cell=0u;cell<box.Cells();++cell)total+=std::fabs(box.Q(component,cell));
		return total*box.Volume();
	}

	// s_k(T) = int_{300}^{T} c_p,k(T')/T' dT' (Simpson, 256 intervals) from the record's c_p:
	// the mixture entropy of a uniform-composition, isobaric field up to a constant.
	double Entropy(const Box& box)
	{
		const FireSimulationMethaneRecord& fuel=Fuel();
		double total=0.0;
		for(std::size_t cell=0u;cell<box.Cells();++cell){
			const double t=box.state.temperatureK[cell];
			const unsigned int n=256u;
			const double h=(t-300.0)/n;
			std::array<double,8> integral{};
			for(unsigned int i=0u;i<=n;++i){
				const double ti=300.0+h*i;
				std::array<double,8> cp{};
				fuel.CpBySpeciesOrderJPerKGK(ti,cp.data(),cp.size());
				const double w=(i==0u||i==n)?1.0:(i%2u?4.0:2.0);
				for(std::size_t k=0u;k<8u;++k)integral[k]+=w*cp[k]/ti;
			}
			for(std::size_t k=0u;k<8u;++k)total+=box.Q(2u+k,cell)*integral[k]*h/3.0;
		}
		return total*box.Volume();
	}

	// The record's dry air at T with water vapour at mole fraction xw (isobaric, ideal gas).
	bool AirAt(const double t,const double xw,std::array<double,D>& q,std::string& error)
	{
		FireRunStateV2 s;
		if(!BuildFireRunAmbientV2(Fuel(),t,0.0,s,&error))return false;
		const std::vector<std::string>& order=Fuel().SpeciesOrder();
		double dryMoles=0.0;std::array<double,6> w{};
		for(std::size_t k=0u;k<6u;++k){w[k]=Fuel().FindSpecies(order[k].c_str())->molecularWeightKGPerKMol;
			dryMoles+=s.state[2u+k]/w[k];}
		const double n=Fuel().ThermodynamicPressurePa()/(Ru*t);   // total moles per m^3
		q.fill(0.0);
		for(std::size_t k=0u;k<6u;++k)q[2u+k]=(1.0-xw)*n*(s.state[2u+k]/w[k])/dryMoles*w[k];
		q[6]+=xw*n*w[4];q[1]=q[6];
		std::array<double,8> h{};
		Fuel().SensibleEnthalpiesBySpeciesOrderJPerKG(t,h.data(),h.size());
		for(std::size_t k=0u;k<8u;++k)q[10]+=q[2u+k]*h[k];
		return true;
	}

	void Report(const char* gate,const bool ok,const std::string& detail)
	{
		const char* tag=g_useMetal?(g_fastMode?"[Metal-fast] ":"[Metal] "):"[CPU] ";
		if(ok){++passed;std::printf("PASS: %s%s: %s\n",tag,gate,detail.c_str());}
		else{++failed;std::printf("FAIL: %s%s: %s\n",tag,gate,detail.c_str());}
		std::fflush(stdout);
	}

	// ------------------------------------------------------------------ 1. isobaric CV

	// Per kg of dry air: e(T, m_v, m_l) = h_d(T) + m_v h_v(T) + m_l (h_l(T) - L_v(T_ref)), the
	// conserved energy of the V2 ledger (H_s - L_v(T_ref) rho_l); equilibrium: m_v saturated.
	void IsobaricCV()
	{
		const char* gate="isobaric open-domain CV at 250 K (exact adiabatic-isobaric equilibrium)";
		std::string error;
		const FireSimulationMethaneRecord& fuel=Fuel();
		const double p0=fuel.ThermodynamicPressurePa(),t0=250.0;
		double ps300=0.0;
		FireSim::LiquidWaterSaturationPressurePaV2(fuel,300.0,ps300,&error);
		const double xw=ps300/p0;                    // 300 K saturated air's water, now at 250 K
		std::array<double,D> start{};
		if(!AirAt(t0,xw,start,error)){Report(gate,false,error);return;}
		// The reference, by bisection on the record's functions.
		double dry=0.0;for(std::size_t k=2u;k<8u;++k)if(k!=6u)dry+=start[k];
		const double mv0=start[6]/dry,lv=fuel.LiquidWaterLatentHeatReferenceJPerKG();
		auto energy=[&](const double t,const double mv,const double ml){
			std::array<double,8> h{};fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(t,h.data(),8u);
			double e=0.0;for(std::size_t k=0u;k<6u;++k)if(k!=4u)e+=start[2u+k]/dry*h[k];
			return e+mv*h[4]+ml*(h[7]-lv);
		};
		const double ww=fuel.FindSpecies("H2O")->molecularWeightKGPerKMol;
		double dryMoles=0.0;
		{const std::vector<std::string>& order=fuel.SpeciesOrder();
		 for(std::size_t k=0u;k<6u;++k)if(k!=4u)dryMoles+=start[2u+k]/dry/fuel.FindSpecies(order[k].c_str())->molecularWeightKGPerKMol;}
		auto saturated=[&](const double t){double ps=0.0;FireSim::LiquidWaterSaturationPressurePaV2(fuel,t,ps,nullptr);
			return ww*dryMoles*ps/(p0-ps);};
		const double e0=energy(t0,mv0,0.0);
		double lo=t0,hi=373.0;
		for(int i=0;i<200;++i){const double mid=0.5*(lo+hi);const double mv=std::min(mv0,saturated(mid));
			(energy(mid,mv,mv0-mv)<e0?lo:hi)=mid;}
		const double tEq=0.5*(lo+hi),mvEq=std::min(mv0,saturated(tEq)),mlEq=mv0-mvEq;
		// V_eq/V0 = rho_dry,0 / rho_dry,eq (per dry-air mass, isobaric ideal gas, gas moles only).
		const double volumeRatio=((dryMoles+mvEq/ww)*tEq)/((dryMoles+mv0/ww)*t0);
		Box box;
		if(!box.Init(4u,4u,4u,0.05,{{Wall,Wall,Wall,Wall,Wall,Open}},start,t0,error)||!box.Invert(error)){
			Report(gate,false,"init: "+error);return;}
		// Adiabatic: the open top passes mass (isobaric) but no radiation (a reflective lid).
		box.domain.radiationBoundary[5]=FireSim::FireSixFluxBoundaryV2::Wall;
		bool ok=true;double previous=0.0;
		for(int step=0;step<400&&ok;++step){
			ok=box.Step(2.0e-3,error);
			if(!ok)break;
			const double t=box.state.temperatureK[0];
			if(step>20&&std::fabs(t-previous)<1.0e-7*t)break;
			previous=t;
		}
		const std::size_t cell=0u;   // a floor cell: original air only (the box expands outwards)
		double dryNow=0.0;for(std::size_t k=2u;k<8u;++k)if(k!=6u)dryNow+=box.Q(k,cell);
		const double t=box.state.temperatureK[cell],mv=box.Q(6u,cell)/dryNow,ml=box.Q(9u,cell)/dryNow;
		const double vr=dry/dryNow;
		char text[400];
		std::snprintf(text,sizeof(text),"T %.6f (ref %.6f) m_v %.6e (ref %.6e) m_l %.6e (ref %.6e) V/V0 %.6f (ref %.6f), %llu steps",
			t,tEq,mv,mvEq,ml,mlEq,vr,volumeRatio,static_cast<unsigned long long>(box.steps));
		ok=Check(ok,std::string("the CV steps: ")+error)&&
			Check(std::fabs(t-tEq)<=1.0e-4*tEq,"T_eq")&&Check(std::fabs(mv/mvEq-1.0)<=1.0e-3,"Y_v,eq")&&
			Check(std::fabs(ml/mlEq-1.0)<=1.0e-3,"Y_l,eq")&&Check(std::fabs(vr/volumeRatio-1.0)<=1.0e-3,"V_eq/V0");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 2 and 3. First/Second Law

	void FirstSecondLaw(const bool periodic)
	{
		const char* gate=periodic?"periodic thin/transparent 3D First/Second Law (8x8x4, periodic on all six sides)":
			"closed reflective 3D First/Second Law (8^3)";
		std::string error;
		const std::size_t nx=8u,ny=8u,nz=periodic?4u:8u;
		const double xw=periodic?0.01:0.0;
		std::array<double,D> air{};
		if(!AirAt(300.0,xw,air,error)){Report(gate,false,error);return;}
		Box box;
		// Periodic: every side, in transport and in the 6-flux (thin, transparent columns).
		// (Lane C's momentum carrier admits all-periodic topology; a hybrid of periodic and
		// non-periodic axes it refuses.)
		const std::array<Side,6> sides=periodic?std::array<Side,6>{{Periodic,Periodic,Periodic,Periodic,Periodic,Periodic}}:
			std::array<Side,6>{{Wall,Wall,Wall,Wall,Wall,Wall}};
		if(!box.Init(nx,ny,nz,0.05,sides,air,300.0,error)){Report(gate,false,error);return;}
		// A hot region at the same mole fractions and pressure: a 2^2 x 2 core (closed) or a
		// sinusoidal band in x (periodic).
		for(std::size_t z=0u;z<nz;++z)for(std::size_t y=0u;y<ny;++y)for(std::size_t x=0u;x<nx;++x){
			double t=300.0;
			if(periodic)t=300.0+40.0*(1.0+std::cos(2.0*3.141592653589793*(x+0.5)/nx));
			else if(x>=3u&&x<5u&&y>=3u&&y<5u&&z>=2u&&z<4u)t=600.0;
			if(t==300.0)continue;
			std::array<double,D> q{};
			if(!AirAt(t,xw,q,error)){Report(gate,false,error);return;}
			box.SetCell((z*ny+y)*nx+x,q);
		}
		if(!box.Invert(error)){Report(gate,false,error);return;}
		std::array<double,D> start{},scale{};
		for(std::size_t k=0u;k<D;++k){start[k]=box.Total(k);scale[k]=Magnitude(box,k);}
		const double s0=Entropy(box);
		const double tMax0=*std::max_element(box.state.temperatureK.begin(),box.state.temperatureK.end());
		const double tMin0=*std::min_element(box.state.temperatureK.begin(),box.state.temperatureK.end());
		bool ok=true,monotone=true,maximum=true;double sPrevious=s0;
		for(int step=0;step<10&&ok;++step){
			ok=box.Step(2.0e-3,error);
			if(!ok)break;
			const double s=Entropy(box);
			monotone=monotone&&s>=sPrevious-1.0e-7*std::fabs(sPrevious);sPrevious=s;
			const double tMax=*std::max_element(box.state.temperatureK.begin(),box.state.temperatureK.end());
			const double tMin=*std::min_element(box.state.temperatureK.begin(),box.state.temperatureK.end());
			maximum=maximum&&tMax<=tMax0*(1.0+1.0e-6)&&tMin>=tMin0*(1.0-1.0e-6);
		}
		double worstMass=0.0;
		for(std::size_t k=2u;k<10u;++k)
			if(scale[k]>0.0)worstMass=std::max(worstMass,std::fabs(box.Total(k)-start[k])/scale[k]);
		const double energy=std::fabs(box.Total(10u)-start[10])/std::max(scale[10],1.0);
		char text[300];
		std::snprintf(text,sizeof(text),"%llu steps, mass %.2e, energy %.2e (of the H_s magnitude), entropy %+.3e J/K",
			static_cast<unsigned long long>(box.steps),worstMass,energy,sPrevious-s0);
		ok=Check(ok,"the box steps: "+error)&&Check(worstMass<=1.0e-5,"every constituent's mass is conserved")&&
			Check(energy<=1.0e-5,periodic?"First Law: sum H_s V is conserved (periodic on all six sides, adiabatic)":
				"First Law: sum H_s V is conserved (closed, adiabatic, reflective)")&&
			Check(monotone&&sPrevious>s0,"Second Law: the mixture entropy rises step by step")&&
			Check(maximum,"no new temperature extremum (maximum principle)");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 3b. translating periodic fog

	// A uniform saturated fog (humid air at rh 1 on the record curve plus H2O(l)) translating
	// at a uniform velocity through a box periodic on every side, with no buoyancy (the force
	// contract's ambient is the fog): every cell must stay bit-identical to every other, the
	// velocity uniform, and mass and energy conserved.
	void TranslatingFog()
	{
		const char* gate="uniformly translating periodic fog box (stays exactly uniform; mass and energy)";
		std::string error;
		double ps=0.0;FireSim::LiquidWaterSaturationPressurePaV2(Fuel(),300.0,ps,&error);
		std::array<double,D> fog{};
		if(!AirAt(300.0,ps/Fuel().ThermodynamicPressurePa(),fog,error)){Report(gate,false,error);return;}
		fog[9]=3.0e-4;fog[1]+=fog[9];
		{std::array<double,8> h{};Fuel().SensibleEnthalpiesBySpeciesOrderJPerKG(300.0,h.data(),8u);fog[10]+=fog[9]*h[7];}
		Box box;
		if(!box.Init(8u,8u,8u,0.05,{{Periodic,Periodic,Periodic,Periodic,Periodic,Periodic}},fog,300.0,error)||
			!box.Invert(error)){Report(gate,false,error);return;}
		double total=0.0;for(std::size_t k=2u;k<10u;++k)total+=box.Q(k,0u);
		const std::array<double,3> u={{1.0,0.5,-0.25}};
		for(unsigned int axis=0u;axis<3u;++axis){
			const double v=static_cast<double>(static_cast<float>(u[axis]));
			std::fill(box.velocity.component[axis].begin(),box.velocity.component[axis].end(),v);
			std::fill(box.momentum.component[axis].begin(),box.momentum.component[axis].end(),
				static_cast<double>(static_cast<float>(total*v)));
		}
		std::array<double,D> start{},scale{};
		for(std::size_t k=0u;k<D;++k){start[k]=box.Total(k);scale[k]=Magnitude(box,k);}
		bool ok=true,uniform=true,steady=true;
		for(int step=0;step<6&&ok;++step){
			ok=box.Step(2.0e-3,error);
			for(std::size_t k=0u;ok&&k<D;++k)
				for(std::size_t cell=1u;cell<box.Cells();++cell)uniform=uniform&&box.Q(k,cell)==box.Q(k,0u);
			for(unsigned int axis=0u;ok&&axis<3u;++axis)
				for(const double v:box.velocity.component[axis])
					steady=steady&&v==box.velocity.component[axis][0];
		}
		double worst=0.0;
		for(std::size_t k=0u;k<D;++k)if(scale[k]>0.0)worst=std::max(worst,std::fabs(box.Total(k)-start[k])/scale[k]);
		char text[300];
		std::snprintf(text,sizeof(text),"%llu steps, cells %s, velocity %s (u_x %.6f), worst ledger %.2e, H2O(l) %.6e",
			static_cast<unsigned long long>(box.steps),uniform?"identical":"differ",steady?"uniform":"varies",
			box.velocity.component[0].empty()?0.0:box.velocity.component[0][0],worst,box.Q(9u,0u));
		ok=Check(ok,"the fog box steps: "+error)&&Check(uniform,"every cell stays bit-identical")&&
			Check(steady,"the velocity stays uniform")&&Check(worst<=1.0e-5,"mass and energy are conserved");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 4. moving-plume hail

	void MovingPlume()
	{
		const char* gate="moving-plume 360 K steam into 260 K air (identities, no refusal, water ledger, mist)";
		std::string error;
		std::array<double,D> air{};
		if(!AirAt(260.0,0.0,air,error)){Report(gate,false,error);return;}
		Box box;
		if(!box.Init(8u,8u,8u,0.05,{{Open,Open,Open,Open,Wall,Open}},air,260.0,error)||!box.Invert(error)){
			Report(gate,false,error);return;}
		// A 2x2 steam inlet: m_w at 360 K with its enthalpy flux and rho_inj (ideal gas).
		const FireSimulationMethaneRecord& fuel=Fuel();
		double hv=0.0;fuel.SensibleEnthalpyBySpeciesOrderJPerKG(4u,360.0,hv,&error);
		const double ww=fuel.FindSpecies("H2O")->molecularWeightKGPerKMol;
		const float flux=0.02f;
		FireProductionBottomBedV2& inlet=box.domain.burnerInlet;
		inlet.inletMask.assign(64u,0u);inlet.fuelMassFluxKGPerM2S.assign(64u,0.0f);
		inlet.waterMassFluxKGPerM2S.assign(64u,0.0f);inlet.thermalFluxWPerM2.assign(64u,0.0f);
		box.domain.burnerInjectionDensityKGPerM3.assign(64u,0.0f);
		double inletArea=0.0;
		for(std::size_t y=3u;y<5u;++y)for(std::size_t x=3u;x<5u;++x){
			const std::size_t face=y*8u+x;
			inlet.inletMask[face]=1u;inlet.waterMassFluxKGPerM2S[face]=flux;
			inlet.thermalFluxWPerM2[face]=static_cast<float>(static_cast<double>(flux)*hv);
			box.domain.burnerInjectionDensityKGPerM3[face]=static_cast<float>(fuel.ThermodynamicPressurePa()*ww/(Ru*360.0));
			inletArea+=0.05*0.05;
		}
		bool identities=true;double maxLiquid=0.0;
		box.observe=[&](const FireRunV2CheckpointState&,const FireRunV2SubstepResult& r,double){
			identities=identities&&r.transport.step.commutingIdentityPassed&&r.transport.step.carrierIdentityPassed;};
		const double water0=box.Total(1u);
		bool ok=true;
		for(int step=0;step<12&&ok;++step){
			ok=box.Step(2.0e-3,error);
			for(std::size_t cell=0u;cell<box.Cells();++cell)maxLiquid=std::max(maxLiquid,box.Q(9u,cell));
		}
		// Dry ambient: no water enters through the open sides, and none has reached them yet.
		const double inflow=static_cast<double>(flux)*inletArea*box.timeS;
		const double water=box.Total(1u)-water0;
		char text[300];
		std::snprintf(text,sizeof(text),"%llu steps (%llu halvings), water %.6e kg vs inflow %.6e kg, max H2O(l) %.3e kg/m^3",
			static_cast<unsigned long long>(box.steps),static_cast<unsigned long long>(box.halvings),water,inflow,maxLiquid);
		ok=Check(ok,"the plume steps without refusal: "+error)&&
			Check(identities,"the commuting and carrier identities hold every step")&&
			Check(std::fabs(water-inflow)<=1.0e-5*inflow,"the water ledger closes (Q1 gained = steam injected)")&&
			Check(maxLiquid>0.0,"the steam condenses into mist where it meets the cold air");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 5. condense-advect-reevaporate

	void CondenseReevaporate()
	{
		const char* gate="condense-advect-reevaporate 3D (8^3 closed; water and E = H_s - L_v(T_ref) rho_l)";
		std::string error;
		double ps=0.0;FireSim::LiquidWaterSaturationPressurePaV2(Fuel(),300.0,ps,&error);
		const double xw=ps/Fuel().ThermodynamicPressurePa();
		std::array<double,D> warm{},cold{},hot{};
		if(!AirAt(300.0,xw,warm,error)||!AirAt(285.0,xw,cold,error)||!AirAt(420.0,xw,hot,error)){
			Report(gate,false,error);return;}
		Box box;
		if(!box.Init(8u,8u,8u,0.05,{{Wall,Wall,Wall,Wall,Wall,Wall}},warm,300.0,error)){Report(gate,false,error);return;}
		// Cold supersaturated air above, hot air below: the cold layer condenses at once,
		// sinks into the hot layer and its mist re-evaporates.
		for(std::size_t z=0u;z<8u;++z)for(std::size_t y=0u;y<8u;++y)for(std::size_t x=0u;x<8u;++x){
			if(z>=5u)box.SetCell((z*8u+y)*8u+x,cold);
			else if(z<=2u)box.SetCell((z*8u+y)*8u+x,hot);
		}
		if(!box.Invert(error)){Report(gate,false,error);return;}
		const double lv=Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		const double water0=box.Total(1u),vapour0=box.Total(6u)+box.Total(9u);
		const double e0=box.Total(10u)-lv*box.Total(9u);
		const double scale=Magnitude(box,10u)+lv*Magnitude(box,6u);
		double peak=0.0;bool ok=true;
		for(int step=0;step<30&&ok;++step){
			ok=box.Step(4.0e-3,error);
			peak=std::max(peak,box.Total(9u));
		}
		const double liquid=box.Total(9u);
		const double e=box.Total(10u)-lv*liquid;
		const double waterError=std::max(std::fabs(box.Total(1u)-water0),std::fabs(box.Total(6u)+liquid-vapour0))/water0;
		char text[300];
		std::snprintf(text,sizeof(text),"%llu steps, peak H2O(l) %.4e kg, final %.4e kg, water %.2e, |dE| %.2e of %.3e J",
			static_cast<unsigned long long>(box.steps),peak,liquid,waterError,std::fabs(e-e0),scale);
		ok=Check(ok,"the box steps: "+error)&&Check(peak>0.0,"liquid water forms")&&
			Check(liquid<peak,"the mist re-evaporates after it forms")&&
			Check(waterError<=1.0e-5,"water (Q1, and H2O + H2O(l)) is conserved")&&
			Check(std::fabs(e-e0)<=1.0e-5*scale,"E = H_s - L_v(T_ref) rho_l is conserved (binary32 ledger bound)");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 6-8. wet bed

	// ------------------------------------------------------------------ 9. interphase momentum

	// A periodic humid box fed by parcel ports: drag plus phase change (two condensing substeps
	// the authority clips, then evaporation repaying the carry).  The parcels' exchange
	// m_dot (u_p + U) + drag is reported per substep; the gas momentum (MAC faces) plus the
	// momentum carry must equal the start plus the reported exchange (x and y: z also feels
	// buoyancy).  In a uniformly moving frame (U, ports transformed as parcels do) the same
	// physics must follow: with uniform ports every face's u - U equals the rest frame's u.
	struct MomentumRun
	{
		bool ok=false,clipped=false;std::string error;
		std::array<double,2> residual{{0.0,0.0}},bound{{0.0,0.0}},exchanged{{0.0,0.0}};
		double carryMass=0.0;
		std::array<double,2> carryMomentum{{0.0,0.0}};
		std::vector<double> ux;std::vector<double> state,temperature;
		std::uint64_t steps=0u;
	};

	double MACTotal(const Box& box,const unsigned int axis)
	{
		double total=0.0;
		for(std::size_t cell=0u;cell<box.Cells();++cell)
			total+=box.momentum.component[axis][OpenLowerFaceForCell3D(box.domain.shape,cell,axis)];
		return total*box.Volume();
	}

	MomentumRun RunMomentumBox(const double frameU,const bool uniform,const int stepCount)
	{
		MomentumRun run;std::string& error=run.error;
		std::array<double,D> air{};
		if(!AirAt(300.0,0.01,air,error))return run;
		const std::size_t nx=6u,ny=6u,nz=4u;
		Box box;
		if(!box.Init(nx,ny,nz,0.05,{{Periodic,Periodic,Periodic,Periodic,Periodic,Periodic}},air,300.0,error)||
			!box.Invert(error))return run;
		const std::size_t cells=box.Cells();const double volume=box.Volume();
		double total=0.0;for(std::size_t k=2u;k<10u;++k)total+=box.Q(k,0u);
		const double u=static_cast<double>(static_cast<float>(frameU));
		std::fill(box.velocity.component[0].begin(),box.velocity.component[0].end(),u);
		std::fill(box.momentum.component[0].begin(),box.momentum.component[0].end(),
			static_cast<double>(static_cast<float>(total*u)));
		FireSim::FireWetInterphaseInput ports;
		ports.active=true;ports.dimensions={{nx,ny,nz}};ports.cellWidthM=0.05;
		ports.enthalpyRateWPerM3.assign(cells,0.0);ports.massRateFuelKGPerM3S.assign(cells,0.0);
		ports.massRateH2OKGPerM3S.assign(cells,0.0);
		for(auto& axis:ports.momentumRateKGPerM2S2)axis.assign(cells,0.0);
		double hv=0.0;Fuel().SensibleEnthalpyBySpeciesOrderJPerKG(4u,300.0,hv,&error);
		const double pi=3.141592653589793;
		auto phase=[&](const bool condensing){
			for(std::size_t cell=0u;cell<cells;++cell){
				const std::size_t x=cell%nx,y=(cell/nx)%ny;
				const double shape=uniform?1.0:1.0+0.5*std::sin(2.0*pi*(x+0.5)/nx)*std::cos(2.0*pi*(y+0.5)/ny);
				const double rate=(condensing?-4.0:2.0e-2)*shape;
				ports.massRateH2OKGPerM3S[cell]=rate;ports.enthalpyRateWPerM3[cell]=rate*hv;
				// Drag plus the exchanged mass at the parcel velocity (0.8, -0.3, 0) + U.
				ports.momentumRateKGPerM2S2[0][cell]=0.05*shape+rate*(0.8+u);
				ports.momentumRateKGPerM2S2[1][cell]=-0.02*shape+rate*(-0.3);
			}
		};
		box.ports=&ports;
		const std::array<double,2> start{{MACTotal(box,0u),MACTotal(box,1u)}};
		const double eps=1.1920928955078125e-07;
		box.observe=[&](const FireRunV2CheckpointState&,const FireRunV2SubstepResult& r,const double dt){
			for(unsigned int axis=0u;axis<2u;++axis){
				double exchange=0.0,magnitude=0.0;
				for(std::size_t cell=0u;cell<cells;++cell){
					exchange+=ports.momentumRateKGPerM2S2[axis][cell]*dt*volume;
					magnitude+=std::fabs(ports.momentumRateKGPerM2S2[axis][cell])*dt*volume;
				}
				for(std::size_t face=0u;face<r.momentum.component[axis].size();++face)
					magnitude+=(std::fabs(r.momentum.component[axis][face])+
						std::fabs(r.momentum.component[axis][face]-box.momentum.component[axis][face]))*volume;
				run.exchanged[axis]+=exchange;
				// 16 eps32 of the face momenta, their change and the exchange per substep (the Heun
				// update's binary32 roundings; the pressure and stress sums telescope on the
				// periodic box only up to the rounding of each face's increment).
				run.bound[axis]+=16.0*eps*magnitude;
			}
			run.clipped=run.clipped||!r.next.interphaseCarry.empty();
		};
		bool ok=true;
		for(int step=0;step<stepCount&&ok;++step){
			phase(step<2);
			ok=box.Step(2.0e-3,error);
		}
		run.steps=box.steps;
		if(!ok)return run;
		for(std::size_t cell=0u;cell<cells&&!box.state.interphaseCarry.empty();++cell)
			run.carryMass+=box.state.interphaseCarry[6u*cells+cell]*volume;
		for(unsigned int axis=0u;axis<2u;++axis){
			double carry=0.0;
			for(const double c:box.state.interphaseMomentumCarryKGPerM2S[axis])carry+=c*volume;
			run.carryMomentum[axis]=carry;
			run.residual[axis]=MACTotal(box,axis)+carry-start[axis]-run.exchanged[axis];
		}
		run.ux=box.velocity.component[0];
		run.state=box.state.conservativeV2;run.temperature=box.state.temperatureK;
		run.ok=true;
		return run;
	}

	void MomentumLedger()
	{
		const char* gate="interphase momentum ledger (drag + phase change, clip carry; periodic, rest and moving frame)";
		const MomentumRun rest=RunMomentumBox(0.0,false,8),moving=RunMomentumBox(1.0,false,8);
		char text[600];
		std::snprintf(text,sizeof(text),"rest: residual (%.3e, %.3e) bound (%.3e, %.3e) exchanged (%.4e, %.4e) carry m %.3e p_x %.3e; "
			"moving: residual (%.3e, %.3e) bound (%.3e, %.3e) carry m %.3e p_x %.3e kg m/s",
			rest.residual[0],rest.residual[1],rest.bound[0],rest.bound[1],rest.exchanged[0],rest.exchanged[1],
			rest.carryMass,rest.carryMomentum[0],moving.residual[0],moving.residual[1],moving.bound[0],moving.bound[1],
			moving.carryMass,moving.carryMomentum[0]);
		const bool ok=Check(rest.ok&&moving.ok,"the momentum boxes step: "+rest.error+moving.error)&&
			Check(rest.clipped&&moving.clipped&&rest.carryMass<0.0,"the condensing ports are clipped and carried")&&
			Check(std::fabs(rest.residual[0])<=rest.bound[0]&&std::fabs(rest.residual[1])<=rest.bound[1],
				"gas + carry momentum = start + the parcels' exchange (rest frame)")&&
			Check(std::fabs(moving.residual[0])<=moving.bound[0]&&std::fabs(moving.residual[1])<=moving.bound[1],
				"gas + carry momentum = start + the parcels' exchange (moving frame)");
		Report(gate,ok,text);
	}

	void GalileanInvariance()
	{
		const char* gate="interphase Galilean invariance (uniform ports, frame U = 1 m/s vs rest)";
		const MomentumRun rest=RunMomentumBox(0.0,true,8),moving=RunMomentumBox(1.0,true,8);
		bool ok=Check(rest.ok&&moving.ok&&rest.ux.size()==moving.ux.size()&&rest.state.size()==moving.state.size(),
			"the uniform boxes step: "+rest.error+moving.error);
		double worstU=0.0,worstQ=0.0,peakU=0.0;
		for(std::size_t face=0u;ok&&face<rest.ux.size();++face){
			worstU=std::max(worstU,std::fabs((moving.ux[face]-1.0)-rest.ux[face]));
			peakU=std::max(peakU,std::fabs(rest.ux[face]));
		}
		// Masses against the cell's total density, the energy through the temperature (H_s is
		// near zero at the 300 K reference).
		const std::size_t cells=rest.temperature.size();
		for(std::size_t cell=0u;ok&&cell<cells;++cell){
			double total=0.0;for(std::size_t k=2u;k<10u;++k)total+=rest.state[k*cells+cell];
			for(std::size_t k=0u;k<10u;++k)
				worstQ=std::max(worstQ,std::fabs(moving.state[k*cells+cell]-rest.state[k*cells+cell])/total);
			worstQ=std::max(worstQ,std::fabs(moving.temperature[cell]-rest.temperature[cell])/rest.temperature[cell]);
		}
		// 16 eps32 of |u| + U per substep: the moving frame's binary32 momentum and its roundings.
		const double bound=16.0*1.1920928955078125e-07*(1.0+peakU)*static_cast<double>(rest.steps);
		char text[300];
		std::snprintf(text,sizeof(text),"%llu steps, max |(u'-U) - u| %.3e m/s (bound %.3e; rest-frame |u| up to %.3e), "
			"max tuple/temperature difference %.3e (of rho_tot, T)",static_cast<unsigned long long>(rest.steps),worstU,bound,peakU,worstQ);
		ok=ok&&Check(rest.clipped&&moving.clipped,"the uniform condensing ports are clipped too")&&
			Check(worstU<=bound,"u' - U = u on every face (the exchanged mass carries its momentum)")&&
			Check(worstQ<=1.0e-6,"the scalar state is frame independent");
		Report(gate,ok,text);
	}

	// ------------------------------------------------------------------ 10. driver: ports, policy, checkpoint

	// Through the driver's own loop (timestep control with the active-cell bound, the halving
	// loop, carry publication, the rendezvous checkpoint): a tier-4 pool fire fed a condensing
	// port with a drag momentum.  Staggered: no veto, the clip is banked and reported (mass and
	// momentum carry, CouplingCarry's bridge fields equal the checkpointed carries), and a run
	// stopped at step 2 with carries pending resumes byte-identical to the uninterrupted run at
	// step 4.  Implicit: the clip vetoes (and the run still steps).
	void DriverPortsGate(const char* scratch)
	{
		const char* gate="driver ports gate (tier-4 fire, condensing port + drag; staggered carry, implicit veto, resume)";
		FireRunPersistenceOptions p;
		p.cpuBackend=!g_useMetal;p.productionMetal=true;p.portedProductionTransport=true;
		p.manifoldV2=true;p.fuelId="methane";
		if(g_useMetal&&g_fastMode)p.config.Set(FireRunSetting::FastMode,"1");
		const double tier=4.0,pool=0.3,hrr=33.0;
		const SolverFrameValues probe=RunFireMethaneDriver(2u,0u,0.0,1.0,1.0,tier,pool,hrr,p);
		if(!probe.succeeded){Report(gate,false,"probe: "+probe.structuredError);return;}
		const std::size_t cells=probe.dimensions[0]*probe.dimensions[1]*probe.dimensions[2];
		auto bridgeFor=[&](const bool staggered){
			FireCouplingBridge bridge;bridge.staggeredPolicy=staggered;
			FireSim::FireWetInterphaseInput& ports=bridge.interphase;
			ports.active=true;ports.dimensions=probe.dimensions;ports.cellWidthM=probe.cellWidthM;
			ports.enthalpyRateWPerM3.assign(cells,0.0);ports.massRateFuelKGPerM3S.assign(cells,0.0);
			ports.massRateH2OKGPerM3S.assign(cells,-2.0e-3);
			for(auto& axis:ports.momentumRateKGPerM2S2)axis.assign(cells,0.0);
			ports.momentumRateKGPerM2S2[0].assign(cells,0.05);
			return bridge;
		};
		const double volume=probe.cellWidthM*probe.cellWidthM*probe.cellWidthM;
		// Staggered, 4 steps, checkpoints at 2 and 4.
		std::vector<std::vector<unsigned char>> checkpoints(5u);
		bool reportMatches=true,momentumCarried=false;
		auto run=[&](FireCouplingBridge& bridge,const std::string* resumeFrom,const unsigned int steps,
			const bool keep)->SolverFrameValues{
			FireRunPersistenceOptions q=p;q.coupling=&bridge;
			q.acceptedStepRendezvous=[&](const FireRunStepRendezvous& step)->bool{
				if(!step.checkpoint)return true;
				RISECBOR64::Bytes bytes;std::string e;
				if(!(*step.checkpoint)(bytes,e))return false;
				if(keep&&step.acceptedSteps<checkpoints.size())checkpoints[step.acceptedSteps]=bytes;
				// The reported carries are the checkpointed state's integrals.
				const std::string path=std::string(scratch)+"/driver_ports_probe.checkpoint";
				{std::FILE* f=std::fopen(path.c_str(),"wb");if(!f)return false;
					std::fwrite(bytes.data(),1u,bytes.size(),f);std::fclose(f);}
				FireRunV2Checkpoint c;
				if(!LoadFireRunV2Checkpoint(path,c,e))return false;
				double mass=0.0,px=0.0;
				if(!c.v2.interphaseCarry.empty())for(std::size_t cell=0u;cell<cells;++cell)
					for(std::size_t k=2u;k<10u;++k)mass+=c.v2.interphaseCarry[k*cells+cell];
				for(const double v:c.v2.interphaseMomentumCarryKGPerM2S[0])px+=v;
				momentumCarried=momentumCarried||px!=0.0;
				reportMatches=reportMatches&&bridge.carriesValid&&
					std::fabs(bridge.carryMassKG-mass*volume)<=1.0e-12*std::max(1.0e-30,std::fabs(mass*volume))&&
					std::fabs(bridge.carryMomentumKGMPerS[0]-px*volume)<=1.0e-12*std::max(1.0e-30,std::fabs(px*volume));
				return true;
			};
			if(resumeFrom){q.generalResume=true;q.generalResumeCheckpointPath=*resumeFrom;
				q.restoreValues=[](SolverFrameValues&,std::string&){return true;};}
			return RunFireMethaneDriver(2u,steps,0.0,1.0,1.0,tier,pool,hrr,q);
		};
		FireCouplingBridge staggered=bridgeFor(true);
		const SolverFrameValues straight=run(staggered,nullptr,4u,true);
		const bool staggeredOK=straight.succeeded&&!staggered.couplingVeto&&staggered.carriesValid&&
			staggered.carryMassKG<0.0;
		// Resume from step 2 (carries pending) to step 4.
		bool resumedSame=false;std::string resumeError;
		if(staggeredOK&&!checkpoints[2].empty()&&!checkpoints[4].empty()){
			const std::string at2=std::string(scratch)+"/driver_ports_at2.checkpoint";
			{std::FILE* f=std::fopen(at2.c_str(),"wb");
				if(f){std::fwrite(checkpoints[2].data(),1u,checkpoints[2].size(),f);std::fclose(f);}}
			const std::vector<unsigned char> uninterrupted=checkpoints[4];
			FireCouplingBridge again=bridgeFor(true);
			const SolverFrameValues resumed=run(again,&at2,4u,true);
			resumeError=resumed.structuredError;
			// The state byte for byte (as FireRunV2Test's stop/resume check): the V2 section,
			// the MAC fields and the accepted timeline (the file's run prefix also records the
			// resume itself).
			if(resumed.succeeded){
				auto load=[&](const std::vector<unsigned char>& bytes,const char* name,FireRunV2Checkpoint& c){
					const std::string path=std::string(scratch)+"/"+name;
					std::FILE* f=std::fopen(path.c_str(),"wb");if(!f)return false;
					std::fwrite(bytes.data(),1u,bytes.size(),f);std::fclose(f);
					std::string e;return LoadFireRunV2Checkpoint(path,c,e);
				};
				FireRunV2Checkpoint x,y;
				if(load(uninterrupted,"a.checkpoint",x)&&load(checkpoints[4],"b.checkpoint",y)){
					resumeError.clear();
					if(x.v2.conservativeV2!=y.v2.conservativeV2)resumeError+=" tuple";
					if(x.v2.interphaseCarry!=y.v2.interphaseCarry)resumeError+=" carry";
					if(x.v2.interphaseMomentumCarryKGPerM2S!=y.v2.interphaseMomentumCarryKGPerM2S)resumeError+=" momentum-carry";
					if(x.v2.radSyncCarryJPerM3!=y.v2.radSyncCarryJPerM3)resumeError+=" rad-carry";
					if(x.run.values.acceptedTimeStepHistoryS!=y.run.values.acceptedTimeStepHistoryS)resumeError+=" timeline";
					for(unsigned int axis=0u;axis<3u;++axis)
						if(x.run.momentum.component[axis]!=y.run.momentum.component[axis])resumeError+=" momentum";
					if(x.run.acceptedSteps!=y.run.acceptedSteps)resumeError+=" steps";
					if(x.v2.temperatureK!=y.v2.temperatureK)resumeError+=" temperature";
					for(unsigned int axis=0u;axis<3u;++axis)
						if(x.run.velocity.component[axis]!=y.run.velocity.component[axis])resumeError+=" velocity";
					if(x.run.simulationTimeS!=y.run.simulationTimeS)resumeError+=" time";
					if(!x.binding.SameAs(y.binding))resumeError+=" binding";
					resumedSame=resumeError.empty()&&x.run.acceptedSteps==4u&&!x.v2.interphaseCarry.empty();
					if(!resumedSame)resumeError="differs:"+resumeError;
				}
				else resumeError="differs (unloadable)";
			}
		}
		FireCouplingBridge implicit=bridgeFor(false);
		const SolverFrameValues vetoed=run(implicit,nullptr,2u,false);
		char text[500];
		std::snprintf(text,sizeof(text),"staggered: %s, veto %d, carry m %.4e kg p_x %.4e kg m/s; resume %s; implicit: %s, veto %d",
			straight.succeeded?"4 steps":straight.structuredError.c_str(),staggered.couplingVeto?1:0,staggered.carryMassKG,
			staggered.carryMomentumKGMPerS[0],resumedSame?"byte-identical":resumeError.c_str(),
			vetoed.succeeded?"2 steps":vetoed.structuredError.c_str(),implicit.couplingVeto?1:0);
		const bool ok=Check(staggeredOK,"staggered: the clip is banked and reported, no veto")&&
			Check(momentumCarried,"the clipped mass's momentum is carried")&&
			Check(reportMatches,"the bridge's carries are the checkpointed carries' integrals")&&
			Check(resumedSame,"a run stopped with carries pending resumes to the same state at step 4 (byte-identical V2 state)")&&
			Check(vetoed.succeeded&&implicit.couplingVeto,"implicit: the clip raises the coupling veto");
		Report(gate,ok,text);
	}

	// The binary32 energy ledger bound per step: 4 eps32 of sum |H_s| V (the FCT update's
	// roundings of each cell's energy; the flux and source sums are binary64).
	constexpr double kEnergyLedgerFactor=4.0*1.1920928955078125e-07;

	void WetBed(const char* gate,const std::size_t n,const int stepCount,const double fuelKGPerM2,
		const double bedTemperatureK,const bool withBurner=false)
	{
		std::string error;
		// Hot dry air over the bed: it heats the bed (convection, radiation) and carries no water.
		std::array<double,D> air{};
		if(!AirAt(900.0,0.0,air,error)){Report(gate,false,error);return;}
		// The whole-substep certificate (descriptor-driven) and the measured peaks: the exact
		// heap (every allocation from before the box exists) and the process RSS.
		const std::uint64_t heapBefore=g_liveHeap.load();g_peakHeap.store(heapBefore);
		const FireRunHostMemory::Sample before=FireRunHostMemory::Read();
		const auto tStart=std::chrono::steady_clock::now();
		Box box;
		const double dx=0.4/static_cast<double>(n);
		// Walled sides and an open top: nothing leaves before the plume reaches the top.
		if(!box.Init(n,n,n,dx,{{Wall,Wall,Wall,Wall,Wall,Open}},air,900.0,error)||!box.Invert(error)){
			Report(gate,false,error);return;}
		box.domain.captureAcceptedScalarFluxes=g_useMetal;
		if(withBurner){
			FireRunStateV2 inj;
			double fuelH=0.0;
			if(!BuildFireRunInjectedV2(Fuel(),inj,&error)||
				!Fuel().SensibleEnthalpyBySpeciesOrderJPerKG(0u,Fuel().InjectedTemperatureK(),fuelH,&error)){
				Report(gate,false,error);return;}
			const std::size_t floor=n*n;
			box.domain.burnerInlet.inletMask.assign(floor,0u);
			box.domain.burnerInlet.fuelMassFluxKGPerM2S.assign(floor,0.0f);
			box.domain.burnerInlet.waterMassFluxKGPerM2S.assign(floor,0.0f);
			box.domain.burnerInlet.thermalFluxWPerM2.assign(floor,0.0f);
			box.domain.burnerInjectionDensityKGPerM3.assign(floor,0.0f);
			for(std::size_t y=n/4u;y<3u*n/4u;++y)for(std::size_t x=n/4u;x<3u*n/4u;++x){
				const std::size_t f=y*n+x;
				const float jf=0.015f;
				const float qh=static_cast<float>(static_cast<double>(jf)*fuelH);
				box.domain.burnerInlet.inletMask[f]=1u;
				box.domain.burnerInlet.fuelMassFluxKGPerM2S[f]=jf;
				box.domain.burnerInlet.thermalFluxWPerM2[f]=qh==0.0f?0.0f:qh;
				box.domain.burnerInjectionDensityKGPerM3[f]=static_cast<float>(inj.gasDensityKGPerM3);
			}
		}
		FireSim::FireCharBedConfig config;
		config.enabled=true;config.initialTemperatureK=bedTemperatureK;config.initialCharKGPerM2=4.0;
		config.initialWaterKGPerM2=0.5;config.initialFuelKGPerM2=fuelKGPerM2;
		box.state.bedState.Reset(n,n,dx,config);
		FireProductionProjectionShape shape;shape.nx=shape.ny=shape.nz=n;shape.cellWidthM=static_cast<float>(dx);
		FireRunV2WorkingSet workingSet;
		const bool certified=g_useMetal?
			(FireRunV2SubstepWorkingSetBytesMetal(shape,box.manifold,true,false,workingSet)&&
				workingSet.totalBytes<=FireCPUBackendHostCeilingBytes()):
			(FireRunV2SubstepWorkingSetBytes(shape,box.manifold,true,workingSet)&&
				workingSet.totalBytes<=FireCPUBackendHostCeilingBytes());
		const std::uint64_t certificate=workingSet.totalBytes;
		std::uint64_t maxMetalActual=0u,maxMetalCert=0u,totalInterstageD2H=0u;
		std::uint64_t peakRSS=before.valid?before.rss:0u;
		const double area=dx*dx;
		double injectedWater=0.0,injectedFuel=0.0,burnerFuel=0.0;
		// The energy ledger (S4): E = sum (H_s - L_v(T_ref) rho_l) V + sum H''_bed A changes only by
		// the radiation through the six sides plus what the bed absorbs, the open top's advective
		// and diffusive energy flux, the bed's pyrolysis reaction sink and the gas heat release.
		// The bed -> gas exchange (q''_bed,tot, the clamp's banking) is internal: a double count, a
		// missing bank or a bed that does not close moves E.
		const FireSimulationMethaneRecord& fuel=Fuel();
		const double lv=fuel.LiquidWaterLatentHeatReferenceJPerKG();
		auto ledgerEnergy=[&](const FireRunV2CheckpointState& s)->double{
			const std::size_t cells=box.Cells();
			double gas=0.0,bed=0.0;
			for(std::size_t cell=0u;cell<cells;++cell)gas+=s.conservativeV2[10u*cells+cell]-lv*s.conservativeV2[9u*cells+cell];
			for(const auto& column:s.bedState.cells)bed+=FireSim::FireCharBedV2EnthalpyJPerM2(column,fuel);
			return gas*box.Volume()+bed*area;
		};
		std::array<double,6> lastInflow{};
		box.domain.radiationSolver=[&](const FireSim::FireSixFluxRadiationV2Input& in,
			FireSim::FireSixFluxRadiationV2Result& out,std::string* e){
			const bool solved=FireSim::SolveFireSixFluxRadiationV2(in,out,e);
			lastInflow=out.boundaryNetInflowW;
			return solved;
		};
		const double energy0=ledgerEnergy(box.state);
		double expectedEnergy=0.0,energyScale=0.0,bankedJ=0.0;
		box.observe=[&](const FireRunV2CheckpointState& before,const FireRunV2SubstepResult& r,const double dt){
			const FireRunHostMemory::Sample now=FireRunHostMemory::Read();
			if(now.valid)peakRSS=std::max(peakRSS,now.rss);
			if(g_useMetal){
				maxMetalActual=std::max(maxMetalActual,r.transport.step.residentActualMetalAllocationBytes);
				maxMetalCert=std::max(maxMetalCert,r.transport.step.residentCertifiedWorkingSetBytes);
				totalInterstageD2H+=r.transport.step.residentInterstageDeviceToHostTransferCount;
			}
			const std::size_t cells=box.Cells();
			double radiation=0.0;
			for(const double w:lastInflow)radiation+=w*dt;
			double bedTerms=0.0;
			for(const auto& column:r.bedColumns){
				bedTerms+=(column.netRadiationWPerM2-column.pyrolysisReactionWPerM2)*area*dt;
				bankedJ+=(column.finalEnthalpyJPerM2-FireSim::FireCharBedV2EnthalpyJPerM2(column.next,fuel))*area;
			}
			double release=0.0;
			for(std::size_t cell=0u;cell<cells;++cell)
				release+=(r.authority.gasHeatReleaseWPerM3[cell]+r.authority.sootHeatReleaseWPerM3[cell])*box.Volume()*dt;
			// The accepted (Heun) energy and liquid fluxes through the open top: low + alpha delta.
			const auto& scalar=r.transport.step.scalar;
			const std::size_t allFaces=scalar.lowFlux.size()/D,n2=box.domain.shape.nx*box.domain.shape.ny;
			double top=0.0;
			for(std::size_t face=0u;face<n2;++face){
				const std::size_t local=box.domain.shape.nz*n2+face,packed=scalar.packedFaceOffset[2]+local;
				const double alpha=scalar.sharedFaceAlpha[2][local];
				const double fe=scalar.lowFlux[10u*allFaces+packed]+alpha*scalar.fluxDelta[10u*allFaces+packed];
				const double fl=scalar.lowFlux[9u*allFaces+packed]+alpha*scalar.fluxDelta[9u*allFaces+packed];
				top+=(fe-lv*fl)*area*dt;
			}
			double burnerTherm=0.0;
			if(withBurner){
				for(std::size_t face=0u;face<box.domain.burnerInlet.inletMask.size();++face){
					burnerFuel+=static_cast<double>(box.domain.burnerInlet.fuelMassFluxKGPerM2S[face])*area*dt;
					burnerTherm+=static_cast<double>(box.domain.burnerInlet.thermalFluxWPerM2[face])*area*dt;
				}
			}
			expectedEnergy+=radiation+bedTerms+burnerTherm+release-top;
			double magnitude=0.0;
			for(std::size_t cell=0u;cell<cells;++cell)magnitude+=std::fabs(before.conservativeV2[10u*cells+cell]);
			energyScale+=magnitude*box.Volume();
			for(std::size_t face=0u;face<r.inlet.waterMassFluxKGPerM2S.size();++face){
				injectedWater+=static_cast<double>(r.inlet.waterMassFluxKGPerM2S[face])*area*dt;
				injectedFuel+=static_cast<double>(r.inlet.fuelMassFluxKGPerM2S[face])*area*dt;
			}
		};
		const double water0=box.Total(1u),fuel0=box.Total(0u);
		const double bedWater0=box.state.bedState.TotalWaterMassKG(),bedFuel0=box.state.bedState.TotalFuelMassKG();
		bool ok=true;
		for(int step=0;step<stepCount&&ok;++step)ok=box.Step(2.0e-3,error);
		const std::uint64_t heapPeak=g_peakHeap.load()-heapBefore;
		const FireRunHostMemory::Sample after=FireRunHostMemory::Read();
		if(after.valid)peakRSS=std::max(peakRSS,after.rss);
		const double gasWater=box.Total(1u)-water0,gasFuel=box.Total(0u)-fuel0;
		const double energyChange=ledgerEnergy(box.state)-energy0,energyResidual=energyChange-expectedEnergy;
		const double bedWater=bedWater0-box.state.bedState.TotalWaterMassKG();
		const double bedFuel=bedFuel0-box.state.bedState.TotalFuelMassKG();
		const double elapsedS=std::chrono::duration<double>(std::chrono::steady_clock::now()-tStart).count();
		const std::uint64_t growth=before.valid&&peakRSS>before.rss?peakRSS-before.rss:0u;
		char text[900];
		std::snprintf(text,sizeof(text),"%llu steps in %.2f s, energy: dE %.6e J expected %.6e J (residual %.3e, bound %.3e, "
			"banked %.3e J); water: bed %.6e gas %.6e inlet %.6e kg; fuel: bed %.6e gas %.6e "
			"inlet %.6e kg; certificate %.1f MiB (state %.1f, controls %.1f, authority %.1f + %.1f, 6-flux %.1f, bed %.1f, "
			"transport %.1f + %.1f), heap peak %.1f MiB (%.3f of it), RSS peak growth %.1f MiB (%.3f)"
			"%s",
			static_cast<unsigned long long>(box.steps),elapsedS,energyChange,expectedEnergy,energyResidual,
			kEnergyLedgerFactor*energyScale,bankedJ,bedWater,gasWater,injectedWater,bedFuel,gasFuel,injectedFuel,
			certificate/1048576.0,workingSet.stateBytes/1048576.0,workingSet.controlBytes/1048576.0,
			workingSet.authorityPublicationBytes/1048576.0,workingSet.authorityInternalBytes/1048576.0,
			workingSet.radiationBytes/1048576.0,workingSet.bedBytes/1048576.0,workingSet.transportWrapperBytes/1048576.0,
			workingSet.transportStepBytes/1048576.0,heapPeak/1048576.0,
			certificate?static_cast<double>(heapPeak)/certificate:0.0,growth/1048576.0,
			certificate?static_cast<double>(growth)/certificate:0.0,
			g_useMetal?((maxMetalActual<=maxMetalCert&&totalInterstageD2H==0u)?", metal-resident ok":", metal-resident FAIL"):"");
		// A bed that releases no water (the mixed case's first stage) is held to the run's
		// injected mass: the gas water may only differ by rounding.
		const double waterScale=std::max(injectedWater,injectedFuel);
		ok=Check(ok,"the bed steps: "+error)&&Check(fuelKGPerM2>0.0||injectedWater>0.0,"the bed evaporates water")&&
			Check(std::fabs(gasWater-injectedWater)<=1.0e-5*waterScale,
				"1x steam: the gas gains exactly the water the inlet carries (no double count)")&&
			Check(std::fabs(bedWater-injectedWater)<=1.0e-6*waterScale,"the bed loses exactly the water it releases")&&
			Check(std::fabs(energyResidual)<=kEnergyLedgerFactor*energyScale,
				"bed + gas + boundary energy ledger closes (q''_bed,tot once, banking, bed closure)")&&
			// The whole-substep certificate bounds the exact heap peak (no slack), and the RSS peak
			// growth within 5% + 32 MiB.  Measured over two runs: RSS peak growth / certificate
			// 0.75-1.33 at 16^3 (11 MiB over it at most: the process's first bed run builds the
			// record tables and the workers' allocator magazines), 0.88-1.05 at 32^3, 0.70-0.73
			// at 64^3; heap peak / certificate 0.695, 0.707, 0.709.  32 MiB covers the one-off
			// tables and magazines, 5% the page rounding of the large arrays.
			Check(certified&&heapPeak<=certificate,"the V2 substep certificate bounds the exact heap peak")&&
			Check(growth<=certificate+certificate/20u+(UINT64_C(32)<<20u),
				"the V2 substep certificate bounds the process's RSS peak growth (5% + 32 MiB allocator slack)")&&
			Check(!g_useMetal||(maxMetalCert>0u&&maxMetalActual<=maxMetalCert&&totalInterstageD2H==0u),
				"Metal V2 resident allocation fits its certificate with zero interstage D2H");
		if(fuelKGPerM2>0.0)
			ok=ok&&Check(injectedFuel>0.0&&std::fabs(gasFuel-injectedFuel)<=1.0e-5*injectedFuel&&
				std::fabs(bedFuel-injectedFuel)<=1.0e-6*injectedFuel,
				"pyrolysis: the bed's fuel loss, the inlet's j_f and the gas Z_f stream agree");
		if(withBurner)
			ok=ok&&Check(burnerFuel>0.0&&std::fabs(injectedFuel-(burnerFuel+bedFuel))<=1.0e-5*injectedFuel&&
				std::fabs(gasFuel-injectedFuel)<=1.0e-5*injectedFuel,
				"merged burner+bed: gas Z_f equals burner j_f + bed pyrolysis and matches merged inlet");
		Report(gate,ok,text);
	}
}

int main()
{
	const char* extended=std::getenv("RISE_TEST_EXTENDED");
	const bool extendedTier=extended&&std::string(extended)=="1";
	if(!Simulation::FireSolverManifoldV2Available()){
		std::printf("SKIP: the V2 manifold is not available in this build\n");
		return 0;
	}
	auto runSuite=[&](const bool useMetal){
		g_useMetal=useMetal;
		g_fastMode=false;
		IsobaricCV();
		FirstSecondLaw(false);
		FirstSecondLaw(true);
		TranslatingFog();
		MovingPlume();
		CondenseReevaporate();
		MomentumLedger();
		GalileanInvariance();
		{
			const std::filesystem::path scratch=TestSupport::ScratchRunDir("FireV2IntegrationGateTest_",
				useMetal?"driver_metal":"driver_cpu");
			std::error_code ec;std::filesystem::create_directories(scratch,ec);
			DriverPortsGate(scratch.string().c_str());
			std::filesystem::remove_all(TestSupport::ScratchTestRoot("FireV2IntegrationGateTest_"),ec);
		}
		WetBed("16^3 fuel-free wet bed (1x steam ledger, working-set certificate)",16u,6,0.0,373.15);
		WetBed("16^3 merged active burner + wet char bed (1x steam, fuel & energy ledgers)",16u,6,0.0,373.15,true);
		{
			// The bed's fuel proxy (Phase 2 heptane) boils first: start the wet char at its boiling point.
			Simulation::Parcels::SubstanceRecord heptane;std::string error;
			Simulation::Parcels::FindSubstance("heptane",heptane,error);
			WetBed("16^3 mixed pyrolysis + wet char",16u,6,0.5,heptane.boilingTemperature);
		}
		if(extendedTier){
			// 32^3 first: the certificate's calibration point between 16^3 and 64^3.
			WetBed("32^3 wet bed, 8 steps (working-set certificate calibration)",32u,8,0.0,373.15);
			WetBed("64^3 wet bed, 32 steps (working-set certificate, steam ledger)",64u,32,0.0,373.15);
			if(useMetal){
				g_fastMode=true;
				WetBed("64^3 wet bed, 32 steps (fast mode, working-set certificate, steam ledger)",64u,32,0.0,373.15);
				g_fastMode=false;
			}
		}
		else{++skipped;std::printf("SKIP: %s64^3 wet bed, 32 steps: extended tier only (RISE_TEST_EXTENDED=1)\n",
			useMetal?"[Metal] ":"[CPU] ");}
	};
	runSuite(false);
	FireProductionComputeCapability cap;
	QueryFireProductionComputeCapability(cap);
	if(cap.available){
		runSuite(true);
	}else{
		++skipped;
		std::printf("SKIP: [Metal] V2 integration gates: Metal unavailable (%s)\n",cap.structuredError.c_str());
	}
	std::printf("FireV2IntegrationGateTest: %d passed, %d skipped, %d failed (%d of %d checks failed)\n",
		passed,skipped,failed,failures,checks);
	return failed?1:0;
}
