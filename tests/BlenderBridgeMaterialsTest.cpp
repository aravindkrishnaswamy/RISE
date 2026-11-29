//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeMaterialsTest.cpp
//  Consolidated Blender bridge material translation tests (coat, coat-normal, fabric, hair, SSS, thin-film).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <iostream>
#include <string>
#include "../src/Blender/native/rise_blender_bridge.cpp"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Materials/CoatedMaterial.h"
#include "../src/Library/Materials/FabricMaterial.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Utilities/Color/ColorMath.h"
#include "../src/Library/Utilities/Math3D/VectorsOps.h"
#include <filesystem>
#include <fstream>
#ifdef _WIN32
	#include <process.h>
	static int RiseTestPid() { return _getpid(); }
#else
	#include <unistd.h>
	static int RiseTestPid() { return static_cast<int>( ::getpid() ); }
#endif
#include "../src/Library/Interfaces/IModifierManager.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterImageWriter.h"
#include "../src/Library/Interfaces/IWriteBuffer.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Utilities/IORStack.h"
#include <cstdlib>
#include <limits>
#include <vector>
#ifdef _WIN32
	#include <process.h>
	#include <io.h>
	#define getpid _getpid
	#define RISE_TEST_DUP    _dup
	#define RISE_TEST_DUP2   _dup2
	#define RISE_TEST_CLOSE  _close
	#define RISE_TEST_FILENO _fileno
#else
	#include <unistd.h>
	#define RISE_TEST_DUP    dup
	#define RISE_TEST_DUP2   dup2
	#define RISE_TEST_CLOSE  close
	#define RISE_TEST_FILENO fileno
#endif
#include "../src/Library/Interfaces/IGeometryManager.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IFunction2D.h"
#include "../src/Library/Interfaces/IFunction2DManager.h"
#include "../src/Library/Geometry/HairGeometry.h"
#include "../src/Library/Materials/HairBSDF.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "../src/Library/Utilities/Reference.h"   // Implementation::Reference -- base for the linear-ramp IFunction2D below (P1 bump-normalize test)
#include "TestTempDir.h"
#include "../src/Library/Materials/RandomWalkSSSMaterial.h"
#include "../src/Library/Interfaces/IScalarPainterManager.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Materials/GGXMaterial.h"

// ============================================================================
//  Sub-suite: BlenderBridgeCoatTest (from BlenderBridgeCoatTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeCoatTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeCoatTest.cpp - Contract test for the COAT half of
//    the Blender native bridge (ABI v13): `rise_blender_material`'s
//    `coat_weight` / `coat_weight_texture_painter_name` /
//    `coat_tint_painter_name` / `coat_roughness` /
//    `coat_roughness_texture_painter_name` / `coat_ior` fields and the
//    `add_pbr_metallic_roughness_material` wrap that consumes them, in
//    src/Blender/native/rise_blender_bridge.cpp.  Debt DL-186
//    (docs/DEBT_LEDGER.md); the mapping contract is
//    docs/BLENDER_MATERIAL_TRANSLATION.md "Coat and Subsurface".
//
//  WHY THIS TEST INCLUDES A .cpp.  Same reasoning as
//  BlenderBridgeFabricTest.cpp's own banner: the bridge's translation
//  functions live in an anonymous namespace inside a standalone shared
//  library, so the only way to exercise the REAL, SHIPPING
//  `add_material` / `add_pbr_metallic_roughness_material` is to
//  compile the bridge .cpp into this test's own translation unit.
//
//  RED-PROOF HISTORY: this file was first written against a
//  `rise_blender_bridge.h` / `.cpp` that had NO `coat_*` fields and no
//  coat-wrap branch at all -- `CoatFixture()`'s callers referencing
//  `material.coat_weight` failed to COMPILE ("no member named
//  'coat_weight' in 'rise_blender_material'").  Once the header/.cpp
//  gained the six fields and the coated_material wrap branch, this
//  file compiles and the checks below exercise the real behaviour.
//
//  The eight groups mirror BlenderBridgeFabricTest.cpp's own sheen
//  groups, one layer over (`coated_material` instead of
//  `fabric_material`):
//
//    1. ABI VERSION 13; the coat + subsurface fields are APPENDED
//       after `sheen_roughness_texture_painter_name` (every v12 offset
//       survives).
//    2. NO COAT -> NO CHANGE.
//    3. COAT -> A REAL CoatedMaterial WRAPPING THE REAL PBR BASE.
//    4. NUMERIC coat_roughness CHANGES THE RESPONSE.
//    5. TEXTURE-DRIVEN coat_weight (the v13 texture exception,
//       mirroring sheen_roughness_texture_painter_name's own v12
//       precedent) really varies coverage across UV.
//    6. COAT + EMISSION KEEP BOTH.
//    7. COAT + SHEEN: the coat now composes OVER the fabric (sheen)
//       result (DL-23 follow-up, docs/DEBT_LEDGER.md -- lifted
//       `coated_material`'s substrate-allowlist refusal of a
//       `FabricMaterial`; mirrors GLTFSceneImporter.cpp's identical
//       clearcoat-over-sheen composition) -- the final material is a
//       CoatedMaterial whose base is the FabricMaterial (registered
//       under `::sheenbase_undercoat`), and its response DIFFERS from
//       a sheen-only control (the coat lobe genuinely contributes).
//       This test used to assert the OLD "sheen wins, coat skipped"
//       layering; it now asserts the new composition.
//    8. An unresolvable `coat_tint_painter_name` is a fatal failure,
//       matching sheen_color_painter_name's own required-slot
//       convention.
//
//////////////////////////////////////////////////////////////////////


// The unit under test.  See the banner for why this is a .cpp include.


using RISE::Implementation::CoatedMaterial;
using RISE::Implementation::FabricMaterial;
using RISE::Implementation::LambertianLuminaireMaterial;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

//! Same fixed shading point + light direction BlenderBridgeFabricTest.cpp
//! uses, so the two suites' numbers stay comparable if anyone reads them
//! side by side.
RISE::RayIntersectionGeometric MakeProbe( const double u = 0.5, const double v = 0.5 )
{
	const double th = 40.0 * 3.14159265358979323846 / 180.0;
	const RISE::Vector3 inDir( std::sin( th ), 0, -std::cos( th ) );
	RISE::Ray inRay( RISE::Point3( std::sin( th ), 0, 1.0 ), inDir );
	RISE::RasterizerState rs = { 0, 0 };
	RISE::RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = RISE::Point3( 0, 0, 0 );
	ri.vNormal = RISE::Vector3( 0, 0, 1 );
	ri.vGeomNormal = RISE::Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( RISE::Vector3( 0, 0, 1 ) );
	ri.ptCoord = RISE::Point2( u, v );
	ri.ptCoord1 = ri.ptCoord;
	return ri;
}

RISE::Vector3 ProbeLight()
{
	return RISE::Vector3Ops::Normalize( RISE::Vector3( -0.3, 0.5, 0.8 ) );
}

double Respond( RISE::IJobPriv& job, const char* matName, const double u = 0.5, const double v = 0.5 )
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	if( !m || !m->GetBSDF() ) return -1.0;
	RISE::RayIntersectionGeometric ri = MakeProbe( u, v );
	return RISE::ColorMath::MaxValue( m->GetBSDF()->value( ProbeLight(), ri ) );
}

const CoatedMaterial* CoatedOf( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const CoatedMaterial*>( material );
}

const FabricMaterial* FabricOf( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const FabricMaterial*>( material );
}

//! A minimal, valid PBR-metallic-roughness fixture -- see
//! BlenderBridgeFabricTest.cpp's identical helper for the rationale.
//! Every coat/sheen/subsurface field stays at its memset-zero default
//! (NULL / 0.0, "no coat / no sheen" for the fields this file cares
//! about).
rise_blender_material PbrFixture( RISE::IJobPriv& job, const std::string& tag )
{
	static std::deque<std::string> nameStorage;
	auto keep = [&]( const std::string& s ) -> const char* {
		nameStorage.push_back( s );
		return nameStorage.back().c_str();
	};

	const std::string baseName  = tag + "_base";
	const std::string metalName = tag + "_metal";
	const std::string roughName = tag + "_rough";

	double baseColor[3] = { 0.6, 0.2, 0.2 };
	double metal[3]     = { 0.0, 0.0, 0.0 };
	double rough[3]     = { 0.4, 0.4, 0.4 };
	job.AddUniformColorPainter( baseName.c_str(), baseColor, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( metalName.c_str(), metal, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( roughName.c_str(), rough, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = keep( baseName );
	mat.metallic_painter_name = keep( metalName );
	mat.roughness_painter_name = keep( roughName );
	mat.emissive_scale = 1.0;
	return mat;
}

// ============================================================
//  1. The ABI itself
// ============================================================

void TestAbiVersionAndLayout()
{
	std::cout << "Test: ABI version 13 and append-only v13 coat/subsurface fields" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION,
		"rise_blender_api_version() reports the compiled-in constant" );

	Check( offsetof( rise_blender_material, coat_weight_texture_painter_name ) >
	       offsetof( rise_blender_material, sheen_roughness_texture_painter_name ),
		"material.coat_weight_texture_painter_name is appended after the last v12 field" );
	Check( offsetof( rise_blender_material, coat_weight ) >
	       offsetof( rise_blender_material, coat_weight_texture_painter_name ),
		"material.coat_weight follows coat_weight_texture_painter_name" );
	Check( offsetof( rise_blender_material, coat_tint_painter_name ) >
	       offsetof( rise_blender_material, coat_weight ),
		"material.coat_tint_painter_name follows coat_weight" );
	Check( offsetof( rise_blender_material, coat_roughness_texture_painter_name ) >
	       offsetof( rise_blender_material, coat_tint_painter_name ),
		"material.coat_roughness_texture_painter_name follows coat_tint_painter_name" );
	Check( offsetof( rise_blender_material, coat_roughness ) >
	       offsetof( rise_blender_material, coat_roughness_texture_painter_name ),
		"material.coat_roughness follows coat_roughness_texture_painter_name" );
	Check( offsetof( rise_blender_material, coat_ior ) >
	       offsetof( rise_blender_material, coat_roughness ),
		"material.coat_ior follows coat_roughness" );
	Check( offsetof( rise_blender_material, subsurface_absorption ) >
	       offsetof( rise_blender_material, coat_ior ),
		"material.subsurface_absorption follows coat_ior (subsurface fields trail coat fields)" );
}

// ============================================================
//  2. No coat -> no change
// ============================================================

void TestNoCoatIsUnaffected()
{
	std::cout << "Test: a PBR material with no coat fields is unaffected" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = PbrFixture( *job, "plain_coat" );
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "plain PBR material registered" );

	Check( CoatedOf( *job, "plain_coat" ) == 0, "a coat-less PBR material is NOT a CoatedMaterial" );
	Check( (*job).GetMaterials()->GetItem( "plain_coat::pbrbase" ) == 0,
		"no intermediate `::pbrbase` material is registered when there is no coat" );

	const double r = Respond( *job, "plain_coat" );
	Check( r > 0.0, "the plain material has a real, positive BRDF response" );
}

// ============================================================
//  3. Coat wraps a real CoatedMaterial around the real PBR base
// ============================================================

void TestCoatWrapsCoatedMaterial()
{
	std::cout << "Test: coat fields wrap the PBR base in a real CoatedMaterial" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = PbrFixture( *job, "coaty" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.1;
	mat.coat_ior = 1.5;

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "coaty material registered: " ) + err );

	Check( CoatedOf( *job, "coaty" ) != 0, "the final name IS a CoatedMaterial" );
	Check( CoatedOf( *job, "coaty::pbrbase" ) == 0, "the intermediate PBR base is NOT itself a CoatedMaterial" );
	Check( (*job).GetMaterials()->GetItem( "coaty::pbrbase" ) != 0, "the intermediate PBR base IS registered" );

	const double bare  = Respond( *job, "coaty::pbrbase" );
	const double coated = Respond( *job, "coaty" );
	Check( bare > 0.0 && coated > 0.0, "both the bare base and the coated wrap have a real response" );
	Check( std::fabs( coated - bare ) > 1.0e-6,
		"the coated-wrapped response differs from the bare PBR base's (the coat lobe is really composed in)" );
}

// ============================================================
//  4. Numeric coat roughness changes the response
// ============================================================

void TestNumericCoatRoughnessVaries()
{
	std::cout << "Test: coat_roughness (numeric) changes the BRDF response" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material lo = PbrFixture( *job, "coat_lo" );
	lo.coat_weight = 1.0;
	lo.coat_roughness = 0.02;
	lo.coat_ior = 1.5;

	rise_blender_material hi = PbrFixture( *job, "coat_hi" );
	hi.coat_weight = 1.0;
	hi.coat_roughness = 0.9;
	hi.coat_ior = 1.5;

	char err[256] = { 0 };
	Check( add_material( *job, lo, err, sizeof( err ) ), "low-roughness coat material registered" );
	Check( add_material( *job, hi, err, sizeof( err ) ), "high-roughness coat material registered" );

	const double rLo = Respond( *job, "coat_lo" );
	const double rHi = Respond( *job, "coat_hi" );
	Check( rLo > 0.0 && rHi > 0.0, "both roughness variants have a real response" );
	Check( std::fabs( rLo - rHi ) > 1.0e-6, "different coat_roughness values give different responses" );
}

// ============================================================
//  4b. MONEY (review P1 red-proof): the perceptual-roughness ->
//      GGX-alpha squaring must apply on the TEXTURE-driven
//      coat_roughness path exactly as it does on the numeric path --
//      pre-fix, `resolve_material_scalar_slot` bound the texture's
//      channel value UNSQUARED, so the same authored roughness value
//      read alpha=0.25 numerically but alpha=0.5 (2x) through a
//      texture.  Probes `CoatedBRDF::GetCoatRoughness()` directly --
//      the exact GGX alpha the coat lobe uses -- rather than inferring
//      it from a BSDF response.
// ============================================================

double CoatAlphaAt( RISE::IJobPriv& job, const char* matName, const double u, const double v )
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	const CoatedMaterial* coated = dynamic_cast<const CoatedMaterial*>( m );
	if( !coated ) return -1.0;
	RISE::RayIntersectionGeometric ri = MakeProbe( u, v );
	return coated->GetCoatRoughness().GetValuesAt( ri ).v[0];
}

void TestTextureDrivenCoatRoughnessSquaresLikeNumeric()
{
	std::cout << "Test: MONEY -- textured coat_roughness squares to a GGX alpha exactly like the numeric path" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	// A UNIFORM (spatially constant) grey texture standing in for a
	// flat Coat Roughness map, same authored perceptual value (0.5)
	// the numeric-only control uses.
	double greyHalf[3] = { 0.5, 0.5, 0.5 };
	(*job).AddUniformColorPainter( "coat_rough_uniform_half", greyHalf, "Rec709RGB_Linear" );

	rise_blender_material numOnly = PbrFixture( *job, "coat_rough_num_half" );
	numOnly.coat_weight = 1.0;
	numOnly.coat_ior = 1.5;
	numOnly.coat_roughness = 0.5;	// perceptual -- expect GGX alpha 0.25

	rise_blender_material texOnly = PbrFixture( *job, "coat_rough_tex_half" );
	texOnly.coat_weight = 1.0;
	texOnly.coat_ior = 1.5;
	texOnly.coat_roughness = 0.5;	// same numeric fallback -- must be IGNORED, the texture wins
	texOnly.coat_roughness_texture_painter_name = "coat_rough_uniform_half";

	char err[256] = { 0 };
	Check( add_material( *job, numOnly, err, sizeof( err ) ), "numeric-only coat_roughness=0.5 material registered" );
	Check( add_material( *job, texOnly, err, sizeof( err ) ), "textured coat_roughness=0.5 material registered" );

	const double numAlpha = CoatAlphaAt( *job, "coat_rough_num_half", 0.5, 0.5 );
	const double texAlpha = CoatAlphaAt( *job, "coat_rough_tex_half", 0.5, 0.5 );

	std::cout << "  numeric alpha=" << numAlpha << "  textured alpha=" << texAlpha << std::endl;

	Check( numAlpha >= 0.0 && texAlpha >= 0.0, "both materials are real CoatedMaterials with a readable coat roughness" );
	Check( std::fabs( numAlpha - 0.25 ) < 1.0e-6,
		"the numeric path squares perceptual 0.5 into GGX alpha 0.25" );
	Check( std::fabs( texAlpha - 0.25 ) < 1.0e-6,
		"MONEY: the TEXTURED path ALSO squares perceptual 0.5 into GGX alpha 0.25 -- "
		"pre-fix this read 0.5 (unsquared, 2x the numeric path's alpha for the same authored value)" );
	Check( std::fabs( numAlpha - texAlpha ) < 1.0e-9,
		"numeric and textured paths agree exactly for the same authored roughness value" );
}

// ============================================================
//  4c. A spatially varying coat_roughness texture squares PER TEXEL,
//      not just at one sampled point -- two UV regions with different
//      authored roughness must each read alpha = value^2 independently.
// ============================================================

void TestTextureDrivenCoatRoughnessSquaresPerTexel()
{
	std::cout << "Test: a spatially varying coat_roughness texture squares per-texel (alpha = value^2 at each region)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	// Two checker cells at different perceptual roughness values --
	// 0.2 and 0.8 -- so alpha should read 0.04 and 0.64 respectively.
	double cellA[3] = { 0.2, 0.2, 0.2 };
	double cellB[3] = { 0.8, 0.8, 0.8 };
	(*job).AddUniformColorPainter( "coat_rough_cell_a", cellA, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "coat_rough_cell_b", cellB, "Rec709RGB_Linear" );
	(*job).AddCheckerPainter( "coat_rough_tex_varying", 0.5, "coat_rough_cell_a", "coat_rough_cell_b" );

	rise_blender_material mat = PbrFixture( *job, "coat_rough_varying" );
	mat.coat_weight = 1.0;
	mat.coat_ior = 1.5;
	mat.coat_roughness = 0.5;	// fallback only -- overridden by the texture below
	mat.coat_roughness_texture_painter_name = "coat_rough_tex_varying";

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "spatially varying coat_roughness material registered: " ) + err );

	// Same u/v pair BlenderBridgeFabricTest.cpp's own texture group and
	// TestTextureDrivenCoatWeight above use (off the u==v diagonal).
	const double alphaA = CoatAlphaAt( *job, "coat_rough_varying", 0.1, 0.5 );
	const double alphaB = CoatAlphaAt( *job, "coat_rough_varying", 0.6, 0.5 );

	std::cout << "  cell A (roughness 0.2) alpha=" << alphaA
	          << "  cell B (roughness 0.8) alpha=" << alphaB << std::endl;

	Check( alphaA >= 0.0 && alphaB >= 0.0, "both probes read a real coat roughness" );
	Check( std::fabs( alphaA - 0.04 ) < 1.0e-6, "cell A (perceptual 0.2) squares to alpha 0.04" );
	Check( std::fabs( alphaB - 0.64 ) < 1.0e-6, "cell B (perceptual 0.8) squares to alpha 0.64" );
}

// ============================================================
//  5. Texture-driven coat weight (v13 exception)
// ============================================================

void TestTextureDrivenCoatWeight()
{
	std::cout << "Test: coat_weight_texture_painter_name varies coverage across UV" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double checkerA[3] = { 0.0, 0.0, 0.0 };	// -> no coat
	double checkerB[3] = { 1.0, 1.0, 1.0 };	// -> full coat
	(*job).AddUniformColorPainter( "coat_cell_a", checkerA, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "coat_cell_b", checkerB, "Rec709RGB_Linear" );
	(*job).AddCheckerPainter( "coat_weight_tex", 0.5, "coat_cell_a", "coat_cell_b" );

	rise_blender_material tex = PbrFixture( *job, "coat_tex" );
	tex.coat_weight = 0.5;	// fallback only -- overridden by the texture below
	tex.coat_roughness = 0.1;
	tex.coat_ior = 1.5;
	tex.coat_weight_texture_painter_name = "coat_weight_tex";

	rise_blender_material num = PbrFixture( *job, "coat_num" );
	num.coat_weight = 0.5;	// same numeric value, no texture
	num.coat_roughness = 0.1;
	num.coat_ior = 1.5;

	char err[256] = { 0 };
	Check( add_material( *job, tex, err, sizeof( err ) ), std::string( "textured-weight coat material registered: " ) + err );
	Check( add_material( *job, num, err, sizeof( err ) ), "numeric-weight coat material registered" );

	// Same u/v pair BlenderBridgeFabricTest.cpp's own texture group
	// uses (off the u==v diagonal, where a 0.5-size checker's parity
	// never flips).
	const double texA = Respond( *job, "coat_tex", 0.1, 0.5 );
	const double texB = Respond( *job, "coat_tex", 0.6, 0.5 );
	const double numA = Respond( *job, "coat_num", 0.1, 0.5 );
	const double numB = Respond( *job, "coat_num", 0.6, 0.5 );

	Check( texA > 0.0 && texB > 0.0 && numA > 0.0 && numB > 0.0, "all four probes have a real response" );
	Check( std::fabs( texA - texB ) > 1.0e-6,
		"the texture-driven coat material's response VARIES across UV (the weight map is really consulted)" );
	Check( std::fabs( numA - numB ) < 1.0e-9,
		"the numeric-only twin does NOT vary across UV (control: same material, same response everywhere)" );
}

// ============================================================
//  6. Coat + emission keep BOTH
// ============================================================

void TestCoatWithEmissionKeepsBoth()
{
	std::cout << "Test: Emission Strength + Coat Weight on one material keep BOTH" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double emitColor[3] = { 2.0, 1.5, 0.5 };
	(*job).AddUniformColorPainter( "emit_color_coat", emitColor, "Rec709RGB_Linear" );

	rise_blender_material mat = PbrFixture( *job, "coaty_emit" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.1;
	mat.coat_ior = 1.5;
	mat.emission_painter_name = "emit_color_coat";
	mat.emissive_scale = 2.0;

	char err[256] = { 0 };
	// MONEY: mirrors DL-18's own P1 -- AddCoatedMaterial refuses an
	// emissive substrate exactly like AddFabricMaterial does
	// (CoatedMaterial::IsSupportedSubstrate); pre-fix (no coat-wrap
	// branch at all) this path did not exist, so this exercises the
	// same emission-before-wrap ordering the sheen branch established.
	Check( add_material( *job, mat, err, sizeof( err ) ),
		std::string( "MONEY: coat+emission material registered: " ) + err );

	RISE::IMaterial* finalMat = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "coaty_emit" ) : 0;
	Check( finalMat != 0, "the final material is registered" );
	if( finalMat ) {
		Check( finalMat->GetEmitter() != 0,
			"MONEY: the final material has a real emitter -- emission was NOT dropped" );
		Check( dynamic_cast<LambertianLuminaireMaterial*>( finalMat ) != 0,
			"the final material is a LambertianLuminaireMaterial (the outer emissive wrapper)" );
		Check( dynamic_cast<CoatedMaterial*>( finalMat ) == 0,
			"the final material is NOT itself a CoatedMaterial -- that lives one layer down" );
	}

	Check( CoatedOf( *job, "coaty_emit::coatbase" ) != 0,
		"the coated layer is registered under the `::coatbase` intermediate name" );
	RISE::IMaterial* coatBase = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "coaty_emit::coatbase" ) : 0;
	Check( coatBase != 0 && coatBase->GetEmitter() == 0,
		"the coated layer itself carries NO emitter -- it's a legal coated_material result" );

	RISE::IMaterial* pbrBase = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "coaty_emit::pbrbase" ) : 0;
	Check( pbrBase != 0, "the intermediate PBR base is registered" );
	Check( pbrBase != 0 && pbrBase->GetEmitter() == 0,
		"MONEY: the PBR base does NOT carry the emitter -- it stays a legal coated_material substrate" );

	const double bare = Respond( *job, "coaty_emit::pbrbase" );
	const double coatResponse = Respond( *job, "coaty_emit::coatbase" );
	Check( bare > 0.0 && coatResponse > 0.0, "both the bare base and the coated wrap have a real response" );
	Check( std::fabs( coatResponse - bare ) > 1.0e-6,
		"the coated-wrapped response still differs from the bare PBR base's -- the coat is really "
		"composed in even with emission also set" );
}

// ============================================================
//  7. Coat + sheen: coat now composes OVER the fabric (sheen) result
//     (DL-23 follow-up -- CoatedMaterial::IsSupportedSubstrate accepts
//     a FabricMaterial since 2026-09-14; the Blender bridge's own
//     layering decision, previously "sheen wins, coat skipped", is
//     updated to match glTF's identical base -> sheen -> clearcoat
//     order -- see GLTFSheenImportTest.cpp's
//     TestClearcoatSheenComposesCoatOverFabric for the C++-importer twin
//     of this test).
// ============================================================

