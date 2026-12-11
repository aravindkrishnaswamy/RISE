//////////////////////////////////////////////////////////////////////
//
//  ImageFileCheck.h - doc 93 P3: bound the WORK of decoding an image file
//    an external harness names, before any decoder sees it.
//
//    WHY.  A dimension cap bounds memory, not time.  A JPEG decoder walks
//    every block of the picture once per scan, so a few kilobytes of empty
//    scans cost minutes; a PNG's compressed stream can inflate to
//    gigabytes whatever its header says.  The GUI's main thread waits for
//    the call in flight when the user revokes access or switches scenes
//    (AgentHarnessEndpoint.h), so that time is the user's.
//
//    WHAT.  CheckImageFile reads the file's structure only -- no pixel is
//    decoded -- and either refuses it with a category or returns the bytes
//    to hand to the decoder, with the decode's work counted:
//
//      * JPEG: a marker walk from SOI to EOI.  Work = over all scans, the
//        8x8 blocks stb visits (by its own frame and scan geometry) times
//        the coefficients each visit may decode plus kJpegVisitCost; the
//        sum is capped at kJpegMaxWork.  On top of that a baseline /
//        extended file may scan each component once only.  Huffman-table
//        bytes are bounded too (each table rebuilds a lookup).  Nothing
//        after EOI is looked at or handed on, so an appended payload (a
//        motion photo's video) neither costs nor counts.
//      * PNG: only the chunks the pixels need are kept, the palette and the
//        transparency once each (libpng would inflate up to 1000 compressed
//        text / profile chunks of 8 MB, and print a line per repeat), and
//        the IDAT stream is inflated into a small scratch buffer, stopping
//        at the raw size IHDR implies (depth, colour type, Adam7).  Work =
//        raw bytes; one byte more, or fewer, refuses the file.  The number
//        of deflate blocks is bounded too: an empty block costs a few input
//        bytes and a whole table build.
//
//    The walk is at least as strict as the decoder behind it: where stb
//    would stop or fail, this refuses or counts more, never less.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_IMAGEFILECHECK_
#define RISE_AGENT_IMAGEFILECHECK_

#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		//! What a block visit costs besides its coefficients, in coefficients.
		static constexpr unsigned int kJpegVisitCost = 8;
		//! The most work in one JPEG (see above): about a second of the
		//! costliest entropy data (ImageFileCheckTest --measure).  A 4096x4096
		//! picture with no chroma subsampling uses 57M as baseline, 147M with
		//! libjpeg's standard 10-scan progressive script, and about 200M with
		//! three refinements of luma and two of chroma, as deep as mozjpeg's
		//! scripts go; with 4:2:0 chroma about half.  Progressive CMYK uses 232M.
		static constexpr std::uint64_t kJpegMaxWork = 236u * 1000u * 1000u;
		//! The most Huffman-table (DHT) bytes in one JPEG: hundreds of
		//! tables, where real files carry at most a few per scan.
		static constexpr std::size_t kJpegMaxHuffmanBytes = 256u * 1024u;
		//! The most deflate blocks in a PNG's stream: this many, plus one per
		//! kPngBytesPerBlock raw bytes.  Encoders put thousands of bytes in a
		//! block, or end one per row or so.
		static constexpr std::uint64_t kPngBaseBlocks    = 4096;
		static constexpr std::uint64_t kPngBytesPerBlock = 1024;

		struct ImageFileLimits
		{
			unsigned int       minEdge   = 1;
			unsigned long long maxPixels = 0;
			//! The long edge must be LESS than this many times the short one
			//! (0 = no rule).
			unsigned int       maxAspect = 0;
		};

		struct ImageFileCheck
		{
			bool                       ok = false;
			bool                       isPng = false;   //!< else JPEG (meaningful once recognised)
			unsigned int               width = 0, height = 0;
			std::vector<unsigned char> bytes;           //!< what the decoder gets (ok only)
			//! PNG: raw bytes inflated, and the size IHDR implies.  JPEG: the
			//! sum the file header describes, and kJpegMaxWork.  Set on a
			//! refusal too, so a test can assert the work done, not the time.
			std::uint64_t              work = 0, workLimit = 0;
			//! "" when ok, else "not_an_image", "bad_dimensions",
			//! "decode_failed" or "too_complex".
			std::string                reason;
			std::string                message;         //!< never quotes file content
		};

		//! See the file header.  `file` is the whole file.
		ImageFileCheck CheckImageFile( const std::string& file, const ImageFileLimits& limits );
	}
}

#endif
