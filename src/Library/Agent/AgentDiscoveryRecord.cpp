//////////////////////////////////////////////////////////////////////
//
//  AgentDiscoveryRecord.cpp - see AgentDiscoveryRecord.h.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentDiscoveryRecord.h"

#include "Json.h"
#include "../Simulation/SimulationProcess.h"   // ProcessAlive (pid + start stamp)

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef _WIN32
	#include <dirent.h>
	#include <fcntl.h>
	#include <sys/stat.h>
	#include <sys/types.h>
	#include <unistd.h>
#endif

namespace RISE
{
	namespace Agent
	{
		namespace
		{
			std::string JoinPath( const std::string& dir, const std::string& leaf )
			{
				if( dir.empty() ) return leaf;
				return dir.back() == '/' ? dir + leaf : dir + "/" + leaf;
			}

			bool ParseU64( const std::string& s, std::uint64_t& out )
			{
				if( s.empty() || s.size() > 20 ) return false;
				std::uint64_t v = 0;
				for( char c : s ) {
					if( c < '0' || c > '9' ) return false;
					const std::uint64_t d = static_cast<std::uint64_t>( c - '0' );
					if( v > ( UINT64_MAX - d ) / 10 ) return false;
					v = v * 10 + d;
				}
				out = v;
				return true;
			}

#ifndef _WIN32
			long gOwnerUidOverride = -1;   // ForTest_SetExpectedOwnerUid

			uid_t ExpectedOwnerUid()
			{
				return gOwnerUidOverride >= 0 ? static_cast<uid_t>( gOwnerUidOverride ) : geteuid();
			}

			//! mkdir -p, each missing component created 0700.  `createdLeaf` says
			//! whether THIS call created `dir` itself (only then may the caller
			//! tighten its mode; an existing directory is never chmod-ed).
			bool MakeDirs( const std::string& dir, bool& createdLeaf, std::string& error )
			{
				createdLeaf = false;
				std::string cur;
				std::size_t pos = 0;
				while( pos <= dir.size() ) {
					const std::size_t slash = dir.find( '/', pos );
					const std::size_t end = ( slash == std::string::npos ) ? dir.size() : slash;
					cur = dir.substr( 0, end );
					if( !cur.empty() ) {
						struct stat st;
						if( stat( cur.c_str(), &st ) != 0 ) {
							if( mkdir( cur.c_str(), 0700 ) != 0 ) {
								if( errno != EEXIST ) {
									error = "could not create " + cur + ": " + std::strerror( errno );
									return false;
								}
							} else if( end == dir.size() ) {
								createdLeaf = true;
							}
						} else if( !S_ISDIR( st.st_mode ) ) {
							error = cur + " exists and is not a directory";
							return false;
						}
					}
					if( slash == std::string::npos ) break;
					pos = slash + 1;
				}
				return true;
			}

			bool ReadAllFd( int fd, std::string& out )
			{
				char buf[4096];
				for( ;; ) {
					const ssize_t n = read( fd, buf, sizeof( buf ) );
					if( n < 0 ) { if( errno == EINTR ) continue; return false; }
					if( n == 0 ) return true;
					out.append( buf, static_cast<std::size_t>( n ) );
					if( out.size() > 64u * 1024u ) return false;   // a record is ~300 bytes
				}
			}

			bool WriteAllFd( int fd, const std::string& data )
			{
				std::size_t off = 0;
				while( off < data.size() ) {
					const ssize_t n = write( fd, data.data() + off, data.size() - off );
					if( n < 0 ) { if( errno == EINTR ) continue; return false; }
					off += static_cast<std::size_t>( n );
				}
				return true;
			}
#endif
		}

		std::string DefaultHarnessRecordDirectory()
		{
			if( const char* o = std::getenv( "RISE_HARNESS_DIR" ) ) {
				if( o[0] ) return std::string( o );
			}
			const char* home = std::getenv( "HOME" );
			if( !home || !home[0] ) return std::string();
#if defined( __APPLE__ )
			return std::string( home ) + "/Library/Application Support/RISE/harness";
#else
			if( const char* xdg = std::getenv( "XDG_STATE_HOME" ) ) {
				if( xdg[0] == '/' ) return std::string( xdg ) + "/rise/harness";
			}
			return std::string( home ) + "/.local/state/rise/harness";
#endif
		}

