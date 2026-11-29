//////////////////////////////////////////////////////////////////////
//
//  ThinFilmSuiteTest.cpp
//  Consolidated thin-film BRDF, introspection, RGB/spectral, and scene-parse tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include <iomanip>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Optics.h"
#include "../src/Library/Utilities/ThinFilm.h"
#include "../src/Library/Utilities/MicrofacetEnergyLUT.h"
#include "../src/Library/Utilities/MicrofacetUtils.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/ISampler.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Utilities/Color/Color.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Materials/GGXBRDF.h"
#include "../src/Library/Materials/GGXSPF.h"
#include "../src/Library/Interfaces/ILog.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/SceneEditor/MaterialIntrospection.h"
#include <string>
#include "../src/Library/Utilities/Color/ColorUtils.h"
#include "../src/Library/Utilities/Reference.h"
#include "thinfilm/OpticalConstants.h"
#include <fstream>
#include "../src/Library/Job.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "TestTempDir.h"

// ============================================================================
//  Sub-suite: ThinFilmBRDFTest (from ThinFilmBRDFTest.cpp)
// ============================================================================
namespace Suite_ThinFilmBRDFTest {
//////////////////////////////////////////////////////////////////////
//
//  ThinFilmBRDFTest.cpp - Validates the eFresnelThinFilmConductor wiring
//    into the GGX microfacet BRDF/SPF (Phase-2 piece P2-B,
//    docs/THIN_FILM_INTERFERENCE.md §7).
//
//    This unit test constructs GGXBRDF / GGXSPF directly to isolate
//    the BRDF/SPF math (public factory & scene-parser plumbing are
//    covered by ThinFilmSceneParseTest), using uniform-value
//    IScalarPainters for the film/substrate stack, exactly like
//    GGXFresnelModeTest does for the conductor/Schlick modes.
//
//    METHODOLOGY NOTE — the production build is -O3 -ffast-math -flto, so
//    a hand-reconstruction of the FULL BRDF (single-scatter × specFactor +
//    Kulla-Conty multiscatter) drifts from the library's compiled value by
//    FP-reassociation noise.  The single-scatter reflectance R is therefore
//    pinned EXACTLY (to ~1e-9 / ~1e-16) by Test B, where a geometric weight
//    cancels in a ratio; Test A validates the FULL single+multi model at the
//    looser ~1e-3 reconstruction tolerance:
//
//      * Test A drives the SAME geometry at FOUR film thicknesses.  Per
//        (λ, geometry) cell the thin-film valueNM is exactly
//        valueNM(d) = A·R(d) + B·F_ms(d) with A = specColor·specFactor and
//        B = f_ms BOTH thickness-independent, R(d) the single-scatter
//        reflectance and F_ms(d) = ComputeFms(specColor·F_avg(d), Eavg) the
//        Kulla-Conty tail built from the TINTED THIN-FILM hemispherical
//        average specColor·F_avg (P2-D + the 2026-06 energy-compensation
//        fix: specColor is INSIDE the nonlinear Fms because the tinted
//        per-bounce reflectance specColor·F_avg compounds across bounces,
//        matching the single-scatter lobe specColor·R; ComputeFms is
//        nonlinear so specColor·ComputeFms(F_avg) ≠ ComputeFms(specColor·
//        F_avg)).  The test solves (A,B) from the best-conditioned thickness
//        pair (R and the tinted F_avg are not collinear — the film shifts the
//        average reflectance differently from the single-scatter one, so the
//        [R F_ms] 2×2 is non-singular), then PREDICTS the other two valueNMs.
//        This FAILS if the tail still used the substrate F_avg OR pulled
//        specColor outside the nonlinear Fms, so it validates the P2-D wiring
//        AND the tinted-average correction — match to ~1e-3 (the -ffast-math
//        reconstruction limit).  A dedicated specColor-varied subtest below
//        pins the tinted-average direction adversarially (new < old).
//      * Test B drives ScatterNM in thin-film AND conductor mode with the
//        SAME scripted sampler (⇒ identical half-vector, G2, G1, pSelect)
//        and compares the kray ratio to the oracle R_film/R_cond — the
//        geometric weight cancels, isolating the SINGLE-SCATTER R — match to
//        ~1e-16.  ScatterNM's reflection ray is a pure single-scatter lobe,
//        so this is the exact-R pin; valueNM (which SUMS single+multi) routes
//        the SAME single-scatter term, so the two agree there (the
//        HWSS-companion twin).
//      * Test D's additive invariant compares conductor mode to thin-film
//        mode with film index == air: the thin-film Airy then reduces
//        ALGEBRAICALLY to the bare air→substrate Fresnel, so both modes
//        run the identical downstream code and agree to ~1e-16 — proving
//        the conductor path is byte-identical (unperturbed by the new
//        branch) AND that the branch collapses correctly when the film
//        vanishes.
//
//    Assertions:
//      A. FULL SINGLE+MULTI MODEL — per (λ, geometry) cell, valueNM(d) ==
//         A·R(d) + B·F_ms(d) (A,B thickness-independent; F_ms from the
//         THIN-FILM F_avg, P2-D): solve A,B from a well-conditioned
//         thickness pair, predict the rest (~1e-3).  Validates the
//         multiscatter tail uses the thin-film hemispherical average AND
//         correct cosine/λ/stack/thickness argument passing.
//      B. TWIN CONSISTENCY (exact single-scatter R) — ScatterNM's
//         thin-film/conductor kray ratio equals the oracle R_film/R_cond to
//         ~1e-16 (the reflection ray is a pure single-scatter lobe, so this
//         is the exact-R pin).  GGXSPF does NOT override EvaluateKrayNM, so
//         HWSS companions route through valueNM's single-scatter term — the
//         two MUST agree (audit-by-bug-pattern.md).
//      C. RECIPROCITY — valueNM(wi→wo) ≈ valueNM(wo→wi) for the thin-film
//         lobe (symmetric NDF + height-correlated G2 + half-vector Fresnel).
//      D. ADDITIVE INVARIANT — conductor mode ≡ thin-film(film=air) mode to
//         FP precision (conductor path untouched; branch collapses on a
//         vanishing film); plus ThinFilm::ReflectanceConductor(film=air) ≡
//         Optics::CalculateConductorReflectance (pure-math bare limit).
//      E. RGB ALBEDO BASIS — a wavelength-INDEPENDENT reflectance integrates
//         to a NEUTRAL RGB (R≡const → R·(1,1,1)), NOT an illuminant-tinted
//         colour (the §8 white-normalisation), while a real interference
//         stack is chromatically tinted.
//      F. NULL FILM_EXTINCTION — the documented transparent default (k=0)
//         must not crash and must equal an explicit k=0 painter (own banner
//         above TestNullFilmExtinction).
//      G. TINTED MULTISCATTER ENERGY FIX (2026-06) — the Kulla-Conty tail
//         uses ComputeFms(specColor·F_avg), NOT specColor·ComputeFms(F_avg);
//         since ComputeFms is nonlinear the two differ for specColor<1 and
//         the correct (smaller) form prevents over-bright tinted rough
//         metals.  Adversarial: matches the tinted form, rejects the old
//         form by >5%, and is byte-identical at specColor==1 (own banner
//         above TestSpecColorInsideMultiscatter).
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

	// A canonical heat-tint stack: TiO2-like transparent film on a
	// titanium-like (absorbing) substrate.  Constant n,k across the band
	// (uniform painters), so the interference is driven purely by the
	// thickness/phase.
	const Scalar kFilmN   = 2.50;	// oxide n (TiO2-ish)
	const Scalar kFilmK   = 0.00;	// transparent oxide
	const Scalar kSubN    = 2.74;	// substrate n (Ti-ish)
	const Scalar kSubK    = 3.79;	// substrate k (absorbing)
	const Scalar kSpec    = 0.85;	// specular tint (scalar)

	// Build an RI whose incoming ray travels along rayDir (INTO the
	// surface) with geometric normal +Z.  Mirrors GGXFresnelModeTest.
	RayIntersectionGeometric MakeRI( const Vector3& rayDir )
	{
		Ray inRay( Point3( 0, 0, 1 ), rayDir );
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

	// A deterministic sampler replaying a fixed list of 1D draws, so we
	// steer GGXSPF::ScatterNM into a CHOSEN microfacet sample and get the
	// same half-vector across two SPF instances.  Beyond the script it
	// returns a constant tail.
	class ScriptedSampler : public ISampler
	{
		const Scalar*	seq;
		unsigned int	n;
		unsigned int	idx;
		Scalar			tail;
	public:
		ScriptedSampler( const Scalar* s, unsigned int count, Scalar tailVal )
			: seq( s ), n( count ), idx( 0 ), tail( tailVal ) {}

		Scalar Get1D()
		{
			if( idx < n ) return seq[idx++];
			return tail;
		}
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
		void StartStream( int /*streamIndex*/ ) {}
	};

	// Construct a thin-film GGXBRDF for a given film thickness + roughness.
	// Caller owns the returned BRDF (release()) and the painter set.
	struct Stack
	{
		UniformColorPainter*	diffuse;
		UniformColorPainter*	specular;
		UniformScalarPainter*	alphaX;
		UniformScalarPainter*	alphaY;
		UniformScalarPainter*	ior;
		UniformScalarPainter*	ext;
		UniformScalarPainter*	filmIor;
		UniformScalarPainter*	filmExt;
		UniformScalarPainter*	filmThk;

		Stack( Scalar alpha, Scalar filmN, Scalar filmK, Scalar filmThkNm )
		{
			diffuse  = new UniformColorPainter( RISEPel( 0.0, 0.0, 0.0 ) ); diffuse->addref();
			specular = new UniformColorPainter( RISEPel( kSpec, kSpec, kSpec ) ); specular->addref();
			alphaX   = new UniformScalarPainter( alpha );  alphaX->addref();
			alphaY   = new UniformScalarPainter( alpha );  alphaY->addref();
			ior      = new UniformScalarPainter( kSubN );  ior->addref();
			ext      = new UniformScalarPainter( kSubK );  ext->addref();
			filmIor  = new UniformScalarPainter( filmN );  filmIor->addref();
			filmExt  = new UniformScalarPainter( filmK );  filmExt->addref();
			filmThk  = new UniformScalarPainter( filmThkNm ); filmThk->addref();
		}
		~Stack()
		{
			diffuse->release(); specular->release();
			alphaX->release(); alphaY->release();
			ior->release(); ext->release();
			filmIor->release(); filmExt->release(); filmThk->release();
		}
		GGXBRDF* MakeThinFilmBRDF() const
		{
			GGXBRDF* b = new GGXBRDF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelThinFilmConductor, nullptr, filmIor, filmExt, filmThk );
			b->addref();
			return b;
		}
		GGXSPF* MakeThinFilmSPF() const
		{
			GGXSPF* s = new GGXSPF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelThinFilmConductor, nullptr, filmIor, filmExt, filmThk );
			s->addref();
			return s;
		}
		// Conductor twin: NO film slots (default nullptr) — exactly the
		// legacy call the additive invariant must leave untouched.
		GGXBRDF* MakeConductorBRDF() const
		{
			GGXBRDF* b = new GGXBRDF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelConductor );
			b->addref();
			return b;
		}
		GGXSPF* MakeConductorSPF() const
		{
			GGXSPF* s = new GGXSPF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelConductor );
			s->addref();
			return s;
		}
	};
}

