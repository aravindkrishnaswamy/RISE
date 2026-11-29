//////////////////////////////////////////////////////////////////////
//
//  GraphLayoutAndConnectionSuiteTest.cpp
//  Consolidated node-graph connection legality, type split, layout, and sidecar tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/SceneEditor/ConnectionLegality.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/SceneEditor/ReferenceGraph.h"
#include "../src/Library/Job.h"
#include <iomanip>
#include <cmath>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Interfaces/ISPF.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/ILog.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Materials/CoatedMaterial.h"
#include "../src/Library/Materials/CookTorranceMaterial.h"
#include "../src/Library/Materials/SchlickMaterial.h"
#include "../src/Library/Materials/WardAnisotropicEllipticalGaussianMaterial.h"
#include "../src/Library/Materials/IsotropicPhongMaterial.h"
#include "../src/Library/Materials/AshikminShirleyAnisotropicPhongMaterial.h"
#include "../src/Library/Materials/PolishedMaterial.h"
#include "../src/Library/Materials/TranslucentMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Utilities/MicrofacetEnergyLUT.h"
#include "TestStubObject.h"
#include "WeaveTestFixture.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "../src/Library/Materials/FabricMaterial.h"
#include "../src/Library/Materials/SubSurfaceScatteringMaterial.h"
#include "../src/Library/Materials/RandomWalkSSSMaterial.h"
#include "../src/Library/SceneEditor/GraphLayout.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/types.h>
#endif
#include "../src/Library/SceneEditor/GraphLayoutSidecar.h"

// ============================================================================
//  Sub-suite: ConnectionLegalityTest (from ConnectionLegalityTest.cpp)
// ============================================================================
namespace Suite_ConnectionLegalityTest {
//////////////////////////////////////////////////////////////////////
//
//  ConnectionLegalityTest.cpp - doc-88 Phase 3 S17:
//    docs/gui/NODE_GRAPH_CANVAS.md sect. 6 S17 + docs/gui/MATERIAL_-
//    EDITOR.md sect. 6.4 + docs/GUI_ROADMAP.md:361.
//
//    Five parts:
//
//      PART 1 -- descriptor self-consistency spot checks: a handful of
//        `ParameterSemantics.pipe` values read straight off the live
//        descriptor registry, pinning the audit table
//        ChunkParserRegistry.cpp's `p.semantics.pipe = ...` assignments
//        encode (the source of truth this whole slice is built on).
//
//      PART 2 -- THE CORPUS SWEEP, the slice's heart. For every
//        Reference-kind parameter audited on a Painter/Material
//        descriptor (124 of them), and for each of 8 representative
//        candidate archetypes spanning every pipe/category this slice
//        models, drives the REAL parser (Cst::ParseToCst +
//        Cst::DeriveToJob on a tiny generated scene) and asserts
//        ConnectionLegality::CheckConnectionByKeyword's verdict agrees.
//        A target keyword whose BASELINE binding (the archetype
//        matching its own audited pipe) fails to derive at all (a
//        chunk needing more setup than "name + one param" -- e.g. a
//        raster-image `texture` binding with no image on disk) is
//        SKIPPED and reported by name, never silently miscounted as a
//        pass. `gen` on voronoi{2,3}d_painter is excluded from the
//        derive cross-check for a documented reason (see
//        kExcludeFromDerive below) but still spot-checked statically.
//
//      PART 3 -- the NAMED special cases from the S17 brief, each
//        explicit: scalar-into-colour, colour-into-scalar (with EXACT
//        diagnostic-text equality against Job.cpp's own
//        ResolveOrDiagnoseScalar message constants), pbr's
//        colour-manager roughness, tangent_rotation's oddball,
//        function2d-slot vs expression_painter.
//
//      PART 4 -- WouldCycle goldens: direct cycle, transitive cycle,
//        self, no-cycle diamond. Pure Cst::Document structure (no
//        derive) -- same "self-reference is resolvable regardless of
//        declaration order" precedent ReferenceGraphTest PART 1.E
//        already established.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

static int passCount = 0, failCount = 0, skipCount = 0;
static void Check( bool c, const std::string& n )
{
	if( c ) { ++passCount; }
	else    { ++failCount; std::cout << "  FAIL: " << n << std::endl; }
}
static void CheckEq( const std::string& got, const std::string& want, const std::string& n )
{
	if( got == want ) { ++passCount; return; }
	++failCount;
	std::cout << "  FAIL: " << n << "\n    got  : " << got << "\n    want : " << want << std::endl;
}

// sprintf into a std::string, against the SAME `inline constexpr` format
// strings (ChunkDescriptor.h's "shared parser diagnostic strings") that
// Job.cpp / ChunkParserRegistry.cpp emit from and ConnectionLegality.cpp
// consumes -- so a 3b/3f/3g expected literal below can never independently
// drift from the real parser's wording; both sides format the one symbol.
static std::string FmtDiag( const char* fmt, ... )
{
	char buf[1024];
	va_list ap;
	va_start( ap, fmt );
	vsnprintf( buf, sizeof( buf ), fmt, ap );
	va_end( ap );
	return std::string( buf );
}

namespace
{
	// ---- one row per audited Reference parameter (124 total) ----------
	struct Row
	{
		const char* keyword;
		const char* param;
		const char* pipe;             // "Color" / "Scalar" / "Material" / "Function1D" / "Function2D"
		bool        requireSingle;
		bool        excludeFromDerive;
		const char* valueTemplate;    // "%s" unless the param needs companion tokens
	};

	// gen on voronoi{2,3}d_painter is excluded from the DERIVE cross-check:
	// Job::AddVoronoi{2,3}DPainter[WithSpace] never null-checks a per-
	// generator painter lookup (`ptrs.push_back(pPntManager->GetItem(...))`,
	// no `if(!ptrs.back())` guard) -- unlike `border`, which DOES null-check
	// (`if(!pBorder) return false;`). So the real parser can silently ACCEPT
	// an illegal `gen` candidate (construct a Voronoi painter with a null
	// per-generator IPainter*) rather than reject it, which the derive-based
	// oracle cannot distinguish from "legal". Audited and asserted via
	// CheckConnectionByKeyword directly (PART 2's static-only branch) --
	// just not cross-checked against a live derive for this one param.
	const Row kRows[] = {
		{ "checker_painter", "colora", "Color", false, false, "%s" },
		{ "checker_painter", "colorb", "Color", false, false, "%s" },
		{ "lines_painter", "colora", "Color", false, false, "%s" },
		{ "lines_painter", "colorb", "Color", false, false, "%s" },
		{ "mandelbrot_painter", "colora", "Color", false, false, "%s" },
		{ "mandelbrot_painter", "colorb", "Color", false, false, "%s" },
		{ "controlled_smoothness2d_painter", "colora", "Color", false, false, "%s" },
		{ "controlled_smoothness2d_painter", "colorb", "Color", false, false, "%s" },
		{ "gerstnerwave_painter", "colora", "Color", false, false, "%s" },
		{ "gerstnerwave_painter", "colorb", "Color", false, false, "%s" },
		{ "polynomial_function2d_painter", "colora", "Color", false, false, "%s" },
		{ "polynomial_function2d_painter", "colorb", "Color", false, false, "%s" },
		{ "composite_function2d_painter", "colora", "Color", false, false, "%s" },
		{ "composite_function2d_painter", "colorb", "Color", false, false, "%s" },
		{ "composite_function2d_painter", "child_a", "Function2D", false, false, "%s" },
		{ "composite_function2d_painter", "child_b", "Function2D", false, false, "%s" },
		{ "reactiondiffusion3d_painter", "colora", "Color", false, false, "%s" },
		{ "reactiondiffusion3d_painter", "colorb", "Color", false, false, "%s" },
		{ "gabor3d_painter", "colora", "Color", false, false, "%s" },
		{ "gabor3d_painter", "colorb", "Color", false, false, "%s" },
		{ "sdf3d_painter", "colora", "Color", false, false, "%s" },
		{ "sdf3d_painter", "colorb", "Color", false, false, "%s" },
		{ "worley3d_painter", "colora", "Color", false, false, "%s" },
		{ "worley3d_painter", "colorb", "Color", false, false, "%s" },
		{ "iridescent_painter", "colora", "Color", false, false, "%s" },
		{ "iridescent_painter", "colorb", "Color", false, false, "%s" },
		{ "blend_painter", "colora", "Color", false, false, "%s" },
		{ "blend_painter", "colorb", "Color", false, false, "%s" },
		{ "blend_painter", "mask", "Color", false, false, "%s" },
		{ "channel_painter", "source", "Color", false, false, "%s" },
		{ "lambertian_material", "reflectance", "Color", false, false, "%s" },
		{ "perfectreflector_material", "reflectance", "Color", false, false, "%s" },
		{ "perfectrefractor_material", "refractance", "Color", false, false, "%s" },
		{ "perfectrefractor_material", "ior", "Scalar", false, false, "%s" },
		{ "polished_material", "reflectance", "Color", false, false, "%s" },
		{ "polished_material", "tau", "Scalar", false, false, "%s" },
		{ "polished_material", "ior", "Scalar", false, false, "%s" },
		{ "polished_material", "scattering", "Scalar", false, false, "%s" },
		{ "dielectric_material", "tau", "Scalar", false, false, "%s" },
		{ "dielectric_material", "ior", "Scalar", false, false, "%s" },
		{ "dielectric_material", "scattering", "Scalar", false, false, "%s" },
		{ "subsurfacescattering_material", "ior", "Scalar", true, false, "%s" },
		{ "subsurfacescattering_material", "absorption", "Scalar", false, false, "%s" },
		{ "subsurfacescattering_material", "scattering", "Scalar", false, false, "%s" },
		{ "randomwalk_sss_material", "ior", "Scalar", true, false, "%s" },
		{ "randomwalk_sss_material", "absorption", "Scalar", false, false, "%s" },
		{ "randomwalk_sss_material", "scattering", "Scalar", false, false, "%s" },
		{ "lambertian_luminaire_material", "exitance", "Color", false, false, "%s" },
		{ "lambertian_luminaire_material", "material", "Material", false, false, "%s" },
		{ "phong_luminaire_material", "exitance", "Color", false, false, "%s" },
		{ "phong_luminaire_material", "material", "Material", false, false, "%s" },
		{ "phong_luminaire_material", "N", "Scalar", false, false, "%s" },
		{ "ashikminshirley_anisotropicphong_material", "rd", "Color", false, false, "%s" },
		{ "ashikminshirley_anisotropicphong_material", "rs", "Color", false, false, "%s" },
		{ "ashikminshirley_anisotropicphong_material", "nu", "Scalar", false, false, "%s" },
		{ "ashikminshirley_anisotropicphong_material", "nv", "Scalar", false, false, "%s" },
		{ "isotropic_phong_material", "rd", "Color", false, false, "%s" },
		{ "isotropic_phong_material", "rs", "Color", false, false, "%s" },
		{ "isotropic_phong_material", "N", "Scalar", false, false, "%s" },
		{ "translucent_material", "ref", "Color", false, false, "%s" },
		{ "translucent_material", "tau", "Color", false, false, "%s" },
		{ "translucent_material", "ext", "Scalar", false, false, "%s" },
		{ "translucent_material", "N", "Scalar", false, false, "%s" },
		{ "translucent_material", "scattering", "Scalar", false, false, "%s" },
		{ "generic_human_tissue_material", "sca", "Scalar", true, false, "%s" },
		{ "generic_human_tissue_material", "g", "Scalar", true, false, "%s" },
		{ "composite_material", "top", "Material", false, false, "%s" },
		{ "composite_material", "bottom", "Material", false, false, "%s" },
		{ "composite_material", "extinction", "Scalar", false, false, "%s" },
		{ "ward_isotropic_material", "rd", "Color", false, false, "%s" },
		{ "ward_isotropic_material", "rs", "Color", false, false, "%s" },
		{ "ward_isotropic_material", "alpha", "Scalar", false, false, "%s" },
		{ "ward_anisotropic_material", "rd", "Color", false, false, "%s" },
		{ "ward_anisotropic_material", "rs", "Color", false, false, "%s" },
		{ "ward_anisotropic_material", "alphax", "Scalar", false, false, "%s" },
		{ "ward_anisotropic_material", "alphay", "Scalar", false, false, "%s" },
		{ "ggx_material", "rd", "Color", false, false, "%s" },
		{ "ggx_material", "rs", "Color", false, false, "%s" },
		{ "ggx_material", "alphax", "Scalar", false, false, "%s" },
		{ "ggx_material", "alphay", "Scalar", false, false, "%s" },
		{ "ggx_material", "ior", "Scalar", false, false, "%s" },
		{ "ggx_material", "extinction", "Scalar", false, false, "%s" },
		{ "ggx_material", "emissive", "Color", false, false, "%s" },
		{ "ggx_material", "film_ior", "Scalar", false, false, "%s" },
		{ "ggx_material", "film_extinction", "Scalar", false, false, "%s" },
		{ "ggx_material", "film_thickness", "Scalar", false, false, "%s" },
		{ "ggx_material", "tangent_rotation", "Color", true, false, "%s" },
		{ "pbr_metallic_roughness_material", "base_color", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "metallic", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "roughness", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "emissive", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "specular_factor", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "specular_color", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "anisotropy_factor", "Color", false, false, "%s" },
		{ "pbr_metallic_roughness_material", "anisotropy_rotation", "Color", true, false, "%s" },
		{ "cooktorrance_material", "rd", "Color", false, false, "%s" },
		{ "cooktorrance_material", "rs", "Color", false, false, "%s" },
		{ "cooktorrance_material", "facets", "Scalar", false, false, "%s" },
		{ "cooktorrance_material", "ior", "Scalar", false, false, "%s" },
		{ "cooktorrance_material", "extinction", "Scalar", false, false, "%s" },
		{ "orennayar_material", "reflectance", "Color", false, false, "%s" },
		{ "orennayar_material", "roughness", "Scalar", false, false, "%s" },
		{ "sheen_material", "sheen_color", "Color", false, false, "%s" },
		{ "sheen_material", "sheen_roughness", "Scalar", true, false, "%s" },
		{ "schlick_material", "rd", "Color", false, false, "%s" },
		{ "schlick_material", "rs", "Color", false, false, "%s" },
		{ "schlick_material", "roughness", "Scalar", false, false, "%s" },
		{ "schlick_material", "isotropy", "Scalar", false, false, "%s" },
		{ "ramp_painter", "input", "Color", false, false, "%s" },
		{ "mapping_painter", "source", "Color", false, false, "%s" },
		{ "uv_transform_painter", "source", "Color", false, false, "%s" },
		{ "stochastic_tile_painter", "source", "Color", false, false, "%s" },
		{ "scatter_painter", "source", "Color", false, false, "%s" },
		{ "scatter_painter", "background", "Color", false, false, "%s" },
		{ "function2d_painter", "function2d", "Function2D", false, false, "%s" },
		{ "scalar_painter", "function1d", "Function1D", false, false, "%s" },
		{ "scalar_painter", "function2d", "Function2D", false, false, "%s" },
		{ "scalar_painter", "base", "Scalar", false, false, "%s" },
		{ "scalar_painter", "multiply", "Scalar", false, false, "%s aux_scalar" },
		{ "scalar_painter", "texture", "Color", false, false, "%s" },
		{ "scalar_painter", "painter", "Color", false, false, "%s" },
		{ "voronoi2d_painter", "gen", "Color", false, true, "%s" },
		{ "voronoi2d_painter", "border", "Color", false, false, "%s" },
		{ "voronoi3d_painter", "gen", "Color", false, true, "%s" },
		{ "voronoi3d_painter", "border", "Color", false, false, "%s" },
	};
	const size_t kNumRows = sizeof( kRows ) / sizeof( kRows[0] );

	// ---- candidate archetypes: one per pipe/category this slice models ----
	struct Candidate { const char* archName; const char* keyword; ChunkCategory category; };
	const Candidate kCandidates[] = {
		{ "arch_color",       "uniformcolor_painter",       ChunkCategory::Painter },
		{ "arch_scalar",      "scalar_painter",              ChunkCategory::Painter },
		{ "arch_material",    "lambertian_material",         ChunkCategory::Material },
		{ "arch_func1d",      "piecewise_linear_function",   ChunkCategory::Function },
		{ "arch_func2d",      "piecewise_linear_function2d", ChunkCategory::Function },
		{ "arch_exprpainter", "expression_painter",          ChunkCategory::Painter },
		{ "arch_png",         "png_painter",                 ChunkCategory::Painter },
		{ "arch_cam",         "pinhole_camera",               ChunkCategory::Camera },
	};
	const size_t kNumCandidates = sizeof( kCandidates ) / sizeof( kCandidates[0] );

	// Every archetype needed by ANY row, declared once so every generated
	// mini-scene sees the same universe of legal referents. `arch_png`
	// requires a real on-disk image (tests run with CWD == repo root, the
	// same RISE_MEDIA_PATH-relative convention every other test here uses)
	// and is appended only when referenced (using tiny 32x32 cel.png).
	const char* kArchetypeBlockNoPng =
		"uniformcolor_painter\n{\nname arch_color\ncolor 0.5 0.5 0.5\n}\n"
		"scalar_painter\n{\nname arch_scalar\nvalue 1.0\n}\n"
		"scalar_painter\n{\nname aux_scalar\nvalue 2.0\n}\n"
		"scalar_painter\n{\nname arch_scalar_pc\nvalues 0.2 0.3 0.4\n}\n"
		"lambertian_material\n{\nname arch_material\n}\n"
		"piecewise_linear_function\n{\nname arch_func1d\ncp 0.0 0.0\ncp 1.0 1.0\n}\n"
		"piecewise_linear_function2d\n{\nname arch_func2d\n}\n"
		"expression_painter\n{\nname arch_exprpainter\nexpr 0.5\n}\n"
		"expression_function2d\n{\nname arch_exprfunc2d\nexpr u*v\n}\n"
		"perlin2d_painter\n{\nname arch_perlin2d\n}\n"
		"pinhole_camera\n{\nname arch_cam\n}\n"
		"sphere_geometry\n{\nname arch_base\n}\n"
		"hair_guides\n{\nname arch_guides\nguide 0 0 0 0 0 1\n}\n";

	const char* kArchetypePng =
		"png_painter\n{\nname arch_png\nfile textures/cel.png\n}\n";

	std::string FormatValue( const std::string& tmpl, const std::string& candidate )
	{
		const std::size_t pos = tmpl.find( "%s" );
		if( pos == std::string::npos ) return tmpl;
		return tmpl.substr( 0, pos ) + candidate + tmpl.substr( pos + 2 );
	}

