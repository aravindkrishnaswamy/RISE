//////////////////////////////////////////////////////////////////////
//
//  HairPlumbingSuiteTest.cpp
//  Consolidated hair material chunk, tangent plumbing, and interior-medium skip tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iostream>
#include "../src/Library/Geometry/HairGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Managers/LightManager.h"
#include "../src/Library/Rendering/LuminaryManager.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Lights/DirectionalLight.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/HomogeneousMedium.h"
#include "../src/Library/Materials/IsotropicPhaseFunction.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/RISE_API.h"
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <cstdlib>
#ifdef _WIN32
	#include <process.h>
	#include <io.h>
	#define getpid _getpid
	#define RISE_TEST_DUP    _dup
	#define RISE_TEST_DUP2   _dup2
	#define RISE_TEST_CLOSE  _close
	#define RISE_TEST_FILENO _fileno
#else
	#include <unistd.h>			// getpid(), dup(), dup2(), close()
	#define RISE_TEST_DUP    dup
	#define RISE_TEST_DUP2   dup2
	#define RISE_TEST_CLOSE  close
	#define RISE_TEST_FILENO fileno
#endif
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/Math3D/VectorsOps.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Materials/HairBSDF.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "TestTempDir.h"
#include "../src/Library/Functions/ConstantFunctions.h"
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Geometry/Geometry.h"
#include "../src/Library/Geometry/SDFGeometry.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Modifiers/NormalMap.h"
#include "../src/Library/Modifiers/ReliefModifier.h"
#include "../src/Library/Painters/Function2DScalarPainter.h"
#include "../src/Library/Objects/CSGObject.h"

// ============================================================================
//  Sub-suite: HairInteriorMediumSkipTest (from HairInteriorMediumSkipTest.cpp)
// ============================================================================
namespace Suite_HairInteriorMediumSkipTest {
//////////////////////////////////////////////////////////////////////
//
//  HairInteriorMediumSkipTest.cpp - Regression guard for DL-97:
//    the medium-stack walks' `HasTrueGeomSide()` skip (DL-70 sites
//    1/2: `LightSampler.cpp`'s NEE shadow walk, `BDPTIntegrator.cpp`'s
//    `EvalConnectionTransmittanceImpl` connection walk) makes a
//    `HairGeometry` crossing that carries a non-null
//    `IObject::GetInteriorMedium()` invisible to shadow-ray /
//    connection-ray medium transmittance -- the object is never
//    pushed onto (or removed from) the medium stack on such a
//    crossing, so a hair strand's interior medium is never applied on
//    NEE or BDPT connection rays.
//
//  WHY THIS IS JUDGED BENIGN, NOT FIXED
//
//    `HairGeometry::RayElementIntersection` unconditionally sets
//    `ri.range2 = ri.range` -- "no volume: exit == entry" (its own
//    class comment) -- so the intersection reports a ZERO-LENGTH
//    chord.  A push/pop medium walk has nothing to integrate over a
//    zero-length chord either way, so the skip's OUTPUT matches what
//    a correct recovery would compute today: nothing.  The row was
//    "not verified as an enforced invariant" -- nothing in the
//    codebase PINNED that `range2 == range` always holds for a
//    ray-derived hit, so a future geometry/modifier change could
//    silently break the premise the skip's correctness rests on.
//
//  WHAT THIS FILE PROVES
//
//    Test 1 (the invariant).  Fires several rays at a wide hair strand
//    from different angles/offsets and asserts `range2 == range`
//    EXACTLY on every hit, and that `bGeomNormalRayDerived` /
//    `!HasTrueGeomSide()` is set -- pinning the premise DL-97's
//    "judged benign" verdict rests on.
//
//    Test 2 (NEE, LightSampler.cpp sites 1/2 -- END TO END).  A hair
//    strand with a real, non-null `HomogeneousMedium` interior sits
//    between a Lambertian receiver and a directional light.  If the
//    skip were ever removed without real push/pop handling in its
//    place, the strand's crossing would push the medium once and
//    never remove it (the un-recovered raw dot is unconditionally
//    negative on a ray-derived normal), extinguishing the light over
//    the remaining `RISE_INFINITY` distance -- exactly the DL-70
//    failure mode this skip exists to prevent.  MONEY: the light
//    still reaches the receiver at (very nearly) its no-medium value.
//
//    Test 3 (BDPT connection walk, `BDPTIntegrator::
//    EvalConnectionTransmittance` -- END TO END, the sibling site DL-97
//    also names).  Connects two points whose straight-line segment
//    crosses the SAME hair-strand-with-medium fixture and asserts the
//    returned transmittance is (very nearly) 1.0 -- i.e. the medium is
//    not silently applied over the connection either.
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `dl96`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

namespace
{
	//! A wide, straight hair strand along X through the origin --
	//! mirrors tests/GeomNormalOrientationSitesTest.cpp's
	//! `BuildWideStrand`/tests/HairSSSEntryNormalTest.cpp's
	//! `MakeWideHairStrand`.
	Object* BuildWideStrand()
	{
		std::vector<HairGeometry::StrandDesc> strands( 1 );
		strands[0].controlPoints.push_back( Point3( -2, 0, 0 ) );
		strands[0].controlPoints.push_back( Point3(  2, 0, 0 ) );
		strands[0].rootWidth = 1.0;
		strands[0].tipWidth  = 1.0;
		strands[0].rootUV    = Point2( 0, 0 );

		HairGeometry* hair = new HairGeometry( strands );
		Object* o = new Object( hair );
		safe_release( hair );
		o->FinalizeTransformations();
		return o;
	}

	//! A clear dielectric (delta pass-through) so a shadow/connection
	//! ray traverses the strand geometrically instead of being
	//! occluded by it -- only the MEDIUM push/pop behaviour is under
	//! test.  Mirrors tests/GeomNormalOrientationSitesTest.cpp's
	//! `DielectricFixture`.
	struct DielectricFixture
	{
		UniformScalarPainter* tau;
		UniformScalarPainter* ior;
		UniformScalarPainter* scat;
		DielectricMaterial* material;

		explicit DielectricFixture( Scalar eta )
		{
			tau = new UniformScalarPainter( 1.0 );  tau->addref();
			ior = new UniformScalarPainter( eta );  ior->addref();
			scat = new UniformScalarPainter( 1000000.0 );  scat->addref();
			material = new DielectricMaterial( *tau, *ior, *scat, false );
			material->addref();
		}
		~DielectricFixture()
		{
			material->release();
			scat->release();
			ior->release();
			tau->release();
		}
	private:
		DielectricFixture( const DielectricFixture& );
		DielectricFixture& operator=( const DielectricFixture& );
	};

	IShader* MakeTrivialShader()
	{
		std::vector<IShaderOp*> noOps;
		IShader* pShader = 0;
		RISE_API_CreateStandardShader( &pShader, noOps );
		return pShader;
	}

	void Hit( IObject* pObj, const Ray& r, RayIntersection& ri )
	{
		ri.geometric.bHit = false;
		ri.geometric.range = RISE_INFINITY;
		ri.geometric.range2 = RISE_INFINITY;
		ri.geometric.ray = r;
		pObj->IntersectRay( ri, RISE_INFINITY, true, true, true );
	}
}

//////////////////////////////////////////////////////////////////////
// Test 1: the range2 == range invariant, on several crossings.
//////////////////////////////////////////////////////////////////////
static void TestZeroChordInvariant()
{
	std::cout << "Test 1: HairGeometry reports a zero-length chord (range2 == range) on every hit" << std::endl;

	Object* strand = BuildWideStrand();
	static const RasterizerState rast = {0};

	struct Probe { Point3 origin; Vector3 dir; const char* label; };
	const Probe probes[] = {
		{ Point3(  0.0, 0, -5 ), Vector3( 0, 0, 1 ), "straight-on, strand centre" },
		{ Point3(  1.0, 0, -5 ), Vector3( 0, 0, 1 ), "straight-on, off-centre along strand" },
		{ Point3(  0.3, 0.2, -5 ), Vector3( 0, 0, 1 ), "grazing offset in both Y and (implicit) width" },
		{ Point3( -5, 0.1, 0.05 ), Vector3( 1, 0, 0 ), "along-strand approach (endwise)" },
	};

	for( const Probe& p : probes )
	{
		RayIntersection ri( Ray( p.origin, p.dir ), rast );
		Hit( strand, ri.geometric.ray, ri );
		if( !ri.geometric.bHit ) {
			// Not every probe direction is guaranteed to cross a
			// finite-radius strand exactly -- only assert the
			// invariant on genuine hits; report misses for visibility.
			std::cout << "    (probe '" << p.label << "' did not hit -- skipped, not a failure)" << std::endl;
			continue;
		}
		std::cout << "    (diagnostic) '" << p.label << "' range=" << (double)ri.geometric.range << " range2=" << (double)ri.geometric.range2 << " delta=" << (double)(ri.geometric.range2 - ri.geometric.range) << std::endl;
		Check( std::fabs( (double)(ri.geometric.range2 - ri.geometric.range) ) < 1e-9 * std::max(1.0, (double)ri.geometric.range),
			( std::string("Test 1 MONEY: range2 == range (zero chord) on hit '") + p.label + "'" ).c_str() );
		Check( ri.geometric.bGeomNormalRayDerived,
			( std::string("Test 1: '") + p.label + "' reports bGeomNormalRayDerived" ).c_str() );
		Check( !ri.geometric.HasTrueGeomSide(),
			( std::string("Test 1: '") + p.label + "' has no true geometric side (HasTrueGeomSide() == false)" ).c_str() );
	}

	safe_release( strand );
}

//////////////////////////////////////////////////////////////////////
// Test 2: NEE shadow walk (LightSampler.cpp sites 1/2) does not leak
// the hair strand's interior medium.
//////////////////////////////////////////////////////////////////////
static void TestNEESkipDoesNotLeakMedium()
{
	std::cout << "Test 2: NEE shadow walk skips the hair crossing -- interior medium does not leak (LightSampler.cpp sites 1/2)" << std::endl;

	const Scalar eta = 1.5;
	const Scalar sigma_a = 0.25;

	Object* oHair = BuildWideStrand();
	DielectricFixture fx( eta );
	oHair->AssignMaterial( *fx.material );

	IsotropicPhaseFunction* phase = new IsotropicPhaseFunction();
	phase->addref();
	HomogeneousMedium* medium = new HomogeneousMedium(
		RISEPel( sigma_a, sigma_a, sigma_a ), RISEPel( 0, 0, 0 ), *phase );
	medium->addref();
	oHair->AssignInteriorMedium( *medium );

	ObjectManager* manager = new ObjectManager( false, false, 4, 8 );
	manager->addref();
	manager->AddItem( oHair, "medium_strand" );

	DirectionalLight* light = new DirectionalLight( 1.0, RISEPel( 1, 1, 1 ), Vector3( 0, 0, 1 ) );
	light->addref();
	LightManager* lights = new LightManager();
	lights->addref();
	lights->AddItem( light, "sun" );

	Scene* scene = new Scene();
	scene->addref();
	scene->SetObjectManager( manager );
	scene->SetLightManager( lights );

	IShader* pShader = MakeTrivialShader();
	IRayCaster* pICaster = 0;
	RISE_API_CreateRayCaster( &pICaster, false, 10, *pShader, true );
	RayCaster* pCaster = dynamic_cast<RayCaster*>( pICaster );
	Check( pCaster != 0, "Test 2: ray caster created" );

	if( pCaster )
	{
		pCaster->AttachScene( scene );
		pCaster->SetTransparentShadows( true );

		LightSampler* sampler = new LightSampler();
		sampler->addref();
		LuminaryManager::LuminariesList noLuminaries;
		sampler->Prepare( *scene, noLuminaries );

		UniformColorPainter* white = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
		white->addref();
		LambertianMaterial* lam = new LambertianMaterial( *white );
		lam->addref();

		RasterizerState rast = {0};
		// Receiver below the strand (which lies along X in the z = 0
		// plane), so the shadow ray to the +Z light crosses it.
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), rast );
		ri.bHit = true;
		ri.ptIntersection = Point3( 0, 0, -3 );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = Vector3( 0, 0, 1 );
		ri.onb.CreateFromW( ri.vNormal );
		ri.range = 8.0;

		// Fixture sanity: the shadow direction really crosses the
		// strand, and the crossing really is the zero-chord,
		// ray-derived kind Test 1 pins.
		RayIntersection probe( Ray( Point3( 0, 0, -3 ), Vector3( 0, 0, 1 ) ), rast );
		Hit( oHair, probe.geometric.ray, probe );
		Check( probe.geometric.bHit, "Test 2: fixture: the shadow direction crosses the strand" );
		Check( probe.geometric.bGeomNormalRayDerived, "Test 2: fixture: the strand reports bGeomNormalRayDerived" );
		Check( std::fabs( (double)(probe.geometric.range2 - probe.geometric.range) ) < 1e-9 * std::max(1.0, (double)probe.geometric.range), "Test 2: fixture: the crossing is the zero-chord kind (within Object::IntersectRay's epsilon back-off)" );

