//////////////////////////////////////////////////////////////////////
//
//  LegacyChainMISPartnerTest.cpp - compact regression gate for DL-171 /
//  DL-209 (docs/DL170_DL171_HWSS_AND_LEGACY_MIS_PARTNERS.md); the
//  original (heavier) suite was removed by the a05b344df pruning.
//
//  The legacy shader-op chain (`DirectLightingShaderOp` NEE +
//  `DistributionTracingShaderOp` BSDF-sampled continuation) must
//  partition a Lambertian albedo-1 receiver's area-emitter response to
//  the closed form  Le * R^2 / d^2, chain-aware:
//    * canonical [NEE, dt] chain            -> closed form (both strategies
//                                              MIS-weighted, sum to 1);
//    * NEE alone (chainHasBsdfContinuationOp=false) -> closed form
//      (no competing strategy: weight 1); with a PHANTOM partner
//      (=true) it reads meaningfully BELOW (the pre-ruling UNDER);
//    * dt alone  (chainHasNEEOp=false)       -> closed form; with a
//      phantom NEE partner (=true) it reads BELOW (DL-209's shape).
//
//  The legacy chain is FROZEN: it must keep rendering bit-identically;
//  this gate stops its MIS partner ruling from silently regressing.
//
//  Cost: one 4x4 Job build + 6 batches of 20000 single-bounce samples.
//  Bands are wide for the small N (noise measured in the report); the
//  phantom-partner contrast rows sit >10% from the closed form.
//
//  Build:
//    make -C build/make/rise build-test/LegacyChainMISPartnerTest
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#ifdef _WIN32
#include <process.h>
inline int RiseTestPid() { return _getpid(); }
#else
#include <unistd.h>
inline int RiseTestPid() { return static_cast<int>( ::getpid() ); }
#endif

#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRadianceMap.h"
#include "../src/Library/Rendering/PixelBasedRasterizerHelper.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Shaders/DistributionTracingShaderOp.h"
#include "../src/Library/Shaders/DirectLightingShaderOp.h"
#include "../src/Library/Shaders/ReflectionShaderOp.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/PerfectReflectorMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/Color/ColorUtils.h"
#include "TestStubObject.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* what )
{
	if( condition ) {
		std::cout << "    ok   " << what << std::endl;
		passCount++;
	} else {
		std::cout << "  FAIL: " << what << std::endl;
		failCount++;
	}
}

//////////////////////////////////////////////////////////////////////
// A no-op rasterizer output -- the fixture renders one throwaway
// frame only to make the Job build its real RayCaster / LightSampler /
// EnvironmentSampler; the image is never inspected.
//////////////////////////////////////////////////////////////////////
class NullRasterizerOutput
	: public virtual IRasterizerOutput
	, public virtual Reference
{
protected:
	virtual ~NullRasterizerOutput() {}
public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	virtual void OutputImage( const IRasterImage&, const Rect*, const unsigned int ) override {}
};

static void CheckRel( double measured, double expected, double relTol, const char* what )
{
	const double denom = std::fabs( expected ) > 1e-12 ? std::fabs( expected ) : 1.0;
	const double relErr = std::fabs( measured - expected ) / denom;
	std::cout << "    " << what << "  measured=" << measured << " expected=" << expected
		<< " relErr=" << ( relErr * 100.0 ) << "%" << std::endl;
	Check( relErr <= relTol, what );
}
//////////////////////////////////////////////////////////////////////
// Fixture -- same idiom as PTGuidingMISPartitionTest.cpp: build a real
// Job/Scene/RayCaster from scene text, exposing the live IRayCaster*/
// IScene* production code uses.
//////////////////////////////////////////////////////////////////////
struct Fixture
{
	IJobPriv* pJob;
	IRayCaster* pCaster;
	const IScene* pScene;
	std::string scenePath;

	Fixture() : pJob( 0 ), pCaster( 0 ), pScene( 0 ) {}

