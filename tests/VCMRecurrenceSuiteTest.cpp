//////////////////////////////////////////////////////////////////////
//
//  VCMRecurrenceSuiteTest.cpp
//  Consolidated VCM recurrence, spectral recurrence, eye/light post-pass, and vertex store tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include "../src/Library/Shaders/VCMIntegrator.h"
#include "../src/Library/Shaders/BDPTVertex.h"
#include "../src/Library/Utilities/BDPTUtilities.h"
#include <algorithm>
#include <cstdlib>
#include <set>
#include "../src/Library/Shaders/VCMLightVertexStore.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Shaders/VCMRecurrence.h"
#include "../src/Library/Utilities/Color/RGBSpectra.h"

// ============================================================================
//  Sub-suite: VCMEyePostPassTest (from VCMEyePostPassTest.cpp)
// ============================================================================
namespace Suite_VCMEyePostPassTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMEyePostPassTest.cpp - Unit tests for
//    VCMIntegrator::ConvertEyeSubpath.
//
//    Hand-builds a synthetic BDPTVertex array representing a
//    canonical 2-bounce eye subpath, runs the converter, and
//    asserts the emitted VCMMisQuantities match hand-computed
//    values from the SmallVCM recurrence.
//
//    All positions / normals are chosen so every cosine is 1.0
//    and all distances are integers.  Every field on BDPTVertex
//    is explicit, so the expected values depend only on the
//    recurrence formulas.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static inline bool ApproxEqual( Scalar a, Scalar b, Scalar tol = 1e-9 )
{
	const Scalar d = a - b;
	return ( d < 0 ? -d : d ) <= tol;
}

static void CheckClose( Scalar actual, Scalar expected, Scalar tol, const char* label )
{
	if( ApproxEqual( actual, expected, tol ) ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s (expected %.12g, got %.12g)\n", label, (double)expected, (double)actual );
	}
}

static void Check( bool cond, const char* label )
{
	if( cond ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s\n", label );
	}
}

//
// Test 1: Canonical 2-bounce eye subpath on the +x axis.
//
//   v[0] = CAMERA at (0,0,0), normal (+x)
//   v[1] = SURFACE at (2,0,0), normal (-x)
//   v[2] = SURFACE at (5,0,0), normal (-x)
//
// Chosen BDPT fields:
//   v[0].pdfFwd                  = 1.0   (BDPT's camera convention)
//   v[0].emissionPdfW            = 2.0   (cameraPdfW)
//   v[0].cosAtGen                = 1.0
//   v[0].pdfRev                  = 0.3   (set retroactively by BDPT)
//   v[1].pdfFwd (area at v[1])   = 0.1
//   v[1].cosAtGen                = 1.0
//   v[1].pdfRev                  = 0.5   (unused — no v[3])
//   v[2].pdfFwd                  = 0.2
//   v[2].cosAtGen                = 1.0
//
// norm: W=100, H=100, r=0 => mLightSubPathCount=10000, VM factors 0.
//
static void TestTwoBounceDiffuseEye()
{
	printf( "Test 1: 2-bounce axis-aligned diffuse eye path\n" );

	std::vector<BDPTVertex> verts;

	// v[0] CAMERA
	{
		BDPTVertex v;
		v.type = BDPTVertex::CAMERA;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.pdfRev = 0.3;
		v.emissionPdfW = 2.0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[1] SURFACE
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 2, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.pdfRev = 0.5;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[2] SURFACE
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 5, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.2;
		v.pdfRev = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<VCMMisQuantities> outMis;
	VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );

	Check( outMis.size() == 3, "size: parallel to input" );
	if( outMis.size() != 3 ) {
		return;
	}

	//
	// v[0] expected (InitCamera with cameraPdfW = 2.0):
	//   dVCM = mLightSubPathCount / cameraPdfW = 10000 / 2 = 5000
	//   dVC  = 0
	//   dVM  = 0
	//
	CheckClose( outMis[0].dVCM, 5000.0, 1e-9, "v[0] dVCM" );
	CheckClose( outMis[0].dVC,  0.0, 1e-15, "v[0] dVC" );
	CheckClose( outMis[0].dVM,  0.0, 1e-15, "v[0] dVM" );

	//
	// v[1] expected (geometric update with distSq=4, cos=1):
	//   dVCM : 5000 * 4 / 1 = 20000
	//   dVC  : 0 / 1 = 0
	//   dVM  : 0 / 1 = 0
	//
	CheckClose( outMis[1].dVCM, 20000.0, 1e-9, "v[1] dVCM" );
	CheckClose( outMis[1].dVC,  0.0, 1e-15, "v[1] dVC" );
	CheckClose( outMis[1].dVM,  0.0, 1e-15, "v[1] dVM" );

	//
	// v[2] expected:
	//   BSDF update at v[1] with:
	//     cosThetaOut   = 1
	//     bsdfDirPdfW   = 0.2 * 9 / 1 = 1.8
	//     bsdfRevPdfW   = 0.3 * 4 / 1 = 1.2
	//   factor = 1 / 1.8
	//
	//   factor = 1 / 1.8
	//   dVC  = (1/1.8) * (0*1.2 + 20000 + 0)      = 20000/1.8
	//   dVM  = (1/1.8) * (0*1.2 + 20000*0 + 1)    = 1/1.8
	//   dVCM = 1/1.8
	//   Geometric update at v[2] (distSq=9, cos=1):
	//     dVCM' = (1/1.8) * 9 = 5
	//     dVC'  = (20000/1.8) / 1 = 20000/1.8
	//     dVM'  = (1/1.8)  / 1 = 1/1.8
	//
	const Scalar expDVCM = 5.0;
	const Scalar expDVC  = 20000.0 / 1.8;
	const Scalar expDVM  = 1.0 / 1.8;
	CheckClose( outMis[2].dVCM, expDVCM, 1e-9, "v[2] dVCM" );
	CheckClose( outMis[2].dVC,  expDVC,  1e-9, "v[2] dVC" );
	CheckClose( outMis[2].dVM,  expDVM,  1e-9, "v[2] dVM" );
}

//
// Test 2: Specular vertex in the middle.  Non-emitting (no store),
// but the recurrence still zeros dVCM and scales dVC/dVM by
// cosThetaOut at the specular step.
//
static void TestSpecularInMiddle()
{
	printf( "Test 2: Specular vertex update\n" );

	std::vector<BDPTVertex> verts;

	// v[0] CAMERA
	{
		BDPTVertex v;
		v.type = BDPTVertex::CAMERA;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.pdfRev = 0.1;
		v.emissionPdfW = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[1] SURFACE (specular)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 1.0;    // delta sample treated as 1
		v.pdfRev = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = true;
		v.isConnectible = false;
		verts.push_back( v );
	}

	// v[2] SURFACE (diffuse)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 4, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.5;
		v.pdfRev = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<VCMMisQuantities> outMis;
	VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );

	Check( outMis.size() == 3, "specular: size 3" );

	//
	// After init at camera:      dVCM = 10000/1 = 10000, dVC=0, dVM=0
	// Geometric at v[1] (distSq=1, cos=1):
	//   dVCM = 10000 * 1 / 1 = 10000
	//   dVC  = 0
	//   dVM  = 0
	//
	CheckClose( outMis[1].dVCM, 10000.0, 1e-9, "v[1] dVCM after geo" );
	CheckClose( outMis[1].dVC,  0.0, 1e-15, "v[1] dVC" );
	CheckClose( outMis[1].dVM,  0.0, 1e-15, "v[1] dVM" );

	//
	// BSDF update at v[1], specular branch:
	//   dVCM = 0
	//   dVC *= cosThetaOut = 1   -> stays 0
	//   dVM *= cosThetaOut       -> stays 0
	// Geometric update at v[2] (distSq=9, cos=1):
	//   dVCM = 0 * 9 / 1 = 0
	//   dVC  = 0 / 1 = 0
	//   dVM  = 0 / 1 = 0
	//
	CheckClose( outMis[2].dVCM, 0.0, 1e-15, "v[2] dVCM (specular collapsed)" );
	CheckClose( outMis[2].dVC,  0.0, 1e-15, "v[2] dVC" );
	CheckClose( outMis[2].dVM,  0.0, 1e-15, "v[2] dVM" );
}

//
// Test 3: Degenerate inputs.
//
static void TestDegenerateInputs()
{
	printf( "Test 3: Degenerate inputs\n" );

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	// Empty path: outMis stays empty.
	{
		std::vector<BDPTVertex> verts;
		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );
		Check( outMis.empty(), "empty path: no output" );
	}

	// Malformed: root not CAMERA.
	{
		std::vector<BDPTVertex> verts;
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.cosAtGen = 1.0;
		verts.push_back( v );
		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );
		Check( outMis.empty(), "malformed root: cleared" );
	}

	// Single camera vertex: InitCamera fills outMis[0], nothing else.
	{
		std::vector<BDPTVertex> verts;
		BDPTVertex v;
		v.type = BDPTVertex::CAMERA;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 0, 0, 1 );
		v.pdfFwd = 1.0;
		v.emissionPdfW = 4.0;
		v.cosAtGen = 1.0;
		verts.push_back( v );

		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );
		Check( outMis.size() == 1, "lone camera: size 1" );
		if( outMis.size() == 1 ) {
			CheckClose( outMis[0].dVCM, 10000.0 / 4.0, 1e-9, "lone camera: dVCM" );
			CheckClose( outMis[0].dVC, 0.0, 1e-15, "lone camera: dVC" );
			CheckClose( outMis[0].dVM, 0.0, 1e-15, "lone camera: dVM" );
		}
	}
}

//
// Test 4: Parallel-array indexing is preserved even when a medium
// vertex sits in the middle of the subpath.
//
static void TestMediumPreservesIndex()
{
	printf( "Test 4: Medium vertex preserves indexing\n" );

	std::vector<BDPTVertex> verts;

	// v[0] CAMERA
	{
		BDPTVertex v;
		v.type = BDPTVertex::CAMERA;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.emissionPdfW = 1.0;
		v.cosAtGen = 1.0;
		verts.push_back( v );
	}

	// v[1] MEDIUM (cosAtGen = 0 sentinel)
	{
		BDPTVertex v;
		v.type = BDPTVertex::MEDIUM;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( 0, 0, 1 );
		v.pdfFwd = 0.3;
		v.cosAtGen = 0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[2] SURFACE
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 3, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<VCMMisQuantities> outMis;
	VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );

	Check( outMis.size() == 3, "medium: size 3 (parallel to input)" );
	if( outMis.size() != 3 ) {
		return;
	}
	// outMis[1] is filled (carry-through of v[0] state — medium is a skip).
	// outMis[2] is the SURFACE entry — note that the geometric
	// update uses distance from v[1] (the medium vertex) not v[0],
	// because mkVector3 in ConvertEyeSubpath always steps from the
	// previous array entry regardless of its type.  This is the
	// documented approximation: medium traversal is not corrected.
	// The TEST just asserts that indexing is preserved and no
	// NaNs leak — we don't assert exact numeric values at v[2]
	// across a medium vertex.
	Check( outMis[0].dVCM == outMis[1].dVCM, "medium: dVCM carries through" );
	Check( outMis[0].dVC == outMis[1].dVC, "medium: dVC carries through" );
}

//
// Test 5: the BSSRDF / random-walk jump is an MIS BARRIER (DL-317).
// At the entry vertex nothing on the far side of the jump is a
// strategy, so dVCM = dVC = dVM = 0 (pre-DL-317: dVCM = 1/pdfSurface,
// reserving the connection ACROSS the jump).  One vertex later, a
// CONNECTIBLE (diffusion) entry gives the ordinary onward update of that
// zero state: dVCM = 1/p_w (NEE / connection at the entry), dVC =
// (cos/p_w) * eta_VM (merge at the entry; 0 with VM off), dVM = cos/p_w.
// A NON-connectible (random-walk) entry supports none of those, so the
// next vertex reserves nothing.
//
static void TestBSSRDFEntryAreaPdf()
{
	printf( "Test 5: BSSRDF / random-walk entry is an MIS barrier (DL-317)\n" );

	std::vector<BDPTVertex> verts;

	{
		BDPTVertex v;
		v.type = BDPTVertex::CAMERA;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.emissionPdfW = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = true;
		v.isConnectible = true;
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 2, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.25;
		v.cosAtGen = 0.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.isBSSRDFEntry = true;
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 3, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.5;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<VCMMisQuantities> outMis;
	VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );

	Check( outMis.size() == 4, "bssrdf: size 4" );
	if( outMis.size() != 4 ) {
		return;
	}
	CheckClose( outMis[2].dVCM, 0.0, 1e-15, "bssrdf: no MIS state at the entry (DL-317; was 1/pdfSurface = 4)" );
	CheckClose( outMis[2].dVC, 0.0, 1e-15, "bssrdf: dVC zero at the entry" );
	CheckClose( outMis[2].dVM, 0.0, 1e-15, "bssrdf: dVM zero at the entry" );
	CheckClose( outMis[3].dVCM, 2.0, 1e-12, "bssrdf: onward cosine PDF reaches next vertex" );
	CheckClose( outMis[3].dVC, 0.0, 1e-15, "bssrdf: no connection across the jump reserved (DL-317; was 8)" );
	CheckClose( outMis[3].dVM, 2.0, 1e-12, "bssrdf: merge at the entry reserved, cos/p_w" );

	// A NON-connectible entry: delta, no area density.  This was every
	// random-walk entry's shape until DL-375 made random-walk entries
	// connectible (Sw = RandomWalkEntryBSDF; the generator now emits the
	// diffusion shape above for both); the recurrence must still keep a
	// non-connectible entry closed.
	verts[2].isDelta = true;
	verts[2].isConnectible = false;
	verts[2].pdfFwd = 0.0;
	VCMIntegrator::ConvertEyeSubpath( verts, norm, outMis );
	Check( outMis.size() == 4, "non-connectible entry: size 4" );
	if( outMis.size() != 4 ) {
		return;
	}
	CheckClose( outMis[2].dVCM, 0.0, 1e-15, "non-connectible entry: no MIS state at the entry" );
	CheckClose( outMis[3].dVCM, 0.0, 1e-15, "non-connectible entry: no NEE / connection at it (DL-317; was 2)" );
	CheckClose( outMis[3].dVC, 0.0, 1e-15, "non-connectible entry: dVC zero after the entry" );
	CheckClose( outMis[3].dVM, 0.0, 1e-15, "non-connectible entry: no merge at it (DL-317; was 2)" );
}