void TestCoatComposesOverSheen()
{
	std::cout << "Test: Coat Weight + Sheen together compose coat OVER fabric (updated layering)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white_vs_coat", sheenColor, "Rec709RGB_Linear" );

	rise_blender_material both = PbrFixture( *job, "coat_and_sheen" );
	both.coat_weight = 1.0;
	both.coat_roughness = 0.1;
	both.coat_ior = 1.5;
	both.sheen_color_painter_name = "sheen_white_vs_coat";
	both.sheen_roughness = 0.3;

	rise_blender_material sheenOnly = PbrFixture( *job, "sheen_only_ctrl" );
	sheenOnly.sheen_color_painter_name = "sheen_white_vs_coat";
	sheenOnly.sheen_roughness = 0.3;

	char err[256] = { 0 };
	Check( add_material( *job, both, err, sizeof( err ) ), std::string( "coat+sheen material registered: " ) + err );
	Check( add_material( *job, sheenOnly, err, sizeof( err ) ), "sheen-only control registered" );

	Check( CoatedOf( *job, "coat_and_sheen" ) != 0,
		"A MONEY: the final name IS a CoatedMaterial -- the coat now composes over the sheen "
		"result instead of being skipped" );
	Check( FabricOf( *job, "coat_and_sheen" ) == 0,
		"the final name is NOT itself a FabricMaterial -- that lives one layer down, under the "
		"coat" );

	const CoatedMaterial* coated = CoatedOf( *job, "coat_and_sheen" );
	const FabricMaterial* fabricUnderCoat = coated
		? dynamic_cast<const FabricMaterial*>( &coated->GetBase() ) : 0;
	Check( fabricUnderCoat != 0,
		"B MONEY: the coated material's `base` is a `FabricMaterial` -- the coat wraps the "
		"sheen layer's OWN result" );

	Check( FabricOf( *job, "coat_and_sheen::sheenbase_undercoat" ) != 0,
		"the fabric (sheen) layer is registered under the `::sheenbase_undercoat` intermediate "
		"name and IS a live FabricMaterial" );

	const double bothResponse = Respond( *job, "coat_and_sheen" );
	const double sheenOnlyResponse = Respond( *job, "sheen_only_ctrl" );
	Check( bothResponse > 0.0 && sheenOnlyResponse > 0.0, "both materials have a real response" );
	Check( std::fabs( bothResponse - sheenOnlyResponse ) > 1.0e-6,
		"C MONEY: the coat+sheen material's response DIFFERS from the sheen-only control's -- "
		"the coat lobe genuinely contributes now that it composes over sheen instead of being "
		"dropped (both " + std::to_string( bothResponse ) + " vs sheen-only " +
		std::to_string( sheenOnlyResponse ) + ")" );
}

// ============================================================
//  7b. Self-review addition (implementation-review-loop's "did you test
//      the triple combination" lens): Coat + Sheen + Emission all on
//      ONE material.  Each pairwise combination is covered elsewhere
//      (TestCoatComposesOverSheen for coat+sheen, TestCoatWithEmission-
//      KeepsBoth for coat+emission) but never all three at once.
// ============================================================

void TestCoatSheenEmissionTripleCombination()
{
	std::cout << "Test: Coat + Sheen + Emission all on one material" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white_triple", sheenColor, "Rec709RGB_Linear" );
	double emitColor[3] = { 2.0, 1.0, 0.5 };
	(*job).AddUniformColorPainter( "emit_color_triple", emitColor, "Rec709RGB_Linear" );

	rise_blender_material mat = PbrFixture( *job, "coat_sheen_emit" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.1;
	mat.coat_ior = 1.5;
	mat.sheen_color_painter_name = "sheen_white_triple";
	mat.sheen_roughness = 0.3;
	mat.emission_painter_name = "emit_color_triple";
	mat.emissive_scale = 2.0;

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ),
		std::string( "MONEY: coat+sheen+emission material registered: " ) + err );

	RISE::IMaterial* finalMat = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "coat_sheen_emit" ) : 0;
	Check( finalMat != 0, "the final material is registered" );
	if( finalMat ) {
		Check( finalMat->GetEmitter() != 0,
			"MONEY: the final material has a real emitter -- emission was NOT dropped even with "
			"coat and sheen both also present" );
		Check( dynamic_cast<LambertianLuminaireMaterial*>( finalMat ) != 0,
			"the final material is a LambertianLuminaireMaterial (the outer emissive wrapper)" );
		Check( dynamic_cast<CoatedMaterial*>( finalMat ) == 0,
			"the final material is NOT itself a CoatedMaterial -- that lives one layer down" );
	}

	const CoatedMaterial* coated = CoatedOf( *job, "coat_sheen_emit::coatoversheenbase" );
	Check( coated != 0,
		"MONEY: the coat layer is registered under the `::coatoversheenbase` intermediate name "
		"and IS a live CoatedMaterial, even with sheen also present" );

	const FabricMaterial* fabric = coated ? dynamic_cast<const FabricMaterial*>( &coated->GetBase() ) : 0;
	Check( fabric != 0,
		"MONEY: the coated material's base is a FabricMaterial -- the coat wraps the sheen "
		"result, not the bare PBR base, even with emission also present" );

	Check( FabricOf( *job, "coat_sheen_emit::sheenbase_undercoat" ) != 0,
		"the fabric (sheen) layer is registered under the `::sheenbase_undercoat` intermediate "
		"name and IS a live FabricMaterial" );

	if( coated ) {
		Check( coated->GetEmitter() == 0,
			"the coat layer itself carries no emitter -- a legal coated_material result" );
	}
	if( fabric ) {
		Check( fabric->GetEmitter() == 0,
			"the fabric (sheen) layer itself carries no emitter either" );
	}

	const double response = Respond( *job, "coat_sheen_emit::coatoversheenbase" );
	Check( response > 0.0, "the coat-over-sheen layer has a real response" );
}

// ============================================================
//  8. An unresolvable coat_tint_painter_name is a fatal failure
// ============================================================

void TestDanglingCoatTintIsFatal()
{
	std::cout << "Test: an unresolvable coat_tint_painter_name fails the material" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = PbrFixture( *job, "dangling_coat_tint" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.1;
	mat.coat_ior = 1.5;
	mat.coat_tint_painter_name = "no_such_painter_at_all";

	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "a dangling coat_tint_painter_name fails add_material" );
	Check( err[0] != '\0', "a fatal failure names the reason in error_message" );
	Check( (*job).GetMaterials()->GetItem( "dangling_coat_tint" ) == 0,
		"nothing is left registered under the final name after the failure" );
}

// ============================================================
//  9. Specular color tint forwarding (DL-151): NULL keeps F0 flat
//     (untinted), while a red `specular_color_painter_name` tints
//     dielectric F0 and dramatically skews the R/G peak ratio.
// ============================================================

void TestSpecularColorTintForwarding()
{
	std::cout << "Test: specular_color_painter_name NULL vs red tint forwarding (DL-151)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double greyBase[3]  = { 0.5, 0.5, 0.5 };
	double zeroMetal[3] = { 0.0, 0.0, 0.0 };
	double lowRough[3]  = { 0.05, 0.05, 0.05 };
	double redTint[3]   = { 1.0, 0.0, 0.0 };
	(*job).AddUniformColorPainter( "spec_grey_base", greyBase, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "spec_zero_metal", zeroMetal, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "spec_low_rough", lowRough, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "spec_tint_red", redTint, "Rec709RGB_Linear" );

	auto makeSpecMat = []( const char* name, const char* specTintPainter ) {
		rise_blender_material mat;
		std::memset( &mat, 0, sizeof( mat ) );
		mat.name = name;
		mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
		mat.double_sided = 1;
		mat.base_color_painter_name = "spec_grey_base";
		mat.metallic_painter_name = "spec_zero_metal";
		mat.roughness_painter_name = "spec_low_rough";
		mat.specular_color_painter_name = specTintPainter;
		mat.emissive_scale = 1.0;
		return mat;
	};

	char err[256] = { 0 };
	const rise_blender_material untinted = makeSpecMat( "spec_untinted", 0 );
	const rise_blender_material tinted   = makeSpecMat( "spec_tinted", "spec_tint_red" );
	Check( add_material( *job, untinted, err, sizeof( err ) ),
		std::string( "untinted PBR material registered: " ) + err );
	Check( add_material( *job, tinted, err, sizeof( err ) ),
		std::string( "red-tinted PBR material registered: " ) + err );

	const double th = 40.0 * 3.14159265358979323846 / 180.0;
	const RISE::Vector3 mirrorPeak( std::sin( th ), 0.0, std::cos( th ) );
	const RISE::RayIntersectionGeometric ri = MakeProbe( 0.5, 0.5 );

	auto evalPel = [&]( const char* name ) -> RISE::RISEPel {
		RISE::IMaterial* m = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( name ) : 0;
		if( !m || !m->GetBSDF() ) return RISE::RISEPel( -1.0, -1.0, -1.0 );
		return m->GetBSDF()->value( mirrorPeak, ri );
	};

	const RISE::RISEPel untintedPel = evalPel( "spec_untinted" );
	const RISE::RISEPel tintedPel   = evalPel( "spec_tinted" );
	Check( untintedPel.r > 0.0 && untintedPel.g > 0.0 && untintedPel.b > 0.0,
		"untinted material has positive RGB response at mirror peak" );
	Check( tintedPel.r > 0.0 && tintedPel.g > 0.0 && tintedPel.b > 0.0,
		"red-tinted material has positive RGB response at mirror peak" );

	const double untintedRG = untintedPel.r / untintedPel.g;
	const double untintedRB = untintedPel.r / untintedPel.b;
	const double tintedRG   = tintedPel.r / tintedPel.g;
	std::cout << "  untinted R/G=" << untintedRG << " R/B=" << untintedRB
	          << "  tinted R/G=" << tintedRG << std::endl;

	Check( std::fabs( untintedRG - 1.0 ) < 0.02 && std::fabs( untintedRB - 1.0 ) < 0.02,
		"NULL specular_color_painter_name keeps flat untinted F0 (R/G and R/B near 1)" );
	Check( tintedRG > untintedRG * 3.0,
		"red specular_color_painter_name skews mirror-peak R/G ratio >= 3x untinted control" );
	Check( std::fabs( tintedPel.g - tintedPel.b ) < 0.02 * std::max( tintedPel.g, 1.0e-6 ),
		"red-tinted G and B channels agree (both see F0=0)" );
	Check( tintedPel.g < untintedPel.g,
		"red-tinted G channel is lower than untinted G channel" );

	const rise_blender_material dangling = makeSpecMat( "spec_dangling", "no_such_spec_tint_painter" );
	err[0] = '\0';
	const bool danglingReg = add_material( *job, dangling, err, sizeof( err ) );
	Check( !danglingReg && err[0] != '\0' && (*job).GetMaterials()->GetItem( "spec_dangling" ) == 0,
		"dangling specular_color_painter_name fails cleanly without leaving material registered" );
}

} // namespace

int Run()
{
	std::cout << "=== Blender bridge coat test (DL-186) ===" << std::endl;

	TestAbiVersionAndLayout();
	TestNoCoatIsUnaffected();
	TestCoatWrapsCoatedMaterial();
	TestNumericCoatRoughnessVaries();
	TestTextureDrivenCoatRoughnessSquaresLikeNumeric();
	TestTextureDrivenCoatRoughnessSquaresPerTexel();
	TestTextureDrivenCoatWeight();
	TestCoatWithEmissionKeepsBoth();
	TestCoatComposesOverSheen();
	TestCoatSheenEmissionTripleCombination();
	TestDanglingCoatTintIsFatal();
	TestSpecularColorTintForwarding();

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;

	if( g_failures == 0 ) {
		std::cout << "BlenderBridgeCoatTest: PASSED" << std::endl;
		return 0;
	}

	std::cout << "BlenderBridgeCoatTest: FAILED" << std::endl;
	return 1;
}

} // namespace Suite_BlenderBridgeCoatTest

// ============================================================================
//  Sub-suite: BlenderBridgeCoatNormalTest (from BlenderBridgeCoatNormalTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeCoatNormalTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeCoatNormalTest.cpp - Contract test for DL-192's Coat
//    Normal half: `rise_blender_material`'s ABI v14
//    `coat_normal_painter_name` / `coat_normal_scale` fields and the
//    engine-level `CoatedBRDF`/`CoatedSPF` per-lobe frame perturbation
//    they drive (docs/DEBT_LEDGER.md; docs/BLENDER_MATERIAL_-
//    TRANSLATION.md "Coat Normal").
//
//  WHY THIS TEST INCLUDES A .cpp.  Same reasoning as
//  BlenderBridgeCoatTest.cpp's own banner: the bridge's translation
//  functions live in an anonymous namespace inside a standalone
//  shared library, so the only way to exercise the REAL, SHIPPING
//  `add_material` / `add_pbr_metallic_roughness_material` is to
//  compile the bridge .cpp into this test's own translation unit.
//
//  RED-PROOF HISTORY: against a pre-DL-192 `rise_blender_bridge.h` /
//  `.cpp` (no `coat_normal_*` fields at all), this file fails to
//  COMPILE ("no member named 'coat_normal_painter_name' in
//  'rise_blender_material'").  A SECOND, independent red state is
//  checked by `TestCoatNormalMovesSpecularPeak`'s own isolated-revert
//  recipe (see that function's comment): a build where the ABI exists
//  and threads through to `CoatedBRDF`'s constructor, but
//  `value()`/`valueNM()` still evaluate the coat lobe against the
//  UNPERTURBED substrate frame (the DL-100 frame-trap pattern this
//  closure's own doc explicitly calls out) -- that state compiles
//  fine and is WRONG, which is exactly the gap a pure ABI/compile
//  check cannot catch.
//
//  GEOMETRY.  The probe's `ri.onb` is built via `CreateFromW(0,0,1)`
//  on a hit with no coherent tangent, which resolves DETERMINISTICALLY
//  to U=(-1,0,0), V=(0,-1,0), W=(0,0,1) (OrthonormalBasis3D.cpp's own
//  canonical-axis construction for that exact W) -- so a tangent-space
//  coat-normal encoding of (nx, ny) decodes, in WORLD space, to
//  (-nx, -ny, nz).  This test picks (nx, ny) so the world-space tilt
//  lands along +X by a chosen angle, entirely independently of
//  CoatedBRDF's own implementation (the expected mirror directions
//  are computed here via the ordinary reflection formula, not by
//  calling into the code under test).
//
//////////////////////////////////////////////////////////////////////



// The unit under test.  See the banner for why this is a .cpp include.


using RISE::Implementation::CoatedMaterial;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

//! A flat-normal probe (no coherent tangent, matching
//! BlenderBridgeCoatTest.cpp's own MakeProbe) whose view direction is
//! `viewDir` (`ri.ray.Dir() = -viewDir`) and whose light direction is
//! `lightDir`.
RISE::RayIntersectionGeometric MakeProbe( const RISE::Vector3& viewDir, const double u = 0.5, const double v = 0.5 )
{
	RISE::Ray inRay( RISE::Point3( 0, 0, 1.0 ), RISE::Vector3Ops::Normalize( viewDir ) * -1.0 );
	RISE::RasterizerState rs = { 0, 0 };
	RISE::RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = RISE::Point3( 0, 0, 0 );
	ri.vNormal = RISE::Vector3( 0, 0, 1 );
	ri.vGeomNormal = RISE::Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( RISE::Vector3( 0, 0, 1 ) );
	ri.ptCoord = RISE::Point2( u, v );
	ri.ptCoord1 = ri.ptCoord;
	return ri;
}

//! Perfect-mirror reflection of `v` about unit normal `n`.
RISE::Vector3 Reflect( const RISE::Vector3& v, const RISE::Vector3& n )
{
	using namespace RISE;
	return Vector3Ops::Normalize( n * ( 2.0 * Vector3Ops::Dot( n, v ) ) - v );
}

double RespondAt(
	RISE::IJobPriv& job,
	const char* matName,
	const RISE::Vector3& viewDir,
	const RISE::Vector3& lightDir
	)
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	if( !m || !m->GetBSDF() ) return -1.0;
	RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
	return RISE::ColorMath::MaxValue( m->GetBSDF()->value( lightDir, ri ) );
}

double PdfAt(
	RISE::IJobPriv& job,
	const char* matName,
	const RISE::Vector3& viewDir,
	const RISE::Vector3& lightDir
	)
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	if( !m || !m->GetSPF() ) return -1.0;
	RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
	RISE::IORStack iorStack( 1.0 );
	return m->GetSPF()->Pdf( ri, lightDir, iorStack );
}

const CoatedMaterial* CoatedOfCheck( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const CoatedMaterial*>( material );
}

//! A minimal, valid PBR-metallic-roughness fixture -- see
//! BlenderBridgeCoatTest.cpp's identical helper for the rationale.
rise_blender_material PbrFixture( RISE::IJobPriv& job, const std::string& tag )
{
	static std::deque<std::string> nameStorage;
	auto keep = [&]( const std::string& s ) -> const char* {
		nameStorage.push_back( s );
		return nameStorage.back().c_str();
	};

	const std::string baseName  = tag + "_base";
	const std::string metalName = tag + "_metal";
	const std::string roughName = tag + "_rough";

	double baseColor[3] = { 0.6, 0.2, 0.2 };
	double metal[3]     = { 0.0, 0.0, 0.0 };
	double rough[3]     = { 0.4, 0.4, 0.4 };
	job.AddUniformColorPainter( baseName.c_str(), baseColor, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( metalName.c_str(), metal, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( roughName.c_str(), rough, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = keep( baseName );
	mat.metallic_painter_name = keep( metalName );
	mat.roughness_painter_name = keep( roughName );
	mat.emissive_scale = 1.0;
	return mat;
}

}	// namespace

// ============================================================
//  1. The ABI itself
// ============================================================

void TestAbiVersionAndCoatNormalFields()
{
	std::cout << "Test: ABI version 16 and preserved append-only v14 coat-normal fields" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION,
		"rise_blender_api_version() reports the compiled-in constant" );

	Check( offsetof( rise_blender_material, coat_normal_painter_name ) >
	       offsetof( rise_blender_material, subsurface_roughness ),
		"material.coat_normal_painter_name is appended after the last v13 field" );
	Check( offsetof( rise_blender_material, coat_normal_scale ) >
	       offsetof( rise_blender_material, coat_normal_painter_name ),
		"material.coat_normal_scale follows coat_normal_painter_name" );
}

// ============================================================
//  2. No coat normal -> unaffected (bit-identical to pre-v14)
// ============================================================

void TestNoCoatNormalUnaffected()
{
	std::cout << "Test: coat_weight with no coat_normal is unaffected by the new field" << std::endl;

	JobHolder job;
	char err[256];

	rise_blender_material mat = PbrFixture( *job, "no_coat_normal" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.08;
	mat.coat_ior = 1.5;
	// coat_normal_painter_name left NULL (memset-zero default).

	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "material registered: " ) + err );
	Check( CoatedOfCheck( *job, "no_coat_normal" ), "a real CoatedMaterial was built" );
}

// ============================================================
//  3. THE MONEY TEST -- a tilted coat normal moves the coat's own
//     specular peak while the substrate's diffuse response is
//     unaffected.
// ============================================================

void TestCoatNormalMovesSpecularPeak()
{
	std::cout << "Test: a coat_normal tilt moves the coat lobe's specular peak by the closed-form reflected angle" << std::endl;

	JobHolder job;
	char err[256];

	// View direction: mostly straight up, tilted slightly in +X so the
	// flat-normal and tilted-normal mirror directions are genuinely
	// distinct (a head-on view would make both degenerate to the same
	// retroreflection direction).
	const RISE::Vector3 viewDir = RISE::Vector3Ops::Normalize( RISE::Vector3( 0.25, 0.0, 1.0 ) );
	const RISE::Vector3 flatNormal = RISE::Vector3( 0, 0, 1 );

	// Desired WORLD-space coat-normal tilt: 20 degrees off flatNormal,
	// in the +X direction (the same plane as the view tilt, so the
	// mirror directions separate cleanly).
	const double tiltRad = 20.0 * 3.14159265358979323846 / 180.0;
	const RISE::Vector3 worldTilt = RISE::Vector3Ops::Normalize(
		RISE::Vector3( std::sin( tiltRad ), 0.0, std::cos( tiltRad ) ) );

	// Invert MakeProbe's onb (U=(-1,0,0), V=(0,-1,0), W=(0,0,1) for
	// CreateFromW(0,0,1) on a hit with no coherent tangent -- see this
	// file's banner) to find the TANGENT-SPACE (nx, ny) that decodes to
	// `worldTilt`: perturbed = U*nx + V*ny + W*nz = (-nx, -ny, nz).
	const double tangentNx = -worldTilt.x;
	const double tangentNy = -worldTilt.y;
	const double colorR = ( tangentNx + 1.0 ) / 2.0;
	const double colorG = ( tangentNy + 1.0 ) / 2.0;

	double coatNormalColor[3] = { colorR, colorG, 1.0 };
	// Rec709RGB_Linear: verbatim store, no gamma decode and no colour-
	// matrix conversion -- the SAME requirement NormalMap.h states for
	// its own tangent-space-encoded painters.
	Check( (*job).AddUniformColorPainter( "coatnormal_tex", coatNormalColor, "Rec709RGB_Linear" ),
		"coat-normal stand-in painter registered" );

	rise_blender_material flatMat = PbrFixture( *job, "coat_flat" );
	flatMat.coat_weight = 1.0;
	flatMat.coat_roughness = 0.08;
	flatMat.coat_ior = 1.5;

	rise_blender_material tiltedMat = PbrFixture( *job, "coat_tilted" );
	tiltedMat.coat_weight = 1.0;
	tiltedMat.coat_roughness = 0.08;
	tiltedMat.coat_ior = 1.5;
	tiltedMat.coat_normal_painter_name = "coatnormal_tex";
	tiltedMat.coat_normal_scale = 1.0;

	Check( add_material( *job, flatMat, err, sizeof( err ) ), std::string( "flat material registered: " ) + err );
	Check( add_material( *job, tiltedMat, err, sizeof( err ) ), std::string( "tilted material registered: " ) + err );

	const RISE::Vector3 lFlat   = Reflect( viewDir, flatNormal );
	const RISE::Vector3 lTilted = Reflect( viewDir, worldTilt );

	const double respFlatAtFlat     = RespondAt( *job, "coat_flat",   viewDir, lFlat );
	const double respFlatAtTilted   = RespondAt( *job, "coat_flat",   viewDir, lTilted );
	const double respTiltedAtFlat   = RespondAt( *job, "coat_tilted", viewDir, lFlat );
	const double respTiltedAtTilted = RespondAt( *job, "coat_tilted", viewDir, lTilted );

	std::cout << "  flat material:   value(lFlat)=" << respFlatAtFlat
	          << "  value(lTilted)=" << respFlatAtTilted << std::endl;
	std::cout << "  tilted material: value(lFlat)=" << respTiltedAtFlat
	          << "  value(lTilted)=" << respTiltedAtTilted << std::endl;

	Check( respFlatAtFlat > respFlatAtTilted,
		"no coat_normal: the specular peak stays at the FLAT mirror direction" );
	Check( respTiltedAtTilted > respTiltedAtFlat,
		"coat_normal tilted 20deg: the specular peak MOVED to the tilted mirror direction" );
	// The magnitude, not just the ordering: at this roughness the peak
	// should clearly dominate its counterpart, not win by noise.
	Check( respTiltedAtTilted > respTiltedAtFlat * 1.5,
		"the moved peak is not merely a marginal win (a real perturbation, not numerical noise)" );

	// The SUBSTRATE's own diffuse response, isolated by sampling well
	// away from either specular peak (near-grazing light on the +Y
	// side, orthogonal to the tilt plane, where the narrow coat lobe
	// contributes ~0 in EITHER material), must be UNCHANGED between
	// the two materials -- only the COAT lobe may move.
	const RISE::Vector3 offAxisLight = RISE::Vector3Ops::Normalize( RISE::Vector3( 0.0, 0.9, 0.3 ) );
	const double diffuseFlat   = RespondAt( *job, "coat_flat",   viewDir, offAxisLight );
	const double diffuseTilted = RespondAt( *job, "coat_tilted", viewDir, offAxisLight );
	Check( diffuseFlat > 0 && diffuseTilted > 0, "both materials still have a real diffuse response off-axis" );
	Check( std::fabs( diffuseFlat - diffuseTilted ) < diffuseFlat * 0.05,
		"the substrate's diffuse response is unchanged by the coat-lobe-only normal perturbation" );

	// DL-100's frame trap, applied to sampling: the SPF's own Pdf must
	// agree with value() on where the density lives -- Pdf at the
	// tilted mirror direction must be higher for the tilted material
	// than for the flat one (same "one function" consistency
	// ResolveCoatFrame's contract requires of value/Scatter/Pdf).
	const double pdfFlatAtTilted   = PdfAt( *job, "coat_flat",   viewDir, lTilted );
	const double pdfTiltedAtTilted = PdfAt( *job, "coat_tilted", viewDir, lTilted );
	Check( pdfTiltedAtTilted > pdfFlatAtTilted,
		"CoatedSPF::Pdf agrees with value(): higher density at the tilted mirror direction "
		"for the coat_normal material than for the flat one (DL-100 frame-trap consistency)" );
}

