//////////////////////////////////////////////////////////////////////
//
//  TestImageBytes.h - hand-built PNG / JPEG file bytes for the doc 93 P3
//    image-file tests (ImageFileCheckTest, AgentMcpAdapterTest,
//    AgentHarnessEndpointTest): valid pictures, header bombs, decode-work
//    bombs and structurally odd files, none of which go through RISE's own
//    writers.
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_TESTS_TEST_IMAGE_BYTES_H
#define RISE_TESTS_TEST_IMAGE_BYTES_H

#include "../src/Library/Agent/Base64.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

namespace RISE
{
namespace TestSupport
{
	inline std::string BE32( std::uint32_t v )
	{
		std::string s( 4, '\0' );
		for( int i = 0; i < 4; ++i ) s[i] = static_cast<char>( ( v >> ( 24 - 8 * i ) ) & 0xFF );
		return s;
	}

	inline std::string PngChunk( const std::string& type, const std::string& data )
	{
		std::uint32_t crc = 0xFFFFFFFFu;
		for( unsigned char c : type + data ) {
			crc ^= c;
			for( int k = 0; k < 8; ++k ) crc = ( crc & 1 ) ? ( crc >> 1 ) ^ 0xEDB88320u : crc >> 1;
		}
		return BE32( static_cast<std::uint32_t>( data.size() ) ) + type + data + BE32( crc ^ 0xFFFFFFFFu );
	}

	//! A zlib stream of stored (uncompressed) blocks.
	inline std::string ZlibStored( const std::string& raw )
	{
		std::string z( "\x78\x01", 2 );
		std::size_t at = 0;
		do {
			const std::size_t n = raw.size() - at < 65535 ? raw.size() - at : 65535;
			z += static_cast<char>( at + n == raw.size() ? 1 : 0 );
			z += static_cast<char>( n & 0xFF ); z += static_cast<char>( n >> 8 );
			z += static_cast<char>( ~n & 0xFF ); z += static_cast<char>( ( ~n >> 8 ) & 0xFF );
			z.append( raw, at, n );
			at += n;
		} while( at < raw.size() );
		std::uint32_t a = 1, b = 0;
		for( unsigned char c : raw ) { a = ( a + c ) % 65521; b = ( b + a ) % 65521; }
		return z + BE32( ( b << 16 ) | a );
	}

	inline std::string PngHeader( std::uint32_t w, std::uint32_t h )
	{
		return std::string( "\x89PNG\r\n\x1a\n", 8 ) +
		       PngChunk( "IHDR", BE32( w ) + BE32( h ) + std::string( "\x08\x02\x00\x00\x00", 5 ) );
	}

	//! A valid solid-colour RGB8 PNG.  `extraChunks` (already framed) go
	//! between IHDR and IDAT.
	inline std::string SolidPng( std::uint32_t w, std::uint32_t h, unsigned char r, unsigned char g, unsigned char b,
	                             const std::string& extraChunks = std::string() )
	{
		std::string row( 1, '\0' );
		for( std::uint32_t x = 0; x < w; ++x ) { row += static_cast<char>( r ); row += static_cast<char>( g ); row += static_cast<char>( b ); }
		std::string raw;
		raw.reserve( row.size() * h );
		for( std::uint32_t y = 0; y < h; ++y ) raw += row;
		return PngHeader( w, h ) + extraChunks + PngChunk( "IDAT", ZlibStored( raw ) ) + PngChunk( "IEND", "" );
	}

	//! A PNG whose header claims `w` x `h` over a few bytes of pixel data.
	inline std::string PngClaiming( std::uint32_t w, std::uint32_t h )
	{
		return PngHeader( w, h ) + PngChunk( "IDAT", ZlibStored( std::string( 64, '\0' ) ) ) + PngChunk( "IEND", "" );
	}

	//! A valid 32x16 baseline JPEG: left half red, right half blue.
	inline std::string SmallJpeg()
	{
		static const char* const kB64 =
			"/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAA0JCgsKCA0LCgsODg0PEyAVExISEyccHhcgLikxMC4pLSwzOko+MzZGNywtQFdBRkxOUlNSMj5a"
			"YVpQYEpRUk//2wBDAQ4ODhMREyYVFSZPNS01T09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT0//wAAR"
			"CAAQACADASIAAhEBAxEB/8QAFQABAQAAAAAAAAAAAAAAAAAAAAX/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/8QAFQEBAQAAAAAAAAAAAAAAAAAA"
			"BgT/xAAUEQEAAAAAAAAAAAAAAAAAAAAA/9oADAMBAAIRAxEAPwCMAgLk0A9Cn//Z";
		std::vector<unsigned char> b;
		RISE::Agent::Base64Decode( kB64, b );
		return std::string( b.begin(), b.end() );
	}

	//----------------------------------------------------------------
	// Decode-work bombs: small files a decoder would spend minutes on.
	//----------------------------------------------------------------

