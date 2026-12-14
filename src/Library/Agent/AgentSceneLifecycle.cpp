//////////////////////////////////////////////////////////////////////
//
//  AgentSceneLifecycle.cpp - doc 92 S10: the scene lifecycle verbs
//    save_scene and new_scene (AgentSession::SaveScene / NewScene /
//    CreateFromStarter), the first users of ProjectRootJail's WRITE
//    half (docs/agentic-redesign/92-external-harness-surface.md §3.4,
//    S10).
//
//    WHAT A SAVE WRITES.  Always the head Document this call snapshots
//    (SceneEditController::CopyAgentHeadDocument with a live GUI, the
//    Job's own copy headless) -- never caller-supplied text; neither
//    verb takes any.  Before anything is written that exact Document is
//    judged by OutputPathCommitVeto::CheckForSave: every flagged output
//    location must be one the user's scene carried when the session
//    armed, or lie inside <root>/rendered or <root>/caches.  Every agent
//    commit of an armed session already passed the commit veto, so for a
//    harness-only history this re-check is redundant by construction; it
//    is what stops a value that reached the head WITHOUT this session's
//    veto (a user's GUI edit, an unarmed session sharing the Job) from
//    being written to disk by the harness, where a later bake or render
//    would act on it.  The in-place GUI save then passes the judged head
//    version to RequestSave(path, &expected), which refuses (conflict)
//    if the head moved in between, so the bytes written are the bytes
//    judged.
//
//    WHERE.  In place: the open scene file (the only file the harness may
//    overwrite, §3.4), through the existing leased, identity-guarded
//    SaveEngine -- the GUI via RequestSave, headless directly.  copyTo: a
//    NEW file under the project root through ProjectRootJail (relative
//    path, openat(O_NOFOLLOW) per component, `.RISEscene` only) and the
//    SaveEngine dirfd overload (an O_EXCL temporary published by an
//    EXCLUSIVE rename, so an existing entry -- file, symlink, hard link --
//    is never replaced).  copyTo never calls RequestSave, which would
//    re-root the window and clear its dirty state (F13, §6 ruling 3).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentSession.h"
#include "ProjectRootJail.h"

#include "../Cst/Cst.h"
#include "../Interfaces/IJobPriv.h"
#include "../SceneEditor/FileIdentity.h"
#include "../SceneEditor/SaveEngine.h"
#include "../SceneEditor/SceneEditController.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

namespace RISE
{
	namespace Agent
	{
		namespace
		{
			const char* const kSceneExtension = ".RISEscene";
			const char* const kBackupExtension = ".harness-bak";

			//! Byte-identical to scenes/Templates/empty_starter.RISEscene
			//! (AgentSaveSceneTest pins it).
			const char* const kEmptyStarter =
				"RISE ASCII SCENE 7\n"
				"#############################################################################\n"
				"#                          RISE Ascii Scene File                            #\n"
				"#                                                                           #\n"
				"#   File:           empty_starter.RISEscene                                 #\n"
				"#   Description:    The agent-path starter scene.  Loaded (from the app    #\n"
				"#                   bundle / build-output copy) when the user creates a    #\n"
				"#                   scene from a prompt on the start screen.  Deliberately #\n"
				"#                   the STRUCTURAL MINIMUM for a loadable scene: shader,   #\n"
				"#                   rasterizer, film, camera -- ZERO objects, lights, or   #\n"
				"#                   environment.  It renders black by design (start-screen #\n"
				"#                   spec decision 2, 2026-07-15); the agent constructs     #\n"
				"#                   everything.  Do NOT add scaffold geometry here -- the  #\n"
				"#                   agent harness owns empty-scene competence.             #\n"
				"#                                                                           #\n"
				"#                   Canonical copy: scenes/Templates/empty_starter         #\n"
				"#                   .RISEscene (this file).  The GUI builds copy it into   #\n"
				"#                   their resources; a test asserts the copies stay        #\n"
				"#                   identical.  See docs/gui/START_SCREEN.md.              #\n"
				"#   Author:         Aravind Krishnaswamy                                    #\n"
				"#                                                                           #\n"
				"#############################################################################\n"
				"\n"
				"standard_shader\n"
				"{\n"
				"\tname\t\t\t\tglobal\n"
				"\tshaderop\t\t\tDefaultPathTracing\n"
				"}\n"
				"\n"
				"pathtracing_pel_rasterizer\n"
				"{\n"
				"\tsamples\t\t\t\t16\n"
				"\tpixel_filter\t\tbox\n"
				"}\n"
				"\n"
				"film\n"
				"{\n"
				"\twidth\t\t\t\t800\n"
				"\theight\t\t\t\t600\n"
				"}\n"
				"\n"
				"pinhole_camera\n"
				"{\n"
				"\tlocation\t\t\t0 1 5\n"
				"\tlookat\t\t\t\t0 0 0\n"
				"\tup\t\t\t\t\t0 1 0\n"
				"\tfov\t\t\t\t\t45.0\n"
				"}\n";

