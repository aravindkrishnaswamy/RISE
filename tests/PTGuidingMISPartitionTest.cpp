//////////////////////////////////////////////////////////////////////
//
//  PTGuidingMISPartitionTest.cpp - Red-proof for DL-74 (docs/
//    docs/DEBT_LEDGER.md): under active OpenPGL path
//    guiding, PathTracingIntegrator's BSDF-sampling side and
//    LightSampler's next-event-estimation side must feed the SAME
//    function of direction to the MIS heuristic, or the two weights
//    stop summing to one and energy is created (or destroyed) at
//    every guided vertex.
//
//  THE INVARIANT THIS MEASURES
//
//    A white (reflectance 1) Lambertian surface under a CONSTANT-
//    radiance environment re-radiates exactly the environment's own
//    radiance:
//
//      L_out = INTEGRAL_hemisphere (1/PI) * L_env * cos(theta) dw
//            = L_env                                (albedo 1)
//
//    A single path-traced bounce from that surface estimates L_out
//    with exactly TWO strategies -- one env-NEE sample (weighted
//    w_nee) plus one BSDF/guided continuation that escapes to the
//    environment (weighted w_bsdf).  Their expectation is L_env if
//    and ONLY IF w_nee(w) + w_bsdf(w) == 1 for every direction w.
//    Any partition-of-unity violation shows up directly as a furnace
//    reading != 1.0 -- no reference render, no reference integrator,
//    no tolerance-shopping: the target is a closed form.
//
//    The same construction with an AREA light replacing the
//    environment (row (d)) uses the OTHER MIS pair on the same two
//    sides: `LightSampler`'s area-light NEE arm against
//    PathTracingIntegrator's emitter-HIT weight.  A uniform-radiance
//    sphere of radius R whose centre sits at distance d along the
//    surface normal (R < d, fully above the horizon) gives the
//    closed form
//
//      L_out = albedo * L_e * sin^2(theta_max) = L_e * R^2 / d^2
//
//    so that row is closed-form too.
//
//  WHAT WAS BROKEN (red on 8fcce0bf, the pre-fix HEAD)
//
//    The pre-fix code used the guided COMBINED pdf on the BSDF side
//    (`effectiveBsdfPdf`, the value the continuation's throughput was
//    actually divided by) and, for the env arm only and only in
//    one-sample-MIS mode, a DIFFERENTLY-BUILT combined pdf on the NEE
//    side.  The two disagreed in four independent ways:
//
//      1. alpha.  The escape side scales the base alpha by the
//         per-cell learned weight (`min(1, alpha*2*GetCellAlpha)`)
//         when `guidingLearnedAlpha` is on -- the DEFAULT -- while the
//         NEE side used the raw base `rc.guidingAlpha`.  Row (b).
//      2. alpha again.  `GuidingEffectiveAlpha` additionally HALVES
//         alpha for an `eRayReflection` lobe; NEE, which runs before
//         the lobe is chosen, could not and did not.  Row (c).
//      3. cosine product.  NEE applied `ApplyCosineProduct` to the
//         guide distribution unconditionally; the escape side applied
//         it only for `eRayDiffuse`.  Row (c).
//      4. coverage.  The area-light NEE arm got NO guiding term at all
//         (row (d)), and RIS-mode guiding was excluded outright (row
//         (e)), while both of their BSDF-side partners were guided.
//
//    Row (a) -- fixed alpha, diffuse lobe, environment, one-sample
//    mode -- is the one configuration where the two constructions
//    coincided, and is included as a CONTROL: it must be green both
//    before and after the fix, which is what proves the other four
//    rows are measuring the asymmetry and not the harness.
//
//  THE FIX THIS PINS (see docs/DEBT_LEDGER.md)
//
//    Separate the guided pdf's two roles.  The THROUGHPUT denominator
//    stays the true sampling density (per-lobe alpha, per-lobe cosine
//    convention, combined/RIS pdf) -- untouched, because dividing by
//    anything else would bias the estimator.  The MIS PARTNER density
//    becomes a lobe-INDEPENDENT NOMINAL pdf
//
//      p_mis(w) = alpha_nom * guide(w) + (1 - alpha_nom) * p_agg(w)
//
//    evaluated identically on every side.  MIS is unbiased for ANY
//    weights that partition to one, whether or not they are built
//    from the true sampling densities -- so the nominal pdf costs
//    nothing in correctness and buys exact partition.
//
//  WHY A MEAN AND NOT A SINGLE SAMPLE
//
//    One NEE sample plus one escape sample sum to L_env only in
//    EXPECTATION (each is a Monte Carlo estimate of its own half of
//    the same integral).  The estimator is bounded here by
//    construction -- the escape throughput cannot exceed
//    1/(1-alpha) and the NEE contribution cannot exceed
//    L_env/envPdf_min -- so a fixed, independently-seeded batch
//    converges tightly and the assertion tolerance (1.5%) sits far
//    below every measured pre-fix error (the smallest was ~7%).
//
//  Author: Aravind Krishnaswamy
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
#include "../src/Library/Interfaces/IEmitter.h"
#include "../src/Library/Rendering/PixelBasedRasterizerHelper.h"
#include "../src/Library/Rendering/EnvironmentSampler.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/PolishedSPF.h"
#include "../src/Library/Materials/TranslucentSPF.h"
#include "../src/Library/Materials/SchlickSPF.h"
#include "../src/Library/Materials/IsotropicPhongSPF.h"
#include "../src/Library/Materials/SchlickMaterial.h"
#include "../src/Library/Materials/TranslucentMaterial.h"
#include "../src/Library/Materials/SubSurfaceScatteringMaterial.h"
#include "../src/Library/Utilities/PathVertexEval.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Utilities/PathGuidingField.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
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
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

static void CheckRel( double measured, double expected, double relTol, const char* what )
{
	const double denom = std::fabs( expected ) > 1e-12 ? std::fabs( expected ) : 1.0;
	const double relErr = std::fabs( measured - expected ) / denom;
	if( relErr <= relTol ) {
		passCount++;
		std::cout << "    ok   " << what << "  measured=" << measured
			<< " expected=" << expected << " relErr=" << (relErr * 100.0) << "%" << std::endl;
	} else {
		failCount++;
		std::cout << "  FAIL: " << what << "  measured=" << measured
			<< " expected=" << expected << " relErr=" << (relErr * 100.0)
			<< "% tol=" << (relTol * 100.0) << "%" << std::endl;
	}
}

//////////////////////////////////////////////////////////////////////
// EVERYTHING FROM HERE TO `BuildSkewedField` IS GUIDING-INDEPENDENT.
//
// The DL-74 rows need OpenPGL (they configure a trained
// `PathGuidingField`); the DL-103 rows below do NOT -- they measure the
// UN-guided default path tracer, and a build without OpenPGL runs
// exactly the same integrator code at the site they exercise.  The
// `#ifdef RISE_ENABLE_OPENPGL` that used to wrap this whole file
// therefore starts further down, at the first guiding-only symbol, so
// the DL-103 red-proof is present in every build configuration.
//////////////////////////////////////////////////////////////////////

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

//////////////////////////////////////////////////////////////////////
// Row (c)'s ONLY difference from rows (a)/(b): the emitted lobe is
// tagged `eRayReflection` instead of `eRayDiffuse`.
//
// That tag is the sole input to BOTH asymmetries this row exists to
// measure -- `GuidingEffectiveAlpha`'s glossy half-damping, and
// PART 3's `pS->type == eRayDiffuse` gate on ApplyCosineProduct.
// Re-tagging a REAL LambertianSPF's output (rather than introducing a
// real glossy SPF) keeps every other variable -- the sampling
// density, the BSDF value, the geometric-horizon gate, and above all
// the albedo-1 white-furnace closed form -- bit-identical to rows
// (a)/(b), so a failure here can only be the lobe-type-dependent
// guiding asymmetry.  A production glossy lobe (GGXSPF's specular
// lobe, IsotropicPhongSPF, CoatedSPF's coat lobe) reaches the exact
// same integrator code with the same tag.
//////////////////////////////////////////////////////////////////////
class RetypingSPF : public virtual ISPF, public virtual Reference
{
	const ISPF& real;
	ScatteredRay::ScatRayType newType;

	void Retype( ScatteredRayContainer& rays ) const
	{
		for( unsigned int i = 0; i < rays.Count(); ++i ) {
			rays[i].type = newType;
		}
	}

protected:
	~RetypingSPF() override {}

public:
	RetypingSPF( const ISPF& delegate, ScatteredRay::ScatRayType t )
		: real( delegate ), newType( t ) {}

	void Scatter( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays, const IORStack& stack ) const override
	{
		real.Scatter( ri, sampler, rays, stack );
		Retype( rays );
	}
	void ScatterNM( const RayIntersectionGeometric& ri, ISampler& sampler, Scalar nm,
		ScatteredRayContainer& rays, const IORStack& stack ) const override
	{
		real.ScatterNM( ri, sampler, nm, rays, stack );
		Retype( rays );
	}
	Scalar Pdf( const RayIntersectionGeometric& ri, const Vector3& wo,
		const IORStack& stack ) const override { return real.Pdf( ri, wo, stack ); }
	Scalar PdfNM( const RayIntersectionGeometric& ri, const Vector3& wo, Scalar nm,
		const IORStack& stack ) const override { return real.PdfNM( ri, wo, nm, stack ); }
};

class RetypedLambertianMaterial : public LambertianMaterial
{
	RetypingSPF* pRetyped;
protected:
	~RetypedLambertianMaterial() override { safe_release( pRetyped ); }
public:
	RetypedLambertianMaterial( const IPainter& ref, ScatteredRay::ScatRayType t )
		: LambertianMaterial( ref )
	{
		pRetyped = new RetypingSPF( *pSPF, t );
		GlobalLog()->PrintNew( pRetyped, __FILE__, __LINE__, "retyping SPF" );
	}
	ISPF* GetSPF() const override { return pRetyped; }
};

//////////////////////////////////////////////////////////////////////
// Row (f)'s ONLY difference from row (a): this SPF's sampling density
// depends on the IOR STACK it is handed.
//
// WHY THAT IS THE VARIABLE UNDER TEST.  The BSDF-sampling side of the
// MIS pair evaluates the material's aggregate pdf against the LIVE
// stack (`PTEvalPdfAtSurface(pSPF, ..., iorStack)`), while
// `LightSampler`'s four NEE arms evaluate it against a
// `static const IORStack defaultIOR(1.0)` sentinel.  For any material
// whose pdf reads the stack the two `p_aggregate` values differ, and
// the nominal MIS density built on top of them stops being ONE
// function of direction -- the exact failure DL-74 exists to close.
//
// Production materials that read the stack in `Pdf()`:
//   * `PolishedSPF::Pdf`   -- `ior_stack.top()` drives the Fresnel Rs
//                             that weights its specular/diffuse lobe
//                             mixture (PolishedSPF.cpp).
//   * `TranslucentSPF::Pdf` -- `!ior_stack.containsCurrent()` selects
//                             whether the geometric-horizon gate runs
//                             (TranslucentSPF.cpp).
// `RealMaterialStackPremise()` below asserts that dependence directly
// on the production code, so this decorator is a controlled stand-in
// for a measured behaviour, not a straw man.
//
// WHY A DECORATOR AND NOT `polished_material` ITSELF.  The furnace
// target here is a CLOSED FORM (`L_out == L_env` for an albedo-1
// surface under a constant environment), which needs a material whose
// directional albedo is exactly 1.  Neither PolishedSPF nor
// TranslucentSPF is exactly energy-conserving, so neither has a
// closed-form furnace value, and their unguided readings cannot serve
// as a reference either (a multi-lobe material's unguided escape side
// stored the SELECTED lobe's pdf while NEE used the aggregate -- DL-103,
// closed 2026-09-17 -- and their GUIDED readings carried DL-67's
// mismatch, closed 2026-09-27; see the DL-67 rows at the end of this
// file).  This decorator keeps the
// albedo-1 Lambertian BRDF (so the closed form holds exactly) and
// varies ONLY the stack-dependence of the sampling density.
//
// THE TWO LOBES, and why both are legitimate sampling densities:
//   stack.top() <= 1.2 (the `defaultIOR` sentinel's value):
//       delegate to the real LambertianSPF -- cosine hemisphere about
//       the shading normal, pdf = cos/PI, kray = reflectance.
//   stack.top() >  1.2 (inside the dielectric, the live stack):
//       uniform over the hemisphere about a TILTED axis
//       n' = normalize(N + kTilt*(0,1,0)), pdf = 1/(2*PI) inside that
//       hemisphere and 0 outside it, kray = reflectance*2*max(0,cos).
// MIS is unbiased for ANY valid sampling density, so the furnace still
// reads L_env exactly once the two sides agree -- including over the
// wedge where the tilted hemisphere does NOT cover the upper
// hemisphere, where `p_aggregate` is legitimately 0 and DL-74's
// documented "no BSDF-side partner exists, NEE takes the whole sample"
// rule has to fire on both sides at once.
//
// The tilted lobe always emits exactly one ray (no horizon rejection):
// a Scatter() that sometimes returns NOTHING would make PART 3 break
// out before the guiding block and silently drop the guided half of
// the one-sample mixture, which would bias the row for a reason that
// has nothing to do with the stack.
//////////////////////////////////////////////////////////////////////
static const Scalar kStackAwareTilt = 1.0;

class StackAwareSPF : public virtual ISPF, public virtual Reference
{
	const ISPF& real;
	const IPainter& reflectance;

	static bool Inside( const IORStack& stack ) { return stack.top() > 1.2; }

	static Vector3 TiltedAxis( const RayIntersectionGeometric& ri )
	{
		const Vector3 n = ( Vector3Ops::Dot( ri.ray.Dir(), ri.onb.w() ) > NEARZERO )
			? -ri.onb.w() : ri.onb.w();
		return Vector3Ops::Normalize(
			n + Vector3( 0, kStackAwareTilt, 0 ) );
	}

	void ScatterTilted( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRay& out ) const
	{
		const Vector3 axis = TiltedAxis( ri );
		OrthonormalBasis3D onb;
		onb.CreateFromW( axis );

		const Scalar u0 = sampler.Get1D();
		const Scalar u1 = sampler.Get1D();
		const Scalar z = u0;								// uniform in cos-free z
		const Scalar r = std::sqrt( r_max( Scalar(0), Scalar(1) - z * z ) );
		const Scalar phi = TWO_PI * u1;
		const Vector3 dir = onb.Transform(
			Vector3( r * std::cos( phi ), r * std::sin( phi ), z ) );

		out.type = ScatteredRay::eRayDiffuse;
		out.ray.Set( ri.ptIntersection, dir );
		out.pdf = 1.0 / TWO_PI;
		out.isDelta = false;
	}

	Scalar TiltedPdf( const RayIntersectionGeometric& ri, const Vector3& wo ) const
	{
		return Vector3Ops::Dot( wo, TiltedAxis( ri ) ) > 0 ? Scalar( 1.0 / TWO_PI ) : Scalar( 0 );
	}

	//! kray is the FULL throughput factor BSDF*cos/pdf (ISPF.h's
	//! contract -- LambertianSPF's cosine-sampled kray is exactly the
	//! reflectance for the same reason).
	Scalar TiltedCosFactor( const RayIntersectionGeometric& ri, const Vector3& wo ) const
	{
		const Vector3 n = ( Vector3Ops::Dot( ri.ray.Dir(), ri.onb.w() ) > NEARZERO )
			? -ri.onb.w() : ri.onb.w();
		const Scalar c = Vector3Ops::Dot( wo, n );
		return c > 0 ? 2.0 * c : 0.0;
	}

protected:
	~StackAwareSPF() override {}

public:
	StackAwareSPF( const ISPF& delegate, const IPainter& ref )
		: real( delegate ), reflectance( ref ) {}

	void Scatter( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays, const IORStack& stack ) const override
	{
		if( !Inside( stack ) ) {
			real.Scatter( ri, sampler, rays, stack );
			return;
		}
		ScatteredRay s;
		ScatterTilted( ri, sampler, s );
		s.kray = reflectance.GetColor( ri ) * TiltedCosFactor( ri, s.ray.Dir() );
		rays.AddScatteredRay( s );
	}

	void ScatterNM( const RayIntersectionGeometric& ri, ISampler& sampler, Scalar nm,
		ScatteredRayContainer& rays, const IORStack& stack ) const override
	{
		if( !Inside( stack ) ) {
			real.ScatterNM( ri, sampler, nm, rays, stack );
			return;
		}
		ScatteredRay s;
		ScatterTilted( ri, sampler, s );
		s.krayNM = reflectance.GetColorNM( ri, nm ) * TiltedCosFactor( ri, s.ray.Dir() );
		rays.AddScatteredRay( s );
	}

	Scalar Pdf( const RayIntersectionGeometric& ri, const Vector3& wo,
		const IORStack& stack ) const override
	{
		return Inside( stack ) ? TiltedPdf( ri, wo ) : real.Pdf( ri, wo, stack );
	}

	Scalar PdfNM( const RayIntersectionGeometric& ri, const Vector3& wo, Scalar nm,
		const IORStack& stack ) const override
	{
		return Inside( stack ) ? TiltedPdf( ri, wo ) : real.PdfNM( ri, wo, nm, stack );
	}
};

class StackAwareLambertianMaterial : public LambertianMaterial
{
	StackAwareSPF* pStackAware;
protected:
	~StackAwareLambertianMaterial() override { safe_release( pStackAware ); }
public:
	StackAwareLambertianMaterial( const IPainter& ref )
		: LambertianMaterial( ref )
	{
		pStackAware = new StackAwareSPF( *pSPF, ref );
		GlobalLog()->PrintNew( pStackAware, __FILE__, __LINE__, "stack-aware SPF" );
	}
	ISPF* GetSPF() const override { return pStackAware; }
};

//////////////////////////////////////////////////////////////////////
// Fixture: loads a scene, renders one cheap frame so RayCaster::
// AttachScene runs (which is what builds the real LightSampler and,
// for the env rows, its EnvironmentSampler -- note AttachScene calls
// Prepare() BEFORE SetEnvironmentSampler(), so the sampler only
// exists after a render, never straight after the load), then exposes
// the live IRayCaster* / IScene* through the same accessor production
// code uses (PixelBasedRasterizerHelper::GetRayCaster).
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
		std::snprintf( fname, sizeof(fname), "pt_guiding_mis_%s_%d.RISEscene", tag, RiseTestPid() );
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

		std::srand( 991u );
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