	inline std::string BE16( unsigned int v ) { std::string s( 2, '\0' ); s[0] = static_cast<char>( v >> 8 ); s[1] = static_cast<char>( v & 0xFF ); return s; }

	//! One JPEG segment: marker, length, payload.
	inline std::string JpegSegment( unsigned char marker, const std::string& payload )
	{
		return std::string( "\xFF", 1 ) + static_cast<char>( marker ) + BE16( static_cast<unsigned int>( payload.size() + 2 ) ) + payload;
	}

	//! A Huffman table with one code, `length` zero bits, meaning `symbol`.
	//! Past 9 bits a code misses stb's lookup, so 16 is the slowest.
	inline std::string JpegOneCodeTable( unsigned int tableClass, unsigned int id, unsigned char symbol, unsigned int length = 1 )
	{
		std::string t( 17, '\0' );
		t[0] = static_cast<char>( ( tableClass << 4 ) | id );
		t[length] = 1;
		return JpegSegment( 0xC4, t + static_cast<char>( symbol ) );
	}

	//! SOI, a flat quantiser, tables (DC 0: no difference; AC 0: end of block;
	//! AC 1: a run of -1 coefficients) and a frame of `n` 1x1-sampled components.
	//! After a scan's one entropy byte the decoder pads with zero bits, so every
	//! code read is the one above.
	inline std::string JpegPrologue( unsigned char sof, unsigned int w, unsigned int h, unsigned int n )
	{
		std::string f( "\x08", 1 );
		f += BE16( h ) + BE16( w ) + static_cast<char>( n );
		for( unsigned int i = 1; i <= n; ++i ) { f += static_cast<char>( i ); f += '\x11'; f += '\0'; }
		return std::string( "\xFF\xD8", 2 ) + JpegSegment( 0xDB, std::string( 1, '\0' ) + std::string( 64, '\x01' ) ) +
		       JpegOneCodeTable( 0, 0, 0x00 ) + JpegOneCodeTable( 1, 0, 0x00 ) + JpegOneCodeTable( 1, 1, 0x01 ) + JpegSegment( sof, f );
	}

	//! One scan over components first..last, with one byte of entropy data.
	inline std::string JpegScan( unsigned int first, unsigned int last, unsigned int acTable, unsigned int ss, unsigned int se,
	                             unsigned int ah, unsigned int al )
	{
		std::string p( 1, static_cast<char>( last - first + 1 ) );
		for( unsigned int i = first; i <= last; ++i ) { p += static_cast<char>( i ); p += static_cast<char>( acTable ); }
		p += static_cast<char>( ss ); p += static_cast<char>( se ); p += static_cast<char>( ( ah << 4 ) | al );
		return JpegSegment( 0xDA, p ) + std::string( 1, '\0' );
	}

	inline std::string JpegEnd() { return std::string( "\xFF\xD9", 2 ); }

	//! The reviewer's file: a BASELINE picture of 4 components scanned `scans`
	//! times over (4,0xx bytes at 4096x4096 x 256, 72.7 s in stb).
	inline std::string BaselineRescanJpeg( unsigned int w, unsigned int h, unsigned int scans )
	{
		std::string j = JpegPrologue( 0xC0, w, h, 4 );
		for( unsigned int i = 0; i < scans; ++i ) j += JpegScan( 1, 4, 0, 0, 63, 0, 0 );
		return j + JpegEnd();
	}

	//! A progressive picture of exactly `passes` walks: DC, then every AC
	//! coefficient made non-zero, then refinements of all of them.  `slow`
	//! instead repeats the first AC scan with 16-bit codes and 15-bit values:
	//! a slow symbol per coefficient of 1..`se`, the costliest walk stb can be
	//! given.
	inline std::string DenseProgressiveJpeg( unsigned int w, unsigned int h, unsigned int components, unsigned int passes, bool slow = false,
	                                         unsigned int se = 63 )
	{
		std::string j = JpegPrologue( 0xC2, w, h, components );
		if( slow ) j += JpegOneCodeTable( 1, 1, 0x0F, 16 );
		for( unsigned int p = 0; p < passes; ++p ) {
			if( p == 0 ) { j += JpegScan( 1, components, 0, 0, 0, 0, 0 ); continue; }
			for( unsigned int c = 1; c <= components; ++c )
				j += p == 1 || slow ? JpegScan( c, c, 1, 1, se, 0, 2 ) : JpegScan( c, c, 0, 1, 63, 2, 1 );
		}
		return j + JpegEnd();
	}

	inline std::string Deflate( const std::string& raw, int level, int strategy )
	{
		z_stream z;
		std::memset( &z, 0, sizeof( z ) );
		if( deflateInit2( &z, level, Z_DEFLATED, 15, 9, strategy ) != Z_OK ) return std::string();
		std::string out( deflateBound( &z, raw.size() ) + 64, '\0' );
		z.next_in = reinterpret_cast<Bytef*>( const_cast<char*>( raw.data() ) ); z.avail_in = static_cast<uInt>( raw.size() );
		z.next_out = reinterpret_cast<Bytef*>( &out[0] ); z.avail_out = static_cast<uInt>( out.size() );
		deflate( &z, Z_FINISH );
		out.resize( z.total_out );
		deflateEnd( &z );
		return out;
	}

