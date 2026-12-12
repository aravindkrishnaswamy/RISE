//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJail.cpp - see ProjectRootJail.h (doc 92 S7, doc 93 P3).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "ProjectRootJail.h"

#include "../Cst/Cst.h"
#include "../Parsers/ChunkParserRegistry.h"
#include "../Rendering/FileRasterizerOutput.h"   // ResolveFileOutputPattern, the writer's own resolver

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <map>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdio.h>     // renameatx_np / RENAME_EXCL (macOS)
#endif

namespace RISE
{
	namespace Agent
	{
		//==================================================================
		// JailFd
		//==================================================================

		JailFd& JailFd::operator=( JailFd&& o )
		{
			if( this != &o ) {
#ifndef _WIN32
				if( mFd >= 0 ) ::close( mFd );
#endif
				mFd = o.mFd;
				o.mFd = -1;
			}
			return *this;
		}

		JailFd::~JailFd()
		{
#ifndef _WIN32
			if( mFd >= 0 ) ::close( mFd );
#endif
		}

		//==================================================================
		// Lexical helpers
		//==================================================================

		namespace
		{
			std::vector<std::string> SplitSlash_( const std::string& s )
			{
				std::vector<std::string> out;
				std::string cur;
				for( char c : s ) {
					if( c == '/' ) { out.push_back( cur ); cur.clear(); }
					else cur += c;
				}
				out.push_back( cur );
				return out;
			}

			std::string Lower_( std::string s )
			{
				for( char& c : s ) c = static_cast<char>( std::tolower( static_cast<unsigned char>( c ) ) );
				return s;
			}

			bool HasAllowedExtension_( const std::string& leaf, const std::vector<std::string>& exts )
			{
				const std::size_t dot = leaf.rfind( '.' );
				if( dot == std::string::npos || dot == 0 ) return false;   // no extension, or a bare ".png"
				const std::string ext = Lower_( leaf.substr( dot ) );
				for( const std::string& e : exts )
					if( Lower_( e ) == ext ) return true;
				return false;
			}

			std::string Errno_( const char* what, const std::string& component )
			{
				return std::string( what ) + " `" + component + "`: " + std::strerror( errno );
			}
		}

		std::string ProjectRootJail::ValidateRelativePath( const std::string& rel )
		{
			if( rel.empty() ) return "the path is empty";
			if( rel.find( '\0' ) != std::string::npos ) return "the path contains a NUL byte";
			if( rel[0] == '/' ) return "the path is absolute; only paths relative to the project root are accepted";
			if( rel[0] == '~' ) return "a home-relative (`~`) path is not accepted; use a path relative to the project root";
			if( rel.find( '\\' ) != std::string::npos ) return "the path contains `\\`; use `/` separators";
			for( const std::string& c : SplitSlash_( rel ) ) {
				if( c.empty() ) return "the path has an empty component (`//` or a trailing `/`)";
				if( c == "." ) return "the path has a `.` component";
				if( c == ".." ) return "the path has a `..` component; it may not climb out of the project root";
			}
			return std::string();
		}

		const char* JailReadStatusName( JailReadStatus s )
		{
			switch( s ) {
				case JailReadStatus::Ok:           return "ok";
				case JailReadStatus::BadPath:      return "bad_path";
				case JailReadStatus::OutsideRoot:  return "outside_root";
				case JailReadStatus::NotFound:     return "not_found";
				case JailReadStatus::SymbolicLink: return "symlink";
				case JailReadStatus::NotAFile:     return "not_a_file";
				case JailReadStatus::HardLinked:   return "hard_link";
				case JailReadStatus::TooLarge:     return "too_large";
				case JailReadStatus::Unreadable:   return "unreadable";
			}
			return "unreadable";
		}

#ifndef _WIN32
		//==================================================================
		// ProjectRootJail (POSIX)
		//==================================================================

		std::unique_ptr<ProjectRootJail> ProjectRootJail::Open( const std::string& root, std::string& error )
		{
			if( root.empty() || root[0] != '/' ) { error = "the project root must be an absolute path"; return nullptr; }
			// The ONE place a symlink is followed: the root's own spelling
			// (see the header's canonicalisation rule).  O_DIRECTORY refuses
			// a root that resolves to anything but a directory.
			const int fd = ::open( root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC );
			if( fd < 0 ) { error = Errno_( "cannot open the project root", root ); return nullptr; }
			std::unique_ptr<ProjectRootJail> j( new ProjectRootJail() );
			j->mRoot = JailFd( fd );
			struct stat st;
			if( ::fstat( fd, &st ) != 0 || !S_ISDIR( st.st_mode ) ) {
				error = Errno_( "cannot stat the project root", root );
				return nullptr;
			}
			j->mRootDev = static_cast<std::uint64_t>( st.st_dev );
			j->mRootIno = static_cast<std::uint64_t>( st.st_ino );
			char buf[PATH_MAX];
#ifdef __APPLE__
			if( ::fcntl( fd, F_GETPATH, buf ) == 0 ) j->mCanonicalRoot = buf;
#else
			if( ::realpath( root.c_str(), buf ) ) j->mCanonicalRoot = buf;
#endif
			if( j->mCanonicalRoot.empty() ) j->mCanonicalRoot = root;
			return j;
		}

		std::unique_ptr<ProjectRootJail> ProjectRootJail::Open( const JailRootPin& pin, std::string& error )
		{
			if( !pin.IsSet() ) {
				error = "the project root could not be opened when this session started; reopen the scene to start again";
				return nullptr;
			}
			std::unique_ptr<ProjectRootJail> j = Open( pin.path, error );
			if( j && j->mRootDev == pin.dev && j->mRootIno == pin.ino && j->mCanonicalRoot == pin.path ) return j;
			error = "the project root " + pin.path + " is no longer the directory this session started with (it was moved, "
			        "replaced or unmounted), so nothing is read or written there; put it back, or reopen the scene where "
			        "it is now";
			return nullptr;
		}

