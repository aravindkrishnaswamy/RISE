//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJail.h - the project-root jail for files an external
//    harness names (doc 92 S7, the write half; doc 93 P3, the read half),
//    and the output-path containment rule for scene-named write
//    locations (docs/agentic-redesign/92-external-harness-surface.md
//    §3.4, F18).
//
//    TWO pieces, one file, because they answer the same question --
//    "may an external harness touch a file HERE?" -- for the two ways a
//    location is named:
//
//    1. ProjectRootJail: a write a VERB performs itself (save_scene,
//       copyTo, a production render's result; S10/S11).  Paths are
//       RELATIVE to the root and resolved WITHOUT the kernel's path walk:
//       one openat(O_NOFOLLOW | O_DIRECTORY) per component, each fstat'd
//       to stay on the root's device, so no symlink anywhere below the
//       root -- planted before the call or swapped in during it -- can
//       redirect the write.  New files are created O_CREAT | O_EXCL |
//       O_NOFOLLOW (never an overwrite, never through a leaf symlink,
//       never into an existing hard link).  The only overwrite is of a
//       file this jail CREATED or explicitly ADOPTED (the open scene),
//       identified by (st_dev, st_ino) -- not by name, so a case- or
//       normalization-variant spelling on APFS reaches the same identity
//       and nothing else -- and it is done by an O_EXCL temporary plus
//       renameat, which replaces the directory ENTRY: a leaf swapped to a
//       symlink or a hard link to an outside file is replaced, never
//       written through.  A leaf with st_nlink != 1 is refused outright.
//
//       ROOT CANONICALISATION RULE.  The root's OWN spelling may pass
//       through symlinks (e.g. macOS /tmp -> /private/tmp, or a project
//       folder the user reached through a link): the user designated it.
//       It is resolved exactly ONCE, by Open, into an open directory
//       descriptor; every later operation is relative to that descriptor,
//       so re-pointing the root's symlink after Open does not move the
//       jail.  Below the root nothing may be a symlink.  CanonicalRoot()
//       reports the resolved path for messages.
//
//       A jail lives for one call, a session for hours.  So a session PINS
//       its root when it is armed (PinRoot: the resolved path, device and
//       inode) and opens every jail with Open( pin ), which refuses when
//       that path no longer leads to that directory -- renamed away and
//       replaced by a symlink or by another directory (doc 93 P3 review).
//
//       READ HALF (doc 93 P3): ReadFileBytes, for an image a harness
//       names by path.  The same walk, then ONE openat(O_NOFOLLOW |
//       O_NONBLOCK) of the leaf; every check (a regular file, singly
//       linked, on the root's device, within the byte cap) is an fstat of
//       that descriptor and the bytes come from it, so nothing swapped in
//       afterwards can be read and a FIFO can neither block nor be read.
//       An absolute path is accepted only when it spells CanonicalRoot()
//       as its prefix; any other is refused WITHOUT touching the disk, in
//       one wording, so a refusal never tells whether a file outside the
//       root exists.
//
//       POSIX only.  On Windows (unmaintained) every operation refuses.
//
//    2. Output-path containment (CheckOutputPathDelta): a write location
//       named in SCENE TEXT by a parameter carrying the descriptor flag
//       ParameterDescriptor::outputPath (ChunkDescriptor.h).  It cannot be
//       jailed at write time (the renderer / rise-sim worker opens it by
//       path), so it is policed at COMMIT time, as a DELTA over the FULL
//       re-parsed candidate document (so neither half of a comment pair
//       can be planted in one edit and closed by another): every flagged
//       value must either be acceptable as NEW -- it resolves strictly
//       inside <root>/rendered or <root>/caches, and a cache directory is
//       new, empty or already a RISE cache (WhyOutputPathUncontained) -- or
//       already be authored: present, identical and on the same chunk, in
//       the head or in the baseline the session armed with, and no more
//       often than there.  A user-authored path stays editable and can be
//       restored; nothing new can land outside RISE's own subdirectories.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_PROJECTROOTJAIL_
#define RISE_AGENT_PROJECTROOTJAIL_

