//////////////////////////////////////////////////////////////////////
//
//  FireProductionTransportV2Test.cpp - Phase 3a (Lane C) CPU V2 transport
//
//  Proves the 11-component CPU transport of Appendix A §2.2.3, §4.1.1 and
//  §4.4.2 against independent references:
//   - the 13 FCT inequalities and the shared block scales equal the V2
//     record's own admissibility rows (binary64) and the descriptor helpers;
//   - an adversarial 13-row FCT step keeps every row of every cell inside the
//     envelope although the unlimited update (recomputed here) breaks rows;
//   - the commuting identity holds on a moving 360 K flue-gas plume carrying
//     H2O(l) (the Metal owner's gamma_128 predicate, total-mixture carrier);
//   - Z_f, Z_w and every species are conserved on closed domains to the
//     binary32 rounding bound evaluated in binary64;
//   - a PrescribedInlet bed face injects exactly F_imposed (hand computation)
//     and a wall bed face only its thermal flux;
//   - V2 molecular transport: nu = mu / rho_tot with mu of the gas alone, and
//     the clamped lookup above 3000 K.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireProductionForce.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Utilities/FireProductionTransport.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Simulation/Fire/FireCPUBackend.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <vector>

using namespace RISE;

// Live-heap accounting for the V2 step's measured peak (admission check).
namespace
{
	std::size_t liveBytes=0u,peakBytes=0u;
	bool trackHeap=false;
}

void* operator new(std::size_t bytes)
{
	unsigned char* memory=static_cast<unsigned char*>(std::malloc(bytes+16u));
	if(!memory)throw std::bad_alloc();
	std::memcpy(memory,&bytes,sizeof(bytes));
	if(trackHeap){liveBytes+=bytes;peakBytes=std::max(peakBytes,liveBytes);}
	return memory+16u;
}
void* operator new[](std::size_t bytes){return ::operator new(bytes);}
void operator delete(void* pointer) noexcept
{
	if(!pointer)return;
	unsigned char* memory=static_cast<unsigned char*>(pointer)-16u;
	std::size_t bytes=0u;std::memcpy(&bytes,memory,sizeof(bytes));
	if(trackHeap)liveBytes-=std::min(liveBytes,bytes);
	std::free(memory);
}
void operator delete[](void* pointer) noexcept {::operator delete(pointer);}
void operator delete(void* pointer,std::size_t) noexcept {::operator delete(pointer);}
void operator delete[](void* pointer,std::size_t) noexcept {::operator delete(pointer);}

namespace
{
	int failures=0;

	void Check(const bool condition,const std::string& message)
	{
		if(!condition){std::printf("FAIL: %s\n",message.c_str());++failures;}
	}

	constexpr std::size_t D=FireManifoldV2::ComponentCount;

	const FireSimulationMethaneRecord& Record() { return FireSimulationMethaneRecord::PhysicalMethaneV2(); }

	std::size_t Cell(const FireProductionProjectionShape& s,std::size_t x,std::size_t y,std::size_t z)
	{
		return (z*s.ny+y)*s.nx+x;
	}

	std::size_t Face(const FireProductionProjectionShape& s,unsigned int axis,std::size_t x,std::size_t y,std::size_t z)
	{
		if(axis==0u)return (z*s.ny+y)*(s.nx+1u)+x;
		if(axis==1u)return (z*(s.ny+1u)+y)*s.nx+x;
		return (z*s.ny+y)*s.nx+x;
	}

	// One V2 tuple from species densities (FUEL..H2O(l), kg/m^3), the two
	// stream densities and the temperature: H_s = sum rho_s h_s(T).
	std::array<double,D> Tuple(const std::array<double,8>& species,double fuelStream,
		double waterStream,double temperatureK)
	{
		std::array<double,8> h={{}};
		Record().SensibleEnthalpiesBySpeciesOrderJPerKG(temperatureK,h.data(),h.size());
		std::array<double,D> q={{}};
		q[0]=fuelStream;q[1]=waterStream;double energy=0.0;
		for(std::size_t s=0u;s<8u;++s){q[2u+s]=species[s];energy+=species[s]*h[s];}
		q[10]=energy;return q;
	}

	// Humid air (vapour mass fraction w) at T, density rho.
	std::array<double,D> HumidAir(double rho,double w,double temperatureK)
	{
		const double vapour=w*rho,dry=rho-vapour;
		return Tuple({{0.0,0.233*dry,0.767*dry,0.0,vapour,0.0,0.0,0.0}},0.0,vapour,temperatureK);
	}

	// Flue gas (methane products in air, plus combustion water and a liquid load).
	std::array<double,D> FlueGas(double rho,double liquid,double temperatureK)
	{
		const double co2=0.06*rho,h2o=0.05*rho,o2=0.10*rho,n2=rho-co2-h2o-o2;
		// Combustion water came from Z_f: nu*Q0 covers it (row 1), Q1 carries the liquid.
		const double nu=Record().WaterProductMassPerFuelMass();
		const double fuelStream=h2o/nu;
		return Tuple({{0.0,o2,n2,co2,h2o,0.0,0.0,liquid}},fuelStream,liquid,temperatureK);
	}

	struct Fixture
	{
		FireProductionScalarFCTV2Request request;
		std::size_t cells=0u;
	};

	void Bounds(std::array<float,16>& bounds)
	{
		std::array<double,8> lower={{}},upper={{}};
		Record().SensibleEnthalpiesBySpeciesOrderJPerKG(Record().TemperatureMinK(),lower.data(),8u);
		Record().SensibleEnthalpiesBySpeciesOrderJPerKG(Record().TemperatureMaxK(),upper.data(),8u);
		for(std::size_t s=0u;s<8u;++s){bounds[s]=static_cast<float>(lower[s]);
			bounds[8u+s]=static_cast<float>(upper[s]);}
	}

	Fixture MakeFixture(std::size_t n,FireProductionProjectionBoundary kind,float dt)
	{
		Fixture f;FireProductionScalarFCTV2Request& r=f.request;
		r.shape.nx=n;r.shape.ny=n;r.shape.nz=n;r.shape.cellWidthM=0.05f;
		r.timeStepS=dt;r.boundary.fill(kind);
		f.cells=r.shape.CellCount();
		r.beginning.assign(D*f.cells,0.0f);r.sourceDelta.assign(D*f.cells,0.0f);
		for(unsigned int axis=0u;axis<3u;++axis)
			r.frozenVelocityMPerS[axis].assign(FireProductionProjectionFaceCount(r.shape,axis),0.0f);
		for(unsigned int side=0u;side<6u;++side)
			r.pressureOpenInflow[side].assign(side<2u?n*n:n*n,0u);
		const FireCertifiedNullspace& basis=Record().ConservativeReconstruction();
		r.nullity=basis.nullity;
		r.nullspaceBasis.resize(basis.orthonormalBasis.size());
		for(std::size_t i=0u;i<r.nullspaceBasis.size();++i)
			r.nullspaceBasis[i]=static_cast<float>(basis.orthonormalBasis[i]);
		r.coordinateProjector.assign(r.nullity*r.nullity,0.0f);
		for(std::size_t i=0u;i<r.nullity;++i)r.coordinateProjector[i*r.nullity+i]=1.0f;
		Bounds(r.enthalpyBoundsJPerKG);
		r.nuH2OMass=static_cast<float>(Record().WaterProductMassPerFuelMass());
		// The V2 records carry no feasibility envelope: the binary32 producer
		// factors (kappa 1024 eps32, remap 256 eps32) are the V1 record's.
		const FireAcceptedStateFeasibilityEnvelope& envelope=FireSimulationMethaneRecord::PhysicalV1().AcceptedStateFeasibilityEnvelope();
		r.feasibilityFactor=static_cast<float>(envelope.kappaEpsilon32*
			static_cast<double>(std::numeric_limits<float>::epsilon()));
		r.assemblyReserveFactor=static_cast<float>(envelope.remapFactorEpsilon32*
			static_cast<double>(std::numeric_limits<float>::epsilon()));
		return f;
	}

