//////////////////////////////////////////////////////////////////////
//
//  HyLIoSOpticsSuiteTest.cpp
//  Consolidated HyLIoS optics, optical data, and spectral tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Materials/HyLIoS/HyLIoSOptics.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include "../src/Library/Materials/HyLIoS/HyLIoSOpticalData.h"
#include <utility>
#include <vector>
#include <filesystem>
#include <memory>
#include <string>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Materials/HyLIoS/HyLIoSSkinMaterial.h"
#include "../src/Library/Materials/HyLIoS/HyLIoSLocalResponseAsset.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Shaders/StandardShader.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Rendering/RadianceMap.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/RISECBOR64.h"
#include "../src/Library/Utilities/Color/SampledWavelengths.h"

// ============================================================================
//  Sub-suite: HyLIoSOpticsTest (from HyLIoSOpticsTest.cpp)
// ============================================================================
namespace Suite_HyLIoSOpticsTest {


using namespace RISE::HyLIoS;
namespace {
constexpr double Pi = 3.141592653589793238462643383279502884;
int failures = 0;
void Check(bool condition, const char* contract) {
	if (!condition) { ++failures; std::cerr << "FAIL: " << contract << '\n'; }
}
void Near(double actual, double expected, double relativeTolerance, const char* contract) {
	const bool valid = std::isfinite(actual) && std::isfinite(expected);
	const double scale = std::max(std::abs(actual), std::abs(expected));
	if (!valid || std::abs(actual-expected) > relativeTolerance*scale) {
		std::cerr.precision(std::numeric_limits<double>::max_digits10);
		++failures; std::cerr << "FAIL: " << contract << ": actual=" << actual << ", expected=" << expected << '\n';
	}
}
template<class Exception, class F> void Throws(F operation, const char* contract) {
	try { operation(); Check(false, contract); }
	catch (const Exception&) {}
	catch (const std::exception& error) { ++failures; std::cerr << "FAIL: " << contract << ": wrong exception " << error.what() << '\n'; }
}
template<class F> double Integrate(F function, double low, double high) {
	// Independent composite Simpson reference, including the endpoints.
	constexpr int count = 20000;
	const double step = (high-low)/count;
	double sum = function(low)+function(high);
	for (int i=1; i<count; ++i) sum += (i%2 ? 4.0 : 2.0)*function(low+i*step);
	return sum*step/3.0;
}
double OrientationCdf(double x, double ratio) {
	// Independently integrated linear cosine density, with symmetric half masses.
	if (x <= 0.0) return (x+1.0 + (1.0-ratio)*(x*x-1.0)/2.0)/(1.0+ratio);
	return 0.5+(x-(1.0-ratio)*x*x/2.0)/(1.0+ratio);
}
}
int Run() {
	const double largest = std::numeric_limits<double>::max();
	const double smallest = std::numeric_limits<double>::denorm_min();
	const double nan = std::strtod("nan", nullptr);
	const double infinity = std::strtod("inf", nullptr);
	// Exact contracts, analytic limits and dimensional oracles.
	Check(ProlateSurfaceToVolume(2.0,2.0)==1.5, "sphere S/V is exactly 3/r");
	Near(ProlateSurfaceToVolume(0.25,1.0), 10.0*ProlateSurfaceToVolume(2.5,10.0), 2e-15, "axis scaling gives inverse length");
	Near(ProlateSurfaceToVolume(1.0,std::nextafter(1.0,2.0)), 3.0, 5e-16, "near-sphere expression has continuous finite limit");
	Near(ProlateSurfaceToVolume(1.0,largest), 3.0*Pi/4.0, 2e-15, "slender spheroid approaches 3*pi/(4*a)");
	// 90-decimal reference of 3/2*(r+asin(sqrt(1-r*r))/sqrt(1-r*r)),
	// r=10^-8. Evaluating asin after rounding eccentricity loses the angle.
	Near(ProlateSurfaceToVolume(1.0,1e8),2.3561944901923450467,1e-15,"slender spheroid preserves the small complementary angle");
	Near(GeometricEncounterRate(ProlateSurfaceToVolume(2.0,2.0),0.2),0.075,2e-15,"sphere encounter rate is 3*v/(4*r)");
	Check(GeometricEncounterRate(largest,0.0)==0.0,"zero volume eliminates geometric events exactly");
	Near(GeometricEncounterRate(largest,smallest),largest*smallest/4.0,2e-15,"tiny fraction does not vanish before large S/V compensates");
	Check(!SampleExponentialFreePath(0.0,0.25),"zero rate is explicit no-event");
	Check(SampleExponentialFreePath(2.0,0.0).value()==0.0,"zero uniform gives zero distance at positive rate");
	Near(SampleExponentialFreePath(2.0,0.5).value(),std::log(2.0)/2.0,2e-15,"free path median equals log(2)/rate");
	Near(SampleExponentialFreePath(1e-100,1e-200).value(),1e-100,2e-15,"log1p resolves tiny variates and reciprocal rate units");
	for (double x : {-1.0,-0.4,0.0,0.4,1.0}) Check(OrientationCosinePdf(x,2.0,2.0)==0.5,"sphere orientation is isotropic in cosine");
	for (double u : {0.0,0.125,0.5,0.875}) Check(SampleOrientationCosine(u,1.0,1.0)==2.0*u-1.0,"sphere inverse CDF is uniform cosine");
	Check(SampleOrientationCosine(0.0,1.0,2.0)==-1.0,"orientation inverse reaches lower endpoint exactly");
	Check(SampleOrientationCosine(0.5,1.0,2.0)==0.0,"orientation inverse median is zero");
	// Independent 90-decimal lower-tail quadratic in d=x+1:
	// u=(r*d+(1-r)*d*d/2)/(1+r), r=10^-8 and u=2^-55.
	Near(SampleOrientationCosine(0x1p-55,1e-8,1.0),-0.9999999975295889463,2e-16,"orientation inverse retains a tiny lower-tail probability");
	Check(SampleOrientationCosine(0.0,1e-8,1.0)==-1.0,"slender orientation lower endpoint remains exact");
	Check(SampleOrientationCosine(0.5,1e-8,1.0)==0.0,"slender orientation median remains exact");
	// Allow the quotient's binary64 rounding at these very small central values.
	const double centralTolerance = 4.0*std::numeric_limits<double>::epsilon();
	Near(SampleOrientationCosine(std::nextafter(0.5,0.0),1e-8,1.0),-5.5511151786369340875e-17,centralTolerance,"orientation inverse preserves the sample immediately below its median");
	Near(SampleOrientationCosine(std::nextafter(0.5,1.0),1e-8,1.0),1.1102230357273868483e-16,centralTolerance,"orientation inverse preserves the sample immediately above its median");
	for (double ratio : {1.0,0.5,1e-6,1e-100}) {
		Near(Integrate([&](double x){ return OrientationCosinePdf(x,ratio,1.0); },-1.0,1.0),1.0,2e-13,"orientation cosine PDF integrates to one");
		const double expectedSecond = (1.0+3.0*ratio)/(6.0*(1.0+ratio));
		Near(Integrate([&](double x){ return x*x*OrientationCosinePdf(x,ratio,1.0); },-1.0,1.0),expectedSecond,2e-13,"orientation analytic second moment matches independent quadrature");
		for (double u : {0.001,0.125,0.25,0.5,0.75,0.99,std::nextafter(1.0,0.0)})
			Near(OrientationCdf(SampleOrientationCosine(u,ratio,1.0),ratio),u,2e-12,"orientation inverse CDF inverts independent antiderivative");
	}
	Check(IsExponentialForwardDelta(0.0),"zero scale identifies a delta explicitly");
	Check(!IsExponentialForwardDelta(1e-100),"positive tiny scale remains a continuous distribution");
	const auto delta = TrySampleExponentialForward(0.0,0.9,0.9,0.9);
	Check(delta && delta->isForwardDelta && delta->thetaRadians==0.0,"zero-scale sample is exactly forward delta");
	const auto exactForward = TrySampleExponentialForward(1.0,0.0,0.0,0.99);
	Check(exactForward && !exactForward->isForwardDelta && exactForward->thetaRadians==0.0,"continuous proposal endpoint uses sinc(0)=1");
	Check(!TrySampleExponentialForward(2.0,0.9,0.9,0.0),"beyond-pi gamma proposal is rejected after one trial");
	Check(!TrySampleExponentialForward(1.0,0.8,0.1,0.99),"sinc rejection is distinct from transport termination");
	for (double scale : {0.01,0.1,1.0,10.0,100.0}) {
		const double independentZ = Integrate([&](double theta){ return std::exp(-theta/scale)*std::sin(theta); },0.0,Pi);
		Near(ExponentialForwardNormalization(scale),independentZ,5e-9,"forward Z matches independent integral");
		Near(Integrate([&](double theta){ return ExponentialForwardPolarPdf(theta,scale); },0.0,Pi),1.0,5e-9,"forward polar PDF is normalized with sin(theta) measure");
	}
	Near(ExponentialForwardNormalization(largest),2.0,2e-15,"large scale normalization tends to two without squaring overflow");
	Near(ExponentialForwardPolarPdf(Pi/2.0,largest),0.5,2e-15,"large scale polar density tends to sin(theta)/2");
	Near(ExponentialForwardPolarPdf(1e-200,1e-200),std::exp(-1.0)*1e200,2e-12,"log normalization preserves finite PDF when Z underflows");
	Check(ExponentialForwardPolarPdf(0.0,1.0)==0.0 && ExponentialForwardPolarPdf(Pi,1.0)==0.0,"continuous polar PDF has exact zero endpoints");
	Check(RayleighRate(1.0,1.0,1.0,1.0)==0.0,"matched indices eliminate fiber event rate exactly");
	Check(RayleighRate(largest,smallest,0.0,2.0)==0.0,"inactive fiber rate avoids intermediate overflows");
	const double rayleigh = RayleighRate(0.1,0.5,0.2,2.0);
	// Independent unreduced printed factors, valid here without extreme powers.
	const double printed = (128.0*std::pow(Pi,5)*std::pow(0.1,6)*0.2/(3.0*std::pow(0.5,4)))
		*(3.0/(4.0*Pi*std::pow(0.1,3)))*std::pow(3.0/5.0,2);
	Near(rayleigh,printed,3e-15,"Rayleigh rate follows printed +1 contrast denominator");
	Near(RayleighRate(0.2,0.5,0.2,2.0),8.0*rayleigh,3e-15,"Rayleigh scales cubically with radius");
	Near(RayleighRate(0.1,1.0,0.2,2.0),rayleigh/16.0,3e-15,"Rayleigh scales as inverse wavelength fourth power");
	Near(RayleighRate(0.1,0.5,0.4,2.0),2.0*rayleigh,3e-15,"Rayleigh scales linearly with volume fraction");
	Near(RayleighRate(1e100,1e75,0.2,2.0),32.0*std::pow(Pi,4)*0.2*0.36,5e-15,"Rayleigh preserves finite result across overflowing intermediate powers");
	Near(RayleighRate(1.0,1.0,1.0,largest),32.0*std::pow(Pi,4),3e-15,"huge finite index ratio has finite unit-contrast limit");
	Near(Integrate([](double x){ return RayleighCosinePdf(x); },-1.0,1.0),1.0,2e-13,"Rayleigh cosine PDF integrates to one");
	Near(Integrate([](double x){ return x*x*RayleighCosinePdf(x); },-1.0,1.0),0.4,2e-13,"Rayleigh analytic cosine second moment equals 2/5");
	Check(TrySampleRayleighCosine(0.5,0.5).value()==0.0,"Rayleigh acceptance equality is accepted");
	Check(!TrySampleRayleighCosine(0.5,0.75),"Rayleigh single-trial rejection is explicit");
	// Invalid inputs and explicit numerical failure, including inactive limits.
	for (double bad : {-1.0,0.0,nan,infinity}) {
		Throws<std::invalid_argument>([&]{ ProlateSurfaceToVolume(bad,1.0); },"invalid spheroid minor axis is rejected");
		Throws<std::invalid_argument>([&]{ RayleighRate(1.0,bad,0.0,1.0); },"inactive fiber still validates wavelength");
		Throws<std::invalid_argument>([&]{ ExponentialForwardNormalization(bad); },"continuous normalization requires finite positive scale");
	}
	for (double bad : {-0.1,1.0,nan,infinity}) {
		Throws<std::invalid_argument>([&]{ SampleExponentialFreePath(0.0,bad); },"inactive free-path clock still validates uniform");
		Throws<std::invalid_argument>([&]{ SampleOrientationCosine(bad,1.0,2.0); },"orientation rejects invalid uniform");
		Throws<std::invalid_argument>([&]{ TrySampleExponentialForward(0.0,0.0,bad,0.0); },"delta sampler still validates variates");
		Throws<std::invalid_argument>([&]{ TrySampleRayleighCosine(0.0,bad); },"Rayleigh rejects invalid acceptance variate");
	}
	Throws<std::invalid_argument>([]{ ProlateSurfaceToVolume(2.0,1.0); },"oblate axes are outside prolate domain");
	Throws<std::invalid_argument>([]{ OrientationCosinePdf(1.01,1.0,2.0); },"orientation rejects cosine outside support");
	Throws<std::invalid_argument>([]{ RayleighCosinePdf(-1.01); },"Rayleigh rejects cosine outside support");
	Throws<std::invalid_argument>([]{ ExponentialForwardPolarPdf(1.0,0.0); },"delta has no finite continuous PDF");
	Throws<std::invalid_argument>([]{ ExponentialForwardPolarPdf(-1.0,1.0); },"negative polar angle is rejected");
	Throws<std::invalid_argument>([]{ GeometricEncounterRate(1.0,1.01); },"volume fraction is not a percentage");
	Throws<std::invalid_argument>([]{ RayleighRate(1.0,1.0,-0.1,2.0); },"negative fiber fraction is rejected");
	Throws<std::invalid_argument>([]{ RayleighRate(1.0,1.0,0.0,0.0); },"inactive fiber still rejects zero index ratio");
	Throws<std::invalid_argument>([&]{ RayleighCosinePdf(nan); },"Rayleigh PDF rejects nonfinite cosine");
	Throws<std::invalid_argument>([&]{ IsExponentialForwardDelta(infinity); },"delta query rejects infinite scale");
	Throws<std::invalid_argument>([&]{ OrientationCosinePdf(0.0,1.0,infinity); },"orientation PDF rejects infinite major axis");
	Throws<std::invalid_argument>([]{ SampleExponentialFreePath(-1.0,0.0); },"negative rate is rejected");
	Throws<std::overflow_error>([&]{ ProlateSurfaceToVolume(smallest,smallest); },"unrepresentable S/V reports overflow");
	Throws<std::overflow_error>([&]{ SampleExponentialFreePath(smallest,0.5); },"unrepresentable distance reports overflow");
	Throws<std::underflow_error>([&]{ SampleExponentialFreePath(largest,smallest); },"positive vanishing distance reports underflow");
	Throws<std::overflow_error>([&]{ RayleighRate(largest,smallest,1.0,2.0); },"unrepresentable Rayleigh rate reports overflow");
	Throws<std::underflow_error>([&]{ RayleighRate(smallest,largest,1.0,2.0); },"positive vanishing Rayleigh rate reports underflow");
	Throws<std::underflow_error>([&]{ ExponentialForwardNormalization(smallest); },"unrepresentable positive normalization is explicit");
	// Secondary statistical controls, fixed RNG seeds and bounded trial counts.
	// Every sampler call consumes one proposal. Six standard errors constrain
	// accepted count and moments against independent integrals/analytic moments.
	std::mt19937_64 engine(0x48594c494f53ULL);
	auto uniform = [&]{ return static_cast<double>(engine() >> 11)*0x1.0p-53; };
	constexpr int trials = 200000;
	for (double scale : {0.05,0.5,2.0}) {
		int accepted = 0; double sum = 0.0; double sumSquares = 0.0;
		for (int i=0; i<trials; ++i) {
			const double u1 = uniform(), u2 = uniform(), u3 = uniform();
			const auto sample = TrySampleExponentialForward(scale,u1,u2,u3);
			if (sample) { ++accepted; sum += sample->thetaRadians; sumSquares += sample->thetaRadians*sample->thetaRadians; }
		}
		const double z = Integrate([&](double t){ return std::exp(-t/scale)*std::sin(t); },0.0,Pi);
		const double probability = z/(scale*scale);
		Check(std::abs(accepted-trials*probability) <= 6.0*std::sqrt(trials*probability*(1.0-probability))+1.0,"gamma proposal acceptance matches Z/scale^2 within six sigma");
		const double expected = Integrate([&](double t){ return t*std::exp(-t/scale)*std::sin(t)/z; },0.0,Pi);
		const double second = Integrate([&](double t){ return t*t*std::exp(-t/scale)*std::sin(t)/z; },0.0,Pi);
		const double fourth = Integrate([&](double t){ return t*t*t*t*std::exp(-t/scale)*std::sin(t)/z; },0.0,Pi);
		Check(accepted>0,"bounded forward experiment accepted samples");
		if (accepted>0) {
			Check(std::abs(sum/accepted-expected) <= 6.0*std::sqrt((second-expected*expected)/accepted),"forward accepted mean matches independent quadrature within six sigma");
			Check(std::abs(sumSquares/accepted-second) <= 6.0*std::sqrt((fourth-second*second)/accepted),"forward second moment matches independent quadrature within six sigma");
		}
	}
	int accepted = 0; double sum = 0.0, sumSquares = 0.0;
	for (int i=0; i<trials; ++i) {
		const double proposal = uniform(), accept = uniform();
		const auto sample = TrySampleRayleighCosine(proposal,accept);
		if (sample) { ++accepted; sum += *sample; sumSquares += (*sample)*(*sample); }
	}
	Check(std::abs(accepted-trials*(2.0/3.0)) <= 6.0*std::sqrt(trials*2.0/9.0),"Rayleigh rejection acceptance is 2/3 within six sigma");
	Check(accepted>0,"bounded Rayleigh experiment accepted samples");
	if (accepted>0) {
		Check(std::abs(sum/accepted) <= 6.0*std::sqrt(0.4/accepted),"Rayleigh accepted cosine mean is zero within six sigma");
		Check(std::abs(sumSquares/accepted-0.4) <= 6.0*std::sqrt((9.0/35.0-0.16)/accepted),"Rayleigh accepted second moment is 2/5 within six sigma");
	}
	if (failures) return 1;
	std::cout << "HyLIoSOpticsTest: all checks passed\n";
	return 0;
}

} // namespace Suite_HyLIoSOpticsTest

