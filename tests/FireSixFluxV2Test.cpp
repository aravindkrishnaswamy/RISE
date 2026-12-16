//////////////////////////////////////////////////////////////////////
//
//  FireSixFluxV2Test.cpp - Phase 3 V2 6-flux radiation and V2 bed gates
//  (Appendix A §4.2.2, §4.4.2; Phase 3a Lane B)
//
//  Every check compares against a reference that does not come from the
//  code under test:
//    - escape moments psi_0, psi_1 against long-double closed forms;
//    - isothermal cavities (any wall emissivity, open, periodic, with spray)
//      against the Second-Law equilibrium G = 4 sigma T^4 and zero exchange;
//    - closed reflective and fully periodic boxes against the First Law
//      (sum of gas enthalpy change + served spray power = 0);
//    - periodic columns with tau_c in [0, 10] against a long-double direct
//      solve of the cyclic face-flux system;
//    - the 2500 K / 251 K cryogenic-spray interface against the bracket,
//      the cell energy budget and the spray-sync fixed point;
//    - emission monotonicity, 1-vs-4 worker bit identity, the retryable
//      rejection and the spray-sync veto/carry;
//    - the bed: Second-Law equilibrium at 300 K and 373.15 K, the bed's
//      enthalpy and mass ledgers from the record functions, non-negative
//      outgassing, rho_inj from the ideal-gas closed form, and the quenched
//      cryogenic conductive bed with the host clamp.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireSixFluxRadiationV2.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::FireSim;

namespace
{
	int failures = 0;
	constexpr double kSigma = 5.670374419e-8;

	void Check( const bool condition, const std::string& message )
	{
		if( !condition ) {
			std::printf("FAIL: %s\n", message.c_str());
			++failures;
		}
	}

	std::string Num( const double v )
	{
		char b[64];
		std::snprintf(b, sizeof(b), "%.17g", v);
		return b;
	}

	double Rel( const double a, const double b )
	{
		const double s = std::max(std::fabs(a), std::fabs(b));
		return s == 0.0 ? 0.0 : std::fabs(a - b) / s;
	}

	// A deterministic pseudo-random sequence in [0, 1).
	struct Lcg
	{
		unsigned long long s = 88172645463325252ull;
		double Next() { s = s * 6364136223846793005ull + 1442695040888963407ull; return double(s >> 11) * (1.0 / 9007199254740992.0); }
	};

	// A test gas: H(T) = C (T - 300) + D (T - 300)^2 per cell, increasing on [250, 5000].
	struct Case
	{
		std::size_t nx = 1u, ny = 1u, nz = 1u;
		std::vector<double> kE, kS, eS, served, tStar, hStar, capacity, curvature;
		FireSixFluxRadiationV2Input input;

		std::size_t N() const { return nx * ny * nz; }
		double H( const std::size_t c, const double t ) const
		{
			const double x = t - 300.0;
			return capacity[c] * x + curvature[c] * x * x;
		}
		void Resize( const std::size_t inNx, const std::size_t inNy, const std::size_t inNz )
		{
			nx = inNx; ny = inNy; nz = inNz;
			kE.assign(N(), 0.0); kS.assign(N(), 0.0); eS.assign(N(), 0.0); served.assign(N(), 0.0);
			tStar.assign(N(), 300.0); hStar.assign(N(), 0.0);
			capacity.assign(N(), 1200.0); curvature.assign(N(), 0.05);
		}
		void Finish()
		{
			for( std::size_t c = 0u; c < N(); ++c ) hStar[c] = H(c, tStar[c]);
			input.dims = {{nx, ny, nz}};
			input.eulerAbsorptionPerM = &kE;
			input.sprayAbsorptionPerM = &kS;
			input.sprayRadEmitWPerM3 = &eS;
			input.sprayRadNetRateWPerM3 = &served;
			input.startTemperatureK = &tStar;
			input.startSensibleEnthalpyJPerM3 = &hStar;
			if( input.cellWidthM == 0.0 ) input.cellWidthM = 0.1;
			if( input.timeStepS == 0.0 ) input.timeStepS = 1e-3;
			input.acceptedTemperatureMinK = 250.0;
			input.acceptedTemperatureMaxK = 5000.0;
			input.cellEnthalpy = [this]( const std::size_t c, const double t, double& h ) {
				h = H(c, t);
				return true;
			};
		}
	};

	bool Solve( const Case& k, FireSixFluxRadiationV2Result& r, const std::string& what )
	{
		std::string error;
		const bool ok = SolveFireSixFluxRadiationV2(k.input, r, &error);
		Check(ok, what + ": solve failed: " + error);
		return ok;
	}

	void AllSides( Case& k, const FireSixFluxBoundaryV2 b, const double eps, const double tw )
	{
		for( unsigned int s = 0u; s < 6u; ++s ) {
			k.input.boundary[s] = b;
			k.input.wallEmissivity[s] = eps;
			k.input.wallTemperatureK[s] = tw;
		}
	}

	// First Law: sum_c dH_c V + dt sum_c served_c V + sum carryOut V - sum carryIn V = dt * inflow.
	double FirstLawDefect( const Case& k, const FireSixFluxRadiationV2Result& r, double inflowW, double& scale )
	{
		const double v = k.input.cellWidthM * k.input.cellWidthM * k.input.cellWidthM;
		const double dt = k.input.timeStepS;
		double sum = 0.0;
		scale = 0.0;
		for( std::size_t c = 0u; c < k.N(); ++c ) {
			const double carryIn = k.input.radSyncCarryInJPerM3 ? (*k.input.radSyncCarryInJPerM3)[c] : 0.0;
			sum += r.radiationEnthalpyDeltaJPerM3[c] * v + dt * k.served[c] * v + r.radSyncCarryJPerM3[c] * v - carryIn * v;
			scale += dt * v * (r.eulerEmissionWPerM3[c] + k.eS[c] + std::fabs(k.served[c]) +
				(k.kE[c] + k.kS[c]) * r.incidentRadiationWPerM2[c]);
		}
		scale += dt * std::fabs(inflowW);
		return sum - dt * inflowW;
	}

	// ------------------------------------------------------------------
	void EscapeMoments()
	{
		Check(FireSixFluxPsi0(0.0) == 1.0 && FireSixFluxPsi1(0.0) == 0.5, "psi_0(0) = 1, psi_1(0) = 1/2");
		Check(std::isnan(FireSixFluxPsi0(-1.0)) && std::isnan(FireSixFluxPsi1(-1.0)), "negative tau is NaN");
		double worst0 = 0.0, worst1 = 0.0;
		for( double tau = 1e-12; tau <= 40.0; tau *= 1.37 ) {
			const long double t = tau;
			long double ref0, ref1;
			if( t < 1e-2L ) {
				// Long-double series (independent of the code's guard points).
				long double term = 1.0L, s0 = 0.0L, s1 = 0.0L;
				for( int n = 0; n < 30; ++n ) {
					s0 += term / (n + 1);              // (-t)^n/(n+1)!: term holds (-t)^n/n!
					s1 += term / ((n + 1) * (n + 2));  // (-t)^n/(n+2)!
					term *= -t / (n + 1);
				}
				ref0 = s0; ref1 = s1;
			} else {
				ref0 = -std::expm1(-t) / t;
				ref1 = (1.0L - ref0) / t;
			}
			worst0 = std::max(worst0, Rel(FireSixFluxPsi0(tau), double(ref0)));
			worst1 = std::max(worst1, Rel(FireSixFluxPsi1(tau), double(ref1)));
		}
		Check(worst0 < 4e-15, "psi_0 matches the long-double closed form over [1e-12, 40]: " + Num(worst0));
		Check(worst1 < 1e-13, "psi_1 matches the long-double closed form over [1e-12, 40]: " + Num(worst1));
	}

	// ------------------------------------------------------------------
	void IsothermalCavities()
	{
		const double T = 1200.0;
		const double G0 = 4.0 * kSigma * T * T * T * T;
		struct Variant { const char* name; FireSixFluxBoundaryV2 b; double eps; bool spray; };
		const Variant variants[] = {
			{"reflective walls (eps 0)", FireSixFluxBoundaryV2::Wall, 0.0, false},
			{"grey walls (eps 0.3)", FireSixFluxBoundaryV2::Wall, 0.3, true},
			{"black walls (eps 1)", FireSixFluxBoundaryV2::Wall, 1.0, false},
			{"open at T_amb = T", FireSixFluxBoundaryV2::Open, 1.0, true},
			{"periodic", FireSixFluxBoundaryV2::Periodic, 0.0, true},
		};
		for( const Variant& v : variants ) {
			Case k;
			k.Resize(5u, 4u, 3u);
			Lcg rng;
			for( std::size_t c = 0u; c < k.N(); ++c ) {
				k.tStar[c] = T;
				k.kE[c] = 0.01 + 8.0 * rng.Next();
				if( v.spray && (c % 3u) == 0u ) {
					k.kS[c] = 2.0 * rng.Next();
					k.eS[c] = 4.0 * k.kS[c] * kSigma * T * T * T * T;   // spray at T
				}
				k.capacity[c] = 500.0 + 2000.0 * rng.Next();
			}
			AllSides(k, v.b, v.eps, T);
			k.input.ambientTemperatureK = T;
			k.input.timeStepS = 0.01;
			k.Finish();
			// Served spray net rate at equilibrium: kappa_s G - e_s = 0.
			FireSixFluxRadiationV2Result r;
			if( !Solve(k, r, std::string("isothermal ") + v.name) ) continue;
			Check(!r.retryableRejection, std::string("isothermal ") + v.name + ": accepted (" + r.rejectionReason + ")");
			if( r.retryableRejection ) continue;
			double worstG = 0.0, worstH = 0.0, worstT = 0.0, worstQ = 0.0;
			for( std::size_t c = 0u; c < k.N(); ++c ) {
				worstG = std::max(worstG, Rel(r.incidentRadiationWPerM2[c], G0));
				worstH = std::max(worstH, std::fabs(r.radiationEnthalpyDeltaJPerM3[c]) /
					(k.input.timeStepS * 4.0 * k.kE[c] * kSigma * T * T * T * T));
				worstT = std::max(worstT, std::fabs(r.radiationTemperatureK[c] - T) / T);
				worstQ = std::max(worstQ, std::fabs(r.spraySyncRateWPerM3[c]) / G0 / std::max(k.kS[c], 1.0));
			}
			Check(worstG < 1e-13, std::string("isothermal ") + v.name + ": G = 4 sigma T^4: " + Num(worstG));
			Check(worstH < 1e-12, std::string("isothermal ") + v.name + ": zero net exchange: " + Num(worstH));
			Check(worstT < 1e-13, std::string("isothermal ") + v.name + ": T_rad = T: " + Num(worstT));
			Check(worstQ < 1e-13 && !r.couplingVeto, std::string("isothermal ") + v.name + ": zero spray sync: " + Num(worstQ));
			
		}
	}

	// ------------------------------------------------------------------
	void ClosedAndPeriodicFirstLaw()
	{
		for( int periodic = 0; periodic < 2; ++periodic ) {
			Case k;
			k.Resize(6u, 5u, 4u);
			Lcg rng;
			for( std::size_t c = 0u; c < k.N(); ++c ) {
				k.tStar[c] = 300.0 + 1700.0 * rng.Next();
				k.kE[c] = (c % 7u == 3u) ? 0.0 : 0.05 + 4.0 * rng.Next();
				if( c % 4u == 1u ) {
					k.kS[c] = 3.0 * rng.Next();
					const double ts = 280.0 + 100.0 * rng.Next();
					k.eS[c] = 4.0 * k.kS[c] * kSigma * ts * ts * ts * ts;
					k.served[c] = 1000.0 * (rng.Next() - 0.3);   // a stale served rate
				}
			}
			AllSides(k, periodic ? FireSixFluxBoundaryV2::Periodic : FireSixFluxBoundaryV2::Wall, 0.0, 1000.0);
			k.input.timeStepS = 2e-3;
			k.input.staggeredPolicy = true;
			k.Finish();
			FireSixFluxRadiationV2Result r;
			const std::string name = periodic ? "fully periodic box" : "closed reflective box";
			if( !Solve(k, r, name) || r.retryableRejection ) {
				Check(false, name + ": rejected: " + r.rejectionReason);
				continue;
			}
			// The physical reference: nothing enters or leaves a reflective or periodic box.
			double scale = 0.0;
			const double defect = FirstLawDefect(k, r, 0.0, scale);
			Check(std::fabs(defect) <= 1e-12 * scale,
				name + ": First Law (gas + served spray + carry = 0): " + Num(defect) + " of " + Num(scale));
			double gross = 0.0, inflow = 0.0;
			for( const double w : r.boundaryNetInflowW ) inflow += std::fabs(w);
			for( std::size_t c = 0u; c < k.N(); ++c ) gross += r.eulerEmissionWPerM3[c] + k.eS[c];
			gross *= std::pow(k.input.cellWidthM, 3);
			Check(inflow <= 1e-13 * gross, name + ": no boundary exchange: " + Num(inflow));
			Check(r.sweeps >= 2u, name + ": a non-trivial solve (" + std::to_string(r.sweeps) + " sweeps)");
		}
	}

