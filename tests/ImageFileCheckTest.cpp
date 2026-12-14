//////////////////////////////////////////////////////////////////////
//
//  ImageFileCheckTest.cpp - doc 93 P3: the decode WORK of an image file an
//    external harness names is bounded before any decoder sees it
//    (src/Library/Agent/ImageFileCheck.h).
//
//    The assertions count work (JPEG blocks visited, PNG bytes inflated),
//    never time, so they cannot flake.  Run with `--measure [file...]` to
//    time the costliest files the check accepts, and any named files,
//    through the whole load (AgentSession::SetReferenceImageFromFile);
//    nothing is asserted there.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/ImageFileCheck.h"
#include "TestImageBytes.h"
#include "TestTempDir.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::Agent;
using namespace RISE::TestSupport;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static ImageFileLimits Limits( unsigned int aspect = 32 )
{
	ImageFileLimits l;
	l.minEdge   = AgentSession::kProjectImageMinEdge;
	l.maxPixels = AgentSession::kProjectImageMaxPixels;
	l.maxAspect = aspect;
	return l;
}

static std::string Describe( const ImageFileCheck& c )
{
	return "ok=" + std::to_string( c.ok ) + " reason=" + c.reason + " " + std::to_string( c.width ) + "x" + std::to_string( c.height ) +
	       " work=" + std::to_string( c.work ) + "/" + std::to_string( c.workLimit ) + " " + c.message;
}

static void Refused( const std::string& what, const std::string& file, const char* reason )
{
	const ImageFileCheck c = CheckImageFile( file, Limits() );
	Check( !c.ok && c.reason == reason && c.bytes.empty() && !c.message.empty(), what + " is refused as " + reason + " (" + Describe( c ) + ")" );
}

static std::string FromBase64( const char* b64 )
{
	std::vector<unsigned char> b;
	Base64Decode( b64, b );
	return std::string( b.begin(), b.end() );
}

//! A 40x24 picture from libjpeg-turbo's own encoder: `cjpeg -progressive` (its standard 10 scans)
//! and `jpegtran -scans` (3 separate baseline scans).
static const char* const kProgressive10 = 
	"/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAA0JCgsKCA0LCgsODg0PEyAVExISEyccHhcgLikxMC4pLSwzOko+MzZGNywtQFdBRkxOUlNSMj5aYVpQYEpRUk//"
	"2wBDAQ4ODhMREyYVFSZPNS01T09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT0//wgARCAAYACgDASIAAhEBAxEB/8QA"
	"GAABAQEBAQAAAAAAAAAAAAAAAAMEAgX/xAAWAQEBAQAAAAAAAAAAAAAAAAADBAb/2gAMAwEAAhADEAAAAfErqpQOWmqp3ZW4dnFA8rWgV1QFn//EABcQAAMB"
	"AAAAAAAAAAAAAAAAAAABAhL/2gAIAQEAAQUCUCkUmRQKRSKRSZFJkyZFJ//EABcRAAMBAAAAAAAAAAAAAAAAAAABAwL/2gAIAQMBAT8BnUnUVSemT0zOmf/E"
	"ABsRAAICAwEAAAAAAAAAAAAAAAABAgMRE1Gx/9oACAECAQE/AdnB2Gzno2OTyTsaP//EABYQAAMAAAAAAAAAAAAAAAAAACAhMP/aAAgBAQAGPwIVL//EAB4Q"
	"AAIABgMAAAAAAAAAAAAAAAABEBEhMUFRIGGR/9oACAEBAAE/IUK1XFUfTBpcFVvYm4kIoo9ND//aAAwDAQACAAMAAAAQH6CfcB//xAAXEQEAAwAAAAAAAAAA"
	"AAAAAAAQABEh/9oACAEDAQE/EBc1ChP/xAAhEQABAgUFAQAAAAAAAAAAAAABABEhcYHB8DFBkdHx4f/aAAgBAgEBPxAgIMpp9nTdQ8ylk8eHs0ZgSXfsC/Kf"
	"AiQkv//EACEQAAEDAwUBAQAAAAAAAAAAAAEAEUEhMVFhcZGh8IHB/9oACAEBAAE/ELGGgmIczqcIIADU29qj3IPHKeIAsuyEB2cOWTtg8A5KlA49gdouHbvw"
	"Q6CorHCIDUJQyzChoNpVqgfb2iiHz8TAkUYK/9k=";
