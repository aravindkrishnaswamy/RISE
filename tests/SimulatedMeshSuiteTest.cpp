//////////////////////////////////////////////////////////////////////
//
//  SimulatedMeshSuiteTest.cpp
//  Consolidated simulated mesh geometry, motion blur, changing topology, and transform tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Geometry/SimulatedMeshGeometry.h"
#include "../src/Library/Geometry/TriangleMeshGeometryIndexed.h"
#include "../src/Library/Simulation/SimulatedMeshSource.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Animation/Animator.h"
#include "../src/Library/Animation/TimeIndexedView.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/ILog.h"
#include "../src/Library/Utilities/Reference.h"
#include "TestTempDir.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include "../src/Library/Interfaces/IJob.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Rendering/TimeIndexedMotionBlur.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include <cstdarg>
#include <cstdlib>
#include <iostream>
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/Utilities/ThreadPool.h"
#include <functional>
#include <thread>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../src/Library/Job.h"

// ============================================================================
//  Sub-suite: SimulatedMeshGeometryTest (from SimulatedMeshGeometryTest.cpp)
// ============================================================================
namespace Suite_SimulatedMeshGeometryTest {
//////////////////////////////////////////////////////////////////////
//
//  SimulatedMeshGeometryTest.cpp - Simulation M3b: simulated_mesh_geometry
//    (Geometry/SimulatedMeshGeometry.h, Simulation/SimulatedMeshSource.h).
//
//    Every check writes its own small mesh.v1 cache (no solver):
//      A  bind frame and an installed frame intersect exactly like a static
//         indexed mesh built from the same frame (hits and distances bit-equal)
//      B  shutter keys: positions = frame + velocity x dt; at the open and
//         close sample times the blurred mesh hits like a static mesh at that
//         key; the sample time comes from the thread's time-indexed pose or the
//         shared animator
//      C  velocities absent: keys from the adjacent frames
//      D  time map: offset / scale, hold, loop, error
//      E  missing frame of a partial cache: preview hold / hide (with a
//         warning), predictive fails closed; predictive admission
//      F  corrupt payload, decode budget: the frame fails and the previously
//         installed frame stays (a changed topology installs by a rebuild, M7)
//      G  render freeze and rollback
//      H  the chunk through a Job: load, predictive refusal, and a prepared
//         animation render installing the frame for its time
//
//    Usage: SimulatedMeshGeometryTest [--bench]
//      --bench (not a gate) times UpdateVertices against the lean install at
//      2.6k / 10k / 100k vertices and the full per-frame install.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;
namespace fs = std::filesystem;


namespace
{
	int failures = 0, passes = 0;
	void Check( const bool ok, const std::string& what, const std::string& detail = std::string() )
	{
		if( ok ) { ++passes; return; }
		++failures;
		std::printf( "  FAIL: %s%s%s\n", what.c_str(), detail.empty() ? "" : " -- ", detail.c_str() );
	}

	constexpr std::size_t kBudget = 64u * 1024 * 1024;

	std::uint32_t Bits( const double v ) { const float f = float( v ); std::uint32_t b; std::memcpy( &b, &f, 4 ); return b; }
	double Value( const std::uint32_t b ) { float f; std::memcpy( &f, &b, 4 ); return double( f ); }

	//! A sheet of nx x ny vertices.  Frame k sits at simulation time start + k*dt.
	struct Fixture
	{
		int nx = 12, ny = 9;
		double start = 0.0, dt = 0.25;
		int count = 6;
		bool velocities = true, normals = true;
		bool linear = false;	//!< positions exactly linear in time (no wobble)
		std::vector<std::uint32_t> Indices() const
		{
			std::vector<std::uint32_t> idx;
			for( int j = 0; j + 1 < ny; ++j ) for( int i = 0; i + 1 < nx; ++i ) {
				const std::uint32_t a = j * nx + i, b = a + 1, c = a + nx, d = c + 1;
				idx.insert( idx.end(), { a, b, c, b, d, c } );
			}
			return idx;
		}
		void Rest( const int i, const int j, double& x, double& y ) const
		{
			x = -1.0 + 2.0 * i / ( nx - 1 );
			y = -0.75 + 1.5 * j / ( ny - 1 );
		}
		void Velocity( const int i, const int j, double v[3] ) const
		{
			double x, y; Rest( i, j, x, y );
			v[0] = 0.4 + 0.2 * y; v[1] = -0.3 * x; v[2] = 0.5 * std::sin( x );
		}
		MeshFrame Frame( const int k ) const
		{
			MeshFrame f;
			const double s = start + k * dt;
			for( int j = 0; j < ny; ++j ) for( int i = 0; i < nx; ++i ) {
				double x, y, v[3]; Rest( i, j, x, y ); Velocity( i, j, v );
				const double wobble = linear ? 0.0 : 0.05 * std::sin( k + 3.0 * x );
				f.positions.push_back( Bits( x + v[0] * s ) );
				f.positions.push_back( Bits( y + v[1] * s ) );
				f.positions.push_back( Bits( 0.2 + v[2] * s + wobble ) );
				if( velocities ) for( int c = 0; c < 3; ++c ) f.velocities.push_back( Bits( v[c] ) );
			}
			f.indices = Indices();
			if( velocities ) f.velocityUnits = "m/s";
			if( normals ) {
				// Area-weighted vertex normals of the float positions.
				std::vector<double> n( f.positions.size(), 0.0 );
				for( std::size_t t = 0; t < f.indices.size(); t += 3 ) {
					const std::uint32_t a = f.indices[t], b = f.indices[t+1], c = f.indices[t+2];
					double e1[3], e2[3];
					for( int q = 0; q < 3; ++q ) {
						e1[q] = Value( f.positions[3*b+q] ) - Value( f.positions[3*a+q] );
						e2[q] = Value( f.positions[3*c+q] ) - Value( f.positions[3*a+q] );
					}
					const double cr[3] = { e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0] };
					for( const std::uint32_t vtx : { a, b, c } ) for( int q = 0; q < 3; ++q ) n[3*vtx+q] += cr[q];
				}
				for( std::size_t vtx = 0; vtx < n.size() / 3; ++vtx ) {
					const double m = std::sqrt( n[3*vtx]*n[3*vtx] + n[3*vtx+1]*n[3*vtx+1] + n[3*vtx+2]*n[3*vtx+2] );
					for( int q = 0; q < 3; ++q ) f.normals.push_back( Bits( n[3*vtx+q] / m ) );
				}
			}
			return f;
		}
	};

	std::string Hex64( const unsigned salt ) { char b[65]; for( int i = 0; i < 64; ++i ) b[i] = "0123456789abcdef"[( salt * 7 + i * 13 ) & 15]; b[64] = 0; return b; }

	CacheDescription Describe( const Fixture& fx, const unsigned salt, const std::string& fidelity = "preview", const bool hold = true )
	{
		CacheDescription d;
		d.key = Hex64( salt ); d.epoch = Hex64( salt + 1000 );
		d.producer = "m3b-fixture"; d.producerVersion = "1";
		d.firstIndex = 0; d.count = fx.count; d.startTime = fx.start; d.interval = fx.dt; d.hold = hold;
		d.outputs = { { "surface", "mesh.v1", { { "position", "m", "f32x3" }, { "velocity", "m/s", "f32x3" } } } };
		d.fidelity = fidelity;
		if( fidelity == "predictive" ) d.evidence = { Hex64( salt + 77 ) };
		return d;
	}

	//! Writes frames [0, written) of the fixture; seals when all are written.
	bool WriteCache( const fs::path& root, const Fixture& fx, const unsigned salt, const int written,
		const std::string& fidelity = "preview", const bool hold = true,
		const std::vector<std::pair<int, MeshFrame>>& overrides = {} )
	{
		std::error_code ec;
		fs::remove_all( root, ec );
		fs::create_directories( root.parent_path(), ec );
		CacheWriter writer;
		std::string error;
		if( !writer.Begin( root, Describe( fx, salt, fidelity, hold ), "", false, kBudget, error ) ) {
			std::printf( "  cache Begin: %s\n", error.c_str() );
			return false;
		}
		for( int k = 0; k < written; ++k ) {
			MeshFrame frame = fx.Frame( k );
			for( const auto& o : overrides ) if( o.first == k ) frame = o.second;
			Bytes bytes;
			if( !EncodeMesh( frame, kBudget, bytes, error ) ||
				!writer.Append( k, "surface", fx.start + k * fx.dt, bytes, error ) ) {
				std::printf( "  cache Append %d: %s\n", k, error.c_str() );
				return false;
			}
		}
		if( written == fx.count && !writer.Seal( error ) ) { std::printf( "  cache Seal: %s\n", error.c_str() ); return false; }
		return true;
	}

	TriangleMeshGeometryIndexed* Static( const std::vector<double>& p, const std::vector<double>& n,
		const std::vector<std::uint32_t>& idx, const bool doubleSided, const bool faceNormals )
	{
		TriangleMeshGeometryIndexed* g = new TriangleMeshGeometryIndexed( doubleSided, faceNormals );
		g->BeginIndexedTriangles();
		for( std::size_t v = 0; v < p.size() / 3; ++v ) g->AddVertex( Vertex( p[3*v], p[3*v+1], p[3*v+2] ) );
		if( !faceNormals ) for( std::size_t v = 0; v < n.size() / 3; ++v ) g->AddNormal( Normal( n[3*v], n[3*v+1], n[3*v+2] ) );
		for( std::size_t t = 0; t < idx.size(); t += 3 ) {
			IndexedTriangle tri;
			for( int k = 0; k < 3; ++k ) { tri.iVertices[k] = idx[t+k]; tri.iNormals[k] = idx[t+k]; tri.iCoords[k] = 0; }
			g->AddIndexedTriangle( tri );
		}
		g->DoneIndexedTriangles();
		return g;
	}

	std::vector<double> Doubles( const std::vector<std::uint32_t>& b ) { std::vector<double> d; for( auto x : b ) d.push_back( Value( x ) ); return d; }

	std::vector<Ray> Rays()
	{
		std::vector<Ray> rays;
		for( int j = 0; j < 48; ++j ) for( int i = 0; i < 48; ++i ) {
			const Point3 o( -1.6 + 3.2 * ( i + 0.37 ) / 48, -1.3 + 2.6 * ( j + 0.61 ) / 48, 3.0 );
			const Vector3 d( 0.03 * std::sin( 0.7 * i ), 0.02 * std::cos( 0.3 * j ), -1.0 );
			rays.push_back( Ray( o, Vector3Ops::Normalize( d ) ) );
		}
		return rays;
	}

	struct Compare { int rays = 0, hitsA = 0, hitMismatch = 0, rangeNotEqual = 0, normalNotEqual = 0, shadowMismatch = 0; double maxRange = 0, maxNormal = 0; };

	Compare CompareHits( const IGeometry& a, const IGeometry& b )
	{
		Compare c;
		for( const Ray& ray : Rays() ) {
			RayIntersectionGeometric ra( ray, nullRasterizerState ), rb( ray, nullRasterizerState );
			a.IntersectRay( ra, true, true, false );
			b.IntersectRay( rb, true, true, false );
			++c.rays;
			if( ra.bHit ) ++c.hitsA;
			if( ra.bHit != rb.bHit ) { ++c.hitMismatch; continue; }
			if( a.IntersectRay_IntersectionOnly( ray, 100.0, true, true ) != b.IntersectRay_IntersectionOnly( ray, 100.0, true, true ) ) ++c.shadowMismatch;
			if( !ra.bHit ) continue;
			if( std::memcmp( &ra.range, &rb.range, sizeof( Scalar ) ) != 0 ) ++c.rangeNotEqual;
			c.maxRange = std::max( c.maxRange, std::fabs( ra.range - rb.range ) );
			const Vector3 na = Vector3Ops::Normalize( ra.vNormal ), nb = Vector3Ops::Normalize( rb.vNormal );
			const double dn = Vector3Ops::Magnitude( na - nb );
			if( dn != 0.0 ) ++c.normalNotEqual;
			c.maxNormal = std::max( c.maxNormal, dn );
		}
		return c;
	}

	std::string Describe( const Compare& c )
	{
		char b[256];
		std::snprintf( b, sizeof( b ), "%d rays, %d hits, %d hit mismatches, %d any-hit mismatches, %d ranges not bit-equal (max %.3g), %d normals differ (max %.3g)",
			c.rays, c.hitsA, c.hitMismatch, c.shadowMismatch, c.rangeNotEqual, c.maxRange, c.normalNotEqual, c.maxNormal );
		return b;
	}

	SimulatedMeshGeometry* Bind( const fs::path& root, SimulatedMeshGeometry::Options o, std::string& error )
	{
		o.doubleSided = true;
		return SimulatedMeshGeometry::Create( root.string(), o, error );
	}

	struct SampleTimeScope
	{
		TimeIndexed::SampleTime previous;
		explicit SampleTimeScope( const double t ) : previous( TimeIndexed::tlsSampleTime ) { TimeIndexed::tlsSampleTime = { t, true }; }
		~SampleTimeScope() { TimeIndexed::tlsSampleTime = previous; }
	};

