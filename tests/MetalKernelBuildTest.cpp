//////////////////////////////////////////////////////////////////////
//
//  MetalKernelBuildTest.cpp - The GPU kernels, from source to result:
//      1. The build embedded the sources of this checkout
//      2. The kernels compute the right numbers with relaxed math, from the
//         embedded library and from a program compiled at run time
//      3. A program compiled at run time sees every kernel header; its
//         messages name file and line; a warning fails it while a test asks
//      4. Which #include lines ExpandKernelIncludes replaces and refuses
//      5. A kernel header in a C++ file
//    Without Metal: every function says that there are no GPU kernels.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/RenderCore/kernel/BuildCheck.h"
#include "../src/Library/RenderCore/metal/KernelLibrary.h"
#include "../src/Library/Utilities/RISECBOR64.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <type_traits>

using namespace RISE::RenderCore;
namespace fs = std::filesystem;

static int passCount = 0;
static int failCount = 0;

static bool Check( const bool condition, const std::string& testName )
{
	if( condition ) { passCount++; }
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
	return condition;
}

static bool Contains( const std::string& text, const std::string& part )
{
	return text.find( part ) != std::string::npos;
}

static std::string Slurp( const fs::path& file )
{
	std::ifstream in( file, std::ios::binary );
	return std::string( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
}

static std::string Hash( const std::string& text )
{
	return RISE::RISECBOR64::SHA256Hex( reinterpret_cast<const unsigned char*>( text.data() ), text.size() );
}

// The files of a folder with one extension, sorted by name.
static std::set<fs::path> Files( const fs::path& folder, const std::string& extension )
{
	std::set<fs::path> files;
	for( const fs::directory_entry& e : fs::directory_iterator( folder ) ) {
		if( e.path().extension() == extension ) { files.insert( e.path() ); }
	}
	return files;
}

static void TestCPlusPlus()
{
	static_assert( std::is_same<rc64::Real, double>::value, "a kernel header in a C++ file means FP64" );
	const double a = 0.1, b = 0.2;
	Check( rc64::BuildCheckAdd( a, b ) == a + b, "C++: the add function of BuildCheck.h" );
}

static void TestEmbeddedSources( const EmbeddedKernels& kernels, const fs::path& core )
{
	std::string listing;
	std::size_t count = 0;
	for( const fs::path& file : Files( core / "kernel", ".h" ) ) {
		const std::string name = file.filename().string();
		const std::string text = Slurp( file );
		listing += Hash( text ) + "  kernel/" + name + "\n";
		if( Check( count < kernels.headerCount && name == kernels.headers[count].name, "header is embedded: " + name ) ) {
			const KernelHeader& header = kernels.headers[count];
			Check( text == std::string( header.text, header.size ) && header.text[header.size] == 0,
				"embedded text equals the file: " + name );
		}
		++count;
	}
	Check( count > 0 && count == kernels.headerCount, "no other header is embedded" );
	for( const fs::path& file : Files( core / "metal", ".metal" ) ) {
		listing += Hash( Slurp( file ) ) + "  metal/" + file.filename().string() + "\n";
	}
	Check( Hash( listing ) == kernels.sourceHash,
		"the embedded library was built from the sources in this checkout (otherwise build this test again)" );
	Check( std::string( kernels.sourceHash ) == KernelSourceHashOfBuildIdentity(),
		"the build identity has the hash of the embedded sources" );
}

static void TestRunTimePrograms( const EmbeddedKernels& kernels )
{
	std::string error;
	std::string everything;
	for( std::size_t i=0; i<kernels.headerCount; ++i ) {
		everything += std::string( "#include \"" ) + kernels.headers[i].name + "\"\n";
	}
	const std::string good = "kernel void good( device float* x [[buffer(0)]] ) { x[0] = 1; }\n";
	const std::string unusedVariable =
		"#include \"BuildCheck.h\"\n"
		"kernel void bad( device float* x [[buffer(0)]] )\n"
		"{\n"
		"	int count = 0;\n"
		"	x[0] = 1;\n"
		"}\n";
	const std::string unusedParameter = "kernel void bad( device float* x [[buffer(0)]] ) {}\n";
	const std::string inTemplate =
		"template<class T> T Twice( T x ) { T y; return x + x; }\n"
		"kernel void bad( device float* x [[buffer(0)]] ) { x[0] = Twice( x[0] ); }\n";
	const std::string unusedFunction =
		"#include \"BuildCheck.h\"\n"
		"static float Unused( float x ) { return x; }\n" + good;
	// The compiler reports it without -Wall and -Wextra.
	const std::string defaultWarning = "kernel void bad( device char* x [[buffer(0)]] ) { x[0] = 1000; }\n";
	const std::string wrong = "#include \"BuildCheck.h\"\nkernel void bad() { missing(); }\n";
	// Breaks the header that comes after it.
	const std::string wrongHeader = "#define BuildCheckMath 1\n#include \"BuildCheck.h\"\n";

	SetKernelWarningsAreErrors( true );
	Check( TryCompileKernelProgram( everything + good, "all headers", error ), "all kernel headers in one program, without warnings: " + error );
	Check( !TryCompileKernelProgram( unusedVariable, "program A", error ) &&
		Contains( error, "program A:4:6: warning: unused variable 'count'" ), "a warning fails the program: " + error );
	Check( !TryCompileKernelProgram( unusedParameter, "program B", error ) &&
		Contains( error, "program B:1:" ) && Contains( error, "unused parameter 'x'" ), "a warning of -Wextra fails the program: " + error );
	Check( !TryCompileKernelProgram( inTemplate, "program C", error ) &&
		Contains( error, "unused variable 'y'" ), "a warning inside a template fails the program: " + error );
	Check( !TryCompileKernelProgram( unusedFunction, "program D", error ) &&
		Contains( error, "program D:2:" ) && Contains( error, "unused function 'Unused'" ), "a function that nobody calls fails the program: " + error );
	Check( !TryCompileKernelProgram( defaultWarning, "program E", error ) &&
		Contains( error, "program E:1:" ) && Contains( error, "warning: " ), "a warning outside -Wall fails the program: " + error );
	Check( !TryCompileKernelProgram( wrong, "program F", error ) &&
		Contains( error, "program F:2:" ) && Contains( error, "missing" ), "an error names program and line: " + error );
	Check( !TryCompileKernelProgram( wrongHeader, "program G", error ) &&
		Contains( error, "RenderCore/kernel/BuildCheck.h:" ), "an error inside a header names the header: " + error );

	SetKernelWarningsAreErrors( false );
	Check( TryCompileKernelProgram( unusedVariable, "program A", error ) && TryCompileKernelProgram( unusedFunction, "program D", error ),
		"without the switch a warning is no error: " + error );
	Check( !TryCompileKernelProgram( wrong, "program F", error ) &&
		Contains( error, "program F:2:" ), "without the switch an error names program and line: " + error );
}

static void TestIncludes()
{
	std::string text, error;
	const std::string platform = "# 1 \"RenderCore/kernel/KernelPlatform.h\" 1\n";
	const auto expand = [&]( const std::string& source ) {
		text.clear();
		error.clear();
		return ExpandKernelIncludes( source, "program", text, error );
	};
	const auto occurrences = [&]( const std::string& part ) {
		int n = 0;
		for( std::size_t p = text.find( part ); p != std::string::npos; p = text.find( part, p + 1 ) ) { ++n; }
		return n;
	};

	Check( expand( "" ) && text == "# 1 \"program\"\n", "an empty program" );
	Check( expand( "#include \"KernelPlatform.h\"\n#include \"BuildCheck.h\"\n#include \"BuildCheck.h\"\nint a;\n" ) &&
		occurrences( platform ) == 1 && occurrences( "struct BuildCheckMath\n" ) == 1 && !Contains( text, "#pragma once" ) &&
		Contains( text, "\n# 3 \"program\" 2\n\nint a;\n" ), "each header once, without #pragma once, and the lines keep their numbers" );
	Check( expand( "#include \"../kernel/KernelPlatform.h\"" ) && occurrences( platform ) == 1, "the path that .metal files use; no line end" );
	Check( expand( "  # include /* why */ \"KernelPlatform.h\"  // because\r\nint a;\r\n" ) && occurrences( platform ) == 1,
		"spaces, comments and Windows line ends" );
	Check( expand( "// #include \"Missing.h\"\n/*\n#include \"Missing.h\"\n*/\nint a = 1'000; /*\n#include \"Missing.h\"\n*/\n" ) &&
		Contains( text, "\n#include \"Missing.h\"\n" ), "comments stay as they are" );
	const std::string between = "#include \"BuildCheck.h\"\nkernel void k( device float* x [[buffer(0)]] ) { x[0] = rcm::BuildCheckAdd( x[0], 1 ); }\n";
	Check( TryCompileKernelProgram( "#include \"KernelPlatform.h\" /* a\n b */\n" + between, "comment after", error ),
		"a comment that begins on a replaced line: " + error );
	Check( TryCompileKernelProgram( "/* a\n b */ #include \"KernelPlatform.h\"\n" + between, "comment before", error ),
		"a comment that ends on a replaced line: " + error );
	Check( !TryCompileKernelProgram( "/* a\n b */ #include \"KernelPlatform.h\" /* c\n d */\nint x = missing;\n", "comments", error ) &&
		Contains( error, "comments:4:" ), "lines keep their numbers around such comments: " + error );
	Check( expand( "#include <metal_atomic>\n" ) && Contains( text, "\n#include <metal_atomic>\n" ), "headers of Metal stay as they are" );
	Check( expand( "#import \"KernelPlatform.h\"\n" ) && occurrences( platform ) == 1, "#import works like #include" );
	for( const char* line : { "#include NAME", "#include", "#include \\\n\"BuildCheck.h\"", "#include_next \"BuildCheck.h\"",
		"#include \"BuildCheck.h", "#include \"BuildCheck.h\" \"KernelPlatform.h\"" } ) {
		Check( !expand( std::string( "int a;\n" ) + line + "\n" ) && Contains( error, "program:2: #include" ) &&
			Contains( error, "only #include" ), std::string( "a form that Metal would have to look up is refused: " ) + line + ": " + error );
	}
	Check( !expand( "int a;\n#include \"Missing.h\"\n" ) && Contains( error, "program:2: #include \"Missing.h\"" ), "unknown header: " + error );
	Check( !expand( "#ifdef A\n#include \"BuildCheck.h\"\n#endif\n" ) && Contains( error, "program:2: " ), "header inside #if: " + error );
	Check( expand( "#ifdef A\n#endif\n#include \"BuildCheck.h\"\n" ), "header after #if: " + error );
	Check( ExpandKernelIncludes( "int a;", "a \"name\"\n", text, error ) && text == "# 1 \"a _name__\"\nint a;\n", "a name with quotes" );
}

int main()
{
	std::cout << "=== MetalKernelBuildTest ===" << std::endl;
	TestCPlusPlus();

	const EmbeddedKernels* const kernels = GetEmbeddedKernels();
#ifdef __APPLE__
	fs::path core;
	for( const char* root : { ".", "..", "../..", "../../.." } ) {
		if( fs::exists( fs::path( root ) / "src/Library/RenderCore/kernel" ) ) {
			core = fs::path( root ) / "src/Library/RenderCore";
			break;
		}
	}
	if( Check( kernels != 0, "this build has GPU kernels" ) && Check( !core.empty(), "found src/Library/RenderCore" ) ) {
		TestEmbeddedSources( *kernels, core );
		std::string report;
		Check( RunKernelBuildCheck( report ), "RunKernelBuildCheck" );
		std::cout << report;
		TestRunTimePrograms( *kernels );
		TestIncludes();
	}
#else
	std::string text, error, report;
	Check( kernels == 0, "no GPU kernels without Metal" );
	Check( !ExpandKernelIncludes( "", "program", text, error ) && Contains( error, "no GPU kernels" ), "ExpandKernelIncludes says so" );
	error.clear();
	Check( !TryCompileKernelProgram( "", "program", error ) && Contains( error, "no GPU kernels" ), "TryCompileKernelProgram says so" );
	Check( !RunKernelBuildCheck( report ) && Contains( report, "no GPU kernels" ), "RunKernelBuildCheck says so" );
#endif

	std::cout << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
