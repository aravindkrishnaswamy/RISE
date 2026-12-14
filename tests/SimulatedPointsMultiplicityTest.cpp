//////////////////////////////////////////////////////////////////////
//
//  SimulatedPointsMultiplicityTest.cpp - Phase 3 K_i > 1 super-parcel
//    embers (spec Appendix A §5.2 item 3; the Phase 2 audit's "K_i > 1
//    not covered" gap).
//
//  An ember cloud of N = 8 identical 1400 K embers is written three ways:
//  N single embers of radius r; N/K = 2 super-embers of multiplicity
//  K = 4 with the points.v1 radius sqrt(K) r (dispersed.parcels' char-ember
//  contract, multiplicity_radius area); and the same with a member radius
//  r (multiplicity_radius member) or cbrt(K) r (volume).  Each point is
//  drawn with the cross-section and emitting surface of its K members, so
//
//   1. closed form: the cloud's emitting area (the radiant power of a
//      Lambertian emitter on it is that area times pi L) is N 4 pi r^2
//      in every representation (SimulatedPointsGeometry::GetArea against
//      the sum computed here from the written radii);
//   2. render: the mean image of the directly seen cloud (projected area
//      times L) of the grouped clouds matches the single embers within
//      4 measured standard errors of the ratio, over salted Sobol'
//      replicates (SobolSamplerTestHooks::ValueSalt, as in
//      VolumeWalkStreamReuseTest).  Each super-ember sits at the RMS
//      off-axis distance of its members, so the pinhole's off-axis
//      projection (1 + 1.5 (x^2 + y^2)/d^2 to second order) is the same
//      for both representations; what is left is O(r^2/d^2) ~ 3e-5.
//
//  Red proof (in the test): the member-radius cloud bound WITHOUT the
//  multiplicity attribute draws K times less area and renders at 1/K.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif

#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Geometry/SimulatedPointsGeometry.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/RISE_API.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;

namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}

