//////////////////////////////////////////////////////////////////////
//
//  OIDNDeviceAgreementTest.cpp - Open Image Denoise must give the same
//    picture on the Metal device as on the CPU device, and the same
//    picture twice on Metal.
//
//    OIDN 2.4.1 fails this on an M5 Max: its Metal result is wrong in the
//    upper rows at several image sizes and differs between runs
//    (docs/gpu/MEASUREMENTS.md section 1).
//
//    The input is synthetic (seeded integer noise over an HDR pattern,
//    with albedo and normal guides), set up the way OIDNDenoiser drives
//    the RT filter: hdr, clean auxiliaries, explicit quality.
//
//    Skipped, with a message, when the OIDN install lists no Metal
//    physical device.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef RISE_ENABLE_OIDN
// The C API: oidn.hpp declares anonymous structs, which -pedantic reports.
#include <OpenImageDenoise/oidn.h>
#endif

#ifdef RISE_ENABLE_OIDN
namespace
{
	int passed = 0;
	int failed = 0;

	void Check( bool ok, const char* what )
	{
		if( ok ) {
			++passed;
		} else {
			++failed;
			std::printf( "FAIL: %s\n", what );
		}
	}

	struct Images
	{
		std::vector<float> color;
		std::vector<float> albedo;
		std::vector<float> normal;
	};

	// Uniform in [0,1), a function of its argument only.
	float Hash01( uint32_t v )
	{
		v = v * 747796405u + 2891336453u;
		v = ( ( v >> ( ( v >> 28u ) + 4u ) ) ^ v ) * 277803737u;
		v = ( v >> 22u ) ^ v;
		return static_cast<float>( v >> 8 ) / 16777216.0f;
	}

	Images MakeInput( int w, int h )
	{
		Images in;
		const size_t n = static_cast<size_t>( w ) * h * 3;
		in.color.resize( n );
		in.albedo.resize( n );
		in.normal.resize( n );
		for( int y = 0; y < h; ++y ) {
			for( int x = 0; x < w; ++x ) {
				const size_t p = static_cast<size_t>( y ) * w + x;
				const float u = static_cast<float>( x ) / w;
				const float v = static_cast<float>( y ) / h;
				const bool tile = ( ( x / 37 ) + ( y / 29 ) ) % 2 == 0;
				const float light = 0.15f + 2.0f * u * u + ( tile ? 0.4f : 0.0f ) + v;
				const float nx = 0.6f * std::sin( 9.0f * u );
				const float ny = 0.6f * std::cos( 7.0f * v );
				const float nz = std::sqrt( 1.0f - nx * nx - ny * ny );
				const float normal[3] = { nx, ny, nz };
				const float albedo[3] = { tile ? 0.8f : 0.2f, 0.2f + 0.6f * v, 0.7f - 0.5f * u };
				// Heavy multiplicative noise, as at a few samples per pixel.
				const float noise = -std::log( 1.0f - Hash01( static_cast<uint32_t>( p ) ) );
				for( int c = 0; c < 3; ++c ) {
					in.color[p * 3 + c] = albedo[c] * light * noise;
					in.albedo[p * 3 + c] = albedo[c];
					in.normal[p * 3 + c] = normal[c];
				}
			}
		}
		return in;
	}

	bool Denoise( OIDNDevice device, const Images& in, int w, int h,
		OIDNQuality quality, std::vector<float>& out )
	{
		const size_t bytes = in.color.size() * sizeof( float );
		OIDNBuffer color = oidnNewBuffer( device, bytes );
		OIDNBuffer albedo = oidnNewBuffer( device, bytes );
		OIDNBuffer normal = oidnNewBuffer( device, bytes );
		OIDNBuffer output = oidnNewBuffer( device, bytes );
		oidnWriteBuffer( color, 0, bytes, in.color.data() );
		oidnWriteBuffer( albedo, 0, bytes, in.albedo.data() );
		oidnWriteBuffer( normal, 0, bytes, in.normal.data() );

		OIDNFilter filter = oidnNewFilter( device, "RT" );
		const struct { const char* name; OIDNBuffer buffer; } images[] = {
			{ "color", color }, { "albedo", albedo }, { "normal", normal }, { "output", output } };
		for( const auto& image : images ) {
			oidnSetFilterImage( filter, image.name, image.buffer, OIDN_FORMAT_FLOAT3, w, h, 0, 0, 0 );
		}
		oidnSetFilterBool( filter, "hdr", true );
		oidnSetFilterBool( filter, "cleanAux", true );
		oidnSetFilterInt( filter, "quality", quality );
		oidnCommitFilter( filter );
		oidnExecuteFilter( filter );

		out.assign( in.color.size(), 0.0f );
		oidnReadBuffer( output, 0, bytes, out.data() );

		const char* message = nullptr;
		const bool ok = oidnGetDeviceError( device, &message ) == OIDN_ERROR_NONE;
		if( !ok ) {
			std::printf( "OIDN error: %s\n", message ? message : "(no message)" );
		}

		oidnReleaseFilter( filter );
		for( const auto& image : images ) {
			oidnReleaseBuffer( image.buffer );
		}
		return ok;
	}