//////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////
int Run()
{
	printf( "=== VCM Eye Post-Pass Unit Test ===\n" );

	TestTwoBounceDiffuseEye();
	TestSpecularInMiddle();
	TestDegenerateInputs();
	TestMediumPreservesIndex();
	TestBSSRDFEntryAreaPdf();

	printf( "\nPassed: %d\nFailed: %d\n", g_pass, g_fail );
	if( g_fail > 0 ) {
		printf( "*** TEST SUITE FAILED ***\n" );
		return 1;
	}
	printf( "All tests passed.\n" );
	return 0;
}

} // namespace Suite_VCMEyePostPassTest

// ============================================================================
//  Sub-suite: VCMLightPostPassTest (from VCMLightPostPassTest.cpp)
// ============================================================================
namespace Suite_VCMLightPostPassTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMLightPostPassTest.cpp - Unit tests for
//    VCMIntegrator::ConvertLightSubpath.
//
//    Hand-builds a synthetic BDPTVertex array representing a
//    canonical 2-bounce light subpath, runs the converter, and
//    asserts the emitted LightVertex records carry the exact
//    dVCM/dVC/dVM values computed by hand from the SmallVCM
//    recurrence.
//
//    All positions / normals are chosen so every cosine is 1.0
//    and all distances are integers.  Every field on BDPTVertex
//    is explicit, so the expected values depend only on the
//    recurrence formulas, not on scene / sampler / renderer state.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static inline bool ApproxEqual( Scalar a, Scalar b, Scalar tol = 1e-9 )
{
	const Scalar d = a - b;
	return ( d < 0 ? -d : d ) <= tol;
}

static void CheckClose( Scalar actual, Scalar expected, Scalar tol, const char* label )
{
	if( ApproxEqual( actual, expected, tol ) ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s (expected %.12g, got %.12g)\n", label, (double)expected, (double)actual );
	}
}

static void Check( bool cond, const char* label )
{
	if( cond ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s\n", label );
	}
}

//
// Build a canonical 2-bounce light subpath on the +x axis with
// outward-facing normals.  All cosines collapse to 1.0 so the
// expected dVCM/dVC/dVM values are expressible as exact rationals.
//
//   v[0] = LIGHT at (0,0,0), normal (+x)
//   v[1] = SURFACE at (2,0,0), normal (-x)  (faces the light)
//   v[2] = SURFACE at (5,0,0), normal (-x)  (faces v[1])
//
// Distances:
//   v[0] -> v[1] : distSq = 4
//   v[1] -> v[2] : distSq = 9
//
// Chosen BDPT fields:
//   v[0].pdfFwd (= directPdfA)           = 0.25
//   v[0].emissionPdfW                    = 0.125
//   v[0].cosAtGen (= cosLight)           = 1.0
//   v[0].pdfRev                          = 0.3  (set retroactively)
//   v[1].pdfFwd (area measure at v[1])   = 0.1
//   v[1].cosAtGen                        = 1.0
//   v[1].pdfRev                          = 0.5  (unused, v[3] doesn't exist)
//   v[1].throughput                      = (4,4,4)
//   v[2].pdfFwd                          = 0.2
//   v[2].cosAtGen                        = 1.0
//   v[2].throughput                      = (7,7,7)
//
// And we use norm with merge radius 0 so mMisVmWeightFactor and
// mMisVcWeightFactor are both 0 — the recurrence collapses to the
// pure-VC form and the arithmetic stays tractable.
//
static void TestTwoBounceDiffuseAllCosinesOne()
{
	printf( "Test 1: 2-bounce axis-aligned diffuse path\n" );

	std::vector<BDPTVertex> verts;

	// v[0]: LIGHT
	{
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 0.25;
		v.pdfRev = 0.3;
		v.emissionPdfW = 0.125;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 1, 1, 1 );
		verts.push_back( v );
	}

	// v[1]: SURFACE
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 2, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.pdfRev = 0.5;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 4, 4, 4 );
		verts.push_back( v );
	}

	// v[2]: SURFACE
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 5, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.2;
		v.pdfRev = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 7, 7, 7 );
		verts.push_back( v );
	}

	// Merge radius 0 => mMisVmWeightFactor = 0, mMisVcWeightFactor = 0,
	// which collapses the recurrence to pure-VC arithmetic.
	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );
	Check( norm.mMisVmWeightFactor == 0 && norm.mMisVcWeightFactor == 0,
		"norm: VM factors zero with r=0" );

	std::vector<LightVertex> out;
	VCMIntegrator::ConvertLightSubpath( verts, norm, out );

	// Two LightVertex records expected: v[1] and v[2], both non-delta
	// SURFACE vertices.  v[0] is the light endpoint and is never
	// stored.
	Check( out.size() == 2, "emit: two LightVertex records" );
	if( out.size() != 2 ) {
		return;
	}

	//
	// Hand-compute the expected dVCM/dVC/dVM at v[1] after the
	// geometric update.
	//
	//   InitLight(directPdfA=0.25, emissionPdfW=0.125, cosLight=1,
	//             finite, !delta, norm):
	//     dVCM = 0.25/0.125 = 2
	//     dVC  = 1/0.125    = 8
	//     dVM  = 8 * 0 = 0
	//
	//   Geometric update at v[1]: distSq=4, cos=1, gate=true:
	//     dVCM : 2 * 4 / 1 = 8
	//     dVC  : 8 / 1     = 8
	//     dVM  : 0 / 1     = 0
	//
	CheckClose( out[0].mis.dVCM, 8.0, 1e-12, "v[1] dVCM" );
	CheckClose( out[0].mis.dVC,  8.0, 1e-12, "v[1] dVC"  );
	CheckClose( out[0].mis.dVM,  0.0, 1e-12, "v[1] dVM"  );

	// LightVertex geometry / metadata at v[1]
	Check( out[0].ptPosition.x == 2 && out[0].ptPosition.y == 0 && out[0].ptPosition.z == 0,
		"v[1] position" );
	Check( out[0].normal.x == -1, "v[1] normal" );
	CheckClose( out[0].wi.x, 1.0, 1e-15, "v[1] wi.x (prev->this)" );
	CheckClose( out[0].wi.y, 0.0, 1e-15, "v[1] wi.y" );
	CheckClose( out[0].wi.z, 0.0, 1e-15, "v[1] wi.z" );
	CheckClose( out[0].throughput[0], 4.0, 1e-15, "v[1] throughput" );
	Check( out[0].pathLength == 1, "v[1] pathLength" );
	Check( ( out[0].flags & kLVF_IsConnectible ) != 0, "v[1] flagged connectible" );
	Check( ( out[0].flags & kLVF_IsDelta ) == 0, "v[1] not flagged delta" );

	//
	// Hand-compute the BSDF-sampling update at v[1] (preparing for v[2]).
	//
	//   cosThetaOut at v[1] for direction to v[2] = |(-1,0,0)·(1,0,0)| = 1
	//   bsdfDirPdfW_out = v[2].pdfFwd * distSq(v1→v2) / v[2].cosAtGen
	//                    = 0.2 * 9 / 1 = 1.8
	//   cosAtPrevOutgoing = |v[0].normal·(1,0,0)| = |(1,0,0)·(1,0,0)| = 1
	//   bsdfRevPdfW_out  = v[0].pdfRev * distSq(v0→v1) / cosAtPrevOutgoing
	//                    = 0.3 * 4 / 1 = 1.2
	//
	//   factor = cosThetaOut / bsdfDirPdfW_out = 1 / 1.8
	//
	//   dVC  = factor * (dVC_old*pRev + dVCM_old + 0) = (1/1.8) * (8*1.2 + 8) = (1/1.8)*17.6 = 9.777...
	//   dVM  = factor * (dVM_old*pRev + dVCM_old*0 + 1) = (1/1.8) * 1
	//   dVCM = 1/1.8
	//
	//   Geometric update at v[2]: distSq=9, cos=1:
	//     dVCM' = (1/1.8) * 9 = 5
	//     dVC'  = 9.777.. / 1 = 9.777..
	//     dVM'  = (1/1.8) / 1 = 0.555..
	//
	const Scalar expDVC_v2 = ( Scalar( 1 ) / 1.8 ) * ( 8.0 * 1.2 + 8.0 );
	const Scalar expDVM_v2 = ( Scalar( 1 ) / 1.8 );
	const Scalar expDVCM_v2 = 5.0;
	CheckClose( out[1].mis.dVCM, expDVCM_v2, 1e-12, "v[2] dVCM" );
	CheckClose( out[1].mis.dVC,  expDVC_v2,  1e-12, "v[2] dVC"  );
	CheckClose( out[1].mis.dVM,  expDVM_v2,  1e-12, "v[2] dVM"  );

	Check( out[1].pathLength == 2, "v[2] pathLength" );
}

//
// Test 2: Delta vertex in the middle.  A specular bounce zeros
// dVCM and multiplies dVC/dVM by cosThetaOut only.  Here we place
// a delta vertex between two diffuse surface vertices so we can
// watch the specular branch fire and confirm it doesn't emit a
// LightVertex for the delta vertex itself.
//
static void TestDeltaVertexInMiddle()
{
	printf( "Test 2: Delta vertex in middle\n" );

	std::vector<BDPTVertex> verts;

	// v[0]: LIGHT
	{
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 0.5;
		v.pdfRev = 0.1;
		v.emissionPdfW = 0.25;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[1]: SURFACE (non-delta)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.25;
		v.pdfRev = 0.1;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 2, 2, 2 );
		verts.push_back( v );
	}

	// v[2]: SURFACE (delta / specular)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 3, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.pdfRev = 0.1;
		v.cosAtGen = 1.0;
		v.isDelta = true;		// specular!
		v.isConnectible = false;	// delta lobe
		v.throughput = RISEPel( 5, 5, 5 );
		verts.push_back( v );
	}

	// v[3]: SURFACE (non-delta again)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 7, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.pdfRev = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 3, 3, 3 );
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<LightVertex> out;
	VCMIntegrator::ConvertLightSubpath( verts, norm, out );

	// Only v[1] and v[3] should be emitted (v[0]=LIGHT, v[2]=delta).
	Check( out.size() == 2, "delta: only non-delta surfaces emitted" );
	if( out.size() < 2 ) {
		return;
	}
	Check( out[0].pathLength == 1, "delta: first emitted is v[1]" );
	Check( out[1].pathLength == 3, "delta: second emitted is v[3]" );

	Check( ( out[0].flags & kLVF_IsDelta ) == 0, "delta: v[1] not flagged delta" );
	Check( ( out[1].flags & kLVF_IsDelta ) == 0, "delta: v[3] not flagged delta" );

	// DL-470: without a step pool nothing points into one.
	Check( out[0].stepBase == kLightVertexNoSteps && out[1].stepBase == kLightVertexNoSteps,
		"steps: no pool -> stepBase is the sentinel" );

	// DL-470: with a pool, records 0..3 (the deepest stored vertex) are
	// appended, carry the recurrence's own stamped steps, and every stored
	// vertex points at record 0 of its subpath (here after one record a
	// previous subpath left in the same pool).
	{
		std::vector<LightVertex> out2;
		std::vector<VCMMisQuantities> mis2;
		std::vector<VCMStep> pool( 1 );
		VCMIntegrator::ConvertLightSubpath( verts, norm, out2, &mis2, false, &pool );
		Check( out2.size() == 2 && pool.size() == 5, "steps: records 0..3 appended" );
		if( out2.size() == 2 && pool.size() == 5 && mis2.size() == 4 ) {
			Check( out2[0].stepBase == 1 && out2[1].stepBase == 1, "steps: stepBase = the subpath's record 0" );
			bool same = true;
			for( int q = 0; q < 4; q++ ) {
				same = same && pool[1 + q].xf == static_cast<float>( mis2[q].xf ) &&
					pool[1 + q].xgVC == static_cast<float>( mis2[q].xgVC ) &&
					pool[1 + q].xgVM == static_cast<float>( mis2[q].xgVM );
			}
			Check( same, "steps: records carry the stamped (xf, xgVC, xgVM)" );
			Check( pool[1].kind == kVCMStepSurface, "steps: an area-light root counts as an eye-walk surface hit" );
			Check( pool[2].kind == kVCMStepSurface && pool[3].kind == kVCMStepSurface &&
				pool[4].kind == kVCMStepSurface, "steps: surface vertices (delta included) count as surface hits" );
			// The stored record at v[3] replays exactly from record 0 with the
			// root's dVC kept, i.e. the stamped steps reproduce the stored dVC.
			Scalar dVC = mis2[0].dVC, dVM = mis2[0].dVM;
			for( int q = 1; q <= 3; q++ ) {
				dVC = mis2[q].xf * dVC + mis2[q].xgVC;
				dVM = mis2[q].xf * dVM + mis2[q].xgVM;
			}
			CheckClose( dVC, out2[1].mis.dVC, 1e-12 * ( 1 + std::fabs( dVC ) ), "steps: replay from record 0 reproduces v[3]'s dVC" );
		}

		// LightVertexStore::Concat adopts each buffer's records as a chunk.
		LightVertexStore store;
		std::vector<LightVertex> a = out2, b = out2;
		std::vector< std::vector<VCMStep> > pa( 1, pool ), pb( 1, pool );
		store.Concat( std::move( a ), std::move( pa ) );
		store.Concat( std::move( b ), std::move( pb ) );
		Check( store.StepCount() == 10 && store.Size() == 4, "store: both pools concatenated" );
		if( store.Size() == 4 ) {
			Check( store.Get( 0 ).stepChunk == 0 && store.Get( 2 ).stepChunk == 1 && store.Get( 2 ).stepBase == 1,
				"store: each buffer's vertices point into their own chunk" );
			const VCMStep* st = store.StepsOf( store.Get( 2 ) );
			Check( st && st[3].xf == static_cast<float>( mis2[3].xf ) && st[3].xgVM == static_cast<float>( mis2[3].xgVM ),
				"store: StepsOf reaches the subpath's records" );
		}
		store.Clear();
		Check( store.StepCount() == 0, "store: Clear drops the pool" );
		LightVertex none;
		Check( store.StepsOf( none ) == 0, "store: no records -> StepsOf is null" );
	}
}

//
// Test 3: Empty / single-vertex paths produce no LightVertex records.
//
static void TestDegenerateInputs()
{
	printf( "Test 3: Degenerate inputs\n" );

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	// Empty path
	{
		std::vector<BDPTVertex> verts;
		std::vector<LightVertex> out;
		VCMIntegrator::ConvertLightSubpath( verts, norm, out );
		Check( out.empty(), "empty path: no output" );
	}

	// Single vertex: just the light, no bounces
	{
		std::vector<BDPTVertex> verts;
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 0, 0, 1 );
		v.pdfFwd = 0.5;
		v.emissionPdfW = 0.25;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );

		std::vector<LightVertex> out;
		VCMIntegrator::ConvertLightSubpath( verts, norm, out );
		Check( out.empty(), "lone light vertex: no output" );
	}

	// Malformed: root vertex not a LIGHT
	{
		std::vector<BDPTVertex> verts;
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.cosAtGen = 1.0;
		v.pdfFwd = 1.0;
		verts.push_back( v );
		std::vector<LightVertex> out;
		VCMIntegrator::ConvertLightSubpath( verts, norm, out );
		Check( out.empty(), "malformed root: no output" );
	}
}

