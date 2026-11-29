//////////////////////////////////////////////////////////////////////
//
//  ExteriorIndexInvarianceTest.cpp - Regression guard for DL-290:
//    boundary models outside SSS price an immersed interface against
//    the live exterior (`RayIntersectionGeometric::ambientIOR`), not
//    against air.
//
//  THE DEFECT (same pattern as DL-49, outside SSS)
//
//    "An absolute index against 1 where a relative index is meant":
//      - Cook-Torrance conductor Fresnel and its Kulla-Conty F_avg passed
//        incident index 1 / RISEPel(1,1,1) (GGX has read ambientIOR since
//        G6; Cook-Torrance never did);
//      - the Chiang hair BCSDF read `ior` as the fibre-vs-surrounding
//        ratio the model is written in, but was handed the ABSOLUTE
//        painter value;
//      - the weave fibre lobes (FrDielectric of the fibre index) did the
//        same;
//      - BioSpec skin's outside / stratum-corneum boundary passed a literal
//        1.0 for the outside index, on entry and on exit;
//      - the four SMS evaluation rigs in ManifoldSolver.cpp built their
//        receiver record without stamping `ambientIOR`, although the IOR
//        stack was in hand, so a G6 receiver (GGX conductor) priced air;
//        uniform mode did not even forward the stack;
//      - the SMS seed walk (BuildSeedChain) started every chain at air,
//        so each chain vertex's etaI/etaT priced an immersed caster
//        against air.
//
//  THE INVARIANT (reference-free, DL-49's)
//
//    Scale every index by one factor s: exterior 1 -> s, every material
//    index n -> s*n (a conductor's k too).  Every Snell direction and
//    every Fresnel term of a RELATIVE index is unchanged, so every BSDF
//    value, every sampled direction and weight and every rendered pixel
//    must be unchanged.
//
//  WHAT EACH PART PROVES
//
//    Part A -- deterministic, function level:
//      A1  cooktorrance_material: value / valueNM / albedo scale
//          invariant; matched index (n == exterior, k = 0) reflects
//          exactly nothing.
//      A2  cooktorrance SPF, seeded twins: identical directions, krays
//          and pdfs (RGB and NM); matched index emits zero throughput.
//      A3  hair_material: value / valueNM / albedo scale invariant;
//          seeded SPF twins identical; an opaque fibre whose index matches
//          its surroundings has no R-lobe highlight.
//      A4  weave_material: value / valueNM scale invariant; seeded SPF
//          twins identical.
//      A5  biospec_skin_material: seeded SPF twins (RGB and NM) agree,
//          including a twin whose outside interface is index MATCHED.
//      A6  ManifoldSolver::ComputeTrialContribution{,NM}: the receiver
//          record carries the stack top as `ambientIOR` (and air with no
//          stack), and the NM twin hands the stack to the BSDF as the RGB
//          twin does.
//    Part B -- rendered, end to end (DL-49's black-room harness):
//      subject, spherical luminaire and pinhole camera inside a black
//      absorbing room, in air versus inside an ideal non-reflecting
//      enclosure of index 1.5 with every material index scaled by 1.5.
//      Rows: Lambertian control, Cook-Torrance (PT, BDPT, PT spectral,
//      PT HWSS), hair (PT, BDPT, PT HWSS, BDPT HWSS), weave (PT, BDPT),
//      BioSpec skin (PT, BDPT), SMS onto a GGX conductor floor lit ONLY
//      through a mirror by a shaded point light (the rigs), and SMS onto a
//      Lambertian floor through a glass sphere (the seed walk), snell and
//      uniform, RGB and spectral.  The enclosed/air image-mean ratio must
//      be 1.  One NON-gated row prints the photon-seeded SMS residual.
//    Part C -- shipped SMS/VCM comparisons on fully covered slab pixels.
//      Default SMS budgets 4096/8192 spp, full-film VCM 512/512 spp; SMS
//      uses the mask bounding rectangle without changing camera/film.
//      Four controlled replay pairs pin fixture input reproducibility.
//    Usage: [--unit-only] [--trials K (default/minimum 4; RGB uniform glass minimum 8)] [--only <label substring>]
//      [--seed-offset N] [--shipped-sms-spp N] [--uniform-sms-spp N] [--replay-only]
//
//  Author: RISE debt-cleanup, slice `debt-dl290`
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif

#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "TestTempDir.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "../src/Library/Interfaces/ISPF.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Math3D/Constants.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Utilities/IORStackSeeding.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/Utilities/ManifoldSolver.h"
#include "../src/Library/Utilities/SMSPhoton.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/StandardShader.h"
#include "../src/Library/Utilities/Color/Color_Template.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }

namespace
{
	int passCount = 0;
	int failCount = 0;
	unsigned int renderSeedOffset = 0;
	unsigned int uniformSmsSppOverride = 0;
	unsigned int shippedSmsSppOverride = 0;
	char workerOptionsPath[512] = {};

	void Check( const bool condition, const std::string& label )
	{
		if( condition ) {
			++passCount;
		} else {
			++failCount;
			std::cout << "  FAILED: " << label << std::endl;
		}
	}

	const Scalar kScale = 1.5;

	bool RelClose( const Scalar a, const Scalar b, const Scalar tol )
	{
		if( !std::isfinite( a ) || !std::isfinite( b ) ) return false;
		const Scalar m = std::fmax( std::fabs( a ), std::fabs( b ) );
		return std::fabs( a - b ) <= tol * m || std::fabs( a - b ) <= Scalar( 1e-300 );
	}
	bool RelClosePel( const RISEPel& a, const RISEPel& b, const Scalar tol )
	{
		return RelClose( a[0], b[0], tol ) && RelClose( a[1], b[1], tol ) && RelClose( a[2], b[2], tol );
	}
	Scalar RelDiff( const Scalar a, const Scalar b )
	{
		const Scalar m = std::fmax( std::fabs( a ), std::fabs( b ) );
		return m > 0 ? std::fabs( a - b ) / m : 0;
	}

	class TestSampler : public ISampler
	{
		RandomNumberGenerator rng;
	public:
		explicit TestSampler( const unsigned int seed ) : rng( seed ) {}
		Scalar Get1D() { return rng.CanonicalRandom(); }
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
	};

	//! A hit at the origin with shading/geometric normal +Z, a tangent
	//! frame (u = +X), a mid-surface UV (hair reads h = 2v - 1 from it), and
	//! the viewer ray arriving from `viewFrom` (a unit vector on the +Z side).
	RayIntersectionGeometric MakeRI( const Scalar exteriorIOR, const Vector3& viewFrom )
	{
		const Vector3 v = Vector3Ops::Normalize( viewFrom );
		RayIntersectionGeometric ri( Ray( Point3( v.x * 2, v.y * 2, v.z * 2 ), -v ), nullRasterizerState );
		ri.bHit = true;
		ri.range = 2.0;
		ri.ptIntersection = Point3( 0, 0, 0 );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = Vector3( 0, 0, 1 );
		ri.onb.CreateFromWU( Vector3( 0, 0, 1 ), Vector3( 1, 0, 0 ) );
		ri.ptCoord = Point2( 0.37, 0.64 );
		ri.ptCoord1 = ri.ptCoord;
		ri.ambientIOR = exteriorIOR;
		return ri;
	}

	const Vector3 kViews[] = {
		Vector3( 0.0, 0.0, 1.0 ), Vector3( 0.5, 0.2, 0.84 ), Vector3( -0.8, 0.3, 0.52 ), Vector3( 0.9, -0.1, 0.2 ) };
	const Vector3 kLights[] = {
		Vector3( 0.1, 0.0, 0.99 ), Vector3( -0.6, 0.2, 0.77 ), Vector3( 0.7, 0.5, 0.5 ), Vector3( -0.3, -0.9, 0.3 ),
		Vector3( 0.2, 0.3, -0.93 ) };	// the last is BELOW the surface: hair and weave transmit

	//////////////////////////////////////////////////////////////////
	// Materials, loaded through the real scene language
	//////////////////////////////////////////////////////////////////
	std::string Num( const Scalar v )
	{
		std::ostringstream s;
		s << std::setprecision( 17 ) << v;
		return s.str();
	}

	//! Cook-Torrance conductor: n = 1.5, k = 0.5 in air (a contrast chosen
	//! so the exterior matters: F0 is 0.077 against 1.0 but 0.191 when the
	//! scaled twin is priced against air).
	std::string CookTorranceChunk( const std::string& name, const Scalar s, const Scalar n, const Scalar k, const bool blackDiffuse )
	{
		return "cooktorrance_material\n{\n\tname " + name + "\n\trd " + ( blackDiffuse ? "black" : "grey" ) +
			"\n\trs white\n\tfacets 0.25\n\tior " + Num( n * s ) + "\n\textinction " + Num( k * s ) + "\n}\n\n";
	}
	std::string HairChunk( const std::string& name, const Scalar s, const Scalar sigmaA )
	{
		return "hair_material\n{\n\tname " + name + "\n\tsigma_a " + Num( sigmaA ) +
			"\n\tbeta_m 0.3\n\tbeta_n 0.3\n\talpha 2\n\tior " + Num( 1.55 * s ) + "\n}\n\n";
	}
	std::string WeaveChunk( const std::string& name, const Scalar s )
	{
		return "weave_material\n{\n\tname " + name + "\n\twarp_color reddish\n\tweft_color bluish\n\twarp_ior " +
			Num( 1.46 * s ) + "\n\tweft_ior " + Num( 1.60 * s ) + "\n}\n\n";
	}
	//! BioSpec skin.  Every layer index scales with the exterior.  The dermis
	//! index is 2.0 (not tissue-like) and the papillary layer 0.2 cm thick for
	//! one reason: the dermis Rayleigh term prices collagen (a hardcoded
	//! absolute 1.5) against the dermis index, an INTRA-tissue constant a
	//! uniform scaling cannot carry.  With these values the Rayleigh
	//! probability saturates to 1 in both twins at every visible wavelength
	//! (optical depth >= 24), so the only index-dependent physics left is
	//! what the invariant tests.
	std::string SkinChunk( const std::string& name, const Scalar s, const Scalar iorSC )
	{
		return "biospec_skin_material\n{\n\tname " + name + "\n\tior_SC " + Num( iorSC * s ) + "\n\tior_epidermis " +
			Num( 1.4 * s ) + "\n\tior_papillary_dermis " + Num( 2.0 * s ) + "\n\tior_reticular_dermis " + Num( 2.0 * s ) +
			"\n\tthickness_papillary_dermis 0.2\n\tmelanosomes_in_epidermis 0.019\n}\n\n";
	}

	std::string PainterPreamble()
	{
		return "uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"uniformcolor_painter\n{\n\tname black\n\tcolor 0 0 0\n}\n\n"
			"uniformcolor_painter\n{\n\tname grey\n\tcolor 0.3 0.25 0.2\n}\n\n"
			"uniformcolor_painter\n{\n\tname reddish\n\tcolor 0.7 0.3 0.2\n}\n\n"
			"uniformcolor_painter\n{\n\tname bluish\n\tcolor 0.2 0.3 0.7\n}\n\n";
	}

