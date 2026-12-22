//////////////////////////////////////////////////////////////////////
//
//  DisplayTransformSuiteTest.cpp
//  Consolidated display transform, writer, and FrameStore color math tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include "../src/Library/Rendering/DisplayTransform.h"
#include <vector>
#include "../src/Library/Rendering/DisplayTransformWriter.h"
#include "../src/Library/Utilities/Color/ColorUtils.h"
#include "../src/Library/Utilities/Reference.h"
#include <sstream>
#include <string>
#include "../src/Library/Rendering/FrameStoreColorSpace.h"
#include "../src/Library/Rendering/TargetFormat.h"
#include "../src/Library/Rendering/ViewTransform.h"
#include "../src/Library/Utilities/Color/Color.h"

// ============================================================================
//  Sub-suite: DisplayTransformTest (from DisplayTransformTest.cpp)
// ============================================================================
namespace Suite_DisplayTransformTest {
// DisplayTransformTest.cpp - Unit tests for the per-channel display
// transform tone curves added in Landing 1 of the PB pipeline plan.
//
// Each curve is a pure function from linear scalar radiance to a
// post-tone-curve linear value.  Tests verify:
//   - Identity / boundary behaviour at 0 and 1.
//   - Sanitisation: negatives, NaN, Inf collapse to 0.
//   - Monotonicity over a representative range.
//   - Output bounded in [0, 1] for non-identity curves.
//   - Specific reference values for the published formula fits.
//
// All tests are pure-CPU; no rasterisation, no scene loading.



using namespace RISE;
using namespace RISE::DisplayTransforms;

static bool IsClose( double a, double b, double eps = 1e-6 )
{
    return std::fabs( a - b ) < eps;
}

// ---- Sanitisation: every curve must reject negatives / NaN / Inf ----

// Build the IEEE 754 +Inf / -Inf / quiet-NaN bit patterns via memcpy.
// `std::numeric_limits<double>::infinity()` (and similar literal forms)
// emit -Wnan-infinity-disabled under BARE -ffast-math (measured 2026-07-30:
// it does NOT fire under the shipped -ffast-math -fno-finite-math-only), since
// bare fast-math
// declares them UB; but the production Sanitise() exists precisely to
// handle these bit patterns when they arrive at runtime from HDR
// readers / numerically-degenerate BSDFs, so the test has to feed them
// in.  A memcpy from a constant bit pattern produces the value at
// runtime without the compiler seeing a literal infinity in source.
static double MakeBits( std::uint64_t bits )
{
    double d;
    std::memcpy( &d, &bits, sizeof(d) );
    return d;
}

static void TestSanitiseUniform()
{
    std::cout << "TestSanitiseUniform..." << std::endl;
    const double nan  = MakeBits( 0x7FF8000000000001ULL );
    const double pinf = MakeBits( 0x7FF0000000000000ULL );
    const double ninf = MakeBits( 0xFFF0000000000000ULL );

    for( int dt_int = 0; dt_int <= 4; ++dt_int ) {
        const DISPLAY_TRANSFORM dt = static_cast<DISPLAY_TRANSFORM>(dt_int);
        // Negative input.
        {
            RISEPel out = Apply( dt, RISEPel( -1.0, -2.0, -10.0 ) );
            assert( IsClose( out.r, 0.0 ) );
            assert( IsClose( out.g, 0.0 ) );
            assert( IsClose( out.b, 0.0 ) );
        }
        // NaN input.
        {
            RISEPel out = Apply( dt, RISEPel( nan, nan, nan ) );
            assert( IsClose( out.r, 0.0 ) );
            assert( IsClose( out.g, 0.0 ) );
            assert( IsClose( out.b, 0.0 ) );
        }
        // +Inf input.
        {
            RISEPel out = Apply( dt, RISEPel( pinf, pinf, pinf ) );
            // Identity curve still has to reject Inf to avoid
            // poisoning the integerisation step downstream.
            // Reinhard, ACES, AgX, Hable should produce finite output.
            assert( std::isfinite( out.r ) );
            assert( std::isfinite( out.g ) );
            assert( std::isfinite( out.b ) );
        }
        // -Inf input.
        {
            RISEPel out = Apply( dt, RISEPel( ninf, ninf, ninf ) );
            assert( IsClose( out.r, 0.0 ) );
            assert( IsClose( out.g, 0.0 ) );
            assert( IsClose( out.b, 0.0 ) );
        }
    }
    std::cout << "  Passed!" << std::endl;
}

// ---- None: identity for non-pathological input ----

static void TestNoneIdentity()
{
    std::cout << "TestNoneIdentity..." << std::endl;
    const double samples[] = { 0.0, 0.18, 0.5, 1.0, 5.0, 100.0 };
    for( double v : samples ) {
        assert( IsClose( None( v ), v ) );
    }
    std::cout << "  Passed!" << std::endl;
}

// ---- Reinhard: f(x) = x / (1 + x) ----

static void TestReinhardFormula()
{
    std::cout << "TestReinhardFormula..." << std::endl;
    assert( IsClose( Reinhard( 0.0 ), 0.0 ) );
    assert( IsClose( Reinhard( 1.0 ), 0.5 ) );
    assert( IsClose( Reinhard( 3.0 ), 0.75 ) );

    // Asymptotic to 1.
    assert( Reinhard( 1e6 ) > 0.999999 );
    assert( Reinhard( 1e6 ) < 1.0 );

    // Monotonic.
    double prev = 0.0;
    for( int i = 0; i <= 1000; ++i ) {
        double x = i * 0.01;
        double y = Reinhard( x );
        assert( y >= prev - 1e-12 );
        prev = y;
    }
    std::cout << "  Passed!" << std::endl;
}

// ---- ACES (Narkowicz fit): published reference values ----

static void TestACESReference()
{
    std::cout << "TestACESReference..." << std::endl;
    // Reference values computed analytically from the Narkowicz formula:
    //   f(x) = saturate( x * (2.51*x + 0.03) / (x * (2.43*x + 0.59) + 0.14) )
    auto ref = []( double x ) -> double {
        double n = x * (2.51 * x + 0.03);
        double d = x * (2.43 * x + 0.59) + 0.14;
        double y = n / d;
        if( y < 0 ) y = 0;
        if( y > 1 ) y = 1;
        return y;
    };

    const double samples[] = { 0.0, 0.18, 0.5, 1.0, 2.0, 5.0, 10.0, 100.0 };
    for( double v : samples ) {
        const double got = ACES( v );
        const double want = ref( v );
        assert( IsClose( got, want, 1e-6 ) );
    }

    // Bounded in [0, 1].
    for( int i = 0; i <= 200; ++i ) {
        double x = i * 0.1;  // 0..20
        double y = ACES( x );
        assert( y >= 0.0 && y <= 1.0 );
    }
    std::cout << "  Passed!" << std::endl;
}

// ---- AgX scalar: midpoint check, monotonicity, bounded ----

static void TestAgXScalar()
{
    std::cout << "TestAgXScalar..." << std::endl;
    // Sigmoid in log10 space: 0.5 + 0.5 * tanh( log10(x + eps) ).
    // At x = 1: log10 ~ 0, tanh(0) = 0, output = 0.5.
    assert( IsClose( AgX( 1.0 ), 0.5, 1e-3 ) );

    // Monotonic increasing in input.
    double prev = -1.0;
    for( int i = 1; i <= 1000; ++i ) {
        double x = i * 0.01;
        double y = AgX( x );
        assert( y >= prev - 1e-12 );
        prev = y;
    }

    // Bounded in [0, 1] including extreme inputs.
    for( double x : { 0.0, 1e-6, 0.5, 1.0, 100.0, 1e6 } ) {
        double y = AgX( x );
        assert( y >= 0.0 && y <= 1.0 );
    }
    std::cout << "  Passed!" << std::endl;
}

// ---- AgX primaries-aware (Apply(eDisplayTransform_AgX, ...)) ----

static void TestAgXPrimaries()
{
    std::cout << "TestAgXPrimaries..." << std::endl;
    // Neutral greys remain strictly achromatic and monotonic in [0, 1].
    double prev = -1.0;
    for( double g : { 0.0, 0.01, 0.18, 0.5, 1.0, 4.0, 16.0, 100.0 } ) {
        RISEPel out = Apply( eDisplayTransform_AgX, RISEPel( g, g, g ) );
        assert( out.r >= 0.0 && out.r <= 1.0 );
        assert( IsClose( out.r, out.g, 1e-4 ) );
        assert( IsClose( out.r, out.b, 1e-4 ) );
        assert( out.r >= prev - 1e-12 );
        prev = out.r;
    }

    // Intense orange-red fire radiance (R >> G >> B) must desaturate smoothly
    // toward warm white-gold (B rises significantly rather than clipping to
    // flat neon yellow as scalar per-channel curves do).
    const RISEPel fireLow  = Apply( eDisplayTransform_AgX, RISEPel( 2.0, 0.4, 0.01 ) );
    const RISEPel fireMid  = Apply( eDisplayTransform_AgX, RISEPel( 12.0, 2.4, 0.06 ) );
    const RISEPel firePeak = Apply( eDisplayTransform_AgX, RISEPel( 120.0, 24.0, 0.6 ) );
    assert( fireLow.r > fireLow.g && fireLow.g > fireLow.b );
    assert( fireMid.r > fireMid.g && fireMid.g > fireMid.b && fireMid.b > 0.06 );
    assert( firePeak.r >= firePeak.g && firePeak.g >= firePeak.b );
    // Peak fire must roll off smoothly toward luminous warm white (blue lifted > 0.5)
    assert( firePeak.b > 0.50 );
    assert( firePeak.r <= 1.0 && firePeak.g <= 1.0 && firePeak.b <= 1.0 );
    std::cout << "  Passed!" << std::endl;
}

// ---- Hable (Uncharted 2): published reference values ----

static void TestHableReference()
{
    std::cout << "TestHableReference..." << std::endl;
    // Reference: pre-scale by 2, normalise by curve(11.2).
    auto curve = []( double v ) -> double {
        const double A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
        return ( ( v * (A * v + C * B) + D * E ) /
                 ( v * (A * v + B    ) + D * F ) ) - E / F;
    };
    auto ref = [&]( double x ) -> double {
        double y = curve( x * 2.0 ) / curve( 11.2 );
        if( y < 0 ) y = 0;
        if( y > 1 ) y = 1;
        return y;
    };

    const double samples[] = { 0.0, 0.18, 0.5, 1.0, 5.0 };
    for( double v : samples ) {
        const double got = Hable( v );
        const double want = ref( v );
        assert( IsClose( got, want, 1e-6 ) );
    }

    // Hable( 0 ) should be 0 (numerator collapses to 0 after E/F subtract).
    assert( IsClose( Hable( 0.0 ), 0.0, 1e-6 ) );

    std::cout << "  Passed!" << std::endl;
}

// ---- RISEPel-level: per-channel application is independent ----

static void TestPerChannelIndependence()
{
    std::cout << "TestPerChannelIndependence..." << std::endl;
    RISEPel input( 0.5, 1.0, 2.0 );
    RISEPel out = Apply( eDisplayTransform_Reinhard, input );
    assert( IsClose( out.r, 0.5 / 1.5 ) );
    assert( IsClose( out.g, 1.0 / 2.0 ) );
    assert( IsClose( out.b, 2.0 / 3.0 ) );
    std::cout << "  Passed!" << std::endl;
}

int Run()
{
    TestSanitiseUniform();
    TestNoneIdentity();
    TestReinhardFormula();
    TestACESReference();
    TestAgXScalar();
    TestAgXPrimaries();
    TestHableReference();
    TestPerChannelIndependence();
    std::cout << "All DisplayTransform tests passed!" << std::endl;
    return 0;
}

} // namespace Suite_DisplayTransformTest

