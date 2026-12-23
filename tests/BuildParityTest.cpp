//////////////////////////////////////////////////////////////////////
//
//  BuildParityTest.cpp - Cross-platform build-system and portability
//    invariants:
//      (Windows/VS2022 checks are informational only: Windows is unmaintained)
//      1. MSVC /Yu PCH include-order audit (Library.vcxproj)
//      2. DL-632 Windows/MSVC portability scanner for tests/ (with self-tests)
//      3. Optional image-encoder fail-closed build-macro guards
//      4. Renderer build-identity flags across all 4 build systems
//      5. Starter-template byte-identity (canonical vs macOS Resources)
//      6. Windows Qt6 Theme:: symbol cross-check
//      7. Three maintained build lists (+ informational VS2022) src/Library/ parity + MSVC /utf-8/ODR flags +
//         project.pbxproj graph integrity
//      8. Metal ARC contract on the *Mac.mm files with Metal objects in project.pbxproj
//      9. Strict-FP translation-unit parity (Makefile STRICT_FP_LIB_SRCS vs vcxproj,
//         pbxproj, rise-android; STRICT_FP_TESTS vs rise-tests)
//      10. GPU kernels: make and every Xcode target give all .metal files to
//          build/scripts/compile_metal.sh, and no other platform sees them
//
//  Split from SourceHygieneTest.cpp (dropping brittle prose/doc/GUI-substring
//  policing while keeping every structural build & portability invariant).
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) { passCount++; }
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

// Windows is UNMAINTAINED (kept in tree, best effort, not gated).  A Windows-only
// parity result is printed but never counted as a failure.
static void WindowsInfo( bool condition, const std::string& testName )
{
	if( condition ) { std::cout << "  [windows-unmaintained] ok: " << testName << std::endl; }
	else { std::cout << "  [windows-unmaintained] DRIFT (informational, not a failure): " << testName << std::endl; }
}

