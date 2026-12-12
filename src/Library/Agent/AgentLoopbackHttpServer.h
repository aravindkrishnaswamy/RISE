//////////////////////////////////////////////////////////////////////
//
//  AgentLoopbackHttpServer.h - loopback-only (127.0.0.1) HTTP/1.1
//    transport fronting an AgentMcpAdapter.
//
//    Transport & threading:
//      * Binds explicitly to INADDR_LOOPBACK (never INADDR_ANY/0.0.0.0).
//      * Minimal HTTP/1.1 (`Connection: close` on every response; no keep-alive,
//        chunked encoding, or pipelining).
//      * Single-threaded serial accept-handle loop (AgentMcpAdapter /
//        AgentRpcDispatcher are not thread-safe) with an atomic reentrancy
//        guard that aborts on concurrent HandleLine entry.
//
//    Security boundary (orthogonal to adapter autonomy):
//      * Per-launch CSPRNG bearer token checked in constant time via
//        `Authorization: Bearer <token>`.
//      * `Origin` (when present) and `Host` headers must name localhost /
//        127.0.0.1 to block browser DNS-rebinding attacks.
//      * Fixed wall-clock read/write deadlines (slow-loris protection) and a
//        global fixed-window rate limit on mutating MCP tool calls.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTLOOPBACKHTTPSERVER_
#define RISE_AGENT_AGENTLOOPBACKHTTPSERVER_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>

#include "AgentMcpAdapter.h"   // McpSessionClass; unique_ptr<AgentMcpAdapter> in the session map

#ifdef WIN32
	#include <winsock.h>
#else
	typedef int SOCKET;
#endif

namespace RISE
{
	namespace Agent
	{
		//! Doc 92 S6: factory for per-client sessions.  The server calls
		//! CreateAdapter when a client sends `initialize` (one adapter, so one
		//! AgentSession, per client) and OnSessionClosed after it has destroyed
		//! that adapter (DELETE, LRU eviction, idle expiry, DropAllSessions,
		//! shutdown); `label` is the session's `harness:<name>#k`.  The host must outlive the server.  Every callback runs
		//! with the server's session lock held: on the serve thread, or (doc 92
		//! S8) on the thread that called DropAllSessions.
		class IMcpSessionHost
		{
		public:
			virtual ~IMcpSessionHost() {}

			//! `clientName` is clientInfo.name already reduced to [A-Za-z0-9._-]
			//! and capped at 32 chars (never empty: "client" if nothing survived).
			//! Return null to refuse (the client gets 503).
			virtual std::unique_ptr<AgentMcpAdapter> CreateAdapter( const std::string& clientName ) = 0;

			virtual void OnSessionClosed( const std::string& sessionId, const std::string& label ) = 0;

			//! Sizes the mutating rate limit (GuiFull is trusted, so higher).
			virtual McpSessionClass SessionClass() const = 0;

			//! Doc 92 S8: asked before every sessioned request is served
			//! (initialize included).  False answers 503 without touching any
			//! adapter: the host is swapping its scene and the client must
			//! re-initialize.  It keeps a DropAllSessions caller's wait down to
			//! the ONE call already in flight.
			virtual bool AcceptDispatch() { return true; }

			//! Doc 92 S8: paired with every AcceptDispatch that returned true,
			//! once the request is finished (response sent or refused).
			virtual void EndDispatch() {}

			//! Doc 94 Q2: on the serve thread after every accepted dispatch, with NO lock held (the session
			//! lock is released and EndDispatch has run): the host may wait, bounded, for work the call
			//! started outside it (the window loading a scene) and return the response to send instead.
			virtual std::string AfterDispatch( const std::string& response ) { return response; }
		};

		//! Loopback-only HTTP/1.1 server fronting one borrowed AgentMcpAdapter.
		//! Serve() runs a serial accept-handle loop on one thread; Stop() is the
		//! only supported cross-thread call.
		class AgentLoopbackHttpServer
		{
		public:
			//! `adapter` is borrowed (must outlive server/Serve()). Only POST on
			//! `path` (default "/mcp") dispatches; other paths/methods return 404/405.
			//! SESSIONLESS: one adapter for every client, no Mcp-Session-Id
			//! (headless `--agent-http`).
			explicit AgentLoopbackHttpServer( AgentMcpAdapter* adapter,
			                                   const std::string& path = "/mcp" );

			//! Doc 92 S6: SESSIONED.  `initialize` mints a CSPRNG Mcp-Session-Id and a
			//! per-client adapter from `host` (borrowed, must outlive the server);
			//! every later request must carry it (missing -> 400, unknown or expired
			//! -> 404), DELETE closes it.  At most kMaxSessions (LRU eviction) and
			//! kSessionIdleExpiryMs idle expiry.  The session's label is
			//! `harness:<name>#k`.
			explicit AgentLoopbackHttpServer( IMcpSessionHost* host,
			                                   const std::string& path = "/mcp" );
			~AgentLoopbackHttpServer();