			//! Read ALL of `path` or report failure (final polish, item 3): a read error partway
			//! through, a short read, or a file that grew while it was read is a failure, never a
			//! truncated `out` -- the in-place save backs up exactly these bytes.
			bool ReadWholeFile_( const std::string& path, std::string& out )
			{
				out.clear();
				std::ifstream in( path.c_str(), std::ios::binary );
				if( !in ) return false;
				in.seekg( 0, std::ios::end );
				const std::streamoff size = in.tellg();
				if( size < 0 || in.bad() ) return false;
				in.seekg( 0, std::ios::beg );
				std::string buf( static_cast<std::size_t>( size ), '\0' );
				if( size > 0 ) in.read( &buf[0], static_cast<std::streamsize>( size ) );
				if( in.bad() || in.gcount() != static_cast<std::streamsize>( size ) ) return false;
				if( in.peek() != std::ifstream::traits_type::eof() || in.bad() ) return false;   // grew while read
				out.swap( buf );
				return true;
			}

			std::string Canonical_( const std::string& p )
			{
				if( p.empty() ) return std::string();
				std::error_code ec;
				const std::filesystem::path a = std::filesystem::absolute( p, ec );
				if( ec ) return std::string();
				const std::filesystem::path c = std::filesystem::weakly_canonical( a, ec );
				std::string out = ( ec ? a.lexically_normal() : c ).string();
				while( out.size() > 1 && out.back() == '/' ) out.pop_back();
				return out;
			}

			bool EndsWithNoCase_( const std::string& s, const std::string& suffix )
			{
				if( s.size() < suffix.size() ) return false;
				for( std::size_t i = 0; i < suffix.size(); ++i ) {
					const char a = static_cast<char>( std::tolower( static_cast<unsigned char>( s[s.size() - suffix.size() + i] ) ) );
					const char b = static_cast<char>( std::tolower( static_cast<unsigned char>( suffix[i] ) ) );
					if( a != b ) return false;
				}
				return true;
			}

			//! The directory part of a jail-relative path ("" for a bare leaf).
			std::string RelParent_( const std::string& rel )
			{
				const std::size_t slash = rel.rfind( '/' );
				return slash == std::string::npos ? std::string() : rel.substr( 0, slash );
			}

			bool ContainsNoCase_( const std::string& s, const std::string& needle )
			{
				if( needle.empty() || s.size() < needle.size() ) return false;
				for( std::size_t i = 0; i + needle.size() <= s.size(); ++i ) {
					bool match = true;
					for( std::size_t k = 0; k < needle.size() && match; ++k )
						match = std::tolower( static_cast<unsigned char>( s[i + k] ) ) ==
						        std::tolower( static_cast<unsigned char>( needle[k] ) );
					if( match ) return true;
				}
				return false;
			}

			//! The lexical rules for a path a lifecycle verb CREATES (copyTo, new_scene, `--new`), all
			//! checked before anything touches the disk:
			//!   * ProjectRootJail's own gate (relative, no `.`/`..`/empty component, no `~`, no `\`);
			//!   * the leaf is a `.RISEscene`;
			//!   * every byte is ASCII (final polish, item 1): APFS folds case by Unicode rules -- a
			//!     Kelvin sign `K` matches `k`, a long `ſ` matches `s`, and NFD spellings match their
			//!     composed forms -- so an ASCII-only case-insensitive check cannot see a non-ASCII name
			//!     that collides on disk with a reserved one.  A harness creates ASCII names only;
			//!   * no component starts with `.` (`.git/`, `.claude/`, dotfiles);
			//!   * no component contains `.harness-bak`, case-insensitively -- the in-place save's backup
			//!     names belong to it alone (fix round P1: a directory squatting `<scene>.harness-bak`
			//!     once suppressed the backup);
			//!   * no DIRECTORY component ends in an output extension (`.png`, `.exr`, `.tga`, `.hdr`,
			//!     `.tif`, `.tiff`, `.RISEscene`), so a created directory cannot squat a render's or a
			//!     scene's file name.
			std::string WhyBadNewScenePath_( const std::string& rel )
			{
				const std::string why = ProjectRootJail::ValidateRelativePath( rel );
				if( !why.empty() ) return "`" + rel + "`: " + why;
				if( !EndsWithNoCase_( rel, kSceneExtension ) || rel.size() <= std::string( kSceneExtension ).size() ||
				    rel[rel.size() - std::string( kSceneExtension ).size() - 1] == '/' )
					return "`" + rel + "` must name a .RISEscene file";
				for( const char ch : rel )
					if( static_cast<unsigned char>( ch ) >= 0x80 )
						return "`" + rel + "`: only ASCII names are created (a non-ASCII name can collide, by the volume's "
						       "Unicode case and normalization folding, with a name that is reserved)";
				static const char* const kOutputExtensions[] = { ".png", ".exr", ".tga", ".hdr", ".tif", ".tiff", ".RISEscene" };
				std::size_t start = 0;
				while( start <= rel.size() ) {
					const std::size_t slash = rel.find( '/', start );
					const bool leaf = ( slash == std::string::npos );
					const std::string c = rel.substr( start, leaf ? std::string::npos : slash - start );
					if( !c.empty() && c[0] == '.' )
						return "`" + rel + "`: the component `" + c + "` starts with `.`; hidden files and directories are not created";
					if( ContainsNoCase_( c, kBackupExtension ) )
						return "`" + rel + "`: `" + c + "` uses the reserved `" + kBackupExtension + "` name (the in-place save's backups)";
					if( !leaf )
						for( const char* ext : kOutputExtensions )
							if( EndsWithNoCase_( c, ext ) )
								return "`" + rel + "`: the directory `" + c + "` would be named like an output file (`" + ext + "`)";
					if( leaf ) break;
					start = slash + 1;
				}
				return std::string();
			}