//! DL-302: an independently authored Coat Normal must tilt the coat lobe
//! from the ORIGINAL frame, not compose with a base NormalMap modifier
//! that already tilted the shading frame.  The base map here is the real
//! production NormalMap::Modify run on the probe record (30 degrees
//! toward +Y, orthogonal to the coat tilt plane); the coat's own tilt is
//! 20 degrees toward +X.  The coat peak must sit at the coat-map-alone
//! mirror direction; the composed direction (reflection about
//! tilt_coat applied on top of the base-tilted frame) must NOT.
void TestCoatNormalIndependentOfBaseNormalMap()
{
	std::cout << "Test: coat normal decodes from the original frame, not the base-normal-map-tilted one (DL-302)" << std::endl;

	JobHolder job;
	char err[256];

	const RISE::Vector3 viewDir = RISE::Vector3Ops::Normalize( RISE::Vector3( 0.25, 0.0, 1.0 ) );
	const double pi = 3.14159265358979323846;
	const double coatTilt = 20.0 * pi / 180.0;
	const double baseTilt = 30.0 * pi / 180.0;
	const RISE::Vector3 coatWorld( std::sin( coatTilt ), 0.0, std::cos( coatTilt ) );

	// MakeProbe's frame is U=(-1,0,0), V=(0,-1,0), W=(0,0,1): world = (-nx,-ny,nz).
	double coatColor[3] = { ( -coatWorld.x + 1.0 ) / 2.0, ( -coatWorld.y + 1.0 ) / 2.0, 1.0 };
	// Base map tilts the shading normal toward world +Y by baseTilt: ny = -sin.
	double baseColor[3] = { 0.5, ( -std::sin( baseTilt ) + 1.0 ) / 2.0, 1.0 };
	Check( (*job).AddUniformColorPainter( "dl302_coat_tex", coatColor, "Rec709RGB_Linear" ), "coat map painter" );
	Check( (*job).AddUniformColorPainter( "dl302_base_tex", baseColor, "Rec709RGB_Linear" ), "base map painter" );

	rise_blender_material mat = PbrFixture( *job, "dl302" );
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.08;
	mat.coat_ior = 1.5;
	mat.coat_normal_painter_name = "dl302_coat_tex";
	mat.coat_normal_scale = 1.0;
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "material registered: " ) + err );

	RISE::IMaterial* m = (*job).GetMaterials()->GetItem( "dl302" );
	const RISE::IPainter* basePainter = (*job).GetPainters()->GetItem( "dl302_base_tex" );
	Check( m && m->GetBSDF() && basePainter, "material and base painter resolve" );
	if( !m || !m->GetBSDF() || !basePainter ) return;

	RISE::IRayIntersectionModifier* pNmap = 0;
	Check( RISE::RISE_API_CreateNormalMapModifier( &pNmap, *basePainter, 1.0 ) && pNmap, "NormalMap modifier created" );
	if( !pNmap ) return;
	RISE::IRayIntersectionModifier& nmap = *pNmap;

	auto resp = [&]( const bool withBaseMap, const RISE::Vector3& l ) {
		RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
		if( withBaseMap ) nmap.Modify( ri );
		return RISE::ColorMath::MaxValue( m->GetBSDF()->value( l, ri ) );
	};

	// Sanity: the base map really tilted the frame.
	{
		RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
		nmap.Modify( ri );
		Check( ri.vNormal.y > 0.4, "base NormalMap tilted the shading normal toward +Y" );
		Check( ri.bHasCoatDecodeOnb, "pre-modifier frame was recorded" );
	}

	// Composed (pre-fix) coat normal: coat tilt applied about the
	// base-tilted frame, decoded with its (rebuilt) axes.
	RISE::RayIntersectionGeometric riMod = MakeProbe( viewDir );
	nmap.Modify( riMod );
	const RISE::Vector3 composedN = RISE::Vector3Ops::Normalize(
		riMod.onb.u() * ( -coatWorld.x ) + riMod.onb.v() * ( -coatWorld.y ) + riMod.onb.w() * coatWorld.z );

	const RISE::Vector3 lAlone    = Reflect( viewDir, coatWorld );
	const RISE::Vector3 lComposed = Reflect( viewDir, composedN );
	Check( RISE::Vector3Ops::Dot( lAlone, lComposed ) < 0.97, "composed and independent mirror directions are genuinely distinct" );

	const double aloneAtAlone   = resp( false, lAlone );
	const double baseAtAlone    = resp( true,  lAlone );
	const double baseAtComposed = resp( true,  lComposed );
	std::cout << "  coat alone @alone=" << aloneAtAlone << "  with base map @alone=" << baseAtAlone
	          << "  @composed=" << baseAtComposed << std::endl;
	Check( baseAtAlone > baseAtComposed * 1.5,
		"with a base normal map, the coat peak stays at the coat-map-alone mirror direction (not the composed one)" );
	Check( baseAtAlone > aloneAtAlone * 0.8 && baseAtAlone < aloneAtAlone * 1.25,
		"the coat peak magnitude with the base map matches the coat-alone peak" );
	pNmap->release();
}

//! Stage-B normal-map colour-space regression (Roadmap 0.1.1):
//! Post-Stage-B (`RISEPel = Rec709RGBPel`), `eColorSpace_ROMMRGB_Linear` (2)
//! applies a Bradford + ProPhoto->Rec.709 matrix that warps RGB-encoded
//! tangent normals (where B ~ 1.0 in ProPhoto pulls R/G strongly negative in
//! Rec.709).  Both `RISE_BLENDER_COLOR_LINEAR` (0, current `exporter.py`)
//! and the deprecated v4 `RISE_BLENDER_COLOR_ROMM_LINEAR` alias (2) must
//! register normal-map PNG and uniform painters as `Rec709RGB_Linear` (0) so
//! `add_modifier(RISE_BLENDER_MODIFIER_NORMAL_MAP)` and `coat_normal` decode
//! the exact closed-form normal vector, and `exporter.py` must emit
//! `COLOR_SPACE_LINEAR` at all normal-map sites.
void TestNormalMapColorSpacePassthrough()
{
	std::cout << "Test: Blender bridge PNG normal-map colour-space passthrough (Rec709RGB_Linear, no ROMM warp)" << std::endl;

	// Pick exact 8-bpc integer/255 encoded channels so an 8-bpc PNG
	// round-trips with zero quantization error under Rec709RGB_Linear.
	const double encR = 80.0  / 255.0;	// nx = -0.372549
	const double encG = 105.0 / 255.0;	// ny = -0.176471
	const double encB = 244.0 / 255.0;	// ~0.9569 (NormalMap reconstructs nz from sqrt(1 - nx^2 - ny^2))
	const double nx = 2.0 * encR - 1.0;
	const double ny = 2.0 * encG - 1.0;
	const double nz = std::sqrt( 1.0 - nx * nx - ny * ny );
	// MakeProbe's CreateFromW(0,0,1) gives U=(-1,0,0), V=(0,-1,0), W=(0,0,1),
	// so world = U*nx + V*ny + W*nz = (-nx, -ny, nz).
	const RISE::Vector3 expectedWorld = RISE::Vector3Ops::Normalize(
		RISE::Vector3( -nx, -ny, nz ) );

	std::error_code ec;
	std::filesystem::path tmpDir = std::filesystem::temp_directory_path( ec );
	if( ec || tmpDir.empty() ) tmpDir = ".";
	const std::string pngPath = ( tmpDir / ( "rise_bridge_nmap_" + std::to_string( RiseTestPid() ) + ".png" ) ).generic_string();

	{
		RISE::IRasterImage* pImg = 0;
		RISE::IWriteBuffer* pBuf = 0;
		RISE::IRasterImageWriter* pWriter = 0;
		const bool createdImg = RISE::RISE_API_CreateRISEColorRasterImage(
			&pImg, 4, 4, RISE::RISEColor( encR, encG, encB, 1.0 ) );
		const bool createdBuf = RISE::RISE_API_CreateDiskFileWriteBuffer( &pBuf, pngPath.c_str() );
		const bool createdWriter = createdBuf && pBuf && RISE::RISE_API_CreatePNGWriter(
			&pWriter, *pBuf, 8, RISE::eColorSpace_Rec709RGB_Linear );
		Check( createdImg && createdBuf && createdWriter && pImg && pWriter,
			"wrote 8-bpc linear PNG normal-map fixture" );
		if( pImg && pWriter ) {
			pImg->DumpImage( pWriter );
		}
		RISE::safe_release( pWriter );
		RISE::safe_release( pBuf );
		RISE::safe_release( pImg );
	}

	JobHolder job;
	char err[256] = { 0 };

	auto registerPngNormal = [&]( const char* painterName, const char* modName, const int csEnum ) -> bool {
		rise_blender_painter p;
		std::memset( &p, 0, sizeof( p ) );
		p.name = painterName;
		p.kind = RISE_BLENDER_PAINTER_TEXTURE_PNG;
		p.path = pngPath.c_str();
		p.color_space = csEnum;
		p.filter_type = 0;
		p.scale[0] = p.scale[1] = p.scale[2] = 1.0;
		if( !add_painter( *job, p, err, sizeof( err ) ) ) return false;

		rise_blender_modifier mod;
		std::memset( &mod, 0, sizeof( mod ) );
		mod.name = modName;
		mod.kind = RISE_BLENDER_MODIFIER_NORMAL_MAP;
		mod.source_painter_name = painterName;
		mod.scale = 1.0;
		return add_modifier( *job, mod, err, sizeof( err ) );
	};

	Check( registerPngNormal( "png_linear_tex", "mod_linear", RISE_BLENDER_COLOR_LINEAR ),
		std::string( "PNG normal map registered with RISE_BLENDER_COLOR_LINEAR: " ) + err );
	Check( registerPngNormal( "png_legacy_romm_tex", "mod_legacy_romm", RISE_BLENDER_COLOR_ROMM_LINEAR ),
		std::string( "PNG normal map registered with legacy RISE_BLENDER_COLOR_ROMM_LINEAR alias: " ) + err );

	const RISE::Vector3 viewDir = RISE::Vector3Ops::Normalize( RISE::Vector3( 0.2, -0.1, 1.0 ) );
	for( const char* modName : { "mod_linear", "mod_legacy_romm" } ) {
		RISE::IRayIntersectionModifier* pMod = (*job).GetModifiers() ? (*job).GetModifiers()->GetItem( modName ) : 0;
		Check( pMod != 0, std::string( "modifier resolved: " ) + modName );
		if( pMod ) {
			RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
			pMod->Modify( ri );
			const double cosAngle = RISE::Vector3Ops::Dot( ri.vNormal, expectedWorld );
			std::cout << "  " << modName << " decoded normal=(" << ri.vNormal.x << ", "
			          << ri.vNormal.y << ", " << ri.vNormal.z << ") dot(expected)=" << cosAngle << std::endl;
			// Exact k/255 8-bpc channels decode to cosAngle == 1.0; a Stage-A
			// ProPhoto->Rec.709 matrix warp drops cosAngle to ~0.957 (~16.8 deg off!).
			const std::string label = std::string( modName ) + " decodes the unwarped tangent normal verbatim";
			Check( cosAngle > 0.99999, label );
			if( cosAngle > 0.99999 ) std::cout << "  PASS: " << label << std::endl;
		}
	}

	// Uniform painter alias check through coat_normal as well:
	{
		rise_blender_painter up;
		std::memset( &up, 0, sizeof( up ) );
		up.name = "uniform_legacy_romm_coat";
		up.kind = RISE_BLENDER_PAINTER_UNIFORM;
		up.color[0] = encR;
		up.color[1] = encG;
		up.color[2] = encB;
		up.color_space = RISE_BLENDER_COLOR_ROMM_LINEAR;
		Check( add_painter( *job, up, err, sizeof( err ) ),
			std::string( "uniform coat-normal painter registered: " ) + err );
		const RISE::IPainter* p = (*job).GetPainters() ? (*job).GetPainters()->GetItem( "uniform_legacy_romm_coat" ) : 0;
		Check( p != 0, "uniform coat-normal painter resolved" );
		if( p ) {
			RISE::RayIntersectionGeometric ri = MakeProbe( viewDir );
			const RISE::RISEPel c = p->GetColor( ri );
			Check( std::fabs( c[0] - encR ) < 1e-6 &&
			       std::fabs( c[1] - encG ) < 1e-6 &&
			       std::fabs( c[2] - encB ) < 1e-6,
				"RISE_BLENDER_COLOR_ROMM_LINEAR uniform painter preserves verbatim RGB vector components" );
		}
	}

	std::remove( pngPath.c_str() );

	// Also guard exporter.py against re-introducing COLOR_SPACE_ROMM_LINEAR
	// at any call site (only the single constant definition line may name it).
	{
		std::filesystem::path pyPath = "src/Blender/addons/rise_renderer/exporter.py";
		if( !std::filesystem::exists( pyPath ) ) {
			pyPath = std::filesystem::path( __FILE__ ).parent_path().parent_path() / "src/Blender/addons/rise_renderer/exporter.py";
		}
		std::ifstream py( pyPath );
		Check( py.good(), "exporter.py opened for COLOR_SPACE_LINEAR call-site audit" );
		if( py ) {
			std::string line;
			int uses = 0;
			while( std::getline( py, line ) ) {
				const std::size_t commentPos = line.find( '#' );
				const std::string code = ( commentPos == std::string::npos ) ? line : line.substr( 0, commentPos );
				if( code.find( "COLOR_SPACE_ROMM_LINEAR" ) != std::string::npos &&
				    code.find( "COLOR_SPACE_ROMM_LINEAR =" ) == std::string::npos )
				{
					++uses;
				}
			}
			Check( uses == 0, "exporter.py passes COLOR_SPACE_LINEAR (never COLOR_SPACE_ROMM_LINEAR) at all call sites" );
		}
	}
}

int Run()
{
	std::cout << "=== Blender bridge Coat Normal test (DL-192) ===" << std::endl;

	TestAbiVersionAndCoatNormalFields();
	TestNoCoatNormalUnaffected();
	TestCoatNormalMovesSpecularPeak();
	TestCoatNormalIndependentOfBaseNormalMap();
	TestNormalMapColorSpacePassthrough();

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;
	if( g_failures > 0 ) {
		std::cout << "BlenderBridgeCoatNormalTest: FAILED" << std::endl;
		return 1;
	}
	std::cout << "BlenderBridgeCoatNormalTest: PASSED" << std::endl;
	return 0;
}

} // namespace Suite_BlenderBridgeCoatNormalTest

// ============================================================================
//  Sub-suite: BlenderBridgeFabricTest (from BlenderBridgeFabricTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeFabricTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeFabricTest.cpp - Contract test for the SHEEN half of
//    the Blender native bridge (ABI v12): `rise_blender_material`'s
//    `sheen_color_painter_name` / `sheen_roughness` /
//    `sheen_roughness_texture_painter_name` fields and the
//    `add_pbr_metallic_roughness_material` wrap that consumes them, in
//    src/Blender/native/rise_blender_bridge.cpp.  Debt DL-18
//    (docs/DEBT_LEDGER.md), source heading
//    docs/CLOTH_FABRIC_DESIGN.md §15 item 13; the mapping contract is
//    docs/BLENDER_MATERIAL_TRANSLATION.md.
//
//  WHY THIS TEST INCLUDES A .cpp.  Same reasoning as
//  BlenderBridgeHairTest.cpp's own banner: the bridge's translation
//  functions live in an anonymous namespace inside a standalone shared
//  library, so the only way to exercise the REAL, SHIPPING
//  `add_material` / `add_pbr_metallic_roughness_material` (rather than
//  a re-implementation that could silently drift from the bridge) is
//  to compile the bridge .cpp into this test's own translation unit.
//
//  RED-PROOF HISTORY (see the fix commit message for the actual
//  captured output): this file was first written against a
//  `rise_blender_bridge.h` / `.cpp` that had NO `sheen_*` fields at
//  all -- `Sheen*Fixture()` below referencing
//  `material.sheen_color_painter_name` failed to COMPILE
//  ("no member named 'sheen_color_painter_name' in
//  'rise_blender_material'"), which is the genuine, unfixed-code
//  failure for a brand-new ABI field (there is no *runtime* behaviour
//  to be wrong yet -- the slot doesn't exist).  Once the header/.cpp
//  gained the three fields and the fabric-wrap branch, this file
//  compiles and the checks below exercise the real behaviour.
//
//  The seven groups:
//
//    1. THE ABI ITSELF.  Version 12; the three new fields are APPENDED
//       after `emissive_scale` (every v11 offset survives).
//
//    2. NO SHEEN -> NO CHANGE.  A PBR material with
//       `sheen_color_painter_name == NULL` (the common case, and what
//       every payload built before this debt closed looks like)
//       registers directly under its own name, is NOT a FabricMaterial,
//       and its BRDF response is unaffected -- bit-identical to pre-v12.
//
//    3. SHEEN -> A REAL FabricMaterial WRAPPING THE REAL PBR BASE.  When
//       `sheen_color_painter_name` is set, the material registered under
//       the requested name IS a `FabricMaterial`; the PBR base it wraps
//       is ALSO registered (under `<name>::pbrbase`) and is NOT itself a
//       FabricMaterial; and the two respond differently at the probe
//       (the sheen lobe adds energy the bare base doesn't have).
//
//    4. NUMERIC SHEEN ROUGHNESS CHANGES THE RESPONSE.  Two otherwise-
//       identical sheen materials that differ only in the numeric
//       `sheen_roughness` field produce different BRDF responses.
//
//    5. TEXTURE-DRIVEN SHEEN ROUGHNESS (v12's one texture exception,
//       mirroring hair's v10 beta_m/beta_n/ior pattern).  A
//       `sheen_roughness_texture_painter_name` bound to a spatially
//       varying colour painter really does vary the rendered roughness
//       across UV -- checked against a numeric-only twin that must NOT
//       vary -- and the missing-painter-name case falls back to the
//       numeric field non-fatally... except sheen has no such thing:
//       unlike hair's optional groom, a material with an UNRESOLVABLE
//       required painter (`sheen_color_painter_name` naming nothing
//       registered) is the material's OWN base_color/metallic/roughness
//       failure mode -- fatal, matching every other required PBR slot
//       in this same function.
//
//    6. SHEEN + EMISSION KEEP BOTH (post-DL-18 review P1 fix,
//       2026-09-17).  RED-PROOF HISTORY: before this fix,
//       `add_pbr_metallic_roughness_material` baked `emission_-
//       painter_name` into the PBR base UNCONDITIONALLY, then handed
//       that same base to `AddFabricMaterial` as the sheen substrate
//       whenever `sheen_color_painter_name` was also set --
//       `FabricMaterial::IsSupportedSubstrate` (FabricMaterial.h)
//       refuses any substrate with a non-null `GetEmitter()`, so
//       `add_material` FAILED OUTRIGHT for Emission Strength > 0 +
//       Sheen Weight > 0 on the SAME Principled node, and because
//       `rise_blender_scene_to_job`'s material loop aborts the WHOLE
//       job on one material's failure (rise_blender_bridge.cpp,
//       `rise_blender_render_scene`), this single combination failed
//       an entire render.  Fixed by building the PBR base WITHOUT
//       emission when sheen contributes, wrapping THAT in
//       `fabric_material`, then re-attaching the emission at the OUTER
//       layer via `AddLambertianLuminaireMaterial` -- a fully generic
//       wrapper that forwards `GetBSDF`/`GetSPF` from any `IMaterial`
//       and builds its own `LambertianEmitter`, the IDENTICAL class
//       `GGXMaterial`'s emissive constructor uses, so keeping both
//       sheen and emission is physically equivalent to baking emission
//       straight into the GGX base.  This group proves the material
//       registers (where it used to fail outright), that the final
//       name carries a real emitter, that the fabric (sheen) layer is
//       still genuinely composed in underneath it, and that the PBR
//       base at the bottom of the stack does NOT itself carry the
//       emitter (so it stays a legal fabric substrate).
//
//    7. An unresolvable `sheen_color_painter_name` is a fatal failure,
//       matching every other required PBR slot in this function.
//
//////////////////////////////////////////////////////////////////////


// The unit under test.  See the banner for why this is a .cpp include.


using RISE::Implementation::FabricMaterial;
using RISE::Implementation::LambertianLuminaireMaterial;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

//! A fixed shading point + a fixed light direction, so materials can be
//! compared by BEHAVIOUR.  Same construction FabricMaterialChunkTest.cpp
//! uses (`MakeProbe` / `ProbeLight`).
RISE::RayIntersectionGeometric MakeProbe( const double u = 0.5, const double v = 0.5 )
{
	const double th = 40.0 * 3.14159265358979323846 / 180.0;
	const RISE::Vector3 inDir( std::sin( th ), 0, -std::cos( th ) );
	RISE::Ray inRay( RISE::Point3( std::sin( th ), 0, 1.0 ), inDir );
	RISE::RasterizerState rs = { 0, 0 };
	RISE::RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = RISE::Point3( 0, 0, 0 );
	ri.vNormal = RISE::Vector3( 0, 0, 1 );
	ri.vGeomNormal = RISE::Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( RISE::Vector3( 0, 0, 1 ) );
	ri.ptCoord = RISE::Point2( u, v );
	ri.ptCoord1 = ri.ptCoord;
	return ri;
}

RISE::Vector3 ProbeLight()
{
	return RISE::Vector3Ops::Normalize( RISE::Vector3( -0.3, 0.5, 0.8 ) );
}

//! Max-channel BRDF response of a registered material at the probe, at
//! a given UV.  -1 when the material (or its BSDF) is missing.
double Respond( RISE::IJobPriv& job, const char* matName, const double u = 0.5, const double v = 0.5 )
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	if( !m || !m->GetBSDF() ) return -1.0;
	RISE::RayIntersectionGeometric ri = MakeProbe( u, v );
	return RISE::ColorMath::MaxValue( m->GetBSDF()->value( ProbeLight(), ri ) );
}

const FabricMaterial* FabricOf( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const FabricMaterial*>( material );
}

