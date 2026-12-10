//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJailTest.cpp - doc 92 S7: the write half of the project
//    root jail (src/Library/Agent/ProjectRootJail.h) and the pure
//    output-path containment rule it carries.
//
//    Jail: an absolute path, `..`, an intermediate symlink, a final
//    symlink (dangling and live), a symlink swapped in after Open, a
//    bad extension, an existing file, a hard link to an outside file,
//    a case-variant spelling (APFS), and a root that is itself reached
//    through a symlink are each exercised; every refusal is checked to
//    leave the OUTSIDE location untouched, not just to report false.
//
//    Policy: CollectOutputPathValues (every occurrence, last-wins name),
//    WhyOutputPathUncontained (absolute / `~` / `..` / quoted / drive,
//    and each base: scene directory, output folder, working directory),
//    PathIsWithin, CheckOutputPathDelta's allow-list, and the descriptor
//    flag inventory.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/ProjectRootJail.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Parsers/ChunkParserRegistry.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>
#include <sys/stat.h>

using namespace RISE;
using namespace RISE::Agent;
namespace fs = std::filesystem;

static int passCount = 0;
static int failCount = 0;

static void Check( bool cond, const std::string& name, const std::string& detail = std::string() )
{
	if( cond ) { ++passCount; std::cout << "  PASS: " << name << std::endl; }
	else {
		++failCount;
		std::cout << "  FAIL: " << name << ( detail.empty() ? std::string() : "  [" + detail + "]" ) << std::endl;
	}
}

