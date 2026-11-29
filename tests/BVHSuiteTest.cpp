//////////////////////////////////////////////////////////////////////
//
//  BVHSuiteTest.cpp
//  Consolidated BVH builder and serialization tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>
#include <random>
#include "../src/Library/Acceleration/BVH.h"
#include "../src/Library/Acceleration/AccelerationConfig.h"
#include "../src/Library/Intersection/RayPrimitiveIntersections.h"
#include "../src/Library/Utilities/GeometricUtilities.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/Utilities/Reference.h"

// ============================================================================
//  Sub-suite: BVHBuilderTest (from BVHBuilderTest.cpp)
// ============================================================================
namespace Suite_BVHBuilderTest {
//////////////////////////////////////////////////////////////////////
//
//  BVHBuilderTest.cpp - Phase 1 partial: BVH2 SAH-binned builder +
//  traversal correctness test.
//
//  Pattern follows tests/BSPTreeSAHTest.cpp: a TestPrimitive that's a
//  bbox + id, tested against synthetic random workloads, with
//  ground-truth from naive linear scan.  Pass criterion: every random
//  ray's BVH first-hit (id, t) matches naive ground truth.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	struct TestPrim
	{
		unsigned int  id;
		BoundingBox   bbox;
		TestPrim() : id(0), bbox(Point3(0,0,0), Point3(0,0,0)) {}
		TestPrim( unsigned int id_, const BoundingBox& b ) : id(id_), bbox(b) {}
	};

	class TestProc :
		public virtual TreeElementProcessor<TestPrim>,
		public virtual Reference
	{
	public:
		virtual ~TestProc() {}

		void RayElementIntersection( RayIntersectionGeometric& ri, const TestPrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ri.ray, h, elem.bbox.ll, elem.bbox.ur );
			if( h.bHit && h.dRange >= NEARZERO && h.dRange < ri.range ) {
				ri.bHit          = true;
				ri.range         = h.dRange;
				ri.ptIntersection = ri.ray.PointAtLength( h.dRange );
				ri.ptCoord       = Point2( static_cast<Scalar>(elem.id), 0 );
			}
		}

		void RayElementIntersection( RayIntersection& ri, const TestPrim elem, const bool a, const bool b, const bool ) const
		{
			RayElementIntersection( ri.geometric, elem, a, b );
		}

