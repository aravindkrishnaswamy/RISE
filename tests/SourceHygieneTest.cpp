//////////////////////////////////////////////////////////////////////
//
//  SourceHygieneTest.cpp - mechanical guardrail against the recurring
//    "false-green test" disease.
//
//  RISE used to build with bare -ffast-math (implying -ffinite-math-only);
//  under it the compiler may assume no NaN/Inf and FOLD a NaN-sentinel
//  comparison to a constant.  A test that returns std::nan("") as a "not
//  found" sentinel and then asserts `abs(x - K) < eps` therefore silently
//  PASSES even when the lookup failed -- a false-green that hid a real
//  bug THREE times during the snapshot/transaction work (see
//  docs/skills/write-highly-effective-tests.md, "RED proof").
//
//  As of 2026-07-29 every macOS configuration also passes
//  -fno-finite-math-only, so NaN/Inf comparisons evaluate correctly again
//  and that specific folding no longer occurs (see
//  docs/INTEGRATOR_BUGFIX_FINDINGS.md §"SUPERSEDED 2026-07-29").  This
//  guardrail is deliberately KEPT anyway: it is one build-setting edit
//  away from mattering again (a -Ofast anywhere re-implies fast-math), it
//  still holds for compilers/platforms outside our four build systems,
//  and a NaN used as control flow is fragile in a test regardless of
//  whether the comparison happens to fold today.
//
//  This test scans every other tests/*.cpp for foldable not-found
//  sentinels and FAILS the suite if any is found, so the disease can
//  never reach a second file again.  A genuinely-intentional NaN/Inf use
//  (e.g. a test that verifies the renderer's own NaN handling) opts out
//  with a `// HYGIENE-OK: <reason>` comment on the same line.
//
//  It has since become the repo's home for SOURCE-GREP invariants
//  generally -- claims that live in text and cannot be checked by
//  running anything: cross-platform GUI preset parity, the IJob vtable
//  append-only manifest, the chat-render session routing, and (fix round
//  17) the two agent-facing ENUMERATION registries, which had produced a
//  stale count or a stale list in four consecutive review rounds -- and
//  which round 20 then had to repair, because the enforcement itself
//  false-positived on ordinary comments and was blind to the model-facing
//  string literals it most needed to see.  The rule for anything added
//  here: derive the expected value from the CODE, never restate it in
//  this file -- a test carrying its own copy of the list just moves the
//  drift.  Corollary the hard way: the GROUND-TRUTH parse must read CODE
//  ONLY (StripCommentsPreservingLayout), and the PROSE scan must read
//  comments AND literals (ExtractProseBlocks); getting those two backwards
//  is what made round 17's mechanism defective.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <cstdlib>   // std::getenv -- IJob vtable manifest regen-mode trigger
#include <cstring>   // std::strlen -- read_schema batch-cap parity scan
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>
#include <vector>

#include "../src/Library/Agent/Json.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"

namespace fs = std::filesystem;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) { passCount++; }
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

// Forbidden NaN/Inf-sentinel constructs.  Under -ffinite-math-only a NaN/Inf
// VALUE is undefined-ish and its comparisons may fold; macOS no longer sets
// that flag (see the header), but a NaN must never be used as a control-flow
// sentinel in a test regardless -- one -Ofast anywhere re-arms the fold.
static const char* kForbidden[] = {
	"std::nan(",
	"quiet_NaN(",
	"signaling_NaN(",
	"::infinity(",
};

// Locate the tests/ directory regardless of the binary's working dir
// (run_all_tests.sh runs from the repo root; ad-hoc runs may differ).
static fs::path FindTestsDir()
{
	const char* candidates[] = { "tests", "../tests", "../../tests", "../../../tests" };
	for( const char* c : candidates ) {
		fs::path p( c );
		if( fs::exists( p / "SourceHygieneTest.cpp" ) ) { return p; }
	}
	return fs::path();
}

// Fast buffered whole-file reader with CRLF normalization (git text=auto
// checks working-tree files out with native EOLs on Windows).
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

// ---- Shared source-text helpers for the agent enumeration guards ----
// (fix round 20).  The round-17 commit (d9487763, whose own in-code markers
// said "18"; the markers now follow the commit titles, which are the only
// immutable anchor) shipped two GROUND-TRUTH parsers that read raw
// bytes, and a prose scanner that saw only `//` lines.  A reviewer red-proved
// three defects in that mechanism, all of which live here now:
//
//   * The ground-truth parsers ingested COMMENT text.  An ordinary comment
//     containing a quoted word inside IsProposeSafeVerb's body was parsed as
//     if it were a verb name (24 spurious findings); a commented-out
//     `outReason = "..."` line was parsed as a live reason value (8 spurious
//     findings).  Both told the author to change the CORRECT text.  Ground
//     truth must be CODE: StripCommentsPreservingLayout below.
//   * The prose scanner missed `/* */` blocks and, worse, MODEL-FACING string
//     literals -- the surface this whole family of findings is about.  A
//     fully-anchored WRONG claim in either was invisible.  ExtractProseBlocks
//     below covers `//` runs, block comments, and runs of adjacent string
//     literals alike.

