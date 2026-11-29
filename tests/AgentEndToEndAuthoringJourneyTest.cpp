//////////////////////////////////////////////////////////////////////
//
//  AgentEndToEndAuthoringJourneyTest.cpp (Cross-Journey J11)
//
//  Full multi-turn agentic authoring journey spanning:
//    1. AgentChatLoop across ALL THREE provider codecs (Anthropic,
//       OpenAI, Gemini) wired to a live AgentRpcDispatcher + AgentSession
//       + live SceneEditController + InteractivePelRasterizer.
//    2. Real scene mutation (set_param) -> synchronous render -> read_image
//       base64 PNG attachment & API-key leak hygiene.
//    3. Context compaction (SetContextBudget) + durable trajectory
//       recording (SetTrajectorySink + SetDocumentSnapshotProvider +
//       FinishTrajectory) with snapshot/summary verification.
//    4. Asynchronous render (render_async -> render_wait) +
//       revert_to_revision + live SceneEditController Undo / Redo.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/Agent/AgentChatLoop.h"
#include "../src/Library/Agent/AgentChatCodecs.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Job.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Agent;
using namespace RISE::Implementation;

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

	const char* const kScene =
		"RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 20\n\theight 20\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.2 0.2 0.8\n}\n\n"
		"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
		"sphere_geometry\n{\n\tname sph\n\tradius 0.8\n}\n\n"
		"standard_object\n{\n\tname obj_sph\n\tgeometry sph\n\tmaterial mat_diffuse\n}\n\n"
		"omni_light\n{\n\tname lgt\n\tposition 0 2 3\n\tpower 25\n\tcolor 1 1 1\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";

	std::string AnthropicMsg( const std::string& contentJson, const char* stopReason )
	{
		return std::string(
			"{\"id\":\"msg_j11\",\"type\":\"message\",\"role\":\"assistant\","
			"\"model\":\"claude-sonnet-5\",\"content\":" ) + contentJson +
			",\"stop_reason\":\"" + stopReason + "\",\"stop_sequence\":null,"
			"\"usage\":{\"input_tokens\":64,\"output_tokens\":32}}";
	}

	std::string OpenAIMsg( const std::string& messageJson, const char* finishReason )
	{
		return std::string(
			"{\"id\":\"chatcmpl_j11\",\"object\":\"chat.completion\",\"model\":\"gpt-5\","
			"\"choices\":[{\"index\":0,\"message\":" ) + messageJson +
			",\"finish_reason\":\"" + finishReason + "\"}],"
			"\"usage\":{\"prompt_tokens\":64,\"completion_tokens\":32,\"total_tokens\":96}}";
	}

	std::string GeminiMsg( const std::string& contentJson, const char* finishReason )
	{
		return std::string( "{\"candidates\":[{\"content\":" ) + contentJson +
			",\"finishReason\":\"" + finishReason + "\",\"index\":0}],"
			"\"usageMetadata\":{\"promptTokenCount\":64,\"candidatesTokenCount\":32}}";
	}

	bool KeyLeaked( const ChatHttpRequest& req, const std::string& secret, const std::string& allowedHeader )
	{
		auto lower = []( std::string s ) {
			for( char& c : s ) if( c >= 'A' && c <= 'Z' ) c = static_cast<char>( c - 'A' + 'a' );
			return s;
		};
		const std::string allowedLow = lower( allowedHeader );
		if( req.url.find( secret ) != std::string::npos ) return true;
		if( req.body.find( secret ) != std::string::npos ) return true;
		for( const auto& h : req.headers ) {
			if( lower( h.first ) != allowedLow && h.second.find( secret ) != std::string::npos ) return true;
		}
		return false;
	}
}

