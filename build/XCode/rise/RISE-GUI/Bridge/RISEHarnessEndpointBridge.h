//
//  RISEHarnessEndpointBridge.h
//  Doc 92 S8: the APP-SCOPE harness endpoint (one per process) that a local
//  harness reaches through `rise mcp`.  Wraps RISE::Agent::AgentHarnessEndpoint
//  (src/Library/Agent/AgentHarnessEndpoint.h -- read its header for the
//  push-model threading and teardown argument).
//
//  It survives scene switches: the chat view model PUSHES each scene
//  (-attachSceneFromViewportBridge:scenePath:) when it opens and detaches it
//  (-detachScene) before the viewport bridge shuts down.  The endpoint never
//  calls back onto the main thread.  The port is sticky for the launch; the
//  token lives in the per-user discovery record (0600 file, 0700 directory)
//  and is never shown, logged or put on a command line.
//
//  MAIN THREAD ONLY.
//

#import <Foundation/Foundation.h>

@class RISEViewportBridge;

NS_ASSUME_NONNULL_BEGIN

/// The persisted "Harness access" setting (doc 92 S8 Review, S9 Full).
/// Full: the harness COMMITS edits (each one a labelled step on the
/// window's undo stack, listed in the activity feed); the app shows a
/// persistent pill with a one-click Revoke while it is on.
typedef NS_ENUM(NSInteger, RISEHarnessAccessMode) {
    RISEHarnessAccessOff    = 0,
    RISEHarnessAccessReview = 1,
    RISEHarnessAccessFull   = 2,
};

/// Doc 94 root approval (follow-up, 2026-12-12): a Full-control harness asked
/// to open or create a scene in a folder outside the project root.  RISE never
/// lets a harness pick its own root: the USER answers here (no MCP verb can).
@interface RISEHarnessRootRequest : NSObject
@property (nonatomic, readonly) uint64_t requestId;
/// The folder, resolved and absolute, that Allow makes the project root of
/// every connected Full-control harness (open, create and write files there).
@property (nonatomic, readonly, copy) NSString *folder;
/// The asking session's label (`harness:<name>#k`) -- harness-supplied text.
@property (nonatomic, readonly, copy) NSString *label;
/// YES for new_scene (create a scene), NO for open_scene.
@property (nonatomic, readonly) BOOL creates;
@end

@interface RISEHarnessEndpointBridge : NSObject

@property (class, nonatomic, readonly) RISEHarnessEndpointBridge *shared;

/// The mode actually in force (Off when stopped or after a failed start).
@property (nonatomic, readonly) RISEHarnessAccessMode accessMode;
@property (nonatomic, readonly) BOOL isRunning;
/// The bound loopback port (0 when stopped).
@property (nonatomic, readonly) NSUInteger port;
/// Why the last start failed ("" when it did not).
@property (nonatomic, readonly, copy) NSString *lastError;
/// The discovery record this process publishes ("" when stopped).
@property (nonatomic, readonly, copy) NSString *recordPath;
/// `Contents/MacOS/rise` inside this app bundle, or nil when it is absent
/// (a build without the embed phase).
@property (nonatomic, readonly, copy, nullable) NSString *embeddedCliPath;

/// Start (Review / Full), switch posture (Review <-> Full, keeping the port
/// and token; every harness session is dropped and rebuilt, clients
/// re-attach), or stop (Off -- THE REVOKE: no harness edit lands after it
/// begins, sessions are dropped and the record removed).  Re-applying the
/// current mode is a no-op.  NO with `lastError` set when a start fails.
- (BOOL)applyAccessMode:(RISEHarnessAccessMode)mode
    NS_SWIFT_NAME(apply(accessMode:));

/// Push the scene `vb` hosts.  Drops every harness session (clients
/// re-initialize; `rise mcp` applies its reset rule).
- (void)attachSceneFromViewportBridge:(RISEViewportBridge *)vb scenePath:(NSString *)scenePath
    NS_SWIFT_NAME(attachScene(viewportBridge:scenePath:));

/// Detach the scene: drains the one in-flight harness call and destroys
/// every session before returning.  Call BEFORE the viewport bridge's
/// -shutdown.
- (void)detachScene;