//////////////////////////////////////////////////////////////////////
// Scene text.
//////////////////////////////////////////////////////////////////////
static std::string EnvOnlyScene()
{
	return std::string(
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 0.6 0.6 0.6\n}\n"
		"\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n"
		"\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n"
		"\toidn_denoise FALSE\n\tradiance_map pnt_env\n\tradiance_background TRUE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 0\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 10.0\n}\n"
		"\n" );
}

//////////////////////////////////////////////////////////////////////
// One furnace sample through the PRODUCTION integrator entry point.
// Shared by the DL-74 guiding rows and the DL-103 multi-lobe rows --
// the only difference between them is what the caller put in `rc`.
//////////////////////////////////////////////////////////////////////
static Scalar IntegrateOneSample(
	const Fixture& fx,
	const IMaterial& material,
	PathTracingIntegrator& integrator,
	StubObject& shadingObject,
	RuntimeContext& rc,
	ISampler& sampler,
	const IObject* pEnclosing,
	// DL-67: the incoming ray's direction.  Every pre-DL-67 row uses the
	// default, straight down the normal; the DL-67 rows also run at an
	// oblique incidence so a multi-lobe SPF's lobes are not all centred on
	// the same axis.
	const Vector3& inDir = Vector3( 0, 0, -1 ),
	// DL-67 round 2: the SHADING normal (a bump/normal-map tilt); the
	// geometric normal stays +Z.  Default: untilted.
	const Vector3& shadingN = Vector3( 0, 0, 1 ) )
{
	const RasterizerState rast{};

	// Front-facing hit at the origin with the normal along +Z: the
	// incoming ray travels toward -Z, so Dot(dir, N) < 0 and both
	// LambertianSPF and GuidingCosineNormal keep the +Z hemisphere.
	RayIntersection hit( Ray( Point3( -inDir.x, -inDir.y, -inDir.z ), inDir ), rast );
	hit.geometric.bHit = true;
	hit.geometric.range = 1;
	hit.geometric.ptIntersection = Point3( 0, 0, 0 );
	hit.geometric.vNormal = shadingN;
	hit.geometric.vGeomNormal = Vector3( 0, 0, 1 );
	hit.geometric.onb.CreateFromW( hit.geometric.vNormal );
	hit.pObject = &shadingObject;
	hit.pMaterial = &material;

	IORStack stack( 1.0 );
	if( pEnclosing ) {
		stack.SetCurrentObject( pEnclosing );
		stack.push( 1.5 );
	}

	const RISEPel r = integrator.IntegrateFromHit(
		rc, rast, hit, *fx.pScene, *fx.pCaster, sampler,
		/*pRadianceMap*/ 0, /*startDepth*/ 0, stack,
		/*bsdfPdf_*/ 0, /*bsdfTimesCos_*/ RISEPel( 0, 0, 0 ),
		/*considerEmission_*/ true, /*importance_*/ 1,
		IRayCaster::RAY_STATE::eRayDiffuse,
		0, 0, 0, 0, 0, 0, false, false );

	return ColorMath::MaxValue( r );
}

//////////////////////////////////////////////////////////////////////
//
//  DL-103 (docs/DEBT_LEDGER.md) -- the UN-GUIDED
//  multi-lobe rows.  No guiding field, no OpenPGL: the default path
//  tracer, the configuration every shipped render uses.
//
//  THE DEFECT.  `LightSampler`'s NEE arms weight against the
//  material's AGGREGATE `IMaterial::Pdf()` -- the density of the whole
//  `Scatter` procedure, summed over its lobes.  PART 3's escape-side
//  partner, with guiding inactive, was the SELECTED lobe's own
//  `pS->pdf`.  At a single-lobe SPF the two coincide, which is why
//  every pre-existing furnace in this file (all Lambertian) is blind
//  to it.  At a multi-lobe SPF they are different functions of
//  direction, so `w_bsdf(w) + w_nee(w) != 1` and the estimator reads
//  off its own closed form.
//
//  THE MATERIAL.  Two overlapping, non-delta, cosine-power lobes about
//  the shading normal:
//
//      p_I(w) = (n_I + 1) cos^n_I(theta) / (2 PI)      (integrates to 1)
//      f_I(w) = c_I p_I(w) / cos(theta)                (so kray_I = c_I)
//
//  with `n_A = 1` (a plain cosine lobe) and `n_B = 63` (a narrow one),
//  `c_A = 0.3`, `c_B = 0.7`.  Three properties make this a closed-form
//  furnace rather than a comparison against another integrator:
//
//   1. `kray_I = c_I` is CONSTANT, so `RandomlySelect`'s kray-weighted
//      lobe choice is exactly `w_I = c_I / sum_J c_J = c_I`, and the
//      material's aggregate density is the fixed mixture
//      `Pdf(w) = sum_I c_I p_I(w)` -- a well-defined function of
//      direction, which a direction-dependent kray would not give.
//   2. `f(w) cos(theta) = sum_I c_I p_I(w) = Pdf(w)` identically, so
//      the BRDF is `Pdf(w)/cos(theta)` and its bihemispherical albedo
//      is `sum_I c_I = 1` EXACTLY.  The white-furnace target is
//      therefore `L_env`, the same closed form the DL-74 rows use.
//   3. Over a cone of half-angle `theta_max` (the area row) the same
//      algebra integrates in closed form to
//      `sum_I c_I (1 - cos^(n_I+1)(theta_max))`, which reduces to the
//      Lambertian `R^2/d^2` when the only lobe is the cosine one.
//
//  THE CONTROL.  `MultiLobeMaterial(true)` emits ONE ray drawn from
//  that same mixture, with `pdf = Pdf(w)` and `kray = 1` (exact, by
//  property 2).  Identical BRDF, identical marginal sampling density,
//  identical closed form -- the ONLY variable is whether the lobes
//  reach the integrator as one `ScatteredRay` or two.  It is green
//  before and after the fix, which is what proves the two-lobe rows
//  measure the per-lobe/aggregate partner mismatch and not the
//  harness, the material, or the sampling density.
//
//  WHY A SYNTHETIC SPF AND NOT `schlick_material`.  Same reason DL-74
//  row (f) uses a decorator: a closed-form furnace needs albedo
//  exactly 1, and no production multi-lobe SPF is exactly
//  energy-conserving (`SchlickSPF`'s own kray differs from its BRDF
//  integral by up to 20% at grazing -- DL-127).  `RealMultiLobePremise`
//  below asserts on the PRODUCTION `SchlickSPF` and
//  `IsotropicPhongSPF` that the quantity this material stands in for
//  -- aggregate `Pdf()` vs the selected lobe's `.pdf` -- really does
//  diverge there, so the decorator is a controlled stand-in for
//  measured behaviour rather than a straw man.
//
//////////////////////////////////////////////////////////////////////
static const unsigned int	kLobeAPower  = 1;		///< plain cosine lobe
static const unsigned int	kLobeBPower  = 63;		///< narrow lobe
static const Scalar			kLobeAWeight = 0.3;		///< c_A
static const Scalar			kLobeBWeight = 0.7;		///< c_B  (c_A + c_B == 1)

//! Solid-angle density of a cos^n hemisphere: `(n+1) c^n / (2 PI)`.
static Scalar CosPowerPdf( const Scalar c, const unsigned int n )
{
	return c > 0 ? ( n + 1 ) * std::pow( (double)c, (double)n ) / TWO_PI : Scalar( 0 );
}

//! The material's AGGREGATE density -- the mixture `RandomlySelect`
//! plus the per-lobe sampling actually realizes.
static Scalar MultiLobeAggregatePdf( const Scalar c )
{
	return kLobeAWeight * CosPowerPdf( c, kLobeAPower ) +
		   kLobeBWeight * CosPowerPdf( c, kLobeBPower );
}

//! The outward shading axis, oriented against the incoming ray -- the
//! same idiom `StackAwareSPF` above uses.
static Vector3 FurnaceAxis( const RayIntersectionGeometric& ri )
{
	return ( Vector3Ops::Dot( ri.ray.Dir(), ri.onb.w() ) > NEARZERO )
		? -ri.onb.w() : ri.onb.w();
}

static Vector3 SampleCosPower( const Vector3& axis, const unsigned int n,
	const Scalar u0, const Scalar u1 )
{
	OrthonormalBasis3D onb;
	onb.CreateFromW( axis );
	const Scalar c = std::pow( (double)u0, 1.0 / ( (double)n + 1.0 ) );
	const Scalar s = std::sqrt( r_max( Scalar( 0 ), Scalar( 1 ) - c * c ) );
	const Scalar phi = TWO_PI * u1;
	return onb.Transform( Vector3( s * std::cos( phi ), s * std::sin( phi ), c ) );
}

class MultiLobeSPF : public virtual ISPF, public virtual Reference
{
	const bool bSingleLobe;

	void Emit( const RayIntersectionGeometric& ri, ISampler& sampler,
		const unsigned int n, const Scalar kray, ScatteredRayContainer& rays ) const
	{
		const Vector3 axis = FurnaceAxis( ri );
		ScatteredRay s;
		s.type = ScatteredRay::eRayDiffuse;
		s.isDelta = false;
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		const Scalar xi2U = sampler.Get1D();
		const Scalar xi2V = sampler.Get1D();
		s.ray.Set( ri.ptIntersection,
			SampleCosPower( axis, n, xi2U, xi2V ) );
		s.pdf = CosPowerPdf( Vector3Ops::Dot( s.ray.Dir(), axis ), n );
		s.kray = RISEPel( kray, kray, kray );
		s.krayNM = kray;
		rays.AddScatteredRay( s );
	}

	//! The CONTROL: one ray drawn from the aggregate mixture, so the
	//! selected lobe's `.pdf` IS the aggregate `Pdf()`.  `kray` is
	//! exactly 1 because `f cos == Pdf` by construction.
	void EmitMixture( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays ) const
	{
		const Vector3 axis = FurnaceAxis( ri );
		const unsigned int n = ( sampler.Get1D() < kLobeAWeight )
			? kLobeAPower : kLobeBPower;
		ScatteredRay s;
		s.type = ScatteredRay::eRayDiffuse;
		s.isDelta = false;
		const Scalar xiU = sampler.Get1D();
		const Scalar xiV = sampler.Get1D();
		s.ray.Set( ri.ptIntersection,
			SampleCosPower( axis, n, xiU, xiV ) );
		s.pdf = MultiLobeAggregatePdf( Vector3Ops::Dot( s.ray.Dir(), axis ) );
		s.kray = RISEPel( 1, 1, 1 );
		s.krayNM = 1;
		rays.AddScatteredRay( s );
	}

	void ScatterBoth( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays ) const
	{
		if( bSingleLobe ) {
			EmitMixture( ri, sampler, rays );
			return;
		}
		Emit( ri, sampler, kLobeAPower, kLobeAWeight, rays );
		Emit( ri, sampler, kLobeBPower, kLobeBWeight, rays );
	}

protected:
	~MultiLobeSPF() override {}

public:
	explicit MultiLobeSPF( bool singleLobe ) : bSingleLobe( singleLobe ) {}

	void Scatter( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays, const IORStack& ) const override
	{
		ScatterBoth( ri, sampler, rays );
	}
	void ScatterNM( const RayIntersectionGeometric& ri, ISampler& sampler, Scalar,
		ScatteredRayContainer& rays, const IORStack& ) const override
	{
		ScatterBoth( ri, sampler, rays );
	}
	Scalar Pdf( const RayIntersectionGeometric& ri, const Vector3& wo,
		const IORStack& ) const override
	{
		return MultiLobeAggregatePdf( Vector3Ops::Dot( wo, FurnaceAxis( ri ) ) );
	}
	Scalar PdfNM( const RayIntersectionGeometric& ri, const Vector3& wo, Scalar,
		const IORStack& stack ) const override
	{
		return Pdf( ri, wo, stack );
	}
};

//! `f(w) = Pdf(w) / cos(theta)` -- the BRDF whose lobe decomposition
//! the SPF above samples.  Bihemispherical albedo exactly 1.
class MultiLobeBRDF : public virtual IBSDF, public virtual Reference
{
	static Scalar Value1( const Vector3& w, const RayIntersectionGeometric& ri )
	{
		const Scalar c = Vector3Ops::Dot( w, FurnaceAxis( ri ) );
		return c > 0 ? MultiLobeAggregatePdf( c ) / c : Scalar( 0 );
	}
protected:
	~MultiLobeBRDF() override {}
public:
	RISEPel value( const Vector3& vLightIn,
		const RayIntersectionGeometric& ri ) const override
	{
		const Scalar f = Value1( vLightIn, ri );
		return RISEPel( f, f, f );
	}
	Scalar valueNM( const Vector3& vLightIn,
		const RayIntersectionGeometric& ri, const Scalar ) const override
	{
		return Value1( vLightIn, ri );
	}
};

class MultiLobeMaterial : public virtual IMaterial, public virtual Reference
{
	MultiLobeBRDF*	pBRDF;
	MultiLobeSPF*	pSPF;
protected:
	~MultiLobeMaterial() override { safe_release( pBRDF ); safe_release( pSPF ); }
public:
	explicit MultiLobeMaterial( bool singleLobe )
	{
		pBRDF = new MultiLobeBRDF();
		GlobalLog()->PrintNew( pBRDF, __FILE__, __LINE__, "multi-lobe BRDF" );
		pSPF = new MultiLobeSPF( singleLobe );
		GlobalLog()->PrintNew( pSPF, __FILE__, __LINE__, "multi-lobe SPF" );
	}
	IBSDF* GetBSDF() const override { return pBRDF; }
	ISPF* GetSPF() const override { return pSPF; }
	IEmitter* GetEmitter() const override { return 0; }
};

//! Un-guided batch -- the DL-103 configuration (`rc` left at its
//! defaults, which is exactly what a shipped render uses).
static Scalar RunUnguidedBatch(
	const Fixture& fx,
	const IMaterial& material,
	unsigned int nSamples,
	unsigned int seedBase )
{
	PathTracingIntegrator* integrator =
		new PathTracingIntegrator( ManifoldSolverConfig(), StabilityConfig() );
	GlobalLog()->PrintNew( integrator, __FILE__, __LINE__, "integrator" );
	integrator->SetMaxPathDepth( 2 );

	StubObject* shadingObject = new StubObject();
	GlobalLog()->PrintNew( shadingObject, __FILE__, __LINE__, "shading object" );

	Scalar sum = 0;
	for( unsigned int s = 0; s < nSamples; ++s ) {
		RandomNumberGenerator rng( seedBase + s );
		IndependentSampler sampler( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		sum += IntegrateOneSample( fx, material, *integrator, *shadingObject,
			rc, sampler, 0 );
	}

	integrator->release();
	shadingObject->release();
	return sum / nSamples;
}

//////////////////////////////////////////////////////////////////////
// PREMISE for the DL-103 rows: on a PRODUCTION multi-lobe SPF the
// selected lobe's own `.pdf` and the material's aggregate `Pdf()` at
// the SAME direction really are different numbers.  Deterministic
// (fixed seed), no render, no closed form -- it measures the two
// production functions directly.
//////////////////////////////////////////////////////////////////////
static void ProbeAggregateVsLobe( const ISPF& spf, const char* what,
	unsigned int& outMaxLobes, Scalar& outMinRatio, Scalar& outMaxRatio )
{
	const RasterizerState rast{};
	RayIntersectionGeometric ri( Ray( Point3( 0, 0, 1 ),
		Vector3Ops::Normalize( Vector3( 0.5, 0, -1 ) ) ), rast );
	ri.bHit = true;
	ri.range = 1;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( ri.vNormal );

	const IORStack stack( 1.0 );
	RandomNumberGenerator rng( 77u );
	IndependentSampler sampler( rng );

	outMaxLobes = 0;
	outMinRatio = 1e30;
	outMaxRatio = 0;
	unsigned int nComparable = 0;

	for( unsigned int i = 0; i < 4096; ++i ) {
		ScatteredRayContainer rays;
		spf.Scatter( ri, sampler, rays, stack );
		if( rays.Count() > outMaxLobes ) outMaxLobes = rays.Count();
		for( unsigned int r = 0; r < rays.Count(); ++r ) {
			const ScatteredRay& s = rays[r];
			if( s.isDelta || s.pdf <= NEARZERO ) continue;
			const Scalar agg = spf.Pdf( ri, s.ray.Dir(), stack );
			if( agg <= NEARZERO ) continue;
			const Scalar ratio = agg / s.pdf;
			if( ratio < outMinRatio ) outMinRatio = ratio;
			if( ratio > outMaxRatio ) outMaxRatio = ratio;
			nComparable++;
		}
	}

	std::cout << "    " << what << ": max lobes/Scatter " << outMaxLobes
		<< ", aggregate/selected-lobe pdf ratio over " << nComparable
		<< " non-delta draws in [" << outMinRatio << ", " << outMaxRatio << "]"
		<< std::endl;
}

static void RealMultiLobePremise()
{
	std::cout << "DL-103 premise: a production multi-lobe SPF's aggregate Pdf() "
		"differs from the selected lobe's own pdf" << std::endl;

	UniformColorPainter* diffuse = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
	GlobalLog()->PrintNew( diffuse, __FILE__, __LINE__, "premise diffuse" );
	UniformColorPainter* specular = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
	GlobalLog()->PrintNew( specular, __FILE__, __LINE__, "premise specular" );
	UniformScalarPainter* roughness = new UniformScalarPainter( 0.25 );
	GlobalLog()->PrintNew( roughness, __FILE__, __LINE__, "premise roughness" );
	UniformScalarPainter* isotropy = new UniformScalarPainter( 1.0 );
	GlobalLog()->PrintNew( isotropy, __FILE__, __LINE__, "premise isotropy" );
	UniformScalarPainter* exponent = new UniformScalarPainter( 30.0 );
	GlobalLog()->PrintNew( exponent, __FILE__, __LINE__, "premise exponent" );

	{
		SchlickSPF* spf = new SchlickSPF( *diffuse, *specular, *roughness, *isotropy );
		GlobalLog()->PrintNew( spf, __FILE__, __LINE__, "premise SchlickSPF" );
		unsigned int lobes = 0;
		Scalar lo = 0, hi = 0;
		ProbeAggregateVsLobe( *spf, "SchlickSPF", lobes, lo, hi );
		Check( lobes >= 2, "premise: production SchlickSPF emits >= 2 lobes per Scatter" );
		Check( hi > 1.05 || lo < 0.95,
			"premise: SchlickSPF's aggregate Pdf() differs from the selected lobe's pdf" );
		spf->release();
	}

	{
		IsotropicPhongSPF* spf = new IsotropicPhongSPF( *diffuse, *specular, *exponent );
		GlobalLog()->PrintNew( spf, __FILE__, __LINE__, "premise IsotropicPhongSPF" );
		unsigned int lobes = 0;
		Scalar lo = 0, hi = 0;
		ProbeAggregateVsLobe( *spf, "IsotropicPhongSPF", lobes, lo, hi );
		Check( lobes >= 2, "premise: production IsotropicPhongSPF emits >= 2 lobes per Scatter" );
		Check( hi > 1.05 || lo < 0.95,
			"premise: IsotropicPhongSPF's aggregate Pdf() differs from the selected lobe's pdf" );
		spf->release();
	}

	exponent->release();
	isotropy->release();
	roughness->release();
	specular->release();
	diffuse->release();
}

//////////////////////////////////////////////////////////////////////
// DL-103 row (j): un-guided env furnace at a MULTI-LOBE vertex.
// Closed form: albedo 1 under a constant environment re-radiates
// L_env.
//////////////////////////////////////////////////////////////////////
static void RunMultiLobeEnvRow()
{
	std::cout << "DL-103 env furnace (guiding OFF): one env-NEE + one multi-lobe "
		"escape must partition to 1" << std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "mlenv" ), "multi-lobe env fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	const LightSampler* pLS = fx.pCaster->GetLightSampler();
	Check( pGlobal != 0 && pLS != 0,
		"multi-lobe env fixture has a radiance map and a LightSampler" );
	if( !pGlobal || !pLS ) return;
	const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
	Check( pES != 0 && pES->IsValid(),
		"multi-lobe env fixture has a valid EnvironmentSampler" );
	if( !pES || !pES->IsValid() ) return;

	const RasterizerState rast{};
	const Scalar Lenv = ColorMath::MaxValue(
		pGlobal->GetRadiance( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast ) );
	Check( Lenv > 0, "multi-lobe env radiance probe is positive" );
	if( Lenv <= 0 ) return;

	MultiLobeMaterial* twoLobe = new MultiLobeMaterial( false );
	GlobalLog()->PrintNew( twoLobe, __FILE__, __LINE__, "two-lobe material" );
	MultiLobeMaterial* oneLobe = new MultiLobeMaterial( true );
	GlobalLog()->PrintNew( oneLobe, __FILE__, __LINE__, "one-lobe control material" );

	const unsigned int kN = 40000;

	// CONTROL: same BRDF, same marginal sampling density, ONE lobe.
	{
		const Scalar m = RunUnguidedBatch( fx, *oneLobe, kN, 21000 );
		std::cout << "    (j-control) one-lobe mixture " << m
			<< " , expected " << Lenv << std::endl;
		CheckRel( m, Lenv, 0.03,
			"(j-control) SINGLE-lobe mixture SPF, guiding off: furnace reads L_env" );
	}

	// Row (j): the identical BRDF reaching the integrator as TWO lobes.
	{
		const Scalar m = RunUnguidedBatch( fx, *twoLobe, kN, 22000 );
		std::cout << "    (j) two-lobe " << m << " , expected " << Lenv << std::endl;
		CheckRel( m, Lenv, 0.03,
			"(j) MULTI-lobe SPF, guiding off: env-NEE vs the escape weight "
			"partition to 1 (furnace reads L_env)" );
	}

	oneLobe->release();
	twoLobe->release();
}