	std::string WriteScene( const std::string& text, const std::string& tag )
	{
		char path[1024];
		std::snprintf( path, sizeof( path ), "%s/dl290_invariance_%s_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(), tag.c_str(), static_cast<int>( ::getpid() ) );
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return std::string();
		ofs << text;
		ofs.close();
		return std::string( path );
	}

	struct MaterialJob
	{
		IJobPriv* job;
		std::string path;
		MaterialJob() : job( nullptr ) {}
		~MaterialJob() { safe_release( job ); if( !path.empty() ) std::remove( path.c_str() ); }
		bool Load( const std::string& materials )
		{
			path = WriteScene( "RISE ASCII SCENE 7\n" + PainterPreamble() + materials, "materials" );
			if( path.empty() ) return false;
			if( !RISE_CreateJobPriv( &job ) || !job ) return false;
			return job->LoadAsciiSceneViaCst( path.c_str() );
		}
		const IMaterial* Get( const char* name ) const
		{
			return job && job->GetMaterials() ? job->GetMaterials()->GetItem( name ) : nullptr;
		}
	};

	//! value / valueNM / albedo of `a` at exterior 1 against `b` at exterior s.
	//! Returns the worst relative difference; checks each within `tol`.
	Scalar CompareBSDF( const IBSDF& a, const IBSDF& b, const Scalar extA, const Scalar extB,
		const Scalar tol, const std::string& label, const bool withAlbedo )
	{
		Scalar worst = 0;
		bool allOk = true, anyNonZero = false;
		for( const Vector3& view : kViews ) {
			const RayIntersectionGeometric riA = MakeRI( extA, view );
			const RayIntersectionGeometric riB = MakeRI( extB, view );
			for( const Vector3& l : kLights ) {
				const Vector3 light = Vector3Ops::Normalize( l );
				const RISEPel fa = a.value( light, riA ), fb = b.value( light, riB );
				for( const Scalar nm : { 450.0, 550.0, 650.0 } ) {
					const Scalar ga = a.valueNM( light, riA, nm ), gb = b.valueNM( light, riB, nm );
					worst = std::fmax( worst, RelDiff( ga, gb ) );
					if( !RelClose( ga, gb, tol ) ) allOk = false;
					if( ga > 0 ) anyNonZero = true;
				}
				for( int c = 0; c < 3; ++c ) worst = std::fmax( worst, RelDiff( fa[c], fb[c] ) );
				if( !RelClosePel( fa, fb, tol ) ) allOk = false;
				if( ColorMath::MaxValue( fa ) > 0 ) anyNonZero = true;
			}
			if( withAlbedo ) {
				const RISEPel aa = a.albedo( riA ), ab = b.albedo( riB );
				for( int c = 0; c < 3; ++c ) worst = std::fmax( worst, RelDiff( aa[c], ab[c] ) );
				if( !RelClosePel( aa, ab, tol ) ) allOk = false;
			}
		}
		std::cout << "    " << label << ": worst relative difference " << std::setprecision( 6 ) << worst << std::endl;
		Check( anyNonZero, label + ": (sanity) the configuration reflects" );
		Check( allOk, label + ": value/valueNM" + ( withAlbedo ? "/albedo" : "" ) + " scale invariant" );
		return worst;
	}

	//! Seeded SPF twins: the same random stream through `a` at exterior 1 and
	//! `b` at exterior s.  Every emitted ray must agree in count, direction,
	//! kray / krayNM and pdf.  Returns the fraction of calls that agree.
	Scalar CompareSPF( const ISPF& a, const ISPF& b, const Scalar extA, const Scalar extB,
		const bool bNM, const unsigned int calls, const Scalar tol, const std::string& label )
	{
		unsigned int agree = 0, emitted = 0;
		for( unsigned int i = 0; i < calls; ++i ) {
			const Vector3& view = kViews[i % 4];
			const RayIntersectionGeometric riA = MakeRI( extA, view );
			const RayIntersectionGeometric riB = MakeRI( extB, view );
			const IORStack stackA( extA ), stackB( extB );
			TestSampler sa( 290000 + i ), sb( 290000 + i );
			ScatteredRayContainer ca, cb;
			const Scalar nm = 400.0 + 300.0 * ( ( i * 7919 ) % 1000 ) / 1000.0;
			if( bNM ) {
				a.ScatterNM( riA, sa, nm, ca, stackA );
				b.ScatterNM( riB, sb, nm, cb, stackB );
			} else {
				a.Scatter( riA, sa, ca, stackA );
				b.Scatter( riB, sb, cb, stackB );
			}
			bool same = ca.Count() == cb.Count();
			for( unsigned int r = 0; same && r < ca.Count(); ++r ) {
				const ScatteredRay& x = ca[r];
				const ScatteredRay& y = cb[r];
				const Vector3 dx = x.ray.Dir(), dy = y.ray.Dir();
				same = std::fabs( dx.x - dy.x ) < 1e-9 && std::fabs( dx.y - dy.y ) < 1e-9 && std::fabs( dx.z - dy.z ) < 1e-9
					&& ( bNM ? RelClose( x.krayNM, y.krayNM, tol ) : RelClosePel( x.kray, y.kray, tol ) )
					&& RelClose( x.pdf, y.pdf, tol );
			}
			if( ca.Count() > 0 ) ++emitted;
			if( same ) ++agree;
		}
		const Scalar frac = Scalar( agree ) / Scalar( calls );
		std::cout << "    " << label << ": " << agree << "/" << calls << " seeded twins agree (" << emitted << " emitted)" << std::endl;
		Check( emitted > calls / 10, label + ": (sanity) the SPF emits" );
		return frac;
	}

	//////////////////////////////////////////////////////////////////
	// A1/A2 -- Cook-Torrance
	//////////////////////////////////////////////////////////////////
	void TestCookTorrance( const MaterialJob& mj )
	{
		std::cout << "A1/A2: cooktorrance_material conductor Fresnel is a relative-index interface" << std::endl;
		const IMaterial* air = mj.Get( "ct_air" );
		const IMaterial* scaled = mj.Get( "ct_scaled" );
		const IMaterial* matched = mj.Get( "ct_matched" );
		Check( air && scaled && matched && air->GetBSDF() && air->GetSPF(), "A1: Cook-Torrance materials load" );
		if( !( air && scaled && matched && air->GetBSDF() && air->GetSPF() ) ) return;
		CompareBSDF( *air->GetBSDF(), *scaled->GetBSDF(), 1.0, kScale, 1e-9, "A1 cooktorrance BSDF", true );

		// Matched index (n == exterior, k = 0, black diffuse): no interface.
		// The conductor Fresnel then reads (cos - a)^2-type cancellations,
		// so "nothing" is rounding-level, not a literal 0.  The NM value
		// also carries the black diffuse painter's Jakob-Hanika uplift
		// residual (~2.5e-5 / pi); it is removed by differencing against a
		// twin whose SPECULAR colour is black too (same diffuse residual,
		// no specular term at any index).
		const IMaterial* matchedNoSpec = mj.Get( "ct_matched_nospec" );
		Check( matchedNoSpec && matchedNoSpec->GetBSDF(), "A1: matched no-specular twin loads" );
		if( !( matchedNoSpec && matchedNoSpec->GetBSDF() ) ) return;
		Scalar maxMatched = 0, maxMatchedNM = 0, maxAirControl = 0;
		for( const Vector3& view : kViews ) {
			const RayIntersectionGeometric riM = MakeRI( 1.5, view );
			const RayIntersectionGeometric riAir = MakeRI( 1.0, view );
			for( const Vector3& l : kLights ) {
				const Vector3 light = Vector3Ops::Normalize( l );
				maxMatched = std::fmax( maxMatched, ColorMath::MaxValue( matched->GetBSDF()->value( light, riM ) ) );
				maxMatchedNM = std::fmax( maxMatchedNM, std::fabs( matched->GetBSDF()->valueNM( light, riM, 550.0 ) -
					matchedNoSpec->GetBSDF()->valueNM( light, riM, 550.0 ) ) );
				maxAirControl = std::fmax( maxAirControl, ColorMath::MaxValue( matched->GetBSDF()->value( light, riAir ) ) );
			}
		}
		std::cout << "    matched index (1.5 in 1.5, k=0): max value RGB " << maxMatched << "  NM specular " << maxMatchedNM
			<< "  (same material in air: " << maxAirControl << ")" << std::endl;
		Check( maxAirControl > 0.05, "A1: (sanity) the matched material reflects in air" );
		Check( maxMatched <= 1e-12 * maxAirControl, "A1: matched index reflects nothing (value, rounding level)" );
		Check( maxMatchedNM <= 1e-12 * maxAirControl, "A1: matched index reflects nothing (valueNM specular, rounding level)" );

		const Scalar rgb = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, false, 2048, 1e-9, "A2 cooktorrance SPF RGB" );
		const Scalar nm = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, true, 2048, 1e-9, "A2 cooktorrance SPF NM" );
		Check( rgb == 1.0, "A2: cooktorrance SPF RGB seeded twins identical" );
		Check( nm == 1.0, "A2: cooktorrance SPF NM seeded twins identical" );

		// Matched index: every emitted ray carries zero throughput.
		Scalar maxKray = 0;
		unsigned int emitted = 0;
		for( unsigned int i = 0; i < 1024; ++i ) {
			const RayIntersectionGeometric ri = MakeRI( 1.5, kViews[i % 4] );
			const IORStack stack( 1.5 );
			TestSampler s( 7000 + i ), s2( 9000 + i );
			ScatteredRayContainer c, c2;
			matched->GetSPF()->Scatter( ri, s, c, stack );
			matched->GetSPF()->ScatterNM( ri, s2, 550.0, c2, stack );
			for( unsigned int r = 0; r < c.Count(); ++r ) { maxKray = std::fmax( maxKray, ColorMath::MaxValue( c[r].kray ) ); ++emitted; }
			for( unsigned int r = 0; r < c2.Count(); ++r ) { maxKray = std::fmax( maxKray, c2[r].krayNM ); ++emitted; }
		}
		std::cout << "    matched index SPF: " << emitted << " rays, max kray " << maxKray << std::endl;
		Check( emitted > 100 && maxKray <= 1e-12, "A2: matched index SPF emits zero throughput (RGB and NM, rounding level)" );

