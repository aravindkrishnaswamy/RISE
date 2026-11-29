//////////////////////////////////////////////////////////////////////
//
//  GLTFMaterialImportTest.cpp
//  Consolidated glTF PBR material extension import tests (alpha, anisotropy, clearcoat, sheen).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iostream>
#include <fstream>
#include "TestTempDir.h"
#include "../src/Library/Job.h"
#include "../src/Library/Importers/GLTFSceneImporter.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include <sstream>
#include <string>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterImageWriter.h"
#include "../src/Library/Interfaces/IWriteBuffer.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/Math3D/VectorsOps.h"
#include "../src/Library/Utilities/Color/Color.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include <mutex>
#include <vector>
#include "../src/Library/Materials/CoatedMaterial.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Interfaces/ILogPriv.h"
#include "../src/Library/Interfaces/ILogPrinter.h"
#include "../src/Library/Materials/FabricMaterial.h"

// ============================================================================
//  Sub-suite: GLTFAlphaImportTest (from GLTFAlphaImportTest.cpp)
// ============================================================================
namespace Suite_GLTFAlphaImportTest {
// DL-214: import real RGBA glTF alpha into scalar material coverage.
using namespace RISE; using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
int Run(){
    Job* job=new Job();
    GLTFSceneImporter importer("scenes/Tests/Geometry/assets/AlphaBlendModeTest.glb");
    GLTFImportOptions options; options.namePrefix="alpha";
    Check(importer.IsValid() && importer.ImportScene(*job,options),"real Khronos alpha fixture imports");
    IMaterial* mats[6]={};
    for(int i=0;i<6;++i){mats[i]=job->GetMaterials()->GetItem(("alpha.mat."+std::to_string(i)).c_str());Check(mats[i]!=nullptr,"material registered");}
    if(mats[1]&&mats[2]&&mats[3]&&mats[4]&&mats[5]){
        Check(mats[1]->GetAlphaMode()==eAlphaBlend,"BLEND property installed");
        Check(mats[2]->GetAlphaMode()==eAlphaMask && mats[3]->GetAlphaMode()==eAlphaMask && mats[4]->GetAlphaMode()==eAlphaMask,"MASK properties installed");
        Check(mats[5]->GetAlphaMode()==eAlphaOpaque,"default OPAQUE ignores texture alpha");
        RasterizerState rast={0};RayIntersectionGeometric ri(Ray(Point3(0,0,1),Vector3(0,0,-1)),rast);
        bool correct=true,low=false,high=false,middle=false;
        for(int y=0;y<32;++y)for(int x=0;x<32;++x){
            ri.ptCoord=Point2((x+.5)/32.,(y+.5)/32.);
            const Scalar a=mats[1]->AlphaCoverage(ri);
            low|=a<.25;high|=a>.75;middle|=a>.25&&a<.75;
            correct &= mats[2]->AlphaCoverage(ri)==(a>=.25?1:0);
            correct &= mats[3]->AlphaCoverage(ri)==(a>=.75?1:0);
            correct &= mats[4]->AlphaCoverage(ri)==(a>=.5?1:0);
            correct &= mats[5]->AlphaCoverage(ri)==1;
        }
        Check(low&&middle&&high,"actual texture contains partial and endpoint coverage");
        Check(correct,"RGBA alpha stays linear and MASK uses explicit/default cutoffs");
    }
    const char* factors[]={"0.0000001","0.4999996","0.5000004"};
    const char* cutoffs[]={"0.00000005","0.4999998","0.5000002"};
    const Scalar expected[]={1,0,1};
    for(int i=0;i<3;++i) {
        const std::string path=RISE::TestSupport::ScratchPath("alpha-precision-"+std::to_string(i)+".gltf");
        { std::ofstream out(path);out<<"{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[]}],\"materials\":[{\"alphaMode\":\"MASK\",\"alphaCutoff\":"<<cutoffs[i]<<",\"pbrMetallicRoughness\":{\"baseColorFactor\":[1,1,1,"<<factors[i]<<"]}}]}"; }
        Job* tiny=new Job();GLTFSceneImporter probe(path.c_str());GLTFImportOptions opt;opt.namePrefix="precision";
        Check(probe.IsValid() && probe.ImportScene(*tiny,opt),"threshold-adjacent constant glTF imports");
        const IMaterial* m=tiny->GetMaterials()->GetItem("precision.mat.0");
        RayIntersectionGeometric ri(Ray(Point3(0,0,1),Vector3(0,0,-1)),nullRasterizerState);
        Check(m && m->AlphaCoverage(ri)==expected[i],"constant MASK preserves imported numerical precision");
        tiny->release();std::remove(path.c_str());
    }
    job->release();std::cout<<pass<<" passed / "<<fail<<" failed\n";return fail?1:0;
}

} // namespace Suite_GLTFAlphaImportTest

// ============================================================================
//  Sub-suite: GLTFAnisotropyRotationTest (from GLTFAnisotropyRotationTest.cpp)
// ============================================================================
namespace Suite_GLTFAnisotropyRotationTest {
//////////////////////////////////////////////////////////////////////
//
//  GLTFAnisotropyRotationTest.cpp - DL-17 regression (docs/DEBT_-
//    LEDGER.md, docs/CLOTH_FABRIC_DESIGN.md sec 15 item 12,
//    docs/GLTF_IMPORT.md).
//
//  glTF PER-TEXEL `anisotropy_rotation` (the direction encoded in the
//  KHR_materials_anisotropy texture's R/G channels) used to be DROPPED
//  at import -- the importer read only the texture's B channel
//  (strength) and applied the material's SCALAR anisotropyRotation
//  uniformly, logging once that the per-pixel direction was ignored.
//
//  Fixture: a hand-built, in-memory glTF document (written to TMPDIR
//  at test time, matching GLTFClearcoatImportTest.cpp's own pattern) --
//  a two-triangle quad with ONE material carrying `pbrMetallicRoughness`
//  + `KHR_materials_anisotropy`, whose `anisotropyTexture` is a REAL
//  8x1 PNG (built with RISE's own raster-image + PNG writer, exactly
//  like ScalarTexturePainterTest.cpp's WriteTempPNG) whose LEFT HALF
//  (columns 0-3) and RIGHT HALF (columns 4-7) encode two DIFFERENT
//  known rotations (8-wide, not 2, to clear BilinRasterImageAccessor's
//  half-texel sampling bias -- see WriteAnisotropyTexturePNG's comment):
//    left half:  direction (1, 0)  -> encoded R=1.0, G=0.5 -> angle 0
//    right half: direction (0, 1)  -> encoded R=0.5, G=1.0 -> angle pi/2
//  B (strength) = 1.0 at both texels; A = 1.0.  No UV-transform, no
//  wrap -- the importer's default REPEAT/clamp handling is irrelevant
//  here since we probe the resulting painter graph directly at chosen
//  `ptCoord`s rather than rendering, matching FabricMaterialChunkTest.-
//  cpp / GLTFClearcoatImportTest.cpp's own "probe the live objects"
//  idiom (materials import through Job:: calls, not scene-language
//  text the CST document carries).
//
//  What this proves:
//    A  the fixture imports and derives (parser plumbing intact).
//    B  the imported material's GGX base has a live, non-null
//       `tangent_rotation_scalar` -- MONEY: the DL-16 scalar-pipe slot
//       is actually reachable from the glTF path now, not just the
//       ggx_material chunk syntax.
//    C  MONEY (the actual DL-17 fix): probing that painter at UVs
//       landing in the left half vs the right half yields DIFFERENT
//       rotation angles -- 0 and pi/2 respectively -- i.e. the
//       rotation is genuinely PER-TEXEL, not the uniform scalar
//       fallback (which would read the SAME value everywhere).
//    D  the additive scalar `anisotropyRotation` term composes:
//       repeating with a non-zero scalar term shifts BOTH probed
//       angles by exactly that constant.
//    E  render-level: the two halves of the quad, sampled through
//       the live GGXBRDF, produce DIFFERENT anisotropic highlights
//       at the two texels' rotations.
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