// ============================================================================
//  Sub-suite: HyLIoSOpticalDataTest (from HyLIoSOpticalDataTest.cpp)
// ============================================================================
namespace Suite_HyLIoSOpticalDataTest {


using namespace RISE::HyLIoS;

namespace {
int failures = 0;
void Check(bool ok, const char* label) { if (!ok) { ++failures; std::cerr << "FAIL: " << label << '\n'; } else { std::cout << "ok: " << label << '\n'; } }
bool Near(double a, double b, double tol = 1e-12) { return std::isfinite(a) && std::isfinite(b) && std::abs(a-b) <= tol * std::max({1.0, std::abs(a), std::abs(b)}); }
template<class F> void Throws(F f, const char* label) { try { f(); Check(false, label); } catch (const std::exception&) {} }
Provenance Synthetic() { Provenance p; p.availability=Availability::Verified; p.source="TEST ONLY: synthetic analytic control"; p.sourceQuantity="synthetic coefficient"; p.sourceUnits="m^-1"; p.transformation="TEST ONLY: direct literal values"; p.checksum="TEST ONLY: in-test values"; p.uncertainty="TEST ONLY: exact analytic controls"; p.redistribution="not applicable; synthetic test data"; p.label="TEST ONLY: synthetic two-point curve"; p.measuredWavelengthRange="400..600 nm (synthetic)"; p.interpolationRationale="test exercises declared policy, not a fitted dataset"; return p; }
}

int Run() {
	Check(!Near(std::numeric_limits<double>::infinity(), 1.0), "comparison rejects nonfinite actual value");
	Check(!Near(1.0, std::numeric_limits<double>::infinity()), "comparison rejects nonfinite expected value");
	const double subnormal = std::numeric_limits<double>::denorm_min();
	Check(DecadicExtinctionToInverseMetres(subnormal, 0.003) == subnormal,
		"nonzero subnormal conversion uses binary64 rounding");
	Check(MeasuredAbsorptanceToInverseMetres(subnormal, 1.5) == subnormal,
		"nonzero subnormal absorptance conversion uses binary64 rounding");
	for (const auto quantity : {Quantity::AbsorptionPerMetre, Quantity::RefractiveIndex}) {
		auto constant = SpectralCurve::Create(quantity, Interpolation::Linear, {{1, subnormal}, {2, subnormal}}, Synthetic());
		Check(constant.Evaluate(1.5) == subnormal, "interpolation preserves constant subnormal [review-r1-interpolation]");
	}
	auto extremes = SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{1e-100,0},{1e300,1e300}}, Synthetic());
	// Here value/span is one to double precision, so value(x) = x - x0.
	Check(Near(extremes.Evaluate(1e-99)/9e-100, 1.0), "interpolation retains recoverable tiny ratio [review-r1-interpolation]");
	// Exact endpoints and linear midpoint oracle; synthetic data are not physiological defaults.
	auto linear = SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear,
		{{400, 2}, {600, 6}}, Synthetic());
	Check(Near(linear.Evaluate(400), 2), "linear curve returns exact first endpoint");
	Check(Near(linear.Evaluate(600), 6), "linear curve returns exact last endpoint");
	Check(Near(linear.Evaluate(500), 4), "linear curve midpoint equals analytic interpolation");
	linear.RequireCoverage(400, 600);
	Throws([&]{ linear.RequireCoverage(399, 600); }, "coverage validation rejects uncovered lower wavelength");
	Throws([&]{ linear.Evaluate(601); }, "lookup rejects extrapolation");
	Throws([&]{ linear.Evaluate(std::strtod("nan", nullptr)); }, "lookup rejects runtime NaN wavelength");

	auto logcurve = SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::LogLinear,
		{{400, 1}, {600, 100}}, Synthetic());
	Check(Near(logcurve.Evaluate(500), 10), "log-linear midpoint is geometric mean");
	Throws([&]{ SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::LogLinear, {{400,0},{600,1}}, Synthetic()); }, "log-linear curve rejects zero coefficient");
	Throws([&]{ SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{400,2}}, Synthetic()); }, "curve rejects duplicate wavelengths");
	Throws([&]{ SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{600,-1}}, Synthetic()); }, "absorption curve rejects negative coefficient");
	Throws([&]{ SpectralCurve::Create(Quantity::RefractiveIndex, Interpolation::Linear, {{400,1},{600,0}}, Synthetic()); }, "IOR curve rejects nonpositive index");
	Throws([&]{ SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{600,std::numeric_limits<double>::infinity()}}, Synthetic()); }, "curve rejects infinity data");

	Provenance absent; absent.label="TEST ONLY: absent synthetic constituent";
	auto missing = SpectralCurve::Missing(Quantity::AbsorptionPerMetre, absent);
	Throws([&]{ missing.RequireCoverage(400, 600); }, "active missing curve fails coverage validation");
	Throws([&]{ missing.Evaluate(500); }, "missing scientific lookup raises explicit diagnostic");

	Check(Near(DecadicExtinctionToInverseMetres(2.0, 0.5), std::log(10.0)*100.0), "decadic extinction applies ln(10), mol/L and cm-to-m once");
	Check(Near(DecadicExtinctionToInverseMetres(1e308, 1e-308), std::log(10.0)*100.0), "decadic conversion preserves finite reciprocal extreme inputs");
	Check(Near(NapierianInverseCentimetresToPerMetre(0.25), 25), "Napierian inverse cm converts to inverse m without ln(10)");
	Check(Near(MeasuredAbsorptanceToInverseMetres(0.5, 2.0), std::log(2.0)/2.0), "measured absorptance uses -log1p(-A)/metres");
	Throws([]{ MeasuredAbsorptanceToInverseMetres(1.0, 1.0); }, "100 percent absorptance is rejected as finite measurement");
	Throws([]{ MeasuredAbsorptanceToInverseMetres(std::nextafter(1.0, 0.0), std::numeric_limits<double>::denorm_min()); }, "absorptance conversion rejects overflow instead of returning infinity");
	Throws([]{ MeasuredAbsorptanceToInverseMetres(0.2, 0.0); }, "absorptance conversion rejects zero path");
	Throws([]{ DecadicExtinctionToInverseMetres(-1, 1); }, "decadic conversion rejects negative extinction");
	Throws([]{ DecadicExtinctionToInverseMetres(std::numeric_limits<double>::max(), std::numeric_limits<double>::max()); }, "decadic conversion detects overflow");
	Throws([]{ NapierianInverseCentimetresToPerMetre(std::numeric_limits<double>::max()); }, "Napierian conversion detects overflow");
	Throws([]{ DecadicExtinctionToInverseMetres(std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::denorm_min()); }, "decadic conversion detects positive underflow");
	Throws([]{ MeasuredAbsorptanceToInverseMetres(std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::max()); }, "absorptance conversion detects positive underflow");
	Check(DecadicExtinctionToInverseMetres(std::numeric_limits<double>::max(), 0.0) == 0.0, "zero concentration returns exact zero without intermediate overflow");
	Check(MeasuredAbsorptanceToInverseMetres(1e-300, 1.0) > 0.0, "tiny positive absorptance remains numerically resolved by log1p");
	Throws([]{ SpectralCurve::Create(static_cast<Quantity>(99), Interpolation::Linear, {{400,1},{600,2}}, Synthetic()); }, "curve rejects invalid quantity enum");
	Throws([]{ SpectralCurve::Create(Quantity::AbsorptionPerMetre, static_cast<Interpolation>(99), {{400,1},{600,2}}, Synthetic()); }, "curve rejects invalid interpolation enum");
	Throws([]{ auto p=Synthetic(); p.availability=static_cast<Availability>(99); SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{600,2}}, p); }, "curve rejects invalid availability enum");
	Throws([]{ auto p=Synthetic(); p.checksum.clear(); SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{600,2}}, p); }, "active curve rejects incomplete provenance");
	Throws([]{ SpectralCurve::Missing(static_cast<Quantity>(99), {}); }, "missing curve rejects invalid quantity enum");
	auto movedFrom = SpectralCurve::Create(Quantity::AbsorptionPerMetre, Interpolation::Linear, {{400,1},{600,2}}, Synthetic());
	auto movedTo = std::move(movedFrom);
	Check(Near(movedTo.Evaluate(500), 1.5), "moved-to curve retains valid data");
	Throws([&]{ movedFrom.Evaluate(500); }, "moved-from curve fails explicitly");
	Throws([&]{ movedFrom.RequireCoverage(400, 600); }, "moved-from curve coverage fails explicitly");
	if (failures) return 1;
	std::cout << "HyLIoSOpticalDataTest: all checks passed\n";
	return 0;
}

} // namespace Suite_HyLIoSOpticalDataTest