// ============================================================
//  Test A: full single+multi model  valueNM(d) = A*R(d) + B*F_ms(d)
//          (A,B thickness-independent; F_ms uses the THIN-FILM F_avg;
//          solve A,B from a well-conditioned pair, predict the rest).
// ============================================================
static bool TestSpectralExactness()
{
	std::cout << "--- Test A: full single+multi model (valueNM = A*R(d) + B*F_ms(d)) ---\n";
	const bool startFail = s_fail;

	// The thin-film GGX valueNM is, per hero wavelength and FIXED geometry,
	//   valueNM(d) = A * R(d)  +  B * F_ms(d)
	// where A = specColor*specFactor and B = f_ms are BOTH thickness-
	// INDEPENDENT (same alpha, same half-vector across thickness),
	// R(d)  = ThinFilm::ReflectanceConductor (the single-scatter lobe), and
	// F_ms(d) = ComputeFms( specColor * ThinFilm::FresnelAvgConductor(d), Eavg )
	// is the Kulla-Conty multiscatter tail evaluated with the TINTED THIN-FILM
	// hemispherical average specColor*F_avg (P2-D + the 2026-06 energy fix:
	// specColor lives INSIDE the nonlinear Fms; see the header note).  With 4
	// thicknesses we have 4 equations in the 2 unknowns (A,B): per cell we
	// solve A,B from the BEST-CONDITIONED thickness pair (the [R F_ms] 2x2
	// must be non-singular -- R and the tinted F_avg are not collinear because
	// the film shifts the average reflectance differently from the single-
	// scatter reflectance), then PREDICT the remaining valueNMs and compare to
	// the library.  Because the multiscatter term carries the tinted thin-film
	// F_avg, this prediction would FAIL if the renderer still used the
	// substrate F_avg in the tail OR pulled specColor outside the nonlinear
	// Fms -- so it validates the P2-D wiring AND the tinted-average correction.
	// Tolerance ~1e-3 is the -ffast-math reconstruction limit (header note).
	//
	// Single-scatter R EXACTNESS (the old ratio's job) is now pinned to 1e-9
	// by Test B (ScatterNM's reflection ray is a pure single-scatter lobe).

	// Roughness 0.50: the multiscatter tail (which carries the thin-film
	// F_avg) is a HIGH-roughness correction, so the tail must carry real
	// weight for this test to discriminate thin-film F_avg from substrate
	// F_avg.  At alpha=0.50 a substrate-F_avg regression shows up as a ~13%
	// prediction error (vs the ~1e-3 fast-math reconstruction floor); at
	// alpha=0.10 the tail is too small and the signal collapses to the floor.
	const Scalar alpha = 0.50;
	const Scalar ds[4] = { 60.0, 160.0, 250.0, 310.0 };	// well-conditioned quartet
	Stack s0( alpha, kFilmN, kFilmK, ds[0] );
	Stack s1( alpha, kFilmN, kFilmK, ds[1] );
	Stack s2( alpha, kFilmN, kFilmK, ds[2] );
	Stack s3( alpha, kFilmN, kFilmK, ds[3] );
	GGXBRDF* b[4] = { s0.MakeThinFilmBRDF(), s1.MakeThinFilmBRDF(), s2.MakeThinFilmBRDF(), s3.MakeThinFilmBRDF() };

	// Eavg for the isotropic LUT (alphaEff = sqrt(alphaX*alphaY) = alpha here),
	// matching GGXBRDF::valueNM's multiscatter tail exactly.
	const Scalar Eavg = MicrofacetEnergyLUT::LookupEavgG2( alpha );

	const Scalar wavelengths[] = { 430.0, 500.0, 560.0, 620.0, 670.0 };
	const Scalar thetaIs[] = { 0.0, 0.4, 0.8 };

	double maxRel = 0.0;
	int compared = 0;
	int skippedIllCond = 0;
	double bestCondSeen = 0.0;
	const double kCondFloor = 0.05;	// require |det|/scale above this to solve

	for( int wq = 0; wq < 5; ++wq )
	{
		const Scalar nm = wavelengths[wq];
		for( int a = 0; a < 3; ++a )
		{
			const Vector3 v( sin( thetaIs[a] ), 0, cos( thetaIs[a] ) );	// light dir (wi)
			const Scalar to = 0.15;
			const Vector3 r( sin( to ) * cos( 1.0 ), sin( to ) * sin( 1.0 ), cos( to ) );	// view dir
			RayIntersectionGeometric ri = MakeRI( -r );

			const Vector3 h = Vector3Ops::Normalize( v + r );
			const Scalar cosWoH = r_max( Scalar( 0 ), Vector3Ops::Dot( r, h ) );

			// The NM path multiplies the lobe by specColor = GetColorNM (the
			// JH-uplifted spectral tint at nm), NOT kSpec — and the multiscatter
			// Fms is NONLINEAR in it, so the tail basis must use this exact value.
			const Scalar specColor = s0.specular->GetColorNM( ri, nm );

			double val[4], R[4], Fms[4];
			for( int k = 0; k < 4; ++k ) {
				val[k] = b[k]->valueNM( v, ri, nm );
				R[k]   = ThinFilm::ReflectanceConductor( cosWoH, nm, 1.0, 0.0, kFilmN, kFilmK, ds[k], kSubN, kSubK );
				const Scalar Favg = ThinFilm::FresnelAvgConductor( nm, 1.0, 0.0, kFilmN, kFilmK, ds[k], kSubN, kSubK );
				// Tinted average: specColor INSIDE the nonlinear Fms (2026-06 fix).
				// The solved B then comes out as f_ms (specColor no longer in B).
				Fms[k] = MicrofacetEnergyLUT::ComputeFms<Scalar>( specColor * Favg, Eavg );
			}

			// Pick the best-conditioned [R F_ms] 2x2 among the 4 thicknesses.
			int si = -1, sj = -1;
			double bestCond = 0.0;
			for( int i = 0; i < 4; ++i )
			for( int j = i + 1; j < 4; ++j ) {
				const double det = R[i] * Fms[j] - R[j] * Fms[i];
				const double scale = ( std::fabs( R[i] ) + std::fabs( R[j] ) ) * ( std::fabs( Fms[i] ) + std::fabs( Fms[j] ) );
				const double cond = ( scale > 0.0 ) ? std::fabs( det ) / scale : 0.0;
				if( cond > bestCond ) { bestCond = cond; si = i; sj = j; }
			}
			if( bestCond > bestCondSeen ) bestCondSeen = bestCond;
			if( si < 0 || bestCond < kCondFloor ) { ++skippedIllCond; continue; }

			// Solve [R_si F_si; R_sj F_sj] [A;B] = [val_si; val_sj] (Cramer).
			const double det = R[si] * Fms[sj] - R[sj] * Fms[si];
			const double A = ( val[si] * Fms[sj] - val[sj] * Fms[si] ) / det;
			const double B = ( R[si] * val[sj] - R[sj] * val[si] ) / det;

			// Predict the OTHER two thicknesses and compare to the library.
			for( int k = 0; k < 4; ++k ) {
				if( k == si || k == sj ) continue;
				const double predict = A * R[k] + B * Fms[k];
				const double rel = std::fabs( predict - val[k] ) / r_max( std::fabs( val[k] ), Scalar( 1e-9 ) );
				if( rel > maxRel ) maxRel = rel;
				++compared;
			}
		}
	}

	std::cout << "  compared=" << compared << " skippedIllCond=" << skippedIllCond
			  << " bestCond=" << std::fixed << std::setprecision( 3 ) << bestCondSeen
			  << " maxRelErr = " << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
	Check( compared >= 10, "full-model prediction exercised >=10 (lambda, geometry) cells" );
	Check( bestCondSeen > 0.10, "the [R F_ms] solve was well-conditioned (R, F_avg not collinear)" );
	Check( maxRel < 1e-3,
		"valueNM(d) == A*R(d) + B*F_ms(d) with THIN-FILM F_avg in the tail (predict-2-from-2)" );

	for( int k = 0; k < 4; ++k ) b[k]->release();
	return s_fail == startFail;
}

// DL-64 (2026-09-13) / P2-1 (2026-09-13 review follow-up): the
// specular/MS lobe-selection weight is the mode's actual hemispherical
// Fresnel-weighted albedo (GGXInterfaceFresnel::MeanNM) ONLY in
// eFresnelSchlickF0 mode -- where raw F0 can be exactly 0 despite real
// grazing energy.  eFresnelConductor and eFresnelThinFilmConductor keep
// the pre-DL-64 raw-tint weight (never the defect: a zero tint there
// legitimately zeroes the lobe, and paying MeanNM's LUT/Airy-quadrature
// cost on every Scatter()/Pdf() call bought nothing -- see
// docs/DEBT_LEDGER.md "Cost").  Consequently
// pSpecSelect is IDENTICAL between the TF/Cond twins again (both derive
// `ws` from the same raw tint sample), restoring the pre-DL-64 exact
// cancellation Test B originally relied on -- this helper mirrors
// GGXSPF::PdfNM's corrected formula so a future change to that formula
// is caught here too, even though the division below is now an
// identity in practice.
static Scalar ComputeGGXPSpecSelectNM(
	const RayIntersectionGeometric& ri,
	const Vector3& wi,
	const IPainter& diffusePainter,
	const IPainter& specularPainter,
	const IScalarPainter& iorPainter,
	const IScalarPainter& extPainter,
	const IScalarPainter* filmIor,
	const IScalarPainter* filmExt,
	const IScalarPainter* filmThk,
	const FresnelMode mode,
	const Scalar alphaEff,
	const Scalar nm )
{
	const GGXInterfaceFresnel interfaceFresnel{ ri, mode, specularPainter, iorPainter, extPainter, filmIor, filmExt, filmThk };
	const Scalar wd = GuardedGetColorNM( diffusePainter, ri, nm );
	const Scalar ws = (mode == eFresnelSchlickF0)
		? interfaceFresnel.MeanNM( nm )
		: GuardedGetColorNM( specularPainter, ri, nm );
	const Scalar cosWi = Vector3Ops::Dot( wi, ri.onb.w() );
	const Scalar wms = ws * ( Scalar(1.0) - MicrofacetEnergyLUT::LookupEssG2( cosWi, alphaEff ) );
	const Scalar total = wd + ws + wms;
	return (total > Scalar(1e-10)) ? ws / total : Scalar(0);
}

// ============================================================
//  Test B: ScatterNM ≡ valueNM thin-film term (twin consistency)
// ============================================================
static bool TestTwinConsistency()
{
	std::cout << "\n--- Test B: ScatterNM ≡ valueNM (twin / HWSS-companion consistency) ---\n";
	const bool startFail = s_fail;

	const Scalar alpha = 0.30;
	const Scalar thk   = 180.0;
	Stack stk( alpha, kFilmN, kFilmK, thk );
	GGXSPF* spfTF   = stk.MakeThinFilmSPF();
	GGXSPF* spfCond = stk.MakeConductorSPF();

	const Scalar wavelengths[] = { 450.0, 532.0, 610.0 };
	const Scalar thetaIs[] = { 0.2, 0.7, 1.1 };

	double maxRel = 0.0;
	int compared = 0;

	for( int wq = 0; wq < 3; ++wq )
	{
		const Scalar nm = wavelengths[wq];
		for( int a = 0; a < 3; ++a )
		{
			const Vector3 v( sin( thetaIs[a] ), 0, cos( thetaIs[a] ) );	// wi
			RayIntersectionGeometric ri = MakeRI( -v );

			// Force the specular lobe (uLobe=0.5 with wd≈0 ⇒ specular),
			// then drive the VNDF sample with two scripted draws.  Both
			// SPFs get the SAME draws ⇒ the SAME half-vector / G2 / G1 /
			// pSelect, so the kray ratio isolates R_film/R_cond.
			const Scalar draws[] = { 0.5, 0.37, 0.61 };
			ScriptedSampler sTF( draws, 3, 0.5 );
			ScriptedSampler sCond( draws, 3, 0.5 );

			ScatteredRayContainer scTF, scCond;
			IORStack iorTF( 1.0 ), iorCond( 1.0 );	// environment IOR (air); explicit ctor
			spfTF->ScatterNM( ri, sTF, nm, scTF, iorTF );
			spfCond->ScatterNM( ri, sCond, nm, scCond, iorCond );

			int iTF = -1, iCond = -1;
			for( unsigned int k = 0; k < scTF.Count(); ++k )
				if( scTF[k].type == ScatteredRay::eRayReflection ) { iTF = (int) k; break; }
			for( unsigned int k = 0; k < scCond.Count(); ++k )
				if( scCond[k].type == ScatteredRay::eRayReflection ) { iCond = (int) k; break; }
			if( iTF < 0 || iCond < 0 ) continue;

			const Scalar krayTF = scTF[iTF].krayNM;
			const Scalar krayCond = scCond[iCond].krayNM;
			if( krayCond < 1e-12 ) continue;

			// Half-vector from the (identical) sampled wo.
			const Vector3 wo = Vector3Ops::Normalize( scTF[iTF].ray.Dir() );
			const Vector3 h = Vector3Ops::Normalize( v + wo );
			const Scalar cosWoH = r_max( Scalar( 0 ), Vector3Ops::Dot( wo, h ) );
			const Scalar Rfilm = ThinFilm::ReflectanceConductor( cosWoH, nm, 1.0, 0.0, kFilmN, kFilmK, thk, kSubN, kSubK );
			const Scalar Rcond = Optics::CalculateConductorReflectance( ri.ray.Dir(), h, 1.0, kSubN, kSubK );
			if( Rcond < 1e-12 ) continue;

			// DL-64: pSpecSelect no longer cancels between the TF/Cond twins
			// (see ComputeGGXPSpecSelectNM above) -- divide each kray back
			// through its own pSpecSelect (recovering the shared
			// F*G2/G1wi term) before ratioing, so only the true
			// single-scatter Fresnel terms remain.
			const Scalar pSelTF = ComputeGGXPSpecSelectNM( ri, v, *stk.diffuse, *stk.specular, *stk.ior, *stk.ext,
				stk.filmIor, stk.filmExt, stk.filmThk, eFresnelThinFilmConductor, alpha, nm );
			const Scalar pSelCond = ComputeGGXPSpecSelectNM( ri, v, *stk.diffuse, *stk.specular, *stk.ior, *stk.ext,
				nullptr, nullptr, nullptr, eFresnelConductor, alpha, nm );
			if( pSelTF < 1e-12 || pSelCond < 1e-12 ) continue;

			const double gotRatio = ( krayTF * pSelTF ) / ( krayCond * pSelCond );	// (specColor*Rfilm*W)/(specColor*Rcond*W) = Rfilm/Rcond
			const double expRatio = Rfilm / Rcond;
			const double rel = std::fabs( gotRatio - expRatio ) / r_max( std::fabs( expRatio ), Scalar( 1e-9 ) );
			if( rel > maxRel ) maxRel = rel;
			++compared;
		}
	}

	std::cout << "  compared=" << compared << " maxRelErr(R_scatter vs oracle) = "
			  << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
	Check( compared >= 3, "twin test exercised ≥3 deterministic specular samples" );
	Check( maxRel < 1e-9,
		"ScatterNM thin-film R ≡ ThinFilm::ReflectanceConductor (== valueNM term via Test A)" );

	spfTF->release();
	spfCond->release();
	return s_fail == startFail;
}

// ============================================================
//  Test C: reciprocity of the thin-film lobe
// ============================================================
static bool TestReciprocity()
{
	std::cout << "\n--- Test C: thin-film BSDF reciprocity ---\n";
	const bool startFail = s_fail;

	const Scalar alpha = 0.25;
	Stack stk( alpha, kFilmN, kFilmK, 180.0 );
	GGXBRDF* brdf = stk.MakeThinFilmBRDF();

	RandomNumberGenerator rng;
	const int N = 2048;
	const Scalar nm = 560.0;
	double maxRel = 0.0;
	int valid = 0;

	for( int i = 0; i < N; ++i )
	{
		const Scalar t1 = acos( 1.0 - rng.CanonicalRandom() * 0.9 );
		const Scalar p1 = rng.CanonicalRandom() * TWO_PI;
		const Vector3 wi( sin( t1 ) * cos( p1 ), sin( t1 ) * sin( p1 ), cos( t1 ) );

		const Scalar t2 = acos( 1.0 - rng.CanonicalRandom() * 0.9 );
		const Scalar p2 = rng.CanonicalRandom() * TWO_PI;
		const Vector3 wo( sin( t2 ) * cos( p2 ), sin( t2 ) * sin( p2 ), cos( t2 ) );

		RayIntersectionGeometric riF = MakeRI( -wo );
		const Scalar f1 = brdf->valueNM( wi, riF, nm );
		RayIntersectionGeometric riR = MakeRI( -wi );
		const Scalar f2 = brdf->valueNM( wo, riR, nm );

		if( f1 < 1e-8 && f2 < 1e-8 ) continue;
		const Scalar denom = r_max( r_max( f1, f2 ), Scalar( 1e-10 ) );
		const double rel = std::fabs( f1 - f2 ) / denom;
		if( rel > maxRel ) maxRel = rel;
		++valid;
	}

	std::cout << "  valid=" << valid << " maxRelErr = " << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
	Check( valid > 100, "reciprocity exercised enough samples" );
	Check( maxRel < 1e-6, "valueNM(wi→wo) ≡ valueNM(wo→wi) for thin-film lobe" );

	brdf->release();
	return s_fail == startFail;
}