	void Check( bool ok, const std::string& what )
	{
		if( ok ) { ++s_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else     { ++s_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	std::string TempDir()
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
		return dir;
	}

	static const double kPI = 3.14159265358979323846;

	//! Builds an 8x1 anisotropy-direction texture: the LEFT HALF (columns
	//! 0-3) encodes angle 0 (direction (1,0)), the RIGHT HALF (columns
	//! 4-7) encodes angle pi/2 (direction (0,1)).  Rec709RGB_Linear --
	//! verbatim store, matching GLTFSceneImporter's
	//! TextureColorSpace("anisotropy") == Rec709RGB_Linear.
	//!
	//! WHY 8 WIDE, NOT 2: `BilinRasterImageAccessor::GetPel` maps a UV
	//! to a continuous pixel coordinate via `wrapped*W + 0.5` (a half-
	//! texel bias) and then pre-clamps to `[0, W-1]` -- documented in
	//! that file as deliberate ("do not fix") -- so any wrapped UV above
	//! `1 - 1.5/W` pins to the LAST texel.  At `W=2` that threshold is
	//! 0.25: nearly the WHOLE [0,1) UV range reads the last texel flat,
	//! leaving only a razor-thin sliver near U=0 to read the first.  A
	//! width of 8 pushes that threshold to 0.8125, giving each half a
	//! wide, stable plateau a probe can land on without hand-tuning to
	//! the accessor's exact half-texel convention.
	std::string WriteAnisotropyTexturePNG( const std::string& path )
	{
		IRasterImage* img = 0;
		RISE_API_CreateRISEColorRasterImage( &img, 8, 1, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		// Left half: dir=(1,0) -> R=(1+1)/2=1.0, G=(0+1)/2=0.5
		for( unsigned int x = 0; x < 4; ++x ) {
			img->SetPEL( x, 0, RISEColor( RISEPel( 1.0, 0.5, 1.0 ), 1.0 ) );
		}
		// Right half: dir=(0,1) -> R=(0+1)/2=0.5, G=(1+1)/2=1.0
		for( unsigned int x = 4; x < 8; ++x ) {
			img->SetPEL( x, 0, RISEColor( RISEPel( 0.5, 1.0, 1.0 ), 1.0 ) );
		}

		IWriteBuffer* buf = 0;
		RISE_API_CreateDiskFileWriteBuffer( &buf, path.c_str() );

		IRasterImageWriter* writer = 0;
		RISE_API_CreatePNGWriter( &writer, *buf, 8, eColorSpace_Rec709RGB_Linear );

		img->DumpImage( writer );

		if( writer ) writer->release();
		if( buf )    buf->release();
		if( img )    img->release();
		return path;
	}

	//! Hand-built glTF JSON: a two-triangle quad (position/normal/UV0,
	//! same geometry as GLTFClearcoatImportTest.cpp's ClearcoatQuad.gltf
	//! plus a TEXCOORD_0 accessor/bufferView so the anisotropy texture
	//! has UVs to sample) with one material carrying
	//! `KHR_materials_anisotropy` (`anisotropyRotation` = `scalarRotation`,
	//! `anisotropyTexture` -> the PNG built above).
	//!
	//! Buffer layout (float32 unless noted): 4 x VEC3 POSITION (48B),
	//! 4 x VEC3 NORMAL (48B), 4 x VEC2 TEXCOORD_0 (32B),
	//! 6 x uint16 indices (12B, padded to 4-byte alignment by the
	//! bufferView after it -- there is none, so no padding needed here
	//! since it's the LAST view).  All are the SAME 4 corners as
	//! ClearcoatQuad.gltf: (-1,-1,0) (1,-1,0) (1,1,0) (-1,1,0), normal
	//! (0,0,1), UVs (0,0) (1,0) (1,1) (0,1), indices 0,1,2 0,2,3.
	std::string WriteAnisotropyQuadGltf( const std::string& gltfPath, const std::string& pngBasename,
	                                       double scalarRotationRadians )
	{
		std::ostringstream j;
		j << "{\n"
		  << " \"asset\": { \"version\": \"2.0\", \"generator\": \"RISE hand-authored fixture (GLTFAnisotropyRotationTest)\" },\n"
		  << " \"extensionsUsed\": [ \"KHR_materials_anisotropy\" ],\n"
		  << " \"scene\": 0,\n"
		  << " \"scenes\": [ { \"nodes\": [ 0 ] } ],\n"
		  << " \"nodes\": [ { \"mesh\": 0 } ],\n"
		  << " \"meshes\": [ { \"primitives\": [ { \"attributes\": { \"POSITION\": 0, \"NORMAL\": 1, \"TEXCOORD_0\": 2 }, \"indices\": 3, \"material\": 0, \"mode\": 4 } ] } ],\n"
		  << " \"materials\": [ {\n"
		  << "   \"name\": \"aniso_quad\",\n"
		  << "   \"pbrMetallicRoughness\": { \"baseColorFactor\": [0.6,0.6,0.6,1.0], \"metallicFactor\": 1.0, \"roughnessFactor\": 0.05 },\n"
		  << "   \"extensions\": { \"KHR_materials_anisotropy\": {\n"
		  << "     \"anisotropyStrength\": 0.9,\n"
		  << "     \"anisotropyRotation\": " << scalarRotationRadians << ",\n"
		  << "     \"anisotropyTexture\": { \"index\": 0 }\n"
		  << "   } }\n"
		  << " } ],\n"
		  << " \"textures\": [ { \"source\": 0 } ],\n"
		  << " \"images\": [ { \"uri\": \"" << pngBasename << "\" } ],\n"
		  << " \"accessors\": [\n"
		  << "  { \"bufferView\": 0, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC3\", \"min\": [-1.0,-1.0,0.0], \"max\": [1.0,1.0,0.0] },\n"
		  << "  { \"bufferView\": 1, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC3\" },\n"
		  << "  { \"bufferView\": 2, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC2\" },\n"
		  << "  { \"bufferView\": 3, \"componentType\": 5123, \"count\": 6, \"type\": \"SCALAR\" }\n"
		  << " ],\n"
		  << " \"bufferViews\": [\n"
		  << "  { \"buffer\": 0, \"byteOffset\": 0,  \"byteLength\": 48, \"target\": 34962 },\n"
		  << "  { \"buffer\": 0, \"byteOffset\": 48, \"byteLength\": 48, \"target\": 34962 },\n"
		  << "  { \"buffer\": 0, \"byteOffset\": 96, \"byteLength\": 32, \"target\": 34962 },\n"
		  << "  { \"buffer\": 0, \"byteOffset\": 128, \"byteLength\": 12, \"target\": 34963 }\n"
		  << " ],\n"
		  // Positions (-1,-1,0)(1,-1,0)(1,1,0)(-1,1,0) + Normals (0,0,1)x4 +
		  // UVs (0,0)(1,0)(1,1)(0,1) + indices 0,1,2,0,2,3 -- same base64
		  // payload construction as ClearcoatQuad.gltf's positions/normals,
		  // with a UV block and matching indices appended.  Generated once
		  // (not hand-typed) via a small Python one-liner encoding the raw
		  // float32/uint16 bytes; verified to decode back to the values
		  // above.
		  << " \"buffers\": [ { \"byteLength\": 140, \"uri\": \"data:application/octet-stream;base64,"
		  << "AACAvwAAgL8AAAAAAACAPwAAgL8AAAAAAACAPwAAgD8AAAAAAACAvwAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"
		  << "AAAAAAAAAAAAAIA/AAAAAAAAgD8AAIA/AAAAAAAAgD8AAAEAAgAAAAIAAwA=\" } ]\n"
		  << "}\n";

		std::ofstream o( gltfPath.c_str(), std::ios::binary | std::ios::trunc );
		o << j.str();
		o.close();
		return gltfPath;
	}

	Job* LoadGltfScene( const std::string& gltfPath, const char* prefix )
	{
		std::ostringstream o;
		o << "RISE ASCII SCENE 7\n"
		  << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		  << "pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		  << "film\n{\n\twidth 16\n\theight 16\n}\n\n"
		  << "pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		  << "directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.3 0.4 1.0\n}\n\n"
		  << "gltf_import\n{\n\tfile " << gltfPath << "\n\tname_prefix " << prefix << "\n}\n\n";

		const std::string scenePath = TempDir() + "rise_anisorot_" + prefix + ".RISEscene";
		{ std::ofstream f( scenePath.c_str(), std::ios::binary | std::ios::trunc ); f << o.str(); }

		Job* job = new Job();
		if( !job->LoadAsciiSceneViaCst( scenePath.c_str() ) ) {
			job->release();
			return nullptr;
		}
		return job;
	}

	//! A fixed shading point + probe at a chosen ptCoord, mirroring
	//! FabricMaterialChunkTest.cpp / GGXTangentRotationScalarTest.cpp's
	//! MakeProbe idiom.
	RayIntersectionGeometric MakeProbeAt( double u, double v )
	{
		const double th = 35.0 * kPI / 180.0;
		const Vector3 inDir( sin(th), 0, -cos(th) );
		Ray inRay( Point3( sin(th), 0, 1.0 ), inDir );
		RasterizerState rs = { 0, 0 };
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = 1.0;
		ri.ptIntersection = Point3( 0, 0, 0 );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = ri.vNormal;
		ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
		ri.ptCoord = Point2( u, v );
		return ri;
	}

	Vector3 OutgoingProbeDir()
	{
		const double th2 = 20.0 * kPI / 180.0;
		const double phi2 = 55.0 * kPI / 180.0;
		return Vector3Ops::Normalize( Vector3( sin(th2)*cos(phi2), sin(th2)*sin(phi2), cos(th2) ) );
	}

	//! Wraps angle differences into (-pi, pi] so an atan2 result of, say,
	//! -0.0000001 compares cleanly against an authored 0.0.
	double AngleDiff( double a, double b )
	{
		double d = a - b;
		while( d > kPI )  d -= 2*kPI;
		while( d < -kPI ) d += 2*kPI;
		return d;
	}
}

static void RunFixture( double scalarRotationRadians, const char* tag )
{
	std::printf( "-- DL-17 glTF per-texel anisotropy rotation (scalar term = %.4f) --\n", scalarRotationRadians );

	const std::string pngPath = TempDir() + "rise_anisorot_" + tag + ".png";
	WriteAnisotropyTexturePNG( pngPath );
	// The .gltf's image `uri` is resolved relative to the .gltf's own
	// directory -- both files live in TMPDIR, so the basename suffices.
	const std::string pngBasename = pngPath.substr( pngPath.find_last_of( '/' ) + 1 );

	const std::string gltfPath = TempDir() + "rise_anisorot_" + tag + ".gltf";
	WriteAnisotropyQuadGltf( gltfPath, pngBasename, scalarRotationRadians );

	Job* job = LoadGltfScene( gltfPath, tag );
	Check( job != nullptr, "A: the anisotropy-texture glTF fixture imports and derives" );
	if( !job ) { return; }

	// GLTFSceneImporter::MaterialName( prefix, idx ) = "<prefix>.mat.<idx>".
	IMaterial* mat = job->GetMaterials()->GetItem( ( std::string( tag ) + ".mat.0" ).c_str() );
	GGXMaterial* ggx = mat ? dynamic_cast<GGXMaterial*>( mat ) : nullptr;
	Check( ggx != nullptr,
		"the imported material resolves to a live GGXMaterial (pbr_metallic_roughness "
		"-> GGX at scene-build time)" );
	if( ggx ) {
		const IScalarPainter* rotPainter = ggx->GetTangentRotationScalar();
		Check( rotPainter != nullptr,
			"B MONEY: the imported GGX carries a live tangent_rotation_scalar -- the DL-16 "
			"scalar-pipe slot is reachable from the glTF import path" );

		if( rotPainter ) {
			const RayIntersectionGeometric probe0 = MakeProbeAt( 0.25, 0.5 );	// texel (0, *) CENTER -> R=1.0
			const RayIntersectionGeometric probe1 = MakeProbeAt( 0.75, 0.5 );	// texel (1, *) CENTER -> R=0.5

			const double angle0 = rotPainter->GetValuesAt( probe0 ).v[0];
			const double angle1 = rotPainter->GetValuesAt( probe1 ).v[0];
			std::printf( "     angle at texel 0 (expect %.6f + scalar) = %.6f\n", 0.0, angle0 );
			std::printf( "     angle at texel 1 (expect %.6f + scalar) = %.6f\n", kPI/2.0, angle1 );

			// 8-bit PNG quantization (1/255 per channel) propagates through atan2 to
			// up to a few thousandths of a radian -- loosened from an exact
			// comparison accordingly, still two orders of magnitude tighter than
			// the pi/2 (1.57 rad) gap between the two texels' rotations.
			Check( std::fabs( AngleDiff( angle0, 0.0 + scalarRotationRadians ) ) < 0.02,
				"C MONEY: texel (0,*)'s rotation reads back atan2(dir)=0 + the scalar term" );
			Check( std::fabs( AngleDiff( angle1, kPI/2.0 + scalarRotationRadians ) ) < 0.02,
				"C MONEY: texel (1,*)'s rotation reads back atan2(dir)=pi/2 + the scalar term" );
			Check( std::fabs( AngleDiff( angle0, angle1 ) ) > 0.5,
				"C MONEY: the two texels give GENUINELY DIFFERENT rotations -- per-texel, "
				"not the pre-fix uniform-scalar fallback (which would read identically at "
				"both probes)" );
		}

		// E: render-level -- the BSDF value at the two texels' rotations
		// must differ under a fixed (in, out) pair, exactly like DL-16's
		// own render-parity row confirms rotation actually matters here.
		{
			const RayIntersectionGeometric probe0 = MakeProbeAt( 0.25, 0.5 );
			const RayIntersectionGeometric probe1 = MakeProbeAt( 0.75, 0.5 );
			const Vector3 wo = OutgoingProbeDir();
			IBSDF* bsdf = ggx->GetBSDF();
			const RISEPel v0 = bsdf->value( wo, probe0 );
			const RISEPel v1 = bsdf->value( wo, probe1 );
			Check( std::fabs( v0[0] - v1[0] ) > 1e-6 || std::fabs( v0[1] - v1[1] ) > 1e-6,
				"E MONEY: the two texels' different per-texel rotations produce a genuinely "
				"different anisotropic BSDF value at a fixed (in, out) direction pair" );
		}
	}

	job->release();
}

int Run()
{
	std::printf( "===== DL-17 glTF per-texel anisotropy rotation test =====\n" );
	RunFixture( 0.0, "zero" );
	RunFixture( 0.2, "offset" );	// D: the additive scalar term composes with the per-texel direction
	std::printf( "\n%d passed, %d failed\n", s_pass, s_fail );
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_GLTFAnisotropyRotationTest

// ============================================================================
//  Sub-suite: GLTFClearcoatImportTest (from GLTFClearcoatImportTest.cpp)
// ============================================================================
namespace Suite_GLTFClearcoatImportTest {
//////////////////////////////////////////////////////////////////////
//
//  GLTFClearcoatImportTest.cpp - docs/WETNESS_COAT_DESIGN.md sec 13
//    Phase 2 item 9 (2026-09-01) regression: KHR_materials_clearcoat
//    now imports onto `coated_material` instead of warn-and-skip.
//
//  Fixture: scenes/Tests/Geometry/assets/ClearcoatQuad.gltf, a small
//  hand-authored (not third-party Khronos-corpus) JSON glTF -- a single
//  two-triangle quad with an embedded data-URI buffer and ONE material
//  carrying `pbrMetallicRoughness` + `KHR_materials_clearcoat`
//  (clearcoatFactor 1.0, clearcoatRoughnessFactor 0.3).  Self-contained:
//  no external .bin, no RISE_MEDIA_PATH beyond the repo-root convention
//  every other GLTF test here already uses.
//
//  The imported material is a LIVE object built directly through the
//  Job:: API (Job::AddCoatedMaterial / Job::AddPBRMetallicRoughnessMaterial),
//  not a CST chunk the document text carries -- `gltf_import` stays a
//  single chunk in the scene text regardless of how many materials it
//  synthesizes underneath.  So this test reads the live material
//  manager (CoatedMaterialChunkTest.cpp's own idiom: `dynamic_cast` to
//  confirm the concrete C++ type, not string-matching), not
//  `AgentSession::ReadDocument()`.
//
//  What this proves, per the exit gate ("a clearcoat glTF scene
//  renders NON-BLACK"):
//    A  the imported material is a `CoatedMaterial`, not a bare GGX --
//       the layer actually landed, not a silent warn-and-skip;
//    B  its base is a `GGXMaterial` -- `pbr_metallic_roughness_material`
//       resolves to one at scene-build time, and that is exactly what
//       `CoatedMaterial::IsSupportedSubstrate` allowlists it for;
//    C  `coat_weight`/`coat_roughness` read back the authored
//       clearcoat_factor (1.0) and clearcoat_roughness_factor SQUARED
//       (0.3^2 = 0.09) -- the perceptual-roughness -> GGX-alpha
//       conversion item 9 is required to apply, not the raw 0.3;
//    D  the imported scene DERIVES and RENDERS NON-BLACK.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

//! P2-2 regression harness (2026-09-01 review round): captures log lines
//! containing `needle` -- ProceduralMeshTest.cpp's own `SkinLogCapture`
//! idiom ("the diagnostic IS the feature; the log is where it lands").
//! Never removed from the global log's printer list -- this is a short-
//! lived, one-test-per-process binary, the same convention that file's
//! captures use.
class NeedleLogCapture : public virtual RISE::ILogPrinter, public virtual RISE::Implementation::Reference
{
public:
	explicit NeedleLogCapture( std::string needle ) : mNeedle( std::move( needle ) ) {}
	void Print( const RISE::LogEvent& event ) override
	{
		const std::string msg( event.szMessage );
		if( msg.find( mNeedle ) != std::string::npos ) {
			std::lock_guard<std::mutex> lk( mMutex );
			mMatches.push_back( msg );
		}
	}
	void Flush() override {}
	int MatchCount() const { std::lock_guard<std::mutex> lk( mMutex ); return (int)mMatches.size(); }
protected:
	~NeedleLogCapture() override {}
private:
	std::string                mNeedle;
	mutable std::mutex         mMutex;
	std::vector<std::string>   mMatches;
};

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

//! A fixed, otherwise-inert shading point -- `CoatedMaterialChunkTest.cpp`'s
//! own MakeProbe idiom, only the pieces `IScalarPainter::GetValuesAt`
//! actually reads matter for a UniformScalarPainter (the concrete type
//! Job::AddCoatedMaterial resolves an inline numeric literal into).
static RayIntersectionGeometric MakeProbe()
{
	Ray inRay( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) );
	RasterizerState rs = { 0, 0 };
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.ptCoord = Point2( 0.5, 0.5 );
	return ri;
}

static void TestBasicClearcoatImport()
{
	std::printf( "-- basic clearcoat import (A/B/C/D) --\n" );

	const char* kFixture = "scenes/Tests/Geometry/assets/ClearcoatQuad.gltf";

	std::string body =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.3 0.4 1.0\n}\n\n"
		"gltf_import\n{\n\tfile " + std::string( kFixture ) + "\n\tname_prefix cc\n}\n\n";

	const std::string tmp = TempPath( "gltf_clearcoat.RISEscene" );
	{ std::ofstream o( tmp.c_str(), std::ios::binary ); o << body; }

	Job* pJob = new Job();
	const bool loaded = pJob->LoadAsciiSceneViaCst( tmp.c_str() );
	Check( loaded, "the clearcoat fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/ClearcoatQuad.gltf committed, and is "
	               "the test running from the repo root?" );
	if( !loaded ) { pJob->release(); std::remove( tmp.c_str() ); return; }

	// GLTFSceneImporter::MaterialName( prefix, idx ) = "<prefix>.mat.<idx>".
	// One material in the fixture, prefix "cc" from `name_prefix cc` above.
	IMaterial* mat = pJob->GetMaterials()->GetItem( "cc.mat.0" );
	Check( mat != nullptr, "the imported material `cc.mat.0` is registered" );

	CoatedMaterial* coated = mat ? dynamic_cast<CoatedMaterial*>( mat ) : nullptr;
	Check( coated != nullptr,
	       "A MONEY: the imported clearcoat material is a live `CoatedMaterial` -- item 9's "
	       "re-target actually fired, not a silent warn-and-skip that leaves a bare GGX" );

	if( coated ) {
		GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &coated->GetBase() ) );
		Check( base != nullptr,
		       "B: the coated material's `base` is a `GGXMaterial` -- "
		       "`pbr_metallic_roughness_material` resolves to one at scene-build time, and "
		       "that is exactly the substrate CoatedMaterial::IsSupportedSubstrate allowlists" );

		const RayIntersectionGeometric probe = MakeProbe();
		const double coatWeight = coated->GetCoatWeight().GetValuesAt( probe ).v[0];
		Check( std::fabs( coatWeight - 1.0 ) < 1e-6,
		       "C MONEY: coat_weight reads back the authored clearcoat_factor (1.0) -- got " +
		       std::to_string( coatWeight ) );

		const double coatRough = coated->GetCoatRoughness().GetValuesAt( probe ).v[0];
		Check( std::fabs( coatRough - 0.09 ) < 1e-6,
		       "C MONEY: coat_roughness reads back clearcoat_roughness_factor SQUARED "
		       "(0.3^2 = 0.09), the perceptual-roughness -> GGX-alpha conversion item 9 "
		       "requires -- NOT the raw 0.3 -- got " + std::to_string( coatRough ) );

		const double coatIor = coated->GetCoatIOR().GetValuesAt( probe ).v[0];
		Check( std::fabs( coatIor - 1.5 ) < 1e-6,
		       "C: coat_ior is fixed at 1.5 per the glTF KHR_materials_clearcoat spec "
		       "(it carries no IOR field of its own) -- got " + std::to_string( coatIor ) );
	}