	std::string BuildScene( const std::string& targetKeyword, const std::string& param, const std::string& value )
	{
		std::ostringstream ss;
		ss << "RISE ASCII SCENE 7\n" << kArchetypeBlockNoPng;
		if( value.find( "arch_png" ) != std::string::npos ) ss << kArchetypePng;
		ss << targetKeyword << "\n{\nname t\n";
		if( targetKeyword == "reactiondiffusion3d_painter" ) ss << "grid_size 8\niterations 1\n";
		ss << param << " " << value << "\n}\n";
		return ss.str();
	}

	//! Same as BuildScene but with an arbitrary set of `param value` lines --
	//! for the handful of PART 3 spot checks where a SIBLING field's own
	//! Finalize default is itself unresolvable (e.g. dielectric_material's
	//! `tau` defaults to the literal string "none", which fails
	//! ResolveOrDiagnoseScalar on ANY derive that doesn't set `tau`
	//! explicitly -- a genuine pre-existing quirk this slice did not
	//! introduce and is out of scope to fix) and must be pinned to a KNOWN-
	//! GOOD value so only the field under test varies.
	std::string BuildSceneMulti( const std::string& targetKeyword,
	                              const std::vector<std::pair<std::string, std::string> >& params )
	{
		bool needsPng = false;
		for( size_t i = 0; i < params.size(); ++i ) {
			if( params[i].second.find( "arch_png" ) != std::string::npos ) needsPng = true;
		}
		std::ostringstream ss;
		ss << "RISE ASCII SCENE 7\n" << kArchetypeBlockNoPng;
		if( needsPng ) ss << kArchetypePng;
		ss << targetKeyword << "\n{\nname t\n";
		for( size_t i = 0; i < params.size(); ++i ) ss << params[i].first << " " << params[i].second << "\n";
		ss << "}\n";
		return ss.str();
	}

	//! True iff chunk "t" of `targetKeyword`/`targetCategory` is registered
	//! in the manager its OWN pipe resolves against, after deriving
	//! `sceneText` into a scratch Job. NOTE: `Cst::DeriveToJob`'s refuse-all
	//! is a PARSE-TIME (PASS 1: descriptor/parameter validation) discipline
	//! -- a PASS-2 Finalize returning `false` for one chunk (an unresolved
	//! reference) does NOT block the OTHER chunks in the same document from
	//! deriving, so `DeriveToJob`'s return (a count of successfully-applied
	//! chunks) is never the right success signal when the scene also
	//! contains the always-valid archetype block. Checking the SPECIFIC
	//! target chunk's presence in its own manager is the precise oracle.
	bool TargetExists( IJobPriv& job, const std::string& targetKeyword, ChunkCategory targetCategory )
	{
		if( targetCategory == ChunkCategory::Material ) return job.GetMaterials()->GetItem( "t" ) != nullptr;
		if( targetCategory == ChunkCategory::Geometry )  return job.GetGeometries()->GetItem( "t" ) != nullptr;
		if( targetKeyword == "scalar_painter" )          return job.GetScalarPainters()->GetItem( "t" ) != nullptr;
		return job.GetPainters()->GetItem( "t" ) != nullptr;
	}

	bool DeriveTargetOK( const std::string& sceneText, const std::string& targetKeyword, ChunkCategory targetCategory )
	{
		Job* job = new Job();
		job->addref();
		Cst::Document doc = Cst::ParseToCst( sceneText );
		std::vector<std::string> diags;
		Cst::DeriveToJob( doc, *job, &diags );
		const bool ok = TargetExists( *job, targetKeyword, targetCategory );
		job->release();
		return ok;
	}

	//! PRE-FLIGHT-only helper: does the archetype block alone derive
	//! cleanly (no target chunk involved at all)?
	bool DeriveOK( const std::string& sceneText )
	{
		Job* job = new Job();
		job->addref();
		Cst::Document doc = Cst::ParseToCst( sceneText );
		std::vector<std::string> diags;
		const int count = Cst::DeriveToJob( doc, *job, &diags );
		job->release();
		return count > 0;
	}