//////////////////////////////////////////////////////////////////////
// Row (k)'s own emitter: the SAME construction as `AreaLightScene`
// but a SMALL sphere (R 0.5 at distance 5 rather than R 2 at 5).
//
// WHY THE SIZE MATTERS.  A partition-of-unity violation is only
// visible where the two techniques' densities are COMPARABLE -- where
// `PowerHeuristic` is actually splitting.  `LightSampler`'s
// area-sampled solid-angle density is `d^2 / (A cos_light)`, which for
// the R=2 emitter is ~0.18 sr^-1: three orders below the narrow lobe's
// own ~10 sr^-1, so `w_bsdf` saturates at 1 for that lobe and the
// wrong partner changes nothing (measured: row (k) at R=2 reads within
// 0.33 % of its closed form both before and after the fix -- a green
// row, not a red-proof).  Shrinking the emitter to R=0.5 raises that
// density to ~8 sr^-1, straddling the two lobes' own densities (0.32
// and 10.2), and the same defect then moves the furnace 12.7 % (a
// quadrature of the two weightings over the emitter's cone predicts
// +12.70 %; the R=2 geometry's own prediction, -0.45 %, matches its
// measured -0.33 %, which is what validates the model).
//////////////////////////////////////////////////////////////////////
static const Scalar kMLSphereRadius = 0.5;
static const Scalar kMLSphereDist   = 5.0;

static std::string MultiLobeAreaLightScene()
{
	std::ostringstream ss;
	ss <<
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n"
		"\n"
		"lambertian_luminaire_material\n{\n\tname emitter\n\texitance white\n"
		"\tscale 4.0\n\tmaterial none\n}\n"
		"\n"
		"sphere_geometry\n{\n\tname lightball\n\tradius " << kMLSphereRadius << "\n}\n"
		"\n"
		"standard_object\n{\n\tname light_object\n\tgeometry lightball\n"
		"\tmaterial emitter\n\tposition 0 0 " << kMLSphereDist << "\n}\n"
		"\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n"
		"\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 -3\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 40.0\n}\n"
		"\n";
	return ss.str();
}

//////////////////////////////////////////////////////////////////////
// DL-103 row (k): un-guided AREA-light furnace at a MULTI-LOBE vertex
// -- the OTHER MIS pair (LightSampler's area arm against PART 1's
// emitter-HIT weight).  Closed form over the emitter's cone of
// half-angle theta_max (sin(theta_max) = R/d):
//
//   L_out = L_e * sum_I c_I * (1 - cos^(n_I+1)(theta_max))
//
// which reduces to the Lambertian `L_e * R^2/d^2` when the only lobe
// is the cosine one (n = 1, c = 1).
//////////////////////////////////////////////////////////////////////
static void RunMultiLobeAreaRow()
{
	std::cout << "DL-103 area furnace (guiding OFF): one area-NEE + one multi-lobe "
		"emitter hit must partition to 1" << std::endl;

	Fixture fx;
	Check( fx.Build( MultiLobeAreaLightScene(), "mlarea" ), "multi-lobe area fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;
	Check( fx.pScene->GetGlobalRadianceMap() == 0,
		"multi-lobe area fixture has NO env map" );

	const RasterizerState rast{};
	Scalar Le = 0;
	{
		RayIntersection probe( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast );
		fx.pScene->GetObjects()->IntersectRay( probe, true, true, false );
		Check( probe.geometric.bHit && probe.pMaterial != 0,
			"multi-lobe area fixture: the emissive sphere is hit up the normal axis" );
		if( !probe.geometric.bHit || !probe.pMaterial ) return;
		IEmitter* pEm = probe.pMaterial->GetEmitter();
		Check( pEm != 0, "multi-lobe area fixture: the sphere carries an emitter" );
		if( !pEm ) return;
		Le = ColorMath::MaxValue( pEm->emittedRadiance(
			probe.geometric, -probe.geometric.ray.Dir(), probe.geometric.vNormal ) );
		Check( Le > 0, "multi-lobe area fixture: emitted radiance probe is positive" );
		if( Le <= 0 ) return;
	}

	const Scalar cosMax = std::sqrt( 1.0 -
		( kMLSphereRadius * kMLSphereRadius ) / ( kMLSphereDist * kMLSphereDist ) );
	const Scalar expected = Le * (
		kLobeAWeight * ( 1.0 - std::pow( (double)cosMax, (double)kLobeAPower + 1.0 ) ) +
		kLobeBWeight * ( 1.0 - std::pow( (double)cosMax, (double)kLobeBPower + 1.0 ) ) );

	MultiLobeMaterial* twoLobe = new MultiLobeMaterial( false );
	GlobalLog()->PrintNew( twoLobe, __FILE__, __LINE__, "two-lobe material" );
	MultiLobeMaterial* oneLobe = new MultiLobeMaterial( true );
	GlobalLog()->PrintNew( oneLobe, __FILE__, __LINE__, "one-lobe control material" );

	const unsigned int kN = 80000;

	{
		const Scalar m = RunUnguidedBatch( fx, *oneLobe, kN, 23000 );
		std::cout << "    (k-control) one-lobe mixture " << m
			<< " , expected " << expected << std::endl;
		CheckRel( m, expected, 0.04,
			"(k-control) SINGLE-lobe mixture SPF, guiding off: area furnace reads "
			"the cone closed form" );
	}

	{
		const Scalar m = RunUnguidedBatch( fx, *twoLobe, kN, 24000 );
		std::cout << "    (k) two-lobe " << m << " , expected " << expected << std::endl;
		CheckRel( m, expected, 0.04,
			"(k) MULTI-lobe SPF, guiding off: area-NEE vs the emitter-hit weight "
			"partition to 1 (area furnace reads the cone closed form)" );
	}

	oneLobe->release();
	twoLobe->release();
}

//////////////////////////////////////////////////////////////////////
//
//  DL-170 (docs/DEBT_LEDGER.md) -- the
//  HWSS twin of row (j).  `PathTracingIntegrator::IntegrateFromHitHWSS`
//  computes ONE aggregate MIS-partner density at the HERO wavelength
//  (`misBsdfPdfHW`) and applies that SAME scalar to every companion
//  wavelength's own emitter-hit / env-escape weight, while each
//  companion's OWN NEE arm (`LightSampler::EvaluateDirectLightingNM`)
//  evaluates the material's aggregate `PdfNM` at ITS OWN lambda.  At a
//  material whose aggregate density is wavelength-INDEPENDENT (every
//  furnace above, including row (j)/(k)'s own material run through
//  `ScatterNM`) the two coincide and the bug is invisible; this row
//  uses a material whose two lobes' SELECTION WEIGHTS vary with
//  wavelength -- matching CLAUDE.md's DL-170 premise that "12
//  production SPFs have a wavelength-dependent PdfNM" -- so
//  `PdfNM(hero)` and `PdfNM(companion)` are PROVABLY different
//  functions of the same direction.
//
//  THE MATERIAL.  Two overlapping, non-delta, cosine-power lobes
//  (reusing the DL-103 rows' own `kLobeAPower`/`kLobeBPower`,
//  `CosPowerPdf`, `SampleCosPower`, `FurnaceAxis` helpers above), but
//  the mixture weight ramps linearly with wavelength:
//
//      c_A(nm) = lerp( 0.05, 0.95, (nm-400)/300 )   clamped [0.05,0.95]
//      c_B(nm) = 1 - c_A(nm)
//
//  Lobe A is tagged `eRayDiffuse`, lobe B `eRayReflection` --
//  distinguishable by TYPE so `EvaluateKrayNM` can report each lobe's
//  own per-wavelength kray (`c_I(nm)`, direction-independent by
//  construction, matching DL-127's `kray_I == f_I cos/p_I` contract)
//  WITHOUT the historical aggregate/per-lobe DL-125 mismatch
//  contaminating this row's closed form. DL-125 is now closed; this
//  fixture's explicit override still isolates the MIS-partner test
//  from companion-fallback behavior. With `EvaluateKrayNM` supplying
//  the exact per-lobe companion
//  kray, the reweighted escape-side estimator is unbiased for
//  `f_nm(w) cos(w)` regardless of which mixture the shared DIRECTION
//  was drawn from -- a standard importance-sampling identity (summing
//  `E_hero[ kray_I(nm) / c_I(hero) ]` over the hero's OWN lobe-
//  selection probabilities telescopes to `sum_I c_I(nm) p_I(w)`, i.e.
//  `Pdf_nm(w)`, exactly) -- so the ONLY remaining source of bias is the
//  MIS WEIGHT applied to that estimator, which is precisely what this
//  row isolates.
//
//  THE ACHROMATIC CONTROL.  `HWSSMultiLobeMaterial(false)` collapses
//  `c_A`/`c_B` to the DL-103 rows' own constant 0.3/0.7 split -- same
//  machinery, no wavelength dependence, so `misBsdfPdfComp[w] ==
//  misBsdfPdfHW` trivially and the fix is a structural no-op on this
//  material.  It must read L_env on all four lanes both before and
//  after the fix, which is what proves the wavelength-dependent row
//  measures the hero/companion partner mismatch and not the harness,
//  `EvaluateKrayNM`, or the RR/throughput bookkeeping.
//
//////////////////////////////////////////////////////////////////////
static const Scalar kHWSSLambdaLo = 400.0;
static const Scalar kHWSSLambdaHi = 700.0;
static const Scalar kHWSSCAMin    = 0.05;
static const Scalar kHWSSCAMax    = 0.95;

//! The fixed, DETERMINISTIC wavelength bundle this row probes -- one
//! hero and three companions spanning the ramp above, chosen (not
//! randomly sampled) so the row measures specific known hero/companion
//! densities rather than averaging over an unknown spectrum.
static const Scalar kHWSSTestLambda[SampledWavelengths::N] = { 420.0, 480.0, 560.0, 660.0 };

//! Wavelength-dependent A-lobe mixture weight; `bWaveDep == false`
//! collapses to the DL-103 rows' own constant `kLobeAWeight` (0.3).
static Scalar HWSSLobeAWeight( const Scalar nm, const bool bWaveDep )
{
	if( !bWaveDep ) return kLobeAWeight;
	Scalar t = ( nm - kHWSSLambdaLo ) / ( kHWSSLambdaHi - kHWSSLambdaLo );
	t = r_max( Scalar( 0 ), r_min( Scalar( 1 ), t ) );
	return kHWSSCAMin + ( kHWSSCAMax - kHWSSCAMin ) * t;
}

//! The material's AGGREGATE density at wavelength `nm` -- the SAME
//! function `PdfNM` reports and `LightSampler`'s NEE arm evaluates.
static Scalar HWSSAggregatePdfAt( const RayIntersectionGeometric& ri,
	const Vector3& wo, const Scalar nm, const bool bWaveDep )
{
	const Scalar c = Vector3Ops::Dot( wo, FurnaceAxis( ri ) );
	const Scalar cA = HWSSLobeAWeight( nm, bWaveDep );
	const Scalar cB = 1.0 - cA;
	return cA * CosPowerPdf( c, kLobeAPower ) + cB * CosPowerPdf( c, kLobeBPower );
}

class HWSSMultiLobeSPF : public virtual ISPF, public virtual Reference
{
	const bool bWaveDep;

	void ScatterAt( const RayIntersectionGeometric& ri, ISampler& sampler,
		const Scalar nm, ScatteredRayContainer& rays ) const
	{
		const Vector3 axis = FurnaceAxis( ri );
		const Scalar cA = HWSSLobeAWeight( nm, bWaveDep );
		const Scalar cB = 1.0 - cA;

		{
			ScatteredRay s;
			s.type = ScatteredRay::eRayDiffuse;
			s.isDelta = false;
			const Scalar xi2U = sampler.Get1D();
			const Scalar xi2V = sampler.Get1D();
			s.ray.Set( ri.ptIntersection,
				SampleCosPower( axis, kLobeAPower, xi2U, xi2V ) );
			s.pdf = CosPowerPdf( Vector3Ops::Dot( s.ray.Dir(), axis ), kLobeAPower );
			s.kray = RISEPel( cA, cA, cA );
			s.krayNM = cA;
			rays.AddScatteredRay( s );
		}
		{
			ScatteredRay s;
			s.type = ScatteredRay::eRayReflection;
			s.isDelta = false;
			const Scalar xiU = sampler.Get1D();
			const Scalar xiV = sampler.Get1D();
			s.ray.Set( ri.ptIntersection,
				SampleCosPower( axis, kLobeBPower, xiU, xiV ) );
			s.pdf = CosPowerPdf( Vector3Ops::Dot( s.ray.Dir(), axis ), kLobeBPower );
			s.kray = RISEPel( cB, cB, cB );
			s.krayNM = cB;
			rays.AddScatteredRay( s );
		}
	}

protected:
	~HWSSMultiLobeSPF() override {}

public:
	explicit HWSSMultiLobeSPF( bool waveDep ) : bWaveDep( waveDep ) {}

	void Scatter( const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& rays, const IORStack& ) const override
	{
		// RGB Scatter is never exercised by this HWSS-only row; use a
		// mid-range wavelength so the interface stays well-defined.
		ScatterAt( ri, sampler, Scalar( 550 ), rays );
	}
	void ScatterNM( const RayIntersectionGeometric& ri, ISampler& sampler, Scalar nm,
		ScatteredRayContainer& rays, const IORStack& ) const override
	{
		ScatterAt( ri, sampler, nm, rays );
	}
	Scalar Pdf( const RayIntersectionGeometric& ri, const Vector3& wo,
		const IORStack& ) const override
	{
		return HWSSAggregatePdfAt( ri, wo, Scalar( 550 ), bWaveDep );
	}
	Scalar PdfNM( const RayIntersectionGeometric& ri, const Vector3& wo, Scalar nm,
		const IORStack& ) const override
	{
		return HWSSAggregatePdfAt( ri, wo, nm, bWaveDep );
	}
	Scalar EvaluateKrayNM( const RayIntersectionGeometric&, const Vector3&,
		ScatteredRay::ScatRayType rayType, Scalar nm, const IORStack& ) const override
	{
		if( rayType == ScatteredRay::eRayDiffuse ) return HWSSLobeAWeight( nm, bWaveDep );
		if( rayType == ScatteredRay::eRayReflection ) return 1.0 - HWSSLobeAWeight( nm, bWaveDep );
		return -1;
	}
};

class HWSSMultiLobeBRDF : public virtual IBSDF, public virtual Reference
{
	const bool bWaveDep;
protected:
	~HWSSMultiLobeBRDF() override {}
public:
	explicit HWSSMultiLobeBRDF( bool waveDep ) : bWaveDep( waveDep ) {}
	RISEPel value( const Vector3& wo, const RayIntersectionGeometric& ri ) const override
	{
		const Scalar c = Vector3Ops::Dot( wo, FurnaceAxis( ri ) );
		const Scalar f = c > 0 ? HWSSAggregatePdfAt( ri, wo, Scalar( 550 ), bWaveDep ) / c : Scalar( 0 );
		return RISEPel( f, f, f );
	}
	Scalar valueNM( const Vector3& wo, const RayIntersectionGeometric& ri, const Scalar nm ) const override
	{
		const Scalar c = Vector3Ops::Dot( wo, FurnaceAxis( ri ) );
		return c > 0 ? HWSSAggregatePdfAt( ri, wo, nm, bWaveDep ) / c : Scalar( 0 );
	}
};

class HWSSMultiLobeMaterial : public virtual IMaterial, public virtual Reference
{
	HWSSMultiLobeBRDF* pBRDF;
	HWSSMultiLobeSPF*  pSPF;
protected:
	~HWSSMultiLobeMaterial() override { safe_release( pBRDF ); safe_release( pSPF ); }
public:
	explicit HWSSMultiLobeMaterial( bool waveDep )
	{
		pBRDF = new HWSSMultiLobeBRDF( waveDep );
		GlobalLog()->PrintNew( pBRDF, __FILE__, __LINE__, "HWSS multi-lobe BRDF" );
		pSPF = new HWSSMultiLobeSPF( waveDep );
		GlobalLog()->PrintNew( pSPF, __FILE__, __LINE__, "HWSS multi-lobe SPF" );
	}
	IBSDF* GetBSDF() const override { return pBRDF; }
	ISPF* GetSPF() const override { return pSPF; }
	IEmitter* GetEmitter() const override { return 0; }
};

//////////////////////////////////////////////////////////////////////
// One furnace sample through the HWSS production entry point.
// Mirrors `IntegrateOneSample` above; the difference is the four-lane
// result and the fixed wavelength bundle (`kHWSSTestLambda`) -- the
// point is to probe SPECIFIC, known hero/companion wavelengths, not
// to average over a randomly-placed hero.
//////////////////////////////////////////////////////////////////////
static void IntegrateOneSampleHWSS(
	const Fixture& fx,
	const IMaterial& material,
	PathTracingIntegrator& integrator,
	StubObject& shadingObject,
	RuntimeContext& rc,
	ISampler& sampler,
	Scalar result[SampledWavelengths::N] )
{
	const RasterizerState rast{};

	RayIntersection hit( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
	hit.geometric.bHit = true;
	hit.geometric.range = 1;
	hit.geometric.ptIntersection = Point3( 0, 0, 0 );
	hit.geometric.vNormal = Vector3( 0, 0, 1 );
	hit.geometric.vGeomNormal = Vector3( 0, 0, 1 );
	hit.geometric.onb.CreateFromW( hit.geometric.vNormal );
	hit.pObject = &shadingObject;
	hit.pMaterial = &material;

	const IORStack stack( 1.0 );

	SampledWavelengths swl;
	for( unsigned int i = 0; i < SampledWavelengths::N; i++ ) {
		swl.lambda[i] = kHWSSTestLambda[i];
		swl.pdf[i] = 1.0;
		swl.terminated[i] = false;
	}

	integrator.IntegrateFromHitHWSS(
		rc, rast, hit, swl, *fx.pScene, *fx.pCaster, sampler,
		/*pRadianceMap*/ 0, /*startDepth*/ 0, stack,
		/*bsdfPdf_*/ 0, /*considerEmission_*/ true, /*importance_*/ 1,
		IRayCaster::RAY_STATE::eRayDiffuse,
		0, 0, 0, 0, 0, 0, result );
}

static void RunHWSSBatch(
	const Fixture& fx,
	const IMaterial& material,
	unsigned int nSamples,
	unsigned int seedBase,
	Scalar meanOut[SampledWavelengths::N] )
{
	PathTracingIntegrator* integrator =
		new PathTracingIntegrator( ManifoldSolverConfig(), StabilityConfig() );
	GlobalLog()->PrintNew( integrator, __FILE__, __LINE__, "HWSS integrator" );
	integrator->SetMaxPathDepth( 2 );

	StubObject* shadingObject = new StubObject();
	GlobalLog()->PrintNew( shadingObject, __FILE__, __LINE__, "HWSS shading object" );

	Scalar sum[SampledWavelengths::N] = { 0, 0, 0, 0 };
	for( unsigned int s = 0; s < nSamples; ++s ) {
		RandomNumberGenerator rng( seedBase + s );
		IndependentSampler sampler( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		Scalar result[SampledWavelengths::N];
		IntegrateOneSampleHWSS( fx, material, *integrator, *shadingObject, rc, sampler, result );
		for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
			sum[w] += result[w];
		}
	}

	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		meanOut[w] = sum[w] / nSamples;
	}

	integrator->release();
	shadingObject->release();
}

static void RunHWSSMultiLobeEnvRow()
{
	std::cout << "DL-170 HWSS env furnace: companion-lane env-NEE vs escape weight "
		"must partition to 1 at THAT companion's own wavelength" << std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "mlenvhwss" ), "HWSS multi-lobe env fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	const LightSampler* pLS = fx.pCaster->GetLightSampler();
	Check( pGlobal != 0 && pLS != 0,
		"HWSS multi-lobe env fixture has a radiance map and a LightSampler" );
	if( !pGlobal || !pLS ) return;
	const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
	Check( pES != 0 && pES->IsValid(),
		"HWSS multi-lobe env fixture has a valid EnvironmentSampler" );
	if( !pES || !pES->IsValid() ) return;

	// Target is the SPECTRAL radiance at each lane's OWN wavelength
	// (not a single RGB-derived number) -- correct regardless of the
	// JH-uplift curve's exact shape for this grey environment.
	const RasterizerState rast{};
	Scalar LenvNM[SampledWavelengths::N];
	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		LenvNM[w] = pGlobal->GetRadianceNM(
			Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast, kHWSSTestLambda[w] );
		Check( LenvNM[w] > 0, "HWSS multi-lobe env spectral radiance probe is positive" );
	}

	const unsigned int kN = 30000;
	static const char* laneNames[SampledWavelengths::N] =
		{ "hero (nm=420)", "companion 1 (nm=480)", "companion 2 (nm=560)", "companion 3 (nm=660)" };

	// ACHROMATIC CONTROL: no wavelength dependence at all.  Every
	// lane's own aggregate PdfNM is the SAME function of direction, so
	// the hero-broadcast bug is a structural no-op here -- this must
	// read its own L_env(nm) on all four lanes both before and after
	// the fix, proving the harness (and the EvaluateKrayNM
	// construction) is sound independent of DL-170.
	{
		HWSSMultiLobeMaterial* mat = new HWSSMultiLobeMaterial( false );
		GlobalLog()->PrintNew( mat, __FILE__, __LINE__, "HWSS achromatic control material" );
		Scalar mean[SampledWavelengths::N];
		RunHWSSBatch( fx, *mat, kN, 31000, mean );
		for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
			std::cout << "    (achromatic control) " << laneNames[w] << " " << mean[w]
				<< " , expected " << LenvNM[w] << std::endl;
			CheckRel( mean[w], LenvNM[w], 0.04,
				"(achromatic control) HWSS multi-lobe furnace, wavelength-independent "
				"mixture: every lane reads its own L_env(nm)" );
		}
		mat->release();
	}

	// ROW: wavelength-DEPENDENT mixture weights.  Hero must still read
	// L_env(hero) -- the fix never touches the hero's own weighting;
	// the companion lanes are the red-proof.
	{
		HWSSMultiLobeMaterial* mat = new HWSSMultiLobeMaterial( true );
		GlobalLog()->PrintNew( mat, __FILE__, __LINE__, "HWSS wavelength-dependent material" );
		Scalar mean[SampledWavelengths::N];
		RunHWSSBatch( fx, *mat, kN, 32000, mean );

		std::cout << "    (hero) " << mean[0] << " , expected " << LenvNM[0] << std::endl;
		CheckRel( mean[0], LenvNM[0], 0.04,
			"DL-170: HWSS hero lane reads L_env(hero) (the fix does not touch the hero)" );

		for( unsigned int w = 1; w < SampledWavelengths::N; w++ ) {
			std::cout << "    (" << laneNames[w] << ") " << mean[w]
				<< " , expected " << LenvNM[w] << std::endl;
			CheckRel( mean[w], LenvNM[w], 0.04,
				"DL-170: HWSS companion lane's env-NEE vs escape weight "
				"partition to 1 at the COMPANION's own wavelength" );
		}
		mat->release();
	}
}

