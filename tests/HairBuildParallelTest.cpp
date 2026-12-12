//////////////////////////////////////////////////////////////////////
//
//  HairBuildParallelTest.cpp - A deferred groom's realization (strand
//    generation, segment emission, segment BVH) is the same groom
//    whatever the thread count, and is timed at the parameters of a
//    real production groom.
//
//    1. THREAD-COUNT INDEPENDENCE.  Each fixture recipe is realized on
//       the pool and with HairGeometry::ForTest_SetForceSerialBuild, and
//       the two HairGeometry::BuildDigest()s (strand arrays + groom box
//       + counts + the segment BVH's serialization: nodes, leaf-order
//       primitives, root box) must be equal.  The fixtures cover the
//       production groom's parameters, every painter slot + clumping +
//       curl + gravity, a guided groom, and a groom small enough to stay
//       on the serial paths.  The digest of the all-serial builder that
//       predates the pool one is printed beside each for comparison.
//
//    2. TIMING (printed, not gated).  The `globe_ball_obj_fuzz` groom of
//       rendered/drowned_observatory (sphere radius 0.78, count 648960,
//       segments 4, base_detail 48, frizz 0.35) is realized three times
//       and the generate-only and full-Realize times are printed.  Pass
//       `--timing-only` to skip the digests, `--count N` to change the
//       timed strand count, `--print` to print the digests.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IGeometry.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Geometry/HairGenerator.h"
#include "../src/Library/Geometry/HairGeometry.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/ThreadPool.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_checks = 0;
	int g_failures = 0;

	void Check( const bool ok, const std::string& what )
	{
		++g_checks;
		if( !ok ) {
			++g_failures;
			std::printf( "  FAIL: %s\n", what.c_str() );
		} else {
			std::printf( "  ok:   %s\n", what.c_str() );
		}
	}

	//! Density mask that varies over the base's UV domain (keeps about
	//! two thirds of the candidates, in bands).
	class BandDensity :
		public virtual IScalarPainter,
		public virtual Reference
	{
	protected:
		virtual ~BandDensity() {}
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			const Scalar u = ri.ptCoord.x * 9.0;
			return ScalarTriple( ( u - (Scalar)(int)u ) < 0.33 ? Scalar(0.2) : Scalar(0.95) );
		}
		bool HasPerChannelVariation() const override { return false; }
	};

	//! Length scale varying with the root's V (including a zero band, so
	//! some candidates are dropped as zero-length).
	class RampLength :
		public virtual IScalarPainter,
		public virtual Reference
	{
	protected:
		virtual ~RampLength() {}
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			return ScalarTriple( ri.ptCoord.y < 0.05 ? Scalar(0) : Scalar(0.5) + ri.ptCoord.y );
		}
		bool HasPerChannelVariation() const override { return false; }
	};

	HairGroomRecipe ProductionRecipe( IGeometry* base, unsigned int count )
	{
		HairGroomRecipe r;
		r.pBase        = base;
		r.p.count      = count;
		r.p.segments   = 4;
		r.p.length     = 0.0182;
		r.p.widthRoot  = 0.00031200000000000005;
		r.p.widthTip   = 0.00010400000000000001;
		r.p.seed       = 791066;
		r.p.baseDetail = 48;
		r.p.frizz      = 0.35;
		return r;
	}

	struct Built
	{
		uint64_t digest = 0;
		unsigned int strands = 0;
		unsigned int segments = 0;
	};

	Built Realize( const HairGroomRecipe& r, double* msOut = nullptr )
	{
		Built out;
		IGeometry* g = 0;
		if( !RISE_API_CreateHairGeometryGroom( &g, r, "parallel_test" ) || !g ) return out;
		const auto t0 = std::chrono::steady_clock::now();
		g->Realize();
		const auto t1 = std::chrono::steady_clock::now();
		if( msOut ) *msOut = std::chrono::duration<double, std::milli>( t1 - t0 ).count();
		const HairGeometry* h = dynamic_cast<const HairGeometry*>( g );
		if( h ) {
			out.digest = h->BuildDigest();
			out.strands = h->numStrands();
			out.segments = h->numSegments();
		}
		g->release();
		return out;
	}

	struct Fixture
	{
		const char* name;
		uint64_t pinned;	//!< digest from the all-serial builder at master f7c3722b0 (make LTO=thin, macOS arm64); 0 = none.  Printed, NOT gated: another compiler or LTO mode may round the arc sums differently
		HairGroomRecipe recipe;
	};
}

