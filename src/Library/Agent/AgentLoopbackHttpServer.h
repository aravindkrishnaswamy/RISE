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
#include <list>
#include <memory>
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
		//! that adapter (DELETE, LRU eviction, idle expiry, shutdown).  The host
		//! must outlive the server.  Both are called on the serve thread.
		class IMcpSessionHost
		{
		public:
			virtual ~IMcpSessionHost() {}

			//! `clientName` is clientInfo.name already reduced to [A-Za-z0-9._-]
			//! and capped at 32 chars (never empty: "client" if nothing survived).
			//! Return null to refuse (the client gets 503).
			virtual std::unique_ptr<AgentMcpAdapter> CreateAdapter( const std::string& clientName ) = 0;

			virtual void OnSessionClosed( const std::string& sessionId ) = 0;

			//! Sizes the mutating rate limit (GuiFull is trusted, so higher).
			virtual McpSessionClass SessionClass() const = 0;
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
			static const std::size_t kMaxBodyBytes = 8u * 1024u * 1024u;
			static const std::size_t kMaxHeaderBytes = 64u * 1024u;

			//! Total wall-clock deadlines (ms) for request read and per-response write
			//! (slow-loris cutoff; dispatch latency such as renders is excluded).
			static const int kDefaultTotalRequestDeadlineMs = 15000;
			static const int kDefaultTotalResponseWriteDeadlineMs = 15000;

			//! Global fixed-window rate limit on mutating MCP tool calls (HTTP-only;
			//! excess returns JSON-RPC error -32013 `kMutatingRateLimitExceeded`).
			//! A call is mutating iff its verb is NOT read-safe
			//! (`!AgentRpcVerbIsReadSafe`, doc 92 S6: no hand-kept list to drift).
			//! Sized per session class: 60/min, 600/min for GuiFull (trusted).
			static const int kMutatingRateLimitWindowMs = 60000;
			static const int kMutatingRateLimitMaxCalls = 60;
			static const int kMutatingRateLimitMaxCallsFull = 600;

			//! Doc 92 S6: HTTP wait cap (ms) applied to every adapter this server
			//! fronts (the loop is serial, so waits are poll-only).
			static const unsigned int kHttpWaitCapMs = 5000;

			//! Doc 92 S6 session limits.
			static const std::size_t kMaxSessions = 4;
			static const std::int64_t kSessionIdleExpiryMs = 30LL * 60LL * 1000LL;
			static const std::size_t kMaxClientNameChars = 32;

			//! `clientInfo.name` reduced to [A-Za-z0-9._-], capped at
			//! kMaxClientNameChars; "client" if nothing survives.
			static std::string SanitizeClientName( const std::string& raw );

			//! Number of live sessions (0 for a sessionless server).
			std::size_t SessionCount() const { return mSessions.size(); }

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
				std::unique_ptr<AgentMcpAdapter>  adapter;
				std::int64_t                      lastUsedMs;
			};
			std::list<Session>   mSessions;          //!< front = most recently used
			unsigned int         mNextClientOrdinal; //!< the k in `harness:<name>#k`
			std::int64_t       (*mSessionClockFn)(); //!< nullptr -> steady_clock

			void ServeOneConnection( SOCKET client );
			//! Runs adapter->HandleLine under reentrancy guard (an empty result is a
			//! notification: the caller answers HTTP 202 with no body).
			std::string DispatchGuarded( AgentMcpAdapter* adapter, const std::string& body );
			std::int64_t NowSessionMs() const;
			void ExpireIdleSessions();
			Session* FindSession( const std::string& id );   //!< bumps LRU; null if unknown
			bool CloseSession( const std::string& id );
			void CloseAllSessions();
			Session* CreateSession( const std::string& clientName );
			int RateLimitMaxCalls() const;
			std::chrono::steady_clock::time_point MakeResponseWriteDeadline() const;
			bool CheckAndConsumeMutatingRateLimit();
		};
	}
}

#endif
