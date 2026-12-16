//////////////////////////////////////////////////////////////////////
//
//  FireProductionSourceV2.cpp - see FireProductionSourceV2.h
//
//  Phase 3a Lane A: the V2 thermochemistry (Appendix A §2.1, §4.1.1-§4.1.3,
//  §4.2.1) and the V2 canonical source authority (§2.2.3).  All of it is a
//  separate V2 code path; no V1 function or byte changes.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionSourceV2.h"
#include "FireProductionSourceKernel.h"
#include "FireCase.h"
#include "../Simulation/Fire/FireSixFluxRadiationV2.h"
#include "../Simulation/Fire/FireWetCompanion.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <queue>
#include <sstream>
#include <system_error>

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			typedef FireManifoldV2 V2;
			typedef std::array<double,FireSpeciesV2Count> SpeciesArray;
			constexpr std::size_t kD=V2::ComponentCount;
			constexpr std::size_t kS=FireSpeciesV2Count;
			constexpr std::size_t kQ0=V2::FuelMixtureFractionComponent;
			constexpr std::size_t kQ1=V2::WaterMixtureFractionComponent;
			constexpr std::size_t kH=V2::EnergyComponent;
			constexpr std::size_t kSpecies=V2::SpeciesBegin;
			constexpr std::size_t kGasSpecies=6u;     // FUEL..CO
			constexpr double kR=8314.46261815324;     // J/(kmol K)

			inline std::size_t Comp(const std::size_t species){ return kSpecies+species; }

			inline double CanonicalDouble(const double value){ return value==0.0?0.0:value; }
			inline float CanonicalFloat(const double value)
			{
				const float result=static_cast<float>(value);
				return result==0.0f?0.0f:result;
			}

			bool IsV2Record(const FireSimulationMethaneRecord& fuel)
			{
				const std::vector<std::string>& order=fuel.SpeciesOrder();
				return fuel.IsValid()&&fuel.SchemaVersion()==2u&&order.size()==kS&&
					order[FireSpeciesV2O2]=="O2"&&order[FireSpeciesV2H2O]=="H2O"&&
					order[FireSpeciesV2CO2]=="CO2"&&
					order[FireSpeciesV2Carbon]=="C(gr)"&&order[FireSpeciesV2Liquid]=="H2O(l)"&&
					fuel.PrimaryReactionDelta().size()==kS&&
					fuel.AdmissibilityBoundsV2().coefficients.size()==
						FireAdmissibilityBoundsV2::RowCount*FireAdmissibilityBoundsV2::ColumnCount&&
					fuel.LiquidWaterLatentHeatReferenceJPerKG()>0.0;
			}

			double RoundoffFactor(const FireStateProducerPrecision precision)
			{
				if(precision==FireStateProducerPrecision::Binary64)
					return kFireV2AcceptedStateKappaEpsilon64*std::numeric_limits<double>::epsilon();
				if(precision==FireStateProducerPrecision::Binary32)
					return kFireV2AcceptedStateKappaEpsilon32*
						static_cast<double>(std::numeric_limits<float>::epsilon());
				return 0.0;
			}

			double SourcePacketFactor(const FireStateProducerPrecision precision)
			{
				return precision==FireStateProducerPrecision::Binary32?
					kFireV2SourcePacketFactorEpsilon32*static_cast<double>(std::numeric_limits<float>::epsilon()):
					kFireV2SourcePacketFactorEpsilon64*std::numeric_limits<double>::epsilon();
			}

			bool Enthalpies(const FireSimulationMethaneRecord& fuel,const double temperatureK,
				SpeciesArray& result,std::string* error)
			{
				return fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(temperatureK,result.data(),
					result.size(),error);
			}

			double MolecularWeight(const FireSimulationMethaneRecord& fuel,const std::size_t species)
			{
				const FireThermochemistrySpecies* entry=fuel.FindSpecies(fuel.SpeciesOrder()[species].c_str());
				return entry?entry->molecularWeightKGPerKMol:0.0;
			}

			//! The fixed enthalpy bounds of rows 11..12: lower[s] = h_s(250 K),
			//! upper[s] = h_s(5000 K), read back from the record's rows.
			void EnthalpyBlockBounds(const FireSimulationMethaneRecord& fuel,double* bounds)
			{
				const std::vector<double>& coefficients=fuel.AdmissibilityBoundsV2().coefficients;
				const std::size_t columns=FireAdmissibilityBoundsV2::ColumnCount;
				for(std::size_t species=0u;species<kS;++species){
					bounds[species]=coefficients[11u*columns+kSpecies+species];
					bounds[kS+species]=-coefficients[12u*columns+kSpecies+species];
				}
			}

			//! The §4.1.1 predicate (rows 0..12, then the certified A_3s rows).
			bool ValidateCore(const FireSimulationMethaneRecord& fuel,const double* state,
				const std::size_t count,const FireStateProducerPrecision precision,
				std::string* error,std::size_t* violatedRow)
			{
				if(violatedRow)*violatedRow=kFireV2InputViolation;
				const double roundoff=RoundoffFactor(precision);
				if(!IsV2Record(fuel)||!state||count!=kD||!(roundoff>0.0))
					return Fail(error,"V2 accepted-state input is invalid");
				for(std::size_t component=0u;component<kD;++component)
					if(!std::isfinite(state[component]))
						return Fail(error,"V2 accepted state is non-finite");
				double totalMass=0.0;
				for(std::size_t species=0u;species<kS;++species)totalMass+=state[Comp(species)];
				if(!(totalMass>0.0)||!std::isfinite(totalMass))
					return Fail(error,"V2 accepted state has no finite positive mass");
				double rows[FireAdmissibilityBoundsV2::RowCount]={};
				if(!fuel.AdmissibilityRowValuesV2(state,count,rows,FireAdmissibilityBoundsV2::RowCount,error))
					return false;
				double bounds[2u*kS]={};
				EnthalpyBlockBounds(fuel,bounds);
				const double massScale=FireManifoldV2MassBlockScale(state,fuel.WaterProductMassPerFuelMass());
				const double energyScale=FireManifoldV2EnergyBlockScale(state,bounds);
				const std::vector<std::string>& names=fuel.AdmissibilityBoundsV2().rowNames;
				for(std::size_t row=0u;row<FireAdmissibilityBoundsV2::RowCount;++row){
					const double scale=row<FireAdmissibilityBoundsV2::MassRowCount?massScale:energyScale;
					if(!(rows[row]<=roundoff*scale)){
						if(violatedRow)*violatedRow=row;
						std::ostringstream message;message.precision(17);
						message<<"V2 accepted state violates row "<<row<<" ("<<
							(row<names.size()?names[row]:std::string("?"))<<"): value="<<rows[row]
							<<" tolerance="<<roundoff*scale;
						return Fail(error,message.str());
					}
				}
				const FireCertifiedNullspace& affine=fuel.ConservativeReconstruction();
				if(affine.stateDimension!=V2::MassStateDimension||
					affine.constraintMatrix.size()!=affine.constraintRows*affine.stateDimension){
					if(violatedRow)*violatedRow=kFireV2AffineRowViolation;
					return Fail(error,"V2 accepted-state affine certificate is invalid");
				}
				for(std::size_t row=0u;row<affine.constraintRows;++row){
					double residual=0.0,scale=0.0;
					for(std::size_t column=0u;column<affine.stateDimension;++column){
						const double term=affine.constraintMatrix[row*affine.stateDimension+column]*state[column];
						residual+=term;scale+=std::fabs(term);
					}
					if(!std::isfinite(residual)||std::fabs(residual)>roundoff*std::max(1.0,scale)){
						if(violatedRow)*violatedRow=kFireV2AffineRowViolation;
						return Fail(error,"V2 accepted state violates the certified A_3s affine rows");
					}
				}
				if(violatedRow)*violatedRow=FireAdmissibilityBoundsV2::RowCount;
				return true;
			}

			bool SignedEnergy(const FireSimulationMethaneRecord& fuel,const double* state,
				const double temperatureK,double& result,std::string* error)
			{
				SpeciesArray enthalpy;
				if(!Enthalpies(fuel,temperatureK,enthalpy,error))return false;
				result=0.0;
				for(std::size_t species=0u;species<kS;++species)result+=state[Comp(species)]*enthalpy[species];
				return std::isfinite(result)||Fail(error,"V2 signed sensible energy overflowed");
			}

			//! Certified lower bound of the signed mixture heat capacity on [lower, upper].
			double CertifiedHeatCapacityLower(const FireSimulationMethaneRecord& fuel,
				const double* state,const double lowerK,const double upperK)
			{
				double result=0.0;
				for(std::size_t speciesIndex=0u;speciesIndex<kS;++speciesIndex){
					const FireThermochemistrySpecies* species=
						fuel.FindSpecies(fuel.SpeciesOrder()[speciesIndex].c_str());
					if(!species)return -1.0;
					double speciesLower=std::numeric_limits<double>::infinity(),speciesUpper=0.0;
					for(const FireThermochemistrySegment& segment:species->segments)if(
						segment.temperatureMaxK>=lowerK&&segment.temperatureMinK<=upperK){
						speciesLower=std::min(speciesLower,segment.certifiedCpLowerJPerKGK);
						const double boundedLower=std::max(lowerK,segment.temperatureMinK);
						const double boundedUpper=std::min(upperK,segment.temperatureMaxK);
						double absolutePolynomial=std::fabs(segment.coefficients[0])/
							(boundedLower*boundedLower)+std::fabs(segment.coefficients[1])/boundedLower+
							std::fabs(segment.coefficients[2]);
						double power=boundedUpper;
						for(std::size_t coefficient=3u;coefficient<7u;++coefficient){
							absolutePolynomial+=std::fabs(segment.coefficients[coefficient])*power;
							power*=boundedUpper;
						}
						speciesUpper=std::max(speciesUpper,absolutePolynomial*kR/
							species->molecularWeightKGPerKMol);
					}
					if(!std::isfinite(speciesLower)||!std::isfinite(speciesUpper))return -1.0;
					const double density=state[Comp(speciesIndex)];
					result+=density>=0.0?density*speciesLower:density*speciesUpper;
				}
				return std::isfinite(result)?result:-1.0;
			}

			//! Bisection of the signed energy on [lower, upper]; energies at an end or within
			//! `tolerance` outside the bracket clamp to that end, beyond it fail.  An energy
			//! inside the bracket always bisects (a within-tolerance band *inside* would snap
			//! valid states near 250 K and 5000 K to the ends: up to ~0.7 K in binary32).
			bool InvertEnergy(const FireSimulationMethaneRecord& fuel,const double* state,
				const double lowerK,const double upperK,const double tolerance,
				double& temperatureK,std::string* error)
			{
				double lowerEnergy=0.0,upperEnergy=0.0;
				if(!SignedEnergy(fuel,state,lowerK,lowerEnergy,error)||
					!SignedEnergy(fuel,state,upperK,upperEnergy,error))return false;
				const double energy=state[kH];
				if(energy<lowerEnergy-tolerance||energy>upperEnergy+tolerance){
					std::ostringstream message;message.precision(17);
					message<<"V2 sensible energy is outside its inversion bracket ["<<lowerK<<", "
						<<upperK<<"] K: E="<<energy<<" E(lo)="<<lowerEnergy<<" E(hi)="<<upperEnergy;
					return Fail(error,message.str());
				}
				if(energy<=lowerEnergy){temperatureK=lowerK;return true;}
				if(energy>=upperEnergy){temperatureK=upperK;return true;}
				double lower=lowerK,upper=upperK;
				for(unsigned int iteration=0u;iteration<200u;++iteration){
					const double midpoint=0.5*(lower+upper);double midpointEnergy=0.0;
					if(midpoint==lower||midpoint==upper)break;
					if(!SignedEnergy(fuel,state,midpoint,midpointEnergy,error))return false;
					if(midpointEnergy<energy)lower=midpoint;else upper=midpoint;
				}
				temperatureK=0.5*(lower+upper);
				return std::isfinite(temperatureK)||Fail(error,"V2 temperature inversion is non-finite");
			}

			//! Inversion tolerance kappa*eps*energy-block scale of the bracket's bounds.
			bool InversionTolerance(const FireSimulationMethaneRecord& fuel,const double* state,
				const double lowerK,const double upperK,const FireStateProducerPrecision precision,
				double& tolerance,std::string* error)
			{
				SpeciesArray lower,upper;
				if(!Enthalpies(fuel,lowerK,lower,error)||!Enthalpies(fuel,upperK,upper,error))return false;
				double bounds[2u*kS];
				for(std::size_t species=0u;species<kS;++species){
					bounds[species]=lower[species];bounds[kS+species]=upper[species];
				}
				tolerance=RoundoffFactor(precision)*FireManifoldV2EnergyBlockScale(state,bounds);
				return (std::isfinite(tolerance)&&tolerance>0.0)||
					Fail(error,"V2 inversion tolerance is invalid");
			}

			//! Validated temperature inversion on [lower, upper] (no pressure ratio).
			bool InvertTemperature(const FireSimulationMethaneRecord& fuel,const double* state,
				const double lowerK,const double upperK,const FireStateProducerPrecision precision,
				double& temperatureK,std::string* error)
			{
				if(!ValidateCore(fuel,state,kD,precision,error,0))return false;
				if(!(CertifiedHeatCapacityLower(fuel,state,lowerK,upperK)>0.0))
					return Fail(error,"V2 accepted inversion lacks a positive certified heat capacity");
				double tolerance=0.0;
				return InversionTolerance(fuel,state,lowerK,upperK,precision,tolerance,error)&&
					InvertEnergy(fuel,state,lowerK,upperK,tolerance,temperatureK,error);
			}

			//! Validated inversion on [lower, upper] at the state's precision class.
			bool InvertState(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
				const double lowerK,const double upperK,const FireStateProducerPrecision precision,
				double& temperatureK,std::string* error)
			{
				return InvertTemperature(fuel,state.data(),lowerK,upperK,precision,temperatureK,error);
			}

			//! G(a, T) = integral of F(T)/T^2 dT, F the NASA-9 cp/R antiderivative.
			double CpAntiderivativeOverT2(const double* a,const double t)
			{
				const double logT=std::log(t);
				return a[0]/(2.0*t*t)-a[1]*(logT+1.0)/t+a[2]*logT+a[3]*t/2.0+
					a[4]*t*t/6.0+a[5]*t*t*t/12.0+a[6]*t*t*t*t/20.0;
			}

			const FireThermochemistrySegment* SegmentContaining(const FireThermochemistrySpecies& species,
				const double temperatureK)
			{
				for(const FireThermochemistrySegment& segment:species.segments)
					if(segment.temperatureMinK<=temperatureK&&temperatureK<=segment.temperatureMaxK)
						return &segment;
				return 0;
			}

			//! §2.2.3 step 1: Delta_interphase carries vapour only, v in {FUEL, H2O}
			//! (with its Z_f / Z_w stream); H2O(l) is produced inside the manifold by the
			//! saturation adjustment, never injected by the coupling ports.
			inline bool InterphaseSpecies(const std::size_t species)
			{
				return species==FireSpeciesV2Fuel||species==FireSpeciesV2H2O;
			}

			//! The cone K: the full predicate (rows 0..12 and A_3s).  alpha Q^m satisfies
			//! the homogeneous A_3s Q = 0, and so does every V2 source direction (the
			//! reaction, soot, saturation and Z_f / Z_w stream vectors), so a cone state
			//! off A_3s beyond roundoff is itself a defect worth rejecting.
			bool ConeAdmissible(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
				const FireStateProducerPrecision precision,std::size_t& violatedRow)
			{
				std::string ignored;
				return ValidateCore(fuel,state.data(),state.size(),precision,&ignored,&violatedRow);
			}

			//! Per-call record data: molecular weights and the water curve's segments
			//! (no string lookups or allocation in the per-cell loops).
			struct RecordCache
			{
				double weight[kS]={};
				const FireThermochemistrySpecies* vapour=0;
				const FireThermochemistrySpecies* liquid=0;
				double edges[32]={};
				std::size_t edgeCount=0u;
				double latentReference=0.0, pressure=0.0;
				bool Load(const FireSimulationMethaneRecord& fuel,std::string* error)
				{
					if(!IsV2Record(fuel))return Fail(error,"V2 record cache needs a V2 record");
					for(std::size_t species=0u;species<kS;++species){
						weight[species]=MolecularWeight(fuel,species);
						if(!(weight[species]>0.0))return Fail(error,"V2 record lacks a molecular weight");
					}
					vapour=fuel.FindSpecies("H2O");liquid=fuel.FindSpecies("H2O(l)");
					if(!vapour||!liquid)return Fail(error,"V2 record lacks H2O/H2O(l)");
					edgeCount=0u;
					const FireThermochemistrySpecies* both[2]={vapour,liquid};
					for(const FireThermochemistrySpecies* species:both)
						for(const FireThermochemistrySegment& segment:species->segments){
							const double ends[2]={segment.temperatureMinK,segment.temperatureMaxK};
							for(const double end:ends){
								if(std::find(edges,edges+edgeCount,end)!=edges+edgeCount)continue;
								if(edgeCount==32u)return Fail(error,"V2 water curve has too many segments");
								edges[edgeCount++]=end;
							}
						}
					std::sort(edges,edges+edgeCount);
					latentReference=fuel.LiquidWaterLatentHeatReferenceJPerKG();
					pressure=fuel.ThermodynamicPressurePa();
					return true;
				}
			};

			bool VolumeRatio(const RecordCache& cache,const FireStateV2& state,const double temperatureK,
				double& result,std::string* error)
			{
				double molar=0.0;
				for(std::size_t species=0u;species<kGasSpecies;++species)
					molar+=std::max(0.0,state[Comp(species)])/cache.weight[species];
				result=molar*kR*temperatureK/cache.pressure;
				return (std::isfinite(result)&&result>0.0)||
					Fail(error,"V2 volume ratio has no positive gas");
			}

			// ln(p/p0) = integral_{373.15}^{T} L_v(T')/(R_v T'^2) dT' with
			// L_v W/R = L_ref W/R + (F_v + o_v W/R) - (F_l + o_l W/R), integrated in
			// closed form over the union of the H2O and H2O(l) segment breakpoints.
			bool SaturationPressure(const RecordCache& cache,const double temperatureK,
				double& result,std::string* error)
			{
				const double anchor=kFireV2SaturationTemperatureK;
				const double lo=std::min(anchor,temperatureK),hi=std::max(anchor,temperatureK);
				const double weight=cache.vapour->molecularWeightKGPerKMol;
				double integral=0.0,a=lo;
				for(std::size_t index=0u;index<=cache.edgeCount;++index){
					const double b=index<cache.edgeCount?std::min(hi,cache.edges[index]):hi;
					if(!(b>a))continue;
					const double midpoint=0.5*(a+b);
					const FireThermochemistrySegment* v=SegmentContaining(*cache.vapour,midpoint);
					const FireThermochemistrySegment* l=SegmentContaining(*cache.liquid,midpoint);
					if(!v||!l)return Fail(error,"V2 saturation pressure segment lookup failed");
					const double constant=(cache.latentReference+
						v->sensibleEnthalpyOffsetJPerKG-l->sensibleEnthalpyOffsetJPerKG)*weight/kR;
					integral+=constant*(1.0/a-1.0/b)+
						(CpAntiderivativeOverT2(v->coefficients,b)-CpAntiderivativeOverT2(v->coefficients,a))-
						(CpAntiderivativeOverT2(l->coefficients,b)-CpAntiderivativeOverT2(l->coefficients,a));
					a=b;
					if(a>=hi)break;
				}
				if(temperatureK<anchor)integral=-integral;
				result=cache.pressure*std::exp(integral);
				return (std::isfinite(result)&&result>0.0)||
					Fail(error,"V2 saturation pressure is non-finite");
			}

			//! The parcel burden shared by the CFT and soot-sheet predicates.
			bool ParcelReaches(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
				const double temperatureK,const double targetTemperatureK,const double heatFactor,
				const double sootYield,bool& reaches,std::string* error)
			{
				reaches=false;
				const double fuelDensity=state[Comp(FireSpeciesV2Fuel)];
				const double oxygenDensity=state[Comp(FireSpeciesV2O2)];
				if(fuelDensity<=0.0||oxygenDensity<=0.0)return true;
				const double stoichiometric=fuel.StoichiometricOxygenKGPerKGFuel();
				const bool lean=fuelDensity<=oxygenDensity/stoichiometric;
				const double scale=lean?stoichiometric/oxygenDensity:1.0/fuelDensity;
				const double extent=lean?1.0:(oxygenDensity/fuelDensity)/stoichiometric;
				SpeciesArray beginning,target;
				if(!Enthalpies(fuel,temperatureK,beginning,error)||
					!Enthalpies(fuel,targetTemperatureK,target,error))return false;
				const std::vector<double>& primary=fuel.PrimaryReactionDelta();
				SpeciesArray product;
				for(std::size_t species=0u;species<kS;++species)product[species]=extent*primary[species];
				const double formed=extent*sootYield;
				product[FireSpeciesV2Carbon]+=formed;
				product[FireSpeciesV2O2]+=fuel.SootOxygenKGPerKGCarbon()*formed;
				product[FireSpeciesV2CO2]-=fuel.SootCO2KGPerKGCarbon()*formed;
				double available=heatFactor*extent*
					(fuel.LowerHeatingValueJPerKG()-sootYield*fuel.SootHeatReleaseJPerKGCarbon());
				double required=0.0;
				for(std::size_t species=0u;species<kS;++species){
					if(species==FireSpeciesV2Liquid)continue;   // flashed once below
					const double parcel=species==FireSpeciesV2Fuel?1.0:state[Comp(species)]*scale;
					available+=parcel*beginning[species];
					required+=(parcel+product[species])*target[species];
				}
				// §4.1.2: the parcel's liquid enters at h_l(T) and leaves as vapour at the
				// target, paying L_v(T_ref) once: never counted again in the loop above.
				const double liquid=std::max(0.0,state[Comp(FireSpeciesV2Liquid)])*scale;
				available+=liquid*beginning[FireSpeciesV2Liquid];
				required+=liquid*(fuel.LiquidWaterLatentHeatReferenceJPerKG()+target[FireSpeciesV2H2O]);
				if(!std::isfinite(available)||!std::isfinite(required))
					return Fail(error,"V2 parcel burden is non-finite");
				reaches=available>=required;return true;
			}

			const double kSootLspZLowerRatio=1.5, kSootLspZUpperRatio=2.8;
			const double kSootLspReferenceK=1500.0, kSootLspActivationK=2000.0;
			const double kSootLspMinimumK=1000.0, kSootLspRampTopK=1300.0;
			const double kSootLtbPreExponential=1.085e5, kSootLtbActivationK=19780.0;
			const double kSootEffectiveAbsorption=0.26, kSootDensityKGPerM3=1800.0;

			double SootLtbOxidationRatePerS(const FireSimulationMethaneRecord& fuel,
				const FireStateV2& state,const double temperatureK,const double diameterNM)
			{
				const double oxygen=state[Comp(FireSpeciesV2O2)];
				if(!(oxygen>0.0)||!(temperatureK>0.0)||!(diameterNM>0.0)||!std::isfinite(diameterNM))
					return 0.0;
				const double weight=MolecularWeight(fuel,FireSpeciesV2O2);
				const double pO2Atm=(oxygen*kR*temperatureK)/((weight>0.0?weight:31.9988)*101325.0);
				if(!(pO2Atm>0.0))return 0.0;
				const double flux=kSootLtbPreExponential*(pO2Atm/std::sqrt(temperatureK))*
					std::exp(-kSootLtbActivationK/temperatureK);
				const double rate=6.0/(kSootDensityKGPerM3*(diameterNM*1.0e-9))*flux;
				return std::isfinite(rate)&&rate>0.0?rate:0.0;
			}

			template<typename CellFunction>
			bool ParallelCells(const std::size_t cells,const unsigned int workerCount,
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
				for(std::size_t chunk=0u;chunk<chunks;++chunk)if(failureCell[chunk]!=noFailure){
					if(error)*error=failureMessage[chunk];return false;}
				return true;
			}

			bool FailNoThrow(std::string* error,const char* message) noexcept
			{
				if(error)try{*error=message;}catch(...){}
				return false;
			}
		}

		// ------------------------------------------------------------------
		// §4.1.1 accepted state and §2.1 inversion
		// ------------------------------------------------------------------

		bool ValidateAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,const FireManifoldDescriptor& manifold,
			const double* state,const std::size_t count,
			const FireStateProducerPrecision producerPrecision,std::string* error,
			std::size_t* violatedRow )
		{
			if(!manifold.Matches<FireManifoldV2>()||manifold.fuelRecordId!=fuel.RecordId()||
				manifold.nuH2OMass!=fuel.WaterProductMassPerFuelMass()){
				if(violatedRow)*violatedRow=kFireV2InputViolation;
				return Fail(error,"V2 accepted-state manifold does not describe this V2 fuel record");
			}
			return ValidateCore(fuel,state,count,producerPrecision,error,violatedRow);
		}

		bool InvertAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,const double* state,const std::size_t count,
			const double lowerTemperatureK,const double upperTemperatureK,
			const FireStateProducerPrecision producerPrecision,
			double& temperatureK,double& pressureRatio,std::string* error )
		{
			temperatureK=0.0;pressureRatio=0.0;
			if(!IsV2Record(fuel)||!state||count!=kD||!std::isfinite(lowerTemperatureK)||
				!std::isfinite(upperTemperatureK)||lowerTemperatureK<fuel.TemperatureMinK()||
				upperTemperatureK>fuel.TemperatureMaxK()||lowerTemperatureK>=upperTemperatureK)
				return Fail(error,"V2 accepted inversion input is invalid");
			double candidate=0.0,ratio=0.0;
			RecordCache cache;
			FireStateV2 tuple;
			std::copy(state,state+kD,tuple.begin());
			if(!InvertTemperature(fuel,state,lowerTemperatureK,upperTemperatureK,producerPrecision,
				candidate,error)||!cache.Load(fuel,error)||
				!VolumeRatio(cache,tuple,candidate,ratio,error))return false;
			temperatureK=candidate;pressureRatio=ratio;return true;
		}

		bool SignedSensibleEnergyV2(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
			const double temperatureK,double& result,std::string* error)
		{
			if(!IsV2Record(fuel))return Fail(error,"V2 signed energy needs a V2 record");
			return SignedEnergy(fuel,state.data(),temperatureK,result,error);
		}

		bool VolumeRatioV2(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
			const double temperatureK,double& result,std::string* error)
		{
			result=0.0;
			RecordCache cache;
			if(!std::isfinite(temperatureK)||temperatureK<=0.0)
				return Fail(error,"V2 volume ratio input is invalid");
			return cache.Load(fuel,error)&&VolumeRatio(cache,state,temperatureK,result,error);
		}

		// ------------------------------------------------------------------
		// §2.1 liquid-water saturation curve
		// ------------------------------------------------------------------

		bool LiquidWaterSaturationPressurePaV2(const FireSimulationMethaneRecord& fuel,
			const double temperatureK,double& result,std::string* error)
		{
			result=0.0;
			RecordCache cache;
			if(!cache.Load(fuel,error))return false;
			if(!std::isfinite(temperatureK)||temperatureK<fuel.TemperatureMinK()||
				temperatureK>fuel.TemperatureMaxK())
				return Fail(error,"V2 saturation pressure input is invalid");
			return SaturationPressure(cache,temperatureK,result,error);
		}

		// ------------------------------------------------------------------
		// §4.1.1 witness and soot, §4.1.2 CFT flash and trial adiabatic
		// ------------------------------------------------------------------

		bool ProductWitnessPassesV2(const FireStateV2& state,const double witnessFraction)
		{
			double gas=0.0;
			for(std::size_t species=0u;species<kGasSpecies;++species)gas+=state[Comp(species)];
			if(!(gas>0.0))return false;
			return (state[Comp(FireSpeciesV2CO2)]+CombustionWaterDensityV2(state))/gas>=witnessFraction;
		}

		double SootLspFormationRateV2(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
			const double temperatureK,const double prefactor)
		{
			if(!IsV2Record(fuel)||!(prefactor>0.0)||!std::isfinite(prefactor)||
				!(temperatureK>kSootLspMinimumK)||!(state[Comp(FireSpeciesV2Fuel)]>0.0)||
				!(state[Comp(FireSpeciesV2CO2)]>0.0))return 0.0;
			const double yO2=fuel.AmbientMassFractions()[FireSpeciesV2O2];
			const double zStoich=yO2/(yO2+fuel.StoichiometricOxygenKGPerKGFuel());
			const double zLower=kSootLspZLowerRatio*zStoich,zUpper=kSootLspZUpperRatio*zStoich;
			// §4.1.1: the water-diluted fuel-to-(fuel + dry air) mixture fraction.
			const double mixtureFraction=WaterDilutedFuelMixtureFractionV2(state);
			if(!(mixtureFraction>zLower)||!(mixtureFraction<zUpper))return 0.0;
			const double u=(mixtureFraction-zLower)/(zUpper-zLower);
			const double fZ=4.0*u*(1.0-u);
			const double tNorm=std::min(1.0,(temperatureK-kSootLspMinimumK)/(kSootLspRampTopK-kSootLspMinimumK));
			const double tRamp=tNorm*tNorm*(3.0-2.0*tNorm);
			double gas=0.0;
			for(std::size_t species=0u;species<kGasSpecies;++species)gas+=state[Comp(species)];
			const double rate=prefactor*gas*gas*fZ*tRamp*std::pow(temperatureK/kSootLspReferenceK,2.25)*
				std::exp(-kSootLspActivationK/temperatureK);
			return std::isfinite(rate)&&rate>0.0?rate:0.0;
		}

		bool StoichiometricParcelPassesCFTV2(const FireSimulationMethaneRecord& fuel,
			const FireStateV2& state,const double temperatureK,const double criticalTemperatureK,
			bool& passes,std::string* error)
		{
			passes=false;
			if(!IsV2Record(fuel)||!std::isfinite(temperatureK)||temperatureK<fuel.TemperatureMinK()||
				temperatureK>fuel.TemperatureMaxK()||!std::isfinite(criticalTemperatureK)||
				criticalTemperatureK<fuel.TemperatureMinK()||criticalTemperatureK>fuel.TemperatureMaxK())
				return Fail(error,"V2 parcel CFT input is invalid");
			return ParcelReaches(fuel,state,temperatureK,criticalTemperatureK,1.0,0.0,passes,error);
		}

		bool SootSheetReachesOxidationTemperatureV2(const FireSimulationMethaneRecord& fuel,
			const FireStateV2& state,const double temperatureK,const double radiativeLossFraction,
			const double sootYield,bool& reaches,std::string* error)
		{
			reaches=false;
			if(!IsV2Record(fuel)||!std::isfinite(radiativeLossFraction)||radiativeLossFraction<0.0||
				radiativeLossFraction>1.0||!std::isfinite(sootYield)||sootYield<0.0||
				!std::isfinite(temperatureK)||temperatureK<fuel.TemperatureMinK()||
				temperatureK>fuel.TemperatureMaxK())
				return Fail(error,"V2 soot sheet input is invalid");
			return ParcelReaches(fuel,state,temperatureK,fuel.SootOxidationTemperatureK(),
				1.0-radiativeLossFraction,sootYield,reaches,error);
		}

		bool TrialAdiabaticTemperatureKV2(const FireSimulationMethaneRecord& fuel,
			const FireStateV2& state,const double lowerTemperatureK,const double upperTemperatureK,
			double& result,int* regime,std::string* error)
		{
			result=0.0;if(regime)*regime=0;
			const double saturation=kFireV2SaturationTemperatureK;
			if(!IsV2Record(fuel)||!(lowerTemperatureK<saturation)||!(upperTemperatureK>saturation)||
				lowerTemperatureK<fuel.TemperatureMinK()||upperTemperatureK>fuel.TemperatureMaxK())
				return Fail(error,"V2 trial adiabatic input is invalid");
			const double extent=std::min(std::max(0.0,state[Comp(FireSpeciesV2Fuel)]),
				std::max(0.0,state[Comp(FireSpeciesV2O2)])/fuel.StoichiometricOxygenKGPerKGFuel());
			FireStateV2 trial=state;
			const std::vector<double>& primary=fuel.PrimaryReactionDelta();
			for(std::size_t species=0u;species<kS;++species)trial[Comp(species)]+=extent*primary[species];
			trial[kH]+=extent*fuel.LowerHeatingValueJPerKG();
			double tolerance=0.0;
			if(!(CertifiedHeatCapacityLower(fuel,trial.data(),lowerTemperatureK,upperTemperatureK)>0.0))
				return Fail(error,"V2 trial adiabatic state lacks a positive certified heat capacity");
			if(!InversionTolerance(fuel,trial.data(),lowerTemperatureK,upperTemperatureK,
				FireStateProducerPrecision::Binary64,tolerance,error))return false;
			const double liquid=std::max(0.0,trial[Comp(FireSpeciesV2Liquid)]);
			if(liquid==0.0)
				return InvertEnergy(fuel,trial.data(),lowerTemperatureK,upperTemperatureK,tolerance,result,error);
			// Regime 1: the liquid stays liquid while the wet energy at T_sat is not reached.
			double wetSaturation=0.0;
			if(!SignedEnergy(fuel,trial.data(),saturation,wetSaturation,error))return false;
			if(trial[kH]<=wetSaturation){
				if(regime)*regime=1;
				return InvertEnergy(fuel,trial.data(),lowerTemperatureK,saturation,tolerance,result,error);
			}
			// Flash all of rho_l+: the vapour leaves the liquid's L_v(T_ref) in H_s.
			FireStateV2 dry=trial;
			dry[Comp(FireSpeciesV2Liquid)]-=liquid;
			dry[Comp(FireSpeciesV2H2O)]+=liquid;
			dry[kH]-=liquid*fuel.LiquidWaterLatentHeatReferenceJPerKG();
			double drySaturation=0.0;
			if(!SignedEnergy(fuel,dry.data(),saturation,drySaturation,error))return false;
			if(dry[kH]>=drySaturation){
				if(regime)*regime=3;
				return InvertEnergy(fuel,dry.data(),saturation,upperTemperatureK,tolerance,result,error);
			}
			// Regime 2: the boiling plateau, width rho_l+ L_v(T_sat).
			if(regime)*regime=2;
			result=saturation;return true;
		}

		bool EulerianAbsorptionPerMV2(const FireSimulationMethaneRecord& fuel,
			const FireSimulationGasOpacityRecord& opacity,const FireStateV2& state,
			const double temperatureK,double& result,std::string* error)
		{
			result=0.0;
			if(!IsV2Record(fuel)||!opacity.IsValid()||!std::isfinite(temperatureK)||temperatureK<=0.0)
				return Fail(error,"V2 absorption input is invalid");
			// §4.2.1: the V2 lookup temperature is clamped to the HITEMP table [300, 2500] K.
			const double lookup=std::clamp(temperatureK,kFireV2OpacityLookupMinK,kFireV2OpacityLookupMaxK);
			const double avogadro=6.02214076e23;
			const char* ids[2]={"CO2","H2O"};
			const std::size_t species[2]={FireSpeciesV2CO2,FireSpeciesV2H2O};
			for(std::size_t index=0u;index<2u;++index){
				const double density=std::max(0.0,state[Comp(species[index])]);
				if(density==0.0)continue;
				double sigma=0.0,dGas=0.0,dRad=0.0;
				if(!opacity.PlanckMeanCrossSectionM2PerMolecule(ids[index],lookup,lookup,sigma,dGas,dRad,error))
					return false;
				result+=density/MolecularWeight(fuel,species[index])*1000.0*avogadro*sigma;
			}
			const double volumeFraction=std::max(0.0,state[Comp(FireSpeciesV2Carbon)])/kSootDensityKGPerM3;
			result+=3.83*6.0*std::acos(-1.0)*kSootEffectiveAbsorption/0.014387768775039337*
				volumeFraction*temperatureK;
			return (std::isfinite(result)&&result>=0.0)||Fail(error,"V2 absorption is non-finite");
		}

		// ------------------------------------------------------------------
		// Pilot and reaction packet
		// ------------------------------------------------------------------

		bool ComputePilotMapV2(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
			const double temperatureK,const double setpointTemperatureK,const double cap,
			FirePilotMapV2& result,std::string* error)
		{
			result=FirePilotMapV2();
			result.targetTemperatureK=temperatureK;
			if(!IsV2Record(fuel)||!std::isfinite(setpointTemperatureK)||setpointTemperatureK<0.0||
				!std::isfinite(cap)||cap<0.0||!std::isfinite(temperatureK)||temperatureK<=0.0)
				return Fail(error,"V2 pilot setpoint is invalid");
			if(setpointTemperatureK==0.0||temperatureK>=setpointTemperatureK)return true;
			if(cap!=17.0/16.0)return Fail(error,"V2 pilot expansion cap is not canonical");
			if(setpointTemperatureK<fuel.TemperatureMinK()||setpointTemperatureK>fuel.TemperatureMaxK())
				return Fail(error,"V2 pilot setpoint is outside thermochemistry");
			double capped=std::min(setpointTemperatureK,temperatureK*cap);
			while(capped/temperatureK>cap)capped=std::nextafter(capped,temperatureK);
			double beginningEnergy=0.0,setpointEnergy=0.0;
			if(!SignedEnergy(fuel,state.data(),temperatureK,beginningEnergy,error)||
				!SignedEnergy(fuel,state.data(),capped,setpointEnergy,error))return false;
			result.targetTemperatureK=capped;
			result.volumeRatio=capped/temperatureK;
			result.sensibleEnergyDeltaJPerM3=(setpointEnergy-beginningEnergy)/result.volumeRatio;
			result.expansionIntegral=1.0-1.0/result.volumeRatio;
			return (std::isfinite(result.sensibleEnergyDeltaJPerM3)&&result.sensibleEnergyDeltaJPerM3>=0.0&&
				std::isfinite(result.expansionIntegral)&&result.expansionIntegral>=0.0&&
				result.expansionIntegral<=0.5)||Fail(error,"V2 pilot energy increment is invalid");
		}

		bool BuildReactionPacketV2(const FireSimulationMethaneRecord& fuel,const FireStateV2& state,
			const double temperatureK,const FireReactionStepV2& step,const FireSootClosureV2& closure,
			MethaneSourcePacketV2& packet,double* endpointTemperatureK,std::string* error)
		{
			packet=MethaneSourcePacketV2();
			if(!IsV2Record(fuel)||!std::isfinite(step.deltaTimeS)||step.deltaTimeS<=0.0||
				!std::isfinite(step.mixingTimeS)||step.mixingTimeS<=0.0||
				!(step.acceptedTemperatureMinK>=fuel.TemperatureMinK())||
				!(step.acceptedTemperatureMaxK<=fuel.TemperatureMaxK())||
				!(step.acceptedTemperatureMinK<step.acceptedTemperatureMaxK)||
				!std::isfinite(step.maximumAcceptedTemperatureK)||step.maximumAcceptedTemperatureK<0.0||
				!std::isfinite(temperatureK)||temperatureK<step.acceptedTemperatureMinK||
				temperatureK>step.acceptedTemperatureMaxK)
				return Fail(error,"V2 reaction step is outside its physical domain");
			const bool useLsp=closure.lspPrefactorM3PerKGS>0.0;
			if(std::isnan(closure.lspPrefactorM3PerKGS)||(useLsp&&closure.lspPrefactorM3PerKGS>1000.0)||
				(useLsp&&closure.sheetRadiativeLossFraction>=0.0)||
				(useLsp&&closure.ltbMixingCap!=0&&closure.ltbMixingCap!=1)||
				(useLsp&&(!std::isfinite(closure.ltbDiameterNM)||closure.ltbDiameterNM<5.0||
					closure.ltbDiameterNM>100.0))||!std::isfinite(closure.yieldOverrideKGPerKGFuel)||
				(useLsp&&closure.yieldOverrideKGPerKGFuel>0.0))
				return Fail(error,"V2 soot closure settings are invalid");
			const double ceiling=step.maximumAcceptedTemperatureK>0.0?
				step.maximumAcceptedTemperatureK:step.acceptedTemperatureMaxK;
			if(ceiling<step.acceptedTemperatureMinK||ceiling>step.acceptedTemperatureMaxK)
				return Fail(error,"V2 reaction ceiling is outside the accepted bracket");
			if(!ValidateCore(fuel,state.data(),kD,step.producerPrecision,error,0))return false;
			const std::vector<double>& primary=fuel.PrimaryReactionDelta();
			const double relaxation=-std::expm1(-step.deltaTimeS/step.mixingTimeS);
			const double fuelDensity=std::max(0.0,state[Comp(FireSpeciesV2Fuel)]);
			const double oxygen=std::max(0.0,state[Comp(FireSpeciesV2O2)]);
			const double primaryCandidate=step.primaryEligible?relaxation*std::min(fuelDensity,
				oxygen/fuel.StoichiometricOxygenKGPerKGFuel()):0.0;
			const double sootYield=useLsp?0.0:(closure.yieldOverrideKGPerKGFuel<0.0?
				(fuel.FuelId()=="methane"?fuel.SootYieldKGPerKGFuel():0.0):closure.yieldOverrideKGPerKGFuel);
			double fullReacted=0.0,fullPrimary=0.0,fullFormed=0.0,fullOxidized=0.0,formCO2=0.0;
			if(!useLsp){
				bool oxidizes=step.sootOxidationEnabled&&temperatureK>fuel.SootOxidationTemperatureK();
				if(!oxidizes&&step.sootOxidationEnabled&&closure.sheetRadiativeLossFraction>=0.0&&
					primaryCandidate>0.0&&!SootSheetReachesOxidationTemperatureV2(fuel,state,temperatureK,
						closure.sheetRadiativeLossFraction,sootYield,oxidizes,error))return false;
				const double sootCandidate=oxidizes?relaxation*std::min(
					std::max(0.0,state[Comp(FireSpeciesV2Carbon)]),oxygen/fuel.SootOxygenKGPerKGCarbon()):0.0;
				const double demand=fuel.StoichiometricOxygenKGPerKGFuel()*primaryCandidate+
					fuel.SootOxygenKGPerKGCarbon()*sootCandidate;
				const double theta=demand>0.0?std::min(1.0,oxygen/demand):1.0;
				fullReacted=theta*primaryCandidate;fullOxidized=theta*sootCandidate;
			} else {
				const double formFuel=fuel.SootOxygenKGPerKGCarbon()/fuel.StoichiometricOxygenKGPerKGFuel();
				formCO2=fuel.SootCO2KGPerKGCarbon()-formFuel*primary[FireSpeciesV2CO2];
				const double formHeat=formFuel*fuel.LowerHeatingValueJPerKG()-fuel.SootHeatReleaseJPerKGCarbon();
				if(!(formFuel>0.0)||!(formCO2>0.0)||!(formHeat>=0.0))
					return Fail(error,"V2 LSP O2-free soot stoichiometry is invalid");
				const double co2=std::max(0.0,state[Comp(FireSpeciesV2CO2)]);
				double formCandidate=0.0;
				if(step.primaryEligible){
					const double rate=SootLspFormationRateV2(fuel,state,temperatureK,closure.lspPrefactorM3PerKGS);
					if(rate>0.0)formCandidate=std::min(rate*step.deltaTimeS,
						std::min(fuelDensity/formFuel,co2/formCO2));
				}
				double sootCandidate=0.0;
				if(step.sootOxidationEnabled&&state[Comp(FireSpeciesV2Carbon)]>0.0&&oxygen>0.0){
					double ltb=SootLtbOxidationRatePerS(fuel,state,temperatureK,closure.ltbDiameterNM);
					if(closure.ltbMixingCap==1)ltb=std::min(ltb,1.0/step.mixingTimeS);
					if(ltb>0.0)sootCandidate=-std::expm1(-ltb*step.deltaTimeS)*std::min(
						std::max(0.0,state[Comp(FireSpeciesV2Carbon)]),oxygen/fuel.SootOxygenKGPerKGCarbon());
				}
				const double fuelDemand=primaryCandidate+formFuel*formCandidate;
				const double thetaFuel=fuelDemand>0.0?std::min(1.0,fuelDensity/fuelDemand):1.0;
				const double scaledPrimary=thetaFuel*primaryCandidate;
				const double oxygenDemand=fuel.StoichiometricOxygenKGPerKGFuel()*scaledPrimary+
					fuel.SootOxygenKGPerKGCarbon()*sootCandidate;
				const double thetaO2=oxygenDemand>0.0?std::min(1.0,oxygen/oxygenDemand):1.0;
				fullPrimary=thetaO2*scaledPrimary;fullFormed=thetaFuel*formCandidate;
				fullOxidized=thetaO2*sootCandidate;fullReacted=fullPrimary+formFuel*fullFormed;
			}
			FirePilotMapV2 pilot;
			if(!ComputePilotMapV2(fuel,state,temperatureK,step.pilotSetpointTemperatureK,
				step.pilotExpansionVolumeRatioCap,pilot,error))return false;
			auto packetAt=[&](const double extent,MethaneSourcePacketV2& candidate){
				candidate=MethaneSourcePacketV2();
				const double reacted=extent==1.0?fullReacted:extent*fullReacted;
				const double oxidized=extent==1.0?fullOxidized:extent*fullOxidized;
				candidate.reactedFuelKGPerM3=reacted;
				candidate.oxidizedCarbonKGPerM3=oxidized;
				candidate.grossCarbonFormedKGPerM3=useLsp?(extent==1.0?fullFormed:extent*fullFormed):
					reacted*sootYield;
				const double netOxidized=oxidized-candidate.grossCarbonFormedKGPerM3;
				for(std::size_t species=0u;species<kS;++species)
					candidate.constituentDelta[species]=reacted*primary[species];
				candidate.constituentDelta[FireSpeciesV2Carbon]-=netOxidized;
				if(useLsp){
					const double prim=extent==1.0?fullPrimary:extent*fullPrimary;
					const double consumed=prim*fuel.StoichiometricOxygenKGPerKGFuel()+
						oxidized*fuel.SootOxygenKGPerKGCarbon();
					candidate.constituentDelta[FireSpeciesV2O2]=consumed>0.0?-consumed:0.0;
					candidate.constituentDelta[FireSpeciesV2CO2]=prim*primary[FireSpeciesV2CO2]+
						oxidized*fuel.SootCO2KGPerKGCarbon()-candidate.grossCarbonFormedKGPerM3*formCO2;
				} else {
					candidate.constituentDelta[FireSpeciesV2O2]-=fuel.SootOxygenKGPerKGCarbon()*netOxidized;
					candidate.constituentDelta[FireSpeciesV2CO2]+=fuel.SootCO2KGPerKGCarbon()*netOxidized;
				}
				candidate.sensibleEnergyDeltaJPerM3=reacted*fuel.LowerHeatingValueJPerKG()+
					netOxidized*fuel.SootHeatReleaseJPerKGCarbon()+pilot.sensibleEnergyDeltaJPerM3;
				candidate.gasHeatReleaseWPerM3=(reacted*fuel.LowerHeatingValueJPerKG()-
					candidate.grossCarbonFormedKGPerM3*fuel.SootHeatReleaseJPerKGCarbon())/step.deltaTimeS;
				candidate.sootHeatReleaseWPerM3=oxidized*fuel.SootHeatReleaseJPerKGCarbon()/step.deltaTimeS;
				candidate.pilotEnergyDeltaJPerM3=pilot.sensibleEnergyDeltaJPerM3;
				candidate.pilotExpansionIntegral=pilot.expansionIntegral;
			};
			std::string candidateError;
			auto strict=[&](const MethaneSourcePacketV2& candidate,double& endpoint){
				FireStateV2 next=state;
				for(std::size_t species=0u;species<kS;++species)
					next[Comp(species)]+=candidate.constituentDelta[species];
				next[kH]+=candidate.sensibleEnergyDeltaJPerM3;
				candidateError.clear();
				return InvertState(fuel,next,step.acceptedTemperatureMinK,step.acceptedTemperatureMaxK,
					step.producerPrecision,endpoint,&candidateError)&&endpoint<ceiling;
			};
			double endpoint=0.0;
			packetAt(1.0,packet);
			if(!strict(packet,endpoint)){
				MethaneSourcePacketV2 lowerPacket;double lowerEndpoint=0.0;
				packetAt(0.0,lowerPacket);
				if(!strict(lowerPacket,lowerEndpoint))
					return Fail(error,"V2 pilot packet has no strict source headroom: "+candidateError);
				auto bits=[](const double value){std::uint64_t b=0;std::memcpy(&b,&value,sizeof(b));return b;};
				auto value=[](const std::uint64_t b){double v=0.0;std::memcpy(&v,&b,sizeof(v));return v;};
				std::uint64_t lowerBits=bits(0.0),upperBits=bits(1.0);
				while(upperBits-lowerBits>1u){
					const std::uint64_t middle=lowerBits+(upperBits-lowerBits)/2u;
					MethaneSourcePacketV2 candidate;double candidateEndpoint=0.0;
					packetAt(value(middle),candidate);
					if(strict(candidate,candidateEndpoint)){
						lowerBits=middle;lowerPacket=candidate;lowerEndpoint=candidateEndpoint;
					} else upperBits=middle;
				}
				packet=lowerPacket;endpoint=lowerEndpoint;
			}
			for(const double delta:packet.constituentDelta)
				if(!std::isfinite(delta))return Fail(error,"V2 reaction packet is non-finite");
			if(!std::isfinite(packet.sensibleEnergyDeltaJPerM3)||!std::isfinite(packet.gasHeatReleaseWPerM3)||
				!std::isfinite(packet.sootHeatReleaseWPerM3))return Fail(error,"V2 reaction packet overflowed");
			if(endpointTemperatureK)*endpointTemperatureK=endpoint;
			return true;
		}

		// ------------------------------------------------------------------
		// §4.1.3 saturation adjustment
		// ------------------------------------------------------------------

		bool SaturationAdjustmentV2(const FireSimulationMethaneRecord& fuel,
			const FireSaturationAdjustmentInputV2& input,FireSaturationAdjustmentResultV2& result,
			std::string* error)
		{
			result=FireSaturationAdjustmentResultV2();
			result.temperatureK=input.temperatureK;
			const double tMin=input.acceptedTemperatureMinK,tMax=input.acceptedTemperatureMaxK;
			const FireStateProducerPrecision precision=input.producerPrecision;
			RecordCache cache;
			if(!cache.Load(fuel,error))return false;
			if(!(tMin>=fuel.TemperatureMinK())||!(tMax<=fuel.TemperatureMaxK())||
				!(tMin<tMax)||!std::isfinite(input.temperatureK)||input.temperatureK<tMin||
				input.temperatureK>tMax||!(input.timeStepS>0.0)||!std::isfinite(input.timeStepS)||
				!(input.saturationTimeScaleS>0.0)||!std::isfinite(input.saturationTimeScaleS)||
				!(input.beginningGasDensityKGPerM3>0.0)||!std::isfinite(input.beginningGasDensityKGPerM3)||
				!(RoundoffFactor(precision)>0.0))
				return Fail(error,"V2 saturation adjustment input is invalid");
			for(std::size_t component=0u;component<kD;++component)
				if(!std::isfinite(input.state[component])||!std::isfinite(input.coneState[component]))
					return Fail(error,"V2 saturation adjustment state is non-finite");
			const double latentReference=cache.latentReference;
			const double waterWeight=cache.weight[FireSpeciesV2H2O];
			const std::size_t vapourComponent=Comp(FireSpeciesV2H2O),liquidComponent=Comp(FireSpeciesV2Liquid);
			double carrierMoles=0.0;   // n_non-H2O
			for(std::size_t species=0u;species<kGasSpecies;++species)if(species!=FireSpeciesV2H2O)
				carrierMoles+=std::max(0.0,input.state[Comp(species)])/cache.weight[species];
			const double vapour=input.state[vapourComponent];
			auto shifted=[&](const double delta){
				FireStateV2 next=input.state;
				next[vapourComponent]-=delta;next[liquidComponent]+=delta;
				next[kH]+=delta*latentReference;
				return next;
			};
			auto temperatureAt=[&](const double delta,double& temperature,std::string* e){
				if(delta==0.0){temperature=input.temperatureK;return true;}
				const FireStateV2 next=shifted(delta);
				double tolerance=0.0;
				return InversionTolerance(fuel,next.data(),tMin,tMax,precision,tolerance,e)&&
					InvertEnergy(fuel,next.data(),tMin,tMax,tolerance,temperature,e);
			};
			// f~(d) = (rho_v - d)/W (1 - chi) - n_non chi, chi = min(2, p_sat(T(d))/p0).
			auto residual=[&](const double delta,double& value,std::string* e){
				double temperature=0.0,saturation=0.0;
				if(!temperatureAt(delta,temperature,e)||!SaturationPressure(cache,temperature,saturation,e))
					return false;
				const double chi=std::min(2.0,saturation/cache.pressure);
				value=(vapour-delta)/waterWeight*(1.0-chi)-carrierMoles*chi;
				return std::isfinite(value)||Fail(e,"V2 saturation residual is non-finite");
			};
			double f0=0.0;
			if(!residual(0.0,f0,error))return false;
			const double liquidPlus=std::max(0.0,input.state[liquidComponent]);
			// Undersaturated (every T0 >= 373.15 K) with no liquid: O(1), no inversion.
			if(f0<=0.0&&liquidPlus==0.0){result.fastExit=true;return true;}
			// The bracket is the REMAINING headroom of the cone state
			// C = alpha_sub Q^m + dQ_chem + dQ_interphase^eff along this direction (§2.2.3
			// step 2 and the §4.1.3 parenthesis).  alpha_sub is already inside C: applying it
			// again (the §4.1.3 formula's alpha rho^+) would scale Q^m by alpha^2, and on
			// Q^+ it is not cone-safe when the earlier sources are negative.
			const FireStateV2& cone=input.coneState;
			double coneLowerEnergy=0.0,coneUpperEnergy=0.0,latentMin=0.0,latentMax=0.0;
			if(!SignedEnergy(fuel,cone.data(),tMin,coneLowerEnergy,error)||
				!SignedEnergy(fuel,cone.data(),tMax,coneUpperEnergy,error)||
				!fuel.LatentHeatOfVaporizationJPerKG(tMin,latentMin,error)||
				!fuel.LatentHeatOfVaporizationJPerKG(tMax,latentMax,error))return false;
			double lower=0.0,upper=0.0;
			if(f0<=0.0){
				lower=-std::min(std::max(0.0,cone[liquidComponent]),
					std::max(0.0,cone[kH]-coneLowerEnergy)/latentMin);
			} else {
				double gas=0.0;
				for(std::size_t species=0u;species<kGasSpecies;++species)gas+=input.state[Comp(species)];
				upper=std::max(0.0,std::min(std::min(std::max(0.0,cone[vapourComponent]),
					gas-std::max(0.5*input.beginningGasDensityKGPerM3,1.0e-6)),
					std::max(0.0,coneUpperEnergy-cone[kH])/latentMax));
			}
			double equilibrium=0.0;
			const double end=f0<=0.0?lower:upper;
			if(end!=0.0){
				double fEnd=0.0;
				if(!residual(end,fEnd,error))return false;
				// f~ decreases along +d (condensation warms and removes vapour).
				const bool sameSign=f0<=0.0?fEnd<=0.0:fEnd>=0.0;
				if(sameSign){equilibrium=end;result.bracketClamped=true;}
				else {
					double a=f0<=0.0?lower:0.0,b=f0<=0.0?0.0:upper;   // f(a) > 0 >= f(b)
					for(unsigned int iteration=0u;iteration<200u;++iteration){
						const double middle=0.5*(a+b);
						if(middle==a||middle==b)break;
						double fMiddle=0.0;
						if(!residual(middle,fMiddle,error))return false;
						if(fMiddle>0.0)a=middle;else b=middle;
					}
					equilibrium=0.5*(a+b);
				}
			} else result.bracketClamped=true;
			result.equilibriumDeltaKGPerM3=CanonicalDouble(equilibrium);
			// O(dt) relaxation over tau_sat.
			const double relaxed=-std::expm1(-input.timeStepS/input.saturationTimeScaleS)*equilibrium;
			double volume0=0.0;
			if(!VolumeRatio(cache,input.state,input.temperatureK,volume0,error))return false;
			auto volumeDelta=[&](const double delta,double& value,double& temperature,std::string* e){
				double volume=0.0;
				if(!temperatureAt(delta,temperature,e)||!VolumeRatio(cache,shifted(delta),temperature,volume,e))
					return false;
				value=volume-volume0;return true;
			};
			double condensed=relaxed,divergence=0.0,temperature=input.temperatureK;
			if(condensed!=0.0&&!volumeDelta(condensed,divergence,temperature,error))return false;
			if(std::fabs(divergence)>kFireV2SaturationScaledDivergenceCap){
				// Cap |Delta(dt S_div)_sat| <= 0.25 by shrinking along the same direction.
				double a=0.0,b=1.0;
				for(unsigned int iteration=0u;iteration<200u;++iteration){
					const double middle=0.5*(a+b);
					if(middle==a||middle==b)break;
					double value=0.0,ignored=0.0;
					if(!volumeDelta(middle*relaxed,value,ignored,error))return false;
					if(std::fabs(value)<=kFireV2SaturationScaledDivergenceCap)a=middle;else b=middle;
				}
				condensed=a*relaxed;
				divergence=0.0;temperature=input.temperatureK;
				if(condensed!=0.0&&!volumeDelta(condensed,divergence,temperature,error))return false;
				if(std::fabs(divergence)>kFireV2SaturationScaledDivergenceCap)
					return Fail(error,"V2 saturation adjustment cannot meet the 0.25 divergence cap");
			}
			result.condensedWaterPhaseDeltaKGPerM3=CanonicalDouble(condensed);
			result.scaledDivergenceDelta=CanonicalDouble(divergence);
			result.temperatureK=temperature;
			return true;
		}

		// ------------------------------------------------------------------
		// §4.1.3 ledger
		// ------------------------------------------------------------------

		bool ValidateFrozenMethaneSourcePacketLedgerV2(const FireSimulationMethaneRecord& fuel,
			const double* beginningState,const std::size_t count,const double beginningTemperatureK,
			const FireReactionStepV2& step,const MethaneSourcePacketV2& packet,
			const FireStateProducerPrecision producerPrecision,std::string* error)
		{
			if(!IsV2Record(fuel)||!beginningState||count!=kD||!(step.deltaTimeS>0.0)||
				(producerPrecision!=FireStateProducerPrecision::Binary32&&
				 producerPrecision!=FireStateProducerPrecision::Binary64))
				return Fail(error,"V2 ledger input is invalid");
			if(!ValidateCore(fuel,beginningState,count,producerPrecision,error,0))return false;
			FireStateV2 beginning;
			std::copy(beginningState,beginningState+kD,beginning.begin());
			const double factor=SourcePacketFactor(producerPrecision);
			double massResidual=0.0,massScale=0.0;
			for(std::size_t species=0u;species<kS;++species){
				const double delta=packet.constituentDelta[species];
				if(!std::isfinite(delta))return Fail(error,"V2 ledger packet is non-finite");
				massResidual+=delta;
				massScale+=std::fabs(beginning[Comp(species)])+std::fabs(beginning[Comp(species)]+delta);
			}
			const double massRatio=std::fabs(massResidual)/std::max(1.0,massScale);
			double elementRatio=0.0;
			const std::vector<double>& element=fuel.ElementMassFractionMatrix();
			if(element.size()!=fuel.ElementOrder().size()*kS)return Fail(error,"V2 ledger element matrix is invalid");
			for(std::size_t row=0u;row<fuel.ElementOrder().size();++row){
				double residual=0.0,scale=0.0;
				for(std::size_t species=0u;species<kS;++species){
					const double coefficient=element[row*kS+species];
					residual+=coefficient*packet.constituentDelta[species];
					scale+=std::fabs(coefficient*beginning[Comp(species)])+
						std::fabs(coefficient*(beginning[Comp(species)]+packet.constituentDelta[species]));
				}
				elementRatio=std::max(elementRatio,std::fabs(residual)/std::max(1.0,scale));
			}
			FirePilotMapV2 pilot;
			if(!ComputePilotMapV2(fuel,beginning,beginningTemperatureK,step.pilotSetpointTemperatureK,
				step.pilotExpansionVolumeRatioCap,pilot,error))return false;
			const double latent=fuel.LiquidWaterLatentHeatReferenceJPerKG();
			const double condensed=packet.condensedWaterPhaseDeltaKGPerM3;
			const double nu=fuel.WaterProductMassPerFuelMass();
			const double netOxidized=packet.oxidizedCarbonKGPerM3-packet.grossCarbonFormedKGPerM3;
			const double expectedEnergy=packet.reactedFuelKGPerM3*fuel.LowerHeatingValueJPerKG()+
				netOxidized*fuel.SootHeatReleaseJPerKGCarbon()+pilot.sensibleEnergyDeltaJPerM3-
				step.deltaTimeS*packet.radiativeCoolingWPerM3+condensed*latent;
			const double energyScale=std::max(1.0,std::fabs(beginning[kH])+
				std::fabs(beginning[kH]+packet.sensibleEnergyDeltaJPerM3)+
				std::fabs(packet.reactedFuelKGPerM3*fuel.LowerHeatingValueJPerKG())+
				std::fabs(packet.oxidizedCarbonKGPerM3*fuel.SootHeatReleaseJPerKGCarbon())+
				std::fabs(pilot.sensibleEnergyDeltaJPerM3)+
				std::fabs(step.deltaTimeS*packet.radiativeCoolingWPerM3)+
				std::fabs(condensed*latent));
			const double energyRatio=std::fabs(packet.sensibleEnergyDeltaJPerM3-expectedEnergy)/energyScale;
			const double oxygenExpected=fuel.StoichiometricOxygenKGPerKGFuel()*packet.reactedFuelKGPerM3+
				fuel.SootOxygenKGPerKGCarbon()*netOxidized;
			const double oxygenRatio=std::fabs(-packet.constituentDelta[FireSpeciesV2O2]-oxygenExpected)/
				std::max(1.0,std::fabs(beginning[Comp(FireSpeciesV2O2)])+std::fabs(beginning[Comp(FireSpeciesV2O2)]+
					packet.constituentDelta[FireSpeciesV2O2])+std::fabs(oxygenExpected));
			// Hydrogen goes to H2O alone, so the vapour gains nu per kg of fuel reacted.
			const double waterExpected=nu*packet.reactedFuelKGPerM3-condensed;
			const double waterRatio=std::fabs(packet.constituentDelta[FireSpeciesV2H2O]-waterExpected)/
				std::max(1.0,std::fabs(beginning[Comp(FireSpeciesV2H2O)])+std::fabs(beginning[Comp(FireSpeciesV2H2O)]+
					packet.constituentDelta[FireSpeciesV2H2O])+std::fabs(nu*packet.reactedFuelKGPerM3)+
					std::fabs(condensed));
			const double liquidRatio=std::fabs(packet.constituentDelta[FireSpeciesV2Liquid]-condensed)/
				std::max(1.0,std::fabs(beginning[Comp(FireSpeciesV2Liquid)])+std::fabs(condensed));
			const double gasRate=(packet.reactedFuelKGPerM3*fuel.LowerHeatingValueJPerKG()-
				packet.grossCarbonFormedKGPerM3*fuel.SootHeatReleaseJPerKGCarbon())/step.deltaTimeS;
			const double sootRate=packet.oxidizedCarbonKGPerM3*fuel.SootHeatReleaseJPerKGCarbon()/step.deltaTimeS;
			const double gasRateRatio=std::fabs(packet.gasHeatReleaseWPerM3-gasRate)/
				std::max(1.0,std::fabs(packet.gasHeatReleaseWPerM3)+std::fabs(gasRate));
			const double sootRateRatio=std::fabs(packet.sootHeatReleaseWPerM3-sootRate)/
				std::max(1.0,std::fabs(packet.sootHeatReleaseWPerM3)+std::fabs(sootRate));
			const bool mixtureFractionsUntouched=packet.fuelMixtureFractionDeltaKGPerM3==0.0&&
				packet.waterMixtureFractionDeltaKGPerM3==0.0;
			const bool closes=mixtureFractionsUntouched&&massRatio<=factor&&elementRatio<=factor&&
				energyRatio<=factor&&oxygenRatio<=factor&&waterRatio<=factor&&liquidRatio<=factor&&
				gasRateRatio<=factor&&sootRateRatio<=factor&&std::isfinite(packet.radiativeCoolingWPerM3)&&
				packet.pilotEnergyDeltaJPerM3==pilot.sensibleEnergyDeltaJPerM3&&
				packet.pilotExpansionIntegral==pilot.expansionIntegral;
			if(closes)return true;
			std::ostringstream message;message.precision(17);
			message<<"V2 frozen source packet failed its ledger: mixture_fraction="<<
				(mixtureFractionsUntouched?0:1)<<" mass="<<massRatio<<" element="<<elementRatio<<
				" energy="<<energyRatio<<" oxygen="<<oxygenRatio<<" water="<<waterRatio<<
				" liquid="<<liquidRatio<<" gas_rate="<<gasRateRatio<<" soot_rate="<<sootRateRatio<<
				" pilot="<<(packet.pilotEnergyDeltaJPerM3-pilot.sensibleEnergyDeltaJPerM3)<<
				" factor="<<factor;
			return Fail(error,message.str());
		}

		// ------------------------------------------------------------------
		// §2.2.3 the V2 canonical source authority
		// ------------------------------------------------------------------

		bool BuildCanonicalSourceAuthorityV2(
			const FireProductionFrozenMethaneSourceRequest& request,
			const FireSourceAuthorityV2Inputs& inputs,
			FireSourceAuthorityV2Result& result,
			std::string* error )
		{
			result=FireSourceAuthorityV2Result();
			auto refuse=[&](const std::string& message){
				result=FireSourceAuthorityV2Result();
				result.outcome=FireSourceAuthorityV2Outcome::Refused;
				return Fail(error,message);
			};
			auto retry=[&](const std::string& message){
				result=FireSourceAuthorityV2Result();
				result.outcome=FireSourceAuthorityV2Outcome::RetryableSubstepRejection;
				return Fail(error,"retryable substep rejection: "+message);
			};
			try {
			const FireRunConfig& config=FireRunConfig::Or(request.runConfig);
			const std::size_t cells=request.shape.CellCount();
			const double dt=static_cast<double>(request.timeStepS);
			const bool hasInterphase=!inputs.interphaseDelta.empty();
			const FireStateProducerPrecision binary32=FireStateProducerPrecision::Binary32;
			if(request.shape.nx<4u||request.shape.nx>1024u||request.shape.ny<4u||request.shape.ny>1024u||
				request.shape.nz<4u||request.shape.nz>1024u||!(request.shape.cellWidthM>0.0f)||
				!std::isfinite(request.shape.cellWidthM)||!(request.timeStepS>0.0f)||
				!std::isfinite(request.timeStepS)||!std::isfinite(request.beginningTimeS)||
				request.beginningTimeS<0.0||request.attemptIdentity==0u||request.workerCount==0u||
				request.workerCount>FireWorkerCapacity()||!request.beginningConservativeValues.empty()||
				!request.eligibilityBeginningConservativeValues.empty()||
				!request.sourceEvaluationTemperatureK.empty()||
				inputs.beginningConservativeValues.size()!=kD*cells||
				request.pilotCommandMask.size()!=cells||request.mixingTimeS.size()!=cells||
				(!request.sourceBoundaryContactMask.empty()&&request.sourceBoundaryContactMask.size()!=cells)||
				!request.floorAbsorbingFaceMask.empty()||!request.floorTangentialSpeedMPerS.empty()||
				request.postReactionAugment||request.externalWaterVaporKGPerM3||
				request.externalWaterLiquidKGPerM3||inputs.alphaSub!=0.5||
				inputs.macroStepGasDensityKGPerM3.size()!=cells||
				!(inputs.saturationTimeScaleS>0.0)||!std::isfinite(inputs.saturationTimeScaleS)||
				(hasInterphase&&(inputs.interphaseDelta.size()!=kD*cells||
					inputs.cellVelocityMPerS[0].size()!=cells||inputs.cellVelocityMPerS[1].size()!=cells||
					inputs.cellVelocityMPerS[2].size()!=cells)))
				return refuse("V2 canonical source request is malformed");
			for(const std::vector<double>& axis:inputs.interphaseMomentumKGPerM2S){
				if(!axis.empty()&&(!hasInterphase||axis.size()!=cells))
					return refuse("V2 canonical source interphase momentum does not match its increment");
				for(const double value:axis)
					if(!std::isfinite(value))return refuse("V2 canonical source interphase momentum is non-finite");
			}
			// The case stays fire-case-v1 (its geometry, pilot and identity), validated
			// against its own V1 (schema 1) fuel record: FireCase refuses a V2 fuel.  The
			// V2 record of the same fuel id carries the thermochemistry, selected by the
			// run's manifold descriptor (the keyed `manifold v2` parameter).
			FireCase::RecordV1 structural,fireCase;std::string caseError;
			if(!FireCase::ValidateEnvelopeV1(request.caseRecordEnvelope,structural,caseError))
				return refuse("V2 canonical source case envelope is invalid: "+caseError);
			const FireSimulationMethaneRecord* pCaseFuel=
				FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(structural.authored.fuelRecordId);
			if(!pCaseFuel||!pCaseFuel->IsValid()||pCaseFuel->SchemaVersion()!=1u)
				return refuse("V2 canonical source case does not name a V1 fuel record");
			const FireSimulationMethaneRecord* pFuel=
				FireSimulationMethaneRecord::FindPhysicalFuelV2ById(pCaseFuel->FuelId());
			if(!pFuel||!IsV2Record(*pFuel))return refuse("V2 canonical source has no V2 record for the case's fuel");
			const FireSimulationMethaneRecord& fuel=*pFuel;
			const FireSimulationTransportRecord& transport=FireSimulationTransportRecord::ForFuel(fuel);
			const FireSimulationGasOpacityRecord& opacity=FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
			if(!transport.IsValid()||!opacity.IsValid()||
				!FireCase::ValidateMethaneEnvelopeV1(request.caseRecordEnvelope,*pCaseFuel,fireCase,caseError))
				return refuse("V2 canonical source records are invalid: "+caseError);
			if(!inputs.manifold||!inputs.manifold->Matches<FireManifoldV2>()||
				inputs.manifold->fuelRecordId!=fuel.RecordId())
				return refuse("V2 canonical source manifold does not describe the case fuel's V2 record");
			// §2.1 V2 accepted bracket: the record domain [250, 5000] K
			// (FireCase::AcceptedTemperatureBracket for a schema-2 record).
			const double tMin=fuel.TemperatureMinK(),tMax=fuel.TemperatureMaxK();
			// Settings the V2 path does not carry: the r271 inert plume, the r270 floor
			// (the 6-flux bed replaces it), soot self-absorption, the radiative cap and the
			// sheet gate (the 6-flux transport replaces the escape factor they act on).
			if(FireCase::InertPlumeSelected(config)||fireCase.derived.floorEmissivity>0.0||
				MethaneSootSelfAbsorptionSetting(config)!=0||MethaneSootRadiativeFractionCapSetting(config)>0.0||
				MethaneSootSheetOxidationSetting(config)!=0)
				return refuse("V2 canonical source refuses a V1-only setting (inert plume, floor, "
					"soot self-absorption, radiative cap, sheet oxidation)");
			std::string stageError0;
			FireSootClosureV2 closure;
			closure.lspPrefactorM3PerKGS=MethaneSootLspPrefactorSetting(config);
			closure.ltbMixingCap=MethaneSootLtbMixingCapSetting(config);
			closure.ltbDiameterNM=MethaneSootLtbDiameterNMSetting(config);
			closure.yieldOverrideKGPerKGFuel=MethaneGrossSootYieldOverrideKGPerKGFuel(config);
			const double alpha=inputs.alphaSub;
			RecordCache cache;
			if(!cache.Load(fuel,&stageError0))return refuse(stageError0);

			// 1. Beginning states: canonical binary32, the V2 predicate, T^m on [Tmin, Tmax].
			std::vector<FireStateV2> beginning(cells);
			std::vector<double> beginningT(cells,0.0);
			std::vector<float> publishedT(cells,0.0f);
			auto beginningCell=[&](const std::size_t cell,std::string* cellError)->bool{
				for(std::size_t component=0u;component<kD;++component){
					const float value=inputs.beginningConservativeValues[component*cells+cell];
					if(!std::isfinite(value)||(value==0.0f&&std::signbit(value)))
						return Fail(cellError,"V2 canonical source beginning state is noncanonical");
					beginning[cell][component]=static_cast<double>(value);
				}
				double temperature=0.0,ratio=0.0;
				if(!InvertAcceptedConservativeStateV2(fuel,beginning[cell].data(),kD,tMin,tMax,
					binary32,temperature,ratio,cellError))return false;
				const float published=static_cast<float>(temperature);
				if(!(published<static_cast<float>(tMax)))
					return Fail(cellError,"V2 canonical source temperature reaches the accepted ceiling");
				beginningT[cell]=temperature;
				publishedT[cell]=published;
				if((request.pilotCommandMask[cell]!=0u&&request.pilotCommandMask[cell]!=1u)||
					(!request.sourceBoundaryContactMask.empty()&&request.sourceBoundaryContactMask[cell]>1u)||
					!std::isfinite(request.mixingTimeS[cell])||request.mixingTimeS[cell]<=0.0)
					return Fail(cellError,"V2 canonical source control is invalid");
				return true;
			};
			std::string stageError;
			if(!ParallelCells(cells,request.workerCount,beginningCell,&stageError))return refuse(stageError);

			// 2. Ignition eligibility: the V1 graph with the V2 CFT flash and witness.
			const std::size_t nx=request.shape.nx,ny=request.shape.ny,nz=request.shape.nz,plane=nx*ny;
			const double critical=transport.CriticalFlameTemperatureK();
			std::vector<unsigned char> vertex(cells,0u),seed(cells,0u);
			auto passesAt=[&](const std::size_t cell,bool& passes,std::string* e){
				return StoichiometricParcelPassesCFTV2(fuel,beginning[cell],beginningT[cell],critical,passes,e);
			};
			for(std::size_t cell=0u;cell<cells;++cell){
				const FireStateV2& q=beginning[cell];
				if(q[Comp(FireSpeciesV2Fuel)]<=0.0||q[Comp(FireSpeciesV2O2)]<=0.0||
					beginningT[cell]<=fuel.PilotTemperatureK())continue;
				bool passes=false;
				if(!passesAt(cell,passes,&stageError))return refuse(stageError);
				vertex[cell]=passes?1u:0u;
				seed[cell]=(passes&&(request.pilotCommandMask[cell]!=0u||
					beginningT[cell]>fuel.AutoignitionTemperatureK()))?1u:0u;
			}
			const std::vector<unsigned char> warm=vertex;
			auto neighbours=[&](const std::size_t cell,std::size_t* out){
				const std::size_t x=cell%nx,y=(cell/nx)%ny,z=cell/plane;
				out[0]=x?cell-1u:cells;out[1]=x+1u<nx?cell+1u:cells;
				out[2]=y?cell-nx:cells;out[3]=y+1u<ny?cell+nx:cells;
				out[4]=z?cell-plane:cells;out[5]=z+1u<nz?cell+plane:cells;
			};
			for(std::size_t cell=0u;cell<cells;++cell){
				const FireStateV2& q=beginning[cell];
				if(beginningT[cell]>fuel.PilotTemperatureK()||q[Comp(FireSpeciesV2Fuel)]<=0.0||
					q[Comp(FireSpeciesV2O2)]<=0.0)continue;
				std::size_t around[6];neighbours(cell,around);
				bool touchesWarm=false;
				for(const std::size_t n:around)if(n<cells&&warm[n]){touchesWarm=true;break;}
				if(touchesWarm){bool passes=false;
					if(!passesAt(cell,passes,&stageError))return refuse(stageError);
					vertex[cell]=passes?1u:0u;}
			}
			std::vector<unsigned char> eligible(cells,0u);
			std::queue<std::size_t> pending;
			for(std::size_t cell=0u;cell<cells;++cell)if(seed[cell]){eligible[cell]=1u;pending.push(cell);}
			while(!pending.empty()){
				const std::size_t cell=pending.front();pending.pop();
				std::size_t around[6];neighbours(cell,around);
				for(const std::size_t n:around)if(n<cells&&vertex[n]&&!eligible[n]){eligible[n]=1u;pending.push(n);}
			}
			if(!request.sourceBoundaryContactMask.empty()){
				const std::vector<double>& ambient=fuel.AmbientMassFractions();
				const double witness=std::max(FireCase::RimIgnitionProductWitness,std::nextafter(
					ambient[FireSpeciesV2CO2]+ambient[FireSpeciesV2H2O],std::numeric_limits<double>::infinity()));
				for(std::size_t cell=0u;cell<cells;++cell){
					if(request.sourceBoundaryContactMask[cell]==0u)continue;
					const FireStateV2& q=beginning[cell];
					if(q[Comp(FireSpeciesV2Fuel)]<=0.0||q[Comp(FireSpeciesV2O2)]<=0.0)continue;
					// §4.1.1: only combustion water (Q1 subtracted) witnesses a flame.
					if(!request.pilotEstablished&&!ProductWitnessPassesV2(q,witness))continue;
					bool passes=false;
					if(!passesAt(cell,passes,&stageError))return refuse(stageError);
					if(passes)eligible[cell]=1u;
				}
			}

			// 3. Chemistry against Q^m; the cone base alpha Q^m + dQ_chem must stay in K.
			std::vector<FireReactionStepV2> steps(cells);
			for(std::size_t cell=0u;cell<cells;++cell){
				FireReactionStepV2& step=steps[cell];
				step.deltaTimeS=dt;step.mixingTimeS=request.mixingTimeS[cell];
				step.maximumAcceptedTemperatureK=tMax;
				step.acceptedTemperatureMinK=tMin;step.acceptedTemperatureMaxK=tMax;
				step.primaryEligible=eligible[cell]!=0u;step.sootOxidationEnabled=true;
				step.producerPrecision=binary32;
				if(!FireCase::EvaluatePilotSetpointTemperatureK(fireCase.derived,request.pilotCommandMask[cell]!=0u,
					request.beginningTimeS,request.beginningTimeS+dt,step.pilotSetpointTemperatureK,caseError))
					return refuse("V2 canonical source pilot command is invalid: "+caseError);
				step.pilotExpansionVolumeRatioCap=step.pilotSetpointTemperatureK>0.0?
					fireCase.derived.pilotExpansionVolumeRatioCap:0.0;
			}
			std::vector<MethaneSourcePacketV2> packets(cells);
			std::vector<double> chemT(cells,0.0),plusT(cells,0.0);
			std::vector<FireStateV2> interphase(cells),cone(cells),plus(cells);
			std::vector<double> massClip(cells,0.0),enthalpyClip(cells,0.0),thermalAdmitted(cells,0.0);
			std::array<std::vector<double>,3> cellMomentum;
			for(std::vector<double>& axis:cellMomentum)axis.assign(cells,0.0);
			std::vector<unsigned char> retryCell(cells,0u);
			std::vector<std::string> retryMessage(cells);
			auto chemistryCell=[&](const std::size_t cell,std::string* cellError)->bool{
				const FireStateV2& qm=beginning[cell];
				MethaneSourcePacketV2& packet=packets[cell];
				if(!BuildReactionPacketV2(fuel,qm,beginningT[cell],steps[cell],closure,packet,&chemT[cell],cellError))
					return false;
				FireStateV2 base;
				for(std::size_t component=0u;component<kD;++component)base[component]=alpha*qm[component];
				for(std::size_t species=0u;species<kS;++species)base[Comp(species)]+=packet.constituentDelta[species];
				base[kH]+=packet.sensibleEnergyDeltaJPerM3;
				std::size_t row=0u;
				if(!ConeAdmissible(fuel,base,binary32,row)){
					retryCell[cell]=1u;
					retryMessage[cell]="chemistry leaves the alpha_sub cone at row "+std::to_string(row)+
						" (cell "+std::to_string(cell)+")";
					return true;
				}
				// 4. External Delta_interphase first (§2.2.3 step 1).
				FireStateV2 effective{};
				if(hasInterphase){
					for(std::size_t component=0u;component<kD;++component){
						effective[component]=inputs.interphaseDelta[component*cells+cell];
						if(!std::isfinite(effective[component]))
							return Fail(cellError,"V2 interphase increment is non-finite");
					}
					for(std::size_t species=0u;species<kS;++species)
						if(!InterphaseSpecies(species)&&effective[Comp(species)]!=0.0)
							return Fail(cellError,"V2 interphase increment touches a non-interphase species");
					SpeciesArray chemEnthalpy;
					if(!Enthalpies(fuel,chemT[cell],chemEnthalpy,cellError))return false;
					double clipTotal=0.0,isothermal=0.0;
					for(std::size_t species=0u;species<kS;++species){
						if(!InterphaseSpecies(species))continue;
						const std::size_t c=Comp(species);
						const double clip=std::max(0.0,-effective[c]-std::max(0.0,base[c]));
						if(clip>0.0){
							effective[c]+=clip;
							effective[species==FireSpeciesV2Fuel?kQ0:kQ1]+=clip;   // Q_{0/1} shifts
							effective[kH]+=clip*chemEnthalpy[species];             // ker(A_3s) enthalpy shift
							clipTotal+=clip;
						}
						isothermal+=effective[c]*chemEnthalpy[species];
					}
					massClip[cell]=CanonicalDouble(clipTotal);
					// The interphase momentum (§2.2.3, as the V1 companion): the requested momentum
					// increment (the parcels' exchange, whose exchanged mass moves at the parcel
					// velocity, plus the staggered carry) less what the unadmitted mass would have
					// taken: the clipped part of a withdrawal stays in the gas at the cell velocity
					// u_c (refunded here) and is carried, with that momentum, into the next substep.
					// The admitted mass so enters at u_c (Galilean invariant: a frame shift U adds
					// admitted U), and gas + carry momentum is conserved exactly.
					for(std::size_t axis=0u;axis<3u;++axis){
						const double momentum=inputs.interphaseMomentumKGPerM2S[axis].empty()?0.0:
							inputs.interphaseMomentumKGPerM2S[axis][cell];
						cellMomentum[axis][cell]=(momentum+clipTotal*
							static_cast<double>(inputs.cellVelocityMPerS[axis][cell]))/dt;
					}
					// Shrink only the thermal excess by lambda in [0, 1] (rows 11..12 are linear in H_s).
					const double thermal=effective[kH]-isothermal;
					FireStateV2 iso=base;
					for(std::size_t component=0u;component<kD;++component)iso[component]+=effective[component];
					iso[kH]=base[kH]+isothermal;
					double rows[FireAdmissibilityBoundsV2::RowCount]={};
					if(!fuel.AdmissibilityRowValuesV2(iso.data(),kD,rows,FireAdmissibilityBoundsV2::RowCount,cellError))
						return false;
					double bounds[2u*kS];EnthalpyBlockBounds(fuel,bounds);
					const double tolerance=RoundoffFactor(binary32)*FireManifoldV2EnergyBlockScale(iso.data(),bounds);
					const double below=rows[11],above=rows[12];   // both <= 0 when iso is in K
					if(below>tolerance||above>tolerance){
						retryCell[cell]=1u;
						retryMessage[cell]="the isothermal interphase state leaves the alpha_sub cone (cell "+
							std::to_string(cell)+")";
						return true;
					}
					double lambda=1.0;
					if(thermal>0.0)lambda=std::min(1.0,std::max(0.0,-above)/thermal);
					else if(thermal<0.0)lambda=std::min(1.0,std::max(0.0,-below)/(-thermal));
					const double admitted=lambda==1.0?thermal:lambda*thermal;
					enthalpyClip[cell]=CanonicalDouble(thermal-admitted);
					thermalAdmitted[cell]=CanonicalDouble(admitted);
					effective[kH]=isothermal+admitted;
				}
				interphase[cell]=effective;
				FireStateV2& c=cone[cell];
				FireStateV2& p=plus[cell];
				for(std::size_t component=0u;component<kD;++component){
					c[component]=base[component]+effective[component];
					p[component]=qm[component]+effective[component];
				}
				for(std::size_t species=0u;species<kS;++species)
					p[Comp(species)]+=packet.constituentDelta[species];
				p[kH]+=packet.sensibleEnergyDeltaJPerM3;
				// 5. Internal Delta_sat second, inside the remaining headroom (§2.2.3 step 2).
				FireSaturationAdjustmentInputV2 saturation;
				saturation.state=p;saturation.coneState=c;saturation.producerPrecision=binary32;
				// Q^+ = Q^m + dQ_chem when no interphase: its temperature is the chemistry endpoint.
				if(hasInterphase){
					if(!InvertState(fuel,p,tMin,tMax,binary32,saturation.temperatureK,cellError))return false;
				} else saturation.temperatureK=chemT[cell];
				saturation.beginningGasDensityKGPerM3=inputs.macroStepGasDensityKGPerM3[cell];
				saturation.timeStepS=dt;
				saturation.saturationTimeScaleS=inputs.saturationTimeScaleS;
				saturation.acceptedTemperatureMinK=tMin;saturation.acceptedTemperatureMaxK=tMax;
				FireSaturationAdjustmentResultV2 adjusted;
				if(!SaturationAdjustmentV2(fuel,saturation,adjusted,cellError))return false;
				const double condensed=adjusted.condensedWaterPhaseDeltaKGPerM3;
				plusT[cell]=adjusted.temperatureK;   // T(Q^+ after saturation)
				const double latent=condensed*fuel.LiquidWaterLatentHeatReferenceJPerKG();
				packet.condensedWaterPhaseDeltaKGPerM3=condensed;
				packet.constituentDelta[FireSpeciesV2H2O]-=condensed;
				packet.constituentDelta[FireSpeciesV2Liquid]+=condensed;
				packet.sensibleEnergyDeltaJPerM3+=latent;
				FireStateV2* updated[2]={&c,&p};
				for(FireStateV2* s:updated){
					(*s)[Comp(FireSpeciesV2H2O)]-=condensed;(*s)[Comp(FireSpeciesV2Liquid)]+=condensed;
					(*s)[kH]+=latent;
				}
				return true;
			};
			if(!ParallelCells(cells,request.workerCount,chemistryCell,&stageError))return refuse(stageError);
			for(std::size_t cell=0u;cell<cells;++cell)if(retryCell[cell])return retry(retryMessage[cell]);

			// 6. 6-flux Delta_rad third (§2.2.3 step 3), then the full combined cone.
			std::vector<double> radiation(cells,0.0);
			bool radiationVeto=false;
			FireSixFluxRadiationV2Result swept;
			if(inputs.radiation){
				FireSixFluxRadiationV2Input sweep=*inputs.radiation;
				std::vector<double> kappa(cells,0.0),startT(cells,0.0),startH(cells,0.0);
				// §2.2.3 step 3: the alpha_sub cone headroom left after chem + interphase +
				// saturation (rows 11/12 of the cone state, linear in H_s), so the 6-flux and its
				// spray sync clip (and carry, or veto) against the cone, not only the bracket.
				std::vector<double> coneLower(cells,0.0),coneUpper(cells,0.0);
				auto radiationCell=[&](const std::size_t cell,std::string* cellError)->bool{
					startT[cell]=plusT[cell];
					startH[cell]=plus[cell][kH];
					// A state the binary32 inversion accepts within its roundoff band outside the
					// bracket inverts to the end (T* = T_min or T_max) with H*_s just beyond
					// H(T*).  The 6-flux sees the end state H(T*) exactly (its start-state
					// contract), and its increment is applied to the true H*_s below, so the
					// roundoff offset (|offset| <= the inversion tolerance) is carried unchanged:
					// radiation neither creates nor removes it, and the ledger is the 6-flux's.
					if(startT[cell]==tMin||startT[cell]==tMax){
						double endEnergy=0.0;
						if(!SignedEnergy(fuel,plus[cell].data(),startT[cell],endEnergy,cellError))return false;
						if(startT[cell]==tMin&&startH[cell]<endEnergy)startH[cell]=endEnergy;
						if(startT[cell]==tMax&&startH[cell]>endEnergy)startH[cell]=endEnergy;
					}
					double rows[FireAdmissibilityBoundsV2::RowCount]={};
					if(!fuel.AdmissibilityRowValuesV2(cone[cell].data(),kD,rows,FireAdmissibilityBoundsV2::RowCount,cellError))
						return false;
					coneLower[cell]=std::max(0.0,-rows[11]);
					coneUpper[cell]=std::max(0.0,-rows[12]);
					return EulerianAbsorptionPerMV2(fuel,opacity,plus[cell],startT[cell],kappa[cell],cellError);
				};
				if(!ParallelCells(cells,request.workerCount,radiationCell,&stageError))return refuse(stageError);
				sweep.dims={{nx,ny,nz}};
				sweep.cellWidthM=static_cast<double>(request.shape.cellWidthM);
				sweep.timeStepS=dt;
				sweep.acceptedTemperatureMinK=tMin;sweep.acceptedTemperatureMaxK=tMax;
				sweep.eulerAbsorptionPerM=&kappa;sweep.startTemperatureK=&startT;
				sweep.startSensibleEnthalpyJPerM3=&startH;
				sweep.coneLowerHeadroomJPerM3=&coneLower;sweep.coneUpperHeadroomJPerM3=&coneUpper;
				sweep.workerCount=request.workerCount;
				sweep.cellEnthalpy=[&](const std::size_t cell,const double temperature,double& enthalpy){
					return cell<cells&&SignedEnergy(fuel,plus[cell].data(),temperature,enthalpy,0);
				};
				const bool solved=inputs.radiationSolver?inputs.radiationSolver(sweep,swept,&stageError):
					SolveFireSixFluxRadiationV2(sweep,swept,&stageError);
				if(!solved)
					return refuse("V2 6-flux radiation failed: "+stageError);
				if(swept.retryableRejection)return retry("the 6-flux radiation asks for a smaller substep"+
					(swept.rejectionReason.empty()?std::string():": "+swept.rejectionReason));
				if(swept.radiationEnthalpyDeltaJPerM3.size()!=cells)
					return refuse("V2 6-flux radiation result is malformed");
				radiation=swept.radiationEnthalpyDeltaJPerM3;
				radiationVeto=swept.couplingVeto;
			}
			for(std::size_t cell=0u;cell<cells;++cell){
				if(!std::isfinite(radiation[cell]))return refuse("V2 radiation increment is non-finite");
				FireStateV2 combined=cone[cell];
				combined[kH]+=radiation[cell];
				std::size_t row=0u;
				if(!ConeAdmissible(fuel,combined,binary32,row))
					return retry("the combined (chem + interphase + saturation + radiation) state leaves the "
						"alpha_sub cone at row "+std::to_string(row)+
						" (cell "+std::to_string(cell)+")");
				MethaneSourcePacketV2& packet=packets[cell];
				packet.sensibleEnergyDeltaJPerM3+=radiation[cell];
				packet.radiativeCoolingWPerM3=CanonicalDouble(-radiation[cell]/dt);
				plus[cell][kH]+=radiation[cell];
			}

			// 7. Ledger, symmetric |dt S_div| <= 0.5, +0 canonical publication.
			FireSourceAuthorityV2Result published;
			published.beginningTemperatureK=std::move(publishedT);
			published.sourceDelta.assign(kD*cells,0.0f);
			published.divergenceTargetPerS.assign(cells,0.0f);
			published.chemGasSourceRateKGPerM3S.assign(cells,0.0f);
			published.condensedWaterPhaseDeltaKGPerM3.assign(cells,0.0);
			published.interphaseMassClipKGPerM3=massClip;
			published.interphaseEnthalpyClipJPerM3=enthalpyClip;
			// Lane E: the bed columns at T_bed^{m+1}, the radiation sync carry and G of the sweep,
			// and the admitted interphase thermal excess (the host bed-cooling clamp's input).
			if(inputs.radiation){
				published.bedColumns=std::move(swept.bedColumns);
				published.radSyncCarryJPerM3=std::move(swept.radSyncCarryJPerM3);
				published.incidentRadiationWPerM2=std::move(swept.incidentRadiationWPerM2);
			}
			if(hasInterphase)published.interphaseThermalExcessJPerM3=thermalAdmitted;
			// Lane E: the admitted Delta_interphase (requested - admitted is the driver's carry).
			if(hasInterphase){
				published.interphaseAppliedDelta.assign(kD*cells,0.0);
				for(std::size_t cell=0u;cell<cells;++cell)
					for(std::size_t component=0u;component<kD;++component)
						published.interphaseAppliedDelta[component*cells+cell]=
							CanonicalDouble(interphase[cell][component]);
				// The requested-but-clipped mass keeps its momentum in the gas until the staggered
				// carry repays it: carry (requested - admitted) * u_c.
				for(std::vector<double>& axis:published.interphaseMomentumCarryKGPerM2S)axis.assign(cells,0.0);
				for(std::size_t cell=0u;cell<cells;++cell){
					double requestedMass=0.0,appliedMass=0.0;
					for(std::size_t species=0u;species<kS;++species){
						requestedMass+=inputs.interphaseDelta[Comp(species)*cells+cell];
						appliedMass+=interphase[cell][Comp(species)];
					}
					const double unadmitted=requestedMass-appliedMass;
					if(unadmitted!=0.0)for(std::size_t axis=0u;axis<3u;++axis)
						published.interphaseMomentumCarryKGPerM2S[axis][cell]=CanonicalDouble(
							unadmitted*static_cast<double>(inputs.cellVelocityMPerS[axis][cell]));
				}
			}
			published.reactedFuelKGPerM3.assign(cells,0.0);
			published.gasHeatReleaseWPerM3.assign(cells,0.0);
			published.sootHeatReleaseWPerM3.assign(cells,0.0);
			published.radiationEnthalpyDeltaJPerM3.assign(cells,0.0);
			std::vector<double> scaled(cells,0.0);
			std::vector<unsigned char> expansionRetry(cells,0u);
			std::vector<std::string> expansionMessage(cells);
			auto publishCell=[&](const std::size_t cell,std::string* cellError)->bool{
				MethaneSourcePacketV2& packet=packets[cell];
				if(!ValidateFrozenMethaneSourcePacketLedgerV2(fuel,beginning[cell].data(),kD,beginningT[cell],
					steps[cell],packet,binary32,cellError))return false;
				// +0.0 canonical diagnostics (reacted*primary with reacted = 0 is -0.0).
				for(double& value:packet.constituentDelta)value=CanonicalDouble(value);
				double* fields[]={&packet.fuelMixtureFractionDeltaKGPerM3,&packet.waterMixtureFractionDeltaKGPerM3,
					&packet.sensibleEnergyDeltaJPerM3,&packet.reactedFuelKGPerM3,&packet.oxidizedCarbonKGPerM3,
					&packet.grossCarbonFormedKGPerM3,&packet.gasHeatReleaseWPerM3,&packet.sootHeatReleaseWPerM3,
					&packet.pilotEnergyDeltaJPerM3,&packet.pilotExpansionIntegral,&packet.radiativeCoolingWPerM3,
					&packet.condensedWaterPhaseDeltaKGPerM3};
				for(double* field:fields)*field=CanonicalDouble(*field);
				FireStateV2 delta=interphase[cell];
				for(std::size_t species=0u;species<kS;++species)delta[Comp(species)]+=packet.constituentDelta[species];
				delta[kH]+=packet.sensibleEnergyDeltaJPerM3;
				FireStateV2 expansion=beginning[cell];
				for(std::size_t component=0u;component<kD;++component)expansion[component]+=delta[component];
				expansion[kH]-=packet.pilotEnergyDeltaJPerM3;
				// Every increment is O(dt) inside the alpha_sub cone, so a halved substep
				// moves the endpoint toward the admissible Q^m: retryable, not refused.
				auto retryCellWith=[&](const std::string& why){
					expansionRetry[cell]=1u;expansionMessage[cell]=why+" (cell "+std::to_string(cell)+")";
					return true;
				};
				double temperature=plusT[cell],volume=0.0;
				std::string inversionError;
				if(packet.pilotEnergyDeltaJPerM3!=0.0||radiation[cell]!=0.0){
					// Otherwise the expansion state is Q^+ after saturation: reuse its T.
					if(!InvertState(fuel,expansion,tMin,tMax,binary32,temperature,&inversionError))
						return retryCellWith("the source endpoint does not invert: "+inversionError);
				}
				if(!VolumeRatio(cache,expansion,temperature,volume,cellError))return false;
				// Referred to the p0 manifold as V1 does; the water is in the tuple, so the
				// volume ratio already counts every phase change (no companion cancellation).
				const double value=(volume-1.0)+packet.pilotExpansionIntegral;
				if(!std::isfinite(value))return Fail(cellError,"V2 scaled divergence is non-finite");
				scaled[cell]=value;
				if(std::fabs(value)>kFireV2ScaledDivergenceCap){
					std::ostringstream message;message.precision(17);
					message<<"dt*S_div="<<value<<" exceeds the symmetric bound 0.5";
					return retryCellWith(message.str());
				}
				double gasRate=0.0;
				for(std::size_t species=0u;species<kGasSpecies;++species)gasRate+=packet.constituentDelta[species];
				FireStateV2 represented;
				for(std::size_t component=0u;component<kD;++component){
					const float d=CanonicalFloat(delta[component]);
					published.sourceDelta[component*cells+cell]=d;
					represented[component]=static_cast<double>(static_cast<float>(beginning[cell][component])+d);
				}
				// The represented binary32 endpoint must itself be admissible.
				if(!ValidateCore(fuel,represented.data(),kD,binary32,&inversionError,0))
					return retryCellWith("the represented binary32 endpoint is inadmissible: "+inversionError);
				published.divergenceTargetPerS[cell]=CanonicalFloat(value/dt);
				published.chemGasSourceRateKGPerM3S[cell]=CanonicalFloat(gasRate/dt);
				published.condensedWaterPhaseDeltaKGPerM3[cell]=CanonicalDouble(packet.condensedWaterPhaseDeltaKGPerM3);
				published.reactedFuelKGPerM3[cell]=CanonicalDouble(packet.reactedFuelKGPerM3);
				published.gasHeatReleaseWPerM3[cell]=CanonicalDouble(packet.gasHeatReleaseWPerM3);
				published.sootHeatReleaseWPerM3[cell]=CanonicalDouble(packet.sootHeatReleaseWPerM3);
				published.radiationEnthalpyDeltaJPerM3[cell]=CanonicalDouble(radiation[cell]);
				return std::isfinite(published.divergenceTargetPerS[cell])||
					Fail(cellError,"V2 divergence target is non-finite");
			};
			if(!ParallelCells(cells,request.workerCount,publishCell,&stageError))return refuse(stageError);
			for(std::size_t cell=0u;cell<cells;++cell)if(expansionRetry[cell])return retry(expansionMessage[cell]);
			double maximum=0.0;
			for(std::size_t cell=0u;cell<cells;++cell)maximum=std::max(maximum,std::fabs(scaled[cell]));
			published.maximumAbsScaledDivergence=maximum;
			RestrictCellMomentumRateToMACFaces({{nx,ny,nz}},inputs.boundary,inputs.sideWallMinZ,cellMomentum,
				published.externalMomentumRateKGPerM2S2);
			// A periodic axis: the seam face is interior (mean of the last and first cells), and the
			// face at the extent is its image.
			for(unsigned int axis=0u;axis<3u;++axis){
				if(!inputs.periodicAxes[axis])continue;
				const std::size_t n[3]={nx,ny,nz};
				const unsigned int a1=(axis+1u)%3u,a2=(axis+2u)%3u;
				for(std::size_t j=0u;j<n[a2];++j)for(std::size_t i=0u;i<n[a1];++i){
					std::size_t c[3]={0u,0u,0u};c[a1]=i;c[a2]=j;
					c[axis]=0u;const std::size_t first=(c[2]*ny+c[1])*nx+c[0];
					c[axis]=n[axis]-1u;const std::size_t last=(c[2]*ny+c[1])*nx+c[0];
					const float value=CanonicalFloat(0.5*(cellMomentum[axis][last]+cellMomentum[axis][first]));
					for(const std::size_t normal:{std::size_t(0u),n[axis]}){
						std::size_t f[3]={c[0],c[1],c[2]};f[axis]=normal;
						const std::size_t face=axis==0u?(f[2]*ny+f[1])*(nx+1u)+f[0]:
							axis==1u?(f[2]*(ny+1u)+f[1])*nx+f[0]:(f[2]*ny+f[1])*nx+f[0];
						published.externalMomentumRateKGPerM2S2[axis][face]=value;
					}
				}
			}
			// The veto follows the group's policy (§2.2.3): a staggered group banks every clip in
			// the carries and never vetoes; an implicit group vetoes a clipped iterate.  The
			// 6-flux applies the same rule to its spray-sync clip (radiationVeto).
			bool clipped=false;
			for(std::size_t cell=0u;cell<cells;++cell)
				if(massClip[cell]!=0.0||enthalpyClip[cell]!=0.0)clipped=true;
			published.couplingVeto=radiationVeto||(!inputs.staggeredPolicy&&clipped);
			published.packets=std::move(packets);
			published.outcome=FireSourceAuthorityV2Outcome::Accepted;
			result=std::move(published);
			if(error)error->clear();
			return true;
			} catch(const std::bad_alloc&) {
				result=FireSourceAuthorityV2Result();
				return FailNoThrow(error,"V2 canonical source allocation failed");
			} catch(const std::system_error&) {
				result=FireSourceAuthorityV2Result();
				return FailNoThrow(error,"V2 canonical source worker creation failed");
			} catch(const std::exception&) {
				result=FireSourceAuthorityV2Result();
				return FailNoThrow(error,"V2 canonical source worker task failed");
			} catch(...) {
				result=FireSourceAuthorityV2Result();
				return FailNoThrow(error,"V2 canonical source failed with an unknown exception");
			}
		}
	}
}