			AgentLoopbackHttpServer( const AgentLoopbackHttpServer& ) = delete;
			AgentLoopbackHttpServer& operator=( const AgentLoopbackHttpServer& ) = delete;

			//! Per-launch CSPRNG bearer token required via `Authorization: Bearer`.
			//! Production reads it once for the startup banner; never log or echo.
			const std::string& ForTest_Token() const { return mBearerToken; }

			//! Doc 92 S8: the same token, for the discovery record (a 0600 file
			//! in a private directory).  Immutable after construction, so any
			//! thread may read it.  Never log or echo.
			const std::string& Token() const { return mBearerToken; }

			//! Doc 92 S8: mutual proof of the token without sending it.  A client
			//! may authenticate with `Authorization: RISE-HMAC nonce=<hex>,
			//! mac=<ClientMac(token, nonce)>` (nonce 32..128 lowercase hex chars,
			//! fresh per request) instead of `Bearer <token>`; every response to
			//! such a request then carries `X-RISE-Proof: <ServerProof(token,
			//! nonce, status, Mcp-Session-Id or "", body)>`.  A process squatting
			//! the port learns neither the
			//! token nor a way to forge the proof, and the `rise mcp` proxy
			//! rejects any response without a valid one.
			static constexpr const char* kProofHeader = "X-RISE-Proof";
			static std::string HmacSha256Hex( const std::string& key, const std::string& message );
			static std::string ClientMac( const std::string& token, const std::string& nonce );
			static std::string ServerProof( const std::string& token, const std::string& nonce, int status,
			                                const std::string& sessionId, const std::string& responseBody );
			//! `bytes` CSPRNG bytes as lowercase hex.
			static std::string RandomHex( std::size_t bytes );
			static bool ParseHmacAuthorization( const std::string& value, std::string& nonce, std::string& mac );
			//! Constant-time check of a response's X-RISE-Proof.
			static bool VerifyServerProof( const std::string& token, const std::string& nonce, int status,
			                               const std::string& sessionId, const std::string& responseBody,
			                               const std::string& proof );

			//! Test seam exposing the TU-private constant-time string comparison.
			static bool ForTest_ConstantTimeEquals( const std::string& a, const std::string& b );

			//! Bind + listen on 127.0.0.1:`port` (`0` = OS ephemeral port). Never throws.
			bool Bind( unsigned short port );

			//! Actual bound port after Bind() (0 before/on failure).
			unsigned short BoundPort() const { return mBoundPort; }

			//! Actual dotted-quad bind address read via getsockname() (e.g. "127.0.0.1";
			//! "" before Bind()) for structural loopback-bind verification.
			std::string BoundAddress() const { return mBoundAddress; }

			bool IsBound() const;

			//! Serial accept-handle loop; returns cleanly after Stop() or socket close.
			void Serve();

			//! Thread-safe, idempotent shutdown signal that unblocks accept().
			void Stop();

			//! Max accepted request body (413 before allocation) and header block sizes.
			static constexpr std::size_t kMaxBodyBytes = 8u * 1024u * 1024u;
			static constexpr std::size_t kMaxHeaderBytes = 64u * 1024u;

			//! Total wall-clock deadlines (ms) for request read and per-response write
			//! (slow-loris cutoff; dispatch latency such as renders is excluded).
			static constexpr int kDefaultTotalRequestDeadlineMs = 15000;
			static constexpr int kDefaultTotalResponseWriteDeadlineMs = 15000;

			//! Global fixed-window rate limit on mutating MCP tool calls (HTTP-only;
			//! excess returns JSON-RPC error -32013 `kMutatingRateLimitExceeded`).
			//! A call is mutating iff its verb is NOT read-safe
			//! (`!AgentRpcVerbIsReadSafe`, doc 92 S6: no hand-kept list to drift).
			//! Sized per session class: 60/min, 600/min for GuiFull (trusted).
			static constexpr int kMutatingRateLimitWindowMs = 60000;
			static constexpr int kMutatingRateLimitMaxCalls = 60;
			static constexpr int kMutatingRateLimitMaxCallsFull = 600;

			//! Doc 92 S6: HTTP wait cap (ms) applied to every adapter this server
			//! fronts (the loop is serial, so waits are poll-only).
			static constexpr unsigned int kHttpWaitCapMs = 5000;

			//! Doc 92 S6 session limits.
			static constexpr std::size_t kMaxSessions = 4;
			static constexpr std::int64_t kSessionIdleExpiryMs = 30LL * 60LL * 1000LL;
			static constexpr std::size_t kMaxClientNameChars = 32;

			//! `clientInfo.name` reduced to [A-Za-z0-9._-], capped at
			//! kMaxClientNameChars; "client" if nothing survives.
			static std::string SanitizeClientName( const std::string& raw );

			//! Number of live sessions (0 for a sessionless server).  Thread-safe.
			std::size_t SessionCount() const;

