//
//  RISEHarnessEndpointBridge.mm
//  Doc 92 S8 -- see RISEHarnessEndpointBridge.h.
//

#import "RISEHarnessEndpointBridge.h"
#import "RISEViewportBridge.h"

#include "RISE_API.h"
#include "Interfaces/IJobPriv.h"
#include "SceneEditor/SceneEditController.h"
#include "Agent/AgentAppState.h"   // doc 94 Q1: the log ring read_log reads
#include "Agent/AgentHarnessEndpoint.h"

#include <cstdio>
#include <memory>
#include <string>

@interface RISEHarnessRootRequest ()
- (instancetype)initWithId:(uint64_t)requestId folder:(NSString *)folder label:(NSString *)label creates:(BOOL)creates;
@end

@implementation RISEHarnessRootRequest
- (instancetype)initWithId:(uint64_t)requestId folder:(NSString *)folder label:(NSString *)label creates:(BOOL)creates {
    self = [super init];
    if (self) {
        _requestId = requestId;
        _folder = [folder copy];
        _label = [label copy];
        _creates = creates;
    }
    return self;
}
@end

@implementation RISEHarnessEndpointBridge {
    std::unique_ptr<RISE::Agent::AgentHarnessEndpoint> _endpoint;
    NSString* _lastError;
}

+ (RISEHarnessEndpointBridge *)shared {
    static RISEHarnessEndpointBridge* instance = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ instance = [[RISEHarnessEndpointBridge alloc] init]; });
    return instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _endpoint.reset(new RISE::Agent::AgentHarnessEndpoint());
        _lastError = @"";
    }
    return self;
}

- (RISEHarnessAccessMode)accessMode {
    if (!_endpoint || !_endpoint->IsRunning()) return RISEHarnessAccessOff;
    return _endpoint->Access() == RISE::Agent::HarnessAccess::Full ? RISEHarnessAccessFull : RISEHarnessAccessReview;
}

- (BOOL)isRunning {
    return (_endpoint && _endpoint->IsRunning()) ? YES : NO;
}

- (NSUInteger)port {
    return _endpoint ? _endpoint->Port() : 0;
}

- (NSString *)lastError {
    return _lastError ?: @"";
}

- (NSString *)recordPath {
    if (!_endpoint) return @"";
    return [NSString stringWithUTF8String:_endpoint->RecordPath().c_str()] ?: @"";
}

- (nullable NSString *)embeddedCliPath {
    NSString* exeDir = [[[NSBundle mainBundle] executablePath] stringByDeletingLastPathComponent];
    if (!exeDir) return nil;
    NSString* cli = [exeDir stringByAppendingPathComponent:@"rise"];
    return [[NSFileManager defaultManager] isExecutableFileAtPath:cli] ? cli : nil;
}

- (BOOL)applyAccessMode:(RISEHarnessAccessMode)mode {
    if (!_endpoint) return NO;
    if (mode == RISEHarnessAccessOff) {
        _endpoint->Stop();   // Off is the revoke: record removed, sessions dropped
        _lastError = @"";
        return YES;
    }
    const RISE::Agent::HarnessAccess access =
        mode == RISEHarnessAccessFull ? RISE::Agent::HarnessAccess::Full : RISE::Agent::HarnessAccess::Review;
    if (_endpoint->IsRunning()) {
        // Doc 92 S9: Review <-> Full in place (port and token kept; sessions rebuilt).
        _endpoint->SetAccess(access);
        _lastError = @"";
        return YES;
    }

    int major = 0, minor = 0, revision = 0, build = 0;
    bool isDebug = false;
    RISE::RISE_API_GetVersion(&major, &minor, &revision, &build, &isDebug);
    char version[64];
    std::snprintf(version, sizeof(version), "%d.%d.%d", major, minor, revision);

    RISE::Agent::AgentHarnessEndpoint::StartOptions options;
    options.appVersion = version;
    std::string error;
    if (!_endpoint->Start(access, options, error)) {
        _lastError = [NSString stringWithUTF8String:error.c_str()] ?: @"could not start the harness endpoint";
        return NO;
    }
    _lastError = @"";
    return YES;
}

- (void)attachSceneFromViewportBridge:(RISEViewportBridge *)vb scenePath:(NSString *)scenePath {
    if (!_endpoint || !vb) return;
    RISE::Agent::AgentHarnessEndpoint::SceneSnapshot snapshot;
    snapshot.job = static_cast<RISE::IJobPriv*>(vb.harnessJobHandle);
    snapshot.controller = static_cast<RISE::SceneEditController*>(vb.harnessControllerHandle);
    const char* path = scenePath ? [scenePath UTF8String] : "";
    snapshot.scenePath = path ? path : "";
    if (!snapshot.job || !snapshot.controller) {
        _endpoint->DetachScene();
        return;
    }
    _endpoint->AttachScene(snapshot);
}

- (void)detachScene {
    if (_endpoint) _endpoint->DetachScene();
}

