#include "ParcelKernel.h"
#include <algorithm>
#include <cmath>

namespace RISE {
namespace Simulation {
namespace Parcels {
namespace {
constexpr double Pi = 3.141592653589793238462643383279502884;
constexpr double Sigma = 5.670374419e-8;
struct Transfer {
	double sh = 2, nu = 2, heatCorrection = 1;
};
double SurfaceFraction(const SubstanceRecord& s, const MediumSample& m, double t, double fraction)
{
	const double x = std::clamp(s.SaturationPressure(t, fraction) / m.pressure, 0.0, 1.0);
	return x * s.molarMass / (x * s.molarMass + (1 - x) * m.carrierMolarMass);
}
double FilmFactor(double b)
{
	if (std::abs(b) < 1e-8) return 1 + 0.2 * b;
	return std::pow(1 + b, 0.7) * std::log1p(b) / b;
}
Transfer TransferAt(const SubstanceRecord& s, const Parcel& p, const MediumSample& m, double radius, double bm)
{
	double speed2 = 0;
	for (unsigned a = 0; a < 3; ++a) {
		const double v = m.velocity[a] - p.velocity[a];
		speed2 += v * v;
	}
	const double re = 2 * radius * m.density * std::sqrt(speed2) / m.viscosity;
	const double sc = m.viscosity / (m.density * m.diffusivity), pr = m.cp * m.viscosity / m.conductivity;
	const double sh0 = 2 + 0.6 * std::sqrt(re) * std::cbrt(sc), nu0 = 2 + 0.6 * std::sqrt(re) * std::cbrt(pr);
	Transfer tr;
	tr.sh = 2 + (sh0 - 2) / FilmFactor(bm);
	tr.nu = nu0;
	if (!s.hasVaporPhase) return tr;
	double fraction = 0;
	const double t = s.TemperatureFromEnthalpy(p.specificEnthalpy, fraction);
	double bt = 0;
	for (unsigned iteration = 0; iteration < 3; ++iteration) {
		const double phi = s.VaporCp(t) * m.density * m.diffusivity * tr.sh / (m.conductivity * tr.nu);
		bt = std::expm1(phi * std::log1p(bm));
		tr.nu = 2 + (nu0 - 2) / FilmFactor(bt);
	}
	tr.heatCorrection = std::abs(bt) < 1e-8 ? 1 - 0.5 * bt : std::log1p(bt) / bt;
	return tr;
}
struct HeatModel {
	double meanRadius = 0, meanRadiusSquared = 0, alive = 0, conductance = 0, absorption = 0, emissionFactor = 0;
	double gasTemperature = 0;
	double Convection(double t) const
	{
		return alive * conductance * (gasTemperature - t);
	}
	double Radiation(double t) const
	{
		return absorption - emissionFactor * t * t * t * t;
	}
	double Total(double t) const
	{
		return Convection(t) + Radiation(t);
	}
};
HeatModel Heat(const SubstanceRecord& s, const Parcel& p, const MediumSample& m, double finalMass, double alive)
{
	const double r0 = ParcelRadius(s, p.mass), r1 = ParcelRadius(s, finalMass), sum = r0 + r1;
	HeatModel h;
	h.alive = alive;
	h.gasTemperature = m.temperature;
	h.meanRadius = sum == 0 ? 0 : (2.0 / 3) * (r0 * r0 + r0 * r1 + r1 * r1) / sum;
	h.meanRadiusSquared = 0.5 * (r0 * r0 + r1 * r1);
	double fraction = 0;
	const double t = s.TemperatureFromEnthalpy(p.specificEnthalpy, fraction);
	const double bm =
	    s.hasVaporPhase ? SpaldingMassNumber(SurfaceFraction(s, m, t, fraction), m.vaporMassFraction) : 0;
	const auto tr = TransferAt(s, p, m, h.meanRadius, bm);
	h.conductance = 2 * Pi * h.meanRadius * m.conductivity * tr.nu * tr.heatCorrection;
	const double factor = alive * s.absorptionEfficiency * Pi * h.meanRadiusSquared;
	h.absorption = factor * m.radiationG;
	h.emissionFactor = factor * 4 * Sigma;
	return h;
}
double TargetHeat(const SubstanceRecord& s, const Parcel& p, double mass, double enthalpy, double t)
{
	return mass * enthalpy - p.mass * p.specificEnthalpy + (p.mass - mass) * s.VaporEnthalpy(t);
}
void FinishHeat(const HeatModel& heat, double temperature, double target, bool cap, ParcelStep& out)
{
	out.temperature = temperature;
	out.aliveTime = heat.alive;
	out.meanRadius = heat.meanRadius;
	out.meanRadiusSquared = heat.meanRadiusSquared;
	const auto partition =
	    cap ? ApportionCappedHeat(heat.Convection(temperature), heat.Radiation(temperature), target)
		    : HeatPartition{heat.Convection(temperature), heat.Radiation(temperature), 1};
	out.radiationEnergy = partition.radiation;
	out.radiationCap = partition.radiationCap;
	out.emissionEnergy = std::max(0.0, partition.radiationCap * heat.absorption - partition.radiation);
}
void Gravity(const SubstanceRecord& s, const Parcel& before, const MediumSample& medium, ParcelStep& out)
{
	const double r0 = ParcelRadius(s, before.mass), r1 = ParcelRadius(s, out.parcel.mass), sum = r0 + r1;
	const double avg = sum == 0 ? 0
	                            : (4.0 / 3) * Pi * s.density * (2.0 / 5) *
	                                  (r0 * r0 * r0 * r0 + r0 * r0 * r0 * r1 + r0 * r0 * r1 * r1 +
	                                   r0 * r1 * r1 * r1 + r1 * r1 * r1 * r1) /
	                                  sum;
	for (unsigned a = 0; a < 3; ++a)
		out.gravityImpulse[a] = medium.gravity[a] * avg * out.aliveTime;
}
bool Finite(const ParcelStep& p)
{
	for (double v : {p.parcel.mass, p.parcel.specificEnthalpy, p.aliveTime, p.meanRadius, p.meanRadiusSquared,
	                 p.radiationEnergy, p.radiationCap, p.emissionEnergy})
		if (!std::isfinite(v)) return false;
	for (unsigned a = 0; a < 3; ++a)
		if (!std::isfinite(p.parcel.position[a]) || !std::isfinite(p.parcel.velocity[a]) ||
		    !std::isfinite(p.gravityImpulse[a]))
			return false;
	return true;
}
bool ValidInput(const SubstanceRecord& s, const Parcel& p, const MediumSample& m, double dt, std::string& error)
{
	if (!s.Validate(error)) return false;
	for (double v :
	     {p.mass, p.specificEnthalpy, p.multiplicity, m.temperature, m.density, m.molarMass, m.vaporMassFraction,
	      m.pressure, m.viscosity, m.conductivity, m.cp, m.diffusivity, m.radiationG, m.carrierMolarMass, dt})
		if (!std::isfinite(v)) {
			error = "non-finite parcel step input";
			return false;
		}
	for (unsigned a = 0; a < 3; ++a)
		if (!std::isfinite(p.position[a]) || !std::isfinite(p.velocity[a]) || !std::isfinite(m.velocity[a]) ||
		    !std::isfinite(m.gravity[a])) {
			error = "non-finite parcel kinematics";
			return false;
		}
	if (p.mass < 0 || p.multiplicity < 1 || dt < 0 || m.temperature < 200 || m.temperature > 5000 ||
	    m.density <= 0 || m.molarMass <= 0 || m.vaporMassFraction < 0 || m.vaporMassFraction > 1 ||
	    m.pressure <= 0 || m.viscosity <= 0 || m.conductivity <= 0 || m.cp <= 0 || m.diffusivity <= 0 ||
	    m.radiationG < 0 || m.carrierMolarMass <= 0) {
		error = "parcel step input outside physical domain";
		return false;
	}
	const double hmin = s.CondensedEnthalpy(s.minimumTemperature, 0),
	             hmax = s.CondensedEnthalpy(s.hasVaporPhase ? s.boilingTemperature : s.maximumTemperature);
	if (p.mass > 0 && (p.specificEnthalpy < hmin || p.specificEnthalpy > hmax)) {
		error = "parcel enthalpy outside condensed domain";
		return false;
	}
	// This Phase-1 liquid model is anchored at its configured p0. Moving its
	// boiling plateau without a pressure-dependent liquid model is refused.
	if (s.hasVaporPhase && m.pressure != s.referencePressure) {
		error = "parcel pressure differs from substance boiling anchor";
		return false;
	}
	return true;
}
void SolveLockedHeat(const SubstanceRecord& s, const Parcel& before, double mass, const HeatModel& heat,
                     ParcelStep& out)
{
	const double tmin = s.minimumTemperature, tmax = s.hasVaporPhase ? s.boilingTemperature : s.maximumTemperature;
	const double hmin = s.CondensedEnthalpy(tmin, 0), hmax = s.CondensedEnthalpy(tmax);
	auto target = [&](double h, double t) {
		return s.hasVaporPhase ? TargetHeat(s, before, mass, h, t) : mass * (h - before.specificEnthalpy);
	};
	const double emin = target(hmin, tmin), emax = target(hmax, tmax);
	double enthalpy = 0, temperature = 0;
	bool cap = false;
	if (heat.Total(tmax) >= emax) {
		enthalpy = hmax;
		temperature = tmax;
		cap = true;
	} else if (heat.Total(tmin) <= emin) {
		enthalpy = hmin;
		temperature = tmin;
		cap = true;
	} else {
		double lo = hmin, hi = hmax;
		for (unsigned i = 0; i < 80; ++i) {
			const double mid = lo + (hi - lo) * 0.5;
			double fraction = 0;
			const double t = s.TemperatureFromEnthalpy(mid, fraction);
			if (target(mid, t) - heat.Total(t) < 0)
				lo = mid;
			else
				hi = mid;
		}
		enthalpy = lo + (hi - lo) * 0.5;
		double fraction = 0;
		temperature = s.TemperatureFromEnthalpy(enthalpy, fraction);
	}
	out.parcel = before;
	out.parcel.mass = mass;
	out.parcel.specificEnthalpy = enthalpy;
	FinishHeat(heat, temperature, target(enthalpy, temperature), cap, out);
}
}

HeatPartition ApportionCappedHeat(double convectionRaw, double radiationRaw, double target)
{
	HeatPartition p;
	if (convectionRaw + radiationRaw >= target) {
		const double excess = std::max(0.0, convectionRaw + radiationRaw - target);
		p.radiationCap = radiationRaw > 0 ? 1 - std::min(excess, radiationRaw) / radiationRaw : 1;
		p.radiation = p.radiationCap * radiationRaw;
	} else {
		const double deficit = std::max(0.0, target - (convectionRaw + radiationRaw));
		p.radiationCap = 1;
		p.radiation = radiationRaw + std::min(deficit, std::max(0.0, -radiationRaw));
	}
	p.convection = target - p.radiation;
	return p;
}
DragFactors EvaluateDragFactors(double x)
{
	if (x <= 0) return {};
	const double e = -std::expm1(-x);
	return {e, x < 1e-3 ? x * (0.5 - x * (1.0 / 6 - x / 24)) : 1 - e / x};
}
double CarrierMolarMass(double gas, double y, double vapor, double fallback, double minimum, double maximum)
{
	if (1 - y <= 1e-5) return fallback;
	return std::clamp((1 - y) / std::max(1e-12, 1 / gas - y / vapor), minimum, maximum);
}
double SpaldingMassNumber(double surface, double gas)
{
	const double difference = surface - gas, denominator = 1 - surface;
	if (difference >= 20 * denominator) return difference == 0 ? 0 : 20;
	if (difference <= -0.9 * denominator) return -0.9;
	return difference / denominator;
}
double ParcelRadius(const SubstanceRecord& s, double mass)
{
	return mass <= 0 ? 0 : std::cbrt(3 * mass / (4 * Pi * s.density));
}

bool ReevaluateParcelHeat(const SubstanceRecord& s, const Parcel& before, const MediumSample& medium, double dt,
                          double finalMass, ParcelStep& result, std::string& error)
{
	if (!ValidInput(s, before, medium, dt, error) || !std::isfinite(finalMass) || finalMass < 0) {
		if (error.empty()) error = "invalid locked parcel mass";
		return false;
	}
	ParcelStep out;
	out.parcel = before;
	if (before.mass == 0 || dt == 0) {
		out.meanRadius = ParcelRadius(s, before.mass);
		out.meanRadiusSquared = out.meanRadius * out.meanRadius;
		result = out;
		return true;
	}
	if (!s.hasVaporPhase && finalMass != before.mass) {
		error = "inert parcel cannot change mass";
		return false;
	}
	auto heat = Heat(s, before, medium, finalMass, dt);
	if (s.hasVaporPhase) {
		const double hmax = s.LiquidEnthalpy(s.boilingTemperature),
		             hmin = s.CondensedEnthalpy(s.minimumTemperature, 0);
		if (heat.Total(s.boilingTemperature) > TargetHeat(s, before, finalMass, hmax, s.boilingTemperature) &&
		    finalMass > before.mass) {
			const double condensation =
			    std::max(0.0, before.mass * (hmax - before.specificEnthalpy) - heat.Total(s.boilingTemperature)) /
			    s.LatentHeat(s.boilingTemperature);
			finalMass = std::max(before.mass, std::min(finalMass, before.mass + condensation));
			heat = Heat(s, before, medium, finalMass, dt);
		} else if (heat.Total(s.minimumTemperature) <
		               TargetHeat(s, before, finalMass, hmin, s.minimumTemperature) &&
		           finalMass < before.mass) {
			const double latent = s.VaporEnthalpy(s.minimumTemperature) - hmin;
			const double evaporation =
			    std::max(0.0, before.mass * (before.specificEnthalpy - hmin) + heat.Total(s.minimumTemperature)) /
			    latent;
			finalMass = std::min(before.mass, std::max(finalMass, before.mass - evaporation));
			heat = Heat(s, before, medium, finalMass, dt);
		}
	}
	SolveLockedHeat(s, before, finalMass, heat, out);
	Gravity(s, before, medium, out);
	if (!Finite(out)) {
		error = "locked parcel heat solve overflowed";
		return false;
	}
	result = out;
	return true;
}

bool AdvanceParcel(const SubstanceRecord& s, const Parcel& before, const MediumSample& medium, double dt,
                   ParcelStep& result, std::string& error)
{
	if (!ValidInput(s, before, medium, dt, error)) return false;
	ParcelStep out;
	out.parcel = before;
	if (before.mass == 0 || dt == 0) {
		out.meanRadius = ParcelRadius(s, before.mass);
		out.meanRadiusSquared = out.meanRadius * out.meanRadius;
		result = out;
		return true;
	}
	const double r0 = ParcelRadius(s, before.mass);
	if (!s.hasVaporPhase) {
		SolveLockedHeat(s, before, before.mass, Heat(s, before, medium, before.mass, dt), out);
	} else {
		double fraction = 0;
		const double t = s.TemperatureFromEnthalpy(before.specificEnthalpy, fraction);
		const double bm = SpaldingMassNumber(SurfaceFraction(s, medium, t, fraction), medium.vaporMassFraction);
		const auto tr = TransferAt(s, before, medium, r0, bm);
		const double slope = -medium.density * medium.diffusivity * tr.sh / s.density * std::log1p(bm);
		const double nextS = r0 * r0 + slope * dt;
		const double alive = (slope < 0 && nextS < 0) ? -r0 * r0 / slope : dt;
		const double diffR = std::sqrt(std::max(0.0, nextS));
		const double diffMass = (4.0 / 3) * Pi * s.density * diffR * diffR * diffR;
		auto heat = Heat(s, before, medium, diffMass, alive);
		const double tmax = s.boilingTemperature, tmin = s.minimumTemperature;
		const double hmax = s.LiquidEnthalpy(tmax), hmin = s.CondensedEnthalpy(tmin, 0);
		const double burnout = before.mass * (s.VaporEnthalpy(tmax) - before.specificEnthalpy);
		const double boiling = heat.Total(tmax) - before.mass * (hmax - before.specificEnthalpy) +
		                       (diffMass - before.mass) * s.LatentHeat(tmax);
		const double floor = heat.Total(tmin) + before.mass * (before.specificEnthalpy - hmin) -
		                     (before.mass - diffMass) * (s.VaporEnthalpy(tmin) - hmin);
		if (heat.Total(tmax) > burnout && burnout > 0) {
			const double ratio = burnout / heat.Total(tmax);
			heat.alive *= ratio;
			heat.absorption *= ratio;
			heat.emissionFactor *= ratio;
			out.parcel.mass = 0;
			out.parcel.specificEnthalpy = 0;
			FinishHeat(heat, tmax, burnout, false, out);
		} else if (boiling > 0) {
			out.parcel.mass = std::max(0.0, diffMass - boiling / s.LatentHeat(tmax));
			out.parcel.specificEnthalpy = hmax;
			FinishHeat(heat, tmax, heat.Total(tmax), false, out);
		} else if (floor < 0) {
			double locked = diffMass;
			if (diffMass < before.mass) {
				const auto full = Heat(s, before, medium, diffMass, dt);
				const double evaporation =
				    std::clamp((before.mass * (before.specificEnthalpy - hmin) + full.Total(tmin)) /
					               (s.VaporEnthalpy(tmin) - hmin),
					           0.0, before.mass - diffMass);
				locked = before.mass - evaporation;
			}
			if (locked > 0 && diffMass < before.mass) {
				if (!ReevaluateParcelHeat(s, before, medium, dt, locked, out, error)) return false;
			} else {
				if (diffMass == 0 && locked == 0) {
					const double rate = heat.Total(tmin) / alive;
					if (!(rate > 0)) {
						error = "heat-limited burnout requires positive heat";
						return false;
					}
					const double survival = std::clamp(
					    before.mass * (s.VaporEnthalpy(tmin) - before.specificEnthalpy) / rate, alive, dt);
					const double ratio = survival / heat.alive;
					heat.alive = survival;
					heat.absorption *= ratio;
					heat.emissionFactor *= ratio;
				}
				out.parcel.mass = locked;
				out.parcel.specificEnthalpy = hmin;
				FinishHeat(heat, tmin, TargetHeat(s, before, locked, hmin, tmin), true, out);
			}
		} else
			SolveLockedHeat(s, before, diffMass, heat, out);
		const double cutoff = (4.0 / 3) * Pi * s.density * std::pow(0.5e-6, 3);
		if (out.parcel.mass > 0 && out.parcel.mass < cutoff) out.parcel.mass = 0;
	}
	Gravity(s, before, medium, out);
	if (out.parcel.mass == 0) {
		out.parcel.specificEnthalpy = 0;
		out.parcel.velocity = {0, 0, 0};
		for (unsigned a = 0; a < 3; ++a)
			out.parcel.position[a] = before.position[a] + before.velocity[a] * out.aliveTime +
			                         0.5 * medium.gravity[a] * out.aliveTime * out.aliveTime;
	} else {
		const double radius = ParcelRadius(s, out.parcel.mass),
		             tau = 2 * s.density * radius * radius / (9 * medium.viscosity);
		const auto drag = EvaluateDragFactors(out.aliveTime / tau);
		for (unsigned a = 0; a < 3; ++a) {
			const double relaxed = before.velocity[a] + (medium.velocity[a] - before.velocity[a]) * drag.e1;
			if (out.parcel.mass <= before.mass)
				out.parcel.velocity[a] = relaxed + (1 - drag.phi2) * medium.gravity[a] * out.aliveTime;
			else
				out.parcel.velocity[a] =
				    (before.mass * relaxed + (out.parcel.mass - before.mass) * medium.velocity[a] +
					 (1 - drag.phi2) * ((1 - drag.phi2) * out.gravityImpulse[a] +
					                    drag.phi2 * out.parcel.mass * medium.gravity[a] * out.aliveTime)) /
				    out.parcel.mass;
			out.parcel.position[a] = before.position[a] + medium.velocity[a] * out.aliveTime +
			                         (before.velocity[a] - medium.velocity[a]) * tau * drag.e1 +
			                         medium.gravity[a] * tau * out.aliveTime * drag.phi2;
		}
	}
	if (!Finite(out)) {
		error = "parcel step overflowed";
		return false;
	}
	result = out;
	return true;
}
}
}
}