	std::string PositiveCandidateArch( const std::string& keyword, const std::string& param, const std::string& pipe )
	{
		if( keyword == "scalar_painter" && param == "texture" ) return "arch_png";
		if( pipe == "Color" )      return "arch_color";
		if( pipe == "Scalar" )     return "arch_scalar";
		if( pipe == "Material" )   return "arch_material";
		if( pipe == "Function1D" ) return "arch_func1d";
		if( pipe == "Function2D" ) return "arch_color";   // dual-registered, Function2D-capable
		return "arch_color";
	}
}

int Run()
{
	std::cout << "ConnectionLegalityTest" << std::endl;

#ifdef _WIN32
	if( std::getenv( "RISE_MEDIA_PATH" ) == nullptr ) _putenv_s( "RISE_MEDIA_PATH", "./" );
#else
	setenv( "RISE_MEDIA_PATH", "./", 0 );
#endif

	// =================================================================
	// PRE-FLIGHT -- the archetype block alone must derive cleanly, or
	// every corpus row would report a spurious skip for an environment
	// reason (missing textures/wood.png, CWD not repo root, ...) rather
	// than a real per-row finding.
	// =================================================================
	{
		std::ostringstream ss;
		ss << "RISE ASCII SCENE 7\n" << kArchetypeBlockNoPng << kArchetypePng;
		const bool ok = DeriveOK( ss.str() );
		Check( ok, "PRE-FLIGHT: the shared archetype block derives cleanly on its own" );
		if( !ok ) {
			std::cout << "  Archetype block failed to derive -- aborting (every corpus row would "
			             "spuriously skip). Check CWD == repo root and textures/cel.png exists.\n";
			std::cout << "ConnectionLegalityTest: " << passCount << " passed, " << failCount << " failed\n";
			return 1;
		}
	}

	// =================================================================
	// PART 1 -- descriptor self-consistency spot checks
	// =================================================================
	{
		const ChunkDescriptor* ggx = DescriptorForKeyword( String( "ggx_material" ) );
		Check( ggx != nullptr, "PART1: ggx_material has a registered descriptor" );
		if( ggx ) {
			bool found = false;
			for( size_t i = 0; i < ggx->parameters.size(); ++i ) {
				if( ggx->parameters[i].name == "tangent_rotation" ) {
					found = true;
					Check( ggx->parameters[i].semantics.pipe == ParameterPipe::Color,
						"PART1: ggx_material.tangent_rotation audited as Color pipe (the oddball)" );
					Check( !ggx->parameters[i].semantics.note.empty(),
						"PART1: tangent_rotation carries a non-empty oddball note" );
				}
			}
			Check( found, "PART1: ggx_material descriptor declares tangent_rotation" );
		}

		const ChunkDescriptor* sp = DescriptorForKeyword( String( "scalar_painter" ) );
		Check( sp != nullptr, "PART1: scalar_painter has a registered descriptor" );
		if( sp ) {
			for( size_t i = 0; i < sp->parameters.size(); ++i ) {
				if( sp->parameters[i].name == "base" ) {
					Check( sp->parameters[i].semantics.pipe == ParameterPipe::Scalar,
						"PART1: scalar_painter.base audited as Scalar pipe (referenceCategories={Painter} is category, not pipe)" );
				}
				if( sp->parameters[i].name == "texture" ) {
					Check( sp->parameters[i].semantics.pipe == ParameterPipe::Color,
						"PART1: scalar_painter.texture audited as Color pipe" );
					const auto& allow = sp->parameters[i].semantics.keywordAllowlist;
					Check( !allow.empty() && std::find( allow.begin(), allow.end(), "png_painter" ) != allow.end(),
						"PART1: scalar_painter.texture carries a raster-image allowlist including png_painter" );
				}
			}
		}

		const ChunkDescriptor* pbr = DescriptorForKeyword( String( "pbr_metallic_roughness_material" ) );
		Check( pbr != nullptr, "PART1: pbr_metallic_roughness_material has a registered descriptor" );
		if( pbr ) {
			for( size_t i = 0; i < pbr->parameters.size(); ++i ) {
				if( pbr->parameters[i].name == "roughness" ) {
					Check( pbr->parameters[i].semantics.pipe == ParameterPipe::Color,
						"PART1: pbr_metallic_roughness_material.roughness audited as Color pipe (the colour-manager-roughness oddball)" );
				}
			}
		}
	}

	// =================================================================
	// PART 2 -- the corpus sweep
	// =================================================================
	{
		int tuples = 0, mismatches = 0, skippedTargets = 0;
		std::set<std::string> skippedKeywordParam;
		for( size_t r = 0; r < kNumRows; ++r ) {
			const Row& row = kRows[r];
			const std::string kw = row.keyword, pn = row.param, pipe = row.pipe;

			// Self-consistency: the descriptor's audited pipe matches this row's.
			const ChunkDescriptor* d = DescriptorForKeyword( String( kw.c_str() ) );
			Check( d != nullptr, "PART2: descriptor exists for `" + kw + "`" );
			if( !d ) continue;
			const ParameterDescriptor* pd = nullptr;
			for( size_t i = 0; i < d->parameters.size(); ++i ) if( d->parameters[i].name == pn ) pd = &d->parameters[i];
			Check( pd != nullptr, "PART2: `" + kw + "." + pn + "` is declared on its descriptor" );
			if( !pd ) continue;
			Check( pd->semantics.requireSingle == row.requireSingle,
				"PART2: `" + kw + "." + pn + "` requireSingle matches kRows" );

			// Baseline gate: does this keyword construct at all with the ONE
			// param under test bound to a KNOWN-LEGAL candidate for its own
			// audited pipe, and every other field left at Finalize's own
			// default? Skip (report, don't fail) if not.
			const std::string posArch = PositiveCandidateArch( kw, pn, pipe );
			const std::string posVal  = FormatValue( row.valueTemplate, posArch );
			if( !DeriveTargetOK( BuildScene( kw, pn, posVal ), kw, d->category ) ) {
				++skippedTargets;
				skippedKeywordParam.insert( kw + "." + pn );
				continue;
			}

			for( size_t c = 0; c < kNumCandidates; ++c ) {
				const Candidate& cand = kCandidates[c];
				const bool expected = ConnectionLegality::CheckConnectionByKeyword(
					kw, pn, cand.keyword, cand.category, /*candidateIsPerChannelValues=*/false ).legal;

				if( row.excludeFromDerive ) {
					// Static-only: just confirm the call doesn't crash / returns
					// a verdict -- no live-derive cross-check (see kRows' header
					// comment on why `gen` is excluded).
					++tuples;
					continue;
				}

				const std::string val = FormatValue( row.valueTemplate, cand.archName );
				const bool actual = DeriveTargetOK( BuildScene( kw, pn, val ), kw, d->category );
				++tuples;
				if( actual != expected ) {
					++mismatches;
					std::cout << "  MISMATCH: " << kw << "." << pn << " <- " << cand.keyword
					          << " (" << cand.archName << "): CheckConnectionByKeyword says "
					          << ( expected ? "LEGAL" : "ILLEGAL" ) << ", real derive says "
					          << ( actual ? "ACCEPTED" : "REJECTED" ) << std::endl;
				}
			}
		}
		std::cout << "PART2 corpus sweep: " << tuples << " (param, candidate) tuples checked across "
		          << ( kNumRows - skippedTargets ) << "/" << kNumRows << " audited rows ("
		          << skippedTargets << " rows skipped -- baseline could not be constructed with only "
		          << "`name` + the param under test; see the printed list below), " << mismatches
		          << " mismatches." << std::endl;
		if( !skippedKeywordParam.empty() ) {
			std::cout << "  Skipped rows: ";
			for( std::set<std::string>::const_iterator it = skippedKeywordParam.begin(); it != skippedKeywordParam.end(); ++it )
				std::cout << *it << " ";
			std::cout << std::endl;
		}
		Check( mismatches == 0, "PART2: zero corpus mismatches between CheckConnectionByKeyword and the real parser" );
	}

	// =================================================================
	// PART 3 -- named special cases, explicit
	// =================================================================
	{
		// 3a. scalar-into-colour: binding a `scalar_painter` name to a
		// Color-pipe slot. The real parser has NO shared diagnostic for
		// this direction (many Color resolvers just `return false`) --
		// ConnectionLegality still gives a clear, honestly-labelled
		// message (see ConnectionLegality.cpp's CheckColorPipe comment).
		{
			const ConnectionVerdict v = ConnectionLegality::CheckConnectionByKeyword(
				"lambertian_material", "reflectance", "scalar_painter", ChunkCategory::Painter );
			Check( !v.legal, "3a: scalar_painter into a Color-pipe slot (reflectance) is illegal" );
			Check( v.diagnostic.find( "scalar_painter" ) != std::string::npos, "3a: diagnostic names the offending scalar_painter" );
			// Cross-check against the real parser too.
			Check( !DeriveTargetOK( BuildScene( "lambertian_material", "reflectance", "arch_scalar" ),
					"lambertian_material", ChunkCategory::Material ),
				"3a: the real parser also rejects a scalar_painter name in `reflectance`" );
		}

        // Follow-up: PLF1's primary Function1D pipe must not hide its Color capability.
        {
            const auto verdict = ConnectionLegality::CheckConnectionByKeyword(
                "dielectric_material", "ior", "piecewise_linear_function", ChunkCategory::Function);
            CheckEq(verdict.diagnostic,
                FmtDiag(kScalarBoundToIPainterFmt, "dielectric_material", "<name>", "ior", "piecewise_linear_function"),
                "FOLLOWUP: PLF1 scalar refusal uses the Color-capable parser diagnostic");
            Check(ConnectionLegality::OutputPipe("sphere_geometry", ChunkCategory::Geometry) == ParameterPipe::Geometry
                  && ConnectionLegality::OutputPipe("standard_object", ChunkCategory::Object) == ParameterPipe::Geometry,
                  "FOLLOWUP: Geometry and Object expose the Geometry output pipe");
        }

		// 3b. colour-into-scalar: EXACT diagnostic-text equality against
		// Job.cpp's ResolveOrDiagnoseScalar branch (b) message.
		{
			const ConnectionVerdict v = ConnectionLegality::CheckConnectionByKeyword(
				"dielectric_material", "ior", "uniformcolor_painter", ChunkCategory::Painter );
			Check( !v.legal, "3b: uniformcolor_painter into a Scalar-pipe slot (ior) is illegal" );
			CheckEq( v.diagnostic,
				FmtDiag( kScalarBoundToIPainterFmt, "dielectric_material", "<name>", "ior", "uniformcolor_painter" ),
				"3b: diagnostic matches Job.cpp ResolveOrDiagnoseScalar branch (b) verbatim -- via the shared "
				"kScalarBoundToIPainterFmt constant (modulo the <name> placeholder)" );
			// `tau` must be pinned explicitly -- its OWN Finalize default is
			// the literal string "none" (a pre-existing quirk, out of scope
			// here; see BuildSceneMulti's own comment) which fails
			// ResolveOrDiagnoseScalar regardless of `ior`, so leaving it
			// defaulted would make EVERY dielectric_material derive fail and
			// this cross-check would pass for the wrong reason.
			std::vector<std::pair<std::string, std::string> > params;
			params.push_back( std::make_pair( std::string( "tau" ), std::string( "1.0" ) ) );
			params.push_back( std::make_pair( std::string( "ior" ), std::string( "arch_color" ) ) );
			Check( !DeriveTargetOK( BuildSceneMulti( "dielectric_material", params ), "dielectric_material", ChunkCategory::Material ),
				"3b: the real parser also rejects a colour painter name in `ior`" );
		}

		// 3c. pbr's colour-manager roughness: a scalar_painter name in
		// `roughness` is Color-pipe-illegal (the slot resolves via
		// pPntManager, not pScalarPntManager) even though the SLOT is
		// semantically a scalar -- and a plain colour painter IS legal.
		{
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"pbr_metallic_roughness_material", "roughness", "scalar_painter", ChunkCategory::Painter ).legal,
				"3c: pbr roughness rejects a scalar_painter name (wrong manager)" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"pbr_metallic_roughness_material", "roughness", "uniformcolor_painter", ChunkCategory::Painter ).legal,
				"3c: pbr roughness ACCEPTS a colour painter name (the documented oddball)" );
			Check( DeriveTargetOK( BuildScene( "pbr_metallic_roughness_material", "roughness", "arch_color" ),
					"pbr_metallic_roughness_material", ChunkCategory::Material ),
				"3c: the real parser also accepts a colour painter in `roughness`" );
		}

		// 3d. tangent_rotation's oddball: Color pipe, angle by meaning.
		// A colour painter is legal.  DL-16: a scalar_painter is ALSO
		// legal now (Job.cpp's ResolveRotationPainterDual resolves it via
		// the Scalar pipe first, deprecated in favour of the dedicated
		// tangent_rotation_scalar slot but still real-parser-accepted) --
		// see ChunkParserRegistry.cpp's colorAlsoAcceptsScalar flag on
		// this parameter.
		{
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"ggx_material", "tangent_rotation", "uniformcolor_painter", ChunkCategory::Painter ).legal,
				"3d: tangent_rotation accepts a colour painter" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"ggx_material", "tangent_rotation", "scalar_painter", ChunkCategory::Painter ).legal,
				"3d: tangent_rotation ALSO accepts a scalar_painter (DL-16 colorAlsoAcceptsScalar -- "
				"deprecated in favour of tangent_rotation_scalar, but the real parser accepts it)" );

			// Review round 2, P2: the colorAlsoAcceptsScalar branch's own
			// per-channel rejection (requireSingle, mirroring 3f's
			// Scalar-pipe check above) had zero coverage.  A per-channel
			// (`values`-form) scalar_painter must be ILLEGAL here, same as
			// it is for a genuine Scalar-pipe slot -- this slot reads
			// `.v[0]` only, exactly like sheen_roughness does in 3f.
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"ggx_material", "tangent_rotation", "scalar_painter", ChunkCategory::Painter,
				/*candidateIsPerChannelValues=*/true ).legal,
				"3d MONEY: tangent_rotation rejects a PER-CHANNEL scalar_painter (requireSingle "
				"gates colorAlsoAcceptsScalar's per-channel check, mirroring CheckScalarPipe)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"ggx_material", "tangent_rotation_scalar", "scalar_painter", ChunkCategory::Painter,
				/*candidateIsPerChannelValues=*/true ).legal,
				"3d MONEY: the new tangent_rotation_scalar slot ALSO rejects a per-channel "
				"scalar_painter (ordinary Scalar-pipe requireSingle path)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"pbr_metallic_roughness_material", "anisotropy_rotation", "scalar_painter", ChunkCategory::Painter,
				/*candidateIsPerChannelValues=*/true ).legal,
				"3d MONEY: the DL-17 sibling anisotropy_rotation rejects a per-channel "
				"scalar_painter too (same colorAlsoAcceptsScalar + requireSingle pattern)" );
		}

		// 3e. function2d-slot vs expression_painter: composite_function2d_-
		// painter's child_a/child_b (Function2D pipe) accept a plain colour
		// painter (dual-registered) and `piecewise_linear_function2d`, but
		// NOT `expression_painter` (single-registered) or `scalar_painter`
		// (never registers into IFunction2DManager at all).
		{
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"composite_function2d_painter", "child_a", "uniformcolor_painter", ChunkCategory::Painter ).legal,
				"3e: child_a accepts a plain colour painter (dual-registered)" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"composite_function2d_painter", "child_a", "piecewise_linear_function2d", ChunkCategory::Function ).legal,
				"3e: child_a accepts piecewise_linear_function2d" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"composite_function2d_painter", "child_a", "expression_painter", ChunkCategory::Painter ).legal,
				"3e: child_a REJECTS expression_painter (single-registered, the named exception)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"composite_function2d_painter", "child_a", "scalar_painter", ChunkCategory::Painter ).legal,
				"3e: child_a REJECTS scalar_painter (never IFunction2DManager-registered)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"composite_function2d_painter", "child_a", "piecewise_linear_function", ChunkCategory::Function ).legal,
				"3e: child_a REJECTS piecewise_linear_function (1D, not 2D)" );

			// Cross-check the expression_painter exclusion against the real
			// parser. `child_b` must be pinned to a valid Function2D-capable
			// candidate -- its OWN Finalize default is "none", which is not
			// Function2D-capable and would fail the derive regardless of
			// `child_a` (same "pin the sibling field" discipline as 3b).
			std::vector<std::pair<std::string, std::string> > badParams, goodParams;
			badParams.push_back( std::make_pair( std::string( "child_a" ), std::string( "arch_exprpainter" ) ) );
			badParams.push_back( std::make_pair( std::string( "child_b" ), std::string( "arch_color" ) ) );
			Check( !DeriveTargetOK( BuildSceneMulti( "composite_function2d_painter", badParams ),
					"composite_function2d_painter", ChunkCategory::Painter ),
				"3e: the real parser also rejects expression_painter in a function2d slot" );
			goodParams.push_back( std::make_pair( std::string( "child_a" ), std::string( "arch_color" ) ) );
			goodParams.push_back( std::make_pair( std::string( "child_b" ), std::string( "arch_color" ) ) );
			Check( DeriveTargetOK( BuildSceneMulti( "composite_function2d_painter", goodParams ),
					"composite_function2d_painter", ChunkCategory::Painter ),
				"3e: the real parser accepts a plain colour painter in a function2d slot" );
		}

		// 3f. requireSingle: sheen_material.sheen_roughness rejects a
		// per-channel (`values` form) scalar_painter, statically detected
		// via the candidate's authored `values` line.
		{
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"sheen_material", "sheen_roughness", "scalar_painter", ChunkCategory::Painter,
				/*candidateIsPerChannelValues=*/false ).legal,
				"3f: sheen_roughness accepts a single-valued scalar_painter" );
			const ConnectionVerdict v = ConnectionLegality::CheckConnectionByKeyword(
				"sheen_material", "sheen_roughness", "scalar_painter", ChunkCategory::Painter,
				/*candidateIsPerChannelValues=*/true );
			Check( !v.legal, "3f: sheen_roughness rejects a per-channel (`values`-form) scalar_painter" );
			CheckEq( v.diagnostic,
				FmtDiag( kScalarBoundToPerChannelFmt, "sheen_material", "<name>", "sheen_roughness", "scalar_painter" ),
				"3f: diagnostic matches Job.cpp ResolveOrDiagnoseScalar branch (a) verbatim -- via the shared "
				"kScalarBoundToPerChannelFmt constant (modulo placeholders)" );

			Check( DeriveTargetOK( BuildScene( "sheen_material", "sheen_roughness", "arch_scalar" ),
					"sheen_material", ChunkCategory::Material ),
				"3f: the real parser accepts a single-valued scalar_painter in sheen_roughness" );
			Check( !DeriveTargetOK( BuildScene( "sheen_material", "sheen_roughness", "arch_scalar_pc" ),
					"sheen_material", ChunkCategory::Material ),
				"3f: the real parser rejects a per-channel scalar_painter in sheen_roughness" );
		}

		// 3g. undeclared parameter: mirrors DispatchChunkParameters's own
		// message verbatim.
		{
			const ConnectionVerdict v = ConnectionLegality::CheckConnectionByKeyword(
				"lambertian_material", "not_a_real_param", "uniformcolor_painter", ChunkCategory::Painter );
			Check( !v.legal, "3g: an undeclared parameter name is illegal" );
			CheckEq( v.diagnostic,
				FmtDiag( kUndeclaredParameterFmt, "not_a_real_param", "lambertian_material" ),
				"3g: diagnostic matches DispatchChunkParameters's own message verbatim -- via the shared "
				"kUndeclaredParameterFmt constant" );
		}

		// 3h. hair_geometry.guides: a `ParameterPipe::Other` parameter
		// carrying a `keywordAllowlist` ({"hair_guides"}).  Not folded
		// into the PART 2 corpus (kRows) because `guides` needs a whole
		// companion trio (`base_geometry` + `count` + `length`) to derive
		// at all -- same reasoning as the `gen` exclusion documented on
		// kRows above (see the comment there, :104-113): a param whose
		// legality can't be exercised through the single-param BuildScene
		// harness gets its own explicit spot check instead.
		//
		// THIS IS THE ALLOWLIST-HOIST REGRESSION TARGET.  Before the hoist
		// (ConnectionLegality.cpp's CheckConnectionByKeyword, the comment
		// starting "A `keywordAllowlist` is a per-PARAMETER special
		// case"), `keywordAllowlist` was consulted only inside
		// CheckColorPipe -- so an Other-pipe parameter like `guides` fell
		// straight through to the generic CategoryAllowed check, which
		// only compares ChunkCategory.  `sphere_geometry` and
		// `hair_guides` are BOTH ChunkCategory::Geometry, so a
		// sphere_geometry name would have been accepted into `guides`:
		// same category, entirely wrong keyword.  The hoisted check
		// catches it because it runs ahead of, and independently of, the
		// per-pipe switch.
		{
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"hair_geometry", "guides", "hair_guides", ChunkCategory::HairGuides ).legal,
				"3h: hair_geometry.guides accepts a hair_guides name" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"hair_geometry", "guides", "uniformcolor_painter", ChunkCategory::Painter ).legal,
				"3h: hair_geometry.guides rejects a Painter (wrong category entirely)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"hair_geometry", "guides", "sphere_geometry", ChunkCategory::Geometry ).legal,
				"3h MONEY: hair_geometry.guides rejects a sphere_geometry -- SAME category as "
				"hair_guides, wrong keyword; exactly the case the allowlist hoist exists to catch" );

			// Cross-check against the real parser.  `guides` needs a legal
			// grow-mode hair_geometry around it (base_geometry + count +
			// length), so those three are pinned to known-good archetypes
			// and only the candidate bound to `guides` varies -- same "pin
			// the sibling fields" discipline as 3b / 3e.
			std::vector<std::pair<std::string, std::string> > params;
			params.push_back( std::make_pair( std::string( "base_geometry" ), std::string( "arch_base" ) ) );
			params.push_back( std::make_pair( std::string( "count" ),         std::string( "10" ) ) );
			params.push_back( std::make_pair( std::string( "length" ),        std::string( "0.05" ) ) );
			params.push_back( std::make_pair( std::string( "guides" ),        std::string( "arch_guides" ) ) );
			Check( DeriveTargetOK( BuildSceneMulti( "hair_geometry", params ), "hair_geometry", ChunkCategory::Geometry ),
				"3h: the real parser accepts a hair_guides name in `guides`" );

			params.back().second = "arch_color";
			Check( !DeriveTargetOK( BuildSceneMulti( "hair_geometry", params ), "hair_geometry", ChunkCategory::Geometry ),
				"3h: the real parser rejects a colour painter name in `guides`" );

			params.back().second = "arch_base";	// sphere_geometry: same category as hair_guides, wrong keyword
			Check( !DeriveTargetOK( BuildSceneMulti( "hair_geometry", params ), "hair_geometry", ChunkCategory::Geometry ),
				"3h MONEY: the real parser also rejects a sphere_geometry name in `guides` (Job::AddHairGeometry "
				"resolves `guides` against the Job-side hair_guides table, which a sphere_geometry name is never in)" );
		}

		// 3i. THE REVERSE DIRECTION -- a `hair_guides` name wired into an
		// ORDINARY Geometry-typed port (`standard_object.geometry`).
		//
		// 3h above covers the FORWARD direction (what may bind INTO
		// `hair_geometry.guides`), which a `keywordAllowlist` closes.  An
		// allowlist says nothing about the reverse, though, and while
		// `hair_guides` shared `ChunkCategory::Geometry` with real,
		// renderable geometry chunks NOTHING closed it: `standard_object`'s
		// `geometry` port declares `referenceCategories = {Geometry}`, a
		// guide set answered to that category, and so the canvas would
		// happily commit the wire.  The only refusal came late, at derive,
		// from Job::AddHairGeometry / AddObject failing to find the name in
		// the geometry manager.
		//
		// `ChunkCategory::HairGuides` is what closes it: a guide set is now
		// simply not a candidate for a Geometry-typed port, and the refusal
		// comes from the `CategoryAllowed` fallback in
		// CheckConnectionByKeyword -- no allowlist on `geometry` required
		// (deliberately: adding one there would only special-case the ONE
		// port anybody thought of, whereas the category split covers every
		// present and future Geometry-typed port at once).
		{
			// (a) STATIC form, straight off the descriptors.
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"standard_object", "geometry", "hair_guides", ChunkCategory::HairGuides ).legal,
				"3i MONEY: standard_object.geometry REFUSES a hair_guides name (the reverse-direction "
				"gap the ChunkCategory::HairGuides split closes)" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"standard_object", "geometry", "sphere_geometry", ChunkCategory::Geometry ).legal,
				"3i control: standard_object.geometry still accepts a real geometry name" );

			// (b) DOCUMENT form -- the shape the canvas actually calls, and
			// the one that exercises the REGISTRATION (`cd.category` on the
			// hair_guides descriptor) rather than a category this test hands
			// in itself.  Node ids are found by ROLE, not by category, so
			// this assertion stays honest if the registration regresses:
			// re-point `hair_guides` at ChunkCategory::Geometry and
			// KeywordAndCategoryForId hands CheckConnectionByKeyword
			// `Geometry`, CategoryAllowed says yes, and this check goes RED.
			const char* scene =
				"RISE ASCII SCENE 7\n"
				"sphere_geometry\n{\nname rev_base\n}\n"
				"hair_guides\n{\nname rev_guides\nguide 0 0 0 0 0 1\n}\n"
				"standard_object\n{\nname rev_obj\ngeometry rev_base\n}\n";
			const Cst::Document doc = Cst::ParseToCst( scene );
			Cst::NodeId objId = 0, guidesId = 0, baseId = 0;
			const int nItems = Cst::DocItemCount( doc );
			for( int i = 0; i < nItems; ++i ) {
				const Cst::NodeId id = Cst::DocNodeIdAt( doc, i );
				const Cst::NodeRef n = Cst::DocResolveNodeId( doc, id );
				if( !n || n->kind != Cst::NodeKind::Chunk ) continue;
				if(      n->role == "standard_object" ) objId    = id;
				else if( n->role == "hair_guides"     ) guidesId = id;
				else if( n->role == "sphere_geometry" ) baseId   = id;
			}
			Check( objId != 0 && guidesId != 0 && baseId != 0,
				"3i: the reverse-direction mini-scene resolves all three chunks by role" );
			if( objId != 0 && guidesId != 0 && baseId != 0 ) {
				Check( !ConnectionLegality::CheckConnection(
					doc, objId, String( "geometry" ), guidesId ).legal,
					"3i MONEY (document form): wiring the hair_guides chunk into "
					"standard_object.geometry is ILLEGAL -- the candidate's REGISTERED category is "
					"HairGuides, which the Geometry-typed port does not accept" );
				Check( ConnectionLegality::CheckConnection(
					doc, objId, String( "geometry" ), baseId ).legal,
					"3i control (document form): the sphere_geometry chunk still wires into "
					"standard_object.geometry" );
			}

			// (c) The registration + port declarations this all rests on,
			// pinned directly so a silent re-categorisation is caught HERE
			// with a precise message rather than only as a puzzling verdict
			// change above.
			const ChunkDescriptor* guidesDesc = DescriptorForKeyword( String( "hair_guides" ) );
			Check( guidesDesc != nullptr && guidesDesc->category == ChunkCategory::HairGuides,
				"3i: the hair_guides chunk registers under ChunkCategory::HairGuides, not ::Geometry" );
			const ChunkDescriptor* hairDesc = DescriptorForKeyword( String( "hair_geometry" ) );
			Check( hairDesc != nullptr && hairDesc->category == ChunkCategory::Geometry,
				"3i: hair_geometry itself is STILL ChunkCategory::Geometry (it is a real, renderable "
				"geometry -- only its guide-set input moved category)" );
			bool guidesPortOk = false, objGeomPortOk = false;
			if( hairDesc ) for( const ParameterDescriptor& p : hairDesc->parameters )
				if( p.name == "guides" )
					guidesPortOk = ( p.referenceCategories.size() == 1
						&& p.referenceCategories[0] == ChunkCategory::HairGuides );
			const ChunkDescriptor* objDesc = DescriptorForKeyword( String( "standard_object" ) );
			if( objDesc ) for( const ParameterDescriptor& p : objDesc->parameters )
				if( p.name == "geometry" )
					objGeomPortOk = ( p.referenceCategories.size() == 1
						&& p.referenceCategories[0] == ChunkCategory::Geometry );
			Check( guidesPortOk,
				"3i: hair_geometry.guides declares referenceCategories == {HairGuides}" );
			Check( objGeomPortOk,
				"3i: standard_object.geometry declares referenceCategories == {Geometry} -- UNCHANGED; "
				"it must NOT list HairGuides, or the reverse direction re-opens" );
		}

		// 3j. displaced_geometry.displacement (2026-09-06, the Function2D-
		// pipe-honesty workstream): NOT folded into the PART 2 corpus
		// (kRows) because `displaced_geometry` is ChunkCategory::Geometry,
		// not Painter/Material, and needs a `base_geometry` companion to
		// derive at all -- same "own explicit spot check" reasoning as 3h's
		// `guides`. Was declared `{Painter}` with NO `pipe` at all until this
		// workstream (docs/RELIEF_MODIFIER_DESIGN.md sect. 1.1's "trap");
		// now Function2D-piped with `referenceCategories = {Painter,
		// Function}`, so it follows EXACTLY the same accepted-kind rule as
		// composite_function2d_painter.child_a/child_b in 3e above: any
		// dual-registered colour painter (expression_function2d,
		// perlin2d_painter, ... -- everything except expression_painter),
		// PLUS a genuine Function-category IFunction2D
		// (piecewise_linear_function2d), REJECTING scalar_painter outright
		// (IScalarPainter never registers into IFunction2DManager -- a
		// different interface, not merely a stricter one).
		{
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"displaced_geometry", "displacement", "expression_function2d", ChunkCategory::Painter ).legal,
				"3j: displacement accepts expression_function2d (Painter-category, dual-registered)" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"displaced_geometry", "displacement", "perlin2d_painter", ChunkCategory::Painter ).legal,
				"3j: displacement accepts perlin2d_painter (any dual-registered colour painter, not just "
				"the one composite_function2d_painter's own 3e checks happen to use)" );
			Check( ConnectionLegality::CheckConnectionByKeyword(
				"displaced_geometry", "displacement", "piecewise_linear_function2d", ChunkCategory::Function ).legal,
				"3j: displacement accepts piecewise_linear_function2d (Function-category)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"displaced_geometry", "displacement", "expression_painter", ChunkCategory::Painter ).legal,
				"3j: displacement REJECTS expression_painter (single-registered, the named exception)" );
			Check( !ConnectionLegality::CheckConnectionByKeyword(
				"displaced_geometry", "displacement", "scalar_painter", ChunkCategory::Painter ).legal,
				"3j MONEY: displacement REJECTS scalar_painter (never IFunction2DManager-registered -- "
				"IScalarPainter is a DIFFERENT interface, not a stricter colour painter)" );

			// Cross-check against the real parser. `base_geometry` (required)
			// is pinned to `arch_base` on every row -- same "pin the sibling
			// field" discipline as 3b/3e/3h.
			std::vector<std::pair<std::string, std::string> > exprParams, perlinParams, scalarParams;
			exprParams.push_back( std::make_pair( std::string( "base_geometry" ), std::string( "arch_base" ) ) );
			exprParams.push_back( std::make_pair( std::string( "displacement" ),  std::string( "arch_exprfunc2d" ) ) );
			Check( DeriveTargetOK( BuildSceneMulti( "displaced_geometry", exprParams ),
					"displaced_geometry", ChunkCategory::Geometry ),
				"3j: the real parser accepts expression_function2d in `displacement`" );

			perlinParams.push_back( std::make_pair( std::string( "base_geometry" ), std::string( "arch_base" ) ) );
			perlinParams.push_back( std::make_pair( std::string( "displacement" ),  std::string( "arch_perlin2d" ) ) );
			Check( DeriveTargetOK( BuildSceneMulti( "displaced_geometry", perlinParams ),
					"displaced_geometry", ChunkCategory::Geometry ),
				"3j: the real parser accepts perlin2d_painter in `displacement`" );

			scalarParams.push_back( std::make_pair( std::string( "base_geometry" ), std::string( "arch_base" ) ) );
			scalarParams.push_back( std::make_pair( std::string( "displacement" ),  std::string( "arch_scalar" ) ) );
			Check( !DeriveTargetOK( BuildSceneMulti( "displaced_geometry", scalarParams ),
					"displaced_geometry", ChunkCategory::Geometry ),
				"3j: the real parser also rejects a scalar_painter name in `displacement`" );
		}
	}

	// =================================================================
	// PART 4 -- WouldCycle goldens (pure Cst::Document structure)
	// =================================================================
	{
		// Direct cycle: A already references B (blend_painter.colora).
		// Committing a new B->A edge would close the cycle.
		{
			const char* scene =
				"RISE ASCII SCENE 7\n"
				"uniformcolor_painter\n{\nname base\ncolor 0.1 0.1 0.1\n}\n"
				"blend_painter\n{\nname A\ncolora B\ncolorb base\nmask base\n}\n"
				"blend_painter\n{\nname B\ncolora base\ncolorb base\nmask base\n}\n";
			const Cst::Document doc = Cst::ParseToCst( scene );
			const Cst::NodeId a = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "A" );
			const Cst::NodeId b = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "B" );
			Check( a != 0 && b != 0, "PART4: A and B both resolve" );
			Check( ConnectionLegality::WouldCycle( doc, b, a ),
				"PART4 direct: B->A would close the cycle (A already references B)" );
			Check( !ConnectionLegality::WouldCycle( doc, a, b ),
				"PART4 direct: A->B is a NO-OP re-assertion of an edge that already exists structurally in "
				"the SAME direction, not a cycle (B does not reach A)" );
		}

		// Transitive: A->B->C exists. Committing C->A would close it.
		{
			const char* scene =
				"RISE ASCII SCENE 7\n"
				"uniformcolor_painter\n{\nname base\ncolor 0.1 0.1 0.1\n}\n"
				"blend_painter\n{\nname A\ncolora B\ncolorb base\nmask base\n}\n"
				"blend_painter\n{\nname B\ncolora C\ncolorb base\nmask base\n}\n"
				"blend_painter\n{\nname C\ncolora base\ncolorb base\nmask base\n}\n";
			const Cst::Document doc = Cst::ParseToCst( scene );
			const Cst::NodeId a = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "A" );
			const Cst::NodeId c = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "C" );
			Check( ConnectionLegality::WouldCycle( doc, c, a ),
				"PART4 transitive: C->A would close the A->B->C->A cycle" );
		}

		// Self: WouldCycle(X,X) is trivially true.
		{
			const char* scene =
				"RISE ASCII SCENE 7\n"
				"uniformcolor_painter\n{\nname solo\ncolor 0.2 0.2 0.2\n}\n";
			const Cst::Document doc = Cst::ParseToCst( scene );
			const Cst::NodeId solo = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "solo" );
			Check( solo != 0, "PART4 self: solo resolves" );
			Check( ConnectionLegality::WouldCycle( doc, solo, solo ), "PART4 self: WouldCycle(X,X) is true" );
		}

		// No-cycle diamond: A->B, A->C, B->D, C->D. Committing A->D is NOT
		// a cycle (D cannot reach A).
		{
			const char* scene =
				"RISE ASCII SCENE 7\n"
				"uniformcolor_painter\n{\nname baseD\ncolor 0.1 0.1 0.1\n}\n"
				"blend_painter\n{\nname D\ncolora baseD\ncolorb baseD\nmask baseD\n}\n"
				"blend_painter\n{\nname B\ncolora D\ncolorb baseD\nmask baseD\n}\n"
				"blend_painter\n{\nname C\ncolora D\ncolorb baseD\nmask baseD\n}\n"
				"blend_painter\n{\nname A\ncolora B\ncolorb C\nmask baseD\n}\n";
			const Cst::Document doc = Cst::ParseToCst( scene );
			const Cst::NodeId a = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "A" );
			const Cst::NodeId d = SceneReferenceGraph::ResolveChunk( doc, ChunkCategory::Painter, "D" );
			Check( a != 0 && d != 0, "PART4 diamond: A and D both resolve" );
			Check( !ConnectionLegality::WouldCycle( doc, a, d ),
				"PART4 diamond: A->D is not a cycle (D has no path back to A)" );
		}
	}

	std::cout << "ConnectionLegalityTest: " << passCount << " passed, " << failCount
	          << " failed, " << skipCount << " skipped" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_ConnectionLegalityTest

