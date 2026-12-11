//////////////////////////////////////////////////////////////////////
//
//  PainterRuntimeSuiteTest.cpp
//  Consolidated painter radiance forwarding, manager removal sync, and volume accessor tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Painters/Painter.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Interfaces/IFunction1D.h"
#include "../src/Library/Interfaces/IPiecewiseFunction.h"
#include "../src/Library/Utilities/Color/Color.h"
#include "../src/Library/Utilities/Color/RGBSpectra.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Job.h"
#include "../src/Library/Managers/GenericManager.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Interfaces/IFunction1DManager.h"
#include "../src/Library/Interfaces/IFunction2D.h"
#include "../src/Library/Interfaces/IFunction2DManager.h"
#include <cstdlib>
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Volume/VolumeAccessor_Painter.h"
#include "../src/Library/Volume/VolumeAccessor_TRI.h"
#include "../src/Library/Volume/VolumeAccessor_NNB.h"
#include "../src/Library/Volume/VolumeAccessor_TriCubic.h"
#include "../src/Library/Utilities/CubicInterpolator.h"
#include "../src/Library/Utilities/MajorantGrid.h"

// ============================================================================
//  Sub-suite: PainterRadianceForwardingTest (from PainterRadianceForwardingTest.cpp)
// ============================================================================
namespace Suite_PainterRadianceForwardingTest {
//////////////////////////////////////////////////////////////////////
//
//  PainterRadianceForwardingTest.cpp - Stage C slice 2 regression:
//    SINGLE-SOURCE forwarding painters must forward `GetRadianceNM`
//    to the same source they forward `GetColorNM` to, at the same
//    transformed `ri`.
//
//  WHY THIS EXISTS.  `IPainter::GetRadianceNM`'s default uplifts the
//  painter's COMPOSED `GetColor` through the Jakob-Hanika LUT as an
//  illuminant.  That is the correct semantics for a painter that
//  genuinely BLENDS several sources (blend / ramp / noise-interpolated
//  a-vs-b): what such a painter emits IS its composed colour.  It is
//  the WRONG semantics for a painter that composes nothing and merely
//  re-parameterises or selects — a UV transform, a mapping projection,
//  a checker/lines/voronoi selector, a scatter stamp, a hex tiling.
//  For those, the default discards the chosen source's own spectrum:
//
//    * a `spectral_painter` behind a `uv_transform` on a luminaire's
//      exitance gets re-uplifted from its RGB projection (wrong
//      spectrum), and
//    * a `piecewise_linear_function`-backed painter
//      (Function1DSpectralPainter), whose `GetColor` returns BLACK,
//      emits exactly ZERO.
//
//  The second case is what this test pins: every wrapper below is
//  built over a Function1DSpectralPainter with a strongly non-flat
//  SPD.  With the `GetRadianceNM` override removed from any wrapper,
//  that wrapper's GetRadianceNM collapses to 0 and the corresponding
//  checks fail — the mutation is unambiguous.
//
//  A second painter (UVSpectralEchoPainter) has a UV-DEPENDENT
//  radiance, which pins the OTHER half of the contract: the wrapper
//  must forward the TRANSFORMED `ri`, not the original one.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int s_pass = 0;
	int s_fail = 0;

	void Check( bool ok, const char* what )
	{
		if( ok ) {
			++s_pass;
		} else {
			++s_fail;
			std::cout << "  FAIL: " << what << "\n";
		}
	}

	bool Close( double a, double b, double eps = 1e-9 )
	{
		return std::fabs( a - b ) <= eps;
	}

	RayIntersectionGeometric MakeRiAtUV( const Scalar u, const Scalar v )
	{
		const Ray r( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) );
		RayIntersectionGeometric ri( r, nullRasterizerState );
		ri.bHit = true;
		ri.ptIntersection = Point3( u, v, 0 );
		ri.ptObjIntersec = Point3( u, v, 0 );
		ri.ptCoord = Point2( u, v );
		ri.ptCoord1 = Point2( u, v );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = Vector3( 0, 0, 1 );
		return ri;
	}

	// A physically-authored SPD bound through `piecewise_linear_function`
	// -> `Function1DSpectralPainter`.  Deliberately steep so a wrapper
	// that re-uplifts an RGB projection cannot accidentally reproduce it,
	// and non-zero everywhere in the sampled range so "> 0" is a real
	// assertion.  Function1DSpectralPainter::GetColor is BLACK, which is
	// what makes the missing-override mutation collapse to exactly 0.
	IPainter* MakeSpectralSource()
	{
		IPiecewiseFunction1D* f = 0;
		RISE_API_CreatePiecewiseLinearFunction1D( &f );
		const Scalar x[] = { 380, 450, 550, 650, 780 };
		const Scalar y[] = { 0.10, 0.90, 0.30, 2.50, 0.40 };
		f->addControlPoints( 5, x, y );

		IPainter* p = 0;
		RISE_API_CreateFunction1DSpectralPainter( &p, *f );
		f->release();
		return p;
	}

	// UV-dependent spectral source: radiance = u * 1000 + v * 10 + nm.
	// Reading a wrapper's GetRadianceNM therefore reveals EXACTLY which
	// (u, v) the wrapper sampled at — the same trick UVTransformPainterTest
	// uses on the RGB path with UVEchoPainter.  GetColor is black here too,
	// mirroring Function1DSpectralPainter, so a wrapper that fell back to
	// the composed-GetColor default would read 0 rather than a plausible
	// wrong number.
	class UVSpectralEchoPainter : public Painter
	{
	public:
		UVSpectralEchoPainter() {}
	protected:
		virtual ~UVSpectralEchoPainter() {}
	public:
		RISEPel GetColor( const RayIntersectionGeometric& ) const
		{
			return RISEPel( 0, 0, 0 );
		}
		Scalar GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const
		{
			return ri.ptCoord.x * Scalar( 1000 ) + ri.ptCoord.y * Scalar( 10 ) + nm;
		}
		Scalar GetRadianceNM( const RayIntersectionGeometric& ri, const Scalar nm ) const
		{
			return GetColorNM( ri, nm );
		}
		Scalar GetAlpha( const RayIntersectionGeometric& ) const { return Scalar( 1 ); }
		IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
		void SetIntermediateValue( const IKeyframeParameter& ) {}
		void RegenerateData() {}
	};

	// UV-INDEPENDENT source with GetColorNM and GetRadianceNM carrying two
	// deliberately unrelated, strongly-differing formulas of `nm` (used
	// to independently reconstruct StochasticTilePainter's output below
	// without duplicating its internal hash-tiling; see TestScatterAndTiling).
	class SplitColorRadiancePainter : public Painter
	{
	public:
		SplitColorRadiancePainter() {}
	protected:
		virtual ~SplitColorRadiancePainter() {}
	public:
		RISEPel GetColor( const RayIntersectionGeometric& ) const { return RISEPel( 0, 0, 0 ); }
		Scalar GetColorNM( const RayIntersectionGeometric&, const Scalar nm ) const
		{
			return Scalar( 100 ) + nm;
		}
		Scalar GetRadianceNM( const RayIntersectionGeometric&, const Scalar nm ) const
		{
			return Scalar( 5000 ) - Scalar( 3 ) * nm;
		}
		Scalar GetAlpha( const RayIntersectionGeometric& ) const { return Scalar( 1 ); }
		IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
		void SetIntermediateValue( const IKeyframeParameter& ) {}
		void RegenerateData() {}
	};

	const Scalar kNMs[] = { 420, 500, 560, 640, 700 };
	const int kNumNM = 5;

	// Core contract for a single-source forwarder: at every wavelength the
	// wrapper's radiance equals the source's radiance at the ri the wrapper
	// chose, and it is non-zero (the missing-override mutation gives 0).
	void CheckForwardsSpectrum(
		const char* label,
		const IPainter& wrapper,
		const IPainter& source,
		const RayIntersectionGeometric& riOuter,
		const RayIntersectionGeometric& riInner )
	{
		bool allMatch = true;
		bool allPositive = true;
		for( int i = 0; i < kNumNM; ++i ) {
			const Scalar got = wrapper.GetRadianceNM( riOuter, kNMs[i] );
			const Scalar want = source.GetRadianceNM( riInner, kNMs[i] );
			if( !Close( double( got ), double( want ), 1e-12 ) ) {
				allMatch = false;
				std::printf( "    %s: nm=%g got=%.12g want=%.12g\n",
					label, double( kNMs[i] ), double( got ), double( want ) );
			}
			if( !( double( got ) > 0.0 ) ) allPositive = false;
		}
		std::string m1 = std::string( label ) + ": GetRadianceNM == wrapped source's GetRadianceNM";
		std::string m2 = std::string( label ) + ": GetRadianceNM > 0 (would be 0 without the override)";
		Check( allMatch, m1.c_str() );
		Check( allPositive, m2.c_str() );
	}
}