	//! A zlib stream that inflates to `copies` x 16 MiB of zeros (16 KB a copy),
	//! never ended: each copy is a full-flushed, byte-aligned piece.
	inline std::string ZeroFlood( unsigned int copies )
	{
		const std::string zeros( 16u * 1024u * 1024u, '\0' );
		z_stream z;
		std::memset( &z, 0, sizeof( z ) );
		deflateInit2( &z, 9, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY );
		std::string piece( 64u * 1024u, '\0' );
		z.next_in = reinterpret_cast<Bytef*>( const_cast<char*>( zeros.data() ) ); z.avail_in = static_cast<uInt>( zeros.size() );
		z.next_out = reinterpret_cast<Bytef*>( &piece[0] ); z.avail_out = static_cast<uInt>( piece.size() );
		deflate( &z, Z_FULL_FLUSH );
		piece.resize( z.total_out );
		deflateEnd( &z );
		std::string out( "\x78\xDA", 2 );
		for( unsigned int i = 0; i < copies; ++i ) out += piece;
		return out;
	}

	//! `count` empty deflate blocks, each with the costliest table set (codes
	//! of 1..15 bits) in 23 bytes, then one block holding `zeros` zero bytes.
	inline std::string EmptyBlockFlood( unsigned int count, std::size_t zeros )
	{
		std::string out( "\x78\xDA", 2 );
		unsigned int hold = 0, have = 0;
		auto put = [&]( unsigned int v, unsigned int n ) {   // LSB first
			for( unsigned int i = 0; i < n; ++i ) {
				hold |= ( ( v >> i ) & 1 ) << have;
				if( ++have == 8 ) { out += static_cast<char>( hold ); hold = have = 0; }
			}
		};
		auto code = [&]( unsigned int v, unsigned int n ) { for( unsigned int i = n; i-- > 0; ) put( ( v >> i ) & 1, 1 ); };   // MSB first
		// The 16 code-length symbols used (1..15 and 18) all get 4-bit codes, in symbol order.
		const unsigned int order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
		for( unsigned int b = 0; b < count; ++b ) {
			put( 0, 1 ); put( 2, 2 ); put( 0, 5 ); put( 0, 5 ); put( 15, 4 );
			for( unsigned int i = 0; i < 19; ++i ) put( order[i] == 18 || ( order[i] >= 1 && order[i] <= 15 ) ? 4 : 0, 3 );
			for( unsigned int l = 1; l <= 15; ++l ) code( l - 1, 4 );           // literals 0..14: 1..15 bits
			code( 15, 4 ); put( 138 - 11, 7 ); code( 15, 4 ); put( 103 - 11, 7 );   // 15..255: unused
			code( 14, 4 );                                                      // end of block: 15 bits
			code( 0, 4 );                                                       // one distance code
			code( 0x7FFF, 15 );                                                 // end of block
		}
		// A stored empty block realigns; then the pixels, as their own raw deflate stream.
		put( 0, 3 );
		if( have ) put( 0, 8 - have );
		out += std::string( "\x00\x00\xFF\xFF", 4 );
		const std::string raw( zeros, '\0' );
		return out + Deflate( raw, 9, Z_DEFAULT_STRATEGY ).substr( 2 );
	}

	//! IHDR for any depth / colour type / interlace.
	inline std::string PngHeaderEx( std::uint32_t w, std::uint32_t h, unsigned int depth, unsigned int colourType, unsigned int interlace )
	{
		std::string d = BE32( w ) + BE32( h );
		d += static_cast<char>( depth ); d += static_cast<char>( colourType ); d += '\0'; d += '\0'; d += static_cast<char>( interlace );
		return std::string( "\x89PNG\r\n\x1a\n", 8 ) + PngChunk( "IHDR", d );
	}

	//! The reviewer's file: 16x16, with an IDAT that inflates to `copies` x 16 MiB.
	inline std::string FloodPng( unsigned int copies )
	{
		return PngHeader( 16, 16 ) + PngChunk( "IDAT", ZeroFlood( copies ) ) + PngChunk( "IEND", "" );
	}

	//! SmallJpeg with its frame header rewritten to claim `w` x `h`.
	inline std::string JpegClaiming( unsigned int w, unsigned int h )
	{
		std::string j = SmallJpeg();
		const std::size_t sof = j.find( std::string( "\xFF\xC0", 2 ) );
		if( sof == std::string::npos ) return std::string();
		j[sof + 5] = static_cast<char>( h >> 8 ); j[sof + 6] = static_cast<char>( h & 0xFF );
		j[sof + 7] = static_cast<char>( w >> 8 ); j[sof + 8] = static_cast<char>( w & 0xFF );
		return j;
	}
}
}

#endif