		// The aggregate density does not read the Fresnel (lobe selection is
		// by specular colour): a consistency pin that the Pdf replay stays
		// equal between twins.
		bool pdfOk = true;
		for( const Vector3& view : kViews ) {
			const RayIntersectionGeometric riA = MakeRI( 1.0, view ), riB = MakeRI( kScale, view );
			const IORStack sA( 1.0 ), sB( kScale );
			for( const Vector3& l : kLights ) {
				const Vector3 d = Vector3Ops::Normalize( l );
				if( !RelClose( air->GetSPF()->Pdf( riA, d, sA ), scaled->GetSPF()->Pdf( riB, d, sB ), 1e-12 ) ) pdfOk = false;
				if( !RelClose( air->GetSPF()->PdfNM( riA, d, 550.0, sA ), scaled->GetSPF()->PdfNM( riB, d, 550.0, sB ), 1e-12 ) ) pdfOk = false;
			}
		}
		Check( pdfOk, "A2: cooktorrance Pdf/PdfNM twins equal (consistency pin)" );
	}

	//////////////////////////////////////////////////////////////////
	// A3 -- hair
	//////////////////////////////////////////////////////////////////
	void TestHair( const MaterialJob& mj )
	{
		std::cout << "A3: hair_material eta is the fibre-vs-surrounding ratio" << std::endl;
		const IMaterial* air = mj.Get( "hair_air" );
		const IMaterial* scaled = mj.Get( "hair_scaled" );
		const IMaterial* opaque = mj.Get( "hair_opaque_matched" );
		Check( air && scaled && opaque && air->GetBSDF() && air->GetSPF(), "A3: hair materials load" );
		if( !( air && scaled && opaque && air->GetBSDF() && air->GetSPF() ) ) return;
		CompareBSDF( *air->GetBSDF(), *scaled->GetBSDF(), 1.0, kScale, 1e-9, "A3 hair BSDF", true );
		const Scalar rgb = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, false, 2048, 1e-9, "A3 hair SPF RGB" );
		const Scalar nm = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, true, 2048, 1e-9, "A3 hair SPF NM" );
		Check( rgb == 1.0, "A3: hair SPF RGB seeded twins identical" );
		Check( nm == 1.0, "A3: hair SPF NM seeded twins identical" );

		// An opaque fibre (sigma_a huge: every transmissive order dies) whose
		// index MATCHES its surroundings (1.55 inside 1.55) has no surface
		// reflection left: the R lobe is Fresnel-weighted and the relative
		// index is 1.  The same fibre in air keeps its white highlight.
		Scalar maxMatched = 0, maxAir = 0;
		for( const Vector3& view : kViews ) {
			const RayIntersectionGeometric riM = MakeRI( 1.55, view ), riA = MakeRI( 1.0, view );
			for( const Vector3& l : kLights ) {
				const Vector3 light = Vector3Ops::Normalize( l );
				maxMatched = std::fmax( maxMatched, ColorMath::MaxValue( opaque->GetBSDF()->value( light, riM ) ) );
				maxAir = std::fmax( maxAir, ColorMath::MaxValue( opaque->GetBSDF()->value( light, riA ) ) );
			}
		}
		std::cout << "    opaque fibre, matched index: max value " << maxMatched << "  (same fibre in air: " << maxAir << ")" << std::endl;
		Check( maxAir > 1e-3, "A3: (sanity) the opaque fibre has a highlight in air" );
		Check( maxMatched < 1e-9 * maxAir, "A3: matched-index opaque fibre has no R-lobe highlight" );
	}

	//////////////////////////////////////////////////////////////////
	// A4 -- weave
	//////////////////////////////////////////////////////////////////
	void TestWeave( const MaterialJob& mj )
	{
		std::cout << "A4: weave_material fibre Fresnel is a relative-index interface" << std::endl;
		const IMaterial* air = mj.Get( "weave_air" );
		const IMaterial* scaled = mj.Get( "weave_scaled" );
		Check( air && scaled && air->GetBSDF() && air->GetSPF(), "A4: weave materials load" );
		if( !( air && scaled && air->GetBSDF() && air->GetSPF() ) ) return;
		CompareBSDF( *air->GetBSDF(), *scaled->GetBSDF(), 1.0, kScale, 1e-9, "A4 weave BSDF", false );
		const Scalar rgb = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, false, 2048, 1e-9, "A4 weave SPF RGB" );
		const Scalar nm = CompareSPF( *air->GetSPF(), *scaled->GetSPF(), 1.0, kScale, true, 2048, 1e-9, "A4 weave SPF NM" );
		Check( rgb == 1.0, "A4: weave SPF RGB seeded twins identical" );
		Check( nm == 1.0, "A4: weave SPF NM seeded twins identical" );
	}

	//////////////////////////////////////////////////////////////////
	// A5 -- BioSpec skin
	//////////////////////////////////////////////////////////////////
	void TestSkin( const MaterialJob& mj )
	{
		std::cout << "A5: biospec_skin_material outside boundary is against the live exterior" << std::endl;
		struct Pair { const char* air; const char* scaled; Scalar ext; const char* tag; };
		// The second pair's outer interface is index MATCHED: stratum
		// corneum 1.0 in air, twinned with 1.5 inside 1.5.
		const Pair pairs[] = { { "skin_air", "skin_scaled", kScale, "generic" }, { "skin_air_matched", "skin_scaled_matched", kScale, "matched outer interface" } };
		for( const Pair& p : pairs ) {
			const IMaterial* a = mj.Get( p.air );
			const IMaterial* b = mj.Get( p.scaled );
			Check( a && b && a->GetSPF() && b->GetSPF(), std::string( "A5: skin materials load (" ) + p.tag + ")" );
			if( !( a && b && a->GetSPF() && b->GetSPF() ) ) continue;
			// Seeded twins agree except where a sampler draw lands inside a
			// last-bit difference of two Fresnel/Snell evaluations (a 1.5x
			// scaled index is not the same float operation), after which the
			// two random walks consume the stream differently: >= 99.5 %.
			const Scalar rgb = CompareSPF( *a->GetSPF(), *b->GetSPF(), 1.0, p.ext, false, 8192, 1e-9, std::string( "A5 skin SPF RGB, " ) + p.tag );
			const Scalar nm = CompareSPF( *a->GetSPF(), *b->GetSPF(), 1.0, p.ext, true, 8192, 1e-9, std::string( "A5 skin SPF NM, " ) + p.tag );
			Check( rgb >= 0.995, std::string( "A5: skin SPF RGB seeded twins agree (" ) + p.tag + ")" );
			Check( nm >= 0.995, std::string( "A5: skin SPF NM seeded twins agree (" ) + p.tag + ")" );
		}
	}

	//////////////////////////////////////////////////////////////////
	// A6 -- SMS evaluation rigs
	//////////////////////////////////////////////////////////////////
	class RecordingBSDF : public virtual IBSDF, public virtual Reference
	{
	public:
		mutable Scalar lastAmbient = -1;
		mutable const IORStack* lastStack = nullptr;
		mutable int statefulCalls = 0;
		RecordingBSDF() {}
		RISEPel value( const Vector3&, const RayIntersectionGeometric& ri ) const override { lastAmbient = ri.ambientIOR; return RISEPel( 1, 1, 1 ); }
		Scalar valueNM( const Vector3&, const RayIntersectionGeometric& ri, const Scalar ) const override { lastAmbient = ri.ambientIOR; return 1.0; }
		RISEPel valueStateful( const Vector3& v, const RayIntersectionGeometric& ri, const IORStack* p ) const override
		{ ++statefulCalls; lastStack = p; return value( v, ri ); }
		Scalar valueStatefulNM( const Vector3& v, const RayIntersectionGeometric& ri, const Scalar nm, const IORStack* p ) const override
		{ ++statefulCalls; lastStack = p; return valueNM( v, ri, nm ); }
		RISEPel albedo( const RayIntersectionGeometric& ) const override { return RISEPel( 1, 1, 1 ); }
	protected:
		virtual ~RecordingBSDF() {}
	};

	void TestSMSRigs()
	{
		std::cout << "A6: SMS evaluation rigs stamp the receiver's exterior index" << std::endl;
		// An empty scene: the chain's external segments are then trivially
		// unoccluded, and the receiver BSDF is reached.
		const std::string path = WriteScene( "RISE ASCII SCENE 7\n" + PainterPreamble(), "sms_empty" );
		IJobPriv* job = nullptr;
		const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
		Check( loaded, "A6: empty scene loads" );
		if( !loaded ) { safe_release( job ); return; }
		StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
		RayCaster* caster = new RayCaster( false, 8, *shader, false );
		caster->AttachScene( job->GetScene() );
		ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
		RecordingBSDF* bsdf = new RecordingBSDF();

		ManifoldResult mr;
		mr.valid = true;
		ManifoldVertex mv;
		mv.position = Point3( 0.3, 1.0, 0.0 );
		mv.normal = Vector3( 0, -1, 0 );
		mv.geomNormal = Vector3( 0, -1, 0 );
		mr.specularChain.push_back( mv );
		LightSample ls;
		ls.position = Point3( 0.6, 0.2, 0.0 );
		ls.normal = Vector3( 0, 1, 0 );
		ls.Le = RISEPel( 1, 1, 1 );
		ls.isDelta = true;
		ls.pLight = nullptr;

		OrthonormalBasis3D onb;
		onb.CreateFromW( Vector3( 0, 1, 0 ) );
		const Point3 pos( 0, 0, 0 );
		const Vector3 wo = Vector3Ops::Normalize( Vector3( -0.3, 1.0, 0.1 ) );
		const IORStack water( 1.33 );
		const IORStack glassy( 1.5 );

		struct Case { const IORStack* stack; Scalar expected; const char* tag; };
		const Case cases[] = { { &water, 1.33, "stack top 1.33" }, { &glassy, 1.5, "stack top 1.5" }, { nullptr, 1.0, "no stack (air)" } };
		for( const Case& c : cases ) {
			Vector3 dir;
			RISEPel contrib;
			bsdf->lastAmbient = -1; bsdf->lastStack = nullptr; bsdf->statefulCalls = 0;
			solver->ComputeTrialContribution( pos, Vector3( 0, 1, 0 ), Vector3( 0, 1, 0 ), onb, wo, bsdf, ls, mr, *caster,
				dir, contrib, true, nullptr, c.stack );
			std::cout << "    RGB " << c.tag << ": receiver ambientIOR " << bsdf->lastAmbient << std::endl;
			Check( bsdf->lastAmbient == c.expected, std::string( "A6: ComputeTrialContribution receiver ambientIOR, " ) + c.tag );
			Check( bsdf->statefulCalls == 1 && bsdf->lastStack == c.stack, std::string( "A6: ComputeTrialContribution hands the stack to the BSDF, " ) + c.tag );

			Scalar contribNM = 0;
			bsdf->lastAmbient = -1; bsdf->lastStack = nullptr; bsdf->statefulCalls = 0;
			solver->ComputeTrialContributionNM( pos, Vector3( 0, 1, 0 ), Vector3( 0, 1, 0 ), onb, wo, bsdf, ls, mr, *caster,
				550.0, dir, contribNM, true, nullptr, c.stack );
			std::cout << "    NM  " << c.tag << ": receiver ambientIOR " << bsdf->lastAmbient << " (stateful calls " << bsdf->statefulCalls << ")" << std::endl;
			Check( bsdf->lastAmbient == c.expected, std::string( "A6: ComputeTrialContributionNM receiver ambientIOR, " ) + c.tag );
			Check( bsdf->statefulCalls == 1 && bsdf->lastStack == c.stack, std::string( "A6: ComputeTrialContributionNM hands the stack to the BSDF, " ) + c.tag );
		}
		// DL-434: unfold a planar mirror to a virtual light at (0.6,2,0).
		// The point-light geometric factor is independently 1 / 4.36.
		mv.isReflection = true;
		mv.canRefract = false;
		mv.valid = true;
		mv.dpdu = Vector3( 1, 0, 0 );
		mv.dpdv = Vector3( 0, 0, 1 );
		mr.specularChain[0] = mv;
		mr.contribution = RISEPel( 1, 1, 1 );
		ls.position = Point3( 0.6, 0, 0 );
		ls.pdfPosition = ls.pdfSelect = 1;
		const Scalar expectedGeo = 1.0 / ( 0.6 * 0.6 + 2.0 * 2.0 );
		for( const Scalar cap : { Scalar(-1), Scalar(0), Scalar(0.01), Scalar(1) } ) {
			ManifoldSolverConfig cfg;
			cfg.maxGeometricTerm = cap;
			ManifoldSolver* cappedSolver = new ManifoldSolver( cfg );
			Scalar rawGeo = -1, cappedGeo = -1;
			Vector3 dir;
			RISEPel raw, capped;
			const bool rgbRaw = cappedSolver->ComputeTrialContribution( pos, Vector3(0,1,0), Vector3(0,1,0), onb, wo, bsdf, ls, mr, *caster,
				dir, raw, false, &rawGeo );
			const bool rgbCapped = cappedSolver->ComputeTrialContribution( pos, Vector3(0,1,0), Vector3(0,1,0), onb, wo, bsdf, ls, mr, *caster,
				dir, capped, true, &cappedGeo );
			const Scalar expectedRatio = cap > 0 ? std::min( cap, expectedGeo ) / expectedGeo : 1;
			Check( rgbRaw && rgbCapped && std::isfinite(raw.r) && std::isfinite(capped.r) && raw.r > 0 && capped.r > 0, "A6 clamp: RGB mirror contributions finite and positive" );
			Check( std::fabs(rawGeo-expectedGeo)<1e-10 && std::fabs(cappedGeo-expectedGeo)<1e-10,
				"A6 clamp: RGB exports the unclamped virtual-light geometric factor" );
			Check( raw.r > 0 && std::fabs(capped.r/raw.r-expectedRatio)<1e-10,
				"A6 clamp: RGB honors positive caps and disables nonpositive caps" );
			Scalar rawNM = 0, cappedNM = 0;
			rawGeo = cappedGeo = -1;
			const bool nmRaw = cappedSolver->ComputeTrialContributionNM( pos, Vector3(0,1,0), Vector3(0,1,0), onb, wo, bsdf, ls, mr, *caster,
				550, dir, rawNM, false, &rawGeo );
			const bool nmCapped = cappedSolver->ComputeTrialContributionNM( pos, Vector3(0,1,0), Vector3(0,1,0), onb, wo, bsdf, ls, mr, *caster,
				550, dir, cappedNM, true, &cappedGeo );
			Check( nmRaw && nmCapped && std::isfinite(rawNM) && std::isfinite(cappedNM) && rawNM > 0 && cappedNM > 0, "A6 clamp: NM mirror contributions finite and positive" );
			Check( std::fabs(rawGeo-expectedGeo)<1e-10 && std::fabs(cappedGeo-expectedGeo)<1e-10,
				"A6 clamp: NM exports the unclamped virtual-light geometric factor" );
			Check( rawNM > 0 && std::fabs(cappedNM/rawNM-expectedRatio)<1e-10,
				"A6 clamp: NM honors positive caps and disables nonpositive caps" );
			safe_release( cappedSolver );
		}
		safe_release( bsdf );
		safe_release( solver );
		safe_release( caster );
		safe_release( shader );
		safe_release( job );
		std::remove( path.c_str() );
	}

	//! A7 (DL-290 review P1-2 / round-2 P1-A): the seed walk's etaI/etaT
	//! across an open sheet it never entered.  Two geometries reach that
	//! branch: (a) slabs-from-planes -- the walk (or the camera path that
	//! built the receiver stack) entered through a SIBLING sheet, and
	//! leaving the slab leaves that entry; (b) a sheet crossed inside a
	//! medium that ENCLOSES the crossing (or the root) -- the far side is
	//! that medium.  Every configuration the round-2 review probed:
	//! equal, UNEQUAL and NEAR-equal slabs, in air and inside a closed
	//! 1.33 box, a walk that STARTS inside an unequal slab (the camera
	//! pushed the top sheet), and lone sheets in air and inside boxes of
	//! a different and of the SAME index (the old "enclosure tie").  The
	//! receiver stack comes from IORStackSeeding (the closed box) plus,
	//! for the inside-the-slab case, the sheet the camera crossed.
	//! Pre-review code priced every far side as 1.0; round 1 decided (a)
	//! vs (b) by comparing indices, which ends an unequal slab inside the
	//! sibling's glass, leaves a near-matched vertex at a near-equal one,
	//! and pops a same-index enclosure.
	void TestSeedWalkOpenSheets()
	{
		std::cout << "A7: SMS seed walk across open sheets (containment, not index value)" << std::endl;
		const std::string up = "\tpta -0.6 0 -0.6\n\tptb -0.6 0 0.6\n\tptc 0.6 0 0.6\n\tptd 0.6 0 -0.6\n";
		const std::string down = "\tpta -0.6 0 -0.6\n\tptb 0.6 0 -0.6\n\tptc 0.6 0 0.6\n\tptd -0.6 0 0.6\n";
		struct Case {
			const char* tag;
			Scalar top;			//!< index of the up-facing sheet at y 0.55
			Scalar bottom;		//!< index of the down-facing sheet at y 0.45 (<= 0: none)
			Scalar box;			//!< index of a closed box enclosing everything (<= 0: none)
			bool startInside;	//!< walk from between the sheets downward, top sheet pre-pushed
			Scalar expect[4];	//!< etaI, etaT of vertex 0, then of vertex 1 (<= 0: no vertex 1)
		};
		const Case cases[] = {
			{ "equal slab 2.2/2.2, air",               2.2,       2.2, 0,    false, { 1.0,  2.2, 2.2,       1.0  } },
			{ "UNEQUAL slab 1.8/2.2, air",             1.8,       2.2, 0,    false, { 1.0,  2.2, 1.8,       1.0  } },
			{ "NEAR-equal slab 2.2000002/2.2, air",    2.2000002, 2.2, 0,    false, { 1.0,  2.2, 2.2000002, 1.0  } },
			{ "equal slab 2.2/2.2 in a 1.33 box",      2.2,       2.2, 1.33, false, { 1.33, 2.2, 2.2,       1.33 } },
			{ "UNEQUAL slab 1.8/2.2 in a 1.33 box",    1.8,       2.2, 1.33, false, { 1.33, 2.2, 1.8,       1.33 } },
			{ "inside UNEQUAL slab, walking down",     1.8,       2.2, 0,    true,  { 2.2,  1.0, 0,         0    } },
			{ "lone 2.2 sheet, air",                   2.2,       0,   0,    false, { 2.2,  1.0, 0,         0    } },
			{ "lone 2.2 sheet in a 1.33 box",          2.2,       0,   1.33, false, { 2.2,  1.33, 0,        0    } },
			{ "lone 1.5 sheet in a 1.5 box (the tie)", 1.5,       0,   1.5,  false, { 1.5,  1.5, 0,         0    } },
		};
		for( const Case& c : cases ) {
			std::ostringstream o;
			o << std::setprecision( 17 );
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname top_mat\n\tior " << c.top << "\n\trefractance white\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname top_geo\n" << up << "}\n\n";
			o << "standard_object\n{\n\tname top_sheet\n\tgeometry top_geo\n\tposition 0 0.55 0\n\tmaterial top_mat\n}\n\n";
			if( c.bottom > 0 ) {
				o << "perfectrefractor_material\n{\n\tname bot_mat\n\tior " << c.bottom << "\n\trefractance white\n}\n\n";
				o << "clippedplane_geometry\n{\n\tname bot_geo\n" << down << "}\n\n";
				o << "standard_object\n{\n\tname bot_sheet\n\tgeometry bot_geo\n\tposition 0 0.45 0\n\tmaterial bot_mat\n}\n\n";
			}
			if( c.box > 0 ) {
				o << "perfectrefractor_material\n{\n\tname box_mat\n\tior " << c.box << "\n\trefractance white\n}\n\n";
				o << "box_geometry\n{\n\tname box_geo\n\twidth 6\n\theight 6\n\tdepth 6\n}\n\n";
				o << "standard_object\n{\n\tname box\n\tgeometry box_geo\n\tposition 0 0.5 0\n\tmaterial box_mat\n}\n\n";
			}
			const std::string tag = c.tag;
			const std::string path = WriteScene( o.str(), "seedwalk" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, "A7: scene loads, " + tag );
			if( !loaded ) { safe_release( job ); std::remove( path.c_str() ); continue; }
			StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
			RayCaster* caster = new RayCaster( false, 8, *shader, false );
			caster->AttachScene( job->GetScene() );
			ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
			// Slightly off-axis so no hit is exactly at normal incidence.
			const Point3 start = c.startInside ? Point3( 0.05, 0.5, 0.02 ) : Point3( 0.05, 0, 0.02 );
			const Point3 end = c.startInside ? Point3( 0.1, -1.0, 0.05 ) : Point3( 0.1, 1.5, 0.05 );
			IORStack receiver( 1.0 );
			IORStackSeeding::SeedFromPoint( receiver, start, *job->GetScene() );
			if( c.startInside ) {
				const IObjectPriv* pTop = job->GetScene()->GetObjects()->GetItem( "top_sheet" );
				Check( pTop != nullptr, "A7: top sheet found, " + tag );
				receiver.SetCurrentObject( pTop );
				receiver.push( c.top );
			}
			std::vector<ManifoldVertex> chain;
			solver->BuildSeedChain( start, end, *job->GetScene(), *caster, chain, true, &receiver );
			std::cout << std::setprecision( 9 ) << "    " << tag << ": receiver top " << receiver.top() << ", " << chain.size() << " vertices";
			for( const ManifoldVertex& v : chain ) std::cout << "  [" << v.etaI << " -> " << v.etaT << ( v.isExiting ? " exit" : " entry" ) << "]";
			std::cout << std::endl;
			const std::size_t want = c.expect[2] > 0 ? 2 : 1;
			bool ok = chain.size() == want;
			for( std::size_t k = 0; ok && k < want; ++k ) {
				ok = std::fabs( chain[k].etaI - c.expect[2 * k] ) < 1e-12 && std::fabs( chain[k].etaT - c.expect[2 * k + 1] ) < 1e-12;
			}
			Check( ok, "A7: seed-walk etas, " + tag );
			safe_release( solver );
			safe_release( caster );
			safe_release( shader );
			safe_release( job );
			std::remove( path.c_str() );
		}
	}

    //! A7 containment regressions: T6 sibling sheet, reverse walks, and
    //! T5c inward closed mesh. Promoted to gates by DL-382.
	void TestSeedWalkKnownFailures()
	{
		std::cout << "A7: gated seed-walk containment regressions" << std::endl;
		const std::string up = "\tpta -0.6 0 -0.6\n\tptb -0.6 0 0.6\n\tptc 0.6 0 0.6\n\tptd 0.6 0 -0.6\n";
		const std::string down = "\tpta -0.6 0 -0.6\n\tptb 0.6 0 -0.6\n\tptc 0.6 0 0.6\n\tptd -0.6 0 0.6\n";
		struct KF { const char* tag; std::string scene; const char* pushObj; Scalar pushIor; Point3 start; Point3 end; std::vector<Scalar> expect; };
		std::vector<KF> cases;
		std::vector<std::string> tempFiles;
		{
			std::ostringstream o;
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname slab_mat\n\tior 2.2\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname lone_mat\n\tior 1.5\n\trefractance white\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname up_geo\n" << up << "}\n\n";
			o << "clippedplane_geometry\n{\n\tname down_geo\n" << down << "}\n\n";
			o << "standard_object\n{\n\tname bot_sheet\n\tgeometry down_geo\n\tposition 0 0.45 0\n\tmaterial slab_mat\n}\n\n";
			o << "standard_object\n{\n\tname lone_sheet\n\tgeometry up_geo\n\tposition 0 0.5 0\n\tmaterial lone_mat\n}\n\n";
			o << "standard_object\n{\n\tname top_sheet\n\tgeometry up_geo\n\tposition 0 0.55 0\n\tmaterial slab_mat\n}\n\n";
			cases.push_back( KF{ "T6 lone 1.5 sheet inside an open two-sheet 2.2 slab", o.str(), nullptr, 0,
				Point3( 0.05, 0, 0.02 ), Point3( 0.1, 1.5, 0.05 ), { 1.0, 2.2, 1.5, 2.2, 2.2, 1.0 } } );
			cases.push_back( KF{ "T6 reverse walk", o.str(), nullptr, 0,
				Point3( 0.1, 1.5, 0.05 ), Point3( 0.05, 0, 0.02 ), { 1.0, 2.2, 2.2, 1.5, 2.2, 1.0 } } );
		}
		{
			// A closed water cube (a single-sided RAW2 mesh) wound INWARD --
			// every triangle's winding normal points into the solid -- already
			// on the receiver stack because the camera path entered it; a lone
			// 2.2 sheet inside it.
			char meshPath[1024];
			std::snprintf( meshPath, sizeof( meshPath ), "%s/dl290_invariance_inward_%d.rawmesh2", RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>( ::getpid() ) );
			{
				const double h = 2.0, cy = 0.5;
				std::vector<Point3> P;
				for( int k = 0; k < 8; ++k ) P.push_back( Point3( ( k & 1 ) ? h : -h, cy + ( ( k & 2 ) ? h : -h ), ( k & 4 ) ? h : -h ) );
				const int quads[6][4] = { {0,2,6,4}, {1,3,7,5}, {0,1,5,4}, {2,3,7,6}, {0,1,3,2}, {4,5,7,6} };
				std::vector<int> tris;
				const Point3 centre( 0, cy, 0 );
				for( const auto& q : quads ) {
					const int t2[2][3] = { { q[0], q[1], q[2] }, { q[0], q[2], q[3] } };
					for( const auto& t : t2 ) {
						const Vector3 n = Vector3Ops::Cross( Vector3Ops::mkVector3( P[t[1]], P[t[0]] ), Vector3Ops::mkVector3( P[t[2]], P[t[0]] ) );
						const Point3 c( ( P[t[0]].x + P[t[1]].x + P[t[2]].x ) / 3, ( P[t[0]].y + P[t[1]].y + P[t[2]].y ) / 3, ( P[t[0]].z + P[t[1]].z + P[t[2]].z ) / 3 );
						const bool inward = Vector3Ops::Dot( n, Vector3Ops::mkVector3( c, centre ) ) < 0;
						tris.push_back( t[0] );
						tris.push_back( inward ? t[1] : t[2] );
						tris.push_back( inward ? t[2] : t[1] );
					}
				}
				std::ofstream m( meshPath );
				m << "8 12\n";
				for( const Point3& p : P ) {
					const Vector3 n = Vector3Ops::Normalize( Vector3Ops::mkVector3( centre, p ) );	// inward
					m << "v " << p.x << " " << p.y << " " << p.z << "    " << n.x << " " << n.y << " " << n.z << "    0 0\n";
				}
				for( std::size_t k = 0; k < tris.size(); k += 3 ) m << "t " << tris[k] << " " << tris[k + 1] << " " << tris[k + 2] << "\n";
			}
			std::ostringstream o;
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname water_mat\n\tior 1.33\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname lone_mat\n\tior 2.2\n\trefractance white\n}\n\n";
			o << "rawmesh2_geometry\n{\n\tname water_geo\n\tfile " << meshPath << "\n\tface_normals TRUE\n}\n\n";
			o << "standard_object\n{\n\tname water\n\tgeometry water_geo\n\tmaterial water_mat\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname up_geo\n" << up << "}\n\n";
			o << "standard_object\n{\n\tname lone_sheet\n\tgeometry up_geo\n\tposition 0 0.5 0\n\tmaterial lone_mat\n}\n\n";
			cases.push_back( KF{ "T5c inward-wound closed 1.33 mesh (camera-pushed), lone 2.2 sheet inside", o.str(), "water", 1.33,
				Point3( 0.05, 0, 0.02 ), Point3( 0.1, 3.0, 0.05 ), { 2.2, 1.33, 1.33, 1.0 } } );
			tempFiles.push_back( meshPath );
		}
		for( const KF& c : cases ) {
			const std::string path = WriteScene( c.scene, "seedwalk_kf" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, std::string( "A7: scene loads, " ) + c.tag );
			if( !loaded ) { safe_release( job ); std::remove( path.c_str() ); continue; }
			StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
			RayCaster* caster = new RayCaster( false, 8, *shader, false );
			caster->AttachScene( job->GetScene() );
			ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
			IORStack receiver( 1.0 );
			if( c.pushObj ) {
				const IObjectPriv* pObj = job->GetScene()->GetObjects()->GetItem( c.pushObj );
				Check( pObj != nullptr, std::string( "A7: pushed object found, " ) + c.tag );
				receiver.SetCurrentObject( pObj );
				receiver.push( c.pushIor );
			}
			std::vector<ManifoldVertex> chain;
			solver->BuildSeedChain( c.start, c.end, *job->GetScene(), *caster, chain, true, &receiver );
			std::ostringstream got, want;
			got << std::setprecision( 9 );
			for( const ManifoldVertex& v : chain ) got << "[" << v.etaI << " -> " << v.etaT << ( v.isExiting ? " exit" : " entry" ) << "]";
			for( std::size_t k = 0; k + 1 < c.expect.size(); k += 2 ) want << "[" << c.expect[k] << " -> " << c.expect[k + 1] << "]";
			bool ok = chain.size() * 2 == c.expect.size();
			for( std::size_t k = 0; ok && k < chain.size(); ++k ) {
				ok = std::fabs( chain[k].etaI - c.expect[2 * k] ) < 1e-12 && std::fabs( chain[k].etaT - c.expect[2 * k + 1] ) < 1e-12;
			}
			std::cout << "    " << c.tag << ": got " << got.str() << "  correct " << want.str() << std::endl;
			Check( ok, std::string( "A7: " ) + c.tag );
			safe_release( solver );
			safe_release( caster );
			safe_release( shader );
			safe_release( job );
			std::remove( path.c_str() );
		}
		for( const std::string& f : tempFiles ) std::remove( f.c_str() );

		// DL-618: refractor (and oblique open-sheet exit) inside a lone open
		// sheet's back half-space, plus DL-619: radianceEtaI at a non-top
		// closed exit beneath an open sheet.
		{
			std::ostringstream o;
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname box_mat\n\tior 2.2\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname lone_mat\n\tior 1.5\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname vert_mat\n\tior 1.8\n\trefractance white\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname up_geo\n" << up << "}\n\n";
			o << "clippedplane_geometry\n{\n\tname vert_geo\n\tpta 0 0.05 -0.4\n\tptb 0 0.05 0.4\n\tptc 0 0.45 0.4\n\tptd 0 0.45 -0.4\n}\n\n";
			o << "box_geometry\n{\n\tname box_geo\n\twidth 0.8\n\theight 0.2\n\tdepth 0.8\n}\n\n";
			o << "standard_object\n{\n\tname closed_box\n\tgeometry box_geo\n\tposition 0 0.25 0\n\tmaterial box_mat\n}\n\n";
			o << "standard_object\n{\n\tname lone_sheet\n\tgeometry up_geo\n\tposition 0 0.60 0\n\tmaterial lone_mat\n}\n\n";
			o << "standard_object\n{\n\tname vert_sheet\n\tgeometry vert_geo\n\tmaterial vert_mat\n}\n\n";
			const std::string path = WriteScene( o.str(), "seedwalk_dl618" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, "DL-618: scene loads" );
			if( loaded ) {
				job->GetScene()->GetObjects()->PrepareForRendering();
				const IObject* pLone = job->GetScene()->GetObjects()->GetItem( "lone_sheet" );
				const IObject* pBox  = job->GetScene()->GetObjects()->GetItem( "closed_box" );
				const IObject* pVert = job->GetScene()->GetObjects()->GetItem( "vert_sheet" );

				// 1. SeedFromPoint below closed_box inside lone_sheet's back half-space
				IORStack belowBox( 1.0 );
				IORStackSeeding::SeedFromPoint( belowBox, Point3( -0.2, 0.02, 0.02 ), *job->GetScene() );
				Check( belowBox.topObject() == pLone && belowBox.topIsOpenSheet() && std::fabs( belowBox.top() - 1.5 ) < 1e-12,
					"DL-618: SeedFromPoint in lone sheet's back half-space seeds sheet IOR 1.5" );

				// 2. SeedFromPoint inside closed_box inside lone_sheet's back half-space
				IORStack insideBox( 1.0 );
				IORStackSeeding::SeedFromPoint( insideBox, Point3( -0.2, 0.25, 0.02 ), *job->GetScene() );
				Check( insideBox.Depth() == 3 &&
					insideBox.ObjectAt( 1 ) == pLone && insideBox.isOpenSheetAt( 1 ) &&
					insideBox.topObject() == pBox && !insideBox.topIsOpenSheet() &&
					std::fabs( insideBox.top() - 2.2 ) < 1e-12,
					"DL-618: SeedFromPoint inside closed refractor under lone sheet orders sheet outermost and box innermost" );

				// 3. BuildSeedChain through closed_box and out through lone_sheet
				StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
				RayCaster* caster = new RayCaster( false, 8, *shader, false );
				caster->AttachScene( job->GetScene() );
				ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
				std::vector<ManifoldVertex> chain;
				solver->BuildSeedChain( Point3( -0.2, 0.02, 0.02 ), Point3( -0.2, 1.2, 0.02 ),
					*job->GetScene(), *caster, chain, true, &belowBox );
				Check( chain.size() == 3 &&
					std::fabs( chain[0].etaI - 1.5 ) < 1e-12 && std::fabs( chain[0].etaT - 2.2 ) < 1e-12 && !chain[0].isExiting &&
					std::fabs( chain[1].etaI - 2.2 ) < 1e-12 && std::fabs( chain[1].etaT - 1.5 ) < 1e-12 && chain[1].isExiting &&
					std::fabs( chain[2].etaI - 1.5 ) < 1e-12 && std::fabs( chain[2].etaT - 1.0 ) < 1e-12 && chain[2].isExiting,
					"DL-618: BuildSeedChain prices closed refractor inside lone sheet's 1.5 half-space" );

				// 4. Oblique exit of vert_sheet inside lone_sheet's half-space
				//    along a horizontal ray that misses lone_sheet along +dir
				Check( IORStackSeeding::OpenSheetEnclosesCrossing(
					pLone, pVert, job->GetScene(), Point3( 0, 0.08, 0.02 ), Vector3( 1, 0, 0 ) ),
					"DL-618: OpenSheetEnclosesCrossing keeps enclosing lone sheet on oblique exit" );

				safe_release( solver );
				safe_release( caster );
				safe_release( shader );
			}
			safe_release( job );
			std::remove( path.c_str() );
		}
		{
			std::ostringstream o;
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname box_mat\n\tior 2.2\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname lone_mat\n\tior 1.5\n\trefractance white\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname down_geo\n" << down << "}\n\n";
			o << "box_geometry\n{\n\tname box_geo\n\twidth 0.8\n\theight 0.4\n\tdepth 0.8\n}\n\n";
			o << "standard_object\n{\n\tname closed_box\n\tgeometry box_geo\n\tposition 0 0.5 0\n\tmaterial box_mat\n}\n\n";
			o << "standard_object\n{\n\tname lone_sheet\n\tgeometry down_geo\n\tposition 0 0.5 0\n\tmaterial lone_mat\n}\n\n";
			const std::string path = WriteScene( o.str(), "seedwalk_dl619" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, "DL-619: scene loads" );
			if( loaded ) {
				job->GetScene()->GetObjects()->PrepareForRendering();
				StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
				RayCaster* caster = new RayCaster( false, 8, *shader, false );
				caster->AttachScene( job->GetScene() );
				ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
				IORStack receiver( 1.0 );
				std::vector<ManifoldVertex> chain;
				solver->BuildSeedChain( Point3( 0.05, 0, 0.02 ), Point3( 0.05, 1.2, 0.02 ),
					*job->GetScene(), *caster, chain, true, &receiver );
				Check( chain.size() == 3 &&
					std::fabs( chain[2].etaI - 2.2 ) < 1e-12 &&
					std::fabs( chain[2].etaT - 1.5 ) < 1e-12 &&
					std::fabs( chain[2].radianceEtaI - 1.5 ) < 1e-12,
					"DL-619: non-top closed exit beneath open sheet records stack-top radianceEtaI = 1.5" );
				if( chain.size() == 3 ) {
					// DL-619 review P2-3: the THROUGHPUT, not just the recorded
					// field.  Vertical chain, normal incidence at every vertex,
					// white perfect refractors: the radiance factors must
					// telescope to (n_receiver / n_light)^2 = (1 / 1.5)^2 --
					// PT's RadianceEtaScale over the same walk -- times the
					// three normal-incidence Fresnel transmittances of the
					// interfaces Snell sees (1|2.2, 2.2|1.5, 2.2|1.5).  Pricing
					// the third vertex from its Snell etaI (2.2) instead reads
					// (2.2/1.5)^2 = 2.151x this.
					auto T = []( const Scalar a, const Scalar b ) {
						const Scalar r = ( a - b ) / ( a + b );
						return Scalar( 1 ) - r * r;
					};
					const Scalar expected = T( 1.0, 2.2 ) * T( 2.2, 1.5 ) * T( 2.2, 1.5 ) / ( 1.5 * 1.5 );
					const Point3 start( 0.05, 0, 0.02 ), end( 0.05, 1.2, 0.02 );
					const Scalar rgb = solver->EvaluateChainThroughput( start, end, chain ).r;
					const Scalar nm = solver->EvaluateChainThroughputNM( start, end, chain, 550 );
					Check( RelClose( rgb, expected, 1e-9 ),
						"DL-619: RGB chain throughput telescopes to (1/1.5)^2 x Fresnel (got " + Num( rgb ) + ", want " + Num( expected ) + ")" );
					Check( RelClose( nm, expected, 1e-9 ),
						"DL-619: NM chain throughput telescopes to (1/1.5)^2 x Fresnel (got " + Num( nm ) + ", want " + Num( expected ) + ")" );

					// AssignRadianceEtas (the stack-free form used for chains
					// not built by the seed walk) reproduces the walk's own
					// recorded values.
					std::vector<ManifoldVertex> derived( chain );
					for( ManifoldVertex& v : derived ) v.radianceEtaI = -1;
					ManifoldSolver::AssignRadianceEtas( derived, receiver.top() );
					bool same = true;
					for( std::size_t i = 0; i < chain.size(); i++ ) same = same && derived[i].radianceEtaI == chain[i].radianceEtaI;
					Check( same, "DL-619: AssignRadianceEtas reproduces the seed walk's radiance indices" );

					// DL-619 review P2-4: the SAME root reached as a photon
					// seed must price the same.  The photon walks light ->
					// receiver, so its record is the chain reversed with each
					// refraction's interface pair swapped and its exit flag
					// in photon order.
					SMSPhoton photon;
					photon.chainLen = static_cast<unsigned int>( chain.size() );
					for( std::size_t i = 0; i < chain.size(); i++ ) {
						const ManifoldVertex& v = chain[chain.size() - 1 - i];
						SMSPhotonChainVertex& pv = photon.chain[i];
						pv.position = v.position; pv.objectPosition = v.objectPosition; pv.uv = v.uv;
						pv.normal = v.normal; pv.geomNormal = v.geomNormal;
						pv.pObject = v.pObject; pv.pMaterial = v.pMaterial; pv.eta = v.eta;
						pv.etaI = v.etaT; pv.etaT = v.etaI;
						pv.flags = static_cast<unsigned char>( v.isExiting ? 0x0 : 0x1 );
					}
					std::vector<ManifoldVertex> photonChain;
					solver->ReversePhotonChainForSeed( photon, photonChain, 0, &receiver );
					bool photonSame = photonChain.size() == chain.size();
					for( std::size_t i = 0; photonSame && i < chain.size(); i++ ) {
						photonSame = photonChain[i].etaI == chain[i].etaI && photonChain[i].etaT == chain[i].etaT &&
							photonChain[i].isExiting == chain[i].isExiting &&
							photonChain[i].isOpenSheet == chain[i].isOpenSheet &&
							photonChain[i].radianceEtaI == chain[i].radianceEtaI;
					}
					Check( photonSame, "DL-619: photon-seeded chain carries the seed walk's interfaces, open-sheet flags and radiance indices" );
					const Scalar photonRgb = photonSame ? solver->EvaluateChainThroughput( start, end, photonChain ).r : -1;
					Check( RelClose( photonRgb, expected, 1e-9 ),
						"DL-619: photon-seeded chain throughput equals the Snell-seeded one (got " + Num( photonRgb ) + ")" );
				}
				safe_release( solver );
				safe_release( caster );
				safe_release( shader );
			}
			safe_release( job );
			std::remove( path.c_str() );
		}
		{
			// DL-617: a two-sheet horizontal slab whose top face has a central hole
			// subtracted via CSG_SUBTRACTION is certified as an open-sheet CSG object;
			// a point below the outer (intact) portion of the slab seeds as inside 1.5,
			// while a vertical ray through the central hole sees only the bottom sheet.
			std::ostringstream o;
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname slab_mat\n\tior 1.5\n\trefractance white\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname up_geo\n" << up << "}\n\n";
			o << "clippedplane_geometry\n{\n\tname down_geo\n" << down << "}\n\n";
			o << "sphere_geometry\n{\n\tname hole_geo\n\tradius 0.15\n}\n\n";
			o << "standard_object\n{\n\tname top_raw\n\tgeometry up_geo\n\tposition 0 0.72 0\n\tmaterial slab_mat\n}\n\n";
			o << "standard_object\n{\n\tname hole_cutter\n\tgeometry hole_geo\n\tposition 0 0.72 0\n\tmaterial slab_mat\n}\n\n";
			o << "csg_object\n{\n\tname top_holed\n\tobja top_raw\n\tobjb hole_cutter\n\toperation subtraction\n\tmaterial slab_mat\n}\n\n";
			o << "standard_object\n{\n\tname bot_sheet\n\tgeometry down_geo\n\tposition 0 0.36 0\n\tmaterial slab_mat\n}\n\n";
			const std::string path = WriteScene( o.str(), "seedwalk_dl617" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, "DL-617: CSG holed-sheet slab scene loads" );
			if( loaded ) {
				job->GetScene()->GetObjects()->PrepareForRendering();
				IORStack intactMid( 1.0 );
				IORStackSeeding::SeedFromPoint( intactMid, Point3( 0.35, 0.54, 0.02 ), *job->GetScene() );
				Check( std::fabs( intactMid.top() - 1.5 ) < 1e-12,
					"DL-617: point between CSG-holed top sheet and bottom sheet seeds inside 1.5" );
				StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
				RayCaster* caster = new RayCaster( false, 8, *shader, false );
				caster->AttachScene( job->GetScene() );
				ManifoldSolver* solver = new ManifoldSolver( ManifoldSolverConfig() );
				IORStack receiver( 1.0 );
				std::vector<ManifoldVertex> chainOuter, chainHole;
				solver->BuildSeedChain( Point3( 0.35, 0, 0.02 ), Point3( 0.35, 1.2, 0.02 ),
					*job->GetScene(), *caster, chainOuter, true, &receiver );
				Check( chainOuter.size() == 2 &&
					std::fabs( chainOuter[0].etaI - 1.0 ) < 1e-12 && std::fabs( chainOuter[0].etaT - 1.5 ) < 1e-12 &&
					std::fabs( chainOuter[1].etaI - 1.5 ) < 1e-12 && std::fabs( chainOuter[1].etaT - 1.0 ) < 1e-12,
					"DL-617: seed walk across intact portion of CSG-holed sheet slab enters 1.5 and exits to 1.0" );
				solver->BuildSeedChain( Point3( 0, 0, 0.02 ), Point3( 0, 1.2, 0.02 ),
					*job->GetScene(), *caster, chainHole, true, &receiver );
				Check( chainHole.size() == 1 &&
					std::fabs( chainHole[0].etaI - 1.0 ) < 1e-12 && std::fabs( chainHole[0].etaT - 1.5 ) < 1e-12,
					"DL-617: seed walk through subtracted hole in top sheet crosses only bottom sheet" );
				safe_release( solver );
				safe_release( caster );
				safe_release( shader );
			}
			safe_release( job );
			std::remove( path.c_str() );
		}
	}

	//! A8 (DL-290 review round 2, P2-2): Newton convergence must be
	//! CONTINUOUS in a vertex's index mismatch.  Two concentric glass
	//! spheres, outer 2.2 and inner 2.2 + dn: the seed walk enters both,
	//! so vertices 2 and 3 of the four-vertex chain are refractions with
	//! a relative index 1 + dn/2.2 -- exactly matched at dn = 0, NEAR-
	//! matched for small dn.  For random receiver / light pairs the chain
	//! is seeded by BuildSeedChain and solved by Solve; the fraction that
	//! converges is compared with the dn = 0 fraction.  The normalized
	//! half-vector constraint is 0/0 at dn = 0 and arbitrarily steep near
	//! it, so an exact-match special case (round 1) converged at dn = 0
	//! and failed almost everywhere at dn = 1e-8 .. 1e-4.
	void TestNewtonIndexContinuity()
	{
		std::cout << "A8: SMS Newton convergence is continuous in a vertex's index mismatch" << std::endl;
		const double dns[] = { 0.0, 1e-10, 1e-8, 1e-6, 1e-4, 1e-3, 1e-2, 1e-1 };
		const int kPairs = 400;
		double okAtZero = -1;
		for( const double dn : dns ) {
			std::ostringstream o;
			o << std::setprecision( 17 );
			o << "RISE ASCII SCENE 7\n" << PainterPreamble();
			o << "perfectrefractor_material\n{\n\tname outer_mat\n\tior 2.2\n\trefractance white\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname inner_mat\n\tior " << 2.2 + dn << "\n\trefractance white\n}\n\n";
			o << "sphere_geometry\n{\n\tname outer_geo\n\tradius 0.5\n}\n\n";
			o << "sphere_geometry\n{\n\tname inner_geo\n\tradius 0.3\n}\n\n";
			o << "standard_object\n{\n\tname outer\n\tgeometry outer_geo\n\tposition 0 0.8 0\n\tmaterial outer_mat\n}\n\n";
			o << "standard_object\n{\n\tname inner\n\tgeometry inner_geo\n\tposition 0 0.8 0\n\tmaterial inner_mat\n}\n\n";
			const std::string path = WriteScene( o.str(), "newtoncont" );
			IJobPriv* job = nullptr;
			const bool loaded = !path.empty() && RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.c_str() );
			Check( loaded, "A8: scene loads" );
			if( !loaded ) { safe_release( job ); std::remove( path.c_str() ); continue; }
			StandardShader* shader = new StandardShader( std::vector<IShaderOp*>() );
			RayCaster* caster = new RayCaster( false, 8, *shader, false );
			caster->AttachScene( job->GetScene() );
			ManifoldSolverConfig cfg;
			cfg.maxIterations = 30;
			ManifoldSolver* solver = new ManifoldSolver( cfg );
			RandomNumberGenerator rng( 290808 );
			Implementation::IndependentSampler sampler( rng );
			int seeded = 0, ok = 0;
			for( int k = 0; k < kPairs; ++k ) {
				const double r0 = 0.25 * std::sqrt( rng.CanonicalRandom() ), p0 = 2 * PI * rng.CanonicalRandom();
				const double r1 = 0.15 * std::sqrt( rng.CanonicalRandom() ), p1 = 2 * PI * rng.CanonicalRandom();
				const Point3 sp( r0 * std::cos( p0 ), 0, r0 * std::sin( p0 ) );
				const Point3 lp( r1 * std::cos( p1 ), 2.0, r1 * std::sin( p1 ) );
				std::vector<ManifoldVertex> chain;
				const IORStack air( 1.0 );
				solver->BuildSeedChain( sp, lp, *job->GetScene(), *caster, chain, true, &air );
				if( chain.size() != 4 ) continue;
				++seeded;
				const ManifoldResult mr = solver->Solve( sp, Vector3( 0, 1, 0 ), lp, Vector3( 0, -1, 0 ), chain, sampler );
				if( mr.valid ) ++ok;
			}
			const double frac = seeded > 0 ? double( ok ) / double( seeded ) : 0.0;
			if( dn == 0.0 ) okAtZero = frac;
			std::cout << std::setprecision( 6 ) << "    dn " << dn << ": " << ok << "/" << seeded << " converged (" << 100.0 * frac << " %)" << std::endl;
			std::ostringstream lab;
			lab << dn;
			Check( seeded > kPairs / 2, "A8: four-vertex seed chains found, dn " + lab.str() );
			if( dn > 0.0 && okAtZero > 0 ) {
				Check( frac > okAtZero - 0.05, "A8: converged fraction within 5 points of the matched case, dn " + lab.str() );
			}
			safe_release( solver );
			safe_release( caster );
			safe_release( shader );
			safe_release( job );
			std::remove( path.c_str() );
		}
		Check( okAtZero > 0.5, "A8: the matched configuration converges" );
	}

	//////////////////////////////////////////////////////////////////
	// Part B -- rendered scale invariance
	//////////////////////////////////////////////////////////////////
	class CapturingRasterizerOutput
		: public virtual IRasterizerOutput
		, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
		CapturingRasterizerOutput() {}
	protected:
		virtual ~CapturingRasterizerOutput() {}
	public:
		virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		virtual void OutputImage( const IRasterImage& image, const Rect*, const unsigned int ) override
		{
			pixels.resize( size_t( image.GetWidth() ) * image.GetHeight() );
			for( unsigned int y = 0; y < image.GetHeight(); y++ )
				for( unsigned int x = 0; x < image.GetWidth(); x++ )
					pixels[size_t( y ) * image.GetWidth() + x] = image.GetPEL( x, y );
		}
	};

	enum class Model { Lambertian, CookTorrance, Hair, Weave, Skin, SMSMirror, SMSGlass, SMSOpenSheet };
	enum class Integrator { PT, BDPT, PTSpectral, PTHWSS, BDPTHWSS };

	const char* ModelName( Model m )
	{
		switch( m ) {
		case Model::Lambertian: return "lambertian_control";
		case Model::CookTorrance: return "cooktorrance_conductor";
		case Model::Hair: return "hair";
		case Model::Weave: return "weave";
		case Model::Skin: return "biospec_skin";
		case Model::SMSMirror: return "sms_ggx_conductor_via_mirror";
		case Model::SMSGlass: return "sms_lambertian_via_glass_sphere";
		case Model::SMSOpenSheet: return "sms_lambertian_via_open_sheet";
		}
		return "unknown";
	}
	const char* IntegratorName( Integrator i )
	{
		switch( i ) {
		case Integrator::PT: return "PT";
		case Integrator::BDPT: return "BDPT";
		case Integrator::PTSpectral: return "PT-spectral";
		case Integrator::PTHWSS: return "PT-HWSS";
		case Integrator::BDPTHWSS: return "BDPT-HWSS";
		}
		return "unknown";
	}

	//! exterior == 1 builds the air scene; exterior > 1 wraps everything in an
	//! ideal enclosure of that index and scales every material index by it.
	std::string BuildScene( Model model, Integrator integrator, Scalar exterior, unsigned int samples, const char* smsSeeding, unsigned int smsBounces )
	{
		const Scalar s = exterior;
		std::ostringstream o;
		o << std::setprecision( 17 );
		o << "RISE ASCII SCENE 7\n";
		o << "film\n{\n\twidth 16\n\theight 16\n}\n\n";
		if( model == Model::SMSMirror || model == Model::SMSGlass ) {
			o << "pinhole_camera\n{\n\tlocation 0 2.2 3.4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n";
		} else if( model == Model::SMSOpenSheet ) {
			// BELOW the sheet: camera paths reach the floor under the
			// sheet without crossing it, so the receiver's stack does NOT
			// contain the sheet and the seed walk's first crossing (up,
			// through an up-facing normal) is an exit from a sheet the walk
			// never entered -- SnellContinueChain's unpushed-exit branch.
			o << "pinhole_camera\n{\n\tlocation 0 0.3 3.0\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n";
		} else {
			o << "pinhole_camera\n{\n\tlocation 0 0 4.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n";
		}
		o << PainterPreamble();
		o << "lambertian_material\n{\n\tname black_base\n\treflectance black\n}\n\n";
		switch( model ) {
		case Model::Lambertian:
			o << "lambertian_material\n{\n\tname subject\n\treflectance grey\n}\n\n";
			break;
		case Model::CookTorrance:
			o << CookTorranceChunk( "subject", s, 1.5, 0.5, false );
			break;
		case Model::Hair:
			o << HairChunk( "subject", s, 0.4 );
			break;
		case Model::Weave:
			o << WeaveChunk( "subject", s );
			break;
		case Model::Skin:
			o << SkinChunk( "subject", s, 1.55 );
			break;
		case Model::SMSMirror:
			// A GGX conductor floor (n = 1.5, k = 0.5 in air; scaled with the
			// exterior) lit ONLY through a mirror: the point light sits in an
			// open-topped black box, so its only way to the floor is up to
			// the mirror and back down -- a light-mirror-floor chain only SMS
			// can connect (a delta light seen through a delta mirror).
			o << "ggx_material\n{\n\tname subject\n\trd black\n\trs white\n\talphax 0.3\n\talphay 0.3\n\tior " << 1.5 * s
			  << "\n\textinction " << 0.5 * s << "\n}\n\n";
			o << "perfectreflector_material\n{\n\tname mirror_mat\n\treflectance white\n}\n\n";
			break;
		case Model::SMSGlass:
			// A Lambertian floor (no index anywhere at the receiver) under a
			// glass sphere caster lit by a point light: only SMS connects
			// the light through the sphere, and the only index-dependent
			// quantities left are the SMS chain's own etaI/etaT.  The seed
			// walk (BuildSeedChain / SnellContinueChain) started at air, so
			// the chain priced the caster against air inside the enclosure
			// (0.9565 pre-fix, snell); it now starts from the receiver's
			// stack.  The photon-aided row stays NOT GATED: photon-seeded
			// chains (ReversePhotonChainForSeed) carry no etaI/etaT and
			// fall back to "air on the other side" -- the recorded residual.
			o << "lambertian_material\n{\n\tname subject\n\treflectance grey\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname glass_mat\n\tior " << 1.5 * s << "\n\trefractance white\n}\n\n";
			break;
		case Model::SMSOpenSheet:
			// DL-290 review P1-2: a single OPEN glass sheet (the
			// slabs-from-planes pattern of shipped sms_k1_refract) over a
			// Lambertian floor, lit by a point light above it.  The seed
			// walk exits the sheet without having pushed it, and that
			// branch used to set the far-side index to a hardcoded 1.0.
			o << "lambertian_material\n{\n\tname subject\n\treflectance grey\n}\n\n";
			o << "perfectrefractor_material\n{\n\tname glass_mat\n\tior " << 1.5 * s << "\n\trefractance white\n}\n\n";
			break;
		}
		if( model == Model::SMSOpenSheet ) {
			o << "clippedplane_geometry\n{\n\tname floor_geo\n\tpta -3 0 -3\n\tptb -3 0 3\n\tptc 3 0 3\n\tptd 3 0 -3\n}\n\n";
			o << "standard_object\n{\n\tname floor_obj\n\tgeometry floor_geo\n\tmaterial subject\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname sheet_geo\n\tpta -0.6 0.6 -0.6\n\tptb -0.6 0.6 0.6\n\tptc 0.6 0.6 0.6\n\tptd 0.6 0.6 -0.6\n}\n\n";
			o << "standard_object\n{\n\tname sheet\n\tgeometry sheet_geo\n\tmaterial glass_mat\n}\n\n";
			o << "omni_light\n{\n\tname point\n\tpower 40\n\tcolor 1 1 1\n\tposition 0.2 1.5 0\n}\n\n";
		} else if( model == Model::SMSGlass ) {
			o << "clippedplane_geometry\n{\n\tname floor_geo\n\tpta -3 0 -3\n\tptb -3 0 3\n\tptc 3 0 3\n\tptd 3 0 -3\n}\n\n";
			o << "standard_object\n{\n\tname floor_obj\n\tgeometry floor_geo\n\tmaterial subject\n}\n\n";
			o << "sphere_geometry\n{\n\tname ball_geo\n\tradius 0.4\n}\n\n";
			o << "standard_object\n{\n\tname ball\n\tgeometry ball_geo\n\tmaterial glass_mat\n\tposition 0 0.6 0\n}\n\n";
			o << "omni_light\n{\n\tname point\n\tpower 40\n\tcolor 1 1 1\n\tposition 0 1.5 0\n}\n\n";
		} else if( model == Model::SMSMirror ) {
			o << "clippedplane_geometry\n{\n\tname floor_geo\n\tpta -3 0 -3\n\tptb -3 0 3\n\tptc 3 0 3\n\tptd 3 0 -3\n}\n\n";
			o << "standard_object\n{\n\tname floor_obj\n\tgeometry floor_geo\n\tmaterial subject\n}\n\n";
			o << "clippedplane_geometry\n{\n\tname mirror_geo\n\tpta -1.2 2.5 -1.2\n\tptb 1.2 2.5 -1.2\n\tptc 1.2 2.5 1.2\n\tptd -1.2 2.5 1.2\n}\n\n";
			o << "standard_object\n{\n\tname mirror_obj\n\tgeometry mirror_geo\n\tmaterial mirror_mat\n}\n\n";
			// The shade: an open-topped black box around the light.
			o << "box_geometry\n{\n\tname shade_wall_geo\n\twidth 0.05\n\theight 0.5\n\tdepth 0.5\n}\n\n";
			o << "box_geometry\n{\n\tname shade_wall2_geo\n\twidth 0.5\n\theight 0.5\n\tdepth 0.05\n}\n\n";
			o << "box_geometry\n{\n\tname shade_floor_geo\n\twidth 0.5\n\theight 0.05\n\tdepth 0.5\n}\n\n";
			o << "standard_object\n{\n\tname shade_a\n\tgeometry shade_wall_geo\n\tmaterial black_base\n\tposition 0.25 1.2 0\n}\n\n";
			o << "standard_object\n{\n\tname shade_b\n\tgeometry shade_wall_geo\n\tmaterial black_base\n\tposition -0.25 1.2 0\n}\n\n";
			o << "standard_object\n{\n\tname shade_c\n\tgeometry shade_wall2_geo\n\tmaterial black_base\n\tposition 0 1.2 0.25\n}\n\n";
			o << "standard_object\n{\n\tname shade_d\n\tgeometry shade_wall2_geo\n\tmaterial black_base\n\tposition 0 1.2 -0.25\n}\n\n";
			o << "standard_object\n{\n\tname shade_e\n\tgeometry shade_floor_geo\n\tmaterial black_base\n\tposition 0 0.95 0\n}\n\n";
			o << "omni_light\n{\n\tname point\n\tpower 40\n\tcolor 1 1 1\n\tposition 0 1.2 0\n}\n\n";
		} else {
			o << "lambertian_luminaire_material\n{\n\tname lum\n\texitance white\n\tmaterial black_base\n\tscale 6\n}\n\n";
			o << "sphere_geometry\n{\n\tname subject_geo\n\tradius 1\n}\n\n";
			o << "standard_object\n{\n\tname subject_obj\n\tgeometry subject_geo\n\tmaterial subject\n}\n\n";
			// BioSpec skin has no evaluable BSDF (null GetBSDF, DL-126), so
			// no NEE reaches it: the light is found only by BSDF-sampled
			// continuations, and a large emitter keeps that row's noise
			// within its band at a practical sample count.
			o << "sphere_geometry\n{\n\tname light_geo\n\tradius " << ( model == Model::Skin ? 1.5 : 0.4 ) << "\n}\n\n";
			o << "standard_object\n{\n\tname light_obj\n\tgeometry light_geo\n\tmaterial lum\n\tposition 2 2.5 2.5\n}\n\n";
		}
		// DL-49's black absorbing room, and the ideal non-reflecting index
		// enclosure OUTSIDE it: no path ever reaches the enclosure wall, so
		// its only effect is the exterior index the IOR stack is seeded
		// with.  Unlike DL-49's harness the enclosure is present on BOTH
		// sides -- at index 1 (air) in the air scene -- because SMS
		// uniform-area seeding enumerates every specular CASTER shape, and
		// an enclosure on one side only changed that set: the uniform rows
		// read 0.988 (a 20-sd offset under common random numbers) with the
		// enclosure absent from the air scene, 1.000 with it present.
		o << "sphere_geometry\n{\n\tname room_geo\n\tradius 20\n}\n\n";
		o << "standard_object\n{\n\tname room\n\tgeometry room_geo\n\tmaterial black_base\n}\n\n";
		{
			o << "perfectrefractor_material\n{\n\tname enclosure_mat\n\tior " << exterior << "\n\trefractance white\n}\n\n"
			  << "box_geometry\n{\n\tname enclosure_geo\n\twidth 60\n\theight 60\n\tdepth 60\n}\n\n"
			  << "standard_object\n{\n\tname enclosure\n\tgeometry enclosure_geo\n\tmaterial enclosure_mat\n}\n\n";
		}
		o << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		const bool photons = smsSeeding && std::string( smsSeeding ) == "snell-photons";
		const std::string sms = smsSeeding
			? std::string( "\n\tsms_enabled TRUE\n\tsms_seeding " ) + ( photons ? "snell" : smsSeeding ) +
			  "\n\tsms_max_chain_depth 2\n\tsms_target_bounces " + std::to_string( smsBounces ) +
			  ( photons ? "\n\tsms_photon_count 20000" : "" )
			: std::string();
		switch( integrator ) {
		case Integrator::PT:
			o << "pathtracing_pel_rasterizer\n{\n\tsamples " << samples
			  << "\n\trr_min_depth 8\n\tpixel_filter box\n\toidn_denoise FALSE\n\tpathguiding FALSE\n\tadaptive_max_samples 0" << sms << "\n}\n\n";
			break;
		case Integrator::BDPT:
			o << "bdpt_pel_rasterizer\n{\n\tmax_eye_depth 6\n\tmax_light_depth 6\n\tsamples " << samples
			  << "\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";
			break;
		case Integrator::PTSpectral:
			o << "pathtracing_spectral_rasterizer\n{\n\tsamples " << samples
			  << "\n\trr_min_depth 8\n\tpixel_filter box\n\toidn_denoise FALSE" << sms << "\n}\n\n";
			break;
		case Integrator::PTHWSS:
			// HWSS: the companion wavelengths are priced by
			// EvaluateKrayNM / EvaluateLobeFNM (hair) or the aggregate
			// valueNM fallback (Cook-Torrance) on the SAME record.
			o << "pathtracing_spectral_rasterizer\n{\n\tsamples " << samples
			  << "\n\trr_min_depth 8\n\tpixel_filter box\n\toidn_denoise FALSE\n\thwss TRUE\n}\n\n";
			break;
		case Integrator::BDPTHWSS:
			// BDPT HWSS re-prices every companion through
			// RecomputeSubpathThroughputNM on a PathVertexEval-rebuilt
			// record, whose ambientIOR is the vertex's mediumIOR.
			o << "bdpt_spectral_rasterizer\n{\n\tmax_eye_depth 6\n\tmax_light_depth 6\n\tsamples " << samples
			  << "\n\tpixel_filter box\n\toidn_denoise FALSE\n\thwss TRUE\n}\n\n";
			break;
		}
		o << "file_rasterizeroutput\n{\n\tpattern rendered/dl290_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
		return o.str();
	}

	//! Renders once; returns the RGB-sum mean over the pixels `mask` selects
	//! (every pixel when null), or a negative value on failure.  `pixelsOut`,
	//! when given, receives the raw RGB-sum image.  `salt` != 0 is XORed into
	//! every Sobol' sampler's scramble seed for this render (independent
	//! randomized-QMC replicates; see SobolSamplerTestHooks).
	double RenderMean( const std::string& path, unsigned int seed, Scalar expectedExterior, bool checkSeed,
		const Point3& camera, const std::string& label, const std::vector<char>* mask = nullptr,
		std::vector<double>* pixelsOut = nullptr, uint32_t salt = 0, bool maskRegion = false )
	{
		// Scoped fixture input: scene construction and rasterization both may
		// draw legacy random values. Restore the caller's cached RNG afterward.
		struct RngScope {
			RandomNumberGenerator saved = GlobalRNG();
			~RngScope() { GlobalRNG() = saved; }
		} rngScope;
		std::srand( seed );
		GlobalRNG() = RandomNumberGenerator( seed );
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) return -1;
		if( !job->LoadAsciiSceneViaCst( path.c_str() ) ) { safe_release( job ); return -1; }
		if( checkSeed ) {
			IORStack stack( 1.0 );
			IORStackSeeding::SeedFromPoint( stack, camera, *job->GetScene() );
			Check( std::fabs( stack.top() - expectedExterior ) < 1e-12, label + ": camera's seeded exterior index" );
		}
		job->RemoveRasterizerOutputs();
		CapturingRasterizerOutput* cap = new CapturingRasterizerOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "dl290 capture" );
		job->GetRasterizer()->AddRasterizerOutput( cap );
		std::srand( seed );
		GlobalRNG() = RandomNumberGenerator( seed );
		SobolSamplerTestHooks::ValueSalt().store( salt ? salt : SobolSequence::HashCombine( seed, 399u ) );
		bool rendered;
		if( maskRegion && mask ) {
			const unsigned int width = job->GetScene()->GetFilm()->GetWidth();
			const unsigned int height = job->GetScene()->GetFilm()->GetHeight();
			unsigned int left=width, top=height, right=0, bottom=0;
			for( std::size_t i=0; i<mask->size(); ++i ) if( (*mask)[i] ) {
				const unsigned int x=static_cast<unsigned int>(i%width), y=static_cast<unsigned int>(i/width);
				left=std::min(left,x); right=std::max(right,x);
				top=std::min(top,y); bottom=std::max(bottom,y);
			}
			// Keep the full film/camera mapping; restrict eye work to the
			// rectangle containing every measured pixel. VCM remains full-film.
			rendered = job->RasterizeRegion(left,top,right,bottom);
		} else rendered = job->Rasterize();
		SobolSamplerTestHooks::ValueSalt().store( 0u );
		double mean = -1;
		if( rendered && !cap->pixels.empty() ) {
			double sum = 0;
			size_t count = 0;
			bool finite = true;
			for( size_t i = 0; i < cap->pixels.size(); ++i ) {
				const RISEColor& c = cap->pixels[i];
				const double v = ( c.base.r + c.base.g + c.base.b ) * c.a;
				if( !std::isfinite( v ) ) { finite = false; break; }
				if( pixelsOut ) pixelsOut->push_back( v );
				if( mask && ( i >= mask->size() || !(*mask)[i] ) ) continue;
				sum += v;
				++count;
			}
			if( finite && count > 0 ) mean = sum / double( count );
		}
		safe_release( cap );
		safe_release( job );
		return mean;
	}

	struct Stats { double mean, sd; };
	Stats Summarize( const std::vector<double>& v )
	{
		double m = 0;
		for( double x : v ) m += x;
		m /= double( v.size() );
		double ss = 0;
		for( double x : v ) ss += ( x - m ) * ( x - m );
		return Stats{ m, v.size() > 1 ? std::sqrt( ss / double( v.size() - 1 ) ) : 0.0 };
	}


	// Delta-method SD of a ratio of paired means. Residuals retain
	// covariance even when the two renderers use different Sobol salts.
	double PairedRatioMeanSD( const std::vector<double>& denominator,
		const std::vector<double>& numerator, double ratio, double denominatorMean )
	{
		double residualSquares = 0;
		for( std::size_t i = 0; i < denominator.size(); ++i ) {
			const double residual = numerator[i] - ratio * denominator[i];
			residualSquares += residual * residual;
		}
		const double n = double(denominator.size());
		return std::sqrt( residualSquares / ( n * (n-1) ) ) / denominatorMean;
	}

	void TestPairedRatioUncertainty()
	{
		const std::vector<double> a{1,2,3,4}, twice{2,4,6,8}, opposite{4,3,2,1};
		Check( PairedRatioMeanSD(a,twice,2,2.5) == 0,
			"DL-399: proportional paired samples have zero ratio uncertainty" );
		// Var(a)=Var(b)=5/3, Cov(a,b)=-5/3; means=2.5 and n=4.
		// The ratio variance is (Var(a)+Var(b)-2Cov)/(n*mean^2)=4/15.
		Check( std::fabs(PairedRatioMeanSD(a,opposite,1,2.5)-std::sqrt(4.0/15.0)) < 1e-12,
			"DL-399: negative covariance contributes to ratio uncertainty" );
	}

	void TestRenderedInvariance( const unsigned int trials, const std::string& only )
	{
		std::cout << "B: rendered scale invariance, air (1, n) vs enclosed (1.5, 1.5 n), n=" << trials << " per side" << std::endl;
		struct Row { Model model; Integrator integrator; unsigned int samples; double band; const char* sms; bool gated = true; unsigned int bounces = 1; };
		// Bands: several times the measured sd of the ratio (common random
		// numbers per pair) and far below the pre-fix deviations of the
		// same rows; both recorded in docs/DEBT_LEDGER.md §11.
		const Row rows[] = {
			{ Model::Lambertian,   Integrator::PT,         16,  0.02, nullptr },
			{ Model::CookTorrance, Integrator::PT,         16,  0.02, nullptr },
			{ Model::CookTorrance, Integrator::PTHWSS,     16,  0.03, nullptr },
			{ Model::Hair,         Integrator::PT,         32,  0.03, nullptr },
			{ Model::Hair,         Integrator::BDPTHWSS,   32,  0.04, nullptr },
			{ Model::Weave,        Integrator::PT,         16,  0.03, nullptr },
			{ Model::Skin,         Integrator::PT,         64,  0.04, nullptr },
			{ Model::SMSMirror,    Integrator::PT,         16,  0.03, "snell" },
			{ Model::SMSGlass,     Integrator::PT,         16,  0.02, "snell" },
			{ Model::SMSGlass,     Integrator::PT,         uniformSmsSppOverride ? uniformSmsSppOverride : 32, 0.03, "uniform", true, 2 },
			{ Model::SMSOpenSheet, Integrator::PT,         16,  0.02, "snell" },
		};
		const unsigned int seedSpan = std::max( trials, 4u );
		unsigned int rowIndex = 0;
		for( const Row& row : rows ) {
			const unsigned int rowTrials = trials;
			unsigned int seed = 290000 + renderSeedOffset + rowIndex++ * seedSpan;
			const std::string label = std::string( "B: " ) + ModelName( row.model ) + "/" + IntegratorName( row.integrator ) +
				( row.sms ? std::string( "/sms-" ) + row.sms + "/k" + std::to_string( row.bounces ) : std::string() );
			if( !only.empty() && label.find( only ) == std::string::npos ) continue;
			const Point3 camera = ( row.model == Model::SMSMirror || row.model == Model::SMSGlass ) ? Point3( 0, 2.2, 3.4 )
				: ( row.model == Model::SMSOpenSheet ? Point3( 0, 0.3, 3.0 ) : Point3( 0, 0, 4.5 ) );
			const std::string airPath = WriteScene( BuildScene( row.model, row.integrator, 1.0, row.samples, row.sms, row.bounces ), "air" );
			const std::string scaledPath = WriteScene( BuildScene( row.model, row.integrator, kScale, row.samples, row.sms, row.bounces ), "scaled" );
			Check( !airPath.empty() && !scaledPath.empty(), label + ": scene files written" );
			std::vector<double> air, scaled;
			bool allValid = true;
			for( unsigned int t = 0; t < rowTrials; ++t ) {
				const unsigned int pairSeed = seed++;
				const double a = RenderMean( airPath, pairSeed, 1.0, t == 0, camera, label + " air" );
				const double sc = RenderMean( scaledPath, pairSeed, kScale, t == 0, camera, label + " enclosed" );
				if( !( a > 0 ) || !( sc > 0 ) ) allValid = false;
				air.push_back( a );
				scaled.push_back( sc );
			}
			std::remove( airPath.c_str() );
			std::remove( scaledPath.c_str() );
			Check( allValid, label + ": every render finite and non-black" );
			if( !allValid ) continue;
			const Stats sa = Summarize( air ), ss = Summarize( scaled );
			const double ratio = ss.mean / sa.mean;
			const double ratioSd = PairedRatioMeanSD(air,scaled,ratio,sa.mean);
			std::cout << std::setprecision( 6 ) << "    " << label.substr( 3 )
				<< " spp=" << row.samples << " n=" << rowTrials << ": air " << sa.mean << " +/- " << sa.sd
				<< "  enclosed " << ss.mean << " +/- " << ss.sd
				<< "  ratio " << ratio << " +/- " << ratioSd << " (band " << row.band << ")" << std::endl;
			if( row.gated ) {
				Check( std::fabs( ratio - 1.0 ) < row.band, label + ": enclosed/air image mean ratio within band of 1" );
				Check( 3 * ratioSd < row.band, label + ": paired mean precision fits calibrated band" );
			} else {
				std::cout << "      (NOT GATED: recorded DL-290 residual -- photon-seeded SMS chains price the caster against air)" << std::endl;
			}
		}
	}
}

