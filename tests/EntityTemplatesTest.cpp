//////////////////////////////////////////////////////////////////////
//
//  EntityTemplatesTest.cpp - Entity-creation slice coverage:
//
//    T1  Every registered "Add Entity" template (Light / Object /
//        Material / Painter / Medium) instantiates successfully into a
//        minimal in-memory scene: InstantiateEntityTemplate reports
//        applied==true and the resulting entity name appears in
//        CategoryEntityName for that category.  This is the template-
//        validity gate -- every chunk text baked into EntityTemplates.cpp
//        must be grammar-valid v7 and Finalize-clean.
//    T2  Duplicate round-trip: duplicating a material produces a fresh
//        deduped name, the entity count for Material goes up by one, and
//        the CST Document's top-level item count goes up by exactly one
//        (a single-chunk material template).
//    T3  Remove-referenced refusal: removing a material a standard_object
//        still binds is rejected with a non-empty message and the entity
//        count is unchanged; removing an unreferenced light succeeds.
//    T4  Painter enumeration (CategoryEntityCount/CategoryEntityName see
//        a painter from the base scene) + a painter param edit via the
//        new path: both ApplyAgentParamEdit directly and the
//        SetSelection + SetProperty(Category::Painter) GUI-facing path
//        mutate the CST chunk's `color` parameter, verified by re-reading
//        it through CstIntrospection::Inspect (generic descriptor+CST rows).
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes, OIDN off,
//  no render pass is ever started (SceneEditController's cancel-and-park
//  is a no-op when mRendering is false, which it is for the lifetime of
//  every controller in this test).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <memory>
#include <new>

#ifndef _WIN32
#include <cerrno>
#include <sys/resource.h>
#include <sys/wait.h>
#include <csignal>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/acl.h>
#endif
#endif
#include <string>
#include <functional>
#include <vector>

#include "../src/Library/Job.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IGeometryManager.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Interfaces/ILightManager.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Interfaces/IScalarPainterManager.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/SceneEditor/EntityTemplates.h"
#include "../src/Library/SceneEditor/FilmIntrospection.h"
#include "../src/Library/Interfaces/IFilm.h"
#include "../src/Library/SceneEditor/CstIntrospection.h"
#include "../src/Library/SceneEditor/ReferenceGraph.h"
#include "../src/Library/Parsers/ChunkParserRegistry.h"
#include "../src/Library/Parsers/IAsciiChunkParser.h"
#include "TestTempDir.h"

namespace {
	thread_local bool rejectThumbnailPixels = false;
	thread_local bool rejectedThumbnailPixels = false;
}

// Inject one recoverable failure into the 4x4 RGBA PNG pixel allocation.
// Delegate healthy allocations to ordinary new[] so sanitizer allocation
// families remain paired with the normal delete[].
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
	if( size == 4 * 4 * 4 && rejectThumbnailPixels ) {
		rejectThumbnailPixels = false;
		rejectedThumbnailPixels = true;
		return nullptr;
	}
	try { return ::operator new[](size); }
	catch( ... ) { return nullptr; }
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept
{
	::operator delete[](pointer);
}

using namespace RISE;
using namespace RISE::Implementation;
using Category = SceneEditController::Category;

namespace
{
	int g_pass = 0, g_fail = 0;
	void Check( bool c, const std::string& what )
	{
		if( c ) { ++g_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else    { ++g_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

#if defined(__APPLE__) && !defined(NO_PNG_SUPPORT)
	struct RestoreThumbnailACL
	{
		std::filesystem::path path;
		acl_t previous;
		explicit RestoreThumbnailACL( const std::filesystem::path& file ) : path( file ),
			previous( acl_get_file( path.c_str(), ACL_TYPE_EXTENDED ) )
		{
			if( !previous && errno == ENOENT ) previous = acl_init( 0 );
		}
		~RestoreThumbnailACL()
		{
			if( previous ) {
				Check( acl_set_file( path.c_str(), ACL_TYPE_EXTENDED, previous ) == 0,
					"thumbnail ACL safety: fixture restores original ACL" );
				acl_free( previous );
			}
		}
	};

	bool AddThumbnailACL( const std::filesystem::path& file, const char* entry )
	{
		std::fflush( nullptr );
		const pid_t child = fork();
		if( child == 0 ) {
			execl( "/bin/chmod", "chmod", "+a", entry, file.c_str(), static_cast<char*>(nullptr) );
			_exit( 127 );
		}
		if( child < 0 ) return false;
		int status = 0;
		pid_t joined;
		do { joined = waitpid( child, &status, 0 ); } while( joined < 0 && errno == EINTR );
		return child > 0 && joined == child && WIFEXITED( status ) && WEXITSTATUS( status ) == 0;
	}
#endif

	void TestDefaultTextureCacheIntegrity()
	{
#ifndef NO_PNG_SUPPORT
		namespace fs = std::filesystem;
		fs::path scratch = RISE::TestSupport::ScratchTestRoot( "rise_entity_texture_" );
		fs::create_directories( scratch );
		scratch = fs::canonical( scratch );
		struct RestoreScratch
		{
			fs::path path;
			bool hadTmp = std::getenv( "TMPDIR" ) != nullptr;
			std::string previousTmp = hadTmp ? std::getenv( "TMPDIR" ) : "";
			~RestoreScratch()
			{
#ifdef _WIN32
				_putenv_s( "TMPDIR", hadTmp ? previousTmp.c_str() : "" );
#else
				if( hadTmp ) setenv( "TMPDIR", previousTmp.c_str(), 1 );
				else unsetenv( "TMPDIR" );
#endif
				std::error_code ignored;
				fs::permissions( path, fs::perms::owner_all, ignored );
				fs::remove_all( path, ignored );
			}
		} restore{ scratch };
#ifdef _WIN32
		const bool changedTmp = _putenv_s( "TMPDIR", scratch.string().c_str() ) == 0;
#else
		const bool changedTmp = setenv( "TMPDIR", scratch.string().c_str(), 1 ) == 0;
#endif
		Check( changedTmp, "thumbnail cache: isolated temporary directory installed" );
		if( !changedTmp ) return;
#ifndef _WIN32
		const fs::path cacheDirectory = scratch / ("rise_entity_templates_" + std::to_string( geteuid() ));
		const fs::path target = cacheDirectory / "rise_entity_template_default_texture.png";
		const fs::path victim = scratch / "sentinel_victim";
		const std::string sentinel = "thumbnail cache must never overwrite this unrelated file";
		{ std::ofstream output( victim ); output << sentinel; }
		const auto victimIntact = [&] {
			std::ifstream input( victim );
			return std::string( std::istreambuf_iterator<char>( input ), std::istreambuf_iterator<char>() ) == sentinel;
		};
		// The old public cache location can already belong to another user.
		// Migration must leave it untouched, even when it redirects elsewhere.
		const fs::path legacy = scratch / "rise_entity_template_default_texture.png";
		fs::create_symlink( victim, legacy );
#else
		const fs::path target = scratch / "rise_entity_template_default_texture.png";
#endif
		const auto readBytes = [&target] {
			std::ifstream input( target, std::ios::binary );
			return std::vector<char>( std::istreambuf_iterator<char>( input ), std::istreambuf_iterator<char>() );
		};
		rejectThumbnailPixels = true;
		const bool firstFailed = EntityTemplates::EnsureDefaultTextureFile().empty();
		rejectThumbnailPixels = false;
		Check( firstFailed && rejectedThumbnailPixels,
			"thumbnail encode retry: initial PNG allocation failure is diagnosed" );
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.generic_string(),
			"thumbnail encode retry: recovered allocator generates the default texture" );
#ifndef _WIN32
		Check( victimIntact() && fs::is_symlink( fs::symlink_status( legacy ) ) && fs::read_symlink( legacy ) == victim,
			"thumbnail symlink safety: legacy shared cache link and sentinel victim are untouched" );
#endif
		const auto complete = readBytes();
		Check( complete.size() > 16 && static_cast<unsigned char>(complete.front()) == 0x89,
			"thumbnail cache: generated payload has a PNG signature and exceeds the failure limit" );
		if( complete.size() <= 16 ) return;
		{
			struct RestoreWorkingDirectory {
				fs::path previous = fs::current_path();
				~RestoreWorkingDirectory() { std::error_code ignored; fs::current_path( previous, ignored ); }
			} restoreWorkingDirectory;
			const std::string relativeRoot = fs::relative( scratch, fs::current_path() ).generic_string();
#ifdef _WIN32
			const bool relativeInstalled = _putenv_s( "TMPDIR", relativeRoot.c_str() ) == 0;
#else
			const bool relativeInstalled = setenv( "TMPDIR", relativeRoot.c_str(), 1 ) == 0;
#endif
			const std::string absoluteTexture = EntityTemplates::EnsureDefaultTextureFile();
			fs::current_path( scratch );
			std::ifstream input( absoluteTexture, std::ios::binary );
			const std::vector<char> afterChdir( std::istreambuf_iterator<char>( input ), std::istreambuf_iterator<char>{} );
			Check( relativeInstalled && fs::path( absoluteTexture ).is_absolute() && afterChdir == complete,
				"thumbnail absolute path: relative TMPDIR produces a usable path after chdir" );
#ifdef _WIN32
			_putenv_s( "TMPDIR", scratch.string().c_str() );
#else
			setenv( "TMPDIR", scratch.string().c_str(), 1 );
#endif
		}
		const auto completePermissions = fs::status(target).permissions();
		fs::permissions(target, fs::perms::owner_read);
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.generic_string() && readBytes() == complete,
			"thumbnail cache: complete read-only PNG is reused without rewriting" );
		fs::permissions(target, completePermissions);

		{
			std::ofstream truncated( target, std::ios::binary | std::ios::trunc );
			truncated.write( complete.data(), 16 );
		}
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.generic_string() && readBytes() == complete,
			"thumbnail cache: truncated nonempty cache is replaced with the complete default PNG" );
		// Equal-length foreign contents must also be rejected. This includes
		// unsigned PNG signature bytes, avoiding signed-char comparison bugs.
		{
			auto foreign = complete;
			foreign.back() ^= 1;
			std::ofstream changed( target, std::ios::binary | std::ios::trunc );
			changed.write( foreign.data(), static_cast<std::streamsize>( foreign.size() ) );
		}
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.generic_string() && readBytes() == complete,
			"thumbnail cache: equal-length foreign contents are replaced" );
#ifndef _WIN32
		const fs::path unsafeRoot = scratch / "unsafe_root";
		const fs::path nestedRoot = unsafeRoot / "safe_leaf";
		fs::create_directories( nestedRoot );
		fs::permissions( unsafeRoot, fs::perms::owner_all | fs::perms::others_write );
		setenv( "TMPDIR", unsafeRoot.c_str(), 1 );
		const std::string cacheName = "rise_entity_templates_" + std::to_string( geteuid() );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() && !fs::exists( unsafeRoot / cacheName ) && victimIntact(),
			"thumbnail parent safety: foreign-writable nonsticky temp root is refused before cache creation" );
		setenv( "TMPDIR", nestedRoot.c_str(), 1 );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() && !fs::exists( nestedRoot / cacheName ) && victimIntact(),
			"thumbnail parent safety: foreign-writable nonsticky ancestor is refused before cache creation" );
		fs::permissions( unsafeRoot, fs::perms::owner_all | fs::perms::others_write | fs::perms::sticky_bit );
		setenv( "TMPDIR", unsafeRoot.c_str(), 1 );
		Check( !EntityTemplates::EnsureDefaultTextureFile().empty(),
			"thumbnail parent safety: owned sticky temp root supports a private cache" );
		setenv( "TMPDIR", scratch.c_str(), 1 );
		fs::permissions( unsafeRoot, fs::perms::owner_all );
#ifdef __APPLE__
		const fs::path aclRoot = scratch / "acl_root";
		fs::create_directory( aclRoot );
		{
			RestoreThumbnailACL restoreACL( aclRoot );
			const bool installed = restoreACL.previous && AddThumbnailACL( aclRoot,
				"everyone allow list,search,add_file,add_subdirectory,delete_child,file_inherit,directory_inherit" );
			Check( installed, "thumbnail ACL safety: inherited everyone-allow root fixture installed" );
			if( installed ) {
				setenv( "TMPDIR", aclRoot.c_str(), 1 );
				Check( EntityTemplates::EnsureDefaultTextureFile().empty() && !fs::exists( aclRoot / cacheName ) && victimIntact(),
					"thumbnail ACL safety: inherited ALLOW root is refused before creating cache contents" );
				setenv( "TMPDIR", scratch.c_str(), 1 );
			}
		}
		{
			RestoreThumbnailACL restoreACL( cacheDirectory );
			const bool installed = restoreACL.previous && AddThumbnailACL( cacheDirectory,
				"everyone allow list,search,add_file,add_subdirectory,delete_child,file_inherit,directory_inherit" );
			Check( installed, "thumbnail ACL safety: existing cache-directory ALLOW fixture installed" );
			if( installed ) {
				{ std::ofstream partial( target, std::ios::binary | std::ios::trunc ); partial.put( '\0' ); }
				Check( EntityTemplates::EnsureDefaultTextureFile().empty() && readBytes() == std::vector<char>{ '\0' } && victimIntact(),
					"thumbnail ACL safety: ALLOW cache directory is refused without repairing its partial file" );
			}
		}
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.string() && readBytes() == complete,
			"thumbnail ACL safety: removing the unsafe directory ACL allows owned-cache recovery" );
		{
			RestoreThumbnailACL restoreACL( target );
			const bool installed = restoreACL.previous && AddThumbnailACL( target, "everyone allow read,write" );
			Check( installed, "thumbnail ACL safety: existing cache-file ALLOW fixture installed" );
			if( installed ) {
				{ std::ofstream partial( target, std::ios::binary | std::ios::trunc ); partial.put( '\0' ); }
				Check( EntityTemplates::EnsureDefaultTextureFile().empty() && readBytes() == std::vector<char>{ '\0' } && victimIntact(),
					"thumbnail ACL safety: ALLOW cache file is refused without changing its contents" );
			}
		}
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.string() && readBytes() == complete,
			"thumbnail ACL safety: removing the unsafe file ACL allows owned-cache recovery" );
		{
			RestoreThumbnailACL restoreACL( cacheDirectory );
			const bool installed = restoreACL.previous && AddThumbnailACL( cacheDirectory, "everyone deny delete" );
			Check( installed, "thumbnail ACL safety: deny-only fixture installed" );
			if( installed ) Check( EntityTemplates::EnsureDefaultTextureFile() == target.string() && readBytes() == complete,
				"thumbnail ACL safety: deny-only ACL permits safe cache reuse" );
		}
