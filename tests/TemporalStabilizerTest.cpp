//////////////////////////////////////////////////////////////////////
//
//  TemporalStabilizerTest.cpp - Animation-frame sample patterns and
//    temporal stabilisation (docs/RENDERING_INTEGRATORS.md,
//    "Animation frames").
//
//  A. TemporalStabilizer on synthetic buffers:
//     A1 the first frame of a sequence passes through unchanged;
//     A2 a static noisy pixel field: the temporal std of the output is
//        at most 0.4x the input's once the history has filled, and the
//        mean is preserved;
//     A3 a step change (2x brighter) is followed at once (colour gate);
//     A4 a turned normal (30 deg) resets that pixel and its 3x3
//        neighbourhood (geometry gate + erosion), the rest keep history;
//     A5 a new sequence serial or a skipped frame starts over;
//     A6 a non-finite input never leaks into the history of its
//        neighbours, and the call is bit-deterministic;
//     A7 a block sliding behind a static glass pane (guides that never
//        change) leaves no trail of its edges where it has passed, and
//        the untouched rows still average their noise;
//     A8 a moving volumetric orange flame and soft blue smoke over a
//        static floor (`guidesBlind = true`, representing participating
//        media) leave no ghost trail while untouched static floor pixels
//        still average their noise;
//     A9 a moving plume over background miss pixels (zero albedo and
//        normal, `guidesBlind = false`) leaves no ghost trail.
//  B. End to end through IJob on a small static scene (PT, OIDN):
//     B1 a still render with the temporal animation_options matches a
//        plain still (statistically: stills draw libc rand() tile seeds);
//     B2 an animation renders bit-identically twice, with different
//        std::srand states (the frame seed policy owns the seeds);
//     B3 sample_seed fixed (the default) repeats a static scene's frames
//        exactly; sample_seed frame gives each frame its own noise;
//     B4 flicker gate: on the static scene with sample_seed frame, the
//        frame-to-frame RMS change of the denoised frames with
//        temporal_filter smooth is at most 0.6x that of temporal_filter
//        none (the measured ratio is printed).
//
//  OIDN-DENOISED-OK: the temporal filter acts on denoised frames; part B
//  measures exactly those (B1 / B3 compare the pre-denoise frames).
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 28, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cmath>
#include <iostream>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif

#include "../src/Library/Interfaces/IJob.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Rendering/TemporalStabilizer.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAILED: " << testName << std::endl;
	}
}

namespace
{
	//////////////////////////////////////////////////////////////////
	// A. Synthetic buffers
	//////////////////////////////////////////////////////////////////

	// Deterministic noise in [-1, 1).
	struct Lcg
	{
		uint64_t s;
		explicit Lcg( uint64_t seed ) : s( seed * 0x9E3779B97F4A7C15ull + 1 ) {}
		double Next()
		{
			s = s * 6364136223846793005ull + 1442695040888963407ull;
			return double( s >> 11 ) * ( 2.0 / 9007199254740992.0 ) - 1.0;
		}
	};

	const unsigned int W = 24, H = 16;
	const size_t N = size_t( W ) * H;

	std::vector<float> Constant( float v )
	{
		return std::vector<float>( 3 * N, v );
	}

	std::vector<float> Normals( float nx, float ny, float nz )
	{
		std::vector<float> n( 3 * N );
		for( size_t p = 0; p < N; ++p ) { n[3*p] = nx; n[3*p+1] = ny; n[3*p+2] = nz; }
		return n;
	}

	// One stabilizer frame where the noisy frame is also its own estimate
	// (the Smooth arrangement): returns the output.
	std::vector<float> Step( TemporalStabilizer& ts, uint64_t seq, unsigned int frame,
		std::vector<float> rgb, const std::vector<float>& albedo, const std::vector<float>& normal,
		const TemporalStabilizer::Settings& settings )
	{
		ts.BeginFrame( seq, frame, W, H, rgb.data(), albedo.data(), normal.data(), settings );
		ts.Accumulate( rgb.data() );
		ts.SetReference( rgb.data() );
		return rgb;
	}