namespace
{
	//////////////////////////////////////////////////////////////////
	// Part C -- shipped two-sheet SMS scenes against their VCM twin
	//////////////////////////////////////////////////////////////////
	//
	// DL-290 review round 1 (P1-1), round 2 (P1-A, P1-B) and round 3 (P2-1).
	// sms_k2_flatslab and sms_k2_glassblock build their slab from TWO open
	// clippedplane sheets, each of which pushes the glass index.  With the
	// seed walk starting from the receiver's live stack, a matched second
	// vertex and an unpushed exit are both reached here: the round-0 build
	// read these caustics at a quarter of the reference.
	//
	// The gate is the SMS render's mean over the pixels S FULLY covered by
	// the slab (the floor seen through both sheets), divided by the
	// VCM _ref twin's -- same scene, same film, oidn off.  S is rendered,
	// not guessed: a variant of the scene with the sheets emissive and
	// everything else black.  The floor seen directly around the slab (F)
	// is excluded on purpose: there the open-sheet index-stack convention
	// is non-reciprocal and the integrators disagree by up to 3x among
	// themselves (DL-345, filed at merge); on S the references agree to
	// 1-2 %.  Renders are salted (independent randomized-QMC replicates).
	//
	// Historical DL-290 bands, superseded after DL-345 corrected open-sheet crossings:
	// two salted n = 6 runs: flatslab 0.9998 / 0.9994 (SE 0.0014 / 0.0021),
	// glassblock 0.8810 / 0.8828 (SE 0.0020 / 0.0026).  With the larger
	// per-replicate sd (0.0052 / 0.0065) the SE of the gate's own n = 4 mean
	// is 0.0026 / 0.0032, and each band is
	// [centre - 6 SE - 0.02, max(centre, 1) + 6 SE + 0.02]: flatslab
	// [0.964, 1.036], glassblock [0.842, 1.040].  The 0.02 is the two
	// references' own agreement on S (VCM vs PT without SMS, 1-2 %); the
	// upper bound sits above 1 so a genuine SMS improvement cannot fail.
	// The historical glassblock centre was 12 % LOW on a DISPLACED slab,
	// present with or without a matched vertex -- DL-352, filed at merge --
	// not an index effect. Historical pre-review readings on S: 0.12 / 0.11.
	// After master DL-345 corrected open-sheet crossings, the current bands
	// are [0.885, 1.130] / [0.840, 1.180], with at least eight replicates.
	// DL-399 retains those updated bands and measures controlled salted mean
	// uncertainty directly (the budgets it raised were partly cut back in
	// the 2026-11-17 cost trim; see the budget note below). The old
	// glassblock centre is not claimed as current behavior.
	std::string ReadFileText( const std::string& path )
	{
		std::ifstream ifs( path );
		if( !ifs.is_open() ) return std::string();
		std::stringstream ss;
		ss << ifs.rdbuf();
		return ss.str();
	}