static void RunMultiLobeRows()
{
	RealMultiLobePremise();
	RunMultiLobeEnvRow();
	RunMultiLobeAreaRow();
	RunHWSSMultiLobeEnvRow();
}

#ifdef RISE_ENABLE_OPENPGL

//! Used only by the DL-74 guiding rows below (the DL-103 rows have
//! their own, smaller emitter -- see `MultiLobeAreaLightScene`), so
//! these live under the guard: a build without OpenPGL would otherwise
//! warn about an unused function and two unused constants.
static const Scalar kInsideIOR = 1.5;

// Row (d): NO radiance map at all (so PT's env-escape arm is inert and
// the only MIS pair exercised is area-NEE against the emitter hit), one
// uniform-radiance emissive sphere centred on the shading point's
// normal axis.
static const Scalar kSphereRadius = 2.0;
static const Scalar kSphereDist   = 5.0;

static std::string AreaLightScene()
{
	std::ostringstream ss;
	ss <<
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n"
		"\n"
		"lambertian_luminaire_material\n{\n\tname emitter\n\texitance white\n"
		"\tscale 4.0\n\tmaterial none\n}\n"
		"\n"
		"sphere_geometry\n{\n\tname lightball\n\tradius " << kSphereRadius << "\n}\n"
		"\n"
		"standard_object\n{\n\tname light_object\n\tgeometry lightball\n"
		"\tmaterial emitter\n\tposition 0 0 " << kSphereDist << "\n}\n"
		"\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n"
		"\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 -3\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 40.0\n}\n"
		"\n";
	return ss.str();
}


//////////////////////////////////////////////////////////////////////
// A SKEWED trained guiding field at the shading point: incident
// radiance concentrated in a narrow cone about `axis`, so the learned
// guide density varies by orders of magnitude across the hemisphere.
// That spread is what turns a pdf disagreement between the two MIS
// sides into a large, unmistakable furnace error -- a near-uniform
// guide would make the two constructions numerically indistinguishable
// no matter how differently they were built.
//
// Every sample is deposited at the SAME position, so the field has a
// single spatial region and `InitDistribution`'s stochastic region
// lookup is deterministic (asserted below).
//////////////////////////////////////////////////////////////////////
static PathGuidingField* BuildSkewedField( const Point3& at, const Vector3& axis,
	// DL-67: the trained lobe's cosine power.  64 (every pre-DL-67 row)
	// concentrates the guide into ~0.1 sr, where it dominates the BSDF
	// density outright; the DL-67 rows also need a BROAD guide whose
	// density is COMPARABLE to the lobes' own over most of the
	// hemisphere, which is where a mis-built partition shows.
	const double lobePower = 64.0 )
{
	PathGuidingConfig config;
	config.enabled = true;
	PathGuidingField* guide = new PathGuidingField( config,
		Point3( at.x - 2, at.y - 2, at.z - 2 ), Point3( at.x + 2, at.y + 2, at.z + 2 ) );
	GlobalLog()->PrintNew( guide, __FILE__, __LINE__, "skewed guiding field" );

	guide->BeginTrainingIteration();
	const unsigned int kSamples = 16384;
	for( unsigned int i = 0; i < kSamples; ++i ) {
		const Scalar z = -1 + 2 * ( i + 0.5 ) / kSamples;
		const Scalar phi = i * 2.399963229728653;
		const Scalar r = std::sqrt( 1 - z * z );
		const Vector3 dir( r * std::cos( phi ), r * std::sin( phi ), z );
		// Sharply peaked "incident radiance": cos^64 about `axis`.
		const Scalar c = Vector3Ops::Dot( dir, axis );
		const Scalar lum = c > 0 ? std::pow( (double)c, lobePower ) : 0.0;
		if( lum <= 1e-9 ) {
			guide->AddZeroValueSample( at, dir );
		} else {
			guide->AddSample( at, dir, 1, 1 / ( 4 * PI ), lum, false );
		}
	}
	guide->EndTrainingIteration();
	return guide;
}

//////////////////////////////////////////////////////////////////////
// Drive the per-cell learned alpha (Mueller 2017 v2 sigmoid) to a
// chosen extreme through the SAME public Adam entry point production
// uses.  `guidePdf < bsdfPdf` gives a positive gradient, which the
// Adam step subtracts from theta -> alpha falls; Adam's normalisation
// makes each step approximately `learningRate` in theta, and theta is
// clamped to [-8, 8] (alpha in ~[3.4e-4, 0.9997]).
//////////////////////////////////////////////////////////////////////
static void DriveCellAlphaDown( PathGuidingField& field, uint32_t cellId )
{
	for( unsigned int i = 0; i < 400; ++i ) {
		field.UpdateCellAlpha( cellId, /*bsdfPdf*/ 10.0, /*guidePdf*/ 1.0,
			/*f*/ 1.0, /*combinedPdf*/ 1.0, /*learningRate*/ 0.1 );
	}
}

//! DL-67 round 3: the opposite extreme -- `guidePdf > bsdfPdf` drives the
//! sigmoid to its CEILING (~0.9997), so `pathguiding_alpha * 2 * sigma`
//! exceeds 1 for any `pathguiding_alpha` above ~0.5002.
static void DriveCellAlphaUp( PathGuidingField& field, uint32_t cellId )
{
	for( unsigned int i = 0; i < 400; ++i ) {
		field.UpdateCellAlpha( cellId, /*bsdfPdf*/ 1.0, /*guidePdf*/ 10.0,
			/*f*/ 1.0, /*combinedPdf*/ 1.0, /*learningRate*/ 0.1 );
	}
}

//////////////////////////////////////////////////////////////////////
// One measurement batch.
//////////////////////////////////////////////////////////////////////
struct RowConfig
{
	const char*			name;
	bool				learnedAlpha;
	bool				skewCellAlpha;		///< drive the per-cell sigmoid to its floor
	bool				glossyLobe;			///< tag the lobe eRayReflection
	GuidingSamplingType	samplingType;
	Scalar				alpha;				///< 0 disables guiding entirely (reference row)
};

static Scalar RunBatch(
	const Fixture& fx,
	const IMaterial& material,
	PathGuidingField* guide,
	const RowConfig& cfg,
	unsigned int nSamples,
	unsigned int seedBase,
	// DL-74 P2 (round-3 review): when non-null, the walk starts INSIDE a
	// dielectric -- this object is pushed onto the entry IORStack with
	// ior 1.5, so `stack.top()` is 1.5 rather than the ambient 1.0.  The
	// NEE arms' historical `IORStack(1.0)` sentinel therefore evaluates
	// the material's aggregate pdf under a DIFFERENT stack than the
	// escape side's `PTEvalPdfAtSurface(..., iorStack)` does.
	const IObject* pEnclosing = 0,
	// DL-67: incoming ray direction and shading normal (see
	// IntegrateOneSample).
	const Vector3& inDir = Vector3( 0, 0, -1 ),
	const Vector3& shadingN = Vector3( 0, 0, 1 ) )
{
	PathTracingIntegrator* integrator =
		new PathTracingIntegrator( ManifoldSolverConfig(), StabilityConfig() );
	GlobalLog()->PrintNew( integrator, __FILE__, __LINE__, "integrator" );
	// One scattering event is all the geometry permits (the env rows have
	// no objects at all; the area row's only object is a luminaire with
	// `material none`, hence no SPF to continue through), so this cap is
	// belt-and-braces -- the control rows' exact closed-form agreement is
	// what actually proves no second bounce contributes.
	integrator->SetMaxPathDepth( 2 );

	StubObject* shadingObject = new StubObject();
	GlobalLog()->PrintNew( shadingObject, __FILE__, __LINE__, "shading object" );

	Scalar sum = 0;

	for( unsigned int s = 0; s < nSamples; ++s ) {
		RandomNumberGenerator rng( seedBase + s );
		IndependentSampler sampler( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		if( cfg.alpha > 0 ) {
			rc.pGuidingField = guide;
			rc.guidingAlpha = cfg.alpha;
			rc.guidingLearnedAlpha = cfg.learnedAlpha;
			rc.maxGuidingDepth = 4;
			rc.guidingSamplingType = cfg.samplingType;
			rc.guidingRISCandidates = 2;
		}

		sum += IntegrateOneSample( fx, material, *integrator, *shadingObject,
			rc, sampler, pEnclosing, inDir, shadingN );
	}

	integrator->release();
	shadingObject->release();

	return sum / nSamples;
}

//////////////////////////////////////////////////////////////////////
// Environment rows (a), (b), (c), (e).
//////////////////////////////////////////////////////////////////////
static void RunEnvRows()
{
	std::cout << "DL-74 env furnace: one env-NEE + one guided escape must partition to 1"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "env" ), "env fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	Check( pGlobal != 0, "env fixture has a global radiance map" );
	const LightSampler* pLS = fx.pCaster->GetLightSampler();
	Check( pLS != 0, "env fixture has a LightSampler" );
	if( !pGlobal || !pLS ) return;
	const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
	Check( pES != 0 && pES->IsValid(), "env fixture has a valid EnvironmentSampler" );
	if( !pES || !pES->IsValid() ) return;

	// The furnace target is the map's OWN radiance, read back through the
	// same interface the integrator reads (never an assumed formula).
	const RasterizerState rast{};
	const Ray probe( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );
	const Scalar Lenv = ColorMath::MaxValue( pGlobal->GetRadiance( probe, rast ) );
	Check( Lenv > 0, "env radiance probe is positive" );
	if( Lenv <= 0 ) return;

	UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "white" );
	LambertianMaterial* diffuseMat = new LambertianMaterial( *whiteP );
	GlobalLog()->PrintNew( diffuseMat, __FILE__, __LINE__, "diffuse furnace material" );
	RetypedLambertianMaterial* glossyMat =
		new RetypedLambertianMaterial( *whiteP, ScatteredRay::eRayReflection );
	GlobalLog()->PrintNew( glossyMat, __FILE__, __LINE__, "glossy-tagged furnace material" );

	PathGuidingField* guide = BuildSkewedField(
		Point3( 0, 0, 0 ), Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) ) );
	Check( guide->IsTrained(), "skewed guiding field is trained" );

	// One spatial region -> the stochastic region lookup is deterministic,
	// so the cell whose learned alpha row (b) drives is the cell the
	// integrator resolves.
	uint32_t cellId = 0;
	{
		GuidingDistributionHandle h0, h1;
		const bool ok0 = guide->InitDistribution( h0, Point3( 0, 0, 0 ), 0.05 );
		const bool ok1 = guide->InitDistribution( h1, Point3( 0, 0, 0 ), 0.95 );
		Check( ok0 && ok1, "guiding distribution initialises at the shading point" );
		cellId = guide->GetCellId( h0 );
		Check( ok0 && ok1 && cellId == guide->GetCellId( h1 ),
			"the field resolves ONE spatial region at the shading point" );
	}

	const unsigned int kN = 30000;

	// Reference row: guiding fully off (alpha 0).  Proves the harness
	// itself -- geometry, albedo, env sampler, NEE/BSDF MIS pair --
	// reproduces the closed form before any guiding is involved.
	{
		RowConfig cfg{ "reference (no guiding)", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 1000 );
		CheckRel( m, Lenv, 0.03,
			"reference: unguided white furnace under a constant env reads L_env" );
	}

	// Row (a) CONTROL: fixed alpha + diffuse lobe + one-sample MIS is the
	// one configuration whose two pdf constructions already agreed.
	{
		RowConfig cfg{ "(a)", false, false, false, eGuidingOneSampleMIS, 0.9 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 2000 );
		CheckRel( m, Lenv, 0.03,
			"(a) CONTROL guidingLearnedAlpha=false + diffuse lobe: furnace reads L_env" );
	}

	// Row (b): learned per-cell alpha (the DEFAULT) driven to its floor,
	// so the escape side's effective alpha and the NEE side's base alpha
	// are maximally far apart.
	{
		DriveCellAlphaDown( *guide, cellId );
		GuidingDistributionHandle h;
		guide->InitDistribution( h, Point3( 0, 0, 0 ), 0.5 );
		const Scalar cellAlpha = guide->GetCellAlpha( h );
		std::cout << "    row (b) learned cell alpha driven to " << cellAlpha << std::endl;
		Check( cellAlpha < 0.1,
			"(b) the learned per-cell alpha really is far from its 0.5 neutral value" );

		RowConfig cfg{ "(b)", true, true, false, eGuidingOneSampleMIS, 0.9 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 3000 );
		CheckRel( m, Lenv, 0.03,
			"(b) guidingLearnedAlpha=true (default) + diffuse lobe: furnace reads L_env" );
	}

	// Row (c): the lobe is tagged eRayReflection -- GuidingEffectiveAlpha
	// halves alpha for it and PART 3's ApplyCosineProduct gate skips it,
	// while the NEE side does neither.  Run with the LEARNED alpha back at
	// its neutral setting (learnedAlpha=false) so this row isolates the
	// lobe-type asymmetry from row (b)'s alpha asymmetry.  (DL-67 round 2
	// removed `GuidingEffectiveAlpha`'s per-lobe halving: the guide now
	// fires with one vertex-level probability whatever the lobe's type,
	// so this row is a consistency pin for the eRayReflection tag.)
	{
		RowConfig cfg{ "(c)", false, false, true, eGuidingOneSampleMIS, 0.9 };
		const Scalar m = RunBatch( fx, *glossyMat, guide, cfg, kN, 4000 );
		CheckRel( m, Lenv, 0.03,
			"(c) eRayReflection lobe (half alpha + no cosine product on the escape side): "
			"furnace reads L_env" );
	}

	// Row (e): RIS-mode guiding.  The escape side's effective pdf is the
	// RIS-normalised one; the nominal MIS pdf does not depend on the
	// sampling mode, so the same partition must hold.
	{
		RowConfig cfg{ "(e)", false, false, false, eGuidingRIS, 0.9 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 5000 );
		CheckRel( m, Lenv, 0.03,
			"(e) RIS-mode guiding: furnace reads L_env" );
	}

	guide->release();
	glossyMat->release();
	diffuseMat->release();
	whiteP->release();
}

