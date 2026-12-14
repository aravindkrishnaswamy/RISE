//////////////////////////////////////////////////////////////////////
//
//  FireV2ThermochemistryTest.cpp - Phase 3a Lane A gates (CPU only)
//
//  Appendix A §2.1, §2.2.3, §4.1.1-§4.1.3, §4.2.1 and the Phase 3 plan
//  (2026-12-14) gates owned by Lane A:
//   1. the 13 §4.1.1 rows (and the A_3s rows) each fire on a hand-built
//      violation, and a valid humid/misty state passes;
//   2. the 0D isobaric adiabatic control volume reaches the exact
//      (T_eq, Y_H2O,eq, V_eq/V0) equilibrium, down to 250 K, computed here
//      INDEPENDENTLY: enthalpies by Gauss-Legendre quadrature of the
//      records' NASA-9 cp from T_ref, p_sat by quadrature of
//      L_v/(R_v T^2), and a direct 1D energy root in T;
//   3. ambient_rh > 0 at 300 K causes no false ignition (productWitness
//      with Q1 subtracted), while combustion products still ignite;
//   4. the V2 ledger closes with the condensation energy and energyScale
//      terms, and fails without them;
//   5. a 0D condense / re-evaporate cycle up to 5000 K keeps the total
//      enthalpy E = H_s - L_v(T_ref) rho_l within 1e-12 of the binary64
//      ledger magnitude;
//   6. the cup-burner model-consistency check X_H2O,ext = 0.32 +- 0.03;
//   7. the source authority: cone, retryable vs refused outcomes,
//      couplingVeto and refunds, symmetric |dt S_div| <= 0.5, +0.0.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Utilities/FireManifoldDescriptor.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireCase.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::FireSim;

namespace
{
	int failures = 0;

	void Check( const bool condition, const std::string& message )
	{
		if( !condition ) {
			++failures;
			std::printf("FAIL: %s\n",message.c_str());
		}
	}

	const double kRu = 8314.46261815324;
	const double kTref = 300.0;
	const FireSimulationMethaneRecord& Fuel() { return FireSimulationMethaneRecord::PhysicalMethaneV2(); }

	// ------------------------------------------------------------------
	// Independent reference thermochemistry (quadrature of the records' cp)
	// ------------------------------------------------------------------

	const double kGLNode[8] = {
		-0.9602898564975363, -0.7966664774136267, -0.5255324099163290, -0.1834346424956498,
		 0.1834346424956498,  0.5255324099163290,  0.7966664774136267,  0.9602898564975363 };
	const double kGLWeight[8] = {
		0.1012285362903763, 0.2223810344533745, 0.3137066458778873, 0.3626837833783620,
		0.3626837833783620, 0.3137066458778873, 0.2223810344533745, 0.1012285362903763 };

	const FireThermochemistrySpecies& Species( const std::size_t index )
	{
		return *Fuel().FindSpecies(Fuel().SpeciesOrder()[index].c_str());
	}

	double CpRef( const FireThermochemistrySpecies& species, const double t )
	{
		for( const FireThermochemistrySegment& s : species.segments ) {
			if( s.temperatureMinK <= t && t <= s.temperatureMaxK ) {
				const double* a = s.coefficients;
				const double cpOverR = a[0]/(t*t)+a[1]/t+a[2]+a[3]*t+a[4]*t*t+a[5]*t*t*t+a[6]*t*t*t*t;
				return cpOverR*kRu/species.molecularWeightKGPerKMol;
			}
		}
		return 0.0;
	}

	//! Integral of f over [a, b] split at the given edges, pieces <= width.
	template<class F>
	double Quadrature( const double a, const double b, std::vector<double> edges,
		const double width, const F& f )
	{
		const double lo = std::min(a,b), hi = std::max(a,b);
		std::vector<double> points = {lo,hi};
		for( const double e : edges ) if( e > lo && e < hi ) points.push_back(e);
		std::sort(points.begin(),points.end());
		double sum = 0.0;
		for( std::size_t i=0; i+1<points.size(); ++i ) {
			const double p0 = points[i], p1 = points[i+1];
			const int n = std::max(1,static_cast<int>(std::ceil((p1-p0)/width)));
			for( int k=0; k<n; ++k ) {
				const double x0 = p0+(p1-p0)*k/n, x1 = p0+(p1-p0)*(k+1)/n;
				const double c = 0.5*(x0+x1), r = 0.5*(x1-x0);
				for( int g=0; g<8; ++g ) sum += kGLWeight[g]*r*f(c+r*kGLNode[g]);
			}
		}
		return b >= a ? sum : -sum;
	}

	std::vector<double> Edges( const FireThermochemistrySpecies& species )
	{
		std::vector<double> edges;
		for( const FireThermochemistrySegment& s : species.segments ) {
			edges.push_back(s.temperatureMinK); edges.push_back(s.temperatureMaxK);
		}
		return edges;
	}

	//! h_k(T) = integral_{300}^{T} cp_k (h_k(300) = 0 by the §2.1 anchor).
	double HRef( const std::size_t index, const double t )
	{
		const FireThermochemistrySpecies& species = Species(index);
		return Quadrature(kTref,t,Edges(species),4.0,[&](const double x){ return CpRef(species,x); });
	}

	//! ln(p_sat/p0) = integral_{373.15}^{T} (L_ref + h_v - h_l)/(R_v T^2) dT.
	double PSatRef( const double t )
	{
		const double weight = Species(FireSpeciesV2H2O).molecularWeightKGPerKMol;
		const double rv = kRu/weight;
		const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		std::vector<double> edges = Edges(Species(FireSpeciesV2H2O));
		for( const double e : Edges(Species(FireSpeciesV2Liquid)) ) edges.push_back(e);
		const double integral = Quadrature(373.15,t,edges,2.0,[&](const double x){
			return (lref+HRef(FireSpeciesV2H2O,x)-HRef(FireSpeciesV2Liquid,x))/(rv*x*x); });
		return Fuel().ThermodynamicPressurePa()*std::exp(integral);
	}

