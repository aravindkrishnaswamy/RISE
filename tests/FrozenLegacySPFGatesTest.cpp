//////////////////////////////////////////////////////////////////////
//
//  FrozenLegacySPFGatesTest.cpp - compact regression gates for four
//  FROZEN legacy-material fixes whose original per-fix suites were
//  removed by the test-suite pruning (a05b344df):
//
//    DL-100  (was SchlickWardBackfaceEnergyTest)
//        Schlick / Ward-isotropic specular sampler builds its half
//        vector in the FlipW'd sampling frame, so a BACK-face hit emits
//        the specular lobe at the same rate as the mirror-image
//        FRONT-face hit.  Pre-fix the back rate collapsed to ~0.
//    DL-101  (was SchlickWardPerChannelReuseTest)
//        The per-channel specular loop never pushes a ScatteredRay that
//        carries another lane's direction (one ray declared outside the
//        loop and reused).  Signature: two specular rays with
//        bit-identical directions in one Scatter() call.
//    DL-127  (was SchlickKrayBRDFConsistencyTest)
//        SchlickSPF's specular kray satisfies kray * pdf == f * cos per
//        draw against SchlickBRDF::value (diffuse BLACK so value() is
//        the specular term).  Pre-fix kray was Schlick's sampling weight.
//    DL-65   (was CookTorranceSchlickGlossyFilterConsistencyTest)
//        CookTorranceBRDF / SchlickBRDF value/valueNM widen roughness by
//        ri.glossyFilterWidth exactly like their SPF twins: raw painter +
//        filter width == pre-widened painter + zero width.
//
//  schlick_material, ward_*_material and cooktorrance_material are
//  FROZEN legacy: they still parse and render bit-identically, and these
//  gates exist so that frozen behaviour cannot silently change.
//
//  Cost: deterministic or fixed-seed small-N; well under 2 s.
//
//  Build:
//    make -C build/make/rise build-test/FrozenLegacySPFGatesTest
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <iostream>
#include <iomanip>
#include <cmath>
#include <vector>
#include <string>
#include <algorithm>

#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/math_utils.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Interfaces/ISPF.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/ILog.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Materials/SchlickSPF.h"
#include "../src/Library/Materials/SchlickBRDF.h"
#include "../src/Library/Materials/CookTorranceBRDF.h"
#include "../src/Library/Materials/WardIsotropicGaussianSPF.h"
#include "../src/Library/Materials/WardAnisotropicEllipticalGaussianSPF.h"
#include "TestStubObject.h"

using namespace RISE;
using namespace RISE::Implementation;

static StubObject* g_stubObject = 0;
static int g_failures = 0;
static int g_checks = 0;

#define CHECK( cond, msg ) \
	do { \
		g_checks++; \
		if( !(cond) ) { \
			std::cout << "  FAIL: " << msg << std::endl; \
			g_failures++; \
		} \
	} while( 0 )

// A hit whose UNFLIPPED normal is (0,0,1).  backface==false: ray travels
// in -Z (front-face).  backface==true: the mirror image, travelling in +Z
// at the same incidence, so Scatter's `myonb.FlipW()` fires.
// `setGeomNormal` fills vGeomNormal (the DL-100 fixture leaves it
// degenerate so the geometric-horizon gate is a no-op).
static RayIntersectionGeometric MakeHit( double thetaRad, bool backface, bool setGeomNormal )
{
	const double sinT = sin( thetaRad );
	const double cosT = cos( thetaRad );
	const double zSign = backface ? 1.0 : -1.0;
	const Vector3 inDir( sinT, 0, zSign*cosT );

	Ray inRay( Point3( -sinT, 0, -zSign ), inDir );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	if( setGeomNormal ) {
		ri.vGeomNormal = Vector3( 0, 0, 1 );
	}
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.ptCoord = Point2( 0.5, 0.5 );
	ri.ambientIOR = 1.0;
	return ri;
}

//////////////////////////////////////////////////////////////////////
// DL-100
//////////////////////////////////////////////////////////////////////
template <class SPF>
static double SpecularEmissionRate( const SPF* spf, const RayIntersectionGeometric& ri, const IORStack& st, long n, unsigned int seed )
{
	RandomNumberGenerator rng( seed );
	IndependentSampler sampler( rng );
	long hits = 0;
	for( long i = 0; i < n; i++ ) {
		ScatteredRayContainer sc;
		spf->Scatter( ri, sampler, sc, st );
		for( unsigned int k = 0; k < sc.Count(); k++ ) {
			if( sc[k].type == ScatteredRay::eRayReflection ) { hits++; break; }
		}
	}
	return double(hits) / double(n);
}