			//! The lexical rules, then the jail: the leaf must not exist (an entry of any kind), and only
			//! then are missing parent directories created inside the jail -- a refused call leaves
			//! nothing behind.
			std::unique_ptr<ProjectRootJail> OpenJailForNewScene_( const std::string& root, const std::string& rel,
			                                                     std::string& error, const JailRootPin* rootPin )
			{
				error = WhyBadNewScenePath_( rel );
				if( !error.empty() ) return nullptr;
				if( root.empty() ) { error = "this session has no project root"; return nullptr; }
				std::unique_ptr<ProjectRootJail> jail = rootPin ? ProjectRootJail::Open( *rootPin, error )
				                                                : ProjectRootJail::Open( root, error );
				if( !jail ) return nullptr;
				ProjectRootJail::LeafInfo info;
				if( !jail->LeafStat( rel, info, error ) ) return nullptr;
				if( info.exists ) {
					error = "`" + rel + "` already exists under the project root; a new file is never written over an "
					        "existing one (pick another name)";
					return nullptr;
				}
				const std::string parent = RelParent_( rel );
				if( !parent.empty() && !jail->MkdirsUnder( parent, error ) ) return nullptr;
				return jail;
			}
		}

		const char* AgentSession::EmptyStarterSceneText()
		{
			return kEmptyStarter;
		}

		//==================================================================
		// save_scene
		//==================================================================