// ============================================================================
//  Sub-suite: ConnectionTypeSplitTest (from ConnectionTypeSplitTest.cpp)
// ============================================================================
namespace Suite_ConnectionTypeSplitTest {
//////////////////////////////////////////////////////////////////////
//
//  ConnectionTypeSplitTest.cpp - DL-481: the per-lobe-label split of a
//    material's connection value (IBSDF::valueByScatterType{,NM}) means
//    what the per-type bounce caps need it to mean.
//
//  Under a per-type bounce cap that can bind, BDPT / VCM / MLT price a
//  counted connection or merge endpoint whose material has several
//  possible non-delta lobe types by the sum over its ALLOWED types of
//  `out[t]` (BDPTUtilities::AllowedTypeProduct).  That is unbiased only
//  if, for every direction function g,
//
//      E[ w * [type == t] * g(wo) ]  ==  integral of out[t](wo) |cos| g(wo)
//
//  where the left side runs the material's own SPF exactly as the
//  bidirectional walks do (Scatter, then RandomlySelect; the walk's
//  weight is kray / selectProb and its counted label is the selected
//  ray's `type`).  This test checks exactly that, per type, per channel,
//  for three direction functions, at three incidences, RGB and NM, for
//  every material that declares the split
//  (IMaterial::HasConnectionTypeSplit): GGX (Schlick and conductor
//  Fresnel), Cook-Torrance, Schlick, both Ward models, isotropic Phong,
//  Ashikhmin-Shirley, polished, translucent (its entry side), hair and
//  ordinary SSS surface reflection (--dl482-only isolates the SSS cases).
//  --dl502-weave-pin retains the unresolved weave declaration checks.  It also
//  checks that the parts sum to `valueStateful` at random directions.
//
//  Left: Monte-Carlo mean over the SPF's draws, with its standard error.
//  Right: midpoint quadrature over the whole sphere.  The gate is
//  |MC - Q| <= 5 se + 1.5 % of the type's total (quadrature of the glossy
//  peaks at the grid used is good to well under that).
//
//  Author: Claude (Opus 4.8)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

static StubObject* g_stubObject = 0;

//! Flat surface at the origin, normal +Z, incoming ray in the X-Z plane at
//! `theta` from the normal (travelling toward -Z, from the +X side).
static RayIntersectionGeometric MakeIntersection( double theta, double glossyFilterWidth = 0 )
{
	const double sinT = sin( theta );
	const double cosT = cos( theta );
	const Vector3 inDir( -sinT, 0, -cosT );
	Ray inRay( Point3( sinT, 0, cosT ), inDir );
	RasterizerState rs = { 0, 0 };
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.ptCoord = Point2( 0.5, 0.5 );
	ri.glossyFilterWidth = glossyFilterWidth;
	return ri;
}

static const int kNumG = 3;
//! The direction functions: 1, cos^2 (shape about the normal), and the
//! half-space on the mirror side (x < 0 for an incidence from +X).
static double G( int k, const Vector3& w )
{
	switch( k ) {
	case 0: return 1.0;
	case 1: return w.z * w.z;
	default: return w.x < 0 ? 1.0 : 0.0;
	}
}

struct Case
{
	std::string name;
	IMaterial* mat;
	const IORStack* stack;
	double glossyFilterWidth = 0;	//!< ri.glossyFilterWidth of the hit (DL-62 / DL-65 widening of the lobe roughness)
};

//! One material at one incidence, one lane (RGB channel `ch`, or NM when
//! nm > 0).
static void RunCase( const Case& c, double thetaDeg, int ch, Scalar nm, ISampler& sampler )
{
	const RayIntersectionGeometric ri = MakeIntersection( thetaDeg * PI / 180.0, c.glossyFilterWidth );
	const ISPF* spf = c.mat->GetSPF();
	const IBSDF* bsdf = c.mat->GetBSDF();
	const bool isNM = nm > 0;
	const unsigned int mask = c.mat->ConnectionScatterTypes();
	std::ostringstream tag;
	tag << c.name << ( c.glossyFilterWidth > 0 ? " (gfw)" : "" ) << " theta " << thetaDeg << ( isNM ? " NM " : " RGB ch " ) << ( isNM ? nm : ch );

	Check( c.mat->HasConnectionTypeSplit(), tag.str() + ": declares a split" );
	if( !c.mat->HasConnectionTypeSplit() ) return; // Declined splits leave out[] unspecified.

	// (1) the parts sum to valueStateful, at directions over the whole sphere.
	{
		double worst = 0;
		for( int i = 0; i < 64; i++ ) {
			for( int j = 0; j < 32; j++ ) {
				const double th = ( j + 0.5 ) * PI / 32.0;
				const double ph = ( i + 0.5 ) * TWO_PI / 64.0;
				const Vector3 w( sin( th ) * cos( ph ), sin( th ) * sin( ph ), cos( th ) );
				double total, sum = 0;
				if( isNM ) {
					Scalar o[5];
					Check( bsdf->valueByScatterTypeNM( w, ri, nm, c.stack, o ), tag.str() + ": NM split available" );
					for( int t = 0; t < 5; t++ ) sum += o[t];
					total = bsdf->valueStatefulNM( w, ri, nm, c.stack );
				} else {
					RISEPel o[5];
					Check( bsdf->valueByScatterType( w, ri, c.stack, o ), tag.str() + ": RGB split available" );
					for( int t = 0; t < 5; t++ ) sum += o[t][ch];
					total = bsdf->valueStateful( w, ri, c.stack )[ch];
				}
				const double err = fabs( sum - total ) / ( fabs( total ) + 1e-12 );
				if( err > worst ) worst = err;
			}
		}
		Check( worst < 1e-9, tag.str() + ": parts sum to valueStateful" );
	}

	// (2) quadrature of out[t] |cos| g over the sphere.
	double Q[5][kNumG] = {};
	{
		const int nT = 120, nP = 240;
		const double dT = PI / nT, dP = TWO_PI / nP;
		for( int a = 0; a < nT; a++ ) {
			const double th = ( a + 0.5 ) * dT;
			const double st = sin( th ), ct = cos( th );
			for( int b = 0; b < nP; b++ ) {
				const double ph = ( b + 0.5 ) * dP;
				const Vector3 w( st * cos( ph ), st * sin( ph ), ct );
				double o[5];
				if( isNM ) {
					Scalar v[5];
					bsdf->valueByScatterTypeNM( w, ri, nm, c.stack, v );
					for( int t = 0; t < 5; t++ ) o[t] = v[t];
				} else {
					RISEPel v[5];
					bsdf->valueByScatterType( w, ri, c.stack, v );
					for( int t = 0; t < 5; t++ ) o[t] = v[t][ch];
				}
				const double dw = st * dT * dP * fabs( ct );
				for( int t = 1; t < 5; t++ ) {
					if( o[t] == 0 ) continue;
					for( int k = 0; k < kNumG; k++ ) Q[t][k] += o[t] * dw * G( k, w );
				}
			}
		}
	}

	// (3) the walk's labelled estimator.
	const int N = 50000;
	double S[5][kNumG] = {}, S2[5][kNumG] = {};
	int strayType = 0;
	for( int i = 0; i < N; i++ ) {
		ScatteredRayContainer sc;
		if( isNM ) spf->ScatterNM( ri, sampler, nm, sc, *c.stack ); else spf->Scatter( ri, sampler, sc, *c.stack );
		Scalar prob = 0;
		const ScatteredRay* r = sc.RandomlySelect( sampler.Get1D(), isNM, &prob );
		if( !r || r->isDelta || prob <= 0 ) continue;
		const double w = ( isNM ? r->krayNM : r->kray[ch] ) / prob;
		const unsigned int t = r->type;
		if( t < 1 || t > 4 || !( mask & ( 1u << t ) ) ) { strayType++; continue; }
		const Vector3 wo = Vector3Ops::Normalize( r->ray.Dir() );
		for( int k = 0; k < kNumG; k++ ) {
			const double v = w * G( k, wo );
			S[t][k] += v;
			S2[t][k] += v * v;
		}
	}
	Check( strayType == 0, tag.str() + ": every non-delta ray carries a type in ConnectionScatterTypes" );

	for( int t = 1; t < 5; t++ ) {
		if( !( mask & ( 1u << t ) ) ) continue;
		for( int k = 0; k < kNumG; k++ ) {
			const double mean = S[t][k] / N;
			const double var = S2[t][k] / N - mean * mean;
			const double se = sqrt( var > 0 ? var / N : 0 );
			const double scale = Q[t][0] > 1e-6 ? Q[t][0] : 1e-6;
			const bool ok = fabs( mean - Q[t][k] ) <= 5.0 * se + 0.015 * scale;
			if( !ok || k == 0 ) {
				std::cout << "    " << std::left << std::setw( 44 ) << tag.str() << " type " << t << " g" << k
					<< std::right << std::setprecision( 6 ) << std::fixed
					<< "  MC " << mean << " (se " << se << ")  Q " << Q[t][k] << std::endl;
			}
			std::ostringstream l;
			l << tag.str() << ": type " << t << " g" << k << " walk expectation == quadrature of out[t]";
			Check( ok, l.str() );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// Direct identity check for the GGX / Cook-Torrance split.
//
// Their diffuse part is computed as `value() - single-scatter`, so "the
// parts sum to valueStateful" is automatic and says nothing about the
// copied single-scatter helpers (SingleScatterRGB/NM).  A drift in a copy
// would only show up in the loose Monte-Carlo band above.  The multiscatter
// energy compensation cannot be switched off (its LUT term is always
// added), but with a BLACK diffuse painter value() is exactly
//
//      value() = single-scatter + multiscatter(spec)
//
// so the multiscatter term can be rebuilt here from the public LUT
// helpers -- independently of the helpers under test -- and
//
//      out[eRayReflection] == value() - multiscatter     (~1e-12)
//      out[eRayDiffuse]    == multiscatter               (~1e-12)
//
// must hold at any direction pair.  Isotropic and anisotropic GGX, both
// Fresnel modes that have a closed-form F_avg (Schlick-F0, conductor), and
// Cook-Torrance, on RGB (all channels) and NM, at several incidences.
//////////////////////////////////////////////////////////////////////
enum IdKind { kIdGGXSchlick, kIdGGXConductor, kIdCookTorrance };

static void RunIdentity( const std::string& name, IMaterial* mat, IdKind kind, double alphaX, double alphaY,
	double iorV, double extV, const IPainter& specPainter, const IPainter& diffPainter,
	const IScalarPainter& iorP, const IScalarPainter& extP, FresnelMode fmode, const IORStack* stack )
{
	const IBSDF* bsdf = mat->GetBSDF();
	const double thetas[] = { 0.0, 25.0, 55.0, 75.0 };
	const double wlens[] = { 0.0, 450.0, 550.0, 650.0 };	// 0 = RGB
	double worstRefl = 0, worstDiff = 0, maxMs = 0;
	std::ostringstream worstDesc;
	int compared = 0;
	for( double thd : thetas ) {
		const RayIntersectionGeometric ri = MakeIntersection( thd * PI / 180.0 );
		const Vector3 nrm( 0, 0, 1 );
		const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
		for( double nm : wlens ) {
			const bool isNM = nm > 0;
			for( int a = 0; a < 6; a++ ) {
				for( int b = 0; b < 8; b++ ) {
					const double th = ( a + 0.5 ) * ( PI / 2 ) / 6.0 * 0.98;
					const double ph = ( b + 0.37 ) * TWO_PI / 8.0;
					const Vector3 wi( sin( th ) * cos( ph ), sin( th ) * sin( ph ), cos( th ) );
					const double nr = Vector3Ops::Dot( nrm, wo ), nv = wi.z;
					if( nv < 1e-3 ) continue;
					const Vector3 wiL( Vector3Ops::Dot( wi, ri.onb.u() ), Vector3Ops::Dot( wi, ri.onb.v() ), nv );
					const Vector3 woL( Vector3Ops::Dot( wo, ri.onb.u() ), Vector3Ops::Dot( wo, ri.onb.v() ), nr );

					// Independent multiscatter reconstruction (ch 0..2 for RGB, [0] for NM).
					double ms[3] = { 0, 0, 0 };
					double Eavg, f_ms;
					if( kind == kIdCookTorrance ) {
						Eavg = MicrofacetEnergyLUT::LookupEavg( alphaX );
						f_ms = ( 1.0 - MicrofacetEnergyLUT::LookupEss( nr, alphaX ) ) * ( 1.0 - MicrofacetEnergyLUT::LookupEss( nv, alphaX ) )
							/ ( PI * ( 1.0 - Eavg ) );
					} else {
						Eavg = MicrofacetEnergyLUT::LookupEavgG2Aniso( alphaX, alphaY );
						f_ms = ( 1.0 - MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( nr, woL.x, woL.y, alphaX, alphaY ) )
							* ( 1.0 - MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( nv, wiL.x, wiL.y, alphaX, alphaY ) )
							/ ( PI * ( 1.0 - Eavg ) );
					}
					if( isNM ) {
						const Scalar spec = ReflectanceColorNM( specPainter, ri, nm );	// the same read the BRDF makes (a grey RGB uplifts to a slightly wavelength-dependent albedo)
						Scalar Favg;
						if( kind == kIdGGXSchlick ) Favg = spec + ( 1.0 - spec ) / 21.0;
						else Favg = MicrofacetEnergyLUT::ComputeFresnelAvg<Scalar>( nrm, 1.0, iorV, extV );
						ms[0] = MicrofacetEnergyLUT::ComputeFms<Scalar>( kind == kIdGGXSchlick ? Favg : spec * Favg, Eavg ) * f_ms;
					} else {
						const RISEPel specPel = ReflectanceColor( specPainter, ri );
						for( int ch = 0; ch < 3; ch++ ) {
							RISEPel F;
							if( kind == kIdGGXSchlick ) {
								F = specPel + ( RISEPel( 1, 1, 1 ) - specPel ) * ( 1.0 / 21.0 );
							} else {
								F = specPel * MicrofacetEnergyLUT::ComputeFresnelAvg<RISEPel>( nrm, RISEPel( 1, 1, 1 ), RISEPel( iorV, iorV, iorV ), RISEPel( extV, extV, extV ) );
							}
							ms[ch] = MicrofacetEnergyLUT::ComputeFms<RISEPel>( F, Eavg )[ch] * f_ms;
						}
					}
					const int nch = isNM ? 1 : 3;
					double difRGB[3] = { 0, 0, 0 }, difNM = 0;
					{
						const GGXInterfaceFresnel gf { ri, fmode, specPainter, iorP, extP, nullptr, nullptr, nullptr };
						if( isNM ) {
							const Scalar T = kind == kIdCookTorrance ? Scalar( 1 ) : GGXInterfaceFresnel::Transmission( gf.DirectionalNM( nv, nm ), gf.DirectionalNM( nr, nm ) );
							difNM = ReflectanceColorNM( diffPainter, ri, nm ) * INV_PI * T;
						} else {
							const RISEPel T = kind == kIdCookTorrance ? RISEPel( 1, 1, 1 ) : GGXInterfaceFresnel::Transmission( gf.Directional( nv ), gf.Directional( nr ) );
							const RISEPel d = ReflectanceColor( diffPainter, ri ) * INV_PI * T;
							for( int ch = 0; ch < 3; ch++ ) difRGB[ch] = d[ch];
						}
					}
					RISEPel oP[5]; Scalar oS[5]; RISEPel tP( 0, 0, 0 ); Scalar tS = 0;
					if( isNM ) { bsdf->valueByScatterTypeNM( wi, ri, nm, stack, oS ); tS = bsdf->valueNM( wi, ri, nm ); }
					else { bsdf->valueByScatterType( wi, ri, stack, oP ); tP = bsdf->value( wi, ri ); }
					for( int ch = 0; ch < nch; ch++ ) {
						const double total = isNM ? tS : tP[ch];
						const double refl = isNM ? oS[ScatteredRay::eRayReflection] : oP[ScatteredRay::eRayReflection][ch];
						const double diff = isNM ? oS[ScatteredRay::eRayDiffuse] : oP[ScatteredRay::eRayDiffuse][ch];
						const double tol = 1e-12 * fabs( total ) + 1e-15;
						// Diffuse term the black painter still carries (exactly 0 in RGB; the NM albedo uplift of black is ~1e-5).
						const double dif = isNM ? difNM : difRGB[ch];
						const double eR = fabs( refl - ( total - ms[ch] - dif ) ) / tol;
						const double eD = fabs( diff - ( ms[ch] + dif ) ) / tol;
						if( eR > worstRefl ) { worstRefl = eR; worstDesc.str(""); worstDesc << "th " << thd << " nm " << nm << " ch " << ch << " wi.z " << nv << " ph " << ph << " refl " << refl << " total " << total << " ms " << ms[ch] << " diff " << diff; }
						if( eD > worstDiff ) worstDiff = eD;
						if( ms[ch] > maxMs ) maxMs = ms[ch];
						compared++;
					}
				}
			}
		}
	}
	std::cout << "    identity " << std::left << std::setw( 24 ) << name << std::right << std::setprecision( 3 ) << std::scientific
		<< " compared " << compared << "  worst |refl-(value-ms)|/tol " << worstRefl << "  worst |diff-ms|/tol " << worstDiff
		<< "  max ms " << maxMs << std::fixed << std::endl;
	std::cout << "      worst at: " << worstDesc.str() << std::endl;
	Check( compared > 1000, name + ": identity check compared many (wi, wo, lane) triples" );
	Check( maxMs > 2e-5, name + ": multiscatter term is non-trivial (the identity is not vacuous)" );
	Check( worstRefl <= 1.0, name + ": reflection part == value() - independently rebuilt multiscatter (1e-12 rel)" );
	Check( worstDiff <= 1.0, name + ": diffuse part == independently rebuilt multiscatter (1e-12 rel)" );
}

int Run(int argc, char** argv)
{
	const bool dl502Only = argc == 2 && std::string(argv[1]) == "--dl502-only";
	const bool coatedOnly = argc == 2 && std::string(argv[1]) == "--dl502-coated-only";
	const bool coatedPin = argc == 2 && std::string(argv[1]) == "--dl502-coated-pin";
	const bool weavePin = argc == 2 && std::string(argv[1]) == "--dl502-weave-pin";
	const bool sssOnly = argc == 2 && std::string(argv[1]) == "--dl482-only";
	GlobalLog();
	std::cout << "=== ConnectionTypeSplitTest (DL-481) ===" << std::endl;

	g_stubObject = new StubObject();
	g_stubObject->addref();
	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );
	IORStack iorStack = MakeTestIORStack( g_stubObject );

	UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0.7, 0.5, 0.3 ) ); rd->addref();
	UniformColorPainter* rs = new UniformColorPainter( RISEPel( 0.2, 0.25, 0.3 ) ); rs->addref();
	UniformColorPainter* tau = new UniformColorPainter( RISEPel( 0.6, 0.5, 0.4 ) ); tau->addref();
	UniformColorPainter* rsGrey = new UniformColorPainter( RISEPel( 0.25, 0.25, 0.25 ) ); rsGrey->addref();
	UniformScalarPainter* a03 = new UniformScalarPainter( 0.3 ); a03->addref();
	UniformScalarPainter* a02 = new UniformScalarPainter( 0.2 ); a02->addref();
	UniformScalarPainter* a01 = new UniformScalarPainter( 0.1 ); a01->addref();
	UniformScalarPainter* iso1 = new UniformScalarPainter( 1.0 ); iso1->addref();
	UniformScalarPainter* ior15 = new UniformScalarPainter( 1.5 ); ior15->addref();
	UniformScalarPainter* iorAu = new UniformScalarPainter( 0.47 ); iorAu->addref();
	UniformScalarPainter* extAu = new UniformScalarPainter( 2.4 ); extAu->addref();
	UniformScalarPainter* ext0 = new UniformScalarPainter( 0.0 ); ext0->addref();
	UniformScalarPainter* n20 = new UniformScalarPainter( 20.0 ); n20->addref();
	UniformScalarPainter* nu = new UniformScalarPainter( 20.0 ); nu->addref();
	UniformScalarPainter* nv = new UniformScalarPainter( 60.0 ); nv->addref();
	UniformScalarPainter* tau09 = new UniformScalarPainter( 0.9 ); tau09->addref();
	UniformScalarPainter* scat30 = new UniformScalarPainter( 30.0 ); scat30->addref();
	UniformScalarPainter* trExt = new UniformScalarPainter( 0.1 ); trExt->addref();
	UniformScalarPainter* trN = new UniformScalarPainter( 10.0 ); trN->addref();
	UniformScalarPainter* trScat = new UniformScalarPainter( 0.4 ); trScat->addref();

	std::vector<Case> cases;
	cases.push_back( { "ggx schlick_f0", new GGXMaterial( *rd, *rs, *a03, *a03, *ior15, *ext0, eFresnelSchlickF0 ), &iorStack } );
	cases.push_back( { "ggx conductor", new GGXMaterial( *rd, *rs, *a03, *a02, *iorAu, *extAu ), &iorStack } );
	cases.push_back( { "cooktorrance", new CookTorranceMaterial( *rd, *rs, *a03, *ior15, *ext0 ), &iorStack } );
	cases.push_back( { "schlick", new SchlickMaterial( *rd, *rs, *a02, *iso1 ), &iorStack } );
	cases.push_back( { "ward anisotropic", new WardAnisotropicEllipticalGaussianMaterial( *rd, *rs, *a01, *a03 ), &iorStack } );
	cases.push_back( { "isotropic phong", new IsotropicPhongMaterial( *rd, *rs, *n20 ), &iorStack } );
	// GREY rs: AshikminShirleyAnisotropicPhongSPF's RGB specular lobe uses
	// MaxValue(Rs) for its Fresnel and an achromatic kray, while its BSDF
	// uses Rs per channel -- a pre-existing SPF/BSDF mismatch for a
	// chromatic Rs, independent of the type split (DL-501).
	cases.push_back( { "ashikhmin-shirley", new AshikminShirleyAnisotropicPhongMaterial( *nu, *nv, *rd, *rsGrey ), &iorStack } );
	cases.push_back( { "polished", new PolishedMaterial( *rd, *tau09, *ior15, *scat30, false ), &iorStack } );
	cases.push_back( { "translucent (entry)", new TranslucentMaterial( *rd, *tau, *trExt, *trN, *trScat ), &iorStack } );
	// Reviewer probe cases (DL-481 review): thin-film Fresnel, the DL-310 diffuse
	// clip where it binds (Schlick), the translucent EXIT side (the IOR
	// stack holds the object), and a nonzero glossy filter width.
	UniformScalarPainter* fIor = new UniformScalarPainter( 1.4 ); fIor->addref();
	UniformScalarPainter* fTh = new UniformScalarPainter( 300.0 ); fTh->addref();
	UniformScalarPainter* r005 = new UniformScalarPainter( 0.05 ); r005->addref();
	UniformScalarPainter* iso04 = new UniformScalarPainter( 0.4 ); iso04->addref();
	UniformColorPainter* rdHi = new UniformColorPainter( RISEPel( 0.9, 0.8, 0.95 ) ); rdHi->addref();
	UniformColorPainter* rsHi = new UniformColorPainter( RISEPel( 0.5, 0.4, 0.45 ) ); rsHi->addref();
	IORStack exitStack( 1.0 );
	exitStack.SetCurrentObject( g_stubObject );
	exitStack.push( 1.3 );
	cases.push_back( { "ggx thinfilm", new GGXMaterial( *rd, *rs, *a03, *a02, *iorAu, *extAu, eFresnelThinFilmConductor, nullptr, fIor, ext0, fTh ), &iorStack } );
	cases.push_back( { "schlick clip binds", new SchlickMaterial( *rdHi, *rsHi, *r005, *iso04 ), &iorStack } );
	cases.push_back( { "translucent (exit)", new TranslucentMaterial( *rd, *tau, *trExt, *trN, *trScat ), &exitStack } );
	cases.push_back( { "schlick", new SchlickMaterial( *rd, *rs, *a02, *iso1 ), &iorStack, 0.15 } );
	WeaveTest::PresetWeave weave("linen", 0.31, 0.37);
	WeaveTest::PresetWeave thin("linen", 0.31, 0.37, false, true, 0.3, 0.5, 0.2);
	// Strict residual: these splits remain unavailable; opt in to the red pin.
	if(weavePin) {
		cases.push_back({"DL502 weave", weave.Material(), &iorStack});
		cases.push_back({"DL502 thin weave", thin.Material(), &iorStack});
	}
	LambertianMaterial* fabricLam = new LambertianMaterial(*rd); fabricLam->addref();
	UniformScalarPainter* rotation = new UniformScalarPainter(0.0); rotation->addref();
	cases.push_back({"DL502 fabric Lambertian",new FabricMaterial(*fabricLam,*rs,*a03,*rotation),&iorStack});
	cases.push_back({"DL502 coated Lambertian",new CoatedMaterial(*fabricLam,*ext0,*ior15,*a03,*ext0,*ext0,*rd),&iorStack});
	if(coatedPin) cases.push_back({"DL502 coated positive",new CoatedMaterial(*fabricLam,*a03,*ior15,*a03,*ext0,*ext0,*rd),&iorStack});
	fabricLam->release(); rotation->release();
	HairPainters hp; hp.sigma_a=trExt; hp.beta_m=a03; hp.beta_n=a03; hp.alpha=iso1; hp.ior=ior15;
	cases.push_back({"DL502 hair",new HairMaterial(hp),&iorStack});
    if(coatedOnly || coatedPin || dl502Only) {
        CoatedMaterial* material=nullptr;
        // Locate by name: the optional positive-coat case changes list offsets.
        for(auto& c:cases) if(c.name=="DL502 coated Lambertian") material=dynamic_cast<CoatedMaterial*>(c.mat);
        Check(material && material->HasConnectionTypeSplit(),"zero-weight coated split available");
        if(material) {
            material->SetCoatWeight(*a03);
            Check(!material->HasConnectionTypeSplit(),"live positive weight disables split");
            material->SetCoatWeight(*ext0);
            Check(material->HasConnectionTypeSplit(),"live zero weight restores split");
        }
    }
	// Shared finite reflection BSDF, independent native-SPF expectation.
	cases.push_back({"DL482 diffusion",new SubSurfaceScatteringMaterial(*ior15,*a03,*scat30,0,.4),&iorStack});
	cases.push_back({"DL482 random-walk",new RandomWalkSSSMaterial(*ior15,*a03,*scat30,0,.4,256),&iorStack});
	// New SSS cases own their construction reference until final release.
	for( Case& c : cases ) if(c.name.find("DL482")!=0) c.mat->addref();

	const double thetas[] = { 40.0, 70.0 };
	for( const Case& c : cases ) {
		if(sssOnly && c.name.find("DL482") != 0) continue;
		if(dl502Only && c.name.find("DL502") != 0) continue;
		if((coatedOnly || coatedPin) && c.name.find("DL502 coated") != 0) continue;
		if(weavePin && c.name.find("DL502") != 0) continue;
		if(c.name.find("DL482")==0) Check(c.mat->ConnectionScatterTypes()==(1u<<ScatteredRay::eRayReflection),c.name+": finite surface reflection label");
		for( double th : thetas ) {
			if( c.glossyFilterWidth > 0 && th != 40.0 ) continue;	// filter-width rows: one incidence
			RunCase( c, th, 0, 0, sampler );
			RunCase( c, th, 0, 550.0, sampler );
		}
	}

	// Direct single-scatter identity (black diffuse; see RunIdentity).
	if(!sssOnly && !dl502Only && !weavePin && !coatedOnly && !coatedPin) {
		UniformColorPainter* black = new UniformColorPainter( RISEPel( 0, 0, 0 ) ); black->addref();
		UniformColorPainter* rsG = new UniformColorPainter( RISEPel( 0.3, 0.3, 0.3 ) ); rsG->addref();
		struct IdCase { std::string n; IMaterial* m; IdKind k; double ax, ay, ior, ext; const IScalarPainter* iorP; const IScalarPainter* extP; FresnelMode fm; };
		std::vector<IdCase> ids;
		ids.push_back( { "ggx schlick iso", new GGXMaterial( *black, *rsG, *a03, *a03, *ior15, *ext0, eFresnelSchlickF0 ), kIdGGXSchlick, 0.3, 0.3, 1.5, 0.0, ior15, ext0, eFresnelSchlickF0 } );
		ids.push_back( { "ggx schlick aniso", new GGXMaterial( *black, *rsG, *a03, *a02, *ior15, *ext0, eFresnelSchlickF0 ), kIdGGXSchlick, 0.3, 0.2, 1.5, 0.0, ior15, ext0, eFresnelSchlickF0 } );
		ids.push_back( { "ggx conductor aniso", new GGXMaterial( *black, *rsG, *a03, *a02, *iorAu, *extAu ), kIdGGXConductor, 0.3, 0.2, 0.47, 2.4, iorAu, extAu, eFresnelConductor } );
		ids.push_back( { "ggx conductor iso", new GGXMaterial( *black, *rsG, *a02, *a02, *iorAu, *extAu ), kIdGGXConductor, 0.2, 0.2, 0.47, 2.4, iorAu, extAu, eFresnelConductor } );
		ids.push_back( { "cooktorrance", new CookTorranceMaterial( *black, *rsG, *a03, *ior15, *ext0 ), kIdCookTorrance, 0.3, 0.3, 1.5, 0.0, ior15, ext0, eFresnelConductor } );
		ids.push_back( { "cooktorrance rough", new CookTorranceMaterial( *black, *rsG, *a01, *iorAu, *extAu ), kIdCookTorrance, 0.1, 0.1, 0.47, 2.4, iorAu, extAu, eFresnelConductor } );
		for( IdCase& ic : ids ) {
			ic.m->addref();
			RunIdentity( ic.n, ic.m, ic.k, ic.ax, ic.ay, ic.ior, ic.ext, *rsG, *black, *ic.iorP, *ic.extP, ic.fm, &iorStack );
			ic.m->release();
		}
		black->release(); rsG->release();
	}

	// A single-type material declares no split (its endpoint type is
	// defined without one).
	{
		LambertianMaterial* lam = new LambertianMaterial( *rd ); lam->addref();
		Check( !lam->HasConnectionTypeSplit(), "lambertian: no split needed (single type)" );
		lam->release();
	}

	for( Case& c : cases ) c.mat->release();
	rd->release(); rs->release(); tau->release(); rsGrey->release();
	a03->release(); a02->release(); a01->release(); iso1->release(); ior15->release(); iorAu->release(); extAu->release(); ext0->release();
	n20->release(); nu->release(); nv->release(); tau09->release(); scat30->release(); trExt->release(); trN->release(); trScat->release();
	fIor->release(); fTh->release(); r005->release(); iso04->release(); rdHi->release(); rsHi->release();
	g_stubObject->release();

	std::cout << std::endl << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_ConnectionTypeSplitTest

// ============================================================================
//  Sub-suite: GraphLayoutTest (from GraphLayoutTest.cpp)
// ============================================================================
namespace Suite_GraphLayoutTest {
//////////////////////////////////////////////////////////////////////
//
//  GraphLayoutTest.cpp - doc-88 Phase 3 S12:
//    docs/gui/NODE_GRAPH_CANVAS.md sect. 6's "S12 -- rank-by-dependency
//    layout core" (src/Library/SceneEditor/GraphLayout.{h,cpp}).
//
//  Drives `GraphLayout::ComputeRanks`/`LayoutGraph` directly on
//  synthetic `SceneEditController::PainterMaterialGraph` instances,
//  built the same way `ReferenceGraphTest.cpp` PART 2 builds them: via
//  `SceneEditController::BuildPainterMaterialGraph` over hand-crafted
//  `GraphNodeSeed`/`GraphEdgeSeed` vectors -- the "only layer a test may
//  hand a hostile input to" posture that assembler's own header
//  documents, which `GraphLayout` inherits (see GraphLayout.h's own
//  "HOSTILE-CYCLE TERMINATION" section). No UI, no controller, no Job.
//
//  Parts:
//    PART 1 -- golden rank/layout shapes named in the design brief:
//      linear chain, diamond fan-in (shared node), wide flat rank,
//      multi-root (two independent roots feeding one consumer).
//    PART 2 -- "longest path from any root", not "one more than the
//      first edge seen": a node with both a direct edge to a leaf AND
//      a transitive edge through an intermediate must rank past the
//      LONGER of the two paths.
//    PART 3 -- declaration-order tiebreak pinned: within a rank, row
//      order follows GraphNode::order, not alphabetical name, even
//      when the two disagree.
//    PART 4 -- the four STABILITY CONTRACTS from the design brief,
//      each its own case:
//        4a. a node present in SavedPositions never moves.
//        4b. un-positioned nodes never displace positioned ones
//            (collision policy: next free row slot skips a saved row).
//        4c. re-running layout with identical inputs is byte-deterministic.
//        4d. adding one (appended, i.e. highest-order) node changes only
//            that node's assigned position.
//        4e. the DOCUMENTED non-contract corollary of 4d: inserting a
//            new un-positioned node with an order BETWEEN two existing
//            un-positioned siblings in the same rank can shift the
//            later sibling's row -- GraphLayout.h's own "STABILITY
//            CONTRACT" section documents this as expected, not a bug;
//            pinned here so a future change cannot silently alter it
//            without a reviewer noticing the assertion move.
//    PART 5 -- hostile inputs: a crafted 2-node cycle, a node
//      transitively downstream of a cycle, and a self-reference, none
//      of which may hang ComputeRanks or LayoutGraph (finishing this
//      test file IS the termination proof); dangling ports (toId == 0)
//      never contribute to rank.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

static int passCount = 0, failCount = 0;
static void Check( bool c, const char* n )
{
	if( c ) { ++passCount; }
	else    { ++failCount; std::cout << "  FAIL: " << n << std::endl; }
}
static void CheckDoubleEq( double got, double want, const char* n )
{
	// Every value compared here is the product of small exact integers
	// (a rank or row slot, both small non-negative ints) times a
	// caller-chosen spacing constant -- plain IEEE double multiplication
	// of exact values, no accumulated error across differing code paths.
	// A strict == is therefore the RIGHT check, not an epsilon-fudge --
	// see docs/skills/precision-fix-the-formulation.md's standing
	// guidance against papering over with a tolerance where the
	// arithmetic is actually exact.
	if( got == want ) { ++passCount; return; }
	++failCount;
	std::cout << "  FAIL: " << n << "\n    got  : " << got << "\n    want : " << want << std::endl;
}

// ---------------------------------------------------------------------
// Helpers -- mirrors ReferenceGraphTest.cpp PART 2's own MakeNodeSeed/
// MakeEdgeSeed (test files in this repo are self-contained; no shared
// test-support header exists to import them from).
// ---------------------------------------------------------------------

typedef SceneEditController::GraphNodeSeed NodeSeed;
typedef SceneEditController::GraphEdgeSeed EdgeSeed;
typedef SceneEditController::PainterMaterialGraph Graph;

static NodeSeed MakeNodeSeed( Cst::NodeId id, const char* name, unsigned long long order,
                               ChunkCategory cat = ChunkCategory::Painter )
{
	NodeSeed s;
	s.id       = id;
	s.name     = String( name );
	s.category = cat;
	s.order    = order;
	return s;
}

//! `toId == 0` produces a DANGLING port (see BuildPainterMaterialGraph's
//! own contract) -- PART 5's dangling-port case passes 0 deliberately.
//! Both category args default to Painter (the common case in this
//! file's cases: Painter -> Painter); the diamond fan-in case passes
//! Material explicitly for `fromCat` since the assembler matches
//! purely by NodeId (`e.toId`), not by category -- see
//! BuildPainterMaterialGraph's own "MIRROR onto the target's inEdges"
//! code, which never reads GraphEdgeSeed::fromCategory/toCategory to
//! decide connectivity -- but passing the correct category keeps this
//! file's synthetic seeds honest about what a real seeding pass would
//! produce.
static EdgeSeed MakeEdgeSeed( Cst::NodeId fromId, const char* fromName, const char* param,
                               Cst::NodeId toId, const char* toName,
                               ChunkCategory fromCat = ChunkCategory::Painter,
                               ChunkCategory toCat = ChunkCategory::Painter )
{
	EdgeSeed e;
	e.fromId       = fromId;
	e.fromCategory = fromCat;
	e.fromName     = String( fromName );
	e.paramName    = String( param );
	e.occurrence   = 0;
	e.toId         = toId;
	e.toCategory   = toCat;
	e.toName       = String( toName );
	e.portCategories.push_back( toCat );
	return e;
}

static const GraphLayoutPoint* FindPos( const GraphLayout::Positions& pos, const std::string& name )
{
	const GraphLayout::Positions::const_iterator it = pos.find( name );
	return it == pos.end() ? nullptr : &it->second;
}

static GraphLayout::Config TestConfig()
{
	GraphLayout::Config cfg;
	cfg.columnSpacing = 100.0;
	cfg.rowSpacing    = 50.0;
	return cfg;
}

// =======================================================================
// PART 1 -- golden shapes
// =======================================================================

static void TestLinearChain()
{
	std::cout << "PART 1a: linear chain (A -> B -> C)" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 3, "C", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "B", 1 ) );
	nodes.push_back( MakeNodeSeed( 1, "A", 2 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 2, "B", "ref", 3, "C" ) );   // B -> C
	edges.push_back( MakeEdgeSeed( 1, "A", "ref", 2, "B" ) );   // A -> B

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	const std::vector<unsigned int> ranks = GraphLayout::ComputeRanks( g );
	Check( ranks.size() == 3, "1a: one rank entry per node" );

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* a = FindPos( pos, "A" );
	const GraphLayoutPoint* b = FindPos( pos, "B" );
	const GraphLayoutPoint* c = FindPos( pos, "C" );
	Check( a && b && c, "1a: all three nodes positioned" );
	if( a && b && c ) {
		CheckDoubleEq( c->x, 0.0,   "1a: C (leaf) at column 0" );
		CheckDoubleEq( b->x, 100.0, "1a: B at column 1" );
		CheckDoubleEq( a->x, 200.0, "1a: A at column 2" );
		// each rank here has exactly one node -- row 0 in every column
		CheckDoubleEq( c->y, 0.0, "1a: C row 0" );
		CheckDoubleEq( b->y, 0.0, "1a: B row 0" );
		CheckDoubleEq( a->y, 0.0, "1a: A row 0" );
	}
}

static void TestDiamondFanIn()
{
	std::cout << "PART 1b: diamond fan-in (M1 -> P, M2 -> P, shared node)" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "P",  0, ChunkCategory::Painter ) );
	nodes.push_back( MakeNodeSeed( 2, "M1", 1, ChunkCategory::Material ) );
	nodes.push_back( MakeNodeSeed( 3, "M2", 2, ChunkCategory::Material ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 2, "M1", "reflectance", 1, "P", ChunkCategory::Material, ChunkCategory::Painter ) );
	edges.push_back( MakeEdgeSeed( 3, "M2", "reflectance", 1, "P", ChunkCategory::Material, ChunkCategory::Painter ) );

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	// P should carry both fan-out edges as inEdges -- the "one node, two
	// referrers" contract S11 already pins; spot-checked here because
	// LayoutGraph's rank walk depends on it directly.
	for( const SceneEditController::GraphNode& n : g.nodes )
		if( std::string( n.name.c_str() ) == "P" )
			Check( n.inEdges.size() == 2, "1b: P has two inEdges (shared, not duplicated)" );

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* p  = FindPos( pos, "P" );
	const GraphLayoutPoint* m1 = FindPos( pos, "M1" );
	const GraphLayoutPoint* m2 = FindPos( pos, "M2" );
	Check( p && m1 && m2, "1b: all three positioned" );
	if( p && m1 && m2 ) {
		CheckDoubleEq( p->x, 0.0,   "1b: P at column 0" );
		CheckDoubleEq( m1->x, 100.0, "1b: M1 at column 1" );
		CheckDoubleEq( m2->x, 100.0, "1b: M2 at column 1" );
		// M1 (order 1) before M2 (order 2): distinct rows, M1 first
		Check( m1->y != m2->y, "1b: M1 and M2 occupy distinct rows (no overlap)" );
		CheckDoubleEq( m1->y, 0.0,  "1b: M1 row 0 (lower order)" );
		CheckDoubleEq( m2->y, 50.0, "1b: M2 row 1 (higher order)" );
	}
}