	double Weight( const std::size_t index ) { return Species(index).molecularWeightKGPerKMol; }

	FireStateV2 Zero() { FireStateV2 q; q.fill(0.0); return q; }

	//! Dry ambient air (record fractions) at mass `air`, plus vapour/liquid water and fuel.
	FireStateV2 Mixture( const double air, const double vapour, const double liquid,
		const double fuel, const double temperatureK )
	{
		FireStateV2 q = Zero();
		const std::vector<double>& ambient = Fuel().AmbientMassFractions();
		for( std::size_t s=0; s<8; ++s ) q[2+s] = air*ambient[s];
		q[2+FireSpeciesV2H2O] += vapour;
		q[2+FireSpeciesV2Liquid] += liquid;
		q[2+FireSpeciesV2Fuel] += fuel;
		q[0] = fuel; q[1] = vapour+liquid;
		double energy = 0.0;
		for( std::size_t s=0; s<8; ++s ) energy += q[2+s]*HRef(s,temperatureK);
		q[10] = energy;
		return q;
	}

	double AirMolarDensityPerKG()
	{
		const std::vector<double>& ambient = Fuel().AmbientMassFractions();
		double n = 0.0;
		for( std::size_t s=0; s<6; ++s ) n += ambient[s]/Weight(s);
		return n;   // kmol per kg of air
	}

	FireManifoldDescriptor Manifold()
	{
		FireManifoldDescriptor manifold; std::string error;
		FireManifoldDescriptor::Build(Fuel(),FireSimulationTransportRecord::ForFuel(Fuel()),manifold,&error);
		return manifold;
	}

	// ------------------------------------------------------------------
	// 1. The 13 rows
	// ------------------------------------------------------------------

	void ThirteenRows()
	{
		const FireManifoldDescriptor manifold = Manifold();
		std::string error;
		std::size_t row = 99;
		const FireStateV2 base = Mixture(0.8,0.02,0.01,0.05,400.0);
		Check(ValidateAcceptedConservativeStateV2(Fuel(),manifold,base.data(),11,
			FireStateProducerPrecision::Binary64,&error,&row) && row == 13,
			"a fuel + humid + misty state at 400 K passes the 13 rows and A_3s: "+error);
		auto fires = [&]( FireStateV2 q, const std::size_t expected, const char* what ) {
			std::size_t violated = 99; std::string e;
			const bool ok = ValidateAcceptedConservativeStateV2(Fuel(),manifold,q.data(),11,
				FireStateProducerPrecision::Binary64,&e,&violated);
			Check(!ok && violated == expected, std::string("row ")+std::to_string(expected)+
				" fires on "+what+" (got "+std::to_string(violated)+": "+e+")");
		};
		const double nu = Fuel().WaterProductMassPerFuelMass();
		FireStateV2 q = base; q[0] = -1.0e-3; fires(q,0,"rho Z_f < 0");
		q = base; q[1] = -nu*q[0]-1.0e-3; fires(q,1,"total water nu Q0 + Q1 < 0");
		double species = 0.0; for( int s=0; s<8; ++s ) species += base[2+s];
		q = base; q[0] = species-q[1]+1.0e-3; fires(q,2,"carrier (Q0 + Q1) > sum of constituents");
		for( std::size_t s=0; s<8; ++s ) {
			q = base; q[2+s] = -1.0e-4;
			fires(q,3+s,(std::string("negative ")+Fuel().SpeciesOrder()[s]).c_str());
		}
		double lower = 0.0, upper = 0.0;
		SignedSensibleEnergyV2(Fuel(),base,250.0,lower);
		SignedSensibleEnergyV2(Fuel(),base,5000.0,upper);
		q = base; q[10] = lower-1.0; fires(q,11,"H_s below sum rho h(250 K)");
		q = base; q[10] = upper+1.0; fires(q,12,"H_s above sum rho h(5000 K)");
		q = base; q[2+FireSpeciesV2O2] += 1.0e-3; q[2+FireSpeciesV2N2] -= 1.0e-3;
		fires(q,kFireV2AffineRowViolation,"N2 -> O2 (element rows A_3s)");
		// The envelopes: a 1e-7 relative breach of row 3 is binary64-inadmissible but
		// inside the binary32 band kappa32 eps32 ~ 1.2e-4 (row 8, CO >= 0).
		q = base; q[2+FireSpeciesV2CO] = -1.0e-7;
		Check(!ValidateAcceptedConservativeStateV2(Fuel(),manifold,q.data(),11,
				FireStateProducerPrecision::Binary64,0,&row) && row == 3+FireSpeciesV2CO &&
			ValidateAcceptedConservativeStateV2(Fuel(),manifold,q.data(),11,
				FireStateProducerPrecision::Binary32,0,&row),
			"row tolerance is kappa*eps*(shared mass-block scale) per producer precision");
		// Inversion round trip on [250, 5000] K.
		for( const double t : {250.5, 300.0, 373.15, 1200.0, 4999.0} ) {
			const FireStateV2 m = Mixture(0.8,0.02,0.01,0.05,t);
			double tk = 0.0, ratio = 0.0;
			Check(InvertAcceptedConservativeStateV2(Fuel(),m.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary64,tk,ratio,&error) && std::fabs(tk-t) <= 1.0e-7,
				"V2 inversion recovers T = "+std::to_string(t)+" K: "+error);
		}
	}

	// ------------------------------------------------------------------
	// 2. 0D isobaric control volume, exact equilibrium
	// ------------------------------------------------------------------

