//////////////////////////////////////////////////////////////////////
//
//  AbiAndCodeInvariantsTest.cpp - Mechanical guardrails for ABI,
//    false-green test prevention, and core library code invariants:
//      1. No -ffast-math-foldable NaN/Inf control-flow sentinels in tests/
//      2. Capturing IRasterizerOutput sinks disable OIDN denoise
//      3. IJob vtable append-only + full normalized signature manifest
//      4. Resolved-config provenance parameter ratchet (Job + encoders)
//      5. Full-sphere NEE bit-identity & ScattersFullSphere() allowlist
//      6. Cross-object `signals` closed-writer census
//      7. Painter `ri` field read census vs L2 ExpressionMemo::ProgramKey
//      8. DL-386 unclamped reflectance read ban in src/Library/Materials/
//      9. Agent verb-set enumeration parity & GUI edit-refusal retry gate
//     10. Context-compaction budget wiring parity across macOS & Windows
//     11. read_viewport reason-code surface registry
//     12. Projected-Heun & Metal resident-transport owner invariants
//     13. Doc 92 S7 output-path descriptor flag tripwire
//     14. Doc 92 S13 in-app chat tool table (kToolDefs) freeze pin
//
//  Split from SourceHygieneTest.cpp.
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <cstring>
#include <functional>
#include <system_error>
#include "../src/Library/Agent/Json.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/Parsers/ChunkParserRegistry.h"   // (13) doc 92 S7 output-path tripwire

namespace fs = std::filesystem;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) { passCount++; }
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

// Windows is UNMAINTAINED (kept in tree, best effort, not gated): Windows-side
// parity results are printed but never counted as failures.
static void WindowsInfo( bool condition, const std::string& testName )
{
	if( condition ) { std::cout << "  [windows-unmaintained] ok: " << testName << std::endl; }
	else { std::cout << "  [windows-unmaintained] DRIFT (informational, not a failure): " << testName << std::endl; }
}

static const char* kForbidden[] = {
	"std::nan(",
	"quiet_NaN(",
	"signaling_NaN(",
	"::infinity(",
};

static fs::path FindTestsDir()
{
	const char* candidates[] = { "tests", "../tests", "../../tests", "../../../tests" };
	for( const char* c : candidates ) {
		fs::path p( c );
		if( fs::exists( p / "AbiAndCodeInvariantsTest.cpp" ) ) { return p; }
	}
	return fs::path();
}

static std::string SlurpFile( const fs::path& f )
{
	std::ifstream in( f, std::ios::binary | std::ios::ate );
	if( !in ) { return std::string(); }
	const std::streamsize sz = in.tellg();
	if( sz <= 0 ) { return std::string(); }
	std::string s( static_cast<std::size_t>( sz ), '\0' );
	in.seekg( 0, std::ios::beg );
	in.read( &s[0], sz );
	if( s.find( '\r' ) != std::string::npos ) {
		std::string::size_type w = 0;
		for( std::string::size_type r = 0; r < s.size(); ++r ) {
			if( s[r] == '\r' && r + 1 < s.size() && s[r + 1] == '\n' ) { continue; }
			s[w++] = s[r];
		}
		s.resize( w );
	}
	return s;
}

static std::string StripCommentsPreservingLayout( const std::string& src )
{
	std::string out = src;
	const size_t n = src.size();
	size_t i = 0;
	while( i < n ) {
		// Comments FIRST: an apostrophe inside prose ("don't") must never be
		// mistaken for the start of a character literal.
		if( src[i] == '/' && i + 1 < n && src[i + 1] == '/' ) {
			while( i < n && src[i] != '\n' ) { out[i] = ' '; ++i; }
			continue;
		}
		if( src[i] == '/' && i + 1 < n && src[i + 1] == '*' ) {
			out[i] = ' '; out[i + 1] = ' ';
			i += 2;
			while( i < n ) {
				if( src[i] == '*' && i + 1 < n && src[i + 1] == '/' ) {
					out[i] = ' '; out[i + 1] = ' '; i += 2; break;
				}
				if( src[i] != '\n' ) { out[i] = ' '; }
				++i;
			}
			continue;
		}
		if( src[i] == '"' || src[i] == '\'' ) {
			const char quote = src[i];
			++i;
			while( i < n ) {
				if( src[i] == '\\' ) { i += 2; continue; }
				if( src[i] == quote || src[i] == '\n' ) { ++i; break; }
				++i;
			}
			continue;
		}
		++i;
	}
	return out;
}

// ---- IJob vtable-manifest extraction (hardened to full signatures) -------
// IJob is a public abstract interface: its virtual DECLARATION ORDER *and*
// each virtual's exact parameter list are the vtable ABI.  A name-only diff
// is blind to a trailing DEFAULTED parameter appended to an EXISTING
// virtual -- that still changes the caller-visible signature (and, if it
// were ever a real overload resolution change, the vtable slot's calling
// convention) without moving its position in the list.  This is not
// hypothetical: the doc-88 S7 review (2026-08-20) found two IJob virtuals
// that had grown a trailing defaulted parameter with the name-only manifest
// staying green throughout.  See docs/VITREOUS_ENAMEL.md:894-899 and
// docs/gui/RENDER_COORDINATOR.md:1237-1239 for why any pure-virtual
// signature change on a shipped interface is an ABI event.
//
// A single IJob virtual: its NAME (identifier before '(', used for the
// classified diagnostics below) and its FULL NORMALIZED SIGNATURE (used for
// the actual equality check).
struct IJobVirtualDecl
{
	std::string name;
	std::string signature;
};

// Normalize a raw (possibly multi-line, arbitrarily indented) declaration
// into one canonical single-line string: collapse every whitespace run to a
// single space, trim the ends, then delete spaces adjacent to structural
// punctuation.  This makes the signature comparison invariant to reflow/
// reindent -- IJob.h writes one parameter per line with a trailing
// `///< [in] ...` doxygen comment (already blanked by the caller via
// StripCommentsPreservingLayout), but nothing about the ABI depends on that
// layout, so the pin must not either.
static std::string NormalizeDeclSignature( const std::string& raw )
{
	std::string collapsed;
	collapsed.reserve( raw.size() );
	bool inSpace = false;
	for( char c : raw ) {
		if( isspace( (unsigned char)c ) ) {
			if( !inSpace && !collapsed.empty() ) { collapsed += ' '; }
			inSpace = true;
		} else {
			collapsed += c;
			inSpace = false;
		}
	}
	while( !collapsed.empty() && collapsed.back() == ' ' ) { collapsed.pop_back(); }

	static const std::string kTight = "()[],=;*&";
	std::string out;
	out.reserve( collapsed.size() );
	for( size_t i = 0; i < collapsed.size(); ++i ) {
		if( collapsed[i] == ' ' ) {
			const bool prevTight = !out.empty() && kTight.find( out.back() ) != std::string::npos;
			const bool nextTight = ( i + 1 < collapsed.size() )
			                       && kTight.find( collapsed[i + 1] ) != std::string::npos;
			if( prevTight || nextTight ) { continue; }
		}
		out += collapsed[i];
	}
	return out;
}

// Step over a string/char literal starting at s[p] (if any), honoring
// backslash escapes, and return the index just past its closing quote
// (clamped to s.size() if unterminated); otherwise return p unchanged.
// WHY: StripCommentsPreservingLayout deliberately preserves literal
// CONTENTS (only comments are blanked), so a `)`, `;`, or `{` inside a
// default-argument string/char literal (e.g. `const char* s = ")print;"`)
// is a LIVE character to the bracket/terminator scans below -- without
// stepping over the whole literal atomically, that character desyncs the
// walk exactly the way an un-skipped comment byte would (round-20's
// concern, mirrored here one abstraction lower).
//
// DISCLOSED RESIDUAL: this helper has no notion of C++14 digit separators
// (`1'000'000`) -- an ODD count of `'` in a declaration would open a bogus
// char literal and swallow text up to the next quote elsewhere.  Verified
// fail-LOUD, never fail-silent (round-2 review harness): the desync grosses
// out extraction into a count/prefix mismatch or a failed >200 sanity
// check; it cannot keep the gate green while hiding a change.  IJob.h has
// no digit separators today.  If one ever lands in a default argument,
// teach this helper that a `'` following a digit is a separator, not a
// literal delimiter.
static size_t SkipLiteral( const std::string& s, size_t p )
{
	if( p >= s.size() || ( s[p] != '"' && s[p] != '\'' ) ) { return p; }
	const char quote = s[p];
	++p;
	while( p < s.size() ) {
		if( s[p] == '\\' ) { p += 2; continue; }
		if( s[p] == quote ) { return p + 1; }
		++p;
	}
	return s.size();
}

// Extract the ordered virtual-method declarations from `strippedText`, which
// must already have comments blanked (StripCommentsPreservingLayout) so a
// brace or the word `virtual` inside a comment cannot desynchronize the
// walk (round-20 concern, mirrored here for this parser).
//
// Not every IJob virtual is a bare `= 0;` pure virtual -- a substantial
// minority (the append-only-tail conveniences, e.g. `ExchangeProgress`,
// `GetCstDocument`, `GetSuppressFileRasterizerOutputs`) carry an inline
// DEFAULT BODY instead: `virtual T Name( ... ) { return x; }`.  A first
// version of this parser accumulated raw declaration text up to the FIRST
// `;` it saw -- which, for a bodied virtual, is the `;` INSIDE `return x;`,
// truncating the declaration before its closing `}` and corrupting both the
// name-adjacent text and the normalized signature.  The fix: find the
// parameter list's own closing `)` by bracket-depth matching (`(`/`)` and
// `[`/`]` share one counter, so a nested call or an array-size parameter
// inside a default value doesn't end the list early), then from there scan
// for the declaration's TRUE terminator -- a bare `;`, or a `{ ... }` body
// matched by brace depth and its optional trailing `;`.
static std::vector<IJobVirtualDecl> ExtractVirtualDecls( const std::string& strippedText )
{
	std::vector<IJobVirtualDecl> out;
	const size_t n = strippedText.size();

	// Locate `class IJob`'s body.  Skip a forward declaration (`;` reached
	// before `{`) and keep searching -- defensive, real headers don't do
	// this, but it costs nothing to handle.  Brace-match from the opening
	// `{` to find the body's end.
	size_t bodyStart = std::string::npos, bodyEnd = std::string::npos;
	size_t searchFrom = 0;
	while( searchFrom < n ) {
		const size_t k = strippedText.find( "class IJob", searchFrom );
		if( k == std::string::npos ) { break; }
		const size_t afterName = k + 10;
		searchFrom = afterName;
		if( afterName < n && ( isalnum( (unsigned char)strippedText[afterName] )
		                        || strippedText[afterName] == '_' ) ) {
			continue;   // e.g. "class IJobFoo" -- not our class
		}
		size_t p = afterName;
		while( p < n && strippedText[p] != '{' && strippedText[p] != ';' ) { ++p; }
		if( p >= n || strippedText[p] != '{' ) { continue; }   // forward decl; keep looking
		bodyStart = p;
		int depth = 0;
		for( ; p < n; ++p ) {
			if( strippedText[p] == '"' || strippedText[p] == '\'' ) {
				p = SkipLiteral( strippedText, p ) - 1;   // -1: the for's ++p resumes just past it
				continue;
			}
			if( strippedText[p] == '{' ) { ++depth; }
			else if( strippedText[p] == '}' ) { --depth; if( depth == 0 ) { bodyEnd = p; break; } }
		}
		break;
	}
	if( bodyStart == std::string::npos || bodyEnd == std::string::npos ) { return out; }

	size_t i = bodyStart + 1;
	while( i < bodyEnd ) {
		const size_t b = strippedText.find_first_not_of( " \t\r\n", i );
		if( b == std::string::npos || b >= bodyEnd ) { break; }

		// Match an optional leading `inline` token, then a mandatory
		// `virtual` token, each followed by ANY whitespace character -- not
		// just the literal byte ' '.  The original check compared 8 literal
		// bytes ("virtual "), which silently skipped `virtual\t...` (tab)
		// and `inline virtual ...` (the `inline` prefix moves `virtual` off
		// the declaration's first byte).  A skipped virtual today only
		// fails loudly because dropping a mid-list entry shifts every later
		// slot -- don't rely on that side effect; match the tokens properly.
		size_t cursor = b;
		if( strippedText.compare( cursor, 6, "inline" ) == 0
		    && cursor + 6 < bodyEnd && isspace( (unsigned char)strippedText[cursor + 6] ) ) {
			cursor += 6;
			while( cursor < bodyEnd && isspace( (unsigned char)strippedText[cursor] ) ) { ++cursor; }
		}
		if( strippedText.compare( cursor, 7, "virtual" ) != 0
		    || cursor + 7 >= bodyEnd || !isspace( (unsigned char)strippedText[cursor + 7] ) ) {
			// Not a declaration start -- skip to the next line so we don't
			// rescan the same non-virtual content byte by byte.
			const size_t nl = strippedText.find( '\n', b );
			i = ( nl == std::string::npos || nl >= bodyEnd ) ? bodyEnd : nl + 1;
			continue;
		}

		const size_t paren = strippedText.find( '(', b );
		if( paren == std::string::npos || paren >= bodyEnd ) { break; }   // malformed tail

		size_t nameEnd = paren;
		while( nameEnd > b && ( strippedText[nameEnd - 1] == ' ' || strippedText[nameEnd - 1] == '\t' ) ) {
			--nameEnd;
		}
		size_t nameStart = nameEnd;
		while( nameStart > b && ( isalnum( (unsigned char)strippedText[nameStart - 1] )
		                          || strippedText[nameStart - 1] == '_' ) ) {
			--nameStart;
		}

		// Destructor detection: a `~` DIRECTLY ahead of the extracted name
		// (whitespace allowed between).  The earlier rule -- "any `~` between
		// the declaration start and the `(`" -- would also have classified a
		// hypothetical `virtual X& operator~()` as a destructor and dropped
		// it silently untracked (round-2 review).  No operator overload
		// exists on IJob today; if one ever lands, it extracts with an EMPTY
		// name (an operator's token ends in punctuation, not an identifier
		// char) but its FULL signature still pins below -- the name only
		// feeds the classified diagnostics, the gate compares signatures.
		size_t beforeName = nameStart;
		while( beforeName > b && ( strippedText[beforeName - 1] == ' '
		                           || strippedText[beforeName - 1] == '\t' ) ) {
			--beforeName;
		}
		const bool isDtor = ( nameStart < nameEnd )
		                    && ( beforeName > b && strippedText[beforeName - 1] == '~' );

		// Find the parameter list's matching close paren.  `(`/`)` and
		// `[`/`]` share one depth counter -- a nested call or an array-size
		// parameter inside a default value must not end the list early.
		size_t p = paren;
		int bracketDepth = 0;
		for( ; p < bodyEnd; ++p ) {
			const char c = strippedText[p];
			if( c == '"' || c == '\'' ) {
				p = SkipLiteral( strippedText, p ) - 1;   // -1: the for's ++p resumes just past it
				continue;
			}
			if( c == '(' || c == '[' ) { ++bracketDepth; }
			else if( c == ')' || c == ']' ) {
				--bracketDepth;
				if( bracketDepth == 0 ) { ++p; break; }
			}
		}

		// From just past the parameter list, find the TRUE terminator: a
		// bare `;` (the `= 0;` pure-virtual case), or a `{ ... }` body
		// matched by brace depth, plus its optional trailing `;`.
		size_t declEnd = std::string::npos;
		for( ; p < bodyEnd; ++p ) {
			const char c = strippedText[p];
			if( c == '"' || c == '\'' ) {
				p = SkipLiteral( strippedText, p ) - 1;   // -1: the for's ++p resumes just past it
				continue;
			}
			if( c == '{' ) {
				int braceDepth = 1;
				++p;
				for( ; p < bodyEnd; ++p ) {
					if( strippedText[p] == '"' || strippedText[p] == '\'' ) {
						p = SkipLiteral( strippedText, p ) - 1;
						continue;
					}
					if( strippedText[p] == '{' ) { ++braceDepth; }
					else if( strippedText[p] == '}' ) {
						--braceDepth;
						if( braceDepth == 0 ) { ++p; break; }
					}
				}
				const size_t q = strippedText.find_first_not_of( " \t\r\n", p );
				if( q != std::string::npos && q < bodyEnd && strippedText[q] == ';' ) { p = q + 1; }
				declEnd = p;
				break;
			}
			if( c == ';' ) { declEnd = p + 1; break; }
		}
		if( declEnd == std::string::npos || declEnd > bodyEnd ) { break; }   // malformed; stop

		if( !isDtor ) {
			// An empty name (operator overload) is still PUSHED: its full
			// signature is what the gate compares, so a change to it cannot
			// go silently green.
			const std::string name = strippedText.substr( nameStart, nameEnd - nameStart );
			out.push_back( IJobVirtualDecl{
				name, NormalizeDeclSignature( strippedText.substr( b, declEnd - b ) ) } );
		}
		i = declEnd;
	}
	return out;
}


// A run of contiguous prose: consecutive `//` lines, one `/* */` block, or a
// run of adjacent string literals (which C++ concatenates, and which is how
// every multi-line model-facing tool description in this repo is written).
struct ProseBlock
{
	std::string text;
	std::vector<std::pair<size_t,int>> starts;   // (offset in text, source line)
	const char* kind = "comment";

	int LineAt( size_t off ) const
	{
		int best = starts.empty() ? 0 : starts.front().second;
		for( const auto& s : starts ) { if( s.first <= off ) { best = s.second; } else { break; } }
		return best;
	}
	void Append( const std::string& seg, int lineNo )
	{
		if( !text.empty() ) { text += " "; }
		starts.push_back( std::make_pair( text.size(), lineNo ) );
		text += seg;
	}
};

// Decode the escapes a model-facing literal actually uses.  `\"` matters most:
// these descriptions quote verb names and JSON keys.
static std::string DecodeLiteral( const std::string& raw )
{
	std::string s;
	for( size_t i = 0; i < raw.size(); ++i ) {
		if( raw[i] != '\\' || i + 1 >= raw.size() ) { s += raw[i]; continue; }
		const char e = raw[++i];
		if( e == 'n' || e == 't' || e == 'r' ) { s += ' '; }
		else { s += e; }
	}
	return s;
}

static std::vector<ProseBlock> ExtractProseBlocks( const std::string& src )
{
	std::vector<ProseBlock> out;
	const size_t n = src.size();

	ProseBlock lineRun;  int lineRunLast = -1;
	ProseBlock strRun;   size_t strRunEnd = std::string::npos;
	lineRun.kind = "comment";
	strRun.kind  = "string";

	auto flushLines = [&]() {
		if( !lineRun.text.empty() ) { out.push_back( lineRun ); }
		lineRun = ProseBlock(); lineRun.kind = "comment"; lineRunLast = -1;
	};
	auto flushStrings = [&]() {
		if( !strRun.text.empty() ) { out.push_back( strRun ); }
		strRun = ProseBlock(); strRun.kind = "string"; strRunEnd = std::string::npos;
	};

	int line = 1;
	size_t i = 0;
	while( i < n ) {
		if( src[i] == '\n' ) { ++line; ++i; continue; }
		if( src[i] == '/' && i + 1 < n && src[i + 1] == '/' ) {
			flushStrings();
			size_t b = i + 2;
			if( b < n && src[b] == '!' ) { ++b; }
			size_t e = b;
			while( e < n && src[e] != '\n' ) { ++e; }
			if( lineRunLast >= 0 && line != lineRunLast + 1 && line != lineRunLast ) { flushLines(); }
			lineRun.Append( src.substr( b, e - b ), line );
			lineRunLast = line;
			i = e;
			continue;
		}
		if( src[i] == '/' && i + 1 < n && src[i + 1] == '*' ) {
			flushLines(); flushStrings();
			ProseBlock blk; blk.kind = "comment";
			size_t p = i + 2;
			const int startLine = line;
			size_t segBeg = p;
			int segLine = startLine;
			while( p < n ) {
				if( src[p] == '*' && p + 1 < n && src[p + 1] == '/' ) { break; }
				if( src[p] == '\n' ) {
					blk.Append( src.substr( segBeg, p - segBeg ), segLine );
					++line; segBeg = p + 1; segLine = line;
				}
				++p;
			}
			if( p > segBeg ) { blk.Append( src.substr( segBeg, p - segBeg ), segLine ); }
			if( !blk.text.empty() ) { out.push_back( blk ); }
			i = ( p < n ) ? p + 2 : n;
			continue;
		}
		if( src[i] == '\'' ) {   // character literal -- never prose
			++i;
			while( i < n ) {
				if( src[i] == '\\' ) { i += 2; continue; }
				if( src[i] == '\'' || src[i] == '\n' ) { break; }
				++i;
			}
			if( i < n && src[i] == '\n' ) { continue; }
			if( i < n ) { ++i; }
			continue;
		}
		if( src[i] == '"' ) {
			// Adjacent literals separated only by whitespace concatenate; a
			// literal reached over anything else starts a NEW run.
			if( strRunEnd != std::string::npos ) {
				bool onlySpace = true;
				for( size_t k = strRunEnd; k < i; ++k ) {
					if( !isspace( (unsigned char)src[k] ) ) { onlySpace = false; break; }
				}
				if( !onlySpace ) { flushStrings(); }
			}
			const int startLine = line;
			size_t p = i + 1;
			std::string raw;
			while( p < n ) {
				if( src[p] == '\\' && p + 1 < n ) { raw += src[p]; raw += src[p + 1]; p += 2; continue; }
				if( src[p] == '"' || src[p] == '\n' ) { break; }
				raw += src[p];
				++p;
			}
			strRun.Append( DecodeLiteral( raw ), startLine );
			if( p < n && src[p] == '\n' ) { i = p; continue; }
			strRunEnd = ( p < n ) ? p + 1 : n;
			i = strRunEnd;
			continue;
		}
		++i;
	}
	flushLines();
	flushStrings();
	return out;
}

//----------------------------------------------------------------------
// FIX 2's double-apply gate, as a TRUTH TABLE.
//
// READ THE SCOPE HONESTLY.  The function below is a TRANSLITERATION of
// the Qt driver's editRefusalIsWhollyUnapplied
// (build/VS2022/RISE-GUI/ChatPanel.cpp) onto this repo's JSON reader --
// a COPY, not the shipping predicate.  This binary links no Qt, so the
// real gate cannot be called from here and no assertion in this file can
// observe an edit to it; the only thing tying the copy to the code that
// ships is the substring pinning in main()'s FIX-2 section, where every
// condition below appears as a literal lifted from the driver's source.
// What this DOES buy: the truth table the section's prose describes is
// executable, so "which response shapes may be retried" is checked
// rather than asserted in a comment -- including the partially-applied
// batch, the shape whose mis-handling double-applies.
//
// Type-check parity is deliberate: QJsonValue::isDouble() -> isNumber(),
// isBool() -> isBool(), and toBool()/toString() on a mismatched type
// yield false / "" in both readers.
//----------------------------------------------------------------------
static bool TransliteratedEditRefusalIsWhollyUnapplied( const std::string& responseLine )
{
	using RISE::Agent::JsonValue;
	JsonValue doc;
	std::string err;
	if( !RISE::Agent::JsonParse( responseLine, doc, err ) ) return false;
	if( !doc.isObject() ) return false;
	if( doc.has( "error" ) ) return false;
	const JsonValue* resultV = doc.find( "result" );
	if( !resultV || !resultV->isObject() ) return false;
	const JsonValue& result = *resultV;

	// BATCH FIRST -- the driver's ordering.
	const JsonValue* results = result.find( "results" );
	if( results && results->isArray() ) {
		if( results->size() == 0 ) return false;
		const JsonValue* applied = result.find( "applied" );
		if( !applied || !applied->isNumber() ) return false;
		if( applied->asNumber() != 0.0 ) return false;
		for( std::size_t i = 0; i < results->size(); ++i ) {
			const JsonValue& e = results->at( i );
			if( !e.isObject() ) return false;
			const JsonValue* ea = e.find( "applied" );
			if( !ea || !ea->isBool() || ea->asBool() ) return false;
			const JsonValue* er = e.find( "retriable" );
			if( !er || !er->isBool() || !er->asBool() ) return false;
			if( e.get( "status" ).asString() != "rejected" ) return false;
		}
		return true;
	}

	const JsonValue* applied = result.find( "applied" );
	if( !applied || !applied->isBool() || applied->asBool() ) return false;
	const JsonValue* retriable = result.find( "retriable" );
	if( !retriable || !retriable->isBool() || !retriable->asBool() ) return false;
	if( result.get( "status" ).asString() != "rejected" ) return false;
	return true;
}