	// ------------------------------------------------------------------
	// Long-double direct solve of a periodic column: F_{i+1} = t_i F_i + s_i, F_N = F_0.
	void PeriodicColumnReference( const std::vector<double>& tau, const std::vector<double>& source,
		std::vector<long double>& faceFlux )
	{
		const std::size_t n = tau.size();
		// Dense Gaussian elimination on the n x n cyclic system (a different method
		// from the code's open pass + Delta_per division).
		std::vector<long double> a(n * n, 0.0L), b(n, 0.0L);
		for( std::size_t i = 0u; i < n; ++i ) {
			const std::size_t next = (i + 1u) % n;
			a[next * n + next] += 1.0L;
			a[next * n + i] -= std::exp(-(long double)tau[i]);
			b[next] += source[i];
		}
		for( std::size_t col = 0u; col < n; ++col ) {
			std::size_t piv = col;
			for( std::size_t r = col + 1u; r < n; ++r ) if( std::fabs(a[r * n + col]) > std::fabs(a[piv * n + col]) ) piv = r;
			for( std::size_t j = 0u; j < n; ++j ) std::swap(a[col * n + j], a[piv * n + j]);
			std::swap(b[col], b[piv]);
			for( std::size_t r = col + 1u; r < n; ++r ) {
				const long double f = a[r * n + col] / a[col * n + col];
				for( std::size_t j = col; j < n; ++j ) a[r * n + j] -= f * a[col * n + j];
				b[r] -= f * b[col];
			}
		}
		faceFlux.assign(n, 0.0L);
		for( std::size_t r = n; r > 0u; --r ) {
			long double s = b[r - 1u];
			for( std::size_t j = r; j < n; ++j ) s -= a[(r - 1u) * n + j] * faceFlux[j];
			faceFlux[r - 1u] = s / a[(r - 1u) * n + (r - 1u)];
		}
	}