//////////////////////////////////////////////////////////////////////
// 1. uv_transform_painter
//////////////////////////////////////////////////////////////////////
static void TestUVTransform()
{
	std::cout << "\n[1] uv_transform_painter\n";
	IPainter* src = MakeSpectralSource();
	IPainter* wrapper = 0;
	RISE_API_CreateUVTransformPainter( &wrapper, *src,
		/*offset_u*/ 0.1, /*offset_v*/ 0.2, /*rotation*/ 0.0,
		/*scale_u*/ 2.0, /*scale_v*/ 3.0 );

	const RayIntersectionGeometric ri = MakeRiAtUV( 0.25, 0.5 );
	// Function1DSpectralPainter ignores ri, so ri==ri here is fine for
	// the spectrum-identity half; the ri-plumbing half is the echo test.
	CheckForwardsSpectrum( "uv_transform", *wrapper, *src, ri, ri );
	wrapper->release();
	src->release();

	// ri plumbing: the wrapper must sample at the TRANSFORMED uv.
	UVSpectralEchoPainter* echo = new UVSpectralEchoPainter();
	echo->addref();
	IPainter* w2 = 0;
	RISE_API_CreateUVTransformPainter( &w2, *echo,
		0.1, 0.2, 0.0, 2.0, 3.0 );
	// (u,v) = (1,1) -> scale (2,3) -> translate -> (2.1, 3.2)
	const RayIntersectionGeometric ri2 = MakeRiAtUV( 1.0, 1.0 );
	const Scalar got = w2->GetRadianceNM( ri2, Scalar( 550 ) );
	const Scalar want = Scalar( 2.1 ) * Scalar( 1000 ) + Scalar( 3.2 ) * Scalar( 10 ) + Scalar( 550 );
	Check( Close( double( got ), double( want ), 1e-9 ),
	       "uv_transform: GetRadianceNM sampled at the TRANSFORMED uv" );
	w2->release();
	echo->release();
}

//////////////////////////////////////////////////////////////////////
// 2. mapping_painter (uv projection + triplanar partition)
//////////////////////////////////////////////////////////////////////
static void TestMapping()
{
	std::cout << "\n[2] mapping_painter\n";
	IPainter* src = MakeSpectralSource();

	// Proj_UV
	IPainter* wUV = 0;
	RISE_API_CreateMappingPainter( &wUV, *src, /*projection*/ 0,
		Vector3( 1, 1, 1 ), Vector3( 0, 0, 0 ), Vector3( 0, 0, 0 ), 4.0 );
	const RayIntersectionGeometric ri = MakeRiAtUV( 0.3, 0.7 );
	CheckForwardsSpectrum( "mapping(uv)", *wUV, *src, ri, ri );
	wUV->release();

	// Proj_Triplanar: the three projections' weights sum to 1, so a
	// source with a ri-independent spectrum must come back unchanged.
	IPainter* wTri = 0;
	RISE_API_CreateMappingPainter( &wTri, *src, /*projection*/ 3,
		Vector3( 1, 1, 1 ), Vector3( 0, 0, 0 ), Vector3( 0, 0, 0 ), 4.0 );
	CheckForwardsSpectrum( "mapping(triplanar)", *wTri, *src, ri, ri );
	wTri->release();

	src->release();

	// ri plumbing on the uv projection: scale 2/3, no rotation, translate
	// 0.1/0.2.  Independently derived expected value (same style as
	// TestUVTransform): MappingPainter::ApplyUV computes
	// (cosRz*scaleU*u - sinRz*scaleV*v + translateU,
	//  sinRz*scaleU*u + cosRz*scaleV*v + translateV); with rotateDeg=0
	// (cosRz=1, sinRz=0) that is just (scaleU*u + translateU,
	// scaleV*v + translateV) = (2*1.0+0.1, 3*1.0+0.2) = (2.1, 3.2).
	UVSpectralEchoPainter* echo = new UVSpectralEchoPainter();
	echo->addref();
	IPainter* w2 = 0;
	RISE_API_CreateMappingPainter( &w2, *echo, /*projection*/ 0,
		Vector3( 2, 3, 1 ), Vector3( 0, 0, 0 ), Vector3( 0.1, 0.2, 0 ), 4.0 );
	const RayIntersectionGeometric ri2 = MakeRiAtUV( 1.0, 1.0 );
	const Scalar gotRad = w2->GetRadianceNM( ri2, Scalar( 550 ) );
	const Scalar want = Scalar( 2.1 ) * Scalar( 1000 ) + Scalar( 3.2 ) * Scalar( 10 ) + Scalar( 550 );
	Check( Close( double( gotRad ), double( want ), 1e-9 ),
	       "mapping(uv): GetRadianceNM sampled at the TRANSFORMED uv" );
	// GetColorNM must agree with GetRadianceNM here too (echo painter has
	// no colour-vs-radiance distinction) -- keeps the original same-uv
	// cross-check as a second, independent assertion rather than the sole one.
	const Scalar gotCol = w2->GetColorNM( ri2, Scalar( 550 ) );
	Check( Close( double( gotCol ), double( want ), 1e-9 ),
	       "mapping(uv): GetColorNM sampled at the TRANSFORMED uv" );
	w2->release();
	echo->release();
}

//////////////////////////////////////////////////////////////////////
// 3. texcoord1_painter
//////////////////////////////////////////////////////////////////////
static void TestTexCoord1()
{
	std::cout << "\n[3] texcoord1_painter\n";
	IPainter* src = MakeSpectralSource();
	IPainter* wrapper = 0;
	RISE_API_CreateTexCoord1Painter( &wrapper, *src );
	const RayIntersectionGeometric ri = MakeRiAtUV( 0.4, 0.6 );
	CheckForwardsSpectrum( "texcoord1", *wrapper, *src, ri, ri );
	wrapper->release();
	src->release();

	// ri plumbing: with bHasTexCoord1 the wrapper must sample ptCoord1.
	UVSpectralEchoPainter* echo = new UVSpectralEchoPainter();
	echo->addref();
	IPainter* w2 = 0;
	RISE_API_CreateTexCoord1Painter( &w2, *echo );
	RayIntersectionGeometric ri2 = MakeRiAtUV( 0.1, 0.2 );
	ri2.bHasTexCoord1 = true;
	ri2.ptCoord1 = Point2( 0.7, 0.9 );
	const Scalar got = w2->GetRadianceNM( ri2, Scalar( 500 ) );
	const Scalar want = Scalar( 0.7 ) * Scalar( 1000 ) + Scalar( 0.9 ) * Scalar( 10 ) + Scalar( 500 );
	Check( Close( double( got ), double( want ), 1e-9 ),
	       "texcoord1: GetRadianceNM sampled at ptCoord1, not ptCoord" );
	w2->release();
	echo->release();
}

//////////////////////////////////////////////////////////////////////
// 4. Selector painters: checker / lines / voronoi2d / voronoi3d.
//    Each picks ONE child; both children are spectral here, with
//    different SPDs, so the result must equal one of them exactly.
//////////////////////////////////////////////////////////////////////
static void TestSelectors()
{
	std::cout << "\n[4] selector painters (checker / lines / voronoi)\n";

	IPainter* a = MakeSpectralSource();
	IPainter* bUniform = 0;
	// A second, DIFFERENT spectral child so "matches one of them" is a
	// real constraint: a mid-grey uniform colour painter's GetRadianceNM
	// is the illuminant uplift of (0.5, 0.5, 0.5).
	RISE_API_CreateUniformColorPainter( &bUniform, RISEPel( 0.5, 0.5, 0.5 ) );

	struct Case { const char* name; IPainter* w; };
	std::vector<Case> cases;

	IPainter* checker = 0;
	RISE_API_CreateCheckerPainter( &checker, 0.25, *a, *bUniform );
	cases.push_back( Case{ "checker", checker } );

	IPainter* lines = 0;
	RISE_API_CreateLinesPainter( &lines, 0.25, *a, *bUniform, true );
	cases.push_back( Case{ "lines", lines } );

	// voronoi2d: two generators, one spectral child and one uniform,
	// with a zero-width border so the border painter is never selected.
	IPainter* voronoi = 0;
	{
		std::vector<Point2> pts;
		pts.push_back( Point2( 0.25, 0.25 ) );
		pts.push_back( Point2( 0.75, 0.75 ) );
		std::vector<IPainter*> childs;
		childs.push_back( a );
		childs.push_back( bUniform );
		RISE_API_CreateVoronoi2DPainter( &voronoi, pts, childs, *bUniform, 0.0 );
	}
	cases.push_back( Case{ "voronoi2d", voronoi } );

	// voronoi3d: same generator-picks-one-child contract, but the
	// generators and the query point are Point3 (z=0 plane here, since
	// MakeRiAtUV puts (u,v,0) in both ptIntersection and ptObjIntersec).
	// RISE_API_CreateVoronoi3DPainter (the non-WithSpace overload) samples
	// ptObjIntersec, which MakeRiAtUV also sets, so this exercises the
	// same code path CheckerPainter/LinesPainter/Voronoi2DPainter do.
	IPainter* voronoi3d = 0;
	{
		std::vector<Point3> pts;
		pts.push_back( Point3( 0.25, 0.25, 0 ) );
		pts.push_back( Point3( 0.75, 0.75, 0 ) );
		std::vector<IPainter*> childs;
		childs.push_back( a );
		childs.push_back( bUniform );
		RISE_API_CreateVoronoi3DPainter( &voronoi3d, pts, childs, *bUniform, 0.0 );
	}
	cases.push_back( Case{ "voronoi3d", voronoi3d } );

	for( std::size_t c = 0; c < cases.size(); ++c ) {
		bool ok = true;
		bool sawSpectralChild = false;
		// Sweep UV so both branches of the selector are hit.
		for( int iu = 0; iu < 8; ++iu ) {
			for( int iv = 0; iv < 8; ++iv ) {
				const RayIntersectionGeometric ri =
					MakeRiAtUV( Scalar( iu ) * Scalar( 0.13 ), Scalar( iv ) * Scalar( 0.17 ) );
				for( int i = 0; i < kNumNM; ++i ) {
					const Scalar got = cases[c].w->GetRadianceNM( ri, kNMs[i] );
					const Scalar wa = a->GetRadianceNM( ri, kNMs[i] );
					const Scalar wb = bUniform->GetRadianceNM( ri, kNMs[i] );
					const bool matchA = Close( double( got ), double( wa ), 1e-12 );
					const bool matchB = Close( double( got ), double( wb ), 1e-12 );
					if( !matchA && !matchB ) ok = false;
					if( matchA && !matchB ) sawSpectralChild = true;
				}
			}
		}
		std::string m1 = std::string( cases[c].name ) + ": GetRadianceNM equals one CHILD's GetRadianceNM";
		std::string m2 = std::string( cases[c].name ) + ": the spectral child's SPD reaches the output";
		Check( ok, m1.c_str() );
		Check( sawSpectralChild, m2.c_str() );
		cases[c].w->release();
	}

	bUniform->release();
	a->release();
}