static std::string Slurp( const fs::path& p )
{
	std::ifstream in( p, std::ios::binary );
	return std::string( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
}

static void Write( const fs::path& p, const std::string& s )
{
	std::ofstream out( p, std::ios::binary | std::ios::trunc );
	out << s;
}

static bool LExists( const fs::path& p )
{
	std::error_code ec;
	return fs::symlink_status( p, ec ).type() != fs::file_type::not_found;
}

static fs::path MakeTempDir( const char* tag )
{
	std::string tmpl = ( fs::temp_directory_path() / ( std::string( "rise-jail-" ) + tag + "-XXXXXX" ) ).string();
	std::vector<char> buf( tmpl.begin(), tmpl.end() );
	buf.push_back( '\0' );
	const char* d = ::mkdtemp( buf.data() );
	return d ? fs::path( d ) : fs::path();
}

static const std::vector<std::string> kImg = { ".png", ".exr", ".hdr", ".tif", ".RISEscene" };

//----------------------------------------------------------------------
// The jail
//----------------------------------------------------------------------

static void TestOpen( const fs::path& base )
{
	std::cout << "Open" << std::endl;
	std::string err;
	Check( !ProjectRootJail::Open( "relative/root", err ), "a relative root is refused", err );
	Check( !ProjectRootJail::Open( ( base / "does-not-exist" ).string(), err ), "a missing root is refused", err );
	Write( base / "afile", "x" );
	Check( !ProjectRootJail::Open( ( base / "afile" ).string(), err ), "a root that is a file is refused", err );
}

static void TestLexical()
{
	std::cout << "ValidateRelativePath" << std::endl;
	for( const char* bad : { "", "/abs.png", "~/x.png", "~", "../x.png", "a/../x.png", "a/..", "./x.png",
	                         "a/./x.png", "a//x.png", "a/", "a\\x.png" } )
		Check( !ProjectRootJail::ValidateRelativePath( bad ).empty(), std::string( "refused: `" ) + bad + "`" );
	for( const char* good : { "x.png", "a/b/x.png", "renders/frame_0001.exr", "..x.png", "x..png" } )
		Check( ProjectRootJail::ValidateRelativePath( good ).empty(), std::string( "accepted: `" ) + good + "`" );
}

static void TestCreateAndRefusals( const fs::path& root, const fs::path& outside )
{
	std::cout << "Create / refusals" << std::endl;
	std::string err;
	std::unique_ptr<ProjectRootJail> j = ProjectRootJail::Open( root.string(), err );
	Check( j != nullptr, "the jail opens on the root", err );
	if( !j ) return;

	Check( j->CreateNewFile( "a.png", kImg, "AAA", err ) && Slurp( root / "a.png" ) == "AAA", "a new file is created", err );
	Check( !j->CreateNewFile( "a.png", kImg, "BBB", err ) && Slurp( root / "a.png" ) == "AAA",
	       "an existing file (even its own) is never overwritten by create", err );
	Write( root / "user.png", "USER" );
	Check( !j->CreateNewFile( "user.png", kImg, "BBB", err ) && Slurp( root / "user.png" ) == "USER",
	       "a pre-existing user file is not overwritten", err );

	// `..` and absolute paths.
	Check( !j->CreateNewFile( "../escape.png", kImg, "E", err ) && !LExists( root.parent_path() / "escape.png" ),
	       "`..` is refused and nothing lands above the root", err );
	Check( !j->CreateNewFile( ( outside / "abs.png" ).string(), kImg, "E", err ) && !LExists( outside / "abs.png" ),
	       "an absolute path outside the root is refused", err );
	Check( !j->CreateNewFile( ( root / "inside_abs.png" ).string(), kImg, "E", err ) && !LExists( root / "inside_abs.png" ),
	       "an absolute path, even one inside the root, is refused (paths are root-relative)", err );

	// Extensions.
	Check( !j->CreateNewFile( "notes.txt", kImg, "E", err ) && !LExists( root / "notes.txt" ), "a bad extension is refused", err );
	Check( !j->CreateNewFile( "noext", kImg, "E", err ), "a missing extension is refused", err );
	Check( !j->CreateNewFile( ".png", kImg, "E", err ), "a bare `.png` leaf is refused", err );
	Check( j->CreateNewFile( "UPPER.PNG", kImg, "U", err ), "the extension allowlist is case-insensitive", err );

	// Directories.
	Check( !j->CreateNewFile( "missing/x.png", kImg, "E", err ), "create does not invent a missing parent", err );
	Check( j->MkdirsUnder( "renders/deep", err ) && fs::is_directory( root / "renders" / "deep" ), "MkdirsUnder creates the chain", err );
	Check( j->MkdirsUnder( "renders/deep", err ), "MkdirsUnder accepts existing real directories", err );
	Check( j->CreateNewFile( "renders/deep/f.exr", kImg, "F", err ) && Slurp( root / "renders/deep/f.exr" ) == "F",
	       "a nested create lands under the root", err );
	Write( root / "plainfile", "p" );
	Check( !j->MkdirsUnder( "plainfile/sub", err ), "MkdirsUnder refuses a component that is a file", err );

	// Intermediate symlink to an outside directory.
	fs::create_directory_symlink( outside, root / "link" );
	Check( !j->CreateNewFile( "link/x.png", kImg, "E", err ) && !LExists( outside / "x.png" ),
	       "an intermediate symlink is refused and the outside directory is untouched", err );
	Check( !j->MkdirsUnder( "link/deeper", err ) && !LExists( outside / "deeper" ),
	       "MkdirsUnder refuses an intermediate symlink", err );

	// Final (leaf) symlinks: live and dangling.
	Write( outside / "target.png", "OUTSIDE" );
	fs::create_symlink( outside / "target.png", root / "leaf.png" );
	Check( !j->CreateNewFile( "leaf.png", kImg, "E", err ) && Slurp( outside / "target.png" ) == "OUTSIDE",
	       "a leaf symlink to an outside file is refused and the file is unchanged", err );
	fs::create_symlink( outside / "dangling.png", root / "dangle.png" );
	Check( !j->CreateNewFile( "dangle.png", kImg, "E", err ) && !LExists( outside / "dangling.png" ),
	       "a dangling leaf symlink is refused and does not create the outside file", err );
	Check( !j->AdoptOwnFile( "leaf.png", err ), "a leaf symlink cannot be adopted", err );

	// Hard link to an outside file (same volume: both under the temp dir).
	Write( outside / "hard.png", "HARD" );
	std::error_code ec;
	fs::create_hard_link( outside / "hard.png", root / "hl.png", ec );
	if( ec ) std::cout << "  NOTE: hard link unsupported here (" << ec.message() << "); skipping" << std::endl;
	else {
		Check( !j->CreateNewFile( "hl.png", kImg, "E", err ) && Slurp( outside / "hard.png" ) == "HARD",
		       "create refuses an existing hard link", err );
		Check( !j->AdoptOwnFile( "hl.png", err ), "a hard-linked file cannot be adopted", err );
		JailTarget t;
		Check( !j->OpenOwnForReplace( "hl.png", t, err ), "a hard-linked file is not replaceable", err );
	}

	// Own-file replace.
	Check( !j->ReplaceOwnFile( "user.png", "X", err ) && Slurp( root / "user.png" ) == "USER",
	       "a file the jail did not create is never replaced", err );
	Check( j->CreateNewFile( "scene_copy.RISEscene", kImg, "v1", err ), "own scene copy created", err );
	Check( j->ReplaceOwnFile( "scene_copy.RISEscene", "v2", err ) && Slurp( root / "scene_copy.RISEscene" ) == "v2",
	       "an own file is replaced atomically", err );
	Check( j->ReplaceOwnFile( "scene_copy.RISEscene", "v3", err ) && Slurp( root / "scene_copy.RISEscene" ) == "v3",
	       "the replacement stays own (the new inode is tracked)", err );
	Write( root / "opened.RISEscene", "user scene" );
	Check( j->AdoptOwnFile( "opened.RISEscene", err ) && j->ReplaceOwnFile( "opened.RISEscene", "saved", err ) &&
	       Slurp( root / "opened.RISEscene" ) == "saved", "the adopted open scene may be saved in place", err );
	{
		bool tmpLeft = false;
		for( const auto& e : fs::directory_iterator( root ) )
			if( e.path().filename().string().find( ".rise-tmp-" ) != std::string::npos ) tmpLeft = true;
		Check( !tmpLeft, "replace leaves no temporary behind" );
	}

	// An own file later swapped to a symlink, and an own file that gains a hard link outside.
	Check( j->CreateNewFile( "own_swap.png", kImg, "OWN", err ), "own_swap created", err );
	fs::remove( root / "own_swap.png" );
	Write( outside / "victim.png", "VICTIM" );
	fs::create_symlink( outside / "victim.png", root / "own_swap.png" );
	Check( !j->ReplaceOwnFile( "own_swap.png", "PWN", err ) && Slurp( outside / "victim.png" ) == "VICTIM",
	       "an own leaf swapped to a symlink is refused and the outside file is unchanged", err );
	Check( j->CreateNewFile( "own_hl.png", kImg, "OWN", err ), "own_hl created", err );
	fs::create_hard_link( root / "own_hl.png", outside / "alias.png", ec );
	if( !ec ) {
		Check( !j->ReplaceOwnFile( "own_hl.png", "PWN", err ) && Slurp( outside / "alias.png" ) == "OWN",
		       "an own file that gained a hard link is no longer replaceable", err );
	}

	// A directory swapped for a symlink AFTER Open (and after it was made).
	Check( j->MkdirsUnder( "swap", err ), "swap/ created", err );
	fs::rename( root / "swap", root / "swap_moved" );
	fs::create_directory_symlink( outside, root / "swap" );
	Check( !j->CreateNewFile( "swap/after.png", kImg, "E", err ) && !LExists( outside / "after.png" ),
	       "a directory swapped to a symlink after Open is refused (each call re-walks with O_NOFOLLOW)", err );

	// Case-variant spelling.  APFS (the macOS default) is case-insensitive:
	// a variant names the SAME entry, so create must refuse it and an own
	// replace must reach the own inode -- never a second file.
	Check( j->CreateNewFile( "Case.png", kImg, "C1", err ), "Case.png created", err );
	const bool caseInsensitive = LExists( root / "CASE.PNG" );
	std::cout << "  NOTE: root volume is case-" << ( caseInsensitive ? "insensitive" : "sensitive" ) << std::endl;
	if( caseInsensitive ) {
		Check( !j->CreateNewFile( "CASE.PNG", kImg, "C2", err ) && Slurp( root / "Case.png" ) == "C1",
		       "a case-variant create is refused (it is the same file)", err );
		Check( j->ReplaceOwnFile( "case.PNG", "C3", err ) && Slurp( root / "Case.png" ) == "C3",
		       "a case-variant replace reaches the same own inode", err );
		Check( !j->ReplaceOwnFile( "USER.png", "X", err ) && Slurp( root / "user.png" ) == "USER",
		       "a case variant of a NON-own file is still not replaceable", err );
	}
	else {
		Check( j->CreateNewFile( "CASE.PNG", kImg, "C2", err ) && Slurp( root / "Case.png" ) == "C1",
		       "on a case-sensitive volume the variant is a distinct new file", err );
	}
}

static void TestRootThroughSymlink( const fs::path& base, const fs::path& outside )
{
	std::cout << "Root reached through a symlink" << std::endl;
	const fs::path real = base / "real_root";
	fs::create_directory( real );
	const fs::path link = base / "root_link";
	fs::create_directory_symlink( real, link );
	std::string err;
	std::unique_ptr<ProjectRootJail> j = ProjectRootJail::Open( link.string(), err );
	Check( j != nullptr, "a root spelled through a symlink opens (the root's own spelling is the user's)", err );
	if( !j ) return;
	char rp[PATH_MAX];
	const std::string realCanon = ::realpath( real.c_str(), rp ) ? std::string( rp ) : real.string();
	Check( j->CanonicalRoot() == realCanon, "CanonicalRoot is the resolved directory",
	       j->CanonicalRoot() + " vs " + realCanon );
	Check( j->CreateNewFile( "r1.png", kImg, "R1", err ) && Slurp( real / "r1.png" ) == "R1", "writes land in the real root", err );
	// Re-point the root symlink at the outside directory: the jail is pinned
	// to the descriptor Open resolved, so it does not follow.
	fs::remove( link );
	fs::create_directory_symlink( outside, link );
	Check( j->CreateNewFile( "r2.png", kImg, "R2", err ) && LExists( real / "r2.png" ) && !LExists( outside / "r2.png" ),
	       "re-pointing the root symlink after Open does not move the jail", err );
}

//----------------------------------------------------------------------
// The output-path rule
//----------------------------------------------------------------------

static OutputPathValue V( const std::string& kw, const std::string& param, const std::string& value, OutputPathBase base )
{
	OutputPathValue v;
	v.keyword = kw; v.name = "n"; v.param = param; v.value = value; v.base = base;
	return v;
}

static void TestDescriptorFlags()
{
	std::cout << "Descriptor flag inventory" << std::endl;
	std::map<std::string, std::map<std::string, OutputPathBase> > flagged;
	for( const ChunkParserEntry& e : CreateAllChunkParsers() )
		for( const ParameterDescriptor& p : e.parser->Describe().parameters )
			if( p.outputPath != OutputPathBase::None ) flagged[e.keyword][p.name] = p.outputPath;
	Check( flagged["file_rasterizeroutput"]["pattern"] == OutputPathBase::OutputFolder, "file_rasterizeroutput.pattern -> OutputFolder" );
	Check( flagged["hyperspectral_radiometric_rasterizer"]["output_prefix"] == OutputPathBase::WorkingDirectory,
	       "hyperspectral output_prefix -> WorkingDirectory" );
	Check( flagged["hyperspectral_radiometric_rasterizer"]["checkpoint_prefix"] == OutputPathBase::WorkingDirectory,
	       "hyperspectral checkpoint_prefix -> WorkingDirectory" );
	for( const char* kw : { "cloth_simulation", "fire_simulation", "premixed_burner_simulation", "rigid_simulation",
	                        "liquid_simulation", "simulation_group", "simulation_cache" } )
		Check( flagged[kw]["cache"] == OutputPathBase::SceneDirectory, std::string( kw ) + ".cache -> SceneDirectory" );
	// The consumers' `cache` is a READ location: not flagged.
	Check( !flagged.count( "simulated_mesh_geometry" ) && !flagged.count( "simulated_points_geometry" ),
	       "simulated_*_geometry `cache` (a read path) is not flagged" );
	std::size_t total = 0;
	for( const auto& kv : flagged ) total += kv.second.size();
	Check( total == 10, "exactly 10 flagged (keyword, param) pairs", std::to_string( total ) );
	const std::set<std::string>& names = OutputPathParameterNames();
	Check( names == std::set<std::string>( { "cache", "checkpoint_prefix", "output_prefix", "pattern" } ),
	       "OutputPathParameterNames is {cache, checkpoint_prefix, output_prefix, pattern}" );
}

static void TestCollect()
{
	std::cout << "CollectOutputPathValues" << std::endl;
	const std::string text =
		"file_rasterizeroutput\n{\n\tpattern\t/tmp/abs\n\ttype\tPNG\n}\n\n"
		"cloth_simulation\n{\n\tname\tfirst\n\tcache\tcaches/a\n\tcache\t/tmp/second\n\tname\tlast\n}\n\n"
		"sphere_geometry\n{\n\tname\ts\n\tradius\t1\n}\n";
	const std::vector<OutputPathValue> v = CollectOutputPathValuesInText( text );
	Check( v.size() == 3, "every flagged occurrence is collected (duplicates included)", std::to_string( v.size() ) );
	if( v.size() == 3 ) {
		Check( v[0].keyword == "file_rasterizeroutput" && v[0].param == "pattern" && v[0].value == "/tmp/abs" && v[0].name.empty(),
		       "an unnamed file output's pattern" );
		Check( v[1].name == "last" && v[2].name == "last", "the chunk name is the LAST `name` (the derive's bag rule)" );
		Check( v[1].value == "caches/a" && v[2].value == "/tmp/second", "both `cache` lines are seen (the bag keeps the last)" );
	}
	const std::vector<OutputPathValue> multi = CollectOutputPathValuesInText( "file_rasterizeroutput\n{\n\tpattern\ta  b\n}\n" );
	Check( multi.size() == 1 && multi[0].value == "a b", "a multi-token value is joined with one space, like ChunkParamPairs" );
}

static void TestContainment()
{
	std::cout << "WhyOutputPathUncontained" << std::endl;
	OutputPathContext ctx;
	ctx.root = "/proj/scene";
	ctx.sceneDirectory = "/proj/scene";
	ctx.workingDirectory = "/home/user";
	const OutputPathBase F = OutputPathBase::OutputFolder, S = OutputPathBase::SceneDirectory, W = OutputPathBase::WorkingDirectory;
	for( const char* bad : { "/tmp/x", "\\\\server\\x", "~/x", "~", "a/../../x", "..", "../x", "a\\..\\x",
	                         "\"/tmp/x\"", "'~/x'", "C:\\x", "c:/x" } )
		Check( !WhyOutputPathUncontained( V( "file_rasterizeroutput", "pattern", bad, F ), ctx ).empty(),
		       std::string( "uncontained: `" ) + bad + "`" );
	for( const char* good : { "out.png", "renders/frame", "", "..x", "x..", "a/b..c/d" } )
		Check( WhyOutputPathUncontained( V( "file_rasterizeroutput", "pattern", good, F ), ctx ).empty(),
		       std::string( "contained: `" ) + good + "`" );
	Check( WhyOutputPathUncontained( V( "cloth_simulation", "cache", "caches/a", S ), ctx ).empty(),
	       "a relative cache under a scene directory that is the root is contained" );
	OutputPathContext noRoot = ctx; noRoot.root.clear();
	Check( !WhyOutputPathUncontained( V( "cloth_simulation", "cache", "caches/a", S ), noRoot ).empty(),
	       "with no root a relative cache is not known to be contained" );
	OutputPathContext noScene = ctx; noScene.sceneDirectory.clear();
	Check( !WhyOutputPathUncontained( V( "cloth_simulation", "cache", "caches/a", S ), noScene ).empty(),
	       "with no scene directory (an untitled scene) a relative cache resolves against the cwd: refused" );
	Check( !WhyOutputPathUncontained( V( "hyperspectral_radiometric_rasterizer", "output_prefix", "sweep", W ), ctx ).empty(),
	       "a relative hyperspectral prefix with the cwd outside the root is refused" );
	OutputPathContext cwdIn = ctx; cwdIn.workingDirectory = "/proj/scene/sub";
	Check( WhyOutputPathUncontained( V( "hyperspectral_radiometric_rasterizer", "output_prefix", "sweep", W ), cwdIn ).empty(),
	       "a relative hyperspectral prefix with the cwd inside the root is contained" );

	std::cout << "PathIsWithin" << std::endl;
	Check( PathIsWithin( "/a/b", "/a/b" ) && PathIsWithin( "/a/b/c", "/a/b" ) && PathIsWithin( "/a/b/c", "/a/b/" ),
	       "itself and below are within" );
	Check( !PathIsWithin( "/a/bc", "/a/b" ) && !PathIsWithin( "/a", "/a/b" ), "a sibling prefix or a parent is not within" );
	Check( !PathIsWithin( "/A/b/c", "/a/b" ), "a case variant is NOT within (fail closed)" );
	Check( !PathIsWithin( "", "/a" ) && !PathIsWithin( "/a", "" ), "empty is never within" );

	std::cout << "CheckOutputPathDelta" << std::endl;
	const OutputPathValue abs = V( "cloth_simulation", "cache", "/Users/me/caches/a", S );
	std::set<std::string> allowed;
	Check( !CheckOutputPathDelta( { abs }, allowed, ctx ).empty(), "an uncontained value not authored before is refused" );
	const std::string msg = CheckOutputPathDelta( { abs }, allowed, ctx );
	Check( msg.find( "cache" ) != std::string::npos && msg.find( "/Users/me/caches/a" ) != std::string::npos &&
	       msg.find( "relative" ) != std::string::npos, "the refusal names the parameter, the value and the rule", msg );
	allowed.insert( OutputPathValueKey( abs ) );
	Check( CheckOutputPathDelta( { abs }, allowed, ctx ).empty(), "the same value on the same chunk is allowed (user-authored)" );
	OutputPathValue moved = abs; moved.name = "other";
	Check( !CheckOutputPathDelta( { moved }, allowed, ctx ).empty(), "the user's value copied onto ANOTHER chunk is refused" );
	OutputPathValue kind = abs; kind.keyword = "fire_simulation";
	Check( !CheckOutputPathDelta( { kind }, allowed, ctx ).empty(), "the user's value on another chunk KIND is refused" );
	Check( CheckOutputPathDelta( { V( "cloth_simulation", "cache", "caches/b", S ) }, std::set<std::string>(), ctx ).empty(),
	       "a contained value needs no allowance" );
}

int main()
{
	std::cout << "=== ProjectRootJailTest ===" << std::endl;
	const fs::path base = MakeTempDir( "base" );
	Check( !base.empty(), "temp base created" );
	if( base.empty() ) return 1;
	const fs::path root = base / "root";
	const fs::path outside = base / "outside";
	fs::create_directory( root );
	fs::create_directory( outside );

	TestOpen( base );
	TestLexical();
	TestCreateAndRefusals( root, outside );
	TestRootThroughSymlink( base, outside );
	TestDescriptorFlags();
	TestCollect();
	TestContainment();

	std::error_code ec;
	fs::remove_all( base, ec );
	std::cout << std::endl << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