static const char* const kBaseline3 = 
	"/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAA0JCgsKCA0LCgsODg0PEyAVExISEyccHhcgLikxMC4pLSwzOko+MzZGNywtQFdBRkxOUlNSMj5aYVpQYEpRUk//"
	"2wBDAQ4ODhMREyYVFSZPNS01T09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT0//wAARCAAYACgDASIAAhEBAxEB/8QA"
	"HwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkK"
	"FhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXG"
	"x8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/9oACAEBAAA/AOJjs0T7oDN7Vajtcdsnv7n0qzHaAADHH0/z71YS0PUg/l+dWYrPJAH3h90+oqGO"
	"1GcRrk+uKsx2megz2B9TViO07gfl/n0H61ZjtD6Zx+v+RVhLQcBuVPQ+lQx2pYY27R3qyloDjA4PA+nerKWvTgZ+n+farKWvYfh/SrMdrgfdyp7ehr//xAAf"
	"AQADAQEBAQEBAQEBAAAAAAAAAQIDBAUGBwgJCgv/xAC1EQACAQIEBAMEBwUEBAABAncAAQIDEQQFITEGEkFRB2FxEyIygQgUQpGhscEJIzNS8BVictEKFiQ0"
	"4SXxFxgZGiYnKCkqNTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqCg4SFhoeIiYqSk5SVlpeYmZqio6Slpqeoqaqys7S1tre4ubrCw8TF"
	"xsfIycrS09TV1tfY2dri4+Tl5ufo6ery8/T19vf4+fr/2gAIAQIRAD8A9F4hLSNvlt/wfX5dTnnidP6/r5foc/1lr4f/AEq3/D+pzzk7Jt3v/ml+v3nJOrLm"
	"aOGtiJxa9D//2gAIAQMRAD8A5MPiz28Piz2IYvQ/LMPVke3h6kj2adSVj//Z";