// ============================================================================
//  Sub-suite: DisplayTransformWriterTest (from DisplayTransformWriterTest.cpp)
// ============================================================================
namespace Suite_DisplayTransformWriterTest {
// DisplayTransformWriterTest.cpp - Unit test for the writer wrapper.
// Verifies that the complete output ViewTransform is applied between
// source IRasterImage iteration and the inner writer receiving the pixel.
//
// Uses a recording mock writer that captures every WriteColor call.
// We then check the captured Rec.709-linear colours against the complete
// exposure, white-balance, target-primaries, and curve pipeline.



using namespace RISE;
using namespace RISE::Implementation;

static int gFailCount = 0;

static bool Check( const bool condition, const char* label )
{
    if( !condition ) {
        ++gFailCount;
        std::cerr << "FAIL: " << label << std::endl;
    }
    return condition;
}

static bool IsClose( double a, double b, double eps = 1e-6 )
{
    return std::fabs( a - b ) < eps;
}

// Mock writer that records every WriteColor call.  Provides
// reference-counting via Reference base.  Tracks BeginWrite /
// EndWrite to verify pass-through.
class RecordingWriter :
    public virtual IRasterImageWriter,
    public virtual Reference
{
public:
    struct Record { unsigned int x, y; RISEColor c; };

    unsigned int beginWidth = 0;
    unsigned int beginHeight = 0;
    int          beginCalls = 0;
    int          endCalls = 0;
    std::vector<Record> writes;

    void BeginWrite( const unsigned int width, const unsigned int height ) override
    {
        beginWidth = width;
        beginHeight = height;
        ++beginCalls;
    }

    void WriteColor( const RISEColor& c, const unsigned int x, const unsigned int y ) override
    {
        Record r;
        r.x = x; r.y = y; r.c = c;
        writes.push_back( r );
    }

    void EndWrite() override
    {
        ++endCalls;
    }
};

// ---- BeginWrite / EndWrite pass through unchanged ----

static void TestBeginEndPassThrough()
{
    std::cout << "TestBeginEndPassThrough..." << std::endl;
    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, /*EV*/ 0.0, eDisplayTransform_None );

