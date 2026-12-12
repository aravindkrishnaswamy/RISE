//////////////////////////////////////////////////////////////////////
//
//  AgentMcpStdioProxy.cpp - see AgentMcpStdioProxy.h.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentMcpStdioProxy.h"

#include "AgentLoopbackHttpServer.h"   // RISE-HMAC helpers
#include "AgentMcpAdapter.h"
#include "AgentSession.h"
#include "Json.h"

#include <cctype>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
		const char* const AgentMcpStdioProxy::kBusyMessage =
			"RISE is switching scenes; retry in a moment, then call read_document";
		const char* const AgentMcpStdioProxy::kNotAuthenticMessage =
			"the process on RISE's port did not prove it is RISE (wrong or missing X-RISE-Proof); "
			"nothing was applied. Check that RISE is running with Harness access on";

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
				"       rise mcp --scene <file.RISEscene> [--read-only] [--root <dir>] [--trajectory-dir <dir>]\n"
				"       rise mcp --new <file.RISEscene> [--root <dir>] [--trajectory-dir <dir>]\n"
				"\n"
				"  Speaks MCP (newline-delimited JSON-RPC) on stdin/stdout.\n"
				"  Without --scene: proxies to the running RISE window's harness endpoint\n"
				"  (Settings -> Harness access), found through its discovery record.  With\n"
				"  several windows, --pid or --match picks one; otherwise the newest wins.\n"
				"  With --scene: a headless session on that file (commits by default;\n"
				"  --read-only refuses every edit).  With --new: the same, on a NEW file\n"
				"  created from the empty starter (it must not exist yet).  The project\n"
				"  root (where save_scene{copyTo} and new_scene may write) is the scene's\n"
				"  directory; --root <dir> overrides it.  --trajectory-dir (or the\n"
				"  RISE_MCP_TRAJECTORY_DIR environment variable) records the session's\n"
				"  tool calls as a trajectory plus a final-scene file, for eval grading.\n"
				"\n"
				"  Connect Claude Code:  claude mcp add rise -- <path-to>/rise mcp\n";
		}

		bool ParseMcpSubcommandArgs( const std::vector<std::string>& args, McpSubcommandOptions& out, std::string& error )
		{
			McpSubcommandOptions o;
			int sceneCount = 0, newCount = 0;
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
					++sceneCount;
				}
				else if( is( "--new" ) ) {
					if( !takeValue( "--new", o.scenePath ) ) return false;
					if( o.scenePath.empty() ) { error = "--new needs a file"; return false; }
					o.createNew = true;
					++newCount;
				}
				else if( is( "--root" ) ) {
					if( !takeValue( "--root", o.root ) ) return false;
					if( o.root.empty() ) { error = "--root needs a directory"; return false; }
				}
				else if( a == "--read-only" ) { o.readOnly = true; }
				else if( is( "--trajectory-dir" ) ) {
					if( !takeValue( "--trajectory-dir", o.trajectoryDir ) ) return false;
					if( o.trajectoryDir.empty() ) { error = "--trajectory-dir needs a directory"; return false; }
				}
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
			if( sceneCount + newCount > 1 ) { error = "give one of --scene or --new, once"; return false; }
			if( o.createNew && o.readOnly ) { error = "--read-only cannot create a scene; drop --read-only, or use --scene"; return false; }
			if( !o.root.empty() && o.scenePath.empty() ) { error = "--root applies only with --scene or --new"; return false; }
			if( o.readOnly && o.scenePath.empty() ) { error = "--read-only applies only with --scene"; return false; }
			if( !o.trajectoryDir.empty() && o.scenePath.empty() ) { error = "--trajectory-dir applies only with --scene or --new"; return false; }
			if( !o.scenePath.empty() && ( o.pid != 0 || !o.match.empty() ) ) {
				error = "--pid/--match select a RISE window; they do not combine with --scene or --new";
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
			, mEverAttached( false )
			, mResetPending( false )
			, mClientHasToolsList( false )
			, mCallTimeoutMs( 120000 )
			, mBusyBackoffMs( 150 )
		{
			if( mOptions.recordDir.empty() ) mOptions.recordDir = DefaultHarnessRecordDirectory();
			// Waiting mode serves the widest (full-control) tool set; attaching
			// to a Review window narrows it and emits list_changed.  Its
			// `instructions` are NOT used: see WaitingProxyInstructions.
			mWaitingAdapter.reset( new AgentMcpAdapter(
				std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, McpSessionClass::GuiFull ) );
			mWaitingAdapter->SetNoSessionMessage( kNoWindowMessage );
		}

		AgentMcpStdioProxy::~AgentMcpStdioProxy()
		{
			Close();
		}

		void AgentMcpStdioProxy::Close()
		{
			Detach_();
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

		bool AgentMcpStdioProxy::ResolveTarget_( AgentDiscoveryRecord& out, std::uint64_t preferPid )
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
			// The window we were talking to, while it lives, beats a newer one.
			if( preferPid != 0 ) {
				for( const AgentDiscoveryRecord& r : pick ) {
					if( r.pid == preferPid ) { out = r; return true; }
				}
			}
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
			// Best effort, short: free the endpoint's session slot -- but only on
			// the endpoint the record still names (same re-check as every other
			// send); if it changed, the old server is gone and the port may not
			// be RISE's any more.
			if( mAttached && !mSessionId.empty() && TargetStillCurrent_() ) {
				Request_( "DELETE", std::string(), /*withSession=*/true, /*verifyProof=*/false, 1000 );
			}
			mAttached = false;
			mSessionId.clear();
			mProtocolVersion.clear();
		}

		bool AgentMcpStdioProxy::Attach_( const AgentDiscoveryRecord& rec, JsonValue* initResultOut )
		{
			Detach_();
			mTarget = rec;
			mOwnSceneChange = false;   // doc 94 Q2: a fresh session owes nothing to an earlier one's request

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
			if( r.outcome == SendOutcome::NotAuthentic ) {
				mNotes += "rise mcp: the process on 127.0.0.1:" + std::to_string( rec.port ) +
				          " did not prove it is RISE; not using it\n";
				return false;
			}
			if( r.outcome != SendOutcome::Ok || r.status != 200 || r.sessionIdHeader.empty() ) return false;
			JsonValue env;
			if( !JsonParse( r.body, env, perr ) || !env.isObject() ) return false;
			const JsonValue* result = env.find( "result" );
			if( !result || !result->isObject() ) return false;

			mSessionId = r.sessionIdHeader;
			mProtocolVersion = result->get( "protocolVersion" ).asString();
			mAttached = true;
			// Any attach after an earlier one is a reset, whatever noticed it:
			// the session (and possibly the process, scene or generation) the
			// client's edits were based on is gone.
			if( mEverAttached ) mResetPending = true;
			mEverAttached = true;
			if( mSawInitializedNote ) {
				Post_( "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", true );
			}
			if( initResultOut ) *initResultOut = *result;
			return true;
		}

		bool AgentMcpStdioProxy::Reattach_( std::vector<std::string>& out )
		{
			const std::uint64_t prefer = mTarget.pid;
			Detach_();
			AgentDiscoveryRecord rec;
			if( !ResolveTarget_( rec, prefer ) || !Attach_( rec, nullptr ) ) return false;
			MaybeNotifyListChanged_( out );
			return true;
		}

		bool AgentMcpStdioProxy::TargetStillCurrent_()
		{
			if( mTarget.path.empty() ) return false;
			AgentDiscoveryRecord now;
			std::string why;
			if( ReadDiscoveryRecordFile( mTarget.path, now, why ) != DiscoveryReadResult::Ok ) return false;
			return now.pid == mTarget.pid && now.startStamp == mTarget.startStamp && now.scene == mTarget.scene &&
			       now.generation == mTarget.generation && now.port == mTarget.port && now.token == mTarget.token;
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
				if( mAttached && TargetStillCurrent_() ) Post_( line, true );
				return out;
			}
			const JsonValue id = *idp;
			const JsonValue* pp = req.find( "params" );
			const JsonValue params = ( pp && pp->isObject() ) ? *pp : JsonValue::MakeObject();

			// ---- initialize: a NEW client session.  Attach if a window is
			// there, else answer locally (posture-neutral instructions).
			if( method == "initialize" ) {
				Detach_();   // DELETEs the previous client session's upstream session
				mClientInitParams = JsonSerialize( params );
				mClientInitialized = true;
				mSawInitializedNote = false;
				mEverAttached = false;
				mResetPending = false;
				AgentDiscoveryRecord rec;
				JsonValue initResult;
				if( ResolveTarget_( rec, 0 ) && Attach_( rec, &initResult ) ) {
					out.push_back( SuccessLine( id, WithListChanged( initResult ) ) );
					return out;
				}
				JsonValue env;
				const std::string local = mWaitingAdapter->HandleLine( line );
				if( JsonParse( local, env, perr ) && env.isObject() && env.find( "result" ) ) {
					// The waiting adapter is GuiFull (for its tool list); its
					// FULL CONTROL instructions must not reach a client that will
					// attach to a Review window.
					JsonValue result = JsonValue::MakeObject();
					for( const auto& kv : env.get( "result" ).members() ) {
						if( kv.first != "instructions" ) result.set( kv.first, kv.second );
					}
					result.set( "instructions", JsonValue::MakeString( AgentMcpAdapter::WaitingProxyInstructions() ) );
					out.push_back( SuccessLine( id, WithListChanged( result ) ) );
				} else {
					out.push_back( local );
				}
				return out;
			}

			if( method == "ping" ) {
				out.push_back( SuccessLine( id, JsonValue::MakeObject() ) );
				return out;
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
				// The ONE thing that clears a pending reset: the client has read
				// the document of the session it is now talking to.
				if( toolName == "read_document" ) {
					JsonValue env;
					std::string e;
					if( JsonParse( r.body, env, e ) && env.isObject() && env.find( "result" ) &&
					    !env.get( "result" ).get( "isError" ).asBool( true ) ) {
						mResetPending = false;
					}
				}
				// Doc 94 Q2: an accepted scene change of this client's own (see mOwnSceneChange).
				if( toolName == "open_scene" || toolName == "new_scene" || toolName == "close_scene" ) {
					JsonValue env, inner;
					std::string e;
					if( JsonParse( r.body, env, e ) && env.isObject() && !env.get( "result" ).get( "isError" ).asBool( true ) ) {
						const JsonValue& content = env.get( "result" ).get( "content" );
						if( content.isArray() && content.size() > 0 &&
						    JsonParse( content.at( 0 ).get( "text" ).asString(), inner, e ) && inner.isObject() &&
						    inner.get( "ok" ).asBool( false ) && inner.has( "status" ) )
							mOwnSceneChange = true;
					}
				}
				out.push_back( r.body );
			};
			auto resetError = [&]() {
				out.push_back( ToolErrorLine( id,
					"the RISE session was reset (scene " + SceneLabel_() + "); call read_document before editing" ) );
			};

			if( !mClientInitialized ) { waitingAnswer(); return out; }

			// ---- Target validation, before EVERY forwarded call: the record
			// must still name exactly this (pid, stamp, scene, generation,
			// port, token).  Anything else is a re-attach (and a reset).
			if( mAttached && !TargetStillCurrent_() ) {
				// Doc 94 Q2: after this client's own accepted scene change, the same window's new record is
				// adopted and the session kept (the endpoint kept it; a 404 below re-attaches if not).
				AgentDiscoveryRecord now;
				std::string why;
				if( mOwnSceneChange && ReadDiscoveryRecordFile( mTarget.path, now, why ) == DiscoveryReadResult::Ok &&
				    now.pid == mTarget.pid && now.startStamp == mTarget.startStamp && now.port == mTarget.port &&
				    now.token == mTarget.token && now.mode == mTarget.mode ) {
					now.path = mTarget.path;
					mTarget = now;
				} else {
					mOwnSceneChange = false;
					Reattach_( out );
				}
			}
			// Waiting -> attached.  The first attach is not a reset.
			if( !mAttached ) {
				AgentDiscoveryRecord rec;
				if( ResolveTarget_( rec, 0 ) && Attach_( rec, nullptr ) ) MaybeNotifyListChanged_( out );
			}
			if( !mAttached ) { waitingAnswer(); return out; }

			if( !readSafe && mResetPending ) { resetError(); return out; }

			int busyTries = 0;
			bool retriedRead = false;
			for( ;; ) {
				const HttpResult r = Post_( line, true );
				if( r.outcome == SendOutcome::Ok && r.status == 200 ) { relayOk( r ); return out; }

				if( r.outcome == SendOutcome::NotAuthentic ) {
					// Not RISE: never relay it.  The request carried no token.
					mNotes += "rise mcp: the process on 127.0.0.1:" + std::to_string( mTarget.port ) +
					          " did not prove it is RISE; detached\n";
					mAttached = false;   // no DELETE to an impostor
					mSessionId.clear();
					out.push_back( ToolErrorLine( id, kNotAuthenticMessage ) );
					if( !isToolsCall ) { out.pop_back(); out.push_back( ErrorLine( id, -32603, kNotAuthenticMessage ) ); }
					return out;
				}

				if( r.outcome == SendOutcome::Ok && r.status == 503 && busyTries < 3 ) {
					// The window is switching scenes: retry shortly.
					std::this_thread::sleep_for( std::chrono::milliseconds( mBusyBackoffMs << busyTries ) );
					++busyTries;
					continue;
				}
				if( r.outcome == SendOutcome::Ok && r.status == 503 ) {
					if( isToolsCall ) out.push_back( ToolErrorLine( id, kBusyMessage ) );
					else out.push_back( ErrorLine( id, -32603, kBusyMessage ) );
					return out;
				}

				const bool notRun = r.outcome == SendOutcome::NotDelivered ||
					( r.outcome == SendOutcome::Ok && ( r.status == 401 || r.status == 404 ) );
				const bool lost = r.outcome == SendOutcome::Lost;
				if( notRun || lost ) {
					if( !readSafe && lost ) {
						out.push_back( ToolErrorLine( id,
							"outcome unknown: RISE did not answer this " + toolName +
							" call (it may or may not have applied); call read_document" ) );
						return out;
					}
					const bool attached = Reattach_( out );
					if( !readSafe ) {
						if( attached ) resetError();
						else out.push_back( ToolErrorLine( id, kNoWindowMessage ) );
						return out;
					}
					if( !attached ) { waitingAnswer(); return out; }
					if( retriedRead ) {
						out.push_back( ErrorLine( id, -32603, "RISE did not answer after reconnecting (HTTP " +
							std::to_string( r.status ) + ")" ) );
						return out;
					}
					retriedRead = true;   // read-safe: retried ONCE
					continue;
				}

				out.push_back( ErrorLine( id, -32603, "RISE endpoint answered HTTP " + std::to_string( r.status ) +
					( r.body.empty() ? std::string() : ": " + r.body ) ) );
				return out;
			}
		}

		AgentMcpStdioProxy::HttpResult AgentMcpStdioProxy::Post_( const std::string& body, bool withSession )
		{
			return Request_( "POST", body, withSession, /*verifyProof=*/true, mCallTimeoutMs );
		}

