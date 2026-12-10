//////////////////////////////////////////////////////////////////////
//
//  AgentCrossPlatformTransportJourneyTest.cpp (Cross-Journey J6)
//
//  Cross-platform end-to-end transport journey running natively on
//  Windows (Winsock + WinHTTP) and POSIX (BSD sockets + NSURLSession/stub):
//    1. Live AgentLoopbackHttpServer bound to 127.0.0.1:0 fronting a real
//       AgentMcpAdapter + AgentSession over a CST scene.
//    2. Real CreateSystemChatHttpTransport()->Post() (WinHTTP on Windows,
//       NSURLSession on macOS) + raw socket HTTP/1.1 security boundary:
//       bearer auth (200 vs 401), Origin check (403), method/path (404/405),
//       and full JSON-RPC initialize -> tools/list -> get_scene_summary.
//    3. API-key hygiene: secret bearer/API key header never leaks into
//       ChatHttpResponse::error on invalid URL or refused connection.
//    4. Native subprocess (--agent-stdio --mcp) stdout cleanliness when
//       RISE-CLI.exe / bin/rise binary is present.
//
//////////////////////////////////////////////////////////////////////

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
	#ifndef WIN32_LEAN_AND_MEAN
		#define WIN32_LEAN_AND_MEAN
	#endif
	#include <winsock2.h>
	#include <ws2tcpip.h>
	#include <windows.h>
#else
	#include <arpa/inet.h>
	#include <netinet/in.h>
	#include <sys/socket.h>
	#include <sys/types.h>
	#include <sys/wait.h>
	#include <unistd.h>
#endif

#include "../src/Library/Job.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentLoopbackHttpServer.h"
#include "../src/Library/Agent/ChatHttpTransport.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Agent;

namespace
{
	int g_pass = 0;
	int g_fail = 0;

	void Check( const bool cond, const std::string& label )
	{
		if( cond ) {
			++g_pass;
		} else {
			++g_fail;
			std::cout << "  FAIL: " << label << std::endl;
		}
	}

	const char* const kMiniScene =
		"RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 16\n\theight 16\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_grey\n\tcolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\n\tname m_grey\n\treflectance p_grey\n}\n\n"
		"sphere_geometry\n{\n\tname g_ball\n\tradius 0.8\n}\n\n"
		"standard_object\n{\n\tname obj_ball\n\tgeometry g_ball\n\tmaterial m_grey\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 2\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";

	std::string SendRawLoopbackHttp( unsigned short port, const std::string& rawRequest )
	{
#ifdef _WIN32
		SOCKET s = ::socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
		if( s == INVALID_SOCKET ) return "";
#else
		int s = ::socket( AF_INET, SOCK_STREAM, 0 );
		if( s < 0 ) return "";
#endif
		sockaddr_in addr;
		std::memset( &addr, 0, sizeof( addr ) );
		addr.sin_family = AF_INET;
		addr.sin_port = htons( port );
		addr.sin_addr.s_addr = htonl( INADDR_LOOPBACK );

		if( ::connect( s, reinterpret_cast<const sockaddr*>( &addr ), sizeof( addr ) ) != 0 ) {
#ifdef _WIN32
			::closesocket( s );
#else
			::close( s );
#endif
			return "";
		}

		std::size_t sent = 0;
		while( sent < rawRequest.size() ) {
			const int n = ::send( s, rawRequest.data() + sent, static_cast<int>( rawRequest.size() - sent ), 0 );
			if( n <= 0 ) break;
			sent += static_cast<std::size_t>( n );
		}

		std::string resp;
		char buf[4096];
		for( ;; ) {
			const int n = ::recv( s, buf, sizeof( buf ), 0 );
			if( n <= 0 ) break;
			resp.append( buf, static_cast<std::size_t>( n ) );
		}

#ifdef _WIN32
		::closesocket( s );
#else
		::close( s );
#endif
		return resp;
	}

	int ParseHttpStatus( const std::string& raw )
	{
		const std::size_t sp = raw.find( ' ' );
		if( sp == std::string::npos || sp + 4 > raw.size() ) return 0;
		return std::atoi( raw.c_str() + sp + 1 );
	}