namespace
{
int passCount = 0, failCount = 0;

void Check( bool condition, const std::string& name )
{
	if( condition ) { ++passCount; std::cout << "  PASS: " << name << std::endl; }
	else { ++failCount; std::cout << "  FAIL: " << name << std::endl; }
}

std::uint32_t PackF32( float v ) { std::uint32_t w = 0; std::memcpy( &w, &v, 4u ); return w; }

constexpr float kRadius = 0.03f;     // one member's radius (m)
constexpr double kK = 4.0;           // members per super-ember
constexpr double kDelta[2] = { 0.15, 0.30 };   // half-sides of the two member squares (m)

struct Ember { double x, y, radius, multiplicity; };

// The two groups: members at the corners of a square of half-side delta; the
// super-ember at the members' RMS distance from the optical axis, sqrt(2) delta,
// on the +x axis for the first group and the -x axis for the second.
std::vector<Ember> Singles()
{
	std::vector<Ember> e;
	for( double d : kDelta )
		for( double sx : { -1.0, 1.0 } ) for( double sy : { -1.0, 1.0 } )
			e.push_back( { sx * d, sy * d, kRadius, 1.0 } );
	return e;
}
std::vector<Ember> Groups( double radiusFactor )
{
	return { { std::sqrt( 2.0 ) * kDelta[0], 0.0, kRadius * radiusFactor, kK },
	         { -std::sqrt( 2.0 ) * kDelta[1], 0.0, kRadius * radiusFactor, kK } };
}

bool WriteCache( const std::filesystem::path& dir, const std::vector<Ember>& embers, bool multiplicity, std::string& err )
{
	CacheDescription d;
	d.key = std::string( 64, 'a' );
	d.epoch = std::string( 64, '1' );
	d.producer = ParcelSolverId;
	d.producerVersion = "1";
	d.firstIndex = 0;
	d.count = 2;
	d.startTime = 0.0;
	d.interval = 1.0 / 24.0;
	d.fidelity = "preview";
	d.outputs.push_back( { "particles", PointsCodec, { { "position", "m", "f32x3" }, { "radius", "m", "f32" } } } );
	CacheWriter w;
	if( !w.Begin( dir, d, "", false, std::size_t( 32 ) << 20, err ) ) return false;
	for( int f = 0; f < 2; ++f ) {
		PointsFrame pf;
		pf.lengthUnits = "m";
		PointAttribute t{ "temperature", "K", 1, {} }, m{ "multiplicity", "1", 1, {} };
		for( std::size_t i = 0; i < embers.size(); ++i ) {
			pf.ids.push_back( i + 1 );
			pf.positions.push_back( PackF32( float( embers[i].x ) ) );
			pf.positions.push_back( PackF32( float( embers[i].y ) ) );
			pf.positions.push_back( PackF32( 0.0f ) );
			pf.radii.push_back( PackF32( float( embers[i].radius ) ) );
			t.values.push_back( PackF32( 1400.0f ) );
			m.values.push_back( PackF32( float( embers[i].multiplicity ) ) );
		}
		if( multiplicity ) pf.attributes.push_back( m );   // attributes sorted by name
		pf.attributes.push_back( t );
		Bytes bytes;
		if( !EncodePoints( pf, std::size_t( 16 ) << 20, bytes, err ) ||
			!w.Append( f, "particles", double( f ) / 24.0, bytes, err ) ) return false;
	}
	return w.Seal( err );
}

// The emitting area SimulatedPointsGeometry draws for a cache.
double DrawnArea( const std::filesystem::path& dir, const char* law, bool bindMultiplicity, std::string& err )
{
	SimulatedPointsGeometry::Options o;
	o.source.output = "particles";
	o.source.colorAttribute = "temperature";
	if( bindMultiplicity ) {
		o.source.multiplicityAttribute = "multiplicity";
		const std::string l = law;
		o.source.multiplicityRadius = l == "member" ? PointsSourceOptions::MultiplicityRadius::Member :
			l == "volume" ? PointsSourceOptions::MultiplicityRadius::Volume : PointsSourceOptions::MultiplicityRadius::Area;
	}
	o.allowAreaLight = true;
	o.areaLightMinTemperatureK = 500;
	o.temperatureAttribute = "temperature";
	SimulatedPointsGeometry* g = SimulatedPointsGeometry::Create( dir.string(), o, err );
	if( !g ) return -1;
	const double area = g->GetArea();
	g->release();
	return area;
}

// The far-field check and the K bound, read straight from the source.
bool SampleMember( const std::filesystem::path& dir, PointsFrameSample& out, std::string& err )
{
	PointsSourceOptions o;
	o.output = "particles";
	o.multiplicityAttribute = "multiplicity";
	o.multiplicityRadius = PointsSourceOptions::MultiplicityRadius::Member;
	std::unique_ptr<PointsCacheSource> source;
	return PointsCacheSource::Open( dir, o, source, err ) && source->Sample( 0.0, 0.0, 0.0, false, out, err );
}

class MeanCapture : public virtual IRasterizerOutput, public virtual Reference
{
public:
	double mean = 0;
	bool got = false, finite = false;
protected:
	virtual ~MeanCapture() {}
public:
	void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
	{
		double sum = 0;
		finite = true;
		for( unsigned int y = 0; y < img.GetHeight(); ++y )
			for( unsigned int x = 0; x < img.GetWidth(); ++x ) {
				const RISEColor c = img.GetPEL( x, y );
				const double a = ( c.base.r + c.base.g + c.base.b ) / 3.0;
				if( !std::isfinite( a ) ) finite = false;
				sum += a;
			}
		mean = sum / ( double( img.GetWidth() ) * double( img.GetHeight() ) );
		got = true;
	}
};

std::string Scene( const std::filesystem::path& cache, const char* multiplicity )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
		"film\n{\n\twidth 64\n\theight 64\n}\n"
		"pinhole_camera\n{\n\tlocation 0 0 -10\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 6\n}\n"
		"simulation_cache\n{\n\tname embers_src\n\tcache " + cache.string() + "\n}\n"
		"simulated_points_geometry\n{\n\tname embers\n\tsource embers_src.particles\n"
		"\tcolor_attribute temperature\n\tallow_area_light TRUE\n\tarea_light_min_temperature_k 500.0\n"
		"\tmotion_blur FALSE\n";
	s += multiplicity;
	s += "}\n"
		"vertex_color_painter\n{\n\tname ember_vc\n\tfallback 0 0 0\n}\n"
		"scalar_painter\n{\n\tname ember_t\n\tpainter ember_vc\n\tchannel R\n}\n"
		"blackbody_painter\n{\n\tname ember_bb\n\ttemperature_painter ember_t\n"
		"\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
		"lambertian_luminaire_material\n{\n\tname ember_mat\n\texitance ember_bb\n\tmaterial none\n\tscale 1.0\n}\n"
		"standard_object\n{\n\tname ember_obj\n\tgeometry embers\n\tmaterial ember_mat\n}\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";
	return s;
}