    dt->BeginWrite( 17, 23 );
    dt->EndWrite();

    Check( mock->beginCalls == 1, "BeginWrite forwards exactly once" );
    Check( mock->beginWidth == 17, "BeginWrite forwards width" );
    Check( mock->beginHeight == 23, "BeginWrite forwards height" );
    Check( mock->endCalls == 1, "EndWrite forwards exactly once" );

    safe_release( dt );    // releases mock to refcount 1
    safe_release( mock );  // refcount 0 -> dtor
}

// ---- exposure = 0, transform = None: identity ----

static void TestIdentity()
{
    std::cout << "TestIdentity..." << std::endl;
    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, /*EV*/ 0.0, eDisplayTransform_None );

    RISEPel input( 0.25, 0.5, 1.5 );
    dt->WriteColor( RISEColor( input, /*alpha*/ 0.7 ), 4, 5 );

    if( Check( mock->writes.size() == 1, "identity emits one pixel" ) ) {
        const auto& w = mock->writes[0];
        Check( w.x == 4 && w.y == 5, "identity preserves coordinates" );
        Check( IsClose( w.c.base.r, 0.25 ), "identity preserves red" );
        Check( IsClose( w.c.base.g, 0.5 ), "identity preserves green" );
        Check( IsClose( w.c.base.b, 1.5 ), "identity preserves blue" );
        // Alpha must pass through unchanged (it's coverage, not radiance).
        Check( IsClose( w.c.a, 0.7 ), "identity preserves alpha" );
    }

    safe_release( dt );
    safe_release( mock );
}

// ---- exposure scales linearly before tone curve ----

static void TestExposureScaling()
{
    std::cout << "TestExposureScaling..." << std::endl;
    // EV +1 = 2x scaling.  With None curve, result must be 2x input.
    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, /*EV*/ 1.0, eDisplayTransform_None );

    dt->WriteColor( RISEColor( RISEPel( 0.1, 0.2, 0.3 ), 1.0 ), 0, 0 );
    if( Check( mock->writes.size() == 1, "positive exposure emits one pixel" ) ) {
        Check( IsClose( mock->writes[0].c.base.r, 0.2 ), "EV +1 scales red" );
        Check( IsClose( mock->writes[0].c.base.g, 0.4 ), "EV +1 scales green" );
        Check( IsClose( mock->writes[0].c.base.b, 0.6 ), "EV +1 scales blue" );
    }

    safe_release( dt );
    safe_release( mock );

    // EV -2 = 0.25x scaling.
    mock = new RecordingWriter;
    dt = new DisplayTransformWriter( *mock, -2.0, eDisplayTransform_None );
    dt->WriteColor( RISEColor( RISEPel( 1.0, 4.0, 8.0 ), 1.0 ), 0, 0 );
    if( Check( mock->writes.size() == 1, "negative exposure emits one pixel" ) ) {
        Check( IsClose( mock->writes[0].c.base.r, 0.25 ), "EV -2 scales red" );
        Check( IsClose( mock->writes[0].c.base.g, 1.0 ), "EV -2 scales green" );
        Check( IsClose( mock->writes[0].c.base.b, 2.0 ), "EV -2 scales blue" );
    }

    safe_release( dt );
    safe_release( mock );
}

// ---- exposure THEN curve: ordering check ----

static void TestExposureThenCurve()
{
    std::cout << "TestExposureThenCurve..." << std::endl;
    // EV +1 doubles input; Reinhard then maps it.
    // input 0.5, EV +1 -> 1.0 -> Reinhard(1.0) = 0.5
    // input 1.0, EV +1 -> 2.0 -> Reinhard(2.0) = 2/3
    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, 1.0, eDisplayTransform_Reinhard );

    dt->WriteColor( RISEColor( RISEPel( 0.5, 1.0, 0.0 ), 1.0 ), 0, 0 );
    if( Check( mock->writes.size() == 1, "exposure-plus-curve emits one pixel" ) ) {
        Check( IsClose( mock->writes[0].c.base.r, 0.5 ),
            "Reinhard receives exposed red" );
        Check( IsClose( mock->writes[0].c.base.g, 2.0/3.0 ),
            "Reinhard receives exposed green" );
        Check( IsClose( mock->writes[0].c.base.b, 0.0 ),
            "Reinhard preserves black" );
    }

    safe_release( dt );
    safe_release( mock );
}

// ---- ACES curve through wrapper matches direct call ----

static void TestACESThroughWrapper()
{
    std::cout << "TestACESThroughWrapper..." << std::endl;
    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, 0.0, eDisplayTransform_ACES );

    const double samples[] = { 0.18, 0.5, 1.0, 5.0 };
    for( size_t i = 0; i < sizeof(samples)/sizeof(samples[0]); ++i ) {
        const double x = samples[i];
        dt->WriteColor( RISEColor( RISEPel( x, x, x ), 1.0 ),
                        (unsigned)i, 0 );
        const double expected = DisplayTransforms::ACES( x );
        if( Check( mock->writes.size() == i+1u,
            "ACES emits one pixel per input" ) ) {
            Check( IsClose( mock->writes[i].c.base.r, expected ),
                "ACES wrapper matches direct red" );
            Check( IsClose( mock->writes[i].c.base.g, expected ),
                "ACES wrapper matches direct green" );
            Check( IsClose( mock->writes[i].c.base.b, expected ),
                "ACES wrapper matches direct blue" );
        }
    }

    safe_release( dt );
    safe_release( mock );
}

// ---- Reference counting holds inner writer alive ----

static void TestRefcountHoldsInner()
{
    std::cout << "TestRefcountHoldsInner..." << std::endl;
    RecordingWriter* mock = new RecordingWriter;
    // Initial refcount 1 (from new).
    Check( mock->refcount() == 1, "mock starts with one reference" );

    DisplayTransformWriter* dt = new DisplayTransformWriter(
        *mock, 0.0, eDisplayTransform_None );
    // Wrapper ctor must have addref'd mock.
    Check( mock->refcount() == 2, "wrapper retains inner writer" );

    // Releasing the wrapper must drop mock back to 1.
    safe_release( dt );
    Check( mock->refcount() == 1, "wrapper releases inner writer" );

    safe_release( mock );
}

