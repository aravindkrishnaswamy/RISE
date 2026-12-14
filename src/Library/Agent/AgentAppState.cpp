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
#include "../Rendering/InteractivePelRasterizer.h"   // doc 94 Q5: the render-mode registry
#include "../SceneEditor/FileIdentity.h"
#include "../SceneEditor/SceneEditController.h"
#include "../Utilities/Reference.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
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
			return m == "app_state" || m == "read_log" || m == "undo" || m == "redo" || m == "timeline" || m == "view" || m == "select" || m == "graph";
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

			//! app_state's viewport block (doc 94 Q1); every view answer carries it too (Q5).
			JsonValue ViewportJson( const SEC::HarnessAppStateRead& st, const std::string& requester )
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
				// The ones THIS session captured: what it may update or delete (the user's are restore and promote only).
				JsonValue mine = JsonValue::MakeArray();
				for( std::size_t i = 0; i < st.namedViews.size() && i < 64 && i < st.namedViewOwners.size(); ++i )
					if( !requester.empty() && st.namedViewOwners[i] == requester ) mine.push_back( Str( Clean( st.namedViews[i], 128 ) ) );
				if( mine.size() > 0 ) v.set( "namedViewsMine", mine );
				return v;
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
				// Doc 94 root approval: a folder request the user has not answered yet, or just declined.
				if( s.GetWindowRootRequestReader() ) {
					AgentSession::WindowRootRequestView v;
					if( s.GetWindowRootRequestReader()( v ) ) {
						JsonValue rq = JsonValue::MakeObject();
						rq.set( "folder", Str( v.folder ) );
						rq.set( "label", Str( v.label ) );
						rq.set( "state", Str( v.state ) );
						result.set( "rootRequest", rq );
					}
				}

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

				result.set( "viewport", ViewportJson( st, s.SessionLabel() ) );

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

			//////////////////////////////////////////////////////////////
			// Doc 94 Q5: view {action, ...} and select {category?, name?}
			//////////////////////////////////////////////////////////////

			bool BadParams( int& errorCode, std::string& errorMessage, const std::string& why )
			{
				errorCode = -32602;
				errorMessage = "Invalid params: " + why;
				return false;
			}

			//! "x y z": exactly three finite numbers (render{camera}'s rule).
			bool ParseVec3Text( const JsonValue& v, double out[3] )
			{
				if( !v.isString() ) return false;
				const std::string t = v.asString();
				std::size_t i = 0, k = 0;
				while( true ) {
					while( i < t.size() && std::isspace( static_cast<unsigned char>( t[i] ) ) ) ++i;
					if( i >= t.size() ) break;
					std::size_t j = i;
					while( j < t.size() && !std::isspace( static_cast<unsigned char>( t[j] ) ) ) ++j;
					const std::string tok = t.substr( i, j - i );
					if( k >= 3 || tok.find_first_of( "nNiI" ) != std::string::npos ) return false;
					char* end = nullptr;
					errno = 0;
					const double d = std::strtod( tok.c_str(), &end );
					if( end != tok.c_str() + tok.size() || errno == ERANGE || !std::isfinite( d ) ) return false;
					out[k++] = d;
					i = j;
				}
				return k == 3;
			}

			//! The actions, and the arguments each takes besides `action`.
			struct ViewAction { const char* name; const char* args; };
			const ViewAction kViewActions[] = {
				{ "free_fly",      "pane camera" },
				{ "scene_camera",  "pane name" },
				{ "named_restore", "pane name" },
				{ "home",          "pane" },
				{ "set_home",      "pane" },
				{ "axis",          "pane axis" },
				{ "mode",          "pane mode xray" },
				{ "named_capture", "pane name" },
				{ "named_update",  "pane name" },
				{ "named_delete",  "name" },
				{ "named_promote", "name cameraName" },
			};

			bool TakesArg( const char* args, const std::string& key )
			{
				const std::string list = std::string( " " ) + args + " ";
				return list.find( " " + key + " " ) != std::string::npos;
			}

			//! The checks every view / select call shares: a window, Full control, a harness session.  "" = fine.
			std::string WhyNoWindowView( AgentSession& s, const std::string& verb )
			{
				if( !s.SimulationController() ) return verb + " needs a RISE window (GUI Full control): headless has no viewport";
				if( !s.OutputPathContainmentArmed() || !s.IsHarnessLabelled() )
					return verb + " is a harness verb (GUI Full control); the window's own controls are the user's";
				if( s.Authority() != AgentAuthority::Owner ) return verb + " needs Full control";
				if( !s.GetWindowViewHost() ) return verb + " is not available: this session has no route to the window";
				return std::string();
			}

			bool Unsupported( JsonValue& result, const std::string& message )
			{
				result = JsonValue::MakeObject();
				result.set( "ok", Bool( false ) );
				result.set( "retriable", Bool( false ) );
				result.set( "reason", Str( "unsupported" ) );
				result.set( "message", Str( message ) );
				return true;
			}

			//! The window's answer, and what it shows now.
			void ViewAnswer( AgentSession& s, const WindowViewCall& call, bool paned, JsonValue& result )
			{
				const SEC::HarnessViewResult& r = call.result;
				result = JsonValue::MakeObject();
				result.set( "ok", Bool( r.ok ) );
				if( !r.ok ) {
					result.set( "retriable", Bool( r.retriable ) );
					result.set( "reason", Str( r.reason ) );
					result.set( "message", Str( Clean( r.message, 1000 ) ) );
					return;
				}
				if( !r.summary.empty() ) result.set( "changed", Str( Clean( r.summary, 256 ) ) );
				SEC* controller = s.SimulationController();
				if( !r.camera.empty() ) {
					result.set( "camera", Str( Clean( r.camera, 256 ) ) );
					result.set( "headVersion", HeadJson( r.head ) );
				}
				// What read_viewport and app_state would say now: the pane's camera, and the viewport block.
				if( paned ) result.set( "viewportCamera", AgentRpcPaneCameraJson( s, r.pane ) );
				SEC::HarnessAppStateRead st;
				controller->ReadHarnessAppState( st, kSceneWaitMs );
				result.set( "viewport", ViewportJson( st, s.SessionLabel() ) );
				if( !r.camera.empty() && st.sceneRead ) result.set( "undo", StepJson( st.undoDepth > 0, st.undoLabel ) );
				if( !st.sceneRead ) {
					JsonValue u = JsonValue::MakeArray();
					u.push_back( Str( "viewport panes, mode and x-ray: " + st.sceneReason ) );
					result.set( "unavailable", u );
				}
			}

			bool View( const JsonValue& params, AgentSession& s, JsonValue& result, int& errorCode, std::string& errorMessage )
			{
				const std::string why = WhyNoWindowView( s, "view" );
				if( !why.empty() ) return Unsupported( result, why );
				const JsonValue* av = params.find( "action" );
				if( !av || !av->isString() ) return BadParams( errorCode, errorMessage, "'action' is required (free_fly, scene_camera, "
					"named_restore, home, set_home, axis, mode, named_capture, named_update, named_delete, named_promote)" );
				const std::string action = av->asString();
				const ViewAction* va = nullptr;
				for( const ViewAction& x : kViewActions ) if( action == x.name ) va = &x;
				if( !va ) return BadParams( errorCode, errorMessage, "unknown action '" + action + "' (free_fly, scene_camera, "
					"named_restore, home, set_home, axis, mode, named_capture, named_update, named_delete, named_promote)" );
				// Strict: an argument the action does not take is refused, naming the ones it does.
				if( params.isObject() )
					for( const auto& member : params.members() ) {
						const std::string& key = member.first;
						if( key == "action" || key == "_meta" ) continue;
						if( !TakesArg( va->args, key ) )
							return BadParams( errorCode, errorMessage, "'" + key + "' does not belong to view{action:\"" + action +
								"\"}, which takes: " + va->args + ". Nothing was changed." );
					}

				WindowViewCall call;
				SEC::HarnessViewRequest& q = call.request;
				q.action = action;
				call.label = s.SessionLabel();
				if( const JsonValue* pv = params.find( "pane" ) ) {
					const double d = pv->isNumber() ? pv->asNumber() : -1;
					if( !( d >= 0 && d < SEC::kViewportPaneCount ) || d != std::floor( d ) )
						return BadParams( errorCode, errorMessage, "'pane' must be an integer from 0 to 3 (app_state's viewport.panes)" );
					q.pane = static_cast<int>( d );
				}
				if( const JsonValue* nv = params.find( "name" ) ) {
					if( !nv->isString() || nv->asString().empty() || nv->asString().size() > 128 ||
					    Clean( nv->asString(), 128 ) != nv->asString() )
						return BadParams( errorCode, errorMessage, "'name' must be a non-empty string of at most 128 bytes, without "
							"control or bidi characters" );
					q.name = nv->asString();
				}
				const bool needsName = action == "named_restore" || action == "named_capture" || action == "named_update" ||
				                       action == "named_delete" || action == "named_promote";
				if( needsName && q.name.empty() ) return BadParams( errorCode, errorMessage, "view{action:\"" + action + "\"} needs 'name'" );
				if( const JsonValue* cv = params.find( "cameraName" ) ) {
					if( !cv->isString() || cv->asString().empty() || cv->asString().size() > 128 || Clean( cv->asString(), 128 ) != cv->asString() )
						return BadParams( errorCode, errorMessage, "'cameraName' must be a non-empty string of at most 128 bytes" );
					q.camera = cv->asString();
				}
				if( const JsonValue* cam = params.find( "camera" ) ) {
					if( !cam->isObject() ) return BadParams( errorCode, errorMessage, "'camera' must be an object {location?,lookat?,up?,fov?}" );
					for( const auto& member : cam->members() ) {
						const std::string& key = member.first;
						if( key != "location" && key != "lookat" && key != "up" && key != "fov" )
							return BadParams( errorCode, errorMessage, "unknown argument 'camera." + key + "' (location, lookat, up, fov)" );
					}
					if( const JsonValue* v = cam->find( "location" ) ) {
						if( !ParseVec3Text( *v, q.location ) ) return BadParams( errorCode, errorMessage, "'camera.location' must be a string of 3 numbers \"x y z\"" );
						q.hasLocation = true;
					}
					if( const JsonValue* v = cam->find( "lookat" ) ) {
						if( !ParseVec3Text( *v, q.lookat ) ) return BadParams( errorCode, errorMessage, "'camera.lookat' must be a string of 3 numbers \"x y z\"" );
						q.hasLookAt = true;
					}
					if( const JsonValue* v = cam->find( "up" ) ) {
						if( !ParseVec3Text( *v, q.up ) ) return BadParams( errorCode, errorMessage, "'camera.up' must be a string of 3 numbers \"x y z\"" );
						q.hasUp = true;
					}
					if( const JsonValue* v = cam->find( "fov" ) ) {
						const double d = v->isNumber() ? v->asNumber() : -1;
						if( !( d > 0 && d < 180 ) ) return BadParams( errorCode, errorMessage, "'camera.fov' must be a number of degrees inside (0, 180)" );
						q.hasFov = true;
						q.fovDegrees = d;
					}
				}
				if( const JsonValue* xv = params.find( "axis" ) ) {
					static const char* const kAxes[] = { "+x", "-x", "+y", "-y", "+z", "-z" };
					int found = -1;
					if( xv->isString() ) for( int i = 0; i < 6; ++i ) if( xv->asString() == kAxes[i] ) found = i;
					if( found < 0 ) return BadParams( errorCode, errorMessage, "'axis' must be one of +x, -x, +y, -y, +z, -z" );
					q.axis = found / 2;
					q.negative = ( found % 2 ) == 1;
				}
				else if( action == "axis" ) return BadParams( errorCode, errorMessage, "view{action:\"axis\"} needs 'axis' (+x, -x, +y, -y, +z, -z)" );
				if( const JsonValue* mv = params.find( "mode" ) ) {
					const Implementation::ViewportRenderModeInfo* info =
						mv->isString() ? Implementation::FindViewportRenderModeByName( mv->asString().c_str() ) : nullptr;
					if( !info || !info->viewportSelectable ) {
						std::string names;
						unsigned int n = 0;
						const Implementation::ViewportRenderModeInfo* all = Implementation::GetViewportRenderModes( n );
						for( unsigned int i = 0; i < n; ++i )
							if( all[i].viewportSelectable ) names += std::string( names.empty() ? "" : ", " ) + all[i].name;
						return BadParams( errorCode, errorMessage, "'mode' must be one of: " + names );
					}
					q.mode = info->name;
				}
				if( const JsonValue* xr = params.find( "xray" ) ) {
					if( !xr->isBool() ) return BadParams( errorCode, errorMessage, "'xray' must be true or false" );
					q.xray = xr->asBool() ? 1 : 0;
				}
				if( action == "mode" && q.mode.empty() && q.xray < 0 )
					return BadParams( errorCode, errorMessage, "view{action:\"mode\"} needs 'mode', 'xray' or both" );

				s.GetWindowViewHost()( call );
				const bool paned = TakesArg( va->args, "pane" ) || action == "named_promote";
				if( action == "named_promote" ) call.result.pane = 0;
				ViewAnswer( s, call, paned, result );
				if( call.result.ok && paned && action != "named_promote" ) result.set( "pane", Num( call.result.pane ) );
				return true;
			}

			bool Select( const JsonValue& params, AgentSession& s, JsonValue& result, int& errorCode, std::string& errorMessage )
			{
				const std::string why = WhyNoWindowView( s, "select" );
				if( !why.empty() ) return Unsupported( result, why );
				// The categories whose pick is a selection.  A rasterizer, film preset, animation or scene variant
				// pick activates it in the scene, which is a scene change, not a view: edit the document instead.
				static const SEC::Category kSelectable[] = { SEC::Category::Camera, SEC::Category::Object, SEC::Category::Light,
					SEC::Category::Material, SEC::Category::Medium, SEC::Category::Painter, SEC::Category::Geometry,
					SEC::Category::Simulation };
				const JsonValue* cv = params.find( "category" );
				const JsonValue* nv = params.find( "name" );
				WindowViewCall call;
				SEC::HarnessViewRequest& q = call.request;
				q.action = "select";
				call.label = s.SessionLabel();
				if( cv || nv ) {
					if( !cv || !nv ) return BadParams( errorCode, errorMessage, "select takes 'category' and 'name' together ({} clears the selection)" );
					bool found = false;
					if( cv->isString() )
						for( SEC::Category c : kSelectable ) if( cv->asString() == CategoryName( c ) ) { q.category = c; found = true; }
					if( !found ) return BadParams( errorCode, errorMessage, "'category' must be one of camera, object, light, material, "
						"medium, painter, geometry, simulation" );
					if( !nv->isString() || nv->asString().empty() || nv->asString().size() > 256 )
						return BadParams( errorCode, errorMessage, "'name' must be a non-empty string" );
					q.name = nv->asString();
				}
				s.GetWindowViewHost()( call );
				const SEC::HarnessViewResult& r = call.result;
				result = JsonValue::MakeObject();
				result.set( "ok", Bool( r.ok ) );
				if( !r.ok ) {
					result.set( "retriable", Bool( r.retriable ) );
					result.set( "reason", Str( r.reason ) );
					result.set( "message", Str( Clean( r.message, 1000 ) ) );
					return true;
				}
				JsonValue sel = JsonValue::MakeObject();
				sel.set( "category", Str( CategoryName( q.category ) ) );
				sel.set( "name", Str( Clean( q.name, 256 ) ) );
				result.set( "selection", sel );
				if( q.category == SEC::Category::Camera ) {
					// A camera pick makes it the active camera: the pane on the scene camera now shows it.
					SEC::HarnessAppStateRead st;
					s.SimulationController()->ReadHarnessAppState( st, kSceneWaitMs );
					const unsigned int primary = st.sceneRead ? st.panes.primary : 0;
					result.set( "viewportCamera", AgentRpcPaneCameraJson( s, primary ) );
					result.set( "viewport", ViewportJson( st, s.SessionLabel() ) );
				}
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

		namespace
		{
			//! Doc 94 Q7: graph{action, target, ...}.  The node-graph canvas's rewire, duplicate and delete,
			//! with its legality, cycle and ownership checks, attributed to the client.  Arguments are checked
			//! first (-32602): each action takes only the ones named for it.
			struct GraphAction { const char* name; const char* args; };
			const GraphAction kGraphActions[] = {
				{ "check",     "target slot source category sourceCategory occurrence" },
				{ "connect",   "target slot source category sourceCategory occurrence baseHeadVersion" },
				{ "duplicate", "target category baseHeadVersion" },
				{ "delete",    "target category cascade baseHeadVersion" },
			};

			bool GraphName( const JsonValue* v, const char* key, std::string& out, int& errorCode, std::string& errorMessage )
			{
				if( !v || !v->isString() || v->asString().empty() || v->asString().size() > 256 || Clean( v->asString(), 256 ) != v->asString() )
					return BadParams( errorCode, errorMessage, std::string( "'" ) + key + "' must be a node's name (a non-empty string)" );
				out = v->asString();
				return true;
			}

			JsonValue GraphList( const std::vector<std::string>& v )
			{
				JsonValue a = JsonValue::MakeArray();
				for( std::size_t i = 0; i < v.size() && i < 32; ++i ) a.push_back( Str( Clean( v[i], 256 ) ) );
				return a;
			}

			bool Graph( const JsonValue& params, AgentSession& s, JsonValue& result, int& errorCode, std::string& errorMessage )
			{
				const JsonValue* av = params.find( "action" );
				if( !av || !av->isString() ) return BadParams( errorCode, errorMessage, "'action' is required (check, connect, duplicate, delete)" );
				const std::string action = av->asString();
				const GraphAction* ga = nullptr;
				for( const GraphAction& x : kGraphActions ) if( action == x.name ) ga = &x;
				if( !ga ) return BadParams( errorCode, errorMessage, "unknown action '" + action + "' (check, connect, duplicate, delete)" );
				if( params.isObject() )
					for( const auto& member : params.members() ) {
						const std::string& key = member.first;
						if( key == "action" || key == "_meta" ) continue;
						if( !TakesArg( ga->args, key ) )
							return BadParams( errorCode, errorMessage, "'" + key + "' does not belong to graph{action:\"" + action +
								"\"}, which takes: " + ga->args + ". Nothing was changed." );
					}
				SEC::HarnessGraphRequest q;
				q.action = action;
				if( !GraphName( params.find( "target" ), "target", q.target, errorCode, errorMessage ) ) return false;
				const bool rewire = action == "check" || action == "connect";
				if( rewire ) {
					const JsonValue* sl = params.find( "slot" );
					if( !sl || !sl->isString() || sl->asString().empty() || sl->asString().size() > 128 || Clean( sl->asString(), 128 ) != sl->asString() )
						return BadParams( errorCode, errorMessage, "graph{action:\"" + action + "\"} needs 'slot': the target's parameter name" );
					q.slot = sl->asString();
					if( !GraphName( params.find( "source" ), "source", q.source, errorCode, errorMessage ) ) return false;
					if( const JsonValue* ov = params.find( "occurrence" ) ) {
						const double d = ov->isNumber() ? ov->asNumber() : -1;
						if( !( d >= 0 && d < 1000 ) || d != std::floor( d ) )
							return BadParams( errorCode, errorMessage, "'occurrence' must be an integer from 0 (a repeatable slot's n-th line)" );
						q.occurrence = static_cast<int>( d );
					}
				}
				static const char* const kCategories = "painter, function, material, geometry, modifier, object, medium, light";
				for( const char* key : { "category", "sourceCategory" } ) {
					const JsonValue* cv = params.find( key );
					if( !cv ) continue;
					bool found = false;
					if( cv->isString() )
						for( const char* c : { "painter", "function", "material", "geometry", "modifier", "object", "medium", "light" } )
							if( cv->asString() == c ) found = true;
					if( !found ) return BadParams( errorCode, errorMessage, std::string( "'" ) + key + "' must be one of " + kCategories );
					( std::string( key ) == "category" ? q.targetCategory : q.sourceCategory ) = cv->asString();
				}
				if( const JsonValue* cv = params.find( "cascade" ) ) {
					if( !cv->isBool() ) return BadParams( errorCode, errorMessage, "'cascade' must be true or false" );
					q.cascade = cv->asBool();
				}
				if( const JsonValue* bv = params.find( "baseHeadVersion" ) ) {
					const JsonValue* u = bv->isObject() ? bv->find( "uuid" ) : nullptr;
					const JsonValue* r = bv->isObject() ? bv->find( "revision" ) : nullptr;
					const auto count = []( const JsonValue* n ) { return n && n->isNumber() && std::isfinite( n->asNumber() ) &&
						n->asNumber() >= 0 && n->asNumber() <= 9007199254740992.0 && n->asNumber() == std::floor( n->asNumber() ); };
					if( !count( u ) || !count( r ) )
						return BadParams( errorCode, errorMessage, "'baseHeadVersion' must be {uuid,revision}: non-negative integers" );
					q.hasBase = true;
					q.base.uuid = static_cast<std::uint64_t>( u->asNumber() );
					q.base.revision = static_cast<std::uint64_t>( r->asNumber() );
				}

				result = JsonValue::MakeObject();
				SEC* controller = s.SimulationController();
				if( !controller ) return Unsupported( result, "graph needs a RISE window (GUI Full control): headless has no node-graph canvas" );
				if( !s.OutputPathContainmentArmed() || !s.IsHarnessLabelled() )
					return Unsupported( result, "graph is a harness verb (GUI Full control); the canvas is the user's" );
				if( s.Authority() != AgentAuthority::Owner ) return Unsupported( result, "graph needs Full control" );

				const bool edits = action != "check";
				if( edits ) {
					if( s.HostCommitsEnded() ) {
						result.set( "ok", Bool( false ) );
						result.set( "retriable", Bool( false ) );
						result.set( "reason", Str( "revoked" ) );
						result.set( "message", Str( "harness access was revoked (or changed) in the RISE window; nothing was changed" ) );
						return true;
					}
					s.CaptureHeadForRevert();   // the head it starts from stays reachable for revert_to_revision
				}
				// The commit-time checks every edit of this session passes: output-path containment and the revoke latch.
				const unsigned long vetoesBefore = CstCommitVetoRefusalCount();
				( void )TakeLastCstCommitVetoMessage();
				SEC::HarnessGraphResult g;
				{
					const ScopedCstCommitVeto outputPaths( s.OutputPathCommitCheck() );
					const ScopedCstCommitVeto host( s.HostCommitCheck() );
					g = controller->HarnessGraphEdit( q, SEC::AgentEditAttribution( String( s.SessionLabel().c_str() ), String( ( "graph " + action ).c_str() ) ) );
				}
				if( !g.ok && CstCommitVetoRefusalCount() != vetoesBefore ) {
					const std::string why = TakeLastCstCommitVetoMessage();
					const bool revoked = s.HostCommitsEnded();
					g.reason = revoked ? "revoked" : "output_path";
					g.retriable = false;
					g.message = revoked ? "harness access was revoked (or changed) in the RISE window; nothing was changed"
						: "the edit would introduce an output location this session may not write" + ( why.empty() ? std::string() : ": " + why ) + "; nothing changed";
				}

				result.set( "ok", Bool( g.ok ) );
				result.set( "action", Str( action ) );
				if( !g.ok ) {
					result.set( "retriable", Bool( g.retriable ) );
					result.set( "reason", Str( g.reason ) );
					result.set( "message", Str( Clean( g.message, 1000 ) ) );
					if( g.changed ) result.set( "changed", Bool( true ) );
					if( g.canInsertScalarAdapter ) result.set( "canInsertScalarAdapter", Bool( true ) );
					if( !g.shared.empty() ) result.set( "shared", GraphList( g.shared ) );
					if( !g.owners.empty() ) result.set( "owners", GraphList( g.owners ) );
					if( !g.referrers.empty() ) result.set( "referrers", GraphList( g.referrers ) );
				}
				else {
					if( !g.targetCategory.empty() ) result.set( "category", Str( g.targetCategory ) );
					if( !g.sourceCategory.empty() ) result.set( "sourceCategory", Str( g.sourceCategory ) );
					if( !g.nowUnreferenced.empty() ) result.set( "nowUnreferenced", GraphList( g.nowUnreferenced ) );
					if( !g.removed.empty() ) result.set( "removed", GraphList( g.removed ) );
					if( !g.newName.empty() ) result.set( "newName", Str( Clean( g.newName, 256 ) ) );
					if( g.changed && g.message.find( "diagnostics" ) != std::string::npos ) result.set( "message", Str( Clean( g.message, 1000 ) ) );
				}
				if( g.head.uuid != 0 ) result.set( "headVersion", HeadJson( g.head ) );
				if( g.ok && g.changed ) {
					SEC::HarnessAppStateRead st;
					controller->ReadHarnessAppState( st, kSceneWaitMs );
					if( st.sceneRead ) result.set( "undo", StepJson( st.undoDepth > 0, st.undoLabel ) );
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
			if( m == "view" ) return View( params, s, result, errorCode, errorMessage );
			if( m == "select" ) return Select( params, s, result, errorCode, errorMessage );
			if( m == "graph" ) return Graph( params, s, result, errorCode, errorMessage );
			errorCode = -32601;
			errorMessage = "Method not found: " + m;
			return false;
		}
	}
}
