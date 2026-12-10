//////////////////////////////////////////////////////////////////////
//
//  SaveEngine.h - the scene-save side of the Model-B CST cutover.
//
//  Since Slice 6c-3a every scene loads CST-only (Job retains a
//  canonical CST Document).  The controller snapshots that persistent
//  Document under its mutation mutex; Save() serializes the immutable
//  snapshot (Cst::SerializeCst — byte-exact on an unedited round-trip,
//  minimal-diff on edits) and writes it atomically.
//
//  An external-modification guard refuses an IN-PLACE save when the
//  loaded file changed on disk after load (metadata/file-id mismatch) —
//  overwriting it with the in-memory scene would silently clobber those
//  external edits (docs/gui/ADR_DOCUMENT_FIRST_EDITOR.md §11.6).  The controller
//  snapshots the CST-load FileIdentity alongside the Document.
//
//  (The legacy two-mode byte-splice save — Mode A in-place line rewrite
//  + Mode B managed override block, driven by SourceSpanIndex /
//  OverrideSpanIndex — was deleted in Model-B P5 Slice 6d: it only ran
//  for a non-CST Job, which no longer exists.)
//
//  Inputs are borrowed immutable references; outputs are a SaveResult
//  value.  Caller is responsible for capturing the snapshots and
//  publishing dirty/file-identity state after the unlocked IO.
//
//////////////////////////////////////////////////////////////////////

#ifndef SaveEngine_
#define SaveEngine_

#include <memory>
#include <string>

namespace RISE
{
    struct FileIdentity;
    struct SaveLease;
    namespace Cst { struct Document; }

    /// Outcome of a Save() call.  Status discriminates UI messaging.
    struct SaveResult
    {
        /// Pinned 2.22 / R5 §6: four-state status.
        enum class Status : unsigned char
        {
            Saved,    ///< bytes written to disk
            NoOp,     ///< no edits to write; file unchanged
            Refused,  ///< engine declined; original file untouched
            Failed    ///< IO error; original file untouched
        };

        Status      status = Status::Failed;
        std::string filePath;
        std::string errorMessage;          ///< populated on Refused / Failed
        /// Doc 92 S10: true when a save with an expected head version
        /// (SceneEditController::RequestSave(path, expected)) was refused
        /// because the live head is no longer that version.  Status is
        /// Refused; nothing was written.
        bool        conflict = false;
    };

    /// True iff the status indicates a successful (file-state-coherent)
    /// outcome.  Saved and NoOp both qualify; Refused and Failed do not.
    inline bool Succeeded( SaveResult::Status s )
    {
        return s == SaveResult::Status::Saved
            || s == SaveResult::Status::NoOp;
    }

    /// CST-Document save engine.  Serializes an immutable Document
    /// snapshot; refuses an in-place save when the loaded file changed
    /// externally.
    ///
    /// Concurrency: each engine reads only immutable snapshots and takes a
    /// process-wide per-canonical-path lease around identity validation
    /// through atomic publication.  Different target files remain
    /// independent; overlapping saves to one target cannot both succeed.
    class SaveEngine
    {
    public:
        /// Borrowed immutable snapshots.  Lifetime: caller guarantees
        /// they outlive the SaveEngine.  SaveEngine deliberately has no
        /// access to the live Job or editor dirty state: the controller
        /// captures these under its mutation mutex, performs file IO
        /// unlocked, then publishes save/dirty state under the mutex.
        SaveEngine(
            const Cst::Document& document,
            const FileIdentity& loadedFileIdentity,
            const std::string& filePath );

        /// Doc 92 S10: write `document` as a NEW file `leaf` inside the open
        /// directory `dirFd` (borrowed; a ProjectRootJail target).  An O_EXCL
        /// temporary beside it is fsync'd and then moved into place with an
        /// EXCLUSIVE rename (renameatx_np RENAME_EXCL on macOS, linkat +
        /// unlinkat elsewhere): an entry already at `leaf` -- a file, a
        /// symlink, a hard link -- is never replaced or written through, and
        /// the save is Refused instead.  No external-modification guard (there
        /// is no loaded file) and NO SaveLease: the lease serialises identity
        /// validation and publication for one target path between in-process
        /// savers, and an exclusive create has neither -- two writers of the
        /// same new leaf cannot both succeed (the loser gets EEXIST), and a
        /// path-based save that lands first simply makes this one refuse.
        /// `displayPath` is for the result and messages only.  POSIX only
        /// (Failed on Windows).
        SaveEngine(
            const Cst::Document& document,
            int dirFd,
            const std::string& leaf,
            const std::string& displayPath );
        ~SaveEngine();

        SaveResult Save();

    private:
        SaveResult SaveNewInDirectory_();

        const Cst::Document& mDocument;
        const FileIdentity&  mLoadedFileIdentity;
        std::string          mFilePath;          ///< user-requested path (result/diagnostics)
        std::string          mResolvedFilePath;  ///< canonical IO target (preserves final symlink)
        std::unique_ptr<SaveLease> mLease;
        int                  mDirFd = -1;        ///< doc 92 S10 overload: borrowed parent directory
        std::string          mLeaf;              ///< doc 92 S10 overload: the new file's name in mDirFd
    };
}

#endif