static void TestJpeg()
{
	std::printf( "[JPEG] the marker walk counts blocks\n" );

	// The reproduced file: refused at its second scan, having counted two walks of 256.
	const std::string rescan = BaselineRescanJpeg( 4096, 4096, 256 );
	Check( rescan.size() < 5000, "the rescan file is a few KB (" + std::to_string( rescan.size() ) + ")" );
	Refused( "a 4096x4096 baseline JPEG of 256 scans", rescan, "too_complex" );
	ImageFileCheck c = CheckImageFile( rescan, Limits() );
	const std::uint64_t oneWalk = 4ull * 512 * 512 * ( 64 + kJpegVisitCost );
	Check( c.work == 2 * oneWalk, "the walk stops at the second scan (" + Describe( c ) + ")" );
	c = CheckImageFile( BaselineRescanJpeg( 4096, 4096, 1 ), Limits() );
	Check( c.ok && c.work == oneWalk, "the same picture scanned once is accepted" );
	// A component listed twice in ONE scan is the same trick.
	{
		std::string j = JpegPrologue( 0xC0, 64, 64, 4 ) + JpegScan( 1, 4, 0, 0, 63, 0, 0 ) + JpegEnd();
		const std::size_t sos = j.rfind( std::string( "\xFF\xDA", 2 ) );
		j[sos + 7] = 1;   // component 2's id becomes 1
		Refused( "a baseline scan naming one component twice", j, "too_complex" );
	}
	// Progressive: the sum over the scans, hand-worked, then the cap.
	c = CheckImageFile( DenseProgressiveJpeg( 64, 64, 3, 4 ), Limits() );
	Check( c.ok && c.work == 3u * 64u * ( ( 1 + kJpegVisitCost ) + 3 * ( 63 + kJpegVisitCost ) ), "DC once and three full AC walks (" + Describe( c ) + ")" );
	const std::uint64_t acWalk = 512ull * 512 * ( 63 + kJpegVisitCost );
	const unsigned int most = static_cast<unsigned int>( ( kJpegMaxWork - 512ull * 512 * ( 1 + kJpegVisitCost ) ) / acWalk );   // one component
	Check( CheckImageFile( DenseProgressiveJpeg( 4096, 4096, 1, most + 1 ), Limits() ).ok, "the most full walks under the cap are accepted" );
	Refused( "one more", DenseProgressiveJpeg( 4096, 4096, 1, most + 2 ), "too_complex" );
	c = CheckImageFile( DenseProgressiveJpeg( 4096, 4096, 3, 5000 ), Limits() );
	Check( !c.ok && c.work <= kJpegMaxWork + acWalk, "the count stops at the first scan over the cap (" + Describe( c ) + ")" );
	// Huffman tables.
	{
		std::string tables;
		for( int i = 0; i < 20000; ++i ) tables += JpegOneCodeTable( 1, 0, 0 );
		std::string j = JpegPrologue( 0xC0, 64, 64, 3 );
		Refused( "a JPEG that redefines its tables 20000 times", j + tables + JpegScan( 1, 3, 0, 0, 63, 0, 0 ) + JpegEnd(), "too_complex" );
	}

	// Ordinary encoders' files.
	for( const char* b64 : { kProgressive10, kBaseline3 } ) {
		const std::string j = FromBase64( b64 );
		c = CheckImageFile( j, Limits() );
		Check( c.ok && c.width == 40 && c.height == 24 && c.bytes.size() == j.size(),
		       std::string( b64 == kBaseline3 ? "libjpeg's 3-scan baseline" : "libjpeg's standard 10-scan progressive" ) + " is accepted (" + Describe( c ) + ")" );
		std::size_t scans = 0;
		for( std::size_t at = j.find( std::string( "\xFF\xDA", 2 ) ); at != std::string::npos; at = j.find( std::string( "\xFF\xDA", 2 ), at + 2 ) ) ++scans;
		Check( scans == ( b64 == kBaseline3 ? 3u : 10u ), "the fixture has the scans it claims (" + std::to_string( scans ) + ")" );
	}

	// A motion photo: whatever follows EOI neither counts nor is handed on.
	std::string payload;
	for( int i = 0; i < 100000; ++i ) payload += std::string( "\xFF\xDA\xFF\xC4", 4 );
	c = CheckImageFile( SmallJpeg() + payload, Limits() );
	Check( c.ok && c.bytes.size() == SmallJpeg().size(), "a JPEG with a 400 KB appended payload is accepted, without the payload (" + Describe( c ) + ")" );

	// Dimensions come first, and structure damage is named as such.
	Refused( "a JPEG claiming 65000x65000", JpegClaiming( 65000, 65000 ), "bad_dimensions" );
	Refused( "a JPEG with no EOI", SmallJpeg().substr( 0, SmallJpeg().size() - 2 ), "decode_failed" );
	Refused( "a JPEG with no scan", JpegPrologue( 0xC0, 64, 64, 3 ) + JpegEnd(), "decode_failed" );
	Refused( "a JPEG with two frames", JpegPrologue( 0xC0, 64, 64, 3 ) + JpegPrologue( 0xC0, 64, 64, 3 ).substr( 2 ) + JpegScan( 1, 3, 0, 0, 63, 0, 0 ) + JpegEnd(), "decode_failed" );
	Refused( "an arithmetic-coded JPEG", JpegPrologue( 0xC9, 64, 64, 3 ) + JpegScan( 1, 3, 0, 0, 63, 0, 0 ) + JpegEnd(), "decode_failed" );
}

