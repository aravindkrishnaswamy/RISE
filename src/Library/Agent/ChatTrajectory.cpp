//////////////////////////////////////////////////////////////////////
//
//  ChatTrajectory.cpp - trajectory schema + recorder + IO-edge helpers
//    (see ChatTrajectory.h for the contract).
//
//  NO LOGGING of bodies or keys anywhere in this file.  The recorder is
//  sans-IO; the only filesystem / clock / RNG touches are the clearly-
//  labelled IO-edge helpers at the bottom.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "ChatTrajectory.h"

#include "Json.h"
#include "../Interfaces/ILog.h"   // GlobalLog(): loud-once logging on a broken trajectory sink

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <regex>

namespace RISE
{
	namespace Agent
	{
		//==============================================================
		// Hash + dotted_order.
		//==============================================================
		std::string TrajectoryHashHex( const std::string& s )
		{
			// FNV-1a 64-bit.
			uint64_t h = 14695981039346656037ULL;
			for( std::size_t i = 0; i < s.size(); ++i ) {
				h ^= static_cast<unsigned char>( s[i] );
				h *= 1099511628211ULL;
			}
			static const char* const kHex = "0123456789abcdef";
			std::string out( 16, '0' );
			for( int i = 15; i >= 0; --i ) {
				out[i] = kHex[h & 0xF];
				h >>= 4;
			}
			return out;
		}

		namespace
		{
			std::string ZeroPad( uint64_t v, int width )
			{
				std::string s = std::to_string( v );
				if( static_cast<int>( s.size() ) < width )
					s = std::string( width - static_cast<int>( s.size() ), '0' ) + s;
				return s;
			}
		}

		std::string TrajectoryDottedOrder( int64_t epochMs, uint64_t counter )
		{
			// A negative clock (pathological injected clock) clamps to 0 so
			// the zero-padded token stays a fixed 15 digits and sortable.
			uint64_t ms = epochMs < 0 ? 0ULL : static_cast<uint64_t>( epochMs );
			return ZeroPad( ms, 15 ) + "." + ZeroPad( counter, 9 );
		}

		//==============================================================
		// Serialization.
		//==============================================================
		namespace
		{
			JsonValue CommonObj( const std::string& traceId,
			                     const std::string& dottedOrder,
			                     const char* runType )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "trace_id", JsonValue::MakeString( traceId ) );
				o.set( "dotted_order", JsonValue::MakeString( dottedOrder ) );
				o.set( "run_type", JsonValue::MakeString( runType ) );
				return o;
			}

			//! Embed a JSON-object literal string as a parsed object; fall
			//! back to an empty object when it does not parse to an object.
			JsonValue ParseObjOr( const std::string& objJson )
			{
				JsonValue v;
				std::string perr;
				if( JsonParse( objJson, v, perr ) && v.isObject() ) return v;
				return JsonValue::MakeObject();
			}

			//! Embed a JSON literal string as parsed JSON; fall back to a
			//! JSON string carrying the raw text when it does not parse.
			JsonValue EmbedJsonOrString( const std::string& text )
			{
				JsonValue v;
				std::string perr;
				if( JsonParse( text, v, perr ) ) return v;
				return JsonValue::MakeString( text );
			}

			JsonValue Num( double d ) { return JsonValue::MakeNumber( d ); }

