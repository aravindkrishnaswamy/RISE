//////////////////////////////////////////////////////////////////////
//
//  ImageFileCheck.cpp - see ImageFileCheck.h (doc 93 P3).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "ImageFileCheck.h"

#include <algorithm>
#include <cstring>

#ifndef NO_PNG_SUPPORT
#include <zlib.h>
#endif

namespace RISE
{
	namespace Agent
	{
		namespace
		{
			unsigned int Byte_( const std::string& b, std::size_t at ) { return static_cast<unsigned char>( b[at] ); }
			unsigned int BE16_( const std::string& b, std::size_t at ) { return ( Byte_( b, at ) << 8 ) | Byte_( b, at + 1 ); }
			std::uint32_t BE32_( const std::string& b, std::size_t at )
			{
				return ( static_cast<std::uint32_t>( BE16_( b, at ) ) << 16 ) | BE16_( b, at + 2 );
			}

			bool Refuse_( ImageFileCheck& c, const char* reason, const std::string& message )
			{
				c.ok = false;
				c.bytes.clear();
				c.reason = reason;
				c.message = message;
				return false;
			}

			bool Damaged_( ImageFileCheck& c )
			{
				return Refuse_( c, "decode_failed", std::string( "the file starts like a " ) + ( c.isPng ? "PNG" : "JPEG" ) +
					" but its structure is damaged, truncated or not supported" );
			}

			bool CheckDimensions_( ImageFileCheck& c, const ImageFileLimits& l )
			{
				const std::string dims = std::to_string( c.width ) + "x" + std::to_string( c.height );
				const unsigned long long lo = std::min( c.width, c.height ), hi = std::max( c.width, c.height );
				if( lo < l.minEdge || lo * hi > l.maxPixels )
					return Refuse_( c, "bad_dimensions", "the image is " + dims + "; each edge must be at least " +
						std::to_string( l.minEdge ) + " pixels and the whole image at most " + std::to_string( l.maxPixels ) + " pixels" );
				if( l.maxAspect != 0 && hi >= lo * l.maxAspect )
					return Refuse_( c, "bad_dimensions", "the image is " + dims + ", too long and narrow: the long edge must be less than " +
						std::to_string( l.maxAspect ) + " times the short one, so that the reduced copy still has a usable width" );
				return true;
			}

			//----------------------------------------------------------------
			// PNG
			//----------------------------------------------------------------

			//! The size of the unfiltered scanline stream (one filter byte per
			//! row) for an image of this shape, over the Adam7 passes when
			//! interlaced.  0 for a depth / colour-type pair PNG does not have.
			std::uint64_t PngRawSize_( std::uint64_t w, std::uint64_t h, unsigned int depth, unsigned int colourType, bool adam7 )
			{
				unsigned int channels = 0;
				bool depthOk = false;
				const bool packed = depth == 1 || depth == 2 || depth == 4;
				switch( colourType ) {
					case 0: channels = 1; depthOk = packed || depth == 8 || depth == 16; break;
					case 2: channels = 3; depthOk = depth == 8 || depth == 16; break;
					case 3: channels = 1; depthOk = packed || depth == 8; break;
					case 4: channels = 2; depthOk = depth == 8 || depth == 16; break;
					case 6: channels = 4; depthOk = depth == 8 || depth == 16; break;
					default: break;
				}
				if( !depthOk ) return 0;
				const std::uint64_t bits = static_cast<std::uint64_t>( channels ) * depth;
				auto size = [bits]( std::uint64_t pw, std::uint64_t ph ) -> std::uint64_t {
					return ( pw == 0 || ph == 0 ) ? 0 : ph * ( 1 + ( pw * bits + 7 ) / 8 );
				};
				if( !adam7 ) return size( w, h );
				static const unsigned int kX0[7] = { 0, 4, 0, 2, 0, 1, 0 }, kDX[7] = { 8, 8, 4, 4, 2, 2, 1 };
				static const unsigned int kY0[7] = { 0, 0, 4, 0, 2, 0, 1 }, kDY[7] = { 8, 8, 8, 4, 4, 2, 2 };
				std::uint64_t total = 0;
				for( int p = 0; p < 7; ++p )
					total += size( w > kX0[p] ? ( w - kX0[p] + kDX[p] - 1 ) / kDX[p] : 0,
					               h > kY0[p] ? ( h - kY0[p] + kDY[p] - 1 ) / kDY[p] : 0 );
				return total;
			}