struct Stats { double mean = 0, sd = 0; int n = 0; bool ok = false; std::vector<double> v; };

Stats Render( const std::filesystem::path& work, const std::string& tag, const std::string& scene, int n )
{
	Stats st;
	const std::filesystem::path path = work / ( tag + ".RISEscene" );
	{ std::ofstream o( path ); o << scene; }
	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job || !job->LoadAsciiSceneViaCst( path.string().c_str() ) ) {
		if( job ) job->release();
		return st;
	}
	job->RemoveRasterizerOutputs();
	MeanCapture* cap = new MeanCapture();
	job->GetRasterizer()->AddRasterizerOutput( cap );
	bool ok = true;
	for( int i = 0; i < n && ok; ++i ) {
		SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( 7000u + unsigned( i ), 0x5u ) );
		cap->got = false;
		ok = job->RasterizeAnimation( 0.0, 0.0, 1, false, false ) && cap->got && cap->finite;
		if( ok ) st.v.push_back( cap->mean );
	}
	SobolSamplerTestHooks::ValueSalt().store( 0u );
	cap->release();
	job->release();
	if( !ok || n < 2 ) return st;
	for( double x : st.v ) st.mean += x;
	st.mean /= n;
	double var = 0;
	for( double x : st.v ) var += ( x - st.mean ) * ( x - st.mean );
	st.sd = std::sqrt( var / ( n - 1 ) );
	st.n = n;
	st.ok = true;
	return st;
}

// Ratio a/b and its standard error from independent replicate sets (delta method).
void Ratio( const Stats& a, const Stats& b, double& ratio, double& se )
{
	ratio = a.mean / b.mean;
	const double ea = a.sd / std::sqrt( double( a.n ) ) / a.mean, eb = b.sd / std::sqrt( double( b.n ) ) / b.mean;
	se = ratio * std::sqrt( ea * ea + eb * eb );
}
}

