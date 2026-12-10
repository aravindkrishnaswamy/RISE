//////////////////////////////////////////////////////////////////////
//
//  AgentMcpStdioProxy.cpp - see AgentMcpStdioProxy.h.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentMcpStdioProxy.h"

#include "AgentMcpAdapter.h"
#include "AgentSession.h"
#include "Json.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <istream>
#include <ostream>

#ifndef _WIN32
	#include <arpa/inet.h>
	#include <netinet/in.h>
	#include <sys/socket.h>
	#include <sys/time.h>
	#include <sys/types.h>
	#include <unistd.h>
#endif

namespace RISE
{
	namespace Agent
	{
		const char* const AgentMcpStdioProxy::kNoWindowMessage =
			"No RISE window is serving harness access. Open RISE, then Settings \xE2\x86\x92 Harness access.";

		namespace
		{
			const char* const kProxyInitId = "rise-mcp-proxy-initialize";
			const char* const kProxyToolsId = "rise-mcp-proxy-tools";

			std::string SuccessLine( const JsonValue& id, const JsonValue& result )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				o.set( "id", id );
				o.set( "result", result );
				return JsonSerialize( o );
			}

			std::string ErrorLine( const JsonValue& id, int code, const std::string& message )
			{
				JsonValue e = JsonValue::MakeObject();
				e.set( "code", JsonValue::MakeNumber( code ) );
				e.set( "message", JsonValue::MakeString( message ) );
				JsonValue o = JsonValue::MakeObject();
				o.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				o.set( "id", id );
				o.set( "error", e );
				return JsonSerialize( o );
			}

			//! A CallToolResult with isError:true and one text block.
			std::string ToolErrorLine( const JsonValue& id, const std::string& text )
			{
				JsonValue block = JsonValue::MakeObject();
				block.set( "type", JsonValue::MakeString( "text" ) );
				block.set( "text", JsonValue::MakeString( text ) );
				JsonValue content = JsonValue::MakeArray();
				content.push_back( block );
				JsonValue result = JsonValue::MakeObject();
				result.set( "content", content );
				result.set( "isError", JsonValue::MakeBool( true ) );
				return SuccessLine( id, result );
			}

			//! `result` with capabilities.tools.listChanged = true (the proxy
			//! emits notifications/tools/list_changed when attaching changes
			//! the tool set).
			JsonValue WithListChanged( const JsonValue& result )
			{
				JsonValue out = JsonValue::MakeObject();
				for( const auto& kv : result.members() ) {
					if( kv.first != "capabilities" ) { out.set( kv.first, kv.second ); continue; }
					JsonValue caps = JsonValue::MakeObject();
					for( const auto& ck : kv.second.members() ) {
						if( ck.first != "tools" ) caps.set( ck.first, ck.second );
					}
					JsonValue tools = JsonValue::MakeObject();
					tools.set( "listChanged", JsonValue::MakeBool( true ) );
					caps.set( "tools", tools );
					out.set( "capabilities", caps );
				}
				return out;
			}

			std::string ToolsDigestFromResponse( const std::string& responseLine )
			{
				JsonValue env;
				std::string err;
				if( !JsonParse( responseLine, env, err ) || !env.isObject() ) return std::string();
				const JsonValue* res = env.find( "result" );
				const JsonValue* tools = ( res && res->isObject() ) ? res->find( "tools" ) : nullptr;
				return ( tools && tools->isArray() ) ? JsonSerialize( *tools ) : std::string();
			}

			std::string BaseName( const std::string& path )
			{
				const std::size_t slash = path.find_last_of( "/\\" );
				return slash == std::string::npos ? path : path.substr( slash + 1 );
			}

			bool IsBlank( const std::string& line )
			{
				for( char c : line ) if( c != ' ' && c != '\t' && c != '\r' ) return false;
				return true;
			}