	//////////////////////////////////////////////////////////////////
	void TestStaticEquality( const fs::path& scratch )
	{
		std::printf( "A: non-blurred simulated mesh == static indexed mesh\n" );
		Fixture fx;
		const fs::path root = scratch / "a";
		Check( WriteCache( root, fx, 1, fx.count ), "A write cache" );
		std::string error;
		SimulatedMeshGeometry::Options o;
		SimulatedMeshGeometry* g = Bind( root, o, error );
		Check( g != nullptr, "A bind", error );
		if( !g ) return;
		const MeshFrame f0 = fx.Frame( 0 );
		TriangleMeshGeometryIndexed* s0 = Static( Doubles( f0.positions ), Doubles( f0.normals ), f0.indices, true, false );
		Compare c = CompareHits( *g, *s0 );
		std::printf( "  bind frame: %s\n", Describe( c ).c_str() );
		Check( c.hitsA > 500 && c.hitMismatch == 0 && c.shadowMismatch == 0 && c.rangeNotEqual == 0 && c.normalNotEqual == 0,
			"A bind frame bit-equal to a static mesh", Describe( c ) );
		s0->release();

		// Install frame 3 at its own time (no exposure): a refit, not a rebuild.
		const double t3 = fx.start + 3 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t3, t3, t3 }, error, nullptr ), "A install frame 3", error );
		Check( g->InstalledFrame() == 3 && !g->BlurActive() && !g->Hidden(), "A frame 3 installed without blur" );
		const MeshFrame f3 = fx.Frame( 3 );
		TriangleMeshGeometryIndexed* s3 = Static( Doubles( f3.positions ), Doubles( f3.normals ), f3.indices, true, false );
		c = CompareHits( *g, *s3 );
		std::printf( "  frame 3 (refit BVH vs fresh build): %s\n", Describe( c ).c_str() );
		Check( c.hitsA > 500 && c.hitMismatch == 0 && c.shadowMismatch == 0 && c.rangeNotEqual == 0,
			"A installed frame: same hits and bit-equal distances as a static mesh", Describe( c ) );
		// Normals: equal except where a ray meets an edge two triangles share at
		// the same distance -- then the traversal order (refit tree vs fresh
		// tree) picks the triangle, and the barycentric normal of each differs
		// in the last bits.
		Check( c.maxNormal < 1e-12, "A installed frame: normals agree (ties aside, bit-equal)", Describe( c ) );
		const Scalar areaG = g->GetArea(), areaS = s3->GetArea();
		Check( areaG == areaS, "A lean install recomputes the same area as a full build" );
		s3->release();

		// Same time again: a no-op (no second install).
		const unsigned long long installs = g->InstallCount();
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t3, t3, t3 }, error, nullptr ) && g->InstallCount() == installs,
			"A re-preparing the installed frame is a no-op" );

		// motion_blur off between frames: the nearest frame, no extrapolation.
		SimulatedMeshGeometry::Options off; off.motionBlur = false;
		SimulatedMeshGeometry* h = Bind( root, off, error );
		const double between = t3 + 0.3 * fx.dt;
		Check( h && h->PrepareAssetForRender( RenderTimeSupport{ between, between - 0.1, between + 0.1 }, error, nullptr ) &&
			h->InstalledFrame() == 3 && !h->BlurActive(), "A motion_blur off: nearest frame, no keys", error );
		if( h ) {
			TriangleMeshGeometryIndexed* s3b = Static( Doubles( f3.positions ), Doubles( f3.normals ), f3.indices, true, false );
			c = CompareHits( *h, *s3b );
			Check( c.hitMismatch == 0 && c.rangeNotEqual == 0, "A motion_blur off renders the frame as a static mesh", Describe( c ) );
			s3b->release();
			h->release();
		}
		g->release();
	}

	//////////////////////////////////////////////////////////////////
	void TestKeys( const fs::path& scratch, const bool withVelocities )
	{
		std::printf( "%s: shutter keys %s\n", withVelocities ? "B" : "C", withVelocities ? "from the frame velocities" : "from the adjacent frames" );
		Fixture fx;
		fx.velocities = withVelocities;
		fx.linear = !withVelocities;	// adjacent frames reproduce the velocity only for linear motion
		const fs::path root = scratch / ( withVelocities ? "b" : "c" );
		Check( WriteCache( root, fx, withVelocities ? 2 : 3, fx.count ), "B/C write cache" );
		std::string error;
		SimulatedMeshGeometry* g = Bind( root, SimulatedMeshGeometry::Options(), error );
		Check( g != nullptr, "B/C bind", error );
		if( !g ) return;
		// Dyadic times (frame 2 at 0.5, shutter 0.375..0.625) keep the key
		// offsets exact, so the reference poses below are the source's own.
		const double t2 = fx.start + 2 * fx.dt, E = 0.25;
		const RenderTimeSupport support{ t2, t2 - 0.5 * E, t2 + 0.5 * E };
		Check( g->PrepareAssetForRender( support, error, nullptr ), "B/C install with shutter", error );
		Check( g->BlurActive() && g->InstalledFrame() == 2, "B/C shutter keys installed" );

		const MeshFrame f2 = fx.Frame( 2 );
		const std::vector<double> p = Doubles( f2.positions );
		std::vector<double> v( p.size() );
		for( int j = 0, q = 0; j < fx.ny; ++j ) for( int i = 0; i < fx.nx; ++i, ++q ) {
			double vel[3]; fx.Velocity( i, j, vel );
			for( int c = 0; c < 3; ++c ) v[3*q+c] = withVelocities ? Value( Bits( vel[c] ) ) : vel[c];
		}
		const std::vector<std::uint32_t> idx = f2.indices;
		const double tol = withVelocities ? 1e-12 : 1e-5;
		for( const double fraction : { 0.0, 0.5, 1.0 } ) {
			std::vector<double> key( p.size() );
			const double offset = ( fraction - 0.5 ) * E;
			for( std::size_t i = 0; i < p.size(); ++i ) key[i] = p[i] + v[i] * offset;
			// Face normals for the reference: the key normals are interpolated, so
			// compare positions (hits / distances) only.
			TriangleMeshGeometryIndexed* s = Static( key, {}, idx, true, true );
			SampleTimeScope scope( support.open + fraction * ( support.close - support.open ) );
			Check( std::fabs( g->ShutterFraction() - fraction ) < 1e-12, "B/C the thread's time-indexed sample time drives the fraction" );
			const Compare c = CompareHits( *g, *s );
			std::printf( "  fraction %.1f vs static mesh at the key: %s\n", fraction, Describe( c ).c_str() );
			Check( c.hitsA > 500 && c.hitMismatch <= 2 && c.maxRange < tol,
				"B/C blurred mesh at the sample time hits like a static mesh at that pose", Describe( c ) );
			// Informational: at a shutter end the interpolation weights are exactly
			// 0 and 1; distances are bit-equal unless the library (fast-math) and
			// this test round P + V*dt differently.
			if( withVelocities && fraction != 0.5 )
				std::printf( "    shutter end: %d of %d distances bit-equal to the reference\n", c.hitsA - c.rangeNotEqual, c.hitsA );
			s->release();
		}
		// Outside a time-indexed pass: the shared pose time (the animator's).
		Animator* animator = new Animator();
		g->SetSampleClock( animator );
		animator->EvaluateAtTime( support.open + 0.25 * E );
		Check( std::fabs( g->ShutterFraction() - 0.25 ) < 1e-12, "B/C the shared scene's pose time drives the fraction" );
		{
			SampleTimeScope scope( support.close );
			Check( g->ShutterFraction() == 1.0, "B/C a time-indexed pose overrides the shared time on its thread" );
		}
		animator->EvaluateAtTime( support.close + 5.0 );
		Check( g->ShutterFraction() == 1.0, "B/C times past the shutter clamp" );
		g->SetSampleClock( nullptr );
		Check( g->ShutterFraction() == 0.5, "B/C no clock: the nominal time" );
		animator->release();

		// Zero exposure: the keys collapse and the mesh is a static mesh at the
		// nominal time -- here between frames, extrapolated by the velocity.
		const double tm = t2 + 0.1 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ tm, tm, tm }, error, nullptr ) && !g->BlurActive() && g->InstalledFrame() == 2,
			"B/C zero exposure installs no keys", error );
		std::vector<double> at( p.size() );
		for( std::size_t i = 0; i < p.size(); ++i ) at[i] = p[i] + v[i] * ( tm - t2 );
		TriangleMeshGeometryIndexed* s = Static( at, {}, idx, true, true );
		const Compare c = CompareHits( *g, *s );
		Check( c.hitMismatch <= 2 && c.maxRange < tol, "B/C zero exposure between frames = frame + velocity x dt", Describe( c ) );
		s->release();
		g->release();
	}

	//////////////////////////////////////////////////////////////////
	void TestTimeMap( const fs::path& scratch )
	{
		std::printf( "D: time map\n" );
		Fixture fx;	// frames at 0, 0.25, ..., 1.25; support [0, 1.5)
		const fs::path root = scratch / "d";
		Check( WriteCache( root, fx, 4, fx.count, "preview", true ), "D write cache" );
		std::string error;
		auto map = [&]( MeshEndPolicy end, double offset, double scale, double t, double delta, std::int64_t& k, double& d, bool& held ) {
			MeshSourceOptions o; o.end = end; o.timeOffset = offset; o.timeScale = scale;
			std::unique_ptr<MeshCacheSource> s;
			if( !MeshCacheSource::Open( root, o, s, error ) ) return false;
			return s->MapTime( t, delta, k, d, held, error );
		};
		std::int64_t k = -1; double d = 0; bool held = false;
		Check( map( MeshEndPolicy::Cache, 0, 1, 0.5, 0, k, d, held ) && k == 2 && d == 0.0 && !held, "D frame time maps to its frame" );
		Check( map( MeshEndPolicy::Cache, 0, 1, 0.6, 0, k, d, held ) && k == 2 && std::fabs( d - 0.1 ) < 1e-15, "D nearest frame below the midpoint" );
		Check( map( MeshEndPolicy::Cache, 0, 1, 0.65, 0, k, d, held ) && k == 3 && std::fabs( d + 0.1 ) < 1e-15, "D nearest frame above the midpoint" );
		Check( map( MeshEndPolicy::Cache, 0, 1, 0.5, -0.2, k, d, held ) && k == 2 && std::fabs( d + 0.2 ) < 1e-15, "D a shutter key keeps the nominal's frame" );
		Check( map( MeshEndPolicy::Cache, 1.0, 2.0, 1.25, 0, k, d, held ) && k == 2, "D offset and scale: (t - offset) x scale" );
		Check( map( MeshEndPolicy::Cache, 0, 1, 7.0, 0, k, d, held ) && k == 5 && held && d == 0.0, "D the cache's hold clamps past the end" );
		Check( map( MeshEndPolicy::Hold, 0, 1, 7.0, -0.1, k, d, held ) && k == 5 && d == 0.0, "D a held frame does not move over the shutter" );
		Check( !map( MeshEndPolicy::Error, 0, 1, 1.6, 0, k, d, held ), "D error policy refuses a time outside the support" );
		Check( map( MeshEndPolicy::Error, 0, 1, 0.01, -0.05, k, d, held ) && k == 0 && d == 0.0,
			"D error policy clamps a shutter key leaving the support (the first frame renders)" );
		Check( map( MeshEndPolicy::Loop, 0, 1, 1.5 + 0.5, 0, k, d, held ) && k == 2 && std::fabs( d ) < 1e-12, "D loop repeats with period count x interval" );
		Check( map( MeshEndPolicy::Loop, 0, 1, 1.5 - 0.05, 0.1, k, d, held ) && k == 0 && std::fabs( d - 0.05 ) < 1e-12, "D loop wraps to frame 0 at the period" );
		std::unique_ptr<MeshCacheSource> s;
		MeshSourceOptions zero; zero.timeScale = 0;
		Check( !MeshCacheSource::Open( root, zero, s, error ), "D a zero time scale is refused" );
		MeshSourceOptions noOutput; noOutput.output = "nope";
		Check( !MeshCacheSource::Open( root, noOutput, s, error ), "D an absent output is refused", error );
	}

	//////////////////////////////////////////////////////////////////
	void TestMissingAndPredictive( const fs::path& scratch )
	{
		std::printf( "E: missing frames, predictive\n" );
		Fixture fx;
		const fs::path partial = scratch / "e_partial";
		Check( WriteCache( partial, fx, 5, 3 ), "E write partial cache (3 of 6 frames)" );
		std::string error;
		SimulatedMeshGeometry::Options hold;
		SimulatedMeshGeometry* g = Bind( partial, hold, error );
		Check( g != nullptr, "E preview binds a partial cache", error );
		if( g ) {
			const double t1 = fx.start + fx.dt, t4 = fx.start + 4 * fx.dt;
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ) && g->InstalledFrame() == 1, "E frame 1 installs", error );
			const MeshFrame f1 = fx.Frame( 1 );
			TriangleMeshGeometryIndexed* s1 = Static( Doubles( f1.positions ), Doubles( f1.normals ), f1.indices, true, false );
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t4, t4, t4 }, error, nullptr ), "E missing frame, preview hold: prepare succeeds", error );
			Compare c = CompareHits( *g, *s1 );
			Check( g->InstalledFrame() == 1 && !g->Hidden() && c.hitMismatch == 0 && c.rangeNotEqual == 0,
				"E hold keeps the previously installed frame", Describe( c ) );
			// Holding a frame that had shutter keys drops them: they belong to
			// the earlier frame's shutter, and the held pose is its nominal one.
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1 - 0.05, t1 + 0.05 }, error, nullptr ) && g->BlurActive(), "E frame 1 with keys" );
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t4, t4 - 0.05, t4 + 0.05 }, error, nullptr ) && !g->BlurActive() && g->InstalledFrame() == 1,
				"E a held frame installs no shutter keys" );
			c = CompareHits( *g, *s1 );
			Check( c.hitMismatch == 0 && c.rangeNotEqual == 0, "E the held pose is the frame's nominal pose", Describe( c ) );
			s1->release();
			g->release();
		}
		SimulatedMeshGeometry::Options hide; hide.source.missing = MeshMissingPolicy::Hide;
		g = Bind( partial, hide, error );
		if( g ) {
			const double t2 = fx.start + 2 * fx.dt, t5 = fx.start + 5 * fx.dt;
			std::function<void()> undo;
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t5, t5, t5 }, error, &undo ) && g->Hidden(), "E hide policy hides the surface", error );
			const Ray down( Point3( 0, 0, 3 ), Vector3( 0, 0, -1 ) );
			RayIntersectionGeometric ri( down, nullRasterizerState );
			g->IntersectRay( ri, true, true, false );
			Check( !ri.bHit && !g->IntersectRay_IntersectionOnly( down, 100, true, true ), "E a hidden surface has no hits" );
			if( undo ) undo();
			Check( !g->Hidden(), "E rolling back the hide shows the surface again" );
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t5, t5, t5 }, error, nullptr ) && g->Hidden(), "E hidden again" );
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t2, t2, t2 }, error, nullptr ) && !g->Hidden() && g->InstalledFrame() == 2,
				"E a baked frame shows the surface again", error );
			g->release();
		}
		// Predictive: refuses the partial cache, a complete preview-labelled
		// cache, and a missing frame; admits a complete predictive cache.
		SimulatedMeshGeometry::Options predictive; predictive.source.predictive = true;
		Check( Bind( partial, predictive, error ) == nullptr, "E predictive refuses a partial cache", error );
		const fs::path previewComplete = scratch / "e_preview";
		Check( WriteCache( previewComplete, fx, 6, fx.count ), "E write complete preview cache" );
		Check( Bind( previewComplete, predictive, error ) == nullptr, "E predictive refuses a preview-labelled cache", error );
		const fs::path qualified = scratch / "e_predictive";
		Check( WriteCache( qualified, fx, 7, fx.count, "predictive" ), "E write predictive cache" );
		g = Bind( qualified, predictive, error );
		Check( g != nullptr, "E predictive admits a complete predictive cache", error );
		if( g ) {
			const double t1 = fx.start + fx.dt, t3 = fx.start + 3 * fx.dt;
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ), "E predictive installs", error );
			// Corrupt a frame after the predictive admission: that frame fails
			// closed and the installed frame stays.
			CacheSnapshot snap;
			Check( CacheSnapshot::Open( qualified, kBudget, snap, error ), "E reopen predictive cache" );
			for( const CacheEntry& e : snap.Entries() ) if( e.index == 3 ) {
				std::fstream f( ( qualified / ( e.digest + ".frame" ) ).string(), std::ios::in | std::ios::out | std::ios::binary );
				f.seekp( 100 ); const char x = 0x55; f.write( &x, 1 );
			}
			error.clear();
			Check( !g->PrepareAssetForRender( RenderTimeSupport{ t3, t3, t3 }, error, nullptr ) && g->InstalledFrame() == 1,
				"E predictive: a corrupted frame fails closed, the previous frame stays", error );
			std::printf( "  (refusal: %s)\n", error.c_str() );
			g->release();
		}
	}

	//////////////////////////////////////////////////////////////////
	void TestFailures( const fs::path& scratch )
	{
		std::printf( "F: corrupt, budget, topology\n" );
		Fixture fx;
		// Frame 4 carries a different topology; frame 3 has no normals and no
		// velocities (a smaller payload, for the budget check).
		Fixture other = fx; other.nx = 11;
		MeshFrame lean = fx.Frame( 0 ); lean.normals.clear(); lean.velocities.clear(); lean.velocityUnits.clear();
		const fs::path root = scratch / "f";
		Check( WriteCache( root, fx, 8, fx.count, "preview", true, { { 4, other.Frame( 4 ) }, { 0, lean } } ), "F write cache" );
		std::string error;
		SimulatedMeshGeometry* g = Bind( root, SimulatedMeshGeometry::Options(), error );
		Check( g != nullptr, "F bind", error );
		if( !g ) return;
		const double t1 = fx.start + fx.dt, t2 = fx.start + 2 * fx.dt, t4 = fx.start + 4 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ), "F frame 1", error );
		const MeshFrame f1 = fx.Frame( 1 );
		TriangleMeshGeometryIndexed* s1 = Static( Doubles( f1.positions ), Doubles( f1.normals ), f1.indices, true, false );
		// M7 prerequisites: a frame with a different topology now installs by
		// replacing the topology (full rebuild), and the next frame of the bind
		// topology replaces it back (tests/SimulatedMeshTopologyTest.cpp has
		// the changing-topology rows).
		error.clear();
		const unsigned long long rebuilds = g->TopologyRebuilds();
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t4, t4, t4 }, error, nullptr ) && g->InstalledFrame() == 4 &&
			g->TopologyRebuilds() == rebuilds + 1, "F a frame with a different topology installs by a rebuild (M7)", error );
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ) && g->InstalledFrame() == 1 &&
			g->TopologyRebuilds() == rebuilds + 2, "F the bind topology's frame replaces it back", error );
		CacheSnapshot snap;
		Check( CacheSnapshot::Open( root, kBudget, snap, error ), "F reopen" );
		for( const CacheEntry& e : snap.Entries() ) if( e.index == 2 ) {
			std::fstream f( ( root / ( e.digest + ".frame" ) ).string(), std::ios::in | std::ios::out | std::ios::binary );
			f.seekp( 200 ); const char x = 0x7f; f.write( &x, 1 );
		}
		error.clear();
		Check( !g->PrepareAssetForRender( RenderTimeSupport{ t2, t2, t2 }, error, nullptr ) && g->InstalledFrame() == 1,
			"F a corrupt payload fails the frame (per-frame digest verification)", error );
		std::printf( "  (refusal: %s)\n", error.c_str() );
		const Compare c = CompareHits( *g, *s1 );
		Check( c.hitMismatch == 0 && c.rangeNotEqual == 0, "F after the failures the previously installed frame is intact", Describe( c ) );
		s1->release();
		g->release();

		// Decode budget: large enough for the lean bind frame (0), too small for
		// a full frame (1).
		Bytes a, b;
		EncodeMesh( lean, kBudget, a, error );
		EncodeMesh( fx.Frame( 1 ), kBudget, b, error );
		auto minimal = [&]( const Bytes& bytes ) {
			std::size_t lo = bytes.size(), hi = kBudget;
			while( hi - lo > 1 ) { const std::size_t mid = lo + ( hi - lo ) / 2; std::string e; MeshFrame out; ( DecodeMesh( bytes, mid, out, e ) ? hi : lo ) = mid; }
			return hi;
		};
		const std::size_t needLean = minimal( a ), needFull = minimal( b );
		SimulatedMeshGeometry::Options tight;
		tight.source.frameBudget = ( needLean + needFull ) / 2;
		std::printf( "  decode budget: bind frame needs %zu, full frame %zu, binding with %zu\n", needLean, needFull, tight.source.frameBudget );
		g = Bind( root, tight, error );
		Check( g != nullptr && needLean < needFull, "F bind under a tight budget", error );
		if( g ) {
			error.clear();
			Check( !g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ) && g->InstalledFrame() == 0,
				"F a frame over the decode budget fails and the bind frame stays", error );
			std::printf( "  (refusal: %s)\n", error.c_str() );
			g->release();
		}
	}

	//////////////////////////////////////////////////////////////////
	void TestFreezeAndRollback( const fs::path& scratch )
	{
		std::printf( "G: freeze, rollback\n" );
		Fixture fx;
		const fs::path root = scratch / "g";
		Check( WriteCache( root, fx, 9, fx.count ), "G write cache" );
		std::string error;
		SimulatedMeshGeometry* g = Bind( root, SimulatedMeshGeometry::Options(), error );
		if( !g ) { Check( false, "G bind", error ); return; }
		const double t1 = fx.start + fx.dt, t2 = fx.start + 2 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ), "G frame 1" );
		Check( g->AcquireAssetFreeze( error ), "G freeze" );
		error.clear();
		Check( !g->PrepareAssetForRender( RenderTimeSupport{ t2, t2, t2 }, error, nullptr ) && error == "mutation_frozen" && g->InstalledFrame() == 1,
			"G a prepare under the render freeze is refused", error );
		Check( g->ReleaseAssetFreeze( error ), "G release reports the frame stayed put", error );
		std::function<void()> undo;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t2, t2 - 0.05, t2 + 0.05 }, error, &undo ) && g->InstalledFrame() == 2 && g->BlurActive(),
			"G frame 2 with keys", error );
		Check( static_cast<bool>( undo ), "G the prepare hands back an undo" );
		if( undo ) undo();
		const MeshFrame f1 = fx.Frame( 1 );
		TriangleMeshGeometryIndexed* s1 = Static( Doubles( f1.positions ), Doubles( f1.normals ), f1.indices, true, false );
		const Compare c = CompareHits( *g, *s1 );
		Check( g->InstalledFrame() == 1 && !g->BlurActive() && c.hitMismatch == 0 && c.rangeNotEqual == 0,
			"G rollback restores the previous frame exactly", Describe( c ) );
		s1->release();
		g->release();
	}

	//////////////////////////////////////////////////////////////////
	//! mesh.v2: the fixture's frames over one static topology record that
	//! also carries a UV set "st" = ((x+1)/2, (y+0.75)/1.5) of the rest sheet.
	bool WriteCacheV2( const fs::path& root, const Fixture& fx, const unsigned salt )
	{
		std::error_code ec;
		fs::remove_all( root, ec );
		CacheDescription d = Describe( fx, salt );
		d.outputs = { { "surface", "mesh.v2", { { "position", "m", "f32x3" }, { "st", "1", "f32x2" }, { "velocity", "m/s", "f32x3" } } } };
		CacheWriter writer;
		std::string error;
		if( !writer.Begin( root, d, "", false, kBudget, error ) ) { std::printf( "  v2 Begin: %s\n", error.c_str() ); return false; }
		MeshUVSet uv{ "st", "1", {} };
		for( int j = 0; j < fx.ny; ++j ) for( int i = 0; i < fx.nx; ++i ) {
			double x, y; fx.Rest( i, j, x, y );
			uv.values.push_back( Bits( ( x + 1.0 ) / 2.0 ) );
			uv.values.push_back( Bits( ( y + 0.75 ) / 1.5 ) );
		}
		MeshStaticLayout layout;
		layout.topology = true;
		layout.staticUVSets = { "st" };
		for( int k = 0; k < fx.count; ++k ) {
			MeshFrame f = fx.Frame( k );
			f.uvSets.push_back( uv );
			Bytes frame, fixed;
			std::string digest, declared;
			if( !EncodeMeshV2( f, layout, kBudget, frame, fixed, digest, error ) ||
				( k == 0 && !writer.AppendStatic( MeshTopologyStaticType, fixed, declared, error ) ) ||
				!writer.Append( k, "surface", fx.start + k * fx.dt, frame, error ) ) {
				std::printf( "  v2 frame %d: %s\n", k, error.c_str() );
				return false;
			}
		}
		return writer.Seal( error );
	}

	void TestMeshV2( const fs::path& scratch )
	{
		std::printf( "V: mesh.v2 with a static topology and UVs\n" );
		Fixture fx;
		const fs::path root = scratch / "v2";
		Check( WriteCacheV2( root, fx, 41 ), "V write mesh.v2 cache" );
		std::string error;
		SimulatedMeshGeometry* g = Bind( root, SimulatedMeshGeometry::Options(), error );
		Check( g != nullptr, "V bind a mesh.v2 cache", error );
		if( !g ) return;
		const MeshFrame f0 = fx.Frame( 0 );
		TriangleMeshGeometryIndexed* s0 = Static( Doubles( f0.positions ), Doubles( f0.normals ), f0.indices, true, false );
		Compare c = CompareHits( *g, *s0 );
		Check( c.hitsA > 500 && c.hitMismatch == 0 && c.rangeNotEqual == 0 && c.normalNotEqual == 0,
			"V mesh.v2 bind frame bit-equal to a static mesh", Describe( c ) );
		s0->release();
		// Frame 0 sits at rest in x and y, so the UV of a hit is a known linear map of it.
		int checked = 0, wrong = 0, chartless = 0;
		for( const Ray& ray : Rays() ) {
			RayIntersectionGeometric ri( ray, nullRasterizerState );
			g->IntersectRay( ri, true, true, false );
			if( !ri.bHit ) continue;
			const Point3 p = ray.PointAtLength( ri.range );
			const double u = ( p.x + 1.0 ) / 2.0, v = ( p.y + 0.75 ) / 1.5;
			if( std::fabs( ri.ptCoord.x - u ) > 1e-5 || std::fabs( ri.ptCoord.y - v ) > 1e-5 ) ++wrong;
			if( !ri.derivatives.texChartValid ) ++chartless;
			++checked;
		}
		Check( checked > 500 && wrong == 0 && chartless == 0, "V the UV set is the texture coordinate of every hit",
			std::to_string( wrong ) + " of " + std::to_string( checked ) + " wrong, " + std::to_string( chartless ) + " without a chart" );
		// A later frame installs over the same static topology; blurred hits keep a UV chart.
		const double t2 = fx.start + 2 * fx.dt, E = 0.25;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t2, t2 - 0.5 * E, t2 + 0.5 * E }, error, nullptr ) &&
			g->InstalledFrame() == 2 && g->BlurActive(), "V install a blurred mesh.v2 frame", error );
		int blurred = 0, blurredChart = 0, inside = 0;
		{
			SampleTimeScope at( t2 + 0.1 * E );
			for( const Ray& ray : Rays() ) {
				RayIntersectionGeometric ri( ray, nullRasterizerState );
				g->IntersectRay( ri, true, true, false );
				if( !ri.bHit ) continue;
				++blurred;
				if( ri.derivatives.texChartValid ) ++blurredChart;
				if( ri.ptCoord.x >= -1e-9 && ri.ptCoord.x <= 1 + 1e-9 && ri.ptCoord.y >= -1e-9 && ri.ptCoord.y <= 1 + 1e-9 ) ++inside;
			}
		}
		Check( blurred > 300 && blurredChart == blurred && inside == blurred, "V blurred hits interpolate the UVs with a valid chart" );
		g->release();
		// A missing static payload fails the bind closed.
		for( const auto& e : fs::directory_iterator( root ) ) if( e.path().extension() == ".static" ) fs::remove( e.path() );
		SimulatedMeshGeometry* broken = Bind( root, SimulatedMeshGeometry::Options(), error );
		Check( broken == nullptr, "V a missing static topology fails the bind", error );
		if( broken ) broken->release();
	}

	//////////////////////////////////////////////////////////////////
	std::string SceneText( const fs::path& cache, const std::string& extra, const double exposure )
	{
		char cam[256];
		std::snprintf( cam, sizeof( cam ), "orthographic_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tviewport_scale 4 4\n\texposure %g\n}\n\n", exposure );
		return std::string( "RISE ASCII SCENE 7\n\nfilm\n{\n\twidth 8\n\theight 8\n}\n\n" ) + cam +
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"lambertian_material\n{\n\tname m\n\treflectance white\n}\n\n"
			"simulated_mesh_geometry\n{\n\tname cloth\n\tcache " + cache.string() + "\n\tdouble_sided TRUE\n" + extra + "}\n\n"
			"standard_object\n{\n\tname sheet\n\tgeometry cloth\n\tmaterial m\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\toidn_denoise FALSE\n\tradiance_map white\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	}

	bool LoadScene( const std::string& text, const fs::path& dir, IJobPriv*& job )
	{
		const fs::path path = dir / "scene.RISEscene";
		{ std::ofstream o( path ); o << text; }
		job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) return false;
		if( job->LoadAsciiSceneViaCst( path.string().c_str() ) ) return true;
		safe_release( job );
		return false;
	}

	void TestJob( const fs::path& scratch )
	{
		std::printf( "H: the chunk through a Job\n" );
		Fixture fx;
		const fs::path root = scratch / "h";
		Check( WriteCache( root, fx, 10, fx.count ), "H write cache" );
		IJobPriv* job = nullptr;
		Check( LoadScene( SceneText( root, "", 0.0 ), scratch, job ), "H scene with simulated_mesh_geometry loads" );
		if( job ) {
			SimulatedMeshGeometry* g = dynamic_cast<SimulatedMeshGeometry*>( job->GetGeometries()->GetItem( "cloth" ) );
			Check( g != nullptr, "H the geometry is a SimulatedMeshGeometry" );
			if( g ) {
				// A one-frame animation render at frame 4's time goes through
				// the prepared path and installs frame 4.
				const double t4 = fx.start + 4 * fx.dt;
				Check( job->RasterizeAnimation( t4, t4 + 1.0, 1, false, false ), "H prepared animation render" );
				Check( g->InstalledFrame() == 4, "H the render installed the frame for its time" );
				Check( job->Rasterize(), "H a still render goes through the prepared path too" );
				Check( g->InstalledFrame() == 0, "H the still installed the frame for the animation start time" );
			}
			safe_release( job );
		}
		IJobPriv* refused = nullptr;
		Check( !LoadScene( SceneText( root, "\tfidelity predictive\n", 0.0 ), scratch, refused ), "H a predictive binding of a preview cache fails the load" );
		safe_release( refused );
		IJobPriv* missing = nullptr;
		Check( !LoadScene( SceneText( scratch / "no_such_cache", "", 0.0 ), scratch, missing ), "H a missing cache fails the load" );
		safe_release( missing );
		// A render whose frame fails (time outside the support under `error`)
		// is refused rather than rendered with a stale frame.
		IJobPriv* strict = nullptr;
		Check( LoadScene( SceneText( root, "\tend_policy error\n", 0.0 ), scratch, strict ), "H end_policy error loads" );
		if( strict ) {
			Check( !strict->RasterizeAnimation( 9.0, 10.0, 1, false, false ), "H a frame outside the support fails the render" );
			safe_release( strict );
		}
	}

	//////////////////////////////////////////////////////////////////
	void Bench( const fs::path& scratch )
	{
		std::printf( "bench (not a gate): per-frame install cost\n" );
		for( const int n : { 51, 101, 317 } ) {
			Fixture fx; fx.nx = n; fx.ny = n; fx.count = 12; fx.dt = 1.0 / 30.0;
			const fs::path root = scratch / ( "bench" + std::to_string( n ) );
			if( !WriteCache( root, fx, 20 + n, fx.count ) ) continue;
			std::string error;
			// Full UpdateVertices vs the lean install on the same frames.
			std::vector<double> full, leanAreas, leanNoAreas;
			for( int mode = 0; mode < 3; ++mode ) {
				const MeshFrame f0 = fx.Frame( 0 );
				TriangleMeshGeometryIndexed* s = Static( Doubles( f0.positions ), Doubles( f0.normals ), f0.indices, true, false );
				for( int k = 1; k < fx.count; ++k ) {
					const MeshFrame f = fx.Frame( k );
					const std::vector<double> p = Doubles( f.positions ), nn = Doubles( f.normals );
					VerticesListType v; NormalsListType nl;
					for( std::size_t i = 0; i < p.size() / 3; ++i ) { v.push_back( Vertex( p[3*i], p[3*i+1], p[3*i+2] ) ); nl.push_back( Normal( nn[3*i], nn[3*i+1], nn[3*i+2] ) ); }
					const auto t0 = std::chrono::steady_clock::now();
					if( mode == 0 ) s->UpdateVertices( v, nl );
					else s->UpdateVerticesLean( v, nl, mode == 1 );
					const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
					( mode == 0 ? full : mode == 1 ? leanAreas : leanNoAreas ).push_back( ms );
				}
				s->release();
			}
			// Logging alone: the two Info lines a full refit prints.
			const auto l0 = std::chrono::steady_clock::now();
			for( int i = 0; i < 100; ++i ) {
				GlobalLog()->PrintEx( eLog_Info, "BVH:: Refit %u nodes (%u prims) in %u ms (SAH ratio %.2fx)", 1u, 2u, 3u, 1.0 );
				GlobalLog()->PrintEx( eLog_Info, "BVH:: Float filter enabled (%u triangles precomputed, %u bytes)", 1u, 2u );
			}
			const double logMs = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - l0 ).count() / 100.0;
			// The whole per-frame install (read, verify, decode, keys, install).
			std::vector<double> install, installBlur, sample;
			SimulatedMeshGeometry* g = Bind( root, SimulatedMeshGeometry::Options(), error );
			if( g ) {
				// The cache side alone: map, read, SHA-256 verify, decode, convert.
				for( int k = 1; k < fx.count; ++k ) {
					const double t = fx.start + k * fx.dt;
					MeshFrameSample out;
					auto t0 = std::chrono::steady_clock::now();
					g->Source().Sample( t, t, t, true, out, error );
					sample.push_back( std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
				}
				for( int k = 1; k < fx.count; ++k ) {
					const double t = fx.start + k * fx.dt;
					auto t0 = std::chrono::steady_clock::now();
					g->PrepareAssetForRender( RenderTimeSupport{ t, t, t }, error, nullptr );
					install.push_back( std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
				}
				for( int k = 1; k < fx.count; ++k ) {
					const double t = fx.start + k * fx.dt;
					auto t0 = std::chrono::steady_clock::now();
					g->PrepareAssetForRender( RenderTimeSupport{ t, t - 0.25 * fx.dt, t + 0.25 * fx.dt }, error, nullptr );
					installBlur.push_back( std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
				}
			}
			// Intersection cost of the installed mesh without and with shutter
			// keys (float filter off, per-ray interpolation), mid-shutter.
			double nsStatic = 0, nsBlur = 0;
			if( g ) {
				std::vector<Ray> rays;
				for( int i = 0; i < 200000; ++i ) {
					const double u = ( ( i * 7919 ) % 200000 ) / 200000.0, v = ( ( i * 104729 ) % 200000 ) / 200000.0;
					rays.push_back( Ray( Point3( -1.1 + 2.2 * u, -0.85 + 1.7 * v, 3.0 ), Vector3( 0, 0, -1 ) ) );
				}
				const double t = fx.start + 5 * fx.dt;
				auto cast = [&]() {
					std::vector<double> ns;
					for( int r = 0; r < 5; ++r ) {
						const auto t0 = std::chrono::steady_clock::now();
						for( const Ray& ray : rays ) { RayIntersectionGeometric ri( ray, nullRasterizerState ); g->IntersectRay( ri, true, true, false ); }
						ns.push_back( std::chrono::duration<double, std::nano>( std::chrono::steady_clock::now() - t0 ).count() / rays.size() );
					}
					std::sort( ns.begin(), ns.end() );
					return ns[ns.size() / 2];
				};
				g->PrepareAssetForRender( RenderTimeSupport{ t, t, t }, error, nullptr );
				nsStatic = cast();
				g->PrepareAssetForRender( RenderTimeSupport{ t, t - 0.25 * fx.dt, t + 0.25 * fx.dt }, error, nullptr );
				nsBlur = cast();
				g->release();
			}
			auto med = []( std::vector<double> v ) { if( v.empty() ) return 0.0; std::sort( v.begin(), v.end() ); return v[v.size() / 2]; };
			auto mn = []( const std::vector<double>& v ) { return v.empty() ? 0.0 : *std::min_element( v.begin(), v.end() ); };
			auto mx = []( const std::vector<double>& v ) { return v.empty() ? 0.0 : *std::max_element( v.begin(), v.end() ); };
			std::printf( "  %6d vertices %6d triangles | UpdateVertices %7.3f ms [%.3f-%.3f] | lean %7.3f ms [%.3f-%.3f] | lean w/o areas %7.3f ms | 2 log lines %.4f ms | cache read+verify+decode %7.3f ms | install %7.3f ms [%.3f-%.3f] | install+keys %7.3f ms [%.3f-%.3f]\n",
				n * n, 2 * ( n - 1 ) * ( n - 1 ), med( full ), mn( full ), mx( full ), med( leanAreas ), mn( leanAreas ), mx( leanAreas ),
				med( leanNoAreas ), 2 * logMs, med( sample ), med( install ), mn( install ), mx( install ), med( installBlur ), mn( installBlur ), mx( installBlur ) );
			std::printf( "         closest-hit %.1f ns/ray without keys, %.1f ns/ray with shutter keys (x%.2f)\n", nsStatic, nsBlur, nsStatic > 0 ? nsBlur / nsStatic : 0.0 );
		}
	}
}

int Run(int argc, char** argv)
{
	std::setvbuf( stdout, nullptr, _IONBF, 0 );
	const bool bench = argc > 1 && std::string( argv[1] ) == "--bench";
	const fs::path scratch = RISE::TestSupport::ScratchRunDir( "rise_simulated_mesh_", "suite" );
	std::error_code ec;
	fs::create_directories( scratch, ec );
	std::printf( "SimulatedMeshGeometryTest (simulation M3b)\n" );
	if( bench ) {
		Bench( scratch );
	} else {
		TestStaticEquality( scratch );
		TestKeys( scratch, true );
		TestKeys( scratch, false );
		TestTimeMap( scratch );
		TestMissingAndPredictive( scratch );
		TestFailures( scratch );
		TestFreezeAndRollback( scratch );
		TestJob( scratch );
		TestMeshV2( scratch );
	}
	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "rise_simulated_mesh_" ), ec );
	std::printf( "\n%d passed, %d failed\n", passes, failures );
	return failures ? 1 : 0;
}

} // namespace Suite_SimulatedMeshGeometryTest