			struct Slice_ { std::size_t at, len; };

#ifndef NO_PNG_SUPPORT
			//! Inflate the IDAT slices into a scratch buffer, counting into
			//! c.work and stopping once it passes c.workLimit (by at most one
			//! scratch buffer) or the block count passes its own limit: both
			//! are `surplus`.  True when the stream ends at exactly that size.
			bool IdatIsExact_( const std::string& file, const std::vector<Slice_>& idat, ImageFileCheck& c, bool& surplus )
			{
				surplus = false;
				z_stream z;
				std::memset( &z, 0, sizeof( z ) );
				if( inflateInit( &z ) != Z_OK ) return false;
				std::vector<unsigned char> scratch( 64u * 1024u );
				int rc = Z_OK;
				const std::uint64_t maxBlocks = kPngBaseBlocks + c.workLimit / kPngBytesPerBlock;
				std::uint64_t blocks = 0;
				for( std::size_t i = 0; i < idat.size() && rc == Z_OK && !surplus; ++i ) {
					z.next_in  = reinterpret_cast<Bytef*>( const_cast<char*>( file.data() + idat[i].at ) );
					z.avail_in = static_cast<uInt>( idat[i].len );
					// Z_BLOCK returns at every block boundary; Z_BUF_ERROR means this slice is used up.
					int stalls = 0;
					while( rc == Z_OK && !surplus ) {
						z.next_out  = scratch.data();
						z.avail_out = static_cast<uInt>( scratch.size() );
						rc = inflate( &z, Z_BLOCK );
						c.work += scratch.size() - z.avail_out;
						if( rc == Z_OK && ( z.data_type & 128 ) ) ++blocks;
						surplus = c.work > c.workLimit || blocks > maxBlocks;
						if( rc == Z_BUF_ERROR ) {
							rc = Z_OK;
							if( z.avail_in == 0 || ++stalls > 1 ) break;
						}
					}
				}
				inflateEnd( &z );
				return rc == Z_STREAM_END && !surplus && c.work == c.workLimit;
			}
#endif

			bool CheckPng_( const std::string& file, const ImageFileLimits& limits, ImageFileCheck& c )
			{
				const std::size_t kSig = 8, kOverhead = 12;   // chunk length + type + crc
				std::vector<Slice_> keep, idat;
				unsigned int depth = 0, colourType = 0, interlace = 0;
				std::size_t at = kSig;
				bool first = true, ended = false, sawPalette = false, sawTransparency = false;
				while( !ended && file.size() - at >= kOverhead ) {
					const std::size_t len = BE32_( file, at );
					if( len > file.size() - at - kOverhead ) return Damaged_( c );
					const std::string type = file.substr( at + 4, 4 );
					if( first != ( type == "IHDR" ) ) return Damaged_( c );   // IHDR is the first chunk, and only the first
					if( first ) {
						if( len != 13 ) return Damaged_( c );
						c.width    = BE32_( file, at + 8 );
						c.height   = BE32_( file, at + 12 );
						depth      = Byte_( file, at + 16 );
						colourType = Byte_( file, at + 17 );
						interlace  = Byte_( file, at + 20 );
						if( !CheckDimensions_( c, limits ) ) return false;
						if( Byte_( file, at + 18 ) != 0 || Byte_( file, at + 19 ) != 0 || interlace > 1 ) return Damaged_( c );
						first = false;
					}
					ended = ( type == "IEND" );
					if( type == "IDAT" ) idat.push_back( Slice_{ at + 8, len } );
					// One palette and one transparency chunk, where the format puts them (before the
					// pixels).  libpng prints a warning for every further one, and 16 MiB holds a million.
					bool* const once = type == "PLTE" ? &sawPalette : type == "tRNS" ? &sawTransparency : nullptr;
					const bool keepOnce = once && !*once && idat.empty();
					if( keepOnce ) *once = true;
					if( ended || type == "IHDR" || type == "IDAT" || keepOnce )
						keep.push_back( Slice_{ at, len + kOverhead } );
					at += len + kOverhead;
				}
				if( !ended ) return Damaged_( c );
				c.workLimit = PngRawSize_( c.width, c.height, depth, colourType, interlace == 1 );
				if( c.workLimit == 0 ) return Damaged_( c );
#ifndef NO_PNG_SUPPORT
				bool surplus = false;
				if( !IdatIsExact_( file, idat, c, surplus ) )
					return surplus ? Refuse_( c, "too_complex", "the PNG's compressed data holds more than its " +
						std::to_string( c.width ) + "x" + std::to_string( c.height ) + " pixels, or is cut into far more pieces "
						"than any ordinary encoder makes" ) : Damaged_( c );
#else
				return Refuse_( c, "decode_failed", "this build has no PNG support" );
#endif
				c.bytes.reserve( file.size() );
				c.bytes.insert( c.bytes.end(), file.begin(), file.begin() + kSig );
				for( const Slice_& s : keep )
					c.bytes.insert( c.bytes.end(), file.begin() + static_cast<std::ptrdiff_t>( s.at ),
					                file.begin() + static_cast<std::ptrdiff_t>( s.at + s.len ) );
				return true;
			}