	void PeriodicColumns()
	{
		// Spray-only columns (kappa_E = 0): G is pure transport of the fixed spray
		// emission, so it is compared with the direct solve cell by cell.
		const double taus[] = {0.0, 1e-9, 1e-4, 0.03, 0.5, 2.0, 10.0};
		Case k;
		const std::size_t n = 7u;
		k.Resize(n, 1u, 1u);
		const double dx = 0.1;
		for( std::size_t i = 0u; i < n; ++i ) {
			k.kS[i] = taus[i] / dx;
			const double ts = 400.0 + 250.0 * double(i);
			k.eS[i] = 4.0 * k.kS[i] * kSigma * ts * ts * ts * ts;
			k.tStar[i] = 600.0;
		}
		AllSides(k, FireSixFluxBoundaryV2::Periodic, 0.0, 0.0);
		k.input.cellWidthM = dx;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "periodic tau column") || r.retryableRejection ) { Check(false, "periodic tau column rejected"); return; }
		std::vector<double> tau(n), src(n);
		for( std::size_t i = 0u; i < n; ++i ) {
			tau[i] = taus[i];
			src[i] = dx * FireSixFluxPsi0(taus[i]) * k.eS[i] / 6.0;   // per-direction escape (model definition)
		}
		std::vector<long double> plus, minus;
		PeriodicColumnReference(tau, src, plus);
		std::vector<double> rt(tau.rbegin(), tau.rend()), rs(src.rbegin(), src.rend());
		PeriodicColumnReference(rt, rs, minus);
		// The y and z columns are single periodic cells: F = s / (1 - e^-tau) (or the
		// transparent-cell fallback, which carries no energy).
		double worst = 0.0;
		for( std::size_t i = 0u; i < n; ++i ) {
			const long double fp = plus[i], fm = minus[n - 1u - i];
			long double single;
			const long double dper = -std::expm1(-(long double)tau[i]);
			single = dper > 1e-300L ? src[i] / dper : (2.0L / 3.0L) * kSigma * std::pow(600.0L, 4);
			const long double g = FireSixFluxPsi0(tau[i]) * (fp + fm + 4.0L * single) + dx * FireSixFluxPsi1(tau[i]) * k.eS[i];
			worst = std::max(worst, Rel(r.incidentRadiationWPerM2[i], double(g)));
		}
		Check(worst < 1e-12, "periodic column, tau_c in [0, 10]: G matches the cyclic direct solve: " + Num(worst));
		// No leak: everything the spray emits is absorbed in the column.
		double net = 0.0, gross = 0.0;
		for( std::size_t i = 0u; i < n; ++i ) {
			net += k.kS[i] * r.incidentRadiationWPerM2[i] - k.eS[i];
			gross += k.eS[i];
		}
		Check(std::fabs(net) <= 1e-13 * gross, "periodic column: zero leak: " + Num(net) + " of " + Num(gross));
		// A fully transparent periodic column exchanges nothing.
		Case t;
		t.Resize(4u, 1u, 1u);
		for( std::size_t i = 0u; i < 4u; ++i ) t.tStar[i] = 300.0 + 100.0 * i;
		AllSides(t, FireSixFluxBoundaryV2::Periodic, 0.0, 0.0);
		t.Finish();
		FireSixFluxRadiationV2Result rt0;
		if( Solve(t, rt0, "transparent periodic column") ) {
			bool zero = !rt0.retryableRejection;
			for( std::size_t i = 0u; zero && i < 4u; ++i ) zero = rt0.radiationEnthalpyDeltaJPerM3[i] == 0.0;
			Check(zero, "transparent periodic column: no exchange");
		}
	}

	// ------------------------------------------------------------------
	void CryogenicSprayInterface()
	{
		// Cell 0: gas at 251 K holding a cryogenic 251 K spray; cell 1: 2500 K gas.
		Case k;
		k.Resize(2u, 1u, 1u);
		k.tStar = {251.0, 2500.0};
		k.kE = {0.5, 2.0};
		k.kS = {20.0, 0.0};
		const double ts = 251.0;
		k.eS = {4.0 * 20.0 * kSigma * ts * ts * ts * ts, 0.0};
		k.capacity = {1200.0, 300.0};
		k.input.boundary = {{FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Wall,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic}};
		k.input.wallEmissivity = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
		k.input.timeStepS = 1e-3;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "cryogenic interface") || r.retryableRejection ) {
			Check(false, "cryogenic interface rejected: " + r.rejectionReason);
			return;
		}
		Check(r.radiationTemperatureK[0] >= 250.0 && r.radiationTemperatureK[1] >= 250.0,
			"cryogenic interface: T_0^rad >= 250 K: " + Num(r.radiationTemperatureK[0]));
		// Zero phantom emission: each cell emits what its own state supports, and
		// no cell gives away energy it does not have above H(250 K).
		for( std::size_t c = 0u; c < 2u; ++c ) {
			const double tr = r.radiationTemperatureK[c];
			const double own = 4.0 * k.kE[c] * kSigma * tr * tr * tr * tr;
			Check(r.eulerEmissionWPerM3[c] <= own * (1.0 + 1e-15),
				"cryogenic interface: cell " + std::to_string(c) + " emission bounded by its own temperature");
			Check(k.hStar[c] + r.radiationEnthalpyDeltaJPerM3[c] >= k.H(c, 250.0),
				"cryogenic interface: cell " + std::to_string(c) + " stays above H(250 K)");
		}
		Check(r.eulerEmissionWPerM3[0] < 4.0 * k.kE[0] * kSigma * std::pow(400.0, 4),
			"cryogenic interface: the cold cell does not radiate like its 2500 K neighbour");
		// First Law of the reflective pair (independent reference: 0).
		double scale = 0.0;
		const double defect = FirstLawDefect(k, r, 0.0, scale);
		Check(std::fabs(defect) <= 1e-12 * scale, "cryogenic interface: First Law: " + Num(defect));
		// The spray-sync fixed point: serve kappa_s G - e_s from the converged G.
		Case k2 = k;
		k2.served = {k.kS[0] * r.incidentRadiationWPerM2[0] - k.eS[0], 0.0};
		k2.Finish();
		FireSixFluxRadiationV2Result r2;
		if( Solve(k2, r2, "cryogenic interface at the fixed point") && !r2.retryableRejection ) {
			Check(r2.spraySyncRateWPerM3[0] == 0.0 && r2.spraySyncRateWPerM3[1] == 0.0 &&
				r2.spraySyncClipWPerM3[0] == 0.0 && !r2.couplingVeto,
				"cryogenic interface: delta q_spray-sync = 0 at the fixed point: " + Num(r2.spraySyncRateWPerM3[0]));
			Check(r2.incidentRadiationWPerM2 == r.incidentRadiationWPerM2, "cryogenic interface: G does not depend on the served rate");
		}
		Check(r.spraySyncRateWPerM3[0] != 0.0, "cryogenic interface: a stale (zero) served rate leaves a sync residual");
	}

	// A cryogenic-spray cell facing a 3 K open sky: the gas would radiate itself
	// below T_min,adm; it must stop at 250 K and emit only what it holds.
	void CryogenicFloor()
	{
		Case k;
		k.Resize(1u, 1u, 1u);
		k.tStar = {250.5};
		k.kE = {8.0};
		k.kS = {0.1};
		k.eS = {4.0 * 0.1 * kSigma * std::pow(251.0, 4)};
		k.capacity = {2.0};
		k.curvature = {0.0};
		k.input.boundary = {{FireSixFluxBoundaryV2::Open, FireSixFluxBoundaryV2::Wall,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic}};
		k.input.ambientTemperatureK = 3.0;
		k.input.timeStepS = 0.05;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "cryogenic floor") || r.retryableRejection ) {
			Check(false, "cryogenic floor rejected: " + r.rejectionReason);
			return;
		}
		const double t0 = r.radiationTemperatureK[0];
		const double own = 4.0 * k.kE[0] * kSigma * t0 * t0 * t0 * t0;
		Check(t0 == 250.0, "cryogenic floor: T_0^rad stops at 250 K: " + Num(t0));
		Check(r.eulerEmissionWPerM3[0] <= own && r.eulerEmissionWPerM3[0] < 4.0 * k.kE[0] * kSigma * std::pow(250.5, 4),
			"cryogenic floor: energy-limited emission (no phantom emission): " + Num(r.eulerEmissionWPerM3[0]) + " vs " + Num(own));
		Check(k.hStar[0] + r.radiationEnthalpyDeltaJPerM3[0] >= k.H(0, 250.0) - 1e-12 * std::fabs(k.H(0, 250.0)),
			"cryogenic floor: the gas stays at or above H(250 K)");
	}

	// ------------------------------------------------------------------
	void SpraySyncClampVetoAndCarry()
	{
		// A cell with a tiny heat capacity cannot absorb the sync residual: clipped.
		Case k;
		k.Resize(3u, 1u, 1u);
		k.tStar = {900.0, 260.0, 900.0};
		k.kE = {1.0, 0.2, 1.0};
		k.kS = {0.0, 5.0, 0.0};
		k.eS = {0.0, 4.0 * 5.0 * kSigma * std::pow(260.0, 4), 0.0};
		k.capacity = {1000.0, 1e-3, 1000.0};
		k.curvature = {0.05, 0.0, 0.05};
		k.served = {0.0, 5e5, 0.0};   // the spray claims far more than G supplies
		AllSides(k, FireSixFluxBoundaryV2::Wall, 0.0, 300.0);
		k.input.timeStepS = 1e-3;
		k.Finish();
		FireSixFluxRadiationV2Result implicitR;
		if( !Solve(k, implicitR, "sync clamp (implicit)") || implicitR.retryableRejection ) { Check(false, "sync clamp rejected"); return; }
		Check(implicitR.couplingVeto && implicitR.spraySyncClipWPerM3[1] != 0.0 && !implicitR.retryableRejection,
			"spray-sync clamp: implicit policy raises the coupling veto (not a rejection)");
		Check(k.hStar[1] + implicitR.radiationEnthalpyDeltaJPerM3[1] >= k.H(1, 250.0) * (1.0 + 1e-12) - 1e-9,
			"spray-sync clamp: the gas cell stays at or above H(T_min,adm)");
		Case s = k;
		s.input.staggeredPolicy = true;
		s.Finish();
		FireSixFluxRadiationV2Result staggered;
		if( Solve(s, staggered, "sync clamp (staggered)") && !staggered.retryableRejection ) {
			Check(!staggered.couplingVeto && staggered.radSyncCarryJPerM3[1] == s.input.timeStepS * staggered.spraySyncClipWPerM3[1] &&
				staggered.radSyncCarryJPerM3[1] != 0.0,
				"spray-sync clamp: staggered policy carries dt * clip in radSyncCarry, no veto");
			double scale = 0.0;
			const double defect = FirstLawDefect(s, staggered, 0.0, scale);
			Check(std::fabs(defect) <= 1e-12 * scale, "spray-sync carry: First Law with the carry: " + Num(defect));
			// The carry drains next substep (fed back with a matching served rate).
			Case d = s;
			std::vector<double> carry = staggered.radSyncCarryJPerM3;
			d.served = {0.0, s.kS[1] * staggered.incidentRadiationWPerM2[1] - s.eS[1], 0.0};
			d.input.radSyncCarryInJPerM3 = &carry;
			d.capacity = {1000.0, 1000.0, 1000.0};
			d.Finish();
			FireSixFluxRadiationV2Result drained;
			if( Solve(d, drained, "sync carry drain") && !drained.retryableRejection ) {
				const double defect2 = FirstLawDefect(d, drained, 0.0, scale);
				Check(std::fabs(defect2) <= 1e-12 * scale && drained.radSyncCarryJPerM3[1] == 0.0,
					"spray-sync carry: drained into a cell with headroom, First Law holds: " + Num(defect2));
			}
		}
	}

	// ------------------------------------------------------------------
	Case NonIsothermalOpenBox( const double dt )
	{
		Case k;
		k.Resize(6u, 4u, 5u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) {
			k.tStar[c] = 300.0 + 2200.0 * rng.Next();
			k.kE[c] = 0.1 + 6.0 * rng.Next();
			k.capacity[c] = 150.0 + 300.0 * rng.Next();
			if( c % 5u == 2u ) {
				k.kS[c] = 4.0 * rng.Next();
				const double ts = 260.0 + 50.0 * rng.Next();
				k.eS[c] = 4.0 * k.kS[c] * kSigma * ts * ts * ts * ts;
			}
		}
		k.input.boundary = {{FireSixFluxBoundaryV2::Open, FireSixFluxBoundaryV2::Wall,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Open}};
		k.input.wallEmissivity = {{0.0, 0.6, 0.0, 0.0, 0.9, 0.0}};
		k.input.wallTemperatureK = {{0.0, 700.0, 0.0, 0.0, 320.0, 0.0}};
		k.input.ambientTemperatureK = 290.0;
		k.input.timeStepS = dt;
		return k;   // the caller calls Finish() on its own copy (Finish binds pointers)
	}

	void MonotonicityAndRejection()
	{
		Case k = NonIsothermalOpenBox(0.02);
		k.Finish();
		std::vector<std::vector<double>> history;
		k.input.sweepObserver = [&history]( unsigned int, const std::vector<double>& e ) { history.push_back(e); };
		FireSixFluxRadiationV2Result r;
		if( Solve(k, r, "monotone open box") ) {
			Check(!r.retryableRejection, "monotone open box accepted: " + r.rejectionReason);
			std::printf("info: monotone open box: %u sweeps\n", r.sweeps);
			Check(history.size() == r.sweeps + 1u && r.sweeps >= 3u,
				"monotone open box: a multi-sweep solve (" + std::to_string(r.sweeps) + " sweeps)");
			bool monotone = true;
			std::size_t where = 0u, step = 0u;
			for( std::size_t s = 1u; s < history.size(); ++s )
				for( std::size_t c = 0u; c < k.N(); ++c )
					if( history[s][c] < history[s - 1u][c] && monotone ) { monotone = false; where = c; step = s; }
			Check(monotone, "e^(k) >= e^(k-1) in binary64 (first violation at sweep " + std::to_string(step) +
				", cell " + std::to_string(where) + ")");
			// The open box's First Law with its open/grey sides.  The side inflows are
			// the code's, and per column the cell exchanges telescope into exactly
			// those end fluxes, so this checks the cell-vs-boundary bookkeeping, not
			// the physics (the dense solves below check the end fluxes themselves).
			double scale = 0.0;
			const double inflow = r.boundaryNetInflowW[0] + r.boundaryNetInflowW[1] + r.boundaryNetInflowW[2] +
				r.boundaryNetInflowW[3] + r.boundaryNetInflowW[4] + r.boundaryNetInflowW[5];
			const double defect = FirstLawDefect(k, r, inflow, scale);
			Check(std::fabs(defect) <= 1e-12 * scale, "open box: cells + sides balance: " + Num(defect));
		}

		// Retryable rejection: M_max = 1 cannot converge the stiff box.
		Case one = NonIsothermalOpenBox(0.02);
		one.Finish();
		one.input.maximumSweeps = 1u;
		FireSixFluxRadiationV2Result rOne;
		if( Solve(one, rOne, "M_max = 1") )
			Check(rOne.retryableRejection && !rOne.couplingVeto && rOne.incidentRadiationWPerM2.empty(),
				"not converged within M_max: retryable rejection, no veto, nothing published (" + rOne.rejectionReason + ")");
		// Cone breach: radiative cooling of a hot cell beyond its alpha_sub headroom
		// rejects; halving trialStep (the driver's response) clears it.
		Case cone = NonIsothermalOpenBox(0.02);
		cone.Finish();
		std::vector<double> headroom(cone.N(), 50.0);
		cone.input.coneLowerHeadroomJPerM3 = &headroom;
		double dt = 0.02;
		unsigned int halvings = 0u;
		bool firstRejected = false;
		for( ;; ) {
			cone.input.timeStepS = dt;
			FireSixFluxRadiationV2Result rc;
			if( !Solve(cone, rc, "cone halving") ) break;
			if( halvings == 0u ) {
				firstRejected = rc.retryableRejection;
				Check(rc.retryableRejection && !rc.couplingVeto, "cone breach: retryable rejection without a veto");
			}
			if( !rc.retryableRejection ) {
				bool inside = true;
				for( std::size_t c = 0u; c < cone.N(); ++c ) inside = inside && rc.radiationEnthalpyDeltaJPerM3[c] >= -headroom[c] - 1e-9;
				Check(inside, "cone breach: the accepted halved substep respects the headroom");
				break;
			}
			dt *= 0.5;
			if( ++halvings > 40u ) { Check(false, "cone breach: halving never clears the rejection"); break; }
		}
		std::printf("info: cone breach cleared after %u halvings\n", halvings);
		Check(firstRejected && halvings >= 1u, "cone breach: halving trialStep " + std::to_string(halvings) + "x clears it");
	}

	// ------------------------------------------------------------------
	struct BedCase
	{
		FireCharBedState state;
		FireBedDepositionInput deposition;
		std::vector<double> gasT, gasRho;
		FireCharBedV2StepInput input;
		void Make( const std::size_t nx, const std::size_t ny, const double dx, const FireCharBedConfig& cfg,
			const double tGas, const double rhoGas, const double dt )
		{
			state.Reset(nx, ny, dx, cfg);
			gasT.assign(nx * ny, tGas);
			gasRho.assign(nx * ny, rhoGas);
			const FireSimulationMethaneRecord& rec = FireSimulationMethaneRecord::PhysicalMethaneV2();
			input.state = &state;
			input.deposition = &deposition;
			input.gasTemperatureK = &gasT;
			input.gasDensityKGPerM3 = &gasRho;
			input.timeStepS = dt;
			input.acceptedTemperatureMinK = 250.0;
			input.acceptedTemperatureMaxK = 5000.0;
			input.record = &rec;
		}
	};

	// Bed ledger: H''(next) - H''(start) = dt (q_rad - conduction + q_dep - vapour out - reaction).
	void CheckBedLedger( const BedCase& b, const std::size_t face, const FireCharBedV2ColumnResult& c, const std::string& name )
	{
		const double dt = b.input.timeStepS;
		const Simulation::CharBed::CellState& s = b.state.cells[face];
		const double t = c.temperatureK;
		const double qDep = b.deposition.active ? b.deposition.enthalpyRateWPerM2[face] : 0.0;
		const FireSimulationMethaneRecord& rec = *b.input.record;
		const double vap = c.waterMassFluxKGPerM2S * FireCharBedV2VapourEnthalpyJPerKG(true, t, rec) +
			c.fuelMassFluxKGPerM2S * FireCharBedV2VapourEnthalpyJPerKG(false, t, rec);
		const double rhs = dt * (c.netRadiationWPerM2 - c.conductionWPerM2 + qDep - vap - c.pyrolysisReactionWPerM2);
		const double lhs = FireCharBedV2EnthalpyJPerM2(c.next, rec) - FireCharBedV2EnthalpyJPerM2(s, rec);
		const double scale = std::fabs(FireCharBedV2EnthalpyJPerM2(s, rec)) + std::fabs(FireCharBedV2EnthalpyJPerM2(c.next, rec)) +
			dt * (std::fabs(c.netRadiationWPerM2) + std::fabs(c.conductionWPerM2) + std::fabs(qDep) + std::fabs(vap));
		Check(std::fabs(lhs - rhs) <= 1e-13 * scale, name + ": bed enthalpy ledger closes: " + Num(lhs - rhs) + " of " + Num(scale));
		// The published conduction is h (T_bed - T_g) up to the root's round-off (the
		// residual fold must not hide a wrong rate).
		// Round-off of the root: one binary64 step of T times an upper bound on the
		// bed heat capacity (char cp < 2500 J/(kg K) on the bed domain), over dt.
		const double conv = b.state.convectionWPerM2K * (t - b.gasT[face]);
		const double rootRoundoff = 64.0 * 2.220446049250313e-16 * t *
			(2500.0 * s.charMassKGPerM2 + 4180.0 * s.waterMassKGPerM2 + 2240.0 * s.fuelMassKGPerM2) / dt;
		Check(std::fabs(c.conductionWPerM2 - conv) <= rootRoundoff +
			1e-12 * (std::fabs(conv) + std::fabs(c.netRadiationWPerM2) + std::fabs(vap) + std::fabs(qDep)),
			name + ": conduction = h (T_bed - T_g): " + Num(c.conductionWPerM2) + " vs " + Num(conv));
		// Mass ledgers and non-negative outgassing.
		const double depW = b.deposition.active ? b.deposition.waterMassRateKGPerM2S[face] : 0.0;
		const double depF = b.deposition.active ? b.deposition.fuelMassRateKGPerM2S[face] : 0.0;
		Check(c.waterMassFluxKGPerM2S >= 0.0 && c.fuelMassFluxKGPerM2S >= 0.0 &&
			c.waterMassFluxKGPerM2S <= s.waterMassKGPerM2 / dt + depW && c.fuelMassFluxKGPerM2S <= s.fuelMassKGPerM2 / dt + depF,
			name + ": outgassing within [0, m''/dt + m''_dep]");
		Check(std::fabs(c.next.waterMassKGPerM2 - (s.waterMassKGPerM2 + dt * depW - dt * c.waterMassFluxKGPerM2S)) <= 1e-14 * (s.waterMassKGPerM2 + dt * depW + 1e-300) &&
			std::fabs(c.next.fuelMassKGPerM2 - (s.fuelMassKGPerM2 + dt * depF - dt * c.fuelMassFluxKGPerM2S)) <= 1e-14 * (s.fuelMassKGPerM2 + dt * depF + 1e-300),
			name + ": bed mass ledger closes");
		// q_bed,tot splits exactly into q_conv + q_bed,vap, and q_bed,tot is what the bed gives up.
		Check(Rel(c.totalEnergyFluxWPerM2, c.conductionWPerM2 + vap) < 1e-15 + 1e-12 * (std::fabs(c.conductionWPerM2) + std::fabs(vap)) / std::max(1e-300, std::fabs(c.totalEnergyFluxWPerM2)) &&
			std::fabs(c.conductiveFluxWPerM2 + c.vapourEnthalpyFluxWPerM2 + c.fuelRecordMismatchWPerM2 - c.totalEnergyFluxWPerM2) <=
				1e-12 * (std::fabs(c.totalEnergyFluxWPerM2) + std::fabs(c.vapourEnthalpyFluxWPerM2) + std::fabs(c.fuelRecordMismatchWPerM2)),
			name + ": q_bed,tot = conduction + vapour out = q_conv + q_bed,vap + fuel mismatch");
		// Water is V2-record thermo on both sides: above 250 K the conductive flux is
		// the conduction exactly (no water anchor artefact in q_conv).
		if( t >= 250.0 )
			Check(std::fabs(c.conductiveFluxWPerM2 - c.conductionWPerM2) <= 1e-12 * (std::fabs(c.conductionWPerM2) + std::fabs(vap)) + 1e-12,
				name + ": q_conv = conduction (no record artefact): " + Num(c.conductiveFluxWPerM2 - c.conductionWPerM2));
		// The heptane-proxy vs V2 fuel-species mismatch, bounded (and only with outgassing fuel).
		Check(std::fabs(c.fuelRecordMismatchWPerM2) <= 1.0e5 * c.fuelMassFluxKGPerM2S,
			name + ": fuel record mismatch within 100 kJ/kg of j_f: " + Num(c.fuelRecordMismatchWPerM2));
	}

	// An isothermal column at T over a bed at T: the 6-flux closure must give q_rad_net = 0.
	void BedSecondLaw( const double T, const double water )
	{
		const std::string name = "bed Second-Law equilibrium at " + Num(T) + " K";
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true;
		cfg.initialTemperatureK = T;
		cfg.initialCharKGPerM2 = 3.0;
		cfg.initialWaterKGPerM2 = water;
		cfg.emissivity = 0.85;
		cfg.convectionWPerM2K = 20.0;
		b.Make(3u, 2u, 0.1, cfg, T, 1.0, 0.05);
		Case k;
		k.Resize(3u, 2u, 4u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) { k.tStar[c] = T; k.kE[c] = 0.2 + 3.0 * rng.Next(); }
		k.input.boundary = {{FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Wall,
			FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Open}};
		k.input.wallEmissivity = {{0.0, 0.0, 0.4, 0.0, 0.0, 0.0}};
		k.input.wallTemperatureK = {{0.0, 0.0, T, 0.0, 0.0, 0.0}};
		k.input.ambientTemperatureK = T;
		k.input.bed = &b.input;
		k.input.timeStepS = 0.05;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, name) || r.retryableRejection ) { Check(false, name + ": rejected: " + r.rejectionReason); return; }
		const double black = (2.0 / 3.0) * kSigma * T * T * T * T;
		double worstQ = 0.0, worstT = 0.0, worstEvap = 0.0, worstG = 0.0;
		for( const auto& c : r.bedColumns ) {
			worstQ = std::max(worstQ, std::fabs(c.netRadiationWPerM2) / (cfg.emissivity * black));
			worstT = std::max(worstT, std::fabs(c.temperatureK - T) / T);
			worstEvap = std::max(worstEvap, c.waterMassFluxKGPerM2S + c.fuelMassFluxKGPerM2S);
		}
		for( std::size_t c = 0u; c < k.N(); ++c ) worstG = std::max(worstG, Rel(r.incidentRadiationWPerM2[c], 4.0 * kSigma * T * T * T * T));
		Check(worstQ < 1e-12, name + ": q_rad_net(T_bed) = 0: " + Num(worstQ));
		Check(worstT < 1e-14, name + ": T_bed^{m+1} = T: " + Num(worstT));
		Check(worstEvap < 1e-15, name + ": no net outgassing: " + Num(worstEvap));
		Check(worstG < 1e-13, name + ": G = 4 sigma T^4 over the bed: " + Num(worstG));
		for( std::size_t f = 0u; f < r.bedColumns.size(); ++f ) CheckBedLedger(b, f, r.bedColumns[f], name);
	}

	// A closed reflective box over a hot wet bed: the gas, the served spray and the bed
	// exchange radiation only among themselves (First Law), and the bed ledger closes.
	void BedFirstLawAndLedger()
	{
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true;
		cfg.initialTemperatureK = 360.0;
		cfg.initialCharKGPerM2 = 2.0;
		cfg.initialWaterKGPerM2 = 0.05;
		cfg.initialFuelKGPerM2 = 0.02;
		cfg.emissivity = 0.9;
		cfg.convectionWPerM2K = 40.0;
		b.Make(4u, 3u, 0.1, cfg, 1400.0, 0.25, 0.5);
		b.deposition.nx = 4u; b.deposition.ny = 3u; b.deposition.cellWidthM = 0.1; b.deposition.active = true;
		b.deposition.waterMassRateKGPerM2S.assign(12u, 0.01);
		b.deposition.fuelMassRateKGPerM2S.assign(12u, 0.0);
		b.deposition.enthalpyRateWPerM2.assign(12u, 0.01 * -2.4e6);
		b.deposition.waterMassRateKGPerM2S[5] = 0.0;
		b.input.pyrolysisExcessJPerKG = 1.0e5;
		Case k;
		k.Resize(4u, 3u, 5u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) {
			k.tStar[c] = 1400.0 + 400.0 * rng.Next();
			k.kE[c] = 0.5 + 2.0 * rng.Next();
		}
		AllSides(k, FireSixFluxBoundaryV2::Wall, 0.0, 300.0);
		k.input.bed = &b.input;
		k.input.timeStepS = 0.5;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "bed First Law") || r.retryableRejection ) { Check(false, "bed First Law rejected: " + r.rejectionReason); return; }
		const double area = k.input.cellWidthM * k.input.cellWidthM;
		double bedPower = 0.0;
		bool boiled = false;
		for( std::size_t f = 0u; f < r.bedColumns.size(); ++f ) {
			bedPower += r.bedColumns[f].netRadiationWPerM2 * area;
			boiled = boiled || r.bedColumns[f].waterMassFluxKGPerM2S > 0.0 || r.bedColumns[f].fuelMassFluxKGPerM2S > 0.0;
			CheckBedLedger(b, f, r.bedColumns[f], "bed face " + std::to_string(f));
		}
		std::printf("info: bed First Law: %u sweeps, face 0 T_bed %.6f K, m_w %.3e, j_f %.3e\n", r.sweeps,
			r.bedColumns[0].temperatureK, r.bedColumns[0].waterMassFluxKGPerM2S, r.bedColumns[0].fuelMassFluxKGPerM2S);
		Check(boiled, "bed First Law: the hot gas drives outgassing (a non-trivial ledger)");
		double scale = 0.0;
		const double defect = FirstLawDefect(k, r, -bedPower, scale);
		Check(std::fabs(defect) <= 1e-12 * scale, "closed reflective box over a bed: gas + bed radiative First Law: " + Num(defect));
		Check(Rel(r.boundaryNetInflowW[4], -bedPower) < 1e-12,
			"bed exchange: the floor's (F_in - F_out) is exactly minus the bed's q_rad_net: " + Num(r.boundaryNetInflowW[4]) + " vs " + Num(-bedPower));
		// The packed inlet: a mass-injecting face is masked and carries q_bed,tot.
		std::vector<FireCharBedV2Face> faces;
		std::vector<FireCharBedV2InletFace> inlet;
		std::string error;
		Check(PackFireCharBedV2Faces(r.bedColumns, faces, &error) && PackFireCharBedV2InletFaces(r.bedColumns, inlet, &error),
			"bed pack: " + error);
		bool packOk = faces.size() == r.bedColumns.size();
		for( std::size_t f = 0u; packOk && f < faces.size(); ++f ) {
			const auto& c = r.bedColumns[f];
			const bool mask = float(c.waterMassFluxKGPerM2S) > 0.0f || float(c.fuelMassFluxKGPerM2S) > 0.0f;
			packOk = faces[f].bottomInletMask == (mask ? 1.0f : 0.0f) && inlet[f].bottomInletMask == faces[f].bottomInletMask &&
				faces[f].wallThermalFluxWPerM2 == float(c.totalEnergyFluxWPerM2) &&
				inlet[f].massFluxKGPerM2S == (mask ? float(c.waterMassFluxKGPerM2S + c.fuelMassFluxKGPerM2S) : 0.0f) &&
				inlet[f].injectionDensityKGPerM3 > 0.0f;
			// rho_inj from the ideal-gas closed form at T_inj,eff.
			if( mask ) {
				const double wmix = (c.waterMassFluxKGPerM2S + c.fuelMassFluxKGPerM2S) /
					(c.fuelMassFluxKGPerM2S / 16.04246 + c.waterMassFluxKGPerM2S / 18.01528);
				const double rho = 101325.0 * wmix / (8314.462618 * std::max(c.temperatureK, 250.0));
				packOk = packOk && Rel(c.injectionDensityKGPerM3, rho) < 1e-6;
			}
		}
		Check(packOk, "bed pack: masks, q_bed,tot words and the ideal-gas rho_inj on every face");
	}

	void InjectionDensityClosedForm()
	{
		// Pure water vapour at 373.15 K, 1 atm (hand value 0.588356 kg/m^3).
		double rho = 0.0;
		std::string error;
		Check(FireCharBedV2InjectionDensityKGPerM3(0.0, 0.2, 373.15, 16.04246, 18.01528, 101325.0, 1.0, rho, &error) &&
			std::fabs(rho - 0.588356) < 2e-6, "rho_inj(pure steam, 373.15 K) = 0.588356: " + Num(rho) + error);
		// Equal-mass CH4/H2O at 250 K: W_mix = 2/(1/16.04246 + 1/18.01528).
		const double wmix = 2.0 / (1.0 / 16.04246 + 1.0 / 18.01528);
		const double ref = 101325.0 * wmix / (8314.46261815324 * 250.0);
		Check(FireCharBedV2InjectionDensityKGPerM3(0.1, 0.1, 250.0, 16.04246, 18.01528, 101325.0, 1.0, rho, &error) &&
			Rel(rho, ref) < 4e-16, "rho_inj(CH4+H2O, 250 K) is the ideal-gas closed form: " + Num(Rel(rho, ref)));
		// Quenched face: the cell's gas density.
		Check(FireCharBedV2InjectionDensityKGPerM3(0.0, 1e-31, 250.0, 16.04246, 18.01528, 101325.0, 1.37, rho, &error) && rho == 1.37,
			"rho_inj falls back to rho_g,0 when j_f + m_w <= 1e-30");
	}

	void QuenchedCryogenicBed()
	{
		// A dry char bed at 220 K under 260 K gas, cold open sky: no outgassing,
		// conduction from the gas into the bed, the 250 K host clamp, banking.
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true;
		cfg.initialTemperatureK = 220.0;
		cfg.initialCharKGPerM2 = 1.0;
		cfg.emissivity = 0.7;
		cfg.convectionWPerM2K = 30.0;
		b.Make(2u, 2u, 0.1, cfg, 260.0, 1.3, 0.2);
		Case k;
		k.Resize(2u, 2u, 3u);
		for( std::size_t c = 0u; c < k.N(); ++c ) { k.tStar[c] = 260.0; k.kE[c] = 0.05; }
		k.input.boundary = {{FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Open}};
		k.input.ambientTemperatureK = 250.0;
		k.input.bed = &b.input;
		k.input.timeStepS = 0.2;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "quenched bed") || r.retryableRejection ) { Check(false, "quenched bed rejected: " + r.rejectionReason); return; }
		bool ok = true;
		for( std::size_t f = 0u; f < r.bedColumns.size(); ++f ) {
			const auto& c = r.bedColumns[f];
			ok = ok && c.waterMassFluxKGPerM2S == 0.0 && c.fuelMassFluxKGPerM2S == 0.0 &&
				c.injectionTemperatureK == 250.0 && c.injectionDensityKGPerM3 == 1.3 &&
				c.temperatureK < 250.0 && c.conductiveFluxWPerM2 < 0.0;
			CheckBedLedger(b, f, c, "quenched bed face " + std::to_string(f));
		}
		Check(ok, "quenched bed: no outgassing, T_bed < 250 K, T_inj,eff = 250 K, rho_inj = rho_g,0, gas cools into the bed");
		// The host clamp: the bed's cooling plus the interphase cooling share one lambda.
		std::vector<FireCharBedV2ColumnResult> cols = r.bedColumns;
		const double dz = 0.1, dt = 0.2;
		const double bedCooling = -dt * cols[0].conductiveFluxWPerM2 / dz;
		std::vector<double> headroom(4u, 1e9), excess(4u, 0.0);
		headroom[0] = 0.25 * bedCooling;           // face 0: bed cooling alone exceeds it
		headroom[1] = 0.5 * bedCooling; excess[1] = -0.5 * bedCooling;   // face 1: shared
		std::vector<double> banked, scale;
		std::string error;
		const std::vector<FireCharBedV2ColumnResult> before = cols;
		const FireSimulationMethaneRecord& rec = FireSimulationMethaneRecord::PhysicalMethaneV2();
		Check(ClampFireCharBedV2HostCooling(headroom, excess, dt, dz, rec, cols, banked, scale, &error), "host clamp: " + error);
		if( banked.size() == 4u ) {
			Check(Rel(scale[0], 0.25) < 1e-15 && Rel(scale[1], 0.5 / 1.5) < 4e-16 &&
				scale[2] == 1.0 && scale[3] == 1.0, "host clamp: lambda = headroom / (bed + interphase cooling)");
			Check(Rel(cols[0].conductiveFluxWPerM2, 0.25 * before[0].conductiveFluxWPerM2) < 1e-15 &&
				banked[2] == 0.0 && banked[3] == 0.0 && cols[3].next.temperatureK == before[3].next.temperatureK,
				"host clamp: q_conv scaled, unclamped faces untouched");
			for( std::size_t f = 0u; f < 2u; ++f ) {
				const double expected = dt * (cols[f].conductiveFluxWPerM2 - before[f].conductiveFluxWPerM2);
				const double dH = FireCharBedV2EnthalpyJPerM2(before[f].next, rec) - FireCharBedV2EnthalpyJPerM2(cols[f].next, rec);
				Check(banked[f] > 0.0 && Rel(banked[f], expected) < 1e-15 && std::fabs(dH - banked[f]) <= 1e-9 * banked[f] + 1e-12,
					"host clamp: face " + std::to_string(f) + " banks the throttled cooling in the bed enthalpy: " + Num(dH) + " vs " + Num(banked[f]));
				Check(Rel(cols[f].totalEnergyFluxWPerM2, before[f].totalEnergyFluxWPerM2 + banked[f] / dt) < 1e-14,
					"host clamp: face " + std::to_string(f) + " q_bed,tot follows q_conv");
			}
			std::vector<FireCharBedV2Face> faces;
			Check(PackFireCharBedV2Faces(cols, faces, &error) && faces[0].bottomInletMask == 0.0f &&
				faces[0].fuelMassFluxKGPerM2S == 0.0f && !std::signbit(faces[0].fuelMassFluxKGPerM2S) &&
				faces[0].wallThermalFluxWPerM2 == float(cols[0].totalEnergyFluxWPerM2),
				"quenched face packs as a conductive wall (mask 0, +0.0f mass words, q_thermal)");
		}
	}

	// ------------------------------------------------------------------
	void WorkerBitIdentity()
	{
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true;
		cfg.initialTemperatureK = 350.0;
		cfg.initialCharKGPerM2 = 2.0;
		cfg.initialWaterKGPerM2 = 0.3;
		b.Make(9u, 7u, 0.1, cfg, 900.0, 0.4, 0.01);
		Case k;
		k.Resize(9u, 7u, 6u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) {
			k.tStar[c] = 300.0 + 1500.0 * rng.Next();
			k.kE[c] = 0.1 + 5.0 * rng.Next();
			if( c % 3u == 0u ) { k.kS[c] = rng.Next(); k.eS[c] = 4.0 * k.kS[c] * kSigma * std::pow(280.0, 4); k.served[c] = 10.0 * rng.Next(); }
		}
		k.input.boundary = {{FireSixFluxBoundaryV2::Open, FireSixFluxBoundaryV2::Wall,
			FireSixFluxBoundaryV2::Periodic, FireSixFluxBoundaryV2::Periodic,
			FireSixFluxBoundaryV2::Wall, FireSixFluxBoundaryV2::Open}};
		k.input.wallEmissivity = {{0.0, 0.5, 0.0, 0.0, 0.0, 0.0}};
		k.input.wallTemperatureK = {{0.0, 600.0, 0.0, 0.0, 0.0, 0.0}};
		k.input.ambientTemperatureK = 300.0;
		k.input.bed = &b.input;
		k.input.timeStepS = 0.01;
		k.input.staggeredPolicy = true;
		k.Finish();
		FireSixFluxRadiationV2Result one, four;
		k.input.workerCount = 1u;
		const bool a = Solve(k, one, "1 worker");
		k.input.workerCount = 4u;
		const bool c = Solve(k, four, "4 workers");
		if( !a || !c ) return;
		Check(!one.retryableRejection && one.sweeps >= 2u, "bit identity case: accepted multi-sweep solve (" + one.rejectionReason + ")");
		const auto same = []( const std::vector<double>& x, const std::vector<double>& y ) {
			return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(double)) == 0);
		};
		bool bed = one.bedColumns.size() == four.bedColumns.size();
		for( std::size_t f = 0u; bed && f < one.bedColumns.size(); ++f )
			bed = std::memcmp(&one.bedColumns[f].temperatureK, &four.bedColumns[f].temperatureK, sizeof(double)) == 0 &&
				one.bedColumns[f].totalEnergyFluxWPerM2 == four.bedColumns[f].totalEnergyFluxWPerM2 &&
				one.bedColumns[f].waterMassFluxKGPerM2S == four.bedColumns[f].waterMassFluxKGPerM2S;
		Check(one.sweeps == four.sweeps && same(one.radiationEnthalpyDeltaJPerM3, four.radiationEnthalpyDeltaJPerM3) &&
			same(one.incidentRadiationWPerM2, four.incidentRadiationWPerM2) && same(one.eulerEmissionWPerM3, four.eulerEmissionWPerM3) &&
			same(one.spraySyncRateWPerM3, four.spraySyncRateWPerM3) && same(one.radSyncCarryJPerM3, four.radSyncCarryJPerM3) &&
			std::memcmp(one.boundaryNetInflowW.data(), four.boundaryNetInflowW.data(), sizeof(one.boundaryNetInflowW)) == 0 && bed,
			"1-vs-4 workers: bit-identical publication, bed and boundary exchange");
	}


	// ------------------------------------------------------------------
	// Review item 1: the stop rule continues past the 1e-3 criterion; acceptance
	// must be evaluated on the published iterate, whatever sweep it is.
	bool MonotoneHistory( const std::vector<std::vector<double>>& history, std::string& where )
	{
		for( std::size_t s = 1u; s < history.size(); ++s )
			for( std::size_t c = 0u; c < history[s].size(); ++c )
				if( history[s][c] < history[s - 1u][c] ) {
					where = "sweep " + std::to_string(s) + ", cell " + std::to_string(c);
					return false;
				}
		return true;
	}

	void StopRuleConsistency()
	{
		Case k = NonIsothermalOpenBox(0.02);
		k.Finish();
		std::vector<double> last;
		k.input.sweepObserver = [&last]( unsigned int, const std::vector<double>& e ) { last = e; };
		FireSixFluxRadiationV2Result full;
		if( !Solve(k, full, "stop rule (full)") || full.retryableRejection ) { Check(false, "stop rule: full solve rejected"); return; }
		std::printf("info: stop rule: criterion met at sweep %u, %u sweeps used\n", full.sweepsToCriterion, full.sweeps);
		Check(full.sweepsToCriterion >= 1u && full.sweepsToCriterion <= full.sweeps && full.convergenceMeasure <= 1e-3,
			"stop rule: the 1e-3 criterion holds on the published iterate and is reported");
		Check(last == full.eulerEmissionWPerM3, "stop rule: the published emission is the last sweep's");
		const auto consistent = [&]( const Case& kc, const FireSixFluxRadiationV2Result& r, const std::string& name ) {
			bool ok = true;
			for( std::size_t c = 0u; c < kc.N(); ++c ) {
				const double h = kc.hStar[c] + r.radiationEnthalpyDeltaJPerM3[c];
				ok = ok && h < kc.H(c, 5000.0) && h >= kc.H(c, 250.0);
			}
			double scale = 0.0, inflow = 0.0;
			for( const double w : r.boundaryNetInflowW ) inflow += w;
			const double defect = FirstLawDefect(kc, r, inflow, scale);
			Check(ok && std::fabs(defect) <= 1e-12 * scale && r.convergenceMeasure <= 1e-3,
				name + ": accepted publication satisfies the acceptance checks and the cell/side balance");
		};
		consistent(k, full, "stop rule (full)");
		// Stopping exactly at the criterion is also an accepted, consistent publication.
		Case atCriterion = k;
		atCriterion.Finish();
		atCriterion.input.sweepObserver = nullptr;
		atCriterion.input.maximumSweeps = full.sweepsToCriterion;
		FireSixFluxRadiationV2Result early;
		if( Solve(atCriterion, early, "stop rule (M_max = criterion)") ) {
			Check(!early.retryableRejection && early.sweeps == full.sweepsToCriterion,
				"stop rule: M_max = sweepsToCriterion is accepted at that sweep");
			if( !early.retryableRejection ) consistent(atCriterion, early, "stop rule (M_max = criterion)");
		}
		if( full.sweepsToCriterion > 1u ) {
			Case before = k;
			before.Finish();
			before.input.sweepObserver = nullptr;
			before.input.maximumSweeps = full.sweepsToCriterion - 1u;
			FireSixFluxRadiationV2Result r;
			if( Solve(before, r, "stop rule (M_max < criterion)") )
				Check(r.retryableRejection, "stop rule: one sweep short of the criterion is rejected");
		}
		// The cone is checked on the published iterate: a headroom just inside the
		// published cooling accepts, one ulp-scale tighter rejects.
		std::size_t coolest = 0u;
		for( std::size_t c = 0u; c < k.N(); ++c )
			if( full.radiationEnthalpyDeltaJPerM3[c] < full.radiationEnthalpyDeltaJPerM3[coolest] ) coolest = c;
		const double cooling = -full.radiationEnthalpyDeltaJPerM3[coolest];
		for( int tighter = 0; tighter < 2; ++tighter ) {
			Case cone = k;
			cone.Finish();
			cone.input.sweepObserver = nullptr;
			std::vector<double> headroom(cone.N(), 1e30);
			headroom[coolest] = tighter ? cooling * (1.0 - 1e-9) : cooling * (1.0 + 1e-9);
			cone.input.coneLowerHeadroomJPerM3 = &headroom;
			FireSixFluxRadiationV2Result r;
			if( Solve(cone, r, "stop rule cone") )
				Check(r.retryableRejection == (tighter == 1),
					std::string("stop rule: cone headroom ") + (tighter ? "below" : "above") +
					" the published cooling " + (tighter ? "rejects" : "accepts"));
		}
	}

	// Review item 4: monotonicity of long transparent columns and of a stiff box.
	void MonotonicityLongAndStiff()
	{
		for( int periodic = 0; periodic < 2; ++periodic ) {
			Case k;
			k.Resize(64u, 1u, 1u);
			Lcg rng;
			for( std::size_t c = 0u; c < k.N(); ++c ) {
				k.tStar[c] = 300.0 + 1700.0 * rng.Next();
				k.kE[c] = 0.001 + 0.05 * rng.Next();
				k.capacity[c] = 200.0;
			}
			AllSides(k, periodic ? FireSixFluxBoundaryV2::Periodic : FireSixFluxBoundaryV2::Wall, 0.0, 300.0);
			k.input.timeStepS = 0.5;
			k.Finish();
			std::vector<std::vector<double>> history;
			k.input.sweepObserver = [&history]( unsigned int, const std::vector<double>& e ) { history.push_back(e); };
			FireSixFluxRadiationV2Result r;
			const std::string name = periodic ? "64-cell periodic column" : "64-cell reflective column";
			if( !Solve(k, r, name) ) continue;
			std::string where;
			Check(history.size() >= 3u && MonotoneHistory(history, where),
				name + ": e^(k) >= e^(k-1) in binary64 over " + std::to_string(history.size() - 1u) + " sweeps " + where);
		}
		// An isothermal 64-cell nearly transparent reflective column: the seed
		// starts at the exact answer, so only the margin keeps e^(1) >= e^(0)
		// against the column's accumulated transport round-off.
		for( int variant = 0; variant < 3; ++variant ) {
			Case k;
			k.Resize(64u, 1u, 1u);
			Lcg rng;
			for( std::size_t c = 0u; c < k.N(); ++c ) {
				k.tStar[c] = 1234.5;
				k.kE[c] = (variant == 0 ? 1e-4 : variant == 1 ? 0.03 : 3.0) * (0.5 + rng.Next());
			}
			AllSides(k, FireSixFluxBoundaryV2::Wall, 0.0, 1234.5);
			k.input.boundary[0] = k.input.boundary[1] = FireSixFluxBoundaryV2::Wall;
			k.input.wallEmissivity[1] = 0.7;
			k.input.timeStepS = 10.0;
			k.Finish();
			std::vector<std::vector<double>> history;
			k.input.sweepObserver = [&history]( unsigned int, const std::vector<double>& e ) { history.push_back(e); };
			FireSixFluxRadiationV2Result r;
			if( !Solve(k, r, "isothermal 64-cell column") ) continue;
			std::string where;
			Check(history.size() >= 2u && MonotoneHistory(history, where),
				"isothermal 64-cell column (variant " + std::to_string(variant) + "): e^(1) >= e^(0) in binary64 " + where);
		}
		Case stiff = NonIsothermalOpenBox(1.0);
		stiff.Finish();
		std::vector<std::vector<double>> history;
		stiff.input.sweepObserver = [&history]( unsigned int, const std::vector<double>& e ) { history.push_back(e); };
		FireSixFluxRadiationV2Result r;
		if( Solve(stiff, r, "stiff box") ) {
			std::string where;
			Check(history.size() >= 3u && MonotoneHistory(history, where),
				"stiff box (dt = 1 s): e^(k) >= e^(k-1) in binary64 over " + std::to_string(history.size() - 1u) + " sweeps " + where);
		}
	}

	// Review item 7: a long-double dense solve of a non-periodic column with both
	// closures (grey wall, Open or bed) for given emissions.
	void DenseColumnReference( const std::vector<double>& tau, const std::vector<double>& source,
		const long double rho0, const long double b0, const long double rho1, const long double b1,
		std::vector<long double>& plus, std::vector<long double>& minus )
	{
		const std::size_t n = tau.size(), m = 2u * (n + 1u);
		std::vector<long double> a(m * m, 0.0L), rhs(m, 0.0L);
		const auto P = [&]( std::size_t i ) { return i; };            // F+ at face i
		const auto M = [&]( std::size_t i ) { return n + 1u + i; };   // F- at face i
		std::size_t row = 0u;
		a[row * m + P(0)] = 1.0L; a[row * m + M(0)] = -rho0; rhs[row++] = b0;
		a[row * m + M(n)] = 1.0L; a[row * m + P(n)] = -rho1; rhs[row++] = b1;
		for( std::size_t i = 0u; i < n; ++i ) {
			const long double t = std::exp(-(long double)tau[i]);
			a[row * m + P(i + 1u)] = 1.0L; a[row * m + P(i)] = -t; rhs[row++] = source[i];
			a[row * m + M(i)] = 1.0L; a[row * m + M(i + 1u)] = -t; rhs[row++] = source[i];
		}
		for( std::size_t col = 0u; col < m; ++col ) {
			std::size_t piv = col;
			for( std::size_t r = col + 1u; r < m; ++r ) if( std::fabs(a[r * m + col]) > std::fabs(a[piv * m + col]) ) piv = r;
			for( std::size_t j = 0u; j < m; ++j ) std::swap(a[col * m + j], a[piv * m + j]);
			std::swap(rhs[col], rhs[piv]);
			for( std::size_t r = col + 1u; r < m; ++r ) {
				const long double fct = a[r * m + col] / a[col * m + col];
				if( fct == 0.0L ) continue;
				for( std::size_t j = col; j < m; ++j ) a[r * m + j] -= fct * a[col * m + j];
				rhs[r] -= fct * rhs[col];
			}
		}
		std::vector<long double> x(m, 0.0L);
		for( std::size_t r = m; r > 0u; --r ) {
			long double sum = rhs[r - 1u];
			for( std::size_t j = r; j < m; ++j ) sum -= a[(r - 1u) * m + j] * x[j];
			x[r - 1u] = sum / a[(r - 1u) * m + (r - 1u)];
		}
		plus.assign(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(n + 1u));
		minus.assign(x.begin() + static_cast<std::ptrdiff_t>(n + 1u), x.end());
	}

	void DenseReferences()
	{
		const long double bAmb = (2.0L / 3.0L) * kSigma * std::pow(400.0L, 4);
		// (a) a grey-wall / Open x column with kappa_E > 0 at (effectively) fixed T.
		{
			Case k;
			const std::size_t n = 12u;
			k.Resize(n, 1u, 1u);
			Lcg rng;
			for( std::size_t c = 0u; c < n; ++c ) {
				k.tStar[c] = 500.0 + 1000.0 * rng.Next();
				k.kE[c] = 0.05 + 8.0 * rng.Next();
				k.capacity[c] = 1e15; k.curvature[c] = 0.0;   // frozen temperature
				if( c % 3u == 1u ) { k.kS[c] = 2.0 * rng.Next(); k.eS[c] = 4.0 * k.kS[c] * kSigma * std::pow(350.0, 4); }
			}
			AllSides(k, FireSixFluxBoundaryV2::Open, 1.0, 0.0);
			k.input.boundary[0] = FireSixFluxBoundaryV2::Wall;
			k.input.wallEmissivity[0] = 0.35;
			k.input.wallTemperatureK[0] = 900.0;
			k.input.ambientTemperatureK = 400.0;
			k.Finish();
			FireSixFluxRadiationV2Result r;
			if( Solve(k, r, "dense grey/Open column") && !r.retryableRejection ) {
				std::vector<double> tau(n), src(n);
				for( std::size_t c = 0u; c < n; ++c ) {
					tau[c] = (k.kE[c] + k.kS[c]) * k.input.cellWidthM;
					src[c] = k.input.cellWidthM * FireSixFluxPsi0(tau[c]) * (r.eulerEmissionWPerM3[c] + k.eS[c]) / 6.0;
				}
				std::vector<long double> plus, minus;
				DenseColumnReference(tau, src, 0.65L, 0.35L * (2.0L / 3.0L) * kSigma * std::pow(900.0L, 4), 0.0L, bAmb, plus, minus);
				double worst = 0.0;
				for( std::size_t c = 0u; c < n; ++c ) {
					const long double g = FireSixFluxPsi0(tau[c]) * (plus[c] + minus[c + 1u] + 4.0L * bAmb) +
						k.input.cellWidthM * FireSixFluxPsi1(tau[c]) * (r.eulerEmissionWPerM3[c] + k.eS[c]);
					worst = std::max(worst, Rel(r.incidentRadiationWPerM2[c], double(g)));
				}
				const double area = k.input.cellWidthM * k.input.cellWidthM;
				Check(worst < 1e-12, "grey-wall/Open column: G matches the long-double dense solve: " + Num(worst));
				Check(Rel(r.boundaryNetInflowW[0], double((plus[0] - minus[0]) * area)) < 1e-11 &&
					Rel(r.boundaryNetInflowW[1], double((minus[n] - plus[n]) * area)) < 1e-11,
					"grey-wall/Open column: the side exchanges match the dense solve");
				Check(Rel(r.eulerEmissionWPerM3[3], 4.0 * k.kE[3] * kSigma * std::pow(k.tStar[3], 4)) < 1e-12,
					"grey-wall/Open column: the frozen-T emission is 4 kappa sigma T*^4");
			}
		}
		// (b) the bed column closure against the dense solve at the published T_bed.
		{
			BedCase b;
			FireCharBedConfig cfg;
			cfg.enabled = true;
			cfg.initialTemperatureK = 400.0;
			cfg.initialCharKGPerM2 = 1.5;
			cfg.emissivity = 0.8;
			cfg.convectionWPerM2K = 10.0;
			b.Make(1u, 1u, 0.1, cfg, 700.0, 0.5, 0.05);
			Case k;
			const std::size_t n = 8u;
			k.Resize(1u, 1u, n);
			Lcg rng;
			for( std::size_t c = 0u; c < n; ++c ) {
				k.tStar[c] = 700.0 + 600.0 * rng.Next();
				k.kE[c] = 0.2 + 5.0 * rng.Next();
				k.capacity[c] = 1e15; k.curvature[c] = 0.0;
			}
			b.gasT[0] = k.tStar[0];
			AllSides(k, FireSixFluxBoundaryV2::Open, 1.0, 0.0);
			k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
			k.input.boundary[5] = FireSixFluxBoundaryV2::Wall;
			k.input.wallEmissivity[5] = 0.6;
			k.input.wallTemperatureK[5] = 700.0;
			k.input.ambientTemperatureK = 400.0;
			k.input.bed = &b.input;
			k.input.timeStepS = 0.05;
			k.Finish();
			FireSixFluxRadiationV2Result r;
			if( Solve(k, r, "dense bed column") && !r.retryableRejection ) {
				const double tb = r.bedColumns[0].temperatureK;
				std::vector<double> tau(n), src(n);
				for( std::size_t c = 0u; c < n; ++c ) {
					tau[c] = k.kE[c] * k.input.cellWidthM;
					src[c] = k.input.cellWidthM * FireSixFluxPsi0(tau[c]) * r.eulerEmissionWPerM3[c] / 6.0;
				}
				std::vector<long double> plus, minus;
				DenseColumnReference(tau, src, 1.0L - 0.8L, 0.8L * (2.0L / 3.0L) * kSigma * std::pow((long double)tb, 4),
					0.4L, 0.6L * (2.0L / 3.0L) * kSigma * std::pow(700.0L, 4), plus, minus);
				const long double qNet = minus[0] - plus[0];
				Check(Rel(r.bedColumns[0].netRadiationWPerM2, double(qNet)) < 1e-12,
					"bed column: q_rad_net matches the dense solve's F_-z,out - F_+z,in: " +
					Num(r.bedColumns[0].netRadiationWPerM2) + " vs " + Num(double(qNet)));
				double worst = 0.0;
				for( std::size_t c = 0u; c < n; ++c ) {
					const long double g = FireSixFluxPsi0(tau[c]) * (plus[c] + minus[c + 1u] + 4.0L * bAmb) +
						k.input.cellWidthM * FireSixFluxPsi1(tau[c]) * r.eulerEmissionWPerM3[c];
					worst = std::max(worst, Rel(r.incidentRadiationWPerM2[c], double(g)));
				}
				Check(worst < 1e-12, "bed column: G matches the dense solve: " + Num(worst));
			}
		}
	}

	// Review item 7: an isothermal cavity whose seed starts below the answer (a
	// 300 K wall of emissivity 1e-300 lowers Phi_floor but exchanges nothing).
	void IsothermalLowSeed()
	{
		const double T = 1200.0;
		Case k;
		k.Resize(5u, 4u, 3u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) { k.tStar[c] = T; k.kE[c] = 0.05 + 4.0 * rng.Next(); }
		AllSides(k, FireSixFluxBoundaryV2::Wall, 0.3, T);
		k.input.wallEmissivity[2] = 1e-300;
		k.input.wallTemperatureK[2] = 300.0;
		k.input.timeStepS = 0.01;
		k.Finish();
		FireSixFluxRadiationV2Result r;
		if( !Solve(k, r, "isothermal low seed") || r.retryableRejection ) { Check(false, "isothermal low seed rejected"); return; }
		double worstG = 0.0;
		for( std::size_t c = 0u; c < k.N(); ++c ) worstG = std::max(worstG, Rel(r.incidentRadiationWPerM2[c], 4.0 * kSigma * std::pow(T, 4)));
		Check(r.sweeps >= 3u && worstG < 1e-13,
			"isothermal cavity from a seed far below (300 K): G = 4 sigma T^4 after " + std::to_string(r.sweeps) + " sweeps: " + Num(worstG));
	}

	// Review item 6: a wet bed radiating to a 3 K sky would freeze; no ice model.
	void WetBedFreezing()
	{
		const auto run = [&]( const double dt, FireSixFluxRadiationV2Result& r, std::string& err ) {
			BedCase b;
			FireCharBedConfig cfg;
			cfg.enabled = true;
			cfg.initialTemperatureK = 290.0;
			cfg.initialCharKGPerM2 = 0.1;
			cfg.initialWaterKGPerM2 = 0.2;
			cfg.emissivity = 1.0;
			cfg.convectionWPerM2K = 0.0;
			b.Make(1u, 1u, 0.1, cfg, 250.0, 1.4, dt);
			Case k;
			k.Resize(1u, 1u, 2u);
			k.tStar = {250.0, 250.0};
			k.kE = {0.0, 0.0};
			AllSides(k, FireSixFluxBoundaryV2::Periodic, 0.0, 0.0);
			k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
			k.input.boundary[5] = FireSixFluxBoundaryV2::Open;
			k.input.ambientTemperatureK = 3.0;
			k.input.bed = &b.input;
			k.input.timeStepS = dt;
			k.Finish();
			return SolveFireSixFluxRadiationV2(k.input, r, &err);
		};
		FireSixFluxRadiationV2Result r;
		std::string err;
		const bool ok = run(150.0, r, err);
		Check(ok && r.retryableRejection && r.rejectionReason.find("273.15") != std::string::npos,
			"wet bed cooling below 273.15 K: retryable rejection (no ice model): " + r.rejectionReason + err);
		FireSixFluxRadiationV2Result small;
		Check(run(1.0, small, err) && !small.retryableRejection && small.bedColumns.size() == 1u &&
			small.bedColumns[0].temperatureK >= 273.15 && small.bedColumns[0].temperatureK < 290.0,
			"wet bed: a halved substep is accepted above 273.15 K: " + small.rejectionReason + err);
		// A wet start state below 273.15 K is invalid input (fail closed).
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true; cfg.initialTemperatureK = 260.0; cfg.initialWaterKGPerM2 = 0.1;
		b.Make(1u, 1u, 0.1, cfg, 260.0, 1.3, 1.0);
		FireCharBedV2ColumnResult c;
		bool retry = true;
		Check(!SolveFireCharBedV2Column(b.input, 0u, []( double ) { return 0.0; }, c, &err, &retry) && !retry,
			"wet bed start state below 273.15 K fails closed (not retryable)");
	}

	// S1: a hard bed failure on any face outranks a retryable one on another face, in either
	// order (a halving must never mask invalid input).  Face 0 or 1 cools a wet bed below
	// 273.15 K (retryable); the other face's floor gas lies outside the accepted bracket (invalid).
	void BedHardFailureOutranksRetry()
	{
		const auto run = [&]( const int invalidFace, FireSixFluxRadiationV2Result& r, std::string& err ) {
			BedCase b;
			FireCharBedConfig cfg;
			cfg.enabled = true;
			cfg.initialTemperatureK = 290.0;
			cfg.initialCharKGPerM2 = 0.1;
			cfg.initialWaterKGPerM2 = 0.2;
			cfg.emissivity = 1.0;
			cfg.convectionWPerM2K = 0.0;
			b.Make(2u, 1u, 0.1, cfg, 250.0, 1.4, 150.0);
			if( invalidFace >= 0 ) b.gasT[static_cast<std::size_t>(invalidFace)] = 100.0;
			Case k;
			k.Resize(2u, 1u, 2u);
			k.tStar.assign(k.N(), 250.0);
			AllSides(k, FireSixFluxBoundaryV2::Periodic, 0.0, 0.0);
			k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
			k.input.boundary[5] = FireSixFluxBoundaryV2::Open;
			k.input.ambientTemperatureK = 3.0;
			k.input.bed = &b.input;
			k.input.timeStepS = 150.0;
			k.Finish();
			err.clear();
			return SolveFireSixFluxRadiationV2(k.input, r, &err);
		};
		FireSixFluxRadiationV2Result r;
		std::string err;
		Check(run(-1, r, err) && r.retryableRejection, "two freezing faces: a retryable rejection: " + err);
		for( const int face : {1, 0} ) {
			FireSixFluxRadiationV2Result hard;
			const bool solved = run(face, hard, err);
			Check(!solved && !hard.retryableRejection && err.find("gas temperature") != std::string::npos,
				"invalid floor gas on face " + std::to_string(face) + " beside a retryable face fails closed: " + err +
				(solved ? " (returned a " + std::string(hard.retryableRejection ? "retryable rejection" : "result") + ")" : ""));
		}
	}

	// Review item 5: the bed's water thermo is the V2 record's (independent
	// evaluation from the record: h_l = h_s,H2O(l) - L_v(T_ref), h_v = h_s,H2O).
	void BedWaterThermoIsV2()
	{
		const FireSimulationMethaneRecord& rec = FireSimulationMethaneRecord::PhysicalMethaneV2();
		double worst = 0.0;
		for( const double t : {273.15, 300.0, 330.0, 373.15} ) {
			Simulation::CharBed::CellState c;
			c.charMassKGPerM2 = 0.0; c.waterMassKGPerM2 = 1.7; c.fuelMassKGPerM2 = 0.0; c.temperatureK = t;
			double hl = 0.0, hv = 0.0;
			if( !rec.SensibleEnthalpyJPerKG("H2O(l)", t, hl) || !rec.SensibleEnthalpyJPerKG("H2O", t, hv) ) { Check(false, "record"); return; }
			worst = std::max(worst, Rel(FireCharBedV2EnthalpyJPerM2(c, rec), 1.7 * (hl - rec.LiquidWaterLatentHeatReferenceJPerKG())));
			worst = std::max(worst, Rel(FireCharBedV2VapourEnthalpyJPerKG(true, t, rec), hv));
			double lv = 0.0;
			rec.LatentHeatOfVaporizationJPerKG(t, lv);
			worst = std::max(worst, Rel(FireCharBedV2VapourEnthalpyJPerKG(true, t, rec) - FireCharBedV2EnthalpyJPerM2(c, rec) / 1.7, lv));
		}
		Check(worst < 1e-14, "bed water thermo is the V2 record's (h_l, h_v, L_v): " + Num(worst));
	}

	// Review item 3 and nits: invalid input fails closed, never as a rejection.
	void BedAndRadiationInvalidInputs()
	{
		const auto bedCase = [&]( BedCase& b ) {
			FireCharBedConfig cfg;
			cfg.enabled = true; cfg.initialTemperatureK = 400.0; cfg.initialCharKGPerM2 = 1.0;
			b.Make(1u, 1u, 0.1, cfg, 600.0, 0.5, 0.05);
		};
		const auto radiation = [&]( BedCase& b, const std::function<void(Case&)>& mutate, const std::string& name ) {
			Case k;
			k.Resize(1u, 1u, 2u);
			k.tStar = {600.0, 600.0};
			k.kE = {1.0, 1.0};
			AllSides(k, FireSixFluxBoundaryV2::Periodic, 0.0, 0.0);
			k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
			k.input.boundary[5] = FireSixFluxBoundaryV2::Open;
			k.input.ambientTemperatureK = 300.0;
			k.input.bed = &b.input;
			k.input.timeStepS = 0.05;
			k.Finish();
			mutate(k);
			FireSixFluxRadiationV2Result r;
			std::string err;
			const bool ok = SolveFireSixFluxRadiationV2(k.input, r, &err);
			Check(!ok && !err.empty() && !r.retryableRejection, name + " fails closed: " + err);
		};
		{ BedCase b; bedCase(b); b.input.record = nullptr; radiation(b, []( Case& ) {}, "bed without a V2 record"); }
		{ BedCase b; bedCase(b); b.input.record = &FireSimulationMethaneRecord::PhysicalV1(); radiation(b, []( Case& ) {}, "bed with a V1 record"); }
		{ BedCase b; bedCase(b); b.input.pressurePa = 0.0; radiation(b, []( Case& ) {}, "bed with zero pressure"); }
		{ BedCase b; bedCase(b); b.input.acceptedTemperatureMinK = 260.0; radiation(b, []( Case& ) {}, "bed bracket differing from the radiation's"); }
		{ BedCase b; bedCase(b); radiation(b, []( Case& k ) { k.eS[0] = 10.0; }, "spray emission without absorption"); }
		{ BedCase b; bedCase(b); radiation(b, []( Case& k ) { k.hStar[1] += 1e-3 * (k.H(1, 5000.0) - k.H(1, 250.0)); }, "H* inconsistent with cellEnthalpy(T*)"); }
	}

	// Nit: the sync clamp respects the cone headroom.
	void SyncRespectsCone()
	{
		Case k;
		k.Resize(1u, 1u, 1u);
		const double T = 600.0;
		k.tStar = {T};
		k.kE = {0.1};
		k.kS = {1.0};
		k.eS = {4.0 * 1.0 * kSigma * std::pow(T, 4)};
		k.served = {1e5};
		AllSides(k, FireSixFluxBoundaryV2::Wall, 0.0, 0.0);
		k.input.timeStepS = 1e-3;
		k.Finish();
		std::vector<double> lower(1u, 10.0);
		k.input.coneLowerHeadroomJPerM3 = &lower;
		FireSixFluxRadiationV2Result r;
		if( Solve(k, r, "sync cone") && !r.retryableRejection )
			Check(r.radiationEnthalpyDeltaJPerM3[0] >= -10.0 && r.radiationEnthalpyDeltaJPerM3[0] < -9.999 &&
				r.couplingVeto && r.spraySyncClipWPerM3[0] < 0.0,
				"spray sync: clamped to the cone headroom (total change >= -10 J/m^3), veto raised: " +
				Num(r.radiationEnthalpyDeltaJPerM3[0]));
	}

	// Nit: 1-vs-4 bit identity on a larger grid, asserting the worker count used.
	void WorkerBitIdentityLarge()
	{
		BedCase b;
		FireCharBedConfig cfg;
		cfg.enabled = true; cfg.initialTemperatureK = 360.0; cfg.initialCharKGPerM2 = 2.0; cfg.initialWaterKGPerM2 = 0.4;
		b.Make(24u, 20u, 0.05, cfg, 1100.0, 0.3, 0.02);
		Case k;
		k.Resize(24u, 20u, 16u);
		Lcg rng;
		for( std::size_t c = 0u; c < k.N(); ++c ) {
			k.tStar[c] = 300.0 + 1600.0 * rng.Next();
			k.kE[c] = 0.1 + 4.0 * rng.Next();
		}
		for( std::size_t f = 0u; f < 24u * 20u; ++f ) b.gasT[f] = k.tStar[f];
		AllSides(k, FireSixFluxBoundaryV2::Open, 1.0, 0.0);
		k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
		k.input.ambientTemperatureK = 300.0;
		k.input.cellWidthM = 0.05;
		k.input.bed = &b.input;
		k.input.timeStepS = 0.02;
		k.Finish();
		FireSixFluxRadiationV2Result one, four;
		k.input.workerCount = 1u;
		const bool a = Solve(k, one, "large 1 worker");
		k.input.workerCount = 4u;
		const bool c = Solve(k, four, "large 4 workers");
		if( !a || !c ) return;
		const unsigned int expected = std::min(4u, FireWorkerCapacity());
		Check(one.workersUsed == 1u && four.workersUsed == expected && expected >= 2u,
			"large bit identity: workers used 1 and " + std::to_string(four.workersUsed));
		bool bed = one.bedColumns.size() == four.bedColumns.size();
		for( std::size_t f = 0u; bed && f < one.bedColumns.size(); ++f )
			bed = std::memcmp(&one.bedColumns[f], &four.bedColumns[f], sizeof(FireCharBedV2ColumnResult)) == 0;
		Check(!one.retryableRejection && one.sweeps == four.sweeps &&
			one.radiationEnthalpyDeltaJPerM3 == four.radiationEnthalpyDeltaJPerM3 &&
			one.incidentRadiationWPerM2 == four.incidentRadiationWPerM2 && one.eulerEmissionWPerM3 == four.eulerEmissionWPerM3 &&
			one.radiationTemperatureK == four.radiationTemperatureK && bed,
			"large (24x20x16 + bed) 1-vs-4 workers: bit-identical publication and bed (" + one.rejectionReason + ")");
	}

	// A 32^3 synthetic plume for cost measurement (informational timing) and a
	// First-Law check at scale.
	void Synthetic32Cubed()
	{
		Case k;
		const std::size_t n = 32u;
		k.Resize(n, n, n);
		Lcg rng;
		for( std::size_t z = 0u; z < n; ++z ) for( std::size_t y = 0u; y < n; ++y ) for( std::size_t x = 0u; x < n; ++x ) {
			const std::size_t c = (z * n + y) * n + x;
			const double r2 = (double(x) - 15.5) * (double(x) - 15.5) + (double(y) - 15.5) * (double(y) - 15.5);
			k.tStar[c] = 300.0 + 1500.0 * std::exp(-r2 / 40.0) * (1.0 - double(z) / 48.0) + 20.0 * rng.Next();
			k.kE[c] = 0.2 + 2.0 * std::exp(-r2 / 60.0);
			k.capacity[c] = 400.0 + 800.0 * rng.Next();
		}
		AllSides(k, FireSixFluxBoundaryV2::Open, 1.0, 300.0);
		k.input.boundary[4] = FireSixFluxBoundaryV2::Wall;
		k.input.wallEmissivity[4] = 0.9;
		k.input.wallTemperatureK[4] = 300.0;
		k.input.ambientTemperatureK = 300.0;
		k.input.cellWidthM = 0.05;
		k.input.timeStepS = 5e-3;
		k.input.workerCount = 4u;
		k.Finish();
		std::atomic<unsigned long long> calls(0u);
		const Case* kp = &k;
		k.input.cellEnthalpy = [kp, &calls]( const std::size_t c, const double t, double& h ) {
			calls.fetch_add(1u, std::memory_order_relaxed);
			h = kp->H(c, t);
			return true;
		};
		FireSixFluxRadiationV2Result r;
		const auto t0 = std::chrono::steady_clock::now();
		const bool ok = Solve(k, r, "32^3 plume");
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		if( !ok ) return;
		std::printf("info: 32^3 plume: %u sweeps, %.3f s (4 workers), %.1f cellEnthalpy calls per cell update\n",
			r.sweeps, seconds, double(calls.load()) / (3.0 * double(r.sweeps) * double(k.N())));
		Check(!r.retryableRejection, "32^3 plume accepted: " + r.rejectionReason);
		if( r.retryableRejection ) return;
		double scale = 0.0, inflow = 0.0;
		for( const double w : r.boundaryNetInflowW ) inflow += w;
		const double defect = FirstLawDefect(k, r, inflow, scale);
		Check(std::fabs(defect) <= 1e-12 * scale, "32^3 plume: cells + sides balance: " + Num(defect));
	}

	void InvalidInputsFailClosed()
	{
		Case k;
		k.Resize(2u, 1u, 1u);
		k.Finish();
		k.input.boundary[0] = FireSixFluxBoundaryV2::Periodic;   // one-sided periodic
		FireSixFluxRadiationV2Result r;
		std::string error;
		Check(!SolveFireSixFluxRadiationV2(k.input, r, &error) && !error.empty(), "one-sided periodic axis fails closed");
		Case m;
		m.Resize(2u, 1u, 1u);
		m.tStar[0] = 240.0;
		m.Finish();
		Check(!SolveFireSixFluxRadiationV2(m.input, r, &error), "a start temperature below T_min,adm fails closed");
	}
}