		JailRootPin ProjectRootJail::Pin() const
		{
			JailRootPin pin;
			pin.path = mCanonicalRoot;
			pin.dev  = mRootDev;
			pin.ino  = mRootIno;
			return pin;
		}

		JailRootPin ProjectRootJail::PinRoot( const std::string& root, std::string& error )
		{
			const std::unique_ptr<ProjectRootJail> j = Open( root, error );
			return j ? j->Pin() : JailRootPin();
		}

		ProjectRootJail::~ProjectRootJail() {}

		bool ProjectRootJail::WalkDirectories_( const std::vector<std::string>& components, bool create,
		                                        JailFd& out, std::string& error, int* failErrno ) const
		{
			if( failErrno ) *failErrno = 0;
			// dup the root so `cur` can own (and close) every step uniformly.
			JailFd cur( ::fcntl( mRoot.Get(), F_DUPFD_CLOEXEC, 0 ) );
			if( !cur.Valid() ) { error = Errno_( "cannot duplicate the root descriptor", mCanonicalRoot ); return false; }
			for( const std::string& c : components ) {
				if( create && ::mkdirat( cur.Get(), c.c_str(), 0755 ) != 0 && errno != EEXIST ) {
					error = Errno_( "cannot create directory", c );
					return false;
				}
				// O_NOFOLLOW: a symlink component fails (ELOOP), whether it was
				// planted before this call or swapped in since the mkdirat.
				const int next = ::openat( cur.Get(), c.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC );
				if( next < 0 ) {
					if( failErrno ) *failErrno = errno;
					if( errno == ELOOP ) error = "`" + c + "` is a symbolic link; the project root jail follows none";
					else if( errno == ENOTDIR ) error = "`" + c + "` is not a directory";
					else error = Errno_( "cannot open directory", c );
					return false;
				}
				JailFd nfd( next );
				struct stat st;
				if( ::fstat( nfd.Get(), &st ) != 0 ) { error = Errno_( "cannot stat directory", c ); return false; }
				if( static_cast<std::uint64_t>( st.st_dev ) != mRootDev ) {
					error = "`" + c + "` is on another device (a mount point); the project root jail stays on the root's volume";
					return false;
				}
				cur = std::move( nfd );
			}
			out = std::move( cur );
			return true;
		}

		bool ProjectRootJail::WalkToParent_( const std::string& rel, JailTarget& out, std::string& error ) const
		{
			const std::string why = ValidateRelativePath( rel );
			if( !why.empty() ) { error = why; return false; }
			std::vector<std::string> comps = SplitSlash_( rel );
			out.leaf = comps.back();
			comps.pop_back();
			return WalkDirectories_( comps, /*create*/ false, out.dir, error );
		}

		bool ProjectRootJail::OpenForCreate( const std::string& rel, const std::vector<std::string>& extensions,
		                                     JailTarget& out, std::string& error ) const
		{
			if( !WalkToParent_( rel, out, error ) ) return false;
			if( !HasAllowedExtension_( out.leaf, extensions ) ) {
				error = "`" + out.leaf + "` does not have an allowed extension (";
				for( std::size_t i = 0; i < extensions.size(); ++i ) error += ( i ? ", " : "" ) + extensions[i];
				error += ")";
				return false;
			}
			struct stat st;
			if( ::fstatat( out.dir.Get(), out.leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW ) == 0 ) {
				error = "`" + rel + "` already exists; the project root jail never overwrites a file it did not create";
				return false;
			}
			if( errno != ENOENT ) { error = Errno_( "cannot inspect", rel ); return false; }
			return true;
		}

		bool ProjectRootJail::CheckReplaceableLeaf_( const JailTarget& t, std::uint64_t& dev, std::uint64_t& ino,
		                                             std::string& error ) const
		{
			struct stat st;
			if( ::fstatat( t.dir.Get(), t.leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW ) != 0 ) {
				error = Errno_( "cannot inspect", t.leaf );
				return false;
			}
			if( S_ISLNK( st.st_mode ) ) { error = "`" + t.leaf + "` is a symbolic link; the project root jail follows none"; return false; }
			if( !S_ISREG( st.st_mode ) ) { error = "`" + t.leaf + "` is not a regular file"; return false; }
			if( st.st_nlink != 1 ) {
				error = "`" + t.leaf + "` has more than one hard link; it may be shared with a file outside the project root";
				return false;
			}
			if( static_cast<std::uint64_t>( st.st_dev ) != mRootDev ) { error = "`" + t.leaf + "` is on another device"; return false; }
			dev = static_cast<std::uint64_t>( st.st_dev );
			ino = static_cast<std::uint64_t>( st.st_ino );
			return true;
		}

		bool ProjectRootJail::OpenOwnForReplace( const std::string& rel, JailTarget& out, std::string& error ) const
		{
			if( !WalkToParent_( rel, out, error ) ) return false;
			std::uint64_t dev = 0, ino = 0;
			if( !CheckReplaceableLeaf_( out, dev, ino, error ) ) return false;
			if( !mOwn.count( std::make_pair( dev, ino ) ) ) {
				error = "`" + rel + "` was not created by this session (and is not the open scene); it is never overwritten";
				return false;
			}
			return true;
		}

		bool ProjectRootJail::MkdirsUnder( const std::string& rel, std::string& error ) const
		{
			const std::string why = ValidateRelativePath( rel );
			if( !why.empty() ) { error = why; return false; }
			JailFd last;
			return WalkDirectories_( SplitSlash_( rel ), /*create*/ true, last, error );
		}

		namespace
		{
			bool WriteAll_( int fd, const std::string& bytes, std::string& error )
			{
				std::size_t off = 0;
				while( off < bytes.size() ) {
					const ssize_t n = ::write( fd, bytes.data() + off, bytes.size() - off );
					if( n < 0 ) {
						if( errno == EINTR ) continue;
						error = std::string( "write failed: " ) + std::strerror( errno );
						return false;
					}
					off += static_cast<std::size_t>( n );
				}
				if( ::fsync( fd ) != 0 ) { error = std::string( "fsync failed: " ) + std::strerror( errno ); return false; }
				return true;
			}
		}

