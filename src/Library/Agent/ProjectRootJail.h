//////////////////////////////////////////////////////////////////////
//
//  ProjectRootJail.h - doc 92 S7: the WRITE half of the project-root
//    jail, and the output-path containment rule for scene-named write
//    locations (docs/agentic-redesign/92-external-harness-surface.md
//    §3.4, F18).
//
//    TWO pieces, one file, because they answer the same question --
//    "may an external harness cause a write HERE?" -- for the two ways a
//    write location is named:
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
//       POSIX only.  On Windows (unmaintained) every operation refuses.
//
//    2. Output-path containment (CheckOutputPathDelta): a write location
//       named in SCENE TEXT by a parameter carrying the descriptor flag
//       ParameterDescriptor::outputPath (ChunkDescriptor.h).  It cannot be
//       jailed at write time (the renderer / rise-sim worker opens it by
//       path), so it is policed at COMMIT time, as a DELTA: every flagged
//       value in the candidate document must either be CONTAINED (see
//       WhyOutputPathUncontained) or already be present, identical and on
//       the same chunk, in the head or in the baseline the session armed
//       with (what the user had authored) -- so a user-authored absolute
//       path stays editable and can be restored, and nothing NEW escapes.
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

#include <cstdint>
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

		class ProjectRootJail
		{
		public:
			//! Open the jail on `root`, an ABSOLUTE path to an existing
			//! directory (see the canonicalisation rule above).  Null and
			//! `error` set on failure.
			static std::unique_ptr<ProjectRootJail> Open( const std::string& root, std::string& error );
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

		private:
			ProjectRootJail() {}
			ProjectRootJail( const ProjectRootJail& );             // deleted
			ProjectRootJail& operator=( const ProjectRootJail& );  // deleted

			//! Walk `components` (all directories) from the root; `create`
			//! makes missing ones.  Returns the open last directory.
			bool WalkDirectories_( const std::vector<std::string>& components, bool create,
			                       JailFd& out, std::string& error ) const;
			//! Validate `rel`, split it, walk to the parent.
			bool WalkToParent_( const std::string& rel, JailTarget& out, std::string& error ) const;
			//! fstatat(leaf, AT_SYMLINK_NOFOLLOW) checks shared by replace/adopt.
			bool CheckReplaceableLeaf_( const JailTarget& t, std::uint64_t& dev, std::uint64_t& ino,
			                            std::string& error ) const;

			JailFd                                              mRoot;
			std::uint64_t                                       mRootDev = 0;
			std::string                                         mCanonicalRoot;
			std::set< std::pair<std::uint64_t, std::uint64_t> > mOwn;   //!< (st_dev, st_ino)
		};

		//==================================================================
		// Output-path containment (scene-named write locations).
		//==================================================================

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

		//! Where relative values land, captured when containment is armed.
		//! Every path absolute and normalised; empty = unknown (and a value
		//! whose base is unknown is NOT contained).
		struct OutputPathContext
		{
			std::string root;               //!< the project root (default: the scene's directory)
			std::string sceneDirectory;     //!< what a simulation `cache` is relative to
			std::string workingDirectory;   //!< the process cwd (hyperspectral prefixes)
		};

		//! Every flagged value in `doc`, document order.
		std::vector<OutputPathValue> CollectOutputPathValues( const RISE::Cst::Document& doc );

		//! Same, for loose chunk text (an insert's payload).
		std::vector<OutputPathValue> CollectOutputPathValuesInText( const std::string& text );

		//! The identity a value is matched on: keyword, name, param, value.
		std::string OutputPathValueKey( const OutputPathValue& v );

		//! The keys of `values`.
		std::set<std::string> OutputPathValueKeys( const std::vector<OutputPathValue>& values );

		//! Is `ancestor` (absolute, normalised) `path` itself or a directory
		//! above it?  Component-wise and CASE-SENSITIVE: a case variant is
		//! refused (fail closed), never mistaken for containment.
		bool PathIsWithin( const std::string& path, const std::string& ancestor );

		//! "" when `v` is contained, else why not.  Contained means: not
		//! absolute (`/`, `\`, a drive letter), not home-relative (`~`),
		//! no `..` component -- each checked on the raw value AND on it
		//! with surrounding quotes stripped -- and the base it is relative
		//! to lies inside the root (OutputFolder is the user's configured
		//! output base, which doc 92 §3.4 accepts as in bounds).
		std::string WhyOutputPathUncontained( const OutputPathValue& v, const OutputPathContext& ctx );

		//! THE DELTA.  "" when every value in `candidate` is contained or its
		//! key is in `allowedKeys` (the head's keys plus the armed baseline's);
		//! otherwise a refusal naming the chunk, the parameter, the value and
		//! the rule.
		std::string CheckOutputPathDelta( const std::vector<OutputPathValue>& candidate,
		                                  const std::set<std::string>& allowedKeys,
		                                  const OutputPathContext& ctx );

		//! The parameter names that carry the flag on any chunk (a cheap
		//! pre-filter for patches).
		const std::set<std::string>& OutputPathParameterNames();
	}
}

#endif