// ============================================================
//  Test D: ADDITIVE INVARIANT — conductor mode byte-identical;
//          thin-film(film=air) collapses to conductor.
// ============================================================
static bool TestAdditiveInvariant()
{
	std::cout << "\n--- Test D: additive invariant (conductor untouched; film=air ≡ conductor) ---\n";
	const bool startFail = s_fail;

	// (1) PURE-MATH bare limit: ThinFilm::ReflectanceConductor with film
	//     index == air MUST equal Optics::CalculateConductorReflectance for
	//     every angle/wavelength (the air→air→substrate stack is the bare
	//     air→substrate interface).  No BRDF, no fast-math drift.
	{
		double maxRel = 0.0;
		const Scalar nms[] = { 430.0, 555.0, 660.0 };
		for( int w = 0; w < 3; ++w )
		for( int a = 0; a < 6; ++a )
		{
			const Scalar nm = nms[w];
			const Scalar cosI = 0.05 + a * ( 0.95 / 5.0 );
			const Vector3 n( 0, 0, 1 );
			const Vector3 vDir( sqrt( r_max( Scalar( 0 ), 1.0 - cosI * cosI ) ), 0, -cosI );	// dot(vDir,n) = -cosI
			const Scalar Rcond = Optics::CalculateConductorReflectance<Scalar>( vDir, n, 1.0, kSubN, kSubK );
			const Scalar Rfilm = ThinFilm::ReflectanceConductor( cosI, nm, 1.0, 0.0, /*film=air*/ 1.0, 0.0, 180.0, kSubN, kSubK );
			const double rel = std::fabs( Rfilm - Rcond ) / r_max( std::fabs( Rcond ), Scalar( 1e-12 ) );
			if( rel > maxRel ) maxRel = rel;
		}
		std::cout << "  ThinFilm(film=air) ≡ Optics  maxRelErr = " << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
		Check( maxRel < 1e-12, "ThinFilm::ReflectanceConductor(film=air) ≡ Optics::CalculateConductorReflectance" );
	}

	// (2) BRDF additive invariant: conductor mode ≡ thin-film(film=air)
	//     mode.  Both build the same downstream specFactor + Kulla-Conty
	//     terms; the thin-film Airy reduces algebraically to the conductor
	//     Fresnel when the film vanishes, so they execute equivalent code
	//     and match to FP precision under fast-math.  This simultaneously
	//     proves the conductor path is UNPERTURBED by the new branch.
	{
		const Scalar alpha = 0.20;
		Stack stk( alpha, /*film=air*/ 1.0, 0.0, 180.0 );
		GGXBRDF* tfAir = stk.MakeThinFilmBRDF();
		GGXBRDF* cond  = stk.MakeConductorBRDF();

		const Scalar wavelengths[] = { 480.0, 555.0, 640.0 };
		const Scalar thetaIs[] = { 0.0, 0.5, 1.0 };
		const Scalar thetaOs[] = { 0.2, 0.6, 1.1 };

		double maxRel = 0.0;
		for( int wq = 0; wq < 3; ++wq )
		{
			const Scalar nm = wavelengths[wq];
			for( int a = 0; a < 3; ++a )
			for( int b = 0; b < 3; ++b )
			{
				const Vector3 v( sin( thetaIs[a] ), 0, cos( thetaIs[a] ) );
				const Vector3 r( sin( thetaOs[b] ) * cos( 0.7 ), sin( thetaOs[b] ) * sin( 0.7 ), cos( thetaOs[b] ) );
				RayIntersectionGeometric ri = MakeRI( -r );
				const Scalar a_tf = tfAir->valueNM( v, ri, nm );
				const Scalar a_c  = cond->valueNM( v, ri, nm );
				const double rel = std::fabs( a_tf - a_c ) / r_max( std::fabs( a_c ), Scalar( 1e-12 ) );
				if( rel > maxRel ) maxRel = rel;
			}
		}
		std::cout << "  conductor ≡ thinfilm(film=air)  maxRelErr = " << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
		Check( maxRel < 1e-12, "eFresnelConductor ≡ eFresnelThinFilmConductor(film=air) — conductor path byte-identical" );

		tfAir->release();
		cond->release();
	}

	// (3) The RGB path: conductor value() ≡ thin-film(film=air) value() to
	//     INTEGRATION accuracy, not FP precision.  Unlike the spectral path
	//     (which evaluates R per hero wavelength), the RGB thin-film path is
	//     a 32-sample albedo-basis SPECTRAL INTEGRAL of R(λ) (§8), while the
	//     conductor RGB path is the closed-form per-channel Fresnel.  For a
	//     vanishing film both describe the SAME air→substrate reflectance,
	//     so they must agree to the integral's quadrature error (~1e-4) —
	//     this confirms the RGB thin-film preview is a faithful rendering of
	//     the same physical reflectance, and that the (textually unchanged)
	//     RGB conductor branch still produces the right answer.  The
	//     byte-identical additive guarantee is carried by the SPECTRAL path
	//     above (3e-16); the RGB path is preview-grade by design.
	{
		const Scalar alpha = 0.18;
		Stack stk( alpha, /*film=air*/ 1.0, 0.0, 150.0 );
		GGXBRDF* tfAir = stk.MakeThinFilmBRDF();
		GGXBRDF* cond  = stk.MakeConductorBRDF();

		const Scalar thetaIs[] = { 0.0, 0.5, 1.0 };
		const Scalar thetaOs[] = { 0.2, 0.6, 1.1 };
		double maxRel = 0.0;
		for( int a = 0; a < 3; ++a )
		for( int b = 0; b < 3; ++b )
		{
			const Vector3 v( sin( thetaIs[a] ), 0, cos( thetaIs[a] ) );
			const Vector3 r( sin( thetaOs[b] ) * cos( 0.7 ), sin( thetaOs[b] ) * sin( 0.7 ), cos( thetaOs[b] ) );
			RayIntersectionGeometric ri = MakeRI( -r );
			const RISEPel a_tf = tfAir->value( v, ri );
			const RISEPel a_c  = cond->value( v, ri );
			const Scalar d = fabs( a_tf.r - a_c.r ) + fabs( a_tf.g - a_c.g ) + fabs( a_tf.b - a_c.b );
			const Scalar mag = r_max( ColorMath::MaxValue( a_c ), Scalar( 1e-12 ) );
			const double rel = d / mag;
			if( rel > maxRel ) maxRel = rel;
		}
		std::cout << "  RGB conductor ≈ thinfilm(film=air)  maxRelErr = " << std::scientific << std::setprecision( 3 ) << maxRel << "\n";
		Check( maxRel < 1e-3, "RGB value() conductor ≈ thinfilm(film=air) to integration accuracy (preview-grade)" );

		tfAir->release();
		cond->release();
	}

	return s_fail == startFail;
}

// ============================================================
//  Test E: RGB albedo-basis normalisation is illuminant-independent
// ============================================================
static bool TestRGBAlbedoBasis()
{
	std::cout << "\n--- Test E: RGB albedo-basis (R≡const → neutral; interference → tinted) ---\n";
	const bool startFail = s_fail;

	// A wavelength-INDEPENDENT reflectance MUST integrate to a NEUTRAL RGB
	// (no chromatic tint), because the white-normalisation maps R≡const to
	// const·(white point) → neutral Rec.709.  We realise a flat R(λ) with a
	// constant-n,k substrate and NO film (film index == air): the Airy then
	// returns the (wavelength-independent, constant-n,k) conductor
	// reflectance at every λ.
	{
		const RISEPel rgb = ThinFilm::ReflectanceConductorRGB(
			1.0, 1.0, 0.0, /*film=air*/ 1.0, 0.0, 100.0, kSubN, kSubK );
		const Scalar mx = r_max( r_max( rgb.r, rgb.g ), rgb.b );
		const Scalar mn = r_min( r_min( rgb.r, rgb.g ), rgb.b );
		const Scalar spread = ( mx > 1e-9 ) ? ( mx - mn ) / mx : 0.0;
		std::cout << "  const-R stack RGB = (" << std::fixed << std::setprecision( 5 )
				  << rgb.r << ", " << rgb.g << ", " << rgb.b << ")  spread=" << spread << "\n";
		Check( spread < 5e-3, "wavelength-independent reflectance → NEUTRAL RGB (no illuminant tint)" );

		// Magnitude: the neutral RGB luma equals the λ-independent
		// conductor reflectance at the same cosine.
		const Scalar Rcond = Optics::CalculateConductorReflectance<Scalar>(
			Vector3( 0, 0, -1 ), Vector3( 0, 0, 1 ), 1.0, kSubN, kSubK );	// cos=1
		const Scalar luma = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
		const double rel = std::fabs( luma - Rcond ) / r_max( Rcond, Scalar( 1e-9 ) );
		std::cout << "  albedo-basis luma=" << std::fixed << std::setprecision( 5 ) << luma
				  << " vs conductor R=" << Rcond << " relErr=" << std::scientific << std::setprecision( 3 ) << rel << "\n";
		Check( rel < 1e-2, "albedo-basis magnitude matches the λ-independent conductor reflectance" );
	}

	// A REAL interference stack (transparent oxide on metal) MUST be
	// chromatically TINTED — the whole point of thin-film.  This guards
	// against an over-aggressive "neutralisation" that would also flatten
	// genuine iridescence.
	{
		const RISEPel rgb = ThinFilm::ReflectanceConductorRGB(
			1.0, 1.0, 0.0, kFilmN, kFilmK, 180.0, kSubN, kSubK );
		const Scalar mx = r_max( r_max( rgb.r, rgb.g ), rgb.b );
		const Scalar mn = r_min( r_min( rgb.r, rgb.g ), rgb.b );
		const Scalar spread = ( mx > 1e-9 ) ? ( mx - mn ) / mx : 0.0;
		std::cout << "  180nm TiO2/Ti RGB = (" << std::fixed << std::setprecision( 5 )
				  << rgb.r << ", " << rgb.g << ", " << rgb.b << ")  spread=" << spread << "\n";
		Check( spread > 0.05, "a real interference stack produces a chromatically TINTED RGB" );
	}

	return s_fail == startFail;
}

// ============================================================
//  Main
// ============================================================
//////////////////////////////////////////////////////////////////////
//  Test F: null film_extinction is the documented transparent default
//  (k = 0) and MUST NOT crash.  Regression for the round-1 adversarial P1:
//  the BSDF dereferenced pFilmExtinction unconditionally at 9 sites, so
//  omitting film_extinction (parser-/API-supported, IJob.h doc) segfaulted
//  on the first shade.  A null-film_extinction thin-film BRDF/SPF must (a)
//  evaluate FINITE on value()/valueNM()/albedo()/Scatter()/ScatterNM()
//  without crashing, and (b) equal an explicit k=0 painter on value/valueNM.
//////////////////////////////////////////////////////////////////////
static bool TestNullFilmExtinction()
{
	std::cout << "--- Test F: null film_extinction == explicit k=0, no crash ---\n";
	const int startFail = s_fail;
	
	Stack s( 0.20, kFilmN, /*filmK=*/Scalar( 0 ), Scalar( 150 ) );   // explicit-0 reference
	GGXBRDF* bRef = s.MakeThinFilmBRDF();   // film_extinction = UniformScalarPainter(0)
	// Null-film_extinction twins (the omitted-slot case):
	GGXBRDF* bNull = new GGXBRDF( *s.diffuse, *s.specular, *s.alphaX, *s.alphaY, *s.ior, *s.ext,
		eFresnelThinFilmConductor, nullptr, s.filmIor, /*film_extinction=*/nullptr, s.filmThk );
	bNull->addref();
	GGXSPF* spfNull = new GGXSPF( *s.diffuse, *s.specular, *s.alphaX, *s.alphaY, *s.ior, *s.ext,
		eFresnelThinFilmConductor, nullptr, s.filmIor, /*film_extinction=*/nullptr, s.filmThk );
	spfNull->addref();
	
	const Vector3 v( std::sin( Scalar( 0.5 ) ), Scalar( 0 ), std::cos( Scalar( 0.5 ) ) );
	const Scalar to = Scalar( 0.2 );
	const Vector3 r( std::sin( to ) * std::cos( Scalar( 1 ) ), std::sin( to ) * std::sin( Scalar( 1 ) ), std::cos( to ) );
	RayIntersectionGeometric ri = MakeRI( -r );
	
	// (a) NM path (GGXBRDF sites 352/393): finite + null == explicit-0.
	double maxRelNM = 0.0;
	const Scalar nms[] = { Scalar( 450 ), Scalar( 550 ), Scalar( 650 ) };
	for( int i = 0; i < 3; ++i ) {
		const Scalar a = bRef->valueNM( v, ri, nms[i] );
		const Scalar b = bNull->valueNM( v, ri, nms[i] );   // MUST NOT crash
		Check( std::isfinite( b ), "null-ext valueNM finite" );
		maxRelNM = std::max( maxRelNM, std::fabs( a - b ) / r_max( std::fabs( a ), Scalar( 1e-12 ) ) );
	}
	Check( maxRelNM < 1e-12, "null film_extinction valueNM == explicit k=0 (NM single+multi)" );
	
	// (b) RGB value() (GGXBRDF sites 200/249): finite + null == explicit-0.
	const RISEPel ca = bRef->value( v, ri );
	const RISEPel cb = bNull->value( v, ri );   // MUST NOT crash
	Check( std::isfinite( cb.r ) && std::isfinite( cb.g ) && std::isfinite( cb.b ), "null-ext value() finite" );
	double maxRelRGB = std::fabs( ca.r - cb.r ) / r_max( std::fabs( ca.r ), Scalar( 1e-12 ) );
	maxRelRGB = std::max( maxRelRGB, std::fabs( ca.g - cb.g ) / r_max( std::fabs( ca.g ), Scalar( 1e-12 ) ) );
	maxRelRGB = std::max( maxRelRGB, std::fabs( ca.b - cb.b ) / r_max( std::fabs( ca.b ), Scalar( 1e-12 ) ) );
	Check( maxRelRGB < 1e-9, "null film_extinction value() == explicit k=0 (RGB single+multi)" );
	
	// (c) albedo() AOV (GGXBRDF site 460): finite, no crash.
	const RISEPel alb = bNull->albedo( ri );
	Check( std::isfinite( alb.r ) && std::isfinite( alb.g ) && std::isfinite( alb.b ), "null-ext albedo() finite" );
	
	// (d) SPF Scatter()/ScatterNM() (GGXSPF sites 240/332/484/565): no crash.
	const Scalar script[] = { Scalar( 0.4 ), Scalar( 0.6 ), Scalar( 0.4 ), Scalar( 0.6 ), Scalar( 0.4 ), Scalar( 0.6 ) };
	{
		ScriptedSampler smp( script, 6, Scalar( 0.5 ) );
		ScatteredRayContainer sc;
		IORStack ist( Scalar( 1 ) );
		spfNull->ScatterNM( ri, smp, Scalar( 550 ), sc, ist );   // MUST NOT crash
	}
	{
		ScriptedSampler smp( script, 6, Scalar( 0.5 ) );
		ScatteredRayContainer sc;
		IORStack ist( Scalar( 1 ) );
		spfNull->Scatter( ri, smp, sc, ist );   // MUST NOT crash
	}
	Check( true, "null-ext Scatter/ScatterNM did not crash" );
	
	bRef->release(); bNull->release(); spfNull->release();
	return s_fail == startFail;
}

