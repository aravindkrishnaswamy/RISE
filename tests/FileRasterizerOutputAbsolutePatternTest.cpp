//////////////////////////////////////////////////////////////////////
//
//  FileRasterizerOutputAbsolutePatternTest.cpp - `file_rasterizeroutput`
//    resolves its `pattern` against the output base (RISE_MEDIA_PATH
//    under `rendered_output_in_rise_media_folder TRUE`, else
//    `rendered_output_folder`) only when the pattern is RELATIVE.  An
//    ABSOLUTE pattern (the Blender .RISEscene export writes one) is used
//    as written: prefixing it produced a double-rooted path
//    ("/media//abs/dir/name") -- a wrong location inside the media folder,
//    or a failed write when that folder tree does not exist.
//
//    The test points RISE_OPTIONS_FILE at its own options file (media-
//    folder output ON) and RISE_MEDIA_PATH at a scratch "media" folder
//    before the first GlobalOptions() read, renders one tiny scene with an
//    absolute pattern and one with a relative pattern, and checks where
//    each image landed.  The options are read once per process, so the
//    `rendered_output_folder` branch (media-folder output OFF) runs in a
//    child process: this binary re-run with `--output-folder <root>`.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "TestTempDir.h"

static int g_pass = 0;
static int g_fail = 0;

static void Check( const bool ok, const std::string& what )
{
	if( ok ) {
		++g_pass;
	} else {
		++g_fail;
		std::cout << "  FAIL  " << what << std::endl;
	}
}

static void SetEnv( const char* name, const std::string& value )
{
#ifdef _WIN32
	_putenv_s( name, value.c_str() );
#else
	setenv( name, value.c_str(), 1 );
#endif
}

static std::string Scene( const std::string& pattern )
{
	return std::string( "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname\tglobal\n\tshaderop\tDefaultPathTracing\n}\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples\t1\n\tmax_diffuse_bounce\t0\n}\n"
		"file_rasterizeroutput\n{\n\tpattern\t" ) + pattern + "\n\ttype\tPNG\n\tbpp\t8\n\tcolor_space\tsRGB\n}\n"
		"film\n{\n\twidth\t8\n\theight\t8\n}\n"
		"pinhole_camera\n{\n\tlocation\t0 0 5\n\tlookat\t0 0 0\n\tup\t0 1 0\n\tfov\t30\n}\n"
		"uniformcolor_painter\n{\n\tname\tw\n\tcolor\t0.8 0.8 0.8\n}\n"
		"lambertian_material\n{\n\tname\tm\n\treflectance\tw\n}\n"
		"sphere_geometry\n{\n\tname\tg\n\tradius\t1\n}\n"
		"standard_object\n{\n\tname\to\n\tgeometry\tg\n\tmaterial\tm\n}\n"
		"omni_light\n{\n\tname\tl\n\tpower\t50\n\tcolor\t1 1 1\n\tposition\t0 3 5\n}\n";
}

static bool Render( const std::filesystem::path& scenePath, const std::string& pattern )
{
	{
		std::ofstream f( scenePath.string().c_str() );
		f << Scene( pattern );
	}
	RISE::IJobPriv* job = nullptr;
	const bool ok = RISE::RISE_CreateJobPriv( &job ) && job &&
		job->LoadAsciiSceneAuto( scenePath.string().c_str() ) && job->Rasterize();
	RISE::safe_release( job );
	return ok;
}