	void SetCell(Fixture& f,std::size_t cell,const std::array<double,D>& q)
	{
		for(std::size_t c=0u;c<D;++c)f.request.beginning[c*f.cells+cell]=static_cast<float>(q[c]);
	}

	std::array<float,D> CellOf(const std::vector<float>& state,std::size_t cells,std::size_t cell)
	{
		std::array<float,D> q={{}};
		for(std::size_t c=0u;c<D;++c)q[c]=state[c*cells+cell];
		return q;
	}

	// Independent row check in binary64 with the record's own coefficients.
	double WorstRowExcess(const std::vector<float>& state,std::size_t cells,float nu,
		const std::array<float,16>& bounds,std::size_t* worstRow=0)
	{
		double worst=-std::numeric_limits<double>::infinity();
		for(std::size_t cell=0u;cell<cells;++cell){
			std::array<double,D> q={{}};
			for(std::size_t c=0u;c<D;++c)q[c]=static_cast<double>(state[c*cells+cell]);
			std::array<double,13> rows={{}};
			Record().AdmissibilityRowValuesV2(q.data(),q.size(),rows.data(),rows.size());
			std::array<float,D> qf=CellOf(state,cells,cell);
			const double mass=FireManifoldV2MassBlockScale<double>(q.data(),static_cast<double>(nu));
			std::array<double,16> b64={{}};for(std::size_t i=0u;i<16u;++i)b64[i]=bounds[i];
			const double energy=FireManifoldV2EnergyBlockScale<double>(q.data(),b64.data());
			(void)qf;
			for(std::size_t row=0u;row<13u;++row){
				const double relative=rows[row]/(row<11u?mass:energy);
				if(relative>worst){worst=relative;if(worstRow)*worstRow=row;}
			}
		}
		return worst;
	}

	void RowsAndScalesMatchTheRecord()
	{
		std::array<float,16> bounds={{}};Bounds(bounds);
		const float nu=static_cast<float>(Record().WaterProductMassPerFuelMass());
		const FireAdmissibilityBoundsV2& rows=Record().AdmissibilityBoundsV2();
		Check(rows.coefficients.size()==13u*D,"the V2 record carries 13 x 11 admissibility rows");
		bool rowsAgree=true,massAgree=true,energyAgree=true;
		std::uint32_t seed=12345u;
		auto next=[&](){seed=seed*1664525u+1013904223u;return static_cast<float>((seed>>8)%20001u)/10000.0f-1.0f;};
		for(unsigned int trial=0u;trial<200u&&rows.coefficients.size()==13u*D;++trial){
			std::array<float,D> q={{}};
			for(std::size_t c=0u;c<D;++c)q[c]=next()*(c==10u?2.0e6f:3.0f);
			std::array<double,D> q64={{}};for(std::size_t c=0u;c<D;++c)q64[c]=q[c];
			std::array<double,13> reference={{}};
			Record().AdmissibilityRowValuesV2(q64.data(),q64.size(),reference.data(),reference.size());
			for(std::size_t row=0u;row<13u;++row){
				double scale=0.0;
				for(std::size_t c=0u;c<D;++c)scale+=std::fabs(rows.coefficients[row*D+c]*q64[c]);
				const double value=static_cast<double>(FireProductionScalarFCTV2Inequality(
					q.data(),row,nu,bounds.data()));
				// Binary32 evaluation of a <= 11-term dot product with binary32-rounded
				// coefficients: gamma_12 of the term magnitudes plus coefficient rounding.
				const double bound=(13.0*std::ldexp(1.0,-24))*scale*1.01+1e-30;
				if(!(std::fabs(value-reference[row])<=bound))rowsAgree=false;
			}
			massAgree=massAgree&&FireProductionScalarFCTV2MassBlockScale(q.data(),nu)==
				FireManifoldV2MassBlockScale<float>(q.data(),nu);
			energyAgree=energyAgree&&FireProductionScalarFCTV2EnergyBlockScale(q.data(),bounds.data())==
				FireManifoldV2EnergyBlockScale<float>(q.data(),bounds.data());
		}
		Check(rowsAgree,"the 13 V2 FCT rows equal the V2 record's admissibility rows (binary64 reference)");
		Check(massAgree&&energyAgree,
			"the FCT mass-block and energy-block scales are the descriptor's shared scales, bit for bit");
	}

	// The exact ledger of one scalar solve for component c: (1) a bit-for-bit
	// binary32 replay of the accepted field from beginning, source and the face
	// arrays (the solve's own expression order), (2) the long double sum of the
	// exact cell updates against the boundary ledger (closed/periodic: zero; open
	// or bed faces: the lower-minus-upper boundary fluxes), and (3) the binary64
	// drift sum(after) - sum(before) - source - boundary against the a-priori
	// rounding bound 19 u per cell operand magnitude.  The long double sum of
	// about 10^4 exact binary32 products rounds at 2^-64 each: 1e-13 relative.
	struct LedgerReport
	{
		bool replayExact=true;
		double telescoping=0.0,drift=0.0,bound=0.0;
		bool Passed() const { return replayExact&&telescoping<=1.0e-13&&std::fabs(drift)<=bound; }
	};

	LedgerReport Ledger(const FireProductionProjectionShape& s,
		const std::array<FireProductionProjectionBoundary,6>& boundary,const float dt,
		const std::vector<float>& beginning,const std::vector<float>& source,
		const FireProductionScalarFCTResult& r,const std::size_t c)
	{
		LedgerReport report;
		const std::size_t cells=s.CellCount(),all=r.lowFlux.size()/D;
		const float scale=dt/s.cellWidthM;
		const long double ls=static_cast<long double>(scale);
		long double exactSum=0.0L,expected=0.0L,magnitudeSum=0.0L;
		double accepted=0.0,before=0.0;
		for(std::size_t cell=0u;cell<cells;++cell){
			const std::size_t x=cell%s.nx,y=(cell/s.nx)%s.ny,z=cell/(s.nx*s.ny);
			const float b=beginning[c*cells+cell],q=source[c*cells+cell];
			float low=b+q;
			long double exact=static_cast<long double>(b)+static_cast<long double>(q);
			double magnitude=std::fabs(static_cast<double>(b))+std::fabs(static_cast<double>(q));
			std::array<std::size_t,3> lower={{}},upper={{}};
			for(unsigned int axis=0u;axis<3u;++axis){
				std::size_t ux=x,uy=y,uz=z;if(axis==0u)++ux;else if(axis==1u)++uy;else ++uz;
				lower[axis]=r.packedFaceOffset[axis]+Face(s,axis,x,y,z);
				upper[axis]=r.packedFaceOffset[axis]+Face(s,axis,ux,uy,uz);
				low+=scale*(r.lowFlux[c*all+lower[axis]]-r.lowFlux[c*all+upper[axis]]);
				exact+=ls*(static_cast<long double>(r.lowFlux[c*all+lower[axis]])-
					static_cast<long double>(r.lowFlux[c*all+upper[axis]]));
				magnitude+=static_cast<double>(scale)*(std::fabs(r.lowFlux[c*all+lower[axis]])+
					std::fabs(r.lowFlux[c*all+upper[axis]]));
			}
			float value=low;
			for(unsigned int axis=0u;axis<3u;++axis){
				const float al=r.sharedFaceAlpha[axis][lower[axis]-r.packedFaceOffset[axis]];
				const float au=r.sharedFaceAlpha[axis][upper[axis]-r.packedFaceOffset[axis]];
				const float dl=r.fluxDelta[c*all+lower[axis]],du=r.fluxDelta[c*all+upper[axis]];
				value+=scale*(al*dl-au*du);
				exact+=ls*(static_cast<long double>(al)*static_cast<long double>(dl)-
					static_cast<long double>(au)*static_cast<long double>(du));
				magnitude+=static_cast<double>(scale)*(std::fabs(al*dl)+std::fabs(au*du));
			}
			report.replayExact=report.replayExact&&value==r.accepted[c*cells+cell];
			exactSum+=exact;magnitudeSum+=static_cast<long double>(magnitude);
			expected+=static_cast<long double>(b)+static_cast<long double>(q);
			accepted+=static_cast<double>(r.accepted[c*cells+cell]);
			before+=static_cast<double>(b)+static_cast<double>(q);
			report.bound+=19.0*std::ldexp(1.0,-24)*(magnitude+std::fabs(static_cast<double>(value)));
		}
		// The boundary ledger: non-periodic domain faces (lower faces enter,
		// upper faces leave).
		long double boundaryNet=0.0L;
		for(unsigned int axis=0u;axis<3u;++axis){
			if(boundary[2u*axis]==FireProductionProjectionPeriodic)continue;
			const std::size_t extent=axis==0u?s.nx:(axis==1u?s.ny:s.nz);
			const std::size_t aEnd=axis==0u?s.ny:s.nx,bEnd=axis==2u?s.ny:s.nz;
			for(std::size_t second=0u;second<bEnd;++second)for(std::size_t first=0u;first<aEnd;++first)
				for(unsigned int high=0u;high<2u;++high){
					std::size_t x=0u,y=0u,z=0u;
					if(axis==0u){x=high?extent:0u;y=first;z=second;}
					if(axis==1u){x=first;y=high?extent:0u;z=second;}
					if(axis==2u){x=first;y=second;z=high?extent:0u;}
					const std::size_t face=Face(s,axis,x,y,z),packed=r.packedFaceOffset[axis]+face;
					const long double g=static_cast<long double>(r.lowFlux[c*all+packed])+
						static_cast<long double>(r.sharedFaceAlpha[axis][face])*
						static_cast<long double>(r.fluxDelta[c*all+packed]);
					boundaryNet+=high?-ls*g:ls*g;
				}
		}
		expected+=boundaryNet;
		report.telescoping=static_cast<double>(std::fabs(exactSum-expected)/
			std::max(1.0L,magnitudeSum));
		report.drift=accepted-before-static_cast<double>(boundaryNet);
		return report;
	}