			//! GPT slice item 3 (2026-08-24): see ChatTrajectory.h's
			//! kTrajectoryDedupRefMarker doc for WHY this is a hand-rolled
			//! span scanner rather than a JsonValue round-trip.  A single
			//! forward pass over `text` starting at `objStart` (which must
			//! be the offset of the object's own `{`), tracking bracket
			//! depth and string-escape state, looking for a TOP-LEVEL
			//! member named `key`.  Returns false (and leaves the out
			//! params untouched) when `key` is not found as a top-level
			//! member of THIS object, or when `text` is malformed/
			//! truncated from `objStart` -- callers treat false as "leave
			//! it alone", never as "guess".
			bool FindTopLevelJsonValueSpan_( const std::string& text, std::size_t objStart,
			                                 const std::string& key,
			                                 std::size_t& outValStart, std::size_t& outValEnd )
			{
				if( objStart >= text.size() || text[objStart] != '{' ) return false;
				const std::string quotedKey = "\"" + key + "\"";
				const std::size_t n = text.size();
				std::size_t i = objStart + 1;
				while( i < n ) {
					while( i < n && ( text[i] == ' ' || text[i] == '\t' || text[i] == '\n' ||
					                   text[i] == '\r' || text[i] == ',' ) ) ++i;
					if( i >= n || text[i] == '}' ) break;   // end of this object
					if( text[i] != '"' ) return false;      // malformed: expected a key string
					const std::size_t keyStart = i;
					++i;
					while( i < n && text[i] != '"' ) { if( text[i] == '\\' && i + 1 < n ) ++i; ++i; }
					if( i >= n ) return false;
					const std::size_t keyEnd = i + 1;   // one past the closing quote
					++i;
					while( i < n && ( text[i] == ' ' || text[i] == '\t' ||
					                   text[i] == '\n' || text[i] == '\r' ) ) ++i;
					if( i >= n || text[i] != ':' ) return false;
					++i;
					while( i < n && ( text[i] == ' ' || text[i] == '\t' ||
					                   text[i] == '\n' || text[i] == '\r' ) ) ++i;
					if( i >= n ) return false;
					const std::size_t valStart = i;
					std::size_t valEnd;
					if( text[i] == '{' || text[i] == '[' ) {
						const char open = text[i], close = ( open == '{' ) ? '}' : ']';
						int depth = 0;
						bool inStr = false;
						std::size_t j = i;
						for( ; j < n; ++j ) {
							const char c = text[j];
							if( inStr ) {
								if( c == '\\' && j + 1 < n ) { ++j; continue; }
								if( c == '"' ) inStr = false;
								continue;
							}
							if( c == '"' ) { inStr = true; continue; }
							if( c == open ) ++depth;
							else if( c == close ) { --depth; if( depth == 0 ) { ++j; break; } }
						}
						if( depth != 0 ) return false;   // malformed / truncated
						valEnd = j;
					} else if( text[i] == '"' ) {
						std::size_t j = i + 1;
						while( j < n && text[j] != '"' ) { if( text[j] == '\\' && j + 1 < n ) ++j; ++j; }
						if( j >= n ) return false;
						valEnd = j + 1;
					} else {
						// A bare literal: true/false/null/a number.  Ends at
						// the next structural character.
						std::size_t j = i;
						while( j < n && text[j] != ',' && text[j] != '}' && text[j] != ']' &&
						       text[j] != ' ' && text[j] != '\t' && text[j] != '\n' && text[j] != '\r' ) ++j;
						if( j == i ) return false;   // no literal characters at all: malformed
						valEnd = j;
					}
					if( ( keyEnd - keyStart ) == quotedKey.size() &&
					    text.compare( keyStart, keyEnd - keyStart, quotedKey ) == 0 ) {
						outValStart = valStart;
						outValEnd   = valEnd;
						return true;
					}
					i = valEnd;
				}
				return false;
			}
		}

		std::string SerializeTrajectoryRecord( const TrajectorySessionRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "session" );
			o.set( "started_at", Num( static_cast<double>( r.startedAtMs ) ) );
			o.set( "provider", JsonValue::MakeString( r.provider ) );
			o.set( "gen_ai.request.model", JsonValue::MakeString( r.requestModel ) );
			o.set( "system_prompt", JsonValue::MakeString( r.systemPrompt ) );
			o.set( "system_prompt_hash", JsonValue::MakeString( r.systemPromptHash ) );
			o.set( "tool_defs_hash", JsonValue::MakeString( r.toolDefsHash ) );
			if( !r.mcpClientJson.empty() ) o.set( "mcp.client", ParseObjOr( r.mcpClientJson ) );
			o.set( "scene_path", JsonValue::MakeString( r.scenePath ) );
			o.set( "scene_head_version", Num( static_cast<double>( r.sceneHeadVersion ) ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectoryUserRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "user" );
			o.set( "text", JsonValue::MakeString( r.text ) );
			o.set( "attachments", Num( static_cast<double>( r.attachments ) ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectoryLlmRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "llm" );
			o.set( "gen_ai.request.model", JsonValue::MakeString( r.requestModel ) );
			o.set( "gen_ai.response.model", JsonValue::MakeString( r.responseModel ) );
			o.set( "request_params", ParseObjOr( r.requestParamsJson ) );
			o.set( "request_headers", ParseObjOr( r.requestHeadersJson ) );
			o.set( "http.status", Num( static_cast<double>( r.httpStatus ) ) );
			o.set( "latency_ms", Num( static_cast<double>( r.latencyMs ) ) );
			JsonValue fr = JsonValue::MakeArray();
			for( std::size_t i = 0; i < r.finishReasons.size(); ++i )
				fr.push_back( JsonValue::MakeString( r.finishReasons[i] ) );
			o.set( "gen_ai.response.finish_reasons", fr );
			o.set( "gen_ai.usage.input_tokens", Num( static_cast<double>( r.inputTokens ) ) );
			o.set( "gen_ai.usage.output_tokens", Num( static_cast<double>( r.outputTokens ) ) );
			o.set( "gen_ai.usage.cache_read_input_tokens",
			       Num( static_cast<double>( r.cacheReadInputTokens ) ) );
			o.set( "gen_ai.usage.reasoning_output_tokens",
			       Num( static_cast<double>( r.reasoningOutputTokens ) ) );
			// Present ONLY on the anomaly, so a normal record gains no noise
			// and a reader can grep the flag directly.  The provider's own
			// pre-clamp count rides ALONGSIDE the flag: the clamp normalizes
			// the number a cost model uses, and this is the evidence of what
			// was normalized away (equal to the clamped value on every healthy
			// record, hence not emitted there).
			if( r.reasoningClamped ) {
				o.set( "gen_ai.usage.reasoning_clamped", JsonValue::MakeBool( true ) );
				o.set( "gen_ai.usage.reasoning_output_tokens_reported",
				       Num( static_cast<double>( r.reasoningOutputTokensReported ) ) );
			}
			if( !r.errorType.empty() )
				o.set( "error.type", JsonValue::MakeString( r.errorType ) );
			o.set( "attempt", Num( static_cast<double>( r.attempt ) ) );
			if( r.retryOf >= 0 )
				o.set( "retry_of", Num( static_cast<double>( r.retryOf ) ) );
			// The RAW body rides as a STRING so it round-trips byte-for-byte
			// (the replay payload must not be re-serialized).
			o.set( "response_body", JsonValue::MakeString( r.responseBody ) );
			// Present ONLY on an auxiliary round (see the field's doc) -- an
			// ordinary main-turn record omits the key entirely.
			if( !r.purpose.empty() )
				o.set( "purpose", JsonValue::MakeString( r.purpose ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectoryToolRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "tool" );
			o.set( "name", JsonValue::MakeString( r.name ) );
			o.set( "tool.call.id", JsonValue::MakeString( r.callId ) );
			o.set( "args", ParseObjOr( r.argsJson ) );
			o.set( "jsonrpc.request", EmbedJsonOrString( r.jsonRpcRequest ) );
			o.set( "jsonrpc.response", EmbedJsonOrString( r.jsonRpcResponse ) );
			o.set( "latency_ms", Num( static_cast<double>( r.latencyMs ) ) );
			o.set( "head_version_after", Num( static_cast<double>( r.headVersionAfter ) ) );
			o.set( "error", JsonValue::MakeBool( r.error ) );
			if( r.mcpResponseBytes >= 0 ) o.set( "mcp.response_bytes", Num( static_cast<double>( r.mcpResponseBytes ) ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectoryHistoryEditRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "history_edit" );
			o.set( "entry_index", Num( static_cast<double>( r.entryIndex ) ) );
			o.set( "before_bytes", Num( static_cast<double>( r.beforeBytes ) ) );
			o.set( "after_bytes", Num( static_cast<double>( r.afterBytes ) ) );
			o.set( "reason", JsonValue::MakeString( r.reason ) );
			if( !r.text.empty() ) o.set( "text", JsonValue::MakeString( r.text ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectoryDocumentSnapshotRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "document_snapshot" );
			o.set( "reason", JsonValue::MakeString( r.reason ) );
			// Same double-encoding convention as HeadVersionJson
			// (AgentRpc.cpp) and every other head-version field in this
			// file: a monotonic counter starting at 1 stays well under
			// 2^53, so the round-trip through a JSON number is lossless.
			o.set( "head_version_uuid", Num( static_cast<double>( r.headVersionUuid ) ) );
			o.set( "head_version_revision", Num( static_cast<double>( r.headVersionRevision ) ) );
			o.set( "document_text", JsonValue::MakeString( r.documentText ) );
			o.set( "document_bytes", Num( static_cast<double>( r.documentBytes ) ) );
			return JsonSerialize( o );
		}

		std::string SerializeTrajectoryRecord( const TrajectorySummaryRecord& r,
			const std::string& traceId, const std::string& dottedOrder )
		{
			JsonValue o = CommonObj( traceId, dottedOrder, "summary" );
			o.set( "n_turns", Num( static_cast<double>( r.nTurns ) ) );
			o.set( "n_tool_calls", Num( static_cast<double>( r.nToolCalls ) ) );
			o.set( "gen_ai.usage.input_tokens", Num( static_cast<double>( r.totalInputTokens ) ) );
			o.set( "gen_ai.usage.output_tokens", Num( static_cast<double>( r.totalOutputTokens ) ) );
			o.set( "gen_ai.usage.reasoning_output_tokens",
			       Num( static_cast<double>( r.totalReasoningOutputTokens ) ) );
			// The rollup sums the CLAMPED subsets (it must, to stay a subset of
			// the output total), so a run in which every turn contradicted
			// itself is arithmetically indistinguishable from a healthy one.
			// This count is the distinguisher -- always present, 0 when clean.
			o.set( "gen_ai.usage.reasoning_clamped_turns",
			       Num( static_cast<double>( r.nReasoningClampedTurns ) ) );
			o.set( "gen_ai.usage.cache_read_input_tokens",
			       Num( static_cast<double>( r.totalCacheReadInputTokens ) ) );
			o.set( "total_latency_ms", Num( static_cast<double>( r.totalLatencyMs ) ) );
			o.set( "wall_ms", Num( static_cast<double>( r.wallMs ) ) );
			o.set( "status", JsonValue::MakeString( r.status ) );
			return JsonSerialize( o );
		}

		//==============================================================
		// GPT slice item 3 (2026-08-24): the trajectory-file dedup.  See
		// ChatTrajectory.h's kTrajectoryDedupRefMarker doc for the design.
		//==============================================================

		//! Review-round C, P3-c: the marker's JSON LITERAL, shared by the
		//! write side (DedupeResponseBody_) and the read side
		//! (ExpandOneDedupKey_) so the two cannot disagree about its exact
		//! bytes.  A JSON OBJECT, not a bare string -- neither `tools`
		//! (always an array) nor `instructions` (always a string) can EVER
		//! legitimately hold a JSON object under the Responses API schema
		//! this dedup targets, so this marker is STRUCTURALLY impossible
		//! to collide with a genuine value, not merely "vanishingly
		//! unlikely" the way a same-shaped string sentinel would be.  An
		//! earlier draft used a bare `"__RISE_TRAJECTORY_DEDUP_REF__"`
		//! string literal -- indistinguishable, by construction, from a
		//! genuine `instructions` value that happened to equal that exact
		//! text (caught in review: ExpandOneDedupKey_ compares raw SPAN
		//! TEXT, so a same-shaped genuine string is not a decoding
		//! ambiguity a "parse and compare" fix would remove either -- the
		//! ambiguity is in the VALUE, not the encoding).  kTrajectoryDedupRefMarker
		//! itself stays a plain tag string, embedded as this object's ONE
		//! member's value, purely for grep-ability in a raw trajectory
		//! file.
		static std::string TrajectoryDedupMarkerLiteral_()
		{
			return std::string( "{\"$dedupRef\":\"" ) + kTrajectoryDedupRefMarker + "\"}";
		}

		//! One key's expand-in-place step, shared by both keys below.
		//! Returns `body` unchanged if `key` is not a top-level member.
		static std::string ExpandOneDedupKey_( const std::string& body, const char* key,
		                                       std::string& cache, bool& have )
		{
			std::size_t vs, ve;
			if( !FindTopLevelJsonValueSpan_( body, 0, key, vs, ve ) ) return body;
			const std::string spanText = body.substr( vs, ve - vs );
			if( spanText == TrajectoryDedupMarkerLiteral_() ) {
				if( !have ) return body;   // no prior real value recorded: leave the marker (never guess)
				return body.substr( 0, vs ) + cache + body.substr( ve );
			}
			cache = spanText;
			have  = true;
			return body;
		}

		std::string ExpandTrajectoryResponseBody( const std::string& bodyJson,
		                                          TrajectoryDedupExpandState& state )
		{
			if( bodyJson.empty() || bodyJson[0] != '{' ) return bodyJson;
			std::string out = bodyJson;
			out = ExpandOneDedupKey_( out, "tools", state.toolsSpan, state.haveTools );
			out = ExpandOneDedupKey_( out, "instructions", state.instructionsSpan, state.haveInstructions );
			return out;
		}

		//==============================================================
		// Redaction (unconditional).
		//==============================================================
		std::string RedactTrajectoryLine( const std::string& line )
		{
			// Fixed api-key-shaped patterns.  Static so the (nontrivial)
			// regex compile happens once.  ECMAScript grammar (the default).
			static const std::regex kSk( "sk-[A-Za-z0-9_-]{8,}" );
			static const std::regex kAiza( "AIza[A-Za-z0-9_-]{10,}" );
			static const std::regex kBearer( "Bearer\\s+[A-Za-z0-9._-]{8,}",
			                                 std::regex::ECMAScript | std::regex::icase );
			static const std::string kRedacted = "[REDACTED]";

			std::string out = std::regex_replace( line, kBearer, kRedacted );
			out = std::regex_replace( out, kSk, kRedacted );
			out = std::regex_replace( out, kAiza, kRedacted );
			return out;
		}

		//==============================================================
		// Recorder.
		//==============================================================
		ChatTrajectoryRecorder::ChatTrajectoryRecorder(
			std::function<void(const std::string&)> sink,
			const ChatTrajectoryConfig& config ) :
			mSink( std::move( sink ) ),
			mClock( config.clock ),
			mTraceId( config.traceId.empty() ? MakeTrajectoryTraceId() : config.traceId ),
			mCounter( 0 ),
			mStartedAtMs( 0 ),
			mNTurns( 0 ),
			mNToolCalls( 0 ),
			mTotalInputTokens( 0 ),
			mTotalOutputTokens( 0 ),
			mTotalReasoningOutputTokens( 0 ),
			mNReasoningClampedTurns( 0 ),
			mTotalCacheReadInputTokens( 0 ),
			mTotalLatencyMs( 0 ),
			mHaveLastResponseTools( false ),
			mHaveLastResponseInstructions( false )
		{
		}

		int64_t ChatTrajectoryRecorder::Now() const
		{
			if( mClock ) return mClock();
			return TrajectoryNowMs();
		}

		std::string ChatTrajectoryRecorder::NextDottedOrder()
		{
			return TrajectoryDottedOrder( Now(), mCounter++ );
		}

		std::string ChatTrajectoryRecorder::Emit( const std::string& serializedLine )
		{
			const std::string redacted = RedactTrajectoryLine( serializedLine );
			// Review-round P2: the "recording never disrupts the chat"
			// contract must hold for ANY sink, not just the shipped
			// non-throwing file sink.  A throwing sink is swallowed and
			// recording is disabled for the rest of the session (a broken
			// sink stays broken -- throwing once per record would just be
			// noise on top of a lost trajectory).
			if( mSink ) {
				try {
					mSink( redacted );
				}
				catch( ... ) {
					mSink = nullptr;
				}
			}
			return redacted;
		}

		std::string ChatTrajectoryRecorder::EmitSession( const TrajectorySessionRecord& in )
		{
			TrajectorySessionRecord r = in;
			mStartedAtMs = ( r.startedAtMs != 0 ) ? r.startedAtMs : Now();
			r.startedAtMs = mStartedAtMs;
			// GPT slice item 3: a fresh `session` record is a fresh dedup
			// baseline -- a mid-file provider switch (SetProvider resets
			// the transcript and rolls a fresh session, per AgentEval
			// Runner's own review-round-P2 comment on exactly this shape)
			// must not let the NEW session's first llm record dedupe
			// against the OLD session's tools/instructions.
			mHaveLastResponseTools = false;
			mLastResponseToolsSpan.clear();
			mHaveLastResponseInstructions = false;
			mLastResponseInstructionsSpan.clear();
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::EmitUser( const TrajectoryUserRecord& r )
		{
			++mNTurns;
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::DedupeResponseBody_( const std::string& bodyJson )
		{
			if( bodyJson.empty() || bodyJson[0] != '{' ) return bodyJson;
			std::string out = bodyJson;
			for( int pass = 0; pass < 2; ++pass ) {
				const char* key = ( pass == 0 ) ? "tools" : "instructions";
				std::string& cache = ( pass == 0 ) ? mLastResponseToolsSpan : mLastResponseInstructionsSpan;
				bool&        have  = ( pass == 0 ) ? mHaveLastResponseTools : mHaveLastResponseInstructions;
				std::size_t vs, ve;
				if( !FindTopLevelJsonValueSpan_( out, 0, key, vs, ve ) ) continue;
				const std::string spanText = out.substr( vs, ve - vs );
				// Review-round C, P3-c: a genuine value that happens to be
				// marker-SHAPED is left untouched -- neither cached (which
				// would corrupt a later expand's substitution) nor
				// deduped this round.  Structurally UNREACHABLE today
				// (TrajectoryDedupMarkerLiteral_'s own doc: `tools` is
				// always an array, `instructions` always a string, and
				// the marker is a JSON OBJECT, so spanText can never
				// equal it) -- kept as a defensive belt for the day a
				// third key is added to this dedup with a shape that
				// COULD coincide.
				if( spanText == TrajectoryDedupMarkerLiteral_() ) continue;
				if( have && cache == spanText ) {
					out = out.substr( 0, vs ) + TrajectoryDedupMarkerLiteral_() + out.substr( ve );
				} else {
					cache = spanText;
					have  = true;
				}
			}
			return out;
		}

		std::string ChatTrajectoryRecorder::EmitLlm( const TrajectoryLlmRecord& in )
		{
			// GPT slice item 3 (2026-08-24): dedupe `response_body`'s
			// `tools`/`instructions` against this recorder's running
			// baseline BEFORE anything below touches `r.responseBody` --
			// applies uniformly to both the auxiliary and main-turn paths
			// (an auxiliary round's tools legitimately differ from the
			// main conversation's, in which case this just becomes the
			// new baseline; a matching one dedupes the same as a main-
			// turn record would).  See ChatTrajectory.h's
			// kTrajectoryDedupRefMarker doc for the full design.
			TrajectoryLlmRecord r = in;
			r.responseBody = DedupeResponseBody_( r.responseBody );

			// A purpose-tagged (auxiliary) round is recorded in FULL on its
			// own line -- the accumulators below feed ONLY the summary's
			// rollup, which is documented (and consumed by the eval
			// harness) as the MAIN conversation's cost.  An auxiliary round
			// (e.g. the Mac GUI's prompt-triage pre-flight) never was part
			// of that conversation, so it must not inflate n_turns-adjacent
			// totals or make the summary line lie about how many main-turn
			// LLM rounds this session made.
			if( !r.purpose.empty() )
				return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
			if( r.inputTokens > 0 ) mTotalInputTokens += r.inputTokens;
			if( r.outputTokens > 0 ) mTotalOutputTokens += r.outputTokens;
			// The reasoning total tracks the SAME turns as the output total:
			// each record's reasoning is a subset of that record's output, so
			// the two roll up consistently (the run-level reasoning share is
			// totalReasoning / totalOutput).  The per-record invariant
			// (ChatUsage, enforced in the codecs) bounds each ADDEND; it says
			// nothing about these CROSS-TURN accumulators, which are plain
			// `long long +=`.  Reaching overflow needs ~9.2e6 turns each
			// saturated at the 1e12 per-count ceiling -- unreachable for a
			// chat session, and deliberately left unguarded rather than
			// carrying saturation machinery no run can exercise.
			if( r.reasoningOutputTokens > 0 ) mTotalReasoningOutputTokens += r.reasoningOutputTokens;
			// Counts TURNS, not tokens: the clamped magnitude is already lost
			// from the totals by construction, so the rollup reports how often
			// the anomaly fired and the per-record
			// gen_ai.usage.reasoning_output_tokens_reported carries the detail.
			if( r.reasoningClamped ) ++mNReasoningClampedTurns;
			if( r.cacheReadInputTokens > 0 ) mTotalCacheReadInputTokens += r.cacheReadInputTokens;
			if( r.latencyMs > 0 ) mTotalLatencyMs += r.latencyMs;
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::EmitTool( const TrajectoryToolRecord& r )
		{
			++mNToolCalls;
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::EmitHistoryEdit( const TrajectoryHistoryEditRecord& r )
		{
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::EmitDocumentSnapshot( const TrajectoryDocumentSnapshotRecord& r )
		{
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		std::string ChatTrajectoryRecorder::EmitSummary( const std::string& status )
		{
			TrajectorySummaryRecord r;
			r.nTurns = mNTurns;
			r.nToolCalls = mNToolCalls;
			r.totalInputTokens = mTotalInputTokens;
			r.totalOutputTokens = mTotalOutputTokens;
			r.totalReasoningOutputTokens = mTotalReasoningOutputTokens;
			r.nReasoningClampedTurns = mNReasoningClampedTurns;
			r.totalCacheReadInputTokens = mTotalCacheReadInputTokens;
			r.totalLatencyMs = mTotalLatencyMs;
			r.wallMs = Now() - mStartedAtMs;
			if( r.wallMs < 0 ) r.wallMs = 0;
			r.status = status;
			return Emit( SerializeTrajectoryRecord( r, mTraceId, NextDottedOrder() ) );
		}

		//==============================================================
		// Doc 92 S14: server-side MCP trajectory.
		//==============================================================
		namespace
		{
			bool IsBase64Char( char c )
			{
				return ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) ||
				       ( c >= '0' && c <= '9' ) || c == '+' || c == '/' || c == '=';
			}

			//! True when `s` is wholly base64, tolerating the CR/LF a line-wrapped
			//! (MIME / `base64` CLI) encoding adds.  `payload` counts the base64 chars.
			bool IsBase64Run( const std::string& s, std::size_t& payload )
			{
				payload = 0;
				for( char c : s ) {
					if( c == '\n' || c == '\r' ) continue;
					if( !IsBase64Char( c ) ) return false;
					++payload;
				}
				return true;
			}

			const std::size_t kMinElidedBase64 = 1024;

			//! Elide the base64 payload of a data URI (`;base64,` followed by a run of
			//! base64 chars and line breaks) inside a larger string, keeping the prefix.
			std::string ElideDataUriPayloads( const std::string& s )
			{
				static const std::string kMark = ";base64,";
				std::string out;
				std::size_t pos = 0;
				for( ;; ) {
					const std::size_t at = s.find( kMark, pos );
					if( at == std::string::npos ) break;
					const std::size_t start = at + kMark.size();
					std::size_t end = start, payload = 0;
					while( end < s.size() && ( IsBase64Char( s[end] ) || s[end] == '\n' || s[end] == '\r' ) ) {
						if( s[end] != '\n' && s[end] != '\r' ) ++payload;
						++end;
					}
					if( payload < kMinElidedBase64 ) {
						out.append( s, pos, start - pos );
						pos = start;
						continue;
					}
					out.append( s, pos, start - pos );
					out += "<elided " + std::to_string( payload ) + " bytes base64>";
					pos = end;
				}
				out.append( s, pos, std::string::npos );
				return out;
			}

			JsonValue ElideBase64Value( const JsonValue& v )
			{
				if( v.isString() ) {
					const std::string& s = v.asString();
					std::size_t payload = 0;
					if( s.size() >= kMinElidedBase64 && IsBase64Run( s, payload ) && payload >= kMinElidedBase64 )
						return JsonValue::MakeString( "<elided " + std::to_string( payload ) + " bytes base64>" );
					if( s.find( ";base64," ) != std::string::npos ) return JsonValue::MakeString( ElideDataUriPayloads( s ) );
					return v;
				}
				if( v.isArray() ) {
					JsonValue a = JsonValue::MakeArray();
					for( std::size_t i = 0; i < v.size(); ++i ) a.push_back( ElideBase64Value( v.at( i ) ) );
					return a;
				}
				if( v.isObject() ) {
					JsonValue o = JsonValue::MakeObject();
					for( const auto& kv : v.members() ) o.set( kv.first, ElideBase64Value( kv.second ) );
					return o;
				}
				return v;
			}

			std::string ScrubSecrets( std::string line, const std::vector<std::string>& secrets )
			{
				for( const std::string& sec : secrets ) {
					if( sec.size() < 4 ) continue;   // a trivially short "secret" would shred the line
					std::size_t pos = 0;
					while( ( pos = line.find( sec, pos ) ) != std::string::npos ) {
						line.replace( pos, sec.size(), "[REDACTED]" );
						pos += 10;
					}
				}
				return line;
			}
		}

		std::string ElideBase64InJson( const std::string& json )
		{
			JsonValue v; std::string err;
			if( !JsonParse( json, v, err ) ) return json;
			return JsonSerialize( ElideBase64Value( v ) );
		}

		struct McpTrajectoryRecorder::Impl
		{
			std::unique_ptr<ChatTrajectoryRecorder> rec;
			std::function<int64_t()> clock;
			std::string scenePath;
			long long   sceneHeadVersion;
			std::string clientJson;
			std::string clientModel;
			bool sessionEmitted;
			bool finished;

			Impl() : sceneHeadVersion( -1 ), sessionEmitted( false ), finished( false ) {}

			void EnsureSession()
			{
				if( sessionEmitted ) return;
				sessionEmitted = true;
				TrajectorySessionRecord s;
				s.provider = "mcp";
				s.requestModel = clientModel.empty() ? std::string( "unknown-mcp-client" ) : clientModel;
				s.scenePath = scenePath;
				s.sceneHeadVersion = sceneHeadVersion;
				s.mcpClientJson = clientJson;
				rec->EmitSession( s );
			}
		};

		McpTrajectoryRecorder::McpTrajectoryRecorder( std::function<void(const std::string&)> sink,
		                                              const ChatTrajectoryConfig& config,
		                                              const std::vector<std::string>& secrets )
			: mImpl( new Impl )
		{
			mImpl->clock = config.clock;
			mImpl->scenePath = config.scenePath;
			mImpl->sceneHeadVersion = config.sceneHeadVersion;
			const std::vector<std::string> secretsCopy = secrets;
			std::function<void(const std::string&)> inner = std::move( sink );
			// The scrub runs AFTER the recorder's own unconditional redaction, on
			// the line that is about to leave the process.
			std::function<void(const std::string&)> scrubbed = [inner, secretsCopy]( const std::string& line ) {
				if( inner ) inner( ScrubSecrets( line, secretsCopy ) );
			};
			mImpl->rec.reset( new ChatTrajectoryRecorder( scrubbed, config ) );
		}

		McpTrajectoryRecorder::~McpTrajectoryRecorder() { delete mImpl; }

		int64_t McpTrajectoryRecorder::NowMs() const
		{
			return mImpl->clock ? mImpl->clock() : TrajectoryNowMs();
		}

		int McpTrajectoryRecorder::NToolCalls() const { return mImpl->rec->NToolCalls(); }
		const std::string& McpTrajectoryRecorder::TraceId() const { return mImpl->rec->TraceId(); }

		void McpTrajectoryRecorder::Observe( const std::string& requestLine, const std::string& responseLine, int64_t startMs )
		{
			try {
				if( mImpl->finished ) return;
				JsonValue req; std::string perr;
				if( !JsonParse( requestLine, req, perr ) || !req.isObject() ) return;
				if( !req.get( "method" ).isString() ) return;
				const std::string method = req.get( "method" ).asString();
				const JsonValue& params = req.get( "params" );

				if( method == "initialize" ) {
					if( mImpl->sessionEmitted ) return;
					JsonValue c = JsonValue::MakeObject();
					if( params.has( "protocolVersion" ) ) c.set( "protocolVersion", params.get( "protocolVersion" ) );
					if( params.has( "clientInfo" ) ) c.set( "clientInfo", params.get( "clientInfo" ) );
					mImpl->clientJson = JsonSerialize( c );
					const JsonValue& ci = params.get( "clientInfo" );
					if( ci.isObject() && ci.get( "name" ).isString() ) {
						mImpl->clientModel = ci.get( "name" ).asString();
						if( ci.get( "version" ).isString() ) mImpl->clientModel += "/" + ci.get( "version" ).asString();
					}
					mImpl->EnsureSession();
					return;
				}
				if( method != "tools/call" || !req.has( "id" ) ) return;
				mImpl->EnsureSession();

				TrajectoryToolRecord t;
				t.name = params.get( "name" ).asString();
				t.callId = JsonSerialize( req.get( "id" ) );
				{
					const JsonValue& a = params.get( "arguments" );
					t.argsJson = a.isObject() ? JsonSerialize( ElideBase64Value( a ) ) : std::string( "{}" );
				}
				t.mcpResponseBytes = static_cast<long long>( responseLine.size() );
				const int64_t now = NowMs();
				t.latencyMs = now >= startMs ? now - startMs : 0;

				// Re-shape the MCP result into the in-app {result|error} envelope.
				JsonValue env = JsonValue::MakeObject();
				env.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				env.set( "id", req.get( "id" ) );
				JsonValue resp;
				if( !JsonParse( responseLine, resp, perr ) || !resp.isObject() ) {
					t.error = true;
					JsonValue e = JsonValue::MakeObject();
					e.set( "message", JsonValue::MakeString( "unparseable MCP response" ) );
					env.set( "error", e );
				} else if( resp.has( "error" ) ) {
					t.error = true;
					env.set( "error", resp.get( "error" ) );
				} else {
					const JsonValue& result = resp.get( "result" );
					const bool isError = result.get( "isError" ).asBool( false );
					std::string text;
					const JsonValue& content = result.get( "content" );
					for( std::size_t i = 0; i < content.size(); ++i ) {
						const JsonValue& b = content.at( i );
						if( b.get( "type" ).asString() == "text" ) { text = b.get( "text" ).asString(); break; }
					}
					JsonValue inner; std::string ierr;
					const bool parsed = JsonParse( text, inner, ierr );
					if( !parsed ) {
						inner = JsonValue::MakeObject();
						inner.set( isError ? "message" : "text", JsonValue::MakeString( text ) );
					}
					if( isError ) {
						t.error = true;
						env.set( "error", inner );
					} else {
						env.set( "result", inner );
						const JsonValue& hv = inner.get( "headVersion" );
						if( hv.isObject() && hv.get( "revision" ).isNumber() )
							t.headVersionAfter = static_cast<long long>( hv.get( "revision" ).asNumber() );
						else if( hv.isNumber() )
							t.headVersionAfter = static_cast<long long>( hv.asNumber() );
					}
				}
				t.jsonRpcResponse = JsonSerialize( ElideBase64Value( env ) );
				mImpl->rec->EmitTool( t );
			}
			catch( ... ) {}   // recording never disrupts the session
		}

		void McpTrajectoryRecorder::Finish( const std::string& status, bool haveDocument,
		                                    const std::string& documentText, uint64_t headUuid, uint64_t headRevision )
		{
			try {
				if( mImpl->finished ) return;
				mImpl->finished = true;
				mImpl->EnsureSession();
				if( haveDocument ) {
					TrajectoryDocumentSnapshotRecord d;
					d.reason = "session_end";
					d.headVersionUuid = headUuid;
					d.headVersionRevision = headRevision;
					d.documentText = documentText;
					d.documentBytes = static_cast<long long>( documentText.size() );
					mImpl->rec->EmitDocumentSnapshot( d );
				}
				mImpl->rec->EmitSummary( status );
			}
			catch( ... ) {}
		}

		//==============================================================
		// IO-edge helpers.
		//==============================================================
		int64_t TrajectoryNowMs()
		{
			using namespace std::chrono;
			return duration_cast<milliseconds>(
				system_clock::now().time_since_epoch() ).count();
		}

		std::string MakeTrajectoryTraceId()
		{
			// A random v4-shaped uuid.  std::random_device seeds an mt19937_64;
			// two 64-bit draws give the 128 bits.  Not crypto-strength -- a
			// session label, not a secret.
			std::random_device rd;
			std::mt19937_64 gen(
				( static_cast<uint64_t>( rd() ) << 32 ) ^ static_cast<uint64_t>( rd() ) ^
				static_cast<uint64_t>( TrajectoryNowMs() ) );
			uint64_t hi = gen();
			uint64_t lo = gen();
			unsigned char b[16];
			for( int i = 0; i < 8; ++i ) b[i]     = static_cast<unsigned char>( ( hi >> ( 8 * i ) ) & 0xFF );
			for( int i = 0; i < 8; ++i ) b[8 + i] = static_cast<unsigned char>( ( lo >> ( 8 * i ) ) & 0xFF );
			b[6] = static_cast<unsigned char>( ( b[6] & 0x0F ) | 0x40 );   // version 4
			b[8] = static_cast<unsigned char>( ( b[8] & 0x3F ) | 0x80 );   // variant
			static const char* const kHex = "0123456789abcdef";
			std::string out;
			out.reserve( 36 );
			for( int i = 0; i < 16; ++i ) {
				if( i == 4 || i == 6 || i == 8 || i == 10 ) out += '-';
				out += kHex[( b[i] >> 4 ) & 0xF];
				out += kHex[b[i] & 0xF];
			}
			return out;
		}

		std::function<void(const std::string&)> MakeTrajectoryFileSink( const std::string& path )
		{
			// Create parent directories once; open the file for append and
			// keep the handle in a shared_ptr the lambda co-owns.  A failed
			// create/open yields a no-op sink (recording never disrupts the
			// chat) -- but the failure is reported ONCE via the library
			// logger rather than swallowed outright, so a misconfigured or
			// unwritable trajectory directory is discoverable instead of
			// masquerading as "recording is on and nothing is wrong" (the
			// GUI toggle has no other way to surface this).  `loggedFailure`
			// is shared with the returned lambda so the guard covers BOTH
			// the create-directories failure below and a later open()
			// failure without double-logging.
			bool dirCreateFailed = false;
			std::string dirCreateReason;
			try {
				std::filesystem::path p( path );
				if( p.has_parent_path() )
					std::filesystem::create_directories( p.parent_path() );
			}
			catch( const std::exception& e ) {
				dirCreateFailed = true;
				dirCreateReason = e.what();
			}
			catch( ... ) {
				dirCreateFailed = true;
				dirCreateReason = "unknown filesystem error";
			}

			// Open LAZILY on the first line so a session that records nothing
			// leaves no empty file behind (the GUI attaches a sink at every
			// scene open / provider switch, most of which never chat).
			std::shared_ptr<std::ofstream> f = std::make_shared<std::ofstream>();
			std::shared_ptr<bool> loggedFailure = std::make_shared<bool>( false );
			std::string pathCopy = path;

			if( dirCreateFailed ) {
				*loggedFailure = true;   // the lazy open below would just repeat this
				GlobalLog()->PrintEx( eLog_Warning,
					"ChatTrajectory: failed to create trajectory directory for '%s' (%s); "
					"trajectory recording is disabled for this session.",
					pathCopy.c_str(), dirCreateReason.c_str() );
			}

			return [f, pathCopy, loggedFailure]( const std::string& line ) {
				if( !f->is_open() ) {
					f->open( pathCopy, std::ios::app | std::ios::binary );
					if( !f->is_open() ) {
						if( !*loggedFailure ) {
							*loggedFailure = true;
							GlobalLog()->PrintEx( eLog_Warning,
								"ChatTrajectory: failed to open trajectory file '%s' for append; "
								"trajectory recording is disabled for this session.",
								pathCopy.c_str() );
						}
						return;
					}
				}
				( *f ) << line << '\n';
				f->flush();
			};
		}

		void PruneTrajectoryDir( const std::string& dir, int maxFiles, long long maxBytes )
		{
			try {
				std::filesystem::path d( dir );
				if( !std::filesystem::is_directory( d ) ) return;

				struct Entry { std::filesystem::path path; std::filesystem::file_time_type mtime; long long size; };
				std::vector<Entry> entries;
				long long total = 0;
				for( const std::filesystem::directory_entry& e :
				     std::filesystem::directory_iterator( d ) ) {
					if( !e.is_regular_file() ) continue;
					if( e.path().extension() != ".jsonl" ) continue;
					Entry en;
					en.path = e.path();
					en.mtime = std::filesystem::last_write_time( e.path() );
					en.size = static_cast<long long>( std::filesystem::file_size( e.path() ) );
					total += en.size;
					entries.push_back( en );
				}

				// Oldest first.
				std::sort( entries.begin(), entries.end(),
					[]( const Entry& a, const Entry& b ) { return a.mtime < b.mtime; } );

				std::size_t idx = 0;
				while( idx < entries.size() &&
				       ( ( maxFiles > 0 && static_cast<int>( entries.size() - idx ) > maxFiles ) ||
				         ( maxBytes > 0 && total > maxBytes ) ) ) {
					std::error_code ec;
					std::filesystem::remove( entries[idx].path, ec );
					if( !ec ) total -= entries[idx].size;
					++idx;
				}
			}
			catch( ... ) {}
		}
	}
}
