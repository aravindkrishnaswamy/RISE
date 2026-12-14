//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJailTest.cpp - doc 92 S7 / doc 93 P3: the project root
//    jail (src/Library/Agent/ProjectRootJail.h), both halves, and the
//    pure output-path containment rule it carries.
//
//    Jail: an absolute path, `..`, an intermediate symlink, a final
//    symlink (dangling and live), a symlink swapped in after Open, a
//    bad extension, an existing file, a hard link to an outside file,
//    a case-variant spelling (APFS), and a root that is itself reached
//    through a symlink are each exercised; every refusal is checked to
//    leave the OUTSIDE location untouched, not just to report false.
//    Reads (doc 93 P3) are refused through the same shapes, plus `~`, a
//    FIFO, a directory, a socket, an oversized file and a leaf or
//    directory swapped for an outside symlink while being read; refusals
//    return no bytes, and an outside path gets one wording whether or not
//    it exists.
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

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <climits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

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

//! A pinned root is a directory, not a name (doc 93 P3 review).
static void TestRootPin( const fs::path& base, const fs::path& outside )
{
	std::cout << "Root pin" << std::endl;
	const fs::path root = base / "pinned", aside = base / "pinned_aside";
	fs::create_directory( root );
	Write( root / "f.png", "MINE" );
	Write( outside / "f.png", "THEIRS" );
	std::string err, bytes;
	const JailRootPin pin = ProjectRootJail::PinRoot( root.string(), err );
	Check( pin.IsSet(), "an existing root pins", err );
	auto reads = [&]() -> std::string {
		const std::unique_ptr<ProjectRootJail> j = ProjectRootJail::Open( pin, err );
		if( !j ) return "refused";
		return j->ReadFileBytes( "f.png", 64, bytes, err ) == JailReadStatus::Ok ? bytes : err;
	};
	Check( reads() == "MINE", "an unchanged root opens", err );
	fs::rename( root, aside );
	Check( reads() == "refused" && err.find( "no longer the directory" ) != std::string::npos, "a root that was moved away is refused", err );
	fs::create_directory_symlink( outside, root );
	Check( reads() == "refused" && err.find( "no longer the directory" ) != std::string::npos, "a symlink in its place is refused", err );
	fs::remove( root );
	fs::create_directory( root );
	Write( root / "f.png", "THEIRS" );
	Check( reads() == "refused", "another directory in its place is refused", err );
	fs::remove_all( root );
	fs::create_directory_symlink( aside, root );
	Check( reads() == "refused", "even a symlink to the moved original is refused (the resolved path changed)", err );
	fs::remove( root );
	fs::rename( aside, root );
	Check( reads() == "MINE", "the original put back opens again", err );
	Check( !ProjectRootJail::PinRoot( ( base / "no_such_root" ).string(), err ).IsSet(), "a missing root does not pin" );
	Check( !ProjectRootJail::Open( JailRootPin(), err ) && err.find( "session started" ) != std::string::npos, "an unset pin never opens", err );
	fs::remove( outside / "f.png" );
}

//----------------------------------------------------------------------
// The read half (doc 93 P3)
//----------------------------------------------------------------------

static std::string sGrow, sSecret;   // for the captureless read hook

