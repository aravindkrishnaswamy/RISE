//////////////////////////////////////////////////////////////////////
//
//  RenderJobManager.cpp - doc 92 S11: out-of-process production render
//    jobs (see RenderJobManager.h for the containment and lifecycle
//    rules).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "RenderJobManager.h"
#include "ProjectRootJail.h"
#include "Json.h"
#include "InMemoryRasterizerOutput.h"
#include "AgentLoopbackHttpServer.h"   // RandomHex (CSPRNG)

#include "../Cst/Cst.h"
#include "../Parsers/ChunkParserRegistry.h"
#include "../Interfaces/IJobPriv.h"
#include "../Interfaces/IRasterizer.h"
#include "../Interfaces/IScenePriv.h"
#include "../Interfaces/ILogPriv.h"
#include "../Interfaces/IProgressCallback.h"
#include "../Utilities/MediaPathLocator.h"
#include "../Simulation/SimulationProcess.h"
#include "../Simulation/SceneSimulation.h"
#include "../Simulation/BuiltinSolvers.h"
#include "../Job.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace RISE
{
	namespace Agent
	{
		namespace fs = std::filesystem;
		using Clock = std::chrono::steady_clock;

		namespace
		{
			bool Fail_( std::string& error, const std::string& message )
			{
				error = message;
				return false;
			}

			const char* const kWorkerFlag = "--render-job";
			const char* const kJobJson    = "job.json";
			const char* const kStatusJson = "status.json";
			const char* const kSceneFile  = "scene.RISEscene";
			const char* const kPreviewPng = "preview.png";
			const char* const kWorkerLog  = "worker.log";
			const char* const kOwnerLock  = "owner.lock";
			const char* const kOutDir     = "out";
			const char* const kCkptDir    = "ckpt";
			const char* const kOutStem    = "render";
			const char* const kIdPrefix   = "rj-";
			const std::size_t kJsonBudget = 64 * 1024;
			const std::size_t kMaxTerminalJobs = 64;

			//! Per format: the `file_rasterizeroutput.type`, the extension
			//! delivered under rendered/, and whether it is a linear HDR file.
			struct Format_ { const char* name; const char* type; const char* ext; bool hdr; };
			const Format_ kFormats[] = {
				{ "png", "PNG",  ".png", false },
				{ "exr", "EXR",  ".exr", true  },
				{ "hdr", "HDR",  ".hdr", true  },
				{ "tif", "TIFF", ".tif", false } };
			const Format_* FindFormat_( const std::string& f )
			{
				for( const Format_& x : kFormats ) if( f == x.name ) return &x;
				return nullptr;
			}
			//! What the jail accepts at delivery (a TIFF encoder writes .tiff).
			const std::vector<std::string>& DeliverableExtensions_()
			{
				static const std::vector<std::string> v = { ".png", ".exr", ".hdr", ".tif", ".tiff" };
				return v;
			}

			std::string Lower_( std::string s )
			{
				for( char& c : s ) c = static_cast<char>( std::tolower( static_cast<unsigned char>( c ) ) );
				return s;
			}

			//! A path the snapshot can carry as one scene token: no whitespace
			//! and nothing the parser would read as a comment or a brace.
			bool IsSceneTokenSafePath_( const std::string& p )
			{
				if( p.empty() || p[0] != '/' ) return false;
				for( char c : p ) {
					const unsigned char u = static_cast<unsigned char>( c );
					if( !( std::isalnum( u ) || c == '/' || c == '.' || c == '_' || c == '-' || c == '+' || c == '@' ) )
						return false;
				}
				return true;
			}

			bool ReadSmallFile_( const fs::path& p, std::size_t budget, std::string& out )
			{
				out.clear();
#ifndef _WIN32
				const int fd = ::open( p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC );
				if( fd < 0 ) return false;
				struct stat st;
				if( ::fstat( fd, &st ) != 0 || !S_ISREG( st.st_mode ) || static_cast<std::size_t>( st.st_size ) > budget ) {
					::close( fd );
					return false;
				}
				out.resize( static_cast<std::size_t>( st.st_size ) );
				std::size_t got = 0;
				while( got < out.size() ) {
					const ssize_t n = ::read( fd, &out[got], out.size() - got );
					if( n < 0 && errno == EINTR ) continue;
					if( n <= 0 ) break;
					got += static_cast<std::size_t>( n );
				}
				::close( fd );
				out.resize( got );
				return true;
#else
				std::ifstream in( p, std::ios::binary );
				if( !in ) return false;
				out.assign( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
				return out.size() <= budget;
#endif
			}

			//! Write `bytes` to `p` atomically (temporary beside it, then
			//! rename), owner-only.
			bool WriteFileAtomic_( const fs::path& p, const std::string& bytes, std::string& error )
			{
				const fs::path tmp = p.string() + ".tmp";
#ifndef _WIN32
				::unlink( tmp.c_str() );
				const int fd = ::open( tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600 );
				if( fd < 0 ) return Fail_( error, "cannot create " + tmp.string() + ": " + std::strerror( errno ) );
				std::size_t put = 0;
				while( put < bytes.size() ) {
					const ssize_t n = ::write( fd, bytes.data() + put, bytes.size() - put );
					if( n < 0 && errno == EINTR ) continue;
					if( n <= 0 ) { ::close( fd ); ::unlink( tmp.c_str() ); return Fail_( error, "cannot write " + tmp.string() ); }
					put += static_cast<std::size_t>( n );
				}
				::close( fd );
				if( ::rename( tmp.c_str(), p.c_str() ) != 0 ) {
					::unlink( tmp.c_str() );
					return Fail_( error, "cannot rename onto " + p.string() + ": " + std::strerror( errno ) );
				}
				return true;
#else
				std::ofstream out( tmp, std::ios::binary | std::ios::trunc );
				out << bytes;
				out.close();
				std::error_code ec;
				fs::rename( tmp, p, ec );
				if( ec ) return Fail_( error, "cannot rename onto " + p.string() );
				return true;
#endif
			}

			//! The jobs directory must be a real directory owned by this user
			//! with no group/other access (created 0700 when missing; an
			//! existing looser one is refused, never chmod-ed).
			bool EnsureJobsDirectory_( const fs::path& dir, std::string& error )
			{
				if( !dir.is_absolute() ) return Fail_( error, "the render-jobs directory must be absolute: " + dir.string() );
				if( !Simulation::CreatePrivateDirectories( dir, error ) ) return false;
#ifndef _WIN32
				struct stat st;
				if( ::lstat( dir.c_str(), &st ) != 0 ) return Fail_( error, "cannot stat " + dir.string() );
				if( !S_ISDIR( st.st_mode ) ) return Fail_( error, dir.string() + " is not a directory (a symlink is refused)" );
				if( st.st_uid != ::geteuid() ) return Fail_( error, dir.string() + " is not owned by this user" );
				if( ( st.st_mode & 077 ) != 0 )
					return Fail_( error, dir.string() + " is accessible to other users; make it owner-only (chmod 700)" );
#endif
				return true;
			}

			//! The last non-empty line of a log file (a failed worker's reason).
			std::string LastLogLine_( const fs::path& log )
			{
				std::ifstream in( log, std::ios::binary );
				if( !in ) return std::string();
				in.seekg( 0, std::ios::end );
				const std::streamoff size = in.tellg();
				in.seekg( size > 4096 ? size - 4096 : 0 );
				std::string text( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
				std::istringstream lines( text );
				std::string line, last;
				while( std::getline( lines, line ) ) if( !line.empty() ) last = line;
				return last;
			}

			//==============================================================
			// Snapshot rewrite.
			//==============================================================

			struct ChunkInfo_
			{
				ChunkCategory category = ChunkCategory::Painter;
				std::set<std::string> params;                  //!< declared parameter names
				std::map<std::string, std::string> defaults;   //!< their default hints
				std::map<std::string, OutputPathBase> outputs; //!< flagged parameters
			};
			const std::map<std::string, ChunkInfo_>& ChunkTable_()
			{
				static const std::map<std::string, ChunkInfo_> t = []{
					std::map<std::string, ChunkInfo_> out;
					for( const RISE::ChunkParserEntry& e : RISE::CreateAllChunkParsers() ) {
						if( !e.parser ) continue;
						const ChunkDescriptor& d = e.parser->Describe();
						ChunkInfo_& c = out[e.keyword];
						c.category = d.category;
						for( const ParameterDescriptor& p : d.parameters ) {
							c.params.insert( p.name );
							c.defaults[p.name] = p.defaultValueHint;
							if( p.outputPath != OutputPathBase::None ) c.outputs[p.name] = p.outputPath;
						}
					}
					return out;
				}();
				return t;
			}

			//! The (name, value) pairs of a chunk's params, document order.
			std::vector<std::pair<std::string, std::string>> ChunkParams_( const RISE::Cst::NodeRef& c )
			{
				std::vector<std::pair<std::string, std::string>> out;
				for( const RISE::Cst::NodeRef& kid : c->kids ) {
					if( !kid || kid->kind != RISE::Cst::NodeKind::Param ) continue;
					std::string name, value;
					bool first = true;
					for( const RISE::Cst::NodeRef& tk : kid->kids ) {
						if( !tk || tk->kind != RISE::Cst::NodeKind::Token ) continue;
						if( first ) { name = tk->text; first = false; }
						else { if( !value.empty() ) value += ' '; value += tk->text; }
					}
					if( !name.empty() ) out.push_back( std::make_pair( name, value ) );
				}
				return out;
			}

			//! Set EVERY occurrence of `role` on `id` (the derive keeps the last;
			//! all of them must move), adding it when absent.
			RISE::Cst::Document SetAllOccurrences_( const RISE::Cst::Document& doc, RISE::Cst::NodeId id,
			                                        const std::string& role, const std::string& value )
			{
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, id );
				const int n = RISE::Cst::ParamOccurrenceCount( c, role );
				if( n == 0 ) return RISE::Cst::DocSetOrAddParamValue( doc, id, role, 0, value );
				RISE::Cst::Document d = doc;
				for( int i = 0; i < n; ++i ) d = RISE::Cst::DocSetParamValue( d, id, role, i, value );
				return d;
			}

			//==============================================================
			// Cost bounds (S11 review P2-1).
			//==============================================================

			//! Every rasterizer keyword whose per-pixel sample count a job can
			//! read and set.  A rasterizer chunk NOT here (or in kNoCost_)
			//! refuses the job: its cost cannot be bounded.
			struct SppParam_ { const char* keyword; const char* spp; };
			const SppParam_ kSppParams_[] = {
				{ "pixelpel_rasterizer", "samples" },               { "pixelintegratingspectral_rasterizer", "samples" },
				{ "bdpt_pel_rasterizer", "samples" },               { "bdpt_spectral_rasterizer", "samples" },
				{ "vcm_pel_rasterizer", "samples" },                { "vcm_spectral_rasterizer", "samples" },
				{ "pathtracing_pel_rasterizer", "samples" },        { "pathtracing_spectral_rasterizer", "samples" },
				{ "auto_rasterizer", "samples" },                   { "auto_spectral_rasterizer", "samples" },
				{ "hyperspectral_radiometric_rasterizer", "samples_per_pixel" },
				{ "mlt_rasterizer", "mutations_per_pixel" },        { "mlt_spectral_rasterizer", "mutations_per_pixel" } };
			//! Rasterizer-category chunks that render nothing themselves.
			const char* const kNoCost_[] = { "light_rr_threshold" };

			//! The other cost knobs a rasterizer (or photon map) may declare,
			//! each clamped to a ceiling (the descriptor audit of
			//! ChunkParserRegistry.cpp, 2026-12-10).  Sample counts and
			//! training passes also enter the pixel-sample budget below.
			struct CostKnob_ { const char* param; unsigned long long max; };
			const CostKnob_ kCostKnobs_[] = {
				{ "adaptive_max_samples", kRenderJobMaxSamples },
				{ "progressive_samples_per_pass", kRenderJobMaxSamples },
				{ "pathguiding_iterations", 16 },
				{ "pathguiding_spp", 64 },
				{ "pathguiding_warmup_iterations", 16 },
				{ "pathguiding_complete_path_strategy_samples", 16 },
				{ "optimal_mis_training_iterations", 16 },
				{ "lum_samples", 64 },
				{ "spectral_samples", 64 },
				{ "num_wavelengths", 256 },
				{ "sms_max_iterations", 200 },
				{ "sms_photon_count", 10000000ull },
				{ "bootstrap_samples", 10000000ull },
				{ "chains", 65536 } };
			const unsigned long long kMaxPhotons_ = 10000000ull;   //!< photon-map `num`
			const unsigned int kMaxBands_ = 1024;                 //!< hyperspectral wavelengths

			bool ParseCount_( const std::string& s, unsigned long long& out )
			{
				if( s.empty() ) return false;
				const char* p = s.c_str();
				if( *p == '-' ) { out = ~0ull; return true; }   // a negative count is "too many" for a clamp
				char* end = nullptr;
				errno = 0;
				const double d = std::strtod( p, &end );
				if( end == p || errno == ERANGE || !( d >= 0 ) ) { if( errno == ERANGE ) { out = ~0ull; return true; } return false; }
				out = d >= 1.8e19 ? ~0ull : static_cast<unsigned long long>( d );
				return true;
			}

			//! The param's value as parsed (last occurrence), else its default.
			std::string ValueOrDefault_( const RISE::Cst::NodeRef& c, const ChunkInfo_& info, const std::string& param )
			{
				bool present = false;
				const std::string v = RISE::Cst::ParamValueAsParsed( c, param, &present );
				if( present ) return v;
				const auto d = info.defaults.find( param );
				return d == info.defaults.end() ? std::string() : d->second;
			}

			bool IsTrue_( std::string v )
			{
				v = Lower_( v );
				return v == "true" || v == "1" || v == "yes";
			}
		}

		bool RewriteRenderJobSnapshot( const std::string& text, const RenderJobRewrite& rw,
		                               std::string& out, RenderJobRewriteReport& report, std::string& error )
		{
			out.clear();
			report = RenderJobRewriteReport();
			const Format_* format = FindFormat_( rw.format );
			if( !format ) return Fail_( error, "unknown format `" + rw.format + "` (png, exr, hdr or tif)" );
			if( !IsSceneTokenSafePath_( rw.jobDirectory ) || !IsSceneTokenSafePath_( rw.outputBase ) ||
			    !IsSceneTokenSafePath_( rw.checkpointBase ) )
				return Fail_( error, "the render-job directory " + rw.jobDirectory +
				                     " cannot be named in scene text (use a path without spaces or special characters)" );
			if( !PathIsWithin( rw.outputBase, rw.jobDirectory ) || !PathIsWithin( rw.checkpointBase, rw.jobDirectory ) )
				return Fail_( error, "internal: the output bases are not inside the job directory" );

			RISE::Cst::Document doc = RISE::Cst::ParseToCst( text );
			if( !RISE::Cst::IsNativeV7Document( doc ) )
				return Fail_( error, "the scene is not native v7-form; it cannot be rendered as a job" );
			const std::map<std::string, ChunkInfo_>& table = ChunkTable_();

			// Pass 1: parameter edits in place (indices stay stable).
			std::vector<RISE::Cst::NodeId> films, rasterizers, photonMaps;
			const int n0 = RISE::Cst::DocItemCount( doc );
			for( int i = 0; i < n0; ++i ) {
				const RISE::Cst::NodeId id = RISE::Cst::DocNodeIdAt( doc, i );
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, id );
				if( !c || c->kind != RISE::Cst::NodeKind::Chunk ) continue;
				const auto info = table.find( c->role );
				if( info == table.end() ) continue;   // the derive refuses unknown chunks; nothing to rewrite
				if( info->second.category == ChunkCategory::Film ) films.push_back( id );
				if( info->second.category == ChunkCategory::Rasterizer ) rasterizers.push_back( id );
				if( info->second.category == ChunkCategory::PhotonMap ) photonMaps.push_back( id );
				for( const auto& o : info->second.outputs ) {
					const std::string& param = o.first;
					if( c->role == "file_rasterizeroutput" && param == "pattern" ) continue;   // replaced below
					// A simulation's cache is READ (jobs refuse incomplete simulations) and resolved as the
					// original; the exemption is keyed on the chunk being a simulation producer too, so a future
					// writing parameter that happens to be called `cache` refuses the job.
					if( o.second == OutputPathBase::SceneDirectory && param == "cache" &&
					    info->second.category == ChunkCategory::Simulation ) continue;
					if( o.second != OutputPathBase::WorkingDirectory )
						return Fail_( error, "`" + c->role + "." + param + "` names a write location render jobs do not know how "
						                     "to contain; the job is refused" );
					if( RISE::Cst::ParamOccurrenceCount( c, param ) == 0 ) continue;   // absent: no write
					const std::string target = param == "checkpoint_prefix" ? rw.checkpointBase :
						param == "output_prefix" ? rw.outputBase : rw.outputBase + "_" + param;
					doc = SetAllOccurrences_( doc, id, param, target );
					report.rewritten.push_back( c->role + "." + param );
				}
			}

			// Film: an explicit size goes on every film chunk (or a new one).
			unsigned int filmW = 960, filmH = 540;
			for( const RISE::Cst::NodeId id : films ) {
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, id );
				bool present = false;
				const std::string w = RISE::Cst::ParamValueAsParsed( c, "width", &present );
				if( present ) filmW = static_cast<unsigned int>( std::strtoul( w.c_str(), nullptr, 10 ) );
				const std::string h = RISE::Cst::ParamValueAsParsed( c, "height", &present );
				if( present ) filmH = static_cast<unsigned int>( std::strtoul( h.c_str(), nullptr, 10 ) );
			}
			const bool explicitSize = rw.width != 0 || rw.height != 0;
			if( explicitSize ) {
				if( rw.width < kRenderJobMinEdge || rw.height < kRenderJobMinEdge ||
				    rw.width > kRenderJobMaxEdge || rw.height > kRenderJobMaxEdge )
					return Fail_( error, "width and height must both be in [" + std::to_string( kRenderJobMinEdge ) + "," +
					                     std::to_string( kRenderJobMaxEdge ) + "]" );
				for( const RISE::Cst::NodeId id : films ) {
					doc = SetAllOccurrences_( doc, id, "width", std::to_string( rw.width ) );
					doc = SetAllOccurrences_( doc, id, "height", std::to_string( rw.height ) );
				}
				filmW = rw.width;
				filmH = rw.height;
			} else if( filmW < kRenderJobMinEdge || filmH < kRenderJobMinEdge || filmW > kRenderJobMaxEdge || filmH > kRenderJobMaxEdge ) {
				return Fail_( error, "the scene's film is " + std::to_string( filmW ) + "x" + std::to_string( filmH ) +
				                     ", outside [" + std::to_string( kRenderJobMinEdge ) + "," + std::to_string( kRenderJobMaxEdge ) +
				                     "]; pass width and height" );
			}
			report.width = filmW;
			report.height = filmH;

			// Cost (S11 review P2-1): every rasterizer's samples are set or
			// bounded, every other cost knob is clamped, and the total
			// width x height x effective samples must fit the budget.
			if( rw.samples != 0 && rw.samples > kRenderJobMaxSamples )
				return Fail_( error, "samples must be in [1," + std::to_string( kRenderJobMaxSamples ) + "]" );
			const unsigned long long budget = rw.budget ? rw.budget : kRenderJobDefaultPixelSamples;
			if( budget > kRenderJobMaxPixelSamples )
				return Fail_( error, "pixelSampleBudget must be at most " + std::to_string( kRenderJobMaxPixelSamples ) );
			if( rasterizers.empty() )
				return Fail_( error, "the scene has no rasterizer chunk, so the job's cost cannot be bounded" );
			auto clampKnob = [&]( RISE::Cst::NodeId id, const std::string& param, unsigned long long max ) {
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, id );
				if( RISE::Cst::ParamOccurrenceCount( c, param ) == 0 ) return;
				unsigned long long v = 0;
				if( !ParseCount_( RISE::Cst::ParamValueAsParsed( c, param ), v ) || v <= max ) return;
				doc = SetAllOccurrences_( doc, id, param, std::to_string( max ) );
				report.clamped.push_back( c->role + "." + param + "->" + std::to_string( max ) );
			};
			unsigned long long maxEff = 0;
			for( const RISE::Cst::NodeId id : rasterizers ) {
				const std::string keyword = RISE::Cst::DocResolveNodeId( doc, id )->role;
				bool noCost = false;
				for( const char* k : kNoCost_ ) if( keyword == k ) noCost = true;
				if( noCost ) continue;
				const char* sppParam = nullptr;
				for( const SppParam_& s : kSppParams_ ) if( keyword == s.keyword ) sppParam = s.spp;
				if( !sppParam )
					return Fail_( error, "render jobs cannot bound the cost of `" + keyword + "` (its samples per pixel are "
					                     "unknown); use a pathtracing, bdpt or vcm rasterizer" );
				const ChunkInfo_& info = table.at( keyword );
				for( const CostKnob_& k : kCostKnobs_ ) if( info.params.count( k.param ) ) clampKnob( id, k.param, k.max );
				if( rw.samples != 0 ) {
					doc = SetAllOccurrences_( doc, id, sppParam, std::to_string( rw.samples ) );
					report.samplesApplied = true;
				}
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, id );
				unsigned long long spp = 0;
				if( !ParseCount_( ValueOrDefault_( c, info, sppParam ), spp ) )
					return Fail_( error, "`" + keyword + "." + sppParam + "` is not a number, so the job's cost cannot be bounded" );
				if( spp > kRenderJobMaxSamples )
					return Fail_( error, "the scene's `" + keyword + "` renders " + std::to_string( spp ) + " samples per pixel, over "
					                     "the job maximum of " + std::to_string( kRenderJobMaxSamples ) + "; pass `samples`" );
				unsigned long long eff = spp;
				unsigned long long v = 0;
				if( info.params.count( "adaptive_max_samples" ) && ParseCount_( ValueOrDefault_( c, info, "adaptive_max_samples" ), v ) )
					eff = std::max( eff, v );
				if( info.params.count( "pathguiding" ) && IsTrue_( ValueOrDefault_( c, info, "pathguiding" ) ) ) {
					unsigned long long it = 0, pg = 0;
					if( ParseCount_( ValueOrDefault_( c, info, "pathguiding_iterations" ), it ) &&
					    ParseCount_( ValueOrDefault_( c, info, "pathguiding_spp" ), pg ) ) eff += it * pg;
				}
				if( info.params.count( "spectral_samples" ) && ParseCount_( ValueOrDefault_( c, info, "spectral_samples" ), v ) && v > 1 )
					eff *= v;
				if( keyword == "hyperspectral_radiometric_rasterizer" ) {
					unsigned long long bands = 0;
					const int explicitNodes = RISE::Cst::ParamOccurrenceCount( c, "wavelength_nm" );
					for( int i = 0; i < explicitNodes; ++i ) {
						std::istringstream toks( RISE::Cst::ParamValueAtOccurrence( c, "wavelength_nm", i ) );
						std::string t;
						while( toks >> t ) ++bands;
					}
					if( explicitNodes == 0 ) {
						const double b = std::strtod( ValueOrDefault_( c, info, "lambda_begin" ).c_str(), nullptr );
						const double e = std::strtod( ValueOrDefault_( c, info, "lambda_end" ).c_str(), nullptr );
						const double s = std::strtod( ValueOrDefault_( c, info, "lambda_step" ).c_str(), nullptr );
						if( !( s > 0 ) || !( e >= b ) || ( e - b ) / s > kMaxBands_ )
							return Fail_( error, "the hyperspectral sweep must have a positive step and at most " +
							                     std::to_string( kMaxBands_ ) + " wavelengths" );
						bands = static_cast<unsigned long long>( ( e - b ) / s + 1e-9 ) + 1;
					}
					if( bands > kMaxBands_ )
						return Fail_( error, "the hyperspectral rasterizer sweeps " + std::to_string( bands ) + " wavelengths; the job "
						                     "maximum is " + std::to_string( kMaxBands_ ) );
					report.bands = std::max<unsigned long long>( report.bands, bands );
					eff *= std::max<unsigned long long>( bands, 1 );
				}
				maxEff = std::max( maxEff, eff );
				if( report.samples == 0 || spp > report.samples ) report.samples = static_cast<unsigned int>( spp );
				report.activeRasterizer = keyword;   // the derive keeps the last rasterizer chunk
			}
			for( const RISE::Cst::NodeId id : photonMaps ) {
				if( table.at( RISE::Cst::DocResolveNodeId( doc, id )->role ).params.count( "num" ) ) clampKnob( id, "num", kMaxPhotons_ );
			}
			if( maxEff == 0 )
				return Fail_( error, "the scene has no rasterizer that renders, so the job's cost cannot be bounded" );
			report.effectiveSamples = maxEff;
			// Doc 94 Q6: a region is inside the film and counts its own pixels; the
			// window renders one only with a rasterizer that honours it.
			if( rw.regionW != 0 || rw.regionH != 0 ) {
				if( rw.regionW == 0 || rw.regionH == 0 || rw.regionX >= filmW || rw.regionY >= filmH ||
				    rw.regionW > filmW - rw.regionX || rw.regionH > filmH - rw.regionY )
					return Fail_( error, "region {x:" + std::to_string( rw.regionX ) + ",y:" + std::to_string( rw.regionY ) + ",w:" +
					                     std::to_string( rw.regionW ) + ",h:" + std::to_string( rw.regionH ) + "} is not inside the " +
					                     std::to_string( filmW ) + "x" + std::to_string( filmH ) + " film (pixels; w and h at least 1)" );
				if( report.activeRasterizer == "mlt_rasterizer" || report.activeRasterizer == "mlt_spectral_rasterizer" )
					return Fail_( error, "`" + report.activeRasterizer + "` does not honour a render region (the window offers no "
					                     "region render for it either); render the whole frame" );
			}
			const unsigned long long pixels = rw.regionW ? static_cast<unsigned long long>( rw.regionW ) * rw.regionH :
				static_cast<unsigned long long>( filmW ) * filmH;
			report.framePixelSamples = pixels * maxEff;
			if( report.framePixelSamples / maxEff != pixels ) report.framePixelSamples = ~0ull;
			const unsigned long long frames = std::max<unsigned long long>( rw.frames, 1 );
			report.pixelSamples = report.framePixelSamples * frames;
			if( report.pixelSamples / frames != report.framePixelSamples ) report.pixelSamples = ~0ull;
			if( report.pixelSamples > budget )
				return Fail_( error, ( rw.regionW ? "the " + std::to_string( rw.regionW ) + "x" + std::to_string( rw.regionH ) + " region" :
				                                    std::to_string( filmW ) + "x" + std::to_string( filmH ) ) +
				                     " at " + std::to_string( maxEff ) + " effective samples per pixel" +
				                     ( frames > 1 ? " for " + std::to_string( frames ) + " frames" : std::string() ) + " is " +
				                     std::to_string( report.pixelSamples ) +
				                     " pixel-samples, over the job's budget of " + std::to_string( budget ) +
				                     " (pixelSampleBudget, default " + std::to_string( kRenderJobDefaultPixelSamples ) + ", max " +
				                     std::to_string( kRenderJobMaxPixelSamples ) + "); lower samples or the size" +
				                     ( frames > 1 ? ", or render fewer frames" : "" ) );
			// Disk: the hyperspectral bands are one float image each; the file
			// output at most two float RGBA images (plain + denoised), per frame.
			report.estimatedBytes = static_cast<unsigned long long>( filmW ) * filmH *
				( report.bands ? report.bands * 4ull : 2ull * 16ull ) * frames;

			// Pass 2: rebuild the text -- every file_rasterizeroutput replaced
			// by exactly one, a film chunk inserted when the scene has none.
			std::vector<std::pair<std::string, std::string>> carried;
			bool haveSource = false, sourceMatches = false;
			std::vector<std::string> items;
			int firstOutputItem = -1, firstCameraItem = -1;
			const int n = RISE::Cst::DocItemCount( doc );
			for( int i = 0; i < n; ++i ) {
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( doc, RISE::Cst::DocNodeIdAt( doc, i ) );
				if( c && c->kind == RISE::Cst::NodeKind::Chunk && c->role == "file_rasterizeroutput" ) {
					// Carry the authored look from the first output (one of the
					// requested type, if any): exposure and tone curve always,
					// the format-specific knobs only from a same-type output.
					const auto params = ChunkParams_( c );
					std::string type;
					for( const auto& p : params ) if( p.first == "type" ) type = p.second;
					const bool matches = type == format->type;
					if( !haveSource || ( matches && !sourceMatches ) ) {
						carried.clear();
						for( const auto& p : params ) {
							if( p.first == "pattern" || p.first == "multiple" || p.first == "type" ) continue;
							if( !matches && p.first != "exposure" && p.first != "display_transform" ) continue;
							carried.push_back( p );
						}
						haveSource = true;
						sourceMatches = matches;
					}
					if( firstOutputItem < 0 ) firstOutputItem = static_cast<int>( items.size() );
					items.push_back( std::string() );   // dropped
					continue;
				}
				if( c && c->kind == RISE::Cst::NodeKind::Chunk && firstCameraItem < 0 ) {
					const auto info = table.find( c->role );
					if( info != table.end() && info->second.category == ChunkCategory::Camera )
						firstCameraItem = static_cast<int>( items.size() );
				}
				items.push_back( c ? RISE::Cst::SerializeNode( c ) : std::string() );
			}
			std::string chunk = "\nfile_rasterizeroutput\n{\n\tpattern " + rw.outputBase + "\n\ttype " + format->type +
				( rw.multiple ? "\n\tmultiple TRUE\n" : "\n\tmultiple FALSE\n" );
			for( const auto& p : carried ) {
				if( format->hdr && p.first == "color_space" ) continue;
				chunk += "\t" + p.first + " " + p.second + "\n";
			}
			// The file default is sRGB even for EXR (feedback: measurement
			// scenes must set it), so a linear format says so explicitly.
			if( format->hdr ) chunk += "\tcolor_space Rec709RGB_Linear\n";
			chunk += "}\n";
			const std::string film = films.empty() && explicitSize ?
				"\nfilm\n{\n\twidth " + std::to_string( filmW ) + "\n\theight " + std::to_string( filmH ) + "\n}\n" : std::string();
			for( int i = 0; i < static_cast<int>( items.size() ); ++i ) {
				if( i == firstCameraItem && !film.empty() ) out += film;
				if( i == firstOutputItem ) out += chunk;
				out += items[i];
			}
			if( firstCameraItem < 0 && !film.empty() ) out += film;
			if( firstOutputItem < 0 ) out += chunk;
			report.rewritten.push_back( "file_rasterizeroutput.pattern" );

			// The fail-closed re-check, on the text the worker will parse:
			// exactly one file output, and every flagged value but a `cache`
			// lands inside the job directory.
			const RISE::Cst::Document check = RISE::Cst::ParseToCst( out );
			if( !RISE::Cst::IsNativeV7Document( check ) )
				return Fail_( error, "internal: the rewritten snapshot is not native v7-form" );
			int outputs = 0;
			const int nc = RISE::Cst::DocItemCount( check );
			for( int i = 0; i < nc; ++i ) {
				const RISE::Cst::NodeRef c = RISE::Cst::DocResolveNodeId( check, RISE::Cst::DocNodeIdAt( check, i ) );
				if( c && c->kind == RISE::Cst::NodeKind::Chunk && c->role == "file_rasterizeroutput" ) ++outputs;
			}
			if( outputs != 1 ) return Fail_( error, "internal: the rewritten snapshot has " + std::to_string( outputs ) + " file outputs" );
			for( const OutputPathValue& v : CollectOutputPathValues( check ) ) {
				if( v.base == OutputPathBase::SceneDirectory && v.param == "cache" ) continue;
				if( !IsSceneTokenSafePath_( v.value ) || v.value.find( "/../" ) != std::string::npos ||
				    !PathIsWithin( v.value, rw.jobDirectory ) )
					return Fail_( error, "internal: `" + v.keyword + "." + v.param + "` still names " + v.value +
					                     ", outside the job directory; the job is refused" );
			}
			return true;
		}

		fs::path DefaultRenderJobsDirectory()
		{
			if( const char* env = std::getenv( "RISE_RENDER_JOBS_DIR" ) )
				if( *env == '/' ) return fs::path( env );
			// The bake state directory's parent is RISE's per-user cache folder.
			return Simulation::DefaultBakeStateDirectory().parent_path() / "render-jobs";
		}

		//==================================================================
		// The worker (`rise --render-job <job.json>`).
		//==================================================================

		namespace
		{
			class WorkerStatus_
			{
			public:
				explicit WorkerStatus_( const fs::path& file ) : mFile( file ), mStart( Clock::now() ) {}
				void Write( const std::string& state, double progress, const std::string& error = std::string(),
				            const double* mean = nullptr )
				{
					JsonValue o = JsonValue::MakeObject();
					if( mean ) {
						JsonValue m = JsonValue::MakeArray();
						for( int i = 0; i < 3; ++i ) m.push_back( JsonValue::MakeNumber( mean[i] ) );
						o.set( "meanLinear", m );
					}
					o.set( "state", JsonValue::MakeString( state ) );
					o.set( "progress", JsonValue::MakeNumber( progress ) );
					if( framesTotal ) {   // doc 94 Q6: an animation job
						o.set( "framesDone", JsonValue::MakeNumber( framesDone ) );
						o.set( "framesTotal", JsonValue::MakeNumber( framesTotal ) );
					}
					o.set( "pid", JsonValue::MakeString( std::to_string( Simulation::CurrentProcessId() ) ) );
					o.set( "wallSeconds", JsonValue::MakeNumber(
						std::chrono::duration<double>( Clock::now() - mStart ).count() ) );
					if( !error.empty() ) o.set( "error", JsonValue::MakeString( error ) );
					std::string ignored;
					WriteFileAtomic_( mFile, JsonSerialize( o ), ignored );
				}
				unsigned int framesDone = 0, framesTotal = 0;   //!< doc 94 Q6 (0 total: not an animation)
			private:
				fs::path          mFile;
				Clock::time_point mStart;
			};

			//! Publishes render progress to status.json, at most ~4 times a second.
			class WorkerProgress_ : public IProgressCallback
			{
			public:
				explicit WorkerProgress_( WorkerStatus_& status ) : mStatus( status ), mLast( Clock::now() - std::chrono::seconds( 1 ) ) {}
				bool Progress( const double progress, const double total ) override
				{
					const Clock::time_point now = Clock::now();
					if( now - mLast >= std::chrono::milliseconds( 250 ) ) {
						mLast = now;
						double f = total > 0 ? std::min( 1.0, std::max( 0.0, progress / total ) ) : 0.0;
						// An animation job: the frame's progress within the whole range.
						if( mStatus.framesTotal ) f = std::min( 1.0, ( mStatus.framesDone + f ) / mStatus.framesTotal );
						mStatus.Write( "running", f );
					}
					return true;
				}
				void SetTitle( const char* ) override {}
			private:
				WorkerStatus_&    mStatus;
				Clock::time_point mLast;
			};
		}

		int RunRenderJobWorker( const std::string& jobJsonPath )
		{
			std::string text;
			JsonValue job;
			std::string perr;
			if( !ReadSmallFile_( jobJsonPath, kJsonBudget, text ) || !JsonParse( text, job, perr ) || !job.isObject() ) {
				std::fprintf( stderr, "rise --render-job: cannot read %s\n", jobJsonPath.c_str() );
				return 2;
			}
			const fs::path jobDir = job.get( "jobDir" ).asString();
			WorkerStatus_ status( jobDir / kStatusJson );
			SetGlobalLogFileName( ( jobDir / "RISE_Log.txt" ).string().c_str() );   // never the caller's cwd

			// The owner watchdog: this worker never outlives the manager that
			// started it.  pid AND start stamp, so a recycled pid is "gone".
			const std::uint64_t ownerPid   = std::strtoull( job.get( "ownerPid" ).asString().c_str(), nullptr, 10 );
			const std::uint64_t ownerStamp = std::strtoull( job.get( "ownerStamp" ).asString().c_str(), nullptr, 10 );
			if( ownerPid != 0 ) {
				std::thread( [ownerPid, ownerStamp] {
					for( ;; ) {
						if( !Simulation::ProcessAlive( ownerPid, ownerStamp ) ) {
							std::fprintf( stderr, "rise --render-job: the owning RISE process is gone; stopping\n" );
#ifndef _WIN32
							// Take any helper this worker started with it: it is its
							// process group's leader, and only this process ignores
							// the SIGTERM sent to the group.
							::signal( SIGTERM, SIG_IGN );
							::kill( 0, SIGTERM );
#endif
							std::_Exit( 3 );
						}
						std::this_thread::sleep_for( std::chrono::milliseconds( 250 ) );
					}
				} ).detach();
			}

			const std::string sceneFile = job.get( "sceneFile" ).asString();
			const std::string sceneDir  = job.get( "sceneDirectory" ).asString();
			if( const char* media = std::getenv( "RISE_MEDIA_PATH" ) ) if( *media ) GlobalMediaPathLocator().AddPath( media );
			if( !sceneDir.empty() ) GlobalMediaPathLocator().AddPath( ( sceneDir + "/" ).c_str() );

			status.Write( "running", 0 );
			IJobPriv* pJob = nullptr;
			RISE_CreateJobPriv( &pJob );
			if( !pJob ) { status.Write( "failed", 0, "cannot create a Job" ); return 2; }
			pJob->PinSimulationSceneIdentity( sceneFile.c_str(), sceneDir.c_str() );
			const std::string scene = job.get( "scene" ).asString();
			if( !pJob->LoadAsciiSceneAuto( scene.c_str() ) ) {
				status.Write( "failed", 0, "the scene snapshot did not load (see the job log)" );
				safe_release( pJob );
				return 2;
			}
			// A job only plays simulations back, and only current ones: whoever asked for it may not have
			// been able to check (too large to configure there), and a cache can change in between.
			{
				std::vector<Simulation::SceneSimulationStatus> sims;
				std::string why;
				Job* concrete = dynamic_cast<Job*>( pJob );
				if( concrete ) concrete->SetSimulationEffort( Simulation::SimulationEffort::Keys );
				Simulation::RegisterBuiltinSolvers( why );
				why.clear();
				if( !concrete || !concrete->DescribeSimulations( sims, why ) )
					why = "cannot read the scene's simulations: " + ( why.empty() ? std::string( "unexpected job type" ) : why );
				for( const Simulation::SceneSimulationStatus& s : sims )
					if( why.empty() && ( s.state != Simulation::SceneSimulationState::Complete || s.upstreamOutOfDate ) )
						why = "simulation `" + s.name + "` is " + Simulation::SceneSimulationStateName( s.state ) +
							( s.upstreamOutOfDate ? " (an upstream simulation is out of date)" : "" ) +
							( s.staleReason.empty() ? "" : " (" + s.staleReason + ")" ) + ( s.error.empty() ? "" : ": " + s.error ) +
							"; render jobs only play simulations back -- bake it first (sim_bake) and wait for it";
				if( !why.empty() ) {
					status.Write( "failed", 0, why );
					std::fprintf( stderr, "rise --render-job: %s\n", why.c_str() );
					safe_release( pJob );
					return 2;
				}
			}
			InMemoryRasterizerOutput* sink = new InMemoryRasterizerOutput();
			sink->SetDisplayTransform( 0.0, 2 /*ACES, the LDR file default*/ );
			IRasterizer* rast = pJob->GetRasterizer();
			if( !rast ) {
				status.Write( "failed", 0, "the scene has no rasterizer" );
				safe_release( sink );
				safe_release( pJob );
				return 2;
			}
			// Doc 94 Q6: what to render -- the whole frame, a region, or frames of the animation.
			const JsonValue& region = job.get( "region" );
			const JsonValue& frames = job.get( "frames" );
			std::string refuse;
			unsigned int frameFirst = 0, frameLast = 0, frameStep = 1;
			if( region.isArray() && region.size() == 4 && !rast->HonorsRegion() )
				refuse = "the scene's rasterizer does not honour a render region; render the whole frame";
			if( frames.isObject() ) {
				double ts = 0, te = 1;
				unsigned int count = 0;
				bool df = false, inv = false;
				pJob->GetAnimationOptions( ts, te, count, df, inv );   // what the window's Render Animation renders
				const double first = frames.get( "start" ).asNumber( 0 ), last = frames.get( "end" ).asNumber( -1 );
				frameStep = static_cast<unsigned int>( std::max( 1.0, frames.get( "step" ).asNumber( 1 ) ) );
				frameFirst = static_cast<unsigned int>( std::max( 0.0, first ) );
				frameLast = last < 0 ? ( count ? count - 1 : 0 ) : static_cast<unsigned int>( last );
				if( count == 0 || frameFirst > frameLast || frameLast >= count )
					refuse = "the scene's animation has " + std::to_string( count ) + " frames (0-" + std::to_string( count ? count - 1 : 0 ) +
						"); frames " + std::to_string( frameFirst ) + "-" + ( last < 0 ? std::string( "end" ) : std::to_string( frameLast ) ) +
						" is not inside it";
				else {
					status.framesTotal = ( frameLast - frameFirst ) / frameStep + 1;
					// The budget covers every frame; Start could check it only when the range was given.
					const double perFrame = job.get( "framePixelSamples" ).asNumber( 0 ), budget = job.get( "budget" ).asNumber( 0 );
					if( status.framesTotal > kRenderJobMaxFrames )   // review P2: an open range is counted only here
						refuse = "frames " + std::to_string( frameFirst ) + "-" + std::to_string( frameLast ) + " are " +
							std::to_string( status.framesTotal ) + " frames; a job renders at most " + std::to_string( kRenderJobMaxFrames ) +
							" (pass frames.end, or a larger step)";
					else if( perFrame * status.framesTotal > budget )
						refuse = std::to_string( status.framesTotal ) + " frames at " + std::to_string( static_cast<unsigned long long>( perFrame ) ) +
							" pixel-samples each exceed the job's budget of " + std::to_string( static_cast<unsigned long long>( budget ) ) +
							" (pixelSampleBudget); render fewer frames or lower samples";
				}
			}
			if( !refuse.empty() ) {
				status.Write( "failed", 0, refuse );
				std::fprintf( stderr, "rise --render-job: %s\n", refuse.c_str() );
				safe_release( sink );
				safe_release( pJob );
				return 2;
			}
			rast->AddRasterizerOutput( sink );
			WorkerProgress_ progress( status );
			pJob->SetProgress( &progress );
			// Doc 94 Q4: a window's job renders the moment its playhead showed, as the window's own production
			// render does: keyframes posed there (the animator), photon maps regenerated there, and simulated
			// geometry and time-varying media installed there (the prepared path's nominal time).  Doc 94 Q6:
			// a region renders at that moment too (the window's rasterizeRegion...:atSceneTime:); an animation's
			// frames carry their own times and ignore it.
			bool ok = true;
			const JsonValue* sceneTime = job.find( "sceneTime" );
			const bool atTime = sceneTime && sceneTime->isNumber() && std::isfinite( sceneTime->asNumber() );
			if( status.framesTotal ) {
				for( std::uint64_t f = frameFirst; ok && f <= frameLast; f += frameStep ) {
					status.Write( "running", static_cast<double>( status.framesDone ) / status.framesTotal );
					ok = pJob->RasterizeAnimationUsingOptions( static_cast<unsigned int>( f ) );
					if( ok ) ++status.framesDone;
				}
				status.Write( "running", ok ? 1.0 : static_cast<double>( status.framesDone ) / status.framesTotal );
			} else if( region.isArray() && region.size() == 4 ) {
				if( atTime )
					if( const IScene* scene = pJob->GetScene() ) {
						scene->SetSceneTimeForPreview( sceneTime->asNumber() );
						scene->SetSceneTime( sceneTime->asNumber() );
					}
				ok = pJob->RasterizeRegion( static_cast<unsigned int>( region.at( 0 ).asNumber() ), static_cast<unsigned int>( region.at( 1 ).asNumber() ),
					static_cast<unsigned int>( region.at( 2 ).asNumber() ), static_cast<unsigned int>( region.at( 3 ).asNumber() ) );
			} else if( atTime ) {
				const double t = sceneTime->asNumber();
				if( const IScene* scene = pJob->GetScene() ) {
					scene->SetSceneTimeForPreview( t );
					scene->SetSceneTime( t );
				}
				ok = pJob->RasterizeAtSceneTime( t );
			}
			else ok = pJob->Rasterize();
			pJob->SetProgress( nullptr );
			if( !ok ) {
				status.Write( "failed", status.framesTotal ? static_cast<double>( status.framesDone ) / status.framesTotal : 0,
					status.framesTotal ? "frame " + std::to_string( frameFirst + status.framesDone * frameStep ) +
						" failed to render (see the job log)" : std::string( "the render failed (see the job log)" ) );
				safe_release( sink );
				safe_release( pJob );
				return 2;
			}
			// The preview: <= kRenderJobPreviewEdge on the long edge, stepped
			// down until it fits the byte budget.
			if( sink->HasImage() ) {
				unsigned int edge = kRenderJobPreviewEdge;
				std::vector<unsigned char> png;
				unsigned int w = 0, h = 0;
				for( ;; ) {
					png = sink->ToPngDownscaled( edge, w, h );
					if( png.size() <= kRenderJobPreviewMaxBytes || edge <= 64 ) break;
					edge = edge * 3 / 4;
				}
				std::string ignored;
				if( !png.empty() && png.size() <= kRenderJobPreviewMaxBytes )
					WriteFileAtomic_( jobDir / kPreviewPng, std::string( png.begin(), png.end() ), ignored );
			}
			double mean[3] = { 0, 0, 0 };
			sink->MeanChannels( mean[0], mean[1], mean[2] );
			status.Write( "finished", 1, std::string(), sink->HasImage() ? mean : nullptr );
			safe_release( sink );
			safe_release( pJob );
			return 0;
		}

		//==================================================================
		// The manager.
		//==================================================================

		const char* RenderJobStateName( RenderJobState state )
		{
			switch( state ) {
				case RenderJobState::Queued:     return "queued";
				case RenderJobState::Running:    return "running";
				case RenderJobState::Cancelling: return "cancelling";
				case RenderJobState::Delivering: return "delivering";
				case RenderJobState::Finished:   return "finished";
				case RenderJobState::Failed:     return "failed";
				case RenderJobState::Cancelled:  return "cancelled";
				case RenderJobState::TimedOut:   return "timed_out";
			}
			return "failed";
		}

		bool RenderJobTerminal( RenderJobState state )
		{
			return state == RenderJobState::Finished || state == RenderJobState::Failed ||
			       state == RenderJobState::Cancelled || state == RenderJobState::TimedOut;
		}

		namespace
		{
			//! Signal the worker's whole PROCESS GROUP (it is a session leader,
			//! so its pgid is its pid): helpers it started go too.  Verified by
			//! pid AND start stamp while the leader lives.
			bool SignalGroup_( std::uint64_t pid, std::uint64_t stamp, int sig )
			{
#ifndef _WIN32
				if( pid == 0 || !Simulation::ProcessAlive( pid, stamp ) ) return false;
				return ::kill( -static_cast<pid_t>( pid ), sig ) == 0;
#else
				std::string ignored;
				( void )sig;
				return Simulation::KillProcess( pid, stamp, ignored );
#endif
			}

			//! After the leader is reaped: kill anything left in its group.  A
			//! process-group id is not reused while the group has a member, so
			//! only the worker's own helpers can be reached.
			void SweepGroup_( std::uint64_t pid )
			{
#ifndef _WIN32
				if( pid != 0 ) ::kill( -static_cast<pid_t>( pid ), SIGKILL );
#else
				( void )pid;
#endif
			}

			//! Bytes under `dir` (regular files; links are not followed).
			unsigned long long DirectoryBytes_( const fs::path& dir )
			{
				unsigned long long total = 0;
				std::error_code ec;
				for( fs::recursive_directory_iterator it( dir, fs::directory_options::skip_permission_denied, ec ), end;
				     !ec && it != end; it.increment( ec ) ) {
					std::error_code fec;
					if( it->is_regular_file( fec ) && !it->is_symlink( fec ) ) total += it->file_size( fec );
				}
				return total;
			}

			struct Delivery_
			{
				RenderJobState state = RenderJobState::Failed;
				std::string error;
				std::vector<std::string> outputs, skipped;
			};

			//! Copy the worker's images into <root>/<stem><suffix><ext>: one
			//! openat per component (ProjectRootJail), O_EXCL | O_NOFOLLOW
			//! create, never an overwrite.  Runs WITHOUT the manager's lock.
			Delivery_ DeliverFiles_( const JailRootPin& root, const fs::path& dir, const std::string& stem, const std::string& stemExt )
			{
				Delivery_ r;
#ifndef _WIN32
				std::string error;
				std::unique_ptr<ProjectRootJail> jail = ProjectRootJail::Open( root, error );
				if( !jail ) { r.error = "delivery refused: " + error; return r; }
				if( !jail->MkdirsUnder( fs::path( stem ).parent_path().string(), error ) ) { r.error = "delivery refused: " + error; return r; }
				// What the worker wrote, sorted (the plain file before _denoised).
				std::vector<fs::path> files;
				std::error_code ec;
				for( fs::directory_iterator it( dir / kOutDir, ec ), end; !ec && it != end; it.increment( ec ) )
					files.push_back( it->path() );
				std::sort( files.begin(), files.end() );
				struct Plan_ { fs::path src; std::string rel; };
				std::vector<Plan_> plan;
				for( const fs::path& src : files ) {
					const std::string name = src.filename().string();
					std::string ext = Lower_( src.extension().string() );
					bool deliverable = false;
					for( const std::string& x : DeliverableExtensions_() ) if( ext == x ) deliverable = true;
					if( !deliverable || name.rfind( kOutStem, 0 ) != 0 ) { r.skipped.push_back( name ); continue; }
					if( ext == ".tiff" ) ext = ".tif";
					const std::string suffix = src.stem().string().substr( std::strlen( kOutStem ) );
					Plan_ p;
					p.src = src;
					p.rel = stem + suffix + ( ext == stemExt ? stemExt : ext );
					plan.push_back( p );
				}
				if( plan.empty() ) { r.error = "the worker finished but wrote no image"; return r; }
				// Doc 94 Q6: an animation delivers many files; every target is checked before the
				// first is copied, so a planted or existing one refuses the delivery, not half of it.
				for( const Plan_& p : plan ) {
					JailTarget t;
					if( !jail->OpenForCreate( p.rel, DeliverableExtensions_(), t, error ) ) {
						r.error = "delivery of " + p.rel + " refused: " + error;
						return r;
					}
				}
				for( const Plan_& p : plan ) {
					// Source: a regular, singly linked file in the private job dir.
					const int in = ::open( p.src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC );
					struct stat st;
					if( in < 0 || ::fstat( in, &st ) != 0 || !S_ISREG( st.st_mode ) || st.st_nlink != 1 ) {
						if( in >= 0 ) ::close( in );
						r.error = "delivery refused: the worker output " + p.src.filename().string() + " is not a plain file";
						return r;
					}
					// Target: O_EXCL | O_NOFOLLOW under the jail -- never an
					// overwrite, never through a symlink or into a hard link.
					JailTarget t;
					if( !jail->OpenForCreate( p.rel, DeliverableExtensions_(), t, error ) ) {
						::close( in );
						r.error = "delivery of " + p.rel + " refused: " + error;
						return r;
					}
					const int outFd = ::openat( t.dir.Get(), t.leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644 );
					if( outFd < 0 ) {
						const int why = errno;
						::close( in );
						r.error = "delivery of " + p.rel + " refused: " + std::strerror( why ) + " (never overwritten)";
						return r;
					}
					bool ok = true;
					std::vector<char> buf( 1 << 20 );
					for( ;; ) {
						const ssize_t n = ::read( in, buf.data(), buf.size() );
						if( n < 0 && errno == EINTR ) continue;
						if( n < 0 ) { ok = false; break; }
						if( n == 0 ) break;
						ssize_t put = 0;
						while( put < n ) {
							const ssize_t w = ::write( outFd, buf.data() + put, static_cast<std::size_t>( n - put ) );
							if( w < 0 && errno == EINTR ) continue;
							if( w <= 0 ) { ok = false; break; }
							put += w;
						}
						if( !ok ) break;
					}
					if( ok && ::fsync( outFd ) != 0 ) ok = false;
					::close( outFd );
					::close( in );
					if( !ok ) {
						::unlinkat( t.dir.Get(), t.leaf.c_str(), 0 );
						r.error = "delivery of " + p.rel + " failed while copying";
						return r;
					}
					r.outputs.push_back( p.rel );
				}
				r.state = RenderJobState::Finished;
#else
				( void )root; ( void )dir; ( void )stem; ( void )stemExt;
				r.error = "render jobs are not supported on this platform";
#endif
				return r;
			}
		}

		struct RenderJobManager::Entry
		{
			enum class Stop { None, User, Timeout, Disk };
			RenderJobInfo  info;
			std::string    sceneKey;                 //!< one running job per scene
			JailRootPin    rootPin;                  //!< the root as Start opened it; delivery refuses any other directory
			std::string    outputStem;               //!< root-relative, no extension: rendered/<name>
			std::string    outputExt;                //!< ".png" ...
			fs::path       dir;                      //!< the private job directory ("" once removed)
			std::unique_ptr<Simulation::AdvisoryFileLock> lock;   //!< the owner lock, held for the job's life
			std::uint64_t  startStamp = 0;
			Stop           stop = Stop::None;
			bool           killed = false;
			bool           deliverPending = false;
			Clock::time_point queuedAt, startedAt, interruptAt, lastDiskCheck;
		};

		RenderJobManager& RenderJobManager::Instance()
		{
			static RenderJobManager manager;
			return manager;
		}

		// Startup sweeps the job directories a dead manager left behind.
		RenderJobManager::RenderJobManager() { SweepStaleDirectories(); }
		RenderJobManager::RenderJobManager( const RenderJobManagerSettings& settings ) : settings_( settings ) { SweepStaleDirectories(); }

		RenderJobManager::~RenderJobManager()
		{
			{
				Lock lock( mutex_ );
				quit_ = true;
			}
			wake_.notify_all();
			if( monitor_.joinable() ) monitor_.join();
			// App quit: no worker (or helper of one) outlives its manager.
			Lock lock( mutex_ );
			for( auto& j : jobs_ ) {
				Entry& e = *j.second;
				if( e.info.pid != 0 && ( e.info.state == RenderJobState::Running || e.info.state == RenderJobState::Cancelling ) ) {
					SignalGroup_( e.info.pid, e.startStamp, SIGKILL );
					for( int i = 0; i < 200; ++i ) {
						int code = 0;
						bool notChild = false;
						if( Simulation::ReapChildProcess( e.info.pid, code, notChild ) || notChild ) break;
						std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
					}
					SweepGroup_( e.info.pid );
				}
				Remove_( e );
			}
		}

		RenderJobManagerSettings RenderJobManager::Settings() const
		{
			Lock lock( mutex_ );
			return settings_;
		}

		void RenderJobManager::SetSettings( const RenderJobManagerSettings& settings )
		{
			{
				Lock lock( mutex_ );
				settings_ = settings;
			}
			wake_.notify_all();
		}

		fs::path RenderJobManager::JobsDirectory_() const
		{
			return settings_.jobsDirectory.empty() ? DefaultRenderJobsDirectory() : settings_.jobsDirectory;
		}

		bool RenderJobManager::LocateWorker( fs::path& found, std::vector<fs::path>* searched )
		{
			std::vector<fs::path> candidates;
			if( const char* env = std::getenv( "RISE_RENDER_WORKER" ) ) if( *env ) candidates.push_back( env );
			const fs::path exe = Simulation::CurrentExecutablePath();
			if( !exe.empty() ) {
				const fs::path d = exe.parent_path();
				// bin/rise and a bundle's Contents/MacOS/rise sit beside the
				// running executable; bin/tests/* is one level down.
				candidates.push_back( d / "rise" );
				candidates.push_back( d / ".." / "rise" );
			}
			for( const fs::path& c : candidates ) {
				if( searched ) searched->push_back( c );
				std::error_code ec;
				if( !fs::is_regular_file( c, ec ) ) continue;
#ifndef _WIN32
				if( ::access( c.c_str(), X_OK ) != 0 ) continue;
#endif
				found = fs::weakly_canonical( c, ec );
				if( ec ) found = c;
				return true;
			}
			return false;
		}

		void RenderJobManager::Changed_()
		{
			changed_.notify_all();
		}

		void RenderJobManager::EnsureMonitor_( Lock& )
		{
			if( !monitor_.joinable() ) monitor_ = std::thread( [this] { MonitorLoop_(); } );
		}

		void RenderJobManager::MonitorLoop_()
		{
			Lock lock( mutex_ );
			while( !quit_ ) {
				Tick_( lock );
				DeliverPending_( lock );
				if( quit_ ) break;
				const unsigned int ms = std::max( 20u, settings_.pollMilliseconds );
				wake_.wait_for( lock, std::chrono::milliseconds( ms ) );
			}
		}

		void RenderJobManager::PollNow()
		{
			Lock lock( mutex_ );
			Tick_( lock );
			DeliverPending_( lock );
		}

		unsigned int RenderJobManager::ActiveCount() const
		{
			Lock lock( mutex_ );
			unsigned int n = 0;
			for( const auto& j : jobs_ ) if( !RenderJobTerminal( j.second->info.state ) ) ++n;
			return n;
		}

		bool RenderJobManager::Start( const RenderJobRequest& request, std::string& id, std::string& error )
		{
#ifdef _WIN32
			( void )request; ( void )id;
			return Fail_( error, "render jobs are not supported on this platform" );
#else
			const Format_* format = FindFormat_( request.format.empty() ? std::string( "png" ) : Lower_( request.format ) );
			std::string outputRel = request.output;
			// `output` names the format when `format` is omitted.
			if( !outputRel.empty() && request.format.empty() ) {
				const std::string ext = Lower_( fs::path( outputRel ).extension().string() );
				for( const Format_& f : kFormats ) if( ext == f.ext || ( ext == ".tiff" && std::string( f.name ) == "tif" ) ) format = &f;
			}
			if( !format ) return Fail_( error, "format must be png, exr, hdr or tif" );
			if( request.projectRoot.empty() )
				return Fail_( error, "render jobs need a saved scene: this session has no project root (save the scene first)" );
			if( request.sceneText.empty() ) return Fail_( error, "no scene is loaded" );
			if( ( request.width == 0 ) != ( request.height == 0 ) ) return Fail_( error, "give both width and height, or neither" );
			const unsigned int timeLimit = request.timeLimitSeconds ? request.timeLimitSeconds : kRenderJobDefaultSeconds;
			if( timeLimit > kRenderJobMaxSeconds )
				return Fail_( error, "timeLimitSeconds must be at most " + std::to_string( kRenderJobMaxSeconds ) );
			// Doc 94 Q6: an animation's frames, or a region of one frame (as the window's two renders).
			unsigned long long frameCount = 0;   // 0: one frame, or up to the animation's last (the worker counts)
			if( request.animation ) {
				if( request.region ) return Fail_( error, "give frames or region, not both (a region is of one frame, as in the window)" );
				if( request.frameStart < 0 || request.frameStep < 1 || request.frameEnd < -1 ||
				    ( request.frameEnd >= 0 && request.frameEnd < request.frameStart ) )
					return Fail_( error, "frames: start >= 0, step >= 1, and end (if given) >= start" );
				if( request.frameEnd >= 0 ) {
					frameCount = static_cast<unsigned long long>( request.frameEnd - request.frameStart ) / request.frameStep + 1;
					if( frameCount > kRenderJobMaxFrames )
						return Fail_( error, "frames asks for " + std::to_string( frameCount ) + " frames; a job renders at most " +
						                     std::to_string( kRenderJobMaxFrames ) );
				}
			}

			// The delivery name: rendered/<stem><ext>, never an existing file.
			if( outputRel.rfind( "rendered/", 0 ) != 0 ) outputRel = std::string( kOutputPathRenderedSubdir ) + "/" + outputRel;
			const std::string newId = kIdPrefix + AgentLoopbackHttpServer::RandomHex( 8 );
			std::string stem;
			if( request.output.empty() ) {
				std::string sceneStem = fs::path( request.sceneFile ).stem().string();
				std::string clean;
				for( char c : sceneStem ) clean += ( std::isalnum( static_cast<unsigned char>( c ) ) || c == '-' || c == '_' ) ? c : '_';
				if( clean.empty() ) clean = "scene";
				stem = std::string( kOutputPathRenderedSubdir ) + "/" + clean + "-" + newId;
				if( request.animation ) stem += "/frame";   // a folder per animation job: frame0000.png, ...
			} else {
				const std::string why = ProjectRootJail::ValidateRelativePath( outputRel );
				if( !why.empty() ) return Fail_( error, "output: " + why );
				const fs::path p( outputRel );
				std::string ext = Lower_( p.extension().string() );
				if( ext == ".tiff" ) ext = ".tif";
				if( !ext.empty() && ext != format->ext )
					return Fail_( error, "output `" + request.output + "` does not match format " + format->name );
				stem = ( p.parent_path() / p.stem() ).string();
				if( stem == kOutputPathRenderedSubdir || stem.empty() ) return Fail_( error, "output needs a file name" );
			}

			std::unique_ptr<ProjectRootJail> jail = request.projectRootPin.IsSet()
				? ProjectRootJail::Open( request.projectRootPin, error )
				: ProjectRootJail::Open( request.projectRoot, error );
			if( !jail ) return Fail_( error, "the project root cannot be opened: " + error );
			// Early refusal of an existing target (the O_EXCL copy decides at the end).  An animation's
			// files carry the frame number (FileEncoderObserver: <stem>NNNN, <stem>_denoisedNNNN).
			std::vector<std::string> targets;
			const auto frameName = []( long long f ) { std::string t = std::to_string( f ); return std::string( t.size() < 4 ? 4 - t.size() : 0, '0' ) + t; };
			if( !request.animation ) targets = { stem + format->ext, stem + "_denoised" + format->ext };
			else if( frameCount )
				for( long long f = request.frameStart; f <= request.frameEnd; f += request.frameStep ) {
					targets.push_back( stem + frameName( f ) + format->ext );
					targets.push_back( stem + "_denoised" + frameName( f ) + format->ext );
				}
			for( const std::string& rel : targets ) {
				JailTarget t;
				std::string why;
				if( !jail->OpenForCreate( rel, DeliverableExtensions_(), t, why ) && why.find( "does not exist" ) == std::string::npos &&
				    why.find( "No such file" ) == std::string::npos )
					return Fail_( error, "output " + rel + " is refused: " + why );
			}

			// The admission rules, read under the lock and checked again
			// before the job is queued (the slow work below runs unlocked).
			RenderJobManagerSettings settings;
			bool sweep = false;
			auto admit = [&]( std::string& why ) {
				unsigned int active = 0;
				for( const auto& j : jobs_ ) {
					const Entry& e = *j.second;
					if( RenderJobTerminal( e.info.state ) ) continue;
					++active;
					if( e.info.projectRoot == request.projectRoot && e.outputStem == stem )
						return Fail_( why, "job " + e.info.id + " already delivers to " + stem + format->ext + "; pick another output" );
				}
				if( active >= std::max( 1u, settings_.maxActive ) )
					return Fail_( why, std::to_string( active ) + " render jobs are already queued or running (the cap is " +
					                   std::to_string( settings_.maxActive ) + "); wait for one or cancel it" );
				return true;
			};
			{
				Lock lock( mutex_ );
				settings = settings_;
				sweep = !swept_;
				swept_ = true;
				if( !admit( error ) ) return false;
			}
			if( sweep ) SweepStaleDirectories();

			// The private job directory, the rewrite and the files: unlocked.
			const fs::path jobsDir = settings.jobsDirectory.empty() ? DefaultRenderJobsDirectory() : settings.jobsDirectory;
			if( !EnsureJobsDirectory_( jobsDir, error ) ) return false;
			const fs::path dir = jobsDir / newId;
			if( ::mkdir( dir.c_str(), 0700 ) != 0 ) return Fail_( error, "cannot create " + dir.string() + ": " + std::strerror( errno ) );
			std::unique_ptr<Entry> e( new Entry );
			e->dir = dir;
			auto cleanup = [&]() { e->lock.reset(); std::error_code ec; fs::remove_all( dir, ec ); };
			e->lock.reset( new Simulation::AdvisoryFileLock );
			bool busy = false;
			if( !e->lock->TryLock( dir / kOwnerLock, busy, error ) ) { cleanup(); return false; }
			for( const char* sub : { kOutDir, kCkptDir } ) {
				if( ::mkdir( ( dir / sub ).c_str(), 0700 ) != 0 ) { cleanup(); return Fail_( error, "cannot create the job's " + std::string( sub ) + " directory" ); }
			}

			RenderJobRewrite rw;
			rw.jobDirectory   = dir.string();
			rw.outputBase     = ( dir / kOutDir / kOutStem ).string();
			rw.checkpointBase = ( dir / kCkptDir / kOutStem ).string();
			rw.format  = format->name;
			rw.width   = request.width;
			rw.height  = request.height;
			rw.samples = request.samples;
			rw.budget  = request.budget;
			rw.multiple = request.animation;
			rw.frames   = frameCount;
			if( request.region ) {
				rw.regionX = request.regionX;
				rw.regionY = request.regionY;
				rw.regionW = request.regionW;
				rw.regionH = request.regionH;
				// Zero would read as "no region".
				if( !request.regionW || !request.regionH ) { cleanup(); return Fail_( error, "region: w and h must be at least 1" ); }
			}
			std::string snapshot;
			RenderJobRewriteReport report;
			if( !RewriteRenderJobSnapshot( request.sceneText, rw, snapshot, report, error ) ) { cleanup(); return false; }
			if( report.estimatedBytes > settings.maxJobBytes ) {
				cleanup();
				return Fail_( error, "the job would write about " + std::to_string( report.estimatedBytes >> 20 ) + " MiB, over the "
				                     "job disk cap of " + std::to_string( settings.maxJobBytes >> 20 ) + " MiB" );
			}
			if( !WriteFileAtomic_( dir / kSceneFile, snapshot, error ) ) { cleanup(); return false; }

			JsonValue jj = JsonValue::MakeObject();
			jj.set( "version", JsonValue::MakeNumber( 1 ) );
			jj.set( "id", JsonValue::MakeString( newId ) );
			jj.set( "jobDir", JsonValue::MakeString( dir.string() ) );
			jj.set( "scene", JsonValue::MakeString( ( dir / kSceneFile ).string() ) );
			jj.set( "sceneFile", JsonValue::MakeString( request.sceneFile ) );
			jj.set( "sceneDirectory", JsonValue::MakeString( request.sceneDirectory ) );
			if( !request.animation && request.hasSceneTime && std::isfinite( request.sceneTime ) )   // doc 94 Q4 (not Q6 frames)
				jj.set( "sceneTime", JsonValue::MakeNumber( request.sceneTime ) );
			jj.set( "ownerPid", JsonValue::MakeString( std::to_string( Simulation::CurrentProcessId() ) ) );
			jj.set( "ownerStamp", JsonValue::MakeString( std::to_string(
				Simulation::ProcessStartStamp( Simulation::CurrentProcessId() ) ) ) );
			if( request.animation ) {
				JsonValue fr = JsonValue::MakeObject();
				fr.set( "start", JsonValue::MakeNumber( request.frameStart ) );
				fr.set( "end", JsonValue::MakeNumber( request.frameEnd ) );
				fr.set( "step", JsonValue::MakeNumber( request.frameStep ) );
				jj.set( "frames", fr );
				// The worker checks the whole range against the budget once it knows the frame count.
				jj.set( "framePixelSamples", JsonValue::MakeNumber( static_cast<double>( report.framePixelSamples ) ) );
				jj.set( "budget", JsonValue::MakeNumber( static_cast<double>( request.budget ? request.budget : kRenderJobDefaultPixelSamples ) ) );
			}
			if( request.region ) {   // RasterizeRegion's inclusive rectangle
				JsonValue rg = JsonValue::MakeArray();
				rg.push_back( JsonValue::MakeNumber( request.regionX ) );
				rg.push_back( JsonValue::MakeNumber( request.regionY ) );
				rg.push_back( JsonValue::MakeNumber( request.regionX + request.regionW - 1 ) );
				rg.push_back( JsonValue::MakeNumber( request.regionY + request.regionH - 1 ) );
				jj.set( "region", rg );
			}
			if( !WriteFileAtomic_( dir / kJobJson, JsonSerialize( jj ), error ) ) { cleanup(); return false; }

			e->info.id = newId;
			e->info.state = RenderJobState::Queued;
			e->info.requester = request.requester;
			e->info.sceneFile = request.sceneFile;
			e->info.projectRoot = request.projectRoot;
			e->info.format = format->name;
			e->info.width = report.width;
			e->info.height = report.height;
			e->info.samples = request.samples ? request.samples : report.samples;
			e->info.samplesApplied = report.samplesApplied;
			e->info.pixelSamples = report.pixelSamples;
			e->info.timeLimitSeconds = timeLimit;
			e->info.clamped = report.clamped;
			e->info.snapshotUuid = request.snapshotUuid;
			e->info.snapshotRevision = request.snapshotRevision;
			// Doc 94 Q6: an animation's frames carry their own times; it renders at no one scene time.
			e->info.hasSceneTime = !request.animation && request.hasSceneTime && std::isfinite( request.sceneTime );
			e->info.sceneTime = e->info.hasSceneTime ? request.sceneTime : 0;
			e->info.plannedOutput = request.animation ? stem + "####" + format->ext : stem + format->ext;
			e->info.animation = request.animation;
			e->info.frameStart = request.frameStart;
			e->info.frameEnd = request.frameEnd;
			e->info.frameStep = request.frameStep;
			e->info.framesTotal = static_cast<unsigned int>( frameCount );
			e->info.region = request.region;
			e->info.regionX = request.regionX;
			e->info.regionY = request.regionY;
			e->info.regionW = request.regionW;
			e->info.regionH = request.regionH;
			e->sceneKey = request.sceneFile.empty() ? request.projectRoot : request.sceneFile;
			e->rootPin = jail->Pin();
			e->outputStem = stem;
			e->outputExt = format->ext;
			e->queuedAt = Clock::now();

			Lock lock( mutex_ );
			if( !admit( error ) ) {
				lock.unlock();
				cleanup();
				return false;
			}
			jobs_[nextOrder_++] = std::move( e );
			id = newId;
			// Bounded history: drop the oldest terminal jobs.
			std::size_t terminal = 0;
			for( const auto& j : jobs_ ) if( RenderJobTerminal( j.second->info.state ) ) ++terminal;
			for( auto it = jobs_.begin(); terminal > kMaxTerminalJobs && it != jobs_.end(); ) {
				if( RenderJobTerminal( it->second->info.state ) ) { it = jobs_.erase( it ); --terminal; }
				else ++it;
			}
			EnsureMonitor_( lock );
			Tick_( lock );   // start it now when a slot is free
			wake_.notify_all();
			return true;
#endif
		}

		bool RenderJobManager::StartWorker_( Entry& e, std::string& error )
		{
			std::vector<std::string> argv = settings_.workerCommand;
			if( argv.empty() ) {
				fs::path found;
				std::vector<fs::path> searched;
				if( !LocateWorker( found, &searched ) ) {
					std::string list;
					for( const auto& s : searched ) list += ( list.empty() ? "" : ", " ) + s.string();
					return Fail_( error, "the rise render worker was not found (looked in: " + list + "; set RISE_RENDER_WORKER)" );
				}
				argv.push_back( found.string() );
				argv.push_back( kWorkerFlag );
			}
			argv.push_back( ( e.dir / kJobJson ).string() );
			std::uint64_t pid = 0;
			if( !Simulation::SpawnDetachedProcess( argv, e.dir / kWorkerLog, pid, error ) ) return false;
			e.info.pid = pid;
			e.startStamp = Simulation::ProcessStartStamp( pid );
			e.info.state = RenderJobState::Running;
			e.startedAt = Clock::now();
			e.lastDiskCheck = e.startedAt;
			return true;
		}

		void RenderJobManager::ReadStatus_( Entry& e )
		{
			std::string text;
			JsonValue s;
			std::string perr;
			if( !ReadSmallFile_( e.dir / kStatusJson, kJsonBudget, text ) || !JsonParse( text, s, perr ) || !s.isObject() ) return;
			if( std::strtoull( s.get( "pid" ).asString().c_str(), nullptr, 10 ) != e.info.pid ) return;
			const double p = s.get( "progress" ).asNumber( e.info.progress );
			const unsigned int done = static_cast<unsigned int>( s.get( "framesDone" ).asNumber( e.info.framesDone ) );
			const unsigned int total = static_cast<unsigned int>( s.get( "framesTotal" ).asNumber( e.info.framesTotal ) );
			if( p != e.info.progress || done != e.info.framesDone || total != e.info.framesTotal ) {
				e.info.progress = p;
				e.info.framesDone = done;
				e.info.framesTotal = total;
				Changed_();
			}
		}

		void RenderJobManager::Remove_( Entry& e )
		{
			if( !e.dir.empty() ) {
				std::error_code ec;
				fs::remove_all( e.dir, ec );
				e.dir.clear();
			}
			if( e.lock ) e.lock.reset();
		}

		void RenderJobManager::Finish_( Entry& e, bool haveExit, int exitCode )
		{
			SweepGroup_( e.info.pid );   // any helper the worker left behind
			ReadStatus_( e );            // its last word (doc 94 Q6: frames done)
			e.info.elapsedSeconds = std::chrono::duration<double>( Clock::now() - e.startedAt ).count();
			e.info.etaSeconds = -1;
			if( e.stop != Entry::Stop::None ) {
				if( e.stop == Entry::Stop::Timeout ) {
					e.info.state = RenderJobState::TimedOut;
					e.info.error = "the job ran past its " + std::to_string( e.info.timeLimitSeconds ) + " s wall-clock limit and was stopped";
				} else if( e.stop == Entry::Stop::Disk ) {
					e.info.state = RenderJobState::Failed;
					e.info.error = "the job's directory grew past the " + std::to_string( settings_.maxJobBytes >> 20 ) +
					               " MiB disk cap and the job was stopped";
				} else e.info.state = RenderJobState::Cancelled;
			} else if( haveExit && exitCode == 0 ) {
				std::string png;
				if( ReadSmallFile_( e.dir / kPreviewPng, kRenderJobPreviewMaxBytes, png ) && png.size() > 24 &&
				    png.compare( 1, 3, "PNG" ) == 0 ) {
					const unsigned char* b = reinterpret_cast<const unsigned char*>( png.data() );
					e.info.previewWidth  = ( unsigned( b[16] ) << 24 ) | ( unsigned( b[17] ) << 16 ) | ( unsigned( b[18] ) << 8 ) | b[19];
					e.info.previewHeight = ( unsigned( b[20] ) << 24 ) | ( unsigned( b[21] ) << 16 ) | ( unsigned( b[22] ) << 8 ) | b[23];
					e.info.previewPng = png;
				}
				e.info.progress = 1;
				{
					std::string text;
					JsonValue st;
					std::string perr;
					if( ReadSmallFile_( e.dir / kStatusJson, kJsonBudget, text ) && JsonParse( text, st, perr ) ) {
						const JsonValue& m = st.get( "meanLinear" );
						if( m.isArray() && m.size() == 3 ) {
							for( std::size_t i = 0; i < 3; ++i ) e.info.meanLinear[i] = m.at( i ).asNumber();
							e.info.haveMean = true;
						}
					}
				}
				if( DirectoryBytes_( e.dir ) > settings_.maxJobBytes ) {
					e.info.state = RenderJobState::Failed;
					e.info.error = "the job's output is over the " + std::to_string( settings_.maxJobBytes >> 20 ) + " MiB disk cap";
				} else {
					// The copy runs without the lock (DeliverPending_).
					e.info.state = RenderJobState::Delivering;
					e.deliverPending = true;
					Changed_();
					return;
				}
			} else {
				e.info.state = RenderJobState::Failed;
				std::string text;
				JsonValue s;
				std::string perr;
				if( ReadSmallFile_( e.dir / kStatusJson, kJsonBudget, text ) && JsonParse( text, s, perr ) )
					e.info.error = s.get( "error" ).asString();
				e.info.log = LastLogLine_( e.dir / kWorkerLog );
				if( e.info.error.empty() )
					e.info.error = haveExit ? ( exitCode >= 128 ? "the worker was ended by signal " + std::to_string( exitCode - 128 ) :
						"the worker failed (exit " + std::to_string( exitCode ) + ")" ) : std::string( "the worker ended" );
			}
			Remove_( e );
			Changed_();
		}

		void RenderJobManager::DeliverPending_( Lock& lock )
		{
			for( ;; ) {
				Entry* e = nullptr;
				for( auto& j : jobs_ ) if( j.second->deliverPending ) { e = j.second.get(); break; }
				if( !e ) return;
				e->deliverPending = false;
				// A Delivering entry is not terminal, so nothing erases it while unlocked.
				const JailRootPin root = e->rootPin;
				const std::string stem = e->outputStem, ext = e->outputExt;
				const fs::path dir = e->dir;
				lock.unlock();
				Delivery_ d = DeliverFiles_( root, dir, stem, ext );
				lock.lock();
				e->info.state = d.state;
				e->info.outputs = d.outputs;
				e->info.skipped = d.skipped;
				if( !d.error.empty() ) e->info.error = d.error;
				Remove_( *e );
				Changed_();
			}
		}

		void RenderJobManager::Tick_( Lock& )
		{
			const Clock::time_point now = Clock::now();
			// 1. Live workers.
			for( auto& j : jobs_ ) {
				Entry& e = *j.second;
				if( e.info.state != RenderJobState::Running && e.info.state != RenderJobState::Cancelling ) continue;
				int code = 0;
				bool notChild = false;
				if( Simulation::ReapChildProcess( e.info.pid, code, notChild ) ) { Finish_( e, true, code ); continue; }
				if( notChild && !Simulation::ProcessAlive( e.info.pid, e.startStamp ) ) { Finish_( e, false, 0 ); continue; }
				e.info.elapsedSeconds = std::chrono::duration<double>( now - e.startedAt ).count();
				if( e.info.state == RenderJobState::Cancelling ) {
					if( !e.killed && now - e.interruptAt >= std::chrono::milliseconds( settings_.killGraceMilliseconds ) ) {
						SignalGroup_( e.info.pid, e.startStamp, SIGKILL );
						e.killed = true;
					}
					continue;
				}
				// The wall-clock limit and the disk cap stop the worker.
				if( e.info.elapsedSeconds > e.info.timeLimitSeconds ) {
					CancelLocked_( e );
					e.stop = Entry::Stop::Timeout;
					continue;
				}
				if( now - e.lastDiskCheck >= std::chrono::seconds( 1 ) ) {
					e.lastDiskCheck = now;
					if( DirectoryBytes_( e.dir ) > settings_.maxJobBytes ) {
						CancelLocked_( e );
						e.stop = Entry::Stop::Disk;
						continue;
					}
				}
				ReadStatus_( e );
				const double p = e.info.progress;
				e.info.etaSeconds = p > 0.01 && p < 1 ? e.info.elapsedSeconds * ( 1 - p ) / p : -1;
			}
			// 2. The queue, FIFO, one running job per scene.
			std::set<std::string> busy;
			for( const auto& j : jobs_ )
				if( j.second->info.state == RenderJobState::Running || j.second->info.state == RenderJobState::Cancelling ||
				    j.second->info.state == RenderJobState::Delivering )
					busy.insert( j.second->sceneKey );
			for( auto& j : jobs_ ) {
				Entry& e = *j.second;
				if( e.info.state != RenderJobState::Queued || busy.count( e.sceneKey ) ) continue;
				std::string error;
				if( !StartWorker_( e, error ) ) {
					e.info.state = RenderJobState::Failed;
					e.info.error = error;
					Remove_( e );
				} else busy.insert( e.sceneKey );
				Changed_();
			}
		}

		bool RenderJobManager::CancelLocked_( Entry& e )
		{
			if( RenderJobTerminal( e.info.state ) || e.info.state == RenderJobState::Cancelling ||
			    e.info.state == RenderJobState::Delivering ) return false;
			e.stop = Entry::Stop::User;
			if( e.info.state == RenderJobState::Queued ) {
				e.info.state = RenderJobState::Cancelled;
				Remove_( e );
			} else {
				e.info.state = RenderJobState::Cancelling;
				e.interruptAt = Clock::now();
				SignalGroup_( e.info.pid, e.startStamp, SIGINT );
			}
			Changed_();
			wake_.notify_all();
			return true;
		}

		bool RenderJobManager::Cancel( const std::string& id, std::string& error )
		{
			Lock lock( mutex_ );
			for( auto& j : jobs_ ) {
				if( j.second->info.id != id ) continue;
				if( RenderJobTerminal( j.second->info.state ) )
					return Fail_( error, "job " + id + " already ended (" + RenderJobStateName( j.second->info.state ) + ")" );
				if( !CancelLocked_( *j.second ) )
					return Fail_( error, "job " + id + " is " + RenderJobStateName( j.second->info.state ) + "; it cannot be cancelled now" );
				return true;
			}
			return Fail_( error, "no render job " + id );
		}

		unsigned int RenderJobManager::CancelByRequester( const std::string& requester )
		{
			Lock lock( mutex_ );
			unsigned int n = 0;
			for( auto& j : jobs_ ) if( j.second->info.requester == requester && CancelLocked_( *j.second ) ) ++n;
			return n;
		}

		unsigned int RenderJobManager::CancelByRequesterPrefix( const std::string& prefix )
		{
			Lock lock( mutex_ );
			unsigned int n = 0;
			for( auto& j : jobs_ )
				if( j.second->info.requester.compare( 0, prefix.size(), prefix ) == 0 && CancelLocked_( *j.second ) ) ++n;
			return n;
		}

		unsigned int RenderJobManager::CancelAll()
		{
			return CancelByRequesterPrefix( std::string() );
		}

		bool RenderJobManager::Job( const std::string& id, RenderJobInfo& job ) const
		{
			Lock lock( mutex_ );
			for( const auto& j : jobs_ ) if( j.second->info.id == id ) { job = j.second->info; return true; }
			return false;
		}

		std::vector<RenderJobInfo> RenderJobManager::Jobs( const std::string& requester ) const
		{
			Lock lock( mutex_ );
			std::vector<RenderJobInfo> out;
			for( const auto& j : jobs_ )
				if( requester.empty() || j.second->info.requester == requester ) out.push_back( j.second->info );
			return out;
		}

		bool RenderJobManager::Wait( const std::string& id, unsigned int timeoutMs, RenderJobInfo& job ) const
		{
			Lock lock( mutex_ );
			const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds( timeoutMs );
			for( ;; ) {
				const Entry* found = nullptr;
				for( const auto& j : jobs_ ) if( j.second->info.id == id ) found = j.second.get();
				if( !found ) return false;
				job = found->info;
				if( RenderJobTerminal( found->info.state ) ) return true;
				if( changed_.wait_until( lock, deadline ) == std::cv_status::timeout ) {
					for( const auto& j : jobs_ ) if( j.second->info.id == id ) job = j.second->info;
					return RenderJobTerminal( job.state );
				}
			}
		}

		unsigned int RenderJobManager::SweepStaleDirectories()
		{
			fs::path dir;
			{
				Lock lock( mutex_ );
				dir = JobsDirectory_();
			}
			unsigned int removed = 0;
			std::error_code ec;
			for( fs::directory_iterator it( dir, ec ), end; !ec && it != end; it.increment( ec ) ) {
				const std::string name = it->path().filename().string();
				if( name.rfind( kIdPrefix, 0 ) != 0 || !it->is_directory( ec ) || it->is_symlink( ec ) ) continue;
				// A directory another process is still setting up (it locks
				// before it writes job.json) is left alone for a minute.
				{
					std::error_code tec;
					const auto age = fs::file_time_type::clock::now() - fs::last_write_time( it->path(), tec );
					if( !fs::exists( it->path() / kJobJson, tec ) && age < std::chrono::minutes( 1 ) ) continue;
				}
				// A held owner lock is a live manager's job (ours included: a
				// second open of the same file conflicts with our own flock).
				Simulation::AdvisoryFileLock probe;
				bool busy = false;
				std::string error;
				if( !probe.TryLock( it->path() / kOwnerLock, busy, error ) ) continue;
				// Its worker exits on its own once the owner is gone; leave it
				// until it has.
				std::string text;
				JsonValue s;
				std::string perr;
				if( ReadSmallFile_( it->path() / kStatusJson, kJsonBudget, text ) && JsonParse( text, s, perr ) ) {
					const std::uint64_t pid = std::strtoull( s.get( "pid" ).asString().c_str(), nullptr, 10 );
					if( pid != 0 && s.get( "state" ).asString() == "running" && Simulation::ProcessAlive( pid, 0 ) ) continue;
				}
				probe.Unlock();
				std::error_code rec;
				fs::remove_all( it->path(), rec );
				if( !rec ) ++removed;
			}
			return removed;
		}
	}
}