#endif
		fs::remove( target );
		fs::create_symlink( victim, target );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() && victimIntact() &&
			fs::is_symlink( fs::symlink_status( target ) ) && fs::read_symlink( target ) == victim,
			"thumbnail symlink safety: cache leaf link is refused without changing its target or link" );
		fs::remove( target );
		fs::create_hard_link( victim, target );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() && victimIntact() && fs::equivalent( target, victim ),
			"thumbnail symlink safety: hardlinked sentinel is refused without changing either name" );
		fs::remove( target );
		Check( EntityTemplates::EnsureDefaultTextureFile() == target.string() && readBytes() == complete,
			"thumbnail symlink safety: cache recovers after hostile leaf entries are removed" );
		fs::permissions( cacheDirectory, fs::perms::owner_all | fs::perms::group_write );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() && readBytes() == complete,
			"thumbnail symlink safety: cache directory accessible to another user is refused" );
		fs::permissions( cacheDirectory, fs::perms::owner_all );
		const fs::path movedCache = scratch / "moved_cache";
		fs::rename( cacheDirectory, movedCache );
		fs::create_directory_symlink( movedCache, cacheDirectory );
		Check( EntityTemplates::EnsureDefaultTextureFile().empty() &&
			fs::is_symlink( fs::symlink_status( cacheDirectory ) ),
			"thumbnail symlink safety: substituted cache directory link is refused unchanged" );
		fs::remove( cacheDirectory );
		fs::rename( movedCache, cacheDirectory );
		// Changing ownership requires privilege; exercise the actual owner
		// rejection whenever this runner is allowed to create that topology.
		const uid_t foreignOwner = geteuid() == 0 ? 1 : 0;
		if( chown( target.c_str(), foreignOwner, static_cast<gid_t>(-1) ) == 0 ) {
			Check( EntityTemplates::EnsureDefaultTextureFile().empty() && readBytes() == complete,
				"thumbnail symlink safety: foreign-owned cache entry is refused unchanged" );
			Check( chown( target.c_str(), geteuid(), static_cast<gid_t>(-1) ) == 0,
				"thumbnail symlink safety: foreign-owner fixture restores original ownership" );
		} else {
			std::printf( "SKIP: thumbnail foreign-owner fixture requires chown privilege\n" );
		}
		// Independent processes share one private cache. Every successful
		// caller must immediately be able to consume the complete PNG, even
		// when several callers originally observed the same partial entry.
		bool concurrentCacheIntact = true;
		for( unsigned int round = 0; round < 2 && concurrentCacheIntact; ++round ) {
			{ std::ofstream partial( target, std::ios::binary | std::ios::trunc ); partial.put( '\0' ); }
			int startPipe[2];
			if( pipe( startPipe ) != 0 ) { concurrentCacheIntact = false; break; }
			std::vector<pid_t> children;
			std::fflush( nullptr );
			for( unsigned int index = 0; index < 4; ++index ) {
				const pid_t child = fork();
				if( child == 0 ) {
					close( startPipe[1] );
					char token;
					ssize_t received;
					do { received = read( startPipe[0], &token, 1 ); } while( received < 0 && errno == EINTR );
					close( startPipe[0] );
					if( received != 1 ) _exit( 2 );
					for( unsigned int call = 0; call < 8; ++call ) {
						if( EntityTemplates::EnsureDefaultTextureFile() != target.string() || readBytes() != complete ) _exit( 1 );
					}
					_exit( 0 );
				}
				if( child < 0 ) { concurrentCacheIntact = false; break; }
				children.push_back( child );
			}
			// Keep our read end open until release so a failed fork cannot
			// make this fixture deliver SIGPIPE to the test process.
			const char tokens[] = "rrrr";
			ssize_t released;
			do { released = write( startPipe[1], tokens, sizeof(tokens) - 1 ); } while( released < 0 && errno == EINTR );
			if( released != static_cast<ssize_t>(sizeof(tokens) - 1) ) concurrentCacheIntact = false;
			close( startPipe[0] );
			close( startPipe[1] );
			for( const pid_t child : children ) {
				int status = 0;
				pid_t joined;
				do { joined = waitpid( child, &status, 0 ); } while( joined < 0 && errno == EINTR );
				if( joined != child || !WIFEXITED( status ) || WEXITSTATUS( status ) != 0 ) concurrentCacheIntact = false;
			}
		}
		Check( concurrentCacheIntact,
			"thumbnail cache concurrency: shared-cache callers always consume a complete PNG after success" );
		// Run the write limit in a child so logger streams and process-wide
		// signal/rlimit state cannot affect the remaining test suite.
		{ std::ofstream empty( target, std::ios::binary | std::ios::trunc ); }
		const auto originalPermissions = fs::status( cacheDirectory ).permissions();
		fs::permissions( cacheDirectory, fs::perms::owner_read | fs::perms::owner_exec );
		std::error_code permissionError;
		const fs::path probe = cacheDirectory / "permission_probe";
		const bool createdProbe = fs::create_directory( probe, permissionError );
		if( permissionError == std::errc::permission_denied ) {
			std::fflush( nullptr );
			const pid_t child = fork();
			if( child == 0 ) {
				struct rlimit previousLimit{};
				struct sigaction previousSignal{};
				struct sigaction ignoredSignal{};
				ignoredSignal.sa_handler = SIG_IGN;
				sigemptyset( &ignoredSignal.sa_mask );
				if( getrlimit( RLIMIT_FSIZE, &previousLimit ) != 0 ||
					sigaction( SIGXFSZ, &ignoredSignal, &previousSignal ) != 0 ) _exit( 64 );
				struct rlimit limited = previousLimit;
				limited.rlim_cur = 16;
				if( setrlimit( RLIMIT_FSIZE, &limited ) != 0 ) {
					sigaction( SIGXFSZ, &previousSignal, nullptr );
					_exit( 64 );
				}
				const bool refused = EntityTemplates::EnsureDefaultTextureFile().empty();
				std::error_code sizeError;
				const bool partial = fs::file_size( target, sizeError ) == 16 && !sizeError;
				const bool restored = setrlimit( RLIMIT_FSIZE, &previousLimit ) == 0 &&
					sigaction( SIGXFSZ, &previousSignal, nullptr ) == 0;
				if( !restored ) _exit( 64 );
				const bool recovered = EntityTemplates::EnsureDefaultTextureFile() == target.string() &&
					readBytes() == complete;
				_exit( (refused ? 0 : 1) | (partial ? 0 : 2) | (recovered ? 0 : 4) );
			}
			int status = 0;
			const bool joined = child > 0 && waitpid( child, &status, 0 ) == child && WIFEXITED( status );
			const int result = joined ? WEXITSTATUS( status ) : 64;
			Check( joined && result < 64, "thumbnail cache: limited-write fixture completes normally" );
			Check( result < 64 && (result & 1) == 0,
				"thumbnail cache: failed in-place write returns no usable texture path" );
			Check( result < 64 && (result & 2) == 0,
				"thumbnail cache: failure fixture leaves a nonempty truncated PNG" );
			Check( result < 64 && (result & 4) == 0,
				"thumbnail cache: restored write limit regenerates the complete PNG" );
		} else {
			std::printf( "SKIP: thumbnail cache read-only directory permissions are not enforced\n" );
		}
		fs::permissions( cacheDirectory, originalPermissions );
		if( createdProbe ) fs::remove( probe );