	void AdversarialRowsHold()
	{
		// CFL 0.15 per face: the low-order update stays positive (six outflows < 1).
		Fixture f=MakeFixture(8u,FireProductionProjectionWall,0.0015f);
		FireProductionScalarFCTV2Request& r=f.request;
		const std::size_t n=r.shape.nx;
		// Random admissible tuples: every species independently either O(1) or a
		// 1e-9 sliver, the two stream densities below the carrier row, and
		// temperatures anywhere in [260, 4900] K.  Neighbouring tuples are not on
		// one affine manifold, so the per-coordinate MC slopes of the nullspace
		// reconstruction overshoot the slivers; the 13-row limiter must stop them.
		std::uint32_t seed=2026u;
		auto uniform=[&](){seed=seed*1664525u+1013904223u;return static_cast<double>(seed>>8)/16777216.0;};
		for(std::size_t cell=0u;cell<f.cells;++cell){
			std::array<double,8> species={{}};double total=0.0;
			for(double& value:species){value=uniform()<0.35?1.0e-9:0.05+uniform();total+=value;}
			SetCell(f,cell,Tuple(species,0.3*total*uniform(),0.3*total*uniform(),260.0+4640.0*uniform()));
		}
		// Random face velocities of magnitude 5 m/s (CFL 0.15 per face).
		for(unsigned int axis=0u;axis<3u;++axis)
			for(std::size_t z=0u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<n;++x){
				const std::size_t coordinate=axis==0u?x:(axis==1u?y:z);
				if(coordinate==0u)continue;   // the lower wall face stays closed
				r.frozenVelocityMPerS[axis][Face(r.shape,axis,x,y,z)]=uniform()<0.5?-5.0f:5.0f;
			}
		FireProductionScalarFCTV2Result result;std::string error;
		const bool solved=EvaluateFireProductionScalarFCTV2CPU(r,result,&error);
		if(!solved)std::printf("adversarial detail: %s\n",error.c_str());
		std::size_t worstRow=0u;
		const double accepted=solved?WorstRowExcess(result.accepted,f.cells,r.nuH2OMass,r.enthalpyBoundsJPerKG,&worstRow):1.0;
		// The unlimited high-order update, recomputed here (alpha = 1 everywhere).
		std::vector<float> unlimited=solved?result.lowState:std::vector<float>();
		const float scale=r.timeStepS/r.shape.cellWidthM;
		if(solved)for(std::size_t cell=0u;cell<f.cells;++cell){
			const std::size_t x=cell%n,y=(cell/n)%n,z=cell/(n*n);
			for(std::size_t c=0u;c<D;++c){
				float value=unlimited[c*f.cells+cell];
				for(unsigned int axis=0u;axis<3u;++axis){
					std::size_t ux=x,uy=y,uz=z;if(axis==0u)++ux;if(axis==1u)++uy;if(axis==2u)++uz;
					const std::size_t offset=result.packedFaceOffset[axis];
					const std::size_t lower=offset+Face(r.shape,axis,x,y,z),upper=offset+Face(r.shape,axis,ux,uy,uz);
					const std::size_t all=result.lowFlux.size()/D;
					value+=scale*(result.fluxDelta[c*all+lower]-result.fluxDelta[c*all+upper]);
				}
				unlimited[c*f.cells+cell]=value;
			}
		}
		std::size_t unlimitedRow=0u;
		const double unlimitedExcess=solved?WorstRowExcess(unlimited,f.cells,r.nuH2OMass,r.enthalpyBoundsJPerKG,&unlimitedRow):-1.0;
		float minimumAlpha=1.0f;
		for(unsigned int axis=0u;axis<3u;++axis)for(const float a:result.sharedFaceAlpha[axis])minimumAlpha=std::min(minimumAlpha,a);
		std::printf("adversarial: accepted worst relative row %.3e (row %u), unlimited %.3e (row %u), min alpha %.3g\n",
			accepted,static_cast<unsigned int>(worstRow),unlimitedExcess,static_cast<unsigned int>(unlimitedRow),
			static_cast<double>(minimumAlpha));
		Check(solved&&accepted<=static_cast<double>(r.feasibilityFactor),
			"adversarial 13-row FCT keeps every row of every accepted cell inside the r60 envelope");
		Check(solved&&unlimitedExcess>static_cast<double>(r.feasibilityFactor)&&minimumAlpha<1.0f,
			"the adversarial step needs the limiter: the unlimited update breaks a row (red reference)");
		// The low-order envelope refusal names its row (CPU ReportFCTRefusal).
		Fixture bad=MakeFixture(4u,FireProductionProjectionWall,0.004f);
		for(std::size_t cell=0u;cell<bad.cells;++cell)SetCell(bad,cell,HumidAir(1.0,0.01,300.0));
		bad.request.beginning[1u*bad.cells+5u]=-0.5f;   // row 1 (and 0) broken in one cell
		FireProductionScalarFCTV2Result refused;
		const bool refusedSolved=EvaluateFireProductionScalarFCTV2CPU(bad.request,refused,&error);
		Check(!refusedSolved&&error.find("row 1 cell 5")!=std::string::npos,
			"a low state outside row 1 is refused with its row and cell named: "+error);
	}