		std::string HarnessRecordPath( const std::string& dir, std::uint64_t pid )
		{
			return JoinPath( dir, std::to_string( static_cast<unsigned long long>( pid ) ) + ".json" );
		}

		std::string SerializeDiscoveryRecord( const AgentDiscoveryRecord& r )
		{
			JsonValue o = JsonValue::MakeObject();
			o.set( "version", JsonValue::MakeNumber( r.version ) );
			// pid and startStamp as decimal strings: a stamp can exceed 2^53.
			o.set( "pid", JsonValue::MakeString( std::to_string( static_cast<unsigned long long>( r.pid ) ) ) );
			o.set( "startStamp", JsonValue::MakeString( std::to_string( static_cast<unsigned long long>( r.startStamp ) ) ) );
			o.set( "port", JsonValue::MakeNumber( r.port ) );
			o.set( "token", JsonValue::MakeString( r.token ) );
			o.set( "mode", JsonValue::MakeString( r.mode ) );
			o.set( "scene", JsonValue::MakeString( r.scene ) );
			o.set( "appVersion", JsonValue::MakeString( r.appVersion ) );
			o.set( "generation", JsonValue::MakeString( std::to_string( static_cast<unsigned long long>( r.generation ) ) ) );
			return JsonSerialize( o ) + "\n";
		}

		bool ParseDiscoveryRecord( const std::string& text, AgentDiscoveryRecord& out, std::string& error )
		{
			JsonValue v;
			if( !JsonParse( text, v, error ) ) return false;
			if( !v.isObject() ) { error = "not an object"; return false; }
			AgentDiscoveryRecord r;
			r.version = static_cast<int>( v.get( "version" ).asNumber( -1 ) );
			if( r.version != AgentDiscoveryRecord::kVersion ) { error = "unsupported record version"; return false; }
			if( !ParseU64( v.get( "pid" ).asString(), r.pid ) || r.pid == 0 ) { error = "bad pid"; return false; }
			if( !ParseU64( v.get( "startStamp" ).asString(), r.startStamp ) ) { error = "bad startStamp"; return false; }
			const double port = v.get( "port" ).asNumber( -1 );
			if( !( port >= 1 && port <= 65535 ) ) { error = "bad port"; return false; }
			r.port = static_cast<unsigned short>( port );
			r.token = v.get( "token" ).asString();
			if( r.token.empty() ) { error = "missing token"; return false; }
			r.mode = v.get( "mode" ).asString();
			r.scene = v.get( "scene" ).asString();
			r.appVersion = v.get( "appVersion" ).asString();
			if( !ParseU64( v.get( "generation" ).asString(), r.generation ) ) { error = "bad generation"; return false; }
			out = r;
			return true;
		}

#ifdef _WIN32

		void ForTest_SetExpectedOwnerUid( long ) {}

		bool WriteDiscoveryRecord( const std::string&, const AgentDiscoveryRecord&, std::string& error )
		{
			error = "harness discovery records are not supported on Windows";
			return false;
		}
		bool RemoveDiscoveryRecord( const std::string&, std::uint64_t ) { return true; }
		bool DiscoveryDirectoryIsPrivate( const std::string&, std::string& why )
		{
			why = "harness discovery records are not supported on Windows";
			return false;
		}
		DiscoveryReadResult ReadDiscoveryRecordFile( const std::string&, AgentDiscoveryRecord&, std::string& why )
		{
			why = "harness discovery records are not supported on Windows";
			return DiscoveryReadResult::Insecure;
		}
		std::vector<AgentDiscoveryRecord> ListLiveDiscoveryRecords( const std::string&, std::string& notes )
		{
			notes = "harness discovery records are not supported on Windows";
			return std::vector<AgentDiscoveryRecord>();
		}

#else