	bool HasMetalPhysicalDevice()
	{
		const int count = oidnGetNumPhysicalDevices();
		for( int i = 0; i < count; ++i ) {
			if( oidnGetPhysicalDeviceInt( i, "type" ) == OIDN_DEVICE_TYPE_METAL ) {
				return true;
			}
		}
		return false;
	}

	OIDNDevice OpenDevice( OIDNDeviceType type )
	{
		OIDNDevice device = oidnNewDevice( type );
		if( device ) {
			oidnCommitDevice( device );
		}
		const char* message = nullptr;
		if( oidnGetDeviceError( device, &message ) != OIDN_ERROR_NONE ) {
			std::printf( "OIDN error: %s\n", message ? message : "(no message)" );
			if( device ) {
				oidnReleaseDevice( device );
			}
			return nullptr;
		}
		return device;
	}
}
#endif

int main()
{
#ifndef RISE_ENABLE_OIDN
	std::printf( "SKIPPED: built without RISE_ENABLE_OIDN\n" );
	return 0;
#else
	if( !HasMetalPhysicalDevice() ) {
		std::printf( "SKIPPED: this OIDN install finds no Metal device\n" );
		return 0;
	}

	const OIDNDevice cpu = OpenDevice( OIDN_DEVICE_TYPE_CPU );
	const OIDNDevice metal = OpenDevice( OIDN_DEVICE_TYPE_METAL );
	Check( cpu != nullptr, "the OIDN CPU device loads" );
	Check( metal != nullptr, "the OIDN Metal device loads" );
	if( failed ) {
		std::printf( "Passed: %d  Failed: %d\n", passed, failed );
		return 1;
	}
	std::printf( "OIDN %d.%d.%d\n", oidnGetDeviceInt( metal, "versionMajor" ),
		oidnGetDeviceInt( metal, "versionMinor" ), oidnGetDeviceInt( metal, "versionPatch" ) );

	const int sizes[][2] = { {800,600}, {960,540}, {1000,420}, {400,400}, {200,150}, {1920,1080} };
	const OIDNQuality qualities[] = { OIDN_QUALITY_FAST, OIDN_QUALITY_HIGH };

	for( const auto& size : sizes ) {
		const int w = size[0];
		const int h = size[1];
		const Images in = MakeInput( w, h );
		for( const OIDNQuality quality : qualities ) {
			const char* name = quality == OIDN_QUALITY_FAST ? "fast" : "high";
			std::vector<float> onCpu, first, second;
			const bool ran = Denoise( cpu, in, w, h, quality, onCpu )
				&& Denoise( metal, in, w, h, quality, first )
				&& Denoise( metal, in, w, h, quality, second );
			Check( ran, "denoise runs without an OIDN error" );
			if( !ran ) {
				continue;
			}

			// Relative difference per channel; the 0.01 keeps near-black
			// pixels from dividing by zero.
			size_t off = 0;
			int lastRow = -1;
			double largest = 0;
			for( int y = 0; y < h; ++y ) {
				for( int x = 0; x < w; ++x ) {
					double pixel = 0;
					for( int c = 0; c < 3; ++c ) {
						const size_t i = ( static_cast<size_t>( y ) * w + x ) * 3 + c;
						const double d = std::fabs( static_cast<double>( first[i] ) - onCpu[i] )
							/ ( std::fabs( static_cast<double>( onCpu[i] ) ) + 0.01 );
						// A NaN must count as a difference.
						if( !( d <= pixel ) ) {
							pixel = d;
						}
					}
					if( !( pixel <= 0.05 ) ) {
						++off;
						lastRow = y;
					}
					if( !( pixel <= largest ) ) {
						largest = pixel;
					}
				}
			}
			const bool repeats = std::memcmp( first.data(), second.data(),
				first.size() * sizeof( float ) ) == 0;
			std::printf( "%4dx%-4d %s: %zu pixels off by more than 5 %%, largest %.1f %%, last row %d, Metal repeats %s\n",
				w, h, name, off, 100 * largest, lastRow, repeats ? "equal" : "DIFFER" );
			Check( off == 0, "Metal agrees with CPU within 5 % at every pixel" );
			Check( repeats, "two Metal runs are equal" );
		}
	}

	oidnReleaseDevice( metal );
	oidnReleaseDevice( cpu );
	std::printf( "Passed: %d  Failed: %d\n", passed, failed );
	return failed ? 1 : 0;
#endif
}