//////////////////////////////////////////////////////////////////////
// Row (d): area light -- LightSampler's area-NEE arm against
// PathTracingIntegrator's emitter-HIT weight.
//////////////////////////////////////////////////////////////////////
static void RunAreaLightRow()
{
	std::cout << "DL-74 area-light furnace: one area-NEE + one guided emitter hit must partition to 1"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( AreaLightScene(), "area" ), "area fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;
	Check( fx.pScene->GetGlobalRadianceMap() == 0,
		"area fixture has NO env map (so only the area-light MIS pair is exercised)" );

	// Read the emitter's actual radiance back through the live scene
	// rather than re-deriving exitance/PI/scale conventions.
	const RasterizerState rast{};
	Scalar Le = 0;
	{
		RayIntersection probe( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast );
		fx.pScene->GetObjects()->IntersectRay( probe, true, true, false );
		Check( probe.geometric.bHit && probe.pMaterial != 0,
			"area fixture: the emissive sphere is hit straight up the normal axis" );
		if( !probe.geometric.bHit || !probe.pMaterial ) return;
		IEmitter* pEm = probe.pMaterial->GetEmitter();
		Check( pEm != 0, "area fixture: the sphere carries an emitter" );
		if( !pEm ) return;
		Le = ColorMath::MaxValue( pEm->emittedRadiance(
			probe.geometric, -probe.geometric.ray.Dir(), probe.geometric.vNormal ) );
		Check( Le > 0, "area fixture: emitted radiance probe is positive" );
		if( Le <= 0 ) return;
	}

	// Closed form for a uniform-radiance sphere centred on the normal
	// axis, fully above the horizon:
	//   E = L_e * PI * sin^2(theta_max),  sin(theta_max) = R / d
	//   L_out = albedo * E / PI = L_e * R^2 / d^2      (albedo == 1)
	const Scalar expected = Le * ( kSphereRadius * kSphereRadius ) /
		( kSphereDist * kSphereDist );

	UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "white" );
	LambertianMaterial* diffuseMat = new LambertianMaterial( *whiteP );
	GlobalLog()->PrintNew( diffuseMat, __FILE__, __LINE__, "diffuse furnace material" );

	// Skew the guide AWAY from the light so the guided proposal and the
	// light-sampling proposal disagree strongly -- the regime where a
	// mismatched MIS pair does the most damage.
	PathGuidingField* guide = BuildSkewedField(
		Point3( 0, 0, 0 ), Vector3Ops::Normalize( Vector3( 0.9, 0.0, 0.44 ) ) );
	Check( guide->IsTrained(), "area row: skewed guiding field is trained" );

	const unsigned int kN = 40000;

	{
		RowConfig cfg{ "area reference", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 6000 );
		CheckRel( m, expected, 0.04,
			"area reference: unguided white furnace under a spherical emitter reads L_e*R^2/d^2" );
	}

	{
		RowConfig cfg{ "(d)", true, false, false, eGuidingOneSampleMIS, 0.9 };
		const Scalar m = RunBatch( fx, *diffuseMat, guide, cfg, kN, 7000 );
		CheckRel( m, expected, 0.04,
			"(d) AREA-light NEE vs the guided emitter-hit weight: furnace reads L_e*R^2/d^2" );
	}

	guide->release();
	diffuseMat->release();
	whiteP->release();
}

//////////////////////////////////////////////////////////////////////
// PREMISE for row (f): production materials really do read the IOR
// stack inside `Pdf()`, so the `IORStack(1.0)` sentinel the NEE arms
// historically used is not equivalent to the live stack the escape
// side uses.  Deterministic -- no sampling, no render.
//////////////////////////////////////////////////////////////////////
static void RealMaterialStackPremise()
{
	std::cout << "DL-74 P2 premise: a production material's aggregate Pdf reads the IOR stack"
		<< std::endl;

	const RasterizerState rast{};
	StubObject* enclosing = new StubObject();
	GlobalLog()->PrintNew( enclosing, __FILE__, __LINE__, "enclosing object" );

	RayIntersectionGeometric ri( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
	ri.bHit = true;
	ri.range = 1;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( ri.vNormal );

	IORStack ambient( 1.0 );
	IORStack inside( 1.0 );
	inside.SetCurrentObject( enclosing );
	inside.push( kInsideIOR );

	const Vector3 wo = Vector3Ops::Normalize( Vector3( 0.3, 0.2, 0.93 ) );

	// PolishedSPF: ior_stack.top() feeds the Fresnel Rs that weights the
	// specular-vs-diffuse lobe mixture its Pdf returns.
	{
		UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		UniformScalarPainter* tau = new UniformScalarPainter( 1.0 );
		UniformScalarPainter* nt = new UniformScalarPainter( 1.6 );
		UniformScalarPainter* s = new UniformScalarPainter( 50000.0 );
		PolishedSPF* spf = new PolishedSPF( *rd, *tau, *nt, *s, false );
		GlobalLog()->PrintNew( spf, __FILE__, __LINE__, "polished spf" );

		const Scalar pAmbient = spf->Pdf( ri, wo, ambient );
		const Scalar pInside  = spf->Pdf( ri, wo, inside );
		std::cout << "    PolishedSPF::Pdf  stack-top 1.0 -> " << pAmbient
			<< " ,  stack-top " << kInsideIOR << " -> " << pInside << std::endl;
		Check( std::fabs( (double)pAmbient - (double)pInside ) > 1e-6,
			"premise: PolishedSPF::Pdf differs between the defaultIOR sentinel and the live stack" );

		spf->release();
		s->release();
		nt->release();
		tau->release();
		rd->release();
	}

	// TranslucentSPF: `!ior_stack.containsCurrent()` selects whether the
	// entry (front-face) formula or DL-45's exit re-emission formula
	// runs.
	//
	// DL-112 (2026-09-17) CHANGED WHAT THAT SELECTION LOOKS LIKE, and the
	// probe below was retargeted to match.  This block used to compare the
	// two formulas' VALUES at an ENTRY-shaped hit with a tilted shading
	// normal, where they differed by the exit branch's extra `pValid`
	// division.  DL-112 gave the ENTRY front lobe the same normalized
	// clipped-cosine construction DL-45 gave the exit lobe, so at a
	// genuine entry hit on a geometry that does not flip its normals
	// (`geomN == geomNRaw`) the two branches are now the IDENTICAL
	// function of `wo` -- same oriented axis, same valid fraction -- and
	// no value-difference probe exists there at all.  That coincidence is
	// pinned below rather than worked around, because it is the thing
	// DL-112 asserts.
	//
	// The stack still selects between two genuinely different functions:
	// the entry lobe clips to the RAY-ANCHORED `geomN` (the side the
	// incoming ray came from) while the exit lobe clips to the UNFLIPPED
	// `geomNRaw` (the object's own outward direction), and on an
	// EXIT-SHAPED hit -- an interior ray travelling outward, which is
	// exactly when `containsCurrent()` is true in production -- those two
	// references are OPPOSITE and the two branches have DISJOINT support.
	// So the premise now reads in its strongest form: evaluating a
	// translucent NEE arm against the `IORStack(1.0)` sentinel instead of
	// the live stack does not merely shift the density, it returns ZERO
	// where the truth is positive.
	{
		// (a) Entry-shaped hit: the two branches now COINCIDE (DL-112).
		RayIntersectionGeometric tilted( ri );
		tilted.vNormal = Vector3Ops::Normalize( Vector3( 0.0, 0.6, 0.8 ) );
		tilted.onb.CreateFromW( tilted.vNormal );
		// `band` clears the shared horizon gate (positive z).  A direction
		// with negative z is geometrically below the surface and both
		// branches correctly report zero density for it, which an earlier
		// revision of this premise misread as "the two formulas coincide";
		// the coincidence asserted here is at a POSITIVE density.
		const Vector3 band = Vector3Ops::Normalize( Vector3( 0.0, 0.92, 0.02 ) );

		UniformColorPainter* rf = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		UniformColorPainter* tr = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		UniformScalarPainter* ext = new UniformScalarPainter( 1.0 );
		UniformScalarPainter* nn = new UniformScalarPainter( 10.0 );
		UniformScalarPainter* sc = new UniformScalarPainter( 0.5 );
		TranslucentSPF* spf = new TranslucentSPF( *rf, *tr, *ext, *nn, *sc );
		GlobalLog()->PrintNew( spf, __FILE__, __LINE__, "translucent spf" );

		// `containsCurrent()` is what the SPF reads, so the stack has to
		// name the SHADING object as current in both probes; only its
		// membership differs.
		IORStack outsideT( 1.0 );
		outsideT.SetCurrentObject( enclosing );
		IORStack insideT( 1.0 );
		insideT.SetCurrentObject( enclosing );
		insideT.push( kInsideIOR );

		const Scalar pOut = spf->Pdf( tilted, band, outsideT );
		const Scalar pIn  = spf->Pdf( tilted, band, insideT );
		std::cout << "    TranslucentSPF::Pdf (entry-shaped hit)  not-in-stack -> " << pOut
			<< " ,  in-stack -> " << pIn << std::endl;
		Check( pOut > 1e-6,
			"premise: the entry-shaped probe must carry positive density (else the "
			"coincidence below is the trivial both-zero one)" );
		Check( std::fabs( (double)pOut - (double)pIn ) <= 1e-9,
			"DL-112: at an entry-shaped hit on a non-flipping geometry the entry and "
			"exit branches are the same normalized clipped-cosine function" );

		// (b0) THE LEAVING-SHAPED RECORD, RESTORED (DL-157 review round 1).
		//
		// This probe was DELETED by DL-157's first round on the claim that
		// a leaving ray paired with a not-inside stack is
		// self-contradictory and "no real walk produces" it.  THAT CLAIM
		// IS FALSE, and the review that found it also found the bug it was
		// hiding: a camera ray striking the BACK FACE FIRST of an open
		// double-sided sheet has exactly that pair, and both halves are
		// true -- the walk never entered anything, and it really did hit
		// the back face.  `clippedplane_geometry`'s `doublesided` defaults
		// to TRUE.  So the record is restored, and with it the premise in
		// the form the deletion removed.
		//
		// What the premise reads here now: the two branches put a COSINE
		// lobe and a PHONG lobe on opposite sides of the surface, and the
		// stack decides WHICH -- entry puts the Phong transmission
		// outward, exit puts the cosine exit lobe outward.  So at an
		// outward `band` the sentinel and the live stack do not merely
		// scale one density, they evaluate two different lobe SHAPES.
		{
			RayIntersectionGeometric leaving( Ray( Point3( 0, 0, -1 ), Vector3( 0, 0, 1 ) ), rast );
			leaving.bHit = true;
			leaving.range = 1;
			leaving.ptIntersection = Point3( 0, 0, 0 );
			leaving.vNormal = Vector3Ops::Normalize( Vector3( 0.0, 0.6, 0.8 ) );
			leaving.onb.CreateFromW( leaving.vNormal );
			leaving.vGeomNormal = Vector3( 0, 0, 1 );

			UniformColorPainter* rfL = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
			UniformColorPainter* trL = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
			UniformScalarPainter* extL = new UniformScalarPainter( 1.0 );
			UniformScalarPainter* nnL = new UniformScalarPainter( 10.0 );
			UniformScalarPainter* scL = new UniformScalarPainter( 0.5 );
			TranslucentSPF* spfL = new TranslucentSPF( *rfL, *trL, *extL, *nnL, *scL );
			GlobalLog()->PrintNew( spfL, __FILE__, __LINE__, "translucent spf (leaving record)" );

			IORStack outL( 1.0 );
			outL.SetCurrentObject( enclosing );
			IORStack inL( 1.0 );
			inL.SetCurrentObject( enclosing );
			inL.push( kInsideIOR );

			const Vector3 bandOut = Vector3Ops::Normalize( Vector3( 0.0, 0.92, 0.02 ) );
			const Scalar lOut = spfL->Pdf( leaving, bandOut, outL );
			const Scalar lIn  = spfL->Pdf( leaving, bandOut, inL );
			std::cout << "    TranslucentSPF::Pdf (leaving-shaped record)  not-in-stack -> " << lOut
				<< " ,  in-stack -> " << lIn << std::endl;
			Check( lOut > 1e-6 && lIn > 1e-6,
				"premise: both branches carry positive density at the leaving record's outward band "
				"(else the difference below is the trivial one)" );
			Check( std::fabs( (double)lOut - (double)lIn ) > 1e-6,
				"premise: at a leaving-shaped record the sentinel and the live stack evaluate "
				"DIFFERENT lobes (Phong transmission vs cosine exit)" );

			spfL->release(); scL->release(); nnL->release(); extL->release();
			trL->release(); rfL->release();
		}

		// (b) THE PREMISE IN ITS STRONGEST FORM, added by DL-157 round 1.
		//
		//
		// A rig whose ENTRY side has
		// NO front-reflection lobe at all (`ref == 0`, an authored
		// lampshade-style pure transmitter).  The entry side then has
		// density only BELOW the geometric horizon while the exit side
		// keeps its outward diffuse exit lobe, so the `IORStack(1.0)`
		// sentinel really does return ZERO where the live stack is
		// positive -- the strongest form of the premise, on an ordinary
		// entry-shaped hit.
		UniformColorPainter* rf0 = new UniformColorPainter( RISEPel( 0.0, 0.0, 0.0 ) );
		TranslucentSPF* spf0 = new TranslucentSPF( *rf0, *tr, *ext, *nn, *sc );
		GlobalLog()->PrintNew( spf0, __FILE__, __LINE__, "translucent spf (no front lobe)" );

		const Scalar qOut = spf0->Pdf( tilted, band, outsideT );
		const Scalar qIn  = spf0->Pdf( tilted, band, insideT );
		std::cout << "    TranslucentSPF::Pdf (ref=0, outward band)  not-in-stack -> " << qOut
			<< " ,  in-stack -> " << qIn << std::endl;
		Check( std::fabs( (double)qOut - (double)qIn ) > 1e-6,
			"premise: TranslucentSPF::Pdf differs between the defaultIOR sentinel and the live stack" );
		Check( qIn > 1e-6 && qOut == 0.0,
			"premise: the sentinel stack returns ZERO where the live stack is positive" );

		// And the ordinary (both-lobes-present) rig still differs between
		// the two stacks whenever the entry side's reflection/transmission
		// split and the exit side's `(1-s)/s` split disagree -- which is
		// the general case; they coincide in (a) only because that rig has
		// `ref == tau` AND `scattering == 0.5`.
		UniformScalarPainter* sc2 = new UniformScalarPainter( 0.2 );
		TranslucentSPF* spf2 = new TranslucentSPF( *rf, *tr, *ext, *nn, *sc2 );
		GlobalLog()->PrintNew( spf2, __FILE__, __LINE__, "translucent spf (asymmetric split)" );
		const Scalar rOut = spf2->Pdf( tilted, band, outsideT );
		const Scalar rIn  = spf2->Pdf( tilted, band, insideT );
		std::cout << "    TranslucentSPF::Pdf (scattering 0.2)       not-in-stack -> " << rOut
			<< " ,  in-stack -> " << rIn << std::endl;
		Check( rOut > 1e-6 && rIn > 1e-6 &&
			std::fabs( (double)rOut - (double)rIn ) > 1e-6,
			"premise: the two branches' SELECTION shares differ, so the sentinel shifts "
			"the density even where both are positive" );

		spf2->release();
		sc2->release();
		spf0->release();
		rf0->release();
		spf->release();
		sc->release();
		nn->release();
		ext->release();
		tr->release();
		rf->release();
	}

	enclosing->release();
}

//////////////////////////////////////////////////////////////////////
// Row (f): the vertex is INSIDE a dielectric (entry IOR stack top
// 1.5) and the material's aggregate pdf reads the stack.  The escape
// side evaluates that pdf against the live stack; the NEE arms
// evaluated it against `IORStack(1.0)`.  Same white furnace, same
// closed form.
//////////////////////////////////////////////////////////////////////
static void RunIorStackRow()
{
	std::cout << "DL-74 P2: the two sides must evaluate p_aggregate under the SAME IOR stack"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "iorstack" ), "ior-stack fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	const LightSampler* pLS = fx.pCaster->GetLightSampler();
	Check( pGlobal != 0 && pLS != 0, "ior-stack fixture has a radiance map and a LightSampler" );
	if( !pGlobal || !pLS ) return;
	const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
	Check( pES != 0 && pES->IsValid(), "ior-stack fixture has a valid EnvironmentSampler" );
	if( !pES || !pES->IsValid() ) return;

	const RasterizerState rast{};
	const Ray probe( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );
	const Scalar Lenv = ColorMath::MaxValue( pGlobal->GetRadiance( probe, rast ) );
	if( Lenv <= 0 ) { Check( false, "ior-stack fixture env radiance is positive" ); return; }

	UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "white" );
	StackAwareLambertianMaterial* stackMat = new StackAwareLambertianMaterial( *whiteP );
	GlobalLog()->PrintNew( stackMat, __FILE__, __LINE__, "stack-aware furnace material" );
	StubObject* enclosing = new StubObject();
	GlobalLog()->PrintNew( enclosing, __FILE__, __LINE__, "enclosing dielectric" );

	PathGuidingField* guide = BuildSkewedField(
		Point3( 0, 0, 0 ), Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) ) );
	Check( guide->IsTrained(), "(f) skewed guiding field is trained" );

	const unsigned int kN = 40000;

	// Control: the SAME material and the SAME entry stack with guiding
	// OFF.  The blend never runs, so nothing in this row's fix is
	// engaged -- it proves the tilted-lobe SPF itself is an unbiased
	// albedo-1 estimator and the closed form is reachable.
	{
		RowConfig cfg{ "(f) control", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 8000, enclosing );
		CheckRel( m, Lenv, 0.03,
			"(f) CONTROL stack-aware material inside a dielectric, guiding OFF: furnace reads L_env" );
	}

	{
		RowConfig cfg{ "(f)", false, false, false, eGuidingOneSampleMIS, 0.5 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 9000, enclosing );
		CheckRel( m, Lenv, 0.03,
			"(f) stack-aware material inside a dielectric, guiding ON: furnace reads L_env" );
	}

	guide->release();
	enclosing->release();
	stackMat->release();
	whiteP->release();
}