#include "../Parsers/ChunkDescriptor.h"   // OutputPathBase
#include "../Interfaces/IJobPriv.h"        // ICstCommitVeto

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace RISE
{
	namespace Cst { struct Document; }

	namespace Agent
	{
		//! A move-only owned file descriptor (-1 = none).
		class JailFd
		{
		public:
			JailFd() : mFd( -1 ) {}
			explicit JailFd( int fd ) : mFd( fd ) {}
			JailFd( JailFd&& o ) : mFd( o.mFd ) { o.mFd = -1; }
			JailFd& operator=( JailFd&& o );
			~JailFd();
			int  Get() const { return mFd; }
			bool Valid() const { return mFd >= 0; }
		private:
			JailFd( const JailFd& );               // deleted
			JailFd& operator=( const JailFd& );    // deleted
			int mFd;
		};

		//! A resolved write target: the open parent directory and the leaf
		//! name inside it.  Always use the *at() calls against `dir`.
		struct JailTarget
		{
			JailFd      dir;
			std::string leaf;
		};

		//! A project root by identity.  Unset until PinRoot or Pin() fills it.
		struct JailRootPin
		{
			std::string   path;             //!< resolved, absolute
			std::uint64_t dev = 0, ino = 0;
			bool IsSet() const { return !path.empty(); }
		};

		//! Why ProjectRootJail::ReadFileBytes refused.  A category, never file content.
		enum class JailReadStatus
		{
			Ok,
			BadPath,       //!< lexically refused (empty, `~`, `..`, a backslash, NUL, over-long)
			OutsideRoot,   //!< an absolute path not under the root (never looked at)
			NotFound,
			SymbolicLink,  //!< a component or the leaf is one
			NotAFile,      //!< a directory, FIFO, socket or device
			HardLinked,    //!< more than one hard link: it may be shared with a file outside the root
			TooLarge,
			Unreadable     //!< permission, I/O error, another volume
		};
		//! The stable wire spelling ("ok", "bad_path", "outside_root", ...).
		const char* JailReadStatusName( JailReadStatus s );

		class ProjectRootJail
		{
		public:
			//! Open the jail on `root`, an ABSOLUTE path to an existing
			//! directory (see the canonicalisation rule above).  Null and
			//! `error` set on failure.
			static std::unique_ptr<ProjectRootJail> Open( const std::string& root, std::string& error );
			//! Open the jail on a pinned root, or refuse when `pin` is unset or
			//! its path no longer resolves to the pinned directory.
			static std::unique_ptr<ProjectRootJail> Open( const JailRootPin& pin, std::string& error );
			//! The identity of `root` now; unset (with `error`) when it cannot
			//! be opened.
			static JailRootPin PinRoot( const std::string& root, std::string& error );
			//! This jail's root as a pin.
			JailRootPin Pin() const;
			~ProjectRootJail();

			//! The root as resolved by Open (for messages).
			const std::string& CanonicalRoot() const { return mCanonicalRoot; }

			//! The lexical gate every operation applies first: `rel` is
			//! non-empty, relative, has no `\`, NUL, empty, `.` or `..`
			//! component and does not start with `~`.  "" or the reason.
			static std::string ValidateRelativePath( const std::string& rel );

			//! Walk to `rel`'s parent (which must exist) and check that the
			//! leaf does NOT exist and carries one of `extensions`
			//! (case-insensitive, each spelled with its dot, e.g. ".png").
			//! The caller creates with openat(dir, leaf, O_CREAT|O_EXCL|
			//! O_NOFOLLOW) -- or uses CreateNewFile, which does exactly that.
			bool OpenForCreate( const std::string& rel, const std::vector<std::string>& extensions,
			                    JailTarget& out, std::string& error ) const;

			//! Walk to `rel` and check that it is a regular, singly linked
			//! file on the root's device that this jail created or adopted.
			bool OpenOwnForReplace( const std::string& rel, JailTarget& out, std::string& error ) const;

			//! Create every missing directory of `rel` (all of it is a
			//! directory path), refusing any existing component that is not
			//! a real directory on the root's device.
			bool MkdirsUnder( const std::string& rel, std::string& error ) const;

			//! O_EXCL-create `rel` with `bytes` (0644 before umask) and record
			//! it as this jail's own.  Refuses an existing leaf of any kind.
			bool CreateNewFile( const std::string& rel, const std::vector<std::string>& extensions,
			                    const std::string& bytes, std::string& error );

			//! Atomically replace an OWN file: O_EXCL temporary beside it,
			//! fsync, renameat over the entry.  The new inode becomes own.
			bool ReplaceOwnFile( const std::string& rel, const std::string& bytes, std::string& error );

			//! Mark an EXISTING file as own (the open scene, so save_scene{}
			//! may overwrite it).  It must pass the same walk and checks as
			//! OpenOwnForReplace minus the ownership test.
			bool AdoptOwnFile( const std::string& rel, std::string& error );

			//! Doc 92 S10: what sits at `rel` (lstat semantics: a symlink is
			//! reported, never followed).  A MISSING intermediate directory is
			//! not an error: `parentMissing` is set (and `exists` false); any
			//! other walk failure (a symlinked or non-directory component,
			//! another device) is false + `error`.
			struct LeafInfo
			{
				bool          parentMissing = false;
				bool          exists        = false;
				bool          regular       = false;   //!< a regular file
				std::uint64_t dev = 0, ino = 0, nlink = 0;
			};
			bool LeafStat( const std::string& rel, LeafInfo& info, std::string& error ) const;

			//! Doc 92 S10 fix round: create `rel` (its parent must exist) with
			//! `bytes` ATOMICALLY and exclusively: an O_EXCL|O_NOFOLLOW
			//! temporary beside it, fsync'd, then published by an EXCLUSIVE
			//! rename (renameatx_np RENAME_EXCL on macOS, linkat elsewhere), so
			//! a crash never leaves a partial file at `rel` and an entry
			//! already there (of any kind, or a case variant on a case-
			//! insensitive volume) is never replaced: false with `existed`
			//! set.  On success the new file is recorded as own and its
			//! (dev, ino) returned.
			bool CreateNewFileAtomic( const std::string& rel, const std::vector<std::string>& extensions,
			                          const std::string& bytes, bool& existed,
			                          std::uint64_t& dev, std::uint64_t& ino, std::string& error );

			//! The longest path ReadFileBytes accepts.
			static constexpr std::size_t kMaxReadPathBytes = 1024;

			//! Doc 93 P3: read the regular file at `path` (root-relative, or
			//! absolute under CanonicalRoot()) into `bytes`.  A file larger
			//! than `maxBytes` is refused from its fstat size, before a byte
			//! is read; one that grows while being read is refused too.  See
			//! the header's READ HALF.  On any refusal `bytes` is empty and
			//! `error` is a sentence for the caller.
			JailReadStatus ReadFileBytes( const std::string& path, std::size_t maxBytes,
			                              std::string& bytes, std::string& error ) const;
			//! Test seam: run between ReadFileBytes' checks and its first read
			//! (null = nothing), so a test can grow or replace the file there.
			static void ForTest_SetBeforeRead( void (*fn)() );

		private:
			ProjectRootJail() {}
			ProjectRootJail( const ProjectRootJail& );             // deleted
			ProjectRootJail& operator=( const ProjectRootJail& );  // deleted

			//! Walk `components` (all directories) from the root; `create`
			//! makes missing ones.  Returns the open last directory.
			bool WalkDirectories_( const std::vector<std::string>& components, bool create,
			                       JailFd& out, std::string& error, int* failErrno = nullptr ) const;
			//! Validate `rel`, split it, walk to the parent.
			bool WalkToParent_( const std::string& rel, JailTarget& out, std::string& error ) const;
			//! fstatat(leaf, AT_SYMLINK_NOFOLLOW) checks shared by replace/adopt.
			bool CheckReplaceableLeaf_( const JailTarget& t, std::uint64_t& dev, std::uint64_t& ino,
			                            std::string& error ) const;

			JailFd                                              mRoot;
			std::uint64_t                                       mRootDev = 0;
			std::uint64_t                                       mRootIno = 0;
			std::string                                         mCanonicalRoot;
			std::set< std::pair<std::uint64_t, std::uint64_t> > mOwn;   //!< (st_dev, st_ino)
		};

		//==================================================================
		// Output-path containment (scene-named write locations).
		//==================================================================

		//! The RISE-designated subdirectories of the project root that a NEW
		//! harness-authored output value must land strictly inside (doc 92
		//! §3.4): renders and radiometric bands under `rendered/`, simulation
		//! caches under `caches/`.
		extern const char* const kOutputPathRenderedSubdir;   //!< "rendered"
		extern const char* const kOutputPathCachesSubdir;     //!< "caches"

		//! One flagged parameter occurrence in a document.  EVERY occurrence
		//! is collected (a chunk may spell `cache` twice and the derive's
		//! bag keeps the LAST), keyed by the chunk's keyword and its LAST
		//! `name` value -- the same last-wins rule the derive applies.
		struct OutputPathValue
		{
			std::string    keyword;
			std::string    name;
			std::string    param;
			std::string    value;     //!< exactly the derive's value: the param's tokens joined by one space
			OutputPathBase base = OutputPathBase::None;
		};

		//! Where values land.  Every path absolute and canonical; empty =
		//! unknown (and a value whose base is unknown is NOT contained).
		struct OutputPathContext
		{
			std::string root;                 //!< the project root (default: the scene's directory)
			std::string sceneDirectory;       //!< what a relative simulation `cache` is joined to
			std::string workingDirectory;     //!< the process cwd (messages only: a cwd-relative value is never accepted)
			//! The prefix FileRasterizerOutput puts in front of a RELATIVE
			//! `pattern` (Rendering/FileRasterizerOutput.h's
			//! ResolveFileOutputPattern -- the writer's own resolver), and
			//! whether that leaves the result relative to the cwd.
			std::string patternPrefix;
			bool        patternPrefixIsCwd = true;
		};

		//! Every flagged value in `doc`, document order.
		std::vector<OutputPathValue> CollectOutputPathValues( const RISE::Cst::Document& doc );

		//! Same, for loose chunk text.
		std::vector<OutputPathValue> CollectOutputPathValuesInText( const std::string& text );

		//! The identity a value is matched on: keyword, name, param, value.
		std::string OutputPathValueKey( const OutputPathValue& v );

		//! How many times each key occurs.  A multiset, so an UNNAMED chunk
		//! (every `file_rasterizeroutput` keys on name "") cannot reuse a
		//! user's absolute pattern on an ADDED chunk: the count would grow.
		typedef std::map<std::string, int> OutputPathKeyCounts;
		OutputPathKeyCounts OutputPathValueKeyCounts( const std::vector<OutputPathValue>& values );

		//! Per key, the larger of the two counts (head vs armed baseline).
		OutputPathKeyCounts MaxOutputPathKeyCounts( const OutputPathKeyCounts& a, const OutputPathKeyCounts& b );

		//! Is `ancestor` (absolute, normalised) `path` itself or a directory
		//! above it?  Component-wise and CASE-SENSITIVE: a case variant is
		//! refused (fail closed), never mistaken for containment.
		bool PathIsWithin( const std::string& path, const std::string& ancestor );

		//! Doc 94 root approval: is the directory `pin` (by device and inode, whatever spelling its path has:
		//! a macOS firmlink such as /System/Volumes/Data/Users is /Users) `path` itself or a directory above
		//! it?  `path` is absolute and lexically normal; its missing tail is allowed (a folder new_scene will
		//! make).  `rel` is `path` below the pin ("" = the pin itself).  POSIX; false on Windows.
		//! The walk uses stat (it FOLLOWS symlinks), so its answer is advisory: open `rel` only through
		//! the pinned jail (pinned fd, O_NOFOLLOW per component), never by the original `path`.
		bool RelativeToPinByIdentity( const std::string& path, const JailRootPin& pin, std::string& rel );

		//! Resolve `v` to the absolute, canonical location the writer will
		//! use ("" + `outResolved` set), or say why it cannot be accepted:
		//! `~`, a drive, a `..` component, a cwd-relative value, or an
		//! unknown base.  Absolute values are used as written; a relative
		//! `cache` is joined to the scene directory; a relative `pattern` is
		//! the writer's prefix + pattern by STRING concatenation, exactly as
		//! FileRasterizerOutput writes it.
		std::string ResolveOutputPathValue( const OutputPathValue& v, const OutputPathContext& ctx,
		                                    std::string& outResolved );

		//! "" when a NEW value `v` is acceptable, else why not: it must
		//! resolve STRICTLY inside <root>/rendered (pattern, prefixes) or
		//! <root>/caches (cache) -- checked on the raw value AND on it with
		//! surrounding quotes stripped -- and a `cache` directory must not
		//! exist yet, be empty, or already hold a RISE `manifest.cbor` (the
		//! bake's side-output and checkpoint clean-up then only ever touch a
		//! RISE cache).
		//! `requireFreshCache` (default true) applies the cache-directory
		//! STATE rule (new or empty); doc 92 S10's save-time check passes
		//! false: a cache the session introduced (and vetted) may since have
		//! been baked into, and saving the document changes nothing about it.
		std::string WhyOutputPathUncontained( const OutputPathValue& v, const OutputPathContext& ctx,
		                                      bool requireFreshCache = true );

		//! THE DELTA.  "" when every value in `candidate` is acceptable
		//! (WhyOutputPathUncontained) or its key is already authored --
		//! `allowed` holds, per key, how many times the head or the armed
		//! baseline carries it, and the candidate may not carry it MORE
		//! often.  Otherwise a refusal naming the chunk, the parameter, the
		//! value and the rule.
		std::string CheckOutputPathDelta( const std::vector<OutputPathValue>& candidate,
		                                  const OutputPathKeyCounts& allowed,
		                                  const OutputPathContext& ctx,
		                                  bool requireFreshCache = true );

		//! The parameter names that carry the flag on any chunk.
		const std::set<std::string>& OutputPathParameterNames();

		//! Doc 92 S7 round 3: an IMMUTABLE armed context -- root, scene directory, cwd and the armed
		//! baseline counts -- and the policy over it, as a commit veto.  An armed AgentSession builds one
		//! when it arms and installs it around its own commits; every proposal it stages carries a
		//! shared reference, which SceneEditController::ResolveProposal installs around the approved
		//! commit -- so the check still runs at approval, against the context the proposal was staged
		//! under, even after the proposing session (or harness) is gone.  Thread-safe (read-only).
		class OutputPathCommitVeto : public ICstCommitVeto
		{
		public:
			OutputPathCommitVeto( const OutputPathContext& armed, const OutputPathKeyCounts& baseline );
			//! Doc 92 S9 (S7 security check P2): also PIN the document identity it was armed on --
			//! `identityDirectory` is CanonicalSceneIdentityDirectory( the Job's load-identity path ) at arming
			//! ("" when the Job had none).  A Job then refuses any commit under this veto once its identity has
			//! moved to another directory: a proposal staged before a Save-As is never approved against the new
			//! directory its relative `cache` would now bake into.
			OutputPathCommitVeto( const OutputPathContext& armed, const OutputPathKeyCounts& baseline,
			                      const std::string& identityDirectory );
			bool PinnedIdentityDirectory( std::string& dir ) const override;
			//! "" when retaining `candidate` (judged as a TREE and as its re-parse) in place of `head`
			//! keeps every flagged value authored or acceptable as new; otherwise the refusal.
			std::string Check( const RISE::Cst::Document& head, const RISE::Cst::Document& candidate ) const;
			std::string VetoCstCommit( const RISE::Cst::Document& head, const RISE::Cst::Document& candidate ) const override
			{
				return Check( head, candidate );
			}
			//! Doc 92 S10: "" when `document` -- the exact Document a save is about
			//! to write -- carries only output locations this armed context VETTED:
			//! each flagged value is in the armed BASELINE (what the user's scene
			//! carried when the session armed; no more often than there) or lies
			//! strictly inside <root>/rendered or <root>/caches (location only: a
			//! cache it introduced may have been baked into since).  Judged as a
			//! TREE and as its re-parse, like Check.  Unlike Check, the live head
			//! is NOT an allowance: a value that reached the head without this
			//! session's veto (a user edit in the GUI, another session) is not
			//! written by a harness save; the user saves it themselves.
			//!
			//! `writtenSceneDirectory` (fix round, P3-2): the directory of the FILE being written when it
			//! is not the armed scene's (a copyTo elsewhere).  A scene-directory-relative value (a
			//! relative simulation `cache`) then resolves somewhere new when the copy is loaded or baked,
			//! so each such value is judged again as NEW against that directory (inside <root>/caches,
			//! and a directory that does not exist yet or is empty), and a BASELINE one -- the user's,
			//! whose meaning would silently change -- is refused outright.  "" or the armed scene
			//! directory = no re-resolution.
			std::string CheckForSave( const RISE::Cst::Document& document,
			                          const std::string& writtenSceneDirectory = std::string() ) const;
			//! The armed context with the file-output pattern prefix read NOW from the writer's own
			//! resolver (Rendering/FileRasterizerOutput.h ResolveFileOutputPattern).
			OutputPathContext ContextNow() const;
			const OutputPathContext&   Armed() const    { return mArmed; }
			const OutputPathKeyCounts& Baseline() const { return mBaseline; }
		private:
			const OutputPathContext   mArmed;
			const OutputPathKeyCounts mBaseline;
			const bool                mPinsIdentity;
			const std::string         mIdentityDirectory;
		};
	}
}

#endif
