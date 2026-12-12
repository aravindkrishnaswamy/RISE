//////////////////////////////////////////////////////////////////////
//
//  SaveEngine.cpp - the scene-save side of the Model-B CST cutover.
//
//  Serializes an immutable snapshot of the Job's retained CST Document
//  (the complete source of truth since Slice 6c-3a routed every GUI edit
//  into it) and writes it atomically.  An external-modification guard
//  refuses an IN-PLACE save when the loaded file changed on disk after
//  load.
//
//  See docs/gui/ADR_DOCUMENT_FIRST_EDITOR.md §9 (algorithm history) and §11.6
//  (the external-modification guard's rationale).
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "SaveEngine.h"
#include "../Cst/Cst.h"   // P5 Slice 4: SerializeCst the retained CST Document

#include "FileIdentity.h"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <sys/types.h>
#include <sys/stat.h>
#include <unordered_map>

// POSIX-only headers + helpers used by the optional fsync hardening
// path in AtomicWrite.  On Windows we fall back to std::ofstream +
// std::filesystem::rename without the fsync step — the rename is
// still atomic on NTFS via ReplaceFile semantics (std::filesystem
// uses MoveFileEx with MOVEFILE_REPLACE_EXISTING under the hood).
// `<process.h>` is the Windows header that declares `_getpid`; on
// POSIX `getpid` is in `<unistd.h>`.
#if defined(_WIN32)
#include <process.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>   // CaptureFileIdentity: GetFileInformationByHandle
#else
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <stdio.h>     // renameatx_np / RENAME_EXCL (macOS)
#endif