	bool Build( const std::string& sceneText, const char* tag )
	{
		std::error_code ec;
		std::filesystem::path dir = std::filesystem::temp_directory_path( ec );
		if( ec || dir.empty() ) dir = ".";
		char fname[256];
		std::snprintf( fname, sizeof(fname), "legacy_mis_%s_%d.RISEscene", tag, RiseTestPid() );
		scenePath = ( dir / fname ).generic_string();
		{
			std::ofstream ofs( scenePath );
			if( !ofs.is_open() ) return false;
			ofs << sceneText;
		}

		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return false;
		if( !pJob->LoadAsciiSceneAuto( scenePath.c_str() ) ) return false;

		pJob->RemoveRasterizerOutputs();
		NullRasterizerOutput* pOut = new NullRasterizerOutput();
		GlobalLog()->PrintNew( pOut, __FILE__, __LINE__, "test null output" );
		pJob->GetRasterizer()->AddRasterizerOutput( pOut );
		safe_release( pOut );

		std::srand( 4171u );
		if( !pJob->Rasterize() ) return false;

		PixelBasedRasterizerHelper* pHelper =
			dynamic_cast<PixelBasedRasterizerHelper*>( pJob->GetRasterizer() );
		if( !pHelper ) return false;
		pCaster = pHelper->GetRayCaster();
		pScene = pJob->GetScene();
		return pCaster != 0 && pScene != 0;
	}

	~Fixture()
	{
		safe_release( pJob );
		if( !scenePath.empty() ) {
			std::remove( scenePath.c_str() );
		}
	}
};

static const Scalar kSphereRadius = 2.0;
static const Scalar kSphereDist   = 5.0;
static const Scalar kSphereScale  = 4.0;

//! Same construction as `PTGuidingMISPartitionTest`'s own `AreaLightScene`
//! -- a Lambertian-luminaire sphere overhead, reached both by NEE
//! (`DirectLightingShaderOp`) and by a BSDF-sampled continuation ray
//! (`DistributionTracingShaderOp`).  Its OWN shader
//! (`standard_shader { shaderop DefaultDirectLighting }`) gets
//! `DefaultEmission` auto-prepended by `Job::AddStandardShader`, so a
//! ray landing on it is shaded by the REAL production
//! `[EmissionShaderOp, DirectLightingShaderOp]` chain.
static std::string AreaLightScene()
{
	std::ostringstream ss;
	ss <<
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n"
		"\n"
		"lambertian_luminaire_material\n{\n\tname emitter\n\texitance white\n"
		"\tscale " << kSphereScale << "\n\tmaterial none\n}\n"
		"\n"
		"sphere_geometry\n{\n\tname lightball\n\tradius " << kSphereRadius << "\n}\n"
		"\n"
		"standard_object\n{\n\tname light_object\n\tgeometry lightball\n"
		"\tmaterial emitter\n\tposition 0 0 " << kSphereDist << "\n}\n"
		"\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n"
		"\n"
		"pixelpel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 -3\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 40.0\n}\n"
		"\n";
	return ss.str();
}

//! A synthetic front-facing hit at the origin, normal along +Z (the
//! same idiom as PTGuidingMISPartitionTest's IntegrateOneSample) --
//! shared by every row below.
static void BuildHit( RayIntersection& hit, const IMaterial& material, const IObject& obj )
{
	hit.geometric.bHit = true;
	hit.geometric.range = 1;
	hit.geometric.ptIntersection = Point3( 0, 0, 0 );
	hit.geometric.vNormal = Vector3( 0, 0, 1 );
	hit.geometric.vGeomNormal = Vector3( 0, 0, 1 );
	hit.geometric.onb.CreateFromW( hit.geometric.vNormal );
	hit.pObject = &obj;
	hit.pMaterial = &material;
}