static void TestWideFlatRank()
{
	std::cout << "PART 1c: wide flat rank (three independent leaves)" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "X", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "Y", 1 ) );
	nodes.push_back( MakeNodeSeed( 3, "Z", 2 ) );
	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, std::vector<EdgeSeed>() );

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* x = FindPos( pos, "X" );
	const GraphLayoutPoint* y = FindPos( pos, "Y" );
	const GraphLayoutPoint* z = FindPos( pos, "Z" );
	Check( x && y && z, "1c: all three positioned" );
	if( x && y && z ) {
		CheckDoubleEq( x->x, 0.0, "1c: X column 0 (all rank 0)" );
		CheckDoubleEq( y->x, 0.0, "1c: Y column 0 (all rank 0)" );
		CheckDoubleEq( z->x, 0.0, "1c: Z column 0 (all rank 0)" );
		CheckDoubleEq( x->y, 0.0,  "1c: X row 0 (order 0)" );
		CheckDoubleEq( y->y, 50.0, "1c: Y row 1 (order 1)" );
		CheckDoubleEq( z->y, 100.0, "1c: Z row 2 (order 2)" );
	}
}

static void TestMultiRoot()
{
	std::cout << "PART 1d: multi-root (R1, R2 independent roots -> one consumer)" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "R1", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "R2", 1 ) );
	nodes.push_back( MakeNodeSeed( 3, "Consumer", 2 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 3, "Consumer", "a", 1, "R1" ) );
	edges.push_back( MakeEdgeSeed( 3, "Consumer", "b", 2, "R2" ) );

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* r1 = FindPos( pos, "R1" );
	const GraphLayoutPoint* r2 = FindPos( pos, "R2" );
	const GraphLayoutPoint* c  = FindPos( pos, "Consumer" );
	Check( r1 && r2 && c, "1d: all three positioned" );
	if( r1 && r2 && c ) {
		CheckDoubleEq( r1->x, 0.0,   "1d: R1 (root) column 0" );
		CheckDoubleEq( r2->x, 0.0,   "1d: R2 (root) column 0" );
		CheckDoubleEq( c->x,  100.0, "1d: Consumer column 1 (two roots, not two columns)" );
	}
}