//
// Test 4: Medium vertex is traversed but NOT emitted to the store
// (surface-only merging in v1).
//
static void TestMediumVertexNotEmitted()
{
	printf( "Test 4: Medium vertex skipped\n" );

	std::vector<BDPTVertex> verts;

	// v[0]: LIGHT
	{
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 0.25;
		v.pdfRev = 0.1;
		v.emissionPdfW = 0.125;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	// v[1]: MEDIUM (cosAtGen = 0 sentinel)
	{
		BDPTVertex v;
		v.type = BDPTVertex::MEDIUM;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( 0, 0, 1 );
		v.pdfFwd = 0.3;
		v.cosAtGen = 0;		// sentinel
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 2, 2, 2 );
		verts.push_back( v );
	}

	// v[2]: SURFACE (after the medium vertex)
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 3, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.1;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 3, 3, 3 );
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<LightVertex> out;
	VCMIntegrator::ConvertLightSubpath( verts, norm, out );

	// v[1] is a medium vertex with cosAtGen=0: the post-pass
	// should skip its recurrence and NOT emit a LightVertex.
	// v[2] should be emitted.
	Check( out.size() == 1, "medium: one LightVertex (skipping medium)" );
	if( out.size() >= 1 ) {
		Check( out[0].pathLength == 2, "medium: emitted record is v[2]" );
	}
}

//
// Test 5: a light-side BSSRDF entry is an MIS BARRIER (DL-317), and since
// DL-380 the light subpath is NOT truncated there.  A path through a
// subsurface jump is owned by the EYE-sampled jump only when the eye walk
// can generate a covering strategy within its depth caps, which depends on
// the eye part of the path -- so every vertex past the entry is converted
// and stored, carrying the jump's cover (kLVF_JumpCover), and the merge
// decides.  The entry itself carries zero state and is never stored; the
// vertex after it carries the light-entry onward update.
//
// Hand derivation of the stamp (BDPTUtilities::LightJumpPartition): the
// jump's segment is verts[0..1]; the witness is w = 1 (verts[1] usable
// because the entry is connectible, verts[0] the root: NEE), so
// surfaceBefore = L(0) = 0 and volumeBefore = 0.  The stored vertex
// k = 3 has L(3) = 1 (x_o) + 0 (entry) + 1 = 2, and a merge there shares
// it: jumpCoverSurface = L(3) - 1 - 0 = 1, jumpCoverVolume = 0.  The MIS
// state at k = 3: the onward update from the entry is dVCM = 1/p_w with
// p_w = next.pdfFwd * dist^2 / cos = 0.25 (dVC, dVM zeroed: only the
// connection AT the entry exists), then the geometric update at k = 3
// multiplies dVCM by dist^2 = 1 and divides by cosAtGen = 1: (4, 0, 0).
//
static void TestBSSRDFEntryAreaPdf()
{
	printf( "Test 5: a light-side BSSRDF entry is an MIS barrier; the subpath continues with its cover (DL-317/DL-380)\n" );

	std::vector<BDPTVertex> verts;

	{
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 0.25;
		v.emissionPdfW = 0.125;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 1, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = true;
		v.isConnectible = true;
		v.throughput = RISEPel( 2, 2, 2 );
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 2, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.5;
		v.cosAtGen = 0.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.isBSSRDFEntry = true;
		v.throughput = RISEPel( 3, 3, 3 );
		verts.push_back( v );
	}

	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 3, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.25;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.throughput = RISEPel( 4, 4, 4 );
		verts.push_back( v );
	}

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	std::vector<LightVertex> out;
	std::vector<VCMMisQuantities> outMis;
	VCMIntegrator::ConvertLightSubpath( verts, norm, out, &outMis );

	Check( out.size() == 2, "bssrdf: the pre-entry hit and the vertex past the entry are stored (DL-380)" );
	if( out.size() == 2 ) {
		Check( out[0].pathLength == 1, "bssrdf: the first stored vertex is the hit where the light went in" );
		Check( ( out[0].flags & kLVF_JumpCover ) == 0, "bssrdf: no jump precedes the pre-entry hit" );
		Check( out[1].pathLength == 3, "bssrdf: the second stored vertex is past the entry (index 3)" );
		Check( ( out[1].flags & kLVF_JumpCover ) != 0, "bssrdf: the past-entry vertex carries the jump's cover" );
		Check( ( out[1].flags & kLVF_JumpCoverEscape ) == 0, "bssrdf: witness is NEE at verts[1], not an escape" );
		Check( out[1].jumpCoverSurface == 1, "bssrdf: jumpCoverSurface = L(3) - 1 - L(0) = 1" );
		Check( out[1].jumpCoverVolume == 0, "bssrdf: jumpCoverVolume = 0" );
		CheckClose( out[1].mis.dVCM, 4.0, 1e-12, "bssrdf: stored past-entry dVCM = 1/p_w = 4" );
		// The stamp decides a merge with an eye subpath of ONE surface hit
		// (the wall of DL-375's D1): the covering eye walk needs 1 + 1 = 2
		// hits, so at max_eye_depth 1 the light family keeps the merge and
		// at max_eye_depth 2 the eye family owns it.
		const BDPTUtilities::EyeWalkCaps e1 = BDPTUtilities::MakeEyeWalkCaps( 1, 64 );
		const BDPTUtilities::EyeWalkCaps e2 = BDPTUtilities::MakeEyeWalkCaps( 2, 64 );
		Check( !BDPTUtilities::EyeWalkCanGenerate( 1 + out[1].jumpCoverSurface, out[1].jumpCoverVolume, false, e1 ),
			"bssrdf: at max_eye_depth 1 the eye walk cannot cover (light family keeps the merge)" );
		Check( BDPTUtilities::EyeWalkCanGenerate( 1 + out[1].jumpCoverSurface, out[1].jumpCoverVolume, false, e2 ),
			"bssrdf: at max_eye_depth 2 the eye walk covers (eye family owns the merge)" );
	}
	Check( outMis.size() == 4, "bssrdf: MIS array parallel to input" );
	if( outMis.size() != 4 ) {
		return;
	}
	// Pre-DL-317 these read dVCM = 1/pdfSurface = 2 at the entry.
	CheckClose( outMis[2].dVCM, 0.0, 1e-15, "bssrdf: no MIS state at the entry (DL-317)" );
	CheckClose( outMis[2].dVC, 0.0, 1e-15, "bssrdf: dVC zero at the entry" );
	CheckClose( outMis[2].dVM, 0.0, 1e-15, "bssrdf: dVM zero at the entry" );
	CheckClose( outMis[3].dVCM, 4.0, 1e-12, "bssrdf: past the entry, the light-entry onward update (DL-380)" );
	CheckClose( outMis[3].dVC, 0.0, 1e-15, "bssrdf: dVC zero past the entry (no merge at the entry)" );
	CheckClose( outMis[3].dVM, 0.0, 1e-15, "bssrdf: dVM zero past the entry" );
}

//
// Test 6 (DL-317 review P1): a light-side jump the EYE family cannot
// cover is KEPT.  A delta (point) light feeding a random-walk entry: the
// eye family would arrive at the entry's point, jump to the light's hit,
// and find no NEE / connection / merge there (non-connectible) and no
// s=0 (delta light), so this light-sampled path is the only estimator.
// The same light feeding a DIFFUSION entry is covered (NEE at the eye's
// entry), as is a random-walk entry under a non-delta root (s=0).  Since
// DL-380 "covered" is decided per merge against the eye walk's caps, so a
// covered jump's past-entry vertex is stored with its cover stamped:
// diffusion entry, witness w = 1 (NEE): jumpCoverSurface = L(3)-1-L(0) = 1;
// non-connectible entry under an AREA root, witness w = 0 (the eye hits
// the root, and that hit counts): surfaceBefore = -1, so
// jumpCoverSurface = 2 - 1 + 1 = 2.  The uncoverable case gets no cover.
// DL-375: the generator now emits EVERY entry connectible (a random-walk
// entry prices Sw through RandomWalkEntryBSDF), so a point light feeding a
// random-walk entry has the `connectibleEntry = true` shape and is CUT --
// the eye family covers it through NEE at its entry.  The kept case below
// is the predicate's logic for a non-connectible entry (the pre-DL-375
// random-walk shape); a delta light behind a delta interface is the class
// that still keeps a light-side jump.
//
static std::vector<BDPTVertex> MakeJumpLightPath( const bool deltaRoot, const bool connectibleEntry )
{
	std::vector<BDPTVertex> verts;
	BDPTVertex v;
	v.type = BDPTVertex::LIGHT; v.position = Point3( 0, 0, 0 ); v.normal = Vector3( 1, 0, 0 );
	v.pdfFwd = 0.25; v.emissionPdfW = 0.125; v.cosAtGen = 1.0;
	v.isDelta = deltaRoot; v.isConnectible = !deltaRoot;
	verts.push_back( v );
	v = BDPTVertex();
	v.type = BDPTVertex::SURFACE; v.position = Point3( 1, 0, 0 ); v.normal = Vector3( -1, 0, 0 );
	v.pdfFwd = 1.0; v.cosAtGen = 1.0; v.isDelta = true; v.isConnectible = true;
	v.throughput = RISEPel( 2, 2, 2 );
	verts.push_back( v );
	v = BDPTVertex();
	v.type = BDPTVertex::SURFACE; v.position = Point3( 2, 0, 0 ); v.normal = Vector3( -1, 0, 0 );
	v.pdfFwd = connectibleEntry ? 0.5 : 0.0; v.cosAtGen = 0.0;
	v.isDelta = !connectibleEntry; v.isConnectible = connectibleEntry; v.isBSSRDFEntry = true;
	v.throughput = RISEPel( 3, 3, 3 );
	verts.push_back( v );
	v = BDPTVertex();
	v.type = BDPTVertex::SURFACE; v.position = Point3( 3, 0, 0 ); v.normal = Vector3( -1, 0, 0 );
	v.pdfFwd = 0.25; v.cosAtGen = 1.0; v.isDelta = false; v.isConnectible = true;
	v.throughput = RISEPel( 4, 4, 4 );
	verts.push_back( v );
	return verts;
}