			std::string PeekMethod( const std::string& line )
			{
				JsonValue v;
				std::string err;
				if( !JsonParse( line, v, err ) || !v.isObject() ) return std::string();
				const JsonValue* m = v.find( "method" );
				return ( m && m->isString() ) ? m->asString() : std::string();
			}

#ifndef _WIN32
			bool EqualsNoCase( const std::string& a, const char* b )
			{
				const std::size_t n = std::strlen( b );
				if( a.size() != n ) return false;
				for( std::size_t i = 0; i < n; ++i ) {
					if( std::tolower( static_cast<unsigned char>( a[i] ) ) != std::tolower( static_cast<unsigned char>( b[i] ) ) ) return false;
				}
				return true;
			}
#endif
		}

		//////////////////////////////////////////////////////////////////
		// Arguments
		//////////////////////////////////////////////////////////////////

		std::string McpSubcommandUsage()
		{
			return
				"usage: rise mcp [--pid <n>] [--match <scene-substring>]\n"
				"       rise mcp --scene <file.RISEscene> [--read-only]\n"
				"\n"
				"  Speaks MCP (newline-delimited JSON-RPC) on stdin/stdout.\n"
				"  Without --scene: proxies to the running RISE window's harness endpoint\n"
				"  (Settings -> Harness access), found through its discovery record.  With\n"
				"  several windows, --pid or --match picks one; otherwise the newest wins.\n"
				"  With --scene: a headless session on that file (commits by default;\n"
				"  --read-only refuses every edit).\n"
				"\n"
				"  Connect Claude Code:  claude mcp add rise -- <path-to>/rise mcp\n";
		}

		bool ParseMcpSubcommandArgs( const std::vector<std::string>& args, McpSubcommandOptions& out, std::string& error )
		{
			McpSubcommandOptions o;
			for( std::size_t i = 0; i < args.size(); ++i ) {
				const std::string& a = args[i];
				auto takeValue = [&]( const char* flag, std::string& v ) -> bool {
					const std::string eq = std::string( flag ) + "=";
					if( a.compare( 0, eq.size(), eq ) == 0 ) { v = a.substr( eq.size() ); return true; }
					if( i + 1 >= args.size() ) { error = std::string( flag ) + " needs a value"; return false; }
					v = args[++i];
					return true;
				};
				auto is = [&]( const char* flag ) {
					const std::string f( flag );
					return a == f || a.compare( 0, f.size() + 1, f + "=" ) == 0;
				};
				if( a == "--help" || a == "-h" ) { o.help = true; }
				else if( is( "--scene" ) ) {
					if( !takeValue( "--scene", o.scenePath ) ) return false;
					if( o.scenePath.empty() ) { error = "--scene needs a file"; return false; }
				}
				else if( a == "--read-only" ) { o.readOnly = true; }
				else if( is( "--pid" ) ) {
					std::string v;
					if( !takeValue( "--pid", v ) ) return false;
					char* end = nullptr;
					errno = 0;
					const unsigned long long p = std::strtoull( v.c_str(), &end, 10 );
					if( v.empty() || errno != 0 || !end || *end != '\0' || p == 0 ) { error = "--pid needs a positive integer"; return false; }
					o.pid = static_cast<std::uint64_t>( p );
				}
				else if( is( "--match" ) ) {
					if( !takeValue( "--match", o.match ) ) return false;
				}
				else { error = "unknown argument `" + a + "`"; return false; }
			}
			if( o.readOnly && o.scenePath.empty() ) { error = "--read-only applies only with --scene"; return false; }
			if( !o.scenePath.empty() && ( o.pid != 0 || !o.match.empty() ) ) {
				error = "--pid/--match select a RISE window; they do not combine with --scene";
				return false;
			}
			out = o;
			return true;
		}

		//////////////////////////////////////////////////////////////////
		// Proxy
		//////////////////////////////////////////////////////////////////

