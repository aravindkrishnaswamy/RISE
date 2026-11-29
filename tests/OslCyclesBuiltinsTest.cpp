//////////////////////////////////////////////////////////////////////
//
//  OslCyclesBuiltinsTest.cpp
//  Consolidated OSL/Cycles strict-FP32 builtin tests (color, math, noise, vector, voronoi).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <limits>
#include <string>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/OslColor.h"
#include "../src/Library/Painters/ExpressionEval.h"
#include "../src/Library/Painters/ExpressionOslBuiltins.h"
#include <cstdint>
#include <iostream>
#include <vector>
#include "../src/Library/Utilities/OslMath.h"
#include "../src/Library/Utilities/OslNoise.h"
#include "../src/Library/Utilities/OslVector.h"
#include <cfloat>
#include "../src/Library/Utilities/OslVoronoi.h"

// ============================================================================
//  Sub-suite: OslColorTest (from OslColorTest.cpp)
// ============================================================================
namespace Suite_OslColorTest {
//////////////////////////////////////////////////////////////////////
//
//  OslColorTest.cpp - The `osl_` colour-conversion and Mix Color
//    builtins against Cycles.
//
//  1. Golden values.  tests/data/osl_color_golden.inc was dumped from
//     Cycles' own svm_node_separate_color, svm_node_combine_color and
//     svm_node_mix_color (tools/osl_golden/dump_color_golden.sh): all
//     four RGB/HSV/HSL conversions (interior, HDR/negative, ties,
//     achromatic, signed zeros, NaN, inf) and all 19 Mix Color blend
//     modes across every (clamp_factor, clamp_result) pair plus branch
//     edges, signed zeros, NaN and inf.  Each output comes from three
//     builds of Cycles' sources (SIMD and scalar as Blender builds
//     them, scalar as strict IEEE); the port is gated EXACTLY against
//     the strict build (bit for bit, sign of zero included; every
//     operation is a correctly rounded IEEE 754 operation with no libm
//     transcendentals, so the bit-exact gate holds on every platform),
//     and its distance to the other two builds is printed, split by
//     cause.
//  2. Independent closed-form checks that do not use Cycles: RGB <->
//     HSV and RGB <-> HSL round-trips and known primaries/secondaries;
//     analytic formulas for all 19 Mix modes at t = 0 and t = 1;
//     clamp_factor and clamp_result behaviour; in-place aliasing safety.
//  3. The VM.  Each builtin compiled from expression text returns the
//     kernel's output bit for bit (with non-finite channels mapped to
//     0 by the VM boundary), including pure-expression compilation
//     without context variables.
//  4. Compile-time checks: literal arguments, ranges, arity, types.
//  5. Robustness: out-of-range MixMode, NaN/inf inputs through the VM.
//  6. Memo-worthiness: the colour/Mix builtins are arithmetic-only and
//     do not trigger MemoWorthy().
//
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( const bool ok, const std::string& what )
{
	if( ok ) { ++g_pass; return; }
	++g_fail;
	std::printf( "  FAIL: %s\n", what.c_str() );
}

//////////////////////////////////////////////////////////////////////
// Golden table row types (the .inc holds only initialisers).
//////////////////////////////////////////////////////////////////////

struct OslColorConvRow
{
	int op;		// 0 rgb2hsv, 1 hsv2rgb, 2 rgb2hsl, 3 hsl2rgb
	double in[3];
	double simd[3], scalar[3], ieee[3];
};

struct OslMixColorRow
{
	int mode;
	int clampFactor;
	int clampResult;
	double t;
	double a[3], b[3];
	double simd[3], scalar[3], ieee[3];
};

#include "data/osl_color_golden.inc"

#define COUNT( a ) ( (int)( sizeof( a ) / sizeof( ( a )[0] ) ) )

static const char* const kConvName[4] = { "rgb2hsv", "hsv2rgb", "rgb2hsl", "hsl2rgb" };
static const char* const kModeName[19] = {
	"blend", "add", "mul", "sub", "screen", "div", "diff", "dark", "light",
	"overlay", "dodge", "burn", "hue", "sat", "val", "color", "soft",
	"linear", "exclusion"
};

static void RunConv( const int op, const double in[3], double out[3] )
{
	switch( op ) {
	case 0: OslColor::RgbToHsv( in, out ); break;
	case 1: OslColor::HsvToRgb( in, out ); break;
	case 2: OslColor::RgbToHsl( in, out ); break;
	default: OslColor::HslToRgb( in, out ); break;
	}
}

// Keep comparisons exact down to the sign of zero (the test build uses
// -ffast-math).
#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(precise, on, push)
#endif

//! Bit-for-bit equal, with every NaN equal to every NaN (the golden table
//! writes NaN by name, so its sign and payload are not recorded).  The
//! sign of a zero counts.
static bool Same( const double a, const double b )
{
	if( std::isnan( a ) || std::isnan( b ) ) return std::isnan( a ) && std::isnan( b );
#ifdef _MSC_VER
	if( a == 0.0 && b == 0.0 ) return true;
#endif
	return a == b && std::signbit( a ) == std::signbit( b );
}

static bool SameValIgnoreZeroSign( const double a, const double b )
{
	if( std::isnan( a ) || std::isnan( b ) ) return std::isnan( a ) && std::isnan( b );
	return a == b;
}

static double RelErr( const double a, const double b )
{
	if( std::isnan( a ) || std::isnan( b ) || std::isinf( a ) || std::isinf( b ) ) {
		return Same( a, b ) ? 0.0 : 1.0;
	}
	return std::fabs( a - b ) / std::fmax( 1.0, std::fabs( b ) );
}

static bool IsFiniteExact( const double a )
{
	return std::isfinite( a );
}

static bool IsInfExact( const double a )
{
	return std::isinf( a );
}

#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(pop)
#endif

namespace
{
	const double kBeyondRounding = 1e-5;

	struct BuildStats
	{
		int total;
		int exact;
		int signZeroOnly;
		int roundingWithin;		// finite value diff <= kBeyondRounding
		int roundingDeparts;	// finite value diff > kBeyondRounding
		int nonFiniteDiff;		// NaN/inf disagreement on an output channel
		double maxRoundingErr;
		std::string worstRounding;
		BuildStats()
			: total( 0 ), exact( 0 ), signZeroOnly( 0 ), roundingWithin( 0 ),
			  roundingDeparts( 0 ), nonFiniteDiff( 0 ), maxRoundingErr( 0.0 ) {}
	};

	void RecordVec3( const double got[3], const double built[3],
		const std::string& label, BuildStats& b )
	{
		++b.total;
		bool allSame = true;
		bool allSameIgnoreSign = true;
		bool anyNonFiniteMismatch = false;
		double rowErr = 0.0;
		for( int k = 0; k < 3; ++k ) {
			if( !Same( got[k], built[k] ) ) allSame = false;
			if( !SameValIgnoreZeroSign( got[k], built[k] ) ) allSameIgnoreSign = false;
			if( ( !IsFiniteExact( got[k] ) || !IsFiniteExact( built[k] ) ) &&
				!Same( got[k], built[k] ) ) {
				anyNonFiniteMismatch = true;
			}
			const double e = RelErr( got[k], built[k] );
			if( e > rowErr ) rowErr = e;
		}
		if( allSame ) {
			++b.exact;
			return;
		}
		if( allSameIgnoreSign ) {
			++b.signZeroOnly;
			return;
		}
		if( anyNonFiniteMismatch ) {
			++b.nonFiniteDiff;
			std::printf( "    [non-finite diff] %s: got=(%g,%g,%g) built=(%g,%g,%g)\n",
				label.c_str(), got[0], got[1], got[2], built[0], built[1], built[2] );
			return;
		}
		if( !( rowErr <= kBeyondRounding ) ) {
			++b.roundingDeparts;
			std::printf( "    [>1e-5 diff] %s: err=%.3e got=(%g,%g,%g) built=(%g,%g,%g)\n",
				label.c_str(), rowErr, got[0], got[1], got[2], built[0], built[1], built[2] );
		} else {
			++b.roundingWithin;
			if( rowErr > b.maxRoundingErr ) {
				b.maxRoundingErr = rowErr;
				b.worstRounding = label;
			}
		}
	}