	// ---- D: the imported scene derives and renders non-black.
	Check( pJob->GetScene() != nullptr, "D: the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "D: the clearcoat scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "D MONEY: the clearcoat glTF scene renders NON-BLACK (the exit-gate's own numeric claim)" );
		sess.reset();
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//! P2-2 regression (2026-09-01 review round): clearcoat combined with
//! `KHR_materials_unlit` on the SAME material registers as a
//! `LambertianLuminaireMaterial`, not a PBR/GGX base -- `coated_material`'s
//! substrate allowlist correctly refuses a luminaire (coating a light
//! source is not a modelled configuration), so the clearcoat layer must be
//! DROPPED for this combination.  Before the fix this drop was silent (the
//! diff that re-targeted clearcoat onto `coated_material` deleted the
//! previously-unconditional warn-and-skip without restoring it on this
//! branch); this test proves both halves: (a) the material still imports
//! cleanly as the unlit fallback, not a crash or a refused import, and
//! (b) the drop is SAID -- a warning naming the material and the
//! combination is actually logged, not silently swallowed.
static void TestClearcoatSkippedOnUnlit()
{
	std::printf( "-- P2-2: clearcoat + unlit warns and skips, not silent --\n" );

	const char* kFixture = "scenes/Tests/Geometry/assets/ClearcoatUnlitQuad.gltf";
	std::string body =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.3 0.4 1.0\n}\n\n"
		"gltf_import\n{\n\tfile " + std::string( kFixture ) + "\n\tname_prefix ccu\n}\n\n";