			//----------------------------------------------------------------
			// JPEG
			//----------------------------------------------------------------

			struct JpegFrame_
			{
				bool         seen = false, progressive = false;
				unsigned int components = 0;
				unsigned int id[4] = { 0, 0, 0, 0 }, h[4] = { 0, 0, 0, 0 }, v[4] = { 0, 0, 0, 0 };
				std::uint64_t mcus = 0;                          //!< whole interleaved units
				std::uint64_t alone[4] = { 0, 0, 0, 0 };         //!< blocks visited when the component is scanned alone
				unsigned int scans[4] = { 0, 0, 0, 0 };          //!< how often each component has been scanned
			};

			//! The frame header, with stb's own block geometry
			//! (stbi__process_frame_header).  `at` is the segment's length field.
			bool ParseFrame_( const std::string& f, std::size_t at, std::size_t len, bool progressive, ImageFileCheck& c, JpegFrame_& fr )
			{
				if( fr.seen || len < 11 || Byte_( f, at + 2 ) != 8 ) return false;
				c.height = BE16_( f, at + 3 );
				c.width  = BE16_( f, at + 5 );
				fr.components = Byte_( f, at + 7 );
				if( c.width == 0 || c.height == 0 || fr.components < 1 || fr.components > 4 || fr.components == 2 ||
				    len != 8 + 3 * static_cast<std::size_t>( fr.components ) ) return false;
				unsigned int hMax = 1, vMax = 1;
				for( unsigned int i = 0; i < fr.components; ++i ) {
					fr.id[i] = Byte_( f, at + 8 + 3 * i );
					fr.h[i]  = Byte_( f, at + 9 + 3 * i ) >> 4;
					fr.v[i]  = Byte_( f, at + 9 + 3 * i ) & 15;
					if( fr.h[i] < 1 || fr.h[i] > 4 || fr.v[i] < 1 || fr.v[i] > 4 ) return false;
					hMax = std::max( hMax, fr.h[i] );
					vMax = std::max( vMax, fr.v[i] );
				}
				fr.mcus = static_cast<std::uint64_t>( ( c.width + hMax * 8 - 1 ) / ( hMax * 8 ) ) *
				          ( ( c.height + vMax * 8 - 1 ) / ( vMax * 8 ) );
				for( unsigned int i = 0; i < fr.components; ++i ) {
					const std::uint64_t x = ( c.width * fr.h[i] + hMax - 1 ) / hMax, y = ( c.height * fr.v[i] + vMax - 1 ) / vMax;
					fr.alone[i] = ( ( x + 7 ) / 8 ) * ( ( y + 7 ) / 8 );
				}
				fr.progressive = progressive;
				fr.seen = true;
				c.workLimit = kJpegMaxWork;
				return true;
			}