//! A minimal, valid PBR-metallic-roughness `rise_blender_material`
//! fixture: registers the three painters it needs under
//! `<tag>_base` / `<tag>_metal` / `<tag>_rough` and returns the struct
//! with `model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS` and
//! every other field zeroed (in particular `sheen_color_painter_name
//! == NULL`, the "no sheen" default).  Callers add sheen fields
//! themselves.
rise_blender_material PbrFixture( RISE::IJobPriv& job, const std::string& tag )
{
	// A std::deque (not vector): push_back never invalidates existing
	// elements' addresses, so `const char*`s handed out by `keep()`
	// earlier in this static, cross-call storage stay valid even as
	// later PbrFixture() calls append more names.
	static std::deque<std::string> nameStorage;
	auto keep = [&]( const std::string& s ) -> const char* {
		nameStorage.push_back( s );
		return nameStorage.back().c_str();
	};

	const std::string baseName  = tag + "_base";
	const std::string metalName = tag + "_metal";
	const std::string roughName = tag + "_rough";

	double baseColor[3] = { 0.6, 0.2, 0.2 };
	double metal[3]     = { 0.0, 0.0, 0.0 };
	double rough[3]     = { 0.4, 0.4, 0.4 };
	job.AddUniformColorPainter( baseName.c_str(), baseColor, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( metalName.c_str(), metal, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( roughName.c_str(), rough, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = keep( baseName );
	mat.metallic_painter_name = keep( metalName );
	mat.roughness_painter_name = keep( roughName );
	mat.emissive_scale = 1.0;
	// sheen_color_painter_name / sheen_roughness / sheen_roughness_texture_painter_name
	// all stay at their memset-zero default: NULL / 0.0 / NULL.
	return mat;
}

// ============================================================
//  1. The ABI itself
// ============================================================

void TestAbiVersionAndLayout()
{
	std::cout << "Test: ABI version 12 and append-only v12 sheen fields" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION,
		"rise_blender_api_version() reports the compiled-in constant" );

	Check( offsetof( rise_blender_material, sheen_color_painter_name ) >
	       offsetof( rise_blender_material, emissive_scale ),
		"material.sheen_color_painter_name is appended after the last v11 field (emissive_scale)" );
	Check( offsetof( rise_blender_material, sheen_roughness ) >
	       offsetof( rise_blender_material, sheen_color_painter_name ),
		"material.sheen_roughness follows sheen_color_painter_name" );
	Check( offsetof( rise_blender_material, sheen_roughness_texture_painter_name ) >
	       offsetof( rise_blender_material, sheen_roughness ),
		"material.sheen_roughness_texture_painter_name is the last v12 field" );
}

// ============================================================
//  2. No sheen -> no change
// ============================================================

void TestNoSheenIsUnaffected()
{
	std::cout << "Test: a PBR material with no sheen fields is unaffected" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = PbrFixture( *job, "plain" );
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "plain PBR material registered" );

	Check( FabricOf( *job, "plain" ) == 0, "a sheen-less PBR material is NOT a FabricMaterial" );
	Check( (*job).GetMaterials()->GetItem( "plain::pbrbase" ) == 0,
		"no intermediate `::pbrbase` material is registered when there is no sheen" );

	const double r = Respond( *job, "plain" );
	Check( r > 0.0, "the plain material has a real, positive BRDF response" );
}

// ============================================================
//  3. Sheen wraps a real FabricMaterial around the real PBR base
// ============================================================

void TestSheenWrapsFabricMaterial()
{
	std::cout << "Test: sheen fields wrap the PBR base in a real FabricMaterial" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white", sheenColor, "Rec709RGB_Linear" );

	rise_blender_material mat = PbrFixture( *job, "sheeny" );
	mat.sheen_color_painter_name = "sheen_white";
	mat.sheen_roughness = 0.3;

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "sheeny material registered: " ) + err );

	Check( FabricOf( *job, "sheeny" ) != 0, "the final name IS a FabricMaterial" );
	Check( FabricOf( *job, "sheeny::pbrbase" ) == 0, "the intermediate PBR base is NOT itself a FabricMaterial" );
	Check( (*job).GetMaterials()->GetItem( "sheeny::pbrbase" ) != 0, "the intermediate PBR base IS registered" );

	const double bare  = Respond( *job, "sheeny::pbrbase" );
	const double fabric = Respond( *job, "sheeny" );
	Check( bare > 0.0 && fabric > 0.0, "both the bare base and the fabric wrap have a real response" );
	Check( std::fabs( fabric - bare ) > 1.0e-6,
		"the fabric-wrapped response differs from the bare PBR base's (the sheen lobe is really composed in)" );
}

// ============================================================
//  4. Numeric sheen roughness changes the response
// ============================================================

void TestNumericSheenRoughnessVaries()
{
	std::cout << "Test: sheen_roughness (numeric) changes the BRDF response" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white2", sheenColor, "Rec709RGB_Linear" );

	rise_blender_material lo = PbrFixture( *job, "sheen_lo" );
	lo.sheen_color_painter_name = "sheen_white2";
	lo.sheen_roughness = 0.08;

	rise_blender_material hi = PbrFixture( *job, "sheen_hi" );
	hi.sheen_color_painter_name = "sheen_white2";
	hi.sheen_roughness = 0.9;

	char err[256] = { 0 };
	Check( add_material( *job, lo, err, sizeof( err ) ), "low-roughness sheen material registered" );
	Check( add_material( *job, hi, err, sizeof( err ) ), "high-roughness sheen material registered" );

	const double rLo = Respond( *job, "sheen_lo" );
	const double rHi = Respond( *job, "sheen_hi" );
	Check( rLo > 0.0 && rHi > 0.0, "both roughness variants have a real response" );
	Check( std::fabs( rLo - rHi ) > 1.0e-6, "different sheen_roughness values give different responses" );
}

// ============================================================
//  5. Texture-driven sheen roughness (v12 exception)
// ============================================================

void TestTextureDrivenSheenRoughness()
{
	std::cout << "Test: sheen_roughness_texture_painter_name varies roughness across UV" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white3", sheenColor, "Rec709RGB_Linear" );

	// A per-channel painter standing in for a texture: RISE's uniform
	// colour painter is spatially CONSTANT, so this test needs an
	// actual spatially-varying source.  `AddChannelPainter` over a
	// checker painter gives one cheaply, matching the spirit of the
	// hair test's own texture fixture (a real image is unnecessary --
	// what matters is that the wrapper reads whatever the bound
	// painter says at each shading point).
	double checkerA[3] = { 0.05, 0.05, 0.05 };	// -> low Charlie alpha
	double checkerB[3] = { 0.95, 0.95, 0.95 };	// -> high Charlie alpha
	(*job).AddUniformColorPainter( "rough_cell_a", checkerA, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "rough_cell_b", checkerB, "Rec709RGB_Linear" );
	(*job).AddCheckerPainter( "sheen_rough_tex", 0.5, "rough_cell_a", "rough_cell_b" );

	rise_blender_material tex = PbrFixture( *job, "sheen_tex" );
	tex.sheen_color_painter_name = "sheen_white3";
	tex.sheen_roughness = 0.5;	// fallback only -- overridden by the texture below
	tex.sheen_roughness_texture_painter_name = "sheen_rough_tex";

	rise_blender_material num = PbrFixture( *job, "sheen_num" );
	num.sheen_color_painter_name = "sheen_white3";
	num.sheen_roughness = 0.5;	// same numeric value, no texture

	char err[256] = { 0 };
	Check( add_material( *job, tex, err, sizeof( err ) ), std::string( "textured-roughness sheen material registered: " ) + err );
	Check( add_material( *job, num, err, sizeof( err ) ), "numeric-roughness sheen material registered" );

	// Two UVs differing by exactly ONE checker cell in u alone (v fixed):
	// with a checker `size` of 0.5, cell(u) = floor(u/0.5), so u=0.1 is
	// cell 0 and u=0.6 is cell 1 -- a probe pair ALONG THE u==v DIAGONAL
	// would be a trap here (cell(u)+cell(v) changes by an even amount
	// on the diagonal, so its checker parity -- and therefore its
	// colour -- never flips no matter how fine the checker is).
	const double texA = Respond( *job, "sheen_tex", 0.1, 0.5 );
	const double texB = Respond( *job, "sheen_tex", 0.6, 0.5 );
	const double numA = Respond( *job, "sheen_num", 0.1, 0.5 );
	const double numB = Respond( *job, "sheen_num", 0.6, 0.5 );

	Check( texA > 0.0 && texB > 0.0 && numA > 0.0 && numB > 0.0, "all four probes have a real response" );
	Check( std::fabs( texA - texB ) > 1.0e-6,
		"the texture-driven sheen material's response VARIES across UV (the roughness map is really consulted)" );
	Check( std::fabs( numA - numB ) < 1.0e-9,
		"the numeric-only twin does NOT vary across UV (control: same material, same response everywhere)" );
}

// ============================================================
//  6. Sheen + emission keep BOTH (post-DL-18 review P1 fix)
// ============================================================

void TestSheenWithEmissionKeepsBoth()
{
	std::cout << "Test: Emission Strength + Sheen Weight on one material keep BOTH (P1 fix)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double sheenColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "sheen_white_emit", sheenColor, "Rec709RGB_Linear" );
	double emitColor[3] = { 2.0, 1.5, 0.5 };
	(*job).AddUniformColorPainter( "emit_color", emitColor, "Rec709RGB_Linear" );

	rise_blender_material mat = PbrFixture( *job, "sheeny_emit" );
	mat.sheen_color_painter_name = "sheen_white_emit";
	mat.sheen_roughness = 0.3;
	mat.emission_painter_name = "emit_color";
	mat.emissive_scale = 2.0;

	char err[256] = { 0 };
	// MONEY: pre-fix this returned false ("the substrate is a
	// luminaire") because the PBR base handed to AddFabricMaterial
	// carried the baked-in emitter.
	Check( add_material( *job, mat, err, sizeof( err ) ),
		std::string( "MONEY: sheen+emission material registered (pre-fix this failed): " ) + err );

	RISE::IMaterial* finalMat = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "sheeny_emit" ) : 0;
	Check( finalMat != 0, "the final material is registered" );
	if( finalMat ) {
		Check( finalMat->GetEmitter() != 0,
			"MONEY: the final material has a real emitter -- emission was NOT dropped" );
		Check( dynamic_cast<LambertianLuminaireMaterial*>( finalMat ) != 0,
			"the final material is a LambertianLuminaireMaterial (the outer emissive wrapper)" );
		Check( dynamic_cast<FabricMaterial*>( finalMat ) == 0,
			"the final material is NOT itself a FabricMaterial -- that lives one layer down" );
	}

	Check( FabricOf( *job, "sheeny_emit::sheenbase" ) != 0,
		"the fabric (sheen) layer is registered under the `::sheenbase` intermediate name" );
	RISE::IMaterial* sheenBase = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "sheeny_emit::sheenbase" ) : 0;
	Check( sheenBase != 0 && sheenBase->GetEmitter() == 0,
		"the fabric (sheen) layer itself carries NO emitter -- it's a legal fabric result, "
		"not itself the luminaire" );

	RISE::IMaterial* pbrBase = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "sheeny_emit::pbrbase" ) : 0;
	Check( pbrBase != 0, "the intermediate PBR base is registered" );
	Check( pbrBase != 0 && pbrBase->GetEmitter() == 0,
		"MONEY: the PBR base does NOT carry the emitter -- it stays a legal fabric_material "
		"substrate (FabricMaterial::IsSupportedSubstrate refuses GetEmitter() != 0)" );

	// The sheen lobe is really composed in: the fabric layer's BSDF
	// response differs from the bare PBR base's, same comparison
	// TestSheenWrapsFabricMaterial makes.
	const double bare = Respond( *job, "sheeny_emit::pbrbase" );
	const double sheenResponse = Respond( *job, "sheeny_emit::sheenbase" );
	Check( bare > 0.0 && sheenResponse > 0.0, "both the bare base and the fabric wrap have a real response" );
	Check( std::fabs( sheenResponse - bare ) > 1.0e-6,
		"the fabric-wrapped response still differs from the bare PBR base's -- sheen is really "
		"composed in even with emission also set" );
}

//! Control: sheen with NO emission is completely unaffected by the
//! fix above -- the fabric layer registers directly under the final
//! name (no `::sheenbase` indirection), matching
//! TestSheenWrapsFabricMaterial's existing coverage. Also checks the
//! symmetric case: emission with NO sheen still bakes straight into
//! the PBR base (no wrapper layer at all), matching pre-v12 behaviour.
void TestEmissionWithoutSheenStillBakesDirectly()
{
	std::cout << "Test: emission with no sheen is unaffected (bakes directly into the PBR base, as before)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double emitColor[3] = { 1.0, 1.0, 1.0 };
	(*job).AddUniformColorPainter( "emit_only_color", emitColor, "Rec709RGB_Linear" );

	rise_blender_material mat = PbrFixture( *job, "emit_only" );
	mat.emission_painter_name = "emit_only_color";
	mat.emissive_scale = 1.0;

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "emission-only material registered" );

	RISE::IMaterial* finalMat = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "emit_only" ) : 0;
	Check( finalMat != 0 && finalMat->GetEmitter() != 0,
		"the final material carries the emitter directly (baked into the GGXMaterial, no wrapper)" );
	Check( dynamic_cast<LambertianLuminaireMaterial*>( finalMat ) == 0,
		"no LambertianLuminaireMaterial wrapper was introduced -- emission-only is unchanged" );
	Check( (*job).GetMaterials()->GetItem( "emit_only::pbrbase" ) == 0,
		"no `::pbrbase` intermediate exists when there is no sheen" );
	Check( (*job).GetMaterials()->GetItem( "emit_only::sheenbase" ) == 0,
		"no `::sheenbase` intermediate exists when there is no sheen" );
}

// ============================================================
//  7. An unresolvable sheen_color_painter_name is a fatal failure,
//     matching every other required PBR slot in this function.
// ============================================================

void TestDanglingSheenColorIsFatal()
{
	std::cout << "Test: an unresolvable sheen_color_painter_name fails the material (fatal, matches base_color/metallic/roughness)" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = PbrFixture( *job, "dangling_sheen" );
	mat.sheen_color_painter_name = "no_such_painter_at_all";

	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "a dangling sheen_color_painter_name fails add_material" );
	Check( err[0] != '\0', "a fatal failure names the reason in error_message" );
	Check( (*job).GetMaterials()->GetItem( "dangling_sheen" ) == 0,
		"nothing is left registered under the final name after the failure" );
}

} // namespace

int Run()
{
	std::cout << "=== Blender bridge fabric (sheen) test (ABI v12) ===" << std::endl;

	TestAbiVersionAndLayout();
	TestNoSheenIsUnaffected();
	TestSheenWrapsFabricMaterial();
	TestNumericSheenRoughnessVaries();
	TestTextureDrivenSheenRoughness();
	TestSheenWithEmissionKeepsBoth();
	TestEmissionWithoutSheenStillBakesDirectly();
	TestDanglingSheenColorIsFatal();

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;

	if( g_failures == 0 ) {
		std::cout << "BlenderBridgeFabricTest: PASSED" << std::endl;
		return 0;
	}

	std::cout << "BlenderBridgeFabricTest: FAILED" << std::endl;
	return 1;
}

} // namespace Suite_BlenderBridgeFabricTest

// ============================================================================
//  Sub-suite: BlenderBridgeHairTest (from BlenderBridgeHairTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeHairTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeHairTest.cpp - Contract test for the HAIR half of the
//    Blender native bridge (ABI v10): `rise_blender_hair_material` /
//    `rise_blender_hair_object` and the two translation functions that
//    consume them, in src/Blender/native/rise_blender_bridge.cpp.
//    Slice P2-D of the hair/fur arc, docs/HAIR_FUR_DESIGN.md; the
//    Blender-side mapping contract is docs/BLENDER_MATERIAL_TRANSLATION.md.
//
//  WHY THIS TEST INCLUDES A .cpp, WHICH IS NOT A THING DONE LIGHTLY.
//  The bridge is built as a standalone shared library by its own
//  Makefile (src/Blender/native/Makefile), and everything inside it
//  except the six `extern "C"` entry points lives in an anonymous
//  namespace.  There are exactly three ways to test the hair
//  translation, and the other two are worse:
//
//    (a) dlopen the built .dylib and call `rise_blender_render_scene`.
//        That needs the bridge built (it is not part of `make tests`),
//        and it can only exercise hair by driving a FULL RENDER -- a
//        camera, a film, a rasterizer and a frame's worth of wall clock
//        to assert that a material got registered.
//    (b) Export the hair helpers from the bridge with test-only
//        `extern "C"` symbols, i.e. widen a shipping ABI for a test.
//    (c) Compile the bridge into this test's translation unit, which
//        makes its anonymous-namespace functions ordinary file-scope
//        functions here and lets the test call the REAL, SHIPPING
//        `add_hair_material` / `add_hair_object` / `pack_warnings` with
//        no duplicated logic and no ABI widening.
//
//  (c) is what this file does.  The cost is honest and bounded: the
//  bridge compiles twice (once into its .dylib, once here) and this
//  test binary carries the bridge's `extern "C"` entry points it never
//  calls.  The benefit is that the thing under test is the thing that
//  ships -- a re-implementation of the tier mapping in a test would
//  agree with itself forever while the bridge drifted.  That "thing
//  that ships" claim is configuration-approximate, not exact: the
//  dylib's own Makefile (src/Blender/native/Makefile) builds this
//  translation unit with `-std=c++17` and, when an OpenVDB install is
//  found, `-DRISE_BLENDER_ENABLE_OPENVDB`, while this test TU builds it
//  with `-std=gnu++17` and no OpenVDB define -- every VDB-gated region
//  is media-only, so hair is unaffected either way.
//
//  The seven groups:
//
//    1. THE ABI ITSELF.  The version constant and `rise_blender_api_
//       version()` agree and read 11; the v9 scene fields, the v10
//       hair-material fields and the v11 modifier `normalize` field are
//       APPENDED (every earlier field keeps its offset), which is what
//       lets a stale add-on fail on the version check rather than on
//       garbage.
//
//    2. EACH COLOUR TIER REACHES A REAL HairMaterial.  Melanin,
//       sigma_a and color each register a material whose GetBSDF() is a
//       real HairBRDF, and each produces a DIFFERENT reflectance -- so
//       the test would catch a tier mapping that silently bound the
//       wrong slot as well as one that bound nothing.
//
//    3. THE MELANIN PARITY RESCALE, ON AND OFF.  The rescale is the
//       decision this slice owns (docs/BLENDER_MATERIAL_TRANSLATION.md's
//       units disclosure), so it is checked against its own definition
//       rather than a golden number: a material at concentration c with
//       the rescale ON must be indistinguishable from one at c x the
//       published coefficient ratio with it OFF, and strictly darker
//       than one at c with it OFF.  Both pigments, plus the degenerate
//       c = 0 case where the rescale must be a no-op.
//
//    4. A GROOM END TO END.  A `.hair` file written by this test (an
//       independent writer -- see MakeHairFile) becomes a registered
//       HairGeometry under `<object>::hairgeom` with the strand count
//       the file declares, bound to a registered object carrying the
//       transform and visibility the struct asked for.
//
//    4b. TEXTURE-DRIVEN SCALAR SLOTS (v10).  A `beta_m` driven by a
//       spatially-varying colour painter really does vary the shaded
//       result across UV, really does override the struct's numeric
//       `beta_m`, and really does register the scalar wrapper the
//       header promises -- checked against a numeric-only twin that must
//       NOT vary, and against the empty-field fallback, which must be
//       indistinguishable from pre-v10 behaviour.  Plus the non-fatal
//       missing-painter case: warn, fall back to the number for that ONE
//       slot, and still register the material.
//
//    5. EVERY FAILURE IS NON-FATAL AND NAMED.  A missing file, a
//       corrupt file, a non-positive width multiplier, an unresolvable
//       material, an unknown tier, a non-finite parameter, a negative
//       concentration and a nameless struct each: return false, record
//       a warning that names the offending object/material, register
//       NOTHING, and leave the job usable.  Plus `pack_warnings`'s
//       joining and its truncation note.
//
//    6. THE BUMP MODIFIER'S normalize FOLD (v11, P1 Phase B review,
//       docs/RELIEF_MODIFIER_DESIGN.md 7.5).  `add_modifier`'s
//       RISE_BLENDER_MODIFIER_BUMP case reaches
//       `RISE_API_CreateBumpMapModifierEx` directly (bypassing the
//       ABI-frozen, always-window-coupled `IJob::AddBumpMapModifier`
//       shim) with `normalizeGradient = modifier.normalize`.  Checked on
//       a linear-ramp height field, whose central difference is exact
//       for any window: normalize=TRUE delivers a tilt of exactly
//       strength*distance*slope, independent of `window`; normalize=FALSE
//       (the RED-PROOF) reproduces the pre-fix window-coupled fold
//       (scale*2*window), ~200x weaker at the exporter's window=0.005.
//
//////////////////////////////////////////////////////////////////////



// The unit under test.  See the banner for why this is a .cpp include.


using RISE::Implementation::HairBRDF;
using RISE::Implementation::HairGeometry;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

// ============================================================
//  Fixtures
// ============================================================

std::string TempPath( const std::string& tag )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir() + "/";
	if( !dir.empty() && dir[dir.size()-1] != '/' ) {
		dir += "/";
	}
	char pid[32];
	std::snprintf( pid, sizeof( pid ), "%d", static_cast<int>( ::getpid() ) );
	return dir + "rise_bridgehair_" + tag + "_" + pid;
}

void PutU32( std::vector<unsigned char>& b, const unsigned int v )
{
	for( int i = 0; i < 4; ++i ) {
		b.push_back( static_cast<unsigned char>( ( v >> ( 8 * i ) ) & 0xffu ) );
	}
}

void PutU16( std::vector<unsigned char>& b, const unsigned int v )
{
	b.push_back( static_cast<unsigned char>( v & 0xffu ) );
	b.push_back( static_cast<unsigned char>( ( v >> 8 ) & 0xffu ) );
}

void PutF32( std::vector<unsigned char>& b, const float f )
{
	unsigned int bits = 0;
	std::memcpy( &bits, &f, 4 );
	PutU32( b, bits );
}

//! An INDEPENDENT writer of the Cem Yuksel `.hair` format, packed
//! straight from the specification table in HairFileLoader.h's header.
//! Shares no code with the reader under test, so a groom that comes
//! back with the right strand count really did round-trip through the
//! byte layout.  `badMagic` produces the corrupt-file fixture.
//! Returns the path written (empty string on an I/O failure).
std::string MakeHairFile( const std::string& tag, const bool badMagic, const unsigned int numStrands )
{
	const unsigned int pointsPerStrand = 4;
	const unsigned int segments = pointsPerStrand - 1;
	const unsigned int numPoints = numStrands * pointsPerStrand;

	std::vector<unsigned char> b;
	b.push_back( 'H' ); b.push_back( 'A' ); b.push_back( 'I' );
	b.push_back( badMagic ? 'X' : 'R' );
	PutU32( b, numStrands );
	PutU32( b, numPoints );
	PutU32( b, ( 1u << 0 ) | ( 1u << 1 ) | ( 1u << 2 ) );	// segments + points + thickness
	PutU32( b, segments );
	PutF32( b, 0.01f );							// default thickness
	PutF32( b, 0.0f );							// default transparency
	PutF32( b, 1.0f ); PutF32( b, 1.0f ); PutF32( b, 1.0f );	// default colour
	{
		const char* info = "RISE BlenderBridgeHairTest fixture";
		const size_t infoLength = std::strlen( info );
		for( unsigned int i = 0; i < 88; ++i ) {
			b.push_back( static_cast<unsigned char>( i < infoLength ? info[i] : 0 ) );
		}
	}

	for( unsigned int s = 0; s < numStrands; ++s ) {
		PutU16( b, segments );
	}

	for( unsigned int s = 0; s < numStrands; ++s ) {
		for( unsigned int p = 0; p < pointsPerStrand; ++p ) {
			PutF32( b, static_cast<float>( s ) * 0.05f );
			PutF32( b, 0.0f );
			PutF32( b, static_cast<float>( p ) * 0.1f );	// grows along +Z, strictly positive length
		}
	}

	for( unsigned int i = 0; i < numPoints; ++i ) {
		PutF32( b, 0.01f );
	}

	const std::string path = TempPath( tag ) + ".hair";
	std::ofstream f( path.c_str(), std::ios::binary | std::ios::trunc );
	if( !f.is_open() ) {
		return std::string();
	}
	f.write( reinterpret_cast<const char*>( &b[0] ), static_cast<std::streamsize>( b.size() ) );
	f.close();
	return path;
}

//! A synthetic fibre hit, enough for HairBRDF::albedo() -- which reads
//! the bound painters and the ONB, nothing scene-side.  Same
//! construction HairBSDFTest uses.
RISE::RayIntersectionGeometric MakeFibreHitAt( const double u, const double v )
{
	const RISE::Vector3 wo( 0.0, 1.0, 0.0 );
	const RISE::Ray inRay( RISE::Point3( wo.x, wo.y, wo.z ), -wo );
	RISE::RasterizerState rs = { 0, 0 };
	RISE::RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = RISE::Point3( 0, 0, 0 );
	ri.vNormal     = RISE::Vector3( 0, 0, 1 );
	ri.vGeomNormal = RISE::Vector3( 0, 0, 1 );
	ri.onb.CreateFromWU( RISE::Vector3( 0, 0, 1 ), RISE::Vector3( 1, 0, 0 ) );
	ri.ptCoord  = RISE::Point2( u, v );
	ri.ptCoord1 = ri.ptCoord;
	return ri;
}

RISE::RayIntersectionGeometric MakeFibreHit()
{
	return MakeFibreHitAt( 0.5, 0.5 );
}

rise_blender_hair_material MelaninMaterial(
	const char* name, const float eumelanin, const float pheomelanin, const int rescale )
{
	rise_blender_hair_material m;
	std::memset( &m, 0, sizeof( m ) );
	m.name = name;
	m.tier = RISE_BLENDER_HAIR_TIER_MELANIN;
	m.eumelanin = eumelanin;
	m.pheomelanin = pheomelanin;
	m.apply_melanin_parity_rescale = rescale;
	m.beta_m = 0.3f;
	m.beta_n = 0.3f;
	m.alpha_degrees = 2.0f;
	m.ior = 1.55f;
	return m;
}