	void PlumeCommutingIdentityAndConservation()
	{
		// A 360 K flue-gas plume carrying H2O(l) rises through 300 K humid air in a
		// triply periodic box (closed for conservation), with a return flow
		// outside the column and a uniform cross wind.
		Fixture f=MakeFixture(12u,FireProductionProjectionPeriodic,0.01f);
		FireProductionScalarFCTV2Request& r=f.request;
		const std::size_t n=r.shape.nx;
		for(std::size_t z=0u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<n;++x){
			const double dx=static_cast<double>(x)-5.5,dy=static_cast<double>(y)-5.5;
			const bool plume=dx*dx+dy*dy<9.0&&z>=2u&&z<8u;
			SetCell(f,Cell(r.shape,x,y,z),plume?FlueGas(0.98,0.004*static_cast<double>(1u+z%3u),360.0):
				HumidAir(1.16,0.008,300.0));
		}
		// Moving: upward 1.2 m/s inside the plume column, a cross wind in x.
		for(std::size_t z=0u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<=n;++x)
			r.frozenVelocityMPerS[0][Face(r.shape,0u,x,y,z)]=0.4f;
		for(std::size_t z=0u;z<=n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<n;++x){
			const double dx=static_cast<double>(x)-5.5,dy=static_cast<double>(y)-5.5;
			r.frozenVelocityMPerS[2][Face(r.shape,2u,x,y,z)]=dx*dx+dy*dy<9.0?1.2f:-0.3f;
		}
		FireProductionScalarFCTV2Result result;std::string error;
		const bool solved=EvaluateFireProductionScalarFCTV2CPU(r,result,&error);
		if(!solved)std::printf("plume detail: %s\n",error.c_str());
		const float unit=0x1p-24f,gamma128=(128.0f*unit)/(1.0f-128.0f*unit);
		const bool commuting=solved&&result.commutingIdentityAvailable&&
			result.maximumCommutingResidualKGPerM3<=gamma128*result.commutingIdentityScaleKGPerM3;
		std::printf("plume: commuting residual %.3e scale %.3e bound %.3e\n",
			static_cast<double>(result.maximumCommutingResidualKGPerM3),
			static_cast<double>(result.commutingIdentityScaleKGPerM3),
			static_cast<double>(gamma128*result.commutingIdentityScaleKGPerM3));
		Check(commuting,"commutingIdentityPassed on the moving 360 K flue-gas plume (total-mixture carrier)");
		// No failure 64u/128u analogue: every accepted cell satisfies all 13 rows
		// (mass block row 1, energy block rows 11..12) at the shared scales.
		Check(solved&&WorstRowExcess(result.accepted,f.cells,r.nuH2OMass,r.enthalpyBoundsJPerKG)<=
			static_cast<double>(r.feasibilityFactor),
			"the plume's accepted states satisfy rows 0..12 at the shared scales (no 64u/128u refusal)");
		// The H2O(l) moved with the mixture (the plume carries it up).
		double liquidMoved=0.0;
		for(std::size_t cell=0u;solved&&cell<f.cells;++cell)liquidMoved+=std::fabs(
			static_cast<double>(result.accepted[9u*f.cells+cell])-static_cast<double>(r.beginning[9u*f.cells+cell]));
		Check(liquidMoved>1.0e-4,"H2O(l) is transported by the plume step");
		// Conservation on the closed periodic domain, every component including the
		// energy row: the accepted field replays bit for bit from its face fluxes,
		// and those fluxes telescope exactly (long double) to the boundary ledger.
		bool conserved=solved;
		for(std::size_t c=0u;solved&&c<D;++c){
			const LedgerReport ledger=Ledger(r.shape,r.boundary,r.timeStepS,r.beginning,r.sourceDelta,result,c);
			conserved=conserved&&ledger.Passed();
			if(c<2u||c>=9u)std::printf("conservation component %u: drift %.3e (a-priori bound %.3e), telescoping %.3e, replay %s\n",
				static_cast<unsigned int>(c),ledger.drift,ledger.bound,ledger.telescoping,ledger.replayExact?"exact":"DIFFERS");
		}
		Check(conserved,"Z_f, Z_w, all eight species and H_s are conserved on the closed domain (exact replay, exact telescoping)");
	}

	void BedInjectsImposedFlux()
	{
		Fixture f=MakeFixture(6u,FireProductionProjectionWall,0.01f);
		FireProductionScalarFCTV2Request& r=f.request;
		const std::size_t n=r.shape.nx;
		for(std::size_t cell=0u;cell<f.cells;++cell)SetCell(f,cell,HumidAir(1.1,0.01,320.0));
		r.boundary[5]=FireProductionProjectionPressureOpen;
		FireProductionBottomBedV2& bed=r.bottomBed;
		bed.inletMask.assign(n*n,0u);bed.fuelMassFluxKGPerM2S.assign(n*n,0.0f);
		bed.waterMassFluxKGPerM2S.assign(n*n,0.0f);bed.thermalFluxWPerM2.assign(n*n,0.0f);
		const std::size_t inlet=2u*n+3u,wall=4u*n+1u;
		bed.inletMask[inlet]=1u;
		bed.fuelMassFluxKGPerM2S[inlet]=0.0137f;bed.waterMassFluxKGPerM2S[inlet]=0.0071f;
		bed.thermalFluxWPerM2[inlet]=5123.75f;
		bed.thermalFluxWPerM2[wall]=-812.5f;   // a quenched (cooling) wall face
		// A fuel-laden bed cell and a light injection (u_z ~ 3 m/s): the carrier
		// u_z Q(cell 0) dwarfs F_imposed, so carrier + (F_imposed - carrier) does
		// not round back to F_imposed; only the explicit low = high override does.
		{
			const std::size_t cell=Cell(r.shape,3u,2u,0u);
			const auto rich=Tuple({{0.3,0.233,0.767,0.0,0.011,0.0,0.0,0.0}},0.3,0.011,320.0);
			SetCell(f,cell,rich);
		}
		const float rhoInj=0.007f;
		r.frozenVelocityMPerS[2][inlet]=(0.0137f+0.0071f)/rhoInj;
		FireProductionScalarPhysicalFluxPrerequisiteV2Request physical;
		physical.shape=r.shape;physical.boundary=r.boundary;physical.conservativeValues=r.beginning;
		physical.temperatureK.assign(f.cells,320.0f);
		physical.diffusivityM2PerS.assign(f.cells,0.0f);physical.conductivityWPerMK.assign(f.cells,0.0f);
		physical.frozenVelocityMPerS=r.frozenVelocityMPerS;
		for(std::size_t c=0u;c<D;++c)physical.ambient[c]=r.ambient[c]=r.beginning[c*f.cells];
		physical.ambientTemperatureK=320.0f;physical.pressureOpenInflow=r.pressureOpenInflow;
		physical.bottomBed=bed;
		FireProductionScalarHeunFluxStageV2 stage;FireProductionScalarFCTV2Result result;std::string error;
		const bool composed=ComposeFireProductionScalarHeunFluxStageV2CPU(
			FireProductionScalarHeunFluxRole::R0,r,physical,stage,&error);
		if(!composed)std::printf("bed compose detail: %s\n",error.c_str());
		const bool solved=composed&&SolveFireProductionScalarHeunFluxStageV2CPU(r,stage,result,&error);
		if(composed&&!solved)std::printf("bed solve detail: %s\n",error.c_str());
		// F_imposed by hand: [j_f, m_w, j_f, 0, 0, 0, m_w, 0, 0, 0, q].
		const float imposed[D]={0.0137f,0.0071f,0.0137f,0.0f,0.0f,0.0f,0.0071f,0.0f,0.0f,0.0f,5123.75f};
		bool exactFace=solved;
		const std::size_t all=solved?stage.compositeFluxPair.lowFlux.size()/D:0u;
		const std::size_t packed=solved?stage.compositeFluxPair.packedFaceOffset[2]+inlet:0u;
		for(std::size_t c=0u;solved&&c<D;++c)
			exactFace=exactFace&&stage.compositeFluxPair.lowFlux[c*all+packed]==imposed[c]&&
				stage.compositeFluxPair.fluxDelta[c*all+packed]==0.0f;
		Check(exactFace,"the masked bed face's composite flux is F_imposed exactly (low = high)");
		// The carrier subtraction itself: physical = F_imposed - u_z Q(cell 0) and
		// physicalGas = (j_f + m_w) - u_z rho_g,0.
		const std::size_t bedCell=Cell(r.shape,3u,2u,0u);
		const float uz=r.frozenVelocityMPerS[2][inlet];
		float rhoG=0.0f;for(std::size_t c=2u;c<8u;++c)rhoG+=r.beginning[c*f.cells+bedCell];
		Check(solved&&stage.physicalMassFluxKGPerM2S[4u*all+packed]==0.0f-uz*r.beginning[4u*f.cells+bedCell]&&
			stage.physicalGasFluxKGPerM2S[2][inlet]==(0.0137f+0.0071f)-uz*rhoG,
			"bed physical flux is F_imposed minus the carrier; physicalGas is (j_f + m_w) - u_z rho_g,0");
		// The cell above the inlet receives dt/dx F_imposed (hand computation in
		// binary64; three binary32 roundings).  Its other faces are closed (u = 0,
		// D = k = 0), so nothing else enters.
		bool injected=solved;
		const double ratio=static_cast<double>(r.timeStepS/r.shape.cellWidthM);
		for(std::size_t c=0u;solved&&c<D;++c){
			const double b=r.beginning[c*f.cells+bedCell];
			const double expected=b+ratio*static_cast<double>(imposed[c])-
				ratio*static_cast<double>(stage.compositeFluxPair.lowFlux[c*all+
				stage.compositeFluxPair.packedFaceOffset[2]+Face(r.shape,2u,3u,2u,1u)]);
			const double got=result.accepted[c*f.cells+bedCell];
			const double tolerance=4.0*std::ldexp(1.0,-24)*(std::fabs(b)+std::fabs(ratio*imposed[c])+1e-30);
			if(!(std::fabs(got-expected)<=tolerance))injected=false;
		}
		Check(injected,"the bed cell receives exactly dt/dx F_imposed (hand computation)");
		// The wall face carries q only: its cell's masses are unchanged, its energy
		// gains dt/dx q.
		const std::size_t wallCell=Cell(r.shape,1u,4u,0u);
		bool wallOnly=solved;
		for(std::size_t c=0u;solved&&c<10u;++c)
			wallOnly=wallOnly&&result.accepted[c*f.cells+wallCell]==r.beginning[c*f.cells+wallCell];
		const double wallEnergy=solved?static_cast<double>(result.accepted[10u*f.cells+wallCell]):0.0;
		const double wallExpected=static_cast<double>(r.beginning[10u*f.cells+wallCell])+ratio*(-812.5);
		Check(wallOnly&&std::fabs(wallEnergy-wallExpected)<=4.0*std::ldexp(1.0,-24)*std::fabs(wallExpected),
			"an unmasked bed face writes only its thermal flux (Wall physicalEnergy before the early return)");
		// A mask that disagrees with (j_f > 0) || (m_w > 0) fails closed.
		FireProductionScalarFCTV2Request wrong=r;wrong.bottomBed.inletMask[inlet]=0u;
		FireProductionScalarFCTV2Result ignored;
		Check(!EvaluateFireProductionScalarFCTV2CPU(wrong,ignored,&error),
			"a bed mask that is not (j_f > 0) || (m_w > 0) is refused");
	}