static void TestCompleteViewTransformMatchesSharedPipeline()
{
    std::cout << "TestCompleteViewTransformMatchesSharedPipeline..." << std::endl;
    const float strengths[] = { 0.0f, 0.25f, 1.0f };
    for( const float strength : strengths ) {
        FrameStoreOutput::ViewTransform transform;
        transform.exposureEV = 0.5f;
        transform.whiteBalance._00 = 1.10;
        transform.whiteBalance._01 = 0.05;
        transform.whiteBalance._02 = 0.00;
        transform.whiteBalance._10 = 0.00;
        transform.whiteBalance._11 = 0.90;
        transform.whiteBalance._12 = 0.05;
        transform.whiteBalance._20 = 0.02;
        transform.whiteBalance._21 = 0.00;
        transform.whiteBalance._22 = 1.08;
        transform.toneCurve = eDisplayTransform_Reinhard;
        transform.toneCurveStrength = strength;

        RecordingWriter* mock = new RecordingWriter;
        DisplayTransformWriter* writer = new DisplayTransformWriter(
            *mock,transform,eColorSpace_sRGB );
        const RISEPel input(0.20,0.45,0.70);
        writer->WriteColor(RISEColor(input,0.6),0,0);

        const double exposure = std::pow(2.0,0.5);
        const double exposedR = input.r*exposure;
        const double exposedG = input.g*exposure;
        const double exposedB = input.b*exposure;
        const double balancedR = 1.10*exposedR + 0.05*exposedG;
        const double balancedG = 0.90*exposedG + 0.05*exposedB;
        const double balancedB = 0.02*exposedR + 1.08*exposedB;
        const double expectedR = (1.0-strength)*balancedR +
            strength*(balancedR/(1.0+balancedR));
        const double expectedG = (1.0-strength)*balancedG +
            strength*(balancedG/(1.0+balancedG));
        const double expectedB = (1.0-strength)*balancedB +
            strength*(balancedB/(1.0+balancedB));
        if( Check(mock->writes.size() == 1u,
            "complete transform emits one pixel") ) {
            Check(IsClose(mock->writes[0].c.base.r,expectedR),
                "complete transform matches shared red");
            Check(IsClose(mock->writes[0].c.base.g,expectedG),
                "complete transform matches shared green");
            Check(IsClose(mock->writes[0].c.base.b,expectedB),
                "complete transform matches shared blue");
            Check(IsClose(mock->writes[0].c.a,0.6),
                "complete transform preserves alpha");
        }

        safe_release(writer);
        safe_release(mock);
    }
}

static void TestROMMTargetPrimariesBranch()
{
    std::cout << "TestROMMTargetPrimariesBranch..." << std::endl;
    FrameStoreOutput::ViewTransform transform;
    transform.toneCurve = eDisplayTransform_Reinhard;
    transform.toneCurveStrength = 1.0f;

    RecordingWriter* mock = new RecordingWriter;
    DisplayTransformWriter* writer = new DisplayTransformWriter(
        *mock,transform,eColorSpace_ROMMRGB_Linear );
    const RISEPel input(0.20,0.45,0.70);
    writer->WriteColor(RISEColor(input,0.8),0,0);

    Rec709RGBPel rec709;
    rec709.r = input.r;
    rec709.g = input.g;
    rec709.b = input.b;
    const ROMMRGBPel romm = ColorUtils::Rec709RGBtoROMMRGB(rec709);
    ROMMRGBPel curved;
    curved.r = romm.r/(1.0+romm.r);
    curved.g = romm.g/(1.0+romm.g);
    curved.b = romm.b/(1.0+romm.b);
    const Rec709RGBPel expected = ColorUtils::ROMMRGBtoRec709RGB(curved);

    if( Check(mock->writes.size() == 1u,
        "ROMM transform emits one pixel") ) {
        Check(IsClose(mock->writes[0].c.base.r,expected.r),
            "ROMM target branch matches red");
        Check(IsClose(mock->writes[0].c.base.g,expected.g),
            "ROMM target branch matches green");
        Check(IsClose(mock->writes[0].c.base.b,expected.b),
            "ROMM target branch matches blue");
        Check(IsClose(mock->writes[0].c.a,0.8),
            "ROMM target branch preserves alpha");
    }

    safe_release(writer);
    safe_release(mock);
}

int Run()
{
    TestBeginEndPassThrough();
    TestIdentity();
    TestExposureScaling();
    TestExposureThenCurve();
    TestACESThroughWrapper();
    TestRefcountHoldsInner();
    TestCompleteViewTransformMatchesSharedPipeline();
    TestROMMTargetPrimariesBranch();
    if( gFailCount == 0 ) {
        std::cout << "All DisplayTransformWriter tests passed!" << std::endl;
    } else {
        std::cerr << gFailCount << " DisplayTransformWriter checks failed" << std::endl;
    }
    return gFailCount == 0 ? 0 : 1;
}

} // namespace Suite_DisplayTransformWriterTest

// ============================================================================
//  Sub-suite: FrameStoreColorMathTest (from FrameStoreColorMathTest.cpp)
// ============================================================================
namespace Suite_FrameStoreColorMathTest {
//////////////////////////////////////////////////////////////////////
//
//  NOTE 2026-07-30: the -ffast-math folding rationale referenced below is
//  historical -- macOS pairs -fno-finite-math-only since 2026-07-29.  The
//  assertions remain valid.  See CLAUDE.md.
//
//  FrameStoreColorMathTest.cpp - L0 regression gate for the FrameStore
//  output-side color math.
//
//  Coverage:
//    1. Transfer-function round trips: ApplyTransfer(Inverse(x)) ≈ x
//       for sRGB / PQ / HLG / Gamma2.2 / Linear, across a sweep of
//       inputs in each function's expected domain.
//    2. Sanitisation: NaN, +Inf, -Inf, and negative inputs all clamp
//       to 0 before any transfer.
//    3. ROMM-to-sRGB conversion parity: white-in stays white-out
//       (within numerical noise); pure-channel inputs land in the
//       expected target-channel positions.
//    4. ROMM-to-Display-P3 / BT.2020: composed transforms preserve
//       white-point invariant (D50 white in ROMM → D65 white in target).
//    5. Half-float (binary16) round-trips: every representable half is
//       a fixed point of HalfToFloat → FloatToHalf; subnormals + Inf +
//       NaN handled correctly.
//    6. ViewTransform pipeline: exposure scaling, identity matrix
//       fast-path, tone curve gating, integration of all stages.
//    7. TargetFormat info table: every enum value has a row, byte
//       counts are non-zero, alpha flag agrees with channel count.
//
//  The test is a standalone executable per the RISE convention; it
//  prints PASS / FAIL per assertion and returns non-zero on failure.
//
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::FrameStoreOutput;

namespace
{
	int gFailCount = 0;
	int gPassCount = 0;

	void Check( bool cond, const std::string& label )
	{
		if ( cond ) {
			++gPassCount;
		} else {
			++gFailCount;
			std::cerr << "FAIL: " << label << "\n";
		}
	}

	// Bit-pattern check (retained from pre-2026-07-29 -ffinite-math-only
	// for -Ofast resistance; matches the header note above).
	bool BitsIsNaN( double x )
	{
		uint64_t bits;
		std::memcpy(&bits, &x, sizeof(bits));
		const uint64_t expMask  = 0x7FF0000000000000ULL;
		const uint64_t mantMask = 0x000FFFFFFFFFFFFFULL;
		return ( bits & expMask ) == expMask && ( bits & mantMask ) != 0;
	}

	bool BitsIsFinite( double x )
	{
		uint64_t bits;
		std::memcpy(&bits, &x, sizeof(bits));
		const uint64_t expMask = 0x7FF0000000000000ULL;
		return ( bits & expMask ) != expMask;
	}