// ============================================================
//  Test G: specColor-INSIDE the Kulla-Conty multiscatter Fms
//          (the 2026-06 tinted energy-compensation fix).
// ============================================================
//  The multiscatter tail models a geometric series of bounces, each
//  attenuated by the per-bounce reflectance.  For a TINTED lobe that
//  reflectance is specColor*F_avg (the tint compounds across bounces),
//  and ComputeFms is NONLINEAR in its argument, so the tail must be
//      ComputeFms(specColor*F_avg, Eavg) * f_ms          (NEW, correct)
//  NOT
//      specColor * ComputeFms(F_avg, Eavg) * f_ms        (OLD, over-bright)
//  These are EQUAL only at specColor==1 (ComputeFms(1*F)==1*ComputeFms(F)),
//  and the OLD form is strictly LARGER for specColor<1 (tinted) because
//  Fms(s*F) = (s*F)^2*Eavg/(1-s*F*(1-Eavg)) is sub-linear in s.
//
//  Isolation: at a FIXED geometry, valueNM = singleScatter + multiScatter,
//  where singleScatter = specColor*R*specFactor (R the EXACT thin-film
//  single-scatter reflectance, pinned by Test B; specFactor = D*G2/(4 nv nr)
//  recomputed through the SAME onb the library uses).  Subtract the
//  reconstructed single-scatter from the library valueNM to recover the
//  multiscatter term, then compare to NEW vs OLD.  Run base tint rs in
//  {0.25,0.5,1.0} at one rough alpha + one thickness.  IMPORTANT: the NM
//  shading path multiplies by specColor = pSpecular->GetColorNM (the
//  JH-uplifted spectral value of the RGB tint, NONLINEAR in rs), so the
//  test queries that exact specColor and uses it in BOTH the single-scatter
//  reconstruction and the NEW/OLD formulas.  Assert (a) multi ≈ NEW tightly
//  for every rs, (b) multi ≠ OLD for rs<1 (the test has TEETH — it would
//  catch the pre-fix code), (c) NEW ≈ OLD ≈ measured for rs≈1 (untinted is
//  unchanged), and (d) the physics direction NEW < OLD for rs<1 (tinted
//  multiscatter DECREASES).
static bool TestSpecColorInsideMultiscatter()
{
	std::cout << "\n--- Test G: specColor INSIDE Kulla-Conty Fms (tinted energy fix) ---\n";
	const bool startFail = s_fail;

	const Scalar alpha = 0.50;	// rough — the multiscatter tail carries real weight
	const Scalar thk   = 180.0;
	const Scalar nm    = 560.0;
	const Scalar Eavg  = MicrofacetEnergyLUT::LookupEavgG2( alpha );

	// Fixed geometry (same family as Test A: a small-angle view, moderate wi).
	const Vector3 v( sin( Scalar( 0.4 ) ), 0, cos( Scalar( 0.4 ) ) );	// wi (light)
	const Scalar to = 0.15;
	const Vector3 r( sin( to ) * cos( 1.0 ), sin( to ) * sin( 1.0 ), cos( to ) );	// view dir
	RayIntersectionGeometric ri = MakeRI( -r );

	// Recompute specFactor EXACTLY as valueNM does, projecting through the
	// SAME onb (ri.onb was CreateFromW(+Z); no anisotropy rotation here so
	// effOnb == ri.onb).  alpha is isotropic so alphaX==alphaY==alpha.
	const OrthonormalBasis3D& onb = ri.onb;
	const Vector3 n = onb.w();
	const Scalar nr = Vector3Ops::Dot( n, r );
	const Scalar nv = Vector3Ops::Dot( n, v );
	const Vector3 h = Vector3Ops::Normalize( v + r );
	const Vector3 h_local( Vector3Ops::Dot( h, onb.u() ), Vector3Ops::Dot( h, onb.v() ), Vector3Ops::Dot( h, onb.w() ) );
	const Vector3 wi_local( Vector3Ops::Dot( v, onb.u() ), Vector3Ops::Dot( v, onb.v() ), Vector3Ops::Dot( v, onb.w() ) );
	const Vector3 wo_local( Vector3Ops::Dot( r, onb.u() ), Vector3Ops::Dot( r, onb.v() ), Vector3Ops::Dot( r, onb.w() ) );
	const Scalar D  = MicrofacetUtils::GGX_D_Aniso<Scalar>( alpha, alpha, h_local );
	const Scalar G2 = MicrofacetUtils::GGX_G2_Aniso( alpha, alpha, wi_local, wo_local );
	const Scalar specFactor = D * G2 / ( 4.0 * nv * nr );

	// Single-scatter reflectance (exact thin-film Airy; cosWoH = dot(r,h)).
	const Scalar cosWoH = r_max( Scalar( 0 ), Vector3Ops::Dot( r, h ) );
	const Scalar Rfilm  = ThinFilm::ReflectanceConductor( cosWoH, nm, 1.0, 0.0, kFilmN, kFilmK, thk, kSubN, kSubK );

	// Thin-film hemispherical F_avg feeding the multiscatter tail.
	const Scalar Favg = ThinFilm::FresnelAvgConductor( nm, 1.0, 0.0, kFilmN, kFilmK, thk, kSubN, kSubK );

	// f_ms = (1-Ess_o)(1-Ess_i)/(PI(1-Eavg)); valueNM ADDS F_ms * f_ms.
	const Scalar Ess_o = MicrofacetEnergyLUT::LookupEssG2( nr, alpha );
	const Scalar Ess_i = MicrofacetEnergyLUT::LookupEssG2( nv, alpha );
	const Scalar f_ms  = ( 1.0 - Ess_o ) * ( 1.0 - Ess_i ) / ( PI * ( 1.0 - Eavg ) );

	const Scalar rsList[] = { 0.25, 0.5, 1.0 };
	double maxRelNew = 0.0;	// worst FULL-model rel err (full vs single+NEW multi)
	int    teethCount = 0;	// rs<1 cells whose measured multi is FAR from OLD
	int    rsLt1Count = 0;	// total rs<1 cells
	bool   identityRs1 = false;	// at rs≈1, NEW ≈ OLD ≈ measured
	bool   directionOk = true;	// NEW < OLD for rs<1

	for( int q = 0; q < 3; ++q )
	{
		const Scalar rs = rsList[q];

		// Build a thin-film GGXBRDF with this base specular tint (rs) — uniform
		// stack.  NOTE: the NM shading path reads pSpecular->GetColorNM, which
		// is the JH-uplifted spectral value of the RGB tint at nm, NOT rs
		// itself (and it is NONLINEAR in rs — uplift(0.25·white) ≠ 0.25·uplift
		// (white)).  We must therefore drive BOTH the single-scatter
		// reconstruction AND the NEW/OLD formulas with the SAME specColor the
		// library sees (queried below), or the reconstruction is inconsistent.
		UniformColorPainter*  diffuse  = new UniformColorPainter( RISEPel( 0, 0, 0 ) ); diffuse->addref();
		UniformColorPainter*  specular = new UniformColorPainter( RISEPel( rs, rs, rs ) ); specular->addref();
		UniformScalarPainter* aX = new UniformScalarPainter( alpha ); aX->addref();
		UniformScalarPainter* aY = new UniformScalarPainter( alpha ); aY->addref();
		UniformScalarPainter* ior = new UniformScalarPainter( kSubN ); ior->addref();
		UniformScalarPainter* ext = new UniformScalarPainter( kSubK ); ext->addref();
		UniformScalarPainter* fIor = new UniformScalarPainter( kFilmN ); fIor->addref();
		UniformScalarPainter* fExt = new UniformScalarPainter( kFilmK ); fExt->addref();
		UniformScalarPainter* fThk = new UniformScalarPainter( thk ); fThk->addref();
		GGXBRDF* brdf = new GGXBRDF( *diffuse, *specular, *aX, *aY, *ior, *ext,
			eFresnelThinFilmConductor, nullptr, fIor, fExt, fThk );
		brdf->addref();

		// The EXACT per-λ specColor the library multiplies into the lobe.
		const Scalar specColor = specular->GetColorNM( ri, nm );

		const Scalar full = brdf->valueNM( v, ri, nm );

		// Isolate the multiscatter term: subtract the reconstructed
		// single-scatter lobe specColor*Rfilm*specFactor (specColor == the
		// uplifted value, matching the library's single-scatter exactly).
		const Scalar singleScatter = specColor * Rfilm * specFactor;
		const Scalar multi = full - singleScatter;

		// NEW (correct): specColor INSIDE the nonlinear Fms.
		const Scalar fmsNew = MicrofacetEnergyLUT::ComputeFms<Scalar>( specColor * Favg, Eavg );
		const Scalar multiNew = fmsNew * f_ms;
		// OLD (buggy): specColor pulled OUTSIDE the nonlinear Fms.
		const Scalar fmsOld = MicrofacetEnergyLUT::ComputeFms<Scalar>( Favg, Eavg );
		const Scalar multiOld = specColor * fmsOld * f_ms;

		// (1) STRONG correctness pin, measured on the FULL valueNM (so the
		//     single-scatter subtraction does NOT amplify fast-math noise):
		//     full == singleScatter + multiNew to the fast-math floor.
		const Scalar predFullNew = singleScatter + multiNew;
		const double relFullNew  = std::fabs( full - predFullNew ) / r_max( std::fabs( full ), Scalar( 1e-12 ) );
		if( relFullNew > maxRelNew ) maxRelNew = relFullNew;

		// (2) TEETH, measured on the ISOLATED multiscatter term (single-scatter
		//     subtracted): how far the measured tail sits from the OLD formula.
		const double relMultiNew = std::fabs( multi - multiNew ) / r_max( std::fabs( multiNew ), Scalar( 1e-12 ) );
		const double relMultiOld = std::fabs( multi - multiOld ) / r_max( std::fabs( multiOld ), Scalar( 1e-12 ) );

		std::cout << "  rs=" << std::fixed << std::setprecision( 2 ) << rs
				  << " specColor(560nm)=" << std::setprecision( 4 ) << specColor
				  << "  full=" << std::scientific << std::setprecision( 4 ) << full
				  << " (relFullNew " << relFullNew << ")"
				  << "  multi=" << multi << "  NEW=" << multiNew << " (rel " << relMultiNew << ")"
				  << "  OLD=" << multiOld << " (rel " << relMultiOld << ")\n";

		if( rs < 0.999 ) {
			++rsLt1Count;
			// Teeth: the measured (isolated) multiscatter must be FAR from the
			// OLD formula (the test would have FAILED against the pre-fix
			// renderer).  The OLD/NEW gap grows as specColor shrinks — require
			// the measured tail to sit >5% away from OLD AND much closer to NEW.
			if( relMultiOld > 0.05 && relMultiNew < relMultiOld * 0.25 ) ++teethCount;
			// Physics direction: tinted multiscatter DECREASES (NEW < OLD).
			if( !( multiNew < multiOld ) ) directionOk = false;
		} else {
			// (Near-)untinted: ComputeFms(s*F) -> s*ComputeFms(F) as s->1, so
			// NEW and OLD converge; assert they agree (specColor≈1) — this is
			// the "rs=1 unchanged" guarantee that the fix is byte-identical on
			// white materials.
			const double relNewOld = std::fabs( multiNew - multiOld ) / r_max( std::fabs( multiNew ), Scalar( 1e-12 ) );
			identityRs1 = ( relNewOld < 1e-2 ) && ( relMultiNew < 1.5e-2 );
		}

		brdf->release();
		diffuse->release(); specular->release(); aX->release(); aY->release();
		ior->release(); ext->release(); fIor->release(); fExt->release(); fThk->release();
	}

	// The STRONG correctness pin is measured on the FULL valueNM (single +
	// NEW multi), where the single-scatter is NOT subtracted, so it holds to
	// the ~1e-3 -ffast-math reconstruction floor (header methodology note).
	Check( maxRelNew < 3e-3,
		"valueNM == singleScatter + ComputeFms(specColor*F_avg)*f_ms for all rs (full-model fast-math floor)" );
	Check( teethCount == rsLt1Count && rsLt1Count >= 2,
		"the subtest has TEETH: isolated multiscatter is >5% from OLD specColor*ComputeFms(F_avg) and >=4x closer to NEW, for every rs<1" );
	Check( directionOk,
		"physics direction: tinted multiscatter DECREASES (NEW < OLD) for rs<1" );
	Check( identityRs1,
		"(near-)untinted (rs≈1) multiscatter unchanged: NEW ≈ OLD ≈ measured" );

	return s_fail == startFail;
}