static void TestRead( const fs::path& root, const fs::path& outside )
{
	std::cout << "ReadFileBytes" << std::endl;
	std::string err, bytes;
	std::unique_ptr<ProjectRootJail> j = ProjectRootJail::Open( root.string(), err );
	Check( j != nullptr, "read: the jail opens", err );
	if( !j ) return;
	const std::size_t kCap = 64;
	const std::string secret = "OUTSIDE-SECRET";
	Write( outside / "secret.png", secret );

	//! Refused with exactly `want`, no bytes, and a message that quotes nothing from the outside file.
	auto refused = [&]( const std::string& path, JailReadStatus want, const std::string& what ) {
		bytes = "stale";
		const JailReadStatus st = j->ReadFileBytes( path, kCap, bytes, err );
		Check( st == want && bytes.empty() && !err.empty() && err.find( secret ) == std::string::npos,
		       "read refused: " + what, std::string( JailReadStatusName( st ) ) + ": " + err );
	};

	fs::create_directories( root / "rd" / "sub" );
	Write( root / "rd" / "sub" / "in.png", "INSIDE" );
	Check( j->ReadFileBytes( "rd/sub/in.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes == "INSIDE",
	       "a nested file is read by its relative path", err );
	Check( j->ReadFileBytes( j->CanonicalRoot() + "/rd/sub/in.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes == "INSIDE",
	       "an absolute path under the root is read", err );
	Write( root / "rd" / "empty.png", "" );
	Check( j->ReadFileBytes( "rd/empty.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes.empty(), "an empty file reads as no bytes", err );

	// Lexical.
	refused( "", JailReadStatus::BadPath, "an empty path" );
	refused( "../" + outside.filename().string() + "/secret.png", JailReadStatus::BadPath, "`..` to a sibling" );
	refused( "rd/../rd/sub/in.png", JailReadStatus::BadPath, "`..` even when it stays inside" );
	refused( j->CanonicalRoot() + "/../" + outside.filename().string() + "/secret.png", JailReadStatus::BadPath,
	         "`..` after the root's absolute prefix" );
	refused( "~/secret.png", JailReadStatus::BadPath, "`~`" );
	refused( std::string( "rd/sub/in.png\0x", 15 ), JailReadStatus::BadPath, "an embedded NUL" );
	refused( std::string( ProjectRootJail::kMaxReadPathBytes + 1, 'a' ), JailReadStatus::BadPath, "an over-long path" );
	refused( j->CanonicalRoot() + "/", JailReadStatus::BadPath, "the root itself" );

	// Absolute and outside: one answer whether or not the file exists.
	refused( ( outside / "secret.png" ).string(), JailReadStatus::OutsideRoot, "an absolute path outside the root" );
	const std::string existsErr = err;
	refused( ( outside / "no_such.png" ).string(), JailReadStatus::OutsideRoot, "a missing absolute path outside the root" );
	Check( err == existsErr, "an outside path that exists and one that does not get the identical refusal", err + " vs " + existsErr );
	refused( j->CanonicalRoot() + "x/secret.png", JailReadStatus::OutsideRoot, "a sibling directory that shares the root's name as a prefix" );
	refused( "/dev/zero", JailReadStatus::OutsideRoot, "a device by absolute path" );

	// Missing.
	refused( "rd/none.png", JailReadStatus::NotFound, "a missing leaf" );
	refused( "none/in.png", JailReadStatus::NotFound, "a missing directory" );

	// Symlinks: leaf (outside, inside, dangling) and directory.
	fs::create_symlink( outside / "secret.png", root / "rd" / "leaf.png" );
	refused( "rd/leaf.png", JailReadStatus::SymbolicLink, "a leaf symlink to an outside file" );
	const std::string liveLinkErr = err;
	fs::remove( root / "rd" / "leaf.png" );
	fs::create_symlink( outside / "no_such.png", root / "rd" / "leaf.png" );
	refused( "rd/leaf.png", JailReadStatus::SymbolicLink, "a dangling leaf symlink" );
	Check( err == liveLinkErr, "a live and a dangling outside link get the identical refusal" );
	fs::create_symlink( root / "rd" / "sub" / "in.png", root / "rd" / "inlink.png" );
	refused( "rd/inlink.png", JailReadStatus::SymbolicLink, "a leaf symlink that stays inside" );
	fs::create_directory_symlink( outside, root / "rd" / "dirlink" );
	{
		bytes = "stale";
		const JailReadStatus st = j->ReadFileBytes( "rd/dirlink/secret.png", kCap, bytes, err );
		// O_NOFOLLOW|O_DIRECTORY answers ELOOP on macOS, ENOTDIR on Linux.
		Check( ( st == JailReadStatus::SymbolicLink || st == JailReadStatus::NotAFile ) && bytes.empty(),
		       "read refused: a symlinked directory", std::string( JailReadStatusName( st ) ) + ": " + err );
		const JailReadStatus ab = j->ReadFileBytes( j->CanonicalRoot() + "/rd/dirlink/secret.png", kCap, bytes, err );
		Check( ab == st && bytes.empty(), "read refused: the same directory symlink by absolute path", err );
	}

	// Not a regular file.  The FIFO has no writer: without O_NONBLOCK this call never returns.
	Check( ::mkfifo( ( root / "rd" / "fifo.png" ).c_str(), 0600 ) == 0, "made a FIFO" );
	{
		std::atomic<bool> done( false );
		JailReadStatus st = JailReadStatus::Ok;
		std::string b, e;
		std::thread t( [&]{ st = j->ReadFileBytes( "rd/fifo.png", kCap, b, e ); done = true; } );
		for( int i = 0; i < 500 && !done; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
		const bool returned = done;
		if( !returned ) {   // release the stuck open so the test can report
			const int w = ::open( ( root / "rd" / "fifo.png" ).c_str(), O_WRONLY | O_NONBLOCK );
			if( w >= 0 ) ::close( w );
		}
		t.join();
		Check( returned, "opening a FIFO does not block" );
		Check( st == JailReadStatus::NotAFile && b.empty(), "read refused: a FIFO", std::string( JailReadStatusName( st ) ) + ": " + e );
	}
	refused( "rd/sub", JailReadStatus::NotAFile, "a directory" );
	refused( "rd/sub/in.png/x", JailReadStatus::NotAFile, "a file used as a directory" );
	{
		const std::string sockPath = ( root / "rd" / "s" ).string();
		struct sockaddr_un sa;
		std::memset( &sa, 0, sizeof( sa ) );
		sa.sun_family = AF_UNIX;
		const int s = ::socket( AF_UNIX, SOCK_STREAM, 0 );
		if( s >= 0 && sockPath.size() < sizeof( sa.sun_path ) ) {
			std::strncpy( sa.sun_path, sockPath.c_str(), sizeof( sa.sun_path ) - 1 );
			if( ::bind( s, reinterpret_cast<struct sockaddr*>( &sa ), sizeof( sa ) ) == 0 )
				refused( "rd/s", JailReadStatus::NotAFile, "a socket" );
			else std::cout << "  NOTE: cannot bind a socket here; skipping" << std::endl;
		}
		else std::cout << "  NOTE: the socket path is too long here; skipping" << std::endl;
		if( s >= 0 ) ::close( s );
	}

	// A hard link to an outside file is the outside file.
	std::error_code ec;
	fs::create_hard_link( outside / "secret.png", root / "rd" / "hard.png", ec );
	if( ec ) std::cout << "  NOTE: hard link unsupported here; skipping" << std::endl;
	else refused( "rd/hard.png", JailReadStatus::HardLinked, "a hard link to an outside file" );

	// Permission.
	if( ::geteuid() != 0 ) {
		Write( root / "rd" / "noread.png", "X" );
		::chmod( ( root / "rd" / "noread.png" ).c_str(), 0 );
		refused( "rd/noread.png", JailReadStatus::Unreadable, "an unreadable file" );
	}

	// The byte cap, on its edge; and a sparse 1 TB file, which can only be refused from its size.
	Write( root / "rd" / "edge.png", std::string( kCap, 'e' ) );
	Check( j->ReadFileBytes( "rd/edge.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes.size() == kCap, "a file of exactly the cap is read", err );
	Write( root / "rd" / "over.png", std::string( kCap + 1, 'o' ) );
	refused( "rd/over.png", JailReadStatus::TooLarge, "one byte over the cap" );
	Write( root / "rd" / "huge.png", "h" );
	if( ::truncate( ( root / "rd" / "huge.png" ).c_str(), static_cast<off_t>( 1 ) << 40 ) == 0 )
		refused( "rd/huge.png", JailReadStatus::TooLarge, "a sparse 1 TB file" );
	else std::cout << "  NOTE: cannot make a sparse file here; skipping" << std::endl;

	// A file that grows between its size check and the read: refused, never read short.
	Write( root / "rd" / "grows.png", "12345" );
	sGrow = ( root / "rd" / "grows.png" ).string();
	ProjectRootJail::ForTest_SetBeforeRead( []{ std::ofstream( sGrow, std::ios::binary | std::ios::app ) << "678"; } );
	refused( "rd/grows.png", JailReadStatus::Unreadable, "a file that grew while it was being read" );
	Check( err.find( "grew" ) != std::string::npos, "the refusal says it grew", err );
	// Shrinking is harmless: what is there is returned.  Replacing the NAME changes nothing: the descriptor is read.
	ProjectRootJail::ForTest_SetBeforeRead( []{ std::ofstream( sGrow, std::ios::binary | std::ios::trunc ) << "1"; } );
	Check( j->ReadFileBytes( "rd/grows.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes == "1", "a file that shrank is read as it is", err );
	Write( sGrow, "ORIGINAL" );
	sSecret = ( outside / "secret.png" ).string();
	ProjectRootJail::ForTest_SetBeforeRead( []{ fs::remove( sGrow ); fs::create_symlink( sSecret, sGrow ); } );
	Check( j->ReadFileBytes( "rd/grows.png", kCap, bytes, err ) == JailReadStatus::Ok && bytes == "ORIGINAL",
	       "a name swapped after the open does not change what is read", err + " " + bytes );
	ProjectRootJail::ForTest_SetBeforeRead( nullptr );

	// SWAP RACE.  A second thread keeps replacing the leaf, and the directory above another leaf,
	// between the real thing and a symlink to the outside.  Whatever the interleaving, a read gives
	// the inside bytes or a refusal, never the outside ones.
	fs::create_directories( root / "race" );
	const fs::path leaf = root / "race" / "leaf.png", dirA = root / "race" / "dir";
	Write( outside / "in.png", secret );          // not secret.png: its hard link above would refuse it and hide a leak
	fs::create_directory( root / "race" / "real" );
	Write( root / "race" / "real" / "in.png", "INSIDE" );
	std::atomic<bool> stop( false );
	std::thread swapper( [&]{
		const fs::path tmp = root / "race" / "tmp";
		while( !stop ) {
			std::error_code e;
			Write( tmp, "INSIDE" );
			fs::rename( tmp, leaf, e );
			fs::rename( root / "race" / "real", dirA, e );
			std::this_thread::yield();
			fs::create_symlink( outside / "in.png", tmp, e );
			fs::rename( tmp, leaf, e );
			fs::rename( dirA, root / "race" / "real", e );
			fs::create_directory_symlink( outside, dirA, e );
			std::this_thread::yield();
			fs::remove( dirA, e );
		}
	} );
	int inside = 0, refusedCount = 0, leaked = 0;
	const std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + std::chrono::milliseconds( 1500 );
	while( std::chrono::steady_clock::now() < until ) {
		for( const char* rel : { "race/leaf.png", "race/dir/in.png" } ) {
			std::string b, e;
			if( j->ReadFileBytes( rel, kCap, b, e ) == JailReadStatus::Ok ) { if( b == "INSIDE" ) ++inside; else if( !b.empty() ) ++leaked; }
			else { ++refusedCount; if( !b.empty() ) ++leaked; }
		}
	}
	stop = true;
	swapper.join();
	Check( leaked == 0, "swap race: no read ever returned the outside file's bytes", std::to_string( leaked ) + " leaks" );
	Check( inside > 0 && refusedCount > 0, "swap race: both outcomes were exercised",
	       std::to_string( inside ) + " inside, " + std::to_string( refusedCount ) + " refused" );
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
	                        "liquid_simulation", "dispersed_parcels_simulation", "simulation_group", "simulation_cache" } )
		Check( flagged[kw]["cache"] == OutputPathBase::SceneDirectory, std::string( kw ) + ".cache -> SceneDirectory" );
	// The consumers' `cache` is a READ location: not flagged.
	Check( !flagged.count( "simulated_mesh_geometry" ) && !flagged.count( "simulated_points_geometry" ),
	       "simulated_*_geometry `cache` (a read path) is not flagged" );
	std::size_t total = 0;
	for( const auto& kv : flagged ) total += kv.second.size();
	Check( total == 11, "exactly 11 flagged (keyword, param) pairs", std::to_string( total ) );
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
	const std::vector<OutputPathValue> absent = CollectOutputPathValuesInText( "file_rasterizeroutput\n{\n\ttype\tPNG\n}\n" );
	Check( absent.size() == 1 && absent[0].param == "pattern" && absent[0].value == "none",
	       "an ABSENT pattern is collected at the writer's default `none` (round 2)" );
	const std::vector<OutputPathValue> absentHs = CollectOutputPathValuesInText(
		"hyperspectral_radiometric_rasterizer\n{\n\tspp\t1\n}\n" );
	Check( absentHs.empty(), "absent hyperspectral prefixes write nothing, so nothing is collected" );
	const std::vector<OutputPathValue> multi = CollectOutputPathValuesInText( "file_rasterizeroutput\n{\n\tpattern\ta  b\n}\n" );
	Check( multi.size() == 1 && multi[0].value == "a b", "a multi-token value is joined with one space, like ChunkParamPairs" );
}

static void TestContainment( const fs::path& base )
{
	std::cout << "WhyOutputPathUncontained (designated subdirectories)" << std::endl;
	// A REAL root, so the cache-directory state checks have something to look at.
	const fs::path rootP = base / "policy_root";
	fs::create_directories( rootP / "caches" / "rise_cache" );
	fs::create_directories( rootP / "caches" / "empty" );
	fs::create_directories( rootP / "caches" / "userdata" );
	fs::create_directories( rootP / "textures" );
	Write( rootP / "caches" / "rise_cache" / "manifest.cbor", "m" );
	Write( rootP / "caches" / "userdata" / "notes.txt", "keep me" );
	Write( rootP / "caches" / "afile", "f" );
	char rp[PATH_MAX];
	const std::string root = ::realpath( rootP.c_str(), rp ) ? std::string( rp ) : rootP.string();

	OutputPathContext ctx;
	ctx.root = root;
	ctx.sceneDirectory = root;
	ctx.workingDirectory = "/home/user";
	ctx.patternPrefix = root + "/rendered/";   // a configured output folder inside rendered/
	ctx.patternPrefixIsCwd = false;
	const OutputPathBase F = OutputPathBase::OutputFolder, S = OutputPathBase::SceneDirectory, W = OutputPathBase::WorkingDirectory;
	auto ok = [&]( const char* kw, const char* param, const std::string& value, OutputPathBase b, const OutputPathContext& c ) {
		return WhyOutputPathUncontained( V( kw, param, value, b ), c ).empty();
	};

	// pattern (OutputFolder).
	Check( ok( "file_rasterizeroutput", "pattern", root + "/rendered/frame", F, ctx ), "pattern: absolute inside rendered/ is accepted" );
	Check( ok( "file_rasterizeroutput", "pattern", "shot/frame", F, ctx ), "pattern: relative under a folder inside rendered/ is accepted" );
	for( const std::string& bad : { std::string( "/tmp/x" ), root + "/textures/wood", root + "/rendered", root + "/renderedX/a",
	                                root + "/rendered/../x", std::string( "~/x" ), std::string( "../x" ), std::string( "a\\..\\x" ),
	                                "\"" + root + "/textures/wood\"", std::string( "C:\\x" ), std::string( "\\\\server\\x" ) } )
		Check( !ok( "file_rasterizeroutput", "pattern", bad, F, ctx ), "pattern refused: `" + bad + "`" );
	OutputPathContext folderOutside = ctx; folderOutside.patternPrefix = "/Users/u/renders";
	Check( !ok( "file_rasterizeroutput", "pattern", "_x/a", F, folderOutside ),
	       "pattern: `_x/a` after a folder `/Users/u/renders` (no separator: /Users/u/renders_x/a) is refused" );
	OutputPathContext prefixRoot = ctx; prefixRoot.patternPrefix = root + "/rendered";
	Check( !ok( "file_rasterizeroutput", "pattern", "_x/a", F, prefixRoot ),
	       "pattern: the writer's plain concatenation is honoured (`<root>/rendered` + `_x/a` = rendered_x/, outside)" );
	OutputPathContext cwdPrefix = ctx; cwdPrefix.patternPrefix.clear(); cwdPrefix.patternPrefixIsCwd = true;
	Check( !ok( "file_rasterizeroutput", "pattern", "rendered/x", F, cwdPrefix ),
	       "pattern: a relative pattern with no absolute output folder (cwd-relative) is refused" );
	Check( ok( "file_rasterizeroutput", "pattern", root + "/rendered/x", F, cwdPrefix ),
	       "pattern: an absolute pattern inside rendered/ is fine whatever the folder" );

	// hyperspectral prefixes (WorkingDirectory).
	Check( !ok( "hyperspectral_radiometric_rasterizer", "output_prefix", "sweep", W, ctx ),
	       "prefix: a relative (cwd) prefix is refused" );
	Check( ok( "hyperspectral_radiometric_rasterizer", "output_prefix", root + "/rendered/sweep/out", W, ctx ),
	       "prefix: an absolute prefix inside rendered/ is accepted" );
	Check( !ok( "hyperspectral_radiometric_rasterizer", "checkpoint_prefix", root + "/textures/ck", W, ctx ),
	       "prefix: an absolute prefix elsewhere in the root is refused" );

	// cache (SceneDirectory).
	Check( ok( "cloth_simulation", "cache", "caches/new_one", S, ctx ), "cache: a new directory under caches/ is accepted" );
	Check( ok( "cloth_simulation", "cache", "caches/empty", S, ctx ), "cache: an empty existing directory is accepted" );
	Check( !ok( "cloth_simulation", "cache", "caches/rise_cache", S, ctx ),
	       "cache: an existing RISE cache (manifest.cbor) is NOT adoptable by a new value (round 2: it would be retired)" );
	Check( ok( "cloth_simulation", "cache", root + "/caches/new_abs", S, ctx ), "cache: an absolute path inside caches/ is accepted" );
	for( const char* bad : { "caches/userdata", "caches/afile", ".", "textures", "caches", "caches/../textures", "/tmp/x", "~/x" } )
		Check( !ok( "cloth_simulation", "cache", bad, S, ctx ), std::string( "cache refused: `" ) + bad + "`" );
	Check( Slurp( rootP / "caches" / "userdata" / "notes.txt" ) == "keep me", "the check never touched the user's folder" );
	OutputPathContext noScene = ctx; noScene.sceneDirectory.clear();
	Check( !ok( "cloth_simulation", "cache", "caches/a", S, noScene ), "cache: an untitled scene (no scene directory) refuses a relative cache" );
	OutputPathContext noRoot = ctx; noRoot.root.clear();
	Check( !ok( "cloth_simulation", "cache", "caches/a", S, noRoot ), "cache: with no root nothing new is accepted" );

	std::cout << "PathIsWithin" << std::endl;
	Check( PathIsWithin( "/a/b", "/a/b" ) && PathIsWithin( "/a/b/c", "/a/b" ) && PathIsWithin( "/a/b/c", "/a/b/" ),
	       "itself and below are within" );
	Check( !PathIsWithin( "/a/bc", "/a/b" ) && !PathIsWithin( "/a", "/a/b" ), "a sibling prefix or a parent is not within" );
	Check( !PathIsWithin( "/A/b/c", "/a/b" ), "a case variant is NOT within (fail closed)" );
	Check( !PathIsWithin( "", "/a" ) && !PathIsWithin( "/a", "" ), "empty is never within" );

	std::cout << "CheckOutputPathDelta" << std::endl;
	const OutputPathValue abs = V( "cloth_simulation", "cache", "/Users/me/caches/a", S );
	OutputPathKeyCounts allowed;
	const std::string msg = CheckOutputPathDelta( { abs }, allowed, ctx );
	Check( !msg.empty(), "a new value outside the designated subdirectories is refused" );
	Check( msg.find( "cache" ) != std::string::npos && msg.find( "/Users/me/caches/a" ) != std::string::npos &&
	       msg.find( "/caches/" ) != std::string::npos, "the refusal names the parameter, the value and the rule", msg );
	allowed[OutputPathValueKey( abs )] = 1;
	Check( CheckOutputPathDelta( { abs }, allowed, ctx ).empty(), "the same value on the same chunk is allowed (user-authored)" );
	OutputPathValue moved = abs; moved.name = "other";
	Check( !CheckOutputPathDelta( { moved }, allowed, ctx ).empty(), "the user's value copied onto ANOTHER chunk is refused" );
	OutputPathValue kind = abs; kind.keyword = "fire_simulation";
	Check( !CheckOutputPathDelta( { kind }, allowed, ctx ).empty(), "the user's value on another chunk KIND is refused" );
	// Unnamed chunks share name "": a SECOND file output reusing the user's absolute pattern grows the count.
	OutputPathValue pat = V( "file_rasterizeroutput", "pattern", "/Users/me/out", F ); pat.name.clear();
	OutputPathKeyCounts one; one[OutputPathValueKey( pat )] = 1;
	Check( CheckOutputPathDelta( { pat }, one, ctx ).empty(), "one unnamed output carrying the user's pattern is allowed" );
	Check( !CheckOutputPathDelta( { pat, pat }, one, ctx ).empty(),
	       "an ADDED unnamed output reusing the user's absolute pattern is refused (the count grew)" );
	Check( CheckOutputPathDelta( { V( "cloth_simulation", "cache", "caches/b", S ) }, OutputPathKeyCounts(), ctx ).empty(),
	       "a value inside caches/ needs no allowance" );
	Check( MaxOutputPathKeyCounts( { { "a", 1 }, { "b", 3 } }, { { "a", 2 } } ) == OutputPathKeyCounts( { { "a", 2 }, { "b", 3 } } ),
	       "MaxOutputPathKeyCounts takes the per-key maximum" );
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
	TestRootPin( base, outside );
	TestRead( root, outside );
	TestDescriptorFlags();
	TestCollect();
	TestContainment( base );

	std::error_code ec;
	fs::remove_all( base, ec );
	std::cout << std::endl << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}