	const std::string tmp = TempPath( "gltf_clearcoat_unlit.RISEscene" );
	{ std::ofstream o( tmp.c_str(), std::ios::binary ); o << body; }

	NeedleLogCapture* pWarnLog = new NeedleLogCapture( "declares KHR_materials_clearcoat" );
	RISE::GlobalLogPriv()->AddPrinter( pWarnLog );

	Job* pJob = new Job();
	const bool loaded = pJob->LoadAsciiSceneViaCst( tmp.c_str() );
	Check( loaded, "the clearcoat+unlit fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/ClearcoatUnlitQuad.gltf committed?" );
	if( loaded ) {
		IMaterial* mat = pJob->GetMaterials()->GetItem( "ccu.mat.0" );
		Check( mat != nullptr, "the imported material `ccu.mat.0` is registered despite the "
		                       "clearcoat+unlit combination" );
		if( mat ) {
			Check( dynamic_cast<CoatedMaterial*>( mat ) == nullptr,
			       "P2-2 MONEY: the material is NOT a CoatedMaterial -- clearcoat correctly did NOT "
			       "wrap the unlit luminaire fallback (coating a luminaire is not a modelled "
			       "configuration)" );
		}
		Check( pWarnLog->MatchCount() >= 1,
		       "P2-2 MONEY: the drop was SAID -- a warning naming the clearcoat+unlit combination "
		       "was actually logged, not silently swallowed" );
	}
	if( pJob ) pJob->release();
	std::remove( tmp.c_str() );
}