int Run()
{
	std::cout << "=== Thin-Film GGX BRDF/SPF Test ===\n";
	GlobalLog();	// initialize the global log

	TestSpectralExactness();
	TestTwinConsistency();
	TestReciprocity();
	TestAdditiveInvariant();
	TestRGBAlbedoBasis();
	TestNullFilmExtinction();
	TestSpecColorInsideMultiscatter();

	std::cout << "\n=== ThinFilmBRDFTest: " << s_pass << " passed, " << s_fail << " failed ===\n";
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_ThinFilmBRDFTest

// ============================================================================
//  Sub-suite: ThinFilmIntrospectionTest (from ThinFilmIntrospectionTest.cpp)
// ============================================================================
namespace Suite_ThinFilmIntrospectionTest {
//////////////////////////////////////////////////////////////////////
//
//  ThinFilmIntrospectionTest.cpp - Verifies the MaterialIntrospection
//    (GUI / Blender / SceneEditor property-panel chokepoint) surfaces a
//    thin-film GGX material's defining FILM slots — film_ior,
//    film_extinction, film_thickness — and the read-only fresnel_mode
//    row, so the iridescent tint is viewable and editable.
//
//    Closes the round-2 adversarial P2 (the thin-film Fresnel mode added
//    three IScalarPainter slots that MaterialIntrospection did not
//    expose; film thickness — the parameter that defines the colour —
//    was neither viewable nor editable in any editor).
//
//    Construction mirrors ThinFilmBRDFTest's Stack: GGXMaterial is built
//    DIRECTLY with UniformScalarPainter film/substrate slots.
//    MaterialIntrospection::Inspect is called with NULL painter managers
//    (the default-arg path) — the slot rows still appear by NAME (they
//    surface as read-only "(unregistered scalar_painter)" when the
//    manager can't reverse-look-up the binding), which is all this test
//    asserts.
//
//    Assertions:
//      A. PRESENCE — a thinfilm GGXMaterial's Inspect rows include
//         film_ior / film_extinction / film_thickness AND a read-only
//         fresnel_mode == "thinfilm".
//      B. ABSENCE  — a plain CONDUCTOR GGXMaterial yields NO film_* rows
//         (the slots are null in that mode); fresnel_mode == "conductor".
//      C. NULL film_extinction — a thinfilm material constructed with
//         film_extinction == nullptr (the documented transparent k=0
//         default) yields film_ior + film_thickness but NO
//         film_extinction row, and does NOT crash.
//      D. EDITABLE ROUND-TRIP — GetSlot("film_thickness") resolves to the
//         bound scalar painter; SetSlot("film_thickness", newPainter)
//         rebinds and GetFilmThickness() on BOTH the material's BRDF and
//         SPF (read-back via the material) reflects the new binding —
//         proving the rebind hit both sub-objects in lockstep.
//      E. SETSLOT GUARDS — SetSlot on a film slot rejects a null /
//         wrong-pipe binding; GetSlot("film_extinction") on the
//         null-extinction material reports Kind::None (no malformed ref).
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

	bool RowExists( const std::vector<CameraProperty>& rows, const char* name )
	{
		for( const auto& r : rows ) {
			if( std::strcmp( r.name.c_str(), name ) == 0 ) return true;
		}
		return false;
	}

	// Returns the value string of a named row, or "" if absent.
	std::string RowValue( const std::vector<CameraProperty>& rows, const char* name )
	{
		for( const auto& r : rows ) {
			if( std::strcmp( r.name.c_str(), name ) == 0 ) return std::string( r.value.c_str() );
		}
		return std::string();
	}

	bool RowEditable( const std::vector<CameraProperty>& rows, const char* name )
	{
		for( const auto& r : rows ) {
			if( std::strcmp( r.name.c_str(), name ) == 0 ) return r.editable;
		}
		return false;
	}

	// Canonical heat-tint stack values (mirrors ThinFilmBRDFTest).
	const Scalar kFilmN = 2.50;
	const Scalar kFilmK = 0.10;	// non-zero so the explicit film_extinction is meaningful
	const Scalar kSubN  = 2.74;
	const Scalar kSubK  = 3.79;

	// A bag of painters + the GGXMaterial built from them.  Owns every
	// painter (addref in ctor, release in dtor) and the material.  The
	// `withFilmExt` flag drives the null-film_extinction (transparent
	// k=0 default) case.
	struct ThinFilmMat
	{
		UniformColorPainter*	diffuse;
		UniformColorPainter*	specular;
		UniformScalarPainter*	alphaX;
		UniformScalarPainter*	alphaY;
		UniformScalarPainter*	ior;
		UniformScalarPainter*	ext;
		UniformScalarPainter*	filmIor;
		UniformScalarPainter*	filmExt;	// nullptr when withFilmExt == false
		UniformScalarPainter*	filmThk;
		GGXMaterial*			mat;

		explicit ThinFilmMat( bool withFilmExt = true )
		{
			diffuse  = new UniformColorPainter( RISEPel( 0, 0, 0 ) );      diffuse->addref();
			specular = new UniformColorPainter( RISEPel( 0.85, 0.85, 0.85 ) ); specular->addref();
			alphaX   = new UniformScalarPainter( 0.20 );                   alphaX->addref();
			alphaY   = new UniformScalarPainter( 0.20 );                   alphaY->addref();
			ior      = new UniformScalarPainter( kSubN );                  ior->addref();
			ext      = new UniformScalarPainter( kSubK );                  ext->addref();
			filmIor  = new UniformScalarPainter( kFilmN );                 filmIor->addref();
			filmThk  = new UniformScalarPainter( 180.0 );                  filmThk->addref();
			filmExt  = 0;
			if( withFilmExt ) {
				filmExt = new UniformScalarPainter( kFilmK );             filmExt->addref();
			}
			mat = new GGXMaterial( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelThinFilmConductor, nullptr, filmIor, filmExt, filmThk );
			mat->addref();
		}
		~ThinFilmMat()
		{
			mat->release();
			diffuse->release(); specular->release();
			alphaX->release(); alphaY->release();
			ior->release(); ext->release();
			filmIor->release(); filmThk->release();
			if( filmExt ) filmExt->release();
		}
	};

	// A plain conductor GGXMaterial (no film slots) for the absence test.
	struct ConductorMat
	{
		UniformColorPainter*	diffuse;
		UniformColorPainter*	specular;
		UniformScalarPainter*	alphaX;
		UniformScalarPainter*	alphaY;
		UniformScalarPainter*	ior;
		UniformScalarPainter*	ext;
		GGXMaterial*			mat;

		ConductorMat()
		{
			diffuse  = new UniformColorPainter( RISEPel( 0, 0, 0 ) );      diffuse->addref();
			specular = new UniformColorPainter( RISEPel( 0.9, 0.9, 0.9 ) ); specular->addref();
			alphaX   = new UniformScalarPainter( 0.15 );                  alphaX->addref();
			alphaY   = new UniformScalarPainter( 0.15 );                  alphaY->addref();
			ior      = new UniformScalarPainter( kSubN );                 ior->addref();
			ext      = new UniformScalarPainter( kSubK );                 ext->addref();
			// eFresnelConductor (default) — no film slots bound.
			mat = new GGXMaterial( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext,
				eFresnelConductor );
			mat->addref();
		}
		~ConductorMat()
		{
			mat->release();
			diffuse->release(); specular->release();
			alphaX->release(); alphaY->release();
			ior->release(); ext->release();
		}
	};
}

// ============================================================
//  Test A: thinfilm material surfaces all three film rows + mode
// ============================================================
static bool TestThinFilmRowsPresent()
{
	std::cout << "--- Test A: thinfilm GGX surfaces film_ior/film_extinction/film_thickness + fresnel_mode ---\n";
	const int startFail = s_fail;

	ThinFilmMat tf( /*withFilmExt=*/true );
	// NULL managers (default-arg path): rows still appear by NAME.
	const std::vector<CameraProperty> rows =
		MaterialIntrospection::Inspect( String( "heat_tint" ), *tf.mat );

	Check( RowValue( rows, "Type" ) == std::string( "GGX" ), "Type row == GGX" );
	Check( RowExists( rows, "film_ior" ),        "film_ior row present" );
	Check( RowExists( rows, "film_extinction" ), "film_extinction row present (explicit k!=0)" );
	Check( RowExists( rows, "film_thickness" ),  "film_thickness row present" );
	Check( RowExists( rows, "fresnel_mode" ),    "fresnel_mode row present" );
	Check( RowValue( rows, "fresnel_mode" ) == std::string( "thinfilm" ),
		"fresnel_mode row reads 'thinfilm'" );
	// fresnel_mode is an enum surfaced read-only.
	Check( !RowEditable( rows, "fresnel_mode" ), "fresnel_mode row is read-only" );
	// The pre-existing GGX rows must still be present (no regression).
	Check( RowExists( rows, "rd" ) && RowExists( rows, "rs" )
		&& RowExists( rows, "alphax" ) && RowExists( rows, "alphay" )
		&& RowExists( rows, "ior" ) && RowExists( rows, "extinction" ),
		"pre-existing GGX rows (rd/rs/alphax/alphay/ior/extinction) still present" );

	return s_fail == startFail;
}

// ============================================================
//  Test B: conductor material has NO film rows
// ============================================================
static bool TestConductorNoFilmRows()
{
	std::cout << "\n--- Test B: conductor GGX has NO film_* rows ---\n";
	const int startFail = s_fail;

	ConductorMat cm;
	const std::vector<CameraProperty> rows =
		MaterialIntrospection::Inspect( String( "brushed_metal" ), *cm.mat );

	Check( !RowExists( rows, "film_ior" ),        "no film_ior row in conductor mode" );
	Check( !RowExists( rows, "film_extinction" ), "no film_extinction row in conductor mode" );
	Check( !RowExists( rows, "film_thickness" ),  "no film_thickness row in conductor mode" );
	// fresnel_mode IS surfaced for every GGX, reads 'conductor' here.
	Check( RowExists( rows, "fresnel_mode" ),     "fresnel_mode row present (conductor)" );
	Check( RowValue( rows, "fresnel_mode" ) == std::string( "conductor" ),
		"fresnel_mode row reads 'conductor'" );
	// The substrate slots are still there.
	Check( RowExists( rows, "ior" ) && RowExists( rows, "extinction" ),
		"conductor substrate ior/extinction rows present" );

	return s_fail == startFail;
}

// ============================================================
//  Test C: null film_extinction → no film_extinction row, no crash
// ============================================================
static bool TestNullFilmExtinctionRow()
{
	std::cout << "\n--- Test C: null film_extinction → no film_extinction row, film_ior/film_thickness present ---\n";
	const int startFail = s_fail;

	ThinFilmMat tf( /*withFilmExt=*/false );	// film_extinction == nullptr
	const std::vector<CameraProperty> rows =
		MaterialIntrospection::Inspect( String( "anodize" ), *tf.mat );	// MUST NOT crash

	Check( RowExists( rows, "film_ior" ),        "film_ior row present (null-ext case)" );
	Check( RowExists( rows, "film_thickness" ),  "film_thickness row present (null-ext case)" );
	Check( !RowExists( rows, "film_extinction" ),
		"NO film_extinction row when the slot is null (transparent k=0 default)" );
	Check( RowValue( rows, "fresnel_mode" ) == std::string( "thinfilm" ),
		"fresnel_mode still reads 'thinfilm' with null film_extinction" );

	return s_fail == startFail;
}

// ============================================================
//  Test D: GetSlot/SetSlot round-trip on film_thickness (both sub-objects)
// ============================================================
static bool TestFilmThicknessRoundTrip()
{
	std::cout << "\n--- Test D: SetSlot(film_thickness) rebinds; GetFilmThickness reflects it ---\n";
	const int startFail = s_fail;

	ThinFilmMat tf( /*withFilmExt=*/true );

	// GetSlot resolves the current binding (the constructor's 180nm painter).
	MaterialSlotRef got = MaterialIntrospection::GetSlot( *tf.mat, String( "film_thickness" ) );
	Check( got.kind == MaterialSlotRef::ScalarPainter, "GetSlot(film_thickness) kind == ScalarPainter" );
	Check( got.scalarPainter == tf.filmThk, "GetSlot(film_thickness) resolves the bound painter" );

	// Rebind to a fresh 420nm painter via SetSlot.
	UniformScalarPainter* newThk = new UniformScalarPainter( 420.0 );
	newThk->addref();

	const bool ok = MaterialIntrospection::SetSlot(
		*tf.mat, String( "film_thickness" ),
		/*painter=*/0, /*scalarPainter=*/newThk );
	Check( ok, "SetSlot(film_thickness, scalarPainter) returns true" );

	// The MATERIAL's read-back (delegates to the BRDF) must reflect the
	// new binding — proves the BRDF arm of the lockstep rebind landed.
	Check( tf.mat->GetFilmThickness() == newThk,
		"GGXMaterial::GetFilmThickness() reflects the rebind (BRDF arm)" );

	// And GetSlot must now resolve to the new painter too.
	MaterialSlotRef got2 = MaterialIntrospection::GetSlot( *tf.mat, String( "film_thickness" ) );
	Check( got2.kind == MaterialSlotRef::ScalarPainter && got2.scalarPainter == newThk,
		"GetSlot(film_thickness) resolves the NEW painter after SetSlot" );

	// Verify the SPF arm landed too: rebind film_ior, then check the SPF's
	// GetFilmIOR via a freshly-constructed introspection read is consistent.
	// (The material reads back from the BRDF; to confirm the SPF moved in
	// lockstep we can't read the SPF directly through IMaterial, but the
	// SetFilm* forwarder hits BOTH — exercised by the no-crash + value
	// agreement of the shading path.  We at least confirm a second slot
	// rebinds cleanly through the same SetSlot path.)
	UniformScalarPainter* newFilmIor = new UniformScalarPainter( 1.9 );
	newFilmIor->addref();
	const bool okIor = MaterialIntrospection::SetSlot(
		*tf.mat, String( "film_ior" ), 0, newFilmIor );
	Check( okIor && tf.mat->GetFilmIOR() == newFilmIor,
		"SetSlot(film_ior) rebinds and GetFilmIOR reflects it" );

	newThk->release();
	newFilmIor->release();
	return s_fail == startFail;
}

// ============================================================
//  Test E: SetSlot guards + GetSlot on a null film slot
// ============================================================
static bool TestSetSlotGuards()
{
	std::cout << "\n--- Test E: SetSlot rejects null/wrong-pipe; GetSlot(null film_extinction) == None ---\n";
	const int startFail = s_fail;

	// (1) Null-extinction material: GetSlot("film_extinction") must report
	//     Kind::None (no malformed ScalarPainter ref with a null pointer).
	{
		ThinFilmMat tf( /*withFilmExt=*/false );
		MaterialSlotRef got = MaterialIntrospection::GetSlot( *tf.mat, String( "film_extinction" ) );
		Check( got.kind == MaterialSlotRef::None,
			"GetSlot(film_extinction) on a null-extinction material reports None" );
		Check( got.scalarPainter == 0, "...and leaves scalarPainter null" );
	}

	// (2) SetSlot guards on a thinfilm material.
	{
		ThinFilmMat tf( /*withFilmExt=*/true );

		// Null scalarPainter → reject.
		Check( !MaterialIntrospection::SetSlot( *tf.mat, String( "film_thickness" ), 0, 0 ),
			"SetSlot(film_thickness, null) rejected" );

		// Wrong pipe: pass an IPainter where a scalar is required → reject
		// (the SetSlot film branches read scalarPainter, which is null here).
		UniformColorPainter* col = new UniformColorPainter( RISEPel( 1, 1, 1 ) );
		col->addref();
		Check( !MaterialIntrospection::SetSlot( *tf.mat, String( "film_ior" ), col, 0 ),
			"SetSlot(film_ior, IPainter) rejected (wrong pipe)" );
		col->release();

		// Unknown slot → reject.
		UniformScalarPainter* sp = new UniformScalarPainter( 1.0 );
		sp->addref();
		Check( !MaterialIntrospection::SetSlot( *tf.mat, String( "film_bogus" ), 0, sp ),
			"SetSlot(film_bogus) rejected (unknown slot)" );
		sp->release();
	}

	return s_fail == startFail;
}

int Run()
{
	std::cout << "=== Thin-Film Material Introspection Test ===\n";
	GlobalLog();	// initialize the global log

	TestThinFilmRowsPresent();
	TestConductorNoFilmRows();
	TestNullFilmExtinctionRow();
	TestFilmThicknessRoundTrip();
	TestSetSlotGuards();

	std::cout << "\n=== ThinFilmIntrospectionTest: " << s_pass << " passed, " << s_fail << " failed ===\n";
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_ThinFilmIntrospectionTest

// ============================================================================
//  Sub-suite: ThinFilmRGBSpectralTest (from ThinFilmRGBSpectralTest.cpp)
// ============================================================================
namespace Suite_ThinFilmRGBSpectralTest {
//////////////////////////////////////////////////////////////////////
//
//  ThinFilmRGBSpectralTest.cpp - Regression for the dispersion-correct
//    RGB (preview + OIDN albedo) thin-film path (Finding #2,
//    docs/THIN_FILM_INTERFERENCE.md §8).
//
//    THE BUG (pre-fix): the RGB-preview / albedo integrators
//    (ThinFilm::ReflectanceConductorRGB / FresnelAvgConductorRGB)
//    integrated the interference reflectance over 380..780 nm but read
//    the optical constants ONCE, at their .v[0] REPRESENTATIVE value
//    (~555 nm) — built N0/N1/Ns OUTSIDE the wavelength loop.  For a
//    wavelength-VARYING (file-based, e.g. Ti / TiO2) n/k stack that
//    drops the dispersion: every integration wavelength saw the 555 nm
//    indices.  The hero-wavelength SPECTRAL path already sampled per-λ
//    and was correct; only the RGB path was wrong.
//
//    THE FIX: ReflectanceConductorRGBSpectral / FresnelAvgConductorRGBSpectral
//    rebuild the complex indices (and Snell invariant) INSIDE the λ loop
//    from a caller-supplied `stackAt(nm, ...)` functor, sampling the
//    optical constants at EACH integration wavelength via
//    IScalarPainter::GetValueAtNM.  The constant-n/k entry points are
//    now thin wrappers that pass a constant-returning functor, so they
//    are BIT-IDENTICAL to the former implementation.
//
//    Assertions:
//      (a) DISPERSION MATTERS — the per-λ Ti/TiO2 RGB reflectance differs
//          MEASURABLY (>1% in at least one channel) from the OLD
//          constant-.v[0](555 nm) ReflectanceConductorRGB, proving the
//          fix changes the answer for REAL dispersive data (teeth).
//      (b) ORACLE MATCH — ReflectanceConductorRGBSpectral matches an
//          INDEPENDENT, hand-rolled per-λ CMF integral (same band/step/
//          von-Kries white) to a tight tolerance, for both a dispersive
//          Ti/TiO2 stack and across several thicknesses/angles.
//      (c) BIT-IDENTITY ON UNIFORM STACK — a wavelength-INDEPENDENT
//          (non-dispersive) stack gives BIT-IDENTICAL RGB old-vs-new for
//          BOTH ReflectanceConductorRGB and FresnelAvgConductorRGB
//          (so the canonical scenes / ThinFilmBRDFTest Test E don't move).
//      (d) PAINTER-FUNCTOR PATH — the production functor pattern (a real
//          IScalarPainter whose GetValueAtNM interpolates the file) feeds
//          ReflectanceConductorRGBSpectral and equals the direct-table
//          oracle, exercising the exact code the BSDF sites run.
//
//    Optical-constant data: the real colors/thinfilm/substrates/Ti.{n,k}
//    + colors/thinfilm/oxides/TiO2.{n,k} files, loaded via the P1-C
//    header-only loader (tests/thinfilm/OpticalConstants.h), whose
//    interpolation is bit-for-bit the production
//    PiecewiseLinearScalarPainter convention (the painter that
//    `scalar_painter { file ... }` constructs).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



// Header-only P1-C optical-constant loader (no renderer dependency; same
// piecewise-linear + flat-clamp interpolation as PiecewiseLinearScalarPainter).

using namespace RISE;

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

	// Repo root: probe a few candidate roots for the optical-constant data
	// (mirrors ThinFilmAnodizeSwatchTest::ResolveRepoRoot).  An explicit
	// RISE_MEDIA_PATH wins if set.  Returns "." if nothing resolves (the
	// loader then reports the missing-data failure loudly).
	std::string ResolveRepoRoot()
	{
		const char* env = std::getenv( "RISE_MEDIA_PATH" );
		if( env && *env ) {
			std::string probe = std::string( env ) + "/colors/thinfilm/substrates/Ti.n";
			FILE* f = std::fopen( probe.c_str(), "r" );
			if( f ) { std::fclose( f ); return env; }
		}
		static const char* kCandidates[] = { ".", "..", "../..", "../../..", "../../../.." };
		for( const char* cand : kCandidates ) {
			std::string probe = std::string( cand ) + "/colors/thinfilm/substrates/Ti.n";
			FILE* f = std::fopen( probe.c_str(), "r" );
			if( f ) { std::fclose( f ); return cand; }
		}
		return ".";
	}

	// A minimal file-backed IScalarPainter: GetValueAtNM interpolates the
	// loaded (nm,value) table exactly like the production
	// PiecewiseLinearScalarPainter; GetValuesAt reports the 555 nm
	// representative (the same kRepresentativeNm contract).  This is the
	// production functor pattern the BSDF sites run, so test (d) exercises
	// the real path end-to-end.
	class TableScalarPainter :
		public virtual IScalarPainter,
		public virtual Implementation::Reference
	{
		ThinFilmReference::SpectralTable table;
	protected:
		virtual ~TableScalarPainter() {}
	public:
		explicit TableScalarPainter( const ThinFilmReference::SpectralTable& t ) : table( t ) {}

		ScalarTriple GetValuesAt( const RayIntersectionGeometric& /*ri*/ ) const override
		{
			return ScalarTriple( Scalar( table.EvalAtNM( 555.0 ) ) );
		}
		Scalar GetValueAtNM( const RayIntersectionGeometric& /*ri*/, Scalar nm ) const override
		{
			return Scalar( table.EvalAtNM( double( nm ) ) );
		}
		bool HasPerChannelVariation() const override { return false; }
	};

	// Maximum absolute per-channel difference between two RISEPels.
	double MaxChanDiff( const RISEPel& a, const RISEPel& b )
	{
		return r_max( r_max( std::fabs( a.r - b.r ), std::fabs( a.g - b.g ) ),
		              std::fabs( a.b - b.b ) );
	}

	// Maximum relative per-channel difference (guarded denominator).
	double MaxChanRelDiff( const RISEPel& a, const RISEPel& b )
	{
		const double dr = std::fabs( a.r - b.r ) / r_max( std::fabs( a.r ), 1e-9 );
		const double dg = std::fabs( a.g - b.g ) / r_max( std::fabs( a.g ), 1e-9 );
		const double db = std::fabs( a.b - b.b ) / r_max( std::fabs( a.b ), 1e-9 );
		return r_max( r_max( dr, dg ), db );
	}

	// INDEPENDENT hand-rolled per-λ oracle for the §8 RGB albedo-basis
	// integral.  Deliberately a SEPARATE implementation from ThinFilm.h:
	// same band (380..780), same kRGBIntegrationSamples midpoint
	// quadrature, same equal-energy relative tristimulus + von-Kries-to-D65
	// white + XYZ->Rec.709, but written here independently so a coincidental
	// bug in ThinFilm.h that this oracle DOESN'T share would diverge.  The
	// stack (n,k per λ) is supplied by `stackAt`, exactly the functor the
	// renderer passes.
	template<class StackFn>
	RISEPel OracleReflectanceRGB( Scalar cosThetaI, Scalar thickness_nm, const StackFn& stackAt )
	{
		const Scalar loNm = Scalar( 380 );
		const Scalar hiNm = Scalar( 780 );
		const int    N    = ThinFilm::kRGBIntegrationSamples;
		const Scalar step = ( hiNm - loNm ) / Scalar( N );

		Scalar Xn = 0, Yn = 0, Zn = 0;
		Scalar Xe = 0, Ye = 0, Ze = 0;

		for( int s = 0; s < N; ++s ) {
			const Scalar nm = loNm + ( Scalar( s ) + Scalar( 0.5 ) ) * step;
			XYZPel cmf;
			if( !ColorUtils::XYZFromNM( cmf, nm ) ) {
				continue;
			}
			Scalar n0, k0, n1, k1, n2, k2;
			stackAt( nm, n0, k0, n1, k1, n2, k2 );

			// Independent unpolarized reflectance via the public single-
			// wavelength hot-path entry (NOT the RGB integrator), so the
			// oracle does not reuse ReflectanceConductorRGBSpectral's loop.
			Scalar R = ThinFilm::ReflectanceConductor( cosThetaI, nm, n0, k0, n1, k1, thickness_nm, n2, k2 );
			if( R < 0 ) R = 0;
			if( R > 1 ) R = 1;

			Xn += R * cmf.X * step;  Yn += R * cmf.Y * step;  Zn += R * cmf.Z * step;
			Xe += cmf.X * step;      Ye += cmf.Y * step;      Ze += cmf.Z * step;
		}

		const Scalar relX = ( Xe > 0 ) ? Xn / Xe : Scalar( 0 );
		const Scalar relY = ( Ye > 0 ) ? Yn / Ye : Scalar( 0 );
		const Scalar relZ = ( Ze > 0 ) ? Zn / Ze : Scalar( 0 );

		const Rec709RGBPel whiteRGB( Scalar( 1 ), Scalar( 1 ), Scalar( 1 ) );
		const XYZPel whiteXYZ = ColorUtils::Rec709RGBtoXYZ( whiteRGB );

		XYZPel xyz;
		xyz.X = relX * whiteXYZ.X;
		xyz.Y = relY * whiteXYZ.Y;
		xyz.Z = relZ * whiteXYZ.Z;

		RISEPel rgb = ColorUtils::XYZtoRec709RGB( xyz );
		if( rgb.r < 0 ) rgb.r = 0;
		if( rgb.g < 0 ) rgb.g = 0;
		if( rgb.b < 0 ) rgb.b = 0;
		return rgb;
	}
}

int Run()
{
	std::cout << "=== Thin-Film RGB Spectral (dispersion) Test ===\n";
	GlobalLog();	// initialize the global log

	// ---- Load the real Ti / TiO2 optical constants --------------------
	const std::string repoRoot = ResolveRepoRoot();
	ThinFilmReference::IndexedMaterial ti, tio2;
	const std::string tiBase   = repoRoot + "/colors/thinfilm/substrates/Ti";
	const std::string tio2Base = repoRoot + "/colors/thinfilm/oxides/TiO2";
	const bool okTi   = ti.LoadFromBase( tiBase );
	const bool okTiO2 = tio2.LoadFromBase( tio2Base );
	std::cout << "[setup] Ti  " << ( okTi ? "loaded" : "MISSING" )
	          << " from " << tiBase << ".{n,k}\n";
	std::cout << "[setup] TiO2 " << ( okTiO2 ? "loaded" : "MISSING" )
	          << " from " << tio2Base << ".{n,k}\n";
	Check( okTi && okTiO2, "real Ti + TiO2 optical-constant files loaded" );
	if( !okTi || !okTiO2 ) {
		std::cout << "  FATAL: cannot run dispersion regression without the data files.\n";
		std::cout << "  (set RISE_MEDIA_PATH to the repo root, or run from the repo root)\n";
		std::cout << "\n=== ThinFilmRGBSpectralTest: " << s_pass << " passed, "
		          << ( s_fail + 1 ) << " failed ===\n";
		return 1;
	}

	// Print the band the data spans + a couple of sample points so the
	// dispersion is visible in the log.
	std::cout << "[setup] Ti.n band [" << ti.N().MinNm() << ", " << ti.N().MaxNm()
	          << "] nm; n(450)=" << ti.N().EvalAtNM( 450 )
	          << " n(650)=" << ti.N().EvalAtNM( 650 )
	          << "; TiO2.n n(450)=" << tio2.N().EvalAtNM( 450 )
	          << " n(650)=" << tio2.N().EvalAtNM( 650 ) << "\n";

	// Per-λ dispersive functor: air / TiO2(film) / Ti(substrate).
	auto dispersiveStack = [&]( Scalar nm, Scalar& n0, Scalar& k0, Scalar& n1, Scalar& k1, Scalar& n2, Scalar& k2 ) {
		n0 = Scalar( 1 ); k0 = Scalar( 0 );
		n1 = Scalar( tio2.N().EvalAtNM( double( nm ) ) );
		k1 = Scalar( tio2.K().EvalAtNM( double( nm ) ) );
		n2 = Scalar( ti.N().EvalAtNM( double( nm ) ) );
		k2 = Scalar( ti.K().EvalAtNM( double( nm ) ) );
	};

	// The representative (555 nm) constants the OLD .v[0] path used.
	const Scalar n1_555 = Scalar( tio2.N().EvalAtNM( 555.0 ) );
	const Scalar k1_555 = Scalar( tio2.K().EvalAtNM( 555.0 ) );
	const Scalar n2_555 = Scalar( ti.N().EvalAtNM( 555.0 ) );
	const Scalar k2_555 = Scalar( ti.K().EvalAtNM( 555.0 ) );

	// ------------------------------------------------------------------
	// (a) DISPERSION MATTERS: per-λ Ti/TiO2 differs measurably from the
	//     OLD constant-555nm path.  Sweep thickness + angle; require a
	//     >1% per-channel delta in at least one (cosθ, d) cell, and report
	//     the maximum.
	// ------------------------------------------------------------------
	std::cout << "\n[a] dispersion-vs-constant(555nm) delta (per-channel, linear Rec.709):\n";
	{
		const Scalar cosines[]    = { 1.0, 0.7, 0.4 };
		const Scalar thicknesses[] = { 100.0, 200.0, 300.0, 450.0, 600.0 };
		double maxRel = 0.0, maxAbs = 0.0;
		Scalar atCos = 0, atThk = 0;
		for( Scalar c : cosines ) {
			for( Scalar d : thicknesses ) {
				const RISEPel disp = ThinFilm::ReflectanceConductorRGBSpectral( c, d, dispersiveStack );
				const RISEPel cst  = ThinFilm::ReflectanceConductorRGB(
					c, 1.0, 0.0, n1_555, k1_555, d, n2_555, k2_555 );
				const double rel = MaxChanRelDiff( disp, cst );
				const double abs = MaxChanDiff( disp, cst );
				if( rel > maxRel ) { maxRel = rel; atCos = c; atThk = d; }
				if( abs > maxAbs ) maxAbs = abs;
			}
		}
		// Show the worst cell explicitly.
		const RISEPel dispW = ThinFilm::ReflectanceConductorRGBSpectral( atCos, atThk, dispersiveStack );
		const RISEPel cstW  = ThinFilm::ReflectanceConductorRGB(
			atCos, 1.0, 0.0, n1_555, k1_555, atThk, n2_555, k2_555 );
		std::cout << "    worst cell cosθ=" << atCos << " d=" << atThk << "nm:"
		          << "  dispersive=(" << std::fixed << std::setprecision( 4 )
		          << dispW.r << "," << dispW.g << "," << dispW.b << ")"
		          << "  constant555=(" << cstW.r << "," << cstW.g << "," << cstW.b << ")"
		          << "  maxRel=" << std::setprecision( 3 ) << maxRel
		          << "  maxAbs=" << maxAbs << "\n";
		Check( maxRel > 0.01,
			"(a) per-λ Ti/TiO2 RGB differs >1% from constant-555nm (dispersion matters for real data)" );
	}

	// ------------------------------------------------------------------
	// (b) ORACLE MATCH: ReflectanceConductorRGBSpectral == independent
	//     per-λ oracle, for the dispersive stack, across angles/thickness.
	// ------------------------------------------------------------------
	std::cout << "\n[b] spectral integrator vs independent per-λ oracle (dispersive):\n";
	{
		const Scalar cosines[]    = { 1.0, 0.85, 0.6, 0.3 };
		const Scalar thicknesses[] = { 50.0, 150.0, 250.0, 400.0, 550.0 };
		double maxAbs = 0.0;
		for( Scalar c : cosines ) {
			for( Scalar d : thicknesses ) {
				const RISEPel got = ThinFilm::ReflectanceConductorRGBSpectral( c, d, dispersiveStack );
				const RISEPel ora = OracleReflectanceRGB( c, d, dispersiveStack );
				maxAbs = r_max( maxAbs, MaxChanDiff( got, ora ) );
			}
		}
		std::cout << "    max abs per-channel diff vs oracle = "
		          << std::scientific << std::setprecision( 3 ) << maxAbs << "\n";
		// The oracle differs only in HOW it computes the per-λ unpolarized R
		// (ReflectanceConductor's two AiryReflectanceForPol calls vs the RGB
		// integrator's inline pair) — algebraically identical; -ffast-math
		// reassociation is the only gap.  Tight tol.
		Check( maxAbs < 1e-9,
			"(b) ReflectanceConductorRGBSpectral matches independent per-λ oracle (tight)" );
	}

	// ------------------------------------------------------------------
	// (c) BIT-IDENTITY ON UNIFORM STACK: a non-dispersive stack gives
	//     BIT-IDENTICAL old-vs-new for BOTH RGB entry points.  This is the
	//     guard that the wrapper does not perturb existing scenes/tests
	//     (ThinFilmBRDFTest Test E, the canonical scenes).
	// ------------------------------------------------------------------
	std::cout << "\n[c] uniform-stack bit-identity (constant wrapper vs spectral-with-constant-functor):\n";
	{
		// A canonical uniform heat-tint stack (matches ThinFilmBRDFTest).
		const Scalar uN1 = 2.50, uK1 = 0.00, uN2 = 2.74, uK2 = 3.79;
		auto constStack = [&]( Scalar /*nm*/, Scalar& n0, Scalar& k0, Scalar& n1, Scalar& k1, Scalar& n2, Scalar& k2 ) {
			n0 = Scalar( 1 ); k0 = Scalar( 0 );
			n1 = uN1; k1 = uK1;
			n2 = uN2; k2 = uK2;
		};
		const Scalar cosines[]    = { 1.0, 0.9, 0.65, 0.35, 0.1 };
		const Scalar thicknesses[] = { 80.0, 175.0, 260.0, 380.0, 540.0 };
		bool reflectBitIdentical = true;
		bool favgBitIdentical    = true;
		size_t cells = 0;
		for( Scalar c : cosines ) {
			for( Scalar d : thicknesses ) {
				++cells;
				// Single-scatter RGB: wrapper (constant n/k) vs Spectral with
				// a constant functor — must be byte-for-byte equal.
				const RISEPel wrap = ThinFilm::ReflectanceConductorRGB(
					c, 1.0, 0.0, uN1, uK1, d, uN2, uK2 );
				const RISEPel spec = ThinFilm::ReflectanceConductorRGBSpectral( c, d, constStack );
				if( !( wrap.r == spec.r && wrap.g == spec.g && wrap.b == spec.b ) ) {
					reflectBitIdentical = false;
				}
				// Multiscatter RGB hemispherical average: same bit-identity.
				const RISEPel favgWrap = ThinFilm::FresnelAvgConductorRGB(
					1.0, 0.0, uN1, uK1, d, uN2, uK2 );
				const RISEPel favgSpec = ThinFilm::FresnelAvgConductorRGBSpectral( d, constStack );
				if( !( favgWrap.r == favgSpec.r && favgWrap.g == favgSpec.g && favgWrap.b == favgSpec.b ) ) {
					favgBitIdentical = false;
				}
			}
		}
		std::cout << "    " << cells << " (cosθ,d) cells checked for exact == \n";
		Check( reflectBitIdentical,
			"(c) ReflectanceConductorRGB constant wrapper is BIT-IDENTICAL to spectral-with-constant-functor" );
		Check( favgBitIdentical,
			"(c) FresnelAvgConductorRGB constant wrapper is BIT-IDENTICAL to spectral-with-constant-functor" );
	}

	// ------------------------------------------------------------------
	// (d) PAINTER-FUNCTOR PATH: a real IScalarPainter whose GetValueAtNM
	//     interpolates the file feeds ReflectanceConductorRGBSpectral via
	//     the SAME functor shape the BSDF sites build, and equals the
	//     direct-table dispersive result.  This exercises the production
	//     code path (GetValueAtNM per-λ) end-to-end.
	// ------------------------------------------------------------------
	std::cout << "\n[d] production IScalarPainter functor path (GetValueAtNM per-λ):\n";
	{
		TableScalarPainter* pFilmN = new TableScalarPainter( tio2.N() ); pFilmN->addref();
		TableScalarPainter* pFilmK = new TableScalarPainter( tio2.K() ); pFilmK->addref();
		TableScalarPainter* pSubN  = new TableScalarPainter( ti.N() );   pSubN->addref();
		TableScalarPainter* pSubK  = new TableScalarPainter( ti.K() );   pSubK->addref();

		// A dummy intersection — the table painters ignore `ri`.
		Ray inRay( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) );
		RasterizerState rs = { 0, 0 };
		RayIntersectionGeometric ri( inRay, rs );

		// The exact functor pattern the GGX BSDF sites build.
		auto painterStack = [&]( Scalar nm, Scalar& n0, Scalar& k0, Scalar& n1, Scalar& k1, Scalar& n2, Scalar& k2 ) {
			n0 = Scalar( 1 ); k0 = Scalar( 0 );
			n1 = pFilmN->GetValueAtNM( ri, nm );
			k1 = pFilmK->GetValueAtNM( ri, nm );
			n2 = pSubN->GetValueAtNM( ri, nm );
			k2 = pSubK->GetValueAtNM( ri, nm );
		};

		double maxAbs = 0.0;
		const Scalar cosines[]    = { 1.0, 0.7, 0.4 };
		const Scalar thicknesses[] = { 120.0, 240.0, 360.0 };
		for( Scalar c : cosines ) {
			for( Scalar d : thicknesses ) {
				const RISEPel viaPainter = ThinFilm::ReflectanceConductorRGBSpectral( c, d, painterStack );
				const RISEPel viaTable   = ThinFilm::ReflectanceConductorRGBSpectral( c, d, dispersiveStack );
				maxAbs = r_max( maxAbs, MaxChanDiff( viaPainter, viaTable ) );
			}
		}
		std::cout << "    max abs per-channel diff painter-functor vs direct-table = "
		          << std::scientific << std::setprecision( 3 ) << maxAbs << "\n";
		// Same interpolation (TableScalarPainter::GetValueAtNM delegates to
		// SpectralTable::EvalAtNM), so this is exact.
		Check( maxAbs == 0.0,
			"(d) IScalarPainter GetValueAtNM functor path == direct-table dispersive result (exact)" );

		// Also confirm the F_avg (multiscatter) painter path runs and differs
		// from the constant-555nm F_avg (dispersion reaches the tail too).
		const Scalar dThk = 240.0;
		const RISEPel favgDisp = ThinFilm::FresnelAvgConductorRGBSpectral( dThk, painterStack );
		const RISEPel favgCst  = ThinFilm::FresnelAvgConductorRGB(
			1.0, 0.0, n1_555, k1_555, dThk, n2_555, k2_555 );
		std::cout << "    F_avg dispersive=(" << std::fixed << std::setprecision( 4 )
		          << favgDisp.r << "," << favgDisp.g << "," << favgDisp.b << ")"
		          << "  constant555=(" << favgCst.r << "," << favgCst.g << "," << favgCst.b << ")\n";
		Check( MaxChanRelDiff( favgDisp, favgCst ) > 0.01,
			"(d) FresnelAvgConductorRGBSpectral (multiscatter tail) is dispersion-sensitive too" );

		pFilmN->release(); pFilmK->release(); pSubN->release(); pSubK->release();
	}

	std::cout << "\n=== ThinFilmRGBSpectralTest: " << s_pass << " passed, "
	          << s_fail << " failed ===\n";
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_ThinFilmRGBSpectralTest

// ============================================================================
//  Sub-suite: ThinFilmSceneParseTest (from ThinFilmSceneParseTest.cpp)
// ============================================================================
namespace Suite_ThinFilmSceneParseTest {
//////////////////////////////////////////////////////////////////////
//
//  ThinFilmSceneParseTest.cpp - Scene-language + public-API plumbing
//    test for thin-film GGX materials (Phase 2 piece C of the
//    thin-film-interference feature; see docs/THIN_FILM_INTERFERENCE.md
//    §4 / §7).
//
//    This piece wires `fresnel_mode thinfilm` + the `film_ior` /
//    `film_extinction` / `film_thickness` IScalarPainter slots through:
//
//      ggx_material chunk descriptor
//        -> Job::AddGGXMaterial        (Job.cpp; ResolveOrDiagnoseScalar
//                                       + ResolveFresnelMode + presence
//                                       contract)
//        -> RISE_API_CreateGGXMaterialThinFilm  (RISE_API.cpp; the
//                                       ABI-preserving sibling of the
//                                       frozen RISE_API_CreateGGXMaterial)
//        -> GGXMaterial / GGXBRDF / GGXSPF film slots  (P2-B, not touched
//                                       here).
//
//    The BSDF-level thin-film MATH is validated elsewhere (P1-A oracle,
//    P2-A/B unit tests).  This test owns the PLUMBING contract:
//
//      1. A scene with `ggx_material fresnel_mode thinfilm` + the three
//         film scalar_painters PARSES and registers a material whose BSDF
//         actually carries thin-film behaviour (verified by a direct
//         valueNM probe through the public factory).
//      2. The two parse-time diagnostics fire (the chunk fails to load,
//         so scene loading returns FALSE):
//           (a) cooktorrance_material + fresnel_mode thinfilm  (GGX-only)
//           (b) ggx_material fresnel_mode thinfilm WITHOUT film_thickness
//               (the P2-B BSDF dereferences the film slots in thinfilm
//                mode, so a missing slot is a hard parse error, not a
//                silent null-deref at render time).
//      3. ABI: the frozen RISE_API_CreateGGXMaterial symbol still
//         constructs a valid material (NULL film slots == pre-thin-film
//         behaviour), and the new thin-film factory plumbs the film slots
//         all the way into the BSDF (thickness-dependent reflectance).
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
			std::cout << "  ok  : " << what << "\n";
		} else {
			++s_fail;
			std::cout << "  FAIL: " << what << "\n";
		}
	}

	// Write `body` to a uniquely-named temp .RISEscene file and return its
	// path.  Kept under the system temp dir so the test is hermetic and does
	// NOT depend on RISE_MEDIA_PATH (the scenes use inline scalar values, no
	// asset files).
	std::string WriteTempScene( const char* tag, const std::string& body )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir() + "/";
		std::string path = dir + "rise_thinfilm_parse_" + tag + "_" + std::to_string( RISE::TestSupport::CurrentProcessId() ) + ".RISEscene";
		std::ofstream f( path.c_str(), std::ios::binary | std::ios::trunc );
		f << body;
		f.close();
		return path;
	}

	// Load a scene file into a fresh Job.  Returns the load
	// result; `job` is left holding whatever was loaded.
	bool ParseSceneFile( const std::string& path, Job& job )
	{
		// Model-B P5 Slice 6c-3b: load via the canonical CST path (native-v7).
		// The rejection cases (malformed / missing-slot -> false) hold: DeriveToJob
		// refuses-all on a bad chunk exactly as the legacy parser hard-failed.
		return job.LoadAsciiSceneViaCst( path.c_str() );
	}

	// A minimal-but-complete thin-film GGX scene.  Inline scalar_painters
	// (no asset files) keep it hermetic.  `thickness` lets callers vary the
	// oxide thickness; `includeThickness` lets the missing-slot diagnostic
	// case drop film_thickness entirely.
	std::string ThinFilmGGXScene( double thickness, bool includeThickness )
	{
		std::string s;
		s += "RISE ASCII SCENE 7\n";
		s += "uniformcolor_painter\n{\nname rd\ncolor 0.0 0.0 0.0\n}\n";
		s += "uniformcolor_painter\n{\nname rs\ncolor 1.0 1.0 1.0\n}\n";
		s += "scalar_painter\n{\nname sub_n\nvalue 0.5\n}\n";			// Ti-ish substrate n
		s += "scalar_painter\n{\nname sub_k\nvalue 2.7\n}\n";			// Ti-ish substrate k
		s += "scalar_painter\n{\nname film_n\nvalue 2.5\n}\n";			// TiO2-ish film n
		s += "scalar_painter\n{\nname film_k\nvalue 0.0\n}\n";			// transparent film k
		char thk[64];
		std::snprintf( thk, sizeof(thk), "%.1f", thickness );
		s += std::string("scalar_painter\n{\nname film_t\nvalue ") + thk + "\n}\n";
		s += "scalar_painter\n{\nname rough\nvalue 0.1\n}\n";
		s += "ggx_material\n{\nname ti_heattint\n";
		s += "rd rd\nrs rs\nalphax rough\nalphay rough\n";
		s += "ior sub_n\nextinction sub_k\n";
		s += "fresnel_mode thinfilm\n";
		s += "film_ior film_n\nfilm_extinction film_k\n";
		if( includeThickness ) {
			s += "film_thickness film_t\n";
		}
		s += "}\n";
		return s;
	}

	// Build a RayIntersectionGeometric whose incident ray direction is
	// `rayDir`, surface normal +Z.  Mirrors the helper in GGXFresnelModeTest.
	RayIntersectionGeometric MakeRI( const Vector3& rayDir )
	{
		Ray inRay( Point3( 0, 0, 1 ), rayDir );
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

	// Sum |valueNM| over a few hero wavelengths at a near-normal half-vector
	// geometry — a scalar fingerprint of the BSDF's spectral response.  Two
	// thin-film stacks that differ only in film thickness produce different
	// fingerprints (interference depends on thickness), which proves the
	// thickness painter is plumbed through to the BSDF.
	double SpectralFingerprint( GGXBRDF* brdf )
	{
		// wi and the ray are arranged so the half-vector sits near the normal
		// (specular configuration), where the conductor Fresnel is replaced by
		// the thin-film reflectance.
		const Vector3 wi( 0.0, 0.0, 1.0 );
		RayIntersectionGeometric ri = MakeRI( Vector3( 0.0, 0.0, -1.0 ) );
		double acc = 0.0;
		const Scalar lambdas[] = { Scalar(450), Scalar(500), Scalar(550), Scalar(600), Scalar(650) };
		for( int i = 0; i < 5; ++i ) {
			const Scalar v = brdf->valueNM( wi, ri, lambdas[i] );
			acc += std::fabs( double(v) );
		}
		return acc;
	}
}