int main()
{
	std::cout << "SimulatedPointsMultiplicityTest (K_i > 1 super-parcel embers)" << std::endl;
	const std::filesystem::path work = std::filesystem::path( RISE::TestSupport::ScratchRunDir( "rise_points_multiplicity_", "work" ) );
	std::error_code ec;
	std::filesystem::remove_all( work, ec );
	std::filesystem::create_directories( work, ec );
	char trust[256] = {};
	RISE_API_AddTrustedCacheRoot( work.string().c_str(), trust, sizeof( trust ) );
	std::string err;
	const auto singles = Singles();
	const auto area = Groups( std::sqrt( kK ) ), member = Groups( 1.0 ), volume = Groups( std::cbrt( kK ) );
	Check( WriteCache( work / "singles", singles, false, err ) && WriteCache( work / "area", area, true, err ) &&
		WriteCache( work / "member", member, true, err ) && WriteCache( work / "volume", volume, true, err ),
		"write the four ember caches " + err );

	// 1. Closed form: N members of radius r emit from 4 pi r^2 each (float radii as written).
	const double r = double( kRadius );
	const double closed = double( singles.size() ) * 4.0 * 3.14159265358979323846 * r * r;
	const double aSingles = DrawnArea( work / "singles", "area", false, err );
	const double aArea = DrawnArea( work / "area", "area", true, err );
	const double aMember = DrawnArea( work / "member", "member", true, err );
	const double aVolume = DrawnArea( work / "volume", "volume", true, err );
	const double aMemberUnbound = DrawnArea( work / "member", "member", false, err );
	std::cout << "  emitting area (m^2): closed " << closed << " singles " << aSingles << " area " << aArea
	          << " member " << aMember << " volume " << aVolume << " member-unbound " << aMemberUnbound << std::endl;
	// Float32 radii: sqrt(K) r and cbrt(K) r round once each (relative 6e-8), squared.
	Check( std::fabs( aSingles / closed - 1.0 ) < 1e-6, "N single embers emit from N 4 pi r^2" );
	Check( std::fabs( aArea / closed - 1.0 ) < 1e-6, "K = 4 super-embers with the sqrt(K) r points.v1 radius emit from N 4 pi r^2" );
	Check( std::fabs( aMember / closed - 1.0 ) < 1e-6, "K = 4 super-embers with a member radius are drawn at sqrt(K) r" );
	Check( std::fabs( aVolume / closed - 1.0 ) < 1e-6, "K = 4 super-embers with a cbrt(K) r radius are drawn at sqrt(K) r" );
	Check( std::fabs( aMemberUnbound * kK / closed - 1.0 ) < 1e-6,
		"(red proof) without the multiplicity attribute the member-radius cloud emits from N/K of the area" );

	// Regime: the test clouds are far-field (spheres within half the mean spacing); 400 members
	// per sphere overlap their neighbours (warned); K > 1e8 is refused.
	{
		PointsFrameSample sample;
		Check( SampleMember( work / "member", sample, err ) && sample.multiplicityOverlap > 0 && sample.multiplicityOverlap < 1,
			"the grouped test cloud is in the sqrt(K) far-field regime (overlap " + std::to_string( sample.multiplicityOverlap ) + ")" );
		std::vector<Ember> dense = Groups( 1.0 ), huge = Groups( 1.0 );
		for( auto& e : dense ) e.multiplicity = 400.0;
		for( auto& e : huge ) e.multiplicity = 1e9;
		PointsFrameSample denseSample, hugeSample;
		std::string hugeError;
		Check( WriteCache( work / "dense", dense, true, err ) && SampleMember( work / "dense", denseSample, err ) &&
			denseSample.multiplicityOverlap > 1, "spheres that overlap their neighbours are flagged (overlap " +
			std::to_string( denseSample.multiplicityOverlap ) + ")" );
		Check( WriteCache( work / "huge", huge, true, err ) && !SampleMember( work / "huge", hugeSample, hugeError ) &&
			hugeError.find( "K > 1e8" ) != std::string::npos, "a multiplicity above 1e8 is refused: " + hugeError );
	}
	// multiplicity_radius is required: dispersed.parcels publishes cbrt(K) r for liquids and
	// sqrt(K) r for embers, so no default fits both.
	{
		const std::filesystem::path path = work / "no_law.RISEscene";
		{ std::ofstream o( path ); o << Scene( work / "area", "\tmultiplicity_attribute multiplicity\n" ); }
		IJobPriv* job = nullptr;
		const bool loaded = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( path.string().c_str() );
		if( job ) job->release();
		Check( !loaded, "multiplicity_attribute without multiplicity_radius is refused" );
	}

	// 2. Render ratio over salted Sobol' replicates.
	const int n = 16;
	const Stats sSingles = Render( work, "singles", Scene( work / "singles", "" ), n );
	const Stats sArea = Render( work, "area", Scene( work / "area", "\tmultiplicity_attribute multiplicity\n\tmultiplicity_radius area\n" ), n );
	const Stats sMember = Render( work, "member", Scene( work / "member", "\tmultiplicity_attribute multiplicity\n\tmultiplicity_radius member\n" ), n );
	const Stats sUnbound = Render( work, "unbound", Scene( work / "member", "" ), n );
	Check( sSingles.ok && sArea.ok && sMember.ok && sUnbound.ok && sSingles.mean > 0, "the ember clouds render" );
	if( sSingles.ok && sArea.ok && sMember.ok && sUnbound.ok && sSingles.mean > 0 ) {
		double ratio = 0, se = 0;
		Ratio( sArea, sSingles, ratio, se );
		std::cout << "  mean image: singles " << sSingles.mean << " (sd " << sSingles.sd << ") grouped " << sArea.mean
		          << " (sd " << sArea.sd << "); ratio " << ratio << " se " << se << std::endl;
		// The power check needs resolving power: the ratio's se must be well below the 1/K
		// a missing multiplicity would cause.
		Check( se < 0.01, "the render ratio resolves 1% (se " + std::to_string( se ) + ")" );
		Check( std::fabs( ratio - 1.0 ) <= 4.0 * se + 1e-4,
			"N/K super-embers of multiplicity K render the radiant power of N single embers (within 4 se)" );
		bool same = sMember.v.size() == sArea.v.size();
		for( std::size_t i = 0; same && i < sArea.v.size(); ++i ) same = sMember.v[i] == sArea.v[i];
		Check( same, "member-radius and points.v1-radius super-embers render bit-identically" );
		double unboundRatio = 0, unboundSe = 0;
		Ratio( sUnbound, sSingles, unboundRatio, unboundSe );
		std::cout << "  unbound multiplicity ratio " << unboundRatio << " (1/K = " << 1.0 / kK << ")" << std::endl;
		Check( std::fabs( unboundRatio - 1.0 / kK ) <= 4.0 * unboundSe + 1e-3,
			"(red proof) the member-radius cloud without multiplicity renders at 1/K" );
	}
	std::filesystem::remove_all( work, ec );
	std::cout << "SimulatedPointsMultiplicityTest: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount ? 1 : 0;
}