		void ForTest_SetExpectedOwnerUid( long uid )
		{
			gOwnerUidOverride = uid;
		}

		bool DiscoveryDirectoryIsPrivate( const std::string& dir, std::string& why )
		{
			struct stat st;
			if( lstat( dir.c_str(), &st ) != 0 ) { why = dir + ": " + std::strerror( errno ); return false; }
			if( S_ISLNK( st.st_mode ) ) { why = dir + " is a symlink"; return false; }
			if( !S_ISDIR( st.st_mode ) ) { why = dir + " is not a directory"; return false; }
			if( st.st_uid != ExpectedOwnerUid() ) { why = dir + " is not owned by the current user"; return false; }
			if( st.st_mode & 077 ) { why = dir + " is not private (group/other permission bits set; it must be 0700)"; return false; }
			return true;
		}

		bool WriteDiscoveryRecord( const std::string& dir, const AgentDiscoveryRecord& r, std::string& error )
		{
			if( dir.empty() ) { error = "no harness record directory (HOME unset?)"; return false; }
			bool createdLeaf = false;
			if( !MakeDirs( dir, createdLeaf, error ) ) return false;

			// The final directory must be ours and private.  Only a directory
			// this call created is tightened (umask may have loosened it); an
			// existing one that is not already 0700 -- e.g. RISE_HARNESS_DIR=$HOME
			// -- is refused, never chmod-ed behind the user's back.
			{
				struct stat st;
				if( lstat( dir.c_str(), &st ) != 0 ) { error = dir + ": " + std::strerror( errno ); return false; }
				if( S_ISLNK( st.st_mode ) || !S_ISDIR( st.st_mode ) ) { error = dir + " is not a real directory"; return false; }
				if( st.st_uid != ExpectedOwnerUid() ) { error = dir + " is not owned by the current user"; return false; }
				if( ( st.st_mode & 0777 ) != 0700 ) {
					if( !createdLeaf ) {
						error = dir + " is not private (it must be 0700 and is not RISE's to change); "
						        "choose another directory or fix its permissions";
						return false;
					}
					if( chmod( dir.c_str(), 0700 ) != 0 ) {
						error = "could not make " + dir + " private: " + std::strerror( errno );
						return false;
					}
				}
			}

			std::string tmpl = JoinPath( dir, "." + std::to_string( static_cast<unsigned long long>( r.pid ) ) + ".json.XXXXXX" );
			std::vector<char> buf( tmpl.begin(), tmpl.end() );
			buf.push_back( '\0' );
			const int fd = mkstemp( buf.data() );   // created 0600, O_EXCL
			if( fd < 0 ) { error = "could not create a temp record in " + dir + ": " + std::strerror( errno ); return false; }
			const std::string tmpPath( buf.data() );
			// Mode first, before a single byte of the token exists in the file.
			bool ok = fchmod( fd, 0600 ) == 0;
			ok = ok && WriteAllFd( fd, SerializeDiscoveryRecord( r ) );
			ok = ok && fsync( fd ) == 0;
			if( close( fd ) != 0 ) ok = false;
			if( !ok ) {
				error = "could not write the record: " + std::string( std::strerror( errno ) );
				unlink( tmpPath.c_str() );
				return false;
			}
			const std::string finalPath = HarnessRecordPath( dir, r.pid );
			if( rename( tmpPath.c_str(), finalPath.c_str() ) != 0 ) {
				error = "could not publish the record: " + std::string( std::strerror( errno ) );
				unlink( tmpPath.c_str() );
				return false;
			}
			return true;
		}

		bool RemoveDiscoveryRecord( const std::string& dir, std::uint64_t pid )
		{
			if( dir.empty() ) return true;
			const std::string p = HarnessRecordPath( dir, pid );
			if( unlink( p.c_str() ) == 0 ) return true;
			return errno == ENOENT;
		}