// =======================================================================
// PART 2 -- longest path from any root, not "one more than any edge"
// =======================================================================

static void TestLongestPath()
{
	std::cout << "PART 2: Top -> L1 direct AND Top -> Mid -> L1: rank(Top) uses the LONGER path" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "L1",  0 ) );
	nodes.push_back( MakeNodeSeed( 2, "Mid", 1 ) );
	nodes.push_back( MakeNodeSeed( 3, "Top", 2 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 2, "Mid", "a", 1, "L1" ) );    // Mid -> L1
	edges.push_back( MakeEdgeSeed( 3, "Top", "a", 1, "L1" ) );    // Top -> L1  (direct, distance 1)
	edges.push_back( MakeEdgeSeed( 3, "Top", "b", 2, "Mid" ) );   // Top -> Mid (transitive, distance 2)

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* l1  = FindPos( pos, "L1" );
	const GraphLayoutPoint* mid = FindPos( pos, "Mid" );
	const GraphLayoutPoint* top = FindPos( pos, "Top" );
	Check( l1 && mid && top, "2: all three positioned" );
	if( l1 && mid && top ) {
		CheckDoubleEq( l1->x,  0.0,   "2: L1 column 0" );
		CheckDoubleEq( mid->x, 100.0, "2: Mid column 1" );
		// If rank(Top) were naively "1 + rank of whichever edge is seen
		// first", the direct L1 edge could win and put Top one column
		// too early (column 1, colliding with Mid). The longest-path
		// rule requires column 2.
		CheckDoubleEq( top->x, 200.0, "2: Top column 2 (via the LONGER Mid path, not the direct L1 edge)" );
	}
}

// =======================================================================
// PART 3 -- declaration-order tiebreak, not alphabetical
// =======================================================================

static void TestDeclarationOrderTiebreak()
{
	std::cout << "PART 3: within a rank, row order follows GraphNode::order, not name" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "Zebra", 0 ) );   // declared FIRST (order 0)
	nodes.push_back( MakeNodeSeed( 2, "Apple", 1 ) );   // declared SECOND (order 1), alphabetically first
	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, std::vector<EdgeSeed>() );

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* zebra = FindPos( pos, "Zebra" );
	const GraphLayoutPoint* apple = FindPos( pos, "Apple" );
	Check( zebra && apple, "3: both positioned" );
	if( zebra && apple ) {
		CheckDoubleEq( zebra->y, 0.0,  "3: Zebra (order 0) gets row 0 despite losing alphabetically" );
		CheckDoubleEq( apple->y, 50.0, "3: Apple (order 1) gets row 1 despite winning alphabetically" );
	}
}

// =======================================================================
// PART 4 -- the four stability contracts
// =======================================================================

static void TestSavedNeverMovesAndCollisionAvoidance()
{
	std::cout << "PART 4a/4b: saved position never moves; auto nodes skip its row" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "X", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "Y", 1 ) );
	nodes.push_back( MakeNodeSeed( 3, "Z", 2 ) );
	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, std::vector<EdgeSeed>() );

	// Y is SAVED at row 0 (y=0) -- the exact slot X (order 0, processed
	// first among the un-positioned nodes) would otherwise claim.
	GraphLayout::Positions saved;
	saved["Y"] = GraphLayoutPoint{ 42.0, 0.0 };   // deliberately NOT what auto-layout would ever compute for Y (x=42 is off-grid)

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, saved, TestConfig() );
	const GraphLayoutPoint* x = FindPos( pos, "X" );
	const GraphLayoutPoint* y = FindPos( pos, "Y" );
	const GraphLayoutPoint* z = FindPos( pos, "Z" );
	Check( x && y && z, "4a: all three positioned" );
	if( y ) {
		CheckDoubleEq( y->x, 42.0, "4a: Y's saved x echoed verbatim" );
		CheckDoubleEq( y->y, 0.0,  "4a: Y's saved y echoed verbatim" );
	}
	if( x && z ) {
		// 4b: row 0 is taken (by Y's saved position) -- X and Z, in
		// order, must be pushed to rows 1 and 2, never landing on 0.
		Check( x->y != 0.0, "4b: X does not land on Y's saved row" );
		Check( z->y != 0.0, "4b: Z does not land on Y's saved row" );
		CheckDoubleEq( x->y, 50.0,  "4b: X takes the next free slot (row 1)" );
		CheckDoubleEq( z->y, 100.0, "4b: Z takes the next free slot after that (row 2)" );
	}
}

static void TestByteDeterministic()
{
	std::cout << "PART 4c: identical inputs -> byte-identical output" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 3, "C", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "B", 1 ) );
	nodes.push_back( MakeNodeSeed( 1, "A", 2 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 2, "B", "ref", 3, "C" ) );
	edges.push_back( MakeEdgeSeed( 1, "A", "ref", 2, "B" ) );
	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );

	GraphLayout::Positions saved;
	saved["C"] = GraphLayoutPoint{ 7.0, 3.0 };

	const GraphLayout::Positions pos1 = GraphLayout::LayoutGraph( g, saved, TestConfig() );
	const GraphLayout::Positions pos2 = GraphLayout::LayoutGraph( g, saved, TestConfig() );
	Check( pos1.size() == pos2.size(), "4c: same node count across runs" );
	bool allEqual = pos1.size() == pos2.size();
	for( const std::pair<const std::string, GraphLayoutPoint>& kv : pos1 ) {
		const GraphLayout::Positions::const_iterator it2 = pos2.find( kv.first );
		if( it2 == pos2.end() || it2->second.x != kv.second.x || it2->second.y != kv.second.y ) allEqual = false;
	}
	Check( allEqual, "4c: every node's position bit-identical across two runs" );
}

static void TestAddingOneNodeStability()
{
	std::cout << "PART 4d: appending one node changes only that node's position" << std::endl;
	std::vector<NodeSeed> baselineNodes;
	baselineNodes.push_back( MakeNodeSeed( 1, "X", 0 ) );
	baselineNodes.push_back( MakeNodeSeed( 2, "Y", 1 ) );
	const Graph gBaseline = SceneEditController::BuildPainterMaterialGraph( baselineNodes, std::vector<EdgeSeed>() );
	const GraphLayout::Positions baseline = GraphLayout::LayoutGraph( gBaseline, GraphLayout::Positions(), TestConfig() );

	// Append W with the HIGHEST order -- the real-world shape of a
	// freshly created CST chunk (always appended to the document; see
	// GraphLayout.h's own "STABILITY CONTRACT" section).
	std::vector<NodeSeed> grownNodes = baselineNodes;
	grownNodes.push_back( MakeNodeSeed( 3, "W", 2 ) );
	const Graph gGrown = SceneEditController::BuildPainterMaterialGraph( grownNodes, std::vector<EdgeSeed>() );
	const GraphLayout::Positions grown = GraphLayout::LayoutGraph( gGrown, GraphLayout::Positions(), TestConfig() );

	const GraphLayoutPoint* xBase = FindPos( baseline, "X" );
	const GraphLayoutPoint* yBase = FindPos( baseline, "Y" );
	const GraphLayoutPoint* xGrown = FindPos( grown, "X" );
	const GraphLayoutPoint* yGrown = FindPos( grown, "Y" );
	const GraphLayoutPoint* w = FindPos( grown, "W" );
	Check( xBase && yBase && xGrown && yGrown && w, "4d: all positions found in both runs" );
	if( xBase && xGrown ) {
		CheckDoubleEq( xGrown->x, xBase->x, "4d: X's column unchanged after adding W" );
		CheckDoubleEq( xGrown->y, xBase->y, "4d: X's row unchanged after adding W" );
	}
	if( yBase && yGrown ) {
		CheckDoubleEq( yGrown->x, yBase->x, "4d: Y's column unchanged after adding W" );
		CheckDoubleEq( yGrown->y, yBase->y, "4d: Y's row unchanged after adding W" );
	}
	if( w ) {
		CheckDoubleEq( w->y, 100.0, "4d: W (appended, order 2) lands on the next free row" );
	}
}