// ============================================================================
//  Sub-suite: SimulatedMeshBlurTest (from SimulatedMeshBlurTest.cpp)
// ============================================================================
namespace Suite_SimulatedMeshBlurTest {
//////////////////////////////////////////////////////////////////////
//
//  SimulatedMeshBlurTest.cpp - Simulation M3b: deformation motion blur of
//    a simulated mesh is the time-average of static renders over the
//    shutter (the MotionBlurTimeAverageTest gate, DL-457), and a rigidly
//    translating simulated mesh blurs like the same motion done by the
//    existing transform blur.
//
//    The test writes its own mesh.v1 cache (no solver): a 9 x 9 black sheet
//    over a white environment, frames at t = -1.5, 0.5, 2.5 (interval 2), so
//    the whole shutter [0, 1] of the frame at t = 0.5 reads the middle frame
//    and its velocities (the nearest-frame model of SimulatedMeshSource).
//
//      d  a DEFORMING sheet (translation + stretch velocity field): blurred frame vs
//         the mean of static renders at the midpoints of 8 sub-intervals, PT
//         and BDPT
//      r  a RIGID translation: the simulated mesh's velocity keys vs an
//         indexed mesh carried by a keyframed object (transform blur), PT
//      e  an EMISSIVE simulated mesh (no blur) lighting a floor vs an indexed
//         mesh at the same pose: the light tables follow the installed frame
//      t  (M7 prerequisites) row d over a CHANGING-TOPOLOGY cache: the frame
//         at t = 0.5 is a 9 x 9 sheet, its neighbours 5 x 5 sheets, so the
//         install replaces the topology and the keys come from that frame's
//         own velocities, PT
//      x  (M7 prerequisites) row e over a changing-topology cache: the bind
//         frame is a 5 x 5 sheet a quarter of the area; the light tables
//         follow the rebuilt mesh
//
//    Gate (as DL-457): |blurred - reference| <= t_crit x combined standard
//    error (Welch), family alpha 0.01 Bonferroni.  Also asserts the blurred
//    renders took the multi-threaded time-indexed path (DL-465):
//    TimeIndexedFrame::TryCreate must not fall back because of the mesh.
//
//    Usage: SimulatedMeshBlurTest [seed] [all|d|r|e|t|x] [spp] [repeats]
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;
namespace fs = std::filesystem;


namespace
{
	unsigned int g_seedBase = 3311u;
	unsigned int g_renderIndex = 0;
	int passCount = 0, failCount = 0;
	int g_spp = 32;
	int g_repeats = 3;			//!< static renders per reference time
	int g_blurRepeats = 8;		//!< blurred renders per estimate
	int g_comparisons = 1;
	const double kFamilyAlpha = 0.01;
	fs::path g_scratch;