static void TestUncoverableLightJumpKept()
{
	printf( "Test 6: a light-side jump the eye family cannot cover is kept (DL-317)\n" );
	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );

	{
		std::vector<LightVertex> out;
		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertLightSubpath( MakeJumpLightPath( true, false ), norm, out, &outMis );
		Check( out.size() == 2, "point light -> random-walk entry: the vertex past the entry is stored (kept)" );
		if( out.size() == 2 ) {
			Check( out[1].pathLength == 3, "point light -> random-walk entry: stored past-entry vertex is index 3" );
			CheckClose( out[1].mis.dVCM, 0.0, 1e-15, "kept random-walk entry: no connection to it reserved" );
			CheckClose( out[1].mis.dVC, 0.0, 1e-15, "kept random-walk entry: dVC zero past it" );
			CheckClose( out[1].mis.dVM, 0.0, 1e-15, "kept random-walk entry: dVM zero past it" );
			Check( ( out[1].flags & kLVF_JumpCover ) == 0, "point light -> random-walk entry: no eye witness, no cover" );
		}
	}
	{
		std::vector<LightVertex> out;
		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertLightSubpath( MakeJumpLightPath( true, true ), norm, out, &outMis );
		Check( out.size() == 2, "point light -> diffusion entry: past-entry vertex stored (DL-380)" );
		if( out.size() == 2 ) {
			Check( ( out[1].flags & kLVF_JumpCover ) != 0 && ( out[1].flags & kLVF_JumpCoverEscape ) == 0,
				"point light -> diffusion entry: covered by the eye's NEE (cover stamped)" );
			Check( out[1].jumpCoverSurface == 1, "point light -> diffusion entry: jumpCoverSurface 1" );
			Check( out[1].jumpCoverVolume == 0, "point light -> diffusion entry: jumpCoverVolume 0" );
		}
	}
	{
		std::vector<LightVertex> out;
		std::vector<VCMMisQuantities> outMis;
		VCMIntegrator::ConvertLightSubpath( MakeJumpLightPath( false, false ), norm, out, &outMis );
		Check( out.size() == 2, "area light -> random-walk entry: past-entry vertex stored (DL-380)" );
		if( out.size() == 2 ) {
			Check( ( out[1].flags & kLVF_JumpCover ) != 0 && ( out[1].flags & kLVF_JumpCoverEscape ) == 0,
				"area light -> random-walk entry: covered by the eye's s=0 (cover stamped)" );
			Check( out[1].jumpCoverSurface == 2, "area light -> random-walk entry: jumpCoverSurface 2 (the root hit counts)" );
			Check( out[1].jumpCoverVolume == 0, "area light -> random-walk entry: jumpCoverVolume 0" );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////
int Run()
{
	printf( "=== VCM Light Post-Pass Unit Test ===\n" );

	TestTwoBounceDiffuseAllCosinesOne();
	TestDeltaVertexInMiddle();
	TestDegenerateInputs();
	TestMediumVertexNotEmitted();
	TestBSSRDFEntryAreaPdf();
	TestUncoverableLightJumpKept();

	printf( "\nPassed: %d\nFailed: %d\n", g_pass, g_fail );
	if( g_fail > 0 ) {
		printf( "*** TEST SUITE FAILED ***\n" );
		return 1;
	}
	printf( "All tests passed.\n" );
	return 0;
}

} // namespace Suite_VCMLightPostPassTest

// ============================================================================
//  Sub-suite: VCMLightVertexStoreTest (from VCMLightVertexStoreTest.cpp)
// ============================================================================
namespace Suite_VCMLightVertexStoreTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMLightVertexStoreTest.cpp - Unit tests for the LightVertexStore
//    (src/Library/Shaders/VCMLightVertexStore.h), the persistent
//    KD-tree-indexed store VCM uses to locate light subpath vertices
//    within a fixed merge radius.
//
//    The store's KD-tree is a clone of PhotonMapCore::BalanceSegment
//    + LocateAllPhotons with one intentional deviation: the balance
//    step uses the correct end-exclusive nth_element range
//    (begin()+to+1), so every stored vertex ends up with its
//    splitting plane set correctly.  These tests validate store
//    behavior against a brute-force ground truth rather than against
//    PhotonMapCore directly (which has a subtle off-by-one).
//
//    Coverage:
//      1. Empty store: Query returns nothing, Size=0, IsBuilt after Clear
//      2. Single-vertex store: inside radius hits, outside misses
//      3. Grid of vertices: every KD-tree query result matches the
//         brute-force ground truth (same set, ignoring order)
//      4. Zero radius returns nothing
//      5. BuildKDTree idempotence after multiple Append calls
//      6. Concat path: per-thread buffer moves into the store
//      7. Stress test: 10k random vertices, 100 random queries vs
//         brute force
//      8. ClampOutlierThroughputs rebuilds the cached
//         LightVertex::throughputSpectrum for every vertex (not just
//         the rescaled ones) to match a fresh
//         VCMIntegrator::LightThroughputRadianceNM computation
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( bool cond, const char* label )
{
	if( cond ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s\n", label );
	}
}

//
// Brute-force ground truth: walk every stored vertex linearly and
// collect indices whose squared distance to 'center' is <
// radiusSq.  Uses the same "<" predicate the store does.
//
static std::set<std::size_t> BruteForceQueryIndices(
	const std::vector<LightVertex>& all,
	const Point3& center,
	const Scalar radiusSq
	)
{
	std::set<std::size_t> indices;
	for( std::size_t i = 0; i < all.size(); i++ ) {
		const Vector3 d = Vector3Ops::mkVector3( center, all[i].ptPosition );
		const Scalar distSq = Vector3Ops::SquaredModulus( d );
		if( distSq < radiusSq ) {
			indices.insert( i );
		}
	}
	return indices;
}

//
// Make a LightVertex at a given position and tag it with a unique
// integer id (stored in pathLength so we can recognize it after the
// KD-tree has rearranged the array).
//
static LightVertex MakeVertex( Scalar x, Scalar y, Scalar z, unsigned short id )
{
	LightVertex v;
	v.ptPosition = Point3( x, y, z );
	v.pathLength = id;
	v.normal = Vector3( 0, 0, 1 );
	v.wi = Vector3( 0, 0, 1 );
	return v;
}

//
// Extract the set of "id" tags from a query result.  Because
// BuildKDTree permutes the internal array, the ids are the stable
// identity we compare against brute force.
//
static std::set<unsigned short> IdsFromQueryResult( const std::vector<LightVertex>& result )
{
	std::set<unsigned short> ids;
	for( std::size_t i = 0; i < result.size(); i++ ) {
		ids.insert( result[i].pathLength );
	}
	return ids;
}

//
// Extract the set of ids from a brute-force index set, paired with
// the ORIGINAL unpermuted vertex list.  This must be called BEFORE
// BuildKDTree if the vertex list is the same as what was given to
// the store, because BuildKDTree permutes that list.
//
static std::set<unsigned short> IdsFromBruteForce(
	const std::set<std::size_t>& indices,
	const std::vector<LightVertex>& originalList
	)
{
	std::set<unsigned short> ids;
	for( std::set<std::size_t>::const_iterator i = indices.begin(); i != indices.end(); ++i ) {
		ids.insert( originalList[*i].pathLength );
	}
	return ids;
}

//////////////////////////////////////////////////////////////////////
// Test 1: Empty store behavior
//////////////////////////////////////////////////////////////////////
static void TestEmptyStore()
{
	printf( "Test 1: Empty store\n" );

	LightVertexStore store;
	Check( store.Size() == 0, "empty: size 0" );
	Check( !store.IsBuilt(), "empty: not built yet" );

	store.BuildKDTree();
	Check( store.IsBuilt(), "empty: built after BuildKDTree" );
	Check( store.Size() == 0, "empty: size still 0" );

	std::vector<LightVertex> out;
	store.Query( Point3( 0, 0, 0 ), 1.0, out );
	Check( out.empty(), "empty: query returns nothing" );

	store.Clear();
	Check( !store.IsBuilt(), "empty: not built after Clear" );
}

//////////////////////////////////////////////////////////////////////
// Test 2: Single-vertex store
//////////////////////////////////////////////////////////////////////
static void TestSingleVertex()
{
	printf( "Test 2: Single vertex\n" );

	LightVertexStore store;
	store.Append( MakeVertex( 1, 2, 3, 42 ) );
	store.BuildKDTree();

	// Inside radius
	{
		std::vector<LightVertex> out;
		store.Query( Point3( 1, 2, 3 ), 0.01, out );
		Check( out.size() == 1, "single: self-query hit" );
		Check( out.size() == 1 && out[0].pathLength == 42, "single: returned vertex is the right one" );
	}

	// Outside radius
	{
		std::vector<LightVertex> out;
		store.Query( Point3( 10, 10, 10 ), 1.0, out );
		Check( out.empty(), "single: far query misses" );
	}

	// Radius exactly touches the point (the store uses "<", not "<=",
	// so a point at exactly radius is NOT in the result)
	{
		std::vector<LightVertex> out;
		const Vector3 delta = Vector3Ops::mkVector3( Point3( 1, 2, 3 ), Point3( 4, 2, 3 ) );
		const Scalar rSq = Vector3Ops::SquaredModulus( delta );
		store.Query( Point3( 4, 2, 3 ), rSq, out );
		Check( out.empty(), "single: exactly-at-radius excluded" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 3: Grid of vertices compared against brute force
//////////////////////////////////////////////////////////////////////
static void TestGridVsBruteForce()
{
	printf( "Test 3: Grid vs brute force\n" );

	// 10x10x10 grid of points at unit spacing.
	std::vector<LightVertex> original;
	unsigned short id = 0;
	for( int x = 0; x < 10; x++ ) {
		for( int y = 0; y < 10; y++ ) {
			for( int z = 0; z < 10; z++ ) {
				original.push_back( MakeVertex( x, y, z, id++ ) );
			}
		}
	}

	// Brute-force every test query against the ORIGINAL (unpermuted) list.
	struct QueryCase { Point3 center; Scalar radiusSq; const char* label; };
	QueryCase cases[] = {
		{ Point3( 5, 5, 5 ), 4.0, "center, r^2=4" },
		{ Point3( 0, 0, 0 ), 1.00001, "corner, r^2 just above 1" },
		{ Point3( 9, 9, 9 ), 1.00001, "far corner" },
		{ Point3( 5, 5, 5 ), 0.1, "small radius at grid point" },
		{ Point3( 5.5, 5.5, 5.5 ), 1.0, "off-grid query" },
		{ Point3( 100, 100, 100 ), 1.0, "far from any point" },
	};

	std::vector< std::set<unsigned short> > expected;
	for( std::size_t c = 0; c < sizeof( cases ) / sizeof( cases[0] ); c++ ) {
		const std::set<std::size_t> idx = BruteForceQueryIndices( original, cases[c].center, cases[c].radiusSq );
		expected.push_back( IdsFromBruteForce( idx, original ) );
	}

	// Build the store (which permutes the underlying array).
	LightVertexStore store;
	for( std::size_t i = 0; i < original.size(); i++ ) {
		store.Append( original[i] );
	}
	store.BuildKDTree();
	Check( store.Size() == 1000, "grid: size 1000" );

	// Compare every query result against the pre-built expected set.
	for( std::size_t c = 0; c < sizeof( cases ) / sizeof( cases[0] ); c++ ) {
		std::vector<LightVertex> out;
		store.Query( cases[c].center, cases[c].radiusSq, out );
		const std::set<unsigned short> got = IdsFromQueryResult( out );
		if( got == expected[c] ) {
			g_pass++;
		} else {
			g_fail++;
			printf( "  FAIL: grid %s (got %zu, expected %zu)\n",
				cases[c].label, got.size(), expected[c].size() );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// Test 4: Zero radius returns nothing
//////////////////////////////////////////////////////////////////////
static void TestZeroRadius()
{
	printf( "Test 4: Zero radius\n" );

	LightVertexStore store;
	store.Append( MakeVertex( 0, 0, 0, 0 ) );
	store.Append( MakeVertex( 1, 0, 0, 1 ) );
	store.BuildKDTree();

	std::vector<LightVertex> out;
	store.Query( Point3( 0, 0, 0 ), 0.0, out );
	Check( out.empty(), "r=0: nothing returned" );
}

//////////////////////////////////////////////////////////////////////
// Test 5: Build / append / rebuild state tracking
//////////////////////////////////////////////////////////////////////
static void TestBuildStateTracking()
{
	printf( "Test 5: Build state tracking\n" );

	LightVertexStore store;
	Check( !store.IsBuilt(), "fresh: not built" );
	store.Append( MakeVertex( 0, 0, 0, 1 ) );
	Check( !store.IsBuilt(), "after append: not built" );
	store.BuildKDTree();
	Check( store.IsBuilt(), "after build: built" );

	// Appending invalidates the built flag.
	store.Append( MakeVertex( 1, 0, 0, 2 ) );
	Check( !store.IsBuilt(), "after another append: not built" );

	store.BuildKDTree();
	Check( store.IsBuilt(), "after rebuild: built" );

	// Clear resets the flag.
	store.Clear();
	Check( !store.IsBuilt(), "after clear: not built" );
	Check( store.Size() == 0, "after clear: size 0" );
}

//////////////////////////////////////////////////////////////////////
// Test 6: Concat path — per-thread buffer moved into the store
//////////////////////////////////////////////////////////////////////
static void TestConcat()
{
	printf( "Test 6: Concat from per-thread buffer\n" );

	LightVertexStore store;

	// Thread 1 buffer
	std::vector<LightVertex> buf1;
	buf1.push_back( MakeVertex( 0, 0, 0, 10 ) );
	buf1.push_back( MakeVertex( 1, 0, 0, 11 ) );
	store.Concat( std::move( buf1 ) );
	Check( store.Size() == 2, "concat 1: size 2" );

	// Thread 2 buffer concatenated onto existing data
	std::vector<LightVertex> buf2;
	buf2.push_back( MakeVertex( 2, 0, 0, 20 ) );
	buf2.push_back( MakeVertex( 3, 0, 0, 21 ) );
	buf2.push_back( MakeVertex( 4, 0, 0, 22 ) );
	store.Concat( std::move( buf2 ) );
	Check( store.Size() == 5, "concat 2: size 5" );

	store.BuildKDTree();

	// Query should see all five.
	std::vector<LightVertex> out;
	store.Query( Point3( 2, 0, 0 ), 100.0, out );
	Check( out.size() == 5, "concat: query recovers all 5 vertices" );

	const std::set<unsigned short> ids = IdsFromQueryResult( out );
	Check( ids.count( 10 ) && ids.count( 11 ) && ids.count( 20 ) && ids.count( 21 ) && ids.count( 22 ),
		"concat: all ids preserved" );
}

//////////////////////////////////////////////////////////////////////
// Test 7: Stress — 10k random vertices vs brute force
//////////////////////////////////////////////////////////////////////
static void TestStressRandom()
{
	printf( "Test 7: 10k random vertices, 100 random queries\n" );

	// Deterministic PRNG via Linear Congruential Generator.
	// Avoids dragging in RISE's MersenneTwister for a unit test.
	unsigned long long rngState = 0x12345678ULL;
	const auto Rand01 = [&rngState]() -> Scalar {
		rngState = rngState * 6364136223846793005ULL + 1442695040888963407ULL;
		const unsigned int x = static_cast<unsigned int>( rngState >> 32 );
		return static_cast<Scalar>( x ) / static_cast<Scalar>( 0xFFFFFFFFU );
	};

	// 10k random vertices in [-10, 10]^3.
	std::vector<LightVertex> original;
	original.reserve( 10000 );
	for( unsigned short i = 0; i < 10000; i++ ) {
		const Scalar x = -10.0 + 20.0 * Rand01();
		const Scalar y = -10.0 + 20.0 * Rand01();
		const Scalar z = -10.0 + 20.0 * Rand01();
		original.push_back( MakeVertex( x, y, z, i ) );
	}

	// Brute-force every query BEFORE building so 'original' isn't permuted.
	struct QueryInput { Point3 center; Scalar radiusSq; };
	std::vector<QueryInput> queries;
	std::vector< std::set<unsigned short> > expected;
	queries.reserve( 100 );
	expected.reserve( 100 );
	for( int q = 0; q < 100; q++ ) {
		QueryInput qi;
		qi.center = Point3( -10 + 20 * Rand01(), -10 + 20 * Rand01(), -10 + 20 * Rand01() );
		qi.radiusSq = 0.25 + 4.0 * Rand01();   // radii in [0.5, 2.06]^2
		queries.push_back( qi );
		const std::set<std::size_t> idx = BruteForceQueryIndices( original, qi.center, qi.radiusSq );
		expected.push_back( IdsFromBruteForce( idx, original ) );
	}

	// Build the store from a COPY of 'original'.
	LightVertexStore store;
	for( std::size_t i = 0; i < original.size(); i++ ) {
		store.Append( original[i] );
	}
	store.BuildKDTree();
	Check( store.Size() == 10000, "stress: size 10000" );

	int mismatches = 0;
	std::size_t totalHits = 0;
	for( std::size_t q = 0; q < queries.size(); q++ ) {
		std::vector<LightVertex> out;
		store.Query( queries[q].center, queries[q].radiusSq, out );
		totalHits += out.size();
		const std::set<unsigned short> got = IdsFromQueryResult( out );
		if( got != expected[q] ) {
			mismatches++;
			if( mismatches <= 3 ) {
				printf( "  query %zu: got %zu, expected %zu\n",
					q, got.size(), expected[q].size() );
			}
		}
	}
	Check( mismatches == 0, "stress: every query matches brute force" );
	printf( "  stress: %zu total hits across 100 queries\n", totalHits );
}

//////////////////////////////////////////////////////////////////////
// Test 8: ClampOutlierThroughputs is one of the three sites required
// to rebuild LightVertex::throughputSpectrum after rewriting
// `throughput` (see VCMLightVertex.h's field comment and
// VCMLightVertexStore.cpp's ClampOutlierThroughputs).  Build a store
// with one bright outlier vertex among several ordinary ones, clamp
// with parameters chosen so the outlier is provably rescaled, then
// verify every vertex's cached throughputSpectrum is EXACTLY (not
// approximately) what VCMIntegrator::LightThroughputRadianceNM
// computes fresh from the (possibly just-rescaled) throughput.  A
// forgotten rebuild after the rescale would leave the outlier vertex
// carrying the PRE-clamp spectrum -- this test's whole point is that
// the outlier is guaranteed to actually be rescaled, so a missing
// rebuild is guaranteed to be caught.
//////////////////////////////////////////////////////////////////////
static void TestClampOutlierRebuildsThroughputSpectrum()
{
	printf( "Test 8: ClampOutlierThroughputs rebuilds throughputSpectrum\n" );

	LightVertexStore store;

	// Five ordinary vertices at luminance ~1, one bright outlier at
	// luminance ~100.  50th-percentile clamp at multiplier 2 puts the
	// threshold at ~2 -- comfortably below the outlier's ~100 and
	// comfortably above the ordinary vertices' ~1, so the outlier is
	// guaranteed to be rescaled and the ordinary vertices guaranteed
	// untouched.
	// Every vertex's throughputSpectrum is seeded from its throughput
	// here to stand in for the real deposit site (ConvertLightSubpath,
	// covered separately by VCMSpectralRecurrenceTest) -- this test is
	// only about the SECOND writer, ClampOutlierThroughputs, so the
	// pre-clamp state must already be self-consistent or a mismatch on
	// an untouched vertex would be a false failure, not evidence of a
	// missing rebuild.
	for( int i = 0; i < 5; i++ ) {
		LightVertex v = MakeVertex( Scalar( i ), 0, 0, static_cast<unsigned short>( i ) );
		v.throughput = RISEPel( 1, 1, 1 );
		v.throughputSpectrum = VCMIntegrator::LightThroughputSpectrum( v.throughput );
		store.Append( v );
	}
	{
		LightVertex outlier = MakeVertex( 10, 0, 0, 99 );
		outlier.throughput = RISEPel( 100, 60, 20 );	// colored, not grey -- exercises chroma preservation too
		outlier.throughputSpectrum = VCMIntegrator::LightThroughputSpectrum( outlier.throughput );
		store.Append( outlier );
	}

	store.ClampOutlierThroughputs( Scalar( 0.5 ), Scalar( 2.0 ) );

	// Confirm the outlier was actually rescaled (proves the clamp did
	// something, so the rebuild-verification below is meaningful and
	// not vacuously true).
	bool outlierRescaled = false;
	for( std::size_t i = 0; i < store.Size(); i++ ) {
		if( store.Get( i ).pathLength == 99 ) {
			outlierRescaled = ( store.Get( i ).throughput[0] < Scalar( 100 ) );
		}
	}
	Check( outlierRescaled, "clamp: outlier throughput was actually rescaled" );

	const double checkNMs[2] = { 450.0, 650.0 };
	bool allMatch = true;
	// Tolerance, not `==`: RGBIlluminantSpectrum::Eval() is compiled at
	// two different call sites here (directly in this test vs. inside
	// the library's VCMIntegrator::LightThroughputRadianceNM), and this
	// repo's macOS build pairs `-ffast-math` with associative-math /
	// FP-contraction, so the SAME formula's rounding can differ in the
	// last few bits depending on each call site's surrounding code (see
	// CLAUDE.md's fast-math entry; VCMSpectralRecurrenceTest's
	// CheckClose documents the same measured ~1e-13 relative spread). A
	// genuine "forgotten rebuild" bug -- the outlier keeping its
	// PRE-clamp spectrum after `throughput` was rescaled by ~30x above
	// -- differs by orders of magnitude more than this tolerance.
	for( std::size_t i = 0; i < store.Size(); i++ ) {
		const LightVertex& v = store.Get( i );
		for( int k = 0; k < 2; k++ ) {
			const Scalar nm = Scalar( checkNMs[k] );
			const double cached = (double)v.throughputSpectrum.Eval( nm );
			const double fresh = (double)VCMIntegrator::LightThroughputRadianceNM( v.throughput, nm );
			const double scale = ( fabs( cached ) > fabs( fresh ) ? fabs( cached ) : fabs( fresh ) );
			const double tol = 1e-9 * ( scale > 1.0 ? scale : 1.0 );
			if( fabs( cached - fresh ) > tol ) {
				allMatch = false;
				printf( "  FAIL: vertex %zu (id %hu) throughputSpectrum.Eval(%g) = %.10f, fresh = %.10f\n",
					i, v.pathLength, checkNMs[k], cached, fresh );
			}
		}
	}
	Check( allMatch, "clamp: every vertex's throughputSpectrum matches a fresh rebuild post-clamp" );
}

//////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////
int Run()
{
	printf( "=== VCMLightVertexStore Unit Test ===\n" );

	TestEmptyStore();
	TestSingleVertex();
	TestGridVsBruteForce();
	TestZeroRadius();
	TestBuildStateTracking();
	TestConcat();
	TestStressRandom();
	TestClampOutlierRebuildsThroughputSpectrum();

	printf( "\nPassed: %d\nFailed: %d\n", g_pass, g_fail );
	if( g_fail > 0 ) {
		printf( "*** TEST SUITE FAILED ***\n" );
		return 1;
	}
	printf( "All tests passed.\n" );
	return 0;
}

} // namespace Suite_VCMLightVertexStoreTest

// ============================================================================
//  Sub-suite: VCMRecurrenceTest (from VCMRecurrenceTest.cpp)
// ============================================================================
namespace Suite_VCMRecurrenceTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMRecurrenceTest.cpp - Unit tests for the pure-math VCM MIS
//    recurrence module (src/Library/Shaders/VCMRecurrence.h).
//
//    Every formula is validated against its hand-computed expected
//    value from Georgiev's SmallVCM (vertexcm.hxx), using the
//    balance heuristic (Mis(x) = x).  Tests cover:
//
//      1. ComputeNormalization scaling (W, H, radius, flags)
//      2. InitLight:  finite area + delta + infinite cases
//      3. InitCamera: dVCM only
//      4. ApplyGeometricUpdate: distSq gate + cosine divide
//      5. ApplyBsdfSamplingUpdate: specular vs non-specular
//      6. End-to-end: synthetic 2-bounce light path reaches a hand-
//         computed final (dVCM, dVC, dVM) after init + geometric
//         update + BSDF sampling update
//      7. Numerical edge cases: zero radius, VC/VM off, zero pdfs
//
//    There are NO scene / sampler / renderer dependencies; the
//    module is exercised in isolation against canonical inputs.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static inline bool ApproxEqual( Scalar a, Scalar b, Scalar tol = 1e-12 )
{
	const Scalar d = a - b;
	return ( d < 0 ? -d : d ) <= tol;
}

static void Check( bool cond, const char* label )
{
	if( cond ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s\n", label );
	}
}

static void CheckClose( Scalar actual, Scalar expected, Scalar tol, const char* label )
{
	if( ApproxEqual( actual, expected, tol ) ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s  (expected %.15g, got %.15g)\n", label, (double)expected, (double)actual );
	}
}

// Same PI that VCMRecurrence uses.
static const Scalar kPI = PI;

//////////////////////////////////////////////////////////////////////
// Test 1: ComputeNormalization scaling
//////////////////////////////////////////////////////////////////////
static void TestComputeNormalization()
{
	printf( "Test 1: ComputeNormalization\n" );

	// Canonical case: 1920x1080, radius 0.05, VC+VM both on.
	{
		const unsigned int W = 1920;
		const unsigned int H = 1080;
		const Scalar r = 0.05;
		const VCMNormalization n = ComputeNormalization( W, H, r, true, true );

		const Scalar expCount = Scalar( W ) * Scalar( H );
		CheckClose( n.mLightSubPathCount, expCount, 1e-9,
			"canonical: mLightSubPathCount = W*H" );

		const Scalar expEta = kPI * r * r * expCount;
		CheckClose( n.mMisVmWeightFactor, expEta, 1e-3,
			"canonical: mMisVmWeightFactor = pi*r^2*count" );

		CheckClose( n.mMisVcWeightFactor, Scalar( 1 ) / expEta, 1e-15,
			"canonical: mMisVcWeightFactor = 1/etaVCM" );

		CheckClose( n.mVmNormalization, Scalar( 1 ) / expEta, 1e-15,
			"canonical: mVmNormalization = 1/etaVCM" );

		CheckClose( n.mMergeRadius, r, 1e-15, "canonical: mMergeRadius" );
		CheckClose( n.mMergeRadiusSq, r * r, 1e-15, "canonical: mMergeRadiusSq" );
		Check( n.mEnableVC && n.mEnableVM, "canonical: flags set" );

		// Reciprocity sanity: mMisVmWeightFactor * mMisVcWeightFactor == 1
		CheckClose( n.mMisVmWeightFactor * n.mMisVcWeightFactor, 1.0, 1e-9,
			"canonical: vm*vc = 1" );
	}

	// VM off: mMisVmWeightFactor must be zero, mMisVcWeightFactor
	// still valid so a pure-VC run behaves like power-BDPT.
	{
		const VCMNormalization n = ComputeNormalization( 640, 480, 0.02, true, false );
		CheckClose( n.mMisVmWeightFactor, 0.0, 1e-15, "VM off: mMisVmWeightFactor = 0" );
		Check( n.mMisVcWeightFactor > 0, "VM off: mMisVcWeightFactor > 0" );
	}

	// VC off: mMisVcWeightFactor must be zero.
	{
		const VCMNormalization n = ComputeNormalization( 640, 480, 0.02, false, true );
		Check( n.mMisVmWeightFactor > 0, "VC off: mMisVmWeightFactor > 0" );
		CheckClose( n.mMisVcWeightFactor, 0.0, 1e-15, "VC off: mMisVcWeightFactor = 0" );
	}

	// Zero radius: every merging-related factor collapses.
	{
		const VCMNormalization n = ComputeNormalization( 640, 480, 0.0, true, true );
		CheckClose( n.mMisVmWeightFactor, 0.0, 1e-15, "r=0: mMisVmWeightFactor = 0" );
		CheckClose( n.mMisVcWeightFactor, 0.0, 1e-15, "r=0: mMisVcWeightFactor = 0" );
		CheckClose( n.mVmNormalization,   0.0, 1e-15, "r=0: mVmNormalization  = 0" );
	}

	// Zero image size: count = 0, every derived factor = 0.
	{
		const VCMNormalization n = ComputeNormalization( 0, 0, 0.05, true, true );
		CheckClose( n.mLightSubPathCount, 0.0, 1e-15, "W=H=0: count = 0" );
		CheckClose( n.mMisVmWeightFactor, 0.0, 1e-15, "W=H=0: vm = 0" );
		CheckClose( n.mMisVcWeightFactor, 0.0, 1e-15, "W=H=0: vc = 0" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 2: InitLight
//////////////////////////////////////////////////////////////////////
static void TestInitLight()
{
	printf( "Test 2: InitLight\n" );

	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.1, true, true );

	// Finite area light, non-delta.  Pick round numbers so the
	// expected ratios are exact.
	//   directPdfA   = 0.25  (= 1/area for a 2x2 light)
	//   emissionPdfW = 0.05  (= directPdfA * cos * 1/pi with cos=0.628... rounded)
	//   cosLight     = 0.7
	{
		const Scalar directPdfA = 0.25;
		const Scalar emissionPdfW = 0.05;
		const Scalar cosLight = 0.7;
		const VCMMisQuantities q = InitLight( directPdfA, emissionPdfW, cosLight, true, false, norm );

		CheckClose( q.dVCM, directPdfA / emissionPdfW, 1e-15, "finite: dVCM = directPdfA/emissionPdfW" );
		CheckClose( q.dVC,  cosLight   / emissionPdfW, 1e-15, "finite: dVC = cosLight/emissionPdfW" );
		CheckClose( q.dVM,  q.dVC * norm.mMisVcWeightFactor, 1e-15, "finite: dVM = dVC*mMisVcWeightFactor" );
	}

	// Delta light (point light): dVC must be zero.
	{
		const Scalar directPdfA = 1.0;   // delta lights have "infinite" area pdf — use 1 as a normalized proxy
		const Scalar emissionPdfW = 0.5;
		const VCMMisQuantities q = InitLight( directPdfA, emissionPdfW, 1.0, true, true, norm );

		CheckClose( q.dVCM, directPdfA / emissionPdfW, 1e-15, "delta: dVCM = directPdfA/emissionPdfW" );
		CheckClose( q.dVC,  0.0, 1e-15, "delta: dVC = 0" );
		CheckClose( q.dVM,  0.0, 1e-15, "delta: dVM = 0" );
	}

	// Infinite light (env map): usedCosLight collapses to 1 and
	// dVC = 1 / emissionPdfW.
	{
		const Scalar directPdfA = 0.1;
		const Scalar emissionPdfW = 0.2;
		const VCMMisQuantities q = InitLight( directPdfA, emissionPdfW, 0.42, false, false, norm );

		CheckClose( q.dVCM, directPdfA / emissionPdfW, 1e-15, "infinite: dVCM" );
		CheckClose( q.dVC,  1.0        / emissionPdfW, 1e-15, "infinite: dVC = 1/emissionPdfW" );
		CheckClose( q.dVM,  q.dVC * norm.mMisVcWeightFactor, 1e-15, "infinite: dVM = dVC*mMisVcWeightFactor" );
	}

	// Degenerate: emissionPdfW = 0 must not produce NaN / Inf.
	{
		const VCMMisQuantities q = InitLight( 0.25, 0.0, 0.7, true, false, norm );
		CheckClose( q.dVCM, 0.0, 1e-15, "emissionPdfW=0: dVCM = 0" );
		CheckClose( q.dVC,  0.0, 1e-15, "emissionPdfW=0: dVC = 0" );
		CheckClose( q.dVM,  0.0, 1e-15, "emissionPdfW=0: dVM = 0" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 3: InitCamera
//////////////////////////////////////////////////////////////////////
static void TestInitCamera()
{
	printf( "Test 3: InitCamera\n" );

	const VCMNormalization norm = ComputeNormalization( 1920, 1080, 0.05, true, true );

	{
		const Scalar cameraPdfW = 2.5;
		const VCMMisQuantities q = InitCamera( cameraPdfW, norm );
		CheckClose( q.dVCM, Scalar( 1920 * 1080 ) / cameraPdfW, 1e-9, "dVCM = count/cameraPdfW" );
		CheckClose( q.dVC, 0.0, 1e-15, "dVC = 0" );
		CheckClose( q.dVM, 0.0, 1e-15, "dVM = 0" );
	}

	// Degenerate camera pdf: no NaN.
	{
		const VCMMisQuantities q = InitCamera( 0.0, norm );
		CheckClose( q.dVCM, 0.0, 1e-15, "cameraPdfW=0: dVCM = 0" );
		CheckClose( q.dVC, 0.0, 1e-15, "cameraPdfW=0: dVC = 0" );
		CheckClose( q.dVM, 0.0, 1e-15, "cameraPdfW=0: dVM = 0" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 4: ApplyGeometricUpdate
//////////////////////////////////////////////////////////////////////
static void TestApplyGeometricUpdate()
{
	printf( "Test 4: ApplyGeometricUpdate\n" );

	// Canonical synthetic state: dVCM=2, dVC=3, dVM=5.  After the
	// update all three should divide by cos and dVCM should
	// additionally pick up a factor of distSq when the gate is true.
	VCMMisQuantities q;
	q.dVCM = 2.0;
	q.dVC  = 3.0;
	q.dVM  = 5.0;

	// Case A: gate on (normal bounce).  distSq=4, cos=0.5.
	{
		const VCMMisQuantities r = ApplyGeometricUpdate( q, 4.0, 0.5, true );
		CheckClose( r.dVCM, 2.0 * 4.0 / 0.5, 1e-15, "gate on: dVCM *= distSq / cos" );
		CheckClose( r.dVC,  3.0        / 0.5, 1e-15, "gate on: dVC /= cos" );
		CheckClose( r.dVM,  5.0        / 0.5, 1e-15, "gate on: dVM /= cos" );
	}

	// Case B: gate off (first bounce from infinite light).  dVCM
	// must NOT pick up the distSq factor.
	{
		const VCMMisQuantities r = ApplyGeometricUpdate( q, 4.0, 0.5, false );
		CheckClose( r.dVCM, 2.0 / 0.5, 1e-15, "gate off: dVCM /= cos only" );
		CheckClose( r.dVC,  3.0 / 0.5, 1e-15, "gate off: dVC /= cos" );
		CheckClose( r.dVM,  5.0 / 0.5, 1e-15, "gate off: dVM /= cos" );
	}

	// Case C: degenerate grazing cosine clamps to zero, no div-by-zero.
	{
		const VCMMisQuantities r = ApplyGeometricUpdate( q, 4.0, 0.0, true );
		CheckClose( r.dVCM, 0.0, 1e-15, "cos=0: dVCM = 0" );
		CheckClose( r.dVC,  0.0, 1e-15, "cos=0: dVC = 0" );
		CheckClose( r.dVM,  0.0, 1e-15, "cos=0: dVM = 0" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 5: ApplyBsdfSamplingUpdate
//////////////////////////////////////////////////////////////////////
static void TestApplyBsdfSamplingUpdate()
{
	printf( "Test 5: ApplyBsdfSamplingUpdate\n" );

	const VCMNormalization norm = ComputeNormalization( 400, 300, 0.1, true, true );

	VCMMisQuantities q;
	q.dVCM = 2.0;
	q.dVC  = 3.0;
	q.dVM  = 5.0;

	// Non-specular branch.  Pick tidy inputs.
	//   cosThetaOut = 0.5
	//   bsdfDirPdfW = 0.25  -> factor = 0.5 / 0.25 = 2
	//   bsdfRevPdfW = 0.1
	{
		const Scalar cosOut = 0.5;
		const Scalar pFwd = 0.25;
		const Scalar pRev = 0.1;
		const VCMMisQuantities r = ApplyBsdfSamplingUpdate( q, cosOut, pFwd, pRev, false, norm );

		const Scalar factor = cosOut / pFwd;
		const Scalar expDVC = factor * ( 3.0 * pRev + 2.0 + norm.mMisVmWeightFactor );
		const Scalar expDVM = factor * ( 5.0 * pRev + 2.0 * norm.mMisVcWeightFactor + 1.0 );
		const Scalar expDVCM = 1.0 / pFwd;

		CheckClose( r.dVC,  expDVC,  1e-9, "non-specular: dVC" );
		CheckClose( r.dVM,  expDVM,  1e-9, "non-specular: dVM" );
		CheckClose( r.dVCM, expDVCM, 1e-15, "non-specular: dVCM = 1/bsdfDirPdfW" );
	}

	// Specular branch: dVCM zeros, dVC/dVM multiplied by cos only.
	// Choose pFwd != pRev to prove that the specular branch does
	// NOT read them (if the branch were wrong, the test would
	// produce a different value).
	{
		const Scalar cosOut = 0.8;
		const VCMMisQuantities r = ApplyBsdfSamplingUpdate( q, cosOut, 0.5, 0.25, true, norm );
		CheckClose( r.dVCM, 0.0, 1e-15, "specular: dVCM = 0" );
		CheckClose( r.dVC,  3.0 * cosOut, 1e-15, "specular: dVC *= cos" );
		CheckClose( r.dVM,  5.0 * cosOut, 1e-15, "specular: dVM *= cos" );
	}

	// Degenerate bsdfDirPdfW = 0 kills the chain.
	{
		const VCMMisQuantities r = ApplyBsdfSamplingUpdate( q, 0.5, 0.0, 0.1, false, norm );
		CheckClose( r.dVCM, 0.0, 1e-15, "pFwd=0: dVCM = 0" );
		CheckClose( r.dVC,  0.0, 1e-15, "pFwd=0: dVC = 0" );
		CheckClose( r.dVM,  0.0, 1e-15, "pFwd=0: dVM = 0" );
	}

	// Order-of-assignment check.  In the non-specular branch,
	// dVC and dVM must read the OLD dVCM.  If the implementation
	// mistakenly assigned dVCM first, dVC would use 1/bsdfDirPdfW
	// instead of the incoming q.dVCM.  The below inputs make those
	// two outcomes visibly different.
	{
		VCMMisQuantities qTest;
		qTest.dVCM = 10.0;       // old dVCM
		qTest.dVC  = 0.0;
		qTest.dVM  = 0.0;
		const Scalar cosOut = 1.0;
		const Scalar pFwd = 0.5; // would give 1/pFwd = 2.0, very different from 10.0
		const Scalar pRev = 0.0; // cancels the qTest.dVC*pRev term
		const VCMNormalization n0 = ComputeNormalization( 100, 100, 0.0, true, true );
		const VCMMisQuantities r = ApplyBsdfSamplingUpdate( qTest, cosOut, pFwd, pRev, false, n0 );
		//   factor = 1 / 0.5 = 2
		//   dVC = 2 * (0 * 0 + 10 + 0) = 20   <-- reads OLD dVCM (= 10)
		//   dVM = 2 * (0 * 0 + 10*0 + 1) = 2
		//   dVCM = 1 / 0.5 = 2
		CheckClose( r.dVC,  20.0, 1e-15, "order: dVC reads OLD dVCM" );
		CheckClose( r.dVM,  2.0,  1e-15, "order: dVM reads OLD dVCM" );
		CheckClose( r.dVCM, 2.0,  1e-15, "order: new dVCM = 1/pFwd" );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 6: End-to-end synthetic light path
//
// Trace a 2-bounce light path through the recurrence and compare
// against hand-computed expected values.  All inputs are chosen so
// the arithmetic is tractable.
//
// Init at a finite area light:
//   directPdfA = 0.25, emissionPdfW = 0.05, cosLight = 0.5
// First bounce lands on a non-specular surface at distance^2=1 with
//   cosThetaFix = 0.5, sampled BSDF with
//   cosThetaOut = 0.5, bsdfDirPdfW = 0.5, bsdfRevPdfW = 0.25.
// Merging disabled (radius=0) to keep the arithmetic simple.
//////////////////////////////////////////////////////////////////////
static void TestEndToEndSyntheticPath()
{
	printf( "Test 6: End-to-end synthetic light path\n" );

	// Radius 0 => mMisVmWeightFactor = 0, mMisVcWeightFactor = 0.
	// The recurrence collapses to pure-VC (classic BDPT math).
	const VCMNormalization norm = ComputeNormalization( 100, 100, 0.0, true, false );
	CheckClose( norm.mMisVmWeightFactor, 0.0, 1e-15, "sanity: mMisVmWeightFactor=0 with r=0" );
	CheckClose( norm.mMisVcWeightFactor, 0.0, 1e-15, "sanity: mMisVcWeightFactor=0 with r=0" );

	// Init at light.
	VCMMisQuantities q = InitLight( 0.25, 0.05, 0.5, true, false, norm );
	CheckClose( q.dVCM, 5.0, 1e-15, "init: dVCM = 0.25/0.05 = 5" );
	CheckClose( q.dVC,  10.0, 1e-15, "init: dVC = 0.5/0.05 = 10" );
	CheckClose( q.dVM,  0.0, 1e-15, "init: dVM = 0 (r=0)" );

	// Geometric update at vertex 1.  This IS the first bounce from
	// the light, so applyDistSqToDVCM is true (light is finite).
	q = ApplyGeometricUpdate( q, 1.0, 0.5, true );
	CheckClose( q.dVCM, 5.0 * 1.0 / 0.5, 1e-15, "geo: dVCM = 5*1/0.5 = 10" );
	CheckClose( q.dVC,  10.0       / 0.5, 1e-15, "geo: dVC = 10/0.5 = 20" );
	CheckClose( q.dVM,  0.0,              1e-15, "geo: dVM stays 0" );

	// BSDF sample at vertex 1 (non-specular).  factor = 0.5/0.5 = 1.
	//   dVC = 1*(20*0.25 + 10 + 0) = 15
	//   dVM = 1*(0*0.25  + 10*0 + 1) = 1
	//   dVCM = 1/0.5 = 2
	q = ApplyBsdfSamplingUpdate( q, 0.5, 0.5, 0.25, false, norm );
	CheckClose( q.dVCM, 2.0,  1e-15, "bsdf: dVCM = 2" );
	CheckClose( q.dVC,  15.0, 1e-15, "bsdf: dVC = 15" );
	CheckClose( q.dVM,  1.0,  1e-15, "bsdf: dVM = 1 (even though merging off)" );

	// One more bounce: geometric update on vertex 2 with distSq=0.64, cos=0.8.
	// Gate is always true for non-first bounces.
	q = ApplyGeometricUpdate( q, 0.64, 0.8, true );
	CheckClose( q.dVCM, 2.0 * 0.64 / 0.8, 1e-15, "geo2: dVCM" );
	CheckClose( q.dVC,  15.0       / 0.8, 1e-15, "geo2: dVC" );
	CheckClose( q.dVM,  1.0        / 0.8, 1e-15, "geo2: dVM" );
}

//////////////////////////////////////////////////////////////////////
// Test 7: Specular chain does not read mMisVmWeightFactor
//
// A specular-only chain must be invariant to the normalization's
// merging factor because dVCM collapses to zero on each bounce.
//////////////////////////////////////////////////////////////////////
static void TestSpecularChainIndependence()
{
	printf( "Test 7: Specular chain independence\n" );

	const VCMNormalization normA = ComputeNormalization( 100, 100, 0.05, true, true );
	const VCMNormalization normB = ComputeNormalization( 100, 100, 0.5,  true, true );

	VCMMisQuantities q;
	q.dVCM = 1.0;
	q.dVC  = 2.0;
	q.dVM  = 3.0;

	VCMMisQuantities a = q;
	a = ApplyBsdfSamplingUpdate( a, 0.7, 1.0, 1.0, true, normA );
	a = ApplyBsdfSamplingUpdate( a, 0.6, 1.0, 1.0, true, normA );

	VCMMisQuantities b = q;
	b = ApplyBsdfSamplingUpdate( b, 0.7, 1.0, 1.0, true, normB );
	b = ApplyBsdfSamplingUpdate( b, 0.6, 1.0, 1.0, true, normB );

	CheckClose( a.dVCM, b.dVCM, 1e-15, "specular chain: dVCM same under different VM factors" );
	CheckClose( a.dVC,  b.dVC,  1e-15, "specular chain: dVC  same under different VM factors" );
	CheckClose( a.dVM,  b.dVM,  1e-15, "specular chain: dVM  same under different VM factors" );
	CheckClose( a.dVCM, 0.0, 1e-15, "specular chain: dVCM = 0" );
}


//////////////////////////////////////////////////////////////////////
// Test 8 (DL-469): partition with volume merging and thinning.
//
// Light subpath x0 (area light) -> x1 surface -> x2 medium -> x3 medium
// -> x4 surface.  The recurrence's merge weight wLight at x3 (volume
// merge, eta = q eta_v, read through dVC) and at x4 (surface merge,
// read through dVM) must equal the brute-force sum over every
// light-side strategy (merges at the earlier vertices with THEIR
// factor, connections, the eye hitting the light), built from the
// area densities f_l (light walk) / r_l (eye walk) directly:
//   merge m:   (eta_m / eta_i) prod_{l=m}^{i-1} r_l / prod_{l=m+1}^{i} f_l
//   connect m: (1 / eta_i)     prod_{l=m}^{i-1} r_l / prod_{l=m}^{i} f_l
//   eye hit:   (1 / eta_i)     prod_{l=0}^{i-1} r_l / prod_{l=0}^{i} f_l
// so the balance weights 1 / (wLight + 1 + wCamera) sum to 1 over the
// strategies only when every factor (including the thinning q) is the
// one the estimator actually has.  Run at q = 1 and q = 0.1.
//////////////////////////////////////////////////////////////////////
static void TestVolumeMergePartition( const Scalar q )
{
	printf( "Test 8: volume-merge partition, q = %g\n", (double)q );
	VCMNormalization norm = ComputeNormalization( 100, 100, 0.05, true, true );
	SetVolumeMergeRadius( norm, 0.2, q, 0 );
	CheckClose( norm.mMisVolumeWeightFactor,
		q * 100.0 * 100.0 * ( 4.0 / 3.0 ) * kPI * 0.2 * 0.2 * 0.2, 1e-9, "eta_v carries q" );

	const Scalar etaS = norm.mMisVmWeightFactor;
	const Scalar etaV = norm.mMisVolumeWeightFactor;

	// Synthetic geometry / densities.
	const Scalar directPdfA = 0.3, emissionPdfW = 0.12, cosLight = 0.7;
	const Scalar d2[5] = { 0, 1.3, 0.8, 0.45, 2.1 };	// squared distances to x1..x4
	const Scalar c1 = 0.6, sig2 = 1.7, sig3 = 1.7, c4 = 0.9;
	const Scalar cosOut1 = 0.55;
	const Scalar dir1 = 0.4, rev1 = 0.35;	// at x1
	const Scalar dir2 = 0.0796, rev2 = 0.0796;	// isotropic phase at x2
	const Scalar dir3 = 0.0796, rev3 = 0.0796;	// at x3
	const Scalar rev4 = 0.31;		// x4's reverse pdf (toward x3)
	const Scalar rev3m = 0.0796;	// x3's reverse pdf for the merge AT x3

	VCMMisQuantities m = InitLight( directPdfA, emissionPdfW, cosLight, true, false, norm );
	m = ApplyGeometricUpdate( m, d2[1], c1, true );
	m = ApplyBsdfSamplingUpdate( m, cosOut1, dir1, rev1, false, norm, false );
	m = ApplyGeometricUpdate( m, d2[2], sig2, true );
	m = ApplyBsdfSamplingUpdate( m, sig2, dir2, rev2, false, norm, true );
	m = ApplyGeometricUpdate( m, d2[3], sig3, true );
	const VCMMisQuantities at3 = m;
	m = ApplyBsdfSamplingUpdate( m, sig3, dir3, rev3, false, norm, true );
	m = ApplyGeometricUpdate( m, d2[4], c4, true );
	const VCMMisQuantities at4 = m;

	// Area densities.
	Scalar f[5], r[4];
	f[0] = directPdfA;
	f[1] = ( emissionPdfW / directPdfA ) * c1 / d2[1];
	f[2] = dir1 * sig2 / d2[2];
	f[3] = dir2 * sig3 / d2[3];
	f[4] = dir3 * c4 / d2[4];
	r[0] = rev1 * cosLight / d2[1];
	r[1] = rev2 * cosOut1 / d2[2];
	r[2] = rev3 * sig2 / d2[3];
	r[3] = rev4 * sig3 / d2[4];
	const Scalar eta[5] = { 0, etaS, etaV, etaV, etaS };

	auto brute = [&]( const int i, const Scalar rLast ) {
		// rLast replaces r[i-1] by the eye's actual reverse density at
		// the merge (the same value the code passes).
		Scalar rr[4] = { r[0], r[1], r[2], r[3] };
		rr[i - 1] = rLast;
		Scalar sum = 0;
		for( int mm = 1; mm < i; mm++ ) {		// merges
			Scalar t = eta[mm] / eta[i];
			for( int l = mm; l <= i - 1; l++ ) t *= rr[l];
			for( int l = mm + 1; l <= i; l++ ) t /= f[l];
			sum += t;
		}
		for( int mm = 0; mm <= i; mm++ ) {		// connections (mm >= 1) and the eye hit (mm = 0)
			Scalar t = Scalar( 1 ) / eta[i];
			for( int l = mm; l <= i - 1; l++ ) t *= rr[l];
			for( int l = mm; l <= i; l++ ) t /= f[l];
			sum += t;
		}
		return sum;
	};

	// Merge at x3 (volume): wLight = (dVCM + dVC * rev) / (q eta_v).
	const Scalar rLast3 = rev3m * sig2 / d2[3];
	const Scalar w3 = ( at3.dVCM + at3.dVC * rev3m ) / etaV;
	CheckClose( w3 / brute( 3, rLast3 ), 1.0, 1e-10, "volume merge at x3: recurrence == brute force" );

	// Merge at x4 (surface): wLight = dVCM / eta_s + dVM * rev.
	const Scalar w4 = at4.dVCM * norm.mMisVcWeightFactor + at4.dVM * rev4;
	CheckClose( w4 / brute( 4, r[3] ), 1.0, 1e-10, "surface merge at x4 after medium vertices: recurrence == brute force" );

	// dVM == dVC / eta_s survives the medium updates.
	CheckClose( at4.dVM * etaS / at4.dVC, 1.0, 1e-12, "dVM == dVC / eta_s through medium vertices" );
}

//////////////////////////////////////////////////////////////////////
// Test 9 (DL-470): the MERGE's light-side depth-cap window.
//
// Test 8's light subpath, now with the DL-467 affine steps stamped the
// way ConvertLightSubpath stamps them (VCMTransfer: geometric update,
// stamp, BSDF update -> step of the NEXT record), and the stored-pool
// replay ReplayStepWindow keeping levels 1..K.  Level L of a merge at
// x_i is the connection whose eye part covers x_{i-L+1}..x_i and the
// merge at x_{i-L+1} (level 1: the connection ending at x_i; the merge
// at x_i is the strategy itself).  For every K the windowed wLight must
// equal the brute-force sum over exactly the strategies of level <= K
// -- i.e. a cut drops exactly the strategies whose eye walk is too
// long, and nothing else.
//////////////////////////////////////////////////////////////////////
static void TestMergeWindowPartition( const Scalar q )
{
	printf( "Test 9: merge light-side window partition, q = %g\n", (double)q );
	VCMNormalization norm = ComputeNormalization( 100, 100, 0.05, true, true );
	SetVolumeMergeRadius( norm, 0.2, q, 0 );
	const Scalar etaS = norm.mMisVmWeightFactor;
	const Scalar etaV = norm.mMisVolumeWeightFactor;

	const Scalar directPdfA = 0.3, emissionPdfW = 0.12, cosLight = 0.7;
	const Scalar d2[5] = { 0, 1.3, 0.8, 0.45, 2.1 };
	const Scalar c1 = 0.6, sig2 = 1.7, sig3 = 1.7, c4 = 0.9;
	const Scalar cosOut1 = 0.55;
	const Scalar dir1 = 0.4, rev1 = 0.35;
	const Scalar dir2 = 0.0796, rev2 = 0.0796;
	const Scalar dir3 = 0.0796, rev3 = 0.0796;
	const Scalar rev4 = 0.31;
	const Scalar rev3m = 0.0796;

	// Records 0..4 with their stamped steps, mirroring ConvertLightSubpath.
	VCMMisQuantities rec[5];
	VCMTransfer xfer;
	VCMMisQuantities m = InitLight( directPdfA, emissionPdfW, cosLight, true, false, norm );
	xfer.StampAndRestart( m ); rec[0] = m;
	const Scalar cosFix[5] = { 0, c1, sig2, sig3, c4 };
	const Scalar outCos[4] = { 0, cosOut1, sig2, sig3 };
	const Scalar dirs[4] = { 0, dir1, dir2, dir3 };
	const Scalar revs[4] = { 0, rev1, rev2, rev3 };
	const bool medium[5] = { false, false, true, true, false };
	for( int i = 1; i <= 4; i++ ) {
		m = ApplyGeometricUpdate( m, d2[i], cosFix[i], true );
		xfer.ComposeGeometric( cosFix[i] );
		xfer.StampAndRestart( m ); rec[i] = m;
		if( i < 4 ) {
			xfer.ComposeBsdf( m, outCos[i], dirs[i], revs[i], false, norm, medium[i] );
			m = ApplyBsdfSamplingUpdate( m, outCos[i], dirs[i], revs[i], false, norm, medium[i] );
		}
	}
	VCMStep steps[5];
	for( int i = 0; i < 5; i++ ) {
		steps[i].xf = static_cast<float>( rec[i].xf );
		steps[i].xgVC = static_cast<float>( rec[i].xgVC );
		steps[i].xgVM = static_cast<float>( rec[i].xgVM );
	}

	Scalar f[5], r[4];
	f[0] = directPdfA;
	f[1] = ( emissionPdfW / directPdfA ) * c1 / d2[1];
	f[2] = dir1 * sig2 / d2[2];
	f[3] = dir2 * sig3 / d2[3];
	f[4] = dir3 * c4 / d2[4];
	r[0] = rev1 * cosLight / d2[1];
	r[1] = rev2 * cosOut1 / d2[2];
	r[2] = rev3 * sig2 / d2[3];
	r[3] = rev4 * sig3 / d2[4];
	const Scalar eta[5] = { 0, etaS, etaV, etaV, etaS };

	// Strategies of level <= K only: index mm >= i - K + 1.
	auto brute = [&]( const int i, const Scalar rLast, const int K ) {
		Scalar rr[4] = { r[0], r[1], r[2], r[3] };
		rr[i - 1] = rLast;
		const int lo = i - K + 1;
		Scalar sum = 0;
		for( int mm = 1; mm < i; mm++ ) {
			if( mm < lo ) continue;
			Scalar t = eta[mm] / eta[i];
			for( int l = mm; l <= i - 1; l++ ) t *= rr[l];
			for( int l = mm + 1; l <= i; l++ ) t /= f[l];
			sum += t;
		}
		for( int mm = 0; mm <= i; mm++ ) {
			if( mm < lo ) continue;
			Scalar t = Scalar( 1 ) / eta[i];
			for( int l = mm; l <= i - 1; l++ ) t *= rr[l];
			for( int l = mm; l <= i; l++ ) t /= f[l];
			sum += t;
		}
		return sum;
	};

	char label[160];
	// K <= k: a cut (ReplayStepWindow is only called with kept <= k; at
	// K = k + 1 nothing is cut and the stored record is used verbatim).
	for( int K = 1; K <= 3; K++ ) {
		Scalar dVC, dVM;
		ReplayStepWindow( steps, 3, static_cast<std::size_t>( K ), dVC, dVM );
		const Scalar w3 = ( rec[3].dVCM + dVC * rev3m ) / etaV;
		snprintf( label, sizeof(label), "volume merge at x3, levels <= %d: window == brute force", K );
		CheckClose( w3 / brute( 3, rev3m * sig2 / d2[3], K ), 1.0, 1e-6, label );	// float records
	}
	for( int K = 1; K <= 4; K++ ) {
		Scalar dVC, dVM;
		ReplayStepWindow( steps, 4, static_cast<std::size_t>( K ), dVC, dVM );
		const Scalar w4 = rec[4].dVCM * norm.mMisVcWeightFactor + dVM * rev4;
		snprintf( label, sizeof(label), "surface merge at x4, levels <= %d: window == brute force", K );
		CheckClose( w4 / brute( 4, r[3], K ), 1.0, 1e-6, label );	// float records
	}
	// K = k + 1 (no cut): the stored record is the full sum.
	CheckClose( ( ( rec[3].dVCM + rec[3].dVC * rev3m ) / etaV ) / brute( 3, rev3m * sig2 / d2[3], 4 ), 1.0, 1e-10,
		"volume merge at x3, no cut: stored record == brute force" );
	CheckClose( ( rec[4].dVCM * norm.mMisVcWeightFactor + rec[4].dVM * rev4 ) / brute( 4, r[3], 5 ), 1.0, 1e-10,
		"surface merge at x4, no cut: stored record == brute force" );
	// A cut changes the weight (the s = 0 / deep strategies are real terms).
	{
		Scalar dVC, dVM;
		ReplayStepWindow( steps, 4, 4, dVC, dVM );
		Check( dVM < rec[4].dVM, "cutting level 5 (the eye hitting the light) lowers dVM" );
	}
}

//////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////
int Run()
{
	printf( "=== VCMRecurrence Unit Test ===\n" );

	TestComputeNormalization();
	TestInitLight();
	TestInitCamera();
	TestApplyGeometricUpdate();
	TestApplyBsdfSamplingUpdate();
	TestEndToEndSyntheticPath();
	TestSpecularChainIndependence();
	TestVolumeMergePartition( 1.0 );
	TestVolumeMergePartition( 0.1 );
	TestMergeWindowPartition( 1.0 );
	TestMergeWindowPartition( 0.1 );

	printf( "\nPassed: %d\nFailed: %d\n", g_pass, g_fail );
	if( g_fail > 0 ) {
		printf( "*** TEST SUITE FAILED ***\n" );
		return 1;
	}
	printf( "All tests passed.\n" );
	return 0;
}

} // namespace Suite_VCMRecurrenceTest

// ============================================================================
//  Sub-suite: VCMSpectralRecurrenceTest (from VCMSpectralRecurrenceTest.cpp)
// ============================================================================
namespace Suite_VCMSpectralRecurrenceTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMSpectralRecurrenceTest.cpp - Unit test for the key HWSS
//    invariant: VCMMisQuantities (dVCM, dVC, dVM) are wavelength-
//    independent, so ConvertLightSubpath / ConvertEyeSubpath produce
//    identical MIS running quantities regardless of the hero
//    wavelength used to generate the BDPTVertex array.
//
//    The recurrence reads only area-measure PDFs, cosines, and
//    distances from the subpath — none of which depend on the
//    wavelength.  This test constructs a synthetic subpath, copies
//    it, perturbs the `throughputNM` field on the copy (simulating
//    a companion-wavelength re-evaluation), runs the converter on
//    both, and asserts the emitted LightVertex::mis and the parallel
//    VCMMisQuantities arrays are bit-identical.
//
//    Step 10 relies on this invariant: VCMSpectralRasterizer shares
//    the hero-wavelength VCMMisQuantities across companion wavelengths
//    instead of recomputing per wavelength.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void CheckEqual( Scalar a, Scalar b, const char* label )
{
	if( a == b ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s (a=%.20g b=%.20g)\n", label, (double)a, (double)b );
	}
}

// Tight-tolerance variant for values that go through RGBIlluminantSpectrum::Eval()
// compiled at two DIFFERENT call sites (once inlined inside VCMIntegrator.cpp's
// ConvertLightSubpath / this test's direct call, once inside the separately
// compiled VCMIntegrator::LightThroughputRadianceNM).  On this repo's macOS
// build (`-ffast-math` + associative math, see CLAUDE.md's fast-math entry)
// the SAME formula compiled at two call sites is not guaranteed bit-identical
// -- FP contraction/reassociation decisions depend on each call site's
// surrounding code, not just the formula.  Measured spread for this
// computation is ~1e-13 relative; a genuine "forgotten rebuild" bug (stale
// pre-clamp spectrum vs a post-clamp throughput, or the default-zero
// spectrum) differs by orders of magnitude more, so 1e-9 relative stays
// tight enough to catch the bug this test targets while tolerating the
// build's own FP nondeterminism.
static void CheckClose( Scalar a, Scalar b, const char* label )
{
	const double da = (double)a, db = (double)b;
	const double scale = ( fabs( da ) > fabs( db ) ? fabs( da ) : fabs( db ) );
	const double tol = 1e-9 * ( scale > 1.0 ? scale : 1.0 );
	if( fabs( da - db ) <= tol ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: %s (a=%.20g b=%.20g diff=%.3g)\n", label, da, db, fabs( da - db ) );
	}
}

static void BuildSyntheticLightSubpath( std::vector<BDPTVertex>& verts )
{
	verts.clear();

	// v[0] = LIGHT at (0,0,0) with +x normal, finite area light,
	// cosine-weighted emission, directPdfA = 1, emissionPdfW = 1.
	{
		BDPTVertex v;
		v.type = BDPTVertex::LIGHT;
		v.position = Point3( 0, 0, 0 );
		v.normal = Vector3( 1, 0, 0 );
		v.pdfFwd = 1.0;
		v.pdfRev = 0.0;
		v.emissionPdfW = 1.0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.isBSSRDFEntry = false;
		v.throughput = RISEPel( 1, 1, 1 );
		v.throughputNM = 1.0;
		verts.push_back( v );
	}
	// v[1] = SURFACE at (2,0,0) with -x normal, distance 2, cosine 1.
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 2, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.25;	// cosine-weighted area PDF on second vertex
		v.pdfRev = 0.25;
		v.emissionPdfW = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.isBSSRDFEntry = false;
		v.throughput = RISEPel( 0.5, 0.5, 0.5 );
		v.throughputNM = 0.5;
		verts.push_back( v );
	}
	// v[2] = SURFACE at (5,0,0), distance 3 from v[1], cosine 1.
	{
		BDPTVertex v;
		v.type = BDPTVertex::SURFACE;
		v.position = Point3( 5, 0, 0 );
		v.normal = Vector3( -1, 0, 0 );
		v.pdfFwd = 0.111111111111;
		v.pdfRev = 0.111111111111;
		v.emissionPdfW = 0;
		v.cosAtGen = 1.0;
		v.isDelta = false;
		v.isConnectible = true;
		v.isBSSRDFEntry = false;
		v.throughput = RISEPel( 0.25, 0.25, 0.25 );
		v.throughputNM = 0.25;
		verts.push_back( v );
	}
}


//////////////////////////////////////////////////////////////////////
// Stage C slice 2: the stored light-subpath throughput's RGB -> nm
// projection carries the reference illuminant, not a flat luma scalar.
//
// The LightVertexStore holds Pel throughputs (the light pass is not
// wavelength-matched to the eye pass), and the NM merge estimator
// projects them through VCMIntegrator::LightThroughputRadianceNM.
//
// CORRECTED (post-09d723b6): production no longer calls
// LightThroughputRadianceNM at merge time.  It has zero production
// callers now -- the NM merge estimator instead reads the per-vertex
// cached `lv.throughputSpectrum.Eval(nm)` (an RGBIlluminantSpectrum
// built once, at each of the three throughput writers, by
// VCMIntegrator::LightThroughputSpectrum -- deposit in
// ConvertLightSubpath, LightVertexStore::ClampOutlierThroughputs, and
// the VCMRasterizerBase median clamp).  LightThroughputRadianceNM
// itself is exactly `LightThroughputSpectrum(p).Eval(nm)`, so it
// remains a faithful equivalent for exercising the projection formula
// in this test, but it is no longer "the same function production
// calls" -- see the ConvertLightSubpath-based assertions below, which
// pin the cached field itself against this free function.
//
// It used to be `0.2126 r + 0.7152 g + 0.0722 b`: one scalar reused at
// every wavelength.  A flat spectrum resolves to (1.205, 0.948, 0.909)
// on this film, so the VM (merge) strategies landed on a different
// chroma from the VC (connect) strategies they share a MIS partition
// with, and a coloured light merged GREY.
//
// Mutation guard: restore the luma projection and every ratio below
// becomes exactly 1.0.
//////////////////////////////////////////////////////////////////////
static void TestLightThroughputCarriesIlluminant()
{
	printf( "\nLightThroughputRadianceNM -- illuminant shape\n" );

	// (1) WHITE throughput must equal the Y-normalised reference
	// illuminant itself, wavelength for wavelength.
	const double nms[] = { 420, 450, 500, 550, 600, 650, 700 };
	bool whiteTracksD65 = true;
	for( int i = 0; i < 7; i++ ) {
		const double got = double( VCMIntegrator::LightThroughputRadianceNM(
			RISEPel( 1, 1, 1 ), Scalar( nms[i] ) ) );
		const double want = double(
			RGBIlluminantSpectrum::ReferenceIlluminant( Scalar( nms[i] ) ) );
		if( fabs( got - want ) > 1e-3 * ( want > 1.0 ? want : 1.0 ) ) {
			whiteTracksD65 = false;
			printf( "  at %g nm: got %.6f, D65norm %.6f\n", nms[i], got, want );
		}
	}
	if( whiteTracksD65 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: white throughput != reference illuminant\n" );
	}

	// (2) ... and is therefore NOT wavelength-flat.  This is the check
	// the old luma projection fails: it returned 1.0 at both.
	const double w450 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 1, 1, 1 ), Scalar( 450 ) ) );
	const double w650 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 1, 1, 1 ), Scalar( 650 ) ) );
	const double d65_450 = double(
		RGBIlluminantSpectrum::ReferenceIlluminant( Scalar( 450 ) ) );
	const double d65_650 = double(
		RGBIlluminantSpectrum::ReferenceIlluminant( Scalar( 650 ) ) );
	printf( "  white: S(450) = %.6f, S(650) = %.6f, ratio = %.6f "
		"(D65norm ratio %.6f; was 1.000000)\n",
		w450, w650, w650 / w450, d65_650 / d65_450 );
	// 1e-3 relative, not exact: the authored-white sigmoid is ~0.99999
	// rather than identically 1 and its residual varies slightly with
	// wavelength, so the ratio tracks D65norm's to ~5e-5, not to the
	// last bit.  This tolerance is still ~6000x tighter than the
	// mutation it guards (the luma projection gives exactly 1.0).
	if( fabs( w650 / w450 - d65_650 / d65_450 ) < 1e-3 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: white S(650)/S(450) != the D65-normalised ratio\n" );
	}
	if( fabs( w650 / w450 - 1.0 ) > 1e-3 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: white throughput is wavelength-FLAT (luma projection)\n" );
	}

	// (3) A coloured throughput must be chromatic, not grey.  Red and
	// blue throughputs of equal luma used to give the IDENTICAL spectrum.
	const double r650 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 1.0, 0.2, 0.2 ), Scalar( 650 ) ) );
	const double r450 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 1.0, 0.2, 0.2 ), Scalar( 450 ) ) );
	const double b650 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 0.2, 0.2, 1.0 ), Scalar( 650 ) ) );
	const double b450 = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( 0.2, 0.2, 1.0 ), Scalar( 450 ) ) );
	printf( "  red throughput S(650)/S(450) = %.6f; "
		"blue throughput S(650)/S(450) = %.6f\n",
		r650 / r450, b650 / b450 );
	if( r650 / r450 > 2.0 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: red throughput is not red-weighted\n" );
	}
	if( b650 / b450 < 0.5 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: blue throughput is not blue-weighted\n" );
	}

	// (4) A negative component must not flip the max-channel scale.
	// EnsurePositve guards this at the projection boundary.
	const double neg = double( VCMIntegrator::LightThroughputRadianceNM(
		RISEPel( -0.5, 0.3, 0.1 ), Scalar( 550 ) ) );
	if( neg >= 0.0 ) { g_pass++; } else {
		g_fail++;
		printf( "  FAIL: a negative component produced negative radiance (%.6f)\n", neg );
	}
}