//! P1 fix sibling (post-DL-18-review, 2026-09-17): the same
//! substrate-emitter-refusal bug pattern DL-18's own sheen fix hit
//! (docs/GLTF_IMPORT.md §15) was ALSO latent here -- clearcoat's PBR
//! base baked `emissivePainter` in unconditionally, and
//! `CoatedMaterial::IsSupportedSubstrate` refuses a substrate with a
//! non-null `GetEmitter()` the exact same way
//! `FabricMaterial::IsSupportedSubstrate` does.  KHR_materials_clearcoat
//! combined with a non-black emissiveFactor on the SAME material used
//! to fail `AddCoatedMaterial` outright.  Proves the fix keeps BOTH:
//! the final material carries a real emitter (via
//! `AddLambertianLuminaireMaterial`) wrapping a genuine `CoatedMaterial`
//! layer, whose own PBR base carries no emitter.
static void TestClearcoatWithEmissionCombines()
{
	std::printf( "-- clearcoat + emission on the same material: keep BOTH (P1 fix) --\n" );

	const char* kFixture = "scenes/Tests/Geometry/assets/ClearcoatEmissiveQuad.gltf";
	std::string body =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.3 0.4 1.0\n}\n\n"
		"gltf_import\n{\n\tfile " + std::string( kFixture ) + "\n\tname_prefix cce\n}\n\n";

	const std::string tmp = TempPath( "gltf_clearcoat_emissive.RISEscene" );
	{ std::ofstream o( tmp.c_str(), std::ios::binary ); o << body; }

	Job* pJob = new Job();
	const bool loaded = pJob->LoadAsciiSceneViaCst( tmp.c_str() );
	Check( loaded, "the clearcoat+emissive fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/ClearcoatEmissiveQuad.gltf committed?" );
	if( !loaded ) { pJob->release(); std::remove( tmp.c_str() ); return; }

	IMaterial* mat = pJob->GetMaterials()->GetItem( "cce.mat.0" );
	Check( mat != nullptr, "the imported material `cce.mat.0` is registered "
	                       "(pre-fix, add_material failed outright for this combination)" );

	if( mat ) {
		Check( mat->GetEmitter() != nullptr,
		       "MONEY: the final material has a real emitter -- emission was NOT dropped" );

		LambertianLuminaireMaterial* lum = dynamic_cast<LambertianLuminaireMaterial*>( mat );
		Check( lum != nullptr,
		       "MONEY: the final material is a `LambertianLuminaireMaterial` -- the outer "
		       "emissive wrapper the fix re-attaches once the coated wrap is a legal substrate" );

		Check( dynamic_cast<CoatedMaterial*>( mat ) == nullptr,
		       "the final material is NOT itself a CoatedMaterial -- that lives one layer down" );
	}

	IMaterial* coatedMat = pJob->GetMaterials()->GetItem( "cce.mat.0__cc_emit_base" );
	CoatedMaterial* coated = coatedMat ? dynamic_cast<CoatedMaterial*>( coatedMat ) : nullptr;
	Check( coated != nullptr,
	       "MONEY: the clearcoat layer is registered under the `__cc_emit_base` intermediate "
	       "name and IS a live CoatedMaterial -- the clearcoat lobe really landed" );
	if( coated ) {
		Check( coated->GetEmitter() == nullptr,
		       "the clearcoat layer itself carries NO emitter -- a legal coated_material "
		       "result, not itself the luminaire" );

		GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &coated->GetBase() ) );
		Check( base != nullptr, "the coated material's base is a GGXMaterial" );
		Check( base != nullptr && base->GetEmitter() == nullptr,
		       "MONEY: the PBR base does NOT carry the emitter -- it stays a legal "
		       "coated_material substrate (CoatedMaterial::IsSupportedSubstrate refuses "
		       "GetEmitter() != 0)" );

		const RayIntersectionGeometric probe = MakeProbe();
		const double coatWeight = coated->GetCoatWeight().GetValuesAt( probe ).v[0];
		Check( std::fabs( coatWeight - 1.0 ) < 1e-6,
		       "the clearcoat layer still reads back the authored clearcoat_factor (1.0) with "
		       "emission also present" );
	}

	Check( pJob->GetScene() != nullptr, "the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "the clearcoat+emissive scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "the clearcoat+emissive glTF scene renders NON-BLACK" );
		sess.reset();
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

int Run()
{
	std::printf( "=== GLTFClearcoatImportTest ===\n" );
	TestBasicClearcoatImport();
	TestClearcoatSkippedOnUnlit();
	TestClearcoatWithEmissionCombines();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_GLTFClearcoatImportTest

// ============================================================================
//  Sub-suite: GLTFSheenImportTest (from GLTFSheenImportTest.cpp)
// ============================================================================
namespace Suite_GLTFSheenImportTest {
//////////////////////////////////////////////////////////////////////
//
//  GLTFSheenImportTest.cpp - docs/CLOTH_FABRIC_DESIGN.md §7(B) / §14
//    regression: KHR_materials_sheen now imports onto `fabric_material`
//    instead of warn-and-skip, mirroring GLTFClearcoatImportTest.cpp's
//    `KHR_materials_clearcoat` -> `coated_material` coverage.
//
//  Fixtures (hand-authored, not third-party Khronos-corpus):
//    scenes/Tests/Geometry/assets/SheenQuad.gltf -- pbrMetallicRoughness
//      + KHR_materials_sheen (sheenColorFactor [0.9,0.6,0.1],
//      sheenRoughnessFactor 0.3), no textures.
//    scenes/Tests/Geometry/assets/SheenRoughnessTextureQuad.gltf --
//      sheenColorFactor [1,1,1] (white, no colour-factor scaling to
//      confound the readback) + sheenRoughnessFactor 1.0 +
//      sheenRoughnessTexture pointing at SheenRoughnessAlpha.png (a
//      2x2 RGBA PNG, alpha = 128 everywhere) -- exercises the ALPHA-
//      channel routing (`sheenRoughness = sheenRoughnessFactor *
//      texture.a`, per the KHR_materials_sheen spec).
//    scenes/Tests/Geometry/assets/ClearcoatSheenQuad.gltf -- BOTH
//      KHR_materials_clearcoat and KHR_materials_sheen on the same
//      material: proves a `coated_material` now composes OVER the
//      `fabric_material` sheen result (DL-23, docs/DEBT_LEDGER.md,
//      closed 2026-09-14, lifted `coated_material`'s substrate-allowlist
//      refusal of a `FabricMaterial`), matching glTF's own base -> sheen
//      -> clearcoat layer order, instead of the old sheen-wins /
//      clearcoat-warn-and-skip behaviour.
//    scenes/Tests/Geometry/assets/SheenOnlyOfClearcoatSheenQuad.gltf --
//      a render-only CONTROL: byte-identical geometry/base-color/sheen
//      to ClearcoatSheenQuad.gltf with KHR_materials_clearcoat omitted,
//      isolating the coat lobe's own contribution in the A/B render
//      comparison below.
//
//  The imported material is a LIVE object built directly through the
//  Job:: API (Job::AddFabricMaterial / Job::AddPBRMetallicRoughnessMaterial),
//  read back via `dynamic_cast` to the concrete C++ type -- the same
//  idiom GLTFClearcoatImportTest.cpp / CoatedMaterialChunkTest.cpp use.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

//! GLTFClearcoatImportTest.cpp's own idiom: capture log lines containing
//! `needle` -- "the diagnostic IS the feature; the log is where it lands".
class NeedleLogCapture : public virtual RISE::ILogPrinter, public virtual RISE::Implementation::Reference
{
public:
	explicit NeedleLogCapture( std::string needle ) : mNeedle( std::move( needle ) ) {}
	void Print( const RISE::LogEvent& event ) override
	{
		const std::string msg( event.szMessage );
		if( msg.find( mNeedle ) != std::string::npos ) {
			std::lock_guard<std::mutex> lk( mMutex );
			mMatches.push_back( msg );
		}
	}
	void Flush() override {}
	int MatchCount() const { std::lock_guard<std::mutex> lk( mMutex ); return (int)mMatches.size(); }
protected:
	~NeedleLogCapture() override {}
private:
	std::string                mNeedle;
	mutable std::mutex         mMutex;
	std::vector<std::string>   mMatches;
};

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

//! GLTFClearcoatImportTest.cpp's own MakeProbe idiom -- a fixed, otherwise-
//! inert shading point; only the pieces `IScalarPainter`/`IPainter`
//! `GetValuesAt`/`GetColor` actually read for a uniform/constant painter
//! matter here.
static RayIntersectionGeometric MakeProbe()
{
	Ray inRay( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) );
	RasterizerState rs = { 0, 0 };
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.ptCoord = Point2( 0.5, 0.5 );
	return ri;
}

static bool LoadFixture( Job*& pJob, const char* fixture, const char* prefix, const char* tmpName )
{
	std::string body =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.3 0.4 1.0\n}\n\n"
		"gltf_import\n{\n\tfile " + std::string( fixture ) + "\n\tname_prefix " + std::string( prefix ) + "\n}\n\n";

	const std::string tmp = TempPath( tmpName );
	{ std::ofstream o( tmp.c_str(), std::ios::binary ); o << body; }

	pJob = new Job();
	const bool loaded = pJob->LoadAsciiSceneViaCst( tmp.c_str() );
	std::remove( tmp.c_str() );
	return loaded;
}