//////////////////////////////////////////////////////////////////////
// Rows (h) and (i): the ZERO-AGGREGATE-PDF WEDGE (DL-74 P2-2).
//
// THE REGION.  `StackAwareSPF`'s inside-the-dielectric lobe samples
// uniformly over the hemisphere about a TILTED axis
// `a = normalize(N + (0,1,0))` (45 degrees off `N`), and its `Pdf`
// returns exactly 0 outside that hemisphere.  The BRDF, though, is the
// albedo-1 Lambertian over the WHOLE upper hemisphere.  So the lune
//
//     W = { w : dot(w,N) > 0  and  dot(w,a) <= 0 }
//
// is a set of directions that
//   * carry a NONZERO BSDF value and pass every horizon gate, so NEE
//     samples them and takes their contribution, and
//   * have `p_aggregate(w) == 0`, so the material's OWN sampler never
//     proposes them -- but the GUIDE does, and the guided mixture
//     `alpha*guide + (1-alpha)*p_agg` therefore has positive density
//     there and the continuation really is traced into W.
//
// WHAT WAS BROKEN.  Both MIS sides treated `p_aggregate == 0` as "the
// BSDF-sampling technique never generates this direction, so NEE takes
// the whole sample": `PTGuidingMisPdf::Eval` returned 0 unchanged, and
// the four `LightSampler` NEE arms ran the blend INSIDE their
// `pdf > 0` gate so the hook was not even consulted.  For every
// direction in W that gave `w_nee = 1` AND `w_bsdf = 1` -- the two
// halves of one partition both claiming the whole sample -- so W's
// energy was counted TWICE.
//
// WHY TWO ROWS.  The two MIS pairs are independent code: row (h) is
// env-NEE against the env ESCAPE weight, row (i) is area-NEE against
// the EMITTER-HIT weight, and each has its own `p_bsdf > 0` gate.
// (The NM twins of both arms take the identical edit; no NM driver
// exists in this harness.)
//
// THE CLOSED FORMS, and why W does not disturb them.  MIS is unbiased
// for ANY weights that partition to one, over any sampling densities
// that cover their own integrand -- which both do here (the env
// sampler covers the sphere; the mixture covers W through its guide
// term).  So row (h) is still the albedo-1 white furnace `L_env`, and
// row (i) is still the spherical-emitter form factor below.
//
// THE PREDICTED PRE-FIX ERROR is the wedge integral counted a second
// time.  Both estimators are unbiased for their own weighted integral,
// so the pre-fix mean is
//
//     INTEGRAL_upper f L  +  INTEGRAL_W f L
//
// and the excess is W's COSINE-WEIGHTED share of the upper hemisphere.
// For a hemisphere clipped by a plane tilted by `phi` that share is
// `(1 - cos(phi)) / 2` (the complement of Malley's-method disk
// projection, the same closed form `TranslucentSPF::ExitValidFraction`
// uses), so at `phi = 45 deg`:
//
//     row (h):  (1 - cos(45 deg)) / 2 = 14.6 %  of L_env
//     row (i):  100 %  -- the emitter lies ENTIRELY inside W, so the
//               whole of its contribution is the doubled part
//
// MEASURED on the pre-fix library (commit 0860f78f): row (i) reads
// +100.354 %, dead on its closed form.  Row (h) reads +10.57 % at this
// row's 160k samples and +12.23 % at 640k -- an under-converged
// estimate of the ~13.7 % the guided branch's `combinedPdf > NEARZERO`
// gate leaves reachable (14.6 % is the untruncated closed form; review
// round 5 measured 0.1369 by quadrature), because the guide is a narrow cos^64 lobe
// sitting INSIDE a 45-degree-wide lune, so the pre-fix escape side's
// own estimate of `INTEGRAL_W f L` is heavy-tailed.  The assertions
// below are against the CLOSED FORMS, never against those figures.
//
//////////////////////////////////////////////////////////////////////

//! A direction inside the wedge: above the surface horizon
//! (`dot(.,+Z) > 0`) and below the tilted sampling hemisphere
//! (`dot(., a) < 0`).  30 degrees of elevation puts it 15 degrees clear
//! of the wedge's own boundary, which is what lets row (i)'s emitter fit
//! ENTIRELY inside W.
static Vector3 WedgeDirection()
{
	return Vector3Ops::Normalize( Vector3( 0.0, -0.8660254, 0.5 ) );
}

//! Deterministic premise for both rows: the wedge really is the region
//! the comment claims -- nonzero BRDF support, zero aggregate pdf, and
//! positive guide density.  No sampling, no render.
static void WedgePremise( const IMaterial& stackMat, PathGuidingField& guide,
	const IObject* enclosing )
{
	const RasterizerState rast{};
	RayIntersectionGeometric ri( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
	ri.bHit = true;
	ri.range = 1;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( ri.vNormal );

	IORStack inside( 1.0 );
	inside.SetCurrentObject( enclosing );
	inside.push( kInsideIOR );

	const Vector3 w = WedgeDirection();
	Check( Vector3Ops::Dot( w, ri.vNormal ) > 0,
		"wedge premise: the probe direction is ABOVE the surface horizon" );

	const ISPF* pSPF = stackMat.GetSPF();
	Check( pSPF != 0, "wedge premise: the stack-aware material has an SPF" );
	if( !pSPF ) return;

	const Scalar pWedge = pSPF->Pdf( ri, w, inside );
	// Control: the tilted axis itself, which the same lobe DOES sample.
	const Vector3 axis = Vector3Ops::Normalize(
		Vector3( 0, 0, 1 ) + Vector3( 0, kStackAwareTilt, 0 ) );
	const Scalar pAxis = pSPF->Pdf( ri, axis, inside );
	std::cout << "    wedge premise: p_aggregate(wedge) = " << pWedge
		<< " , p_aggregate(tilted axis) = " << pAxis << std::endl;
	Check( pWedge == 0, "wedge premise: the material's aggregate pdf is EXACTLY zero in the wedge" );
	Check( pAxis > 0, "wedge premise: the same lobe has positive pdf on its own axis" );

	GuidingDistributionHandle h;
	const bool ok = guide.InitDistribution( h, Point3( 0, 0, 0 ), 0.5 );
	Check( ok, "wedge premise: the guiding distribution initialises at the shading point" );
	if( ok ) {
		const Scalar g = guide.Pdf( h, w );
		std::cout << "    wedge premise: guide pdf in the wedge = " << g << std::endl;
		Check( g > 0,
			"wedge premise: the GUIDE reaches the wedge, so the mixture density there is positive" );
	}
}

// Row (h): env-NEE against the env escape, guide aimed INTO the wedge.
static void RunZeroAggregateEnvRow()
{
	std::cout << "DL-74 P2-2: a zero AGGREGATE pdf is not a zero MIXTURE pdf (env arm)"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "wedgeenv" ), "wedge-env fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	const LightSampler* pLS = fx.pCaster->GetLightSampler();
	Check( pGlobal != 0 && pLS != 0, "wedge-env fixture has a radiance map and a LightSampler" );
	if( !pGlobal || !pLS ) return;
	const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
	Check( pES != 0 && pES->IsValid(), "wedge-env fixture has a valid EnvironmentSampler" );
	if( !pES || !pES->IsValid() ) return;

	const RasterizerState rast{};
	const Ray probe( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );
	const Scalar Lenv = ColorMath::MaxValue( pGlobal->GetRadiance( probe, rast ) );
	if( Lenv <= 0 ) { Check( false, "wedge-env fixture env radiance is positive" ); return; }

	UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "white" );
	StackAwareLambertianMaterial* stackMat = new StackAwareLambertianMaterial( *whiteP );
	GlobalLog()->PrintNew( stackMat, __FILE__, __LINE__, "stack-aware furnace material" );
	StubObject* enclosing = new StubObject();
	GlobalLog()->PrintNew( enclosing, __FILE__, __LINE__, "enclosing dielectric" );

	PathGuidingField* guide = BuildSkewedField( Point3( 0, 0, 0 ), WedgeDirection() );
	Check( guide->IsTrained(), "(h) wedge-aimed guiding field is trained" );

	WedgePremise( *stackMat, *guide, enclosing );

	const unsigned int kN = 40000;

	{
		RowConfig cfg{ "(h) control", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 12000, enclosing );
		CheckRel( m, Lenv, 0.03,
			"(h) CONTROL guiding OFF: the wedge is unreachable by the BSDF technique and the furnace reads L_env" );
	}

	{
		RowConfig cfg{ "(h)", false, false, false, eGuidingOneSampleMIS, 0.5 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 13000, enclosing );
		std::cout << "    (h) guided " << m << " vs L_env " << Lenv
			<< "  (pre-fix: the doubled wedge integral, 14.6 % of L_env)" << std::endl;
		CheckRel( m, Lenv, 0.03,
			"(h) guide aimed into the zero-aggregate wedge: furnace still reads L_env" );
	}

	guide->release();
	enclosing->release();
	stackMat->release();
	whiteP->release();
}

// Row (i): area-NEE against the emitter hit, with the emitter placed
// ENTIRELY inside the wedge.
static const Scalar kWedgeSphereRadius = 1.0;
static const Scalar kWedgeSphereDist   = 5.0;

static std::string WedgeAreaLightScene()
{
	const Vector3 w = WedgeDirection();
	std::ostringstream ss;
	ss <<
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n"
		"\n"
		"lambertian_luminaire_material\n{\n\tname emitter\n\texitance white\n"
		"\tscale 4.0\n\tmaterial none\n}\n"
		"\n"
		"sphere_geometry\n{\n\tname lightball\n\tradius " << kWedgeSphereRadius << "\n}\n"
		"\n"
		"standard_object\n{\n\tname light_object\n\tgeometry lightball\n"
		"\tmaterial emitter\n\tposition "
			<< w.x * kWedgeSphereDist << " "
			<< w.y * kWedgeSphereDist << " "
			<< w.z * kWedgeSphereDist << "\n}\n"
		"\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n"
		"\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 -3\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 40.0\n}\n"
		"\n";
	return ss.str();
}

static void RunZeroAggregateAreaRow()
{
	std::cout << "DL-74 P2-2: a zero AGGREGATE pdf is not a zero MIXTURE pdf (area arm)"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( WedgeAreaLightScene(), "wedgearea" ), "wedge-area fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;
	Check( fx.pScene->GetGlobalRadianceMap() == 0,
		"wedge-area fixture has NO env map (so only the area-light MIS pair is exercised)" );

	const RasterizerState rast{};
	const Vector3 w = WedgeDirection();
	Scalar Le = 0;
	{
		RayIntersection probe( Ray( Point3( 0, 0, 0 ), w ), rast );
		fx.pScene->GetObjects()->IntersectRay( probe, true, true, false );
		Check( probe.geometric.bHit && probe.pMaterial != 0,
			"wedge-area fixture: the emissive sphere is hit along the wedge direction" );
		if( !probe.geometric.bHit || !probe.pMaterial ) return;
		IEmitter* pEm = probe.pMaterial->GetEmitter();
		Check( pEm != 0, "wedge-area fixture: the sphere carries an emitter" );
		if( !pEm ) return;
		Le = ColorMath::MaxValue( pEm->emittedRadiance(
			probe.geometric, -probe.geometric.ray.Dir(), probe.geometric.vNormal ) );
		Check( Le > 0, "wedge-area fixture: emitted radiance probe is positive" );
		if( Le <= 0 ) return;
	}

	// Closed form for a uniform-radiance sphere of angular radius
	// `alpha = asin(R/d)` whose centre sits at polar angle `beta` from
	// the shading normal and which lies ENTIRELY above the horizon
	// (`alpha + beta < 90 deg`): the projected solid angle is
	// `PI * sin^2(alpha) * cos(beta)` (the differential-element-to-sphere
	// form factor `(R/d)^2 cos(beta)`), so for an albedo-1 Lambertian
	//
	//     L_out = L_e * (R/d)^2 * cos(beta)
	//
	// Here alpha = asin(1/5) = 11.54 deg and beta = 60 deg (the wedge
	// direction's elevation is 30 deg), so alpha + beta = 71.5 deg: the
	// sphere clears the horizon, and it also clears the wedge's own
	// boundary, which is 15 deg away.
	const Scalar cosBeta = Vector3Ops::Dot( w, Vector3( 0, 0, 1 ) );
	const Scalar expected = Le * ( kWedgeSphereRadius * kWedgeSphereRadius ) /
		( kWedgeSphereDist * kWedgeSphereDist ) * cosBeta;

	UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
	GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "white" );
	StackAwareLambertianMaterial* stackMat = new StackAwareLambertianMaterial( *whiteP );
	GlobalLog()->PrintNew( stackMat, __FILE__, __LINE__, "stack-aware furnace material" );
	StubObject* enclosing = new StubObject();
	GlobalLog()->PrintNew( enclosing, __FILE__, __LINE__, "enclosing dielectric" );

	PathGuidingField* guide = BuildSkewedField( Point3( 0, 0, 0 ), w );
	Check( guide->IsTrained(), "(i) wedge-aimed guiding field is trained" );

	WedgePremise( *stackMat, *guide, enclosing );

	const unsigned int kN = 40000;

	// Control: guiding OFF.  The tilted lobe cannot sample the wedge at
	// all, so the emitter is reachable ONLY by NEE -- which is exactly
	// the "no BSDF-side partner" case, and weight 1 is then correct.
	{
		RowConfig cfg{ "(i) control", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 14000, enclosing );
		CheckRel( m, expected, 0.04,
			"(i) CONTROL guiding OFF: NEE alone reads L_e*(R/d)^2*cos(beta)" );
	}

	{
		RowConfig cfg{ "(i)", false, false, false, eGuidingOneSampleMIS, 0.9 };
		const Scalar m = RunBatch( fx, *stackMat, guide, cfg, kN, 15000, enclosing );
		std::cout << "    (i) guided " << m << " vs expected " << expected
			<< "  (pre-fix: the emitter is entirely inside the wedge, so +100 %)" << std::endl;
		CheckRel( m, expected, 0.04,
			"(i) emitter entirely inside the zero-aggregate wedge: area-NEE and the emitter hit still partition to 1" );
	}

	guide->release();
	enclosing->release();
	stackMat->release();
	whiteP->release();
}