	void TestSynthetic()
	{
		std::cout << "A. TemporalStabilizer on synthetic buffers" << std::endl;
		TemporalStabilizer::Settings settings;
		settings.historyFrames = 8;
		settings.tolerance = 0.1f;
		const std::vector<float> albedo = Constant( 0.5f );
		const std::vector<float> normal = Normals( 0, 0, 1 );

		// A1: pass-through on the first frame.
		{
			TemporalStabilizer ts;
			std::vector<float> in( 3 * N );
			Lcg rng( 1 );
			for( float& v : in ) v = float( 1.0 + 0.5 * rng.Next() );
			const std::vector<float> out = Step( ts, 1, 0, in, albedo, normal, settings );
			Check( out == in && !ts.Stats().hadHistory, "A1 first frame passes through" );
		}

		// A2: static field with 3 % noise.
		{
			TemporalStabilizer ts;
			Lcg rng( 2 );
			const int frames = 40;
			std::vector<std::vector<float>> ins, outs;
			for( int f = 0; f < frames; ++f ) {
				std::vector<float> in( 3 * N );
				for( float& v : in ) v = float( 1.0 + 0.03 * rng.Next() );
				ins.push_back( in );
				outs.push_back( Step( ts, 7, unsigned( f ), in, albedo, normal, settings ) );
			}
			// Temporal std over frames 20..39, averaged over pixels/channels.
			double varIn = 0, varOut = 0, meanOut = 0;
			for( size_t k = 0; k < 3 * N; ++k ) {
				double mi = 0, mo = 0;
				for( int f = 20; f < frames; ++f ) { mi += ins[f][k]; mo += outs[f][k]; }
				mi /= 20; mo /= 20;
				meanOut += mo;
				for( int f = 20; f < frames; ++f ) {
					varIn += ( ins[f][k] - mi ) * ( ins[f][k] - mi );
					varOut += ( outs[f][k] - mo ) * ( outs[f][k] - mo );
				}
			}
			meanOut /= double( 3 * N );
			const double ratio = std::sqrt( varOut / varIn );
			std::printf( "  A2 static field: output/input temporal std = %.3f, mean %.4f, history %.2f frames\n",
				ratio, meanOut, ts.Stats().meanHistory );
			Check( ratio <= 0.4, "A2 static noise is reduced to <= 0.4x" );
			Check( std::fabs( meanOut - 1.0 ) < 0.005, "A2 static mean is preserved" );
			Check( ts.Stats().meanHistory > 7.5, "A2 history fills to the cap" );
		}

		// A3: a 2x step after a filled history is followed at once.
		{
			TemporalStabilizer ts;
			for( unsigned int f = 0; f < 12; ++f ) Step( ts, 3, f, Constant( 1.0f ), albedo, normal, settings );
			const std::vector<float> out = Step( ts, 3, 12, Constant( 2.0f ), albedo, normal, settings );
			double maxErr = 0;
			for( float v : out ) maxErr = std::max( maxErr, std::fabs( double( v ) - 2.0 ) );
			Check( maxErr < 1e-6, "A3 a 2x step passes the colour gate closed (no lag)" );
		}

		// A4: one pixel's normal turns 30 degrees.
		{
			TemporalStabilizer ts;
			for( unsigned int f = 0; f < 12; ++f ) Step( ts, 4, f, Constant( 1.0f ), albedo, normal, settings );
			std::vector<float> turned = normal;
			const unsigned int cx = 10, cy = 8;
			const size_t c = size_t( cy ) * W + cx;
			turned[3*c] = 0.5f; turned[3*c+1] = 0.0f; turned[3*c+2] = 0.8660254f;
			// 5 % brighter: inside the colour tolerance, so only geometry gates.
			const std::vector<float> in = Constant( 1.05f );
			const std::vector<float> out = Step( ts, 4, 12, in, albedo, turned, settings );
			bool neighbourhoodReset = true, restKept = true;
			for( unsigned int y = 0; y < H; ++y ) for( unsigned int x = 0; x < W; ++x ) {
				const size_t p = size_t( y ) * W + x;
				const bool near = ( x + 1 >= cx && x <= cx + 1 && y + 1 >= cy && y <= cy + 1 );
				if( near && std::fabs( out[3*p] - 1.05f ) > 1e-6f ) neighbourhoodReset = false;
				if( !near && !( out[3*p] < 1.02f ) ) restKept = false;
			}
			Check( neighbourhoodReset, "A4 a turned normal resets its 3x3 neighbourhood" );
			Check( restKept, "A4 the rest of the image keeps its history" );
		}

		// A5: new serial / skipped frame start over.
		{
			TemporalStabilizer ts;
			for( unsigned int f = 0; f < 6; ++f ) Step( ts, 5, f, Constant( 1.0f ), albedo, normal, settings );
			Check( ts.Continues( 5, 6, W, H ), "A5 the next frame continues" );
			Check( !ts.Continues( 6, 6, W, H ), "A5 another sequence does not" );
			Check( !ts.Continues( 5, 8, W, H ), "A5 a skipped frame does not" );
			Check( !ts.Continues( 5, 6, W + 1, H ), "A5 another size does not" );
			Step( ts, 5, 8, Constant( 1.05f ), albedo, normal, settings );
			Check( !ts.Stats().hadHistory, "A5 a skipped frame renders without history" );
		}

		// A6: a NaN pixel stays local; determinism.
		{
			TemporalStabilizer ts1, ts2;
			std::vector<float> o1, o2;
			for( unsigned int f = 0; f < 10; ++f ) {
				std::vector<float> in( 3 * N );
				Lcg rng( 100 + f );
				for( float& v : in ) v = float( 1.0 + 0.03 * rng.Next() );
				if( f == 5 ) in[3*( 5*W + 5 )] = std::nanf( "" );
				o1 = Step( ts1, 9, f, in, albedo, normal, settings );
				o2 = Step( ts2, 9, f, in, albedo, normal, settings );
			}
			bool finite = true;
			for( float v : o1 ) if( !std::isfinite( v ) ) finite = false;
			bool same = o1.size() == o2.size();
			for( size_t k = 0; same && k < o1.size(); ++k ) same = ( o1[k] == o2[k] );
			Check( finite, "A6 a NaN input does not persist in the history" );
			Check( same, "A6 bit-deterministic" );
		}

		// A7: a dark block slides across a grey background behind a static
		// glass pane.  The guides describe the pane (white albedo, one
		// normal) in every frame, so only the colour gate can see the
		// motion.  Where the block has left, the output must be the
		// background again: no trail of its antialiased edges (the comb of
		// lines the box-filtered colour gate used to leave), while the rows
		// it never touched still average their noise.
		for( const double speed : { 2.6, 4.7 } ) {
			const unsigned int bw = 64, bh = 16;
			const size_t bn = size_t( bw ) * bh;
			const std::vector<float> glassAlbedo( 3 * bn, 1.0f );
			std::vector<float> glassNormal( 3 * bn, 0.0f );
			for( size_t p = 0; p < bn; ++p ) glassNormal[3*p+2] = 1.0f;
			const float bg = 0.5f, block = 0.12f;
			const double width = 10.0, startX = 50.0;
			const unsigned int rowTop = 4, rowBottom = 12;		// block rows [rowTop, rowBottom)
			TemporalStabilizer ts;
			Lcg rng( 71 );
			std::vector<char> everCovered( bn, 0 );
			double worstTrail = 0;
			std::vector<std::vector<float>> staticIn, staticOut;	// row 0 over the run
			for( unsigned int f = 0; ; ++f ) {
				const double left = startX - speed * f;
				if( left + width < 2.0 ) break;
				std::vector<float> rgb( 3 * bn );
				std::vector<char> covered( bn, 0 );
				for( unsigned int y = 0; y < bh; ++y ) for( unsigned int x = 0; x < bw; ++x ) {
					const size_t p = size_t( y ) * bw + x;
					double c = 0;
					if( y >= rowTop && y < rowBottom ) {
						c = std::min( double( x + 1 ), left + width ) - std::max( double( x ), left );
						c = std::min( 1.0, std::max( 0.0, c ) );
					}
					covered[p] = c > 0;
					const float v = float( ( 1.0 - c ) * bg + c * block ) * float( 1.0 + 0.01 * rng.Next() );
					rgb[3*p] = rgb[3*p+1] = rgb[3*p+2] = v;
				}
				staticIn.push_back( std::vector<float>( rgb.begin(), rgb.begin() + 3 * bw ) );
				ts.BeginFrame( 11, f, bw, bh, rgb.data(), glassAlbedo.data(), glassNormal.data(), settings );
				ts.Accumulate( rgb.data() );
				ts.SetReference( rgb.data() );
				staticOut.push_back( std::vector<float>( rgb.begin(), rgb.begin() + 3 * bw ) );
				for( size_t p = 0; p < bn; ++p ) {
					if( !covered[p] && everCovered[p] ) {
						worstTrail = std::max( worstTrail, double( std::fabs( rgb[3*p] - bg ) ) / bg );
					}
					if( covered[p] ) everCovered[p] = 1;
				}
			}
			double varIn = 0, varOut = 0;
			const size_t frames = staticIn.size();
			for( size_t k = 0; k < 3 * size_t( bw ); ++k ) {
				double mi = 0, mo = 0;
				for( size_t f = 8; f < frames; ++f ) { mi += staticIn[f][k]; mo += staticOut[f][k]; }
				mi /= double( frames - 8 ); mo /= double( frames - 8 );
				for( size_t f = 8; f < frames; ++f ) {
					varIn += ( staticIn[f][k] - mi ) * ( staticIn[f][k] - mi );
					varOut += ( staticOut[f][k] - mo ) * ( staticOut[f][k] - mo );
				}
			}
			const double ratio = varIn > 0 ? std::sqrt( varOut / varIn ) : 1.0;
			std::printf( "  A7 block behind glass at %.1f px/frame: worst trail %.3f of the background, static rows std ratio %.3f\n",
				speed, worstTrail, ratio );
			Check( worstTrail < 0.05, "A7 a block moving behind a static glass pane leaves no trail" );
			Check( ratio <= 0.5, "A7 the static rows still average their noise" );
		}

		// A8: moving volumetric orange flame and soft blue smoke gradient over a
		// static diffuse floor (`guidesBlind = true`, representing participating
		// media whose first-hit AOV guides stay put on the floor/sky behind).
		// Both the sharp flickering flame and soft moving smoke must stay free of
		// ghost trails, while untouched static floor pixels still average noise.
		{
			const unsigned int vw = 64, vh = 32;
			const size_t vn = size_t( vw ) * vh;
			std::vector<float> staticAlbedo( 3 * vn, 0.0f ), staticNormal( 3 * vn, 0.0f );
			for( unsigned int y = vh / 2; y < vh; ++y ) for( unsigned int x = 0; x < vw; ++x ) {
				const size_t p = size_t( y ) * vw + x;
				staticAlbedo[3*p] = 0.05f; staticAlbedo[3*p+1] = 0.045f; staticAlbedo[3*p+2] = 0.04f;
				staticNormal[3*p+2] = 1.0f;
			}
			TemporalStabilizer::Settings medSettings = settings;
			medSettings.guidesBlind = true;
			TemporalStabilizer ts;
			Lcg rng( 83 );
			double worstFlameErr = 0.0, worstSmokeErr = 0.0;
			std::vector<std::vector<float>> floorIn, floorOut;
			for( unsigned int f = 0; f < 16; ++f ) {
				std::vector<float> rgb( 3 * vn, 0.0f ), refClean( 3 * vn, 0.0f );
				const double fx = 16.0 + 2.4 * f;	// moving orange flame tongue
				const double sy = 14.0 - 0.8 * f;	// rising soft blue smoke band
				for( unsigned int y = 0; y < vh; ++y ) for( unsigned int x = 0; x < vw; ++x ) {
					const size_t p = size_t( y ) * vw + x;
					float r = 0.0f, g = 0.0f, b = 0.0f;
					if( y >= vh / 2 ) {
						r = 0.0030f; g = 0.0028f; b = 0.0025f;
					}
					// Flickering orange flame over floor (rows 18..28)
					if( y >= 18 && y <= 28 ) {
						const double dx = double( x ) - fx;
						const double prof = std::exp( -( dx * dx ) / 6.0 );
						r += float( 0.25 * prof );
						g += float( 0.05 * prof );
						b += float( 0.002 * prof );
					}
					// Soft rising blue smoke over sky (rows 0..15)
					if( y < 16 ) {
						const double dy = double( y ) - sy;
						const double prof = std::exp( -( dy * dy ) / 10.0 );
						r += float( 0.006 * prof );
						g += float( 0.009 * prof );
						b += float( 0.015 * prof );
					}
					refClean[3*p] = r; refClean[3*p+1] = g; refClean[3*p+2] = b;
					const float nscale = float( 1.0 + 0.015 * rng.Next() );
					rgb[3*p] = r * nscale; rgb[3*p+1] = g * nscale; rgb[3*p+2] = b * nscale;
				}
				// Untouched static floor corner (x < 8, y >= 24)
				std::vector<float> fIn, fOut;
				for( unsigned int y = 24; y < vh; ++y ) for( unsigned int x = 0; x < 8; ++x ) {
					const size_t p = size_t( y ) * vw + x;
					fIn.push_back( rgb[3*p] );
				}
				ts.BeginFrame( 12, f, vw, vh, rgb.data(), staticAlbedo.data(), staticNormal.data(), medSettings );
				ts.Accumulate( rgb.data() );
				ts.SetReference( rgb.data() );
				for( unsigned int y = 24; y < vh; ++y ) for( unsigned int x = 0; x < 8; ++x ) {
					const size_t p = size_t( y ) * vw + x;
					fOut.push_back( rgb[3*p] );
				}
				floorIn.push_back( std::move( fIn ) );
				floorOut.push_back( std::move( fOut ) );
				if( f >= 6 ) {
					for( unsigned int y = 18; y <= 28; ++y ) for( unsigned int x = 10; x < vw - 2; ++x ) {
						const size_t p = size_t( y ) * vw + x;
						// Check wake behind moving flame (at least 4 px behind center)
						if( double( x ) < fx - 4.0 ) {
							worstFlameErr = std::max( worstFlameErr,
								double( std::fabs( rgb[3*p] - refClean[3*p] ) ) / 0.25 );
						}
					}
					for( unsigned int y = 0; y < 16; ++y ) for( unsigned int x = 8; x < vw - 8; ++x ) {
						const size_t p = size_t( y ) * vw + x;
						worstSmokeErr = std::max( worstSmokeErr,
							double( std::fabs( rgb[3*p+2] - refClean[3*p+2] ) ) / 0.015 );
					}
				}
			}
			double varIn = 0.0, varOut = 0.0;
			const size_t nFloor = floorIn[0].size();
			for( size_t k = 0; k < nFloor; ++k ) {
				double mi = 0.0, mo = 0.0;
				for( size_t f = 8; f < floorIn.size(); ++f ) { mi += floorIn[f][k]; mo += floorOut[f][k]; }
				mi /= double( floorIn.size() - 8 ); mo /= double( floorIn.size() - 8 );
				for( size_t f = 8; f < floorIn.size(); ++f ) {
					varIn += ( floorIn[f][k] - mi ) * ( floorIn[f][k] - mi );
					varOut += ( floorOut[f][k] - mo ) * ( floorOut[f][k] - mo );
				}
			}
			const double floorRatio = varIn > 0.0 ? std::sqrt( varOut / varIn ) : 1.0;
			std::printf( "  A8 volumetric flame+smoke (guidesBlind): worst flame wake %.4f, worst smoke err %.4f, static floor std ratio %.3f\n",
				worstFlameErr, worstSmokeErr, floorRatio );
			Check( worstFlameErr < 0.05, "A8 moving volumetric flame leaves no ghost wake with guidesBlind" );
			Check( worstSmokeErr < 0.25, "A8 moving soft blue smoke gradient stays free of severe ghosting" );
			Check( floorRatio <= 0.5, "A8 untouched static floor pixels still average their noise" );
		}

		// A9: moving plume over background miss pixels (zero albedo and zero normal,
		// guidesBlind = false) must still trigger blind-guide protection with no trail.
		{
			const unsigned int mw = 48, mh = 16;
			const size_t mn = size_t( mw ) * mh;
			const std::vector<float> zeroAlbedo( 3 * mn, 0.0f );
			const std::vector<float> zeroNormal( 3 * mn, 0.0f );
			TemporalStabilizer ts;
			double worstTrail = 0.0;
			for( unsigned int f = 0; f < 12; ++f ) {
				std::vector<float> rgb( 3 * mn, 0.0f );
				const double cx = 8.0 + 3.0 * f;
				for( unsigned int y = 4; y < 12; ++y ) for( unsigned int x = 0; x < mw; ++x ) {
					const size_t p = size_t( y ) * mw + x;
					const double dx = double( x ) - cx;
					const float v = float( 0.20 * std::exp( -( dx * dx ) / 4.0 ) );
					rgb[3*p] = v; rgb[3*p+1] = 0.4f * v; rgb[3*p+2] = 0.05f * v;
				}
				std::vector<float> clean = rgb;
				ts.BeginFrame( 13, f, mw, mh, rgb.data(), zeroAlbedo.data(), zeroNormal.data(), settings );
				ts.Accumulate( rgb.data() );
				ts.SetReference( rgb.data() );
				if( f >= 4 ) {
					for( unsigned int y = 4; y < 12; ++y ) for( unsigned int x = 0; x < mw; ++x ) {
						if( double( x ) < cx - 5.0 ) {
							const size_t p = size_t( y ) * mw + x;
							worstTrail = std::max( worstTrail, double( std::fabs( rgb[3*p] - clean[3*p] ) ) / 0.20 );
						}
					}
				}
			}
			std::printf( "  A9 moving plume over miss pixels: worst trail %.4f\n", worstTrail );
			Check( worstTrail < 0.03, "A9 moving plume over zero-albedo/zero-normal miss pixels leaves no trail" );
		}
	}