#ifdef _WIN32
		AgentMcpStdioProxy::HttpResult AgentMcpStdioProxy::Request_( const std::string&, const std::string&, bool, bool, int )
		{
			return HttpResult();   // NotDelivered: proxy mode is POSIX-only
		}
#else
		AgentMcpStdioProxy::HttpResult AgentMcpStdioProxy::Request_( const std::string& method, const std::string& body,
		                                                             bool withSession, bool verifyProof, int timeoutMs )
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
				tv.tv_sec = timeoutMs / 1000;
				tv.tv_usec = ( timeoutMs % 1000 ) * 1000;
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

			// RISE-HMAC: prove the token without sending it; the server proves
			// it back over this nonce and the response body.
			const std::string nonce = AgentLoopbackHttpServer::RandomHex( 16 );
			std::string req = method + " /mcp HTTP/1.1\r\n";
			req += "Host: 127.0.0.1:" + std::to_string( mTarget.port ) + "\r\n";
			req += "Authorization: RISE-HMAC nonce=" + nonce + ", mac=" +
			       AgentLoopbackHttpServer::ClientMac( mTarget.token, nonce ) + "\r\n";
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
			std::string proof;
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
					else if( EqualsNoCase( key, AgentLoopbackHttpServer::kProofHeader ) ) proof = val;
				}
				pos = end;
			}
			if( contentLength < 0 || bodyIn.size() < static_cast<std::size_t>( contentLength ) ) return res;   // Lost
			bodyIn.resize( static_cast<std::size_t>( contentLength ) );

			// A 401 comes before authentication, so it carries no proof; it is
			// relayed only as "not run".  Everything else must prove itself.
			if( verifyProof && res.status != 401 &&
			    !AgentLoopbackHttpServer::VerifyServerProof( mTarget.token, nonce, res.status, res.sessionIdHeader,
			                                                 bodyIn, proof ) ) {
				res.outcome = SendOutcome::NotAuthentic;
				res.body.clear();
				res.sessionIdHeader.clear();
				return res;
			}
			res.body = bodyIn;
			res.outcome = SendOutcome::Ok;
			return res;
		}
