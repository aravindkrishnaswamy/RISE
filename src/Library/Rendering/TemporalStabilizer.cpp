//////////////////////////////////////////////////////////////////////
//
//  TemporalStabilizer.cpp - Gated temporal accumulation for animation
//    frames.  See TemporalStabilizer.h.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 28, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "TemporalStabilizer.h"
#include <algorithm>
#include <cmath>
#include <cstddef>

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	// Rec.709 luminance of an RGB triple.
	inline float Luma( const float* c )
	{
		return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	}

	// 1 below `open`, 0 above `closed`, linear between.
	inline float Ramp( const float v, const float open, const float closed )
	{
		if( !( v > open ) ) return 1.0f;
		if( !( v < closed ) ) return 0.0f;
		return ( closed - v ) / ( closed - open );
	}

	// Albedo agreement: relative L1 change of the first-hit albedo.  Opens
	// fully below 10 % and closes at 30 %: the guides are averages over the
	// pixel's samples, so a silhouette crossing the pixel moves them by a
	// fraction of the colour contrast.
	inline float AlbedoGate( const float* a, const float* b )
	{
		const float diff = std::fabs( a[0] - b[0] ) + std::fabs( a[1] - b[1] ) + std::fabs( a[2] - b[2] );
		const float mag = 0.5f * ( a[0] + b[0] + a[1] + b[1] + a[2] + b[2] );
		return Ramp( diff / ( mag + 0.03f ), 0.1f, 0.3f );
	}

	// Normal agreement: open below about 5 degrees of turn, closed beyond
	// about 14.  A miss (zero guide) agrees only with another miss.
	inline float NormalGate( const float* a, const float* b )
	{
		const float la = a[0]*a[0] + a[1]*a[1] + a[2]*a[2];
		const float lb = b[0]*b[0] + b[1]*b[1] + b[2]*b[2];
		const bool hitA = la > 0.25f;
		const bool hitB = lb > 0.25f;
		if( !hitA || !hitB ) return ( hitA == hitB ) ? 1.0f : 0.0f;
		const float c = ( a[0]*b[0] + a[1]*b[1] + a[2]*b[2] ) / std::sqrt( la * lb );
		return Ramp( 1.0f - c, 0.004f, 0.03f );
	}

	// The guide albedo of a delta (specular / transmissive) first hit:
	// exactly white in every channel (EvaluateMaterialAOVGuides).
	inline bool WhiteGuide( const float* a )
	{
		return std::fabs( a[0] - 1.0f ) < 1e-4f && std::fabs( a[1] - 1.0f ) < 1e-4f &&
			std::fabs( a[2] - 1.0f ) < 1e-4f;
	}

	// Background / sky miss pixel: zero guide albedo and zero guide normal
	// (no surface geometry for the geometry gate to track).
	inline bool MissGuide( const float* a, const float* n )
	{
		const float la = a[0]*a[0] + a[1]*a[1] + a[2]*a[2];
		const float ln = n[0]*n[0] + n[1]*n[1] + n[2]*n[2];
		return la < 1e-8f && ln < 0.25f;
	}

	// In-place 5x5 box filter of a scalar plane; negative entries mark
	// invalid pixels and poison every window that contains them.
	void BoxFilter5( std::vector<float>& v, const unsigned int w, const unsigned int h )
	{
		std::vector<float> tmp( v.size() );
		for( unsigned int y = 0; y < h; ++y ) {
			for( unsigned int x = 0; x < w; ++x ) {
				float s = 0; int k = 0; bool bad = false;
				for( int dx = -2; dx <= 2; ++dx ) {
					const int xx = int( x ) + dx;
					if( xx < 0 || xx >= int( w ) ) continue;
					const float a = v[std::size_t( y ) * w + std::size_t( xx )];
					if( a < 0 ) bad = true;
					s += a; ++k;
				}
				tmp[std::size_t( y ) * w + x] = bad ? -1.0f : s / float( k );
			}
		}
		for( unsigned int y = 0; y < h; ++y ) {
			for( unsigned int x = 0; x < w; ++x ) {
				float s = 0; int k = 0; bool bad = false;
				for( int dy = -2; dy <= 2; ++dy ) {
					const int yy = int( y ) + dy;
					if( yy < 0 || yy >= int( h ) ) continue;
					const float a = tmp[std::size_t( yy ) * w + x];
					if( a < 0 ) bad = true;
					s += a; ++k;
				}
				v[std::size_t( y ) * w + x] = bad ? -1.0f : s / float( k );
			}
		}
	}

	inline bool Finite3( const float* c )
	{
		return std::isfinite( c[0] ) && std::isfinite( c[1] ) && std::isfinite( c[2] );
	}
}