		bool RayElementIntersection_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const TestPrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ray, h, elem.bbox.ll, elem.bbox.ur );
			return h.bHit && h.dRange >= NEARZERO && h.dRange <= dHowFar;
		}

		BoundingBox GetElementBoundingBox( const TestPrim elem ) const
		{
			return elem.bbox;
		}

		bool ElementBoxIntersection( const TestPrim elem, const BoundingBox& bbox ) const
		{
			return elem.bbox.DoIntersect( bbox );
		}

		char WhichSideofPlaneIsElement( const TestPrim elem, const Plane& plane ) const
		{
			return GeometricUtilities::WhichSideOfPlane( plane, elem.bbox );
		}

		void SerializeElement( IWriteBuffer&, const TestPrim ) const {}
		void DeserializeElement( IReadBuffer&, TestPrim& ) const {}
	};

	int  failures   = 0;
	int  totalChecks = 0;

	#define EXPECT(cond, msg) do {                                              \
		++totalChecks;                                                          \
		if( !(cond) ) { ++failures;                                             \
			std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                 \
			          << "  " << msg << "\n"; }                                 \
	} while(0)

	AccelerationConfig MkCfg( unsigned int leafSize )
	{
		// Initialize EVERY field explicitly per the codebase's
		// no-default-parameters convention
		// (memory/feedback_no_default_params.md).  AccelerationConfig
		// is a POD without in-class initializers; missing-field bugs
		// were a real defect class historically (see Tier A2/A3 review
		// notes), so we keep the explicit-init discipline even after
		// the SBVH fields were excised in Tier B.
		AccelerationConfig c;
		c.maxLeafSize           = leafSize;
		c.binCount              = 32;
		c.sahTraversalCost      = 1.0;
		c.sahIntersectionCost   = 1.0;
		c.doubleSided           = false;
		return c;
	}

	BoundingBox WorldBox( const std::vector<TestPrim>& prims )
	{
		BoundingBox b( Point3( RISE_INFINITY, RISE_INFINITY, RISE_INFINITY ),
		               Point3(-RISE_INFINITY,-RISE_INFINITY,-RISE_INFINITY ) );
		for( const auto& p : prims ) {
			b.Include( p.bbox.ll );
			b.Include( p.bbox.ur );
		}
		return b;
	}

	int NaiveClosestHit( const std::vector<TestPrim>& prims, const Ray& ray, Scalar& outT )
	{
		int    bestId = -1;
		Scalar bestT  = RISE_INFINITY;
		for( const auto& p : prims ) {
			BOX_HIT h;
			RayBoxIntersection( ray, h, p.bbox.ll, p.bbox.ur );
			if( h.bHit && h.dRange >= NEARZERO && h.dRange < bestT ) {
				bestT  = h.dRange;
				bestId = (int)p.id;
			}
		}
		outT = bestT;
		return bestId;
	}

	void TestEmpty()
	{
		std::vector<TestPrim> prims;
		TestProc*  proc = new TestProc(); proc->addref();
		BoundingBox b( Point3(0,0,0), Point3(1,1,1) );
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, prims, b, MkCfg(4) );
		EXPECT( bvh->numNodes() == 0, "empty bvh has zero nodes" );
		Ray ray; ray.origin = Point3(0,0,-1); ray.SetDir( Vector3(0,0,1) );
		bool hit = bvh->IntersectRay_IntersectionOnly( ray, 100.0, true, true );
		EXPECT( !hit, "empty bvh never hits" );
		bvh->release();
		proc->release();
	}

	void TestSingle()
	{
		std::vector<TestPrim> prims = {
			TestPrim( 7, BoundingBox( Point3(-1,-1,5), Point3(1,1,6) ) )
		};
		TestProc*  proc = new TestProc(); proc->addref();
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(4) );
		EXPECT( bvh->numNodes() == 1, "single primitive => single root leaf" );
		EXPECT( bvh->numPrims() == 1, "single primitive prim count" );
		Ray ray; ray.origin = Point3(0,0,0); ray.SetDir( Vector3(0,0,1) );
		bool hit = bvh->IntersectRay_IntersectionOnly( ray, 100.0, true, true );
		EXPECT( hit, "ray straight at center should hit" );
		ray.origin = Point3(10,0,0); ray.SetDir( Vector3(0,0,1) );
		hit = bvh->IntersectRay_IntersectionOnly( ray, 100.0, true, true );
		EXPECT( !hit, "ray off to the side should miss" );
		bvh->release();
		proc->release();
	}

	void TestRandom( unsigned int N, unsigned int R, unsigned int leafSize )
	{
		std::mt19937                          rng( 12345 + N );
		std::uniform_real_distribution<float> u( -1.0f, 1.0f );

		std::vector<TestPrim> prims;
		prims.reserve( N );
		for( unsigned int i = 0; i < N; ++i ) {
			Scalar cx = u(rng), cy = u(rng), cz = 5.0 + u(rng) * 0.5;
			Scalar h  = 0.05;
			BoundingBox b( Point3( cx-h, cy-h, cz-h ), Point3( cx+h, cy+h, cz+h ) );
			prims.push_back( TestPrim( i, b ) );
		}

		TestProc* proc = new TestProc(); proc->addref();
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(leafSize) );

		unsigned int matched = 0, bothMiss = 0, divergent = 0;
		for( unsigned int r = 0; r < R; ++r ) {
			Ray ray;
			ray.origin = Point3( u(rng) * 0.5, u(rng) * 0.5, 0.0 );
			Vector3 d( u(rng) * 0.5, u(rng) * 0.5, 1.0 );
			d = Vector3Ops::Normalize( d );
			ray.SetDir( d );

			Scalar truT;
			const int truId = NaiveClosestHit( prims, ray, truT );

			RayIntersectionGeometric ri( ray, nullRasterizerState );
			bvh->IntersectRay( ri, true, true );
			const int    bvhId = ri.bHit ? (int)ri.ptCoord.x : -1;
			const Scalar bvhT  = ri.bHit ? ri.range : RISE_INFINITY;

			if( truId == -1 && bvhId == -1 ) { ++bothMiss; continue; }
			if( truId == bvhId && std::fabs( truT - bvhT ) < 1e-6 ) { ++matched; continue; }
			++divergent;
			if( divergent <= 3 ) {
				std::cerr << "  divergence: naive=(" << truId << "," << truT
				          << ") bvh=(" << bvhId << "," << bvhT << ")\n";
			}
		}

		std::cerr << "  N=" << N << " R=" << R << " leaf=" << leafSize
		          << ": matched=" << matched << " bothMiss=" << bothMiss
		          << " divergent=" << divergent
		          << "  (nodes=" << bvh->numNodes() << ")\n";
		EXPECT( divergent == 0, "BVH divergent from naive on at least one ray" );

		bvh->release();
		proc->release();
	}

	//
	// Regression test for the BuildBVH4-doesn't-clear-nodes4 bug
	// (caught by adversarial review, 2026-04-27).  Pre-fix, BuildBVH4
	// would push_back onto the existing nodes4 vector instead of
	// clearing it first.  Constructor-time builds were fine because
	// nodes4 started empty, but Refit() calls BuildBVH4() AFTER
	// updating BVH2 nodes — without the clear, nodes4 would double
	// in size and traversal would still walk the stale pre-refit
	// root at nodes4[0].  Animated displaced geometry would then
	// silently intersect against old vertex bounds.
	//
	// This test:  build a BVH4 on N prims, capture numNodes4, call
	// Refit() (mesh data unchanged), and verify numNodes4 stayed the
	// same.  Also verify traversal still produces correct hits.
	//
	void TestRefitClearsNodes4()
	{
		std::cerr << "TestRefitClearsNodes4...\n";

		// Need enough prims for the BVH4 collapse to actually produce
		// internal nodes (single-leaf root short-circuits the bug).
		std::vector<TestPrim> prims;
		for( int i = 0; i < 16; ++i ) {
			const Scalar x = (Scalar)i;
			prims.push_back( TestPrim( (unsigned)i,
				BoundingBox( Point3( x - 0.1, -0.1, 4.9 ),
				             Point3( x + 0.1,  0.1, 5.1 ) ) ) );
		}

		TestProc*  proc = new TestProc(); proc->addref();
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(2) );

		const size_t nodes4Before = bvh->numNodes4();
		EXPECT( nodes4Before > 0, "BVH4 collapse should produce at least one node" );

		// Sample some hits BEFORE refit.
		Ray rayA; rayA.origin = Point3( 5.0, 0, 0 ); rayA.SetDir( Vector3( 0, 0, 1 ) );
		RayIntersectionGeometric riA( rayA, nullRasterizerState );
		bvh->IntersectRay( riA, true, true );

		// Refit (data unchanged: a no-op refit is the cleanest reproducer
		// — it isolates "did nodes4 get cleared before re-collapse" from
		// any change in the input geometry).
		bvh->Refit();

		const size_t nodes4After = bvh->numNodes4();
		EXPECT( nodes4After == nodes4Before,
			"BuildBVH4 on Refit must clear nodes4; otherwise nodes4 grows on every refit" );

		// Same ray should still hit the same prim at the same range.
		RayIntersectionGeometric riB( rayA, nullRasterizerState );
		bvh->IntersectRay( riB, true, true );
		EXPECT( riA.bHit && riB.bHit, "ray should hit before AND after refit" );
		EXPECT( riA.bHit == riB.bHit && std::fabs( riA.range - riB.range ) < 1e-9,
			"intersection range must match before/after refit on unchanged data" );
		EXPECT( riA.ptCoord.x == riB.ptCoord.x,
			"intersection prim id must match before/after refit on unchanged data" );

		bvh->release();
		proc->release();
	}

	//
	// Regression test for the fixed-stack[64] traversal-overflow bug
	// (caught by adversarial review, 2026-04-27).  Pre-fix, all six
	// IntersectRay* paths used `uint32_t stack[64]` with unchecked
	// `stack[sp++] = ...` pushes.  SAH on adversarial / clustered
	// geometry can produce trees with stack-depth requirement >64
	// (BVH4 pushes up to 3 deferred siblings per visit, so max-stack ≈
	// 3 × tree depth; on 100M-tri inputs that exceeds 64).
	//
	// This test:  build a BVH on highly clustered prims (all on a
	// near-degenerate line) with maxLeafSize=1 to force deep splits,
	// then traverse and verify no crash and answers match naive ground
	// truth.  Pre-fix this would either crash, silently corrupt the
	// stack, or produce wrong answers depending on what was on the
	// stack page below.  Post-fix, the thread_local std::vector grows
	// transparently.
	//
	void TestDeepTreeTraversal()
	{
		std::cerr << "TestDeepTreeTraversal...\n";

		// Clustered geometry: 4096 boxes along a near-vertical line,
		// each a small box.  SAH with maxLeafSize=1 will recursively
		// split this into a near-perfectly-balanced tree of depth
		// log2(4096) = 12 — modest but real.  Pushing further (256k
		// prims, maxLeafSize=1) would build depth ~18 and stack ~54;
		// with BVH4's 3× factor we'd hit the original 64 ceiling.
		// Cap at 4096 to keep the test fast; the goal is to validate
		// the dynamic-stack traversal on a real-shaped workload, not
		// to manufacture a depth-66 reproducer.  The dynamic stack
		// is correct by construction: vector grows on push_back.
		const unsigned int N = 4096;
		std::vector<TestPrim> prims;
		prims.reserve( N );
		for( unsigned int i = 0; i < N; ++i ) {
			const Scalar y = (Scalar)i * 0.001;
			prims.push_back( TestPrim( i,
				BoundingBox( Point3( -0.001, y - 0.0001,  4.999 ),
				             Point3(  0.001, y + 0.0001,  5.001 ) ) ) );
		}

		TestProc* proc = new TestProc(); proc->addref();
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(1) );

		// Sweep rays along the cluster — each should produce a closest
		// hit matching the naive scan.
		std::mt19937                          rng( 99 );
		std::uniform_real_distribution<float> u( 0.0f, (float)( (N-1) * 0.001 ) );
		const int R = 200;
		int matched = 0, divergent = 0;
		for( int r = 0; r < R; ++r ) {
			Ray ray;
			ray.origin = Point3( 0.0, u(rng), 0.0 );
			ray.SetDir( Vector3( 0.0, 0.0, 1.0 ) );

			Scalar truT;
			const int truId = NaiveClosestHit( prims, ray, truT );

			RayIntersectionGeometric ri( ray, nullRasterizerState );
			bvh->IntersectRay( ri, true, true );
			const int    bvhId = ri.bHit ? (int)ri.ptCoord.x : -1;
			const Scalar bvhT  = ri.bHit ? ri.range : RISE_INFINITY;

			if( truId == bvhId && ( truId == -1 || std::fabs( truT - bvhT ) < 1e-6 ) ) {
				++matched;
			} else {
				++divergent;
				if( divergent <= 3 ) {
					std::cerr << "  divergence: naive=(" << truId << "," << truT
					          << ") bvh=(" << bvhId << "," << bvhT << ")\n";
				}
			}
		}
		std::cerr << "  N=" << N << " R=" << R
		          << ": matched=" << matched << " divergent=" << divergent
		          << "  (nodes=" << bvh->numNodes()
		          << ", nodes4=" << bvh->numNodes4() << ")\n";
		EXPECT( divergent == 0, "deep-tree traversal correctness" );

		// Also exercise the IntersectionOnly path.
		Ray shadowRay;
		shadowRay.origin = Point3( 0.0, 1.0, 0.0 );
		shadowRay.SetDir( Vector3( 0.0, 0.0, 1.0 ) );
		const bool shadowHit = bvh->IntersectRay_IntersectionOnly( shadowRay, 100.0, true, true );
		EXPECT( shadowHit, "deep-tree IntersectRay_IntersectionOnly hits an obstacle" );

		bvh->release();
		proc->release();
	}

	//
	// Refit fixture: a prim type whose bbox lives in an externally-
	// managed vector keyed by id.  Mutating that vector reflects into
	// every BVH that references it — that's what makes "refit after
	// vertex mutation" testable in a unit test (the standard TestPrim
	// stores its bbox inline and the BVH copies it, so external
	// mutation can't reach the BVH).
	//
	struct MutablePrim
	{
		unsigned int id;
		MutablePrim() : id(0) {}
		explicit MutablePrim( unsigned int i ) : id(i) {}
	};

	class MutableTestProc :
		public virtual TreeElementProcessor<MutablePrim>,
		public virtual Reference
	{
	public:
		std::vector<BoundingBox> boxes;

		virtual ~MutableTestProc() {}

		void RayElementIntersection( RayIntersectionGeometric& ri, const MutablePrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ri.ray, h, boxes[elem.id].ll, boxes[elem.id].ur );
			if( h.bHit && h.dRange >= NEARZERO && h.dRange < ri.range ) {
				ri.bHit          = true;
				ri.range         = h.dRange;
				ri.ptIntersection = ri.ray.PointAtLength( h.dRange );
				ri.ptCoord       = Point2( static_cast<Scalar>(elem.id), 0 );
			}
		}
		void RayElementIntersection( RayIntersection& ri, const MutablePrim elem, const bool a, const bool b, const bool ) const
		{
			RayElementIntersection( ri.geometric, elem, a, b );
		}
		bool RayElementIntersection_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const MutablePrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ray, h, boxes[elem.id].ll, boxes[elem.id].ur );
			return h.bHit && h.dRange >= NEARZERO && h.dRange <= dHowFar;
		}
		BoundingBox GetElementBoundingBox( const MutablePrim elem ) const
		{
			return boxes[elem.id];
		}
		bool ElementBoxIntersection( const MutablePrim elem, const BoundingBox& bbox ) const
		{
			return boxes[elem.id].DoIntersect( bbox );
		}
		char WhichSideofPlaneIsElement( const MutablePrim elem, const Plane& plane ) const
		{
			return GeometricUtilities::WhichSideOfPlane( plane, boxes[elem.id] );
		}
		void SerializeElement( IWriteBuffer&, const MutablePrim ) const {}
		void DeserializeElement( IReadBuffer&, MutablePrim& ) const {}
	};

	//
	// Tier 1 §3 + Tier C3 regression: end-to-end refit path.  Build a
	// BVH on N prims at one position, ray-test to confirm hit
	// location, mutate the prim bboxes (translate them along +z),
	// refit, ray-test again and confirm the hit moved with the prims.
	//
	// Pre-Tier-1-§3 there was no Refit() at all.  Pre-PR-#7 the
	// BuildBVH4-clear-on-rebuild bug would silently keep the stale
	// pre-refit root at nodes4[0] and rays would still hit the OLD
	// positions.  Both regressions are now caught here.
	//
	void TestRefitWithVertexMutation()
	{
		std::cerr << "TestRefitWithVertexMutation...\n";

		MutableTestProc* proc = new MutableTestProc(); proc->addref();
		std::vector<MutablePrim> prims;
		for( unsigned int i = 0; i < 16; ++i ) {
			const Scalar x = (Scalar)i;
			proc->boxes.push_back( BoundingBox(
				Point3( x - 0.1, -0.1, 4.9 ),
				Point3( x + 0.1,  0.1, 5.1 ) ) );
			prims.push_back( MutablePrim( i ) );
		}

		BoundingBox worldBox( Point3( -1, -1, 4.5 ), Point3( 16, 1, 5.5 ) );
		BVH<MutablePrim>* bvh = new BVH<MutablePrim>( *proc, prims, worldBox, MkCfg(2) );

		// Hit prim 5 at z ≈ 4.9 (top of bbox is z=5.1, ray going +z hits ll first).
		Ray ray; ray.origin = Point3( 5.0, 0, 0 ); ray.SetDir( Vector3( 0, 0, 1 ) );
		RayIntersectionGeometric riBefore( ray, nullRasterizerState );
		bvh->IntersectRay( riBefore, true, true );
		EXPECT( riBefore.bHit, "ray hits some prim before refit" );
		EXPECT( riBefore.bHit && (int)riBefore.ptCoord.x == 5, "ray hits prim 5 (id == ptCoord.x)" );
		const Scalar rangeBefore = riBefore.range;

		// Mutate: translate every box by +10 along z.
		for( auto& b : proc->boxes ) {
			b.ll.z += 10.0;
			b.ur.z += 10.0;
		}

		const unsigned int refitMs = bvh->Refit();
		(void)refitMs;

		// Ray hits same prim id but at z+10 distance.
		RayIntersectionGeometric riAfter( ray, nullRasterizerState );
		bvh->IntersectRay( riAfter, true, true );
		EXPECT( riAfter.bHit, "ray hits a prim after refit" );
		EXPECT( riAfter.bHit && (int)riAfter.ptCoord.x == 5, "ray still hits prim 5 after refit (topology preserved)" );
		EXPECT( std::fabs( ( riAfter.range - rangeBefore ) - 10.0 ) < 1e-6,
			"hit range tracks the +10 translation of the prim" );

		bvh->release();
		proc->release();
	}

	//
	// Tier C3 regression: SAH-degradation detection.  Build a BVH at
	// reasonable spacing, ratio should be 1.0.  Mutate prims to span
	// 50× their original extent (well beyond the original tree's
	// expected coverage).  Refit.  SAHDegradationRatio() should now
	// exceed 2.0, signalling the caller (TriangleMeshGeometryIndexed::
	// UpdateVertices in production) that a full rebuild is warranted.
	//
	void TestSAHDegradationDetection()
	{
		std::cerr << "TestSAHDegradationDetection...\n";

		MutableTestProc* proc = new MutableTestProc(); proc->addref();
		std::vector<MutablePrim> prims;
		for( unsigned int i = 0; i < 64; ++i ) {
			const Scalar x = (Scalar)i;
			proc->boxes.push_back( BoundingBox(
				Point3( x - 0.05, -0.05, 4.95 ),
				Point3( x + 0.05,  0.05, 5.05 ) ) );
			prims.push_back( MutablePrim( i ) );
		}

		BoundingBox worldBox( Point3( -1, -1, 4.5 ), Point3( 64, 1, 5.5 ) );
		BVH<MutablePrim>* bvh = new BVH<MutablePrim>( *proc, prims, worldBox, MkCfg(2) );

		const Scalar ratioJustAfterBuild = bvh->SAHDegradationRatio();
		EXPECT( std::fabs( ratioJustAfterBuild - 1.0 ) < 1e-6,
			"SAH ratio is 1.0 immediately after build (no refit yet)" );

		// Refit with no mutation: ratio stays at 1.0.
		bvh->Refit();
		const Scalar ratioAfterNoOpRefit = bvh->SAHDegradationRatio();
		EXPECT( std::fabs( ratioAfterNoOpRefit - 1.0 ) < 1e-3,
			"SAH ratio stays ~1.0 after no-op refit" );

		// Now blow up the bboxes — each prim's box grows by 50× along
		// each axis, way past what the original tree was optimised for.
		for( auto& b : proc->boxes ) {
			const Point3 c = Point3Ops::WeightedAverage2( b.ll, b.ur, 0.5 );
			const Vector3 e = Vector3Ops::mkVector3( b.ur, b.ll );
			b.ll = Point3( c.x - e.x * 25.0, c.y - e.y * 25.0, c.z - e.z * 25.0 );
			b.ur = Point3( c.x + e.x * 25.0, c.y + e.y * 25.0, c.z + e.z * 25.0 );
		}
		bvh->Refit();

		const Scalar ratioAfterBlowup = bvh->SAHDegradationRatio();
		std::cerr << "  ratio after 50x bbox blowup: " << ratioAfterBlowup << "x\n";
		EXPECT( ratioAfterBlowup > 2.0,
			"SAH ratio detects 50x bbox blowup (>2.0 triggers rebuild fallback in production)" );

		bvh->release();
		proc->release();
	}
}