//////////////////////////////////////////////////////////////////////
// One legacy-chain furnace sample.  `pNee`/`pDist` are each optional
// (0 = "this op is not in the chain"), and `chainHasNEEOp`/
// `chainHasBsdfContinuationOp` are the CHAIN-COMPOSITION facts a real
// StandardShader would resolve from its own op list and stamp onto
// `rs` before dispatching (see RAY_STATE::chainHasNEEOp's doc) --
// passed explicitly here so each row can construct whatever chain
// shape it needs without a full scene-language shader chunk.
//////////////////////////////////////////////////////////////////////
static Scalar RunLegacyChainSample(
	const Fixture& fx,
	const IMaterial& material,
	DirectLightingShaderOp* pNee,
	DistributionTracingShaderOp* pDist,
	bool chainHasNEEOp,
	bool chainHasBsdfContinuationOp,
	RuntimeContext& rc,
	StubObject& shadingObject
	)
{
	const RasterizerState rast{};
	RayIntersection hit( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
	BuildHit( hit, material, shadingObject );

	IORStack stack( 1.0 );
	IRayCaster::RAY_STATE rs;
	rs.depth = 0;
	rs.importance = 1.0;
	rs.considerEmission = true;
	rs.type = IRayCaster::RAY_STATE::eRayDiffuse;
	rs.chainHasNEEOp = chainHasNEEOp;
	rs.chainHasBsdfContinuationOp = chainHasBsdfContinuationOp;

	RISEPel total( 0, 0, 0 );
	RISEPel c( 0, 0, 0 );
	if( pNee ) {
		pNee->PerformOperation( rc, hit, *fx.pCaster, rs, c, stack, 0 );
		total = total + c;
	}
	if( pDist ) {
		pDist->PerformOperation( rc, hit, *fx.pCaster, rs, c, stack, 0 );
		total = total + c;
	}
	return ColorMath::MaxValue( total );
}

static Scalar RunLegacyChainBatch(
	const Fixture& fx,
	const IMaterial& material,
	bool forceCheckEmitters,
	bool includeNee,
	bool includeDist,
	bool chainHasNEEOp,
	bool chainHasBsdfContinuationOp,
	unsigned int nSamples,
	unsigned int seedBase
	)
{
	DirectLightingShaderOp* nee = includeNee ? new DirectLightingShaderOp( 0 ) : 0;
	if( nee ) GlobalLog()->PrintNew( nee, __FILE__, __LINE__, "legacy chain NEE op" );
	// numSamples=1, irradiancecaching=false, forcecheckemitters=<row>,
	// reflections=refractions=diffuse=translucents=true (trace
	// whatever the material's own SPF emits).
	DistributionTracingShaderOp* dist = includeDist ? new DistributionTracingShaderOp(
		1, false, forceCheckEmitters, true, true, true, true ) : 0;
	if( dist ) GlobalLog()->PrintNew( dist, __FILE__, __LINE__, "legacy chain distribution-tracing op" );

	StubObject* shadingObject = new StubObject();
	GlobalLog()->PrintNew( shadingObject, __FILE__, __LINE__, "legacy chain shading object" );

	Scalar sum = 0;
	for( unsigned int i = 0; i < nSamples; ++i ) {
		RandomNumberGenerator rng( seedBase + i );
		IndependentSampler sampler( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		(void)sampler;
		sum += RunLegacyChainSample( fx, material, nee, dist,
			chainHasNEEOp, chainHasBsdfContinuationOp, rc, *shadingObject );
	}

	shadingObject->release();
	if( dist ) dist->release();
	if( nee ) nee->release();
	return sum / nSamples;
}

static void RunRows()
{
	Fixture fx;
	Check( fx.Build( AreaLightScene(), "area" ), "legacy chain area fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const Scalar Le = kSphereScale / PI;
	const Scalar expected = Le * ( kSphereRadius * kSphereRadius ) / ( kSphereDist * kSphereDist );

	UniformColorPainter* white = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( white, __FILE__, __LINE__, "legacy chain white painter" );
	LambertianMaterial* mat = new LambertianMaterial( *white );
	GlobalLog()->PrintNew( mat, __FILE__, __LINE__, "legacy chain Lambertian" );

	const unsigned int kN = 20000;
	const Scalar tol = 0.04;

	// Canonical paired chain: partitions to the closed form.
	CheckRel( RunLegacyChainBatch( fx, *mat, false, true, true, true, true, kN, 52000 ), expected, tol,
		"DL-171: canonical [DirectLighting, dt] chain reads the closed form" );

	// NEE alone.
	{
		const Scalar phantom = RunLegacyChainBatch( fx, *mat, false, true, false, false, true, kN, 54000 );
		Check( phantom > 0 && phantom < expected * Scalar( 0.9 ),
			"DL-171: NEE alone with a PHANTOM BSDF partner reads BELOW the closed form" );
		CheckRel( RunLegacyChainBatch( fx, *mat, false, true, false, false, false, kN, 55000 ), expected, tol,
			"DL-171: NEE alone, chainHasBsdfContinuationOp=false: weight 1, closed form" );
	}

	// dt alone (DL-209).
	{
		const Scalar phantom = RunLegacyChainBatch( fx, *mat, false, false, true, true, false, kN, 56000 );
		Check( phantom > 0 && phantom < expected * Scalar( 0.9 ),
			"DL-209: dt alone with a PHANTOM NEE partner reads BELOW the closed form" );
		CheckRel( RunLegacyChainBatch( fx, *mat, false, false, true, false, false, kN, 57000 ), expected, tol,
			"DL-209: dt alone, chainHasNEEOp=false: weight 1, closed form" );
	}

	mat->release();
	white->release();
}

int main()
{
	GlobalLog();
	RunRows();

	std::cout << std::endl;
	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	if( failCount == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	return 1;
}
