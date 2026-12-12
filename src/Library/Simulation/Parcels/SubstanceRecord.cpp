#include "SubstanceRecord.h"
#include "../../Utilities/FireSimulationRecords.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace RISE {
namespace Simulation {
namespace Parcels {
namespace {
constexpr double Ru = 8314.46261815324;
long double Cp(const ThermalSegment& s, long double t)
{
	if (s.nasa9) {
		long double value = 0, power = 1 / (t * t);
		for (double a : s.nasaCp) {
			value += a * power;
			power *= t;
		}
		return value * s.gasConstantPerMass;
	}
	const long double x = t - s.referenceTemperature;
	long double value = 0;
	for (auto i = s.cp.rbegin(); i != s.cp.rend(); ++i)
		value = value * x + *i;
	return value;
}
long double PrimitiveH(const ThermalSegment& s, long double t)
{
	if (s.nasa9) {
		long double v = -s.nasaCp[0] / t + s.nasaCp[1] * std::log(t), power = t;
		for (unsigned i = 2; i < 7; ++i) {
			v += s.nasaCp[i] * power / (i - 1);
			power *= t;
		}
		return v * s.gasConstantPerMass;
	}
	const long double x = t - s.referenceTemperature;
	long double value = 0, power = x;
	for (unsigned i = 0; i < 5; ++i) {
		value += s.cp[i] * power / (i + 1);
		power *= x;
	}
	return value;
}
long double H(const ThermalSegment& s, long double t)
{
	return s.referenceEnthalpy + PrimitiveH(s, t) - PrimitiveH(s, s.referenceTemperature);
}
const ThermalSegment* Segment(const std::vector<ThermalSegment>& segments, double t)
{
	for (std::size_t i = 0; i < segments.size(); ++i) {
		const auto& s = segments[i];
		if (t >= s.minimumTemperature &&
		    (t < s.maximumTemperature || (i + 1 == segments.size() && t == s.maximumTemperature)))
			return &s;
	}
	return nullptr;
}
double EvaluateH(const std::vector<ThermalSegment>& segments, double t)
{
	const auto* s = Segment(segments, t);
	return s ? static_cast<double>(H(*s, t)) : 0;
}
long double CpOverTIntegral(const ThermalSegment& s, long double a, long double b)
{
	if (s.nasa9) {
		long double value = 0;
		for (int i = 0; i < 7; ++i) {
			const int exponent = i - 2;
			value += s.nasaCp[static_cast<unsigned>(i)] *
			         (exponent == 0 ? std::log(b / a) : (std::pow(b, exponent) - std::pow(a, exponent)) / exponent);
		}
		return s.gasConstantPerMass * value;
	}
	// Expand the small degree-four polynomial about its reference into powers of T.
	constexpr unsigned choose[5][5] = {
	    {1, 0, 0, 0, 0}, {1, 1, 0, 0, 0}, {1, 2, 1, 0, 0}, {1, 3, 3, 1, 0}, {1, 4, 6, 4, 1}};
	long double c[5] = {};
	for (unsigned i = 0; i < 5; ++i)
		for (unsigned j = 0; j <= i; ++j)
			c[j] += s.cp[i] * choose[i][j] * std::pow(-static_cast<long double>(s.referenceTemperature), i - j);
	long double value = c[0] * std::log(b / a);
	for (unsigned j = 1; j < 5; ++j)
		value += c[j] * (std::pow(b, j) - std::pow(a, j)) / j;
	return value;
}
long double VaporHOverT2Integral(const SubstanceRecord& s, double from, double to)
{
	if (from == to) return 0;
	if (from > to) return -VaporHOverT2Integral(s, to, from);
	long double sum = 0;
	for (const auto& seg : s.vaporThermo) {
		const double a = std::max(from, seg.minimumTemperature), b = std::min(to, seg.maximumTemperature);
		if (a < b) sum += CpOverTIntegral(seg, a, b) + H(seg, a) / a - H(seg, b) / b;
	}
	return sum;
}
long double CondensedHOverT2Integral(const SubstanceRecord& s, double a, double b, bool ice)
{
	const double cp = ice ? s.solidCp : s.liquidCp;
	const double ref = ice ? s.meltingTemperature : 300;
	const double href = ice ? s.LiquidEnthalpy(ref) - s.fusionHeat : s.LiquidEnthalpy(ref);
	const long double c = href - cp * ref;
	return cp * std::log(static_cast<long double>(b) / a) +
	       c * (1 / static_cast<long double>(a) - 1 / static_cast<long double>(b));
}
long double LogSaturationRatio(const SubstanceRecord& s, double a, double b, bool ice)
{
	return (VaporHOverT2Integral(s, a, b) - CondensedHOverT2Integral(s, a, b, ice)) * s.molarMass / Ru;
}
void CopyThermo(const FireThermochemistrySpecies& source, std::vector<ThermalSegment>& result)
{
	result.clear();
	for (const auto& original : source.segments) {
		const double lo = std::max(300.0, original.temperatureMinK),
		             hi = std::min(5000.0, original.temperatureMaxK);
		if (!(lo < hi)) continue;
		ThermalSegment s;
		s.nasa9 = true;
		s.minimumTemperature = lo;
		s.maximumTemperature = hi;
		s.referenceTemperature = lo;
		s.gasConstantPerMass = Ru / source.molecularWeightKGPerKMol;
		std::copy(original.coefficients, original.coefficients + 7, s.nasaCp.begin());
		s.referenceEnthalpy = result.empty() ? 0 : static_cast<double>(H(result.back(), lo));
		result.push_back(s);
	}
	if (result.empty()) return;
	const auto& first = result.front();
	const long double t = 300;
	long double derivative = 0, power = 1 / (t * t * t);
	for (int i = 0; i < 7; ++i) {
		derivative += (i - 2) * first.nasaCp[static_cast<unsigned>(i)] * power;
		power *= t;
	}
	derivative *= first.gasConstantPerMass;
	ThermalSegment low;
	low.minimumTemperature = 200;
	low.maximumTemperature = 300;
	low.referenceTemperature = 300;
	low.cp[0] = static_cast<double>(Cp(first, 300));
	low.cp[1] = static_cast<double>(derivative);
	result.insert(result.begin(), low);
}
bool ValidThermo(const std::vector<ThermalSegment>& table)
{
	if (table.empty() || table.front().minimumTemperature != 200 || table.back().maximumTemperature != 5000)
		return false;
	for (std::size_t i = 0; i < table.size(); ++i) {
		const auto& s = table[i];
		if (!(s.maximumTemperature > s.minimumTemperature) ||
		    (i && table[i - 1].maximumTemperature != s.minimumTemperature))
			return false;
		if (!std::isfinite(s.referenceEnthalpy) || !std::isfinite(s.referenceTemperature)) return false;
		for (double v : s.cp)
			if (!std::isfinite(v)) return false;
		for (double v : s.nasaCp)
			if (!std::isfinite(v)) return false;
		for (double t :
		     {s.minimumTemperature, 0.5 * (s.minimumTemperature + s.maximumTemperature), s.maximumTemperature})
			if (!(Cp(s, t) > 0) || !std::isfinite(Cp(s, t))) return false;
	}
	return true;
}
}

bool SubstanceRecord::RouteFuelVapor(const std::string& target, std::string& error)
{
	if (target == "native" || target == vaporSpeciesId) {
		routedVaporThermo.clear();
		return true;
	}
	const FireThermochemistrySpecies* gas = nullptr;
	if (hasVaporPhase && vaporSpeciesId != "H2O") {
		if (target == "CH4")
			gas = FireSimulationMethaneRecord::PhysicalV1().FindSpecies("CH4");
		else if (target == "C3H8")
			gas = FireSimulationMethaneRecord::PhysicalPropaneV1().FindSpecies("C3H8");
		else if (target == "C7H16,n-heptane")
			gas = FireSimulationThermochemistryRecord::OpenSubsetV1().FindSpecies("C7H16,n-heptane");
	}
	if (!gas) {
		error = "surrogate routing requires two supported fuel species";
		return false;
	}
	std::vector<ThermalSegment> table;
	CopyThermo(*gas, table);
	if (!ValidThermo(table)) {
		error = "invalid target vapor thermochemistry";
		return false;
	}
	routedVaporThermo = std::move(table);
	return Validate(error);
}

double SubstanceRecord::VaporEnthalpy(double t) const
{
	return EvaluateH(routedVaporThermo.empty() ? vaporThermo : routedVaporThermo, t);
}
double SubstanceRecord::VaporCp(double t) const
{
	const auto* s = Segment(routedVaporThermo.empty() ? vaporThermo : routedVaporThermo, t);
	return s ? static_cast<double>(Cp(*s, t)) : 0;
}
double SubstanceRecord::LiquidEnthalpy(double t) const
{
	return -latentHeatAtReference + liquidCp * (t - 300);
}
double SubstanceRecord::CondensedEnthalpy(double t, double fraction) const
{
	if (!hasVaporPhase) return EvaluateH(solidThermo, t);
	if (phase == SubstancePhase::MeltableSolid && t <= meltingTemperature) {
		const double h = LiquidEnthalpy(meltingTemperature) - fusionHeat;
		return t < meltingTemperature ? h + solidCp * (t - meltingTemperature)
		                              : h + std::clamp(fraction, 0.0, 1.0) * fusionHeat;
	}
	return LiquidEnthalpy(t);
}
double SubstanceRecord::TemperatureFromEnthalpy(double h, double& fraction) const
{
	fraction = hasVaporPhase ? 1 : 0;
	if (!hasVaporPhase) {
		double lo = minimumTemperature, hi = maximumTemperature;
		for (unsigned i = 0; i < 64; ++i) {
			const double mid = lo + (hi - lo) * 0.5;
			if (CondensedEnthalpy(mid) < h)
				lo = mid;
			else
				hi = mid;
		}
		return lo + (hi - lo) * 0.5;
	}
	// Select the plateau in enthalpy space before inversion. Recomputing T
	// from h_l(Tsat) can land one ULP below Tsat; in pure vapor that tiny
	// pressure undershoot becomes a finite condensation Spalding number.
	if (h >= LiquidEnthalpy(boilingTemperature)) return boilingTemperature;
	if (phase == SubstancePhase::MeltableSolid) {
		const double liquid = LiquidEnthalpy(meltingTemperature), solid = liquid - fusionHeat;
		if (h <= solid) {
			fraction = 0;
			return std::max(minimumTemperature, meltingTemperature + (h - solid) / solidCp);
		}
		if (h < liquid) {
			fraction = (h - solid) / fusionHeat;
			return meltingTemperature;
		}
	}
	return std::clamp(300 + (h + latentHeatAtReference) / liquidCp, minimumTemperature, boilingTemperature);
}
double SubstanceRecord::SaturationPressure(double t, double fraction) const
{
	if (!hasVaporPhase) return 0;
	if (!std::isfinite(t) || t < minimumTemperature || t > maximumTemperature) return 0;
	long double logRatio;
	if (phase == SubstancePhase::MeltableSolid && fraction <= 0 && t <= meltingTemperature)
		logRatio = LogSaturationRatio(*this, boilingTemperature, meltingTemperature, false) +
		           LogSaturationRatio(*this, meltingTemperature, t, true);
	else
		logRatio = LogSaturationRatio(*this, boilingTemperature, t, false);
	return static_cast<double>(referencePressure * std::exp(logRatio));
}
double SubstanceRecord::LatentHeat(double t) const
{
	return hasVaporPhase ? VaporEnthalpy(t) - LiquidEnthalpy(t) : 0;
}
bool SubstanceRecord::Validate(std::string& error) const
{
	if (id.empty() || !(density > 0) || !std::isfinite(density) || !(liquidCp > 0) || !std::isfinite(liquidCp) ||
	    !(solidCp > 0) || !std::isfinite(solidCp) || !(molarMass > 0) || !std::isfinite(molarMass) ||
	    !std::isfinite(absorptionEfficiency) || absorptionEfficiency < 0 || absorptionEfficiency > 1 ||
	    minimumTemperature != 200 || maximumTemperature != 5000) {
		error = "invalid parcel substance constants";
		return false;
	}
	if (hasVaporPhase) {
		if (vaporSpeciesId.empty() || !ValidThermo(vaporThermo) || !(boilingTemperature >= minimumTemperature) ||
		    !(boilingTemperature <= maximumTemperature) || !(referencePressure > 0) ||
		    !std::isfinite(referencePressure) || !(latentHeatAtReference > 0) ||
		    !std::isfinite(latentHeatAtReference) || !(vaporDiffusivity > 0) || !std::isfinite(vaporDiffusivity) ||
		    !(LatentHeat(boilingTemperature) > 0)) {
			error = "invalid volatile parcel thermodynamics";
			return false;
		}
		if (phase == SubstancePhase::MeltableSolid &&
		    (!(meltingTemperature >= minimumTemperature) || !(meltingTemperature < boilingTemperature) ||
		     !(fusionHeat > 0) || !std::isfinite(fusionHeat))) {
			error = "invalid parcel fusion plateau";
			return false;
		}
	} else if (phase != SubstancePhase::InertSolid || !ValidThermo(solidThermo)) {
		error = "invalid inert parcel thermodynamics";
		return false;
	}
	return true;
}
bool FindSubstance(const std::string& id, SubstanceRecord& result, std::string& error)
{
	SubstanceRecord s;
	s.id = id;
	const FireThermochemistrySpecies* species = nullptr;
	if (id == "water" || id == "ice") {
		s.vaporSpeciesId = "H2O";
		s.molarMass = 18.01528;
		s.density = id == "ice" ? 917 : 1000;
		if (id == "ice") s.phase = SubstancePhase::MeltableSolid;
		species = FireSimulationMethaneRecord::PhysicalV1().FindSpecies("H2O");
	} else if (id == "propane") {
		s.vaporSpeciesId = "C3H8";
		s.molarMass = 44.09562;
		s.density = 582;
		s.liquidCp = 2500;
		s.boilingTemperature = 231.02;
		s.vaporDiffusivity = 1.1e-5;
		species = FireSimulationMethaneRecord::PhysicalPropaneV1().FindSpecies("C3H8");
	} else if (id == "heptane") {
		s.vaporSpeciesId = "C7H16,n-heptane";
		s.molarMass = 100.20194;
		s.density = 684;
		s.liquidCp = 2240;
		s.boilingTemperature = 371.58;
		s.vaporDiffusivity = 6.0e-6;
		species = FireSimulationThermochemistryRecord::OpenSubsetV1().FindSpecies("C7H16,n-heptane");
	} else if (id == "char_ember") {
		s.phase = SubstancePhase::InertSolid;
		s.hasVaporPhase = false;
		s.vaporSpeciesId.clear();
		s.molarMass = 12.0107;
		s.density = 1350;
		s.absorptionEfficiency = 0.92;
		species = FireSimulationThermochemistryRecord::OpenSubsetV1().FindSpecies("C(gr)");
	} else {
		error = "unknown parcel substance: " + id;
		return false;
	}
	if (!species) {
		error = "required frozen thermochemistry species unavailable: " + id;
		return false;
	}
	CopyThermo(*species, s.hasVaporPhase ? s.vaporThermo : s.solidThermo);
	// Phase-1 liquid models have constant rho/cp. The fuel latent anchors at
	// normal boiling are engineering inputs (425/316 kJ/kg), not certifications.
	if (id == "propane" || id == "heptane")
		s.latentHeatAtReference = (id == "propane" ? 425000.0 : 316000.0) - s.VaporEnthalpy(s.boilingTemperature) +
		                          s.liquidCp * (s.boilingTemperature - 300);
	if (!s.Validate(error)) return false;
	result = std::move(s);
	return true;
}
}
}
}