	void JourneyLoopbackHttpAndSystemTransport()
	{
		std::cout << "--- Journey 1 & 2: Cross-platform AgentLoopbackHttpServer + SystemChatHttpTransport ---\n";
		const std::string scenePath = RISE::TestSupport::ScratchPath( "j6_agent_http.RISEscene" );
		{
			std::ofstream ofs( scenePath.c_str(), std::ios::binary );
			ofs << kMiniScene;
		}

		Job* pJob = new Job();
		const bool loaded = pJob->LoadAsciiSceneViaCst( scenePath.c_str() );
		std::remove( scenePath.c_str() );
		Check( loaded, "J6 fixture scene loads via CST" );
		if( !loaded ) { pJob->release(); return; }

		std::unique_ptr<AgentSession> sess = AgentSession::WrapJob( pJob );
		AgentMcpAdapter adapter( std::move( sess ), RISE::Agent::AgentAutonomy::Commit, RISE::Agent::McpSessionClass::InProcess );
		AgentLoopbackHttpServer server( &adapter, "/mcp" );

		Check( server.Bind( 0 ), "AgentLoopbackHttpServer binds ephemeral port on 127.0.0.1" );
		Check( server.BoundPort() != 0 && server.BoundAddress() == "127.0.0.1",
			"bound strictly to 127.0.0.1 with non-zero ephemeral port" );

		const unsigned short port = server.BoundPort();
		const std::string token = server.ForTest_Token();
		Check( token.size() >= 32, "per-launch CSPRNG bearer token has >= 32 chars" );

		std::thread serverThread( [&]() { server.Serve(); } );

		auto buildReq = [&]( const char* method, const char* path, const std::string& auth,
			const std::string& origin, const std::string& body ) -> std::string {
			std::string r = std::string( method ) + " " + path + " HTTP/1.1\r\n"
				+ "Host: 127.0.0.1:" + std::to_string( port ) + "\r\n"
				+ "Content-Type: application/json\r\n"
				+ "Content-Length: " + std::to_string( body.size() ) + "\r\n"
				+ "Connection: close\r\n";
			if( !auth.empty() )   r += "Authorization: " + auth + "\r\n";
			if( !origin.empty() ) r += "Origin: " + origin + "\r\n";
			r += "\r\n" + body;
			return r;
		};

		const std::string initBody =
			"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}";
		const std::string listBody =
			"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}";
		const std::string summaryBody =
			"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"scene_inventory\",\"arguments\":{}}}";

		// 1a. Missing / wrong bearer token -> 401
		{
			const std::string rNoAuth = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "", "", initBody ) );
			Check( ParseHttpStatus( rNoAuth ) == 401, "missing Authorization rejected with HTTP 401" );
			const std::string rBadAuth = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer wrong-token", "", initBody ) );
			Check( ParseHttpStatus( rBadAuth ) == 401, "wrong bearer token rejected with HTTP 401" );
		}

		// 1b. Evil Origin -> 403; wrong path -> 404; wrong method -> 405
		{
			const std::string rEvil = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer " + token, "https://evil.example", initBody ) );
			Check( ParseHttpStatus( rEvil ) == 403, "non-localhost Origin rejected with HTTP 403" );
			const std::string r404 = SendRawLoopbackHttp( port, buildReq( "POST", "/wrong", "Bearer " + token, "", initBody ) );
			Check( ParseHttpStatus( r404 ) == 404, "unknown path rejected with HTTP 404" );
			const std::string r405 = SendRawLoopbackHttp( port, buildReq( "GET", "/mcp", "Bearer " + token, "", "" ) );
			Check( ParseHttpStatus( r405 ) == 405, "GET /mcp rejected with HTTP 405" );
		}

		// 1c. Authenticated initialize + tools/list + get_scene_summary -> 200
		{
			const std::string rInit = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer " + token, "http://127.0.0.1", initBody ) );
			Check( ParseHttpStatus( rInit ) == 200 && rInit.find( "protocolVersion" ) != std::string::npos,
				"authenticated MCP initialize returns 200 + protocolVersion" );

			// S1 (doc 92): the client's 2024-11-05 is echoed, and the handshake
			// carries the server `instructions`.
			Check( rInit.find( "\"protocolVersion\":\"2024-11-05\"" ) != std::string::npos &&
				rInit.find( "\"instructions\":" ) != std::string::npos,
				"S1 HTTP initialize echoes 2024-11-05 and carries instructions" );

			// S1: an image result rides as ONE image block; the text block carries
			// the placeholder, not a second copy of the PNG.
			const std::string renderBody =
				"{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"render\",\"arguments\":{\"imageMaxEdge\":32}}}";
			const std::string rImg = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer " + token, "", renderBody ) );
			Check( ParseHttpStatus( rImg ) == 200 && rImg.find( "\"type\":\"image\"" ) != std::string::npos &&
				rImg.find( "image/png" ) != std::string::npos,
				"S1 HTTP render{imageMaxEdge} returns an image content block" );
			Check( rImg.find( "<omitted: see image block>" ) != std::string::npos,
				"S1 HTTP render text block carries the base64-omitted placeholder" );
			{
				// Exactly one copy of the PNG: the body is not ~2x the image block.
				const size_t dpos = rImg.find( "\"data\":\"" );
				const size_t dend = ( dpos == std::string::npos ) ? 0 : rImg.find( '"', dpos + 8 );
				const size_t b64Len = ( dpos != std::string::npos && dend > dpos ) ? dend - ( dpos + 8 ) : 0;
				Check( b64Len > 100 && rImg.size() < b64Len + 4096,
					"S1 HTTP render response holds the PNG once (body < image data + 4 KB)" );
			}

			const std::string rList = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer " + token, "", listBody ) );
			Check( ParseHttpStatus( rList ) == 200 && rList.find( "scene_inventory" ) != std::string::npos,
				"authenticated MCP tools/list returns 200 + scene_inventory" );

			const std::string rSum = SendRawLoopbackHttp( port, buildReq( "POST", "/mcp", "Bearer " + token, "", summaryBody ) );
			Check( ParseHttpStatus( rSum ) == 200 && rSum.find( "obj_ball" ) != std::string::npos,
				"authenticated MCP scene_inventory returns 200 + live scene object obj_ball" );
		}

		// 2. Live CreateSystemChatHttpTransport() (WinHTTP on Windows / NSURLSession on macOS)
		{
			std::unique_ptr<IChatHttpTransport> transport = CreateSystemChatHttpTransport();
			Check( transport != nullptr, "CreateSystemChatHttpTransport() returns non-null" );

			ChatHttpRequest req;
			req.url = "http://127.0.0.1:" + std::to_string( port ) + "/mcp";
			req.headers.push_back( { "Content-Type", "application/json" } );
			req.headers.push_back( { "Authorization", "Bearer " + token } );
			req.body = summaryBody;
			req.timeoutSeconds = 10;

			const ChatHttpResponse resp = transport->Post( req );
			if( resp.error.find( kUnsupportedTransportSentinel ) == std::string::npos ) {
				// Real platform transport (Windows WinHTTP / macOS NSURLSession)
				Check( resp.status == 200 && resp.error.empty(),
					"SystemChatHttpTransport live loopback POST succeeded with HTTP 200" );
				Check( resp.body.find( "obj_ball" ) != std::string::npos,
					"SystemChatHttpTransport response body carries live scene summary obj_ball" );
			} else {
				std::cout << "  (Linux unsupported transport stub observed cleanly)\n";
				Check( resp.status == 0, "unsupported transport stub returns status 0" );
			}

			// Key hygiene: secret canary header must NEVER appear in transport error string
			const std::string canary = "SECRET_API_KEY_CANARY_987654321";
			ChatHttpRequest badReq;
			badReq.url = "not-a-valid-url://???";
			badReq.headers.push_back( { "Authorization", "Bearer " + canary } );
			badReq.body = "{}";
			badReq.timeoutSeconds = 5;
			const ChatHttpResponse badResp = transport->Post( badReq );
			Check( badResp.status == 0 && !badResp.error.empty(),
				"invalid URL fails with status 0 and diagnostic" );
			Check( badResp.error.find( canary ) == std::string::npos,
				"invalid URL error string never leaks Authorization key" );
		}

		server.Stop();
		serverThread.join();

		// Key hygiene on connection refused (server stopped)
		{
			std::unique_ptr<IChatHttpTransport> transport = CreateSystemChatHttpTransport();
			const std::string canary = "SECRET_CONNREFUSED_CANARY_112233";
			ChatHttpRequest refReq;
			refReq.url = "http://127.0.0.1:" + std::to_string( port ) + "/mcp";
			refReq.headers.push_back( { "x-api-key", canary } );
			refReq.body = "{}";
			refReq.timeoutSeconds = 5;
			const ChatHttpResponse refResp = transport->Post( refReq );
			Check( refResp.status == 0 && !refResp.error.empty(),
				"closed loopback port returns status 0 and non-empty error" );
			Check( refResp.error.find( canary ) == std::string::npos,
				"connection-refused error string never leaks x-api-key header" );
		}

		pJob->release();
	}

	// -----------------------------------------------------------------
	// 3. Cross-platform CLI --agent-stdio --mcp stdout cleanliness
	// -----------------------------------------------------------------
	void JourneyCliStdioSubprocess()
	{
		std::cout << "--- Journey 3: Cross-platform CLI --agent-stdio --mcp subprocess ---\n";
		namespace fs = std::filesystem;
		fs::path exePath;
		std::vector<fs::path> candidates;
#ifdef _WIN32
		candidates.push_back( fs::path( "bin" ) / "RISE-CLI.exe" );
		candidates.push_back( fs::path( "bin" ) / "rise.exe" );
		{
			char selfBuf[MAX_PATH] = {};
			const DWORD selfLen = GetModuleFileNameA( nullptr, selfBuf, MAX_PATH );
			if( selfLen > 0 && selfLen < MAX_PATH ) {
				const fs::path binDir = fs::path( selfBuf ).parent_path().parent_path();
				candidates.push_back( binDir / "RISE-CLI.exe" );
				candidates.push_back( binDir / "rise.exe" );
			}
		}
#else
		candidates.push_back( fs::path( "bin" ) / "rise" );
#endif
		for( const fs::path& c : candidates ) {
			std::error_code ec;
			if( fs::is_regular_file( c, ec ) ) {
				exePath = fs::absolute( c, ec ).lexically_normal().make_preferred();
				break;
			}
		}
		if( exePath.empty() ) {
			std::cout << "  (CLI binary not present in bin/; skipping subprocess leg)\n";
			return;
		}

		const std::string inputPayload =
			"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}\n"
			"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}\n";
		std::string stdoutData;

#ifdef _WIN32
		SECURITY_ATTRIBUTES sa;
		sa.nLength = sizeof( sa );
		sa.lpSecurityDescriptor = nullptr;
		sa.bInheritHandle = TRUE;
		HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
		Check( CreatePipe( &inR, &inW, &sa, 0 ) && CreatePipe( &outR, &outW, &sa, 0 ), "Win32 pipes created" );
		SetHandleInformation( inW, HANDLE_FLAG_INHERIT, 0 );
		SetHandleInformation( outR, HANDLE_FLAG_INHERIT, 0 );

		// Give the child its own inheritable NUL stderr handle rather than
		// inheriting GetStdHandle(STD_ERROR_HANDLE), which may be non-inheritable
		// or redirected under external test runners / shells.
		HANDLE errNul = CreateFileA(
			"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
			&sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );

		STARTUPINFOA si;
		ZeroMemory( &si, sizeof( si ) );
		si.cb = sizeof( si );
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdInput = inR;
		si.hStdOutput = outW;
		si.hStdError = ( errNul != INVALID_HANDLE_VALUE ) ? errNul : GetStdHandle( STD_ERROR_HANDLE );

		PROCESS_INFORMATION pi;
		ZeroMemory( &pi, sizeof( pi ) );
		const std::string appPath = exePath.string();
		std::string cmd = "\"" + appPath + "\" --agent-stdio --mcp";
		std::vector<char> cmdBuf( cmd.begin(), cmd.end() );
		cmdBuf.push_back( '\0' );

		const BOOL spawned = CreateProcessA(
			appPath.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi );
		const DWORD lastErr = spawned ? 0 : GetLastError();
		CloseHandle( inR );
		CloseHandle( outW );
		if( errNul != INVALID_HANDLE_VALUE ) CloseHandle( errNul );
		std::string spawnLabel = "Win32 CreateProcessA spawns CLI --agent-stdio --mcp";
		if( !spawned ) {
			spawnLabel += " (exe=" + appPath + ", GetLastError=" + std::to_string( lastErr ) + ")";
		}
		Check( spawned != 0, spawnLabel );
		if( spawned ) {
			DWORD written = 0;
			WriteFile( inW, inputPayload.data(), static_cast<DWORD>( inputPayload.size() ), &written, nullptr );
			CloseHandle( inW );
			char buf[4096];
			DWORD nRead = 0;
			while( ReadFile( outR, buf, sizeof( buf ), &nRead, nullptr ) && nRead > 0 ) {
				stdoutData.append( buf, nRead );
			}
			WaitForSingleObject( pi.hProcess, 15000 );
			CloseHandle( pi.hProcess );
			CloseHandle( pi.hThread );
		} else {
			CloseHandle( inW );
		}
		CloseHandle( outR );
#else
		int inPipe[2], outPipe[2];
		if( pipe( inPipe ) == 0 && pipe( outPipe ) == 0 ) {
			pid_t pid = fork();
			if( pid == 0 ) {
				dup2( inPipe[0], STDIN_FILENO );
				dup2( outPipe[1], STDOUT_FILENO );
				close( inPipe[0] ); close( inPipe[1] );
				close( outPipe[0] ); close( outPipe[1] );
				const std::string appPath = exePath.string();
				execl( appPath.c_str(), appPath.c_str(), "--agent-stdio", "--mcp", static_cast<char*>( nullptr ) );
				_exit( 127 );
			}
			close( inPipe[0] ); close( outPipe[1] );
			(void)write( inPipe[1], inputPayload.data(), inputPayload.size() );
			close( inPipe[1] );
			char buf[4096];
			ssize_t n;
			while( ( n = read( outPipe[0], buf, sizeof( buf ) ) ) > 0 ) {
				stdoutData.append( buf, static_cast<std::size_t>( n ) );
			}
			close( outPipe[0] );
			int status = 0;
			waitpid( pid, &status, 0 );
		}
#endif

		// Verify every non-empty stdout line is pure JSON (no banner/log pollution!)
		int jsonLines = 0;
		bool allJson = true;
		std::size_t pos = 0;
		while( pos < stdoutData.size() ) {
			std::size_t nl = stdoutData.find( '\n', pos );
			if( nl == std::string::npos ) nl = stdoutData.size();
			std::string line = stdoutData.substr( pos, nl - pos );
			if( !line.empty() && line.back() == '\r' ) line.pop_back();
			if( !line.empty() ) {
				++jsonLines;
				if( line.front() != '{' ) allJson = false;
			}
			pos = nl + 1;
		}
		Check( jsonLines >= 2 && allJson, "CLI --agent-stdio --mcp emits >=2 pure JSON lines with zero stdout noise" );
		Check( stdoutData.find( "protocolVersion" ) != std::string::npos &&
			stdoutData.find( "scene_inventory" ) != std::string::npos,
			"CLI --agent-stdio --mcp responds cleanly to initialize and tools/list" );
	}
}

int main()
{
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup( MAKEWORD( 2, 2 ), &wsa );
#endif
	std::cout << "=== AgentCrossPlatformTransportJourneyTest (J6) ===\n";
	JourneyLoopbackHttpAndSystemTransport();
	JourneyCliStdioSubprocess();
	std::cout << "\n=== J6 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
#ifdef _WIN32
	WSACleanup();
#endif
	return g_fail ? 1 : 0;
}