	void MolecularTransport()
	{
		FireProductionMolecularTransportV2Request request;
		request.shape.nx=request.shape.ny=request.shape.nz=4u;request.shape.cellWidthM=0.05f;
		const std::size_t cells=64u;
		request.conservativeValues.assign(D*cells,0.0f);request.temperatureK.assign(cells,700.0f);
		for(unsigned int axis=0u;axis<3u;++axis)request.velocityMPerS[axis].assign(
			FireProductionProjectionFaceCount(request.shape,axis),0.0f);
		request.dns=true;
		// Same gas in every cell; cell 1 also carries 0.5 kg/m^3 of H2O(l), cell 2
		// is at 4000 K and cell 3 at 3000 K (the transport domain's top).
		for(std::size_t cell=0u;cell<cells;++cell){
			std::array<double,D> q=HumidAir(0.5,0.02,700.0);
			if(cell==1u)q[9]=0.5;
			for(std::size_t c=0u;c<D;++c)request.conservativeValues[c*cells+cell]=static_cast<float>(q[c]);
		}
		request.temperatureK[2]=4000.0f;request.temperatureK[3]=3000.0f;
		FireProductionMolecularTransportV2Result result;std::string error;
		const bool ok=EvaluateFireProductionMolecularTransportV2CPU(request,result,&error);
		if(!ok)std::printf("molecular detail: %s\n",error.c_str());
		Check(ok&&result.molecularViscosityPaS[1]==result.molecularViscosityPaS[0]&&
			result.totalDensityKGPerM3[1]>result.totalDensityKGPerM3[0],
			"H2O(l) leaves the gas viscosity unchanged and adds to rho_tot");
		const double ratio=ok?static_cast<double>(result.molecularKinematicViscosityM2PerS[0])/
			static_cast<double>(result.molecularKinematicViscosityM2PerS[1]):0.0;
		const double densityRatio=ok?result.totalDensityKGPerM3[1]/result.totalDensityKGPerM3[0]:1.0;
		Check(ok&&std::fabs(ratio/densityRatio-1.0)<=4.0e-7,
			"nu_mol = mu / rho_tot: heavy mist lowers nu by rho_tot (no inflation)");
		Check(ok&&result.molecularViscosityPaS[2]==result.molecularViscosityPaS[3],
			"V2 transport lookups clamp at 3000 K inside the 5000 K state domain");
		// D_mol = mu/(rho_tot Sc) with Sc = 0.7 (DNS: no eddy part).
		bool diffusivityOK=ok;
		for(std::size_t cell=0u;ok&&cell<2u;++cell)
			diffusivityOK=diffusivityOK&&std::fabs(static_cast<double>(result.diffusivityM2PerS[cell])/
				(result.molecularViscosityPaS[cell]/(result.totalDensityKGPerM3[cell]*0.7))-1.0)<=2.0e-7;
		Check(diffusivityOK,"D_mol = mu_mol / (rho_tot Sc), Sc = 0.7, in clear and misty cells");
		// The eddy heat flux carries the whole mixture's heat capacity: with a
		// sheared velocity field, (k_eff - k) Pr_t / nu_t = sum_s rho_s c_p,s.
		{
			FireProductionMolecularTransportV2Request sheared=request;sheared.dns=false;
			sheared.temperatureK.assign(cells,700.0f);
			// A pseudo-random 3D field (Vreman vanishes for a pure 1D shear).
			std::uint32_t seed=7u;
			for(unsigned int axis=0u;axis<3u;++axis)for(float& value:sheared.velocityMPerS[axis]){
				seed=seed*1664525u+1013904223u;value=static_cast<float>(seed>>8)/16777216.0f*2.0f-1.0f;}
			FireProductionMolecularTransportV2Result eddy;
			const bool eddyOK=EvaluateFireProductionMolecularTransportV2CPU(sheared,eddy,&error);
			const FireSimulationTransportRecord& transport=FireSimulationTransportRecord::ForFuel(Record());
			std::array<double,8> cp={{}};Record().CpBySpeciesOrderJPerKGK(700.0,cp.data(),cp.size());
			bool heatCapacityOK=eddyOK;std::size_t checked=0u;
			for(std::size_t cell=0u;eddyOK&&cell<cells;++cell){
				double heatCapacity=0.0,gas=0.0;std::array<double,6> fraction={{}};
				for(std::size_t sp=0u;sp<8u;++sp){
					const double rho=std::max(0.0,static_cast<double>(sheared.conservativeValues[(2u+sp)*cells+cell]));
					heatCapacity+=rho*cp[sp];if(sp<6u){fraction[sp]=rho;gas+=rho;}}
				for(double& value:fraction)value/=gas;
				double mu=0.0,k=0.0;
				transport.MixturePropertiesBySpeciesOrder(fraction.data(),fraction.size(),Record(),700.0,mu,k);
				const double molecularD=mu/(eddy.totalDensityKGPerM3[cell]*0.7);
				const double nuT=(static_cast<double>(eddy.diffusivityM2PerS[cell])-molecularD)*transport.TurbulentSchmidt();
				if(!(nuT>1.0e-6))continue;
				++checked;
				const double implied=(static_cast<double>(eddy.conductivityWPerMK[cell])-k)*
					transport.TurbulentPrandtl()/nuT;
				if(std::fabs(implied/heatCapacity-1.0)>1.0e-3)std::printf("eddy cell %zu: implied %.9g heat capacity %.9g nu_t %.3g\n",
					cell,implied,heatCapacity,nuT);
				heatCapacityOK=heatCapacityOK&&std::fabs(implied/heatCapacity-1.0)<=1.0e-3;
			}
			Check(heatCapacityOK&&checked>0u,
				"eddy conductivity = k + (sum rho_s c_p,s) nu_t / Pr_t (whole-mixture heat capacity)");
		}
		request.temperatureK[2]=5001.0f;
		Check(!EvaluateFireProductionMolecularTransportV2CPU(request,result,&error),
			"a temperature outside the V2 state domain is refused");
	}