TemporalStabilizer::TemporalStabilizer() :
  valid( false ),
  sequence( 0 ),
  lastFrame( 0 ),
  width( 0 ),
  height( 0 ),
  historyCap( 1 )
{
}

void TemporalStabilizer::Reset()
{
	valid = false;
	history.clear();
	count.clear();
	reference.clear();
	prevAlbedo.clear();
	prevNormal.clear();
	noise.clear();
	gate.clear();
	scratch.clear();
	stats = FrameStats();
}

bool TemporalStabilizer::Continues(
	const std::uint64_t sequence_, const unsigned int frame,
	const unsigned int width_, const unsigned int height_ ) const
{
	return valid && sequence_ == sequence && frame == lastFrame + 1u &&
		width_ == width && height_ == height;
}

void TemporalStabilizer::BeginFrame(
	const std::uint64_t sequence_, const unsigned int frame,
	const unsigned int width_, const unsigned int height_,
	const float* estimate,
	const float* albedo,
	const float* normal,
	const Settings& settings )
{
	const std::size_t n = static_cast<std::size_t>( width_ ) * height_;
	const bool continues = Continues( sequence_, frame, width_, height_ ) &&
		reference.size() == 3 * n && estimate != 0;
	historyCap = std::max( 1u, settings.historyFrames );
	stats = FrameStats();
	stats.hadHistory = continues;

	gate.assign( n, 0.0f );
	if( continues ) {
		const bool useAlbedo = albedo && prevAlbedo.size() == 3 * n;
		const bool useNormal = normal && prevNormal.size() == 3 * n;

		// Geometry gate, eroded over 3x3: a pixel trusts its history only as
		// far as its neighbourhood's surfaces stayed put, so the edges of a
		// moving silhouette do not trail.
		scratch.assign( n, 0.0f );
		for( std::size_t p = 0; p < n; ++p ) {
			float g = 1.0f;
			if( useAlbedo ) g *= AlbedoGate( albedo + 3*p, &prevAlbedo[3*p] );
			if( useNormal ) g *= NormalGate( normal + 3*p, &prevNormal[3*p] );
			scratch[p] = std::isfinite( g ) ? g : 0.0f;
		}
		for( unsigned int y = 0; y < height_; ++y ) {
			const unsigned int y0 = y > 0 ? y - 1 : 0;
			const unsigned int y1 = y + 1 < height_ ? y + 1 : y;
			for( unsigned int x = 0; x < width_; ++x ) {
				const unsigned int x0 = x > 0 ? x - 1 : 0;
				const unsigned int x1 = x + 1 < width_ ? x + 1 : x;
				float g = 1.0f;
				for( unsigned int yy = y0; yy <= y1; ++yy ) {
					for( unsigned int xx = x0; xx <= x1; ++xx ) {
						g = std::min( g, scratch[static_cast<std::size_t>( yy ) * width_ + xx] );
					}
				}
				gate[static_cast<std::size_t>( y ) * width_ + x] = g;
			}
		}

		// Where the guides are blind.  A delta first hit -- a glass pane,
		// a mirror, a water surface -- reports the guide albedo exactly white
		// (EvaluateMaterialAOVGuides, the OIDN convention; `oidn_prefilter
		// fast`, the default, takes the guides at the first hit); a miss
		// pixel reports zero albedo and normal; and when `settings.guidesBlind`
		// is set (e.g., participating media such as fire or smoke), first-hit
		// surface guides walk through the medium to the static geometry behind
		// it.  In all those cases the geometry gate cannot close, so those
		// pixels (dilated over 3x3, in this frame or the last; every pixel
		// when there is no albedo guide or `settings.guidesBlind` is true) get
		// the stricter blind-guide colour gate below.
		const bool allBlind = settings.guidesBlind || !useAlbedo;
		std::vector<unsigned char> blind( n, allBlind ? 1 : 0 );
		if( !allBlind ) {
			scratch.assign( n, 0.0f );
			for( std::size_t p = 0; p < n; ++p ) {
				const bool isWhite = WhiteGuide( albedo + 3*p ) || WhiteGuide( &prevAlbedo[3*p] );
				const bool isMiss = useNormal &&
					( MissGuide( albedo + 3*p, normal + 3*p ) || MissGuide( &prevAlbedo[3*p], &prevNormal[3*p] ) );
				if( isWhite || isMiss ) scratch[p] = 1.0f;
			}
			for( unsigned int y = 0; y < height_; ++y ) {
				const unsigned int y0 = y > 0 ? y - 1 : 0;
				const unsigned int y1 = y + 1 < height_ ? y + 1 : y;
				for( unsigned int x = 0; x < width_; ++x ) {
					const unsigned int x0 = x > 0 ? x - 1 : 0;
					const unsigned int x1 = x + 1 < width_ ? x + 1 : x;
					unsigned char b = 0;
					for( unsigned int yy = y0; yy <= y1 && !b; ++yy ) {
						for( unsigned int xx = x0; xx <= x1; ++xx ) {
							if( scratch[static_cast<std::size_t>( yy ) * width_ + xx] > 0.0f ) { b = 1; break; }
						}
					}
					blind[static_cast<std::size_t>( y ) * width_ + x] = b;
				}
			}
		}

		// Colour gate: the relative change between the frame's estimate and
		// the history's output, both box-filtered over 5x5 (the denoiser's
		// residual is a few pixels wide; a real change -- a shadow edge, a
		// caustic -- is not averaged away), against a per-pixel tolerance that
		// follows the measured frame-to-frame noise of that pixel: 2.5 sigma,
		// between `tolerance` and 4x it.  The noise estimate learns from the
		// changes the gate accepted (clipped at 1.5x the threshold); where the
		// guides are blind, only from changes accepted in full (below).
		std::vector<float> lumE( n ), lumR( n );
		for( std::size_t p = 0; p < n; ++p ) {
			const float le = Luma( estimate + 3*p );
			const float lr = Luma( &reference[3*p] );
			lumE[p] = std::isfinite( le ) ? std::max( le, 0.0f ) : -1.0f;
			lumR[p] = std::isfinite( lr ) ? std::max( lr, 0.0f ) : -1.0f;
		}

		// Neighbourhood test (blind pixels only), per pixel and per channel,
		// before the boxes blur it away: the history's output must lie within
		// the range the frame's estimate spans over the pixel's 3x3
		// neighbourhood, and the estimate within the history's range there.
		// A surface that slides by a pixel or more leaves the history's value
		// outside the new range -- its edge was here, now nothing near is
		// that colour -- while noise and a static texture stay inside it.
		// This is what removes a moving object's trail where the geometry
		// gate cannot see the motion: behind a glass pane, in a mirror or a
		// water surface the guides describe the static delta surface in
		// front (the box comparison below dilutes a one- or two-pixel edge
		// five-fold and lets it through).  `outside` is the worst channel's
		// distance outside the range (linear units), `mid` the pixel's own
		// luminance scale; -1 marks a non-finite neighbourhood.  Its margin is
		// `tolerance` itself, not the noise-adapted threshold: the 3x3 range
		// already absorbs the pixel noise, and the adapted threshold is
		// highest exactly where things keep moving.
		std::vector<float> outside( n, 0.0f ), mid( n, 0.0f );
		for( unsigned int y = 0; y < height_; ++y ) {
			const unsigned int y0 = y > 0 ? y - 1 : 0;
			const unsigned int y1 = y + 1 < height_ ? y + 1 : y;
			for( unsigned int x = 0; x < width_; ++x ) {
				const unsigned int x0 = x > 0 ? x - 1 : 0;
				const unsigned int x1 = x + 1 < width_ ? x + 1 : x;
				const std::size_t p = static_cast<std::size_t>( y ) * width_ + x;
				if( !blind[p] ) continue;
				float worst = 0.0f;
				bool bad = false;
				for( int c = 0; c < 3 && !bad; ++c ) {
					float loE = estimate[3*p + c], hiE = loE;
					float loR = reference[3*p + c], hiR = loR;
					for( unsigned int yy = y0; yy <= y1; ++yy ) {
						for( unsigned int xx = x0; xx <= x1; ++xx ) {
							const std::size_t q = static_cast<std::size_t>( yy ) * width_ + xx;
							const float e = estimate[3*q + c], r = reference[3*q + c];
							loE = std::min( loE, e ); hiE = std::max( hiE, e );
							loR = std::min( loR, r ); hiR = std::max( hiR, r );
						}
					}
					const float e = estimate[3*p + c], r = reference[3*p + c];
					const float o = std::max( std::max( loE - r, r - hiE ), std::max( loR - e, e - hiR ) );
					if( !std::isfinite( o ) || !std::isfinite( loE + hiE + loR + hiR ) ) bad = true;
					else worst = std::max( worst, o );
				}
				if( bad || lumE[p] < 0 || lumR[p] < 0 ) {
					outside[p] = -1.0f;
				} else {
					outside[p] = worst;
					mid[p] = 0.5f * ( lumE[p] + lumR[p] );
				}
			}
		}

		BoxFilter5( lumE, width_, height_ );
		BoxFilter5( lumR, width_, height_ );

		// Absolute floor (5 % of the reference's mean luminance): near-black
		// pixels, where any noise is a large relative change, do not close
		// the gate on noise alone.
		double meanLuma = 0;
		for( std::size_t p = 0; p < n; ++p ) {
			if( lumR[p] > 0 ) meanLuma += lumR[p];
		}
		meanLuma /= double( n > 0 ? n : 1 );
		const float floorLuma = static_cast<float>( 0.05 * meanLuma ) + 1e-6f;
		const float tol = std::max( settings.tolerance, 1e-4f );
		if( noise.size() != n ) noise.assign( n, tol / 2.5f );

		double sumCount = 0;
		std::size_t open = 0;
		bool anyBlind = false;
		for( std::size_t p = 0; p < n; ++p ) {
			float g = gate[p];
			if( lumE[p] < 0 || lumR[p] < 0 || ( blind[p] && outside[p] < 0 ) ) {
				g = 0.0f;	// a non-finite estimate or history nearby
			} else {
				const float d = std::fabs( lumE[p] - lumR[p] ) / ( 0.5f * ( lumE[p] + lumR[p] ) + floorLuma );
				const float t = std::min( std::max( 2.5f * noise[p], tol ), 4.0f * tol );
				float gc = Ramp( d, t, 2.0f * t );
				if( !blind[p] ) {
					// The geometry gate sees motion here; the colour gate only has
					// to catch lighting changes, and its threshold may rise with
					// what it accepted (a sliding satin fold stays steady).
					if( g > 0.5f && gc > 0.0f ) {
						const float c = std::min( d, 1.5f * t );
						noise[p] = std::sqrt( 0.8f * noise[p] * noise[p] + 0.2f * c * c );
					}
				} else {
					anyBlind = true;
					// Blind guides: the colour gate is all that sees motion.  In
					// addition to the 3x3 neighbourhood test (`gn`), apply a direct
					// per-pixel max-channel RGB change gate (`gp`) so smooth
					// volumetric gradients (fire edges, drifting smoke) and
					// chrominance-dominated shifts (orange red, blue Mie smoke)
					// cannot slip through the 3x3 spatial range or 5x5 luminance
					// box.  The noise estimate learns only from changes accepted in
					// full so persistent motion cannot ratchet `t` to its 4x cap.
					const float gn = Ramp( outside[p] / ( mid[p] + floorLuma ), tol, 2.0f * tol );
					float pixDiff = 0.0f;
					float maxChanMid = mid[p];
					for( int c = 0; c < 3; ++c ) {
						const float e = estimate[3*p + c];
						const float r = reference[3*p + c];
						pixDiff = std::max( pixDiff, std::fabs( e - r ) );
						maxChanMid = std::max( maxChanMid, 0.5f * ( std::max( e, 0.0f ) + std::max( r, 0.0f ) ) );
					}
					const float gp = Ramp( pixDiff / ( maxChanMid + floorLuma ), t, 2.0f * t );
					if( g > 0.5f && d <= t && gn >= 1.0f && gp >= 1.0f ) {
						noise[p] = std::sqrt( 0.8f * noise[p] * noise[p] + 0.2f * d * d );
					}
					gc *= gn * gp;
				}
				g *= gc;
			}
			gate[p] = g;
		}
		// Erode the gate over 3x3 on blind pixels (matching the geometry gate's
		// 3x3 erosion on non-blind pixels) so moving volumetric edges and glass
		// silhouettes do not leave 1-pixel fringes or isolated gate-flip speckles.
		// Non-blind pixels are untouched and remain bit-identical.
		if( anyBlind ) {
			scratch = gate;
			for( unsigned int y = 0; y < height_; ++y ) {
				const unsigned int y0 = y > 0 ? y - 1 : 0;
				const unsigned int y1 = y + 1 < height_ ? y + 1 : y;
				for( unsigned int x = 0; x < width_; ++x ) {
					const std::size_t p = static_cast<std::size_t>( y ) * width_ + x;
					if( !blind[p] ) continue;
					const unsigned int x0 = x > 0 ? x - 1 : 0;
					const unsigned int x1 = x + 1 < width_ ? x + 1 : x;
					float g = scratch[p];
					for( unsigned int yy = y0; yy <= y1; ++yy ) {
						for( unsigned int xx = x0; xx <= x1; ++xx ) {
							g = std::min( g, scratch[static_cast<std::size_t>( yy ) * width_ + xx] );
						}
					}
					gate[p] = g;
				}
			}
		}
		for( std::size_t p = 0; p < n; ++p ) {
			const float g = gate[p];
			if( g >= 1.0f ) ++open;
			sumCount += 1.0 + g * std::min( count[p], float( historyCap - 1u ) );
		}
		stats.meanHistory = sumCount / double( n > 0 ? n : 1 );
		stats.openFraction = double( open ) / double( n > 0 ? n : 1 );
	} else {
		stats.meanHistory = 1.0;
		history.clear();
		noise.clear();
		count.assign( n, 0.0f );
	}

	if( albedo ) prevAlbedo.assign( albedo, albedo + 3 * n );
	else prevAlbedo.clear();
	if( normal ) prevNormal.assign( normal, normal + 3 * n );
	else prevNormal.clear();

	sequence = sequence_;
	lastFrame = frame;
	width = width_;
	height = height_;
	valid = false;	// until SetReference completes the frame
}

void TemporalStabilizer::Accumulate( float* rgb )
{
	const std::size_t n = static_cast<std::size_t>( width ) * height;
	if( history.size() != 3 * n || count.size() != n ) {
		history.assign( rgb, rgb + 3 * n );
		count.assign( n, 1.0f );
		return;
	}
	const float cap = float( historyCap - 1u );
	for( std::size_t p = 0; p < n; ++p ) {
		float* c = rgb + 3*p;
		float* h = &history[3*p];
		const float g = gate[p];
		if( !( g > 0.0f ) || !Finite3( c ) || !Finite3( h ) ) {
			h[0] = c[0]; h[1] = c[1]; h[2] = c[2];
			count[p] = 1.0f;
			continue;
		}
		const float frames = 1.0f + g * std::min( count[p], cap );
		const float w = 1.0f / frames;
		for( int k = 0; k < 3; ++k ) {
			h[k] = h[k] + ( c[k] - h[k] ) * w;
			c[k] = h[k];
		}
		count[p] = frames;
	}
}

void TemporalStabilizer::SetReference( const float* rgb )
{
	const std::size_t n = static_cast<std::size_t>( width ) * height;
	reference.assign( rgb, rgb + 3 * n );
	valid = true;
}