//////////////////////////////////////////////////////////////////////
// Row (g): the SHADER-OP BOUNDARY.
//
// `RayCaster`'s volume phase-scatter continuation is the one producer
// that sets the two `RAY_STATE` pdf fields to DIFFERENT values:
// `bsdfPdf = effectivePdf` (the guided mixture the direction was drawn
// from -- the training denominator) and `bsdfMisPdf = phasePdf` (the
// raw density env-NEE and area-NEE at a volume vertex weight against,
// DL-73's ruling).  When that continuation hits an EMISSIVE SURFACE it
// leaves `RayCaster` through the shader dispatch --
// `PathTracingShaderOp::PerformOperation` -> `IntegrateFromHit` -> the
// PART 1 emitter-hit MIS weight.  If the boundary forwards `bsdfPdf`
// instead of `MisPartnerPdf()`, that weight is built from the guided
// combined pdf while the volume vertex's own area-NEE arm weighted
// against the raw phase pdf, and the pair stops summing to one.
//
// THE INVARIANT.  Path guiding changes only the SAMPLING distribution;
// a correct estimator's EXPECTATION is identical with it on and off.
// So the guiding-off reading of this fixture is the reference, and it
// needs no closed form -- which matters here, because a conservative
// medium's multiple scattering has no closed form at this optical
// depth.  (The guiding-off arm has no partition asymmetry of its own
// to worry about: with guiding off the producer sets both fields to
// `phasePdf`, exactly what the NEE arm uses.)
//////////////////////////////////////////////////////////////////////
static std::string VolumeAreaLightScene()
{
	std::ostringstream ss;
	ss <<
		"RISE ASCII SCENE 7\n"
		"\n"
		"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n"
		"uniformcolor_painter\n{\n\tname pnt_density\n\tcolor 1 1 1\n}\n"
		"\n"
		"lambertian_luminaire_material\n{\n\tname emitter\n\texitance white\n"
		"\tscale 4.0\n\tmaterial none\n}\n"
		"\n"
		"sphere_geometry\n{\n\tname lightball\n\tradius " << kSphereRadius << "\n}\n"
		"\n"
		"standard_object\n{\n\tname light_object\n\tgeometry lightball\n"
		"\tmaterial emitter\n\tposition 0 0 " << kSphereDist << "\n}\n"
		"\n"
		"painter_heterogeneous_medium\n{\n"
		"\tname fog\n"
		"\tabsorption 0.02 0.02 0.02\n"
		"\tscattering 0.05 0.05 0.05\n"
		"\tphase isotropic\n"
		"\tdensity_painter pnt_density\n"
		"\tresolution 4\n"
		"\tcolor_to_scalar luminance\n"
		"\tbbox_min -20 -20 -20\n"
		"\tbbox_max 20 20 20\n"
		"}\n"
		"\n"
		"global_medium\n{\n\tmedium fog\n}\n"
		"\n"
		// DefaultPathTracing (not DefaultDirectLighting): the emitter hit
		// this row measures is weighted inside PathTracingShaderOp ->
		// IntegrateFromHit, which is the boundary under test.
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
		"\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n"
		"\toidn_denoise FALSE\n}\n"
		"\n"
		"film\n{\n\twidth 4\n\theight 4\n}\n"
		"\n"
		"pinhole_camera\n{\n\tlocation 0 0 -3\n\tlookat 0 0 1\n\tup 0 1 0\n\tfov 40.0\n}\n"
		"\n";
	return ss.str();
}

//! A trained VOLUME guiding field whose incident-radiance estimate is
//! concentrated about `axis` at every scatter position along the probe
//! ray, so `SampleVolume`/`PdfVolume` differ from the isotropic phase
//! pdf by orders of magnitude.  Surface samples are deposited too so
//! the field trains both distributions from one storage pass (the
//! surface half is never queried here -- the only surface in the scene
//! is a pure luminaire).
static PathGuidingField* BuildSkewedVolumeField( const Vector3& axis )
{
	PathGuidingConfig config;
	config.enabled = true;
	PathGuidingField* guide = new PathGuidingField( config,
		Point3( -22, -22, -22 ), Point3( 22, 22, 22 ) );
	GlobalLog()->PrintNew( guide, __FILE__, __LINE__, "skewed volume guiding field" );

	guide->BeginTrainingIteration();
	const unsigned int kPositions = 48;
	const unsigned int kDirs = 512;
	for( unsigned int p = 0; p < kPositions; ++p ) {
		const Point3 at( 0, 0, -20.0 * ( p + 0.5 ) / kPositions );
		for( unsigned int i = 0; i < kDirs; ++i ) {
			const Scalar z = -1 + 2 * ( i + 0.5 ) / kDirs;
			const Scalar phi = i * 2.399963229728653;
			const Scalar r = std::sqrt( r_max( Scalar(0), Scalar(1) - z * z ) );
			const Vector3 dir( r * std::cos( phi ), r * std::sin( phi ), z );
			const Scalar c = Vector3Ops::Dot( dir, axis );
			const Scalar lum = c > 0 ? std::pow( (double)c, 16.0 ) : 0.0;
			if( lum <= 1e-9 ) {
				guide->AddZeroValueVolumeSample( at, dir );
				guide->AddZeroValueSample( at, dir );
			} else {
				guide->AddVolumeSample( at, dir, 1.0, 1 / ( 4 * PI ), lum, false );
				guide->AddSample( at, dir, 1.0, 1 / ( 4 * PI ), lum, false );
			}
		}
	}
	guide->EndTrainingIteration();
	return guide;
}

static Scalar RunVolumeBatch(
	const Fixture& fx,
	PathGuidingField* guide,
	Scalar alpha,
	unsigned int nSamples,
	unsigned int seedBase )
{
	const RasterizerState rast{};
	Scalar sum = 0;

	for( unsigned int s = 0; s < nSamples; ++s ) {
		RandomNumberGenerator rng( seedBase + s );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		if( alpha > 0 ) {
			rc.pGuidingField = guide;
			rc.guidingAlpha = alpha;
			rc.guidingLearnedAlpha = false;
			rc.maxGuidingDepth = 4;
			rc.guidingSamplingType = eGuidingOneSampleMIS;
		}

		IRayCaster::RAY_STATE rs;
		rs.depth = 0;
		rs.importance = 1.0;
		rs.considerEmission = true;
		rs.type = IRayCaster::RAY_STATE::eRayDiffuse;

		// Pointed AWAY from the emitter: the unscattered ray hits nothing
		// and the fixture has no radiance map, so every unit of the
		// measured radiance came through a volume scatter event.
		const Ray ray( Point3( 0, 0, 0 ), Vector3( 0, 0, -1 ) );

		RISEPel c( 0, 0, 0 );
		Scalar dist = 0;
		fx.pCaster->CastRay( rc, rast, ray, c, rs, &dist, 0 );
		sum += ColorMath::MaxValue( c );
	}

	return sum / nSamples;
}