// ============================================================================
//  Sub-suite: HyLIoSSpectralTest (from HyLIoSSpectralTest.cpp)
// ============================================================================
namespace Suite_HyLIoSSpectralTest {
//////////////////////////////////////////////////////////////////////
//
//  HyLIoSSpectralTest.cpp - P5 spectral transport & HWSS per-lane
//    delegation tests for HyLIoSSkinMaterial:
//    1. Direct camera hit on a wavelength-varying HyLIoSSkinMaterial:
//       IntegrateRayHWSS per-lane delegation agrees with IntegrateRayNM
//       at every wavelength in the bundle (450, 550, 650, 720 nm).
//    2. Mid-path bounce hit (camera -> perfect mirror -> HyLIoS ->
//       constant spectral environment): IntegrateRayHWSS mid-path
//       delegation agrees with IntegrateRayNM and preserves prior
//       throughput across all lanes.
//    3. Out-of-band bundles return finite zero radiance without NaN/Inf.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::HyLIoS;

namespace {

int gFailures = 0;

void Check( const bool cond, const std::string& msg )
{
	if( !cond ) {
		++gFailures;
		std::cerr << "FAIL: " << msg << "\n";
	}
}

void RelNear( const double actual, const double expected, const double relTol, const double absTol, const std::string& msg )
{
	const double tol = std::max( absTol, relTol * std::fabs( expected ) );
	if( !std::isfinite( actual ) || std::fabs( actual - expected ) > tol ) {
		++gFailures;
		std::cerr << "FAIL: " << msg << " (actual=" << actual << ", expected=" << expected
				  << ", tol=" << tol << ")\n";
	}
}

struct TempDirGuard
{
	std::filesystem::path dir;
	explicit TempDirGuard( const char* tag )
	{
		dir = std::filesystem::temp_directory_path() / ( std::string( "rise_hylios_spec_" ) + tag + "_" + std::to_string( std::rand() ) );
		std::filesystem::create_directories( dir );
	}
	~TempDirGuard()
	{
		std::error_code ec;
		std::filesystem::remove_all( dir, ec );
	}
};

LocalAssetRecord EncodeMap( const double val, const char* tag )
{
	using V = RISE::RISECBOR64::Value;
	LocalAssetRecord out;
	std::string err;
	const V m = V::MapValue( {
		{ "actual", V::Float( val ) },
		{ "revision", V::String( tag ) }
	} );
	if( !RISE::RISECBOR64::Encode( m, out, &err ) ) {
		throw std::runtime_error( err );
	}
	return out;
}

std::string WriteDispersiveAnalyticAsset(
	const std::filesystem::path& path,
	const std::vector<double>& wavelengths,
	const std::vector<double>& diffusePerWl,
	const std::vector<double>& mirrorPerWl,
	LocalAssetSemanticIdentity& outSemantic
	)
{
	const LocalAssetRecord rec = EncodeMap( 1.0, "dispersive_fixture_v1" );
	outSemantic = {
		rec, rec, rec, rec, rec, rec, rec, rec, rec,
		wavelengths.front(), wavelengths.back()
	};

	LocalAssetDefinition def;
	def.semantic = outSemantic;
	def.production = {
		"analytic_oracle_v1", "hylios_angular_lineage_v1", "analog_v1",
		"index_mapping_v1", "analytic_stats_v1",
		9ULL, 16ULL, 2ULL, 32ULL, 512ULL, rec, rec
	};
	def.response.incident = { { 0.0, 0.5, 1.0 }, { 0.0, LocalResponsePi, LocalResponseTwoPi } };
	def.response.outgoing = { { 0.0, 0.5, 1.0 }, { 0.0, LocalResponsePi, LocalResponseTwoPi } };
	def.response.wavelengthNm = wavelengths;

	const std::size_t nIn = 4, nOut = 4, nWl = wavelengths.size();
	def.response.continuous.assign( nIn * nOut * nWl, 0.0 );
	def.response.mirror.assign( nIn * nWl, 0.0 );
	for( std::size_t k = 0; k < nWl; ++k ) {
		for( std::size_t wi = 0; wi < nIn; ++wi ) {
			def.response.mirror[k * nIn + wi] = mirrorPerWl[k];
			for( std::size_t wo = 0; wo < nOut; ++wo ) {
				def.response.continuous[( k * nIn + wi ) * nOut + wo] = diffusePerWl[k] / LocalResponsePi;
			}
		}
	}

	def.normalIncidenceGuide.resize( nWl, 0.0 );
	for( std::size_t k = 0; k < nWl; ++k ) {
		def.normalIncidenceGuide[k] = diffusePerWl[k] + mirrorPerWl[k];
	}

	SaveLocalResponseAsset( path.string(), def );
	return path.string();
}

void TestFirstHitAndMidPathHWSSDelegation()
{
	TempDirGuard tmp( "hwss" );
	const std::vector<double> wls  = { 450.0, 550.0, 650.0, 720.0 };
	const std::vector<double> diff = { 0.15,  0.40,  0.75,  0.55  };
	const std::vector<double> mirr = { 0.05,  0.04,  0.03,  0.02  };
	LocalAssetSemanticIdentity sem;
	const std::string assetPath = WriteDispersiveAnalyticAsset( tmp.dir / "disp.hylios", wls, diff, mirr, sem );

	IJob* pJobI = 0;
	RISE_CreateJob( &pJobI );
	Job* pJob = dynamic_cast<Job*>( pJobI );

	const double loc[3] = { 0, 0, 2 }, look[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
	const double oriZero[3] = { 0, 0, 0 }, targetZero[2] = { 0, 0 };
	pJob->SetFilm( 16, 16, 1.0 );
	pJob->AddPinholeCamera( "cam", loc, look, up, 0.8, 0.0, 0.0, 0.0, oriZero, targetZero );

	pJob->AddBoxGeometry( "skin_slab", 20.0, 20.0, 0.2 );
	HyLIoSSkinMaterialConfig cfg;
	cfg.responseAssetPath = assetPath.c_str();
	cfg.useStandaloneAssetCodec = true;
	cfg.explicitSemanticIdentity = &sem;
	Check( pJob->AddHyLIoSSkinMaterial( "skin_disp", cfg ), "AddHyLIoSSkinMaterial dispersive" );
	const double posSkin[3] = { 0, 0, -0.1 }, scaOne[3] = { 1, 1, 1 };
	pJob->AddObject( "skin_obj", "skin_slab", "skin_disp", 0, 0, RadianceMapConfig(), posSkin, oriZero, scaOne, true, true );

	// Constant white environment map
	UniformColorPainter* pEnvPainter = new UniformColorPainter( RISEPel( 1.0, 1.0, 1.0 ) );
	RadianceMap* pEnvMap = new RadianceMap( *pEnvPainter, 1.0 );
	pJob->SetGlobalRadianceMap( pEnvMap );

	IScenePriv* pScene = pJob->GetScene();
	pScene->GetObjects()->PrepareForRendering();

	std::vector<IShaderOp*> emptyOps;
	StandardShader* pDefShader = new StandardShader( emptyOps );
	RayCaster* pCaster = new RayCaster( true, 8, *pDefShader, true );
	pCaster->AttachScene( pScene );

	PathTracingIntegrator* pIntegrator = new PathTracingIntegrator(
		ManifoldSolverConfig(), StabilityConfig() );

	const IRadianceMap* pEnv = pScene->GetGlobalRadianceMap();
	Check( pEnv != 0, "Global radiance map present" );

	// 1. Direct camera hit on HyLIoS
	const Ray camRay( Point3( 0, 0, 2 ), Vector3( 0, 0, -1 ) );
	const int N = 400;
	double sumNM[4] = { 0, 0, 0, 0 };
	double sumHWSS[4] = { 0, 0, 0, 0 };

	SampledWavelengths swl;
	for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
		swl.lambda[i] = wls[i];
		swl.pdf[i] = 1.0;
		swl.terminated[i] = false;
	}

	for( int s = 0; s < N; ++s ) {
		RandomNumberGenerator rngNM( 1000u + static_cast<unsigned int>( s ) );
		IndependentSampler smpNM( rngNM );
		RuntimeContext rcNM( rngNM, RuntimeContext::PASS_NORMAL, false );
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			sumNM[i] += pIntegrator->IntegrateRayNM( rcNM, nullRasterizerState, camRay, wls[i], *pScene, *pCaster, smpNM, pEnv );
		}

		RandomNumberGenerator rngHW( 20000u + static_cast<unsigned int>( s ) );
		IndependentSampler smpHW( rngHW );
		RuntimeContext rcHW( rngHW, RuntimeContext::PASS_NORMAL, false );
		SampledWavelengths swlCopy = swl;
		Scalar res[SampledWavelengths::N] = { 0 };
		pIntegrator->IntegrateRayHWSS( rcHW, nullRasterizerState, camRay, swlCopy, *pScene, *pCaster, smpHW, pEnv, res );
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			Check( std::isfinite( res[i] ), "First-hit HWSS lane finite" );
			sumHWSS[i] += res[i];
		}
	}