namespace RISE
{

// See the declaration's doc in FileIdentity.h: the single sanctioned
// FileIdentity capture implementation, shared by the load-time baseline
// (Job::RefreshCstLoadFileIdentity) and the save-time guard below.
#if !defined(_WIN32)
FileIdentity CaptureFileIdentityOfDescriptor( const int fd, const char* path )
{
	FileIdentity ident;
	if( fd < 0 || !path ) return ident;
	struct ::stat fileStats = {};
	if( ::fstat( fd, &fileStats ) != 0 ) return ident;
	ident.mtimeSec  = static_cast<long long>( fileStats.st_mtime );
#if defined(__APPLE__)
	ident.mtimeNsec = static_cast<long long>( fileStats.st_mtimespec.tv_nsec );
#elif defined(__linux__) || defined(__unix__)
	ident.mtimeNsec = static_cast<long long>( fileStats.st_mtim.tv_nsec );
#else
	ident.mtimeNsec = 0;
#endif
	ident.sizeBytes = static_cast<long long>( fileStats.st_size );
	ident.deviceId  = static_cast<long long>( fileStats.st_dev );
	ident.fileId    = static_cast<long long>( fileStats.st_ino );
	ident.filePath  = path;
	ident.captured  = true;
	return ident;
}
#endif

FileIdentity CaptureFileIdentity( const char* path )
{
	FileIdentity ident;
	if( !path || !*path ) return ident;
#if defined(_WIN32)
	// Metadata-only open; FILE_SHARE_DELETE so a concurrent atomic-rename
	// replace is not blocked by this momentary handle.
	const HANDLE h = ::CreateFileA( path, 0,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );
	if( h == INVALID_HANDLE_VALUE ) return ident;
	BY_HANDLE_FILE_INFORMATION info = {};
	const bool ok = ::GetFileInformationByHandle( h, &info ) != 0;
	::CloseHandle( h );
	if( !ok ) return ident;
	const unsigned long long writeTicks =                            // 100ns ticks since 1601
		( static_cast<unsigned long long>( info.ftLastWriteTime.dwHighDateTime ) << 32 )
		| info.ftLastWriteTime.dwLowDateTime;
	ident.mtimeSec  = static_cast<long long>( writeTicks / 10000000ULL );
	ident.mtimeNsec = static_cast<long long>( ( writeTicks % 10000000ULL ) * 100ULL );
	ident.sizeBytes = static_cast<long long>(
		( static_cast<unsigned long long>( info.nFileSizeHigh ) << 32 ) | info.nFileSizeLow );
	ident.deviceId  = static_cast<long long>( info.dwVolumeSerialNumber );
	ident.fileId    = static_cast<long long>(
		( static_cast<unsigned long long>( info.nFileIndexHigh ) << 32 ) | info.nFileIndexLow );
#else
	struct ::stat fileStats = {};
	if( ::stat( path, &fileStats ) != 0 ) return ident;
	ident.mtimeSec  = static_cast<long long>( fileStats.st_mtime );
#if defined(__APPLE__)
	ident.mtimeNsec = static_cast<long long>( fileStats.st_mtimespec.tv_nsec );
#elif defined(__linux__) || defined(__unix__)
	ident.mtimeNsec = static_cast<long long>( fileStats.st_mtim.tv_nsec );
#else
	ident.mtimeNsec = 0;
#endif
	ident.sizeBytes = static_cast<long long>( fileStats.st_size );
	ident.deviceId  = static_cast<long long>( fileStats.st_dev );
	ident.fileId    = static_cast<long long>( fileStats.st_ino );
#endif
	ident.filePath = path;
	ident.captured = true;
	return ident;
}

namespace {

// ----------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------

// One in-process save lease per canonical target path.  The operation mutex
// covers external-identity validation through the atomic rename, closing the
// check-then-write race between two independently loaded controllers.  The
// owning SaveEngine reserves this state before its pre-IO seam; a competing
// engine's try-lock is therefore an immediate, deterministic refusal.
struct PathSaveState
{
    std::mutex operationMutex;
};

std::string ResolvedSavePath( const std::string& filePath )
{
    std::error_code ec;
    std::filesystem::path path =
        std::filesystem::weakly_canonical( std::filesystem::path( filePath ), ec );
    if( ec ) {
        ec.clear();
        path = std::filesystem::absolute( std::filesystem::path( filePath ), ec );
        if( ec ) path = std::filesystem::path( filePath );
        path = path.lexically_normal();
    }
    return path.string();
}

std::string CanonicalSavePath( const std::string& filePath )
{
    std::string key = ResolvedSavePath( filePath );
#if defined(_WIN32)
    // Windows path lookup is case-insensitive; make the in-process lease
    // key obey the same rule so spelling aliases cannot bypass it.
    for( char& c : key ) {
        if( c >= 'A' && c <= 'Z' ) c = static_cast<char>( c - 'A' + 'a' );
    }
#endif
    return key;
}

std::shared_ptr<PathSaveState> SaveStateForPath( const std::string& canonicalPath )
{
    static std::mutex registryMutex;
    static std::unordered_map<std::string, std::weak_ptr<PathSaveState>> registry;

    std::lock_guard<std::mutex> lk( registryMutex );
    std::shared_ptr<PathSaveState> state = registry[canonicalPath].lock();
    if( !state ) {
        state.reset( new PathSaveState() );
        registry[canonicalPath] = state;
    }
    return state;
}

// Atomic write: tmp + (POSIX-only fsync) + rename + (POSIX-only
// dir-fsync) (§9.8).  R-final P1 #1 fix: portable across POSIX and
// Windows.  Core flow uses std::ofstream + std::filesystem::rename —
// both atomic on supported filesystems (POSIX rename is atomic on
// same-FS; std::filesystem::rename calls MoveFileEx with
// MOVEFILE_REPLACE_EXISTING on Windows, also atomic on NTFS).  The
// fsync hardening (which protects against power-loss between rename
// and journal-flush) is POSIX-only; on Windows we rely on NTFS
// journaling and skip the explicit flush.
bool AtomicWrite( const std::string& filePath, const std::string& bytes,
                  std::string& outError )
{
    // Build a per-process / per-invocation tmp path. The monotonic
    // counter prevents two controllers in the same process from sharing
    // a temp file even when they save the same target concurrently.
    static std::atomic<unsigned long long> nextTmpId{ 1 };
#if defined(_WIN32)
    const long long pidValue = static_cast<long long>( ::_getpid() );
#else
    const long long pidValue = static_cast<long long>( ::getpid() );
#endif
    const unsigned long long tmpId =
        nextTmpId.fetch_add( 1, std::memory_order_relaxed );
    const std::string tmpPath = filePath + ".tmp." +
        std::to_string( pidValue ) + "." +
        std::to_string( tmpId );

    // Write bytes to tmp via std::ofstream (binary mode, no text
    // translation — line endings are managed explicitly upstream).
    {
        std::ofstream ofs( tmpPath.c_str(),
                           std::ios::out | std::ios::binary | std::ios::trunc );
        if( !ofs.is_open() ) {
            outError = "could not open temp file for write: " + tmpPath;
            return false;
        }
        ofs.write( bytes.data(), static_cast<std::streamsize>( bytes.size() ) );
        if( !ofs.good() ) {
            outError = "write to temp file failed: " + tmpPath;
            ofs.close();
            std::error_code rmEc;
            std::filesystem::remove( tmpPath, rmEc );
            return false;
        }
        ofs.flush();
        ofs.close();
        // POSIX-only: fsync the tmp file so the bytes hit storage
        // before the rename.  On Windows NTFS journaling does this
        // implicitly; std::ofstream::close already flushed the
        // userspace buffer.
#if !defined(_WIN32)
        int fd = ::open( tmpPath.c_str(), O_RDONLY );
        if( fd >= 0 ) {
            if( ::fsync( fd ) != 0 ) {
                outError = std::string( "fsync(tmp) failed: " ) + std::strerror( errno );
                ::close( fd );
                std::error_code rmEc;
                std::filesystem::remove( tmpPath, rmEc );
                return false;
            }
            ::close( fd );
        }
#endif
    }

    // Atomic rename — same FS guarantees on POSIX; MoveFileEx with
    // MOVEFILE_REPLACE_EXISTING on Windows (also atomic on NTFS).
    std::error_code renameEc;
    std::filesystem::rename( tmpPath, filePath, renameEc );
    if( renameEc ) {
        outError = std::string( "rename failed: " ) + renameEc.message();
        std::error_code rmEc;
        std::filesystem::remove( tmpPath, rmEc );
        return false;
    }

    // Best-effort directory fsync to harden the rename against power
    // loss.  POSIX-only; failure here is not fatal (file IS already
    // in place).  Windows skips: NTFS journaling covers it.
#if !defined(_WIN32)
    const std::size_t slash = filePath.find_last_of( "/\\" );
    const std::string dirPath = slash != std::string::npos
        ? filePath.substr( 0, slash )
        : std::string( "." );
    int dirfd = ::open( dirPath.c_str(), O_RDONLY );
    if( dirfd >= 0 ) {
        ::fsync( dirfd );
        ::close( dirfd );
    }
#endif
    return true;
}

// Read file bytes into a string.
bool ReadFile( const std::string& filePath, std::string& outBytes,
               std::string& outError )
{
    std::ifstream in( filePath.c_str(), std::ios::in | std::ios::binary );
    if( !in.is_open() ) {
        outError = "could not open file for reading";
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    outBytes = ss.str();
    return true;
}

}  // anonymous namespace

// ----------------------------------------------------------------------
// SaveEngine
// ----------------------------------------------------------------------

struct SaveLease
{
    explicit SaveLease( const std::string& canonicalPath )
        : state( SaveStateForPath( canonicalPath ) )
        , lock( state->operationMutex, std::try_to_lock )
    {
    }