#endif

		//////////////////////////////////////////////////////////////////
		// Headless
		//////////////////////////////////////////////////////////////////

		AgentMcpHeadlessHost::AgentMcpHeadlessHost( const std::string& scenePath, bool readOnly, const std::string& trajectoryDir,
		                                            bool createNew, const std::string& root )
			: mScenePath( scenePath )
			, mCreateNew( createNew )
			, mRoot( root )
			, mAutonomy( readOnly ? AgentAutonomy::Read : AgentAutonomy::Commit )
			, mLoaded( false )
			, mLoadAttempted( false )
			, mSidecarRevision( 0 )
			, mSidecarUuid( 0 )
		{
			if( !trajectoryDir.empty() ) {
				// Doc 92 S14.  Two files per session under the directory: the
				// ChatTrajectory-schema JSONL and a final-scene sidecar rewritten
				// on every head advance, so a harness that kills this process
				// without closing stdin still leaves its final scene on disk.
				ChatTrajectoryConfig cfg;
				cfg.traceId = MakeTrajectoryTraceId();
				cfg.scenePath = scenePath;
				const std::filesystem::path dir( trajectoryDir );
				mTrajectoryPath = ( dir / ( "mcp-" + cfg.traceId + ".trajectory.jsonl" ) ).string();
				mSceneSidecarPath = ( dir / ( "mcp-" + cfg.traceId + ".scene.RISEscene" ) ).string();
				mTrajectory.reset( new McpTrajectoryRecorder( MakeTrajectoryFileSink( mTrajectoryPath ), cfg ) );
				mNotes += "rise mcp: recording trajectory to " + mTrajectoryPath + "\n";
			}
			mAdapter.reset( new AgentMcpAdapter( std::unique_ptr<AgentSession>(), mAutonomy, McpSessionClass::Headless ) );
			mAdapter->SetReadOnlyFlagWording( readOnly );
			AttachTrajectory();
		}

		AgentMcpHeadlessHost::~AgentMcpHeadlessHost()
		{
			FinishTrajectory();
		}

		void AgentMcpHeadlessHost::AttachTrajectory()
		{
			if( mTrajectory ) mAdapter->SetTrajectory( mTrajectory );
		}

		void AgentMcpHeadlessHost::AfterLine()
		{
			if( !mTrajectory || !mLoaded ) return;
			AgentSession* s = mAdapter->Session();
			if( !s ) return;
			const RISE::Cst::CstHeadVersion hv = s->HeadVersion();
			if( hv.uuid == mSidecarUuid && hv.revision == mSidecarRevision ) return;
			mSidecarUuid = hv.uuid;
			mSidecarRevision = hv.revision;
			WriteSidecar( s->ReadDocument() );
		}

		void AgentMcpHeadlessHost::WriteSidecar( const std::string& text )
		{
			// Write a temp file beside the target, then rename it over: a reader
			// (the grader) never sees a half-written scene, even if this process is
			// killed mid-write.
			try {
				const std::filesystem::path target( mSceneSidecarPath );
				std::error_code ec;
				std::filesystem::create_directories( target.parent_path(), ec );
				const std::filesystem::path tmp( mSceneSidecarPath + ".tmp" );
				{
					std::ofstream f( tmp.string().c_str(), std::ios::binary | std::ios::trunc );
					if( !f ) return;
					f << text;
					f.flush();
					if( !f ) { f.close(); std::filesystem::remove( tmp, ec ); return; }
				}
				std::filesystem::rename( tmp, target, ec );
				if( ec ) std::filesystem::remove( tmp, ec );
			}
			catch( ... ) {}   // recording never disrupts the session
		}

		void AgentMcpHeadlessHost::FinishTrajectory()
		{
			if( !mTrajectory ) return;
			AgentSession* s = mAdapter ? mAdapter->Session() : nullptr;
			if( s ) {
				const RISE::Cst::CstHeadVersion hv = s->HeadVersion();
				mTrajectory->Finish( "mcp_closed", true, s->ReadDocument(), hv.uuid, hv.revision );
			} else {
				mTrajectory->Finish( "mcp_closed", false, std::string(), 0, 0 );
			}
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
				// Doc 92 S10: the project root -- --root, else the scene's own directory (never the cwd).
				std::string why;
				std::string root, sceneAbs;
				// A plain --scene needs no root check here: the adapter arms on the loaded scene's
				// directory.  --new and --root do.
				if( mCreateNew || !mRoot.empty() ) {
					std::error_code ec;
					const std::filesystem::path abs = std::filesystem::absolute( mScenePath, ec );
					if( ec ) why = "cannot resolve the scene path '" + mScenePath + "'";
					else {
						const std::filesystem::path canon = std::filesystem::weakly_canonical( abs, ec );
						sceneAbs = ( ec ? abs.lexically_normal() : canon ).string();
						const std::filesystem::path r = mRoot.empty() ? std::filesystem::path( sceneAbs ).parent_path()
						                                              : std::filesystem::absolute( mRoot, ec );
						const std::filesystem::path rc = std::filesystem::weakly_canonical( r, ec );
						root = ( ec ? r.lexically_normal() : rc ).string();
						while( root.size() > 1 && root.back() == '/' ) root.pop_back();
						if( !std::filesystem::is_directory( root, ec ) )
							why = "the project root '" + root + "' is not an existing directory";
						else if( sceneAbs.size() <= root.size() + 1 || sceneAbs.compare( 0, root.size(), root ) != 0 ||
						         ( root != "/" && sceneAbs[root.size()] != '/' ) )
							why = "the scene '" + sceneAbs + "' is not inside the project root '" + root + "'";
					}
				}
				std::unique_ptr<AgentSession> session;
				if( why.empty() && mCreateNew ) {
					const std::string rel = sceneAbs.substr( root == "/" ? 1 : root.size() + 1 );
					std::string created, error;
					session = AgentSession::CreateFromStarter( root, rel, AgentAuthority::Owner,
						AgentSession::AgentSessionMode::Refining, created, error );
					if( !session ) why = "could not create the new scene '" + mScenePath + "': " + error +
						( error.find( "already exists" ) != std::string::npos
							? " (to keep working on it, launch with --scene instead of --new)" : "" );
					else mNotes += "rise mcp: created " + created + "\n";
				}
				else if( why.empty() ) {
					session = AgentSession::LoadFromFile( mScenePath, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
					if( !session ) why = "could not load scene '" + mScenePath +
						"' (not a native-v7 .RISEscene, or a derive error); fix it and restart this MCP server";
				}
				if( session ) {
					mAdapter.reset( new AgentMcpAdapter( std::move( session ), mAutonomy, McpSessionClass::Headless ) );
					// The adapter armed on the scene's directory; --root re-arms on the declared root.
					if( !mRoot.empty() ) mAdapter->Session()->ArmOutputPathContainment( root );
					mAdapter->SetReadOnlyFlagWording( mAutonomy == AgentAutonomy::Read );
					AttachTrajectory();
					mLoaded = true;
					if( mTrajectory ) {   // the sidecar starts as the scene as loaded
						mSidecarUuid = mAdapter->Session()->HeadVersion().uuid;
						mSidecarRevision = mAdapter->Session()->HeadVersion().revision;
						WriteSidecar( mAdapter->Session()->ReadDocument() );
					}
				} else {
					mAdapter->SetNoSessionMessage( why );
					mNotes += "rise mcp: " + why + "\n";
				}
			}
			const std::string resp = mAdapter->HandleLine( line );
			AfterLine();
			return resp;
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
				if( opt.trajectoryDir.empty() ) {
					if( const char* envDir = std::getenv( "RISE_MCP_TRAJECTORY_DIR" ) ) opt.trajectoryDir = envDir;
				}
				AgentMcpHeadlessHost host( opt.scenePath, opt.readOnly, opt.trajectoryDir, opt.createNew, opt.root );
				{ const std::string n = host.TakeNotes(); if( !n.empty() ) err << n << std::flush; }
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
			proxy.Close();   // stdin EOF: DELETE the upstream session
			return 0;
#endif
		}
	}
}