- (void)detachSceneIfControllerHandle:(void *)controllerHandle {
    if (_endpoint) _endpoint->DetachSceneIfController(static_cast<RISE::SceneEditController*>(controllerHandle));
}

+ (void)noteLogDrawerCleared {
    // Doc 94 Q1.  The first clear (a scene opening) also installs the ring, should the endpoint not
    // have been made yet: from then on it keeps what the drawer shows.
    RISE::Agent::AgentLogRing::Install();
    RISE::Agent::AgentLogRing::Instance().MarkCleared();
}

- (void)shutdown {
    if (_endpoint) _endpoint->Stop();
}

- (void)setSceneRequestHandler:(void (^ _Nullable)(uint64_t requestId))handler {
    if (!_endpoint) return;
    if (!handler) {
        _endpoint->SetSceneRequestHook(RISE::Agent::AgentHarnessEndpoint::SceneRequestHook());
        return;
    }
    void (^copied)(uint64_t) = [handler copy];
    // The hook runs on the endpoint's serve thread and must not block: post to the main queue.
    _endpoint->SetSceneRequestHook([copied](std::uint64_t requestId) {
        dispatch_async(dispatch_get_main_queue(), ^{ copied(requestId); });
    });
}

- (BOOL)decideSceneRequest:(uint64_t)requestId
                   refusal:(NSString *)refusal
                 retriable:(BOOL)retriable
                      kind:(RISEHarnessSceneRequestKind *)kind
                      path:(NSString * _Nullable * _Nonnull)path {
    if (path) *path = nil;
    if (!_endpoint) return NO;
    const char* why = refusal ? [refusal UTF8String] : "";
    RISE::Agent::AgentHarnessEndpoint::SceneRequestInfo info;
    if (!_endpoint->DecideSceneRequest(requestId, why ? why : "", retriable ? true : false, info)) return NO;
    if (kind) {
        switch (info.kind) {
            case RISE::Agent::AgentHarnessEndpoint::SceneRequestKind::Open:  *kind = RISEHarnessSceneRequestOpen;  break;
            case RISE::Agent::AgentHarnessEndpoint::SceneRequestKind::New:   *kind = RISEHarnessSceneRequestNew;   break;
            case RISE::Agent::AgentHarnessEndpoint::SceneRequestKind::Close: *kind = RISEHarnessSceneRequestClose; break;
        }
    }
    if (path) *path = [NSString stringWithUTF8String:info.path.c_str()];
    return YES;
}

- (void)sceneLoadFailed {
    if (_endpoint) _endpoint->SceneLoadFailed();
}

- (void)setRootRequestHandler:(void (^ _Nullable)(void))handler {
    if (!_endpoint) return;
    if (!handler) {
        _endpoint->SetRootRequestHook(RISE::Agent::AgentHarnessEndpoint::RootRequestHook());
        return;
    }
    void (^copied)(void) = [handler copy];
    // The hook runs on the endpoint's serve thread and must not block: post to the main queue.
    _endpoint->SetRootRequestHook([copied]() {
        dispatch_async(dispatch_get_main_queue(), ^{ copied(); });
    });
}

- (nullable RISEHarnessRootRequest *)pendingRootRequest {
    if (!_endpoint) return nil;
    RISE::Agent::AgentHarnessEndpoint::RootRequestInfo info;
    if (!_endpoint->PendingRootRequest(info)) return nil;
    NSString* folder = [NSString stringWithUTF8String:info.folder.c_str()];
    if (!folder) return nil;   // never show a folder the window cannot spell
    NSString* label = [NSString stringWithUTF8String:info.label.c_str()] ?: @"(unnamed harness)";
    return [[RISEHarnessRootRequest alloc] initWithId:info.id folder:folder label:label
                                              creates:info.kind == RISE::Agent::AgentHarnessEndpoint::SceneRequestKind::New];
}

- (BOOL)answerRootRequest:(uint64_t)requestId allow:(BOOL)allow {
    if (!_endpoint) return NO;
    return _endpoint->AnswerRootRequest(requestId, allow ? true : false) ? YES : NO;
}

- (void)setViewRequestHandler:(void (^ _Nullable)(uint64_t requestId))handler {
    if (!_endpoint) return;
    if (!handler) {
        _endpoint->SetViewRequestHook(RISE::Agent::AgentHarnessEndpoint::ViewRequestHook());
        return;
    }
    void (^copied)(uint64_t) = [handler copy];
    // The hook runs on the endpoint's serve thread and must not block: post to the main queue.
    _endpoint->SetViewRequestHook([copied](std::uint64_t requestId) {
        dispatch_async(dispatch_get_main_queue(), ^{ copied(requestId); });
    });
}

- (BOOL)runViewRequest:(uint64_t)requestId
               refusal:(NSString *)refusal
             retriable:(BOOL)retriable {
    if (!_endpoint) return NO;
    const char* why = refusal ? [refusal UTF8String] : "";
    return _endpoint->RunViewRequest(requestId, why ? why : "", retriable ? true : false) ? YES : NO;
}

@end