			//! One scan header: add the work of the scan it starts.
			bool CountScan_( const std::string& f, std::size_t at, std::size_t len, ImageFileCheck& c, JpegFrame_& fr )
			{
				if( !fr.seen || len < 8 ) return Damaged_( c );
				const unsigned int n = Byte_( f, at + 2 );
				if( n < 1 || n > fr.components || len != 6 + 2 * static_cast<std::size_t>( n ) ) return Damaged_( c );
				// Which coefficients each visit decodes (stbi__parse_entropy_coded_data): all 64 in a
				// sequential file; in a progressive one the DC alone, or the band ss..se.
				unsigned int coefficients = 64;
				if( fr.progressive ) {
					const unsigned int ss = Byte_( f, at + 3 + 2 * n ), se = Byte_( f, at + 4 + 2 * n );
					if( ss > se || se > 63 ) return Damaged_( c );
					coefficients = ( ss == 0 || n > 1 ) ? 1 : se - ss + 1;
				}
				bool repeated = false;
				for( unsigned int i = 0; i < n; ++i ) {
					const unsigned int id = Byte_( f, at + 3 + 2 * i );
					unsigned int k = 0;
					while( k < fr.components && fr.id[k] != id ) ++k;
					if( k == fr.components ) return Damaged_( c );
					c.work += ( n == 1 ? fr.alone[k] : fr.mcus * fr.h[k] * fr.v[k] ) * ( coefficients + kJpegVisitCost );
					repeated = ++fr.scans[k] > 1 || repeated;
				}
				if( !fr.progressive && repeated )
					return Refuse_( c, "too_complex", "the JPEG is not progressive, yet scans the same component more than once" );
				if( c.work > c.workLimit )
					return Refuse_( c, "too_complex", "the JPEG's scans walk the picture more times over than ordinary encoders do at " +
						std::to_string( c.width ) + "x" + std::to_string( c.height ) + "; save it again as a plain JPEG or a PNG" );
				return true;
			}

			bool CheckJpeg_( const std::string& f, const ImageFileLimits& limits, ImageFileCheck& c )
			{
				JpegFrame_ fr;
				std::size_t at = 2, huffmanBytes = 0;
				bool inScan = false, sawScan = false;
				for( ;; ) {
					// To the next marker.  Inside a scan that is the next FF that is not a stuffed zero, a restart or a TEM.
					if( inScan ) {
						const void* p = at < f.size() ? std::memchr( f.data() + at, 0xFF, f.size() - at ) : nullptr;
						if( !p ) return Damaged_( c );
						at = static_cast<std::size_t>( static_cast<const char*>( p ) - f.data() );
					}
					if( at >= f.size() || Byte_( f, at ) != 0xFF ) return Damaged_( c );
					while( at < f.size() && Byte_( f, at ) == 0xFF ) ++at;
					if( at >= f.size() ) return Damaged_( c );
					const unsigned int m = Byte_( f, at++ );
					if( inScan && ( m == 0x00 || m == 0x01 || ( m >= 0xD0 && m <= 0xD7 ) ) ) continue;
					if( m == 0xD9 ) {
						if( !sawScan ) return Damaged_( c );
						c.bytes.assign( f.begin(), f.begin() + static_cast<std::ptrdiff_t>( at ) );   // nothing past EOI
						return true;
					}
					const bool wasInScan = inScan;
					inScan = false;
					if( m == 0x01 ) continue;
					if( m == 0x00 || ( m >= 0xD0 && m <= 0xD8 ) ) return Damaged_( c );
					if( f.size() - at < 2 ) return Damaged_( c );
					const std::size_t len = BE16_( f, at );
					if( len < 2 || len > f.size() - at ) return Damaged_( c );
					if( m == 0xC0 || m == 0xC1 || m == 0xC2 ) {
						if( !ParseFrame_( f, at, len, m == 0xC2, c, fr ) ) return Damaged_( c );
						if( !CheckDimensions_( c, limits ) ) return false;
					}
					else if( m == 0xC4 ) {
						huffmanBytes += len;
						if( huffmanBytes > kJpegMaxHuffmanBytes )
							return Refuse_( c, "too_complex", "the JPEG redefines its Huffman tables more often than any ordinary encoder does" );
					}
					else if( m == 0xDA ) {
						if( !CountScan_( f, at, len, c, fr ) ) return false;
						inScan = sawScan = true;
					}
					else if( m == 0xDC ) inScan = wasInScan;   // DNL sits inside a scan
					else if( m >= 0xC3 && m <= 0xCF ) return Damaged_( c );   // lossless, hierarchical, arithmetic: stb has none of them
					at += len;
				}
			}
		}

		ImageFileCheck CheckImageFile( const std::string& file, const ImageFileLimits& limits )
		{
			ImageFileCheck c;
			c.isPng = file.compare( 0, 8, "\x89PNG\r\n\x1a\n", 8 ) == 0;
			if( !c.isPng && file.compare( 0, 3, "\xFF\xD8\xFF", 3 ) != 0 ) {
				Refuse_( c, "not_an_image", "the file is not a PNG or JPEG image (decided by its content, not its extension)" );
				return c;
			}
			c.ok = c.isPng ? CheckPng_( file, limits, c ) : CheckJpeg_( file, limits, c );
			return c;
		}
	}
}
