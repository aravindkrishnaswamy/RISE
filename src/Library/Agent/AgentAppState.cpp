//////////////////////////////////////////////////////////////////////
//
//  AgentAppState.cpp - doc 94 Q1 and Q3 (see AgentAppState.h).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentAppState.h"
#include "AgentSession.h"
#include "RenderJobManager.h"

#include "../Interfaces/ILog.h"
#include "../Interfaces/ILogPriv.h"
#include "../Interfaces/ILogPrinter.h"
#include "../SceneEditor/FileIdentity.h"
#include "../SceneEditor/SceneEditController.h"
#include "../Utilities/Reference.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace RISE
{
	namespace Agent
	{
		//////////////////////////////////////////////////////////////
		// The log ring
		//////////////////////////////////////////////////////////////

		namespace
		{
			//! What the window's log drawer prints (RISEBridge's BlockLogPrinter): everything but info.
			const int kDrawerLevels = eLog_Event | eLog_Warning | eLog_Error | eLog_Fatal;

			class LogRingPrinter : public virtual ILogPrinter, public virtual Implementation::Reference
			{
			public:
				void Print( const LogEvent& event ) override
				{
					// The harness transport's own access line ("agent-http: POST /mcp -> 200 ...") is left out:
					// every call would log itself, and a tail would never come to rest.
					if( ( event.eType & kDrawerLevels ) && std::strncmp( event.szMessage, "agent-http: ", 12 ) != 0 )
						AgentLogRing::Instance().Append( event.eType, event.szMessage );
				}
				void Flush() override {}
			protected:
				virtual ~LogRingPrinter() {}
			};

			std::int64_t NowMs()
			{
				return std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch() ).count();
			}
		}

		AgentLogRing& AgentLogRing::Instance()
		{
			static AgentLogRing* ring = new AgentLogRing();   // never destroyed: the log may print until exit
			return *ring;
		}

		void AgentLogRing::Install()
		{
			static std::once_flag once;
			std::call_once( once, []() {
				Instance();
				LogRingPrinter* printer = new LogRingPrinter();
				printer->addref();   // ours, for the life of the process: the log's RemoveAllPrinters releases only its own
				if( ILogPriv* log = GlobalLogPriv() ) log->AddPrinter( printer );
			} );
		}

		void AgentLogRing::Append( const int level, const char* text )
		{
			Line line;
			line.level = level;
			line.timeMs = NowMs();
			line.text = text ? text : "";
			while( !line.text.empty() && ( line.text.back() == '\n' || line.text.back() == '\r' ) ) line.text.pop_back();
			if( line.text.size() > kLineBytes ) line.text.resize( kLineBytes );
			std::lock_guard<std::mutex> lk( mMutex );
			line.seq = mNextSeq++;
			if( mLines.size() < kCapacity ) mLines.push_back( std::move( line ) );
			else {
				mLines[mHead] = std::move( line );
				mHead = ( mHead + 1 ) % kCapacity;
			}
		}

		void AgentLogRing::MarkCleared()
		{
			std::lock_guard<std::mutex> lk( mMutex );
			mClearedThrough = mNextSeq - 1;
		}

		AgentLogRing::ReadResult AgentLogRing::Read( const bool hasSince, const std::uint64_t since, const std::size_t limit ) const
		{
			ReadResult r;
			std::lock_guard<std::mutex> lk( mMutex );
			r.newest = mNextSeq - 1;
			r.clearedThrough = mClearedThrough;
			const std::size_t n = mLines.size();
			if( n == 0 ) return r;
			const auto at = [&]( std::size_t i ) -> const Line& { return mLines[( mHead + i ) % n]; };
			r.oldest = at( 0 ).seq;
			// Never before the drawer's last clear, cursor or not: the harness sees what the drawer could show.
			const std::uint64_t after = ( hasSince && since > mClearedThrough ) ? since : mClearedThrough;
			// The first held line after `after` (seqs are consecutive in the ring).
			std::size_t first = n;
			if( after < r.oldest ) first = 0;
			else if( after < r.newest ) first = static_cast<std::size_t>( after + 1 - r.oldest );
			if( after + 1 < r.oldest ) r.missed = r.oldest - after - 1;
			if( first >= n || limit == 0 ) { r.more = first < n; return r; }
			std::size_t from = first;
			if( !hasSince && n - first > limit ) from = n - limit;   // the drawer's last lines
			const std::size_t to = std::min( n, from + limit );
			for( std::size_t i = from; i < to; ++i ) r.lines.push_back( at( i ) );
			r.more = to < n;
			return r;
		}

		//////////////////////////////////////////////////////////////
		// The verbs
		//////////////////////////////////////////////////////////////

		bool IsAgentAppStateVerb( const std::string& m )
		{
			return m == "app_state" || m == "read_log" || m == "undo" || m == "redo" || m == "timeline";
		}

		namespace
		{
			typedef SceneEditController SEC;

			JsonValue Str( const std::string& s ) { return JsonValue::MakeString( s ); }
			JsonValue Num( double d ) { return JsonValue::MakeNumber( d ); }
			JsonValue Bool( bool b ) { return JsonValue::MakeBool( b ); }

			//! Text that reaches the wire from the window: valid UTF-8, no controls or bidi overrides, bounded.
			std::string Clean( const std::string& s, std::size_t maxBytes = 300 )
			{
				return SEC::SanitizeAgentLabelText( s, maxBytes );
			}

			JsonValue HeadJson( const RISE::Cst::CstHeadVersion& v )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "uuid", Num( static_cast<double>( v.uuid ) ) );
				o.set( "revision", Num( static_cast<double>( v.revision ) ) );
				return o;
			}

			JsonValue StepJson( bool available, const std::string& label )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "available", Bool( available ) );
				o.set( "label", Str( Clean( label, 256 ) ) );
				return o;
			}

			const char* CategoryName( SEC::Category c )
			{
				switch( c ) {
					case SEC::Category::Camera:       return "camera";
					case SEC::Category::Rasterizer:   return "rasterizer";
					case SEC::Category::Object:       return "object";
					case SEC::Category::Light:        return "light";
					case SEC::Category::Film:         return "film";
					case SEC::Category::Material:     return "material";
					case SEC::Category::Medium:       return "medium";
					case SEC::Category::Animation:    return "animation";
					case SEC::Category::SceneVariant: return "scene_variant";
					case SEC::Category::Painter:      return "painter";
					case SEC::Category::Geometry:     return "geometry";
					case SEC::Category::Simulation:   return "simulation";
					case SEC::Category::None:         break;
				}
				return "none";
			}

			const char* ToolName( SEC::Tool t )
			{
				switch( t ) {
					case SEC::Tool::Select:          return "select";
					case SEC::Tool::TranslateObject: return "translate";
					case SEC::Tool::RotateObject:    return "rotate";
					case SEC::Tool::ScaleObject:     return "scale";
					case SEC::Tool::OrbitCamera:     return "orbit";
					case SEC::Tool::PanCamera:       return "pan";
					case SEC::Tool::ZoomCamera:      return "zoom";
					case SEC::Tool::ScrubTimeline:   return "scrub_timeline";
					case SEC::Tool::RollCamera:      return "roll";
				}
				return "select";
			}

			const char* LayoutName( int layout )
			{
				switch( layout ) {
					case 1:  return "two";
					case 2:  return "one_plus_two";
					case 3:  return "quad";
					default: return "single";
				}
			}

			//! `harness:claude-code#2` -> `claude-code` (the name the window shows).
			std::string DisplayName( const std::string& label )
			{
				std::string n = label;
				if( n.compare( 0, 8, "harness:" ) == 0 ) n = n.substr( 8 );
				const std::size_t hash = n.rfind( '#' );
				if( hash != std::string::npos && hash > 0 ) n = n.substr( 0, hash );
				return n.empty() ? label : n;
			}

			//! `path` relative to `root` when it lies inside it (lexically, after resolving what exists).
			bool InsideRoot( const std::string& root, const std::string& path, std::string& rel )
			{
				if( root.empty() || path.empty() ) return false;
				namespace fs = std::filesystem;
				const auto norm = []( const std::string& p ) {
					std::error_code ec;
					fs::path c = fs::weakly_canonical( fs::path( p ), ec );
					return ec ? fs::path( p ).lexically_normal() : c;
				};
				const std::string s = norm( path ).lexically_relative( norm( root ) ).generic_string();
				if( s.empty() || s == "." || s.compare( 0, 2, ".." ) == 0 ) return false;
				rel = s;
				return true;
			}

			std::string FileName( const std::string& path )
			{
				return std::filesystem::path( path ).filename().string();
			}

			//! The jobs this session started, counted by state.
			JsonValue RenderJobsJson( const std::string& requester )
			{
				std::map<std::string, unsigned int> counts;
				for( const RenderJobInfo& j : RenderJobManager::Instance().Jobs( requester ) )
					++counts[RenderJobStateName( j.state )];
				JsonValue o = JsonValue::MakeObject();
				for( const auto& c : counts ) o.set( c.first, Num( c.second ) );
				return o;
			}

			//! Headless has no dirty tracker: the document against the file, as new_scene decides.
			bool HeadlessUnsaved( IJobPriv& job, const std::string& path )
			{
				if( path.empty() ) return job.HasRetainedCstDocument();
				const RISE::Cst::Document* doc = job.HasRetainedCstDocument() ? job.GetCstDocument() : nullptr;
				if( !doc ) return false;
				std::ifstream in( path, std::ios::binary );
				if( !in ) return true;
				const std::string disk( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
				return disk != RISE::Cst::SerializeCst( *doc );
			}

			//! How long app_state waits for the scene lock (a viewport pass holds it briefly).
			const unsigned int kSceneWaitMs = 250;

			bool AppState( AgentSession& s, JsonValue& result )
			{
				result = JsonValue::MakeObject();
				result.set( "ok", Bool( true ) );
				IJobPriv* job = s.SimulationJob();
				SEC* controller = s.SimulationController();
				const std::string requester = s.SessionLabel();
				const std::string root = s.ProjectRoot();
				JsonValue unavailable = JsonValue::MakeArray();
				JsonValue scene = JsonValue::MakeObject();

				if( !controller ) {
					// Headless: one thread, no window.
					result.set( "surface", Str( "headless" ) );
					const std::string path = job ? job->GetCstLoadFileIdentity().filePath : std::string();
					scene.set( "path", Str( path ) );
					scene.set( "untitled", Bool( path.empty() ) );
					const bool unsaved = job && HeadlessUnsaved( *job, path );
					scene.set( "unsavedChanges", Bool( unsaved ) );
					JsonValue reasons = JsonValue::MakeArray();
					if( unsaved ) reasons.push_back( Str( "edits" ) );
					scene.set( "unsavedReasons", reasons );
					if( job ) scene.set( "headVersion", HeadJson( job->GetCstHeadVersion() ) );
					result.set( "scene", scene );
					JsonValue render = JsonValue::MakeObject();
					render.set( "yourJobs", RenderJobsJson( requester ) );
					result.set( "render", render );
					JsonValue window = JsonValue::MakeObject();
					window.set( "available", Bool( false ) );
					window.set( "reason", Str( "headless: there is no window (no selection, history, timeline, viewport or log drawer); revert_to_revision is the way back" ) );
					result.set( "window", window );
					return true;
				}

				SEC::HarnessAppStateRead st;
				controller->ReadHarnessAppState( st, kSceneWaitMs );
				result.set( "surface", Str( "window" ) );

				// scene: the path the window declared ("" = untitled), as save_scene reports paths.
				const std::string path = s.HasDeclaredScenePath() ? s.DeclaredScenePath() : st.scenePath;
				scene.set( "path", Str( path ) );
				scene.set( "untitled", Bool( path.empty() ) );
				// What the window's own close prompt asks about: the scene's edits, and the scene editor's text not
				// yet applied (RenderViewModel.promptToSaveUnsavedWork: sceneEditsDirty || isEditorDirty).
				{
					// SceneEditController::UnsavedReasons, the one definition open_scene / new_scene / close_scene
					// refuse on too (doc 94 Q2).
					JsonValue reasons = JsonValue::MakeArray();
					for( const std::string& r : st.unsavedReasons ) reasons.push_back( Str( r ) );
					scene.set( "unsavedChanges", Bool( reasons.size() > 0 ) );
					scene.set( "unsavedReasons", reasons );
					if( !st.editorTextKnown )
						unavailable.push_back( Str( "scene.unsavedChanges does not include the scene editor's text yet: the window has not reported it" ) );
				}
				if( st.sceneRead ) scene.set( "headVersion", HeadJson( st.head ) );
				result.set( "scene", scene );

				if( st.sceneRead ) {
					JsonValue history = JsonValue::MakeObject();
					history.set( "undo", StepJson( st.undoDepth > 0, st.undoLabel ) );
					history.set( "redo", StepJson( st.redoDepth > 0, st.redoLabel ) );
					result.set( "history", history );
				}
				else unavailable.push_back( Str( "headVersion, history, timeline range and viewport: " + st.sceneReason ) );

				// timeline
				{
					JsonValue t = JsonValue::MakeObject();
					if( st.sceneRead ) {
						t.set( "present", Bool( st.timelinePresent ) );
						if( st.timelinePresent ) {
							t.set( "start", Num( st.timelineStart ) );
							t.set( "end", Num( st.timelineEnd ) );
							t.set( "frames", Num( st.timelineFrames ) );
						}
					}
					t.set( "time", Num( st.time ) );
					t.set( "playing", Bool( st.playing ) );
					if( st.playing ) {
						t.set( "fps", Num( st.playbackFps ) );
						t.set( "loop", Bool( st.playingLoop ) );
					}
					std::string owner = "none";
					if( !st.harnessOwner.empty() ) {
						owner = st.harnessOwner == requester ? "you" : "harness";
						t.set( "ownerName", Str( Clean( DisplayName( st.harnessOwner ), 64 ) ) );
					}
					else if( st.playing || !st.liveRuns.empty() ) owner = "user";
					t.set( "owner", Str( owner ) );
					if( st.liveRead ) {
						JsonValue live = JsonValue::MakeArray();
						for( const std::string& n : st.liveRuns ) live.push_back( Str( Clean( n, 128 ) ) );
						t.set( "liveRuns", live );
					}
					else unavailable.push_back( Str( "timeline.liveRuns: the live-run list was busy; retry" ) );
					result.set( "timeline", t );
				}

				// viewport
				{
					JsonValue v = JsonValue::MakeObject();
					if( st.sceneRead ) {
						v.set( "renderMode", Str( st.paneModes[st.panes.primary < SEC::kViewportPaneCount ? st.panes.primary : 0] ) );   // the primary pane's
						v.set( "xray", Bool( st.xray ) );
						v.set( "layout", Str( LayoutName( st.panes.layout ) ) );
						v.set( "primaryPane", Num( st.panes.primary ) );
						JsonValue panes = JsonValue::MakeArray();
						for( unsigned int i = 0; i < SEC::kViewportPaneCount; ++i ) {
							const SEC::PaneSetSnapshot::Pane& p = st.panes.panes[i];
							if( !p.visible ) continue;
							JsonValue pane = JsonValue::MakeObject();
							pane.set( "pane", Num( i ) );
							pane.set( "mode", Str( st.paneModes[i] ) );
							pane.set( "content", Str( p.contentSource == SEC::PaneContentSource::LastRender ? "last_render" : "interactive" ) );
							const char* camera = "scene_camera";
							if( p.vantageKind == SEC::PaneVantageKind::FreeFly ) camera = "free_fly";
							else if( p.vantageKind == SEC::PaneVantageKind::NamedView ) camera = "named_view";
							pane.set( "camera", Str( camera ) );
							const std::string name( p.namedView.c_str() );
							if( !name.empty() && p.vantageKind != SEC::PaneVantageKind::FreeFly ) pane.set( "cameraName", Str( Clean( name, 128 ) ) );
							panes.push_back( pane );
						}
						v.set( "panes", panes );
					}
					if( st.hostPublished ) v.set( "tool", Str( ToolName( st.tool ) ) );
					JsonValue views = JsonValue::MakeArray();
					for( std::size_t i = 0; i < st.namedViews.size() && i < 64; ++i ) views.push_back( Str( Clean( st.namedViews[i], 128 ) ) );
					v.set( "namedViews", views );
					result.set( "viewport", v );
				}

				// render: the scene's owner from the library; the window's own render as it shows it.
				{
					JsonValue r = JsonValue::MakeObject();
					r.set( "sceneOwnedByRender", Bool( st.renderOwnsScene ) );
					if( st.hostPublished ) {
						const SEC::HostWindowState& h = st.host;
						r.set( "state", Str( Clean( h.renderState, 32 ) ) );
						if( h.renderProgress >= 0 && std::isfinite( h.renderProgress ) ) r.set( "progress", Num( std::min( 1.0, h.renderProgress ) ) );
						if( !h.renderTitle.empty() ) r.set( "title", Str( Clean( h.renderTitle, 200 ) ) );
						if( std::isfinite( h.renderElapsedSeconds ) ) r.set( "elapsedSeconds", Num( h.renderElapsedSeconds ) );
						if( h.renderEtaSeconds >= 0 && std::isfinite( h.renderEtaSeconds ) ) r.set( "etaSeconds", Num( h.renderEtaSeconds ) );
						r.set( "paused", Bool( h.renderPaused ) );
						r.set( "region", Bool( h.renderRegion ) );
						if( !h.renderError.empty() ) r.set( "error", Str( Clean( h.renderError, 1000 ) ) );
					}
					r.set( "yourJobs", RenderJobsJson( requester ) );
					result.set( "render", r );
				}

				if( st.hostPublished ) {
					const SEC::HostWindowState& h = st.host;
					JsonValue sel = JsonValue::MakeObject();
					sel.set( "category", Str( CategoryName( st.selectionCategory ) ) );
					sel.set( "name", Str( Clean( st.selectionName, 256 ) ) );
					result.set( "selection", sel );

					// Recent files: inside the project root by their relative path, elsewhere by name only (they
					// are the user's other work, not this project's).
					JsonValue recent = JsonValue::MakeArray();
					for( std::size_t i = 0; i < h.recentFiles.size() && i < 20; ++i ) {
						JsonValue f = JsonValue::MakeObject();
						std::string rel;
						const bool inside = InsideRoot( root, h.recentFiles[i], rel );
						f.set( inside ? "path" : "name", Str( Clean( inside ? rel : FileName( h.recentFiles[i] ), 256 ) ) );
						f.set( "insideRoot", Bool( inside ) );
						recent.push_back( f );
					}
					result.set( "recentFiles", recent );

					JsonValue n = JsonValue::MakeObject();
					if( !h.historyNotice.empty() ) n.set( "history", Str( Clean( h.historyNotice, 1000 ) ) );
					if( !h.simulationsMessage.empty() ) n.set( "simulations", Str( Clean( h.simulationsMessage, 1000 ) ) );
					JsonValue rows = JsonValue::MakeArray();
					for( std::size_t i = 0; i < h.simulationIssues.size() && i < 32; ++i ) {
						const SEC::HostWindowState::SimulationIssue& row = h.simulationIssues[i];
						JsonValue o = JsonValue::MakeObject();
						o.set( "name", Str( Clean( row.name, 128 ) ) );
						o.set( "state", Str( Clean( row.state, 32 ) ) );
						if( !row.error.empty() ) o.set( "error", Str( Clean( row.error, 600 ) ) );
						if( !row.liveNotice.empty() ) o.set( "liveNotice", Str( Clean( row.liveNotice, 600 ) ) );
						rows.push_back( o );
					}
					if( rows.size() ) n.set( "simulationRows", rows );
					result.set( "notices", n );
					result.set( "windowAgeMs", Num( static_cast<double>( std::max<std::int64_t>( 0, NowMs() - st.hostPublishedMs ) ) ) );
				}
				else unavailable.push_back( Str( "selection, tool, render progress, recentFiles and notices: the window has not published them for this scene yet; retry in a second" ) );
				if( unavailable.size() ) result.set( "unavailable", unavailable );
				return true;
			}

			const char* LevelName( int level )
			{
				if( level & eLog_Fatal )   return "fatal";
				if( level & eLog_Error )   return "error";
				if( level & eLog_Warning ) return "warning";
				return "event";
			}

			bool ReadLog( const JsonValue* sinceArg, const JsonValue* limitArg, JsonValue& result, int& errorCode, std::string& errorMessage )
			{
				bool hasSince = false;
				std::uint64_t since = 0;
				std::size_t limit = 50;
				if( const JsonValue* v = sinceArg ) {
					if( !v->isNull() ) {
						const double d = v->isNumber() ? v->asNumber() : -1;
						if( !( d >= 0 ) || d != std::floor( d ) || d > 9007199254740991.0 ) {
							errorCode = -32602;
							errorMessage = "Invalid params: 'since' must be a non-negative integer (a `next` from an earlier read_log)";
							return false;
						}
						hasSince = true;
						since = static_cast<std::uint64_t>( d );
					}
				}
				if( const JsonValue* v = limitArg ) {
					if( !v->isNull() ) {
						const double d = v->isNumber() ? v->asNumber() : -1;
						if( !( d >= 1 ) || d > 200 || d != std::floor( d ) ) {
							errorCode = -32602;
							errorMessage = "Invalid params: 'limit' must be an integer from 1 to 200";
							return false;
						}
						limit = static_cast<std::size_t>( d );
					}
				}
				const AgentLogRing::ReadResult r = AgentLogRing::Instance().Read( hasSince, since, limit );
				result = JsonValue::MakeObject();
				result.set( "ok", Bool( true ) );
				JsonValue lines = JsonValue::MakeArray();
				const std::size_t kBytes = 24 * 1024;
				std::size_t bytes = 0;
				std::uint64_t last = 0;
				bool cut = false;
				for( const AgentLogRing::Line& l : r.lines ) {
					const std::string text = Clean( l.text, 1000 );
					if( bytes + text.size() > kBytes && lines.size() ) { cut = true; break; }
					bytes += text.size();
					JsonValue o = JsonValue::MakeObject();
					o.set( "seq", Num( static_cast<double>( l.seq ) ) );
					o.set( "level", Str( LevelName( l.level ) ) );
					o.set( "text", Str( text ) );
					o.set( "timeMs", Num( static_cast<double>( l.timeMs ) ) );
					lines.push_back( o );
					last = l.seq;
				}
				result.set( "lines", lines );
				// `next` is the cursor: pass it as `since` for what follows.
				std::uint64_t next = last;
				if( !last ) next = std::min( std::max( hasSince ? since : 0, r.clearedThrough ), r.newest );
				result.set( "next", Num( static_cast<double>( next ) ) );
				result.set( "more", Bool( r.more || cut ) );
				if( r.missed ) result.set( "missed", Num( static_cast<double>( r.missed ) ) );
				return true;
			}

			bool UndoRedo( const std::string& m, AgentSession& s, JsonValue& result )
			{
				result = JsonValue::MakeObject();
				const bool redo = m == "redo";
				SEC* controller = s.SimulationController();
				const auto refuse = [&]( const std::string& message ) {
					result.set( "ok", Bool( false ) );
					result.set( "retriable", Bool( false ) );
					result.set( "reason", Str( "unsupported" ) );
					result.set( "message", Str( message ) );
					return true;
				};
				if( !controller ) return refuse( m + " needs a RISE window (GUI Full control): headless has no shared history; use revert_to_revision" );
				if( !s.OutputPathContainmentArmed() || !s.IsHarnessLabelled() )
					return refuse( m + " is a harness verb (GUI Full control); the window's own Edit menu is the user's" );
				if( s.Authority() != AgentAuthority::Owner ) return refuse( m + " needs Full control" );

				if( controller->SceneClosingNow() ) {
					result.set( "ok", Bool( false ) );
					result.set( "retriable", Bool( false ) );
					result.set( "reason", Str( "scene_closing" ) );
					result.set( "message", Str( "the scene is closing; nothing was undone or redone" ) );
					return true;
				}
				// A render that owns the scene refuses at once (reading the head would wait for it).
				if( controller->RenderOwnsSceneNow() ) {
					result.set( "ok", Bool( false ) );
					result.set( "retriable", Bool( true ) );
					result.set( "reason", Str( "render_owns_scene" ) );
					result.set( "message", Str( "a production or agent render owns the scene; retry when it ends" ) );
					return true;
				}
				s.CaptureHeadForRevert();   // the head it starts from stays reachable for revert_to_revision
				AgentSession* const session = &s;
				// A step the window refuses carries the user's own notice as its message: SceneEditor::Undo / Redo
				// write one for every refusal, with the reason the refusal logged (doc 93 P4: never "see log").
				// The commit-time output-path check, as on every edit this session makes: a step that would bring
				// back an output location outside the project root (one the user or the in-app agent added after
				// this session armed, and later removed) is refused at the commit, and the step stays where it was.
				const unsigned long vetoesBefore = CstCommitVetoRefusalCount();
				( void )TakeLastCstCommitVetoMessage();
				SEC::HarnessHistoryResult h;
				{
					const ScopedCstCommitVeto outputPaths( s.OutputPathCommitCheck() );
					h = controller->HarnessUndoRedo( redo,
						SEC::AgentEditAttribution( String( s.SessionLabel().c_str() ), String( m.c_str() ) ),
						[session]() { return session->HostCommitsEnded(); } );
				}
				if( !h.ok && CstCommitVetoRefusalCount() != vetoesBefore ) {
					const std::string why = TakeLastCstCommitVetoMessage();
					h.reason = "output_path";
					h.retriable = false;
					h.message = std::string( redo ? "the redo" : "the undo" ) + " would bring back an output location this "
						"session may not write" + ( why.empty() ? std::string() : ": " + why ) + "; nothing changed (the user's own " +
						( redo ? "Shift-Cmd-Z" : "Cmd-Z" ) + " can still take this step)";
				}

				result.set( "ok", Bool( h.ok ) );
				if( h.ok ) result.set( redo ? "redone" : "undone", Str( Clean( h.stepLabel, 256 ) ) );
				else {
					result.set( "retriable", Bool( h.retriable ) );
					result.set( "reason", Str( h.reason ) );
					result.set( "message", Str( Clean( h.message, 1000 ) ) );
					if( h.changed ) result.set( "changed", Bool( true ) );
				}
				if( h.head.uuid != 0 ) {
					// Read under the scene lock with the step (or the refusal that reached the lock).
					result.set( "undo", StepJson( h.undoDepth > 0, h.undoLabel ) );
					result.set( "redo", StepJson( h.redoDepth > 0, h.redoLabel ) );
					result.set( "headVersion", HeadJson( h.head ) );
				}
				if( h.ok || h.changed ) {
					// The Harness activity list: who stepped the history, and which step.  No undo label: it is
					// not a step of its own.
					SEC::AgentActivityEntry entry;
					entry.label        = s.SessionLabel();
					entry.verb         = m;
					entry.summary      = SEC::SanitizeAgentLabelText( h.stepLabel, 96 );
					entry.headRevision = h.head.revision;
					entry.timeMs       = NowMs();
					controller->RecordAgentActivity( entry );
				}
				return true;
			}
		}

		namespace
		{
			//! Doc 94 Q4: timeline{action, time?, fps?, loop?}.  Arguments are checked before anything else
			//! (-32602): `time` belongs to seek only, `fps` and `loop` to play only.
			bool Timeline( const JsonValue* actionArg, const JsonValue* timeArg, const JsonValue* fpsArg, const JsonValue* loopArg,
				AgentSession& s, JsonValue& result, int& errorCode, std::string& errorMessage )
			{
				const auto invalid = [&]( const std::string& why ) {
					errorCode = -32602;
					errorMessage = "Invalid params: " + why;
					return false;
				};
				const std::string action = actionArg && actionArg->isString() ? actionArg->asString() : std::string();
				SEC::HarnessTransport transport = SEC::HarnessTransport::Play;
				if( action == "play" ) transport = SEC::HarnessTransport::Play;
				else if( action == "pause" ) transport = SEC::HarnessTransport::Pause;
				else if( action == "stop" ) transport = SEC::HarnessTransport::Stop;
				else if( action == "seek" ) transport = SEC::HarnessTransport::Seek;
				else return invalid( "'action' must be one of \"play\", \"pause\", \"stop\", \"seek\"" );
				const bool hasTime = timeArg && !timeArg->isNull();
				const bool hasFps = fpsArg && !fpsArg->isNull();
				const bool hasLoop = loopArg && !loopArg->isNull();
				double time = 0, fps = 0;
				bool loop = false;
				if( transport == SEC::HarnessTransport::Seek ) {
					if( !hasTime ) return invalid( "'time' (number, seconds) is required for seek" );
					if( !timeArg->isNumber() || !std::isfinite( timeArg->asNumber() ) ) return invalid( "'time' must be a finite number" );
					time = timeArg->asNumber();
				}
				else if( hasTime ) return invalid( "'time' belongs to seek (play starts from the playhead: seek first)" );
				if( transport == SEC::HarnessTransport::Play ) {
					if( hasFps ) {
						const double d = fpsArg->isNumber() ? fpsArg->asNumber() : -1;
						if( !( d > 0 ) || d > 1000 ) return invalid( "'fps' must be a number above 0 and at most 1000" );
						fps = d;
					}
					if( hasLoop ) {
						if( !loopArg->isBool() ) return invalid( "'loop' must be a boolean" );
						loop = loopArg->asBool();
					}
				}
				else if( hasFps || hasLoop ) return invalid( "'fps' and 'loop' belong to play" );

				result = JsonValue::MakeObject();
				SEC* controller = s.SimulationController();
				const auto unsupported = [&]( const std::string& message ) {
					result.set( "ok", Bool( false ) );
					result.set( "retriable", Bool( false ) );
					result.set( "reason", Str( "unsupported" ) );
					result.set( "message", Str( message ) );
					return true;
				};
				if( !controller ) return unsupported( "timeline needs a RISE window (GUI Full control): headless has no playhead" );
				if( !s.OutputPathContainmentArmed() || !s.IsHarnessLabelled() )
					return unsupported( "timeline is a harness verb (GUI Full control); the window's transport is the user's" );
				if( s.Authority() != AgentAuthority::Owner ) return unsupported( "timeline needs Full control" );

				const std::string who = s.SessionLabel();
				SEC::HarnessPlaybackResult r = controller->HarnessTimeline( who, transport, time, fps, loop );
				// The user's playback, or their live run: a harness never takes it over.  Retrying changes nothing
				// until they stop; asking them does.
				if( !r.ok && ( r.reason == "user_playing" || r.reason == "user_live_run" ) ) {
					r.retriable = false;
					r.message += "; ask them";
				}
				result.set( "ok", Bool( r.ok ) );
				result.set( "action", Str( action ) );
				if( !r.ok ) {
					result.set( "reason", Str( r.reason.empty() ? std::string( "refused" ) : r.reason ) );
					result.set( "retriable", Bool( r.retriable ) );
					result.set( "message", Str( Clean( r.message, 1000 ) ) );
				}
				else {
					result.set( "changed", Bool( r.changed ) );
					if( r.pending ) result.set( "pending", Bool( true ) );
					if( !r.message.empty() ) result.set( "note", Str( Clean( r.message, 300 ) ) );
				}

				// The timeline after the call: what app_state's `timeline` says, and the caller's own part.
				SEC::HarnessTimelineStatus st;
				controller->ReadHarnessTimeline( who, st, kSceneWaitMs );
				if( st.rangeRead ) {
					result.set( "start", Num( st.start ) );
					result.set( "end", Num( st.end ) );
					result.set( "frames", Num( st.frames ) );
					result.set( "animated", Bool( st.animated ) );
				}
				else result.set( "unavailable", Str( Clean( st.unavailable, 200 ) ) );
				result.set( "time", Num( st.time ) );
				result.set( "playing", Bool( st.playing ) );
				if( st.playing ) {
					result.set( "fps", Num( st.fps ) );
					result.set( "loop", Bool( st.loop ) );
				}
				std::string owner = "none";
				if( !st.harnessOwner.empty() ) {
					owner = st.harnessOwner == who ? "you" : "harness";
					if( owner == "harness" ) result.set( "ownerName", Str( Clean( DisplayName( st.harnessOwner ), 64 ) ) );
				}
				else if( st.userOwns ) owner = "user";
				result.set( "owner", Str( owner ) );
				if( !st.yourLiveRun.empty() ) result.set( "liveRun", Str( Clean( st.yourLiveRun, 128 ) ) );
				// Where `stop`, or the end of this session, puts the playhead (the user's own time).
				if( st.restores ) result.set( "restoreTime", Num( st.restoreTime ) );

				if( r.ok && r.changed ) {
					// The Harness activity list: one entry per action, a run of seeks (or plays) one entry.
					char text[96];
					if( transport == SEC::HarnessTransport::Seek ) std::snprintf( text, sizeof( text ), "seek to %.4g s", r.time );
					else if( transport == SEC::HarnessTransport::Pause ) std::snprintf( text, sizeof( text ), "pause at %.4g s", r.time );
					else if( transport == SEC::HarnessTransport::Stop ) std::snprintf( text, sizeof( text ), "stop, playhead at %.4g s", r.time );
					else if( fps > 0 ) std::snprintf( text, sizeof( text ), "play at %.4g fps%s", fps, loop ? ", looping" : "" );
					else std::snprintf( text, sizeof( text ), "play%s", loop ? ", looping" : "" );
					SEC::AgentActivityEntry entry;
					entry.label   = who;
					entry.verb    = "timeline";
					entry.subject = action;	// what groups a run of them
					entry.summary = SEC::SanitizeAgentLabelText( text, 96 );
					entry.timeMs  = NowMs();	// headRevision stays 0: no commit
					controller->RecordAgentActivity( entry, /*playback=*/true );
				}
				return true;
			}
		}

		bool HandleAgentReadLogWithoutScene( const JsonValue& params, JsonValue& result, int& errorCode,
		                                     std::string& errorMessage )
		{
			return ReadLog( params.find( "since" ), params.find( "limit" ), result, errorCode, errorMessage );
		}

		bool HandleAgentAppStateVerb( const std::string& m, const JsonValue& params, AgentSession& s,
			JsonValue& result, int& errorCode, std::string& errorMessage )
		{
			if( m == "timeline" ) {
				// One block per verb (the P6 source audit), as read_log's.
				return Timeline( params.find( "action" ), params.find( "time" ), params.find( "fps" ), params.find( "loop" ),
					s, result, errorCode, errorMessage );
			}
			if( m == "app_state" ) return AppState( s, result );
			if( m == "read_log" ) {
				// One block per verb, so the P6 source audit (AgentMcpAdapterTest) sees what each one reads.
				return ReadLog( params.find( "since" ), params.find( "limit" ), result, errorCode, errorMessage );
			}
			if( m == "undo" || m == "redo" ) return UndoRedo( m, s, result );
			errorCode = -32601;
			errorMessage = "Method not found: " + m;
			return false;
		}
	}
}
