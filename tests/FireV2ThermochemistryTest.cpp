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
#include "../src/Library/Utilities/FireProductionSourceKernel.h"
#include "../src/Library/Simulation/Fire/FireSixFluxRadiationV2.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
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
		// Independent equilibrium of an isobaric adiabatic CV holding air, vapour and
		// liquid: R(T) = E_air(T) + rho_v(T) h_v + rho_l(T)(h_l - L_ref) - H = 0.
		struct Reference { double t, y, volume; };
		auto reference = [&]( const FireStateV2& q, const double t0 ) {
			const double airMass = q[2+FireSpeciesV2O2]+q[2+FireSpeciesV2N2]+q[2+FireSpeciesV2CO2]+
				q[2+FireSpeciesV2CO]+q[2+FireSpeciesV2Fuel];
			const double vapour = q[2+FireSpeciesV2H2O], liquid = q[2+FireSpeciesV2Liquid];
			const double water = vapour+liquid;
			const double enthalpy = q[10]-lref*liquid;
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
			Reference r;
			r.t = 0.5*(a+b);
			const double rvEq = vapourAt(r.t);
			r.y = rvEq/(airMass+rvEq);
			r.volume = (nAir+rvEq/ww)*r.t/((nAir+vapour/ww)*t0);
			return r;
		};
		for( const CVCase& c : cases ) {
			const double nTotal = p0/(kRu*c.t0);
			const double nVapour = c.vapourMoleFraction*nTotal;
			const double airMass = (nTotal-nVapour)/AirMolarDensityPerKG();
			const double vapour = nVapour*ww;
			const FireStateV2 q = Mixture(airMass,vapour,c.liquidKGPerM3,0.0,c.t0);
			const Reference ref = reference(q,c.t0);
			const double tEq = ref.t, yEq = ref.y, volumeEq = ref.volume;
			// The code: one relaxed-to-equilibrium adjustment with the whole state as headroom.
			FireSaturationAdjustmentInputV2 in;
			in.state = q; in.coneState = q;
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
		// alpha_sub = 0.5 with cone != state: the bracket is the REMAINING cone headroom,
		// so alpha is not applied twice.  Mist 25 g/m3 in dry 300 K air needs ~37 % of
		// it evaporated: inside the cone's 50 % (C = 0.5 Q^m), outside an alpha^2 = 25 % bracket.
		{
			const double n = p0/(kRu*300.0);
			const FireStateV2 q = Mixture(n/AirMolarDensityPerKG(),0.0,0.025,0.0,300.0);
			FireStateV2 cone = q;
			for( double& v : cone ) v *= 0.5;
			const Reference ref = reference(q,300.0);
			FireSaturationAdjustmentInputV2 in;
			in.state = q; in.coneState = cone; in.timeStepS = 1.0; in.saturationTimeScaleS = 1.0e-9;
			in.acceptedTemperatureMinK = 250.0; in.acceptedTemperatureMaxK = 5000.0;
			in.beginningGasDensityKGPerM3 = q[2+FireSpeciesV2O2]+q[2+FireSpeciesV2N2]+q[2+FireSpeciesV2CO2];
			double ratio = 0.0; std::string error;
			InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary64,in.temperatureK,ratio,&error);
			FireSaturationAdjustmentResultV2 out;
			const bool ok = SaturationAdjustmentV2(Fuel(),in,out,&error);
			const double evaporated = -out.condensedWaterPhaseDeltaKGPerM3;
			Check(ok && !out.bracketClamped && evaporated > 0.25*0.025 && evaporated <= 0.5*0.025 &&
				std::fabs(out.temperatureK-ref.t) <= 1.0e-6,
				"alpha_sub = 0.5, cone = 0.5 Q: the equilibrium lies in the remaining headroom (evaporated "+
				std::to_string(evaporated)+" kg/m3, T "+std::to_string(out.temperatureK)+" vs "+
				std::to_string(ref.t)+") "+error);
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
		for( const double t : {250.0, 273.15, 300.0, 340.0, 373.15, 450.0} ) {
			double p = 0.0;
			LiquidWaterSaturationPressurePaV2(Fuel(),t,p);
			const double ref = PSatRef(t);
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
		// energyScale: a saturation packet on a cell with H_s = 0 (300 K).  Its energy
		// delta is d L + eps; the scale is |H0| + |H0 + dE| + |d L| = 2 d L + eps.  An
		// error eps = 1.5 f d L (f = 128 eps64) therefore closes ONLY because of the
		// |d L_v(T_ref)| term (without it the scale is d L + eps < eps/f), and 2.5 f d L
		// must fail even with it.
		{
			const double d = 0.01;
			FireStateV2 cell = Mixture(1.0,0.03,0.02,0.0,300.0);
			cell[10] = 0.0;
			FireReactionStepV2 quiet = step; quiet.primaryEligible = false;
			const double f = 128.0*std::numeric_limits<double>::epsilon();
			auto packetWith = [&]( const double eps ) {
				MethaneSourcePacketV2 sat;
				sat.condensedWaterPhaseDeltaKGPerM3 = d;
				sat.constituentDelta[FireSpeciesV2H2O] = -d; sat.constituentDelta[FireSpeciesV2Liquid] = d;
				sat.sensibleEnergyDeltaJPerM3 = d*lref+eps;
				return sat;
			};
			Check(ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),cell.data(),11,300.0,quiet,
				packetWith(1.5*f*d*lref),FireStateProducerPrecision::Binary64,&error),
				"energyScale += |d L_v(T_ref)| admits a 1.5 f d L error: "+error);
			Check(!ValidateFrozenMethaneSourcePacketLedgerV2(Fuel(),cell.data(),11,300.0,quiet,
				packetWith(2.5*f*d*lref),FireStateProducerPrecision::Binary64,0),
				"the ledger still refuses a 2.5 f d L energy error");
		}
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
		// Independent extinction dilution: the stoichiometric parcel's energy balance with
		// the quadrature enthalpies HRef, the liquid paying L_ref + h_v(T_c) - h_l(T0) once.
		auto referenceExtinction = [&]( const bool isMist ) {
			const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
			const std::vector<double>& primary = Fuel().PrimaryReactionDelta();
			double hc[8], h0[8];
			for( std::size_t k=0; k<8; ++k ) { hc[k] = HRef(k,critical); h0[k] = HRef(k,300.0); }
			auto margin = [&]( const double x ) {
				const FireStateV2 parcel = CupParcel(x,isMist,300.0);
				const double perFuel = 1.0/parcel[2+FireSpeciesV2Fuel];
				double available = Fuel().LowerHeatingValueJPerKG(), required = 0.0;
				for( std::size_t k=0; k<8; ++k ) {
					const double m = parcel[2+k]*perFuel;
					available += m*h0[k];
					if( k == FireSpeciesV2Liquid ) required += m*(lref+hc[FireSpeciesV2H2O]);
					else required += (m+primary[k])*hc[k];
				}
				return available-required; };
			double a = 0.0, b = 0.8;
			for( int i=0; i<60; ++i ) { const double m = 0.5*(a+b); if( margin(m) >= 0.0 ) a = m; else b = m; }
			return 0.5*(a+b); };
		const double vapourRef = referenceExtinction(false), mistRef = referenceExtinction(true);
		std::printf("Cup burner reference (quadrature enthalpies): vapour %.7f, mist %.7f\n",vapourRef,mistRef);
		Check(std::fabs(vapour-vapourRef) <= 1.0e-6 && std::fabs(mist-mistRef) <= 1.0e-6,
			"the CFT extinction dilutions match the independent energy balance to 1e-6");
		// Hand value for mist (298 K JANAF): each mole of liquid also pays
		// L(298 K) = 44.0 kJ/mol, so w = 259.3/(57.8 + 44.0) = 2.55 and X = 2.55/12.07 = 0.211.
		Check(std::fabs(mist-0.211) <= 0.015, "mist X_ext matches the hand value 0.211 +- 0.015");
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
			// The case is fire-case-v1 on the fuel's V1 record (FireCase refuses a V2
			// fuel); the V2 record of the same fuel id comes in through the manifold.
			const FireSimulationMethaneRecord& caseFuel = FireSimulationMethaneRecord::PhysicalV1();
			authored.outputFramesPerS=4.0; authored.fuelRecordId=caseFuel.RecordId();
			std::string error;
			FireCase::BuildMethaneV1(authored,caseFuel,{caseFuel.RecordId()},record,error);
			manifold = Manifold();
			request.shape.nx = request.shape.ny = request.shape.nz = 4; request.shape.cellWidthM = 0.01f;
			request.timeStepS = 1.0e-4f; request.beginningTimeS = 0.0; request.attemptIdentity = 7u;
			request.caseRecordEnvelope = record.envelopeBytes;
			request.pilotCommandMask.assign(cells,0u);
			request.mixingTimeS.assign(cells,1.0e-3);
			request.pilotEstablished = false;
			request.workerCount = std::max(1u,std::min(8u,FireWorkerCapacity()));
			inputs.manifold = &manifold; inputs.saturationTimeScaleS = 1.0e-2;
		}
		void Fill( const FireStateV2& q )
		{
			inputs.beginningConservativeValues.assign(11*cells,0.0f);
			inputs.macroStepGasDensityKGPerM3.assign(cells,0.0);
			for( std::size_t c=0; c<cells; ++c ) Set(c,q);
		}
		//! The cell's float state; rho_g^n is its gas density (one substep per macro step).
		void Set( const std::size_t cell, const FireStateV2& q )
		{
			double gas = 0.0;
			for( std::size_t k=0; k<11; ++k ) {
				const float v = static_cast<float>(q[k]);
				inputs.beginningConservativeValues[k*cells+cell] = v == 0.0f ? 0.0f : v;
				if( k >= 2 && k < 8 ) gas += std::max(0.0,static_cast<double>(v));
			}
			inputs.macroStepGasDensityKGPerM3[cell] = gas;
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
			d(r.reactedFuelKGPerM3) && d(r.gasHeatReleaseWPerM3) && d(r.radiationEnthalpyDeltaJPerM3) &&
			std::all_of(r.packets.begin(),r.packets.end(),[&](const MethaneSourcePacketV2& p){
				std::vector<double> v(p.constituentDelta.begin(),p.constituentDelta.end());
				const double fields[] = {p.fuelMixtureFractionDeltaKGPerM3,p.waterMixtureFractionDeltaKGPerM3,
					p.sensibleEnergyDeltaJPerM3,p.reactedFuelKGPerM3,p.oxidizedCarbonKGPerM3,
					p.grossCarbonFormedKGPerM3,p.gasHeatReleaseWPerM3,p.sootHeatReleaseWPerM3,
					p.pilotEnergyDeltaJPerM3,p.pilotExpansionIntegral,p.radiativeCoolingWPerM3,
					p.condensedWaterPhaseDeltaKGPerM3};
				v.insert(v.end(),std::begin(fields),std::end(fields));
				return d(v); });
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
			// Lane E (B1): the staggered policy (the default) banks the clip without a veto.
			const bool staggered = a.Run(r,error);
			Check(staggered && r.outcome == FireSourceAuthorityV2Outcome::Accepted && !r.couplingVeto &&
				r.interphaseMassClipKGPerM3[contact] > 0.0,
				"staggered: a withdrawal beyond alpha_sub rho_v is clipped without a veto: "+error);
			a.inputs.staggeredPolicy = false;
			const bool ok = a.Run(r,error);
			const double clip = withdraw-0.5*static_cast<double>(static_cast<float>(rv));
			Check(ok && r.outcome == FireSourceAuthorityV2Outcome::Accepted && r.couplingVeto &&
				std::fabs(r.interphaseMassClipKGPerM3[contact]-clip) <= 1.0e-6*clip,
				"implicit: withdrawal beyond alpha_sub rho_v is clipped and raises the coupling veto: "+error);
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
		// Symmetric |dt S_div| <= 0.5 (referred to the p0 manifold, as in V1).  Under
		// alpha_sub = 0.5 the cone keeps sources from halving a cell's moles, so the
		// negative side is reached by a cell off the p0 manifold: a source-free dry cell
		// of density s times p0's has dt S_div = s - 1.
		{
			Authority a;
			const double n = Fuel().ThermodynamicPressurePa()/(kRu*300.0);
			const double air = n/AirMolarDensityPerKG();
			a.Fill(Mixture(air,0.0,0.0,0.0,300.0));
			a.Set(contact,Mixture(0.8*air,0.0,0.0,0.0,300.0));
			FireSourceAuthorityV2Result r; std::string error;
			const bool mild = a.Run(r,error);
			Check(mild && r.divergenceTargetPerS[contact] < 0.0f &&
				std::fabs(r.maximumAbsScaledDivergence-0.2) <= 1.0e-5,
				"a source-free cell at 0.8 p0 publishes dt S_div = -0.2: "+error);
			a.Set(contact,Mixture(0.45*air,0.0,0.0,0.0,300.0));
			const bool steep = a.Run(r,error);
			Check(!steep && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection &&
				error.find("symmetric") != std::string::npos,
				"dt S_div = -0.55 is rejected by the symmetric bound, retryably: "+error);
			a.Set(contact,Mixture(1.6*air,0.0,0.0,0.0,300.0));
			const bool dense = a.Run(r,error);
			Check(!dense && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection &&
				error.find("symmetric") != std::string::npos,
				"dt S_div = +0.6 is rejected too: "+error);
		}
		// The authority's stages: saturation inside the authority (condensation and
		// evaporation booked in the ledger), the lambda shrink of a thermal interphase
		// excess, and the 6-flux radiation step through a stub solver.
		{
			Authority a;
			const double p0 = Fuel().ThermodynamicPressurePa();
			auto atP0 = [&]( const double t, const double x, const double liquid ) {
				const double n = p0/(kRu*t);
				return Mixture((1.0-x)*n/AirMolarDensityPerKG(),x*n*Weight(FireSpeciesV2H2O),liquid,0.0,t); };
			const std::size_t supersaturated = 5, misty = 10, hot = 42;
			a.Fill(Humid(0.5,0.0));
			a.Set(supersaturated,atP0(290.0,0.03,0.0));
			a.Set(misty,atP0(400.0,0.0,0.01));
			a.Set(hot,atP0(4900.0,0.0,0.0));
			a.inputs.saturationTimeScaleS = 1.0e-9;
			a.inputs.interphaseDelta.assign(11*a.cells,0.0);
			for( int axis=0; axis<3; ++axis ) a.inputs.cellVelocityMPerS[axis].assign(a.cells,0.0f);
			// Heat the 4900 K cell toward 5000 K: the cone C = 0.5 Q^m + dH admits only half.
			const FireStateV2 hotState = atP0(4900.0,0.0,0.0);
			double e4900 = 0.0, e5000 = 0.0;
			SignedSensibleEnergyV2(Fuel(),hotState,4900.0,e4900);
			SignedSensibleEnergyV2(Fuel(),hotState,5000.0,e5000);
			const double heat = e5000-e4900;
			a.inputs.interphaseDelta[10*a.cells+hot] = heat;
			a.inputs.staggeredPolicy = false;   // implicit: the thermal clip vetoes (Lane E, B1)
			FireSourceAuthorityV2Result r; std::string error;
			const bool ok = a.Run(r,error);
			Check(ok && r.packets[supersaturated].condensedWaterPhaseDeltaKGPerM3 > 0.0 &&
				r.sourceDelta[(2+FireSpeciesV2Liquid)*a.cells+supersaturated] > 0.0f,
				"a supersaturated 290 K cell condenses inside the authority (ledger-validated): "+error);
			Check(ok && r.packets[misty].condensedWaterPhaseDeltaKGPerM3 < 0.0 &&
				r.packets[misty].condensedWaterPhaseDeltaKGPerM3 >= -0.5*0.01,
				"superheated 400 K mist evaporates, at most the cone's half");
			Check(ok && r.interphaseEnthalpyClipJPerM3[hot] > 0.4*heat && r.interphaseEnthalpyClipJPerM3[hot] < 0.6*heat &&
				r.interphaseMassClipKGPerM3[hot] == 0.0 && r.couplingVeto,
				"a thermal excess beyond the cone is shrunk by lambda (enthalpyClip ~ dH/2) and vetoes");
			// Liquid water is not an interphase species (§2.2.3: v in {FUEL, H2O}).
			a.inputs.interphaseDelta[10*a.cells+hot] = 0.0;
			a.inputs.interphaseDelta[(2+FireSpeciesV2Liquid)*a.cells+misty] = 1.0e-4;
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"an interphase H2O(l) increment is refused: "+error);
			a.inputs.interphaseDelta.clear();
			// Radiation through a stub solver: a small cooling, a cone-breaking cooling,
			// the solver's own retryable rejection and its coupling veto.
			FireSixFluxRadiationV2Input sweep;
			a.inputs.radiation = &sweep;
			double cooling = -1.0; bool askRetry = false, veto = false;
			a.inputs.radiationSolver = [&]( const FireSixFluxRadiationV2Input& in,
				FireSixFluxRadiationV2Result& out, std::string* ) {
				const std::size_t n = in.dims[0]*in.dims[1]*in.dims[2];
				const bool filled = in.eulerAbsorptionPerM && in.eulerAbsorptionPerM->size() == n &&
					in.startTemperatureK && in.startTemperatureK->size() == n && in.cellEnthalpy;
				out = FireSixFluxRadiationV2Result();
				out.radiationEnthalpyDeltaJPerM3.assign(n,cooling);
				out.retryableRejection = askRetry; out.couplingVeto = veto;
				return filled;
			};
			const bool cooled = a.Run(r,error);
			Check(cooled && r.packets[0].radiativeCoolingWPerM3 == 1.0/static_cast<double>(a.request.timeStepS) &&
				r.radiationEnthalpyDeltaJPerM3[0] == -1.0 && !r.couplingVeto && PositiveZeroOnly(r),
				"a radiation increment enters the packet (ledger: -dt q_rad) and the publication: "+error);
			cooling = -1.0e9;
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection &&
				error.find("combined") != std::string::npos,
				"radiative cooling beyond the alpha_sub cone is a retryable rejection: "+error);
			cooling = -1.0; askRetry = true;
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::RetryableSubstepRejection,
				"the 6-flux solver's stiffness rejection is retryable: "+error);
			askRetry = false; veto = true;
			Check(a.Run(r,error) && r.couplingVeto, "a clipped spray-sync rate raises the coupling veto: "+error);
		}
		// alpha_sub is fixed at 0.5 by Appendix A.
		{
			Authority a;
			a.Fill(Humid(0.5,0.0));
			a.inputs.alphaSub = 0.6;
			FireSourceAuthorityV2Result r; std::string error;
			Check(!a.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"alpha_sub != 0.5 is refused");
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
			// The run's manifold must describe the case fuel's V2 record.
			Authority other;
			other.Fill(Humid(0.5,0.0));
			FireManifoldDescriptor propane;
			FireManifoldDescriptor::Build(FireSimulationMethaneRecord::PhysicalPropaneV2(),
				FireSimulationTransportRecord::ForFuel(FireSimulationMethaneRecord::PhysicalPropaneV2()),propane,&error);
			other.inputs.manifold = &propane;
			Check(!other.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
				"a propane V2 manifold on a methane case is refused: "+error);
			// fire-case-v1 names a V1 fuel record; a case naming the V2 record is refused
			// (built here only because this base's FireCase still admits one).
			Authority v2case;
			FireCase::AuthoredV1 authored;
			authored.poolDiameterM=0.03; authored.heatReleaseRateKW=0.10;
			authored.envelope={{0.0,0.0},{0.5,1.0},{1.0,1.0}};
			authored.durationS=1.0; authored.quality="draft"; authored.seed=1234;
			authored.outputFramesPerS=4.0; authored.fuelRecordId = Fuel().RecordId();
			FireCase::RecordV1 record;
			if( FireCase::BuildMethaneV1(authored,Fuel(),{Fuel().RecordId()},record,error) ) {
				v2case.request.caseRecordEnvelope = record.envelopeBytes;
				v2case.Fill(Humid(0.5,0.0));
				Check(!v2case.Run(r,error) && r.outcome == FireSourceAuthorityV2Outcome::Refused,
					"a case naming the V2 fuel record is refused: "+error);
			}
		}
	}

	// ------------------------------------------------------------------
	// 5. Condense / re-evaporate cycle up to 5000 K, through the authority
	// ------------------------------------------------------------------

	void CondenseReevaporateCycle()
	{
		// An isobaric 0D control volume (every cell of the 4^3 grid identical) heated and
		// cooled by a thermal interphase increment, its water condensing and
		// re-evaporating in the authority.  After each accepted substep the published
		// binary32 increment is applied and the state is re-expanded to p0 (the control
		// volume V scales by the volume ratio).  The First-Law ledger is the binary64
		// packets': per substep, the saturation part of the packet must move
		// H_s - L_v(T_ref) rho_l by nothing, i.e. sum_k V_k (dH_s,k - L_ref d rho_l,k) = 0
		// within 1e-12 of M = sum_k V_k (|dH_s,k| + L_ref |d rho_l,k|), the binary64 ledger
		// magnitude (J for the unit initial volume).
		const double lref = Fuel().LiquidWaterLatentHeatReferenceJPerKG();
		const double p0 = Fuel().ThermodynamicPressurePa();
		const double n = p0/(kRu*300.0);
		const double xv = PSatRef(300.0)/p0;
		FireStateV2 q = Mixture((1.0-xv)*n/AirMolarDensityPerKG(),xv*n*Weight(FireSpeciesV2H2O),0.02,0.0,300.0);
		Authority a;
		a.inputs.saturationTimeScaleS = 1.0e-9;
		a.request.timeStepS = 1.0e-3f;
		a.inputs.interphaseDelta.assign(11*a.cells,0.0);
		for( int axis=0; axis<3; ++axis ) a.inputs.cellVelocityMPerS[axis].assign(a.cells,0.0f);
		double volume = 1.0, residual = 0.0, magnitude = 0.0, maxT = 0.0, minT = 1.0e9;
		int condensations = 0, evaporations = 0, steps = 0;
		std::string error; bool ok = true;
		auto temperature = [&]( const FireStateV2& s, double& t ) {
			double ratio = 0.0;
			return InvertAcceptedConservativeStateV2(Fuel(),s.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary32,t,ratio,&error);
		};
		auto stepTo = [&]( const double target ) {
			double t = 0.0;
			if( !temperature(q,t) ) return false;
			double goal = 0.0;
			SignedSensibleEnergyV2(Fuel(),q,target,goal);
			double heat = goal-q[10];
			for( int attempt=0; attempt<30; ++attempt ) {
				a.Fill(q);
				for( std::size_t c=0; c<a.cells; ++c ) a.inputs.interphaseDelta[10*a.cells+c] = heat;
				FireSourceAuthorityV2Result r;
				if( a.Run(r,error) ) {
					const MethaneSourcePacketV2& packet = r.packets[0];
					const double d = packet.condensedWaterPhaseDeltaKGPerM3;
					if( packet.constituentDelta[FireSpeciesV2Liquid] != d ) { error = "packet liquid != d"; return false; }
					residual += volume*(packet.sensibleEnergyDeltaJPerM3-lref*packet.constituentDelta[FireSpeciesV2Liquid]);
					magnitude += volume*(std::fabs(packet.sensibleEnergyDeltaJPerM3)+
						lref*std::fabs(packet.constituentDelta[FireSpeciesV2Liquid]));
					if( d > 0.0 ) ++condensations;
					if( d < 0.0 ) ++evaporations;
					for( std::size_t k=0; k<11; ++k )
						q[k] = static_cast<double>(static_cast<float>(q[k])+r.sourceDelta[k*a.cells]);
					double ratio = 0.0;
					if( !temperature(q,t) || !VolumeRatioV2(Fuel(),q,t,ratio,&error) ) return false;
					for( double& v : q ) v /= ratio;
					volume *= ratio;
					maxT = std::max(maxT,t); minT = std::min(minT,t);
					++steps;
					return true;
				}
				if( r.outcome != FireSourceAuthorityV2Outcome::RetryableSubstepRejection ) return false;
				heat *= 0.5;
			}
			error = "no accepted substep: "+error;
			return false;
		};
		double t = 300.0;
		for( int k=0; k<60 && ok && t < 4980.0; ++k ) { ok = stepTo(std::min(4990.0,1.4*t)); if( ok ) temperature(q,t); }
		for( int k=0; k<80 && ok && t > 253.0; ++k ) { ok = stepTo(std::max(252.0,0.8*t)); if( ok ) temperature(q,t); }
		for( int k=0; k<20 && ok && t < 299.0; ++k ) { ok = stepTo(std::min(300.0,t+10.0)); if( ok ) temperature(q,t); }
		std::printf("Cycle: %d substeps, T in [%.3f, %.3f] K, %d condensations, %d evaporations, "
			"|residual| = %.3e of M = %.6e (relative %.3e)\n",steps,minT,maxT,condensations,evaporations,
			std::fabs(residual),magnitude,magnitude>0.0?std::fabs(residual)/magnitude:0.0);
		Check(ok, "the authority cycle runs: "+error);
		Check(maxT >= 4900.0 && minT <= 253.0 && condensations > 0 && evaporations > 0,
			"the cycle reaches ~5000 K and 252 K and both condenses and re-evaporates in the authority");
		Check(magnitude > 0.0 && std::fabs(residual) < 1.0e-12*magnitude,
			"First Law: the authority's saturation packets move H_s - L_ref rho_l by < 1e-12 M");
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

namespace {

	// ------------------------------------------------------------------
	// B2: binary32 states near the bracket ends (250 K and 5000 K)
	// ------------------------------------------------------------------

	// The float-rounded dry-air tuple at T (p0), and its exact inversion by bisection of
	// SignedSensibleEnergyV2 on [250, 5000] K (250/5000 when at or beyond an end).
	FireStateV2 Float32( FireStateV2 q )
	{
		for( double& v : q ) { const float f = static_cast<float>(v); v = f == 0.0f ? 0.0 : static_cast<double>(f); }
		return q;
	}
	double ReferenceInversion( const FireStateV2& q )
	{
		double lo = 250.0, hi = 5000.0, elo = 0.0, ehi = 0.0;
		SignedSensibleEnergyV2(Fuel(),q,lo,elo); SignedSensibleEnergyV2(Fuel(),q,hi,ehi);
		if( q[10] <= elo ) return lo;
		if( q[10] >= ehi ) return hi;
		for( int i = 0; i < 200; ++i ) {
			const double m = 0.5*(lo+hi); double em = 0.0;
			if( m == lo || m == hi ) break;
			SignedSensibleEnergyV2(Fuel(),q,m,em);
			if( em < q[10] ) lo = m; else hi = m;
		}
		return 0.5*(lo+hi);
	}

	void EndpointBinary32()
	{
		std::string error;
		// 1. The binary32 inversion across [250.0, 250.7] K and [4999.0, 4999.9] K recovers the
		// float tuple's own temperature (the old band snapped up to ~0.7 K to the ends).
		std::vector<double> temperatures;
		for( int i = 0; i <= 14; ++i ) temperatures.push_back(250.0+0.05*i);
		for( int i = 0; i <= 9; ++i ) temperatures.push_back(4999.0+0.1*i);
		double worst = 0.0; std::string worstAt;
		bool inverted = true;
		for( const double t : temperatures ) {
			const FireStateV2 q = Float32(Humid(0.0,0.0,t));
			double tk = 0.0, ratio = 0.0;
			if( !InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,FireStateProducerPrecision::Binary32,
				tk,ratio,&error) ) { inverted = false; worstAt = std::to_string(t)+": "+error; continue; }
			const double d = std::fabs(tk-ReferenceInversion(q));
			if( d > worst ) { worst = d; worstAt = std::to_string(t); }
		}
		std::printf("binary32 end-band inversion: worst |T32 - T_ref| %.3g K (at %s)\n",worst,worstAt.c_str());
		Check(inverted && worst <= 1.0e-6,
			"binary32 inversion on [250.0, 250.7] K and [4999.0, 4999.9] K recovers the tuple's temperature: "+worstAt);

		// 2. The authority with the real 6-flux: uniform float states at 250.0-250.7 K and
		// 4999.0-4999.9 K, open sides at the gas temperature, never refuse (accepted, or a
		// retryable substep rejection); and a state inside the inversion's roundoff band
		// below H(250 K) (T* = 250 K, H*_s < H(250 K)) is handed to the 6-flux as its end state.
		auto runRadiation = [&]( const FireStateV2& q, const double ambient, FireSourceAuthorityV2Result& r ) {
			Authority a;
			a.Fill(q);
			FireSixFluxRadiationV2Input sweep;
			sweep.ambientTemperatureK = ambient;
			for( unsigned int side = 0u; side < 6u; ++side ) sweep.wallTemperatureK[side] = ambient;
			a.inputs.radiation = &sweep;
			a.inputs.radiationSolver = nullptr;
			std::string e;
			const bool ok = a.Run(r,e);
			return ok ? std::string() : e;
		};
		bool neverRefused = true, accepted250 = false; std::string refusal;
		for( const double t : {250.0,250.25,250.5,250.7,4999.0,4999.5,4999.9} ) {
			FireSourceAuthorityV2Result r;
			const std::string e = runRadiation(Float32(Humid(0.0,0.0,t)),t,r);
			if( r.outcome == FireSourceAuthorityV2Outcome::Refused ) { neverRefused = false; refusal += std::to_string(t)+": "+e+"; "; }
			if( t == 250.25 && r.outcome == FireSourceAuthorityV2Outcome::Accepted ) accepted250 = true;
		}
		Check(neverRefused && accepted250,
			"the authority with the real 6-flux never refuses binary32 states near 250 K and 5000 K (250.25 K accepted): "+
			refusal);
		{
			FireStateV2 q = Float32(Humid(0.0,0.0,250.0));
			double h250 = 0.0; SignedSensibleEnergyV2(Fuel(),q,250.0,h250);
			// 100 J/m3 below H(250 K): inside the binary32 inversion's ~1e3 J/m3 band.
			q[10] = static_cast<double>(static_cast<float>(h250-100.0));
			double tk = 0.0, ratio = 0.0;
			const bool band = InvertAcceptedConservativeStateV2(Fuel(),q.data(),11,250.0,5000.0,
				FireStateProducerPrecision::Binary32,tk,ratio,&error) && tk == 250.0 && q[10] < h250;
			FireSourceAuthorityV2Result r;
			const std::string e = runRadiation(q,250.0,r);
			Check(band && r.outcome != FireSourceAuthorityV2Outcome::Refused,
				"a state in the binary32 roundoff band below H(250 K) is handed to the 6-flux as its end state: "+e);
		}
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
	CupBurner();
	AuthorityGates();
	CondenseReevaporateCycle();
	OpacityClamp();
	EndpointBinary32();
	if( failures ) {
		std::printf("FireV2ThermochemistryTest: %d failure(s)\n",failures);
		return 1;
	}
	std::printf("FireV2ThermochemistryTest: all checks passed\n");
	return 0;
}