	// ---------------------------------------------------------------------
	// Step-level V2 gates (AdvanceFireProductionProjectedHeunV2CPU with Lane A's
	// accepted-state EOS through FireRun::MakeFireProductionV2AcceptedStateEOS).
	// ---------------------------------------------------------------------

	FireManifoldDescriptor Manifold()
	{
		FireManifoldDescriptor manifold;
		FireManifoldDescriptor::Build(Record(),FireSimulationTransportRecord::ForFuel(Record()),manifold);
		return manifold;
	}

	FireProductionProjectedHeunV2Request StepRequest(std::size_t n,FireProductionProjectionBoundary kind,float dt)
	{
		Fixture f=MakeFixture(n,kind,dt);
		FireProductionProjectedHeunV2Request r;
		r.scalarContract=f.request;
		r.scalarContract.beginning.clear();r.scalarContract.sourceDelta.clear();
		for(auto& v:r.scalarContract.frozenVelocityMPerS)v.clear();
		const std::size_t cells=f.cells;
		r.beginningConservativeValues.assign(D*cells,0.0f);
		r.beginningTemperatureK.assign(cells,300.0f);
		r.sourceDelta.assign(D*cells,0.0f);
		r.divergenceTargetPerS.assign(cells,0.0f);
		for(unsigned int axis=0u;axis<3u;++axis)
			r.beginningMomentumKGPerM2S[axis].assign(FireProductionProjectionFaceCount(f.request.shape,axis),0.0f);
		r.forceContract.vremanCoefficient=0.07f;
		r.forceContract.gravityMPerS2={{0.0f,0.0f,-9.80665f}};
		return r;
	}

	void SetStepCell(FireProductionProjectedHeunV2Request& r,std::size_t cell,const std::array<double,D>& q,double t)
	{
		const std::size_t cells=r.scalarContract.shape.CellCount();
		for(std::size_t c=0u;c<D;++c)r.beginningConservativeValues[c*cells+cell]=static_cast<float>(q[c]);
		r.beginningTemperatureK[cell]=static_cast<float>(t);
	}

	float TotalOf(const std::array<double,D>& q)
	{
		float total=0.0f;for(std::size_t c=2u;c<10u;++c)total+=static_cast<float>(q[c]);return total;
	}

	// A condensation (delta > 0) or evaporation (delta < 0) source in every
	// cell: H2O -> H2O(l) with H_s += delta L_v(T_ref) (§4.1.3), and its S_div
	// from the V2 expansion tangent at the cell temperature.
	void PhaseChangeSource(FireProductionProjectedHeunV2Request& r,double delta)
	{
		const std::size_t cells=r.scalarContract.shape.CellCount();
		const double latent=Record().LiquidWaterLatentHeatReferenceJPerKG();
		for(std::size_t cell=0u;cell<cells;++cell){
			std::array<double,D> state={{}},rate={{}};
			for(std::size_t c=0u;c<D;++c)state[c]=r.beginningConservativeValues[c*cells+cell];
			r.sourceDelta[6u*cells+cell]=static_cast<float>(-delta);
			r.sourceDelta[9u*cells+cell]=static_cast<float>(delta);
			r.sourceDelta[10u*cells+cell]=static_cast<float>(delta*latent);
			for(std::size_t c=0u;c<D;++c)rate[c]=static_cast<double>(r.sourceDelta[c*cells+cell])/
				static_cast<double>(r.scalarContract.timeStepS);
			double s=0.0;
			FireProductionV2DivergenceFromDiscreteRate(Record(),state.data(),rate.data(),
				static_cast<double>(r.beginningTemperatureK[cell]),s);
			r.divergenceTargetPerS[cell]=static_cast<float>(s);
		}
	}

	bool RunSteps(FireProductionProjectedHeunV2Request& r,int steps,const char* label,
		std::vector<FireProductionProjectedHeunV2Result>* results=0)
	{
		const FireProductionV2TemperatureInversion eos=
			FireRun::MakeFireProductionV2AcceptedStateEOS(Manifold(),250.0,5000.0);
		for(int step=0;step<steps;++step){
			r.sourceIdentity=FireProductionV2SourceIdentity(r);
			FireProductionProjectedHeunV2Result result;std::string error;
			if(!AdvanceFireProductionProjectedHeunV2CPU(r,eos,result,&error)){
				std::printf("%s step %d detail: %s\n",label,step,error.c_str());return false;}
			// The ledger of this step's Heun solve, every component.
			bool ledgerOK=true;double worstDrift=0.0;
			for(std::size_t c=0u;c<D;++c){
				const LedgerReport ledger=Ledger(r.scalarContract.shape,r.scalarContract.boundary,
					r.scalarContract.timeStepS,r.beginningConservativeValues,r.sourceDelta,result.scalar,c);
				if(!ledger.Passed())std::printf("%s step %d component %u: replay %d telescoping %.3g drift %.3g bound %.3g\n",
					label,step,static_cast<unsigned int>(c),ledger.replayExact?1:0,ledger.telescoping,ledger.drift,ledger.bound);
				ledgerOK=ledgerOK&&ledger.Passed();
				worstDrift=std::max(worstDrift,ledger.bound>0.0?std::fabs(ledger.drift)/ledger.bound:0.0);
			}
			if(!ledgerOK){std::printf("%s step %d ledger fails\n",label,step);return false;}
			if(results)results->push_back(result);
			r.beginningConservativeValues=result.acceptedConservativeValues;
			r.beginningTemperatureK=result.acceptedTemperatureK;
			r.beginningMomentumKGPerM2S=result.acceptedMomentumKGPerM2S;
			if(step==steps-1)std::printf("%s: %d steps, V-cycles %u/%u/%u, worst drift/bound %.3g, carrier ratio %.3g\n",
				label,steps,result.projectionVCycles[0],result.projectionVCycles[1],result.projectionVCycles[2],
				worstDrift,static_cast<double>(result.maximumCarrierMismatchRatio));
		}
		return true;
	}

	void DivergenceTangentMatchesFiniteDifference()
	{
		// d ln(p/p0)/dt against central differences of Lane A's p/p0 inversion.
		auto q=HumidAir(1.1,0.02,330.0);q[9]=0.003;q[1]+=0.003;
		std::array<double,8> h={{}};Record().SensibleEnthalpiesBySpeciesOrderJPerKG(330.0,h.data(),8u);
		q[10]+=0.003*h[7];
		// An A_3s-consistent rate: a 1 % compression of the whole tuple, a phase
		// change H2O -> H2O(l) and a heat input.
		std::array<double,D> rate={{}};
		for(std::size_t c=0u;c<D;++c)rate[c]=0.01*q[c];
		rate[6]-=0.002;rate[9]+=0.002;rate[10]+=4000.0;
		double tangent=0.0;std::string error;
		const bool ok=FireProductionV2DivergenceFromDiscreteRate(Record(),q.data(),rate.data(),330.0,tangent,&error);
		auto lnp=[&](double e){std::array<double,D> s=q;for(std::size_t c=0u;c<D;++c)s[c]+=e*rate[c];
			double t=0.0,p=0.0;FireSim::InvertAcceptedConservativeStateV2(Record(),s.data(),s.size(),250.0,5000.0,
				FireStateProducerPrecision::Binary32,t,p);return std::log(p);};
		const double epsilon=1.0e-3;
		const double finite=(lnp(epsilon)-lnp(-epsilon))/(2.0*epsilon);
		std::printf("divergence tangent %.9g finite difference %.9g\n",tangent,finite);
		Check(ok&&std::fabs(tangent/finite-1.0)<=1.0e-5,
			"the V2 expansion tangent equals d ln(p/p0)/dt of Lane A's inversion (central difference)");
	}