		bool ProjectRootJail::CreateNewFile( const std::string& rel, const std::vector<std::string>& extensions,
		                                     const std::string& bytes, std::string& error )
		{
			JailTarget t;
			if( !OpenForCreate( rel, extensions, t, error ) ) return false;
			// O_EXCL is the authority (OpenForCreate's look is only for the
			// message): it fails on ANY existing entry, a symlink included,
			// so a leaf raced in after the look is refused too.
			const int fd = ::openat( t.dir.Get(), t.leaf.c_str(),
			                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644 );
			if( fd < 0 ) { error = Errno_( "cannot create", rel ); return false; }
			JailFd f( fd );
			struct stat st;
			if( ::fstat( f.Get(), &st ) != 0 ) { error = Errno_( "cannot stat", rel ); return false; }
			mOwn.insert( std::make_pair( static_cast<std::uint64_t>( st.st_dev ), static_cast<std::uint64_t>( st.st_ino ) ) );
			return WriteAll_( f.Get(), bytes, error );
		}

		bool ProjectRootJail::ReplaceOwnFile( const std::string& rel, const std::string& bytes, std::string& error )
		{
			JailTarget t;
			if( !OpenOwnForReplace( rel, t, error ) ) return false;
			std::uint64_t oldDev = 0, oldIno = 0;
			if( !CheckReplaceableLeaf_( t, oldDev, oldIno, error ) ) return false;
			// The temporary is O_EXCL in the SAME directory descriptor, so the
			// rename never crosses a directory the walk did not verify.
			std::string tmp;
			JailFd f;
			for( int attempt = 0; attempt < 16 && !f.Valid(); ++attempt ) {
				tmp = "." + t.leaf + ".rise-tmp-" + std::to_string( static_cast<long>( ::getpid() ) ) + "-" + std::to_string( attempt );
				const int fd = ::openat( t.dir.Get(), tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644 );
				if( fd >= 0 ) f = JailFd( fd );
				else if( errno != EEXIST ) { error = Errno_( "cannot create a temporary for", rel ); return false; }
			}
			if( !f.Valid() ) { error = "cannot create a temporary for `" + rel + "`"; return false; }
			if( !WriteAll_( f.Get(), bytes, error ) ) { ::unlinkat( t.dir.Get(), tmp.c_str(), 0 ); return false; }
			struct stat st;
			if( ::fstat( f.Get(), &st ) != 0 ) { ::unlinkat( t.dir.Get(), tmp.c_str(), 0 ); error = Errno_( "cannot stat", tmp ); return false; }
			// renameat replaces the directory ENTRY: whatever now sits at the
			// leaf (even a symlink or hard link raced in since the check) is
			// unlinked, never written through.
			if( ::renameat( t.dir.Get(), tmp.c_str(), t.dir.Get(), t.leaf.c_str() ) != 0 ) {
				const std::string why = Errno_( "cannot replace", rel );
				::unlinkat( t.dir.Get(), tmp.c_str(), 0 );
				error = why;
				return false;
			}
			mOwn.erase( std::make_pair( oldDev, oldIno ) );
			mOwn.insert( std::make_pair( static_cast<std::uint64_t>( st.st_dev ), static_cast<std::uint64_t>( st.st_ino ) ) );
			return true;
		}

		bool ProjectRootJail::AdoptOwnFile( const std::string& rel, std::string& error )
		{
			JailTarget t;
			if( !WalkToParent_( rel, t, error ) ) return false;
			std::uint64_t dev = 0, ino = 0;
			if( !CheckReplaceableLeaf_( t, dev, ino, error ) ) return false;
			mOwn.insert( std::make_pair( dev, ino ) );
			return true;
		}

		bool ProjectRootJail::LeafStat( const std::string& rel, LeafInfo& info, std::string& error ) const
		{
			info = LeafInfo();
			const std::string why = ValidateRelativePath( rel );
			if( !why.empty() ) { error = why; return false; }
			std::vector<std::string> comps = SplitSlash_( rel );
			const std::string leaf = comps.back();
			comps.pop_back();
			JailFd dir;
			int walkErrno = 0;
			if( !WalkDirectories_( comps, /*create*/ false, dir, error, &walkErrno ) ) {
				if( walkErrno == ENOENT ) { error.clear(); info.parentMissing = true; return true; }
				return false;
			}
			struct stat st;
			if( ::fstatat( dir.Get(), leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW ) == 0 ) {
				info.exists  = true;
				info.regular = S_ISREG( st.st_mode );
				info.dev     = static_cast<std::uint64_t>( st.st_dev );
				info.ino     = static_cast<std::uint64_t>( st.st_ino );
				info.nlink   = static_cast<std::uint64_t>( st.st_nlink );
				return true;
			}
			if( errno == ENOENT ) return true;
			error = Errno_( "cannot inspect", rel );
			return false;
		}