int Run()
{
	printf( "VCMSpectralRecurrenceTest: HWSS wavelength-invariance\n" );

	// Both paths use the same VCM normalization (the recurrence
	// constants are scene-wide, not wavelength-dependent).
	const VCMNormalization norm = ComputeNormalization(
		256, 256, 0.05, true, true );

	std::vector<BDPTVertex> heroVerts;
	BuildSyntheticLightSubpath( heroVerts );

	// Companion wavelength: every throughputNM differs, but positions,
	// normals, cosines, and area PDFs are identical — exactly what
	// BDPTIntegrator::RecomputeSubpathThroughputNM produces.
	std::vector<BDPTVertex> compVerts = heroVerts;
	for( std::size_t i = 0; i < compVerts.size(); i++ ) {
		compVerts[i].throughputNM *= 3.7;	// arbitrary scale
	}

	std::vector<LightVertex> heroOut, compOut;
	std::vector<VCMMisQuantities> heroMis, compMis;

	VCMIntegrator::ConvertLightSubpath( heroVerts, norm, heroOut, &heroMis );
	VCMIntegrator::ConvertLightSubpath( compVerts, norm, compOut, &compMis );

	// Assertion 1: the parallel VCMMisQuantities arrays are
	// bit-identical — the recurrence does not read throughputNM.
	if( heroMis.size() == compMis.size() ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: heroMis.size != compMis.size\n" );
	}

	for( std::size_t i = 0; i < heroMis.size() && i < compMis.size(); i++ ) {
		char lbl[64];
		snprintf( lbl, sizeof( lbl ), "mis[%zu].dVCM invariant", i );
		CheckEqual( heroMis[i].dVCM, compMis[i].dVCM, lbl );
		snprintf( lbl, sizeof( lbl ), "mis[%zu].dVC invariant", i );
		CheckEqual( heroMis[i].dVC, compMis[i].dVC, lbl );
		snprintf( lbl, sizeof( lbl ), "mis[%zu].dVM invariant", i );
		CheckEqual( heroMis[i].dVM, compMis[i].dVM, lbl );
	}

	// Assertion 2: the emitted LightVertex records carry the same MIS
	// quantities regardless of wavelength.  (They carry different
	// throughput because the Pel RISEPel field is still populated from
	// the source BDPTVertex, but mis state is wavelength-free.)
	if( heroOut.size() == compOut.size() ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: heroOut.size != compOut.size\n" );
	}

	for( std::size_t i = 0; i < heroOut.size() && i < compOut.size(); i++ ) {
		char lbl[64];
		snprintf( lbl, sizeof( lbl ), "lv[%zu].mis.dVCM invariant", i );
		CheckEqual( heroOut[i].mis.dVCM, compOut[i].mis.dVCM, lbl );
		snprintf( lbl, sizeof( lbl ), "lv[%zu].mis.dVC invariant", i );
		CheckEqual( heroOut[i].mis.dVC, compOut[i].mis.dVC, lbl );
		snprintf( lbl, sizeof( lbl ), "lv[%zu].mis.dVM invariant", i );
		CheckEqual( heroOut[i].mis.dVM, compOut[i].mis.dVM, lbl );
	}

	// Assertion 2b: pin the production cache.  ConvertLightSubpath is
	// one of the three sites that must build `throughputSpectrum`
	// (deposit) -- verify every vertex it emits carries a cache that
	// matches (see CheckClose above for why this is a tight tolerance
	// rather than `==`) what LightThroughputRadianceNM computes fresh
	// from the same `throughput`.  Both sides go through the identical
	// LightThroughputSpectrum() construction, so a forgotten rebuild
	// after a future write site would leave `throughputSpectrum` stale
	// by orders of magnitude more than this test's tolerance (typically
	// the zero spectrum from LightVertex's default constructor) and
	// this would catch it immediately instead of only showing up as a
	// silently-black merge contribution.
	{
		const double checkNMs[2] = { 450.0, 650.0 };
		for( std::size_t i = 0; i < heroOut.size(); i++ ) {
			for( int k = 0; k < 2; k++ ) {
				const Scalar nm = Scalar( checkNMs[k] );
				const Scalar cached = heroOut[i].throughputSpectrum.Eval( nm );
				const Scalar fresh = VCMIntegrator::LightThroughputRadianceNM(
					heroOut[i].throughput, nm );
				char lbl[80];
				snprintf( lbl, sizeof( lbl ),
					"lv[%zu].throughputSpectrum.Eval(%g) ~= LightThroughputRadianceNM",
					i, checkNMs[k] );
				CheckClose( cached, fresh, lbl );
			}
		}
	}

	// Assertion 2c: the default-constructed LightVertex's
	// throughputSpectrum must evaluate to exactly 0 at every
	// wavelength -- this is the silent-zero failure signature a
	// forgotten rebuild at some future fourth write site would
	// produce (LightVertex's default ctor leaves `throughput` at
	// (0,0,0) and builds throughputSpectrum from that same zero
	// triple, per its header comment).
	{
		LightVertex defaultLv;
		const double checkNMs[3] = { 450.0, 550.0, 650.0 };
		bool allZero = true;
		for( int k = 0; k < 3; k++ ) {
			const Scalar v = defaultLv.throughputSpectrum.Eval( Scalar( checkNMs[k] ) );
			if( v != Scalar( 0 ) ) {
				allZero = false;
				printf( "  FAIL: default LightVertex throughputSpectrum.Eval(%g) = %.6f, want 0\n",
					checkNMs[k], (double)v );
			}
		}
		if( allZero ) { g_pass++; } else { g_fail++; }
	}

	// Assertion 3: ConvertEyeSubpath exhibits the same invariance.
	std::vector<BDPTVertex> heroEye, compEye;
	BuildSyntheticLightSubpath( heroEye );
	heroEye[0].type = BDPTVertex::CAMERA;
	heroEye[0].pdfFwd = 1.0;
	heroEye[0].emissionPdfW = 1.0;
	heroEye[0].cosAtGen = 1.0;
	compEye = heroEye;
	for( std::size_t i = 0; i < compEye.size(); i++ ) {
		compEye[i].throughputNM *= 2.3;
	}

	std::vector<VCMMisQuantities> heroEyeMis, compEyeMis;
	VCMIntegrator::ConvertEyeSubpath( heroEye, norm, heroEyeMis );
	VCMIntegrator::ConvertEyeSubpath( compEye, norm, compEyeMis );

	if( heroEyeMis.size() == compEyeMis.size() ) {
		g_pass++;
	} else {
		g_fail++;
		printf( "  FAIL: heroEyeMis.size != compEyeMis.size\n" );
	}

	for( std::size_t i = 0; i < heroEyeMis.size() && i < compEyeMis.size(); i++ ) {
		char lbl[64];
		snprintf( lbl, sizeof( lbl ), "eyeMis[%zu].dVCM invariant", i );
		CheckEqual( heroEyeMis[i].dVCM, compEyeMis[i].dVCM, lbl );
		snprintf( lbl, sizeof( lbl ), "eyeMis[%zu].dVC invariant", i );
		CheckEqual( heroEyeMis[i].dVC, compEyeMis[i].dVC, lbl );
		snprintf( lbl, sizeof( lbl ), "eyeMis[%zu].dVM invariant", i );
		CheckEqual( heroEyeMis[i].dVM, compEyeMis[i].dVM, lbl );
	}

	TestLightThroughputCarriesIlluminant();

	printf( "Passed: %d\n", g_pass );
	printf( "Failed: %d\n", g_fail );
	if( g_fail == 0 ) {
		printf( "All tests passed.\n" );
		return 0;
	}
	printf( "FAILED.\n" );
	return 1;
}

} // namespace Suite_VCMSpectralRecurrenceTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "VCMEyePostPassTest") == 0) {
		++ran;
		std::printf("\n--- [VCMEyePostPassTest] ---\n");
		const int rc = Suite_VCMEyePostPassTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMEyePostPassTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "VCMLightPostPassTest") == 0) {
		++ran;
		std::printf("\n--- [VCMLightPostPassTest] ---\n");
		const int rc = Suite_VCMLightPostPassTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMLightPostPassTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "VCMLightVertexStoreTest") == 0) {
		++ran;
		std::printf("\n--- [VCMLightVertexStoreTest] ---\n");
		const int rc = Suite_VCMLightVertexStoreTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMLightVertexStoreTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "VCMRecurrenceTest") == 0) {
		++ran;
		std::printf("\n--- [VCMRecurrenceTest] ---\n");
		const int rc = Suite_VCMRecurrenceTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMRecurrenceTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "VCMSpectralRecurrenceTest") == 0) {
		++ran;
		std::printf("\n--- [VCMSpectralRecurrenceTest] ---\n");
		const int rc = Suite_VCMSpectralRecurrenceTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMSpectralRecurrenceTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== VCMRecurrenceSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
