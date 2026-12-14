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
#include "../src/Library/Simulation/Fire/FireCPUBackend.h"
#include "../src/Library/Simulation/Fire/FireRunHostMemory.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <new>
#include <cstdio>
#include <cstdlib>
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
			controls.beginningTimeS=timeS;controls.mixingTimeS.assign(cells,1.0e-3);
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
		if(ok){++passed;std::printf("PASS: %s: %s\n",gate,detail.c_str());}
		else{++failed;std::printf("FAIL: %s: %s\n",gate,detail.c_str());}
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
			Check(energy<=1.0e-5,"First Law: sum H_s V is conserved (closed, adiabatic, reflective)")&&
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

	void WetBed(const char* gate,const std::size_t n,const int stepCount,const double fuelKGPerM2,
		const double bedTemperatureK)
	{
		std::string error;
		// Hot dry air over the bed: it heats the bed (convection, radiation) and carries no water.
		std::array<double,D> air{};
		if(!AirAt(900.0,0.0,air,error)){Report(gate,false,error);return;}
		// The whole-substep certificate (descriptor-driven) and the measured peaks: the exact
		// heap (every allocation from before the box exists) and the process RSS.
		const std::uint64_t heapBefore=g_liveHeap.load();g_peakHeap.store(heapBefore);
		const FireRunHostMemory::Sample before=FireRunHostMemory::Read();
		Box box;
		const double dx=0.4/static_cast<double>(n);
		// Walled sides and an open top: nothing leaves before the plume reaches the top.
		if(!box.Init(n,n,n,dx,{{Wall,Wall,Wall,Wall,Wall,Open}},air,900.0,error)||!box.Invert(error)){
			Report(gate,false,error);return;}
		FireSim::FireCharBedConfig config;
		config.enabled=true;config.initialTemperatureK=bedTemperatureK;config.initialCharKGPerM2=4.0;
		config.initialWaterKGPerM2=0.5;config.initialFuelKGPerM2=fuelKGPerM2;
		box.state.bedState.Reset(n,n,dx,config);
		FireProductionProjectionShape shape;shape.nx=shape.ny=shape.nz=n;shape.cellWidthM=static_cast<float>(dx);
		FireRunV2WorkingSet workingSet;
		const bool certified=FireRunV2SubstepWorkingSetBytes(shape,box.manifold,true,workingSet)&&
			workingSet.totalBytes<=FireCPUBackendHostCeilingBytes();
		const std::uint64_t certificate=workingSet.totalBytes;
		std::uint64_t peakRSS=before.valid?before.rss:0u;
		const double area=dx*dx;
		double injectedWater=0.0,injectedFuel=0.0;
		box.observe=[&](const FireRunV2CheckpointState&,const FireRunV2SubstepResult& r,const double dt){
			const FireRunHostMemory::Sample now=FireRunHostMemory::Read();
			if(now.valid)peakRSS=std::max(peakRSS,now.rss);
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
		const double bedWater=bedWater0-box.state.bedState.TotalWaterMassKG();
		const double bedFuel=bedFuel0-box.state.bedState.TotalFuelMassKG();
		const std::uint64_t growth=before.valid&&peakRSS>before.rss?peakRSS-before.rss:0u;
		char text[600];
		std::snprintf(text,sizeof(text),"%llu steps, water: bed %.6e gas %.6e inlet %.6e kg; fuel: bed %.6e gas %.6e "
			"inlet %.6e kg; certificate %.1f MiB (state %.1f, controls %.1f, authority %.1f + %.1f, 6-flux %.1f, bed %.1f, "
			"transport %.1f + %.1f), heap peak %.1f MiB (%.3f of it), RSS peak growth %.1f MiB (%.3f)",
			static_cast<unsigned long long>(box.steps),bedWater,gasWater,injectedWater,bedFuel,gasFuel,injectedFuel,
			certificate/1048576.0,workingSet.stateBytes/1048576.0,workingSet.controlBytes/1048576.0,
			workingSet.authorityPublicationBytes/1048576.0,workingSet.authorityInternalBytes/1048576.0,
			workingSet.radiationBytes/1048576.0,workingSet.bedBytes/1048576.0,workingSet.transportWrapperBytes/1048576.0,
			workingSet.transportStepBytes/1048576.0,heapPeak/1048576.0,
			certificate?static_cast<double>(heapPeak)/certificate:0.0,growth/1048576.0,
			certificate?static_cast<double>(growth)/certificate:0.0);
		// A bed that releases no water (the mixed case's first stage) is held to the run's
		// injected mass: the gas water may only differ by rounding.
		const double waterScale=std::max(injectedWater,injectedFuel);
		ok=Check(ok,"the bed steps: "+error)&&Check(fuelKGPerM2>0.0||injectedWater>0.0,"the bed evaporates water")&&
			Check(std::fabs(gasWater-injectedWater)<=1.0e-5*waterScale,
				"1x steam: the gas gains exactly the water the inlet carries (no double count)")&&
			Check(std::fabs(bedWater-injectedWater)<=1.0e-6*waterScale,"the bed loses exactly the water it releases")&&
			// The whole-substep certificate bounds the exact heap peak (no slack), and the RSS peak
			// growth within 5% + 32 MiB.  Measured over two runs: RSS peak growth / certificate
			// 0.75-1.33 at 16^3 (11 MiB over it at most: the process's first bed run builds the
			// record tables and the workers' allocator magazines), 0.88-1.05 at 32^3, 0.70-0.73
			// at 64^3; heap peak / certificate 0.695, 0.707, 0.709.  32 MiB covers the one-off
			// tables and magazines, 5% the page rounding of the large arrays.
			Check(certified&&heapPeak<=certificate,"the V2 substep certificate bounds the exact heap peak")&&
			Check(growth<=certificate+certificate/20u+(UINT64_C(32)<<20u),
				"the V2 substep certificate bounds the process's RSS peak growth (5% + 32 MiB allocator slack)");
		if(fuelKGPerM2>0.0)
			ok=ok&&Check(injectedFuel>0.0&&std::fabs(gasFuel-injectedFuel)<=1.0e-5*injectedFuel&&
				std::fabs(bedFuel-injectedFuel)<=1.0e-6*injectedFuel,
				"pyrolysis: the bed's fuel loss, the inlet's j_f and the gas Z_f stream agree");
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
	IsobaricCV();
	FirstSecondLaw(false);
	FirstSecondLaw(true);
	TranslatingFog();
	MovingPlume();
	CondenseReevaporate();
	WetBed("16^3 fuel-free wet bed (1x steam ledger, working-set certificate)",16u,6,0.0,373.15);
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
	}
	else{++skipped;std::printf("SKIP: 64^3 wet bed, 32 steps: extended tier only (RISE_TEST_EXTENDED=1)\n");}
	std::printf("FireV2IntegrationGateTest: %d passed, %d skipped, %d failed (%d of %d checks failed)\n",
		passed,skipped,failed,failures,checks);
	return failed?1:0;
}