static void TestDL100()
{
	std::cout << "-- DL-100: back-face specular emission rate == mirror front-face rate" << std::endl;

	UniformColorPainter* diff = new UniformColorPainter( RISEPel(0.5,0.5,0.5) ); diff->addref();
	UniformColorPainter* spec = new UniformColorPainter( RISEPel(0.6,0.6,0.6) ); spec->addref();
	UniformScalarPainter* rough = new UniformScalarPainter( 0.3 ); rough->addref();
	UniformScalarPainter* iso = new UniformScalarPainter( 1.0 ); iso->addref();
	UniformScalarPainter* alpha = new UniformScalarPainter( 0.2 ); alpha->addref();
	SchlickSPF* schlick = new SchlickSPF( *diff, *spec, *rough, *iso ); schlick->addref();
	WardIsotropicGaussianSPF* ward = new WardIsotropicGaussianSPF( *diff, *spec, *alpha ); ward->addref();

	IORStack st = MakeTestIORStack( g_stubObject );
	const long N = 20000;
	// Rate noise sd ~0.004 at N=20000; pre-fix back rate ~0 vs front > 0.3.
	const double kTol = 0.03;

	const double degs[] = { 30.0, 60.0 };
	for( double d : degs ) {
		const RayIntersectionGeometric f = MakeHit( d*PI/180.0, false, false );
		const RayIntersectionGeometric b = MakeHit( d*PI/180.0, true, false );

		const double sf = SpecularEmissionRate( schlick, f, st, N, 111000+(long)d );
		const double sb = SpecularEmissionRate( schlick, b, st, N, 222000+(long)d );
		CHECK( sf > 0.3, "Schlick front-face specular rate substantial (fixture sanity)" );
		CHECK( fabs(sf-sb) <= kTol, "Schlick back-face specular rate matches front-face (DL-100) theta=" + std::to_string(d) );

		const double wf = SpecularEmissionRate( ward, f, st, N, 121000+(long)d );
		const double wb = SpecularEmissionRate( ward, b, st, N, 232000+(long)d );
		CHECK( wf > 0.3, "Ward front-face specular rate substantial (fixture sanity)" );
		CHECK( fabs(wf-wb) <= kTol, "Ward back-face specular rate matches front-face (DL-100) theta=" + std::to_string(d) );
	}

	ward->release(); schlick->release();
	alpha->release(); iso->release(); rough->release(); spec->release(); diff->release();
}

//////////////////////////////////////////////////////////////////////
// DL-101
//////////////////////////////////////////////////////////////////////
template <class SPF>
static long DuplicateDirectionCalls( const SPF* spf, const RayIntersectionGeometric& ri, const IORStack& st, long n, unsigned int seed )
{
	RandomNumberGenerator rng( seed );
	IndependentSampler sampler( rng );
	long affected = 0;
	for( long i = 0; i < n; i++ ) {
		ScatteredRayContainer sc;
		spf->Scatter( ri, sampler, sc, st );
		std::vector<Vector3> dirs;
		for( unsigned int k = 0; k < sc.Count(); k++ ) {
			if( sc[k].type == ScatteredRay::eRayReflection ) {
				dirs.push_back( Vector3Ops::Normalize( sc[k].ray.Dir() ) );
			}
		}
		bool dup = false;
		for( size_t a = 0; a < dirs.size() && !dup; a++ )
			for( size_t b = a+1; b < dirs.size() && !dup; b++ )
				if( Vector3Ops::SquaredModulus( dirs[a] - dirs[b] ) < 1e-24 ) dup = true;
		if( dup ) affected++;
	}
	return affected;
}

