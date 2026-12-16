//////////////////////////////////////////////////////////////////////
//
//  FireSixFluxRadiationV2.cpp - see FireSixFluxRadiationV2.h
//
//  Phase 3 V2 monotone sub-solution 6-flux radiation (Appendix A §4.2.2).
//  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireSixFluxRadiationV2.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			constexpr double kSigma=5.670374419e-8;
			constexpr double kDeltaFloor=1e-300;
			constexpr double kConvergence=1e-3;
			constexpr double kEps=std::numeric_limits<double>::epsilon();
			constexpr std::size_t kCellChunk=256u;
			//! H*_c must match cellEnthalpy(T*_c) to this fraction of H(T_max) - H(T_min).
			constexpr double kStartStateTolerance=1e-8;

			double Black( const double t ) { return FireSixFluxDirectionalBlackbodyWPerM2(t); }

			//! Per-side end closure F_in = rho F_out + B.
			struct EndClosure
			{
				double rho=0.0, eps=1.0, b=0.0;
			};

			struct Frozen
			{
				std::size_t nx=0u, ny=0u, nz=0u, n=0u;
				double dx=0.0, dt=0.0, tMin=0.0, tMax=0.0;
				std::vector<double> kE, kS, eS, tau, trans, psi0, psi1, alpha, c4;
				std::vector<double> tStar, hStar, hMin, hMax, heatCapacity;
			};

			//! The column geometry of an axis: column `col` -> base cell, stride, length.
			struct AxisGeometry
			{
				std::size_t columns=0u, length=0u, stride=0u;
				std::size_t Base( const Frozen& f, const unsigned int axis, const std::size_t col ) const
				{
					if(axis==0u)return col*f.nx;                       // col = z*ny+y
					if(axis==1u)return (col/f.nx)*f.nx*f.ny+(col%f.nx); // col = z*nx+x
					return col;                                         // col = y*nx+x (floor face)
				}
			};

			AxisGeometry Axis( const Frozen& f, const unsigned int axis )
			{
				AxisGeometry g;
				if(axis==0u){g.columns=f.ny*f.nz;g.length=f.nx;g.stride=1u;}
				else if(axis==1u){g.columns=f.nx*f.nz;g.length=f.ny;g.stride=f.nx;}
				else {g.columns=f.nx*f.ny;g.length=f.nz;g.stride=f.nx*f.ny;}
				return g;
			}

			//! The bed column closure q''_rad,net(T) = eps (I_ext - Delta_1 B(T)) / Delta_col.
			struct BedClosureParameters
			{
				double eps=0.0, iExt=0.0, delta1=0.0, deltaCol=0.0;
				double operator()( const double t ) const
				{
					if(eps<=0.0||deltaCol<=kDeltaFloor)return 0.0;
					return eps*(iExt-delta1*Black(t))/deltaCol;
				}
			};

			template<typename Function>
			void ForEach( const std::size_t count, const unsigned int workers, const Function& function )
			{
				ParallelFireSlices(count,workers,function);
			}

			template<typename Function>
			void ForEachCell( const std::size_t n, const unsigned int workers, const Function& function )
			{
				const std::size_t chunks=(n+kCellChunk-1u)/kCellChunk;
				ForEach(chunks,workers,[&](const std::size_t chunk) {
					const std::size_t end=std::min(n,(chunk+1u)*kCellChunk);
					for(std::size_t c=chunk*kCellChunk;c<end;++c)function(c);
				});
			}
		}

		double FireSixFluxPsi0( const double tau )
		{
			if(!(tau>=0.0))return std::numeric_limits<double>::quiet_NaN();
			if(tau==0.0)return 1.0;
			if(tau<1e-3) {
				// sum_n (-tau)^n/(n+1)!, to O(tau^5)
				return 1.0-tau*(1.0/2.0-tau*(1.0/6.0-tau*(1.0/24.0-tau*(1.0/120.0))));
			}
			return -std::expm1(-tau)/tau;
		}

		double FireSixFluxPsi1( const double tau )
		{
			if(!(tau>=0.0))return std::numeric_limits<double>::quiet_NaN();
			if(tau<0.5) {
				// sum_n (-tau)^n/(n+2)!: 22 terms leave < 0.5^22/24! (no cancellation).
				double term=0.5, sum=0.5;
				for(unsigned int n=1u;n<=22u;++n) {
					term*=-tau/static_cast<double>(n+2u);
					sum+=term;
				}
				return sum;
			}
			return (tau+std::expm1(-tau))/(tau*tau);
		}

		bool SolveFireSixFluxRadiationV2(
			const FireSixFluxRadiationV2Input& in,
			FireSixFluxRadiationV2Result& result,
			std::string* error )
		{
			result=FireSixFluxRadiationV2Result();
			Frozen f;
			f.nx=in.dims[0];f.ny=in.dims[1];f.nz=in.dims[2];
			if(!f.nx||!f.ny||!f.nz||f.nx>std::numeric_limits<std::size_t>::max()/f.ny||
				f.nx*f.ny>std::numeric_limits<std::size_t>::max()/f.nz)
				return Fail(error,"V2 6-flux: invalid dimensions");
			f.n=f.nx*f.ny*f.nz;
			f.dx=in.cellWidthM;f.dt=in.timeStepS;f.tMin=in.acceptedTemperatureMinK;f.tMax=in.acceptedTemperatureMaxK;
			if(!std::isfinite(f.dx)||!(f.dx>0.0)||!std::isfinite(f.dt)||!(f.dt>0.0))
				return Fail(error,"V2 6-flux: invalid cell width or substep");
			if(!std::isfinite(f.tMin)||!std::isfinite(f.tMax)||!(f.tMin>0.0)||!(f.tMin<f.tMax))
				return Fail(error,"V2 6-flux: invalid accepted temperature bracket");
			if(!in.cellEnthalpy)return Fail(error,"V2 6-flux: missing cell enthalpy");
			if(in.maximumSweeps<1u)return Fail(error,"V2 6-flux: M_max must be at least 1");
			const unsigned int workers=std::max(1u,in.workerCount);
			const auto sized=[&](const std::vector<double>* v){ return !v||v->size()==f.n; };
			if(!in.eulerAbsorptionPerM||!in.startTemperatureK||!in.startSensibleEnthalpyJPerM3||
				in.eulerAbsorptionPerM->size()!=f.n||in.startTemperatureK->size()!=f.n||
				in.startSensibleEnthalpyJPerM3->size()!=f.n||!sized(in.sprayAbsorptionPerM)||
				!sized(in.sprayRadEmitWPerM3)||!sized(in.sprayRadNetRateWPerM3)||
				!sized(in.coneLowerHeadroomJPerM3)||!sized(in.coneUpperHeadroomJPerM3)||
				!sized(in.radSyncCarryInJPerM3))
				return Fail(error,"V2 6-flux: per-cell inputs must have one value per cell");
			bool anyOpen=false;
			for(unsigned int axis=0u;axis<3u;++axis) {
				const bool lo=in.boundary[2u*axis]==FireSixFluxBoundaryV2::Periodic;
				const bool hi=in.boundary[2u*axis+1u]==FireSixFluxBoundaryV2::Periodic;
				if(lo!=hi)return Fail(error,"V2 6-flux: a periodic axis must be periodic on both sides");
			}
			for(unsigned int side=0u;side<6u;++side) {
				if(in.boundary[side]==FireSixFluxBoundaryV2::Open)anyOpen=true;
				if(in.boundary[side]==FireSixFluxBoundaryV2::Wall&&!(in.bed&&side==4u)) {
					if(!std::isfinite(in.wallEmissivity[side])||in.wallEmissivity[side]<0.0||
						in.wallEmissivity[side]>1.0||!std::isfinite(in.wallTemperatureK[side])||
						in.wallTemperatureK[side]<0.0)
						return Fail(error,"V2 6-flux: invalid wall emissivity or temperature");
				}
			}
			if(anyOpen&&(!std::isfinite(in.ambientTemperatureK)||in.ambientTemperatureK<0.0))
				return Fail(error,"V2 6-flux: invalid ambient temperature");
			const std::size_t faces=f.nx*f.ny;
			if(in.bed) {
				if(in.boundary[4]!=FireSixFluxBoundaryV2::Wall)
					return Fail(error,"V2 6-flux: a bed needs the -z side to be a Wall");
				if(!in.bed->state||!in.bed->state->Active()||in.bed->state->nx!=f.nx||in.bed->state->ny!=f.ny)
					return Fail(error,"V2 6-flux: the bed does not match the floor");
				if(!std::isfinite(in.bed->state->emissivity)||in.bed->state->emissivity<0.0||
					in.bed->state->emissivity>1.0)
					return Fail(error,"V2 6-flux: invalid bed emissivity");
				if(in.bed->acceptedTemperatureMinK!=f.tMin||in.bed->acceptedTemperatureMaxK!=f.tMax||
					in.bed->timeStepS!=f.dt)
					return Fail(error,"V2 6-flux: the bed's accepted bracket or substep differs from the radiation's");
			}

			// Frozen per-cell optics, escape moments and enthalpy brackets.
			f.kE.resize(f.n);f.kS.resize(f.n);f.eS.resize(f.n);f.tau.resize(f.n);f.trans.resize(f.n);
			f.psi0.resize(f.n);f.psi1.resize(f.n);f.alpha.resize(f.n);f.c4.resize(f.n);
			f.tStar.resize(f.n);f.hStar.resize(f.n);f.hMin.resize(f.n);f.hMax.resize(f.n);f.heatCapacity.resize(f.n);
			for(std::size_t c=0u;c<f.n;++c) {
				f.kE[c]=(*in.eulerAbsorptionPerM)[c];
				f.kS[c]=in.sprayAbsorptionPerM?(*in.sprayAbsorptionPerM)[c]:0.0;
				f.eS[c]=in.sprayRadEmitWPerM3?(*in.sprayRadEmitWPerM3)[c]:0.0;
				f.tStar[c]=(*in.startTemperatureK)[c];
				f.hStar[c]=(*in.startSensibleEnthalpyJPerM3)[c];
				if(!std::isfinite(f.kE[c])||f.kE[c]<0.0||!std::isfinite(f.kS[c])||f.kS[c]<0.0||
					!std::isfinite(f.eS[c])||f.eS[c]<0.0)
					return Fail(error,"V2 6-flux: absorption and spray emission must be finite and nonnegative");
				if(f.eS[c]>0.0&&f.kS[c]==0.0)
					return Fail(error,"V2 6-flux: spray emission without spray absorption (Kirchhoff)");
				if(!std::isfinite(f.tStar[c])||f.tStar[c]<f.tMin||f.tStar[c]>f.tMax||!std::isfinite(f.hStar[c]))
					return Fail(error,"V2 6-flux: start state outside the accepted bracket");
				const double tauE=f.kE[c]*f.dx, tauS=f.kS[c]*f.dx;
				f.tau[c]=tauE+tauS;
				if(!std::isfinite(f.tau[c]))return Fail(error,"V2 6-flux: optical thickness overflows");
				f.trans[c]=std::exp(-f.tau[c]);
				f.psi0[c]=FireSixFluxPsi0(f.tau[c]);
				f.psi1[c]=FireSixFluxPsi1(f.tau[c]);
				f.alpha[c]=f.psi0[c]+tauS*f.psi1[c];
				f.c4[c]=4.0*kSigma*f.kE[c];
			}
			{
				std::vector<unsigned char> bad(f.n,0u);
				ForEachCell(f.n,workers,[&](const std::size_t c) {
					double lo=0.0, hi=0.0, start=0.0;
					if(!in.cellEnthalpy(c,f.tMin,lo)||!in.cellEnthalpy(c,f.tMax,hi)||
						!in.cellEnthalpy(c,f.tStar[c],start)||
						!std::isfinite(lo)||!std::isfinite(hi)||!std::isfinite(start)||!(hi>lo)){bad[c]=1u;return;}
					if(std::fabs(start-f.hStar[c])>kStartStateTolerance*(hi-lo)){bad[c]=2u;return;}
					f.hMin[c]=lo;f.hMax[c]=hi;
					f.heatCapacity[c]=(hi-lo)/(f.tMax-f.tMin);
				});
				for(std::size_t c=0u;c<f.n;++c) {
					if(bad[c]==1u)return Fail(error,"V2 6-flux: cell enthalpy failed or is not increasing on the bracket");
					if(bad[c]==2u)return Fail(error,"V2 6-flux: H*_c does not match cellEnthalpy(T*_c)");
				}
			}

			const auto reject=[&](const std::string& reason)->bool {
				const unsigned int sweeps=result.sweeps, criterion=result.sweepsToCriterion, used=result.workersUsed;
				result=FireSixFluxRadiationV2Result();
				result.sweeps=sweeps;
				result.sweepsToCriterion=criterion;
				result.workersUsed=used;
				result.retryableRejection=true;
				result.rejectionReason=reason;
				return true;
			};
			result.workersUsed=std::max(1u,std::min(workers,FireWorkerCapacity()));

			// Phi_floor (§4.2.2): T_floor over cells, Open ambient, emitting walls and the
			// zero-irradiance bed roots; then the spray emission temperatures.
			double tFloor=std::numeric_limits<double>::infinity();
			for(std::size_t c=0u;c<f.n;++c)tFloor=std::min(tFloor,f.tStar[c]);
			if(anyOpen)tFloor=std::min(tFloor,in.ambientTemperatureK);
			for(unsigned int side=0u;side<6u;++side)
				if(in.boundary[side]==FireSixFluxBoundaryV2::Wall&&!(in.bed&&side==4u)&&in.wallEmissivity[side]>0.0)
					tFloor=std::min(tFloor,in.wallTemperatureK[side]);
			std::vector<double> bedT;
			if(in.bed) {
				bedT.assign(faces,0.0);
				// Every face is seeded before deciding: a hard failure on any face outranks a
				// retryable one (S1).
				std::string seedRetry;
				bool seedRetryable=false;
				for(std::size_t face=0u;face<faces;++face) {
					std::string bedError;
					bool retry=false;
					if(!FireCharBedV2ZeroIrradianceTemperatureK(*in.bed,face,bedT[face],&bedError,&retry)) {
						if(!retry)return Fail(error,"V2 6-flux: bed seed failed: "+bedError);
						if(!seedRetryable){seedRetryable=true;seedRetry=bedError;}
						continue;
					}
					if(in.bed->state->emissivity>0.0)tFloor=std::min(tFloor,bedT[face]);
				}
				if(seedRetryable)return reject("V2 bed seed has no root: "+seedRetry);
			}
			tFloor=std::max(0.0,tFloor);
			double phiFloor=kSigma*((tFloor*tFloor)*(tFloor*tFloor));
			for(std::size_t c=0u;c<f.n;++c)
				if(f.kS[c]>0.0)phiFloor=std::min(phiFloor,f.eS[c]/(4.0*f.kS[c]));
			// The seed's margin below Phi_floor absorbs the round-off of one sweep, which
			// grows with the column length (the open passes accumulate one rounding per
			// cell, the closures a few more), so e^(1) >= e^(0) holds in binary64 even
			// for an isothermal start.  Later sweeps are monotone operation by operation.
			const std::size_t longest=std::max(f.nx,std::max(f.ny,f.nz));
			const double seedMargin=std::max(0.5,1.0-16.0*static_cast<double>(longest+8u)*kEps);
			phiFloor*=seedMargin;
			const double fluxSeed=(2.0/3.0)*phiFloor;

			std::vector<double> e(f.n), tRad(f.n), rLast(f.n,0.0), source(f.n,0.0);
			// Per cell, the last temperature with a negative residual: R only rises,
			// so it stays a valid lower bracket for every later update (NaN: none yet).
			std::vector<double> lowerBracket(f.n,std::numeric_limits<double>::quiet_NaN());
			for(std::size_t c=0u;c<f.n;++c){e[c]=4.0*f.kE[c]*phiFloor;tRad[c]=f.tStar[c];}
			std::array<std::vector<double>,6> fin;
			for(auto& v:fin)v.assign(f.n,fluxSeed);
			if(in.sweepObserver)in.sweepObserver(0u,e);

			// End closures of the non-bed sides.
			std::array<EndClosure,6> ends;
			for(unsigned int side=0u;side<6u;++side) {
				if(in.bed&&side==4u)continue;   // the bed end is closed per column
				if(in.boundary[side]==FireSixFluxBoundaryV2::Open) {
					ends[side].rho=0.0;ends[side].eps=1.0;ends[side].b=Black(in.ambientTemperatureK);
				} else if(in.boundary[side]==FireSixFluxBoundaryV2::Wall) {
					const double eps=in.wallEmissivity[side];
					ends[side].rho=1.0-eps;ends[side].eps=eps;ends[side].b=eps*Black(in.wallTemperatureK[side]);
				}
			}
			const double bedEps=in.bed?in.bed->state->emissivity:0.0;

			// The per-cell per-direction escaping emission dx psi_0 (e + e_spray)/6 of
			// the current emission, computed once per stage.
			const auto updateSource=[&]() {
				ForEachCell(f.n,workers,[&](const std::size_t c) {
					source[c]=f.dx*f.psi0[c]*(e[c]+f.eS[c])/6.0;
				});
			};

			// One axis of transport from the current sources.  With `final` set, the
			// bed closure parameters and the boundary exchange are recorded.
			std::vector<BedClosureParameters> bedClosure(in.bed?faces:0u);
			std::array<std::vector<double>,6> sideInflow;
			const std::size_t maxColumns=std::max(f.ny*f.nz,std::max(f.nx*f.nz,f.nx*f.ny));
			std::vector<unsigned char> columnStatus(maxColumns,0u);   // 0 ok, 1 retry, 2 invalid
			std::vector<std::string> columnError(maxColumns);
			std::string bedFailure;
			bool bedFailureRetryable=false;
			const auto runAxis=[&](const unsigned int axis,const bool final)->bool {
				const AxisGeometry g=Axis(f,axis);
				const bool periodic=in.boundary[2u*axis]==FireSixFluxBoundaryV2::Periodic;
				const bool bedAxis=axis==2u&&in.bed!=nullptr;
				if(final){sideInflow[2u*axis].assign(g.columns,0.0);sideInflow[2u*axis+1u].assign(g.columns,0.0);}
				if(bedAxis)std::fill(columnStatus.begin(),columnStatus.begin()+static_cast<std::ptrdiff_t>(g.columns),0u);
				std::vector<double>& finPlus=fin[2u*axis];
				std::vector<double>& finMinus=fin[2u*axis+1u];
				ForEach(g.columns,workers,[&](const std::size_t col) {
					const std::size_t base=g.Base(f,axis,col);
					// Open passes: emission reaching each end with zero inflow.
					double up=0.0, tauCol=0.0, tMean=0.0;
					for(std::size_t i=0u;i<g.length;++i) {
						const std::size_t c=base+i*g.stride;
						up=up*f.trans[c]+source[c];
						tauCol+=f.tau[c];
						tMean+=f.tStar[c];
					}
					double down=0.0;
					for(std::size_t i=g.length;i>0u;--i) {
						const std::size_t c=base+(i-1u)*g.stride;
						down=down*f.trans[c]+source[c];
					}
					tMean/=static_cast<double>(g.length);
					const double colTrans=std::exp(-tauCol);
					double inLo=0.0, inHi=0.0;   // F_+ entering at lo, F_- entering at hi
					EndClosure lo=ends[2u*axis], hi=ends[2u*axis+1u];
					if(periodic) {
						const double delta=-std::expm1(-tauCol);
						if(delta>kDeltaFloor){inLo=up/delta;inHi=down/delta;}
						else {inLo=inHi=Black(tMean);}
					} else {
						const double twice=-std::expm1(-2.0*tauCol);
						const double t2=colTrans*colTrans;
						if(bedAxis) {
							// Co-iterate the bed root at this column's closure (§4.2.2).
							BedClosureParameters p;
							p.eps=bedEps;
							p.iExt=colTrans*(hi.rho*up+hi.b)+down;
							p.delta1=(hi.eps==0.0)?twice:twice+hi.eps*t2;
							p.deltaCol=(1.0-bedEps)*hi.rho==1.0?twice:
								twice+t2*(bedEps+hi.eps-bedEps*hi.eps);
							const std::size_t face=col;
							const FireBedRadiationClosureV2 closure=[&p](const double t){ return p(t); };
							double tb=0.0;
							bool retry=false;
							if(!FireCharBedV2LowerBoundTemperatureK(*in.bed,face,closure,tb,&columnError[col],&retry)) {
								columnStatus[col]=retry?1u:2u;
								return;
							}
							bedT[face]=tb;
							if(final)bedClosure[face]=p;
							lo.rho=1.0-bedEps;lo.eps=bedEps;lo.b=bedEps*Black(tb);
						}
						const double deltaCol=(lo.rho*hi.rho==1.0)?twice:twice+t2*(lo.eps+hi.eps-lo.eps*hi.eps);
						if(deltaCol>kDeltaFloor) {
							inLo=(lo.rho*(colTrans*(hi.rho*up+hi.b)+down)+lo.b)/deltaCol;
							inHi=(hi.rho*(colTrans*(lo.rho*down+lo.b)+up)+hi.b)/deltaCol;
						} else {
							inLo=inHi=Black(tMean);
						}
					}
					double flux=inLo;
					for(std::size_t i=0u;i<g.length;++i) {
						const std::size_t c=base+i*g.stride;
						finPlus[c]=flux;
						flux=flux*f.trans[c]+source[c];
					}
					const double outHi=flux;
					flux=inHi;
					for(std::size_t i=g.length;i>0u;--i) {
						const std::size_t c=base+(i-1u)*g.stride;
						finMinus[c]=flux;
						flux=flux*f.trans[c]+source[c];
					}
					const double outLo=flux;
					if(final&&!periodic) {
						sideInflow[2u*axis][col]=inLo-outLo;
						sideInflow[2u*axis+1u][col]=inHi-outHi;
					}
				});
				if(bedAxis) {
					// A hard column failure (code 2) outranks a retryable one on any column.
					for(const unsigned char code:{static_cast<unsigned char>(2u),static_cast<unsigned char>(1u)})
						for(std::size_t col=0u;col<g.columns;++col) {
							if(columnStatus[col]==code) {
								bedFailure=columnError[col];
								bedFailureRetryable=code==1u;
								return false;
							}
						}
				}
				return true;
			};
			const auto axisFailure=[&]()->bool {
				if(bedFailureRetryable)return reject("V2 bed has no root: "+bedFailure);
				return Fail(error,"V2 6-flux: bed failed: "+bedFailure);
			};

			// Cell update: R from the current in-fluxes, the smallest binary64 T with a
			// non-negative residual, and the monotone emission of that T.  The root is
			// found by an Illinois (bracketed secant) iteration from the cell's warm
			// lower bracket, finished by bisection to adjacent binary64 values; since
			// the residual is monotone, the result is the same smallest T whatever the
			// path, so the warm start changes neither the bits nor the 1-vs-N identity.
			std::vector<unsigned char> cellBad(f.n,0u);
			const auto updateCells=[&]()->bool {
				ForEachCell(f.n,workers,[&](const std::size_t c) {
					if(f.kE[c]==0.0){e[c]=0.0;tRad[c]=f.tStar[c];rLast[c]=0.0;return;}
					const double sumIn=((fin[0][c]+fin[1][c])+(fin[2][c]+fin[3][c]))+(fin[4][c]+fin[5][c]);
					const double r=f.kE[c]*(f.psi0[c]*sumIn+f.dx*f.psi1[c]*f.eS[c]);
					rLast[c]=r;
					const auto emission=[&](const double t){ return f.c4[c]*((t*t)*(t*t)); };
					bool ok=true;
					const auto residual=[&](const double t) {
						double h=0.0;
						if(!in.cellEnthalpy(c,t,h)||!std::isfinite(h))ok=false;
						return (h-f.hStar[c])+f.dt*(f.alpha[c]*emission(t)-r);
					};
					const double fLo=(f.hMin[c]-f.hStar[c])+f.dt*(f.alpha[c]*emission(f.tMin)-r);
					const double fHi=(f.hMax[c]-f.hStar[c])+f.dt*(f.alpha[c]*emission(f.tMax)-r);
					double t=0.0, em=0.0;
					if(fLo>=0.0) {
						// Energy-limited emission at T_min,adm (no cooling below the floor).
						t=f.tMin;
						em=std::min(emission(f.tMin),std::max(0.0,r-(f.hMin[c]-f.hStar[c])/f.dt)/f.alpha[c]);
					} else if(fHi<0.0) {
						t=f.tMax;
						em=std::max(emission(f.tMax),(r-(f.hMax[c]-f.hStar[c])/f.dt)/f.alpha[c]);
					} else {
						double a=f.tMin, fa=fLo, b=f.tMax, fb=fHi;
						const double warm=lowerBracket[c];
						if(warm>a&&warm<b) {
							const double fw=residual(warm);
							if(fw<0.0){a=warm;fa=fw;} else {b=warm;fb=fw;}
						}
						// Illinois: keep f(a) < 0 <= f(b); halve the stale end's weight.
						double wa=fa, wb=fb;
						int side=0;
						for(unsigned int it=0u;it<64u&&ok;++it) {
							if(b-a<=16.0*kEps*b)break;
							double x=b-wb*(b-a)/(wb-wa);
							if(!(x>a&&x<b))x=a+(b-a)*0.5;
							const double fx=residual(x);
							if(fx<0.0) {
								a=x;fa=fx;wa=fx;
								if(side==-1)wb*=0.5;
								side=-1;
							} else {
								b=x;fb=fx;wb=fx;
								if(side==1)wa*=0.5;
								side=1;
							}
						}
						for(unsigned int it=0u;it<128u&&ok;++it) {
							const double mid=a+(b-a)*0.5;
							if(mid==a||mid==b)break;
							if(residual(mid)<0.0)a=mid; else b=mid;
						}
						(void)fa;(void)fb;
						lowerBracket[c]=a;
						t=b;em=emission(b);
					}
					if(!ok||!std::isfinite(em)){cellBad[c]=1u;return;}
					tRad[c]=t;e[c]=em;
				});
				for(std::size_t c=0u;c<f.n;++c)
					if(cellBad[c])return Fail(error,"V2 6-flux: cell enthalpy failed during the sweep");
				return true;
			};

			// Stop rule (a deliberate deviation from §4.2.2, see the header): the spec's
			// test dt |R^(k+1) - R^(k)| / max(1, C_T T) <= 1e-3 is necessary; once it
			// holds, sweeping continues while the largest relative change of R and of
			// T_bed still falls by at least 4x per sweep and is above 1e-14, up to M_max.
			// Acceptance (the criterion, H(T_max), H(T_min,adm), the cone, the bed root)
			// is evaluated on the final, published iterate only.
			std::vector<double> rFinal(f.n,0.0), deltaE(f.n,0.0);
			bool converged=false;
			double measure=std::numeric_limits<double>::infinity();
			double previousChange=std::numeric_limits<double>::infinity();
			std::vector<double> previousBedT;
			for(unsigned int sweep=1u;sweep<=in.maximumSweeps;++sweep) {
				for(unsigned int axis=0u;axis<3u;++axis) {
					updateSource();
					if(!runAxis(axis,false))return axisFailure();
					if(!updateCells())return false;
				}
				if(in.sweepObserver)in.sweepObserver(sweep,e);
				// Conservative (k+1) sweep: every axis from e^(k).
				previousBedT=bedT;
				updateSource();
				for(unsigned int axis=0u;axis<3u;++axis)
					if(!runAxis(axis,true))return axisFailure();
				double worst=0.0, change=0.0;
				for(std::size_t c=0u;c<f.n;++c) {
					if(f.kE[c]==0.0){rFinal[c]=0.0;continue;}
					const double sumIn=((fin[0][c]+fin[1][c])+(fin[2][c]+fin[3][c]))+(fin[4][c]+fin[5][c]);
					rFinal[c]=f.kE[c]*(f.psi0[c]*sumIn+f.dx*f.psi1[c]*f.eS[c]);
					const double scale=std::max(1.0,f.heatCapacity[c]*tRad[c]);
					const double delta=std::fabs(rFinal[c]-rLast[c]);
					worst=std::max(worst,f.dt*delta/scale);
					if(rFinal[c]>0.0)change=std::max(change,delta/rFinal[c]);
				}
				for(std::size_t face=0u;face<bedT.size();++face)
					change=std::max(change,std::fabs(bedT[face]-previousBedT[face])/bedT[face]);
				result.sweeps=sweep;
				measure=worst;
				converged=worst<=kConvergence;
				if(converged&&result.sweepsToCriterion==0u)result.sweepsToCriterion=sweep;
				if(converged&&(change<=1e-14||change>0.25*previousChange))break;
				previousChange=change;
			}
			result.convergenceMeasure=measure;
			if(!converged)
				return reject("6-flux sweeps did not converge within M_max (radiative stiffness)");

			// Publication from the conservative sweep.
			result.incidentRadiationWPerM2.resize(f.n);
			result.radiationEnthalpyDeltaJPerM3.resize(f.n);
			result.spraySyncRateWPerM3.assign(f.n,0.0);
			result.spraySyncClipWPerM3.assign(f.n,0.0);
			result.radSyncCarryJPerM3.assign(f.n,0.0);
			std::vector<double> lowerTotal(f.n,0.0), upperTotal(f.n,0.0);
			for(std::size_t c=0u;c<f.n;++c) {
				const double sumIn=((fin[0][c]+fin[1][c])+(fin[2][c]+fin[3][c]))+(fin[4][c]+fin[5][c]);
				const double g=f.psi0[c]*sumIn+f.dx*f.psi1[c]*(e[c]+f.eS[c]);
				result.incidentRadiationWPerM2[c]=g;
				double dH=f.dt*(f.kE[c]*g-e[c]);
				// A cell at a limit (T_min,adm with no cone headroom, typically a gas at the floor
				// in a floor-temperature enclosure) has kappa G and e equal up to the roundoff of
				// their two evaluations (the energy-limited emission is solved from r, the
				// publication sums g): a net change within that roundoff beyond a limit is the
				// limit itself, not radiative cooling or heating past it.
				{
					const double roundoff=64.0*kEps*f.dt*(std::fabs(f.kE[c]*g)+std::fabs(e[c]));
					double lowerLimit=f.hMin[c]-f.hStar[c], upperLimit=f.hMax[c]-f.hStar[c];
					if(in.coneLowerHeadroomJPerM3)lowerLimit=std::max(lowerLimit,-(*in.coneLowerHeadroomJPerM3)[c]);
					if(in.coneUpperHeadroomJPerM3)upperLimit=std::min(upperLimit,(*in.coneUpperHeadroomJPerM3)[c]);
					if(dH<lowerLimit&&dH>=lowerLimit-roundoff&&lowerLimit<=0.0)dH=lowerLimit;
					if(dH>upperLimit&&dH<=upperLimit+roundoff&&upperLimit>=0.0)dH=upperLimit;
					if(dH==0.0)dH=0.0;
				}
				const double hRad=f.hStar[c]+dH;
				if(!std::isfinite(g)||!std::isfinite(hRad))return Fail(error,"V2 6-flux: publication overflows");
				if(!(hRad<f.hMax[c]))return reject("radiative heating reaches H(T_max)");
				if(hRad<f.hMin[c])return reject("radiative cooling breaches H(T_min,adm)");
				// The admissible range of the cell's total change dH + dt dq_eff.
				lowerTotal[c]=f.hMin[c]-f.hStar[c];
				upperTotal[c]=f.hMax[c]-f.hStar[c];
				if(in.coneLowerHeadroomJPerM3) {
					const double lower=(*in.coneLowerHeadroomJPerM3)[c];
					if(!std::isfinite(lower)||lower<0.0)return Fail(error,"V2 6-flux: invalid cone headroom");
					if(dH< -lower)return reject("radiative cooling breaches the alpha_sub cone");
					lowerTotal[c]=std::max(lowerTotal[c],-lower);
				}
				if(in.coneUpperHeadroomJPerM3) {
					const double upper=(*in.coneUpperHeadroomJPerM3)[c];
					if(!std::isfinite(upper)||upper<0.0)return Fail(error,"V2 6-flux: invalid cone headroom");
					if(dH>upper)return reject("radiative heating breaches the alpha_sub cone");
					upperTotal[c]=std::min(upperTotal[c],upper);
				}
				deltaE[c]=dH;
			}
			// The bed at T_bed^{m+1}: the full solve against the conservative sweep's
			// closure, which reproduces the lower-bound root bit for bit.
			if(in.bed) {
				result.bedColumns.resize(faces);
				std::vector<std::string> bedError(faces);
				std::vector<unsigned char> bedFailed(faces,0u);
				ForEach(faces,workers,[&](const std::size_t face) {
					const BedClosureParameters p=bedClosure[face];
					const FireBedRadiationClosureV2 closure=[p](const double t){ return p(t); };
					bool retry=false;
					if(!SolveFireCharBedV2Column(*in.bed,face,closure,result.bedColumns[face],&bedError[face],&retry))
						bedFailed[face]=retry?1u:3u;
					else if(result.bedColumns[face].temperatureK!=bedT[face]) {
						bedFailed[face]=2u;
						bedError[face]="the bed root differs from the radiation sweep's";
					}
				});
				// A hard failure on any face outranks a retryable one: scan every face for codes
				// 2/3 first, so a halving can never mask a refusal on a later face.
				for(std::size_t face=0u;face<faces;++face)
					if(bedFailed[face]>=2u)return Fail(error,"V2 6-flux: bed: "+bedError[face]);
				for(std::size_t face=0u;face<faces;++face)
					if(bedFailed[face]==1u)return reject("V2 bed rejected at the converged closure: "+bedError[face]);
			}
			// Spray sync: clamp so the cell's total change stays in its admissible range
			// (strictly below H(T_max), at or above H(T_min,adm), inside the cone).
			bool clipped=false;
			for(std::size_t c=0u;c<f.n;++c) {
				const double g=result.incidentRadiationWPerM2[c];
				const double served=in.sprayRadNetRateWPerM3?(*in.sprayRadNetRateWPerM3)[c]:0.0;
				const double carryIn=in.radSyncCarryInJPerM3?(*in.radSyncCarryInJPerM3)[c]:0.0;
				if(!std::isfinite(served)||!std::isfinite(carryIn))
					return Fail(error,"V2 6-flux: invalid served spray rate or carry");
				const double dq=((f.kS[c]*g-f.eS[c])-served)+carryIn/f.dt;
				const double dH=deltaE[c];
				const double lowerRate=(lowerTotal[c]-dH)/f.dt;
				const double upperRate=(upperTotal[c]-dH)/f.dt;
				double dqEff=std::min(upperRate,std::max(lowerRate,dq));
				const auto inside=[&](const double q) {
					const double total=dH+f.dt*q;
					return f.hStar[c]+total<f.hMax[c]&&f.hStar[c]+total>=f.hMin[c]&&
						total>=lowerTotal[c]&&total<=upperTotal[c];
				};
				// Round-off at the bounds: step dq_eff toward dH's side (dq_eff = 0 is inside).
				for(unsigned int it=0u;it<64u&&!inside(dqEff)&&dqEff!=0.0;++it)
					dqEff=std::nextafter(dqEff,0.0);
				if(!inside(dqEff))dqEff=0.0;
				const double clip=dq-dqEff;
				result.spraySyncRateWPerM3[c]=dqEff==0.0?0.0:dqEff;
				result.spraySyncClipWPerM3[c]=clip==0.0?0.0:clip;
				if(clip!=0.0) {
					clipped=true;
					if(in.staggeredPolicy)result.radSyncCarryJPerM3[c]=f.dt*clip;
				}
				const double total=dH+f.dt*dqEff;
				result.radiationEnthalpyDeltaJPerM3[c]=total==0.0?0.0:total;
			}
			result.couplingVeto=clipped&&!in.staggeredPolicy;
			const double area=f.dx*f.dx;
			for(unsigned int side=0u;side<6u;++side) {
				double sum=0.0;
				for(const double v:sideInflow[side])sum+=v;
				result.boundaryNetInflowW[side]=sum*area;
			}
			result.eulerEmissionWPerM3=e;
			result.radiationTemperatureK=tRad;
			if(error)error->clear();
			return true;
		}
	}
}