		AgentSession::AgentSaveSceneResult AgentSession::SaveScene( const RISE::Cst::CstHeadVersion* expected,
		                                                            const std::string& copyTo )
		{
			AgentSaveSceneResult r;
			r.copy = !copyTo.empty();
			if( mAuthority != AgentAuthority::Owner ) {
				r.message = "save_scene is not available to a proposing (review) session";
				return r;
			}
			if( !mOutputPathArmed || !mOutputPathVeto || mOutputPathContext.root.empty() ) {
				r.message = mOutputPathArmed
					? "this scene has no project root (an untitled scene): save it once from RISE (File > Save As) first"
					: "save_scene is available only to an external MCP session with a project root";
				return r;
			}
			if( !mJob ) { r.message = "no scene is loaded"; return r; }
			{
				// Doc 93 P3 review: the root must still be the directory this session was given -- said
				// first, before any other check reads a file through its name.
				std::string error;
				if( !ProjectRootJail::Open( mRootPin, error ) ) { r.message = "save refused: " + error; return r; }
			}

			// The ONE snapshot this call judges and writes.
			bool hasDocument = false;
			RISE::Cst::Document doc;
			RISE::Cst::CstHeadVersion version;
			if( mController ) mController->CopyAgentHeadDocument( hasDocument, doc, version );
			else {
				hasDocument = mJob->CopyCstDocument( doc );
				version = mJob->GetCstHeadVersion();
			}
			if( !hasDocument ) { r.message = "the scene has no retained document to save"; return r; }
			r.headVersion = version;
			if( expected && !( *expected == version ) ) {
				r.ok = true;
				r.status = "conflict";
				r.message = "baseHeadVersion is not the current head; nothing was written -- re-read and retry";
				return r;
			}
			const std::string root = mOutputPathContext.root;
			std::string writtenSceneDirectory;   // "" = the open scene's (in place)
			if( r.copy ) {
				const std::string bad = WhyBadNewScenePath_( copyTo );
				if( !bad.empty() ) { r.message = "copyTo refused: " + bad; return r; }
				const std::string parent = RelParent_( copyTo );
				writtenSceneDirectory = parent.empty() ? root : root + "/" + parent;
			}
			{
				// Fix round P3-2: a copy elsewhere re-resolves scene-directory-relative values.
				const std::string why = mOutputPathVeto->CheckForSave( doc, writtenSceneDirectory );
				if( !why.empty() && r.copy && mOutputPathVeto->CheckForSave( doc, std::string() ).empty() ) {
					// Doc 93 P4: the document is fine where it is; only the copy's folder is not.
					const std::size_t  slash = copyTo.rfind( '/' );
					const std::string& open  = mOutputPathContext.sceneDirectory;
					const bool         under = open.compare( 0, root.size() + 1, root + "/" ) == 0;
					r.message = "copyTo refused: a copy in another folder would change where a relative path in the scene "
					            "points. Save the copy beside the original";
					if( under || open == root )
						r.message += " (copyTo:\"" + ( under ? open.substr( root.size() + 1 ) + "/" : std::string() ) +
						             ( slash == std::string::npos ? copyTo : copyTo.substr( slash + 1 ) ) + "\")";
					r.message += ". " + why;
					return r;
				}
				if( !why.empty() ) {
					r.message = "save_scene refused: the document carries an output location this session did not "
					            "vet, so the harness will not write it (the user can save it from RISE). " + why;
					return r;
				}
			}

			//-------------------------------------------------------------- copyTo
			if( r.copy ) {
				std::string error;
				std::unique_ptr<ProjectRootJail> jail = OpenJailForNewScene_( root, copyTo, error, &mRootPin );
				if( !jail ) { r.message = "copyTo refused: " + error; return r; }
				JailTarget target;
				if( !jail->OpenForCreate( copyTo, std::vector<std::string>{ kSceneExtension }, target, error ) ) {
					r.message = "copyTo refused: " + error;
					return r;
				}
				r.path = jail->CanonicalRoot() + "/" + copyTo;
				SaveEngine engine( doc, target.dir.Get(), target.leaf, r.path );
				const SaveResult sr = engine.Save();
				if( sr.status != SaveResult::Status::Saved ) {
					r.message = "copyTo failed: " + sr.errorMessage;
					return r;
				}
				r.ok = true;
				r.status = "saved";
				r.message = "wrote a copy; the open scene's path and unsaved state are unchanged";
				return r;
			}

			//-------------------------------------------------------------- in place
			std::string scene;
			if( mHasDeclaredScenePath )  scene = mDeclaredScenePath;
			else                          scene = LoadIdentityPath_();
			if( scene.empty() ) {
				r.message = "this scene is untitled: there is no file to save in place (ask the user to save it from "
				            "RISE first; copyTo needs a project root, which an untitled scene does not have)";
				return r;
			}
			const std::string sceneCanon = Canonical_( scene );
			if( !PathIsWithin( sceneCanon, root ) || sceneCanon == root ) {
				r.message = "the open scene " + sceneCanon + " is not inside the project root " + root;
				return r;
			}
			r.path = scene;
			const std::string loaded = LoadIdentityPath_();   // race-free: the window rewrites it on a Save As
			if( mController && Canonical_( loaded ) != sceneCanon ) {
				r.message = "the window's scene was saved elsewhere since this session attached (now " + loaded +
				            "); nothing was written -- re-read and retry";
				return r;
			}

			const std::string text = RISE::Cst::SerializeCst( doc );
			std::string onDisk;
			const bool haveDisk = ReadWholeFile_( scene, onDisk );
			if( haveDisk && onDisk == text ) {
				r.ok = true;
				r.status = "unchanged";
				r.message = "the file already holds this document";
				return r;
			}

			// Fix round P1 + final polish item 2: NO in-place write over bytes this session has not backed
			// up.  Before every in-place save, unless the file on disk is exactly what this session last
			// wrote (its own bytes, reproducible from the document) or exactly what its latest backup
			// holds, the current file is copied to a NEW name -- <scene>.harness-bak, else
			// .harness-bak.1 ... .harness-bak.<kMaxBackupSuffix> -- created atomically and exclusively
			// (CreateNewFileAtomic), so no pre-existing entry (a stale backup, a squatting directory, a
			// case variant, a crash's partial file) is ever taken for it.  So the pre-session file is
			// backed up on the first save, and a user's own save (Cmd-S in a full-control window)
			// between two harness saves is backed up on the second.  When no new backup is needed, the
			// latest one is verified (same name, regular file, same inode).  Anything else refuses.
			if( !haveDisk ) {
				r.message = "save refused: cannot read the open scene " + scene + " in full to back it up first; "
				            "nothing was written";
				return r;
			}
			{
				std::string error;
				std::unique_ptr<ProjectRootJail> jail = ProjectRootJail::Open( mRootPin, error );
				if( !jail ) { r.message = "save refused: cannot open the project root for the backup: " + error; return r; }
				const std::string baseRel = sceneCanon.substr( root.size() + 1 ) + kBackupExtension;
				const bool covered = mHarnessBackupDone &&
					( ( mHarnessWroteScene && onDisk == mHarnessLastWritten ) || onDisk == mHarnessLastBackupBytes );
				if( !covered ) {
					const int kMaxBackupSuffix = 32;
					bool made = false;
					for( int n = 0; n <= kMaxBackupSuffix && !made; ++n ) {
						const std::string rel = n == 0 ? baseRel : baseRel + "." + std::to_string( n );
						const std::string ext = n == 0 ? std::string( kBackupExtension ) : "." + std::to_string( n );
						bool existed = false;
						std::uint64_t dev = 0, ino = 0;
						if( jail->CreateNewFileAtomic( rel, std::vector<std::string>{ ext }, onDisk, existed, dev, ino, error ) ) {
							mHarnessBackupRel = rel;
							mHarnessBackupDev = dev;
							mHarnessBackupIno = ino;
							mHarnessLastBackupBytes = onDisk;
							made = true;
						}
						else if( !existed ) {
							r.message = "save refused: cannot write the backup " + root + "/" + rel + ": " + error +
							            "; nothing was written";
							return r;
						}
					}
					if( !made ) {
						r.message = "save refused: every backup name " + root + "/" + baseRel + "[.1-" +
						            std::to_string( kMaxBackupSuffix ) + "] is taken; ask the user to tidy them; nothing was written";
						return r;
					}
					mHarnessBackupDone = true;
					r.backupCreated = true;
				} else {
					ProjectRootJail::LeafInfo info;
					if( !jail->LeafStat( mHarnessBackupRel, info, error ) || !info.exists || !info.regular ||
					    info.dev != mHarnessBackupDev || info.ino != mHarnessBackupIno ) {
						r.message = "save refused: this session's backup " + root + "/" + mHarnessBackupRel +
						            " is no longer the file it wrote; nothing was written";
						return r;
					}
				}
				r.backupPath = root + "/" + mHarnessBackupRel;
			}

			SaveResult sr;
			if( mController ) {
				// The judged head, or nothing: RequestSave refuses (conflict) if the head moved.
				sr = mController->RequestSave( scene, &version );
				if( sr.conflict ) {
					r.ok = true;
					r.status = "conflict";
					r.headVersion = mController->ReadAgentHeadVersion();
					r.message = "the document changed while saving; nothing was written -- re-read and retry";
					return r;
				}
			} else {
				const FileIdentity identity = mJob->GetCstLoadFileIdentity();
				SaveEngine engine( doc, identity, scene );
				sr = engine.Save();
				if( Succeeded( sr.status ) ) mJob->RefreshCstLoadFileIdentity( scene.c_str() );
			}
			if( !Succeeded( sr.status ) ) {
				r.message = "save failed: " + sr.errorMessage;
				r.retriable = mController && sr.status == SaveResult::Status::Refused &&
				              sr.errorMessage.find( "in progress" ) != std::string::npos;
				return r;
			}
			// What this session put on disk (the judged snapshot's bytes): the next save needs no new
			// backup while the file still holds exactly these.
			mHarnessWroteScene  = true;
			mHarnessLastWritten = text;
			r.ok = true;
			r.status = sr.status == SaveResult::Status::NoOp ? "unchanged" : "saved";
			r.message = r.backupCreated ? "saved; the previous file is kept as " + r.backupPath : "saved";
			return r;
		}