	// Construct IEEE 754 special values via bit pattern (avoids
	// SourceHygieneTest's forbidden numeric_limits NaN/Inf sentinels
	// and stays -Ofast-proof).
	double MakeDoubleFromBits( uint64_t bits )
	{
		double d;
		std::memcpy( &d, &bits, sizeof(d) );
		return d;
	}

	float MakeFloatFromBits( uint32_t bits )
	{
		float f;
		std::memcpy( &f, &bits, sizeof(f) );
		return f;
	}

	bool ApproxEq( double a, double b, double eps )
	{
		if ( !BitsIsFinite(a) || !BitsIsFinite(b) ) return BitsIsNaN(a) == BitsIsNaN(b);
		return std::fabs(a - b) <= eps;
	}

	// ─── Section 1: transfer round-trip ───────────────────────────
	void TestTransferRoundTrip()
	{
		// sRGB: encode then decode should land within 1e-12 across [0, 1].
		for ( double x = 0.0; x <= 1.0001; x += 0.05 ) {
			const double encoded = ApplyTransfer( TransferFunction::sRGB, x );
			const double back = ApplyTransferInverse( TransferFunction::sRGB, encoded );
			std::ostringstream os;
			os << "sRGB round-trip @ x=" << x << ": got " << back;
			Check( ApproxEq( back, x, 1e-12 ), os.str() );
		}

		// Linear: trivial identity for non-negative inputs.
		for ( double x = 0.0; x <= 100.0; x += 1.0 ) {
			const double encoded = ApplyTransfer( TransferFunction::Linear, x );
			const double back = ApplyTransferInverse( TransferFunction::Linear, encoded );
			std::ostringstream os;
			os << "Linear round-trip @ x=" << x;
			Check( ApproxEq( back, x, 1e-12 ), os.str() );
		}

		// PQ: round-trip across the scene-referred range [0, 100],
		// where 1.0 = SDR white, 100.0 = full HDR10 1000-nit peak.
		// Tolerance 1e-9 reflects the m1 = ~0.16 fractional power
		// roundtrip precision; PQ is well-conditioned in this range.
		for ( double x = 0.0; x <= 100.0; x += 5.0 ) {
			const double encoded = ApplyTransfer( TransferFunction::PQ_ST2084, x );
			const double back = ApplyTransferInverse( TransferFunction::PQ_ST2084, encoded );
			std::ostringstream os;
			os << "PQ round-trip @ x=" << x << ": got " << back;
			Check( ApproxEq( back, x, 1e-8 ), os.str() );
		}

		// PQ ceiling: scene-referred 100.0 should encode at 1.0
		// (10000 nits PQ peak).
		const double pqCeil = ApplyTransfer( TransferFunction::PQ_ST2084, 100.0 );
		Check( ApproxEq( pqCeil, 1.0, 1e-9 ),
			"PQ ceiling at 100.0 scene-referred = 1.0 PQ" );

		// PQ over-range clamps at 1.0 (no NaN, no >1.0 leak).
		const double pqOver = ApplyTransfer( TransferFunction::PQ_ST2084, 1000.0 );
		Check( pqOver <= 1.0 && std::isfinite( pqOver ),
			"PQ clamps over-range to ≤ 1.0" );

		// Gamma 2.2 round-trip on [0, 1].
		for ( double x = 0.0; x <= 1.0001; x += 0.05 ) {
			const double encoded = ApplyTransfer( TransferFunction::Gamma22, x );
			const double back = ApplyTransferInverse( TransferFunction::Gamma22, encoded );
			std::ostringstream os;
			os << "Gamma22 round-trip @ x=" << x;
			Check( ApproxEq( back, x, 1e-10 ), os.str() );
		}

		// HLG round-trip on [0, 12].
		for ( double x = 0.0; x <= 12.0; x += 0.5 ) {
			const double encoded = ApplyTransfer( TransferFunction::HLG, x );
			const double back = ApplyTransferInverse( TransferFunction::HLG, encoded );
			std::ostringstream os;
			os << "HLG round-trip @ x=" << x << ": got " << back;
			Check( ApproxEq( back, x, 1e-9 ), os.str() );
		}
	}

	// ─── Section 2: sanitisation ──────────────────────────────────
	void TestSanitisation()
	{
		// IEEE 754 binary64 special-value bit patterns.  See
		// MakeDoubleFromBits comment for why we don't use
		// std::numeric_limits here.
		const double inf = MakeDoubleFromBits( 0x7FF0000000000000ULL );
		const double nan = MakeDoubleFromBits( 0x7FF8000000000000ULL );
		const double neginf = MakeDoubleFromBits( 0xFFF0000000000000ULL );

		const TransferFunction fns[] = {
			TransferFunction::Linear, TransferFunction::sRGB,
			TransferFunction::PQ_ST2084, TransferFunction::HLG,
			TransferFunction::Gamma22
		};

		// All transfer functions EXCEPT Linear sanitise pathological
		// inputs (NaN/Inf/negative → 0).  Linear is true identity by
		// design (per L1 adversarial review P3): archival HDR paths
		// must preserve out-of-range values bit-identically.  The
		// sanitise responsibility shifts to the LDR-fixed
		// quantisation step in EncodePixel.
		// All transfer functions EXCEPT Linear sanitise pathological
		// inputs (NaN/Inf/negative → 0).  Linear is true identity by
		// design (per L1 adversarial review P3): archival HDR paths
		// must preserve out-of-range values bit-identically.  The
		// sanitise responsibility shifts to the LDR-fixed
		// quantisation step in EncodePixel.  End-to-end Inf/NaN
		// preservation is proven via FrameStoreTest's
		// TestHDRArchivalIdentity (the encode-pipeline path), which
		// is more meaningful than a function-call-level bit check
		// here (the latter is sensitive to how -O3 -flto -ffast-math
		// inlines the call site).
		for ( TransferFunction fn : fns ) {
			if ( fn == TransferFunction::Linear ) {
				// Linear is identity: finite negative passes through.
				// Pathological inputs are tested via the L1 archival
				// pipeline test, not here.
				Check( ApplyTransfer( fn, -1.0 ) == -1.0,
					"Linear: negative passes through (archival fidelity)" );
				continue;
			}
			Check( ApplyTransfer( fn, nan ) == 0.0,
				"transfer NaN → 0" );
			Check( ApplyTransfer( fn, inf ) == 0.0,
				"transfer +Inf → 0" );
			Check( ApplyTransfer( fn, neginf ) == 0.0,
				"transfer -Inf → 0" );
			Check( ApplyTransfer( fn, -1.0 ) == 0.0,
				"transfer negative → 0" );
		}
	}