//////////////////////////////////////////////////////////////////////
// 5. scatter_painter (coverage compose) and stochastic_tile_painter
//    (single-source hex reconstruction).
//////////////////////////////////////////////////////////////////////
static void TestScatterAndTiling()
{
	std::cout << "\n[5] scatter_painter / stochastic_tile_painter\n";

	// Scatter with probability 0: no stamp is ever placed, so every
	// query is pure BACKGROUND -- a clean forward through the wrapper.
	{
		IPainter* stamp = 0;
		RISE_API_CreateUniformColorPainter( &stamp, RISEPel( 1, 1, 1 ) );
		IPainter* bg = MakeSpectralSource();
		IPainter* w = 0;
		RISE_API_CreateScatterPainter( &w, *stamp, *bg,
			/*cellScale*/ 4.0, /*stampScale*/ 0.5, /*jitterPosition*/ 0.0,
			/*jitterRotationDeg*/ 0.0, /*jitterScale*/ 0.0,
			/*probability*/ 0.0, /*seed*/ 7 );
		const RayIntersectionGeometric ri = MakeRiAtUV( 0.33, 0.61 );
		CheckForwardsSpectrum( "scatter(background)", *w, *bg, ri, ri );
		w->release();
		bg->release();
		stamp->release();
	}

	// Stochastic tiling reads ONE source at three hash-offset UVs and
	// recombines them about the authored mean:
	//   result = mu + sum_k( (s_k - mu) * w_k ) / sqrt(sum_k w_k^2)
	// where (w_k, uv_k) come from the SAME ComputeHexTiling(ri.ptCoord)
	// call in GetColorNM and GetRadianceNM (StochasticTilePainter.cpp
	// calls it identically in both -- "structural twins"), and `mu` is
	// RGBAlbedoSpectrum::FromRGB(mean).Eval(nm) for GetColorNM vs
	// RGBIlluminantSpectrum::FromRGB(mean).Eval(nm) for GetRadianceNM.
	//
	// ComputeHexTiling is `protected` (not reachable from this free
	// function without duplicating the Worley-hash tiling), so reproduce
	// the hashing is impractical here.  Instead: drive the source with
	// SplitColorRadiancePainter, whose GetColorNM and GetRadianceNM are
	// UV-INDEPENDENT and carry two strongly different formulas of `nm`.
	// Because the source is UV-independent, all three hash-offset samples
	// read the identical value in each call, collapsing the sum to a
	// single unknown `S = sum_k w_k / sqrt(sum_k w_k^2)` -- shared between
	// the two calls because they tile the SAME ri.ptCoord. Solve for S
	// from the (independently-checkable) GetColorNM equation, then
	// predict GetRadianceNM from it using the illuminant-space `mu` and
	// the source's own (very different) GetRadianceNM value, and assert
	// the wrapper's actual GetRadianceNM matches that prediction to 1e-9.
	// This is sensitive to exactly the mutations the override exists to
	// prevent: reverting to `meanSpec` (wrong mu) or to
	// `source.GetColorNM` (wrong s) inside GetRadianceNM both break the
	// prediction, since here GetColorNM and GetRadianceNM genuinely
	// differ.
	{
		SplitColorRadiancePainter* src = new SplitColorRadiancePainter();
		src->addref();
		IPainter* w = 0;
		const RISEPel mean( 0.5, 0.2, 0.8 );
		RISE_API_CreateStochasticTilePainter( &w, *src,
			/*tileScale*/ 4.0, /*seed*/ 11,
			/*mean*/ mean, /*blendGamma*/ 1.0 );

		const RayIntersectionGeometric ri = MakeRiAtUV( 0.21, 0.44 );
		bool matches = true;
		bool positive = true;
		bool sAwayFromLatticeVertex = true;
		for( int i = 0; i < kNumNM; ++i ) {
			const Scalar nm = kNMs[i];
			const double muC = double( RGBAlbedoSpectrum::FromRGB( mean ).Eval( nm ) );
			const double muR = double( RGBIlluminantSpectrum::FromRGB( mean ).Eval( nm ) );
			const double sC = double( src->GetColorNM( ri, nm ) );
			const double sR = double( src->GetRadianceNM( ri, nm ) );
			const double Rc = double( w->GetColorNM( ri, nm ) );
			const double Rr = double( w->GetRadianceNM( ri, nm ) );

			// S is shared between the two reconstructions (same ri.ptCoord
			// -> same ComputeHexTiling weights); sC != muC by construction
			// (100+nm is far from a [0,1]-clamped albedo mean) so this
			// division is safe.
			const double S = ( Rc - muC ) / ( sC - muC );

			// S = sum_k w_k / sqrt(sum_k w_k^2) is exactly 1 at (and only
			// at) a hex-lattice VERTEX, where a single w_k = 1 and the
			// other two are 0 -- sqrt(1^2) = 1.  At a lattice vertex the
			// whole S-dependent term collapses to `s - mu` regardless of
			// S's actual formula, so a mutation that swapped in the wrong
			// mean (`muC` for `muR`, i.e. reverting to `meanSpec` inside
			// GetRadianceNM) would still satisfy the prediction below by
			// coincidence and this test would go blind to exactly the bug
			// it exists to catch.  MakeRiAtUV(0.21, 0.44) at tileScale=4.0
			// must NOT land on a lattice vertex; assert S is bounded away
			// from 1 so a future UV/tileScale change can't silently
			// re-introduce the blind spot.
			if( !( S > 1.0 + 1e-3 ) ) {
				sAwayFromLatticeVertex = false;
				std::printf( "    stochastic_tile: nm=%g S=%.12g not bounded away from the "
					"lattice-vertex value 1.0 -- mean-swap mutations would go undetected\n",
					double( nm ), S );
			}

			const double RrPredicted = muR + ( sR - muR ) * S;

			if( !Close( Rr, RrPredicted, 1e-9 ) ) {
				matches = false;
				std::printf( "    stochastic_tile: nm=%g Rr=%.12g predicted=%.12g\n",
					double( nm ), Rr, RrPredicted );
			}
			if( !( Rr > 0.0 ) ) positive = false;
		}
		Check( sAwayFromLatticeVertex,
		       "stochastic_tile: S is bounded away from the hex-lattice-vertex value 1.0 "
		       "(otherwise the mean-swap mutation the test targets is invisible)" );
		Check( matches,
		       "stochastic_tile: GetRadianceNM matches the independently-derived "
		       "illuminant-space reconstruction (RGBIlluminantSpectrum::FromRGB(mean).Eval(nm))" );
		Check( positive,
		       "stochastic_tile: GetRadianceNM > 0 (would be 0 without the override)" );
		w->release();
		src->release();
	}
}

//////////////////////////////////////////////////////////////////////
// 6. NEGATIVE CONTROL: a genuine BLEND keeps the composed default.
//    blend_painter mixes two sources, so what it EMITS is its composed
//    colour -- and this test must not silently start asserting the
//    forwarding contract on it.
//////////////////////////////////////////////////////////////////////
static void TestBlendKeepsComposedDefault()
{
	std::cout << "\n[6] blend_painter keeps the composed default (negative control)\n";
	IPainter* a = 0;
	RISE_API_CreateUniformColorPainter( &a, RISEPel( 0.8, 0.2, 0.2 ) );
	IPainter* b = 0;
	RISE_API_CreateUniformColorPainter( &b, RISEPel( 0.2, 0.2, 0.8 ) );
	IPainter* mask = 0;
	RISE_API_CreateUniformColorPainter( &mask, RISEPel( 0.5, 0.5, 0.5 ) );
	IPainter* blend = 0;
	RISE_API_CreateBlendPainter( &blend, *a, *b, *mask );

	const RayIntersectionGeometric ri = MakeRiAtUV( 0.5, 0.5 );
	// The default uplifts GetColor(ri) as an illuminant.  Reproduce that
	// here from the public surface: a uniform painter of the blend's
	// composed colour has exactly that GetRadianceNM.
	IPainter* composed = 0;
	RISE_API_CreateUniformColorPainter( &composed, blend->GetColor( ri ) );
	bool ok = true;
	for( int i = 0; i < kNumNM; ++i ) {
		if( !Close( double( blend->GetRadianceNM( ri, kNMs[i] ) ),
		            double( composed->GetRadianceNM( ri, kNMs[i] ) ), 1e-12 ) ) ok = false;
	}
	Check( ok, "blend: GetRadianceNM == illuminant uplift of the COMPOSED colour" );

	composed->release();
	blend->release();
	mask->release();
	b->release();
	a->release();
}