		AgentMcpStdioProxy::AgentMcpStdioProxy( const McpSubcommandOptions& options )
			: mOptions( options )
			, mClientInitialized( false )
			, mSawInitializedNote( false )
			, mAttached( false )
			, mClientHasToolsList( false )
			, mCallTimeoutMs( 120000 )
		{
			if( mOptions.recordDir.empty() ) mOptions.recordDir = DefaultHarnessRecordDirectory();
			// Waiting mode serves the widest (full-control) tool set; attaching
			// to a Review window narrows it and emits list_changed.
			mWaitingAdapter.reset( new AgentMcpAdapter(
				std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, McpSessionClass::GuiFull ) );
			mWaitingAdapter->SetNoSessionMessage( kNoWindowMessage );
		}

		AgentMcpStdioProxy::~AgentMcpStdioProxy()
		{
		}

		std::string AgentMcpStdioProxy::TakeNotes()
		{
			std::string n;
			n.swap( mNotes );
			return n;
		}

		std::string AgentMcpStdioProxy::SceneLabel_() const
		{
			return mTarget.scene.empty() ? std::string( "no scene open" ) : BaseName( mTarget.scene );
		}

		bool AgentMcpStdioProxy::ResolveTarget_( AgentDiscoveryRecord& out )
		{
			std::string notes;
			std::vector<AgentDiscoveryRecord> live = ListLiveDiscoveryRecords( mOptions.recordDir, notes );
			// Waiting mode re-resolves on every request: say each thing once.
			if( !notes.empty() && notes != mLastNote ) mNotes += "rise mcp: " + notes + "\n";
			mLastNote = notes;
			std::vector<AgentDiscoveryRecord> pick;
			for( const AgentDiscoveryRecord& r : live ) {
				if( mOptions.pid != 0 && r.pid != mOptions.pid ) continue;
				if( !mOptions.match.empty() && r.scene.find( mOptions.match ) == std::string::npos ) continue;
				pick.push_back( r );
			}
			if( pick.empty() ) return false;
			if( pick.size() > 1 ) {
				mNotes += "rise mcp: " + std::to_string( pick.size() ) + " RISE windows serve harness access; "
				          "attaching to the newest (pid " + std::to_string( static_cast<unsigned long long>( pick[0].pid ) ) +
				          "); pass --pid or --match to choose\n";
			}
			out = pick[0];   // newest first
			return true;
		}

		void AgentMcpStdioProxy::Detach_()
		{
			mAttached = false;
			mSessionId.clear();
			mProtocolVersion.clear();
		}

		bool AgentMcpStdioProxy::Attach_( const AgentDiscoveryRecord& rec, JsonValue* initResultOut )
		{
			Detach_();
			mTarget = rec;

			JsonValue params;
			std::string perr;
			if( mClientInitParams.empty() || !JsonParse( mClientInitParams, params, perr ) || !params.isObject() ) {
				params = JsonValue::MakeObject();
				params.set( "protocolVersion", JsonValue::MakeString( "2025-06-18" ) );
				params.set( "capabilities", JsonValue::MakeObject() );
				JsonValue ci = JsonValue::MakeObject();
				ci.set( "name", JsonValue::MakeString( "rise-mcp" ) );
				params.set( "clientInfo", ci );
			}
			JsonValue req = JsonValue::MakeObject();
			req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
			req.set( "id", JsonValue::MakeString( kProxyInitId ) );
			req.set( "method", JsonValue::MakeString( "initialize" ) );
			req.set( "params", params );

			const HttpResult r = Post_( JsonSerialize( req ), /*withSession=*/false );
			if( r.outcome != SendOutcome::Ok || r.status != 200 || r.sessionIdHeader.empty() ) return false;
			JsonValue env;
			if( !JsonParse( r.body, env, perr ) || !env.isObject() ) return false;
			const JsonValue* result = env.find( "result" );
			if( !result || !result->isObject() ) return false;

			mSessionId = r.sessionIdHeader;
			mProtocolVersion = result->get( "protocolVersion" ).asString();
			mAttached = true;
			if( mSawInitializedNote ) {
				Post_( "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", true );
			}
			if( initResultOut ) *initResultOut = *result;
			return true;
		}