	//! Rewrites a shipped scene for the gate: film dims, spp, oidn off, and
	//! for the mask variant: the glass objects emissive, all else black.
	//! Returns empty on any structural surprise.
	std::string PatchShippedScene( const std::string& text, unsigned int samples, unsigned int width, unsigned int height, bool maskVariant )
	{
		std::istringstream in( text );
		std::ostringstream out;
		std::string line;
		unsigned int samplesSeen = 0, widthSeen = 0, heightSeen = 0, glassSeen = 0;
		bool maskChunksWritten = false;
		while( std::getline( in, line ) ) {
			std::istringstream toks( line );
			std::string key, val;
			toks >> key >> val;
			if( key == "oidn_denoise" ) continue;
			if( key == "samples" ) {
				out << "\tsamples " << samples << "\n\toidn_denoise FALSE\n";
				++samplesSeen;
				continue;
			}
			if( key == "width" ) { out << "\twidth " << width << "\n"; ++widthSeen; continue; }
			if( key == "height" ) { out << "\theight " << height << "\n"; ++heightSeen; continue; }
			if( maskVariant && key == "standard_object" && !maskChunksWritten ) {
				out << "uniformcolor_painter\n{\n\tname dl290_mask_white\n\tcolor 1 1 1\n}\n\n";
				out << "uniformcolor_painter\n{\n\tname dl290_mask_black\n\tcolor 0 0 0\n}\n\n";
				out << "lambertian_luminaire_material\n{\n\tname dl290_mask_em\n\texitance dl290_mask_white\n\tscale 1.0\n\tmaterial none\n}\n\n";
				out << "lambertian_material\n{\n\tname dl290_mask_blackmat\n\treflectance dl290_mask_black\n}\n\n";
				maskChunksWritten = true;
			}
			if( maskVariant && key == "material" && ( val == "glass_mat" || val == "floor_mat" || val == "light_mat" ) ) {
				if( val == "glass_mat" ) ++glassSeen;
				out << "\tmaterial dl290_mask_" << ( val == "glass_mat" ? "em" : "blackmat" ) << "\n";
				continue;
			}
			out << line << "\n";
		}
		if( samplesSeen != 1 || widthSeen != 1 || heightSeen != 1 ) return std::string();
		if( maskVariant && ( !maskChunksWritten || glassSeen != 2 ) ) return std::string();
		return out.str();
	}