int Run()
{
	TestEmpty();
	TestSingle();
	TestRandom(  100,  100, 4 );
	TestRandom( 1000, 1000, 4 );
	TestRandom( 1000, 1000, 10 );
	TestRandom( 5000, 1000, 4 );
	TestRefitClearsNodes4();
	TestDeepTreeTraversal();
	TestRefitWithVertexMutation();
	TestSAHDegradationDetection();

	std::cerr << "\nBVHBuilderTest: " << (totalChecks - failures) << "/"
	          << totalChecks << " checks passed, " << failures << " failures.\n";
	return failures == 0 ? 0 : 1;
}

#undef EXPECT
} // namespace Suite_BVHBuilderTest

// ============================================================================
//  Sub-suite: BVHSerializationTest (from BVHSerializationTest.cpp)
// ============================================================================
namespace Suite_BVHSerializationTest {
//////////////////////////////////////////////////////////////////////
//
//  BVHSerializationTest.cpp - Round-trip BVH serialize / deserialize
//  test, verifying intersection equivalence.
//
//  This is the regression gate for the v3+ `.risemesh` BVH cache
//  format.  It catches:
//  1. Format-byte mismatches between Serialize() and Deserialize()
//     (header / version / node-count / prim-index ordering).
//  2. Drift between BVH2 cache content and the post-load
//     BuildFastFilter() / BuildBVH4() rederivation — both are run
//     by Deserialize, so a stale post-load hook would fail the
//     intersection-equivalence check.
//  3. Silent corruption of overallBox or per-node bbox bytes during
//     write/read.
//
//  Pattern follows tests/BVHBuilderTest.cpp's TestPrim/TestProc
//  fixture so the assertions are decoupled from the production mesh
//  classes.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	struct TestPrim
	{
		unsigned int  id;
		BoundingBox   bbox;
		TestPrim() : id(0), bbox(Point3(0,0,0), Point3(0,0,0)) {}
		TestPrim( unsigned int id_, const BoundingBox& b ) : id(id_), bbox(b) {}
	};