	void StepTargetAuthority()
	{
		// (a) r70: a uniformly over-pressured humid box (p/p0 ~ 1.3) with an open top
		// and no motion: f_N = 0, so each stage target is exactly the tail drain of
		// the candidate's p/p0, computed here independently from Lane A's inversion.
		{
			auto r=StepRequest(6u,FireProductionProjectionWall,0.005f);
			r.scalarContract.boundary[5]=FireProductionProjectionPressureOpen;
			const std::size_t cells=r.scalarContract.shape.CellCount();
			const auto q=HumidAir(1.255,0.01,300.0);
			for(std::size_t cell=0u;cell<cells;++cell)SetStepCell(r,cell,q,300.0);
			for(std::size_t c=0u;c<D;++c)r.scalarContract.ambient[c]=static_cast<float>(q[c]);
			r.forceContract.ambientDensityKGPerM3=TotalOf(q);
			r.forceContract.gravityMPerS2={{0.0f,0.0f,0.0f}};
			std::vector<FireProductionProjectedHeunV2Result> results;
			const bool ok=RunSteps(r,1,"r70 drain",&results);
			std::array<double,D> state={{}};for(std::size_t c=0u;c<D;++c)state[c]=static_cast<float>(q[c]);
			double t=0.0,p=0.0;
			FireSim::InvertAcceptedConservativeStateV2(Record(),state.data(),state.size(),250.0,5000.0,
				FireStateProducerPrecision::Binary32,t,p);
			const double drain=-(std::fabs(p-1.0)-0x1p-4)/0.005*(p>1.0?1.0:-1.0);
			const double got=ok?static_cast<double>(results[0].projectionTargetPerS[0][cells/2u]):0.0;
			std::printf("r70: p/p0 %.6f drain %.6g target %.6g\n",p,drain,got);
			Check(ok&&p>1.07&&std::fabs(got/drain-1.0)<=1.0e-5,
				"an over-pressured stage targets the r70 tail drain of its represented p/p0");
		}
		// (b) f_N: one hot cell (700 K) in a closed 300 K box, no source, no motion.
		// Conduction makes the hot cell contract and its neighbours expand; the
		// closed domain's target has zero mean.
		{
			auto r=StepRequest(6u,FireProductionProjectionWall,0.002f);
			const std::size_t cells=r.scalarContract.shape.CellCount(),n=6u;
			const auto cold=HumidAir(1.16,0.01,300.0),hot=HumidAir(0.5,0.01,700.0);
			const std::size_t centre=Cell(r.scalarContract.shape,3u,3u,3u),beside=Cell(r.scalarContract.shape,4u,3u,3u);
			for(std::size_t cell=0u;cell<cells;++cell)
				SetStepCell(r,cell,cell==centre?hot:cold,cell==centre?700.0:300.0);
			r.forceContract.ambientDensityKGPerM3=TotalOf(cold);
			r.forceContract.gravityMPerS2={{0.0f,0.0f,0.0f}};
			std::vector<FireProductionProjectedHeunV2Result> results;
			const bool ok=RunSteps(r,1,"conduction target",&results);
			double mean=0.0;
			if(ok)for(const float v:results[0].projectionTargetPerS[0])mean+=v;
			const double hotTarget=ok?results[0].projectionTargetPerS[0][centre]:0.0;
			const double besideTarget=ok?results[0].projectionTargetPerS[0][beside]:0.0;
			std::printf("conduction target: hot %.6g neighbour %.6g mean %.3g\n",hotTarget,besideTarget,mean/cells);
			Check(ok&&hotTarget<0.0&&besideTarget>0.0&&std::fabs(mean)<=1.0e-5*std::fabs(hotTarget),
				"the stage target carries the conduction expansion of f_N (hot contracts, neighbour expands, zero mean)");
			(void)n;
		}
	}

	void StepConservation()
	{
		// Closed box: fog (H2O(l) 2e-3 kg/m^3) in saturated 290 K air condensing
		// 1e-5 kg/m^3 per step, 4 steps; every component, energy included.
		{
			auto r=StepRequest(8u,FireProductionProjectionWall,0.004f);
			const std::size_t cells=r.scalarContract.shape.CellCount();
			for(std::size_t cell=0u;cell<cells;++cell){
				auto q=HumidAir(1.2,0.012+0.0005*static_cast<double>(cell%7u),290.0);
				q[9]=0.002;q[1]+=0.002;
				std::array<double,8> h={{}};Record().SensibleEnthalpiesBySpeciesOrderJPerKG(290.0,h.data(),8u);
				q[10]+=0.002*h[7];
				SetStepCell(r,cell,q,290.0);
			}
			r.forceContract.ambientDensityKGPerM3=1.2f;
			PhaseChangeSource(r,1.0e-5);
			Check(RunSteps(r,4,"closed fog box condensing"),
				"closed box, 4 V2 steps with condensation: exact ledgers (mass and energy), EOS-gated");
		}
		// Triply periodic box, evaporating, moving upward at 0.5 m/s (the
		// accepted-flux carrier, checked against the Heun solve on every face).
		{
			auto r=StepRequest(8u,FireProductionProjectionPeriodic,0.004f);
			r.centeredMomentumCarrier=false;
			const std::size_t cells=r.scalarContract.shape.CellCount();
			for(std::size_t cell=0u;cell<cells;++cell){
				auto q=HumidAir(1.15,0.01,300.0+5.0*static_cast<double>(cell%3u));
				q[9]=0.001*static_cast<double>(1u+cell%4u);q[1]+=q[9];
				std::array<double,8> h={{}};
				Record().SensibleEnthalpiesBySpeciesOrderJPerKG(300.0+5.0*static_cast<double>(cell%3u),h.data(),8u);
				q[10]+=q[9]*h[7];
				SetStepCell(r,cell,q,300.0+5.0*static_cast<double>(cell%3u));
			}
			std::vector<float> rhoTot;ComputeFireProductionTotalMixtureDensityV2CPU(r.scalarContract.shape,
				r.beginningConservativeValues,rhoTot);
			const auto& s=r.scalarContract.shape;
			for(std::size_t z=0u;z<=s.nz;++z)for(std::size_t y=0u;y<s.ny;++y)for(std::size_t x=0u;x<s.nx;++x){
				const std::size_t below=Cell(s,x,y,(z+s.nz-1u)%s.nz),above=Cell(s,x,y,z%s.nz);
				r.beginningMomentumKGPerM2S[2][Face(s,2u,x,y,z)]=0.5f*(0.5f*rhoTot[below]+0.5f*rhoTot[above]);
			}
			r.forceContract.ambientDensityKGPerM3=1.15f;
			r.forceContract.gravityMPerS2={{0.0f,0.0f,0.0f}};
			PhaseChangeSource(r,-2.0e-5);
			std::vector<FireProductionProjectedHeunV2Result> results;
			const bool ok=RunSteps(r,3,"periodic fog box evaporating",&results);
			bool carrier=ok;
			for(const auto& result:results)carrier=carrier&&result.carrierIdentityPassed&&
				result.maximumCarrierMismatchRatio<=1.0f;
			Check(ok,"periodic box, 3 moving V2 steps with evaporation: exact ledgers (mass and energy)");
			Check(carrier,"the Heun momentum's carrier is the accepted total-mixture flux on every face (fog loads)");
		}
		// Open top over an injecting wet bed (steam j_w and a hot fuel jet), 3 steps:
		// the ledger's boundary term is the bed's F_imposed in and the top out.
		for(const bool centred:{true,false}){
			auto r=StepRequest(8u,FireProductionProjectionWall,0.004f);
			r.scalarContract.boundary[5]=FireProductionProjectionPressureOpen;
			r.centeredMomentumCarrier=centred;
			const std::size_t cells=r.scalarContract.shape.CellCount(),n=8u;
			const auto air=HumidAir(1.16,0.01,300.0);
			for(std::size_t cell=0u;cell<cells;++cell)SetStepCell(r,cell,air,300.0);
			for(std::size_t c=0u;c<D;++c)r.scalarContract.ambient[c]=static_cast<float>(air[c]);
			r.forceContract.ambientDensityKGPerM3=TotalOf(air);
			FireProductionBottomBedV2& bed=r.scalarContract.bottomBed;
			bed.inletMask.assign(n*n,0u);bed.fuelMassFluxKGPerM2S.assign(n*n,0.0f);
			bed.waterMassFluxKGPerM2S.assign(n*n,0.0f);bed.thermalFluxWPerM2.assign(n*n,-150.0f);
			r.bottomInjectionDensityKGPerM3.assign(n*n,0.0f);
			for(const std::size_t face:{3u*n+3u,3u*n+4u,4u*n+3u,4u*n+4u}){
				bed.inletMask[face]=1u;bed.waterMassFluxKGPerM2S[face]=0.02f;
				bed.fuelMassFluxKGPerM2S[face]=face==3u*n+3u?0.004f:0.0f;
				bed.thermalFluxWPerM2[face]=0.02f*2.0e5f;
				r.bottomInjectionDensityKGPerM3[face]=0.55f;
			}
			std::vector<FireProductionProjectedHeunV2Result> results;
			const bool ok=RunSteps(r,3,centred?"open-top wet bed (centred carrier)":"open-top wet bed (accepted carrier)",&results);
			bool commuting=ok;double gained=0.0;
			for(const auto& result:results)commuting=commuting&&result.commutingIdentityPassed&&result.carrierIdentityPassed;
			if(ok)for(std::size_t cell=0u;cell<cells;++cell)gained+=results.back().acceptedConservativeValues[9u*cells+cell]+
				results.back().acceptedConservativeValues[6u*cells+cell]-air[6];
			Check(ok&&commuting&&gained>0.0,std::string("open top over an injecting bed: 3 V2 steps with exact ledgers, ")+
				"the commuting and carrier identities hold"+(centred?" (centred carrier)":" (accepted carrier)"));
		}
	}

