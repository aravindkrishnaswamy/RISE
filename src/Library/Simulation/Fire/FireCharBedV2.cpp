//////////////////////////////////////////////////////////////////////
//
//  FireCharBedV2.cpp - see FireCharBedV2.h
//
//  Phase 3 V2 bed (Appendix A §4.4.2).  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireCharBedV2.h"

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
			constexpr double kUniversalGasJPerKMolK=8314.46261815324;
			constexpr double kBedRecordMinimumK=200.0;   // SubstanceRecord domain
			constexpr double kBedRecordMaximumK=5000.0;
			constexpr double kWaterFreezingK=273.15;

			enum class Status { Ok, Retry, Invalid };

			Status Invalid( std::string* error, const std::string& message )
			{
				if(error)*error=message;
				return Status::Invalid;
			}

			Status Retry( std::string* error, const std::string& message )
			{
				if(error)*error=message;
				return Status::Retry;
			}

			bool Nonnegative( const double v ) { return std::isfinite(v)&&v>=0.0; }
			bool Positive( const double v ) { return std::isfinite(v)&&v>0.0; }

			// Char and the fuel liquid proxy are the Phase 2 bed records
			// (char_ember, heptane); a magic static, read-only after initialization.
			const Simulation::CharBed::Materials& BedMaterialsV2()
			{
				static const Simulation::CharBed::Materials materials=[]() {
					Simulation::CharBed::Materials m;
					std::string ignored;
					Simulation::CharBed::DefaultMaterials(m,ignored);
					return m;
				}();
				return materials;
			}

			// The bed records' NASA segments start at 300 K (CopyThermo), so V2
			// continues char and fuel-vapour enthalpy below 300 K linearly with their
			// 300 K heat capacity; at and above 300 K these are the records.
			constexpr double kSegmentFloorK=300.0;

			double SegmentCp( const Simulation::Parcels::ThermalSegment& s, const double t )
			{
				if(s.nasa9) {
					double value=0.0, power=1.0/(t*t);
					for(const double a:s.nasaCp){value+=a*power;power*=t;}
					return value*s.gasConstantPerMass;
				}
				const double x=t-s.referenceTemperature;
				double value=0.0;
				for(auto i=s.cp.rbegin();i!=s.cp.rend();++i)value=value*x+*i;
				return value;
			}

			double FloorCp( const std::vector<Simulation::Parcels::ThermalSegment>& segments )
			{
				for(const auto& s:segments)
					if(s.minimumTemperature<=kSegmentFloorK&&kSegmentFloorK<s.maximumTemperature)
						return SegmentCp(s,kSegmentFloorK);
				return 0.0;
			}

			struct ProxyThermo
			{
				const Simulation::CharBed::Materials* m=nullptr;
				double charH300=0.0, charCp300=0.0, fuelVapH300=0.0, fuelVapCp300=0.0;
				double CharH( const double t ) const
				{
					return t>=kSegmentFloorK?m->charcoal.CondensedEnthalpy(t):charH300+charCp300*(t-kSegmentFloorK);
				}
				double FuelVapH( const double t ) const
				{
					return t>=kSegmentFloorK?m->fuel.VaporEnthalpy(t):fuelVapH300+fuelVapCp300*(t-kSegmentFloorK);
				}
				double FuelLiquidH( const double t ) const { return m->fuel.LiquidEnthalpy(t); }
			};

			const ProxyThermo& Proxy()
			{
				static const ProxyThermo thermo=[]() {
					ProxyThermo t;
					t.m=&BedMaterialsV2();
					t.charH300=t.m->charcoal.CondensedEnthalpy(kSegmentFloorK);
					t.charCp300=FloorCp(t.m->charcoal.solidThermo);
					t.fuelVapH300=t.m->fuel.VaporEnthalpy(kSegmentFloorK);
					t.fuelVapCp300=t.m->fuel.VaporCp(kSegmentFloorK);
					return t;
				}();
				return thermo;
			}

			// Water from the V2 record: h_v = h_s,H2O(T), h_l = h_s,H2O(l)(T) - L_v(T_ref)
			// (so h_v - h_l is the record's L_v(T)), continued linearly below the
			// record's lower temperature with its cp there (reached only by probes:
			// retained water below 273.15 K is refused).  The fuel's gas-side
			// enthalpy is the record's fuel species (q''_bed,vap only).
			struct RecordThermo
			{
				const FireSimulationMethaneRecord* r=nullptr;
				std::size_t fuel=0u, vapour=0u, liquid=0u;
				double tLo=0.0, lRef=0.0;
				double vapH0=0.0, vapCp0=0.0, liqH0=0.0, liqCp0=0.0;
				mutable bool ok=true;

				bool Build( const FireSimulationMethaneRecord* record, std::string* error )
				{
					r=record;
					if(!r||!r->IsValid()||r->SchemaVersion()!=2u) {
						if(error)*error="V2 bed: needs the V2 fuel record (water thermo)";
						return false;
					}
					const std::vector<std::string>& order=r->SpeciesOrder();
					bool haveV=false, haveL=false;
					for(std::size_t i=0u;i<order.size();++i) {
						if(order[i]=="H2O"){vapour=i;haveV=true;}
						if(order[i]=="H2O(l)"){liquid=i;haveL=true;}
					}
					if(!haveV||!haveL) {
						if(error)*error="V2 bed: the V2 record lacks H2O or H2O(l)";
						return false;
					}
					fuel=0u;
					tLo=r->TemperatureMinK();
					lRef=r->LiquidWaterLatentHeatReferenceJPerKG();
					if(!r->SensibleEnthalpyBySpeciesOrderJPerKG(vapour,tLo,vapH0,error)||
						!r->SensibleEnthalpyBySpeciesOrderJPerKG(liquid,tLo,liqH0,error)||
						!r->CpJPerKGK("H2O",tLo,vapCp0,error)||!r->CpJPerKGK("H2O(l)",tLo,liqCp0,error))
						return false;
					if(!Positive(lRef)||!Positive(vapCp0)||!Positive(liqCp0)) {
						if(error)*error="V2 bed: invalid V2 water thermo";
						return false;
					}
					return true;
				}
				double Eval( const std::size_t species, const double t ) const
				{
					double h=0.0;
					if(!r->SensibleEnthalpyBySpeciesOrderJPerKG(species,t,h)||!std::isfinite(h)){ok=false;return 0.0;}
					return h;
				}
				double VapH( const double t ) const { return t>=tLo?Eval(vapour,t):vapH0+vapCp0*(t-tLo); }
				double LiqH( const double t ) const { return (t>=tLo?Eval(liquid,t):liqH0+liqCp0*(t-tLo))-lRef; }
				double GasFuelH( const double t ) const { return Eval(fuel,t); }
				double GasWaterH( const double t ) const { return Eval(vapour,t); }
				double MolarMass( const std::size_t species ) const
				{
					const FireThermochemistrySpecies* s=r->FindSpecies(r->SpeciesOrder()[species].c_str());
					return s?s->molecularWeightKGPerKMol:0.0;
				}
			};

			double BedEnthalpy( const RecordThermo& w, const Simulation::CharBed::CellState& c )
			{
				const ProxyThermo& p=Proxy();
				return c.charMassKGPerM2*p.CharH(c.temperatureK)+
					c.waterMassKGPerM2*w.LiqH(c.temperatureK)+
					c.fuelMassKGPerM2*p.FuelLiquidH(c.temperatureK);
			}

			Status ValidateStepInput(
				const FireCharBedV2StepInput& in, const std::size_t face, std::string* error )
			{
				if(!in.state||!in.state->Active())return Invalid(error,"V2 bed: no active bed state");
				const std::size_t faces=in.state->FaceCount();
				if(face>=faces)return Invalid(error,"V2 bed: face index out of range");
				if(!in.gasTemperatureK||in.gasTemperatureK->size()!=faces||
					!in.gasDensityKGPerM3||in.gasDensityKGPerM3->size()!=faces)
					return Invalid(error,"V2 bed: gas temperature/density must have one value per floor face");
				if(!Positive(in.timeStepS))return Invalid(error,"V2 bed: invalid substep");
				if(!std::isfinite(in.acceptedTemperatureMinK)||!std::isfinite(in.acceptedTemperatureMaxK)||
					in.acceptedTemperatureMinK<kBedRecordMinimumK||
					in.acceptedTemperatureMaxK>kBedRecordMaximumK||
					!(in.acceptedTemperatureMinK<in.acceptedTemperatureMaxK))
					return Invalid(error,"V2 bed: invalid accepted temperature bracket");
				if(!Nonnegative(in.pyrolysisExcessJPerKG))return Invalid(error,"V2 bed: invalid pyrolysis excess");
				if(!Positive(in.pressurePa))return Invalid(error,"V2 bed: invalid pressure");
				if(!in.record||!in.record->IsValid()||in.record->SchemaVersion()!=2u)
					return Invalid(error,"V2 bed: needs the V2 fuel record");
				if(in.record->TemperatureMinK()>in.acceptedTemperatureMinK||
					in.record->TemperatureMaxK()<in.acceptedTemperatureMaxK)
					return Invalid(error,"V2 bed: the accepted bracket exceeds the V2 record domain");
				const FireCharBedState& st=*in.state;
				if(!Nonnegative(st.emissivity)||st.emissivity>1.0||!Nonnegative(st.convectionWPerM2K))
					return Invalid(error,"V2 bed: invalid emissivity or convection coefficient");
				const Simulation::CharBed::CellState& s=st.cells[face];
				if(!Nonnegative(s.charMassKGPerM2)||!Nonnegative(s.waterMassKGPerM2)||
					!Nonnegative(s.fuelMassKGPerM2)||
					!(s.charMassKGPerM2+s.waterMassKGPerM2+s.fuelMassKGPerM2>0.0)||
					!Nonnegative(s.pendingCoolingJPerM2))
					return Invalid(error,"V2 bed: bed masses must be finite, nonnegative and not all zero");
				if(!std::isfinite(s.temperatureK)||s.temperatureK<kBedRecordMinimumK||
					s.temperatureK>in.acceptedTemperatureMaxK)
					return Invalid(error,"V2 bed: bed temperature outside [200 K, T_max]");
				const Simulation::CharBed::Materials& m=BedMaterialsV2();
				if((s.waterMassKGPerM2>0.0&&s.temperatureK>m.water.boilingTemperature)||
					(s.fuelMassKGPerM2>0.0&&s.temperatureK>m.fuel.boilingTemperature))
					return Invalid(error,"V2 bed: retained liquid above its boiling temperature");
				if(s.waterMassKGPerM2>0.0&&s.temperatureK<kWaterFreezingK)
					return Invalid(error,"V2 bed: retained liquid water below 273.15 K (no ice model)");
				const double tg=(*in.gasTemperatureK)[face];
				if(!std::isfinite(tg)||tg<in.acceptedTemperatureMinK||tg>in.acceptedTemperatureMaxK)
					return Invalid(error,"V2 bed: gas temperature outside the accepted bracket");
				if(!Positive((*in.gasDensityKGPerM3)[face]))
					return Invalid(error,"V2 bed: gas density must be positive");
				if(in.deposition&&in.deposition->active) {
					if(!in.deposition->HasData(faces))return Invalid(error,"V2 bed: deposition has the wrong face count");
					if(!Nonnegative(in.deposition->waterMassRateKGPerM2S[face])||
						!Nonnegative(in.deposition->fuelMassRateKGPerM2S[face])||
						!std::isfinite(in.deposition->enthalpyRateWPerM2[face]))
						return Invalid(error,"V2 bed: invalid deposition rates");
				}
				return Status::Ok;
			}

			// The bed energy residual f(T) = storage(T) - dt net(T) at fixed rates.
			// It is non-decreasing in T (the inventory bounds give the retained-liquid
			// and emitted-vapour heat capacities a positive sum, and the closure is
			// non-increasing).
			struct ColumnProblem
			{
				const Simulation::CharBed::Materials* m=nullptr;
				const ProxyThermo* p=nullptr;
				const RecordThermo* w=nullptr;
				Simulation::CharBed::CellState s;
				const FireBedRadiationClosureV2* closure=nullptr;
				double dt=0.0, gasT=0.0, h=0.0;
				double depWater=0.0, depFuel=0.0, depEnthalpy=0.0, excess=0.0;
				double waterRate=0.0, fuelRate=0.0;
				double initialCharH=0.0, initialWaterH=0.0;

				double Conduction( const double t ) const { return h*(t-gasT); }
				double WaterLatent( const double t ) const { return w->VapH(t)-w->LiqH(t); }
				double FuelLatent( const double t ) const { return p->FuelVapH(t)-p->FuelLiquidH(t); }
				double Residual( const double t ) const
				{
					const double storage=s.charMassKGPerM2*(p->CharH(t)-initialCharH)+
						s.waterMassKGPerM2*(w->LiqH(t)-initialWaterH)+
						s.fuelMassKGPerM2*m->fuel.liquidCp*(t-s.temperatureK);
					const double net=(*closure)(t)-Conduction(t)+depEnthalpy-
						depWater*w->LiqH(t)-depFuel*p->FuelLiquidH(t)-
						waterRate*WaterLatent(t)-fuelRate*(FuelLatent(t)+excess);
					return storage-dt*net;
				}
			};

			Status SolveColumn(
				const FireCharBedV2StepInput& in, const std::size_t face,
				const FireBedRadiationClosureV2& closure, const bool lowerBoundOnly,
				FireCharBedV2ColumnResult& out, std::string* error )
			{
				const Status valid=ValidateStepInput(in,face,error);
				if(valid!=Status::Ok)return valid;
				if(!closure)return Invalid(error,"V2 bed: missing radiation closure");
				RecordThermo w;
				if(!w.Build(in.record,error))return Status::Invalid;
				const Simulation::CharBed::Materials& m=BedMaterialsV2();
				const ProxyThermo& proxy=Proxy();
				ColumnProblem p;
				p.m=&m;
				p.p=&proxy;
				p.w=&w;
				p.s=in.state->cells[face];
				p.closure=&closure;
				p.dt=in.timeStepS;
				p.gasT=(*in.gasTemperatureK)[face];
				p.h=in.state->convectionWPerM2K;
				p.excess=in.pyrolysisExcessJPerKG;
				if(in.deposition&&in.deposition->active) {
					p.depWater=in.deposition->waterMassRateKGPerM2S[face];
					p.depFuel=in.deposition->fuelMassRateKGPerM2S[face];
					p.depEnthalpy=in.deposition->enthalpyRateWPerM2[face];
				}
				p.initialCharH=proxy.CharH(p.s.temperatureK);
				p.initialWaterH=w.LiqH(p.s.temperatureK);
				const double dt=p.dt;
				const double waterAvailable=p.s.waterMassKGPerM2+dt*p.depWater;
				const double fuelAvailable=p.s.fuelMassKGPerM2+dt*p.depFuel;
				// The non-negative outgassing intervals (§4.4.2).
				const double waterLimit=p.s.waterMassKGPerM2/dt+p.depWater;
				const double fuelLimit=p.s.fuelMassKGPerM2/dt+p.depFuel;
				if(!std::isfinite(waterAvailable)||!std::isfinite(fuelAvailable)||
					!std::isfinite(waterLimit)||!std::isfinite(fuelLimit))
					return Invalid(error,"V2 bed: deposition inventory overflows");

				double lo=kBedRecordMinimumK, hi=in.acceptedTemperatureMaxK;
				// Saturation walk in boiling order (water first on a tie), as Phase 2.
				const bool waterFirst=m.water.boilingTemperature<=m.fuel.boilingTemperature;
				for(unsigned int pass=0u;pass<2u;++pass) {
					const bool isWater=(pass==0u)==waterFirst;
					const double boiling=isWater?m.water.boilingTemperature:m.fuel.boilingTemperature;
					const double limit=isWater?waterLimit:fuelLimit;
					double& rate=isWater?p.waterRate:p.fuelRate;
					if(limit==0.0)continue;
					if(boiling>hi)break;
					if(boiling<lo){rate=limit;continue;}
					const double before=p.Residual(boiling);
					if(!std::isfinite(before)||!w.ok)return Invalid(error,"V2 bed: saturation residual overflows");
					if(before>=0.0)break;              // subcooled or just reaching saturation
					rate=limit;
					const double after=p.Residual(boiling);
					if(!std::isfinite(after)||!w.ok)return Invalid(error,"V2 bed: outgassing residual overflows");
					lo=boiling;
					if(after<0.0)continue;              // fully vaporized, sensible heat remains
					if(after>0.0) {
						const double burden=isWater?p.WaterLatent(boiling):p.FuelLatent(boiling)+p.excess;
						rate=std::min(limit,(-before/dt)/burden);
					}
					hi=boiling;
					break;
				}
				const double waterLost=p.waterRate==waterLimit?waterAvailable:std::min(waterAvailable,dt*p.waterRate);
				const double fuelLost=p.fuelRate==fuelLimit?fuelAvailable:std::min(fuelAvailable,dt*p.fuelRate);
				Simulation::CharBed::CellState next=p.s;
				next.waterMassKGPerM2=waterAvailable-waterLost;
				next.fuelMassKGPerM2=fuelAvailable-fuelLost;
				if(next.waterMassKGPerM2>0.0)hi=std::min(hi,m.water.boilingTemperature);
				if(next.fuelMassKGPerM2>0.0)hi=std::min(hi,m.fuel.boilingTemperature);
				if(lo>hi)return Retry(error,"V2 bed: no temperature interval retains the liquid inventory");

				// Smallest binary64 T in [lo, hi] with f(T) >= 0 (monotone in the closure).
				double temperature=0.0;
				const double fLo=p.Residual(lo);
				if(!std::isfinite(fLo)||!w.ok)return Invalid(error,"V2 bed: residual overflows");
				if(fLo>=0.0) {
					if(fLo>0.0&&lo==kBedRecordMinimumK&&!lowerBoundOnly)
						return Retry(error,"V2 bed: the bed would cool below its 200 K record domain");
					temperature=lo;
				} else {
					const double fHi=p.Residual(hi);
					if(!std::isfinite(fHi)||!w.ok)return Invalid(error,"V2 bed: residual overflows");
					if(fHi<0.0) {
						if(hi>=in.acceptedTemperatureMaxK)
							return Retry(error,"V2 bed: the bed would heat above T_max");
						temperature=hi;   // pinned at a retained liquid's boiling point
					} else {
						double a=lo, b=hi;
						for(unsigned int it=0u;it<256u;++it) {
							const double mid=a+(b-a)*0.5;
							if(mid==a||mid==b)break;
							const double v=p.Residual(mid);
							if(!std::isfinite(v)||!w.ok)return Invalid(error,"V2 bed: residual overflows");
							if(v<0.0)a=mid; else b=mid;
						}
						temperature=b;
					}
				}
				next.temperatureK=temperature;

				FireCharBedV2ColumnResult r;
				if(lowerBoundOnly) {
					// A lower bound (seed or sub-solution iterate) only needs T.
					r.temperatureK=temperature;
					out=r;
					return Status::Ok;
				}
				if(next.waterMassKGPerM2>0.0&&temperature<kWaterFreezingK)
					return Retry(error,"V2 bed: retained liquid water would cool below 273.15 K (no ice model)");
				const double residual=p.Residual(temperature);
				r.temperatureK=temperature;
				r.fuelMassFluxKGPerM2S=p.fuelRate;
				r.waterMassFluxKGPerM2S=p.waterRate;
				r.netRadiationWPerM2=closure(temperature);
				// Fold the root residual into the conduction: the ledger then closes.
				r.conductionWPerM2=p.Conduction(temperature)-residual/dt;
				const double waterVapourBed=p.waterRate*w.VapH(temperature);
				const double fuelVapourBed=p.fuelRate*proxy.FuelVapH(temperature);
				r.totalEnergyFluxWPerM2=r.conductionWPerM2+waterVapourBed+fuelVapourBed;
				r.pyrolysisReactionWPerM2=p.fuelRate*p.excess;
				r.injectionTemperatureK=std::max(temperature,in.acceptedTemperatureMinK);
				double gasWater=0.0, gasFuel=0.0;
				if(p.waterRate>0.0)gasWater=p.waterRate*w.GasWaterH(r.injectionTemperatureK);
				if(p.fuelRate>0.0)gasFuel=p.fuelRate*w.GasFuelH(r.injectionTemperatureK);
				if(!w.ok)return Invalid(error,"V2 bed: V2 record enthalpy failed");
				r.vapourEnthalpyFluxWPerM2=gasWater+gasFuel;
				// The heptane proxy's vapour enthalpy vs the V2 fuel species: kept out of
				// q''_conv (and so out of the cooling clamp), published on its own.
				r.fuelRecordMismatchWPerM2=fuelVapourBed-gasFuel;
				r.conductiveFluxWPerM2=r.totalEnergyFluxWPerM2-r.vapourEnthalpyFluxWPerM2-r.fuelRecordMismatchWPerM2;
				if(!FireCharBedV2InjectionDensityKGPerM3(p.fuelRate,p.waterRate,r.injectionTemperatureK,
					w.MolarMass(w.fuel),w.MolarMass(w.vapour),in.pressurePa,(*in.gasDensityKGPerM3)[face],
					r.injectionDensityKGPerM3,error))return Status::Invalid;
				r.next=next;
				r.initialEnthalpyJPerM2=BedEnthalpy(w,p.s);
				r.finalEnthalpyJPerM2=BedEnthalpy(w,next);
				if(!w.ok)return Invalid(error,"V2 bed: V2 record enthalpy failed");
				for(const double v:{r.netRadiationWPerM2,r.conductionWPerM2,r.totalEnergyFluxWPerM2,
					r.conductiveFluxWPerM2,r.vapourEnthalpyFluxWPerM2,r.pyrolysisReactionWPerM2,
					r.fuelRecordMismatchWPerM2,r.initialEnthalpyJPerM2,r.finalEnthalpyJPerM2,
					next.waterMassKGPerM2,next.fuelMassKGPerM2})
					if(!std::isfinite(v))return Invalid(error,"V2 bed: column result overflows");
				if(next.waterMassKGPerM2<0.0||next.fuelMassKGPerM2<0.0)
					return Invalid(error,"V2 bed: negative retained inventory");
				out=r;
				return Status::Ok;
			}

			Status LowerBedEnthalpyAtFixedInventory(
				const RecordThermo& w, Simulation::CharBed::CellState& cell,
				const double amountJPerM2, std::string* error )
			{
				if(amountJPerM2==0.0)return Status::Ok;
				if(!Nonnegative(amountJPerM2))return Invalid(error,"V2 bed: invalid banked cooling");
				const double target=BedEnthalpy(w,cell)-amountJPerM2;
				Simulation::CharBed::CellState probe=cell;
				const auto h=[&](const double t){ probe.temperatureK=t; return BedEnthalpy(w,probe); };
				const double floorT=cell.waterMassKGPerM2>0.0?kWaterFreezingK:kBedRecordMinimumK;
				double a=floorT, b=cell.temperatureK;
				if(!(b>a)||target<h(a))
					return Retry(error,"V2 bed: banked cooling takes the bed below its floor (200 K, or 273.15 K wet)");
				for(unsigned int it=0u;it<256u;++it) {
					const double mid=a+(b-a)*0.5;
					if(mid==a||mid==b)break;
					if(h(mid)<target)a=mid; else b=mid;
				}
				if(!w.ok)return Invalid(error,"V2 bed: V2 record enthalpy failed");
				cell.temperatureK=std::fabs(h(a)-target)<=std::fabs(h(b)-target)?a:b;
				return Status::Ok;
			}

			float CanonicalWord( const double v )
			{
				const float f=static_cast<float>(v);
				return f==0.0f?0.0f:f;
			}

			bool InletMask( const FireCharBedV2ColumnResult& c )
			{
				return static_cast<float>(c.fuelMassFluxKGPerM2S)>0.0f||
					static_cast<float>(c.waterMassFluxKGPerM2S)>0.0f;
			}

			bool Binary32( const double v )
			{
				return std::isfinite(v)&&std::fabs(v)<=static_cast<double>(std::numeric_limits<float>::max());
			}

			bool Report( const Status s, bool* retryable )
			{
				if(retryable)*retryable=s==Status::Retry;
				return s==Status::Ok;
			}
		}

		double FireCharBedV2MinimumTemperatureK()
		{
			return kBedRecordMinimumK;
		}

		double FireCharBedV2EnthalpyJPerM2(
			const Simulation::CharBed::CellState& cell, const FireSimulationMethaneRecord& record )
		{
			RecordThermo w;
			if(!w.Build(&record,nullptr))return std::numeric_limits<double>::quiet_NaN();
			const double h=BedEnthalpy(w,cell);
			return w.ok?h:std::numeric_limits<double>::quiet_NaN();
		}

		double FireCharBedV2VapourEnthalpyJPerKG(
			const bool water, const double temperatureK, const FireSimulationMethaneRecord& record )
		{
			if(!water)return Proxy().FuelVapH(temperatureK);
			RecordThermo w;
			if(!w.Build(&record,nullptr))return std::numeric_limits<double>::quiet_NaN();
			const double h=w.VapH(temperatureK);
			return w.ok?h:std::numeric_limits<double>::quiet_NaN();
		}

		bool SolveFireCharBedV2Column(
			const FireCharBedV2StepInput& input, const std::size_t face,
			const FireBedRadiationClosureV2& netRadiationWPerM2,
			FireCharBedV2ColumnResult& result, std::string* error, bool* retryable )
		{
			return Report(SolveColumn(input,face,netRadiationWPerM2,false,result,error),retryable);
		}

		bool FireCharBedV2LowerBoundTemperatureK(
			const FireCharBedV2StepInput& input, const std::size_t face,
			const FireBedRadiationClosureV2& netRadiationWPerM2,
			double& temperatureK, std::string* error, bool* retryable )
		{
			// A lower bound only: it may clamp at 200 K.
			FireCharBedV2ColumnResult r;
			if(!Report(SolveColumn(input,face,netRadiationWPerM2,true,r,error),retryable))return false;
			temperatureK=r.temperatureK;
			return true;
		}

		bool FireCharBedV2ZeroIrradianceTemperatureK(
			const FireCharBedV2StepInput& input, const std::size_t face,
			double& temperatureK, std::string* error, bool* retryable )
		{
			if(!input.state) {
				if(retryable)*retryable=false;
				return Fail(error,"V2 bed: no bed state");
			}
			const double eps=input.state->emissivity;
			const FireBedRadiationClosureV2 closure=[eps](const double t) {
				return -eps*FireSixFluxDirectionalBlackbodyWPerM2(t);
			};
			return FireCharBedV2LowerBoundTemperatureK(input,face,closure,temperatureK,error,retryable);
		}

		double FireSixFluxDirectionalBlackbodyWPerM2( const double temperatureK )
		{
			const double t2=temperatureK*temperatureK;
			return ((2.0/3.0)*kSigma)*(t2*t2);
		}

		bool FireCharBedV2InjectionDensityKGPerM3(
			const double fuelMassFluxKGPerM2S, const double waterMassFluxKGPerM2S,
			const double injectionTemperatureK, const double fuelMolarMassKGPerKMol,
			const double waterMolarMassKGPerKMol, const double pressurePa,
			const double cellGasDensityKGPerM3, double& result, std::string* error )
		{
			if(!Nonnegative(fuelMassFluxKGPerM2S)||!Nonnegative(waterMassFluxKGPerM2S))
				return Fail(error,"rho_inj: mass fluxes must be finite and nonnegative");
			const double total=fuelMassFluxKGPerM2S+waterMassFluxKGPerM2S;
			if(total>1e-30) {
				if(!Positive(injectionTemperatureK)||!Positive(pressurePa)||
					!Positive(fuelMolarMassKGPerKMol)||!Positive(waterMolarMassKGPerKMol))
					return Fail(error,"rho_inj: invalid temperature, pressure or molar masses");
				const double molarFlux=fuelMassFluxKGPerM2S/fuelMolarMassKGPerKMol+
					waterMassFluxKGPerM2S/waterMolarMassKGPerKMol;
				const double rho=pressurePa*total/(kUniversalGasJPerKMolK*injectionTemperatureK*molarFlux);
				if(!Positive(rho))return Fail(error,"rho_inj overflows");
				result=rho;
				return true;
			}
			if(!Positive(cellGasDensityKGPerM3))
				return Fail(error,"rho_inj: quenched face needs a positive gas density");
			result=cellGasDensityKGPerM3;
			return true;
		}

		bool ClampFireCharBedV2HostCooling(
			const std::vector<double>& cellHeadroomJPerM3,
			const std::vector<double>& interphaseThermalExcessJPerM3,
			const double timeStepS, const double cellWidthM,
			const FireSimulationMethaneRecord& record,
			std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<double>& bankedCoolingJPerM2,
			std::vector<double>& coolingScale,
			std::string* error, bool* retryable )
		{
			if(retryable)*retryable=false;
			const std::size_t faces=columns.size();
			if(cellHeadroomJPerM3.size()!=faces||
				(!interphaseThermalExcessJPerM3.empty()&&interphaseThermalExcessJPerM3.size()!=faces))
				return Fail(error,"V2 bed clamp: headroom/excess must have one value per floor face");
			if(!Positive(timeStepS)||!Positive(cellWidthM))
				return Fail(error,"V2 bed clamp: invalid substep or cell width");
			RecordThermo w;
			if(!w.Build(&record,error))return false;
			std::vector<FireCharBedV2ColumnResult> out=columns;
			std::vector<double> banked(faces,0.0), scale(faces,1.0);
			for(std::size_t f=0u;f<faces;++f) {
				const double headroom=cellHeadroomJPerM3[f];
				const double excess=interphaseThermalExcessJPerM3.empty()?0.0:interphaseThermalExcessJPerM3[f];
				const double q=out[f].conductiveFluxWPerM2;
				if(!Nonnegative(headroom)||!std::isfinite(excess)||!std::isfinite(q))
					return Fail(error,"V2 bed clamp: invalid headroom, excess or conductive flux");
				const double bedCooling=std::max(0.0,-timeStepS*q/cellWidthM);
				const double interphaseCooling=std::max(0.0,-excess);
				const double total=bedCooling+interphaseCooling;
				if(!(total>headroom))continue;
				const double lambda=headroom/total;   // total > headroom >= 0
				scale[f]=lambda;
				if(q>=0.0)continue;
				const double throttled=lambda*q;
				const double bankJPerM2=timeStepS*(throttled-q);  // >= 0: heat the bed did not get
				out[f].conductiveFluxWPerM2=throttled;
				out[f].conductionWPerM2+=throttled-q;
				out[f].totalEnergyFluxWPerM2+=throttled-q;
				const Status s=LowerBedEnthalpyAtFixedInventory(w,out[f].next,bankJPerM2,error);
				if(s!=Status::Ok)return Report(s,retryable);
				banked[f]=bankJPerM2;
			}
			columns.swap(out);
			bankedCoolingJPerM2.swap(banked);
			coolingScale.swap(scale);
			return true;
		}

		bool PackFireCharBedV2Faces(
			const std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<FireCharBedV2Face>& faces,
			std::string* error )
		{
			std::vector<FireCharBedV2Face> out(columns.size());
			for(std::size_t f=0u;f<columns.size();++f) {
				const FireCharBedV2ColumnResult& c=columns[f];
				if(!Nonnegative(c.fuelMassFluxKGPerM2S)||!Nonnegative(c.waterMassFluxKGPerM2S)||
					!Binary32(c.fuelMassFluxKGPerM2S)||!Binary32(c.waterMassFluxKGPerM2S)||
					!Binary32(c.totalEnergyFluxWPerM2))
					return Fail(error,"V2 bed pack: face words are not finite binary32");
				const bool mask=InletMask(c);
				out[f].bottomInletMask=mask?1.0f:0.0f;
				out[f].fuelMassFluxKGPerM2S=CanonicalWord(c.fuelMassFluxKGPerM2S);
				out[f].waterMassFluxKGPerM2S=CanonicalWord(c.waterMassFluxKGPerM2S);
				out[f].wallThermalFluxWPerM2=CanonicalWord(c.totalEnergyFluxWPerM2);
			}
			faces.swap(out);
			return true;
		}

		bool PackFireCharBedV2InletFaces(
			const std::vector<FireCharBedV2ColumnResult>& columns,
			std::vector<FireCharBedV2InletFace>& faces,
			std::string* error )
		{
			std::vector<FireCharBedV2InletFace> out(columns.size());
			for(std::size_t f=0u;f<columns.size();++f) {
				const FireCharBedV2ColumnResult& c=columns[f];
				const double flux=c.fuelMassFluxKGPerM2S+c.waterMassFluxKGPerM2S;
				if(!Nonnegative(c.fuelMassFluxKGPerM2S)||!Nonnegative(c.waterMassFluxKGPerM2S)||
					!Binary32(flux)||!Binary32(c.injectionDensityKGPerM3)||
					!(static_cast<float>(c.injectionDensityKGPerM3)>0.0f))
					return Fail(error,"V2 bed pack: inlet words are not finite positive binary32");
				const bool mask=InletMask(c);
				out[f].bottomInletMask=mask?1.0f:0.0f;
				out[f].massFluxKGPerM2S=mask?CanonicalWord(flux):0.0f;
				out[f].injectionDensityKGPerM3=static_cast<float>(c.injectionDensityKGPerM3);
			}
			faces.swap(out);
			return true;
		}
	}
}