rise_blender_hair_object HairObject(
	const char* name, const char* file, const char* material )
{
	rise_blender_hair_object o;
	std::memset( &o, 0, sizeof( o ) );
	o.name = name;
	o.file_path = file;
	o.material_name = material;
	// Identity, row major.
	for( int i = 0; i < 16; ++i ) {
		o.transform[i] = ( i % 5 == 0 ) ? 1.0f : 0.0f;
	}
	o.width_root_scale = 1.0f;
	o.width_tip_scale = 1.0f;
	o.casts_shadows = 1;
	o.receives_shadows = 1;
	o.visible = 1;
	return o;
}

const HairBRDF* BrdfOf( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	if( !material ) {
		return 0;
	}
	return dynamic_cast<const HairBRDF*>( material->GetBSDF() );
}

//! True when any recorded warning mentions `needle`.
bool WarningsMention( const std::vector<std::string>& warnings, const std::string& needle )
{
	for( size_t i = 0; i < warnings.size(); ++i ) {
		if( warnings[i].find( needle ) != std::string::npos ) {
			return true;
		}
	}
	return false;
}

//! Runs `body` with stdout redirected to a temp file -- GlobalLog's
//! console sink carries eLog_Warning / eLog_Error, and the negative
//! cases below deliberately provoke those.  Same fd-dup technique as
//! HairMaterialChunkTest.  Returns whatever `body` returned.
template<class Body>
bool Quietly( Body body )
{
	const std::string capPath = TempPath( "stdout" ) + ".txt";

	std::fflush( stdout );
	const int savedFd = RISE_TEST_DUP( RISE_TEST_FILENO( stdout ) );
	FILE* capFile = std::fopen( capPath.c_str(), "w" );
	if( capFile ) {
		RISE_TEST_DUP2( RISE_TEST_FILENO( capFile ), RISE_TEST_FILENO( stdout ) );
	}

	const bool result = body();

	std::fflush( stdout );
	if( savedFd >= 0 ) {
		RISE_TEST_DUP2( savedFd, RISE_TEST_FILENO( stdout ) );
		RISE_TEST_CLOSE( savedFd );
	}
	if( capFile ) {
		std::fclose( capFile );
	}
	remove( capPath.c_str() );
	return result;
}

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

// ============================================================
//  1. The ABI itself
// ============================================================

void TestAbiVersionAndLayout()
{
	std::cout << "Test: ABI version 12 and append-only v9 / v10 / v11 struct growth" << std::endl;

	// v12 (DL-18, tests/BlenderBridgeFabricTest.cpp) added three
	// sheen fields to `rise_blender_material`, not to any struct this
	// file's own v9/v10/v11 checks below cover -- the version constant
	// moves to 12, but the growth this function pins is unaffected.
	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION,
		"rise_blender_api_version() reports the compiled-in constant" );

	// The v9 additions must sit AFTER every v8 field.  If they were
	// inserted mid-struct, a v8 add-on would not merely fail the version
	// check -- a caller that skipped the check would read shifted
	// garbage for fields it thinks it knows.
	Check( offsetof( rise_blender_scene, hair_materials ) >
	       offsetof( rise_blender_scene, world_radiance_is_background ),
		"scene.hair_materials is appended after the last v8 field" );
	Check( offsetof( rise_blender_scene, num_hair_objects ) >
	       offsetof( rise_blender_scene, hair_objects ),
		"scene hair counts follow their arrays" );
	Check( offsetof( rise_blender_render_result, warnings ) >
	       offsetof( rise_blender_render_result, resolve_reason ),
		"result.warnings is appended after the v8 auto-dispatcher fields" );

	// Same discipline for v10's three optional texture-scalar fields:
	// appended after `ior`, the last v9 field of the hair material, so
	// every v9 offset in that struct survives.
	Check( offsetof( rise_blender_hair_material, beta_m_texture_painter_name ) >
	       offsetof( rise_blender_hair_material, ior ),
		"hair_material's v10 texture fields are appended after the last v9 field" );
	Check( offsetof( rise_blender_hair_material, beta_n_texture_painter_name ) >
	       offsetof( rise_blender_hair_material, beta_m_texture_painter_name ) &&
	       offsetof( rise_blender_hair_material, ior_texture_painter_name ) >
	       offsetof( rise_blender_hair_material, beta_n_texture_painter_name ),
		"the three v10 texture fields are in the order bridge.py mirrors" );

	// Same discipline for v11's `normalize` field (P1, Phase B review):
	// appended after `window`, the last v10 field of the modifier struct.
	Check( offsetof( rise_blender_modifier, normalize ) >
	       offsetof( rise_blender_modifier, window ),
		"modifier's v11 `normalize` field is appended after the last v10 field" );

	// The tier tags the add-on maps its `tier` strings onto.
	Check( RISE_BLENDER_HAIR_TIER_MELANIN == 0 &&
	       RISE_BLENDER_HAIR_TIER_SIGMA_A == 1 &&
	       RISE_BLENDER_HAIR_TIER_COLOR   == 2,
		"hair tier tags are 0 / 1 / 2 (bridge.py's _HAIR_TIER_BY_NAME depends on these)" );
}

// ============================================================
//  2. Each colour tier reaches a real HairMaterial
// ============================================================

void TestEachTierRegisters()
{
	std::cout << "Test: each of the three colour tiers registers a real HairMaterial" << std::endl;

	JobHolder job;
	if( !job.Valid() ) {
		Check( false, "created a job" );
		return;
	}

	std::vector<std::string> warnings;

	rise_blender_hair_material melanin = MelaninMaterial( "hair_melanin", 1.3f, 0.0f, 0 );
	Check( add_hair_material( *job, melanin, warnings ), "melanin tier: add_hair_material succeeded" );

	rise_blender_hair_material sigma;
	std::memset( &sigma, 0, sizeof( sigma ) );
	sigma.name = "hair_sigma";
	sigma.tier = RISE_BLENDER_HAIR_TIER_SIGMA_A;
	sigma.sigma_a[0] = 0.245f; sigma.sigma_a[1] = 0.46f; sigma.sigma_a[2] = 1.6f;
	sigma.beta_m = 0.3f; sigma.beta_n = 0.3f; sigma.alpha_degrees = 2.0f; sigma.ior = 1.55f;
	Check( add_hair_material( *job, sigma, warnings ), "sigma_a tier: add_hair_material succeeded" );

	double blonde[3] = { 0.7, 0.6, 0.4 };
	Check( (*job).AddUniformColorPainter( "hair_tint", blonde, "Rec709RGB_Linear" ),
		"registered a colour painter for the colour tier" );

	rise_blender_hair_material colour;
	std::memset( &colour, 0, sizeof( colour ) );
	colour.name = "hair_color";
	colour.tier = RISE_BLENDER_HAIR_TIER_COLOR;
	colour.color_painter_name = "hair_tint";
	colour.beta_m = 0.3f; colour.beta_n = 0.3f; colour.alpha_degrees = 2.0f; colour.ior = 1.55f;
	Check( add_hair_material( *job, colour, warnings ), "color tier: add_hair_material succeeded" );

	Check( warnings.empty(), "three good materials produced no warnings" );

	const HairBRDF* bMelanin = BrdfOf( *job, "hair_melanin" );
	const HairBRDF* bSigma   = BrdfOf( *job, "hair_sigma" );
	const HairBRDF* bColour  = BrdfOf( *job, "hair_color" );

	Check( bMelanin != 0, "melanin tier: GetBSDF() is a real HairBRDF" );
	Check( bSigma   != 0, "sigma_a tier: GetBSDF() is a real HairBRDF" );
	Check( bColour  != 0, "color tier: GetBSDF() is a real HairBRDF" );

	if( bMelanin && bSigma && bColour ) {
		const RISE::RayIntersectionGeometric ri = MakeFibreHit();
		const RISE::RISEPel aMelanin = bMelanin->albedo( ri );
		const RISE::RISEPel aSigma   = bSigma->albedo( ri );
		const RISE::RISEPel aColour  = bColour->albedo( ri );

		// A tier mapping that bound the wrong slot (or fell through to
		// the "misconfigured" fallback) would collapse these onto each
		// other; three deliberately different colour models must not
		// agree by accident.
		Check( std::fabs( aMelanin[1] - aSigma[1] )  > 1e-4, "melanin and sigma_a tiers differ in reflectance" );
		Check( std::fabs( aMelanin[1] - aColour[1] ) > 1e-4, "melanin and color tiers differ in reflectance" );
		Check( std::fabs( aSigma[1]   - aColour[1] ) > 1e-4, "sigma_a and color tiers differ in reflectance" );

		for( int c = 0; c < 3; ++c ) {
			Check( aMelanin[(unsigned int)c] > 0.0 && aMelanin[(unsigned int)c] <= 1.0,
				"melanin tier reflectance is a physical [0,1] value" );
		}
	}
}

// ============================================================
//  3. The melanin parity rescale
// ============================================================

void TestMelaninParityRescale()
{
	std::cout << "Test: the Blender-parity melanin rescale, on and off" << std::endl;

	// Locked to the coefficient table in
	// docs/BLENDER_MATERIAL_TRANSLATION.md's hair section: Cycles' green
	// sigma_a coefficient over RISE's, per pigment.
	Check( std::fabs( kEumelaninBlenderParityScale   - ( 0.841 / 0.697 ) ) < 1e-12,
		"eumelanin parity scale is Cycles-G / RISE-G = 0.841 / 0.697" );
	Check( std::fabs( kPheomelaninBlenderParityScale - ( 0.733 / 0.400 ) ) < 1e-12,
		"pheomelanin parity scale is Cycles-G / RISE-G = 0.733 / 0.400" );

	JobHolder job;
	if( !job.Valid() ) {
		Check( false, "created a job" );
		return;
	}

	std::vector<std::string> warnings;
	const RISE::RayIntersectionGeometric ri = MakeFibreHit();

	// --- eumelanin -------------------------------------------------
	const float eu = 1.0f;
	const float euScaled = static_cast<float>( double( eu ) * kEumelaninBlenderParityScale );

	rise_blender_hair_material euOn       = MelaninMaterial( "eu_on",        eu,       0.0f, 1 );
	rise_blender_hair_material euOff      = MelaninMaterial( "eu_off",       eu,       0.0f, 0 );
	rise_blender_hair_material euOffEquiv = MelaninMaterial( "eu_off_equiv", euScaled, 0.0f, 0 );
	euOn.pheomelanin = 0.0f;
	euOff.pheomelanin = 0.0f;
	euOffEquiv.pheomelanin = 0.0f;

	Check( add_hair_material( *job, euOn, warnings ) &&
	       add_hair_material( *job, euOff, warnings ) &&
	       add_hair_material( *job, euOffEquiv, warnings ),
		"eumelanin A/B materials registered" );

	const HairBRDF* bOn       = BrdfOf( *job, "eu_on" );
	const HairBRDF* bOff      = BrdfOf( *job, "eu_off" );
	const HairBRDF* bOffEquiv = BrdfOf( *job, "eu_off_equiv" );

	if( bOn && bOff && bOffEquiv ) {
		const RISE::RISEPel aOn       = bOn->albedo( ri );
		const RISE::RISEPel aOff      = bOff->albedo( ri );
		const RISE::RISEPel aOffEquiv = bOffEquiv->albedo( ri );

		for( unsigned int c = 0; c < 3; ++c ) {
			// The rescale IS a multiplication of the concentration, so
			// "on at c" and "off at c x ratio" must be the same
			// material, not merely similar.
			Check( std::fabs( aOn[c] - aOffEquiv[c] ) < 1e-9,
				"eumelanin: rescale ON at c equals rescale OFF at c x 0.841/0.697" );
			// ... and it must actually do something: more absorption is
			// a darker fibre.
			Check( aOn[c] < aOff[c],
				"eumelanin: the rescale darkens the fibre relative to rescale OFF" );
		}
	} else {
		Check( false, "eumelanin A/B materials produced HairBRDFs" );
	}

	// --- pheomelanin -----------------------------------------------
	const float ph = 1.0f;
	const float phScaled = static_cast<float>( double( ph ) * kPheomelaninBlenderParityScale );

	rise_blender_hair_material phOn       = MelaninMaterial( "ph_on",        0.0f, ph,       1 );
	rise_blender_hair_material phOffEquiv = MelaninMaterial( "ph_off_equiv", 0.0f, phScaled, 0 );

	Check( add_hair_material( *job, phOn, warnings ) &&
	       add_hair_material( *job, phOffEquiv, warnings ),
		"pheomelanin A/B materials registered" );

	const HairBRDF* bPhOn       = BrdfOf( *job, "ph_on" );
	const HairBRDF* bPhOffEquiv = BrdfOf( *job, "ph_off_equiv" );
	if( bPhOn && bPhOffEquiv ) {
		const RISE::RISEPel aOn       = bPhOn->albedo( ri );
		const RISE::RISEPel aOffEquiv = bPhOffEquiv->albedo( ri );
		for( unsigned int c = 0; c < 3; ++c ) {
			Check( std::fabs( aOn[c] - aOffEquiv[c] ) < 1e-9,
				"pheomelanin: rescale ON at c equals rescale OFF at c x 0.733/0.400" );
		}
	} else {
		Check( false, "pheomelanin A/B materials produced HairBRDFs" );
	}

	// --- the degenerate case ---------------------------------------
	// Melanin 0 (an unpigmented white groom) must not move: scaling
	// zero is zero, and an artist who dialled the slider to 0 gets the
	// same fibre either way.
	rise_blender_hair_material zeroOn  = MelaninMaterial( "zero_on",  0.0f, 0.0f, 1 );
	rise_blender_hair_material zeroOff = MelaninMaterial( "zero_off", 0.0f, 0.0f, 0 );
	Check( add_hair_material( *job, zeroOn, warnings ) &&
	       add_hair_material( *job, zeroOff, warnings ),
		"zero-concentration A/B materials registered" );

	const HairBRDF* bZeroOn  = BrdfOf( *job, "zero_on" );
	const HairBRDF* bZeroOff = BrdfOf( *job, "zero_off" );
	if( bZeroOn && bZeroOff ) {
		const RISE::RISEPel aOn  = bZeroOn->albedo( ri );
		const RISE::RISEPel aOff = bZeroOff->albedo( ri );
		for( unsigned int c = 0; c < 3; ++c ) {
			Check( std::fabs( aOn[c] - aOff[c] ) < 1e-12,
				"zero concentration: the rescale is a no-op" );
		}
	} else {
		Check( false, "zero-concentration materials produced HairBRDFs" );
	}

	Check( warnings.empty(), "the rescale A/B materials produced no warnings" );
}

// ============================================================
//  4. A groom, end to end
// ============================================================

void TestHairObjectEndToEnd()
{
	std::cout << "Test: a .hair file becomes a registered geometry bound to an object" << std::endl;

	const unsigned int numStrands = 3;
	const std::string path = MakeHairFile( "good", false, numStrands );
	if( path.empty() ) {
		Check( false, "wrote the .hair fixture" );
		return;
	}

	JobHolder job;
	if( !job.Valid() ) {
		Check( false, "created a job" );
		remove( path.c_str() );
		return;
	}

	std::vector<std::string> warnings;
	rise_blender_hair_material material = MelaninMaterial( "groom_mat", 1.3f, 0.0f, 1 );
	Check( add_hair_material( *job, material, warnings ), "the groom's material registered" );

	rise_blender_hair_object object = HairObject( "groom", path.c_str(), "groom_mat" );
	// A non-identity placement: translate by (2, 3, 4).  Row major, so
	// the translation column is indices 3 / 7 / 11.
	object.transform[3]  = 2.0f;
	object.transform[7]  = 3.0f;
	object.transform[11] = 4.0f;
	object.width_root_scale = 2.0f;
	object.width_tip_scale = 0.5f;

	Check( add_hair_object( *job, object, warnings ), "add_hair_object succeeded" );
	Check( warnings.empty(), "a good groom produced no warnings" );

	RISE::IGeometry* geometry = (*job).GetGeometries()->GetItem( "groom::hairgeom" );
	Check( geometry != 0, "the geometry registered under <object>::hairgeom" );

	const HairGeometry* hair = dynamic_cast<const HairGeometry*>( geometry );
	Check( hair != 0, "the registered geometry is a HairGeometry" );
	if( hair ) {
		Check( hair->numStrands() == numStrands,
			"every strand in the file reached the groom" );
	}

	RISE::IObjectPriv* placed = (*job).GetObjects()->GetItem( "groom" );
	Check( placed != 0, "the hair object registered under its own name" );
	if( placed ) {
		// The bridge routes hair through the SAME add_object the mesh
		// path uses; confirm the transform actually landed by checking
		// the world-space bounding box moved with it.  The fixture's
		// strands live in x in [0, 0.1], z in [0, 0.3] around the
		// origin, so a +(2,3,4) translation must put the whole box in
		// the positive octant well away from zero.
		const RISE::BoundingBox box = placed->getBoundingBox();
		Check( box.ll.x > 1.0 && box.ll.y > 2.0 && box.ll.z > 3.0,
			"the object's world bounding box carries the struct's transform" );
		Check( placed->IsWorldVisible(), "the object honours the struct's visible flag" );
	}

	remove( path.c_str() );
}

// ============================================================
//  4b. Texture-driven scalar slots (v10)
// ============================================================

//! The wrapped painter is read PER HIT, so a spatially-varying source
//! must produce a spatially-varying shade.  `value()` is the
//! observable, not `albedo()`: `beta_m` is the LONGITUDINAL roughness,
//! which shapes M_p and hence the directional lobe, while the
//! closed-form multiple-scattering reflectance the OIDN AOV uses does
//! not read it at all.
void TestTextureDrivenScalarSlots()
{
	std::cout << "Test: a texture-driven beta_m varies the shade, overrides the number, and falls back safely" << std::endl;

	JobHolder job;
	if( !job.Valid() ) {
		Check( false, "created a job" );
		return;
	}

	// Two constants and a checker between them.  0.25 / 0.75 rather
	// than round decimals on purpose: both are exact in binary, so the
	// painter's double and the `%.9g` float literal the numeric
	// reference materials below travel as are the SAME number, and the
	// equality checks can be exact instead of approximate.  Registered
	// Rec709RGB_Linear, i.e. verbatim -- RISEPel IS Rec709RGBPel -- so
	// the R channel the bridge's wrapper reads is exactly 0.25 / 0.75.
	double lo[3] = { 0.25, 0.25, 0.25 };
	double hi[3] = { 0.75, 0.75, 0.75 };
	Check( (*job).AddUniformColorPainter( "rough_lo", lo, "Rec709RGB_Linear" ) &&
	       (*job).AddUniformColorPainter( "rough_hi", hi, "Rec709RGB_Linear" ) &&
	       (*job).AddCheckerPainter( "rough_checker", 0.25, "rough_lo", "rough_hi" ),
		"registered a spatially-varying roughness painter" );

	std::vector<std::string> warnings;

	// Textured.  The struct's numeric beta_m stays at MelaninMaterial's
	// 0.3 -- a value the checker never takes -- so a wiring that quietly
	// kept the number would show up rather than coincide.
	rise_blender_hair_material textured = MelaninMaterial( "tex_beta", 1.3f, 0.0f, 0 );
	textured.beta_m_texture_painter_name = "rough_checker";
	Check( add_hair_material( *job, textured, warnings ), "a texture-driven beta_m registers" );

	// The same material with no texture: the numeric beta_m, unchanged.
	rise_blender_hair_material numeric = MelaninMaterial( "num_beta", 1.3f, 0.0f, 0 );
	Check( add_hair_material( *job, numeric, warnings ), "the numeric-only twin registers" );

	// Numeric twins pinned to the two checker constants, so the check is
	// "the wrapper is TRANSPARENT", not merely "the wrapper changed
	// something".
	rise_blender_hair_material atLo = MelaninMaterial( "beta_lo", 1.3f, 0.0f, 0 );
	atLo.beta_m = 0.25f;
	rise_blender_hair_material atHi = MelaninMaterial( "beta_hi", 1.3f, 0.0f, 0 );
	atHi.beta_m = 0.75f;
	Check( add_hair_material( *job, atLo, warnings ) && add_hair_material( *job, atHi, warnings ),
		"the two pinned numeric reference materials register" );

	Check( warnings.empty(), "a resolvable texture painter produces no warnings" );

	// The wrapper the header promises, under the derived name.
	Check( (*job).GetScalarPainters() != 0 &&
	       (*job).GetScalarPainters()->GetItem( "rough_checker::hairscalar" ) != 0,
		"the colour painter is registered as a scalar painter under its derived name" );

	// Two hits differing ONLY in u.  v is pinned at 0.5 so the near-field
	// offset h = 2v - 1 is identical at both -- any difference in the
	// shade is the roughness, not the geometry.  Checker size 0.25:
	// ceil(0.1/0.25) = 1 (odd) and ceil(0.4/0.25) = 2 (even) against
	// ceil(0.5/0.25) = 2 (even), so the two cells pick opposite painters.
	const RISE::RayIntersectionGeometric riHi = MakeFibreHitAt( 0.1, 0.5 );
	const RISE::RayIntersectionGeometric riLo = MakeFibreHitAt( 0.4, 0.5 );

	// Off the fibre's normal plane (a non-zero x component in the ONB's
	// tangent direction): beta_m only shapes M_p, which is flat in theta
	// when both directions sit in that plane.
	const RISE::Vector3 wi = RISE::Vector3Ops::Normalize( RISE::Vector3( 0.4, 0.5, 0.5 ) );

	const HairBRDF* bTex = BrdfOf( *job, "tex_beta" );
	const HairBRDF* bNum = BrdfOf( *job, "num_beta" );
	const HairBRDF* bLo  = BrdfOf( *job, "beta_lo" );
	const HairBRDF* bHi  = BrdfOf( *job, "beta_hi" );

	if( bTex && bNum && bLo && bHi ) {
		const RISE::RISEPel texAtHi = bTex->value( wi, riHi );
		const RISE::RISEPel texAtLo = bTex->value( wi, riLo );
		const RISE::RISEPel numAtHi = bNum->value( wi, riHi );
		const RISE::RISEPel numAtLo = bNum->value( wi, riLo );

		Check( std::fabs( texAtHi[1] - texAtLo[1] ) > 1e-9,
			"a texture-driven beta_m shades differently at two UVs" );
		Check( std::fabs( numAtHi[1] - numAtLo[1] ) == 0.0,
			"the numeric-only twin does not vary across the same two UVs" );

		const RISE::RISEPel refHi = bHi->value( wi, riHi );
		const RISE::RISEPel refLo = bLo->value( wi, riLo );
		for( unsigned int c = 0; c < 3; ++c ) {
			Check( std::fabs( texAtHi[c] - refHi[c] ) == 0.0,
				"the textured material at the 0.75 cell equals a pinned beta_m = 0.75" );
			Check( std::fabs( texAtLo[c] - refLo[c] ) == 0.0,
				"the textured material at the 0.25 cell equals a pinned beta_m = 0.25" );
		}

		Check( std::fabs( texAtHi[1] - numAtHi[1] ) > 1e-9 &&
		       std::fabs( texAtLo[1] - numAtLo[1] ) > 1e-9,
			"the texture overrides the struct's numeric beta_m at both cells" );
	} else {
		Check( false, "the v10 A/B materials produced HairBRDFs" );
		return;
	}

	// --- the empty-field fallback: exactly the pre-v10 path ----------
	{
		// MelaninMaterial memsets, so the three v10 fields are already
		// NULL above; an explicitly EMPTY string must read the same way.
		warnings.clear();
		rise_blender_hair_material emptyStr = MelaninMaterial( "empty_str", 1.3f, 0.0f, 0 );
		emptyStr.beta_m_texture_painter_name = "";
		emptyStr.beta_n_texture_painter_name = "";
		emptyStr.ior_texture_painter_name    = "";
		Check( add_hair_material( *job, emptyStr, warnings ), "empty texture names register" );
		Check( warnings.empty(), "empty texture names warn about nothing" );

		const HairBRDF* bEmpty = BrdfOf( *job, "empty_str" );
		if( bEmpty ) {
			const RISE::RISEPel emptyAt = bEmpty->value( wi, riHi );
			const RISE::RISEPel numAt   = bNum->value( wi, riHi );
			for( unsigned int c = 0; c < 3; ++c ) {
				Check( std::fabs( emptyAt[c] - numAt[c] ) == 0.0,
					"an empty texture name is bit-for-bit the pre-v10 numeric path" );
			}
		} else {
			Check( false, "the empty-name material produced a HairBRDF" );
		}
	}

	// --- a texture name nothing is registered under ------------------
	{
		warnings.clear();
		rise_blender_hair_material dangling = MelaninMaterial( "dangling_rough", 1.3f, 0.0f, 0 );
		dangling.beta_m_texture_painter_name = "no_such_texture";
		const bool ok = Quietly( [&]() { return add_hair_material( *job, dangling, warnings ); } );
		Check( ok, "an unresolvable texture does NOT lose the material" );
		Check( warnings.size() == 1 &&
		       WarningsMention( warnings, "no_such_texture" ) &&
		       WarningsMention( warnings, "dangling_rough" ),
			"the unresolvable-texture warning names both the texture and the material" );
		Check( (*job).GetMaterials()->GetItem( "dangling_rough" ) != 0,
			"the material with the unresolvable texture is still registered" );

		const HairBRDF* bDangling = BrdfOf( *job, "dangling_rough" );
		if( bDangling ) {
			const RISE::RISEPel danglingAt = bDangling->value( wi, riHi );
			const RISE::RISEPel numAt      = bNum->value( wi, riHi );
			for( unsigned int c = 0; c < 3; ++c ) {
				Check( std::fabs( danglingAt[c] - numAt[c] ) == 0.0,
					"an unresolvable texture falls back to that slot's number" );
			}
		} else {
			Check( false, "the unresolvable-texture material produced a HairBRDF" );
		}
	}
}