		RandomNumberGenerator rng;
		IndependentSampler isampler( rng );

		const RISEPel L = sampler->EvaluateDirectLighting(
			ri, *lam->GetBSDF(), lam, *pCaster, isampler,
			0, 0, false, 0 );

		// MONEY: the light is not extinguished.  A leaked medium would
		// push once and never remove, attenuating the remaining
		// RISE_INFINITY distance to the light and collapsing L to 0.
		Check( L.r > 0.05,
			"Test 2 MONEY: the hair crossing does not leak its interior medium down the rest of the shadow ray" );

		lam->release();
		white->release();
		sampler->release();
	}

	safe_release( pICaster );
	safe_release( pShader );
	safe_release( scene );
	safe_release( manager );
	safe_release( oHair );
	safe_release( lights );
	safe_release( light );
	safe_release( medium );
	safe_release( phase );
}

//////////////////////////////////////////////////////////////////////
// Test 3: BDPT connection walk (BDPTIntegrator.cpp's
// EvalConnectionTransmittance, the DL-97 sibling site) does not leak
// the hair strand's interior medium either.
//////////////////////////////////////////////////////////////////////
static void TestBDPTConnectionWalkDoesNotLeakMedium()
{
	std::cout << "Test 3: BDPT connection walk skips the hair crossing -- interior medium does not leak (BDPTIntegrator.cpp's EvalConnectionTransmittance)" << std::endl;

	const Scalar eta = 1.5;
	const Scalar sigma_a = 0.25;

	Object* oHair = BuildWideStrand();
	DielectricFixture fx( eta );
	oHair->AssignMaterial( *fx.material );

	IsotropicPhaseFunction* phase = new IsotropicPhaseFunction();
	phase->addref();
	HomogeneousMedium* medium = new HomogeneousMedium(
		RISEPel( sigma_a, sigma_a, sigma_a ), RISEPel( 0, 0, 0 ), *phase );
	medium->addref();
	oHair->AssignInteriorMedium( *medium );

	ObjectManager* manager = new ObjectManager( false, false, 4, 8 );
	manager->addref();
	manager->AddItem( oHair, "medium_strand" );

	LightManager* lights = new LightManager();
	lights->addref();

	Scene* scene = new Scene();
	scene->addref();
	scene->SetObjectManager( manager );
	scene->SetLightManager( lights );

	IShader* pShader = MakeTrivialShader();
	IRayCaster* pICaster = 0;
	RISE_API_CreateRayCaster( &pICaster, false, 10, *pShader, true );
	RayCaster* pCaster = dynamic_cast<RayCaster*>( pICaster );
	Check( pCaster != 0, "Test 3: ray caster created" );

	if( pCaster )
	{
		pCaster->AttachScene( scene );
		pCaster->SetTransparentShadows( true );

		// Fixture sanity: the connection segment (0,0,-3)->(0,0,5)
		// really crosses the strand, in the same zero-chord way.
		RasterizerState rast = {0};
		RayIntersection probe( Ray( Point3( 0, 0, -3 ), Vector3( 0, 0, 1 ) ), rast );
		Hit( oHair, probe.geometric.ray, probe );
		Check( probe.geometric.bHit, "Test 3: fixture: the connection segment crosses the strand" );
		Check( probe.geometric.bGeomNormalRayDerived, "Test 3: fixture: the strand reports bGeomNormalRayDerived" );
		Check( std::fabs( (double)(probe.geometric.range2 - probe.geometric.range) ) < 1e-9 * std::max(1.0, (double)probe.geometric.range), "Test 3: fixture: the crossing is the zero-chord kind (within Object::IntersectRay's epsilon back-off)" );

		const StabilityConfig stabilityCfg;
		BDPTIntegrator* integrator = new BDPTIntegrator( 8, 8, stabilityCfg );
		integrator->addref();

		const Point3 p1( 0, 0, -3 );
		const Point3 p2( 0, 0, 5 );
		const RISEPel T = integrator->EvalConnectionTransmittance(
			p1, p2, *scene, *pCaster, /*pStartMediumObject=*/0, /*pStartMedium=*/0 );

		std::cout << "    connection transmittance = (" << (double)T.r << ", " << (double)T.g << ", " << (double)T.b << ")" << std::endl;

		// MONEY: transmittance is (very nearly) 1.0 -- no medium was
		// silently applied over the connection despite the strand's
		// interior medium and the segment genuinely crossing it.
		const Scalar tol = 1e-6;
		Check( std::fabs( (double)T.r - 1.0 ) < tol, "Test 3 MONEY: connection transmittance R == 1.0 (no leaked medium)" );
		Check( std::fabs( (double)T.g - 1.0 ) < tol, "Test 3 MONEY: connection transmittance G == 1.0 (no leaked medium)" );
		Check( std::fabs( (double)T.b - 1.0 ) < tol, "Test 3 MONEY: connection transmittance B == 1.0 (no leaked medium)" );

		safe_release( integrator );
	}

	safe_release( pICaster );
	safe_release( pShader );
	safe_release( scene );
	safe_release( manager );
	safe_release( oHair );
	safe_release( lights );
	safe_release( medium );
	safe_release( phase );
}

int Run()
{
	std::cout << "=== HairInteriorMediumSkipTest (DL-97) ===" << std::endl;

	TestZeroChordInvariant();
	TestNEESkipDoesNotLeakMedium();
	TestBDPTConnectionWalkDoesNotLeakMedium();

	std::cout << "\nPassed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_HairInteriorMediumSkipTest

// ============================================================================
//  Sub-suite: HairMaterialChunkTest (from HairMaterialChunkTest.cpp)
// ============================================================================
namespace Suite_HairMaterialChunkTest {
//////////////////////////////////////////////////////////////////////
//
//  HairMaterialChunkTest.cpp - Contract test for the `hair_material`
//    chunk (Slice B of the hair/fur registration arc,
//    docs/HAIR_FUR_DESIGN.md section 4.2): registers the already-
//    implemented `HairMaterial` (src/Library/Materials/HairBSDF.{h,cpp},
//    HairMaterial.h) end-to-end so scenes can author `hair_material`
//    chunks.
//
//  WHAT THIS TEST OWNS (the parser / Job / registration surface, NOT
//  the BCSDF math -- that is HairBSDFTest.cpp's job):
//
//    1. EACH COLOUR TIER PARSES.  `color`, `sigma_a`, `eumelanin` alone,
//       `pheomelanin` alone, and both melanin slots together all
//       register a material whose GetBSDF()/GetSPF() are real,
//       non-null HairBRDF/HairSPF instances.
//
//    2. DEFAULTS APPLIED.  A chunk that omits beta_m/beta_n/alpha/ior
//       must behave EXACTLY like one that binds them explicitly to the
//       documented defaults (0.3/0.3/2.0/1.55) -- proved by asking the
//       two resulting HairBRDFs the same `value()` question and
//       checking bit-identical answers, not by inspecting internals.
//
//    3. TIER EXCLUSIVITY, AT PARSE TIME.  Zero tiers bound is a
//       rejection naming all three options; two-or-more tiers bound
//       (color+sigma_a) is also a rejection.  Both diagnostics are
//       captured from stdout (GlobalLog's eLog_Console sink includes
//       eLog_Error) and checked for the specific wording, not just the
//       boolean parse failure.
//
//    4. NAMED SCALAR_PAINTER BINDING actually changes behaviour.
//       Binding `beta_m` to a named `scalar_painter` at 0.6 must
//       produce a HairBRDF whose `value()` differs from the beta_m=0.3
//       default -- proving the named binding reaches the model, not
//       just that the chunk parses.
//
//    5. UNKNOWN / MISTYPED PAINTER NAME diagnostics.  A scalar slot
//       (`beta_m`) bound to a name that resolves to a legacy `IPainter`
//       chunk gets the established "bound to an IPainter" diagnostic;
//       bound to a name that resolves to nothing at all gets the
//       established "neither a registered scalar_painter nor an inline
//       numeric literal" diagnostic.  Both wordings are owned by
//       src/Library/Parsers/ChunkDescriptor.h's kScalarBoundToIPainterFmt
//       / kScalarUnknownFmt and reproduced here only as the substrings
//       that distinguish the two branches.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool cond, const std::string& name )
{
	if( cond ) { ++passCount; }
	else { ++failCount; std::cout << "  FAIL: " << name << std::endl; }
}

namespace {

//////////////////////////////////////////////////////////////////////
// Scene plumbing -- SkeletonGeometryChunkTest's pattern, unchanged.
//////////////////////////////////////////////////////////////////////

std::string WriteTempScene( const std::string& tag, const std::string& body )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir() + "/";
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += "/";
	char pid[32];
	std::snprintf( pid, sizeof(pid), "%d", static_cast<int>( ::getpid() ) );
	const std::string path = dir + "rise_hairmat_" + tag + "_" + pid + ".RISEscene";
	std::ofstream f( path.c_str(), std::ios::binary | std::ios::trunc );
	f << body;
	f.close();
	return path;
}

bool ParseBodyInto( const std::string& tag, const std::string& body, IJobPriv& job )
{
	const std::string path = WriteTempScene( tag, "RISE ASCII SCENE 7\n" + body );
	const bool ok = job.LoadAsciiSceneViaCst( path.c_str() );
	remove( path.c_str() );
	return ok;
}

//! Runs `ParseBodyInto` with stdout captured (GlobalLog's eLog_Console
//! sink includes eLog_Error, so a Job::AddHairMaterial diagnostic lands
//! there).  Same fd-dup/dup2 technique as
//! SkeletonGeometryChunkTest.cpp's degenerate-bone capture.
bool ParseBodyCapturing( const std::string& tag, const std::string& body, IJobPriv& job,
                          std::string& capturedOutput )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir() + "/";
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += "/";
	char pidbuf[32];
	std::snprintf( pidbuf, sizeof(pidbuf), "%d", static_cast<int>( ::getpid() ) );
	const std::string capPath = dir + "rise_hairmat_stdout_" + tag + "_" + pidbuf + ".txt";

	std::fflush( stdout );
	const int savedFd = RISE_TEST_DUP( RISE_TEST_FILENO( stdout ) );
	FILE* capFile = std::fopen( capPath.c_str(), "w" );
	if( capFile ) RISE_TEST_DUP2( RISE_TEST_FILENO( capFile ), RISE_TEST_FILENO( stdout ) );

	const bool ok = ParseBodyInto( tag, body, job );

	std::fflush( stdout );
	if( savedFd >= 0 ) { RISE_TEST_DUP2( savedFd, RISE_TEST_FILENO( stdout ) ); RISE_TEST_CLOSE( savedFd ); }
	if( capFile ) std::fclose( capFile );

	std::ifstream ifs( capPath.c_str() );
	if( ifs.is_open() ) { std::ostringstream oss; oss << ifs.rdbuf(); capturedOutput = oss.str(); }
	remove( capPath.c_str() );

	return ok;
}

//! Minimal `scalar_painter { name X value V }` fragment.
std::string ScalarPainter( const char* name, double value )
{
	std::ostringstream oss;
	oss << "scalar_painter\n{\n\tname\t" << name << "\n\tvalue\t" << value << "\n}\n";
	return oss.str();
}

//! Minimal `uniformcolor_painter` fragment -- used as the "bound to a
//! legacy IPainter chunk" negative fixture for a scalar slot.
std::string UniformColorPainter( const char* name )
{
	std::ostringstream oss;
	oss << "uniformcolor_painter\n{\n\tname\t" << name << "\n\tcolor\t0.5 0.5 0.5\n}\n";
	return oss.str();
}

//! `hair_material` fragment.  Any parameter left null/omitted is not
//! emitted, so the chunk's own "none" / documented default applies.
std::string HairMaterialChunk( const char* name,
                                const char* color = 0, const char* sigma_a = 0,
                                const char* eumelanin = 0, const char* pheomelanin = 0,
                                const char* beta_m = 0, const char* beta_n = 0,
                                const char* alpha = 0, const char* ior = 0,
                                const char* medulla_ratio = 0, const char* medulla_scatter = 0,
                                const char* medulla_g = 0 )
{
	std::ostringstream oss;
	oss << "hair_material\n{\n\tname\t" << name << "\n";
	if( color )       oss << "\tcolor\t"       << color       << "\n";
	if( sigma_a )     oss << "\tsigma_a\t"     << sigma_a     << "\n";
	if( eumelanin )   oss << "\teumelanin\t"   << eumelanin   << "\n";
	if( pheomelanin ) oss << "\tpheomelanin\t" << pheomelanin << "\n";
	if( beta_m )      oss << "\tbeta_m\t"      << beta_m      << "\n";
	if( beta_n )      oss << "\tbeta_n\t"      << beta_n      << "\n";
	if( alpha )       oss << "\talpha\t"       << alpha       << "\n";
	if( ior )         oss << "\tior\t"         << ior         << "\n";
	if( medulla_ratio )   oss << "\tmedulla_ratio\t"   << medulla_ratio   << "\n";
	if( medulla_scatter ) oss << "\tmedulla_scatter\t" << medulla_scatter << "\n";
	if( medulla_g )       oss << "\tmedulla_g\t"       << medulla_g       << "\n";
	oss << "}\n";
	return oss.str();
}

//! Synthetic fibre intersection -- mirrors HairBSDFTest.cpp's
//! MakeFibreHit (deliberately duplicated here rather than shared: this
//! file is not allowed to touch HairBSDFTest.cpp, and the fixture is
//! short enough that a private copy is clearer than a cross-file
//! dependency).  Tangent = +X (onb.u()), normal = +Z (onb.w()),
//! bitangent = +Y (onb.v()); ptCoord.y encodes h = 2v - 1.
RayIntersectionGeometric MakeFibreHit( const double thetaO, const double phiO, const double h )
{
	const Vector3 wo( sin(thetaO), cos(thetaO) * cos(phiO), cos(thetaO) * sin(phiO) );
	const Ray inRay( Point3( wo.x, wo.y, wo.z ), Vector3( -wo.x, -wo.y, -wo.z ) );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal     = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromWU( Vector3( 0, 0, 1 ), Vector3( 1, 0, 0 ) );
	ri.ptCoord  = Point2( 0.5, 0.5 * ( h + 1.0 ) );
	ri.ptCoord1 = ri.ptCoord;

	return ri;
}

//! Retrieves `name` from the material manager and casts down to
//! HairBRDF via IMaterial::GetBSDF().  Returns 0 on any failure.
const HairBRDF* FetchHairBRDF( IJobPriv& job, const char* name )
{
	IMaterial* mat = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	if( !mat ) return 0;
	return dynamic_cast<const HairBRDF*>( mat->GetBSDF() );
}

} // namespace