		bool ProjectRootJail::CreateNewFileAtomic( const std::string& rel, const std::vector<std::string>& extensions,
		                                           const std::string& bytes, bool& existed,
		                                           std::uint64_t& dev, std::uint64_t& ino, std::string& error )
		{
			existed = false;
			JailTarget t;
			if( !WalkToParent_( rel, t, error ) ) return false;
			if( !HasAllowedExtension_( t.leaf, extensions ) ) {
				error = "`" + t.leaf + "` does not have an allowed extension";
				return false;
			}
			std::string tmp;
			JailFd f;
			for( int attempt = 0; attempt < 16 && !f.Valid(); ++attempt ) {
				tmp = "." + t.leaf + ".rise-tmp-" + std::to_string( static_cast<long>( ::getpid() ) ) + "-" + std::to_string( attempt );
				const int fd = ::openat( t.dir.Get(), tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644 );
				if( fd >= 0 ) f = JailFd( fd );
				else if( errno != EEXIST ) { error = Errno_( "cannot create a temporary for", rel ); return false; }
			}
			if( !f.Valid() ) { error = "cannot create a temporary for `" + rel + "`"; return false; }
			if( !WriteAll_( f.Get(), bytes, error ) ) { ::unlinkat( t.dir.Get(), tmp.c_str(), 0 ); return false; }
			struct stat st;
			if( ::fstat( f.Get(), &st ) != 0 ) { ::unlinkat( t.dir.Get(), tmp.c_str(), 0 ); error = Errno_( "cannot stat", tmp ); return false; }
#if defined(__APPLE__)
			const bool published = ::renameatx_np( t.dir.Get(), tmp.c_str(), t.dir.Get(), t.leaf.c_str(), RENAME_EXCL ) == 0;
#else
			const bool published = ::linkat( t.dir.Get(), tmp.c_str(), t.dir.Get(), t.leaf.c_str(), 0 ) == 0;
#endif
			const int publishErrno = errno;
			::unlinkat( t.dir.Get(), tmp.c_str(), 0 );   // ENOENT after a rename; drops the temp name after a link
			if( !published ) {
				existed = ( publishErrno == EEXIST );
				error = existed ? "`" + rel + "` already exists"
				                : std::string( "cannot publish `" ) + rel + "`: " + std::strerror( publishErrno );
				return false;
			}
			::fsync( t.dir.Get() );
			dev = static_cast<std::uint64_t>( st.st_dev );
			ino = static_cast<std::uint64_t>( st.st_ino );
			mOwn.insert( std::make_pair( dev, ino ) );
			return true;
		}

		namespace { void (*sBeforeRead_)() = nullptr; }
		void ProjectRootJail::ForTest_SetBeforeRead( void (*fn)() ) { sBeforeRead_ = fn; }