static fs::path FindTestsDir()
{
	const char* candidates[] = { "tests", "../tests", "../../tests", "../../../tests" };
	for( const char* c : candidates ) {
		fs::path p( c );
		if( fs::exists( p / "BuildParityTest.cpp" ) ) { return p; }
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


// ---- Strict-FP translation-unit parity helpers (see the "Strict-FP parity" block in main) ----

static std::vector<std::string> SplitWhitespace( const std::string& s )
{
	std::vector<std::string> out;
	std::istringstream is( s );
	std::string tok;
	while( is >> tok ) { out.push_back( tok ); }
	return out;
}

// The tokens of a Makefile `NAME = a \ b \ c` assignment (backslash continuations, no comments inside).
// Fails when NAME is assigned more than once or with an operator other than plain `=` (`+=`, `:=`, `?=`, `!=`),
// so a later line cannot silently extend or replace the list this test checks.
static bool MakefileVariableTokens( const std::string& makefile, const std::string& name, std::vector<std::string>& tokens )
{
	std::istringstream is( makefile );
	std::string line;
	int assignments = 0;
	bool plain = true;
	while( std::getline( is, line ) ) {
		if( line.compare( 0, name.size(), name ) != 0 ) { continue; }
		std::size_t p = name.size();
		if( p < line.size() && line[p] != ' ' && line[p] != '\t' && line[p] != '=' && line[p] != '+' && line[p] != ':' && line[p] != '?' && line[p] != '!' ) { continue; }
		while( p < line.size() && ( line[p] == ' ' || line[p] == '\t' ) ) { ++p; }
		std::string op;
		while( p < line.size() && line[p] != '=' && ( line[p] == '+' || line[p] == ':' || line[p] == '?' || line[p] == '!' ) ) { op += line[p++]; }
		if( p >= line.size() || line[p] != '=' ) { continue; }
		++assignments;
		if( !op.empty() ) { plain = false; }
		std::string value = line.substr( p + 1 );
		while( !value.empty() && value.back() == '\\' ) {
			value.pop_back();
			std::string next;
			if( !std::getline( is, next ) ) { break; }
			value += " " + next;
		}
		if( assignments == 1 ) { tokens = SplitWhitespace( value ); }
	}
	return assignments == 1 && plain;
}

// The recipe (tab-indented lines) of the Makefile rule whose header line starts with `header`; empty if absent.
static std::string MakefileRecipe( const std::string& makefile, const std::string& header )
{
	std::istringstream is( makefile );
	std::string line, recipe;
	bool found = false;
	while( std::getline( is, line ) ) {
		if( !found ) { if( line.compare( 0, header.size(), header ) == 0 ) { found = true; } continue; }
		if( line.empty() || line[0] != '\t' ) { break; }
		recipe += line + "\n";
	}
	return recipe;
}

static bool Contains( const std::string& hay, const std::string& needle ) { return hay.find( needle ) != std::string::npos; }

static std::string CollapseWhitespace( const std::string& s )
{
	std::string out;
	bool space = false;
	for( char c : s ) {
		if( std::isspace( static_cast<unsigned char>( c ) ) ) { space = true; continue; }
		if( space && !out.empty() ) { out += ' '; }
		space = false;
		out += c;
	}
	return out;
}

// CMake text with `# ...` comments removed (the files checked here keep no '#' inside strings).
static std::string StripCMakeComments( const std::string& s )
{
	std::string out;
	std::istringstream is( s );
	std::string line;
	while( std::getline( is, line ) ) {
		const std::size_t h = line.find( '#' );
		out += ( h == std::string::npos ? line : line.substr( 0, h ) ) + "\n";
	}
	return out;
}

static std::size_t CountOccurrences( const std::string& hay, const std::string& needle )
{
	std::size_t n = 0;
	for( std::size_t p = hay.find( needle ); p != std::string::npos; p = hay.find( needle, p + needle.size() ) ) { ++n; }
	return n;
}

// The quoted/bare items of a CMake `set(NAME item item ...)` (NAME must end at whitespace), with a leading
// "${RISE_LIB}/" removed.  Fails if NAME is set more than once.
static bool CMakeSetItems( const std::string& cmakeRaw, const std::string& name, std::vector<std::string>& items )
{
	const std::string cmake = StripCMakeComments( cmakeRaw );   // a `# comment (with parens)` must not end the set()
	const std::string key = "set(" + name;
	int sets = 0;
	for( std::size_t p = cmake.find( key ); p != std::string::npos; p = cmake.find( key, p + 1 ) ) {
		const std::size_t after = p + key.size();
		if( ( p > 0 && cmake[p - 1] != '\n' ) || after >= cmake.size() || !std::isspace( static_cast<unsigned char>( cmake[after] ) ) ) { continue; }
		const std::size_t close = cmake.find( ')', p );
		if( close == std::string::npos ) { return false; }
		if( ++sets > 1 ) { return false; }
		for( std::string tok : SplitWhitespace( cmake.substr( after, close - after ) ) ) {
			if( tok.size() >= 2 && tok.front() == '"' && tok.back() == '"' ) { tok = tok.substr( 1, tok.size() - 2 ); }
			const std::string lib = "${RISE_LIB}/";
			if( tok.compare( 0, lib.size(), lib ) == 0 ) { tok = tok.substr( lib.size() ); }
			items.push_back( tok );
		}
	}
	return sets == 1;
}

static std::string Join( const std::set<std::string>& s )
{
	std::string out;
	for( const std::string& e : s ) { out += ( out.empty() ? "" : ", " ) + e; }
	return out;
}

static bool EndsWith( const std::string& s, const std::string& ending )
{
	return s.size() >= ending.size() && s.compare( s.size() - ending.size(), ending.size(), ending ) == 0;
}

// ---- GPU kernels (RenderCore/metal/*.metal and the headers in RenderCore/kernel/) ----

// The object with this id in project.pbxproj; empty if there is none.
static std::string PbxObject( const std::string& pbx, const std::string& id )
{
	const std::size_t begin = pbx.find( "\n\t\t" + id + " /*" );
	const std::size_t end = begin == std::string::npos ? begin : pbx.find( "\n\t\t};", begin );
	return end == std::string::npos ? std::string() : pbx.substr( begin, end - begin );
}

// The entries of a list `name = ( ... );` of a project.pbxproj object, without quotes and commas.
static std::vector<std::string> PbxList( const std::string& object, const std::string& name )
{
	std::vector<std::string> entries;
	const std::string opening = "\n\t\t\t" + name + " = (\n";
	const std::size_t begin = object.find( opening );
	const std::size_t end = begin == std::string::npos ? begin : object.find( "\n\t\t\t);", begin );
	if( end == std::string::npos ) { return entries; }
	std::istringstream lines( object.substr( begin + opening.size(), end - begin - opening.size() ) );
	std::string line;
	while( std::getline( lines, line ) ) {
		line.erase( 0, line.find_first_not_of( " \t\"" ) );
		line.erase( line.find_last_not_of( " \t\"," ) + 1 );
		entries.push_back( line );
	}
	return entries;
}

// The files that a source includes, in order, with their quotes or angle brackets.
static std::vector<std::string> Includes( const std::string& source )
{
	std::vector<std::string> files;
	std::istringstream lines( StripCommentsPreservingLayout( source ) );
	const std::regex include( "^\\s*#\\s*(?:include|import)\\s*([\"<][^\">]+[\">]).*" );
	std::string line;
	std::smatch match;
	while( std::getline( lines, line ) ) {
		if( std::regex_match( line, match, include ) ) { files.push_back( match[1] ); }
	}
	return files;
}

// True if the first line of code, apart from #pragma once, is an #include.
static bool StartsWithInclude( const std::string& source )
{
	std::istringstream lines( StripCommentsPreservingLayout( source ) );
	std::string line;
	while( std::getline( lines, line ) ) {
		const std::vector<std::string> words = SplitWhitespace( line );
		if( words.empty() || words == std::vector<std::string>{ "#pragma", "once" } ) { continue; }
		return !Includes( line ).empty();
	}
	return false;
}

static void CheckGpuKernels( const fs::path& repoRoot )
{
	const fs::path core = repoRoot / "src" / "Library" / "RenderCore";
	std::set<std::string> kernels, headers;
	bool allInMetalFolder = true;
	for( const fs::directory_entry& e : fs::recursive_directory_iterator( repoRoot / "src" ) ) {
		if( e.path().extension() != ".metal" ) { continue; }
		kernels.insert( e.path().filename().string() );
		if( e.path().parent_path() != core / "metal" ) {
			allInMetalFolder = false;
			std::cout << "  gpu-kernels: not in RenderCore/metal: " << e.path().generic_string() << std::endl;
		}
	}
	for( const fs::directory_entry& e : fs::directory_iterator( core / "kernel" ) ) {
		if( e.path().extension() == ".h" ) { headers.insert( e.path().filename().string() ); }
	}
	Check( !kernels.empty() && allInMetalFolder, "gpu-kernels: every .metal file is in src/Library/RenderCore/metal" );
	Check( headers.count( "KernelPlatform.h" ) == 1, "gpu-kernels: RenderCore/kernel/KernelPlatform.h exists" );

	const std::string metalFolder = "src/Library/RenderCore/metal/";
	const auto checkList = [&]( const std::set<std::string>& listed, const std::string& list ) {
		for( const std::string& k : kernels ) {
			if( !listed.count( k ) ) { std::cout << "  gpu-kernels: " << list << " lacks " << k << std::endl; }
		}
		for( const std::string& l : listed ) {
			if( !kernels.count( l ) ) { std::cout << "  gpu-kernels: " << list << " names a file that does not exist: " << l << std::endl; }
		}
		Check( listed == kernels, "gpu-kernels: " + list + " has exactly the .metal files of RenderCore/metal" );
	};

	// make: SRCMETAL, in the part of Filelist that only macOS reads.
	{
		std::string macPart, otherPart, line;
		std::vector<bool> macOnly;
		std::istringstream lines( SlurpFile( repoRoot / "build" / "make" / "rise" / "Filelist" ) );
		while( std::getline( lines, line ) ) {
			line = line.substr( 0, line.find( '#' ) );
			const std::vector<std::string> words = SplitWhitespace( line );
			const std::string first = words.empty() ? std::string() : words[0];
			if( first == "ifdef" || first == "ifndef" || first == "ifeq" || first == "ifneq" ) {
				macOnly.push_back( first == "ifdef" && words.size() == 2 && words[1] == "IS_MACOS_BUILD" );
			} else if( first == "else" && !macOnly.empty() ) {
				macOnly.back() = false;
			} else if( first == "endif" && !macOnly.empty() ) {
				macOnly.pop_back();
			} else {
				const bool mac = std::find( macOnly.begin(), macOnly.end(), true ) != macOnly.end();
				( mac ? macPart : otherPart ) += line + "\n";
			}
		}
		std::vector<std::string> tokens;
		const bool haveList = MakefileVariableTokens( macPart, "SRCMETAL", tokens );
		Check( haveList, "gpu-kernels: Filelist sets SRCMETAL once, for macOS only" );
		std::set<std::string> listed;
		const std::string prefix = "$(PATHLIBRARY)RenderCore/metal/";
		for( const std::string& t : tokens ) {
			listed.insert( t.compare( 0, prefix.size(), prefix ) == 0 ? t.substr( prefix.size() ) : t );
		}
		checkList( listed, "SRCMETAL in build/make/rise/Filelist" );
		bool clean = !Contains( otherPart, "SRCMETAL" );
		for( const std::string& t : SplitWhitespace( otherPart ) ) {
			clean = clean && !EndsWith( t, ".metal" ) && !EndsWith( t, ".S" );
		}
		Check( clean, "gpu-kernels: Filelist names no .metal and no .S file for other platforms" );
		const std::string makefile = SlurpFile( repoRoot / "build" / "make" / "rise" / "Makefile" );
		Check( Contains( makefile, "build/scripts/compile_metal.sh $(KERNEL_DIR) $(SRCMETAL)" ),
			"gpu-kernels: the Makefile gives SRCMETAL to build/scripts/compile_metal.sh" );
	}

	// Android.
	{
		const fs::path folder = repoRoot / "build" / "cmake" / "rise-android";
		const std::string cmake = StripCMakeComments( SlurpFile( folder / "CMakeLists.txt" ) ) +
			StripCMakeComments( SlurpFile( folder / "rise_sources.cmake" ) );
		Check( !Contains( cmake, "compile_metal" ) && !Contains( cmake, ".metal\"" ) && !Contains( cmake, ".S\"" ),
			"gpu-kernels: the Android build knows nothing of them" );
	}

	// Xcode: a script phase in each target, before the phase that compiles KernelLibraryData.S.
	{
		const std::string pbx = SlurpFile( repoRoot / "build" / "XCode" / "rise" / "rise.xcodeproj" / "project.pbxproj" );
		for( const std::string& k : kernels ) {
			Check( Contains( pbx, "lastKnownFileType = sourcecode.metal; path = " + k + ";" ),
				"gpu-kernels: project.pbxproj has a file reference for " + k );
		}
		Check( !Contains( pbx, ".metal in Sources */" ),
			"gpu-kernels: no Xcode target compiles a .metal file itself, with Xcode's own options" );

		const std::size_t begin = pbx.find( "/* Begin PBXNativeTarget section */" );
		const std::size_t end = begin == std::string::npos ? begin : pbx.find( "/* End PBXNativeTarget section */", begin );
		const std::string section = end == std::string::npos ? std::string() : pbx.substr( begin, end - begin );
		const std::regex object( "\n\t\t([0-9A-Z]{24}) /\\* ([^*]+) \\*/ = \\{" );
		int targets = 0;
		for( std::sregex_iterator t( section.begin(), section.end(), object ), none; t != none; ++t ) {
			const std::string target = "Xcode target " + ( *t )[2].str();
			const std::vector<std::string> phases = PbxList( PbxObject( pbx, ( *t )[1] ), "buildPhases" );
			std::size_t sourcesAt = phases.size(), scriptAt = phases.size();
			std::string script;
			for( std::size_t i = 0; i < phases.size(); ++i ) {
				const std::string phase = PbxObject( pbx, phases[i].substr( 0, 24 ) );
				if( Contains( phase, "isa = PBXSourcesBuildPhase;" ) ) { sourcesAt = i; }
				if( Contains( phase, "$SRCROOT/../../../build/scripts/compile_metal.sh" ) ) { scriptAt = i; script = phase; }
			}
			++targets;
			Check( scriptAt < sourcesAt && sourcesAt < phases.size(), "gpu-kernels: " + target + " runs compile_metal.sh before it compiles" );
			std::set<std::string> listed;
			bool scriptIsInput = false;
			for( const std::string& input : PbxList( script, "inputPaths" ) ) {
				const std::string root = "$(SRCROOT)/../../../";
				if( input == root + "build/scripts/compile_metal.sh" ) {
					scriptIsInput = true;
				} else {
					const std::string prefix = root + metalFolder;
					listed.insert( input.compare( 0, prefix.size(), prefix ) == 0 ? input.substr( prefix.size() ) : input );
				}
			}
			checkList( listed, "the script phase of " + target );
			Check( scriptIsInput && Contains( script, "dependencyFile = \"$(DERIVED_FILE_DIR)/KernelLibrary.d\";" ) &&
				PbxList( script, "outputPaths" ) == std::vector<std::string>{ "$(DERIVED_FILE_DIR)/KernelLibrary.generated.inc" },
				"gpu-kernels: " + target + " compiles the kernels again when the script or a kernel header changes" );
		}
		Check( targets >= 3, "gpu-kernels: project.pbxproj has the targets rise, RISE-GUI and rise-sim" );
	}

	// The hash of the kernel sources covers RenderCore/ only, and a program compiled at run time sees only the
	// kernel headers.  KernelPlatform.h sets the math mode, so it comes before all other code.
	{
		std::vector<std::string> bad;
		for( const std::string& k : kernels ) {
			const std::string source = SlurpFile( core / "metal" / k );
			const std::vector<std::string> includes = Includes( source );
			if( !StartsWithInclude( source ) || includes[0].compare( 0, 11, "\"../kernel/" ) != 0 ) {
				bad.push_back( k + ": the first line of code does not include a kernel header" );
			}
			for( const std::string& i : includes ) {
				const std::string name = i.size() > 12 ? i.substr( 11, i.size() - 12 ) : std::string();
				if( i[0] == '"' && ( i.compare( 0, 11, "\"../kernel/" ) != 0 || !headers.count( name ) ) ) {
					bad.push_back( k + ": includes " + i + ", which is not in RenderCore/kernel" );
				}
			}
		}
		for( const std::string& h : headers ) {
			if( h == "KernelPlatform.h" ) { continue; }
			const std::string source = SlurpFile( core / "kernel" / h );
			const std::vector<std::string> includes = Includes( source );
			if( !StartsWithInclude( source ) ) { bad.push_back( h + ": the first line after #pragma once does not include a kernel header" ); }
			for( const std::string& i : includes ) {
				if( i[0] != '"' || !headers.count( i.substr( 1, i.size() - 2 ) ) ) {
					bad.push_back( h + ": includes " + i + ", which is not in RenderCore/kernel" );
				}
			}
		}
		for( const std::string& b : bad ) { std::cout << "  gpu-kernels: " << b << std::endl; }
		Check( bad.empty(), "gpu-kernels: kernel sources include only headers of RenderCore/kernel, and those first" );
	}
}

int main()
{
	std::cout << "=== BuildParityTest ===" << std::endl;

	const fs::path testsDir = FindTestsDir();
	Check( !testsDir.empty(), "tests/ directory located" );
	if( testsDir.empty() ) {
		std::cout << std::endl << passCount << " passed, " << failCount << " failed." << std::endl;
		return failCount == 0 ? 0 : 1;
	}
	const fs::path repoRoot = testsDir.parent_path();

	int scanned = 0;
    // /Yu ignores every #include and declaration before the through-header ("pch.h") on Windows.
    // Validate EVERY /Yu-compiled <ClCompile> entry in build/VS2022/Library/Library.vcxproj.
    {
        const fs::path vcxDir = testsDir.parent_path() / "build/VS2022/Library";
        std::ifstream vcxIn( vcxDir / "Library.vcxproj" );
        const std::string vcxAll( ( std::istreambuf_iterator<char>( vcxIn ) ), std::istreambuf_iterator<char>() );
        WindowsInfo( !vcxAll.empty(), "Library.vcxproj readable for /Yu PCH audit" );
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
        WindowsInfo( pchViolations.empty(),
               "Library.vcxproj /Yu PCH hygiene: every /Yu ClCompile TU includes \"pch.h\" before any other #include or declaration" );
    }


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
		if( f.filename() == "BuildParityTest.cpp" || f.filename() == "AbiAndCodeInvariantsTest.cpp" ) { continue; }
		const std::string relLabel = f.lexically_relative( testsDir ).generic_string();
		++scanned;

		const std::string src = SlurpFile( f );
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
	Check( scanned > 0, "scanned at least one test file" );
	for( const std::string& o : unguardedPosixIncludes ) {
		std::cout << "  DL-632 unguarded POSIX header/symbol/path in tests/ (_WIN32 active): " << o << std::endl;
	}
	// Windows is unmaintained: the tests/ portability scan reports, never fails.
	// The scanner's own self-tests above stay fatal (pure logic, no Windows source).
	WindowsInfo( unguardedPosixIncludes.empty(),
	       "DL-632: no unguarded POSIX-only headers, unshimmed POSIX functions, unguarded M_PI/M_E math macros, or hardcoded /tmp scratch paths active under _WIN32 in tests/" );

	// Optional encoder fail-closed guards (ChunkParserRegistry.cpp)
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

	}

	// Renderer build-identity flags across all 4 build systems
	{
		const std::string generator = SlurpFile( repoRoot/"tools"/"generate_renderer_build_identity_header.py" );
		const std::string makefile = SlurpFile( repoRoot/"build"/"make"/"rise"/"Makefile" );
		const std::string android = SlurpFile( repoRoot/"build"/"cmake"/"rise-android"/"CMakeLists.txt" );
		const std::string visualStudio = SlurpFile( repoRoot/"build"/"VS2022"/"Library"/"Library.vcxproj" );
		const std::string xcode = SlurpFile( repoRoot/"build"/"XCode"/"rise"/"rise.xcodeproj"/"project.pbxproj" );
		for( const char* option : { "--fp-contraction", "--optimization-mode", "--lto-mode" } ) {
			Check( generator.find(option) != std::string::npos &&
				makefile.find(option) != std::string::npos && android.find(option) != std::string::npos &&
				xcode.find(option) != std::string::npos,
				std::string("every maintained build system pins renderer identity option ")+option );
			WindowsInfo( visualStudio.find(option) != std::string::npos,
				std::string("VS2022 pins renderer identity option ")+option );
		}
		Check( android.find("add_custom_target(rise_renderer_build_identity") != std::string::npos &&
			android.find("add_dependencies(rise rise_renderer_build_identity)") != std::string::npos,
			"Android regenerates build identity per build" );
		WindowsInfo( visualStudio.find("<DisableFastUpToDateCheck>true</DisableFastUpToDateCheck>") != std::string::npos &&
			visualStudio.find("generate_renderer_build_identity_header.py") != std::string::npos,
			"Windows referenced-library builds always regenerate checkout-wide build identity" );
	}

	// Strict-FP parity (Phase 0 slice 3): the Makefile's STRICT_FP_LIB_SRCS / STRICT_FP_LIB_MM_SRCS is the single
	// list of library translation units compiled without fast-math or FP contraction (production librise.a and the
	// test library both derive from it).  Library.vcxproj (Strict FP + NotUsing PCH), project.pbxproj (all targets)
	// and rise-android/CMakeLists.txt must carry the same set.  The few differences that exist TODAY are recorded
	// below as known gaps: closing one changes that platform's production numerics, so it needs the owner's
	// approval, and the check fails the moment a gap is closed so the entry gets deleted.
	{
		const std::string makefile = SlurpFile( repoRoot/"build"/"make"/"rise"/"Makefile" );
		const std::string androidCmake = SlurpFile( repoRoot/"build"/"cmake"/"rise-android"/"CMakeLists.txt" );
		const std::string testsCmake = SlurpFile( repoRoot/"build"/"cmake"/"rise-tests"/"CMakeLists.txt" );
		const std::string vcxAll = SlurpFile( repoRoot/"build"/"VS2022"/"Library"/"Library.vcxproj" );
		const std::string pbxTxt = SlurpFile( repoRoot/"build"/"XCode"/"rise"/"rise.xcodeproj"/"project.pbxproj" );

		std::vector<std::string> cppTokens, mmTokens;
		const bool haveLists = MakefileVariableTokens( makefile, "STRICT_FP_LIB_SRCS", cppTokens ) &&
			MakefileVariableTokens( makefile, "STRICT_FP_LIB_MM_SRCS", mmTokens );
		Check( haveLists && !cppTokens.empty() && !mmTokens.empty(), "strict-fp: Makefile defines STRICT_FP_LIB_SRCS and STRICT_FP_LIB_MM_SRCS" );

		const std::set<std::string> strictCpp( cppTokens.begin(), cppTokens.end() );
		const std::set<std::string> strictMm( mmTokens.begin(), mmTokens.end() );
		Check( strictCpp.size() == cppTokens.size() && strictMm.size() == mmTokens.size(), "strict-fp: Makefile strict lists have no duplicates" );
		Check( std::is_sorted( cppTokens.begin(), cppTokens.end() ) && std::is_sorted( mmTokens.begin(), mmTokens.end() ),
			"strict-fp: Makefile strict lists are sorted (one path per line)" );
		{
			std::vector<std::string> missing;
			for( const std::string& f : cppTokens ) { if( f.size() < 5 || f.substr( f.size() - 4 ) != ".cpp" || !fs::exists( repoRoot/"src"/"Library"/f ) ) missing.push_back( f ); }
			for( const std::string& f : mmTokens ) { if( f.size() < 4 || f.substr( f.size() - 3 ) != ".mm" || !fs::exists( repoRoot/"src"/"Library"/f ) ) missing.push_back( f ); }
			for( const std::string& m : missing ) { std::cout << "  strict-fp list entry is not a source file: " << m << std::endl; }
			Check( missing.empty(), "strict-fp: every STRICT_FP_LIB_SRCS / _MM_SRCS entry is a .cpp / .mm under src/Library" );
		}

		// Production, test-library and strict-test rules: header AND recipe (strict flags, right compile mode).
		{
			struct RuleCheck { const char* header; const char* what; bool objc; };
			const RuleCheck rules[] = {
				{ "$(STRICT_FP_LIB_OBJS) : $(PATHLIBRARY)%.o : $(PATHLIBRARY)%.cpp", "production .cpp strict rule", false },
				{ "$(STRICT_FP_LIB_MM_OBJS) : $(PATHLIBRARY)%.o : $(PATHLIBRARY)%.mm", "production .mm strict rule", true },
				{ "$(filter $(OBJTESTLIB),$(TEST_SAFE_FP32_OBJS)) : $(TESTOBJ_DIR)%.o : ../../../%.cpp", "test-library .cpp strict rule", false },
				{ "$(filter $(OBJTESTLIB),$(TEST_SAFE_FP32_MM_OBJS)) : $(TESTOBJ_DIR)%.o : ../../../%.mm", "test-library .mm strict rule", true },
				{ "$(addsuffix .o,$(addprefix $(PATHTESTS),$(STRICT_FP_TESTS))) : $(PATHTESTS)%.o : $(PATHTESTS)%.cpp", "STRICT_FP_TESTS strict rule", false } };
			for( const RuleCheck& r : rules ) {
				const std::string recipe = MakefileRecipe( makefile, r.header );
				Check( !recipe.empty() && Contains( recipe, "-fno-fast-math" ) && Contains( recipe, "-ffp-contract=off" ) &&
					Contains( recipe, "filter-out -ffast-math" ) && Contains( recipe, "-c $< -o $@" ) &&
					( !r.objc || ( Contains( recipe, "-x objective-c++" ) && Contains( recipe, "-fobjc-arc" ) ) ),
					std::string( "strict-fp: " ) + r.what + " has its header and a strict-flag recipe" );
			}
		}
		Check( makefile.find( "TEST_SAFE_FP32_OBJS = $(addprefix $(TESTOBJ_DIR)src/Library/,$(STRICT_FP_LIB_SRCS:.cpp=.o))" ) != std::string::npos &&
			makefile.find( "TEST_SAFE_FP32_MM_OBJS = $(addprefix $(TESTOBJ_DIR)src/Library/,$(STRICT_FP_LIB_MM_SRCS:.mm=.o))" ) != std::string::npos &&
			makefile.find( "STRICT_FP_LIB_OBJS = $(addprefix $(PATHLIBRARY),$(STRICT_FP_LIB_SRCS:.cpp=.o))" ) != std::string::npos &&
			makefile.find( "STRICT_FP_LIB_MM_OBJS = $(addprefix $(PATHLIBRARY),$(STRICT_FP_LIB_MM_SRCS:.mm=.o))" ) != std::string::npos,
			"strict-fp: object lists (production and test library) derive from STRICT_FP_LIB_SRCS / _MM_SRCS" );
		// Allow-list (a): every non-comment Makefile line that mentions -fno-fast-math / -ffp-contract must be the
		// recipe of one of the known strict rules.  Backslash-split recipes and comments above a header are fine.
		{
			std::string joined;   // backslash continuations folded into one line
			for( std::size_t i = 0; i < makefile.size(); ++i ) {
				if( makefile[i] == '\\' && i + 1 < makefile.size() && makefile[i + 1] == '\n' ) { joined += ' '; ++i; continue; }
				joined += makefile[i];
			}
			const std::set<std::string> allowedHeaders = {
				"$(STRICT_FP_LIB_OBJS) : $(PATHLIBRARY)%.o : $(PATHLIBRARY)%.cpp",
				"$(STRICT_FP_LIB_MM_OBJS) : $(PATHLIBRARY)%.o : $(PATHLIBRARY)%.mm",
				"$(filter $(OBJTESTLIB),$(TEST_SAFE_FP32_OBJS)) : $(TESTOBJ_DIR)%.o : ../../../%.cpp",
				"$(filter $(OBJTESTLIB),$(TEST_SAFE_FP32_MM_OBJS)) : $(TESTOBJ_DIR)%.o : ../../../%.mm",
				"$(addsuffix .o,$(addprefix $(PATHTESTS),$(STRICT_FP_TESTS))) : $(PATHTESTS)%.o : $(PATHTESTS)%.cpp $(TEST_MODE_STAMP)",
				"$(PATHTOOLS)fire_simulator.o : $(PATHTOOLS)fire_simulator.cpp",
				"$(PATHTESTS)fire_production_fp64/%.o : $(PATHTESTS)fire_production_fp64/%.cpp",
				"$(PATHTESTS)fire_production_trace/%.o : $(PATHTESTS)fire_production_trace/%.cpp" };
			std::vector<std::string> stray, badFlag;
			std::istringstream is( joined );
			std::string line, header;
			while( std::getline( is, line ) ) {
				const std::size_t f = line.find_first_not_of( " \t" );
				if( f == std::string::npos || line[f] == '#' ) { continue; }
				const bool recipe = line[0] == '\t';
				if( !recipe ) { header = CollapseWhitespace( line ); }
				if( !Contains( line, "-fno-fast-math" ) && !Contains( line, "-ffp-contract" ) ) { continue; }
				if( !recipe || !allowedHeaders.count( header ) ) { stray.push_back( CollapseWhitespace( line ).substr( 0, 120 ) ); continue; }
				// (c) a strict recipe never turns fast-math or fast/on contraction back on.
				std::string r = line;
				const std::string keep = "filter-out -ffast-math,";
				for( std::size_t k = r.find( keep ); k != std::string::npos; k = r.find( keep ) ) { r.erase( k, keep.size() ); }
				if( Contains( r, "-ffast-math" ) || Contains( r, "-ffp-contract=fast" ) || Contains( r, "-ffp-contract=on" ) ||
					Contains( r, "/fp:fast" ) ) { badFlag.push_back( header ); }
			}
			for( const std::string& s : stray ) { std::cout << "  strict-fp flags outside the known strict recipes: " << s << std::endl; }
			for( const std::string& s : badFlag ) { std::cout << "  strict-fp recipe re-enables fast math / contraction: " << s << std::endl; }
			Check( stray.empty(), "strict-fp: -fno-fast-math / -ffp-contract appear only in the known strict Makefile recipes" );
			Check( badFlag.empty(), "strict-fp: no strict Makefile recipe re-enables -ffast-math or -ffp-contract=fast/on" );
		}
		// Allow-list (b): the strict variables are assigned exactly once, in the canonical form, at column 0 with
		// plain `=` (no +=, :=, ?=, override/export prefix, define, target-specific assignment).
		{
			const std::map<std::string, std::string> canonical = {
				{ "STRICT_FP_LIB_SRCS", "" }, { "STRICT_FP_LIB_MM_SRCS", "" }, { "STRICT_FP_TESTS", "" },
				{ "STRICT_FP_LIB_OBJS", "$(addprefix $(PATHLIBRARY),$(STRICT_FP_LIB_SRCS:.cpp=.o))" },
				{ "STRICT_FP_LIB_MM_OBJS", "$(addprefix $(PATHLIBRARY),$(STRICT_FP_LIB_MM_SRCS:.mm=.o))" },
				{ "TEST_SAFE_FP32_OBJS", "$(addprefix $(TESTOBJ_DIR)src/Library/,$(STRICT_FP_LIB_SRCS:.cpp=.o))" },
				{ "TEST_SAFE_FP32_MM_OBJS", "$(addprefix $(TESTOBJ_DIR)src/Library/,$(STRICT_FP_LIB_MM_SRCS:.mm=.o))" },
				{ "STRICT_FP_LIBRARY_FLAG_TESTS", "FireProductionCalibrationTest FireSequenceTest" },
				{ "STRICT_FP_TEST_CPPFLAGS_FOR", "$(if $(filter $(1),$(STRICT_FP_LIBRARY_FLAG_TESTS)),$(CPPFLAGS),$(call TEST_CPPFLAGS_FOR,$(1)))" },
				{ "STRICT_FP_TEST_CXXFLAGS_FOR", "$(if $(filter $(1),$(STRICT_FP_LIBRARY_FLAG_TESTS)),$(CXXFLAGS),$(call TEST_CXXFLAGS_FOR,$(1)))" } };
			const std::regex assign( "(STRICT_FP_[A-Za-z0-9_]*|TEST_SAFE_FP32_[A-Za-z0-9_]*)[ \\t]*([:+?!]*)=" );
			const std::regex defineRe( "^[ \\t]*define[ \\t]+(STRICT_FP_|TEST_SAFE_FP32_)" );
			std::map<std::string, int> seen;
			std::vector<std::string> bad;
			std::istringstream is( makefile );
			std::string line;
			while( std::getline( is, line ) ) {
				const std::size_t f = line.find_first_not_of( " \t" );
				if( f == std::string::npos || line[f] == '#' ) { continue; }
				if( std::regex_search( line, defineRe ) ) { bad.push_back( line ); continue; }
				for( std::sregex_iterator it( line.begin(), line.end(), assign ), end; it != end; ++it ) {
					const std::string name = ( *it )[1].str();
					const bool ok = it->position( 0 ) == 0 && ( *it )[2].str().empty() && canonical.count( name );
					if( !ok ) { bad.push_back( line ); continue; }
					++seen[name];
					const std::string& want = canonical.at( name );
					if( !want.empty() ) {
						std::string value = line.substr( it->position( 0 ) + it->length( 0 ) );
						if( CollapseWhitespace( value ) != want ) { bad.push_back( line ); }
					}
				}
			}
			for( const auto& c : canonical ) { if( seen[c.first] != 1 ) { bad.push_back( c.first + " assigned " + std::to_string( seen[c.first] ) + " times" ); } }
			for( const std::string& s : bad ) { std::cout << "  strict-fp non-canonical assignment: " << s << std::endl; }
			Check( bad.empty(), "strict-fp: STRICT_FP_* / TEST_SAFE_FP32_* are assigned once each, in canonical form" );
		}

		// Xcode: every PBXBuildFile of a strict file (all targets) carries the flags, and no other file does.
		{
			std::set<std::string> pbxStrict;
			std::set<std::string> expectedBase;
			for( const std::string& f : strictCpp ) { expectedBase.insert( fs::path( f ).filename().string() ); }
			for( const std::string& f : strictMm ) { expectedBase.insert( fs::path( f ).filename().string() ); }
			std::map<std::string, int> okLines, badLines;
			std::istringstream is( pbxTxt );
			std::string line;
			while( std::getline( is, line ) ) {
				const std::size_t inSrc = line.find( " in Sources */ = {isa = PBXBuildFile;" );
				if( inSrc == std::string::npos ) { continue; }
				const std::size_t cm = line.rfind( "/* ", inSrc );
				if( cm == std::string::npos ) { continue; }
				const std::string base = line.substr( cm + 3, inSrc - ( cm + 3 ) );
				const bool strict = line.find( "-fno-fast-math" ) != std::string::npos && line.find( "-ffp-contract=off" ) != std::string::npos &&
					line.find( "-ffast-math" ) == std::string::npos && line.find( "-ffp-contract=fast" ) == std::string::npos &&
					line.find( "-ffp-contract=on" ) == std::string::npos;
				const bool anyStrictFlag = line.find( "-fno-fast-math" ) != std::string::npos || line.find( "-ffp-contract=off" ) != std::string::npos;
				if( expectedBase.count( base ) ) { ( strict ? okLines : badLines )[base]++; }
				else if( anyStrictFlag ) { pbxStrict.insert( base ); }
			}
			std::set<std::string> notStrict, notFound;
			for( const std::string& b : expectedBase ) {
				if( badLines[b] > 0 ) { notStrict.insert( b ); }
				if( okLines[b] == 0 ) { notFound.insert( b ); }
			}
			if( !notStrict.empty() ) { std::cout << "  pbxproj build file not strict: " << Join( notStrict ) << std::endl; }
			if( !notFound.empty() ) { std::cout << "  pbxproj strict file missing: " << Join( notFound ) << std::endl; }
			if( !pbxStrict.empty() ) { std::cout << "  pbxproj strict but not in STRICT_FP_LIB lists: " << Join( pbxStrict ) << std::endl; }
			Check( notStrict.empty() && notFound.empty() && pbxStrict.empty(),
				"strict-fp: project.pbxproj strict set (every target) == STRICT_FP_LIB_SRCS + STRICT_FP_LIB_MM_SRCS" );
		}

		// Library.vcxproj: Strict FP and NotUsing PCH for exactly the strict .cpp TUs (the .mm ones are macOS-only).
		// Known gaps (owner approval needed: these are /fp:precise on Windows today): the fire-adjacent tables,
		// records, optics, sequence, cache and schema TUs.  Extra: the Windows stub of a strict Metal TU.
		const std::set<std::string> vcxKnownGap = {
			"Simulation/Fire/FireParameterSchema.cpp", "Utilities/FireOptics.cpp", "Utilities/FireProductionTables.cpp",
			"Utilities/FireSequence.cpp", "Utilities/FireSequenceCache.cpp", "Utilities/FireSimulationRecords.cpp" };
		const std::set<std::string> vcxExtra = { "Utilities/FireProductionProjectionUnsupported.cpp" };
		{
			// Only plain, unconditional <FloatingPointModel>Strict</...> elements inside <ClCompile>, never in an
			// ItemDefinitionGroup (a conditional or project-wide model would make the per-TU comparison below lie).
			const std::size_t all = CountOccurrences( vcxAll, "<FloatingPointModel" );
			Check( all == CountOccurrences( vcxAll, "<FloatingPointModel>Strict</FloatingPointModel>" ),
				"strict-fp: every <FloatingPointModel> in Library.vcxproj is a plain, unconditional Strict element" );
			bool inDefaults = false;
			for( std::size_t g = vcxAll.find( "<ItemDefinitionGroup" ); g != std::string::npos; g = vcxAll.find( "<ItemDefinitionGroup", g + 1 ) ) {
				const std::size_t e = vcxAll.find( "</ItemDefinitionGroup>", g );
				if( e == std::string::npos || vcxAll.substr( g, e - g ).find( "<FloatingPointModel" ) != std::string::npos ) { inDefaults = true; }
			}
			Check( !inDefaults, "strict-fp: Library.vcxproj sets no FloatingPointModel inside an ItemDefinitionGroup" );
			Check( std::includes( strictCpp.begin(), strictCpp.end(), vcxKnownGap.begin(), vcxKnownGap.end() ),
				"strict-fp: vcxproj known gaps are all members of STRICT_FP_LIB_SRCS" );
		}
		{
			std::set<std::string> vcxStrict, vcxStrictNoPch, vcxAllTus, vcxStrictBad;
			std::size_t pos = 0;
			const std::string prefix = "..\\..\\..\\src\\Library\\";
			while( ( pos = vcxAll.find( "<ClCompile Include=\"", pos ) ) != std::string::npos ) {
				const std::size_t q1 = pos + 20;
				const std::size_t q2 = vcxAll.find( '"', q1 );
				if( q2 == std::string::npos ) break;
				std::string inc = vcxAll.substr( q1, q2 - q1 );
				const std::size_t tagClose = vcxAll.find( '>', q2 );
				if( tagClose == std::string::npos ) break;
				std::string meta;
				if( vcxAll[tagClose - 1] != '/' ) {
					const std::size_t endTag = vcxAll.find( "</ClCompile>", tagClose );
					if( endTag == std::string::npos ) break;
					meta = vcxAll.substr( tagClose + 1, endTag - ( tagClose + 1 ) );
					pos = endTag + 12;
				} else {
					pos = tagClose + 1;
				}
				if( inc.compare( 0, prefix.size(), prefix ) != 0 ) { continue; }
				inc = inc.substr( prefix.size() );
				for( char& ch : inc ) { if( ch == '\\' ) ch = '/'; }
				vcxAllTus.insert( inc );
				if( meta.find( "<FloatingPointModel>Strict</FloatingPointModel>" ) != std::string::npos ) {
					vcxStrict.insert( inc );
					// (c) no fast model in any form, exactly one model element, no conditional PCH on a strict item.
					if( meta.find( "/fp:fast" ) != std::string::npos || meta.find( "<FloatingPointModel>Fast" ) != std::string::npos ||
						CountOccurrences( meta, "<FloatingPointModel" ) != 1 || meta.find( "<PrecompiledHeader Condition" ) != std::string::npos ) {
						vcxStrictBad.insert( inc );
					}
					if( meta.find( "<PrecompiledHeader>NotUsing</PrecompiledHeader>" ) == std::string::npos ) { vcxStrictNoPch.insert( inc ); }
				}
			}
			std::set<std::string> expected = strictCpp;
			for( const std::string& g : vcxKnownGap ) { expected.erase( g ); }
			for( const std::string& e : vcxExtra ) { expected.insert( e ); }
			std::set<std::string> missing, unexpected, closedGaps;
			for( const std::string& e : expected ) { if( !vcxStrict.count( e ) ) missing.insert( e ); }
			for( const std::string& s : vcxStrict ) { if( !expected.count( s ) ) unexpected.insert( s ); }
			for( const std::string& g : vcxKnownGap ) { if( vcxStrict.count( g ) ) closedGaps.insert( g ); }
			if( !missing.empty() ) { std::cout << "  vcxproj not strict: " << Join( missing ) << std::endl; }
			if( !unexpected.empty() ) { std::cout << "  vcxproj strict but not in the Makefile list: " << Join( unexpected ) << std::endl; }
			if( !closedGaps.empty() ) { std::cout << "  vcxproj known gap closed (delete it from vcxKnownGap): " << Join( closedGaps ) << std::endl; }
			if( !vcxStrictNoPch.empty() ) { std::cout << "  vcxproj strict TU still uses the PCH (C4651-C4653): " << Join( vcxStrictNoPch ) << std::endl; }
			Check( missing.empty() && unexpected.empty() && closedGaps.empty(),
				"strict-fp: Library.vcxproj Strict FP set == STRICT_FP_LIB_SRCS (minus recorded gaps)" );
			Check( vcxStrictNoPch.empty(), "strict-fp: every Strict FP TU in Library.vcxproj is NotUsing PCH" );
			if( !vcxStrictBad.empty() ) { std::cout << "  vcxproj strict item with /fp:fast, a second model or a conditional PCH: " << Join( vcxStrictBad ) << std::endl; }
			Check( vcxStrictBad.empty() && vcxAll.find( "/fp:fast" ) == std::string::npos,
				"strict-fp: no /fp:fast (AdditionalOptions or otherwise) and no conditional PCH or second model on a strict Library.vcxproj item" );
			std::set<std::string> notInVcx;
			for( const std::string& g : vcxKnownGap ) { if( !vcxAllTus.count( g ) ) notInVcx.insert( g ); }
			Check( notInVcx.empty(), "strict-fp: known vcxproj gap entries are real Library.vcxproj TUs" );
		}

		// rise-android: RISE_STRICT_FP_LIB_SRCS.  Known gaps (owner approval needed: fast-math on Android today).
		{
			const std::set<std::string> androidKnownGap = {
				"Simulation/Fire/FireCondensableStream.cpp", "Simulation/Fire/FireParameterSchema.cpp",
				"Simulation/Fire/PremixedBurnerSolver.cpp", "Simulation/Fire/PremixedChemistry.cpp",
				"Simulation/Fire/PremixedProjection.cpp", "Simulation/Fire/PremixedVenturiModel.cpp",
				"Utilities/FireOptics.cpp", "Utilities/FireProductionTables.cpp", "Utilities/FireSequence.cpp",
				"Utilities/FireSequenceCache.cpp", "Utilities/FireSimulationRecords.cpp",
				"Utilities/PremixedChemistryRecords.cpp" };
			Check( std::includes( strictCpp.begin(), strictCpp.end(), androidKnownGap.begin(), androidKnownGap.end() ),
				"strict-fp: Android known gaps are all members of STRICT_FP_LIB_SRCS" );
			std::vector<std::string> items;
			const bool have = CMakeSetItems( androidCmake, "RISE_STRICT_FP_LIB_SRCS", items );
			Check( have && !items.empty(), "strict-fp: rise-android defines RISE_STRICT_FP_LIB_SRCS" );
			const std::set<std::string> got( items.begin(), items.end() );
			std::set<std::string> expected = strictCpp;
			for( const std::string& g : androidKnownGap ) { expected.erase( g ); }
			std::set<std::string> missing, unexpected, closedGaps;
			for( const std::string& e : expected ) { if( !got.count( e ) ) missing.insert( e ); }
			for( const std::string& s : got ) { if( !expected.count( s ) ) unexpected.insert( s ); }
			for( const std::string& g : androidKnownGap ) { if( got.count( g ) ) closedGaps.insert( g ); }
			if( !missing.empty() ) { std::cout << "  android not strict: " << Join( missing ) << std::endl; }
			if( !unexpected.empty() ) { std::cout << "  android strict but not in the Makefile list: " << Join( unexpected ) << std::endl; }
			if( !closedGaps.empty() ) { std::cout << "  android known gap closed (delete it from androidKnownGap): " << Join( closedGaps ) << std::endl; }
			Check( have && missing.empty() && unexpected.empty() && closedGaps.empty(),
				"strict-fp: rise-android strict set == STRICT_FP_LIB_SRCS (minus recorded gaps)" );
			// The one call, as one string, in non-comment text; no other strict option or list extension in the file.
			const std::string code = CollapseWhitespace( StripCMakeComments( androidCmake ) );
			Check( Contains( code, "set_source_files_properties(${RISE_STRICT_FP_LIB_SRCS} PROPERTIES COMPILE_OPTIONS \"-fno-fast-math;-ffp-contract=off\" )" ) &&
				CountOccurrences( code, "-fno-fast-math" ) == 1 && CountOccurrences( code, "-ffp-contract=off" ) == 1 &&
				!Contains( code, "list(APPEND RISE_STRICT_FP_LIB_SRCS" ) && !Contains( code, "list (APPEND RISE_STRICT_FP_LIB_SRCS" ),
				"strict-fp: rise-android applies the strict flags to RISE_STRICT_FP_LIB_SRCS in one call, with no other strict flag or list extension" );
			// (d) no other per-source property call may touch a strict file (or the strict list).
			{
				const std::string canonicalCall = "set_source_files_properties(${RISE_STRICT_FP_LIB_SRCS} PROPERTIES COMPILE_OPTIONS \"-fno-fast-math;-ffp-contract=off\" )";
				std::vector<std::string> touching;
				for( const char* fn : { "set_source_files_properties(", "set_property(SOURCE", "set_property( SOURCE" } ) {
					for( std::size_t p = code.find( fn ); p != std::string::npos; p = code.find( fn, p + 1 ) ) {
						const std::size_t close = code.find( ')', p );
						const std::string call = code.substr( p, close == std::string::npos ? std::string::npos : close - p + 1 );
						if( call == canonicalCall ) { continue; }
						bool hit = Contains( call, "RISE_STRICT_FP_LIB_SRCS" );
						for( const std::string& f : strictCpp ) { hit = hit || Contains( call, "/" + f ); }
						if( hit ) { touching.push_back( call.substr( 0, 100 ) ); }
					}
				}
				for( const std::string& s : touching ) { std::cout << "  android other per-source call names a strict file: " << s << std::endl; }
				Check( touching.empty(), "strict-fp: no other rise-android per-source property call names a strict file" );
			}
		}

		// Strict tests: Makefile STRICT_FP_TESTS == rise-tests RISE_STRICT_FP_TESTS; the FMA-pinned tests stay out.
		{
			std::vector<std::string> mkTests, cmTests, ltoTests;
			const bool haveMk = MakefileVariableTokens( makefile, "STRICT_FP_TESTS", mkTests );
			const bool haveCm = CMakeSetItems( testsCmake, "RISE_STRICT_FP_TESTS", cmTests );
			const bool haveLto = MakefileVariableTokens( makefile, "TESTS_LINK_LTO", ltoTests );
			Check( haveMk && haveCm && !mkTests.empty(), "strict-fp: Makefile STRICT_FP_TESTS and rise-tests RISE_STRICT_FP_TESTS exist" );
			const std::set<std::string> a( mkTests.begin(), mkTests.end() ), b( cmTests.begin(), cmTests.end() );
			std::set<std::string> onlyMk, onlyCm;
			for( const std::string& s : a ) { if( !b.count( s ) ) onlyMk.insert( s ); }
			for( const std::string& s : b ) { if( !a.count( s ) ) onlyCm.insert( s ); }
			if( !onlyMk.empty() ) { std::cout << "  STRICT_FP_TESTS only in Makefile: " << Join( onlyMk ) << std::endl; }
			if( !onlyCm.empty() ) { std::cout << "  STRICT_FP_TESTS only in rise-tests: " << Join( onlyCm ) << std::endl; }
			Check( haveMk && haveCm && onlyMk.empty() && onlyCm.empty(), "strict-fp: Makefile STRICT_FP_TESTS == rise-tests RISE_STRICT_FP_TESTS" );
			Check( Contains( CollapseWhitespace( StripCMakeComments( testsCmake ) ),
				"if(test_name IN_LIST RISE_STRICT_FP_TESTS) target_compile_options(${test_name} PRIVATE /fp:strict) endif()" ),
				"strict-fp: rise-tests applies /fp:strict to tests IN_LIST RISE_STRICT_FP_TESTS" );
			// (e) /fp:strict / /fp:fast nowhere else than the IN_LIST block and the two fp64/trace mirror source sets.
			{
				std::string rest = CollapseWhitespace( StripCMakeComments( testsCmake ) );
				const char* allowed[] = {
					"if(test_name IN_LIST RISE_STRICT_FP_TESTS) target_compile_options(${test_name} PRIVATE /fp:strict) endif()",
					"set_source_files_properties(${FIRE_PRODUCTION_FP64_SOURCES} PROPERTIES COMPILE_OPTIONS \"/fp:strict\")",
					"set_source_files_properties(${FIRE_PRODUCTION_TRACE_SOURCES} PROPERTIES COMPILE_OPTIONS \"/fp:strict\")" };
				int removed = 0;
				for( const char* a : allowed ) {
					const std::size_t k = rest.find( a );
					if( k != std::string::npos ) { rest.erase( k, std::string( a ).size() ); ++removed; }
				}
				Check( removed == 3 && !Contains( rest, "/fp:" ), "strict-fp: rise-tests has no /fp: option outside the IN_LIST block and the two fp64/trace mirror source sets" );
			}
			bool allExist = true;
			for( const std::string& s : a ) { allExist = allExist && fs::exists( testsDir/( s + ".cpp" ) ); }
			Check( allExist, "strict-fp: every strict test has a tests/<Name>.cpp" );
			Check( !a.count( "FireSimulationSolverTest" ) && !a.count( "SSSNearUnityFresnelTest" ) &&
				haveLto && std::find( ltoTests.begin(), ltoTests.end(), "FireSimulationSolverTest" ) != ltoTests.end(),
				"strict-fp: FireSimulationSolverTest stays FMA-pinned (TESTS_LINK_LTO, not strict)" );
		}
	}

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


	// Windows Qt6 Theme:: symbol cross-check + 5-project src/Library/ parity + MSVC flags
	{
		const fs::path winGuiDir = repoRoot / "build" / "VS2022" / "RISE-GUI";
		const std::string vcxproj = SlurpFile( winGuiDir / "RISE-GUI.vcxproj" );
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
			WindowsInfo( !themeSymbols.empty() && badThemeRefs.empty(),
			       "win-gui-parity: every Theme::<ident> reference in build/VS2022/RISE-GUI/*.{h,cpp} is declared in Theme.h" );
		}

		const std::string cmakeTests = SlurpFile( repoRoot / "build" / "cmake" / "rise-tests" / "CMakeLists.txt" );
		WindowsInfo( cmakeTests.find( "\"${VCPKG_INCLUDE}/OpenEXR\"" ) != std::string::npos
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

			WindowsInfo( libVcx.find( "/utf-8" ) != std::string::npos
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
			WindowsInfo( !vcxCpp.empty() && vcxCpp == fltCpp && !vcxH.empty() && vcxH == fltH,
			       "vs2022-parity: Library.vcxproj and Library.vcxproj.filters match 1-to-1 on ClCompile and ClInclude" );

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
					if( EndsWith( tail, ".cpp" ) || EndsWith( tail, ".mm" ) || EndsWith( tail, ".S" ) ) {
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
				"Simulation/Fire/PremixedBurnerMac.mm",
				"RenderCore/metal/KernelLibraryMac.mm",
				"RenderCore/metal/KernelLibraryData.S",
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
				"Simulation/Fire/PremixedBurnerMac.mm",
				"RenderCore/metal/KernelLibraryMac.mm",
				"RenderCore/metal/KernelLibraryData.S",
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
				"Simulation/Fire/PremixedBurnerUnsupported.cpp",
				"RenderCore/metal/KernelLibraryUnsupported.cpp",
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
				if( ext == ".cpp" || ext == ".mm" || ext == ".S" ) {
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
			// VS2022 (Windows) is unmaintained: its drift is informational only.
			std::vector<std::string> maintainedMissing, windowsMissing;
			for( const std::string& m : missingBuildRefs ) {
				( m.find( "Library.vcxproj" ) != std::string::npos ? windowsMissing : maintainedMissing ).push_back( m );
			}
			for( const std::string& m : maintainedMissing ) {
				std::cout << "  build-parity: " << m << std::endl;
			}
			for( const std::string& m : windowsMissing ) {
				std::cout << "  build-parity (windows, informational): " << m << std::endl;
			}
			Check( maintainedMissing.empty(),
			       "maintained-build-list-parity: every non-exempt src/Library/**/*.{cpp,mm,S,h} matches disk 1-to-1 across Filelist, rise_sources.cmake, and project.pbxproj (refs + Sources phases)" );
			WindowsInfo( windowsMissing.empty(),
			       "vs2022-parity: every src/Library/**/*.{cpp,h} is present in Library.vcxproj" );
		}
	}


	CheckGpuKernels( repoRoot );

	// Metal ARC contract for the *Mac.mm files with Metal objects (folded from tools/test_fire_metal_arc_contract.py)
	{
		const std::string pbxTxt = SlurpFile( repoRoot / "build" / "XCode" / "rise" / "rise.xcodeproj" / "project.pbxproj" );
		const char* kArcFiles[] = {
			"Utilities/FireProductionAdvectionMac.mm",
			"Utilities/FireProductionProjectionMac.mm",
			"Utilities/FireProductionForceMac.mm",
			"Utilities/FireProductionComputeMac.mm",
			"Simulation/Fire/PremixedBurnerMac.mm",
			"RenderCore/metal/KernelLibraryMac.mm"
		};
		for( const char* relPath : kArcFiles ) {
			const std::string src = SlurpFile( repoRoot / "src" / "Library" / relPath );
			const std::string fname = fs::path( relPath ).filename().string();
			const std::size_t impPos = src.find( "#import <Foundation/Foundation.h>" );
			const std::size_t arcPos = src.find( "#if !__has_feature(objc_arc)" );
			Check( impPos != std::string::npos && arcPos != std::string::npos && arcPos < impPos,
			       std::string("Metal ARC compile guard precedes Foundation import in ") + fname );

			// Verify every PBXBuildFile entry carries -fobjc-arc (and never -fno-objc-arc after it).
			std::size_t hits = 0;
			bool allArc = true;
			std::size_t pos = 0;
			const std::string needle = std::string( fname ) + " in Sources";
			while( ( pos = pbxTxt.find( needle, pos ) ) != std::string::npos ) {
				const std::size_t lineStart = pbxTxt.rfind( '\n', pos );
				const std::size_t lineEnd = pbxTxt.find( '\n', pos );
				const std::size_t startIdx = ( lineStart == std::string::npos ) ? 0 : lineStart + 1;
				const std::string line = pbxTxt.substr( startIdx, lineEnd == std::string::npos ? std::string::npos : lineEnd - startIdx );
				if( line.find( "isa = PBXBuildFile;" ) != std::string::npos ) {
					const std::size_t arcFlag = line.rfind( "-fobjc-arc" );
					const std::size_t noArcFlag = line.rfind( "-fno-objc-arc" );
					if( arcFlag == std::string::npos || ( noArcFlag != std::string::npos && noArcFlag > arcFlag ) ) {
						allArc = false;
					}
					++hits;
				}
				pos += needle.size();
			}
			Check( hits >= 2 && allArc,
			       std::string("project.pbxproj enables -fobjc-arc on all Xcode PBXBuildFile targets for ") + fname );
		}
	}

	std::cout << std::endl
	          << "(scanned " << scanned << " test files) "
	          << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