//////////////////////////////////////////////////////////////////////
// 1 -- each colour tier parses and registers a real HairBRDF/HairSPF
//////////////////////////////////////////////////////////////////////

void TestEachTierParses()
{
	std::cout << "Test: each of the three colour tiers parses and registers a real HairMaterial" << std::endl;

	struct Case { const char* tag; std::string body; };
	std::vector<Case> cases;

	{
		std::string body = UniformColorPainter( "pc" ) + HairMaterialChunk( "m_color", /*color*/ "pc" );
		cases.push_back( Case{ "color", body } );
	}
	{
		std::string body = ScalarPainter( "ps", 0.5 ) + HairMaterialChunk( "m_sigma", 0, /*sigma_a*/ "ps" );
		cases.push_back( Case{ "sigma_a", body } );
	}
	{
		std::string body = ScalarPainter( "peu", 1.3 ) + HairMaterialChunk( "m_eu", 0, 0, /*eumelanin*/ "peu" );
		cases.push_back( Case{ "eumelanin", body } );
	}
	{
		std::string body = ScalarPainter( "pph", 0.4 ) + HairMaterialChunk( "m_ph", 0, 0, 0, /*pheomelanin*/ "pph" );
		cases.push_back( Case{ "pheomelanin", body } );
	}
	{
		std::string body = ScalarPainter( "peu2", 0.8 ) + ScalarPainter( "pph2", 0.3 ) +
			HairMaterialChunk( "m_both", 0, 0, "peu2", "pph2" );
		cases.push_back( Case{ "both-melanin", body } );
	}

	for( std::size_t i = 0; i < cases.size(); ++i ) {
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, cases[i].tag + std::string(": job created") ); continue; }
		const bool ok = ParseBodyInto( cases[i].tag, cases[i].body, *job );
		Check( ok, std::string( "tier " ) + cases[i].tag + ": chunk parses" );

		const std::string matName = std::string("m_") +
			( cases[i].tag == std::string("color") ? "color" :
			  cases[i].tag == std::string("sigma_a") ? "sigma" :
			  cases[i].tag == std::string("eumelanin") ? "eu" :
			  cases[i].tag == std::string("pheomelanin") ? "ph" : "both" );

		IMaterial* mat = ( ok && job->GetMaterials() ) ? job->GetMaterials()->GetItem( matName.c_str() ) : 0;
		Check( mat != 0, std::string( "tier " ) + cases[i].tag + ": material registered under its own name" );
		if( mat ) {
			Check( dynamic_cast<const HairBRDF*>( mat->GetBSDF() ) != 0,
			       std::string( "tier " ) + cases[i].tag + ": GetBSDF() is a real HairBRDF" );
			Check( dynamic_cast<HairSPF*>( mat->GetSPF() ) != 0,
			       std::string( "tier " ) + cases[i].tag + ": GetSPF() is a real HairSPF" );
		}
		safe_release( job );
	}
}

//////////////////////////////////////////////////////////////////////
// 2 -- defaults applied: omitting beta_m/beta_n/alpha/ior must behave
// EXACTLY like binding them to the documented defaults (0.3/0.3/2.0/1.55).
//////////////////////////////////////////////////////////////////////

void TestDefaultsApplied()
{
	std::cout << "Test: omitted beta_m/beta_n/alpha/ior/medulla_* behave exactly like the documented 0.3/0.3/2.0/1.55/0/0.5/0.4 defaults" << std::endl;

	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created" ); return; }

	std::string body;
	body += ScalarPainter( "eu_shared", 1.0 );
	body += HairMaterialChunk( "m_implicit", 0, 0, "eu_shared" );	// omits beta_m/beta_n/alpha/ior/medulla_*
	body += ScalarPainter( "bm_explicit", 0.3 );
	body += ScalarPainter( "bn_explicit", 0.3 );
	body += ScalarPainter( "al_explicit", 2.0 );
	body += ScalarPainter( "ir_explicit", 1.55 );
	body += ScalarPainter( "mr_explicit", 0.0 );
	body += ScalarPainter( "ms_explicit", 0.5 );
	body += ScalarPainter( "mg_explicit", 0.4 );
	body += HairMaterialChunk( "m_explicit", 0, 0, "eu_shared", 0,
	                           "bm_explicit", "bn_explicit", "al_explicit", "ir_explicit",
	                           "mr_explicit", "ms_explicit", "mg_explicit" );

	const bool ok = ParseBodyInto( "defaults", body, *job );
	Check( ok, "defaults: both fixtures parse" );

	const HairBRDF* implicitBRDF = FetchHairBRDF( *job, "m_implicit" );
	const HairBRDF* explicitBRDF = FetchHairBRDF( *job, "m_explicit" );
	Check( implicitBRDF != 0 && explicitBRDF != 0, "defaults: both HairBRDFs retrievable" );

	if( implicitBRDF && explicitBRDF ) {
		// Several (thetaO, phiO, h) cells -- if even one differs, the
		// omitted-parameter path is NOT reaching the documented default.
		const double cells[][3] = {
			{ 0.2, 0.9, 0.0 }, { 0.5, 1.7, 0.3 }, { -0.3, 2.4, -0.4 }, { 0.05, 0.1, 0.6 },
		};
		bool allMatch = true;
		for( std::size_t i = 0; i < sizeof(cells)/sizeof(cells[0]); ++i ) {
			const RayIntersectionGeometric ri = MakeFibreHit( cells[i][0], cells[i][1], cells[i][2] );
			const Vector3 wi = Vector3Ops::Normalize( Vector3( 0.3, 0.8, -0.2 ) );
			const RISEPel vImplicit = implicitBRDF->value( wi, ri );
			const RISEPel vExplicit = explicitBRDF->value( wi, ri );
			for( int c = 0; c < 3; ++c ) {
				if( vImplicit[(unsigned int)c] != vExplicit[(unsigned int)c] ) {
					allMatch = false;
					std::cout << "    cell " << i << " channel " << c << ": implicit="
					          << vImplicit[(unsigned int)c] << " explicit=" << vExplicit[(unsigned int)c] << std::endl;
				}
			}
			const RISEPel aImplicit = implicitBRDF->albedo( ri );
			const RISEPel aExplicit = explicitBRDF->albedo( ri );
			for( int c = 0; c < 3; ++c ) {
				if( aImplicit[(unsigned int)c] != aExplicit[(unsigned int)c] ) allMatch = false;
			}
		}
		Check( allMatch, "defaults: MONEY ASSERTION -- omitted beta_m/beta_n/alpha/ior/medulla_* give BIT-IDENTICAL "
		       "value()/albedo() to explicit 0.3/0.3/2.0/1.55/0/0.5/0.4 across several (theta,phi,h) cells" );
	}

	safe_release( job );
}

//////////////////////////////////////////////////////////////////////
// 3 -- tier exclusivity at parse time: zero tiers, and two-or-more tiers.
//////////////////////////////////////////////////////////////////////

void TestZeroTiersRejected()
{
	std::cout << "Test: zero colour tiers bound is a parse-time rejection naming all three options" << std::endl;

	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created" ); return; }

	std::string capturedOutput;
	const bool ok = ParseBodyCapturing( "zero_tier", HairMaterialChunk( "m_zero" ), *job, capturedOutput );
	Check( !ok, "zero-tier: fixture is REJECTED (parse fails)" );
	Check( capturedOutput.find( "hair_material" ) != std::string::npos &&
	       capturedOutput.find( "`m_zero`" ) != std::string::npos &&
	       capturedOutput.find( "color" ) != std::string::npos &&
	       capturedOutput.find( "sigma_a" ) != std::string::npos &&
	       capturedOutput.find( "eumelanin" ) != std::string::npos &&
	       capturedOutput.find( "pheomelanin" ) != std::string::npos &&
	       capturedOutput.find( "got 0 bound" ) != std::string::npos,
	       "zero-tier: MONEY ASSERTION -- the diagnostic names `m_zero` and all three options "
	       "(color, sigma_a, eumelanin/pheomelanin) and reports `got 0 bound`" );

	safe_release( job );
}

void TestTwoTiersRejected()
{
	std::cout << "Test: two-or-more colour tiers bound is a parse-time rejection" << std::endl;

	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created" ); return; }

	std::string body = UniformColorPainter( "pc2" ) + ScalarPainter( "ps2", 0.5 ) +
		HairMaterialChunk( "m_two", "pc2", "ps2" );	// color AND sigma_a both bound
	std::string capturedOutput;
	const bool ok = ParseBodyCapturing( "two_tier", body, *job, capturedOutput );
	Check( !ok, "two-tier: fixture is REJECTED (parse fails)" );
	Check( capturedOutput.find( "hair_material" ) != std::string::npos &&
	       capturedOutput.find( "`m_two`" ) != std::string::npos &&
	       capturedOutput.find( "got 2 bound" ) != std::string::npos,
	       "two-tier: MONEY ASSERTION -- the diagnostic names `m_two` and reports `got 2 bound` "
	       "(color=yes, sigma_a=yes)" );

	// A melanin pair (both eumelanin AND pheomelanin) together with `color`
	// is ALSO two tiers (melanin counts as ONE, but color+melanin is two) --
	// checked separately so the "melanin pair == one tier" rule is proven
	// from BOTH directions (Case 1 above already proves each of eumelanin-
	// alone / pheomelanin-alone / both-together individually registers).
	IJobPriv* job2 = nullptr;
	if( !RISE_CreateJobPriv( &job2 ) || !job2 ) { Check( false, "job2 created" ); return; }
	std::string body2 = UniformColorPainter( "pc3" ) + ScalarPainter( "peu3", 1.0 ) + ScalarPainter( "pph3", 0.5 ) +
		HairMaterialChunk( "m_colormelanin", "pc3", 0, "peu3", "pph3" );
	std::string capturedOutput2;
	const bool ok2 = ParseBodyCapturing( "color_plus_melanin", body2, *job2, capturedOutput2 );
	Check( !ok2, "color+melanin: fixture is REJECTED (color tier + melanin tier = 2)" );
	Check( capturedOutput2.find( "got 2 bound" ) != std::string::npos,
	       "color+melanin: diagnostic reports `got 2 bound` (proves melanin pair counts as ONE tier, "
	       "not two, since color=yes + melanin=yes = 2, not 3)" );

	safe_release( job );
	safe_release( job2 );
}

//////////////////////////////////////////////////////////////////////
// 4 -- a named scalar_painter binding for beta_m actually changes
// behaviour (not just "the chunk parses").
//////////////////////////////////////////////////////////////////////