		JailReadStatus ProjectRootJail::ReadFileBytes( const std::string& path, std::size_t maxBytes,
		                                               std::string& bytes, std::string& error ) const
		{
			bytes.clear();
			error.clear();
			if( path.size() > kMaxReadPathBytes ) {
				error = "the path is longer than " + std::to_string( kMaxReadPathBytes ) + " bytes";
				return JailReadStatus::BadPath;
			}
			std::string rel = path;
			if( !path.empty() && path[0] == '/' ) {
				// Lexical only, and one wording: nothing outside the root is
				// looked at, so a refusal cannot say whether it exists.
				const std::string prefix = mCanonicalRoot == "/" ? mCanonicalRoot : mCanonicalRoot + "/";
				if( path.compare( 0, prefix.size(), prefix ) != 0 ) {
					error = "the absolute path is not under the project root; use a path relative to the root";
					return JailReadStatus::OutsideRoot;
				}
				rel = path.substr( prefix.size() );
			}
			error = ValidateRelativePath( rel );
			if( !error.empty() ) return JailReadStatus::BadPath;

			std::vector<std::string> comps = SplitSlash_( rel );
			const std::string leaf = comps.back();
			comps.pop_back();
			JailFd dir;
			int walkErrno = 0;
			if( !WalkDirectories_( comps, /*create*/ false, dir, error, &walkErrno ) ) {
				if( walkErrno == ENOENT )  return JailReadStatus::NotFound;
				if( walkErrno == ELOOP )   return JailReadStatus::SymbolicLink;
				if( walkErrno == ENOTDIR ) return JailReadStatus::NotAFile;
				return JailReadStatus::Unreadable;
			}

			// The ONE open.  O_NOFOLLOW: a symlink leaf fails.  O_NONBLOCK: a
			// FIFO opens at once instead of waiting for a writer (and is then
			// refused below); it has no effect on a regular file.
			int raw = -1;
			do {
				raw = ::openat( dir.Get(), leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC );
			} while( raw < 0 && errno == EINTR );
			if( raw < 0 ) {
				const int e = errno;
				if( e == ELOOP ) {
					error = "`" + leaf + "` is a symbolic link; the project root jail follows none";
					return JailReadStatus::SymbolicLink;
				}
				if( e == ENOENT ) {
					error = "no file `" + rel + "` under the project root";
					return JailReadStatus::NotFound;
				}
				if( e == ENXIO || e == ENODEV || e == EOPNOTSUPP ) {
					error = "`" + leaf + "` is not a regular file";
					return JailReadStatus::NotAFile;
				}
				error = "cannot open `" + leaf + "`: " + std::strerror( e );
				return JailReadStatus::Unreadable;
			}
			const JailFd f( raw );

			// Every check is of THIS descriptor, never of the name again.
			struct stat st;
			if( ::fstat( f.Get(), &st ) != 0 ) { error = Errno_( "cannot stat", leaf ); return JailReadStatus::Unreadable; }
			if( !S_ISREG( st.st_mode ) ) { error = "`" + leaf + "` is not a regular file"; return JailReadStatus::NotAFile; }
			if( static_cast<std::uint64_t>( st.st_dev ) != mRootDev ) {
				error = "`" + leaf + "` is on another device; the project root jail stays on the root's volume";
				return JailReadStatus::Unreadable;
			}
			if( st.st_nlink > 1 ) {
				error = "`" + leaf + "` has more than one hard link; it may be shared with a file outside the project "
				        "root (use a copy)";
				return JailReadStatus::HardLinked;
			}
			if( st.st_size < 0 || static_cast<std::uint64_t>( st.st_size ) > static_cast<std::uint64_t>( maxBytes ) ) {
				error = "`" + leaf + "` is larger than the " + std::to_string( maxBytes ) + "-byte limit";
				return JailReadStatus::TooLarge;
			}

			if( sBeforeRead_ ) sBeforeRead_();
			std::string buf( static_cast<std::size_t>( st.st_size ), '\0' );
			std::size_t got = 0;
			for( ;; ) {
				// Once the stat size is in, one more byte is asked for, so a
				// file that grew is refused instead of read short.
				char extra = 0;
				const bool full = ( got == buf.size() );
				const ssize_t n = full ? ::read( f.Get(), &extra, 1 )
				                       : ::read( f.Get(), &buf[got], buf.size() - got );
				if( n < 0 ) {
					if( errno == EINTR ) continue;
					error = Errno_( "cannot read", leaf );
					return JailReadStatus::Unreadable;
				}
				if( n == 0 ) break;
				if( full ) {
					error = "`" + leaf + "` grew while it was being read; try again";
					return JailReadStatus::Unreadable;
				}
				got += static_cast<std::size_t>( n );
			}
			buf.resize( got );
			bytes.swap( buf );
			return JailReadStatus::Ok;
		}
#else
		//==================================================================
		// Windows (unmaintained): the jail refuses everything.
		//==================================================================
		namespace { const char* const kNoJail_ = "the project root jail is not available on this platform"; }
		std::unique_ptr<ProjectRootJail> ProjectRootJail::Open( const std::string&, std::string& error ) { error = kNoJail_; return nullptr; }
		std::unique_ptr<ProjectRootJail> ProjectRootJail::Open( const JailRootPin&, std::string& error ) { error = kNoJail_; return nullptr; }
		JailRootPin ProjectRootJail::PinRoot( const std::string&, std::string& error ) { error = kNoJail_; return JailRootPin(); }
		JailRootPin ProjectRootJail::Pin() const { return JailRootPin(); }
		void ProjectRootJail::ForTest_SetBeforeRead( void (*)() ) {}
		ProjectRootJail::~ProjectRootJail() {}
		bool ProjectRootJail::WalkDirectories_( const std::vector<std::string>&, bool, JailFd&, std::string& error, int* ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::WalkToParent_( const std::string&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::OpenForCreate( const std::string&, const std::vector<std::string>&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::CheckReplaceableLeaf_( const JailTarget&, std::uint64_t&, std::uint64_t&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::OpenOwnForReplace( const std::string&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::MkdirsUnder( const std::string&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::CreateNewFile( const std::string&, const std::vector<std::string>&, const std::string&, std::string& error ) { error = kNoJail_; return false; }
		bool ProjectRootJail::ReplaceOwnFile( const std::string&, const std::string&, std::string& error ) { error = kNoJail_; return false; }
		bool ProjectRootJail::AdoptOwnFile( const std::string&, std::string& error ) { error = kNoJail_; return false; }
		bool ProjectRootJail::LeafStat( const std::string&, LeafInfo& info, std::string& error ) const { info = LeafInfo(); error = kNoJail_; return false; }
		bool ProjectRootJail::CreateNewFileAtomic( const std::string&, const std::vector<std::string>&, const std::string&, bool& existed,
		                                           std::uint64_t&, std::uint64_t&, std::string& error ) { existed = false; error = kNoJail_; return false; }
		JailReadStatus ProjectRootJail::ReadFileBytes( const std::string&, std::size_t, std::string& bytes, std::string& error ) const { bytes.clear(); error = kNoJail_; return JailReadStatus::Unreadable; }
#endif

		//==================================================================
		// Output-path containment
		//==================================================================

		namespace
		{
			//! keyword -> its flagged parameters, built from the SAME parser
			//! table the derive dispatches through (CreateAllChunkParsers, so
			//! an alias keyword maps to its parser's descriptor exactly as
			//! Cst::DeriveToJob would).
			struct FlagTable_
			{
				std::map<std::string, std::map<std::string, OutputPathBase> > byKeyword;
				std::set<std::string> names;
			};

			const FlagTable_& Flags_()
			{
				static const FlagTable_ t = []{
					FlagTable_ out;
					for( const RISE::ChunkParserEntry& e : RISE::CreateAllChunkParsers() ) {
						if( !e.parser ) continue;
						for( const ParameterDescriptor& p : e.parser->Describe().parameters ) {
							if( p.outputPath == OutputPathBase::None ) continue;
							out.byKeyword[e.keyword][p.name] = p.outputPath;
							out.names.insert( p.name );
						}
					}
					return out;
				}();
				return t;
			}

			//! A param's (name, value) exactly as Cst.cpp's ChunkParamPairs
			//! reads it: the FIRST token is the name, every later token is
			//! joined with one space.
			void ParamNameValue_( const RISE::Cst::NodeRef& param, std::string& name, std::string& value )
			{
				name.clear(); value.clear();
				bool first = true;
				for( const RISE::Cst::NodeRef& tk : param->kids ) {
					if( !tk || tk->kind != RISE::Cst::NodeKind::Token ) continue;
					if( first ) { name = tk->text; first = false; }
					else { if( !value.empty() ) value += ' '; value += tk->text; }
				}
			}

			void CollectFromChunk_( const RISE::Cst::NodeRef& c, std::vector<OutputPathValue>& out )
			{
				if( !c || c->kind != RISE::Cst::NodeKind::Chunk ) return;
				const FlagTable_& f = Flags_();
				const auto kw = f.byKeyword.find( c->role );
				if( kw == f.byKeyword.end() ) return;
				std::string chunkName;
				std::vector<OutputPathValue> mine;
				for( const RISE::Cst::NodeRef& kid : c->kids ) {
					if( !kid || kid->kind != RISE::Cst::NodeKind::Param ) continue;
					std::string n, v;
					ParamNameValue_( kid, n, v );
					if( n == "name" ) chunkName = v;   // LAST wins, as in the derive's bag
					const auto p = kw->second.find( n );
					if( p == kw->second.end() ) continue;
					OutputPathValue o;
					o.keyword = c->role;
					o.param   = n;
					o.value   = v;
					o.base    = p->second;
					mine.push_back( o );
				}
				// An ABSENT flagged parameter still writes, at the writer's own default (review round 2): a
				// `file_rasterizeroutput` with no `pattern` writes `<output folder or cwd>none.<ext>`
				// (bag.GetString( "pattern", "none" )).  The hyperspectral prefixes have no write when absent
				// (an empty output_prefix is refused by the rasterizer; no checkpoint_prefix = no checkpoints),
				// and a simulation with no `cache` uses the per-user RISE cache (an accepted residual, §3.4).
				struct AbsentDefault_ { const char* keyword; const char* param; const char* value; };
				static const AbsentDefault_ kAbsent[] = { { "file_rasterizeroutput", "pattern", "none" } };
				for( const AbsentDefault_& d : kAbsent ) {
					if( c->role != d.keyword ) continue;
					bool present = false;
					for( const OutputPathValue& o : mine ) if( o.param == d.param ) present = true;
					const auto p = kw->second.find( d.param );
					if( present || p == kw->second.end() ) continue;
					OutputPathValue o;
					o.keyword = c->role;
					o.param   = d.param;
					o.value   = d.value;
					o.base    = p->second;
					mine.push_back( o );
				}
				for( OutputPathValue& o : mine ) { o.name = chunkName; out.push_back( o ); }
			}

		}

		std::vector<OutputPathValue> CollectOutputPathValues( const RISE::Cst::Document& doc )
		{
			std::vector<OutputPathValue> out;
			const int n = RISE::Cst::DocItemCount( doc );
			for( int i = 0; i < n; ++i )
				CollectFromChunk_( RISE::Cst::DocResolveNodeId( doc, RISE::Cst::DocNodeIdAt( doc, i ) ), out );
			return out;
		}

		std::vector<OutputPathValue> CollectOutputPathValuesInText( const std::string& text )
		{
			if( text.empty() ) return std::vector<OutputPathValue>();
			return CollectOutputPathValues( RISE::Cst::ParseToCst( text ) );
		}

		const char* const kOutputPathRenderedSubdir = "rendered";
		const char* const kOutputPathCachesSubdir   = "caches";

		std::string OutputPathValueKey( const OutputPathValue& v )
		{
			// NUL-separated: no field can contain a NUL (scene tokens cannot).
			std::string k = v.keyword;
			k += '\0'; k += v.name; k += '\0'; k += v.param; k += '\0'; k += v.value;
			return k;
		}

		OutputPathKeyCounts OutputPathValueKeyCounts( const std::vector<OutputPathValue>& values )
		{
			OutputPathKeyCounts out;
			for( const OutputPathValue& v : values ) ++out[OutputPathValueKey( v )];
			return out;
		}

		OutputPathKeyCounts MaxOutputPathKeyCounts( const OutputPathKeyCounts& a, const OutputPathKeyCounts& b )
		{
			OutputPathKeyCounts out = a;
			for( const auto& kv : b ) {
				int& n = out[kv.first];
				if( kv.second > n ) n = kv.second;
			}
			return out;
		}

		bool PathIsWithin( const std::string& path, const std::string& ancestor )
		{
			if( path.empty() || ancestor.empty() ) return false;
			std::string a = ancestor;
			while( a.size() > 1 && a.back() == '/' ) a.pop_back();
			std::string p = path;
			while( p.size() > 1 && p.back() == '/' ) p.pop_back();
			if( p == a ) return true;
			if( a == "/" ) return p[0] == '/';
			return p.size() > a.size() && p.compare( 0, a.size(), a ) == 0 && p[a.size()] == '/';
		}

		bool RelativeToPinByIdentity( const std::string& path, const JailRootPin& pin, std::string& rel )
		{
			rel.clear();
#ifdef _WIN32
			( void )path; ( void )pin;
			return false;
#else
			if( !pin.IsSet() || path.empty() || path[0] != '/' ) return false;
			std::string p = std::filesystem::path( path ).lexically_normal().string();
			while( p.size() > 1 && p.back() == '/' ) p.pop_back();
			std::vector<std::string> below;   // the components under the candidate, innermost first
			for( ;; ) {
				struct stat st;
				if( ::stat( p.c_str(), &st ) == 0 && S_ISDIR( st.st_mode ) &&
				    static_cast<std::uint64_t>( st.st_dev ) == pin.dev && static_cast<std::uint64_t>( st.st_ino ) == pin.ino ) {
					for( std::vector<std::string>::reverse_iterator it = below.rbegin(); it != below.rend(); ++it )
						rel += ( rel.empty() ? std::string() : std::string( "/" ) ) + *it;
					return true;
				}
				if( p == "/" ) return false;
				const std::size_t slash = p.rfind( '/' );
				if( slash == std::string::npos ) return false;
				const std::string leaf = p.substr( slash + 1 );
				if( leaf.empty() || leaf == "." || leaf == ".." ) return false;
				below.push_back( leaf );
				p = slash == 0 ? std::string( "/" ) : p.substr( 0, slash );
			}
#endif
		}

		namespace
		{
			//! Lexical refusals shared by every base, on one spelling.
			std::string LexicalWhy_( const std::string& v )
			{
				if( !v.empty() && v[0] == '\\' ) return "it starts with `\\`";
				if( v.size() >= 2 && std::isalpha( static_cast<unsigned char>( v[0] ) ) && v[1] == ':' )
					return "it names a drive";
				if( !v.empty() && v[0] == '~' ) return "it is home-relative (`~`)";
				std::string comp;
				for( std::size_t i = 0; i <= v.size(); ++i ) {
					if( i == v.size() || v[i] == '/' || v[i] == '\\' ) {
						if( comp == ".." ) return "it has a `..` component";
						comp.clear();
					}
					else comp += v[i];
				}
				return std::string();
			}

			std::string Canonical_( const std::string& p )
			{
				std::error_code ec;
				const std::filesystem::path n = std::filesystem::path( p ).lexically_normal();
				const std::filesystem::path c = std::filesystem::weakly_canonical( n, ec );
				std::string out = ( ec ? n : c ).string();
				while( out.size() > 1 && out.back() == '/' ) out.pop_back();
				return out;
			}

			std::string ResolveSpelling_( const std::string& value, OutputPathBase base, const OutputPathContext& ctx,
			                              std::string& outResolved )
			{
				const std::string why = LexicalWhy_( value );
				if( !why.empty() ) return why;
				const bool absolute = !value.empty() && value[0] == '/';
				std::string resolved;
				if( absolute ) resolved = value;
				else switch( base ) {
					case OutputPathBase::SceneDirectory:
						if( ctx.sceneDirectory.empty() )
							return "a relative cache resolves against the scene's directory, which is unknown (an untitled scene)";
						resolved = ctx.sceneDirectory + "/" + value;
						break;
					case OutputPathBase::OutputFolder:
						// The writer's own rule (ResolveFileOutputPattern): prefix +
						// pattern, plain concatenation.
						if( ctx.patternPrefixIsCwd )
							return "a relative pattern resolves against the process working directory (no absolute "
							       "`rendered_output_folder` / RISE_MEDIA_PATH is configured)";
						resolved = ctx.patternPrefix + value;
						break;
					case OutputPathBase::WorkingDirectory:
						return "a relative value resolves against the process working directory";
					default:
						return "it has no known base";
				}
				outResolved = Canonical_( resolved );
				return std::string();
			}

			std::string StripQuotes_( const std::string& s )
			{
				std::size_t b = 0, e = s.size();
				while( b < e && ( s[b] == ' ' || s[b] == '\t' ) ) ++b;
				while( e > b && ( s[e - 1] == ' ' || s[e - 1] == '\t' ) ) --e;
				if( e - b >= 2 && ( ( s[b] == '"' && s[e - 1] == '"' ) || ( s[b] == '\'' && s[e - 1] == '\'' ) ) ) { ++b; --e; }
				return s.substr( b, e - b );
			}

			const char* DesignatedSubdir_( OutputPathBase b )
			{
				return b == OutputPathBase::SceneDirectory ? kOutputPathCachesSubdir : kOutputPathRenderedSubdir;
			}

			//! A cache directory a NEW value may name: missing or empty.  An
			//! existing RISE cache is NOT adoptable either (review round 2):
			//! a harness simulation pointed at the user's baked cache would
			//! retire it (the worker replaces a cache of another key, and the
			//! side-output / checkpoint clean-up deletes inside it).  A cache
			//! the user authored stays allowed through the baseline.
			std::string WhyCacheNotAdoptable_( const std::string& dir )
			{
				std::error_code ec;
				const std::filesystem::file_status st = std::filesystem::symlink_status( dir, ec );
				if( ec && ec != std::errc::no_such_file_or_directory ) return "it cannot be inspected";
				if( st.type() == std::filesystem::file_type::not_found ) return std::string();
				if( st.type() == std::filesystem::file_type::symlink ) return "it is a symbolic link";
				if( st.type() != std::filesystem::file_type::directory ) return "it exists and is not a directory";
				std::filesystem::directory_iterator it( dir, ec ), end;
				if( ec ) return "it cannot be listed";
				if( it == end ) return std::string();   // empty
				return "it is an existing directory that is not empty (a bake replaces and deletes inside its cache "
				       "directory, so a new cache must name a directory that does not exist yet or is empty)";
			}

			std::string WhyOneSpelling_( const std::string& spelling, const OutputPathValue& v, const OutputPathContext& ctx,
			                             bool requireFreshCache )
			{
				std::string resolved;
				const std::string why = ResolveSpelling_( spelling, v.base, ctx, resolved );
				if( !why.empty() ) return why;
				if( ctx.root.empty() ) return "this session has no project root";
				const std::string designated = ctx.root + "/" + DesignatedSubdir_( v.base );
				if( !PathIsWithin( resolved, designated ) || resolved == designated )
					return "it resolves to " + resolved + ", which is not inside " + designated + "/";
				if( v.base == OutputPathBase::SceneDirectory && requireFreshCache ) {
					const std::string c = WhyCacheNotAdoptable_( resolved );
					if( !c.empty() ) return resolved + ": " + c;
				}
				return std::string();
			}
		}

		std::string ResolveOutputPathValue( const OutputPathValue& v, const OutputPathContext& ctx, std::string& outResolved )
		{
			return ResolveSpelling_( v.value, v.base, ctx, outResolved );
		}

		std::string WhyOutputPathUncontained( const OutputPathValue& v, const OutputPathContext& ctx, bool requireFreshCache )
		{
			std::string why = WhyOneSpelling_( v.value, v, ctx, requireFreshCache );
			const std::string unquoted = StripQuotes_( v.value );
			if( why.empty() && unquoted != v.value ) why = WhyOneSpelling_( unquoted, v, ctx, requireFreshCache );
			return why;
		}

		std::string CheckOutputPathDelta( const std::vector<OutputPathValue>& candidate,
		                                  const OutputPathKeyCounts& allowed,
		                                  const OutputPathContext& ctx,
		                                  bool requireFreshCache )
		{
			const OutputPathKeyCounts have = OutputPathValueKeyCounts( candidate );
			for( const OutputPathValue& v : candidate ) {
				const std::string key = OutputPathValueKey( v );
				const auto a = allowed.find( key );
				const auto h = have.find( key );
				if( a != allowed.end() && h != have.end() && h->second <= a->second )
					continue;   // already authored (head or armed baseline), and not multiplied
				const std::string why = WhyOutputPathUncontained( v, ctx, requireFreshCache );
				if( why.empty() ) continue;
				const std::string root = ctx.root.empty() ? std::string( "(none set)" ) : ctx.root;
				const bool more = a != allowed.end();
				return "`" + v.keyword + ( v.name.empty() ? std::string() : " " + v.name ) + "`.`" + v.param +
				       "` = `" + v.value + "` is not an output location an external session may " +
				       ( more ? "add again: the document already carries it as often as the user authored it"
				              : std::string( "introduce: " ) + why ) +
				       ". A NEW output path must land strictly inside the project root's RISE subdirectories -- " +
				       root + "/" + kOutputPathRenderedSubdir + "/ for a file output `pattern` or a hyperspectral "
				       "prefix (an absolute path there, or a relative pattern when the configured output folder is "
				       "inside it), " + root + "/" + kOutputPathCachesSubdir + "/ for a simulation `cache` (relative "
				       "to the scene's directory, e.g. `caches/<name>`; the directory must not exist yet or be empty) "
				       "-- with no `..` and no `~`. An output path the user authored stays as it is; "
				       "ask the user to set any other one.";
			}
			return std::string();
		}

		const std::set<std::string>& OutputPathParameterNames()
		{
			return Flags_().names;
		}

		OutputPathCommitVeto::OutputPathCommitVeto( const OutputPathContext& armed, const OutputPathKeyCounts& baseline )
		: mArmed( armed ), mBaseline( baseline ), mPinsIdentity( false )
		{
		}

		OutputPathCommitVeto::OutputPathCommitVeto( const OutputPathContext& armed, const OutputPathKeyCounts& baseline,
		                                            const std::string& identityDirectory )
		: mArmed( armed ), mBaseline( baseline ), mPinsIdentity( true ), mIdentityDirectory( identityDirectory )
		{
		}

		bool OutputPathCommitVeto::PinnedIdentityDirectory( std::string& dir ) const
		{
			if( !mPinsIdentity ) return false;
			dir = mIdentityDirectory;
			return true;
		}

		OutputPathContext OutputPathCommitVeto::ContextNow() const
		{
			OutputPathContext ctx = mArmed;
			// The prefix FileRasterizerOutput would put in front of a RELATIVE pattern (any relative probe
			// gives the same prefix), asked of the writer's own resolver so the two cannot disagree.
			const RISE::Implementation::FileOutputPatternResolution r =
				RISE::Implementation::ResolveFileOutputPattern( "x" );
			ctx.patternPrefix      = r.prefix;
			ctx.patternPrefixIsCwd = ( r.base == RISE::Implementation::FileOutputPatternBase::WorkingDirectory );
			return ctx;
		}

		std::string OutputPathCommitVeto::Check( const RISE::Cst::Document& head, const RISE::Cst::Document& candidate ) const
		{
			const OutputPathKeyCounts allowed =
				MaxOutputPathKeyCounts( mBaseline, OutputPathValueKeyCounts( CollectOutputPathValues( head ) ) );
			const OutputPathContext ctx = ContextNow();
			// BOTH readings of the candidate (review round 2, P2): the TREE is what the live scene derives
			// from now; its RE-PARSE is what the next save / reload / bake derives from.
			std::string why = CheckOutputPathDelta( CollectOutputPathValues( candidate ), allowed, ctx );
			if( why.empty() )
				why = CheckOutputPathDelta( CollectOutputPathValues(
					RISE::Cst::ParseToCst( RISE::Cst::SerializeCst( candidate ) ) ), allowed, ctx );
			return why;
		}

		namespace
		{
			bool IsAbsoluteSpelling_( const std::string& v )
			{
				std::size_t b = 0;
				while( b < v.size() && ( v[b] == ' ' || v[b] == '\t' || v[b] == '"' || v[b] == '\'' ) ) ++b;
				return b < v.size() && v[b] == '/';
			}

			//! P3-2: the scene-directory-relative values of `values`, judged against the directory the
			//! file is being WRITTEN to.
			std::string CheckRelocated_( const std::vector<OutputPathValue>& values, const OutputPathKeyCounts& baseline,
			                             const OutputPathContext& written )
			{
				for( const OutputPathValue& v : values ) {
					if( v.base != OutputPathBase::SceneDirectory ) continue;
					if( IsAbsoluteSpelling_( v.value ) && IsAbsoluteSpelling_( StripQuotes_( v.value ) ) ) continue;
					const std::string head = "`" + v.keyword + ( v.name.empty() ? std::string() : " " + v.name ) + "`.`" +
					                         v.param + "` = `" + v.value + "` is relative to the scene's directory";
					if( baseline.count( OutputPathValueKey( v ) ) )
						return head + ", authored by the user for the open scene's directory; in a copy written to " +
						       written.sceneDirectory + " it would name a different location. Save the copy beside the "
						       "open scene, or ask the user to save it.";
					const std::string why = WhyOutputPathUncontained( v, written, /*requireFreshCache*/ true );
					if( !why.empty() )
						return head + "; in the copy's directory (" + written.sceneDirectory + ") it is not an output "
						       "location an external session may introduce: " + why;
				}
				return std::string();
			}
		}

		std::string OutputPathCommitVeto::CheckForSave( const RISE::Cst::Document& document,
		                                                const std::string& writtenSceneDirectory ) const
		{
			// The BASELINE alone is the allowance (see the header): the head is what is being judged.
			const OutputPathContext ctx = ContextNow();
			const std::vector<OutputPathValue> tree = CollectOutputPathValues( document );
			const std::vector<OutputPathValue> reparsed =
				CollectOutputPathValues( RISE::Cst::ParseToCst( RISE::Cst::SerializeCst( document ) ) );
			std::string why = CheckOutputPathDelta( tree, mBaseline, ctx, /*requireFreshCache*/ false );
			if( why.empty() ) why = CheckOutputPathDelta( reparsed, mBaseline, ctx, /*requireFreshCache*/ false );
			if( why.empty() && !writtenSceneDirectory.empty() && writtenSceneDirectory != ctx.sceneDirectory ) {
				OutputPathContext written = ctx;
				written.sceneDirectory = writtenSceneDirectory;
				why = CheckRelocated_( tree, mBaseline, written );
				if( why.empty() ) why = CheckRelocated_( reparsed, mBaseline, written );
			}
			return why;
		}
	}
}