static void TestDL101()
{
	std::cout << "-- DL-101: per-channel specular loop never reuses another lane's ray" << std::endl;

	UniformColorPainter* diff = new UniformColorPainter( RISEPel(0.5,0.5,0.5) ); diff->addref();
	UniformColorPainter* spec = new UniformColorPainter( RISEPel(0.6,0.6,0.6) ); spec->addref();
	UniformScalarPainter* iso = new UniformScalarPainter( 0.5 ); iso->addref();
	UniformScalarPainter* ay = new UniformScalarPainter( 0.2 ); ay->addref();
	RGBScalarPainter* rough = new RGBScalarPainter( 0.02, 0.5, 0.95 ); rough->addref();
	RGBScalarPainter* alpha = new RGBScalarPainter( 0.02, 0.2, 0.4 ); alpha->addref();
	RGBScalarPainter* alphaX = new RGBScalarPainter( 0.02, 0.25, 0.4 ); alphaX->addref();

	SchlickSPF* schlick = new SchlickSPF( *diff, *spec, *rough, *iso ); schlick->addref();
	WardIsotropicGaussianSPF* wardI = new WardIsotropicGaussianSPF( *diff, *spec, *alpha ); wardI->addref();
	WardAnisotropicEllipticalGaussianSPF* wardA = new WardAnisotropicEllipticalGaussianSPF( *diff, *spec, *alphaX, *ay ); wardA->addref();

	IORStack st = MakeTestIORStack( g_stubObject );
	// Grazing incidence + widely spread per-channel roughness: the leaked
	// direction is common (pre-fix ~56% of calls at N=200000 for Schlick).
	const RayIntersectionGeometric ri = MakeHit( 88.0*PI/180.0, false, false );
	const long N = 20000;

	CHECK( DuplicateDirectionCalls( schlick, ri, st, N, 909001 ) == 0, "Schlick per-channel: no duplicate specular directions (DL-101)" );
	CHECK( DuplicateDirectionCalls( wardI,   ri, st, N, 909101 ) == 0, "WardIsotropic per-channel: no duplicate specular directions (DL-101)" );
	CHECK( DuplicateDirectionCalls( wardA,   ri, st, N, 909201 ) == 0, "WardAnisotropic per-channel: no duplicate specular directions (DL-101)" );

	wardA->release(); wardI->release(); schlick->release();
	alphaX->release(); alpha->release(); rough->release(); ay->release(); iso->release(); spec->release(); diff->release();
}

//////////////////////////////////////////////////////////////////////
// DL-127
//////////////////////////////////////////////////////////////////////
// Largest |kray*pdf/(f*cos) - 1| over the specular draws; returns the
// number of usable draws through `used`.  channel<0: MaxValue (grey).
static double WorstKrayRatioDeviation( ISPF& spf, const IBSDF& brdf, const RayIntersectionGeometric& ri,
	ISampler& sampler, const IORStack& st, unsigned int nDraws, int channel, unsigned int& used )
{
	const Vector3 n = ri.onb.w();
	double worst = 0;
	used = 0;
	for( unsigned int s = 0; s < nDraws; s++ ) {
		ScatteredRayContainer sc;
		spf.Scatter( ri, sampler, sc, st );
		for( unsigned int i = 0; i < sc.Count(); i++ ) {
			const ScatteredRay& sr = sc[i];
			if( sr.type != ScatteredRay::eRayReflection || sr.pdf <= 0 ) continue;
			const Vector3 wo = Vector3Ops::Normalize( sr.ray.Dir() );
			const double cosO = Vector3Ops::Dot( wo, n );
			if( cosO <= 0 ) continue;
			const RISEPel f = brdf.value( wo, ri );
			const double fI = channel < 0 ? ColorMath::MaxValue( f ) : f[channel];
			const double kI = channel < 0 ? ColorMath::MaxValue( sr.kray ) : sr.kray[channel];
			if( fI <= 0 || kI <= 0 ) continue;
			const double r = (kI * sr.pdf) / (fI * cosO);
			if( !std::isfinite( r ) ) continue;
			worst = std::max( worst, fabs( r - 1.0 ) );
			used++;
		}
	}
	return worst;
}