// ============================================================
//  Test 1: thin-film ggx_material parses + registers a material
//          whose BSDF carries thin-film behaviour.
// ============================================================
static void TestThinFilmParsesAndWires()
{
	std::cout << "\n[1] ggx_material fresnel_mode thinfilm parses + registers\n";

	const std::string path = WriteTempScene( "ok", ThinFilmGGXScene( 120.0, /*includeThickness*/ true ) );
	Job* job = new Job();
	job->addref();

	const bool parsed = ParseSceneFile( path, *job );
	Check( parsed, "scene with thinfilm ggx_material + 3 film painters parses (load == true)" );

	// Pull the registered material back out and confirm it has a BSDF.
	IMaterial* mat = job->GetMaterials() ? job->GetMaterials()->GetItem( "ti_heattint" ) : 0;
	Check( mat != 0, "material `ti_heattint` was registered" );
	if( mat ) {
		IBSDF* bsdf = mat->GetBSDF();
		Check( bsdf != 0, "registered thinfilm material exposes a BSDF" );
		GGXBRDF* ggx = dynamic_cast<GGXBRDF*>( bsdf );
		Check( ggx != 0, "the BSDF is a GGXBRDF (thinfilm routes through GGX)" );
	}

	job->release();
	std::remove( path.c_str() );
}