//! Basic sheen import: sheenColorFactor + sheenRoughnessFactor, no textures.
static void TestBasicSheenImport()
{
	std::printf( "-- basic sheen import (fabric_material, sheen_color, sheen_roughness) --\n" );

	Job* pJob = nullptr;
	const bool loaded = LoadFixture( pJob, "scenes/Tests/Geometry/assets/SheenQuad.gltf",
	                                  "sh", "gltf_sheen_basic.RISEscene" );
	Check( loaded, "the sheen fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/SheenQuad.gltf committed, and is the test "
	               "running from the repo root?" );
	if( !loaded ) { if( pJob ) pJob->release(); return; }

	// GLTFSceneImporter::MaterialName( prefix, idx ) = "<prefix>.mat.<idx>".
	IMaterial* mat = pJob->GetMaterials()->GetItem( "sh.mat.0" );
	Check( mat != nullptr, "the imported material `sh.mat.0` is registered" );

	FabricMaterial* fabric = mat ? dynamic_cast<FabricMaterial*>( mat ) : nullptr;
	Check( fabric != nullptr,
	       "MONEY: the imported sheen material is a live `FabricMaterial` -- the layer "
	       "actually landed, not a silent warn-and-skip" );

	if( fabric ) {
		GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &fabric->GetBase() ) );
		Check( base != nullptr,
		       "the fabric material's `base` is a `GGXMaterial` -- "
		       "`pbr_metallic_roughness_material` resolves to one at scene-build time, and "
		       "that is exactly the substrate FabricMaterial::IsSupportedSubstrate allowlists" );

		const RayIntersectionGeometric probe = MakeProbe();

		const RISEPel sheenColor = fabric->GetSheenColor().GetColor( probe );
		Check( std::fabs( sheenColor.r - 0.9 ) < 1e-3 &&
		       std::fabs( sheenColor.g - 0.6 ) < 1e-3 &&
		       std::fabs( sheenColor.b - 0.1 ) < 1e-3,
		       "MONEY: sheen_color reads back the authored sheenColorFactor (0.9, 0.6, 0.1) -- got (" +
		       std::to_string( sheenColor.r ) + ", " + std::to_string( sheenColor.g ) + ", " +
		       std::to_string( sheenColor.b ) + ")" );

		const double sheenRough = fabric->GetSheenRoughness().GetValuesAt( probe ).v[0];
		Check( std::fabs( sheenRough - 0.3 ) < 1e-6,
		       "MONEY: sheen_roughness reads back the authored sheenRoughnessFactor (0.3) -- got " +
		       std::to_string( sheenRough ) );
	}

	Check( pJob->GetScene() != nullptr, "the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "the sheen scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "MONEY: the sheen glTF scene renders NON-BLACK" );
		sess.reset();
	}

	pJob->release();
}

//! sheenRoughnessTexture's ALPHA channel: sheenRoughness = factor * texture.a.
static void TestSheenRoughnessTextureAlphaRouting()
{
	std::printf( "-- sheenRoughnessTexture ALPHA-channel routing --\n" );

	Job* pJob = nullptr;
	const bool loaded = LoadFixture( pJob, "scenes/Tests/Geometry/assets/SheenRoughnessTextureQuad.gltf",
	                                  "shr", "gltf_sheen_rough_tex.RISEscene" );
	Check( loaded, "the sheen-roughness-texture fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/SheenRoughnessTextureQuad.gltf (and its "
	               "SheenRoughnessAlpha.png sidecar) committed?" );
	if( !loaded ) { if( pJob ) pJob->release(); return; }

	IMaterial* mat = pJob->GetMaterials()->GetItem( "shr.mat.0" );
	Check( mat != nullptr, "the imported material `shr.mat.0` is registered" );

	FabricMaterial* fabric = mat ? dynamic_cast<FabricMaterial*>( mat ) : nullptr;
	Check( fabric != nullptr, "the imported material is a live `FabricMaterial`" );

	if( fabric ) {
		const RayIntersectionGeometric probe = MakeProbe();
		const double sheenRough = fabric->GetSheenRoughness().GetValuesAt( probe ).v[0];
		// SheenRoughnessAlpha.png is alpha=128 everywhere (128/255 =
		// 0.501960...); sheenRoughnessFactor is 1.0, so the expected
		// value is the bare alpha fraction.  Tolerance is generous
		// (1e-2) to absorb the texture-sampler's bilinear/point-filter
		// footprint and 8-bit quantization, while still discriminating
		// "the alpha channel was actually read" (~0.502) from "the RGB
		// channel was read instead" (RGB is fully opaque white, 1.0) or
		// "the texture was ignored and the factor alone was used" (1.0).
		const double expected = 128.0 / 255.0;
		Check( std::fabs( sheenRough - expected ) < 1e-2,
		       "MONEY: sheen_roughness reads the sheenRoughnessTexture's ALPHA channel "
		       "(128/255 = " + std::to_string( expected ) + ") scaled by sheenRoughnessFactor "
		       "(1.0) -- got " + std::to_string( sheenRough ) + " (RGB-channel or factor-only "
		       "fallback would read ~1.0)" );
	}

	Check( pJob->GetScene() != nullptr, "the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "the sheen-roughness-texture scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "the sheen-roughness-texture glTF scene renders NON-BLACK" );
		sess.reset();
	}

	pJob->release();
}