/// -detachScene, only when `controllerHandle` (a SceneEditController*) is
/// the attached scene's controller.  The viewport bridge's -shutdown calls it.
- (void)detachSceneIfControllerHandle:(void *)controllerHandle NS_SWIFT_UNAVAILABLE("ObjC++ only");

/// Doc 94 Q1: the user (or a scene change) cleared the log drawer; `read_log`
/// without a cursor then starts after this point, as the drawer does.
+ (void)noteLogDrawerCleared;

/// App termination: stop and remove the discovery record.
- (void)shutdown;

/// Doc 94 Q2: what a Full-control harness asked of the window's scene.
typedef NS_ENUM(NSInteger, RISEHarnessSceneRequestKind) {
    RISEHarnessSceneRequestOpen  = 0,   ///< open an existing file
    RISEHarnessSceneRequestNew   = 1,   ///< the file was just created: open it
    RISEHarnessSceneRequestClose = 2,   ///< Clear Scene
};

/// Doc 94 Q2: the window's handler for a harness's open_scene / new_scene /
/// close_scene.  Called on the MAIN queue with a request id; it must answer
/// promptly with -decideSceneRequest:... (the harness waits at most 5 s).
- (void)setSceneRequestHandler:(void (^ _Nullable)(uint64_t requestId))handler
    NS_SWIFT_NAME(setSceneRequestHandler(_:));

/// Doc 94 Q2: decide request `requestId`.  `refusal` non-empty: the window
/// refuses (said to the harness; `retriable` when it passes).  YES when the
/// request was accepted: carry it out now (`kind`, absolute `path`), exactly as
/// the user's own Open / Clear Scene, without any prompt.  NO: do nothing.
- (BOOL)decideSceneRequest:(uint64_t)requestId
                   refusal:(NSString *)refusal
                 retriable:(BOOL)retriable
                      kind:(RISEHarnessSceneRequestKind *)kind
                      path:(NSString * _Nullable * _Nonnull)path
    NS_SWIFT_NAME(decideSceneRequest(_:refusal:retriable:kind:path:));

/// Doc 94 Q2: an accepted open failed to load (the harness is told).
- (void)sceneLoadFailed;

/// Doc 94 root approval: called on the MAIN queue when a harness records a
/// folder request; read it with -pendingRootRequest.
- (void)setRootRequestHandler:(void (^ _Nullable)(void))handler
    NS_SWIFT_NAME(setRootRequestHandler(_:));

/// Doc 94 root approval: the folder request waiting for the user's answer
/// (nil = none: answered, expired after 5 minutes, or cleared by Revoke).
- (nullable RISEHarnessRootRequest *)pendingRootRequest;

/// Doc 94 root approval: the user's Allow (the folder becomes the project root
/// every connected Full-control harness may open, create and write files in,
/// until Revoke, quit or the user's own Open) or Deny.  Full control only.  NO when the request is no longer waiting (nothing changed).
- (BOOL)answerRootRequest:(uint64_t)requestId allow:(BOOL)allow
    NS_SWIFT_NAME(answerRootRequest(_:allow:));

/// Doc 94 Q5: the window's handler for a harness's view / select call.
/// Called on the MAIN queue with a request id; it must answer promptly with
/// -runViewRequest:... (the harness waits at most 5 s for it to be taken).
- (void)setViewRequestHandler:(void (^ _Nullable)(uint64_t requestId))handler
    NS_SWIFT_NAME(setViewRequestHandler(_:));

/// Doc 94 Q5: carry out view request `requestId` now, on the main thread, with
/// the user's own view setters.  `refusal` non-empty: the window refuses
/// (`retriable` when it passes).  YES when the view changed: re-read what the
/// window shows of it (modes, x-ray, pane chrome, named views, selection).
- (BOOL)runViewRequest:(uint64_t)requestId
               refusal:(NSString *)refusal
             retriable:(BOOL)retriable
    NS_SWIFT_NAME(runViewRequest(_:refusal:retriable:));

@end

NS_ASSUME_NONNULL_END