	const Ray envProbeRay( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );
	for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
		const double meanNM = sumNM[i] / N;
		const double meanHW = sumHWSS[i] / N;
		const double envL = pEnv->GetRadianceNM( envProbeRay, nullRasterizerState, wls[i] );
		const double expected = ( diff[i] + mirr[i] ) * envL;
		RelNear( meanNM, expected, 0.12, 0.02, "First-hit NM matches expected R(" + std::to_string( int( wls[i] ) ) + ")" );
		RelNear( meanHW, expected, 0.12, 0.02, "First-hit HWSS matches expected R(" + std::to_string( int( wls[i] ) ) + ")" );
		RelNear( meanHW, meanNM,   0.12, 0.02, "First-hit HWSS agrees with NM at " + std::to_string( int( wls[i] ) ) + " nm" );
	}

	// 2. Out-of-band bundle returns finite zero
	{
		SampledWavelengths oobSwl;
		const double oobWls[4] = { 200.0, 220.0, 240.0, 260.0 };
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			oobSwl.lambda[i] = oobWls[i];
			oobSwl.pdf[i] = 1.0;
			oobSwl.terminated[i] = false;
		}
		RandomNumberGenerator rng( 777u );
		IndependentSampler smp( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		Scalar res[SampledWavelengths::N] = { 0 };
		pIntegrator->IntegrateRayHWSS( rc, nullRasterizerState, camRay, oobSwl, *pScene, *pCaster, smp, pEnv, res );
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			Check( std::isfinite( res[i] ) && res[i] == 0.0, "Out-of-band HWSS lane == 0" );
		}
	}

	// 3. Bounce-2 mid-path delegation (mirror -> HyLIoS -> env)
	const double mirrorRefl[3] = { 0.6, 0.6, 0.6 };
	pJob->AddUniformColorPainter( "mirror_p", mirrorRefl, "Rec709RGB_Linear" );
	pJob->AddPerfectReflectorMaterial( "mirror_m", "mirror_p" );
	pJob->AddBoxGeometry( "mirror_box", 4.0, 4.0, 0.2 );
	const double posMirror[3] = { 0, 0, 4.1 };
	pJob->AddObject( "mirror_obj", "mirror_box", "mirror_m", 0, 0, RadianceMapConfig(), posMirror, oriZero, scaOne, true, true );
	pScene->GetObjects()->InvalidateSpatialStructure();
	pScene->GetObjects()->PrepareForRendering();
	pCaster->AttachScene( pScene );

	const Ray bounceRay( Point3( 0, 0, 2 ), Vector3( 0, 0, 1 ) );
	double sumB2NM[4] = { 0, 0, 0, 0 };
	double sumB2HW[4] = { 0, 0, 0, 0 };
	for( int s = 0; s < N; ++s ) {
		RandomNumberGenerator rngNM( 50000u + static_cast<unsigned int>( s ) );
		IndependentSampler smpNM( rngNM );
		RuntimeContext rcNM( rngNM, RuntimeContext::PASS_NORMAL, false );
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			sumB2NM[i] += pIntegrator->IntegrateRayNM( rcNM, nullRasterizerState, bounceRay, wls[i], *pScene, *pCaster, smpNM, pEnv );
		}

		RandomNumberGenerator rngHW( 90000u + static_cast<unsigned int>( s ) );
		IndependentSampler smpHW( rngHW );
		RuntimeContext rcHW( rngHW, RuntimeContext::PASS_NORMAL, false );
		SampledWavelengths swlCopy = swl;
		Scalar res[SampledWavelengths::N] = { 0 };
		pIntegrator->IntegrateRayHWSS( rcHW, nullRasterizerState, bounceRay, swlCopy, *pScene, *pCaster, smpHW, pEnv, res );
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			Check( std::isfinite( res[i] ), "Bounce-2 HWSS lane finite" );
			sumB2HW[i] += res[i];
		}
	}

	for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
		const double meanNM = sumB2NM[i] / N;
		const double meanHW = sumB2HW[i] / N;
		Check( meanNM > 0.05 && meanHW > 0.05, "Bounce-2 positive radiance at " + std::to_string( int( wls[i] ) ) + " nm" );
		RelNear( meanHW, meanNM, 0.14, 0.02, "Bounce-2 HWSS agrees with NM at " + std::to_string( int( wls[i] ) ) + " nm" );
	}
	Check( ( sumB2HW[2] / N ) > 2.5 * ( sumB2HW[0] / N ), "Bounce-2 HWSS preserves strong spectral dispersion (650nm >> 450nm)" );

	safe_release( pIntegrator );
	safe_release( pCaster );
	safe_release( pDefShader );
	safe_release( pEnvMap );
	safe_release( pEnvPainter );
	safe_release( pJobI );
}

} // namespace

int Run()
{
	TestFirstHitAndMidPathHWSSDelegation();

	if( gFailures == 0 ) {
		std::cout << "HyLIoSSpectralTest: ALL PASSED\n";
		return 0;
	}
	std::cerr << "HyLIoSSpectralTest: " << gFailures << " FAILURES\n";
	return 1;
}

} // namespace Suite_HyLIoSSpectralTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "HyLIoSOpticsTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSOpticsTest] ---\n");
		const int rc = Suite_HyLIoSOpticsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSOpticsTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HyLIoSOpticalDataTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSOpticalDataTest] ---\n");
		const int rc = Suite_HyLIoSOpticalDataTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSOpticalDataTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HyLIoSSpectralTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSSpectralTest] ---\n");
		const int rc = Suite_HyLIoSSpectralTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSSpectralTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== HyLIoSOpticsSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