//! Clearcoat + sheen on the same material (DL-23, docs/DEBT_LEDGER.md,
//! closed 2026-09-14; importer wiring closed by this fix,
//! docs/IMPROVEMENTS.md "Clearcoat over `fabric_material`"):
//! `CoatedMaterial::IsSupportedSubstrate` now accepts a `FabricMaterial`,
//! so the importer builds a `coated_material` wrapping the sheen's
//! `fabric_material` result instead of warning-and-dropping the coat --
//! matching glTF's own base -> sheen -> clearcoat layer order.  This test
//! used to assert the OLD sheen-wins behaviour (a bare `FabricMaterial`,
//! clearcoat dropped with a logged warning); it now asserts the NEW one.
static void TestClearcoatSheenComposesCoatOverFabric()
{
	std::printf( "-- clearcoat + sheen: coated_material now wraps the fabric (sheen) result --\n" );

	// This exact log line no longer fires for this combination -- the
	// coat is composed, not dropped -- so absence of the OLD drop
	// message is itself part of the regression, not just a positive
	// assertion of the new structure.
	NeedleLogCapture* pDropWarnLog = new NeedleLogCapture( "so the clearcoat layer is skipped" );
	RISE::GlobalLogPriv()->AddPrinter( pDropWarnLog );

	Job* pJob = nullptr;
	const bool loaded = LoadFixture( pJob, "scenes/Tests/Geometry/assets/ClearcoatSheenQuad.gltf",
	                                  "ccs", "gltf_clearcoat_sheen.RISEscene" );
	Check( loaded, "the clearcoat+sheen fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/ClearcoatSheenQuad.gltf committed?" );
	if( loaded ) {
		IMaterial* mat = pJob->GetMaterials()->GetItem( "ccs.mat.0" );
		Check( mat != nullptr, "the imported material `ccs.mat.0` is registered despite the "
		                       "clearcoat+sheen combination" );

		CoatedMaterial* coated = mat ? dynamic_cast<CoatedMaterial*>( mat ) : nullptr;
		Check( coated != nullptr,
		       "A MONEY: the FINAL material is a `CoatedMaterial` -- the clearcoat layer now "
		       "composes over the sheen result per glTF's base -> sheen -> clearcoat layering, "
		       "instead of being warned-and-dropped" );

		FabricMaterial* fabric = coated ? dynamic_cast<FabricMaterial*>( const_cast<IMaterial*>( &coated->GetBase() ) ) : nullptr;
		Check( fabric != nullptr,
		       "B MONEY: the coated material's `base` is a `FabricMaterial` -- the coat wraps "
		       "the sheen layer's OWN result, not the bare PBR base underneath it" );

		if( fabric ) {
			GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &fabric->GetBase() ) );
			Check( base != nullptr,
			       "the fabric material's own base is the bare PBR GGXMaterial -- the full chain "
			       "is coat(fabric(ggx)), matching glTF's base -> sheen -> clearcoat order" );

			const RayIntersectionGeometric probe = MakeProbe();
			const RISEPel sheenColor = fabric->GetSheenColor().GetColor( probe );
			Check( std::fabs( sheenColor.r - 0.9 ) < 1e-3 &&
			       std::fabs( sheenColor.g - 0.6 ) < 1e-3 &&
			       std::fabs( sheenColor.b - 0.1 ) < 1e-3,
			       "the sheen layer still reads back the authored sheenColorFactor "
			       "(0.9, 0.6, 0.1) now that it is wrapped by the coat -- got (" +
			       std::to_string( sheenColor.r ) + ", " + std::to_string( sheenColor.g ) + ", " +
			       std::to_string( sheenColor.b ) + ")" );
		}

		if( coated ) {
			const RayIntersectionGeometric probe = MakeProbe();

			const double coatWeight = coated->GetCoatWeight().GetValuesAt( probe ).v[0];
			Check( std::fabs( coatWeight - 1.0 ) < 1e-6,
			       "C MONEY: coat_weight reads back the authored clearcoat_factor (1.0) over "
			       "the sheen result -- got " + std::to_string( coatWeight ) );

			const double coatRough = coated->GetCoatRoughness().GetValuesAt( probe ).v[0];
			Check( std::fabs( coatRough - 0.09 ) < 1e-6,
			       "C MONEY: coat_roughness reads back clearcoat_roughness_factor SQUARED "
			       "(0.3^2 = 0.09) -- the SAME mapping the clearcoat-only branch uses, shared "
			       "via BuildClearcoatWrap -- got " + std::to_string( coatRough ) );

			const double coatIor = coated->GetCoatIOR().GetValuesAt( probe ).v[0];
			Check( std::fabs( coatIor - 1.5 ) < 1e-6,
			       "C: coat_ior is fixed at 1.5 per the glTF KHR_materials_clearcoat spec, "
			       "unchanged by composing over a fabric substrate -- got " + std::to_string( coatIor ) );

			const RISEPel coatTint = coated->GetCoatTint().GetColor( probe );
			Check( std::fabs( coatTint.r - 1.0 ) < 1e-6 &&
			       std::fabs( coatTint.g - 1.0 ) < 1e-6 &&
			       std::fabs( coatTint.b - 1.0 ) < 1e-6,
			       "C: coat_tint is the untinted default (1,1,1) -- glTF's KHR_materials_clearcoat "
			       "has no tint concept -- got (" + std::to_string( coatTint.r ) + ", " +
			       std::to_string( coatTint.g ) + ", " + std::to_string( coatTint.b ) + ")" );
		}

		Check( pDropWarnLog->MatchCount() == 0,
		       "MONEY: the OLD 'clearcoat layer is skipped, keeping sheen' warning no longer "
		       "fires for this combination -- the coat is composed, not dropped" );
	}
	if( pJob ) pJob->release();

	// ---- D: a render of the combined material shows a specular coat
	// highlight a sheen-only control (byte-identical geometry/base-
	// color/sheen, no clearcoat extension) lacks.  The scene aligns the
	// directional light with the camera/surface-normal axis (`direction
	// 0 0 1`, quad facing +Z, camera at (0,0,4) looking down -Z) so the
	// flat quad's SPECULAR mirror direction points straight at the
	// camera everywhere on the surface -- the coat's own sharp GGX lobe
	// (alpha = coat_roughness = 0.09, versus the substrate's rougher
	// alpha = roughnessFactor^2 = 0.25) then adds a materially brighter,
	// tighter highlight on top of whatever the sheen-only control already
	// returns from the identical substrate.  n=3 renders per scene
	// (RISE's renders are NOT wall-clock seeded -- see the
	// rise-render-seeding memory note -- so three renders in one process
	// really do draw three independent Monte-Carlo estimates); mean and
	// sample standard deviation are printed and gated with margin.
	auto RenderMeanSD = [&]( const char* fixture, const char* prefix, const char* tmpName,
	                          double& outMean, double& outSD ) {
		std::vector<double> samples;
		for( int i = 0; i < 3; ++i ) {
			Job* pRJob = nullptr;
			char tmpNameI[128];
			std::snprintf( tmpNameI, sizeof( tmpNameI ), "%s_%d", tmpName, i );
			std::string body =
				"RISE ASCII SCENE 7\n"
				"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
				"pathtracing_pel_rasterizer\n{\n\tsamples 24\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
				"film\n{\n\twidth 24\n\theight 24\n}\n\n"
				"pinhole_camera\n{\n\tlocation 0 0 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
				"directional_light\n{\n\tname key\n\tpower 8.0\n\tcolor 1 1 1\n\tdirection 0 0 1\n}\n\n"
				"gltf_import\n{\n\tfile " + std::string( fixture ) + "\n\tname_prefix " + std::string( prefix ) + "\n}\n\n";
			const std::string tmp = TempPath( tmpNameI );
			{ std::ofstream o( tmp.c_str(), std::ios::binary ); o << body; }
			pRJob = new Job();
			const bool ldd = pRJob->LoadAsciiSceneViaCst( tmp.c_str() );
			std::remove( tmp.c_str() );
			Check( ldd, std::string( "render-comparison fixture `" ) + fixture + "` parses and derives" );
			if( ldd ) {
				std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pRJob );
				Agent::AgentRenderParams rp;
				rp.width = 24; rp.height = 24; rp.samples = 24;
				const Agent::AgentRenderResult rr = sess->Render( rp );
				Check( rr.ok, std::string( "render-comparison fixture `" ) + fixture + "` renders" );
				if( rr.ok ) samples.push_back( rr.meanR + rr.meanG + rr.meanB );
				sess.reset();
			} else {
				pRJob->release();
			}
		}
		outMean = 0.0;
		for( double s : samples ) outMean += s;
		outMean /= (double)samples.size();
		double var = 0.0;
		for( double s : samples ) var += ( s - outMean ) * ( s - outMean );
		outSD = samples.size() > 1 ? std::sqrt( var / (double)( samples.size() - 1 ) ) : 0.0;
	};

	double combinedMean = 0.0, combinedSD = 0.0;
	RenderMeanSD( "scenes/Tests/Geometry/assets/ClearcoatSheenQuad.gltf", "ccsr",
	              "gltf_ccs_render.RISEscene", combinedMean, combinedSD );
	double sheenOnlyMean = 0.0, sheenOnlySD = 0.0;
	RenderMeanSD( "scenes/Tests/Geometry/assets/SheenOnlyOfClearcoatSheenQuad.gltf", "shor",
	              "gltf_shonly_render.RISEscene", sheenOnlyMean, sheenOnlySD );

	std::printf( "   D: combined (coat+sheen) mean = %.6f (sd %.6f), sheen-only control mean = "
	             "%.6f (sd %.6f), n=3 each\n",
	             combinedMean, combinedSD, sheenOnlyMean, sheenOnlySD );

	Check( combinedMean > sheenOnlyMean + 2.0 * ( combinedSD + sheenOnlySD ),
	       "D MONEY: the combined coat+sheen render is measurably BRIGHTER than the byte-"
	       "identical sheen-only control under camera-aligned lighting (a coat specular "
	       "highlight the sheen-only import lacks), by more than 2 combined standard "
	       "deviations -- combined " + std::to_string( combinedMean ) + " (sd " +
	       std::to_string( combinedSD ) + ") vs sheen-only " + std::to_string( sheenOnlyMean ) +
	       " (sd " + std::to_string( sheenOnlySD ) + ")" );
}