// ============================================================
//  5. Every failure is non-fatal and named
// ============================================================

void TestFailuresAreNonFatalAndNamed()
{
	std::cout << "Test: hair failures skip one groom, warn by name, and register nothing" << std::endl;

	JobHolder job;
	if( !job.Valid() ) {
		Check( false, "created a job" );
		return;
	}

	std::vector<std::string> warnings;
	rise_blender_hair_material material = MelaninMaterial( "ok_mat", 1.3f, 0.0f, 1 );
	Check( add_hair_material( *job, material, warnings ), "the baseline material registered" );

	// --- a missing file --------------------------------------------
	{
		warnings.clear();
		const std::string missing = TempPath( "does_not_exist" ) + ".hair";
		rise_blender_hair_object object = HairObject( "missing_groom", missing.c_str(), "ok_mat" );
		const bool ok = Quietly( [&]() { return add_hair_object( *job, object, warnings ); } );
		Check( !ok, "a missing .hair file is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "missing_groom" ),
			"the missing-file warning names the object" );
		Check( (*job).GetGeometries()->GetItem( "missing_groom::hairgeom" ) == 0,
			"a missing file registers no geometry" );
		Check( (*job).GetObjects()->GetItem( "missing_groom" ) == 0,
			"a missing file registers no object" );
	}

	// --- a corrupt file --------------------------------------------
	{
		warnings.clear();
		const std::string corrupt = MakeHairFile( "corrupt", true, 3 );
		Check( !corrupt.empty(), "wrote the corrupt .hair fixture" );
		rise_blender_hair_object object = HairObject( "corrupt_groom", corrupt.c_str(), "ok_mat" );
		const bool ok = Quietly( [&]() { return add_hair_object( *job, object, warnings ); } );
		Check( !ok, "a corrupt .hair file is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "corrupt_groom" ),
			"the corrupt-file warning names the object" );
		Check( WarningsMention( warnings, corrupt ),
			"the corrupt-file warning names the path, so the artist can find it" );
		Check( (*job).GetObjects()->GetItem( "corrupt_groom" ) == 0,
			"a corrupt file registers no object" );
		remove( corrupt.c_str() );
	}

	// --- a non-positive width multiplier ---------------------------
	{
		warnings.clear();
		const std::string good = MakeHairFile( "widths", false, 2 );
		rise_blender_hair_object object = HairObject( "zero_width", good.c_str(), "ok_mat" );
		object.width_tip_scale = 0.0f;
		const bool ok = Quietly( [&]() { return add_hair_object( *job, object, warnings ); } );
		Check( !ok, "a zero width multiplier is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "zero_width" ),
			"the width warning names the object" );
		Check( (*job).GetGeometries()->GetItem( "zero_width::hairgeom" ) == 0,
			"a bad width multiplier does not even read the file" );
		remove( good.c_str() );
	}

	// --- a material that never got created -------------------------
	{
		warnings.clear();
		const std::string good = MakeHairFile( "orphan", false, 2 );
		rise_blender_hair_object object = HairObject( "orphan_groom", good.c_str(), "no_such_material" );
		const bool ok = Quietly( [&]() { return add_hair_object( *job, object, warnings ); } );
		Check( !ok, "a groom whose material failed is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "no_such_material" ),
			"the unresolved-material warning names the material" );
		Check( (*job).GetGeometries()->GetItem( "orphan_groom::hairgeom" ) == 0,
			"an unresolvable material leaves no orphaned geometry registered" );
		remove( good.c_str() );
	}

	// --- bad material payloads -------------------------------------
	{
		warnings.clear();
		rise_blender_hair_material unknownTier = MelaninMaterial( "bad_tier", 1.0f, 0.0f, 1 );
		unknownTier.tier = 99;	// what bridge.py sends for an unrecognised tier string
		const bool ok = Quietly( [&]() { return add_hair_material( *job, unknownTier, warnings ); } );
		Check( !ok, "an unrecognised colour tier is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "bad_tier" ),
			"the unknown-tier warning names the material" );
		Check( (*job).GetMaterials()->GetItem( "bad_tier" ) == 0, "no material is registered for it" );
	}

	{
		warnings.clear();
		rise_blender_hair_material nonFinite = MelaninMaterial( "bad_beta", 1.0f, 0.0f, 1 );
		nonFinite.beta_m = std::numeric_limits<float>::quiet_NaN();
		const bool ok = Quietly( [&]() { return add_hair_material( *job, nonFinite, warnings ); } );
		Check( !ok, "a non-finite beta_m is refused before it reaches the scalar parser" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "bad_beta" ),
			"the non-finite warning names the material" );
	}

	{
		warnings.clear();
		rise_blender_hair_material negative = MelaninMaterial( "bad_conc", -1.0f, 0.0f, 1 );
		const bool ok = Quietly( [&]() { return add_hair_material( *job, negative, warnings ); } );
		Check( !ok, "a negative melanin concentration is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "bad_conc" ),
			"the negative-concentration warning names the material" );
	}

	// --- a negative sigma_a channel (would amplify energy) ---------
	{
		warnings.clear();
		rise_blender_hair_material negativeSigma;
		std::memset( &negativeSigma, 0, sizeof( negativeSigma ) );
		negativeSigma.name = "bad_sigma_a";
		negativeSigma.tier = RISE_BLENDER_HAIR_TIER_SIGMA_A;
		negativeSigma.sigma_a[0] = 0.245f; negativeSigma.sigma_a[1] = -0.01f; negativeSigma.sigma_a[2] = 1.6f;
		negativeSigma.beta_m = 0.3f; negativeSigma.beta_n = 0.3f; negativeSigma.alpha_degrees = 2.0f; negativeSigma.ior = 1.55f;
		const bool ok = Quietly( [&]() { return add_hair_material( *job, negativeSigma, warnings ); } );
		Check( !ok, "a negative sigma_a channel is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "bad_sigma_a" ),
			"the negative-sigma_a warning names the material" );
		Check( (*job).GetMaterials()->GetItem( "bad_sigma_a" ) == 0,
			"no material is registered for a negative sigma_a channel" );
	}

	{
		warnings.clear();
		rise_blender_hair_material unbound;
		std::memset( &unbound, 0, sizeof( unbound ) );
		unbound.name = "bad_color";
		unbound.tier = RISE_BLENDER_HAIR_TIER_COLOR;
		unbound.color_painter_name = 0;
		unbound.beta_m = 0.3f; unbound.beta_n = 0.3f; unbound.alpha_degrees = 2.0f; unbound.ior = 1.55f;
		const bool ok = Quietly( [&]() { return add_hair_material( *job, unbound, warnings ); } );
		Check( !ok, "the colour tier with no painter bound is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "bad_color" ),
			"the unbound-colour warning names the material" );
	}

	{
		warnings.clear();
		rise_blender_hair_material nameless = MelaninMaterial( "", 1.0f, 0.0f, 1 );
		const bool ok = Quietly( [&]() { return add_hair_material( *job, nameless, warnings ); } );
		Check( !ok, "a nameless hair material is refused" );
		Check( warnings.size() == 1, "the nameless material still records a warning" );
	}

	// --- a colour painter that was never registered ----------------
	{
		warnings.clear();
		rise_blender_hair_material dangling;
		std::memset( &dangling, 0, sizeof( dangling ) );
		dangling.name = "dangling_color";
		dangling.tier = RISE_BLENDER_HAIR_TIER_COLOR;
		dangling.color_painter_name = "no_such_painter";
		dangling.beta_m = 0.3f; dangling.beta_n = 0.3f; dangling.alpha_degrees = 2.0f; dangling.ior = 1.55f;
		const bool ok = Quietly( [&]() { return add_hair_material( *job, dangling, warnings ); } );
		Check( !ok, "a colour painter name RISE cannot resolve is refused" );
		Check( warnings.size() == 1 && WarningsMention( warnings, "dangling_color" ),
			"the unresolved-painter warning names the material" );
	}

	// --- the job is still usable afterwards ------------------------
	{
		warnings.clear();
		rise_blender_hair_material fine = MelaninMaterial( "after_failures", 0.8f, 0.2f, 1 );
		Check( add_hair_material( *job, fine, warnings ),
			"a good material still registers after nine failed ones -- nothing was left half-built" );
		Check( warnings.empty(), "and it warns about nothing" );
	}
}

// ============================================================
//  5b. pack_warnings
// ============================================================

void TestPackWarnings()
{
	std::cout << "Test: pack_warnings joins, terminates and truncates" << std::endl;

	char buffer[64];

	{
		std::vector<std::string> none;
		std::memset( buffer, 'x', sizeof( buffer ) );
		pack_warnings( none, buffer, sizeof( buffer ) );
		Check( buffer[0] == '\0', "no warnings packs to an empty string" );
	}

	{
		std::vector<std::string> two;
		two.push_back( "first" );
		two.push_back( "second" );
		pack_warnings( two, buffer, sizeof( buffer ) );
		Check( std::string( buffer ) == "first\nsecond", "warnings are newline separated" );
	}

	{
		std::vector<std::string> many;
		for( int i = 0; i < 50; ++i ) {
			many.push_back( "a warning long enough to overflow a small buffer" );
		}
		std::memset( buffer, 'x', sizeof( buffer ) );
		pack_warnings( many, buffer, sizeof( buffer ) );
		const std::string packed( buffer );
		Check( packed.size() < sizeof( buffer ), "an overflowing pack stays inside the buffer" );
		Check( packed.find( "further warnings omitted" ) != std::string::npos,
			"an overflowing pack says so rather than cutting silently" );
	}

	{
		// Degenerate: a buffer too small even for the truncation note
		// must still produce a terminated string rather than scribble.
		char tiny[8];
		std::vector<std::string> many;
		many.push_back( "aaaaaaaaaaaaaaaaaaaaaaaaaaaa" );
		pack_warnings( many, tiny, sizeof( tiny ) );
		Check( std::strlen( tiny ) == sizeof( tiny ) - 1, "a tiny buffer is filled and terminated" );
	}
}

// ============================================================
//  6. THE BUMP MODIFIER'S normalize FOLD (P1, Phase B review;
//     docs/RELIEF_MODIFIER_DESIGN.md 7.5)
// ============================================================

//! height(u, v) = k*u -- a LINEAR RAMP whose gradient is EXACTLY (k, 0)
//! everywhere, so ReliefModifier's central difference (any window,
//! including the exporter's 0.005) has no truncation error and the
//! delivered tilt has a closed form: with `normalize` TRUE the folded
//! amplitude is exactly `-scale` (RISE_API.cpp's
//! `RISE_API_CreateBumpMapModifierEx`), so
//! `perturbed = N - (T*k)*(-scale) = N + T*(k*scale)`
//! and, since T and N are orthogonal unit vectors, normalizing preserves
//! the RATIO `perturbed.x / perturbed.z` exactly: it equals `k*scale` to
//! floating-point precision, independent of the window. That ratio is
//! what the test below checks.
//!
//! `scale` here is the value the EXPORTER marshals, not `Strength *
//! Distance`: `exporter._bump_modifier_scale` supplies the sign, and
//! with Invert OFF it is NEGATIVE (`-Strength*Distance`).  Composed
//! with the shim's own negation that lands on
//! `perturbed = N - T*(k*Strength*Distance)` -- the normal tilting AWAY
//! from the up-slope, which is Blender's Bump node with Invert off, and
//! Blinn's and PBRT's convention.  Fix round 2 corrected this; before
//! it, the exporter sent `+Strength*Distance` and every bump-mapped
//! Blender material rendered with its dents and bumps swapped.
class LinearRampFunction2D :
	public virtual RISE::IFunction2D,
	public virtual RISE::Implementation::Reference
{
public:
	explicit LinearRampFunction2D( const RISE::Scalar k ) : m_k( k ) {}

	RISE::Scalar Evaluate( const RISE::Scalar x, const RISE::Scalar /*y*/ ) const override
	{
		return m_k * x;
	}

protected:
	virtual ~LinearRampFunction2D() {}

private:
	RISE::Scalar m_k;
};

void TestBumpModifierNormalizeFold()
{
	std::cout << "Test: the bridge's bump modifier reaches RISE_API_CreateBumpMapModifierEx "
	             "with normalize=TRUE (P1, Phase B review)" << std::endl;

	const RISE::Scalar k        = RISE::Scalar( 2.0 );   // height gradient, dH/du
	const RISE::Scalar strength = RISE::Scalar( 0.7 );
	const RISE::Scalar distance = RISE::Scalar( 1.5 );
	const RISE::Scalar window   = RISE::Scalar( 0.005 ); // matches exporter.py's _build_bump_modifier

	// The two values `exporter._bump_modifier_scale( 0.7, 1.5, invert )`
	// returns.  Kept as literal negation/identity of `strength*distance`
	// rather than as a magic constant, so a reader can check them against
	// that function by eye.
	const RISE::Scalar scaleInvertOff = -( strength * distance );
	const RISE::Scalar scaleInvertOn  =  ( strength * distance );

	// `rise_blender_modifier.scale` / `.window` are `float` (the ABI
	// struct, not `RISE::Scalar` == double) -- exactly what
	// `_marshal_modifier` writes.  Round-trip through float BEFORE
	// deriving the expected ratio, or the ~1e-7 relative rounding this
	// truncation introduces (strength*distance = 1.05 has no exact
	// float32 representation) swamps a 1e-9 tolerance on a check that
	// has nothing to do with that truncation.  Past this point every
	// step (the fold, the central difference, the normalization) is
	// double-precision arithmetic on these ALREADY-ROUNDED inputs, so
	// 1e-9 is exactly the right bound for what the test actually checks.
	const float mScale     = static_cast<float>( scaleInvertOff );
	const float mScaleInv   = static_cast<float>( scaleInvertOn );
	const float mWindow    = static_cast<float>( window );

	// A hit with onb.u() == +X, vNormal == +Z (MakeFibreHitAt above), so
	// T == (1,0,0) and N == (0,0,1) -- perturbed.x / perturbed.z reads
	// off the tilt directly.
	const RISE::RayIntersectionGeometric riBase = MakeFibreHitAt( 0.3, -0.4 );

	// --- (a) normalize TRUE: window-INDEPENDENT amplitude -- the fix. ---
	{
		JobHolder job;
		Check( job.Valid(), "6a: job created" );
		if( job.Valid() ) {
			LinearRampFunction2D* fn = new LinearRampFunction2D( k );
			Check( (*job).GetFunction2Ds()->AddItem( fn, "ramp_fn" ),
				"6a: the linear-ramp height function registers" );

			rise_blender_modifier m;
			m.name = "bump_a";
			m.kind = RISE_BLENDER_MODIFIER_BUMP;
			m.source_painter_name = "ramp_fn";
			m.scale = mScale;
			m.window = mWindow;
			m.normalize = 1;

			char err[256] = { 0 };
			Check( add_modifier( *job, m, err, sizeof( err ) ),
				"6a: add_modifier succeeds through the SAME code path the exporter's bump reaches" );

			RISE::IRayIntersectionModifier* mod = (*job).GetModifiers()->GetItem( "bump_a" );
			Check( mod != 0, "6a: the modifier is registered under its name" );
			if( mod ) {
				RISE::RayIntersectionGeometric ri = riBase;
				mod->Modify( ri );

				const RISE::Scalar wantRatio = k * static_cast<RISE::Scalar>( mScale );
				const RISE::Scalar gotRatio  = ri.vNormal.x / ri.vNormal.z;
				Check( std::fabs( gotRatio - wantRatio ) < 1e-9,
					"6a: tilt == scale*slope (normalize=TRUE is window-independent)" );
				// The SIGN, stated independently of the formula so a
				// re-derivation cannot quietly agree with itself: the ramp
				// rises toward +u == +T, and Invert-OFF must tilt the
				// normal AWAY from the up-slope.
				Check( gotRatio < 0,
					"6a: Invert OFF leans the normal AWAY from the up-slope (Blender / Blinn / PBRT)" );
			}

			fn->release();
		}
	}

	// --- (b) RED-PROOF: normalize FALSE reproduces the P1 bug -- the
	//     legacy window-COUPLED fold (`scale' = -scale*2*window`), which
	//     at window=0.005 delivers a tilt ~200x WEAKER than (a)'s. If this
	//     assertion is made to pass (or `add_modifier` is reverted to call
	//     `IJob::AddBumpMapModifier` unconditionally), test (a) above must
	//     fail -- this block exists to prove the fix is actually reached,
	//     not merely that the modifier registers. ---
	{
		JobHolder job;
		Check( job.Valid(), "6b: job created" );
		if( job.Valid() ) {
			LinearRampFunction2D* fn = new LinearRampFunction2D( k );
			Check( (*job).GetFunction2Ds()->AddItem( fn, "ramp_fn" ),
				"6b: the linear-ramp height function registers" );

			rise_blender_modifier m;
			m.name = "bump_b";
			m.kind = RISE_BLENDER_MODIFIER_BUMP;
			m.source_painter_name = "ramp_fn";
			m.scale = mScale;
			m.window = mWindow;
			m.normalize = 0;

			char err[256] = { 0 };
			Check( add_modifier( *job, m, err, sizeof( err ) ),
				"6b: add_modifier succeeds with normalize=FALSE too" );

			RISE::IRayIntersectionModifier* mod = (*job).GetModifiers()->GetItem( "bump_b" );
			Check( mod != 0, "6b: the modifier is registered under its name" );
			if( mod ) {
				RISE::RayIntersectionGeometric ri = riBase;
				mod->Modify( ri );

				const RISE::Scalar wantRatioIfFixed = k * static_cast<RISE::Scalar>( mScale );
				const RISE::Scalar gotRatio         = ri.vNormal.x / ri.vNormal.z;
				// The legacy fold's ratio is scaled by 2*window relative to
				// the fixed one -- at window=0.005 that is a ~100x shrink
				// (2*0.005 == 0.01), so the two can never be mistaken for
				// FP noise around each other.
				Check( std::fabs( gotRatio - wantRatioIfFixed ) > 1e-3,
					"6b: RED-PROOF -- normalize=FALSE does NOT reach strength*distance*slope "
					"(reproduces the P1 bug; the window-coupled fold is ~200x weaker at window=0.005)" );
				const RISE::Scalar wantRatioLegacy = k * static_cast<RISE::Scalar>( mScale ) * RISE::Scalar( 2 ) * static_cast<RISE::Scalar>( mWindow );
				Check( std::fabs( gotRatio - wantRatioLegacy ) < 1e-9,
					"6b: ...and IS exactly the legacy window-coupled fold (scale*2*window)" );
			}

			fn->release();
		}
	}

	// --- (c) Blender's Bump node with INVERT ON.  `exporter.
	//     _bump_modifier_scale` flips the sign, so the SAME ramp must
	//     produce the OPPOSITE tilt -- dents where (a) had bumps.  This is
	//     the case that distinguishes "the exporter honours `invert`" from
	//     "the exporter hard-codes one sign"; before fix round 2 it
	//     hard-coded the WRONG one and had no `invert` handling at all. ---
	{
		JobHolder job;
		Check( job.Valid(), "6c: job created" );
		if( job.Valid() ) {
			LinearRampFunction2D* fn = new LinearRampFunction2D( k );
			Check( (*job).GetFunction2Ds()->AddItem( fn, "ramp_fn" ),
				"6c: the linear-ramp height function registers" );

			rise_blender_modifier m;
			m.name = "bump_c";
			m.kind = RISE_BLENDER_MODIFIER_BUMP;
			m.source_painter_name = "ramp_fn";
			m.scale = mScaleInv;
			m.window = mWindow;
			m.normalize = 1;

			char err[256] = { 0 };
			Check( add_modifier( *job, m, err, sizeof( err ) ),
				"6c: add_modifier succeeds for the Invert-ON amplitude" );

			RISE::IRayIntersectionModifier* mod = (*job).GetModifiers()->GetItem( "bump_c" );
			Check( mod != 0, "6c: the modifier is registered under its name" );
			if( mod ) {
				RISE::RayIntersectionGeometric ri = riBase;
				mod->Modify( ri );

				const RISE::Scalar wantRatio = k * static_cast<RISE::Scalar>( mScaleInv );
				const RISE::Scalar gotRatio  = ri.vNormal.x / ri.vNormal.z;
				Check( std::fabs( gotRatio - wantRatio ) < 1e-9,
					"6c: tilt == scale*slope for the Invert-ON amplitude too" );
				Check( gotRatio > 0,
					"6c: Invert ON leans the normal TOWARD the up-slope -- the exact opposite of 6a" );
			}

			fn->release();
		}
	}
}

} // namespace

int Run()
{
	std::cout << "=== Blender bridge hair test (ABI v12) ===" << std::endl;

	TestAbiVersionAndLayout();
	TestEachTierRegisters();
	TestMelaninParityRescale();
	TestHairObjectEndToEnd();
	TestTextureDrivenScalarSlots();
	TestFailuresAreNonFatalAndNamed();
	TestPackWarnings();
	TestBumpModifierNormalizeFold();

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;

	if( g_failures == 0 ) {
		std::cout << "BlenderBridgeHairTest: PASSED" << std::endl;
		return 0;
	}

	std::cout << "BlenderBridgeHairTest: FAILED" << std::endl;
	return 1;
}

} // namespace Suite_BlenderBridgeHairTest

// ============================================================================
//  Sub-suite: BlenderBridgeSSSTest (from BlenderBridgeSSSTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeSSSTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeSSSTest.cpp - Contract test for the SUBSURFACE half
//    of the Blender native bridge (ABI v13): the new
//    `RISE_BLENDER_MATERIAL_RANDOMWALK_SSS` model and
//    `rise_blender_material`'s `subsurface_absorption` /
//    `subsurface_scattering` / `subsurface_ior` / `subsurface_g` /
//    `subsurface_roughness` fields, and the
//    `add_randomwalk_sss_material` function that consumes them, in
//    src/Blender/native/rise_blender_bridge.cpp.  Debt DL-186
//    (docs/DEBT_LEDGER.md); the mapping contract (including the
//    Radius/Scale -> sigma_a/sigma_s conversion, performed in
//    exporter.py, not here) is
//    docs/BLENDER_MATERIAL_TRANSLATION.md "Coat and Subsurface".
//
//  WHY THIS TEST INCLUDES A .cpp.  Same reasoning as
//  BlenderBridgeFabricTest.cpp's own banner.
//
//  RED-PROOF HISTORY: this file was first written against a
//  `rise_blender_bridge.h` / `.cpp` with no `RISE_BLENDER_MATERIAL_-
//  RANDOMWALK_SSS` enumerator, no `subsurface_*` fields, and no
//  `add_randomwalk_sss_material` function at all -- every reference
//  below failed to COMPILE.  Once the header/.cpp gained the model,
//  the five fields, and the function, this file compiles and the
//  checks below exercise the real behaviour.
//
//  WHAT THIS FILE PROBES.  `RandomWalkSSSMaterial` bakes its
//  absorption/scattering/ior/g PAINTERS down to a plain
//  `RandomWalkSSSParams` snapshot at construction time
//  (RandomWalkSSSMaterial.h), and `IMaterial::GetRandomWalkSSSParams()`
//  exposes that snapshot directly -- a far more precise probe than a
//  BRDF response comparison (the walk itself, not just the surface
//  Fresnel term, is what SSS actually models).  Every check below
//  reads that struct back rather than inferring the conversion from a
//  rendered response.
//
//  The six groups:
//
//    1. ABI VERSION 13 and the model/field additions (shared with
//       BlenderBridgeCoatTest.cpp's own group 1 for the field-order
//       half; this file only re-checks the model enumerator).
//    2. A random-walk SSS material registers as a REAL
//       RandomWalkSSSMaterial and its GetRandomWalkSSSParams() reflects
//       the ABI's raw fields exactly (absorption/scattering/ior/g
//       forwarded verbatim -- exporter.py did the physical conversion
//       before the fields ever reach this struct).
//    3. A chromatic (non-grey) subsurface_absorption/scattering triple
//       survives per-channel -- the money test for "the inline `r g b`
//       literal really becomes a per-channel IScalarPainter, not a
//       flattened scalar".
//    4. SSS + emission keep both.
//    5. Missing subsurface_absorption/subsurface_scattering is a
//       fatal failure (mirrors sheen/coat's required-slot convention).
//    6. A material with `model == RISE_BLENDER_MATERIAL_PBR_METALLIC_-
//       ROUGHNESS` (the ordinary case) is completely unaffected by the
//       existence of the RANDOMWALK_SSS branch -- consistency pin.
//
//////////////////////////////////////////////////////////////////////