int main( int argc, char** argv )
{
	unsigned int timedCount = 648960;
	bool timingOnly = false;
	bool print = false;
	for( int i = 1; i < argc; ++i ) {
		if( std::strcmp( argv[i], "--count" ) == 0 && i + 1 < argc ) timedCount = (unsigned int)std::atoi( argv[++i] );
		else if( std::strcmp( argv[i], "--timing-only" ) == 0 ) timingOnly = true;
		else if( std::strcmp( argv[i], "--print" ) == 0 ) print = true;
	}

	std::printf( "===== HairBuildParallelTest =====\n" );
	std::printf( "pool workers: %u\n", GlobalThreadPool().NumWorkers() );

	IGeometry* sphere = 0;
	IGeometry* box = 0;
	if( !RISE_API_CreateSphereGeometry( &sphere, 0.78 ) || !sphere ||
	    !RISE_API_CreateBoxGeometry( &box, 1.0, 0.5, 2.0 ) || !box ) {
		std::printf( "base geometry refused\n" );
		return 1;
	}

	if( !timingOnly )
	{
		std::printf( "\n=== 1. Pool build == single-threaded build ===\n" );

		BandDensity* density = new BandDensity();
		RampLength*  lengthScale = new RampLength();
		IPainter*    comb = 0;
		RISE_API_CreateUniformColorPainter( &comb, RISEPel( 0.8, 0.35, 0.5 ) );

		// Guide set: three short bent polylines near the box.
		const std::vector<double> guidePts = {
			-0.5, 0.3, 0.0,   -0.5, 0.5, 0.1,   -0.4, 0.7, 0.3,
			 0.5, 0.3, 0.0,    0.6, 0.5, -0.1,   0.7, 0.6, -0.3,   0.8, 0.7, -0.4,
			 0.0, 0.3, 1.0,    0.0, 0.6, 1.1 };
		const std::vector<unsigned int> guideCounts = { 3, 4, 2 };

		std::vector<Fixture> fx;
		{
			Fixture f{ "production params, 150000 strands", 0x8a62058108c1ffffull, ProductionRecipe( sphere, 150000 ) };
			fx.push_back( f );
		}
		{
			Fixture f{ "every painter + clump + curl + gravity, 120000 candidates", 0x8cebafe5770b6069ull, ProductionRecipe( sphere, 120000 ) };
			f.recipe.p.segments   = 7;
			f.recipe.p.gravity    = 0.3;
			f.recipe.p.curlRadius = 0.002;
			f.recipe.p.curlStep   = 0.006;
			f.recipe.p.clump      = 0.6;
			f.recipe.p.clumpSize  = 0.05;
			f.recipe.pDensity     = density;
			f.recipe.pLengthScale = lengthScale;
			f.recipe.pComb        = comb;
			fx.push_back( f );
		}
		{
			Fixture f{ "guided, box base, 90000 strands", 0x5d8fd899f5b0c507ull, ProductionRecipe( box, 90000 ) };
			f.recipe.p.segments = 5;
			f.recipe.p.length   = 0.2;
			f.recipe.p.baseDetail = 8;
			f.recipe.guidePoints      = guidePts.data();
			f.recipe.guidePointCounts = guideCounts.data();
			f.recipe.numGuides        = (unsigned int)guideCounts.size();
			fx.push_back( f );
			// Painter-free, so generation runs on the pool, with every
			// unpainted styling pass on.
			Fixture g{ "guided + clump + curl + gravity, box base, 90000 strands", 0, f.recipe };
			g.recipe.p.clump      = 0.5;
			g.recipe.p.clumpSize  = 0.1;
			g.recipe.p.curlRadius = 0.01;
			g.recipe.p.curlStep   = 0.05;
			g.recipe.p.gravity    = 0.2;
			fx.push_back( g );
		}
		{
			Fixture f{ "small groom (serial BVH path), 3000 strands", 0xa6f8621123cb3de4ull, ProductionRecipe( sphere, 3000 ) };
			fx.push_back( f );
		}

		for( size_t i = 0; i < fx.size(); ++i ) {
			HairGeometry::ForTest_SetForceSerialBuild( true );
			const Built s = Realize( fx[i].recipe );
			HairGeometry::ForTest_SetForceSerialBuild( false );
			const Built a = Realize( fx[i].recipe );
			const Built b = Realize( fx[i].recipe );
			std::printf( "  %s: %u strands, %u segments, digest 0x%016" PRIx64 " (serial 0x%016" PRIx64 "; %s)\n",
				fx[i].name, a.strands, a.segments, a.digest, s.digest,
				fx[i].pinned == 0 ? "no pre-parallel digest recorded" :
				a.digest == fx[i].pinned ? "equals the pre-parallel builder's" : "DIFFERS FROM the pre-parallel builder's" );
			if( print ) continue;
			Check( a.strands > 0 && a.segments > 0, std::string( fx[i].name ) + ": groom is non-empty" );
			Check( a.digest == b.digest, std::string( fx[i].name ) + ": two pool realizations are identical" );
			Check( a.digest == s.digest && a.strands == s.strands && a.segments == s.segments,
				std::string( fx[i].name ) + ": the pool build equals the single-threaded build" );
		}

		density->release();
		lengthScale->release();
		if( comb ) comb->release();
	}

	std::printf( "\n=== 2. Production-groom timing (%u strands) ===\n", timedCount );
	{
		const HairGroomRecipe r = ProductionRecipe( sphere, timedCount );
		for( int rep = 0; rep < 3; ++rep ) {
			const auto t0 = std::chrono::steady_clock::now();
			std::vector<HairGeometry::StrandDesc> strands;
			GenerateHairStrands( r, "timing", strands );
			const auto t1 = std::chrono::steady_clock::now();
			double realizeMs = 0;
			const Built b = Realize( r, &realizeMs );
			std::printf( "  rep %d: generate-only %.1f ms | full Realize %.1f ms (%u strands, %u segments, digest 0x%016" PRIx64 ")\n",
				rep, std::chrono::duration<double, std::milli>( t1 - t0 ).count(), realizeMs,
				b.strands, b.segments, b.digest );
		}
	}

	sphere->release();
	box->release();

	std::printf( "\nchecks run:    %d\nchecks failed: %d\n", g_checks, g_failures );
	if( g_failures > 0 ) {
		std::printf( "HairBuildParallelTest FAILED\n" );
		return 1;
	}
	std::printf( "All hair build parallel tests passed!\n" );
	return 0;
}