int main()
{
	std::cout << "=== AgentEndToEndAuthoringJourneyTest (J11) ===\n";
	const std::string scenePath = RISE::TestSupport::ScratchPath( "j11_authoring.RISEscene" );
	{
		std::ofstream ofs( scenePath.c_str(), std::ios::binary | std::ios::trunc );
		ofs << kScene;
	}

	Job* pJob = new Job();
	Check( pJob->LoadAsciiSceneViaCst( scenePath.c_str() ), "J11 scene loads via CST" );

	IRasterizer* pInter = nullptr;
	IRayCaster* pPrev = nullptr;
	IRayCaster* pPol = nullptr;
	const bool pipeOk = CreateInteractiveMaterialPreviewPipeline( &pInter, &pPrev, &pPol );
	Check( pipeOk && pInter != nullptr, "live InteractivePelRasterizer created" );

	if( pipeOk && pInter ) {
		SceneEditController ctrl( *pJob, pInter );
		ctrl.Start();
		Check( ctrl.ForTest_WaitForRenders( 1, 15000 ), "initial interactive preview completes" );

		AgentSession::SetBuildPlanGateDefaultEnabled( false );
		auto session = AgentSession::WrapJob( pJob );
		Check( session != nullptr, "AgentSession::WrapJob succeeds" );
		AgentSession* sessionPtr = session.get();
		if( sessionPtr ) sessionPtr->AttachController( &ctrl );

		const auto snap0 = sessionPtr->ReadDocumentSnapshot();
		Check( snap0.hasDocument, "initial document snapshot readable" );
		const std::string docRev0 = snap0.document;
		const uint64_t rev0 = snap0.headVersion.revision;

		AgentRpcDispatcher rpc( std::move( session ) );

		// Wire AgentChatLoop with trajectory sink + document snapshot provider
		AgentChatLoop loop;
		std::vector<std::string> trajLines;
		ChatTrajectoryConfig tcfg;
		tcfg.traceId = "j11-trace";
		loop.SetTrajectorySink( [&]( const std::string& line ) { trajLines.push_back( line ); }, tcfg );
		loop.SetDocumentSnapshotProvider( [&]( std::string& outText, uint64_t& outUuid, uint64_t& outRev ) {
			const auto s = sessionPtr->ReadDocumentSnapshot();
			if( !s.hasDocument ) return false;
			outText = s.document;
			outUuid = s.headVersion.uuid;
			outRev  = s.headVersion.revision;
			return true;
		} );

		// -------------------------------------------------------------
		// 1. Anthropic multi-tool turn: set_param -> render -> read_image
		// -------------------------------------------------------------
		const std::string secretAnth = "sk-ant-j11-secret-999";
		loop.SetProvider( ChatProvider::Anthropic, "claude-sonnet-5" );
		loop.AddUserMessage( "Recolor the sphere red and inspect a quick render." );

		const ChatHttpRequest req1 = loop.BuildRequest( secretAnth );
		Check( !req1.url.empty() && !req1.body.empty(), "Anthropic BuildRequest produces wire request" );
		Check( !KeyLeaked( req1, secretAnth, "x-api-key" ), "Anthropic API key stays strictly in x-api-key header" );

		const std::string anthTools = AnthropicMsg(
			"[{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"propose_patch\",\"input\":"
			"{\"target\":\"pnt_albedo\",\"param\":\"color\",\"value\":\"0.9 0.1 0.1\"}},"
			"{\"type\":\"tool_use\",\"id\":\"tu_2\",\"name\":\"render\",\"input\":{\"samples\":4}}]",
			"tool_use" );
		loop.RecordHttpRound( req1, 200, anthTools, 12 );
		const ChatStepResult step1 = loop.HandleResponse( 200, anthTools );
		Check( step1.kind == ChatStepResult::Kind::ToolCalls && step1.toolCalls.size() == 2,
			"Anthropic parallel tool_use parsed (propose_patch + render)" );

		bool renderOk = false;
		int rpcId = 1;
		for( const ChatToolCall& tc : step1.toolCalls ) {
			const std::string reqLine = loop.ToolCallToJsonRpcLine( tc, rpcId++ );
			const std::string respLine = rpc.HandleLine( reqLine );
			Check( respLine.find( "\"error\"" ) == std::string::npos,
				"RPC succeeds for " + tc.name + ": " + respLine );
			if( tc.name == "render" ) {
				JsonValue v;
				std::string parseErr;
				if( JsonParse( respLine, v, parseErr ) ) {
					const JsonValue* res = v.find( "result" );
					if( res ) {
						const JsonValue* okv = res->find( "ok" );
						if( okv && okv->isBool() ) renderOk = okv->asBool();
					}
				}
			}
			loop.AddToolResult( tc, respLine );
		}
		Check( renderOk, "render RPC completed with ok=true" );

		// Follow-up Anthropic turn: read_image -> FinalText
		const ChatHttpRequest req2 = loop.BuildRequest( secretAnth );
		Check( !KeyLeaked( req2, secretAnth, "x-api-key" ), "Anthropic follow-up request leaks no key" );
		if( renderOk ) {
			const std::string anthImg = AnthropicMsg(
				"[{\"type\":\"tool_use\",\"id\":\"tu_3\",\"name\":\"read_image\",\"input\":{}}]",
				"tool_use" );
			loop.RecordHttpRound( req2, 200, anthImg, 9 );
			const ChatStepResult step2 = loop.HandleResponse( 200, anthImg );
			Check( step2.kind == ChatStepResult::Kind::ToolCalls && step2.toolCalls.size() == 1,
				"Anthropic read_image call parsed" );
			for( const ChatToolCall& tc : step2.toolCalls ) {
				const std::string respLine = rpc.HandleLine( loop.ToolCallToJsonRpcLine( tc, rpcId++ ) );
				loop.AddToolResult( tc, respLine );
			}
			const ChatHttpRequest req3 = loop.BuildRequest( secretAnth );
			Check( req3.body.find( "\"media_type\":\"image/png\"" ) != std::string::npos,
				"read_image packs real base64 image/png block into Anthropic wire request" );
			const std::string anthDone = AnthropicMsg(
				"[{\"type\":\"text\",\"text\":\"Sphere is now red and verified.\"}]", "end_turn" );
			loop.RecordHttpRound( req3, 200, anthDone, 8 );
			const ChatStepResult step3 = loop.HandleResponse( 200, anthDone );
			Check( step3.kind == ChatStepResult::Kind::FinalText, "Anthropic turn reaches FinalText" );
		}

		// -------------------------------------------------------------
		// 2. Context compaction + durable trajectory verification
		// -------------------------------------------------------------
		loop.SetContextBudget( 1200, 600 );
		loop.AddUserMessage( std::string( "Turn 2 filler: " ) + std::string( 2400, 'a' ) );
		const ChatHttpRequest reqFill2 = loop.BuildRequest( secretAnth );
		loop.HandleResponse( 200, AnthropicMsg( "[{\"type\":\"text\",\"text\":\"Noted turn 2.\"}]", "end_turn" ) );
		loop.AddUserMessage( std::string( "Turn 3 filler: " ) + std::string( 2400, 'b' ) );
		const ChatHttpRequest reqFill3 = loop.BuildRequest( secretAnth );
		(void)reqFill2;
		(void)reqFill3;
		Check( loop.CompactedEntryCount() > 0, "SetContextBudget triggers deterministic span compaction" );
		loop.SetContextBudget( 0, 0 ); // disable tight test budget before OpenAI/Gemini codec checks

		loop.FinishTrajectory( "completed" );
		bool sawSnapshot = false, sawSummary = false;
		for( const std::string& line : trajLines ) {
			if( line.find( "\"document_snapshot\"" ) != std::string::npos ) sawSnapshot = true;
			if( line.find( "\"summary\"" ) != std::string::npos ) sawSummary = true;
		}
		Check( sawSnapshot && sawSummary, "trajectory emits durable document_snapshot and terminal summary records" );

		// -------------------------------------------------------------
		// 3. Async render + revert_to_revision + live SceneEditController Undo/Redo
		// -------------------------------------------------------------
		const auto snapRed = sessionPtr->ReadDocumentSnapshot();
		const std::string docAfterRed = snapRed.document;
		const uint64_t revRed = snapRed.headVersion.revision;
		Check( snapRed.hasDocument, "post-edit document readable" );
		Check( revRed > rev0 && docAfterRed.find( "0.9 0.1 0.1" ) != std::string::npos,
			"set_param advanced revision and updated pnt_albedo to red" );

		const std::string asyncStart = rpc.HandleLine(
			"{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"render\",\"params\":{\"async\":true,\"samples\":4}}" );
		JsonValue asyncJson;
		std::string asyncErr;
		int jobId = -1;
		if( JsonParse( asyncStart, asyncJson, asyncErr ) ) {
			const JsonValue* r = asyncJson.find( "result" );
			if( r ) {
				const JsonValue* id = r->find( "renderJobId" );
				if( id && id->isNumber() ) jobId = static_cast<int>( id->asNumber() );
			}
		}
		Check( jobId > 0, "render{async:true} submits live background render job: " + asyncStart );
		if( jobId > 0 ) {
			const std::string waitResp = rpc.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":202,\"method\":\"render_wait\",\"params\":{\"renderJobId\":"
				+ std::to_string( jobId ) + ",\"timeoutMs\":20000}}" );
			Check( waitResp.find( "\"error\"" ) == std::string::npos && waitResp.find( "\"ok\":true" ) != std::string::npos,
				"render_wait completes async render job cleanly: " + waitResp );
		}

		// Revert to initial revision rev0 (append-only: new rev > revRed, text == docRev0)
		const std::string revResp = rpc.HandleLine(
			"{\"jsonrpc\":\"2.0\",\"id\":203,\"method\":\"revert_to_revision\",\"params\":{\"revision\":"
			+ std::to_string( rev0 ) + "}}" );
		Check( revResp.find( "\"error\"" ) == std::string::npos, "revert_to_revision succeeds: " + revResp );

		const auto snapRev = sessionPtr->ReadDocumentSnapshot();
		Check( snapRev.hasDocument, "reverted doc readable" );
		Check( snapRev.headVersion.revision > revRed && snapRev.document == docRev0,
			"revert_to_revision advances head monotonically and restores byte-identical original document" );

		// One Cmd-Z (Undo) restores the red document; Redo returns to reverted blue!
		Check( ctrl.Undo(), "SceneEditController::Undo undoes revert_to_revision" );
		Check( sessionPtr->ReadDocumentSnapshot().document == docAfterRed,
			"Undo after revert_to_revision restores pre-revert red document byte-identically" );
		Check( ctrl.Redo(), "SceneEditController::Redo reapplies revert_to_revision" );
		Check( sessionPtr->ReadDocumentSnapshot().document == docRev0,
			"Redo restores reverted blue document byte-identically" );

		// -------------------------------------------------------------
		// 4. OpenAI & Gemini codecs over the same live dispatcher
		// -------------------------------------------------------------
		const std::string secretOai = "sk-oai-j11-secret-888";
		loop.SetProvider( ChatProvider::OpenAI, "gpt-5" );
		loop.AddUserMessage( "Inspect scene inventory and document." );
		const ChatHttpRequest oaiReq = loop.BuildRequest( secretOai );
		Check( !KeyLeaked( oaiReq, secretOai, "Authorization" ), "OpenAI API key stays strictly in Authorization header" );
		const std::string oaiTurn = OpenAIMsg(
			"{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
			"{\"id\":\"call_oai_1\",\"type\":\"function\",\"function\":{\"name\":\"scene_inventory\",\"arguments\":\"{}\"}},"
			"{\"id\":\"call_oai_2\",\"type\":\"function\",\"function\":{\"name\":\"read_document\",\"arguments\":\"{}\"}}]}",
			"tool_calls" );
		const ChatStepResult oaiStep = loop.HandleResponse( 200, oaiTurn );
		Check( oaiStep.kind == ChatStepResult::Kind::ToolCalls && oaiStep.toolCalls.size() == 2,
			"OpenAI parallel tool_calls parsed" );
		for( const ChatToolCall& tc : oaiStep.toolCalls ) {
			loop.AddToolResult( tc, rpc.HandleLine( loop.ToolCallToJsonRpcLine( tc, rpcId++ ) ) );
		}
		const ChatHttpRequest oaiReq2 = loop.BuildRequest( secretOai );
		Check( ( oaiReq2.body.find( "\"function_call_output\"" ) != std::string::npos ||
		         oaiReq2.body.find( "\"role\":\"tool\"" ) != std::string::npos ) &&
			oaiReq2.body.find( "call_oai_1" ) != std::string::npos &&
			oaiReq2.body.find( "call_oai_2" ) != std::string::npos,
			"OpenAI flushes both parallel tool responses with matching call_id/tool_call_id" );

		const std::string secretGem = "AIza-j11-secret-777";
		loop.SetProvider( ChatProvider::Gemini, "gemini-3.5-flash" );
		loop.AddUserMessage( "Inventory the scene." );
		const ChatHttpRequest gemReq = loop.BuildRequest( secretGem );
		Check( !KeyLeaked( gemReq, secretGem, "x-goog-api-key" ), "Gemini API key stays strictly in x-goog-api-key header" );
		const std::string gemTurn = GeminiMsg(
			"{\"role\":\"model\",\"parts\":[{\"functionCall\":{\"id\":\"fc_gem_1\",\"name\":\"scene_inventory\",\"args\":{}}}]}",
			"STOP" );
		const ChatStepResult gemStep = loop.HandleResponse( 200, gemTurn );
		Check( gemStep.kind == ChatStepResult::Kind::ToolCalls && gemStep.toolCalls.size() == 1,
			"Gemini functionCall parsed" );
		for( const ChatToolCall& tc : gemStep.toolCalls ) {
			loop.AddToolResult( tc, rpc.HandleLine( loop.ToolCallToJsonRpcLine( tc, rpcId++ ) ) );
		}
		const ChatHttpRequest gemReq2 = loop.BuildRequest( secretGem );
		Check( gemReq2.body.find( "\"functionResponse\"" ) != std::string::npos &&
			gemReq2.body.find( "fc_gem_1" ) != std::string::npos,
			"Gemini functionResponse echoes matching functionCall id" );
		if( sessionPtr ) sessionPtr->AttachController( nullptr );
		AgentSession::SetBuildPlanGateDefaultEnabled( true );
		ctrl.Stop();
	}

	safe_release( pInter );
	safe_release( pPrev );
	safe_release( pPol );
	pJob->release();
	std::remove( scenePath.c_str() );

	std::cout << "\n=== J11 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