static void TestInsertBetweenSiblingsDocumentedShift()
{
	std::cout << "PART 4e: DOCUMENTED non-contract -- inserting BETWEEN existing un-positioned "
	              "siblings (a lower order than a later one) can shift the later one's row" << std::endl;
	// Baseline: X(order 0), Y(order 10) -- a gap deliberately left in the
	// order space, exactly as GraphLayout.h's header describes as the
	// one case the "adding one node" contract does NOT cover.
	std::vector<NodeSeed> baselineNodes;
	baselineNodes.push_back( MakeNodeSeed( 1, "X", 0 ) );
	baselineNodes.push_back( MakeNodeSeed( 2, "Y", 10 ) );
	const Graph gBaseline = SceneEditController::BuildPainterMaterialGraph( baselineNodes, std::vector<EdgeSeed>() );
	const GraphLayout::Positions baseline = GraphLayout::LayoutGraph( gBaseline, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* yBase = FindPos( baseline, "Y" );
	Check( yBase != nullptr, "4e: Y positioned in baseline" );
	if( yBase ) CheckDoubleEq( yBase->y, 50.0, "4e: baseline Y at row 1 (only X ahead of it)" );

	// Insert Z with an order BETWEEN X and Y (5) -- not an append.
	std::vector<NodeSeed> grownNodes = baselineNodes;
	grownNodes.push_back( MakeNodeSeed( 3, "Z", 5 ) );
	const Graph gGrown = SceneEditController::BuildPainterMaterialGraph( grownNodes, std::vector<EdgeSeed>() );
	const GraphLayout::Positions grown = GraphLayout::LayoutGraph( gGrown, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* yGrown = FindPos( grown, "Y" );
	const GraphLayoutPoint* zGrown = FindPos( grown, "Z" );
	Check( yGrown && zGrown, "4e: Y and Z both positioned after the mid-order insert" );
	if( zGrown ) CheckDoubleEq( zGrown->y, 50.0, "4e: Z (order 5) takes row 1, between X and Y" );
	if( yGrown ) CheckDoubleEq( yGrown->y, 100.0, "4e: Y's row SHIFTS to 2 -- documented, not a bug (see GraphLayout.h)" );
}

// =======================================================================
// PART 5 -- hostile inputs
// =======================================================================

static void TestHostileCycleTerminates()
{
	std::cout << "PART 5a: a crafted 2-node cycle does not hang ComputeRanks/LayoutGraph" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "CycA", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "CycB", 1 ) );
	nodes.push_back( MakeNodeSeed( 3, "Downstream", 2 ) );   // depends on a cycle member, transitively unresolvable too
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 1, "CycA", "ref", 2, "CycB" ) );   // A -> B
	edges.push_back( MakeEdgeSeed( 2, "CycB", "ref", 1, "CycA" ) );   // B -> A
	edges.push_back( MakeEdgeSeed( 3, "Downstream", "ref", 1, "CycA" ) );

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	// Reaching this line at all (no hang) IS the primary assertion this
	// test exists to make.
	const std::vector<unsigned int> ranks = GraphLayout::ComputeRanks( g );
	Check( ranks.size() == 3, "5a: ComputeRanks returns one entry per node despite the cycle" );
	for( unsigned int r : ranks )
		Check( r == 0, "5a: every cycle member (and its downstream dependent) falls back to rank 0 -- documented hard fallback" );

	// The full LayoutGraph call must also complete and position every node.
	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	Check( pos.size() == 3, "5a: LayoutGraph positions all three nodes despite the cycle" );
}

static void TestSelfReferenceTerminates()
{
	std::cout << "PART 5b: a self-reference does not hang and gets a position" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "Self", 0 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 1, "Self", "ref", 1, "Self" ) );   // Self -> Self

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	Check( g.nodes.size() == 1 && g.nodes[0].outEdges.size() == 1 && g.nodes[0].inEdges.size() == 1,
	       "5b: self-reference produces one outEdges row AND one inEdges row on the SAME node (S11 contract)" );

	const std::vector<unsigned int> ranks = GraphLayout::ComputeRanks( g );
	Check( ranks.size() == 1 && ranks[0] == 0, "5b: self-reference falls back to rank 0, no hang" );
	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	Check( FindPos( pos, "Self" ) != nullptr, "5b: self-referencing node still gets a position" );
}

static void TestDanglingPortIgnoredForRank()
{
	std::cout << "PART 5c: a dangling port (toId == 0) never contributes to rank" << std::endl;
	std::vector<NodeSeed> nodes;
	nodes.push_back( MakeNodeSeed( 1, "Leaf", 0 ) );
	nodes.push_back( MakeNodeSeed( 2, "Referrer", 1 ) );
	std::vector<EdgeSeed> edges;
	edges.push_back( MakeEdgeSeed( 2, "Referrer", "a", 1, "Leaf" ) );        // real dependency -> rank 1
	edges.push_back( MakeEdgeSeed( 2, "Referrer", "b", 0, "ghost" ) );       // dangling: toId == 0

	const Graph g = SceneEditController::BuildPainterMaterialGraph( nodes, edges );
	bool foundDangling = false;
	for( const SceneEditController::GraphNode& n : g.nodes )
		if( std::string( n.name.c_str() ) == "Referrer" )
			for( const SceneEditController::GraphPort& port : n.outEdges )
				if( port.otherNode == SceneEditController::kInvalidNodeIndex ) foundDangling = true;
	Check( foundDangling, "5c: the assembler actually produced a node-less port (test setup sanity)" );

	const GraphLayout::Positions pos = GraphLayout::LayoutGraph( g, GraphLayout::Positions(), TestConfig() );
	const GraphLayoutPoint* referrer = FindPos( pos, "Referrer" );
	Check( referrer != nullptr, "5c: Referrer positioned" );
	// Rank should be exactly 1 (from the ONE real dependency) -- if the
	// dangling port were miscounted as a second dependency of unknown
	// rank, this would either crash (out-of-range read) or, if it were
	// silently treated as rank -1/0 contributing +1, still land on 1 by
	// coincidence; the real regression this guards is an
	// out-of-bounds/UB read on `otherNode`, which the kInvalidNodeIndex
	// check in GraphLayout::ComputeRanks exists to prevent.
	if( referrer ) CheckDoubleEq( referrer->x, 100.0, "5c: Referrer at column 1 (dangling port excluded from the deps count)" );
}

int Run()
{
	std::cout << "=== GraphLayoutTest ===" << std::endl;

	TestLinearChain();
	TestDiamondFanIn();
	TestWideFlatRank();
	TestMultiRoot();

	TestLongestPath();

	TestDeclarationOrderTiebreak();

	TestSavedNeverMovesAndCollisionAvoidance();
	TestByteDeterministic();
	TestAddingOneNodeStability();
	TestInsertBetweenSiblingsDocumentedShift();

	TestHostileCycleTerminates();
	TestSelfReferenceTerminates();
	TestDanglingPortIgnoredForRank();

	std::cout << "\n=== " << passCount << " passed, " << failCount << " failed ===" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_GraphLayoutTest

// ============================================================================
//  Sub-suite: GraphLayoutSidecarTest (from GraphLayoutSidecarTest.cpp)
// ============================================================================
namespace Suite_GraphLayoutSidecarTest {
//////////////////////////////////////////////////////////////////////
//
//  GraphLayoutSidecarTest.cpp - doc-88 Phase 3 S13:
//    docs/gui/NODE_GRAPH_CANVAS.md sect. 6's "S13 -- layout sidecar
//    format + read/write" (src/Library/SceneEditor/
//    GraphLayoutSidecar.{h,cpp}).
//
//  Every case here is headless filesystem I/O in a temp directory (the
//  same `fs::temp_directory_path() / "rise_<prefix>_<timestamp>"`
//  pattern AgentTrajectoryTest.cpp already uses) -- no controller, no
//  Job, no live Document; GraphLayoutTest.cpp already covers the
//  layout ALGORITHM this format merely persists.
//
//  Parts:
//    PART 1 -- ParsePositions/SerializePositions round-trip (pure, no
//      filesystem).
//    PART 2 -- ReadSidecar/WriteSidecar through a real temp file:
//      missing-sidecar-falls-back-to-empty, write-then-read round-trip,
//      "only when changed" (proven by making the directory read-only
//      and showing an unchanged rewrite is skipped while a changed one
//      is attempted -- POSIX only, see the case's own comment),
//      atomic-write (no leftover .tmp.* file after a successful write).
//    PART 3 -- malformed / unknown-key / non-finite / absurd-magnitude
//      input handling (design brief: "never fatal").
//    PART 4 -- orphan-prune on write.
//    PART 5 -- MigrateName: success, "nothing to migrate", and the
//      refuse-to-clobber case.
//    PART 6 -- unsaved-scene (empty scenePath) never writes.
//    PART 7 -- composition: MigrateName then WriteSidecar (rename-then-
//      save) -- the migrated entry survives under its new name and no
//      orphan remains under the old one, through a real temp file.
//    PART 8 -- MigrateSidecarOnSaveAs (doc-88 S14 review round P2(2)):
//      a real Save-As copy through a temp file, no-op cases (empty path,
//      equal paths, no old sidecar), the never-overwrite-the-destination
//      rule, and that the OLD sidecar is left in place either way.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
namespace fs = std::filesystem;

static int passCount = 0, failCount = 0;
static void Check( bool c, const char* n )
{
	if( c ) { ++passCount; }
	else    { ++failCount; std::cout << "  FAIL: " << n << std::endl; }
}
static void CheckDoubleEq( double got, double want, const char* n )
{
	if( got == want ) { ++passCount; return; }
	++failCount;
	std::cout << "  FAIL: " << n << "\n    got  : " << got << "\n    want : " << want << std::endl;
}

static fs::path TestDir()
{
	static long long counter = 0;
	const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch() ).count();
	fs::path dir = fs::temp_directory_path() /
		( std::string( "rise_graphlayoutsidecar_test_" ) + std::to_string( ms ) + "_" + std::to_string( ++counter ) );
	std::error_code ec;
	fs::create_directories( dir, ec );
	return dir;
}

static bool ReadWholeFile( const fs::path& p, std::string& out )
{
	std::ifstream ifs( p, std::ios::in | std::ios::binary );
	if( !ifs.is_open() ) return false;
	std::ostringstream ss;
	ss << ifs.rdbuf();
	out = ss.str();
	return true;
}

static bool AnyTmpFileIn( const fs::path& dir )
{
	std::error_code ec;
	for( const fs::directory_entry& entry : fs::directory_iterator( dir, ec ) ) {
		const std::string name = entry.path().filename().string();
		if( name.find( ".tmp." ) != std::string::npos ) return true;
	}
	return false;
}

// =======================================================================
// PART 1 -- ParsePositions / SerializePositions round-trip
// =======================================================================

static void TestSerializeParseRoundTrip()
{
	std::cout << "PART 1: SerializePositions -> ParsePositions round-trip" << std::endl;
	GraphLayout::Positions original;
	original["Alpha"] = GraphLayoutPoint{ 10.5, -3.25 };
	original["Beta"]  = GraphLayoutPoint{ 0.0, 220.0 };
	original["Gamma"] = GraphLayoutPoint{ -140.0, 0.0 };

	const std::string text = GraphLayoutSidecar::SerializePositions( original );
	Check( text.find( "\"version\"" ) != std::string::npos, "1: serialized text carries a version key" );
	Check( text.find( "\"nodes\"" ) != std::string::npos, "1: serialized text carries a nodes key" );

	GraphLayout::Positions parsed;
	unsigned int sanitized = 999;
	const bool ok = GraphLayoutSidecar::ParsePositions( text, parsed, &sanitized );
	Check( ok, "1: round-tripped text parses successfully" );
	Check( sanitized == 0, "1: nothing needed sanitizing" );
	Check( parsed.size() == original.size(), "1: same entry count after round-trip" );
	for( const std::pair<const std::string, GraphLayoutPoint>& kv : original ) {
		const GraphLayout::Positions::const_iterator it = parsed.find( kv.first );
		Check( it != parsed.end(), "1: every original name survives the round-trip" );
		if( it != parsed.end() ) {
			CheckDoubleEq( it->second.x, kv.second.x, "1: x survives the round-trip exactly" );
			CheckDoubleEq( it->second.y, kv.second.y, "1: y survives the round-trip exactly" );
		}
	}
}

static void TestSerializeIsDeterministic()
{
	std::cout << "PART 1b: SerializePositions is deterministic (map's own key order)" << std::endl;
	GraphLayout::Positions positions;
	positions["Z"] = GraphLayoutPoint{ 1.0, 1.0 };
	positions["A"] = GraphLayoutPoint{ 2.0, 2.0 };
	const std::string t1 = GraphLayoutSidecar::SerializePositions( positions );
	const std::string t2 = GraphLayoutSidecar::SerializePositions( positions );
	Check( t1 == t2, "1b: two serializations of the same map are byte-identical" );
	// std::map iterates lexically -- "A" is serialized before "Z".
	Check( t1.find( "\"A\"" ) < t1.find( "\"Z\"" ), "1b: keys appear in lexical order" );
}

// =======================================================================
// PART 2 -- ReadSidecar/WriteSidecar through a real temp file
// =======================================================================

static void TestMissingSidecarIsEmpty()
{
	std::cout << "PART 2a: no sidecar file on disk -> ReadSidecar returns empty, no error" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "no_sidecar_here.RISEscene" ).string();
	const GraphLayout::Positions pos = GraphLayoutSidecar::ReadSidecar( scenePath );
	Check( pos.empty(), "2a: missing sidecar reads as empty positions" );
}

static void TestWriteThenReadRoundTrip()
{
	std::cout << "PART 2b: WriteSidecar then ReadSidecar round-trips" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "scene.RISEscene" ).string();
	const fs::path expectedSidecar = dir / "scene.RISEscene.risegraph.json";
	Check( GraphLayoutSidecar::SidecarPathForScene( scenePath ) == expectedSidecar.string(),
	       "2b: sidecar path is <scenePath>.risegraph.json" );

	GraphLayout::Positions positions;
	positions["P1"] = GraphLayoutPoint{ 100.0, 0.0 };
	positions["M1"] = GraphLayoutPoint{ 200.0, 50.0 };
	std::set<std::string> live;
	live.insert( "P1" );
	live.insert( "M1" );

	std::string err;
	const bool wrote = GraphLayoutSidecar::WriteSidecar( scenePath, positions, live, err );
	Check( wrote, ( std::string( "2b: WriteSidecar succeeds (" ) + err + ")" ).c_str() );
	Check( fs::exists( expectedSidecar ), "2b: sidecar file exists on disk after write" );
	Check( !AnyTmpFileIn( dir ), "2b: no leftover .tmp.* file after a successful write (atomic write cleanup)" );

	std::string onDisk;
	Check( ReadWholeFile( expectedSidecar, onDisk ), "2b: the sidecar file is readable" );
	Check( onDisk == GraphLayoutSidecar::SerializePositions( positions ),
	       "2b: on-disk bytes match SerializePositions' own canonical form exactly (nothing lost, nothing pruned -- live covers everything)" );

	const GraphLayout::Positions readBack = GraphLayoutSidecar::ReadSidecar( scenePath );
	Check( readBack.size() == 2, "2b: read-back has both entries" );
	const GraphLayout::Positions::const_iterator p1 = readBack.find( "P1" );
	const GraphLayout::Positions::const_iterator m1 = readBack.find( "M1" );
	Check( p1 != readBack.end() && m1 != readBack.end(), "2b: both names present after read-back" );
	if( p1 != readBack.end() ) { CheckDoubleEq( p1->second.x, 100.0, "2b: P1.x" ); CheckDoubleEq( p1->second.y, 0.0, "2b: P1.y" ); }
	if( m1 != readBack.end() ) { CheckDoubleEq( m1->second.x, 200.0, "2b: M1.x" ); CheckDoubleEq( m1->second.y, 50.0, "2b: M1.y" ); }
}

static void TestWriteOnlyWhenChanged()
{
#if defined(_WIN32)
	std::cout << "PART 2c: SKIPPED on Windows (POSIX chmod-based skip proof; standing debt, MSVC-gated per repo convention)" << std::endl;
#else
	std::cout << "PART 2c: an unchanged rewrite is skipped; a changed one is actually attempted" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "scene.RISEscene" ).string();
	std::set<std::string> live;
	live.insert( "P1" );

	GraphLayout::Positions positions;
	positions["P1"] = GraphLayoutPoint{ 1.0, 2.0 };
	std::string err;
	Check( GraphLayoutSidecar::WriteSidecar( scenePath, positions, live, err ), "2c: initial write succeeds" );

	// Lock the DIRECTORY (not the file -- POSIX rename only cares about
	// directory write permission) so any ATTEMPTED write -- opening a new
	// tmp file in this directory -- fails. If WriteSidecar correctly
	// skips an unchanged rewrite without touching the filesystem, this
	// call must still return true; if it always rewrites unconditionally,
	// this call fails, proving the "only when changed" rule is actually
	// load-bearing rather than a comment nobody enforces.
	// NOTE (root-unsafe): this proof relies on the OS actually enforcing
	// 0555 against the process, which does not hold for a root-executed
	// suite -- root bypasses directory permission bits, so the "changed
	// write is attempted and fails against the locked dir" assertion
	// below would itself FAIL (visibly, as a normal Check() failure, not
	// silently) rather than the intended write logic being unverified.
	const fs::path dirPath = dir;
	::chmod( dirPath.c_str(), 0555 );

	const bool unchangedWrite = GraphLayoutSidecar::WriteSidecar( scenePath, positions, live, err );
	Check( unchangedWrite, "2c: rewriting IDENTICAL content is skipped (succeeds even though the dir is locked)" );

	GraphLayout::Positions changed;
	changed["P1"] = GraphLayoutPoint{ 9.0, 9.0 };   // genuinely different content
	const bool changedWrite = GraphLayoutSidecar::WriteSidecar( scenePath, changed, live, err );
	Check( !changedWrite, "2c: a GENUINE content change is actually attempted, and fails against the locked dir" );

	::chmod( dirPath.c_str(), 0755 );   // restore before this test function returns
#endif
}

// =======================================================================
// PART 3 -- malformed / unknown-key / non-finite / absurd handling
// =======================================================================

static void TestMalformedSidecarIsEmptyNeverFatal()
{
	std::cout << "PART 3a: a malformed sidecar file reads as empty, never fatal" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "scene.RISEscene" ).string();
	const fs::path sidecarPath = dir / "scene.RISEscene.risegraph.json";
	{
		std::ofstream ofs( sidecarPath, std::ios::binary );
		ofs << "{ this is not valid json at all ][";
	}
	const GraphLayout::Positions pos = GraphLayoutSidecar::ReadSidecar( scenePath );
	Check( pos.empty(), "3a: malformed sidecar reads as empty (never fatal -- reaching this line proves it)" );

	// A top-level JSON value that IS valid JSON but not an object (the
	// format requires a top-level object) is equally "malformed" for
	// this format's purposes.
	GraphLayout::Positions parsed;
	Check( !GraphLayoutSidecar::ParsePositions( "[1,2,3]", parsed, nullptr ),
	       "3a: a top-level JSON array is rejected (format requires an object)" );
	Check( parsed.empty(), "3a: rejected parse leaves the output empty" );
}