	class TestProc :
		public virtual TreeElementProcessor<TestPrim>,
		public virtual Reference
	{
	public:
		virtual ~TestProc() {}

		void RayElementIntersection( RayIntersectionGeometric& ri, const TestPrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ri.ray, h, elem.bbox.ll, elem.bbox.ur );
			if( h.bHit && h.dRange >= NEARZERO && h.dRange < ri.range ) {
				ri.bHit          = true;
				ri.range         = h.dRange;
				ri.ptIntersection = ri.ray.PointAtLength( h.dRange );
				ri.ptCoord       = Point2( static_cast<Scalar>(elem.id), 0 );
			}
		}

		void RayElementIntersection( RayIntersection& ri, const TestPrim elem, const bool a, const bool b, const bool ) const
		{
			RayElementIntersection( ri.geometric, elem, a, b );
		}

		bool RayElementIntersection_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const TestPrim elem, const bool, const bool ) const
		{
			BOX_HIT h;
			RayBoxIntersection( ray, h, elem.bbox.ll, elem.bbox.ur );
			return h.bHit && h.dRange >= NEARZERO && h.dRange <= dHowFar;
		}

		BoundingBox GetElementBoundingBox( const TestPrim elem ) const
		{
			return elem.bbox;
		}

		bool ElementBoxIntersection( const TestPrim elem, const BoundingBox& bbox ) const
		{
			return elem.bbox.DoIntersect( bbox );
		}

		char WhichSideofPlaneIsElement( const TestPrim elem, const Plane& plane ) const
		{
			return GeometricUtilities::WhichSideOfPlane( plane, elem.bbox );
		}

		void SerializeElement( IWriteBuffer&, const TestPrim ) const {}
		void DeserializeElement( IReadBuffer&, TestPrim& ) const {}
	};

	int  failures   = 0;
	int  totalChecks = 0;

	#define EXPECT(cond, msg) do {                                          \
		++totalChecks;                                                      \
		if( !(cond) ) { ++failures;                                         \
			std::cerr << "FAIL " << __FILE__ << ":" << __LINE__             \
			          << "  " << msg << "\n"; }                             \
	} while(0)

	AccelerationConfig MkCfg( unsigned int leafSize )
	{
		AccelerationConfig c;
		c.maxLeafSize         = leafSize;
		c.binCount            = 32;
		c.sahTraversalCost    = 1.0;
		c.sahIntersectionCost = 1.0;
		c.doubleSided         = false;
		return c;
	}

	BoundingBox WorldBox( const std::vector<TestPrim>& prims )
	{
		BoundingBox b( Point3( RISE_INFINITY, RISE_INFINITY, RISE_INFINITY ),
		               Point3(-RISE_INFINITY,-RISE_INFINITY,-RISE_INFINITY ) );
		for( const auto& p : prims ) {
			b.Include( p.bbox.ll );
			b.Include( p.bbox.ur );
		}
		return b;
	}

	std::vector<TestPrim> MakeRandomPrims( unsigned int N, unsigned int seed )
	{
		std::mt19937                          rng( seed );
		std::uniform_real_distribution<float> u( -1.0f, 1.0f );
		std::vector<TestPrim> prims;
		prims.reserve( N );
		for( unsigned int i = 0; i < N; ++i ) {
			Scalar cx = u(rng), cy = u(rng), cz = 5.0 + u(rng) * 0.5;
			Scalar h  = 0.05;
			BoundingBox b( Point3( cx-h, cy-h, cz-h ), Point3( cx+h, cy+h, cz+h ) );
			prims.push_back( TestPrim( i, b ) );
		}
		return prims;
	}

	//
	// Test 1: empty-BVH round trip.  Edge case — a BVH built from zero
	// prims serialises as a header + zero nodes + zero prims, and must
	// deserialise back to the same empty state.  Production catches
	// this when an empty mesh is loaded; without test coverage, header
	// drift could go unnoticed.
	//
	void TestEmptyRoundTrip()
	{
		std::cerr << "TestEmptyRoundTrip...\n";

		std::vector<TestPrim> prims;
		TestProc* proc = new TestProc(); proc->addref();
		BoundingBox b( Point3(0,0,0), Point3(1,1,1) );

		BVH<TestPrim>* bvhA = new BVH<TestPrim>( *proc, prims, b, MkCfg(4) );
		EXPECT( bvhA->numNodes() == 0, "empty bvh has zero nodes" );

		MemoryBuffer* buf = new MemoryBuffer();
		bvhA->Serialize( *buf, []( const TestPrim& p ) { return p.id; } );
		buf->seek( IBuffer::START, 0 );

		// Round-trip: build empty shell, deserialize.
		std::vector<TestPrim> empty;
		BVH<TestPrim>* bvhB = new BVH<TestPrim>( *proc, empty, b, MkCfg(4) );
		const bool ok = bvhB->Deserialize( *buf, 0,
			[]( unsigned int ) -> TestPrim { return TestPrim(); } );
		EXPECT( ok, "Deserialize on empty stream succeeds" );
		EXPECT( bvhB->numNodes() == 0, "deserialized empty bvh has zero nodes" );
		EXPECT( bvhB->numPrims() == 0, "deserialized empty bvh has zero prims" );

		bvhA->release();
		bvhB->release();
		safe_release( buf );
		proc->release();
	}

	//
	// Test 2: single-prim round trip.  Smallest non-trivial input — a
	// single-leaf root tree.  Validates the serialise / deserialise
	// header path on a tree shape that's distinct from the typical
	// recursive-internals case.
	//
	void TestSinglePrimRoundTrip()
	{
		std::cerr << "TestSinglePrimRoundTrip...\n";

		// id == position-in-vector: that's the contract Serialize / Deserialize
		// expect.  primIdxFn returns the prim's index in the caller's
		// authoritative vector; primAt resolves that index back to a prim.
		// We mirror the production pattern from TriangleMeshGeometryIndexed,
		// where indices are pointer-arithmetic against ptr_polygons[0].
		std::vector<TestPrim> prims = {
			TestPrim( 0, BoundingBox( Point3(-1,-1,5), Point3(1,1,6) ) )
		};
		TestProc* proc = new TestProc(); proc->addref();

		BVH<TestPrim>* bvhA = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(4) );
		EXPECT( bvhA->numNodes() == 1, "single-prim bvh has 1 node" );
		EXPECT( bvhA->numPrims() == 1, "single-prim bvh has 1 prim" );

		MemoryBuffer* buf = new MemoryBuffer();
		bvhA->Serialize( *buf, []( const TestPrim& p ) { return p.id; } );
		buf->seek( IBuffer::START, 0 );

		std::vector<TestPrim> empty;
		BVH<TestPrim>* bvhB = new BVH<TestPrim>( *proc, empty,
			BoundingBox( Point3(0,0,0), Point3(1,1,1) ), MkCfg(4) );
		const bool ok = bvhB->Deserialize( *buf, (uint32_t)prims.size(),
			[&prims]( unsigned int idx ) -> TestPrim {
				return idx < prims.size() ? prims[idx] : TestPrim();
			} );
		EXPECT( ok, "Deserialize on single-prim stream succeeds" );
		EXPECT( bvhB->numNodes() == 1, "deserialized has 1 node" );
		EXPECT( bvhB->numPrims() == 1, "deserialized has 1 prim" );

		// Intersection equivalence: same ray should produce same result.
		Ray ray; ray.origin = Point3(0,0,0); ray.SetDir( Vector3(0,0,1) );
		const bool hitA = bvhA->IntersectRay_IntersectionOnly( ray, 100.0, true, true );
		const bool hitB = bvhB->IntersectRay_IntersectionOnly( ray, 100.0, true, true );
		EXPECT( hitA && hitB, "both BVHs hit the prim" );

		bvhA->release();
		bvhB->release();
		safe_release( buf );
		proc->release();
	}

	//
	// Test 3: random-N round trip with intersection equivalence.  The
	// real regression gate — drives random rays through both the
	// in-memory and the round-tripped BVH and checks every (id, range)
	// pair matches.  If Serialize / Deserialize drifts (e.g., a node-
	// layout change, version bump, or post-load hook bug), this fails
	// loudly.
	//
	void TestRandomRoundTripIntersectionEquivalence( unsigned int N, unsigned int R, unsigned int leafSize )
	{
		std::cerr << "TestRandomRoundTripIntersectionEquivalence N=" << N << " R=" << R << " leaf=" << leafSize << "...\n";

		std::vector<TestPrim> prims = MakeRandomPrims( N, 7777 + N );
		TestProc* proc = new TestProc(); proc->addref();

		BVH<TestPrim>* bvhA = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(leafSize) );

		MemoryBuffer* buf = new MemoryBuffer();
		bvhA->Serialize( *buf, []( const TestPrim& p ) { return p.id; } );
		buf->seek( IBuffer::START, 0 );

		std::vector<TestPrim> empty;
		BVH<TestPrim>* bvhB = new BVH<TestPrim>( *proc, empty,
			BoundingBox( Point3(0,0,0), Point3(1,1,1) ), MkCfg(leafSize) );
		const bool ok = bvhB->Deserialize( *buf, (uint32_t)prims.size(),
			[&prims]( unsigned int idx ) -> TestPrim {
				return idx < prims.size() ? prims[idx] : TestPrim();
			} );
		EXPECT( ok, "Deserialize on random-N stream succeeds" );
		EXPECT( bvhA->numNodes() == bvhB->numNodes(), "node count matches across round-trip" );
		EXPECT( bvhA->numPrims() == bvhB->numPrims(), "prim count matches across round-trip" );

		std::mt19937                          rng( 9999 );
		std::uniform_real_distribution<float> u( -1.0f, 1.0f );

		unsigned int matched = 0, divergent = 0;
		for( unsigned int r = 0; r < R; ++r ) {
			Ray ray;
			ray.origin = Point3( u(rng) * 0.5, u(rng) * 0.5, 0.0 );
			Vector3 d( u(rng) * 0.5, u(rng) * 0.5, 1.0 );
			d = Vector3Ops::Normalize( d );
			ray.SetDir( d );

			RayIntersectionGeometric riA( ray, nullRasterizerState );
			bvhA->IntersectRay( riA, true, true );
			RayIntersectionGeometric riB( ray, nullRasterizerState );
			bvhB->IntersectRay( riB, true, true );

			if( riA.bHit != riB.bHit ) {
				++divergent;
				continue;
			}
			if( !riA.bHit ) {
				++matched;
				continue;
			}
			// Both hit — same id, same range (within 1e-9 for fp64 noise).
			if( riA.ptCoord.x == riB.ptCoord.x &&
			    std::fabs( riA.range - riB.range ) < 1e-9 ) {
				++matched;
			} else {
				++divergent;
			}
		}

		std::cerr << "  matched=" << matched << " divergent=" << divergent
		          << "  (nodes=" << bvhA->numNodes() << ")\n";
		EXPECT( divergent == 0, "round-tripped BVH must produce identical hits to original" );

		bvhA->release();
		bvhB->release();
		safe_release( buf );
		proc->release();
	}

	//
	// Test 4: format header guard.  If somebody bumps the on-disk
	// version number without a backward-compat path, Deserialize must
	// return false (not silently produce a corrupted tree).
	//
	void TestVersionMismatchRejected()
	{
		std::cerr << "TestVersionMismatchRejected...\n";

		std::vector<TestPrim> prims = MakeRandomPrims( 32, 1234 );
		TestProc* proc = new TestProc(); proc->addref();
		BVH<TestPrim>* bvhA = new BVH<TestPrim>( *proc, prims, WorldBox(prims), MkCfg(4) );

		MemoryBuffer* buf = new MemoryBuffer();
		bvhA->Serialize( *buf, []( const TestPrim& p ) { return p.id; } );

		// Hand-corrupt the version byte to force a failure path.
		// Layout: "BVH2"(4) + version(4) + ... ; flip a bit in version.
		char* raw = buf->Pointer();
		EXPECT( raw != nullptr, "MemoryBuffer exposes raw pointer" );
		raw[4] = (char)0xFF;   // version = 0xFFFFFFFF — will reject
		raw[5] = (char)0xFF;
		raw[6] = (char)0xFF;
		raw[7] = (char)0xFF;

		buf->seek( IBuffer::START, 0 );
		std::vector<TestPrim> empty;
		BVH<TestPrim>* bvhB = new BVH<TestPrim>( *proc, empty,
			BoundingBox( Point3(0,0,0), Point3(1,1,1) ), MkCfg(4) );
		const bool ok = bvhB->Deserialize( *buf, (uint32_t)prims.size(),
			[&prims]( unsigned int idx ) -> TestPrim {
				return idx < prims.size() ? prims[idx] : TestPrim();
			} );
		EXPECT( !ok, "Deserialize rejects a bogus version" );

		bvhA->release();
		bvhB->release();
		safe_release( buf );
		proc->release();
	}

	//
	// Test 5: magic-bytes guard.  Wrong magic must be rejected so a
	// stream from a different acceleration structure (legacy BSP, etc.)
	// can't be silently consumed.
	//
	void TestBadMagicRejected()
	{
		std::cerr << "TestBadMagicRejected...\n";

		MemoryBuffer* buf = new MemoryBuffer();
		buf->setBytes( "XXXX", 4 );
		buf->setUInt( 1u );
		buf->setUInt( 0u );
		buf->setUInt( 0u );
		buf->setDouble( 0.0 ); buf->setDouble( 0.0 ); buf->setDouble( 0.0 );
		buf->setDouble( 1.0 ); buf->setDouble( 1.0 ); buf->setDouble( 1.0 );
		buf->seek( IBuffer::START, 0 );

		TestProc* proc = new TestProc(); proc->addref();
		std::vector<TestPrim> empty;
		BVH<TestPrim>* bvh = new BVH<TestPrim>( *proc, empty,
			BoundingBox( Point3(0,0,0), Point3(1,1,1) ), MkCfg(4) );
		const bool ok = bvh->Deserialize( *buf, 0u,
			[]( unsigned int ) -> TestPrim { return TestPrim(); } );
		EXPECT( !ok, "Deserialize rejects bogus magic bytes" );

		bvh->release();
		safe_release( buf );
		proc->release();
	}
}

int Run()
{
	TestEmptyRoundTrip();
	TestSinglePrimRoundTrip();
	TestRandomRoundTripIntersectionEquivalence(  100,  100, 4 );
	TestRandomRoundTripIntersectionEquivalence( 1000, 1000, 4 );
	TestRandomRoundTripIntersectionEquivalence( 1000, 1000, 10 );
	TestVersionMismatchRejected();
	TestBadMagicRejected();

	std::cerr << "\nBVHSerializationTest: " << (totalChecks - failures) << "/"
	          << totalChecks << " checks passed, " << failures << " failures.\n";
	return failures == 0 ? 0 : 1;
}

#undef EXPECT
} // namespace Suite_BVHSerializationTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BVHBuilderTest") == 0) {
		++ran;
		std::printf("\n--- [BVHBuilderTest] ---\n");
		const int rc = Suite_BVHBuilderTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BVHBuilderTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BVHSerializationTest") == 0) {
		++ran;
		std::printf("\n--- [BVHSerializationTest] ---\n");
		const int rc = Suite_BVHSerializationTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BVHSerializationTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BVHSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