#endif
#endif
	}

	// Minimal base scene: film + camera + rasterizer (so LoadAsciiSceneViaCst
	// derives cleanly) plus one named painter, material, and light so T3/T4
	// have known-good fixtures to duplicate/remove/edit without depending on
	// template instantiation having already run.
	const char* const kBaseScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 24\nheight 24\n}\n\n"
		"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_albedo\ncolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\nname mat_diffuse\nreflectance pnt_albedo\n}\n\n"
		"sphere_geometry\n{\nname sph\nradius 0.8\n}\n\n"
		"standard_object\n{\nname obj_sph\ngeometry sph\nmaterial mat_diffuse\n}\n\n"
		"omni_light\n{\nname lgt_unused\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";

	std::string TempPath( const char* name )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		return dir + name;
	}

	Job* LoadScene( const char* text, const std::string& path )
	{
		{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
		Job* pJob = new Job();
		if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) )
		{
			pJob->release();
			std::remove( path.c_str() );
			return nullptr;
		}
		return pJob;
	}

	// Count only Chunk-kind top-level items -- DocItemCount counts chunks
	// AND inter-chunk trivia, and an agent insert appends [\n][chunk][\n]
	// (the separator is its own trivia item), so the raw item count can
	// grow by 2 per inserted chunk while the CHUNK count grows by
	// exactly 1.
	int ChunkCount( const RISE::Cst::Document& doc )
	{
		int n = 0;
		const int items = RISE::Cst::DocItemCount( doc );
		for( int i = 0; i < items; ++i )
		{
			const RISE::Cst::NodeRef it =
				RISE::Cst::DocResolveNodeId( doc, RISE::Cst::DocNodeIdAt( doc, i ) );
			if( it && it->kind == RISE::Cst::NodeKind::Chunk ) ++n;
		}
		return n;
	}

	bool NameInCategory( SceneEditController& ctrl, Category cat, const std::string& name )
	{
		const unsigned int n = ctrl.CategoryEntityCount( cat );
		for( unsigned int i = 0; i < n; ++i )
		{
			if( std::string( ctrl.CategoryEntityName( cat, i ).c_str() ) == name ) return true;
		}
		return false;
	}

	//------------------------------------------------------------------
	// T1: every template instantiates.
	//------------------------------------------------------------------
	void TestAllTemplatesInstantiate()
	{
		std::printf( "T1: every entity template instantiates into a minimal scene...\n" );
		const std::string tmp = TempPath( "entitytemplates_t1.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T1 fixture loads" );
		if( !pJob ) return;

		std::unique_ptr<SceneEditController> ctrl( new SceneEditController( *pJob, /*interactiveRasterizer*/nullptr ) );
		unsigned int sinceReset = 0;
		auto resetIfNeeded = [&]() -> bool {
			if( sinceReset < 5 ) return true;
			ctrl.reset();
			pJob->release();
			pJob = LoadScene( kBaseScene, tmp );
			if( !pJob ) return false;
			ctrl.reset( new SceneEditController( *pJob, /*interactiveRasterizer*/nullptr ) );
			sinceReset = 0;
			return true;
		};

		const Category cats[] = {
			Category::Light, Category::Object, Category::Material,
			Category::Painter, Category::Medium
		};
		for( Category cat : cats )
		{
			const unsigned int n = ctrl->EntityTemplateCount( cat );
			Check( n > 0, "category " + std::to_string( static_cast<int>( cat ) ) + " has at least one template" );
			for( unsigned int i = 0; i < n; ++i )
			{
				if( !resetIfNeeded() ) { Check( false, "T1 fixture reload failed" ); break; }
				const std::string label = ctrl->EntityTemplateLabel( cat, i ).c_str();
				String outName;
				const SceneEditController::AgentCommitResult r =
					ctrl->InstantiateEntityTemplate( cat, i, &outName );
				Check( r.applied, "template `" + label + "` applied (" + std::string( r.message.c_str() ) + ")" );
				if( !r.applied ) continue;
				++sinceReset;
				const std::string nm = outName.c_str();
				Check( !nm.empty(), "template `" + label + "` reported a non-empty instance name" );
				Check( NameInCategory( *ctrl, cat, nm ),
					"template `" + label + "` result `" + nm + "` appears in CategoryEntityName" );
			}
		}

		ctrl.reset();
		if( pJob ) pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T1b: the @MATERIAL@ bootstrap branch -- an Object template
	// instantiated into a scene with NO materials must first insert the
	// bundled default painter + lambertian pair, then bind the object
	// to it.
	//------------------------------------------------------------------
	void TestObjectBootstrapMaterial()
	{
		std::printf( "T1b: object template bootstraps a default material when none exists...\n" );
		// Same skeleton as kBaseScene but with NO painter/material/object.
		const char* const kNoMaterialScene =
			"RISE ASCII SCENE 7\n"
			"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
			"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
			"film\n{\nwidth 24\nheight 24\n}\n\n"
			"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
			"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";
		const std::string tmp = TempPath( "entitytemplates_t1b.RISEscene" );
		Job* pJob = LoadScene( kNoMaterialScene, tmp );
		Check( pJob != nullptr, "T1b fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		// Job::InitializeContainers registers a `"none"` sentinel (the
		// null material), so the manager is never truly empty -- the
		// bootstrap must key off "no REAL material", which this fixture
		// provides (the only registered material is the sentinel).
		Check( !NameInCategory( ctrl, Category::Material, "default_lambertian" )
		    && ctrl.CategoryEntityCount( Category::Material ) <= 1,
			"fixture starts with no real (non-sentinel) materials" );

		// Template 0 in Object is the sphere; any object template works.
		String outName;
		const SceneEditController::AgentCommitResult r =
			ctrl.InstantiateEntityTemplate( Category::Object, 0, &outName );
		Check( r.applied, "object template applied on a material-less scene (" + std::string( r.message.c_str() ) + ")" );
		Check( NameInCategory( ctrl, Category::Object, std::string( outName.c_str() ) ),
			"object appears in CategoryEntityName(Object)" );
		Check( NameInCategory( ctrl, Category::Material, "default_lambertian" ),
			"the bootstrap material default_lambertian was created" );
		Check( NameInCategory( ctrl, Category::Painter, "default_gray" ),
			"the bootstrap painter default_gray was created" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2: duplicate round-trip.
	//------------------------------------------------------------------
	void TestDuplicateRoundTrip()
	{
		std::printf( "T2: duplicate round-trip (Material)...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T2 fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		const RISE::Cst::Document* doc = pJob->GetCstDocument();
		Check( doc != nullptr, "T2 fixture retains a CST Document" );
		const int chunksBefore = doc ? ChunkCount( *doc ) : -1;
		const unsigned int matCountBefore = ctrl.CategoryEntityCount( Category::Material );

		String outName;
		const SceneEditController::AgentCommitResult r =
			ctrl.DuplicateEntity( Category::Material, String( "mat_diffuse" ), &outName );
		Check( r.applied, "duplicate mat_diffuse applied (" + std::string( r.message.c_str() ) + ")" );
		Check( std::string( outName.c_str() ) != "mat_diffuse" && !std::string( outName.c_str() ).empty(),
			"duplicate got a fresh deduped name (`" + std::string( outName.c_str() ) + "`)" );
		Check( ctrl.CategoryEntityCount( Category::Material ) == matCountBefore + 1,
			"Material entity count went up by exactly one" );
		Check( NameInCategory( ctrl, Category::Material, std::string( outName.c_str() ) ),
			"duplicated name appears in CategoryEntityName(Material)" );

		doc = pJob->GetCstDocument();   // re-fetch: a D2 re-derive would have replaced the Document
		const int chunksAfter = doc ? ChunkCount( *doc ) : -1;
		Check( chunksBefore >= 0 && chunksAfter == chunksBefore + 1,
			"CST top-level CHUNK count went up by exactly one (single-chunk material template)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2b (doc 94 Q3 fix round): Cmd-Z past a whole-document text replace.
	// Duplicate (an inserted chunk), then Duplicate Node in the material
	// graph (a whole-document text swap, which re-parses and merges the
	// insert's separators), then Cmd-Z twice: the second Cmd-Z used to be
	// refused forever ("atIndex ... out of range"), with no notice and the
	// Edit menu still offering it.  Also: the user's Duplicate is labelled
	// as the user's action, not "Agent Insert Chunk".
	//------------------------------------------------------------------
	void TestUndoPastDocumentSwap()
	{
		std::printf( "T2b: Cmd-Z past a Duplicate Node reaches an earlier Duplicate...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2b.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T2b fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const auto text = [&]() {
			const RISE::Cst::Document* d = pJob->GetCstDocument();
			return d ? RISE::Cst::SerializeCst( *d ) : std::string();
		};
		const std::string original = text();

		String dupName;
		const SceneEditController::AgentCommitResult dup =
			ctrl.DuplicateEntity( Category::Material, String( "mat_diffuse" ), &dupName );
		Check( dup.applied, "T2b the user duplicates mat_diffuse (" + std::string( dup.message.c_str() ) + ")" );
		const std::string dupLabel( ctrl.UndoLabel().c_str() );
		Check( dupLabel == "Duplicate mat_diffuse",
			"T2b the user's Duplicate is labelled as theirs, not as an agent's (" + dupLabel + ")" );
		const std::string afterDup = text();

		const SceneEditController::DuplicateResult node =
			ctrl.DuplicateGraphNode( RISE::ChunkCategory::Painter, String( "pnt_albedo" ), nullptr );
		Check( node.commit.applied, "T2b the user duplicates the painter node (" + std::string( node.commit.message.c_str() ) + ")" );
		const std::string afterNode = text();

		Check( ctrl.Undo() && text() == afterDup, "T2b the first Cmd-Z takes the Duplicate Node back" );
		const bool second = ctrl.Undo();
		const std::string notice = ctrl.ConsumeHistoryNotice();
		Check( second && text() == original,
			"T2b MONEY: the second Cmd-Z takes the Duplicate back, byte for byte (" + notice + ")" );
		Check( notice.empty() && std::string( ctrl.UndoLabel().c_str() ).empty(), "T2b no notice, and nothing left to undo" );
		Check( ctrl.Redo() && text() == afterDup, "T2b Shift-Cmd-Z brings the Duplicate back" );
		Check( ctrl.Redo() && text() == afterNode, "T2b ... and the Duplicate Node" );
		Check( ctrl.Undo() && ctrl.Undo() && text() == original, "T2b and both undo again" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2c (doc 94 Q3 fix round): the same for a single REMOVE's undo when the
	// removed chunk is the document's LAST (lgt_unused ends kBaseScene).  On
	// its own this case passed even with a stale index; T2e covers chunks in
	// the middle, beside comments, and the order of two lights.
	//------------------------------------------------------------------
	void TestUndoRemovePastDocumentSwap()
	{
		std::printf( "T2c: Cmd-Z of a Delete past a Duplicate Node...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2c.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T2c fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const auto text = [&]() {
			const RISE::Cst::Document* d = pJob->GetCstDocument();
			return d ? RISE::Cst::SerializeCst( *d ) : std::string();
		};
		const std::string original = text();
		const SceneEditController::AgentCommitResult del = ctrl.RemoveEntity( Category::Light, String( "lgt_unused" ) );
		Check( del.applied, "T2c the user deletes lgt_unused (" + std::string( del.message.c_str() ) + ")" );
		const std::string delLabel( ctrl.UndoLabel().c_str() );
		Check( delLabel == "Delete lgt_unused", "T2c the user's Delete is labelled as theirs (" + delLabel + ")" );
		const SceneEditController::DuplicateResult node =
			ctrl.DuplicateGraphNode( RISE::ChunkCategory::Painter, String( "pnt_albedo" ), nullptr );
		Check( node.commit.applied, "T2c the user duplicates the painter node" );
		Check( ctrl.Undo(), "T2c the first Cmd-Z takes the Duplicate Node back" );
		const bool second = ctrl.Undo();
		const std::string notice = ctrl.ConsumeHistoryNotice();
		const std::string now = text();
		Check( second && now.find( "lgt_unused" ) != std::string::npos,
			"T2c MONEY: the second Cmd-Z brings the light back (" + notice + ")" );
		Check( now == original, "T2c ... byte for byte" );
		Check( ctrl.Redo() && text().find( "lgt_unused" ) == std::string::npos, "T2c Shift-Cmd-Z deletes it again" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2d (doc 94 Q3 follow-up): a removed chunk is never put back somewhere
	// else.  A record with no anchor (pushed by hand here; the remove path
	// always anchors) whose recorded position no longer derives refuses,
	// leaves the document as it is, keeps the step, and says so -- the old
	// end-of-document fallback moved the chunk silently.
	//------------------------------------------------------------------
	void TestUndoRemoveAtStalePosition()
	{
		std::printf( "T2d: Cmd-Z of a Delete with no usable position refuses, with a notice...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2d.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T2d fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const String bytes( "lambertian_material\n{\nname mat_extra\nreflectance pnt_albedo\n}\n" );
		ctrl.Editor().PushAgentChunkCrudEdit( /*isInsert*/ false, String( "mat_extra" ), String( "lambertian_material" ),
		                                      bytes, /*docIndex*/ 0, /*wasRasterizer*/ false );
		const RISE::Cst::Document* d0 = pJob->GetCstDocument();
		const std::string before = d0 ? RISE::Cst::SerializeCst( *d0 ) : std::string();
		const bool undone = ctrl.Undo();
		const std::string notice = ctrl.ConsumeHistoryNotice();
		const RISE::Cst::Document* d = pJob->GetCstDocument();
		const std::string now = d ? RISE::Cst::SerializeCst( *d ) : std::string();
		Check( !undone && now == before && !notice.empty() && ctrl.Editor().History().UndoDepth() == 1,
		       "T2d MONEY: refused, document unchanged, step kept, and a notice (" + notice + ")" );
		Check( !NameInCategory( ctrl, Category::Material, "mat_extra" ), "T2d ... and nothing was put back anywhere" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// Doc 94 Q3 follow-up: a Delete's undo puts the chunk back exactly
	// where it was, byte for byte, after whole-document re-parses merged
	// the trivia around it.  The fixture has comments that belong between
	// chunks and two lights whose order matters.
	//------------------------------------------------------------------
	const char* const kAnchorScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 24\nheight 24\n}\n\n"
		"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"# painters\n"
		"uniformcolor_painter\n{\nname pnt_a\ncolor 0.5 0.5 0.5\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_b\ncolor 0.2 0.4 0.6\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_c\ncolor 0.9 0.1 0.1\n}\n"
		"# the material\n"
		"lambertian_material\n{\nname mat_one\nreflectance pnt_a\n}\n\n"
		"lambertian_material\n{\nname mat_two\nreflectance pnt_b\n}\n\n"
		"sphere_geometry\n{\nname sph\nradius 0.8\n}\n\n"
		"standard_object\n{\nname obj_sph\ngeometry sph\nmaterial mat_one\n}\n\n"
		"omni_light\n{\nname lgt_unused\npower 3\ncolor 1 1 1\nposition 0 3 0\n}\n"
		"# trailing comment\n"
		"omni_light\n{\nname lgt_two\npower 2\ncolor 1 1 1\nposition 0 -3 0\n}\n\n"
		"sphere_geometry\n{\nname sph_last\nradius 0.2\n}\n";

	//! kAnchorScene with no `film` chunk (16 of the corpus's scenes have none) and a comment block at the end.
	std::string FilmlessAnchorScene()
	{
		std::string s( kAnchorScene );
		const std::string film = "film\n{\nwidth 24\nheight 24\n}\n\n";
		s.erase( s.find( film ), film.size() );
		s += "spot_light\n{\nname lgt_spot\npower 2\ncolor 1 1 1\nposition 0 2 2\ntarget 0 0 0\ninner 20\nouter 30\n}\n"
		     "# end comment\n\n";
		return s;
	}

	std::string DocText( Job* pJob )
	{
		const RISE::Cst::Document* d = pJob->GetCstDocument();
		return d ? RISE::Cst::SerializeCst( *d ) : std::string();
	}

	//! Undo everything, then redo everything; false (with `why`) on the first step that is not exact.
	bool UndoRedoAllExact( SceneEditController& ctrl, Job* pJob, const std::string& original, std::string& why )
	{
		const std::string final_ = DocText( pJob );
		std::vector<std::string> states;   // the document before each undo (= after each redo)
		while( ctrl.Editor().History().UndoDepth() > 0 ) {
			states.push_back( DocText( pJob ) );
			if( !ctrl.Undo() ) { why = "an undo was refused: " + ctrl.ConsumeHistoryNotice(); return false; }
		}
		if( DocText( pJob ) != original ) { why = "undo-all did not restore the original bytes"; return false; }
		while( ctrl.Editor().History().RedoDepth() > 0 ) {
			if( !ctrl.Redo() ) { why = "a redo was refused: " + ctrl.ConsumeHistoryNotice(); return false; }
			if( states.empty() || DocText( pJob ) != states.back() ) { why = "a redo did not restore that step's bytes"; return false; }
			states.pop_back();
		}
		if( DocText( pJob ) != final_ ) { why = "redo-all did not restore the final bytes"; return false; }
		return true;
	}

	//! The reviewer's two repros.
	void TestDeleteUndoAnchored()
	{
		std::printf( "T2e: a Delete's undo comes back where it was, byte for byte...\n" );
		{
			const std::string tmp = TempPath( "entitytemplates_t2e1.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			Check( pJob != nullptr, "T2e fixture loads" );
			if( !pJob ) return;
			SceneEditController ctrl( *pJob, nullptr );
			const std::string original = DocText( pJob );
			Check( ctrl.RemoveEntity( Category::Painter, String( "pnt_c" ) ).applied, "T2e (1) Delete pnt_c" );
			Check( ctrl.DuplicateGraphNode( RISE::ChunkCategory::Painter, String( "pnt_b" ), nullptr ).commit.applied, "T2e (1) Duplicate Node pnt_b" );
			Check( ctrl.Undo() && ctrl.Undo(), "T2e (1) Cmd-Z twice" );
			const std::string now = DocText( pJob );
			Check( now == original, "T2e (1) MONEY: pnt_c is back before `# the material`, the document byte for byte" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
		{
			const std::string tmp = TempPath( "entitytemplates_t2e2.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			if( !pJob ) return;
			SceneEditController ctrl( *pJob, nullptr );
			const std::string original = DocText( pJob );
			Check( ctrl.DuplicateEntity( Category::Material, String( "mat_two" ), nullptr ).applied, "T2e (2) Duplicate mat_two" );
			Check( ctrl.RemoveEntity( Category::Light, String( "lgt_unused" ) ).applied, "T2e (2) Delete lgt_unused" );
			Check( ctrl.DuplicateGraphNode( RISE::ChunkCategory::Painter, String( "pnt_b" ), nullptr ).commit.applied, "T2e (2) Duplicate Node" );
			Check( ctrl.Undo() && ctrl.Undo() && ctrl.Undo(), "T2e (2) Cmd-Z three times" );
			const std::string now = DocText( pJob );
			Check( now.find( "name lgt_unused" ) < now.find( "# trailing comment" ) &&
			       now.find( "# trailing comment" ) < now.find( "name lgt_two" ),
			       "T2e (2) lgt_unused is back before `# trailing comment` and lgt_two (the light order holds)" );
			Check( now == original, "T2e (2) MONEY: the document byte for byte" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//! The reviewer's randomized probe, deterministic: fixed seeds, mixed Duplicate / Delete / Duplicate Node
	//! steps on kAnchorScene; after every step, undo-all must give the original bytes and redo-all that
	//! step's bytes.  (Light property edits are not among the steps: see the light-formatting note.)
	void TestMixedSequenceProbe()
	{
		std::printf( "T2f: randomized mixed sequences, every step exact...\n" );
		const unsigned kSeeds[] = { 1u, 7u, 13u, 42u, 101u, 202u, 303u, 404u, 555u, 909u,
		                            11u, 23u, 37u, 59u, 71u, 97u, 131u, 257u, 613u, 1024u };
		const int kSteps = 24;
		int exactSteps = 0, inexactSteps = 0, opsApplied = 0, envOps = 0;
		const std::string filmless = FilmlessAnchorScene();
		for( int fixture = 0; fixture < 2; ++fixture )
		for( const unsigned seed : kSeeds ) {
			const std::string tmp = TempPath( "entitytemplates_probe.RISEscene" );
			Job* pJob = LoadScene( fixture == 0 ? kAnchorScene : filmless.c_str(), tmp );
			if( !pJob ) { Check( false, "T2f fixture loads" ); return; }
			{
				SceneEditController ctrl( *pJob, nullptr );
				const std::string original = DocText( pJob );
				unsigned state = seed;
				const auto rnd = [&]( unsigned n ) { state = state * 1103515245u + 12345u; return ( state >> 16 ) % n; };
				const auto names = [&]( Category cat ) {
					std::vector<std::string> out;
					for( unsigned i = 0; i < ctrl.CategoryEntityCount( cat ); ++i ) {
						const std::string n( ctrl.CategoryEntityName( cat, i ).c_str() );
						if( !n.empty() && n != "none" ) out.push_back( n );
					}
					return out;
				};
				for( int step = 0; step < kSteps; ++step ) {
					const unsigned before = ctrl.Editor().History().UndoDepth();
					const unsigned op = rnd( 5 );
					const Category cat = ( op % 2 ) ? Category::Painter : ( op == 4 ? Category::Light : Category::Material );
					const std::vector<std::string> pool = names( cat );
					if( pool.empty() ) continue;
					const String target( pool[ rnd( static_cast<unsigned>( pool.size() ) ) ].c_str() );
					if( op == 0 || op == 1 ) ctrl.DuplicateEntity( cat, target, nullptr );
					else if( op == 2 || op == 3 )
						ctrl.DuplicateGraphNode( op == 3 ? RISE::ChunkCategory::Painter : RISE::ChunkCategory::Material, target, nullptr );
					else ctrl.RemoveEntity( cat, target );   // refused while referenced: no step
					if( rnd( 3 ) == 0 && op != 4 ) {
						const std::vector<std::string> lights = names( Category::Light );
						const std::vector<std::string> painters = names( Category::Painter );
						if( !painters.empty() ) ctrl.RemoveEntity( Category::Painter, String( painters[ rnd( static_cast<unsigned>( painters.size() ) ) ].c_str() ) );
						else if( !lights.empty() ) ctrl.RemoveEntity( Category::Light, String( lights[0].c_str() ) );
					}
					// Doc 94 Q3 leftovers: the Environment panel's actions, each one step.
					if( rnd( 2 ) == 0 ) {
						SceneEditController::EnvironmentInfo env;
						ctrl.GetEnvironment( env );
						const std::string hdri = TempPath( rnd( 2 ) ? "probe_env_a.hdr" : "probe_env_b.exr" );
						const unsigned envBefore = ctrl.Editor().History().UndoDepth();
						switch( rnd( 10 ) ) {
							case 0:  if( !env.hasEnvironment ) ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ); break;
							case 1:  ctrl.SetEnvironmentScale( 0.5 + 0.25 * rnd( 8 ) ); break;
							case 2:  ctrl.SetEnvironmentOrient( 10.0 * rnd( 9 ), 15.0 * rnd( 6 ), 0.0 ); break;
							case 3:  ctrl.SetEnvironmentBackground( !env.background ); break;
							case 4:  ctrl.SetEnvironmentFile( String( hdri.c_str() ) ); break;
							case 5:  ctrl.RemoveEnvironment(); break;
							case 6:  ctrl.SetPropertyForCategory( Category::Film, String( rnd( 2 ) ? "width" : "height" ),
							                                      String( std::to_string( 16 + 4 * rnd( 6 ) ).c_str() ) ); break;
							case 7:  ctrl.SetPropertyForCategory( Category::Film, String( "pixelAR" ), String( rnd( 2 ) ? "1.5" : "1" ) ); break;
							case 8: {   // a light template (the Hosek-Wilkie sky among them)
								const unsigned n = EntityTemplates::Count( Category::Light );
								if( n ) ctrl.InstantiateEntityTemplate( Category::Light, rnd( n ), nullptr );
								break;
							}
							default: {
								const FilmPreset* fp = FilmIntrospection::PresetAt( rnd( 2 ) );
								if( fp ) ctrl.SetSelection( Category::Film, String( fp->label ) );
								break;
							}
						}
						if( ctrl.Editor().History().UndoDepth() > envBefore ) ++envOps;
					}
					if( ctrl.Editor().History().UndoDepth() == before ) continue;
					++opsApplied;
					std::string why;
					if( UndoRedoAllExact( ctrl, pJob, original, why ) ) ++exactSteps;
					else {
						++inexactSteps;
						Check( false, std::string( fixture ? "T2f [film-less] seed " : "T2f seed " ) + std::to_string( seed ) +
						       " step " + std::to_string( step ) + ": " + why );
						break;
					}
				}
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
		std::printf( "  probe: 2 fixtures x %d seeds, %d operations landed (%d of them with an environment, film or light-template step), %d steps checked exact, %d inexact\n",
		             (int)( sizeof( kSeeds ) / sizeof( kSeeds[0] ) ), opsApplied, envOps, exactSteps, inexactSteps );
		Check( inexactSteps == 0 && exactSteps >= 50, "T2f MONEY: every step of every sequence undoes and redoes exactly (" +
		       std::to_string( exactSteps ) + " steps)" );
	}

	//------------------------------------------------------------------
	// T2g (doc 94 Q3 follow-up): a light property edit's undo writes back the
	// chunk's own text (`power 3.0`), not the live light's (`power 3`) -- for
	// a light from the file and for one a template added.
	//------------------------------------------------------------------
	void TestLightEditUndoExact()
	{
		std::printf( "T2g: a light property edit undoes byte for byte...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2g.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T2g fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const std::string original = DocText( pJob );
		ctrl.ForTest_SetSelection( Category::Light, String( "lgt_unused" ) );
		Check( ctrl.SetPropertyForCategory( Category::Light, String( "power" ), String( "5" ) ) &&
		       DocText( pJob ) != original, "T2g (premise) the user sets lgt_unused's power" );
		Check( ctrl.Undo() && DocText( pJob ) == original, "T2g MONEY: undo gives `power 3.0` back, byte for byte" );
		Check( ctrl.Redo() && ctrl.Undo() && DocText( pJob ) == original, "T2g ... and again after a redo" );

		String added;
		Check( ctrl.InstantiateEntityTemplate( Category::Light, 0, &added ).applied, "T2g (premise) a template adds a light" );
		const std::string withTemplate = DocText( pJob );
		ctrl.ForTest_SetSelection( Category::Light, added );
		Check( ctrl.SetPropertyForCategory( Category::Light, String( "power" ), String( "7" ) ) &&
		       DocText( pJob ) != withTemplate, "T2g (premise) the user sets the template light's power" );
		Check( ctrl.Undo() && DocText( pJob ) == withTemplate, "T2g MONEY: the template light's undo is byte for byte too" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2h / T2i (doc 94 Q3 leftovers): two unnamed rasterizers with a painter
	// between them.  Out of band (a direct Job call, no history) the FIRST
	// rasterizer goes: "the first pathtracing_pel_rasterizer" now names the
	// other one.  The painter's Delete-undo (T2h) and its Redo (T2i) must
	// anchor on the chunk after it, by its exact bytes, not on "the first".
	//------------------------------------------------------------------
	const char* const kTwoRasterizerScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 4\npixel_filter box\noidn_denoise false\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_mid\ncolor 0.3 0.3 0.3\n}\n"
		"# kept with the painter's neighbour\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 24\nheight 24\n}\n\n"
		"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_a\ncolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\nname mat_one\nreflectance pnt_a\n}\n\n"
		"sphere_geometry\n{\nname sph\nradius 0.8\n}\n\n"
		"standard_object\n{\nname obj_sph\ngeometry sph\nmaterial mat_one\n}\n";
	const char* const kFirstRasterizer = "pathtracing_pel_rasterizer\n{\nsamples 4\npixel_filter box\noidn_denoise false\n}\n\n";

	//! Out of band: remove the first rasterizer's text from the Document (no history), and rebind the editor.
	bool RemoveFirstRasterizerOutOfBand( SceneEditController& ctrl, Job* pJob )
	{
		std::string text = DocText( pJob );
		const std::size_t at = text.find( kFirstRasterizer );
		if( at == std::string::npos ) return false;
		text.erase( at, std::strlen( kFirstRasterizer ) );
		char diag[256];
		const int code = pJob->ApplyCstReplaceDocumentText( text.c_str(), /*restoreActiveRasterizer*/ false, diag, sizeof( diag ) );
		ctrl.Editor().RebindScene( *pJob->GetScene() );
		ctrl.Editor().SetMaterialManager( pJob->GetMaterials() );
		ctrl.Editor().SetShaderManager( pJob->GetShaders() );
		ctrl.Editor().SetPainterManager( pJob->GetPainters() );
		ctrl.Editor().SetScalarPainterManager( pJob->GetScalarPainters() );
		ctrl.Editor().SetJob( pJob );
		return code == 2 || code == 3;
	}

	void TestDeleteUndoAmbiguousNeighbour()
	{
		std::printf( "T2h/T2i: a Delete's undo and redo next to a twin-identity neighbour removed out of band...\n" );
		{
			const std::string tmp = TempPath( "entitytemplates_t2h.RISEscene" );
			Job* pJob = LoadScene( kTwoRasterizerScene, tmp );
			Check( pJob != nullptr, "T2h fixture loads" );
			if( !pJob ) return;
			SceneEditController ctrl( *pJob, nullptr );
			std::string expect = DocText( pJob );
			expect.erase( expect.find( kFirstRasterizer ), std::strlen( kFirstRasterizer ) );
			Check( ctrl.RemoveEntity( Category::Painter, String( "pnt_mid" ) ).applied, "T2h the user deletes pnt_mid" );
			Check( RemoveFirstRasterizerOutOfBand( ctrl, pJob ), "T2h (premise) the first rasterizer goes, out of band" );
			const bool undone = ctrl.Undo();
			const std::string notice = ctrl.ConsumeHistoryNotice();
			const std::string now = DocText( pJob );
			Check( undone && now.find( "name pnt_mid" ) < now.find( "samples 8" ),
			       "T2h MONEY: pnt_mid comes back BEFORE the remaining rasterizer (" + notice + ")" );
			Check( now == expect, "T2h ... byte for byte where it was" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
		{
			const std::string tmp = TempPath( "entitytemplates_t2i.RISEscene" );
			Job* pJob = LoadScene( kTwoRasterizerScene, tmp );
			if( !pJob ) return;
			SceneEditController ctrl( *pJob, nullptr );
			Check( ctrl.RemoveEntity( Category::Painter, String( "pnt_mid" ) ).applied, "T2i the user deletes pnt_mid" );
			const std::string afterDelete = DocText( pJob );
			Check( ctrl.Undo(), "T2i Cmd-Z puts it back" );
			Check( RemoveFirstRasterizerOutOfBand( ctrl, pJob ), "T2i (premise) the first rasterizer goes, out of band" );
			std::string expect = afterDelete;
			expect.erase( expect.find( kFirstRasterizer ), std::strlen( kFirstRasterizer ) );
			Check( ctrl.Redo(), "T2i Shift-Cmd-Z" );
			Check( DocText( pJob ) == expect,
			       "T2i MONEY: the redo takes out exactly the bytes the Delete took, anchored on the chunk after" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//------------------------------------------------------------------
	// T2j (doc 94 Q3 leftovers): a Redo that must anchor from the chunk
	// AFTER.  An unnamed `timeline` is removed (keyword-addressed: the only
	// one), and undone; then, out of band, a second timeline is put right
	// after the chunk before it -- the chunk-before side no longer holds, and
	// "the timeline" is ambiguous, so the by-name erase the redo used to fall
	// back to refuses.  The anchored redo takes out exactly the Delete's
	// bytes from the chunk-after side.
	//------------------------------------------------------------------
	const char* const kTimelineScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 24\nheight 24\n}\n\n"
		"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname pnt_a\ncolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\nname mat_one\nreflectance pnt_a\n}\n\n"
		"sphere_geometry\n{\nname sph\nradius 0.8\n}\n\n"
		"standard_object\n{\nname obj_sph\ngeometry sph\nmaterial mat_one\n}\n\n"
		"animation_options\n{\ntime_start 0\ntime_end 10\nnum_frames 11\n}\n\n"
		"timeline\n{\nelement_type object\nelement obj_sph\nparam position\n\ntime 0\nvalue 0 0 0\n\ntime 10\nvalue 0.2 0 0\n}\n\n"
		"omni_light\n{\nname lgt_after\npower 2\ncolor 1 1 1\nposition 0 3 0\n}\n";

	void TestRedoFromTheChunkAfter()
	{
		std::printf( "T2j: a Delete's redo anchored on the chunk after...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2j.RISEscene" );
		Job* pJob = LoadScene( kTimelineScene, tmp );
		Check( pJob != nullptr, "T2j fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const SceneEditController::AgentCommitResult rm = ctrl.ApplyAgentRemoveChunk( String( "timeline" ), String( "timeline" ), nullptr );
		Check( rm.applied, "T2j the timeline is removed: " + std::string( rm.message.c_str() ) );
		const std::string afterDelete = DocText( pJob );
		Check( ctrl.Undo(), "T2j Cmd-Z puts it back" );
		// Out of band: a second timeline right after animation_options (no history).
		const std::string marker = "num_frames 11\n}";
		const std::string extra = "\ntimeline\n{\nelement_type object\nelement obj_sph\nparam position\n\ntime 0\nvalue 0 0 0\n\ntime 10\nvalue 0 0.3 0\n}";
		std::string text = DocText( pJob );
		const std::size_t at = text.find( marker );
		Check( at != std::string::npos, "T2j (premise) animation_options found" );
		if( at == std::string::npos ) { pJob->release(); return; }
		text.insert( at + marker.size(), extra );
		char diag[256];
		const int code = pJob->ApplyCstReplaceDocumentText( text.c_str(), true, diag, sizeof( diag ) );
		ctrl.Editor().RebindScene( *pJob->GetScene() );
		ctrl.Editor().SetMaterialManager( pJob->GetMaterials() );
		ctrl.Editor().SetShaderManager( pJob->GetShaders() );
		ctrl.Editor().SetPainterManager( pJob->GetPainters() );
		ctrl.Editor().SetScalarPainterManager( pJob->GetScalarPainters() );
		ctrl.Editor().SetJob( pJob );
		Check( code == 2 || code == 3, "T2j (premise) the out-of-band timeline landed: " + std::string( diag ) );
		std::string expect = afterDelete;
		expect.insert( expect.find( marker ) + marker.size(), extra );
		const bool redone = ctrl.Redo();
		const std::string notice = ctrl.ConsumeHistoryNotice();
		Check( redone && DocText( pJob ) == expect,
		       "T2j MONEY: the redo takes out exactly the Delete's bytes, anchored on the chunk after (" + notice + ")" );
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2k (doc 94 Q3 leftovers): a light edit of a multi-value parameter
	// written with irregular spacing (`position   0  -3  0`) undoes to the
	// line's own bytes.  The value replay single-spaced it, and an earlier
	// Duplicate's undo then refused (the copy no longer had its bytes).
	//------------------------------------------------------------------
	void TestLightEditIrregularSpacing()
	{
		std::printf( "T2k: a light edit of an irregularly spaced vector undoes byte for byte...\n" );
		std::string scene( kAnchorScene );
		const std::string from = "position 0 -3 0";
		scene.replace( scene.find( from ), from.size(), "position   0  -3  0" );
		const std::string tmp = TempPath( "entitytemplates_t2k.RISEscene" );
		Job* pJob = LoadScene( scene.c_str(), tmp );
		Check( pJob != nullptr, "T2k fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const std::string original = DocText( pJob );
		String copy;
		Check( ctrl.DuplicateEntity( Category::Light, String( "lgt_two" ), &copy ).applied, "T2k the user duplicates lgt_two" );
		const std::string afterDuplicate = DocText( pJob );
		ctrl.ForTest_SetSelection( Category::Light, copy );
		Check( ctrl.SetPropertyForCategory( Category::Light, String( "position" ), String( "1 2 3" ) ), "T2k (premise) the copy moves" );
		Check( ctrl.Undo() && DocText( pJob ) == afterDuplicate, "T2k MONEY: the move undoes to `position   0  -3  0`, byte for byte" );
		Check( ctrl.Redo() && ctrl.Undo() && DocText( pJob ) == afterDuplicate, "T2k ... and again after a redo" );
		Check( ctrl.Undo() && DocText( pJob ) == original, "T2k MONEY: and the Duplicate still undoes" );
		ctrl.ForTest_SetSelection( Category::Light, String( "lgt_two" ) );
		Check( ctrl.SetPropertyForCategory( Category::Light, String( "position" ), String( "4 5 6" ) ) &&
		       ctrl.Undo() && DocText( pJob ) == original, "T2k the original light's move undoes byte for byte too" );
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2l (doc 94 Q3 leftovers): every Environment panel action -- add,
	// intensity, rotation, background, swap file, remove -- is ONE labelled
	// history step whose undo and redo give the document back byte for byte
	// (and the live environment with it).  The radiance_* edits used to
	// record nothing: an undo left the rasterizer's text changed.
	//------------------------------------------------------------------
	void TestEnvironmentStepsUndo()
	{
		std::printf( "T2l: the Environment panel's actions undo and redo byte for byte...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2l.RISEscene" );
		Job* pJob = LoadScene( kAnchorScene, tmp );
		Check( pJob != nullptr, "T2l fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );
		const std::string original = DocText( pJob );
		const std::string hdriA = TempPath( "t2l_env_a.hdr" );
		const std::string hdriB = TempPath( "t2l_env_b.exr" );
		struct Step { const char* label; std::function<bool()> run; };
		const std::vector<Step> steps = {
			{ "Add Environment",             [&]{ return ctrl.AddEnvironment( String( hdriA.c_str() ), nullptr ).applied; } },
			{ "Set Environment Intensity",   [&]{ return ctrl.SetEnvironmentScale( 2.5 ); } },
			{ "Rotate Environment",          [&]{ return ctrl.SetEnvironmentOrient( 30.0, 45.0, 0.0 ); } },
			{ "Hide Environment Background", [&]{ return ctrl.SetEnvironmentBackground( false ); } },
			{ "Set Environment",             [&]{ return ctrl.SetEnvironmentFile( String( hdriB.c_str() ) ); } },
			{ "Remove Environment",          [&]{ return ctrl.RemoveEnvironment(); } },
		};
		for( const Step& st : steps ) {
			const std::string label( st.label );
			const std::string before = DocText( pJob );
			SceneEditController::EnvironmentInfo envBefore;
			ctrl.GetEnvironment( envBefore );
			const unsigned depth = ctrl.Editor().History().UndoDepth();
			Check( st.run(), "T2l (premise) " + label + " applies" );
			const std::string after = DocText( pJob );
			SceneEditController::EnvironmentInfo envAfter;
			ctrl.GetEnvironment( envAfter );
			Check( after != before, "T2l (premise) " + label + " changed the document" );
			// ONE step: one record, or one composite (Add: the painter insert and the bind) -- a single Undo below
			// gives `before` back.
			Check( ctrl.Editor().History().UndoDepth() > depth, "T2l MONEY: " + label + " is recorded" );
			Check( std::string( ctrl.UndoLabel().c_str() ).find( label ) != std::string::npos,
			       "T2l " + label + " is labelled (" + std::string( ctrl.UndoLabel().c_str() ) + ")" );
			Check( ctrl.Undo() && DocText( pJob ) == before, "T2l MONEY: " + label + " undoes byte for byte" );
			SceneEditController::EnvironmentInfo envUndone;
			ctrl.GetEnvironment( envUndone );
			Check( envUndone.hasEnvironment == envBefore.hasEnvironment && envUndone.scale == envBefore.scale &&
			       envUndone.background == envBefore.background &&
			       std::string( envUndone.painterName.c_str() ) == std::string( envBefore.painterName.c_str() ),
			       "T2l " + label + "'s undo gives the live environment back too" );
			Check( ctrl.Redo() && DocText( pJob ) == after, "T2l MONEY: " + label + " redoes byte for byte" );
			SceneEditController::EnvironmentInfo envRedone;
			ctrl.GetEnvironment( envRedone );
			// (After a Remove the live radiance_scale / _background keep their values while the document drops
			// them -- they act on no map; the redo, a re-derive, reads the document's defaults.  So only a bound
			// environment's values are compared.)
			Check( envRedone.hasEnvironment == envAfter.hasEnvironment &&
			       std::string( envRedone.painterName.c_str() ) == std::string( envAfter.painterName.c_str() ) &&
			       ( !envAfter.hasEnvironment ||
			         ( envRedone.scale == envAfter.scale && envRedone.background == envAfter.background ) ),
			       "T2l " + label + "'s redo gives the live environment back too" );
		}
		std::string why;
		Check( UndoRedoAllExact( ctrl, pJob, original, why ), "T2l the whole sequence undoes and redoes exactly: " + why );
		// Review P3: Set file to the file already bound changes nothing -- no step, and the redo stays.
		Check( ctrl.Undo() && ctrl.Undo(), "T2l (premise) back to a bound environment with two steps to redo" );
		SceneEditController::EnvironmentInfo bound;
		ctrl.GetEnvironment( bound );
		const unsigned int undoDepth = ctrl.Editor().History().UndoDepth();
		const unsigned int redoDepth = ctrl.Editor().History().RedoDepth();
		const std::string label = std::string( ctrl.UndoLabel().c_str() );
		const std::string beforeSame = DocText( pJob );
		Check( bound.hasEnvironment && ctrl.SetEnvironmentFile( bound.file ), "T2l (premise) Set file to the bound file" );
		Check( DocText( pJob ) == beforeSame && ctrl.Editor().History().UndoDepth() == undoDepth &&
		       ctrl.Editor().History().RedoDepth() == redoDepth && std::string( ctrl.UndoLabel().c_str() ) == label,
		       "T2l MONEY: the bound file again records nothing and keeps the redo (" + std::string( ctrl.UndoLabel().c_str() ) + ")" );
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2m (doc 94 Q3 leftovers, review P1): an Environment step's undo and
	// redo touch only the rasterizer chunk (and the painter its Add put in),
	// so an edit made elsewhere since -- here a film edit made out of band
	// (a direct Job call, no history: what the Film inspector used to do) --
	// survives both, in the text and live.  And with the film edit made in
	// the inspector (its own step now), the reviewer's sequence undoes the
	// film first, then the environment.
	//------------------------------------------------------------------
	unsigned int LiveFilmHeight( Job* pJob )
	{
		const IScene* scene = pJob->GetScene();
		const IFilm* film = scene ? scene->GetFilm() : nullptr;
		return film ? film->GetHeight() : 0;
	}

	//! Out of band: the film's height, live and in the Document, with no history record.
	void FilmHeightOutOfBand( Job* pJob, unsigned int h )
	{
		const IScene* scene = pJob->GetScene();
		const IFilm* film = scene ? scene->GetFilm() : nullptr;
		if( !film ) return;
		pJob->SetFilm( film->GetWidth(), h, film->GetPixelAR() );
		char buf[32];
		std::snprintf( buf, sizeof( buf ), "%u", h );
		pJob->ApplyCstFilmEdit( nullptr, buf, nullptr );
	}

	void TestEnvironmentStepKeepsOtherEdits()
	{
		std::printf( "T2m: an Environment step's undo / redo keeps a film edit made since...\n" );
		const std::string hdri = TempPath( "t2m_env.hdr" );
		struct Case { const char* label; std::function<bool( SceneEditController& )> run; bool needsEnv; };
		const std::vector<Case> cases = {
			{ "Set Environment Intensity", []( SceneEditController& c ) { return c.SetEnvironmentScale( 2.5 ); }, true },
			{ "Add Environment", [&]( SceneEditController& c ) { return c.AddEnvironment( String( hdri.c_str() ), nullptr ).applied; }, false },
			{ "Remove Environment", []( SceneEditController& c ) { return c.RemoveEnvironment(); }, true },
		};
		for( const Case& cs : cases ) {
			const std::string w = std::string( "T2m [" ) + cs.label + "] ";
			const std::string tmp = TempPath( "entitytemplates_t2m.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			Check( pJob != nullptr, w + "fixture loads" );
			if( !pJob ) return;
			{
				SceneEditController ctrl( *pJob, nullptr );
				if( cs.needsEnv ) Check( ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ).applied, w + "(premise) an environment is bound" );
				const std::string before = DocText( pJob );
				Check( cs.run( ctrl ), w + "(premise) applies" );
				const std::string after = DocText( pJob );
				FilmHeightOutOfBand( pJob, 40 );
				const std::string film40 = "width 24\nheight 40\n";
				Check( DocText( pJob ).find( film40 ) != std::string::npos, w + "(premise) the film is 40 high, in the text" );
				const bool undone = ctrl.Undo();
				const std::string notice = ctrl.ConsumeHistoryNotice();
				std::string expect = before;
				expect.replace( expect.find( "width 24\nheight 24\n" ), film40.size(), film40 );
				Check( undone && DocText( pJob ) == expect,
				       w + "MONEY: Undo takes the step back and keeps the film edit, byte for byte (" + notice + ")" );
				Check( LiveFilmHeight( pJob ) == 40, w + "MONEY: ... and the live film is still 40 high" );
				FilmHeightOutOfBand( pJob, 48 );
				const std::string film48 = "width 24\nheight 48\n";
				expect = after;
				expect.replace( expect.find( "width 24\nheight 24\n" ), film48.size(), film48 );
				const bool redone = ctrl.Redo();
				const std::string notice2 = ctrl.ConsumeHistoryNotice();
				Check( redone && DocText( pJob ) == expect,
				       w + "MONEY: Redo puts the step back and keeps the film edit made between, byte for byte (" + notice2 + ")" );
				Check( LiveFilmHeight( pJob ) == 48, w + "MONEY: ... and the live film is still 48 high" );
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
		// The rasterizer chunk itself changed since, out of band: the step refuses with a notice and overwrites nothing.
		{
			const std::string tmp = TempPath( "entitytemplates_t2m3.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			if( !pJob ) return;
			{
				SceneEditController ctrl( *pJob, nullptr );
				Check( ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ).applied && ctrl.SetEnvironmentScale( 2.5 ),
				       "T2m (refuse) an environment, then its intensity 2.5" );
				pJob->ApplyCstEnvironmentEdit( "radiance_scale", "7" );   // out of band: no history
				const std::string changed = DocText( pJob );
				const bool undone = ctrl.Undo();
				const std::string notice = ctrl.ConsumeHistoryNotice();
				Check( !undone && DocText( pJob ) == changed && notice.find( "no longer holds" ) != std::string::npos,
				       "T2m MONEY (refuse): the intensity's undo refuses with a notice and changes nothing (" + notice + ")" );
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
		// The reviewer's sequence, with the film edit made in the inspector: two steps, undone film first.
		{
			const std::string tmp = TempPath( "entitytemplates_t2m2.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			if( !pJob ) return;
			{
				SceneEditController ctrl( *pJob, nullptr );
				Check( ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ).applied, "T2m (seq) an environment is bound" );
				const std::string s0 = DocText( pJob );
				Check( ctrl.SetEnvironmentScale( 2.5 ), "T2m (seq) Set Environment Intensity 2.5" );
				const std::string s1 = DocText( pJob );
				Check( ctrl.SetPropertyForCategory( Category::Film, String( "height" ), String( "40" ) ), "T2m (seq) film height 40 in the inspector" );
				const std::string s2 = DocText( pJob );
				Check( std::string( ctrl.UndoLabel().c_str() ).find( "Set Film Height" ) != std::string::npos,
				       "T2m (seq) the film edit is its own labelled step (" + std::string( ctrl.UndoLabel().c_str() ) + ")" );
				Check( ctrl.Undo() && DocText( pJob ) == s1 && LiveFilmHeight( pJob ) == 24, "T2m (seq) Cmd-Z takes back the film edit" );
				Check( ctrl.Undo() && DocText( pJob ) == s0, "T2m (seq) Cmd-Z takes back the intensity" );
				Check( ctrl.Redo() && ctrl.Redo() && DocText( pJob ) == s2 && LiveFilmHeight( pJob ) == 40, "T2m (seq) both redo" );
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//------------------------------------------------------------------
	// T2n (doc 94 Q3 leftovers): the Film inspector's width / height /
	// pixel aspect edits and a film preset are each one labelled step,
	// byte-exact both ways, the live film following.
	//------------------------------------------------------------------
	void TestFilmStepsUndo()
	{
		std::printf( "T2n: film inspector edits and presets undo and redo byte for byte...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2n.RISEscene" );
		Job* pJob = LoadScene( kAnchorScene, tmp );
		Check( pJob != nullptr, "T2n fixture loads" );
		if( !pJob ) return;
		{
			SceneEditController ctrl( *pJob, nullptr );
			const std::string original = DocText( pJob );
			const FilmPreset* preset = FilmIntrospection::PresetAt( 0 );
			Check( preset != nullptr, "T2n (premise) a film preset exists" );
			struct Step { std::string label; std::function<bool()> run; };
			const std::vector<Step> steps = {
				{ "Set Film Width",              [&]{ return ctrl.SetPropertyForCategory( Category::Film, String( "width" ), String( "32" ) ); } },
				{ "Set Film Height",             [&]{ return ctrl.SetPropertyForCategory( Category::Film, String( "height" ), String( "20" ) ); } },
				{ "Set Film Pixel Aspect Ratio", [&]{ return ctrl.SetPropertyForCategory( Category::Film, String( "pixelAR" ), String( "1.25" ) ); } },
				{ std::string( "Film Preset " ) + ( preset ? preset->label : "" ),
				                                 [&]{ return preset && ctrl.SetSelection( Category::Film, String( preset->label ) ); } },
			};
			for( const Step& st : steps ) {
				const std::string before = DocText( pJob );
				const unsigned int hBefore = LiveFilmHeight( pJob );
				const unsigned int depth = ctrl.Editor().History().UndoDepth();
				Check( st.run(), "T2n (premise) " + st.label + " applies" );
				const std::string after = DocText( pJob );
				const unsigned int hAfter = LiveFilmHeight( pJob );
				Check( after != before, "T2n (premise) " + st.label + " changed the document" );
				Check( ctrl.Editor().History().UndoDepth() == depth + 1, "T2n MONEY: " + st.label + " is ONE history step" );
				Check( std::string( ctrl.UndoLabel().c_str() ).find( st.label ) != std::string::npos,
				       "T2n " + st.label + " is labelled (" + std::string( ctrl.UndoLabel().c_str() ) + ")" );
				Check( ctrl.Undo() && DocText( pJob ) == before && LiveFilmHeight( pJob ) == hBefore,
				       "T2n MONEY: " + st.label + " undoes byte for byte, the live film with it" );
				Check( ctrl.Redo() && DocText( pJob ) == after && LiveFilmHeight( pJob ) == hAfter,
				       "T2n MONEY: " + st.label + " redoes byte for byte, the live film with it" );
			}
			const unsigned int depth = ctrl.Editor().History().UndoDepth();
			Check( preset && ctrl.SetSelection( Category::Film, String( preset->label ) ) &&
			       ctrl.Editor().History().UndoDepth() == depth, "T2n the same preset again changes nothing and records nothing" );
			std::string why;
			Check( UndoRedoAllExact( ctrl, pJob, original, why ), "T2n the whole sequence undoes and redoes exactly: " + why );
		}
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2o (doc 94 Q3 leftovers, re-review): on a scene with no `film` chunk
	// the first film edit appends one; a Delete's undo since re-groups the
	// trivia before it, and the film step's undo must still take out exactly
	// its bytes (it refused, and so did every older step).  Also: the
	// cached camera size follows a film undo / redo.
	//------------------------------------------------------------------
	void TestFilmlessFilmStep()
	{
		std::printf( "T2o: a film step on a film-less scene undoes after a Delete's undo...\n" );
		const std::string tmp = TempPath( "entitytemplates_t2o.RISEscene" );
		const std::string filmlessText = FilmlessAnchorScene();
		Job* pJob = LoadScene( filmlessText.c_str(), tmp );
		Check( pJob != nullptr, "T2o fixture loads" );
		if( !pJob ) return;
		{
			SceneEditController ctrl( *pJob, nullptr );
			const std::string original = DocText( pJob );
			Check( original.find( "\nfilm\n" ) == std::string::npos, "T2o (premise) no film chunk" );
			Check( ctrl.SetPropertyForCategory( Category::Film, String( "width" ), String( "32" ) ), "T2o the user sets the film width" );
			const std::string withFilm = DocText( pJob );
			unsigned int w = 0, h = 0;
			Check( ctrl.GetCameraDimensions( w, h ) && w == 32, "T2o (premise) the camera size is 32 wide" );
			Check( ctrl.RemoveEntity( Category::Painter, String( "pnt_c" ) ).applied, "T2o ... deletes pnt_c" );
			Check( ctrl.Undo() && DocText( pJob ) == withFilm, "T2o Cmd-Z puts pnt_c back, byte for byte" );
			const bool undone = ctrl.Undo();
			const std::string notice = ctrl.ConsumeHistoryNotice();
			Check( undone && DocText( pJob ) == original,
			       "T2o MONEY: Cmd-Z takes the film edit back, its appended chunk with it (" + notice + ")" );
			const IScene* scene = pJob->GetScene();
			const unsigned int liveW = scene && scene->GetFilm() ? scene->GetFilm()->GetWidth() : 0;
			Check( ctrl.GetCameraDimensions( w, h ) && w == liveW && liveW != 32,
			       "T2o MONEY: the cached camera size follows the undo (" + std::to_string( w ) + " vs film " + std::to_string( liveW ) + ")" );
			Check( ctrl.Redo() && DocText( pJob ) == withFilm && ctrl.GetCameraDimensions( w, h ) && w == 32,
			       "T2o the redo appends it again, and the camera size follows" );
			Check( ctrl.Redo(), "T2o ... and the Delete redoes" );
			std::string why;
			Check( UndoRedoAllExact( ctrl, pJob, original, why ), "T2o the whole sequence undoes and redoes exactly: " + why );
		}
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T2p (doc 94 Q3 leftovers, re-review): an Environment step's undo and
	// redo leave the active rasterizer alone; and Remove Environment keeps a
	// procedural sky's map, as a fresh load of the same text does.
	//------------------------------------------------------------------
	void TestEnvironmentStepsKeepActiveAndSky()
	{
		std::printf( "T2p: Environment undo keeps the active rasterizer; Remove keeps the sky...\n" );
		const std::string hdri = TempPath( "t2p_env.hdr" );
		{
			const std::string tmp = TempPath( "entitytemplates_t2p.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			Check( pJob != nullptr, "T2p fixture loads" );
			if( !pJob ) return;
			{
				SceneEditController ctrl( *pJob, nullptr );
				Check( ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ).applied && ctrl.SetEnvironmentScale( 2.5 ),
				       "T2p (premise) an environment at intensity 2.5" );
				const std::string afterScale = DocText( pJob );
				Check( ctrl.SetSelection( Category::Rasterizer, String( "bdpt_pel_rasterizer" ) ) &&
				       pJob->GetActiveRasterizerName() == "bdpt_pel_rasterizer", "T2p (premise) the viewport switches to BDPT" );
				Check( ctrl.Undo() && pJob->GetActiveRasterizerName() == "bdpt_pel_rasterizer",
				       "T2p MONEY: the intensity's undo leaves BDPT active (" + pJob->GetActiveRasterizerName() + ")" );
				Check( pJob->GetRasterizerParameter( "pathtracing_pel_rasterizer", "radiance_scale" ) == "1",
				       "T2p ... and puts path tracing's intensity back" );
				Check( ctrl.Redo() && pJob->GetActiveRasterizerName() == "bdpt_pel_rasterizer" && DocText( pJob ) == afterScale,
				       "T2p MONEY: the redo leaves BDPT active too (" + pJob->GetActiveRasterizerName() + ")" );
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
		{
			const std::string tmp = TempPath( "entitytemplates_t2p2.RISEscene" );
			Job* pJob = LoadScene( kAnchorScene, tmp );
			if( !pJob ) return;
			{
				SceneEditController ctrl( *pJob, nullptr );
				int sky = -1;
				for( unsigned i = 0; i < EntityTemplates::Count( Category::Light ); ++i ) {
					const EntityTemplateDef* d = EntityTemplates::At( Category::Light, i );
					if( d && d->label == std::string( "Hosek-Wilkie Sky" ) ) sky = static_cast<int>( i );
				}
				Check( sky >= 0 && ctrl.AddEnvironment( String( hdri.c_str() ), nullptr ).applied &&
				       ctrl.InstantiateEntityTemplate( Category::Light, static_cast<unsigned>( sky ), nullptr ).applied,
				       "T2p (premise) an environment and the Hosek-Wilkie sky template" );
				Check( ctrl.RemoveEnvironment(), "T2p (premise) Remove Environment" );
				const std::string text = DocText( pJob );
				const IScene* scene = pJob->GetScene();
				const bool liveHasMap = scene && scene->GetGlobalRadianceMap() != nullptr;
				const std::string tmp2 = TempPath( "entitytemplates_t2p3.RISEscene" );
				Job* fresh = LoadScene( text.c_str(), tmp2 );
				const bool freshHasMap = fresh && fresh->GetScene() && fresh->GetScene()->GetGlobalRadianceMap() != nullptr;
				if( fresh ) fresh->release();
				std::remove( tmp2.c_str() );
				Check( freshHasMap, "T2p (premise) a fresh load of the text has the sky's map" );
				Check( liveHasMap, "T2p MONEY: Remove Environment keeps the sky's map live, as the fresh load does" );
				Check( ctrl.Undo() && ctrl.Redo() && pJob->GetScene() && pJob->GetScene()->GetGlobalRadianceMap() != nullptr,
				       "T2p MONEY: and so do its undo and redo" );
			}
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//------------------------------------------------------------------
	// T3: remove-referenced refusal + unreferenced-remove success.
	//------------------------------------------------------------------
	void TestRemoveReferencedRefusal()
	{
		std::printf( "T3: remove-referenced refusal / unreferenced remove succeeds...\n" );
		const std::string tmp = TempPath( "entitytemplates_t3.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T3 fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		const unsigned int matCountBefore = ctrl.CategoryEntityCount( Category::Material );

		// mat_diffuse is bound to obj_sph -- removing it must be refused.
		const SceneEditController::AgentCommitResult refused =
			ctrl.RemoveEntity( Category::Material, String( "mat_diffuse" ) );
		Check( !refused.applied, "removing a still-referenced material is refused" );
		Check( refused.message.size() > 1, "refusal carries a non-empty message" );
		Check( ctrl.CategoryEntityCount( Category::Material ) == matCountBefore,
			"Material entity count unchanged after the refused remove" );
		Check( NameInCategory( ctrl, Category::Material, "mat_diffuse" ),
			"mat_diffuse still present after the refused remove" );

		// lgt_unused has no referrer -- removing it must succeed.
		const unsigned int lightCountBefore = ctrl.CategoryEntityCount( Category::Light );
		const SceneEditController::AgentCommitResult removed =
			ctrl.RemoveEntity( Category::Light, String( "lgt_unused" ) );
		Check( removed.applied, "removing an unreferenced light succeeds (" + std::string( removed.message.c_str() ) + ")" );
		Check( ctrl.CategoryEntityCount( Category::Light ) == lightCountBefore - 1,
			"Light entity count went down by one" );
		Check( !NameInCategory( ctrl, Category::Light, "lgt_unused" ),
			"lgt_unused no longer present after the successful remove" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T4: painter enumeration + a painter param edit via the new path.
	//------------------------------------------------------------------
	void TestPainterEnumerationAndEdit()
	{
		std::printf( "T4: painter enumeration + property edit...\n" );
		const std::string tmp = TempPath( "entitytemplates_t4.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T4 fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.CategoryEntityCount( Category::Painter ) >= 1, "at least one painter enumerated" );
		Check( NameInCategory( ctrl, Category::Painter, "pnt_albedo" ), "pnt_albedo appears in CategoryEntityName(Painter)" );

		// Path A: ApplyAgentParamEdit directly (the generic CST param-edit
		// path Category::Painter's SetProperty routes through).
		const SceneEditController::AgentCommitResult r1 = ctrl.ApplyAgentParamEdit(
			String( "pnt_albedo" ), String( "painter" ), String( "color" ), String( "0.25 0.25 0.25" ), nullptr );
		Check( r1.applied, "ApplyAgentParamEdit on pnt_albedo.color applied (" + std::string( r1.message.c_str() ) + ")" );

		{
			const std::vector<CameraProperty> rows =
				CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_albedo" ), "painter", "Painter chunk keyword" );
			bool found = false;
			for( const CameraProperty& row : rows )
			{
				if( std::string( row.name.c_str() ) == "color" )
				{
					found = true;
					Check( std::string( row.value.c_str() ) == "0.25 0.25 0.25",
						"CstIntrospection sees the edited color value (got `" + std::string( row.value.c_str() ) + "`)" );
				}
			}
			Check( found, "CstIntrospection::Inspect surfaces a `color` row for uniformcolor_painter" );
			Check( !rows.empty() && std::string( rows[0].name.c_str() ) == "chunk_type" && !rows[0].editable,
				"CstIntrospection::Inspect's leading row is a read-only `chunk_type` identity row" );
		}

		// Path B: the GUI-facing SetSelection + SetProperty(Category::Painter)
		// route (Category::Painter's SetProperty case).
		Check( ctrl.SetSelection( Category::Painter, String( "pnt_albedo" ) ), "SetSelection(Painter, pnt_albedo) succeeds" );
		Check( ctrl.SetProperty( String( "color" ), String( "0.75 0.1 0.1" ) ), "SetProperty(color) on the selected painter succeeds" );

		{
			const std::vector<CameraProperty> rows =
				CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_albedo" ), "painter", "Painter chunk keyword" );
			bool found = false;
			for( const CameraProperty& row : rows )
			{
				if( std::string( row.name.c_str() ) == "color" )
				{
					found = true;
					Check( std::string( row.value.c_str() ) == "0.75 0.1 0.1",
						"the GUI-facing SetProperty path lands the SAME edit (got `" + std::string( row.value.c_str() ) + "`)" );
				}
			}
			Check( found, "color row still present after the second edit" );
		}

		// Also exercise the panel snapshot path (RefreshProperties ->
		// PropertyCountFor/PropertyNameFor), which buildRowsFor's
		// Category::Painter case populates from the same CST source.
		ctrl.RefreshProperties();
		const unsigned int propCount = ctrl.PropertyCountFor( Category::Painter );
		Check( propCount > 0, "PropertyCountFor(Painter) is non-zero after RefreshProperties" );
		bool sawColorProp = false;
		for( unsigned int i = 0; i < propCount; ++i )
		{
			if( std::string( ctrl.PropertyNameFor( Category::Painter, i ).c_str() ) == "color" )
			{
				sawColorProp = true;
				Check( std::string( ctrl.PropertyValueFor( Category::Painter, i ).c_str() ) == "0.75 0.1 0.1",
					"PropertyValueFor(Painter, color) matches the last edit" );
			}
		}
		Check( sawColorProp, "RefreshProperties' panel snapshot includes the `color` row" );

		pJob->release();
		std::remove( tmp.c_str() );
	}
	//------------------------------------------------------------------
	// T5: derived sub-chunk name collision -> whole-name-set dedup.
	//     An orphan `<base>_geo` geometry (left after removing a prior
	//     object) must NOT make a fresh "Add Sphere" fail mid-sequence
	//     with a name the user never chose; the selector bumps the whole
	//     instance-name set so the derived geometry name is free too.
	//------------------------------------------------------------------
	void TestDerivedNameCollisionDedup()
	{
		std::printf( "T5: derived sub-chunk name collision dedup...\n" );
		const std::string tmp = TempPath( "entitytemplates_t5.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "T5 fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );

		// Locate the multi-chunk "Sphere" object template by label so the
		// test survives template reordering.
		unsigned int sphereIdx = 0; bool haveSphere = false;
		const unsigned int nObj = ctrl.EntityTemplateCount( Category::Object );
		for( unsigned int i = 0; i < nObj; ++i )
		{
			if( std::string( ctrl.EntityTemplateLabel( Category::Object, i ).c_str() ) == "Sphere" )
			{ sphereIdx = i; haveSphere = true; break; }
		}
		Check( haveSphere, "found the `Sphere` object template" );
		if( !haveSphere ) { pJob->release(); std::remove( tmp.c_str() ); return; }

		// First sphere: creates object `sphere` + geometry `sphere_geo`.
		String n1;
		const SceneEditController::AgentCommitResult r1 =
			ctrl.InstantiateEntityTemplate( Category::Object, sphereIdx, &n1 );
		Check( r1.applied, "first Add Sphere applied (" + std::string( r1.message.c_str() ) + ")" );
		Check( std::string( n1.c_str() ) == "sphere", "first sphere took the base name `sphere` (got `" + std::string( n1.c_str() ) + "`)" );

		// Remove ONLY the object; its geometry `sphere_geo` is left
		// orphaned (unreferenced but still deriving) -- the exact leftover
		// that used to break the next Add.
		const SceneEditController::AgentCommitResult rr =
			ctrl.RemoveEntity( Category::Object, String( "sphere" ) );
		Check( rr.applied, "removing object `sphere` succeeds, leaving `sphere_geo` orphaned (" + std::string( rr.message.c_str() ) + ")" );

		// Second sphere: top-level `sphere` is free again, but `sphere_geo`
		// is taken -> the selector must bump the WHOLE set past `sphere`.
		String n2;
		const SceneEditController::AgentCommitResult r2 =
			ctrl.InstantiateEntityTemplate( Category::Object, sphereIdx, &n2 );
		Check( r2.applied, "second Add Sphere applied despite the orphan `sphere_geo` (" + std::string( r2.message.c_str() ) + ")" );
		Check( std::string( n2.c_str() ) != "sphere", "second sphere avoided the colliding name set (got `" + std::string( n2.c_str() ) + "`)" );
		Check( NameInCategory( ctrl, Category::Object, std::string( n2.c_str() ) ), "second sphere appears in CategoryEntityName(Object)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// T6: a DUPLICATED non-repeatable param -- the panel must agree with
	//     the renderer about which occurrence is live, and must not offer
	//     an edit that would rewrite the dead one.
	//
	//     Nothing in the stack refuses `color 1 0 0` followed by
	//     `color 0 0 1`: ParseStateBag::SetSingle is an unconditional
	//     overwrite, so the scene derives from the LAST occurrence.  The
	//     panel used to read the FIRST (CstIntrospection's own
	//     ReadFirstParamValue), so it displayed a value the renderer had
	//     never used -- and because its edit route addresses occurrence 0
	//     too, editing the displayed row rewrote the invisible line and
	//     the panel appeared not to change.  Both halves are asserted
	//     here; they only agree if both were fixed.
	//------------------------------------------------------------------
	const char* const kDupParamScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 24\nheight 24\n}\n\n"
		"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		// The duplicated param under test: `color` is NOT repeatable.
		"uniformcolor_painter\n{\nname pnt_dup\ncolor 1 0 0\ncolor 0 0 1\n}\n\n"
		// Control: same chunk type, single occurrence -- must stay editable.
		"uniformcolor_painter\n{\nname pnt_clean\ncolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\nname mat_dup\nreflectance pnt_dup\n}\n\n"
		"sphere_geometry\n{\nname geo_first\nradius 0.25\n}\n\n"
		"sphere_geometry\n{\nname geo_last\nradius 0.9\n}\n\n"
		// The reported repro shape, on the binding side.
		"standard_object\n{\nname obj_dup\ngeometry geo_first\ngeometry geo_last\nmaterial mat_dup\n}\n";

	// Copy the row named `which` into `out`; false when the row is absent.
	bool FindRow( const std::vector<CameraProperty>& rows, const char* which, CameraProperty& out )
	{
		for( const CameraProperty& r : rows )
			if( std::string( r.name.c_str() ) == which ) { out = r; return true; }
		return false;
	}

	void TestDuplicateNonRepeatableParam()
	{
		std::printf( "T6: duplicated non-repeatable param -- panel agrees with the derive, edit refused...\n" );
		const std::string tmp = TempPath( "entitytemplates_t6.RISEscene" );
		Job* pJob = LoadScene( kDupParamScene, tmp );
		Check( pJob != nullptr, "T6 fixture loads (a duplicated non-repeatable param is ACCEPTED, not refused)" );
		if( !pJob ) return;

		// (a) GROUND TRUTH, read from the live scene rather than from any
		//     introspection code: the object bound the LAST `geometry`.
		{
			IScenePriv* scene = pJob->GetScene();
			Check( scene != nullptr, "T6 scene present" );
			const IObject* obj = scene && scene->GetObjects()
				? const_cast<IObjectManager*>( scene->GetObjects() )->GetItem( "obj_dup" ) : nullptr;
			Check( obj != nullptr, "obj_dup derived" );
			const IGeometryManager* geos = pJob->GetGeometries();
			const IGeometry* wantLast  = geos ? const_cast<IGeometryManager*>( geos )->GetItem( "geo_last" )  : nullptr;
			const IGeometry* wantFirst = geos ? const_cast<IGeometryManager*>( geos )->GetItem( "geo_first" ) : nullptr;
			Check( obj && wantLast && obj->GetGeometry() == wantLast,
				"the LIVE object binds the LAST `geometry` occurrence (geo_last)" );
			Check( obj && wantFirst && obj->GetGeometry() != wantFirst,
				"the first `geometry` occurrence is dead text, not the binding" );
		}

		// (b) THE READ HALF: the panel row shows the occurrence the scene
		//     derived from -- the LAST -- not the first.
		std::vector<CameraProperty> dupRows =
			CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_dup" ), "painter", "Painter chunk keyword" );
		CameraProperty dupColor;
		Check( FindRow( dupRows, "color", dupColor ), "a `color` row is surfaced for the duplicated painter" );
		Check( std::string( dupColor.value.c_str() ) == "0 0 1",
			"the `color` row shows the LAST occurrence, matching the derive (got `"
				+ std::string( dupColor.value.c_str() ) + "`, want `0 0 1`)" );

		// (c) THE WRITE HALF: the row is not offered as editable, because
		//     the occ=0 edit route underneath cannot address the occurrence
		//     the row displays.
		Check( !dupColor.editable, "the duplicated `color` row is READ-ONLY (an occ=0 edit could not reach the live occurrence)" );
		Check( std::string( dupColor.description.c_str() ).find( "READ-ONLY" ) != std::string::npos,
			"the read-only row explains itself (description names the duplication)" );

		// (d) ...and the refusal is enforced at the mutation boundary too,
		//     not merely hidden in the panel: the write is rejected and the
		//     live value is untouched.
		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.SetSelection( Category::Painter, String( "pnt_dup" ) ), "SetSelection(Painter, pnt_dup) succeeds" );
		Check( !ctrl.SetProperty( String( "color" ), String( "0 1 0" ) ),
			"SetProperty on the duplicated param is REFUSED (not a silent no-op reported as success)" );
		{
			const std::vector<CameraProperty> after =
				CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_dup" ), "painter", "Painter chunk keyword" );
			CameraProperty row;
			Check( FindRow( after, "color", row ) && std::string( row.value.c_str() ) == "0 0 1",
				"the refused edit left the value unchanged" );
		}
		Check( pJob->ApplyCstParamEdit( "obj_dup", "standard_object", "geometry", 0, "geo_first" ) == 0,
			"the Job-level edit path refuses the duplicated `geometry` too (every route, not just the panel)" );

		// (d2) The insert gate deliberately does NOT refuse this shape -- see
		//      Job::ApplyCstInsertChunk's comment and SceneGraphParentTest V/6b,
		//      which requires a duplicated `geometry` to insert so the
		//      container-vs-leaf gate can be proven last-wins in the ACCEPTING
		//      direction.  Pinned here so a future "refuse it at the door"
		//      attempt fails in BOTH files rather than silently making that
		//      sibling coverage unreachable.
		{
			char kw[64] = {0}, nm[64] = {0}, diag[256] = {0};
			int at = -1;
			const int rc = pJob->ApplyCstInsertChunk(
				"uniformcolor_painter\n{\nname pnt_new_dup\ncolor 1 1 0\ncolor 0 1 1\n}\n",
				kw, sizeof( kw ), nm, sizeof( nm ), diag, sizeof( diag ), &at );
			Check( rc > 0, "a chunk with a duplicated non-repeatable param still INSERTS (the gate is on the EDIT, not the insert)" );
			const std::vector<CameraProperty> newRows =
				CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_new_dup" ), "painter", "Painter chunk keyword" );
			CameraProperty newColor;
			Check( FindRow( newRows, "color", newColor ) && std::string( newColor.value.c_str() ) == "0 1 1",
				"...and the panel reads its LAST occurrence immediately, without an edit first" );
			Check( !newColor.editable, "...and surfaces it read-only, so the defect is visible where it bites" );
		}

		// (e) CONTROL: an identical chunk WITHOUT the duplicate is
		//     unaffected -- read, editability, and the edit itself.
		std::vector<CameraProperty> cleanRows =
			CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_clean" ), "painter", "Painter chunk keyword" );
		CameraProperty cleanColor;
		Check( FindRow( cleanRows, "color", cleanColor ), "a `color` row is surfaced for the clean painter" );
		Check( std::string( cleanColor.value.c_str() ) == "0.5 0.5 0.5", "the clean painter reads its single occurrence" );
		Check( cleanColor.editable, "the clean `color` row stays EDITABLE (the refusal is scoped to the duplicate)" );
		Check( ctrl.SetSelection( Category::Painter, String( "pnt_clean" ) ), "SetSelection(Painter, pnt_clean) succeeds" );
		Check( ctrl.SetProperty( String( "color" ), String( "0.25 0.25 0.25" ) ), "SetProperty on the clean painter still applies" );
		{
			const std::vector<CameraProperty> after =
				CstIntrospection::Inspect( pJob->GetCstDocument(), *pJob, String( "pnt_clean" ), "painter", "Painter chunk keyword" );
			CameraProperty row;
			Check( FindRow( after, "color", row ) && std::string( row.value.c_str() ) == "0.25 0.25 0.25",
				"the clean painter's edit round-trips through the panel read" );
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}
	//==================================================================
	// S18 -- node-graph canvas chunk creation (SceneEditController::
	// CreateChunkNode).  See docs/gui/NODE_GRAPH_CANVAS.md sect. 6 S18.
	//
	// WHY THIS FILE.  CreateChunkNode is a sibling of
	// InstantiateEntityTemplate / DuplicateEntity / RemoveEntity: the same
	// controller layer, the same UniqueEntityName-family dedup, the same
	// AgentCommitResult contract, and it composes the SAME
	// ApplyAgentInsertChunk commit.  This file's harness already is a
	// SceneEditController over a real Job with an inline v7 scene and no
	// render pass, which is exactly what these tests need.  The two files
	// the brief offered are a poorer fit: AgentChunkCrudTest exercises the
	// JOB PRIMITIVE plus the JSON-RPC dispatcher (a layer CreateChunkNode
	// deliberately does not add to -- it is not an agent verb), and
	// ReferenceGraphTest is a pure-function test over parsed Documents
	// with no controller at all.  The graph-visibility assertion below
	// reaches into SceneReferenceGraph directly, which is all that part
	// needs.
	//==================================================================

	using NodeArg = SceneEditController::ChunkNodeArg;

	std::vector<NodeArg> Args( std::initializer_list<std::pair<const char*, const char*>> kv )
	{
		std::vector<NodeArg> v;
		for( const auto& p : kv )
		{
			NodeArg a;
			a.param = String( p.first );
			a.value = String( p.second );
			v.push_back( a );
		}
		return v;
	}


	// True iff `doc` carries a top-level chunk with keyword `kw` named
	// `name` -- read through the SAME S11 scan the canvas seeds its nodes
	// from, so "the node appears in the graph snapshot" is asserted
	// against the real consumer, not a bespoke walk.
	bool GraphHasNode( const RISE::Cst::Document& doc, const char* kw, const std::string& name )
	{
		const std::vector<SceneReferenceGraph::DocumentChunk> chunks = SceneReferenceGraph::AllChunks( doc );
		for( const SceneReferenceGraph::DocumentChunk& c : chunks )
			if( std::string( c.keyword.c_str() ) == kw && std::string( c.name.c_str() ) == name ) return true;
		return false;
	}

	//------------------------------------------------------------------
	// S18a: the representative keyword classes each create, derive, and
	//       show up as a live entity AND as a graph node.
	//------------------------------------------------------------------
	void TestCreateChunkNodeClasses()
	{
		std::printf( "S18a: representative painter/material keyword classes create...\n" );
		const std::string tmp = TempPath( "s18_classes.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18a fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		// (1) A no-required-ref procedural painter.
		{
			String out;
			const auto r = ctrl.CreateChunkNode( String( "perlin3d_painter" ), String( "noise" ), {}, &out );
			Check( r.applied, std::string( "perlin3d_painter creates (" ) + r.message.c_str() + ")" );
			Check( std::string( out.c_str() ) == "noise", "...under the requested base name" );
			Check( NameInCategory( ctrl, Category::Painter, "noise" ), "...and enumerates as a live Painter" );
			Check( GraphHasNode( *pJob->GetCstDocument(), "perlin3d_painter", "noise" ),
				"...and appears in the S11 graph snapshot" );
		}

		// (2) A REQUIRED-REFERENCE painter: the contract is discoverable
		//     BEFORE the call, and the call succeeds once it is met.
		{
			const auto needs = ctrl.ChunkNodeRequirements( String( "ramp_painter" ) );
			Check( needs.size() == 1 && std::string( needs[0].param.c_str() ) == "input",
				"ramp_painter advertises exactly one required arg, `input`" );
			Check( !needs.empty() && needs[0].isReference, "...and reports it as a REFERENCE slot" );

			String out;
			const auto r = ctrl.CreateChunkNode( String( "ramp_painter" ), String( "terrain_ramp" ),
			                                     Args( { { "input", "noise" } } ), &out );
			Check( r.applied, std::string( "ramp_painter creates with `input` supplied (" ) + r.message.c_str() + ")" );
			Check( NameInCategory( ctrl, Category::Painter, "terrain_ramp" ), "...and enumerates as a live Painter" );

			// The seeded two `stop` lines are what make it derivable at
			// all -- prove the wire actually landed in the graph.
			const RISE::Cst::Document& doc = *pJob->GetCstDocument();
			const std::vector<SceneReferenceGraph::DocumentChunk> pre = SceneReferenceGraph::AllChunks( doc );
			const std::vector<ReferenceEdge> edges = SceneReferenceGraph::Edges( doc, &pre );
			bool wired = false;
			for( const ReferenceEdge& e : edges )
				if( std::string( e.referrerName.c_str() ) == "terrain_ramp"
				 && std::string( e.targetName.c_str() ) == "noise" ) wired = true;
			Check( wired, "...and its `input` reference is a real edge to `noise` in the graph" );
		}

		// (3) Materials -- the simplest and a heavily-parameterised one.
		{
			String out;
			Check( ctrl.CreateChunkNode( String( "lambertian_material" ), String( "diffuse" ), {}, &out ).applied,
				"lambertian_material creates with no args" );
			Check( NameInCategory( ctrl, Category::Material, "diffuse" ), "...and enumerates as a live Material" );
			Check( ctrl.CreateChunkNode( String( "ggx_material" ), String( "metal" ), {}, &out ).applied,
				"ggx_material creates with no args" );
			Check( NameInCategory( ctrl, Category::Material, "metal" ), "...and enumerates as a live Material" );
		}

		// (4) scalar_painter -- the FORM case: thirteen mutually-exclusive
		//     forms, none of them descriptor-`required`, so only the seed
		//     table makes a bare create derivable.  Assert the form landed.
		{
			String out;
			Check( ctrl.CreateChunkNode( String( "scalar_painter" ), String( "rough" ), {}, &out ).applied,
				"scalar_painter creates with no args (seeded into the `value` form)" );
			const std::string doc = DocText( pJob );
			Check( doc.find( "name rough\nvalue 0.5\n" ) != std::string::npos,
				"...and its body carries the seeded `value 0.5` form" );
			// It must resolve in the SCALAR manager, not just the colour
			// one -- the whole point of the form.
			IScalarPainterManager* spm = pJob->GetScalarPainters();
			Check( spm && spm->GetItem( "rough" ) != nullptr, "...and registers in the IScalarPainter pipe" );
		}

		// (5) A caller ARG overrides the seed rather than duplicating it.
		{
			String out;
			Check( ctrl.CreateChunkNode( String( "scalar_painter" ), String( "rough_hi" ),
			                             Args( { { "value", "0.9" } } ), &out ).applied,
				"scalar_painter accepts an explicit `value` arg" );
			const std::string doc = DocText( pJob );
			Check( doc.find( "name rough_hi\nvalue 0.9\n}" ) != std::string::npos,
				"...and the caller's value REPLACES the seed (no duplicate `value` line)" );
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// S18b: name collision -> suffixed; exhaustion -> refusal.
	//------------------------------------------------------------------
	void TestCreateChunkNodeNaming()
	{
		std::printf( "S18b: name dedup, cross-kind collision, and exhaustion...\n" );
		const std::string tmp = TempPath( "s18_naming.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18b fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		String a, b, c;
		Check( ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "tint" ), {}, &a ).applied, "first `tint` creates" );
		Check( std::string( a.c_str() ) == "tint", "...named `tint`" );
		Check( ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "tint" ), {}, &b ).applied, "second `tint` creates" );
		Check( std::string( b.c_str() ) == "tint_2", "...suffixed to `tint_2`" );
		Check( ctrl.CreateChunkNode( String( "checker_painter" ), String( "tint" ), {}, &c ).applied, "a DIFFERENT keyword also asks for `tint`" );
		Check( std::string( c.c_str() ) == "tint_3",
			"...and is deduped too (the probe is doc-wide, so two same-named Painter-category chunks can never collide)" );

		// An empty base falls back to the keyword itself.
		{
			String d;
			Check( ctrl.CreateChunkNode( String( "perlin3d_painter" ), String(), {}, &d ).applied, "an empty base name still creates" );
			Check( std::string( d.c_str() ) == "perlin3d_painter", "...falling back to the keyword as the base" );
		}

		// round-1 P1: a whitespace-padded base is canonicalized through the
		// SAME choke point CloneActiveCamera's name pick uses
		// (CanonicalCameraName) BEFORE the dedup pick -- the reviewer's
		// probe scenario.  Space is not a safe CST identifier char, so each
		// one becomes `_`; the entity must exist under exactly that
		// canonical name, and a second create with the SAME padded base
		// (which canonicalizes to the SAME string) must dedup against it,
		// not silently collide or produce two differently-shaped names.
		{
			String e, f;
			const auto rE = ctrl.CreateChunkNode( String( "checker_painter" ), String( " tint pad " ), {}, &e );
			Check( rE.applied, "a whitespace-padded base creates" );
			Check( std::string( e.c_str() ) == "_tint_pad_",
				"...outName is the canonicalized base (leading/trailing/interior space -> `_`)" );
			Check( GraphHasNode( *pJob->GetCstDocument(), "checker_painter", std::string( e.c_str() ) ),
				"...and the entity exists in the graph under the canonical name" );
			String f2;
			const auto rF = ctrl.CreateChunkNode( String( "checker_painter" ), String( " tint pad " ), {}, &f2 );
			Check( rF.applied, "a second create with the SAME padded base creates too" );
			Check( std::string( f2.c_str() ) == "_tint_pad__2",
				"...and dedups against the CANONICAL form (not two distinct raw-padded collisions)" );
		}

		// round-1 P3: a 1-char base is used as-is (only a genuinely EMPTY
		// base falls back to the keyword) -- the old `< 2` check refused a
		// perfectly usable single-char base the header never documented
		// refusing.
		{
			String g;
			Check( ctrl.CreateChunkNode( String( "perlin2d_painter" ), String( "p" ), {}, &g ).applied,
				"a 1-char base creates" );
			Check( std::string( g.c_str() ) == "p", "...and is used AS-IS, not folded back to the keyword" );
		}

		// round-1 P3: long-name suffix discipline mirrors UniqueCameraName's
		// reserve-suffix-bytes truncation -- a base near the 255-byte C ABI
		// payload cap must still dedup correctly (the suffix must not be
		// silently erased by a truncation that runs AFTER formatting).
		{
			const std::string longBase( 300, 'q' );   // exceeds the 255-byte payload cap
			String h, i;
			const auto rH = ctrl.CreateChunkNode( String( "perlin2d_painter" ), String( longBase.c_str() ), {}, &h );
			Check( rH.applied, "a base past the 255-byte payload cap still creates" );
			Check( std::string( h.c_str() ).size() <= 255, "...outName is truncated to the payload cap" );
			Check( std::string( h.c_str() ) == longBase.substr( 0, 255 ), "...truncated to exactly the first 255 bytes" );
			const auto rI = ctrl.CreateChunkNode( String( "perlin2d_painter" ), String( longBase.c_str() ), {}, &i );
			Check( rI.applied, "a SECOND create with the same over-long base also creates" );
			Check( std::string( i.c_str() ) != std::string( h.c_str() ),
				"...and dedups to a DIFFERENT name (the collision, not a silently-erased suffix)" );
			Check( std::string( i.c_str() ).size() <= 255, "...the deduped name also respects the payload cap" );
			Check( std::string( i.c_str() ).substr( std::string( i.c_str() ).size() - 2 ) == "_2",
				"...and the `_2` suffix survived truncation intact (reserved BEFORE truncating the base)" );
		}

		// EXHAUSTION: occupy `full`, `full_2` .. `full_999`, then prove the
		// next create REFUSES without mutating (rather than the
		// InstantiateEntityTemplate timestamp fallback, which is unchecked).
		{
			// Build the exhausted namespace cheaply: one insert per name
			// through the same verb would be 999 full re-derives, so splice
			// the names in as one document text instead.
			std::string text = DocText( pJob );
			text += "\n";
			for( int i = 0; i < 1000; ++i )
			{
				char nm[64];
				if( i == 0 ) std::snprintf( nm, sizeof( nm ), "full" );
				else         std::snprintf( nm, sizeof( nm ), "full_%d", i + 1 );
				text += "uniformcolor_painter\n{\nname ";
				text += nm;
				text += "\ncolor 0.5 0.5 0.5\n}\n";
			}
			char diag[512] = { 0 };
			const int rc = pJob->ApplyCstReplaceDocumentText(
				text.c_str(), /*restoreActiveRasterizer*/ true, diag, sizeof( diag ), "s18-exhaustion-fixture" );
			Check( rc == 2 || rc == 3, std::string( "exhaustion fixture installs (rc=" ) + std::to_string( rc ) + ", " + diag + ")" );

			const std::string before = DocText( pJob );
			String out;
			const auto r = ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "full" ), {}, &out );
			Check( !r.applied, "a create whose whole `_2`..`_999` suffix range is taken is REFUSED" );
			Check( std::string( r.status.c_str() ) == "rejected", "...with status=rejected" );
			Check( std::string( r.message.c_str() ).find( "could not find a free name" ) != std::string::npos,
				std::string( "...naming the exhaustion honestly (" ) + r.message.c_str() + ")" );
			Check( std::string( out.c_str() ).empty(), "...and reports no name" );
			Check( DocText( pJob ) == before, "...leaving the Document BYTE-IDENTICAL" );
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// S18c: every refusal path leaves the Document byte-identical.
	//       This is the slice's headline contract -- red-proved below by
	//       comparing the FULL serialized document, not a chunk count.
	//------------------------------------------------------------------
	void TestCreateChunkNodeRefusalsByteIdentical()
	{
		std::printf( "S18c: every refusal is byte-identical and honest...\n" );
		const std::string tmp = TempPath( "s18_refuse.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18c fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		struct Case { const char* what; const char* kw; const char* base; std::vector<NodeArg> args; const char* expectFragment; };
		const std::vector<Case> cases = {
			{ "unknown keyword",              "not_a_painter",      "x", {},                                        "unknown chunk keyword" },
			{ "out-of-scope keyword (light)", "omni_light",         "x", {},                                        "not a painter or material" },
			{ "out-of-scope keyword (geom)",  "sphere_geometry",    "x", {},                                        "not a painter or material" },
			{ "missing required reference",   "ramp_painter",       "x", {},                                        "requires `input`" },
			{ "undeclared parameter arg",     "lambertian_material","x", Args( { { "reflectanc", "pnt_albedo" } } ), "declares no parameter named `reflectanc`" },
			// round-1 P3: an empty arg value is refused DIRECTLY, naming the
			// offending param, rather than silently composing a value-less
			// param line the parser would reject two layers down.
			{ "empty arg value",              "uniformcolor_painter","x", Args( { { "color", "" } } ),               "the value for `color` is empty" },
			{ "caller-supplied `name`",       "lambertian_material","x", Args( { { "name", "hijack" } } ),           "`name` is chosen by this verb" },
			{ "multi-line value (brace)",     "lambertian_material","x", Args( { { "reflectance", "pnt_albedo\n}\nomni_light\n{\nname evil" } } ), "single line" },
			// The SHARP form of the injection: a value carrying an extra
			// NEWLINE but no brace still parses to exactly ONE chunk, so
			// ApplyCstInsertChunk's own multi-chunk guard does NOT catch
			// it -- without this verb's single-line check the smuggled
			// `variant` line would APPLY and mutate the head.  This case
			// is the byte-identity red-prove pin for the guard.
			{ "smuggled extra param line",    "lambertian_material","x", Args( { { "reflectance", "pnt_albedo\nvariant smuggled" } } ), "single line" },
			// round-1: brace-in-value OVER-REJECTION, pinned honestly.
			// `ValueIsSingleLine` bans `{`/`}` in EVERY arg value
			// unconditionally -- it has no notion of quoting, so a value a
			// real CST author could write safely inside quotes (a literal
			// string payload that happens to contain `{`/`}`, e.g. a label
			// "a{b}") is refused here even though it could never smuggle a
			// second chunk in (there is no quoting-aware escape to exploit).
			// This is a DELIBERATE over-approximation, not a bug: the guard
			// exists to make the whole class of brace-based injection
			// (the two cases immediately above) impossible to get wrong,
			// and a value that legitimately needs a brace has a workaround
			// -- create the node with a placeholder value, then set the
			// real value through the param-edit path (ApplyAgentParamEdit),
			// which edits ONE already-declared param in place rather than
			// splicing caller text into a freshly composed chunk body.  Do
			// NOT weaken this guard to special-case quoting.
			{ "brace-in-value (over-rejection, by design)", "scalar_painter", "x", Args( { { "expression", "a{b}" } } ), "single line" },
			{ "non-deriving preset",          "ramp_painter",       "x", Args( { { "input", "no_such_painter" } } ), "would not derive" },
		};

		for( const Case& c : cases )
		{
			const std::string before = DocText( pJob );
			const auto verBefore = pJob->GetCstHeadVersion();
			String out;
			const auto r = ctrl.CreateChunkNode( String( c.kw ), String( c.base ), c.args, &out );
			Check( !r.applied, std::string( "REFUSED: " ) + c.what );
			Check( std::string( r.status.c_str() ) == "rejected", std::string( "...status=rejected: " ) + c.what );
			Check( std::string( r.message.c_str() ).find( c.expectFragment ) != std::string::npos,
				std::string( "...diagnostic names the cause (" ) + r.message.c_str() + ")" );
			Check( std::string( out.c_str() ).empty(), std::string( "...no name reported: " ) + c.what );
			Check( DocText( pJob ) == before, std::string( "...Document BYTE-IDENTICAL: " ) + c.what );
			Check( pJob->GetCstHeadVersion() == verBefore, std::string( "...head version unchanged: " ) + c.what );
		}

		// The multi-line-value case in particular must not have smuggled a
		// second chunk in even in a form the byte compare could miss.
		Check( DocText( pJob ).find( "name evil" ) == std::string::npos,
			"the brace-injection value never reached the Document" );
		Check( DocText( pJob ).find( "smuggled" ) == std::string::npos,
			"the newline-only injection never reached the Document either" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// S18d: EditHistory citizenship -- undo removes the created node and
	//       restores the Document BYTE-IDENTICALLY; redo re-creates it.
	//------------------------------------------------------------------
	void TestCreateChunkNodeUndoRedo()
	{
		std::printf( "S18d: undo/redo of a created node...\n" );
		const std::string tmp = TempPath( "s18_undo.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18d fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		const std::string before = DocText( pJob );
		String out;
		Check( ctrl.CreateChunkNode( String( "orennayar_material" ), String( "rough_diffuse" ), {}, &out ).applied,
			"a node is created" );
		const std::string after = DocText( pJob );
		Check( after != before, "...and the Document changed" );
		Check( NameInCategory( ctrl, Category::Material, "rough_diffuse" ), "...and the entity is live" );

		ctrl.Undo();
		Check( DocText( pJob ) == before, "UNDO restores the Document BYTE-IDENTICALLY" );
		Check( !NameInCategory( ctrl, Category::Material, "rough_diffuse" ), "...and the entity is gone from the live scene" );

		ctrl.Redo();
		Check( DocText( pJob ) == after, "REDO reinstates the byte-exact post-create Document" );
		Check( NameInCategory( ctrl, Category::Material, "rough_diffuse" ), "...and the entity is live again" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// S18e: mid-transaction refusal, dirty marking, epoch bump, and the
	//       agent-surface interplay (create here, then propose_patch on
	//       the result; and the head-version conflict semantics).
	//------------------------------------------------------------------
	void TestCreateChunkNodeControllerDiscipline()
	{
		std::printf( "S18e: transaction refusal / dirty / epoch / agent interplay...\n" );
		const std::string tmp = TempPath( "s18_discipline.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18e fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		// (a) DIRTY + EPOCH, on the freshly-loaded (clean) fixture.
		{
			Check( !ctrl.HasUnsavedChanges(), "the freshly-loaded fixture starts clean" );
			const unsigned int epochBefore = ctrl.SceneEpoch();
			String out;
			Check( ctrl.CreateChunkNode( String( "checker_painter" ), String( "checks" ), {}, &out ).applied, "a node is created" );
			Check( ctrl.HasUnsavedChanges(), "...which marks the scene DIRTY (save-safety)" );
			Check( ctrl.SceneEpoch() != epochBefore, "...and bumps the scene epoch the canvas re-enumerates on" );
		}

		// (b) MID-TRANSACTION: refused, retriable, non-mutating.
		{
			const std::string before = DocText( pJob );
			Check( ctrl.BeginTransaction(), "an editor transaction opens" );
			String out;
			const auto r = ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "mid_txn" ), {}, &out );
			Check( !r.applied, "a create during an open editor transaction is REFUSED" );
			Check( r.retriable, "...and is marked RETRIABLE (the gesture will end)" );
			Check( DocText( pJob ) == before, "...leaving the Document BYTE-IDENTICAL" );
			ctrl.EndTransaction();
			Check( ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "mid_txn" ), {}, &out ).applied,
				"...and the IDENTICAL create succeeds once the transaction closes (the red-prove that the gate is what rejected it)" );
		}

		// (c) AGENT INTERPLAY: a node created HERE is an ordinary chunk to
		//     the agent surface -- propose_patch retargets it in place.
		{
			String out;
			Check( ctrl.CreateChunkNode( String( "lambertian_material" ), String( "agent_target" ), {}, &out ).applied,
				"a material node is created" );
			const auto pr = ctrl.ApplyAgentParamEdit( String( "agent_target" ), String( "material" ),
			                                          String( "reflectance" ), String( "pnt_albedo" ), nullptr );
			Check( pr.applied, std::string( "...and an agent param edit retargets its `reflectance` (" ) + pr.message.c_str() + ")" );
			Check( DocText( pJob ).find( "reflectance pnt_albedo" ) != std::string::npos,
				"...with the retarget visible in the Document" );
		}

		// (d) HEAD-VERSION semantics: a create BUMPS the head, so a base
		//     version captured before it is stale for a later agent commit.
		{
			const auto stale = pJob->GetCstHeadVersion();
			String out;
			Check( ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "bumper" ), {}, &out ).applied, "a node is created" );
			Check( !( pJob->GetCstHeadVersion() == stale ), "...bumping the head version" );
			const std::string before = DocText( pJob );
			const auto conflicted = ctrl.ApplyAgentInsertChunk(
				String( "uniformcolor_painter\n{\nname stale_insert\ncolor 1 0 0\n}\n" ), &stale );
			Check( conflicted.conflict, "...so an agent commit carrying the pre-create base CONFLICTS" );
			Check( DocText( pJob ) == before, "...without mutating" );
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}

	void TestVoronoiNodeDefaults()
	{
		for( const char* keyword : { "voronoi2d_painter", "voronoi3d_painter" } ) {
			bool needsBorder = false;
			for( const auto& requirement : EntityTemplates::NodeRequirements( keyword ) )
				if( requirement.param == "border" ) needsBorder = true;
			Check( !needsBorder, std::string("Voronoi node defaults: ") + keyword + " does not require a border painter" );
			std::string chunk, diagnostic;
			const bool built = EntityTemplates::BuildNodeChunkText( keyword, "voronoi_default", {}, chunk, diagnostic );
			Check( built, std::string("Voronoi node defaults: ") + keyword + " builds with zero caller arguments (" + diagnostic + ")" );
			if( !built ) continue;
			const std::string scene = std::string(kBaseScene) + "\n" + chunk;
			const std::string path = TempPath( (std::string(keyword) + "_defaults.RISEscene").c_str() );
			Job* job = LoadScene( scene.c_str(), path );
			Check( job != nullptr, std::string("Voronoi node defaults: ") + keyword + " derives with its default none border" );
			if( job ) {
				{
					SceneEditController controller( *job, nullptr );
					Check( NameInCategory( controller, Category::Painter, "voronoi_default" ),
						std::string("Voronoi node defaults: ") + keyword + " registers the derived painter" );
				}
				job->release();
			}
			std::remove( path.c_str() );
		}
	}

	// round-2: a required Reference is not always Painter-typed.
	// `ChunkNodeRequirements` must advertise the descriptor's OWN
	// `referenceCategories` for a required reference slot (not just
	// `isReference`), and a Material-typed one -- `coated_material.base`,
	// `fabric_material.base` -- must actually create with a Material
	// stand-in.  Guards both halves of the fix: the requirement's
	// advertised category, and the create actually succeeding and wiring
	// the base in.
	void TestCreateChunkNodeMaterialReferenceStandIn()
	{
		std::printf( "S18g: a Material-typed required reference advertises {Material} and creates with a Material stand-in...\n" );
		const std::string tmp = TempPath( "s18_material_standin.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18g fixture loads" );
		if( !pJob ) return;
		SceneEditController ctrl( *pJob, nullptr );

		struct Case { const char* keyword; const char* param; };
		const Case cases[] = {
			{ "coated_material", "base" },
			{ "fabric_material", "base" },
		};

		for( const Case& c : cases )
		{
			// (a) The requirement is advertised as a reference RESTRICTED
			//     to {Material}, not {Painter} and not unrestricted -- the
			//     caller-facing contract this fix threads through
			//     SceneEditController::ChunkNodeRequirement.
			bool found = false, isRef = false, hasMaterial = false, hasPainter = false;
			for( const auto& req : ctrl.ChunkNodeRequirements( String( c.keyword ) ) )
			{
				if( std::string( req.param.c_str() ) != c.param ) continue;
				found = true;
				isRef = req.isReference;
				for( ChunkCategory cat : req.referenceCategories )
				{
					if( cat == ChunkCategory::Material ) hasMaterial = true;
					if( cat == ChunkCategory::Painter )  hasPainter = true;
				}
			}
			Check( found, std::string( "`" ) + c.keyword + "` advertises `" + c.param + "` as a requirement" );
			Check( isRef, std::string( "...as a reference (" ) + c.keyword + ")" );
			Check( hasMaterial, std::string( "...restricted to {Material} (" ) + c.keyword + ")" );
			Check( !hasPainter, std::string( "...and NOT {Painter} (" ) + c.keyword + ")" );

			// (b) Creating it with the fixture's Material stand-in
			//     (`mat_diffuse`, from kBaseScene) succeeds and wires the
			//     base in -- the red-prove for this test is restoring the
			//     old Painter-only stand-in (`pnt_albedo`), which must
			//     make this create FAIL instead.
			String out;
			std::vector<NodeArg> args;
			NodeArg a; a.param = String( c.param ); a.value = String( "mat_diffuse" );
			args.push_back( a );
			const auto r = ctrl.CreateChunkNode( String( c.keyword ), String( c.keyword ), args, &out );
			Check( r.applied, std::string( "`" ) + c.keyword + "` creates with a Material stand-in for `" + c.param + "` (" + r.message.c_str() + ")" );
			if( r.applied )
			{
				Check( DocText( pJob ).find( std::string( c.param ) + " mat_diffuse" ) != std::string::npos,
					std::string( "...and the Document shows `" ) + c.param + " mat_diffuse` (" + c.keyword + ")" );
			}
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// S18f: THE COVERAGE GATE.  Every Painter- and Material-category
	//       keyword the registry knows must either (a) create cleanly once
	//       its advertised ChunkNodeRequirements are satisfied, or (b) be
	//       listed below as a known, reasoned exception.  A new chunk
	//       whose minimal-validity rule its descriptor cannot express
	//       fails HERE and points at EntityTemplates.cpp's seed table.
	//------------------------------------------------------------------
	void TestCreateChunkNodeKeywordSweep()
	{
		std::printf( "S18f: every painter/material keyword creates (or is a listed exception)...\n" );
		const std::string tmp = TempPath( "s18_sweep.RISEscene" );
		Job* pJob = LoadScene( kBaseScene, tmp );
		Check( pJob != nullptr, "S18f fixture loads" );
		if( !pJob ) return;
		std::unique_ptr<SceneEditController> ctrl( new SceneEditController( *pJob, nullptr ) );
		unsigned int sinceReset = 0;
		auto resetIfNeeded = [&]() -> bool {
			if( sinceReset < 5 ) return true;
			ctrl.reset();
			pJob->release();
			pJob = LoadScene( kBaseScene, tmp );
			if( !pJob ) return false;
			ctrl.reset( new SceneEditController( *pJob, nullptr ) );
			sinceReset = 0;
			return true;
		};

		// Keywords whose minimal body needs a FILE ON DISK -- the one
		// class no static default can supply (a scene-relative path would
		// depend on RISE_MEDIA_PATH, which a general creator must not
		// assume).  These must advertise the file as a NON-reference
		// requirement, and must REFUSE cleanly (never abort: OpenEXR's
		// reader THROWS on the literal `none`, so refusing before the
		// derive is load-bearing, not cosmetic).
		//
		// round-1 P2-a: spectral_painter is NOT here anymore -- its `file`
		// param was never actually required (Finalize accepts inline `cp`
		// samples too), and EntityTemplates.cpp's kNodeSeeds now seeds two
		// `cp` lines, so it creates cleanly with no caller input like
		// scalar_painter/ramp_painter above it.
		struct FileNeeded { const char* keyword; const char* param; };
		const FileNeeded kFileNeeded[] = {
			{ "simulated_grid_scalar_painter", "cache" },
			{ "png_painter",         "file" },
			{ "jpg_painter",         "file" },
			{ "hdr_painter",         "file" },
			{ "exr_painter",         "file" },
			{ "tiff_painter",        "file" },
			{ "datadriven_material", "filename" },
			{ "hylios_skin_material", "response_asset" },   // HyLIoS P5: baked_local needs its .hylios asset
		};
		for( const FileNeeded& f : kFileNeeded )
		{
			const auto reqs = ctrl->ChunkNodeRequirements( String( f.keyword ) );
			bool found = false;
			for( const auto& r : reqs )
				if( std::string( r.param.c_str() ) == f.param && !r.isReference ) found = true;
			Check( found, std::string( "`" ) + f.keyword + "` advertises `" + f.param + "` as a non-reference (file) requirement" );
		}
		auto isException = [&]( const std::string& kw ) {
			for( const FileNeeded& e : kFileNeeded ) if( kw == e.keyword ) return true;
			return false;
		};

		int created = 0, refusedExpected = 0;
		const std::vector<ChunkParserEntry> entries = CreateAllChunkParsers();
		for( const ChunkParserEntry& e : entries )
		{
			if( !e.parser ) continue;
			const ChunkDescriptor& d = e.parser->Describe();
			if( d.keyword.empty() || d.keyword != e.keyword ) continue;   // skip legacy aliases
			if( d.category != ChunkCategory::Painter && d.category != ChunkCategory::Material ) continue;

			if( !resetIfNeeded() ) { Check( false, "S18f fixture reload failed" ); break; }

			// Satisfy every advertised requirement from the fixture scene,
			// picking the stand-in PER REFERENCED CATEGORY
			// (`req.referenceCategories`) rather than assuming every
			// required reference is Painter-typed.  round-2: the old
			// version here hardcoded `pnt_albedo` (a Painter) for every
			// required reference regardless of category, which silently
			// broke on `coated_material.base` / `fabric_material.base`
			// (both `{ChunkCategory::Material}`) -- a Painter name is not
			// a registered material, so the derive failed with "base
			// material `pnt_albedo` is not a registered material".  The
			// fixture scene (kBaseScene, top of this file) seeds exactly
			// one instance of each category this sweep is known to need:
			// `pnt_albedo` (Painter) and `mat_diffuse` (Material).  A
			// category this map has no stand-in for marks the keyword
			// unsatisfiable rather than emitting a guessed value -- see
			// the enumeration note below.
			std::vector<NodeArg> args;
			bool satisfiable = true;
			for( const auto& req : ctrl->ChunkNodeRequirements( String( d.keyword.c_str() ) ) )
			{
				if( !req.isReference ) { satisfiable = false; break; }   // no static default exists

				// Empty referenceCategories is a legal "unrestricted"
				// reference (ConnectionLegality::CategoryAllowed's own
				// convention) -- a Painter is always an admissible choice
				// there.  A non-empty list must contain one of the
				// categories this sweep knows how to stand in for.
				std::string standIn;
				if( req.referenceCategories.empty() )
				{
					standIn = "pnt_albedo";
				}
				else
				{
					for( ChunkCategory c : req.referenceCategories )
					{
						if( c == ChunkCategory::Material ) { standIn = "mat_diffuse"; break; }
						if( c == ChunkCategory::Painter )  { standIn = "pnt_albedo";  break; }
						// {Function} (e.g. function2d_painter's own
						// `function2d` slot): Job.cpp's RegisterPainterDual
						// dual-indexes every successfully-added colour
						// painter into BOTH the painter manager AND the
						// Function2D manager (the two documented exceptions,
						// expression_painter and scalar_painter, are not in
						// play here), so `pnt_albedo` -- an ordinary
						// uniformcolor_painter -- resolves as a Function2D
						// too.  See kNodeExtraRequirements's own comment in
						// EntityTemplates.cpp for the same fact.
						if( c == ChunkCategory::Function ) { standIn = "pnt_albedo"; break; }
					}
				}
				// Enumeration note (this task's audit): every `required`
				// Reference parameter on a Painter/Material-category chunk
				// in ChunkParserRegistry.cpp today carries either
				// `{Painter}` or `{Material}` -- confirmed by inspection.
				// A category neither branch above recognises falls through
				// with an empty `standIn`, which correctly makes the
				// keyword unsatisfiable here (a future chunk adding e.g. a
				// required `{Geometry}` reference needs this map extended,
				// not a new per-keyword special case).
				if( standIn.empty() ) { satisfiable = false; break; }

				NodeArg a;
				a.param = req.param;
				a.value = String( standIn.c_str() );
				args.push_back( a );
			}

			const std::string before = DocText( pJob );
			String out;
			const auto r = ctrl->CreateChunkNode( String( d.keyword.c_str() ), String( d.keyword.c_str() ), args, &out );

			if( isException( d.keyword ) || !satisfiable )
			{
				Check( !r.applied, std::string( "listed exception `" ) + d.keyword + "` refuses" );
				Check( DocText( pJob ) == before,
					std::string( "...byte-identically (" ) + d.keyword + ")" );
				++refusedExpected;
			}
			else
			{
				Check( r.applied, std::string( "`" ) + d.keyword + "` creates ("
					+ r.message.c_str() + ")" );
				if( r.applied )
				{
					Check( GraphHasNode( *pJob->GetCstDocument(), d.keyword.c_str(), std::string( out.c_str() ) ),
						std::string( "...and appears in the graph snapshot (" ) + d.keyword + ")" );
					++created;
					++sinceReset;
				}
			}
		}
		Check( created > 30, std::string( "the sweep created a substantial keyword set (" ) + std::to_string( created ) + ")" );
		Check( refusedExpected == (int)( sizeof( kFileNeeded ) / sizeof( kFileNeeded[0] ) ),
			std::string( "exactly the file-needing keywords refused (" ) + std::to_string( refusedExpected ) + ")" );

		ctrl.reset();
		if( pJob ) pJob->release();
		std::remove( tmp.c_str() );
	}
}   // anonymous namespace

static int RunTests()
{
	std::printf( "=== EntityTemplatesTest ===\n" );
	TestDefaultTextureCacheIntegrity();
	TestAllTemplatesInstantiate();
	TestObjectBootstrapMaterial();
	TestDuplicateRoundTrip();
	TestUndoPastDocumentSwap();
	TestUndoRemovePastDocumentSwap();
	TestUndoRemoveAtStalePosition();
	TestDeleteUndoAnchored();
	TestMixedSequenceProbe();
	TestLightEditUndoExact();
	TestDeleteUndoAmbiguousNeighbour();
	TestRedoFromTheChunkAfter();
	TestLightEditIrregularSpacing();
	TestEnvironmentStepsUndo();
	TestEnvironmentStepKeepsOtherEdits();
	TestFilmStepsUndo();
	TestFilmlessFilmStep();
	TestEnvironmentStepsKeepActiveAndSky();
	TestRemoveReferencedRefusal();
	TestPainterEnumerationAndEdit();
	TestDerivedNameCollisionDedup();
	TestDuplicateNonRepeatableParam();
	TestCreateChunkNodeClasses();
	TestCreateChunkNodeNaming();
	TestCreateChunkNodeRefusalsByteIdentical();
	TestCreateChunkNodeUndoRedo();
	TestCreateChunkNodeControllerDiscipline();
	TestVoronoiNodeDefaults();
	TestCreateChunkNodeMaterialReferenceStandIn();
	TestCreateChunkNodeKeywordSweep();

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

int main()
{
	return RISE::TestSupport::WithOwnedScratch( RunTests );
}