//! Child mode: `rendered_output_folder` (media-folder output OFF).
static int OutputFolderMode( const std::filesystem::path& root )
{
	namespace fs = std::filesystem;
	std::error_code ec;
	const fs::path folder = root / "outfolder";
	const fs::path elsewhere = root / "elsewhere_folder";
	fs::create_directories( folder / "rendered", ec );
	fs::create_directories( elsewhere, ec );
	const fs::path options = root / "folder.options";
	{
		std::string base = folder.string();
		if( base.back() != '/' && base.back() != '\\' ) {
			base += "/";
		}
		std::ofstream f( options.string().c_str() );
		f << "rendered_output_in_rise_media_folder\t\tFALSE\n"
		  << "rendered_output_folder\t\t" << base << "\n";
	}
	SetEnv( "RISE_OPTIONS_FILE", options.string() );
	SetEnv( "RISE_MEDIA_PATH", ( root / "unused_media" ).string() + "/" );
	const fs::path absoluteBase = fs::absolute( elsewhere / "absolute_out", ec );
	Check( Render( root / "folder_absolute.RISEscene", absoluteBase.generic_string() ), "(folder) the absolute-pattern scene renders" );
	Check( fs::exists( elsewhere / "absolute_out.png", ec ), "(folder) an absolute pattern ignores rendered_output_folder" );
	Check( Render( root / "folder_relative.RISEscene", "rendered/relative_out" ), "(folder) the relative-pattern scene renders" );
	Check( fs::exists( folder / "rendered" / "relative_out.png", ec ), "(folder) a relative pattern is resolved against rendered_output_folder" );
	std::cout << g_pass << " passed, " << g_fail << " failed." << std::endl;
	return g_fail == 0 ? 0 : 1;
}

int main( int argc, char** argv )
{
	namespace fs = std::filesystem;
	if( argc == 3 && std::string( argv[1] ) == "--output-folder" ) {
		return OutputFolderMode( fs::path( argv[2] ) );
	}
	std::cout << "=== FileRasterizerOutputAbsolutePatternTest ===" << std::endl;
	const fs::path root = fs::path( RISE::TestSupport::ScratchBaseDir() ) /
		( "rise_fro_absolute_" + std::to_string( (int)getpid() ) );
	std::error_code ec;
	fs::remove_all( root, ec );
	const fs::path media = root / "media";
	const fs::path elsewhere = root / "elsewhere";
	fs::create_directories( media / "rendered", ec );
	fs::create_directories( elsewhere, ec );

	// Both read once, by the first GlobalOptions() call: set them first.
	const fs::path options = root / "test.options";
	{
		std::ofstream f( options.string().c_str() );
		f << "rendered_output_in_rise_media_folder\t\tTRUE\n";
	}
	SetEnv( "RISE_OPTIONS_FILE", options.string() );
	std::string mediaPath = media.string();
	if( mediaPath.empty() || ( mediaPath.back() != '/' && mediaPath.back() != '\\' ) ) {
		mediaPath += "/";
	}
	SetEnv( "RISE_MEDIA_PATH", mediaPath );

	// An absolute pattern lands exactly where it says.
	const fs::path absoluteBase = fs::absolute( elsewhere / "absolute_out", ec );
	Check( absoluteBase.is_absolute(), "(premise) the absolute case's pattern is absolute" );
	Check( Render( root / "absolute.RISEscene", absoluteBase.generic_string() ), "the absolute-pattern scene renders" );
	Check( fs::exists( elsewhere / "absolute_out.png", ec ), "an absolute pattern writes exactly where it says" );

#ifdef _WIN32
	// The native form too: a drive path with backslashes ("C:\\...").
	const fs::path nativeBase = fs::absolute( elsewhere / "native_out", ec );
	Check( Render( root / "native.RISEscene", nativeBase.string() ), "the backslash-drive scene renders" );
	Check( fs::exists( elsewhere / "native_out.png", ec ), "a backslash drive pattern writes exactly where it says" );
#endif

	// A relative pattern is still resolved against the media folder.
	Check( Render( root / "relative.RISEscene", "rendered/relative_out" ), "the relative-pattern scene renders" );
	Check( fs::exists( media / "rendered" / "relative_out.png", ec ), "a relative pattern is still resolved against RISE_MEDIA_PATH" );

	// The rendered_output_folder branch, in a child (options are per process).
	{
		const fs::path childRoot = root / "child";
		fs::create_directories( childRoot, ec );
		const std::string command = "\"" + fs::absolute( fs::path( argv[0] ), ec ).string() +
			"\" --output-folder \"" + childRoot.string() + "\"";
#ifdef _WIN32
		// cmd.exe strips one outer pair of quotes from a quoted command.
		const int status = std::system( ( "\"" + command + "\"" ).c_str() );
#else
		const int status = std::system( command.c_str() );
#endif
		Check( status == 0, "the rendered_output_folder child run passes" );
	}

	fs::remove_all( root, ec );
	std::cout << g_pass << " passed, " << g_fail << " failed." << std::endl;
	return g_fail == 0 ? 0 : 1;
}