	// ─── Section 3: RISEPel → target primaries ─────────────────────
	void TestPrimariesConversion()
	{
		// Post-Stage-B colour-space migration: RISEPel = Rec709RGBPel
		// (sRGB / BT.709 Linear D65).  ConvertPelToTargetPrimaries
		// takes RISEPel-linear input and emits the requested target
		// colour space's primaries.

		// IDENTITY: sRGB_Linear target is identity (RISEPel IS sRGB-
		// linear post Stage B).
		const struct { double r, g, b; } samples[] = {
			{ 0.0, 0.0, 0.0 },
			{ 1.0, 1.0, 1.0 },
			{ 0.5, 0.5, 0.5 },
			{ 0.123, 0.456, 0.789 },
			{ 1.0, 0.0, 0.0 },
			{ 0.0, 1.0, 0.0 },
			{ 0.0, 0.0, 1.0 },
			{ 2.5, 0.1, 4.0 },     // HDR-style sample
		};
		for ( const auto& s : samples ) {
			double r, g, b;
			ConvertPelToTargetPrimaries( FSColorSpace::sRGB_Linear,
				s.r, s.g, s.b, r, g, b );
			std::ostringstream os;
			os << "RISEPel(" << s.r << "," << s.g << "," << s.b
			   << ") → sRGB linear is identity";
			Check( r == s.r && g == s.g && b == s.b, os.str() );
		}

		// ROMM_Linear PARITY: ConvertPelToTargetPrimaries must match
		// ColorUtils::Rec709RGBtoROMMRGB byte-identically.  This is the
		// single source of truth for Rec.709→ROMM (Bradford D65→D50 +
		// matrix); any drift here would silently change L2/L3 PNG
		// output for ROMM-targeted archival formats.
		for ( const auto& s : samples ) {
			Rec709RGBPel rec709Pel; rec709Pel.r = s.r; rec709Pel.g = s.g; rec709Pel.b = s.b;
			const ROMMRGBPel ref = ColorUtils::Rec709RGBtoROMMRGB( rec709Pel );
			double r, g, b;
			ConvertPelToTargetPrimaries( FSColorSpace::ROMM_Linear,
				s.r, s.g, s.b, r, g, b );
			std::ostringstream os;
			os << "RISEPel(" << s.r << "," << s.g << "," << s.b
			   << ") → ROMM linear matches ColorUtils";
			Check( r == ref.r && g == ref.g && b == ref.b, os.str() );
		}

		// COLORIMETRIC INVARIANTS — independent of `ColorUtils` parity
		// so a self-consistent-but-wrong composite (e.g. multiplication
		// order reversed on both forward and inverse) is still caught.
		//
		// (i) White preservation: Rec.709 (1,1,1) is D65 white; ROMM
		// (1,1,1) is D50 white.  Under a Bradford chromatic adapt the
		// two map to each other.  The composite Rec709→ROMM must take
		// (1,1,1) to (1,1,1) — ANY non-trivial cross-channel mixing of
		// the white axis indicates the matrices were composed in the
		// wrong order or one of the source matrices is inverted.
		{
			Rec709RGBPel white709( 1.0, 1.0, 1.0 );
			const ROMMRGBPel whiteROMM = ColorUtils::Rec709RGBtoROMMRGB( white709 );
			Check( ApproxEq( whiteROMM.r, 1.0, 5e-3 ) &&
			       ApproxEq( whiteROMM.g, 1.0, 5e-3 ) &&
			       ApproxEq( whiteROMM.b, 1.0, 5e-3 ),
				"Rec.709 D65 white maps to ROMM D50 white (Bradford-adapt invariant)" );
		}
		{
			ROMMRGBPel whiteROMM( 1.0, 1.0, 1.0 );
			const Rec709RGBPel white709 = ColorUtils::ROMMRGBtoRec709RGB( whiteROMM );
			Check( ApproxEq( white709.r, 1.0, 5e-3 ) &&
			       ApproxEq( white709.g, 1.0, 5e-3 ) &&
			       ApproxEq( white709.b, 1.0, 5e-3 ),
				"ROMM D50 white maps to Rec.709 D65 white (Bradford-adapt invariant)" );
		}

		// (ii) Reference: known Rec.709 primary against the sequential
		// XYZ + Bradford path.  Rec.709 pure red (1, 0, 0) has XYZ
		// (0.4124, 0.2126, 0.0193) at D65.  Bradford to D50:
		// (0.4361, 0.2225, 0.0139).  Matrix D50→ROMM gives:
		//   r =  1.3460*0.4361 - 0.2556*0.2225 - 0.0511*0.0139 = 0.5293
		//   g = -0.5446*0.4361 + 1.5082*0.2225 + 0.0205*0.0139 = 0.0984
		//   b =  0.0   *0.4361 + 0.0   *0.2225 + 1.2123*0.0139 = 0.0169
		// These are the canonical ROMM-D50 coordinates of Rec.709 D65
		// pure red; tolerance accommodates the 4-decimal published
		// Bradford constants.
		{
			Rec709RGBPel red709( 1.0, 0.0, 0.0 );
			const ROMMRGBPel redROMM = ColorUtils::Rec709RGBtoROMMRGB( red709 );
			Check( ApproxEq( redROMM.r, 0.5293, 5e-3 ) &&
			       ApproxEq( redROMM.g, 0.0984, 5e-3 ) &&
			       ApproxEq( redROMM.b, 0.0169, 5e-3 ),
				"Rec.709 pure red → known ROMM coordinates (canonical reference)" );
		}

		// (iii) Round-trip: Rec.709 → ROMM → Rec.709 must reproduce
		// the input (within float noise).  Catches direction
		// confusions that white-preservation alone might miss.
		{
			const struct { double r, g, b; } rt[] = {
				{ 0.7, 0.2, 0.4 },
				{ 0.1, 0.6, 0.3 },
				{ 0.95, 0.05, 0.5 },
			};
			for ( const auto& s : rt ) {
				Rec709RGBPel in( s.r, s.g, s.b );
				const ROMMRGBPel mid = ColorUtils::Rec709RGBtoROMMRGB( in );
				const Rec709RGBPel out = ColorUtils::ROMMRGBtoRec709RGB( mid );
				std::ostringstream os;
				os << "Rec.709 → ROMM → Rec.709 round-trip preserves ("
				   << s.r << ", " << s.g << ", " << s.b << ")";
				Check( ApproxEq( out.r, s.r, 1e-3 ) &&
				       ApproxEq( out.g, s.g, 1e-3 ) &&
				       ApproxEq( out.b, s.b, 1e-3 ),
					os.str() );
			}
		}

		// Black is preserved exactly through every target.
		double r, g, b;
		ConvertPelToTargetPrimaries( FSColorSpace::DisplayP3_Linear,
			0.0, 0.0, 0.0, r, g, b );
		Check( r == 0.0 && g == 0.0 && b == 0.0,
			"RISEPel black → P3 black exact" );
		ConvertPelToTargetPrimaries( FSColorSpace::BT2020_Linear,
			0.0, 0.0, 0.0, r, g, b );
		Check( r == 0.0 && g == 0.0 && b == 0.0,
			"RISEPel black → BT.2020 black exact" );

		// Sanity check: P3 chain produces values close to the sRGB
		// chain since both share D65.  RISEPel(0.5,0.5,0.5) is neutral
		// in sRGB; in P3 it remains close to neutral.
		ConvertPelToTargetPrimaries( FSColorSpace::DisplayP3_Linear,
			0.5, 0.5, 0.5, r, g, b );
		double sr, sg, sb;
		ConvertPelToTargetPrimaries( FSColorSpace::sRGB_Linear,
			0.5, 0.5, 0.5, sr, sg, sb );
		Check( std::fabs( r - sr ) < 0.5 * std::fabs( sr ) + 1e-6,
			"RISEPel(.5) → P3 R within 50% of sRGB R" );

		// Pure sRGB-red through M_sRGB→P3 has R near 0.82, near-zero G/B.
		double pR, pG, pB;
		const double* m = GetPelToTargetMatrix( FSColorSpace::DisplayP3_Linear );
		ApplyMatrix3x3( m, 1.0, 0.0, 0.0, pR, pG, pB );
		Check( pR > 0.8 && pR < 1.0,    "sRGB red → P3 R near 0.82" );
		Check( pG > 0.0 && pG < 0.05,   "sRGB red → P3 G small positive" );
		Check( pB > 0.0 && pB < 0.05,   "sRGB red → P3 B small positive" );

		// Row-sum invariant: each row of M_sRGB→P3 sums to 1
		// (the white-point preservation property — feeding (1,1,1)
		// in produces (1,1,1) out, modulo numerical noise on the
		// last digit of the published constants).
		const double row0Sum = m[0] + m[1] + m[2];
		const double row1Sum = m[3] + m[4] + m[5];
		const double row2Sum = m[6] + m[7] + m[8];
		Check( ApproxEq( row0Sum, 1.0, 1e-6 ),
			"M_sRGB→P3 row 0 sums to 1 (white-point invariant)" );
		Check( ApproxEq( row1Sum, 1.0, 1e-6 ),
			"M_sRGB→P3 row 1 sums to 1 (white-point invariant)" );
		Check( ApproxEq( row2Sum, 1.0, 1e-6 ),
			"M_sRGB→P3 row 2 sums to 1 (white-point invariant)" );

		// Same for BT.2020 (BT.2087 published values).
		const double* m2 = GetPelToTargetMatrix( FSColorSpace::BT2020_Linear );
		const double r0 = m2[0] + m2[1] + m2[2];
		const double r1 = m2[3] + m2[4] + m2[5];
		const double r2 = m2[6] + m2[7] + m2[8];
		Check( ApproxEq( r0, 1.0, 1e-5 ), "M_sRGB→BT2020 row 0 sums to 1" );
		Check( ApproxEq( r1, 1.0, 1e-5 ), "M_sRGB→BT2020 row 1 sums to 1" );
		Check( ApproxEq( r2, 1.0, 1e-5 ), "M_sRGB→BT2020 row 2 sums to 1" );
	}