	//////////////////////////////////////////////////////////////////
	// B. End to end
	//////////////////////////////////////////////////////////////////

	struct Frame
	{
		std::vector<double> rgb;	// linear, W*H*3
	};

	class CapturingOutput
		: public virtual IRasterizerOutput
		, public virtual Reference
	{
	public:
		std::map<unsigned int, Frame> raw;
		std::map<unsigned int, Frame> final;

	protected:
		virtual ~CapturingOutput() {}

		static Frame Grab( const IRasterImage& img )
		{
			Frame f;
			const unsigned int w = img.GetWidth(), h = img.GetHeight();
			f.rgb.resize( size_t( w ) * h * 3 );
			for( unsigned int y = 0; y < h; ++y ) for( unsigned int x = 0; x < w; ++x ) {
				const RISEColor c = img.GetPEL( x, y );
				const size_t p = ( size_t( y ) * w + x ) * 3;
				f.rgb[p] = c.base.r; f.rgb[p+1] = c.base.g; f.rgb[p+2] = c.base.b;
			}
			return f;
		}

	public:
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int frame ) override
		{
			final[frame] = Grab( img );
		}
		void OutputPreDenoisedImage( const IRasterImage& img, const Rect*, const unsigned int frame ) override
		{
			raw[frame] = Grab( img );
		}
	};

	// A small static scene: a diffuse floor and back wall, a glossy sphere,
	// one small area light (so 16 spp leaves visible noise for OIDN).
	std::string Scene( const std::string& animationExtra )
	{
		std::string s = "RISE ASCII SCENE 7\n\n";
		s += "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		s += "pathtracing_pel_rasterizer\n{\n\tsamples 16\n\toidn_denoise TRUE\n\toidn_device cpu\n}\n\n";
		s += "film\n{\n\twidth 48\n\theight 32\n}\n\n";
		s += "animation_options\n{\n\ttime_start 0\n\ttime_end 1\n\tnum_frames 10\n" + animationExtra + "}\n\n";
		s += "pinhole_camera\n{\n\tlocation 0 1 4\n\tlookat 0 0.5 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n";
		s += "uniformcolor_painter\n{\n\tname pnt_grey\n\tcolor 0.6 0.6 0.6\n}\n\n";
		s += "uniformcolor_painter\n{\n\tname pnt_red\n\tcolor 0.7 0.1 0.1\n}\n\n";
		s += "lambertian_material\n{\n\tname mat_grey\n\treflectance pnt_grey\n}\n\n";
		s += "lambertian_material\n{\n\tname mat_red\n\treflectance pnt_red\n}\n\n";
		s += "clippedplane_geometry\n{\n\tname floor\n\tpta -3 0 -3\n\tptb 3 0 -3\n\tptc 3 0 3\n\tptd -3 0 3\n}\n\n";
		s += "standard_object\n{\n\tname obj_floor\n\tgeometry floor\n\tmaterial mat_grey\n}\n\n";
		s += "clippedplane_geometry\n{\n\tname wall\n\tpta -3 0 -1.5\n\tptb 3 0 -1.5\n\tptc 3 3 -1.5\n\tptd -3 3 -1.5\n}\n\n";
		s += "standard_object\n{\n\tname obj_wall\n\tgeometry wall\n\tmaterial mat_grey\n}\n\n";
		s += "sphere_geometry\n{\n\tname ball\n\tradius 0.5\n}\n\n";
		s += "standard_object\n{\n\tname obj_ball\n\tgeometry ball\n\tmaterial mat_red\n\tposition 0 0.5 0\n}\n\n";
		s += "rect_light\n{\n\tname key\n\tcenter -1.0 2.5 0.5\n\tsize 0.3 0.3\n\tfacing 0.4 -1 -0.2\n\tcolor 1 1 1\n\texitance 60\n}\n\n";
		return s;
	}

	std::string WriteScene( const std::string& text, const std::string& tag )
	{
		char path[1024];
		std::snprintf( path, sizeof(path), "%s/temporal_%s_%d.RISEscene",
			RISE::TestSupport::ScratchBaseDir().c_str(), tag.c_str(), static_cast<int>( ::getpid() ) );
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return std::string();
		ofs << text;
		return std::string( path );
	}

	struct Run
	{
		bool ok = false;
		std::map<unsigned int, Frame> raw, final;
	};

	// frames == 0: a still (IJob::Rasterize); otherwise the scene's animation.
	Run Render( const std::string& path, unsigned int srandSeed, bool animation )
	{
		Run r;
		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return r;
		if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
			safe_release( pJob );
			return r;
		}
		pJob->RemoveRasterizerOutputs();
		CapturingOutput* pCap = new CapturingOutput();
		GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( pCap );
		std::srand( srandSeed );
		r.ok = animation ? pJob->RasterizeAnimationUsingOptions() : pJob->Rasterize();
		r.raw = pCap->raw;
		r.final = pCap->final;
		safe_release( pCap );
		safe_release( pJob );
		return r;
	}

	bool Identical( const Frame& a, const Frame& b )
	{
		return a.rgb.size() == b.rgb.size() && !a.rgb.empty() && a.rgb == b.rgb;
	}

	double RmsDiff( const Frame& a, const Frame& b )
	{
		double s = 0;
		for( size_t k = 0; k < a.rgb.size(); ++k ) {
			const double d = a.rgb[k] - b.rgb[k];
			s += d * d;
		}
		return std::sqrt( s / double( a.rgb.empty() ? 1 : a.rgb.size() ) );
	}

	// Mean frame-to-frame RMS change over frames [from, last].
	double Flicker( const std::map<unsigned int, Frame>& f, unsigned int from )
	{
		double s = 0;
		int n = 0;
		for( auto it = f.find( from ); it != f.end(); ++it ) {
			auto next = std::next( it );
			if( next == f.end() ) break;
			s += RmsDiff( it->second, next->second );
			++n;
		}
		return n ? s / n : 0;
	}

	void TestEndToEnd()
	{
		std::cout << "B. End to end (static scene, PT + OIDN)" << std::endl;
		const std::string plain = WriteScene( Scene( "" ), "plain" );
		const std::string frameAcc = WriteScene( Scene( "\tsample_seed frame\n\ttemporal_filter smooth\n" ), "smooth" );
		const std::string frameNone = WriteScene( Scene( "\tsample_seed frame\n\ttemporal_filter none\n" ), "none" );
		const std::string fixedNone = WriteScene( Scene( "\ttemporal_frames 8\n" ), "fixed" );	// sample_seed fixed by default

		// B1: stills ignore the temporal options.  A still's tile seeds come
		// from libc rand(), which other work in the process also draws, so two
		// stills are not bit-comparable; compare statistically instead: the
		// still with the options differs from a plain still no more than two
		// plain stills differ from each other (TemporalSampleSeed is the
		// identity at salt 0, the code-level guarantee).
		{
			const Run a = Render( plain, 1234u, false );
			const Run b = Render( frameAcc, 1234u, false );
			const Run c = Render( plain, 1234u, false );
			const bool have = a.ok && b.ok && c.ok && a.raw.count( 0 ) && b.raw.count( 0 ) && c.raw.count( 0 );
			const double same = have ? RmsDiff( a.raw.at( 0 ), c.raw.at( 0 ) ) : 0;
			const double opts = have ? RmsDiff( a.raw.at( 0 ), b.raw.at( 0 ) ) : 0;
			std::printf( "  B1 still raw RMS difference: plain/plain %.5f, plain/options %.5f\n", same, opts );
			Check( have && opts <= 1.5 * same + 1e-12, "B1 a still with the temporal options matches a plain still statistically" );
		}

		// B2: deterministic animation regardless of libc rand state.
		const Run acc1 = Render( frameAcc, 1u, true );
		{
			const Run acc2 = Render( frameAcc, 987654u, true );
			bool same = acc1.ok && acc2.ok && acc1.final.size() == 10 && acc2.final.size() == 10;
			for( unsigned int f = 0; same && f < 10; ++f ) {
				same = Identical( acc1.final.at( f ), acc2.final.at( f ) ) &&
					Identical( acc1.raw.at( f ), acc2.raw.at( f ) );
			}
			Check( same, "B2 an animation renders bit-identically twice (different srand)" );
		}

		// B3: frame vs fixed sample patterns.
		const Run none = Render( frameNone, 5u, true );
		{
			const Run fixed = Render( fixedNone, 5u, true );
			const bool haveFrames = none.ok && fixed.ok && none.raw.size() == 10 && fixed.raw.size() == 10;
			Check( haveFrames && RmsDiff( none.raw.at( 3 ), none.raw.at( 4 ) ) > 0 &&
				!Identical( none.raw.at( 3 ), none.raw.at( 4 ) ),
				"B3 sample_seed frame: consecutive frames draw different samples" );
			Check( haveFrames && Identical( fixed.raw.at( 3 ), fixed.raw.at( 4 ) ),
				"B3 sample_seed fixed (default): a static scene repeats exactly" );
		}

		// B4: flicker gate.
		{
			const bool haveFrames = acc1.final.size() == 10 && none.final.size() == 10;
			const double fNone = haveFrames ? Flicker( none.final, 4 ) : 0;
			const double fAcc = haveFrames ? Flicker( acc1.final, 4 ) : 0;
			std::printf( "  B4 frame-to-frame RMS change of denoised frames 4..9: none %.5f, smooth %.5f (ratio %.3f)\n",
				fNone, fAcc, fNone > 0 ? fAcc / fNone : 0.0 );
			Check( haveFrames && fNone > 0 && fAcc <= 0.6 * fNone,
				"B4 temporal_filter smooth reduces denoised flicker to <= 0.6x" );
		}

		std::remove( plain.c_str() );
		std::remove( frameAcc.c_str() );
		std::remove( frameNone.c_str() );
		std::remove( fixedNone.c_str() );
	}
}

int main()
{
	std::cout << "TemporalStabilizerTest" << std::endl;
	TestSynthetic();
#ifdef RISE_ENABLE_OIDN
	TestEndToEnd();
#else
	std::cout << "B. skipped: built without OIDN (the temporal filter needs the denoiser)" << std::endl;
#endif
	std::cout << "Passed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}