namespace
{
	// B2: the start-state handoff of binary32 states near the bracket ends, with the real V2
	// record's enthalpy.  A float-rounded dry-air cell at T in [250.0, 250.7] K or
	// [4999.0, 4999.9] K inverts (binary32) to T* with H*_s = cellEnthalpy(T*) inside the 6-flux's
	// 1e-8 contract, so the solve proceeds (the old inversion band snapped these to 250 / 5000 K
	// and the solve failed hard).  A state the inversion accepts in its roundoff band below
	// H(250 K) is outside the contract as is (hard failure) and solves once handed over at the
	// end state H(250 K), as the source authority hands it.
	void EndpointHandoff()
	{
		const FireSimulationMethaneRecord& fuel=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const double p0=fuel.ThermodynamicPressurePa();
		auto tuple=[&](const double t){
			FireStateV2 q{};
			const std::vector<double>& ambient=fuel.AmbientMassFractions();
			const std::vector<std::string>& order=fuel.SpeciesOrder();
			double invW=0.0;
			for(std::size_t s=0u;s<6u;++s){
				const FireThermochemistrySpecies* sp=fuel.FindSpecies(order[s].c_str());
				invW+=ambient[s]/sp->molecularWeightKGPerKMol;
			}
			const double rho=p0/(8314.46261815324*t*invW);
			for(std::size_t s=0u;s<8u;++s)q[2u+s]=rho*ambient[s];
			double h=0.0;SignedSensibleEnergyV2(fuel,q,t,h);q[10]=h;
			for(double& v:q){const float f=static_cast<float>(v);v=f==0.0f?0.0:static_cast<double>(f);}
			return q;
		};
		auto solve=[&](const FireStateV2& q,const double tStar,const double hStar,const double ambient,std::string& error){
			std::vector<double> kE(1u,0.5),t(1u,tStar),h(1u,hStar);
			FireSixFluxRadiationV2Input in;
			in.dims={{1u,1u,1u}};in.cellWidthM=0.05;in.timeStepS=1.0e-4;
			in.ambientTemperatureK=ambient;in.acceptedTemperatureMinK=250.0;in.acceptedTemperatureMaxK=5000.0;
			for(unsigned int side=0u;side<6u;++side)in.wallTemperatureK[side]=ambient;
			in.eulerAbsorptionPerM=&kE;in.startTemperatureK=&t;in.startSensibleEnthalpyJPerM3=&h;
			in.cellEnthalpy=[&](const std::size_t,const double temperature,double& enthalpy){
				return SignedSensibleEnergyV2(fuel,q,temperature,enthalpy,0);};
			FireSixFluxRadiationV2Result r;
			return SolveFireSixFluxRadiationV2(in,r,&error);
		};
		bool all=true;std::string failures;
		std::vector<double> temperatures;
		for(int i=0;i<=14;++i)temperatures.push_back(250.0+0.05*i);
		for(int i=0;i<=9;++i)temperatures.push_back(4999.0+0.1*i);
		for(const double t:temperatures){
			const FireStateV2 q=tuple(t);
			double tk=0.0,ratio=0.0;std::string error;
			if(!InvertAcceptedConservativeStateV2(fuel,q.data(),11u,250.0,5000.0,FireStateProducerPrecision::Binary32,
				tk,ratio,&error)||!solve(q,tk,q[10],t,error)){all=false;failures+=Num(t)+": "+error+"; ";}
		}
		Check(all,"binary32 starts on [250.0, 250.7] K and [4999.0, 4999.9] K meet the 6-flux start-state contract: "+failures);
		FireStateV2 q=tuple(250.0);
		double h250=0.0;SignedSensibleEnergyV2(fuel,q,250.0,h250);
		q[10]=static_cast<double>(static_cast<float>(h250-100.0));
		double tk=0.0,ratio=0.0;std::string bandError,rawError,endError;
		const bool band=InvertAcceptedConservativeStateV2(fuel,q.data(),11u,250.0,5000.0,
			FireStateProducerPrecision::Binary32,tk,ratio,&bandError)&&tk==250.0;
		const bool raw=solve(q,250.0,q[10],250.0,rawError);
		const bool handed=solve(q,250.0,h250,250.0,endError);
		Check(band&&!raw&&rawError.find("H*_c does not match")!=std::string::npos&&handed,
			"a roundoff-band start below H(250 K) breaks the contract as is and solves at the end state: "+
			bandError+rawError+endError);
		// A gas at the floor in a floor-temperature enclosure with no cone headroom below: kappa G and
		// e cancel to roundoff (|dH| ~ 1e-25 J/m3 in the driver's 250 K start), which is the limit,
		// not cooling past it; the solve is accepted (it was a retryable rejection no halving fixes).
		{
			const FireStateV2 floor=tuple(250.0);
			double hFloor=0.0;SignedSensibleEnergyV2(fuel,floor,250.0,hFloor);
			bool acceptedAll=true;std::string why;
			for(const double kappa:{1.5e-10,2.53e-11,1.0e-6,0.5}){
				std::vector<double> kE(8u,kappa),t(8u,250.0),h(8u,hFloor),lower(8u,0.0),upper(8u,1.0e6);
				FireSixFluxRadiationV2Input in;
				in.dims={{2u,2u,2u}};in.cellWidthM=0.0293;in.timeStepS=0.0115509;
				in.ambientTemperatureK=250.0;in.acceptedTemperatureMinK=250.0;in.acceptedTemperatureMaxK=5000.0;
				for(unsigned int side=0u;side<6u;++side)in.wallTemperatureK[side]=250.0;
				in.eulerAbsorptionPerM=&kE;in.startTemperatureK=&t;in.startSensibleEnthalpyJPerM3=&h;
				in.coneLowerHeadroomJPerM3=&lower;in.coneUpperHeadroomJPerM3=&upper;
				in.cellEnthalpy=[&](const std::size_t,const double temperature,double& enthalpy){
					return SignedSensibleEnergyV2(fuel,floor,temperature,enthalpy,0);};
				FireSixFluxRadiationV2Result r;std::string error;
				const bool ok=SolveFireSixFluxRadiationV2(in,r,&error);
				if(!ok||r.retryableRejection){acceptedAll=false;why+=Num(kappa)+": "+error+r.rejectionReason+"; ";}
				else for(const double d:r.radiationEnthalpyDeltaJPerM3)if(d<0.0){acceptedAll=false;why+=Num(kappa)+": cools; ";}
			}
			Check(acceptedAll,"a floor-temperature gas in a floor-temperature enclosure with no cone headroom is accepted: "+why);
		}
	}
}

int main()
{
	EscapeMoments();
	IsothermalCavities();
	ClosedAndPeriodicFirstLaw();
	PeriodicColumns();
	CryogenicSprayInterface();
	CryogenicFloor();
	SpraySyncClampVetoAndCarry();
	MonotonicityAndRejection();
	BedSecondLaw(300.0, 0.0);
	BedSecondLaw(373.15, 0.5);
	BedFirstLawAndLedger();
	InjectionDensityClosedForm();
	QuenchedCryogenicBed();
	WorkerBitIdentity();
	InvalidInputsFailClosed();
	Synthetic32Cubed();
	StopRuleConsistency();
	MonotonicityLongAndStiff();
	DenseReferences();
	IsothermalLowSeed();
	WetBedFreezing();
	BedHardFailureOutranksRetry();
	BedAndRadiationInvalidInputs();
	BedWaterThermoIsV2();
	SyncRespectsCone();
	WorkerBitIdentityLarge();
	EndpointHandoff();
	if( failures ) {
		std::printf("FireSixFluxV2Test: %d failure(s)\n", failures);
		return 1;
	}
	std::printf("FireSixFluxV2Test: all checks passed\n");
	return 0;
}
