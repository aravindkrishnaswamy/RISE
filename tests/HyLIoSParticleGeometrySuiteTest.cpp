//////////////////////////////////////////////////////////////////////
//
//  HyLIoSParticleGeometrySuiteTest.cpp
//  Consolidated HyLIoS particle geometry, overlap predicate, and surface boundary tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Materials/HyLIoS/HyLIoSParticleGeometry.h"
#include <algorithm>
#include <cmath>
#include <cfenv>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include "../src/Library/Materials/HyLIoS/HyLIoSParticleOverlap.h"
#include <cstdint>
#include "../src/Library/Materials/HyLIoS/HyLIoSSurfaceBoundary.h"

// ============================================================================
//  Sub-suite: HyLIoSParticleGeometryTest (from HyLIoSParticleGeometryTest.cpp)
// ============================================================================
namespace Suite_HyLIoSParticleGeometryTest {


using namespace RISE::HyLIoS;
namespace {
constexpr double Pi = 3.141592653589793238462643383279502884;
int failures = 0;
void Check(bool condition, const char* contract) {
	if (!condition) { ++failures; std::cerr << "FAIL: " << contract << '\n'; }
}
void Near(double actual, double expected, double tolerance, const char* contract) {
	const double scale = std::max(std::abs(actual),std::abs(expected));
	if (!std::isfinite(actual) || !std::isfinite(expected) || std::abs(actual-expected) > tolerance*scale) {
		++failures; std::cerr.precision(17);
		std::cerr << "FAIL: " << contract << ": actual=" << actual << ", expected=" << expected << '\n';
	}
}
void Absolute(double actual, double expected, double tolerance, const char* contract) {
	Check(std::isfinite(actual) && std::abs(actual-expected) <= tolerance,contract);
}
ParticleVector Add(ParticleVector a, ParticleVector b) { return {a.x+b.x,a.y+b.y,a.z+b.z}; }
ParticleVector Scale(ParticleVector a, double s) { return {a.x*s,a.y*s,a.z*s}; }
double Dot(ParticleVector a, ParticleVector b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
double Length(ParticleVector a) { return std::hypot(a.x,a.y,a.z); }
ParticleVector Unit(ParticleVector a) { return Scale(a,1.0/Length(a)); }
void VectorNear(ParticleVector a, ParticleVector b, double tolerance, const char* contract) {
	Check(Length(Add(a,Scale(b,-1))) <= tolerance*std::max(Length(a),Length(b)),contract);
}
template<class Exception, class F> void Throws(F operation, const char* contract) {
	try { operation(); Check(false,contract); }
	catch (const Exception&) {}
	catch (const std::exception& error) { ++failures; std::cerr << "FAIL: " << contract << ": wrong exception " << error.what() << '\n'; }
}
// Independent implicit-quadric oracle. It uses the original particle axis and
// inverse-squared metric, with no projected frame or silhouette construction.
// Restrict this reference to ordinary, well-conditioned magnitudes; analytic
// identities below cover the cancellation/range boundaries this naive solver
// cannot certify (long double has binary64 precision on some targets).
struct ReferenceChord { long double entry,exit; };
ReferenceChord Reference(const ProlateParticle& p, ParticleVector origin, ParticleVector direction) {
	const ParticleVector n=Unit(p.axis), d=Unit(direction);
	const long double a=p.semiMinorMetres,b=p.semiMajorMetres;
	const auto metric=[&](ParticleVector x, ParticleVector y) {
		const long double xn=static_cast<long double>(x.x)*n.x+static_cast<long double>(x.y)*n.y+static_cast<long double>(x.z)*n.z;
		const long double yn=static_cast<long double>(y.x)*n.x+static_cast<long double>(y.y)*n.y+static_cast<long double>(y.z)*n.z;
		return (static_cast<long double>(x.x)*y.x+static_cast<long double>(x.y)*y.y+static_cast<long double>(x.z)*y.z)/(a*a)+(1/(b*b)-1/(a*a))*xn*yn;
	};
	const long double A=metric(d,d), B=metric(origin,d), C=metric(origin,origin)-1;
	const long double discriminant=B*B-A*C;
	Check(discriminant>0,"reference cases have two well-separated real roots");
	return {(-B-std::sqrt(discriminant))/A,(-B+std::sqrt(discriminant))/A};
}
ParticleVector Rotate(ParticleVector p) {
	// Nontrivial proper rotation from the unit quaternion (1,2,2,0)/3.
	// A cyclic coordinate permutation would miss some orientation mistakes.
	return {(p.x+8*p.y+4*p.z)/9,(8*p.x+p.y-4*p.z)/9,(-4*p.x+4*p.y-7*p.z)/9};
}
void SurfaceAndNormals(const ProlateParticle& p, const ParticleChord& chord) {
	const ParticleVector n=Unit(p.axis);
	for (int i=0;i<2;++i) {
		const ParticleVector point=i ? chord.exitPointMetres : chord.entryPointMetres;
		const ParticleVector normal=i ? chord.exitOutwardNormal : chord.entryOutwardNormal;
		const double axial=Dot(point,n);
		const ParticleVector transverse=Add(point,Scale(n,-axial));
		Near(Dot(transverse,transverse)/(p.semiMinorMetres*p.semiMinorMetres)+axial*axial/(p.semiMajorMetres*p.semiMajorMetres),1.0,2e-12,"endpoint lies on independent implicit spheroid");
		const ParticleVector gradient=Add(Scale(transverse,1.0/(p.semiMinorMetres*p.semiMinorMetres)),Scale(n,axial/(p.semiMajorMetres*p.semiMajorMetres)));
		VectorNear(normal,Unit(gradient),2e-12,"outward normal agrees with implicit gradient");
		Near(Length(normal),1.0,1e-14,"outward normal is unit length");
	}
}
}
int Run() {
	const ParticleVector z{0,0,1},x{1,0,0};
	const ProlateParticle sphere{2,2,z},prolate{2,5,z};
	const double largest=std::numeric_limits<double>::max(),smallest=std::numeric_limits<double>::denorm_min();
	const double nan=std::strtod("nan",nullptr),infinity=std::strtod("inf",nullptr);
	// Exact contracts and analytic limits first.
	Near(ProlateProjectedArea(sphere,{1,2,3}),4*Pi,5e-16,"sphere projected area is pi*r^2 for every direction");
	Near(ProlateProjectedArea(prolate,z),4*Pi,5e-16,"axial spheroid projection is the minor disk");
	Near(ProlateProjectedArea(prolate,x),10*Pi,5e-16,"transverse spheroid projection is pi*a*b");
	Near(ProlateProjectedArea(prolate,{3,0,4}),2*Pi*std::sqrt(11.56),1e-15,"oblique projection matches analytic orthographic ellipse");
	const auto sphereChord=IntersectProlateRay(sphere,{1,0,-3},{0,0,7});
	Check(sphereChord.has_value(),"sphere line through disk hits");
	if(sphereChord) {
		Near(sphereChord->entryDistanceMetres,3-std::sqrt(3.0),1e-15,"sphere entry distance is analytic");
		Near(sphereChord->exitDistanceMetres,3+std::sqrt(3.0),1e-15,"sphere exit distance is analytic");
		Near(sphereChord->chordLengthMetres,2*std::sqrt(3.0),1e-15,"sphere full chord is analytic");
		SurfaceAndNormals(sphere,*sphereChord);
	}
	for (ParticleVector d : {z,x}) {
		const auto chord=IntersectProlateRay(prolate,{0,0,0},d);
		Check(chord.has_value(),"inside origin has a forward boundary");
		if(chord) {
			const double radius=d.z==1 ? 5.0 : 2.0;
			Check(chord->entryDistanceMetres==-radius && chord->exitDistanceMetres==radius,"axial/transverse central roots have exact signed distances");
			Check(chord->chordLengthMetres==2*radius,"inside ray retains full chord rather than remaining distance");
			VectorNear(chord->entryOutwardNormal,Scale(d,-1),0,"central entry normal opposes direction");
			VectorNear(chord->exitOutwardNormal,d,0,"central exit normal follows direction");
		}
	}
	const auto axial=IntersectProlateRay(prolate,{1,0,-10},z);
	if(axial) Near(axial->chordLengthMetres,10*std::sqrt(0.75),1e-15,"off-axis axial chord is 2*b*sqrt(1-rho^2/a^2)");
	else Check(false,"off-axis axial chord exists");
	const auto transverse=IntersectProlateRay(prolate,{-8,0,3},x);
	if(transverse) Near(transverse->chordLengthMetres,3.2,1e-15,"off-axis transverse chord is 2*a*sqrt(1-z^2/b^2)");
	else Check(false,"off-axis transverse chord exists");
	Check(!IntersectProlateRay(prolate,{3,0,-10},z),"line beyond silhouette misses");
	Check(!IntersectProlateRay(prolate,{0,0,6},z),"complete chord behind ray origin misses");
	Check(!IntersectProlateRay({1e308,1e308,z},{0,0,1.7e308},z),"behind-ray rejection precedes unrepresentable full-chord construction");
	const auto tangent=IntersectProlateRay(prolate,{2,0,-3},z);
	Check(tangent && tangent->entryDistanceMetres==3 && tangent->exitDistanceMetres==3 && tangent->chordLengthMetres==0,"exact tangent is retained without epsilon");
	Check(!IntersectProlateRay({1,1,z},{1,smallest,0},z),"exact silhouette rim plus any nonzero second coordinate is outside despite squared underflow");
	const auto onSurface=IntersectProlateRay(prolate,{0,0,5},z);
	Check(onSurface && onSurface->exitDistanceMetres==0,"outward ray on exact surface retains zero-distance exit");
	Check(!IntersectProlateRay(prolate,{std::nextafter(2.0,3.0),0,-3},z),"one-ulp outside tangent is a miss without widened gate");
	const auto nearTangent=IntersectProlateRay(prolate,{std::nextafter(2.0,0.0),0,0},z);
	Check(nearTangent && nearTangent->chordLengthMetres>0,"one-ulp inside tangent retains positive true chord");
	if(nearTangent) Near(nearTangent->chordLengthMetres,10*std::sqrt((2-std::nextafter(2.0,0.0))/2*(1+std::nextafter(2.0,0.0)/2)),1e-15,"near-rim chord preserves factored complement");
	const auto far=IntersectProlateRay(sphere,{0,0,-1e100},z);
	Check(far && far->chordLengthMetres==4,"distant-origin root cancellation does not erase physical chord");
	for(double distance : {1e16,1e100}) {
		const auto oblique=IntersectProlateRay({1,1,z},{-distance,-2*distance,-4*distance},{1,2,4});
		Check(oblique && oblique->chordLengthMetres==2,"raw oblique central line retains diameter at distant origin");
		const double microscopic=1e-100;
		const auto rescaled=IntersectProlateRay({microscopic,microscopic,z},
			{-distance*microscopic,-2*distance*microscopic,-4*distance*microscopic},{1,2,4});
		Check(rescaled.has_value(),"raw oblique microscopic central line retains intersection under length rescaling");
		if(rescaled) Near(rescaled->chordLengthMetres,2*microscopic,1e-14,"raw oblique microscopic central line retains scaled diameter");
	}
	const double powerOfTwoDistance=0x1p54;
	const auto farOffset=IntersectProlateRay({5,5,z},
		{-powerOfTwoDistance,-2*powerOfTwoDistance,-4*powerOfTwoDistance+8},{1.1,2.2,4.4});
	Check(farOffset.has_value(),"compensated raw products retain noncentral far-line intersection");
	if(farOffset) Near(farOffset->chordLengthMetres,2*std::sqrt(25.0-320.0/21.0),2e-15,
		"compensated raw products retain exact eight-unit projected offset");
	const ParticleVector translatedCentre{32,-64,128},translatedOrigin{31,-66,124};
	const auto translatedMicroscopic=IntersectProlateRay({0x1p-40,0x1p-40,z},
		Add(translatedOrigin,Scale(translatedCentre,-1)),{1,2,4});
	Check(translatedMicroscopic && translatedMicroscopic->chordLengthMetres==0x1p-39,
		"particle-relative raw oblique projection preserves translated microscopic diameter");
	for(double major : {1.0,2.0}) {
		const auto extremeTangent=IntersectProlateRay({smallest,major,z},{-0.48*major,0,0.64*major},{0.8,0,0.6});
		if(extremeTangent && extremeTangent->chordLengthMetres==0)
			Absolute(Dot(extremeTangent->exitOutwardNormal,{0.8,0,0.6}),0,2e-15,"underflowing spheroid coefficients cannot produce a non-tangent tangent normal");
	}
	for(double major : {0x1p20,0x1p52,0x1p100}) {
		try {
		const ProlateParticle grazing{1,major,z};
		const ParticleVector rawDirection{1/major,0,1};
		const auto surfaceChord=IntersectProlateRay(grazing,{1,0,0},rawDirection);
		Check(surfaceChord && surfaceChord->exitDistanceMetres==0,"implicit surface deflation retains exact zero exit for long grazing chord");
		if(surfaceChord) {
			VectorNear(surfaceChord->entryPointMetres,{0,0,-major},0,"implicit surface deflation retains exact opposite pole");
			VectorNear(surfaceChord->entryOutwardNormal,{0,0,-1},0,"implicit surface deflation retains exact polar normal");
			Near(surfaceChord->chordLengthMetres,std::hypot(major,1.0),2e-15,"implicit surface chord length uses physical normalized-direction distance");
		}
		const auto reversedSurface=IntersectProlateRay(grazing,{-1,0,0},rawDirection);
		Check(reversedSurface && reversedSurface->entryDistanceMetres==0,"implicit surface deflation retains exact zero entry with opposite incidence");
		if(reversedSurface) VectorNear(reversedSurface->exitOutwardNormal,{0,0,1},0,"implicit surface deflation retains opposite-incidence polar normal");
		const double insideX=std::nextafter(1.0,0.0);
		const auto nearSurface=IntersectProlateRay(grazing,{insideX,0,0},rawDirection);
		Check(nearSurface.has_value(),"implicit near-surface inside origin retains grazing intersection");
		if(nearSurface) {
			const double mass=(1-insideX)*(1+insideX);
			const double expected=major*mass/(insideX+std::sqrt(1+mass))*std::hypot(1.0,1/major);
			Near(nearSurface->exitDistanceMetres,expected,3e-15,"implicit near-surface small root matches factored analytic Vieta oracle");
		}
		const auto midpoint=IntersectProlateRay(grazing,{0.5,0,-major/2},rawDirection);
		Check(midpoint.has_value(),"implicit inside-origin grazing chord retains intersection");
		if(midpoint) {
			VectorNear(midpoint->entryPointMetres,{0,0,-major},0,"implicit midpoint chord retains exact opposite pole");
			VectorNear(midpoint->entryOutwardNormal,{0,0,-1},0,"implicit midpoint chord retains exact polar normal");
			VectorNear(midpoint->exitPointMetres,{1,0,0},0,"implicit midpoint chord retains exact equator exit");
		}
		} catch(const std::range_error&) {
			Check(major>0x1p20,"ordinary grazing geometry stays inside supported uncertainty domain");
		}
	}
	for(double tangentMajor : {5.0,10.0}) for(ParticleVector tangentDirection : {ParticleVector{-4,3,0},ParticleVector{4,-3,0}}) {
		const auto ordinaryTangent=IntersectProlateRay({5,tangentMajor,z},{3,4,0},tangentDirection);
		Check(ordinaryTangent && ordinaryTangent->entryDistanceMetres==0 && ordinaryTangent->exitDistanceMetres==0,
			"raw implicit metric retains ordinary 3/4/5 tangent in either direction");
		if(ordinaryTangent) VectorNear(ordinaryTangent->entryOutwardNormal,{0.6,0.8,0},1e-15,"raw implicit tangent has analytic outward normal");
	}
	const auto arbitrarySphereAxis=IntersectProlateRay({5,5,{1,2,3}},{3,4,0},{-4,3,0});
	Check(arbitrarySphereAxis && arbitrarySphereAxis->exitDistanceMetres==0,"sphere tangent metric is independent of irrelevant authored axis");
	const auto exteriorTangent=IntersectProlateRay({1,1,z},{-1,1,-1},{1,0,1});
	Check(exteriorTangent && exteriorTangent->entryDistanceMetres==exteriorTangent->exitDistanceMetres && exteriorTangent->chordLengthMetres==0,
		"certified zero raw sphere discriminant retains one shared external tangent distance");
	if(exteriorTangent) Near(exteriorTangent->entryDistanceMetres,std::sqrt(2.0),2e-15,"external oblique sphere tangent has analytic physical distance");
	const auto skin=IntersectProlateRay({0.4e-6,1.2e-6,{1,2,3}},{0.1e-6,0,0},{0.3,0.4,0.5});
	Check(skin.has_value(),"physiological micron axes and ordinary aspect retain general intersection support");
	for(double major : {0x1p52,0x1p100}) {
		const double slope=0.7;
		Throws<std::range_error>([&]{ IntersectProlateRay({1,major,z},{slope/2,0,-major/2},{slope/major,0,1}); },
			"endpoint uncertainty rejects uncertifiable grazing polar normal");
	}
	const double supportedMajor=0x1p20,slope=0.7;
	const auto supportedGrazing=IntersectProlateRay({1,supportedMajor,z},{slope/2,0,-supportedMajor/2},{slope/supportedMajor,0,1});
	Check(supportedGrazing.has_value(),"bounded ordinary grazing aspect retains general intersection support");
	if(supportedGrazing) VectorNear(supportedGrazing->entryOutwardNormal,{0,0,-1},1e-9,"supported grazing normal agrees with analytic pole within its resolved precision");
	// Decimal100 oracles of the exact binary64 inputs below (from_float, not
	// decimal-rounded coordinates). Raw D is +2.839993017139124e-17 for the
	// upper child and -3.282252376674699e-17 for the lower child.
	const ParticleVector nearSphereDirection{0x1.0000000000001p-1,0,0x1.bb67ae8584cacp-1};
	const ParticleVector upperSphereOrigin{-0x1.3ffffffffffffp-1,0,-0x1.9520cd1372fe9p+0};
	const ParticleVector lowerSphereOrigin{upperSphereOrigin.x,0,-0x1.2a419a26e5fd2p-1};
	for(int power : {-20,0,20}) for(ParticleVector sphereAxis : {z,x,ParticleVector{1,2,3}}) {
		const double scale=std::ldexp(1.0,power);
		const ProlateParticle child{0.25*scale,0.25*scale,sphereAxis};
		const auto smallChord=IntersectProlateRay(child,Scale(upperSphereOrigin,scale),nearSphereDirection);
		Check(smallChord.has_value(),"exact positive raw sphere discriminant retains meaningful small chord");
		if(smallChord) {
			Near(smallChord->entryDistanceMetres,scale*1.6830126965630604844,2e-15,"external sphere entry matches exact-binary Decimal100 oracle");
			Near(smallChord->chordLengthMetres,scale*1.06583169724663806e-8,2e-14,"external sphere chord matches exact-binary Decimal100 oracle");
		}
		Check(!IntersectProlateRay(child,Scale(lowerSphereOrigin,scale),nearSphereDirection),"exact negative raw sphere discriminant remains a miss");
	}
	for(int power : {-20,20}) {
		const auto scaledDirection=IntersectProlateRay({0.25,0.25,z},upperSphereOrigin,Scale(nearSphereDirection,std::ldexp(1.0,power)));
		Check(scaledDirection.has_value(),"sphere raw direction power-of-two scaling preserves near-tangent hit");
		if(scaledDirection) Near(scaledDirection->chordLengthMetres,1.06583169724663806e-8,2e-14,"sphere physical small chord is independent of raw direction magnitude");
	}
	Throws<std::range_error>([&]{ IntersectProlateRay({1e-200,1e-200,z},{0,0,-1},z); },
		"external sphere unsupported exact-residual exponent domain fails explicitly");
	// Independent reference and rotation/scale/axis-sign covariance.
	std::mt19937_64 generator(0x82b43a6);
	std::uniform_real_distribution<double> uniform(0,1);
	for(int i=0;i<250;++i) {
		const ProlateParticle p{0.5,1.0+2*uniform(generator),{uniform(generator)-0.5,uniform(generator)-0.5,uniform(generator)-0.5}};
		const ParticleVector d=Unit({uniform(generator)-0.5,uniform(generator)-0.5,uniform(generator)-0.5});
		// Origins stay inside the inscribed ball; both roots always exist.
		const ParticleVector origin{0.1*uniform(generator),0.1*uniform(generator),0.1*uniform(generator)};
		const auto chord=IntersectProlateRay(p,origin,d);
		Check(chord.has_value(),"inscribed-ball origin always intersects");
		if(!chord) continue;
		const auto reference=Reference(p,origin,d);
		Near(chord->entryDistanceMetres,static_cast<double>(reference.entry),2e-13,"projected chord entry agrees with independent quadratic");
		Near(chord->exitDistanceMetres,static_cast<double>(reference.exit),2e-13,"projected chord exit agrees with independent quadratic");
		SurfaceAndNormals(p,*chord);
		VectorNear(chord->entryPointMetres,Add(origin,Scale(d,chord->entryDistanceMetres)),2e-13,"entry point stays on original ray");
		const ProlateParticle rotated{p.semiMinorMetres,p.semiMajorMetres,Rotate(p.axis)};
		const auto rotatedChord=IntersectProlateRay(rotated,Rotate(origin),Rotate(d));
		Check(rotatedChord.has_value(),"rotation preserves intersection");
		if(rotatedChord) {
			Near(rotatedChord->chordLengthMetres,chord->chordLengthMetres,2e-14,"rotation preserves chord length");
			VectorNear(rotatedChord->entryPointMetres,Rotate(chord->entryPointMetres),2e-13,"entry point rotates covariantly");
			VectorNear(rotatedChord->exitOutwardNormal,Rotate(chord->exitOutwardNormal),2e-13,"normal rotates covariantly");
		}
		const auto sample=SampleProlateProjectedHit(p,d,0.37,0.19);
		const auto rotatedSample=SampleProlateProjectedHit(rotated,Rotate(d),0.37,0.19);
		VectorNear(rotatedSample.projectedPointMetres,Rotate(sample.projectedPointMetres),2e-13,"oblique projected sample rotates with explicit particle frame");
		VectorNear(rotatedSample.chord.exitOutwardNormal,Rotate(sample.chord.exitOutwardNormal),2e-13,"sampled exit normal rotates covariantly");
		const ProlateParticle scaled{p.semiMinorMetres*1e-8,p.semiMajorMetres*1e-8,Scale(p.axis,-3)};
		const auto scaledChord=IntersectProlateRay(scaled,Scale(origin,1e-8),Scale(d,1e100));
		Check(scaledChord.has_value(),"microscopic geometry/axis reversal preserves hit");
		if(scaledChord) {
			Near(scaledChord->chordLengthMetres,1e-8*chord->chordLengthMetres,2e-13,"physical chord scales with particle size");
			VectorNear(scaledChord->exitOutwardNormal,chord->exitOutwardNormal,2e-13,"axis sign, direction magnitude and length scale preserve normal");
		}
	}
	// The projected-area sampler has exact radial CDF u, not the surface-area
	// distribution. Deterministic midpoint quadrature supplies independent
	// projected second moments and the volume/area mean-chord identity.
	for(ParticleVector d : {z,x,Unit({3,1,4})}) {
		const double area=ProlateProjectedArea(prolate,d);
		const auto centre=SampleProlateProjectedHit(prolate,d,0,0);
		Check(Length(centre.projectedPointMetres)==0,"zero radial uniform samples silhouette centre exactly");
		const double meanChord=4*Pi*2*2*5/(3*area);
		double sumChord=0,sumNormSquared=0,sumRadialFourth=0,sumAxisProjectionSquared=0;
		constexpr int radialCount=2000,azimuthCount=8;
		for(int i=0;i<radialCount;++i) for(int j=0;j<azimuthCount;++j) {
			volatile double storedUniform=(i+0.5)/radialCount;
			const double u=storedUniform;
			const auto sample=SampleProlateProjectedHit(prolate,d,u,(j+0.5)/azimuthCount);
			Near(sample.chord.chordLengthMetres,centre.chord.chordLengthMetres*std::sqrt(1-u),3e-15,"area-uniform disk radial CDF gives analytic chord at every sample");
			Absolute(Dot(sample.projectedPointMetres,d),0,2e-14,"projected point is perpendicular to incoming direction");
			sumChord+=sample.chord.chordLengthMetres;
			sumNormSquared+=Dot(sample.projectedPointMetres,sample.projectedPointMetres);
			sumRadialFourth+=u*u;
			sumAxisProjectionSquared+=sample.projectedPointMetres.z*sample.projectedPointMetres.z;
			if(i==0 && j==0) SurfaceAndNormals(prolate,sample.chord);
		}
		const double count=radialCount*azimuthCount;
		Near(sumChord/count,meanChord,2e-6,"mean true chord equals volume/projected area");
		const double projectedMajor=area/(2*Pi);
		Near(sumNormSquared/count,(projectedMajor*projectedMajor+4)/4,2e-13,"uniform ellipse projected second moment is (L^2+a^2)/4");
		const double axisSineSquared=d.x*d.x+d.y*d.y;
		Absolute(sumAxisProjectionSquared/count,axisSineSquared*(4+21*axisSineSquared)/4,2e-12,"projected second moment along particle axis matches independent covariance");
		Near(sumRadialFourth/count,1.0/3,1e-7,"uniform disk fourth radial moment is 1/3");
		const auto rim=SampleProlateProjectedHit(prolate,d,std::nextafter(1.0,0.0),0.125);
		Check(rim.chord.chordLengthMetres>0,"last representable radial uniform retains nonzero chord without rejection");
	}
	const auto extremeProjected=SampleProlateProjectedHit({smallest,2,z},{0.8,0,0.6},0.75,0);
	Check(extremeProjected.chord.exitOutwardNormal.x==1 && extremeProjected.chord.exitOutwardNormal.z==smallest,
		"known projected disk parameters retain analytic extreme-aspect gradient normal");
	// Exponent boundaries: no squared-axis overflow/underflow; arbitrary-length
	// orientation vectors normalize without squaring their original components.
	for(double scale : {1e-150,1e150}) {
		const ProlateParticle p{scale,2*scale,{0,0,largest}};
		const auto sample=SampleProlateProjectedHit(p,{0,0,smallest},0.75,0);
		Near(sample.chord.chordLengthMetres,2*scale,2e-15,"microscopic/huge axial sample chord scales analytically");
		Near(ProlateProjectedArea(p,z),Pi*scale*scale,2e-15,"scaled projected area avoids spurious intermediate range loss");
	}
	// Mixed magnitudes must retain a representable transverse component. Scaling
	// max=1 into [.5,1) would erase denorm_min before normalization restores it.
	const auto mixedDirection=SampleProlateProjectedHit({1,1,z},{1,0,smallest},0,0);
	Check(mixedDirection.chord.exitPointMetres.z==smallest,"mixed-component normalization preserves representable ray component");
	Check(mixedDirection.chord.exitOutwardNormal.z==smallest,"mixed-component normalization preserves representable sphere normal");
	const auto mixedScaledSphere=SampleProlateProjectedHit({3,3,z},{1,0,smallest},0,0);
	Check(mixedScaledSphere.chord.exitOutwardNormal.z==smallest,"mixed-component gradient exponent packing preserves representable normal");
	const auto mixedAxis=SampleProlateProjectedHit({1,2,{1,0,smallest}},x,0,0);
	Check(mixedAxis.chord.exitOutwardNormal.z==-3*smallest,"mixed-component normalization preserves tilted spheroid axis and normal");
	const auto subnormalSphere=SampleProlateProjectedHit({smallest,smallest,z},z,0.75,0);
	Check(subnormalSphere.chord.chordLengthMetres==smallest,"full chord retains subnormal length when half-chord rounds to zero");
	const ProlateParticle slender{smallest,largest,z};
	const auto tiny=SampleProlateProjectedHit(slender,x,0,0).chord;
	Check(tiny.chordLengthMetres==2*smallest,"axis ratio below representable range keeps transverse subnormal chord");
	VectorNear(tiny.exitOutwardNormal,x,0,"extreme-ratio transverse normal remains exact");
	Throws<std::range_error>([&]{ IntersectProlateRay(slender,{0,0,0},x); },
		"general extreme intersection reports unsupported enclosure exponent range");
	const auto pole=SampleProlateProjectedHit({smallest,1.0,z},z,0,0);
	Check(pole.chord.chordLengthMetres==2,"extreme-ratio axial chord remains macroscopic");
	VectorNear(pole.chord.exitOutwardNormal,z,0,"extreme-ratio pole normal survives vanishing a/b");
	volatile double compensatedAxes=smallest*largest;
	Near(ProlateProjectedArea(slender,x),Pi*compensatedAxes,2e-15,"tiny minor/huge major projected area preserves compensating exponents");
	Throws<std::underflow_error>([&]{ IntersectProlateRay({2,1e100,z},{0,smallest,0},z); },
		"unrepresentable normalized impact is an explicit range failure before normal amplification");
	Throws<std::underflow_error>([&]{ SampleProlateProjectedHit({1,1e300,z},z,smallest,smallest); },
		"unrepresentable sampled disk component is an explicit range failure before normal amplification");
	Throws<std::overflow_error>([&]{ ProlateProjectedArea({largest,largest,z},z); },"unrepresentable projected area throws overflow");
	Throws<std::underflow_error>([&]{ ProlateProjectedArea({smallest,smallest,z},z); },"unrepresentable positive projected area throws underflow");
	Throws<std::overflow_error>([&]{ SampleProlateProjectedHit(slender,z,0,0); },"unrepresentable true full chord throws overflow");
	for(double bad : {-1.0,0.0,nan,infinity}) {
		Throws<std::invalid_argument>([&]{ ProlateProjectedArea({bad,2,z},z); },"invalid minor axis is rejected");
		Throws<std::invalid_argument>([&]{ ProlateProjectedArea({1,bad,z},z); },"invalid major axis is rejected");
	}
	for(ParticleVector bad : {ParticleVector{0,0,0},ParticleVector{nan,0,1},ParticleVector{0,infinity,1}}) {
		Throws<std::invalid_argument>([&]{ ProlateProjectedArea({1,2,bad},z); },"invalid particle axis is rejected");
		Throws<std::invalid_argument>([&]{ SampleProlateProjectedHit(prolate,bad,0,0); },"invalid ray direction is rejected");
	}
	Throws<std::invalid_argument>([&]{ IntersectProlateRay(prolate,{0,nan,0},z); },"nonfinite relative origin is rejected");
	for(double bad : {-0.01,1.0,nan,infinity}) {
		Throws<std::invalid_argument>([&]{ SampleProlateProjectedHit(prolate,z,bad,0); },"invalid radial uniform is rejected");
		Throws<std::invalid_argument>([&]{ SampleProlateProjectedHit(prolate,z,0,bad); },"invalid azimuth uniform is rejected");
	}
	const int previousRounding=std::fegetround();
	if(std::fesetround(FE_DOWNWARD)==0) {
		bool rejected=false;
		try { ProlateProjectedArea(sphere,z); }
		catch(const std::runtime_error&) { rejected=true; }
		catch(...) {}
		const bool restored=std::fesetround(previousRounding)==0;
		Check(restored,"geometry test restores floating-point rounding environment");
		Check(rejected,"geometry rejects unsupported directed rounding environment");
	}
	if(failures) { std::cerr << failures << " HyLIoS particle geometry checks failed\n"; return 1; }
	std::cout << "PASS: HyLIoS particle geometry analytic, independent-reference, sampling and boundary contracts\n";
	return 0;
}

} // namespace Suite_HyLIoSParticleGeometryTest

// ============================================================================
//  Sub-suite: HyLIoSParticleOverlapTest (from HyLIoSParticleOverlapTest.cpp)
// ============================================================================
namespace Suite_HyLIoSParticleOverlapTest {
using namespace RISE::HyLIoS;
using S=ParticleOverlapStatus;
unsigned checks=0;
void Check(bool condition,const char* message) {
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL: %s\n",message); std::exit(1); }
}
void Is(ProlateParticle a,ProlateParticle b,ParticleVector r,S expected,const char* message) {
    const auto result=ClassifyProlateOverlap(a,b,r);
    if (result.status!=expected) std::fprintf(stderr,"actual=%d expected=%d evaluations=%u\n",int(result.status),int(expected),result.evaluations);
    Check(result.status==expected,message);
    Check(result.evaluations<=64,"bounded contact search");
    const auto reverse=ClassifyProlateOverlap(b,a,{-r.x,-r.y,-r.z});
    Check(reverse.status==result.status && reverse.evaluations==result.evaluations,"argument swap symmetry");
}
ProlateParticle Scaled(ProlateParticle p,int k) {
    p.semiMinorMetres=std::ldexp(p.semiMinorMetres,k);
    p.semiMajorMetres=std::ldexp(p.semiMajorMetres,k);
    return p;
}
int Run() {
    const ProlateParticle unit{1,1,{1,0,0}}, sphere2{2,2,{0,7,0}};
    Is(unit,unit,{0,0,0},S::Overlap,"coincident spheres");
    Is(unit,unit,{2,0,0},S::Touching,"exact sphere tangency");
    Is(unit,unit,{std::nextafter(2.0,0.0),0,0},S::Overlap,"sphere nextafter inside");
    Is(unit,unit,{std::nextafter(2.0,3.0),0,0},S::Disjoint,"sphere nextafter outside");
    Is(unit,sphere2,{3,0,0},S::Touching,"unequal sphere contact");
    Is(sphere2,ProlateParticle{3,3,{0,0,1}},{3,4,0},S::Touching,"Pythagorean sphere contact");
    Is(sphere2,ProlateParticle{3,3,{0,0,1}},{3,std::nextafter(4.0,5.0),0},S::Disjoint,"Pythagorean adjacent exterior");
    Is(sphere2,ProlateParticle{3,3,{0,0,1}},{3,std::nextafter(4.0,3.0),0},S::Overlap,"Pythagorean adjacent interior");
    const ProlateParticle axial{1,4,{0,0,2}};
    Is(axial,axial,{2,0,0},S::Touching,"equal spheroid equator contact");
    Is(axial,axial,{std::nextafter(2.0,0.0),0,0},S::Overlap,"equal spheroid nextafter equator inside");
    Is(axial,axial,{std::nextafter(2.0,3.0),0,0},S::Disjoint,"equal spheroid nextafter equator outside");
    Is(axial,axial,{0,0,8},S::Touching,"equal spheroid pole contact");
    Is(axial,axial,{0,0,std::nextafter(8.0,9.0)},S::Disjoint,"equal spheroid nextafter pole outside");
    // Same oriented spheroids are translates of the same affine unit ball:
    // contact iff r^T Q^-1 r=4. Axis=(1,1,0), major=4, minor=1.
    const ProlateParticle tilted{1,4,{1,1,0}};
    Is(tilted,tilted,{1,1,1},S::Overlap,"rotated equal spheroid affine distance interior");
    Is(tilted,tilted,{2,-2,0},S::Disjoint,"rotated equal spheroid affine distance exterior");
    // Both bounding balls have radius4 and overlap at centre distance3. The
    // long axes lie in xz, so y support is1 each: the y=1.5 plane separates.
    const ProlateParticle skewA{1,4,{1,0,1}},skewB{1,4,{-1,0,1}};
    Is(skewA,skewB,{0,3,0},S::Disjoint,"tilted disjoint ellipsoids despite overlapping bounding balls");
    Is(skewA,skewB,{0,1,0},S::Overlap,"crossed tilted spheroid interior");
    // At lambda=1/2 symmetry makes f=1 here, but interval uncertainty must
    // not be reclassified with an epsilon or retried as a rejected placement.
    Is(skewA,skewB,{0,2,0},S::Indeterminate,"generic unresolved exact contact is explicit");
    Is(skewA,skewB,{0,std::nextafter(2.0,3.0),0},S::Indeterminate,"generic nextafter uncertainty is explicit");
    // Exact anisotropic radial control for unequal coordinate-aligned shapes:
    // both y support radii1, so separation threshold2 regardless major length.
    Is(ProlateParticle{1,3,{1,0,0}},axial,{0,3,0},S::Disjoint,"unequal shape analytic separating plane");
    Is(ProlateParticle{1,3,{1,0,0}},axial,{0,1,0},S::Overlap,"unequal shape analytic overlap");
    const ProlateParticle homothetic1{1,2,{1,2,2}},homothetic2{2,4,{1,2,2}};
    // For homothetic ellipsoids the contact body has summed axes (3,6).
    Is(homothetic1,homothetic2,{1,2,2},S::Overlap,"homothetic rotated axial analytic interior");
    Is(homothetic1,homothetic2,{3,6,6},S::Disjoint,"homothetic rotated axial analytic exterior");
    Is(homothetic1,homothetic2,{2,-1,0},S::Overlap,"homothetic rotated transverse analytic interior");
    Is(homothetic1,homothetic2,{4,-2,0},S::Disjoint,"homothetic rotated transverse analytic exterior");
    Is(ProlateParticle{1,2,{1,0,0}},ProlateParticle{2,4,{1,0,0}},
        {5.99,0,0},S::Overlap,"unequal homothetic contact search maximum away from midpoint interior");
    Is(ProlateParticle{1,2,{1,0,0}},ProlateParticle{2,4,{1,0,0}},
        {6.01,0,0},S::Disjoint,"unequal homothetic contact search maximum away from midpoint exterior");
    for (int k:{-1000,-700,-23,0,500,1000}) {
        Is(Scaled(unit,k),Scaled(sphere2,k),{std::ldexp(3.,k),0,0},S::Touching,"sphere power-of-two uniform scale invariance");
        Is(Scaled(skewA,k),Scaled(skewB,k),{0,std::ldexp(3.,k),0},S::Disjoint,"spheroid power-of-two uniform scale invariance");
        Is(Scaled(skewA,k),Scaled(skewB,k),{0,std::ldexp(1.,k),0},S::Overlap,"spheroid scaled overlap");
    }
    const double tiny=std::numeric_limits<double>::denorm_min();
    Is(ProlateParticle{tiny,tiny,{1,0,0}},ProlateParticle{tiny,tiny,{1,0,0}},
        {2*tiny,0,0},S::Touching,"subnormal common-scale sphere contact");
    // Axis scaling and sign do not alter the exact real direction.
    Is(ProlateParticle{1,4,{-8,0,-8}},ProlateParticle{1,4,{0x1p+500,0,-0x1p+500}},
        {0,3,0},S::Disjoint,"axis representation invariance");
    const ProlateParticle microA{0.085e-6,0.205e-6,{1,2,3}},microB{0.14e-6,0.345e-6,{-2,1,4}};
    Is(microA,microB,{0,0,0.1e-6},S::Overlap,"physical micron sizes overlap");
    Is(microA,microB,{0,0,2e-6},S::Disjoint,"physical micron sizes disjoint");
    Is(ProlateParticle{0,1,{1,0,0}},unit,{0,0,0},S::InvalidInput,"invalid zero semiaxis");
    Is(ProlateParticle{1,2,{0,0,0}},unit,{0,0,0},S::InvalidInput,"invalid zero orientation");
    Is(ProlateParticle{1,2,{1,std::numeric_limits<double>::infinity(),0}},unit,{0,0,0},S::InvalidInput,"nonfinite orientation");
    Is(ProlateParticle{0x1p-200,1,{1,0,0}},unit,{0,0,0},S::UnsupportedRange,"extreme aspect ratio explicit unsupported range");
    Is(unit,unit,{0x1p+200,0,0},S::UnsupportedRange,"unsupported position/size spread");
    const int saved=std::fegetround();
    Check(std::fesetround(FE_DOWNWARD)==0,"set directed test environment");
    Is(unit,unit,{0,0,0},S::UnsupportedRange,"rounding mode contract");
    Check(std::fesetround(saved)==0,"restore rounding environment");
    std::printf("PASS: %u overlap contract checks\n",checks);
    return 0;
}

} // namespace Suite_HyLIoSParticleOverlapTest

// ============================================================================
//  Sub-suite: HyLIoSSurfaceBoundaryTest (from HyLIoSSurfaceBoundaryTest.cpp)
// ============================================================================
namespace Suite_HyLIoSSurfaceBoundaryTest {
using namespace RISE::HyLIoS;
namespace {
constexpr double Pi=3.14159265358979323846264338327950288;
int checks=0;
void Check(bool b,const char* label) { ++checks; if(!b) { std::cerr<<"FAIL: "<<label<<'\n';throw std::runtime_error(label); } }
template<class F> void Reject(F f,const char* label) { bool rejected=false; try {f();}catch(const std::invalid_argument&){rejected=true;} Check(rejected,label); }
struct RNG {
    std::uint64_t state,draws=0;
    explicit RNG(std::uint64_t seed):state(seed){}
    double Draw(){++draws;state+=0x9e3779b97f4a7c15ULL;auto z=state;z=(z^(z>>30))*0xbf58476d1ce4e5b9ULL;z=(z^(z>>27))*0x94d049bb133111ebULL;z^=z>>31;return static_cast<double>(z>>11)*0x1p-53;}
};
SlabBoundaryEncounter Encounter(SlabSide side=SlabSide::Exterior,double cosine=1) {
    return {7,side,{0,0,0},{std::sqrt((1-cosine)*(1+cosine)),0,side==SlabSide::Exterior?cosine:-cosine},550,.375,
        side==SlabSide::Exterior?1.:1.5,side==SlabSide::Exterior?1.5:1.};
}
void Transition(const HyLIoSSurfaceBoundary& law,SurfaceBoundaryState& state,RNG& rng) {
    const double u=rng.Draw();
    if(state.Phase()==SurfaceBoundaryPhase::Branch) law.TrySample(state,u);
    else {const double v=rng.Draw(),a=rng.Draw();law.TrySample(state,u,v,a);}
}
SlabBoundaryDecision Finish(const HyLIoSSurfaceBoundary& law,SurfaceBoundaryState& state,RNG& rng) {
    for(std::size_t i=0;i<100000;++i) {
        if(state.Phase()==SurfaceBoundaryPhase::Ready) return state.Decision();
        Transition(law,state,rng);
    }
    throw std::runtime_error("test boundary unresolved");
}
// Independent composite Simpson quadrature of the printed Eq8 in theta.
long double PrintedIntegral(double s,double upper=Pi/2) {
    constexpr int n=40000;long double sum=0;
    for(int i=0;i<=n;++i) {
        const long double t=static_cast<long double>(upper)*i/n,si=std::sin(t),c=std::cos(t),ss=static_cast<long double>(s)*s;
        const long double den=ss*c*c+si*si,f=ss*ss*si/(den*den);
        sum+=(i==0||i==n?1:i%2?4:2)*f;
    }
    return sum*upper/(3*n);
}
void ExactContracts() {
    Check(std::strcmp(SurfaceBoundaryVersion,"hylios2015_macro_fresnel_normal_perturb_v1")==0,"versioned forward boundary rule");
    const double edge=std::sqrt(std::numeric_limits<double>::epsilon());
    for(double bad:{-1.,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN(),std::nextafter(edge,0.),std::nextafter(1/edge,std::numeric_limits<double>::infinity())})
        Reject([&]{HyLIoSSurfaceBoundary law(bad);},"unsupported fold rejected before encounter work");
    HyLIoSSurfaceBoundary minimum(edge),maximum(1/edge);
    for(const auto* law:{&minimum,&maximum}) for(double u:{0.,.1,.5,.9,std::nextafter(1.,0.)}) {
        const auto p=law->ProposeNormal(u);
        Check(p.cosine>=0 && p.cosine<=1 && p.sine>=0 && std::abs(p.cosine*p.cosine+p.sine*p.sine-1)<1e-14,"supported range endpoint proposal stays a unit normal");
    }
    HyLIoSSurfaceBoundary smooth(0);
    for(SlabSide side:{SlabSide::Exterior,SlabSide::Interior}) for(double u:{0.,.5}) {
        const auto e=Encounter(side);auto state=smooth.Begin(e);const auto reference=SampleSlabSmoothDielectric(e,u);
        Check(state.WorkUnits()==0 && state.Phase()==SurfaceBoundaryPhase::Branch,"Begin performs zero branch work");
        smooth.TrySample(state,u);const auto actual=state.Decision();
        Check(actual.action==reference.action && actual.targetSide==reference.targetSide && actual.direction.x==reference.direction.x && actual.direction.y==reference.direction.y && actual.direction.z==reference.direction.z && actual.weightMultiplier==1,"zero fold exact smooth delta and four branch controls");
        Check(state.WorkUnits()==1 && state.NormalProposals()==0,"smooth branch has exactly one transition");
        Reject([&]{smooth.TrySample(state,.5);},"completed state cannot be sampled twice");
    }
    auto e=Encounter();e.incidentIOR=e.targetIOR;auto matched=smooth.Begin(e);smooth.TrySample(matched,0);
    Check(matched.Decision().action==BoundaryAction::Transmit && matched.MacroReflectance()==0,"matched indices transmit exactly");
    e=Encounter(SlabSide::Interior,.6);auto tir=smooth.Begin(e);smooth.TrySample(tir,std::nextafter(1.,0.));
    Check(tir.MacroReflectance()==1 && tir.Decision().action==BoundaryAction::Reflect,"interior TIR never transmits");
    e.incidentIOR=1.25;auto critical=smooth.Begin(e);smooth.TrySample(critical,.99);
    Check(critical.MacroReflectance()==1 && critical.Decision().action==BoundaryAction::Reflect,"exact critical angle limiting reflection");
    HyLIoSSurfaceBoundary law(1),other(1);auto state=law.Begin(Encounter());
    for(double bad:{-0.1,1.,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()}) {
        Reject([&]{law.TrySample(state,bad);},"invalid branch variate rejected");
        Check(state.WorkUnits()==0 && state.Phase()==SurfaceBoundaryPhase::Branch,"invalid branch leaves state unchanged");
    }
    Reject([&]{other.TrySample(state,0);},"cross-law event ownership rejected");
    law.TrySample(state,0);Check(state.Phase()==SurfaceBoundaryPhase::NormalProposal,"reflection branch pins before direction proposal");
    for(int index=0;index<3;++index) {
        double vars[3]={.9,.3,0};vars[index]=1;
        Reject([&]{law.TrySample(state,vars[0],vars[1],vars[2]);},"invalid proposal variate rejected");
        Check(state.WorkUnits()==1 && state.NormalProposals()==0,"invalid proposal consumes no work");
    }
    law.TrySample(state,.1,.3,0);
    Check(state.Phase()==SurfaceBoundaryPhase::NormalProposal && state.WorkUnits()==2 && state.NormalProposals()==1,"wrong hemisphere rejection yields after exactly one proposal");
    law.TrySample(state,.9,.3,0);
    Check(state.Decision().action==BoundaryAction::Reflect && state.Decision().direction.z<0,"rejected normal never rerolls macro Fresnel branch");
    auto cancelled=law.Begin(Encounter());law.TrySample(cancelled,0);law.TrySample(cancelled,.1,0,0);law.Cancel(cancelled);
    Check(cancelled.Phase()==SurfaceBoundaryPhase::Cancelled && cancelled.LiveWeight()==.375 && cancelled.NormalProposals()==1,"cancelled rejected reflection retains all unresolved power");
    auto capped=law.Begin(Encounter());law.StopForBudget(capped);
    Check(capped.Phase()==SurfaceBoundaryPhase::BudgetExceeded && capped.LiveWeight()==.375 && capped.WorkUnits()==0,"budget before branch retains live power with no sample");
    Reject([&]{law.TrySample(capped,0);},"stopped event cannot consume RNG work");
    e=Encounter();e.weight=std::numeric_limits<double>::quiet_NaN();Reject([&]{law.Begin(e);},"invalid encounter weight fails before branch");
}
void ProposalQuadrature() {
    for(double s:{.1,.25,.3,.45,1.,2.}) {
        HyLIoSSurfaceBoundary law(s);const double z=static_cast<double>(PrintedIntegral(s));
        Check(std::abs(law.Normalization()/z-1)<2e-10,"Eq8 normalization matches independent printed-form theta quadrature at source folds");
        long double integral=0;constexpr int n=40000;
        for(int i=0;i<=n;++i) integral+=(i==0||i==n?1:i%2?4:2)*law.PolarAnglePDF(Pi/2*i/n);
        Check(std::abs(static_cast<double>(integral)*(Pi/2)/(3*n)-1)<2e-10,"public polar density integrates to one per radian");
        for(double u:{.001,.1,.5,.9,.999}) {
            const auto p=law.ProposeNormal(u);long double proposalCDF=0;
            if(s<1) {
                const long double k=std::sqrt(1-static_cast<long double>(s)*s),delta=1-k;
                proposalCDF=delta*p.cosine/(1-k*p.cosine);
            } else if(s==1) proposalCDF=p.cosine;
            else {const long double a=std::sqrt(static_cast<long double>(s)*s-1);proposalCDF=std::atan(a*p.cosine)/std::atan(a);}
            Check(std::abs(static_cast<double>(proposalCDF)-u)<4e-13,"proposal inverse matches independent CDF");
            if(s<1) Check(p.acceptanceProbability>=.25,"small-fold pointwise proposal acceptance bounded by one quarter");
            if(s==1) Check(p.acceptanceProbability==1,"isotropic normal proposal accepted exactly");
        }
        RNG rng(113);constexpr int trials=180000;int accepted=0,lower=0;long double sum=0;
        for(int i=0;i<trials;++i) {const auto p=law.ProposeNormal(rng.Draw());if(rng.Draw()<p.acceptanceProbability){++accepted;sum+=p.cosine;if(p.cosine<std::cos(.3))++lower;}}
        // Independent integration of printed Eq8 over theta>.3 for cosine CDF.
        const double expected=1-static_cast<double>(PrintedIntegral(s,.3))/z;
        const double measured=static_cast<double>(lower)/accepted;
        const double se=std::sqrt(expected*(1-expected)/accepted);
        Check(std::abs(measured-expected)<6*se+2e-6,"normalized accepted normal CDF agrees with independent Eq8 quadrature");
        const double acceptance=static_cast<double>(accepted)/trials;
        Check(acceptance>(s<1?.24:s==1?.999:.49),"proposal acceptance empirical lower bound, independent of boundary hemisphere");
        Check(sum>0,"accepted normal moment populated");
    }
}
struct ConditionalReference { double mean,cdf; };
ConditionalReference ReflectedReference(double s,double ci,double threshold) {
    // Independent integration directly in theta,phi of the printed normal
    // density and explicit reflection geometry. Neither proposal inverse nor
    // production PDF/normalization is used in this oracle.
    constexpr int nt=1400,np=1600;long double mass=0,moment=0,lower=0;
    const long double si=std::sqrt((1-static_cast<long double>(ci))*(1+ci));
    for(int t=0;t<nt;++t) {
        const long double theta=(t+.5L)*(Pi/2)/nt,c=std::cos(theta),sine=std::sin(theta),ss=static_cast<long double>(s)*s;
        const long double den=ss*c*c+sine*sine,weight=ss*ss*sine/(den*den);
        for(int j=0;j<np;++j) {
            const long double phi=2*Pi*(j+.5L)/np;
            const long double facing=ci*c-si*sine*std::cos(phi),co=2*facing*c-ci;
            if(facing>0 && co>0) {mass+=weight;moment+=weight*co;if(co<threshold)lower+=weight;}
        }
    }
    return {static_cast<double>(moment/mass),static_cast<double>(lower/mass)};
}
void ReflectedConditionalAndBranchMass() {
    for(double s:{.1,.25,.45,1.,2.}) {
        HyLIoSSurfaceBoundary law(s);RNG rng(912);constexpr int n=50000;int reflected=0;
        for(int i=0;i<n;++i) {auto state=law.Begin(Encounter());const auto d=Finish(law,state,rng);if(d.action==BoundaryAction::Reflect)++reflected;Check(d.weightMultiplier==1,"analog reflected/transmitted physical power has no extra Fresnel or eta factor");}
        Check(std::abs(static_cast<double>(reflected)/n-.04)<6*std::sqrt(.04*.96/n),"macro Fresnel mass stays .04 across all surface folds");
    }
    for(double s:{.25,1.,2.}) for(double ci:{1.,.6,.001}) {
        HyLIoSSurfaceBoundary law(s);const auto reference=ReflectedReference(s,ci,.5);RNG rng(1519);constexpr int n=40000;double sum=0,sum2=0;int lower=0;
        for(int i=0;i<n;++i) {
            auto state=law.Begin(Encounter(SlabSide::Exterior,ci));law.TrySample(state,0);const auto d=Finish(law,state,rng);
            const double co=-d.direction.z;sum+=co;sum2+=co*co;if(co<.5)++lower;
            Check(d.action==BoundaryAction::Reflect && co>0,"conditioned reflection stays in selected incident hemisphere");
        }
        const double mean=sum/n,se=std::sqrt((sum2/n-mean*mean)/n),cdf=static_cast<double>(lower)/n;
        Check(std::abs(mean-reference.mean)<6*se+8e-4,"normal/oblique/grazing reflected mean matches independent two-dimensional quadrature");
        Check(std::abs(cdf-reference.cdf)<6*std::sqrt(reference.cdf*(1-reference.cdf)/n)+8e-4,"normal/oblique/grazing reflected CDF matches independent two-dimensional quadrature");
    }
    for(double s:{.1,.25,.45,1.,2.}) {
        HyLIoSSurfaceBoundary law(s);RNG extRng(331),intRng(331);
        for(int i=0;i<1000;++i) {
            auto ext=law.Begin(Encounter(SlabSide::Exterior,.6)),interior=law.Begin(Encounter(SlabSide::Interior,.6));
            law.TrySample(ext,0);law.TrySample(interior,0);
            const auto a=Finish(law,ext,extRng),b=Finish(law,interior,intRng);
            Check(a.action==BoundaryAction::Reflect && b.action==BoundaryAction::Reflect && a.direction.x==b.direction.x && a.direction.y==b.direction.y && a.direction.z==-b.direction.z && extRng.draws==intRng.draws,"entry and TIR exit reflected laws mirror exactly under identical proposals");
        }
    }
    // Exact s=1, normal-incidence oracle: accepted mu is uniform on
    // [sqrt(1/2),1], co=2mu^2-1, so P(co<.5) has this closed form.
    const auto ref=ReflectedReference(1,1,.5);
    const double exact=(std::sqrt(.75)-std::sqrt(.5))/(1-std::sqrt(.5));
    Check(std::abs(ref.cdf-exact)<8e-4,"independent angular quadrature agrees with s1 analytic reflected CDF");
}
void ResumeControls() {
    HyLIoSSurfaceBoundary law(.25);RNG one(991),split(991);
    for(int history=0;history<5000;++history) {
        auto a=law.Begin(Encounter(SlabSide::Interior,.1)),b=law.Begin(Encounter(SlabSide::Interior,.1));
        const auto expected=Finish(law,a,one);
        // Explicit caller quanta alternate zero work, one transition and three
        // transitions; copying unresolved event state exercises retained phase.
        for(int round=0;b.Phase()!=SurfaceBoundaryPhase::Ready;++round) {
            const int quantum=round%3==0?0:round%3==1?1:3;
            for(int i=0;i<quantum && b.Phase()!=SurfaceBoundaryPhase::Ready;++i) Transition(law,b,split);
            auto saved=b;b=saved;
            Check(round<100000,"resumed rejection event makes progress");
        }
        const auto actual=b.Decision();
        Check(actual.action==expected.action && actual.direction.x==expected.direction.x && actual.direction.y==expected.direction.y && actual.direction.z==expected.direction.z && one.draws==split.draws && a.WorkUnits()==b.WorkUnits() && a.NormalProposals()==b.NormalProposals(),"same-seed resume partitions preserve exact direction, phase work and RNG sequence");
    }
}
}
int Run(){try{ExactContracts();ProposalQuadrature();ReflectedConditionalAndBranchMass();ResumeControls();std::cout<<"PASS: HyLIoSSurfaceBoundaryTest "<<checks<<" checks\n";return 0;}catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}}

} // namespace Suite_HyLIoSSurfaceBoundaryTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "HyLIoSParticleGeometryTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSParticleGeometryTest] ---\n");
		const int rc = Suite_HyLIoSParticleGeometryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSParticleGeometryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HyLIoSParticleOverlapTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSParticleOverlapTest] ---\n");
		const int rc = Suite_HyLIoSParticleOverlapTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSParticleOverlapTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HyLIoSSurfaceBoundaryTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSSurfaceBoundaryTest] ---\n");
		const int rc = Suite_HyLIoSSurfaceBoundaryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSSurfaceBoundaryTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== HyLIoSParticleGeometrySuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
