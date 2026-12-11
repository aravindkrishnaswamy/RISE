//////////////////////////////////////////////////////////////////////
//
//  TestImageBytes.h - hand-built PNG / JPEG file bytes for the doc 93 P3
//    image-file tests (AgentMcpAdapterTest, AgentHarnessEndpointTest):
//    valid pictures, header bombs and structurally odd files, none of
//    which go through RISE's own writers.
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_TESTS_TEST_IMAGE_BYTES_H
#define RISE_TESTS_TEST_IMAGE_BYTES_H

#include "../src/Library/Agent/Base64.h"

#include <cstdint>
#include <string>
#include <vector>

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