	double BetaCF( const double a, const double b, const double x )
	{
		const double tiny = 1e-300;
		double c = 1, d = 1 - ( a + b ) * x / ( a + 1 );
		if( std::fabs( d ) < tiny ) d = tiny;
		d = 1 / d;
		double h = d;
		for( int m = 1; m <= 300; m++ ) {
			const int m2 = 2 * m;
			double aa = m * ( b - m ) * x / ( ( a + m2 - 1 ) * ( a + m2 ) );
			d = 1 + aa * d; if( std::fabs( d ) < tiny ) d = tiny;
			c = 1 + aa / c; if( std::fabs( c ) < tiny ) c = tiny;
			d = 1 / d; h *= d * c;
			aa = -( a + m ) * ( a + b + m ) * x / ( ( a + m2 ) * ( a + m2 + 1 ) );
			d = 1 + aa * d; if( std::fabs( d ) < tiny ) d = tiny;
			c = 1 + aa / c; if( std::fabs( c ) < tiny ) c = tiny;
			d = 1 / d;
			const double del = d * c;
			h *= del;
			if( std::fabs( del - 1 ) < 1e-14 ) break;
		}
		return h;
	}
	double IncompleteBeta( const double a, const double b, const double x )
	{
		if( x <= 0 ) return 0;
		if( x >= 1 ) return 1;
		const double bt = std::exp( std::lgamma( a + b ) - std::lgamma( a ) - std::lgamma( b ) + a * std::log( x ) + b * std::log( 1 - x ) );
		return x < ( a + 1 ) / ( a + b + 2 ) ? bt * BetaCF( a, b, x ) / a : 1 - bt * BetaCF( b, a, 1 - x ) / b;
	}
	double TwoSidedP( const double t, const double dof ) { return IncompleteBeta( 0.5 * dof, 0.5, dof / ( dof + t * t ) ); }
	double CriticalT( const double alpha, const double dof )
	{
		double lo = 0, hi = 1000;
		for( int i = 0; i < 200; i++ ) {
			const double mid = 0.5 * ( lo + hi );
			if( TwoSidedP( mid, dof ) > alpha ) lo = mid; else hi = mid;
		}
		return 0.5 * ( lo + hi );
	}

	void Check( const bool condition, const std::string& name )
	{
		if( condition ) { passCount++; return; }
		failCount++;
		std::cout << "  FAIL: " << name << std::endl;
	}

	std::string Fmt( const char* f, ... )
	{
		char buf[8192];
		va_list ap;
		va_start( ap, f );
		std::vsnprintf( buf, sizeof( buf ), f, ap );
		va_end( ap );
		return std::string( buf );
	}