static void TestPng()
{
	std::printf( "[PNG] the compressed stream holds exactly the picture\n" );

	// The reproduced file: 15 GiB behind a 16x16 header.  Refused within one scratch buffer.
	const std::string flood = FloodPng( 960 );
	Check( flood.size() < AgentSession::kProjectImageMaxFileBytes, "the 15 GiB flood fits the file cap (" + std::to_string( flood.size() ) + " bytes)" );
	Refused( "a 16x16 PNG that inflates to 15 GiB", flood, "too_complex" );
	ImageFileCheck c = CheckImageFile( flood, Limits() );
	Check( c.workLimit == 16u * ( 1 + 48 ) && c.work <= c.workLimit + 64u * 1024u, "inflation stops at the surplus (" + Describe( c ) + ")" );

	// One byte either way, and a stream that never ends.
	const std::string raw( 16u * 49u, '\0' );
	auto png = []( const std::string& idat ) { return PngHeader( 16, 16 ) + PngChunk( "IDAT", idat ) + PngChunk( "IEND", "" ); };
	Check( CheckImageFile( png( ZlibStored( raw ) ), Limits() ).ok, "exactly the raw size is accepted" );
	Refused( "one raw byte too many", png( ZlibStored( raw + std::string( 1, '\0' ) ) ), "too_complex" );
	Refused( "one raw byte too few", png( ZlibStored( raw.substr( 1 ) ) ), "decode_failed" );
	Refused( "a stream cut before its end", png( ZlibStored( raw ).substr( 0, 400 ) ), "decode_failed" );
	Refused( "a PNG with no IDAT", PngHeader( 16, 16 ) + PngChunk( "IEND", "" ), "decode_failed" );
	// Deflate blocks that hold nothing cost a table build each.
	c = CheckImageFile( png( EmptyBlockFlood( 1000, 16u * 49u ) ), Limits() );
	Check( c.ok, "a thousand empty blocks are tolerated (" + Describe( c ) + ")" );
	Refused( "700000 empty deflate blocks", png( EmptyBlockFlood( 700000, 16u * 49u ) ), "too_complex" );
	// The stream may be split over any number of IDATs, empty ones included.
	{
		const std::string z = ZlibStored( raw );
		std::string chunks;
		for( std::size_t i = 0; i < z.size(); ++i ) chunks += PngChunk( "IDAT", z.substr( i, 1 ) ) + ( i % 7 ? "" : PngChunk( "IDAT", "" ) );
		Check( CheckImageFile( PngHeader( 16, 16 ) + chunks + PngChunk( "IEND", "" ), Limits() ).ok, "an IDAT split byte by byte is accepted" );
	}

	// The implied size, per depth / colour type / Adam7, against hand-worked values for 17x19.
	struct Row { unsigned int depth, type, interlace; std::uint64_t size; };
	const Row rows[] = {
		{ 1, 0, 0, 19u * ( 1 + 3 ) }, { 4, 3, 0, 19u * ( 1 + 9 ) }, { 8, 2, 0, 19u * ( 1 + 51 ) }, { 16, 6, 0, 19u * ( 1 + 136 ) },
		{ 8, 4, 0, 19u * ( 1 + 34 ) },
		// Adam7 of 17x19: passes 3x3, 2x3, 5x2, 4x5, 9x5, 8x10, 17x9.
		{ 8, 0, 1, 3u * 4 + 3u * 3 + 2u * 6 + 5u * 5 + 5u * 10 + 10u * 9 + 9u * 18 },
		{ 1, 0, 1, 3u * 2 + 3u * 2 + 2u * 2 + 5u * 2 + 5u * 3 + 10u * 2 + 9u * 4 },
		{ 16, 6, 1, 3u * 25 + 3u * 17 + 2u * 41 + 5u * 33 + 5u * 73 + 10u * 65 + 9u * 137 } };
	for( const Row& r : rows ) {
		const std::string head = PngHeaderEx( 17, 19, r.depth, r.type, r.interlace ) + ( r.type == 3 ? PngChunk( "PLTE", std::string( 48, 'p' ) ) : "" );
		c = CheckImageFile( head + PngChunk( "IDAT", ZlibStored( std::string( r.size, '\0' ) ) ) + PngChunk( "IEND", "" ), Limits() );
		Check( c.ok && c.workLimit == r.size, "depth " + std::to_string( r.depth ) + " type " + std::to_string( r.type ) +
		       ( r.interlace ? " interlaced" : "" ) + " implies " + std::to_string( r.size ) + " bytes (" + Describe( c ) + ")" );
	}
	Refused( "a depth / colour-type pair PNG does not have", PngHeaderEx( 17, 19, 4, 2, 0 ) + PngChunk( "IDAT", ZlibStored( raw ) ) + PngChunk( "IEND", "" ), "decode_failed" );
	// Text and profile chunks are dropped, not inflated.
	const std::string withText = SolidPng( 24, 24, 1, 2, 3, PngChunk( "zTXt", std::string( "k\0\0", 3 ) + ZeroFlood( 8 ) ) );
	c = CheckImageFile( withText, Limits() );
	Check( c.ok && c.bytes.size() == SolidPng( 24, 24, 1, 2, 3 ).size(), "a compressed text chunk never reaches the decoder" );

	// libpng writes one warning per repeated PLTE / tRNS: keep the first of each, and none after the pixels.
	std::string flooded = PngHeaderEx( 17, 19, 8, 3, 0 ) + PngChunk( "PLTE", std::string( 48, 'p' ) ) + PngChunk( "tRNS", "t" );
	const std::string plain = flooded;
	for( int i = 0; i < 1000; ++i ) flooded += PngChunk( "tRNS", "" ) + PngChunk( "PLTE", std::string( 48, 'q' ) );
	const std::string pixels = PngChunk( "IDAT", ZlibStored( std::string( 19u * 18u, '\0' ) ) );
	std::string after;
	for( int i = 0; i < 1000; ++i ) after += PngChunk( "PLTE", std::string( 48, 'r' ) ) + PngChunk( "tRNS", "" );
	const std::string end = PngChunk( "IEND", "" ), wanted = plain + pixels + end;
	c = CheckImageFile( flooded + pixels + after + end, Limits() );
	Check( c.ok && std::string( c.bytes.begin(), c.bytes.end() ) == wanted,
		"only the first palette and transparency chunk, before the pixels, reach the decoder (" + std::to_string( c.bytes.size() ) + " bytes)" );
	c = CheckImageFile( PngHeader( 16, 16 ) + PngChunk( "IDAT", ZlibStored( raw ) ) + after + end, Limits() );
	Check( c.ok && std::string( c.bytes.begin(), c.bytes.end() ) == PngHeader( 16, 16 ) + PngChunk( "IDAT", ZlibStored( raw ) ) + end,
		"none after the pixels reaches the decoder" );
}