    std::shared_ptr<PathSaveState> state;
    std::unique_lock<std::mutex>   lock;
};

SaveEngine::SaveEngine(
    const Cst::Document& document,
    const FileIdentity& loadedFileIdentity,
    const std::string& filePath )
    : mDocument( document )
    , mLoadedFileIdentity( loadedFileIdentity )
    , mFilePath( filePath )
    , mResolvedFilePath( ResolvedSavePath( filePath ) )
    , mLease( new SaveLease( CanonicalSavePath( mResolvedFilePath ) ) )
{
}

namespace
{
    // The dirfd overload has no loaded file; mLoadedFileIdentity must still bind to something.
    const FileIdentity& NoLoadedIdentity_()
    {
        static const FileIdentity none;
        return none;
    }
}

SaveEngine::SaveEngine(
    const Cst::Document& document,
    int dirFd,
    const std::string& leaf,
    const std::string& displayPath )
    : mDocument( document )
    , mLoadedFileIdentity( NoLoadedIdentity_() )
    , mFilePath( displayPath )
    , mDirFd( dirFd )
    , mLeaf( leaf )
{
}

SaveEngine::~SaveEngine() = default;

SaveResult SaveEngine::SaveNewInDirectory_()
{
    SaveResult result;
    result.filePath = mFilePath;
#if defined(_WIN32)
    result.status = SaveResult::Status::Failed;
    result.errorMessage = "a directory-relative save is not available on this platform";
    return result;
#else
    if( mDirFd < 0 || mLeaf.empty() || mLeaf.find( '/' ) != std::string::npos || mLeaf == "." || mLeaf == ".." ) {
        result.status = SaveResult::Status::Refused;
        result.errorMessage = "save refused: invalid directory-relative target";
        return result;
    }
    const std::string text = RISE::Cst::SerializeCst( mDocument );

    // The temporary: O_EXCL | O_NOFOLLOW in the SAME directory descriptor, so the
    // final rename never crosses a directory the caller did not verify.
    static std::atomic<unsigned long long> nextTmpId{ 1 };
    std::string tmp;
    int fd = -1;
    for( int attempt = 0; attempt < 16 && fd < 0; ++attempt ) {
        tmp = "." + mLeaf + ".rise-save-" + std::to_string( static_cast<long long>( ::getpid() ) ) + "-" +
              std::to_string( nextTmpId.fetch_add( 1, std::memory_order_relaxed ) );
        fd = ::openat( mDirFd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644 );
        if( fd < 0 && errno != EEXIST ) break;
    }
    if( fd < 0 ) {
        result.status = SaveResult::Status::Failed;
        result.errorMessage = std::string( "could not create a temporary beside '" ) + mFilePath + "': " + std::strerror( errno );
        return result;
    }
    std::size_t off = 0;
    bool ok = true;
    int writeErrno = 0;
    while( off < text.size() ) {
        const ssize_t n = ::write( fd, text.data() + off, text.size() - off );
        if( n < 0 ) {
            if( errno == EINTR ) continue;
            writeErrno = errno;
            ok = false;
            break;
        }
        off += static_cast<std::size_t>( n );
    }
    if( ok && ::fsync( fd ) != 0 ) { writeErrno = errno; ok = false; }
    ::close( fd );
    if( !ok ) {
        ::unlinkat( mDirFd, tmp.c_str(), 0 );
        result.status = SaveResult::Status::Failed;
        result.errorMessage = std::string( "write to temp file failed: " ) + std::strerror( writeErrno );
        return result;
    }

    // The EXCLUSIVE publish: never replaces an entry already at the leaf.
#if defined(__APPLE__)
    const bool published = ::renameatx_np( mDirFd, tmp.c_str(), mDirFd, mLeaf.c_str(), RENAME_EXCL ) == 0;
#else
    const bool published = ::linkat( mDirFd, tmp.c_str(), mDirFd, mLeaf.c_str(), 0 ) == 0;
#endif
    const int publishErrno = errno;
    ::unlinkat( mDirFd, tmp.c_str(), 0 );   // ENOENT after a rename; drops the temp name after a link
    if( !published ) {
        result.status = publishErrno == EEXIST ? SaveResult::Status::Refused : SaveResult::Status::Failed;
        result.errorMessage = publishErrno == EEXIST
            ? "save refused: '" + mFilePath + "' already exists (a new file is never written over an existing one)"
            : std::string( "could not publish '" ) + mFilePath + "': " + std::strerror( publishErrno );
        return result;
    }
    ::fsync( mDirFd );   // best effort, as AtomicWrite's directory fsync
    result.status = SaveResult::Status::Saved;
    return result;
#endif
}

SaveResult SaveEngine::Save()
{
    if( mDirFd >= 0 ) return SaveNewInDirectory_();

    SaveResult result;
    result.filePath = mFilePath;

    // The lease is reserved in the constructor, before the controller's
    // pre-IO test hook and before this method starts.  A second controller
    // therefore cannot slip through the same path while the first is paused
    // anywhere between snapshot capture and atomic publication.
    if( !mLease || !mLease->lock.owns_lock() ) {
        result.status = SaveResult::Status::Refused;
        result.errorMessage =
            "save refused: another save to '" + mFilePath +
            "' is already in progress";
        return result;
    }
    const std::string canonicalTarget = CanonicalSavePath( mResolvedFilePath );

    // ---- CST-Document save (the Model-B cutover's save side) -----------
    // The controller captured this immutable persistent-Document snapshot
    // under its mutation mutex.  File IO can therefore run unlocked without
    // borrowing the Job's replaceable pCstDocument or touching dirty state.
    // A concurrent edit lands on a newer head; RequestSave's publish step
    // detects that version change and leaves the editor dirty.

    // External-modification guard, IN-PLACE save only: if the loaded file
    // was edited on disk after load, an in-place re-serialize would clobber
    // those external edits with the in-memory CST -- refuse (§11.6).  A
    // Save-As writes a DIFFERENT file from the in-memory doc, so the loaded
    // file's on-disk state is irrelevant; only guard when writing back to
    // the loaded path.  The FileIdentity is captured at CST-load time
    // (Job::RefreshCstLoadFileIdentity) and read via GetCstLoadFileIdentity.
    {
        const FileIdentity& cstLoadIdent = mLoadedFileIdentity;
        if( cstLoadIdent.captured
            && CanonicalSavePath( cstLoadIdent.filePath ) == canonicalTarget ) {
            // Same capture implementation as the load-time baseline
            // (CaptureFileIdentity above) so every field compares
            // like-for-like -- including on Windows, where stat()'s
            // st_ino==0 previously made the file-id comparison vacuous.
            const FileIdentity cur = CaptureFileIdentity( mResolvedFilePath.c_str() );
            if( cur.captured ) {
                if( cur.sizeBytes != cstLoadIdent.sizeBytes || cur.mtimeSec != cstLoadIdent.mtimeSec
                    || cur.mtimeNsec != cstLoadIdent.mtimeNsec
                    || cur.deviceId != cstLoadIdent.deviceId
                    || cur.fileId != cstLoadIdent.fileId ) {
                    result.status = SaveResult::Status::Refused;
                    result.errorMessage =
                        "scene file '" + mFilePath + "' was modified externally between load and save "
                        "(metadata/file-id mismatch).  Saving would overwrite those external changes with the "
                        "in-memory scene.  Reload the file before saving.";
                    return result;
                }
            }
        }
    }

    const std::string text = RISE::Cst::SerializeCst( mDocument );

    // NoOp when the target already holds exactly these bytes (e.g. a save
    // with no pending edits).
    std::string existing, rerr;
    if( ReadFile( mResolvedFilePath, existing, rerr ) && existing == text ) {
        result.status = SaveResult::Status::NoOp;
        return result;
    }

    std::string werr;
    if( !AtomicWrite( mResolvedFilePath, text, werr ) ) {
        result.status = SaveResult::Status::Failed;
        result.errorMessage = werr;
        return result;
    }

    result.status = SaveResult::Status::Saved;
    return result;
}

}  // namespace RISE