	class CapturingRasterizerOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
	protected:
		virtual ~CapturingRasterizerOutput() {}
	public:
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			pixels.resize( img.GetWidth() * img.GetHeight() );
			for( unsigned int y = 0; y < img.GetHeight(); y++ )
				for( unsigned int x = 0; x < img.GetWidth(); x++ )
					pixels[y * img.GetWidth() + x] = img.GetPEL( x, y );
		}
	};

	//! The single frame at `frameTime` through RasterizeAnimation (the
	//! prepared path installs the mesh frame for it).
	bool RenderOnce( const std::string& sceneText, const double frameTime, double& mean )
	{
		const fs::path path = g_scratch / "blur.RISEscene";
		{ std::ofstream ofs( path ); ofs << sceneText; }
		bool ok = false;
		IJobPriv* pJob = nullptr;
		if( RISE_CreateJobPriv( &pJob ) && pJob ) {
			if( pJob->LoadAsciiSceneViaCst( path.string().c_str() ) ) {
				pJob->RemoveRasterizerOutputs();
				CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
				GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "capture" );
				pJob->GetRasterizer()->AddRasterizerOutput( pCap );
				SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( g_seedBase + g_renderIndex, 0x3b3u ) );
				std::srand( g_seedBase + g_renderIndex++ );
				const bool bRendered = pJob->RasterizeAnimation( frameTime, frameTime + 1.0, 1, false, false );
				SobolSamplerTestHooks::ValueSalt().store( 0u );
				if( bRendered && !pCap->pixels.empty() ) {
					double sum = 0; ok = true;
					for( const RISEColor& c : pCap->pixels ) {
						const double v = ( c.base.r + c.base.g + c.base.b ) * c.a / 3.0;
						if( !std::isfinite( v ) ) { ok = false; break; }
						sum += v;
					}
					mean = sum / double( pCap->pixels.size() );
				}
				safe_release( pCap );
			}
			safe_release( pJob );
		}
		return ok;
	}

	struct Stat { double mean, se; bool ok; };

	Stat RenderN( const std::string& text, const double frameTime, const int n )
	{
		Stat s{ 0, 0, true };
		std::vector<double> v;
		for( int i = 0; i < n; i++ ) {
			double m = 0;
			if( !RenderOnce( text, frameTime, m ) ) { s.ok = false; return s; }
			v.push_back( m );
		}
		for( double x : v ) s.mean += x;
		s.mean /= n;
		double ss = 0;
		for( double x : v ) ss += ( x - s.mean ) * ( x - s.mean );
		s.se = std::sqrt( ss / ( n - 1 ) / n );
		return s;
	}

	//////////////////////////////////////////////////////////////////
	// The cache: a 9 x 9 sheet at z = 0.5 with per-vertex velocity v(x, y).
	const int kN = 9;
	const double kStart = -1.5, kInterval = 2.0, kRef = 0.5;	// frames at -1.5, 0.5, 2.5

	std::uint32_t Bits( const double v ) { const float f = float( v ); std::uint32_t b; std::memcpy( &b, &f, 4 ); return b; }

	void Rest( const int i, const int j, double& x, double& y, const int n = kN )
	{
		x = -0.8 + 1.6 * i / ( n - 1 );
		y = -0.6 + 1.2 * j / ( n - 1 );
	}

	//! kDeforming: a translation plus an anisotropic stretch, so the sheet's
	//! area -- the pixel mean against the white environment -- grows
	//! quadratically over the shutter (x0.42 at open, x1.82 at close) and the
	//! blurred mean differs from the nominal pose's by ~10 standard errors;
	//! else a pure translation.
	enum Motion { kDeforming, kRigid, kExpanding };
	void Velocity( const Motion motion, const double x, const double y, double v[3] )
	{
		switch( motion ) {
		case kDeforming: v[0] = 1.2 + 0.8 * x; v[1] = 0.6 * y; v[2] = 0.0; break;
		case kRigid: v[0] = 1.6; v[1] = 0.0; v[2] = 0.0; break;
		// Isotropic growth about the origin: the bind frame (t = -1.5) is half
		// the size, a quarter of the area, of the frame at t = 0.5.
		case kExpanding: v[0] = 0.25 * x; v[1] = 0.25 * y; v[2] = 0.0; break;
		}
	}

	//! Counter-clockwise from +z (the front faces the camera); `down` flips it.
	std::vector<std::uint32_t> Indices( const bool down = false, const int n = kN )
	{
		std::vector<std::uint32_t> idx;
		for( int j = 0; j + 1 < n; ++j ) for( int i = 0; i + 1 < n; ++i ) {
			const std::uint32_t a = j * n + i, b = a + 1, c = a + n, d = c + 1;
			if( down ) idx.insert( idx.end(), { a, c, b, b, c, d } );
			else idx.insert( idx.end(), { a, b, c, b, d, c } );
		}
		return idx;
	}

	//! `changing`: the frames at -1.5 and 2.5 are 5 x 5 sheets, the frame at
	//! 0.5 a 9 x 9 one (three topologies in a row of two kinds).
	bool WriteCache( const fs::path& root, const Motion motion, const bool down = false, const bool changing = false )
	{
		std::error_code ec;
		fs::remove_all( root, ec );
		fs::create_directories( root.parent_path(), ec );
		Simulation::CacheDescription d;
		d.key = std::string( 64, "def"[motion] ); d.epoch = std::string( 64, ( changing ? "456" : "123" )[motion] );
		d.producer = "m3b-blur-fixture"; d.producerVersion = "1";
		// Scene time t maps to simulation time startTime + (t - sceneOrigin):
		// with sceneOrigin = startTime the two clocks agree.
		d.count = 3; d.startTime = kStart; d.sceneOrigin = kStart; d.interval = kInterval; d.hold = true;
		d.outputs = { { "surface", "mesh.v1", { { "position", "m", "f32x3" }, { "velocity", "m/s", "f32x3" } } } };
		Simulation::CacheWriter writer;
		std::string error;
		if( !writer.Begin( root, d, "", false, 64u << 20, error ) ) { std::printf( "  cache: %s\n", error.c_str() ); return false; }
		for( int k = 0; k < 3; ++k ) {
			const double s = kStart + k * kInterval;
			Simulation::MeshFrame f;
			f.velocityUnits = "m/s";
			const int n = changing && k != 1 ? 5 : kN;
			for( int j = 0; j < n; ++j ) for( int i = 0; i < n; ++i ) {
				double x, y, v[3]; Rest( i, j, x, y, n ); Velocity( motion, x, y, v );
				f.positions.push_back( Bits( x + v[0] * ( s - kRef ) ) );
				f.positions.push_back( Bits( y + v[1] * ( s - kRef ) ) );
				f.positions.push_back( Bits( 0.5 ) );
				for( int c = 0; c < 3; ++c ) f.velocities.push_back( Bits( v[c] ) );
			}
			f.indices = Indices( down, n );
			Simulation::Bytes bytes;
			if( !Simulation::EncodeMesh( f, 64u << 20, bytes, error ) || !writer.Append( k, "surface", s, bytes, error ) ) {
				std::printf( "  cache: %s\n", error.c_str() );
				return false;
			}
		}
		return writer.Seal( error );
	}

	//! The middle frame as an inline indexed mesh (the rigid row's reference).
	std::string IndexedSheet( const bool down = false )
	{
		std::string s = "indexedmesh_geometry\n{\n\tname sheet_static\n";
		for( int j = 0; j < kN; ++j ) for( int i = 0; i < kN; ++i ) {
			double x, y; Rest( i, j, x, y );
			s += Fmt( "\tvertex %.9g %.9g 0.5\n", double( float( x ) ), double( float( y ) ) );
		}
		const std::vector<std::uint32_t> idx = Indices( down );
		for( std::size_t t = 0; t < idx.size(); t += 3 ) s += Fmt( "\ttriangle %u %u %u\n", idx[t], idx[t+1], idx[t+2] );
		return s + "\tdouble_sided TRUE\n}\n\n";
	}

	std::string Padding()
	{
		std::string s;
		for( int i = 0; i < 40; i++ ) {
			s += Fmt( "standard_object\n{\n\tname pad%d\n\tgeometry geo_unit\n\tmaterial black_mat\n\tposition %g %g -5\n\tscale 0.5 0.5 0.5\n}\n\n",
				i, -40.0 + 2.0 * ( i % 8 ), -40.0 + 2.0 * ( i / 8 ) );
		}
		return s;
	}

	std::string Env() { return "\tradiance_map white\n\tradiance_scale 1.0\n\tradiance_background TRUE\n"; }
	std::string RasPT() { return "pathtracing_pel_rasterizer\n{\n\tsamples " + std::to_string( g_spp ) + "\n\toidn_denoise FALSE\n\tpixel_filter box\n" + Env() + "}\n\n"; }
	std::string RasBDPT() { return "bdpt_pel_rasterizer\n{\n\tmax_eye_depth 4\n\tmax_light_depth 4\n\tsamples " + std::to_string( g_spp ) + "\n\toidn_denoise FALSE\n\tpixel_filter box\n" + Env() + "}\n\n"; }

	std::string Scene( const std::string& body, const std::string& rasterizer, const double exposure )
	{
		return std::string( "RISE ASCII SCENE 7\n\n" ) +
			"film\n{\n\twidth 16\n\theight 16\n}\n\n" +
			Fmt( "orthographic_camera\n{\n\tlocation 0 0 1\n\tlookat 0 0 0\n\tup 0 1 0\n\tviewport_scale 4 4\n\texposure %g\n}\n\n", exposure ) +
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"uniformcolor_painter\n{\n\tname black\n\tcolor 0 0 0\n}\n\n"
			"lambertian_material\n{\n\tname black_mat\n\treflectance black\n}\n\n"
			"sphere_geometry\n{\n\tname geo_unit\n\tradius 1\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n" +
			body + Padding() + rasterizer;
	}

	std::string SimulatedSheet( const fs::path& cache, const char* material = "black_mat" )
	{
		return "simulated_mesh_geometry\n{\n\tname sheet_sim\n\tcache " + cache.string() + "\n\tdouble_sided TRUE\n}\n\n"
			"standard_object\n{\n\tname sheet\n\tgeometry sheet_sim\n\tmaterial " + material + "\n}\n\n";
	}

	struct Welch { double z, crit, se; };
	Welch Compare( const Stat& a, const double refMean, const double refVar, const double refDofDen )
	{
		const double va = a.se * a.se;
		const double var = va + refVar;
		const double dofDen = va * va / ( g_blurRepeats - 1 ) + refDofDen;
		const double dof = dofDen > 0 ? var * var / dofDen : 1e6;
		Welch w;
		w.se = std::sqrt( var );
		w.z = w.se > 0 ? ( a.mean - refMean ) / w.se : 0;
		w.crit = CriticalT( kFamilyAlpha / g_comparisons, dof );
		return w;
	}

	//! Row d: blurred deforming sheet vs the time-average of statics.
	void RowDeforming( const fs::path& cache, const bool topologyRow = false )
	{
		const double kFrame = 0.5, kExposure = 1.0;
		const int times = 8;
		struct Integrator { const char* name; std::string ras; };
		std::vector<Integrator> integrators = { Integrator{ "PT", RasPT() } };
		if( !topologyRow ) integrators.push_back( Integrator{ "BDPT", RasBDPT() } );
		const std::string row = topologyRow ? " t" : " d";
		for( const Integrator& ig : integrators ) {
			const unsigned long long frames0 = TimeIndexedFrame::CreatedCount();
			const Stat blur = RenderN( Scene( SimulatedSheet( cache ), ig.ras, kExposure ), kFrame, g_blurRepeats );
			const unsigned long long timeIndexed = TimeIndexedFrame::CreatedCount() - frames0;
			double refMean = 0, refVar = 0, refDofDen = 0;
			bool ok = blur.ok;
			for( int k = 0; k < times && ok; k++ ) {
				const double t = kFrame - 0.5 * kExposure + ( k + 0.5 ) * kExposure / times;
				const Stat s = RenderN( Scene( SimulatedSheet( cache ), ig.ras, 0.0 ), t, g_repeats );
				ok = ok && s.ok;
				refMean += s.mean / times;
				const double v = s.se * s.se / ( double( times ) * times );
				refVar += v;
				refDofDen += v * v / ( g_repeats - 1 );
			}
			const Welch w = Compare( blur, refMean, refVar, refDofDen );
			std::printf( "  %-4s%s: %s  blurred %.6f +/- %.6f  time-average %.6f +/- %.6f  ratio %.4f  t %+.2f (crit %.2f)  time-indexed frames %llu\n",
				ig.name, row.c_str(), topologyRow ? "changing-topology sheet" : "deforming sheet", blur.mean, blur.se, refMean,
				std::sqrt( refVar ), refMean > 0 ? blur.mean / refMean : 0.0, w.z, w.crit, timeIndexed );
			Check( ok && blur.mean > 0, std::string( "renders complete: " ) + ig.name + row );
			Check( ok && w.crit * w.se <= 0.22 * refMean, std::string( "precision cap (crit*se <= 22% of the mean): " ) + ig.name + row );
			Check( ok && std::fabs( blur.mean - refMean ) <= w.crit * w.se,
				std::string( "deformation blur = time average of static renders: " ) + ig.name + row );
			Check( timeIndexed == unsigned( g_blurRepeats ),
				std::string( "every blurred frame took the multi-threaded time-indexed path: " ) + ig.name + row );
			// The statics differ from each other: the reference really moves.
			double m0 = 0, m1 = 0;
			RenderOnce( Scene( SimulatedSheet( cache ), ig.ras, 0.0 ), 0.0, m0 );
			RenderOnce( Scene( SimulatedSheet( cache ), ig.ras, 0.0 ), 1.0, m1 );
			std::printf( "       static at shutter open %.6f, close %.6f\n", m0, m1 );
		}
	}

	//! Row r: rigid translation, velocity keys vs the transform blur.
	void RowRigid( const fs::path& cache )
	{
		const double kFrame = 0.5, kExposure = 1.0;
		const std::string transformBody = IndexedSheet() +
			"standard_object\n{\n\tname sheet\n\tgeometry sheet_static\n\tmaterial black_mat\n\tposition -0.8 0 0\n}\n\n"
			"timeline\n{\n\telement_type object\n\telement sheet\n\tparam position\n\tinterpolator linear\n\ttime 0\n\tvalue -0.8 0 0\n\ttime 1\n\tvalue 0.8 0 0\n}\n\n";
		const unsigned long long frames0 = TimeIndexedFrame::CreatedCount();
		const Stat sim = RenderN( Scene( SimulatedSheet( cache ), RasPT(), kExposure ), kFrame, g_blurRepeats );
		const unsigned long long timeIndexed = TimeIndexedFrame::CreatedCount() - frames0;
		const Stat xf = RenderN( Scene( transformBody, RasPT(), kExposure ), kFrame, g_blurRepeats );
		const double va = sim.se * sim.se, vb = xf.se * xf.se;
		const double se = std::sqrt( va + vb );
		const double dofDen = va * va / ( g_blurRepeats - 1 ) + vb * vb / ( g_blurRepeats - 1 );
		const double dof = dofDen > 0 ? ( va + vb ) * ( va + vb ) / dofDen : 1e6;
		const double z = se > 0 ? ( sim.mean - xf.mean ) / se : 0;
		const double crit = CriticalT( kFamilyAlpha / g_comparisons, dof );
		// Both statics at the frame time agree exactly in coverage (same pose).
		double s0 = 0, s1 = 0;
		RenderOnce( Scene( SimulatedSheet( cache ), RasPT(), 0.0 ), 0.25, s0 );
		RenderOnce( Scene( transformBody, RasPT(), 0.0 ), 0.25, s1 );
		std::printf( "  PT   r: rigid translation  simulated %.6f +/- %.6f  transform blur %.6f +/- %.6f  ratio %.4f  t %+.2f (crit %.2f)  time-indexed frames %llu\n",
			sim.mean, sim.se, xf.mean, xf.se, xf.mean > 0 ? sim.mean / xf.mean : 0.0, z, crit, timeIndexed );
		std::printf( "       static at t = 0.25: simulated %.6f, transformed %.6f\n", s0, s1 );
		Check( sim.ok && xf.ok && sim.mean > 0, "renders complete: r" );
		Check( sim.ok && xf.ok && std::fabs( sim.mean - xf.mean ) <= crit * se,
			"rigid deformation blur = transform blur of the same motion: PT r" );
		Check( timeIndexed == unsigned( g_blurRepeats ), "rigid row took the time-indexed path" );
	}

	//! Row e: an EMISSIVE simulated mesh (no blur) lights the floor from the
	//! installed frame, not the bind frame: the light-selection tables and the
	//! area-sampling CDF follow the per-frame install.  The cache's bind frame
	//! has a quarter of the installed frame's area (a light power, area pdf or
	//! sampling CDF left at the bind frame is off by 4x); the reference is an
	//! indexed mesh at the installed pose.
	void RowEmissive( const fs::path& cache, const bool topologyRow = false )
	{
		const std::string lit =
			"uniformcolor_painter\n{\n\tname grey\n\tcolor 0.5 0.5 0.5\n}\n\n"
			"lambertian_material\n{\n\tname floor_mat\n\treflectance grey\n}\n\n"
			"lambertian_luminaire_material\n{\n\tname lum\n\texitance white\n\tscale 4\n\tmaterial none\n}\n\n"
			"clippedplane_geometry\n{\n\tname geo_floor\n\tpta -2.5 -2.5 0\n\tptb 2.5 -2.5 0\n\tptc 2.5 2.5 0\n\tptd -2.5 2.5 0\n\tdoublesided FALSE\n}\n\n"
			"standard_object\n{\n\tname floor\n\tgeometry geo_floor\n\tmaterial floor_mat\n}\n\n";
		const std::string noEnv = "pathtracing_pel_rasterizer\n{\n\tsamples " + std::to_string( g_spp ) + "\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n\n";
		const std::string indexed = lit + IndexedSheet( true ) + "standard_object\n{\n\tname sheet\n\tgeometry sheet_static\n\tmaterial lum\n}\n\n";
		const Stat sim = RenderN( Scene( lit + SimulatedSheet( cache, "lum" ), noEnv, 0.0 ), 0.5, g_blurRepeats );
		const Stat ref = RenderN( Scene( indexed, noEnv, 0.0 ), 0.5, g_blurRepeats );
		const double va = sim.se * sim.se, vb = ref.se * ref.se;
		const double se = std::sqrt( va + vb );
		const double dofDen = va * va / ( g_blurRepeats - 1 ) + vb * vb / ( g_blurRepeats - 1 );
		const double dof = dofDen > 0 ? ( va + vb ) * ( va + vb ) / dofDen : 1e6;
		const double z = se > 0 ? ( sim.mean - ref.mean ) / se : 0;
		const double crit = CriticalT( kFamilyAlpha / g_comparisons, dof );
		std::printf( "  PT   %s  simulated %.6f +/- %.6f  indexed %.6f +/- %.6f  ratio %.4f  t %+.2f (crit %.2f)\n",
			topologyRow ? "x: emissive changing-topology sheet" : "e: emissive sheet", sim.mean, sim.se, ref.mean, ref.se, ref.mean > 0 ? sim.mean / ref.mean : 0.0, z, crit );
		Check( sim.ok && ref.ok && sim.mean > 0, topologyRow ? "renders complete: x" : "renders complete: e" );
		Check( sim.ok && ref.ok && std::fabs( sim.mean - ref.mean ) <= crit * se, topologyRow ?
			"emissive changing-topology mesh lights the scene from the rebuilt frame: PT x" :
			"emissive simulated mesh lights the scene from the installed frame: PT e" );
	}
}

int Run(int argc, char** argv)
{
	std::setvbuf( stdout, nullptr, _IONBF, 0 );
	if( argc > 1 ) g_seedBase = unsigned( std::strtoul( argv[1], nullptr, 10 ) );
	const std::string only = argc > 2 ? argv[2] : "all";
	if( argc > 3 ) g_spp = std::atoi( argv[3] );
	if( argc > 4 ) g_blurRepeats = std::atoi( argv[4] );
	std::cout << "SimulatedMeshBlurTest (simulation M3b)\n";
	g_scratch = RISE::TestSupport::ScratchRunDir( "rise_simulated_mesh_blur_", "suite" );
	std::error_code ec;
	fs::create_directories( g_scratch, ec );
	const bool rowD = only == "all" || only.find( 'd' ) != std::string::npos;
	const bool rowR = only == "all" || only.find( 'r' ) != std::string::npos;
	const bool rowE = only == "all" || only.find( 'e' ) != std::string::npos;
	const bool rowT = only == "all" || only.find( 't' ) != std::string::npos;
	const bool rowX = only == "all" || only.find( 'x' ) != std::string::npos;
	g_comparisons = ( rowD ? 2 : 0 ) + ( rowR ? 1 : 0 ) + ( rowE ? 1 : 0 ) + ( rowT ? 1 : 0 ) + ( rowX ? 1 : 0 );
	if( g_comparisons == 0 ) g_comparisons = 1;
	const fs::path deforming = g_scratch / "deforming", rigid = g_scratch / "rigid", emitter = g_scratch / "emitter";
	const fs::path changing = g_scratch / "changing", changingEmitter = g_scratch / "changing_emitter";
	Check( WriteCache( deforming, kDeforming ) && WriteCache( rigid, kRigid ) && WriteCache( emitter, kExpanding, true ) &&
		WriteCache( changing, kDeforming, false, true ) && WriteCache( changingEmitter, kExpanding, true, true ),
		"write the fixture caches" );
	if( rowD ) RowDeforming( deforming );
	if( rowR ) RowRigid( rigid );
	if( rowE ) RowEmissive( emitter );
	if( rowT ) RowDeforming( changing, true );
	if( rowX ) RowEmissive( changingEmitter, true );
	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "rise_simulated_mesh_blur_" ), ec );
	std::cout << "\n" << passCount << " passed, " << failCount << " failed\n";
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SimulatedMeshBlurTest

// ============================================================================
//  Sub-suite: SimulatedMeshTopologyTest (from SimulatedMeshTopologyTest.cpp)
// ============================================================================
namespace Suite_SimulatedMeshTopologyTest {
//////////////////////////////////////////////////////////////////////
//
//  SimulatedMeshTopologyTest.cpp - M7 prerequisites: changing-topology and
//    empty meshes in simulated_mesh_geometry
//    (Geometry/SimulatedMeshGeometry.h, Simulation/SimulatedMeshSource.h,
//    TriangleMeshGeometryIndexed::ReplaceTopologyLean, the parallel BVH
//    build, the recycled mailbox ids).
//
//    The test writes its own mesh.v2 cache (no solver): a UV sphere that
//    refines, splits into two, vanishes (an empty frame), reappears as two
//    spheres, moves without changing topology, and merges back into one.
//      T  every frame installed at its own time hits exactly like a static
//         indexed mesh built from that frame (hits, distances, normals and
//         UVs bit-equal); the empty frame has no hits and no area; refit is
//         chosen exactly when the topology digest is unchanged
//      K  shutter keys from the current frame's own velocities on a
//         changed-topology frame (open / close sample times vs static meshes
//         at the key poses); without velocities, no keys across a topology
//         change
//      R  rollback across a topology change; rebind to a source of another
//         topology
//      P  the parallel BVH build is bit-identical to the serial one (the
//         serialized mesh, BVH included)
//      J  through a Job: a prepared animation over every frame, the empty one
//         included, renders
//      V  the interactive viewport scrubs through every frame (the M3c path)
//      M  memory over 1,000 frames: a changing-topology playback in place,
//         and 1,000 geometries created and destroyed (the mailbox table stays
//         bounded)
//
//    Usage: SimulatedMeshTopologyTest [--bench [--extended]]
//      --bench (not a gate) times the per-frame rebuild (serial and parallel
//      BVH) against a refit at 100k and 1M triangles (5M with --extended).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;
namespace fs = std::filesystem;


namespace
{
	int failures = 0, passes = 0;
	void Check( const bool ok, const std::string& what, const std::string& detail = std::string() )
	{
		if( ok ) { ++passes; return; }
		++failures;
		std::printf( "  FAIL: %s%s%s\n", what.c_str(), detail.empty() ? "" : " -- ", detail.c_str() );
	}

	constexpr std::size_t kBudget = 256u * 1024 * 1024;

	std::uint32_t Bits( const double v ) { const float f = float( v ); std::uint32_t b; std::memcpy( &b, &f, 4 ); return b; }
	double Value( const std::uint32_t b ) { float f; std::memcpy( &f, &b, 4 ); return double( f ); }
	std::vector<double> Doubles( const std::vector<std::uint32_t>& b ) { std::vector<double> d; d.reserve( b.size() ); for( auto x : b ) d.push_back( Value( x ) ); return d; }

	double ResidentMB()
	{
#ifdef __APPLE__
		mach_task_basic_info info{};
		mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
		if( task_info( mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &n ) != KERN_SUCCESS ) return -1;
		return double( info.resident_size ) / ( 1 << 20 );
#else
		std::ifstream statm( "/proc/self/statm" );
		double pages = 0, resident = 0;
		statm >> pages >> resident;
		return resident * 4096.0 / ( 1 << 20 );
#endif
	}