		//==================================================================
		// new_scene
		//==================================================================

		namespace
		{
			//! The starter text (the media path's template, else the compiled-in copy) written to `rel`
			//! under the root, through the jail; nothing is loaded.  `source` says where the text came from.
			bool WriteStarter_( const std::string& root, const std::string& rel, const JailRootPin* rootPin,
			                    std::string& outAbsPath, std::string& source, std::string& error );
		}

		std::unique_ptr<AgentSession> AgentSession::CreateFromStarter( const std::string& root, const std::string& rel,
		                                                               AgentAuthority authority, AgentSessionMode mode,
		                                                               std::string& outAbsPath, std::string& error,
		                                                               const JailRootPin* rootPin )
		{
			std::string source;
			if( !WriteStarter_( root, rel, rootPin, outAbsPath, source, error ) ) return nullptr;
			std::unique_ptr<AgentSession> s = LoadFromFile( outAbsPath, authority, mode );
			if( !s ) error = "created " + outAbsPath + " but it failed to load (template: " + source + ")";
			return s;
		}

		bool AgentSession::WriteStarterSceneFile( const JailRootPin& pin, const std::string& rel,
		                                          std::string& outAbsPath, std::string& error )
		{
			std::string source;
			if( !pin.IsSet() ) { error = "this session has no project root"; return false; }
			return WriteStarter_( pin.path, rel, &pin, outAbsPath, source, error );
		}