	void PrintStats( const char* group, const char* buildName, const BuildStats& b )
	{
		std::printf( "  %s vs Cycles %s (%d rows): %d bit-exact, %d sign-of-zero-only, "
			"%d rounding <=1e-5 (max rel err %.3e at %s), %d >1e-5, %d non-finite diff\n",
			group, buildName, b.total, b.exact, b.signZeroOnly,
			b.roundingWithin, b.maxRoundingErr,
			b.worstRounding.empty() ? "none" : b.worstRounding.c_str(),
			b.roundingDeparts, b.nonFiniteDiff );
	}
}

//////////////////////////////////////////////////////////////////////
// 1. Golden values
//////////////////////////////////////////////////////////////////////

static void TestGoldenConversions()
{
	std::printf( "Test 1a: colour conversions match Cycles strict IEEE bit for bit\n" );
	BuildStats simdStats, scalarStats;
	int simdVsScalarDiff = 0;
	auto runTable = [&]( const OslColorConvRow* rows, const int n, const char* tag ) {
		for( int i = 0; i < n; ++i ) {
			const OslColorConvRow& r = rows[i];
			double got[3];
			RunConv( r.op, r.in, got );
			bool ok = true;
			bool ssSame = true;
			for( int k = 0; k < 3; ++k ) {
				ok = ok && Same( got[k], r.ieee[k] );
				ssSame = ssSame && Same( r.simd[k], r.scalar[k] );
			}
			if( !ssSame ) ++simdVsScalarDiff;
			const std::string lbl = std::string( tag ) + " row " + std::to_string( i ) +
				" (" + kConvName[r.op] + ")";
			if( !ok ) {
				std::printf( "    mismatch %s: got=(%a,%a,%a) ieee=(%a,%a,%a)\n",
					lbl.c_str(), got[0], got[1], got[2], r.ieee[0], r.ieee[1], r.ieee[2] );
			}
			Check( ok, lbl );
			RecordVec3( got, r.simd, lbl + " [simd]", simdStats );
			RecordVec3( got, r.scalar, lbl + " [scalar]", scalarStats );
		}
	};
	runTable( kConvRows, COUNT( kConvRows ), "conv" );
	runTable( kConvEdgeRows, COUNT( kConvEdgeRows ), "conv_edge" );
	PrintStats( "conversions", "SIMD", simdStats );
	PrintStats( "conversions", "scalar", scalarStats );
	std::printf( "  conversions SIMD vs scalar: %d differing rows\n", simdVsScalarDiff );
}

static void TestGoldenMix()
{
	std::printf( "Test 1b: Mix Color (19 modes, clamps, edges) matches Cycles strict IEEE bit for bit\n" );
	BuildStats simdStats, scalarStats;
	int simdVsScalarDiff = 0;
	auto runTable = [&]( const OslMixColorRow* rows, const int n, const char* tag ) {
		for( int i = 0; i < n; ++i ) {
			const OslMixColorRow& r = rows[i];
			double got[3];
			OslColor::MixColor( r.mode, r.t, r.a, r.b,
				r.clampFactor != 0, r.clampResult != 0, got );
			bool ok = true;
			bool ssSame = true;
			for( int k = 0; k < 3; ++k ) {
				ok = ok && Same( got[k], r.ieee[k] );
				ssSame = ssSame && Same( r.simd[k], r.scalar[k] );
			}
			if( !ssSame ) ++simdVsScalarDiff;
			const std::string lbl = std::string( tag ) + " row " + std::to_string( i ) +
				" (" + kModeName[r.mode] + " cf=" + std::to_string( r.clampFactor ) +
				" cr=" + std::to_string( r.clampResult ) + ")";
			if( !ok ) {
				std::printf( "    mismatch %s: got=(%a,%a,%a) ieee=(%a,%a,%a)\n",
					lbl.c_str(), got[0], got[1], got[2], r.ieee[0], r.ieee[1], r.ieee[2] );
			}
			Check( ok, lbl );
			RecordVec3( got, r.simd, lbl + " [simd]", simdStats );
			RecordVec3( got, r.scalar, lbl + " [scalar]", scalarStats );
		}
	};
	runTable( kMixRows, COUNT( kMixRows ), "mix" );
	runTable( kMixEdgeRows, COUNT( kMixEdgeRows ), "mix_edge" );
	PrintStats( "mix_color", "SIMD", simdStats );
	PrintStats( "mix_color", "scalar", scalarStats );
	std::printf( "  mix_color SIMD vs scalar: %d differing rows\n", simdVsScalarDiff );
}

//////////////////////////////////////////////////////////////////////
// 2. Independent closed-form checks (no Cycles)
//////////////////////////////////////////////////////////////////////

static bool Near3( const double a[3], const double b[3], const double tol )
{
	return std::fabs( a[0] - b[0] ) <= tol &&
		std::fabs( a[1] - b[1] ) <= tol &&
		std::fabs( a[2] - b[2] ) <= tol;
}

static void TestClosedForms()
{
	std::printf( "Test 2: independent closed-form colour and Mix identities\n" );

	// Known primaries, secondaries, and achromatic colours.
	struct Known { double rgb[3]; double hsv[3]; double hsl[3]; const char* name; };
	const Known kKnown[] = {
		{ { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 },       { 0.0, 0.0, 0.0 },       "black" },
		{ { 1.0, 1.0, 1.0 }, { 0.0, 0.0, 1.0 },       { 0.0, 0.0, 1.0 },       "white" },
		{ { 0.5, 0.5, 0.5 }, { 0.0, 0.0, 0.5 },       { 0.0, 0.0, 0.5 },       "gray" },
		{ { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 1.0 },       { 0.0, 1.0, 0.5 },       "red" },
		{ { 1.0, 1.0, 0.0 }, { 1.0 / 6.0, 1.0, 1.0 }, { 1.0 / 6.0, 1.0, 0.5 }, "yellow" },
		{ { 0.0, 1.0, 0.0 }, { 2.0 / 6.0, 1.0, 1.0 }, { 2.0 / 6.0, 1.0, 0.5 }, "green" },
		{ { 0.0, 1.0, 1.0 }, { 3.0 / 6.0, 1.0, 1.0 }, { 3.0 / 6.0, 1.0, 0.5 }, "cyan" },
		{ { 0.0, 0.0, 1.0 }, { 4.0 / 6.0, 1.0, 1.0 }, { 4.0 / 6.0, 1.0, 0.5 }, "blue" },
		{ { 1.0, 0.0, 1.0 }, { 5.0 / 6.0, 1.0, 1.0 }, { 5.0 / 6.0, 1.0, 0.5 }, "magenta" },
	};
	for( int i = 0; i < COUNT( kKnown ); ++i ) {
		double hsv[3], hsl[3], backHsv[3], backHsl[3];
		OslColor::RgbToHsv( kKnown[i].rgb, hsv );
		OslColor::RgbToHsl( kKnown[i].rgb, hsl );
		OslColor::HsvToRgb( hsv, backHsv );
		OslColor::HslToRgb( hsl, backHsl );
		Check( Near3( hsv, kKnown[i].hsv, 1e-6 ), std::string( "known rgb2hsv " ) + kKnown[i].name );
		Check( Near3( hsl, kKnown[i].hsl, 1e-6 ), std::string( "known rgb2hsl " ) + kKnown[i].name );
		Check( Near3( backHsv, kKnown[i].rgb, 1e-6 ), std::string( "known hsv round-trip " ) + kKnown[i].name );
		Check( Near3( backHsl, kKnown[i].rgb, 1e-6 ), std::string( "known hsl round-trip " ) + kKnown[i].name );
	}

	// Round-trip over a 5x5x5 grid in [0, 1]^3 (all 6 hue sectors, low/high L).
	bool gridHsvOk = true, gridHslOk = true;
	for( int r = 0; r <= 4; ++r ) {
		for( int g = 0; g <= 4; ++g ) {
			for( int b = 0; b <= 4; ++b ) {
				const double rgb[3] = { r * 0.25, g * 0.25, b * 0.25 };
				double tmp[3], out[3];
				OslColor::RgbToHsv( rgb, tmp );
				OslColor::HsvToRgb( tmp, out );
				if( !Near3( out, rgb, 1e-6 ) ) gridHsvOk = false;
				OslColor::RgbToHsl( rgb, tmp );
				OslColor::HslToRgb( tmp, out );
				if( !Near3( out, rgb, 1e-6 ) ) gridHslOk = false;
			}
		}
	}
	Check( gridHsvOk, "5x5x5 grid RGB->HSV->RGB round-trip within 1e-6" );
	Check( gridHslOk, "5x5x5 grid RGB->HSL->RGB round-trip within 1e-6" );

	// Hue wrap: hsv2rgb(1, s, v) == hsv2rgb(0, s, v) bit for bit.
	{
		const double h0[3] = { 0.0, 0.7, 0.8 };
		const double h1[3] = { 1.0, 0.7, 0.8 };
		double r0[3], r1[3];
		OslColor::HsvToRgb( h0, r0 );
		OslColor::HsvToRgb( h1, r1 );
		Check( Same( r0[0], r1[0] ) && Same( r0[1], r1[1] ) && Same( r0[2], r1[2] ),
			"hsv2rgb wraps h == 1 to h == 0 exactly" );
	}

	// Closed forms for all 19 Mix modes at t = 0 and t = 1 on in-gamut colours.
	const double ca[3] = { 0.25, 0.75, 0.50 };
	const double cb[3] = { 0.80, 0.40, 0.20 };
	for( int mode = 0; mode < OslColor::kMixModeCount; ++mode ) {
		double r0[3];
		OslColor::MixColor( mode, 0.0, ca, cb, false, false, r0 );
		Check( Near3( r0, ca, 1e-6 ), std::string( "t=0 returns a for " ) + kModeName[mode] );
	}

	auto expectT1 = [&]( const int mode, const double e0, const double e1, const double e2 ) {
		double r[3];
		const double e[3] = { e0, e1, e2 };
		OslColor::MixColor( mode, 1.0, ca, cb, false, false, r );
		Check( Near3( r, e, 1e-6 ), std::string( "t=1 closed form for " ) + kModeName[mode] );
	};
	expectT1( OslColor::eBlend,     cb[0], cb[1], cb[2] );
	expectT1( OslColor::eAdd,       ca[0] + cb[0], ca[1] + cb[1], ca[2] + cb[2] );
	expectT1( OslColor::eMul,       ca[0] * cb[0], ca[1] * cb[1], ca[2] * cb[2] );
	expectT1( OslColor::eSub,       ca[0] - cb[0], ca[1] - cb[1], ca[2] - cb[2] );
	expectT1( OslColor::eScreen,
		1.0 - ( 1.0 - ca[0] ) * ( 1.0 - cb[0] ),
		1.0 - ( 1.0 - ca[1] ) * ( 1.0 - cb[1] ),
		1.0 - ( 1.0 - ca[2] ) * ( 1.0 - cb[2] ) );
	expectT1( OslColor::eDiv,       ca[0] / cb[0], ca[1] / cb[1], ca[2] / cb[2] );
	expectT1( OslColor::eDiff,      std::fabs( ca[0] - cb[0] ), std::fabs( ca[1] - cb[1] ), std::fabs( ca[2] - cb[2] ) );
	expectT1( OslColor::eDark,      std::fmin( ca[0], cb[0] ), std::fmin( ca[1], cb[1] ), std::fmin( ca[2], cb[2] ) );
	expectT1( OslColor::eLight,     std::fmax( ca[0], cb[0] ), std::fmax( ca[1], cb[1] ), std::fmax( ca[2], cb[2] ) );
	expectT1( OslColor::eOverlay,
		2.0 * ca[0] * cb[0],
		1.0 - 2.0 * ( 1.0 - ca[1] ) * ( 1.0 - cb[1] ),
		1.0 - 2.0 * ( 1.0 - ca[2] ) * ( 1.0 - cb[2] ) );	// ca[2] == 0.5 takes the >= 0.5 branch
	expectT1( OslColor::eDodge,
		std::fmin( 1.0, ca[0] / ( 1.0 - cb[0] ) ),
		std::fmin( 1.0, ca[1] / ( 1.0 - cb[1] ) ),
		std::fmin( 1.0, ca[2] / ( 1.0 - cb[2] ) ) );
	expectT1( OslColor::eBurn,
		std::fmax( 0.0, 1.0 - ( 1.0 - ca[0] ) / cb[0] ),
		std::fmax( 0.0, 1.0 - ( 1.0 - ca[1] ) / cb[1] ),
		std::fmax( 0.0, 1.0 - ( 1.0 - ca[2] ) / cb[2] ) );
	// Pegtop Soft Light: (1 - 2b)*a^2 + 2ab
	expectT1( OslColor::eSoft,
		( 1.0 - 2.0 * cb[0] ) * ca[0] * ca[0] + 2.0 * ca[0] * cb[0],
		( 1.0 - 2.0 * cb[1] ) * ca[1] * ca[1] + 2.0 * ca[1] * cb[1],
		( 1.0 - 2.0 * cb[2] ) * ca[2] * ca[2] + 2.0 * ca[2] * cb[2] );
	expectT1( OslColor::eLinear,
		ca[0] + 2.0 * cb[0] - 1.0,
		ca[1] + 2.0 * cb[1] - 1.0,
		ca[2] + 2.0 * cb[2] - 1.0 );
	expectT1( OslColor::eExclusion,
		std::fmax( 0.0, ca[0] + cb[0] - 2.0 * ca[0] * cb[0] ),
		std::fmax( 0.0, ca[1] + cb[1] - 2.0 * ca[1] * cb[1] ),
		std::fmax( 0.0, ca[2] + cb[2] - 2.0 * ca[2] * cb[2] ) );

	// HSV blend modes at t = 1: verify exact HSV channel substitution.
	{
		double ha[3], hb[3], out[3], ho[3];
		OslColor::RgbToHsv( ca, ha );
		OslColor::RgbToHsv( cb, hb );

		OslColor::MixColor( OslColor::eHue, 1.0, ca, cb, false, false, out );
		OslColor::RgbToHsv( out, ho );
		const double expHue[3] = { hb[0], ha[1], ha[2] };
		Check( Near3( ho, expHue, 1e-5 ), "t=1 Hue takes H from b and S,V from a" );

		OslColor::MixColor( OslColor::eSat, 1.0, ca, cb, false, false, out );
		OslColor::RgbToHsv( out, ho );
		const double expSat[3] = { ha[0], hb[1], ha[2] };
		Check( Near3( ho, expSat, 1e-5 ), "t=1 Sat takes S from b and H,V from a" );

		OslColor::MixColor( OslColor::eVal, 1.0, ca, cb, false, false, out );
		OslColor::RgbToHsv( out, ho );
		const double expVal[3] = { ha[0], ha[1], hb[2] };
		Check( Near3( ho, expVal, 1e-5 ), "t=1 Val takes V from b and H,S from a" );

		OslColor::MixColor( OslColor::eCol, 1.0, ca, cb, false, false, out );
		OslColor::RgbToHsv( out, ho );
		const double expCol[3] = { hb[0], hb[1], ha[2] };
		Check( Near3( ho, expCol, 1e-5 ), "t=1 Color takes H,S from b and V from a" );
	}

	// Clamp options: clamp_factor and clamp_result.
	{
		double rUnclamped[3], rClampF[3], rClampR[3];
		OslColor::MixColor( OslColor::eBlend, 2.0, ca, cb, false, false, rUnclamped );
		const double expExt[3] = {
			ca[0] + 2.0 * ( cb[0] - ca[0] ),
			ca[1] + 2.0 * ( cb[1] - ca[1] ),
			ca[2] + 2.0 * ( cb[2] - ca[2] )
		};
		Check( Near3( rUnclamped, expExt, 1e-6 ), "clampFactor=false extrapolates at t=2" );

		OslColor::MixColor( OslColor::eBlend, 2.0, ca, cb, true, false, rClampF );
		Check( Near3( rClampF, cb, 1e-6 ), "clampFactor=true clamps t=2 to t=1" );

		OslColor::MixColor( OslColor::eBlend, 2.0, ca, cb, false, true, rClampR );
		const double expClamped[3] = { 1.0, 0.05, 0.0 };
		Check( Near3( rClampR, expClamped, 1e-6 ), "clampResult=true clamps channels to [0, 1]" );
	}

	// Out-of-[0, 1] a at t = 0 with clampResult = false: Burn clamps to [0, 1],
	// Dodge clamps above 1 (keeping < 0 negative), Exclusion clamps below 0.
	{
		const double outA[3] = { -0.5, 0.5, 1.5 };
		double r[3];
		OslColor::MixColor( OslColor::eBurn, 0.0, outA, cb, false, false, r );
		const double expBurn0[3] = { 0.0, 0.5, 1.0 };
		Check( Near3( r, expBurn0, 1e-6 ), "t=0 Burn clamps out-of-range a to [0, 1]" );

		OslColor::MixColor( OslColor::eDodge, 0.0, outA, cb, false, false, r );
		const double expDodge0[3] = { -0.5, 0.5, 1.0 };
		Check( Near3( r, expDodge0, 1e-6 ), "t=0 Dodge clamps a>1 to 1 and keeps a<0" );

		OslColor::MixColor( OslColor::eExclusion, 0.0, outA, cb, false, false, r );
		const double expExcl0[3] = { 0.0, 0.5, 1.5 };
		Check( Near3( r, expExcl0, 1e-6 ), "t=0 Exclusion clamps a<0 to 0 and keeps a>1" );
	}

	// Mode-specific edge branches (independent of Cycles):
	{
		double r[3];
		// Dodge: c1 == 0 stays 0 even when 1 - t*c2 <= 0; c1 != 0 with 1 - t*c2 <= 0 -> 1.
		const double dA[3] = { 0.0, 0.25, 0.8 };
		const double dB[3] = { 1.0, 1.0, 0.5 };
		OslColor::MixColor( OslColor::eDodge, 1.0, dA, dB, false, false, r );
		const double expDodge[3] = { 0.0, 1.0, 1.0 };
		Check( Near3( r, expDodge, 1e-6 ), "Dodge c1==0->0 and 1-t*c2<=0 / overflow->1" );

		// Burn: tm + t*c2 <= 0 -> 0; tmp > 1 (c1 > 1) -> 1; tmp < 0 -> 0.
		const double bA[3] = { 0.8, 1.5, 0.1 };
		const double bB[3] = { 0.0, 0.5, 0.5 };
		OslColor::MixColor( OslColor::eBurn, 1.0, bA, bB, false, false, r );
		const double expBurn[3] = { 0.0, 1.0, 0.0 };
		Check( Near3( r, expBurn, 1e-6 ), "Burn zero-denom->0, tmp>1->1, tmp<0->0" );

		// Div: c2 == 0 preserves c1.
		const double divB[3] = { 0.0, 0.5, 0.0 };
		OslColor::MixColor( OslColor::eDiv, 1.0, ca, divB, false, false, r );
		const double expDiv[3] = { ca[0], ca[1] / 0.5, ca[2] };
		Check( Near3( r, expDiv, 1e-6 ), "Div preserves c1 where c2 == 0" );

		// Exclusion: negative target clamps to 0.
		const double exA[3] = { 2.0, 0.5, 0.25 };
		const double exB[3] = { 2.0, 0.5, 0.25 };
		OslColor::MixColor( OslColor::eExclusion, 1.0, exA, exB, false, false, r );
		const double expExcl[3] = { 0.0, 0.5, 0.375 };
		Check( Near3( r, expExcl, 1e-6 ), "Exclusion clamps negative result to 0" );

		// Hue/Color: achromatic col2 (hsv2.y == 0) leaves col1 unchanged;
		// Sat: achromatic col1 (hsv.y == 0) leaves col1 unchanged.
		const double gray[3] = { 0.4, 0.4, 0.4 };
		OslColor::MixColor( OslColor::eHue, 1.0, ca, gray, false, false, r );
		Check( Near3( r, ca, 1e-6 ), "Hue with achromatic b returns a unchanged" );
		OslColor::MixColor( OslColor::eCol, 1.0, ca, gray, false, false, r );
		Check( Near3( r, ca, 1e-6 ), "Color with achromatic b returns a unchanged" );
		OslColor::MixColor( OslColor::eSat, 1.0, gray, cb, false, false, r );
		Check( Near3( r, gray, 1e-6 ), "Sat with achromatic a returns a unchanged" );
	}

	// Aliasing safety: in-place output matches out-of-place bit for bit.
	{
		double ref[3], aliased[3];
		for( int op = 0; op < 4; ++op ) {
			RunConv( op, ca, ref );
			aliased[0] = ca[0]; aliased[1] = ca[1]; aliased[2] = ca[2];
			RunConv( op, aliased, aliased );
			Check( Same( ref[0], aliased[0] ) && Same( ref[1], aliased[1] ) && Same( ref[2], aliased[2] ),
				std::string( "aliasing safety for " ) + kConvName[op] );
		}
		OslColor::MixColor( OslColor::eSoft, 0.6, ca, cb, true, false, ref );
		aliased[0] = ca[0]; aliased[1] = ca[1]; aliased[2] = ca[2];
		OslColor::MixColor( OslColor::eSoft, 0.6, aliased, cb, true, false, aliased );
		Check( Same( ref[0], aliased[0] ) && Same( ref[1], aliased[1] ) && Same( ref[2], aliased[2] ),
			"aliasing safety for MixColor (out aliases a)" );
		aliased[0] = cb[0]; aliased[1] = cb[1]; aliased[2] = cb[2];
		OslColor::MixColor( OslColor::eSoft, 0.6, ca, aliased, true, false, aliased );
		Check( Same( ref[0], aliased[0] ) && Same( ref[1], aliased[1] ) && Same( ref[2], aliased[2] ),
			"aliasing safety for MixColor (out aliases b)" );
	}
}

//////////////////////////////////////////////////////////////////////
// 3. The VM: compiled expression text equals the kernel bit for bit
//////////////////////////////////////////////////////////////////////

struct Prog
{
	ExpressionProgram prog;
	ExpressionProgram::Builder builder;
	bool ok;
	explicit Prog( const std::string& expr, const bool allowContextVars = true )
		: prog( ExpressionProgram::Invalid() )
	{
		builder.EnableContextVars( allowContextVars );
		ok = builder.Finalize( expr, prog );
	}
};

static bool EvalExprVec3( const std::string& expr, Vector3& out,
	const bool allowContextVars = true )
{
	Prog pr( expr, allowContextVars );
	if( !pr.ok ) {
		std::printf( "    compile failed (%s): %s\n", expr.c_str(), pr.builder.Error().c_str() );
		return false;
	}
	ExprEvalContext ctx;
	ctx.u = 0.25; ctx.v = 0.75;
	ctx.P = Vector3( 0.2, 0.5, 0.8 );
	ctx.Po = Vector3( 0.9, 0.3, 0.1 );
	ctx.N = Vector3( 0.0, 1.0, 0.0 );
	out = pr.prog.EvalVec3( ctx );
	return true;
}

static void TestVM()
{
	std::printf( "Test 3: VM execution equals OslColor kernel bit for bit\n" );

	const double p[3] = { 0.2, 0.5, 0.8 };
	const double po[3] = { 0.9, 0.3, 0.1 };
	const char* const kBuiltinConv[4] = { "osl_rgb2hsv", "osl_hsv2rgb", "osl_rgb2hsl", "osl_hsl2rgb" };
	for( int op = 0; op < 4; ++op ) {
		Vector3 vm;
		const bool okCompile = EvalExprVec3( std::string( kBuiltinConv[op] ) + "(P)", vm );
		double ref[3];
		RunConv( op, p, ref );
		Check( okCompile && Same( vm.x, ref[0] ) && Same( vm.y, ref[1] ) && Same( vm.z, ref[2] ),
			std::string( "VM " ) + kBuiltinConv[op] + "(P)" );
	}

	// All 19 Mix modes x all 4 clamp pairs through the VM.
	for( int mode = 0; mode < OslColor::kMixModeCount; ++mode ) {
		for( int cf = 0; cf <= 1; ++cf ) {
			for( int cr = 0; cr <= 1; ++cr ) {
				const std::string expr = "osl_mix_color(" + std::to_string( mode ) +
					", 1.25, P, Po, " + std::to_string( cf ) + ", " + std::to_string( cr ) + ")";
				Vector3 vm;
				const bool okCompile = EvalExprVec3( expr, vm );
				double ref[3];
				OslColor::MixColor( mode, 1.25, p, po, cf != 0, cr != 0, ref );
				Check( okCompile && Same( vm.x, ref[0] ) && Same( vm.y, ref[1] ) && Same( vm.z, ref[2] ),
					std::string( "VM osl_mix_color " ) + kModeName[mode] +
					" cf=" + std::to_string( cf ) + " cr=" + std::to_string( cr ) );
			}
		}
	}

	// Sign of zero survives the VM (e.g. MixColor Dodge preserves -0 in a).
	{
		Prog pr( "osl_mix_color(10, 0.5, vec3(-0.0, 0.5, 0.0), vec3(0.2, 0.3, 0.4), 0, 0)" );
		ExprEvalContext ctx;
		const Vector3 v = pr.ok ? pr.prog.EvalVec3( ctx ) : Vector3( 1, 1, 1 );
		Check( pr.ok && Same( v.x, -0.0 ) && Same( v.z, 0.0 ),
			"osl_mix_color Dodge preserves -0 through the VM" );
	}

	// Pure expression (allowContextVars = false) compiles and runs.
	{
		Vector3 vm;
		const bool okCompile = EvalExprVec3(
			"osl_mix_color(9, 0.5, osl_rgb2hsv(vec3(0.2,0.6,0.4)), osl_hsl2rgb(vec3(0.3,0.8,0.5)), 1, 1)",
			vm, false );
		double a[3], b[3], ref[3];
		const double c1[3] = { 0.2, 0.6, 0.4 };
		const double c2[3] = { 0.3, 0.8, 0.5 };
		OslColor::RgbToHsv( c1, a );
		OslColor::HslToRgb( c2, b );
		OslColor::MixColor( 9, 0.5, a, b, true, true, ref );
		Check( okCompile && Same( vm.x, ref[0] ) && Same( vm.y, ref[1] ) && Same( vm.z, ref[2] ),
			"pure-expression nested osl_ colour/mix call (allowContextVars=false)" );
	}

	// Composition with def and .x/.y/.z swizzles.
	{
		ExprEvalContext ctx;
		ctx.P = Vector3( 0.2, 0.5, 0.8 );
		ExpressionProgram prog = ExpressionProgram::Invalid();
		ExpressionProgram::Builder b;
		b.EnableContextVars( true );
		Check( b.AddDef( "hsv", "osl_rgb2hsv(P)" ), "def with osl_rgb2hsv" );
		Check( b.Finalize( "hsv.x + osl_hsv2rgb(hsv).z", prog ), "final expression over hsv def: " + b.Error() );
		double hsv[3], back[3];
		OslColor::RgbToHsv( p, hsv );
		OslColor::HsvToRgb( hsv, back );
		Check( Same( prog.Eval( ctx ), hsv[0] + back[2] ), "composed def + swizzle matches kernel" );
	}
}

//////////////////////////////////////////////////////////////////////
// 4. Compile-time checks: literals, ranges, arity, types
//////////////////////////////////////////////////////////////////////

static void ExpectError( const std::string& expr, const std::string& fragment )
{
	Prog pr( expr );
	const std::string err = pr.builder.Error();
	Check( !pr.ok && err.find( fragment ) != std::string::npos,
		"`" + expr + "` refused with \"" + fragment + "\" (got: " + ( pr.ok ? std::string( "compiled" ) : err ) + ")" );
}

static void TestCompileChecks()
{
	std::printf( "Test 4: compile-time argument, literal, range and type checks\n" );

	// Valid extremes.
	Check( Prog( "osl_rgb2hsv(P)" ).ok, "valid osl_rgb2hsv" );
	Check( Prog( "osl_hsv2rgb(P)" ).ok, "valid osl_hsv2rgb" );
	Check( Prog( "osl_rgb2hsl(P)" ).ok, "valid osl_rgb2hsl" );
	Check( Prog( "osl_hsl2rgb(P)" ).ok, "valid osl_hsl2rgb" );
	Check( Prog( "osl_mix_color(0, u, P, Po, 0, 0)" ).ok, "valid osl_mix_color min literals" );
	Check( Prog( "osl_mix_color(18, u, P, Po, 1, 1)" ).ok, "valid osl_mix_color max literals" );
	Check( Prog( "osl_rgb2hsv(P)" ).prog.ResultType() == ExpressionProgram::kVec3, "osl_rgb2hsv returns vec3" );
	Check( Prog( "osl_mix_color(0, u, P, Po, 0, 0)" ).prog.ResultType() == ExpressionProgram::kVec3, "osl_mix_color returns vec3" );
	Check( Prog( "osl_rgb2hsv(P).x" ).prog.ResultType() == ExpressionProgram::kScalar, "vec3 return allows .x swizzle" );

	// Arity errors.
	ExpectError( "osl_rgb2hsv()", "expects 1 argument(s)" );
	ExpectError( "osl_rgb2hsv(P, P)", "expects 1 argument(s)" );
	ExpectError( "osl_hsv2rgb()", "expects 1 argument(s)" );
	ExpectError( "osl_rgb2hsl(P, 1)", "expects 1 argument(s)" );
	ExpectError( "osl_hsl2rgb(P, 1)", "expects 1 argument(s)" );
	ExpectError( "osl_mix_color(0, u, P, Po, 1)", "expects 6 argument(s)" );
	ExpectError( "osl_mix_color(0, u, P, Po, 1, 0, 0)", "expects 6 argument(s)" );

	// Type errors.
	ExpectError( "osl_rgb2hsv(u)", "argument 1 must be vec3" );
	ExpectError( "osl_hsv2rgb(0.5)", "argument 1 must be vec3" );
	ExpectError( "osl_rgb2hsl(u)", "argument 1 must be vec3" );
	ExpectError( "osl_hsl2rgb(u)", "argument 1 must be vec3" );
	ExpectError( "osl_mix_color(0, P, P, Po, 1, 0)", "argument 2 must be scalar" );
	ExpectError( "osl_mix_color(0, u, u, Po, 1, 0)", "argument 3 must be vec3" );
	ExpectError( "osl_mix_color(0, u, P, u, 1, 0)", "argument 4 must be vec3" );

	// Non-literal or out-of-range integer-literal slots.
	ExpectError( "osl_mix_color(u, u, P, Po, 1, 0)", "argument 1 must be an integer literal from 0 to 18" );
	ExpectError( "osl_mix_color(1 + 1, u, P, Po, 1, 0)", "argument 1 must be an integer literal from 0 to 18" );
	ExpectError( "osl_mix_color(-1, u, P, Po, 1, 0)", "argument 1 must be an integer literal from 0 to 18" );
	ExpectError( "osl_mix_color(19, u, P, Po, 1, 0)", "argument 1 must be an integer literal from 0 to 18" );
	ExpectError( "osl_mix_color(1.5, u, P, Po, 1, 0)", "argument 1 must be an integer literal from 0 to 18" );
	ExpectError( "osl_mix_color(0, u, P, Po, u, 0)", "argument 5 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, -1, 0)", "argument 5 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, 2, 0)", "argument 5 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, 0.5, 0)", "argument 5 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, 1, u)", "argument 6 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, 1, -1)", "argument 6 must be an integer literal from 0 to 1" );
	ExpectError( "osl_mix_color(0, u, P, Po, 1, 2)", "argument 6 must be an integer literal from 0 to 1" );

	// A param is refused in an integer-literal slot.
	{
		ExpressionProgram prog = ExpressionProgram::Invalid();
		ExpressionProgram::Builder b;
		b.EnableContextVars( true );
		b.AddParam( "m", 0.0 );
		const bool ok = b.Finalize( "osl_mix_color(m, u, P, Po, 1, 0)", prog );
		Check( !ok && b.Error().find( "argument 1 must be an integer literal from 0 to 18" ) != std::string::npos,
			"param refused in mode literal slot" );
	}
}

//////////////////////////////////////////////////////////////////////
// 5. Robustness: out-of-range MixMode, VM Finite() guard on NaN/inf
//////////////////////////////////////////////////////////////////////

static void TestRobustness()
{
	std::printf( "Test 5: robustness (out-of-range MixMode and VM Finite() boundary)\n" );

	const double ca[3] = { 0.3, 0.6, 0.9 };
	const double cb[3] = { 0.1, 0.4, 0.7 };
	for( const int bad : { -1, 19, 100 } ) {
		double out[3] = { 9.0, 9.0, 9.0 };
		OslColor::MixColor( bad, 0.5, ca, cb, true, true, out );
		Check( out[0] == 0.0 && out[1] == 0.0 && out[2] == 0.0,
			"MixColor out-of-range mode " + std::to_string( bad ) + " writes (0,0,0)" );
	}

	// Non-finite kernel outputs become 0 at the VM boundary (Finite()),
	// while finite sibling channels are preserved.
	{
		// rgb2hsl(0.5, 0, -0.5) has cmax + cmin == 0 with cmax != cmin, so
		// s = +inf in the kernel while h and l are finite.
		const double edge[3] = { 0.5, 0.0, -0.5 };
		double kOut[3];
		OslColor::RgbToHsl( edge, kOut );
		Check( IsInfExact( kOut[1] ) && IsFiniteExact( kOut[0] ) && IsFiniteExact( kOut[2] ),
			"kernel rgb2hsl(0.5,0,-0.5) produces +inf s as Cycles does" );

		Vector3 vm;
		const bool okCompile = EvalExprVec3( "osl_rgb2hsl(vec3(0.5, 0.0, -0.5))", vm );
		Check( okCompile && Same( vm.x, kOut[0] ) && vm.y == 0.0 && Same( vm.z, kOut[2] ),
			"VM osl_rgb2hsl maps +inf s to 0 and preserves finite h, l" );
	}

	// NaN and inf fed via ExprEvalContext into all 5 VM builtins never
	// leak a non-finite output.
	{
		const double kNan = std::numeric_limits<double>::quiet_NaN();
		const double kInf = std::numeric_limits<double>::infinity();
		const char* const kExprs[] = {
			"osl_rgb2hsv(P)",
			"osl_hsv2rgb(P)",
			"osl_rgb2hsl(P)",
			"osl_hsl2rgb(P)",
			"osl_mix_color(5, u, P, Po, 0, 0)",
			"osl_mix_color(12, u, P, Po, 0, 0)",
			"osl_mix_color(10, u, P, Po, 0, 0)",
			"osl_mix_color(11, u, P, Po, 0, 0)",
		};
		for( int i = 0; i < COUNT( kExprs ); ++i ) {
			Prog pr( kExprs[i] );
			ExprEvalContext ctx;
			ctx.u = kNan;
			ctx.P = Vector3( kNan, kInf, -kInf );
			ctx.Po = Vector3( kInf, kNan, 0.0 );
			const Vector3 v = pr.ok ? pr.prog.EvalVec3( ctx ) : Vector3( kNan, kNan, kNan );
			Check( pr.ok && IsFiniteExact( v.x ) && IsFiniteExact( v.y ) && IsFiniteExact( v.z ),
				std::string( "VM finite output on NaN/inf inputs for " ) + kExprs[i] );
		}
	}

	// Signature table sanity: Find, FindById, ScalarArity.
	{
		const OslBuiltins::Sig* s = OslBuiltins::Find( "osl_mix_color" );
		Check( s != 0 && OslBuiltins::FindById( s->id ) == s && OslBuiltins::ScalarArity( *s ) == 10,
			"OslBuiltins::Find/FindById/ScalarArity for osl_mix_color" );
		const OslBuiltins::Sig* c = OslBuiltins::Find( "osl_rgb2hsv" );
		Check( c != 0 && OslBuiltins::FindById( c->id ) == c && OslBuiltins::ScalarArity( *c ) == 3,
			"OslBuiltins::Find/FindById/ScalarArity for osl_rgb2hsv" );
	}
}

//////////////////////////////////////////////////////////////////////
// 6. Memo-worthiness
//////////////////////////////////////////////////////////////////////

static void TestMemoWorthiness()
{
	std::printf( "Test 6: colour and Mix builtins are not marked memo-worthy\n" );
	const char* const kCheap[] = {
		"osl_rgb2hsv(P)",
		"osl_hsv2rgb(P)",
		"osl_rgb2hsl(P)",
		"osl_hsl2rgb(P)",
		"osl_mix_color(12, u, P, Po, 1, 0)",
	};
	for( int i = 0; i < COUNT( kCheap ); ++i ) {
		Prog pr( kCheap[i] );
		Check( pr.ok && !pr.prog.MemoWorthy(), std::string( "not memo-worthy: " ) + kCheap[i] );
	}
	{
		Prog pr( "osl_mix_color(0, osl_snoise(P, 0, 3), P, Po, 1, 0)" );
		Check( pr.ok && pr.prog.MemoWorthy(), "osl_mix_color wrapping osl_snoise is memo-worthy" );
	}
}

int Run()
{
	TestGoldenConversions();
	TestGoldenMix();
	TestClosedForms();
	TestVM();
	TestCompileChecks();
	TestRobustness();
	TestMemoWorthiness();

	std::printf( "\nOslColorTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

#undef COUNT
} // namespace Suite_OslColorTest

// ============================================================================
//  Sub-suite: OslMathTest (from OslMathTest.cpp)
// ============================================================================
namespace Suite_OslMathTest {
//////////////////////////////////////////////////////////////////////
//
//  OslMathTest.cpp - Golden-value, closed-form, VM, compile-time,
//    robustness and memo-worthiness tests for OslMath.{h,cpp} and its
//    `osl_` expression VM builtins.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::OslMath;
using namespace RISE::Implementation;

namespace
{
	int g_pass = 0;
	int g_fail = 0;

	void Check( const bool cond, const std::string& msg )
	{
		if( cond ) {
			++g_pass;
		} else {
			++g_fail;
			std::cerr << "FAIL: " << msg << "\n";
		}
	}

	uint32_t FloatBits( const float f )
	{
		uint32_t u = 0;
		std::memcpy( &u, &f, sizeof( u ) );
		return u;
	}

	// IEEE-754 bit classifiers (sound even when the test TU is compiled with -ffast-math).
	bool IsNaNF( const float f )
	{
		const uint32_t u = FloatBits( f );
		return ( ( u & 0x7f800000u ) == 0x7f800000u ) && ( ( u & 0x007fffffu ) != 0u );
	}

	bool IsInfF( const float f )
	{
		const uint32_t u = FloatBits( f );
		return ( u & 0x7fffffffu ) == 0x7f800000u;
	}

	// Sign-of-zero aware bit equality; NaN equals NaN.
	bool Same( const double actual, const float expected )
	{
		const float af = static_cast<float>( actual );
		if( IsNaNF( af ) && IsNaNF( expected ) ) return true;
#ifdef _MSC_VER
		if( af == 0.0f && expected == 0.0f ) return true;
#endif
		return FloatBits( af ) == FloatBits( expected );
	}

	bool CloseOrSame( const double actual, const float expected, const double relTol )
	{
		if( Same( actual, expected ) ) return true;
		const float af = static_cast<float>( actual );
		if( IsNaNF( af ) || IsNaNF( expected ) ) return false;
		if( IsInfF( af ) && IsInfF( expected ) ) return ( ( FloatBits( af ) >> 31 ) == ( FloatBits( expected ) >> 31 ) );
		if( IsInfF( af ) || IsInfF( expected ) ) return false;
		const double scale = std::fmax( 1.0, std::fabs( static_cast<double>( expected ) ) );
		return std::fabs( static_cast<double>( af ) - static_cast<double>( expected ) ) <= relTol * scale;
	}

#if defined(__APPLE__) && ( defined(__aarch64__) || defined(__arm64__) )
	static const bool kLibmIsGoldenPlatform = true;
#else
	static const bool kLibmIsGoldenPlatform = false;
#endif

	bool MathOpUsesLibm( const int op )
	{
		switch( op ) {
		case eMathSine: case eMathCosine: case eMathTangent:
		case eMathArcsine: case eMathArccosine: case eMathArctangent:
		case eMathArctan2: case eMathPower: case eMathLogarithm:
		case eMathExponent: case eMathSinh: case eMathCosh: case eMathTanh:
			return true;
		default:
			return false;
		}
	}

	bool VecOpUsesLibm( const int op )
	{
		return op == eVecSine || op == eVecCosine || op == eVecTangent || op == eVecPower;
	}

	struct OslMathRow
	{
		int op;
		float a, b, c;
		float simd, scalar, ieee;
	};

	struct OslVecMathRow
	{
		int op;
		float a[3], b[3], c[3];
		float scale;
		float valSimd, valScalar, valIeee;
		float vecSimd[3], vecScalar[3], vecIeee[3];
	};

	struct OslClampRow
	{
		int type;
		float v, mn, mx;
		float simd, scalar, ieee;
	};

	struct OslMapRangeRow
	{
		int type, clamp;
		float v, fmin, fmax, tmin, tmax, steps;
		float simd, scalar, ieee;
	};

	struct OslVecMapRangeRow
	{
		int type, clamp;
		float v[3], fmin[3], fmax[3], tmin[3], tmax[3], steps[3];
		float simd[3], scalar[3], ieee[3];
	};

#include "data/osl_math_golden.inc"

	struct DistanceStats
	{
		int exact = 0;
		int signZeroOnly = 0;
		int rounding = 0;
		int nonFiniteDiff = 0;
		double maxRel = 0.0;
	};

	void ClassifyScalar( const float actual, const float ref, DistanceStats& st )
	{
		if( Same( actual, ref ) ) {
			++st.exact;
			return;
		}
		if( IsNaNF( actual ) != IsNaNF( ref ) || IsInfF( actual ) != IsInfF( ref ) ) {
			++st.nonFiniteDiff;
			return;
		}
		if( actual == 0.0f && ref == 0.0f ) {
			++st.signZeroOnly;
			return;
		}
		++st.rounding;
		const double scale = std::fmax( 1.0, std::fabs( static_cast<double>( ref ) ) );
		const double rel = std::fabs( static_cast<double>( actual ) - static_cast<double>( ref ) ) / scale;
		if( rel > st.maxRel ) st.maxRel = rel;
	}

	void ClassifyVec3( const float actual[3], const float ref[3], DistanceStats& st )
	{
		bool allExact = true, anyNonFin = false, anyNonZeroDiff = false;
		double rowMax = 0.0;
		for( int k = 0; k < 3; ++k ) {
			if( Same( actual[k], ref[k] ) ) continue;
			allExact = false;
			if( IsNaNF( actual[k] ) != IsNaNF( ref[k] ) || IsInfF( actual[k] ) != IsInfF( ref[k] ) ) {
				anyNonFin = true;
			} else if( !( actual[k] == 0.0f && ref[k] == 0.0f ) ) {
				anyNonZeroDiff = true;
				const double scale = std::fmax( 1.0, std::fabs( static_cast<double>( ref[k] ) ) );
				const double rel = std::fabs( static_cast<double>( actual[k] ) - static_cast<double>( ref[k] ) ) / scale;
				if( rel > rowMax ) rowMax = rel;
			}
		}
		if( allExact ) { ++st.exact; return; }
		if( anyNonFin ) { ++st.nonFiniteDiff; return; }
		if( !anyNonZeroDiff ) { ++st.signZeroOnly; return; }
		++st.rounding;
		if( rowMax > st.maxRel ) st.maxRel = rowMax;
	}

	void PrintStats( const char* label, const DistanceStats& st )
	{
		std::printf( "  %-28s exact=%d  sign0=%d  round=%d (maxRel=%.3e)  nonfin=%d\n",
			label, st.exact, st.signZeroOnly, st.rounding, st.maxRel, st.nonFiniteDiff );
	}

	void TestGoldenMath()
	{
		const int n = static_cast<int>( sizeof( kMathRows ) / sizeof( kMathRows[0] ) );
		int bad = 0, libmNonExact = 0;
		DistanceStats vsSimd, vsScalar;
		for( int i = 0; i < n; ++i ) {
			const OslMathRow& r = kMathRows[i];
			const Scalar got = Math( r.op, r.a, r.b, r.c );
			const bool exact = Same( got, r.ieee );
			const bool ok = ( kLibmIsGoldenPlatform || !MathOpUsesLibm( r.op ) )
				? exact
				: CloseOrSame( got, r.ieee, 1e-6 );
			if( !exact && MathOpUsesLibm( r.op ) ) ++libmNonExact;
			if( !ok ) {
				++bad;
				if( bad <= 10 ) {
					std::cerr << "Math mismatch row " << i << " op=" << r.op
						<< " got=" << got << " (0x" << std::hex << FloatBits( static_cast<float>( got ) )
						<< ") ieee=" << r.ieee << " (0x" << FloatBits( r.ieee ) << std::dec << ")\n";
				}
			}
			ClassifyScalar( static_cast<float>( got ), r.simd, vsSimd );
			ClassifyScalar( static_cast<float>( got ), r.scalar, vsScalar );
		}
		Check( bad == 0, "OslMath::Math matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
		std::printf( "OslMath::Math (%d rows, libm non-exact=%d):\n", n, libmNonExact );
		PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
		PrintStats( "vs Cycles scalar (Blender)", vsScalar );
	}

	void TestGoldenVectorMath()
	{
		const int n = static_cast<int>( sizeof( kVecMathRows ) / sizeof( kVecMathRows[0] ) );
		int bad = 0, libmNonExact = 0;
		DistanceStats vsSimd, vsScalar;
		for( int i = 0; i < n; ++i ) {
			const OslVecMathRow& r = kVecMathRows[i];
			const Scalar a[3] = { r.a[0], r.a[1], r.a[2] };
			const Scalar b[3] = { r.b[0], r.b[1], r.b[2] };
			const Scalar c[3] = { r.c[0], r.c[1], r.c[2] };
			const Scalar gotVal = VectorMathScalar( r.op, a, b );
			Scalar gotVec[3] = { 0, 0, 0 };
			VectorMathVector( r.op, a, b, c, r.scale, gotVec );

			const bool isScalarOp = ( r.op == eVecDot || r.op == eVecDistance || r.op == eVecLength );
			const bool exactVal = Same( gotVal, r.valIeee );
			bool exactVec = true;
			bool okVec = true;
			for( int k = 0; k < 3; ++k ) {
				const bool ex = Same( gotVec[k], r.vecIeee[k] );
				exactVec = exactVec && ex;
				const bool okk = ( kLibmIsGoldenPlatform || !VecOpUsesLibm( r.op ) )
					? ex
					: CloseOrSame( gotVec[k], r.vecIeee[k], 1e-6 );
				okVec = okVec && okk;
			}
			if( !exactVec && VecOpUsesLibm( r.op ) ) ++libmNonExact;
			if( !( exactVal && okVec ) ) {
				++bad;
				if( bad <= 10 ) {
					std::cerr << "VecMath mismatch row " << i << " op=" << r.op << "\n";
				}
			}
			if( isScalarOp ) {
				ClassifyScalar( static_cast<float>( gotVal ), r.valSimd, vsSimd );
				ClassifyScalar( static_cast<float>( gotVal ), r.valScalar, vsScalar );
			} else {
				const float gv[3] = { static_cast<float>( gotVec[0] ), static_cast<float>( gotVec[1] ), static_cast<float>( gotVec[2] ) };
				ClassifyVec3( gv, r.vecSimd, vsSimd );
				ClassifyVec3( gv, r.vecScalar, vsScalar );
			}
		}
		Check( bad == 0, "OslMath::VectorMath matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
		std::printf( "OslMath::VectorMath (%d rows, libm non-exact=%d):\n", n, libmNonExact );
		PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
		PrintStats( "vs Cycles scalar (Blender)", vsScalar );
	}

	void TestGoldenClampAndMapRange()
	{
		// Clamp
		{
			const int n = static_cast<int>( sizeof( kClampRows ) / sizeof( kClampRows[0] ) );
			int bad = 0;
			DistanceStats vsSimd, vsScalar;
			for( int i = 0; i < n; ++i ) {
				const OslClampRow& r = kClampRows[i];
				const Scalar got = Clamp( r.type, r.v, r.mn, r.mx );
				if( !Same( got, r.ieee ) ) ++bad;
				ClassifyScalar( static_cast<float>( got ), r.simd, vsSimd );
				ClassifyScalar( static_cast<float>( got ), r.scalar, vsScalar );
			}
			Check( bad == 0, "OslMath::Clamp matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
			std::printf( "OslMath::Clamp (%d rows):\n", n );
			PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
			PrintStats( "vs Cycles scalar (Blender)", vsScalar );
		}
		// Scalar MapRange
		{
			const int n = static_cast<int>( sizeof( kMapRangeRows ) / sizeof( kMapRangeRows[0] ) );
			int bad = 0;
			DistanceStats vsSimd, vsScalar;
			for( int i = 0; i < n; ++i ) {
				const OslMapRangeRow& r = kMapRangeRows[i];
				const Scalar got = MapRange( r.type, r.clamp != 0, r.v, r.fmin, r.fmax, r.tmin, r.tmax, r.steps );
				if( !Same( got, r.ieee ) ) ++bad;
				ClassifyScalar( static_cast<float>( got ), r.simd, vsSimd );
				ClassifyScalar( static_cast<float>( got ), r.scalar, vsScalar );
			}
			Check( bad == 0, "OslMath::MapRange matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
			std::printf( "OslMath::MapRange (%d rows):\n", n );
			PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
			PrintStats( "vs Cycles scalar (Blender)", vsScalar );
		}
		// Vector MapRange
		{
			const int n = static_cast<int>( sizeof( kVecMapRangeRows ) / sizeof( kVecMapRangeRows[0] ) );
			int bad = 0;
			DistanceStats vsSimd, vsScalar;
			for( int i = 0; i < n; ++i ) {
				const OslVecMapRangeRow& r = kVecMapRangeRows[i];
				const Scalar v[3] = { r.v[0], r.v[1], r.v[2] };
				const Scalar fmin[3] = { r.fmin[0], r.fmin[1], r.fmin[2] };
				const Scalar fmax[3] = { r.fmax[0], r.fmax[1], r.fmax[2] };
				const Scalar tmin[3] = { r.tmin[0], r.tmin[1], r.tmin[2] };
				const Scalar tmax[3] = { r.tmax[0], r.tmax[1], r.tmax[2] };
				const Scalar steps[3] = { r.steps[0], r.steps[1], r.steps[2] };
				Scalar got[3] = {};
				VectorMapRange( r.type, r.clamp != 0, v, fmin, fmax, tmin, tmax, steps, got );
				bool rowOk = true;
				float gf[3];
				for( int k = 0; k < 3; ++k ) {
					gf[k] = static_cast<float>( got[k] );
					if( !Same( got[k], r.ieee[k] ) ) rowOk = false;
				}
				if( !rowOk ) ++bad;
				ClassifyVec3( gf, r.simd, vsSimd );
				ClassifyVec3( gf, r.scalar, vsScalar );
			}
			Check( bad == 0, "OslMath::VectorMapRange matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
			std::printf( "OslMath::VectorMapRange (%d rows):\n", n );
			PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
			PrintStats( "vs Cycles scalar (Blender)", vsScalar );
		}
	}

	void TestClosedFormAndRobustness()
	{
		// Domain-guard zero-on-undefined checks (independent of Cycles)
		Check( Math( eMathDivide, 5.0, 0.0, 0.0 ) == 0.0, "safe divide by 0 -> 0" );
		Check( Math( eMathSqrt, -4.0, 0.0, 0.0 ) == 0.0, "safe sqrt(-4) -> 0" );
		Check( Math( eMathInvSqrt, 0.0, 0.0, 0.0 ) == 0.0, "safe invsqrt(0) -> 0" );
		Check( Math( eMathInvSqrt, -2.0, 0.0, 0.0 ) == 0.0, "safe invsqrt(-2) -> 0" );
		Check( Math( eMathLogarithm, -1.0, 2.0, 0.0 ) == 0.0, "safe log(-1, 2) -> 0" );
		Check( Math( eMathLogarithm, 8.0, 1.0, 0.0 ) == 0.0, "safe log(8, 1) -> 0 (log(1)==0)" );
		Check( std::fabs( Math( eMathLogarithm, 8.0, 2.0, 0.0 ) - 3.0 ) < 1e-6, "log_2(8) == 3" );
		Check( Math( eMathPower, 0.0, 0.0, 0.0 ) == 1.0, "0^0 == 1" );
		Check( Math( eMathPower, -2.0, 0.5, 0.0 ) == 0.0, "(-2)^0.5 -> 0" );
		Check( Math( eMathPower, -2.0, 3.0, 0.0 ) == -8.0, "(-2)^3 == -8" );
		// UB-guard: negative base with NaN, +/-Inf, or out-of-int32-range exponent
		const double qnan = std::numeric_limits<double>::quiet_NaN();
		const double inf = std::numeric_limits<double>::infinity();
		Check( Math( eMathPower, -2.0, qnan, 0.0 ) == 0.0, "(-2)^NaN guarded -> 0" );
		Check( Math( eMathPower, -2.0, inf, 0.0 ) == 0.0, "(-2)^+Inf guarded -> 0" );
		Check( Math( eMathPower, -2.0, -inf, 0.0 ) == 0.0, "(-2)^-Inf guarded -> 0" );
		Check( Math( eMathPower, -2.0, 3e9, 0.0 ) == 0.0, "(-2)^3e9 out-of-int32 guarded -> 0" );
		Check( Math( eMathPower, -2.0, 2147483648.0, 0.0 ) == 0.0, "(-2)^+2^31 exact int32 upper boundary guarded -> 0" );
		Check( Math( eMathPower, -2.0, -2147483648.0, 0.0 ) == 0.0, "(-2)^-2^31 exact int32 lower boundary -> 0 (underflow, no UB)" );
		Check( Math( eMathPower, -2.0, -2147483904.0, 0.0 ) == 0.0, "(-2)^(-2^31-256) below int32 guarded -> 0" );
		Check( Math( eMathArctan2, 0.0, 0.0, 0.0 ) == 0.0, "atan2(0, 0) -> 0" );
		Check( Math( eMathSign, 0.0, 0.0, 0.0 ) == 0.0, "sign(0) -> 0" );
		Check( Math( eMathSign, -3.0, 0.0, 0.0 ) == -1.0, "sign(-3) -> -1" );
		Check( Math( eMathModulo, 5.0, 0.0, 0.0 ) == 0.0, "mod(5, 0) -> 0" );
		Check( Math( eMathFlooredModulo, -1.0, 4.0, 0.0 ) == 3.0, "floored_mod(-1, 4) == 3" );
		Check( Clamp( eClampRange, 0.5, 2.0, 0.0 ) == 0.5, "Clamp RANGE swaps reversed bounds" );
		Check( Clamp( eClampMinMax, 0.5, 2.0, 0.0 ) == 0.0, "Clamp MINMAX keeps min>max order" );
		Check( Math( 999, 1.0, 2.0, 3.0 ) == 0.0, "unknown Math op -> 0" );

		// Vector math closed-form
		const Scalar vx[3] = { 1.0, 0.0, 0.0 };
		const Scalar vy[3] = { 0.0, 1.0, 0.0 };
		const Scalar vz[3] = { 0.0, 0.0, 0.0 };
		Scalar out[3] = {};
		VectorMathVector( eVecCross, vx, vy, vz, 0.0, out );
		Check( out[0] == 0.0 && out[1] == 0.0 && out[2] == 1.0, "cross(x, y) == z" );
		VectorMathVector( eVecNormalize, vz, vz, vz, 0.0, out );
		Check( out[0] == 0.0 && out[1] == 0.0 && out[2] == 0.0, "safe_normalize(0) == 0" );
	}

	void TestVMAndCompileTime()
	{
		auto evalScalar = []( const std::string& expr, double& outVal ) -> bool {
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( true );
			if( !b.Finalize( expr, prog ) ) return false;
			ExprEvalContext ctx;
			outVal = prog.Eval( ctx );
			return true;
		};
		auto evalVec3 = []( const std::string& expr, double outVal[3] ) -> bool {
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( true );
			if( !b.Finalize( expr, prog ) || prog.ResultType() != ExpressionProgram::kVec3 ) return false;
			ExprEvalContext ctx;
			const Vector3 r = prog.EvalVec3( ctx );
			outVal[0] = r.x; outVal[1] = r.y; outVal[2] = r.z;
			return true;
		};

		double s = 0.0;
		Check( evalScalar( "osl_math(3, 7.0, 2.0, 0.0)", s ) && s == Math( eMathDivide, 7.0, 2.0, 0.0 ),
			"VM osl_math matches kernel" );
		Check( evalScalar( "osl_vmath_scalar(8, vec3(1,2,3), vec3(4,6,3))", s ) && std::fabs( s - 5.0 ) < 1e-6,
			"VM osl_vmath_scalar distance == 5" );
		double v[3] = {};
		Check( evalVec3( "osl_vmath(4, vec3(1,0,0), vec3(0,1,0), vec3(0,0,0), 0)", v ) &&
			v[0] == 0.0 && v[1] == 0.0 && v[2] == 1.0,
			"VM osl_vmath cross == (0,0,1)" );
		Check( evalScalar( "osl_clamp(1, 0.5, 2.0, 0.0)", s ) && s == 0.5,
			"VM osl_clamp RANGE matches kernel" );
		Check( evalScalar( "osl_map_range(0, 1, 0.5, 0.0, 1.0, 10.0, 20.0, 4.0)", s ) && s == 15.0,
			"VM osl_map_range linear == 15" );
		Check( evalVec3( "osl_vmap_range(0, 1, vec3(0.5,2,-1), vec3(0,0,0), vec3(1,1,1), vec3(0,0,0), vec3(10,10,10), vec3(4,4,4))", v ) &&
			v[0] == 5.0 && v[1] == 10.0 && v[2] == 0.0,
			"VM osl_vmap_range linear+clamp matches kernel" );
		// VM Finite() clamping on overflow (+Inf -> 0.0)
		Check( evalScalar( "osl_math(26, 1000.0, 0.0, 0.0)", s ) && s == 0.0,
			"VM osl_math exp(1000) clamps +Inf to 0 via Finite()" );
		// Group 5 builtins compile and evaluate with EnableContextVars(false)
		{
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( false );
			Check( b.Finalize( "osl_math(0, 2, 3, 0)", prog ), "osl_math compiles with EnableContextVars(false)" );
			ExprEvalContext ctx;
			Check( prog.Eval( ctx ) == 5.0, "osl_math evaluates with EnableContextVars(false)" );
		}

		// Compile-time rejections (non-literal, out-of-range, wrong arity, wrong type)
		const char* badExprs[] = {
			"osl_math(u, 1, 2, 3)",
			"osl_math(41, 1, 2, 3)",
			"osl_math(-1, 1, 2, 3)",
			"osl_math(0, 1, 2)",
			"osl_vmath_scalar(0, vec3(1,0,0), vec3(0,1,0))",
			"osl_vmath_scalar(10, vec3(1,0,0), vec3(0,1,0))",
			"osl_vmath(30, vec3(1,0,0), vec3(0,1,0), vec3(0,0,0), 1)",
			"osl_clamp(2, 0.5, 0, 1)",
			"osl_map_range(4, 0, 0.5, 0, 1, 0, 1, 4)",
			"osl_map_range(0, 2, 0.5, 0, 1, 0, 1, 4)",
			"osl_vmap_range(0, 0, 1, vec3(0,0,0), vec3(1,1,1), vec3(0,0,0), vec3(1,1,1), vec3(4,4,4))",
		};
		for( const char* e : badExprs ) {
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( true );
			Check( !b.Finalize( e, prog ), std::string( "compile-time rejects: " ) + e );
		}

		// Memo-worthiness: none of Group 5 should be memo-worthy
		const char* names[] = { "osl_math", "osl_vmath_scalar", "osl_vmath", "osl_clamp", "osl_map_range", "osl_vmap_range" };
		for( const char* nm : names ) {
			const OslBuiltins::Sig* sig = OslBuiltins::Find( nm );
			Check( sig && !sig->memoWorthy, std::string( nm ) + " is not memoWorthy" );
		}
	}
}

int Run()
{
	TestGoldenMath();
	TestGoldenVectorMath();
	TestGoldenClampAndMapRange();
	TestClosedFormAndRobustness();
	TestVMAndCompileTime();

	std::printf( "OslMathTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_OslMathTest

// ============================================================================
//  Sub-suite: OslNoiseTest (from OslNoiseTest.cpp)
// ============================================================================
namespace Suite_OslNoiseTest {
//////////////////////////////////////////////////////////////////////
//
//  OslNoiseTest.cpp - The `osl_` noise builtins against Cycles.
//
//  1. Golden values.  tests/data/osl_noise_golden.inc was dumped from
//     Cycles' own kernels (tools/osl_golden/dump_noise_golden.sh): the
//     lookup3 hashes, the White Noise node, snoise_1d..4d, every fractal
//     type in every dimension, and the Noise Texture node's Fac and Color.
//     The hashes and White Noise are integer arithmetic, so they carry one
//     value each (the dumper checks that its three builds agree on it).
//     Each noise output
//     comes from three builds of Cycles' sources: its SIMD path and its
//     scalar "standard implementation" as Blender builds them, and the
//     scalar path as strict IEEE single precision -- the arithmetic
//     RISE's port reproduces on every platform.  The hashes must match
//     exactly; the noise is gated against the strict-IEEE build, and its
//     distance to the two Blender builds is printed.
//  2. The VM.  Each builtin compiled from expression text returns
//     exactly what the kernel returns for the same arguments (the VM
//     only moves the values), for scalar and vec3 results, from every
//     coordinate layout the dimension count selects.
//  3. Compile-time checks: literal arguments, ranges, arity, types.
//  4. Robustness: non-finite coordinates, a runaway detail, NaN detail.
//     (White Noise has no such guard: like Cycles it hashes any bit
//     pattern, and Test 1f covers its infinities.)
//  5. The memo gate sees the new opcodes.
//
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( const bool ok, const std::string& what )
{
	if( ok ) { ++g_pass; return; }
	++g_fail;
	std::printf( "  FAIL: %s\n", what.c_str() );
}

//////////////////////////////////////////////////////////////////////
// The golden table's row types (the .inc only holds initialisers).
// Every output is given as { SIMD as built, scalar as built, scalar as
// strict IEEE }.
//////////////////////////////////////////////////////////////////////

struct OslHashRow { uint32_t kx, ky, kz, kw, h1, h2, h3, h4; };
struct OslFloatHashRow { double kx, ky, h1, h2; };
struct OslWhiteNoiseRow { int dims; double c[4]; double value; double color[3]; };
struct OslSNoiseRow { int dims; double c[4]; double simd, scalar, ieee; };
struct OslFractalRow { int dims; double c[4]; int type; double detail, roughness, lacunarity, offset, gain; int normalize; double simd, scalar, ieee; };
struct OslTextureRow { int dims; double c[4]; int type; double detail, roughness, lacunarity, offset, gain, distortion; int normalize; double simd[4]; double scalar[4]; double ieee[4]; };

#include "data/osl_noise_golden.inc"

#define COUNT( a ) ( (int)( sizeof( a ) / sizeof( ( a )[0] ) ) )

//////////////////////////////////////////////////////////////////////
// 1. Golden values
//////////////////////////////////////////////////////////////////////

// GATE.  RISE's kernels are strict IEEE single precision in the order of
// Cycles' scalar path (OslNoise.cpp), and so is the table's `ieee`
// column, so the two should agree EXACTLY -- the gate is equality.  A
// difference means a porting error, or a build that did not compile
// OslNoise.cpp strictly (see the enforcement comment in that file).
//
// AGAINST CYCLES WITH BLENDER'S FLAGS -- printed, not gated.  The other two
// columns are Cycles' sources rebuilt here with Blender's math flags
// (dump_noise_golden.sh), not a shipped Blender binary.  Blender's clang builds
// fuse multiply-adds where the hardware has FMA, and its SIMD path (what
// shipping builds run) groups the interpolation differently, so neither
// is strict IEEE.  The fractals and an undistorted Fac agree with the
// SIMD build to float rounding.  Outputs evaluated at shifted coordinates
// -- Color G/B and anything distorted -- amplify Cycles' rounding by
// roughly (roughness * lacunarity) per octave, to order one at roughness 1
// with high detail and more above it; that is the gap between a fused and
// a strict build of the same Cycles source.  The snoise rows' large SIMD
// distance is the SIMD path's 3D/4D wrap, which can stop matching fmodf above |p| of
// about 5.4e8 (first seen in this table at 1.1e9).  Errors are relative
// above 1, because hetero terrain and the multifractals grow past 1.
// Tests 1c-1e also print the one-ulp input sensitivity, and Test 1e the
// detail-15 roughness sweep OslNoise.h tabulates.

//! The roughness that splits the printed breakdowns.  The table stores
//! 0.6 as the float 0.6000000238, so the split sits just above it.
static const double kRoughSplit = 0.6 + 1e-6;

namespace
{
	struct Stats
	{
		double vsIeee, vsScalar, vsSimd, cyclesSpread;
		Stats() : vsIeee( 0 ), vsScalar( 0 ), vsSimd( 0 ), cyclesSpread( 0 ) {}
	};

	double RelErr( const double a, const double b ) { return std::fabs( a - b ) / std::fmax( 1.0, std::fabs( b ) ); }

	//! One output: equal to the strict-IEEE build (gated); distances to the
	//! two Blender builds (recorded).
	bool CheckGolden( const double got, const double simd, const double scalar, const double ieee, Stats& st, std::string& why )
	{
		st.vsIeee = std::fmax( st.vsIeee, RelErr( got, ieee ) );
		st.vsScalar = std::fmax( st.vsScalar, RelErr( got, scalar ) );
		st.vsSimd = std::fmax( st.vsSimd, RelErr( got, simd ) );
		st.cyclesSpread = std::fmax( st.cyclesSpread, RelErr( scalar, simd ) );
		char buf[160];
		std::snprintf( buf, sizeof buf, "got %a, strict-IEEE Cycles %a (|d| %.3g); Cycles scalar %.9g, SIMD %.9g",
			got, ieee, std::fabs( got - ieee ), scalar, simd );
		why = buf;
		return got == ieee;
	}

	void PrintStats( const char* what, const Stats& st )
	{
		std::printf( "  %s: vs strict-IEEE Cycles %.3g (gate: equal); vs Cycles' scalar build %.3g and SIMD build (Blender's flags) %.3g; those two differ by up to %.3g\n",
			what, st.vsIeee, st.vsScalar, st.vsSimd, st.cyclesSpread );
	}
}

static void TestHashes()
{
	std::printf( "Test 1a: lookup3 hashes and float hashes match Cycles exactly\n" );
	for( int i = 0; i < COUNT( kHashRows ); ++i ) {
		const OslHashRow& r = kHashRows[i];
		Check( OslNoise::HashUint( r.kx ) == r.h1, "hash_uint row " + std::to_string( i ) );
		Check( OslNoise::HashUint2( r.kx, r.ky ) == r.h2, "hash_uint2 row " + std::to_string( i ) );
		Check( OslNoise::HashUint3( r.kx, r.ky, r.kz ) == r.h3, "hash_uint3 row " + std::to_string( i ) );
		Check( OslNoise::HashUint4( r.kx, r.ky, r.kz, r.kw ) == r.h4, "hash_uint4 row " + std::to_string( i ) );
	}
	for( int i = 0; i < COUNT( kFloatHashRows ); ++i ) {
		const OslFloatHashRow& r = kFloatHashRows[i];
		Check( (double)OslNoise::HashFloatToFloat( (float)r.kx ) == r.h1, "hash_float_to_float row " + std::to_string( i ) );
		Check( (double)OslNoise::HashFloat2ToFloat( (float)r.kx, (float)r.ky ) == r.h2, "hash_float2_to_float row " + std::to_string( i ) );
	}
}

static void TestWhiteNoiseGolden()
{
	std::printf( "Test 1f: the White Noise node's Value and Color against Cycles, exactly (%d rows)\n", COUNT( kWhiteNoiseRows ) );
	for( int i = 0; i < COUNT( kWhiteNoiseRows ); ++i ) {
		const OslWhiteNoiseRow& r = kWhiteNoiseRows[i];
		Scalar value = -1, color[3] = { -1, -1, -1 };
		OslNoise::WhiteNoise( r.dims, r.c, value, color );
		char buf[200];
		std::snprintf( buf, sizeof buf, "white noise row %d (dims %d, c %a %a %a %a): Value %a want %a",
			i, r.dims, r.c[0], r.c[1], r.c[2], r.c[3], value, r.value );
		Check( value == r.value, buf );
		Check( color[0] == r.color[0] && color[1] == r.color[1] && color[2] == r.color[2],
			"white noise row " + std::to_string( i ) + ": Color matches Cycles" );
		Scalar valueOnly = -1;
		OslNoise::WhiteNoise( r.dims, r.c, valueOnly, 0 );
		Check( valueOnly == value && color[0] == value, "white noise row " + std::to_string( i ) + ": Value without Color is the same, and Color.r is Value" );
	}
	// +0 and -0 are different bit patterns, so they hash differently, as
	// in Cycles (both are rows of the table above).
	const Scalar pz[4] = { 0.0, 0, 0, 0 }, nz[4] = { -0.0, 0, 0, 0 };
	Scalar vz = 0, vn = 0;
	OslNoise::WhiteNoise( 1, pz, vz, 0 );
	OslNoise::WhiteNoise( 1, nz, vn, 0 );
	Check( vz != vn, "white noise distinguishes -0 from +0, as Cycles does" );
	// A dimension count outside 1..4 gives Cycles' fallback.
	Scalar vb = -1, cb[3] = { -1, -1, -1 };
	OslNoise::WhiteNoise( 5, pz, vb, cb );
	Check( vb == 0 && cb[0] == 1 && cb[1] == 0 && cb[2] == 1, "white noise with dims outside 1..4 gives Value 0, Color magenta" );
}

static void TestSNoiseGolden()
{
	std::printf( "Test 1b: snoise_1d..4d against Cycles (%d rows)\n", COUNT( kSNoiseRows ) );
	Stats st;
	double belowWrap = 0;	// strict vs the SIMD build where every |p| < 5e8
	for( int i = 0; i < COUNT( kSNoiseRows ); ++i ) {
		const OslSNoiseRow& r = kSNoiseRows[i];
		std::string why;
		const bool ok = CheckGolden( OslNoise::SNoise( r.dims, r.c ), r.simd, r.scalar, r.ieee, st, why );
		double m = 0;
		for( int k = 0; k < r.dims; ++k ) m = std::fmax( m, std::fabs( r.c[k] ) );
		if( m < 5.0e8 ) belowWrap = std::fmax( belowWrap, RelErr( r.ieee, r.simd ) );
		Check( ok, "snoise row " + std::to_string( i ) + " (dims " + std::to_string( r.dims ) + "): " + why );
	}
	PrintStats( "snoise", st );
	std::printf( "    strict vs SIMD build with every |p| < 5e8: %.2g\n", belowWrap );
}

static void TestFractalGolden()
{
	std::printf( "Test 1c: noise_select, every type and dimension, against Cycles (%d rows)\n", COUNT( kFractalRows ) );
	Stats st;
	// INPUT SENSITIVITY, printed for reference (OslNoise.h quotes Test 1e's
	// sweep only): how far the fractal moves
	// when one coordinate moves by one float ulp, relative to max(1, |v|),
	// by roughness (<= 0.6 or above) and type.  A render does not feed RISE
	// and Cycles bit-identical float coordinates (RISE rounds its double
	// position to float, Cycles computes it in float), so this is the size
	// of disagreement to expect from that alone.
	double sens[2][OslNoise::kFractalTypeCount] = {};
	for( int i = 0; i < COUNT( kFractalRows ); ++i ) {
		const OslFractalRow& r = kFractalRows[i];
		const double got = OslNoise::Fractal( r.dims, r.c, r.type, r.detail, r.roughness, r.lacunarity, r.offset, r.gain, r.normalize != 0 );
		for( int k = 0; k < r.dims; ++k ) {
			for( int dir = -1; dir <= 1; dir += 2 ) {
				Scalar c[4] = { r.c[0], r.c[1], r.c[2], r.c[3] };
				c[k] = (double)std::nextafter( (float)c[k], dir > 0 ? std::numeric_limits<float>::infinity() : -std::numeric_limits<float>::infinity() );
				const double moved = OslNoise::Fractal( r.dims, c, r.type, r.detail, r.roughness, r.lacunarity, r.offset, r.gain, r.normalize != 0 );
				double& sv = sens[ r.roughness > kRoughSplit ? 1 : 0 ][ r.type ];
				sv = std::fmax( sv, RelErr( moved, got ) );
			}
		}
		std::string why;
		const bool ok = CheckGolden( got, r.simd, r.scalar, r.ieee, st, why );
		char tag[120];
		std::snprintf( tag, sizeof tag, "fractal row %d (dims %d type %d detail %g roughness %g gain %g): ",
			i, r.dims, r.type, r.detail, r.roughness, r.gain );
		Check( ok, tag + why );
	}
	PrintStats( "fractal", st );
	static const char* kTypeName[OslNoise::kFractalTypeCount] = { "multifractal", "fBM", "hybrid", "ridged", "hetero" };
	for( int r1 = 0; r1 < 2; ++r1 ) {
		std::printf( "    one-float-ulp input sensitivity, roughness %s:", r1 ? " > 0.6 " : "<= 0.6" );
		for( int t = 0; t < OslNoise::kFractalTypeCount; ++t ) std::printf( "  %s %.2g", kTypeName[t], sens[r1][t] );
		std::printf( "\n" );
	}
}

//! Evaluate all four outputs of a texture row at coordinates `c`.
static void TextureOutputs( const OslTextureRow& r, const Scalar* c, double out[4] )
{
	Scalar fac = 0, color[3] = { 0, 0, 0 };
	OslNoise::NoiseTexture( r.dims, c, r.type, r.detail, r.roughness, r.lacunarity, r.offset, r.gain,
		r.distortion, r.normalize != 0, fac, color );
	out[0] = fac; out[1] = color[0]; out[2] = color[1]; out[3] = color[2];
}

//! One-float-ulp input sensitivity of each output of a texture row: the
//! largest relative change (against max(1, |v|)) when one coordinate
//! moves by one float ulp up or down.
static void TextureSensitivity( const OslTextureRow& r, const double base[4], double sens[4] )
{
	for( int ch = 0; ch < 4; ++ch ) sens[ch] = 0;
	for( int k = 0; k < r.dims; ++k ) {
		for( int dir = -1; dir <= 1; dir += 2 ) {
			Scalar c[4] = { r.c[0], r.c[1], r.c[2], r.c[3] };
			c[k] = (double)std::nextafter( (float)c[k], dir > 0 ? std::numeric_limits<float>::infinity() : -std::numeric_limits<float>::infinity() );
			double moved[4];
			TextureOutputs( r, c, moved );
			for( int ch = 0; ch < 4; ++ch ) sens[ch] = std::fmax( sens[ch], RelErr( moved[ch], base[ch] ) );
		}
	}
}

//! Output `ch` of a row is evaluated at a SHIFTED point: Color G/B (offset
//! by 100..200), or any output once the point is distorted.
static bool ShiftedOutput( const OslTextureRow& r, const int ch ) { return ch >= 2 || r.distortion != 0; }

static void TestTextureGolden()
{
	std::printf( "Test 1d: the Noise Texture node's Fac and Color against Cycles (%d rows)\n", COUNT( kTextureRows ) );
	Stats st;
	// A breakdown printed for reference (OslNoise.h quotes Test 1e's sweep
	// only): |strict - SIMD build| relative to max(1, |value|), by output
	// (Fac at the unshifted point, or an output evaluated at a SHIFTED
	// point: Color G/B, or anything distorted), by roughness (<= 0.6 or
	// above; kRoughSplit), by fractal type; plus the absolute maximum of
	// the shifted outputs at roughness <= 0.6.
	double brk[2][2][OslNoise::kFractalTypeCount] = {};
	double shiftedAbsModerate = 0;
	double sensBrk[2][2] = { { 0, 0 }, { 0, 0 } };	// [shifted][roughness > 0.6]
	for( int i = 0; i < COUNT( kTextureRows ); ++i ) {
		const OslTextureRow& r = kTextureRows[i];
		Scalar fac = 0, color[3] = { 0, 0, 0 };
		OslNoise::NoiseTexture( r.dims, r.c, r.type, r.detail, r.roughness, r.lacunarity, r.offset, r.gain,
			r.distortion, r.normalize != 0, fac, color );
		const double got[4] = { fac, color[0], color[1], color[2] };
		double sens[4];
		TextureSensitivity( r, got, sens );
		for( int ch = 0; ch < 4; ++ch ) {
			const int shifted = ShiftedOutput( r, ch ) ? 1 : 0;
			double& sb = sensBrk[shifted][ r.roughness > kRoughSplit ? 1 : 0 ];
			sb = std::fmax( sb, sens[ch] );
			const int rough1 = ( r.roughness > kRoughSplit ) ? 1 : 0;
			double& b = brk[shifted][rough1][r.type];
			b = std::fmax( b, RelErr( r.ieee[ch], r.simd[ch] ) );
			if( shifted && !rough1 ) shiftedAbsModerate = std::fmax( shiftedAbsModerate, std::fabs( r.ieee[ch] - r.simd[ch] ) );
			std::string why;
			const bool ok = CheckGolden( got[ch], r.simd[ch], r.scalar[ch], r.ieee[ch], st, why );
			char tag[160];
			std::snprintf( tag, sizeof tag, "texture row %d output %d (dims %d type %d detail %g roughness %g distortion %g): ",
				i, ch, r.dims, r.type, r.detail, r.roughness, r.distortion );
			Check( ok, tag + why );
		}
		// Fac-only evaluation is the same Fac, and Color.r is Fac.
		Scalar facOnly = 0;
		OslNoise::NoiseTexture( r.dims, r.c, r.type, r.detail, r.roughness, r.lacunarity, r.offset, r.gain,
			r.distortion, r.normalize != 0, facOnly, 0 );
		Check( facOnly == fac, "texture row " + std::to_string( i ) + ": Fac without Color is the same Fac" );
		Check( color[0] == fac, "texture row " + std::to_string( i ) + ": Color.r is Fac" );
	}
	PrintStats( "texture", st );
	static const char* kTypeName[OslNoise::kFractalTypeCount] = { "multifractal", "fBM", "hybrid", "ridged", "hetero" };
	for( int sh = 0; sh < 2; ++sh ) {
		for( int r1 = 0; r1 < 2; ++r1 ) {
			std::printf( "    strict vs SIMD build, %s, roughness %s:", sh ? "shifted outputs (Color G/B, distorted)" : "unshifted Fac", r1 ? " > 0.6" : "<= 0.6" );
			for( int t = 0; t < OslNoise::kFractalTypeCount; ++t ) std::printf( "  %s %.2g", kTypeName[t], brk[sh][r1][t] );
			std::printf( "\n" );
		}
	}
	std::printf( "    shifted outputs at roughness <= 0.6, absolute: %.2g\n", shiftedAbsModerate );
	std::printf( "    one-float-ulp input sensitivity: unshifted Fac %.2g (roughness <= 0.6) / %.2g (> 0.6); shifted outputs %.2g / %.2g\n",
		sensBrk[0][0], sensBrk[0][1], sensBrk[1][0], sensBrk[1][1] );
}

//////////////////////////////////////////////////////////////////////
// 1e. The roughness sweep at detail 15: gated exactly like the other
// tables, and the source of the figures OslNoise.h quotes.
//////////////////////////////////////////////////////////////////////

static void TestSweepGolden()
{
	std::printf( "Test 1e: the Noise Texture node at detail 15, lacunarity 2, by roughness (%d rows)\n", COUNT( kSweepRows ) );
	Stats st;
	const double roughs[] = { 0.5, 0.6, 0.7, 0.8, 0.9, 1.0, 1.1 };
	const int nR = (int)( sizeof( roughs ) / sizeof( roughs[0] ) );
	double vsSimd[7][2] = {}, sensMax[7][2] = {};	// [roughness][shifted]
	for( int i = 0; i < COUNT( kSweepRows ); ++i ) {
		const OslTextureRow& r = kSweepRows[i];
		double got[4];
		TextureOutputs( r, r.c, got );
		double sens[4];
		TextureSensitivity( r, got, sens );
		int ri = 0;
		while( ri < nR - 1 && std::fabs( roughs[ri] - r.roughness ) > 1e-6 ) ++ri;
		Check( std::fabs( roughs[ri] - r.roughness ) <= 1e-6, "sweep row " + std::to_string( i ) + " has a roughness the sweep lists" );
		for( int ch = 0; ch < 4; ++ch ) {
			std::string why;
			const bool ok = CheckGolden( got[ch], r.simd[ch], r.scalar[ch], r.ieee[ch], st, why );
			Check( ok, "sweep row " + std::to_string( i ) + " output " + std::to_string( ch ) + ": " + why );
			const int sh = ShiftedOutput( r, ch ) ? 1 : 0;
			vsSimd[ri][sh] = std::fmax( vsSimd[ri][sh], RelErr( r.ieee[ch], r.simd[ch] ) );
			sensMax[ri][sh] = std::fmax( sensMax[ri][sh], sens[ch] );
		}
	}
	PrintStats( "sweep", st );
	std::printf( "    roughness | strict vs SIMD: unshifted Fac, shifted | one-ulp sensitivity: unshifted Fac, shifted\n" );
	for( int ri = 0; ri < nR; ++ri ) {
		std::printf( "    %9.1f | %10.2g  %8.2g | %10.2g  %8.2g\n",
			roughs[ri], vsSimd[ri][0], vsSimd[ri][1], sensMax[ri][0], sensMax[ri][1] );
	}
}

//////////////////////////////////////////////////////////////////////
// 2. The VM
//////////////////////////////////////////////////////////////////////

struct Prog
{
	ExpressionProgram prog;
	ExpressionProgram::Builder builder;
	bool ok;
	explicit Prog( const std::string& expr ) : prog( ExpressionProgram::Invalid() )
	{
		builder.EnableContextVars( true );
		ok = builder.Finalize( expr, prog );
	}
};

static std::string Num( const double x )
{
	char buf[64];
	std::snprintf( buf, sizeof buf, "%.17g", x );
	return buf;
}

static void TestVMMatchesKernels()
{
	std::printf( "Test 2: osl_ builtins through the VM equal the kernels exactly\n" );
	const Vector3 pts[] = { Vector3( 0.3, 1.7, -2.2 ), Vector3( -5.25, 0.125, 9.5 ), Vector3( 41.0, -13.5, 0.75 ) };
	const double wv[] = { 0.4, -2.75, 17.0 };
	for( int ip = 0; ip < 3; ++ip ) {
		ExprEvalContext ctx;
		ctx.P = pts[ip];
		const double w = wv[ip];
		for( int dims = 1; dims <= 4; ++dims ) {
			// The coordinates each dimension count reads (the header's table).
			Scalar c[4] = { 0, 0, 0, 0 };
			if( dims == 1 ) c[0] = w;
			else { c[0] = ctx.P.x; c[1] = ctx.P.y; if( dims >= 3 ) c[2] = ctx.P.z; if( dims == 4 ) c[3] = w; }
			const std::string tag = " (point " + std::to_string( ip ) + ", dims " + std::to_string( dims ) + ")";

			Prog wn( "osl_white_noise(P, " + Num( w ) + ", " + std::to_string( dims ) + ")" );
			Prog wc( "osl_white_noise_color(P, " + Num( w ) + ", " + std::to_string( dims ) + ")" );
			Check( wn.ok && wc.ok, "osl_white_noise[_color] compile" + tag );
			{
				Scalar value = 0, color[3] = { 0, 0, 0 };
				OslNoise::WhiteNoise( dims, c, value, color );
				Check( wn.ok && wn.prog.Eval( ctx ) == value, "osl_white_noise == WhiteNoise" + tag );
				const Vector3 vc = wc.ok ? wc.prog.EvalVec3( ctx ) : Vector3( 0, 0, 0 );
				Check( wc.ok && wc.prog.ResultType() == ExpressionProgram::kVec3 && vc.x == color[0] && vc.y == color[1] && vc.z == color[2],
					"osl_white_noise_color == WhiteNoise's Color" + tag );
			}
			Prog sn( "osl_snoise(P, " + Num( w ) + ", " + std::to_string( dims ) + ")" );
			Check( sn.ok, "osl_snoise compiles" + tag + ": " + sn.builder.Error() );
			Check( sn.ok && sn.prog.Eval( ctx ) == OslNoise::SNoise( dims, c ), "osl_snoise == SNoise" + tag );

			for( int type = 0; type < OslNoise::kFractalTypeCount; ++type ) {
				const std::string args = "P, " + Num( w ) + ", " + std::to_string( dims ) + ", " + std::to_string( type )
					+ ", 3.5, 0.55, 2.1, 0.8, 1.6";
				Prog fr( "osl_fractal(" + args + ", 1)" );
				Check( fr.ok, "osl_fractal compiles" + tag + ": " + fr.builder.Error() );
				Check( fr.ok && fr.prog.Eval( ctx ) == OslNoise::Fractal( dims, c, type, 3.5, 0.55, 2.1, 0.8, 1.6, true ),
					"osl_fractal == Fractal" + tag + " type " + std::to_string( type ) );

				Prog tx( "osl_noise_texture(" + args + ", 0.6, 0)" );
				Prog tc( "osl_noise_texture_color(" + args + ", 0.6, 0)" );
				Check( tx.ok && tc.ok, "osl_noise_texture[_color] compile" + tag );
				Scalar fac = 0, color[3] = { 0, 0, 0 };
				OslNoise::NoiseTexture( dims, c, type, 3.5, 0.55, 2.1, 0.8, 1.6, 0.6, false, fac, color );
				Check( tx.ok && tx.prog.Eval( ctx ) == fac, "osl_noise_texture == Fac" + tag + " type " + std::to_string( type ) );
				Check( tc.ok && tc.prog.ResultType() == ExpressionProgram::kVec3, "osl_noise_texture_color is vec3" + tag );
				const Vector3 vc = tc.ok ? tc.prog.EvalVec3( ctx ) : Vector3( 0, 0, 0 );
				Check( vc.x == color[0] && vc.y == color[1] && vc.z == color[2],
					"osl_noise_texture_color == Color" + tag + " type " + std::to_string( type ) );
			}
		}
	}

	// Composition: the result is an ordinary scalar / vec3 value.  A
	// distorted coordinate, a def, and arithmetic around the calls.
	ExprEvalContext ctx;
	ctx.P = Vector3( 0.7, -1.1, 2.4 );
	ExpressionProgram prog = ExpressionProgram::Invalid();
	ExpressionProgram::Builder b;
	b.EnableContextVars( true );
	Check( b.AddDef( "q", "P*5 + osl_noise_texture_color(P, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1)" ), "def with an osl_ vec3 call" );
	Check( b.Finalize( "0.5 + 0.5*osl_snoise(q, 0, 3)", prog ), "final expression over the def: " + b.Error() );
	Scalar cc[4] = { 0, 0, 0, 0 }, col[3], fac;
	cc[0] = ctx.P.x; cc[1] = ctx.P.y; cc[2] = ctx.P.z;
	OslNoise::NoiseTexture( 3, cc, 1, 2, 0.5, 2, 0, 1, 0, true, fac, col );
	Scalar q[4] = { ctx.P.x * 5 + col[0], ctx.P.y * 5 + col[1], ctx.P.z * 5 + col[2], 0 };
	const double want = 0.5 + 0.5 * OslNoise::SNoise( 3, q );
	Check( std::fabs( prog.Eval( ctx ) - want ) <= 1e-15, "composed program matches the hand-composed kernels" );

	// An osl_ call inside fbm's position argument: the domain-scale
	// analysis treats it as a non-affine term and keeps compiling.
	Prog warp( "fbm(P*4 + vec3(osl_snoise(P, 0, 3), 0, 0), 4, 0.5, 2)" );
	Check( warp.ok, "fbm over an osl_-warped position compiles: " + warp.builder.Error() );
}

//////////////////////////////////////////////////////////////////////
// 3. Compile-time checks
//////////////////////////////////////////////////////////////////////

static void ExpectError( const std::string& expr, const std::string& fragment )
{
	Prog p( expr );
	const std::string err = p.builder.Error();
	Check( !p.ok && err.find( fragment ) != std::string::npos,
		"`" + expr + "` is refused with \"" + fragment + "\" (got: " + ( p.ok ? std::string( "compiled" ) : err ) + ")" );
}

static void TestCompileChecks()
{
	std::printf( "Test 3: literal, range, arity and type checks\n" );
	ExpectError( "osl_snoise(P, 0, 5)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_white_noise(P, 0, 0)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_white_noise_color(u, 0, 3)", "argument 1 must be vec3" );
	ExpectError( "osl_snoise(P, 0, 0)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_snoise(P, 0, 2.5)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_snoise(P, 0, u)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_snoise(P, 0, 1+2)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_fractal(P, 0, 3, 5, 2, 0.5, 2, 0, 1, 1)", "argument 4 must be an integer literal from 0 to 4" );
	ExpectError( "osl_fractal(P, 0, 3, 1, 2, 0.5, 2, 0, 1, 2)", "argument 10 must be an integer literal from 0 to 1" );
	ExpectError( "osl_snoise(P, 0)", "expects 3 argument(s)" );
	ExpectError( "osl_snoise(P, 0, 3, 1)", "expects 3 argument(s)" );
	ExpectError( "osl_snoise(u, 0, 3)", "argument 1 must be vec3" );
	ExpectError( "osl_snoise(P, P, 3)", "argument 2 must be scalar" );
	ExpectError( "osl_nope(P)", "unknown function `osl_nope`" );
	// A valid literal followed by stray text is a syntax error, and says so.
	ExpectError( "osl_snoise(P, 0, 3 4)", "missing `,` or `)` after argument 3" );
	ExpectError( "osl_snoise(P, 0, 3", "missing `,` or `)` after argument 3" );
	ExpectError( "osl_snoise(P, 0, 3+1)", "must be an integer literal from 1 to 4" );
	ExpectError( "osl_snoise(P, 0 4, 3)", "missing `,` or `)` after argument 2" );
	ExpectError( "osl_snoise(P, 0, 3,)", "unexpected `,` before `)`" );
	ExpectError( "osl_snoise(P, 0,)", "unexpected `,` before `)`" );
	ExpectError( "osl_snoise(P,)", "unexpected `,` before `)`" );
	{
		// The trailing-comma diagnostic points at the comma, at any position.
		Prog t1( "osl_snoise(P,)" ), t2( "osl_snoise(P, 0,)" ), t3( "osl_snoise(P, 0, 3,)" );
		Check( !t1.ok && t1.builder.ErrorOffset() == 12, "trailing comma after argument 1 is located at the comma" );
		Check( !t2.ok && t2.builder.ErrorOffset() == 15, "trailing comma after argument 2 is located at the comma" );
		Check( !t3.ok && t3.builder.ErrorOffset() == 18, "trailing comma after argument 3 is located at the comma" );
	}
	{
		// Both "missing `,`" paths point at the stray token.
		Prog lit( "osl_snoise(P, 0, 3 4)" ), gen( "osl_snoise(P 1, 0, 3)" );
		Check( !lit.ok && lit.builder.ErrorOffset() == 19, "the literal-slot diagnostic points at the stray `4`" );
		Check( !gen.ok && gen.builder.ErrorOffset() == 13, "the generic diagnostic points at the stray `1`" );
	}
	// A signed literal and a literal written as 3.0 are both one integer.
	Check( Prog( "osl_snoise(P, 0, 3.0)" ).ok, "3.0 is an integer literal" );
	Check( Prog( "osl_fractal(P, -1, 1, +1, 2, 0.5, 2, 0, 1, 0)" ).ok, "a signed literal is accepted" );
	// The builtins are pure: they compile where context vars are off.
	ExpressionProgram p = ExpressionProgram::Invalid();
	ExpressionProgram::Builder b;
	Check( b.Finalize( "osl_snoise(vec3(u, v, 0), 0, 2)", p ), "osl_ builtins need no surface context: " + b.Error() );
}

//////////////////////////////////////////////////////////////////////
// 4. Robustness
//////////////////////////////////////////////////////////////////////

static void TestRobustness()
{
	std::printf( "Test 4: non-finite coordinates, runaway and NaN detail\n" );
	const double inf = std::numeric_limits<double>::infinity();
	const double nan = std::numeric_limits<double>::quiet_NaN();
	// A double beyond float range is infinite once rounded to float.
	{
		const Scalar huge3[4] = { 1e300, 0.2, 0.3, 0 };
		Check( OslNoise::SNoise( 3, huge3 ) == 0 && OslNoise::Fractal( 3, huge3, OslNoise::eFbm, 3, 0.5, 2, 0, 1, true ) == 0,
			"a coordinate beyond float range gives 0" );
	}
	const Scalar bad[3][4] = { { inf, 0, 0, 0 }, { 0, nan, 0, 0 }, { 0, 0, -inf, 1 } };
	for( int i = 0; i < 3; ++i ) {
		for( int dims = 1; dims <= 4; ++dims ) {
			const Scalar v = OslNoise::SNoise( dims, bad[i] );
			const bool readsBad = ( i == 0 ) || ( i == 1 && dims >= 2 ) || ( i == 2 && dims >= 3 );
			if( readsBad ) {
				const std::string tag = " (case " + std::to_string( i ) + ", dims " + std::to_string( dims ) + ")";
				Check( v == 0, "snoise: a non-finite coordinate gives 0" + tag );
				Check( OslNoise::Fractal( dims, bad[i], OslNoise::eHeteroTerrain, 4, 0.5, 2, 0.5, 1, true ) == 0,
					"fractal: a non-finite coordinate gives 0" + tag );
				Scalar fac = 1, col[3] = { 1, 1, 1 };
				OslNoise::NoiseTexture( dims, bad[i], OslNoise::eMultifractal, 4, 0.5, 2, 0.5, 1, 0.3, true, fac, col );
				Check( fac == 0 && col[0] == 0 && col[1] == 0 && col[2] == 0, "noise texture: a non-finite coordinate gives 0" + tag );
			} else {
				// The slot this dimension count does not read changes nothing.
				Scalar zeroed[4] = { bad[i][0], bad[i][1], bad[i][2], bad[i][3] };
				for( int k = dims; k < 4; ++k ) zeroed[k] = 0;
				Check( v == OslNoise::SNoise( dims, zeroed ), "an unread non-finite slot does not change the result" );
			}
		}
	}
	// Lacunarity large enough that the octave scale overflows float within
	// 15 octaves (1e20^2 > FLT_MAX): an overflowing octave's snoise reads 0,
	// so the result stays finite.  (1e300 itself would round to an
	// infinite lacunarity at the interface, a different path; it is checked
	// too.)
	const Scalar p[4] = { 0.3, 0.4, 0.5, 0.6 };
	for( int type = 0; type < OslNoise::kFractalTypeCount; ++type ) {
		Check( std::isfinite( OslNoise::Fractal( 3, p, type, 15, 0.5, 1e20, 0.5, 1, true ) ),
			"lacunarity 1e20 (octave scale overflows) stays finite, type " + std::to_string( type ) );
		Check( std::isfinite( OslNoise::Fractal( 3, p, type, 15, 0.5, 1e300, 0.5, 1, true ) ),
			"an infinite lacunarity stays finite, type " + std::to_string( type ) );
	}
	// A huge detail, +infinity included, is clamped to 15 (it must not
	// loop 1e9 times), and a NaN detail reads as 0.  (A very negative
	// detail is clamped to kMinDetail, which only keeps the int conversion
	// defined.)  The Noise Texture node's own clamp maps +infinity to 15
	// and NaN to 0 as Cycles' comparison clamp does.
	const Scalar huge = OslNoise::Fractal( 3, p, OslNoise::eFbm, 1e9, 0.5, 2, 0, 1, true );
	Check( huge == OslNoise::Fractal( 3, p, OslNoise::eFbm, 15, 0.5, 2, 0, 1, true ), "detail 1e9 evaluates as detail 15" );
	Check( OslNoise::Fractal( 3, p, OslNoise::eFbm, inf, 0.5, 2, 0, 1, true ) == OslNoise::Fractal( 3, p, OslNoise::eFbm, 15, 0.5, 2, 0, 1, true ),
		"a +infinity detail evaluates as detail 15" );
	{
		Scalar fInf = 0, f15 = 0;
		OslNoise::NoiseTexture( 3, p, OslNoise::eFbm, inf, 0.5, 2, 0, 1, 0, true, fInf, 0 );
		OslNoise::NoiseTexture( 3, p, OslNoise::eFbm, 15, 0.5, 2, 0, 1, 0, true, f15, 0 );
		Check( fInf == f15, "the Noise Texture node reads a +infinity detail as 15" );
	}
	Check( OslNoise::Fractal( 3, p, OslNoise::eFbm, nan, 0.5, 2, 0, 1, true ) == OslNoise::Fractal( 3, p, OslNoise::eFbm, 0, 0.5, 2, 0, 1, true ),
		"a NaN detail evaluates as detail 0" );
	Scalar fac = 0;
	OslNoise::NoiseTexture( 3, p, OslNoise::eFbm, nan, 0.5, 2, 0, 1, 0, true, fac, 0 );
	Scalar fac0 = 0;
	OslNoise::NoiseTexture( 3, p, OslNoise::eFbm, 0, 0.5, 2, 0, 1, 0, true, fac0, 0 );
	Check( fac == fac0, "the Noise Texture node reads a NaN detail as 0" );
	// Unknown dims / type give 0.
	Check( OslNoise::SNoise( 0, p ) == 0 && OslNoise::SNoise( 5, p ) == 0, "dims outside 1..4 give 0" );
	Check( OslNoise::Fractal( 3, p, 7, 2, 0.5, 2, 0, 1, true ) == 0, "an unknown fractal type gives 0" );
	// A non-finite RESULT reads 0 through the VM.  Negative roughness
	// makes fBM's normalising amplitude sum to exactly zero at detail 1
	// (1 + -1), as it does in Cycles.
	{
		const Scalar q[4] = { 0.3, 0.4, 0.5, 0 };
		Check( !std::isfinite( OslNoise::Fractal( 3, q, OslNoise::eFbm, 1, -1, 2, 0, 1, true ) ),
			"the kernel's own result for that case is not finite (so the VM check below is meaningful)" );
	}
	Prog div( "osl_fractal(P, 0, 3, 1, 1, -1, 2, 0, 1, 1)" );
	ExprEvalContext ctx;
	ctx.P = Vector3( 0.3, 0.4, 0.5 );
	Check( div.ok && div.prog.Eval( ctx ) == 0, "a non-finite fractal result reads 0 through the VM" );
}

//////////////////////////////////////////////////////////////////////
// 5. The memo gate
//////////////////////////////////////////////////////////////////////

static void TestMemoWorthiness()
{
	std::printf( "Test 5: an osl_ noise call makes a short body memo-worthy\n" );
	Check( Prog( "osl_snoise(P, 0, 3)" ).prog.MemoWorthy(), "osl_snoise" );
	Check( Prog( "osl_noise_texture_color(P, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1).x" ).prog.MemoWorthy(), "osl_noise_texture_color" );
	Check( !Prog( "osl_white_noise(P, 0, 3)" ).prog.MemoWorthy(), "osl_white_noise alone is not (a few integer hashes)" );
	Check( !Prog( "u*v" ).prog.MemoWorthy(), "a short arithmetic body is still not" );
}

int Run()
{
	TestHashes();
	TestWhiteNoiseGolden();
	TestSNoiseGolden();
	TestFractalGolden();
	TestTextureGolden();
	TestSweepGolden();
	TestVMMatchesKernels();
	TestCompileChecks();
	TestRobustness();
	TestMemoWorthiness();
	std::printf( "\nOslNoiseTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

#undef COUNT
} // namespace Suite_OslNoiseTest

// ============================================================================
//  Sub-suite: OslVectorTest (from OslVectorTest.cpp)
// ============================================================================
namespace Suite_OslVectorTest {
//////////////////////////////////////////////////////////////////////
//
//  OslVectorTest.cpp - Golden-value, closed-form, VM, compile-time,
//    robustness and memo-worthiness tests for OslVector.{h,cpp} and its
//    `osl_` expression VM builtins.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::OslVector;
using namespace RISE::Implementation;

namespace
{
	int g_pass = 0;
	int g_fail = 0;

	void Check( const bool cond, const std::string& msg )
	{
		if( cond ) {
			++g_pass;
		} else {
			++g_fail;
			std::cerr << "FAIL: " << msg << "\n";
		}
	}

	uint32_t FloatBits( const float f )
	{
		uint32_t u = 0;
		std::memcpy( &u, &f, sizeof( u ) );
		return u;
	}

	bool IsNaNF( const float f )
	{
		const uint32_t u = FloatBits( f );
		return ( ( u & 0x7f800000u ) == 0x7f800000u ) && ( ( u & 0x007fffffu ) != 0u );
	}

	bool IsInfF( const float f )
	{
		const uint32_t u = FloatBits( f );
		return ( u & 0x7fffffffu ) == 0x7f800000u;
	}

	bool Same( const double actual, const float expected )
	{
		const float af = static_cast<float>( actual );
		if( IsNaNF( af ) && IsNaNF( expected ) ) return true;
#ifdef _MSC_VER
		if( af == 0.0f && expected == 0.0f ) return true;
#endif
		return FloatBits( af ) == FloatBits( expected );
	}

	bool CloseOrSame( const double actual, const float expected, const double relTol )
	{
		if( Same( actual, expected ) ) return true;
		const float af = static_cast<float>( actual );
		if( IsNaNF( af ) || IsNaNF( expected ) ) return false;
		if( IsInfF( af ) && IsInfF( expected ) ) return ( ( FloatBits( af ) >> 31 ) == ( FloatBits( expected ) >> 31 ) );
		if( IsInfF( af ) || IsInfF( expected ) ) return false;
		const double scale = std::fmax( 1.0, std::fabs( static_cast<double>( expected ) ) );
		return std::fabs( static_cast<double>( af ) - static_cast<double>( expected ) ) <= relTol * scale;
	}

#if defined(__APPLE__) && ( defined(__aarch64__) || defined(__arm64__) )
	static const bool kLibmIsGoldenPlatform = true;
#else
	static const bool kLibmIsGoldenPlatform = false;
#endif

	struct OslVecCompRow
	{
		int op;
		float a[3], b[3], c[3];
		float simd[3], scalar[3], ieee[3];
	};

	struct OslVecRotRow
	{
		int type, invert;
		float v[3], center[3], axis[3];
		float angle;
		float euler[3];
		float simd[3], scalar[3], ieee[3];
	};

#include "data/osl_vector_golden.inc"

	struct DistanceStats
	{
		int exact = 0;
		int signZeroOnly = 0;
		int rounding = 0;
		int nonFiniteDiff = 0;
		double maxRel = 0.0;
	};

	void ClassifyVec3( const float actual[3], const float ref[3], DistanceStats& st )
	{
		bool allExact = true, anyNonFin = false, anyNonZeroDiff = false;
		double rowMax = 0.0;
		for( int k = 0; k < 3; ++k ) {
			if( Same( actual[k], ref[k] ) ) continue;
			allExact = false;
			if( IsNaNF( actual[k] ) != IsNaNF( ref[k] ) || IsInfF( actual[k] ) != IsInfF( ref[k] ) ) {
				anyNonFin = true;
			} else if( !( actual[k] == 0.0f && ref[k] == 0.0f ) ) {
				anyNonZeroDiff = true;
				const double scale = std::fmax( 1.0, std::fabs( static_cast<double>( ref[k] ) ) );
				const double rel = std::fabs( static_cast<double>( actual[k] ) - static_cast<double>( ref[k] ) ) / scale;
				if( rel > rowMax ) rowMax = rel;
			}
		}
		if( allExact ) { ++st.exact; return; }
		if( anyNonFin ) { ++st.nonFiniteDiff; return; }
		if( !anyNonZeroDiff ) { ++st.signZeroOnly; return; }
		++st.rounding;
		if( rowMax > st.maxRel ) st.maxRel = rowMax;
	}

	void PrintStats( const char* label, const DistanceStats& st )
	{
		std::printf( "  %-28s exact=%d  sign0=%d  round=%d (maxRel=%.3e)  nonfin=%d\n",
			label, st.exact, st.signZeroOnly, st.rounding, st.maxRel, st.nonFiniteDiff );
	}

	void TestGoldenCompOps()
	{
		const int n = static_cast<int>( sizeof( kVecCompRows ) / sizeof( kVecCompRows[0] ) );
		int bad = 0, libmNonExact = 0;
		DistanceStats vsSimd, vsScalar;
		for( int i = 0; i < n; ++i ) {
			const OslVecCompRow& r = kVecCompRows[i];
			const Scalar a[3] = { r.a[0], r.a[1], r.a[2] };
			const Scalar b[3] = { r.b[0], r.b[1], r.b[2] };
			const Scalar c[3] = { r.c[0], r.c[1], r.c[2] };
			Scalar out[3] = {};
			switch( r.op ) {
			case 0: VecMin( a, b, out ); break;
			case 1: VecMax( a, b, out ); break;
			case 2: VecAbs( a, out ); break;
			case 3: VecFloor( a, out ); break;
			case 4: VecFract( a, out ); break;
			case 5: VecPow( a, b, out ); break;
			case 6: VecClamp( a, b, c, out ); break;
			}
			const bool usesLibm = ( r.op == 5 );
			bool exact = true, ok = true;
			float gf[3];
			for( int k = 0; k < 3; ++k ) {
				gf[k] = static_cast<float>( out[k] );
				const bool ex = Same( out[k], r.ieee[k] );
				exact = exact && ex;
				ok = ok && ( ( kLibmIsGoldenPlatform || !usesLibm ) ? ex : CloseOrSame( out[k], r.ieee[k], 1e-6 ) );
			}
			if( !exact && usesLibm ) ++libmNonExact;
			if( !ok ) {
				++bad;
				if( bad <= 10 ) std::cerr << "VecComp mismatch row " << i << " op=" << r.op << "\n";
			}
			ClassifyVec3( gf, r.simd, vsSimd );
			ClassifyVec3( gf, r.scalar, vsScalar );
		}
		Check( bad == 0, "OslVector componentwise ops match strict IEEE golden table (" + std::to_string( n ) + " rows)" );
		std::printf( "OslVector componentwise (%d rows, libm non-exact=%d):\n", n, libmNonExact );
		PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
		PrintStats( "vs Cycles scalar (Blender)", vsScalar );
	}

	void TestGoldenRotate()
	{
		const int n = static_cast<int>( sizeof( kVecRotRows ) / sizeof( kVecRotRows[0] ) );
		int bad = 0, libmNonExact = 0;
		DistanceStats vsSimd, vsScalar;
		for( int i = 0; i < n; ++i ) {
			const OslVecRotRow& r = kVecRotRows[i];
			const Scalar v[3] = { r.v[0], r.v[1], r.v[2] };
			const Scalar ctr[3] = { r.center[0], r.center[1], r.center[2] };
			const Scalar ax[3] = { r.axis[0], r.axis[1], r.axis[2] };
			const Scalar eul[3] = { r.euler[0], r.euler[1], r.euler[2] };
			Scalar out[3] = {};
			VectorRotate( r.type, r.invert != 0, v, ctr, ax, r.angle, eul, out );
			bool exact = true, ok = true;
			float gf[3];
			for( int k = 0; k < 3; ++k ) {
				gf[k] = static_cast<float>( out[k] );
				const bool ex = Same( out[k], r.ieee[k] );
				exact = exact && ex;
				ok = ok && ( kLibmIsGoldenPlatform ? ex : CloseOrSame( out[k], r.ieee[k], 1e-6 ) );
			}
			if( !exact ) ++libmNonExact;
			if( !ok ) {
				++bad;
				if( bad <= 10 ) {
					std::cerr << "VecRot mismatch row " << i << " type=" << r.type << " inv=" << r.invert << "\n";
				}
			}
			ClassifyVec3( gf, r.simd, vsSimd );
			ClassifyVec3( gf, r.scalar, vsScalar );
		}
		Check( bad == 0, "OslVector::VectorRotate matches strict IEEE golden table (" + std::to_string( n ) + " rows)" );
		std::printf( "OslVector::VectorRotate (%d rows, libm non-exact=%d):\n", n, libmNonExact );
		PrintStats( "vs Cycles SIMD (Blender)", vsSimd );
		PrintStats( "vs Cycles scalar (Blender)", vsScalar );
	}

	void TestClosedFormAndVM()
	{
		// Rodrigues: rotate (1,0,0) around (0,0,1) by pi/2 -> (0,1,0); norm preserved; inverse round-trips.
		const Scalar v[3] = { 1.0, 2.0, -3.0 };
		const Scalar ax[3] = { 1.0, 2.0, 2.0 };
		const Scalar ctr[3] = { 0.5, -1.0, 0.25 };
		const Scalar eul[3] = { 0.4, -0.7, 1.1 };
		Scalar rot[3] = {}, back[3] = {};
		RotateAroundAxis( v, ax, 1.23, rot );
		RotateAroundAxis( rot, ax, -1.23, back );
		for( int k = 0; k < 3; ++k ) {
			Check( std::fabs( back[k] - v[k] ) < 1e-5, "RotateAroundAxis round-trip" );
		}
		// Zero axis leaves vector unchanged
		const Scalar z[3] = { 0.0, 0.0, 0.0 };
		RotateAroundAxis( v, z, 1.5, rot );
		Check( rot[0] == v[0] && rot[1] == v[1] && rot[2] == v[2], "RotateAroundAxis zero axis -> unchanged" );

		// Euler XYZ forward + invert round-trip around non-zero center
		VectorRotate( eRotateEulerXYZ, false, v, ctr, z, 0.0, eul, rot );
		VectorRotate( eRotateEulerXYZ, true, rot, ctr, z, 0.0, eul, back );
		for( int k = 0; k < 3; ++k ) {
			Check( std::fabs( back[k] - v[k] ) < 1e-5, "VectorRotate EULER_XYZ invert round-trip" );
		}

		// VecPow UB-guard tests: negative base with NaN, +/-Inf, or out-of-int32 exponent
		{
			const Scalar negBase[3] = { -2.0, -2.0, -2.0 };
			const Scalar badExp[3] = {
				std::numeric_limits<double>::quiet_NaN(),
				std::numeric_limits<double>::infinity(),
				3e9
			};
			Scalar powOut[3] = { 1.0, 1.0, 1.0 };
			VecPow( negBase, badExp, powOut );
			Check( powOut[0] == 0.0 && powOut[1] == 0.0 && powOut[2] == 0.0,
				"VecPow guards negative base with NaN/+Inf/out-of-int32 -> 0" );
			const Scalar negInfExp[3] = { -std::numeric_limits<double>::infinity(), 2147483648.0, -2147483904.0 };
			VecPow( negBase, negInfExp, powOut );
			Check( powOut[0] == 0.0 && powOut[1] == 0.0 && powOut[2] == 0.0,
				"VecPow guards negative base with -Inf / exact int32 boundaries -> 0" );
		}

		// VM checks
		auto evalVec3 = []( const std::string& expr, double outVal[3] ) -> bool {
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( true );
			if( !b.Finalize( expr, prog ) || prog.ResultType() != ExpressionProgram::kVec3 ) return false;
			ExprEvalContext ctx;
			const Vector3 r = prog.EvalVec3( ctx );
			outVal[0] = r.x; outVal[1] = r.y; outVal[2] = r.z;
			return true;
		};
		double out[3] = {};
		Check( evalVec3( "osl_vmin(vec3(1,-2,3), vec3(-1,2,0))", out ) &&
			out[0] == -1.0 && out[1] == -2.0 && out[2] == 0.0, "VM osl_vmin" );
		Check( evalVec3( "osl_vmax(vec3(1,-2,3), vec3(-1,2,0))", out ) &&
			out[0] == 1.0 && out[1] == 2.0 && out[2] == 3.0, "VM osl_vmax" );
		Check( evalVec3( "osl_vabs(vec3(-1,0,-3.5))", out ) &&
			out[0] == 1.0 && out[1] == 0.0 && out[2] == 3.5, "VM osl_vabs" );
		Check( evalVec3( "osl_vfloor(vec3(-1.2,2.8,0))", out ) &&
			out[0] == -2.0 && out[1] == 2.0 && out[2] == 0.0, "VM osl_vfloor" );
		Check( evalVec3( "osl_vfract(vec3(-0.25,1.75,2))", out ) &&
			std::fabs( out[0] - 0.75 ) < 1e-6 && std::fabs( out[1] - 0.75 ) < 1e-6 && out[2] == 0.0, "VM osl_vfract" );
		Check( evalVec3( "osl_vpow(vec3(2,-2,-2), vec3(3,3,0.5))", out ) &&
			out[0] == 8.0 && out[1] == -8.0 && out[2] == 0.0, "VM osl_vpow" );
		Check( evalVec3( "osl_vclamp(vec3(-1,0.5,3), vec3(0,0,0), vec3(1,1,1))", out ) &&
			out[0] == 0.0 && out[1] == 0.5 && out[2] == 1.0, "VM osl_vclamp" );
		Check( evalVec3( "osl_rotate(vec3(1,0,0), vec3(0,0,2), 1.5707963268)", out ) &&
			std::fabs( out[0] ) < 1e-6 && std::fabs( out[1] - 1.0 ) < 1e-6 && std::fabs( out[2] ) < 1e-6, "VM osl_rotate" );
		Check( evalVec3( "osl_vector_rotate(3, 0, vec3(2,0,0), vec3(1,0,0), vec3(0,0,0), 1.5707963268, vec3(0,0,0))", out ) &&
			std::fabs( out[0] - 1.0 ) < 1e-6 && std::fabs( out[1] - 1.0 ) < 1e-6 && std::fabs( out[2] ) < 1e-6, "VM osl_vector_rotate Z" );
		// VM Finite() clamping on overflow (+Inf -> 0.0)
		Check( evalVec3( "osl_vpow(vec3(10, 10, 10), vec3(1000, 1000, 1000))", out ) &&
			out[0] == 0.0 && out[1] == 0.0 && out[2] == 0.0,
			"VM osl_vpow overflow clamps +Inf to 0 via Finite()" );
		// Group 6 builtins compile and evaluate with EnableContextVars(false)
		{
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( false );
			Check( b.Finalize( "osl_vmin(vec3(1,2,3), vec3(3,1,2))", prog ),
				"osl_vmin compiles with EnableContextVars(false)" );
			ExprEvalContext ctx;
			const Vector3 r = prog.EvalVec3( ctx );
			Check( r.x == 1.0 && r.y == 1.0 && r.z == 2.0,
				"osl_vmin evaluates with EnableContextVars(false)" );
		}

		// Compile-time rejections
		const char* badExprs[] = {
			"osl_vector_rotate(5, 0, vec3(1,0,0), vec3(0,0,0), vec3(0,0,1), 1, vec3(0,0,0))",
			"osl_vector_rotate(0, 2, vec3(1,0,0), vec3(0,0,0), vec3(0,0,1), 1, vec3(0,0,0))",
			"osl_vector_rotate(u, 0, vec3(1,0,0), vec3(0,0,0), vec3(0,0,1), 1, vec3(0,0,0))",
			"osl_rotate(1, vec3(0,0,1), 1)",
			"osl_vmin(1, vec3(0,0,0))",
			// Wave C L3: scalar-only ops (7=DOT, 8=DISTANCE, 9=LENGTH) rejected in osl_vmath
			"osl_vmath(7, vec3(1,0,0), vec3(0,1,0), vec3(0,0,0), 1.0)",
			"osl_vmath(8, vec3(1,0,0), vec3(0,1,0), vec3(0,0,0), 1.0)",
			"osl_vmath(9, vec3(1,0,0), vec3(0,1,0), vec3(0,0,0), 1.0)",
		};
		for( const char* e : badExprs ) {
			ExpressionProgram prog = ExpressionProgram::Invalid();
			ExpressionProgram::Builder b;
			b.EnableContextVars( true );
			Check( !b.Finalize( e, prog ), std::string( "compile-time rejects: " ) + e );
		}

		const char* names[] = {
			"osl_vmin", "osl_vmax", "osl_vabs", "osl_vfloor", "osl_vfract",
			"osl_vpow", "osl_vclamp", "osl_rotate", "osl_vector_rotate"
		};
		for( const char* nm : names ) {
			const OslBuiltins::Sig* sig = OslBuiltins::Find( nm );
			Check( sig && !sig->memoWorthy, std::string( nm ) + " is not memoWorthy" );
		}
	}
}

int Run()
{
	TestGoldenCompOps();
	TestGoldenRotate();
	TestClosedFormAndVM();

	std::printf( "OslVectorTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_OslVectorTest

// ============================================================================
//  Sub-suite: OslVoronoiTest (from OslVoronoiTest.cpp)
// ============================================================================
namespace Suite_OslVoronoiTest {
//////////////////////////////////////////////////////////////////////
//
//  OslVoronoiTest.cpp - The `osl_voronoi_` builtins against Cycles.
//
//  1. Golden values.  tests/data/osl_voronoi_golden.inc was dumped from
//     Cycles' own svm_node_tex_voronoi (tools/osl_golden/
//     dump_voronoi_golden.sh): every dimension, feature and metric, with
//     the node's clamps, fractal parameters and both normalize settings;
//     ties (randomness 0 at half-integer coordinates, where Cycles' loop
//     order picks the cell); edge cases (the non-finite results Cycles
//     produces from finite inputs, and a zero Scale); and coordinates
//     that are -0 after the Scale, where 1D hashes the sign.  The PCG
//     cell hashes are integer arithmetic and must match exactly.  Each
//     node output comes from three builds of Cycles' sources (SIMD and
//     scalar as Blender builds them, scalar as strict IEEE); the port is
//     gated EXACTLY against the strict build (bit for bit, the sign of a
//     zero included; the rows that call powf only on Apple arm64, whose
//     libm the table was dumped with -- 1e-6 elsewhere), and its
//     distance to the other two is printed, split by cause (OslVoronoi.h,
//     PRECISION).
//     THIS IS THE GATE: the later tests run at randomness 0 or compare
//     the kernel with itself, so they do not exercise the hash.  Two
//     details the table does not pin, because no row reaches them: the
//     0.0001 threshold below which Distance to Edge skips a neighbour (no
//     row has two feature points that close), and the use of
//     voronoi_distance_bound rather than voronoi_distance inside F1's
//     search (they order distances alike except at ties made by rounding
//     the final square root or Minkowski root).
//  2. Independent checks that do not use Cycles at all: at randomness 0
//     every feature point sits on its cell's integer corner, so F1, F2,
//     Distance to Edge and N-Sphere Radius have closed forms; one octave
//     plus a second at twice the frequency equals the fractal at detail 1;
//     Smooth F1 never exceeds F1.
//  3. The VM.  Each builtin compiled from expression text returns exactly
//     the kernel's output, from every coordinate layout.
//  4. Compile-time checks: literal arguments, ranges, arity, types.
//  5. Robustness: non-finite coordinates, the octave guard, int-range
//     saturation, NaN parameters, out-of-range enums.
//  6. The memo gate sees the builtins.
//
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( const bool ok, const std::string& what )
{
	if( ok ) { ++g_pass; return; }
	++g_fail;
	std::printf( "  FAIL: %s\n", what.c_str() );
}

//////////////////////////////////////////////////////////////////////
// The golden table's row types (the .inc only holds initialisers).
// Outputs are {distance, color.rgb, position.xyz, w, radius}, given as
// { SIMD as built, scalar as built, scalar as strict IEEE }.
//////////////////////////////////////////////////////////////////////

struct OslPcgRow { int dims; int32_t k[4]; double h[4]; };
struct OslVoronoiRow
{
	int dims; double c[4]; int feature, metric;
	double scale, detail, roughness, lacunarity, smoothness, exponent, randomness;
	int normalize;
	double simd[9], scalar[9], ieee[9];
};

#include "data/osl_voronoi_golden.inc"

#define COUNT( a ) ( (int)( sizeof( a ) / sizeof( ( a )[0] ) ) )

static const char* const kOutputName[9] = { "distance", "color.r", "color.g", "color.b",
	"position.x", "position.y", "position.z", "w", "radius" };

static OslVoronoi::Result Run( const OslVoronoiRow& r )
{
	OslVoronoi::Result out;
	OslVoronoi::VoronoiTexture( r.dims, r.c, r.feature, r.metric, r.scale, r.detail, r.roughness,
		r.lacunarity, r.smoothness, r.exponent, r.randomness, r.normalize != 0, out );
	return out;
}

static bool Equal( const OslVoronoi::Result& a, const OslVoronoi::Result& b );	// every output, Same() (Test 5)

static void Flatten( const OslVoronoi::Result& o, double v[9] )
{
	v[0] = o.distance;
	v[1] = o.color[0]; v[2] = o.color[1]; v[3] = o.color[2];
	v[4] = o.position[0]; v[5] = o.position[1]; v[6] = o.position[2];
	v[7] = o.w; v[8] = o.radius;
}

// From here to the octave walk's end, the comparisons and the walk
// mirror float arithmetic down to the sign of a zero, so they must not be
// compiled with fast-math's no-signed-zeros or reassociation (the test
// build uses -ffast-math).
#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(precise, on, push)
#endif

//! Bit-for-bit equal, with every NaN equal to every NaN (the golden table
//! writes NaN by name, so its sign and payload are not recorded).  The
//! sign of a zero counts: 1D Voronoi hashes it, so an output fed on to
//! another node's W could pick a different cell.
static bool Same( const double a, const double b )
{
	if( std::isnan( a ) || std::isnan( b ) ) return std::isnan( a ) && std::isnan( b );
#ifdef _MSC_VER
	if( a == 0.0 && b == 0.0 ) return true;
#endif
	return a == b && std::signbit( a ) == std::signbit( b );
}

//////////////////////////////////////////////////////////////////////
// 1. Golden values
//////////////////////////////////////////////////////////////////////

static void TestPcgHashes()
{
	std::printf( "Test 1a: the PCG cell hashes match Cycles exactly\n" );
	for( int i = 0; i < COUNT( kPcgRows ); ++i ) {
		const OslPcgRow& r = kPcgRows[i];
		float h[4] = { 0, 0, 0, 0 };
		if( r.dims == 2 ) OslVoronoi::HashInt2ToFloat2( r.k[0], r.k[1], h );
		else if( r.dims == 3 ) OslVoronoi::HashInt3ToFloat3( r.k[0], r.k[1], r.k[2], h );
		else OslVoronoi::HashInt4ToFloat4( r.k[0], r.k[1], r.k[2], r.k[3], h );
		bool ok = true;
		for( int c = 0; c < 4; ++c ) ok = ok && double( h[c] ) == r.h[c];
		Check( ok, "PCG hash row " + std::to_string( i ) + " (dims " + std::to_string( r.dims ) + ")" );
	}
}

namespace
{
	double RelErr( const double a, const double b )
	{
		if( std::isnan( a ) || std::isnan( b ) || std::isinf( a ) || std::isinf( b ) ) return Same( a, b ) ? 0.0 : 1.0;
		return std::fabs( a - b ) / std::fmax( 1.0, std::fabs( b ) );
	}

	//! Does the row depart from a build by more than float rounding?  A
	//! different nearest point moves Color and Position by a hash value
	//! and N-Sphere Radius by the gap to another pair, far above the
	//! ~1e-7 rounding gives (the distances stay continuous); a different
	//! -0 hash or int32 conversion moves anything.  Any output counts, so
	//! a departure is seen for every feature, not only those with a
	//! colour.
	const double kBeyondRounding = 1e-5;
	bool Departs( const double* a, const double* b )
	{
		for( int k = 0; k < 9; ++k ) {
			if( !( RelErr( a[k], b[k] ) <= kBeyondRounding ) ) return true;
		}
		return false;
	}

	//! Why a row can depart from a Blender-flags build other than through
	//! rounding.  Both are structural, so they are counted, not folded
	//! into the rounding figure.
	enum Cause { kRounding = 0, kIntRange = 1, kSignedZero = 2, kCauseCount = 3 };
	const char* const kCauseName[kCauseCount] = { "rounding", "a 3D/4D cell id above int32", "a 1D coordinate of -0" };

	struct BuildStats
	{
		int rows[kCauseCount];		// rows of each cause
		int departs[kCauseCount];	// of those, rows that depart beyond rounding
		double rounding;			// max error over rounding rows that do not depart
		std::string worst;			// where `rounding` was reached
		BuildStats() : rounding( 0 ) { for( int c = 0; c < kCauseCount; ++c ) rows[c] = departs[c] = 0; }
	};

	struct Stats
	{
		int rows, intRange, signedZero;
		int powRows, powInexact;	// rows that call powf; of those, not bit-identical (non-Apple only)
		BuildStats simd, scalar;
		Stats() : rows( 0 ), intRange( 0 ), signedZero( 0 ), powRows( 0 ), powInexact( 0 ) {}
	};
}

//! The node's clamps on detail and roughness, in float, and whether it
//! takes Cycles' single-octave shortcut (N-Sphere Radius always does).
static void OctavePlan( const OslVoronoiRow& r, float& detail, bool& oneOctave )
{
	detail = float( r.detail );
	detail = ( detail > 0.0f ) ? detail : 0.0f;
	detail = ( detail < 15.0f ) ? detail : 15.0f;
	float rough = float( r.roughness );
	rough = ( rough > 0.0f ) ? rough : 0.0f;
	rough = ( rough < 1.0f ) ? rough : 1.0f;
	oneOctave = r.feature == OslVoronoi::eNSphereRadius || detail == 0.0f || rough == 0.0f;
}

//! Walks the octaves the kernel runs, in float as it does: the scaled
//! coordinate octave i reads is the node's coordinate times
//! lacunarity^i, rounded at each step, until one is not finite (the
//! port's guard).  `visit` sees each one and returns true to stop.
template<class Visit>
static bool AnyOctave( const OslVoronoiRow& r, const Visit& visit )
{
	float detail;
	bool oneOctave;
	OctavePlan( r, detail, oneOctave );
	const float scale = float( r.scale );
	const float lac = float( r.lacunarity );
	float c[4];
	for( int k = 0; k < r.dims; ++k ) c[k] = float( r.c[k] ) * scale;
	float octaveScale = 1.0f;
	for( int i = 0; (float)i <= std::ceil( detail ); ++i ) {
		float v[4];
		bool finite = true;
		for( int k = 0; k < r.dims; ++k ) { v[k] = c[k] * octaveScale; finite = finite && std::isfinite( v[k] ); }
		if( !finite ) return false;
		if( visit( v ) ) return true;
		if( oneOctave ) return false;
		if( (float)i <= detail ) octaveScale *= lac;
	}
	return false;
}

//! Does an octave that runs put a cell id outside int32 -- above it, when
//! `upwardOnly`?  Cycles' own conversion is undefined there; the port
//! saturates, as Cycles' arm64 scalar path (and its 2D SIMD path, an (int)
//! cast) does.  Its 3D and 4D SIMD path gives INT32_MIN for both
//! directions, so it parts from the port only above the range.
static bool LeavesIntRange( const OslVoronoiRow& r, const bool upwardOnly = false )
{
	if( r.dims == 1 ) return false;
	return AnyOctave( r, [&r, upwardOnly]( const float* v ) {
		for( int k = 0; k < r.dims; ++k ) {
			const float f = std::floor( v[k] );
			if( f >= 2147483648.0f || ( !upwardOnly && f < -2147483648.0f ) ) return true;
		}
		return false;
	} );
}

//! Does an octave that runs read a 1D coordinate of -0?  Blender's
//! -fno-signed-zeros build hashes -0 there where strict IEEE hashes +0.
static bool SignedZero1D( const OslVoronoiRow& r )
{
	if( r.dims != 1 ) return false;
	return AnyOctave( r, []( const float* v ) { return v[0] == 0.0f && std::signbit( v[0] ); } );
}

#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(pop)
#endif

static void Record( const OslVoronoiRow& r, const double* got, const double* built, const Cause cause,
	const char* label, const int i, BuildStats& b )
{
	++b.rows[cause];
	const bool departs = Departs( got, built );
	if( departs ) ++b.departs[cause];
	if( cause != kRounding || departs ) return;
	for( int k = 0; k < 9; ++k ) {
		const double e = RelErr( got[k], built[k] );
		if( e > b.rounding ) {
			b.rounding = e;
			char buf[200];
			std::snprintf( buf, sizeof buf, "%s row %d, %s (dims %d, feature %d, metric %d, detail %g, roughness %g, lacunarity %g)",
				label, i, kOutputName[k], r.dims, r.feature, r.metric, r.detail, r.roughness, r.lacunarity );
			b.worst = buf;
		}
	}
}

//! Does the row call powf?  Only the Minkowski metric does, and only
//! where the metric is read (F1, F2, Smooth F1 in 2D to 4D).  The strict
//! column was dumped with macOS's libm, and C libraries need not round
//! powf alike, so the gate is bit-for-bit on these rows only on Apple
//! arm64 (the table's platform; an Intel Mac's libm may differ);
//! elsewhere it is 1e-6 relative to max(1, |v|), with the sign of a zero
//! still held, and the test prints how many rows were not bit-identical.  (A correctly rounded
//! pow already parts from macOS's in the last bit on one row.)
static bool UsesPow( const OslVoronoiRow& r )
{
	return r.dims >= 2 && r.metric == OslVoronoi::eMinkowski && r.feature <= OslVoronoi::eSmoothF1;
}

#if defined(__APPLE__) && defined(__aarch64__)
static const bool kPowIsGoldenLibm = true;
#else
static const bool kPowIsGoldenLibm = false;
#endif

static void CheckTable( const char* label, const OslVoronoiRow* rows, const int n, Stats& st )
{
	for( int i = 0; i < n; ++i ) {
		const OslVoronoiRow& r = rows[i];
		double got[9];
		Flatten( Run( r ), got );
		const bool exact = kPowIsGoldenLibm || !UsesPow( r );
		bool identical = true;
		std::string bad;
		for( int k = 0; k < 9; ++k ) {
			identical = identical && Same( got[k], r.ieee[k] );
			// The tolerant path still holds the sign of a zero: where either
			// value is zero, both signs must agree.
			const bool zeroSide = got[k] == 0 || r.ieee[k] == 0;
			const bool ok = exact ? Same( got[k], r.ieee[k] )
				: ( RelErr( got[k], r.ieee[k] ) <= 1e-6 && ( !zeroSide || std::signbit( got[k] ) == std::signbit( r.ieee[k] ) ) );
			if( !ok ) {
				char buf[200];
				std::snprintf( buf, sizeof buf, " %s got %a want %a;", kOutputName[k], got[k], r.ieee[k] );
				bad += buf;
			}
		}
		Check( bad.empty(), std::string( label ) + " row " + std::to_string( i ) + " (dims " + std::to_string( r.dims )
			+ ", feature " + std::to_string( r.feature ) + ", metric " + std::to_string( r.metric ) + "):" + bad );
		if( UsesPow( r ) ) {
			++st.powRows;
			if( !identical ) ++st.powInexact;
		}

		++st.rows;
		const bool intRange = LeavesIntRange( r ), signedZero = SignedZero1D( r );
		if( intRange ) ++st.intRange;
		if( signedZero ) ++st.signedZero;
		// The SIMD path converts 3D and 4D cell ids above int32 differently
		// from the port (below it, both give INT32_MIN); the scalar path and
		// 2D convert alike, so there an out-of-range row is an ordinary
		// rounding row.
		const bool simdIntRange = r.dims >= 3 && LeavesIntRange( r, true );
		const Cause simdCause = signedZero ? kSignedZero : simdIntRange ? kIntRange : kRounding;
		const Cause scalarCause = signedZero ? kSignedZero : kRounding;
		Record( r, got, r.simd, simdCause, label, i, st.simd );
		Record( r, got, r.scalar, scalarCause, label, i, st.scalar );
	}
}

static void PrintBuild( const char* name, const BuildStats& b )
{
	std::printf( "    %s: departs beyond rounding on %d of %d rounding rows, %d of %d rows with %s, %d of %d with %s;\n",
		name, b.departs[kRounding], b.rows[kRounding], b.departs[kIntRange], b.rows[kIntRange], kCauseName[kIntRange],
		b.departs[kSignedZero], b.rows[kSignedZero], kCauseName[kSignedZero] );
	std::printf( "      on every other rounding row, max error %.3g (at %s)\n", b.rounding, b.worst.c_str() );
}

static void TestVoronoiGolden()
{
	std::printf( "Test 1b: the Voronoi node matches strict-IEEE Cycles exactly (powf rows: see below)\n" );
	Stats st;
	CheckTable( "voronoi", kVoronoiRows, COUNT( kVoronoiRows ), st );
	CheckTable( "tie", kTieRows, COUNT( kTieRows ), st );
	CheckTable( "edge", kEdgeRows, COUNT( kEdgeRows ), st );
	CheckTable( "signed-zero", kSignedZeroRows, COUNT( kSignedZeroRows ), st );
	// The edge table exists to pin non-finite results; make sure it does.
	int nonFinite = 0;
	for( int i = 0; i < COUNT( kEdgeRows ); ++i ) {
		for( int k = 0; k < 9; ++k ) if( !std::isfinite( kEdgeRows[i].ieee[k] ) ) { ++nonFinite; break; }
	}
	Check( nonFinite > 0, "the edge table contains non-finite Cycles results" );
	// And the signed-zero table exists to pin the -0 hash: make sure the
	// strict and as-built columns really part there, so the gated column
	// is the one that sees the sign.
	int partsAtZero = 0;
	for( int i = 0; i < COUNT( kSignedZeroRows ); ++i ) {
		const OslVoronoiRow& r = kSignedZeroRows[i];
		if( !SignedZero1D( r ) ) continue;
		if( Departs( r.ieee, r.scalar ) ) ++partsAtZero;
	}
	Check( partsAtZero > 0, "at a 1D coordinate of -0 the strict and as-built Cycles columns differ" );
	std::printf( "  %d rows; %d run an octave whose cell id leaves int32 (Cycles: undefined; port: saturates, as the arm64 scalar build does); %d run an octave at a 1D coordinate of -0\n",
		st.rows, st.intRange, st.signedZero );
	std::printf( "  %d rows call powf (Minkowski); gated %s, and %d of them are not bit-identical\n",
		st.powRows, kPowIsGoldenLibm ? "bit for bit (this libm is the golden table's)" : "to 1e-6 (this libm is not the golden table's)",
		st.powInexact );
	std::printf( "  against Cycles' builds with Blender's flags (printed, not gated); errors relative to max(1, |v|), \"beyond rounding\" = above %g:\n",
		kBeyondRounding );
	PrintBuild( "SIMD", st.simd );
	PrintBuild( "scalar", st.scalar );
}

//////////////////////////////////////////////////////////////////////
// 2. Independent checks
//////////////////////////////////////////////////////////////////////

static OslVoronoi::Result Node( const int dims, const Scalar* p, const int feature, const int metric,
	const Scalar scale, const Scalar detail, const Scalar roughness, const Scalar lacunarity,
	const Scalar smoothness, const Scalar exponent, const Scalar randomness, const bool normalize )
{
	OslVoronoi::Result out;
	OslVoronoi::VoronoiTexture( dims, p, feature, metric, scale, detail, roughness, lacunarity,
		smoothness, exponent, randomness, normalize, out );
	return out;
}

//! A deterministic coordinate in [-5, 5), away from cell edges by at
//! least `margin` so a float rounding cannot change the nearest corner.
static double Coord( const int i, const int c, const double margin )
{
	const uint32_t h = ( uint32_t( i ) * 2654435761u ) ^ ( uint32_t( c + 1 ) * 2246822519u );
	const double f = double( ( h * 747796405u ) >> 8 ) / 16777216.0;	// [0, 1)
	const double cell = double( int( h % 10u ) ) - 5.0;
	double frac = margin + f * ( 1.0 - 2.0 * margin );
	if( std::fabs( frac - 0.5 ) < margin ) frac = 0.5 + margin;
	return cell + frac;
}

static void TestClosedForms()
{
	std::printf( "Test 2: closed forms at randomness 0, octave composition, Smooth F1 <= F1\n" );
	const double tol = 2e-6;
	for( int dims = 1; dims <= 4; ++dims ) {
		for( int i = 0; i < 40; ++i ) {
			Scalar p[4];
			for( int c = 0; c < 4; ++c ) p[c] = Coord( i, c, 0.02 );
			const std::string tag = " (dims " + std::to_string( dims ) + ", point " + std::to_string( i ) + ")";
			// Per axis, the distance to the nearest and the farther of the
			// two bracketing integers, and the nearest integer itself.
			double dn[4], df[4], nearest[4];
			for( int c = 0; c < dims; ++c ) {
				const double l = p[c] - std::floor( p[c] );
				dn[c] = std::fmin( l, 1.0 - l );
				df[c] = std::fmax( l, 1.0 - l );
				nearest[c] = ( l < 0.5 ) ? std::floor( p[c] ) : std::floor( p[c] ) + 1.0;
			}
			// F1 under each metric: every feature point on an integer corner.
			for( int metric = 0; metric < OslVoronoi::kMetricCount; ++metric ) {
				const double e = 1.7;
				double want = 0;
				if( dims == 1 ) want = dn[0];
				else if( metric == OslVoronoi::eEuclidean ) { for( int c = 0; c < dims; ++c ) want += dn[c] * dn[c]; want = std::sqrt( want ); }
				else if( metric == OslVoronoi::eManhattan ) { for( int c = 0; c < dims; ++c ) want += dn[c]; }
				else if( metric == OslVoronoi::eChebychev ) { for( int c = 0; c < dims; ++c ) want = std::fmax( want, dn[c] ); }
				else { for( int c = 0; c < dims; ++c ) want += std::pow( dn[c], e ); want = std::pow( want, 1.0 / e ); }
				const OslVoronoi::Result r = Node( dims, p, OslVoronoi::eF1, metric, 1, 0, 0.5, 2, 1, e, 0, false );
				Check( std::fabs( r.distance - want ) <= tol, "F1 distance is the distance to the nearest lattice point, metric "
					+ std::to_string( metric ) + tag );
				// Position: the nearest lattice point (W carries it in 1D and 4D).
				bool posOk = true;
				if( dims == 1 ) posOk = std::fabs( r.w - nearest[0] ) <= tol;
				else for( int c = 0; c < dims && c < 3; ++c ) posOk = posOk && std::fabs( r.position[c] - nearest[c] ) <= tol;
				if( dims == 4 ) posOk = posOk && std::fabs( r.w - nearest[3] ) <= tol;
				Check( posOk, "F1 position is the nearest lattice point, metric " + std::to_string( metric ) + tag );
			}
			// Scale: the same pattern at p * s, with Position divided back.
			{
				const double s = 2.5;
				Scalar ps[4];
				for( int c = 0; c < 4; ++c ) ps[c] = p[c] / s;
				const OslVoronoi::Result a = Node( dims, ps, OslVoronoi::eF1, 0, s, 0, 0.5, 2, 1, 1, 0, false );
				bool ok = true;
				if( dims == 1 ) ok = std::fabs( a.w - nearest[0] / s ) <= tol;
				else for( int c = 0; c < dims && c < 3; ++c ) ok = ok && std::fabs( a.position[c] - nearest[c] / s ) <= tol;
				Check( ok, "Scale multiplies the coordinate and divides Position back" + tag );
			}
			if( dims == 1 ) {
				// F2 in 1D: the farther of the two bracketing integers.
				const OslVoronoi::Result r = Node( 1, p, OslVoronoi::eF2, 0, 1, 0, 0.5, 2, 1, 1, 0, false );
				Check( std::fabs( r.distance - df[0] ) <= tol, "1D F2 distance is the farther bracketing integer" + tag );
			}
			// Distance to Edge: the cells are unit cubes about integer
			// points, so the distance to the nearest face.
			{
				double want = 1e9;
				for( int c = 0; c < dims; ++c ) want = std::fmin( want, 0.5 - std::fabs( p[c] - nearest[c] ) );
				const OslVoronoi::Result r = Node( dims, p, OslVoronoi::eDistanceToEdge, 0, 1, 0, 0.5, 2, 1, 1, 0, false );
				Check( std::fabs( r.distance - want ) <= tol, "Distance to Edge is the distance to the cell face" + tag );
				const OslVoronoi::Result rn = Node( dims, p, OslVoronoi::eDistanceToEdge, 0, 1, 0, 0.5, 2, 1, 1, 0, true );
				Check( std::fabs( rn.distance - want / 0.5 ) <= tol, "normalized Distance to Edge divides by 0.5 at randomness 0" + tag );
			}
			// N-Sphere Radius: half the unit lattice spacing.
			{
				const OslVoronoi::Result r = Node( dims, p, OslVoronoi::eNSphereRadius, 0, 1, 0, 0.5, 2, 1, 1, 0, false );
				Check( r.radius == 0.5 && r.distance == 0, "N-Sphere Radius is 0.5, Distance 0" + tag );
			}
			// One octave plus a second at twice the frequency, weighted by
			// roughness, is the fractal at detail 1 (random feature points).
			for( int feature = 0; feature <= OslVoronoi::eDistanceToEdge; feature += 3 ) {
				Scalar p2[4];
				for( int c = 0; c < 4; ++c ) p2[c] = p[c] * 2.0;
				const OslVoronoi::Result o0 = Node( dims, p, feature, 0, 1, 0, 0.5, 2, 1, 1, 1, false );
				const OslVoronoi::Result o1 = Node( dims, p2, feature, 0, 1, 0, 0.5, 2, 1, 1, 1, false );
				const OslVoronoi::Result f = Node( dims, p, feature, 0, 1, 1, 0.5, 2, 1, 1, 1, false );
				if( feature == OslVoronoi::eF1 ) {
					// Sums: exact in float (the 0.5 weight is exact).
					const double want = double( float( o0.distance ) + float( o1.distance ) * 0.5f );
					Check( f.distance == want, "F1 at detail 1 = octave 0 + roughness * octave 1" + tag );
				} else {
					// fractal_voronoi_distance_to_edge mixes toward the finer
					// octave's (scaled) edge distance with weight roughness,
					// starting from 8, so its first octave rounds through
					// 8 + (d0 - 8): equal to float rounding, not bit for bit.
					const double d0 = o0.distance, d1 = o1.distance / 2.0;
					const double want = d0 + 0.5 * ( std::fmin( d0, d1 ) - d0 );
					Check( std::fabs( f.distance - want ) <= 4e-6,
						"Distance to Edge at detail 1 = mix(octave 0, min(octave 0, octave 1 / 2), roughness)" + tag );
				}
			}
			// Smooth F1 is a smooth minimum: never above F1.
			for( int metric = 0; metric < OslVoronoi::kMetricCount; ++metric ) {
				const OslVoronoi::Result s = Node( dims, p, OslVoronoi::eSmoothF1, metric, 1, 0, 0.5, 2, 0.8, 1.5, 1, false );
				const OslVoronoi::Result f = Node( dims, p, OslVoronoi::eF1, metric, 1, 0, 0.5, 2, 0.8, 1.5, 1, false );
				Check( s.distance <= f.distance + 1e-6, "Smooth F1 <= F1, metric " + std::to_string( metric ) + tag );
			}
		}
	}
	// Smooth F1 at smoothness 0 is F1, as in Cycles' dispatch.
	const Scalar q[4] = { 0.3, -1.7, 2.2, 0.9 };
	for( int dims = 1; dims <= 4; ++dims ) {
		const OslVoronoi::Result s = Node( dims, q, OslVoronoi::eSmoothF1, 0, 1.5, 2.5, 0.5, 2, 0, 1, 1, true );
		const OslVoronoi::Result f = Node( dims, q, OslVoronoi::eF1, 0, 1.5, 2.5, 0.5, 2, 0, 1, 1, true );
		Check( Equal( s, f ), "Smooth F1 at smoothness 0 equals F1 on every output (dims " + std::to_string( dims ) + ")" );
	}
}

//////////////////////////////////////////////////////////////////////
// 3. The VM
//////////////////////////////////////////////////////////////////////

struct Prog
{
	ExpressionProgram prog;
	ExpressionProgram::Builder builder;
	bool ok;
	explicit Prog( const std::string& expr ) : prog( ExpressionProgram::Invalid() )
	{
		builder.EnableContextVars( true );
		ok = builder.Finalize( expr, prog );
	}
};

static std::string Num( const double x )
{
	char buf[64];
	std::snprintf( buf, sizeof buf, "%.17g", x );
	return buf;
}

static void TestVMMatchesKernel()
{
	std::printf( "Test 3: the osl_voronoi_ builtins through the VM equal the kernel exactly\n" );
	const Vector3 pts[] = { Vector3( 0.3, 1.7, -2.2 ), Vector3( -5.25, 0.125, 9.5 ), Vector3( 41.0, -13.5, 0.75 ) };
	const double wv[] = { 0.4, -2.75, 17.0 };
	const char* const names[5] = { "osl_voronoi_distance", "osl_voronoi_color", "osl_voronoi_position",
		"osl_voronoi_w", "osl_voronoi_radius" };
	for( int ip = 0; ip < 3; ++ip ) {
		ExprEvalContext ctx;
		ctx.P = pts[ip];
		const double w = wv[ip];
		for( int dims = 1; dims <= 4; ++dims ) {
			Scalar c[4] = { 0, 0, 0, 0 };
			if( dims == 1 ) c[0] = w;
			else { c[0] = ctx.P.x; c[1] = ctx.P.y; if( dims >= 3 ) c[2] = ctx.P.z; if( dims == 4 ) c[3] = w; }
			for( int feature = 0; feature < OslVoronoi::kFeatureCount; ++feature ) {
				const int metric = ( feature + dims ) % OslVoronoi::kMetricCount;
				const std::string tag = " (point " + std::to_string( ip ) + ", dims " + std::to_string( dims )
					+ ", feature " + std::to_string( feature ) + ")";
				const std::string args = "P, " + Num( w ) + ", " + std::to_string( dims ) + ", " + std::to_string( feature )
					+ ", " + std::to_string( metric ) + ", 1.75, 2.5, 0.6, 2.1, 0.7, 1.3, 0.9, 1";
				OslVoronoi::Result r;
				OslVoronoi::VoronoiTexture( dims, c, feature, metric, 1.75, 2.5, 0.6, 2.1, 0.7, 1.3, 0.9, true, r );
				const double want[5][3] = {
					{ r.distance, 0, 0 },
					{ r.color[0], r.color[1], r.color[2] },
					{ r.position[0], r.position[1], r.position[2] },
					{ r.w, 0, 0 },
					{ r.radius, 0, 0 } };
				for( int o = 0; o < 5; ++o ) {
					Prog pr( std::string( names[o] ) + "(" + args + ")" );
					Check( pr.ok, std::string( names[o] ) + " compiles" + tag + ": " + pr.builder.Error() );
					if( !pr.ok ) continue;
					const bool vec = ( o == 1 || o == 2 );
					Check( pr.prog.ResultType() == ( vec ? ExpressionProgram::kVec3 : ExpressionProgram::kScalar ),
						std::string( names[o] ) + " has the right result type" + tag );
					if( vec ) {
						const Vector3 v = pr.prog.EvalVec3( ctx );
						Check( Same( v.x, want[o][0] ) && Same( v.y, want[o][1] ) && Same( v.z, want[o][2] ), std::string( names[o] ) + " == kernel" + tag );
					} else {
						Check( Same( pr.prog.Eval( ctx ), want[o][0] ), std::string( names[o] ) + " == kernel" + tag );
					}
				}
			}
		}
	}
	// The sign of a zero survives the VM.  At a negative Scale a 2D
	// Position's z (0 times a negative reciprocal) is -0; and 1D Distance
	// to Edge hashes the floored coordinate's bits, so a W of -0 and +0
	// give different distances.
	{
		ExprEvalContext ctx;
		ctx.P = Vector3( 0.3, -1.2, 0.0 );
		const Scalar c[4] = { 0.3, -1.2, 0, 0 };
		OslVoronoi::Result r;
		OslVoronoi::VoronoiTexture( 2, c, 0, 0, -1.5, 2, 0.5, 2, 1, 1, 1, false, r );
		Check( r.position[2] == 0 && std::signbit( r.position[2] ), "the kernel's 2D Position.z at a negative Scale is -0 (so the VM check is meaningful)" );
		Prog pos( "osl_voronoi_position(P, 0, 2, 0, 0, -1.5, 2, 0.5, 2, 1, 1, 1, 0)" );
		const Vector3 v = pos.ok ? pos.prog.EvalVec3( ctx ) : Vector3( 1, 1, 1 );
		Check( pos.ok && Same( v.x, r.position[0] ) && Same( v.y, r.position[1] ) && Same( v.z, r.position[2] ),
			"osl_voronoi_position keeps the sign of a zero component" );

		const Scalar wNeg[4] = { -0.0, 0, 0, 0 }, wPos[4] = { 0.0, 0, 0, 0 };
		OslVoronoi::Result rn, rp;
		OslVoronoi::VoronoiTexture( 1, wNeg, OslVoronoi::eDistanceToEdge, 0, 1, 0, 0.5, 2, 1, 1, 1, false, rn );
		OslVoronoi::VoronoiTexture( 1, wPos, OslVoronoi::eDistanceToEdge, 0, 1, 0, 0.5, 2, 1, 1, 1, false, rp );
		Check( rn.distance != rp.distance, "the kernel's 1D Distance to Edge differs at W = -0 and +0 (so the VM check is meaningful)" );
		Prog dn( "osl_voronoi_distance(P, -0.0, 1, 3, 0, 1, 0, 0.5, 2, 1, 1, 1, 0)" );
		Prog dp( "osl_voronoi_distance(P, 0.0, 1, 3, 0, 1, 0, 0.5, 2, 1, 1, 1, 0)" );
		Check( dn.ok && Same( dn.prog.Eval( ctx ), rn.distance ), "a W of -0 reaches 1D Distance to Edge through the VM" );
		Check( dp.ok && Same( dp.prog.Eval( ctx ), rp.distance ), "a W of +0 reaches 1D Distance to Edge through the VM" );
	}
	// A non-finite output reads 0 through the VM: a zero lacunarity sends
	// Position through 1/0 in Cycles' arithmetic.
	{
		const Scalar c[4] = { 0.3, 0.4, 0.5, 0 };
		OslVoronoi::Result r;
		OslVoronoi::VoronoiTexture( 3, c, 0, 0, 2, 3, 0.5, 0, 0.5, 1, 1, true, r );
		Check( !std::isfinite( r.position[0] ), "the kernel's Position at lacunarity 0 is not finite (so the VM check is meaningful)" );
		Prog pos( "osl_voronoi_position(P, 0, 3, 0, 0, 2, 3, 0.5, 0, 0.5, 1, 1, 1)" );
		ExprEvalContext ctx;
		ctx.P = Vector3( 0.3, 0.4, 0.5 );
		const Vector3 v = pos.ok ? pos.prog.EvalVec3( ctx ) : Vector3( 1, 1, 1 );
		Check( pos.ok && v.x == 0 && v.y == 0 && v.z == 0, "a non-finite Position reads 0 through the VM" );
		// And a non-finite Distance: a Minkowski exponent of 0 makes F1's
		// distance a power of 1/0, infinite.  (F2's comparisons against an
		// infinite distance never fire, so it keeps its finite start value.
		// Normalized F1 would work as well -- inf / inf is NaN, which also
		// reads 0 -- but un-normalized F1 keeps it a plain infinity.)
		OslVoronoi::Result rd;
		OslVoronoi::VoronoiTexture( 3, c, OslVoronoi::eF1, OslVoronoi::eMinkowski, 2, 0, 0.5, 2, 0.5, 0, 1, false, rd );
		Check( !std::isfinite( rd.distance ), "the kernel's Minkowski distance at exponent 0 is not finite (so the VM check is meaningful)" );
		Prog dist( "osl_voronoi_distance(P, 0, 3, 0, 3, 2, 0, 0.5, 2, 0.5, 0, 1, 0)" );
		Check( dist.ok && dist.prog.Eval( ctx ) == 0, "a non-finite Distance reads 0 through the VM" );
	}
	// Composition: a def of the colour and arithmetic over it.
	{
		ExprEvalContext ctx;
		ctx.P = Vector3( 0.7, -1.1, 2.4 );
		ExpressionProgram prog = ExpressionProgram::Invalid();
		ExpressionProgram::Builder b;
		b.EnableContextVars( true );
		Check( b.AddDef( "cell", "osl_voronoi_color(P, 0, 3, 0, 0, 4, 0, 0.5, 2, 1, 1, 1, 0)" ), "def with an osl_voronoi_ vec3 call" );
		Check( b.Finalize( "cell.y * 2 + osl_voronoi_distance(P, 0, 3, 0, 0, 4, 0, 0.5, 2, 1, 1, 1, 0)", prog ),
			"final expression over the def: " + b.Error() );
		const Scalar c[4] = { 0.7, -1.1, 2.4, 0 };
		OslVoronoi::Result r;
		OslVoronoi::VoronoiTexture( 3, c, 0, 0, 4, 0, 0.5, 2, 1, 1, 1, false, r );
		Check( prog.Eval( ctx ) == r.color[1] * 2 + r.distance, "composed program matches the kernel" );
	}
}

//////////////////////////////////////////////////////////////////////
// 4. Compile-time checks
//////////////////////////////////////////////////////////////////////

static void ExpectError( const std::string& expr, const std::string& fragment )
{
	Prog p( expr );
	const std::string err = p.builder.Error();
	Check( !p.ok && err.find( fragment ) != std::string::npos,
		"`" + expr + "` is refused with \"" + fragment + "\" (got: " + ( p.ok ? std::string( "compiled" ) : err ) + ")" );
}

static void TestCompileChecks()
{
	std::printf( "Test 4: literal, range, arity and type checks\n" );
	const std::string tail = "1, 2, 0.5, 2, 1, 1, 1, 1)";
	ExpectError( "osl_voronoi_distance(P, 0, 0, 0, 0, " + tail, "argument 3 must be an integer literal from 1 to 4" );
	ExpectError( "osl_voronoi_distance(P, 0, 3, 5, 0, " + tail, "argument 4 must be an integer literal from 0 to 4" );
	ExpectError( "osl_voronoi_color(P, 0, 3, 0, 4, " + tail, "argument 5 must be an integer literal from 0 to 3" );
	ExpectError( "osl_voronoi_color(P, 0, 3, u, 0, " + tail, "argument 4 must be an integer literal from 0 to 4" );
	ExpectError( "osl_voronoi_w(P, 0, 4, 0, 0, 1, 2, 0.5, 2, 1, 1, 1, 2)", "argument 13 must be an integer literal from 0 to 1" );
	ExpectError( "osl_voronoi_radius(P, 0, 3, 4, 0, 1, 2, 0.5, 2, 1, 1, 1)", "expects 13 argument(s)" );
	ExpectError( "osl_voronoi_radius(P, 0, 3, 4, 0, 1, 2, 0.5, 2, 1, 1, 1, 1, 0)", "expects 13 argument(s)" );
	ExpectError( "osl_voronoi_position(u, 0, 3, 0, 0, " + tail, "argument 1 must be vec3" );
	ExpectError( "osl_voronoi_position(P, 0, 3, 0, 0, P, 2, 0.5, 2, 1, 1, 1, 1)", "argument 6 must be scalar" );
	// The scalar parameters may be computed; only the node properties are literal.
	Check( Prog( "osl_voronoi_distance(P*2, u, 3, 2, 3, v+1, u*15, 0.5, 2, v, 1+u, u, 0)" ).ok,
		"computed scalar parameters are accepted" );
	// The builtins are pure: they compile where context vars are off.
	ExpressionProgram p = ExpressionProgram::Invalid();
	ExpressionProgram::Builder b;
	Check( b.Finalize( "osl_voronoi_distance(vec3(u, v, 0), 0, 2, 0, 0, 5, 0, 0.5, 2, 1, 1, 1, 0)", p ),
		"osl_voronoi_ builtins need no surface context: " + b.Error() );
}

//////////////////////////////////////////////////////////////////////
// 5. Robustness
//////////////////////////////////////////////////////////////////////

static bool AllZero( const OslVoronoi::Result& r )
{
	return r.distance == 0 && r.color[0] == 0 && r.color[1] == 0 && r.color[2] == 0 &&
		r.position[0] == 0 && r.position[1] == 0 && r.position[2] == 0 && r.w == 0 && r.radius == 0;
}

static bool Equal( const OslVoronoi::Result& a, const OslVoronoi::Result& b )
{
	double x[9], y[9];
	Flatten( a, x );
	Flatten( b, y );
	for( int k = 0; k < 9; ++k ) if( !Same( x[k], y[k] ) ) return false;
	return true;
}

static bool AllFinite( const OslVoronoi::Result& r )
{
	double x[9];
	Flatten( r, x );
	for( int k = 0; k < 9; ++k ) if( !std::isfinite( x[k] ) ) return false;
	return true;
}

static void TestRobustness()
{
	std::printf( "Test 5: non-finite input, the octave guard, int-range saturation, NaN parameters\n" );
	const double inf = std::numeric_limits<double>::infinity();
	const double nan = std::numeric_limits<double>::quiet_NaN();
	const Scalar bad[4][4] = { { inf, 0, 0, 0 }, { 0, nan, 0, 0 }, { 0, 0, -inf, 1 }, { 1e300, 0.2, 0.3, 0.4 } };
	for( int i = 0; i < 4; ++i ) {
		for( int dims = 1; dims <= 4; ++dims ) {
			const bool readsBad = ( i == 0 || i == 3 ) || ( i == 1 && dims >= 2 ) || ( i == 2 && dims >= 3 );
			if( !readsBad ) continue;
			for( int feature = 0; feature < OslVoronoi::kFeatureCount; ++feature ) {
				const OslVoronoi::Result r = Node( dims, bad[i], feature, 0, 1, 3, 0.5, 2, 0.5, 1, 1, true );
				Check( AllZero( r ), "a coordinate that is not finite (or beyond float range) gives 0, case "
					+ std::to_string( i ) + ", dims " + std::to_string( dims ) + ", feature " + std::to_string( feature ) );
			}
		}
	}
	// A finite coordinate that overflows only after the Scale multiply.
	{
		const Scalar p[4] = { 1e30, 0.2, 0.3, 0.4 };
		Check( AllZero( Node( 3, p, 0, 0, 1e10, 0, 0.5, 2, 0.5, 1, 1, false ) ), "a coordinate that overflows under Scale gives 0" );
	}
	// The octave guard: once an octave's scaled coordinate overflows, the
	// loop ends as if Detail had.  With lacunarity 1e30 octave 1 is finite
	// (1e30 < FLT_MAX) and octave 2 is not, so detail 15 equals detail 1.
	const Scalar p[4] = { 0.31, 0.42, 0.53, 0.64 };
	for( int dims = 1; dims <= 4; ++dims ) {
		for( int feature = 0; feature <= OslVoronoi::eDistanceToEdge; ++feature ) {
			const OslVoronoi::Result a = Node( dims, p, feature, 0, 1, 15, 0.5, 1e30, 0.5, 1, 1, true );
			const OslVoronoi::Result b = Node( dims, p, feature, 0, 1, 1, 0.5, 1e30, 0.5, 1, 1, true );
			const std::string tag = " (dims " + std::to_string( dims ) + ", feature " + std::to_string( feature ) + ")";
			Check( Equal( a, b ), "an overflowing octave ends the fractal: detail 15 == detail 1 at lacunarity 1e30" + tag );
			const OslVoronoi::Result c = Node( dims, p, feature, 0, 1, 15, 0.5, inf, 0.5, 1, 1, true );
			const OslVoronoi::Result d = Node( dims, p, feature, 0, 1, 0.999, 0.5, inf, 0.5, 1, 1, true );
			Check( Equal( c, d ) && std::isfinite( c.distance ), "an infinite lacunarity keeps only octave 0's full weight" + tag );
		}
	}
	// Cell ids beyond int32 saturate (defined here; Cycles' conversion is
	// undefined): finite, repeatable outputs, and every cell id past the
	// top is the same cell.
	for( int dims = 2; dims <= 4; ++dims ) {
		const Scalar big1[4] = { 3.0e9, 4.0e9, 5.0e9, 6.0e9 };
		const Scalar big2[4] = { 7.0e9, 8.0e9, 9.0e9, 1.0e10 };
		const OslVoronoi::Result a = Node( dims, big1, 0, 0, 1, 0, 0.5, 2, 0.5, 1, 1, false );
		const OslVoronoi::Result b = Node( dims, big2, 0, 0, 1, 0, 0.5, 2, 0.5, 1, 1, false );
		Check( AllFinite( a ) && a.color[0] == b.color[0] && a.color[1] == b.color[1] && a.color[2] == b.color[2],
			"cell ids above int32 saturate to one cell (dims " + std::to_string( dims ) + ")" );
		const OslVoronoi::Result e = Node( dims, big1, OslVoronoi::eDistanceToEdge, 0, 1, 0, 0.5, 2, 0.5, 1, 1, false );
		const OslVoronoi::Result n = Node( dims, big1, OslVoronoi::eNSphereRadius, 0, 1, 0, 0.5, 2, 0.5, 1, 1, false );
		Check( std::isfinite( e.distance ) && std::isfinite( n.radius ), "Distance to Edge and N-Sphere Radius stay finite there" );
	}
	// NaN and infinite parameters through the node's clamps: NaN reads as
	// the lower bound, +infinity as the upper.
	for( int dims = 1; dims <= 4; ++dims ) {
		const std::string tag = " (dims " + std::to_string( dims ) + ")";
		Check( Equal( Node( dims, p, 0, 0, 1, nan, 0.5, 2, 0.5, 1, 1, true ), Node( dims, p, 0, 0, 1, 0, 0.5, 2, 0.5, 1, 1, true ) ),
			"a NaN detail reads 0" + tag );
		Check( Equal( Node( dims, p, 0, 0, 1, inf, 0.5, 2, 0.5, 1, 1, true ), Node( dims, p, 0, 0, 1, 15, 0.5, 2, 0.5, 1, 1, true ) ),
			"a +infinity detail reads 15" + tag );
		Check( Equal( Node( dims, p, 0, 0, 1, 3, nan, 2, 0.5, 1, 1, true ), Node( dims, p, 0, 0, 1, 3, 0, 2, 0.5, 1, 1, true ) ),
			"a NaN roughness reads 0" + tag );
		Check( Equal( Node( dims, p, 0, 0, 1, 3, 0.5, 2, 0.5, 1, nan, true ), Node( dims, p, 0, 0, 1, 3, 0.5, 2, 0.5, 1, 0, true ) ),
			"a NaN randomness reads 0" + tag );
		Check( Equal( Node( dims, p, 2, 0, 1, 3, 0.5, 2, nan, 1, 1, true ), Node( dims, p, 0, 0, 1, 3, 0.5, 2, 0, 1, 1, true ) ),
			"a NaN smoothness reads 0, so Smooth F1 runs F1" + tag );
	}
	// Out-of-range enums (unreachable from the VM, which checks literals).
	Check( AllZero( Node( 0, p, 0, 0, 1, 2, 0.5, 2, 0.5, 1, 1, true ) ) && AllZero( Node( 5, p, 0, 0, 1, 2, 0.5, 2, 0.5, 1, 1, true ) ),
		"dims outside 1..4 give 0" );
	Check( AllZero( Node( 3, p, 5, 0, 1, 2, 0.5, 2, 0.5, 1, 1, true ) ) && AllZero( Node( 3, p, -1, 0, 1, 2, 0.5, 2, 0.5, 1, 1, true ) ),
		"a feature outside 0..4 gives 0" );
	Check( AllZero( Node( 3, p, 0, 4, 1, 2, 0.5, 2, 0.5, 1, 1, true ) ), "a metric outside 0..3 gives 0" );
}

//////////////////////////////////////////////////////////////////////
// 6. The memo gate
//////////////////////////////////////////////////////////////////////

static void TestMemoWorthiness()
{
	std::printf( "Test 6: an osl_voronoi_ call makes a short body memo-worthy\n" );
	Check( Prog( "osl_voronoi_distance(P, 0, 3, 0, 0, 5, 0, 0.5, 2, 1, 1, 1, 0)" ).prog.MemoWorthy(), "osl_voronoi_distance" );
	Check( Prog( "osl_voronoi_color(P, 0, 3, 0, 0, 5, 0, 0.5, 2, 1, 1, 1, 0).x" ).prog.MemoWorthy(), "osl_voronoi_color" );
	Check( Prog( "osl_voronoi_radius(P, 0, 2, 4, 0, 5, 0, 0.5, 2, 1, 1, 1, 0)" ).prog.MemoWorthy(), "osl_voronoi_radius" );
}

int Run()
{
	TestPcgHashes();
	TestVoronoiGolden();
	TestClosedForms();
	TestVMMatchesKernel();
	TestCompileChecks();
	TestRobustness();
	TestMemoWorthiness();
	std::printf( "\nOslVoronoiTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

#undef COUNT
} // namespace Suite_OslVoronoiTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "OslColorTest") == 0) {
		++ran;
		std::printf("\n--- [OslColorTest] ---\n");
		const int rc = Suite_OslColorTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite OslColorTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "OslMathTest") == 0) {
		++ran;
		std::printf("\n--- [OslMathTest] ---\n");
		const int rc = Suite_OslMathTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite OslMathTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "OslNoiseTest") == 0) {
		++ran;
		std::printf("\n--- [OslNoiseTest] ---\n");
		const int rc = Suite_OslNoiseTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite OslNoiseTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "OslVectorTest") == 0) {
		++ran;
		std::printf("\n--- [OslVectorTest] ---\n");
		const int rc = Suite_OslVectorTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite OslVectorTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "OslVoronoiTest") == 0) {
		++ran;
		std::printf("\n--- [OslVoronoiTest] ---\n");
		const int rc = Suite_OslVoronoiTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite OslVoronoiTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== OslCyclesBuiltinsTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