	// ─── Section 4: half-float round-trip ─────────────────────────
	void TestHalfFloatRoundTrip()
	{
		// Sweep representable halves; each must be a fixed point.
		// Use the *Bits variants (retained for -Ofast resistance and
		// exact bit-payload preservation across float->half->float):
		// (uint32_t in / out) which never let the value flow through a
		// `float`-typed temporary.  This is exactly the situation the
		// FloatBitsToHalf / HalfToFloatBits API exists for.
		int mismatches = 0;
		for ( uint32_t i = 0; i < 0x10000u; ++i ) {
			const uint16_t h = static_cast<uint16_t>( i );
			const uint32_t fBits = HalfToFloatBits( h );

			const uint32_t hExp = ( h >> 10 ) & 0x1Fu;
			const uint32_t hMantissa = h & 0x3FFu;
			if ( hExp == 0x1Fu && hMantissa != 0 ) {
				// NaN half → NaN float.  Verify via captured bits:
				// exp all 1s, mantissa nonzero.
				const bool isNaN = ( ( fBits & 0x7F800000u ) == 0x7F800000u )
				                && ( ( fBits & 0x007FFFFFu ) != 0u );
				if ( !isNaN ) {
					++mismatches;
					if ( mismatches <= 3 ) {
						std::cerr << "  half NaN failed: 0x" << std::hex << h
							<< " float bits=0x" << fBits << std::dec << "\n";
					}
				}
				continue;
			}

			const uint16_t back = FloatBitsToHalf( fBits );
			if ( h != back ) {
				++mismatches;
				if ( mismatches <= 3 ) {
					std::cerr << "  half round-trip mismatch: in=0x"
						<< std::hex << h << " float bits=0x" << fBits
						<< " back=0x" << back << std::dec << "\n";
				}
			}
		}
		std::ostringstream os;
		os << "half round-trip across all 65536 patterns (mismatches=" << mismatches << ")";
		Check( mismatches == 0, os.str() );

		// Spot checks on known constants.
		Check( FloatToHalf( 0.0f ) == 0x0000u, "half encode 0.0 = 0x0000" );
		Check( FloatToHalf( -0.0f ) == 0x8000u, "half encode -0.0 = 0x8000" );
		Check( FloatToHalf( 1.0f ) == 0x3C00u, "half encode 1.0 = 0x3C00" );
		Check( FloatToHalf( -1.0f ) == 0xBC00u, "half encode -1.0 = 0xBC00" );
		Check( FloatToHalf( 2.0f ) == 0x4000u, "half encode 2.0 = 0x4000" );

		// Float Inf survives.  Bit-construct rather than call
		// numeric_limits::infinity() (warns under -Wnan-infinity-disabled).
		const float inf = MakeFloatFromBits( 0x7F800000u );
		const float neginf = MakeFloatFromBits( 0xFF800000u );
		Check( FloatToHalf( inf ) == 0x7C00u, "half encode +Inf = 0x7C00" );
		Check( FloatToHalf( neginf ) == 0xFC00u, "half encode -Inf = 0xFC00" );

		// Float overflow → half-Inf.
		Check( FloatToHalf( 1e30f ) == 0x7C00u, "half encode 1e30f → +Inf" );
		Check( FloatToHalf( -1e30f ) == 0xFC00u, "half encode -1e30f → -Inf" );

		// Float NaN preserves NaN-ness.  Manufacture a NaN bit pattern
		// directly via memcpy (avoids SourceHygieneTest's NaN sentinel ban
		// and stays -Ofast-proof).
		uint32_t nanBits = 0x7FC00000u;  // canonical quiet NaN
		float nanFloat;
		std::memcpy( &nanFloat, &nanBits, sizeof(nanFloat) );
		const uint16_t nanH = FloatToHalf( nanFloat );
		Check( ( ( nanH >> 10 ) & 0x1Fu ) == 0x1Fu && ( nanH & 0x3FFu ) != 0,
			"half encode NaN preserves NaN-ness" );
	}