// The unit under test.  See the banner for why this is a .cpp include.


using RISE::Implementation::LambertianLuminaireMaterial;
using RISE::Implementation::RandomWalkSSSMaterial;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

//! A minimal, valid RANDOMWALK_SSS `rise_blender_material` fixture.
//! Every field not set here stays at its memset-zero default.
rise_blender_material SssFixture( const std::string& tag )
{
	static std::deque<std::string> nameStorage;
	auto keep = [&]( const std::string& s ) -> const char* {
		nameStorage.push_back( s );
		return nameStorage.back().c_str();
	};

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_RANDOMWALK_SSS;
	mat.double_sided = 1;
	mat.emissive_scale = 1.0;
	mat.subsurface_absorption = "0.02 0.05 0.10";
	mat.subsurface_scattering = "1.5 2.0 2.5";
	mat.subsurface_ior = 1.4;
	mat.subsurface_g = 0.0;
	mat.subsurface_roughness = 0.05;
	return mat;
}

const RandomWalkSSSMaterial* RandomWalkOf( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const RandomWalkSSSMaterial*>( material );
}

// ============================================================
//  1. The ABI's model enumerator
// ============================================================

void TestAbiModelEnumerator()
{
	std::cout << "Test: RISE_BLENDER_MATERIAL_RANDOMWALK_SSS is a distinct v13 model value" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( RISE_BLENDER_MATERIAL_RANDOMWALK_SSS == 4,
		"RISE_BLENDER_MATERIAL_RANDOMWALK_SSS is appended after RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS (3)" );
	Check( RISE_BLENDER_MATERIAL_RANDOMWALK_SSS != RISE_BLENDER_MATERIAL_LAMBERT &&
	       RISE_BLENDER_MATERIAL_RANDOMWALK_SSS != RISE_BLENDER_MATERIAL_GGX &&
	       RISE_BLENDER_MATERIAL_RANDOMWALK_SSS != RISE_BLENDER_MATERIAL_DIELECTRIC &&
	       RISE_BLENDER_MATERIAL_RANDOMWALK_SSS != RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS,
		"the new model value collides with none of the pre-v13 ones" );
}

// ============================================================
//  2. A real RandomWalkSSSMaterial with the raw fields forwarded
// ============================================================

void TestRegistersRealRandomWalkSSSMaterial()
{
	std::cout << "Test: model == RANDOMWALK_SSS registers a real RandomWalkSSSMaterial with the ABI's raw values" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = SssFixture( "sss_basic" );

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "SSS material registered: " ) + err );

	const RandomWalkSSSMaterial* rw = RandomWalkOf( *job, "sss_basic" );
	Check( rw != 0, "MONEY: the final name IS a real RandomWalkSSSMaterial" );
	if( !rw ) return;

	const RISE::RandomWalkSSSParams* params = rw->GetRandomWalkSSSParams();
	Check( params != 0, "GetRandomWalkSSSParams() returns a real snapshot" );
	if( !params ) return;

	Check( std::fabs( params->ior - 1.4 ) < 1.0e-6, "ior forwarded verbatim from subsurface_ior" );
	Check( std::fabs( params->g - 0.0 ) < 1.0e-6, "g forwarded verbatim from subsurface_g" );
	Check( params->maxBounces == 64, "maxBounces is the bridge's fixed convention (64)" );

	Check( std::fabs( params->sigma_a.r - 0.02 ) < 1.0e-6 &&
	       std::fabs( params->sigma_a.g - 0.05 ) < 1.0e-6 &&
	       std::fabs( params->sigma_a.b - 0.10 ) < 1.0e-6,
		"sigma_a forwarded verbatim (per channel) from subsurface_absorption" );
	Check( std::fabs( params->sigma_s.r - 1.5 ) < 1.0e-6 &&
	       std::fabs( params->sigma_s.g - 2.0 ) < 1.0e-6 &&
	       std::fabs( params->sigma_s.b - 2.5 ) < 1.0e-6,
		"sigma_s forwarded verbatim (per channel) from subsurface_scattering" );
}

// ============================================================
//  3. A chromatic absorption/scattering triple survives per channel
//     (money test for the inline "r g b" literal parsing path)
// ============================================================

void TestChromaticCoefficientsSurvivePerChannel()
{
	std::cout << "Test: a strongly chromatic subsurface_absorption/scattering triple is NOT flattened to grey" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = SssFixture( "sss_chroma" );
	mat.subsurface_absorption = "0.01 0.50 2.00";	// deliberately far apart per channel
	mat.subsurface_scattering = "3.00 0.75 0.10";

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "chromatic SSS material registered" );

	const RandomWalkSSSMaterial* rw = RandomWalkOf( *job, "sss_chroma" );
	Check( rw != 0, "the chromatic material IS a real RandomWalkSSSMaterial" );
	if( !rw ) return;
	const RISE::RandomWalkSSSParams* params = rw->GetRandomWalkSSSParams();
	Check( params != 0, "GetRandomWalkSSSParams() returns a real snapshot" );
	if( !params ) return;

	Check( params->sigma_a.r < params->sigma_a.g && params->sigma_a.g < params->sigma_a.b,
		"MONEY: sigma_a channels stay in strictly increasing order (R < G < B), matching the "
		"authored literal -- not flattened to a single (max/avg) scalar" );
	Check( params->sigma_s.r > params->sigma_s.g && params->sigma_s.g > params->sigma_s.b,
		"MONEY: sigma_s channels stay in strictly decreasing order (R > G > B), matching the "
		"authored literal" );
}

// ============================================================
//  4. SSS + emission keep BOTH
// ============================================================

void TestSSSWithEmissionKeepsBoth()
{
	std::cout << "Test: Emission Strength on a Subsurface material keeps BOTH the walk and the emitter" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double emitColor[3] = { 1.0, 0.8, 0.6 };
	(*job).AddUniformColorPainter( "emit_color_sss", emitColor, "Rec709RGB_Linear" );

	rise_blender_material mat = SssFixture( "sss_emit" );
	mat.emission_painter_name = "emit_color_sss";
	mat.emissive_scale = 3.0;

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "SSS+emission material registered: " ) + err );

	RISE::IMaterial* finalMat = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "sss_emit" ) : 0;
	Check( finalMat != 0, "the final material is registered" );
	if( finalMat ) {
		Check( finalMat->GetEmitter() != 0,
			"MONEY: the final material has a real emitter -- emission was NOT dropped" );
		Check( dynamic_cast<LambertianLuminaireMaterial*>( finalMat ) != 0,
			"the final material is a LambertianLuminaireMaterial (the outer emissive wrapper)" );
	}

	const RandomWalkSSSMaterial* sssBase = RandomWalkOf( *job, "sss_emit::sssbase" );
	Check( sssBase != 0, "the random-walk SSS layer is registered under the `::sssbase` intermediate name" );
	Check( sssBase != 0 && sssBase->GetEmitter() == 0,
		"the SSS layer itself carries NO emitter (RandomWalkSSSMaterial::GetEmitter() is always 0)" );
}

// ============================================================
//  5. Missing subsurface_absorption/subsurface_scattering is fatal
// ============================================================

void TestMissingCoefficientsIsFatal()
{
	std::cout << "Test: missing subsurface_absorption/subsurface_scattering fails add_material" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = SssFixture( "sss_missing" );
	mat.subsurface_absorption = 0;	// NULL -- not just empty

	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "a NULL subsurface_absorption fails add_material" );
	Check( err[0] != '\0', "a fatal failure names the reason in error_message" );
	Check( (*job).GetMaterials()->GetItem( "sss_missing" ) == 0,
		"nothing is left registered under the final name after the failure" );

	rise_blender_material mat2 = SssFixture( "sss_missing2" );
	mat2.subsurface_scattering = "";	// empty string

	char err2[256] = { 0 };
	Check( !add_material( *job, mat2, err2, sizeof( err2 ) ), "an empty subsurface_scattering fails add_material" );
}

// ============================================================
//  6. An ordinary PBR material is unaffected by the new model
// ============================================================

void TestPbrMaterialUnaffected()
{
	std::cout << "Test: an ordinary PBR_METALLIC_ROUGHNESS material is unaffected by RANDOMWALK_SSS's existence" << std::endl;

	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double baseColor[3] = { 0.5, 0.5, 0.5 };
	double metal[3]     = { 0.0, 0.0, 0.0 };
	double rough[3]     = { 0.4, 0.4, 0.4 };
	(*job).AddUniformColorPainter( "pbr_ctrl_base", baseColor, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "pbr_ctrl_metal", metal, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "pbr_ctrl_rough", rough, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "pbr_ctrl";
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = "pbr_ctrl_base";
	mat.metallic_painter_name = "pbr_ctrl_metal";
	mat.roughness_painter_name = "pbr_ctrl_rough";
	mat.emissive_scale = 1.0;
	// subsurface_* stays at its memset-zero default (NULL / 0.0) --
	// irrelevant to a PBR_METALLIC_ROUGHNESS-model payload.

	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "ordinary PBR control material registered" );
	Check( RandomWalkOf( *job, "pbr_ctrl" ) == 0, "the PBR control is NOT a RandomWalkSSSMaterial" );

	RISE::IMaterial* m = (*job).GetMaterials() ? (*job).GetMaterials()->GetItem( "pbr_ctrl" ) : 0;
	Check( m != 0 && m->GetBSDF() != 0, "the PBR control has a real BSDF" );
}

} // namespace

int Run()
{
	std::cout << "=== Blender bridge subsurface test (DL-186) ===" << std::endl;

	TestAbiModelEnumerator();
	TestRegistersRealRandomWalkSSSMaterial();
	TestChromaticCoefficientsSurvivePerChannel();
	TestSSSWithEmissionKeepsBoth();
	TestMissingCoefficientsIsFatal();
	TestPbrMaterialUnaffected();

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;

	if( g_failures == 0 ) {
		std::cout << "BlenderBridgeSSSTest: PASSED" << std::endl;
		return 0;
	}

	std::cout << "BlenderBridgeSSSTest: FAILED" << std::endl;
	return 1;
}

} // namespace Suite_BlenderBridgeSSSTest

// ============================================================================
//  Sub-suite: BlenderBridgeThinFilmDispersionTest (from BlenderBridgeThinFilmDispersionTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeThinFilmDispersionTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeThinFilmDispersionTest.cpp - Contract test for the
//    ABI v18 half of the Blender native bridge: Principled BSDF
//    "Thin Film Thickness" / "Thin Film IOR" (Blender 4.2+) and
//    "Transmission Dispersion Scale" / "Abbe Number" (Blender 5.3,
//    OpenPBR 1.1.1), i.e. `rise_blender_material`'s
//    `thin_film_*` / `dispersion_abbe` fields and the code in
//    src/Blender/native/rise_blender_bridge.cpp that consumes them
//    (`register_cauchy_ior_painter`, the DIELECTRIC branch of
//    `create_surface_material`, `add_thin_film_ggx_base`).
//
//  WHY THIS TEST INCLUDES A .cpp.  Same reasoning as
//  BlenderBridgeFabricTest.cpp's own banner: the functions under test
//  are file-local to the bridge, so the test compiles the shipping
//  translation unit directly.
//
//  RED-PROOF.  Written against the v17 header/.cpp, every reference to
//  the new fields fails to compile; once they exist the checks below
//  read back the CONSTRUCTED RISE state (the dielectric's IOR painter
//  and AR layers, the GGX material's Fresnel mode / film painters /
//  diffuse / specular) rather than trusting a return code.
//
//  The Python half (socket reading, Abbe/scale folding, the F82-tint
//  conductor solve) is covered by
//  src/Blender/addons/rise_renderer/test_hair_export.py
//  (`PrincipledMathTest`).
//
//////////////////////////////////////////////////////////////////////




using RISE::Implementation::CoatedMaterial;
using RISE::Implementation::DielectricMaterial;
using RISE::Implementation::FabricMaterial;
using RISE::Implementation::GGXMaterial;
using RISE::Implementation::LambertianLuminaireMaterial;

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

const char* Keep( const std::string& s )
{
	static std::deque<std::string> storage;
	storage.push_back( s );
	return storage.back().c_str();
}

RISE::RayIntersectionGeometric MakeProbe( const double thetaDeg = 30.0 )
{
	const double th = thetaDeg * 3.14159265358979323846 / 180.0;
	const RISE::Vector3 inDir( std::sin( th ), 0, -std::cos( th ) );
	RISE::Ray inRay( RISE::Point3( std::sin( th ), 0, 1.0 ), inDir );
	RISE::RasterizerState rs = { 0, 0 };
	RISE::RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = RISE::Point3( 0, 0, 0 );
	ri.vNormal = RISE::Vector3( 0, 0, 1 );
	ri.vGeomNormal = RISE::Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( RISE::Vector3( 0, 0, 1 ) );
	ri.ptCoord = RISE::Point2( 0.5, 0.5 );
	ri.ptCoord1 = ri.ptCoord;
	return ri;
}

//! Mirror direction of MakeProbe's incident ray: probes the specular peak.
RISE::Vector3 MirrorOut( const double thetaDeg = 30.0 )
{
	const double th = thetaDeg * 3.14159265358979323846 / 180.0;
	return RISE::Vector3( std::sin( th ), 0, std::cos( th ) );
}

RISE::RISEPel Respond( RISE::IJobPriv& job, const char* matName, const double thetaDeg = 30.0 )
{
	RISE::IMaterial* m = job.GetMaterials() ? job.GetMaterials()->GetItem( matName ) : 0;
	if( !m || !m->GetBSDF() ) return RISE::RISEPel( -1, -1, -1 );
	RISE::RayIntersectionGeometric ri = MakeProbe( thetaDeg );
	return m->GetBSDF()->value( MirrorOut( thetaDeg ), ri );
}

template< class T >
const T* MaterialAs( RISE::IJobPriv& job, const char* name )
{
	RISE::IMaterial* material = job.GetMaterials() ? job.GetMaterials()->GetItem( name ) : 0;
	return dynamic_cast<const T*>( material );
}

rise_blender_material DielectricFixture( const std::string& tag, const char* iorLiteral )
{
	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = Keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_DIELECTRIC;
	mat.double_sided = 1;
	mat.tau_painter_name = "1 1 1";
	mat.ior_painter_name = iorLiteral;
	mat.scatter_painter_name = "1000000";
	return mat;
}

rise_blender_material PbrFixture( RISE::IJobPriv& job, const std::string& tag )
{
	const std::string baseName  = tag + "_base";
	const std::string metalName = tag + "_metal";
	const std::string roughName = tag + "_rough";
	double baseColor[3] = { 0.6, 0.2, 0.2 };
	double metal[3]     = { 0.0, 0.0, 0.0 };
	double rough[3]     = { 0.4, 0.4, 0.4 };
	job.AddUniformColorPainter( baseName.c_str(), baseColor, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( metalName.c_str(), metal, "Rec709RGB_Linear" );
	job.AddUniformColorPainter( roughName.c_str(), rough, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = Keep( tag );
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = Keep( baseName );
	mat.metallic_painter_name = Keep( metalName );
	mat.roughness_painter_name = Keep( roughName );
	mat.emissive_scale = 1.0;
	return mat;
}

// Independent statement of the OpenPBR/Cauchy construction.
void CauchyReference( const double n_d, const double abbe, double& A, double& B )
{
	const double invF = 1.0 / ( 486.1 * 486.1 );
	const double invC = 1.0 / ( 656.3 * 656.3 );
	const double invD = 1.0 / ( 587.6 * 587.6 );
	B = ( n_d - 1.0 ) / ( abbe * ( invF - invC ) );
	A = n_d - B * invD;
}

// ============================================================

void TestAbiVersionAndLayout()
{
	std::cout << "Test: ABI version 18 and append-only v18 fields" << std::endl;
	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION,
		"rise_blender_api_version() reports the compiled-in constant" );
	Check( offsetof( rise_blender_material, thin_film_thickness ) >
	       offsetof( rise_blender_material, alpha_threshold ),
		"thin_film_thickness is appended after the last v17 field" );
	Check( offsetof( rise_blender_material, thin_film_ior ) > offsetof( rise_blender_material, thin_film_thickness ),
		"thin_film_ior follows thin_film_thickness" );
	Check( offsetof( rise_blender_material, thin_film_conductor ) > offsetof( rise_blender_material, thin_film_ior ),
		"thin_film_conductor follows thin_film_ior" );
	Check( offsetof( rise_blender_material, thin_film_dielectric_ior ) > offsetof( rise_blender_material, thin_film_conductor ),
		"thin_film_dielectric_ior follows thin_film_conductor" );
	Check( offsetof( rise_blender_material, thin_film_metal_f0 ) > offsetof( rise_blender_material, thin_film_dielectric_ior ),
		"thin_film_metal_f0 follows thin_film_dielectric_ior" );
	Check( offsetof( rise_blender_material, thin_film_metal_tint ) > offsetof( rise_blender_material, thin_film_metal_f0 ),
		"thin_film_metal_tint follows thin_film_metal_f0" );
	Check( offsetof( rise_blender_material, dispersion_abbe ) > offsetof( rise_blender_material, thin_film_metal_tint ),
		"dispersion_abbe is the last field" );
}

void TestDielectricWithoutNewFieldsIsUnchanged()
{
	std::cout << "Test: a v17-shaped dielectric (no film, no dispersion) is unchanged" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = DielectricFixture( "plain_glass", "1.5" );
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "plain dielectric registered" );
	const DielectricMaterial* d = MaterialAs<DielectricMaterial>( *job, "plain_glass" );
	Check( d != 0, "plain dielectric is a DielectricMaterial" );
	if( !d ) return;
	Check( d->GetARLayerCount() == 0, "no AR layer without a thin film" );
	Check( !d->GetIOR().HasPerChannelVariation(), "IOR is not per-channel without dispersion" );
	Check( (*job).GetScalarPainters()->GetItem( "plain_glass::ior_cauchy" ) == 0,
		"no Cauchy painter is registered without dispersion" );
	RISE::RayIntersectionGeometric ri = MakeProbe();
	Check( std::fabs( d->GetIOR().GetValueAtNM( ri, 450.0 ) - 1.5 ) < 1e-12 &&
	       std::fabs( d->GetIOR().GetValueAtNM( ri, 650.0 ) - 1.5 ) < 1e-12,
		"non-dispersive IOR is flat at 1.5" );
}

void TestDispersionBuildsCauchyCurve()
{
	std::cout << "Test: dispersion_abbe builds a Cauchy IOR pinned at the d line" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	const double n_d = 1.5168, abbe = 64.17;		// BK7-like
	rise_blender_material mat = DielectricFixture( "bk7", "1.5168" );
	mat.dispersion_abbe = abbe;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "dispersive dielectric registered: " ) + err );
	const DielectricMaterial* d = MaterialAs<DielectricMaterial>( *job, "bk7" );
	Check( d != 0, "dispersive dielectric is a DielectricMaterial" );
	if( !d ) return;

	Check( (*job).GetScalarPainters()->GetItem( "bk7::ior_cauchy" ) == &d->GetIOR(),
		"the material's IOR IS the registered Cauchy painter" );

	RISE::RayIntersectionGeometric ri = MakeProbe();
	const RISE::IScalarPainter& ior = d->GetIOR();
	const double nF = ior.GetValueAtNM( ri, 486.1 );
	const double nD = ior.GetValueAtNM( ri, 587.6 );
	const double nC = ior.GetValueAtNM( ri, 656.3 );
	// 1 nm piecewise-linear sampling: off-node error <= 0.75 B / lambda^4
	// (about 6e-7 for BK7); allow 1e-6 absolute.
	Check( std::fabs( nD - n_d ) < 1e-6, "n(587.6 nm) == n_d" );
	const double recoveredAbbe = ( nD - 1.0 ) / ( nF - nC );
	Check( std::fabs( recoveredAbbe - abbe ) / abbe < 2e-3, "(n_d - 1) / (n_F - n_C) recovers the Abbe number" );
	Check( nF > nD && nD > nC, "normal dispersion: index falls with wavelength" );

	double A = 0, B = 0;
	CauchyReference( n_d, abbe, A, B );
	double worst = 0.0;
	for( double nm = 380.0; nm <= 780.0; nm += 7.3 ) {
		worst = std::max( worst, std::fabs( ior.GetValueAtNM( ri, nm ) - ( A + B / ( nm * nm ) ) ) );
	}
	Check( worst < 1e-6, "the painter tracks A + B/lambda^2 across the visible band" );

	// RGB rasterizers read per-channel IOR (DL-82): blue > green > red.
	const RISE::ScalarTriple rgb = ior.GetValuesAt( ri );
	Check( rgb[2] > rgb[1] && rgb[1] > rgb[0], "per-channel RGB IOR is ordered B > G > R" );
	Check( ior.HasPerChannelVariation(), "the dispersive IOR reports per-channel variation" );
}

void TestDispersionRejectsNonNumericIor()
{
	std::cout << "Test: dispersion with a non-literal IOR fails loudly" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double v[3] = { 1.5, 1.5, 1.5 };
	(*job).AddUniformColorPainter( "named_ior", v, "Rec709RGB_Linear" );
	rise_blender_material mat = DielectricFixture( "bad_glass", "named_ior" );
	mat.dispersion_abbe = 30.0;
	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "a named-painter IOR with dispersion is refused" );
	Check( std::string( err ).find( "numeric IOR" ) != std::string::npos, "the refusal names the cause" );

	rise_blender_material trailing = DielectricFixture( "bad_glass2", "1.5x" );
	trailing.dispersion_abbe = 30.0;
	std::memset( err, 0, sizeof( err ) );
	Check( !add_material( *job, trailing, err, sizeof( err ) ), "a literal with trailing garbage is refused" );
}

void TestDielectricThinFilmIsArLayer()
{
	std::cout << "Test: a thin film on the dielectric becomes one AR layer" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	rise_blender_material mat = DielectricFixture( "coated_glass", "1.5" );
	mat.thin_film_thickness = 380.0;
	mat.thin_film_ior = 1.33;
	mat.dispersion_abbe = 40.0;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "film+dispersion dielectric registered: " ) + err );
	const DielectricMaterial* d = MaterialAs<DielectricMaterial>( *job, "coated_glass" );
	Check( d != 0, "is a DielectricMaterial" );
	if( !d ) return;
	Check( d->GetARLayerCount() == 1, "exactly one AR layer" );
	if( d->GetARLayerCount() == 1 ) {
		Check( std::fabs( d->GetARLayerN()[0] - 1.33 ) < 1e-12, "AR layer n is the film IOR" );
		Check( d->GetARLayerK()[0] == 0.0, "AR layer is transparent (k = 0)" );
		Check( std::fabs( d->GetARLayerT()[0] - 380.0 ) < 1e-12, "AR layer thickness is the film thickness (nm)" );
	}
	Check( d->GetIOR().HasPerChannelVariation(), "film and dispersion compose (IOR still dispersive)" );
}

void TestPbrWithoutFilmStaysPbr()
{
	std::cout << "Test: a PBR material with no film is not routed to thin-film GGX" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	rise_blender_material mat = PbrFixture( *job, "plain_pbr" );
	mat.thin_film_dielectric_ior = 1.5;		// ignored: thickness is 0
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), "plain PBR registered" );
	const GGXMaterial* g = MaterialAs<GGXMaterial>( *job, "plain_pbr" );
	Check( g != 0, "PBR builds a GGXMaterial" );
	if( g ) Check( g->GetFresnelMode() != RISE::eFresnelThinFilmConductor, "no thin-film Fresnel without a film" );
}