	void TestShippedMatchedIndexScenes( const unsigned int trials, const std::string& only )
	{
		const unsigned int partCTrials = std::max( trials, 6u );
		std::cout << "C: shipped two-sheet SMS scenes vs their VCM _ref twin on the slab pixels S, n=" << partCTrials << " per side, salted" << std::endl;
		struct SceneRow { const char* name; double lo, hi; unsigned int smsSpp, vcmSpp; };
		const SceneRow rows[] = {
			{ "sms_k2_flatslab",   0.885, 1.130, 3072, 192 },
		};
		const unsigned int kW = 56, kH = 42, kMaskSpp = 16;
		const uint32_t kMaskSalt = 0x5ca1ab1eu;
		const char* media = std::getenv( "RISE_MEDIA_PATH" );
		const std::string root = media ? std::string( media ) : std::string();
		unsigned int rowIndex = 0;
		for( const SceneRow& row : rows ) {
			const unsigned int rowSeed = 291000 + renderSeedOffset + rowIndex++ * partCTrials;
			unsigned int seed = rowSeed;
			const std::string label = std::string( "C: " ) + row.name;
			if( !only.empty() && label.find( only ) == std::string::npos ) continue;
			const std::string shipped = ReadFileText( root + "scenes/Tests/SMS/" + row.name + ".RISEscene" );
			const unsigned int smsSpp = shippedSmsSppOverride ? shippedSmsSppOverride : row.smsSpp;
			const std::string smsText = PatchShippedScene( shipped, smsSpp, kW, kH, false );
			const std::string maskText = PatchShippedScene( shipped, kMaskSpp, kW, kH, true );
			const std::string refText = PatchShippedScene(
				ReadFileText( root + "scenes/Tests/SMS/" + row.name + "_ref.RISEscene" ), row.vcmSpp, kW, kH, false );
			Check( !smsText.empty() && !refText.empty() && !maskText.empty(), label + ": shipped scene, mask variant and _ref twin read and patched" );
			if( smsText.empty() || refText.empty() || maskText.empty() ) continue;

			const std::string maskPath = WriteScene( maskText, "shipped_mask" );
			std::vector<double> maskImg;
			const double maskMean = RenderMean( maskPath, 1, 1.0, false, Point3( 0, 0, 0 ), label + " mask", nullptr, &maskImg, kMaskSalt );
			std::remove( maskPath.c_str() );
			double full = 0;
			for( const double v : maskImg ) full = v > full ? v : full;
			std::vector<char> S( maskImg.size(), 0 );
			std::size_t nS = 0, nPartial = 0;
			for( std::size_t i = 0; i < maskImg.size(); ++i ) {
				if( maskImg[i] > 0.99 * full ) { S[i] = 1; ++nS; }
				else if( maskImg[i] > 0.01 * full ) ++nPartial;
			}
			std::cout << "    " << row.name << ": slab mask S (coverage > 0.99) = " << nS << " of " << maskImg.size()
				<< " px (" << nPartial << " partial-coverage px excluded)" << std::endl;
			Check( maskMean >= 0 && full > 0 && maskImg.size() == std::size_t( kW ) * kH && nS > 40 && nS < 360, label + ": slab mask renders a plausible pixel set" );
			if( nS == 0 ) continue;

			const std::string smsPath = WriteScene( smsText, "shipped_sms" );
			const std::string refPath = WriteScene( refText, "shipped_ref" );
			std::vector<double> sms, ref;
			bool allValid = true;
			for( unsigned int t = 0; t < partCTrials; ++t ) {
				const unsigned int sd = seed++;
				const uint32_t salt = 0x9E3779B9u * sd;
				const double a = RenderMean( smsPath, sd, 1.0, false, Point3( 0, 0, 0 ), label + " sms", &S, nullptr, salt, true );
				const double b = RenderMean( refPath, sd, 1.0, false, Point3( 0, 0, 0 ), label + " ref", &S, nullptr, salt ^ 0x5bd1e995u );
				if( !( a > 0 ) || !( b > 0 ) ) allValid = false;
				sms.push_back( a );
				ref.push_back( b );
			}
			std::remove( smsPath.c_str() );
			std::remove( refPath.c_str() );
			Check( allValid, label + ": every render finite and non-black" );
			if( !allValid ) continue;
			const Stats sa = Summarize( sms ), sb = Summarize( ref );
			const double ratio = sa.mean / sb.mean;
			const double ratioSd = PairedRatioMeanSD(ref,sms,ratio,sb.mean);
			std::cout << std::setprecision( 6 ) << "    " << row.name << " on S: SMS(" << smsSpp << "spp) " << sa.mean << " +/- " << sa.sd
				<< "  VCM(" << row.vcmSpp << "spp) " << sb.mean << " +/- " << sb.sd
				<< "  ratio " << ratio << " +/- " << ratioSd << " (band " << row.lo << ".." << row.hi << ")" << std::endl;
			Check( ratio > row.lo && ratio < row.hi, label + ": SMS/VCM ratio on the slab pixels within band" );
			// Preserve the references' documented 2% disagreement allowance;
			// the remaining upper margin must cover three measured mean SDs.
			Check(3*ratioSd+0.02 < row.hi-1.0,label+": measured precision fits unchanged physics band");
		}
	}