	//! A UV sphere appended to `f`: (lat+1) x (lon+1) vertices (seam and poles
	//! duplicated), velocity = translation `v` plus expansion rate `grow`.
	void AddSphere( MeshFrame& f, const double c[3], const double r, const int lat, const int lon,
		const double v[3], const double grow, const bool velocities )
	{
		const std::uint32_t base = static_cast<std::uint32_t>( f.positions.size() / 3 );
		MeshUVSet* uv = f.uvSets.empty() ? nullptr : &f.uvSets[0];
		for( int i = 0; i <= lat; ++i ) for( int j = 0; j <= lon; ++j ) {
			const double pi = 3.14159265358979323846;
			const double th = pi * i / lat, ph = 2 * pi * j / lon;
			const double n[3] = { std::sin( th ) * std::cos( ph ), std::sin( th ) * std::sin( ph ), std::cos( th ) };
			for( int k = 0; k < 3; ++k ) f.positions.push_back( Bits( c[k] + r * n[k] ) );
			if( velocities ) for( int k = 0; k < 3; ++k ) f.velocities.push_back( Bits( v[k] + grow * n[k] ) );
			if( uv ) { uv->values.push_back( Bits( double( j ) / lon ) ); uv->values.push_back( Bits( double( i ) / lat ) ); }
		}
		for( int i = 0; i < lat; ++i ) for( int j = 0; j < lon; ++j ) {
			const std::uint32_t a = base + i * ( lon + 1 ) + j, b = a + 1, cc = a + ( lon + 1 ), d = cc + 1;
			f.indices.insert( f.indices.end(), { a, cc, b, b, cc, d } );
		}
	}

	struct Fixture
	{
		double start = 0.0, dt = 0.25;
		int count = 7;
		bool velocities = true;
		MeshFrame Frame( const int k ) const
		{
			MeshFrame f;
			f.uvSets.push_back( MeshUVSet{ "uv", "1", {} } );
			if( velocities ) f.velocityUnits = "m/s";
			const double still[3] = { 0, 0, 0 }, drift[3] = { 0.4, 0.1, 0 };
			const double left[3] = { -0.6, 0, 0 }, right[3] = { 0.6, 0, 0 };
			switch( k ) {
			case 0: { const double c[3] = { 0, 0, 0 }; AddSphere( f, c, 0.5, 8, 12, drift, 0.2, velocities ); break; }
			case 1: { const double c[3] = { 0.1, 0.02, 0 }; AddSphere( f, c, 0.55, 12, 18, drift, 0.1, velocities ); break; }
			case 2: { const double a[3] = { -0.3, 0, 0 }, b[3] = { 0.3, 0, 0 };
				AddSphere( f, a, 0.3, 8, 12, left, 0.0, velocities ); AddSphere( f, b, 0.3, 8, 12, right, 0.0, velocities ); break; }
			case 3: break;	// empty: V = T = 0
			case 4: case 5: { const double s = 0.45 + 0.1 * ( k - 4 );
				const double a[3] = { -s, 0, 0 }, b[3] = { s, 0, 0.1 };
				AddSphere( f, a, 0.25, 10, 14, left, 0.0, velocities ); AddSphere( f, b, 0.2, 6, 10, right, 0.0, velocities ); break; }
			case 6: { const double c[3] = { 0, 0.1, 0 }; AddSphere( f, c, 0.6, 9, 13, still, 0.0, velocities ); break; }
			}
			if( f.positions.empty() ) { f.uvSets.clear(); f.velocityUnits = velocities ? "m/s" : ""; if( !velocities ) f.velocities.clear(); }
			if( f.velocities.empty() ) f.velocityUnits.clear();
			return f;
		}
	};

	std::string Hex64( const unsigned salt ) { char b[65]; for( int i = 0; i < 64; ++i ) b[i] = "0123456789abcdef"[( salt * 7 + i * 13 ) & 15]; b[64] = 0; return b; }

	bool WriteCache( const fs::path& root, const Fixture& fx, const unsigned salt )
	{
		std::error_code ec;
		fs::remove_all( root, ec );
		fs::create_directories( root.parent_path(), ec );
		CacheDescription d;
		d.key = Hex64( salt ); d.epoch = Hex64( salt + 1000 );
		d.producer = "m7-topology-fixture"; d.producerVersion = "1";
		d.firstIndex = 0; d.count = fx.count; d.startTime = fx.start; d.interval = fx.dt; d.hold = true;
		d.outputs = { { "surface", "mesh.v2", { { "position", "m", "f32x3" }, { "velocity", "m/s", "f32x3" } } } };
		CacheWriter writer;
		std::string error;
		if( !writer.Begin( root, d, "", false, kBudget, error ) ) { std::printf( "  cache Begin: %s\n", error.c_str() ); return false; }
		for( int k = 0; k < fx.count; ++k ) {
			Bytes bytes, statics;
			std::string staticDigest;
			if( !EncodeMeshV2( fx.Frame( k ), MeshStaticLayout(), kBudget, bytes, statics, staticDigest, error ) ||
				!writer.Append( k, "surface", fx.start + k * fx.dt, bytes, error ) ) {
				std::printf( "  cache Append %d: %s\n", k, error.c_str() );
				return false;
			}
		}
		return writer.Seal( error ) || ( std::printf( "  cache Seal: %s\n", error.c_str() ), false );
	}

	TriangleMeshGeometryIndexed* Static( const std::vector<double>& p, const std::vector<double>& uv,
		const std::vector<std::uint32_t>& idx )
	{
		TriangleMeshGeometryIndexed* g = new TriangleMeshGeometryIndexed( true, true );
		g->BeginIndexedTriangles();
		for( std::size_t v = 0; v < p.size() / 3; ++v ) g->AddVertex( Vertex( p[3*v], p[3*v+1], p[3*v+2] ) );
		for( std::size_t v = 0; v < uv.size() / 2; ++v ) g->AddTexCoord( Point2( uv[2*v], uv[2*v+1] ) );
		for( std::size_t t = 0; t < idx.size(); t += 3 ) {
			IndexedTriangle tri;
			for( int k = 0; k < 3; ++k ) { tri.iVertices[k] = idx[t+k]; tri.iNormals[k] = idx[t+k]; tri.iCoords[k] = uv.empty() ? 0 : idx[t+k]; }
			g->AddIndexedTriangle( tri );
		}
		g->DoneIndexedTriangles();
		return g;
	}

	std::vector<Ray> Rays()
	{
		std::vector<Ray> rays;
		for( int j = 0; j < 48; ++j ) for( int i = 0; i < 48; ++i ) {
			const Point3 o( -1.3 + 2.6 * ( i + 0.37 ) / 48, -0.9 + 1.8 * ( j + 0.61 ) / 48, 3.0 );
			const Vector3 d( 0.03 * std::sin( 0.7 * i ), 0.02 * std::cos( 0.3 * j ), -1.0 );
			rays.push_back( Ray( o, Vector3Ops::Normalize( d ) ) );
		}
		return rays;
	}

	struct Compare { int rays = 0, hitsA = 0, hitMismatch = 0, rangeNotEqual = 0, normalNotEqual = 0, uvNotEqual = 0, shadowMismatch = 0; double maxRange = 0; };

	Compare CompareHits( const IGeometry& a, const IGeometry& b )
	{
		Compare c;
		for( const Ray& ray : Rays() ) {
			RayIntersectionGeometric ra( ray, nullRasterizerState ), rb( ray, nullRasterizerState );
			a.IntersectRay( ra, true, true, false );
			b.IntersectRay( rb, true, true, false );
			++c.rays;
			if( ra.bHit ) ++c.hitsA;
			if( ra.bHit != rb.bHit ) { ++c.hitMismatch; continue; }
			if( a.IntersectRay_IntersectionOnly( ray, 100.0, true, true ) != b.IntersectRay_IntersectionOnly( ray, 100.0, true, true ) ) ++c.shadowMismatch;
			if( !ra.bHit ) continue;
			if( std::memcmp( &ra.range, &rb.range, sizeof( Scalar ) ) != 0 ) ++c.rangeNotEqual;
			c.maxRange = std::max( c.maxRange, std::fabs( ra.range - rb.range ) );
			if( ra.vNormal.x != rb.vNormal.x || ra.vNormal.y != rb.vNormal.y || ra.vNormal.z != rb.vNormal.z ) ++c.normalNotEqual;
			if( ra.ptCoord.x != rb.ptCoord.x || ra.ptCoord.y != rb.ptCoord.y ) ++c.uvNotEqual;
		}
		return c;
	}

	std::string Describe( const Compare& c )
	{
		char b[256];
		std::snprintf( b, sizeof( b ), "%d rays, %d hits, %d hit / %d any-hit mismatches, %d ranges (max %.3g), %d normals, %d UVs not bit-equal",
			c.rays, c.hitsA, c.hitMismatch, c.shadowMismatch, c.rangeNotEqual, c.maxRange, c.normalNotEqual, c.uvNotEqual );
		return b;
	}

	bool BitEqual( const Compare& c ) { return c.hitMismatch == 0 && c.shadowMismatch == 0 && c.rangeNotEqual == 0 && c.normalNotEqual == 0 && c.uvNotEqual == 0; }

	SimulatedMeshGeometry::Options FaceOptions()
	{
		SimulatedMeshGeometry::Options o;
		o.doubleSided = true;
		o.faceNormals = true;
		return o;
	}

	struct SampleTimeScope
	{
		TimeIndexed::SampleTime previous;
		explicit SampleTimeScope( const double t ) : previous( TimeIndexed::tlsSampleTime ) { TimeIndexed::tlsSampleTime = { t, true }; }
		~SampleTimeScope() { TimeIndexed::tlsSampleTime = previous; }
	};

