//////////////////////////////////////////////////////////////////////
//
//  AgentDiscoveryRecord.h - doc 92 S8: the per-user file through which
//    `rise mcp` finds a running RISE window's harness endpoint.
//
//    One JSON file per hosting process, `<dir>/<pid>.json`:
//      {version, pid, startStamp, port, token, mode, scene, appVersion}
//
//    Security (doc 92 §3.5):
//      * The directory is per-user and private: created 0700, an existing
//        one we own is tightened to 0700, and one we do not own (or a
//        symlink) is refused.  A reader refuses a directory that is not
//        ours or is group- or world-writable.
//      * The file is written atomically: a mkstemp temp file in the same
//        directory, fchmod 0600 BEFORE anything is written and before the
//        rename, then rename over `<pid>.json`.  A reader opens it with
//        O_NOFOLLOW and refuses one that is not a regular file owned by
//        the current user with mode exactly 0600.
//      * The token is never logged; it lives only in this file and in the
//        hosting process.
//      * Liveness: a record is trusted only while
//        RISE::Simulation::ProcessAlive(pid, startStamp) holds, so a dead
//        process's record, or a recycled pid (another start stamp), is
//        rejected and deleted by the reader.  There is no lock file.
//      * The writer removes its record on stop.
//
//    POSIX only.  On Windows every call fails cleanly ("unsupported"),
//    matching the rest of the unmaintained Windows leg.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTDISCOVERYRECORD_
#define RISE_AGENT_AGENTDISCOVERYRECORD_

#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		struct AgentDiscoveryRecord
		{
			static const int kVersion = 1;

			int            version = kVersion;
			std::uint64_t  pid = 0;
			std::uint64_t  startStamp = 0;   //!< RISE::Simulation::ProcessStartStamp(pid)
			unsigned short port = 0;
			std::string    token;
			std::string    mode;             //!< "review" (S8); "full" arrives with S9
			std::string    scene;            //!< open scene's path; "" when none is open
			std::string    appVersion;
			std::string    path;             //!< the file it was read from (readers only; not serialized)
		};

		//! `$RISE_HARNESS_DIR` when set (tests, side-by-side builds); otherwise
		//! macOS `~/Library/Application Support/RISE/harness`, elsewhere
		//! `$XDG_STATE_HOME/rise/harness` or `~/.local/state/rise/harness`.
		//! Empty when no home directory can be found.
		std::string DefaultHarnessRecordDirectory();

		//! `<dir>/<pid>.json`.
		std::string HarnessRecordPath( const std::string& dir, std::uint64_t pid );

		std::string SerializeDiscoveryRecord( const AgentDiscoveryRecord& r );
		bool ParseDiscoveryRecord( const std::string& text, AgentDiscoveryRecord& out, std::string& error );

		//! Creates `dir` (0700) if needed and atomically writes `<dir>/<r.pid>.json`
		//! (0600).  False with `error` when the directory cannot be made private
		//! or the write fails (no partial file is left behind).
		bool WriteDiscoveryRecord( const std::string& dir, const AgentDiscoveryRecord& r, std::string& error );

		//! Removes `<dir>/<pid>.json`; true when it is gone afterwards.
		bool RemoveDiscoveryRecord( const std::string& dir, std::uint64_t pid );

		//! True when `dir` is a real directory (not a symlink) owned by the
		//! current user and neither group- nor world-writable.
		bool DiscoveryDirectoryIsPrivate( const std::string& dir, std::string& why );

		enum class DiscoveryReadResult
		{
			Ok,
			Missing,     //!< no such file
			Insecure,    //!< not a regular file, not ours, mode not 0600, or a symlink
			Malformed,   //!< unparseable, wrong version, or missing fields
			Stale        //!< the process is gone or the pid was recycled (file deleted)
		};

		//! Reads one record file with every check above, including liveness.
		//! A Stale record is deleted.  Does NOT check the directory (callers
		//! that enumerate do it once; see ListLiveDiscoveryRecords).
		DiscoveryReadResult ReadDiscoveryRecordFile( const std::string& path, AgentDiscoveryRecord& out, std::string& why );

		//! Every live record in `dir`, newest process first (by start stamp).
		//! Stale ones are deleted; insecure or malformed ones are skipped with a
		//! note in `notes`.  An insecure directory yields nothing and a note.
		std::vector<AgentDiscoveryRecord> ListLiveDiscoveryRecords( const std::string& dir, std::string& notes );

		//! Test seam: the uid every ownership check expects (-1 = geteuid()).
		//! Lets a test see its own files as another user's without root.
		void ForTest_SetExpectedOwnerUid( long uid );
	}
}

#endif