static void RunVolumeEmitterRow()
{
	std::cout << "DL-74 P1: the volume vertex's MIS partner must survive the shader-op boundary"
		<< std::endl;

	Fixture fx;
	Check( fx.Build( VolumeAreaLightScene(), "volemit" ), "volume+emitter fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;
	Check( fx.pScene->GetGlobalRadianceMap() == 0,
		"volume+emitter fixture has NO env map (so only the area-light MIS pair is exercised)" );
	Check( fx.pScene->GetGlobalMedium() != 0, "volume+emitter fixture has a global medium" );

	PathGuidingField* guide = BuildSkewedVolumeField( Vector3( 0, 0, 1 ) );
	Check( guide->IsTrained(), "(g) skewed volume guiding field is trained" );
	Check( guide->GetLastAddedVolumeSampleCount() > 0,
		"(g) the field really received VOLUME training samples" );

	const unsigned int kN = 30000;

	const Scalar reference = RunVolumeBatch( fx, guide, 0.0, kN, 11000 );
	Check( reference > 0, "(g) the unguided volumetric reading is positive" );
	const Scalar guided = RunVolumeBatch( fx, guide, 0.9, kN, 11000 );

	std::cout << "    (g) unguided " << reference << " , guided " << guided << std::endl;
	CheckRel( guided, reference, 0.06,
		"(g) volume vertex + trained volume guiding + area emitter: guiding does not change the expectation" );

	guide->release();
}

//////////////////////////////////////////////////////////////////////
//
//  DL-67 (docs/DEBT_LEDGER.md) -- the GUIDED
//  continuation at a MULTI-LOBE, MULTI-EMIT SPF.
//
//  Every row above this block guides a SINGLE-lobe material, where the
//  selected lobe's own `.pdf`, the aggregate `ISPF::Pdf()` and the true
//  generating density of `Scatter` + `RandomlySelect` are one function.
//  At a multi-emit SPF they are three, and the guided branches of
//  PART 3 mixed them:
//
//   - one-sample, BSDF direction KEPT: `kray_I * p_I / (q_I * p_c)`
//     with `p_c = a g + (1-a) p_I` -- a per-lobe density where the
//     partition needs the aggregate;
//   - RIS candidate 0: proposal density `p_I`, candidate 1: `p_agg` --
//     two different functions in one RIS weight sum;
//   - every lobe the guide does NOT sample (a glossy lobe's halved
//     alpha, a transmission lobe's zero alpha) was priced
//     `kray/q` un-weighted while the guide technique, which evaluates
//     the AGGREGATE BSDF, also covered it -- a double count wherever
//     the guide's density reaches that lobe's support.
//
//  THE INVARIANT.  Guiding is a variance-reduction choice; it must not
//  move the expectation.  Each row compares a GUIDED furnace against a
//  closed form (the synthetic two-lobe SPF, as in the DL-103 rows) or a
//  deterministic quadrature of the material's own `IBSDF` (the
//  PRODUCTION `schlick_material` and `translucent_material`), and each
//  quadrature row carries an UN-GUIDED control that validates the
//  reference: it must be green before and after the fix.
//
//////////////////////////////////////////////////////////////////////

static Vector3 DL67Incidence( const Scalar thetaDeg )
{
	const Scalar t = thetaDeg * PI / 180.0;
	return Vector3( -std::sin( t ), 0, -std::cos( t ) );
}

//! Deterministic midpoint quadrature of `value(w) |cos(w, n)|` over the
//! band `z in [zLo, zHi]` (z = cos of the angle to the +Z normal) and
//! the full azimuth, at EXACTLY the hit `IntegrateOneSample` builds --
//! same incoming ray, same frame, same live IOR stack (current object =
//! the shading object), evaluated through the SAME
//! `PathVertexEval::EvalBSDFAtSurface` PART 3 uses.  Integrand is the
//! MaxValue channel, matching the furnace's own readout (all painters
//! here are grey).
static Scalar DL67BsdfCosQuadrature(
	const IMaterial& material,
	const IObject* pShadingObject,
	const Vector3& inDir,
	const Scalar zLo,
	const Scalar zHi,
	const unsigned int nz,
	const unsigned int nphi,
	const Vector3& shadingN = Vector3( 0, 0, 1 ) )
{
	const RasterizerState rast{};
	RayIntersectionGeometric ri( Ray( Point3( -inDir.x, -inDir.y, -inDir.z ), inDir ), rast );
	ri.bHit = true;
	ri.range = 1;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = shadingN;
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( ri.vNormal );

	IORStack stack( 1.0 );
	stack.SetCurrentObject( pShadingObject );

	const IBSDF* pB = material.GetBSDF();
	if( !pB ) {
		return 0;
	}

	const double dz = ( (double)zHi - (double)zLo ) / nz;
	const double dphi = TWO_PI / nphi;
	double sum = 0;
	for( unsigned int iz = 0; iz < nz; ++iz ) {
		const double z = zLo + ( iz + 0.5 ) * dz;
		const double r = std::sqrt( r_max( 0.0, 1.0 - z * z ) );
		double ring = 0;
		for( unsigned int ip = 0; ip < nphi; ++ip ) {
			const double phi = ( ip + 0.5 ) * dphi;
			const Vector3 w( r * std::cos( phi ), r * std::sin( phi ), z );
			// The integrators' cosine is against the SHADING normal.
			ring += ColorMath::MaxValue(
				PathVertexEval::EvalBSDFAtSurface( pB, w, ri, &stack ) ) *
				std::fabs( Vector3Ops::Dot( w, shadingN ) );
		}
		sum += ring;
	}
	return static_cast<Scalar>( sum * dz * dphi );
}

//! One DL-67 guided configuration.
struct DL67Row
{
	const char*			name;
	GuidingSamplingType	samplingType;
	bool				learnedAlpha;
	Scalar				alpha;			///< 0 = un-guided control
};

static const DL67Row kDL67Rows[] = {
	{ "un-guided control",          eGuidingOneSampleMIS, false, 0.0 },
	{ "one-sample, fixed alpha",    eGuidingOneSampleMIS, false, 0.7 },
	{ "one-sample, learned alpha",  eGuidingOneSampleMIS, true,  0.7 },
	{ "RIS",                        eGuidingRIS,          false, 0.7 },
};

//! Runs the un-guided control once, then every guided configuration
//! under TWO trained fields about the same axis: a SHARP one (cos^64,
//! the pre-DL-67 rows' own construction, whose density dominates the
//! lobes' inside ~0.1 sr and is negligible elsewhere) and a BROAD one
//! (cos^2, comparable to the lobes' densities over most of the
//! hemisphere).  A partition built from the wrong density function is
//! invisible wherever one side's density swamps the other's, so the
//! two fields probe complementary regimes.
static void DL67RunRows(
	const Fixture& fx,
	const IMaterial& material,
	const Vector3& guideAxis,
	const Vector3& inDir,
	const Scalar expected,
	const Scalar relTol,
	const unsigned int nSamples,
	const unsigned int seedBase,
	const char* what,
	const Vector3& shadingN = Vector3( 0, 0, 1 ) )
{
	PathGuidingField* guides[2] = {
		BuildSkewedField( Point3( 0, 0, 0 ), guideAxis, 64.0 ),
		BuildSkewedField( Point3( 0, 0, 0 ), guideAxis, 2.0 ) };
	const char* guideNames[2] = { "sharp guide", "broad guide" };
	Check( guides[0]->IsTrained() && guides[1]->IsTrained(),
		"DL-67: both trained guiding fields are ready" );

	for( unsigned int gi = 0; gi < 2; ++gi ) {
		for( unsigned int i = 0; i < sizeof( kDL67Rows ) / sizeof( kDL67Rows[0] ); ++i ) {
			const DL67Row& row = kDL67Rows[i];
			if( row.alpha <= 0 && gi > 0 ) {
				continue;	// the un-guided control does not depend on the field
			}
			RowConfig cfg{ row.name, row.learnedAlpha, false, false, row.samplingType, row.alpha };
			// Distinct, non-overlapping seed ranges per row (review P3:
			// `seedBase + 1000 i` made consecutive rows share ~99% of
			// their per-sample seeds).
			const Scalar m = RunBatch( fx, material, guides[gi], cfg, nSamples,
				seedBase * 10000u + ( 10 * i + gi ) * nSamples, 0, inDir, shadingN );
			const std::string tag = row.alpha > 0
				? std::string( row.name ) + ", " + guideNames[gi]
				: std::string( row.name );
			std::cout << "    " << what << " [" << tag << "] " << m
				<< " , expected " << expected
				<< " (" << ( expected > 0 ? 100.0 * ( m / expected - 1.0 ) : 0.0 ) << "%)"
				<< std::endl;
			const std::string label = std::string( what ) + " [" + tag + "]: "
				+ ( row.alpha > 0 ? "guided " : "un-guided " ) + "furnace reads its reference";
			CheckRel( m, expected, relTol, label.c_str() );
		}
	}

	guides[1]->release();
	guides[0]->release();
}

//////////////////////////////////////////////////////////////////////
// Environment furnaces.
//////////////////////////////////////////////////////////////////////
static void RunDL67EnvRows()
{
	std::cout << "DL-67 guided env furnace at MULTI-LOBE, multi-emit SPFs: guiding must "
		"not move the expectation" << std::endl;

	Fixture fx;
	Check( fx.Build( EnvOnlyScene(), "dl67env" ), "DL-67 env fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;
	const IRadianceMap* pGlobal = fx.pScene->GetGlobalRadianceMap();
	Check( pGlobal != 0, "DL-67 env fixture has a global radiance map" );
	if( !pGlobal ) return;

	const RasterizerState rast{};
	const Scalar Lenv = ColorMath::MaxValue(
		pGlobal->GetRadiance( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast ) );
	Check( Lenv > 0, "DL-67 env radiance probe is positive" );
	if( Lenv <= 0 ) return;

	StubObject* quadObject = new StubObject();
	GlobalLog()->PrintNew( quadObject, __FILE__, __LINE__, "quadrature shading object" );

	const unsigned int kN = 25000;

	// (l) The synthetic two-lobe SPF of rows (j)/(k): closed form L_env.
	// Both lobes are `eRayDiffuse`, so every lobe carries the SAME
	// guiding alpha; what separates the two-lobe from the one-lobe
	// material is ONLY the selected lobe's `.pdf` vs the aggregate.
	{
		MultiLobeMaterial* twoLobe = new MultiLobeMaterial( false );
		GlobalLog()->PrintNew( twoLobe, __FILE__, __LINE__, "DL-67 two-lobe material" );
		MultiLobeMaterial* oneLobe = new MultiLobeMaterial( true );
		GlobalLog()->PrintNew( oneLobe, __FILE__, __LINE__, "DL-67 one-lobe control" );
		const Vector3 guideAxisLocal = Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) );

		DL67RunRows( fx, *oneLobe, guideAxisLocal, DL67Incidence( 0 ), Lenv, 0.035, kN, 30000,
			"(l-control) one-lobe mixture, env" );
		DL67RunRows( fx, *twoLobe, guideAxisLocal, DL67Incidence( 0 ), Lenv, 0.035, kN, 31000,
			"(l) two-lobe synthetic SPF, env" );

		oneLobe->release();
		twoLobe->release();
	}

	// (m) PRODUCTION `schlick_material` at 40 degrees incidence: a
	// cosine diffuse lobe (`eRayDiffuse`, full alpha) and a Schlick
	// specular lobe (`eRayReflection`, HALF alpha) -- so the two lobes
	// also differ in the probability that the guide replaces them.
	{
		UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rd, __FILE__, __LINE__, "DL-67 schlick rd" );
		UniformColorPainter* rs = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rs, __FILE__, __LINE__, "DL-67 schlick rs" );
		UniformScalarPainter* rough = new UniformScalarPainter( 0.2 );
		GlobalLog()->PrintNew( rough, __FILE__, __LINE__, "DL-67 schlick roughness" );
		UniformScalarPainter* iso = new UniformScalarPainter( 1.0 );
		GlobalLog()->PrintNew( iso, __FILE__, __LINE__, "DL-67 schlick isotropy" );
		SchlickMaterial* schlick = new SchlickMaterial( *rd, *rs, *rough, *iso );
		GlobalLog()->PrintNew( schlick, __FILE__, __LINE__, "DL-67 schlick material" );

		const Vector3 inDir = DL67Incidence( 40 );
		const Scalar albedo = DL67BsdfCosQuadrature( *schlick, quadObject, inDir,
			0.0, 1.0, 256, 256 );
		std::cout << "    (m) schlick directional albedo at 40 deg (quadrature) "
			<< albedo << std::endl;
		const Vector3 guideAxisLocal = Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) );
		DL67RunRows( fx, *schlick, guideAxisLocal, inDir, Lenv * albedo, 0.035, kN, 32000,
			"(m) schlick_material, env" );

		schlick->release();
		iso->release();
		rough->release();
		rs->release();
		rd->release();
	}

	// (n) PRODUCTION `translucent_material`: an entry-side front
	// reflection (`eRayDiffuse`) and a transmitted Phong lobe
	// (`eRayTranslucent`, which the guide never samples) below the
	// horizon.  The guide is trained toward a direction BELOW the
	// horizon, so its density reaches the transmission lobe's support.
	// `ScattersFullSphere()` is true, so the reference integrates the
	// whole sphere.
	{
		UniformColorPainter* rF = new UniformColorPainter( RISEPel( 0.4, 0.4, 0.4 ) );
		GlobalLog()->PrintNew( rF, __FILE__, __LINE__, "DL-67 translucent rF" );
		UniformColorPainter* T = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( T, __FILE__, __LINE__, "DL-67 translucent T" );
		UniformScalarPainter* ext = new UniformScalarPainter( 0.0 );
		GlobalLog()->PrintNew( ext, __FILE__, __LINE__, "DL-67 translucent ext" );
		UniformScalarPainter* N = new UniformScalarPainter( 4.0 );
		GlobalLog()->PrintNew( N, __FILE__, __LINE__, "DL-67 translucent N" );
		UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );
		GlobalLog()->PrintNew( scat, __FILE__, __LINE__, "DL-67 translucent scat" );
		TranslucentMaterial* trans = new TranslucentMaterial( *rF, *T, *ext, *N, *scat );
		GlobalLog()->PrintNew( trans, __FILE__, __LINE__, "DL-67 translucent material" );

		const Vector3 inDir = DL67Incidence( 30 );
		const Scalar albedo = DL67BsdfCosQuadrature( *trans, quadObject, inDir,
			-1.0, 1.0, 256, 256 );
		std::cout << "    (n) translucent full-sphere albedo at 30 deg (quadrature) "
			<< albedo << std::endl;
		const Vector3 guideAxisLocal = Vector3Ops::Normalize( Vector3( 0.5, 0.0, -0.87 ) );
		DL67RunRows( fx, *trans, guideAxisLocal, inDir, Lenv * albedo, 0.035, kN, 33000,
			"(n) translucent_material, env" );

		trans->release();
		scat->release();
		N->release();
		ext->release();
		T->release();
		rF->release();
	}

	// (q) DL-67 round 2 (external review P1-1): `schlick_material` with a
	// BLACK diffuse.  `SchlickSPF::Scatter` still emits the zero-weight
	// diffuse ray, and the specular draw is rejected on a sizeable
	// fraction of calls, so some realizations hold only the zero-weight
	// diffuse ray.  Round 1 let the guide fire only when the SELECTED lobe
	// was eligible, which made "can the guide fire" depend on the
	// realization.  PT admits the glossy lobe too, so PT read fine here
	// even in round 1 (BDPTGuidedContinuationTest carries the BDPT row
	// that did not); the row stays as the PT half of the pair.
	{
		UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0, 0, 0 ) );
		GlobalLog()->PrintNew( rd, __FILE__, __LINE__, "DL-67 black rd" );
		UniformColorPainter* rs = new UniformColorPainter( RISEPel( 0.9, 0.9, 0.9 ) );
		GlobalLog()->PrintNew( rs, __FILE__, __LINE__, "DL-67 rs 0.9" );
		UniformScalarPainter* rough = new UniformScalarPainter( 0.2 );
		GlobalLog()->PrintNew( rough, __FILE__, __LINE__, "DL-67 schlick roughness" );
		UniformScalarPainter* iso = new UniformScalarPainter( 1.0 );
		GlobalLog()->PrintNew( iso, __FILE__, __LINE__, "DL-67 schlick isotropy" );
		SchlickMaterial* schlick = new SchlickMaterial( *rd, *rs, *rough, *iso );
		GlobalLog()->PrintNew( schlick, __FILE__, __LINE__, "DL-67 black-diffuse schlick" );

		const Vector3 inDir = DL67Incidence( 40 );
		const Scalar albedo = DL67BsdfCosQuadrature( *schlick, quadObject, inDir,
			0.0, 1.0, 256, 256 );
		std::cout << "    (q) black-diffuse schlick albedo at 40 deg (quadrature) "
			<< albedo << std::endl;
		const Vector3 guideAxisLocal = Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) );
		DL67RunRows( fx, *schlick, guideAxisLocal, inDir, Lenv * albedo, 0.035, kN, 36000,
			"(q) black-diffuse schlick_material, env" );

		schlick->release();
		iso->release();
		rough->release();
		rs->release();
		rd->release();
	}

	// (r) DL-67 round 2 (external review P2): a TILTED SHADING NORMAL (a
	// bump / normal-map tilt of 30 deg; the geometric normal stays +Z).
	// `LambertianSPF` drops a cosine draw that lands below the GEOMETRIC
	// horizon, so some realizations produce an EMPTY container, and
	// `SchlickSPF` can lose its diffuse ray the same way.  Round 1 broke
	// out of the walk on an empty container before the guide could fire,
	// so the guide's share was missing on exactly those realizations.
	// Reference: quadrature of the material's own `value * |cos_s|`, whose
	// geometric-horizon gate matches the SPF's (validated by the
	// un-guided control).
	{
		const Scalar tilt = 30.0 * PI / 180.0;
		const Vector3 shadingN( std::sin( tilt ), 0, std::cos( tilt ) );
		const Vector3 inDir = DL67Incidence( 40 );
		const Vector3 guideAxisLocal = Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) );

		UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
		GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "DL-67 white" );
		LambertianMaterial* lambert = new LambertianMaterial( *whiteP );
		GlobalLog()->PrintNew( lambert, __FILE__, __LINE__, "DL-67 tilted lambertian" );
		const Scalar albedoL = DL67BsdfCosQuadrature( *lambert, quadObject, inDir,
			-1.0, 1.0, 256, 256, shadingN );
		std::cout << "    (r) tilted-normal lambertian albedo (quadrature) " << albedoL << std::endl;
		DL67RunRows( fx, *lambert, guideAxisLocal, inDir, Lenv * albedoL, 0.035, kN, 37000,
			"(r) lambertian, 30 deg tilted shading normal, env", shadingN );

		UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rd, __FILE__, __LINE__, "DL-67 schlick rd" );
		UniformColorPainter* rs = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rs, __FILE__, __LINE__, "DL-67 schlick rs" );
		UniformScalarPainter* rough = new UniformScalarPainter( 0.2 );
		GlobalLog()->PrintNew( rough, __FILE__, __LINE__, "DL-67 schlick roughness" );
		UniformScalarPainter* iso = new UniformScalarPainter( 1.0 );
		GlobalLog()->PrintNew( iso, __FILE__, __LINE__, "DL-67 schlick isotropy" );
		SchlickMaterial* schlick = new SchlickMaterial( *rd, *rs, *rough, *iso );
		GlobalLog()->PrintNew( schlick, __FILE__, __LINE__, "DL-67 tilted schlick" );
		const Scalar albedoS = DL67BsdfCosQuadrature( *schlick, quadObject, inDir,
			-1.0, 1.0, 256, 256, shadingN );
		std::cout << "    (r) tilted-normal schlick albedo (quadrature) " << albedoS << std::endl;
		DL67RunRows( fx, *schlick, guideAxisLocal, inDir, Lenv * albedoS, 0.035, kN, 38000,
			"(r) schlick_material, 30 deg tilted shading normal, env", shadingN );

		schlick->release();
		iso->release();
		rough->release();
		rs->release();
		rd->release();
		lambert->release();
		whiteP->release();
	}

	// (s) DL-67 round 3 (external review P1-A): a SMOOTH
	// `subsurfacescattering_material` (roughness 0) scatters ONLY delta
	// lobes.  The guide cannot produce a delta direction, so that mass
	// belongs entirely to the BSDF technique (W_b = 1), which fires with
	// probability 1 - a -- the THIRD premise, 0 < a < 1.  At a = 1 the
	// transport vanished: d56ace70 read EXACTLY 0 for the fixed alpha 1.0
	// row and for the learned-alpha row (0.7 * 2 * sigma clamped to 1 once
	// the cell's sigmoid sits near its ceiling).  The firing probability
	// is now capped strictly below 1.  No closed form: the reference is
	// the un-guided control at twice the samples.
	{
		UniformScalarPainter* ior = new UniformScalarPainter( 1.3 );
		GlobalLog()->PrintNew( ior, __FILE__, __LINE__, "DL-67 sss ior" );
		UniformScalarPainter* ab = new UniformScalarPainter( 0.1 );
		GlobalLog()->PrintNew( ab, __FILE__, __LINE__, "DL-67 sss absorption" );
		UniformScalarPainter* sc = new UniformScalarPainter( 1.0 );
		GlobalLog()->PrintNew( sc, __FILE__, __LINE__, "DL-67 sss scattering" );
		SubSurfaceScatteringMaterial* sss = new SubSurfaceScatteringMaterial( *ior, *ab, *sc, 0.0, 0.0 );
		GlobalLog()->PrintNew( sss, __FILE__, __LINE__, "DL-67 smooth sss" );

		const Vector3 inDir = DL67Incidence( 40 );
		PathGuidingField* guide = BuildSkewedField( Point3( 0, 0, 0 ),
			Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) ), 2.0 );
		PathGuidingField* guideHigh = BuildSkewedField( Point3( 0, 0, 0 ),
			Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) ), 2.0 );
		{
			GuidingDistributionHandle h;
			guideHigh->InitDistribution( h, Point3( 0, 0, 0 ), 0.5 );
			DriveCellAlphaUp( *guideHigh, guideHigh->GetCellId( h ) );
			const Scalar cellAlpha = guideHigh->GetCellAlpha( h );
			std::cout << "    (s) learned cell alpha driven to " << cellAlpha << std::endl;
			Check( 0.7 * 2.0 * cellAlpha > 1.0,
				"(s) the learned cell alpha is high enough that 0.7 * 2 * sigma exceeds 1" );
		}

		const unsigned int kNs = 30000;
		const RowConfig ref{ "(s) un-guided control", false, false, false, eGuidingOneSampleMIS, 0.0 };
		const Scalar expected = RunBatch( fx, *sss, guide, ref, 2 * kNs, 39000000u, 0, inDir );
		std::cout << "    (s) smooth sss, un-guided reference " << expected << std::endl;
		Check( expected > 0, "(s) smooth sss: the un-guided reference is positive" );

		struct { RowConfig cfg; PathGuidingField* field; } rows[4] = {
			{ { "one-sample, fixed alpha 0.7", false, false, false, eGuidingOneSampleMIS, 0.7 }, guide },
			{ { "one-sample, fixed alpha 1.0", false, false, false, eGuidingOneSampleMIS, 1.0 }, guide },
			{ { "one-sample, learned alpha 0.7 at a saturated cell", true, false, false, eGuidingOneSampleMIS, 0.7 }, guideHigh },
			{ { "RIS", false, false, false, eGuidingRIS, 1.0 }, guide } };
		for( unsigned int i = 0; i < 4; ++i ) {
			const Scalar m = RunBatch( fx, *sss, rows[i].field, rows[i].cfg, kNs,
				39400000u + i * kNs, 0, inDir );
			std::cout << "    (s) smooth sss [" << rows[i].cfg.name << "] " << m
				<< " , expected " << expected
				<< " (" << ( expected > 0 ? 100.0 * ( m / expected - 1.0 ) : 0.0 ) << "%)" << std::endl;
			const std::string label = std::string( "(s) smooth subsurfacescattering_material [" )
				+ rows[i].cfg.name + "]: delta transport survives guiding";
			CheckRel( m, expected, 0.08, label.c_str() );
		}

		guideHigh->release();
		guide->release();
		sss->release();
		sc->release();
		ab->release();
		ior->release();
	}

	// (t) DL-67 round 3 (review P3): a configured one-sample alpha ABOVE 1
	// with learned alpha off was never clamped, so the guide fired on
	// every sample and the mixture density `a g + (1-a) p_agg` could go
	// NEGATIVE.  White Lambertian, closed form L_env.
	{
		UniformColorPainter* whiteP = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
		GlobalLog()->PrintNew( whiteP, __FILE__, __LINE__, "DL-67 white" );
		LambertianMaterial* lambert = new LambertianMaterial( *whiteP );
		GlobalLog()->PrintNew( lambert, __FILE__, __LINE__, "DL-67 lambertian" );
		PathGuidingField* guide = BuildSkewedField( Point3( 0, 0, 0 ),
			Vector3Ops::Normalize( Vector3( 0.6, 0.0, 0.8 ) ), 2.0 );
		const RowConfig cfg{ "(t) one-sample, fixed alpha 1.5", false, false, false, eGuidingOneSampleMIS, 1.5 };
		const Scalar m = RunBatch( fx, *lambert, guide, cfg, kN, 41000000u, 0, DL67Incidence( 40 ) );
		std::cout << "    (t) lambertian [one-sample, fixed alpha 1.5] " << m << " , expected " << Lenv
			<< " (" << 100.0 * ( m / Lenv - 1.0 ) << "%)" << std::endl;
		CheckRel( m, Lenv, 0.035, "(t) white lambertian [one-sample, fixed alpha 1.5]: furnace reads L_env" );
		guide->release();
		lambert->release();
		whiteP->release();
	}

	quadObject->release();
}

//////////////////////////////////////////////////////////////////////
// Area-emitter furnaces: the OTHER MIS pair (area NEE vs emitter hit),
// on row (k)'s small emitter (the size that makes the two techniques'
// densities comparable -- see `MultiLobeAreaLightScene`).  Normal
// incidence, so the Schlick specular lobe points at the emitter.
//////////////////////////////////////////////////////////////////////
static void RunDL67AreaRows()
{
	std::cout << "DL-67 guided area furnace at MULTI-LOBE, multi-emit SPFs" << std::endl;

	Fixture fx;
	Check( fx.Build( MultiLobeAreaLightScene(), "dl67area" ), "DL-67 area fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const RasterizerState rast{};
	Scalar Le = 0;
	{
		RayIntersection probe( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), rast );
		fx.pScene->GetObjects()->IntersectRay( probe, true, true, false );
		if( probe.geometric.bHit && probe.pMaterial && probe.pMaterial->GetEmitter() ) {
			Le = ColorMath::MaxValue( probe.pMaterial->GetEmitter()->emittedRadiance(
				probe.geometric, -probe.geometric.ray.Dir(), probe.geometric.vNormal ) );
		}
	}
	Check( Le > 0, "DL-67 area fixture: emitted radiance probe is positive" );
	if( Le <= 0 ) return;

	const Scalar cosMax = std::sqrt( 1.0 -
		( kMLSphereRadius * kMLSphereRadius ) / ( kMLSphereDist * kMLSphereDist ) );

	StubObject* quadObject = new StubObject();
	GlobalLog()->PrintNew( quadObject, __FILE__, __LINE__, "quadrature shading object" );

	// Guide trained ONTO the light (nearly along the normal).  Row (d)
	// skews it AWAY, which is the right stress for an NEE-vs-emitter-hit
	// partition; here the quantity under test is the continuation's OWN
	// estimator, which the emitter can only reveal where the guide's
	// density is comparable to the lobes' inside the emitter's cone --
	// with the guide pointed away both DL-67 defects are invisible
	// (measured: every guided row within 0.8 % of its reference pre-fix).
	const Vector3 guideAxis = Vector3Ops::Normalize( Vector3( 0.15, 0.0, 0.99 ) );
	const unsigned int kN = 50000;

	{
		MultiLobeMaterial* twoLobe = new MultiLobeMaterial( false );
		GlobalLog()->PrintNew( twoLobe, __FILE__, __LINE__, "DL-67 two-lobe material" );
		const Scalar expected = Le * (
			kLobeAWeight * ( 1.0 - std::pow( (double)cosMax, (double)kLobeAPower + 1.0 ) ) +
			kLobeBWeight * ( 1.0 - std::pow( (double)cosMax, (double)kLobeBPower + 1.0 ) ) );
		DL67RunRows( fx, *twoLobe, guideAxis, DL67Incidence( 0 ), expected, 0.045, kN, 34000,
			"(o) two-lobe synthetic SPF, area" );
		twoLobe->release();
	}

	{
		UniformColorPainter* rd = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rd, __FILE__, __LINE__, "DL-67 schlick rd" );
		UniformColorPainter* rs = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
		GlobalLog()->PrintNew( rs, __FILE__, __LINE__, "DL-67 schlick rs" );
		UniformScalarPainter* rough = new UniformScalarPainter( 0.2 );
		GlobalLog()->PrintNew( rough, __FILE__, __LINE__, "DL-67 schlick roughness" );
		UniformScalarPainter* iso = new UniformScalarPainter( 1.0 );
		GlobalLog()->PrintNew( iso, __FILE__, __LINE__, "DL-67 schlick isotropy" );
		SchlickMaterial* schlick = new SchlickMaterial( *rd, *rs, *rough, *iso );
		GlobalLog()->PrintNew( schlick, __FILE__, __LINE__, "DL-67 schlick material" );

		const Scalar coneIntegral = DL67BsdfCosQuadrature( *schlick, quadObject,
			DL67Incidence( 0 ), cosMax, 1.0, 256, 128 );
		DL67RunRows( fx, *schlick, guideAxis, DL67Incidence( 0 ), Le * coneIntegral, 0.045, kN, 35000,
			"(p) schlick_material, area" );

		schlick->release();
		iso->release();
		rough->release();
		rs->release();
		rd->release();
	}

	quadObject->release();
}

static void RunGuidingRows()
{
	RunEnvRows();
	RunAreaLightRow();
	RealMaterialStackPremise();
	RunIorStackRow();
	RunZeroAggregateEnvRow();
	RunZeroAggregateAreaRow();
	RunVolumeEmitterRow();
	RunDL67EnvRows();
	RunDL67AreaRows();
}

#else

static void RunGuidingRows()
{
	std::cout << "DL-74 guiding partition coverage unavailable: build without OpenPGL" << std::endl;
}

#endif

static void Run()
{
	// DL-103 first: it needs no guiding field, so it runs in every build
	// configuration.
	RunMultiLobeRows();
	RunGuidingRows();
}

int main()
{
	GlobalLog();
	Run();

	std::cout << std::endl;
	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	if( failCount == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	return 1;
}