		bool AgentMcpStdioProxy::TargetIdentityChanged_()
		{
			AgentDiscoveryRecord now;
			std::string why;
			if( mTarget.path.empty() ) return true;
			if( ReadDiscoveryRecordFile( mTarget.path, now, why ) != DiscoveryReadResult::Ok ) return true;
			return now.pid != mTarget.pid || now.startStamp != mTarget.startStamp || now.scene != mTarget.scene;
		}

		std::string AgentMcpStdioProxy::FetchUpstreamToolsDigest_()
		{
			const std::string body = std::string( "{\"jsonrpc\":\"2.0\",\"id\":\"" ) + kProxyToolsId + "\",\"method\":\"tools/list\"}";
			const HttpResult r = Post_( body, true );
			if( r.outcome != SendOutcome::Ok || r.status != 200 ) return std::string();
			return ToolsDigestFromResponse( r.body );
		}

		void AgentMcpStdioProxy::MaybeNotifyListChanged_( std::vector<std::string>& out )
		{
			if( !mClientHasToolsList || !mAttached ) return;
			const std::string digest = FetchUpstreamToolsDigest_();
			if( digest.empty() || digest == mToolsDigest ) return;
			mToolsDigest = digest;
			out.push_back( "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}" );
		}

		std::vector<std::string> AgentMcpStdioProxy::HandleLine( const std::string& line )
		{
			std::vector<std::string> out;
			if( IsBlank( line ) ) return out;

			JsonValue req;
			std::string perr;
			if( !JsonParse( line, req, perr ) || !req.isObject() ) {
				// Malformed or a batch: the adapter's own error is the right answer.
				const std::string resp = mWaitingAdapter->HandleLine( line );
				if( !resp.empty() ) out.push_back( resp );
				return out;
			}
			const JsonValue* idp = req.find( "id" );
			const JsonValue* mp = req.find( "method" );
			const std::string method = ( mp && mp->isString() ) ? mp->asString() : std::string();

			// ---- Client notifications: forward when attached, never answer.
			if( !idp ) {
				if( method == "notifications/initialized" ) mSawInitializedNote = true;
				if( mAttached ) Post_( line, true );
				return out;
			}
			const JsonValue id = *idp;
			const JsonValue* pp = req.find( "params" );
			const JsonValue params = ( pp && pp->isObject() ) ? *pp : JsonValue::MakeObject();

			// ---- initialize: attach if a window is there, else answer locally.
			if( method == "initialize" ) {
				mClientInitParams = JsonSerialize( params );
				mClientInitialized = true;
				mSawInitializedNote = false;
				Detach_();
				AgentDiscoveryRecord rec;
				JsonValue initResult;
				if( ResolveTarget_( rec ) && Attach_( rec, &initResult ) ) {
					out.push_back( SuccessLine( id, WithListChanged( initResult ) ) );
					return out;
				}
				JsonValue env;
				const std::string local = mWaitingAdapter->HandleLine( line );
				if( JsonParse( local, env, perr ) && env.isObject() && env.find( "result" ) ) {
					out.push_back( SuccessLine( id, WithListChanged( env.get( "result" ) ) ) );
				} else {
					out.push_back( local );
				}
				return out;
			}

			if( method == "ping" ) {
				out.push_back( SuccessLine( id, JsonValue::MakeObject() ) );
				return out;
			}

			// ---- Waiting -> attached: re-resolve on every request.  The first
			// attach is not a reset (the client has seen no scene yet).
			if( !mAttached && mClientInitialized ) {
				AgentDiscoveryRecord rec;
				if( ResolveTarget_( rec ) && Attach_( rec, nullptr ) ) MaybeNotifyListChanged_( out );
			}

			const bool isToolsCall = ( method == "tools/call" );
			const std::string toolName = isToolsCall ? params.get( "name" ).asString() : std::string();
			const bool readSafe = !isToolsCall || AgentRpcVerbIsReadSafe( toolName );

			auto waitingAnswer = [&]() {
				if( isToolsCall ) { out.push_back( ToolErrorLine( id, kNoWindowMessage ) ); return; }
				const std::string resp = mWaitingAdapter->HandleLine( line );
				if( method == "tools/list" ) {
					const std::string d = ToolsDigestFromResponse( resp );
					if( !d.empty() ) { mToolsDigest = d; mClientHasToolsList = true; }
				}
				if( !resp.empty() ) out.push_back( resp );
			};
			auto relayOk = [&]( const HttpResult& r ) {
				if( method == "tools/list" ) {
					const std::string d = ToolsDigestFromResponse( r.body );
					if( !d.empty() ) { mToolsDigest = d; mClientHasToolsList = true; }
				}
				out.push_back( r.body );
			};
			auto resetError = [&]() {
				out.push_back( ToolErrorLine( id,
					"the RISE session was reset (scene " + SceneLabel_() + "); call read_document before editing" ) );
			};
			// Re-read the records and replay initialize only.
			auto reattach = [&]() -> bool {
				Detach_();
				AgentDiscoveryRecord rec;
				if( !ResolveTarget_( rec ) || !Attach_( rec, nullptr ) ) return false;
				MaybeNotifyListChanged_( out );
				return true;
			};

			if( !mAttached ) { waitingAnswer(); return out; }

			// A mutating call checks the record first: a new instance or a scene
			// switch is a reset even if the old session somehow still answers.
			if( !readSafe && TargetIdentityChanged_() ) {
				if( reattach() ) resetError();
				else out.push_back( ToolErrorLine( id, kNoWindowMessage ) );
				return out;
			}

			const HttpResult r = Post_( line, true );
			if( r.outcome == SendOutcome::Ok && r.status == 200 ) { relayOk( r ); return out; }

			const bool notRun = r.outcome == SendOutcome::NotDelivered ||
				( r.outcome == SendOutcome::Ok && ( r.status == 401 || r.status == 404 || r.status == 503 ) );
			const bool lost = r.outcome == SendOutcome::Lost;
			if( notRun || lost ) {
				if( !readSafe && lost ) {
					out.push_back( ToolErrorLine( id,
						"outcome unknown: RISE did not answer this " + toolName +
						" call (it may or may not have applied); call read_document" ) );
					return out;
				}
				const bool attached = reattach();
				if( !readSafe ) {
					if( attached ) resetError();
					else out.push_back( ToolErrorLine( id, kNoWindowMessage ) );
					return out;
				}
				if( !attached ) { waitingAnswer(); return out; }
				const HttpResult r2 = Post_( line, true );   // read-safe: retried ONCE
				if( r2.outcome == SendOutcome::Ok && r2.status == 200 ) { relayOk( r2 ); return out; }
				out.push_back( ErrorLine( id, -32603, "RISE did not answer after reconnecting (HTTP " +
					std::to_string( r2.status ) + ")" ) );
				return out;
			}

			out.push_back( ErrorLine( id, -32603, "RISE endpoint answered HTTP " + std::to_string( r.status ) +
				( r.body.empty() ? std::string() : ": " + r.body ) ) );
			return out;
		}

#ifdef _WIN32
		AgentMcpStdioProxy::HttpResult AgentMcpStdioProxy::Post_( const std::string&, bool )
		{
			return HttpResult();   // NotDelivered: proxy mode is POSIX-only
		}
#else
		AgentMcpStdioProxy::HttpResult AgentMcpStdioProxy::Post_( const std::string& body, bool withSession )
		{
			HttpResult res;
			const int s = socket( AF_INET, SOCK_STREAM, 0 );
			if( s < 0 ) return res;
#ifdef SO_NOSIGPIPE
			{
				int one = 1;
				setsockopt( s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof( one ) );
			}
#endif
			{
				struct timeval tv;
				tv.tv_sec = mCallTimeoutMs / 1000;
				tv.tv_usec = ( mCallTimeoutMs % 1000 ) * 1000;
				setsockopt( s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof( tv ) );
				setsockopt( s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof( tv ) );
			}
			struct sockaddr_in addr;
			std::memset( &addr, 0, sizeof( addr ) );
			addr.sin_family = AF_INET;
			addr.sin_port = htons( mTarget.port );
			inet_pton( AF_INET, "127.0.0.1", &addr.sin_addr );
			if( connect( s, reinterpret_cast<struct sockaddr*>( &addr ), sizeof( addr ) ) != 0 ) {
				close( s );
				return res;   // NotDelivered
			}

			std::string req = "POST /mcp HTTP/1.1\r\n";
			req += "Host: 127.0.0.1:" + std::to_string( mTarget.port ) + "\r\n";
			req += "Authorization: Bearer " + mTarget.token + "\r\n";
			req += "Content-Type: application/json\r\n";
			req += "Accept: application/json, text/event-stream\r\n";
			if( withSession && !mSessionId.empty() ) req += "Mcp-Session-Id: " + mSessionId + "\r\n";
			if( withSession && !mProtocolVersion.empty() ) req += "MCP-Protocol-Version: " + mProtocolVersion + "\r\n";
			req += "Content-Length: " + std::to_string( body.size() ) + "\r\n";
			req += "Connection: close\r\n\r\n";
			req += body;

#ifdef MSG_NOSIGNAL
			const int sendFlags = MSG_NOSIGNAL;
#else
			const int sendFlags = 0;
#endif
			std::size_t sent = 0;
			while( sent < req.size() ) {
				const ssize_t n = send( s, req.data() + sent, req.size() - sent, sendFlags );
				if( n < 0 && errno == EINTR ) continue;
				if( n <= 0 ) {
					// The server dispatches only a COMPLETE body, so a request cut
					// short here never ran -- unless its headers were refused first
					// (401/404), which is equally "not run".
					close( s );
					return res;
				}
				sent += static_cast<std::size_t>( n );
			}

			std::string raw;
			char buf[8192];
			for( ;; ) {
				const ssize_t n = recv( s, buf, sizeof( buf ), 0 );
				if( n < 0 && errno == EINTR ) continue;
				if( n <= 0 ) break;
				raw.append( buf, static_cast<std::size_t>( n ) );
			}
			close( s );

			res.outcome = SendOutcome::Lost;   // until proven complete
			const std::size_t headEnd = raw.find( "\r\n\r\n" );
			if( headEnd == std::string::npos ) return res;
			const std::string head = raw.substr( 0, headEnd );
			std::string bodyIn = raw.substr( headEnd + 4 );
			const std::size_t sp1 = head.find( ' ' );
			if( sp1 == std::string::npos ) return res;
			res.status = std::atoi( head.c_str() + sp1 + 1 );
			if( res.status <= 0 ) return res;

			long long contentLength = -1;
			std::size_t pos = head.find( "\r\n" );
			while( pos != std::string::npos ) {
				const std::size_t start = pos + 2;
				const std::size_t end = head.find( "\r\n", start );
				const std::string hl = head.substr( start, end == std::string::npos ? std::string::npos : end - start );
				const std::size_t colon = hl.find( ':' );
				if( colon != std::string::npos ) {
					const std::string key = hl.substr( 0, colon );
					std::string val = hl.substr( colon + 1 );
					const std::size_t a = val.find_first_not_of( " \t" );
					val = ( a == std::string::npos ) ? std::string() : val.substr( a );
					while( !val.empty() && ( val.back() == ' ' || val.back() == '\t' || val.back() == '\r' ) ) val.pop_back();
					if( EqualsNoCase( key, "content-length" ) ) contentLength = std::atoll( val.c_str() );
					else if( EqualsNoCase( key, "mcp-session-id" ) ) res.sessionIdHeader = val;
				}
				pos = end;
			}
			if( contentLength < 0 || bodyIn.size() < static_cast<std::size_t>( contentLength ) ) return res;   // Lost
			bodyIn.resize( static_cast<std::size_t>( contentLength ) );
			res.body = bodyIn;
			res.outcome = SendOutcome::Ok;
			return res;
		}
#endif