		DiscoveryReadResult ReadDiscoveryRecordFile( const std::string& path, AgentDiscoveryRecord& out, std::string& why )
		{
			const int fd = open( path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK );
			if( fd < 0 ) {
				if( errno == ENOENT ) { why = path + ": missing"; return DiscoveryReadResult::Missing; }
				why = path + ": " + std::strerror( errno ) + " (a symlink is refused)";
				return DiscoveryReadResult::Insecure;
			}
			struct stat st;
			if( fstat( fd, &st ) != 0 || !S_ISREG( st.st_mode ) ) {
				close( fd );
				why = path + " is not a regular file";
				return DiscoveryReadResult::Insecure;
			}
			if( st.st_uid != ExpectedOwnerUid() ) {
				close( fd );
				why = path + " is not owned by the current user";
				return DiscoveryReadResult::Insecure;
			}
			if( ( st.st_mode & 07777 ) != 0600 ) {
				close( fd );
				why = path + " is not mode 0600";
				return DiscoveryReadResult::Insecure;
			}
			const dev_t fileDev = st.st_dev;
			const ino_t fileIno = st.st_ino;
			std::string text;
			const bool readOk = ReadAllFd( fd, text );
			close( fd );
			AgentDiscoveryRecord r;
			std::string perr;
			if( !readOk || !ParseDiscoveryRecord( text, r, perr ) ) {
				why = path + ": malformed record (" + perr + ")";
				return DiscoveryReadResult::Malformed;
			}
			// The record's name must match its pid: otherwise a live process's
			// pid could be copied into another file to dodge the stale sweep.
			{
				const std::size_t slash = path.find_last_of( '/' );
				const std::string leaf = ( slash == std::string::npos ) ? path : path.substr( slash + 1 );
				if( leaf != std::to_string( static_cast<unsigned long long>( r.pid ) ) + ".json" ) {
					why = path + ": file name does not match its pid";
					return DiscoveryReadResult::Malformed;
				}
			}
			// A stamp of 0 would mean "any process with this pid" to
			// ProcessAlive: never trust that.
			if( r.startStamp == 0 || !RISE::Simulation::ProcessAlive( r.pid, r.startStamp ) ) {
				// Delete only the file we judged: a recycled pid may have just
				// renamed a FRESH record over this name.
				struct stat now;
				if( lstat( path.c_str(), &now ) == 0 && now.st_dev == fileDev && now.st_ino == fileIno ) {
					unlink( path.c_str() );
				}
				why = path + ": stale (process gone or pid recycled); removed";
				return DiscoveryReadResult::Stale;
			}
			r.path = path;
			out = r;
			return DiscoveryReadResult::Ok;
		}

		std::vector<AgentDiscoveryRecord> ListLiveDiscoveryRecords( const std::string& dir, std::string& notes )
		{
			std::vector<AgentDiscoveryRecord> live;
			notes.clear();
			if( dir.empty() ) return live;
			{
				struct stat st;
				if( lstat( dir.c_str(), &st ) != 0 && errno == ENOENT ) return live;   // nothing published yet
			}
			std::string why;
			if( !DiscoveryDirectoryIsPrivate( dir, why ) ) {
				notes = "ignoring harness records: " + why;
				return live;
			}
			DIR* d = opendir( dir.c_str() );
			if( !d ) return live;
			std::vector<std::string> names;
			while( struct dirent* e = readdir( d ) ) {
				const std::string n( e->d_name );
				if( n.size() > 5 && n[0] != '.' && n.compare( n.size() - 5, 5, ".json" ) == 0 ) names.push_back( n );
			}
			closedir( d );
			for( const std::string& n : names ) {
				AgentDiscoveryRecord r;
				std::string w;
				const DiscoveryReadResult res = ReadDiscoveryRecordFile( JoinPath( dir, n ), r, w );
				if( res == DiscoveryReadResult::Ok ) live.push_back( r );
				else if( res == DiscoveryReadResult::Insecure || res == DiscoveryReadResult::Malformed ) {
					if( !notes.empty() ) notes += "; ";
					notes += w;
				}
			}
			std::sort( live.begin(), live.end(), []( const AgentDiscoveryRecord& a, const AgentDiscoveryRecord& b ) {
				return a.startStamp > b.startStamp;
			} );
			return live;
		}

#endif
	}
}