	//////////////////////////////////////////////////////////////////
	void TestFrames( const fs::path& root, const Fixture& fx )
	{
		std::printf( "T: every frame vs a static mesh; refit only for an unchanged digest\n" );
		std::string error;
		SimulatedMeshGeometry* g = SimulatedMeshGeometry::Create( root.string(), FaceOptions(), error );
		Check( g != nullptr, "T bind", error );
		if( !g ) return;
		const unsigned long long rebuilds0 = g->TopologyRebuilds();
		std::string previousTopology = g->InstalledTopology();
		for( int k = 0; k < fx.count; ++k ) {
			const double t = fx.start + k * fx.dt;
			const unsigned long long before = g->TopologyRebuilds();
			Check( g->PrepareAssetForRender( RenderTimeSupport{ t, t, t }, error, nullptr ) && g->InstalledFrame() == k,
				"T install frame " + std::to_string( k ), error );
			const MeshFrame f = fx.Frame( k );
			const std::string digest = MeshTopologyDigest( static_cast<std::uint32_t>( f.positions.size() / 3 ), f.indices );
			Check( g->InstalledTopology() == digest, "T installed digest is the frame's: " + std::to_string( k ) );
			const bool changed = k > 0 && digest != previousTopology;
			Check( g->TopologyRebuilds() == before + ( changed ? 1 : 0 ),
				"T frame " + std::to_string( k ) + ( changed ? " replaced the topology" : " refit the installed topology" ) );
			previousTopology = digest;
			Check( g->TriangleCount() == f.indices.size() / 3, "T triangle count follows the frame " + std::to_string( k ) );
			TriangleMeshGeometryIndexed* s = Static( Doubles( f.positions ), f.uvSets.empty() ? std::vector<double>() : Doubles( f.uvSets[0].values ), f.indices );
			const Compare c = CompareHits( *g, *s );
			std::printf( "  frame %d (%zu triangles): %s\n", k, f.indices.size() / 3, Describe( c ).c_str() );
			if( f.indices.empty() ) {
				Check( c.hitsA == 0 && c.hitMismatch == 0 && c.shadowMismatch == 0, "T the empty frame has no hits" );
				Check( g->GetArea() == 0.0, "T the empty frame has no area" );
				Point3 p; Vector3 n; Point2 uv;
				g->UniformRandomPoint( &p, &n, &uv, Point3( 0.3, 0.6, 0.9 ) );
				Check( std::isfinite( p.x ) && n.z == 1.0, "T sampling the empty frame answers a finite point" );
				const BoundingBox box = g->GenerateBoundingBox();
				Check( std::isfinite( box.ll.x ) && std::isfinite( box.ur.z ), "T the empty frame has finite bounds" );
			} else {
				Check( c.hitsA > 100 && BitEqual( c ), "T frame " + std::to_string( k ) + " bit-equal to a static mesh", Describe( c ) );
				char areas[96];
				std::snprintf( areas, sizeof( areas ), "%.17g vs %.17g", g->GetArea(), s->GetArea() );
				// ComputeAreasUncertified and the full build's ComputeAreas share the
				// formula; the library's fast-math build may round the running sum
				// differently in the last place.
				Check( std::fabs( g->GetArea() - s->GetArea() ) <= 1e-12 * s->GetArea(),
					"T frame " + std::to_string( k ) + " area equals the static mesh's (to rounding)", areas );
			}
			s->release();
		}
		Check( g->TopologyRebuilds() - rebuilds0 == 5, "T five topology replacements over the seven frames (frame 5 refits)" );
		// Re-preparing the installed frame is a no-op; going back to frame 2 rebuilds again.
		const unsigned long long installs = g->InstallCount();
		const double t6 = fx.start + 6 * fx.dt, t2 = fx.start + 2 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t6, t6, t6 }, error, nullptr ) && g->InstallCount() == installs, "T same frame again: no install" );
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t2, t2, t2 }, error, nullptr ) && g->InstalledFrame() == 2, "T scrub back to frame 2", error );
		g->release();

		// An empty bind frame: a cache whose first frame is the empty one.
		const fs::path emptyFirst = root.parent_path() / "empty_first";
		{
			std::error_code ec;
			fs::remove_all( emptyFirst, ec );
			CacheDescription d;
			d.key = Hex64( 91 ); d.epoch = Hex64( 92 ); d.producer = "m7-topology-fixture"; d.producerVersion = "1";
			d.count = 2; d.interval = 0.25; d.hold = true;
			d.outputs = { { "surface", "mesh.v1", { { "position", "m", "f32x3" } } } };
			CacheWriter w;
			MeshFrame empty, one = fx.Frame( 6 );
			one.uvSets.clear();
			Bytes b0, b1;
			Check( w.Begin( emptyFirst, d, "", false, kBudget, error ) && EncodeMesh( empty, kBudget, b0, error ) &&
				EncodeMesh( one, kBudget, b1, error ) && w.Append( 0, "surface", 0.0, b0, error ) &&
				w.Append( 1, "surface", 0.25, b1, error ) && w.Seal( error ), "T write an empty-first cache", error );
			SimulatedMeshGeometry* e = SimulatedMeshGeometry::Create( emptyFirst.string(), FaceOptions(), error );
			Check( e && e->TriangleCount() == 0 && !e->Hidden(), "T an empty bind frame binds (no triangles)", error );
			if( e ) {
				Check( e->PrepareAssetForRender( RenderTimeSupport{ 0.25, 0.25, 0.25 }, error, nullptr ) &&
					e->TriangleCount() == one.indices.size() / 3, "T the next frame grows from the empty bind frame", error );
				TriangleMeshGeometryIndexed* s = Static( Doubles( one.positions ), {}, one.indices );
				const Compare c = CompareHits( *e, *s );
				Check( c.hitsA > 100 && BitEqual( c ), "T grown frame bit-equal to a static mesh", Describe( c ) );
				s->release();
				e->release();
			}
		}
	}

	//////////////////////////////////////////////////////////////////
	void TestKeys( const fs::path& scratch, const Fixture& fx )
	{
		std::printf( "K: shutter keys on a changed-topology frame\n" );
		std::string error;
		const fs::path root = scratch / "topology";
		SimulatedMeshGeometry* g = SimulatedMeshGeometry::Create( root.string(), FaceOptions(), error );
		Check( g != nullptr, "K bind", error );
		if( !g ) return;
		const double t2 = fx.start + 2 * fx.dt, E = 0.125;
		const RenderTimeSupport support{ t2, t2 - 0.5 * E, t2 + 0.5 * E };
		Check( g->PrepareAssetForRender( support, error, nullptr ) && g->BlurActive() && g->InstalledFrame() == 2,
			"K frame 2 installs with shutter keys (topology replaced)", error );
		const MeshFrame f2 = fx.Frame( 2 );
		const std::vector<double> p = Doubles( f2.positions ), v = Doubles( f2.velocities ), uv = Doubles( f2.uvSets[0].values );
		for( const double fraction : { 0.0, 1.0 } ) {
			std::vector<double> key( p.size() );
			const double offset = ( fraction - 0.5 ) * E;
			for( std::size_t i = 0; i < p.size(); ++i ) key[i] = p[i] + v[i] * offset;
			TriangleMeshGeometryIndexed* s = Static( key, uv, f2.indices );
			SampleTimeScope scope( support.open + fraction * ( support.close - support.open ) );
			const Compare c = CompareHits( *g, *s );
			std::printf( "  fraction %.0f vs static mesh at the key: %s\n", fraction, Describe( c ).c_str() );
			Check( c.hitsA > 100 && c.hitMismatch <= 2 && c.maxRange < 1e-12 && c.uvNotEqual <= c.hitMismatch + 2,
				"K blurred changed-topology frame at a shutter end hits like a static mesh at that key", Describe( c ) );
			s->release();
		}
		g->release();

		// Without velocities: the neighbours (frames 1, 3) have other
		// topologies, so frame 2 gets no keys; frames 4 and 5 share one, so
		// frame 4 does (central / one-sided difference).
		Fixture noVel = fx;
		noVel.velocities = false;
		const fs::path rootNoVel = scratch / "topology_novel";
		Check( WriteCache( rootNoVel, noVel, 31 ), "K write a cache without velocities" );
		SimulatedMeshGeometry* h = SimulatedMeshGeometry::Create( rootNoVel.string(), FaceOptions(), error );
		Check( h != nullptr, "K bind without velocities", error );
		if( h ) {
			Check( h->PrepareAssetForRender( support, error, nullptr ) && h->InstalledFrame() == 2 && !h->BlurActive(),
				"K no keys across a topology change (no vertex correspondence)", error );
			const double t4 = fx.start + 4 * fx.dt;
			Check( h->PrepareAssetForRender( RenderTimeSupport{ t4, t4 - 0.5 * E, t4 + 0.5 * E }, error, nullptr ) &&
				h->InstalledFrame() == 4 && h->BlurActive(), "K keys from a neighbour of the same topology", error );
			h->release();
		}
	}

	//////////////////////////////////////////////////////////////////
	void TestRollback( const fs::path& scratch, const Fixture& fx )
	{
		std::printf( "R: rollback across a topology change; rebind\n" );
		std::string error;
		const fs::path root = scratch / "topology";
		SimulatedMeshGeometry* g = SimulatedMeshGeometry::Create( root.string(), FaceOptions(), error );
		if( !g ) { Check( false, "R bind", error ); return; }
		const double t1 = fx.start + fx.dt, t2 = fx.start + 2 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t1, t1, t1 }, error, nullptr ), "R frame 1", error );
		std::function<void()> undo;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t2, t2, t2 }, error, &undo ) && g->InstalledFrame() == 2 && undo,
			"R frame 2 with an undo", error );
		if( undo ) undo();
		const MeshFrame f1 = fx.Frame( 1 );
		TriangleMeshGeometryIndexed* s1 = Static( Doubles( f1.positions ), Doubles( f1.uvSets[0].values ), f1.indices );
		Compare c = CompareHits( *g, *s1 );
		Check( g->InstalledFrame() == 1 && BitEqual( c ) && c.hitsA > 100, "R the undo restores frame 1's topology exactly", Describe( c ) );
		s1->release();
		// Rebind to a source whose bind frame has another topology (frame 0 vs
		// frame 1 installed): accepted; the next prepare replaces the topology.
		std::unique_ptr<MeshCacheSource> other;
		Check( MeshCacheSource::Open( root, MeshSourceOptions(), other, error ), "R open a second source", error );
		Check( g->RebindSource( other, error ), "R rebind to a source of another bind topology (M7)", error );
		const double t5 = fx.start + 5 * fx.dt;
		Check( g->PrepareAssetForRender( RenderTimeSupport{ t5, t5, t5 }, error, nullptr ) && g->InstalledFrame() == 5, "R prepare after rebind", error );
		const MeshFrame f5 = fx.Frame( 5 );
		TriangleMeshGeometryIndexed* s5 = Static( Doubles( f5.positions ), Doubles( f5.uvSets[0].values ), f5.indices );
		c = CompareHits( *g, *s5 );
		Check( BitEqual( c ) && c.hitsA > 100, "R frame 5 after the rebind bit-equal to a static mesh", Describe( c ) );
		s5->release();
		g->release();
	}

	//////////////////////////////////////////////////////////////////
	//! A triangle soup plus a dense sphere: N triangles.
	void SoupFrame( const std::size_t triangles, const unsigned seed, VerticesListType& p, std::vector<std::uint32_t>& idx )
	{
		p.clear(); idx.clear();
		std::uint64_t s = 0x9e3779b97f4a7c15ull * ( seed + 1 );
		auto rnd = [&s]() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return double( s >> 11 ) * ( 1.0 / 9007199254740992.0 ); };
		// Half a grid surface (shared vertices), half a soup (some coincident centroids).
		const std::size_t half = triangles / 2;
		const int n = std::max( 2, int( std::sqrt( double( half ) / 2.0 ) ) + 1 );
		for( int j = 0; j < n; ++j ) for( int i = 0; i < n; ++i )
			p.push_back( Vertex( double( i ) / n, double( j ) / n, 0.1 * std::sin( 9.0 * i / n ) * std::cos( 7.0 * j / n ) ) );
		for( int j = 0; j + 1 < n && idx.size() / 3 < half; ++j ) for( int i = 0; i + 1 < n && idx.size() / 3 + 1 < half; ++i ) {
			const std::uint32_t a = j * n + i, b = a + 1, c = a + n, d = c + 1;
			idx.insert( idx.end(), { a, b, c, b, d, c } );
		}
		while( idx.size() / 3 < triangles ) {
			const std::uint32_t base = static_cast<std::uint32_t>( p.size() );
			const double cx = rnd(), cy = rnd(), cz = rnd() * 0.5 - 0.25;
			const double e = 0.002 + 0.01 * rnd();
			// Every 97th triangle repeats an earlier centroid exactly.
			const bool repeat = ( idx.size() / 3 ) % 97 == 0 && base > 3;
			const Point3 c0 = repeat ? p[base - 3] : Vertex( cx, cy, cz );
			p.push_back( c0 );
			p.push_back( Vertex( c0.x + e, c0.y, c0.z ) );
			p.push_back( Vertex( c0.x, c0.y + e, c0.z + 0.5 * e ) );
			idx.insert( idx.end(), { base, base + 1, base + 2 } );
		}
	}

	std::vector<char> Serialized( const TriangleMeshGeometryIndexed& g )
	{
		MemoryBuffer* b = new MemoryBuffer();
		g.Serialize( *b );
		std::vector<char> out( b->Pointer(), b->Pointer() + b->Size() );
		b->release();
		return out;
	}

	void TestParallelBuild()
	{
		std::printf( "P: parallel BVH build == serial build\n" );
		const unsigned workers = GlobalThreadPool().NumWorkers();
		for( const std::size_t n : { std::size_t( 1000 ), std::size_t( 300000 ) } ) {
			VerticesListType p;
			std::vector<std::uint32_t> idx;
			SoupFrame( n, 7, p, idx );
			TriangleMeshGeometryIndexed* serial = new TriangleMeshGeometryIndexed( false, true );
			TriangleMeshGeometryIndexed* parallel = new TriangleMeshGeometryIndexed( false, true );
			const auto t0 = std::chrono::steady_clock::now();
			const bool a = serial->ReplaceTopologyLean( p, NormalsListType(), TexCoordsListType(), idx, false );
			const auto t1 = std::chrono::steady_clock::now();
			const bool b = parallel->ReplaceTopologyLean( p, NormalsListType(), TexCoordsListType(), idx, true );
			const auto t2 = std::chrono::steady_clock::now();
			const std::vector<char> sa = Serialized( *serial ), sb = Serialized( *parallel );
			std::printf( "  %zu triangles, %u pool workers: serial %.1f ms, parallel %.1f ms, serialized %zu bytes, %s\n", n, workers,
				std::chrono::duration<double, std::milli>( t1 - t0 ).count(), std::chrono::duration<double, std::milli>( t2 - t1 ).count(),
				sa.size(), sa == sb ? "identical" : "DIFFERENT" );
			Check( a && b && !sa.empty() && sa == sb, "P parallel build serializes identically (nodes, prim order, bounds): " + std::to_string( n ) );
			// A rebuild in place over another list equals a fresh build.
			VerticesListType q;
			std::vector<std::uint32_t> jdx;
			SoupFrame( n / 2 + 17, 11, q, jdx );
			TriangleMeshGeometryIndexed* fresh = new TriangleMeshGeometryIndexed( false, true );
			Check( parallel->ReplaceTopologyLean( q, NormalsListType(), TexCoordsListType(), jdx, true ) &&
				fresh->ReplaceTopologyLean( q, NormalsListType(), TexCoordsListType(), jdx, false ) &&
				Serialized( *parallel ) == Serialized( *fresh ), "P an in-place rebuild equals a fresh build: " + std::to_string( n ) );
			// And the classic build (DoneIndexedTriangles) intersects identically.
			TriangleMeshGeometryIndexed* classic = new TriangleMeshGeometryIndexed( false, true );
			classic->BeginIndexedTriangles();
			classic->AddVertices( q );
			for( std::size_t t = 0; t < jdx.size(); t += 3 ) {
				IndexedTriangle tri;
				for( int k = 0; k < 3; ++k ) { tri.iVertices[k] = tri.iNormals[k] = jdx[t+k]; tri.iCoords[k] = 0; }
				classic->AddIndexedTriangle( tri );
			}
			classic->DoneIndexedTriangles();
			int mismatch = 0;
			for( int r = 0; r < 4000; ++r ) {
				const Ray ray( Point3( ( r % 64 + 0.5 ) / 64, ( r / 64 + 0.5 ) / 64, 2 ), Vector3( 0.01, -0.02, -1 ) );
				RayIntersectionGeometric x( ray, nullRasterizerState ), y( ray, nullRasterizerState );
				parallel->IntersectRay( x, true, true, false );
				classic->IntersectRay( y, true, true, false );
				if( x.bHit != y.bHit || ( x.bHit && std::memcmp( &x.range, &y.range, sizeof( Scalar ) ) != 0 ) ) ++mismatch;
			}
			Check( mismatch == 0, "P the rebuilt mesh hits like the classic build: " + std::to_string( n ), std::to_string( mismatch ) );
			classic->release(); fresh->release(); serial->release(); parallel->release();
		}
	}

	//////////////////////////////////////////////////////////////////
	void TestJob( const fs::path& scratch, const Fixture& fx )
	{
		std::printf( "J: a prepared animation through every frame\n" );
		const fs::path root = scratch / "topology";
		const std::string text = std::string( "RISE ASCII SCENE 7\n\nfilm\n{\n\twidth 8\n\theight 8\n}\n\n" ) +
			"orthographic_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tviewport_scale 4 4\n\texposure 0.1\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"lambertian_material\n{\n\tname m\n\treflectance white\n}\n\n"
			"lambertian_luminaire_material\n{\n\tname lum\n\texitance white\n\tscale 2\n\tmaterial none\n}\n\n"
			"simulated_mesh_geometry\n{\n\tname liquid\n\tcache " + root.string() + "\n\tdouble_sided TRUE\n}\n\n"
			"standard_object\n{\n\tname surface\n\tgeometry liquid\n\tmaterial lum\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 2\n\toidn_denoise FALSE\n\tradiance_map white\n\tradiance_scale 0.5\n\tradiance_background TRUE\n}\n\n";
		const fs::path path = scratch / "topology.RISEscene";
		{ std::ofstream o( path ); o << text; }
		IJobPriv* job = nullptr;
		Check( RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.string().c_str() ), "J scene loads" );
		if( !job ) return;
		SimulatedMeshGeometry* g = dynamic_cast<SimulatedMeshGeometry*>( job->GetGeometries()->GetItem( "liquid" ) );
		Check( g != nullptr, "J the geometry is a SimulatedMeshGeometry" );
		for( int k = 0; g && k < fx.count; ++k ) {
			const double t = fx.start + k * fx.dt;
			Check( job->RasterizeAnimation( t, t + 1.0, 1, false, false ) && g->InstalledFrame() == k,
				"J an emissive changing-topology frame renders: " + std::to_string( k ) );
		}
		safe_release( job );
	}

	//////////////////////////////////////////////////////////////////
	void TestViewport( const fs::path& scratch, const Fixture& fx )
	{
		std::printf( "V: viewport scrub through every frame\n" );
		const std::string text = std::string( "RISE ASCII SCENE 7\n\nfilm\n{\n\twidth 64\n\theight 36\n}\n\n" ) +
			"orthographic_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tviewport_scale 4 2.25\n\texposure 0.05\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"lambertian_material\n{\n\tname m\n\treflectance white\n}\n\n"
			"simulated_mesh_geometry\n{\n\tname liquid\n\tcache " + ( scratch / "topology" ).string() + "\n\tdouble_sided TRUE\n}\n\n"
			"standard_object\n{\n\tname surface\n\tgeometry liquid\n\tmaterial m\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\toidn_denoise FALSE\n\tradiance_map white\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
		const fs::path path = scratch / "viewport.RISEscene";
		{ std::ofstream o( path ); o << text; }
		IJobPriv* job = nullptr;
		IRasterizer* rasterizer = nullptr;
		IRayCaster* preview = nullptr;
		IRayCaster* polish = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job || !job->LoadAsciiSceneViaCst( path.string().c_str() ) ||
			!CreateInteractiveMaterialPreviewPipeline( &rasterizer, &preview, &polish ) ) {
			Check( false, "V scene and viewport pipeline" );
			safe_release( job );
			return;
		}
		SceneEditController* ctrl = new SceneEditController( *job, rasterizer );
		ctrl->Start();
		const auto waitPass = [&]( const std::uint64_t since ) {
			const auto t0 = std::chrono::steady_clock::now();
			while( ctrl->GetCompletedPassCount() <= since ) {
				if( std::chrono::steady_clock::now() - t0 > std::chrono::seconds( 20 ) ) return false;
				std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
			}
			return true;
		};
		Check( waitPass( 0 ), "V a first viewport pass" );
		SimulatedMeshGeometry* g = dynamic_cast<SimulatedMeshGeometry*>( job->GetGeometries()->GetItem( "liquid" ) );
		for( int k = 0; g && k < fx.count; ++k ) {
			const double t = fx.start + k * fx.dt;
			const std::uint64_t since = ctrl->GetCompletedPassCount();
			const bool scrubbed = ctrl->OnTimeScrubBegin() && ctrl->OnTimeScrub( t );
			ctrl->OnTimeScrubEnd();
			const MeshFrame f = fx.Frame( k );
			Check( scrubbed && waitPass( since ) && g->InstalledFrame() == k && g->TriangleCount() == f.indices.size() / 3,
				"V scrub to frame " + std::to_string( k ) + " installs its topology and the viewport renders it" );
		}
		ctrl->Stop();
		delete ctrl;
		rasterizer->release();
		if( preview ) preview->release();
		if( polish ) polish->release();
		safe_release( job );
	}

	//////////////////////////////////////////////////////////////////
	void TestMemory( const fs::path& scratch, const Fixture& fx )
	{
		std::printf( "M: memory over 1,000 frames\n" );
		std::string error;
		SimulatedMeshGeometry* g = SimulatedMeshGeometry::Create( ( scratch / "topology" ).string(), FaceOptions(), error );
		if( !g ) { Check( false, "M bind", error ); return; }
		RayIntersectionGeometric probe( Ray( Point3( 0.01, 0.02, 3 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		auto play = [&]( const int frames ) {
			for( int i = 0; i < frames; ++i ) {
				const double t = fx.start + ( ( i * 3 ) % fx.count ) * fx.dt;	// 0, 3, 6, 2, 5, 1, 4, ...
				g->PrepareAssetForRender( RenderTimeSupport{ t, t, t }, error, nullptr );
				RayIntersectionGeometric ri( probe.ray, nullRasterizerState );
				g->IntersectRay( ri, true, true, false );
			}
		};
		play( 100 );	// warm-up: buffers reach their largest frame
		const double rss0 = ResidentMB();
		const std::size_t table0 = TriangleMeshGeometryIndexed::MailboxTableBytes();
		const unsigned long long rebuilds0 = g->TopologyRebuilds();
		play( 1000 );
		const double rss1 = ResidentMB();
		const std::size_t table1 = TriangleMeshGeometryIndexed::MailboxTableBytes();
		std::printf( "  changing-topology playback, 1,000 installs (%llu rebuilds): RSS %.1f -> %.1f MB, mailbox table %zu -> %zu bytes\n",
			g->TopologyRebuilds() - rebuilds0, rss0, rss1, table0, table1 );
		Check( g->TopologyRebuilds() - rebuilds0 >= 800, "M the playback rebuilt (almost) every frame" );
		Check( table1 == table0 && rss1 - rss0 < 8.0, "M playback in place: flat memory and mailbox table" );
		g->release();

		// 1,000 geometries created, intersected and destroyed (what a reload or a
		// per-frame geometry would do): the recycled ids keep the table bounded.
		const std::size_t entries0 = TriangleMeshGeometryIndexed::MailboxTableEntries();
		const double rssA = ResidentMB();
		VerticesListType p;
		std::vector<std::uint32_t> idx;
		SoupFrame( 5000, 3, p, idx );
		TriangleMeshGeometryIndexed* shared = new TriangleMeshGeometryIndexed( false, true );
		shared->ReplaceTopologyLean( p, NormalsListType(), TexCoordsListType(), idx, false );
		shared->release();
		for( int i = 0; i < 1000; ++i ) {
			// (5,000 triangles: a 20 kB stamp buffer each.)
			TriangleMeshGeometryIndexed* m = new TriangleMeshGeometryIndexed( false, true );
			m->ReplaceTopologyLean( p, NormalsListType(), TexCoordsListType(), idx, false );
			RayIntersectionGeometric ri( Ray( Point3( 0.5, 0.5, 3 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
			m->IntersectRay( ri, true, true, false );
			m->release();
		}
		const std::size_t entries1 = TriangleMeshGeometryIndexed::MailboxTableEntries();
		const double rssB = ResidentMB();
		std::printf( "  1,000 geometries of 5,000 triangles created and destroyed: mailbox entries %zu -> %zu, RSS %.1f -> %.1f MB"
			" (before the fix the table kept one entry and its stamps per geometry ever created)\n", entries0, entries1, rssA, rssB );
		Check( entries1 <= entries0 + 1 && rssB - rssA < 16.0, "M destroyed geometries' mailbox entries are reused (bounded table)" );
	}

	//////////////////////////////////////////////////////////////////
	void Bench( const bool extended )
	{
		std::printf( "bench (not a gate): per-frame rebuild vs refit, %u pool workers\n", GlobalThreadPool().NumWorkers() );
		std::vector<std::size_t> sizes = { 100000, 1000000 };
		if( extended ) sizes.push_back( 5000000 );
		for( const std::size_t n : sizes ) {
			VerticesListType p;
			std::vector<std::uint32_t> idx;
			SoupFrame( n, 5, p, idx );
			NormalsListType none;
			double serial = 1e30, parallel = 1e30, refit = 1e30;
			TriangleMeshGeometryIndexed* m = new TriangleMeshGeometryIndexed( false, true );
			const double rss0 = ResidentMB();
			for( int rep = 0; rep < 3; ++rep ) {
				auto t0 = std::chrono::steady_clock::now();
				m->ReplaceTopologyLean( p, none, TexCoordsListType(), idx, false );
				serial = std::min( serial, std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
				t0 = std::chrono::steady_clock::now();
				m->ReplaceTopologyLean( p, none, TexCoordsListType(), idx, true );
				parallel = std::min( parallel, std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
				t0 = std::chrono::steady_clock::now();
				m->UpdateVerticesLean( p, none, true );
				refit = std::min( refit, std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
			}
			std::printf( "  %8zu triangles (%zu vertices): rebuild serial %.0f ms, parallel %.0f ms (x%.1f), lean refit %.0f ms; RSS %.0f -> %.0f MB\n",
				n, p.size(), serial, parallel, serial / parallel, refit, rss0, ResidentMB() );
			m->release();
		}
	}
}

int Run(int argc, char** argv)
{
	std::setvbuf( stdout, nullptr, _IONBF, 0 );
	bool bench = false, extended = false;
	for( int i = 1; i < argc; ++i ) {
		if( std::strcmp( argv[i], "--bench" ) == 0 ) bench = true;
		if( std::strcmp( argv[i], "--extended" ) == 0 ) extended = true;
	}
	std::printf( "SimulatedMeshTopologyTest (M7 prerequisites)\n" );
	const fs::path scratch = RISE::TestSupport::ScratchRunDir( "rise_simulated_mesh_topology_", "suite" );
	std::error_code ec;
	fs::create_directories( scratch, ec );
	if( bench ) {
		Bench( extended );
	} else {
		Fixture fx;
		Check( WriteCache( scratch / "topology", fx, 21 ), "write the changing-topology cache" );
		TestFrames( scratch / "topology", fx );
		TestKeys( scratch, fx );
		TestRollback( scratch, fx );
		TestParallelBuild();
		TestJob( scratch, fx );
		TestViewport( scratch, fx );
		TestMemory( scratch, fx );
	}
	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "rise_simulated_mesh_topology_" ), ec );
	std::printf( "\n%d passed, %d failed\n", passes, failures );
	return failures == 0 ? 0 : 1;
}

} // namespace Suite_SimulatedMeshTopologyTest

// ============================================================================
//  Sub-suite: SimulatedTransformTest (from SimulatedTransformTest.cpp)
// ============================================================================
namespace Suite_SimulatedTransformTest {
// Simulation M6: `standard_object { transform_source <simulation>.<output>[<body>] }`.
//   A. the object's pose follows a transform.v1 cache (translation + rotation):
//      at frame times exactly, between them to the quarter-interval keys'
//      interpolation; its authored pose is the pose at the first frame.
//   B. a blurred render of the simulated body equals, within noise, the same
//      motion keyframed by `timeline` chunks, and the time average of
//      unblurred renders over the shutter; the blur takes the time-indexed
//      (multi-threaded) path.
//   C. refusals: unknown simulation, an output that is not transform.v1, an
//      unknown body; a missing cache leaves the object authored.


using namespace RISE;
using namespace RISE::Implementation;
namespace fs = std::filesystem;


namespace
{
	int failures = 0;
	unsigned int g_render = 0;
	fs::path g_scratch;
	void Check( const bool ok, const std::string& what, const std::string& detail = "" )
	{
		if( !ok ) { ++failures; std::cout << "  FAIL: " << what << " " << detail << std::endl; }
	}
	std::string Fmt( const char* f, ... )
	{
		char buf[4096];
		va_list ap; va_start( ap, f ); std::vsnprintf( buf, sizeof( buf ), f, ap ); va_end( ap );
		return buf;
	}

	// The motion: x(t) = (-0.8 + 0.8 t, 0, 0), a rotation of 1.2 t rad about z, frames at t = 0, 0.5, ..., 2.
	const double kV = 0.8, kW = 1.2, kInterval = 0.5;
	const int kFrames = 5;
	double X( double t ) { return -0.8 + kV*t; }

	bool WriteCache( const fs::path& root )
	{
		std::error_code ec;
		fs::remove_all( root, ec );
		Simulation::CacheDescription d;
		d.key = std::string( 64, 'a' ); d.epoch = std::string( 64, 'b' );
		d.producer = "m6-transform-fixture"; d.producerVersion = "1";
		d.count = kFrames; d.interval = kInterval;
		d.outputs = { { "bodies", Simulation::TransformCodec, { { "position", "m", "f64x3" } } } };
		Simulation::CacheWriter writer;
		std::string error;
		if( !writer.Begin( root, d, "", false, 64u << 20, error ) ) { std::cout << "  cache: " << error << "\n"; return false; }
		for( int k = 0; k < kFrames; ++k ) {
			const double t = k*kInterval;
			Simulation::TransformFrame f;
			f.time = t;
			Simulation::TransformBody b;
			b.name = "slab";
			b.position = {{ X( t ), 0, 0 }};
			b.orientation = {{ std::cos( 0.5*kW*t ), 0, 0, std::sin( 0.5*kW*t ) }};
			b.velocity = {{ kV, 0, 0 }};
			b.angularVelocity = {{ 0, 0, kW }};
			f.bodies = { b };
			Simulation::Bytes bytes;
			if( !Simulation::EncodeTransforms( f, 64u << 20, bytes, error ) || !writer.Append( k, "bodies", t, bytes, error ) ) return false;
		}
		return writer.Seal( error );
	}

	class Capture : public virtual IRasterizerOutput, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
	protected:
		virtual ~Capture() {}
	public:
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			pixels.resize( img.GetWidth()*img.GetHeight() );
			for( unsigned int y = 0; y < img.GetHeight(); y++ ) for( unsigned int x = 0; x < img.GetWidth(); x++ )
				pixels[y*img.GetWidth() + x] = img.GetPEL( x, y );
		}
	};

	bool Render( const std::string& text, double frameTime, double& mean )
	{
		const fs::path path = g_scratch/"t.RISEscene";
		{ std::ofstream o( path ); o << text; }
		bool ok = false;
		IJobPriv* job = nullptr;
		if( RISE_CreateJobPriv( &job ) && job ) {
			if( job->LoadAsciiSceneViaCst( path.string().c_str() ) ) {
				job->RemoveRasterizerOutputs();
				Capture* cap = new Capture();
				GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "capture" );
				job->GetRasterizer()->AddRasterizerOutput( cap );
				SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( 911u + g_render, 0x3b3u ) );
				std::srand( 911u + g_render++ );
				if( job->RasterizeAnimation( frameTime, frameTime + 1.0, 1, false, false ) && !cap->pixels.empty() ) {
					double sum = 0;
					for( const RISEColor& c : cap->pixels ) sum += ( c.base.r + c.base.g + c.base.b )*c.a/3.0;
					mean = sum/double( cap->pixels.size() );
					ok = true;
				}
				SobolSamplerTestHooks::ValueSalt().store( 0u );
				safe_release( cap );
			}
			safe_release( job );
		}
		return ok;
	}

	std::string Scene( const std::string& body, double exposure )
	{
		return std::string( "RISE ASCII SCENE 7\n\n" ) + "film\n{\n\twidth 24\n\theight 24\n}\n\n" +
			Fmt( "orthographic_camera\n{\n\tlocation 0 0 2\n\tlookat 0 0 0\n\tup 0 1 0\n\tviewport_scale 3 3\n\texposure %g\n}\n\n", exposure ) +
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"uniformcolor_painter\n{\n\tname black\n\tcolor 0 0 0\n}\n\n"
			"lambertian_material\n{\n\tname black_mat\n\treflectance black\n}\n\n"
			"box_geometry\n{\n\tname geo_slab\n\twidth 1.2\n\theight 0.3\n\tdepth 0.1\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n" + body +
			"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\toidn_denoise FALSE\n\tpixel_filter box\n\tradiance_map white\n"
			"\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	}
	std::string Simulated( const fs::path& cache, const char* source = "spin.bodies[slab]" )
	{
		return "simulation_cache\n{\n\tname spin\n\tcache " + cache.string() + "\n}\n\n"
			"standard_object\n{\n\tname slab\n\tgeometry geo_slab\n\tmaterial black_mat\n\tposition -0.8 0 0\n"
			"\ttransform_source " + source + "\n}\n\n";
	}
	// The same motion as `timeline` keyframes (every output time and a quarter interval either side).
	std::string Keyframed()
	{
		std::string s = "standard_object\n{\n\tname slab\n\tgeometry geo_slab\n\tmaterial black_mat\n\tposition -0.8 0 0\n}\n\n";
		for( const char* param : { "position", "orientation" } ) {
			s += Fmt( "timeline\n{\n\telement_type object\n\telement slab\n\tparam %s\n", param );
			for( int k = 0; k < kFrames; ++k ) for( double d : { -0.25*kInterval, 0.0, 0.25*kInterval } ) {
				const double t = k*kInterval + d;
				if( t < 0 || t > ( kFrames - 1 )*kInterval ) continue;
				s += Fmt( "\n\ttime %.17g\n", t );
				s += std::string( param ) == "position" ? Fmt( "\tvalue %.17g 0 0\n", X( t ) ) : Fmt( "\tvalue 0 0 %.17g\n", kW*t*180/3.14159265358979323846 );
			}
			s += "}\n\n";
		}
		return s;
	}
}

int Run()
{
	g_scratch = RISE::TestSupport::ScratchRunDir( "rise_sim_transform_source_", "suite" );
	std::error_code ec;
	fs::create_directories( g_scratch, ec );
	fs::permissions( g_scratch, fs::perms::owner_all, fs::perm_options::replace, ec );
	const fs::path cache = g_scratch/"spin";
	Check( WriteCache( cache ), "write the transform cache" );
	// ---------------------------------------------------------------- A. poses
	{
		const fs::path path = g_scratch/"a.RISEscene";
		{ std::ofstream o( path ); o << Scene( Simulated( cache ), 0 ); }
		IJobPriv* job = nullptr;
		Check( RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.string().c_str() ), "the scene loads" );
		Job* j = job ? dynamic_cast<Job*>( job ) : nullptr;
		if( j ) {
			IAnimator* animator = j->GetScene()->GetAnimator();
			IObject* obj = const_cast<IObjectManager*>( j->GetScene()->GetObjects() )->GetItem( "slab" );
			Check( animator && obj && animator->AreThereAnyKeyframedObjects(), "the simulated transform is keyframed" );
			double worstFrame = 0, worstBetween = 0;
			for( int k = 0; animator && obj && k <= 32; ++k ) {
				const double t = k*2.0/32;
				animator->EvaluateAtTime( t );
				const Matrix4 m = obj->GetFinalTransformMatrix();
				const double c = std::cos( kW*t ), s = std::sin( kW*t );
				const double err = std::max( { std::fabs( m._30 - X( t ) ), std::fabs( m._31 ), std::fabs( m._00 - c ), std::fabs( m._01 - s ),
					std::fabs( m._10 + s ), std::fabs( m._11 - c ) } );
				( std::fabs( std::fmod( t, 0.125 ) ) < 1e-12 ? worstFrame : worstBetween ) =
					std::max( std::fabs( std::fmod( t, 0.125 ) ) < 1e-12 ? worstFrame : worstBetween, err );
			}
			std::cout << "  pose error at the keys " << worstFrame << ", between keys " << worstBetween << "\n";
			Check( worstFrame < 1e-9, "exact pose at frame and quarter-interval times" );
			Check( worstBetween < 2e-3, "pose between keys to the interpolation's error" );
		}
		if( job ) safe_release( job );
	}
	// ---------------------------------------------------------------- B. motion blur
	{
		const double frame = 1.0, shutter = 0.4;
		const unsigned long long before = TimeIndexedFrame::CreatedCount();
		double sim = 0, key = 0;
		const int n = 4;
		bool ok = true;
		for( int r = 0; r < n; ++r ) {
			double a = 0, b = 0;
			ok = ok && Render( Scene( Simulated( cache ), shutter ), frame, a ) && Render( Scene( Keyframed(), shutter ), frame, b );
			sim += a; key += b;
		}
		const unsigned long long indexed = TimeIndexedFrame::CreatedCount() - before;
		sim /= n; key /= n;
		// The time average of unblurred renders over the shutter [frame, frame + shutter].
		double avg = 0;
		const int m = 8;
		for( int k = 0; k < m; ++k ) {
			double x = 0;
			ok = ok && Render( Scene( Simulated( cache ), 0 ), frame + shutter*( k + 0.5 )/m, x );
			avg += x/m;
		}
		std::cout << "  blurred mean: simulated " << sim << ", keyframed " << key << ", time average " << avg <<
			"; time-indexed frames " << indexed << "\n";
		Check( ok, "renders" );
		Check( std::fabs( sim - key ) < 0.01, "the simulated body blurs like the same motion keyframed" );
		Check( std::fabs( sim - avg ) < 0.02, "the blur equals the time average over the shutter" );
		Check( indexed >= 2*n, "blurred frames take the time-indexed (multi-threaded) path" );
	}
	// ---------------------------------------------------------------- C. refusals
	{
		auto loads = [&]( const std::string& body ) {
			const fs::path path = g_scratch/"c.RISEscene";
			{ std::ofstream o( path ); o << Scene( body, 0 ); }
			IJobPriv* job = nullptr;
			const bool ok = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.string().c_str() );
			if( job ) safe_release( job );
			return ok;
		};
		Check( !loads( Simulated( cache, "nope.bodies[slab]" ) ), "an unknown simulation is refused" );
		Check( !loads( Simulated( cache, "spin.bodies[ball]" ) ), "an unknown body is refused" );
		Check( !loads( Simulated( cache, "spin.other[slab]" ) ), "an unknown output is refused" );
		Check( !loads( Simulated( cache, "spin.bodies" ) ), "a malformed source is refused" );
		Check( loads( Simulated( g_scratch/"never_baked" ) ), "a missing cache leaves the object authored" );
	}
	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "rise_sim_transform_source_" ), ec );
	if( failures ) { std::cout << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulatedTransformTest: all checks passed\n";
	return 0;
}

} // namespace Suite_SimulatedTransformTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SimulatedMeshGeometryTest") == 0) {
		++ran;
		std::printf("\n--- [SimulatedMeshGeometryTest] ---\n");
		const int rc = Suite_SimulatedMeshGeometryTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulatedMeshGeometryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulatedMeshBlurTest") == 0) {
		++ran;
		std::printf("\n--- [SimulatedMeshBlurTest] ---\n");
		const int rc = Suite_SimulatedMeshBlurTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulatedMeshBlurTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulatedMeshTopologyTest") == 0) {
		++ran;
		std::printf("\n--- [SimulatedMeshTopologyTest] ---\n");
		const int rc = Suite_SimulatedMeshTopologyTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulatedMeshTopologyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulatedTransformTest") == 0) {
		++ran;
		std::printf("\n--- [SimulatedTransformTest] ---\n");
		const int rc = Suite_SimulatedTransformTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulatedTransformTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SimulatedMeshSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