static void TestDimensions()
{
	std::printf( "[dims] pixels and shape\n" );
	Refused( "a PNG wider than libpng reads", PngClaiming( 1000001, 16 ), "bad_dimensions" );
	ImageFileCheck c = CheckImageFile( PngClaiming( 1000000, 16 ), Limits() );
	Check( c.message.find( "too long and narrow" ) != std::string::npos, "and the reason is its shape, not damage (" + c.message + ")" );
	Refused( "32:1 at a limit of 32", PngClaiming( 1024, 32 ), "bad_dimensions" );
	Check( CheckImageFile( SolidPng( 1023, 32, 1, 1, 1 ), Limits() ).ok, "just under 32:1 is accepted" );
	Refused( "one pixel over the cap", PngClaiming( AgentSession::kProjectImageMaxPixels / 16 / 16 + 1, 256 ), "bad_dimensions" );
	Refused( "bytes that are not an image", "hello, world", "not_an_image" );
}

//----------------------------------------------------------------------
// --measure: no assertions.
//----------------------------------------------------------------------

static void Measure( int argc, char** argv )
{
	namespace fs = std::filesystem;
	const fs::path root = ScratchTestRoot( "rise_image_measure_" );
	std::error_code ec;
	fs::create_directories( root, ec );
	auto put = [&]( const char* name, const std::string& b ) { std::ofstream( root / name, std::ios::binary ).write( b.data(), (std::streamsize)b.size() ); };
	put( "s.RISEscene", "RISE ASCII SCENE 7\nstandard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n}\n\nfilm\n{\n\twidth 24\n\theight 24\n}\n\npinhole_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n" );
	const std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( ( root / "s.RISEscene" ).string() );
	if( !s ) { std::printf( "no session\n" ); return; }
	s->ArmOutputPathContainment();
	auto timeIt = [&]( const std::string& label, const std::string& bytes ) {
		put( "t", bytes );
		const ImageFileCheck c = CheckImageFile( bytes, Limits( 16 ) );
		const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
		const AgentSession::AgentSetReferenceImageResult r = s->SetReferenceImageFromFile( "m", "t" );
		const double sec = std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();
		std::printf( "  %7.3f s  %-46s %9zu bytes  %s%s  work %llu/%llu\n", sec, label.c_str(), bytes.size(), r.ok ? "ok" : "refused ",
			r.reason.c_str(), (unsigned long long)c.work, (unsigned long long)c.workLimit );
	};

	// The largest near-square and largest JPEG shapes the cap allows.
	unsigned int edge = 16;
	while( static_cast<unsigned long long>( edge + 16 ) * ( edge + 16 ) <= AgentSession::kProjectImageMaxPixels ) edge += 16;
	const std::string dims = std::to_string( edge ) + "^2 ";
	for( unsigned int n : { 3u, 4u } ) {
		timeIt( dims + std::to_string( n ) + "-component baseline", JpegPrologue( 0xC0, edge, edge, n ) + JpegScan( 1, n, 1, 0, 63, 0, 0 ) + JpegEnd() );
		timeIt( dims + std::to_string( n ) + "-component baseline, 16-bit codes", JpegPrologue( 0xC0, edge, edge, n ) +
			JpegOneCodeTable( 1, 1, 0x0F, 16 ) + JpegScan( 1, n, 1, 0, 63, 0, 0 ) + JpegEnd() );
		// As many walks as the cap admits: refinements, slow full bands, slow narrow bands, DC only.
		auto most = [&]( const std::string& label, bool slow, unsigned int se ) {
			unsigned int p = 2;
			while( CheckImageFile( DenseProgressiveJpeg( edge, edge, n, p + 1, slow, se ), Limits( 16 ) ).ok ) ++p;
			// Then bands of the next walk, component by component, until the cap is full.
			std::string j = DenseProgressiveJpeg( edge, edge, n, p, slow, se );
			j.resize( j.size() - 2 );
			for( unsigned int c = 1; c <= n; ++c )
				for( unsigned int band = se; band > 0; --band ) {
					const std::string more = j + JpegScan( c, c, 1, 1, band, 0, 2 );
					if( CheckImageFile( more + JpegEnd(), Limits( 16 ) ).ok ) { j = more; break; }
				}
			timeIt( dims + std::to_string( n ) + "-component progressive, " + std::to_string( p ) + "+ " + label, j + JpegEnd() );
		};
		most( "refinements", false, 63 );
		most( "slow full walks", true, 63 );
		most( "slow 8-band walks", true, 8 );
		most( "slow 1-band walks", true, 1 );
	}
	timeIt( "reproduced: baseline x256 scans", BaselineRescanJpeg( 4096, 4096, 256 ) );
	timeIt( "reproduced: 15 GiB IDAT", FloodPng( 960 ) );

	// PNG: 16-bit RGBA, Paeth-filtered, one bit of noise per byte as far as the file cap allows; and
	// as many empty deflate blocks as the check allows, over the same picture.
	for( unsigned int interlace : { 0u, 1u } ) {
		ImageFileCheck shape = CheckImageFile( PngHeaderEx( edge, edge, 16, 6, interlace ) + PngChunk( "IDAT", "" ) + PngChunk( "IEND", "" ), Limits( 16 ) );
		std::string raw( shape.workLimit, '\0' );
		std::uint32_t x = 1;
		for( std::size_t i = 0; i < raw.size(); ++i ) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; raw[i] = static_cast<char>( ( x >> 9 ) & 1 ); }
		// Filter bytes: Paeth everywhere, pass by pass.
		std::size_t at = 0;
		const unsigned int kX0[7] = { 0, 4, 0, 2, 0, 1, 0 }, kDX[7] = { 8, 8, 4, 4, 2, 2, 1 }, kY0[7] = { 0, 0, 4, 0, 2, 0, 1 }, kDY[7] = { 8, 8, 8, 4, 4, 2, 2 };
		for( int p = interlace ? 0 : 6; p < 7; ++p ) {
			const std::size_t pw = interlace ? ( edge - kX0[p] + kDX[p] - 1 ) / kDX[p] : edge, ph = interlace ? ( edge - kY0[p] + kDY[p] - 1 ) / kDY[p] : edge;
			for( std::size_t y = 0; y < ph; ++y ) { raw[at] = 4; at += 1 + pw * 8; }
		}
		{
			const unsigned int blocks = static_cast<unsigned int>( kPngBaseBlocks + raw.size() / kPngBytesPerBlock - 400 );
			timeIt( dims + "RGBA16" + ( interlace ? " interlaced" : "" ) + " " + std::to_string( blocks ) + " empty blocks",
				PngHeaderEx( edge, edge, 16, 6, interlace ) + PngChunk( "IDAT", EmptyBlockFlood( blocks, raw.size() ) ) + PngChunk( "IEND", "" ) );
		}
		{
			std::string data = raw;
			for( std::size_t i = data.size() / 8 * 5; i < data.size(); ++i ) if( data[i] == 1 ) data[i] = 0;   // under the file cap
			const std::string z = Deflate( data, 9, Z_RLE );
			const std::string f = PngHeaderEx( edge, edge, 16, 6, interlace ) + PngChunk( "IDAT", z ) + PngChunk( "IEND", "" );
			if( f.size() > AgentSession::kProjectImageMaxFileBytes ) { std::printf( "  (skipped: %zu bytes is over the file cap)\n", f.size() ); continue; }
			timeIt( dims + "RGBA16" + ( interlace ? " interlaced" : "" ) + " noise", f );
		}
	}
	for( int i = 0; i < argc; ++i ) {
		std::ifstream in( argv[i], std::ios::binary );
		timeIt( fs::path( argv[i] ).filename().string(), std::string( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() ) );
	}
	fs::remove_all( root, ec );
}

int main( int argc, char** argv )
{
	std::printf( "=== ImageFileCheckTest ===\n" );
	if( argc > 1 && std::string( argv[1] ) == "--measure" ) { Measure( argc - 2, argv + 2 ); return 0; }
	TestJpeg();
	TestPng();
	TestDimensions();
	std::printf( "ImageFileCheckTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