void TestNamedScalarPainterBindingChangesBehaviour()
{
	std::cout << "Test: a named scalar_painter bound to beta_m actually reaches the model" << std::endl;

	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created" ); return; }

	std::string body;
	body += ScalarPainter( "eu_bm", 1.0 );
	body += ScalarPainter( "bm_default", 0.3 );
	body += ScalarPainter( "bm_named", 0.6 );
	body += HairMaterialChunk( "m_bm_default", 0, 0, "eu_bm", 0, "bm_default" );
	body += HairMaterialChunk( "m_bm_named",   0, 0, "eu_bm", 0, "bm_named" );

	const bool ok = ParseBodyInto( "bm_binding", body, *job );
	Check( ok, "beta_m binding: both fixtures parse" );

	const HairBRDF* defaultBRDF = FetchHairBRDF( *job, "m_bm_default" );
	const HairBRDF* namedBRDF   = FetchHairBRDF( *job, "m_bm_named" );
	Check( defaultBRDF != 0 && namedBRDF != 0, "beta_m binding: both HairBRDFs retrievable" );

	if( defaultBRDF && namedBRDF ) {
		// A near-grazing longitudinal angle is where M_p's roughness
		// dependence is most pronounced -- if the named 0.6 binding did
		// not reach the model, this cell would be bit-identical to the
		// 0.3 default (as TestDefaultsApplied proves it IS for the
		// truly-omitted case).
		const RayIntersectionGeometric ri = MakeFibreHit( 0.6, 1.1, 0.1 );
		const Vector3 wi = Vector3Ops::Normalize( Vector3( 0.5, 0.6, -0.3 ) );
		const RISEPel vDefault = defaultBRDF->value( wi, ri );
		const RISEPel vNamed   = namedBRDF->value( wi, ri );
		bool anyDiffer = false;
		for( int c = 0; c < 3; ++c ) {
			if( vDefault[(unsigned int)c] != vNamed[(unsigned int)c] ) anyDiffer = true;
		}
		std::cout << "    value(default beta_m=0.3) = (" << vDefault[0] << "," << vDefault[1] << "," << vDefault[2]
		          << ")  value(named beta_m=0.6) = (" << vNamed[0] << "," << vNamed[1] << "," << vNamed[2] << ")" << std::endl;
		Check( anyDiffer, "beta_m binding: MONEY ASSERTION -- the named scalar_painter (0.6) produces a "
		       "DIFFERENT value() than the 0.3 default, proving the binding reaches HairScatteringBase::Resolve" );
	}

	safe_release( job );
}

//////////////////////////////////////////////////////////////////////
// 5 -- unknown / mistyped painter name diagnostics on a scalar slot.
//////////////////////////////////////////////////////////////////////

void TestUnknownAndIPainterBoundDiagnostics()
{
	std::cout << "Test: beta_m bound to an IPainter chunk / to an unknown name gets the established diagnostics" << std::endl;

	// (a) beta_m bound to a name that resolves to a legacy IPainter chunk.
	{
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created (a)" ); return; }
		std::string body = ScalarPainter( "eu_ip", 1.0 ) + UniformColorPainter( "legacy_ip" ) +
			HairMaterialChunk( "m_ipainter", 0, 0, "eu_ip", 0, /*beta_m*/ "legacy_ip" );
		std::string capturedOutput;
		const bool ok = ParseBodyCapturing( "bound_ipainter", body, *job, capturedOutput );
		Check( !ok, "IPainter-bound beta_m: fixture is REJECTED" );
		Check( capturedOutput.find( "hair_material" ) != std::string::npos &&
		       capturedOutput.find( "`beta_m`" ) != std::string::npos &&
		       capturedOutput.find( "bound to" ) != std::string::npos &&
		       capturedOutput.find( "IPainter" ) != std::string::npos &&
		       capturedOutput.find( "legacy_ip" ) != std::string::npos,
		       "IPainter-bound beta_m: MONEY ASSERTION -- the established \"bound to `IPainter` chunk\" "
		       "diagnostic fires, naming `beta_m` and `legacy_ip`" );
		safe_release( job );
	}

	// (b) beta_m bound to a name that resolves to nothing at all.
	{
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "job created (b)" ); return; }
		std::string body = ScalarPainter( "eu_unk", 1.0 ) +
			HairMaterialChunk( "m_unknown", 0, 0, "eu_unk", 0, /*beta_m*/ "totally_unregistered_name" );
		std::string capturedOutput;
		const bool ok = ParseBodyCapturing( "unknown_name", body, *job, capturedOutput );
		Check( !ok, "unknown beta_m name: fixture is REJECTED" );
		Check( capturedOutput.find( "hair_material" ) != std::string::npos &&
		       capturedOutput.find( "`beta_m`" ) != std::string::npos &&
		       capturedOutput.find( "totally_unregistered_name" ) != std::string::npos &&
		       capturedOutput.find( "neither a registered scalar_painter nor an inline" ) != std::string::npos,
		       "unknown beta_m name: MONEY ASSERTION -- the established \"neither a registered "
		       "scalar_painter nor an inline numeric literal\" diagnostic fires, naming `beta_m` and the value" );
		safe_release( job );
	}
}

//////////////////////////////////////////////////////////////////////
// 7 -- the Yan 2017 medulla slots (docs/HAIR_FUR_DESIGN.md Phase 3).
//
// Three claims, in the order they can break:
//   (a) the DEFAULT (medulla_ratio omitted, or bound to 0) leaves the
//       model bit-identical to a material whose medulla slots are not
//       mentioned at all -- the promise every pre-Phase-3 scene relies
//       on, checked here at the CHUNK level rather than the C++ one
//       (HairBSDFTest group 15 owns the C++ half);
//   (b) medulla_ratio > 0 actually reaches the model and changes it;
//   (c) the three new slots get the established scalar-slot
//       diagnostics when misbound.
//////////////////////////////////////////////////////////////////////

void TestMedullaSlots()
{
	std::cout << "Test: the medulla slots default to off, reach the model when set, and diagnose misbindings" << std::endl;

	// --- (a) + (b) ---------------------------------------------------
	{
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "medulla: job created" ); return; }

		std::string body;
		body += ScalarPainter( "eu_med", 1.0 );
		body += HairMaterialChunk( "m_nomed", 0, 0, "eu_med" );				// no medulla lines at all
		body += ScalarPainter( "kappa_zero", 0.0 );
		body += HairMaterialChunk( "m_kappa0", 0, 0, "eu_med", 0, 0, 0, 0, 0,
		                           "kappa_zero" );							// explicit kappa = 0
		body += ScalarPainter( "kappa_fur", 0.7 );
		body += ScalarPainter( "sigma_fur", 2.0 );
		body += HairMaterialChunk( "m_fur", 0, 0, "eu_med", 0, 0, 0, 0, 0,
		                           "kappa_fur", "sigma_fur", "0.5" );

		const bool ok = ParseBodyInto( "medulla", body, *job );
		Check( ok, "medulla: all three fixtures parse" );

		const HairBRDF* noMed  = FetchHairBRDF( *job, "m_nomed" );
		const HairBRDF* kappa0 = FetchHairBRDF( *job, "m_kappa0" );
		const HairBRDF* fur    = FetchHairBRDF( *job, "m_fur" );
		Check( noMed && kappa0 && fur, "medulla: all three HairBRDFs retrievable" );

		if( noMed && kappa0 && fur ) {
			const double cells[][3] = {
				{ 0.2, 0.9, 0.0 }, { 0.5, 1.7, 0.3 }, { -0.3, 2.4, -0.4 }, { 0.05, 0.1, 0.6 },
			};
			bool zeroMatches = true;
			bool furDiffersSomewhere = false;

			for( std::size_t i = 0; i < sizeof(cells)/sizeof(cells[0]); ++i ) {
				const RayIntersectionGeometric ri = MakeFibreHit( cells[i][0], cells[i][1], cells[i][2] );
				for( int d = 0; d < 8; ++d ) {
					const double t = -1.4 + d * 0.35;
					const Vector3 wi = Vector3Ops::Normalize(
						Vector3( sin(t), cos(t) * cos( 0.4 * d ), cos(t) * sin( 0.4 * d ) ) );
					const RISEPel a = noMed->value( wi, ri );
					const RISEPel b = kappa0->value( wi, ri );
					const RISEPel c = fur->value( wi, ri );
					for( unsigned int ch = 0; ch < 3; ++ch ) {
						if( a[ch] != b[ch] ) { zeroMatches = false; }
						if( a[ch] != c[ch] ) { furDiffersSomewhere = true; }
					}
				}
			}

			Check( zeroMatches,
			       "medulla: MONEY ASSERTION -- medulla_ratio 0 (and omitting the slots entirely) is "
			       "BIT-IDENTICAL to the pre-Phase-3 model" );
			Check( furDiffersSomewhere,
			       "medulla: MONEY ASSERTION -- medulla_ratio 0.7 actually reaches the model and "
			       "changes value()" );
		}

		safe_release( job );
	}

	// --- (c) misbinding diagnostics ----------------------------------
	{
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "medulla: job created (diag)" ); return; }

		std::string capturedOutput;
		std::string body = ScalarPainter( "eu_d", 1.0 ) + UniformColorPainter( "legacy_med" ) +
			HairMaterialChunk( "m_medbad", 0, 0, "eu_d", 0, 0, 0, 0, 0, "legacy_med" );
		const bool ok = ParseBodyCapturing( "medulla_diag", body, *job, capturedOutput );

		Check( !ok, "medulla: an IPainter-bound medulla_ratio is REJECTED" );
		Check( capturedOutput.find( "hair_material" ) != std::string::npos &&
		       capturedOutput.find( "`medulla_ratio`" ) != std::string::npos &&
		       capturedOutput.find( "legacy_med" ) != std::string::npos,
		       "medulla: the established \"bound to `IPainter` chunk\" diagnostic fires, naming "
		       "`medulla_ratio` and `legacy_med`" );

		safe_release( job );
	}

	{
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { Check( false, "medulla: job created (diag2)" ); return; }

		std::string capturedOutput;
		std::string body = ScalarPainter( "eu_d2", 1.0 ) +
			HairMaterialChunk( "m_medunknown", 0, 0, "eu_d2", 0, 0, 0, 0, 0, 0, "no_such_painter" );
		const bool ok = ParseBodyCapturing( "medulla_diag2", body, *job, capturedOutput );

		Check( !ok, "medulla: an unknown medulla_scatter name is REJECTED" );
		Check( capturedOutput.find( "`medulla_scatter`" ) != std::string::npos &&
		       capturedOutput.find( "no_such_painter" ) != std::string::npos,
		       "medulla: the established unknown-name diagnostic fires, naming `medulla_scatter`" );

		safe_release( job );
	}
}

//////////////////////////////////////////////////////////////////////
// main
//////////////////////////////////////////////////////////////////////