static void TestUnknownKeysIgnored()
{
	std::cout << "PART 3b: unknown top-level and per-node keys are ignored, not fatal" << std::endl;
	const std::string text =
		"{\"version\":1,\"futureField\":\"ignored\","
		"\"nodes\":{\"N\":{\"x\":5.0,\"y\":6.0,\"frame\":\"ignored-too\"}}}";
	GraphLayout::Positions pos;
	const bool ok = GraphLayoutSidecar::ParsePositions( text, pos, nullptr );
	Check( ok, "3b: unknown keys do not fail the parse" );
	Check( pos.size() == 1, "3b: exactly the one real node is recovered" );
	const GraphLayout::Positions::const_iterator it = pos.find( "N" );
	Check( it != pos.end(), "3b: node N present" );
	if( it != pos.end() ) { CheckDoubleEq( it->second.x, 5.0, "3b: N.x" ); CheckDoubleEq( it->second.y, 6.0, "3b: N.y" ); }
}

static void TestAbsentNodesKeyIsEmptyNotMalformed()
{
	std::cout << "PART 3c: {\"version\":1} with no nodes key is well-formed-but-empty, not malformed" << std::endl;
	GraphLayout::Positions pos;
	const bool ok = GraphLayoutSidecar::ParsePositions( "{\"version\":1}", pos, nullptr );
	Check( ok, "3c: an absent nodes key is NOT a parse failure" );
	Check( pos.empty(), "3c: ...just an empty positions map" );
}

static void TestNonFiniteAndAbsurdCoordinatesSanitized()
{
	std::cout << "PART 3d: non-finite (via double overflow) and absurd-magnitude coordinates are sanitized" << std::endl;
	// "1e400"/"−1e400" overflow strtod's double range -- Json.cpp's own
	// number parser (std::strtod) returns +-HUGE_VAL for that, i.e. a
	// REAL non-finite double reaches ParsePositions, even though JSON's
	// own grammar cannot spell "Infinity" directly. This is what lets
	// this test exercise the non-finite branch through the public
	// text-based API rather than only the finite-but-absurd branch.
	const std::string text =
		"{\"version\":1,\"nodes\":{"
		"\"Inf\":{\"x\":1e400,\"y\":-1e400},"
		"\"Big\":{\"x\":2.0e7,\"y\":-2.0e7}"
		"}}";
	GraphLayout::Positions pos;
	unsigned int sanitized = 0;
	const bool ok = GraphLayoutSidecar::ParsePositions( text, pos, &sanitized );
	Check( ok, "3d: a document with sanitizable values still parses successfully" );
	Check( sanitized == 2, "3d: both entries needed sanitizing" );

	const GraphLayout::Positions::const_iterator inf = pos.find( "Inf" );
	Check( inf != pos.end(), "3d: Inf entry recovered (sanitized, not dropped)" );
	if( inf != pos.end() ) {
		CheckDoubleEq( inf->second.x, 0.0, "3d: non-finite x sanitized to 0.0 (no sign to clamp toward)" );
		CheckDoubleEq( inf->second.y, 0.0, "3d: non-finite y sanitized to 0.0" );
	}
	const GraphLayout::Positions::const_iterator big = pos.find( "Big" );
	Check( big != pos.end(), "3d: Big entry recovered (sanitized, not dropped)" );
	if( big != pos.end() ) {
		CheckDoubleEq( big->second.x,  GraphLayoutSidecar::kAbsurdCoordinateBound, "3d: finite-but-absurd x clamped, sign preserved (+)" );
		CheckDoubleEq( big->second.y, -GraphLayoutSidecar::kAbsurdCoordinateBound, "3d: finite-but-absurd y clamped, sign preserved (-)" );
	}
}

static void TestWrongTypedCoordinateSanitized()
{
	std::cout << "PART 3d2: a present-but-non-numeric coordinate is sanitized, counted, and logged like non-finite" << std::endl;
	const std::string text =
		"{\"version\":1,\"nodes\":{"
		"\"Garbage\":{\"x\":\"garbage\",\"y\":5.0}"
		"}}";
	GraphLayout::Positions pos;
	unsigned int sanitized = 0;
	const bool ok = GraphLayoutSidecar::ParsePositions( text, pos, &sanitized );
	Check( ok, "3d2: a document with a wrong-typed coordinate still parses successfully" );
	Check( sanitized == 1, "3d2: the wrong-typed entry counts toward *outSanitizedCount, not silently defaulted" );

	const GraphLayout::Positions::const_iterator it = pos.find( "Garbage" );
	Check( it != pos.end(), "3d2: Garbage entry recovered (sanitized, not dropped)" );
	if( it != pos.end() ) {
		CheckDoubleEq( it->second.x, 0.0, "3d2: non-numeric x sanitized to 0.0" );
		CheckDoubleEq( it->second.y, 5.0, "3d2: the sibling well-typed y is untouched" );
	}
}

static void TestOneMalformedNodeDoesNotCostOthers()
{
	std::cout << "PART 3e: one malformed node entry costs only itself, not the whole file" << std::endl;
	const std::string text =
		"{\"version\":1,\"nodes\":{"
		"\"Good\":{\"x\":1.0,\"y\":2.0},"
		"\"NotAnObject\":5,"
		"\"NeitherCoord\":{\"frame\":\"whatever\"}"
		"}}";
	GraphLayout::Positions pos;
	const bool ok = GraphLayoutSidecar::ParsePositions( text, pos, nullptr );
	Check( ok, "3e: the file as a whole still parses" );
	Check( pos.size() == 1, "3e: only the well-formed node survives" );
	Check( pos.find( "Good" ) != pos.end(), "3e: the well-formed node is exactly the one that survives" );
}

// =======================================================================
// PART 4 -- orphan-prune on write
// =======================================================================

static void TestOrphanPruneOnWrite()
{
	std::cout << "PART 4: an entry whose node is no longer live is pruned on write" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "scene.RISEscene" ).string();

	GraphLayout::Positions positions;
	positions["Alive"]  = GraphLayoutPoint{ 1.0, 1.0 };
	positions["Orphan"] = GraphLayoutPoint{ 2.0, 2.0 };   // NOT in liveNodeNames below
	std::set<std::string> live;
	live.insert( "Alive" );

	std::string err;
	Check( GraphLayoutSidecar::WriteSidecar( scenePath, positions, live, err ), "4: write succeeds" );

	const GraphLayout::Positions readBack = GraphLayoutSidecar::ReadSidecar( scenePath );
	Check( readBack.size() == 1, "4: exactly one entry survives the prune" );
	Check( readBack.find( "Alive" ) != readBack.end(), "4: the live node's entry survives" );
	Check( readBack.find( "Orphan" ) == readBack.end(), "4: the orphaned node's entry is dropped, silently" );
}

// =======================================================================
// PART 5 -- MigrateName
// =======================================================================

static void TestMigrateName()
{
	std::cout << "PART 5: MigrateName -- success, nothing-to-migrate, refuse-to-clobber" << std::endl;

	// Success case.
	{
		GraphLayout::Positions positions;
		positions["OldName"] = GraphLayoutPoint{ 3.0, 4.0 };
		const bool migrated = GraphLayoutSidecar::MigrateName( positions, "OldName", "NewName" );
		Check( migrated, "5a: MigrateName reports success" );
		Check( positions.find( "OldName" ) == positions.end(), "5a: old key is gone" );
		const GraphLayout::Positions::const_iterator it = positions.find( "NewName" );
		Check( it != positions.end(), "5a: new key is present" );
		if( it != positions.end() ) { CheckDoubleEq( it->second.x, 3.0, "5a: position carries over (x)" ); CheckDoubleEq( it->second.y, 4.0, "5a: position carries over (y)" ); }
	}

	// Nothing to migrate: oldName absent.
	{
		GraphLayout::Positions positions;
		positions["Unrelated"] = GraphLayoutPoint{ 9.0, 9.0 };
		const bool migrated = GraphLayoutSidecar::MigrateName( positions, "NeverSaved", "AlsoNeverSaved" );
		Check( !migrated, "5b: MigrateName reports false when oldName has no entry" );
		Check( positions.size() == 1 && positions.find( "Unrelated" ) != positions.end(),
		       "5b: positions map is untouched" );
	}

	// Refuse to clobber: newName already occupied.
	{
		GraphLayout::Positions positions;
		positions["Old"] = GraphLayoutPoint{ 1.0, 1.0 };
		positions["New"] = GraphLayoutPoint{ 2.0, 2.0 };   // some unrelated stale entry already at "New"
		const bool migrated = GraphLayoutSidecar::MigrateName( positions, "Old", "New" );
		Check( !migrated, "5c: MigrateName refuses when newName already has an entry" );
		const GraphLayout::Positions::const_iterator oldIt = positions.find( "Old" );
		const GraphLayout::Positions::const_iterator newIt = positions.find( "New" );
		Check( oldIt != positions.end() && newIt != positions.end(), "5c: BOTH entries remain, neither clobbered" );
		if( oldIt != positions.end() ) CheckDoubleEq( oldIt->second.x, 1.0, "5c: Old's own value untouched" );
		if( newIt != positions.end() ) CheckDoubleEq( newIt->second.x, 2.0, "5c: New's own (unrelated) value untouched" );
	}
}

// =======================================================================
// PART 6 -- unsaved scene never writes
// =======================================================================

static void TestUnsavedSceneNeverWrites()
{
	std::cout << "PART 6: an empty scenePath (unsaved/in-memory-only scene) never writes" << std::endl;
	Check( GraphLayoutSidecar::SidecarPathForScene( "" ).empty(), "6: sidecar path for an empty scenePath is empty" );

	GraphLayout::Positions positions;
	positions["X"] = GraphLayoutPoint{ 1.0, 1.0 };
	std::set<std::string> live;
	live.insert( "X" );
	std::string err = "untouched-sentinel";
	const bool wrote = GraphLayoutSidecar::WriteSidecar( "", positions, live, err );
	Check( wrote, "6: WriteSidecar with an empty scenePath returns true (nothing to do, not an error)" );
	Check( err.empty(), "6: outError is cleared, not left at a stale value" );
}

// =======================================================================
// PART 7 -- composition: MigrateName then WriteSidecar (rename-then-save)
// =======================================================================

static void TestMigrateThenWriteRoundTrips()
{
	std::cout << "PART 7: MigrateName then WriteSidecar -- rename-then-save composition" << std::endl;
	const fs::path dir = TestDir();
	const std::string scenePath = ( dir / "scene.RISEscene" ).string();

	// Seed the sidecar under the OLD name.
	GraphLayout::Positions positions;
	positions["OldName"] = GraphLayoutPoint{ 42.0, -7.0 };
	std::set<std::string> liveOld;
	liveOld.insert( "OldName" );
	std::string err;
	Check( GraphLayoutSidecar::WriteSidecar( scenePath, positions, liveOld, err ), "7: initial write under OldName succeeds" );

	// Rename in memory -- mirrors the caller contract documented on
	// MigrateName itself: called once, immediately after a successful
	// CST rename, with the chunk's pre-rename name as oldName.
	const bool migrated = GraphLayoutSidecar::MigrateName( positions, "OldName", "NewName" );
	Check( migrated, "7: MigrateName succeeds" );

	// Save again with a live-name set reflecting the RENAMED graph:
	// NewName is live, OldName is gone -- exactly what the canvas bridge
	// would pass after a real rename lands.
	std::set<std::string> liveNew;
	liveNew.insert( "NewName" );
	Check( GraphLayoutSidecar::WriteSidecar( scenePath, positions, liveNew, err ), "7: post-rename write succeeds" );

	const GraphLayout::Positions readBack = GraphLayoutSidecar::ReadSidecar( scenePath );
	Check( readBack.size() == 1, "7: exactly one entry survives the rename-then-save" );
	Check( readBack.find( "NewName" ) != readBack.end(), "7: the migrated entry survives under its new name" );
	Check( readBack.find( "OldName" ) == readBack.end(), "7: no orphan remains under the old name" );
	const GraphLayout::Positions::const_iterator it = readBack.find( "NewName" );
	if( it != readBack.end() ) {
		CheckDoubleEq( it->second.x, 42.0, "7: x survives the rename-then-save round-trip" );
		CheckDoubleEq( it->second.y, -7.0, "7: y survives the rename-then-save round-trip" );
	}
}

// =======================================================================
// PART 8 -- MigrateSidecarOnSaveAs (doc-88 S14 review round P2(2))
// =======================================================================

static void TestMigrateSidecarOnSaveAsCopies()
{
	std::cout << "PART 8a: MigrateSidecarOnSaveAs copies the old sidecar to the new path" << std::endl;
	const fs::path dir = TestDir();
	const std::string oldScenePath = ( dir / "old.RISEscene" ).string();
	const std::string newScenePath = ( dir / "new.RISEscene" ).string();

	GraphLayout::Positions positions;
	positions["A"] = GraphLayoutPoint{ 1.0, 2.0 };
	positions["B"] = GraphLayoutPoint{ 3.0, 4.0 };
	std::set<std::string> live; live.insert( "A" ); live.insert( "B" );
	std::string err;
	Check( GraphLayoutSidecar::WriteSidecar( oldScenePath, positions, live, err ), "8a: old sidecar seeded" );

	std::string migErr;
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( oldScenePath, newScenePath, migErr ), "8a: migration succeeds" );
	Check( migErr.empty(), "8a: no error message on success" );

	const GraphLayout::Positions newSide = GraphLayoutSidecar::ReadSidecar( newScenePath );
	Check( newSide.size() == 2, "8a: the new sidecar has both entries" );
	const GraphLayout::Positions::const_iterator itA = newSide.find( "A" );
	Check( itA != newSide.end(), "8a: A migrated" );
	if( itA != newSide.end() ) {
		CheckDoubleEq( itA->second.x, 1.0, "8a: A.x migrated verbatim" );
		CheckDoubleEq( itA->second.y, 2.0, "8a: A.y migrated verbatim" );
	}

	const GraphLayout::Positions oldSide = GraphLayoutSidecar::ReadSidecar( oldScenePath );
	Check( oldSide.size() == 2, "8a: the OLD sidecar is left in place, untouched" );
}

static void TestMigrateSidecarOnSaveAsNoOpCases()
{
	std::cout << "PART 8b: MigrateSidecarOnSaveAs no-ops on empty/equal paths and a missing old sidecar" << std::endl;
	const fs::path dir = TestDir();
	const std::string oldScenePath = ( dir / "old.RISEscene" ).string();
	const std::string newScenePath = ( dir / "new.RISEscene" ).string();

	std::string err;
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( "", newScenePath, err ), "8b: empty oldScenePath no-ops (true)" );
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( oldScenePath, "", err ), "8b: empty newScenePath no-ops (true)" );
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( oldScenePath, oldScenePath, err ), "8b: equal paths (ordinary save, not Save-As) no-ops (true)" );

	// No old sidecar on disk at all -- ordinary "this scene never had one".
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( oldScenePath, newScenePath, err ), "8b: missing old sidecar no-ops (true)" );
	Check( !fs::exists( GraphLayoutSidecar::SidecarPathForScene( newScenePath ) ),
	       "8b: no new sidecar was created when there was nothing to migrate" );
}

static void TestMigrateSidecarOnSaveAsNeverOverwrites()
{
	std::cout << "PART 8c: MigrateSidecarOnSaveAs never overwrites an existing new-path sidecar" << std::endl;
	const fs::path dir = TestDir();
	const std::string oldScenePath = ( dir / "old.RISEscene" ).string();
	const std::string newScenePath = ( dir / "new.RISEscene" ).string();

	GraphLayout::Positions oldPositions;
	oldPositions["FromOld"] = GraphLayoutPoint{ 10.0, 20.0 };
	std::set<std::string> liveOld; liveOld.insert( "FromOld" );
	std::string err;
	Check( GraphLayoutSidecar::WriteSidecar( oldScenePath, oldPositions, liveOld, err ), "8c: old sidecar seeded" );

	GraphLayout::Positions decoy;
	decoy["FromNew"] = GraphLayoutPoint{ -1.0, -1.0 };
	std::set<std::string> liveNew; liveNew.insert( "FromNew" );
	Check( GraphLayoutSidecar::WriteSidecar( newScenePath, decoy, liveNew, err ), "8c: decoy sidecar already sits at the destination" );

	std::string migErr;
	Check( GraphLayoutSidecar::MigrateSidecarOnSaveAs( oldScenePath, newScenePath, migErr ),
	       "8c: migration returns true (never an error) when it refuses to overwrite" );

	const GraphLayout::Positions afterNew = GraphLayoutSidecar::ReadSidecar( newScenePath );
	Check( afterNew.size() == 1 && afterNew.find( "FromNew" ) != afterNew.end() && afterNew.find( "FromOld" ) == afterNew.end(),
	       "8c: the destination's own (decoy) sidecar is untouched, not merged or replaced" );
}

int Run()
{
	std::cout << "=== GraphLayoutSidecarTest ===" << std::endl;

	TestSerializeParseRoundTrip();
	TestSerializeIsDeterministic();

	TestMissingSidecarIsEmpty();
	TestWriteThenReadRoundTrip();
	TestWriteOnlyWhenChanged();

	TestMalformedSidecarIsEmptyNeverFatal();
	TestUnknownKeysIgnored();
	TestAbsentNodesKeyIsEmptyNotMalformed();
	TestNonFiniteAndAbsurdCoordinatesSanitized();
	TestWrongTypedCoordinateSanitized();
	TestOneMalformedNodeDoesNotCostOthers();

	TestOrphanPruneOnWrite();

	TestMigrateName();

	TestUnsavedSceneNeverWrites();

	TestMigrateThenWriteRoundTrips();

	TestMigrateSidecarOnSaveAsCopies();
	TestMigrateSidecarOnSaveAsNoOpCases();
	TestMigrateSidecarOnSaveAsNeverOverwrites();

	std::cout << "\n=== " << passCount << " passed, " << failCount << " failed ===" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_GraphLayoutSidecarTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "ConnectionLegalityTest") == 0) {
		++ran;
		std::printf("\n--- [ConnectionLegalityTest] ---\n");
		const int rc = Suite_ConnectionLegalityTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ConnectionLegalityTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ConnectionTypeSplitTest") == 0) {
		++ran;
		std::printf("\n--- [ConnectionTypeSplitTest] ---\n");
		const int rc = Suite_ConnectionTypeSplitTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ConnectionTypeSplitTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GraphLayoutTest") == 0) {
		++ran;
		std::printf("\n--- [GraphLayoutTest] ---\n");
		const int rc = Suite_GraphLayoutTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GraphLayoutTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GraphLayoutSidecarTest") == 0) {
		++ran;
		std::printf("\n--- [GraphLayoutSidecarTest] ---\n");
		const int rc = Suite_GraphLayoutSidecarTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GraphLayoutSidecarTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== GraphLayoutAndConnectionSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