void TestPbrDielectricThinFilm()
{
	std::cout << "Test: a dielectric-substrate thin film builds a thinfilm GGX base" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	auto build = [&]( const std::string& tag, const double thickness ) {
		rise_blender_material mat = PbrFixture( *job, tag );
		mat.thin_film_thickness = thickness;
		mat.thin_film_ior = 1.33;
		mat.thin_film_dielectric_ior = 1.5;
		mat.thin_film_conductor = 0;
		char err[256] = { 0 };
		Check( add_material( *job, mat, err, sizeof( err ) ), "thin-film PBR registered (" + tag + "): " + err );
	};
	build( "film300", 300.0 );
	build( "film520", 520.0 );

	const GGXMaterial* g = MaterialAs<GGXMaterial>( *job, "film300" );
	Check( g != 0, "thin-film base is a GGXMaterial" );
	if( !g ) return;
	Check( g->GetFresnelMode() == RISE::eFresnelThinFilmConductor, "Fresnel mode is thinfilm" );
	RISE::RayIntersectionGeometric ri = MakeProbe();
	Check( g->GetFilmIOR() && std::fabs( g->GetFilmIOR()->GetValueAtNM( ri, 550.0 ) - 1.33 ) < 1e-12,
		"film IOR painter carries Thin Film IOR" );
	Check( g->GetFilmThickness() && std::fabs( g->GetFilmThickness()->GetValueAtNM( ri, 550.0 ) - 300.0 ) < 1e-9,
		"film thickness painter carries the thickness in nm" );
	Check( std::fabs( g->GetIOR().GetValueAtNM( ri, 550.0 ) - 1.5 ) < 1e-12, "substrate n is thin_film_dielectric_ior" );
	Check( std::fabs( g->GetExtinction().GetValueAtNM( ri, 550.0 ) ) < 1e-12, "dielectric substrate has k = 0" );
	const RISE::RISEPel diffuse = g->GetDiffuse().GetColor( ri );
	Check( std::fabs( diffuse[0] - 0.6 ) < 1e-9 && std::fabs( diffuse[1] - 0.2 ) < 1e-9,
		"dielectric substrate keeps Base Color as its diffuse" );
	Check( std::fabs( g->GetAlphaX().GetValuesAt( ri )[0] - 0.16 ) < 1e-9, "alpha is roughness^2 (0.4^2)" );

	// Interference: the specular response's colour shifts with thickness.
	const RISE::RISEPel a = Respond( *job, "film300" );
	const RISE::RISEPel b = Respond( *job, "film520" );
	Check( a[0] > 0 && b[0] > 0, "both films have a positive specular response" );
	const double ratioA = a[2] / a[0];
	const double ratioB = b[2] / b[0];
	std::cout << "    film300 " << a[0] << " " << a[1] << " " << a[2] << "  film520 " << b[0] << " " << b[1] << " " << b[2] << std::endl;
	Check( std::fabs( ratioA - ratioB ) > 0.02, "the reflected hue depends on film thickness (interference)" );
}

//! RISE's own Jakob-Hanika reflectance uplift of an RGB colour at `nm`.
double Uplift( RISE::IJobPriv& job, const std::string& name, const double rgb[3], const double nm )
{
	double c[3] = { rgb[0], rgb[1], rgb[2] };
	if( !job.GetPainters()->GetItem( name.c_str() ) ) {
		job.AddUniformColorPainter( name.c_str(), c, "Rec709RGB_Linear" );
	}
	RISE::RayIntersectionGeometric ri = MakeProbe();
	return RISE::ReflectanceColorNM( *job.GetPainters()->GetItem( name.c_str() ), ri, nm );
}

void TestPbrConductorThinFilm()
{
	std::cout << "Test: a metal under a film gets per-wavelength n, k from the uplifted F0 / tint" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	const double f0[3] = { 0.95, 0.64, 0.54 };		// copper-ish Base Color
	const double tint[3] = { 1.0, 0.9, 0.8 };
	rise_blender_material mat = PbrFixture( *job, "film_metal" );
	mat.thin_film_thickness = 250.0;
	mat.thin_film_ior = 2.0;
	mat.thin_film_conductor = 1;
	for( int c = 0; c < 3; ++c ) { mat.thin_film_metal_f0[c] = f0[c]; mat.thin_film_metal_tint[c] = tint[c]; }
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "conductor thin film registered: " ) + err );
	const GGXMaterial* g = MaterialAs<GGXMaterial>( *job, "film_metal" );
	Check( g != 0, "is a GGXMaterial" );
	if( !g ) return;
	RISE::RayIntersectionGeometric ri = MakeProbe();
	const RISE::RISEPel diffuse = g->GetDiffuse().GetColor( ri );
	Check( diffuse[0] == 0.0 && diffuse[1] == 0.0 && diffuse[2] == 0.0, "conductor substrate has a black diffuse" );
	const RISE::RISEPel spec = g->GetSpecular().GetColor( ri );
	Check( spec[0] == 1.0 && spec[1] == 1.0 && spec[2] == 1.0, "conductor specular tint is white" );
	Check( (*job).GetScalarPainters()->GetItem( "film_metal::tf_n" ) == &g->GetIOR() &&
	       (*job).GetScalarPainters()->GetItem( "film_metal::tf_k" ) == &g->GetExtinction(),
		"the substrate is the registered per-wavelength n / k pair" );

	// At sample wavelengths the painters ARE Cycles' estimate of the
	// uplifted spectra, and the conductor reproduces the uplifted F0.
	double worstNk = 0.0, worstF0 = 0.0;
	for( double nm = 400.0; nm <= 750.0; nm += 25.0 ) {
		double nWant = 0, kWant = 0;
		cycles_thin_film_metal_nk( Uplift( *job, "ref_f0", f0, nm ), Uplift( *job, "ref_tint", tint, nm ), nWant, kWant );
		const double n = g->GetIOR().GetValueAtNM( ri, nm );
		const double k = g->GetExtinction().GetValueAtNM( ri, nm );
		worstNk = std::max( worstNk, std::max( std::fabs( n - nWant ), std::fabs( k - kWant ) ) );
		const double F0 = ( ( n - 1 ) * ( n - 1 ) + k * k ) / ( ( n + 1 ) * ( n + 1 ) + k * k );
		worstF0 = std::max( worstF0, std::fabs( F0 - std::min( 0.999, Uplift( *job, "ref_f0", f0, nm ) ) ) );
	}
	Check( worstNk < 1e-9, "n(lambda), k(lambda) are Cycles' estimate at each sample wavelength" );
	Check( worstF0 < 1e-9, "the substrate's normal-incidence reflectance is the uplifted F0 spectrum" );
}

void TestCyclesMetalEstimate()
{
	std::cout << "Test: cycles_thin_film_metal_nk reproduces Cycles' estimate, clamps included" << std::endl;
	// Reference values hand-evaluated (Python, outside this code) in
	// Cycles' order of operations: kernel/svm/closure.h first clamps the
	// tint, `f82 = min(specular_tint, 1)`; bsdf_util.h's fresnel_f82 then
	// gives g = saturate(Schlick(F0, 1/7) * f82) with the UNCLAMPED F0;
	// bsdf_microfacet.h's F82_TINT-with-film branch applies Gulbrandsen
	// with r = min(F0, 0.999).  A tint above 1 therefore behaves exactly
	// like tint 1 (k stays positive, F(0) = r).
	struct Ref { double f0, tint, n, k; };
	const Ref refs[] = {
		{ 0.7, 1.3, 1.96062848, 4.16849998 },		// == tint 1.0
		{ 0.7, 1.0, 1.96062848, 4.16849998 },
		{ 0.9, 1.1, 2.09026388, 8.60585989 },
		{ 1.0, 1.0, 0.00050025, 0.99999987 },		// white metal: g = Schlick(1) = 1
		{ 0.5, 0.6, 3.41718376, 2.79749132 },
	};
	for( const Ref& ref : refs ) {
		double n = 0, k = 0;
		cycles_thin_film_metal_nk( ref.f0, ref.tint, n, k );
		std::cout << "    f0 " << ref.f0 << " tint " << ref.tint << " -> n " << n << " k " << k << std::endl;
		Check( std::fabs( n - ref.n ) < 1e-6 && std::fabs( k - ref.k ) < 1e-6,
			"matches Cycles' (n, k) for f0 " + std::to_string( ref.f0 ) + ", tint " + std::to_string( ref.tint ) );
	}

	// With g <= 1 always, F(0) = min(F0, 0.999) for every tint.
	for( double r : { 0.04, 0.3, 0.7, 0.95 } ) {
		for( double tint : { 0.5, 1.0, 1.5 } ) {
			double n = 0, k = 0;
			cycles_thin_film_metal_nk( r, tint, n, k );
			const double F0 = ( ( n - 1 ) * ( n - 1 ) + k * k ) / ( ( n + 1 ) * ( n + 1 ) + k * k );
			Check( std::fabs( F0 - r ) < 1e-9, "F(0) = F0 for any tint" );
		}
	}
}

void TestThinFilmMissingSubstrateFails()
{
	std::cout << "Test: a dielectric film without a substrate IOR is refused" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	rise_blender_material mat = PbrFixture( *job, "film_nosub" );		// memset: dielectric ior 0
	mat.thin_film_thickness = 300.0;
	mat.thin_film_ior = 1.33;
	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "a zero substrate IOR refuses the material" );
	Check( std::string( err ).find( "thin_film_dielectric_ior" ) != std::string::npos, "the refusal names the field" );
}

void TestThinFilmComposesWithCoatAndEmission()
{
	std::cout << "Test: thin-film base composes with coat and deferred emission" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	double e[3] = { 2.0, 2.0, 2.0 };
	(*job).AddUniformColorPainter( "film_coat_emit_e", e, "Rec709RGB_Linear" );
	rise_blender_material mat = PbrFixture( *job, "film_coat" );
	mat.thin_film_thickness = 400.0;
	mat.thin_film_ior = 1.4;
	mat.thin_film_dielectric_ior = 1.5;
	mat.coat_weight = 1.0;
	mat.coat_roughness = 0.1;
	mat.coat_ior = 1.5;
	mat.emission_painter_name = "film_coat_emit_e";
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "film + coat + emission registered: " ) + err );

	const GGXMaterial* base = MaterialAs<GGXMaterial>( *job, "film_coat::pbrbase" );
	Check( base != 0 && base->GetFresnelMode() == RISE::eFresnelThinFilmConductor,
		"the intermediate base is the thin-film GGX" );
	if( base ) Check( base->GetEmitter() == 0, "emission is NOT baked into the coat substrate" );
	Check( MaterialAs<CoatedMaterial>( *job, "film_coat::coatbase" ) != 0, "a coated layer wraps the film base" );
	const LambertianLuminaireMaterial* outer = MaterialAs<LambertianLuminaireMaterial>( *job, "film_coat" );
	Check( outer != 0 && outer->GetEmitter() != 0, "emission is re-attached at the outer layer" );
}

void TestLowAbbeInterpolationBound()
{
	std::cout << "Test: 1 nm sampling holds the documented interpolation bound at a low Abbe number" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	// V = 8 is far more dispersive than any optical glass; the bound
	// 0.75 B / lambda^4 (h = 1 nm) is largest at the 300 nm end.
	const double n_d = 1.5, abbe = 8.0;
	rise_blender_material mat = DielectricFixture( "flint8", "1.5" );
	mat.dispersion_abbe = abbe;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "abbe-8 dielectric registered: " ) + err );
	const DielectricMaterial* d = MaterialAs<DielectricMaterial>( *job, "flint8" );
	if( !d ) { Check( false, "is a DielectricMaterial" ); return; }

	double A = 0, B = 0;
	CauchyReference( n_d, abbe, A, B );
	const double bound = 0.75 * B / std::pow( 300.0, 4.0 );
	RISE::RayIntersectionGeometric ri = MakeProbe();
	double worst = 0.0;
	for( double nm = 300.5; nm < 900.0; nm += 1.0 ) {		// mid-cell: the worst case
		worst = std::max( worst, std::fabs( d->GetIOR().GetValueAtNM( ri, nm ) - ( A + B / ( nm * nm ) ) ) );
	}
	std::cout << "    worst mid-cell error " << worst << " vs bound " << bound << std::endl;
	Check( worst <= bound * 1.0001, "mid-cell interpolation error is within 0.75 B / 300^4" );
	Check( bound < 3.5e-6, "the bound itself is below 3.5e-6 at abbe 8" );
}

void TestNonPhysicalDispersionRefused()
{
	std::cout << "Test: a Cauchy curve that goes non-positive in the band is refused" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	rise_blender_material mat = DielectricFixture( "absurd", "1.5" );
	mat.dispersion_abbe = 0.1;			// n(900 nm) ~ -2.85
	char err[256] = { 0 };
	Check( !add_material( *job, mat, err, sizeof( err ) ), "abbe 0.1 is refused" );
	Check( std::string( err ).find( "positive" ) != std::string::npos, "the refusal says why" );
}

void TestDispersiveDielectricWithEmission()
{
	std::cout << "Test: a dispersive emissive dielectric registers (wrapped base name)" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	double e[3] = { 1.0, 0.5, 0.2 };
	(*job).AddUniformColorPainter( "glow_e", e, "Rec709RGB_Linear" );
	rise_blender_material mat = DielectricFixture( "glowglass", "1.45" );
	mat.dispersion_abbe = 30.0;
	mat.emission_painter_name = "glow_e";
	mat.emissive_scale = 1.0;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "emissive dispersive dielectric registered: " ) + err );
	RISE::IMaterial* outer = (*job).GetMaterials()->GetItem( "glowglass" );
	Check( outer != 0 && outer->GetEmitter() != 0, "the outer material emits" );
}

void TestThinFilmEmissionBakedWithoutWraps()
{
	std::cout << "Test: with no sheen/coat, emission is baked straight into the film base" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	double e[3] = { 3.0, 3.0, 3.0 };
	(*job).AddUniformColorPainter( "film_emit_e", e, "Rec709RGB_Linear" );
	rise_blender_material mat = PbrFixture( *job, "film_emit" );
	mat.thin_film_thickness = 350.0;
	mat.thin_film_ior = 1.4;
	mat.thin_film_dielectric_ior = 1.5;
	mat.emission_painter_name = "film_emit_e";
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "emissive film registered: " ) + err );
	const GGXMaterial* g = MaterialAs<GGXMaterial>( *job, "film_emit" );
	Check( g != 0 && g->GetFresnelMode() == RISE::eFresnelThinFilmConductor, "the registered material is the film GGX itself" );
	if( g ) Check( g->GetEmitter() != 0, "and it carries the emitter" );
}

void TestThinFilmUnderSheen()
{
	std::cout << "Test: sheen wraps the thin-film base" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	double sheen[3] = { 0.8, 0.8, 0.8 };
	(*job).AddUniformColorPainter( "film_sheen_c", sheen, "Rec709RGB_Linear" );
	rise_blender_material mat = PbrFixture( *job, "film_sheen" );
	mat.thin_film_thickness = 300.0;
	mat.thin_film_ior = 1.33;
	mat.thin_film_dielectric_ior = 1.5;
	mat.sheen_color_painter_name = "film_sheen_c";
	mat.sheen_roughness = 0.5;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "film + sheen registered: " ) + err );
	const GGXMaterial* base = MaterialAs<GGXMaterial>( *job, "film_sheen::pbrbase" );
	Check( base != 0 && base->GetFresnelMode() == RISE::eFresnelThinFilmConductor, "the sheen substrate is the film GGX" );
	Check( MaterialAs<FabricMaterial>( *job, "film_sheen" ) != 0, "the final material is the fabric (sheen) wrap" );
}

void TestThinFilmDielectricTintAndLiterals()
{
	std::cout << "Test: dielectric film tint is the specular painter; numeric literals are accepted" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }
	double tint[3] = { 1.2, 1.0, 0.8 };
	(*job).AddUniformColorPainter( "film_tint_c", tint, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "film_literal";
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.double_sided = 1;
	mat.base_color_painter_name = "0.3 0.4 0.5";		// literal, as a direct API caller may pass
	mat.thin_film_dielectric_ior = 1.5;
	mat.metallic_painter_name = "0";
	mat.roughness_painter_name = ".3";
	mat.specular_color_painter_name = "film_tint_c";
	mat.emissive_scale = 1.0;
	mat.thin_film_thickness = 450.0;
	mat.thin_film_ior = 1.33;
	mat.thin_film_dielectric_ior = 1.5;
	char err[256] = { 0 };
	Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "literal-input film registered: " ) + err );
	const GGXMaterial* g = MaterialAs<GGXMaterial>( *job, "film_literal" );
	if( !g ) { Check( false, "is a GGXMaterial" ); return; }
	RISE::RayIntersectionGeometric ri = MakeProbe();
	Check( std::fabs( g->GetAlphaX().GetValuesAt( ri )[0] - 0.09 ) < 1e-9, "alpha = .3^2 from a numeric roughness" );
	const RISE::RISEPel diffuse = g->GetDiffuse().GetColor( ri );
	Check( std::fabs( diffuse[0] - 0.3 ) < 1e-9 && std::fabs( diffuse[2] - 0.5 ) < 1e-9, "diffuse from a colour literal" );
	const RISE::RISEPel spec = g->GetSpecular().GetColor( ri );
	Check( std::fabs( spec[0] - 1.2 ) < 1e-9 && std::fabs( spec[2] - 0.8 ) < 1e-9, "the film tint is the specular painter" );
}

//! A vanishing film over a metal should reproduce the metal: the film base,
//! thinned to 0.01 nm (the 0.1 nm cutoff is the exporter's, so the native
//! thinfilm path still runs), is compared with RISE's `conductor` mode given Cycles' own
//! per-channel n, k for the same Base Color -- i.e. what Cycles renders
//! with no film.  The film path's substrate is the per-wavelength
//! spectrum (uplifted F0 / tint), so a saturated metal keeps its colour.
//! (Handing the per-channel n, k to the film path as an "r g b" literal
//! instead -- an earlier revision -- badly desaturated a saturated metal.)
void TestVanishingFilmMetalKeepsColour()
{
	std::cout << "Test: a vanishing film over a metal reproduces the metal's colour" << std::endl;
	JobHolder job;
	if( !job.Valid() ) { Check( false, "created a job" ); return; }

	struct Metal { const char* name; double f0[3]; double rgbBand; };
	const Metal metals[] = {
		{ "grey", { 0.6, 0.6, 0.6 }, 0.002 },
		{ "gold", { 1.0, 0.766, 0.336 }, 0.04 },
		{ "red",  { 0.9, 0.1, 0.1 }, 0.16 },
	};
	double black[3] = { 0, 0, 0 }, white[3] = { 1, 1, 1 };
	(*job).AddUniformColorPainter( "resid_black", black, "Rec709RGB_Linear" );
	(*job).AddUniformColorPainter( "resid_white", white, "Rec709RGB_Linear" );
	for( const Metal& m : metals ) {
		char nLit[128], kLit[128];
		double n[3], k[3];
		for( int c = 0; c < 3; ++c ) cycles_thin_film_metal_nk( m.f0[c], 1.0, n[c], k[c] );
		std::snprintf( nLit, sizeof( nLit ), "%.9g %.9g %.9g", n[0], n[1], n[2] );
		std::snprintf( kLit, sizeof( kLit ), "%.9g %.9g %.9g", k[0], k[1], k[2] );
		const std::string conductorName = std::string( "resid_cond_" ) + m.name;
		const std::string filmName = std::string( "resid_film_" ) + m.name;
		Check( (*job).AddGGXMaterial( conductorName.c_str(), "resid_black", "resid_white", ".16", ".16", nLit, kLit, "conductor" ),
			std::string( "conductor reference registered: " ) + m.name );

		rise_blender_material mat = PbrFixture( *job, filmName );
		mat.roughness_painter_name = ".4";				// alpha .16, matching the reference
		mat.thin_film_thickness = 0.01;			// the exporter's 0.1 nm cutoff is not native
		mat.thin_film_ior = 1.33;
		mat.thin_film_conductor = 1;
		for( int c = 0; c < 3; ++c ) { mat.thin_film_metal_f0[c] = m.f0[c]; mat.thin_film_metal_tint[c] = 1.0; }
		char err[256] = { 0 };
		Check( add_material( *job, mat, err, sizeof( err ) ), std::string( "vanishing film registered: " ) + err );

		const RISE::RISEPel ref = Respond( *job, conductorName.c_str() );
		const RISE::RISEPel film = Respond( *job, filmName.c_str() );
		double worst = 0.0;
		std::cout << "    " << m.name << " RGB film/conductor per channel:";
		for( int c = 0; c < 3; ++c ) {
			const double ratio = ref[c] > 0 ? film[c] / ref[c] : 0.0;
			worst = std::max( worst, std::fabs( ratio - 1.0 ) );
			std::cout << " " << ratio;
		}
		std::cout << std::endl;
		// RGB (Pel) path: GGXBRDF's thinfilm branch integrates the film's
		// spectral reflectance back to RGB per call ("PREVIEW-grade; the
		// spectral path is authoritative"), so a saturated metal keeps a
		// residual there.  Measured: grey 0.02%, gold 3.3%, red 14.7% (its
		// 0.1 green channel); the spectral check below is exact to 2.3e-4.  Bands guard against it growing.
		Check( worst <= m.rgbBand, std::string( "Pel vanishing-film residual within its pinned band: " ) + m.name );

		// Spectral path: per wavelength, the vanishing film equals a
		// conductor built from the SAME n(lambda), k(lambda) painters.
		const std::string specRef = std::string( "resid_specref_" ) + m.name;
		const std::string nName = filmName + "::tf_n", kName = filmName + "::tf_k";
		Check( (*job).AddGGXMaterial( specRef.c_str(), "resid_black", "resid_white", ".16", ".16",
			nName.c_str(), kName.c_str(), "conductor" ), "spectral reference registered" );
		RISE::IMaterial* filmMat = (*job).GetMaterials()->GetItem( filmName.c_str() );
		RISE::IMaterial* refMat = (*job).GetMaterials()->GetItem( specRef.c_str() );
		double worstNM = 0.0;
		if( filmMat && refMat ) {
			RISE::RayIntersectionGeometric ri = MakeProbe();
			for( double nm = 400.0; nm <= 720.0; nm += 20.0 ) {
				const double a = filmMat->GetBSDF()->valueNM( MirrorOut(), ri, nm );
				const double b = refMat->GetBSDF()->valueNM( MirrorOut(), ri, nm );
				worstNM = std::max( worstNM, b > 0 ? std::fabs( a / b - 1.0 ) : 1.0 );
			}
		}
		std::cout << "    " << m.name << " spectral worst |film/conductor - 1| = " << worstNM << std::endl;
		Check( worstNM < 2e-3, std::string( "spectral vanishing film equals the per-wavelength conductor: " ) + m.name );
	}
}

} // namespace

int Run()
{
	std::cout << "BlenderBridgeThinFilmDispersionTest" << std::endl;
	TestAbiVersionAndLayout();
	TestDielectricWithoutNewFieldsIsUnchanged();
	TestDispersionBuildsCauchyCurve();
	TestDispersionRejectsNonNumericIor();
	TestDielectricThinFilmIsArLayer();
	TestPbrWithoutFilmStaysPbr();
	TestPbrDielectricThinFilm();
	TestPbrConductorThinFilm();
	TestThinFilmMissingSubstrateFails();
	TestThinFilmComposesWithCoatAndEmission();
	TestLowAbbeInterpolationBound();
	TestNonPhysicalDispersionRefused();
	TestDispersiveDielectricWithEmission();
	TestThinFilmEmissionBakedWithoutWraps();
	TestThinFilmUnderSheen();
	TestThinFilmDielectricTintAndLiterals();
	TestVanishingFilmMetalKeepsColour();
	TestCyclesMetalEstimate();
	std::cout << ( g_checks - g_failures ) << " passed, " << g_failures << " failed" << std::endl;
	return g_failures == 0 ? 0 : 1;
}

} // namespace Suite_BlenderBridgeThinFilmDispersionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BlenderBridgeCoatTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeCoatTest] ---\n");
		const int rc = Suite_BlenderBridgeCoatTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeCoatTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeCoatNormalTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeCoatNormalTest] ---\n");
		const int rc = Suite_BlenderBridgeCoatNormalTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeCoatNormalTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeFabricTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeFabricTest] ---\n");
		const int rc = Suite_BlenderBridgeFabricTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeFabricTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeHairTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeHairTest] ---\n");
		const int rc = Suite_BlenderBridgeHairTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeHairTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeSSSTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeSSSTest] ---\n");
		const int rc = Suite_BlenderBridgeSSSTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeSSSTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeThinFilmDispersionTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeThinFilmDispersionTest] ---\n");
		const int rc = Suite_BlenderBridgeThinFilmDispersionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeThinFilmDispersionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BlenderBridgeMaterialsTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