int Run()
{
	std::cout << "=== HairMaterialChunkTest ===" << std::endl;

	TestEachTierParses();
	TestDefaultsApplied();
	TestZeroTiersRejected();
	TestTwoTiersRejected();
	TestNamedScalarPainterBindingChangesBehaviour();
	TestUnknownAndIPainterBoundDiagnostics();
	TestMedullaSlots();

	std::cout << "=== Results: " << passCount << " passed, " << failCount << " failed ===" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_HairMaterialChunkTest

// ============================================================================
//  Sub-suite: HairTangentPlumbingTest (from HairTangentPlumbingTest.cpp)
// ============================================================================
namespace Suite_HairTangentPlumbingTest {
//////////////////////////////////////////////////////////////////////
//
//  HairTangentPlumbingTest.cpp - Slice C2 of the hair / fur system
//    (docs/HAIR_FUR_DESIGN.md section 4.1): validates that
//    Object::IntersectRay and CSGObject::IntersectRay honour a
//    geometry-supplied fiber tangent (RayIntersectionGeometric::
//    vShadingTangent / bHasShadingTangent), which HairGeometry (C1)
//    writes but which, before this slice, sat unread -- every hair
//    hit built its shading ONB from the legacy, curve-unaware
//    world-X projection instead.
//
//  Coverage:
//
//    1. TestObjectHairThroughTransform -- a real HairGeometry (a
//       straight 2-control-point strand, exactly a line by the
//       reflected-phantom-endpoint Catmull-Rom convention documented
//       in HairGeometry.h) wrapped in an Object under a rotation +
//       translation + non-uniform scale.  The reported onb.u() must
//       align with the OBJECT-SPACE tangent forward-transformed by
//       the object's own final matrix (the exact idiom vTangent
//       uses) -- not the world-X projection.  onb.w() must equal the
//       reported world shading normal, and the ONB must be a
//       right-handed orthonormal frame.
//    2. TestObjectHairIdentity -- same strand, identity transform:
//       onb.u() must match the object-space tangent directly.
//    3. TestObjectLegacyGuardNoSuppliedTangent -- a geometry that
//       sets bShadingTangentFromGeometry WITHOUT bHasShadingTangent
//       (the pre-existing SDFGeometry heightfield-mode consumer,
//       reused verbatim from CsgSurfacePayloadTest's Test 10) must
//       still get the untouched legacy world-X projection.
//    4. TestObjectDegenerateSuppliedTangentFallsBack -- a synthetic
//       stub geometry (see StubTangentGeometry below) supplies a
//       tangent EXACTLY parallel to its normal.  HairGeometry itself
//       can never produce this (its tangent T is perpendicular to
//       its own shading normal Ncyl by construction, and that
//       orthogonality survives ANY invertible linear transform: if
//       n . t == 0 in object space then, for world normal
//       n' = (M^-T) n and world tangent t' = M t,
//       n' . t' = n^T M^-1 M t = n . t == 0 exactly) -- so a
//       hand-built stub is the only way to exercise Object::
//       IntersectRay's degeneracy fallback.  Must fall back cleanly
//       to the legacy world-X projection with no NaN anywhere in the
//       ONB.
//    5. TestCsgPassThroughHonoursSuppliedTangent -- the
//       StubTangentGeometry (real, non-degenerate tangent) as CSG
//       operand A UNDER ITS OWN REAL (non-identity) rotation+stretch,
//       a never-hit operand B, and a rotation + translation + stretch
//       on the CSG object itself.  Exercises CSGObject::IntersectRay's
//       byte-duplicate ONB block AND the vShadingTangent write-back
//       fix (the field must already carry operand A's own Object-
//       level promotion by the time the CSG's own tail block reads
//       and further transforms it -- exactly the vTangent convention
//       CSGObject.cpp documents).  Operand A's transform is
//       deliberately non-identity (C2 round-1 review, P1): with an
//       identity operand transform, A's own write-back is a no-op and
//       this test cannot distinguish a correct write-back from a
//       deleted one.
//    6. TestCsgAdoptSurfacePayloadCopiesSuppliedTangent -- a
//       CSG_INTERSECTION "outside both, A enters first, B enters
//       while inside A" boundary (mirrors CsgSurfacePayloadTest's
//       Test 1 nested-box scenario), where B is the tangent-bearing
//       stub and A is not.  `ri` starts life as A's whole-record copy
//       (bHasShadingTangent == false) and AdoptCsgSurfacePayload then
//       re-adopts B's geometric payload for the reported boundary --
//       this is the exact mixed-surface-payload gap found in review
//       while landing this slice: AdoptCsgSurfacePayload copied
//       bShadingTangentFromGeometry but NOT vShadingTangent /
//       bHasShadingTangent, so a boundary correctly flagged
//       "geometry-supplied" could still read A's stale (or absent)
//       tangent.  Regression guard for that fix.
//    7. TestCsgOfCsgComposesThreeLevelPromotion -- an inner CSGObject
//       (its own real, non-identity transform, wrapping the tangent-
//       bearing stub under YET ANOTHER real transform) as operand A of
//       an outer CSGObject with a third, different real transform.
//       (C2 round-1 review, P1(b)): the scenario CSGObject.cpp's own
//       write-back comment names by name ("a CSG nested one level
//       deeper needs THIS level's promotion applied to the field
//       itself") and that Test 5/6 alone cannot reach -- the middle
//       (inner CSG) level's write-back must fire for the outer CSG's
//       promotion to be correct.
//    8. TestObjectSingularTransformClearsSuppliedTangent -- an operand
//       stretch of (0,1,1) collapses the tangent's axis to exactly the
//       zero vector (C2 round-1 review, P3(5)).  Object::IntersectRay
//       must recognise the PROMOTED tangent itself (not just its
//       projection into the normal plane) as degenerate, clear
//       bHasShadingTangent, and fall back cleanly -- a "valid" flag
//       paired with a zero vector would otherwise be silently written
//       back and trap a further-nested CSG parent.
//
//  Given a HairGeometry hit, cases 1/2 do not need the degenerate
//  fallback (see case 4's derivation of why it is geometrically
//  unreachable there) -- the stub exists specifically to reach the
//  code paths a real curve hit cannot.
//
//  Residual wave 2 item A (docs/HAIR_FUR_DESIGN.md section 4.1,
//  2026-08-27) closed the one remaining gap this slice's own header
//  used to flag as open: `NormalMap::Modify` and (the since-deleted)
//  `BumpMap::Modify` used to rebuild the shading ONB with the unconditional
//  `CreateFromW(perturbed normal)` after perturbing it, silently
//  discarding whatever fiber tangent Object::IntersectRay had just
//  promoted into `ri.onb.u()`.  Cases 9-12 guard the fix:
//
//    9. TestNormalMapPreservesHairFiberTangent -- a real HairGeometry
//       hit (bHasShadingTangent == true) run through `NormalMap` with
//       a non-trivial tangent-space tilt.  Expected result computed
//       INDEPENDENTLY (same formula, written fresh in the test, not by
//       calling the modifier's own helpers): the perturbed normal from
//       the pre-modify {T=onb.u(), B=onb.v(), N=vNormal} frame, then
//       onb.u() projected into that new normal's plane and normalized
//       -- the CreateFromWU idiom GlintModifier already used.
//   10. TestNormalMapNonHairByteMatchesLegacy -- the identical tilt
//       through the identical modifier on a BoxGeometry hit
//       (bHasShadingTangent == false; docs/CLOTH_FABRIC_DESIGN.md 9.1
//       update -- SphereGeometry is no longer a valid control here, see
//       that test's own comment).  Golden value is a fresh,
//       independent `OrthonormalBasis3D::CreateFromW` call on the same
//       perturbed normal -- the fix's guard must be a true no-op here.
//   11. TestReliefUVPreservesHairFiberTangent -- same idea against the
//       UV-domain `ReliefModifier`, using a synthetic linear-gradient
//       IFunction2D stub (LinearGradientFunction2D below) wrapped in a
//       Function2DScalarPainter, so the central difference is an exact,
//       hand-computable constant regardless of `ptCoord`.  Cases 11/12
//       drove `BumpMap` until that class was DELETED on 2026-09-06 with
//       the `bumpmap_modifier` chunk (docs/RELIEF_MODIFIER_DESIGN.md
//       7.5, Phase B).  They were repointed rather than dropped: relief
//       is the same height-gradient family, shares the very
//       `ModifierFrame::HasCoherentTangent` gate these cases exist to
//       pin, and is what a migrated scene now runs.  The amplitude is
//       the design-7.2 FOLD of the values these cases used to pass
//       (S = 1, W = 0.05, normalize FALSE -> S' = -S*2W = -0.1), which
//       reproduces the SAME expected (0.04, -0.03) tilt -- so the
//       goldens below are unchanged, and the fold is pinned a third
//       time, on real geometry.
//   12. TestReliefUVNonHairByteMatchesLegacy -- relief's non-hair
//       byte-match twin of case 10.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

// ============================================================
//  Harness
// ============================================================

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

namespace
{
	// No default tolerance: every call site below states its own eps
	// explicitly (P3 review -- money assertions want a tight 1e-9,
	// distinct from the looser 1e-6 a couple of sanity checks still
	// use), so a shared default would go unused and warn.
	bool Close( Scalar a, Scalar b, Scalar eps )
	{
		return std::fabs( a - b ) < eps;
	}

	bool VecClose( const Vector3& a, const Vector3& b, Scalar eps )
	{
		return Close( a.x, b.x, eps ) && Close( a.y, b.y, eps ) && Close( a.z, b.z, eps );
	}

	bool VecFinite( const Vector3& v )
	{
		return std::isfinite( v.x ) && std::isfinite( v.y ) && std::isfinite( v.z );
	}

	//! Standard test-harness intersection call: reset the scratch record,
	//! stamp the ray, and run the full (front+back faces, exit info) query
	//! -- same convention as CsgSurfacePayloadTest's Hit() helper.
	void Hit( IObject* pObj, const Ray& r, RayIntersection& ri )
	{
		ri.geometric.bHit = false;
		ri.geometric.range = RISE_INFINITY;
		ri.geometric.range2 = RISE_INFINITY;
		ri.geometric.ray = r;
		pObj->IntersectRay( ri, RISE_INFINITY, true, true, true );
	}

	//! Checks {u,v,w} is a right-handed orthonormal frame.
	void CheckOrthonormalRightHanded( const OrthonormalBasis3D& onb, const char* tag )
	{
		char buf[256];
		std::snprintf( buf, sizeof(buf), "%s: onb.u() is unit", tag );
		Check( Close( Vector3Ops::Magnitude( onb.u() ), 1.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: onb.v() is unit", tag );
		Check( Close( Vector3Ops::Magnitude( onb.v() ), 1.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: onb.w() is unit", tag );
		Check( Close( Vector3Ops::Magnitude( onb.w() ), 1.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: u . v ~ 0", tag );
		Check( Close( Vector3Ops::Dot( onb.u(), onb.v() ), 0.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: u . w ~ 0", tag );
		Check( Close( Vector3Ops::Dot( onb.u(), onb.w() ), 0.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: v . w ~ 0", tag );
		Check( Close( Vector3Ops::Dot( onb.v(), onb.w() ), 0.0, 1e-9 ), buf );
		std::snprintf( buf, sizeof(buf), "%s: right-handed (u x v ~ w)", tag );
		Check( VecClose( Vector3Ops::Cross( onb.u(), onb.v() ), onb.w(), 1e-6 ), buf );
	}

	//////////////////////////////////////////////////////////////
	//
	//  StubTangentGeometry -- a minimal hand-built IGeometry (via
	//  the Geometry convenience base) that reports a synthetic hit
	//  with a CALLER-CHOSEN normal and (optionally) a CALLER-CHOSEN
	//  supplied shading tangent, at a CALLER-CHOSEN pair of ray
	//  parameters (entry/exit).  Exists to reach two code paths a
	//  real HairGeometry hit cannot:
	//    (a) a supplied tangent that is degenerate (parallel to the
	//        normal) -- geometrically unreachable from a real curve
	//        hit, see the file header's orthogonality argument;
	//    (b) a nested CSG boundary scenario with a KNOWN, exact
	//        entry/exit range pair, so the CSG algebra branch under
	//        test is picked deterministically instead of depending
	//        on incidental curve/BVH numerics.
	//
	//  Deliberately not geometrically self-consistent (the ray is
	//  otherwise ignored beyond the entry/exit ranges reported) --
	//  this is a plumbing/flag test, not a geometric-validity test.
	//////////////////////////////////////////////////////////////
	class StubTangentGeometry : public virtual Geometry
	{
	public:
		StubTangentGeometry(
			const Vector3& objNormal,
			bool bShadingTangentFromGeometry_,
			bool bHasShadingTangent_,
			const Vector3& objShadingTangent,
			Scalar tEnter_ = 1.0,
			Scalar tExit_ = 1.0
			) :
		n( Vector3Ops::Normalize( objNormal ) ),
		bFromGeom( bShadingTangentFromGeometry_ ),
		bHasTangent( bHasShadingTangent_ ),
		tangent( objShadingTangent ),
		tEnter( tEnter_ ),
		tExit( tExit_ )
		{
		}

		void IntersectRay( RayIntersectionGeometric& ri, const bool, const bool, const bool bComputeExitInfo ) const override
		{
			ri.bHit = true;
			ri.range = tEnter;
			ri.range2 = bComputeExitInfo ? tExit : tEnter;
			ri.vNormal = n;
			ri.vGeomNormal = n;
			ri.vNormal2 = n;
			ri.vGeomNormal2 = n;
			ri.ptCoord = Point2( 0, 0 );
			ri.bShadingTangentFromGeometry = bFromGeom;
			if( bHasTangent ) {
				ri.vShadingTangent = tangent;
				ri.bHasShadingTangent = true;
			}
		}

		bool IntersectRay_IntersectionOnly( const Ray&, const Scalar, const bool, const bool ) const override
		{
			return true;
		}

		void GenerateBoundingSphere( Point3& ptCenter, Scalar& radius ) const override
		{
			ptCenter = Point3( 0, 0, 0 );
			radius = 1e6;
		}

		BoundingBox GenerateBoundingBox() const override
		{
			return BoundingBox();	// default ctor = infinite box
		}

		bool DoPreHitTest() const override { return false; }
		bool CanBeAreaLight() const override { return false; }
		bool CanTessellate() const override { return false; }

		void UniformRandomPoint( Point3*, Vector3*, Point2*, const Point3& ) const override {}
		Scalar GetArea() const override { return 0; }

		IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) override { return 0; }
		void SetIntermediateValue( const IKeyframeParameter& ) override {}
		void RegenerateData() override {}

	protected:
		virtual ~StubTangentGeometry() {}

	private:
		Vector3	n;
		bool	bFromGeom;
		bool	bHasTangent;
		Vector3	tangent;
		Scalar	tEnter;
		Scalar	tExit;

		StubTangentGeometry( const StubTangentGeometry& );
		StubTangentGeometry& operator=( const StubTangentGeometry& );
	};

	//! Builds a single straight 2-control-point strand from `root` to
	//! `tip`.  Per HairGeometry.h's documented Catmull-Rom reflected-
	//! phantom-endpoint convention, a 2-CP strand is EXACTLY a straight
	//! line, so its object-space tangent is the CONSTANT
	//! normalize(tip - root) at every point along it -- no curve
	//! evaluation needed to know the ground truth.
	HairGeometry* MakeStraightStrandGeometry( const Point3& root, const Point3& tip, Scalar width )
	{
		HairGeometry::StrandDesc d;
		d.controlPoints.push_back( root );
		d.controlPoints.push_back( tip );
		d.rootWidth = width;
		d.tipWidth = width;
		d.rootUV = Point2( 0.25, 0.75 );
		std::vector<HairGeometry::StrandDesc> descs;
		descs.push_back( d );
		return new HairGeometry( descs );
	}

	//! Minimal IFunction2D stub for the relief tests (cases 11/12):
	//! f(x,y) = a*x + b*y.  A linear gradient makes the central
	//! difference a HAND-COMPUTABLE constant (2*a*step, 2*b*step)
	//! -- so, after the modifier's own 1/(2*step), exactly (a, b) --
	//! independent of WHERE
	//! ptCoord happens to land -- unlike ConstantFunction2D (already
	//! included above), whose zero gradient would produce no
	//! perturbation at all and defeat the point of these tests.
	class LinearGradientFunction2D : public virtual IFunction2D, public virtual Reference
	{
	public:
		LinearGradientFunction2D( Scalar a_, Scalar b_ ) : a( a_ ), b( b_ ) {}
		Scalar Evaluate( const Scalar x, const Scalar y ) const override { return a * x + b * y; }
	protected:
		virtual ~LinearGradientFunction2D() {}
	private:
		Scalar a, b;
		LinearGradientFunction2D( const LinearGradientFunction2D& );
		LinearGradientFunction2D& operator=( const LinearGradientFunction2D& );
	};
}

// ============================================================
// Test 1: HairGeometry through Object under rotation + translation
//         + non-uniform scale -- onb.u() must be the world-
//         transformed OBJECT-SPACE tangent (vTangent's own idiom),
//         not the legacy world-X projection.
// ============================================================
static void TestObjectHairThroughTransform()
{
	std::cout << "Object: hair fiber tangent through rotation+translation+stretch..." << std::endl;

	const Point3 root( 0, 0, -0.05 );
	const Point3 tip( 0, 0, 0.05 );
	const Vector3 objTangent = Vector3Ops::Normalize( Vector3Ops::mkVector3( tip, root ) );	// (0,0,1)

	HairGeometry* g = MakeStraightStrandGeometry( root, tip, 0.02 );
	Object* o = new Object( g );
	safe_release( g );

	o->SetOrientation( Vector3( 0.3, 1.1, -0.7 ) );
	o->TranslateObject( Vector3( 5, -2, 3 ) );
	o->SetStretch( Vector3( 1.7, 0.6, 2.4 ) );		// non-uniform scale
	o->FinalizeTransformations();

	const Matrix4 M = o->GetFinalTransformMatrix();

	// Object-space ray that crosses the strand's centerline (h = 0)
	// exactly at its arc-length midpoint (u = 0.5, object-space point
	// (0,0,0)): origin (0.5,0,0), direction -X.  Forward-transform BOTH
	// through the object's own final matrix to get the equivalent
	// WORLD-space ray Object::IntersectRay expects (it inverse-
	// transforms internally, recovering this exact object-space ray).
	const Point3 objOrigin( 0.5, 0, 0 );
	const Vector3 objDir( -1, 0, 0 );
	const Point3 worldOrigin = Point3Ops::Transform( M, objOrigin );
	const Vector3 worldDir = Vector3Ops::Normalize( Vector3Ops::Transform( M, objDir ) );

	Ray r( worldOrigin, worldDir );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test1: ray hits the transformed strand" );
	Check( ri.geometric.bShadingTangentFromGeometry, "Test1: bShadingTangentFromGeometry set" );
	Check( ri.geometric.bHasShadingTangent, "Test1: bHasShadingTangent set" );

	// Ground truth: forward-transform the OBJECT-SPACE tangent through
	// the object's own matrix, exactly the vTangent idiom (Object.cpp,
	// the bHasTangent block) -- NOT the world-X projection.
	const Vector3 expectedTangent = Vector3Ops::Normalize( Vector3Ops::Transform( M, objTangent ) );

	Check( VecClose( ri.geometric.onb.u(), expectedTangent, 1e-9 ),
		"Test1: MONEY ASSERTION -- onb.u() aligns with the world-transformed curve tangent" );

	// Sanity: this really discriminates against the legacy world-X
	// projection (would only coincide with expectedTangent by fluke).
	const Vector3 n = ri.geometric.vNormal;
	Vector3 legacyT( 1.0 - n.x*n.x, -n.x*n.y, -n.x*n.z );
	if( Vector3Ops::SquaredModulus( legacyT ) < 1e-12 ) {
		legacyT = Vector3( -n.y*n.x, 1.0 - n.y*n.y, -n.y*n.z );
	}
	legacyT = Vector3Ops::Normalize( legacyT );
	Check( std::fabs( Vector3Ops::Dot( expectedTangent, legacyT ) ) < 0.999,
		"Test1: (sanity) world-transformed curve tangent is NOT the legacy world-X projection here" );

	Check( VecClose( ri.geometric.onb.w(), ri.geometric.vNormal, 1e-9 ),
		"Test1: onb.w() equals the reported world shading normal" );

	CheckOrthonormalRightHanded( ri.geometric.onb, "Test1" );

	o->release();
}

// ============================================================
// Test 2: identity transform -- onb.u() must match the OBJECT-space
//         tangent directly (world space == object space here).
// ============================================================
static void TestObjectHairIdentity()
{
	std::cout << "Object: hair fiber tangent under identity transform..." << std::endl;

	const Point3 root( 0, 0, -0.05 );
	const Point3 tip( 0, 0, 0.05 );
	const Vector3 objTangent = Vector3Ops::Normalize( Vector3Ops::mkVector3( tip, root ) );	// (0,0,1)

	HairGeometry* g = MakeStraightStrandGeometry( root, tip, 0.02 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0.5, 0, 0 ), Vector3( -1, 0, 0 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test2: ray hits the strand" );
	Check( ri.geometric.bHasShadingTangent, "Test2: bHasShadingTangent set" );
	Check( VecClose( ri.geometric.onb.u(), objTangent, 1e-9 ),
		"Test2: identity transform -- onb.u() matches the object-space tangent directly" );
	CheckOrthonormalRightHanded( ri.geometric.onb, "Test2" );

	o->release();
}

// ============================================================
// Test 3: legacy guard.  bShadingTangentFromGeometry WITHOUT
//         bHasShadingTangent (SDFGeometry heightfield mode, the
//         pre-existing consumer) still gets the untouched legacy
//         world-X projection -- reused verbatim from
//         CsgSurfacePayloadTest's Test 10 (P2 item 2) control case.
// ============================================================
static void TestObjectLegacyGuardNoSuppliedTangent()
{
	std::cout << "Object: legacy world-X path preserved when bHasShadingTangent is unset..." << std::endl;

	ConstantFunction2D* field = new ConstantFunction2D( 0.0 );
	SDFGeometry* g = new SDFGeometry( field, 2.0, 0.0, 256, 0.0, 8 );
	safe_release( field );

	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0.3, 0.2, 5.0 ), Vector3( 0, 0, -1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test3: ray hits the flat heightfield SDF" );
	Check( ri.geometric.bShadingTangentFromGeometry, "Test3: bShadingTangentFromGeometry set (SDFGeometry heightfield)" );
	Check( !ri.geometric.bHasShadingTangent, "Test3: bHasShadingTangent NOT set (legacy consumer never sets it)" );

	// Known closed-form legacy result for an exact +Z normal: world-X
	// projected into the normal plane is world-X itself.
	Check( VecClose( ri.geometric.onb.u(), Vector3( 1, 0, 0 ), 1e-9 ),
		"Test3: onb.u() is the legacy world-X projection, byte-identical to before this slice" );

	o->release();
}

// ============================================================
// Test 4: degenerate supplied tangent (parallel to the normal) --
//         falls back cleanly to the legacy world-X projection, no
//         NaN anywhere in the ONB.  Uses the stub because a real
//         HairGeometry hit can never produce this (see file header).
// ============================================================
static void TestObjectDegenerateSuppliedTangentFallsBack()
{
	std::cout << "Object: degenerate supplied tangent (parallel to normal) falls back cleanly..." << std::endl;

	const Vector3 n( 0, 0, 1 );
	StubTangentGeometry* g = new StubTangentGeometry(
		n, /*bShadingTangentFromGeometry=*/true, /*bHasShadingTangent=*/true,
		/*objShadingTangent=*/Vector3( 0, 0, 5 ),	// parallel to n (non-unit, to also prove the degeneracy check isn't fooled by magnitude)
		1.0, 1.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();	// identity: world normal/tangent equal object-space values

	Ray r( Point3( 0, 0, -1 ), Vector3( 0, 0, 1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test4: ray hits the stub" );
	Check( ri.geometric.bHasShadingTangent, "Test4: bHasShadingTangent set (stub supplied one)" );

	Check( VecFinite( ri.geometric.onb.u() ), "Test4: onb.u() is finite (no NaN)" );
	Check( VecFinite( ri.geometric.onb.v() ), "Test4: onb.v() is finite (no NaN)" );
	Check( VecFinite( ri.geometric.onb.w() ), "Test4: onb.w() is finite (no NaN)" );

	// Falls back to the SAME legacy world-X projection Test 3 pins:
	// n = (0,0,1) here too, so onb.u() should land on world-X.
	Check( VecClose( ri.geometric.onb.u(), Vector3( 1, 0, 0 ), 1e-9 ),
		"Test4: degenerate supplied tangent falls back to the legacy world-X projection" );

	CheckOrthonormalRightHanded( ri.geometric.onb, "Test4" );

	o->release();
}

// ============================================================
// Test 5: CSGObject's byte-duplicate ONB block, exercised via the
//         simple pass-through path (never-hit second operand,
//         mirrors CsgSurfacePayloadTest's Test 10 pattern) PLUS the
//         vShadingTangent write-back fix -- operand A itself carries
//         a REAL (non-identity) rotation+stretch, so operand A's own
//         Object::IntersectRay must ACTUALLY promote and write back
//         vShadingTangent into ITS parent (the CSG's local) frame for
//         the CSG's own tail block to then finish the promotion to
//         true world space.  With an identity operand transform this
//         write-back is a no-op and the test cannot tell a correct
//         write-back from a deleted one (P1, C2 round-1 review) --
//         the non-identity operand transform is what makes the
//         write-back load-bearing for this test.
// ============================================================
static void TestCsgPassThroughHonoursSuppliedTangent()
{
	std::cout << "CSGObject: pass-through tail block honours a supplied fiber tangent..." << std::endl;

	const Vector3 objNormal( 0, 0, 1 );
	const Vector3 objTangent( 1, 0, 0 );	// perpendicular to objNormal

	StubTangentGeometry* gA = new StubTangentGeometry(
		objNormal, /*bShadingTangentFromGeometry=*/true, /*bHasShadingTangent=*/true,
		objTangent, /*tEnter=*/1.0, /*tExit=*/1000.0 );
	Object* opA = new Object( gA );
	safe_release( gA );
	// Real, non-identity operand transform (P1 fix): orthogonality
	// between the stub's object-space normal and tangent survives ANY
	// invertible linear map (same proof as the file header's Test 4
	// derivation, applied one level earlier), so this introduces no
	// degeneracy -- it only makes operand A's own promotion, and its
	// write-back into vShadingTangent, actually do something.
	opA->SetOrientation( Vector3( 0.5, -0.3, 0.8 ) );
	opA->SetStretch( Vector3( 3.0, 1.0, 0.5 ) );
	opA->FinalizeTransformations();
	const Matrix4 Mopa = opA->GetFinalTransformMatrix();

	// Far-away, never-hit second operand (same trick as
	// CsgSurfacePayloadTest's Test 8/9/10).
	SphereGeometry* gB = new SphereGeometry( 1.0 );
	Object* opB = new Object( gB );
	safe_release( gB );
	opB->SetPosition( Point3( 100000, 100000, 100000 ) );
	opB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_UNION );
	const bool assigned = csg->AssignObjects( opA, opB );
	Check( assigned, "Test5: composite takes A(stub)/B(far sphere) operands" );

	csg->SetOrientation( Vector3( -0.4, 0.2, 0.9 ) );
	csg->TranslateObject( Vector3( -3, 8, 1 ) );
	csg->SetStretch( Vector3( 2.0, 0.5, 1.3 ) );
	csg->FinalizeTransformations();

	const Matrix4 M = csg->GetFinalTransformMatrix();

	// Ray in the CSG's local frame is (origin (0,0,-1), dir +Z).  The
	// stub geometry (see its class comment) reports a hit at a fixed
	// local ray-parameter range regardless of the actual ray, so this
	// still lands on A's synthetic plane through operand A's now-real
	// transform; forward-transform through the CSG's own matrix to get
	// the equivalent world ray (CSGObject::IntersectRay inverse-
	// transforms internally, same convention as Object::IntersectRay).
	const Point3 localOrigin( 0, 0, -1 );
	const Vector3 localDir( 0, 0, 1 );
	const Point3 worldOrigin = Point3Ops::Transform( M, localOrigin );
	const Vector3 worldDir = Vector3Ops::Normalize( Vector3Ops::Transform( M, localDir ) );

	Ray r( worldOrigin, worldDir );
	RayIntersection ri( r, nullRasterizerState );
	Hit( csg, r, ri );

	Check( ri.geometric.bHit, "Test5: ray hits the composite (A's synthetic plane)" );
	Check( ri.geometric.bShadingTangentFromGeometry, "Test5: bShadingTangentFromGeometry set" );
	Check( ri.geometric.bHasShadingTangent, "Test5: bHasShadingTangent set" );

	// Ground truth composed INDEPENDENTLY from the two known matrices,
	// one level at a time -- operand A's own promotion, then the CSG's.
	// Normalize commutes with a linear map up to a positive scalar (the
	// normalizing divisor), so composing with an intermediate
	// normalize (as the production code does at each level) or without
	// one (as here) gives the identical final DIRECTION -- one final
	// normalize is sufficient ground truth.
	const Vector3 expectedTangent = Vector3Ops::Normalize(
		Vector3Ops::Transform( M, Vector3Ops::Transform( Mopa, objTangent ) ) );
	Check( VecClose( ri.geometric.onb.u(), expectedTangent, 1e-9 ),
		"Test5: MONEY ASSERTION -- CSG composite onb.u() aligns with the doubly-promoted (A then CSG) fiber tangent" );
	Check( VecClose( ri.geometric.onb.w(), ri.geometric.vNormal, 1e-9 ),
		"Test5: onb.w() equals the reported world shading normal" );

	CheckOrthonormalRightHanded( ri.geometric.onb, "Test5" );

	safe_release( csg );
	safe_release( opA );
	safe_release( opB );
}

// ============================================================
// Test 6: AdoptCsgSurfacePayload regression -- CSG_INTERSECTION,
//         "outside both, A enters first, B enters while inside A"
//         (mirrors CsgSurfacePayloadTest's Test 1 nested-box
//         scenario).  `ri` starts as A's whole-record copy
//         (bHasShadingTangent == false, A never sets it), then
//         AdoptCsgSurfacePayload re-adopts B's geometric payload
//         because the reported entry boundary is wholly B's.  Before
//         the fix, AdoptCsgSurfacePayload copied
//         bShadingTangentFromGeometry but not vShadingTangent /
//         bHasShadingTangent, so the composite would report
//         bShadingTangentFromGeometry == true (B's) paired with
//         bHasShadingTangent == false (A's stale value) and a stale
//         vShadingTangent -- exactly the "mixed-surface" corruption
//         AdoptCsgSurfacePayload exists to prevent for every other
//         per-surface field.
// ============================================================
static void TestCsgAdoptSurfacePayloadCopiesSuppliedTangent()
{
	std::cout << "CSGObject: AdoptCsgSurfacePayload copies the supplied fiber tangent..." << std::endl;

	const Vector3 objNormal( 0, 0, 1 );
	const Vector3 objTangentB( 1, 0, 0 );	// perpendicular to objNormal

	// A: no supplied tangent at all (matches a plain box/sphere
	// operand) -- wide interval [1, 1000].
	StubTangentGeometry* gA = new StubTangentGeometry(
		objNormal, /*bShadingTangentFromGeometry=*/false, /*bHasShadingTangent=*/false,
		Vector3( 0, 0, 0 ), /*tEnter=*/1.0, /*tExit=*/1000.0 );
	Object* opA = new Object( gA );
	safe_release( gA );
	opA->FinalizeTransformations();

	// B: real supplied tangent -- narrow interval [40, 60], fully
	// nested inside A's [1, 1000] (triggers the "A enters first, B
	// enters while inside A" branch: A.range <= B.range <= A.range2).
	StubTangentGeometry* gB = new StubTangentGeometry(
		objNormal, /*bShadingTangentFromGeometry=*/true, /*bHasShadingTangent=*/true,
		objTangentB, /*tEnter=*/40.0, /*tExit=*/60.0 );
	Object* opB = new Object( gB );
	safe_release( gB );
	opB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_INTERSECTION );
	const bool assigned = csg->AssignObjects( opA, opB );
	Check( assigned, "Test6: composite takes A(no tangent)/B(tangent) operands" );
	csg->FinalizeTransformations();		// identity CSG transform -- isolates the AdoptCsgSurfacePayload fix

	Ray r( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );	// entry/exit ranges are stub-fixed; ray direction just needs to be a unit vector
	RayIntersection ri( r, nullRasterizerState );
	Hit( csg, r, ri );

	Check( ri.geometric.bHit, "Test6: ray hits the composite" );
	Check( Close( ri.geometric.range, 40.0, 1e-6 ), "Test6: (control) composite entry is B's range (40)" );
	Check( ri.geometric.bShadingTangentFromGeometry, "Test6: bShadingTangentFromGeometry adopted from B" );
	Check( ri.geometric.bHasShadingTangent,
		"Test6: MONEY ASSERTION -- bHasShadingTangent adopted from B (previously stayed A's stale FALSE)" );
	Check( VecClose( ri.geometric.vShadingTangent, objTangentB, 1e-9 ),
		"Test6: MONEY ASSERTION -- vShadingTangent adopted from B, not stale/absent" );

	// And the composite's own ONB actually used it (identity CSG
	// transform, so world == object space here).
	Check( VecClose( ri.geometric.onb.u(), objTangentB, 1e-9 ),
		"Test6: composite onb.u() reflects B's adopted tangent" );

	safe_release( csg );
	safe_release( opA );
	safe_release( opB );
}

// ============================================================
// Test 7: CSG-of-CSG (P1, C2 round-1 review) -- an inner CSGObject
//         with a REAL non-identity transform is operand A of an
//         outer CSGObject with a DIFFERENT non-identity transform.
//         This is the scenario CSGObject.cpp's own write-back
//         comment names explicitly ("a CSG nested one level deeper
//         needs THIS level's promotion applied to the field itself")
//         and that Test 5/6 cannot reach (both use an identity CSG-
//         or-operand transform on the level whose write-back would
//         otherwise be dead).  Three promotions must compose:
//         innermost Object -> inner CSG -> outer CSG.
// ============================================================
static void TestCsgOfCsgComposesThreeLevelPromotion()
{
	std::cout << "CSGObject: CSG-of-CSG composes a three-level fiber tangent promotion..." << std::endl;

	const Vector3 objNormal( 0, 0, 1 );
	const Vector3 objTangent( 1, 0, 0 );	// perpendicular to objNormal

	// Level 0: the tangent-bearing stub, wrapped in an Object with its
	// own real transform.
	StubTangentGeometry* gLeaf = new StubTangentGeometry(
		objNormal, /*bShadingTangentFromGeometry=*/true, /*bHasShadingTangent=*/true,
		objTangent, /*tEnter=*/1.0, /*tExit=*/1000.0 );
	Object* opLeaf = new Object( gLeaf );
	safe_release( gLeaf );
	opLeaf->SetOrientation( Vector3( 0.6, 0.1, -0.4 ) );
	opLeaf->SetStretch( Vector3( 1.4, 2.2, 0.7 ) );
	opLeaf->FinalizeTransformations();
	const Matrix4 Mleaf = opLeaf->GetFinalTransformMatrix();

	// Never-hit far operand for the INNER CSG.
	SphereGeometry* gInnerB = new SphereGeometry( 1.0 );
	Object* opInnerB = new Object( gInnerB );
	safe_release( gInnerB );
	opInnerB->SetPosition( Point3( 100000, 100000, 100000 ) );
	opInnerB->FinalizeTransformations();

	// Level 1: inner CSG, its own real (different) transform.
	CSGObject* innerCsg = new CSGObject( CSG_UNION );
	Check( innerCsg->AssignObjects( opLeaf, opInnerB ), "Test7: inner composite takes A(stub)/B(far sphere) operands" );
	innerCsg->SetOrientation( Vector3( -0.2, 0.9, 0.3 ) );
	innerCsg->SetStretch( Vector3( 0.8, 1.6, 2.5 ) );
	innerCsg->FinalizeTransformations();
	const Matrix4 Minner = innerCsg->GetFinalTransformMatrix();

	// Never-hit far operand for the OUTER CSG.
	SphereGeometry* gOuterB = new SphereGeometry( 1.0 );
	Object* opOuterB = new Object( gOuterB );
	safe_release( gOuterB );
	opOuterB->SetPosition( Point3( -100000, -100000, -100000 ) );
	opOuterB->FinalizeTransformations();

	// Level 2: outer CSG, wrapping the inner CSG as operand A, with yet
	// another real (different again) transform.
	CSGObject* outerCsg = new CSGObject( CSG_UNION );
	Check( outerCsg->AssignObjects( innerCsg, opOuterB ), "Test7: outer composite takes A(inner CSG)/B(far sphere) operands" );
	outerCsg->SetOrientation( Vector3( 1.1, -0.5, 0.2 ) );
	outerCsg->TranslateObject( Vector3( 4, -6, 2 ) );
	outerCsg->SetStretch( Vector3( 2.1, 0.9, 1.3 ) );
	outerCsg->FinalizeTransformations();
	const Matrix4 Mouter = outerCsg->GetFinalTransformMatrix();

	// Ray in the OUTER CSG's local frame; the stub reports a hit at a
	// fixed local ray-parameter range regardless of the actual ray (see
	// StubTangentGeometry's class comment), so this reaches the leaf
	// through both nested transforms.  Forward-transform through the
	// outer CSG's own matrix to get the equivalent world ray.
	const Point3 localOrigin( 0, 0, -1 );
	const Vector3 localDir( 0, 0, 1 );
	const Point3 worldOrigin = Point3Ops::Transform( Mouter, localOrigin );
	const Vector3 worldDir = Vector3Ops::Normalize( Vector3Ops::Transform( Mouter, localDir ) );

	Ray r( worldOrigin, worldDir );
	RayIntersection ri( r, nullRasterizerState );
	Hit( outerCsg, r, ri );

	Check( ri.geometric.bHit, "Test7: ray hits the CSG-of-CSG composite" );
	Check( ri.geometric.bShadingTangentFromGeometry, "Test7: bShadingTangentFromGeometry set" );
	Check( ri.geometric.bHasShadingTangent, "Test7: bHasShadingTangent set" );

	// Ground truth: three promotions composed INDEPENDENTLY from the
	// three known matrices, one final normalize (see Test 5's comment
	// for why an intermediate normalize per level doesn't change the
	// final direction).
	const Vector3 expectedTangent = Vector3Ops::Normalize(
		Vector3Ops::Transform( Mouter, Vector3Ops::Transform( Minner, Vector3Ops::Transform( Mleaf, objTangent ) ) ) );
	Check( VecClose( ri.geometric.onb.u(), expectedTangent, 1e-9 ),
		"Test7: MONEY ASSERTION -- onb.u() aligns with the three-level (leaf, inner CSG, outer CSG) composed tangent" );
	Check( VecClose( ri.geometric.onb.w(), ri.geometric.vNormal, 1e-9 ),
		"Test7: onb.w() equals the reported world shading normal" );

	CheckOrthonormalRightHanded( ri.geometric.onb, "Test7" );

	safe_release( outerCsg );
	safe_release( innerCsg );
	safe_release( opLeaf );
	safe_release( opInnerB );
	safe_release( opOuterB );
}

// ============================================================
// Test 8: singular operand transform (P3.5) -- a stretch that
//         collapses one axis to zero (0,1,1) zeroes out the promoted
//         tangent entirely (objTangent is along the collapsed X axis)
//         wherever the tangent isn't perpendicular to the collapsed
//         axis.  Object::IntersectRay must recognise the promoted
//         tangent itself (not just its projection) as degenerate,
//         clear bHasShadingTangent, and fall back to a clean
//         (non-NaN) legacy ONB -- a "valid" flag paired with a zero
//         vector would otherwise be a trap for CSGObject's own
//         nesting promotion.
// ============================================================
static void TestObjectSingularTransformClearsSuppliedTangent()
{
	std::cout << "Object: singular operand transform clears bHasShadingTangent, no NaN..." << std::endl;

	const Vector3 objNormal( 0, 0, 1 );
	const Vector3 objTangent( 1, 0, 0 );	// perpendicular to objNormal; lies EXACTLY along the axis about to be collapsed

	StubTangentGeometry* g = new StubTangentGeometry(
		objNormal, /*bShadingTangentFromGeometry=*/true, /*bHasShadingTangent=*/true,
		objTangent, 1.0, 1.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->SetStretch( Vector3( 0, 1, 1 ) );	// collapses the X axis -- objTangent maps to the zero vector
	o->FinalizeTransformations();

	Ray r( Point3( 0, 0, -1 ), Vector3( 0, 0, 1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test8: ray hits the stub" );
	Check( !ri.geometric.bHasShadingTangent,
		"Test8: MONEY ASSERTION -- bHasShadingTangent cleared after a singular-transform collapse" );

	Check( VecFinite( ri.geometric.onb.u() ), "Test8: onb.u() is finite (no NaN)" );
	Check( VecFinite( ri.geometric.onb.v() ), "Test8: onb.v() is finite (no NaN)" );
	Check( VecFinite( ri.geometric.onb.w() ), "Test8: onb.w() is finite (no NaN)" );

	// The collapsed transform still maps the +Z object normal to +Z
	// world normal (unaffected axis), so this lands on the SAME known
	// legacy world-X fallback Tests 3/4 pin.
	Check( VecClose( ri.geometric.onb.u(), Vector3( 1, 0, 0 ), 1e-9 ),
		"Test8: falls back cleanly to the legacy world-X projection" );

	CheckOrthonormalRightHanded( ri.geometric.onb, "Test8" );

	o->release();
}

// ============================================================
// Test 9: NormalMap through a real hair hit -- residual wave 2 item A.
//         onb.u() must stay fiber-aligned (projected into the
//         perturbed normal's plane), not replaced by an arbitrary
//         canonical-axis tangent.  Expected value computed
//         INDEPENDENTLY of the modifier's own CreateFromWU call.
// ============================================================
static void TestNormalMapPreservesHairFiberTangent()
{
	std::cout << "NormalMap: preserves the fiber tangent on a hair hit..." << std::endl;

	const Point3 root( 0, 0, -0.05 );
	const Point3 tip( 0, 0, 0.05 );
	HairGeometry* g = MakeStraightStrandGeometry( root, tip, 0.02 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0.5, 0, 0 ), Vector3( -1, 0, 0 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test9: ray hits the strand" );
	Check( ri.geometric.bHasShadingTangent, "Test9: bHasShadingTangent set (precondition)" );

	// Snapshot the pre-modify frame: HairGeometry sets neither
	// bHasTangent nor derivatives.valid, so NormalMap's last-ditch
	// fallback (T=onb.u(), B=onb.v()) is exactly what fires -- these
	// ARE the values the modifier will read.
	const Vector3 oldU = ri.geometric.onb.u();
	const Vector3 oldV = ri.geometric.onb.v();
	const Vector3 oldN = ri.geometric.vNormal;

	// r=0.75,g=0.35 -> nx=0.5, ny=-0.3, dScale=1 -> nz=sqrt(1-0.25-0.09).
	UniformColorPainter* pPainter = new UniformColorPainter( RISEPel( 0.75, 0.35, 1.0 ) );
	NormalMap* pMod = new NormalMap( *pPainter, 1.0 );
	safe_release( pPainter );

	const Scalar nx = 0.5, ny = -0.3;
	const Scalar nz = std::sqrt( 1.0 - nx*nx - ny*ny );
	const Vector3 expectedNormal = Vector3Ops::Normalize( oldU * nx + oldV * ny + oldN * nz );
	const Vector3 uProj = oldU - expectedNormal * Vector3Ops::Dot( oldU, expectedNormal );
	Check( Vector3Ops::SquaredModulus( uProj ) > 1e-12, "Test9: (sanity) projection is non-degenerate" );
	const Vector3 expectedU = Vector3Ops::Normalize( uProj );

	pMod->Modify( ri.geometric );
	safe_release( pMod );

	Check( VecClose( ri.geometric.vNormal, expectedNormal, 1e-9 ),
		"Test9: (sanity) perturbed normal matches the independently-computed value" );
	Check( VecClose( ri.geometric.onb.u(), expectedU, 1e-9 ),
		"Test9: MONEY ASSERTION -- onb.u() stays fiber-aligned (projected into the perturbed normal's plane)" );
	Check( VecClose( ri.geometric.onb.w(), ri.geometric.vNormal, 1e-9 ),
		"Test9: onb.w() equals the perturbed normal" );
	CheckOrthonormalRightHanded( ri.geometric.onb, "Test9" );

	o->release();
}

// ============================================================
// Test 10: NormalMap through a non-hair hit -- byte-matches the
//          pre-fix (unconditional CreateFromW) behaviour.  Golden
//          value is a fresh, independent CreateFromW call.
// ============================================================
static void TestNormalMapNonHairByteMatchesLegacy()
{
	std::cout << "NormalMap: non-hair hit byte-matches legacy CreateFromW rebuild..." << std::endl;

	// docs/CLOTH_FABRIC_DESIGN.md 9.1 regression-sweep note: this control
	// used to be a SphereGeometry hit, on the assumption that a sphere
	// never supplies a shading tangent.  Section 9.1 gave SphereGeometry
	// (among other analytic primitives) a REAL geometry-supplied tangent
	// from its own closed-form dpdu, so a sphere hit no longer satisfies
	// this test's precondition.  BoxGeometry is not one of that fix's
	// eight write sites and still takes the legacy CreateFromW path
	// unconditionally -- it is the control this test actually needs.
	BoxGeometry* g = new BoxGeometry( 2.0, 2.0, 2.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test10: ray hits the box" );
	Check( !ri.geometric.bHasShadingTangent, "Test10: (precondition) box hit carries no supplied tangent" );

	const Vector3 oldU = ri.geometric.onb.u();
	const Vector3 oldV = ri.geometric.onb.v();
	const Vector3 oldN = ri.geometric.vNormal;

	UniformColorPainter* pPainter = new UniformColorPainter( RISEPel( 0.75, 0.35, 1.0 ) );
	NormalMap* pMod = new NormalMap( *pPainter, 1.0 );
	safe_release( pPainter );

	const Scalar nx = 0.5, ny = -0.3;
	const Scalar nz = std::sqrt( 1.0 - nx*nx - ny*ny );
	const Vector3 expectedNormal = Vector3Ops::Normalize( oldU * nx + oldV * ny + oldN * nz );

	pMod->Modify( ri.geometric );
	safe_release( pMod );

	// Golden: an independent CreateFromW call on the same perturbed
	// normal -- the legacy, unconditional rebuild this hit must still
	// take because bHasShadingTangent is false.
	OrthonormalBasis3D golden;
	golden.CreateFromW( expectedNormal );

	Check( VecClose( ri.geometric.onb.u(), golden.u(), 1e-9 ), "Test10: onb.u() byte-matches the legacy CreateFromW golden" );
	Check( VecClose( ri.geometric.onb.v(), golden.v(), 1e-9 ), "Test10: onb.v() byte-matches the legacy CreateFromW golden" );
	Check( VecClose( ri.geometric.onb.w(), golden.w(), 1e-9 ), "Test10: onb.w() byte-matches the legacy CreateFromW golden" );

	o->release();
}

// ============================================================
// Test 11: ReliefModifier (uv domain) through a real hair hit -- same
//          guard as Test 9, via a height-gradient central difference
//          instead of NormalMap's tangent-space decode.
// ============================================================
static void TestReliefUVPreservesHairFiberTangent()
{
	std::cout << "ReliefModifier(uv): preserves the fiber tangent on a hair hit..." << std::endl;

	const Point3 root( 0, 0, -0.05 );
	const Point3 tip( 0, 0, 0.05 );
	HairGeometry* g = MakeStraightStrandGeometry( root, tip, 0.02 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0.5, 0, 0 ), Vector3( -1, 0, 0 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test11: ray hits the strand" );
	Check( ri.geometric.bHasShadingTangent, "Test11: bHasShadingTangent set (precondition)" );

	const Vector3 oldU = ri.geometric.onb.u();
	const Vector3 oldV = ri.geometric.onb.v();
	const Vector3 oldN = ri.geometric.vNormal;

	// a=0.4, b=-0.3, step=0.05.  The central difference over the linear
	// field is 2*a*step in u and 2*b*step in v (the cross terms cancel
	// exactly -- see the class comment), and the modifier divides by
	// 2*step, so the gradient it sees is exactly (a, b) = (0.4, -0.3).
	// The amplitude is the design-7.2 fold of the legacy (S=1, W=0.05,
	// normalize FALSE) this case used to pass: S' = -S*2W = -0.1.  With
	// the Blinn sign the tilt is therefore
	//   N - S'*(T*a + B*b) = N + T*0.04 + B*(-0.03),
	// i.e. the SAME goldens the deleted BumpMap produced.
	LinearGradientFunction2D* pFunc = new LinearGradientFunction2D( 0.4, -0.3 );
	Function2DScalarPainter* pHeight = new Function2DScalarPainter( pFunc );
	safe_release( pFunc );
	ReliefModifier* pMod = new ReliefModifier( *pHeight, -0.1, ReliefDomain::UV, 0.05, 0.0 );
	safe_release( pHeight );

	const Scalar bumpU = 0.04, bumpV = -0.03;
	const Vector3 expectedNormal = Vector3Ops::Normalize( oldN + oldU * bumpU + oldV * bumpV );
	const Vector3 uProj = oldU - expectedNormal * Vector3Ops::Dot( oldU, expectedNormal );
	Check( Vector3Ops::SquaredModulus( uProj ) > 1e-12, "Test11: (sanity) projection is non-degenerate" );
	const Vector3 expectedU = Vector3Ops::Normalize( uProj );

	pMod->Modify( ri.geometric );
	safe_release( pMod );

	Check( VecClose( ri.geometric.vNormal, expectedNormal, 1e-9 ),
		"Test11: (sanity) perturbed normal matches the independently-computed value" );
	Check( VecClose( ri.geometric.onb.u(), expectedU, 1e-9 ),
		"Test11: MONEY ASSERTION -- onb.u() stays fiber-aligned (projected into the perturbed normal's plane)" );
	Check( VecClose( ri.geometric.onb.w(), ri.geometric.vNormal, 1e-9 ),
		"Test11: onb.w() equals the perturbed normal" );
	CheckOrthonormalRightHanded( ri.geometric.onb, "Test11" );

	o->release();
}

// ============================================================
// Test 12: ReliefModifier (uv domain) through a non-hair hit --
//          byte-matches the pre-fix (unconditional CreateFromW)
//          behaviour.
// ============================================================
static void TestReliefUVNonHairByteMatchesLegacy()
{
	std::cout << "ReliefModifier(uv): non-hair hit byte-matches legacy CreateFromW rebuild..." << std::endl;

	// See TestNormalMapNonHairByteMatchesLegacy's comment: BoxGeometry,
	// not SphereGeometry, is the control docs/CLOTH_FABRIC_DESIGN.md 9.1
	// leaves on the legacy CreateFromW path.
	BoxGeometry* g = new BoxGeometry( 2.0, 2.0, 2.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	Ray r( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( o, r, ri );

	Check( ri.geometric.bHit, "Test12: ray hits the box" );
	Check( !ri.geometric.bHasShadingTangent, "Test12: (precondition) box hit carries no supplied tangent" );

	const Vector3 oldU = ri.geometric.onb.u();
	const Vector3 oldV = ri.geometric.onb.v();
	const Vector3 oldN = ri.geometric.vNormal;

	// Same fold as Test 11: S' = -1.0*2*0.05 = -0.1.
	LinearGradientFunction2D* pFunc = new LinearGradientFunction2D( 0.4, -0.3 );
	Function2DScalarPainter* pHeight = new Function2DScalarPainter( pFunc );
	safe_release( pFunc );
	ReliefModifier* pMod = new ReliefModifier( *pHeight, -0.1, ReliefDomain::UV, 0.05, 0.0 );
	safe_release( pHeight );

	const Scalar bumpU = 0.04, bumpV = -0.03;
	const Vector3 expectedNormal = Vector3Ops::Normalize( oldN + oldU * bumpU + oldV * bumpV );

	pMod->Modify( ri.geometric );
	safe_release( pMod );

	OrthonormalBasis3D golden;
	golden.CreateFromW( expectedNormal );

	Check( VecClose( ri.geometric.onb.u(), golden.u(), 1e-9 ), "Test12: onb.u() byte-matches the legacy CreateFromW golden" );
	Check( VecClose( ri.geometric.onb.v(), golden.v(), 1e-9 ), "Test12: onb.v() byte-matches the legacy CreateFromW golden" );
	Check( VecClose( ri.geometric.onb.w(), golden.w(), 1e-9 ), "Test12: onb.w() byte-matches the legacy CreateFromW golden" );

	o->release();
}

// ============================================================
//  main
// ============================================================
int Run()
{
	std::cout << "===== HairTangentPlumbingTest (Slice C2) =====" << std::endl << std::endl;

	TestObjectHairThroughTransform();
	TestObjectHairIdentity();
	TestObjectLegacyGuardNoSuppliedTangent();
	TestObjectDegenerateSuppliedTangentFallsBack();
	TestCsgPassThroughHonoursSuppliedTangent();
	TestCsgAdoptSurfacePayloadCopiesSuppliedTangent();
	TestCsgOfCsgComposesThreeLevelPromotion();
	TestObjectSingularTransformClearsSuppliedTangent();
	TestNormalMapPreservesHairFiberTangent();
	TestNormalMapNonHairByteMatchesLegacy();
	TestReliefUVPreservesHairFiberTangent();
	TestReliefUVNonHairByteMatchesLegacy();

	std::cout << std::endl << g_pass << " passed, " << g_fail << " failed." << std::endl;
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_HairTangentPlumbingTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "HairInteriorMediumSkipTest") == 0) {
		++ran;
		std::printf("\n--- [HairInteriorMediumSkipTest] ---\n");
		const int rc = Suite_HairInteriorMediumSkipTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HairInteriorMediumSkipTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HairMaterialChunkTest") == 0) {
		++ran;
		std::printf("\n--- [HairMaterialChunkTest] ---\n");
		const int rc = Suite_HairMaterialChunkTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HairMaterialChunkTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HairTangentPlumbingTest") == 0) {
		++ran;
		std::printf("\n--- [HairTangentPlumbingTest] ---\n");
		const int rc = Suite_HairTangentPlumbingTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HairTangentPlumbingTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== HairPlumbingSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