//! P1 fix (post-DL-18-review sibling, 2026-09-17): KHR_materials_sheen
//! combined with a non-black emissiveFactor on the SAME material used
//! to fail `AddFabricMaterial` outright ("the substrate is a
//! luminaire"), because the PBR base built for the fabric wrap baked
//! `emissivePainter` in unconditionally.  This proves the fix keeps
//! BOTH: the final material carries a real emitter (via
//! `AddLambertianLuminaireMaterial`) wrapping a genuine `FabricMaterial`
//! sheen layer, whose own PBR base carries no emitter.
static void TestSheenWithEmissionCombines()
{
	std::printf( "-- sheen + emission on the same material: keep BOTH (P1 fix) --\n" );

	Job* pJob = nullptr;
	const bool loaded = LoadFixture( pJob, "scenes/Tests/Geometry/assets/SheenEmissiveQuad.gltf",
	                                  "she", "gltf_sheen_emissive.RISEscene" );
	Check( loaded, "the sheen+emissive fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/SheenEmissiveQuad.gltf committed?" );
	if( !loaded ) { if( pJob ) pJob->release(); return; }

	// GLTFSceneImporter::MaterialName( prefix, idx ) = "<prefix>.mat.<idx>".
	IMaterial* mat = pJob->GetMaterials()->GetItem( "she.mat.0" );
	Check( mat != nullptr, "the imported material `she.mat.0` is registered "
	                       "(pre-fix, add_material failed outright for this combination)" );

	if( mat ) {
		Check( mat->GetEmitter() != nullptr,
		       "MONEY: the final material has a real emitter -- emission was NOT dropped" );

		LambertianLuminaireMaterial* lum = dynamic_cast<LambertianLuminaireMaterial*>( mat );
		Check( lum != nullptr,
		       "MONEY: the final material is a `LambertianLuminaireMaterial` -- the outer "
		       "emissive wrapper the fix re-attaches once the fabric wrap is a legal substrate" );

		Check( dynamic_cast<FabricMaterial*>( mat ) == nullptr,
		       "the final material is NOT itself a FabricMaterial -- that lives one layer down" );
	}

	FabricMaterial* fabric = pJob->GetMaterials()->GetItem( "she.mat.0__sheen_emit_base" )
		? dynamic_cast<FabricMaterial*>( pJob->GetMaterials()->GetItem( "she.mat.0__sheen_emit_base" ) )
		: nullptr;
	Check( fabric != nullptr,
	       "MONEY: the fabric (sheen) layer is registered under the `__sheen_emit_base` "
	       "intermediate name and IS a live FabricMaterial -- the sheen lobe really landed" );
	if( fabric ) {
		Check( fabric->GetEmitter() == nullptr,
		       "the fabric (sheen) layer itself carries NO emitter -- a legal fabric_material "
		       "result, not itself the luminaire" );

		GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &fabric->GetBase() ) );
		Check( base != nullptr, "the fabric material's base is a GGXMaterial" );
		Check( base != nullptr && base->GetEmitter() == nullptr,
		       "MONEY: the PBR base does NOT carry the emitter -- it stays a legal "
		       "fabric_material substrate (FabricMaterial::IsSupportedSubstrate refuses "
		       "GetEmitter() != 0)" );

		const RayIntersectionGeometric probe = MakeProbe();
		const RISEPel sheenColor = fabric->GetSheenColor().GetColor( probe );
		Check( std::fabs( sheenColor.r - 0.9 ) < 1e-3 &&
		       std::fabs( sheenColor.g - 0.6 ) < 1e-3 &&
		       std::fabs( sheenColor.b - 0.1 ) < 1e-3,
		       "the sheen layer still reads back the authored sheenColorFactor (0.9, 0.6, 0.1) "
		       "with emission also present" );
	}

	Check( pJob->GetScene() != nullptr, "the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "the sheen+emissive scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "the sheen+emissive glTF scene renders NON-BLACK" );
		sess.reset();
	}

	pJob->release();
}

//! Self-review addition (implementation-review-loop's "did you test the
//! triple combination" lens): clearcoat + sheen + emission all on ONE
//! material.  Each pairwise combination is covered elsewhere
//! (TestClearcoatSheenComposesCoatOverFabric for clearcoat+sheen,
//! TestSheenWithEmissionCombines / GLTFClearcoatImportTest.cpp's
//! TestClearcoatWithEmissionCombines for sheen+emission / clearcoat+
//! emission) but never all three at once.  Expected chain: PBR base
//! (no emission) -> fabric (sheen) wrap, registered under
//! `__sheen_cc_base` (clearcoat also contributes) -> coat wrap,
//! registered under `__cc_emit_base` (emission also contributes) ->
//! LambertianLuminaireMaterial re-attaching emission under the final
//! name.
static void TestClearcoatSheenEmissiveTripleCombination()
{
	std::printf( "-- clearcoat + sheen + emission all on one material --\n" );

	Job* pJob = nullptr;
	const bool loaded = LoadFixture( pJob, "scenes/Tests/Geometry/assets/ClearcoatSheenEmissiveQuad.gltf",
	                                  "csem", "gltf_ccs_emissive.RISEscene" );
	Check( loaded, "the clearcoat+sheen+emissive fixture scene parses and derives -- is "
	               "scenes/Tests/Geometry/assets/ClearcoatSheenEmissiveQuad.gltf committed?" );
	if( !loaded ) { pJob->release(); return; }

	IMaterial* mat = pJob->GetMaterials()->GetItem( "csem.mat.0" );
	Check( mat != nullptr, "the imported material `csem.mat.0` is registered" );

	if( mat ) {
		Check( mat->GetEmitter() != nullptr,
		       "MONEY: the final material has a real emitter -- emission was NOT dropped even "
		       "with clearcoat and sheen both also present" );
		Check( dynamic_cast<LambertianLuminaireMaterial*>( mat ) != nullptr,
		       "the final material is the outer LambertianLuminaireMaterial emissive wrapper" );
		Check( dynamic_cast<CoatedMaterial*>( mat ) == nullptr,
		       "the final material is NOT itself a CoatedMaterial -- that lives one layer down" );
	}

	CoatedMaterial* coated = pJob->GetMaterials()->GetItem( "csem.mat.0__cc_emit_base" )
		? dynamic_cast<CoatedMaterial*>( pJob->GetMaterials()->GetItem( "csem.mat.0__cc_emit_base" ) )
		: nullptr;
	Check( coated != nullptr,
	       "MONEY: the coat layer is registered under the `__cc_emit_base` intermediate name and "
	       "IS a live CoatedMaterial, even with sheen also present" );

	FabricMaterial* fabric = coated ? dynamic_cast<FabricMaterial*>( const_cast<IMaterial*>( &coated->GetBase() ) ) : nullptr;
	Check( fabric != nullptr,
	       "MONEY: the coated material's base is a FabricMaterial -- the coat wraps the sheen "
	       "result, not the bare PBR base, even with emission also present" );

	if( fabric ) {
		Check( coated->GetEmitter() == nullptr,
		       "the coat layer itself carries no emitter -- a legal coated_material result" );
		Check( fabric->GetEmitter() == nullptr,
		       "the fabric (sheen) layer itself carries no emitter either" );

		GGXMaterial* base = dynamic_cast<GGXMaterial*>( const_cast<IMaterial*>( &fabric->GetBase() ) );
		Check( base != nullptr && base->GetEmitter() == nullptr,
		       "the fabric material's own base is a GGXMaterial with no emitter -- the full chain "
		       "is luminaire(coat(fabric(ggx))), matching glTF's base -> sheen -> clearcoat order "
		       "with emission attached outermost" );
	}

	Check( pJob->GetScene() != nullptr, "the imported scene derives a live IScene" );
	{
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "the clearcoat+sheen+emissive scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0,
		       "the clearcoat+sheen+emissive glTF scene renders NON-BLACK" );
		sess.reset();
	}

	pJob->release();
}

int Run()
{
	std::printf( "=== GLTFSheenImportTest ===\n" );
	TestBasicSheenImport();
	TestSheenRoughnessTextureAlphaRouting();
	TestClearcoatSheenComposesCoatOverFabric();
	TestSheenWithEmissionCombines();
	TestClearcoatSheenEmissiveTripleCombination();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_GLTFSheenImportTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "GLTFAlphaImportTest") == 0) {
		++ran;
		std::printf("\n--- [GLTFAlphaImportTest] ---\n");
		const int rc = Suite_GLTFAlphaImportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GLTFAlphaImportTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GLTFAnisotropyRotationTest") == 0) {
		++ran;
		std::printf("\n--- [GLTFAnisotropyRotationTest] ---\n");
		const int rc = Suite_GLTFAnisotropyRotationTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GLTFAnisotropyRotationTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GLTFClearcoatImportTest") == 0) {
		++ran;
		std::printf("\n--- [GLTFClearcoatImportTest] ---\n");
		const int rc = Suite_GLTFClearcoatImportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GLTFClearcoatImportTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GLTFSheenImportTest") == 0) {
		++ran;
		std::printf("\n--- [GLTFSheenImportTest] ---\n");
		const int rc = Suite_GLTFSheenImportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GLTFSheenImportTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== GLTFMaterialImportTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