static void TestDL127()
{
	std::cout << "-- DL-127: SchlickSPF kray * pdf == BRDF f * cos on every specular draw" << std::endl;

	RandomNumberGenerator rng( 127127 );
	IndependentSampler sampler( rng );
	IORStack st = MakeTestIORStack( g_stubObject );

	UniformColorPainter* black = new UniformColorPainter( RISEPel(0,0,0) ); black->addref();

	const double rhos[]   = { 0.1, 0.9 };
	const double roughs[] = { 0.1, 0.5 };
	const double isos[]   = { 1.0, 0.5 };
	const double degs[]   = { 0.0, 60.0 };

	for( double rho : rhos ) for( double r : roughs ) for( double p : isos ) {
		UniformColorPainter* rs = new UniformColorPainter( RISEPel(rho,rho,rho) ); rs->addref();
		UniformScalarPainter* rough = new UniformScalarPainter( r ); rough->addref();
		UniformScalarPainter* iso = new UniformScalarPainter( p ); iso->addref();
		SchlickSPF* spf = new SchlickSPF( *black, *rs, *rough, *iso ); spf->addref();
		SchlickBRDF* brdf = new SchlickBRDF( *black, *rs, *rough, *iso ); brdf->addref();
		for( double d : degs ) {
			const RayIntersectionGeometric ri = MakeHit( d*PI/180.0, false, true );
			unsigned int used = 0;
			const double dev = WorstKrayRatioDeviation( *spf, *brdf, ri, sampler, st, 300, -1, used );
			CHECK( used > 20, "DL-127: enough specular draws" );
			// Exact arithmetic identity; slack is FP rounding only.
			CHECK( dev < 1e-6, "DL-127: kray*pdf == f*cos per draw rho=" + std::to_string(rho) + " r=" + std::to_string(r)
				+ " iso=" + std::to_string(p) + " theta=" + std::to_string(d) );
		}
		brdf->release(); spf->release(); iso->release(); rough->release(); rs->release();
	}

	// Per-channel branch: same identity per lane.
	{
		RGBScalarPainter* rough = new RGBScalarPainter( 0.08, 0.35, 0.9 ); rough->addref();
		UniformScalarPainter* iso = new UniformScalarPainter( 0.6 ); iso->addref();
		UniformColorPainter* rs = new UniformColorPainter( RISEPel(0.2,0.5,0.85) ); rs->addref();
		SchlickSPF* spf = new SchlickSPF( *black, *rs, *rough, *iso ); spf->addref();
		SchlickBRDF* brdf = new SchlickBRDF( *black, *rs, *rough, *iso ); brdf->addref();
		const RayIntersectionGeometric ri = MakeHit( 60.0*PI/180.0, false, true );
		for( int ch = 0; ch < 3; ch++ ) {
			unsigned int used = 0;
			const double dev = WorstKrayRatioDeviation( *spf, *brdf, ri, sampler, st, 300, ch, used );
			CHECK( used > 20, "DL-127 per-channel: enough specular draws" );
			CHECK( dev < 1e-6, "DL-127: per-channel kray*pdf == f*cos ch=" + std::to_string(ch) );
		}
		brdf->release(); spf->release(); rs->release(); iso->release(); rough->release();
	}

	black->release();
}

