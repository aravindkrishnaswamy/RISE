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
#include "../src/Library/Utilities/FireProductionTransport.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace RISE;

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
		// A 360 K flue-gas plume carrying H2O(l) rises through 300 K humid air:
		// a closed box (walls: conservation), with a return flow outside the column.
		Fixture f=MakeFixture(12u,FireProductionProjectionWall,0.01f);
		FireProductionScalarFCTV2Request& r=f.request;
		const std::size_t n=r.shape.nx;
		for(std::size_t z=0u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<n;++x){
			const double dx=static_cast<double>(x)-5.5,dy=static_cast<double>(y)-5.5;
			const bool plume=dx*dx+dy*dy<9.0&&z>=2u&&z<8u;
			SetCell(f,Cell(r.shape,x,y,z),plume?FlueGas(0.98,0.004*static_cast<double>(1u+z%3u),360.0):
				HumidAir(1.16,0.008,300.0));
		}
		// Moving: upward 1.2 m/s inside the plume column, a cross wind in x.
		for(std::size_t z=0u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=1u;x<n;++x)
			r.frozenVelocityMPerS[0][Face(r.shape,0u,x,y,z)]=0.4f;
		for(std::size_t z=1u;z<n;++z)for(std::size_t y=0u;y<n;++y)for(std::size_t x=0u;x<n;++x){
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
		// Conservation on the closed (periodic x/y, wall z) domain.  Each accepted
		// value is a binary32 sum of the beginning value and at most 12 rounded
		// face terms; its rounding is bounded by gamma_20 of the operand
		// magnitudes, which bounds |sum(after) - sum(before)| in binary64.
		bool conserved=solved;
		const std::size_t all=solved?result.lowFlux.size()/D:0u;
		const float scale=r.timeStepS/r.shape.cellWidthM;
		const double gamma20=20.0*std::ldexp(1.0,-24)/(1.0-20.0*std::ldexp(1.0,-24));
		for(std::size_t c=0u;solved&&c<10u;++c){
			double before=0.0,after=0.0,bound=0.0;
			for(std::size_t cell=0u;cell<f.cells;++cell){
				before+=r.beginning[c*f.cells+cell];after+=result.accepted[c*f.cells+cell];
				const std::size_t x=cell%n,y=(cell/n)%n,z=cell/(n*n);
				double magnitude=std::fabs(r.beginning[c*f.cells+cell])+std::fabs(result.accepted[c*f.cells+cell]);
				for(unsigned int axis=0u;axis<3u;++axis){
					std::size_t ux=x,uy=y,uz=z;if(axis==0u)++ux;if(axis==1u)++uy;if(axis==2u)++uz;
					const std::size_t offset=result.packedFaceOffset[axis];
					for(const std::size_t face:{offset+Face(r.shape,axis,x,y,z),offset+Face(r.shape,axis,ux,uy,uz)})
						magnitude+=static_cast<double>(scale)*(std::fabs(result.lowFlux[c*all+face])+
							std::fabs(result.fluxDelta[c*all+face]));
				}
				bound+=gamma20*magnitude;
			}
			const double drift=std::fabs(after-before);
			if(!(drift<=bound)||!(bound<=1.0e-5*std::max(1.0,std::fabs(before))))conserved=false;
			if(c<2u||c==9u)std::printf("conservation component %u: drift %.3e bound %.3e total %.6e\n",
				static_cast<unsigned int>(c),drift,bound,before);
		}
		Check(conserved,"Z_f, Z_w and all eight species are conserved on the closed domain to the binary32 rounding bound");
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
		request.temperatureK[2]=5001.0f;
		Check(!EvaluateFireProductionMolecularTransportV2CPU(request,result,&error),
			"a temperature outside the V2 state domain is refused");
	}
}

int main()
{
	RowsAndScalesMatchTheRecord();
	AdversarialRowsHold();
	PlumeCommutingIdentityAndConservation();
	BedInjectsImposedFlux();
	MolecularTransport();
	if(failures==0){std::printf("FireProductionTransportV2Test passed\n");return 0;}
	std::printf("%d FireProductionTransportV2Test failure(s)\n",failures);
	return 1;
}