		namespace
		{
		bool WriteStarter_( const std::string& root, const std::string& rel, const JailRootPin* rootPin,
		                    std::string& outAbsPath, std::string& source, std::string& error )
		{
			outAbsPath.clear();
			std::string text;
			source = "the compiled-in empty starter";
			if( const char* media = std::getenv( "RISE_MEDIA_PATH" ) ) {
				if( *media ) {
					const std::filesystem::path p =
						std::filesystem::path( media ) / "scenes" / "Templates" / "empty_starter.RISEscene";
					if( ReadWholeFile_( p.string(), text ) && !text.empty() ) source = p.string();
					else text.clear();
				}
			}
			if( text.empty() ) text = kEmptyStarter;
			// A new scene starts with NO output location: what the session arms on becomes its baseline
			// ("user-authored"), and a template is not the user's authorship.
			const std::vector<OutputPathValue> outputs = CollectOutputPathValuesInText( text );
			if( !outputs.empty() ) {
				error = "the starter template (" + source + ") names an output location (`" + outputs.front().keyword +
				        "`.`" + outputs.front().param + "`); a new scene must not start with one";
				return false;
			}
			std::unique_ptr<ProjectRootJail> jail = OpenJailForNewScene_( root, rel, error, rootPin );
			if( !jail ) return false;
			if( !jail->CreateNewFile( rel, std::vector<std::string>{ kSceneExtension }, text, error ) ) return false;
			outAbsPath = jail->CanonicalRoot() + "/" + rel;
			return true;
		}
		}

		//==================================================================
		// Doc 94 Q2: the window's scene (open_scene / new_scene / close_scene)
		//==================================================================

		std::string AgentSession::WhyNotOpenableScene( const JailRootPin& pin, const std::string& rel,
		                                               std::string& outAbsPath, std::uint64_t* outDev,
		                                               std::uint64_t* outIno )
		{
			outAbsPath.clear();
			const std::string why = ProjectRootJail::ValidateRelativePath( rel );
			if( !why.empty() ) return "`" + rel + "`: " + why + " (give a path relative to the project root)";
			const std::size_t extLen = std::string( kSceneExtension ).size();
			if( !EndsWithNoCase_( rel, kSceneExtension ) || rel.size() <= extLen || rel[rel.size() - extLen - 1] == '/' )
				return "`" + rel + "` is not a .RISEscene file";
			std::string error;
			std::unique_ptr<ProjectRootJail> jail = ProjectRootJail::Open( pin, error );
			if( !jail ) return error;
			ProjectRootJail::LeafInfo info;
			if( !jail->LeafStat( rel, info, error ) ) return "`" + rel + "`: " + error;
			if( info.parentMissing || !info.exists )
				return "`" + rel + "` does not exist under the project root " + jail->CanonicalRoot();
			if( !info.regular )
				return "`" + rel + "` is not a regular file (a symbolic link, a directory or a device is never opened)";
			if( info.nlink != 1 )
				return "`" + rel + "` has more than one hard link (it may be shared with a file outside the project root)";
			if( info.dev != pin.dev ) return "`" + rel + "` is on another volume than the project root";
			outAbsPath = jail->CanonicalRoot() + "/" + rel;
			if( outDev ) *outDev = info.dev;
			if( outIno ) *outIno = info.ino;
			return std::string();
		}

		namespace
		{
			//! Doc 94 root approval: `abs` (absolute) as its canonical directory (symbolic links in the
			//! directories resolved, `.` and `..` folded; it may not exist yet) and its leaf, never resolved:
			//! the jail still walks the leaf without following it.  "" or why not.
			std::string SplitAbsoluteScenePath_( const std::string& abs, std::string& dir, std::string& leaf )
			{
				const std::filesystem::path p( abs );
				leaf = p.filename().string();
				if( leaf.empty() || leaf == "." || leaf == ".." ) return "`" + abs + "` does not name a file";
				std::error_code ec;
				const std::filesystem::path d = std::filesystem::weakly_canonical( p.parent_path(), ec );
				if( ec || d.empty() || !d.is_absolute() ) return "`" + abs + "`: its folder cannot be resolved";
				dir = d.string();
				return std::string();
			}

			//! `dir` + "/" + `leaf` relative to the root `pin` when `dir` is within it ("" when not).  By the root's
			//! IDENTITY, not its spelling (review follow-up 4): the pin's path is the descriptor's (F_GETPATH folds
			//! a macOS firmlink such as /System/Volumes/Data/private/var to /private/var) while `dir` keeps the
			//! spelling realpath gave, so a string comparison would ask the user again for a folder already allowed.
			std::string RelativeUnder_( const std::string& dir, const std::string& leaf, const JailRootPin& pin )
			{
				std::string below;
				if( !RelativeToPinByIdentity( dir, pin, below ) ) return std::string();
				return below.empty() ? leaf : below + "/" + leaf;
			}