//////////////////////////////////////////////////////////////////////
// DL-65
//////////////////////////////////////////////////////////////////////
static RayIntersectionGeometric MakeFilterHit( double thetaDeg, Scalar filterWidth )
{
	const double th = thetaDeg * PI / 180.0;
	const Vector3 view( sin(th), 0, cos(th) );
	const Ray ray( Point3( view.x, view.y, view.z ), -view );
	const RasterizerState rs = { 0, 0 };
	RayIntersectionGeometric ri( ray, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.ptCoord = Point2( 0.5, 0.5 );
	ri.ambientIOR = 1.0;
	ri.glossyFilterWidth = filterWidth;
	return ri;
}

static Vector3 Dir( double thetaDeg, double azDeg )
{
	const double t = thetaDeg*PI/180.0, p = azDeg*PI/180.0;
	return Vector3( sin(t)*cos(p), sin(t)*sin(p), cos(t) );
}

// Max relative error of raw+filter vs pre-widened+0 over 4 probe directions.
template <class MakeBRDF>
static double FilterMaxRelErr( MakeBRDF make, Scalar rawRough, Scalar filterWidth, double thetaDeg, bool nm, double nmVal )
{
	const Scalar eff = r_min( rawRough + filterWidth, Scalar(1.0) );
	UniformScalarPainter* pRaw = new UniformScalarPainter( rawRough ); pRaw->addref();
	UniformScalarPainter* pRef = new UniformScalarPainter( eff ); pRef->addref();
	IBSDF* raw = make( *pRaw );
	IBSDF* ref = make( *pRef );
	const RayIntersectionGeometric riRaw = MakeFilterHit( thetaDeg, filterWidth );
	const RayIntersectionGeometric riRef = MakeFilterHit( thetaDeg, 0.0 );
	const double th[] = { thetaDeg, 20.0, 55.0, 75.0 };
	const double az[] = { 180.0, 0.0, 90.0, 45.0 };
	double worst = 0;
	for( int i = 0; i < 4; i++ ) {
		const Vector3 wo = Dir( th[i], az[i] );
		if( nm ) {
			const double a = raw->valueNM( wo, riRaw, nmVal ), b = ref->valueNM( wo, riRef, nmVal );
			worst = std::max( worst, fabs(a-b) / std::max( 1e-12, fabs(b) ) );
		} else {
			const RISEPel a = raw->value( wo, riRaw ), b = ref->value( wo, riRef );
			for( int c = 0; c < 3; c++ )
				worst = std::max( worst, fabs(a[c]-b[c]) / std::max( 1e-12, fabs(b[c]) ) );
		}
	}
	raw->release(); ref->release(); pRaw->release(); pRef->release();
	return worst;
}

static void TestDL65()
{
	std::cout << "-- DL-65: CookTorrance/Schlick BRDF value widens roughness by glossyFilterWidth" << std::endl;

	UniformColorPainter* diff = new UniformColorPainter( RISEPel(0.3,0.3,0.3) ); diff->addref();
	UniformColorPainter* spec = new UniformColorPainter( RISEPel(0.5,0.5,0.5) ); spec->addref();
	UniformScalarPainter* ior = new UniformScalarPainter( 2.74 ); ior->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 3.79 ); ext->addref();
	UniformScalarPainter* iso = new UniformScalarPainter( 0.5 ); iso->addref();

	// Each factory builds a fresh BRDF around a given roughness (alpha for
	// Cook-Torrance's masking slot, roughness for Schlick).
	auto makeCT = [&]( IScalarPainter& m ) -> IBSDF* {
		IBSDF* b = new CookTorranceBRDF( *diff, *spec, m, *ior, *ext ); b->addref();
		return b;
	};
	auto makeSch = [&]( IScalarPainter& m ) -> IBSDF* {
		IBSDF* b = new SchlickBRDF( *diff, *spec, m, *iso ); b->addref();
		return b;
	};

	const struct { Scalar rough, w; double th; } cfg[] = {
		{ 0.2, 0.0, 30.0 },   // zero-filter control
		{ 0.2, 0.3, 30.0 },
		{ 0.1, 0.25, 45.0 },
		{ 0.4, 0.7, 20.0 }    // saturation (rough+w > 1 clamps)
	};
	for( const auto& c : cfg ) {
		const std::string tag = " rough=" + std::to_string(c.rough) + " W=" + std::to_string(c.w);
		CHECK( FilterMaxRelErr( makeCT,  c.rough, c.w, c.th, false, 0 )     <= 1e-6, "CookTorranceBRDF::value widens by glossyFilterWidth (DL-65)" + tag );
		CHECK( FilterMaxRelErr( makeCT,  c.rough, c.w, c.th, true,  550.0 ) <= 1e-6, "CookTorranceBRDF::valueNM widens by glossyFilterWidth (DL-65)" + tag );
		CHECK( FilterMaxRelErr( makeSch, c.rough, c.w, c.th, false, 0 )     <= 1e-6, "SchlickBRDF::value widens by glossyFilterWidth (DL-65)" + tag );
		CHECK( FilterMaxRelErr( makeSch, c.rough, c.w, c.th, true,  550.0 ) <= 1e-6, "SchlickBRDF::valueNM widens by glossyFilterWidth (DL-65)" + tag );
	}
	iso->release(); ext->release(); ior->release(); spec->release(); diff->release();
}

int main()
{
	std::cout << "===== FrozenLegacySPFGatesTest (DL-100 / DL-101 / DL-127 / DL-65) =====" << std::endl;
	GlobalLog();
	g_stubObject = new StubObject();
	g_stubObject->addref();

	TestDL100();
	TestDL101();
	TestDL127();
	TestDL65();

	std::cout << "\nChecks: " << g_checks << " Failures: " << g_failures << std::endl;
	if( g_failures == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	return 1;
}