	struct CVCase { double t0, vapourMoleFraction, liquidKGPerM3; const char* name; };

	void ControlVolumeEquilibrium()
	{
		const CVCase cases[] = {
			{290.0, 0.030, 0.0,  "supersaturated 290 K humid air condenses and warms"},
			{300.0, 0.0,   0.05, "dry 300 K air with mist evaporates and cools"},
			{252.5, 0.0,   0.01, "dry 252.5 K air with supercooled mist cools toward 250 K"},
			{255.0, 0.004, 0.0,  "supersaturated 255 K air condenses"} };
		const double p0 = Fuel().ThermodynamicPressurePa();
		const double ww = Weight(FireSpeciesV2H2O);
		const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		for( const CVCase& c : cases ) {
			const double nTotal = p0/(kRu*c.t0);
			const double nVapour = c.vapourMoleFraction*nTotal;
			const double airMass = (nTotal-nVapour)/AirMolarDensityPerKG();
			const double vapour = nVapour*ww;
			const FireStateV2 q = Mixture(airMass,vapour,c.liquidKGPerM3,0.0,c.t0);
			// Independent equilibrium: R(T) = E_air(T) + rho_v(T) h_v + rho_l(T)(h_l - L_ref) - H.
			const double water = vapour+c.liquidKGPerM3;
			const double enthalpy = q[10]-lref*c.liquidKGPerM3;
			const double nAir = airMass*AirMolarDensityPerKG();
			auto vapourAt = [&]( const double t ) {
				const double x = PSatRef(t)/p0; return nAir*x/(1.0-x)*ww; };
			auto residual = [&]( const double t ) {
				const double rv = vapourAt(t), rl = water-rv;
				double e = rv*HRef(FireSpeciesV2H2O,t)+rl*(HRef(FireSpeciesV2Liquid,t)-lref);
				for( std::size_t s=0; s<8; ++s ) if( s != FireSpeciesV2H2O && s != FireSpeciesV2Liquid )
					e += q[2+s]*HRef(s,t);
				return e-enthalpy; };
			double a = 250.0, b = 373.0;
			for( int i=0; i<60; ++i ) { const double m = 0.5*(a+b); if( residual(m) < 0.0 ) a = m; else b = m; }
			const double tEq = 0.5*(a+b);
			const double rvEq = vapourAt(tEq);
			const double yEq = rvEq/(airMass+rvEq);
			const double volumeEq = (nAir+rvEq/ww)*tEq/((nAir+nVapour)*c.t0);
			// The code: one relaxed-to-equilibrium adjustment with the whole state as headroom.
			FireSaturationAdjustmentInputV2 in;
			in.state = q; in.coneState = q; in.alphaSub = 1.0;
			in.timeStepS = 1.0; in.saturationTimeScaleS = 1.0e-9;
			in.acceptedTemperatureMinK = 250.0; in.acceptedTemperatureMaxK = 5000.0;
			in.beginningGasDensityKGPerM3 = airMass+vapour;
			double ratio = 0.0; std::string error;
			InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary64,in.temperatureK,ratio,&error);
			FireSaturationAdjustmentResultV2 out;
			const bool ok = SaturationAdjustmentV2(Fuel(),in,out,&error);
			const double delta = out.condensedWaterPhaseDeltaKGPerM3;
			const double y = (vapour-delta)/(airMass+vapour-delta);
			const double volume = 1.0+out.scaledDivergenceDelta/ratio;
			char buffer[512];
			std::snprintf(buffer,sizeof(buffer),"%s: T_eq %.9f vs %.9f K, Y %.9e vs %.9e, V/V0 %.12f vs %.12f",
				c.name,out.temperatureK,tEq,y,yEq,volume,volumeEq);
			std::printf("CV: %s\n",buffer);
			Check(ok && !out.bracketClamped && !out.fastExit && tEq >= 250.0 &&
				std::fabs(out.temperatureK-tEq) <= 1.0e-6 &&
				std::fabs(y-yEq) <= 1.0e-6*yEq && std::fabs(volume-volumeEq) <= 1.0e-9,
				std::string(buffer)+" "+error);
		}
		// Undersaturated with no liquid: the O(1) exit (no adjustment, no inversion).
		const FireStateV2 dry = Mixture(1.1,0.005,0.0,0.0,320.0);
		FireSaturationAdjustmentInputV2 in;
		in.state = dry; in.coneState = dry; in.temperatureK = 320.0; in.timeStepS = 1.0e-3;
		in.saturationTimeScaleS = 1.0e-2; in.beginningGasDensityKGPerM3 = 1.1;
		in.acceptedTemperatureMinK = 250.0; in.acceptedTemperatureMaxK = 5000.0;
		FireSaturationAdjustmentResultV2 out; std::string error;
		Check(SaturationAdjustmentV2(Fuel(),in,out,&error) && out.fastExit &&
			out.condensedWaterPhaseDeltaKGPerM3 == 0.0 && !std::signbit(out.condensedWaterPhaseDeltaKGPerM3),
			"undersaturated humid air exits in O(1) with +0: "+error);
		// The closed-form curve against the quadrature reference.
		for( const double t : {250.0, 273.15, 300.0, 340.0, 373.15, 450.0, 1500.0} ) {
			double p = 0.0;
			LiquidWaterSaturationPressurePaV2(Fuel(),t,p);
			const double ref = t <= 600.0 ? PSatRef(t) : p;
			Check(std::fabs(p-ref) <= 1.0e-11*ref, "p_sat,l("+std::to_string(t)+" K) = "+
				std::to_string(p)+" Pa matches quadrature "+std::to_string(ref));
		}
	}

	// ------------------------------------------------------------------
	// 4. Ledger
	// ------------------------------------------------------------------

	void Ledger()
	{
		std::string error;
		// A burning cell with a pilot-free EDC step, then a condensation on top.
		const FireStateV2 q = Mixture(0.2,0.03,0.0,0.01,1400.0);
		FireReactionStepV2 step;
		step.deltaTimeS = 1.0e-3; step.mixingTimeS = 2.0e-3; step.acceptedTemperatureMinK = 250.0;
		step.acceptedTemperatureMaxK = 5000.0; step.primaryEligible = true; step.sootOxidationEnabled = true;
		MethaneSourcePacketV2 packet; double endpoint = 0.0;
		const bool built = BuildReactionPacketV2(Fuel(),q,1400.0,step,FireSootClosureV2(),packet,&endpoint,&error);
		Check(built && packet.reactedFuelKGPerM3 > 0.0 && endpoint > 1400.0, "a burning V2 cell reacts: "+error);
		Check(ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),q.data(),11,1400.0,step,packet,
			FireStateProducerPrecision::Binary64,&error), "the chemistry packet closes its V2 ledger: "+error);
		const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		MethaneSourcePacketV2 wet = packet;
		const double condensed = 2.0e-3;
		wet.condensedWaterPhaseDeltaKGPerM3 = condensed;
		wet.constituentDelta[FireSpeciesV2H2O] -= condensed;
		wet.constituentDelta[FireSpeciesV2Liquid] += condensed;
		wet.sensibleEnergyDeltaJPerM3 += condensed*lref;
		Check(ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),q.data(),11,1400.0,step,wet,
			FireStateProducerPrecision::Binary64,&error),
			"chemistry + condensation closes with expectedH2O = nu r - d, H2O(l) = d, E += d L_v(T_ref): "+error);
		MethaneSourcePacketV2 unbooked = wet; unbooked.condensedWaterPhaseDeltaKGPerM3 = 0.0;
		Check(!ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),q.data(),11,1400.0,step,unbooked,
			FireStateProducerPrecision::Binary64,0), "an unbooked condensation fails the ledger");
		MethaneSourcePacketV2 noLatent = wet; noLatent.sensibleEnergyDeltaJPerM3 -= condensed*lref;
		Check(!ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),q.data(),11,1400.0,step,noLatent,
			FireStateProducerPrecision::Binary64,0), "a condensation without its d L_v(T_ref) fails the ledger");
		MethaneSourcePacketV2 mixture = wet; mixture.waterMixtureFractionDeltaKGPerM3 = 1.0e-9;
		Check(!ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),q.data(),11,1400.0,step,mixture,
			FireStateProducerPrecision::Binary64,0), "chemistry/saturation never move rho Z_w");
		// energyScale: a pure saturation packet on a 300 K cell (H_s = 0 exactly), whose
		// rounded energy delta is d L_ref; closure must hold over many magnitudes.
		bool allClose = true;
		for( int k=0; k<40; ++k ) {
			const double d = std::ldexp(1.0,-k)*0.37;
			FireStateV2 cell = Mixture(1.0,0.03,0.02,0.0,300.0);
			cell[10] = 0.0;
			MethaneSourcePacketV2 sat;
			FireReactionStepV2 quiet = step; quiet.primaryEligible = false;
			sat.condensedWaterPhaseDeltaKGPerM3 = d;
			sat.constituentDelta[FireSpeciesV2H2O] = -d; sat.constituentDelta[FireSpeciesV2Liquid] = d;
			sat.sensibleEnergyDeltaJPerM3 = (cell[10]+d*lref)-cell[10];
			if( !ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),cell.data(),11,300.0,quiet,sat,
				FireStateProducerPrecision::Binary64,&error) ) { allClose = false; break; }
		}
		Check(allClose, "saturation packets close with energyScale += |d L_v(T_ref)| at H_s = 0: "+error);
	}

	// ------------------------------------------------------------------
	// 5. Condense / re-evaporate cycle up to 5000 K
	// ------------------------------------------------------------------

	void CondenseReevaporateCycle()
	{
		const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		FireStateV2 q = Mixture(1.0,0.012,0.02,0.0,300.0);
		const double water0 = q[2+FireSpeciesV2H2O]+q[2+FireSpeciesV2Liquid];
		auto total = [&]( const FireStateV2& s ) { return s[10]-lref*s[2+FireSpeciesV2Liquid]; };
		const double e0 = total(q);
		double external = 0.0, magnitude = std::fabs(e0), maxT = 0.0, minT = 1.0e9;
		int condensations = 0, evaporations = 0;
		std::string error; bool ok = true;
		auto adjust = [&]() {
			FireSaturationAdjustmentInputV2 in;
			in.state = q; in.coneState = q; in.alphaSub = 0.5; in.timeStepS = 1.0;
			in.saturationTimeScaleS = 1.0e-9; in.acceptedTemperatureMinK = 250.0;
			in.acceptedTemperatureMaxK = 5000.0;
			double gas = 0.0; for( int s=0; s<6; ++s ) gas += q[2+s];
			in.beginningGasDensityKGPerM3 = gas;
			double ratio = 0.0;
			if( !InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary64,in.temperatureK,ratio,&error) ) return false;
			maxT = std::max(maxT,in.temperatureK); minT = std::min(minT,in.temperatureK);
			FireSaturationAdjustmentResultV2 out;
			if( !SaturationAdjustmentV2(Fuel(),in,out,&error) ) return false;
			const double d = out.condensedWaterPhaseDeltaKGPerM3;
			if( d > 0.0 ) ++condensations; if( d < 0.0 ) ++evaporations;
			q[2+FireSpeciesV2H2O] -= d; q[2+FireSpeciesV2Liquid] += d; q[10] += d*lref;
			magnitude += std::fabs(d*lref);
			// The adjustment's T(d) is the inversion of the conserving update Q - d(H2O) +
			// d(H2O(l)) + d L_v(T_ref) e_Hs (its direction, not a re-derived one).
			double after = 0.0;
			if( !InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary64,after,ratio,&error) ) return false;
			if( !(std::fabs(after-out.temperatureK) <= 1.0e-6) ) {
				error = "T(d) "+std::to_string(out.temperatureK)+" differs from the updated state's "+
					std::to_string(after);
				return false;
			}
			return true;
		};
		auto heat = [&]( const double de ) { q[10] += de; external += de; magnitude += std::fabs(de); };
		// Two full cycles: 300 K -> ~4990 K -> ~252 K -> 300 K.
		for( int cycle=0; cycle<2 && ok; ++cycle ) {
			for( int k=0; k<40 && ok; ++k ) { ok = adjust(); if( ok ) heat(1.5e5); }
			double high = 0.0; SignedSensibleEnergyV2(Fuel(),q,4990.0,high);
			if( ok ) heat(high-q[10]);
			for( int k=0; k<60 && ok; ++k ) { ok = adjust();
				double low = 0.0; SignedSensibleEnergyV2(Fuel(),q,252.0,low);
				if( ok ) heat(std::max(low-q[10],-1.2e5)); }
			for( int k=0; k<20 && ok; ++k ) { ok = adjust(); if( ok ) heat(4.0e3); }
		}
		const double drift = total(q)-e0-external;
		const double water = q[2+FireSpeciesV2H2O]+q[2+FireSpeciesV2Liquid];
		std::printf("Cycle: T in [%.3f, %.3f] K, %d condensations, %d evaporations, |dE| = %.3e J/m3, "
			"ledger magnitude %.6e J/m3, relative %.3e\n",minT,maxT,condensations,evaporations,
			std::fabs(drift),magnitude,std::fabs(drift)/magnitude);
		Check(ok, "the cycle runs: "+error);
		Check(maxT >= 4989.0 && minT <= 253.0 && condensations > 0 && evaporations > 0,
			"the cycle reaches 4990 K and 252 K and both condenses and re-evaporates");
		// The bound is relative to the binary64 ledger magnitude
		// M = |E_0| + sum |external dE| + sum |d L_v(T_ref)| (J/m^3).
		Check(std::fabs(drift) < 1.0e-12*magnitude,
			"First Law: |E_end - E_0 - sum dE_ext| < 1e-12 M across condense/re-evaporate to 5000 K");
		Check(std::fabs(water-water0) <= 1.0e-15*8.0*water0, "total water rho_v + rho_l is conserved");
	}

	// ------------------------------------------------------------------
	// 6. Cup burner (model-consistency check)
	// ------------------------------------------------------------------

	//! Stoichiometric methane + oxidizer stream (dry air with water mole fraction x).
	FireStateV2 CupParcel( const double x, const bool mist, const double t0 )
	{
		const double ww = Weight(FireSpeciesV2H2O);
		const double airMass = (1.0-x)/AirMolarDensityPerKG();
		const double water = x*ww;
		const double o2 = airMass*Fuel().AmbientMassFractions()[FireSpeciesV2O2];
		const double fuel = o2/Fuel().StoichiometricOxygenKGPerKGFuel();
		return Mixture(airMass,mist?0.0:water,mist?water:0.0,fuel,t0);
	}

	double Extinction( const bool mist, const double t0, const double critical )
	{
		double a = 0.0, b = 0.8;
		for( int i=0; i<60; ++i ) {
			const double m = 0.5*(a+b); bool passes = false; std::string error;
			StoichiometricParcelPassesCFTV2(Fuel(),CupParcel(m,mist,t0),t0,critical,passes,&error);
			if( passes ) a = m; else b = m;
		}
		return 0.5*(a+b);
	}

	void CupBurner()
	{
		// Owner-approved 0D replacement of the 3D cup-burner gate (plan doc, "Phase 3
		// plan (2026-12-14)"): the water-vapour dilution at which a stoichiometric
		// methane parcel stops reaching the critical flame temperature reads
		// X_H2O,ext = 0.32 +- 0.03 (oxidizer-stream mole fraction).  The model is the
		// FDS critical-flame-temperature extinction criterion (McGrattan et al., Fire
		// Dynamics Simulator Technical Reference Guide, NIST SP 1018, "Extinction"),
		// CFT = 1427 C as pinned from the FDS source in fire_sim_open_sources_v1.json.
		// Hand check with 298 K JANAF-like enthalpies: CH4 + 2 (O2 + 3.76 N2) + w H2O,
		// LHV 802.3 kJ/mol = 73.5 (CO2) + 2*57.8 (H2O) + 7.52*47.1 (N2) + 57.8 w kJ/mol
		// at 1700 K gives w = 4.5, X = w/(9.52 + w) = 0.32.  No measured methane
		// cup-burner steam MEC is cited here: none could be verified (owner question).
		const double critical = FireSimulationTransportRecord::ForFuel(Fuel()).CriticalFlameTemperatureK();
		const double vapour = Extinction(false,300.0,critical);
		const double mist = Extinction(true,300.0,critical);
		std::printf("Cup burner: CFT %.2f K, X_H2O,ext vapour %.4f, mist (liquid-equivalent) %.4f\n",
			critical,vapour,mist);
		Check(std::fabs(vapour-0.32) <= 0.03, "cup-burner X_H2O,ext = 0.32 +- 0.03 (vapour)");
		Check(mist < vapour, "a misted parcel extinguishes at a lower water fraction (latent heat once)");
		// The whole-cell trial adiabatic temperature of the stoichiometric cell at the
		// extinction dilution is the CFT itself (same energy balance, independently coded).
		for( const bool m : {false, true} ) {
			const FireStateV2 parcel = CupParcel(m?mist:vapour,m,300.0);
			double t = 0.0; int regime = -1; std::string error;
			const bool ok = TrialAdiabaticTemperatureKV2(Fuel(),parcel,250.0,5000.0,t,&regime,&error);
			Check(ok && std::fabs(t-critical) <= 0.05 && regime == (m?3:0),
				std::string(m?"mist":"vapour")+" parcel at extinction has T_ad = CFT: T="+std::to_string(t)+" "+error);
		}
		// The three trial adiabatic regimes around 373.15 K for a lean misted cell.
		int seen[4] = {0,0,0,0};
		double previous = 0.0; bool monotone = true;
		for( int k=0; k<=60; ++k ) {
			FireStateV2 cell = Mixture(1.0,0.0,0.25,0.0,300.0);
			const double fuel = 5.0e-4*k;
			cell[2+FireSpeciesV2Fuel] += fuel; cell[0] += fuel;
			cell[10] += fuel*HRef(FireSpeciesV2Fuel,300.0);
			double t = 0.0; int regime = 0;
			if( TrialAdiabaticTemperatureKV2(Fuel(),cell,250.0,5000.0,t,&regime) ) {
				++seen[regime]; if( k && t < previous ) monotone = false; previous = t;
				if( regime == 2 ) Check(t == 373.15, "regime 2 is the boiling plateau");
				if( regime == 1 ) Check(t < 373.15, "regime 1 keeps the liquid below T_sat");
				if( regime == 3 ) Check(t > 373.15, "regime 3 flashes all liquid above T_sat");
			}
		}
		Check(seen[1] > 0 && seen[2] > 0 && seen[3] > 0 && monotone,
			"trial adiabatic temperature passes through all three regimes monotonically");
	}

	// ------------------------------------------------------------------
	// 3 and 7. The source authority
	// ------------------------------------------------------------------

	struct Authority
	{
		FireCase::RecordV1 record;
		FireManifoldDescriptor manifold;
		FireProductionFrozenMethaneSourceRequest request;
		FireSourceAuthorityV2Inputs inputs;
		std::size_t cells = 64;

		Authority()
		{
			FireCase::AuthoredV1 authored;
			authored.poolDiameterM=0.03; authored.heatReleaseRateKW=0.10;
			authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
			authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
			authored.outputFramesPerS=4.0; authored.fuelRecordId=Fuel().RecordId();
			std::string error;
			FireCase::BuildMethaneV1(authored,Fuel(),{Fuel().RecordId()},record,error);
			manifold = Manifold();
			request.shape.nx = request.shape.ny = request.shape.nz = 4; request.shape.cellWidthM = 0.01f;
			request.timeStepS = 1.0e-4f; request.beginningTimeS = 0.0; request.attemptIdentity = 7u;
			request.caseRecordEnvelope = record.envelopeBytes;
			request.pilotCommandMask.assign(cells,0u);
			request.mixingTimeS.assign(cells,1.0e-3);
			request.pilotEstablished = false; request.workerCount = 1u;
			inputs.manifold = &manifold; inputs.saturationTimeScaleS = 1.0e-2;
		}
		void Fill( const FireStateV2& q )
		{
			inputs.beginningConservativeValues.assign(11*cells,0.0f);
			for( std::size_t c=0; c<cells; ++c ) Set(c,q);
		}
		void Set( const std::size_t cell, const FireStateV2& q )
		{
			for( std::size_t k=0; k<11; ++k ) {
				const float v = static_cast<float>(q[k]);
				inputs.beginningConservativeValues[k*cells+cell] = v == 0.0f ? 0.0f : v;
			}
		}
		bool Run( FireSourceAuthorityV2Result& result, std::string& error )
		{
			return BuildCanonicalSourceAuthorityV2(request,inputs,result,&error);
		}
	};

	bool PositiveZeroOnly( const FireSourceAuthorityV2Result& r )
	{
		auto f = [](const std::vector<float>& v){ for( float x : v ) if( x == 0.0f && std::signbit(x) ) return false; return true; };
		auto d = [](const std::vector<double>& v){ for( double x : v ) if( x == 0.0 && std::signbit(x) ) return false; return true; };
		return f(r.sourceDelta) && f(r.divergenceTargetPerS) && f(r.chemGasSourceRateKGPerM3S) &&
			f(r.externalMomentumRateKGPerM2S2[0]) && f(r.externalMomentumRateKGPerM2S2[1]) &&
			f(r.externalMomentumRateKGPerM2S2[2]) && d(r.condensedWaterPhaseDeltaKGPerM3) &&
			d(r.interphaseMassClipKGPerM3) && d(r.interphaseEnthalpyClipJPerM3) &&
			d(r.reactedFuelKGPerM3) && d(r.gasHeatReleaseWPerM3) && d(r.radiationEnthalpyDeltaJPerM3);
	}

	//! Humid air at 300 K with relative humidity rh, plus fuel mass `fuel`.
	FireStateV2 Humid( const double rh, const double fuel, const double t=300.0 )
	{
		const double p0 = Fuel().ThermodynamicPressurePa();
		const double x = rh*PSatRef(t)/p0;
		const double n = p0/(kRu*t);
		return Mixture((1.0-x)*n/AirMolarDensityPerKG(),x*n*Weight(FireSpeciesV2H2O),0.0,fuel,t);
	}

	void AuthorityGates()
	{
		const std::vector<double>& injected = Fuel().InjectedMassFractions();
		Check(injected[FireSpeciesV2Fuel] == 1.0, "the V2 methane fuel stream is pure fuel");
		const std::size_t contact = 21;   // interior cell (1,1,1)
		const double stoichFuel = 0.055;  // ~stoichiometric methane in ~1.1 kg/m3 of air
		// 3. ambient_rh = 0.8 at 300 K: a rim cell with fuel, humid air, no products.
		{
			Authority a;
			a.Fill(Humid(0.8,0.0));
			const FireStateV2 rim = Humid(0.8,stoichFuel);
			a.Set(contact,rim);
			a.request.sourceBoundaryContactMask.assign(a.cells,0u);
			a.request.sourceBoundaryContactMask[contact] = 1u;
			// The V1 witness (CO2 + H2O)/rho_gas would pass on ambient humidity alone.
			double gas = 0.0; for( int s=0; s<6; ++s ) gas += rim[2+s];
			Check((rim[2+FireSpeciesV2CO2]+rim[2+FireSpeciesV2H2O])/gas > 1.0e-3,
				"the humid rim cell carries water that a V1-style witness would count");
			bool passes = false;
			StoichiometricParcelPassesCFTV2(Fuel(),rim,300.0,
				FireSimulationTransportRecord::ForFuel(Fuel()).CriticalFlameTemperatureK(),passes);
			Check(passes, "the humid stoichiometric rim parcel passes the CFT (only the witness holds it)");
			FireSourceAuthorityV2Result r; std::string error;
			const bool ok = a.Run(r,error);
			double reacted = 0.0; for( const double v : r.reactedFuelKGPerM3 ) reacted += v;
			Check(ok && r.outcome == FireSourceAuthorityV2Outcome::Accepted && reacted == 0.0,
				"ambient_rh > 0 at 300 K: zero reaction, no false ignition: "+error);
			Check(PositiveZeroOnly(r), "the humid publication is +0.0-canonical");
			// Positive control: combustion products (water beyond Q1) witness the flame.
			FireStateV2 burnt = rim;
			const double extent = 0.002;
			const std::vector<double>& primary = Fuel().PrimaryReactionDelta();
			for( int s=0; s<8; ++s ) burnt[2+s] += extent*primary[s];
			burnt[10] += extent*Fuel().LowerHeatingValueJPerKG();
			a.Set(contact,burnt);
			Check(ProductWitnessPassesV2(burnt,1.0e-6) && !ProductWitnessPassesV2(rim,1.0e-6),
				"the witness counts combustion water only: rho_H2O + rho_l - Q1");
			a.request.timeStepS = 1.0e-5f;   // a 1 % EDC extent keeps |dt S_div| small
			const bool lit = a.Run(r,error);
			Check(lit && r.outcome == FireSourceAuthorityV2Outcome::Accepted &&
				r.reactedFuelKGPerM3[contact] > 0.0, "a rim cell with combustion products ignites: "+error);
			double others = 0.0;
			for( std::size_t c=0; c<r.reactedFuelKGPerM3.size(); ++c ) if( c != contact ) others += r.reactedFuelKGPerM3[c];
			Check(lit && others == 0.0 && r.couplingVeto == false && PositiveZeroOnly(r) &&
				r.maximumAbsScaledDivergence > 0.0 && r.maximumAbsScaledDivergence <= 0.5,
				"only the witnessed rim reacts; no veto; +0 canonical; |dt S_div| <= 0.5");
			// A lean witnessed rim with a 10 ms step burns ~all of its fuel, beyond alpha_sub = 0.5,
			// while its heat (and |dt S_div|) stays small: the cone alone makes it retryable.
			FireStateV2 lean = Humid(0.8,2.0e-3);
			for( int s=0; s<8; ++s ) lean[2+s] += 5.0e-4*primary[s];
			lean[10] += 5.0e-4*Fuel().LowerHeatingValueJPerKG();
			a.Set(contact,lean);
			a.request.timeStepS = 1.0e-2f;
			const bool big = a.Run(r,error);
			Check(!big && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection &&
				error.find("alpha_sub cone at row 3") != std::string::npos,
				"chemistry beyond the alpha_sub cone is a retryable substep rejection: "+error);
		}
		// 7. Interphase withdrawal beyond alpha_sub rho_v: clip, refund, veto.
		{
			Authority a;
			const FireStateV2 air = Humid(0.5,0.0);
			a.Fill(air);
			a.inputs.interphaseDelta.assign(11*a.cells,0.0);
			// Caller zeros may be -0.0: the publication must still be +0.0 (seal.Matches / Metal 2048u).
			for( std::size_t c=0; c<a.cells; ++c ) a.inputs.interphaseDelta[c] = -0.0;
			const double rv = air[2+FireSpeciesV2H2O];
			const double withdraw = 0.9*rv;
			const double hv = HRef(FireSpeciesV2H2O,300.0);
			a.inputs.interphaseDelta[(2+FireSpeciesV2H2O)*a.cells+contact] = -withdraw;
			a.inputs.interphaseDelta[1*a.cells+contact] = -withdraw;
			a.inputs.interphaseDelta[10*a.cells+contact] = -withdraw*hv;
			for( int axis=0; axis<3; ++axis ) a.inputs.cellVelocityMPerS[axis].assign(a.cells,0.0f);
			a.inputs.cellVelocityMPerS[0][contact] = 1.0f;
			a.inputs.cellVelocityMPerS[2][contact] = 3.0f;
			FireSourceAuthorityV2Result r; std::string error;
			const bool ok = a.Run(r,error);
			const double clip = withdraw-0.5*static_cast<double>(static_cast<float>(rv));
			Check(ok && r.outcome == FireSourceAuthorityV2Outcome::Accepted && r.couplingVeto &&
				std::fabs(r.interphaseMassClipKGPerM3[contact]-clip) <= 1.0e-6*clip,
				"withdrawal beyond alpha_sub rho_v is clipped and raises the coupling veto: "+error);
			const float applied = ok ? r.sourceDelta[(2+FireSpeciesV2H2O)*a.cells+contact] : 0.0f;
			Check(ok && std::fabs(applied+0.5f*static_cast<float>(rv)) <= 1.0e-6f*static_cast<float>(rv),
				"the applied vapour withdrawal is alpha_sub rho_v");
			// R_{c->f}: interior x face of the cell = 0.5 * clip/dt * u_x (z likewise).
			const double rate = clip/1.0e-4;
			const std::size_t faceX = (1*4+1)*5+1;   // FaceIndexX(1, 1, 1) in (nx+1) x ny x nz
			Check(ok && std::fabs(r.externalMomentumRateKGPerM2S2[0][faceX]-0.5*rate) <= 1.0e-5*rate &&
				r.externalMomentumRateKGPerM2S2[1][0] == 0.0f && PositiveZeroOnly(r),
				"the clip refund is restricted to the MAC faces by R_{c->f}");
		}
		// Symmetric |dt S_div| <= 0.5: a large isothermal withdrawal plus cooling (alpha 1).
		{
			Authority a;
			// Half steam, half dry air at 600 K and p0 (volume ratio one).
			const double n = Fuel().ThermodynamicPressurePa()/(kRu*600.0);
			const FireStateV2 steamy = Mixture(0.5*n/AirMolarDensityPerKG(),0.5*n*Weight(FireSpeciesV2H2O),
				0.0,0.0,600.0);
			a.Fill(steamy);
			a.inputs.alphaSub = 1.0;
			a.inputs.interphaseDelta.assign(11*a.cells,0.0);
			for( int axis=0; axis<3; ++axis ) a.inputs.cellVelocityMPerS[axis].assign(a.cells,0.0f);
			auto drive = [&]( const double fraction, const double coolTo ) {
				const double rv = static_cast<double>(static_cast<float>(steamy[2+FireSpeciesV2H2O]));
				FireStateV2 after = steamy; after[2+FireSpeciesV2H2O] -= fraction*rv;
				double hot = 0.0, cold = 0.0;
				SignedSensibleEnergyV2(Fuel(),after,600.0,hot); SignedSensibleEnergyV2(Fuel(),after,coolTo,cold);
				a.inputs.interphaseDelta[(2+FireSpeciesV2H2O)*a.cells+contact] = -fraction*rv;
				a.inputs.interphaseDelta[1*a.cells+contact] = -fraction*rv;
				a.inputs.interphaseDelta[10*a.cells+contact] = -fraction*rv*HRef(FireSpeciesV2H2O,600.0)+(cold-hot);
			};
			FireSourceAuthorityV2Result r; std::string error;
			drive(0.3,560.0);
			const bool mild = a.Run(r,error);
			Check(mild && r.divergenceTargetPerS[contact] < 0.0f && r.maximumAbsScaledDivergence < 0.5,
				"a modest withdrawal publishes a negative divergence target: "+error);
			drive(0.8,380.0);
			const bool steep = a.Run(r,error);
			Check(!steep && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection &&
				error.find("symmetric") != std::string::npos,
				"dt S_div < -0.5 is rejected (symmetric bound), retryably: "+error);
		}
		// Refusals.
		{
			Authority a;
			a.Fill(Humid(0.5,0.0));
			FireSourceAuthorityV2Result r; std::string error;
			a.inputs.beginningConservativeValues[3*a.cells+5] = -0.0f;
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"a -0.0f beginning component is refused, not retried: "+error);
			a.Fill(Humid(0.5,0.0));
			a.inputs.beginningConservativeValues.pop_back();
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"a malformed request is refused");
			Authority v1;
			FireCase::AuthoredV1 authored;
			authored.poolDiameterM=0.03; authored.heatReleaseRateKW=0.10;
			authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
			authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
			authored.outputFramesPerS=4.0;
			const FireSimulationMethaneRecord& old = FireSimulationMethaneRecord::PhysicalV1();
			authored.fuelRecordId = old.RecordId();
			FireCase::RecordV1 record;
			FireCase::BuildMethaneV1(authored,old,{old.RecordId()},record,error);
			v1.request.caseRecordEnvelope = record.envelopeBytes;
			v1.Fill(Humid(0.5,0.0));
			Check(!v1.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"a V1 case is refused by the V2 authority: "+error);
		}
	}

	void OpacityClamp()
	{
		const FireSimulationGasOpacityRecord& opacity = FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
		const FireStateV2 gas = Mixture(0.2,0.05,0.0,0.0,1000.0);
		double k2500 = 0.0, k4000 = 0.0, k300 = 0.0, k260 = 0.0; std::string error;
		const bool ok = EulerianAbsorptionPerMV2(Fuel(),opacity,gas,2500.0,k2500,&error) &&
			EulerianAbsorptionPerMV2(Fuel(),opacity,gas,4000.0,k4000,&error) &&
			EulerianAbsorptionPerMV2(Fuel(),opacity,gas,300.0,k300,&error) &&
			EulerianAbsorptionPerMV2(Fuel(),opacity,gas,260.0,k260,&error);
		Check(ok && k2500 > 0.0 && k4000 == k2500 && k260 == k300,
			"V2 HITEMP lookup is std::clamp(T, 300, 2500): "+error);
	}
}

int main()
{
	std::setvbuf(stdout,nullptr,_IONBF,0);
	const FireSimulationMethaneRecord& fuel = Fuel();
	if( !fuel.IsValid() || fuel.SchemaVersion() != 2u ) {
		std::printf("FireV2ThermochemistryTest: the V2 methane record is unavailable\n");
		return 1;
	}
	ThirteenRows();
	ControlVolumeEquilibrium();
	Ledger();
	CondenseReevaporateCycle();
	CupBurner();
	AuthorityGates();
	OpacityClamp();
	if( failures ) {
		std::printf("FireV2ThermochemistryTest: %d failure(s)\n",failures);
		return 1;
	}
	std::printf("FireV2ThermochemistryTest: all checks passed\n");
	return 0;
}