	//! Part D (folded from SMSDisplacedEnergyTest, DL-352): compact check
	//! of displaced two-sheet SMS (`sms_k2_glassblock`) against its VCM _ref
	//! twin on the canonical slab mask, n >= 4 salted replicates.
	void TestDisplacedSMSEnergy( const unsigned int trials, const std::string& only )
	{
		const std::string label = "D: sms_k2_glassblock";
		if( !only.empty() && label.find( only ) == std::string::npos ) return;
		const unsigned int n = std::max( trials, 4u );
		const unsigned int kW = 40, kH = 30, kMaskSpp = 16;
		const unsigned int smsSpp = shippedSmsSppOverride ? shippedSmsSppOverride : 1280u;
		const unsigned int vcmSpp = 128u;
		std::cout << "D: displaced two-sheet SMS energy (DL-352, " << kW << "x" << kH
			<< " @ " << smsSpp << "/" << vcmSpp << " spp, n=" << n << ")" << std::endl;
		const char* media = std::getenv( "RISE_MEDIA_PATH" );
		const std::string root = media ? std::string( media ) : std::string();
		const std::string shipped = ReadFileText( root + "scenes/Tests/SMS/sms_k2_glassblock.RISEscene" );
		const std::string smsText = PatchShippedScene( shipped, smsSpp, kW, kH, false );
		const std::string maskText = PatchShippedScene( shipped, kMaskSpp, kW, kH, true );
		const std::string refText = PatchShippedScene(
			ReadFileText( root + "scenes/Tests/SMS/sms_k2_glassblock_ref.RISEscene" ), vcmSpp, kW, kH, false );
		Check( !smsText.empty() && !refText.empty() && !maskText.empty(), label + ": displaced scene, mask and _ref read and patched" );
		if( smsText.empty() || refText.empty() || maskText.empty() ) return;

		const std::string maskPath = WriteScene( maskText, "dl352_mask" );
		std::vector<double> maskImg;
		const double maskMean = RenderMean( maskPath, 1, 1.0, false, Point3( 0, 0, 0 ), label + " mask", nullptr, &maskImg, 0x5ca1ab1eu );
		std::remove( maskPath.c_str() );
		double full = 0;
		for( const double v : maskImg ) full = v > full ? v : full;
		std::vector<char> S( maskImg.size(), 0 );
		std::size_t nS = 0;
		for( std::size_t i = 0; i < maskImg.size(); ++i ) {
			if( maskImg[i] > 0.99 * full ) { S[i] = 1; ++nS; }
		}
		std::cout << "    sms_k2_glassblock: slab mask S = " << nS << " of " << maskImg.size() << " px" << std::endl;
		Check( maskMean >= 0 && full > 0 && maskImg.size() == std::size_t( kW ) * kH && nS > 18 && nS < 240,
			label + ": displaced slab mask renders a plausible pixel set" );
		if( nS == 0 ) return;

		const std::string smsPath = WriteScene( smsText, "dl352_sms" );
		const std::string refPath = WriteScene( refText, "dl352_vcm" );
		std::vector<double> sms, ref;
		bool allValid = true;
		for( unsigned int t = 0; t < n; ++t ) {
			const unsigned int sd = 352000u + renderSeedOffset + t;
			const uint32_t salt = 0x9E3779B9u * sd;
			const double a = RenderMean( smsPath, sd, 1.0, false, Point3( 0, 0, 0 ), label + " sms", &S, nullptr, salt, true );
			const double b = RenderMean( refPath, sd, 1.0, false, Point3( 0, 0, 0 ), label + " vcm", &S, nullptr, salt ^ 0x5bd1e995u, false );
			if( !( a > 0 ) || !( b > 0 ) ) allValid = false;
			sms.push_back( a );
			ref.push_back( b );
		}
		std::remove( smsPath.c_str() );
		std::remove( refPath.c_str() );
		Check( allValid, label + ": displaced SMS and VCM renders finite and lit" );
		if( !allValid ) return;

		const Stats sx = Summarize( sms ), sz = Summarize( ref );
		const double ratio = sx.mean / sz.mean;
		const double combinedSE = std::hypot( sx.sd, sz.sd ) / std::sqrt( double( n ) );
		const double band = std::min( 4.0 * combinedSE, 0.18 * sz.mean );
		std::cout << std::setprecision( 6 ) << "    sms_k2_glassblock on S: SMS(" << smsSpp << "spp) " << sx.mean << " +/- " << sx.sd
			<< "  VCM(" << vcmSpp << "spp) " << sz.mean << " +/- " << sz.sd
			<< "  SMS/VCM=" << ratio << "  combinedSE=" << combinedSE << "  cappedBand=" << band << std::endl;
		Check( ratio > 0.840 && ratio < 1.180, label + ": displaced SMS/VCM ratio within physics band [0.840, 1.180]" );
		Check( combinedSE < 0.10 * sz.mean, label + ": displaced combined SE < 10% of VCM mean" );
		Check( std::fabs( sx.mean - sz.mean ) <= band, label + ": displaced SMS agrees with VCM within capped 4*SE" );
	}
}