			//! The harness's `root` argument, canonical ("" with `why` when it is not an absolute path).
			std::string CanonicalRootArg_( const std::string& rootArg, std::string& why )
			{
				if( rootArg.empty() || rootArg[0] != '/' ) { why = "`root` must be an absolute folder path"; return std::string(); }
				std::error_code ec;
				const std::filesystem::path d = std::filesystem::weakly_canonical( rootArg, ec );
				if( ec || d.empty() ) { why = "`root` (" + rootArg + ") cannot be resolved"; return std::string(); }
				return d.string();
			}
		}

		AgentSession::WindowSceneOutcome AgentSession::RequestWindowScene( WindowSceneRequest::Kind kind, const std::string& path,
		                                                                   const std::string& rootArg )
		{
			WindowSceneOutcome r;
			const std::string verb = kind == WindowSceneRequest::Kind::Open ? "open_scene"
			                       : kind == WindowSceneRequest::Kind::New  ? "new_scene" : "close_scene";
			if( !mWindowSceneHost || !mController || !IsHarnessLabelled() ) {
				r.message = verb + " is available only to a harness with Full control of a RISE window";
				return r;
			}
			if( mAuthority != AgentAuthority::Owner ) { r.message = verb + " is not available to a proposing session"; return r; }
			// The root by identity, as every jail of this session: a root moved or replaced is refused.
			const bool rooted = mOutputPathArmed && !mOutputPathContext.root.empty() && mRootPin.IsSet();
			return RequestWindowSceneFor( mWindowSceneHost, mWindowRootHost, mSessionLabel, rooted ? mRootPin : JailRootPin(),
				kind, path, rootArg,
				!mNoRootReason.empty() ? mNoRootReason :
				"the window's scene is untitled, so there is no project root to find `" + path +
				"` in: ask the user to save it (File > Save As) first, or give an absolute path to ask the user for its folder" );
		}

		AgentSession::WindowSceneOutcome AgentSession::RequestWindowSceneFor( const WindowSceneHost& host,
			const WindowRootHost& rootHost, const std::string& label, const JailRootPin& sessionRoot,
			WindowSceneRequest::Kind kind, const std::string& path, const std::string& rootArg,
			const std::string& noRootMessage )
		{
			WindowSceneOutcome r;
			const std::string verb = kind == WindowSceneRequest::Kind::Open ? "open_scene"
			                       : kind == WindowSceneRequest::Kind::New  ? "new_scene" : "close_scene";
			if( !host || label.empty() ) {
				r.message = verb + " is available only to a harness with Full control of a RISE window";
				return r;
			}
			WindowSceneRequest q;
			q.kind  = kind;
			q.label = label;
			if( kind != WindowSceneRequest::Kind::Close ) {
				JailRootPin rootPin = sessionRoot;
				std::string rel = path;
				const bool absolute = !path.empty() && path[0] == '/';
				if( !rootArg.empty() && !absolute ) {
					r.message = verb + " refused: `root` goes with an absolute `path` (the scene file inside that folder)";
					return r;
				}
				if( absolute ) {
					// Doc 94 root approval (owner ruling 2026-12-12, "Harness asks, I approve"): an absolute path is
					// opened under the root that contains it.  The harness never picks a root: one the user has not
					// allowed is ASKED for in the window, and this call answers at once.
					std::string dir, leaf;
					std::string why = SplitAbsoluteScenePath_( path, dir, leaf );
					if( !why.empty() ) { r.message = verb + " refused: " + why; return r; }
					// Lexical, before the user could be asked: never a prompt for a file that cannot be a scene.
					if( !EndsWithNoCase_( leaf, kSceneExtension ) || leaf.size() <= std::string( kSceneExtension ).size() ) {
						r.message = verb + " refused: `" + path + "` is not a .RISEscene file";
						return r;
					}
					std::string rootDir;
					if( !rootArg.empty() ) {
						rootDir = CanonicalRootArg_( rootArg, why );
						if( rootDir.empty() ) { r.message = verb + " refused: " + why; return r; }
						std::string error, below;
						const JailRootPin rootId = ProjectRootJail::PinRoot( rootDir, error );
						if( !rootId.IsSet() ) { r.message = verb + " refused: `root` (" + rootDir + ") cannot be opened: " + error; return r; }
						if( !RelativeToPinByIdentity( dir, rootId, below ) ) {
							r.message = verb + " refused: `root` (" + rootDir + ") does not contain `" + path + "`";
							return r;
						}
					}
					rel.clear();
					std::string rootBelow;
					if( rootPin.IsSet() && ( rootDir.empty() || RelativeToPinByIdentity( rootDir, rootPin, rootBelow ) ) )
						rel = RelativeUnder_( dir, leaf, rootPin );
					if( rel.empty() ) {
						if( !rootHost ) {
							r.message = verb + " refused: `" + path + "` is outside the project root" +
							            ( rootPin.IsSet() ? " " + rootPin.path : std::string() ) +
							            "; give a path relative to the project root";
							return r;
						}
						const WindowRootGate g = rootHost( kind, dir, rootDir, label );
						if( !g.proceed ) return g.answer;
						rootPin = g.pin;
						rel = RelativeUnder_( dir, leaf, rootPin );
						if( rel.empty() ) {
							r.message = verb + " refused: `" + path + "` is outside the allowed folder " + rootPin.path;
							return r;
						}
					}
				}
				if( !rootPin.IsSet() ) { r.message = verb + " refused: " + noRootMessage; return r; }
				q.rootPin = rootPin;
				q.rel     = rel;
				if( kind == WindowSceneRequest::Kind::Open ) {
					const std::string why = WhyNotOpenableScene( rootPin, rel, q.absPath );
					if( !why.empty() ) { r.message = "open_scene refused: " + why; return r; }
				} else {
					// The lexical rules and "must not exist" now; the file is written on the window's thread once
					// the window has accepted (a refused request leaves nothing behind).
					std::string error = WhyBadNewScenePath_( rel );
					std::unique_ptr<ProjectRootJail> jail;
					if( error.empty() ) jail = ProjectRootJail::Open( rootPin, error );
					ProjectRootJail::LeafInfo info;
					if( jail && !jail->LeafStat( rel, info, error ) ) jail.reset();
					if( jail && info.exists ) {
						error = "`" + rel + "` already exists under the project root; a new file is never written over an "
						        "existing one (open it with open_scene, or pick another name)";
						jail.reset();
					}
					if( !jail ) { r.message = "new_scene refused: " + error; return r; }
					q.absPath = jail->CanonicalRoot() + "/" + rel;
				}
			}
			return host( q );
		}