// ============================================================
//  Test 2(a): cooktorrance_material + fresnel_mode thinfilm is REJECTED.
// ============================================================
static void TestCookTorranceThinFilmRejected()
{
	std::cout << "\n[2a] cooktorrance_material + fresnel_mode thinfilm is rejected\n";

	std::string s;
	s += "RISE ASCII SCENE 7\n";
	s += "uniformcolor_painter\n{\nname rd\ncolor 0.2 0.2 0.2\n}\n";
	s += "uniformcolor_painter\n{\nname rs\ncolor 0.8 0.8 0.8\n}\n";
	s += "scalar_painter\n{\nname facets\nvalue 0.15\n}\n";
	s += "scalar_painter\n{\nname ctn\nvalue 2.45\n}\n";
	s += "scalar_painter\n{\nname ctk\nvalue 1.0\n}\n";
	s += "cooktorrance_material\n{\nname ct_bad\n";
	s += "rd rd\nrs rs\nfacets facets\nior ctn\nextinction ctk\n";
	s += "fresnel_mode thinfilm\n";			// GGX-only — must be rejected
	s += "}\n";

	const std::string path = WriteTempScene( "ct_thinfilm", s );
	Job* job = new Job();
	job->addref();

	const bool parsed = ParseSceneFile( path, *job );
	Check( !parsed, "cooktorrance_material with fresnel_mode thinfilm fails to parse (diagnostic fired)" );

	IMaterial* mat = job->GetMaterials() ? job->GetMaterials()->GetItem( "ct_bad" ) : 0;
	Check( mat == 0, "rejected cooktorrance material was NOT registered" );

	job->release();
	std::remove( path.c_str() );
}