namespace {
 void TestDL312MirrorParity() {
  const auto path=WriteScene(BuildScene(Model::SMSMirror,Integrator::PT,1,16,"snell",1),"dl312_query");
  IJobPriv* job=nullptr;
  Check(RISE_CreateJobPriv(&job)&&job&&job->LoadAsciiSceneViaCst(path.c_str()),"DL-312 mirror fixture loads");
  if(!job) return;
  job->GetScene()->GetObjects()->PrepareForRendering();
  auto* shader=new StandardShader(std::vector<IShaderOp*>());
  auto* caster=new RayCaster(false,16,*shader,true);caster->AttachScene(job->GetScene());
  ManifoldSolverConfig cfg;cfg.enabled=true;cfg.biased=true;cfg.multiTrials=1;cfg.targetBounces=1;
  auto* solver=new ManifoldSolver(cfg);
  std::vector<const IObject*> casters;ManifoldSolver::EnumerateSpecularCasters(*job->GetScene(),casters);solver->SetSpecularCasters(casters);
  const auto* floor=job->GetScene()->GetObjects()->GetItem("floor_obj");
  std::vector<double> rgb,nm;
  const IORStack air(1);
  for(unsigned t=0;t<4;++t) {
   SobolSamplerTestHooks::ValueSalt().store(SobolSequence::HashCombine(312000+t,312u));
   double a=0,b=0;
   for(unsigned sample=0;sample<4096;++sample) {
    SobolSampler sr(sample,29),sn(sample,29);
    const Scalar posU = sr.Get1D();
    const Scalar posW = sr.Get1D();
    const Point3 pos(-3+6*posU,0,-3+6*posW);sn.Get1D();sn.Get1D();
    const Vector3 normal(0,1,0),wo=Vector3Ops::Normalize(Vector3Ops::mkVector3(Point3(0,2.2,3.4),pos));
    OrthonormalBasis3D onb;onb.CreateFromW(normal);
    const auto r=solver->EvaluateAtShadingPoint(pos,normal,normal,onb,floor->GetMaterial(),wo,*job->GetScene(),*caster,sr,&air);
    const auto n=solver->EvaluateAtShadingPointNM(pos,normal,normal,onb,floor->GetMaterial(),wo,*job->GetScene(),*caster,sn,550,&air);
    // Normalize the native spectral pricing (RGB painter uplift) before
    // comparing seed coverage. Geometry and mirror Jacobians are achromatic.
    RayIntersectionGeometric rig(Ray(pos,-wo),nullRasterizerState);
    rig.bHit=true;rig.ptIntersection=pos;rig.vNormal=normal;rig.vGeomNormal=normal;rig.onb=onb;
    const Vector3 incoming=Vector3Ops::Normalize(Vector3Ops::mkVector3(Point3(0,3.8,0),pos));
    const auto* bsdf=floor->GetMaterial()->GetBSDF();
    const Scalar f=bsdf->valueStateful(incoming,rig,&air)[0],fn=bsdf->valueStatefulNM(incoming,rig,550,&air);
    const auto* light=job->GetScene()->GetLights()->GetItem("point");
    const auto* mirror=job->GetScene()->GetObjects()->GetItem("mirror_obj")->GetMaterial();
    const Scalar tint=mirror->GetSpecularInfoNM(rig,air,550).attenuationNM/mirror->GetSpecularInfo(rig,air).attenuation[0];
    const Scalar pricing=(fn/f)*tint*light->emittedRadianceNM(Vector3(0,-1,0),550)/light->emittedRadiance(Vector3(0,-1,0))[0];
    a+=r.contribution[0];b+=n.contribution/pricing;
   }
   rgb.push_back(a/4096);nm.push_back(b/4096);
  }
  SobolSamplerTestHooks::ValueSalt().store(0);
  const auto a=Summarize(rgb),b=Summarize(nm);
  const double se=std::sqrt((a.sd*a.sd+b.sd*b.sd)/4);
  std::cout<<"DL-312 native query RGB="<<a.mean<<" NM="<<b.mean<<" combinedSE="<<se<<" ratio="<<b.mean/a.mean<<'\n';
  Check(a.mean>0&&b.mean>0&&std::fabs(a.mean-b.mean)<=3*se+1e-12,"DL-312 NM mirror supplements match RGB within three combined SE");
  solver->release();caster->release();shader->release();safe_release(job);std::remove(path.c_str());
 }

}

int main( int argc, char** argv )
{
	// Must precede scene loading / the first cached GlobalOptions read.
	if(!std::getenv("RISE_OPTIONS_FILE")) {
		std::snprintf(workerOptionsPath,sizeof(workerOptionsPath),"%s/exterior_options_%d.txt",RISE::TestSupport::ScratchBaseDir().c_str(),int(::getpid()));
		std::ofstream options(workerOptionsPath); options << "force_number_of_threads 1\n"; options.close();
		std::atexit([](){std::remove(workerOptionsPath);});
#ifdef _WIN32
		_putenv_s("RISE_OPTIONS_FILE",workerOptionsPath);
#else
		setenv("RISE_OPTIONS_FILE",workerOptionsPath,1);
#endif
	}
	if(argc==2&&std::string(argv[1])=="--dl312-only") {TestDL312MirrorParity();
        std::cout<<passCount<<" passed, "<<failCount<<" failed\n";return failCount?1:0;}
	unsigned int trials = 4;
	bool unitOnly = false;
	std::string only;
	for( int i = 1; i < argc; ++i ) {
		const std::string a( argv[i] );
		if( a == "--unit-only" ) unitOnly = true;
		else if( a == "--only" && i + 1 < argc ) only = argv[++i];
		else if(a=="--seed-offset" && i+1<argc) renderSeedOffset=std::strtoul(argv[++i],nullptr,10);
		else if(a=="--uniform-sms-spp" && i+1<argc) uniformSmsSppOverride=std::strtoul(argv[++i],nullptr,10);
		else if(a=="--shipped-sms-spp" && i+1<argc) shippedSmsSppOverride=std::strtoul(argv[++i],nullptr,10);
		else if( a == "--trials" && i + 1 < argc ) trials = static_cast<unsigned int>( std::atoi( argv[++i] ) );
	}
	if( trials < 4 ) trials = 4;

	std::cout << "=== DL-290 exterior-index invariance (non-SSS boundary models) ===" << std::endl;
	{
		MaterialJob mj;
		const std::string mats =
			CookTorranceChunk( "ct_air", 1.0, 1.5, 0.5, false ) +
			CookTorranceChunk( "ct_scaled", kScale, 1.5, 0.5, false ) +
			CookTorranceChunk( "ct_matched", 1.0, 1.5, 0.0, true ) +
			"cooktorrance_material\n{\n\tname ct_matched_nospec\n\trd black\n\trs black\n\tfacets 0.25\n\tior 1.5\n\textinction 0\n}\n\n" +
			HairChunk( "hair_air", 1.0, 0.4 ) +
			HairChunk( "hair_scaled", kScale, 0.4 ) +
			HairChunk( "hair_opaque_matched", 1.0, 2000.0 ) +
			WeaveChunk( "weave_air", 1.0 ) +
			WeaveChunk( "weave_scaled", kScale ) +
			SkinChunk( "skin_air", 1.0, 1.55 ) +
			SkinChunk( "skin_scaled", kScale, 1.55 ) +
			SkinChunk( "skin_air_matched", 1.0, 1.0 ) +
			SkinChunk( "skin_scaled_matched", kScale, 1.0 );
		Check( mj.Load( mats ), "materials scene loads" );
		TestCookTorrance( mj );
		TestHair( mj );
		TestWeave( mj );
		TestSkin( mj );
	}
	TestSMSRigs();
	TestSeedWalkOpenSheets();
	TestSeedWalkKnownFailures();
	TestNewtonIndexContinuity();
	TestPairedRatioUncertainty();
	if( !unitOnly ) {
		TestRenderedInvariance( trials, only );
		TestShippedMatchedIndexScenes( trials, only );
		TestDisplacedSMSEnergy( trials, only );
	}
	std::cout << "=== " << passCount << " passed, " << failCount << " failed ===" << std::endl;
	return failCount == 0 ? 0 : 1;
}