int Run()
{
	std::cout << "PainterRadianceForwardingTest -- Stage C slice 2 single-source forwarders\n";

	TestUVTransform();
	TestMapping();
	TestTexCoord1();
	TestSelectors();
	TestScatterAndTiling();
	TestBlendKeepsComposedDefault();

	std::cout << "\nResults: " << s_pass << " passed, " << s_fail << " failed.\n";
	return ( s_fail == 0 ) ? 0 : 1;
}

} // namespace Suite_PainterRadianceForwardingTest

// ============================================================================
//  Sub-suite: PainterRemovalManagerSyncTest (from PainterRemovalManagerSyncTest.cpp)
// ============================================================================
namespace Suite_PainterRemovalManagerSyncTest {
//////////////////////////////////////////////////////////////////////
//
//  PainterRemovalManagerSyncTest.cpp - Regression tests for the painter
//    dual-registration contract: every Add*Painter registers the SAME
//    painter object in BOTH pPntManager (its primary home) and
//    pFunc2DManager (a secondary IFunction2D index, since a painter
//    IS-A IFunction2D).  Job::RemovePainter must reverse BOTH adds, or
//    a removed painter stays resolvable as a 2D function and a re-add of
//    the same name collides in the function-2D manager.
//
//    The fix is identity-gated: the secondary func2D entry is only
//    dropped when it IS the very painter being removed -- never a
//    standalone `function_2d` chunk that happens to share the name (those
//    register into the same pFunc2DManager namespace).
//
//    See Job::RemovePainter (src/Library/Job.cpp).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) { passCount++; }
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

// Convenience: does the painter manager resolve `name`?
static bool InPainters( Job* job, const char* name )
{
	return job->GetPainters()->GetItem( name ) != nullptr;
}

// Convenience: does the function-2D manager resolve `name`?
static bool InFunc2D( Job* job, const char* name )
{
	return job->GetFunction2Ds()->GetItem( name ) != nullptr;
}

static bool AddPainter( Job* job, const char* name )
{
	const double grey[3] = { 0.5, 0.5, 0.5 };
	// cspace == nullptr -> treated as sRGB (matches the scene-file default).
	return job->AddUniformColorPainter( name, grey, nullptr );
}

//////////////////////////////////////////////////////////////////////
// 1. A painter is registered in BOTH managers, and RemovePainter clears
//    BOTH.  This is the core of the bug: pre-fix, the func2D entry leaked.
//////////////////////////////////////////////////////////////////////

static void TestRemoveClearsBothManagers()
{
	std::cout << "Testing RemovePainter clears both pPntManager and pFunc2DManager..." << std::endl;
	Job* job = new Job();

	Check( AddPainter( job, "p1" ),   "AddUniformColorPainter(p1) succeeds" );
	Check( InPainters( job, "p1" ),   "p1 present in painter manager after add" );
	Check( InFunc2D( job, "p1" ),     "p1 present in function-2D manager after add (dual-register)" );

	Check( job->RemovePainter( "p1" ), "RemovePainter(p1) succeeds" );
	Check( !InPainters( job, "p1" ),  "p1 gone from painter manager after remove" );
	Check( !InFunc2D( job, "p1" ),    "p1 gone from function-2D manager after remove (no stale entry)" );

	job->release();
}

//////////////////////////////////////////////////////////////////////
// 2. Remove-then-re-add under the same name must succeed with no
//    "Item of same name already exists" rejection in EITHER manager.
//    This is the regression the bug caused (the CST incremental re-derive
//    and SceneEditor runtime painter edits hit exactly this path).
//////////////////////////////////////////////////////////////////////

static void TestReAddSameNameSucceeds()
{
	std::cout << "Testing remove + re-add of the same painter name succeeds..." << std::endl;
	Job* job = new Job();

	Check( AddPainter( job, "p2" ),    "first AddUniformColorPainter(p2)" );
	Check( job->RemovePainter( "p2" ), "RemovePainter(p2)" );

	// Pre-fix this returned true at the Job level but left pFunc2DManager
	// dirty; the second add's func2D registration silently failed, and the
	// painter was only half-registered.  Post-fix both managers are clean,
	// so a full re-registration succeeds.
	Check( AddPainter( job, "p2" ),    "re-add AddUniformColorPainter(p2) succeeds" );
	Check( InPainters( job, "p2" ),    "p2 present in painter manager after re-add" );
	Check( InFunc2D( job, "p2" ),      "p2 present in function-2D manager after re-add" );

	// The decisive check: the func2D entry must be the NEWLY re-added
	// painter, not a stale entry left by the first add.  Pre-fix the first
	// RemovePainter left the original painter in pFunc2DManager, so the
	// re-add's func2D registration was refused and the func2D name still
	// resolved to the OLD (removed) object -- a different pointer.
	IPainter*    reAdded = job->GetPainters()->GetItem( "p2" );
	IFunction2D* asFunc2D = job->GetFunction2Ds()->GetItem( "p2" );
	Check( reAdded != nullptr && asFunc2D != nullptr &&
	       asFunc2D == static_cast<IFunction2D*>( reAdded ),
	       "func2D 'p2' resolves to the re-added painter (no stale object)" );

	job->release();
}

//////////////////////////////////////////////////////////////////////
// 3. Identity gate: a standalone function_2d that SHARES a name with a
//    painter must NOT be clobbered when the painter is removed.
//
//    Setup forces the coexistence the gate must defend against:
//      - AddPiecewiseLinearFunction("f1") registers func1D "f1".
//      - AddPiecewiseLinearFunction2D("shared", {"f1"}) registers a
//        standalone IFunction2D "shared" in pFunc2DManager.
//      - AddUniformColorPainter("shared") then succeeds in pPntManager
//        (no painter "shared" yet) but its func2D dual-register is
//        REFUSED ("shared" already taken by the standalone func) -- the
//        Add*Painter code ignores that return value, so painter "shared"
//        and standalone-func2D "shared" now coexist under one name.
//    RemovePainter("shared") must drop ONLY the painter, leaving the
//    standalone function_2d intact.
//////////////////////////////////////////////////////////////////////

static void TestStandaloneFunc2DNotClobbered()
{
	std::cout << "Testing standalone function_2d sharing a name survives RemovePainter..." << std::endl;
	Job* job = new Job();

	const double x[2] = { 0.0, 1.0 };
	const double y[2] = { 0.0, 1.0 };
	Check( job->AddPiecewiseLinearFunction( "f1", x, y, 2, false, 0 ),
	       "AddPiecewiseLinearFunction(f1)" );

	char f1name[] = "f1";
	char* yNames[2] = { f1name, f1name };
	Check( job->AddPiecewiseLinearFunction2D( "shared", x, yNames, 2 ),
	       "AddPiecewiseLinearFunction2D(shared) -> standalone func2D" );
	Check( InFunc2D( job, "shared" ),  "standalone func2D 'shared' present" );
	Check( !InPainters( job, "shared" ), "no painter 'shared' yet" );

	// Painter add succeeds in the painter manager; its func2D dual-register
	// is refused (name taken by the standalone func) and ignored.
	Check( AddPainter( job, "shared" ), "AddUniformColorPainter(shared) succeeds in painter manager" );
	Check( InPainters( job, "shared" ), "painter 'shared' now present" );
	Check( InFunc2D( job, "shared" ),   "func2D 'shared' still the standalone (not the painter)" );

	// The critical assertion: removing the painter must NOT delete the
	// standalone function_2d that merely shares the name.
	Check( job->RemovePainter( "shared" ), "RemovePainter(shared) succeeds" );
	Check( !InPainters( job, "shared" ),   "painter 'shared' removed" );
	Check( InFunc2D( job, "shared" ),      "standalone func2D 'shared' SURVIVES (identity gate)" );

	job->release();
}

//////////////////////////////////////////////////////////////////////
// 4. A painter that is NOT dual-registered into pFunc2DManager removes
//    cleanly (the func2D step is a safe no-op).  AddPiecewiseLinearFunction
//    creates a spectral painter in pPntManager + its SOURCE func1D in
//    pFunc1DManager (a different object, NOT in pFunc2DManager).
//    RemovePainter drops the painter; the primary func1D is intentionally
//    left in place (it is independently referenceable, e.g. by
//    AddPiecewiseLinearFunction2D).  This locks the deliberate scope of the
//    fix -- and the KNOWN LIMITATION it leaves: because the source func1D is
//    retained, a remove-then-re-add of this painter type still collides on
//    the func1D re-registration (see Job::RemovePainter).  That is a separate
//    per-sub-type rollback, out of scope for the func2D-index fix.
//////////////////////////////////////////////////////////////////////

static void TestNonFunc2DPainterRemovesCleanly()
{
	std::cout << "Testing removal of a painter not homed in pFunc2DManager..." << std::endl;
	Job* job = new Job();

	const double x[2] = { 0.0, 1.0 };
	const double y[2] = { 0.0, 1.0 };
	Check( job->AddPiecewiseLinearFunction( "spec", x, y, 2, false, 0 ),
	       "AddPiecewiseLinearFunction(spec)" );
	Check( InPainters( job, "spec" ), "spectral painter 'spec' present in painter manager" );
	Check( !InFunc2D( job, "spec" ),  "'spec' NOT in function-2D manager (func1D-homed)" );
	Check( job->GetFunction1Ds()->GetItem( "spec" ) != nullptr,
	       "'spec' source function1D present in function-1D manager" );

	Check( job->RemovePainter( "spec" ), "RemovePainter(spec) succeeds (func2D step is a no-op)" );
	Check( !InPainters( job, "spec" ),   "painter 'spec' removed" );
	// Intentional scope: the primary source function1D is NOT removed.
	Check( job->GetFunction1Ds()->GetItem( "spec" ) != nullptr,
	       "source function1D 'spec' intentionally retained" );

	job->release();
}

//////////////////////////////////////////////////////////////////////
// 5. Repeated add/remove cycle stays balanced across both managers.
//    A leaked func2D entry would compound and surface here (and under
//    asan/tsan if the suite is run with them).
//////////////////////////////////////////////////////////////////////

static void TestRepeatedCycleStaysBalanced()
{
	std::cout << "Testing repeated add/remove cycle keeps both managers in sync..." << std::endl;
	Job* job = new Job();

	const unsigned int baseFunc2D   = job->GetFunction2Ds()->getItemCount();
	const unsigned int basePainters = job->GetPainters()->getItemCount();

	for( int i = 0; i < 32; ++i ) {
		char nm[16];
		std::snprintf( nm, sizeof(nm), "cyc_%d", i );
		Check( AddPainter( job, nm ),  "cycle add" );
		Check( InPainters( job, nm ),  "cycle: in painter mgr" );
		Check( InFunc2D( job, nm ),    "cycle: in func2D mgr" );
		Check( job->RemovePainter( nm ), "cycle remove" );
		Check( !InPainters( job, nm ), "cycle: out of painter mgr" );
		Check( !InFunc2D( job, nm ),   "cycle: out of func2D mgr" );
	}

	Check( job->GetFunction2Ds()->getItemCount() == baseFunc2D,
	       "function-2D manager count returned to baseline (no leak)" );
	Check( job->GetPainters()->getItemCount() == basePainters,
	       "painter manager count returned to baseline (no leak)" );

	job->release();
}

//////////////////////////////////////////////////////////////////////
// 6. Unknown / null name returns false and does not disturb state.
//////////////////////////////////////////////////////////////////////

static void TestUnknownAndNullName()
{
	std::cout << "Testing RemovePainter on unknown / null name..." << std::endl;
	Job* job = new Job();

	Check( AddPainter( job, "keep" ),     "add a painter to keep" );

	Check( !job->RemovePainter( "nope" ), "RemovePainter(unknown) returns false" );
	Check( !job->RemovePainter( nullptr ),"RemovePainter(null) returns false" );

	// The unrelated painter is untouched in both managers.
	Check( InPainters( job, "keep" ),     "unrelated painter still in painter mgr" );
	Check( InFunc2D( job, "keep" ),       "unrelated painter still in func2D mgr" );

	job->release();
}

//////////////////////////////////////////////////////////////////////

// IJob::RemoveScalarPainter (Phase 0 slice 2c): add then remove, unknown
// name (false + finalize diagnostic), and removal while a material still
// references the painter (same policy as RemovePainter: the manager entry
// goes, the holder keeps its own reference).
static void TestRemoveScalarPainter()
{
	std::cout << "Testing RemoveScalarPainter..." << std::endl;
	Job* job = new Job();
	IJob* ij = job;

	Check( AddPainter( job, "src" ), "add source colour painter" );
	Check( ij->AddPainterChannelScalarPainter( "sp", "src", 0, 1.0, 0.0 ), "add scalar painter sp" );
	Check( job->GetScalarPainters()->GetItem( "sp" ) != nullptr, "sp present in scalar painter manager" );

	Check( ij->RemoveScalarPainter( "sp" ), "RemoveScalarPainter(sp) succeeds" );
	Check( job->GetScalarPainters()->GetItem( "sp" ) == nullptr, "sp gone from scalar painter manager" );
	Check( InPainters( job, "src" ), "colour painter untouched" );
	Check( ij->AddPainterChannelScalarPainter( "sp", "src", 0, 1.0, 0.0 ), "re-add sp under the same name" );

	// Colour and scalar painters live in separate managers and may share a name.
	Check( AddPainter( job, "x" ), "add colour painter x" );
	Check( ij->AddPainterChannelScalarPainter( "x", "src", 0, 1.0, 0.0 ), "add scalar painter x (same name)" );
	Check( ij->RemoveScalarPainter( "x" ), "RemoveScalarPainter(x) succeeds" );
	Check( job->GetScalarPainters()->GetItem( "x" ) == nullptr, "scalar x gone" );
	Check( InPainters( job, "x" ), "same-named colour painter x still in pPntManager" );
	Check( InFunc2D( job, "x" ), "same-named colour painter x still in function-2D index" );
	Check( ij->AddPainterChannelScalarPainter( "x", "src", 0, 1.0, 0.0 ), "re-add scalar x" );
	Check( job->RemovePainter( "x" ), "RemovePainter(x) succeeds" );
	Check( !InPainters( job, "x" ), "colour x gone" );
	Check( job->GetScalarPainters()->GetItem( "x" ) != nullptr, "RemovePainter(x) leaves scalar x in place" );

	std::string diag;
	g_cstFinalizeDiagSink = &diag;
	Check( !ij->RemoveScalarPainter( "nope" ), "RemoveScalarPainter(unknown) returns false" );
	Check( diag.find( "nope" ) != std::string::npos, "unknown name sets the finalize diagnostic" );
	diag.clear();
	Check( !ij->RemoveScalarPainter( nullptr ), "RemoveScalarPainter(null) returns false" );
	Check( !diag.empty(), "null name sets the finalize diagnostic" );
	g_cstFinalizeDiagSink = nullptr;
	Check( job->GetScalarPainters()->GetItem( "sp" ) != nullptr, "unrelated removal did not disturb sp" );

	Check( ij->AddIsotropicPhongMaterial( "mat", "src", "src", "sp" ), "material using sp" );
	Check( job->GetMaterials()->GetItem( "mat" ) != nullptr, "material registered" );
	IScalarPainter* held = job->GetScalarPainters()->GetItem( "sp" );
	Check( held != nullptr, "sp resolvable before removal" );
	held->addref();
	const unsigned int before = held->refcount();
	Check( ij->RemoveScalarPainter( "sp" ), "RemoveScalarPainter succeeds while a material holds sp" );
	Check( job->GetScalarPainters()->GetItem( "sp" ) == nullptr, "sp gone from manager" );
	Check( held->refcount() + 1 == before, "removal released exactly the manager's one reference" );
	Check( held->refcount() >= 2, "material's reference and ours remain" );
	held->release();
	Check( job->GetMaterials()->GetItem( "mat" ) != nullptr, "material survives" );

	job->release();
}

int Run(int /*argc*/, char* /*argv*/[])
{
	std::cout << "=== PainterRemovalManagerSyncTest ===" << std::endl;

	TestRemoveClearsBothManagers();
	TestReAddSameNameSucceeds();
	TestStandaloneFunc2DNotClobbered();
	TestNonFunc2DPainterRemovesCleanly();
	TestRepeatedCycleStaysBalanced();
	TestUnknownAndNullName();
	TestRemoveScalarPainter();

	std::cout << std::endl
	          << passCount << " passed, " << failCount << " failed."
	          << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_PainterRemovalManagerSyncTest

// ============================================================================
//  Sub-suite: PainterVolumeAccessorTest (from PainterVolumeAccessorTest.cpp)
// ============================================================================
namespace Suite_PainterVolumeAccessorTest {
//////////////////////////////////////////////////////////////////////
//
//  PainterVolumeAccessorTest.cpp - Unit tests for VolumeAccessor_Painter
//    and the interpolating volume accessors (TRI / NNB / TriCubic)
//
//  Tests:
//    1. Uniform painter produces constant density
//    2. Spatially varying painter produces correct density gradient
//    3. Density values are clamped to [0, 1]
//    4. MajorantGrid integration (majorants >= actual density)
//    5. Color-to-scalar conversion modes
//    6. TRI reproduces exact voxel values at integer coordinates
//    7. TRI reproduces a linear ramp at signed fractional coordinates
//    8. TRI is continuous across integer-coordinate knots
//    9. TRI stays inside the convex hull of the 8 cell corners
//   10. NNB maps signed coordinates to the containing cell (floor)
//   11. TriCubic (Catmull-Rom) reproduces knots and is continuous
//       across integer coordinates at signed positions
//   12. TriCubic (UniformBSpline) reproduces a linear ramp at signed
//       coordinates (linear precision of the DVR 'b' accessor)
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 12, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;


/// Minimal test painter that returns a fixed color.
class TestUniformPainter : public virtual IPainter
{
	RISEPel m_color;

public:
	TestUniformPainter( const RISEPel& color ) : m_color( color ) {}

	RISEPel GetColor( const RayIntersectionGeometric& ) const { return m_color; }
	Scalar GetColorNM( const RayIntersectionGeometric&, const Scalar ) const { return 0; }
	SpectralPacket GetSpectrum( const RayIntersectionGeometric& ) const { return SpectralPacket(400,700,1); }
	Scalar Evaluate( const Scalar, const Scalar ) const { return 0; }
	IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
	void SetIntermediateValue( const IKeyframeParameter& ) {}
	void RegenerateData() {}

	void addref() const {}
	bool release() const { return false; }
	unsigned int refcount() const { return 1; }
};


/// Test painter that returns a gradient based on world-space X.
/// Color ramps from (0,0,0) to (1,1,1) as ptIntersection.x goes
/// from xMin to xMax.
class TestGradientPainter : public virtual IPainter
{
	Scalar m_xMin;
	Scalar m_xMax;

public:
	TestGradientPainter( Scalar xMin, Scalar xMax )
		: m_xMin( xMin ), m_xMax( xMax ) {}

	RISEPel GetColor( const RayIntersectionGeometric& ri ) const
	{
		Scalar t = (ri.ptIntersection.x - m_xMin) / (m_xMax - m_xMin);
		if( t < 0.0 ) t = 0.0;
		if( t > 1.0 ) t = 1.0;
		return RISEPel( t, t, t );
	}

	Scalar GetColorNM( const RayIntersectionGeometric& ri, const Scalar ) const
	{
		return GetColor( ri )[0];
	}

	SpectralPacket GetSpectrum( const RayIntersectionGeometric& ) const { return SpectralPacket(400,700,1); }
	Scalar Evaluate( const Scalar, const Scalar ) const { return 0; }
	IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
	void SetIntermediateValue( const IKeyframeParameter& ) {}
	void RegenerateData() {}

	void addref() const {}
	bool release() const { return false; }
	unsigned int refcount() const { return 1; }
};


/// Test painter that returns out-of-range values for clamping test.
class TestOutOfRangePainter : public virtual IPainter
{
public:
	RISEPel GetColor( const RayIntersectionGeometric& ) const
	{
		return RISEPel( -0.5, 1.5, 2.0 );
	}

	Scalar GetColorNM( const RayIntersectionGeometric&, const Scalar ) const { return 0; }
	SpectralPacket GetSpectrum( const RayIntersectionGeometric& ) const { return SpectralPacket(400,700,1); }
	Scalar Evaluate( const Scalar, const Scalar ) const { return 0; }
	IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
	void SetIntermediateValue( const IKeyframeParameter& ) {}
	void RegenerateData() {}

	void addref() const {}
	bool release() const { return false; }
	unsigned int refcount() const { return 1; }
};


static bool IsClose( double a, double b, double tol = 1e-6 )
{
	return fabs( a - b ) < tol;
}


/// Test 1: Uniform painter produces constant density at all coordinates
bool TestUniformDensity()
{
	std::cout << "  Test 1: Uniform painter density..." << std::endl;

	TestUniformPainter painter( RISEPel( 0.5, 0.5, 0.5 ) );
	const Point3 bboxMin( -10, -10, -10 );
	const Point3 bboxMax( 10, 10, 10 );
	const unsigned int res = 16;

	VolumeAccessor_Painter* accessor = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'l' );

	bool passed = true;
	const int half = (int)res / 2;

	// Sample at several centered coordinates
	for( int z = -half; z < (int)res - half; z += 4 )
	{
		for( int y = -half; y < (int)res - half; y += 4 )
		{
			for( int x = -half; x < (int)res - half; x += 4 )
			{
				const Scalar d = accessor->GetValue( x, y, z );
				if( !IsClose( d, 0.5, 1e-4 ) )
				{
					std::cout << "    FAIL: at (" << x << "," << y << "," << z
						<< ") density=" << d << " expected 0.5" << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 2: Gradient painter produces monotonically varying density
bool TestGradientDensity()
{
	std::cout << "  Test 2: Gradient painter density..." << std::endl;

	const Point3 bboxMin( 0, 0, 0 );
	const Point3 bboxMax( 100, 100, 100 );
	const unsigned int res = 32;

	TestGradientPainter painter( bboxMin.x, bboxMax.x );
	VolumeAccessor_Painter* accessor = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'l' );

	bool passed = true;

	// Sample along the X axis at y=0, z=0 (centered coords)
	Scalar prevDensity = -1.0;
	const int half = (int)res / 2;

	for( int x = -half; x < (int)res - half; x++ )
	{
		const Scalar d = accessor->GetValue( x, 0, 0 );
		if( d < prevDensity - 1e-6 )
		{
			std::cout << "    FAIL: density not monotonic at x=" << x
				<< " d=" << d << " prev=" << prevDensity << std::endl;
			passed = false;
		}
		prevDensity = d;
	}

	// Check boundary values: leftmost should be near 0, rightmost near 1
	const Scalar dLeft = accessor->GetValue( -half, 0, 0 );
	const Scalar dRight = accessor->GetValue( (int)res - half - 1, 0, 0 );

	if( dLeft > 0.1 )
	{
		std::cout << "    FAIL: left boundary density=" << dLeft << " (expected near 0)" << std::endl;
		passed = false;
	}

	if( dRight < 0.9 )
	{
		std::cout << "    FAIL: right boundary density=" << dRight << " (expected near 1)" << std::endl;
		passed = false;
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED (left=" << dLeft << " right=" << dRight << ")" << std::endl;
	return passed;
}


/// Test 3: Out-of-range values are clamped to [0, 1]
bool TestClamping()
{
	std::cout << "  Test 3: Density clamping..." << std::endl;

	TestOutOfRangePainter painter;
	const Point3 bboxMin( 0, 0, 0 );
	const Point3 bboxMax( 10, 10, 10 );
	const unsigned int res = 8;

	// Test all three modes
	VolumeAccessor_Painter* accL = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'l' );
	VolumeAccessor_Painter* accM = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'm' );
	VolumeAccessor_Painter* accR = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'r' );

	const Scalar dL = accL->GetValue( 0, 0, 0 );
	const Scalar dM = accM->GetValue( 0, 0, 0 );
	const Scalar dR = accR->GetValue( 0, 0, 0 );

	bool passed = true;

	if( dL < 0.0 || dL > 1.0 )
	{
		std::cout << "    FAIL: luminance mode density=" << dL << " not in [0,1]" << std::endl;
		passed = false;
	}

	if( dM < 0.0 || dM > 1.0 )
	{
		std::cout << "    FAIL: max mode density=" << dM << " not in [0,1]" << std::endl;
		passed = false;
	}

	if( dR < 0.0 || dR > 1.0 )
	{
		std::cout << "    FAIL: red mode density=" << dR << " not in [0,1]" << std::endl;
		passed = false;
	}

	accL->release();
	accM->release();
	accR->release();
	if( passed )
		std::cout << "    PASSED (l=" << dL << " m=" << dM << " r=" << dR << ")" << std::endl;
	return passed;
}


/// Test 4: MajorantGrid built from painter accessor has valid majorant bounds
bool TestMajorantGridIntegration()
{
	std::cout << "  Test 4: MajorantGrid integration..." << std::endl;

	const Point3 bboxMin( -50, -50, -50 );
	const Point3 bboxMax( 50, 50, 50 );
	const unsigned int res = 16;
	const Scalar sigma_t_majorant = 0.01;

	TestGradientPainter painter( bboxMin.x, bboxMax.x );
	VolumeAccessor_Painter* accessor = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'l' );

	unsigned int gridX, gridY, gridZ;
	MajorantGrid::DefaultGridResolution( res, res, res, gridX, gridY, gridZ );

	MajorantGrid grid( *accessor, res, res, res,
		bboxMin, bboxMax, sigma_t_majorant,
		gridX, gridY, gridZ );

	// Verify every voxel's sigma_t does not exceed its cell's majorant
	bool passed = true;
	const int half = (int)res / 2;

	for( int vz = -half; vz < (int)res - half; vz++ )
	{
		for( int vy = -half; vy < (int)res - half; vy++ )
		{
			for( int vx = -half; vx < (int)res - half; vx++ )
			{
				const Scalar density = accessor->GetValue( vx, vy, vz );
				const Scalar actual_sigma_t = density * sigma_t_majorant;

				const Scalar nx = (Scalar(vx) / Scalar(res)) + 0.5;
				const Scalar ny = (Scalar(vy) / Scalar(res)) + 0.5;
				const Scalar nz = (Scalar(vz) / Scalar(res)) + 0.5;

				unsigned int cx = (unsigned int)fmin( nx * Scalar(gridX), Scalar(gridX - 1) );
				unsigned int cy = (unsigned int)fmin( ny * Scalar(gridY), Scalar(gridY - 1) );
				unsigned int cz = (unsigned int)fmin( nz * Scalar(gridZ), Scalar(gridZ - 1) );

				const Scalar cellMaj = grid.GetCellMajorant( cx, cy, cz );

				if( actual_sigma_t > cellMaj + 1e-10 )
				{
					std::cout << "    FAIL: voxel (" << vx << "," << vy << "," << vz
						<< ") sigma_t=" << actual_sigma_t
						<< " > cell (" << cx << "," << cy << "," << cz
						<< ") majorant=" << cellMaj << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 5: Color-to-scalar conversion modes produce expected results
bool TestColorToScalarModes()
{
	std::cout << "  Test 5: Color-to-scalar modes..." << std::endl;

	// Color (0.2, 0.6, 0.3)
	// Luminance = 0.2126*0.2 + 0.7152*0.6 + 0.0722*0.3 = 0.04252 + 0.42912 + 0.02166 = 0.4933
	// Max = 0.6
	// Red = 0.2
	TestUniformPainter painter( RISEPel( 0.2, 0.6, 0.3 ) );
	const Point3 bboxMin( 0, 0, 0 );
	const Point3 bboxMax( 10, 10, 10 );
	const unsigned int res = 8;

	VolumeAccessor_Painter* accL = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'l' );
	VolumeAccessor_Painter* accM = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'm' );
	VolumeAccessor_Painter* accR = new VolumeAccessor_Painter( painter, res, res, res, bboxMin, bboxMax, 'r' );

	const Scalar dL = accL->GetValue( 0, 0, 0 );
	const Scalar dM = accM->GetValue( 0, 0, 0 );
	const Scalar dR = accR->GetValue( 0, 0, 0 );

	bool passed = true;

	const Scalar expectedLum = 0.2126 * 0.2 + 0.7152 * 0.6 + 0.0722 * 0.3;

	if( !IsClose( dL, expectedLum, 1e-3 ) )
	{
		std::cout << "    FAIL: luminance=" << dL << " expected " << expectedLum << std::endl;
		passed = false;
	}

	if( !IsClose( dM, 0.6, 1e-4 ) )
	{
		std::cout << "    FAIL: max=" << dM << " expected 0.6" << std::endl;
		passed = false;
	}

	if( !IsClose( dR, 0.2, 1e-4 ) )
	{
		std::cout << "    FAIL: red=" << dR << " expected 0.2" << std::endl;
		passed = false;
	}

	accL->release();
	accM->release();
	accR->release();
	if( passed )
		std::cout << "    PASSED (l=" << dL << " m=" << dM << " r=" << dR << ")" << std::endl;
	return passed;
}


//////////////////////////////////////////////////////////////////////
// Interpolating accessor tests (TRI / NNB / TriCubic)
//
// These guard against two historical defects in the accessors'
// GetValue( Scalar, Scalar, Scalar ):
//   (a) a reversed z blend in VolumeAccessor_TRI (front/back planes
//       swapped, producing knot discontinuities as z crossed integers)
//   (b) modf/int-cast fraction extraction, which yields negative
//       fractions and mis-identified cells for negative coordinates —
//       and heterogeneous volumes address with centered, SIGNED
//       coordinates.
//////////////////////////////////////////////////////////////////////

/// Synthetic volume whose voxel value is a linear ramp over the
/// signed (centered) voxel indices: f(x,y,z) = a + bx + cy + dz.
/// Defined for ALL indices so tests never touch a boundary.
class TestRampVolume : public virtual IVolume
{
	Scalar m_a, m_b, m_c, m_d;

public:
	TestRampVolume( Scalar a, Scalar b, Scalar c, Scalar d )
		: m_a( a ), m_b( b ), m_c( c ), m_d( d ) {}

	unsigned int Width( ) const { return 64; }
	unsigned int Height( ) const { return 64; }
	unsigned int Depth( ) const { return 64; }

	Scalar GetValue( const int x, const int y, const int z ) const
	{
		return m_a + m_b * Scalar(x) + m_c * Scalar(y) + m_d * Scalar(z);
	}

	Scalar Evaluate( Scalar x, Scalar y, Scalar z ) const
	{
		return m_a + m_b * x + m_c * y + m_d * z;
	}

	void addref() const {}
	bool release() const { return false; }
	unsigned int refcount() const { return 1; }
};


/// Synthetic volume with deterministic pseudo-random voxel values in
/// [0, 1], defined for all signed indices.
class TestHashVolume : public virtual IVolume
{
public:
	unsigned int Width( ) const { return 64; }
	unsigned int Height( ) const { return 64; }
	unsigned int Depth( ) const { return 64; }

	Scalar GetValue( const int x, const int y, const int z ) const
	{
		unsigned int h = (unsigned int)x * 73856093u ^
			(unsigned int)y * 19349663u ^
			(unsigned int)z * 83492791u;
		h ^= h >> 13;
		h *= 0x5bd1e995u;
		h ^= h >> 15;
		return Scalar( h & 0xffffffu ) / Scalar( 0xffffffu );
	}

	void addref() const {}
	bool release() const { return false; }
	unsigned int refcount() const { return 1; }
};


/// Test 6: TRI reproduces exact voxel values at integer coordinates.
/// Catches the reversed z blend: at a whole-number z the old code
/// returned the z+1 plane instead of the z plane.
bool TestTRIIntegerReproduction()
{
	std::cout << "  Test 6: TRI integer-coordinate voxel reproduction..." << std::endl;

	TestHashVolume vol;
	VolumeAccessor_TRI* accessor = new VolumeAccessor_TRI();
	accessor->BindVolume( &vol );

	bool passed = true;

	for( int z = -5; z <= 5; z += 2 )
	{
		for( int y = -5; y <= 5; y += 2 )
		{
			for( int x = -5; x <= 5; x += 2 )
			{
				const Scalar expected = vol.GetValue( x, y, z );
				const Scalar got = accessor->GetValue( Scalar(x), Scalar(y), Scalar(z) );
				if( !IsClose( got, expected, 1e-9 ) )
				{
					std::cout << "    FAIL: at (" << x << "," << y << "," << z
						<< ") got " << got << " expected " << expected << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 7: TRI reproduces a linear ramp exactly at signed fractional
/// coordinates.  Discriminates the z-blend reversal (the z slope
/// inverts within each cell).  NOTE: this test alone does NOT catch
/// the negative-fraction modf defect -- affine weights that sum to 1
/// reproduce a linear ramp exactly even when individual weights fall
/// outside [0,1] (verified against a z-fixed/modf-broken mutant).
/// Tests 8 and 9 are the modf-defect guards; keep them if pruning.
bool TestTRISignedRampReproduction()
{
	std::cout << "  Test 7: TRI signed-coordinate ramp reproduction..." << std::endl;

	TestRampVolume vol( 0.5, 0.25, -0.125, 0.375 );
	VolumeAccessor_TRI* accessor = new VolumeAccessor_TRI();
	accessor->BindVolume( &vol );

	bool passed = true;

	const Scalar coords[] = { -4.75, -3.5, -2.25, -1.9, -0.5, -0.1, 0.0, 0.3, 1.5, 2.6, 4.25 };
	const int n = sizeof(coords) / sizeof(coords[0]);

	for( int k = 0; k < n; k++ )
	{
		for( int j = 0; j < n; j++ )
		{
			for( int i = 0; i < n; i++ )
			{
				const Scalar x = coords[i], y = coords[j], z = coords[k];
				const Scalar expected = vol.Evaluate( x, y, z );
				const Scalar got = accessor->GetValue( x, y, z );
				if( !IsClose( got, expected, 1e-9 ) )
				{
					std::cout << "    FAIL: at (" << x << "," << y << "," << z
						<< ") got " << got << " expected " << expected << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 8: TRI is continuous across integer-coordinate knots.
/// Approaching a whole-number coordinate from below and above must
/// agree to O(epsilon).  The old z blend jumped by a full voxel
/// difference at every integer z.
bool TestTRIKnotContinuity()
{
	std::cout << "  Test 8: TRI knot continuity..." << std::endl;

	TestHashVolume vol;
	VolumeAccessor_TRI* accessor = new VolumeAccessor_TRI();
	accessor->BindVolume( &vol );

	bool passed = true;
	const Scalar eps = 1e-7;
	const Scalar tol = 1e-4;	// values are in [0,1]; gradient is O(1)

	// Walk each axis across several signed integer knots, holding the
	// other two axes at fractional positions.
	const int knots[] = { -3, -1, 0, 1, 4 };
	const int nKnots = sizeof(knots) / sizeof(knots[0]);

	for( int axis = 0; axis < 3; axis++ )
	{
		for( int k = 0; k < nKnots; k++ )
		{
			Scalar lo[3] = { 0.4, -1.7, 2.3 };
			Scalar hi[3] = { 0.4, -1.7, 2.3 };
			lo[axis] = Scalar(knots[k]) - eps;
			hi[axis] = Scalar(knots[k]) + eps;

			const Scalar below = accessor->GetValue( lo[0], lo[1], lo[2] );
			const Scalar above = accessor->GetValue( hi[0], hi[1], hi[2] );

			if( fabs( below - above ) > tol )
			{
				std::cout << "    FAIL: axis " << axis << " knot " << knots[k]
					<< " below=" << below << " above=" << above << std::endl;
				passed = false;
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 9: TRI never leaves the convex hull of the 8 surrounding
/// voxel values.  Negative modf fractions produced weights outside
/// [0,1] and thus extrapolation.
bool TestTRIConvexHull()
{
	std::cout << "  Test 9: TRI convex-hull (no extrapolation) bounds..." << std::endl;

	TestHashVolume vol;
	VolumeAccessor_TRI* accessor = new VolumeAccessor_TRI();
	accessor->BindVolume( &vol );

	bool passed = true;

	const Scalar coords[] = { -4.6, -3.25, -1.5, -0.75, -0.2, 0.35, 1.8, 3.9 };
	const int n = sizeof(coords) / sizeof(coords[0]);

	for( int k = 0; k < n; k++ )
	{
		for( int j = 0; j < n; j++ )
		{
			for( int i = 0; i < n; i++ )
			{
				const Scalar x = coords[i], y = coords[j], z = coords[k];
				const int xlo = (int)floor( x ), ylo = (int)floor( y ), zlo = (int)floor( z );

				Scalar mn = 1e30, mx = -1e30;
				for( int dz = 0; dz <= 1; dz++ )
					for( int dy = 0; dy <= 1; dy++ )
						for( int dx = 0; dx <= 1; dx++ )
						{
							const Scalar v = vol.GetValue( xlo + dx, ylo + dy, zlo + dz );
							if( v < mn ) mn = v;
							if( v > mx ) mx = v;
						}

				const Scalar got = accessor->GetValue( x, y, z );
				if( got < mn - 1e-9 || got > mx + 1e-9 )
				{
					std::cout << "    FAIL: at (" << x << "," << y << "," << z
						<< ") value " << got << " outside corner hull ["
						<< mn << ", " << mx << "]" << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 10: NNB maps signed coordinates to the containing cell.
/// int-cast truncation sent everything in (-1, 0) to voxel 0 instead
/// of voxel -1 (and likewise for every negative cell).
bool TestNNBSignedCoordinates()
{
	std::cout << "  Test 10: NNB signed-coordinate cell selection..." << std::endl;

	TestHashVolume vol;
	VolumeAccessor_NNB* accessor = new VolumeAccessor_NNB();
	accessor->BindVolume( &vol );

	bool passed = true;

	struct { Scalar in; int cell; } cases[] = {
		{ -0.5, -1 }, { -0.001, -1 }, { -1.999, -2 }, { -2.3, -3 },
		{ 0.0, 0 }, { 0.4, 0 }, { 0.999, 0 }, { 2.7, 2 }, { -4.0, -4 },
	};
	const int n = sizeof(cases) / sizeof(cases[0]);

	for( int i = 0; i < n; i++ )
	{
		const Scalar expected = vol.GetValue( cases[i].cell, cases[i].cell, cases[i].cell );
		const Scalar got = accessor->GetValue( cases[i].in, cases[i].in, cases[i].in );
		if( !IsClose( got, expected, 1e-12 ) )
		{
			std::cout << "    FAIL: coord " << cases[i].in << " expected cell "
				<< cases[i].cell << " value " << expected << " got " << got << std::endl;
			passed = false;
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 11: TriCubic (Catmull-Rom) reproduces voxel values at signed
/// integer coordinates and is continuous across integer knots at
/// signed positions.  Negative modf fractions handed the cubic a
/// parameter in (-1, 0) around a mis-based footprint.  Part (b)
/// continuity is what discriminates that historical defect; part (a)
/// knot reproduction passed even the old code (modf at exact integers
/// yields fraction -0.0 with a correct base) and is kept as a guard
/// against future footprint off-by-ones or plane swaps.
bool TestTriCubicSignedCoordinates()
{
	std::cout << "  Test 11: TriCubic signed knots and continuity..." << std::endl;

	TestHashVolume vol;
	ICubicInterpolator<Scalar>* interp = new CatmullRomCubicInterpolator<Scalar>();
	VolumeAccessor_TriCubic* accessor = new VolumeAccessor_TriCubic( *interp );
	interp->release();
	accessor->BindVolume( &vol );

	bool passed = true;

	// (a) Knot reproduction: Catmull-Rom passes through its control
	// points, so integer coordinates must return the voxel exactly.
	for( int z = -4; z <= 4; z += 2 )
	{
		for( int y = -3; y <= 3; y += 3 )
		{
			for( int x = -5; x <= 5; x += 5 )
			{
				const Scalar expected = vol.GetValue( x, y, z );
				const Scalar got = accessor->GetValue( Scalar(x), Scalar(y), Scalar(z) );
				if( !IsClose( got, expected, 1e-9 ) )
				{
					std::cout << "    FAIL: knot (" << x << "," << y << "," << z
						<< ") got " << got << " expected " << expected << std::endl;
					passed = false;
				}
			}
		}
	}

	// (b) Continuity across signed integer knots.
	const Scalar eps = 1e-7;
	const Scalar tol = 1e-4;
	const int knots[] = { -3, -1, 0, 2 };
	const int nKnots = sizeof(knots) / sizeof(knots[0]);

	for( int axis = 0; axis < 3; axis++ )
	{
		for( int k = 0; k < nKnots; k++ )
		{
			Scalar lo[3] = { -0.6, 1.3, -2.4 };
			Scalar hi[3] = { -0.6, 1.3, -2.4 };
			lo[axis] = Scalar(knots[k]) - eps;
			hi[axis] = Scalar(knots[k]) + eps;

			const Scalar below = accessor->GetValue( lo[0], lo[1], lo[2] );
			const Scalar above = accessor->GetValue( hi[0], hi[1], hi[2] );

			if( fabs( below - above ) > tol )
			{
				std::cout << "    FAIL: axis " << axis << " knot " << knots[k]
					<< " below=" << below << " above=" << above << std::endl;
				passed = false;
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


/// Test 12: TriCubic with the UniformBSpline interpolator (the DVR 'b'
/// accessor) reproduces a linear ramp at signed coordinates.  B-spline
/// does not interpolate its control points, but it has linear
/// precision, so a linear ramp is an exact expectation -- this
/// exercises the shared floor-based fraction/footprint path under the
/// second interpolator variant.
bool TestTriCubicBSplineLinearPrecision()
{
	std::cout << "  Test 12: TriCubic B-spline linear precision..." << std::endl;

	TestRampVolume vol( -0.25, 0.375, 0.0625, -0.5 );
	ICubicInterpolator<Scalar>* interp = new UniformBSplineCubicInterpolator<Scalar>();
	VolumeAccessor_TriCubic* accessor = new VolumeAccessor_TriCubic( *interp );
	interp->release();
	accessor->BindVolume( &vol );

	bool passed = true;

	const Scalar coords[] = { -4.75, -2.25, -1.9, -0.5, 0.0, 0.3, 1.5, 3.25 };
	const int n = sizeof(coords) / sizeof(coords[0]);

	for( int k = 0; k < n; k++ )
	{
		for( int j = 0; j < n; j++ )
		{
			for( int i = 0; i < n; i++ )
			{
				const Scalar x = coords[i], y = coords[j], z = coords[k];
				const Scalar expected = vol.Evaluate( x, y, z );
				const Scalar got = accessor->GetValue( x, y, z );
				if( !IsClose( got, expected, 1e-9 ) )
				{
					std::cout << "    FAIL: at (" << x << "," << y << "," << z
						<< ") got " << got << " expected " << expected << std::endl;
					passed = false;
				}
			}
		}
	}

	accessor->release();
	if( passed )
		std::cout << "    PASSED" << std::endl;
	return passed;
}


int Run()
{
	std::cout << "=== PainterVolumeAccessor Tests ===" << std::endl;
	bool allPassed = true;

	allPassed &= TestUniformDensity();
	allPassed &= TestGradientDensity();
	allPassed &= TestClamping();
	allPassed &= TestMajorantGridIntegration();
	allPassed &= TestColorToScalarModes();
	allPassed &= TestTRIIntegerReproduction();
	allPassed &= TestTRISignedRampReproduction();
	allPassed &= TestTRIKnotContinuity();
	allPassed &= TestTRIConvexHull();
	allPassed &= TestNNBSignedCoordinates();
	allPassed &= TestTriCubicSignedCoordinates();
	allPassed &= TestTriCubicBSplineLinearPrecision();

	std::cout << std::endl;
	if( allPassed )
		std::cout << "ALL TESTS PASSED" << std::endl;
	else
		std::cout << "SOME TESTS FAILED" << std::endl;

	return allPassed ? 0 : 1;
}

} // namespace Suite_PainterVolumeAccessorTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "PainterRadianceForwardingTest") == 0) {
		++ran;
		std::printf("\n--- [PainterRadianceForwardingTest] ---\n");
		const int rc = Suite_PainterRadianceForwardingTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite PainterRadianceForwardingTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "PainterRemovalManagerSyncTest") == 0) {
		++ran;
		std::printf("\n--- [PainterRemovalManagerSyncTest] ---\n");
		const int rc = Suite_PainterRemovalManagerSyncTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite PainterRemovalManagerSyncTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "PainterVolumeAccessorTest") == 0) {
		++ran;
		std::printf("\n--- [PainterVolumeAccessorTest] ---\n");
		const int rc = Suite_PainterVolumeAccessorTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite PainterVolumeAccessorTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== PainterRuntimeSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