static void EditRefusalGateBehaviour()
{
	auto envelope = []( const std::string& body ) {
		return std::string( "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":" ) + body + "}";
	};

	struct Case { const char* what; std::string line; bool expect; };
	const std::vector<Case> cases = {
		// --- singular (propose_patch / insert_chunk / remove_chunk) ---
		{ "singular rejected+retriable -> RETRY",
		  envelope( "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"}" ), true },
		{ "singular applied -> never retry",
		  envelope( "{\"applied\":true,\"retriable\":false,\"status\":\"applied\"}" ), false },
		{ "singular rejected but PERMANENT -> never retry",
		  envelope( "{\"applied\":false,\"retriable\":false,\"status\":\"rejected\"}" ), false },
		{ "singular \"diagnosed\" (applied:false but the head MOVED) -> never retry",
		  envelope( "{\"applied\":false,\"retriable\":true,\"status\":\"diagnosed\"}" ), false },
		{ "singular with a NUMERIC applied (batch field in a singular shape) -> never retry",
		  envelope( "{\"applied\":0,\"retriable\":true,\"status\":\"rejected\"}" ), false },

		// --- batch (propose_patches / insert_chunks) ---
		{ "batch wholly refused -> RETRY",
		  envelope( "{\"applied\":0,\"total\":2,\"results\":["
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"},"
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"}]}" ), true },
		{ "MONEY: batch PARTIALLY applied -> never retry (re-issuing double-applies element 0)",
		  envelope( "{\"applied\":1,\"total\":2,\"results\":["
		            "{\"applied\":true,\"retriable\":false,\"status\":\"applied\"},"
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"}]}" ), false },
		{ "batch whose count says 0 but an ELEMENT applied -> never retry",
		  envelope( "{\"applied\":0,\"total\":2,\"results\":["
		            "{\"applied\":true,\"retriable\":false,\"status\":\"applied\"},"
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"}]}" ), false },
		{ "batch containing a \"staged\" element -> never retry",
		  envelope( "{\"applied\":0,\"total\":1,\"results\":["
		            "{\"applied\":false,\"retriable\":false,\"status\":\"staged\"}]}" ), false },
		{ "batch containing a \"diagnosed\" element (head moved) -> never retry",
		  envelope( "{\"applied\":0,\"total\":1,\"results\":["
		            "{\"applied\":false,\"retriable\":true,\"status\":\"diagnosed\"}]}" ), false },
		{ "batch with a PERMANENT rejection among the refusals -> never retry",
		  envelope( "{\"applied\":0,\"total\":2,\"results\":["
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"},"
		            "{\"applied\":false,\"retriable\":false,\"status\":\"rejected\"}]}" ), false },
		{ "batch with an EMPTY results array -> never retry",
		  envelope( "{\"applied\":0,\"total\":0,\"results\":[]}" ), false },
		{ "batch whose applied is a BOOL (a number reads as a bool on both toolchains) -> never retry",
		  envelope( "{\"applied\":false,\"total\":1,\"results\":["
		            "{\"applied\":false,\"retriable\":true,\"status\":\"rejected\"}]}" ), false },
		{ "batch with a non-object element -> never retry",
		  envelope( "{\"applied\":0,\"total\":1,\"results\":[\"rejected\"]}" ), false },

		// --- malformed / non-result envelopes ---
		{ "not JSON at all -> never retry", "this is not json", false },
		{ "JSON but not an object -> never retry", "[1,2,3]", false },
		{ "JSON-RPC error envelope -> never retry",
		  "{\"jsonrpc\":\"2.0\",\"id\":7,\"error\":{\"code\":-32603,\"message\":\"boom\"}}", false },
		{ "no result member -> never retry", "{\"jsonrpc\":\"2.0\",\"id\":7}", false },
		{ "result is not an object -> never retry", "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":42}", false },
		{ "result missing every gate field -> never retry", envelope( "{}" ), false },
	};

	for( const Case& c : cases ) {
		Check( TransliteratedEditRefusalIsWhollyUnapplied( c.line ) == c.expect,
		       std::string( "edit-retry gate truth table (transliterated copy): " ) + c.what );
	}
}

int main()
{
	std::cout << "=== AbiAndCodeInvariantsTest ===" << std::endl;

	const fs::path testsDir = FindTestsDir();
	Check( !testsDir.empty(), "tests/ directory located" );
	if( testsDir.empty() ) {
		std::cout << std::endl << passCount << " passed, " << failCount << " failed." << std::endl;
		return failCount == 0 ? 0 : 1;
	}
	const fs::path repoRoot = testsDir.parent_path();


	// Scalar-pipe classification is shared. Exact literals remaining in these six
	// files construct/edit scalar_painter forms, or define the shared classifier.
	// Pin normalized statements (not line numbers) so new classification
	// sites cannot silently exclude simulated_grid_scalar_painter.
	{
		const std::map<std::string,std::multiset<std::string>> allowed = {
			{"Cst/Cst.cpp", {}},
			{"SceneEditor/ConnectionLegality.cpp", {NormalizeDeclSignature("return keyword == \"scalar_painter\" || keyword == \"simulated_grid_scalar_painter\";"), NormalizeDeclSignature("if( candidateKeyword == \"scalar_painter\" ) {")}},
			{"SceneEditor/CstIntrospection.cpp", {NormalizeDeclSignature("if( !chunk || chunk->role != \"scalar_painter\" ) return false;"), NormalizeDeclSignature("if( dc->keyword == String( \"scalar_painter\" ) )")}},
			{"SceneEditor/PainterIntrospection.cpp", {}},
			{"SceneEditor/EntityTemplates.cpp", {NormalizeDeclSignature("{ \"scalar_painter\",        \"value\", \"0.5\" },")}},
			{"SceneEditor/SceneEditController.cpp", {NormalizeDeclSignature("&& ConnectionLegality::CheckConnectionByKeyword( tc->role, param.c_str(), \"scalar_painter\", ChunkCategory::Painter ).legal ) {"), NormalizeDeclSignature("} else if( tChunk->role == \"scalar_painter\" && param == \"base\" ) {"), NormalizeDeclSignature("insertOp.keyword = \"scalar_painter\";"), NormalizeDeclSignature("mEditor.MarkCstHeadDirty( chosen.c_str(), \"scalar_painter\" );"), NormalizeDeclSignature("if( chunk->role == \"scalar_painter\" )"), NormalizeDeclSignature("else if( ownerKeyword == \"scalar_painter\" )"), NormalizeDeclSignature("std::string base( CanonicalCameraName( String( rawBase.c_str() ), \"scalar_painter\" ).c_str() );"), NormalizeDeclSignature("if( base.empty() ) base = \"scalar_painter\";"), NormalizeDeclSignature("mEditor.MarkCstHeadDirty( chosenIor.c_str(), \"scalar_painter\" );"), NormalizeDeclSignature("mEditor.MarkCstHeadDirty( chosenN.c_str(), \"scalar_painter\" );"), NormalizeDeclSignature("mEditor.MarkCstHeadDirty( chosenK.c_str(), \"scalar_painter\" );")}},
		};
		for(const auto& file:allowed) {
			const auto text=StripCommentsPreservingLayout(SlurpFile(repoRoot / "src/Library" / file.first));
			std::multiset<std::string> found;
			std::istringstream lines(text); std::string line;
			while(std::getline(lines,line)) if(line.find("\"scalar_painter\"")!=std::string::npos)
				found.insert(NormalizeDeclSignature(line));
			Check(found==file.second,"scalar-painter literal scope: "+file.first);
		}
	}

	// (1) NaN/Inf sentinel ban & (2) Capturing IRasterizerOutput OIDN check across tests/
	std::vector<std::string> offenders;
	std::vector<std::string> undenoised;
	int scanned = 0;
	for( const auto& entry : fs::recursive_directory_iterator( testsDir ) ) {
		if( !entry.is_regular_file() ) { continue; }
		const fs::path& f = entry.path();
		const std::string ext = f.extension().string();
		if( ext != ".cpp" && ext != ".h" && ext != ".hpp" && ext != ".inl" ) { continue; }
		if( f.filename() == "AbiAndCodeInvariantsTest.cpp" || f.filename() == "BuildParityTest.cpp" ) { continue; }
		const std::string relLabel = f.lexically_relative( testsDir ).generic_string();
		++scanned;

		const std::string src = SlurpFile( f );
		// (1) Scan for foldable NaN/Inf sentinels (only inspect lines if any
		// forbidden token appears in the file at all).
		bool anyForbiddenInFile = false;
		for( const char* tok : kForbidden ) {
			if( src.find( tok ) != std::string::npos ) { anyForbiddenInFile = true; break; }
		}
		if( anyForbiddenInFile ) {
			int lineNo = 0;
			std::size_t lineStart = 0;
			while( lineStart <= src.size() ) {
				const std::size_t nl = src.find( '\n', lineStart );
				const std::size_t lineEnd = ( nl == std::string::npos ) ? src.size() : nl;
				++lineNo;
				const std::string line = src.substr( lineStart, lineEnd - lineStart );
				if( line.find( "HYGIENE-OK" ) == std::string::npos ) {
					for( const char* tok : kForbidden ) {
						const size_t tokPos = line.find( tok );
						if( tokPos == std::string::npos ) { continue; }
						const size_t commentPos = line.find( "//" );
						if( commentPos != std::string::npos && commentPos < tokPos ) { continue; }
						const size_t retPos = line.find( "return" );
						bool isSentinel = ( retPos != std::string::npos && retPos < tokPos );
						if( !isSentinel ) {
							for( size_t cp = line.find( ':' ); cp != std::string::npos && cp < tokPos; cp = line.find( ':', cp + 1 ) ) {
								const bool prevColon = ( cp > 0 && line[cp - 1] == ':' );
								const bool nextColon = ( cp + 1 < line.size() && line[cp + 1] == ':' );
								if( !prevColon && !nextColon && line.find( '?' ) != std::string::npos ) {
									isSentinel = true;
									break;
								}
							}
						}
						if( !isSentinel ) { continue; }
						offenders.push_back(
							relLabel + ":" + std::to_string( lineNo )
							+ "  ->  sentinel " + tok );
					}
				}
				if( nl == std::string::npos ) { break; }
				lineStart = nl + 1;
			}
		}

		// (2) Check capturing IRasterizerOutput sinks for oidn_denoise FALSE
		// across both .cpp tests and shared test fixture .h headers.
		if( ext == ".cpp" || ext == ".h" || ext == ".hpp" ) {
			const bool definesCapturingSink =
				src.find( "public IRasterizerOutput" ) != std::string::npos
				|| src.find( "public virtual IRasterizerOutput" ) != std::string::npos;
			if( definesCapturingSink && src.find( "OIDN-DENOISED-OK" ) == std::string::npos ) {
				std::string norm = src;
				std::transform( norm.begin(), norm.end(), norm.begin(),
					[]( unsigned char c ){ return std::tolower( c ); } );
				for( size_t p = 0; ( p = norm.find( "\\t", p ) ) != std::string::npos; ) { norm.replace( p, 2, " " ); }
				if( norm.find( "oidn_denoise false" ) == std::string::npos ) {
					undenoised.push_back( relLabel );
				}
			}
		}


	}
	Check( scanned > 0, "scanned at least one test file" );
	for( const std::string& o : offenders ) {
		std::cout << "  FORBIDDEN foldable NaN/Inf sentinel: " << o << std::endl;
	}
	Check( offenders.empty(),
	       "no -ffast-math-foldable NaN/Inf sentinels in tests/ (use a finite poison or existence Check)" );
	for( const std::string& o : undenoised ) {
		std::cout << "  capturing IRasterizerOutput sink with no `oidn_denoise FALSE`: " << o << std::endl;
	}
	Check( undenoised.empty(),
	       "every tests/*.cpp defining a capturing IRasterizerOutput sink sets `oidn_denoise FALSE` (or OIDN-DENOISED-OK)" );

	// (3) Resolved-config provenance parameter ratchet (Job + encoders + descriptors + global options)
	{
		auto slurp = []( const fs::path& path ) { return SlurpFile( path ); };
		auto braceBody = []( const std::string& source, const std::string& marker ) {
			const std::string code = StripCommentsPreservingLayout(source);
			const std::size_t markerAt = code.find(marker);
			const std::size_t open = markerAt == std::string::npos ?
				std::string::npos : code.find('{',markerAt);
			if( open == std::string::npos ) return std::string();
			unsigned int depth = 1u;
			for( std::size_t i=open+1u; i<code.size(); ++i ) {
				if( code[i] == '{' ) ++depth;
				else if( code[i] == '}' && --depth == 0u ) {
					return code.substr(open+1u,i-open-1u);
				}
			}
			return std::string();
		};
		auto members = []( std::string body, const std::string& constructor ) {
			const std::size_t constructorAt = body.find(constructor+"(");
			if( constructorAt != std::string::npos ) body.resize(constructorAt);
			const std::regex declaration(
				R"(^\s*[A-Za-z_:][A-Za-z0-9_:<>]*(?:\s+[A-Za-z_:][A-Za-z0-9_:<>]*)*\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]+\])?\s*(?:=[^;]*)?;\s*$)" );
			std::vector<std::string> result;
			std::istringstream lines(body);
			std::string line;
			std::smatch match;
			while( std::getline(lines,line) ) {
				if( std::regex_match(line,match,declaration) ) result.push_back(match[1].str());
			}
			return result;
		};
		const std::string jobHeader = slurp(repoRoot/"src"/"Library"/"Job.h");
		const std::string jobSource = slurp(repoRoot/"src"/"Library"/"Job.cpp");
		const std::string configWriter = braceBody(jobSource,"bool BuildResolvedRenderConfig(");
		Check( !configWriter.empty(),
			"resolved render configuration encoder is present" );
		Check( configWriter.find("p.lightSampleRRThreshold") != std::string::npos &&
			configWriter.find("\"rr_threshold\"") != std::string::npos,
			"resolved-config schema consumes the Job light-sampling RR threshold" );
		const std::vector<std::string> topMembers = members(
			braceBody(jobHeader,"struct RasterizerParams"),"RasterizerParams");
		for( const std::string& member : topMembers ) {
			Check( configWriter.find("p."+member) != std::string::npos,
				"resolved-config schema consumes RasterizerParams::"+member );
		}
		struct NestedSurface { const char* file; const char* type; const char* prefix; };
		const NestedSurface nested[] = {
			{ "RadianceMapConfig.h", "RadianceMapConfig", "radianceMap" },
			{ "PixelFilterConfig.h", "PixelFilterConfig", "pixelFilter" },
			{ "SMSConfig.h", "SMSConfig", "sms" },
			{ "SpectralConfig.h", "SpectralConfig", "spectral" },
			{ "PathGuidingField.h", "PathGuidingConfig", "pathGuiding" },
			{ "AdaptiveSamplingConfig.h", "AdaptiveSamplingConfig", "adaptive" },
			{ "StabilityConfig.h", "StabilityConfig", "stability" },
			{ "ProgressiveConfig.h", "ProgressiveConfig", "progressive" }
		};
		for( const NestedSurface& surface : nested ) {
			const std::string source = slurp(repoRoot/"src"/"Library"/"Utilities"/surface.file);
			const std::vector<std::string> fields = members(
				braceBody(source,std::string("struct ")+surface.type),surface.type);
			Check( !fields.empty(),std::string("located render config surface ")+surface.type );
			for( const std::string& field : fields ) {
				Check( configWriter.find(std::string("p.")+surface.prefix+"."+field) !=
					std::string::npos,
					std::string("resolved-config schema consumes ")+surface.type+"::"+field );
			}
		}
		const std::string jobPrivHeader = slurp(
			repoRoot/"src"/"Library"/"Interfaces"/"IJobPriv.h");
		const std::vector<std::string> externalMembers = members(
			braceBody(jobPrivHeader,"struct FireExternalRenderConfig"),
			"FireExternalRenderConfig");
		const std::string rasterizerInterface = braceBody(slurp(
			repoRoot/"src"/"Library"/"Interfaces"/"IRasterizer.h"),
			"class IRasterizer :");
		const std::string outputInterface = braceBody(slurp(
			repoRoot/"src"/"Library"/"Interfaces"/"IRasterizerOutput.h"),
			"class IRasterizerOutput :");
		Check( rasterizerInterface.find("SetFireRenderPreflightAuthorization") ==
				std::string::npos &&
			rasterizerInterface.find("LastRenderCompleted") == std::string::npos &&
			outputInterface.find("FireArtifactRoute") == std::string::npos,
			"fire capability queries do not extend legacy rasterizer plugin vtables" );
		const std::string externalWrapper = braceBody(jobSource,
			"bool Job::PrepareFireRenderForExternalRasterizerResolved(");
		const std::string externalWriter = braceBody(jobSource,
			"bool Job::PrepareExternalFireAtTime(");
		Check( externalWrapper.find("PrepareExternalFireAtTime(rasterizer,rasterizerKind,config,") !=
			std::string::npos,"external rasterizer forwards its resolved configuration to timed preparation" );
		for( const std::string& member : externalMembers ) {
			Check( configWriter.find("external->"+member) != std::string::npos ||
				externalWriter.find("config."+member) != std::string::npos,
				"resolved-config schema consumes FireExternalRenderConfig::"+member );
		}
		const std::map<std::string,std::string> filmEvidence = {
			{ "width", "GetWidth()" }, { "height", "GetHeight()" },
			{ "pixelAR", "GetPixelAR()" }
		};
		const RISE::ChunkDescriptor* filmDescriptor =
			RISE::DescriptorForKeyword(RISE::String("film"));
		Check( filmDescriptor != nullptr,"film descriptor is available to the provenance ratchet" );
		if( filmDescriptor ) {
			for( const RISE::ParameterDescriptor& parameter : filmDescriptor->parameters ) {
				const auto evidence = filmEvidence.find(parameter.name);
				Check( evidence != filmEvidence.end() &&
					configWriter.find(evidence == filmEvidence.end() ? "" : evidence->second) !=
						std::string::npos,
					"resolved-config schema consumes film parameter "+parameter.name );
			}
		}
		const std::map<std::string,std::string> cameraEvidence = {
			{ "name", "cameraKind" }, { "location", "GetLocation()" },
			{ "lookat", "GetMatrix()" }, { "up", "GetMatrix()" },
			{ "exposure", "GetExposureTime()" },
			{ "near_clip", "GetNearClip()" },
			{ "scanning_rate", "GetScanningRate()" }, { "pixel_rate", "GetPixelRate()" },
			{ "pitch", "GetMatrix()" }, { "roll", "GetMatrix()" },
			{ "yaw", "GetMatrix()" }, { "orientation", "GetMatrix()" },
			{ "theta", "GetMatrix()" }, { "phi", "GetMatrix()" },
			{ "target_orientation", "GetMatrix()" }, { "va", "GetMatrix()" },
			{ "vb", "GetMatrix()" }, { "components", "GetMatrix()" },
			{ "fov", "GetFovStored()" }, { "iso", "GetIsoStored()" },
			{ "fstop", "GetFstop()" }, { "sensor_size", "GetSensorSize()" },
			{ "focal_length", "GetFocalLengthStored()" },
			{ "focus_distance", "GetFocusDistanceStored()" },
			{ "aperture_blades", "GetApertureBlades()" },
			{ "aperture_rotation", "GetApertureRotation()" },
			{ "anamorphic_squeeze", "GetAnamorphicSqueeze()" },
			{ "tilt_x", "GetTiltX()" }, { "tilt_y", "GetTiltY()" },
			{ "shift_x", "GetShiftX()" }, { "shift_y", "GetShiftY()" },
			{ "scale", "GetScaleStored()" },
			{ "viewport_scale", "GetViewportScaleStored()" }
		};
		for( const char* keyword : { "pinhole_camera", "onb_pinhole_camera",
			"thinlens_camera", "fisheye_camera", "orthographic_camera" } ) {
			const RISE::ChunkDescriptor* descriptor =
				RISE::DescriptorForKeyword(RISE::String(keyword));
			Check( descriptor != nullptr,std::string("camera descriptor is available: ")+keyword );
			if( !descriptor ) continue;
			for( const RISE::ParameterDescriptor& parameter : descriptor->parameters ) {
				const auto evidence = cameraEvidence.find(parameter.name);
				Check( evidence != cameraEvidence.end() &&
					configWriter.find(evidence == cameraEvidence.end() ? "" : evidence->second) !=
						std::string::npos,
					std::string("resolved-config schema consumes ")+keyword+" parameter "+
						parameter.name );
			}
		}
		const std::map<std::string,std::string> animationEvidence = {
			{ "time_start", "animationTimeStart" }, { "time_end", "animationTimeEnd" },
			{ "num_frames", "animationFrames" }, { "do_fields", "animationFields" },
			{ "invert_fields", "animationInvertFields" }
		};
		const std::vector<std::string> animationMembers = members(
			braceBody(jobHeader,"struct ANIMATION_OPTIONS"),"ANIMATION_OPTIONS");
		for( const std::string& member : animationMembers ) {
			const auto evidence = animationEvidence.find(member);
			Check( evidence != animationEvidence.end() &&
				configWriter.find(evidence == animationEvidence.end() ? "" : evidence->second) !=
					std::string::npos,
				"resolved-config schema consumes ANIMATION_OPTIONS::"+member );
		}

		auto allDataMembers = [&braceBody]( const std::string& source,
			const std::string& marker, const std::string& constructor ) {
			std::string body = braceBody(source,marker);
			const std::size_t constructorAt = body.find(constructor+"(");
			if( constructorAt != std::string::npos ) body.resize(constructorAt);
			const std::regex declaration(
				R"(([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]+\])?\s*(?:=[^;]*)?;\s*$)" );
			std::vector<std::string> result;
			std::istringstream lines(body);
			std::string line;
			std::smatch match;
			while( std::getline(lines,line) ) {
				if( line.find('(') == std::string::npos &&
					std::regex_search(line,match,declaration) ) result.push_back(match[1].str());
			}
			return result;
		};
		const std::string encoderHeader = slurp(
			repoRoot/"src"/"Library"/"Interfaces"/"IFrameEncoder.h");
		const std::string encoderSource = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"FileEncoderObserver.cpp");
		const std::string encoderConfigWriter = braceBody(encoderSource,"bool BuildFireProvenance(");
		const std::string sequenceConfigWriter = braceBody(
			encoderSource,"bool BuildFireFrameSequenceProvenance(");
		const std::string sequenceHeader = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"FileEncoderObserver.h");
		std::string windowsMovieWriter = slurp(
			repoRoot/"build"/"VS2022"/"RISE-GUI"/"VideoEncoder.cpp");
		windowsMovieWriter.erase(std::remove_if(windowsMovieWriter.begin(),
			windowsMovieWriter.end(),[]( const char c ) {
				return std::isspace(static_cast<unsigned char>(c)) != 0;
			}),windowsMovieWriter.end());
		const std::string frameEncoders = slurp(

			repoRoot/"src"/"Library"/"Rendering"/"FrameEncoders.cpp");
		for( const std::string& member : allDataMembers(
			encoderHeader,"struct EncodeOpts","EncodeOpts") ) {
			const bool transactionInternal = member == "useMetadataSnapshot" ||
				member == "metadataSnapshot";
			Check( transactionInternal ? frameEncoders.find("opts."+member) != std::string::npos :
				encoderConfigWriter.find("opts."+member) != std::string::npos,
				std::string(transactionInternal ? "encoder transaction consumes " :
					"output provenance consumes EncodeOpts::")+member );
		}
		const std::string viewTransformHeader = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"ViewTransform.h");
		for( const std::string& member : allDataMembers(
			viewTransformHeader,"struct ViewTransform","ViewTransform") ) {
			Check( encoderConfigWriter.find("opts.viewTransform."+member) != std::string::npos,
				"output provenance consumes ViewTransform::"+member );
		}

		for( const std::string& member : allDataMembers(sequenceHeader,
			"struct FireFrameSequenceEncodingDescriptor",
			"FireFrameSequenceEncodingDescriptor") ) {
			Check( sequenceConfigWriter.find("descriptor."+member) != std::string::npos,
				"movie provenance consumes FireFrameSequenceEncodingDescriptor::"+member );
			WindowsInfo( windowsMovieWriter.find("descriptor."+member) != std::string::npos,
				"Windows authored movie writer consumes descriptor field "+member );
		}
		const std::map<std::string,std::string> fileOutputEvidence = {
			{ "pattern", "pattern_" }, { "multiple", "bMultiple_" },
			{ "type", "encoder.FormatName()" }, { "bpp", "opts.bpp" },
			{ "color_space", "opts.colorSpace" },
			{ "exposure", "opts.viewTransform.exposureEV" },
			{ "display_transform", "opts.viewTransform.toneCurve" },
			{ "exr_compression", "opts.exrCompression" },
			{ "exr_with_alpha", "opts.exrWithAlpha" }
		};
		const RISE::ChunkDescriptor* outputDescriptor =
			RISE::DescriptorForKeyword(RISE::String("file_rasterizeroutput"));
		Check( outputDescriptor != nullptr,"file-output descriptor is available to the provenance ratchet" );
		if( outputDescriptor ) {
			for( const RISE::ParameterDescriptor& parameter : outputDescriptor->parameters ) {
				const auto evidence = fileOutputEvidence.find(parameter.name);
				Check( evidence != fileOutputEvidence.end() &&
					(encoderConfigWriter.find(evidence == fileOutputEvidence.end() ? "" :
						evidence->second) != std::string::npos ||
					 encoderSource.find(evidence == fileOutputEvidence.end() ? "" :
						evidence->second) != std::string::npos),
					"output route consumes file_rasterizeroutput parameter "+parameter.name );
			}
		}

		std::set<std::string> globalOptionNames;
		const std::regex optionRead(
			R"OPTION(Read(?:Int|Double|Bool|String)\s*\(\s*"([^"]+)")OPTION" );
		for( const fs::directory_entry& entry :
			fs::recursive_directory_iterator(repoRoot/"src"/"Library") ) {
			if( !entry.is_regular_file() || entry.path().extension() != ".cpp" ) continue;
			const std::string source = StripCommentsPreservingLayout(slurp(entry.path()));
			for( std::sregex_iterator it(source.begin(),source.end(),optionRead), end;
				it != end; ++it ) globalOptionNames.insert((*it)[1].str());
		}
		const std::set<std::string> nonRenderGlobalOptions = {
			"force_all_threads_low_priority",
			"rendered_output_folder", "rendered_output_in_rise_media_folder",
			"thread_apply_qos"
		};
		for( const std::string& option : globalOptionNames ) {
			Check( configWriter.find("\""+option+"\"") != std::string::npos ||
				nonRenderGlobalOptions.find(option) != nonRenderGlobalOptions.end(),
				"global option is represented in resolved config or explicitly execution/path-only: "+option );
		}

	}

	// (4) IJob vtable append-only + full-signature manifest (with extractor self-tests)
	// ---- IJob vtable-manifest extractor self-coverage (2026-08-20) -------
	// Prove ExtractVirtualDecls/NormalizeDeclSignature on synthetic text
	// BEFORE trusting them against the real header.  Self-test (d) below is
	// the actual regression guard for the doc-88 S7 blindness: a trailing
	// defaulted parameter appended to an EXISTING virtual must change the
	// pinned signature even though the name and position do not move --
	// exactly what the old name-only manifest could not see.  Self-tests
	// (g)-(h) guard the QUOTE-UNAWARE-SCAN fix (a `)`, `;`, or `{` inside a
	// string/char literal default value desynchronizing the walk);
	// (i)-(j) guard the WHITESPACE/`inline` widening (a literal 8-byte
	// "virtual " match silently skipping `virtual\t...` and
	// `inline virtual ...`).  Letters are sequential in FILE ORDER (one per
	// Check() call, not grouped by fixture) so the prose maps directly to
	// the call it names.
	{
		const std::string synth =
			"class IJob : public virtual IReference\n"
			"{\n"
			"protected:\n"
			"\tIJob(){};\n"
			"\tvirtual ~IJob(){};\n"
			"public:\n"
			"\t//! Adds a pinhole camera\n"
			"\tvirtual bool AddPinholeCamera(\n"
			"\t\tconst char* name,                          ///< [in] Camera name\n"
			"\t\tconst double ptLocation[3],                ///< [in] Location\n"
			"\t\tconst double fstop = 0.0                   ///< [in] F-stop\n"
			"\t\t) = 0;\n"
			"\tvirtual std::string GetActiveCameraName() const = 0;\n"
			"};\n";
		const std::string kExpectedPinhole =
			"virtual bool AddPinholeCamera(const char*name,const double ptLocation[3],"
			"const double fstop=0.0)=0;";
		const std::string kExpectedActiveCameraName =
			"virtual std::string GetActiveCameraName()const=0;";

		const std::vector<IJobVirtualDecl> decls =
			ExtractVirtualDecls( StripCommentsPreservingLayout( synth ) );
		Check( decls.size() == 2,
		       "self-test (a): synthetic IJob yields exactly the two pure virtuals "
		       "(protected ctor and destructor excluded)" );
		Check( decls.size() >= 1 && decls[0].name == "AddPinholeCamera"
		       && decls[0].signature == kExpectedPinhole,
		       "self-test (b): a multi-line decl with ///< trailers and a defaulted "
		       "param normalizes to the exact expected canonical string" );
		bool sawDestructorLeak = false;
		for( const IJobVirtualDecl& d : decls ) { if( d.name == "IJob" ) sawDestructorLeak = true; }
		Check( decls.size() >= 2 && decls[1].name == "GetActiveCameraName"
		       && decls[1].signature == kExpectedActiveCameraName && !sawDestructorLeak,
		       "self-test (c): the destructor is skipped (never leaks in under its "
		       "'~'-stripped name) and a single-line `const = 0;` decl is extracted" );

		const std::string synthWithTail =
			"class IJob : public virtual IReference\n"
			"{\n"
			"protected:\n"
			"\tIJob(){};\n"
			"\tvirtual ~IJob(){};\n"
			"public:\n"
			"\tvirtual bool AddPinholeCamera(\n"
			"\t\tconst char* name,                          ///< [in] Camera name\n"
			"\t\tconst double ptLocation[3],                ///< [in] Location\n"
			"\t\tconst double fstop = 0.0,                  ///< [in] F-stop\n"
			"\t\tconst double zz = 0.0                      ///< [in] NEW trailing default\n"
			"\t\t) = 0;\n"
			"\tvirtual std::string GetActiveCameraName() const = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsTail =
			ExtractVirtualDecls( StripCommentsPreservingLayout( synthWithTail ) );
		Check( declsTail.size() >= 1 && declsTail[0].name == "AddPinholeCamera"
		       && declsTail[0].signature != kExpectedPinhole,
		       "self-test (d, S7 REGRESSION GUARD): a trailing defaulted parameter "
		       "appended to an EXISTING virtual keeps its name and slot but changes "
		       "the pinned signature -- the exact mutation a name-only manifest "
		       "missed in the doc-88 S7 review (2026-08-20)" );

		const std::string reflowed =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"  virtual bool AddPinholeCamera(\n"
			"      const char*   name,\n"
			"      const double  ptLocation[3], const double fstop = 0.0 ) = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsReflow =
			ExtractVirtualDecls( StripCommentsPreservingLayout( reflowed ) );
		Check( declsReflow.size() == 1 && declsReflow[0].signature == kExpectedPinhole,
		       "self-test (e): reflowing/reindenting the same declaration normalizes "
		       "to the IDENTICAL signature string" );

		const std::string withTrickyComment =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"\t// a decoy: virtual void Evil() { trap(); } ;\n"
			"\t/* another decoy -- virtual int AlsoEvil() = 0; { } */\n"
			"\tvirtual std::string GetActiveCameraName() const = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsTricky =
			ExtractVirtualDecls( StripCommentsPreservingLayout( withTrickyComment ) );
		bool sawEvil = false;
		for( const IJobVirtualDecl& d : declsTricky ) {
			if( d.name == "Evil" || d.name == "AlsoEvil" ) sawEvil = true;
		}
		Check( declsTricky.size() == 1 && declsTricky[0].name == "GetActiveCameraName" && !sawEvil,
		       "self-test (f): a comment containing a brace or the word `virtual` does "
		       "not desynchronize extraction" );

		const std::string trickyDefault =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"\tvirtual bool TrickyDefault(\n"
			"\t\tconst char* s = \");evil;\",\n"
			"\t\tconst char c = ';',\n"
			"\t\tconst double after = 1.0\n"
			"\t\t) = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsTrickyDefault =
			ExtractVirtualDecls( StripCommentsPreservingLayout( trickyDefault ) );
		Check( declsTrickyDefault.size() == 1 && declsTrickyDefault[0].name == "TrickyDefault"
		       && declsTrickyDefault[0].signature.find( "after" ) != std::string::npos,
		       "self-test (g): a `)`/`;` inside a string or char literal default value "
		       "does not truncate the declaration -- the trailing `after` parameter is "
		       "captured in full" );

		const std::string trickyDefaultWithTail =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"\tvirtual bool TrickyDefault(\n"
			"\t\tconst char* s = \");evil;\",\n"
			"\t\tconst char c = ';',\n"
			"\t\tconst double after = 1.0,\n"
			"\t\tconst double zzz = 2.0\n"
			"\t\t) = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsTrickyDefaultTail =
			ExtractVirtualDecls( StripCommentsPreservingLayout( trickyDefaultWithTail ) );
		Check( declsTrickyDefaultTail.size() == 1
		       && declsTrickyDefaultTail[0].name == declsTrickyDefault[0].name
		       && declsTrickyDefaultTail[0].signature != declsTrickyDefault[0].signature,
		       "self-test (h): appending a further trailing defaulted parameter past "
		       "the tricky literals keeps the name equal but changes the captured "
		       "signature -- proves the earlier capture wasn't accidentally already "
		       "full-width" );

		const std::string tabAndInline =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"\tvirtual\tbool TabDecl( const double x ) = 0;\n"
			"\tinline virtual bool InlineDecl() = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsTabInline =
			ExtractVirtualDecls( StripCommentsPreservingLayout( tabAndInline ) );
		bool sawTabDecl = false, sawInlineDecl = false;
		std::string inlineDeclSignature, tabDeclSignature;
		for( const IJobVirtualDecl& d : declsTabInline ) {
			if( d.name == "TabDecl" ) { sawTabDecl = true; tabDeclSignature = d.signature; }
			if( d.name == "InlineDecl" ) { sawInlineDecl = true; inlineDeclSignature = d.signature; }
		}
		Check( declsTabInline.size() == 2 && sawTabDecl
		       && tabDeclSignature == "virtual bool TabDecl(const double x)=0;",
		       "self-test (i): `virtual` followed by a TAB (not just a literal space) "
		       "is still recognized as a declaration start AND captures the exact "
		       "normalized signature" );
		Check( sawInlineDecl && inlineDeclSignature == "inline virtual bool InlineDecl()=0;",
		       "self-test (j): a leading `inline` token ahead of `virtual` is still "
		       "recognized as a declaration start, and normalizes with the `inline` "
		       "prefix intact" );

		const std::string operatorTilde =
			"class IJob : public virtual IReference\n"
			"{\n"
			"public:\n"
			"\tvirtual ~IJob(){};\n"
			"\tvirtual IJob& operator~() = 0;\n"
			"\tvirtual bool Bar() = 0;\n"
			"};\n";
		const std::vector<IJobVirtualDecl> declsOpTilde =
			ExtractVirtualDecls( StripCommentsPreservingLayout( operatorTilde ) );
		bool opTildePinned = false, dtorLeaked = false;
		for( const IJobVirtualDecl& d : declsOpTilde ) {
			if( d.signature == "virtual IJob&operator~()=0;" ) { opTildePinned = true; }
			if( d.name == "IJob" ) { dtorLeaked = true; }
		}
		Check( declsOpTilde.size() == 2 && opTildePinned && !dtorLeaked,
		       "self-test (k): a `virtual operator~()` overload is NOT mistaken for the "
		       "destructor -- its full signature pins (empty name) while the real "
		       "destructor stays skipped" );
	}

	// ---- IJob vtable append-only + full-signature manifest ---------------
	// (round-4 review, 2026-07-22; hardened to pin FULL SIGNATURES rather
	// than names alone, 2026-08-20, per the doc-88 S7 review finding above.)
	// IJob is a public abstract interface: its virtual DECLARATION ORDER
	// *and* each virtual's exact parameter list are the vtable ABI.
	// Extract the ordered (name, normalized-signature) pairs from IJob.h
	// and compare against tests/IJobVtableManifest.txt (format v2: one full
	// normalized signature per line).  A legal tail append = one new line
	// at the END of the manifest, same commit.  A mid-insert / reorder /
	// rename / removal / in-place signature change (including a merely
	// APPENDED default parameter) mismatches at some index and fails the
	// suite with a classified diagnostic.
	{
		const fs::path repoRoot = testsDir.parent_path();
		const fs::path header = repoRoot / "src" / "Library" / "Interfaces" / "IJob.h";
		const fs::path manifestPath = testsDir / "IJobVtableManifest.txt";
		Check( StripCommentsPreservingLayout( SlurpFile( header ) ).find( "GenericManager.h" ) == std::string::npos,
		       "public IJob header is independent of manager implementation" );

		const std::vector<IJobVirtualDecl> extracted =
			ExtractVirtualDecls( StripCommentsPreservingLayout( SlurpFile( header ) ) );
		Check( extracted.size() > 200,
		       "IJob.h parsed: extracted the virtual-method order + signatures "
		       "(sanity: >200 methods)" );

		// The manifest's header comment: rewritten in full by regen mode, so
		// generator and checker can never drift apart from each other.
		static const char* const kManifestHeader =
			"# IJob vtable manifest -- FULL NORMALIZED SIGNATURE per virtual, in\n"
			"# declaration order (the vtable ABI).  Format v2 (2026-08-20).  Each\n"
			"# non-comment line below is one entire pure-virtual declaration\n"
			"# collapsed to a single canonical line by NormalizeDeclSignature in\n"
			"# tests/AbiAndCodeInvariantsTest.cpp -- NOT just the method name.  The name is\n"
			"# derivable by parsing the identifier before the first '(', so nothing\n"
			"# here restates it separately.\n"
			"#\n"
			"# WHY FULL SIGNATURES, NOT JUST NAMES.  A name-only manifest cannot see\n"
			"# a trailing DEFAULTED parameter appended to an EXISTING virtual -- that\n"
			"# is still a vtable/ABI break: changing a pure virtual's signature on a\n"
			"# shipped abstract interface changes the vtable layout and breaks\n"
			"# out-of-tree overriders (docs/VITREOUS_ENAMEL.md:894-899,\n"
			"# docs/gui/RENDER_COORDINATOR.md:1237-1239).  It is not hypothetical: the\n"
			"# doc-88 S7 review (2026-08-20) found exactly this -- two IJob virtuals\n"
			"# had grown a trailing defaulted parameter while the name-only v1\n"
			"# manifest stayed green throughout.  This file exists so that can never\n"
			"# happen silently again.\n"
			"#\n"
			"# CONSUMED BY: AbiAndCodeInvariantsTest (tests/AbiAndCodeInvariantsTest.cpp, the \"IJob\n"
			"# vtable append-only + full-signature manifest\" block).  The header's\n"
			"# virtuals must match this sequence EXACTLY, signature and all.\n"
			"#\n"
			"# A LEGAL CHANGE is a tail append: a brand-new virtual goes at the END of\n"
			"# IJob's class body, and its normalized signature is added as ONE new\n"
			"# line at the END of this file, in the SAME commit -- a conscious,\n"
			"# reviewable ABI decision.  A mid-list insert / reorder / rename /\n"
			"# removal / in-place signature change (including a merely-appended\n"
			"# default parameter) fails the suite: it moves or changes a vtable slot\n"
			"# and breaks out-of-tree binaries (see the abi-preserving-api-evolution\n"
			"# skill).\n"
			"#\n"
			"# REGEN PROCEDURE.  After a reviewed, intentional signature migration or\n"
			"# a legal tail append, regenerate this file mechanically instead of\n"
			"# hand-editing it -- generator and checker must never drift apart:\n"
			"#\n"
			"#     RISE_REGEN_IJOB_VTABLE_MANIFEST=1 ./bin/tests/AbiAndCodeInvariantsTest\n"
			"#\n"
			"# This REWRITES the whole file (including this header) from IJob.h's\n"
			"# CURRENT virtuals, then the same run's comparison passes.  Regen is for\n"
			"# LEGAL changes ONLY -- a tail append, or a signature edit you have\n"
			"# already reviewed as an intentional ABI break -- never a shortcut to\n"
			"# turn a red suite green.  The `git diff` this produces on this file IS\n"
			"# the ABI review: read every changed/added line before committing it.\n";

		if( const char* regen = std::getenv( "RISE_REGEN_IJOB_VTABLE_MANIFEST" ) ) {
			// Unset, empty, and the literal string "0" are all OFF -- only a
			// truthy value (canonically "1", per the manifest's own header
			// comment) triggers regen.  A bare non-empty check treated
			// `=0` as ON, which is the opposite of every other env-var
			// convention in this repo and an easy accidental trigger.
			const std::string regenStr( regen );
			if( !regenStr.empty() && regenStr != "0" ) {
				std::ofstream out( manifestPath, std::ios::trunc );
				out << kManifestHeader;
				for( const IJobVirtualDecl& d : extracted ) { out << d.signature << '\n'; }
				out.close();
				std::cout << std::endl
				          << "  ***** REGENERATED tests/IJobVtableManifest.txt from "
				          << "src/Library/Interfaces/IJob.h (" << extracted.size()
				          << " signatures). *****" << std::endl
				          << "  Regen is for a LEGAL tail append or a consciously-reviewed "
				          << "signature migration ONLY -- never a shortcut to turn a red "
				          << "suite green.  `git diff tests/IJobVtableManifest.txt` IS the "
				          << "ABI review: read every changed line before committing it."
				          << std::endl << std::endl;
			}
		}

		// Parse the identifier before a normalized signature's first '(' --
		// normalization guarantees no space sits between them.
		auto nameFromSignature = []( const std::string& sig ) -> std::string {
			const size_t paren = sig.find( '(' );
			if( paren == std::string::npos ) { return std::string(); }
			size_t s = paren;
			while( s > 0 && ( isalnum( (unsigned char)sig[s-1] ) || sig[s-1] == '_' ) ) { --s; }
			return sig.substr( s, paren - s );
		};

		std::vector<IJobVirtualDecl> manifest;
		{
			std::ifstream in( manifestPath );
			std::string line;
			while( std::getline( in, line ) ) {
				if( line.empty() || line[0] == '#' ) continue;
				IJobVirtualDecl d;
				d.signature = line;
				d.name = nameFromSignature( line );
				manifest.push_back( d );
			}
		}
		Check( !manifest.empty(), "tests/IJobVtableManifest.txt loaded" );

		std::vector<std::string> headerNames, manifestNames;
		for( const IJobVirtualDecl& d : extracted ) { headerNames.push_back( d.name ); }
		for( const IJobVirtualDecl& d : manifest ) { manifestNames.push_back( d.name ); }
		auto inList = []( const std::vector<std::string>& v, const std::string& n ) {
			return std::find( v.begin(), v.end(), n ) != v.end();
		};

		size_t firstDiff = 0;
		const size_t common = std::min( extracted.size(), manifest.size() );
		while( firstDiff < common
		       && extracted[firstDiff].signature == manifest[firstDiff].signature ) { ++firstDiff; }
		if( firstDiff < common ) {
			const IJobVirtualDecl& h = extracted[firstDiff];
			const IJobVirtualDecl& m = manifest[firstDiff];
			if( h.name == m.name ) {
				std::cout << "  IJob SIGNATURE CHANGE at slot " << firstDiff << " (`" << h.name
				          << "`):" << std::endl
				          << "    header:   " << h.signature << std::endl
				          << "    manifest: " << m.signature << std::endl
				          << "  Appending even a trailing DEFAULTED parameter to an EXISTING "
				          << "IJob virtual is a vtable/ABI break.  If reviewed and intentional, "
				          << "update this manifest line in the same commit (or regen: "
				          << "RISE_REGEN_IJOB_VTABLE_MANIFEST=1 ./bin/tests/AbiAndCodeInvariantsTest)."
				          << std::endl;
				if( extracted.size() != manifest.size() ) {
					const long long countDiff =
						(long long)extracted.size() - (long long)manifest.size();
					std::cout << "  NOTE: the total virtual count also differs by " << countDiff
					          << " (header " << extracted.size() << " vs manifest "
					          << manifest.size() << ") -- this may be an ADDED/REMOVED OVERLOAD "
					          << "of `" << h.name << "` rather than an in-place signature edit "
					          << "(deleting one overload shifts a later same-named overload into "
					          << "this slot, which reads here as a SIGNATURE CHANGE).  Check the "
					          << "tail-mismatch messages below too." << std::endl;
				}
			} else {
				const bool hInManifest = inList( manifestNames, h.name );
				const bool mInHeader = inList( headerNames, m.name );
				if( !hInManifest && mInHeader ) {
					std::cout << "  IJob MID-VTABLE INSERT at slot " << firstDiff << ": `" << h.name
					          << "` is new and lands before `" << m.name << "` -- it must be "
					          << "APPENDED at the class tail instead (append-only vtable ABI)."
					          << std::endl;
				} else if( !mInHeader && hInManifest ) {
					std::cout << "  IJob REMOVAL at slot " << firstDiff << ": manifest's `" << m.name
					          << "` no longer exists in the header -- removing a shipped virtual "
					          << "is an ABI break." << std::endl;
				} else if( !hInManifest && !mInHeader ) {
					std::cout << "  IJob RENAME at slot " << firstDiff << ": `" << m.name << "` -> `"
					          << h.name << "` -- an out-of-tree caller/overrider sees this as an "
					          << "ABI break." << std::endl;
				} else {
					std::cout << "  IJob REORDER at slot " << firstDiff << ": header has `" << h.name
					          << "`, manifest has `" << m.name << "` (both known elsewhere, just "
					          << "at different positions)." << std::endl;
				}
			}
			std::cout << "  See the abi-preserving-api-evolution skill." << std::endl;
		}
		Check( firstDiff == common,
		       "IJob virtual order+signature matches the manifest prefix exactly (no "
		       "mid-vtable insert/reorder/rename/signature-change)" );
		if( extracted.size() < manifest.size() ) {
			std::cout << "  IJob.h is MISSING manifest tail entries (removal = ABI break): "
			          << "first missing `" << manifest[extracted.size()].signature << "`"
			          << std::endl;
		} else if( extracted.size() > manifest.size() ) {
			std::cout << "  NEW IJob tail virtual(s) not yet in the manifest -- append `"
			          << extracted[manifest.size()].signature
			          << "` (and any after it) to tests/IJobVtableManifest.txt in this commit "
			          << "(or regen -- RISE_REGEN_IJOB_VTABLE_MANIFEST=1, see the manifest's "
			          << "own header comment)." << std::endl;
		}
		Check( extracted.size() == manifest.size(),
		       "IJob virtual count matches the manifest (tail appends update the manifest "
		       "consciously)" );
	}


	// (5)-(8) Core library code invariants (full-sphere NEE, signals closed-writer, painter ri memo, DL-386 reflectance)
	// Cache all src/Library/*.{h,cpp} files once so the remaining four checks
	// (full-sphere NEE claimers, signal writers, painter ri census, and DL-386
	// reflectance reads) do not re-read src/Library from disk multiple times.
	struct LibSourceFile
	{
		fs::path path;
		std::string filename;
		std::string parentDirName;
		std::string raw;
	};
	std::vector<LibSourceFile> libSourceFiles;
	{
		const fs::path libDir = testsDir.parent_path() / "src" / "Library";
		if( fs::exists( libDir ) ) {
			for( const auto& e : fs::recursive_directory_iterator( libDir ) ) {
				if( !e.is_regular_file() ) { continue; }
				const fs::path& f = e.path();
				if( f.extension() != ".h" && f.extension() != ".cpp" ) { continue; }
				libSourceFiles.push_back( LibSourceFile{
					f,
					f.filename().string(),
					f.parent_path().filename().string(),
					SlurpFile( f )
				} );
			}
		}
	}

	// ---- Full-sphere NEE: the bit-identity guard --------------------------
	// `IMaterial::ScattersFullSphere()` lets a material (today: only
	// HairMaterial) ask LightSampler's NEE to evaluate the transmissive
	// hemisphere, using |cos| in place of the signed surface cosine.  The
	// whole safety argument for that change is that materials which do NOT
	// claim the capability are BIT-IDENTICAL, not merely close -- and that
	// argument is TEXTUAL, not numerical: each site is written
	//
	//     const Scalar cosX = bFullSphere ? std::fabs( cosXSigned ) : cosXSigned;
	//
	// so with `bFullSphere == false` the value is a plain copy and no
	// arithmetic runs at all.  A render-level golden CANNOT check this --
	// RISE's film accumulation is thread-order dependent, so two runs of the
	// same scene differ in the 5th decimal (verified directly against
	// EnvLightBalanceTest's own printed means) -- so the guard has to be
	// structural, and this is it.
	//
	// WHAT WOULD BREAK WITHOUT IT.  Someone "simplifies" a site to an
	// unconditional `std::fabs(...)`, every ordinary BRDF starts getting NEE
	// samples below its own horizon, and the only symptom is wasted shadow
	// rays -- until it lands on a material whose value() is wrongly nonzero
	// there, where it becomes real bias.  EnvLightBalanceTest would not
	// catch it (Lambertian value() returns 0 below the horizon, so the extra
	// samples contribute nothing); nothing else would either.
	{
		const fs::path repoRoot = testsDir.parent_path();
		const fs::path lsPath = repoRoot / "src" / "Library" / "Lights" / "LightSampler.cpp";

		const std::string src = SlurpFile( lsPath );
		Check( !src.empty(), "full-sphere NEE: LightSampler.cpp readable" );

		// Exactly six guarded sites: {delta light, mesh area light, env map}
		// x {RGB, NM}.  What the count actually pins: one of these six
		// silently DROPPED, or a literal unconditional fabs on a receiver
		// cosine.  It can NOT see a new receiver-side gate added later
		// without the guard (a new variable name matches neither literal) --
		// that reintroduction is caught only by review, not by this census.
		// Matched against a whitespace-collapsed copy so a reindent or a
		// line re-wrap does not fail the suite spuriously -- the FORM is what
		// is being pinned, not the layout.
		std::string flat;
		flat.reserve( src.size() );
		{
			bool inSpace = false;
			for( char c : src ) {
				const bool isSpace = ( c == ' ' || c == '\t' || c == '\n' || c == '\r' );
				if( isSpace ) { inSpace = true; continue; }
				if( inSpace && !flat.empty() ) { flat.push_back( ' ' ); }
				inSpace = false;
				flat.push_back( c );
			}
		}

		const char* kGuarded[] = {
			"bFullSphere ? std::fabs( cosSurfaceSigned ) : cosSurfaceSigned;",
			"bFullSphere ? std::fabs( cosEnvSigned ) : cosEnvSigned;",
		};
		int guardedSites = 0;
		for( const char* pat : kGuarded ) {
			size_t at = 0;
			const std::string needle( pat );
			while( ( at = flat.find( needle, at ) ) != std::string::npos ) {
				++guardedSites;
				at += needle.size();
			}
		}

		// The complement: no site may apply `fabs` to a surface/env cosine
		// UNCONDITIONALLY.  This is the mutation the guard exists to stop, and
		// it is invisible to every behavioural test in the tree.
		const bool unguardedFabs =
			flat.find( "std::fabs( cosSurfaceSigned );" ) != std::string::npos ||
			flat.find( "std::fabs( cosEnvSigned );" ) != std::string::npos ||
			flat.find( "std::fabs( Vector3Ops::Dot( vToLight, ri.vNormal ) )" ) != std::string::npos ||
			flat.find( "std::fabs( Vector3Ops::Dot( envDir, ri.vNormal ) )" ) != std::string::npos;
		Check( !unguardedFabs,
		       "full-sphere NEE: no LightSampler site takes |cos| of the surface/env cosine "
		       "UNCONDITIONALLY (that would change behaviour for every ordinary BRDF)" );
		Check( guardedSites == 6,
		       "full-sphere NEE: all six cosine sites (delta / area / env, RGB + NM) use the "
		       "guarded `bFullSphere ? std::fabs(X) : X` form -- an unguarded `fabs` would "
		       "change behaviour for EVERY material, not just full-sphere ones" );
		if( guardedSites != 6 ) {
			std::cout << "  full-sphere NEE: found " << guardedSites
			          << " guarded sites in LightSampler.cpp, expected 6" << std::endl;
		}

		// And the capability itself stays scarce.  Granting it to a material
		// whose value() does NOT transmit is a real bias (NEE would light its
		// back faces at full weight), so it must be a deliberate, reviewed
		// act -- not something that spreads by copy-paste. The explicit
		// allowlist below records the audited transmitting materials.
		// Robust in the direction that matters: the scan is RECURSIVE over
		// all of src/Library (claimers need not live in Materials/), and it
		// matches on a whitespace-flattened body so an `override` keyword, a
		// multi-line definition, or a reindent neither hides a claimer nor
		// false-fails the census.
		std::vector<std::string> claimers;
		for( const LibSourceFile& lf : libSourceFiles ) {
			const std::string& body = lf.raw;
			if( body.find( "ScattersFullSphere" ) == std::string::npos ) { continue; }
			std::string bflat;
			bflat.reserve( body.size() );
			bool ws = false;
			for( char ch : body ) {
				if( ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' ) { ws = true; continue; }
				if( ws && !bflat.empty() ) { bflat += ' '; }
				ws = false;
				bflat += ch;
			}
			size_t at = 0;
			bool claims = false;
			while( ( at = bflat.find( "ScattersFullSphere() const", at ) ) != std::string::npos ) {
				const std::string window = bflat.substr( at, 100 );
				if( window.find( "return true" ) != std::string::npos
				 || window.find( "eWeaveTransmissionThin" ) != std::string::npos
				 || window.find( "return pBase->ScattersFullSphere" ) != std::string::npos
				 || window.find( "return pMaterial.ScattersFullSphere" ) != std::string::npos
				 || window.find( "return bScattersFullSphere" ) != std::string::npos ) {
					claims = true; break;
				}
				at += 1;
			}
			if( claims ) {
				claimers.push_back( lf.filename );
			}
		}
		std::sort( claimers.begin(), claimers.end() );
		for( const std::string& c : claimers ) {
			std::cout << "  full-sphere material: " << c << std::endl;
		}
		Check( claimers.size() == 10
		    && claimers[0] == "CoatedMaterial.h"
		    && claimers[1] == "CompositeMaterial.h"
		    && claimers[2] == "DiffuseTransmissionMaterial.h"
		    && claimers[3] == "FabricMaterial.h"
		    && claimers[4] == "HairMaterial.h"
		    && claimers[5] == "LambertianLuminaireMaterial.h"
		    && claimers[6] == "PhongLuminaireMaterial.h"
		    && claimers[7] == "RoughDielectricMaterial.h"
		    && claimers[8] == "TranslucentMaterial.h"
		    && claimers[9] == "WeaveMaterial.h",
		       "full-sphere NEE: HairMaterial (unconditional), WeaveMaterial (conditional on "
		       "`transmission thin`, P2-B), TranslucentMaterial (unconditional, DL-157), "
		       "CompositeMaterial (DL-157 P2-1, CACHED at construction), FabricMaterial and "
		       "CoatedMaterial (DELEGATING via `pBase->ScattersFullSphere()`), and "
		       "RoughDielectricMaterial (unconditional GGX transmission), and "
		       "LambertianLuminaireMaterial / PhongLuminaireMaterial (DELEGATING via "
		       "`pMaterial.ScattersFullSphere()`) are the ONLY materials claiming ScattersFullSphere()" );
	}

	// ---- `signals` is written in a CLOSED set of files, and nowhere else ----
	// docs/CROSS_OBJECT_PROXIMITY_DESIGN.md §5.1.  The cross-object channel
	// (`pScene` / `pSelf` / `ptWorld`) is stamped ONCE, at the tail of
	// ObjectManager::CompleteShadingSignals, called by scene traversal and
	// extended SMS direct-object context completion -- and the whole
	// design rests on one invariant: NOTHING assigns `signals` after that
	// function returns.  A new assignment anywhere else would silently
	// overwrite the stamp with a default-constructed channel and turn every
	// `proximity()` in the frame into its neutral 0 -- a mask that quietly
	// stops painting, which is exactly the expensive kind of failure (it
	// still renders, it just renders wrong).
	//
	// GRANULARITY IS THE FILE, and that is the honest limit of what a text
	// scan can express: this cannot tell WHICH function inside SDFGeometry.cpp
	// does the writing, only that no NEW file has joined the set.  That is
	// still the check that matters, because every hazardous addition would be
	// in a new file (a new geometry intersector, a new transform layer, a new
	// painter pipe) rather than smuggled into one of the sanctioned files below.
	//
	// RED-PROVED by adding `ri.geometric.signals.primId = 3;` to a scratch
	// copy of Rendering/RayCaster.cpp: the census reported RayCaster.cpp and
	// this check went red.  (Done in a scratch copy, never in a tracked file.)
	{
		// The needle: a whole-word `signals` -- so `pSignals`, `m_signalCalls`
		// and `SurfaceSignalInfo` cannot match -- followed either by ` = ` (a
		// whole-struct assignment) or by `.field = ` (a member assignment).
		// `==` is excluded so a comparison is not read as a write.
		struct Scan
		{
			static bool IsIdentChar( const char c )
			{
				return ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' )
					|| ( c >= '0' && c <= '9' ) || c == '_';
			}
			//! Does `flat` contain a write to `signals` at or after `at`?
			static bool WritesAt( const std::string& flat, const size_t at )
			{
				size_t p = at + 7;								// past "signals"
				if( p < flat.size() && flat[p] == ' ' ) { ++p; }
				if( p < flat.size() && flat[p] == '.' ) {		// `signals.field ...`
					++p;
					const size_t idStart = p;
					while( p < flat.size() && IsIdentChar( flat[p] ) ) { ++p; }
					if( p == idStart ) { return false; }
					if( p < flat.size() && flat[p] == ' ' ) { ++p; }
				}
				return p + 1 < flat.size() && flat[p] == '=' && flat[p+1] != '=';
			}
		};

		std::vector<std::string> writers;
		bool nonindexedProvenanceOnly = true;
		for( const LibSourceFile& lf : libSourceFiles ) {
			if( lf.raw.find( "signals" ) == std::string::npos ) { continue; }
			const std::string src = StripCommentsPreservingLayout( lf.raw );
			std::string flat;
			flat.reserve( src.size() );
			bool ws = false;
			for( char ch : src ) {
				if( ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' ) { ws = true; continue; }
				if( ws && !flat.empty() ) { flat += ' '; }
				ws = false;
				flat += ch;
			}
			size_t at = 0;
			bool writes = false;
			while( ( at = flat.find( "signals", at ) ) != std::string::npos ) {
				const bool wholeWord = ( at == 0 || !Scan::IsIdentChar( flat[at-1] ) );
				if( wholeWord && Scan::WritesAt( flat, at ) ) {
					writes = true;
					if( lf.filename == "TriangleMeshGeometrySpecializations.h" ) {
						size_t member = at + 7;
						if( member < flat.size() && flat[member] == ' ' ) ++member;
						const bool qualified = member < flat.size() && flat[member] == '.';
						if( qualified ) ++member;
						const size_t begin = member;
						while( member < flat.size() && Scan::IsIdentChar(flat[member]) ) ++member;
						const std::string field = flat.substr(begin, member-begin);
						nonindexedProvenanceOnly = nonindexedProvenanceOnly && qualified
							&& (field == "pProvider" || field == "primId" || field == "baryA" || field == "baryB");
					}
				}
				at += 1;
			}
			if( writes ) { writers.push_back( lf.filename ); }
		}
		std::sort( writers.begin(), writers.end() );
		for( const std::string& w : writers ) {
			std::cout << "  signals writer: " << w << std::endl;
		}

		const char* kAllowedSignalWriters[] = {
			"BDPTIntegrator.cpp",
			"BSSRDFSampling.cpp",
			"CSGObject.cpp",
			"ExpressionEval.h",
			"ExpressionPainter.cpp",
			"LightSampler.cpp",
			"ManifoldSolver.cpp",
			"ObjectManager.cpp",
			"PathTracingIntegrator.cpp",
			"PathVertexEval.h",
			"RandomWalkSSS.cpp",
			"RayIntersectionGeometric.h",
			"SDFGeometry.cpp",
			"TriangleMeshGeometryIndexedSpecializations.h",
			"TriangleMeshGeometrySpecializations.h",
		};
		const size_t nAllowed = sizeof( kAllowedSignalWriters ) / sizeof( kAllowedSignalWriters[0] );
		bool setMatches = ( writers.size() == nAllowed );
		for( size_t i = 0; setMatches && i < nAllowed; ++i ) {
			setMatches = ( writers[i] == kAllowedSignalWriters[i] );
		}
		Check( nonindexedProvenanceOnly,
		       "nonindexed mesh signal writes contain only primitive provenance, preserving cross-object stamps" );
		Check( setMatches,
		       "cross-object signal channel: signal writers match the fifteen sanctioned files in "
		       "docs/CROSS_OBJECT_PROXIMITY_DESIGN.md section 5.1; new writers require an audited stamp contract" );
		if( !setMatches ) {
			std::cout << "  expected exactly:" << std::endl;
			for( size_t i = 0; i < nAllowed; ++i ) {
				std::cout << "    " << kAllowedSignalWriters[i] << std::endl;
			}
		}
	}

	// ---- Painter `ri` reads must be a subset of the L2 memo key's cover ----
	{
		const char* kKeyedPainterRiFields[] = {
			"GeomNormalOpposesArrival",
			"HasTrueGeomSide",
			"arrivalGeomFacing",
			"bGeomNormalOrientedToRay",
			"bHasCoatDecodeOnb",
			"bHasNormalMapFrame",
			"bHasTexCoord1",
			"bHasVertexColor",
			"bHit",
			"bIsCameraRay",
			"coatDecodeOnb",
			"derivatives",
			"normalMapOnb",
			"pCamera",
			"pObjectInfo",
			"pmxObjectToWorld",
			"pmxWorldToObject",
			"ptCoord",
			"ptCoord1",
			"ptIntersection",
			"ptObjIntersec",
			"ray",
			"signals",
			"txFootprint",
			"vColor",
			"vGeomNormal",
			"vNormal",
			"vReliefObjStep",
		};
		const size_t nKeyed = sizeof( kKeyedPainterRiFields ) / sizeof( kKeyedPainterRiFields[0] );

		std::vector<std::string> unaccounted;
		std::vector<std::string> seen;
		int painterFiles = 0;
		for( const LibSourceFile& lf : libSourceFiles ) {
			if( lf.parentDirName != "Painters" ) { continue; }
			++painterFiles;
			const std::string src = StripCommentsPreservingLayout( lf.raw );

			// (1) every identifier bound to a RayIntersectionGeometric
			// reference or pointer in this file.
			std::vector<std::string> names;
			const char* kDecl[] = { "RayIntersectionGeometric&", "RayIntersectionGeometric *",
			                        "RayIntersectionGeometric*", "RayIntersectionGeometric &" };
			for( const char* d : kDecl ) {
				size_t at = 0;
				const size_t dlen = std::strlen( d );
				while( ( at = src.find( d, at ) ) != std::string::npos ) {
					size_t p = at + dlen;
					while( p < src.size() && ( src[p] == ' ' || src[p] == '\t' ) ) { ++p; }
					const size_t st = p;
					while( p < src.size() && ( std::isalnum( (unsigned char)src[p] ) || src[p] == '_' ) ) { ++p; }
					if( p > st ) { names.push_back( src.substr( st, p - st ) ); }
					at += dlen;
				}
			}
			std::sort( names.begin(), names.end() );
			names.erase( std::unique( names.begin(), names.end() ), names.end() );

			// (2) every `<name>.<field>` / `<name>-><field>` read.
			for( const std::string& n : names ) {
				const char* kOps[] = { ".", "->" };
				for( const char* op : kOps ) {
					const std::string needle = n + op;
					size_t at = 0;
					while( ( at = src.find( needle, at ) ) != std::string::npos ) {
						const bool wholeWord = ( at == 0 ||
							!( std::isalnum( (unsigned char)src[at-1] ) || src[at-1] == '_' ) );
						size_t p = at + needle.size();
						const size_t st = p;
						while( p < src.size() && ( std::isalnum( (unsigned char)src[p] ) || src[p] == '_' ) ) { ++p; }
						if( wholeWord && p > st ) {
							const std::string field = src.substr( st, p - st );
							seen.push_back( field );
							bool ok = false;
							for( size_t i = 0; i < nKeyed; ++i ) {
								if( field == kKeyedPainterRiFields[i] ) { ok = true; break; }
							}
							if( !ok ) {
								unaccounted.push_back( lf.filename + ": " + n + op + field );
							}
						}
						at += needle.size();
					}
				}
			}
		}
		std::sort( seen.begin(), seen.end() );
		seen.erase( std::unique( seen.begin(), seen.end() ), seen.end() );
		std::sort( unaccounted.begin(), unaccounted.end() );
		unaccounted.erase( std::unique( unaccounted.begin(), unaccounted.end() ), unaccounted.end() );

		Check( painterFiles > 0, "painter-ri census: found src/Library/Painters to scan" );
		std::cout << "  painter `ri` fields read (" << seen.size() << "):";
		for( const std::string& w : seen ) { std::cout << " " << w; }
		std::cout << std::endl;
		for( const std::string& u : unaccounted ) {
			std::cout << "  UNACCOUNTED painter ri read: " << u << std::endl;
		}
		Check( unaccounted.empty(),
		       "painter-ri census: every RayIntersectionGeometric field read in "
		       "src/Library/Painters is accounted for by ExpressionMemo::ProgramKey -- "
		       "either as a context value it already compares or in DL-25's "
		       "PainterSampleHitKey.  A field outside that set makes a sample()-calling "
		       "expression program's L2 memo entry return one hit's answer at another "
		       "hit; extend PainterSampleHitKey (and its kFields, Equals and "
		       "MakeSampleHitKey) together with this list" );
	}

	// ---- DL-386: material reflectance reads go through ReflectanceColor ----
	{
		std::vector<std::string> rawReads;
		int matFiles = 0;
		for( const LibSourceFile& lf : libSourceFiles ) {
			if( lf.parentDirName != "Materials" ) { continue; }
			++matFiles;
			const std::string& fname = lf.filename;
			const std::string code = StripCommentsPreservingLayout( lf.raw );
			std::istringstream ls( code );
			std::string line;
			int lineNo = 0;
			while( std::getline( ls, line ) ) {
				++lineNo;
				const std::string where = fname + ":" + std::to_string( lineNo );
				if( line.find( "GuardedGetColorNM(" ) != std::string::npos ) {
					rawReads.push_back( where + "  GuardedGetColorNM (use ReflectanceColorNM)" );
				}
				for( size_t p = line.find( "GetColorNM(" ); p != std::string::npos;
				     p = line.find( "GetColorNM(", p + 1 ) ) {
					if( p >= 7 && line.compare( p - 7, 7, "Guarded" ) == 0 ) { continue; }
					if( fname == "CoatedBRDF.cpp" || fname == "FabricBRDF.cpp" ||
					    fname == "WeaveBRDF.cpp" ) { continue; }
					rawReads.push_back( where + "  raw GetColorNM" );
				}
				for( size_t p = line.find( "GetColor(" ); p != std::string::npos;
				     p = line.find( "GetColor(", p + 1 ) ) {
					size_t q = p + 9;
					while( q < line.size() && ( line[q] == ' ' || line[q] == '\t' ) ) { ++q; }
					if( q < line.size() && line[q] == ')' ) { continue; }	// accessor `GetColor()`
					if( fname == "LambertianEmitter.cpp" || fname == "PhongEmitter.cpp" ) { continue; }
					if( line.find( "pRotation->GetColor(" ) != std::string::npos ) { continue; }
					if( line.find( "coatNormalPainter.GetColor(" ) != std::string::npos ) { continue; }
					rawReads.push_back( where + "  raw GetColor(ri)" );
				}
			}
		}
		Check( matFiles > 0, "DL-386: found src/Library/Materials to scan" );
		for( const std::string& r : rawReads ) {
			std::cout << "  DL-386 unclamped reflectance read: " << r << std::endl;
		}
		Check( rawReads.empty(),
		       "DL-386: every material reflectance-colour read goes through "
		       "ReflectanceColor / ReflectanceColorNM (negative channels -> 0); raw "
		       "reads only for emitters, the GGX rotation painter and the coat normal map" );
	}


	// ---- Agent verb-set enumeration parity (fix rounds 17, 20) ---------
	// WHY THIS EXISTS.  Nine review rounds on fix/gui-agent-chattiness; the
	// executable code has been clean since round 2 and EVERY finding for the
	// last five rounds was a doc/claim mismatch -- four of them COUNT or
	// ENUMERATION drift in the agent-facing comment family.  Round 13
	// declared this exact sweep done, fixed two instances, and missed the
	// one attached to IsReadSafeVerb itself; round 17 found that one plus
	// six siblings ("the 3 mutating verbs" where there are five, a
	// blind-edit mutation set missing its batch forms).  Hand-fixing the
	// cited number each round is what makes it recur, so the class is
	// mechanized here instead.
	//
	// GROUND TRUTH IS THE CODE, NOT A LIST IN THIS FILE.  The verb sets are
	// parsed out of AgentRpc.cpp's IsReadSafeVerb / IsProposeSafeVerb
	// bodies -- the two functions the dispatcher's autonomy choke point
	// actually calls.  A hardcoded copy here would just relocate the drift.
	//
	// WHAT IS ENFORCED (deliberately narrow, so unrelated prose edits do not
	// trip it -- an empirical sweep of src/Library/Agent showed a blanket
	// "any list of 3+ verb names" rule false-positives on the many LEGITIMATE
	// subsets, e.g. "the 3 single-item verbs", "read_document/read_schema/
	// read_skill/validate"):
	//   (A) A CLAIM of the form "<N> [<prefix>-]mutating verb(s)/tool(s)":
	//       N must equal the size of IsProposeSafeVerb's set, and when the
	//       claim is immediately followed by a parenthesised list of verb
	//       names, that list must BE that set.
	//   (B) A list introduced by "read-safe allowlist (" or by
	//       "IsReadSafeVerb -- " must be exactly IsReadSafeVerb's set.
	// Anything not carrying one of those anchors is left alone: an author
	// naming a subset in prose is not making a set claim.  The corollary --
	// stated here because it is the maintenance rule -- is that a NEW remote
	// restatement should use one of these anchor phrasings so it is covered.
	//
	// WHERE IT LOOKS (round 20 widened this; round 17's scanner saw `//`
	// lines ONLY; FIX 5b, 2026-08-09, widened it again to the GUI bridge
	// sources -- see the DISCLOSED RESIDUAL note and the scan below).  Every
	// prose run in src/Library/Agent/*.{cpp,h} (part (A) ALSO runs, narrowed,
	// over build/XCode/rise/RISE-GUI/**/*.{swift,h,mm} and
	// build/VS2022/RISE-GUI/**/*.{h,cpp}):
	//   * runs of consecutive `//` lines,
	//   * `/* */` blocks, and
	//   * runs of adjacent string literals -- the MODEL-FACING tool
	//     descriptions, which is where the finding that started this family
	//     actually lived and which round 17 could not see at all.
	// A finding in a literal is tagged "(MODEL-FACING literal)" so the author
	// knows the text a model reads is what is wrong.
	//
	// DISCLOSED RESIDUAL, precisely.  (1) UN-ANCHORED prose: a bare
	// "propose_patch/insert_chunk/remove_chunk" with no counted-mutating or
	// read-safe-allowlist anchor is invisible by design (the anchors are what
	// keep the many legitimate subsets from false-positiving).  Rephrase such
	// a restatement into an anchor form to buy coverage.  (2) Files outside
	// src/Library/Agent -- the GUI bridges' own host-loop/bridge sources
	// (build/XCode/rise/RISE-GUI/**/*.{swift,h,mm}, build/VS2022/RISE-GUI/**/*.{h,cpp})
	// are ALSO scanned since FIX 5b (2026-08-09 R1 fix round), but for part (A)'s
	// counted-mutating-verb claim ONLY -- not part (B)'s read-safe-allowlist
	// enumeration.  This is CODE-ENFORCED (FIX C, round-3 fix, 2026-08-09):
	// part (B) is gated on `isAgentFile` inside the scan loop below, not just
	// documented here -- an earlier draft of this loop ran BOTH parts over
	// the full agentFiles+guiFiles union with no per-file branch, and did not
	// false-positive only because existing GUI prose happened to be followed
	// by capitalized identifiers that parseRun's lowercase-only isVerbChar
	// rejects, which is luck, not enforcement.  docs and skills restate these
	// sets too and remain UNSCANNED here; only the reason-code registry below
	// scans repo-wide.  (3) Raw string literals (`R"(...)"`) are not decoded;
	// none exist in this tree.
	{
		const fs::path repoRoot = testsDir.parent_path();
		const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		const std::string rpcCpp = slurp( agentDir / "AgentRpc.cpp" );
		Check( !rpcCpp.empty(), "verb-parity: AgentRpc.cpp read" );
		// GROUND TRUTH IS CODE, NOT COMMENT TEXT (fix round 20).  These
		// predicates are heavily commented, and a comment inside the body
		// that merely QUOTES a word used to be parsed as a verb name -- a
		// false positive that told the author to "fix" correct comments.
		const std::string rpcCode = StripCommentsPreservingLayout( rpcCpp );

		// The ordered string literals inside a `bool <fn>( ... )` body.
		auto verbsIn = [&]( const char* fn ) -> std::vector<std::string> {
			std::vector<std::string> v;
			const std::string sig = std::string( "bool " ) + fn + "( const std::string& method )";
			const size_t s = rpcCode.find( sig );
			if( s == std::string::npos ) { return v; }
			const size_t open = rpcCode.find( '{', s );
			if( open == std::string::npos ) { return v; }
			int depth = 0; size_t end = open;
			for( size_t i = open; i < rpcCode.size(); ++i ) {
				if( rpcCode[i] == '{' ) { ++depth; }
				else if( rpcCode[i] == '}' ) { if( --depth == 0 ) { end = i; break; } }
			}
			for( size_t i = open; i < end; ++i ) {
				if( rpcCode[i] != '"' ) { continue; }
				const size_t q = rpcCode.find( '"', i + 1 );
				if( q == std::string::npos ) { break; }
				v.push_back( rpcCode.substr( i + 1, q - i - 1 ) );
				i = q;
			}
			return v;
		};
		const std::vector<std::string> readSafe = verbsIn( "IsReadSafeVerb" );
		const std::vector<std::string> proposeSafe = verbsIn( "IsProposeSafeVerb" );
		Check( readSafe.size() >= 5,
		       "verb-parity: parsed IsReadSafeVerb's body (sanity: >=5 verbs; got "
		       + std::to_string( readSafe.size() ) + ")" );
		Check( proposeSafe.size() >= 3,
		       "verb-parity: parsed IsProposeSafeVerb's body (sanity: >=3 verbs; got "
		       + std::to_string( proposeSafe.size() ) + ")" );

		std::vector<std::string> readSorted = readSafe, proposeSorted = proposeSafe;
		std::sort( readSorted.begin(), readSorted.end() );
		std::sort( proposeSorted.begin(), proposeSorted.end() );
		{
			std::vector<std::string> both;
			std::set_intersection( readSorted.begin(), readSorted.end(),
			                       proposeSorted.begin(), proposeSorted.end(),
			                       std::back_inserter( both ) );
			Check( both.empty(),
			       "verb-parity: the read-safe and mutating sets are DISJOINT (a verb in "
			       "both would make the Read-posture refusal meaningless)" );
		}
		std::vector<std::string> known = readSorted;
		known.insert( known.end(), proposeSorted.begin(), proposeSorted.end() );
		std::sort( known.begin(), known.end() );
		auto isKnownVerb = [&]( const std::string& t ) {
			return std::binary_search( known.begin(), known.end(), t );
		};
		auto join = []( const std::vector<std::string>& v ) {
			std::string s;
			for( size_t i = 0; i < v.size(); ++i ) { if( i ) s += "/"; s += v[i]; }
			return s;
		};

		auto lower = []( std::string s ) {
			for( char& ch : s ) { ch = (char)tolower( (unsigned char)ch ); }
			return s;
		};
		auto isVerbChar = []( char ch ) {
			return islower( (unsigned char)ch ) || isdigit( (unsigned char)ch ) || ch == '_';
		};
		// Parse the maximal `/`- or `,`-separated run of KNOWN verb names
		// starting at `i` (skipping leading space and one `(`).  Empty when
		// the text there is not a verb list at all -- e.g. "(IsProposeSafeVerb)"
		// or "(the 3 single-item verbs ...", both of which must be left alone.
		auto parseRun = [&]( const std::string& b, size_t i, bool requireParen ) {
			std::vector<std::string> run;
			while( i < b.size() && isspace( (unsigned char)b[i] ) ) { ++i; }
			if( i < b.size() && b[i] == '(' ) { ++i; }
			else if( requireParen ) { return run; }
			for( ;; ) {
				while( i < b.size() && isspace( (unsigned char)b[i] ) ) { ++i; }
				size_t e = i;
				while( e < b.size() && isVerbChar( b[e] ) ) { ++e; }
				const std::string tok = b.substr( i, e - i );
				if( tok.empty() || !isKnownVerb( tok ) ) { break; }
				run.push_back( tok );
				i = e;
				while( i < b.size() && isspace( (unsigned char)b[i] ) ) { ++i; }
				if( i < b.size() && ( b[i] == '/' || b[i] == ',' ) ) { ++i; continue; }
				break;
			}
			return run;
		};
		auto setOf = []( std::vector<std::string> v ) {
			std::sort( v.begin(), v.end() );
			v.erase( std::unique( v.begin(), v.end() ), v.end() );
			return v;
		};

		std::vector<std::string> verbProblems;
		int countedMutatingClaims = 0, mutatingRunsChecked = 0, readSafeRunsChecked = 0;
		int literalClaimsChecked = 0;
		std::vector<fs::path> agentFiles;
		for( const auto& e : fs::directory_iterator( agentDir ) ) {
			if( !e.is_regular_file() ) { continue; }
			const std::string ext = e.path().extension().string();
			if( ext == ".cpp" || ext == ".h" || ext == ".hpp" ) { agentFiles.push_back( e.path() ); }
		}
		std::sort( agentFiles.begin(), agentFiles.end() );
		Check( agentFiles.size() >= 5,
		       "verb-parity: found the src/Library/Agent sources to scan (got "
		       + std::to_string( agentFiles.size() ) + ")" );

		// FIX 5b (P2, 2026-08-09 R1 fix round): the DISCLOSED RESIDUAL above ("Files outside
		// src/Library/Agent -- the GUI bridges ... restate these sets too") is exactly the gap that let
		// FIX 4's four stale "5 mutating verbs" GUI sites (RISEViewportBridge.h x2, ViewportBridge.h x2,
		// ChatPanel.cpp) survive undetected -- extend the SAME anchored counted-claim scan (part (A) above)
		// to the GUI host-loop/bridge sources that restate this count in prose:
		// build/XCode/rise/RISE-GUI/**/*.{swift,h,mm} and build/VS2022/RISE-GUI/**/*.{h,cpp}.  Deliberately
		// NARROWER than the Agent-dir scan: only part (A)'s counted-mutating-verb claim is checked on these
		// files, not part (B)'s read-safe-allowlist enumeration -- every GUI site found in this arc restates
		// ONLY the mutating count/list, never the read-safe set, so wiring (B) here would be untested dead
		// code with no real coverage to show for it; a narrower, provably-live check beats a broader,
		// unverified one.  (ExtractProseBlocks's generic `//` / `/* */` / string-literal grammar covers
		// Objective-C++ (.mm) and Swift line/block comments the same way it covers C++; Swift's `///` doc
		// marker is not specially recognised, but that only folds one extra leading `/` into the prose text,
		// which the substring/anchor search below does not care about.)
		std::vector<fs::path> guiFiles;
		{
			std::error_code ec;
			struct GuiRoot { fs::path dir; std::vector<std::string> exts; };
			const GuiRoot roots[] = {
				{ repoRoot / "build" / "XCode" / "rise" / "RISE-GUI", { ".swift", ".h", ".mm" } },
				{ repoRoot / "build" / "VS2022" / "RISE-GUI",         { ".h", ".cpp" } },
			};
			for( const GuiRoot& root : roots ) {
				fs::recursive_directory_iterator it( root.dir, ec ), end;
				if( ec ) { continue; }
				for( ; it != end; it.increment( ec ) ) {
					if( ec ) { break; }
					if( !it->is_regular_file() ) { continue; }
					const std::string ext = it->path().extension().string();
					if( std::find( root.exts.begin(), root.exts.end(), ext ) != root.exts.end() )
						guiFiles.push_back( it->path() );
				}
			}
		}
		std::sort( guiFiles.begin(), guiFiles.end() );
		// Liveness for the GUI extension itself: if the roots above ever get renamed/moved, this silently
		// degenerating to zero files would silently disable the exact coverage FIX 5b exists to add.
		Check( guiFiles.size() >= 4,
		       "verb-parity: found the GUI bridge/host-loop sources to scan (got "
		       + std::to_string( guiFiles.size() ) + ")" );

		std::vector<fs::path> scanFiles = agentFiles;
		scanFiles.insert( scanFiles.end(), guiFiles.begin(), guiFiles.end() );

		// FIX C (P2, round-3 fix, 2026-08-09): part (B) below (the read-safe-
		// allowlist enumeration check) runs ONLY against agentFiles, matching
		// the DISCLOSED RESIDUAL note above.  A linear membership test against
		// the (small, single-digit-to-low-double-digit) agentFiles list is
		// cheap enough not to warrant a set/map here.
		auto isAgentFile = [&]( const fs::path& f ) {
			return std::find( agentFiles.begin(), agentFiles.end(), f ) != agentFiles.end();
		};

		for( const fs::path& f : scanFiles ) {
			const bool fileIsAgentFile = isAgentFile( f );
			const std::string name = f.filename().string();
			for( const ProseBlock& blk : ExtractProseBlocks( slurp( f ) ) ) {
				const std::string& b = blk.text;
				const std::string lb = lower( b );
				const std::string kind = blk.kind;
				auto where = [&]( size_t off ) {
					return name + ":" + std::to_string( blk.LineAt( off ) )
					       + ( kind == std::string( "string" ) ? " (MODEL-FACING literal)" : "" );
				};

				// (A) "<N> [<prefix>-]mutating verb(s)/tool(s)"
				for( size_t p = lb.find( "mutating" ); p != std::string::npos;
				     p = lb.find( "mutating", p + 1 ) ) {
					if( p > 0 && ( isalpha( (unsigned char)lb[p-1] ) || lb[p-1] == '_' ) ) { continue; }
					// right side: whitespace then verb/tool
					size_t r = p + 8;
					while( r < lb.size() && isspace( (unsigned char)lb[r] ) ) { ++r; }
					const bool isVerbWord = lb.compare( r, 4, "verb" ) == 0;
					const bool isToolWord = lb.compare( r, 4, "tool" ) == 0;
					if( !isVerbWord && !isToolWord ) { continue; }
					size_t afterWord = r + 4;
					if( afterWord < lb.size() && lb[afterWord] == 's' ) { ++afterWord; }
					// left side: optional hyphenated prefix word, then a count.
					size_t l = p;
					while( l > 0 && isspace( (unsigned char)lb[l-1] ) ) { --l; }
					if( l > 0 && lb[l-1] == '-' ) {
						--l;
						while( l > 0 && isalpha( (unsigned char)lb[l-1] ) ) { --l; }
						while( l > 0 && isspace( (unsigned char)lb[l-1] ) ) { --l; }
					}
					size_t numEnd = l, numBeg = l;
					while( numBeg > 0 && isalnum( (unsigned char)lb[numBeg-1] ) ) { --numBeg; }
					const std::string numTok = lb.substr( numBeg, numEnd - numBeg );
					static const char* kWords[] = { "zero","one","two","three","four","five",
					                                "six","seven","eight","nine","ten" };
					long stated = -1;
					if( !numTok.empty() && isdigit( (unsigned char)numTok[0] )
					    && numTok.find_first_not_of( "0123456789" ) == std::string::npos ) {
						stated = std::stol( numTok );
					} else {
						for( long w = 0; w < 11; ++w ) { if( numTok == kWords[w] ) { stated = w; break; } }
					}
					if( stated < 0 ) { continue; }   // not a counted claim
					++countedMutatingClaims;
					if( kind == std::string( "string" ) ) { ++literalClaimsChecked; }
					if( (size_t)stated != proposeSafe.size() ) {
						verbProblems.push_back(
							where( numBeg ) + ": claims \"" + numTok + " mutating "
							+ ( isVerbWord ? "verb" : "tool" ) + "s\" but IsProposeSafeVerb has "
							+ std::to_string( proposeSafe.size() ) + " (" + join( proposeSorted ) + ")" );
					}
					const std::vector<std::string> run = parseRun( b, afterWord, true );
					if( run.empty() ) { continue; }   // "(IsProposeSafeVerb)", "(the 3 ...)"
					++mutatingRunsChecked;
					if( setOf( run ) != proposeSorted ) {
						verbProblems.push_back(
							where( afterWord ) + ": the mutating-verb list \"" + join( run )
							+ "\" is not IsProposeSafeVerb's set (" + join( proposeSorted ) + ")" );
					}
				}

				// (B) "read-safe allowlist (" / "IsReadSafeVerb -- ".  FIX C
				// (round-3 fix, 2026-08-09): agentFiles ONLY -- see the
				// DISCLOSED RESIDUAL note and the `fileIsAgentFile` gate set
				// up above the outer loop.
				if( fileIsAgentFile ) {
					const char* anchors[] = { "read-safe allowlist", "isreadsafeverb --" };
					for( int a = 0; a < 2; ++a ) {
						const std::string anchor = anchors[a];
						for( size_t p = lb.find( anchor ); p != std::string::npos;
						     p = lb.find( anchor, p + 1 ) ) {
							const std::vector<std::string> run =
								parseRun( b, p + anchor.size(), false );
							if( run.empty() ) { continue; }
							++readSafeRunsChecked;
							if( setOf( run ) != readSorted ) {
								verbProblems.push_back(
									where( p ) + ": the read-safe allowlist \"" + join( run )
									+ "\" is not IsReadSafeVerb's set (" + join( readSorted ) + ")" );
							}
						}
					}
				}
			}
		}

		for( const std::string& p : verbProblems ) {
			std::cout << "  AGENT VERB-SET DRIFT: " << p << std::endl;
		}
		if( !verbProblems.empty() ) {
			std::cout << "  Fix the TEXT at each line above -- the comment, or, where it is "
			          << "tagged (MODEL-FACING literal), the tool description a model reads. "
			          << "src/Library/Agent/AgentRpc.cpp's IsReadSafeVerb / IsProposeSafeVerb "
			          << "bodies are the source of truth; if the CODE is what changed, the text "
			          << "still has to follow.  Prefer deleting a restated count over "
			          << "re-deriving it." << std::endl;
		}
		Check( verbProblems.empty(),
		       "agent verb-set enumerations in src/Library/Agent match IsReadSafeVerb / "
		       "IsProposeSafeVerb" );
		// Liveness: the guard must actually be finding anchored claims.  Not a
		// fixed expected count (that would be the very defect being fixed) --
		// just proof that rewording every anchor away cannot silently disable
		// the check.
		Check( countedMutatingClaims > 0 && mutatingRunsChecked > 0 && readSafeRunsChecked > 0
		       && literalClaimsChecked > 0,
		       "agent verb-set guard is LIVE (counted-mutating claims: "
		       + std::to_string( countedMutatingClaims ) + ", mutating lists: "
		       + std::to_string( mutatingRunsChecked ) + ", read-safe lists: "
		       + std::to_string( readSafeRunsChecked ) + ", MODEL-FACING literal claims: "
		       + std::to_string( literalClaimsChecked )
		       + ") -- a zero here means the anchor phrasings were reworded away; a zero on "
		       "the LAST one means no model-facing description carries a checkable claim, "
		       "which is where this family's findings keep landing" );
	}

	// ---- The enumeration guards' own parser, red-proved (fix round 20) --
	// The round-17 mechanism was defective in ways only a test of the TEST
	// can pin: it ingested comment text as ground truth and saw neither
	// `/* */` blocks nor string literals.  Each case below is one of the
	// reviewer's red-proofs, frozen so the mechanism cannot regress to it.
	{
		const std::string sample =
			"bool Pick( const std::string& m )\n"
			"{\n"
			"\t// a comment that says \"ghost\" must not become a value\n"
			"\treturn m == \"alpha\" || m == \"beta\";\n"
			"}\n"
			"//! run line one\n"
			"//! run line two\n"
			"int x = 1;   // detached\n"
			"/* block comment mentions five mutating verbs */\n"
			"const char* d = \"first literal \"\n"
			"                \"second literal, escaped \\\"quoted\\\" word\";\n"
			"// value = \"dead\";\n";

		const std::string code = StripCommentsPreservingLayout( sample );
		Check( code.size() == sample.size(),
		       "self-test: comment stripping preserves offsets" );
		Check( code.find( "ghost" ) == std::string::npos
		       && code.find( "dead" ) == std::string::npos
		       && code.find( "block comment" ) == std::string::npos,
		       "self-test: a quoted word inside a `//` comment, a commented-out assignment, and a "
		       "`/* */` block are ALL invisible to a ground-truth parser" );
		Check( code.find( "\"alpha\"" ) != std::string::npos
		       && code.find( "\"beta\"" ) != std::string::npos,
		       "self-test: real string literals survive comment stripping" );

		const std::vector<ProseBlock> blocks = ExtractProseBlocks( sample );
		bool sawRun = false, sawBlockComment = false, sawJoinedLiteral = false, sawGhost = false;
		for( const ProseBlock& b : blocks ) {
			if( b.text.find( "run line one" ) != std::string::npos
			    && b.text.find( "run line two" ) != std::string::npos ) { sawRun = true; }
			if( b.text.find( "five mutating verbs" ) != std::string::npos ) { sawBlockComment = true; }
			if( b.text.find( "first literal" ) != std::string::npos
			    && b.text.find( "second literal" ) != std::string::npos
			    && b.text.find( "\"quoted\"" ) != std::string::npos ) { sawJoinedLiteral = true; }
			if( b.text.find( "ghost" ) != std::string::npos ) { sawGhost = true; }
		}
		Check( sawRun, "self-test: consecutive `//` lines join into ONE prose run" );
		Check( sawBlockComment, "self-test: a `/* */` block is scanned for claims" );
		Check( sawJoinedLiteral,
		       "self-test: adjacent MODEL-FACING string literals join, with `\\\"` decoded" );
		Check( sawGhost, "self-test: comment prose is still scanned as PROSE (only ground truth excludes it)" );
	}

	// ---- GUI edit-refusal retry gate (FIX 2) --------------------------
	// WHY THIS IS GUARDED IN SOURCE.  Both GUI chat drivers now RETRY an
	// edit tool call that came back a retriable refusal, instead of
	// spending a full LLM round-trip per retry (the measured failure: an
	// agent refused five times with "editor transaction or gesture in
	// progress", burning ~13 of a 23-turn session).  The retry is SAFE only
	// because of one condition: the batch verbs (insert_chunks /
	// propose_patches) are SEQUENTIAL and BEST-EFFORT -- AgentRpc.cpp
	// documents that a rejected element does not stop the batch -- so a
	// batch can be PARTIALLY applied, and re-issuing one whose result
	// merely says `retriable` would DOUBLE-APPLY whatever already landed.
	//
	// Dropping the `applied == 0` half of the gate would leave a retry that
	// still LOOKS correct, still passes every functional test (the happy
	// path is a full refusal), and silently duplicates chunks in exactly
	// the scene-building sessions that batch the most, so it is pinned
	// here, on both platforms.
	//
	// WHAT THESE PINS DO AND DO NOT PROVE.  They are SUBSTRING matches
	// against the two drivers' source: they prove each condition's TEXT is
	// still present in the named function's body.  They do NOT execute
	// either gate, so they cannot see a change that leaves every pinned
	// string in place and still admits a partially-applied batch (append
	// `&& false` to each Qt guard, or `||` in a re-admitting clause on the
	// Swift side, and this whole section stays green -- verified by doing
	// it).  The truth table the pins are describing is asserted
	// BEHAVIOURALLY, on a transliterated copy, by
	// EditRefusalGateBehaviour() (defined above main, called at the end of
	// this section) -- read that pair together: the copy is what runs, and
	// these string pins are the only thing tying it to the code that ships.
	//
	// ROUND 2 (P1-1) -- THE GUARD MUST GUARD ITS OWN WIRING.  As first
	// written this section pinned the helpers, the gate, the bound, the
	// backoff table, the teardown answer and the verb set -- but NOT the
	// two DISPATCH SITES that call any of it.  Deleting one line on each
	// platform (macOS `responseLine = await retryWhollyRefusedEditToolCall
	// (...)` -> `responseLine = firstResponse`; Windows the
	// `if (isRetriableEditVerb(...) && editRefusalIsWhollyUnapplied(...))`
	// block in processNextToolCall) disconnected the ENTIRE fix while
	// leaving every Check in this section green.  Section (0) below closes
	// that: the wiring is now pinned inside the two dispatchers' extracted
	// BODIES, so the fix cannot be silently unplugged.
	//
	// Ground truth for the VERB SET is AgentRpc.cpp's IsProposeSafeVerb --
	// the mutating verbs are exactly the ones whose results carry the
	// `applied`+`retriable` pair the gate reads.  This file names no verb
	// of its own, and (round 20) parses that set, and both drivers' copies
	// of it, with COMMENTS STRIPPED: a comment containing a quoted word
	// anywhere in any of the three bodies used to be read as a verb name.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		auto bodyBetween = []( const std::string& src, const char* begin,
		                       const char* next ) -> std::string {
			const size_t b = src.find( begin );
			if( b == std::string::npos ) return std::string();
			const size_t e = src.find( next, b );
			if( e == std::string::npos ) return std::string();
			return src.substr( b, e - b );
		};
		const std::string rpcCpp = StripCommentsPreservingLayout(
			slurp( repoRoot / "src" / "Library" / "Agent" / "AgentRpc.cpp" ) );
		const std::string macChat = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ChatViewModel.swift" );
		const std::string winChat = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.cpp" );
		const std::string winChatHeader = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.h" );

		// The mutating verb set, parsed out of IsProposeSafeVerb's body.
		std::vector<std::string> mutatingVerbs;
		{
			const size_t s = rpcCpp.find( "bool IsProposeSafeVerb( const std::string& method )" );
			const size_t open = ( s == std::string::npos ) ? std::string::npos : rpcCpp.find( '{', s );
			if( open != std::string::npos ) {
				int depth = 0; size_t end = open;
				for( size_t i = open; i < rpcCpp.size(); ++i ) {
					if( rpcCpp[i] == '{' ) { ++depth; }
					else if( rpcCpp[i] == '}' ) { if( --depth == 0 ) { end = i; break; } }
				}
				for( size_t i = open; i < end; ++i ) {
					if( rpcCpp[i] != '"' ) { continue; }
					const size_t q = rpcCpp.find( '"', i + 1 );
					if( q == std::string::npos ) { break; }
					mutatingVerbs.push_back( rpcCpp.substr( i + 1, q - i - 1 ) );
					i = q;
				}
			}
		}
		Check( mutatingVerbs.size() >= 3,
		       "edit-retry: parsed IsProposeSafeVerb's verb set (sanity: >=3; got "
		       + std::to_string( mutatingVerbs.size() ) + ")" );

		// Comment-stripped copies, for the assertions that must not be
		// satisfiable (or defeated) by prose: the numeric bound/backoff
		// comparison below, and the Windows never-block negative list.
		const std::string macChatCode = StripCommentsPreservingLayout( macChat );
		const std::string winChatCode = StripCommentsPreservingLayout( winChat );

		// (0) THE DISPATCH SITES -- see the P1-1 note in this section's
		//     header.  Everything else here guards machinery that a
		//     one-line edit at these two call sites can orphan wholesale.
		//     Both are asserted inside the extracted body of the
		//     dispatcher that owns them, so an occurrence in a comment or
		//     in some other function cannot satisfy them.
		const std::string macDriveTurn = bodyBetween( macChatCode,
			"private func driveTurn() async {", "private static func parseAskUserArgs" );
		Check( !macDriveTurn.empty()
		       && macDriveTurn.find( "let firstResponse = vb.agentHandleToolCall(line)" )
		          != std::string::npos
		       && macDriveTurn.find( "responseLine = await retryWhollyRefusedEditToolCall(" )
		          != std::string::npos,
		       "macOS driveTurn STILL ROUTES the ordinary tool dispatch through "
		       "retryWhollyRefusedEditToolCall -- replacing that await with `responseLine = "
		       "firstResponse` disconnects FIX 2 entirely while every other Check here stays green" );
		const std::string winProcessNext = bodyBetween( winChatCode,
			"void ChatPanel::processNextToolCall()", "void ChatPanel::startAsyncRenderToolCall" );
		WindowsInfo( !winProcessNext.empty()
		       && winProcessNext.find(
		              "isRetriableEditVerb(call.name) && editRefusalIsWhollyUnapplied(response)" )
		          != std::string::npos
		       // NB: matched WITHOUT the `/*attemptsSoFar=*/1` inline comment
		       // -- winChatCode has had every comment blanked out.
		       && winProcessNext.find( "scheduleEditToolCallRetry(call, line," )
		          != std::string::npos
		       && winProcessNext.find( "baselineHead);" ) != std::string::npos,
		       "Windows processNextToolCall STILL PARKS a wholly-refused edit into "
		       "scheduleEditToolCallRetry -- deleting that block disconnects FIX 2 entirely while "
		       "every other Check here stays green" );

		// (1) The retry gate itself, on BOTH platforms.  Bodies are
		//     extracted by symbol so a marker cannot be satisfied by an
		//     unrelated line elsewhere in the file.
		const std::string macGate = bodyBetween( macChat,
			"private static func editRefusalIsWhollyUnapplied",
			"private static func refusalHeadVersionKey" );
		Check( !macGate.empty()
		       // BATCH: `applied` is a COUNT and must be exactly zero, the
		       // element list must be non-empty, and EVERY element must be
		       // an unapplied retriable rejection.
		       && macGate.find( "appliedCount.intValue == 0" ) != std::string::npos
		       && macGate.find( "!results.isEmpty" ) != std::string::npos
		       && macGate.find( "elementApplied == false" ) != std::string::npos
		       && macGate.find( "elementRetriable" ) != std::string::npos
		       // EVERY element, not just the first: rewriting the loop to
		       // `results.first` would satisfy each marker above on its own.
		       // The trailing `{` is load-bearing -- without it the marker is
		       // a PREFIX of `for element in results.prefix(1) {` and the
		       // weakening passes (proved by red/green, round 2).
		       && macGate.find( "for element in results {" ) != std::string::npos
		       // status == "rejected", per element AND singular (round 2, C1):
		       // `applied` is CLEAN-APPLY-ONLY, so a "diagnosed" element
		       // reports applied:false with the head ALREADY moved.
		       && macGate.find( "elementStatus == \"rejected\"" ) != std::string::npos
		       && macGate.find( "status == \"rejected\"" ) != std::string::npos
		       // A JSON bool ALSO bridges to NSNumber -- the count position
		       // must reject one, matching Qt's isDouble().
		       && macGate.find( "CFGetTypeID(appliedCount) != CFBooleanGetTypeID()" )
		          != std::string::npos
		       // SINGULAR: applied==false AND retriable==true.
		       && macGate.find( "applied == false" ) != std::string::npos
		       && macGate.find( "let retriable = result[\"retriable\"] as? Bool, retriable" )
		          != std::string::npos,
		       "macOS edit-retry gate's body still CONTAINS every NOTHING-APPLIED condition (batch: "
		       "applied count == 0 AND EVERY element unapplied+retriable+rejected; singular: "
		       "applied==false AND retriable AND status==rejected) -- text presence only, not a "
		       "behavioural check that the gate refuses a partially-applied batch" );

		const std::string winGate = bodyBetween( winChat,
			"bool editRefusalIsWhollyUnapplied(const QString& responseLine)",
			"QString refusalHeadVersionKey(" );
		WindowsInfo( !winGate.empty()
		       && winGate.find( "result.value(\"applied\").isDouble()" ) != std::string::npos
		       && winGate.find( "result.value(\"applied\").toDouble() != 0.0" ) != std::string::npos
		       && winGate.find( "results.isEmpty()" ) != std::string::npos
		       && winGate.find( "e.value(\"applied\").toBool()" ) != std::string::npos
		       && winGate.find( "!e.value(\"retriable\").toBool()" ) != std::string::npos
		       // EVERY element, not just the first (see the macOS twin).
		       && winGate.find( "for (const QJsonValue& element : results)" ) != std::string::npos
		       // status == "rejected", per element AND singular (round 2, C1).
		       && winGate.find( "e.value(\"status\").toString() != QStringLiteral(\"rejected\")" )
		          != std::string::npos
		       && winGate.find( "result.value(\"status\").toString() != QStringLiteral(\"rejected\")" )
		          != std::string::npos
		       && winGate.find( "!result.value(\"applied\").isBool() || result.value(\"applied\").toBool()" )
		          != std::string::npos
		       && winGate.find( "!result.value(\"retriable\").toBool()" ) != std::string::npos,
		       "Windows edit-retry gate's body still CONTAINS every NOTHING-APPLIED condition (batch: "
		       "applied count == 0 AND EVERY element unapplied+retriable+rejected; singular: "
		       "applied==false AND retriable AND status==rejected) -- text presence only, not a "
		       "behavioural check that the gate refuses a partially-applied batch" );

		// (2) The gate is BATCH-FIRST on both platforms.  This is DEFENCE IN
		//     DEPTH, not load-bearing, and the Check says so on purpose: a
		//     batch envelope carries no TOP-LEVEL `retriable` (AgentRpc.cpp
		//     emits only {applied,total,results}), so the singular arm would
		//     reject it on the missing key whichever order they ran in, and a
		//     PARTIALLY applied batch has applied >= 1, which reads as `true`,
		//     not `false`.  What is real is the bridging hazard the ordering
		//     means nobody has to reason about: a JSON number reads as a bool
		//     on both toolchains (NSNumber bridging / QJsonValue::toBool).
		Check( macGate.find( "result[\"results\"] as? [[String: Any]]" )
		         < macGate.find( "let applied = result[\"applied\"] as? Bool" ),
		       "macOS edit-retry gate tests the BATCH shape BEFORE the singular shape "
		       "(defence in depth against a JSON number reading as a bool)" );
		WindowsInfo( winGate.find( "result.value(\"results\").isArray()" )
		               < winGate.find( "!result.value(\"applied\").isBool()" ),
		       "Windows edit-retry gate tests the BATCH shape BEFORE the singular shape" );

		// (3) The retry is BOUNDED and YIELDS between attempts -- never a
		//     blocking wait on the thread that owns the editor transaction
		//     we are waiting on (that would deadlock the gesture).
		//     End-anchors are SYMBOLS, never prose: a doc sentence in an
		//     unrelated function is not a stable boundary -- rewording it
		//     silently empties the extracted body and every marker below
		//     goes vacuously green.
		const std::string macRetry = bodyBetween( macChat,
			"private func retryWhollyRefusedEditToolCall",
			"private func executeRenderToolCallAsync" );
		Check( !macRetry.empty()
		       && macRetry.find( "attempts < Self.editRetryMaxAttempts" ) != std::string::npos
		       && macRetry.find( "await Task.sleep" ) != std::string::npos
		       // Post-await re-verification: Stop / cancelled Task / scene
		       // close / production render starting.
		       && macRetry.find( "Task.isCancelled || stopRequested" ) != std::string::npos
		       // IDENTITY, not mere existence (756e0312 weak-ify): a scene
		       // switch mid-backoff detaches `viewportBridge` and binds a
		       // fresh instance, so a bare non-nil check would keep
		       // re-issuing the edit against the shut-down bridge the retry
		       // was opened for.  `=== vb` subsumes non-nil (vb is a
		       // non-optional parameter), so this is STRICTLY stronger than
		       // the existence guard it replaced, not a weakening.
		       && macRetry.find( "guard viewportBridge === vb" ) != std::string::npos
		       && macRetry.find( "guard sceneEditable()" ) != std::string::npos
		       // HEAD-VERSION GUARD (round 2, C2): a re-issue is admitted only
		       // while the refusal keeps reporting the head attempt 1 saw.
		       && macRetry.find( "let baselineHead = Self.refusalHeadVersionKey(firstResponse)" )
		          != std::string::npos
		       && macRetry.find( "Self.refusalHeadVersionKey(responseLine) == baselineHead" )
		          != std::string::npos
		       // The stamp fires ONLY on a real retry -- otherwise every
		       // single-attempt edit result would be re-serialized and
		       // annotated for nothing.
		       && macRetry.find( "guard attempts > 1 else { return responseLine }" )
		          != std::string::npos,
		       "macOS edit retry is bounded, yields the MainActor between attempts, re-verifies "
		       "Stop/scene-close/production-render at every suspension point, abandons on a MOVED head, "
		       "and stamps the result only when a retry actually happened" );

		const std::string winRetry = bodyBetween( winChat,
			"void ChatPanel::scheduleEditToolCallRetry",
			"void ChatPanel::deliverEditToolCallResult" );
		// Negatives are evaluated on the COMMENT-STRIPPED body: the prose
		// around this function legitimately talks about sleeping and event
		// loops, and a negative assertion that a comment can trip (or that a
		// reworded comment can silently satisfy) guards nothing.
		const std::string winRetryCode = StripCommentsPreservingLayout( winRetry );
		WindowsInfo( !winRetry.empty()
		       && winRetry.find( "QTimer::singleShot" ) != std::string::npos
		       && winRetry.find( "attempts < kEditRetryMaxAttempts" ) != std::string::npos
		       && winRetry.find( "m_editRetryToken != token" ) != std::string::npos
		       && winRetry.find( "m_stopRequested || !m_sceneEditable || !m_bridge" )
		          != std::string::npos
		       // HEAD-VERSION GUARD (round 2, C2) -- the Qt half of the same
		       // rule; the baseline itself is captured at the dispatch site
		       // pinned in (0) above.
		       && winRetry.find( "refusalHeadVersionKey(response) == baselineHead" )
		          != std::string::npos
		       // A blocking wait here would guarantee the gesture can never
		       // complete -- the retry MUST return to the event loop.  The
		       // list is every blocking idiom reachable from a Qt GUI slot,
		       // not just the two the first draft happened to name.
		       && winRetryCode.find( "QThread::" ) == std::string::npos
		       && winRetryCode.find( "processEvents" ) == std::string::npos
		       && winRetryCode.find( "std::this_thread::sleep_for" ) == std::string::npos
		       && winRetryCode.find( "QEventLoop" ) == std::string::npos
		       && winRetryCode.find( "::Sleep(" ) == std::string::npos
		       && winRetryCode.find( "QCoreApplication::exec" ) == std::string::npos
		       && winRetryCode.find( "QApplication::exec" ) == std::string::npos,
		       "Windows edit retry is bounded, returns to the Qt event loop between attempts (never a "
		       "blocking sleep/nested event loop on the thread that owns the editor transaction), "
		       "re-verifies Stop/scene-close/production-render at every tick, and abandons on a MOVED head" );

		// (3b) The driver stamp fires ONLY when a retry actually happened, on
		//      BOTH platforms -- the macOS half is pinned in macRetry above,
		//      the Windows half lives in deliverEditToolCallResult.
		const std::string winDeliver = bodyBetween( winChat,
			"void ChatPanel::deliverEditToolCallResult", "void ChatPanel::cancelActiveTurn" );
		WindowsInfo( !winDeliver.empty()
		       && winDeliver.find( "(attempts > 1)" ) != std::string::npos
		       && winDeliver.find( "stampDriverRetry(" ) != std::string::npos,
		       "Windows edit-retry result is stamped only when attempts > 1 (the single-attempt path "
		       "stays byte-for-byte unchanged)" );

		// (3c) The two drivers agree on the ATTEMPT BOUND and the BACKOFF
		//      TABLE, derived from each driver's own declaration.  Without
		//      this, dropping Swift to 3 attempts (or re-tuning one backoff
		//      table) while Qt stays at 5 is a silent cross-platform
		//      behaviour split that every other Check here tolerates.
		auto numbersAfterAssignment = []( const std::string& src, const char* marker ) -> std::string {
			const size_t b = src.find( marker );
			if( b == std::string::npos ) return std::string();
			const size_t eq = src.find( '=', b );
			if( eq == std::string::npos ) return std::string();
			std::string out;
			bool inNumber = false;
			for( size_t i = eq + 1; i < src.size(); ++i ) {
				const char c = src[i];
				if( c == '\n' || c == ';' ) break;
				if( isdigit( (unsigned char)c ) ) { out += c; inNumber = true; }
				else if( inNumber ) { out += ','; inNumber = false; }
			}
			while( !out.empty() && out[out.size() - 1] == ',' ) out.erase( out.size() - 1 );
			return out;
		};
		const std::string macAttempts = numbersAfterAssignment(
			macChatCode, "private static let editRetryMaxAttempts" );
		const std::string winAttempts = numbersAfterAssignment(
			winChatCode, "const int kEditRetryMaxAttempts" );
		const std::string macBackoff = numbersAfterAssignment(
			macChatCode, "private static let editRetryBackoffMs" );
		const std::string winBackoff = numbersAfterAssignment(
			winChatCode, "const int kEditRetryBackoffMs" );
		Check( !macAttempts.empty(),
		       "macOS driver declares an edit-retry ATTEMPT BOUND" );
		WindowsInfo( !macAttempts.empty() && macAttempts == winAttempts,
		       "edit-retry ATTEMPT BOUND matches across the two drivers (macOS \"" + macAttempts
		       + "\" vs Windows \"" + winAttempts + "\")" );
		Check( !macBackoff.empty(),
		       "macOS driver declares an edit-retry BACKOFF TABLE" );
		WindowsInfo( !macBackoff.empty() && macBackoff == winBackoff,
		       "edit-retry BACKOFF TABLE matches across the two drivers (macOS \"" + macBackoff
		       + "\" vs Windows \"" + winBackoff + "\")" );

		// (4) The parked retry is answered when the turn is torn down.  Its
		//     call was already popped from m_pendingToolCalls, so the drain
		//     cannot see it -- cancelActiveTurn must, or the loop replays an
		//     unanswered tool call forever.
		//     (End-anchor is the NEXT SYMBOL, not a comment banner -- see the
		//     note in (3).)
		const std::string winCancelTurn = bodyBetween( winChat,
			"void ChatPanel::cancelActiveTurn", "void ChatPanel::refreshProposals()" );
		const std::string winRequestStop = bodyBetween( winChat,
			"void ChatPanel::requestStop()", "void ChatPanel::resetConversation()" );
		WindowsInfo( !winCancelTurn.empty()
		       && winCancelTurn.find( "++m_editRetryToken;" ) != std::string::npos
		       && winCancelTurn.find( "if (m_editRetryPending)" ) != std::string::npos
		       && winCancelTurn.find( "m_loop->AddToolResult(m_editRetryCall" ) != std::string::npos
		       && !winRequestStop.empty()
		       && winRequestStop.find( "m_editRetryPending" ) != std::string::npos
		       && winRequestStop.find( "cancelActiveTurn" ) != std::string::npos
		       && winChatHeader.find( "void scheduleEditToolCallRetry(" ) != std::string::npos,
		       "Windows cancelActiveTurn abandons a parked edit retry and answers its call (it is "
		       "already popped from m_pendingToolCalls, so the drain cannot), and requestStop routes "
		       "a parked retry through it" );

		// (5) Both drivers gate on the SAME verb set IsProposeSafeVerb
		//     defines -- the only verbs whose results carry applied+retriable.
		std::vector<std::string> macMissing, winMissing;
		// Comments stripped INSIDE the extracted body only: the bodyBetween
		// markers are code symbols, but the body itself is commented, and a
		// quoted word in one of those comments would be counted as a verb.
		const std::string macVerbSet = StripCommentsPreservingLayout( bodyBetween( macChat,
			"private static let retriableEditVerbs", "private static let editRetryMaxAttempts" ) );
		const std::string winVerbSet = StripCommentsPreservingLayout( bodyBetween( winChat,
			"bool isRetriableEditVerb(const std::string& name)", "int editRetryBackoffMs(" ) );
		for( const std::string& v : mutatingVerbs ) {
			if( macVerbSet.find( "\"" + v + "\"" ) == std::string::npos ) macMissing.push_back( v );
			if( winVerbSet.find( "\"" + v + "\"" ) == std::string::npos ) winMissing.push_back( v );
		}
		// Count-equality too, so an EXTRA (non-mutating) verb cannot be
		// smuggled into either driver's set.
		auto quotedCount = []( const std::string& body ) {
			size_t n = 0;
			for( size_t p = body.find( '"' ); p != std::string::npos; ) {
				const size_t q = body.find( '"', p + 1 );
				if( q == std::string::npos ) break;
				++n;
				p = body.find( '"', q + 1 );
			}
			return n;
		};
		Check( !macVerbSet.empty() && macMissing.empty()
		       && quotedCount( macVerbSet ) == mutatingVerbs.size(),
		       "macOS edit-retry verb set is exactly IsProposeSafeVerb's set" );
		WindowsInfo( !winVerbSet.empty() && winMissing.empty()
		       && quotedCount( winVerbSet ) == mutatingVerbs.size(),
		       "Windows edit-retry verb set is exactly IsProposeSafeVerb's set" );

		// (6) The truth table itself, executed -- on the transliterated copy
		//     described above the pins.  Scope caveat there, not repeated.
		EditRefusalGateBehaviour();
	}

	// ---- Context-compaction budget wiring parity (FIX 3) ----
	// AgentChatLoop::CompactTranscript is fully implemented but INERT until a
	// host calls SetContextBudget -- and for the whole life of the feature
	// NEITHER GUI did, so span compaction never once ran in production.  The
	// C++ side of that is unit-tested (AgentChatLoopTest T36), but "is it
	// plugged in" is a source-wiring fact in two files no portable test can
	// reach (an ObjC++ bridge and a Qt panel), which is exactly what this
	// file exists for.  Unplugging either call must turn the suite red --
	// otherwise the fix could silently regress to the state it was fixing.
	//
	// Both drivers must pass the SHARED constants rather than literals, so
	// the two cannot drift apart or from the header's documented rationale.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		const std::string macBridge = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "Bridge" / "RISEAgentChatBridge.mm" );
		const std::string winChat = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.cpp" );
		const std::string loopHeader = slurp( repoRoot / "src" / "Library" / "Agent"
			/ "AgentChatLoop.h" );
		Check( !macBridge.empty() && !loopHeader.empty(),
		       "context-budget wiring: read the macOS chat driver and AgentChatLoop.h" );
		WindowsInfo( !winChat.empty(),
		       "context-budget wiring: read the Windows chat driver" );

		// The constants must EXIST in the header the drivers cite.  This is
		// NOT what stops a bare-literal driver -- the two driver checks below
		// already require the constant IDENTIFIERS by name, so a driver
		// passing literals fails those.  What this one catches is the
		// constants being RENAMED or DELETED from the header while the
		// drivers still name them (which would fail to compile) or while a
		// careless edit updates all three together (which would silently
		// drop the shared source of truth).
		// Comment-stripped like every other check in this block: without it,
		// deleting the constants while a doc comment still spelled them out
		// in full would leave this green.
		const std::string loopHeaderCode = StripCommentsPreservingLayout( loopHeader );
		Check( loopHeaderCode.find( "kDefaultContextBudgetHighTokens" ) != std::string::npos
		       && loopHeaderCode.find( "kDefaultContextBudgetLowTokens" ) != std::string::npos,
		       "context-budget wiring: AgentChatLoop.h declares the shared default budget" );

		// StripCommentsPreservingLayout so a COMMENT mentioning the call (the
		// cross-reference each driver carries to its twin) cannot stand in
		// for the call itself.
		const std::string macCode = StripCommentsPreservingLayout( macBridge );
		const std::string winCode = StripCommentsPreservingLayout( winChat );
		Check( macCode.find( "SetContextBudget" ) != std::string::npos
		       && macCode.find( "kDefaultContextBudgetHighTokens" ) != std::string::npos
		       && macCode.find( "kDefaultContextBudgetLowTokens" ) != std::string::npos,
		       "macOS chat bridge installs the shared context budget (span compaction is LIVE)" );
		WindowsInfo( winCode.find( "SetContextBudget" ) != std::string::npos
		       && winCode.find( "kDefaultContextBudgetHighTokens" ) != std::string::npos
		       && winCode.find( "kDefaultContextBudgetLowTokens" ) != std::string::npos,
		       "Windows chat panel installs the shared context budget (span compaction is LIVE)" );

		// ...AND BOTH drivers must TELL the user when compaction drops turns
		// from the model's memory.  The two have OPPOSITE symptoms, and both
		// are dishonest without a notice:
		//   * Windows renders straight out of the loop's transcript
		//     (m_loop->TranscriptAt), so the rows visibly VANISH -- which
		//     reads as data loss.
		//   * macOS keeps its own append-only display array, so nothing
		//     changes on screen -- the panel keeps showing turns the model
		//     can no longer see, and the resulting amnesia is
		//     indistinguishable from a model defect.  That is arguably the
		//     WORSE case, and an earlier revision of this guard wrongly
		//     concluded the mirror made a notice unnecessary.
		// Asserted on comment-stripped source, so a comment mentioning the
		// counter cannot stand in for reading it.
		WindowsInfo( winCode.find( "CompactedEntryCount" ) != std::string::npos,
		       "Windows chat panel surfaces CompactedEntryCount() (compaction is not a "
		       "silent history wipe -- it renders the loop transcript directly)" );
		// COMMENT-STRIPPED, like the two driver checks above -- Swift's `//`
		// and `/* */` are the same shapes StripCommentsPreservingLayout
		// handles, and string literals are preserved.  Without this a
		// COMMENT mentioning compactedEntryCount satisfies the notice check
		// while the call is unplugged; red-proved by removing the call and
		// watching this stay green until the strip was added.
		const std::string macVmRaw = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ChatViewModel.swift" );
		Check( !macVmRaw.empty(),
		       "context-budget wiring: read the macOS ChatViewModel" );
		const std::string macVm = StripCommentsPreservingLayout( macVmRaw );
		// NOTE the earlier form of this Check OR-ed against
		// macBridge.find("transcript"), which is unconditionally true (the
		// bridge declares transcript ACCESSORS) -- so it short-circuited and
		// never read the Swift file at all.  Assert the two facts directly.
		Check( macVm.find( "private(set) var transcript: [Entry]" ) != std::string::npos,
		       "macOS driver keeps its own append-only display transcript (which is WHY "
		       "a dropped wire span is invisible there, and why it needs a notice)" );
		Check( macVm.find( "compactedEntryCount" ) != std::string::npos,
		       "macOS chat driver surfaces compactedEntryCount (its display keeps showing "
		       "turns the model can no longer see -- silence there is the worse lie)" );
		// MENTIONING the counter is not USING it.  The previous form of this
		// check passed with the notice's own condition rewritten to
		// `if false && droppedNow > lastReportedCompactedEntryCount` -- the
		// identifier is still there, the notice is dead.  Pin the CONDITION
		// itself: the delta comparison must be the whole guard.  (This is a
		// source-shape guard, not an execution test -- the Swift driver
		// cannot be exercised from the C++ suite; the same limitation every
		// check in this block lives with.)
		// Pin the WHOLE statement, brace included, so neither operand order
		// of a short-circuit survives: `if false && droppedNow > ...` fails
		// the prefix, and `if droppedNow > ... && false {` fails the brace.
		Check( macVm.find( "if droppedNow > lastReportedCompactedEntryCount {" ) != std::string::npos,
		       "macOS compaction notice is guarded by the DELTA comparison and NOTHING "
		       "else -- no `&& false` / feature flag on either side of it" );
		// ...and the guarded body must actually APPEND the notice.  Without
		// this, deleting the transcript.append while keeping the condition and
		// the wording leaves every other check green and the notice dead.
		// Anchored as a contiguous span so the append cannot merely exist
		// elsewhere in the file.
		{
			const std::string::size_type cond =
				macVm.find( "if droppedNow > lastReportedCompactedEntryCount {" );
			const std::string::size_type appended = ( cond == std::string::npos )
				? std::string::npos
				: macVm.find( "transcript.append(Entry(", cond );
			const std::string::size_type worded = ( cond == std::string::npos )
				? std::string::npos
				: macVm.find( "earlier transcript row(s)", cond );
			Check( appended != std::string::npos && worded != std::string::npos &&
			       appended < worded && ( worded - cond ) < 1200,
			       "the macOS compaction notice is APPENDED to the transcript inside that "
			       "guard (condition -> transcript.append -> the row(s) wording, contiguous)" );
		}
		// ...and it must report the right UNIT.  CompactedEntryCount counts
		// erased transcript ENTRIES; one compacted span is a user message
		// plus every round it provoked, so calling them "turns" overstates
		// the loss.  Windows already says "transcript row(s)"; both must.
		Check( macVm.find( "earlier transcript row(s)" ) != std::string::npos &&
		       macVm.find( "earlier turn(s)" ) == std::string::npos,
		       "macOS compaction notice reports ENTRIES (\"transcript row(s)\"), matching "
		       "what CompactedEntryCount counts and what Windows says" );
		WindowsInfo( winCode.find( "earlier transcript row(s)" ) != std::string::npos,
		       "Windows compaction notice reports the same unit" );

		// Role::DriverNote: its only producer today is the malformed-tool-call
		// corrective (AgentChatLoop::BuildRequest).  History (E4, 2026-08): the
		// message it originally existed for -- the blind-edit NUDGE -- was replaced by
		// the SEQUENCING GATE (a tool-call REFUSAL, delivered as an
		// ordinary ToolResults entry every driver already renders through
		// its normal tool-result path; see AgentChatLoop.h's SEQUENCING
		// GATE block).  Windows renders the wire transcript directly and
		// its Role switch is exhaustive with no `default` (a compile-time
		// -Wswitch guard against a silently-unhandled future enumerator --
		// see ChatPanel.cpp's comment on that switch), so it MUST still
		// carry a `case Role::DriverNote:` arm (it has one producer, the
		// malformed-tool-call corrective); check that it still does, so a future removal of the
		// case (leaving the enumerator behind, or vice versa) is caught
		// here rather than at the next Windows build.  macOS renders its
		// OWN display list rather than the wire transcript and had a
		// polling mirror (driverNoteCount/lastDriverNoteText) for exactly
		// this note -- retired alongside the nudge, since a SEQUENCING
		// GATE refusal needs no such mirror (it is a tool result, and the
		// per-call tool-result row is already generic) -- so there is
		// nothing left to check on the macOS side.
		WindowsInfo( winCode.find( "Role::DriverNote" ) != std::string::npos,
		       "Windows chat panel still handles Role::DriverNote (an exhaustive switch over "
		       "a still-live enumerator, even with zero producers today)" );
	}

	// ---- read_viewport reason-code surface registry (fix rounds 17, 20) --
	// AgentSession.h's read_viewport authority block carries a hand-written
	// "every surface that enumerates the reason codes" list, and used to
	// carry hand-written counts of it ("EIGHT files, TEN places").  Both the
	// list and the counts went stale -- the counts twice.  The counts are now
	// deleted (a list is its own count) and the LIST is checked here, THREE
	// WAYS:
	//   * every registered surface must still enumerate every reason value
	//     (catches a surface falling behind when a reason is added),
	//   * every ENUMERATION PASSAGE inside a registered surface must be
	//     complete, not just the file as a whole (round 20: scrubbing a
	//     reason out of two of observe-modes.md's four registered passages
	//     left the file-granular check GREEN, because the token survived
	//     elsewhere in the same file -- and miscounting those very passages
	//     is what started this family), and
	//   * no unregistered file may enumerate them all (catches a NEW surface
	//     being created without registration -- the failure the block exists
	//     to prevent, and the half a human reviewer never catches).
	// Ground truth is AgentSession.cpp's `outReason = "..."` assignments --
	// the code that actually produces the wire values, read with COMMENTS
	// STRIPPED (round 20: a commented-out assignment used to be parsed as a
	// live value, and every surface was then told to add a dead reason).
	// This test names no reason value of its own, so it cannot itself go
	// stale.
	//
	// SCAN SCOPE, stated exactly (round 20; round 17 scanned only
	// {src,skills,docs,tests,build} and the authority block nonetheless
	// claimed unregistered surfaces were caught "by construction" -- probe
	// files at the repo root, under scenes/, and as docs/*.txt or *.json all
	// enumerated every reason and left the suite green).  The walk now starts
	// at the REPO ROOT and covers every file with a text extension in
	// kTextExts, pruning only build outputs and vendored/binary trees
	// (.git, extlib, bin, rendered, agent worktrees, _out, DerivedData,
	// node_modules, and nested `build` dirs -- the top-level build/ tree,
	// which holds the .swift/.mm GUI surfaces, is SCANNED).  Residual, and
	// it is the honest one: a file with an extension outside kTextExts, or
	// inside a pruned tree, is invisible.  Widen kTextExts rather than
	// restate the claim if a new surface kind appears.
	//
	// The registry-path extractor uses THE SAME kTextExts and no root
	// prefix list, so anything the scanner can FIND can also be REGISTERED
	// (round 20: `build/...` surfaces were detected as unregistered but
	// could not be registered -- the extractor's roots were
	// {src,skills,docs,tests}, so the printed remedy prescribed an action
	// that left the suite red with no hint why).
	{
		// ABSOLUTE, because the walk starts AT the repo root: testsDir is
		// relative ("tests"), whose parent_path() is the empty path, and a
		// recursive_directory_iterator over "" yields nothing -- which would
		// make the unregistered-surface half silently vacuous.
		const fs::path repoRoot = fs::weakly_canonical( fs::absolute( testsDir ) ).parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		// ONE list, used by both the scanner and the registry-path extractor.
		static const char* kTextExts[] = {
			".cpp", ".h", ".hpp", ".c", ".mm", ".m", ".swift", ".cs", ".java", ".kt",
			".md", ".txt", ".json", ".py", ".sh", ".ps1", ".yml", ".yaml", ".RISEscene",
		};
		auto isTextExt = []( const std::string& ext ) {
			for( const char* e : kTextExts ) { if( ext == e ) { return true; } }
			return false;
		};

		const fs::path definer = repoRoot / "src" / "Library" / "Agent" / "AgentSession.cpp";
		const std::string definerSrc = StripCommentsPreservingLayout( slurp( definer ) );

		std::vector<std::string> reasons;
		{
			const std::string key = "outReason = \"";
			for( size_t p = definerSrc.find( key ); p != std::string::npos;
			     p = definerSrc.find( key, p + 1 ) ) {
				const size_t b = p + key.size();
				const size_t e = definerSrc.find( '"', b );
				if( e == std::string::npos ) { break; }
				reasons.push_back( definerSrc.substr( b, e - b ) );
			}
			std::sort( reasons.begin(), reasons.end() );
			reasons.erase( std::unique( reasons.begin(), reasons.end() ), reasons.end() );
		}
		Check( reasons.size() >= 3,
		       "reason-registry: parsed AgentSession.cpp's read_viewport reason values "
		       "(sanity: >=3; got " + std::to_string( reasons.size() ) + ")" );

		// WHOLE-TOKEN containment.  Not `"<name>"`: the model-facing surfaces
		// spell the values inside C++ string literals, where the closing
		// delimiter is an ESCAPED quote (`..._progress\"`), and the markdown
		// ones use backticks or bare prose.  Requiring a non-identifier
		// character on both sides matches all of those while still refusing a
		// longer identifier that merely CONTAINS a reason name.
		auto containsToken = []( const std::string& body, const std::string& tok ) {
			for( size_t p = body.find( tok ); p != std::string::npos; p = body.find( tok, p + 1 ) ) {
				const char before = ( p == 0 ) ? ' ' : body[p - 1];
				const size_t after = p + tok.size();
				const char nxt = ( after >= body.size() ) ? ' ' : body[after];
				auto ident = []( char ch ) {
					return isalnum( (unsigned char)ch ) || ch == '_';
				};
				if( !ident( before ) && !ident( nxt ) ) { return true; }
			}
			return false;
		};

		// The registry: repo-relative paths inside the delimited block.
		// `readerFacing` drops the block's own TESTS group -- the block says
		// in so many words that those "pin the wire values ...; they are not
		// themselves an enumeration a reader acts on", and a test file walks
		// the values one ARM at a time rather than restating the set.
		std::vector<std::string> registry, readerFacing;
		{
			const std::string sessionH = slurp( repoRoot / "src" / "Library" / "Agent" / "AgentSession.h" );
			const size_t b = sessionH.find( "[read_viewport-reason-surfaces]" );
			const size_t e = sessionH.find( "[/read_viewport-reason-surfaces]" );
			Check( b != std::string::npos && e != std::string::npos && b < e,
			       "reason-registry: AgentSession.h carries the delimited "
			       "[read_viewport-reason-surfaces] block (do not remove the markers -- "
			       "they are what makes the surface list checkable)" );
			if( b != std::string::npos && e != std::string::npos && b < e ) {
				// NO ROOT PREFIX LIST (round 20).  Any path-shaped token whose
				// extension is one the scanner can find is a registry entry, so
				// the two halves cannot disagree about what is registerable.
				// A repo-root file (AGENTS.md) qualifies; a bare filename
				// mentioned in the surrounding prose does not.
				const std::string block = sessionH.substr( b, e - b );
				const size_t testsHeading = block.find( "TESTS (" );
				size_t p = 0;
				while( p < block.size() ) {
					if( !( isalnum( (unsigned char)block[p] ) || block[p] == '_'
					       || block[p] == '.' || block[p] == '/' ) ) { ++p; continue; }
					const size_t at = p;
					size_t q = p;
					while( q < block.size()
					       && ( isalnum( (unsigned char)block[q] ) || block[q] == '/'
					            || block[q] == '.' || block[q] == '_' || block[q] == '-' ) ) { ++q; }
					std::string path = block.substr( p, q - p );
					p = q;
					while( !path.empty() && path.back() == '.' ) { path.pop_back(); }
					const size_t dot = path.rfind( '.' );
					if( dot == std::string::npos ) { continue; }
					if( !isTextExt( path.substr( dot ) ) ) { continue; }
					if( path.find( '/' ) == std::string::npos
					    && !fs::exists( repoRoot / path ) ) { continue; }   // bare prose filename
					registry.push_back( path );
					if( testsHeading == std::string::npos || at < testsHeading ) {
						readerFacing.push_back( path );
					}
				}
				std::sort( registry.begin(), registry.end() );
				registry.erase( std::unique( registry.begin(), registry.end() ), registry.end() );
				std::sort( readerFacing.begin(), readerFacing.end() );
				readerFacing.erase( std::unique( readerFacing.begin(), readerFacing.end() ),
				                    readerFacing.end() );
			}
		}
		Check( registry.size() >= 3 && readerFacing.size() >= 3
		       && readerFacing.size() < registry.size(),
		       "reason-registry: extracted the registered surface paths (sanity: >=3, with the "
		       "block's TESTS group split off; got " + std::to_string( registry.size() )
		       + " total / " + std::to_string( readerFacing.size() ) + " reader-facing)" );

		// Which files actually enumerate EVERY reason value?  Whole-repo walk
		// (see SCAN SCOPE above) so a surface cannot dodge registration by
		// living somewhere the round-17 root list happened not to name.
		std::vector<std::string> enumerating;
		size_t filesScanned = 0;
		{
			std::error_code ec;
			fs::recursive_directory_iterator it( repoRoot, ec ), end;
			for( ; it != end; it.increment( ec ) ) {
				if( ec ) { break; }
				if( it->is_directory() ) {
					const std::string d = it->path().filename().string();
					const std::string rel = fs::relative( it->path(), repoRoot ).generic_string();
					// Build outputs, vendored sources, binaries, and the agent
					// worktree pool -- none of which is a maintained surface.
					// Note `build` is pruned only when NESTED: the top-level
					// build/ tree holds the GUI's .swift/.mm surfaces.
					if( d == ".git" || d == "_out" || d == "DerivedData" || d == "node_modules"
					    || d == "worktrees" || d == "vcpkg_installed" || d == ".vs" || d == "x64"
					    || rel == "extlib" || rel == "bin" || rel == "dbin" || rel == "rendered"
					    || ( d == "build" && rel != "build" ) ) { it.disable_recursion_pending(); }
					continue;
				}
				if( !it->is_regular_file() ) { continue; }
				if( !isTextExt( it->path().extension().string() ) ) { continue; }
				++filesScanned;
				const std::string body = slurp( it->path() );
				bool all = true;
				for( const std::string& r : reasons ) {
					if( !containsToken( body, r ) ) { all = false; break; }
				}
				if( !all ) { continue; }
				enumerating.push_back( fs::relative( it->path(), repoRoot ).generic_string() );
			}
			std::sort( enumerating.begin(), enumerating.end() );
		}
		Check( !enumerating.empty(), "reason-registry: found the enumerating surfaces to check" );
		// A collapsed walk (a bad prune, a moved repo root) would silently
		// make the unregistered-surface half vacuous.
		Check( filesScanned > 1000,
		       "reason-registry: the repo-wide scan is LIVE (text files scanned: "
		       + std::to_string( filesScanned ) + ")" );

		// (i) every registered surface still enumerates every reason.
		std::vector<std::string> missing;
		for( const std::string& r : registry ) {
			if( !fs::exists( repoRoot / r ) ) { missing.push_back( r + " (registered path does not exist)" ); continue; }
			if( !std::binary_search( enumerating.begin(), enumerating.end(), r ) ) {
				const std::string body = slurp( repoRoot / r );
				std::string absent;
				for( const std::string& v : reasons ) {
					if( !containsToken( body, v ) ) {
						if( !absent.empty() ) absent += ", ";
						absent += v;
					}
				}
				missing.push_back( r + " (missing: " + absent + ")" );
			}
		}
		for( const std::string& m : missing ) {
			std::cout << "  READ_VIEWPORT REASON SURFACE INCOMPLETE: " << m << std::endl;
		}
		if( !missing.empty() ) {
			std::cout << "  A surface registered in AgentSession.h's "
			          << "[read_viewport-reason-surfaces] block must enumerate EVERY reason "
			          << "value AgentSession.cpp can emit.  Add the missing value(s) there "
			          << "(model-facing surfaces must also state retriability and the action)."
			          << std::endl;
		}
		Check( missing.empty(),
		       "every registered read_viewport reason surface enumerates all reason values" );

		// (i-b) PASSAGE granularity, not just file granularity (round 20).
		// A registered file typically restates the set in SEVERAL passages
		// (observe-modes.md registers four); the file-level check above is
		// satisfied by any ONE of them, so a reason scrubbed from the other
		// three stayed green.
		//
		// A "passage" is a BLANK-LINE-DELIMITED block -- the natural unit in
		// both of the shapes these surfaces use: a markdown table or paragraph,
		// and a run of `//!` doc lines (which never contains a truly blank
		// source line, so one doc block is one passage).  Proximity clustering
		// was tried first and is NOT sufficient: observe-modes.md's
		// "Hard warnings" table and the prose paragraph under it sit ~600
		// characters apart, so any workable character window merged the two
		// registered passages into one and re-hid exactly the defect this
		// check exists for.
		//
		// A block counts as an ENUMERATION (rather than an incidental mention
		// or a deliberate subset) only when it already names ALL BUT ONE of the
		// values -- deliberately conservative, because several surfaces
		// legitimately name the four same-gate reasons as a subset.  Such a
		// block must then be COMPLETE.
		{
			auto ident = []( char ch ) { return isalnum( (unsigned char)ch ) || ch == '_'; };
			std::vector<std::string> partial;
			for( const std::string& r : readerFacing ) {
				if( !fs::exists( repoRoot / r ) ) { continue; }
				const std::string body = slurp( repoRoot / r );
				// Per-offset block index: bumped by every blank (or whitespace-
				// only) line.
				std::vector<size_t> blockAt( body.size() + 1, 0 );
				{
					size_t blk = 0, pos = 0;
					while( pos <= body.size() ) {
						const size_t nl = body.find( '\n', pos );
						const size_t stop = ( nl == std::string::npos ) ? body.size() : nl;
						bool blank = true;
						for( size_t k = pos; k < stop; ++k ) {
							if( !isspace( (unsigned char)body[k] ) ) { blank = false; break; }
						}
						if( blank ) { ++blk; }
						for( size_t k = pos; k <= stop && k < blockAt.size(); ++k ) { blockAt[k] = blk; }
						if( nl == std::string::npos ) { break; }
						pos = nl + 1;
					}
				}
				std::vector<std::pair<size_t,size_t>> hits;   // (offset, reason index)
				for( size_t k = 0; k < reasons.size(); ++k ) {
					const std::string& tok = reasons[k];
					for( size_t p = body.find( tok ); p != std::string::npos; p = body.find( tok, p + 1 ) ) {
						const char before = ( p == 0 ) ? ' ' : body[p - 1];
						const size_t after = p + tok.size();
						const char nxt = ( after >= body.size() ) ? ' ' : body[after];
						if( !ident( before ) && !ident( nxt ) ) { hits.push_back( std::make_pair( p, k ) ); }
					}
				}
				std::sort( hits.begin(), hits.end() );
				size_t i = 0;
				while( i < hits.size() ) {
					size_t j = i;
					while( j + 1 < hits.size()
					       && blockAt[hits[j + 1].first] == blockAt[hits[i].first] ) { ++j; }
					std::vector<bool> seen( reasons.size(), false );
					for( size_t k = i; k <= j; ++k ) { seen[hits[k].second] = true; }
					size_t distinct = 0;
					for( bool s : seen ) { if( s ) { ++distinct; } }
					if( distinct + 1 == reasons.size() ) {
						std::string absent;
						for( size_t k = 0; k < reasons.size(); ++k ) {
							if( !seen[k] ) { absent = reasons[k]; }
						}
						const size_t line =
							1 + (size_t)std::count( body.begin(), body.begin() + (long)hits[i].first, '\n' );
						partial.push_back( r + ":" + std::to_string( line )
						                   + " (this passage names " + std::to_string( distinct )
						                   + " of " + std::to_string( reasons.size() )
						                   + " reasons; missing: " + absent + ")" );
					}
					i = j + 1;
				}
			}
			for( const std::string& p : partial ) {
				std::cout << "  READ_VIEWPORT REASON PASSAGE INCOMPLETE: " << p << std::endl;
			}
			if( !partial.empty() ) {
				std::cout << "  A registered surface restates the reason set in more than one "
				          << "passage, and EVERY passage that is enumerating the set has to be "
				          << "complete -- a model reads whichever one it lands on.  Add the "
				          << "missing value at that line, or, if that passage is deliberately a "
				          << "SUBSET, say so by naming fewer of them (a passage naming all but "
				          << "one reads as an incomplete enumeration, not as a subset)."
				          << std::endl;
			}
			Check( partial.empty(),
			       "every enumeration PASSAGE inside a registered read_viewport reason surface is "
			       "complete (not just the file as a whole)" );
		}

		// (i-c) A stated COUNT of the reason set must equal it (round 20).
		// Five reader-facing surfaces still restate "SEVEN reasons" in prose;
		// the registry above deliberately carries no count, but these do, and
		// an unguarded count in this family has gone stale in four separate
		// rounds.
		//
		// The blanket rule -- "any number before the word reason(s)" -- was
		// TRIED and REJECTED here: these same files legitimately count
		// SUBSETS, e.g. observe-modes.md's "the two no-viewport reasons
		// (no_controller, no_frame_yet)", "the ONE reason where a render call
		// does not hit that same gate", "the OTHER FOUR refusal reasons", and
		// 50-agentic-surface.md's unrelated "for two reasons (D42)".  A guard
		// that fires on those would be the round-17 defect again, in a new
		// place.  So only TOTALITY phrasings are checked -- and the corollary,
		// which is the maintenance rule: state a whole-set count in one of
		// these forms, or it buys no coverage.
		{
			static const char* kNumWords[] = { "zero","one","two","three","four","five",
			                                   "six","seven","eight","nine","ten" };
			auto lowerOf = []( std::string s ) {
				for( char& ch : s ) { ch = (char)tolower( (unsigned char)ch ); }
				return s;
			};
			std::vector<std::string> countProblems;
			for( const std::string& r : readerFacing ) {
				if( !fs::exists( repoRoot / r ) ) { continue; }
				const std::string body = slurp( repoRoot / r );
				const std::string lb = lowerOf( body );
				for( long w = 0; w <= 10; ++w ) {
					const std::string num = kNumWords[w];
					const std::string digit = std::to_string( w );
					for( int form = 0; form < 2; ++form ) {
						const std::string tok = ( form == 0 ) ? num : digit;
						for( size_t p = lb.find( tok ); p != std::string::npos; p = lb.find( tok, p + 1 ) ) {
							const char before = ( p == 0 ) ? ' ' : lb[p - 1];
							const size_t after = p + tok.size();
							if( isalnum( (unsigned char)before ) || before == '_' ) { continue; }
							if( after < lb.size() && ( isalnum( (unsigned char)lb[after] ) ) ) { continue; }
							// Which totality phrasing, if any, is this?
							const std::string tail = lb.substr( after, 24 );
							const size_t backFrom = ( p >= 16 ) ? p - 16 : 0;
							const std::string head = lb.substr( backFrom, p - backFrom );
							const bool hyphenCompound = tail.compare( 0, 7, "-reason" ) == 0;
							const bool thereAre =
								( head.find( "there are " ) != std::string::npos
								  || head.find( "there were " ) != std::string::npos )
								&& ( tail.compare( 0, 7, " reason" ) == 0 );
							const bool oneOf = head.find( "one of " ) != std::string::npos
							                   && tail.compare( 0, 7, " reason" ) == 0;
							bool totalWord = false;
							if( tail.compare( 0, 8, " reasons" ) == 0 ) {
								const std::string rest = tail.substr( 8, 12 );
								totalWord = rest.compare( 0, 6, " total" ) == 0
								            || rest.compare( 0, 9, " in total" ) == 0;
							}
							if( !hyphenCompound && !thereAre && !oneOf && !totalWord ) { continue; }
							if( (size_t)w == reasons.size() ) { continue; }
							const size_t line =
								1 + (size_t)std::count( body.begin(), body.begin() + (long)p, '\n' );
							countProblems.push_back(
								r + ":" + std::to_string( line ) + ": states \"" + tok
								+ "\" reasons, but AgentSession.cpp emits "
								+ std::to_string( reasons.size() ) );
						}
					}
				}
			}
			for( const std::string& c : countProblems ) {
				std::cout << "  READ_VIEWPORT REASON COUNT STALE: " << c << std::endl;
			}
			if( !countProblems.empty() ) {
				std::cout << "  Prefer DELETING the count -- the enumeration next to it is its "
				          << "own count, and every restated one in this family has gone stale."
				          << std::endl;
			}
			Check( countProblems.empty(),
			       "no reader-facing surface states a whole-set reason COUNT that disagrees with "
			       "AgentSession.cpp" );
		}

		// (ii) nothing else enumerates them without being registered.
		std::vector<std::string> unregistered;
		const std::string definerRel = fs::relative( definer, repoRoot ).generic_string();
		for( const std::string& e : enumerating ) {
			if( e == definerRel ) { continue; }   // the file that DEFINES the values
			if( std::find( registry.begin(), registry.end(), e ) == registry.end() ) {
				unregistered.push_back( e );
			}
		}
		for( const std::string& u : unregistered ) {
			std::cout << "  UNREGISTERED READ_VIEWPORT REASON SURFACE: " << u << std::endl;
		}
		if( !unregistered.empty() ) {
			std::cout << "  This file enumerates every read_viewport reason value but is not "
			          << "listed in AgentSession.h's [read_viewport-reason-surfaces] block.  "
			          << "Register it (with its repo-relative path) so the next reason added "
			          << "cannot silently leave it behind -- that is exactly what the block "
			          << "exists to prevent." << std::endl;
		}
		Check( unregistered.empty(),
		       "no unregistered file enumerates the read_viewport reason values" );
	}

	{
		const fs::path repoRoot=fs::weakly_canonical(fs::absolute(testsDir)).parent_path();
		const auto readFile=[](const fs::path& path){
			return SlurpFile(path);
		};
		const std::string force=readFile(repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionForce.cpp");
		const std::string transport=readFile(repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionTransport.cpp");
		const std::string calibration=readFile(repoRoot/"tests"/
			"FireProductionCalibrationTest.cpp");
		const std::string sequence=readFile(repoRoot/"tests"/"FireSequenceTest.cpp");
		const std::string fp64=readFile(repoRoot/"tests"/"fire_production_fp64"/
			"FireProductionForce.cpp");
		const std::string trace=readFile(repoRoot/"tests"/"fire_production_trace"/
			"FireProductionForce.cpp");
		const std::string ownerEvidence=readFile(repoRoot/"rendered"/
			"fire_production_calibration"/"r190_projected_heun_owner"/
			"projected_heun_owner_evidence.v1");
		const std::string hookEnvironment="RISE_FIRE_PROJECTED_HEUN_OWNER_TEST_FAILURE";
		const std::string hookSymbol="RISEProjectedHeunOwnerTestFailureProbe";
		const std::string hookDeclaration=
			"extern \"C\" bool RISEProjectedHeunOwnerTestFailureProbe(const char*)";
		const auto countToken=[](const std::string& text,const std::string& token){
			std::size_t count=0u,position=0u;
			while((position=text.find(token,position))!=std::string::npos){
				++count;position+=token.size();
			}
			return count;
		};
		Check(force.find(hookEnvironment)==std::string::npos&&
			calibration.find(hookEnvironment)!=std::string::npos&&
			fp64.find("#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) false")!=
				std::string::npos&&
			trace.find("#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) false")!=
				std::string::npos,
			"projected-Heun fault injection is linked only by its RED executable" );
		const std::array<fs::path,5> shippedBuilds={{
			repoRoot/"build"/"make"/"rise"/"Filelist",
			repoRoot/"build"/"cmake"/"rise-android"/"rise_sources.cmake",
			repoRoot/"build"/"VS2022"/"Library"/"Library.vcxproj",
			repoRoot/"build"/"VS2022"/"Library"/"Library.vcxproj.filters",
			repoRoot/"build"/"XCode"/"rise"/"rise.xcodeproj"/"project.pbxproj"}};
		bool shippedBuildsClean=true;
		for(const fs::path& build:shippedBuilds)shippedBuildsClean=
			shippedBuildsClean&&readFile(build).find(
				"RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE")==std::string::npos;
		Check(shippedBuildsClean,
			"shipped build projects never define projected-Heun test instrumentation" );
		bool productionProbeOwnershipClean=true;
		std::size_t filesScanned=0u;
		std::error_code ec;
		const fs::path forcePath=repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionForce.cpp";
		const fs::path calibrationPath=repoRoot/"tests"/
			"FireProductionCalibrationTest.cpp";
		const fs::path sequencePath=repoRoot/"tests"/"FireSequenceTest.cpp";
		const fs::path hygienePath=repoRoot/"tests"/"AbiAndCodeInvariantsTest.cpp";
		{
			fs::recursive_directory_iterator it(repoRoot,ec),end;
			for(;!ec&&it!=end;it.increment(ec)){
				const bool isDir=it->is_directory(ec);
				if(ec){break;}
				if(isDir){
					const std::string d=it->path().filename().string();
					const std::string rel=fs::relative(it->path(),repoRoot,ec).generic_string();
					if(ec){break;}
					if(d==".git"||d=="_out"||d=="DerivedData"||d=="node_modules"||
						d=="worktrees"||d=="vcpkg_installed"||d==".vs"||d=="x64"||
						rel=="extlib"||rel=="bin"||rel=="dbin"||
						rel=="rendered"||rel=="scenes"||(d=="build"&&rel!="build")){
						it.disable_recursion_pending();
					}
					continue;
				}
				const bool isReg=it->is_regular_file(ec);
				if(ec){break;}
				const std::string extension=it->path().extension().string();
				const bool sourceFile=extension==".cpp"||extension==".h"||
					extension==".cc"||extension==".hpp"||extension==".m"||extension==".mm"||
					extension==".c"||extension==".cxx"||extension==".swift"||
					extension==".inl"||extension==".inc"||extension==".ipp"||
					extension==".tpp"||extension==".metal"||extension==".s"||
					extension==".S"||extension==".asm"||extension==".pch";
				if(!isReg||!sourceFile||it->path()==forcePath||
					it->path()==calibrationPath||it->path()==sequencePath||
					it->path()==hygienePath)continue;
				++filesScanned;
				productionProbeOwnershipClean=productionProbeOwnershipClean&&
					readFile(it->path()).find(hookSymbol)==std::string::npos;
			}
		}
		Check(!ec&&filesScanned>500u,
			"projected-Heun probe walk scanned repository sources" );
		productionProbeOwnershipClean=productionProbeOwnershipClean&&
			countToken(force,hookSymbol)==9u&&countToken(force,hookDeclaration)==3u&&
			force.find(hookDeclaration+"\n{")==std::string::npos&&
			force.find(hookDeclaration+"\r\n{")==std::string::npos&&
			countToken(calibration,hookSymbol)==1u&&calibration.find(
				"extern \"C\" bool RISEProjectedHeunOwnerTestFailureProbe(const char* name)\n{")!=
				std::string::npos&&countToken(sequence,hookSymbol)==1u&&sequence.find(
				"extern \"C\" bool RISEProjectedHeunOwnerTestFailureProbe(const char*)\n{")!=
				std::string::npos;
		Check(productionProbeOwnershipClean,
			"projected-Heun test probe has declarations/calls but no shipped definition" );
		Check(force.find("RISE complete projected-Heun CPU owner v5")!=
				std::string::npos&&
			transport.find("RISE scalar authenticated projection target CPU v2")!=
				std::string::npos&&
			ownerEvidence.find("result_payload_verifier full_publication_v5\n")!=
				std::string::npos&&
			ownerEvidence.find("target_chain_identity_version 2\n")!=
				std::string::npos,
			"projected-Heun evidence identity versions match their source domains" );
	}

	{
		const fs::path repoRoot=fs::weakly_canonical(fs::absolute(testsDir)).parent_path();
		const auto readFile=[](const fs::path& path){
			return SlurpFile(path);
		};
		const std::string metal=readFile(repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionAdvectionMac.mm");
		const std::string force=readFile(repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionForce.cpp");
		const std::string sequence=readFile(repoRoot/"tests"/"FireSequenceTest.cpp");
		const std::string evidence=readFile(repoRoot/"rendered"/
			"fire_production_calibration"/"r197_resident_transport_authority"/
			"resident_transport_authority_evidence.v1");
		const std::size_t authorityBegin=metal.find("bool EncodeResidentTransportAuthority(\n"
			"\t\t\tResidentTransportMetalContext& context");
		const std::size_t authorityEnd=metal.find("bool ValidateScalarFCTMetalStageRequest(",
			authorityBegin);
		const std::string authority=authorityBegin!=std::string::npos&&
			authorityEnd!=std::string::npos?metal.substr(authorityBegin,
				authorityEnd-authorityBegin):std::string();
		Check(metal.find("DiscoverProductionMetalDevice")!=std::string::npos&&
			metal.find("MTLCopyAllDevices")!=std::string::npos&&metal.find(
				"ClassifyFireProductionDeviceDiscovery")!=std::string::npos,
			"resident transport distinguishes execution-context denial from absent Metal hardware" );
		Check(!authority.empty()&&authority.find("MTLStorageModePrivate")!=std::string::npos&&
			authority.find("device-private inputs")!=std::string::npos&&
			authority.find("CPU")==std::string::npos,
			"resident transport authority accepts only device-private producer surfaces" );
		Check(metal.find("observedCommits=MetalCommandCommitCount-beginningCommits")!=
				std::string::npos&&metal.find(
				"observedReads=MetalHostBufferReadCount-beginningReads")!=std::string::npos&&
			metal.find("observedCommits!=1u||observedReads!=1u")!=std::string::npos,
			"resident transport residency certificate is measured, not self-attested" );
		Check(metal.find("for(uint word=0u;word<7u*32u")!=std::string::npos&&
			metal.find("for(uint word=0u;word<6u*transport_stride")!=std::string::npos&&
			metal.find("inflowWords=p.sideOffset[5]+p.nx*p.ny")!=std::string::npos,
			"resident transport identity binds immutable records and fixed fuel-inlet classes" );
		Check(force.find("transportIncrementBytes")!=std::string::npos&&force.find(
				"FireProductionResidentTransportLiveIncrementWorkingSetBytes")!=
				std::string::npos,
			"resident owner working-set certificate includes the transport authority peak" );
		Check(sequence.find("independentBranchBitmap")!=std::string::npos&&
			sequence.find("1u<<14u")!=std::string::npos&&sequence.find("1u<<18u")!=
				std::string::npos&&sequence.find("invalidDeviceRefused")!=std::string::npos&&
			sequence.find("shortVelocityRefused")!=std::string::npos,
			"resident transport REDs bind cancellation, boundary-kind, invalid-device, and extent paths" );
		Check(evidence.find("live_path_CPU_substitution_admissible false\n")!=
				std::string::npos&&evidence.find(
				"host_binary32_DAG_role diagnostic_only\n")!=std::string::npos&&
			evidence.find("acceptance_criterion absolute_device_minus_canonical_fp64_le_"
				"2_times_termwise_enclosure_error_same_field_units\n")!=std::string::npos&&
			evidence.find("diffusivity_max_absolute_residual_m2_per_s ")!=
				std::string::npos&&evidence.find("diffusivity_bound_at_that_residual_m2_per_s ")!=
				std::string::npos&&evidence.find("conductivity_max_absolute_residual_W_per_mK ")!=
				std::string::npos&&evidence.find("conductivity_bound_at_that_residual_W_per_mK ")!=
				std::string::npos&&evidence.find("maximum_normalized_device_mirror_separation ")==
				std::string::npos&&evidence.find("maximum_derived_absolute_bound ")==
				std::string::npos&&
			evidence.find("device_branch_bitmap 0x0007fffb\n")!=std::string::npos&&
			evidence.find("interstage_full_grid_transfer_count 0\n")!=
				std::string::npos&&evidence.find(
				"complete_owner_peak_working_set_bytes 5941576\n")!=std::string::npos&&
			evidence.find("case_record_id_regenerated false\n")!=std::string::npos,
			"r197 evidence seals the non-forgeable transport surface, numerical classification, residency, and identity policy" );
	}

	{
		const fs::path repoRoot=fs::weakly_canonical(fs::absolute(testsDir)).parent_path();
		std::ifstream input(repoRoot/"src"/"Library"/"Utilities"/
			"FireProductionAdvectionMac.mm",std::ios::binary);
		const std::string metal((std::istreambuf_iterator<char>(input)),
			std::istreambuf_iterator<char>());
		const std::size_t begin=metal.find("R201_RESIDENT_OWNER_TRANSFER_SURFACE_BEGIN");
		const std::size_t end=metal.find("R201_RESIDENT_OWNER_TRANSFER_SURFACE_END",begin);
		const std::string owner=begin!=std::string::npos&&end!=std::string::npos?
			metal.substr(begin,end-begin):std::string();
		auto countToken=[](const std::string& text,const std::string& token){
			std::size_t count=0u,position=0u;
			while((position=text.find(token,position))!=std::string::npos){
				++count;position+=token.size();}
			return count;};
		Check(!owner.empty()&&countToken(owner,"copyFromBuffer:")==1u&&
			countToken(owner,"ReadTrackedMetalBuffer(")==1u&&
			owner.find("transferPhase_==OwnerTransferPhase::Interstage")!=std::string::npos&&
			owner.find("[source storageMode]==MTLStorageModePrivate")!=std::string::npos&&
			owner.find("Copy(transfer,r1->candidate->conservative")!=std::string::npos,
			"resident projected-Heun owner routes every copy/read through its measured transfer ledger" );
	}

	// (9) Unsequenced random draws.  Two or more sampler / RNG draws in
	// DIFFERENT argument slots of one call or constructor --
	// `Point2( s.Get1D(), s.Get1D() )` -- are evaluated in an unspecified
	// order: Clang goes left to right, MSVC (and GCC) right to left, so one
	// seed hands the slots different values per compiler and Windows renders
	// a different Monte Carlo realization from the macOS one every golden
	// and statistical tolerance was recorded on (and a scripted test sampler
	// hands its values to the wrong slots).  Hoist each draw into its own
	// statement, in left-to-right order.  Opt out with `// HYGIENE-OK:
	// <reason>` on the call's line.
	{
		static const char* const kDraws[] = { "Get1D", "Get2D", "GetAlpha1D", "CanonicalRandom",
			"RandomScalar", "RandomInt", "NextIndependent", "genrand_res53", "genrand_real2" };
		auto isIdent = []( char c ) { return std::isalnum( (unsigned char)c ) != 0 || c == '_'; };
		// Length up to and excluding the call's '(' if a draw call starts at i, else 0.
		auto drawAt = [&]( const std::string& s, std::size_t i ) -> std::size_t {
			if( i > 0 && isIdent( s[i - 1] ) ) return 0;
			for( const char* d : kDraws ) {
				const std::size_t len = std::strlen( d );
				if( s.compare( i, len, d ) != 0 ) continue;
				if( i + len < s.size() && isIdent( s[i + len] ) ) continue;
				std::size_t j = i + len;
				while( j < s.size() && std::isspace( (unsigned char)s[j] ) ) ++j;
				if( j < s.size() && s[j] == '(' ) return j - i;
			}
			return 0;
		};
		struct Frame { std::size_t open; int slot; std::set<int> drawSlots; bool paren; };
		std::vector<std::string> unsequenced;
		int filesScanned = 0;
		auto scanFile = [&]( const fs::path& f, const std::string& label ) {
			const std::string raw = SlurpFile( f );
			std::string code = StripCommentsPreservingLayout( raw );
			// Blank string / char literal contents (the stripper keeps them).
			for( std::size_t i = 0; i < code.size(); ++i ) {
				if( code[i] != '"' && code[i] != '\'' ) continue;
				const char quote = code[i];
				std::size_t j = i + 1;
				while( j < code.size() && code[j] != quote && code[j] != '\n' ) {
					if( code[j] == '\\' && j + 1 < code.size() ) { code[j] = ' '; ++j; }
					code[j] = ' ';
					++j;
				}
				i = j;
			}
			++filesScanned;
			std::vector<Frame> stack;
			for( std::size_t i = 0; i < code.size(); ++i ) {
				const char c = code[i];
				if( c == ';' ) { stack.clear(); continue; }   // a full-expression ends
				if( const std::size_t len = drawAt( code, i ) ) {
					for( Frame& fr : stack ) fr.drawSlots.insert( fr.slot );
					i += len;   // now on the draw call's '('
					stack.push_back( Frame{ i, 0, {}, true } );
					continue;
				}
				if( c == '(' || c == '{' ) { stack.push_back( Frame{ i, 0, {}, c == '(' } ); continue; }
				if( ( c == ')' || c == '}' ) && !stack.empty() ) {
					const Frame fr = stack.back();
					stack.pop_back();
					// A braced init-list IS evaluated left to right; only (...) is unspecified.
					if( fr.paren && fr.drawSlots.size() >= 2 ) {
						const std::size_t lineNo = 1 + std::count( code.begin(), code.begin() + fr.open, '\n' );
						const std::size_t ls = raw.rfind( '\n', fr.open );
						const std::size_t le = raw.find( '\n', fr.open );
						const std::string line = raw.substr( ls == std::string::npos ? 0 : ls + 1,
							( le == std::string::npos ? raw.size() : le ) - ( ls == std::string::npos ? 0 : ls + 1 ) );
						if( line.find( "HYGIENE-OK" ) == std::string::npos )
							unsequenced.push_back( label + ":" + std::to_string( lineNo ) );
					}
					continue;
				}
				if( c == ',' && !stack.empty() ) ++stack.back().slot;
			}
		};
		for( const fs::path& root : { repoRoot / "src" / "Library", testsDir } ) {
			for( const auto& entry : fs::recursive_directory_iterator( root ) ) {
				if( !entry.is_regular_file() ) continue;
				const fs::path& f = entry.path();
				const std::string ext = f.extension().string();
				if( ext != ".cpp" && ext != ".h" && ext != ".hpp" && ext != ".inl" ) continue;
				if( f.filename() == "AbiAndCodeInvariantsTest.cpp" ) continue;
				scanFile( f, f.lexically_relative( repoRoot ).generic_string() );
			}
		}
		Check( filesScanned > 100, "(9) scanned src/Library and tests/ for unsequenced random draws" );
		for( const std::string& o : unsequenced ) {
			std::cout << "  UNSEQUENCED random draws (argument order is compiler-specific): " << o << std::endl;
		}
		Check( unsequenced.empty(),
		       "(9) no call or constructor takes two or more random draws as separate arguments "
		       "(hoist each draw into its own statement, left to right)" );
	}

	// DL-292: a painter that forwards another painter's GetPathDependence()
	// is a composite, and must forward ReadsWorldPosition() too -- or a
	// P-reading painter wrapped in it slips past
	// RefuseUngradableWorldPositionIor as a silently ungraded `ior`.
	{
		const fs::path paintersDir = testsDir.parent_path() / "src" / "Library" / "Painters";
		std::vector<std::string> missing;
		std::error_code ec;
		size_t composites = 0;
		for( const fs::directory_entry& e : fs::directory_iterator( paintersDir, ec ) ) {
			if( !e.is_regular_file() || e.path().extension() != ".h" ) {
				continue;
			}
			std::ifstream in( e.path() );
			std::stringstream text;
			text << in.rdbuf();
			const std::string t = text.str();
			const bool forwards = t.find( "GetPathDependence() const" ) != std::string::npos &&
				( t.find( ".GetPathDependence()" ) != std::string::npos || t.find( "->GetPathDependence()" ) != std::string::npos ||
				  t.find( "CompositeGetPathDependence(" ) != std::string::npos );
			if( !forwards ) {
				continue;
			}
			++composites;
			// A forward (an operand's ReadsWorldPosition() is called) or an
			// unconditional `return true`; a `return false` override does not
			// count.  TEXTUAL: a mention in a comment would count, and so would
			// a composite forwarding only some operands (every current header
			// forwards all) -- a guard against forgetting, not a proof.
			const bool reports = t.find( ".ReadsWorldPosition()" ) != std::string::npos ||
				t.find( "->ReadsWorldPosition()" ) != std::string::npos ||
				t.find( "CompositeReadsWorldPosition(" ) != std::string::npos ||
				t.find( "ReadsWorldPosition() const { return true; }" ) != std::string::npos;
			if( !reports ) {
				missing.push_back( e.path().filename().string() );
			}
		}
		for( const std::string& m : missing ) {
			std::cout << "  dl292-forwarding: " << m << " forwards GetPathDependence() but not ReadsWorldPosition()" << std::endl;
		}
		Check( composites > 20 && missing.empty(),
			"dl292-forwarding: every Painters/*.h composite (forwards GetPathDependence) also mentions an operand's ReadsWorldPosition() (or returns true)" );
	}

	// (13) Doc 92 S7 drift tripwire: an OUTPUT-PATH parameter must carry
	// ParameterDescriptor::outputPath, or an external harness session can
	// point it outside the project root unchecked.  Every Filename/String
	// parameter whose description reads like a write location (output /
	// prefix / checkpoint / cache directory / "written"), and every
	// Simulation-category `cache`, must be flagged; a READ path that merely
	// mentions one of those words is listed below with the reason.
	{
		const std::set<std::string> readOnlyAllow = {
			// A consumer's `cache` names a cache to READ (a producer writes it).
			"simulated_mesh_geometry.cache", "simulated_points_geometry.cache",
			"simulated_grid_scalar_painter.cache",
			// "count-prefixed" generator LIST it reads, not an output prefix.
			"voronoi3d_painter.file",
		};
		std::vector<std::string> unflagged;
		int flagged = 0;
		for( const RISE::ChunkParserEntry& e : RISE::CreateAllChunkParsers() ) {
			if( !e.parser ) continue;
			const RISE::ChunkDescriptor& d = e.parser->Describe();
			for( const RISE::ParameterDescriptor& p : d.parameters ) {
				if( p.outputPath != RISE::OutputPathBase::None ) { ++flagged; continue; }
				if( p.kind != RISE::ValueKind::Filename && p.kind != RISE::ValueKind::String ) continue;
				std::string desc = p.description;
				std::transform( desc.begin(), desc.end(), desc.begin(), []( unsigned char c ){ return std::tolower( c ); } );
				const bool simCache = d.category == RISE::ChunkCategory::Simulation && p.name == "cache";
				const bool filenameOutput = p.kind == RISE::ValueKind::Filename &&
					( desc.find( "output" ) != std::string::npos || desc.find( "prefix" ) != std::string::npos ||
					  desc.find( "checkpoint" ) != std::string::npos || desc.find( "written" ) != std::string::npos );
				const bool stringDir = p.kind == RISE::ValueKind::String &&
					( desc.find( "cache directory" ) != std::string::npos || desc.find( "output directory" ) != std::string::npos ||
					  desc.find( "output path" ) != std::string::npos || desc.find( "output prefix" ) != std::string::npos );
				if( !( simCache || filenameOutput || stringDir ) ) continue;
				const std::string key = e.keyword + "." + p.name;
				if( readOnlyAllow.count( key ) ) continue;
				unflagged.push_back( key );
			}
		}
		for( const std::string& u : unflagged )
			std::cout << "  s7-outputpath: " << u << " looks like a write location but has no outputPath flag" << std::endl;
		Check( unflagged.empty() && flagged >= 10,
			"s7-outputpath: every output-path descriptor (Filename output/prefix, Simulation cache) carries outputPath ("
			+ std::to_string( flagged ) + " flagged)" );
	}

	// (14) Doc 92 S13 freeze tripwire: the in-app chat harness tool table
	// (`kToolDefs` in AgentChatCodecs.cpp) is FROZEN.  New capability lands
	// as an MCP verb (AgentMcpAdapter, budgeted per doc 92 S3) + a skill +
	// observation tools, not as a new in-app tool.  This pins the table's
	// count and names (in order).  If the OWNER rules that a tool should
	// join the in-app harness, update kExpectedInAppTools below in the same
	// commit (and the 49-count assertions in AgentChatLoopTest.cpp).
	{
		const std::vector<std::string> kExpectedInAppTools = {
			"read_document",
			"read_schema",
			"read_skill",
			"validate",
			"propose_patch",
			"propose_patches",
			"insert_chunk",
			"insert_chunks",
			"insert_material_scaffold",
			"insert_geometry_scaffold",
			"replace_geometry_scaffold",
			"remove_chunk",
			"collapse_to_instances",
			"vary_material",
			"fix_blend_scale",
			"add_wear",
			"add_wetness",
			"make_fabric",
			"add_fuzz",
			"remove_chunks",
			"render",
			"read_image",
			"query_object_at",
			"scene_inventory",
			"compare_to_reference",
			"file_build_plan",
			"finish_element",
			"reopen_element",
			"build_element",
			"place_element",
			"light_scene",
			"populate_scene",
			"environment_scene",
			"frame_scene",
			"imagine_scene",
			"set_render_anchor",
			"revert_to_revision",
			"sim_list",
			"sim_status",
			"sim_wait",
			"sim_bake",
			"sim_cancel",
			"sim_live_start",
			"sim_live_stop",
			"sim_seek",
			"sim_cache",
			"sim_param_get",
			"sim_param_set",
			"ask_user"
		};
		const std::string codecs = SlurpFile( repoRoot / "src" / "Library" / "Agent" / "AgentChatCodecs.cpp" );
		std::vector<std::string> actual;
		const std::size_t s = codecs.find( "const NeutralToolDef kToolDefs[]" );
		const std::size_t e = codecs.find( "const std::size_t kToolDefCount" );
		if( s != std::string::npos && e != std::string::npos && e > s ) {
			std::istringstream in( codecs.substr( s, e - s ) );
			std::string line;
			bool afterOpen = false;
			while( std::getline( in, line ) ) {
				if( line == "\t\t\t\t{" ) { afterOpen = true; continue; }
				if( !afterOpen ) continue;
				const std::size_t f = line.find_first_not_of( '\t' );
				if( f == std::string::npos || line.compare( f, 2, "//" ) == 0 ) continue;   // comment/blank between { and name
				afterOpen = false;
				if( line[f] == '"' ) {
					const std::size_t q = line.find( '"', f + 1 );
					if( q != std::string::npos ) actual.push_back( line.substr( f + 1, q - f - 1 ) );
				}
			}
		}
		std::set<std::string> have( actual.begin(), actual.end() ), want( kExpectedInAppTools.begin(), kExpectedInAppTools.end() );
		for( const std::string& n : actual )
			if( !want.count( n ) )
				std::cout << "  s13-freeze: in-app tool '" << n << "' is NOT in the pinned table" << std::endl;
		for( const std::string& n : kExpectedInAppTools )
			if( !have.count( n ) )
				std::cout << "  s13-freeze: pinned in-app tool '" << n << "' is missing from kToolDefs" << std::endl;
		Check( actual == kExpectedInAppTools,
			"s13-freeze: the in-app chat tool table (kToolDefs, " + std::to_string( actual.size() ) + " tools) matches the pinned "
			+ std::to_string( kExpectedInAppTools.size() ) + ".  The in-app agent harness is FROZEN (docs/agentic-redesign/"
			"92-external-harness-surface.md S13): add new verbs to the MCP surface (AgentMcpAdapter + skills/tools/ guidance), "
			"not to kToolDefs.  If the owner has ruled that a tool joins the in-app harness, update kExpectedInAppTools in this "
			"test and the tool-count assertions in AgentChatLoopTest.cpp in the same commit" );
	}

	// (fire-run-config) The fire library reads no run setting from the process
	// environment (Phase 0 slice 1b, docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md):
	// every former RISE_FIRE_* read is a FireRunConfig setting
	// (src/Library/Utilities/FireRunConfig.h) passed down explicitly; tools and
	// tests that keep the historical variables build the configuration at their
	// own boundary (tools/FireRunConfigEnvironment.h).  Zero exceptions:
	//   1. no environment call under src/Library (getenv, secure_getenv,
	//      _wgetenv, _dupenv_s, _wdupenv_s, GetEnvironmentVariable[AW], putenv,
	//      _putenv_s, setenv, unsetenv) names a RISE_FIRE_ or RISE_R27 variable,
	//      and every getenv argument is a string literal except two pinned
	//      non-fire helpers;
	//   2. the fire library itself (Simulation/Fire, Utilities/FireProduction*,
	//      FireCase*, FireFastMode.h, FireRunConfig.h, and the two tools headers
	//      it compiles, tools/fire_simulator_core.h and fire_simulator_3d_advance.h)
	//      names no environment facility at all -- not as a call, a function
	//      pointer or a macro alias (any getenv-family, _dupenv_s,
	//      GetEnvironmentVariable/Strings, environ/_environ/_NSGetEnviron,
	//      put/set/unsetenv token, NSProcessInfo, or a dlsym/GetProcAddress lookup
	//      by anything but a literal non-environment name), also after joining
	//      adjacent string literals ("get" "env"); and uses no `##` token pasting
	//      at all (CAT(get,env)) -- so no indirect helper can read one;
	//   3. no other library file has RISE_FIRE_ or RISE_R27 text outside comments
	//      (a string literal, a macro, an identifier, also after joining pastes and
	//      adjacent literals) except an include guard, and no library file has a
	//      bare "RISE_" prefix (a name assembled from pieces: "RISE_"+..., or a
	//      macro argument RISE_), so no environment read of any kind (environ, NSProcessInfo, a helper taking
	//      a name) can name a fire setting;
	//   4. every text source under src/Library is scanned, whatever its extension
	//      (.h .hh .hpp .hxx .c .cc .cpp .cxx .m .mm .inc .inl .ipp .tpp .tcc .metal);
	//   5. the Job constructor no longer reads RISE_FIRE_SEQUENCE_PREFLIGHT.
	{
		const fs::path library = repoRoot / "src" / "Library";
		const std::regex environmentCall(
			R"ENV(\b(?:std::|::)?(getenv|secure_getenv|_wgetenv|_dupenv_s|_wdupenv_s|GetEnvironmentVariable[AW]?|putenv|_putenv_s|_putenv|_wputenv|_wputenv_s|setenv|unsetenv)\s*\()ENV" );
		// Any mention of an environment facility in a fire-library file (rule 2).
		const std::regex environmentToken(
			R"ENV(\b(getenv|secure_getenv|_wgetenv|_dupenv_s|_wdupenv_s|GetEnvironmentVariable[AW]?|GetEnvironmentStrings[AW]?|ExpandEnvironmentStrings[AW]?|environ|_environ|__environ|_wenviron|_NSGetEnviron|putenv|_putenv|_putenv_s|_wputenv|_wputenv_s|setenv|unsetenv|NSProcessInfo)\b)ENV" );
		// A symbol lookup in a fire file must name its symbol with a literal that is
		// not an environment facility (rule 2): dlsym(h, "MTLCreateSystemDefaultDevice").
		const std::regex symbolLookup( R"ENV(\b(dlsym|GetProcAddress)\s*\(([^()]*)\))ENV" );
		const std::regex literalSymbol( R"ENV(,\s*"[A-Za-z_][A-Za-z0-9_]*"\s*$)ENV" );
		// Joins token pastes (a ## b) and adjacent string literals ("a" "b", "a" L"b"):
		// both are dropped with the whitespace around them (rules 2 and 3).
		auto joinPastes = []( const std::string& text ) {
			std::string out;
			out.reserve( text.size() );
			auto space = []( char c ) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
			bool inString = false, inChar = false;
			for( std::size_t i = 0; i < text.size(); ) {
				const char c = text[i];
				if( inString || inChar ) {
					if( c == '\\' && i + 1 < text.size() ) { out += c; out += text[i + 1]; i += 2; continue; }
					if( inChar ) { if( c == '\'' ) inChar = false; out += c; ++i; continue; }
					if( c == '"' ) {
						// A closing quote: an adjacent (prefixed) literal continues this one.
						std::size_t j = i + 1;
						while( j < text.size() && space( text[j] ) ) ++j;
						std::size_t k = j;
						if( k + 1 < text.size() && text[k] == 'u' && text[k + 1] == '8' ) k += 2;
						else if( k < text.size() && ( text[k] == 'L' || text[k] == 'u' || text[k] == 'U' ) ) ++k;
						if( k < text.size() && text[k] == '"' ) { i = k + 1; continue; }
						inString = false;
					}
					out += c; ++i; continue;
				}
				if( c == '"' ) { inString = true; out += c; ++i; continue; }
				// A character literal, unless the quote is a digit separator (1'000).
				if( c == '\'' && !( !out.empty() && std::isdigit( static_cast<unsigned char>( out.back() ) ) ) ) {
					inChar = true; out += c; ++i; continue; }
				if( c == '#' && i + 1 < text.size() && text[i + 1] == '#' ) {
					while( !out.empty() && space( out.back() ) ) out.pop_back();
					i += 2;
					while( i < text.size() && space( text[i] ) ) ++i;
					continue;
				}
				out += c; ++i;
			}
			return out;
		};
		const std::regex includeGuardLine( R"ENV(^[ \t]*#[ \t]*(?:ifndef|define|endif)[ \t]*(?://.*)?\bRISE_[A-Z0-9_]*_H(?:PP)?\b[ \t]*$|^[ \t]*#[ \t]*(?:ifndef|define)[ \t]+RISE_[A-Z0-9_]*_H(?:PP)?[ \t]*$)ENV" );
		const std::set<std::string> sourceExtensions = { ".h", ".hh", ".hpp", ".hxx", ".h++", ".c", ".cc", ".cpp",
			".cxx", ".c++", ".m", ".mm", ".inc", ".inl", ".ipp", ".tpp", ".tcc", ".ixx", ".cppm", ".metal" };
		// (relative path, exact argument text) of the getenv calls whose argument is
		// not a literal; neither names a fire variable (both files are also checked
		// for RISE_FIRE_ text below).
		const std::set<std::pair<std::string,std::string>> nonLiteralGetenv = {
			{ "Simulation/SimulationCache.cpp", "TrustedCacheRootsEnvironment" },
			{ "Agent/AgentChatCodecs.cpp", "name" } };
		auto fireLibrary = []( const std::string& rel ) {
			const std::string name = rel.substr( rel.find_last_of( '/' ) + 1 );
			return rel.rfind( "Simulation/Fire/", 0 ) == 0 ||
				( rel.rfind( "Utilities/", 0 ) == 0 &&
				  ( name.rfind( "FireProduction", 0 ) == 0 || name.rfind( "FireCase", 0 ) == 0 ||
				    name == "FireFastMode.h" || name == "FireRunConfig.h" ) );
		};
		std::vector<std::string> violations;
		std::size_t filesScanned = 0, fireFiles = 0, calls = 0;
		std::vector<std::pair<fs::path,std::string>> sources;   // (path, path relative to src/Library or the repo)
		for( const auto& entry : fs::recursive_directory_iterator( library ) ) {
			if( !entry.is_regular_file() ) continue;
			const std::string ext = entry.path().extension().string();
			if( sourceExtensions.count( ext ) == 0 ) continue;
			sources.emplace_back( entry.path(), fs::relative( entry.path(), library ).generic_string() );
		}
		// The tools headers compiled into the fire library (FireRunCheckpoint.h, FireCPUBackend.cpp).
		const std::set<std::string> libraryTools = { "tools/fire_simulator_core.h", "tools/fire_simulator_3d_advance.h" };
		for( const std::string& tool : libraryTools ) sources.emplace_back( repoRoot / tool, tool );
		for( const auto& source : sources ) {
			const std::string& rel = source.second;
			const std::string raw = SlurpFile( source.first );
			const std::string src = StripCommentsPreservingLayout( raw );
			if( raw.empty() ) { violations.push_back( rel + ": missing or empty" ); continue; }
			++filesScanned;
			const bool fire = fireLibrary( rel ) || libraryTools.count( rel ) != 0;
			const std::string joined = joinPastes( src );
			if( fire ) {
				++fireFiles;
				if( src.find( "##" ) != std::string::npos )
					violations.push_back( rel + ": token pasting (##) in the fire library" );
				for( std::sregex_iterator it( joined.begin(), joined.end(), environmentToken ), end; it != end; ++it )
					violations.push_back( rel + ": names the environment facility " + (*it)[1].str() +
						" in the fire library" );
				for( std::sregex_iterator it( joined.begin(), joined.end(), symbolLookup ), end; it != end; ++it ) {
					const std::string arguments = (*it)[2].str();
					std::string lower = arguments;
					for( char& c : lower ) c = static_cast<char>( std::tolower( static_cast<unsigned char>( c ) ) );
					if( !std::regex_search( arguments, literalSymbol ) || lower.find( "env" ) != std::string::npos )
						violations.push_back( rel + ": " + (*it)[1].str() + "(" + arguments +
							") looks a symbol up by a non-literal or environment name in the fire library" );
				}
			}
			// A bare RISE_ prefix (rule 3), in any library file.
			for( std::size_t at = joined.find( "RISE_" ); at != std::string::npos; at = joined.find( "RISE_", at + 1 ) ) {
				const std::size_t next = at + 5;
				if( next >= joined.size() || !( std::isalnum( static_cast<unsigned char>( joined[next] ) ) ||
					joined[next] == '_' ) ) {
					violations.push_back( rel + ": a bare RISE_ prefix (a setting name assembled from pieces)" );
					break;
				}
			}
			if( !fire ) {
				std::istringstream lines( joined );
				std::size_t lineNumber = 0;
				for( std::string line; std::getline( lines, line ); ) {
					++lineNumber;
					if( ( line.find( "RISE_FIRE_" ) != std::string::npos || line.find( "RISE_R27" ) != std::string::npos ) &&
						!std::regex_search( line, includeGuardLine ) )
						violations.push_back( rel + ":" + std::to_string( lineNumber ) +
							": RISE_FIRE_/RISE_R27 text outside a comment in a non-fire library file" );
				}
			}
			for( std::sregex_iterator it( src.begin(), src.end(), environmentCall ), end; it != end; ++it ) {
				++calls;
				const std::string function = (*it)[1].str();
				// The argument list, up to the matching parenthesis.
				std::size_t p = static_cast<std::size_t>( it->position( 0 ) + it->length( 0 ) );
				int depth = 1;
				std::string arguments;
				while( p < src.size() && depth > 0 ) {
					const char c = src[p++];
					if( c == '(' ) ++depth;
					else if( c == ')' && --depth == 0 ) break;
					arguments += c;
				}
				const std::size_t first = arguments.find_first_not_of( " \t\r\n" );
				const std::size_t last = arguments.find_last_not_of( " \t\r\n" );
				const std::string argument = first == std::string::npos ? std::string() :
					arguments.substr( first, last - first + 1 );
				if( argument.find( "RISE_FIRE_" ) != std::string::npos || argument.find( "RISE_R27" ) != std::string::npos )
					violations.push_back( rel + ": " + function + "(" + argument + ") names a fire run setting" );
				if( function == "getenv" || function == "secure_getenv" || function == "_wgetenv" ) {
					const bool literal = argument.size() >= 2 && argument.front() == '"' &&
						argument.find( '"', 1 ) == argument.size() - 1;
					if( !literal && nonLiteralGetenv.count( { rel, argument } ) == 0 )
						violations.push_back( rel + ": getenv(" + argument + ") takes a non-literal name" );
				}
			}
			for( const auto& pinned : nonLiteralGetenv )
				if( pinned.first == rel && raw.find( "RISE_FIRE_" ) != std::string::npos )
					violations.push_back( rel + ": a pinned non-literal getenv file mentions RISE_FIRE_" );
		}
		for( const std::string& v : violations ) std::cout << "  fire-run-config: " << v << std::endl;
		Check( filesScanned > 500 && fireFiles > 40 && calls > 20 && violations.empty(),
			"fire-run-config: no RISE_FIRE_* environment read or write under src/Library; the fire library calls no "
			"environment function (FireRunConfig is the only source of fire run settings)" );
		const std::string job = StripCommentsPreservingLayout( SlurpFile( library / "Job.cpp" ) );
		Check( job.find( "RISE_FIRE_SEQUENCE_PREFLIGHT" ) == std::string::npos,
			"fire-run-config: the Job constructor no longer reads RISE_FIRE_SEQUENCE_PREFLIGHT (decision 3)" );
	}

	std::cout << std::endl
	          << "(scanned " << scanned << " test files) "
	          << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
