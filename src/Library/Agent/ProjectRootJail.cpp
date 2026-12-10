//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJail.cpp - see ProjectRootJail.h (doc 92 S7).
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

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <map>

#ifndef _WIN32
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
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
			char buf[PATH_MAX];
#ifdef __APPLE__
			if( ::fcntl( fd, F_GETPATH, buf ) == 0 ) j->mCanonicalRoot = buf;
#else
			if( ::realpath( root.c_str(), buf ) ) j->mCanonicalRoot = buf;
#endif
			if( j->mCanonicalRoot.empty() ) j->mCanonicalRoot = root;
			return j;
		}

		ProjectRootJail::~ProjectRootJail() {}

		bool ProjectRootJail::WalkDirectories_( const std::vector<std::string>& components, bool create,
		                                        JailFd& out, std::string& error ) const
		{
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
#else
		//==================================================================
		// Windows (unmaintained): the jail refuses everything.
		//==================================================================
		namespace { const char* const kNoJail_ = "the project root jail is not available on this platform"; }
		std::unique_ptr<ProjectRootJail> ProjectRootJail::Open( const std::string&, std::string& error ) { error = kNoJail_; return nullptr; }
		ProjectRootJail::~ProjectRootJail() {}
		bool ProjectRootJail::WalkDirectories_( const std::vector<std::string>&, bool, JailFd&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::WalkToParent_( const std::string&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::OpenForCreate( const std::string&, const std::vector<std::string>&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::CheckReplaceableLeaf_( const JailTarget&, std::uint64_t&, std::uint64_t&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::OpenOwnForReplace( const std::string&, JailTarget&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::MkdirsUnder( const std::string&, std::string& error ) const { error = kNoJail_; return false; }
		bool ProjectRootJail::CreateNewFile( const std::string&, const std::vector<std::string>&, const std::string&, std::string& error ) { error = kNoJail_; return false; }
		bool ProjectRootJail::ReplaceOwnFile( const std::string&, const std::string&, std::string& error ) { error = kNoJail_; return false; }
		bool ProjectRootJail::AdoptOwnFile( const std::string&, std::string& error ) { error = kNoJail_; return false; }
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
				for( OutputPathValue& o : mine ) { o.name = chunkName; out.push_back( o ); }
			}

			std::string StripQuotes_( const std::string& s )
			{
				std::size_t b = 0, e = s.size();
				while( b < e && ( s[b] == ' ' || s[b] == '\t' ) ) ++b;
				while( e > b && ( s[e - 1] == ' ' || s[e - 1] == '\t' ) ) --e;
				if( e - b >= 2 && ( ( s[b] == '"' && s[e - 1] == '"' ) || ( s[b] == '\'' && s[e - 1] == '\'' ) ) ) { ++b; --e; }
				return s.substr( b, e - b );
			}

			//! The lexical half, on one spelling.
			std::string LexicalWhy_( const std::string& v )
			{
				if( v.empty() ) return std::string();
				if( v[0] == '/' || v[0] == '\\' ) return "it is an absolute path";
				if( v.size() >= 2 && std::isalpha( static_cast<unsigned char>( v[0] ) ) && v[1] == ':' )
					return "it names a drive";
				if( v[0] == '~' ) return "it is home-relative (`~`)";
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

			std::string BaseLabel_( OutputPathBase b )
			{
				switch( b ) {
					case OutputPathBase::SceneDirectory:   return "the scene's directory";
					case OutputPathBase::OutputFolder:     return "the configured output folder";
					case OutputPathBase::WorkingDirectory: return "the process working directory";
					default:                               return "(none)";
				}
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

		std::string OutputPathValueKey( const OutputPathValue& v )
		{
			// NUL-separated: no field can contain a NUL (scene tokens cannot).
			std::string k = v.keyword;
			k += '\0'; k += v.name; k += '\0'; k += v.param; k += '\0'; k += v.value;
			return k;
		}

		std::set<std::string> OutputPathValueKeys( const std::vector<OutputPathValue>& values )
		{
			std::set<std::string> out;
			for( const OutputPathValue& v : values ) out.insert( OutputPathValueKey( v ) );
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

		std::string WhyOutputPathUncontained( const OutputPathValue& v, const OutputPathContext& ctx )
		{
			std::string why = LexicalWhy_( v.value );
			if( why.empty() ) why = LexicalWhy_( StripQuotes_( v.value ) );
			if( !why.empty() ) return why;
			switch( v.base ) {
				case OutputPathBase::OutputFolder:
					return std::string();   // the user's configured output base (doc 92 §3.4)
				case OutputPathBase::SceneDirectory:
				case OutputPathBase::WorkingDirectory: {
					const std::string& base = v.base == OutputPathBase::SceneDirectory ? ctx.sceneDirectory : ctx.workingDirectory;
					if( ctx.root.empty() ) return "this session has no project root, so a relative path is not known to stay inside one";
					if( base.empty() ) return "a relative value resolves against " + BaseLabel_( v.base ) + ", which is unknown here";
					if( !PathIsWithin( base, ctx.root ) )
						return "a relative value resolves against " + BaseLabel_( v.base ) + " (" + base +
						       "), which is outside the project root (" + ctx.root + ")";
					return std::string();
				}
				default:
					return std::string();
			}
		}

		std::string CheckOutputPathDelta( const std::vector<OutputPathValue>& candidate,
		                                  const std::set<std::string>& allowedKeys,
		                                  const OutputPathContext& ctx )
		{
			for( const OutputPathValue& v : candidate ) {
				const std::string why = WhyOutputPathUncontained( v, ctx );
				if( why.empty() ) continue;
				if( allowedKeys.count( OutputPathValueKey( v ) ) ) continue;   // user-authored: stays editable
				return "`" + v.keyword + ( v.name.empty() ? std::string() : " " + v.name ) + "`.`" + v.param +
				       "` = `" + v.value + "` names a write location outside the project root (" +
				       ( ctx.root.empty() ? std::string( "none set" ) : ctx.root ) + "): " + why +
				       ". An external session may only introduce or change an output path that is relative, has no "
				       "`..` component and does not start with `~` (a simulation `cache` lands under the scene's "
				       "directory, a file output `pattern` under the configured output folder). An output path the "
				       "user authored stays as it is; ask the user to set this one.";
			}
			return std::string();
		}

		const std::set<std::string>& OutputPathParameterNames()
		{
			return Flags_().names;
		}
	}
}