		std::unique_ptr<AgentSession> AgentSession::NewScene( const std::string& rel, const std::string& templateName,
		                                                      bool discardUnsaved, AgentNewSceneResult& out )
		{
			out = AgentNewSceneResult();
			if( mController || mHasDeclaredScenePath ) {
				out.message = "new_scene is available only to a headless session (`rise mcp --scene/--new`) or to a "
				              "harness with Full control of a RISE window (doc 94 Q2)";
				return nullptr;
			}
			if( mAuthority != AgentAuthority::Owner ) { out.message = "new_scene is not available to a proposing session"; return nullptr; }
			if( !mOutputPathArmed || mOutputPathContext.root.empty() ) {
				out.message = "new_scene is available only to an external MCP session with a project root";
				return nullptr;
			}
			if( !templateName.empty() && templateName != "empty" ) {
				out.message = "unknown template `" + templateName + "`; the only template is \"empty\"";
				return nullptr;
			}
			if( !discardUnsaved && mJob && mJob->HasRetainedCstDocument() ) {
				const std::string loaded = mJob->GetCstLoadFileIdentity().filePath;
				std::string onDisk;
				const RISE::Cst::Document* doc = mJob->GetCstDocument();
				if( loaded.empty() || !doc || !ReadWholeFile_( loaded, onDisk ) || onDisk != RISE::Cst::SerializeCst( *doc ) ) {
					out.message = "the open scene has unsaved changes: save_scene first, or pass discardUnsaved:true to drop them";
					return nullptr;
				}
			}
			const std::string root = mOutputPathContext.root;
			std::string abs, error;
			std::unique_ptr<AgentSession> fresh = CreateFromStarter( root, rel, mAuthority, AgentSessionMode::Refining, abs, error, &mRootPin );
			if( !fresh ) { out.message = "new_scene refused: " + error; out.path = abs; return nullptr; }
			fresh->mSessionLabel        = mSessionLabel;
			fresh->mOutputPathPrechecks = mOutputPathPrechecks;
			fresh->mExternalHarness     = mExternalHarness;
			// Re-arm on the NEW identity: the same root, the new file's directory, its (output-free) baseline.
			fresh->ArmOutputPathContainment( root );
			fresh->mRootPin = mRootPin;   // the directory this session was given, not whatever the name means now
			out.ok          = true;
			out.path        = abs;
			out.root        = fresh->ProjectRoot();
			out.headVersion = fresh->HeadVersion();
			out.message     = "created and opened " + abs;
			// Doc 93 P3: the fresh session starts with neither; say so when there was one to lose.
			if( !mReferenceImages.empty() || mSceneTarget )
				out.message += "; the previous scene's reference images and scene target were dropped (set them again if "
				               "they apply here)";
			// Doc 93 P4: so does the staged build.
			if( mBuildPlanFiled ) out.message += "; its build plan was dropped too";
			return fresh;
		}
	}
}