			//! Doc 92 S8: close every session from ANY thread.  Takes the
			//! session lock, so it waits for the one dispatch in flight (the
			//! serve thread holds the lock from session lookup to the end of
			//! HandleLine), then destroys every adapter on THIS thread, calling
			//! OnSessionClosed for each.  `whileLocked`, if set, runs after the
			//! sessions are gone and before the lock is released: a host swaps
			//! its scene there so no session can be created against the old
			//! one in between.  Clients then get 404 and re-initialize.
			void DropAllSessions( const std::function<void()>& whileLocked = std::function<void()>() );

			//! Doc 94 Q2: DropAllSessions, except that the session labelled `keepLabel` keeps its id and
			//! label: its adapter (and AgentSession) is destroyed with the others, OnSessionClosed included,
			//! and after `whileLocked` it gets the adapter `rebuild` returns (built on the host's NEW scene),
			//! so the client that asked for the scene change goes on with the same Mcp-Session-Id.  A null
			//! `rebuild` result closes it after all.  No such session: exactly DropAllSessions.
			void DropAllSessionsKeeping( const std::string& keepLabel, const std::function<void()>& whileLocked,
			                             const std::function<std::unique_ptr<AgentMcpAdapter>()>& rebuild );

			//! Doc 93 P5: close the sessions idle for kSessionIdleExpiryMs, from any thread.  A request
			//! does the same first; this is for a client that died and sends none (what it started in the
			//! host must still end).  Waits for a dispatch in flight.
			void ExpireIdle();
			//! The `k` the next session's label gets.  A host that replaces its server carries it over, so a
			//! label names one session for the host's whole life.  Set before Serve.
			void SetNextClientOrdinal( unsigned int k ) { mNextClientOrdinal = k; }
			unsigned int NextClientOrdinal() const;

			//! Test seams (call before Serve() or between single-threaded test sections).
			void ForTest_SetTotalRequestDeadlineMs( int ms );
			void ForTest_SetTotalResponseWriteDeadlineMs( int ms );
			void ForTest_SetRateLimitClockFn( std::int64_t (*fn)() );
			void ForTest_ResetRateLimit();
			void ForTest_SetSessionClockFn( std::int64_t (*fn)() );

		private:
			AgentMcpAdapter*    mAdapter;      //!< borrowed (sessionless mode; null when sessioned)
			IMcpSessionHost*    mHost;         //!< borrowed (sessioned mode; null when sessionless)
			std::string         mPath;         //!< sole servable POST path
			std::string         mBearerToken;  //!< per-launch CSPRNG token

			//! Atomic because Stop() closes/stores from another thread while Serve() reads.
			std::atomic<SOCKET> mListenSock;
			unsigned short      mBoundPort;
			std::string         mBoundAddress;
			std::atomic<bool>   mStopRequested;
			std::atomic<bool>   mInsideHandleLine; //!< aborts on concurrent HandleLine entry

			// Single-threaded serving state (deadline overrides and fixed-window rate limiter).
			int mTotalRequestDeadlineMs;
			int mTotalResponseWriteDeadlineMs;
			std::int64_t mRateWindowStartMs;
			int          mRateWindowCount;
			bool         mRateWindowValid;         //!< distinguishes unset window from t == 0
			std::int64_t (*mRateLimitClockFn)();   //!< nullptr -> steady_clock

			struct Session
			{
				std::string                       id;
				std::string                       label;        //!< `harness:<name>#k`
				std::unique_ptr<AgentMcpAdapter>  adapter;
				std::int64_t                      lastUsedMs;
			};
			//! Doc 92 S8: guards mSessions and mNextClientOrdinal.  The serve
			//! thread holds it from session lookup/creation to the end of the
			//! dispatch, so DropAllSessions waits for an in-flight call.
			mutable std::mutex   mSessionMutex;
			std::list<Session>   mSessions;          //!< front = most recently used
			unsigned int         mNextClientOrdinal; //!< the k in `harness:<name>#k`
			std::int64_t       (*mSessionClockFn)(); //!< nullptr -> steady_clock

			void ServeOneConnection( SOCKET client );
			//! Runs adapter->HandleLine under reentrancy guard (an empty result is a
			//! notification: the caller answers HTTP 202 with no body).
			std::string DispatchGuarded( AgentMcpAdapter* adapter, const std::string& body );
			std::int64_t NowSessionMs() const;
			void ExpireIdleSessions();
			// The four below require mSessionMutex held.
			Session* FindSession( const std::string& id );   //!< bumps LRU; null if unknown
			bool CloseSession( const std::string& id );
			void CloseAllSessions();
			Session* CreateSession( const std::string& clientName );
			int RateLimitMaxCalls() const;
			std::chrono::steady_clock::time_point MakeResponseWriteDeadline() const;
			//! Doc 92 S8: SendAll, adding X-RISE-Proof when the request used RISE-HMAC.
			bool SendWithProof_( SOCKET client, const std::string& response );
			std::string mProofNonce;   //!< this connection's RISE-HMAC nonce ("" = Bearer); serve thread only
			bool CheckAndConsumeMutatingRateLimit();
		};
	}
}

#endif