// Replace every comment byte with a space, preserving the file's length,
// newlines, and string/char literals.  Offsets into the result therefore
// still index the original source.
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
	std::cout << "=== SourceHygieneTest ===" << std::endl;

	const fs::path testsDir = FindTestsDir();
	Check( !testsDir.empty(), "tests/ directory located" );
	if( testsDir.empty() ) {
		std::cout << "  (could not find tests/ from cwd; skipping scan)" << std::endl;
		std::cout << std::endl << passCount << " passed, " << failCount << " failed." << std::endl;
		return failCount == 0 ? 0 : 1;
	}

	std::vector<std::string> offenders;
	int scanned = 0;
    // /Yu ignores every #include and declaration before the through-header ("pch.h") on Windows.
    // Validate EVERY /Yu-compiled <ClCompile> entry in build/VS2022/Library/Library.vcxproj.
    {
        const fs::path vcxDir = testsDir.parent_path() / "build/VS2022/Library";
        std::ifstream vcxIn( vcxDir / "Library.vcxproj" );
        const std::string vcxAll( ( std::istreambuf_iterator<char>( vcxIn ) ), std::istreambuf_iterator<char>() );
        Check( !vcxAll.empty(), "Library.vcxproj readable for /Yu PCH audit" );
        std::vector<std::string> pchViolations;
        std::size_t pos = 0;
        while( ( pos = vcxAll.find( "<ClCompile Include=\"", pos ) ) != std::string::npos ) {
            const std::size_t q1 = pos + 20;
            const std::size_t q2 = vcxAll.find( '"', q1 );
            if( q2 == std::string::npos ) break;
            std::string incRel = vcxAll.substr( q1, q2 - q1 );
            const std::size_t tagClose = vcxAll.find( '>', q2 );
            if( tagClose == std::string::npos ) break;
            std::string blockMeta;
            if( tagClose > 0 && vcxAll[tagClose - 1] != '/' ) {
                const std::size_t endTag = vcxAll.find( "</ClCompile>", tagClose );
                if( endTag != std::string::npos ) {
                    blockMeta = vcxAll.substr( tagClose + 1, endTag - ( tagClose + 1 ) );
                    pos = endTag + 12;
                } else {
                    pos = tagClose + 1;
                }
            } else {
                pos = tagClose + 1;
            }
            // Skip unconditionally excluded TUs and TUs that disable or create PCH across all x64 configs.
            if( blockMeta.find( "<ExcludedFromBuild>true</ExcludedFromBuild>" ) != std::string::npos ) continue;
            if( blockMeta.find( "<PrecompiledHeader>NotUsing</PrecompiledHeader>" ) != std::string::npos ) continue;
            if( blockMeta.find( "<PrecompiledHeader>Create</PrecompiledHeader>" ) != std::string::npos ) continue;
            if( blockMeta.find( "<PrecompiledHeader Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\">" ) != std::string::npos &&
                blockMeta.find( "<PrecompiledHeader Condition=\"'$(Configuration)|$(Platform)'=='Release|x64'\">" ) != std::string::npos &&
                blockMeta.find( ">Use<" ) == std::string::npos ) continue;
            for( char& ch : incRel ) { if( ch == '\\' ) ch = '/'; }
            const fs::path tuPath = ( vcxDir / incRel ).lexically_normal();
            std::ifstream tuIn( tuPath );
            if( !tuIn ) {
                pchViolations.push_back( incRel + " (missing on disk)" );
                continue;
            }
            const std::string src( ( std::istreambuf_iterator<char>( tuIn ) ), std::istreambuf_iterator<char>() );
            // Strip comments while preserving newlines.
            std::string clean;
            clean.reserve( src.size() );
            for( std::size_t i = 0; i < src.size(); ) {
                if( i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/' ) {
                    while( i < src.size() && src[i] != '\n' ) ++i;
                } else if( i + 1 < src.size() && src[i] == '/' && src[i + 1] == '*' ) {
                    i += 2;
                    while( i + 1 < src.size() && !( src[i] == '*' && src[i + 1] == '/' ) ) {
                        if( src[i] == '\n' ) clean.push_back( '\n' );
                        ++i;
                    }
                    if( i + 1 < src.size() ) i += 2;
                } else {
                    clean.push_back( src[i++] );
                }
            }
            std::istringstream ls( clean );
            std::string ln;
            bool sawPch = false;
            int ifDepth = 0;
            while( std::getline( ls, ln ) ) {
                std::size_t a = 0;
                while( a < ln.size() && std::isspace( static_cast<unsigned char>( ln[a] ) ) ) ++a;
                if( a == ln.size() ) continue;
                const std::string trimmed = ln.substr( a );
                if( trimmed[0] == '#' ) {
                    std::size_t d = 1;
                    while( d < trimmed.size() && std::isspace( static_cast<unsigned char>( trimmed[d] ) ) ) ++d;
                    const std::string dir = trimmed.substr( d );
                    if( dir.rfind( "include", 0 ) == 0 ) {
                        if( dir.find( "\"pch.h\"" ) != std::string::npos ) {
                            sawPch = true;
                            break;
                        }
                        pchViolations.push_back( incRel + " (#include before pch.h: " + trimmed + ")" );
                        sawPch = true;
                        break;
                    }
                    // Allow Win32-only file guard (#ifndef _WIN32 / #error / #endif) before pch.h.
                    if( dir.rfind( "ifndef", 0 ) == 0 || dir.rfind( "ifdef", 0 ) == 0 || dir.rfind( "if ", 0 ) == 0 ) {
                        ++ifDepth;
                    } else if( dir.rfind( "endif", 0 ) == 0 && ifDepth > 0 ) {
                        --ifDepth;
                    } else if( ifDepth == 0 ) {
                        pchViolations.push_back( incRel + " (directive before pch.h: " + trimmed + ")" );
                        sawPch = true;
                        break;
                    }
                } else {
                    pchViolations.push_back( incRel + " (tokens before pch.h: " + trimmed + ")" );
                    sawPch = true;
                    break;
                }
            }
            if( !sawPch ) {
                pchViolations.push_back( incRel + " (missing #include \"pch.h\")" );
            }
        }
        for( const std::string& v : pchViolations ) {
            std::cout << "  pch-violation: " << v << std::endl;
        }
        Check( pchViolations.empty(),
               "Library.vcxproj /Yu PCH hygiene: every /Yu ClCompile TU includes \"pch.h\" before any other #include or declaration" );
    }

	// ---- Capturing IRasterizerOutput sinks must disable OIDN denoise ----
	// A CapturingRasterizerOutput-style sink typically overrides only
	// OutputImage; IRasterizerOutput::OutputDenoisedImage's default
	// implementation forwards POST-denoise pixels there, and oidn_denoise
	// defaults TRUE -- so a suite that never sets `oidn_denoise FALSE` is
	// silently comparing OIDN-denoised images rather than the estimator.
	// Auto is deterministic since DL-360; filtering still changes means.
	// See docs/skills/bdpt-vcm-mis-balance.md's "Sibling sweep" addendum.
	// Opt out with an "OIDN-DENOISED-OK" comment documenting why a suite
	// is allowed to stay denoised.
	//
	// GRANULARITY: this is a PER-FILE substring check, not a per-rasterizer-
	// chunk one -- a file with `oidn_denoise FALSE` on one rasterizer string
	// passes even if another of its renders still denoises (a rasterizer
	// lazily built by name has no chunk text to carry the parameter at all:
	// PhotonMapDeferralTest's bdpt_pel_rasterizer, which therefore carries
	// the opt-out token with its reason).  It catches the whole-suite
	// omission the sweep found seven times; a per-chunk audit stays a
	// review-time step (docs/skills/bdpt-vcm-mis-balance.md step 0).
	std::vector<std::string> undenoised;
	std::vector<std::string> unguardedPosixIncludes;
	auto stripLiteralsPreservingLayout = []( const std::string& s ) -> std::string {
		std::string out = s;
		const std::size_t n = s.size();
		std::size_t i = 0;
		while( i < n ) {
			if( s[i] == 'R' && i + 1 < n && s[i + 1] == '"' ) {
				const std::size_t openParen = s.find( '(', i + 2 );
				if( openParen != std::string::npos && openParen - ( i + 2 ) <= 16 ) {
					const std::string delim = ")" + s.substr( i + 2, openParen - ( i + 2 ) ) + "\"";
					const std::size_t endRaw = s.find( delim, openParen + 1 );
					const std::size_t stop = ( endRaw == std::string::npos ) ? n : ( endRaw + delim.size() );
					for( std::size_t k = i + 2; k < stop; ++k ) {
						if( out[k] != '\n' ) out[k] = ' ';
					}
					i = stop;
					continue;
				}
			}
			if( s[i] == '"' || s[i] == '\'' ) {
				const char quote = s[i];
				++i;
				while( i < n ) {
					if( s[i] == '\\' ) {
						if( out[i] != '\n' ) out[i] = ' ';
						if( i + 1 < n && out[i + 1] != '\n' ) out[i + 1] = ' ';
						i += 2;
						continue;
					}
					if( s[i] == quote || s[i] == '\n' ) { ++i; break; }
					out[i] = ' ';
					++i;
				}
				continue;
			}
			++i;
		}
		return out;
	};
	auto foldLineContinuationsPreservingLineCount = []( const std::string& s ) -> std::string {
		std::vector<std::string> phys;
		{
			std::size_t start = 0;
			while( start <= s.size() ) {
				const std::size_t nl = s.find( '\n', start );
				const std::size_t end = ( nl == std::string::npos ) ? s.size() : nl;
				std::string ln = s.substr( start, end - start );
				if( !ln.empty() && ln.back() == '\r' ) ln.pop_back();
				phys.push_back( std::move( ln ) );
				if( nl == std::string::npos ) break;
				start = nl + 1;
			}
		}
		std::vector<std::string> out( phys.size() );
		for( std::size_t i = 0; i < phys.size(); ) {
			std::string merged = phys[i];
			std::size_t j = i;
			while( !merged.empty() && merged.back() == '\\' && j + 1 < phys.size() ) {
				merged.pop_back();
				merged += ' ';
				++j;
				merged += phys[j];
			}
			out[i] = std::move( merged );
			i = j + 1;
		}
		std::string joined;
		for( std::size_t i = 0; i < out.size(); ++i ) {
			if( i > 0 ) joined += '\n';
			joined += out[i];
		}
		return joined;
	};

	enum class Win32TriVal { False, True, Unknown };
	struct Win32PpVal { bool known; long long val; };
	struct Win32MacroDef { std::string name; bool hasIntVal; long long intVal; };
	struct Win32MacroEnv
	{
		bool definesUseMath = false;
		std::vector<std::string> shimmedFuncs;
		std::vector<Win32MacroDef> definedMacros;
	};

	static const char* const kWin32PosixFuncs[] = {
		"getpid", "setenv", "unsetenv", "popen", "pclose",
		"mkfifo", "fork", "usleep", "mkstemp", "mkdtemp", "symlink",
		"waitpid", "pipe", "dup2", "ftruncate", "lstat", "readlink", "realpath",
		"strcasecmp", "strncasecmp", "localtime_r", "gmtime_r", "strtok_r",
		"clock_gettime", "gettimeofday"
	};
	static const char* const kWin32PosixMathMacros[] = {
		"M_PI", "M_PI_2", "M_PI_4", "M_1_PI", "M_2_PI", "M_2_SQRTPI",
		"M_SQRT2", "M_SQRT1_2", "M_E", "M_LOG2E", "M_LOG10E", "M_LN2", "M_LN10"
	};
	static const char* const kWin32PosixHeaders[] = {
		"<unistd.h>", "<sys/wait.h>", "<sys/resource.h>", "<dlfcn.h>", "<pthread.h>",
		"<sys/time.h>", "<sys/mman.h>", "<dirent.h>", "<strings.h>", "<poll.h>",
		"<pwd.h>", "<glob.h>", "<fnmatch.h>", "<execinfo.h>"
	};

	std::function<void(
		const std::string&,
		const std::string&,
		const std::function<std::string( const std::string& )>&,
		int,
		bool,
		Win32MacroEnv&,
		std::vector<std::string>& )> scanWin32Portability;

	scanWin32Portability = [&](
		const std::string& fileLabel,
		const std::string& rawSrc,
		const std::function<std::string( const std::string& )>& resolveHeader,
		int includeDepth,
		bool emitDiagnostics,
		Win32MacroEnv& env,
		std::vector<std::string>& diags )
	{
		auto triNot = []( Win32TriVal v ) -> Win32TriVal {
			if( v == Win32TriVal::True ) return Win32TriVal::False;
			if( v == Win32TriVal::False ) return Win32TriVal::True;
			return Win32TriVal::Unknown;
		};
		auto isFuncShimmed = [&]( const char* fn ) -> bool {
			for( const std::string& s : env.shimmedFuncs ) {
				if( s == fn ) return true;
			}
			return false;
		};
		auto findUserMacro = [&]( const std::string& m ) -> const Win32MacroDef* {
			for( const Win32MacroDef& d : env.definedMacros ) {
				if( d.name == m ) return &d;
			}
			return nullptr;
		};
		auto undefMacro = [&]( const std::string& m ) {
			if( m == "_USE_MATH_DEFINES" ) env.definesUseMath = false;
			env.shimmedFuncs.erase(
				std::remove( env.shimmedFuncs.begin(), env.shimmedFuncs.end(), m ),
				env.shimmedFuncs.end() );
			env.definedMacros.erase(
				std::remove_if( env.definedMacros.begin(), env.definedMacros.end(),
					[&]( const Win32MacroDef& d ) { return d.name == m; } ),
				env.definedMacros.end() );
		};
		auto defineMacro = [&]( const std::string& m, bool hasIntVal, long long intVal ) {
			if( m.empty() ) return;
			undefMacro( m );
			if( m == "_USE_MATH_DEFINES" ) {
				env.definesUseMath = true;
				return;
			}
			for( const char* pf : kWin32PosixFuncs ) {
				if( m == pf ) {
					env.shimmedFuncs.push_back( m );
					return;
				}
			}
			env.definedMacros.push_back( { m, hasIntVal, intVal } );
		};
		auto evalMacroDefined = [&]( const std::string& id ) -> Win32TriVal {
			if( id == "_WIN32" || id == "WIN32" || id == "_MSC_VER" || id == "_WIN64" ) return Win32TriVal::True;
			if( id == "__APPLE__" || id == "__MACH__" || id == "__linux__" || id == "__gnu_linux__" ||
			    id == "__unix__" || id == "__unix" || id == "__FreeBSD__" || id == "__ANDROID__" ||
			    id == "__GNUC__" || id == "__clang__" )
				return Win32TriVal::False;
			if( id == "_USE_MATH_DEFINES" ) return env.definesUseMath ? Win32TriVal::True : Win32TriVal::False;
			for( const char* pf : kWin32PosixFuncs ) {
				if( id == pf ) return isFuncShimmed( pf ) ? Win32TriVal::True : Win32TriVal::False;
			}
			for( const char* mm : kWin32PosixMathMacros ) {
				if( id == mm ) return ( env.definesUseMath || findUserMacro( mm ) != nullptr ) ? Win32TriVal::True : Win32TriVal::False;
			}
			if( findUserMacro( id ) != nullptr ) return Win32TriVal::True;
			return Win32TriVal::Unknown;
		};
		auto evalMacroNumeric = [&]( const std::string& id ) -> Win32PpVal {
			if( id == "_WIN32" || id == "WIN32" || id == "_WIN64" ) return { true, 1 };
			if( id == "_MSC_VER" ) return { false, 0 };
			if( id == "__APPLE__" || id == "__MACH__" || id == "__linux__" || id == "__gnu_linux__" ||
			    id == "__unix__" || id == "__unix" || id == "__FreeBSD__" || id == "__ANDROID__" ||
			    id == "__GNUC__" || id == "__clang__" )
				return { true, 0 };
			if( id == "_USE_MATH_DEFINES" ) return { true, env.definesUseMath ? 1 : 0 };
			for( const char* pf : kWin32PosixFuncs ) {
				if( id == pf ) return isFuncShimmed( pf ) ? Win32PpVal{ false, 0 } : Win32PpVal{ true, 0 };
			}
			if( const Win32MacroDef* d = findUserMacro( id ) ) {
				return d->hasIntVal ? Win32PpVal{ true, d->intVal } : Win32PpVal{ false, 0 };
			}
			return { false, 0 };
		};
		// Fail-closed recursive-descent evaluator for `#if` / `#elif` expressions under `_WIN32`.
		// Any unrecognized syntax or unconsumed trailing token returns `Win32TriVal::Unknown`,
		// causing both `#if` and `#else` branches to be conservatively scanned.
		auto evalWin32Cond = [&]( const std::string& expr ) -> Win32TriVal {
			std::size_t pos = 0;
			bool syntaxError = false;
			auto skipWs = [&]() {
				while( pos < expr.size() && std::isspace( static_cast<unsigned char>( expr[pos] ) ) ) ++pos;
			};
			auto readIdent = [&]() -> std::string {
				skipWs();
				const std::size_t start = pos;
				if( pos < expr.size() &&
					( std::isalpha( static_cast<unsigned char>( expr[pos] ) ) || expr[pos] == '_' ) ) {
					++pos;
					while( pos < expr.size() &&
						( std::isalnum( static_cast<unsigned char>( expr[pos] ) ) || expr[pos] == '_' ) ) ++pos;
				}
				return expr.substr( start, pos - start );
			};
			std::function<Win32PpVal()> parseOr;
			std::function<Win32PpVal()> parseAnd;
			std::function<Win32PpVal()> parseEq;
			std::function<Win32PpVal()> parseRel;
			std::function<Win32PpVal()> parseUnary;
			parseUnary = [&]() -> Win32PpVal {
				skipWs();
				if( syntaxError || pos >= expr.size() ) { syntaxError = true; return { false, 0 }; }
				if( expr[pos] == '!' && ( pos + 1 >= expr.size() || expr[pos + 1] != '=' ) ) {
					++pos;
					const Win32PpVal v = parseUnary();
					return v.known ? Win32PpVal{ true, v.val == 0 ? 1 : 0 } : Win32PpVal{ false, 0 };
				}
				if( expr[pos] == '+' || expr[pos] == '-' ) {
					const char sign = expr[pos++];
					const Win32PpVal v = parseUnary();
					return v.known ? Win32PpVal{ true, sign == '-' ? -v.val : v.val } : Win32PpVal{ false, 0 };
				}
				if( expr[pos] == '(' ) {
					++pos;
					const Win32PpVal inner = parseOr();
					skipWs();
					if( pos >= expr.size() || expr[pos] != ')' ) { syntaxError = true; return { false, 0 }; }
					++pos;
					return inner;
				}
				if( std::isdigit( static_cast<unsigned char>( expr[pos] ) ) ) {
					long long num = 0;
					if( expr[pos] == '0' && pos + 1 < expr.size() && ( expr[pos + 1] == 'x' || expr[pos + 1] == 'X' ) ) {
						pos += 2;
						if( pos >= expr.size() || !std::isxdigit( static_cast<unsigned char>( expr[pos] ) ) ) {
							syntaxError = true; return { false, 0 };
						}
						while( pos < expr.size() && std::isxdigit( static_cast<unsigned char>( expr[pos] ) ) ) {
							const char ch = expr[pos++];
							const int d = ( ch >= '0' && ch <= '9' ) ? ( ch - '0' )
								: ( ch >= 'a' && ch <= 'f' ) ? ( 10 + ch - 'a' ) : ( 10 + ch - 'A' );
							num = num * 16 + d;
						}
					} else {
						while( pos < expr.size() && std::isdigit( static_cast<unsigned char>( expr[pos] ) ) ) {
							num = num * 10 + static_cast<long long>( expr[pos++] - '0' );
						}
					}
					while( pos < expr.size() && ( expr[pos] == 'u' || expr[pos] == 'U' || expr[pos] == 'l' || expr[pos] == 'L' ) ) ++pos;
					if( pos < expr.size() && ( std::isalnum( static_cast<unsigned char>( expr[pos] ) ) || expr[pos] == '_' ) ) {
						syntaxError = true; return { false, 0 };
					}
					return { true, num };
				}
				const std::string id = readIdent();
				if( id.empty() ) { syntaxError = true; return { false, 0 }; }
				if( id == "defined" ) {
					skipWs();
					bool paren = false;
					if( pos < expr.size() && expr[pos] == '(' ) { paren = true; ++pos; }
					const std::string target = readIdent();
					if( target.empty() ) { syntaxError = true; return { false, 0 }; }
					if( paren ) {
						skipWs();
						if( pos >= expr.size() || expr[pos] != ')' ) { syntaxError = true; return { false, 0 }; }
						++pos;
					}
					const Win32TriVal d = evalMacroDefined( target );
					if( d == Win32TriVal::True ) return { true, 1 };
					if( d == Win32TriVal::False ) return { true, 0 };
					return { false, 0 };
				}
				skipWs();
				if( pos < expr.size() && expr[pos] == '(' ) {
					// Function-like macro invocation (e.g. __has_include(...)): fail closed.
					syntaxError = true;
					return { false, 0 };
				}
				return evalMacroNumeric( id );
			};
			parseRel = [&]() -> Win32PpVal {
				Win32PpVal lhs = parseUnary();
				for( ;; ) {
					skipWs();
					if( syntaxError || pos >= expr.size() ) break;
					if( pos + 1 < expr.size() && ( expr.compare( pos, 2, "<=" ) == 0 || expr.compare( pos, 2, ">=" ) == 0 ) ) {
						const bool isLe = ( expr[pos] == '<' );
						pos += 2;
						const Win32PpVal rhs = parseUnary();
						lhs = ( lhs.known && rhs.known )
							? Win32PpVal{ true, ( isLe ? ( lhs.val <= rhs.val ) : ( lhs.val >= rhs.val ) ) ? 1 : 0 }
							: Win32PpVal{ false, 0 };
					} else if( ( expr[pos] == '<' || expr[pos] == '>' ) &&
						( pos + 1 >= expr.size() || ( expr[pos + 1] != '<' && expr[pos + 1] != '>' && expr[pos + 1] != '=' ) ) ) {
						const bool isLt = ( expr[pos] == '<' );
						++pos;
						const Win32PpVal rhs = parseUnary();
						lhs = ( lhs.known && rhs.known )
							? Win32PpVal{ true, ( isLt ? ( lhs.val < rhs.val ) : ( lhs.val > rhs.val ) ) ? 1 : 0 }
							: Win32PpVal{ false, 0 };
					} else {
						break;
					}
				}
				return lhs;
			};
			parseEq = [&]() -> Win32PpVal {
				Win32PpVal lhs = parseRel();
				for( ;; ) {
					skipWs();
					if( syntaxError || pos + 1 >= expr.size() ) break;
					if( expr.compare( pos, 2, "==" ) == 0 || expr.compare( pos, 2, "!=" ) == 0 ) {
						const bool isEq = ( expr[pos] == '=' );
						pos += 2;
						const Win32PpVal rhs = parseRel();
						lhs = ( lhs.known && rhs.known )
							? Win32PpVal{ true, ( isEq ? ( lhs.val == rhs.val ) : ( lhs.val != rhs.val ) ) ? 1 : 0 }
							: Win32PpVal{ false, 0 };
					} else {
						break;
					}
				}
				return lhs;
			};
			parseAnd = [&]() -> Win32PpVal {
				Win32PpVal lhs = parseEq();
				for( ;; ) {
					skipWs();
					if( syntaxError || pos + 1 >= expr.size() ) break;
					if( expr[pos] == '&' && expr[pos + 1] == '&' ) {
						pos += 2;
						const Win32PpVal rhs = parseEq();
						if( ( lhs.known && lhs.val == 0 ) || ( rhs.known && rhs.val == 0 ) ) lhs = { true, 0 };
						else if( lhs.known && rhs.known ) lhs = { true, 1 };
						else lhs = { false, 0 };
					} else {
						break;
					}
				}
				return lhs;
			};
			parseOr = [&]() -> Win32PpVal {
				Win32PpVal lhs = parseAnd();
				for( ;; ) {
					skipWs();
					if( syntaxError || pos + 1 >= expr.size() ) break;
					if( expr[pos] == '|' && expr[pos + 1] == '|' ) {
						pos += 2;
						const Win32PpVal rhs = parseAnd();
						if( ( lhs.known && lhs.val != 0 ) || ( rhs.known && rhs.val != 0 ) ) lhs = { true, 1 };
						else if( lhs.known && rhs.known ) lhs = { true, 0 };
						else lhs = { false, 0 };
					} else {
						break;
					}
				}
				return lhs;
			};
			const Win32PpVal top = parseOr();
			skipWs();
			if( syntaxError || pos != expr.size() || !top.known ) return Win32TriVal::Unknown;
			return top.val != 0 ? Win32TriVal::True : Win32TriVal::False;
		};

		struct Frame { bool parentActive; bool definitelyTaken; bool active; };
		std::vector<Frame> stack;
		const std::string stripped = foldLineContinuationsPreservingLineCount( StripCommentsPreservingLayout( rawSrc ) );
		const std::string codeNoStrings = stripLiteralsPreservingLayout( stripped );
		std::istringstream lsRaw( stripped );
		std::istringstream lsNoStr( codeNoStrings );
		std::string line, lineNoStr;
		int lineNo = 0;
		while( std::getline( lsRaw, line ) && std::getline( lsNoStr, lineNoStr ) ) {
			++lineNo;
			const bool curActive = stack.empty() ? true : stack.back().active;
			std::size_t pHash = 0;
			while( pHash < lineNoStr.size() && ( lineNoStr[pHash] == ' ' || lineNoStr[pHash] == '\t' ) ) ++pHash;
			const bool isPreprocLine = ( pHash < lineNoStr.size() && lineNoStr[pHash] == '#' );
			if( curActive && emitDiagnostics && !isPreprocLine ) {
				for( const char* pf : kWin32PosixFuncs ) {
					if( isFuncShimmed( pf ) ) continue;
					const std::size_t pfLen = std::strlen( pf );
					std::size_t gp = 0;
					while( ( gp = lineNoStr.find( pf, gp ) ) != std::string::npos ) {
						const bool qualifiedScope = ( gp >= 3 ) &&
							lineNoStr[gp - 1] == ':' && lineNoStr[gp - 2] == ':' &&
							( std::isalnum( static_cast<unsigned char>( lineNoStr[gp - 3] ) ) ||
							  lineNoStr[gp - 3] == '_' );
						const bool isWordStart = !qualifiedScope && ( ( gp == 0 ) ||
							( !std::isalnum( static_cast<unsigned char>( lineNoStr[gp - 1] ) ) &&
							  lineNoStr[gp - 1] != '_' && lineNoStr[gp - 1] != '.' && lineNoStr[gp - 1] != '>' ) );
						std::size_t afterPf = gp + pfLen;
						const bool isWordEnd = ( afterPf >= lineNoStr.size() ) ||
							( !std::isalnum( static_cast<unsigned char>( lineNoStr[afterPf] ) ) &&
							  lineNoStr[afterPf] != '_' );
						if( isWordStart && isWordEnd ) {
							while( afterPf < lineNoStr.size() &&
								( lineNoStr[afterPf] == ' ' || lineNoStr[afterPf] == '\t' ) ) {
								++afterPf;
							}
							if( afterPf < lineNoStr.size() && lineNoStr[afterPf] == '(' ) {
								diags.push_back(
									fileLabel + ":" + std::to_string( lineNo ) + " unshimmed " + pf + "()" );
								break;
							}
						}
						gp += pfLen;
					}
				}
				if( !env.definesUseMath ) {
					for( const char* mm : kWin32PosixMathMacros ) {
						if( findUserMacro( mm ) != nullptr ) continue;
						const std::size_t mLen = std::strlen( mm );
						std::size_t mp = 0;
						while( ( mp = lineNoStr.find( mm, mp ) ) != std::string::npos ) {
							const bool leftOk = ( mp == 0 ) ||
								( !std::isalnum( static_cast<unsigned char>( lineNoStr[mp - 1] ) ) && lineNoStr[mp - 1] != '_' );
							const bool rightOk = ( mp + mLen >= lineNoStr.size() ) ||
								( !std::isalnum( static_cast<unsigned char>( lineNoStr[mp + mLen] ) ) && lineNoStr[mp + mLen] != '_' );
							if( leftOk && rightOk ) {
								diags.push_back(
									fileLabel + ":" + std::to_string( lineNo ) + " unguarded " + mm );
								break;
							}
							mp += mLen;
						}
					}
				}
				// Check for hardcoded "/tmp" scratch-path string literals active under _WIN32.
				const std::string tmpTok = std::string( "/" ) + "tmp";
				std::size_t tp = 0;
				while( ( tp = line.find( tmpTok, tp ) ) != std::string::npos ) {
					const bool insideStringLiteral = ( tp < lineNoStr.size() && line[tp] != lineNoStr[tp] );
					const bool boundaryBefore = ( tp == 0 ) ||
						line[tp - 1] == '"' || line[tp - 1] == '(' || line[tp - 1] == ' ' ||
						line[tp - 1] == '\t' || line[tp - 1] == '=' ||
						( tp >= 8 && line.compare( tp - 8, 8, "/private" ) == 0 );
					const std::size_t afterIdx = tp + tmpTok.size();
					const bool boundaryAfter = ( afterIdx >= line.size() ) ||
						line[afterIdx] == '/' || line[afterIdx] == '"' || line[afterIdx] == ')' ||
						line[afterIdx] == '\\' || line[afterIdx] == ' ' || line[afterIdx] == '\t';
					if( insideStringLiteral && boundaryBefore && boundaryAfter ) {
						diags.push_back(
							fileLabel + ":" + std::to_string( lineNo ) + " hardcoded /tmp scratch path" );
						break;
					}
					tp += tmpTok.size();
				}
			}
			if( !isPreprocLine ) continue;
			std::size_t i = 0;
			while( i < line.size() && ( line[i] == ' ' || line[i] == '\t' ) ) ++i;
			if( i >= line.size() || line[i] != '#' ) continue;
			++i;
			while( i < line.size() && ( line[i] == ' ' || line[i] == '\t' ) ) ++i;
			std::size_t kwEnd = i;
			while( kwEnd < line.size() && std::isalpha( static_cast<unsigned char>( line[kwEnd] ) ) ) ++kwEnd;
			const std::string kw = line.substr( i, kwEnd - i );
			const std::string rest = line.substr( kwEnd );
			auto extractIdentAndTail = []( const std::string& s, std::string& tailOut ) -> std::string {
				std::size_t mStart = 0;
				while( mStart < s.size() && ( s[mStart] == ' ' || s[mStart] == '\t' ) ) ++mStart;
				std::size_t mEnd = mStart;
				while( mEnd < s.size() &&
					( std::isalnum( static_cast<unsigned char>( s[mEnd] ) ) || s[mEnd] == '_' ) ) ++mEnd;
				tailOut = ( mEnd < s.size() ) ? s.substr( mEnd ) : std::string();
				return s.substr( mStart, mEnd - mStart );
			};
			std::string macroTail;
			if( kw == "define" && curActive ) {
				const std::string mName = extractIdentAndTail( rest, macroTail );
				// Function-like macro `#define FOO(x) ...` has `(` immediately after name; no scalar int val.
				bool hasInt = false;
				long long intVal = 0;
				if( macroTail.empty() || macroTail[0] != '(' ) {
					std::size_t tPos = 0;
					while( tPos < macroTail.size() && std::isspace( static_cast<unsigned char>( macroTail[tPos] ) ) ) ++tPos;
					if( tPos == macroTail.size() ) {
						// Object-like `#define FOO` with empty body expands to 1-like defined, 0 if empty? Fail-closed: unknown numeric.
						hasInt = false;
					} else {
						bool neg = false;
						if( macroTail[tPos] == '+' || macroTail[tPos] == '-' ) {
							neg = ( macroTail[tPos] == '-' );
							++tPos;
						}
						if( tPos < macroTail.size() && std::isdigit( static_cast<unsigned char>( macroTail[tPos] ) ) ) {
							long long v = 0;
							while( tPos < macroTail.size() && std::isdigit( static_cast<unsigned char>( macroTail[tPos] ) ) ) {
								v = v * 10 + static_cast<long long>( macroTail[tPos++] - '0' );
							}
							while( tPos < macroTail.size() && std::isspace( static_cast<unsigned char>( macroTail[tPos] ) ) ) ++tPos;
							if( tPos == macroTail.size() ) {
								hasInt = true;
								intVal = neg ? -v : v;
							}
						}
					}
				}
				defineMacro( mName, hasInt, intVal );
			} else if( kw == "undef" && curActive ) {
				const std::string mName = extractIdentAndTail( rest, macroTail );
				if( !mName.empty() ) undefMacro( mName );
			} else if( kw == "ifdef" ) {
				const Win32TriVal v = evalMacroDefined( extractIdentAndTail( rest, macroTail ) );
				const bool mayRun = ( v != Win32TriVal::False );
				stack.push_back( { curActive, v == Win32TriVal::True, curActive && mayRun } );
			} else if( kw == "ifndef" ) {
				const Win32TriVal v = triNot( evalMacroDefined( extractIdentAndTail( rest, macroTail ) ) );
				const bool mayRun = ( v != Win32TriVal::False );
				stack.push_back( { curActive, v == Win32TriVal::True, curActive && mayRun } );
			} else if( kw == "if" ) {
				const Win32TriVal v = evalWin32Cond( rest );
				const bool mayRun = ( v != Win32TriVal::False );
				stack.push_back( { curActive, v == Win32TriVal::True, curActive && mayRun } );
			} else if( ( kw == "elif" || kw == "elifdef" || kw == "elifndef" ) && !stack.empty() ) {
				Frame& top = stack.back();
				if( !top.parentActive || top.definitelyTaken ) {
					top.active = false;
				} else {
					const Win32TriVal v = ( kw == "elif" )
						? evalWin32Cond( rest )
						: ( kw == "elifdef" )
							? evalMacroDefined( extractIdentAndTail( rest, macroTail ) )
							: triNot( evalMacroDefined( extractIdentAndTail( rest, macroTail ) ) );
					const bool mayRun = ( v != Win32TriVal::False );
					if( v == Win32TriVal::True ) top.definitelyTaken = true;
					top.active = mayRun;
				}
			} else if( kw == "else" && !stack.empty() ) {
				Frame& top = stack.back();
				top.active = top.parentActive && !top.definitelyTaken;
				top.definitelyTaken = true;
			} else if( kw == "endif" && !stack.empty() ) {
				stack.pop_back();
			} else if( kw == "include" && curActive ) {
				if( emitDiagnostics ) {
					for( const char* ph : kWin32PosixHeaders ) {
						if( rest.find( ph ) != std::string::npos ) {
							diags.push_back(
								fileLabel + ":" + std::to_string( lineNo ) + " " + ph );
						}
					}
				}
				if( includeDepth < 4 && resolveHeader ) {
					const std::size_t q1 = rest.find( '"' );
					const std::size_t q2 = ( q1 == std::string::npos ) ? std::string::npos : rest.find( '"', q1 + 1 );
					if( q1 != std::string::npos && q2 != std::string::npos ) {
						const std::string hdrText = resolveHeader( rest.substr( q1 + 1, q2 - q1 - 1 ) );
						if( !hdrText.empty() ) {
							scanWin32Portability( fileLabel, hdrText, resolveHeader, includeDepth + 1, false, env, diags );
						}
					}
				}
			}
		}
	};

	// Self-tests for the DL-632 _WIN32 portability scanner (proving comparison operators,
	// fail-closed unknown expressions, #undef, #elifdef/#elifndef, backslash continuations,
	// conditional local-header shims, and "/tmp" scratch-path detection).
	{
		auto runSnippet = [&]( const std::string& code, const std::string& hdrText = std::string() ) {
			Win32MacroEnv env;
			std::vector<std::string> diags;
			auto resolver = [&]( const std::string& rel ) -> std::string {
				return ( rel == "mock_shim.h" ) ? hdrText : std::string();
			};
			scanWin32Portability( "snippet.cpp", code, resolver, 0, true, env, diags );
			return diags;
		};
		Check( runSnippet( "#if defined(_WIN32) == 0\n#include <unistd.h>\n#endif\n" ).empty(),
		       "DL-632 scanner self-test: `#if defined(_WIN32) == 0` is inactive under _WIN32" );
		Check( runSnippet( "#if defined(_WIN32) == 0\n#else\n#include <unistd.h>\n#endif\n" ).size() == 1,
		       "DL-632 scanner self-test: `#else` of `#if defined(_WIN32) == 0` is active under _WIN32" );
		Check( runSnippet( "#if (defined(__APPLE__)) == 0\n#include <unistd.h>\n#endif\n" ).size() == 1,
		       "DL-632 scanner self-test: `#if (defined(__APPLE__)) == 0` is active under _WIN32" );
		Check( runSnippet( "#if UNKNOWN_CFG ? 0 : 1\n#include <unistd.h>\n#else\n#include <dlfcn.h>\n#endif\n" ).size() == 2,
		       "DL-632 scanner self-test: unsupported `? :` expression fails closed (both branches scanned)" );
		Check( runSnippet( "#if defined(_WIN32) TRAIL_GARBAGE\n#else\n#include <unistd.h>\n#endif\n" ).size() == 1,
		       "DL-632 scanner self-test: unconsumed trailing tokens fail closed" );
		Check( runSnippet( "#define getpid _getpid\nint a = getpid();\n#undef getpid\nint b = getpid();\n" ).size() == 1,
		       "DL-632 scanner self-test: `#undef getpid` revokes an earlier `#define getpid` shim" );
		Check( runSnippet( "#ifdef __APPLE__\n#elifdef _WIN32\n#include <unistd.h>\n#endif\n" ).size() == 1 &&
		       runSnippet( "#ifdef _WIN32\n#elifndef __APPLE__\n#include <unistd.h>\n#endif\n" ).empty(),
		       "DL-632 scanner self-test: `#elifdef` and `#elifndef` track branch activity accurately" );
		{
			const std::vector<std::string> contDiags = runSnippet(
				"#if defined(__APPLE__) || \\\n    defined(_WIN32)\n#include <unistd.h>\n#endif\n" );
			Check( contDiags.size() == 1 && contDiags[0] == "snippet.cpp:3 <unistd.h>",
			       "DL-632 scanner self-test: backslash-continued `#if` evaluates accurately and preserves physical line numbers" );
			Check( runSnippet( "#if defined(__APPLE__) || \\\n    defined(__linux__)\n#include <unistd.h>\n#endif\n" ).empty(),
			       "DL-632 scanner self-test: backslash-continued POSIX-only `#if` stays inactive under _WIN32" );
		}
		Check( runSnippet( "#include \"mock_shim.h\"\nint x = getpid();\n",
		                   "#ifndef _WIN32\n#define getpid fake_pid\n#endif\n" ).size() == 1 &&
		       runSnippet( "#include \"mock_shim.h\"\nint x = getpid();\n",
		                   "#ifdef _WIN32\n#define getpid _getpid\n#endif\n" ).empty(),
		       "DL-632 scanner self-test: local `#include` headers obey _WIN32 conditional branches" );
		{
			const std::string slashTmp = std::string( "/" ) + "tmp";
			Check( runSnippet( "const char* p = \"" + slashTmp + "/foo.RISEscene\";\n" ).size() == 1 &&
			       runSnippet( "const char* d = \"" + slashTmp + "\";\n" ).size() == 1 &&
			       runSnippet( "#ifndef _WIN32\nconst char* p = \"" + slashTmp + "/foo\";\n#endif\n" ).empty(),
			       "DL-632 scanner self-test: hardcoded `/tmp` scratch paths are caught when _WIN32-active and allowed under `#ifndef _WIN32`" );
		}
		Check( runSnippet( "int x = getpid ();\nint y = mkfifo\t( \"p\", 0600 );\n" ).size() == 2 &&
		       runSnippet( "int getpid_helper () { return 0; }\n" ).empty(),
		       "DL-632 scanner self-test: unshimmed POSIX calls with whitespace before `(` are caught without false positives" );
	}
	for( const auto& entry : fs::recursive_directory_iterator( testsDir ) ) {
		if( !entry.is_regular_file() ) { continue; }
		const fs::path& f = entry.path();
		const std::string ext = f.extension().string();
		if( ext != ".cpp" && ext != ".h" && ext != ".hpp" && ext != ".inl" ) { continue; }
		if( f.filename() == "SourceHygieneTest.cpp" ) { continue; }   // don't scan ourselves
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

		// (3) DL-632: build/cmake/rise-tests/CMakeLists.txt compiles every
		// tests/*.cpp on Windows/MSVC.  Verify no POSIX-only header
		// (<unistd.h>, <sys/wait.h>, <sys/resource.h>, <dlfcn.h>, <pthread.h>),
		// unshimmed POSIX function, unguarded M_PI/M_E math macro, or hardcoded
		// "/tmp" scratch path is active when _WIN32 is defined.
		{
			Win32MacroEnv env;
			auto resolveDiskHeader = [&]( const std::string& rel ) -> std::string {
				const fs::path hdrPath = f.parent_path() / rel;
				if( fs::exists( hdrPath ) && fs::is_regular_file( hdrPath ) ) {
					return SlurpFile( hdrPath );
				}
				const fs::path rootHdrPath = testsDir / rel;
				if( fs::exists( rootHdrPath ) && fs::is_regular_file( rootHdrPath ) ) {
					return SlurpFile( rootHdrPath );
				}
				return std::string();
			};
			scanWin32Portability( relLabel, src, resolveDiskHeader, 0, true, env, unguardedPosixIncludes );
		}
	}

	Check( scanned > 0, "scanned at least one test file" );

	for( const std::string& o : unguardedPosixIncludes ) {
		std::cout << "  DL-632 unguarded POSIX header/symbol/path in tests/ (_WIN32 active): " << o << std::endl;
	}
	Check( unguardedPosixIncludes.empty(),
	       "DL-632: no unguarded POSIX-only headers, unshimmed POSIX functions, unguarded M_PI/M_E math macros, or hardcoded /tmp scratch paths active under _WIN32 in tests/" );

	for( const std::string& o : offenders ) {
		std::cout << "  FORBIDDEN foldable NaN/Inf sentinel: " << o << std::endl;
	}
	Check( offenders.empty(),
	       "no -ffast-math-foldable NaN/Inf sentinels in tests/ (use a finite "
	       "poison or an explicit existence Check; see docs/skills/"
	       "write-highly-effective-tests.md, RED proof)" );

	// File-output type selection is compiled under three independent optional
	// encoder macros.  Every unavailable arm must reject at the authored-type
	// boundary; substituting TGA changes both artifact fidelity and extension.
	{
		const fs::path parserPath = testsDir.parent_path() / "src" / "Library" /
			"Parsers" / "ChunkParserRegistry.cpp";
		std::ifstream parserFile(parserPath, std::ios::binary);
		const std::string parser{
			std::istreambuf_iterator<char>(parserFile),std::istreambuf_iterator<char>() };
		struct EncoderMacroGate
		{
			const char* format;
			const char* macro;
		};
		const EncoderMacroGate gates[] = {
			{ "PNG", "NO_PNG_SUPPORT" },
			{ "TIFF", "NO_TIFF_SUPPORT" },
			{ "EXR", "NO_EXR_SUPPORT" }
		};
		for( const EncoderMacroGate& gate : gates ) {
			const std::string formatMarker =
				std::string("} else if( t == \"") + gate.format + "\" ) {";
			const std::string macroMarker =
				std::string("#ifndef ") + gate.macro;
			const size_t formatBegin = parser.find(formatMarker);
			const size_t macroBegin = parser.find(macroMarker,formatBegin);
			const size_t elseBegin = parser.find("#else",macroBegin);
			const size_t macroEnd = parser.find("#endif",elseBegin);
			const std::string unavailableArm =
				formatBegin != std::string::npos && macroBegin != std::string::npos &&
				elseBegin != std::string::npos && macroEnd != std::string::npos ?
				parser.substr(elseBegin,macroEnd-elseBegin) : std::string();
			Check( !unavailableArm.empty() &&
				unavailableArm.find("return false;") != std::string::npos &&
				unavailableArm.find("type = 0") == std::string::npos,
				std::string("authored ") + gate.format +
				" rejects under its unavailable-encoder build macro" );
		}
		Check( parser.find("reverting to TGA") == std::string::npos,
			"authored file encoders never silently substitute TGA" );

		const fs::path repoRoot = testsDir.parent_path();
		const fs::path guiSaveAsSources[] = {
			repoRoot / "build" / "XCode" / "rise" / "RISE-GUI" / "Bridge" /
				"RISEBridge.mm",
			repoRoot / "build" / "VS2022" / "RISE-GUI" / "RenderEngine.cpp",
			repoRoot / "android" / "app" / "src" / "main" / "cpp" / "RiseBridge.cpp"
		};
		const char* guiNames[] = { "macOS", "Windows", "Android" };
		for( std::size_t i=0; i<3; ++i ) {
			std::ifstream sourceFile(guiSaveAsSources[i],std::ios::binary);
			std::string source{
				std::istreambuf_iterator<char>(sourceFile),std::istreambuf_iterator<char>() };
			source.erase(std::remove_if(source.begin(),source.end(),[]( const char c ) {
				return std::isspace(static_cast<unsigned char>(c)) != 0;
			}),source.end());
			const std::string hdrBranch = i == 2 ?
				"if(enc->SupportsHDR()){opts.colorSpace=RISE::eColorSpace_Rec709RGB_Linear;opts.bpp=32;opts.viewTransform=ViewTransform::Identity();}" :
				"if(enc->SupportsHDR()){opts.colorSpace=eColorSpace_Rec709RGB_Linear;opts.bpp=32;opts.viewTransform=ViewTransform::Identity();}";
			Check( source.find(hdrBranch)
				!= std::string::npos,
				std::string(guiNames[i])+
				" GUI SaveAs requests linear FP32 from HDR encoders" );
		}
		const auto withoutWhitespace = []( std::string source ) {
			source.erase(std::remove_if(source.begin(),source.end(),[]( const char c ) {
				return std::isspace(static_cast<unsigned char>(c)) != 0;
			}),source.end());
			return source;
		};
		std::ifstream windowsMainFile(repoRoot / "build" / "VS2022" /
			"RISE-GUI" / "MainWindow.cpp",std::ios::binary);
		const std::string windowsMain = withoutWhitespace(std::string(
			std::istreambuf_iterator<char>(windowsMainFile),
			std::istreambuf_iterator<char>()));
		std::ifstream windowsEngineFile(repoRoot / "build" / "VS2022" /
			"RISE-GUI" / "RenderEngine.cpp",std::ios::binary);
		const std::string windowsEngine = withoutWhitespace(std::string(
			std::istreambuf_iterator<char>(windowsEngineFile),
			std::istreambuf_iterator<char>()));
		Check( windowsMain.find(
			"constboolcanSave=state==RenderEngine::Completed||state==RenderEngine::Cancelled;") !=
				std::string::npos &&
			windowsEngine.find(
				"if(m_state!=Completed&&m_state!=Cancelled)returnfalse;") !=
				std::string::npos,
			"Windows GUI and API SaveAs reject in-progress frame publication" );
		std::ifstream macViewModelFile(repoRoot / "build" / "XCode" / "rise" /
			"RISE-GUI" / "App" / "RenderViewModel.swift",std::ios::binary);
		const std::string macViewModel = withoutWhitespace(std::string(
			std::istreambuf_iterator<char>(macViewModelFile),
			std::istreambuf_iterator<char>()));
		Check( windowsMain.find(
			"m_engine->saveAs(path,formatName,m_engine->viewExposureEV())") !=
				std::string::npos &&
			macViewModel.find("exposureEV:viewExposureEV") != std::string::npos &&
			macViewModel.find("nosliderexposedyet") == std::string::npos,
			"desktop GUI SaveAs forwards the live viewport exposure" );
		Check( windowsMain.find("else{QMessageBox::warning(this,\"UnsupportedImageFormat\"") !=
				std::string::npos &&
			windowsMain.find("elseformatName=\"EXR\"") == std::string::npos &&
			macViewModel.find("default:letalert=NSAlert()") != std::string::npos &&
			macViewModel.find("formatName=\"EXR\"}") == std::string::npos,
			"GUI authored image formats reject unknown extensions without substitution" );
		std::ifstream windowsLibraryProjectFile(repoRoot / "build" / "VS2022" /
			"Library" / "Library.vcxproj",std::ios::binary);
		const std::string windowsLibraryProject{
			std::istreambuf_iterator<char>(windowsLibraryProjectFile),
			std::istreambuf_iterator<char>() };
		const std::size_t releaseGroup = windowsLibraryProject.find(
			"<ItemDefinitionGroup Condition=\"'$(Configuration)|$(Platform)'=='Release|x64'\">");
		const std::size_t debugGroup = windowsLibraryProject.find(
			"<ItemDefinitionGroup Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\">",
			releaseGroup);
		Check( releaseGroup != std::string::npos && debugGroup != std::string::npos &&
			windowsLibraryProject.substr(releaseGroup,debugGroup-releaseGroup).find(
				"<Optimization>MaxSpeed</Optimization>") != std::string::npos,
			"Windows renderer-build O2 attestation is pinned by Release project flags" );
		std::ifstream windowsVideoHeaderFile(repoRoot / "build" / "VS2022" /
			"RISE-GUI" / "VideoEncoder.h",std::ios::binary);
		const std::string windowsVideoHeader{
			std::istreambuf_iterator<char>(windowsVideoHeaderFile),
			std::istreambuf_iterator<char>() };
		std::ifstream windowsVideoSourceFile(repoRoot / "build" / "VS2022" /
			"RISE-GUI" / "VideoEncoder.cpp",std::ios::binary);
		const std::string windowsVideoSource = withoutWhitespace(std::string(
			std::istreambuf_iterator<char>(windowsVideoSourceFile),
			std::istreambuf_iterator<char>()));
		Check( windowsVideoHeader.find("IFireRasterizerOutputRoute") !=
				std::string::npos &&
			windowsVideoSource.find("EncodeFrameStoreFileTransaction") !=
				std::string::npos &&
			windowsVideoSource.find("PublishFireFrameSequenceFileTransaction") !=
				std::string::npos &&
			windowsVideoSource.find(".rise-tmp.movie.") != std::string::npos,
			"Windows movies publish raw fire primaries and linked derivatives transactionally" );
		Check( windowsVideoSource.find("avcodec_find_encoder(AV_CODEC_ID_PRORES)") ==
				std::string::npos &&
			windowsVideoSource.find(
				"authoredCodecNegotiationAvailable(availableCodec,codec,fps,m_writerPath)") !=
				std::string::npos &&
			windowsVideoSource.find("avcodec_open2(context,codec,nullptr)") !=
				std::string::npos &&
			windowsVideoSource.find("avformat_write_header(format,&muxOptions)") !=
				std::string::npos &&
			windowsVideoSource.find("av_write_trailer(format)") !=
				std::string::npos &&
			windowsVideoSource.find("FireFrameSequenceEncoding::AppleProRes4444_10Bit") !=
				std::string::npos &&
			windowsVideoSource.find("FireFrameSequenceEncoding::HevcMain10_10Bit") !=
				std::string::npos,
			"Windows movie routes probe a closed sample through exact encoder and mux settings" );
		Check( windowsVideoSource.find("descriptor.codecImplementation.c_str()") !=
				std::string::npos &&
			windowsVideoSource.find("descriptor.conversionBrightness") !=
				std::string::npos &&
			windowsVideoSource.find("descriptor.conversionContrast") !=
				std::string::npos &&
			windowsVideoSource.find("descriptor.conversionSaturation") !=
				std::string::npos,
			"Windows movie writer consumes the shared encoding descriptor" );
		Check( windowsVideoHeader.find("m_primaryRouteAvailable") != std::string::npos &&
			windowsVideoHeader.find("m_derivativeAvailable") != std::string::npos &&
			windowsEngine.find("hevcEncoder->DerivativeAvailable()") != std::string::npos &&
			windowsEngine.find("if(!hevcEncoder||!hevcEncoder->wroteOutput())") !=
				std::string::npos &&
			windowsVideoSource.find("authoredencoderunavailableatpreflight") !=
				std::string::npos,
			"Windows fire movies separate raw-primary viability from optional negotiated derivatives" );
		Check( windowsVideoSource.find("rgbaData(static_cast<size_t>(m_width)*m_height*4u,uint16_t(0))") !=
				std::string::npos &&
			windowsVideoSource.find("for(inty=0;y<sourceHeight;++y)") !=
				std::string::npos &&
			windowsVideoSource.find("for(intx=0;x<sourceWidth;++x)") !=
				std::string::npos,
			"Windows movie padding clears odd-size borders and never reads beyond the source image" );
		Check( windowsVideoSource.find("if(!encodeFrame(rgbaData.data(),m_width,m_height,frame))") !=
				std::string::npos &&
			windowsVideoSource.find("constintwriteResult=av_interleaved_write_frame") !=
				std::string::npos &&
			windowsVideoSource.find("constbooltrailerWritten=flushed&&av_write_trailer(m_formatCtx)>=0;") !=
				std::string::npos,
			"Windows movie success requires frame, packet, flush, and trailer completion" );
		Check( windowsVideoSource.find("avformat_open_input(&rawFormat") !=
				std::string::npos &&
			windowsVideoSource.find("avcodec_find_decoder(expectedCodec)") !=
				std::string::npos &&
			windowsVideoSource.find("av_read_frame(format.get(),packet.get())") !=
				std::string::npos &&
			windowsVideoSource.find("avcodec_receive_frame(codec.get(),frame.get())") !=
				std::string::npos &&
			windowsVideoSource.find("decoded!=frames.size()") != std::string::npos,
			"Windows movie publication decodes and counts the finalized frame sequence" );
		Check( windowsVideoSource.find(
				"validateClosedMovieArtifact(probePath,descriptorEncoding(encoding)") !=
				std::string::npos &&
			windowsVideoSource.find("frames[decoded].frameIndex") != std::string::npos &&
			windowsVideoSource.find("AV_FRAME_DATA_MASTERING_DISPLAY_METADATA") !=
				std::string::npos &&
			windowsVideoSource.find("AV_FRAME_DATA_CONTENT_LIGHT_LEVEL") !=
				std::string::npos &&
			windowsVideoSource.find("masteringMetadataSeen") != std::string::npos &&
			windowsVideoSource.find("contentLightMetadataSeen") != std::string::npos,
			"Windows movie preflight binds frame indices and exact HDR metadata through decode" );

		std::ifstream movieFile(repoRoot / "build" / "XCode" / "rise" /
			"RISE-GUI" / "Bridge" / "MovieRasterizerOutput.mm",std::ios::binary);
		std::string movieSource{
			std::istreambuf_iterator<char>(movieFile),std::istreambuf_iterator<char>() };
		std::ifstream bridgeFile(repoRoot / "build" / "XCode" / "rise" /
			"RISE-GUI" / "Bridge" / "RISEBridge.mm",std::ios::binary);
		std::string bridgeSource{
			std::istreambuf_iterator<char>(bridgeFile),std::istreambuf_iterator<char>() };
		Check( movieSource.find("failMovieDerivative") != std::string::npos &&
			movieSource.find("finalized fire frame primaries remain valid") !=
				std::string::npos &&
			bridgeSource.find("HasFinalizedFirePrimaries") != std::string::npos,
			"macOS movie derivative failure preserves finalized fire frame primaries" );
		Check( movieSource.find("ProbeMovieDerivativeAvailability") != std::string::npos &&
			movieSource.find("canApplyOutputSettings") != std::string::npos &&
			movieSource.find("startWriting") != std::string::npos &&
			movieSource.find("CVPixelBufferPoolCreatePixelBuffer") != std::string::npos &&
			movieSource.find("appendPixelBuffer:buffer") != std::string::npos &&
			movieSource.find("finishWritingWithCompletionHandler") != std::string::npos &&
			movieSource.find("AVAssetWriterStatusCompleted") != std::string::npos &&
			movieSource.find("_routeAvailable = _primaryEncoder != nullptr && probeCreated") !=
				std::string::npos &&
			movieSource.find("_derivativeAvailable = probeCreated &&") !=
				std::string::npos,
			"macOS fire movies probe a closed sample while preserving the FP32 primary route" );
		Check( movieSource.find("MovieEncodingDescriptorSupported") != std::string::npos &&
			movieSource.find("_encodingDescriptor.expectsMediaDataInRealTime") !=
				std::string::npos &&
			movieSource.find("MovieVideoSettings(_encodingDescriptor") !=
				std::string::npos,
			"macOS movie writer consumes the shared encoding descriptor" );
		Check( movieSource.find("AVAssetReaderTrackOutput") != std::string::npos &&
			movieSource.find("copyNextSampleBuffer") != std::string::npos &&
			movieSource.find("CMTimeCompare(actualTime,expectedTime)") !=
				std::string::npos &&
			movieSource.find("reader.status != AVAssetReaderStatusCompleted") !=
				std::string::npos &&
			movieSource.find("decoded != frames.size()") != std::string::npos,
			"macOS movie publication decodes and counts the finalized frame sequence" );
		Check( movieSource.find("kCMFormatDescriptionExtension_BitsPerComponent") !=
				std::string::npos &&
			movieSource.find("kCMFormatDescriptionExtension_Depth") != std::string::npos &&
			movieSource.find("kCMFormatDescriptionExtension_ContainsAlphaChannel") !=
				std::string::npos &&
			movieSource.find("kCVPixelFormatType_64ARGB") != std::string::npos &&
			movieSource.find("CMTimeMake(frames[decoded].frameIndex,framesPerSecond)") !=
				std::string::npos &&
			movieSource.find("ValidateClosedMovieArtifact([writerPath UTF8String]") !=
				std::string::npos,
			"macOS movie preflight validates native depth, alpha, and exact linked timestamps" );
		const std::string compactBridge = withoutWhitespace(bridgeSource);
		Check( compactBridge.find(
			"ProductionRenderLeasepublicationLease(_productionRenderActive);") !=
				std::string::npos &&
			compactBridge.find("if(!publicationLease.Acquired())returnNO;") !=
				std::string::npos &&
			compactBridge.find("ProductionRenderLeaserenderLease(_productionRenderActive);") !=
				std::string::npos,
			"macOS SaveAs and production rendering hold one exclusive publication lease" );
		Check( movieSource.find("OutputPreDenoisedImage") != std::string::npos &&
			movieSource.find("outputFrame(pImage, frame, true, false)") !=
				std::string::npos &&
			movieSource.find("OutputDenoisedImage") != std::string::npos &&
			movieSource.find("outputFrame(pImage, frame, false, true)") !=
				std::string::npos &&
			movieSource.find("movie derivative has no matching raw primary") !=
				std::string::npos,
			"OIDN movie output archives raw fire primaries and uses denoised display derivatives" );
		const std::size_t derivativeDisabled = movieSource.find(
			"if (!writeDerivative || _derivativeFailed) return;");
		const std::size_t derivativeLinkage = movieSource.find(
			"movie derivative has no matching raw primary");
		Check( derivativeDisabled != std::string::npos &&
			derivativeLinkage != std::string::npos &&
			derivativeDisabled < derivativeLinkage,
			"a failed movie derivative cannot block later raw fire primaries" );
		Check( movieSource.find("PublishUnprovenancedFileTransaction") !=
				std::string::npos,
			"nonfire movie publication transactionally retires stale fire sidecars" );
		Check( movieSource.find("evaluated_camera_states") != std::string::npos &&
			movieSource.find("lhsStaticConfig != rhsStaticConfig") !=
				std::string::npos &&
			movieSource.find("_fireMetadata = metadata") != std::string::npos,
			"movie provenance permits only evaluated-camera config growth and finalizes the complete state table" );
	}

	// FIRE_OUTPUT_PROVENANCE_PIN_V1 P-3 parameter-surface ratchet.  The
	// expected member names are derived from the structs themselves: a new
	// render-affecting field fails until BuildResolvedRenderConfig consumes it.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& path ) {
			std::ifstream input(path,std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(input),
				std::istreambuf_iterator<char>());
		};
		const std::string unixTestRunner = slurp(repoRoot/"run_all_tests.sh");
		const std::string windowsTestRunner = slurp(repoRoot/"run_all_tests.ps1");
		const std::string unixExtendedRunner = slurp(
			repoRoot/"run_extended_tests.sh");
		const std::string windowsExtendedRunner = slurp(
			repoRoot/"run_extended_tests.ps1");
		const std::string windowsTestCmake = slurp(
			repoRoot/"build"/"cmake"/"rise-tests"/"CMakeLists.txt");
		const std::string testReadme = slurp(repoRoot/"tests"/"README.md");
		const std::string iorStackTest = slurp(repoRoot/"tests"/"IORStackTest.cpp");
		const std::string fileOutputTest = slurp(
			repoRoot/"tests"/"FileRasterizerOutputShimTest.cpp");
		Check(unixTestRunner.find("if [ \"$bulk_rc\" -eq 0 ]") !=
				std::string::npos &&
			unixTestRunner.find(
				"SKIP (current build failed; stale executable ignored)") !=
				std::string::npos &&
			windowsTestRunner.find("$failedBuildTargets = @{}") !=
				std::string::npos &&
			windowsTestRunner.find(
				"$failedBuildTargets.ContainsKey($name)") != std::string::npos &&
			windowsTestRunner.find(
				"--target $src.BaseName") != std::string::npos &&
			windowsTestRunner.find("Building RISE.lib") !=
				std::string::npos &&
			windowsTestRunner.find("& $msbuild $LibraryProject") !=
				std::string::npos &&
			windowsTestRunner.find("\"/p:SolutionDir=$SolutionDir\"") !=
				std::string::npos &&
			windowsTestRunner.find("& $msbuild $LibraryProject") <
				windowsTestRunner.find("& $cmake -S $CmakeSrcDir") &&
			windowsTestRunner.find("$skipped -ne 0 -or $found -ne $total") !=
				std::string::npos &&
			windowsTestRunner.find("$productionInputs = Get-ChildItem") !=
				std::string::npos &&
			windowsTestRunner.find("$latestProductionInput.LastWriteTime") !=
				std::string::npos &&
			unixTestRunner.find("[ \"$skipped\" -ne 0 ]") !=
				std::string::npos &&
			unixTestRunner.find("[ \"$found\" -ne \"$total\" ]") !=
				std::string::npos &&
			windowsTestCmake.find(
				"NOT EXISTS \"${RISE_LIB_RELEASE}\" AND NOT EXISTS \"${RISE_LIB_DEBUG}\"") !=
				std::string::npos &&
			windowsTestCmake.find("/UNDEBUG") != std::string::npos &&
			testReadme.find("do not rely on `assert(...)`") !=
				std::string::npos &&
			testReadme.find("representative fixed-seed Monte") !=
				std::string::npos &&
			testReadme.find("high-sample Phase-B mean-equality") !=
				std::string::npos,
			"test runners never execute stale binaries after a failed dependency-aware build" );
		const size_t unixValidateLog = unixTestRunner.find("validate_log_dir");
		const size_t unixDeleteLog = unixTestRunner.find("rm -rf \"$LOG_DIR\"");
		const size_t windowsValidateLog = windowsTestRunner.find(
			"Refusing unsafe test log directory");
		const size_t windowsDeleteLog = windowsTestRunner.find(
			"Remove-Item -Recurse -Force -LiteralPath $LogDir");
		Check(unixValidateLog != std::string::npos &&
			unixDeleteLog != std::string::npos && unixValidateLog < unixDeleteLog &&
			unixTestRunner.find("RISE_TEST_VALIDATE_LOG_DIR_ONLY") !=
				std::string::npos &&
			unixTestRunner.find("rise-tests-logs|rise-tests-logs-*") !=
				std::string::npos &&
			unixTestRunner.find(".rise-test-log-directory") !=
				std::string::npos &&
			windowsValidateLog != std::string::npos &&
			windowsDeleteLog != std::string::npos &&
			windowsValidateLog < windowsDeleteLog &&
			windowsTestRunner.find("Test-IsSameOrParent") != std::string::npos &&
			windowsTestRunner.find("ValidateLogDirOnly") != std::string::npos &&
			windowsTestRunner.find("$logLeaf -notlike 'rise-tests-logs-*'") !=
				std::string::npos &&
			windowsTestRunner.find(".rise-test-log-directory") !=
				std::string::npos,
			"test runners validate destructive log targets before removal" );
		Check(unixExtendedRunner.find("\"build-test/$name\"") !=
				std::string::npos &&
			unixExtendedRunner.find("failed to build current $name") !=
				std::string::npos &&
			windowsExtendedRunner.find("-BuildOnly -Filter $extendedTests") !=
				std::string::npos &&
			windowsExtendedRunner.find("Failed to build current extended-test binaries") !=
				std::string::npos,
			"extended fire experiments dependency-build their exact binaries before running" );
		Check(iorStackTest.find("\tassert(") == std::string::npos &&
			// Master's IORStackTest names its counter gFailCount; both spellings are accepted.
			(iorStackTest.find("return failCount == 0 ? 0 : 1;") != std::string::npos ||
			 iorStackTest.find("return gFailCount == 0 ? 0 : 1;") != std::string::npos),
			"IORStack runtime oracles remain active in Release builds" );
		Check(fileOutputTest.find("#if defined(_WIN32)") != std::string::npos &&
			fileOutputTest.find("physicalSegmentLength = 48u") !=
				std::string::npos &&
			fileOutputTest.find("const std::string longPattern(4096u,'x')") !=
				std::string::npos,
			"long filename logic stays unbounded while Windows physical writes stay MAX_PATH-safe" );
		const fs::path autoCoordinatorSurfaces[] = {
			repoRoot/"src"/"Library"/"Rendering"/"AutoRasterizer.h",
			repoRoot/"src"/"Library"/"Rendering"/"AutoRasterizer.cpp",
			repoRoot/"docs"/"AUTO_RASTERIZER_DESIGN.md",
			repoRoot/"docs"/"gui"/"APPROACHABILITY_FOUNDATION.md",
			repoRoot/"docs"/"gui"/"RENDER_COORDINATOR.md",
			repoRoot/"docs"/"gui"/"SPECTRAL_DIFFERENTIATORS.md"
		};
		for( const fs::path& surface : autoCoordinatorSurfaces ) {
			Check( slurp(surface).find("call_once") == std::string::npos,
				"Auto resolution documentation names the fail-closed coordinator: "+
				surface.filename().string() );
		}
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
		const std::string viewportSource = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"ViewportFrameStore.cpp");
		const std::string exposureSetter = braceBody(viewportSource,
			"void ViewportFrameStore::SetCameraExposureCompensationEV(");
		const std::string bindApply = braceBody(viewportSource,
			"void ViewportFrameStore::ApplyBindFrameStore(");
		const std::size_t exposureLock = exposureSetter.find(
			"std::unique_lock<std::shared_mutex> lock( chainMutex_ )");
		const std::size_t exposureWrite = exposureSetter.find("cameraExposureEV_ = ev");
		const std::size_t bindCommitLock = bindApply.find(
			"std::unique_lock<std::shared_mutex> lock( chainMutex_ )");
		const std::size_t bindExposureWrite = bindApply.find(
			"candidate.store->SetCameraExposureEV(");
		Check(exposureLock != std::string::npos && exposureWrite != std::string::npos &&
			exposureLock < exposureWrite && bindCommitLock != std::string::npos &&
			bindExposureWrite != std::string::npos && bindCommitLock < bindExposureWrite,
			"camera exposure publication is serialized with viewport binding" );
		const std::string windowsRenderHeader = slurp(
			repoRoot/"build"/"VS2022"/"RISE-GUI"/"RenderEngine.h");
		const std::string windowsRenderSource = slurp(
			repoRoot/"build"/"VS2022"/"RISE-GUI"/"RenderEngine.cpp");
		const std::string androidBridgeHeader = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"cpp"/"RiseBridge.h");
		std::string compactWindowsRenderHeader = windowsRenderHeader;
		compactWindowsRenderHeader.erase(std::remove_if(
			compactWindowsRenderHeader.begin(),compactWindowsRenderHeader.end(),
			[]( const char c ) {
				return std::isspace(static_cast<unsigned char>(c)) != 0;
			}),compactWindowsRenderHeader.end());
		std::string compactAndroidBridgeHeader = androidBridgeHeader;
		compactAndroidBridgeHeader.erase(std::remove_if(
			compactAndroidBridgeHeader.begin(),compactAndroidBridgeHeader.end(),
			[]( const char c ) {
				return std::isspace(static_cast<unsigned char>(c)) != 0;
			}),compactAndroidBridgeHeader.end());
		Check(compactWindowsRenderHeader.find("std::atomic<bool>m_sizeDetected") !=
				std::string::npos &&
			compactWindowsRenderHeader.find(
				"std::atomic<uint64_t>m_lastSeenGeneration{0};") !=
				std::string::npos &&
			compactAndroidBridgeHeader.find(
				"std::atomic<uint64_t>m_lastSeenGeneration{0};") !=
				std::string::npos,
			"Windows and Android callback/poll sentinels are atomic" );
		const std::string riseBridge = slurp(
			repoRoot/"build"/"XCode"/"rise"/"RISE-GUI"/"Bridge"/"RISEBridge.mm");
		const std::string riseBridgeHeader = slurp(
			repoRoot/"build"/"XCode"/"rise"/"RISE-GUI"/"Bridge"/"RISEBridge.h");
		const std::string riseViewportBridge = slurp(
			repoRoot/"build"/"XCode"/"rise"/"RISE-GUI"/"Bridge"/"RISEViewportBridge.mm");
		const std::string windowsViewportBridge = slurp(
			repoRoot/"build"/"VS2022"/"RISE-GUI"/"ViewportBridge.cpp");
		const std::string interactiveEditorPlan = slurp(
			repoRoot/"docs"/"INTERACTIVE_EDITOR_PLAN.md");
		const std::string crossPlatformArchitecture = slurp(
			repoRoot/"docs"/"gui"/"CROSS_PLATFORM_ARCHITECTURE.md");
		const std::string frameStoreAndroidContract = slurp(
			repoRoot/"docs"/"FRAMESTORE_DESIGN.md");
		const std::string sceneEditControllerHeader = slurp(
			repoRoot/"src"/"Library"/"SceneEditor"/"SceneEditController.h");
		const std::string renderViewModel = slurp(
			repoRoot/"build"/"XCode"/"rise"/"RISE-GUI"/"App"/"RenderViewModel.swift");
		const std::string metalEDRView = slurp(
			repoRoot/"build"/"XCode"/"rise"/"RISE-GUI"/"App"/"MetalEDRView.swift");
		const std::string androidBridgeSource = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"cpp"/"RiseBridge.cpp");
		const std::string androidNative = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"java"/"com"/"risegfx"/
			"android"/"nativebridge"/"RiseNative.kt");
		const std::string androidCallback = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"java"/"com"/"risegfx"/
			"android"/"nativebridge"/"RiseCallback.kt");
		const std::string androidRenderSmoke = slurp(
			repoRoot/"android"/"app"/"src"/"androidTest"/"java"/"com"/"risegfx"/
			"android"/"RenderSmokeTest.kt");
		const std::string androidRenderViewModel = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"java"/"com"/"risegfx"/
			"android"/"ui"/"RenderViewModel.kt");
		const std::string androidJni = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"cpp"/"rise_jni.cpp");
		const std::string androidRenderScreen = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"java"/"com"/"risegfx"/
			"android"/"ui"/"RenderScreen.kt");
		const std::string androidViewportPane = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"java"/"com"/"risegfx"/
			"android"/"ui"/"ViewportPane.kt");
		const std::string androidManifest = slurp(
			repoRoot/"android"/"app"/"src"/"main"/"AndroidManifest.xml");
		Check(riseBridge.find("production tile notifications never enter this helper") ==
				std::string::npos &&
			riseBridge.find("byte-for-byte at EV=0") == std::string::npos &&
			riseBridge.find("workers no longer call into the bridge") == std::string::npos &&
			riseBridge.find("workers no longer take it during their hot path") ==
				std::string::npos &&
			riseBridgeHeader.find("Workers fire NO synchronous bridge callbacks") ==
				std::string::npos &&
			renderViewModel.find("Timer is the sole driver") == std::string::npos,
			"GUI bridge comments retain the bounded worker tile-callback contract" );
		Check(riseBridgeHeader.find("Safe to call mid-render") == std::string::npos &&
			riseBridgeHeader.find("Active production renders reject Save As") !=
				std::string::npos,
			"macOS public Save As contract matches its production render lease" );
		Check(crossPlatformArchitecture.find(
				"## 2. Historical baseline (2026-06) & shipped shared-core update") !=
				std::string::npos &&
			crossPlatformArchitecture.find("SceneEditCategory_*` (0–12)") !=
				std::string::npos &&
			crossPlatformArchitecture.find("`AgentMcpAdapter`") !=
				std::string::npos &&
			crossPlatformArchitecture.find(
				"There is no MCP / LLM / agent / provider code") ==
				std::string::npos &&
			crossPlatformArchitecture.find(
				"`src/Library/Agent/` does not exist") == std::string::npos,
			"cross-platform architecture current-state inventory matches the shipped Agent core and C ABI" );
		Check(riseViewportBridge.find(
			"mFanoutVFS->BindFrameStore( framestore )") != std::string::npos &&
			riseBridge.find("deferred until L6e-3") == std::string::npos &&
			riseBridge.find("stays in INTERNAL-managed mode") == std::string::npos &&
			riseBridge.find("stack a redundant reference") == std::string::npos,
			"macOS interactive VFS and attachment comments match direct binding and output dedup" );
		Check(braceBody(androidBridgeSource,"RiseBridge::RiseBridge()").find(
			"ensureProductionVFSCreated();") != std::string::npos,
			"Android publishes its production VFS before UI polling can begin" );
		const std::string androidSnapshot = braceBody(
			androidBridgeSource,"RiseBridge::copyFramebufferSnapshot(");
		const std::string androidLoadAndRender = braceBody(
			androidRenderViewModel,"fun loadAndRender(");
		const std::string androidLoadScene = braceBody(
			androidBridgeSource,"bool RiseBridge::loadScene(");
		const std::string androidRasterize = braceBody(
			androidBridgeSource,"bool RiseBridge::rasterize(");
		const std::string androidSetCallback = braceBody(
			androidBridgeSource,"uint64_t RiseBridge::setCallback(");
		const std::string macViewportStop = braceBody(
			riseViewportBridge,"- (void)stop");
		const std::string macEDRClaim = braceBody(
			renderViewModel,"private func claimEDRPresentationOwnership(");
		const std::string macEDRRestart = braceBody(
			renderViewModel,"private func restartInteractiveAfterFinalProductionPoll(");
		const std::string androidClearCallback = braceBody(
			androidBridgeSource,"void RiseBridge::clearCallback(");
		const std::string androidProductionHandoff = braceBody(
			androidBridgeSource,"bool RiseBridge::prepareProductionRender(");
		const std::string androidProductionRender = braceBody(
			androidRenderViewModel,"suspend fun runProductionRenderInternal(");
		const std::string androidViewportScrub = braceBody(
			androidBridgeSource,"bool RiseBridge::viewportScrub(");
		const std::string androidExposure = braceBody(
			androidBridgeSource,"void RiseBridge::setViewExposureEV(");
		const std::string androidToneCurve = braceBody(
			androidBridgeSource,"void RiseBridge::setViewToneCurve(");
		const std::string androidAutoResolved = braceBody(
			androidBridgeSource,"std::string RiseBridge::autoResolvedIntegrator(");
		const std::string androidViewportPointer = braceBody(
			androidBridgeSource,"void RiseBridge::viewportPointerDown(");
		const std::string androidViewportProperty = braceBody(
			androidBridgeSource,"bool RiseBridge::viewportSetProperty(");
		const std::string androidCallbackSnapshot = braceBody(
			androidBridgeSource,"jobject RiseBridge::snapshotKotlinCallback(");
		Check(androidBridgeSource.find("NewDirectByteBuffer") == std::string::npos &&
			androidSnapshot.find("std::lock_guard<std::mutex> lock(m_fbMutex)") !=
				std::string::npos &&
			androidSnapshot.find("GetDirectBufferAddress") != std::string::npos &&
			androidSnapshot.find("std::memcpy(destinationBytes, m_framebuffer") !=
				std::string::npos &&
			androidNative.find("nativeCopyFramebuffer(destination: ByteBuffer)") !=
				std::string::npos &&
			androidRenderViewModel.find("ByteBuffer.allocateDirect") !=
				std::string::npos &&
			androidRenderSmoke.find("firstNonZeroByteIndex") != std::string::npos &&
			androidRenderSmoke.find(
				"secondBytes.put(knownNonZeroIndex, poisonByte)") != std::string::npos &&
			androidRenderSmoke.find("next.generation == fb.generation") !=
				std::string::npos,
			"Android framebuffer handoff copies a locked snapshot into Java-owned storage" );
		Check(androidNative.find("try-locks the scene lifecycle") !=
				std::string::npos &&
			androidNative.find("mutations return false or no-op immediately") !=
				std::string::npos &&
			androidRenderSmoke.find("val productionHandoff =") !=
				std::string::npos &&
			androidRenderSmoke.find(
				"RiseNative.nativePrepareProductionRender(0.75,callbackOwner)") !=
				std::string::npos &&
			androidRenderSmoke.find(
				"!RiseNative.nativeViewportIsRunning(callbackOwner)") != std::string::npos,
			"Android viewport mutations fail fast while production handoff drains and stops" );
		Check(androidLoadAndRender.find("if (renderJob?.isActive == true) return") !=
				std::string::npos &&
			androidLoadAndRender.find("renderJob?.cancel()") == std::string::npos &&
			androidRenderViewModel.find("finally {\n                stopRenderPolling()") !=
				std::string::npos &&
			androidRenderScreen.find("state !is RenderState.Loading") !=
				std::string::npos &&
			androidRenderScreen.find("state !is RenderState.Rendering") !=
				std::string::npos &&
			androidRenderScreen.find("state !is RenderState.Cancelling") !=
				std::string::npos &&
			androidRenderScreen.find("enabled = canSelectScene") !=
				std::string::npos,
			"Android serializes blocking JNI scene lifecycles and always stops render polls" );
		Check(androidLoadScene.find("lifecycleLock(m_sceneLifecycleMutex)") !=
				std::string::npos &&
			androidLoadScene.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidRasterize.find("lifecycleLock(m_sceneLifecycleMutex)") !=
				std::string::npos &&
			androidRasterize.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidSetCallback.find("lifecycleLock(m_sceneLifecycleMutex)") !=
				std::string::npos &&
			androidSetCallback.find(
				"requestGeneration <= m_latestKotlinCallbackRequest") !=
				std::string::npos &&
			androidSetCallback.find("stopViewportUnowned();") != std::string::npos &&
			androidSetCallback.find(
				"notifySceneReady(env,kotlinCallback,readyWidth,readyHeight)") !=
				std::string::npos &&
			androidClearCallback.find("m_kotlinCallbackOwner != ownerToken") !=
				std::string::npos &&
			androidClearCallback.find("stopViewportUnowned();") != std::string::npos &&
			androidRenderViewModel.find("callbackOwnerFuture.get()") !=
				std::string::npos &&
			androidRenderViewModel.find(
				"nativeSetCallback(this, callbackRequestGeneration)") !=
				std::string::npos &&
			androidRenderViewModel.find(
				"nativeLoadScene(scenePath, callbackOwner)") !=
				std::string::npos &&
			androidRenderViewModel.find("nativeRasterize(callbackOwner)") !=
				std::string::npos &&
			androidRenderViewModel.find("thenAcceptAsync") != std::string::npos &&
			androidRenderViewModel.find("nativeClearCallback(ownerToken)") !=
				std::string::npos &&
			androidRenderSmoke.find("requestBase + 2L") != std::string::npos &&
			androidRenderSmoke.find("requestBase + 1L") != std::string::npos &&
			androidRenderSmoke.find("delayedStaleOwner == 0L") !=
				std::string::npos &&
			androidRenderSmoke.find("replacementReady.await") !=
				std::string::npos &&
			androidRenderSmoke.find("replacementWidth.get() == fb.width") !=
				std::string::npos &&
			androidRenderSmoke.find(
				"firstNonZeroByteIndex(replacementBytes,fb.byteCount) >= 0") !=
				std::string::npos &&
			androidRenderSmoke.find(
				"nativeLoadScene(sceneFile.absolutePath, firstOwner)") !=
				std::string::npos &&
			androidManifest.find("android:launchMode=\"singleTask\"") !=
				std::string::npos,
			"Android callback handoff is newest-request-wins and lifecycle mutations are owner-checked" );
		const size_t firstMacStopInvalidation = macViewportStop.find(
			"invalidatePresentations();");
		const size_t secondMacStopInvalidation = firstMacStopInvalidation ==
			std::string::npos ? std::string::npos : macViewportStop.find(
				"invalidatePresentations();",firstMacStopInvalidation + 1);
		const size_t macStopJoin = macViewportStop.find(
			"RISE_API_SceneEditController_StopInteractive");
		Check(riseViewportBridge.find("void InvalidatePresentation()") !=
				std::string::npos &&
			firstMacStopInvalidation != std::string::npos &&
			secondMacStopInvalidation != std::string::npos &&
			macStopJoin != std::string::npos &&
			firstMacStopInvalidation < macStopJoin &&
			secondMacStopInvalidation > macStopJoin,
			"macOS stop retires queued preview presentations before and after joining the producer" );
		Check(metalEDRView.find("final class MetalEDRPresentationCoordinator") !=
				std::string::npos &&
			metalEDRView.find("func accepts(_ role: MetalEDRRendererRole") !=
				std::string::npos &&
			metalEDRView.find("present(expectedTicket: presentationTicket)") !=
				std::string::npos &&
			metalEDRView.find("drainCommittedPresentations") !=
				std::string::npos &&
			renderViewModel.find("claimEDRPresentationOwnership(.production)") !=
				std::string::npos &&
			renderViewModel.find("claimEDRPresentationOwnership(.interactive)") !=
				std::string::npos &&
			renderViewModel.find("interactiveEDRRenderer?.drainCommittedPresentations()") !=
				std::string::npos &&
			renderViewModel.find("productionEDRRenderer?.drainCommittedPresentations()") !=
				std::string::npos &&
			macEDRClaim.find("productionEDRRenderer?.present()") !=
				std::string::npos &&
			macEDRClaim.find("productionEDRRenderer?.drainCommittedPresentations()") !=
				std::string::npos &&
			macEDRClaim.rfind("interactiveEDRRenderer?.claimPresentationOwnership()") !=
				std::string::npos &&
			macEDRClaim.find("productionEDRRenderer?.present()") <
				macEDRClaim.find("productionEDRRenderer?.drainCommittedPresentations()") &&
			macEDRClaim.find("productionEDRRenderer?.drainCommittedPresentations()") <
				macEDRClaim.rfind("interactiveEDRRenderer?.claimPresentationOwnership()") &&
			macEDRRestart.find("bridgeRef.pollProductionVFS()") !=
				std::string::npos &&
			macEDRRestart.find("claimEDRPresentationOwnership(.interactive)") !=
				std::string::npos &&
			macEDRRestart.find("startSuppressingInitialRender()") !=
				std::string::npos &&
			macEDRRestart.find("bridgeRef.pollProductionVFS()") <
				macEDRRestart.find("claimEDRPresentationOwnership(.interactive)") &&
			macEDRRestart.find("claimEDRPresentationOwnership(.interactive)") <
				macEDRRestart.find("startSuppressingInitialRender()"),
			"macOS shared Metal layer epochs and drains old-role presentations at handoff" );
		Check(androidProductionHandoff.find(
				"std::lock_guard<std::mutex> lifecycleLock(m_sceneLifecycleMutex)") !=
				std::string::npos &&
			androidProductionHandoff.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidProductionHandoff.find(
				"RISE_API_SceneEditController_LastSceneTime") != std::string::npos &&
			androidProductionHandoff.find("if (m_viewportHasTimeEdit)") !=
				std::string::npos &&
			androidProductionHandoff.find("stopViewportUnowned();") !=
				std::string::npos &&
			androidProductionRender.find("withContext(Dispatchers.IO)") !=
				std::string::npos &&
			androidProductionRender.find("nativePrepareProductionRender(") !=
				std::string::npos &&
			androidProductionRender.find("_sceneTime.value = canonical") !=
				std::string::npos &&
			androidProductionRender.find("nativeViewportIsRunning(callbackOwner)") ==
				std::string::npos &&
			androidProductionRender.find("nativeViewportStop(callbackOwner)") ==
				std::string::npos &&
			androidNative.find("MUST run off the main thread") != std::string::npos &&
			androidNative.find("nativePrepareProductionRender(") != std::string::npos &&
			androidJni.find("JNIF(jobject, nativePrepareProductionRender)") !=
				std::string::npos &&
			androidViewportScrub.find("m_viewportHasTimeEdit = true;") !=
				std::string::npos &&
			androidRenderSmoke.find("nativeViewportUndo(callbackOwner)") !=
				std::string::npos &&
			androidRenderSmoke.find(
				"nativePrepareProductionRender(0.75,callbackOwner)") !=
				std::string::npos &&
			androidRenderSmoke.find("synchronizedFallback") !=
				std::string::npos &&
			androidRenderSmoke.find("repeatedHandoff?.sceneTime == 0.0") !=
				std::string::npos &&
			androidBridgeSource.find("viewportLastSceneTime") == std::string::npos &&
			androidNative.find("nativeViewportLastSceneTime") == std::string::npos,
			"Android production handoff atomically captures viewport time and stops off-main" );
		Check(androidAutoResolved.find("std::try_to_lock") !=
				std::string::npos &&
			androidAutoResolved.find("lifecycleLock.owns_lock()") !=
				std::string::npos &&
			androidAutoResolved.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidViewportPointer.find("std::try_to_lock") !=
				std::string::npos &&
			androidViewportPointer.find("lifecycleLock.owns_lock()") !=
				std::string::npos &&
			androidViewportPointer.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidViewportProperty.find("std::try_to_lock") !=
				std::string::npos &&
			androidViewportProperty.find("lifecycleLock.owns_lock()") !=
				std::string::npos &&
			androidViewportProperty.find("ownsCallback(ownerToken)") !=
				std::string::npos &&
			androidNative.find("nativeViewportPointerDown(x: Double, y: Double, ownerToken: Long)") !=
				std::string::npos &&
			androidNative.find("nativeViewportSetProperty(") != std::string::npos &&
			androidViewportPane.find("nativeViewportSetProperty(name,value,ownerToken)") !=
				std::string::npos &&
			androidRenderViewModel.find("nativeAutoResolvedIntegrator(callbackOwner)") !=
				std::string::npos &&
			androidRenderSmoke.find("nativeViewportSetSurfaceDimensions(") !=
				std::string::npos &&
			androidRenderSmoke.find("nativeAutoResolvedIntegrator(firstOwner)") !=
				std::string::npos,
			"Android post-render and viewport-controller access is fail-fast lifecycle-locked and owner-bound" );
		const char* const androidOwnerBoundMethods[] = {
			"autoResolvedIntegrator","autoResolveReason","scaleFilmToFit","startViewport",
			"stopViewport","isViewportRunning","hasLivePreview",
			"viewportSetTool","viewportCurrentTool",
			"viewportGetLastSubToolForCategory","viewportRefreshGizmoHandles",
			"viewportGizmoHandleCount","viewportGizmoHandle","viewportGizmoHandleAt",
			"viewportIsGizmoDragActive","viewportActiveGizmoKind",
			"viewportActiveGizmoAxis","viewportPointerDown","viewportPointerMove",
			"viewportPointerUp","viewportGetCameraDimensions",
			"viewportSetSurfaceDimensions","viewportGetAnimationOptions",
			"viewportScrubBegin","viewportScrub","viewportScrubEnd",
			"viewportBeginPropertyScrub","viewportEndPropertyScrub",
			"viewportUndo","viewportRedo",
			"viewportProductionRender","viewportRefreshProperties",
			"viewportPanelMode","viewportPanelHeader","viewportPropertyCount",
			"viewportPropertyName","viewportPropertyValue",
			"viewportPropertyDescription","viewportPropertyKind",
			"viewportPropertyEditable","viewportPropertyPresetCount",
			"viewportPropertyPresetLabel","viewportPropertyPresetValue",
			"viewportSetProperty","viewportCategoryEntityCount",
			"viewportCategoryEntityName","viewportCategoryActiveName",
			"viewportSelectionCategory","viewportSelectionName",
			"viewportSetSelection","viewportSceneEpoch"
		};
		for( const char* method : androidOwnerBoundMethods ) {
			const std::string body = braceBody(androidBridgeSource,
				std::string("RiseBridge::")+method+"(");
			Check(body.find("std::try_to_lock") !=
					std::string::npos &&
				body.find("lifecycleLock.owns_lock()") != std::string::npos &&
				body.find("ownsCallback(ownerToken)") != std::string::npos,
				(std::string("Android fail-fast owner/lifecycle gate covers ")+method).c_str());
		}
		const std::string refreshEffect =
			"LaunchedEffect(refreshTrigger,ownerToken,interactionEnabled)";
		Check(androidViewportPane.find(refreshEffect) != std::string::npos,
			"Android property refresh cancels when interaction is disabled" );
		Check(androidBridgeSource.find("IsCancelRequested at end-of-pass") ==
				std::string::npos &&
			androidBridgeSource.find("SetController(RISE::SceneEditController") ==
				std::string::npos &&
			riseViewportBridge.find("Used to query IsCancelRequested") ==
				std::string::npos &&
			windowsViewportBridge.find("Used to query IsCancelRequested") ==
				std::string::npos &&
			sceneEditControllerHeader.find("platform's preview sink") ==
				std::string::npos &&
			sceneEditControllerHeader.find("Viewport sinks deliberately publish") !=
				std::string::npos,
			"Viewport sinks publish useful cancelled partial frames without obsolete cancel guards" );
		Check(riseViewportBridge.find("not a half-rendered image") ==
				std::string::npos &&
			interactiveEditorPlan.find("suppressNextFrame()") == std::string::npos &&
			interactiveEditorPlan.find("viewportSuppressNextFrame") ==
				std::string::npos &&
			interactiveEditorPlan.find("startSuppressingInitialRender") !=
				std::string::npos &&
			interactiveEditorPlan.find("startViewport(suppressFirstFrame=true)") !=
				std::string::npos &&
			interactiveEditorPlan.find("unused dead code; left in place") ==
				std::string::npos &&
			androidNative.find("nativeViewportSuppressNextFrame") ==
				std::string::npos &&
			androidJni.find("nativeViewportSuppressNextFrame") ==
				std::string::npos &&
			androidBridgeSource.find("m_suppressNext") == std::string::npos &&
			androidBridgeSource.find("suppress-next guard") ==
				std::string::npos &&
			androidBridgeSource.find(
				"RISE_API_SceneEditController_StartSuppressingInitialRender") !=
				std::string::npos &&
			crossPlatformArchitecture.find(
				"controller construction can choose the source-level") !=
				std::string::npos &&
			crossPlatformArchitecture.find("the sink itself never drops a frame") !=
				std::string::npos,
			"Viewport restart and partial-frame design prose matches all three adapters" );
		Check(androidCallbackSnapshot.find("NewLocalRef(m_kotlinCallback)") !=
				std::string::npos &&
			androidBridgeSource.find("CallVoidMethod(m_kotlinCallback") ==
				std::string::npos &&
			androidCallback.find("MUST NOT call") != std::string::npos &&
			androidCallback.find("nativeOwnsCallback") != std::string::npos &&
			androidCallback.find("nativeCancel") != std::string::npos &&
			frameStoreAndroidContract.find(
				"releases the mutex before `CallVoidMethod`") !=
				std::string::npos &&
			frameStoreAndroidContract.find(
				"readers hold it across the `CallVoidMethod` call") ==
				std::string::npos &&
			androidRenderSmoke.find("callbackReentryCount.get() > 0") !=
				std::string::npos &&
			androidRenderViewModel.find("System.nanoTime().coerceAtLeast(1L)") !=
				std::string::npos &&
			androidRenderViewModel.find("callbackRequestCounter.getAndIncrement()") ==
				std::string::npos,
			"Android callback delivery is reentrant-safe and request generations remain process-monotonic" );
		Check(androidExposure.find("m_displaySource.load") !=
				std::string::npos &&
			androidExposure.find("m_viewportRunning.load") == std::string::npos &&
			androidExposure.find("onInteractiveVFSFrameComplete") !=
				std::string::npos &&
			androidToneCurve.find("m_displaySource.load") !=
				std::string::npos &&
			androidToneCurve.find("m_viewportRunning.load") == std::string::npos &&
			androidViewportPane.find("state !is RenderState.Loading") !=
				std::string::npos &&
			androidViewportPane.find("state !is RenderState.Rendering") !=
				std::string::npos &&
			androidViewportPane.find("state !is RenderState.Cancelling") !=
				std::string::npos,
			"Android transform refreshes preserve the active production display source" );
		Check(androidNative.find("nativeSetCallback] are cheap") == std::string::npos &&
			androidCallback.find("A tile has been written") == std::string::npos &&
			androidRenderViewModel.find("recomposes as tiles arrive") ==
				std::string::npos &&
			androidRenderSmoke.find("expected at least one tile callback") ==
				std::string::npos &&
			androidRenderSmoke.find("production refresh must cover the completed framebuffer") !=
				std::string::npos,
			"Android public and test contracts describe full-frame cadence invalidation" );
		Check(androidBridgeSource.find("onProductionVFSTileComplete") ==
				std::string::npos &&
			androidBridgeSource.find("halfOpenRoi") == std::string::npos &&
			androidBridgeHeader.find("onProductionVFSTileComplete") ==
				std::string::npos,
			"Android production display conversion is cadence-gated full-frame work" );
		Check(androidBridgeHeader.find("allocated once per scene") == std::string::npos &&
			androidBridgeHeader.find("RasterizerOutputImpl callback") == std::string::npos &&
			androidCallback.find("Fired once per scene") == std::string::npos,
			"Android framebuffer contracts describe adaptive VFS dimension changes" );
		Check(riseBridgeHeader.find("~10 ns") == std::string::npos &&
			riseBridgeHeader.find("~5 ms") == std::string::npos &&
			riseBridge.find("atomic, lock-free") == std::string::npos &&
			renderViewModel.find("atomic load + compare is ~10 ns") ==
				std::string::npos &&
			androidNative.find("~10 ns") == std::string::npos &&
			androidNative.find("~5 ms") == std::string::npos &&
			androidRenderViewModel.find("~10 ns") == std::string::npos &&
			androidBridgeHeader.find("lockless progressive-update poll") ==
				std::string::npos,
			"GUI polling contracts account for VFS snapshot contention and resolution-dependent cost" );
		Check(windowsRenderHeader.find("lockless progressive-update") ==
				std::string::npos &&
			windowsRenderSource.find("lockless progressive-update") ==
				std::string::npos &&
			windowsRenderSource.find("Lockless replacement") == std::string::npos,
			"Windows polling contract accounts for VFS chain snapshot contention" );
		Check(androidBridgeSource.find("Lockless replacement") ==
				std::string::npos,
			"Android polling contract accounts for VFS chain snapshot contention" );
		const std::string regionUpdate = braceBody(renderViewModel,"func updateOutput(");
		const std::string imageCoalescer = braceBody(
			renderViewModel,"final class CoalescedImageDelivery");
		const std::size_t firstRegionCopy = renderViewModel.find("buffer.updateOutput(");
		const std::size_t secondRegionCopy = renderViewModel.find(
			"buffer.updateOutput(",firstRegionCopy == std::string::npos ? 0u : firstRegionCopy+1u);
		const std::size_t firstCoalescedRequest = renderViewModel.find(
			"imageDelivery.request(buffer: buffer)");
		const std::size_t secondCoalescedRequest = renderViewModel.find(
			"imageDelivery.request(buffer: buffer)",
			firstCoalescedRequest == std::string::npos ? 0u : firstCoalescedRequest+1u);
		Check(!regionUpdate.empty() &&
			regionUpdate.find("Data(pixelBuffer)") == std::string::npos &&
			regionUpdate.find("NSImage(") == std::string::npos &&
			regionUpdate.find("lock.try()") != std::string::npos &&
			regionUpdate.find("isFullFrame") != std::string::npos &&
			imageCoalescer.find("imageQueue.asyncAfter") != std::string::npos &&
			imageCoalescer.find("buffer.makeImage()") != std::string::npos &&
			imageCoalescer.find("while true") == std::string::npos &&
			firstRegionCopy != std::string::npos && secondRegionCopy != std::string::npos &&
			firstCoalescedRequest != std::string::npos &&
			secondCoalescedRequest != std::string::npos,
			"worker tiles use nonblocking staging before cadence-limited image construction" );
		Check(metalEDRView.find("else if !stagingLock.try()") != std::string::npos &&
			metalEDRView.find("DispatchQueue.main.asyncAfter(deadline: .now() + 1.0 / 30.0)") !=
				std::string::npos,
			"HDR worker tiles skip staging contention and presentation is cadence-limited" );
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
		Check(viewTransformHeader.find("white balance) is a placeholder") == std::string::npos &&
			viewTransformHeader.find("Stage 2 (reserved)") == std::string::npos,
			"ViewTransform contract describes active white-balance application" );
		const std::string progressiveFilmHeader = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"ProgressiveFilm.h");
		const std::string targetFormatHeader = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"TargetFormat.h");
		const std::string frameStoreDesign = slurp(
			repoRoot/"docs"/"FRAMESTORE_DESIGN.md");
		const std::string renderObserverHeader = slurp(
			repoRoot/"src"/"Library"/"Interfaces"/"IRenderObserver.h");
		const std::string frameStoreHeader = slurp(
			repoRoot/"src"/"Library"/"Rendering"/"FrameStore.h");
		Check(viewTransformHeader.find("ROMM-linear pixel") == std::string::npos &&
			viewTransformHeader.find("ROMM → target") == std::string::npos &&
			progressiveFilmHeader.find("RISEPel ROMM RGB") == std::string::npos &&
			targetFormatHeader.find("ROMM→BT.2020") == std::string::npos &&
			frameStoreDesign.find("RISEPel, ROMM RGB linear") == std::string::npos &&
			frameStoreDesign.find("ROMM-linear pixel") == std::string::npos &&
			frameStoreDesign.find("matrix in ROMM") == std::string::npos &&
			frameStoreDesign.find("ROMM → target color space") == std::string::npos &&
			frameStoreDesign.find("native ROMM primaries") == std::string::npos &&
			targetFormatHeader.find("Bit-identical archival in ROMM primaries") ==
				std::string::npos,
			"output pipeline contracts name the Rec.709-linear RISEPel working space" );
		Check(frameStoreDesign.find("Concurrency model — tile seqlock") ==
				std::string::npos &&
			frameStoreDesign.find("The render thread never blocks on observer work") ==
				std::string::npos &&
			frameStoreDesign.find("without back-pressuring the render") ==
				std::string::npos &&
			frameStoreDesign.find("Reader spin-yield") == std::string::npos &&
			renderObserverHeader.find("the seqlock model") == std::string::npos &&
			frameStoreHeader.find("Observers MUST NOT throw") == std::string::npos &&
			// Master re-wrapped this comment ("Observer" / "failures are contained"), so match the wrap-safe tail.
			frameStoreHeader.find("failures are contained") !=
				std::string::npos,
			"FrameStore contracts describe shared tile locks and synchronous contained callbacks" );
		Check(frameEncoders.find("effectiveTransform.whiteBalance") != std::string::npos &&
			frameEncoders.find("toneCurveStrength > 0.0f") != std::string::npos,
			"LDR encoders consume white balance and tone-curve strength" );
		for( const std::string& member : allDataMembers(sequenceHeader,
			"struct FireFrameSequenceEncodingDescriptor",
			"FireFrameSequenceEncodingDescriptor") ) {
			Check( sequenceConfigWriter.find("descriptor."+member) != std::string::npos,
				"movie provenance consumes FireFrameSequenceEncodingDescriptor::"+member );
			Check( windowsMovieWriter.find("descriptor."+member) != std::string::npos,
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

		const std::string generator = slurp(
			repoRoot/"tools"/"generate_renderer_build_identity_header.py");
		const std::string makefile = slurp(repoRoot/"build"/"make"/"rise"/"Makefile");
		const std::string android = slurp(
			repoRoot/"build"/"cmake"/"rise-android"/"CMakeLists.txt");
		const std::string visualStudio = slurp(
			repoRoot/"build"/"VS2022"/"Library"/"Library.vcxproj");
		const std::string xcode = slurp(
			repoRoot/"build"/"XCode"/"rise"/"rise.xcodeproj"/"project.pbxproj");
		for( const char* option : { "--fp-contraction", "--optimization-mode", "--lto-mode" } ) {
			Check( generator.find(option) != std::string::npos &&
				makefile.find(option) != std::string::npos && android.find(option) != std::string::npos &&
				visualStudio.find(option) != std::string::npos && xcode.find(option) != std::string::npos,
				std::string("every build system pins renderer identity option ")+option );
		}
		Check( android.find("add_custom_target(rise_renderer_build_identity") != std::string::npos &&
			android.find("add_dependencies(rise rise_renderer_build_identity)") != std::string::npos &&
			jobSource.find("dladdr(reinterpret_cast<const void*>(&CurrentRendererBinaryPath)") !=
				std::string::npos && jobSource.find("\"android\"") != std::string::npos,
			"Android regenerates build identity per build and hashes the renderer-containing module" );
		Check( jobSource.find("apk_stored_entry_bytes") != std::string::npos &&
			jobSource.find("ReadLoadedBinaryIdentity(rendererBinaryPath") !=
				std::string::npos &&
			jobSource.find("loaded_elf_executable_segments") == std::string::npos &&
			jobSource.find("loaded_mach_header_and_executable_segments") ==
				std::string::npos &&
			jobSource.find("{\"z\",\"zlib\"}") != std::string::npos,
			"renderer identity hashes exact APK entries and Windows zlib basenames" );
		Check( visualStudio.find("<DisableFastUpToDateCheck>true</DisableFastUpToDateCheck>") !=
				std::string::npos &&
			visualStudio.find("generate_renderer_build_identity_header.py") !=
				std::string::npos,
			"Windows referenced-library builds always regenerate checkout-wide build identity" );
		for( const char* dependency : { "iex", "ilmthread", "imath", "oidn", "openexr",
			"openpgl", "png", "tiff", "zlib" } ) {
			Check( jobSource.find(std::string("{ \"")+dependency+"\", DependencyBuildIdentity") !=
				std::string::npos,
				std::string("renderer identity binds dependency ")+dependency );
		}
		for( const char* dependency : { "avcodec", "avfoundation", "avformat", "avutil",
			"swscale", "videotoolbox", "x265" } ) {
			Check( jobSource.find(std::string("{ \"")+dependency+
				"\", RuntimeDependencyBuildIdentity") != std::string::npos,
				std::string("renderer identity binds movie dependency ")+dependency );
		}
		Check( configWriter.find("typeid(*camera) == typeid(Implementation::PinholeCamera)") !=
				std::string::npos &&
			configWriter.find("camera && cameraKind.empty()") != std::string::npos &&
			configWriter.find("return false;") != std::string::npos &&
			configWriter.find("camera ? \"external\" : \"none\"") == std::string::npos,
			"unknown external cameras fail closed instead of sharing an empty projection identity" );
	}

	for( const std::string& o : undenoised ) {
		std::cout << "  capturing IRasterizerOutput sink with no `oidn_denoise FALSE` "
		          << "anywhere: " << o << std::endl;
	}
	Check( undenoised.empty(),
	       "every tests/*.cpp defining a capturing IRasterizerOutput sink sets "
	       "`oidn_denoise FALSE` somewhere (or opts out with an OIDN-DENOISED-OK comment)" );

	// ---- Start-screen starter-template sync (docs/gui/APPROACHABILITY_FOUNDATION.md)
	// The canonical scenes/Templates/empty_starter.RISEscene is copied into
	// each GUI build's resources (Mac: build/XCode/rise/RISE-GUI/Resources/).
	// The asset headers CLAIM a test keeps the copies identical -- this is
	// that test.  A one-sided edit would otherwise silently desync what the
	// create-with-agent path actually loads from what the repo documents.
	{
		const fs::path repoRoot = testsDir.parent_path();
		const fs::path canonical =
			repoRoot / "scenes" / "Templates" / "empty_starter.RISEscene";
		const fs::path macCopy = repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "Resources" / "empty_starter.RISEscene";
		const std::string canonicalBytes = SlurpFile( canonical );
		Check( !canonicalBytes.empty(),
		       "canonical starter template exists (scenes/Templates/empty_starter.RISEscene)" );
		const std::string macBytes = SlurpFile( macCopy );
		Check( !macBytes.empty(),
		       "Mac bundle copy of the starter template exists (RISE-GUI/Resources)" );
		Check( canonicalBytes == macBytes,
		       "starter-template copies are byte-identical (edit the canonical, re-copy to Resources)" );
	}

	// ---- Agent skills are bound to the INSTALL, not to the open scene ----
	// THE BUG THIS PINS.  AgentSession::SkillsRoot() resolves
	// $RISE_SKILLS_PATH -> $RISE_MEDIA_PATH + "skills/agent/" ->
	// "./skills/agent/".  Both GUIs re-point RISE_MEDIA_PATH on EVERY scene
	// load (walking up from the scene to the nearest global.options), so
	// before this fix the agent's skills were a property of whichever scene
	// was open: build one from scratch, or open one outside a RISE project
	// tree, and all seven skills vanished -- silently, because an empty
	// index also omits the entire skills section of the system prompt.
	// Each shell now sets tier 1 ONCE at startup from its OWN location.
	// This is a source-wiring guard (neither GUI compiles in this suite);
	// the resolution ladder itself is covered portably by AgentSkillsTest.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		const std::string macApp = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "RISEApp.swift" );
		const std::string macChat = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ChatViewModel.swift" );
		const std::string macProj = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "rise.xcodeproj" / "project.pbxproj" );
		const std::string winMain = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "main.cpp" );
		const std::string winChat = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.cpp" );

		// macOS: resolved from the app's own location, installed before
		// anything can load a scene, and NEVER derived from the media path.
		const size_t macInstallDecl = macApp.find( "enum SkillsRootBootstrap" );
		const size_t macInstallCall = macApp.find( "SkillsRootBootstrap.install()" );
		Check( macInstallDecl != std::string::npos
		       && macInstallCall != std::string::npos
		       && macInstallDecl < macInstallCall
		       && macApp.find( "setenv(\"RISE_SKILLS_PATH\", root, 1)" ) != std::string::npos
		       && macApp.find( "Bundle.main.resourceURL" ) != std::string::npos
		       && macApp.find( "Bundle.main.bundleURL" ) != std::string::npos,
		       "macOS resolves RISE_SKILLS_PATH from the app itself (bundle resource, "
		       "then a walk-up) and installs it at launch" );
		// The bundle-resource tier only exists if the skills are actually
		// COPIED into the .app -- a folder reference, so there is no second
		// copy of the markdown to drift out of sync.
		Check( macProj.find( "lastKnownFileType = folder; name = skills; path = ../../../skills;" )
		       != std::string::npos
		       && macProj.find( "/* skills in Resources */" ) != std::string::npos,
		       "the Xcode RISE-GUI target copies the repo's skills/ into the app bundle" );

		// Windows: the same anchor, from applicationDirPath (no bundle).
		// UNVERIFIED -- the Qt GUI does not compile in this environment.
		Check( winMain.find( "void installSkillsRoot()" ) != std::string::npos
		       && winMain.find( "installSkillsRoot();" ) != std::string::npos
		       && winMain.find( "RISE_SKILLS_PATH" ) != std::string::npos
		       && winMain.find( "QCoreApplication::applicationDirPath()" ) != std::string::npos,
		       "Windows resolves RISE_SKILLS_PATH from the executable and installs it at launch" );

		// AND AN EMPTY INDEX IS LOUD TO THE USER on both shells -- a
		// skill-less agent is a degraded product, not a neutral state.
		Check( macChat.find( "if indexText.isEmpty {" ) != std::string::npos
		       && macChat.find( "No scene-authoring skills are loaded" ) != std::string::npos
		       && macChat.find( "skillIndexNote(fromRpcResponse:" ) != std::string::npos,
		       "macOS surfaces an empty skill index to the user as a transcript notice" );
		Check( winChat.find( "m_skillIndexEmpty = index.isEmpty();" ) != std::string::npos
		       && winChat.find( "auto* noSkills = new QLabel(text);" ) != std::string::npos
		       && winChat.find( "m_transcriptLayout->addWidget(noSkills);" ) != std::string::npos
		       && winChat.find( "No scene-authoring skills are loaded" ) != std::string::npos,
		       "Windows surfaces an empty skill index to the user in the transcript" );
	}

	// ---- N-up shell preset parity (docs/gui/RENDER_MODES.md §7.2) ----
	// The preset is intentionally shell-owned, but it must not drift between
	// macOS and Windows: a typo is accepted only as a failed setter and then
	// retried forever, while a one-sided valid edit silently gives the two
	// desktop apps different first-reveal behavior.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		const std::string mac = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "MultiPaneViewport.swift" );
		const std::string win = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ViewportWidget.cpp" );
		const std::string design = slurp( repoRoot / "docs" / "gui" / "RENDER_MODES.md" );
		Check( mac.find( "[\"preview\", \"wireframe\", \"normals\", \"depth\"]" )
		       != std::string::npos,
		       "macOS N-up preset is exactly Preview/Wireframe/Normals/Depth" );
		Check( win.find( "{ \"preview\", \"wireframe\", \"normals\", \"depth\" }" )
		       != std::string::npos,
		       "Windows N-up preset is exactly Preview/Wireframe/Normals/Depth" );
		Check( design.find( "pane 1 = `wireframe`, pane 2 = `normals`, pane 3 =\n`depth`" )
		       != std::string::npos,
		       "RENDER_MODES documents the desktop preset exactly" );
	}

	// ---- Post-load timeline reveal parity ----
	// The timeline used to be constructed/hidden from a load-time-only flag.
	// Keep both desktop shells wired to their existing live-scene polls so an
	// agent insertion of the first keyframe reveals it without a scene reload.
	// This is deliberately a source-wiring guard: the portable runtime test in
	// SceneEditorAnimationFramesTest covers the mutex-safe live snapshot, while
	// the platform GUI builds type-check the code reached by these markers.
	{
		const fs::path repoRoot = testsDir.parent_path();
		auto slurp = []( const fs::path& f ) -> std::string { return SlurpFile( f ); };
		const std::string macModel = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "RenderViewModel.swift" );
		const std::string macChat = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ChatViewModel.swift" );
		const std::string macContent = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ContentView.swift" );
		const std::string macViewport = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "ViewportView.swift" );
		const std::string macTimeline = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "App" / "TimelineSlider.swift" );
		const std::string macBridge = slurp( repoRoot / "build" / "XCode" / "rise"
			/ "RISE-GUI" / "Bridge" / "RISEViewportBridge.mm" );
		const std::string win = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "MainWindow.cpp" );
		const std::string winHeader = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "MainWindow.h" );
		const std::string winChat = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.cpp" );
		const std::string winChatHeader = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ChatPanel.h" );
		const std::string winBridge = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ViewportBridge.cpp" );
		const std::string winTimeline = slurp( repoRoot / "build" / "VS2022"
			/ "RISE-GUI" / "ViewportTimeline.cpp" );
		const size_t winRangeBegin = winTimeline.find( "void ViewportTimeline::setRange" );
		const size_t winRangeEnd = winTimeline.find(
			"void ViewportTimeline::setAnimationFrameCount", winRangeBegin );
		const std::string winSetRange =
			( winRangeBegin != std::string::npos && winRangeEnd != std::string::npos )
			? winTimeline.substr( winRangeBegin, winRangeEnd - winRangeBegin )
			: std::string();
		Check( macModel.find( "RunLoop.main.add(timer, forMode: .common)" )
		       != std::string::npos
		       && macModel.find( "self.pollRefinementState(vb)" ) != std::string::npos
		       && macModel.find( "let liveAnimationPresence = vb.animationPresence" )
		       != std::string::npos
		       && macModel.find( "hasAnimation = liveHasAnimation" ) != std::string::npos
		       && macContent.find( "timelineVisible: viewModel.hasAnimation" )
		          != std::string::npos
		       && macContent.find( "timelineRange: viewModel.animationTimeStart...viewModel.animationTimeEnd" )
		          != std::string::npos
		       && macViewport.find( "range: timelineRange" ) != std::string::npos
		       && macBridge.find( "RISE_API_SceneEditController_GetHasAnimation(_controller, &hasAnimation)" )
		          != std::string::npos,
		       "post-load timeline reveal remains wired into the macOS live-scene poll" );
		Check( win.find( "connect(m_cstSyncTimer, &QTimer::timeout, this, &MainWindow::onCstSyncTick);" )
		       != std::string::npos
		       && win.find( "if (m_cstSyncTimer) m_cstSyncTimer->start();" )
		          != std::string::npos
		       && win.find( "const int animationPresence = m_viewportBridge->animationPresence();" )
		       != std::string::npos
		       && win.find( "m_viewportTimeline->setVisible(liveHasAnimation);" )
		          != std::string::npos
		       && winBridge.find( "RISE_API_SceneEditController_GetHasAnimation(m_controller, &hasAnimation)" )
		          != std::string::npos,
		       "post-load timeline reveal remains wired into the Windows live-scene poll" );
		Check( macModel.find( "if optionsChanged { stopPreviewPlay() }" )
		       != std::string::npos
		       && macModel.find( "reconcileSceneTime(to: clampedTime, using: vb)" )
		          != std::string::npos
		       && macModel.find( "if !optionsChanged || !manualTimelineScrubActive" )
		          != std::string::npos
		       && macViewport.find( "consumePreappliedSceneTime(newValue)" )
		          != std::string::npos
		       && macViewport.find( "endManualTimelineScrub(using: bridge)" )
		          != std::string::npos
		       && macTimeline.find( "onScrubMove(newTime)" ) != std::string::npos
		       && macTimeline.find( "onJump(t)" ) != std::string::npos,
		       "macOS live range changes stop stale playback and reconcile scene time" );
		const size_t macChatRenderFunction = macChat.find(
			"private func executeRenderToolCallAsync" );
		const size_t macChatRenderFinalize = macChat.find(
			"chatRenderWillSubmit()", macChatRenderFunction );
		const size_t macChatRenderSubmit = macChat.find(
			"vb.agentHandleToolCall(asyncLine, autonomy: pinnedAutonomy)",
			macChatRenderFinalize );
		Check( macChatRenderFunction != std::string::npos
		       && macChatRenderFinalize != std::string::npos
		       && macChatRenderSubmit != std::string::npos
		       && macChatRenderFinalize < macChatRenderSubmit
		       && macModel.find( "chat.chatRenderWillSubmit = { [weak self] in" )
		          != std::string::npos
		       && macModel.find( "self.stopPreviewPlay()" ) != std::string::npos
		       && macViewport.find( "viewModel.stopPreviewPlay()" ) != std::string::npos,
		       "macOS chat render stops timeline playback before controller submission" );
		Check( winSetRange.find( "stopPlayback();" ) != std::string::npos
		       && winSetRange.find( "if (m_scrubbing)" ) != std::string::npos
		       && winSetRange.find( "m_hasPendingRange = true;" ) != std::string::npos
		       && winTimeline.find( "applyPendingRange();" ) != std::string::npos
		       && winSetRange.find( "const double clampedTime = std::clamp(canonicalTime, m_minT, m_maxT);" )
		       != std::string::npos
		       && winSetRange.find( "jumpToTime(clampedTime);" ) != std::string::npos,
		       "Windows live range changes stop stale playback and reconcile scene time" );
		Check( win.find( "finalizeOpenTimelineInteraction();" ) != std::string::npos
		       && winTimeline.find( "void ViewportTimeline::finalizeOpenTimelineInteraction()" )
		          != std::string::npos
		       && winTimeline.find( "m_slider->setSliderDown(false);" ) != std::string::npos
		       && winTimeline.find( "emit scrubEnd();" ) != std::string::npos
		       && winTimeline.find( "m_hasPendingRange = false;" ) != std::string::npos,
		       "Windows timeline removal finalizes an open manual scrub" );
		const size_t chatRenderFinalize = winChat.find( "emit chatRenderWillSubmit();" );
		const size_t chatRenderSubmit = winChat.find(
			"m_bridge->agentHandleToolCall(asyncLine, pinnedAutonomy)",
			chatRenderFinalize );
		Check( chatRenderFinalize != std::string::npos
		       && chatRenderSubmit != std::string::npos
		       && chatRenderFinalize < chatRenderSubmit
		       && winChatHeader.find( "void chatRenderWillSubmit();" ) != std::string::npos
		       && win.find( "&ChatPanel::chatRenderWillSubmit" ) != std::string::npos
		       && win.find( "m_viewportTimeline->finalizeOpenTimelineInteraction();" )
		          != std::string::npos,
		       "Windows chat render finalizes timeline before controller submission" );
		Check( winChat.find(
			"if (m_stopRequested || !m_bridge || !m_sceneEditableExternal)" )
		       == std::string::npos
		       && winChat.find( "if (!m_renderCancellationDraining" )
		          != std::string::npos
		       && winChat.find( "&& (m_stopRequested || !m_sceneEditableExternal)" )
		          != std::string::npos,
		       "Windows chat render polls through its own occupancy gate" );
		const size_t winCancelRenderBegin = winChat.find(
			"void ChatPanel::cancelOutstandingRender()" );
		const size_t winCancelRenderEnd = winChat.find(
			"void ChatPanel::drainPendingToolCallsAsCancelled", winCancelRenderBegin );
		const std::string winCancelRender =
			( winCancelRenderBegin != std::string::npos
			  && winCancelRenderEnd != std::string::npos )
			? winChat.substr( winCancelRenderBegin,
			                  winCancelRenderEnd - winCancelRenderBegin )
			: std::string();
		Check( winCancelRender.find( "m_renderCancellationDraining = true;" )
		       != std::string::npos
		       && winCancelRender.find( "m_renderPollTimer->start();" )
		          != std::string::npos
		       && winCancelRender.find( "setOutstandingRenderJobId(0);" )
		          != std::string::npos
		       && winCancelRender.find( "if (!m_bridge)" )
		          < winCancelRender.find( "setOutstandingRenderJobId(0);" ),
		       "Windows chat render retains occupancy through cancellation drain" );

		// ---- Chat render session routing (fix round 2, P1-B) ----
		// WHY THIS IS GUARDED IN SOURCE.  `agentHandleLine` is the
		// ADMINISTRATIVE session; `agentHandleToolCall` is the
		// autonomy-selected session every OTHER chat tool call uses.  Both GUI
		// drivers used to submit and poll the chat `render` through
		// `agentHandleLine`, so -- back when the last-render PNG cache was
		// PER-SESSION -- the agent's render populated one session's cache and
		// its follow-up `read_image` read another's: byteLength 0, or the
		// stale objectmap left by query_object_at.  A model then re-rendered
		// for 3-9 turns trying to get pixels back, and in one observed run
		// judged a beauty render from a flat segmentation image.
		//
		// THE CACHE IS NO LONGER THE REASON (2026-07): the three in-app
		// sessions share ONE AgentImageCache, so the pixels line up whichever
		// of them rendered.  What still requires this routing is the state
		// deliberately NOT shared -- render_status / render_wait answer out of
		// the running session's own async-result record, so a poll on a
		// sibling returns completed:true with no `result` payload.  Same
		// markers, live rationale.
		//
		// The library-level AgentRenderAsyncTest "(img-cache)" and
		// "(shared-img-cache)" cases characterize the isolated default and
		// the opt-in sharing; both would still pass
		// if someone reverted this GUI routing entirely.  These markers are
		// what actually pin the routing.  Bodies are extracted by
		// find(begin_symbol)/find(next_symbol) so a marker cannot be
		// satisfied by an unrelated call elsewhere in the file.
		auto bodyBetween = []( const std::string& src, const char* begin,
		                       const char* next ) -> std::string {
			const size_t b = src.find( begin );
			if( b == std::string::npos ) return std::string();
			const size_t e = src.find( next, b );
			if( e == std::string::npos ) return std::string();
			return src.substr( b, e - b );
		};
		// Every render-lifecycle body must use the PINNED overload and must
		// contain NO `agentHandleLine` call at all.
		const std::string macRenderSubmitBody = bodyBetween( macChat,
			"private func executeRenderToolCallAsync", "private static func injectAsyncTrue" );
		Check( !macRenderSubmitBody.empty()
		       && macRenderSubmitBody.find( "vb.agentHandleToolCall(asyncLine, autonomy:" )
		          != std::string::npos
		       && macRenderSubmitBody.find( "vb.agentHandleToolCall(waitLine, autonomy:" )
		          != std::string::npos
		       && macRenderSubmitBody.find( "agentHandleLine" ) == std::string::npos,
		       "macOS chat render submit+poll run on the AUTONOMY-SELECTED session (agentHandleToolCall, pinned), "
		       "never the administrative agentHandleLine -- render_wait's `result` payload is PER-SESSION, so "
		       "splitting them again makes the poll complete with no result to report" );
		const std::string macRenderDrainBody = bodyBetween( macChat,
			"private func waitForChatRenderDrain(", "private func finishChatRenderOccupancy" );
		Check( !macRenderDrainBody.empty()
		       && macRenderDrainBody.find( "vb.agentHandleToolCall(waitLine, autonomy:" )
		          != std::string::npos
		       && macRenderDrainBody.find( "agentHandleLine" ) == std::string::npos,
		       "macOS chat render DRAIN poll stays on the pinned tool-call session (same per-session render_wait result reason)" );
		const std::string macRenderCancelBody = bodyBetween( macChat,
			"private func cancelAnyOutstandingChatRender()", "private func beginChatRenderDrain" );
		Check( !macRenderCancelBody.empty()
		       && macRenderCancelBody.find( "vb.agentHandleToolCall(line, autonomy:" )
		          != std::string::npos
		       && macRenderCancelBody.find( "agentHandleLine" ) == std::string::npos,
		       "macOS chat render CANCEL stays on the pinned tool-call session (same per-session render_wait result reason)" );
		const std::string winRenderSubmitBody = bodyBetween( winChat,
			"void ChatPanel::startAsyncRenderToolCall", "void ChatPanel::pollOutstandingRender()" );
		Check( !winRenderSubmitBody.empty()
		       && winRenderSubmitBody.find( "m_bridge->agentHandleToolCall(asyncLine, pinnedAutonomy)" )
		          != std::string::npos
		       && winRenderSubmitBody.find( "agentHandleLine" ) == std::string::npos,
		       "Windows chat render SUBMIT runs on the autonomy-selected session (agentHandleToolCall, pinned), "
		       "never the administrative agentHandleLine -- render_wait's `result` payload is PER-SESSION" );
		// Ends at foldInlineImageIntoRenderResult, which now sits between the
		// poll and the cancel -- so this span still means "the poll body".
		const std::string winRenderPollBody = bodyBetween( winChat,
			"void ChatPanel::pollOutstandingRender()",
			"QJsonObject ChatPanel::foldInlineImageIntoRenderResult" );
		Check( !winRenderPollBody.empty()
		       && winRenderPollBody.find( "m_bridge->agentHandleToolCall(" ) != std::string::npos
		       && winRenderPollBody.find( "agentHandleLine" ) == std::string::npos,
		       "Windows chat render POLL stays on the pinned tool-call session (same per-session render_wait result reason)" );
		Check( !winCancelRender.empty()
		       && winCancelRender.find( "m_bridge->agentHandleToolCall(" ) != std::string::npos
		       && winCancelRender.find( "agentHandleLine" ) == std::string::npos,
		       "Windows chat render CANCEL stays on the pinned tool-call session (same per-session render_wait result reason)" );
		// INVERSE regression: the ORDINARY (non-render) tool dispatch site
		// must keep using agentHandleToolCall too -- "fix" the routing by
		// moving everything to agentHandleLine and the split reappears from
		// the other direction.  A no-agentHandleLine assertion is NOT made
		// here: processNextToolCall / driveTurn carry the historical
		// explanation of the old split in a comment, deliberately.
		// ---- Shared image cache: WHO GETS THE HANDLE (2026-07) ----
		// The three IN-APP sessions share one AgentImageCache so a `render` on
		// any of them is readable by `read_image` on the others (this is what
		// closed the autonomy-flip residual).  The hosted loopback (MCP)
		// server's External session MUST NOT be in that group: a remote client
		// holding the bearer token would otherwise be able to read pixels the
		// user's own in-app render produced.  That isolation is no longer a
		// consequence of where the fields live -- it is purely a question of
		// which construction sites are passed the handle, which is exactly the
		// kind of property a source guard is for.
		//
		// Bodies extracted by symbol so a marker cannot be satisfied from an
		// unrelated part of the file.  Comment-stripped, so the prose above
		// each site cannot stand in for the argument itself.
		{
			auto countOccurrences = []( const std::string& hay, const char* needle ) -> int {
				int n = 0;
				const std::string pat( needle );
				for( size_t at = hay.find( pat ); at != std::string::npos;
				     at = hay.find( pat, at + pat.size() ) ) ++n;
				return n;
			};
			const std::string macBridgeCode = StripCommentsPreservingLayout( macBridge );
			const std::string winBridgeCode = StripCommentsPreservingLayout( winBridge );

			const std::string macInit = bodyBetween( macBridgeCode,
				"MakeSharedImageCache()", "- (NSString *)agentHandleLine:" );
			// The body STARTS at the MakeSharedImageCache() call, so the
			// anchor itself covers the declaration and the count below is the
			// three WrapJob call sites that consume it.
			Check( !macInit.empty()
			       && countOccurrences( macInit, "inAppImageCache" ) >= 3,
			       "macOS bridge: all THREE in-app sessions are constructed with the SAME "
			       "shared AgentImageCache handle" );

			const std::string macHosted = bodyBetween( macBridgeCode,
				"startAgentHostedServerWithLabel:", "- (void)stopAgentHostedServer" );
			Check( !macHosted.empty()
			       && macHosted.find( "WrapJob(pJob, RISE::Agent::AgentAuthority::External)" )
			          != std::string::npos
			       && macHosted.find( "inAppImageCache" ) == std::string::npos,
			       "macOS bridge: the HOSTED External session is constructed with NO image-cache "
			       "handle -- a remote MCP client must not be able to read in-app render pixels" );

			Check( winBridgeCode.find( "MakeSharedImageCache()" ) != std::string::npos
			       && countOccurrences( winBridgeCode, "inAppImageCache" ) >= 4,
			       "Windows bridge: all THREE in-app sessions share ONE AgentImageCache handle" );
		}

		// ---- read_schema batch-cap parity ---------------------------------
		// GROUND TRUTH IS THE CODE.  `read_schema`'s batch cap is one constant
		// (`kMaxBatch` in AgentRpc.cpp) restated in FIVE places a reader or a
		// model relies on: the wire doc (AgentRpc.h), the chat tool prose AND
		// its `keywords` parameter description (AgentChatCodecs.cpp), the MCP
		// parameter description (AgentMcpAdapter.cpp), and the system prompt
		// (AgentChatLoop.cpp).  Hand-maintaining five copies of a number is
		// exactly the drift the verb-set parity block above exists to stop, and
		// a stale copy here is a lie told to the model on every turn -- it would
		// spend a round trip discovering the real limit.
		//
		// So: parse the cap out of the code, then require every "at most <N>"
		// that sits near the word `keywords` in those files to BE that number.
		// The anchor is deliberately narrow (a specific phrase, in a window
		// around the parameter name) so unrelated prose with numbers in it is
		// invisible -- and the corollary, stated here because it is the
		// maintenance rule, is that a NEW restatement must use the "at most
		// <N>" phrasing near `keywords`, CONTIGUOUS within one string literal,
		// to buy coverage.  (A cap split across a literal boundary -- `"at most
		// " "24 ..."` -- reads fine to a model but is invisible to this scan;
		// one of the five was written that way and had to be reflowed.)
		{
			const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
			const std::string rpcCppSrc = slurp( agentDir / "AgentRpc.cpp" );
			const std::string capAnchor = "const std::size_t kMaxBatch = ";
			const size_t capAt = rpcCppSrc.find( capAnchor );
			std::string capDigits;
			if( capAt != std::string::npos ) {
				size_t d = capAt + capAnchor.size();
				while( d < rpcCppSrc.size() && isdigit( (unsigned char)rpcCppSrc[d] ) )
					capDigits += rpcCppSrc[d++];
			}
			Check( !capDigits.empty(),
			       "read_schema cap parity: parsed kMaxBatch out of AgentRpc.cpp (got \"" +
			       capDigits + "\")" );

			static const char* const kCapSurfaces[] = {
				"AgentRpc.h", "AgentChatCodecs.cpp", "AgentMcpAdapter.cpp", "AgentChatLoop.cpp" };
			const char* const kPhrase = "at most ";
			std::vector<std::string> capProblems;
			int capMentions = 0;
			for( const char* fname : kCapSurfaces ) {
				// Case-folded scan: a doc comment legitimately opens the
				// sentence with "At most 24 ...".  tolower does not touch the
				// digits, so offsets and the captured number are unaffected.
				std::string src = slurp( agentDir / fname );
				for( char& ch : src ) ch = (char)tolower( (unsigned char)ch );
				int inThisFile = 0;
				for( size_t p = src.find( kPhrase ); p != std::string::npos;
				     p = src.find( kPhrase, p + 1 ) ) {
					size_t d = p + std::strlen( kPhrase );
					std::string digits;
					while( d < src.size() && isdigit( (unsigned char)src[d] ) ) digits += src[d++];
					if( digits.empty() ) continue;
					// Only the mentions that are ABOUT this parameter.
					const size_t lo = p > 400 ? p - 400 : 0;
					const size_t hi = std::min( src.size(), p + 400 );
					if( src.substr( lo, hi - lo ).find( "keywords" ) == std::string::npos ) continue;
					++capMentions;
					++inThisFile;
					if( digits != capDigits ) {
						capProblems.push_back( std::string( fname ) + ": says \"at most " + digits +
							"\" near `keywords` but AgentRpc.cpp's kMaxBatch is " + capDigits );
					}
				}
				if( inThisFile == 0 ) {
					capProblems.push_back( std::string( fname ) +
						": states no \"at most <N>\" cap near `keywords` -- a surface that "
						"describes the batch form must state the limit, or the reader/model "
						"has to discover it by being refused" );
				}
			}
			for( const std::string& p : capProblems )
				std::cout << "  READ_SCHEMA CAP DRIFT: " << p << std::endl;
			Check( capProblems.empty() && capMentions >= 5,
			       "read_schema's batch cap is stated identically in every surface that "
			       "describes it, and equals AgentRpc.cpp's kMaxBatch (mentions checked: " +
			       std::to_string( capMentions ) + ")" );
		}

		// ---- R1c: agent rasterizer allowlist, surface parity --------------
		// GROUND TRUTH IS THE CODE.  The policy lives in two arrays in
		// AgentSession.cpp (kAgentAllowedRasterizers_ /
		// kAgentBlockedRasterizers_; the former ungated-utility set was retired
		// by legacy-deprecation Phase 1, 2026-10-09) and is
		// RESTATED, in prose, on the two hand-authored tool-description
		// surfaces a model actually reads: the shared chat tool defs
		// (AgentChatCodecs.cpp `kToolDefs`) and the MCP tools/list text
		// (AgentMcpAdapter.cpp).  Those two are written independently -- there
		// is no shared string -- so they drift silently, and a model told the
		// wrong allowlist burns a round trip discovering the real one, which
		// is precisely the failure the read_schema cap block above exists to
		// stop.  Neither surface is compiled against the arrays, so nothing
		// but this scan pins them.
		//
		// The rule: EVERY keyword in the allowed set and EVERY keyword in the
		// known-blocked set must appear verbatim in BOTH files.  Adding a
		// fifth allowed rasterizer, or blocking a newly added kind, therefore
		// cannot land without updating both surfaces.  The frozen legacy pixel
		// rasterizers are in the blocked set, so they are covered by the same
		// per-keyword rule.
		{
			const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
			const std::string sessionSrc = slurp( agentDir / "AgentSession.cpp" );

			// Pull the quoted keywords out of one of the policy arrays.
			auto arrayKeywords = [&]( const char* arrayName ) {
				std::vector<std::string> out;
				const std::string anchorDecl = std::string( "kAgent" ) + arrayName + "Rasterizers_[] = {";
				const size_t at = sessionSrc.find( anchorDecl );
				if( at == std::string::npos ) return out;
				const size_t end = sessionSrc.find( "};", at );
				if( end == std::string::npos ) return out;
				const std::string body = sessionSrc.substr( at + anchorDecl.size(),
				                                            end - ( at + anchorDecl.size() ) );
				for( size_t q = body.find( '"' ); q != std::string::npos; q = body.find( '"', q + 1 ) ) {
					const size_t q2 = body.find( '"', q + 1 );
					if( q2 == std::string::npos ) break;
					out.push_back( body.substr( q + 1, q2 - q - 1 ) );
					q = q2;
				}
				return out;
			};

			const std::vector<std::string> allowedKw = arrayKeywords( "Allowed" );
			const std::vector<std::string> blockedKw = arrayKeywords( "Blocked" );
			Check( allowedKw.size() == 4 && blockedKw.size() == 9 &&   // 9: + hyperspectral_radiometric_rasterizer (HyLIoS P6b)
			       sessionSrc.find( "kAgentUngatedUtilityRasterizers_[] = {" ) == std::string::npos,
			       "R1c allowlist parity: parsed the TWO policy arrays out of AgentSession.cpp, and the "
			       "retired ungated-utility array is gone "
			       "(allowed=" + std::to_string( allowedKw.size() ) +
			       ", blocked=" + std::to_string( blockedKw.size() ) + ")" );

			static const char* const kPolicySurfaces[] = { "AgentChatCodecs.cpp", "AgentMcpAdapter.cpp" };
			std::vector<std::string> policyProblems;
			for( const char* fname : kPolicySurfaces ) {
				const std::string src = slurp( agentDir / fname );
				for( const std::string& kw : allowedKw )
					if( src.find( kw ) == std::string::npos )
						policyProblems.push_back( std::string( fname ) + ": never names the ALLOWED "
							"rasterizer `" + kw + "` -- a model reading this surface cannot know it "
							"may select it" );
				for( const std::string& kw : blockedKw )
					if( src.find( kw ) == std::string::npos )
						policyProblems.push_back( std::string( fname ) + ": never names the BLOCKED "
							"rasterizer `" + kw + "` -- a model reading this surface will try it and "
							"be refused" );
			}
			for( const std::string& p : policyProblems )
				std::cout << "  R1C ALLOWLIST DRIFT: " << p << std::endl;
			Check( policyProblems.empty(),
			       "R1c: both hand-authored tool-description surfaces state the SAME rasterizer "
			       "allowlist AgentSession.cpp enforces" );
		}

		// ---- G2: build-plan gate, surface parity --------------------------
		// GROUND TRUTH IS THE CODE.  The closed `construction` enum lives in
		// AgentSession.cpp's kBuildPlanConstructionValues, and three facts about
		// the gate are RESTATED, in prose, on the two hand-authored surfaces a
		// model actually reads: the shared chat tool defs (AgentChatCodecs.cpp
		// `kToolDefs` -- the text sent with EVERY API call) and the MCP
		// tools/list description (AgentMcpAdapter.cpp).  They are written
		// independently, share no string, and are compiled against nothing, so
		// only this scan pins them.
		//
		// The three facts are load-bearing, not decoration.  (1) The ENUM: a
		// value outside it is a -32602, so a surface that omits a value costs
		// the model a round trip discovering it -- and a surface that omits the
		// enum entirely invites free text into the one required field.  (2)
		// NON-BINDING: if a model believes the declaration constrains its later
		// authoring, it will either under-declare defensively or refuse to
		// deviate -- both of which corrupt the measurement this gate exists to
		// produce.  (3) CAPPED AT 3 REFUSALS (2026-08-10 refuse-until-filed
		// redesign, superseding the original once-per-session design): the
		// refusal asserts the cap, so both surfaces must too, or the model is
		// reading two different contracts.
		//
		// This is the G1 review's finding generalized: a caveat present on the
		// MCP schema and absent from the chat codec is absent from the text
		// that ships with every API call.
		{
			const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
			const std::string sessionSrc = slurp( agentDir / "AgentSession.cpp" );

			std::vector<std::string> enumValues;
			{
				const std::string anchorDecl = "kBuildPlanConstructionValues[7] =";
				const size_t at = sessionSrc.find( anchorDecl );
				const size_t end = at == std::string::npos ? std::string::npos
				                                           : sessionSrc.find( "};", at );
				if( end != std::string::npos ) {
					const std::string body = sessionSrc.substr( at, end - at );
					for( size_t q = body.find( '"' ); q != std::string::npos; q = body.find( '"', q + 1 ) ) {
						const size_t q2 = body.find( '"', q + 1 );
						if( q2 == std::string::npos ) break;
						enumValues.push_back( body.substr( q + 1, q2 - q - 1 ) );
						q = q2;
					}
				}
			}
			// C3 (2026-08-18): SEVEN since `lathe` joined the enum next to
			// `sweep` -- bump this and the anchor above together whenever the
			// enum grows, since the anchor's `[N]` is what finds the array.
			Check( enumValues.size() == 7,
			       "G2 parity: parsed the closed construction enum out of AgentSession.cpp (got "
			       + std::to_string( enumValues.size() ) + ")" );

			// Doc 90 R4: the CLOSED SET of construction values whose declaration
			// summons an extra schema+worked-example block into the builder prompt
			// -- parsed straight from ComposeBuilderPrompt_'s own gate sites
			// (HasConstruction( "..." )) rather than hardcoded, so a fourth gate
			// appearing there makes THIS list grow with it instead of leaving the
			// two prose surfaces free to keep asserting a stale "only sweep/chain/
			// lathe summon..." sentence.  (The three occurrences also show up in
			// this function's own explanatory comments above each real gate, which
			// is harmless here -- they name the same three methods, so dedup still
			// lands on the same set.)
			std::vector<std::string> gatedMethods;
			{
				const std::string anchor = "HasConstruction( \"";
				for( std::size_t at = sessionSrc.find( anchor ); at != std::string::npos;
				     at = sessionSrc.find( anchor, at + anchor.size() ) ) {
					const std::size_t start = at + anchor.size();
					const std::size_t end = sessionSrc.find( '"', start );
					if( end == std::string::npos ) break;
					const std::string method = sessionSrc.substr( start, end - start );
					if( std::find( gatedMethods.begin(), gatedMethods.end(), method ) == gatedMethods.end() )
						gatedMethods.push_back( method );
				}
			}
			Check( gatedMethods.size() == 3,
			       "G2 parity: parsed exactly 3 distinct HasConstruction(...) gate names out of "
			       "AgentSession.cpp (got " + std::to_string( gatedMethods.size() ) + ") -- if a new "
			       "gate was intentionally added to ComposeBuilderPrompt_, the two prose surfaces' "
			       "\"only sweep/chain/lathe summon...\" sentence needs a matching update, and this "
			       "count should be bumped alongside it" );

			static const char* const kPlanSurfaces[] = { "AgentChatCodecs.cpp", "AgentMcpAdapter.cpp" };
			std::vector<std::string> planProblems;
			for( const char* fname : kPlanSurfaces ) {
				const std::string src = slurp( agentDir / fname );
				if( src.find( "file_build_plan" ) == std::string::npos ) {
					planProblems.push_back( std::string( fname ) + ": never mentions file_build_plan at all" );
					continue;
				}
				// A surface satisfies the ENUM half either MECHANICALLY (it
				// builds the list from kBuildPlanConstructionValues, so it
				// cannot drift) or by naming every value verbatim.  The MCP
				// adapter takes the first route and the chat codec -- whose
				// schemas are raw string literals, so it cannot -- takes the
				// second, with each value spelled inside an ESCAPED JSON
				// string (\"primitive\") in the C++ source.
				const bool derivesEnum = src.find( "kBuildPlanConstructionValues" ) != std::string::npos;
				if( !derivesEnum ) {
					for( const std::string& v : enumValues )
						if( src.find( "\\\"" + v + "\\\"" ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": never names the construction "
								"value `" + v + "` (and does not derive the list from "
								"kBuildPlanConstructionValues) -- a model reading this surface will not know "
								"it is legal, and any other value is a -32602" );
				}
				if( src.find( "NOT binding" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that the build plan "
						"is NOT binding -- a model that believes otherwise will under-declare or refuse "
						"to deviate, corrupting the measurement" );
				if( src.find( "up to 3 refusals" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that the gate refuses "
						"up to 3 times before it stops intercepting -- the refusal itself asserts the cap "
						"(2026-08-10 refuse-until-filed redesign), so this surface would be a second, "
						"different contract" );
				// G3a (2026-08-10): three MORE facts, load-bearing for the same
				// reason the G2 three are.  (4) `outline` is REQUIRED with no
				// opt-out -- a surface that presents it as optional turns the
				// whole slice off for whichever provider reads that surface,
				// silently and per-provider.  (5) The 3-POINT MINIMUM: fewer is
				// a -32602, so a surface that omits the floor costs a round
				// trip discovering it.  (6) `view` EXISTS and says what it
				// means -- it is optional, so a surface that never mentions it
				// leaves a model unable to declare a side or top sketch at all.
				if( src.find( "`outline` is REQUIRED per element" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that `outline` is "
						"REQUIRED per element -- the required-ness IS the G3a mechanism (design decision 2: "
						"strictly required, no opt-out value), so a surface that presents it as optional "
						"disables the slice for every model reading that surface" );
				if( src.find( "at least 3" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state the outline's "
						"3-point minimum -- fewer points is a -32602, so omitting the floor costs a "
						"round trip to discover" );
				if( src.find( "Which axis-aligned direction this outline is drawn from." ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not describe the optional "
						"`view` field -- a model reading this surface cannot declare a side or top "
						"sketch, and every outline is then read as a front elevation" );
				// G3b (2026-08-10): SIX MORE facts (NINE, with the three the
				// fix round adds at the end of this block), on the CONSUMING side of
				// the same artifact -- `render {isolate, target}`.  Same test,
				// same list, because the sketch and the comparison are one
				// mechanism: a surface that describes the filing but not the
				// consultation leaves the target filed and never used, which
				// is a named stop-rule condition in the design doc (sec 11).
				// Each entry below is a fact a model CANNOT recover by
				// experiment without burning a call, or one whose absence
				// makes it misread what it is looking at.
				if( src.find( "REQUIRES `isolate`" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that `target` "
						"REQUIRES `isolate` -- the pairing is a -32602, so a surface that omits it "
						"costs a round trip on the very first comparison" );
				if( src.find( "looking along -Z" ) == std::string::npos ||
				    src.find( "looking along -X" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state the AXIS-ALIGNED "
						"vantages front/side/top resolve to -- a silhouette is uninterpretable "
						"without knowing which direction produced it" );
				if( src.find( "measures SHAPE ONLY, not position and not size" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that the IoU is "
						"bbox-normalized and measures SHAPE only -- a model that reads it as a "
						"placement score will move objects to chase a number that cannot move" );
				if( src.find( "REPLACES the rendered frame" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that the "
						"comparison composite REPLACES the rendered frame as the call's image -- a "
						"model expecting its beauty frame back would misread the strip it gets" );
				if( src.find( "sketch-only" ) == std::string::npos ||
				    src.find( "silhouette-only" ) == std::string::npos ||
				    src.find( "RED" ) == std::string::npos || src.find( "CYAN" ) == std::string::npos ||
				    src.find( "WHITE" ) == std::string::npos || src.find( "BLACK" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not give the overlay tile's "
						"colour legend (sketch-only RED / silhouette-only CYAN / overlap WHITE / "
						"neither BLACK) -- the third tile is unreadable without it, and the composite "
						"is the whole point of the call" );
				if( src.find( "not scores: nothing is gated on them" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that nothing is "
						"gated on the comparison numbers -- a surface that leaves that open invites "
						"the model to optimize the metric, which is exactly the Goodhart failure the "
						"design forbids (sec 5.4/sec 8)" );
				// G3b fix-round (2026-08-10) FIX 2: THREE MORE, and they exist
				// because the drift ALREADY HAPPENED -- these three caveats
				// shipped in the MCP text and were missing from the chat
				// codec, the SECOND slice running in which the codec surface
				// lost caveats the MCP text carried (G1's bboxCoverage
				// upper-bound disclosure was the first).  Pinned on BOTH
				// surfaces so this particular drift cannot recur for these
				// facts.  Each is a MISREAD, not merely a gap:
				//   (7) the two area fractions are OF THE SHARED 256x256
				//       CANVAS while the neighbouring `isolate.bboxCoverage`
				//       is OF THE FRAME -- a model that conflates them reads
				//       a shape statistic as a framing statistic and reframes
				//       to chase it.
				//   (8)/(9) `silhouetteAspect` and `thinnestAxisRatio` are
				//       CONDITIONAL keys.  A surface that lists them as if
				//       always present teaches a model to expect a key that
				//       is legitimately absent, which reads as a broken
				//       result rather than as the documented "not measurable
				//       here" it actually is.
				if( src.find( "filled fraction OF THAT SHARED CANVAS" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that "
						"sketchAreaFraction/silhouetteAreaFraction are fractions of the SHARED 256x256 "
						"CANVAS rather than of the frame -- the neighbouring isolate.bboxCoverage IS a "
						"frame fraction, so an unqualified 'area fraction' here is actively misleading" );
				if( src.find( "OMITTED when no pixel of the object landed in the frame" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that "
						"`silhouetteAspect` is OMITTED when no pixel of the object landed in the frame "
						"-- it is a conditional key, and a surface that presents it as always-present "
						"makes a legitimate omission look like a broken result" );
				if( src.find( "is OMITTED when the bounding box is unusable" ) == std::string::npos )
					planProblems.push_back( std::string( fname ) + ": does not state that "
						"`thinnestAxisRatio` is OMITTED when the bounding box is unusable -- same "
						"conditional-key contract, same misread if it is presented as always-present" );
				// Doc 90 R4: the plan-slot guidance.  A model that declares
				// ["displaced","chain"] loses a slot to `displaced`, which
				// summons nothing -- exactly the blind spot the latest dragon
				// run exposed (sweep squeezed out, tail/neck unbuildable).  The
				// fix restates the guidance as the general, POSITIVE claim: name
				// every gated method (pinned against ComposeBuilderPrompt_'s own
				// HasConstruction(...) sites above, not hardcoded here) and every
				// non-gated enum value, so drift in either direction -- a new
				// gate the prose doesn't mention, or a value wrongly claimed to
				// summon something -- fails this check.
				if( src.find( "summon their chunk's schema" ) == std::string::npos ) {
					planProblems.push_back( std::string( fname ) + ": does not state which "
						"construction values summon a schema and worked example into the builder "
						"prompt -- a surface missing this teaches a model every method is equally "
						"free, which is the blind spot that squeezed `sweep` out of a "
						"`displaced`+`chain` plan" );
				}
				else {
					for( const std::string& m : gatedMethods )
						if( src.find( "`" + m + "`" ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": does not name `" + m +
								"` among the construction values that summon extra schema, though "
								"ComposeBuilderPrompt_ gates a schema+example block on "
								"HasConstruction( \"" + m + "\" )" );
					for( const std::string& v : enumValues ) {
						const bool gated = std::find( gatedMethods.begin(), gatedMethods.end(), v )
							!= gatedMethods.end();
						if( !gated && src.find( "`" + v + "`" ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": does not name `" + v +
								"` among the construction values that add nothing beyond the "
								"always-present basics, though it has no HasConstruction gate in "
								"ComposeBuilderPrompt_" );
					}
				}
			}
			// G3a: the parts cap is a real dispatcher rejection, and the chat
			// codec cannot derive it (its schemas are raw string literals), so
			// it spells the number.  Pin the literal against the header's
			// kBuildPlanMaxElements the same way the enum above is pinned against
			// kBuildPlanConstructionValues -- a bump on one side that silently
			// left the other behind would advertise a limit the dispatcher
			// does not enforce, or hide one it does.
			{
				const std::string headerSrc = slurp( agentDir / "AgentSession.h" );
				const std::string anchor = "kBuildPlanMaxElements = ";
				const size_t at = headerSrc.find( anchor );
				std::string maxParts;
				if( at != std::string::npos ) {
					size_t q = at + anchor.size();
					while( q < headerSrc.size() && std::isdigit( static_cast<unsigned char>( headerSrc[q] ) ) )
						maxParts += headerSrc[q++];
				}
				Check( !maxParts.empty(),
				       "G3a parity: parsed kBuildPlanMaxElements out of AgentSession.h" );
				if( !maxParts.empty() ) {
					const std::string codecSrc = slurp( agentDir / "AgentChatCodecs.cpp" );
					if( codecSrc.find( "\\\"maxItems\\\":" + maxParts ) == std::string::npos )
						planProblems.push_back( "AgentChatCodecs.cpp: its file_build_plan `elements` schema "
							"does not declare maxItems:" + maxParts + " -- the dispatcher rejects a longer "
							"list with -32602, so this surface would advertise a contract it does not have" );
					// The MCP adapter DERIVES the number from the constant, so
					// it cannot drift -- assert that it still does, rather
					// than grepping for a literal it deliberately lacks.
					const std::string mcpSrc = slurp( agentDir / "AgentMcpAdapter.cpp" );
					if( mcpSrc.find( "kBuildPlanMaxElements" ) == std::string::npos )
						planProblems.push_back( "AgentMcpAdapter.cpp: no longer derives its `parts` maxItems "
							"from kBuildPlanMaxElements" );
				}
			}
			// ---- Arc 77 Phase 2 (2026-08-11): the IMAGINE-SCENE surface pins.
			//
			// Same test, same problem list, same reason as the G2/G3a/G3b pins
			// above: `imagine_scene` and the render-time `sceneTarget` block it
			// switches on are ONE mechanism described by TWO hand-authored
			// surfaces, and a caveat that lands on only one of them silently
			// changes the mechanism for whichever transport reads the other.
			// The codec text is CANONICAL and the MCP text mirrors it (the
			// recorded drift-class fix); these pins are what make "mirrors"
			// checkable.
			//
			// MATCHED ON THE JOINED SOURCE, not the raw file.  Both surfaces
			// are C++ string literals wrapped across lines, and the two wrap
			// at different columns -- so a raw find() would pin the WRAPPING
			// rather than the sentence, and a harmless reflow would fail the
			// test while a real deletion could slip through a re-wrap.
			// Collapsing `" <ws> "` (adjacent-literal concatenation, the only
			// thing between the halves of a wrapped sentence) makes the pin
			// about the TEXT.
			{
				auto joinLiterals = []( const std::string& src ) {
					std::string out;
					out.reserve( src.size() );
					for( std::size_t i = 0; i < src.size(); ) {
						if( src[i] == '"' ) {
							std::size_t j = i + 1;
							while( j < src.size() &&
							       ( src[j] == ' ' || src[j] == '\t' || src[j] == '\n' || src[j] == '\r' ) )
								++j;
							if( j > i + 1 && j < src.size() && src[j] == '"' ) { i = j + 1; continue; }
						}
						out += src[i++];
					}
					return out;
				};

				struct Pin { const char* text; const char* why; };
				// Each entry is a fact a model CANNOT recover by experiment
				// without burning a provider round trip, or one whose absence
				// makes it misread what it is looking at.
				static const Pin kImaginePins[] = {
					{ "one image from exactly that text",
					  "does not state that the provider generates the image from the model's OWN "
					  "description verbatim -- the whole mechanism is that the model authors the "
					  "target, and a surface that leaves that vague invites a one-word prompt" },
					{ "`description` is REQUIRED",
					  "does not state that `description` is REQUIRED -- an empty/absent one is a "
					  "-32602, so omitting the requirement costs a round trip to discover" },
					{ "every full-frame production render",
					  "does not state WHERE the comparison lands -- the whole design decision is "
					  "that the target rides the surface models actually visit, and a model that "
					  "does not know renders carry it will never look for it" },
					{ "not an isolate or zoom render",
					  "does not state the exclusions (draft / mode: / isolate / zoom) -- those renders "
					  "carry NO comparison, and a model expecting one there reads its absence as "
					  "a broken result" },
					{ "in place of the rendered frame",
					  "does not state that the composite REPLACES the frame as the call's "
					  "image -- a model expecting its beauty frame back would misread the "
					  "picture it gets" },
					// ---- Phase 2b (2026-08-11).  Three pins that replace the
					// shared-canvas/RMSE ones: the mechanism no longer reports
					// any similarity number, the composite is now conditional
					// on asking for an image, and the render half of it is
					// size-guaranteed.  A surface that still promised an RMSE,
					// or left the size contract unstated, would describe a
					// mechanism this build does not have.
					{ "any such render you ask an image of shows",
					  "does not state that the composite rides only when the render asked for an "
					  "inline image -- Phase 2b sizes it by imageMaxEdge, so a model told the "
					  "picture arrives unconditionally would read its absence as a fault" },
					{ "exactly the size the frame alone would have been",
					  "does not state the size contract -- the measured Phase 2 failure was the "
					  "model seeing its own render at HALF width inside a strip, less resolution "
					  "to spot its own defects than with no target at all" },
					{ "there is deliberately no similarity number",
					  "does not state that there is NO score -- Phase 2 shipped an RMSE, a live "
					  "run showed it is a tone metric that drove emissive/power cranking to a "
					  "worse picture, and a surface that still advertises a number invites "
					  "exactly the chase that was removed (sec 5.4/sec 8)" },
					{ "nothing is gated on the target",
					  "does not state that nothing is gated on the target -- leaving that open "
					  "invites treating the imagined image as a reproduction spec, the Goodhart "
					  "failure the design forbids outright (sec 5.4/sec 8)" },
					{ "flat-shaded 3D-render style so it is something this renderer can actually approach",
					  "does not state that the generated image is requested in a simple "
					  "flat-shaded 3D-render style -- that host-side wrapper is why the target is "
					  "reachable at all, and a model that believes its description went verbatim "
					  "cannot reason about the picture it gets back" },
					{ "Calling it again replaces this session's scene target",
					  "does not state the re-imagine REPLACE semantics -- a model that believes "
					  "targets accumulate cannot reason about which one a render measured against" },
					{ "does not generate images",
					  "does not state the capability-conditional outcome -- on a provider without "
					  "image generation the call honestly refuses, and a surface that promises an "
					  "image unconditionally turns that honest answer into an apparent failure" }
				};

				// ---- S1 (2026-08-11): the STAGED BUILD PROTOCOL surface pins.
				//
				// Same test, same problem list, same reason: the protocol is ONE
				// mechanism described by TWO hand-authored surfaces, and a rule
				// that lands on only one of them silently changes what the model
				// on the other transport believes it may do.  These are the
				// clauses a model cannot work the protocol without -- what
				// filing starts, what is refused, what is NOT refused, and both
				// escapes.  Over-refusal is this design's stated failure mode,
				// so the "editable in every phase" clause is as load-bearing as
				// the refusal itself.
				{
					struct S1Pin { const char* text; const char* why; };
					static const S1Pin kS1Pins[] = {
						{ "finish_element",
						  "never mentions finish_element -- the verb that advances the protocol; a "
						  "model that cannot name it cannot leave the first element" },
						{ "reopen_element",
						  "never mentions reopen_element -- the ONLY escape from the compose "
						  "phase's creation refusal; omitting it strands the session" },
						{ "An edit aimed at a chunk recorded against a DIFFERENT element is refused",
						  "does not state the cross-element refusal -- a model that meets it "
						  "without having been told reads it as a bug, not a sequence" },
						// S1 fix-round (2026-08-11): the exempt set gained
						// Material and Painter (two elements sharing a skin
						// material or a fabric painter is ordinary authoring),
						// and the prose now also names rasterizer-output,
						// which the code always exempted but neither surface
						// mentioned.  The pin is the FULL list on purpose: a
						// surface that names half of it tells the model half
						// the truth about what it may touch.
						{ "and light, camera, film, rasterizer, rasterizer-output, material and "
						  "painter chunks, are editable in every phase",
						  "does not state what is NOT refused -- over-refusal is the failure mode "
						  "this design fears (sec 2.3); a model that believes lights are locked "
						  "cannot light its own isolated element, and one that believes materials "
						  "are locked cannot put the same skin on a head and a pair of hands" },
						{ "no piece has to become a chunk",
						  "does not state that the piece list is declarative -- a model that "
						  "believes pieces are gated will either under-declare defensively or "
						  "chase a chunk per piece, both of which corrupt the measurement" },
						{ "says nothing about what was built or how well",
						  "does not state that finish_element's piece report is a NAME check -- "
						  "presented as a verdict it becomes a score, which this arc forbids" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kS1Pins ) / sizeof( kS1Pins[0] ); ++k ) {
							if( joined.find( kS1Pins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kS1Pins[k].why );
						}
					}
				}

				// ---- S2 (2026-08-11): the CLEAN-ROOM CONSTRUCTION surface pins.
				//
				// Same test, same problem list, same reason as the S1 block
				// above: two hand-authored surfaces describe ONE mechanism, and
				// a clause on only one of them silently changes what the model
				// on the other transport believes.  These are the clauses a
				// model cannot work the clean room without -- that the builder
				// works at the ORIGIN (so the element must be placed
				// afterwards), that the name prefix is ENFORCED and never
				// silently repaired by renaming, that the height is a request
				// rather than a limit (or a model will chase a number nothing
				// is measuring against it), that exactly ONE repair retry runs,
				// that the hand-authoring refusal exists and what lifts it, and
				// that place_element's position is an OFFSET (the one sentence
				// that decides whether an element's internal arrangement
				// survives placement).
				{
					struct S2Pin { const char* text; const char* why; };
					static const S2Pin kS2Pins[] = {
						{ "build_element",
						  "never mentions build_element -- the verb the first-geometry refusal names; "
						  "a model that cannot name it cannot start an element" },
						{ "place_element",
						  "never mentions place_element -- an element built at the origin that is "
						  "never placed is the interpenetration this arc exists to fix" },
						{ "THE ELEMENT IS BUILT AT THE ORIGIN, NOT IN PLACE",
						  "does not state that the builder authors in a LOCAL frame -- a model that "
						  "expects world placement reads a correct element as a misplaced one" },
						{ "does not begin with the required prefix is rejected and is NOT renamed",
						  "does not state that the prefix check rejects rather than renames -- a "
						  "model told the harness will fix names will not write them" },
						{ "nothing is refused for missing it",
						  "does not state that `height` is a request, not a limit -- presented as a "
						  "gate it becomes a number to satisfy instead of a budget to build within" },
						{ "ONE repair retry runs automatically",
						  "does not state that the retry is automatic and singular -- a model that "
						  "believes it must retry by hand will spend turns re-issuing the call" },
						{ "while the active element has no chunk recorded against it",
						  "does not state WHEN hand-authored geometry is refused -- a refusal whose "
						  "condition is unstated reads as a bug, not a sequence" },
						{ "authoring geometry for it by hand is allowed and is never refused again",
						  "does not state what LIFTS the refusal -- construction through the clean "
						  "room, refinement by hand, is the whole rule and half of it is useless" },
						{ "is scaled, rotated and then added to it",
						  "does not state that place_element's position is an OFFSET composed with "
						  "each object's own -- a model that reads it as a replacement will collapse "
						  "its element onto one point" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kS2Pins ) / sizeof( kS2Pins[0] ); ++k ) {
							if( joined.find( kS2Pins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kS2Pins[k].why );
						}
					}
				}

				// ---- ARC 81 (2026-08-12): the CLEAN-ROOM LIGHTING surface pins.
				//
				// Same test, same problem list, same reason as the S1 and S2
				// blocks above.  These are the clauses a model cannot work
				// `light_scene` without -- and two of them are load-bearing in
				// a way the construction pins are not:
				//
				//   * THE PALETTE, and (ARC 81 FIX-ROUND, 2026-08-12) its
				//     PHYSICS ORDER.  Arc 81 shipped six kinds flat and neutral,
				//     and the first live run reached for ambient_light.  The
				//     house rule is area lights first, the analytic sky second,
				//     the zero-area kinds for special cases, and NO ambient light
				//     at all -- it is refused on every creating path.  A surface
				//     still presenting the six as equal options would contradict
				//     what the code does, which is the false-clause class this
				//     whole test family exists to stop.
				//   * THE NAMING CONTRACT.  build_element enforces an
				//     `<element>_` prefix; light_scene deliberately does not,
				//     because lights are scene-global and belong to no
				//     element.  A surface that leaves that unstated invites
				//     the model to assume its sibling's rule.
				{
					struct A81Pin { const char* text; const char* why; };
					static const A81Pin kA81Pins[] = {
						{ "light_scene",
						  "never mentions light_scene -- the verb the compose-phase light refusal "
						  "names; a model that cannot name it cannot light a composed scene" },
						{ "PALETTE LEADS WITH AREA LIGHTING",
						  "does not state that the palette LEADS WITH AREA LIGHTING -- the house rule "
						  "is that a scene's light sources are normally emitting surfaces, and a surface "
						  "that presents the kinds as a flat list of equals encodes the opposite" },
						{ "ambient_light is NOT offered and is REFUSED",
						  "does not state that ambient_light is REFUSED -- it is blocked on every path "
						  "that could create one, in every phase and with the build protocol off, and a "
						  "surface that leaves that unsaid lets a model spend a call discovering it" },
						{ "casts no shadow ray",
						  "states the ambient_light refusal without the FACT behind it -- no position, no "
						  "direction and no shadow ray, therefore no shadow and no falloff; a prohibition "
						  "with no reason reads as an arbitrary rule rather than as physics" },
						{ "zero-area idealizations",
						  "does not say what omni/spot/directional ARE -- stated without the zero-area "
						  "fact they read as peers of an emitting surface rather than as the special-case "
						  "idealizations they are" },
						{ "hosek_wilkie_skylight (a physically based analytic sun-and-sky)",
						  "does not name hosek_wilkie_skylight in the palette -- it is a physically based "
						  "sky model, it stays in the palette, and a model told the palette is "
						  "omni/spot/directional will use those three" },
						{ "emissive lambertian_luminaire_material",
						  "does not state how AREA lighting is spelled -- there is no `area_light` "
						  "chunk in this language, so a surface that omits the "
						  "object-wearing-an-emissive-material form makes area lights undiscoverable" },
						// ---- ARC 83 SLICE 3 (2026-08-12): the SCENE-LANGUAGE
						// pin.  docs/agentic-redesign/83-staged-construction-
						// plan.md sec 9 pre-committed that if the prompt-side
						// mechanisms failed the fix would move to the scene
						// language, and all three failed: palette order + sole
						// worked example, one completion per light, and
						// source-first enumeration each produced ZERO area
						// lights.  `rect_light` is the answer -- a
						// lighting-category chunk that IS an area light, which
						// the parser expands into the same four-chunk chain.  A
						// surface that still describes area lighting ONLY as
						// that chain describes the world as it was before this
						// slice, which is the false-clause class this test
						// family exists to stop.  The pin is the FACT that the
						// one-chunk form exists, not advice to use it.
						{ "A rectangular area light is ONE chunk, rect_light",
						  "does not name rect_light -- a rectangular area light is ONE chunk now, and "
						  "a surface that still presents area lighting only as a four-chunk chain "
						  "hides the one form a single reach can actually land on" },
						// ---- ARC 83 SLICE 4 (2026-08-12): the SOLID area light,
						// and the ZERO-AREA BUDGET.  Sec 11's first live
						// rect_light run wrote one area light and nine zero-area
						// ones: the panel form landed, but a glowing creature is
						// not a rectangle and there was no one-chunk solid to
						// reach for.  `shape_light` is that chunk, and the budget
						// is what makes reaching past it cost a turn.  Both pins
						// are FACTS about what the code does -- a surface that
						// omits shape_light hides the form, and a surface that
						// omits the budget lets a model meet an unannounced
						// refusal and read it as a broken harness.
						{ "A glowing SOLID is also ONE chunk, shape_light",
						  "does not name shape_light -- a glowing sphere, ellipsoid, box or cylinder "
						  "is ONE chunk now, and a surface that offers only the rectangular panel "
						  "leaves every non-rectangular emitter looking like a four-chunk job" },
						{ "a closed solid emits outward in every direction, so it needs no facing",
						  "states shape_light without the one fact that distinguishes it from "
						  "rect_light -- it has no `facing`, because a closed solid emits outward "
						  "everywhere; a model that assumes its sibling's parameter set writes a "
						  "line the parser rejects" },
						{ "Each request to insert one is refused once with the facts and the "
						  "alternatives",
						  "does not state the zero-area light CONFIRMATION -- every omni/spot/"
						  "directional creation request is refused once, and a model that meets that "
						  "refusal unannounced will read a documented policy as a broken harness" },
						{ "the identical request after that refusal is applied",
						  "states the zero-area budget without its ESCAPE -- the refusal is once per "
						  "request and the re-issue lands, and a model told only that it was refused "
						  "will either give up on a light it needs or spend turns arguing" },
						{ "THERE IS NO NAME PREFIX",
						  "does not state that light_scene has no prefix rule -- its sibling "
						  "build_element enforces one, and a model that assumes the same here will "
						  "write names to satisfy a check that does not exist" },
						{ "while light_scene has not run",
						  "does not state WHEN a hand-authored light is refused -- a refusal whose "
						  "condition is unstated reads as a bug, not a sequence" },
						{ "authoring lights by hand is allowed and is never refused again",
						  "does not state what LIFTS the refusal -- construction through the clean "
						  "room, refinement by hand, is the whole rule and half of it is useless" },
						{ "not affected by any of this",
						  "does not state the PIECES-phase seam -- arc 78 sec 2.3 deliberately "
						  "allows lights inside element windows, and a model told otherwise cannot "
						  "light a part in order to see it" },
						{ "ONE repair retry runs automatically",
						  "does not state that the retry is automatic and singular -- a model that "
						  "believes it must retry by hand will spend turns re-issuing the call" },
						{ "rendered ALONE at a small size",
						  "does not state HOW the per-light contribution is measured -- an "
						  "unexplained number beside a light name invites reading it as a score" },
						{ "do not sum to the all-lights frame",
						  "does not state that the solo figures are NOT additive -- a model that "
						  "believes they sum will read a correct measurement as a broken one" },
						// ---- ARC 82 CROSS-PROVIDER FOLLOW-UP (2026-08-12): the
						// VISIBILITY pin.  docs/agentic-redesign/82-population-arc.md
						// sec 8 -- gpt-5.6-terra copied the worked area-light example
						// three times and produced three glowing white slabs directly
						// in frame, because nothing on this surface said an emitting
						// object is a visible one.  This is a missing FACT, not a
						// missing instruction, so the pin checks the fact is stated
						// (an emissive object is rendered like any other and is
						// therefore both a light and a thing the picture shows), not
						// any should/prefer wording -- the advice-vocabulary ban
						// still applies to this entry.
						{ "it is both a light and a thing the picture shows",
						  "does not state that an area light is a VISIBLE object -- an emitting "
						  "object is rendered like any other object in the scene, and a surface "
						  "that leaves that unsaid lets a model copy the worked example into a "
						  "glowing panel sitting in the middle of the shot" },
						// ---- ARC 83 SLICE 2 (2026-08-12): the OWNER'S REDESIGN
						// pins.  docs/agentic-redesign/83-staged-construction-
						// plan.md sec 7 and its correction block.  Slice 1's
						// per-intent loop asked a cinematography question
						// ("what lighting intents does this scene need") whose
						// native vocabulary is key/fill/rim and it produced
						// ZERO area lights; the owner's question has THINGS as
						// answers.  A model told nothing about the two-step
						// shape reads a build-phase rejection (a second light
						// source rejected because a PRIOR completion already
						// enumerated a bounded list) as a harness bug rather
						// than as the documented contract it is.  Neither pin
						// is advice: both are what the harness does.
						{ "WHAT IN THIS WORLD PHYSICALLY EMITS LIGHT",
						  "does not state the question this call actually answers -- WHAT IN THIS "
						  "WORLD PHYSICALLY EMITS LIGHT -- a model told only 'design the lighting' "
						  "has no reason to expect its answer is enumerated as physical things "
						  "before anything is built" },
						{ "authors the chunks for ALL of those sources together in one further "
						  "request",
						  "does not state that the BUILD step authors every enumerated source "
						  "together in ONE request -- the one-light-per-answer cap arc 83 slice 1 "
						  "enforced is gone, and a model that still assumes it will split its own "
						  "answer across imagined separate requests" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kA81Pins ) / sizeof( kA81Pins[0] ); ++k ) {
							if( joined.find( kA81Pins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kA81Pins[k].why );
						}
					}

					// ARC 83 SLICE 2 PARITY: both surfaces state the source
					// budget as a LITERAL NUMBER (their text is hand-authored
					// prose, so neither can derive it), and the harness
					// enforces kLightSourceBudget.  Pin the literal against
					// the header the same way the build plan's maxItems is
					// pinned against kBuildPlanMaxElements -- a bump on one
					// side that left the other behind would advertise a
					// budget the enumeration does not have.
					{
						const std::string headerSrc = slurp( agentDir / "AgentSession.h" );
						const std::string anchor = "kLightSourceBudget = ";
						const size_t at = headerSrc.find( anchor );
						std::string budget;
						if( at != std::string::npos ) {
							size_t q = at + anchor.size();
							while( q < headerSrc.size() &&
							       std::isdigit( static_cast<unsigned char>( headerSrc[q] ) ) )
								budget += headerSrc[q++];
						}
						Check( !budget.empty(),
						       "A83 parity: parsed kLightSourceBudget out of AgentSession.h" );
						if( !budget.empty() ) {
							for( const char* fname : kPlanSurfaces ) {
								const std::string joined = joinLiterals( slurp( agentDir / fname ) );
								if( joined.find( "At most " + budget + " sources" ) == std::string::npos )
									planProblems.push_back( std::string( fname ) + ": does not state the "
										"light-source budget as `At most " + budget + " sources` -- the "
										"harness cuts a longer enumeration to that number, and a surface "
										"naming a different one (or none) advertises a contract the "
										"enumeration does not have" );
							}
						}
					}
					// ARC 83 SLICE 4 PARITY (2026-08-12, REMOVED 2026-08-13): the
					// budget-number parity pin that lived here checked both
					// tool-surface descriptions against `kZeroAreaLightSceneBudget`
					// in AgentSession.h.  The owner removed the free budget of 2
					// (docs/agentic-redesign/83-staged-construction-plan.md sec 13)
					// -- the confirmation now fires unconditionally, so there is no
					// number left to keep in parity.  The A81Pins block above still
					// pins the CONFIRMATION wording itself on both surfaces.
				}

				// ---- ARC 82 (2026-08-12): the CLEAN-ROOM POPULATION surface
				//      pins.  Two things a model cannot recover by experiment,
				//      and one it would mis-read without being told:
				//   * THE HARD CONTRACT.  populate_scene creates
				//     `standard_object` and NOTHING else, and only naming a
				//     geometry and a material that already exist.  Its sibling
				//     build_element creates whole elements from nothing; a
				//     model that assumes the same here writes a geometry chunk
				//     and gets it rejected.
				//   * THE GATE IS ON RENDER, and it fires ONCE.  Every other
				//     phase rule in this family refuses an EDIT; this one
				//     refuses a LOOK, which is alarming enough that a model
				//     told nothing would reasonably read it as a broken
				//     harness rather than as a sequence.  The one-shot and the
				//     pieces-phase seam are the two facts that make it safe to
				//     ignore, and both have to be stated.
				{
					struct A82Pin { const char* text; const char* why; };
					static const A82Pin kA82Pins[] = {
						{ "populate_scene",
						  "never mentions populate_scene -- the verb the compose-phase render "
						  "refusal names; a model that cannot name it cannot lift the refusal" },
						{ "IT CREATES standard_object CHUNKS AND NOTHING ELSE",
						  "does not state populate_scene's HARD CONTRACT -- its sibling "
						  "build_element creates whole elements from nothing, and a model that "
						  "assumes the same rule here writes geometry and gets it rejected" },
						{ "must name a geometry and a material THAT ALREADY EXIST",
						  "does not state that a placement must REFERENCE existing names -- a chunk "
						  "naming an unknown geometry or material is rejected, and a model told "
						  "nothing will invent names and spend the repair retry discovering it" },
						{ "Making new form is build_element's job, not this one's",
						  "does not say WHERE new form comes from -- a refusal that leaves a model "
						  "with nothing to do instead is a refusal it will spend turns arguing with" },
						{ "the first full-scene render is refused ONCE",
						  "does not state that the compose-phase render refusal fires exactly ONCE "
						  "-- every other rule in this family refuses repeatedly, and a model that "
						  "expects to be blind until it complies will behave very differently from "
						  "one that knows the next render proceeds regardless" },
						{ "renders in the pieces phase are never refused",
						  "does not state the PIECES-phase seam -- arc 78 sec 2.3's rule is that a "
						  "model must always be able to look at the part it is building, and a "
						  "model told a render can be refused will stop looking" },
						{ "ONE worked example, built from this scene's own geometry and material "
						  "names",
						  "does not state that the example is built from the LIVE scene -- a model "
						  "that thinks the example is illustrative will substitute names it "
						  "invented for ones that already work" },
						{ "the scene's object count before and after",
						  "does not state that the result reports the object count on both sides -- "
						  "the one number this pass exists to move, and a model that does not know "
						  "it is reported cannot read its own result" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kA82Pins ) / sizeof( kA82Pins[0] ); ++k ) {
							if( joined.find( kA82Pins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kA82Pins[k].why );
						}
					}
				}

				// ---- ARC 83 SLICE 5 (2026-08-13): the CLEAN-ROOM ENVIRONMENT
				//      surface pins.  Four things a model cannot recover by
				//      experiment, and each is a FACT about what the code does
				//      rather than advice about what to write:
				//   * THERE IS NO ENVIRONMENT CHUNK.  The dome is a painter,
				//     and a model that expects `environment { ... }` will
				//     spend its answer on a keyword this language does not
				//     have.
				//   * THE BINDING IS THE HARNESS'S, and it is positional --
				//     the LAST painter is the dome.  A model not told that
				//     cannot know which of its painters becomes the sky, and
				//     the one it meant might end up as the mask.
				//   * THE HARD CONTRACT, and its boundary case.  A backdrop
				//     plane is the obvious way to make a background and it is
				//     exactly what this pass refuses; a model told nothing
				//     writes one and loses a turn.
				//   * THE HOSEK DIVISION.  Two verbs can install a dome and
				//     the last one to derive wins, so which verb owns the sky
				//     has to be stated on both surfaces.
				{
					struct A83EnvPin { const char* text; const char* why; };
					static const A83EnvPin kA83EnvPins[] = {
						{ "environment_scene",
						  "never mentions environment_scene -- one of the two verbs the compose-phase "
						  "render checklist names; a model that cannot name it cannot lift the refusal" },
						{ "there is no environment chunk in this language",
						  "does not state that there IS no environment chunk -- the dome is a PAINTER, "
						  "and a model that assumes a dedicated keyword will spend its one answer on "
						  "syntax this parser does not have" },
						{ "the LAST painter the answer lands is bound as the scene's radiance map",
						  "does not state the BINDING CONTRACT -- which painter becomes the dome is "
						  "positional and decided by the harness, and a model that does not know it "
						  "cannot tell which of its painters will be the sky and which the mask" },
						{ "a backdrop plane or a sky dome built as a shape is FORM",
						  "does not state the boundary case this pass REFUSES -- a backdrop plane is "
						  "the obvious way to make a background, it is form rather than environment, "
						  "and a model told nothing writes one and loses a turn discovering it" },
						{ "hosek_wilkie_skylight is rejected because it is a light chunk",
						  "does not state WHICH verb owns the sun-and-sky -- two passes can install a "
						  "dome and the last one to derive wins, so a surface that leaves the division "
						  "unstated invites the scene to silently lose one of them" },
						{ "how this renderer spells fog, haze, underwater depth falloff and shafts of "
						  "light",
						  "does not say what the MEDIUM half is FOR -- `homogeneous_medium` plus "
						  "`global_medium` reads as bookkeeping unless a surface says those two chunks "
						  "are the fog, the haze and the visible shaft" },
						{ "the frame's TONAL DISTRIBUTION measured before and after",
						  "does not state that the result MEASURES the frame's tone on both sides -- "
						  "the one figure this slice moves, and a model that does not know it is "
						  "reported cannot read its own result" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kA83EnvPins ) / sizeof( kA83EnvPins[0] ); ++k ) {
							if( joined.find( kA83EnvPins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kA83EnvPins[k].why );
						}
					}
				}

				// ---- ARC 83 SLICE 6 (2026-08-13), EXTENDED BY THE 2026-08-14
				//      POSTSCRIPT: the CLEAN-ROOM FRAMING surface pins.  The
				//      framing verb's five unrecoverable facts:
				//   * WHAT IT RETURNS.  One camera and nothing else -- and
				//     `film` in particular is refused, which is surprising
				//     enough (it is where width and height live) that a model
				//     told nothing will try it.
				//   * PATCH-OR-REPLACE, and what an omitted parameter does.  A
				//     model that believes an omitted `fov` resets to a default
				//     will write every parameter defensively; one that knows it
				//     is preserved can make a one-line change.
				//   * THE MEASUREMENT.  Coverage before and after is what this
				//     slice moves, and it is reported.
				//   * THE FEWER-OBJECTS CASE.  A model that expects the harness
				//     to undo a close-up will not author one.
				//   * THE ORDERING (2026-08-14 postscript).  frame_scene is
				//     itself refused while populate_scene has not run -- a
				//     model that does not know this cannot tell why its OWN
				//     call to frame_scene came back refused, nor what to call
				//     first.
				{
					struct A83FramePin { const char* text; const char* why; };
					static const A83FramePin kA83FramePins[] = {
						{ "frame_scene",
						  "never mentions frame_scene -- the verb the compose-phase camera refusal "
						  "names; a model that cannot name it cannot lift the refusal" },
						{ "exactly ONE camera chunk is accepted",
						  "does not state that this pass authors exactly ONE camera -- a model that "
						  "writes two gets one of them rejected and has no way to know which" },
						{ "which is raster-size policy rather than framing",
						  "does not state that `film` is REFUSED and why -- width and height live "
						  "there, so a model reframing a shot will reach for it, and a refusal whose "
						  "reason is unstated reads as a broken harness" },
						{ "any parameter it leaves out keeps the value it has",
						  "does not state what an OMITTED parameter does on the patch path -- a model "
						  "that believes omission resets to a default will rewrite every parameter "
						  "defensively instead of making the one change it means" },
						{ "the previous camera chunk then removed, in that order so a failed insert "
						  "can never leave the scene with no camera",
						  "does not state the REPLACE mechanism or its ordering -- a model that "
						  "changes camera kind is entitled to know its old camera goes and that a "
						  "failure leaves the scene intact" },
						{ "how many objects covered at least one pixel on each side",
						  "does not state that object coverage is MEASURED before and after -- the one "
						  "number this slice moves, and a model that does not know it is reported "
						  "cannot read its own result" },
						{ "a closer view of fewer things is a framing decision, not an error",
						  "does not state that a reframe covering FEWER objects is reported and NOT "
						  "reverted -- a model that expects the harness to undo a deliberate close-up "
						  "will not author one" },
						{ "frame_scene frames what the scene CONTAINS, and in the COMPOSE phase, while "
						  "populate_scene has not yet reached the provider, frame_scene is refused ONCE "
						  "and names populate_scene",
						  "does not state that frame_scene ITSELF is refused while populate_scene has "
						  "not run -- 2026-08-14 postscript: framing frames what the scene contains, so "
						  "a model that reframes before populating judges a scene that has not finished "
						  "changing, and a model not told the ordering cannot read why its own call was "
						  "refused" }
					};
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						for( std::size_t k = 0; k < sizeof( kA83FramePins ) / sizeof( kA83FramePins[0] ); ++k ) {
							if( joined.find( kA83FramePins[k].text ) == std::string::npos )
								planProblems.push_back( std::string( fname ) + ": " + kA83FramePins[k].why );
						}
					}
				}

				// C4 (2026-08-19): the MULTI-VALUE `construction` contract, on
				// both surfaces, with the CAP read out of AgentSession.h
				// rather than spelled here -- ground truth is the code, the
				// same rule the enum scan above follows.
				//
				// Each of these is a fact a model cannot recover without
				// burning a round trip.  (1) that an ARRAY is accepted at
				// all: without it a model with a two-method element declares
				// one and hand-approximates the other, which is the measured
				// failure this slice exists to remove.  (2) the CAP and the
				// no-repeat rule: both are -32602s.  (3) that a BARE STRING
				// still works: the schema says array, so a surface silent on
				// this makes every pre-existing single-value call look
				// illegal to the model reading it.
				{
					std::string capText;
					{
						const std::string hdr = slurp( agentDir / "AgentSession.h" );
						const std::string anchor = "kBuildPlanMaxConstructionMethods = ";
						const std::size_t at = hdr.find( anchor );
						const std::size_t semi = at == std::string::npos ? std::string::npos
						                                                 : hdr.find( ';', at );
						if( semi != std::string::npos )
							capText = hdr.substr( at + anchor.size(), semi - at - anchor.size() );
					}
					Check( !capText.empty(),
					       "C4 parity: parsed kBuildPlanMaxConstructionMethods out of AgentSession.h "
					       "(got `" + capText + "`)" );
					const std::string capPin = "At most " + capText + " per element and no repeats";
					for( const char* fname : kPlanSurfaces ) {
						const std::string joined = joinLiterals( slurp( agentDir / fname ) );
						if( joined.find( "an ARRAY of one or two methods" ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": does not state that "
								"`construction` accepts an ARRAY -- a model with a genuinely "
								"two-method element (a lathe pot with a sweep coil) will declare one "
								"and hand-approximate the other, which is the exact failure C4 exists "
								"to remove" );
						if( joined.find( capPin ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": does not state the "
								"construction cap and the no-repeat rule in the form `" + capPin +
								"` -- both are -32602s, and the number must match "
								"kBuildPlanMaxConstructionMethods, which this scan reads out of "
								"AgentSession.h" );
						if( joined.find( "may also be written as a plain string" ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": does not state that a "
								"single method may still be sent as a bare STRING -- the schema says "
								"array, so a surface silent on this makes every single-value call "
								"look illegal to a model reading it" );
					}
				}

				for( const char* fname : kPlanSurfaces ) {
					const std::string joined = joinLiterals( slurp( agentDir / fname ) );
					if( joined.find( "imagine_scene" ) == std::string::npos ) {
						planProblems.push_back( std::string( fname ) +
							": never mentions imagine_scene at all" );
						continue;
					}
					for( std::size_t k = 0; k < sizeof( kImaginePins ) / sizeof( kImaginePins[0] ); ++k ) {
						if( joined.find( kImaginePins[k].text ) == std::string::npos )
							planProblems.push_back( std::string( fname ) + ": " + kImaginePins[k].why );
					}
				}
			}

			for( const std::string& p : planProblems )
				std::cout << "  G2 PART-PLAN SURFACE DRIFT: " << p << std::endl;
			Check( planProblems.empty(),
			       "G2/G3a/G3b: both hand-authored tool-description surfaces state the SAME construction "
			       "enum, the SAME non-binding / capped-refusal contract, the SAME required-outline "
			       "/ optional-view schema, and the SAME render{target} comparison contract "
			       "(isolate pairing, named vantages, shape-only IoU, composite-replaces-frame, "
			       "overlay legend, nothing-is-gated, canvas-not-frame area fractions, and both "
			       "omitted-field conditions) -- and, Arc 77 Phase 2/2b, the SAME imagine_scene "
			       "contract (description-required, generated-from-that-text, the flat-shaded "
			       "3D-render style wrapper, where the sceneTarget block lands and where it does "
			       "NOT, composite-replaces-frame and only when an image was asked for, the "
			       "render-is-never-smaller size contract, NO similarity score, nothing-is-gated, "
			       "replace-on-re-imagine, and the capability-conditional refusal)" );

			// G3b (2026-08-10): THE FILL-FRACTION AND FIT PINS.
			//
			// The comparison's whole validity rests on one invariant: the
			// sketch mask and the rendered silhouette are normalized by the
			// SAME transform.  If the two diverge the IoU stops being a
			// shape match and becomes a comparison of two framings -- a
			// plausible number, systematically wrong, with nothing failing.
			// TWO independent pins, because the invariant has two halves:
			//
			//  (1) NUMERIC -- AgentSession.h's kElementSketchFillFraction is the
			//      single source of truth and AgentSession.cpp's kIsolateFrameFill
			//      is initialized directly from AgentSession::kElementSketchFillFraction.
			//  (2) STRUCTURAL -- both mask producers go through the one
			//      SketchFitTransform_ helper.  A shared constant alone is
			//      not enough: the centering, the letterbox and the
			//      aspect-preserving max() all have to agree too, and a
			//      re-inlined formula on one side would pass pin (1) while
			//      silently breaking the metric.
			{
				const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
				const std::string headerSrc  = slurp( agentDir / "AgentSession.h" );
				const std::string sessionSrc = slurp( agentDir / "AgentSession.cpp" );

				auto literalAfter = []( const std::string& src, const std::string& anchor ) {
					const size_t at = src.find( anchor );
					if( at == std::string::npos ) return std::string();
					size_t q = at + anchor.size();
					std::string v;
					while( q < src.size() &&
					       ( std::isdigit( static_cast<unsigned char>( src[q] ) ) || src[q] == '.' ) )
						v += src[q++];
					return v;
				};
				const std::string sketchFill = literalAfter( headerSrc, "kElementSketchFillFraction = " );
				Check( !sketchFill.empty(),
				       "G3b parity: parsed kElementSketchFillFraction literal in AgentSession.h" );
				Check( sessionSrc.find( "kIsolateFrameFill = AgentSession::kElementSketchFillFraction;" ) != std::string::npos,
				       "G3b: kIsolateFrameFill is initialized directly from AgentSession::kElementSketchFillFraction "
				       "-- the sketch mask and the isolate render's silhouette are compared by IoU, so they share "
				       "one compile-time constant" );

				// Both call sites of the shared fit, plus the definition:
				// three occurrences minimum (RasterizeElementOutline_,
				// NormalizeSilhouetteToCanvas_, and the function itself).
				std::size_t fitUses = 0;
				for( size_t at = sessionSrc.find( "SketchFitTransform_" );
				     at != std::string::npos;
				     at = sessionSrc.find( "SketchFitTransform_", at + 1 ) )
					++fitUses;
				Check( fitUses >= 3,
				       "G3b: BOTH mask producers still call the shared SketchFitTransform_ (found " +
				       std::to_string( fitUses ) + " references; the definition plus the sketch "
				       "rasterizer plus the silhouette normalizer is 3).  A re-inlined fit on either "
				       "side would keep the fill fraction equal and still break the IoU." );
			}
		}

		// ---- MCP tools/call image branch: no re-grown private verb list ---
		// AgentMcpAdapter.cpp's tools/call handler used to keep its OWN
		// hardcoded list of image-capable verbs, separate from
		// AgentChatCodecs.cpp's IsImageResult -- and it drifted: it omitted
		// a plain `render{imageMaxEdge}`, so that PNG reached MCP clients
		// only as base64 text buried inside the serialized JSON, not as a
		// real image content block, until the 2026-08-11 unification onto
		// the shared ChatToolResultCarriesImage predicate.  Pin BOTH halves
		// so the private list cannot silently re-grow: the adapter must
		// still route through the shared predicate, and it must not carry
		// a hand-rolled verb check that could drift from it again.
		{
			const fs::path agentDir = repoRoot / "src" / "Library" / "Agent";
			const std::string mcpSrc = slurp( agentDir / "AgentMcpAdapter.cpp" );
			// Match the CALL, not the bare name: the name also appears in
			// this file's own comments and in the adapter's, so a find() on
			// the name alone would report a false PASS for a revision that
			// reverted the routing but kept a comment mentioning it.
			Check( mcpSrc.find( "ChatToolResultCarriesImage( " ) != std::string::npos,
			       "MCP image-branch parity: AgentMcpAdapter.cpp's tools/call handler still CALLS "
			       "the shared ChatToolResultCarriesImage predicate (not merely names it in a comment)" );
			// The adapter is a pass-through: it translates envelopes and does
			// not branch on WHICH verb it is forwarding.  So no comparison of
			// toolName against any image-capable verb name has a legitimate
			// reason to exist here, in any lexical form -- and each one is a
			// private list starting to re-grow.  `render` is deliberately NOT
			// banned: unlike the other four it has non-image reasons to be
			// named (the async detour), so banning it would fire on unrelated
			// work.  A re-grown list must still name at least one of these
			// four to be a list at all.
			// Arc 77 Phase 2 (2026-08-11): `imagine_scene` joins the ban list
			// -- it is image-bearing (IsImageResult lists it) and the adapter
			// must reach it through the shared predicate, exactly like the
			// other four.
			// S1 (2026-08-11): `finish_element` joins the ban list -- its
			// result carries the element's isolate render (IsImageResult
			// lists it), so the adapter must reach it through the shared
			// predicate exactly like the other five.
			static const char* const kImageVerbLiterals[] = {
				"read_image", "read_viewport", "compare_to_reference", "file_build_plan",
				"finish_element", "imagine_scene" };
			for( std::size_t v = 0; v < sizeof( kImageVerbLiterals ) / sizeof( kImageVerbLiterals[0] ); ++v ) {
				const std::string verb = kImageVerbLiterals[v];
				Check( mcpSrc.find( "toolName == \"" + verb + "\"" ) == std::string::npos &&
				       mcpSrc.find( "toolName != \"" + verb + "\"" ) == std::string::npos,
				       "MCP image-branch parity: AgentMcpAdapter.cpp has not re-grown a hardcoded "
				       "`toolName == \"" + verb + "\"` verb check -- that private list is exactly "
				       "what drifted (it omitted plain render) between G3a and the 2026-08-11 "
				       "unification onto the shared predicate" );
			}
		}

		// ---- render{imageMaxEdge} through the drivers' async detour -------
		// WHY THIS IS GUARDED IN SOURCE.  `render{imageMaxEdge:N}` returns the
		// PNG inline so an ordinary look costs ONE turn.  The RPC refuses that
		// parameter alongside `async` -- right for a raw async caller, since
		// the submit returns before pixels exist -- but BOTH GUI drivers
		// transparently inject `{"async":true}` into EVERY render, and the
		// model is never taught `async`.  So the pair collided on a call the
		// model IS taught to make and the one-call form was unreachable from
		// the only transport it was built for: in the recorded 2026-07-29 GUI
		// trajectory the model called render{imageMaxEdge:192,samples:32}, got
		// -32602, and reverted to render + read_image for all five later looks.
		//
		// The fix is DRIVER-SIDE (strip the parameter before injecting async,
		// re-apply its effect after completion), and driver source is not
		// compiled by any test -- so these markers are what pin it.  The
		// library-level sequence proof lives in AgentObjectMapTest's
		// "drivers' async detour" case; it would still pass if either driver
		// dropped the staging entirely.
		//
		// Six properties per platform: (1) the line SUBMITTED is the STAGED
		// one, not the model's raw line -- otherwise the collision is back;
		// (2) the fold runs on the JOB-PINNED session, never the
		// administrative agentHandleLine -- NOT because a sibling could not
		// see the pixels (the three in-app sessions share one AgentImageCache,
		// asserted below) but so the fold runs under the same session and
		// posture as the render it belongs to, like every other call in that
		// job's lifecycle; (3) the fold is guarded on the render having
		// SUCCEEDED, or a failed render would ship the previous frame's pixels
		// as its own; (4) objectmap is NOT staged, so the RPC still refuses it
		// rather than the driver silently downscaling an identity map; (5) the
		// fold uses the MODEL'S staged bound, not a hardcoded one -- nothing
		// else would catch `maxEdge: 192` baked in, since the library-level
		// sequence test takes the bound as a parameter; (6) the completion
		// path actually CALLS the fold -- an orphaned helper compiles clean on
		// both platforms (an unused `private static func` draws no Swift
		// diagnostic), so only a marker catches its removal.
		{
			const std::string macStageBody = bodyBetween( macChat,
				"private static func stageInlineImageMaxEdge",
				"private static func foldingInlineImage" );
			const std::string macFoldBody = bodyBetween( macChat,
				"private static func foldingInlineImage",
				"private static func makeSyntheticResponseLine" );
			Check( macRenderSubmitBody.find(
			           "Self.injectAsyncTrue(intoJsonRpcLine: staged.line)" ) != std::string::npos
			       && macRenderSubmitBody.find( "Self.stageInlineImageMaxEdge(fromJsonRpcLine: submitLine)" )
			          != std::string::npos,
			       "macOS chat render submits the STAGED line (imageMaxEdge removed) to the async "
			       "wire form -- submitting the model's raw line reinstates the -32602 collision" );
			Check( !macStageBody.empty()
			       && macStageBody.find( "objectmap" ) != std::string::npos,
			       "macOS staging leaves imageMaxEdge in place for mode:\"objectmap\", so the RPC "
			       "still refuses it (a downscale breaks the identity-colour legend match)" );
			Check( !macStageBody.empty()
			       && macStageBody.find( "2147483647" ) != std::string::npos,
			       "macOS staging mirrors ParseClampedUInt's ACCEPTED WINDOW -- staging a value "
			       "the RPC would reject (not clamp) yields a render with no image and no error" );
			Check( !macFoldBody.empty()
			       && macFoldBody.find( "vb.agentHandleToolCall(readLine, autonomy:" ) != std::string::npos
			       && macFoldBody.find( "agentHandleLine" ) == std::string::npos,
			       "macOS inline-image fetch runs on the JOB-PINNED tool-call session, like every "
			       "other call in that job's lifecycle -- never the administrative agentHandleLine" );
			Check( !macFoldBody.empty()
			       && macFoldBody.find( "(result[\"ok\"] as? Bool) == true" ) != std::string::npos,
			       "macOS inline-image fold is guarded on ok==true -- a failed or cancelled render "
			       "must attach nothing, not the PREVIOUS frame still in the cache" );
			Check( !macFoldBody.empty()
			       && macFoldBody.find( "\\(maxEdge)}}" ) != std::string::npos,
			       "macOS inline-image fetch uses the MODEL'S staged bound, not a hardcoded one" );
			Check( macRenderSubmitBody.find( "Self.foldingInlineImage(" ) != std::string::npos
			       && macRenderSubmitBody.find( "staged.inlineImageMaxEdge" ) != std::string::npos,
			       "macOS completion path actually CALLS the fold with the staged bound -- an "
			       "orphaned helper draws no Swift diagnostic, so only this catches its removal" );

			const std::string winStageBody = bodyBetween( winChat,
				"QString stripInlineImageMaxEdge", "QString makeSyntheticResponseLine" );
			const std::string winFoldBody = bodyBetween( winChat,
				"QJsonObject ChatPanel::foldInlineImageIntoRenderResult",
				"void ChatPanel::cancelOutstandingRender()" );
			Check( winRenderSubmitBody.find( "injectAsyncTrue(stagedLine)" ) != std::string::npos
			       && winRenderSubmitBody.find( "stripInlineImageMaxEdge(" ) != std::string::npos,
			       "Windows chat render submits the STAGED line (imageMaxEdge removed) to the async "
			       "wire form -- submitting the model's raw line reinstates the -32602 collision" );
			Check( !winStageBody.empty()
			       && winStageBody.find( "objectmap" ) != std::string::npos,
			       "Windows staging leaves imageMaxEdge in place for mode:\"objectmap\", so the RPC "
			       "still refuses it" );
			Check( !winStageBody.empty()
			       && winStageBody.find( "2147483647" ) != std::string::npos,
			       "Windows staging mirrors ParseClampedUInt's ACCEPTED WINDOW (same reason)" );
			Check( !winFoldBody.empty()
			       && winFoldBody.find( "m_bridge->agentHandleToolCall(" ) != std::string::npos
			       && winFoldBody.find( "m_outstandingRenderAutonomy" ) != std::string::npos
			       && winFoldBody.find( "agentHandleLine" ) == std::string::npos,
			       "Windows inline-image fetch runs on the JOB-PINNED tool-call session, like every "
			       "other call in that job's lifecycle" );
			Check( !winFoldBody.empty()
			       && winFoldBody.find( "{ \"maxEdge\", maxEdge }" ) != std::string::npos
			       && winFoldBody.find( "m_outstandingRenderInlineImageMaxEdge" ) != std::string::npos,
			       "Windows inline-image fetch uses the MODEL'S staged bound, not a hardcoded one" );
			Check( !winFoldBody.empty()
			       && winFoldBody.find( "renderResult.value(\"ok\").toBool(false)" ) != std::string::npos,
			       "Windows inline-image fold is guarded on ok==true -- a failed or cancelled render "
			       "must attach nothing" );
			Check( !winChat.empty()
			       && winChat.find( "foldInlineImageIntoRenderResult(waitResult.value(\"result\").toObject())" )
			          != std::string::npos,
			       "Windows completion path folds the inline image into the downgraded result" );

			// The RPC-level refusal is NOT weakened by any of the above: it is
			// still right for a genuine async caller (`rise --agent-stdio`, an
			// MCP client), which has no driver to re-apply the effect.
			const std::string rpcSrc = slurp( repoRoot / "src" / "Library" / "Agent" / "AgentRpc.cpp" );
			Check( rpcSrc.find( "'imageMaxEdge' is not supported with 'async'" ) != std::string::npos,
			       "the RPC still refuses imageMaxEdge+async for RAW async callers -- the drivers "
			       "work around it by staging, they do not weaken it" );
		}

		const std::string winOrdinaryToolBody = bodyBetween( winChat,
			"void ChatPanel::processNextToolCall()", "void ChatPanel::startAsyncRenderToolCall" );
		Check( !winOrdinaryToolBody.empty()
		       && winOrdinaryToolBody.find( "m_bridge->agentHandleToolCall(toQString(line))" )
		          != std::string::npos,
		       "Windows ORDINARY tool dispatch still uses agentHandleToolCall -- render and read_image must share "
		       "ONE session, in both directions" );
		// macOS: attempt 1 is dispatched INLINE at driveTurn's routing site
		// (`let firstResponse = ...`), and the FIX-2 retry helper re-issues
		// the SAME line on the same selector.  Both are asserted so neither
		// half can be moved onto agentHandleLine.
		const std::string macEditRetryBody = bodyBetween( macChat,
			"private func retryWhollyRefusedEditToolCall",
			"private func executeRenderToolCallAsync" );
		Check( macChat.find( "let firstResponse = vb.agentHandleToolCall(line)" ) != std::string::npos
		       && !macEditRetryBody.empty()
		       && macEditRetryBody.find( "responseLine = vb.agentHandleToolCall(line)" )
		          != std::string::npos
		       && macEditRetryBody.find( "agentHandleLine" ) == std::string::npos,
		       "macOS ORDINARY tool dispatch still uses agentHandleToolCall -- render and read_image must share "
		       "ONE session, in both directions" );
		const size_t winDestructor = win.find( "MainWindow::~MainWindow()" );
		const size_t winDestructorEnd = win.find(
			"// ============================================================", winDestructor );
		const std::string winDestructorBody =
			( winDestructor != std::string::npos && winDestructorEnd != std::string::npos )
			? win.substr( winDestructor, winDestructorEnd - winDestructor )
			: std::string();
		Check( winDestructor != std::string::npos
		       && win.find( "MainWindow::~MainWindow()", winDestructor + 1 ) == std::string::npos
		       && winHeader.find( "~MainWindow() override;" ) != std::string::npos
		       && winHeader.find( "~MainWindow() override;",
		                          winHeader.find( "~MainWindow() override;" ) + 1 )
		          == std::string::npos
		       && winDestructorBody.find( "m_engine->cancelAndJoinInFlightWork();" )
		          != std::string::npos
		       && winDestructorBody.find( "teardownViewport();" ) != std::string::npos,
		       "Windows MainWindow has one ordered shutdown path" );
	}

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
			"# tests/SourceHygieneTest.cpp -- NOT just the method name.  The name is\n"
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
			"# CONSUMED BY: SourceHygieneTest (tests/SourceHygieneTest.cpp, the \"IJob\n"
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
			"#     RISE_REGEN_IJOB_VTABLE_MANIFEST=1 ./bin/tests/SourceHygieneTest\n"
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
				          << "RISE_REGEN_IJOB_VTABLE_MANIFEST=1 ./bin/tests/SourceHygieneTest)."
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
		Check( !winProcessNext.empty()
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
		Check( !winGate.empty()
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
		         < macGate.find( "let applied = result[\"applied\"] as? Bool" )
		       && winGate.find( "result.value(\"results\").isArray()" )
		            < winGate.find( "!result.value(\"applied\").isBool()" ),
		       "edit-retry gate tests the BATCH shape BEFORE the singular shape on both platforms "
		       "(defence in depth against a JSON number reading as a bool)" );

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
		Check( !winRetry.empty()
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
		Check( !winDeliver.empty()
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
		Check( !macAttempts.empty() && macAttempts == winAttempts,
		       "edit-retry ATTEMPT BOUND matches across the two drivers (macOS \"" + macAttempts
		       + "\" vs Windows \"" + winAttempts + "\")" );
		Check( !macBackoff.empty() && macBackoff == winBackoff,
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
		Check( !winCancelTurn.empty()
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
		Check( !winVerbSet.empty() && winMissing.empty()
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
		Check( !macBridge.empty() && !winChat.empty() && !loopHeader.empty(),
		       "context-budget wiring: read both GUI chat drivers and AgentChatLoop.h" );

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
		Check( winCode.find( "SetContextBudget" ) != std::string::npos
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
		Check( winCode.find( "CompactedEntryCount" ) != std::string::npos,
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
		Check( winCode.find( "earlier transcript row(s)" ) != std::string::npos,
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
		Check( winCode.find( "Role::DriverNote" ) != std::string::npos,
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
					    || d == "worktrees" || rel == "extlib" || rel == "bin" || rel == "rendered"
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
			std::ifstream input(path,std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(input),
				std::istreambuf_iterator<char>());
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
		const fs::path hygienePath=repoRoot/"tests"/"SourceHygieneTest.cpp";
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
						d=="worktrees"||rel=="extlib"||rel=="bin"||rel=="dbin"||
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
			std::ifstream input(path,std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(input),
				std::istreambuf_iterator<char>());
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

	// ---- Tier 0 §0.3.1 / §0.3.2: Windows Qt6 NamedViewsPanel & CredentialStore parity ----
	{
		const fs::path repoRoot = testsDir.parent_path();
		const fs::path winGuiDir = repoRoot / "build" / "VS2022" / "RISE-GUI";
		const std::string vcxproj = SlurpFile( winGuiDir / "RISE-GUI.vcxproj" );
		const std::string mainH = SlurpFile( winGuiDir / "MainWindow.h" );
		const std::string mainCpp = SlurpFile( winGuiDir / "MainWindow.cpp" );
		const std::string nvpH = SlurpFile( winGuiDir / "NamedViewsPanel.h" );
		const std::string nvpCpp = SlurpFile( winGuiDir / "NamedViewsPanel.cpp" );
		const std::string credH = SlurpFile( winGuiDir / "CredentialStore.h" );
		const std::string credCpp = SlurpFile( winGuiDir / "CredentialStore.cpp" );
		const std::string chatH = SlurpFile( winGuiDir / "ChatPanel.h" );
		const std::string chatCpp = SlurpFile( winGuiDir / "ChatPanel.cpp" );
		const std::string chatCode = StripCommentsPreservingLayout( chatCpp );

		Check( !nvpH.empty() && !nvpCpp.empty(),
		       "win-gui-parity: NamedViewsPanel.{h,cpp} exist in build/VS2022/RISE-GUI/" );
		Check( vcxproj.find( "Include=\"NamedViewsPanel.cpp\"" ) != std::string::npos
		       && vcxproj.find( "moc_NamedViewsPanel.cpp" ) != std::string::npos
		       && vcxproj.find( "CustomBuild Include=\"NamedViewsPanel.h\"" ) != std::string::npos,
		       "win-gui-parity: RISE-GUI.vcxproj compiles NamedViewsPanel.cpp + MOC CustomBuild" );
		Check( nvpH.find( "m_themeReady" ) != std::string::npos
		       && nvpH.find( "m_themeEpochSeen" ) != std::string::npos
		       && nvpCpp.find( "QEvent::PaletteChange" ) != std::string::npos
		       && nvpCpp.find( "QTimer::singleShot" ) != std::string::npos,
		       "win-gui-parity: NamedViewsPanel follows Theme.h's LIVE THEME-SWITCH CONTRACT" );
		Check( nvpCpp.find( "captureNamedView" ) != std::string::npos
		       && nvpCpp.find( "restoreNamedView" ) != std::string::npos
		       && nvpCpp.find( "updateNamedView" ) != std::string::npos
		       && nvpCpp.find( "promoteNamedView" ) != std::string::npos
		       && nvpCpp.find( "deleteNamedView" ) != std::string::npos,
		       "win-gui-parity: NamedViewsPanel wires all 5 ViewportBridge NamedView CRUD/promote actions" );
		Check( mainH.find( "m_namedViewsPanel" ) != std::string::npos
		       && mainCpp.find( "new NamedViewsPanel" ) != std::string::npos
		       && mainCpp.find( "m_namedViewsPanel->setSceneEditable(bridgeInteractingEnabled)" ) != std::string::npos
		       && mainCpp.find( "m_namedViewsPanel->setBridge(m_viewportBridge)" ) != std::string::npos
		       && mainCpp.find( "m_namedViewsPanel->setBridge(nullptr)" ) != std::string::npos,
		       "win-gui-parity: MainWindow wires NamedViewsPanel right-panel lifecycle & commit-mutex gate" );

		Check( !credH.empty() && !credCpp.empty(),
		       "win-gui-parity: CredentialStore.{h,cpp} exist in build/VS2022/RISE-GUI/" );
		Check( vcxproj.find( "Include=\"CredentialStore.cpp\"" ) != std::string::npos
		       && vcxproj.find( "Include=\"CredentialStore.h\"" ) != std::string::npos,
		       "win-gui-parity: RISE-GUI.vcxproj lists CredentialStore.{h,cpp}" );
		{
			size_t advCount = 0;
			for( size_t pos = vcxproj.find( "advapi32.lib" ); pos != std::string::npos;
			     pos = vcxproj.find( "advapi32.lib", pos + 12 ) ) {
				++advCount;
			}
			Check( advCount >= 2,
			       "win-gui-parity: RISE-GUI.vcxproj links advapi32.lib in both Debug and Release configs" );
		}
		Check( credCpp.find( "CredReadW" ) != std::string::npos
		       && credCpp.find( "CredWriteW" ) != std::string::npos
		       && credCpp.find( "CredDeleteW" ) != std::string::npos
		       && credCpp.find( "CredFree" ) != std::string::npos
		       && credCpp.find( "SecureZeroMemory" ) != std::string::npos
		       && credCpp.find( "fromUtf16" ) != std::string::npos
		       && credCpp.find( "utf16()" ) != std::string::npos,
		       "win-gui-parity: CredentialStore uses Win32 CredReadW/CredWriteW/CredDeleteW/CredFree + UTF-16LE + SecureZeroMemory" );
		Check( chatH.find( "resolveApiKey" ) != std::string::npos
		       && chatCode.find( "CredentialStore::read" ) != std::string::npos
		       && chatCode.find( "CredentialStore::write" ) != std::string::npos
		       && chatCode.find( "CredentialStore::remove" ) != std::string::npos
		       && chatCode.find( "m_apiKeyEdit->setText(" ) == std::string::npos,
		       "win-gui-parity: ChatPanel resolves/saves/clears via CredentialStore and keeps m_apiKeyEdit write-only (never setText)" );

		// Cross-check every `Theme::<ident>` token/symbol reference across all
		// `build/VS2022/RISE-GUI/*.{h,cpp}` against `Theme.h` so an undeclared
		// token (e.g. `Theme::warning` instead of `Theme::warn`) fails on macOS/Linux.
		{
			const std::string themeH = SlurpFile( winGuiDir / "Theme.h" );
			const std::string themeCode = stripLiteralsPreservingLayout( StripCommentsPreservingLayout( themeH ) );
			std::set<std::string> themeSymbols;
			const std::size_t nsPos = themeCode.find( "namespace Theme" );
			if( nsPos != std::string::npos ) {
				const std::size_t braceOpen = themeCode.find( '{', nsPos );
				if( braceOpen != std::string::npos ) {
					int braceDepth = 1;
					int parenDepth = 0;
					std::size_t i = braceOpen + 1;
					while( i < themeCode.size() && braceDepth > 0 ) {
						const char ch = themeCode[i];
						if( ch == '{' ) { ++braceDepth; ++i; continue; }
						if( ch == '}' ) { --braceDepth; ++i; continue; }
						if( ch == '(' ) { ++parenDepth; ++i; continue; }
						if( ch == ')' ) { if( parenDepth > 0 ) --parenDepth; ++i; continue; }
						if( braceDepth == 1 && parenDepth == 0 &&
						    ( std::isalpha( static_cast<unsigned char>( ch ) ) || ch == '_' ) ) {
							const std::size_t start = i++;
							while( i < themeCode.size() &&
							       ( std::isalnum( static_cast<unsigned char>( themeCode[i] ) ) || themeCode[i] == '_' ) ) {
								++i;
							}
							themeSymbols.insert( themeCode.substr( start, i - start ) );
						} else {
							++i;
						}
					}
				}
			}
			std::vector<std::string> badThemeRefs;
			for( const fs::directory_entry& de : fs::directory_iterator( winGuiDir ) ) {
				if( !de.is_regular_file() ) continue;
				const std::string ext = de.path().extension().string();
				if( ext != ".h" && ext != ".cpp" ) continue;
				const std::string fname = de.path().filename().string();
				const std::string code = stripLiteralsPreservingLayout(
					StripCommentsPreservingLayout( SlurpFile( de.path() ) ) );
				for( std::size_t p = code.find( "Theme::" ); p != std::string::npos;
				     p = code.find( "Theme::", p + 7 ) ) {
					if( p > 0 && ( std::isalnum( static_cast<unsigned char>( code[p - 1] ) ) || code[p - 1] == '_' ) ) {
						continue;
					}
					std::size_t q = p + 7;
					while( q < code.size() && ( std::isalnum( static_cast<unsigned char>( code[q] ) ) || code[q] == '_' ) ) {
						++q;
					}
					if( q > p + 7 ) {
						const std::string sym = code.substr( p + 7, q - ( p + 7 ) );
						if( themeSymbols.find( sym ) == themeSymbols.end() ) {
							badThemeRefs.push_back( fname + ": Theme::" + sym );
						}
					}
				}
			}
			for( const std::string& b : badThemeRefs ) {
				std::cout << "  win-gui-theme-token unknown symbol: " << b << std::endl;
			}
			Check( !themeSymbols.empty() && badThemeRefs.empty(),
			       "win-gui-parity: every Theme::<ident> reference in build/VS2022/RISE-GUI/*.{h,cpp} is declared in Theme.h" );
		}

		const std::string cmakeTests = SlurpFile( repoRoot / "build" / "cmake" / "rise-tests" / "CMakeLists.txt" );
		Check( cmakeTests.find( "\"${VCPKG_INCLUDE}/OpenEXR\"" ) != std::string::npos
		       && cmakeTests.find( "\"${VCPKG_INCLUDE}/Imath\"" ) != std::string::npos
		       && cmakeTests.find( "/UNDEBUG" ) != std::string::npos
		       && cmakeTests.find( "/utf-8" ) != std::string::npos,
		       "win-cmake-tests: build/cmake/rise-tests/CMakeLists.txt includes OpenEXR/Imath vcpkg paths, /utf-8, and /UNDEBUG" );

		// ---- Five-project `src/Library/` parity + MSVC `/utf-8` / ODR flags ----
		{
			const fs::path libDir = repoRoot / "src" / "Library";
			const std::string filelistTxt = SlurpFile( repoRoot / "build" / "make" / "rise" / "Filelist" );
			const std::string androidCmake = SlurpFile( repoRoot / "build" / "cmake" / "rise-android" / "rise_sources.cmake" );
			const std::string libVcx = SlurpFile( repoRoot / "build" / "VS2022" / "Library" / "Library.vcxproj" );
			const std::string libFlt = SlurpFile( repoRoot / "build" / "VS2022" / "Library" / "Library.vcxproj.filters" );
			const std::string cliVcx = SlurpFile( repoRoot / "build" / "VS2022" / "RISE-CLI" / "RISE-CLI.vcxproj" );
			const std::string pbxTxt = SlurpFile( repoRoot / "build" / "XCode" / "rise" / "rise.xcodeproj" / "project.pbxproj" );

			Check( libVcx.find( "/utf-8" ) != std::string::npos
			       && cliVcx.find( "/utf-8" ) != std::string::npos
			       && vcxproj.find( "/utf-8" ) != std::string::npos
			       && cliVcx.find( "RISE_ENABLE_OIDN" ) != std::string::npos
			       && cliVcx.find( "RISE_ENABLE_OPENPGL" ) != std::string::npos
			       && cliVcx.find( "IMATH_HALF_NO_LOOKUP_TABLE" ) != std::string::npos
			       && cliVcx.find( "include\\OpenEXR" ) != std::string::npos
			       && vcxproj.find( "RISE_ENABLE_OIDN" ) != std::string::npos
			       && vcxproj.find( "RISE_ENABLE_OPENPGL" ) != std::string::npos,
			       "win-msvc-flags: Library.vcxproj, RISE-CLI.vcxproj, and RISE-GUI.vcxproj enable /utf-8 and match OIDN/OpenPGL/Imath ABI defines" );

			auto parseVcxSet = []( const std::string& xml, const char* tag, std::set<std::string>& out ) {
				const std::string needle = std::string( "<" ) + tag + " Include=\"";
				for( std::size_t p = xml.find( needle ); p != std::string::npos;
				     p = xml.find( needle, p + needle.size() ) ) {
					const std::size_t s = p + needle.size();
					const std::size_t e = xml.find( '"', s );
					if( e == std::string::npos ) break;
					std::string rel = xml.substr( s, e - s );
					for( char& ch : rel ) { if( ch == '\\' ) ch = '/'; }
					const std::size_t lp = rel.find( "src/Library/" );
					if( lp != std::string::npos ) {
						out.insert( rel.substr( lp + 12 ) );
					}
				}
			};
			std::set<std::string> vcxCpp, vcxH, fltCpp, fltH;
			parseVcxSet( libVcx, "ClCompile", vcxCpp );
			parseVcxSet( libVcx, "ClInclude", vcxH );
			parseVcxSet( libFlt, "ClCompile", fltCpp );
			parseVcxSet( libFlt, "ClInclude", fltH );
			Check( !vcxCpp.empty() && vcxCpp == fltCpp && !vcxH.empty() && vcxH == fltH,
			       "five-project-parity: Library.vcxproj and Library.vcxproj.filters match 1-to-1 on ClCompile and ClInclude" );

			// Expand `PATH* = $(PATHLIBRARY)...` in `build/make/rise/Filelist`.
			std::map<std::string, std::string> pathVars;
			pathVars["PATHLIBRARY"] = "";
			{
				std::size_t ls = 0;
				while( ls <= filelistTxt.size() ) {
					const std::size_t nl = filelistTxt.find( '\n', ls );
					const std::size_t le = ( nl == std::string::npos ) ? filelistTxt.size() : nl;
					const std::string ln = filelistTxt.substr( ls, le - ls );
					const std::size_t eq = ln.find( '=' );
					const std::size_t pl = ln.find( "$(PATHLIBRARY)" );
					if( eq != std::string::npos && pl != std::string::npos && eq < pl ) {
						std::string lhs = ln.substr( 0, eq );
						while( !lhs.empty() && std::isspace( static_cast<unsigned char>( lhs.back() ) ) ) lhs.pop_back();
						std::size_t a = 0;
						while( a < lhs.size() && std::isspace( static_cast<unsigned char>( lhs[a] ) ) ) ++a;
						lhs = lhs.substr( a );
						std::string rhs = ln.substr( pl + 14 );
						while( !rhs.empty() && std::isspace( static_cast<unsigned char>( rhs.back() ) ) ) rhs.pop_back();
						while( !rhs.empty() && rhs.front() == '/' ) rhs.erase( rhs.begin() );
						if( !rhs.empty() && rhs.back() != '/' ) rhs.push_back( '/' );
						if( !lhs.empty() ) pathVars[lhs] = rhs;
					}
					if( nl == std::string::npos ) break;
					ls = nl + 1;
				}
			}
			std::set<std::string> flCpp;
			for( std::size_t p = filelistTxt.find( "$(" ); p != std::string::npos; p = filelistTxt.find( "$(", p + 2 ) ) {
				const std::size_t rp = filelistTxt.find( ')', p + 2 );
				if( rp == std::string::npos ) break;
				const std::string var = filelistTxt.substr( p + 2, rp - ( p + 2 ) );
				auto it = pathVars.find( var );
				if( it != pathVars.end() ) {
					std::size_t q = rp + 1;
					if( q < filelistTxt.size() && filelistTxt[q] == '/' ) ++q;
					const std::size_t s = q;
					while( q < filelistTxt.size() &&
					       ( std::isalnum( static_cast<unsigned char>( filelistTxt[q] ) ) ||
					         filelistTxt[q] == '_' || filelistTxt[q] == '/' || filelistTxt[q] == '.' || filelistTxt[q] == '-' ) ) {
						++q;
					}
					const std::string tail = filelistTxt.substr( s, q - s );
					if( ( tail.size() > 4 && tail.substr( tail.size() - 4 ) == ".cpp" ) ||
					    ( tail.size() > 3 && tail.substr( tail.size() - 3 ) == ".mm" ) ) {
						flCpp.insert( it->second + tail );
					}
				}
			}

			std::set<std::string> cmCpp;
			const std::string cmNeedle = "${RISE_LIB}/";
			for( std::size_t p = androidCmake.find( cmNeedle ); p != std::string::npos;
			     p = androidCmake.find( cmNeedle, p + cmNeedle.size() ) ) {
				std::size_t q = p + cmNeedle.size();
				const std::size_t s = q;
				while( q < androidCmake.size() &&
				       ( std::isalnum( static_cast<unsigned char>( androidCmake[q] ) ) ||
				         androidCmake[q] == '_' || androidCmake[q] == '/' || androidCmake[q] == '.' || androidCmake[q] == '-' ) ) {
					++q;
				}
				cmCpp.insert( androidCmake.substr( s, q - s ) );
			}

			auto pbxSection = [&]( const char* secName ) -> std::string {
				const std::string beg = std::string( "/* Begin " ) + secName + " section */";
				const std::string end = std::string( "/* End " ) + secName + " section */";
				const std::size_t b = pbxTxt.find( beg );
				if( b == std::string::npos ) return std::string();
				const std::size_t e = pbxTxt.find( end, b );
				return ( e == std::string::npos ) ? pbxTxt.substr( b ) : pbxTxt.substr( b, e - b );
			};
			auto isPbxIdChar = []( char ch ) -> bool {
				return ( ch >= '0' && ch <= '9' ) || ( ch >= 'A' && ch <= 'Z' );
			};
			auto isIdentCont = []( char ch ) -> bool {
				return std::isalnum( static_cast<unsigned char>( ch ) ) != 0 || ch == '_';
			};
			auto isPbxId24 = [&]( const std::string& s, std::size_t pos ) -> bool {
				if( pos + 24 > s.size() ) return false;
				if( pos > 0 && isIdentCont( s[pos - 1] ) ) return false;
				if( pos + 24 < s.size() && isIdentCont( s[pos + 24] ) ) return false;
				for( std::size_t k = 0; k < 24; ++k ) {
					if( !isPbxIdChar( s[pos + k] ) ) return false;
				}
				return true;
			};
			auto stripPbxComments = []( const std::string& s ) -> std::string {
				std::string out;
				out.reserve( s.size() );
				for( std::size_t i = 0; i < s.size(); ) {
					if( i + 1 < s.size() && s[i] == '/' && s[i + 1] == '*' ) {
						i += 2;
						while( i + 1 < s.size() && !( s[i] == '*' && s[i + 1] == '/' ) ) ++i;
						if( i + 1 < s.size() ) i += 2;
						out.push_back( ' ' );
					} else {
						out.push_back( s[i++] );
					}
				}
				return out;
			};

			std::set<std::string> pbxBasenames;
			std::map<std::string, std::string> pbxFileRefToBase;
			struct PbxRefInfo { std::string path; std::string sourceTree; };
			std::map<std::string, PbxRefInfo> pbxFileRefs;
			auto extractPbxProp = []( const std::string& body, const char* key ) -> std::string {
				const std::size_t kp = body.find( key );
				if( kp == std::string::npos ) return std::string();
				std::size_t s = kp + std::strlen( key );
				while( s < body.size() && std::isspace( static_cast<unsigned char>( body[s] ) ) ) ++s;
				const std::size_t semi = body.find( ';', s );
				if( semi == std::string::npos ) return std::string();
				std::string val = body.substr( s, semi - s );
				while( !val.empty() && std::isspace( static_cast<unsigned char>( val.back() ) ) ) val.pop_back();
				if( val.size() >= 2 && val.front() == '"' && val.back() == '"' ) {
					val = val.substr( 1, val.size() - 2 );
				}
				return val;
			};
			{
				const std::string frSec = pbxSection( "PBXFileReference" );
				std::size_t cur = 0;
				while( cur < frSec.size() ) {
					const std::size_t isaPos = frSec.find( "isa = PBXFileReference;", cur );
					if( isaPos == std::string::npos ) break;
					const std::size_t blkOpen = frSec.rfind( '{', isaPos );
					const std::size_t blkClose = frSec.find( "};", isaPos );
					if( blkOpen == std::string::npos || blkClose == std::string::npos ) break;
					std::string uuid;
					std::size_t lineStart = frSec.rfind( '\n', blkOpen );
					lineStart = ( lineStart == std::string::npos ) ? 0 : ( lineStart + 1 );
					while( lineStart < blkOpen && std::isspace( static_cast<unsigned char>( frSec[lineStart] ) ) ) ++lineStart;
					if( isPbxId24( frSec, lineStart ) ) {
						uuid = frSec.substr( lineStart, 24 );
					}
					const std::string body = frSec.substr( blkOpen, blkClose - blkOpen );
					const std::string val = extractPbxProp( body, "path =" );
					const std::string st = extractPbxProp( body, "sourceTree =" );
					if( !val.empty() ) {
						const std::size_t slash = val.rfind( '/' );
						const std::string base = ( slash == std::string::npos ) ? val : val.substr( slash + 1 );
						pbxBasenames.insert( base );
						if( !uuid.empty() ) {
							pbxFileRefToBase[uuid] = base;
							pbxFileRefs[uuid] = PbxRefInfo{ val, st.empty() ? "<group>" : st };
						}
					} else if( !uuid.empty() ) {
						pbxFileRefs[uuid] = PbxRefInfo{ std::string(), st.empty() ? "<group>" : st };
					}
					cur = blkClose + 2;
				}
			}

			std::map<std::string, std::string> pbxBuildFileToRef;
			{
				const std::string bfSec = pbxSection( "PBXBuildFile" );
				std::size_t cur = 0;
				while( cur < bfSec.size() ) {
					const std::size_t isaPos = bfSec.find( "isa = PBXBuildFile;", cur );
					if( isaPos == std::string::npos ) break;
					const std::size_t blkOpen = bfSec.rfind( '{', isaPos );
					const std::size_t blkClose = bfSec.find( "};", isaPos );
					if( blkOpen == std::string::npos || blkClose == std::string::npos ) break;
					std::size_t lineStart = bfSec.rfind( '\n', blkOpen );
					lineStart = ( lineStart == std::string::npos ) ? 0 : ( lineStart + 1 );
					while( lineStart < blkOpen && std::isspace( static_cast<unsigned char>( bfSec[lineStart] ) ) ) ++lineStart;
					if( isPbxId24( bfSec, lineStart ) ) {
						const std::string bfUuid = bfSec.substr( lineStart, 24 );
						const std::string body = bfSec.substr( blkOpen, blkClose - blkOpen );
						const std::size_t fp = body.find( "fileRef =" );
						if( fp != std::string::npos ) {
							std::size_t s = fp + 9;
							while( s < body.size() && std::isspace( static_cast<unsigned char>( body[s] ) ) ) ++s;
							if( isPbxId24( body, s ) ) {
								pbxBuildFileToRef[bfUuid] = body.substr( s, 24 );
							}
						}
					}
					cur = blkClose + 2;
				}
			}

			std::vector<std::string> danglingPhaseIds;
			std::vector<std::set<std::string>> pbxSourcesPhases;
			{
				const std::string spSec = pbxSection( "PBXSourcesBuildPhase" );
				std::size_t cur = 0;
				while( cur < spSec.size() ) {
					const std::size_t isaPos = spSec.find( "isa = PBXSourcesBuildPhase;", cur );
					if( isaPos == std::string::npos ) break;
					const std::size_t blkClose = spSec.find( "};", isaPos );
					if( blkClose == std::string::npos ) break;
					const std::string body = spSec.substr( isaPos, blkClose - isaPos );
					const std::size_t fp = body.find( "files = (" );
					if( fp != std::string::npos ) {
						const std::size_t fe = body.find( ");", fp );
						if( fe != std::string::npos ) {
							std::set<std::string> phaseBases;
							const std::string listTxt = stripPbxComments( body.substr( fp + 9, fe - ( fp + 9 ) ) );
							for( std::size_t i = 0; i + 24 <= listTxt.size(); ) {
								if( isPbxId24( listTxt, i ) ) {
									const std::string bfId = listTxt.substr( i, 24 );
									auto bfIt = pbxBuildFileToRef.find( bfId );
									if( bfIt == pbxBuildFileToRef.end() ) {
										danglingPhaseIds.push_back( "project.pbxproj PBXSourcesBuildPhase dangling buildFile ID: " + bfId );
									} else {
										auto frIt = pbxFileRefToBase.find( bfIt->second );
										if( frIt != pbxFileRefToBase.end() ) {
											phaseBases.insert( frIt->second );
										} else {
											danglingPhaseIds.push_back( "project.pbxproj PBXSourcesBuildPhase buildFile missing fileRef: " + bfId );
										}
									}
									i += 24;
								} else {
									++i;
								}
							}
							pbxSourcesPhases.push_back( std::move( phaseBases ) );
						}
					}
					cur = blkClose + 2;
				}
			}
			for( const char* otherPhase : { "PBXHeadersBuildPhase", "PBXFrameworksBuildPhase", "PBXResourcesBuildPhase" } ) {
				const std::string phSec = pbxSection( otherPhase );
				std::size_t cur = 0;
				const std::string needle = std::string( "isa = " ) + otherPhase + ";";
				while( cur < phSec.size() ) {
					const std::size_t isaPos = phSec.find( needle, cur );
					if( isaPos == std::string::npos ) break;
					const std::size_t blkClose = phSec.find( "};", isaPos );
					if( blkClose == std::string::npos ) break;
					const std::string body = phSec.substr( isaPos, blkClose - isaPos );
					const std::size_t fp = body.find( "files = (" );
					if( fp != std::string::npos ) {
						const std::size_t fe = body.find( ");", fp );
						if( fe != std::string::npos ) {
							const std::string listTxt = stripPbxComments( body.substr( fp + 9, fe - ( fp + 9 ) ) );
							for( std::size_t i = 0; i + 24 <= listTxt.size(); ) {
								if( isPbxId24( listTxt, i ) ) {
									const std::string bfId = listTxt.substr( i, 24 );
									if( pbxBuildFileToRef.find( bfId ) == pbxBuildFileToRef.end() ) {
										danglingPhaseIds.push_back( std::string( "project.pbxproj " ) + otherPhase + " dangling buildFile ID: " + bfId );
									}
									i += 24;
								} else {
									++i;
								}
							}
						}
					}
					cur = blkClose + 2;
				}
			}

			const std::set<std::string> flExempt = {
				"Agent/TlsTransportUnsupported.cpp",
				"Agent/TlsTransportWin.cpp",
				"DetectorSpheres/AdaptiveDetectorSphere.cpp",
				"DetectorSpheres/CircularDiskDetector.cpp",
				"Functions/CubicFunction.cpp",
				"Functions/KleinBottleParametricFunctions.cpp",
				"Functions/LinearFunction.cpp",
				"Functions/ParametricSurface.cpp",
				"Functions/QuadraticFunction.cpp",
				"Functions/QuarticFunction.cpp",
				"Geometry/TriangleMeshLoaderPSurf.cpp",
				"ManagedJob.cpp",
				"Rendering/PixelBasedSpectralIntegratingRasterizerRGB.cpp",
				"Rendering/Win32WindowRasterizerOutput.cpp",
				"Utilities/Log/Win32Console.cpp",
				"Utilities/Math3D/Math3D.cpp",
				"Utilities/Threads/ThreadsWin32.cpp",
				"pch.cpp"
			};
			const std::set<std::string> cmExempt = {
				"Agent/TlsTransportMac.mm",
				// Metal-only Apple translation units; non-Apple builds compile the *Unsupported.cpp twins.
				"Utilities/FireProductionComputeMac.mm",
				"Utilities/FireProductionForceMac.mm",
				"Utilities/FireProductionProjectionMac.mm",
				"Utilities/FireProductionAdvectionMac.mm",
				"Agent/TlsTransportWin.cpp",
				"DetectorSpheres/AdaptiveDetectorSphere.cpp",
				"DetectorSpheres/CircularDiskDetector.cpp",
				"Functions/CubicFunction.cpp",
				"Functions/KleinBottleParametricFunctions.cpp",
				"Functions/LinearFunction.cpp",
				"Functions/ParametricSurface.cpp",
				"Functions/QuadraticFunction.cpp",
				"Functions/QuarticFunction.cpp",
				"Geometry/TriangleMeshLoaderPSurf.cpp",
				"ManagedJob.cpp",
				"Rendering/PixelBasedSpectralIntegratingRasterizerRGB.cpp",
				"Rendering/Win32WindowRasterizerOutput.cpp",
				"Utilities/Communications/ClientSocketCommunicator.cpp",
				"Utilities/Communications/ServerSocketCommunicator.cpp",
				"Utilities/Communications/SocketCommunications.cpp",
				"Utilities/Communications/SocketCommunicator.cpp",
				"Utilities/Log/Win32Console.cpp",
				"Utilities/Math3D/Math3D.cpp",
				"Utilities/Threads/ThreadsWin32.cpp",
				"pch.cpp"
			};
			const std::set<std::string> vcxExempt = {
				"Agent/TlsTransportMac.mm",
				// Metal-only Apple translation units; non-Apple builds compile the *Unsupported.cpp twins.
				"Utilities/FireProductionComputeMac.mm",
				"Utilities/FireProductionForceMac.mm",
				"Utilities/FireProductionProjectionMac.mm",
				"Utilities/FireProductionAdvectionMac.mm",
				"Agent/TlsTransportUnsupported.cpp",
				"ManagedJob.cpp"
			};
			const std::set<std::string> pbxCppExempt = {
				"Agent/TlsTransportUnsupported.cpp",
				// Xcode builds the Metal *Mac.mm twins instead of the non-Apple *Unsupported.cpp fallbacks.
				"Utilities/FireProductionComputeUnsupported.cpp",
				"Utilities/FireProductionForceUnsupported.cpp",
				"Utilities/FireProductionProjectionUnsupported.cpp",
				"Utilities/FireProductionAdvectionUnsupported.cpp",
				"Agent/TlsTransportWin.cpp",
				"ManagedJob.cpp",
				"Rendering/PixelBasedSpectralIntegratingRasterizerRGB.cpp",
				"Rendering/Win32WindowRasterizerOutput.cpp",
				"Utilities/Log/Win32Console.cpp",
				"Utilities/Threads/ThreadsWin32.cpp"
			};
			const std::set<std::string> pbxHdrExempt = {
				"Utilities/Log/Win32Console.h"
			};

			std::vector<std::string> missingBuildRefs;
			for( const fs::directory_entry& de : fs::recursive_directory_iterator( libDir ) ) {
				if( !de.is_regular_file() ) continue;
				const std::string ext = de.path().extension().string();
				std::string rel = fs::relative( de.path(), libDir ).generic_string();
				const std::string base = de.path().filename().string();
				if( ext == ".cpp" || ext == ".mm" ) {
					if( flExempt.find( rel ) == flExempt.end() && flCpp.find( rel ) == flCpp.end() ) {
						missingBuildRefs.push_back( "Filelist missing: " + rel );
					}
					if( cmExempt.find( rel ) == cmExempt.end() && cmCpp.find( rel ) == cmCpp.end() ) {
						missingBuildRefs.push_back( "rise_sources.cmake missing: " + rel );
					}
					if( vcxExempt.find( rel ) == vcxExempt.end() && vcxCpp.find( rel ) == vcxCpp.end() ) {
						missingBuildRefs.push_back( "Library.vcxproj missing: " + rel );
					}
					if( pbxCppExempt.find( rel ) == pbxCppExempt.end() ) {
						if( pbxBasenames.find( base ) == pbxBasenames.end() ) {
							missingBuildRefs.push_back( "project.pbxproj missing PBXFileReference: " + rel );
						}
						for( std::size_t pi = 0; pi < pbxSourcesPhases.size(); ++pi ) {
							if( pbxSourcesPhases[pi].find( base ) == pbxSourcesPhases[pi].end() ) {
								missingBuildRefs.push_back( "project.pbxproj PBXSourcesBuildPhase[" + std::to_string( pi ) + "] missing: " + rel );
							}
						}
					}
				} else if( ext == ".h" ) {
					if( vcxH.find( rel ) == vcxH.end() ) {
						missingBuildRefs.push_back( "Library.vcxproj ClInclude missing: " + rel );
					}
					if( pbxHdrExempt.find( rel ) == pbxHdrExempt.end() && pbxBasenames.find( base ) == pbxBasenames.end() ) {
						missingBuildRefs.push_back( "project.pbxproj header missing: " + rel );
					}
				}
			}
			// Reverse build -> disk checks: catch deleted files left dangling in build manifests.
			for( const std::string& r : flCpp ) {
				if( !fs::is_regular_file( libDir / r ) ) {
					missingBuildRefs.push_back( "Filelist dangling (not on disk): " + r );
				}
			}
			for( const std::string& r : cmCpp ) {
				if( !fs::is_regular_file( libDir / r ) ) {
					missingBuildRefs.push_back( "rise_sources.cmake dangling (not on disk): " + r );
				}
			}
			for( const std::string& r : vcxCpp ) {
				if( !fs::is_regular_file( libDir / r ) ) {
					missingBuildRefs.push_back( "Library.vcxproj ClCompile dangling (not on disk): " + r );
				}
			}
			for( const std::string& r : vcxH ) {
				if( !fs::is_regular_file( libDir / r ) ) {
					missingBuildRefs.push_back( "Library.vcxproj ClInclude dangling (not on disk): " + r );
				}
			}
			if( pbxSourcesPhases.size() < 2 ) {
				missingBuildRefs.push_back( "project.pbxproj expected >= 2 PBXSourcesBuildPhase blocks" );
			}
			for( const std::string& dp : danglingPhaseIds ) {
				missingBuildRefs.push_back( dp );
			}
			// Reverse project.pbxproj -> disk check: verify every PBXBuildFile resolves to a
			// PBXFileReference and walk mainGroup -> PBXGroup -> PBXFileReference on disk.
			for( const auto& kv : pbxBuildFileToRef ) {
				if( pbxFileRefs.find( kv.second ) == pbxFileRefs.end() ) {
					missingBuildRefs.push_back( "project.pbxproj PBXBuildFile dangling fileRef: " + kv.first + " -> " + kv.second );
				}
			}
			{
				struct PbxGroupNode { std::string path; std::string sourceTree; std::vector<std::string> children; };
				std::map<std::string, PbxGroupNode> pbxGroups;
				const std::string grpSec = pbxSection( "PBXGroup" );
				std::size_t cur = 0;
				while( cur < grpSec.size() ) {
					const std::size_t isaPos = grpSec.find( "isa = PBXGroup;", cur );
					if( isaPos == std::string::npos ) break;
					const std::size_t blkOpen = grpSec.rfind( '{', isaPos );
					const std::size_t blkClose = grpSec.find( "};", isaPos );
					if( blkOpen == std::string::npos || blkClose == std::string::npos ) break;
					std::size_t lineStart = grpSec.rfind( '\n', blkOpen );
					lineStart = ( lineStart == std::string::npos ) ? 0 : ( lineStart + 1 );
					while( lineStart < blkOpen && std::isspace( static_cast<unsigned char>( grpSec[lineStart] ) ) ) ++lineStart;
					if( isPbxId24( grpSec, lineStart ) ) {
						const std::string gid = grpSec.substr( lineStart, 24 );
						const std::string body = grpSec.substr( blkOpen, blkClose - blkOpen );
						PbxGroupNode node;
						node.path = extractPbxProp( body, "path =" );
						node.sourceTree = extractPbxProp( body, "sourceTree =" );
						if( node.sourceTree.empty() ) node.sourceTree = "<group>";
						const std::size_t cp = body.find( "children = (" );
						if( cp != std::string::npos ) {
							const std::size_t ce = body.find( ");", cp );
							if( ce != std::string::npos ) {
								const std::string cTxt = stripPbxComments( body.substr( cp + 12, ce - ( cp + 12 ) ) );
								for( std::size_t i = 0; i + 24 <= cTxt.size(); ) {
									if( isPbxId24( cTxt, i ) ) {
										node.children.push_back( cTxt.substr( i, 24 ) );
										i += 24;
									} else {
										++i;
									}
								}
							}
						}
						pbxGroups[gid] = std::move( node );
					}
					cur = blkClose + 2;
				}
				std::map<std::string, PbxRefInfo> pbxSyncRootGroups;
				{
					const std::string syncSec = pbxSection( "PBXFileSystemSynchronizedRootGroup" );
					std::size_t scur = 0;
					while( scur < syncSec.size() ) {
						const std::size_t isaPos = syncSec.find( "isa = PBXFileSystemSynchronizedRootGroup;", scur );
						if( isaPos == std::string::npos ) break;
						const std::size_t blkOpen = syncSec.rfind( '{', isaPos );
						const std::size_t blkClose = syncSec.find( "};", isaPos );
						if( blkOpen == std::string::npos || blkClose == std::string::npos ) break;
						std::size_t lineStart = syncSec.rfind( '\n', blkOpen );
						lineStart = ( lineStart == std::string::npos ) ? 0 : ( lineStart + 1 );
						while( lineStart < blkOpen && std::isspace( static_cast<unsigned char>( syncSec[lineStart] ) ) ) ++lineStart;
						if( isPbxId24( syncSec, lineStart ) ) {
							const std::string sid = syncSec.substr( lineStart, 24 );
							const std::string body = syncSec.substr( blkOpen, blkClose - blkOpen );
							const std::string p = extractPbxProp( body, "path =" );
							const std::string st = extractPbxProp( body, "sourceTree =" );
							pbxSyncRootGroups[sid] = PbxRefInfo{ p, st.empty() ? "<group>" : st };
						}
						scur = blkClose + 2;
					}
				}
				const std::string projSec = pbxSection( "PBXProject" );
				const std::string mainGroupProp = stripPbxComments( extractPbxProp( projSec, "mainGroup =" ) );
				std::size_t mgPos = 0;
				while( mgPos < mainGroupProp.size() && std::isspace( static_cast<unsigned char>( mainGroupProp[mgPos] ) ) ) ++mgPos;
				const std::string mainGroupId = isPbxId24( mainGroupProp, mgPos )
					? mainGroupProp.substr( mgPos, 24 ) : std::string();
				const fs::path xcodeProjDir = repoRoot / "build/XCode/rise";
				std::set<std::string> visitedGroups;
				std::set<std::string> visitedFileRefs;
				std::function<void( const std::string&, const fs::path& )> walkPbx = [&]( const std::string& id, const fs::path& curDir ) {
					auto gIt = pbxGroups.find( id );
					if( gIt != pbxGroups.end() ) {
						if( !visitedGroups.insert( id ).second ) return;
						const PbxGroupNode& g = gIt->second;
						fs::path nextDir = curDir;
						if( g.sourceTree == "SOURCE_ROOT" ) {
							nextDir = g.path.empty() ? xcodeProjDir : ( xcodeProjDir / g.path ).lexically_normal();
						} else if( g.sourceTree == "<group>" ) {
							if( !g.path.empty() ) nextDir = ( curDir / g.path ).lexically_normal();
						} else {
							return;
						}
						for( const std::string& ch : g.children ) {
							walkPbx( ch, nextDir );
						}
						return;
					}
					auto fIt = pbxFileRefs.find( id );
					if( fIt != pbxFileRefs.end() ) {
						visitedFileRefs.insert( id );
						const PbxRefInfo& fr = fIt->second;
						fs::path fPath;
						if( fr.sourceTree == "SOURCE_ROOT" ) {
							fPath = ( xcodeProjDir / fr.path ).lexically_normal();
						} else if( fr.sourceTree == "<group>" ) {
							fPath = ( curDir / fr.path ).lexically_normal();
						} else {
							return; // SDKROOT / BUILT_PRODUCTS_DIR
						}
						if( !fs::exists( fPath ) ) {
							missingBuildRefs.push_back( "project.pbxproj PBXFileReference missing on disk: " + fPath.generic_string() );
						}
						return;
					}
					auto sIt = pbxSyncRootGroups.find( id );
					if( sIt != pbxSyncRootGroups.end() ) {
						const PbxRefInfo& sr = sIt->second;
						const fs::path sPath = ( sr.sourceTree == "SOURCE_ROOT" )
							? ( xcodeProjDir / sr.path ).lexically_normal()
							: ( curDir / sr.path ).lexically_normal();
						if( !fs::is_directory( sPath ) ) {
							missingBuildRefs.push_back( "project.pbxproj PBXFileSystemSynchronizedRootGroup missing dir: " + sPath.generic_string() );
						}
						return;
					}
					missingBuildRefs.push_back( "project.pbxproj PBXGroup dangling child ID: " + id );
				};
				if( mainGroupId.empty() ) {
					missingBuildRefs.push_back( "project.pbxproj missing mainGroup ID" );
				} else {
					walkPbx( mainGroupId, xcodeProjDir );
					for( const auto& kv : pbxFileRefs ) {
						if( visitedFileRefs.find( kv.first ) == visitedFileRefs.end() ) {
							missingBuildRefs.push_back( "project.pbxproj ungrouped orphan PBXFileReference: " + kv.first + " (" + kv.second.path + ")" );
						}
					}
				}
			}
			for( const std::string& m : missingBuildRefs ) {
				std::cout << "  build-parity: " << m << std::endl;
			}
			Check( missingBuildRefs.empty(),
			       "five-project-parity: every non-exempt src/Library/**/*.{cpp,mm,h} matches disk 1-to-1 across Filelist, rise_sources.cmake, Library.vcxproj, Library.vcxproj.filters, and project.pbxproj (refs + Sources phases)" );
		}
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

	std::cout << std::endl
	          << "(scanned " << scanned << " test files) "
	          << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