// ============================================================
//  Test 2(b): ggx_material fresnel_mode thinfilm WITHOUT film_thickness
//             is REJECTED (presence contract).
// ============================================================
static void TestThinFilmMissingThicknessRejected()
{
	std::cout << "\n[2b] ggx_material fresnel_mode thinfilm WITHOUT film_thickness is rejected\n";

	const std::string path = WriteTempScene( "missing_thk", ThinFilmGGXScene( 0.0, /*includeThickness*/ false ) );
	Job* job = new Job();
	job->addref();

	const bool parsed = ParseSceneFile( path, *job );
	Check( !parsed, "thinfilm ggx_material missing film_thickness fails to parse (presence contract fired)" );

	IMaterial* mat = job->GetMaterials() ? job->GetMaterials()->GetItem( "ti_heattint" ) : 0;
	Check( mat == 0, "incomplete thinfilm material was NOT registered" );

	job->release();
	std::remove( path.c_str() );
}

// ============================================================
//  Test 3: ABI + film-slot plumbing through the public factory.
//          - the frozen RISE_API_CreateGGXMaterial still builds a material
//          - RISE_API_CreateGGXMaterialThinFilm plumbs the film slots into
//            the BSDF, so two stacks differing only in film thickness give
//            different spectral fingerprints (and both differ from the
//            conductor-mode control).
// ============================================================
static void TestApiFactoryPlumbsFilmSlots()
{
	std::cout << "\n[3] RISE_API thin-film factory plumbs film slots into the BSDF\n";

	UniformColorPainter*  rd     = new UniformColorPainter( RISEPel( 0.0, 0.0, 0.0 ) ); rd->addref();
	UniformColorPainter*  rs     = new UniformColorPainter( RISEPel( 1.0, 1.0, 1.0 ) ); rs->addref();
	UniformScalarPainter* rough  = new UniformScalarPainter( 0.1 ); rough->addref();
	UniformScalarPainter* subN   = new UniformScalarPainter( 0.5 ); subN->addref();
	UniformScalarPainter* subK   = new UniformScalarPainter( 2.7 ); subK->addref();
	UniformScalarPainter* filmN  = new UniformScalarPainter( 2.5 ); filmN->addref();
	UniformScalarPainter* filmK  = new UniformScalarPainter( 0.0 ); filmK->addref();
	UniformScalarPainter* filmT1 = new UniformScalarPainter( 100.0 ); filmT1->addref();
	UniformScalarPainter* filmT2 = new UniformScalarPainter( 300.0 ); filmT2->addref();

	// (a) Frozen ABI symbol still constructs a valid material (NULL films).
	IMaterial* matLegacy = 0;
	const bool okLegacy = RISE_API_CreateGGXMaterial(
		&matLegacy, *rd, *rs, *rough, *rough, *subN, *subK, eFresnelConductor, nullptr );
	Check( okLegacy && matLegacy != 0, "frozen RISE_API_CreateGGXMaterial still builds a material" );

	// Conductor-mode control through the new thin-film factory (films = NULL).
	IMaterial* matCond = 0;
	RISE_API_CreateGGXMaterialThinFilm(
		&matCond, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelConductor, nullptr, nullptr, nullptr, nullptr );

	// Two thin-film materials differing ONLY in film thickness.
	IMaterial* matThin1 = 0;
	RISE_API_CreateGGXMaterialThinFilm(
		&matThin1, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelThinFilmConductor, nullptr, filmN, filmK, filmT1 );
	IMaterial* matThin2 = 0;
	RISE_API_CreateGGXMaterialThinFilm(
		&matThin2, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelThinFilmConductor, nullptr, filmN, filmK, filmT2 );

	Check( matCond && matThin1 && matThin2, "thin-film factory built conductor + 2 thinfilm materials" );

	if( matCond && matThin1 && matThin2 ) {
		GGXBRDF* bCond  = dynamic_cast<GGXBRDF*>( matCond->GetBSDF() );
		GGXBRDF* bThin1 = dynamic_cast<GGXBRDF*>( matThin1->GetBSDF() );
		GGXBRDF* bThin2 = dynamic_cast<GGXBRDF*>( matThin2->GetBSDF() );
		Check( bCond && bThin1 && bThin2, "all three BSDFs downcast to GGXBRDF" );

		if( bCond && bThin1 && bThin2 ) {
			const double fCond  = SpectralFingerprint( bCond );
			const double fThin1 = SpectralFingerprint( bThin1 );
			const double fThin2 = SpectralFingerprint( bThin2 );
			std::cout << "    fingerprint conductor=" << fCond
					  << "  thinfilm(100nm)=" << fThin1
					  << "  thinfilm(300nm)=" << fThin2 << "\n";

			// thickness is plumbed: changing only film_thickness changes the
			// BSDF output.  A robust, scale-free comparison.
			const double dThick = std::fabs( fThin1 - fThin2 );
			const double scaleThk = std::max( std::fabs( fThin1 ), std::fabs( fThin2 ) ) + 1e-12;
			Check( dThick / scaleThk > 1e-3,
				"film_thickness is plumbed: 100nm vs 300nm give different BSDF response" );

			// the film slots actually change the result vs a bare conductor.
			const double dMode = std::fabs( fThin1 - fCond );
			const double scaleMode = std::max( std::fabs( fThin1 ), std::fabs( fCond ) ) + 1e-12;
			Check( dMode / scaleMode > 1e-3,
				"thinfilm BSDF differs from conductor BSDF (film slots take effect)" );
		}
	}

	if( matLegacy ) matLegacy->release();
	if( matCond )   matCond->release();
	if( matThin1 )  matThin1->release();
	if( matThin2 )  matThin2->release();
	rd->release(); rs->release(); rough->release();
	subN->release(); subK->release();
	filmN->release(); filmK->release(); filmT1->release(); filmT2->release();
}

//////////////////////////////////////////////////////////////////////
//  Test G: the thin-film API factory REJECTS thinfilm mode with a null
//  film_ior or film_thickness (no sensible default; the BSDF derefs both
//  unconditionally), and ACCEPTS a null film_extinction (k=0 default).
//  Regression for review round-2 P2: the scene path is guarded by Job's
//  presence contract, but RISE_API_CreateGGXMaterialThinFilm (the direct-
//  API path) was not -> the identical null-deref crash class.
//////////////////////////////////////////////////////////////////////
static void TestApiRejectsNullFilm()
{
	std::cout << "\n[4] RISE_API thin-film factory rejects null film_ior/film_thickness\n";
	
	UniformColorPainter*  rd    = new UniformColorPainter( RISEPel( 0.0, 0.0, 0.0 ) ); rd->addref();
	UniformColorPainter*  rs    = new UniformColorPainter( RISEPel( 1.0, 1.0, 1.0 ) ); rs->addref();
	UniformScalarPainter* rough = new UniformScalarPainter( 0.1 ); rough->addref();
	UniformScalarPainter* subN  = new UniformScalarPainter( 2.7 ); subN->addref();
	UniformScalarPainter* subK  = new UniformScalarPainter( 3.0 ); subK->addref();
	UniformScalarPainter* filmN = new UniformScalarPainter( 2.5 ); filmN->addref();
	UniformScalarPainter* filmT = new UniformScalarPainter( 90.0 ); filmT->addref();
	
	// (a) thinfilm + null film_ior -> reject (false, no material, no crash).
	IMaterial* m1 = 0;
	const bool ok1 = RISE_API_CreateGGXMaterialThinFilm(
		&m1, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelThinFilmConductor, nullptr, /*film_ior=*/nullptr, nullptr, filmT );
	Check( !ok1 && m1 == 0, "thinfilm + null film_ior rejected (false, no material, no crash)" );
	
	// (b) thinfilm + null film_thickness -> reject.
	IMaterial* m2 = 0;
	const bool ok2 = RISE_API_CreateGGXMaterialThinFilm(
		&m2, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelThinFilmConductor, nullptr, filmN, nullptr, /*film_thickness=*/nullptr );
	Check( !ok2 && m2 == 0, "thinfilm + null film_thickness rejected (false, no material, no crash)" );
	
	// (c) thinfilm + null film_extinction (k=0 default) -> ACCEPTED.
	IMaterial* m3 = 0;
	const bool ok3 = RISE_API_CreateGGXMaterialThinFilm(
		&m3, *rd, *rs, *rough, *rough, *subN, *subK,
		eFresnelThinFilmConductor, nullptr, filmN, /*film_extinction=*/nullptr, filmT );
	Check( ok3 && m3 != 0, "thinfilm + null film_extinction (k=0 default) accepted" );
	
	if( m3 ) m3->release();
	rd->release(); rs->release(); rough->release();
	subN->release(); subK->release(); filmN->release(); filmT->release();
}

// ============================================================
//  Test 5: dielectric_material `ar_layer` multi-layer AR parsing.
//          A valid stack registers; malformed / non-finite / zero-thickness /
//          over-8 stacks are REJECTED (hard parse failure, no material).
// ============================================================
static std::string DielectricARScene( const std::string& arLines )
{
	std::string s;
	s += "RISE ASCII SCENE 6\n";
	s += "dielectric_material\n{\n";
	s += "name dtest\n";
	s += "tau 1.0\n";
	s += "ior 1.77\n";
	s += "scattering 100000\n";
	s += arLines;
	s += "}\n";
	return s;
}

static bool ParsesDielectricAR( const char* tag, const std::string& arLines, bool& registered )
{
	const std::string path = WriteTempScene( tag, DielectricARScene( arLines ) );
	Job* job = new Job();
	job->addref();
	const bool parsed = ParseSceneFile( path, *job );
	registered = ( job->GetMaterials() && job->GetMaterials()->GetItem( "dtest" ) != 0 );
	job->release();
	std::remove( path.c_str() );
	return parsed;
}

static void TestDielectricARLayerParsing()
{
	std::cout << "\n[5] dielectric_material ar_layer multi-layer AR parsing\n";
	bool reg = false;

	// Valid 2-layer stack (3-number and 2-number/k-omitted forms both ok).
	Check(  ParsesDielectricAR( "ar_ok", "ar_layer 1.38 94.2 0\nar_layer 1.66 78.3\n", reg ) && reg,
		"valid 2-layer ar_layer stack parses and registers the material" );

	// Malformed: a single number is not a layer.
	Check( !ParsesDielectricAR( "ar_bad1", "ar_layer 1.38\n", reg ) && !reg,
		"ar_layer with one number is REJECTED (needs <n> <thickness> [k])" );

	// Non-finite token (nan/inf spelling) is rejected at the string layer.
	Check( !ParsesDielectricAR( "ar_nan", "ar_layer nan 94.2 0\n", reg ) && !reg,
		"ar_layer with a nan token is REJECTED" );

	// Zero (non-positive) thickness is a spurious extra interface -> rejected.
	Check( !ParsesDielectricAR( "ar_zero", "ar_layer 1.38 0 0\n", reg ) && !reg,
		"ar_layer with zero thickness is REJECTED" );

	// More than the 8-layer maximum is rejected (not silently truncated).
	{
		std::string many; for( int i = 0; i < 9; ++i ) many += "ar_layer 1.38 94.2 0\n";
		Check( !ParsesDielectricAR( "ar_deep", many, reg ) && !reg,
			"9 ar_layer lines (> 8 max) is REJECTED, not silently truncated" );
	}
}

int Run()
{
	std::cout << "=== ThinFilmSceneParseTest -- scene-language + API plumbing ===\n";
	GlobalLog();	// initialize the global log

	TestThinFilmParsesAndWires();
	TestCookTorranceThinFilmRejected();
	TestThinFilmMissingThicknessRejected();
	TestApiFactoryPlumbsFilmSlots();
	TestApiRejectsNullFilm();
	TestDielectricARLayerParsing();

	std::cout << "\nResults: " << s_pass << " passed, " << s_fail << " failed.\n";
	return ( s_fail == 0 ) ? 0 : 1;
}

} // namespace Suite_ThinFilmSceneParseTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "ThinFilmBRDFTest") == 0) {
		++ran;
		std::printf("\n--- [ThinFilmBRDFTest] ---\n");
		const int rc = Suite_ThinFilmBRDFTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ThinFilmBRDFTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ThinFilmIntrospectionTest") == 0) {
		++ran;
		std::printf("\n--- [ThinFilmIntrospectionTest] ---\n");
		const int rc = Suite_ThinFilmIntrospectionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ThinFilmIntrospectionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ThinFilmRGBSpectralTest") == 0) {
		++ran;
		std::printf("\n--- [ThinFilmRGBSpectralTest] ---\n");
		const int rc = Suite_ThinFilmRGBSpectralTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ThinFilmRGBSpectralTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ThinFilmSceneParseTest") == 0) {
		++ran;
		std::printf("\n--- [ThinFilmSceneParseTest] ---\n");
		const int rc = Suite_ThinFilmSceneParseTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ThinFilmSceneParseTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== ThinFilmSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