		//////////////////////////////////////////////////////////////////
		// Headless
		//////////////////////////////////////////////////////////////////

		AgentMcpHeadlessHost::AgentMcpHeadlessHost( const std::string& scenePath, bool readOnly )
			: mScenePath( scenePath )
			, mAutonomy( readOnly ? AgentAutonomy::Read : AgentAutonomy::Commit )
			, mLoaded( false )
			, mLoadAttempted( false )
		{
			mAdapter.reset( new AgentMcpAdapter( std::unique_ptr<AgentSession>(), mAutonomy, McpSessionClass::Headless ) );
		}

		AgentMcpHeadlessHost::~AgentMcpHeadlessHost()
		{
		}

		std::string AgentMcpHeadlessHost::TakeNotes()
		{
			std::string n;
			n.swap( mNotes );
			return n;
		}

		std::string AgentMcpHeadlessHost::HandleLine( const std::string& line )
		{
			// initialize, tools/list and ping never need the scene: the adapter
			// answers them from its class and autonomy alone.  The first tool
			// call loads it.
			if( !mLoadAttempted && PeekMethod( line ) == "tools/call" ) {
				mLoadAttempted = true;
				std::unique_ptr<AgentSession> session = AgentSession::LoadFromFile(
					mScenePath, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
				if( session ) {
					mAdapter.reset( new AgentMcpAdapter( std::move( session ), mAutonomy, McpSessionClass::Headless ) );
					mLoaded = true;
				} else {
					const std::string why = "could not load scene '" + mScenePath +
						"' (not a native-v7 .RISEscene, or a derive error); fix it and restart this MCP server";
					mAdapter->SetNoSessionMessage( why );
					mNotes += "rise mcp: " + why + "\n";
				}
			}
			return mAdapter->HandleLine( line );
		}

		//////////////////////////////////////////////////////////////////
		// rise mcp
		//////////////////////////////////////////////////////////////////

		int RunMcpSubcommand( const std::vector<std::string>& args, std::istream& in, std::ostream& out, std::ostream& err )
		{
			McpSubcommandOptions opt;
			std::string error;
			if( !ParseMcpSubcommandArgs( args, opt, error ) ) {
				err << "rise mcp: " << error << "\n" << McpSubcommandUsage();
				return 2;
			}
			if( opt.help ) {
				err << McpSubcommandUsage();
				return 0;
			}

			std::string line;
			if( !opt.scenePath.empty() ) {
				AgentMcpHeadlessHost host( opt.scenePath, opt.readOnly );
				while( std::getline( in, line ) ) {
					if( IsBlank( line ) ) continue;
					const std::string resp = host.HandleLine( line );
					const std::string notes = host.TakeNotes();
					if( !notes.empty() ) err << notes << std::flush;
					if( resp.empty() ) continue;
					out << resp << "\n" << std::flush;
				}
				return 0;
			}

#ifdef _WIN32
			err << "rise mcp: proxy mode is not supported on Windows; use --scene\n";
			return 1;
#else
			AgentMcpStdioProxy proxy( opt );
			while( std::getline( in, line ) ) {
				const std::vector<std::string> lines = proxy.HandleLine( line );
				const std::string notes = proxy.TakeNotes();
				if( !notes.empty() ) err << notes << std::flush;
				for( const std::string& l : lines ) out << l << "\n";
				out << std::flush;
			}
			return 0;
#endif
		}
	}
}