	void StepRefusalsAndAdmission()
	{
		// The source binding: a sourceDelta changed after the identity is refused.
		auto r=StepRequest(6u,FireProductionProjectionWall,0.004f);
		const std::size_t cells=r.scalarContract.shape.CellCount();
		const auto air=HumidAir(1.16,0.01,300.0);
		for(std::size_t cell=0u;cell<cells;++cell)SetStepCell(r,cell,air,300.0);
		r.forceContract.ambientDensityKGPerM3=TotalOf(air);
		r.sourceIdentity=FireProductionV2SourceIdentity(r);
		r.sourceDelta[6u*cells+3u]=-1.0e-6f;
		FireProductionProjectedHeunV2Result result;std::string error;
		const FireProductionV2TemperatureInversion eos=FireRun::MakeFireProductionV2AcceptedStateEOS(Manifold(),250.0,5000.0);
		Check(!AdvanceFireProductionProjectedHeunV2CPU(r,eos,result,&error)&&
			error.find("belong together")!=std::string::npos,
			"a source increment that does not match its sealed step identity is refused");
		// The EOS gate: a cell whose H2O(l) is far negative fails Lane A's 13-row
		// predicate and the step refuses it.
		auto bad=StepRequest(6u,FireProductionProjectionWall,0.004f);
		for(std::size_t cell=0u;cell<cells;++cell)SetStepCell(bad,cell,air,300.0);
		// Fuel mass with no fuel stream (Q0 = 0): every FCT row holds, but the
		// certified A_3s element rows do not.
		bad.beginningConservativeValues[2u*cells+7u]=0.02f;
		bad.forceContract.ambientDensityKGPerM3=TotalOf(air);
		bad.sourceIdentity=FireProductionV2SourceIdentity(bad);
		Check(!AdvanceFireProductionProjectedHeunV2CPU(bad,eos,result,&error)&&
			error.find("EOS")!=std::string::npos,"a stage candidate outside the V2 rows fails the EOS gate: "+error);
		// S2: the step types its size-dependent rejections; the caller classifies on the code,
		// never on the message.  An EOS refusal of a finite, well-formed candidate is retryable;
		// a malformed request, a non-finite state and a broken source binding are hard.
		Check(result.retryableRejection==FireProductionV2StepRejection::StateRefused,
			"an EOS-refused stage candidate is a typed retryable rejection (StateRefused)");
		{
			auto good=StepRequest(6u,FireProductionProjectionWall,0.004f);
			for(std::size_t cell=0u;cell<cells;++cell)SetStepCell(good,cell,air,300.0);
			good.forceContract.ambientDensityKGPerM3=TotalOf(air);
			good.sourceIdentity=FireProductionV2SourceIdentity(good);
			const FireProductionV2TemperatureInversion refuseAll=[](const std::vector<float>&,std::vector<float>&,
				std::vector<float>&,std::string* e){if(e)*e="refused";return false;};
			Check(!AdvanceFireProductionProjectedHeunV2CPU(good,refuseAll,result,&error)&&
				result.retryableRejection==FireProductionV2StepRejection::StateRefused,
				"an EOS that refuses a well-formed candidate gives StateRefused");
			auto unbound=good;unbound.sourceDelta[6u*cells]=-1.0e-6f;
			Check(!AdvanceFireProductionProjectedHeunV2CPU(unbound,eos,result,&error)&&
				result.retryableRejection==FireProductionV2StepRejection::None,
				"a broken source binding is hard (no retryable code): "+error);
			auto malformed=good;malformed.divergenceTargetPerS.push_back(0.0f);
			malformed.sourceIdentity=FireProductionV2SourceIdentity(malformed);
			Check(!AdvanceFireProductionProjectedHeunV2CPU(malformed,eos,result,&error)&&
				result.retryableRejection==FireProductionV2StepRejection::None,
				"a malformed request is hard (no retryable code): "+error);
			auto nonFinite=good;nonFinite.beginningConservativeValues[10u*cells+5u]=std::numeric_limits<float>::quiet_NaN();
			nonFinite.sourceIdentity=FireProductionV2SourceIdentity(nonFinite);
			Check(!AdvanceFireProductionProjectedHeunV2CPU(nonFinite,eos,result,&error)&&
				result.retryableRejection==FireProductionV2StepRejection::None,
				"a non-finite state is hard (no retryable code): "+error);
		}
		// Admission covers the measured peak of a 16^3 step.
		auto big=StepRequest(16u,FireProductionProjectionWall,0.004f);
		big.scalarContract.boundary[5]=FireProductionProjectionPressureOpen;
		const std::size_t bigCells=big.scalarContract.shape.CellCount();
		for(std::size_t cell=0u;cell<bigCells;++cell)SetStepCell(big,cell,air,300.0);
		for(std::size_t c=0u;c<D;++c)big.scalarContract.ambient[c]=static_cast<float>(air[c]);
		big.forceContract.ambientDensityKGPerM3=TotalOf(air);
		big.sourceIdentity=FireProductionV2SourceIdentity(big);
		const std::size_t baseline=liveBytes;
		peakBytes=liveBytes;trackHeap=true;
		const bool ran=AdvanceFireProductionProjectedHeunV2CPU(big,eos,result,&error);
		trackHeap=false;
		std::uint64_t certified=0u;
		FireRun::FireCPUBackendWorkingSetBytesV2(big.scalarContract.shape,Manifold(),certified);
		const std::size_t measured=peakBytes-baseline;
		std::printf("V2 16^3 step: measured peak %zu bytes, certified %llu bytes (%.2fx)\n",measured,
			static_cast<unsigned long long>(certified),static_cast<double>(certified)/static_cast<double>(measured));
		Check(ran&&certified>=measured&&certified<=3u*measured,"the certified V2 working set covers the measured peak of a 16^3 step within 3x");
	}
}

int main()
{
	RowsAndScalesMatchTheRecord();
	AdversarialRowsHold();
	PlumeCommutingIdentityAndConservation();
	BedInjectsImposedFlux();
	MolecularTransport();
	DivergenceTangentMatchesFiniteDifference();
	StepTargetAuthority();
	StepConservation();
	StepRefusalsAndAdmission();
	if(failures==0){std::printf("FireProductionTransportV2Test passed\n");return 0;}
	std::printf("%d FireProductionTransportV2Test failure(s)\n",failures);
	return 1;
}
