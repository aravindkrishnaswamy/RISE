// Simulation M5: the agent's simulation verbs (docs/SIMULATION_SOLVER_CONTRACT.md,
// docs/gui/MCP_TOOL_SURFACE.md §4.4a).  AgentRpc dispatches them here.
//
//   sim_list   {}                                      read-safe
//   sim_status {jobId?}                                read-safe
//   sim_wait   {jobId, timeoutMs?}                     read-safe; timeoutMs default 5000, clamped [0,60000]
//   sim_bake   {simulation? | all?, staleOnly?, force?} Commit autonomy, Owner session
//   sim_cancel {jobId? | simulation?, kill?}           Commit autonomy, Owner session
//   sim_live_start {simulation, fps?}                  live controller only
//   sim_live_stop  {simulation}                        live controller only
//   sim_seek       {time}                              live controller only
//     (an external session: SceneEditController::HarnessLiveStart / Stop / Seek,
//     which never touch playback the user started; doc 93 P5)
//   sim_cache      {}                                  read-safe: where the caches live, per simulation
//   sim_param_get  {simulation, param?}                read-safe: the solver's schema with this chunk's values
//   sim_param_set  {simulation, param, value, occurrence?, baseHeadVersion?}
//                                                      Commit autonomy, Owner session; validated against the
//                                                      solver's schema, then applied through propose_patch
//                                                      (undo, dirty, re-derive); starts no bake
//
// Baking goes through the process-wide SimulationBakeManager, so it works
// the same in a GUI-hosted session and in headless `rise --agent-stdio` /
// `--mcp` (the worker is a separate rise-sim process).  The live verbs need
// an in-app viewport: headless they answer {ok:false, supported:false}.
#ifndef RISE_AGENT_SIMULATION_H
#define RISE_AGENT_SIMULATION_H

#include "Json.h"
#include "ProjectRootJail.h"   // JailRootPin (held by value)
#include <string>

namespace RISE
{
	class IJobPriv;
	class SceneEditController;
	namespace Simulation { struct BakeSceneSnapshot; }

	namespace Agent
	{
		//! True for every sim_* verb above.
		bool IsAgentSimulationVerb( const std::string& method );
		//! True for the verbs that change something outside the document
		//! (start or stop a bake, drive the live viewport): sim_bake,
		//! sim_cancel, sim_live_start, sim_live_stop, sim_seek, sim_param_set.
		bool IsAgentSimulationControlVerb( const std::string& method );

		//! The schema check sim_param_set makes before it edits: the simulation
		//! exists and has a parameter schema, `param` is one of its parameters or
		//! chunk fields, `value` passes the type, range and enum rules, and an
		//! `occurrence` addresses an existing line of a repeatable field.  False
		//! with `error` (a sentence naming what is accepted).
		bool ValidateSimulationParamEdit( IJobPriv& job, SceneEditController* controller,
			const std::string& simulation, const std::string& param, const std::string& value,
			bool hasOccurrence, int occurrence, std::string& error );

		//! Who runs a sim_* verb (doc 92 S7/S9).  The default is the app's
		//! own session: unlabelled bakes, no location rule, any job.
		struct AgentSimulationCaller
		{
			//! The label its bakes (BakeRequest::requester) and its live run
			//! (SceneEditController::HarnessPlaybackOwner) carry; "" = the app.
			std::string requester;
			//! An external session (output-path containment armed): sim_bake
			//! needs a saved document and bakes only into `projectRoot`/caches/
			//! ("" = no root: refused).
			bool        external = false;
			std::string projectRoot;
			//! That root as the directory the session was armed on
			//! (AgentSession::ProjectRootPin): moved or replaced = refused.
			JailRootPin rootPin;
			//! Both external rules on jobs follow from `external`: sim_cancel
			//! reaches only the bakes this session started (`requester`), and
			//! sim_status / sim_wait only this scene's; any other job answers
			//! like an unknown id.
		};

		//! Runs a sim_* verb.  `controller` is the session's live controller,
		//! or null (headless).  False with `errorCode` (a JSON-RPC code) and
		//! `errorMessage` for malformed params; `waitCapMs` bounds sim_wait's
		//! timeoutMs (doc 92 S6: the transport's cap); a refusal the caller can act on
		//! (save first, unknown simulation, nothing to resume) is a SUCCESS
		//! result with ok:false and a message, like render's ok:false.
		bool HandleAgentSimulationVerb( const std::string& method, const JsonValue& params,
			IJobPriv& job, SceneEditController* controller,
			JsonValue& result, int& errorCode, std::string& errorMessage,
			unsigned int waitCapMs = 60000,
			const AgentSimulationCaller& caller = AgentSimulationCaller() );

		//! What a session tells the bake manager about its document: the
		//! Job's scene file, unsaved changes (the serialized Document against
		//! the file's bytes), and its simulations.
		//! `alwaysCompareFile`: compare the file's bytes with the document even
		//! when the controller's edit trackers are clean (external callers).
		bool AgentSimulationSnapshot( IJobPriv& job, SceneEditController* controller,
			Simulation::BakeSceneSnapshot& snapshot, std::string& error, bool alwaysCompareFile = false );
	}
}

#endif