	// ─── Section 5: ViewTransform pipeline ────────────────────────
	void TestViewTransformPipeline()
	{
		// Post Stage-B colour-space migration: RISEPel = Rec709RGBPel,
		// so `FSColorSpace::sRGB_Linear` is the "identity to RISEPel"
		// target (the previous Stage-A test used `ROMM_Linear` which
		// was the legacy identity; that enum value now does a real
		// Rec.709→ROMM conversion).

		// Identity: pass through with no scaling.
		ViewTransform xf = ViewTransform::Identity();
		double r, g, b;
		ApplyViewTransformLinear( xf, FSColorSpace::sRGB_Linear, false,
			0.5, 0.25, 0.125, r, g, b );
		Check( r == 0.5 && g == 0.25 && b == 0.125,
			"Identity ViewTransform on RISEPel → unchanged" );

		// Exposure +1 EV doubles linear values.
		xf = ViewTransform::ForLDRDisplay( 1.0f, eDisplayTransform_None );
		ApplyViewTransformLinear( xf, FSColorSpace::sRGB_Linear, false,
			0.5, 0.25, 0.125, r, g, b );
		Check( ApproxEq( r, 1.0, 1e-15 ) &&
		       ApproxEq( g, 0.5, 1e-15 ) &&
		       ApproxEq( b, 0.25, 1e-15 ),
			"Exposure +1 EV doubles linear" );

		// Exposure -1 EV halves.
		xf = ViewTransform::ForLDRDisplay( -1.0f, eDisplayTransform_None );
		ApplyViewTransformLinear( xf, FSColorSpace::sRGB_Linear, false,
			0.5, 0.25, 0.125, r, g, b );
		Check( ApproxEq( r, 0.25, 1e-15 ) &&
		       ApproxEq( g, 0.125, 1e-15 ) &&
		       ApproxEq( b, 0.0625, 1e-15 ),
			"Exposure -1 EV halves linear" );

		// HDR-display preset has no tone curve regardless of applyToneCurve.
		xf = ViewTransform::ForHDRDisplay( 0.0f );
		Check( xf.toneCurve == eDisplayTransform_None,
			"ForHDRDisplay has no tone curve" );

		// LDR preset uses ACES by default.
		xf = ViewTransform::ForLDRDisplay();
		Check( xf.toneCurve == eDisplayTransform_ACES,
			"ForLDRDisplay defaults to ACES" );

		// Tone curve gated by applyToneCurve flag: when false,
		// LDR preset still passes through linearly.
		xf = ViewTransform::ForLDRDisplay( 0.0f, eDisplayTransform_ACES );
		ApplyViewTransformLinear( xf, FSColorSpace::sRGB_Linear, false,
			10.0, 10.0, 10.0, r, g, b );
		Check( ApproxEq( r, 10.0, 1e-12 ),
			"applyToneCurve=false skips ACES even when curve set" );

		// With applyToneCurve=true, ACES compresses 10.0 to ≤ 1.
		ApplyViewTransformLinear( xf, FSColorSpace::sRGB_Linear, true,
			10.0, 10.0, 10.0, r, g, b );
		Check( r > 0.0 && r <= 1.0,
			"applyToneCurve=true with ACES compresses 10.0 to ≤ 1" );
	}

	// ─── Section 6: TargetFormat info table ───────────────────────
	void TestTargetFormatTable()
	{
		// Every enum value must have a non-zero info row.
		for ( uint32_t i = 0; i < static_cast<uint32_t>( TargetFormat::COUNT ); ++i ) {
			const TargetFormat fmt = static_cast<TargetFormat>( i );
			const TargetFormatInfo& info = GetTargetFormatInfo( fmt );
			std::ostringstream os;
			os << "Format[" << i << "] (" << ( info.name ? info.name : "?" ) << ")";
			Check( info.bytesPerPixel > 0, os.str() + " bytesPerPixel > 0" );
			Check( info.channelCount == 3 || info.channelCount == 4,
				os.str() + " channelCount in {3,4}" );
			Check( info.hasAlpha == ( info.channelCount == 4 ),
				os.str() + " hasAlpha matches channelCount" );
			Check( info.name != nullptr, os.str() + " name non-null" );
		}

		// Spot check: RGBA8_sRGB is 4 bpp.
		Check( GetTargetFormatInfo( TargetFormat::RGBA8_sRGB ).bytesPerPixel == 4,
			"RGBA8_sRGB = 4 bpp" );
		// RGBA32F_Linear is 16 bpp.
		Check( GetTargetFormatInfo( TargetFormat::RGBA32F_Linear ).bytesPerPixel == 16,
			"RGBA32F_Linear = 16 bpp" );
		// RGB32F_Linear is 12 bpp (no alpha).
		Check( GetTargetFormatInfo( TargetFormat::RGB32F_Linear ).bytesPerPixel == 12,
			"RGB32F_Linear = 12 bpp" );

		// LDR-fixed flag: RGBA8_sRGB is LDR; RGBA32F_Linear is not.
		Check( GetTargetFormatInfo( TargetFormat::RGBA8_sRGB ).isLDRFixed,
			"RGBA8_sRGB.isLDRFixed = true" );
		Check( !GetTargetFormatInfo( TargetFormat::RGBA32F_Linear ).isLDRFixed,
			"RGBA32F_Linear.isLDRFixed = false" );
		Check( !GetTargetFormatInfo( TargetFormat::RGBA16F_ExtendedLinearSRGB ).isLDRFixed,
			"RGBA16F_ExtendedLinearSRGB.isLDRFixed = false (HDR display)" );

		// Total-bytes math.
		Check( TargetFormatTotalBytes( TargetFormat::RGBA8_sRGB, 100, 50 ) == 20000u,
			"100x50 RGBA8 = 20000 bytes" );
		Check( TargetFormatTotalBytes( TargetFormat::RGBA8_sRGB, 0, 50 ) == 0u,
			"0 width = 0 bytes" );
	}
}

int Run()
{
	std::cout << "FrameStoreColorMathTest L0 — output-side color math\n";
	std::cout << "----------------------------------------------------\n";

	TestTransferRoundTrip();
	TestSanitisation();
	TestPrimariesConversion();
	TestHalfFloatRoundTrip();
	TestViewTransformPipeline();
	TestTargetFormatTable();

	std::cout << "----------------------------------------------------\n";
	std::cout << "passed " << gPassCount << ", failed " << gFailCount << "\n";
	return gFailCount == 0 ? 0 : 1;
}

} // namespace Suite_FrameStoreColorMathTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "DisplayTransformTest") == 0) {
		++ran;
		std::printf("\n--- [DisplayTransformTest] ---\n");
		const int rc = Suite_DisplayTransformTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite DisplayTransformTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "DisplayTransformWriterTest") == 0) {
		++ran;
		std::printf("\n--- [DisplayTransformWriterTest] ---\n");
		const int rc = Suite_DisplayTransformWriterTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite DisplayTransformWriterTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "FrameStoreColorMathTest") == 0) {
		++ran;
		std::printf("\n--- [FrameStoreColorMathTest] ---\n");
		const int rc = Suite_FrameStoreColorMathTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite FrameStoreColorMathTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== DisplayTransformSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
