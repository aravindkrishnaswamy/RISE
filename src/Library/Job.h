//////////////////////////////////////////////////////////////////////
//
//  Job.h - A job is a central place that describes everything.
//          Within one job object, one can perform a complete
//          rendering.  All parameters pertinent to rasterization are
//			stored in the job.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: September 6, 2002
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef JOB_
#define JOB_

#include <functional>
#include "Interfaces/IJobPriv.h"
#include <cstdint>
#include <atomic>
#include "Interfaces/IScenePriv.h"
#include "Interfaces/IMaterial.h"
#include "Interfaces/IRayIntersectionModifier.h"
#include "Interfaces/IRasterizer.h"
#include "Interfaces/IPainter.h"
#include "Interfaces/IFunction2D.h"
#include "Interfaces/IGeometryManager.h"
#include "Interfaces/IObjectManager.h"
#include "Interfaces/ILightManager.h"
#include "Interfaces/IPainterManager.h"
#include "Interfaces/IScalarPainterManager.h"
#include "Interfaces/IMaterialManager.h"
#include "Interfaces/IShaderManager.h"
#include "Interfaces/IShaderOpManager.h"
#include "Interfaces/IModifierManager.h"
#include "Interfaces/IFunction1DManager.h"
#include "Interfaces/IFunction2DManager.h"
#include "Interfaces/IMedium.h"
#include "Simulation/SceneInputs.h"	// Simulation M4: scene simulations, bindings
#include "SceneEditor/FileIdentity.h"
#include "SceneEditor/TransformSnapshot.h"
#include "Utilities/Reference.h"
#include "Utilities/RString.h"
#include "Utilities/ProgressiveConfig.h"
#include "Utilities/RadianceMapConfig.h"
#include "Utilities/PixelFilterConfig.h"
#include "Utilities/SMSConfig.h"
#include "Utilities/SpectralConfig.h"
#include "Utilities/PathGuidingField.h"
#include "Utilities/AdaptiveSamplingConfig.h"
#include "Utilities/StabilityConfig.h"
#include "Utilities/OidnConfig.h"
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace RISE
{
	class MultichannelHeterogeneousMedium;
	class IAsciiChunkParser;
	class ParseStateBag;
	namespace Implementation
	{
		class FireSequenceManifest;
		class FireSequencePreparationController;
		struct FireSequenceRenderTimeSupport;
		bool BuildIdentityModuleNameMatches(
			const std::string& path,
			const std::vector<std::string>& acceptedNames );
		bool ReadStoredAPKBuildIdentity(
			const std::string& modulePath,
			std::vector<unsigned char>& bytes );
	}

	namespace Implementation { class CallbackRasterizerOutputDispatch; }   // Job.cpp-local; see mCallbackOutputs
	namespace Cst { struct Document; typedef std::int64_t NodeId; }   // P5 (save-as-CST): the retained canonical CST; fwd-decl keeps Cst.h out of Job.h (NodeId == Cst.h's, a legal typedef redeclaration)

	//! Job - This is used to simplify the creation of a job, all things can be
	//! easily accessed by name, no need to keep track of managers and such
	class Job : public virtual IJobPriv, public Implementation::Reference
	{
	protected:
		virtual ~Job( );

		IScenePriv*									pScene;				// A job can have at most one scene
		IGeometryManager*							pGeomManager;		// Set of all geometry in the job
		ICameraManager*								pCameraManager;		// Set of all cameras in the job
		IPainterManager*							pPntManager;		// Set of all painters in the job
		IScalarPainterManager*						pScalarPntManager;	// Set of all scalar painters in the job
		IFunction1DManager*							pFunc1DManager;		// Set of all 1D functions in the job
		IFunction2DManager*							pFunc2DManager;		// Set of all 2D functions in the job
		IMaterialManager*							pMatManager;		// Set of all materials in the job
		IModifierManager*							pModManager;		// Set of all modifiers in the job
		IObjectManager*								pObjectManager;		// Set of all objects in the job
		ILightManager*								pLightManager;		// Set of all the hacky lights in the job
		IShaderManager*								pShaderManager;		// Set of all shaders in the job
		IShaderOpManager*							pShaderOpManager;	// Set of all shaders ops in the job
		// Currently-active rasterizer.  Borrowed pointer into the
		// registry below; the map owns the addref.
		//
		// CONCURRENCY CONTRACT (matches the rest of `Job`'s mutable
		// state, including `pScene`): mutations to `pRasterizer` MUST
		// NOT race with render-thread reads.  Existing callers honor
		// this through the cancel-and-park machinery in
		// `SceneEditController::SetSelection` (Camera/Rasterizer paths)
		// and `OnTimeScrub`, which trip the cancel flag, wait for
		// `mRendering=false`, and only then mutate.  Future direct
		// callers of `IJob::SetActiveRasterizer` bypassing the
		// controller MUST establish the same precondition before the
		// call.  Plain pointer (not atomic) for consistency with the
		// rest of `Job`'s mutable state — `pScene`, `pCameraManager`,
		// etc. follow the same contract.
		IRasterizer*								pRasterizer;

		// L5d — when true, `AddFileRasterizerOutput` becomes a no-op
		// (logs at info level + returns true so parser doesn't fail).
		// GUI hosts (mac SwiftUI / Windows Qt / Android Compose) flip
		// this on at construction so loading a `.RISEscene` with
		// `file_rasterizeroutput` chunks doesn't silently litter the
		// filesystem with auto-generated PNG/EXR/etc.  Each interactive
		// render in the GUI would otherwise overwrite a file the user
		// didn't ask to be created.  CLI keeps the default (false) so
		// command-line behaviour is byte-identical to legacy.
		bool										m_suppressFileRasterizerOutputs = false;
		mutable std::mutex m_preparedRequestMutex;
		mutable std::condition_variable m_preparedRequestCondition;
		std::atomic<unsigned int> m_activePreparedRequests{0u};
		std::atomic<bool> m_destroyingPreparedInputs{false};
		bool BeginPreparedRequest();
		void EndPreparedRequest();
		bool PreparedProgressSafe() const;
		bool PreparedMutationLocked() const
			{ return m_activePreparedRequests.load()!=0u || m_destroyingPreparedInputs.load(); }
		class PreparedRequestGuard
		{
			Job* owner_ = nullptr;
			bool valid_ = false;
		public:
			PreparedRequestGuard(Job& owner,const bool required)
			{
				valid_=!required || owner.BeginPreparedRequest();
				if( required && valid_ ) {
					owner_=&owner;
					owner_->addref();
				}
			}
			~PreparedRequestGuard()
			{
				if( owner_ ) {
					Job* owner=owner_;
					owner_=nullptr;
					owner->EndPreparedRequest();
					owner->release();
				}
			}
			bool IsValid() const { return valid_; }
		};

		// Two transform snapshots captured at scene-load time, owned by
		// Job for its lifetime.  Held by unique_ptr so raw pointers
		// returned by the IJobPriv getters remain stable across the
		// scene's lifetime.  (The legacy SourceSpanIndex /
		// OverrideSpanIndex byte-splice metadata was deleted in Model-B
		// P5 Slice 6d — CST-only loading never populated them.)
		RISE::FileIdentity						mCstLoadFileIdentity;   // P5 Slice 4: CST-load file identity, preserved across ClearAll for the save external-mod guard
		std::unique_ptr<TransformSnapshot>			pBaseTransforms;
		std::unique_ptr<TransformSnapshot>			pLoadedTransforms;

		// P5 (save-as-CST, Slice 1): the retained canonical CST when the scene was loaded via
		// LoadAsciiSceneViaCst (Model-B: Scene = derive(CST)); null when no CST-load has occurred yet.  Slices 3-4
		// (edit/save) patch + serialize this.  unique_ptr<fwd-decl> is safe -- Job::~Job is out-of-line (Job.cpp).
		std::unique_ptr<RISE::Cst::Document>		pCstDocument;
		//! Doc 94 Q3 leftovers: the map a procedural sky (hosek_wilkie_skylight) installed, held so
		//! ClearGlobalRadianceMap -- the environment panel's removal -- gives it back rather than none.
		IRadianceMap*								pProceduralRadianceMap = nullptr;

		// Facet 5 (live co-edit) slice 1a: the optimistic-concurrency identity of the retained CST head.
		// MINTED on every LoadAsciiSceneViaCst that retains a head ({fresh uuid, 1}); RESET to {0,0} by
		// ClearAll (no head); revision BUMPED by BumpCstHeadRevision() at every site that successfully
		// mutates the retained pCstDocument content.  The invariant: `revision` changes IFF the retained
		// Document content changed.  Read via GetCstHeadVersion (IJobPriv) for the baseHeadVersion conflict
		// precondition.  A plain value member -- CstHeadVersion is a trivial POD (full defn via Cst.h,
		// pulled in through Interfaces/IJobPriv.h).
		RISE::Cst::CstHeadVersion					mCstHeadVersion;

		// P5 (Model-B): cached viewport screen-fit params so a D2 full
		// re-derive (variant switch / CST edit) — which re-derives the
		// LIVE film to the Document's AUTHORED dims — can RE-APPLY the
		// interactive viewport's screen-fit afterward, keeping the
		// preview at a screen-appropriate resolution instead of jumping
		// to full-res.  Populated by SetViewportFit (the GUI bridges call
		// it at load + on resize); the headless CLI never calls it, so
		// mHasViewportFit stays false and the D2 tails skip the re-fit
		// (CLI renders at authored full-res).  Live-only: never touches
		// the retained CST Document, so save-correctness is preserved.
		bool										mHasViewportFit = false;
		unsigned int								mViewportFitSurfaceW = 0;
		unsigned int								mViewportFitSurfaceH = 0;
		unsigned int								mViewportFitLongEdge = 0;

		// L6b — canonical FrameStore allocated at the active camera's
		// dims and threaded into every rasterizer factory.  Per
		// docs/FRAMESTORE_DESIGN.md §7.5 the FrameStore SURVIVES
		// rasterizer swaps: when the user changes the active rasterizer,
		// we keep the same FrameStore so observers (file outputs,
		// platform UI viewports) don't have to re-attach.  Reallocated
		// only when the active camera's resolution changes (rare for
		// production; common for the interactive viewport which scrubs
		// preview-scale).  Held by counted reference; the rasterizer's
		// own ctor addrefs (see Rasterizer.cpp), so this Job-side
		// reference is independent — releasing the rasterizer doesn't
		// destroy the FrameStore until Job releases too.  Null until
		// the first `Set*Rasterizer` call resolves an active camera.
		Implementation::FrameStore*					m_jobFrameStore = nullptr;

		// Ensure m_jobFrameStore exists at the requested dims.  If
		// already allocated at matching dims, returns the existing
		// pointer (no reallocation).  If dims differ or the FrameStore
		// hasn't been allocated yet, releases any previous instance
		// and allocates fresh.  Returns nullptr if width or height
		// are zero (caller should pass nullptr to the factory).
		Implementation::FrameStore* EnsureJobFrameStore_locked(
			unsigned int width, unsigned int height );

		// L6b — convenience wrapper: looks up the active camera's dims
		// and calls EnsureJobFrameStore_locked.  Used by every
		// `Set*Rasterizer` impl to thread a non-null FrameStore into
		// the factory.  Returns nullptr if no scene / no active
		// camera (the rasterizer's Phase 1 internal-IRasterImage path
		// keeps working).
		Implementation::FrameStore* ResolveJobFrameStoreForActiveCamera();

		// L6b — Push the canonical FrameStore to every rasterizer in
		// the registry.  Called after scene load completes (and any
		// other moment the active camera's dims may have changed
		// after rasterizer construction), so the rasterizer receives
		// the FrameStore it could not get at construction time
		// (typical scene files declare rasterizer BEFORE camera).
		void PushJobFrameStoreToRasterizers();
		bool PrepareFireRenderFidelityMetadata( bool publishMetadata = true );
		bool PrepareFireRenderFidelityMetadata(
			double animationTimeStart,
			double animationTimeEnd,
			unsigned int animationFrames,
			bool animationFields,
			bool animationInvertFields,
			const unsigned int* animationFrame,
			const Rect* renderRegion,
			ResolvedRasterSequence* resolvedSequence,
			bool publishMetadata = true );
		bool PrepareFireRenderFidelityMetadata(
			IRasterizer* rasterizer,
			const std::string& rasterizerKind,
			Scalar wavelengthMin,
			Scalar wavelengthMax,
			bool useHWSS,
			AutoIntegratorChoice autoIntegrator,
			bool oidnDenoise,
			bool radianceClampEnabled,
			bool pathRegularizationEnabled,
			bool smsEnabled,
			const std::vector<unsigned char>& resolvedConfig,
			const Implementation::FireSequenceRenderTimeSupport* sequenceTimeSupport,
			bool publishMetadata );
		bool RasterizeStillAtTime(const Scalar* selectedTime);
		bool RasterizeExternalStillAtTime(IRasterizer* rasterizer, const char* rasterizerKind,
			const FireExternalRenderConfig& config, const Rect* region, const Scalar* selectedTime);
		bool PrepareExternalFireAtTime( IRasterizer* rasterizer, const char* rasterizerKind,
			const FireExternalRenderConfig& config,
			const Implementation::FireSequenceRenderTimeSupport* support );
		bool ResolveFireRasterizerForPreflight( IRasterizer* rasterizer ) const;
		void ClearFireRasterizerAuthorization( IRasterizer* rasterizer ) const;
		bool AuthorizeFireRasterizer(
			IRasterizer* rasterizer,
			FireRenderPreflightAuthorization authorization ) const;
		bool FireRasterizerLastRenderCompleted( const IRasterizer* rasterizer ) const;

	public:
		//! How a preview (non-predictive) fire medium verifies its cache when it is
		//! added: OnDemand verifies each frame payload as it is loaded; AllFrames
		//! verifies every payload up front (offline audits).  A predictive medium
		//! always runs the predictive preflight; no policy relaxes it.  A job
		//! setting: it survives a scene clear.  The default is OnDemand; the
		//! process environment is never read for it (the former
		//! RISE_FIRE_SEQUENCE_PREFLIGHT=all is SetFireSequencePreflightPolicy(AllFrames)).
		enum class FireSequencePreflightPolicy { OnDemand, AllFrames };
		void SetFireSequencePreflightPolicy( FireSequencePreflightPolicy policy ) { m_fireSequencePreflight = policy; }
		FireSequencePreflightPolicy GetFireSequencePreflightPolicy() const { return m_fireSequencePreflight; }

		//! One step of the monotonic fire render-status aggregation over the
		//! active media (PrepareFireRenderFidelityMetadata calls it per fire
		//! medium).  "preview" is absorbing: once any medium is preview, the
		//! render is preview whatever order the media come in.  A medium may
		//! claim "predictive" only when predictive was requested, it allows
		//! predictive and it reports no reason code; a claim that breaks this,
		//! or any status outside {"preview","predictive"}, sets `invalid` (and
		//! makes the status preview).  `status` starts empty.
		static void AggregateFireRenderStatus(
			const IMedium& medium,
			bool predictiveRequested,
			std::string& status,
			bool& invalid );

	public:
		//! Snapshot of every parameter each `Set*Rasterizer` accepts.
		//! Recorded into `rasterizerRegistry` alongside the instance
		//! so editing a single param can re-instantiate with all the
		//! other params preserved (vs. re-running the parser on the
		//! full chunk text).
		//!
		//! In-class initializers below mirror the canonical universal
		//! defaults from `Utilities/RasterizerDefaults.h`.  Per-type
		//! `Set*Rasterizer` methods overwrite the relevant subset
		//! before the snapshot is stored, so these initializers only
		//! matter for fields the active rasterizer doesn't touch
		//! (e.g. MLT-specific fields on a snapshot captured for BDPT).
		//! The `*Defaults` structs in RasterizerDefaults.h are the
		//! single source of truth — keep these in sync.
		struct RasterizerParams
		{
			// Common subset (most types take these)
			unsigned int        numPixelSamples = 32;       // BaseRasterizerDefaults::numPixelSamples
			unsigned int        maxEyeDepth     = 8;        // BDPT/VCM canonical (MLT overrides to 10)
			unsigned int        maxLightDepth   = 8;        // BDPT/VCM canonical (MLT overrides to 10)
			std::string         shader;
			bool                showLuminaires  = true;     // BaseRasterizerDefaults::showLuminaires
			bool                oidnDenoise     = true;     // BaseRasterizerDefaults::oidnDenoise (MLT overrides to false)
			OidnQuality         oidnQuality     = OidnQuality::Auto;
			OidnDevice          oidnDevice      = OidnDevice::Auto;
			OidnPrefilter       oidnPrefilter   = OidnPrefilter::Fast;

			// PixelBased (legacy) extras
			unsigned int        maxRecursion    = 10;       // PixelPelDefaults::maxRecursion
			unsigned int        numLumSamples   = 1;        // PixelPelDefaults::numLumSamples
			std::string         luminarySampler = "none";   // PixelPelDefaults::luminarySampler
			double              luminarySamplerParam = 1.0; // PixelPelDefaults::luminarySamplerParam
			bool                integrateRGB    = false;    // PixelIntegratingSpectralDefaults::integrateRGB
			double              lightSampleRRThreshold = 0.0;

			// VCM-specific
			double              mergeRadius     = 0.0;      // VCMPelDefaults::mergeRadius
			bool                enableVC        = true;     // VCMPelDefaults::enableVC
			bool                enableVM        = true;     // VCMPelDefaults::enableVM

			// MLT-specific (production values matching MLTDefaults)
			unsigned int        nBootstrap         = 100000;
			unsigned int        nChains            = 512;
			unsigned int        nMutationsPerPixel = 32;
			double              largeStepProb      = 0.3;

			// auto_rasterizer-specific: the author's integrator pin so the
			// snapshot round-trips the dispatcher faithfully (Auto = decide).
			AutoIntegratorChoice autoIntegrator    = AutoIntegratorChoice::Auto;
			// auto_rasterizer-specific: the Tier-2 probe master enable.
			bool                 autoProbeEnabled  = false;

			// Configs (default-constructed = struct in-class initializers)
			RadianceMapConfig      radianceMap;
			PixelFilterConfig      pixelFilter;
			SMSConfig              sms;
			SpectralConfig         spectral;
			PathGuidingConfig      pathGuiding;
			AdaptiveSamplingConfig adaptive;
			StabilityConfig        stability;
			ProgressiveConfig      progressive;
		};

		struct RasterizerEntry
		{
			IRasterizer*     instance;     // Owned by the registry (addref'd).
			RasterizerParams params;       // Snapshot for re-instantiation.
		};

		// Public so an anonymous-namespace helper in Job.cpp
		// (`ComputeRasterizerUnion`) can take the typedef as a
		// parameter without hoisting the helper into Job's class body.
		typedef std::map<std::string, RasterizerEntry> RasterizerRegistry;

	protected:
		// Rasterizer registry — each successful Set*Rasterizer
		// instantiates a new IRasterizer, captures all of its input
		// params into a `RasterizerParams` snapshot, and stores both
		// here keyed by chunk-name.  Replacing an entry under the same
		// key releases the prior instance.  pRasterizer borrows a
		// pointer from this map; the map owns the addref.  Edit-and-
		// rebuild reads the snapshot, modifies one param, and re-calls
		// the matching Set*Rasterizer — preserving all other params.
		RasterizerRegistry							rasterizerRegistry;
		std::string									activeRasterizerName;

		// Replace any existing entry under `name` in the rasterizer
		// registry with `pRaster` + `params`, then make it the active
		// rasterizer.  Takes ownership of an existing addref on
		// `pRaster`; caller should not release after handing the
		// pointer over.  All Set*Rasterizer methods funnel through
		// this helper so the registry + snapshot stay in lockstep
		// with the active pointer.
		bool RegisterAndActivateRasterizer( const std::string& name, IRasterizer* pRaster,
			const RasterizerParams& params );
		bool RasterizeAnimationOwned( double time_start, double time_end,
			unsigned int num_frames, bool do_fields, bool invert_fields );

		// A global progress reporter.  Atomic: the slot is written from more than one thread (a
		// GUI's UI-thread SetProgress/ClearProgressIfCurrent vs the SceneEditController coordinator
		// worker's install/restore in AgentSession::RenderCore_ / RunProductionRenderComposed) and
		// read on whichever thread calls the Rasterize family.  See SetProgress /
		// ClearProgressIfCurrent in Job.cpp for the ordering contract.
		std::atomic<IProgressCallback*>				pGlobalProgress;	// A global progress reporter

		double										lightSampleRRThreshold;	// Light-sample RR threshold (0=disabled)

		typedef std::map<String, IMedium*>		MediumMap;
		MediumMap									mediaMap;				// Named participating media
		std::map<const IMedium*, std::string>		fireAuthoredConfigDigests;
		struct FireAuthoredInputs {
			std::vector<unsigned char> parameters;
			std::array<const IFunction1D*,3> chemSPDs{};
		};
		std::map<const IMedium*,FireAuthoredInputs> fireAuthoredInputs;
		std::map<const IMedium*, std::shared_ptr<Implementation::FireSequenceManifest> >
											fireSequenceManifests;
		std::map<const IMedium*, std::shared_ptr<Implementation::FireSequencePreparationController> >
											fireSequenceControllers;
		std::vector<std::shared_ptr<Implementation::FireSequencePreparationController> >
			ActiveFireSequenceControllers( std::string& error );
		//! Simulation M3b: the bound simulated meshes (their sample clock set
		//! to the scene's animator), walked by the per-frame preparation.
		std::vector<ITimeVaryingAssetProvider*> ActiveTimeVaryingAssets();
		//! Time-varying media or a bound simulated mesh: the render goes
		//! through the prepared (per-frame install, frozen) path.
		std::map<const IFunction1D*, std::vector<unsigned char> >
											fireFunction1DDefinitionRecords;
		bool										m_firePredictiveRequested = false;
		FireSequencePreflightPolicy					m_fireSequencePreflight = FireSequencePreflightPolicy::OnDemand;
		std::string FinalizeFireAuthoredConfigDigest(
			const IMedium& medium,
			const std::vector<unsigned char>& authoredParameterRecord,
			const IFunction1D* const chemSPDs[3] );

		//! Named `hair_guides` sets, flattened exactly as
		//! HairGuidesDescriptor carries them (all guides' xyz triples
		//! concatenated, plus a per-guide POINT count).  Job-side rather
		//! than manager-backed for the reason IJob::AddHairGuides records:
		//! a guide set is data a `hair_geometry` reads, never a scene
		//! entity, so it follows the manager-less `mediaMap` precedent.
		//! std::map's node stability is load-bearing -- the CST derive's
		//! production/resolution sinks key the dependency graph on the
		//! address of the entry, which must not move as later guide sets
		//! are added.
		struct HairGuideStore
		{
			std::vector<double>			points;
			std::vector<unsigned int>	counts;
		};
		std::map<String, HairGuideStore>			hairGuidesMap;			// Named hair guide-strand sets

		//! Simulation M4: declared simulations by name (std::map node
		//! stability: the CST derive's production/resolution sinks key on the
		//! entry's address) and their declaration order; how each
		//! simulated_mesh_geometry is bound; the directory relative cache
		//! paths resolve against; the graph's Configure memo, which survives
		//! ClearAll (it is keyed by content, never by entity).
		std::map<std::string, Simulation::SceneSimulationSpec>	simulationsMap;
		std::set<std::string>	transformSourceObjects;		//!< M6: objects a simulation drives (transform_source)
		//! What a refresh needs to re-derive one transform_source object's
		//! keyframes: the body it follows, its authored pose (the pose at the
		//! simulation's first frame; the rigid rotation columns and translation
		//! the keys move) and the cache generation its keys came from.
		struct TransformSourceState
		{
			std::string	simulation, output, body;
			double		p0[3] = { 0, 0, 0 };
			double		O0[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
			std::size_t derivedPoses = 0;   //!< generated prefix of each default transform track
			std::string	authoredPosition, authoredOrientation;	//!< the authored pose as keyframe values
			std::string	stamp;									//!< the cache generation the keys came from ("" = none)
		};
		std::map<std::string, TransformSourceState>	transformSourceStates;	//!< by object name
		bool DeriveTransformSourceKeys_( const char* object, TransformSourceState& state,
			const Simulation::IReadOnlyCacheSnapshot* held, std::string& error );
		//! The authored poses a scene-input capture reads the driven objects at.
		std::map<std::string, Simulation::SceneObjectInputProvider::AuthoredPose> TransformSourceAuthoredPoses_() const;
		//! The snapshot a transform_source of `simulation` follows now: the live
		//! run's current publication when one is attached
		//! (SetLiveTransformProvider), else the cache on disk (null with
		//! `error` when there is none).
		std::shared_ptr<const Simulation::IReadOnlyCacheSnapshot> TransformSourceSnapshot_(
			const std::string& simulation, const std::filesystem::path& cacheDir, std::string& error ) const;
		std::map<std::string, std::function<std::shared_ptr<const Simulation::IReadOnlyCacheSnapshot>()> >
														liveTransformProviders;	//!< by simulation: a live run publishing transforms
		std::vector<std::string>						simulationOrder;
		struct SimulatedGeometryRecord
		{
			const IGeometry*					geometry;
			Simulation::SimulatedGeometryBinding	binding;
		};
		std::map<std::string, SimulatedGeometryRecord>	simulatedGeometries;	// by geometry name
		std::string									simulationSceneDirectory;
		std::string									simulationSceneFile;	// set by LoadAsciiSceneViaCst: identity of the default cache directory
		bool										simulationSceneIdentityPinned = false;	// doc 92 S11: the load keeps the two above
		std::unique_ptr<Simulation::SceneSimulationGraph>	simulationGraph;
		Simulation::SimulationEffort						simulationEffort = Simulation::SimulationEffort::Interactive;
		bool ResolveSimulationCache( const std::string& name, const std::string& authored,
			std::filesystem::path& dir, std::string& error ) const;

		// Materials registered via a composing factory
		// (`AddPBRMetallicRoughnessMaterial`, `AddGGXEmissiveMaterial`)
		// rather than a direct `Add*Material` call.  The interactive
		// editor's Materials panel consults `IsMaterialComposed` to
		// surface these as read-only — rebinding a slot on a composed
		// material would break the painter-graph contract the
		// composition relies on (e.g. PBR-MR's metallic/roughness
		// blend chain).  Set is keyed by the material's manager-
		// registered name and grows-only (no removal path today).
		std::set<String>							composedMaterialNames;
		// Scene variants (doc 63): named selectable overlays.  P0 records name->active_camera + the active
		// selection (for GUI/save + the derive-end active-camera apply); the material override BAKE is
		// derive-local (Cst.cpp), so there is no override store here.
		std::map<String,String>						sceneVariantCameras;	// scene_variant name -> active_camera ("" = none)
		String										activeSceneVariant;	// "" / "none" => base default

		//
		// Helper functions
		//
		void InitializeContainers();
		void DestroyContainers();

		struct ANIMATION_OPTIONS
		{
			double time_start;						///< Scene time to start rasterizing at
			double time_end;						///< Scene time to finish rasterizing
			unsigned int num_frames;				///< Number of frames to rasterize
			bool do_fields;							///< Should the rasterizer do fields?
			bool invert_fields;						///< Should the fields be temporally inverted?

			ANIMATION_OPTIONS() :
			time_start( 0 ),
			time_end( 1 ),
			num_frames( 30 ),
			do_fields( false ),
			invert_fields( false )
			{
			}
		};

		ANIMATION_OPTIONS animOptions;

		//! The animation's temporal settings (SetAnimationTemporalOptions) and
		//! the serial that tells the rasterizer one animation render from the
		//! next (ApplyAnimationTemporalConfig).
		AnimationTemporalConfig animTemporal;
		std::uint64_t animSequenceSerial = 0;

		//! Hands animTemporal, with a fresh sequence serial, to the rasterizer.
		void ApplyAnimationTemporalConfig();

	public:
		Job( );

		//! Test seam (doc 93 P4): the public accessors that read live scene state -- a manager, the retained
		//! Document, the head version, the load identity, the enumerations, the animations and variants, the
		//! simulation graph, the rasterizer registry -- report their name here; the plain counters and render
		//! settings (GetLightTopologyGeneration, GetProgress, GetLightSampleRRThreshold) do not.  A commit on another thread frees the
		//! Document and rebuilds the managers, so a session served off the window's thread may call these only
		//! with the controller's commit lock held.  AgentLiveReadTest installs a hook that checks this over
		//! every routable verb.  Null in the product.
		struct LiveReadProbe
		{
			typedef void ( *Hook )( const Job* job, const char* accessor );
			static std::atomic<Hook> sHook;
			static void Note( const Job* job, const char* accessor )
			{
				if( const Hook h = sHook.load( std::memory_order_acquire ) ) h( job, accessor );
			}
			//! `value`, read before the hook runs: a commit the hook makes then leaves the caller holding
			//! exactly what an unlocked reader would hold (a use-after-free under ASan).
			template <class T> static T Of( const Job* job, const char* accessor, T value )
			{
				Note( job, accessor );
				return value;
			}
		};

		//
		// Getters from the IJobPriv interface
		//
		IScenePriv*					GetScene()			{ return LiveReadProbe::Of( this, "GetScene", pScene ); };
		IGeometryManager*			GetGeometries()		{ return LiveReadProbe::Of( this, "GetGeometries", pGeomManager ); };
		ICameraManager*				GetCameras()		{ return LiveReadProbe::Of( this, "GetCameras", pCameraManager ); };
		IPainterManager*			GetPainters()		{ return LiveReadProbe::Of( this, "GetPainters", pPntManager ); };
		IScalarPainterManager*		GetScalarPainters()	{ return LiveReadProbe::Of( this, "GetScalarPainters", pScalarPntManager ); };
		IFunction1DManager*			GetFunction1Ds()	{ return LiveReadProbe::Of( this, "GetFunction1Ds", pFunc1DManager ); };
		IFunction2DManager*			GetFunction2Ds()	{ return LiveReadProbe::Of( this, "GetFunction2Ds", pFunc2DManager ); };
		IMaterialManager*			GetMaterials()		{ return LiveReadProbe::Of( this, "GetMaterials", pMatManager ); };
		IShaderManager*				GetShaders()		{ return LiveReadProbe::Of( this, "GetShaders", pShaderManager ); };
		IShaderOpManager*			GetShaderOps()		{ return LiveReadProbe::Of( this, "GetShaderOps", pShaderOpManager ); };
		IModifierManager*			GetModifiers()		{ return LiveReadProbe::Of( this, "GetModifiers", pModManager ); };
		IObjectManager*				GetObjects()		{ return LiveReadProbe::Of( this, "GetObjects", pObjectManager ); };
		ILightManager*				GetLights()			{ return LiveReadProbe::Of( this, "GetLights", pLightManager ); };
		IRasterizer*				GetRasterizer()		{ return LiveReadProbe::Of( this, "GetRasterizer", pRasterizer ); };

		// Phase 6.1 getters.  HISTORICAL: the mutable versions fed the
		// legacy streaming loader's population pass and the const versions
		// the pre-CST save engine — both deleted (Model-B P5 Slices 6c/6d).
		// The CST load path populates neither snapshot, so all four are
		// currently unused (no callers outside these declarations);
		// retained pending deletion (IJobPriv's virtual tail is
		// append-only).  Pointers stable across the Job's lifetime (the
		// unique_ptr's are populated in InitializeContainers and never
		// reseated).  Inline like the other manager getters; matches Job's
		// no-`override` convention (see SetSuppressFileRasterizerOutputs
		// comment).
		TransformSnapshot*			GetBaseTransformSnapshotMutable()	{ return LiveReadProbe::Of( this, "GetBaseTransformSnapshot", pBaseTransforms.get() ); }
		const TransformSnapshot*	GetBaseTransformSnapshot() const	{ return LiveReadProbe::Of( this, "GetBaseTransformSnapshot", static_cast<const TransformSnapshot*>( pBaseTransforms.get() ) ); }
		TransformSnapshot*			GetLoadedTransformSnapshotMutable()	{ return LiveReadProbe::Of( this, "GetLoadedTransformSnapshot", pLoadedTransforms.get() ); }
		const TransformSnapshot*	GetLoadedTransformSnapshot() const	{ return LiveReadProbe::Of( this, "GetLoadedTransformSnapshot", static_cast<const TransformSnapshot*>( pLoadedTransforms.get() ) ); }
		// Model-B P5 Slice 6a: the CST-load file identity, read by the SaveEngine CST-save external-mod
		// guard directly off the Job member (decoupled from pSourceSpanIndex).  Inline, no-`override`
		// convention like the other getters.
		const RISE::FileIdentity&	GetCstLoadFileIdentity() const		{ LiveReadProbe::Note( this, "GetCstLoadFileIdentity" ); return mCstLoadFileIdentity; }
		// Facet 5 slice 1a: the retained CST head's (uuid,revision) identity.  Inline, no-`override`
		// convention like the other getters.
		RISE::Cst::CstHeadVersion	GetCstHeadVersion() const			{ return LiveReadProbe::Of( this, "GetCstHeadVersion", mCstHeadVersion ); }
		// Model-B F2 slice S2a fix round 2 (P2-A): read-only accessor for pGlobalProgress -- see
		// IJobPriv::GetProgress's doc.  Inline, no-`override` convention like the other getters.
		IProgressCallback*			GetProgress() const					{ return pGlobalProgress.load( std::memory_order_acquire ); }
		// 87 step 4a round-4 P1-A: the container-rebuild counter -- see IJobPriv::GetContainerRebuildCount
		// and the m_containerRebuildCount member doc.  Inline, no-`override` convention like the others.
		unsigned long long			GetContainerRebuildCount() const	{ return m_containerRebuildCount; }
		// Batched agent edits (2026-10-16): see the IJobPriv virtuals' docs.  No `override`, Job's convention.
		int							ApplyCstEditBatch( const std::vector<CstBatchEdit>& edits, std::vector<CstBatchOutcome>& outcomes,
		                                               int maxIsolationDryRuns = -1 );
		int							ApplyCstBatchElement( RISE::Cst::Document& doc, const CstBatchEdit& edit, CstBatchOutcome& outcome );
		bool						CopyCstDocument( RISE::Cst::Document& out ) const;
		int							ApplyCstReplaceDocument( const RISE::Cst::Document& doc, bool restoreActiveRasterizer,
		                                                     char* outDiag, unsigned int diagMax, const char* diagContext );
		bool						CstTargetIsContainerObject( const RISE::Cst::Document& doc, const char* entityName, const char* entityKind ) const;
		// Undo fidelity (2026-10-17): see the IJobPriv virtuals' docs.  No `override`, Job's convention.
		bool						CstParamEditOwnerChunkText( const char* entityName, const char* entityKind, const char* role, std::string& out ) const;
		int							ApplyCstParamEditOwnerRestore( const char* entityName, const char* entityKind, const char* role,
		                                                           const std::string& expectText, const std::string& newText,
		                                                           bool requireFullDerivability = true );
		//! Test hook (2026-10-16): how many validate-before-destroy DRY-RUN derives (into a throwaway staging Job)
		//! the CST edit paths have run on this Job.  Monotonic; not part of IJobPriv.
		unsigned long long			GetCstDryRunCount() const			{ return mCstDryRunCount; }
		//! Test seam (2026-10-16): make the NEXT full live re-derive report `diag` as a diagnostic (code 3),
		//! so the "dry-run clean, live re-derive diagnosed" path can be exercised.  Not part of IJobPriv.
		void						ForTest_InjectNextLiveDeriveDiagnostic( const std::string& diag ) { mForTestInjectLiveDeriveDiag = diag; }
		//! Test seam (2026-10-16): override ApplyCstEditBatch's DEFAULT isolation dry-run budget (-1 = no override).
		void						ForTest_SetCstBatchIsolationBudget( int budget ) { mForTestBatchBudget = budget; }
		// Fire render preflight for controller-owned rasterizers (see the IJobPriv virtuals' docs).
		bool PrepareFireRenderForExternalRasterizer(
			IRasterizer* rasterizer,
			const char* rasterizerKind,
			bool oidnDenoise,
			bool radianceClampEnabled,
			bool pathRegularizationEnabled,
			bool smsEnabled );
		bool PrepareFireRenderForExternalRasterizerResolved(
			IRasterizer* rasterizer,
			const char* rasterizerKind,
			const FireExternalRenderConfig& config );
		bool RasterizeExternalRasterizerResolved(
			IRasterizer* rasterizer,
			const char* rasterizerKind,
			const FireExternalRenderConfig& config,
			const Rect* region );

		bool RasterizeAtSceneTime( Scalar nominalTime );
		bool RasterizeExternalRasterizerAtSceneTime( IRasterizer* rasterizer,
			const char* rasterizerKind, const FireExternalRenderConfig& config,
			const Rect* region, Scalar nominalTime );
		bool DescribeTimeVaryingAssets( std::vector<Simulation::TimelineRange>& ranges,
			bool availability ) const;
		//! Spans of the simulation caches rigid bodies follow (their playback is object keyframes, so no geometry
		//! carries the range); GetAnimationOptions folds them into the timeline of a scene that declares none.
		std::map<std::string, Simulation::TimelineRange> transformSourceRanges;   // by object

		// Simulation M4: simulations declared by the scene (see IJob::AddSimulation).
		bool DescribeSimulations( std::vector<Simulation::SceneSimulationStatus>& statuses,
			std::string& error );
		// Doc 92 S11 (IJobPriv): read / pin the simulation-cache identity.
		void GetSimulationSceneIdentity( std::string& sceneFile, std::string& sceneDirectory ) const;
		void PinSimulationSceneIdentity( const char* sceneFile, const char* sceneDirectory );
		int ApplyCstSingletonChunkSwap( const char* kind, const std::string& expectText, const std::string& newText );
		std::string CstSingletonChunkText( const char* kind ) const;
		//! The declared simulations, resolved (declaration order).
		std::vector<Simulation::SceneSimulationSpec> SimulationSpecs() const;
		//! Every simulation configured against the scene, upstream first (the
		//! worker bakes from these; the live viewport starts from one).
		//! Caller holds the scene stable.
		bool PlanSimulations( std::vector<Simulation::SceneSimulationPlan>& plans,
			std::vector<Simulation::SceneSimulationSpec>& specs, std::string& error );
		//! How much DescribeSimulations and PlanSimulations may compute in this
		//! process (default Interactive: a status never configures a solver for
		//! long; rise-sim sets Full, a render job's worker Keys).
		void SetSimulationEffort( Simulation::SimulationEffort effort ) { simulationEffort = effort; }
		//! How a simulated mesh geometry is bound (false: not a simulated mesh).
		bool SimulatedGeometryBindingOf( const IGeometry* geometry,
			Simulation::SimulatedGeometryBinding& binding ) const;
		//! The simulation a simulated_mesh_geometry is bound to by `source`
		//! (empty when it is bound by a cache path or is not a simulated mesh).
		bool SimulationOfGeometry( const char* geometry, std::string& simulation, std::string& output ) const;
		//! Synchronous CST transaction callback; caller keeps this Job and captured geometry alive.
		std::function<void()> CaptureGeometryBindingRestore( const std::vector<std::string>& names );
		const std::string& GetSimulationSceneDirectory() const { LiveReadProbe::Note( this, "GetSimulationSceneDirectory" ); return simulationSceneDirectory; }
		Simulation::SceneSimulationGraph& SimulationGraph() { LiveReadProbe::Note( this, "SimulationGraph" ); return *simulationGraph; }

		// L5d — suppress file_rasterizeroutput at parse time.
		// See member-variable comment for rationale.
		// `override` is intentionally OMITTED to match the rest of
		// Job's member-function style (no other override of an IJob
		// method in this class is marked `override`).  Adding it on
		// just these two would trip
		// `-Winconsistent-missing-override` against every other
		// method in the file.  Adding `override` everywhere is the
		// strictly-more-correct fix but is out of scope for this
		// landing.
		void SetSuppressFileRasterizerOutputs( bool suppress )
			{ m_suppressFileRasterizerOutputs = suppress; }
		bool GetSuppressFileRasterizerOutputs() const
			{ return m_suppressFileRasterizerOutputs; }


		//
		// Core settings
		//

		//! Resets the acceleration structure
		//! WARNING!  Call this before adding objects, otherwise you will LOSE them!
		//! \return TRUE if successful, FALSE otherwise
		bool SetPrimaryAcceleration(
			const bool bUseBSPtree,									///< [in] Build top-level BVH (historical param name; BSPTreeSAH TLAS was replaced by BVH4)
			const bool bUseOctree,									///< [in] Use Octrees for spatial partitioning
			const unsigned int nMaxObjectsPerNode,					///< [in] Maximum number of elements / node
			const unsigned int nMaxTreeDepth						///< [in] Maximum tree depth
			);

		double GetLightSampleRRThreshold() const { return lightSampleRRThreshold; }

		bool SetLightSampleRRThreshold(
			const double threshold									///< [in] RR threshold (0=disabled)
			);

		//! Replaces the active Film.  See IJob.h for semantics.
		bool SetFilm(
			const unsigned int width,
			const unsigned int height,
			const double pixelAR
			);

		//! Shrink the active Film to fit a viewport surface + long-edge
		//! cap, preserving aspect.  See IJob.h for semantics.
		bool ScaleFilmToFit(
			const unsigned int maxSurfaceW,
			const unsigned int maxSurfaceH,
			const unsigned int maxLongEdge
			);

		//! Cache the interactive viewport screen-fit params on the Job
		//! AND apply the fit immediately (via ScaleFilmToFit).  See IJob.h
		//! for semantics — the cache lets a D2 full re-derive re-apply the
		//! fit so the preview stays screen-sized.
		bool SetViewportFit(
			const unsigned int surfaceW,
			const unsigned int surfaceH,
			const unsigned int maxLongEdge
			);

		//
		// Cameras — see IJob.h for the multi-camera contract.  Each
		// AddXxxCamera registers the camera under `name` in the
		// scene's camera manager AND makes it active; SetActiveCamera
		// switches which camera the rasterizer draws through;
		// RemoveCamera unregisters one (auto-promoting if it was
		// active).
		//

		//! Adds a pinhole camera (dims read from active Film)
		bool AddPinholeCamera(
			const char* name,										///< [in] Name to register the camera under
			const double ptLocation[3],
			const double ptLookAt[3],
			const double vUp[3],
			const double fov,
			const double exposure,
			const double scanningRate,
			const double pixelRate,
			const double orientation[3],
			const double target_orientation[2],
			const double iso = 0.0,
			const double fstop = 0.0
			);

		//! Adds an ONB pinhole camera (dims read from active Film)
		bool AddPinholeCameraONB(
			const char* name,										///< [in] Name to register the camera under
			const double ONB_U[3],
			const double ONB_V[3],
			const double ONB_W[3],
			const double ptLocation[3],
			const double fov,
			const double exposure,
			const double scanningRate,
			const double pixelRate,
			const double iso = 0.0,
			const double fstop = 0.0
			);

		//! Adds a thin-lens camera.  See IJob::AddThinlensCamera for
		//! the unit contract (sensor / focal / shift in mm; focus in
		//! scene units; sceneUnitMeters bridges them).
		bool AddThinlensCamera(
			const char* name,										///< [in] Name to register the camera under
			const double ptLocation[3],
			const double ptLookAt[3],
			const double vUp[3],
			const double sensorSize,
			const double focalLength,
			const double fstop,
			const double focusDistance,
			const double sceneUnitMeters,
			const double exposure,
			const double scanningRate,
			const double pixelRate,
			const double orientation[3],
			const double target_orientation[2],
			const unsigned int apertureBlades,
			const double apertureRotation,
			const double anamorphicSqueeze,
			const double tiltX,
			const double tiltY,
			const double shiftX,
			const double shiftY,
			const double iso = 0.0
			);

		//! Adds a fisheye camera (dims read from active Film)
		bool AddFisheyeCamera(
			const char* name,										///< [in] Name to register the camera under
			const double ptLocation[3],
			const double ptLookAt[3],
			const double vUp[3],
			const double exposure,
			const double scanningRate,
			const double pixelRate,
			const double orientation[3],
			const double target_orientation[2],
			const double scale
			);

		//! Adds an orthographic camera (dims read from active Film)
		bool AddOrthographicCamera(
			const char* name,										///< [in] Name to register the camera under
			const double ptLocation[3],
			const double ptLookAt[3],
			const double vUp[3],
			const double vpScale[2],
			const double exposure,
			const double scanningRate,
			const double pixelRate,
			const double orientation[3],
			const double target_orientation[2]
			);

		//! Designates the named camera as the scene's active one.
		bool SetActiveCamera( const char* name );

		//! See IJob.h for the contract.  Empty string when no active.
		std::string GetActiveCameraName() const;

		//! Removes the named camera; auto-promotes if it was active.
		bool RemoveCamera( const char* name );

		//
		// Adds painters
		//

		//! Adds a simple checker painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddCheckerPainter(
									const char* name,				///< [in] Name of the painter
									const double size,				///< [in] Size of the checkers in texture mapping units
									const char* pa,					///< [in] First painter
									const char* pb					///< [in] Second painter
									);


		//! Adds a lines painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddLinesPainter(
									const char* name,				///< [in] Name of the painter
									const double size,				///< [in] Size of the lines in texture mapping units
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const bool bvert				///< [in] Are the lines vertical?
									);

		//! Adds a mandelbrot fractal painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddMandelbrotFractalPainter(
									const char* name,				///< [in] Name of the painter
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double lower_x,
									const double upper_x,
									const double lower_y,
									const double upper_y,
									const double exp
									);

		//! Adds a 2D perlin noise painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddPerlin2DPainter(
									const char* name,				///< [in] Name of the painter
									const double dPersistence,		///< [in] Persistence
									const unsigned int nOctaves,	///< [in] Number of octaves to use in noise generation
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double vScale[2],			///< [in] How much to scale the function by
									const double vShift[2]			///< [in] How much to shift the function by
									);

		//! Adds a controlled-smoothness radial-bump painter (test/diagnostic).
		bool AddControlledSmoothness2DPainter(
									const char* name,
									const char* pa,
									const char* pb,
									const double centerU,
									const double centerV,
									const double radius,
									const double amplitude,
									const unsigned int smoothnessMode
									);

		//! Adds a polynomial-based Function2D painter.
		/// \return TRUE if successful, FALSE otherwise
		bool AddPolynomialFunction2DPainter(
									const char* name,
									const char* pa,
									const char* pb,
									const unsigned int polynomialType,
									const double center[2],
									const double scale[2],
									const double amplitude,
									const unsigned int degree,
									const unsigned int powerX,
									const unsigned int powerY,
									const double* pCoeffs,
									const unsigned int nCoeffs
									);

		//! Adds a composable Function2D painter.
		/// \return TRUE if successful, FALSE otherwise
		bool AddCompositeFunction2DPainter(
									const char* name,
									const char* pa,
									const char* pb,
									const char* childA,
									const char* childB,
									const unsigned int op,
									const double weightA,
									const double uvScaleA[2],
									const double uvOffsetA[2],
									const double weightB,
									const double uvScaleB[2],
									const double uvOffsetB[2],
									const double lerpT,
									const double outputScale,
									const double outputOffset
									);

		//! Adds a sum-of-sines water-wave painter (Gerstner height variant).
		/// \return TRUE if successful, FALSE otherwise
		bool AddGerstnerWavePainter(
									const char* name,
									const char* pa,
									const char* pb,
									const unsigned int numWaves,
									const double medianWavelength,
									const double wavelengthRange,
									const double medianAmplitude,
									const double amplitudePower,
									const double windDir[2],
									const double directionalSpread,
									const double dispersionSpeed,
									const unsigned int seed,
									const double time
									);

		//! Adds an expression_painter (doc 88 P1, S2) -- see IJob.h for
		//! the full parameter doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddExpressionPainter(
									const char* name,
									const char* expr,
									const char* const* params,
									const unsigned int numParams,
									const char* const* defs,
									const unsigned int numDefs,
									const double seed,
									const double time
									);

		//! Adds a ramp_painter (doc 88 P2.2, S3) -- see IJob.h for the
		//! full parameter doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddRampPainter(
									const char* name,
									const char* input,
									const unsigned int channel,
									const unsigned int interpolation,
									const double* stopPositions,
									const double* stopColors,
									const unsigned int numStops,
									const char* colorSpace
									);

		//! Adds a mapping_painter (doc 88 P2.3) -- see IJob.h for the
		//! full parameter doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddMappingPainter(
									const char* name,
									const char* source,
									const unsigned int projection,
									const double scale[3],
									const double rotateDeg[3],
									const double translate[3],
									const double blendSharpness
									);

		//! P1-A fix (S7 review round 1): new tail-appended virtual, see
		//! IJob.h for the ABI rationale.
		/// \return TRUE if successful, FALSE otherwise
		bool AddVoronoi3DPainterWithSpace(
									const char* name,
									const double pt_x[],
									const double pt_y[],
									const double pt_z[],
									const char** painters,
									const unsigned int count,
									const char* border,
									const double bsize,
									const bool worldSpace
									);

		//! P1-A fix (S7 review round 1): new tail-appended virtual, see
		//! IJob.h for the ABI rationale.
		/// \return TRUE if successful, FALSE otherwise
		bool AddBlendPainterWithMode(
									const char* name,
									const char* pa,
									const char* pb,
									const char* mask,
									const unsigned int mode
									);

		//! Adds a stochastic_tile_painter (doc 88 P3.1, S8) -- see IJob.h
		//! for the full parameter doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddStochasticTilePainter(
									const char* name,
									const char* source,
									const double tileScale,
									const unsigned int seed,
									const double mean[3],
									const double blendGamma,
									const char* colorSpace
									);

		//! Adds a scatter_painter (doc 88 P3.2, S8) -- see IJob.h for the
		//! full parameter doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddScatterPainter(
									const char* name,
									const char* source,
									const char* background,
									const double cellScale,
									const double stampScale,
									const double jitterPosition,
									const double jitterRotationDeg,
									const double jitterScale,
									const double probability,
									const unsigned int seed
									);

		//! Adds a 2D perlin noise painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddPerlin3DPainter(
									const char* name,				///< [in] Name of the painter
									const double dPersistence,		///< [in] Persistence
									const unsigned int nOctaves,	///< [in] Number of octaves to use in noise generation
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double vScale[3],			///< [in] How much to scale the function by
									const double vShift[3]			///< [in] How much to shift the function by
									);

		bool AddWavelet3DPainter(
									const char* name,
									const unsigned int nTileSize,
									const double dPersistence,
									const unsigned int nOctaves,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddReactionDiffusion3DPainter(
									const char* name,
									const unsigned int nGridSize,
									const double dDa,
									const double dDb,
									const double dFeed,
									const double dKill,
									const unsigned int nIterations,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddGabor3DPainter(
									const char* name,
									const double dFrequency,
									const double dBandwidth,
									const double vOrientation[3],
									const double dImpulseDensity,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddSimplex3DPainter(
									const char* name,
									const double dPersistence,
									const unsigned int nOctaves,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddSDF3DPainter(
									const char* name,
									const unsigned int nType,
									const double dParam1,
									const double dParam2,
									const double dParam3,
									const double dShellThickness,
									const double dNoiseAmplitude,
									const double dNoiseFrequency,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddCurlNoise3DPainter(
									const char* name,
									const double dPersistence,
									const unsigned int nOctaves,
									const double dEpsilon,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddDomainWarp3DPainter(
									const char* name,
									const double dPersistence,
									const unsigned int nOctaves,
									const double dWarpAmplitude,
									const unsigned int nWarpLevels,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		bool AddPerlinWorley3DPainter(
									const char* name,
									const double dPersistence,
									const unsigned int nOctaves,
									const double dWorleyJitter,
									const double dBlend,
									const char* pa,
									const char* pb,
									const double vScale[3],
									const double vShift[3]
									);

		//! Adds a 3D Worley (cellular) noise painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddWorley3DPainter(
									const char* name,				///< [in] Name of the painter
									const double dJitter,			///< [in] Jitter amount [0,1]
									const unsigned int nMetric,		///< [in] Distance metric
									const unsigned int nOutput,		///< [in] Output mode
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double vScale[3],			///< [in] How much to scale the function by
									const double vShift[3]			///< [in] How much to shift the function by
									);

		//! Adds a 3D turbulence noise painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddTurbulence3DPainter(
									const char* name,				///< [in] Name of the painter
									const double dPersistence,		///< [in] Persistence
									const unsigned int nOctaves,	///< [in] Number of octaves to use in noise generation
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double vScale[3],			///< [in] How much to scale the function by
									const double vShift[3]			///< [in] How much to shift the function by
									);

		//! Adds a spectral color painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddSpectralColorPainter(
									const char* name,				///< [in] Name of the painter
									const double amplitudes[],		///< [in] Array that contains the amplitudes
									const double frequencies[],		///< [in] Array that contains the frequencies for the amplitudes
									const double lambda_begin,		///< [in] Begining of the spectral packet
									const double lambda_end,		///< [in] End of the spectral packet
									const unsigned int numfreq,		///< [in] Number of frequencies in the array
									const double scale				///< [in] How much to scale the amplitudes by
									);

		//! Adds a texture painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddPNGTexturePainter(
									const char* name,				///< [in] Name of the painter
									const char* filename,			///< [in] Name of the file that contains the texture
									const char color_space,			///< [in] Color space in the file
																	///		0 - Rec709 RGB Linear
																	///		1 - sRGB profile
																	///		2 - ROMM RGB (ProPhotoRGB) linear
																	///		3 - ROMM RGB (ProPhotoRGB) non-linear
									const char filter_type,			///< [in] Type of texture filtering
																	///     0 - Nearest neighbour
																	///     1 - Bilinear
																	///     2 - Catmull Rom Bicubic
																	///     3 - Uniform BSpline Bicubic
									const bool lowmemory,			///< [in] low memory mode doesn't do an image convert
									const double scale[3],			///< [in] Scale factor for color values
									const double shift[3],			///< [in] Shift factor for color values
									const char wrap_s = 0,			///< [in] U-axis wrap mode (see IJob.h / eRasterWrapMode)
									const char wrap_t = 0,			///< [in] V-axis wrap mode
									const bool mipmap = true,		///< [in] Build mip pyramid + LOD-aware sampling (Landing 2)
									const SpectrumKind spectrumKind = eSpectrumKind_Albedo	///< [in] L3 spectral-uplift role
									);

		//! Adds a JPEG texture painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddJPEGTexturePainter(
									const char* name,				///< [in] Name of the painter
									const char* filename,			///< [in] Name of the file that contains the texture
									const char color_space,			///< [in] Color space in the file
																	///		0 - Rec709 RGB Linear
																	///		1 - sRGB profile
																	///		2 - ROMM RGB (ProPhotoRGB) linear
																	///		3 - ROMM RGB (ProPhotoRGB) non-linear
									const char filter_type,			///< [in] Type of texture filtering
																	///     0 - Nearest neighbour
																	///     1 - Bilinear
																	///     2 - Catmull Rom Bicubic
																	///     3 - Uniform BSpline Bicubic
									const bool lowmemory,			///< [in] low memory mode doesn't do an image convert
									const double scale[3],			///< [in] Scale factor for color values
									const double shift[3],			///< [in] Shift factor for color values
									const char wrap_s = 0,			///< [in] U-axis wrap mode
									const char wrap_t = 0,			///< [in] V-axis wrap mode
									const bool mipmap = true,		///< [in] Build mip pyramid + LOD-aware sampling (Landing 2)
									const SpectrumKind spectrumKind = eSpectrumKind_Albedo	///< [in] L3 spectral-uplift role
									);

		bool AddInMemoryPNGTexturePainter(
									const char* name,
									const unsigned char* bytes,
									const size_t numBytes,
									const char color_space,
									const char filter_type,
									const bool lowmemory,
									const double scale[3],
									const double shift[3],
									const char wrap_s = 0,
									const char wrap_t = 0,
									const bool mipmap = true,		///< [in] Build mip pyramid + LOD-aware sampling (Landing 2)
									const SpectrumKind spectrumKind = eSpectrumKind_Albedo	///< [in] L3 spectral-uplift role
									);

		bool AddInMemoryJPEGTexturePainter(
									const char* name,
									const unsigned char* bytes,
									const size_t numBytes,
									const char color_space,
									const char filter_type,
									const bool lowmemory,
									const double scale[3],
									const double shift[3],
									const char wrap_s = 0,
									const char wrap_t = 0,
									const bool mipmap = true,		///< [in] Build mip pyramid + LOD-aware sampling (Landing 2)
									const SpectrumKind spectrumKind = eSpectrumKind_Albedo	///< [in] L3 spectral-uplift role
									);

		//! Adds a texture painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddHDRTexturePainter(
									const char* name,				///< [in] Name of the painter
									const char* filename,			///< [in] Name of the file that contains the texture
									const char filter_type,			///< [in] Type of texture filtering
																	///     0 - Nearest neighbour
																	///     1 - Bilinear
																	///     2 - Catmull Rom Bicubic
																	///     3 - Uniform BSpline Bicubic
									const bool lowmemory,			///< [in] low memory mode doesn't do an image convert
									const double scale[3],			///< [in] Scale factor for color values
									const double shift[3],			///< [in] Shift factor for color values
									const char wrap_s = 0,			///< [in] U-axis wrap mode
									const char wrap_t = 0,			///< [in] V-axis wrap mode
									const SpectrumKind spectrumKind = eSpectrumKind_Unbounded	///< [in] L3: spectral-uplift role
									);

		//! Adds an EXR texture painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddEXRTexturePainter(
									const char* name,				///< [in] Name of the painter
									const char* filename,			///< [in] Name of the file that contains the texture
									const char color_space,			///< [in] Color space in the file
																	///		0 - Rec709 RGB Linear
																	///		1 - sRGB profile
																	///		2 - ROMM RGB (ProPhotoRGB) linear
																	///		3 - ROMM RGB (ProPhotoRGB) non-linear
									const char filter_type,			///< [in] Type of texture filtering
																	///     0 - Nearest neighbour
																	///     1 - Bilinear
																	///     2 - Catmull Rom Bicubic
																	///     3 - Uniform BSpline Bicubic
									const bool lowmemory,			///< [in] low memory mode doesn't do an image convert
									const double scale[3],			///< [in] Scale factor for color values
									const double shift[3],			///< [in] Shift factor for color values
									const char wrap_s = 0,			///< [in] U-axis wrap mode
									const char wrap_t = 0,			///< [in] V-axis wrap mode
									const SpectrumKind spectrumKind = eSpectrumKind_Unbounded	///< [in] L3: spectral-uplift role
									);

		//! Adds a texture painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddTIFFTexturePainter(
									const char* name,				///< [in] Name of the painter
									const char* filename,			///< [in] Name of the file that contains the texture
									const char color_space,			///< [in] Color space in the file
																	///		0 - Rec709 RGB Linear
																	///		1 - sRGB profile
																	///		2 - ROMM RGB (ProPhotoRGB) linear
																	///		3 - ROMM RGB (ProPhotoRGB) non-linear
									const char filter_type,			///< [in] Type of texture filtering
																	///     0 - Nearest neighbour
																	///     1 - Bilinear
																	///     2 - Catmull Rom Bicubic
																	///     3 - Uniform BSpline Bicubic
									const bool lowmemory,			///< [in] low memory mode doesn't do an image convert
									const double scale[3],			///< [in] Scale factor for color values
									const double shift[3],			///< [in] Shift factor for color values
									const char wrap_s = 0,			///< [in] U-axis wrap mode
									const char wrap_t = 0			///< [in] V-axis wrap mode
									);

		//! Adds a painter that paints a uniform color
		/// \return TRUE if successful, FALSE otherwise
		bool AddUniformColorPainter(
									const char* name,				///< [in] Name of the painter
									const double pel[3],			///< [in] Color to paint
									const char* cspace				///< [in] Color space of the given color
									);

		//! Adds a painter that returns the per-vertex color interpolated by the
		//! geometry at the hit point.  Falls back to the supplied default for
		//! hits on geometry without vertex colors.
		/// \return TRUE if successful, FALSE otherwise
		bool AddVertexColorPainter(
									const char* name,				///< [in] Name of the painter
									const double fallback[3],		///< [in] Default color when no vertex color is present
									const char* cspace				///< [in] Color space of the fallback color
									);

		//! Adds a painter that paints a voronoi diagram
		/// \return TRUE if successful, FALSE otherwise
		bool AddVoronoi2DPainter(
									const char* name,				///< [in] Name of the painter
									const double pt_x[],			///< [in] X co-ordinates of generators
									const double pt_y[],			///< [in] Y co-ordinates of generators
									const char** painters,			///< [in] The painters for each generator
									const unsigned int count,		///< [in] Number of the generators
									const char* border,				///< [in] Name of the painter for the border
									const double bsize				///< [in] Size of the border
									);

		//! Adds a painter that paints a voronoi diagram in 3D
		/// \return TRUE if successful, FALSE otherwise
		bool AddVoronoi3DPainter(
									const char* name,				///< [in] Name of the painter
									const double pt_x[],			///< [in] X co-ordinates of generators
									const double pt_y[],			///< [in] Y co-ordinates of generators
									const double pt_z[],			///< [in] Z co-ordinates of generators
									const char** painters,			///< [in] The painters for each generator
									const unsigned int count,		///< [in] Number of the generators
									const char* border,				///< [in] Name of the painter for the border
									const double bsize				///< [in] Size of the border
									);

		//! Adds a iridescent painter (a painter whose color changes as viewing angle changes)
		/// \return TRUE if successful, FALSE otherwise
		bool AddIridescentPainter(
									const char* name,				///< [in] Name of the painter
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const double bias				///< [in] Biases the iridescence to one color or another
									);

		//! Creates a black body radiator painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddBlackBodyPainter(
									const char* name,				///< [in] Name of the painter
									const double temperature,		///< [in] Temperature of the radiator in Kelvins
									const double lambda_begin,		///< [in] Where in the spectrum to start creating the spectral packet
									const double lambda_end,		///< [in] Where in the spectrum to end creating the spectral packet
									const unsigned int num_freq,	///< [in] Number of frequencies to use in the spectral packet
									const bool normalize,			///< [in] Should the values be normalized to peak intensity?
									const double scale				///< [in] Value to scale radiant exitance by
									);

		bool AddBlackBodyPainterV2(const char* name, const BlackBodyPainterV2Options& options);

		//! Adds a blend painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddBlendPainter(
									const char* name,				///< [in] Name of the painter
									const char* pa,					///< [in] First painter
									const char* pb,					///< [in] Second painter
									const char* mask				///< [in] Mask painter
									);

		//! Adds a channel-extraction painter.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddChannelPainter(
									const char* name,				///< [in] Name of the painter
									const char* source,				///< [in] Source painter
									const char  channel,			///< [in] 0=R, 1=G, 2=B
									const double scale,				///< [in] Multiplier on extracted channel
									const double bias				///< [in] Additive offset after scale
									);

		//! Adds a UV-transform wrapper painter.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddUVTransformPainter(
									const char* name,				///< [in] Name of the painter
									const char* source,				///< [in] Source painter
									const double offset_u,			///< [in] U translation
									const double offset_v,			///< [in] V translation
									const double rotation,			///< [in] Rotation in radians (KHR sign)
									const double scale_u,			///< [in] U scale
									const double scale_v			///< [in] V scale
									);


		//
		// Adding materials
		//


		//! Creates Lambertian material
		/// \return TRUE if successful, FALSE otherwise
		bool AddLambertianMaterial(
									const char* name,				///< [in] Name of the material
									const char* ref					///< [in] Reflectance Painter
									);

		//! Creates a Polished material
		/// \return TRUE if successful, FALSE otherwise
		bool AddPolishedMaterial(
									const char* name,				///< [in] Name of the material
									const char* ref,				///< [in] Reflectance of diffuse substrate
									const char* tau,				///< [in] Transmittance of dielectric top
									const char* Nt,					///< [in] Index of refraction of dielectric coating
									const char* scat,				///< [in] Scattering function for dielectric coating (either Phong or HG)
									const bool hg					///< [in] Use Henyey-Greenstein phase function scattering
									);

		bool AddCoatedMaterial(
									const char* name,				///< [in] Name of the material
									const char* base,				///< [in] Name of the substrate material (allowlisted)
									const char* coat_weight,		///< [in] [0,1] coat coverage (physical scalar)
									const char* coat_ior,			///< [in] Coat index of refraction (physical scalar)
									const char* coat_roughness,		///< [in] Coat GGX alpha (physical scalar)
									const char* coat_thickness,		///< [in] Coat thickness, world length (physical scalar)
									const char* coat_absorption,	///< [in] Coat absorption, 1/length (physical scalar)
									const char* coat_tint			///< [in] Coat transmission colour (colour painter)
									);

		//! DL-192: see IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
        bool AddIndexedTriangleMeshGeometryWithTangents(
            const char* name, const float* vertices, const float* normals, const float* coords,
            const unsigned int* vertexface, const unsigned int* uvwface, const unsigned int* normalface,
            const unsigned int numpts, const unsigned int numnormals, const unsigned int numcoords,
            const unsigned int numfaces, const bool double_sided, const bool face_normals,
            const float* corner_tangents, const unsigned int numtangents);
        bool AddIndexedTriangleMeshGeometryWithShaderDirections(
            const char* name, const float* vertices, const float* normals, const float* coords,
            const unsigned int* vertexface, const unsigned int* uvwface, const unsigned int* normalface,
            const unsigned int numpts, const unsigned int numnormals, const unsigned int numcoords,
            const unsigned int numfaces, const bool double_sided, const bool face_normals,
            const float* corner_tangents, const unsigned int numtangents);
        bool SetMaterialAlpha(const char* material, const char* alpha, const char* mode, const double cutoff);

		bool AddCoatedMaterialEx(
									const char* name,
									const char* base,
									const char* coat_weight,
									const char* coat_ior,
									const char* coat_roughness,
									const char* coat_thickness,
									const char* coat_absorption,
									const char* coat_tint,
									const char* coat_normal,
									const double coat_normal_scale
									);

		bool AddFabricMaterial(
									const char* name,				///< [in] Name of the material
									const char* fabric,				///< [in] Preset name (see FabricPresets.h)
									const char* base,				///< [in] Name of the substrate material (allowlisted)
									const char* sheen_color,		///< [in] Sheen / dye tint (colour painter; empty or `none` = preset colour, else white)
									const char* sheen_roughness,	///< [in] Charlie alpha (physical scalar)
									const char* weave_rotation		///< [in] Weave angle in radians (physical scalar)
									);

		//! Adds a Weave material -- the structured two-thread-family
		//! cloth BSDF.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddWeaveMaterial(
									const char* name,				///< [in] Name of the material
									const char* weave,				///< [in] Draft name; empty = the preset's
									const char* fabric,				///< [in] Preset name (see WeavePresets.h)
									const char* transmission,		///< [in] P2-B: `none`/`thin`; empty = the preset's
									const char* weave_scale,		///< [in] Cells per UV unit (physical scalar)
									const char* weave_rotation,		///< [in] Warp direction in radians (physical scalar)
									const char* weft_skew,			///< [in] Weft offset from perpendicular, radians (physical scalar)
									const char* coverage,			///< [in] `custom` draft only: warp-coverage field (physical scalar)
									const char* gap,				///< [in] Uncovered fraction; P2-B: also the `thin` delta lobe's aperture (physical scalar); `sheer` is an accepted alias
									const char* warp_color,			///< [in] Warp dye (colour painter)
									const char* weft_color,			///< [in] Weft dye (colour painter)
									const char* warp_ior,			///< [in] Warp fibre IOR (physical scalar)
									const char* weft_ior,			///< [in] Weft fibre IOR (physical scalar)
									const char* warp_width,			///< [in] Warp longitudinal width, radians (physical scalar)
									const char* weft_width,			///< [in] Weft longitudinal width, radians (physical scalar)
									const char* warp_azimuth,		///< [in] Warp azimuthal width, radians (physical scalar)
									const char* weft_azimuth,		///< [in] Weft azimuthal width, radians (physical scalar)
									const char* warp_kd,			///< [in] Warp isotropic volume-scattering fraction (physical scalar)
									const char* weft_kd,			///< [in] Weft isotropic volume-scattering fraction (physical scalar)
									const char* warp_tilt,			///< [in] Warp float tilt, radians (physical scalar)
									const char* weft_tilt,			///< [in] Weft float tilt, radians (physical scalar)
									const char* warp_transmit,		///< [in] P2-B: warp's diffuse-transmission share, [0,1] (physical scalar)
									const char* weft_transmit		///< [in] P2-B: weft's diffuse-transmission share, [0,1] (physical scalar)
									);

		//! Adds a channel-extraction SCALAR painter.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddPainterChannelScalarPainter(
									const char* name,				///< [in] Name of the scalar painter
									const char* source,				///< [in] Source colour painter (already registered)
									const char  channel,			///< [in] 0=R, 1=G, 2=B, 3=A
									const double scale,				///< [in] Multiplier on extracted channel
									const double bias				///< [in] Additive offset after scale
									);

		bool AddRoughDielectricMaterial(const char* name, const char* ior,
			const char* alphaX, const char* alphaY);

		//! Creates a Dielectric material
		/// \return TRUE if successful, FALSE otherwise
		bool AddDielectricMaterial(
									const char* name,				///< [in] Name of the material
									const char* tau,				///< [in] Transmittance painter
									const char* rIndex,				///< [in] Index of refraction
									const char* scat,				///< [in] Scattering function (either Phong or HG)
									const bool hg,					///< [in] Use Henyey-Greenstein phase function scattering
									const Scalar* arN,
									const Scalar* arK,
									const Scalar* arThickness,
									const unsigned int arNLayers
									);

		//! Creates a SubSurface Scattering material
		/// \return TRUE if successful, FALSE otherwise
		bool AddSubSurfaceScatteringMaterial(
									const char* name,				///< [in] Name of the material
									const char* ior,				///< [in] Index of refraction
									const char* absorption,			///< [in] Absorption coefficient
									const char* scattering,			///< [in] Scattering coefficient
									const char* g,					///< [in] HG asymmetry parameter
									const char* roughness			///< [in] Surface roughness [0,1]
									);

		//! Creates a Random Walk SSS material
		/// \return TRUE if successful, FALSE otherwise
		bool AddRandomWalkSSSMaterial(
									const char* name,				///< [in] Name of the material
									const char* ior,				///< [in] Index of refraction
									const char* absorption,			///< [in] Absorption coefficient
									const char* scattering,			///< [in] Scattering coefficient
									const char* g,					///< [in] HG asymmetry parameter
									const char* roughness,			///< [in] Surface roughness [0,1]
									const char* maxBounces			///< [in] Maximum walk steps
									);

		//! Creates an isotropic phong material
		/// \return TRUE if successful, FALSE otherwise
		bool AddIsotropicPhongMaterial(
									const char* name,				///< [in] Name of the material
									const char* rd,					///< [in] Diffuse reflectance painter
									const char* rs,					///< [in] Specular reflectance painter
									const char* exponent			///< [in] Phong exponent
									);

		//! Creates the anisotropic phong material of Ashikmin and Shirley
		/// \return TRUE if successful, FALSE otherwise
		bool AddAshikminShirleyAnisotropicPhongMaterial(
									const char* name,				///< [in] Name of the material
									const char* rd,					///< [in] Diffuse reflectance painter
									const char* rs,					///< [in] Specular reflectance painter
									const char* Nu,					///< [in] Phong exponent in U
									const char* Nv					///< [in] Phong exponent in V
									);

		//! Creates a perfect reflector
		/// \return TRUE if successful, FALSE otherwise
		bool AddPerfectReflectorMaterial(
									const char* name,				///< [in] Name of the material
									const char* ref					///< [in] Reflectance painter
									);

		//! Creates a perfect refractor
		/// \return TRUE if successful, FALSE otherwise
		bool AddPerfectRefractorMaterial(
									const char* name,				///< [in] Name of the material
									const char* ref,				///< [in] Amount of refraction painter
									const char* ior					///< [in] Index of refraction
									);

		//! Creates a translucent material
		/// \return TRUE if successful, FALSE otherwise
		bool AddTranslucentMaterial(
									const char* name,				///< [in] Name of the material
									const char* rF,					///< [in] Reflectance painter
									const char* T,					///< [in] Transmittance painter
									const char* ext,				///< [in] Extinction painter
									const char* N,					///< [in] Index of refraction
									const char* scat				///< [in] Multiple scattering component
									);

		//! Adds a BioSpec skin material as described by Krishnaswamy and Baranoski
		/// \return TRUE if successful, FALSE otherwise
		bool AddBioSpecSkinMaterial(
			const char* name,
			const char* thickness_SC_,									///< Thickness of the stratum corneum (in cm)
			const char* thickness_epidermis_,							///< Thickness of the epidermis (in cm)
			const char* thickness_papillary_dermis_,					///< Thickness of the papillary dermis (in cm)
			const char* thickness_reticular_dermis_,					///< Thickness of the reticular dermis (in cm)
			const char* ior_SC_,										///< Index of refraction of the stratum corneum
			const char* ior_epidermis_,									///< Index of refraction of the epidermis
			const char* ior_papillary_dermis_,							///< Index of refraction of the papillary dermis
			const char* ior_reticular_dermis_,							///< Index of refraction of the reticular dermis
			const char* concentration_eumelanin_,						///< Average Concentration of eumelanin in the melanosomes
			const char* concentration_pheomelanin_,						///< Average Concentration of pheomelanin in the melanosomes
			const char* melanosomes_in_epidermis_,						///< Percentage of the epidermis made up of melanosomes
			const char* hb_ratio_,										///< Ratio of oxyhemoglobin to deoxyhemoglobin in blood
			const char* whole_blood_in_papillary_dermis_,				///< Percentage of the papillary dermis made up of whole blood
			const char* whole_blood_in_reticular_dermis_,				///< Percentage of the reticular dermis made up of whole blood
			const char* bilirubin_concentration_,						///< Concentration of Bilirubin in whole blood
			const char* betacarotene_concentration_SC_,					///< Concentration of Beta-Carotene in the stratum corneum
			const char* betacarotene_concentration_epidermis_,			///< Concentration of Beta-Carotene in the epidermis
			const char* betacarotene_concentration_dermis_,				///< Concentration of Beta-Carotene in the dermis
			const char* folds_aspect_ratio_,							///< Aspect ratio of the little folds and wrinkles on the skin surface
			const bool bSubdermalLayer									///< Should the model simulate a perfectly reflecting subdermal layer?
			);

		//! Adds a Donner & Jensen 2008 spectral skin BSSRDF material
		bool AddDonnerJensenSkinBSSRDFMaterial(
			const char* name,
			const char* melanin_fraction_,
			const char* melanin_blend_,
			const char* hemoglobin_epidermis_,
			const char* carotene_fraction_,
			const char* hemoglobin_dermis_,
			const char* epidermis_thickness_,
			const char* ior_epidermis_,
			const char* ior_dermis_,
			const char* blood_oxygenation_,
			const char* roughness
			);

		//! Adds a generic human tissue material based on BioSpec
		/// \return TRUE if successful, FALSE otherwise
		bool AddGenericHumanTissueMaterial(
			const char* name,
			const char* sca,											///< [in] Scattering co-efficient
			const char* g,												///< [in] The g factor in the HG phase function
			const double whole_blood_,									///< Percentage of the tissue made up of whole blood
			const double hb_ratio_,										///< Ratio of oxyhemoglobin to deoxyhemoglobin in blood
			const double bilirubin_concentration_,						///< Concentration of Bilirubin in whole blood
			const double betacarotene_concentration_,					///< Concentration of Beta-Carotene in whole blood
			const bool diffuse											///< Is the tissue just completely diffuse?
			);

		//! Adds Composite material
		/// \return TRUE if successful, FALSE otherwise
		bool AddCompositeMaterial(
			const char* name,											///< [in] Name of the material
			const char* top,											///< [in] Name of material on top
			const char* bottom,											///< [in] Name of material on bottom
			const unsigned int max_recur,								///< [in] Russian-roulette onset (total walk events) for the inter-layer walk; since DL-24 not a truncation
			const unsigned int max_reflection_recursion,				///< [in] Russian-roulette onset for reflection events (DL-24: not a truncation)
			const unsigned int max_refraction_recursion,				///< [in] Russian-roulette onset for refraction events (DL-24: not a truncation)
			const unsigned int max_diffuse_recursion,					///< [in] Russian-roulette onset for diffuse events (DL-24: not a truncation)
			const unsigned int max_translucent_recursion,				///< [in] Russian-roulette onset for translucent events (DL-24: not a truncation)
			const double thickness,										///< [in] Thickness between the materials
			const char* extinction										///< [in] Extinction: a scalar_painter name, or an inline `r g b` / single scalar (physical SCALAR slot -- a colour painter does not bind here)
			);

		//! Adds Ward's isotropic gaussian material
		/// \return TRUE if successful, FALSE otherwise
		bool AddWardIsotropicGaussianMaterial(
			const char* name,											///< [in] Name of the material
			const char* diffuse,										///< [in] Diffuse reflectance
			const char* specular,										///< [in] Specular reflectance
			const char* alpha											///< [in] Standard deviation (RMS) of surface slope
			);

		//! Adds Ward's anisotropic elliptical gaussian material
		/// \return TRUE if successful, FALSE otherwise
		bool AddWardAnisotropicEllipticalGaussianMaterial(
			const char* name,											///< [in] Name of the material
			const char* diffuse,										///< [in] Diffuse reflectance
			const char* specular,										///< [in] Specular reflectance
			const char* alphax,											///< [in] Standard deviation (RMS) of surface slope in x
			const char* alphay											///< [in] Standard deviation (RMS) of surface slope in y
			);

		//! Adds GGX anisotropic microfacet material
		/// \return TRUE if successful, FALSE otherwise
		bool AddGGXEmissiveMaterial(
			const char* name,
			const char* diffuse,
			const char* specular,
			const char* alphaX,
			const char* alphaY,
			const char* ior,
			const char* ext,
			const char* emissive,
			const double emissive_scale,
			const char* fresnel_mode = "conductor",
			const char* tangent_rotation = "none",			///< Landing 8 / KHR_materials_anisotropy
			const char* film_ior = "none",					///< Thin-film FILM (oxide) n; thinfilm mode only
			const char* film_extinction = "none",			///< Thin-film FILM (oxide) k; thinfilm mode only
			const char* film_thickness = "none"				///< Thin-film FILM (oxide) thickness nm; thinfilm mode only
			);

		bool AddPBRMetallicRoughnessMaterial(
			const char* name,
			const char* base_color,
			const char* metallic,
			const char* roughness,
			const double ior,
			const char* emissive,
			const double emissive_scale,
			const char* specular_factor = "1.0",			///< Landing 7 / KHR_materials_specular
			const char* specular_color = "none",			///< Landing 7 / KHR_materials_specular
			const char* anisotropy_factor = "0.0",			///< Landing 8 / KHR_materials_anisotropy
			const char* anisotropy_rotation = "0.0"			///< Landing 8 / KHR_materials_anisotropy (rotation now applied via GGX{BRDF,SPF})
			);

		bool AddGGXMaterial(
			const char* name,											///< [in] Name of the material
			const char* diffuse,										///< [in] Diffuse reflectance
			const char* specular,										///< [in] Specular reflectance
			const char* alphaX,											///< [in] Roughness in tangent u direction
			const char* alphaY,											///< [in] Roughness in tangent v direction
			const char* ior,											///< [in] Index of refraction
			const char* ext,											///< [in] Extinction coefficient
			const char* fresnel_mode = "conductor",
			const char* tangent_rotation = "none",						///< Landing 8 / KHR_materials_anisotropy
			const char* film_ior = "none",								///< Thin-film FILM (oxide) n; thinfilm mode only
			const char* film_extinction = "none",						///< Thin-film FILM (oxide) k; thinfilm mode only
			const char* film_thickness = "none"							///< Thin-film FILM (oxide) thickness nm; thinfilm mode only
			);

		bool AddSheenMaterial(
			const char* name,
			const char* sheen_color,
			const char* sheen_roughness
			);

		//! Adds Cook Torrance material
		/// \return TRUE if successful, FALSE otherwise
		bool AddCookTorranceMaterial(
			const char* name,											///< [in] Name of the material
			const char* diffuse,										///< [in] Diffuse reflectance
			const char* specular,										///< [in] Specular reflectance
			const char* facet,											///< [in] Facet distribution
			const char* ior,											///< [in] IOR delta
			const char* ext												///< [in] Extinction factor
			);

		//! Adds Oren-Nayar material
		/// \return TRUE if successful, FALSE otherwise
		bool AddOrenNayarMaterial(
			const char* name,											///< [in] Name of the material
			const char* reflectance,									///< [in] Reflectance
			const char* roughness										///< [in] Roughness factor
			);

		//! Adds Oren-Nayar material with an explicit model ("classic" or
		//! "energy_preserving"); see IJob::AddOrenNayarMaterialModel.
		/// \return TRUE if successful, FALSE otherwise
		bool AddOrenNayarMaterialModel(
			const char* name,
			const char* reflectance,
			const char* roughness,
			const char* model
			);

		//! Adds a physically-based bounded N-ary mix material (`mix_material`).
		bool AddMixMaterial(
			const char* name,
			const char* const* children,
			const char* const* weights,
			const char* const* modifiers,
			const unsigned int numChildren,
			const char* passthroughWeight
			);

		//! Adds a thin two-sided diffuse reflection + diffuse transmission material.
		bool AddDiffuseTransmissionMaterial(
			const char* name,
			const char* reflectance,
			const char* transmittance
			);

		//! Adds a HyLIoS hyperspectral skin material (`hylios_skin_material`).
		bool AddHyLIoSSkinMaterial(
			const char* name,
			const HyLIoSSkinMaterialConfig& config
			);

		//! Adds Schlick material
		/// \return TRUE if successful, FALSE otherwise
		bool AddSchlickMaterial(
			const char* name,											///< [in] Name of the material
			const char* diffuse,										///< [in] Diffuse reflectance
			const char* specular,										///< [in] Specular reflectance
			const char* roughness,										///< [in] Roughness factor
			const char* isotropy										///< [in] Isotropy factor
			);

		//! Adds a data driven material
		/// \return TRUE if successful, FALSE otherwise
		bool AddDataDrivenMaterial(
			const char* name,											///< [in] Name of the material
			const char* filename										///< [in] Filename to load data from
			);

		//! Creates a lambertian luminaire material
		/// \return TRUE if successful, FALSE otherwise
		bool AddLambertianLuminaireMaterial(
			const char* name,											///< [in] Name of the material
			const char* radEx,											///< [in] Radiant exitance painter
			const char* mat,											///< [in] Material to use for all non emmission properties
			const double scale											///< [in] Value to scale radiant exitance by
			);

		//! Creates a phong luminaire material
		/// \return TRUE if successful, FALSE otherwise
		bool AddPhongLuminaireMaterial(
			const char* name,											///< [in] Name of the material
			const char* radEx,											///< [in] Radiance exitance painter
			const char* mat,											///< [in] Material to use for all non emmission properties
			const char* N,												///< [in] Phong exponent function
			const double scale											///< [in] Value to scale radiant exitance by
			);

		//! Creates a hair material.  See IJob::AddHairMaterial for the
		//! colour-tier exclusivity contract.
		/// \return TRUE if successful, FALSE otherwise
		bool AddHairMaterial(
			const char* name,
			const char* color,
			const char* sigma_a,
			const char* eumelanin,
			const char* pheomelanin,
			const char* beta_m = "0.3",
			const char* beta_n = "0.3",
			const char* alpha = "2.0",
			const char* ior = "1.55",
			const char* medulla_ratio = "0",
			const char* medulla_scatter = "0.5",
			const char* medulla_g = "0.4"
			);


		//
		// Adds geometry
		//

		//! Creates a box located at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddBoxGeometry(
								const char* name,					///< [in] Name of the geometry
								const double width,					///< [in] Width of the box
								const double height,				///< [in] Height of the box
								const double depth					///< [in] Depth of the box
								);

		//! Creates a circular disk at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddCircularDiskGeometry(
										const char* name,			///< [in] Name of the geometry
										const double radius,		///< [in] Radius of the disk
										const char axis				///< [in] (x|y|z) Which axis the disk sits on
										);

		//! Creates a clipped plane, defined by four points
		/// \return TRUE if successful, FALSE otherwise
		bool AddClippedPlaneGeometry(
										const char* name,			///< [in] Name of the geometry
										const double ptA[4],		///< [in] Point A of the clipped plane
										const double ptB[4],		///< [in] Point B of the clipped plane
										const double ptC[4],		///< [in] Point C of the clipped plane
										const double ptD[4],		///< [in] Point D of the clipped plane
										const bool doublesided		///< [in] Is it doublesided?
										);

		//! Creates a Cylinder at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddCylinderGeometry(
									const char* name,				///< [in] Name of the geometry
									const char axis,				///< [in] (x|y|z) Which axis the cylinder is sitting on
									const double radius,			///< [in] Radius of the cylinder
									const double height,			///< [in] Height of the cylinder
									const bool capped = true		///< [in] TRUE: closed solid (end caps, default); FALSE: open tube.  Defaulted so pre-cap 4-arg callers keep compiling.
									);

		//! Creates an infinite plane that passes through the origin
		/// \return TRUE if successful, FALSE otherwise
		/// \todo This needs to be seriously re-evaluated
		bool AddInfinitePlaneGeometry(
												const char* name,	///< [in] Name of the geometry
												const double xt,	///< [in] How often to tile in X
												const double yt	///< [in] How often to tile in Y
												);

		//! Creates a sphere at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddSphereGeometry(
										const char* name,		///< [in] Name of the geometry
										const double radius		///< [in] Radius of the sphere
										);

		//! Creates an ellipsoid at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddEllipsoidGeometry(
										const char* name,		///< [in] Name of the geometry
										const double radii[3]	///< [in] Radii of the ellipse
										);

		//! Creates a torus at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddTorusGeometry(
										const char* name,			///< [in] Name of the geometry
										const double majorRad,	///< [in] Major radius
										const double minorRad		///< [in] Minor radius (as a percentage of the major radius)
										);

		//! Adds a triangle mesh geometry from the pointers passed it
		/// \return TRUE if successful, FALSE otherwise
		bool AddIndexedTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const float* vertices,					///< [in] List of vertices
							const float* normals,					///< [in] List of normals
							const float* coords,					///< [in] Texture co-ordinates
							const unsigned int* vertexface,			///< [in] List of the vertex faces
							const unsigned int* uvwface,			///< [in] List of the texture coord faces
							const unsigned int* normalface,			///< [in] List of normal faces
							const unsigned int numpts,				///< [in] Number of points, normals and texture coords
							const unsigned int numnormals,			///< [in] Number of normals
							const unsigned int numcoords,			///< [in] Number of texture co-ordinate points
							const unsigned int numfaces,			///< [in] Number of faces
							const bool double_sided,				///< [in] Are the triangles double sided ?
							const bool face_normals					///< [in] Use face normals rather than vertex normals
							);

		//! Creates a triangle mesh geometry from a 3DS file
		/// \return TRUE if successful, FALSE otherwise
		bool Add3DSTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* filename,					///< [in] The 3DS file to load
							const bool double_sided,				///< [in] Are the triangles double sided ?
							const bool face_normals					///< [in] Use face normals rather than vertex normals
							);

		//! Creates a triangle mesh geometry from a raw file
		/// \return TRUE if successful, FALSE otherwise
		bool AddRAWTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const bool double_sided					///< [in] Are the triangles double sided ?
							);

		//! Creates a triangle mesh geometry from a file of version 2
		//! The format of the file for this version is different from the one
		//! above
		/// \return TRUE if successful, FALSE otherwise
		bool AddRAW2TriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const bool double_sided,				///< [in] Are the triangles double sided ?
							const bool face_normals					///< [in] Use face normals rather than vertex normals
							);

		//! Creates a triangle mesh geometry from a ply file
		/// \return TRUE if successful, FALSE otherwise
		bool AddPLYTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const bool double_sided,				///< [in] Are the triangles double sided ?
							const bool bInvertFaces,				///< [in] Should the faces be inverted?
							const bool face_normals					///< [in] Use face normals rather than vertex normals
							);

		//! Bulk-imports a glTF 2.0 scene.  See IJob.h for the full doc.
		/// \return TRUE if successful, FALSE otherwise
		bool ImportGLTFScene(
							const char* filename,
							const char* name_prefix,
							const unsigned int scene_index,
							const bool import_meshes,
							const bool import_materials,
							const bool import_lights,
							const bool import_cameras,
							const bool import_normal_maps,
							const bool lowmem_textures,
							const double lights_intensity_override,
							const double directional_intensity_override,
							const double point_intensity_override,
							const double spot_intensity_override,
							const bool   respect_baked_occlusion = true,
							const double emissive_intensity_scale = 1.0,
							const double emissive_tint_r = 1.0,
							const double emissive_tint_g = 1.0,
							const double emissive_tint_b = 1.0
							);

		//! Creates a triangle mesh geometry from a glTF 2.0 file.  See IJob.h
		//! for the full doc; Phase 1 of glTF import only loads geometry.
		/// \return TRUE if successful, FALSE otherwise
		bool AddGLTFTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] .gltf or .glb file to load
							const unsigned int mesh_index,			///< [in] Which mesh in the file (0-based)
							const unsigned int primitive_index,		///< [in] Which primitive within the mesh (0-based)
							const bool double_sided,				///< [in] Are the triangles double sided?
							const bool face_normals,				///< [in] Use face normals rather than vertex normals
							const bool flip_v						///< [in] Flip TEXCOORD V at load
							);

		//! Creates a mesh from a .risemesh file
		/// \return TRUE if successful, FALSE otherwise
		bool AddRISEMeshTriangleMeshGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const bool load_into_memory,			///< [in] Do we load the entire file into memory before reading?
							const bool face_normals					///< [in] Use face normals rather than vertex normals
							);

		//! Creates a bezier patch geometry (analytic).  See IJob.h for details.
		/// \return TRUE if successful, FALSE otherwise
		bool AddBezierPatchGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const unsigned int max_patches,			///< [in] Maximum number of patches per accelerator leaf
							const unsigned char max_recur,			///< [in] Maximum accelerator recursion depth
							const bool use_bsp,						///< [in] Use BSP tree (true) or Octree (false) for the patch accelerator
							const bool bCenterObject				///< [in] Recenter all patch control points around the object-space origin
							);

		//! Creates a signed-distance-field (implicit) geometry from inline part
		//! lines (the normal path) or an external parts file (for very large SDFs).
		bool AddSDFGeometry(
					const char* name,						///< [in] Name of the geometry
					const char* szFileName,					///< [in] SDF parts file to load ("" / "none" = use szParts)
					const char* szParts,					///< [in] Inline newline-separated part lines ("" = use szFileName)
					const unsigned int maxSteps,			///< [in] Sphere-trace step cap (0 = default 256)
					const double surfaceEpsilonFraction,	///< [in] Surface epsilon as a fraction of the bbox diagonal (0 = auto)
					const unsigned int samplingDetail		///< [in] Tessellation cells (longest axis) for surface sampling
					);

		//! Creates a heightfield SDF geometry from a named IFunction2D (see IJob)
		bool AddSDFHeightfieldGeometry(
					const char* name,						///< [in] Name of the geometry
					const char* heightfieldFunction,		///< [in] Named IFunction2D giving f(u,v)
					const double radius,					///< [in] Radius of the disk domain, centred at the origin in local XY
					const double scale,						///< [in] World amplitude
					const unsigned int maxSteps,			///< [in] Sphere-trace step cap (0 = default 256)
					const double surfaceEpsilonFraction,	///< [in] Surface epsilon as a fraction of the bbox diagonal (0 = auto)
					const unsigned int samplingDetail		///< [in] Tessellation cells (longest axis) for surface sampling
					);


		//! Creates a general profile sweep (see IJob)
		bool AddSweepGeometry(
					const char* name,						///< [in] Name of the geometry
					const SweepDescriptor& desc				///< [in] Profile + path + taper + cap parameters
					);

		//! Creates a surface of revolution / lathe (see IJob)
		bool AddLatheGeometry(
					const char* name,						///< [in] Name of the geometry
					const LatheDescriptor& desc				///< [in] Profile + axis + sweep + resolution parameters
					);

		//! Creates a ruled / billowed skin between two rails (see IJob)
		bool AddSkinGeometry(
					const char* name,						///< [in] Name of the geometry
					const SkinDescriptor& desc				///< [in] Rails + tessellation + billow parameters
					);

		//! Creates a painter-driven hair groom on a named base geometry (see IJob)
		bool AddHairGeometry(
					const char* name,						///< [in] Name of the geometry
					const HairGroomDescriptor& desc			///< [in] Base + painters + numeric groom parameters
					);

		//! Registers an authored hair guide-strand set (see IJob)
		bool AddHairGuides(
					const char* name,						///< [in] Name of the guide set
					const HairGuidesDescriptor& desc		///< [in] The authored guide polylines
					);

		//! Creates a hair groom imported from a Cem Yuksel .hair file (see IJob)
		bool AddHairGeometryFromFile(
					const char* name,						///< [in] Name of the geometry
					const HairFileGroomDescriptor& desc		///< [in] File path + the two width multipliers
					);

		//! Creates along-path instances of a named template geometry (see IJob)
		bool AddPathInstancesGeometry(
					const char* name,						///< [in] Name of the geometry
					const char* szTemplate,					///< [in] Name of the template geometry
					const PathInstancesDescriptor& desc		///< [in] Path + pitch parameters
					);

		//! Wraps a named IFunction2D as a greyscale colour painter (see IJob)
		bool AddFunction2DColorPainter(
					const char* name,						///< [in] Name of the painter
					const char* szFunction,					///< [in] Name of the source IFunction2D
					const double scale,						///< [in] Output scale
					const double bias						///< [in] Output bias
					);

		//! Creates a flat Cartesian-grid circular disk base (see IJob)
		bool AddCartesianDiskGeometry(
					const char* name,						///< [in] Name of the geometry
					const double radius,					///< [in] Disk radius (world units)
					const int meshN							///< [in] Grid samples across the diameter
					);

		//! Creates a bilinear patch geometry
		/// \return TRUE if successful, FALSE otherwise
		bool AddBilinearPatchGeometry(
							const char* name,						///< [in] Name of the geometry
							const char* szFileName,					///< [in] Name of the file to load from
							const unsigned int max_polys,			///< [in] Maximum number of polygons in one octant node
							const unsigned char max_recur,			///< [in] Maximum depth of the octree or bsp tree
							const bool use_bsp						///< [in] Use a BSP tree rather than an Octree
							);

		//! Creates a displaced geometry wrapping a previously-registered base geometry.
		bool AddDisplacedGeometry(
							const char*         name,
							const char*         base_geometry_name,
							const unsigned int  detail,
							const char*         displacement,
							const Scalar        disp_scale,
							const bool          double_sided,
							const bool          face_normals,
					const bool          seam_fold = true );

		//! Creates a displaced geometry from EITHER an IFunction2D `displacement`
		//! or an IScalarPainter `height` (see IJob.h).  AddDisplacedGeometry
		//! forwards here with a null `height`.
		bool AddDisplacedGeometryWithHeight(
							const char*         name,
							const char*         base_geometry_name,
							const unsigned int  detail,
							const char*         displacement,
							const char*         height,
							const Scalar        disp_scale,
							const bool          double_sided,
							const bool          face_normals,
							const bool          seam_fold );

		//
		// Adds lights
		//
		// `color` is LINEAR by default; `colorspace` (null =
		// "Rec709RGB_Linear") names the interpretation.  See IJob.h's
		// "COLOUR CONVENTION (2026-09-02)" note for the history.

		//! Creates a infinite point omni light, located at the origin
		/// \return TRUE if successful, FALSE otherwise
		bool AddPointOmniLight(
			const char* name,										///< [in] Name of the light
			const double power,										///< [in] Power of the light in watts
			const double color[3],									///< [in] Color of the light, in `colorspace`
			const char* colorspace,									///< [in] Colour space of `color` (null = "Rec709RGB_Linear")
			const double pos[3],									///< [in] Position of the light
			const bool shootPhotons									///< [in] Should this light shoot photons for photon mapping?
			);

		//! Creates a infinite point spot light
		/// \return TRUE if successful, FALSE otherwise
		bool AddPointSpotLight(
			const char* name,										///< [in] Name of the light
			const double power,										///< [in] Power of the light in watts
			const double color[3],									///< [in] Color of the light, in `colorspace`
			const char* colorspace,									///< [in] Colour space of `color` (null = "Rec709RGB_Linear")
			const double foc[3],									///< [in] Point the center of the light is focussing on
			const double inner,										///< [in] Angle of the inner cone in radians
			const double outer,										///< [in] Angle of the outer cone in radians
			const double pos[3],									///< [in] Position of the light
			const bool shootPhotons									///< [in] Should this light shoot photons for photon mapping?
			);

		//! Creates the ambient light
		/// \return TRUE if successful, FALSE otherwise
		bool AddAmbientLight(
			const char* name,										///< [in] Name of the light
			const double power,										///< [in] Power of the light in watts
			const double color[3],									///< [in] Color of the light, in `colorspace`
			const char* colorspace									///< [in] Colour space of `color` (null = "Rec709RGB_Linear")
			);

		//! Adds an infinite directional light, shining in a particular direction
		/// \return TRUE if successful, FALSE otherwise
		bool AddDirectionalLight(
			const char* name,										///< [in] Name of the light
			const double power,										///< [in] Power of the light in watts
			const double color[3],									///< [in] Color of the light, in `colorspace`
			const char* colorspace,									///< [in] Colour space of `color` (null = "Rec709RGB_Linear")
			const double dir[3]										///< [in] Direction of the light
			);

		//
		// Participating media
		//

		//! Adds a homogeneous participating medium
		/// \return TRUE if successful, FALSE otherwise
		bool AddHomogeneousMedium(
			const char* name,										///< [in] Name of the medium
			const double sigma_a[3],								///< [in] Absorption coefficient (linear RGB)
			const double sigma_s[3],								///< [in] Scattering coefficient (linear RGB)
			const char* phase_type,									///< [in] Phase function type ("isotropic" or "hg")
			const double phase_g									///< [in] Asymmetry factor for HG (ignored for isotropic)
			);

		//! Adds a homogeneous participating medium with optional
		//! per-wavelength spectral coefficient curves (G1).  Not marked
		//! 'override' — Job's IJob overrides are intentionally
		//! unannotated (house style; see CLAUDE.md).
		bool AddHomogeneousMediumSpectral(
			const char* name,										///< [in] Name of the medium
			const double sigma_a[3],								///< [in] Absorption coefficient (RGB preview)
			const double sigma_s[3],								///< [in] Scattering coefficient (RGB preview)
			const double emission[3],								///< [in] Volumetric emission (RGB)
			const char* absorption_spectral,						///< [in] Name of sigma_a(lambda) IFunction1D, or null/""
			const char* scattering_spectral,						///< [in] Name of sigma_s(lambda) IFunction1D, or null/""
			const char* phase_type,									///< [in] Phase function type ("isotropic" or "hg")
			const double phase_g									///< [in] Asymmetry factor for HG (ignored for isotropic)
			);

		//! Adds a heterogeneous participating medium driven by volume data
		/// \return TRUE if successful, FALSE otherwise
		bool AddHeterogeneousMedium(
			const char* name,										///< [in] Name of the medium
			const double max_sigma_a[3],							///< [in] Max absorption coefficient (linear RGB)
			const double max_sigma_s[3],							///< [in] Max scattering coefficient (linear RGB)
			const double emission[3],								///< [in] Volumetric emission (linear RGB)
			const char* phase_type,									///< [in] Phase function type ("isotropic" or "hg")
			const double phase_g,									///< [in] Asymmetry factor for HG
			const char* szVolumeFilePattern,						///< [in] File pattern for volume slices
			const unsigned int volWidth,							///< [in] Volume width in voxels
			const unsigned int volHeight,							///< [in] Volume height in voxels
			const unsigned int volStartZ,							///< [in] Starting z slice index
			const unsigned int volEndZ,								///< [in] Ending z slice index
			const char accessor,									///< [in] Volume accessor type: 'n', 't', or 'c'
			const double bboxMin[3],								///< [in] World-space AABB minimum corner
			const double bboxMax[3]									///< [in] World-space AABB maximum corner
			);

		//! Adds a heterogeneous participating medium driven by a painter
		/// \return TRUE if successful, FALSE otherwise
		bool AddPainterHeterogeneousMedium(
			const char* name,										///< [in] Name of the medium
			const double max_sigma_a[3],							///< [in] Max absorption coefficient (linear RGB)
			const double max_sigma_s[3],							///< [in] Max scattering coefficient (linear RGB)
			const double emission[3],								///< [in] Volumetric emission (linear RGB)
			const char* phase_type,									///< [in] Phase function type ("isotropic" or "hg")
			const double phase_g,									///< [in] Asymmetry factor for HG
			const char* density_painter,							///< [in] Name of the painter to use for density
			const unsigned int virtualResolution,					///< [in] Virtual grid resolution per axis
			const char colorToScalar,								///< [in] Color-to-scalar mode: 'l', 'm', or 'r'
			const double bboxMin[3],								///< [in] World-space AABB minimum corner
			const double bboxMax[3]									///< [in] World-space AABB maximum corner
			);

		bool AddMultichannelHeterogeneousMedium(
			const char* name,
			const char* carbon_painter,
			const char* temperature_painter,
			const unsigned int bake_width,
			const unsigned int bake_height,
			const unsigned int bake_depth,
			const double bboxMin[3],
			const double bboxMax[3],
			const double scene_unit_meters,
			const double soot_em,
			const double soot_density,
			const double soot_albedo_hot,
			const double soot_g_hot,
			const double smoke_km_carbon,
			const double smoke_n_carbon,
			const double smoke_albedo_carbon,
			const double smoke_g_carbon
			);

		bool AddMultichannelHeterogeneousMediumWithCondensed(
			const char* name,
			const char* carbon_painter,
			const char* temperature_painter,
			const char* condensed_painter,
			const unsigned int bake_width,
			const unsigned int bake_height,
			const unsigned int bake_depth,
			const double bboxMin[3],
			const double bboxMax[3],
			const double scene_unit_meters,
			const double soot_em,
			const double soot_density,
			const double soot_albedo_hot,
			const double soot_g_hot,
			const double smoke_km_carbon,
			const double smoke_n_carbon,
			const double smoke_albedo_carbon,
			const double smoke_g_carbon,
			const double smoke_km_cond,
			const double smoke_n_cond,
			const double smoke_albedo_cond,
			const double smoke_g_cond
			);

		bool AddMultichannelHeterogeneousMediumWithChem(
			const char* name,
			const char* carbon_painter,
			const char* temperature_painter,
			const char* condensed_painter,
			const char* chem_ch_painter,
			const char* chem_c2_painter,
			const char* chem_co2_painter,
			const char* chem_spd_ch,
			const char* chem_spd_c2,
			const char* chem_spd_co2,
			const double chem_interval_ch[2],
			const double chem_interval_c2[2],
			const double chem_interval_co2[2],
			const unsigned int bake_width,
			const unsigned int bake_height,
			const unsigned int bake_depth,
			const double bboxMin[3],
			const double bboxMax[3],
			const double scene_unit_meters,
			const double soot_em,
			const double soot_density,
			const double soot_albedo_hot,
			const double soot_g_hot,
			const double smoke_km_carbon,
			const double smoke_n_carbon,
			const double smoke_albedo_carbon,
			const double smoke_g_carbon,
			const double smoke_km_cond,
			const double smoke_n_cond,
			const double smoke_albedo_cond,
			const double smoke_g_cond
			);

		bool AddMultichannelHeterogeneousMediumWithPreset(
			const char* name,
			const char* carbon_painter,
			const char* temperature_painter,
			const char* condensed_painter,
			const char* chem_ch_painter,
			const char* chem_c2_painter,
			const char* chem_co2_painter,
			const char* chem_spd_ch,
			const char* chem_spd_c2,
			const char* chem_spd_co2,
			const double chem_interval_ch[2],
			const double chem_interval_c2[2],
			const double chem_interval_co2[2],
			const unsigned int bake_width,
			const unsigned int bake_height,
			const unsigned int bake_depth,
			const double bboxMin[3],
			const double bboxMax[3],
			const double scene_unit_meters,
			const char* optical_record
			);
		bool AddFireMedium( const char* name, const char* sequence_manifest );
		bool AddFireMediumBound(
			const char* name, const char* sequence_manifest,
			const char* channel_carbon, const char* channel_temperature,
			const char* channel_condensed, const char* channel_reaction,
			const char* channel_chem_ch, const char* channel_chem_c2,
			const char* channel_chem_co2, const char* channel_velocity,
			bool chem_model_none );
		bool AddFireMediumBoundV2(
			const char* name, const char* sequence_manifest,
			const FireMediumV2Options& options );
		bool AddFireMediumBoundImpl(
			const char* name, const char* sequence_manifest,
			const char* channel_carbon, const char* channel_temperature,
			const char* channel_condensed, const char* channel_reaction,
			const char* channel_chem_ch, const char* channel_chem_c2,
			const char* channel_chem_co2, const char* channel_velocity,
			bool chem_model_none, MultichannelHeterogeneousMedium* rebindTarget, bool mutationAlreadyLocked = false,
			const char* channel_steam = nullptr, bool isV2 = false, double thermalCutoffKelvin = 0.0,
			double chemScale = 1.0 );
		std::string SimulationSourceDiskRevision() const;
		bool RefreshFireSources(bool& changed,std::string& error);
		bool SetFireFidelityMode( const char* mode );

		//! Simulation M3b: a deforming triangle mesh read from a simulation
		//! cache's mesh.v1 output (see IJob::AddSimulatedMeshGeometry).
		bool AddSimulatedMeshGeometry(
			const char* name, const char* cache, const char* output,
			const double time_offset, const double time_scale,
			const char* end_policy, const char* missing_frame, const char* fidelity,
			const bool motion_blur, const bool face_normals, const bool double_sided );

		// Simulation M4 (see IJob.h).
		bool AddSimulation( const SimulationDescriptor& desc );
		bool RemoveSimulation( const char* name );
		void EnumerateSimulationNames( IEnumCallback<const char*>& cb ) const;
		bool AddSimulatedMeshGeometryFromSimulation(
			const char* name, const char* simulation, const char* output,
			const double time_offset, const double time_scale,
			const char* end_policy, const char* missing_frame, const char* fidelity,
			const bool motion_blur, const bool face_normals, const bool double_sided );
		bool SetSimulationSceneDirectory( const char* directory );
		bool AddFireMediumFromSimulation(
			const char* name, const char* source,
			const char* channel_carbon, const char* channel_temperature,
			const char* channel_condensed, const char* channel_reaction,
			const char* channel_chem_ch, const char* channel_chem_c2,
			const char* channel_chem_co2, const char* channel_velocity,
			bool chem_model_none );
		bool AddFireMediumFromSimulationV2(
			const char* name, const char* source,
			const FireMediumV2Options& options );
		bool AddFireMediumFromSimulationImpl(
			const char* name, const char* source,
			const char* channel_carbon, const char* channel_temperature,
			const char* channel_condensed, const char* channel_reaction,
			const char* channel_chem_ch, const char* channel_chem_c2,
			const char* channel_chem_co2, const char* channel_velocity,
			bool chem_model_none,
			const char* channel_steam, bool isV2, double thermalCutoffKelvin, double chemScale = 1.0 );

		//! Simulation M6: an object follows a body of a transform.v1 output
		//! (IJob::SetObjectTransformSource).
		//! Preflight the source and derived timelines of an incremental edit.
		//! Invoke commit (if set) only after all in-place repoints succeeded.
		bool PrepareTransformSourceEdit( const Cst::Document& doc, int index, const IAsciiChunkParser& parser, const ParseStateBag& bag,
			std::function<void()>& commit );
		bool SetObjectTransformSource( const char* object, const char* source );

		//! Re-derives the keyframes of every transform_source object whose
		//! simulation cache changed since they were derived (a bake that
		//! completed or advanced, a new epoch, or a cache that went away: the
		//! body then returns to its authored pose), through the code path scene
		//! load uses.  `changed` is set when any object's keys were replaced;
		//! the caller then re-poses the scene at its current time
		//! (IScene::SetSceneTimeForPreview), parked.  Caller holds the scene
		//! stable.  False with `error` when a re-derive failed.
		bool RefreshTransformSources( bool& changed, std::string& error );

		//! A live in-process run of `simulation` (a transform.v1 producer, e.g.
		//! rigid.bodies) drives the transform_source objects that follow it:
		//! until cleared (an empty provider), their keys are derived from the
		//! provider's current publication instead of the cache on disk, and
		//! RefreshTransformSources re-derives them as frames land.  The
		//! provider is called under the scene lock and must be cheap and
		//! thread-safe.  Takes effect at the next RefreshTransformSources.
		typedef std::function<std::shared_ptr<const Simulation::IReadOnlyCacheSnapshot>()> LiveSnapshotProvider;
		void SetLiveTransformProvider( const std::string& simulation, LiveSnapshotProvider provider );
		bool HasLiveTransformSources() const { LiveReadProbe::Note( this, "HasLiveTransformSources" ); return !liveTransformProviders.empty(); }
		//! The transform_source objects that follow `simulation` (declaration order is not kept: by name).
		std::vector<std::string> TransformSourceObjectsOf( const std::string& simulation ) const;

		//! M7 prerequisites: simulated_points_geometry (IJob::AddSimulatedPointsGeometry).
		bool AddSimulatedPointsGeometry(
			const char* name, const char* cache, const char* source, const char* output,
			const double time_offset, const double time_scale,
			const char* end_policy, const char* missing_frame, const char* fidelity,
			const bool motion_blur, const double radius, const double radius_scale,
			const char* color_attribute );

		bool AddSimulatedGridScalarPainter(const char* name, const char* cache,
			const SimulatedGridScalarPainterOptions& options);
		bool AddSimulatedGridScalarPainterFromSimulation(const char* name, const char* source,
			const SimulatedGridScalarPainterOptions& options);
		bool AddSimulatedGridScalarPainterImpl(const char* name, const char* cache,
			const char* source, const SimulatedGridScalarPainterOptions& options);
		bool RefreshGridSources(bool& changed, std::string& error);
		bool RefreshDynamicFireMedia(std::string& error, std::function<void()>* rollback = nullptr);
		bool HasTimeVaryingAssets();
		bool RefreshPointsSources(bool& changed, std::string& error);
		bool AddSimulatedPointsGeometryImpl(
			const char* name, const char* cache, const char* source, const char* output,
			double time_offset, double time_scale, const char* end_policy,
			const char* missing_frame, const char* fidelity, bool motion_blur,
			double radius, double radius_scale, const char* color_attribute,
			const SimulatedPointsGeometryV2Options* areaOptions);
		bool AddSimulatedPointsGeometryV2(const char* name, const char* cache, const SimulatedPointsGeometryV2Options& options);
		bool AddSimulatedPointsGeometryFromSimulationV2(const char* name, const char* source, const SimulatedPointsGeometryV2Options& options);

		//! Adds a unit-transmission medium boundary distinct from "none".
		//! Appended beside IJob's corresponding ABI-tail extension.
		/// \return TRUE if successful, FALSE otherwise
		bool AddNullBoundaryMaterial(
			const char* name					///< [in] Name of the material
			);

		//! Sets the scene's global participating medium
		/// \return TRUE if successful, FALSE otherwise
		bool SetGlobalMedium(
			const char* name										///< [in] Name of a previously added medium
			);

		//! Assigns an interior participating medium to an object
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectInteriorMedium(
			const char* object_name,								///< [in] Name of the object
			const char* medium_name									///< [in] Name of the medium
			);

		//! Look up a registered medium by name; see IJob.h.
		const IMedium* GetMedium(
			const char* name
			) const;

		bool ForTest_SetFireEffectiveAbsorptionAblation(
			const char* name,
			const unsigned int ablation );
		bool ForTest_SetBlockFireDerivedRebuild(
			const char* name,
			const bool block );

		//! Enumerate registered medium names; see IJob.h.
		void EnumerateMediumNames(
			IEnumCallback<const char*>& cb
			) const;

		//! Enumerate registered `hair_guides` set names; see IJob.h.
		//! (Declared here beside its `mediaMap` twin even though IJob's own
		//! declaration is at that interface's append-only tail.)
		void EnumerateHairGuideNames(
			IEnumCallback<const char*>& cb
			) const;

		//! Return a registered geometry by name; see IJob.h.
		const IGeometry* GetGeometry(
			const char* name
			) const;

		//! Enumerate registered geometry names; see IJob.h.
		void EnumerateGeometryNames(
			IEnumCallback<const char*>& cb
			) const;

		//! True if the named material was registered via a composing
		//! factory; see IJob.h.
		bool IsMaterialComposed(
			const char* name
			) const;


		//
		// Adds modifiers
		//

		//! Creates a bump map -- LEGACY SHIM (docs/RELIEF_MODIFIER_DESIGN.md 7.5);
		//! the `bumpmap_modifier` chunk and the `BumpMap` class were REMOVED
		//! 2026-09-06.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddBumpMapModifier(
			const char* name,										///< [in] Name of the modifiers
			const char* func,										///< [in] The function to use as the bump generator
			const double scale,										///< [in] Factor to scale values by
			const double window										///< [in] Size of the window
			);

		//! Creates a tangent-space normal-map modifier.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddNormalMapModifier(
			const char* name,										///< [in] Name of the modifier
			const char* painter,									///< [in] Linear-RGB normal-map painter
			const double scale										///< [in] glTF normalTexture.scale
			);

		//! Creates a discrete-facet glint modifier.  See IJob.h for the doc.
		//! (Overrides the IJob virtual; unmarked to match this file's
		//! no-`override` style.)
		/// \return TRUE if successful, FALSE otherwise
		bool AddGlintModifier(
			const char* name,										///< [in] Name of the modifier
			const double density,									///< [in] cells per object-space unit; <= 0 inert
			const double coverage,									///< [in] per-cell facet existence probability [0,1]
			const double fill,										///< [in] facet disc radius fraction of the half-cell (0,1]; <= 0 inert
			const double spread,									///< [in] facet tilt Rayleigh scale in DEGREES; <= 0 inert
			const double scale[3],									///< [in] anisotropic cell stretch
			const double shift[3],									///< [in] cell-space offset
			const unsigned int seed									///< [in] hash seed
			);

		//! Creates a painter-driven micro-relief modifier.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddReliefModifier(
			const char* name,										///< [in] Name of the modifier
			const char* height,										///< [in] Height field (scalar_painter name or inline numeric)
			const double scale,										///< [in] Amplitude
			const char* domain,										///< [in] "surface" (default) or "uv"
			const double step										///< [in] Central-difference half-step; <= 0 = auto
			);

		//! Creates a painter-driven micro-relief modifier with the optional
		//! slope clamp.  `AddReliefModifier` above forwards here with
		//! `maxSlope` 0.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddReliefModifierEx(
			const char* name,										///< [in] Name of the modifier
			const char* height,										///< [in] Height field (scalar_painter name or inline numeric)
			const double scale,										///< [in] Amplitude
			const char* domain,										///< [in] "surface" (default) or "uv"
			const double step,										///< [in] Central-difference half-step; <= 0 = auto
			const double maxSlope									///< [in] Tilt bound as a slope; 0 = unclamped, negative refused
			);

		//! Adds an atan2-combinator scalar painter.  See IJob.h for the DL-17 doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddAtan2ScalarPainter(
			const char* name,										///< [in] Name of the new scalar painter
			const char* y,											///< [in] Name of a registered IScalarPainter (Y operand)
			const char* x,											///< [in] Name of a registered IScalarPainter (X operand)
			const double offset									///< [in] Additive constant in radians
			);

		//! Creates an ordered composition of previously-registered modifiers.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddModifierStack(
			const char* name,										///< [in] Name of the modifier stack
			const char** modifierNames,								///< [in] Names of the member modifiers, in authored (application) order
			const unsigned int count								///< [in] Number of members; 0 is rejected
			);

		//! Creates a weighted blend of two previously-registered modifiers.  See IJob.h for the doc.
		/// \return TRUE if successful, FALSE otherwise
		bool AddBlendedModifier(
			const char* name,										///< [in] Name of the blended modifier
			const char* modAName,									///< [in] Modifier at weight 0 (null/empty/"none" = unperturbed normal)
			const char* modBName,									///< [in] Modifier at weight 1 (null/empty/"none" = unperturbed normal)
			const char* weight										///< [in] Blend weight scalar painter name or inline float literal
			);

		//! Sets the planar near-clip distance (in scene units; 0 disables) on a named or active camera.
		/// \return TRUE if successful, FALSE otherwise
		bool SetCameraNearClip(
			const char* name,										///< [in] Camera name, or null/empty for active camera
			const double nearClip									///< [in] Near-clip distance in scene units (>= 0)
			);

		//
		// Adds functions
		//

		//! Adds a piecewise linear function
		bool AddPiecewiseLinearFunction(
			const char* name,										///< [in] Name of the function
			const double x[],										///< [in] X values of the function
			const double y[],										///< [in] Y values of the function
			const unsigned int num,									///< [in] Number of control points in the x and y arrays
			const bool bUseLUTs,									///< [in] Should the function use lookup tables
			const unsigned int lutsize								///< [in] Size of the lookup table
			);

		//! Adds a 2D piecewise linear function built up of other functions
		bool AddPiecewiseLinearFunction2D(
			const char* name,										///< [in] Name of the function
			const double x[],										///< [in] X values of the function
			char** y,												///< [in] Y values which is the name of other function1Ds
			const unsigned int num									///< [in] Number of control points in the x and y arrays
			);


		//
		// Adds Objects
		//

		//! Adds an object
		/// \return TRUE if successful, FALSE otherwise
		bool AddObject(
			const char* name,										///< [in] Name of the object
			const char* geom,										///< [in] Name of the geometry for the object
			const char* material,									///< [in] Name of the material
			const char* modifier,									///< [in] Name of the modifier
			const char* shader,										///< [in] Name of the shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Per-object radiance map (IBL); `isBackground` ignored here
			const double pos[3],									///< [in] Position of the object
			const double orient[3],									///< [in] Orientation of the object
			const double scale[3],									///< [in] Object scaling
			const bool bCastsShadows,								///< [in] Does the object cast shadows?
			const bool bReceivesShadows								///< [in] Does the object receive shadows?
		);

		bool AddObjectMatrix(
			const char* name,
			const char* geom,
			const char* material,
			const char* modifier,
			const char* shader,
			const RadianceMapConfig& radianceMapConfig,
			const double matrix[16],
			const bool bCastsShadows,
			const bool bReceivesShadows
		);

		//! Creates a CSG object
		/// \return TRUE if successful, FALSE otherwise
		bool AddCSGObject(
			const char* name,										///< [in] Name of the object
			const char* objA,										///< [in] Name of the first object
			const char* objB,										///< [in] Name of the second object
			const char op,											///< [in] CSG operation
																	///< 0 -> Union
																	///< 1 -> Intersection
																	///< 2 -> A-B
																	///< 3 -> B-A
			const char* material,									///< [in] Name of the material
			const char* modifier,									///< [in] Name of the modifier
			const char* shader,										///< [in] Name of the shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Per-object radiance map (IBL); `isBackground` ignored here
			const double pos[3],									///< [in] Position of the object
			const double orient[3],									///< [in] Orientation of the object
			const bool bCastsShadows,								///< [in] Does the object cast shadows?
			const bool bReceivesShadows,							///< [in] Does the object receive shadows?
			const bool bAllowTransformedOperands					///< [in] Acknowledges an intentional operand-rebase; suppresses the
																	///<      operand-rebase advisory
			);

		//
		// Adds ShaderOps
		//
		bool AddReflectionShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddRefractionShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddEmissionShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddDirectLightingShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const char* bsdf										///< [in] BSDF to use when computing radiance (overrides object BSDF)
			);

		bool AddCausticPelPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddCausticSpectralPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddGlobalPelPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddGlobalSpectralPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddTranslucentPelPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddShadowPhotonMapShaderOp(
			const char* name										///< [in] Name of the shaderop
			);

		bool AddDistributionTracingShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const unsigned int samples,								///< [in] Number of sample to use in distribution
			const bool irradiancecaching,							///< [in] Should irradiance caching be used if available?
			const bool forcecheckemitters,							///< [in] Force rays allowing to hit emitters even though the material may have a BRDF
			const bool reflections,									///< [in] Should reflections be traced?
			const bool refractions,									///< [in] Should refractions be traced?
			const bool diffuse,										///< [in] Should diffuse rays be traced?
			const bool translucents									///< [in] Should translucent rays be traced?
			);

		bool AddFinalGatherShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const unsigned int numtheta,							///< [in] Number of samples in the theta direction
			const unsigned int numphi,								///< [in] Number of samples in the phi direction
			const bool cachegradients,								///< [in] Should cache gradients be used in the irradiance cache?
			const unsigned int min_effective_contributors,			///< [in] Minimum effective contributors required for interpolation
			const double high_variation_reuse_scale,				///< [in] Minimum reuse scale for bright high-variation cache records
			const bool cache										///< [in] Should the rasterizer state cache be used?
			);

		bool AddPathTracingShaderOp(
			const char* name,
			const bool smsEnabled,
			const unsigned int smsMaxIterations,
			const double smsThreshold,
			const unsigned int smsMaxChainDepth,
			const bool smsBiased
			);

		bool AddSMSShaderOp(
			const char* name,
			const unsigned int maxIterations,
			const double threshold,
			const unsigned int maxChainDepth,
			const bool biased
			);

		bool AddAmbientOcclusionShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const unsigned int numtheta,							///< [in] Number of samples in the theta direction
			const unsigned int numphi,								///< [in] Number of samples in the phi direction
			const bool multiplybrdf,								///< [in] Should individual samples be multiplied by the BRDF ?
			const bool irradiance_cache								///< [in] Should the irradiance state cache be used?
			);

		bool AddSimpleSubSurfaceScatteringShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const unsigned int numPoints,							///< [in] Number of points to use in sampling
			const double error,										///< [in] Error tolerance for bounding the number of point samples
			const unsigned int maxPointsPerNode,					///< [in] Maximum number of points / octree node
			const unsigned char maxDepth,							///< [in] Maximum depth of the octree
			const double irrad_scale,								///< [in] Irradiance scale factor
			const double geometric_scale,							///< [in] Geometric scale factor
			const bool multiplyBSDF,								///< [in] Should the BSDF be evaluated at the point of exitance?
			const bool regenerate,									///< [in] Regenerate the point set on reset calls?
			const char* shader,										///< [in] Shader to use for irradiance calculations
			const bool cache,										///< [in] Should the rasterizer state cache be used?
			const bool low_discrepancy,								///< [in] Should use a low discrepancy sequence during sample point generation?
			const double extinction[3]								///< [in] Extinction in mm^-1
			);

		bool AddDiffusionApproximationSubSurfaceScatteringShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const unsigned int numPoints,							///< [in] Number of points to use in sampling
			const double error,										///< [in] Error tolerance for bounding the number of point samples
			const unsigned int maxPointsPerNode,					///< [in] Maximum number of points / octree node
			const unsigned char maxDepth,							///< [in] Maximum depth of the octree
			const double irrad_scale,								///< [in] Irradiance scale factor
			const double geometric_scale,							///< [in] Geometric scale factor
			const bool multiplyBSDF,								///< [in] Should the BSDF be evaluated at the point of exitance?
			const bool regenerate,									///< [in] Regenerate the point set on reset calls?
			const char* shader,										///< [in] Shader to use for irradiance calculations
			const bool cache,										///< [in] Should the rasterizer state cache be used?
			const bool low_discrepancy,								///< [in] Should use a low discrepancy sequence during sample point generation?
			const double scattering[3],								///< [in] Scattering coefficient in mm^-1
			const double absorption[3],								///< [in] Absorption coefficient in mm^-1
			const double ior,										///< [in] Index of refraction ratio
			const double g											///< [in] Scattering asymmetry
			);

		bool AddDonnerJensenSkinSSSShaderOp(
			const char* name,
			const unsigned int numPoints,
			const double error,
			const unsigned int maxPointsPerNode,
			const unsigned char maxDepth,
			const double irrad_scale,
			const char* shader,
			const bool cache,
			const double melanin_fraction,
			const double melanin_blend,
			const double hemoglobin_epidermis,
			const double carotene_fraction,
			const double hemoglobin_dermis,
			const double epidermis_thickness,
			const double ior_epidermis,
			const double ior_dermis,
			const double blood_oxygenation,
			const char* melanin_fraction_offset,
			const char* hemoglobin_epidermis_offset,
			const char* hemoglobin_dermis_offset
			);

		bool AddAreaLightShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const double width,										///< [in] Width of the light source
			const double height,									///< [in] Height of the light source
			const double location[3],								///< [in] Where is the light source located
			const double dir[3],									///< [in] What is the light source focussed on
			const unsigned int samples,								///< [in] Number of samples to take
			const char* emm,										///< [in] Emission painter of this light
			const double power,										///< [in] Power scale
			const char* N,											///< [in] Phong factor for focussing the light
			const double hotSpot,									///< [in] Angle in radians of the light's hot spot
			const bool cache										///< [in] Should the rasterizer state cache be used?
			);

		bool AddTransparencyShaderOp(
			const char* name,										///< [in] Name of the shaderop
			const char* transparency,								///< [in] Transparency painter
			const bool one_sided									///< [in] One sided transparency only (ignore backfaces)
			);

		bool AddAlphaTestShaderOp(
			const char* name,
			const char* alpha_painter,
			const double cutoff
			);


		//
		// Adds Shaders
		//
		bool AddStandardShader(
			const char* name,										///< [in] Name of the shader
			const unsigned int count,								///< [in] Number of shaderops
			const char** shaderops									///< [in] All of the shaderops
			);

		bool AddAdvancedShader(
			const char* name,										///< [in] Name of the shader
			const unsigned int count,								///< [in] Number of shaderops
			const char** shaderops,									///< [in] All of the shaderops
			const unsigned int* mindepths,							///< [in] All of the minimum depths for the shaderops
			const unsigned int* maxdepths,							///< [in] All of the maximum depths for the shaderops
			const char* operations									///< [in] All the operations for the shaderops
			);

		bool AddDirectVolumeRenderingShader(
			const char* name,										///< [in] Name of the shader
			const char* szVolumeFilePattern,						///< [in] File pattern for volume data
			const unsigned int width,								///< [in] Width of the volume
			const unsigned int height,								///< [in] Height of the volume
			const unsigned int startz,								///< [in] Starting z value for volume data
			const unsigned int endz,								///< [in] Ending z value for the volume data
			const char accessor,									///< [in] Type of volume accessor
			const char gradient,									///< [in] Type of gradient estimator to use
			const char composite,									///< [in] Type of composite operation to use
			const double dThresholdStart,							///< [in] Start of ISO threshold value (for ISO renderings only)
			const double dThresholdEnd,								///< [in] End of ISO threshold value (for ISO renderings only)
			const char sampler,										///< [in] Type of sampler to use
			const unsigned int samples,								///< [in] Number of samples along the ray to take
			const char* transfer_red,								///< [in] Name of the transfer function for the red channel
			const char* transfer_green,								///< [in] Name of the transfer function for the green channel
			const char* transfer_blue,								///< [in] Name of the transfer function for the blue channel
			const char* transfer_alpha,								///< [in] Name of the transfer function for the alpha channel
			const char* iso_shader									///< [in] Shader to use for ISO surface rendering (optional)
			);

		bool AddSpectralDirectVolumeRenderingShader(
			const char* name,										///< [in] Name of the shader
			const char* szVolumeFilePattern,						///< [in] File pattern for volume data
			const unsigned int width,								///< [in] Width of the volume
			const unsigned int height,								///< [in] Height of the volume
			const unsigned int startz,								///< [in] Starting z value for volume data
			const unsigned int endz,								///< [in] Ending z value for the volume data
			const char accessor,									///< [in] Type of volume accessor
			const char gradient,									///< [in] Type of gradient estimator to use
			const char composite,									///< [in] Type of composite operation to use
			const double dThresholdStart,							///< [in] Start of ISO threshold value (for ISO renderings only)
			const double dThresholdEnd,								///< [in] End of ISO threshold value (for ISO renderings only)
			const char sampler,										///< [in] Type of sampler to use
			const unsigned int samples,								///< [in] Number of samples along the ray to take
			const char* transfer_alpha,								///< [in] Name of the transfer function for the alpha channel
			const char* transfer_spectral,							///< [in] Name of the 2D spectral transfer function
			const char* iso_shader									///< [in] Shader to use for ISO surface rendering (optional)
			);

		//
		// Sets Rasterization parameters
		//

		//! Sets the rasterizer type to be pixel based PEL
		bool SetPixelBasedPelRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int numLumSamples,						///< [in] Number of samples / luminaire
			const unsigned int maxRecur,							///< [in] Maximum recursion level
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const char* luminarySampler,							///< [in] Type of sampling to use for luminaries
			const double luminarySamplerParam,						///< [in] Parameter for the luminary sampler
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PathGuidingConfig& guidingConfig,					///< [in] Path guiding configuration
			const AdaptiveSamplingConfig& adaptiveConfig,			///< [in] Adaptive sampling configuration
			const StabilityConfig& stabilityConfig,					///< [in] Production stability controls
			const ProgressiveConfig& progressiveConfig				///< [in] Progressive multi-pass rendering configuration
			);

		//! Sets the rasterizer type to be pixel based spectral integrating
		bool SetPixelBasedSpectralIntegratingRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int numLumSamples,						///< [in] Number of samples / luminaire
			const SpectralConfig& spectralConfig,					///< [in] Spectral wavelength range, bins, and sampling strategy
			const unsigned int maxRecur,							///< [in] Maximum recursion level
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const char* luminarySampler,							///< [in] Type of sampling to use for luminaries
			const double luminarySamplerParam,						///< [in] Parameter for the luminary sampler
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const bool bIntegrateRGB,								///< [in] Should we use the CIE XYZ spd functions or will they be specified now?
			const unsigned int numSPDvalues,						///< [in] Number of values in the RGB SPD arrays
			const double rgb_spd_frequencies[],						///< [in] Array that contains the RGB SPD frequencies
			const double rgb_spd_r[],								///< [in] Array that contains the RGB SPD amplitudes for red
			const double rgb_spd_g[],								///< [in] Array that contains the RGB SPD amplitudes for green
			const double rgb_spd_b[],								///< [in] Array that contains the RGB SPD amplitudes for blue
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const StabilityConfig& stabilityConfig					///< [in] Production stability controls
			);

		//! Sets the rasterizer type to be Pel (RGB) BDPT
		bool SetBDPTPelRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PathGuidingConfig& guidingConfig,					///< [in] Path guiding configuration
			const AdaptiveSamplingConfig& adaptiveConfig,			///< [in] Adaptive sampling configuration
			const StabilityConfig& stabilityConfig,					///< [in] Production stability controls
			const ProgressiveConfig& progressiveConfig				///< [in] Progressive multi-pass rendering configuration
			);

		//! Sets the rasterizer type to be Pel (RGB) Vertex Connection and Merging
		bool SetVCMPelRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const double mergeRadius,								///< [in] Photon merge radius (0 => scene-auto fallback)
			const bool enableVC,									///< [in] Enable vertex connection strategies
			const bool enableVM,									///< [in] Enable vertex merging strategy
			const bool oidnDenoise,									///< [in] Enable OIDN denoising
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PathGuidingConfig& guidingConfig,					///< [in] Path guiding configuration
			const AdaptiveSamplingConfig& adaptiveConfig,			///< [in] Adaptive sampling configuration
			const StabilityConfig& stabilityConfig,					///< [in] Production stability controls
			const ProgressiveConfig& progressiveConfig				///< [in] Progressive multi-pass rendering configuration
			);

		//! Sets the rasterizer type to be spectral Vertex Connection and Merging
		bool SetVCMSpectralRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const SpectralConfig& spectralConfig,					///< [in] Spectral wavelength range, bins, and sampling strategy
			const double mergeRadius,								///< [in] Photon merge radius (0 => scene-auto fallback)
			const bool enableVC,									///< [in] Enable vertex connection strategies
			const bool enableVM,									///< [in] Enable vertex merging strategy
			const bool oidnDenoise,									///< [in] Enable OIDN denoising
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PathGuidingConfig& guidingConfig,					///< [in] Path guiding configuration
			const AdaptiveSamplingConfig& adaptiveConfig,			///< [in] Adaptive sampling configuration
			const StabilityConfig& stabilityConfig,					///< [in] Production stability controls
			const ProgressiveConfig& progressiveConfig				///< [in] Progressive multi-pass rendering configuration
			);

		//! Sets the rasterizer type to be spectral BDPT
		bool SetBDPTSpectralRasterizer(
			const unsigned int numPixelSamples,						///< [in] Number of samples / pixel
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const char* shader,										///< [in] The default shader
			const RadianceMapConfig& radianceMapConfig,				///< [in] Global radiance map (IBL) configuration
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const SpectralConfig& spectralConfig,					///< [in] Spectral wavelength range, bins, and sampling strategy
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PathGuidingConfig& guidingConfig,					///< [in] Path guiding configuration
			const AdaptiveSamplingConfig& adaptiveConfig,			///< [in] Adaptive sampling configuration
			const StabilityConfig& stabilityConfig,					///< [in] Production stability controls
			const ProgressiveConfig& progressiveConfig				///< [in] Progressive multi-pass rendering configuration
			);

		// Auto-routing integrator dispatcher (auto_rasterizer).  No
		// `override` keyword: Job declares ~150 IJob overrides without it
		// and adding it here would wake -Winconsistent-missing-override
		// (see feedback_override_keyword_in_job memory).
		bool SetAutoRasterizer(
			const AutoIntegratorChoice integrator,
			const unsigned int numPixelSamples,
			const char* shader,
			const RadianceMapConfig& radianceMapConfig,
			const PixelFilterConfig& pixelFilterConfig,
			const bool bShowLuminaires,
			const bool oidnDenoise,
			const OidnQuality oidnQuality,
			const OidnDevice oidnDevice,
			const OidnPrefilter oidnPrefilter,
			const PathGuidingConfig& guidingConfig,
			const AdaptiveSamplingConfig& adaptiveConfig,
			const StabilityConfig& stabilityConfig,
			const ProgressiveConfig& progressiveConfig,
			const bool probeEnabled
			);

		// Spectral sibling of SetAutoRasterizer (auto_spectral_rasterizer).
		// No `override` keyword for the same reason (see above / the
		// feedback_override_keyword_in_job memory).
		bool SetAutoSpectralRasterizer(
			const AutoIntegratorChoice integrator,
			const unsigned int numPixelSamples,
			const char* shader,
			const RadianceMapConfig& radianceMapConfig,
			const PixelFilterConfig& pixelFilterConfig,
			const bool bShowLuminaires,
			const SpectralConfig& spectralConfig,
			const bool oidnDenoise,
			const OidnQuality oidnQuality,
			const OidnDevice oidnDevice,
			const OidnPrefilter oidnPrefilter,
			const AdaptiveSamplingConfig& adaptiveConfig,
			const StabilityConfig& stabilityConfig,
			const ProgressiveConfig& progressiveConfig,
			const bool probeEnabled
			);

		bool SetPathTracingPelRasterizer(
			const unsigned int numPixelSamples,
			const char* shader,
			const RadianceMapConfig& radianceMapConfig,
			const PixelFilterConfig& pixelFilterConfig,
			const bool bShowLuminaires,
			const SMSConfig& smsConfig,
			const bool oidnDenoise,
			const OidnQuality oidnQuality,
			const OidnDevice oidnDevice,
			const OidnPrefilter oidnPrefilter,
			const PathGuidingConfig& guidingConfig,
			const AdaptiveSamplingConfig& adaptiveConfig,
			const StabilityConfig& stabilityConfig,
			const ProgressiveConfig& progressiveConfig
			);

		//! Installs a dedicated raw radiometric fixed-wavelength hyperspectral rasterizer.
		bool SetHyperspectralRadiometricRasterizer(
			const HyperspectralRadiometricConfig& config
			);

		bool SetAnimationTemporalOptions(
			const AnimationTemporalConfig& config
			);

		bool SetPathTracingSpectralRasterizer(
			const unsigned int numPixelSamples,
			const char* shader,
			const RadianceMapConfig& radianceMapConfig,
			const PixelFilterConfig& pixelFilterConfig,
			const bool bShowLuminaires,
			const SpectralConfig& spectralConfig,
			const SMSConfig& smsConfig,
			const bool oidnDenoise,
			const OidnQuality oidnQuality,
			const OidnDevice oidnDevice,
			const OidnPrefilter oidnPrefilter,
			const AdaptiveSamplingConfig& adaptiveConfig,
			const StabilityConfig& stabilityConfig,
			const ProgressiveConfig& progressiveConfig
			);

		// Unhide the legacy (pre-filter) IJob overloads so external code
		// that holds a concrete Job* or Job& can still call them.
		// Without these using-declarations, declaring the filter-aware
		// overrides below would HIDE the legacy overloads inherited
		// from IJob — so `job->SetMLTRasterizer(legacy_args)` on a
		// Job* would fail to compile even though the inline wrapper
		// exists in IJob.  The `using` brings the base-class overloads
		// into Job's scope, restoring overload resolution.
		using IJob::AddDielectricMaterial;
		using IJob::SetMLTRasterizer;
		using IJob::SetMLTSpectralRasterizer;

		bool SetMLTRasterizer(
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const unsigned int nBootstrap,							///< [in] Number of bootstrap samples
			const unsigned int nChains,								///< [in] Number of Markov chains
			const unsigned int nMutationsPerPixel,					///< [in] Mutations per pixel budget
			const double largeStepProb,								///< [in] Large step probability
			const char* shader,										///< [in] The default shader
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const StabilityConfig& stabilityConfig					///< [in] Production stability controls
			);

		bool SetMLTSpectralRasterizer(
			const unsigned int maxEyeDepth,							///< [in] Maximum eye subpath depth
			const unsigned int maxLightDepth,						///< [in] Maximum light subpath depth
			const unsigned int nBootstrap,							///< [in] Number of bootstrap samples
			const unsigned int nChains,								///< [in] Number of Markov chains
			const unsigned int nMutationsPerPixel,					///< [in] Mutations per pixel budget
			const double largeStepProb,								///< [in] Large step probability
			const char* shader,										///< [in] The default shader
			const bool bShowLuminaires,								///< [in] Should we be able to see the luminaires?
			const SpectralConfig& spectralConfig,					///< [in] Spectral wavelength range, bins, and sampling strategy
			const bool oidnDenoise,									///< [in] Enable OIDN denoising post-process
			const OidnQuality oidnQuality,							///< [in] OIDN quality preset (Auto = scene-static work policy)
			const OidnDevice oidnDevice,							///< [in] OIDN device backend (Auto = prefer GPU, fall back to CPU)
			const OidnPrefilter oidnPrefilter,						///< [in] OIDN aux source mode (Fast = retrace/first-hit, Accurate = inline first-non-delta + prefilter)
			const PixelFilterConfig& pixelFilterConfig,				///< [in] Pixel reconstruction filter
			const StabilityConfig& stabilityConfig					///< [in] Production stability controls
			);

		//
		// Adds rasterizer outputs
		//

		//! Creates a file rasterizer output
		//! This should be called after a rasterizer has been set
		//! Note that setting a new rasterizer after adding file rasterizer outputs will
		//! delete existing outputs
		/// \return TRUE if successful, FALSE otherwise
		bool AddFileRasterizerOutput(
			const char* szPattern,									///< [in] File pattern
			const bool bMultiple,									///< [in] Output multiple files (for animations usually)
			const char type,										///< [in] Type of file
																	///		0 - TGA
																	///		1 - PPM
																	///		2 - PNG
																	///		3 - HDR
																	///     4 - TIFF
																	///		5 - RGBEA
																	///		6 - EXR
			const unsigned char bpp,								///< [in] Bits / pixel for the file
			const char color_space,									///< [in] Color space to apply
																	///		0 - Rec709 RGB linear
																	///		1 - sRGB profile
																	///		2 - ROMM RGB (ProPhotoRGB) linear
																	///		3 - ROMM RGB (ProPhotoRGB) non-linear
			const double exposureEV,								///< [in] Exposure offset in EV stops, LDR formats only
			const char display_transform,							///< [in] Display tone curve, LDR formats only (0=none,1=reinhard,2=aces,3=agx,4=hable)
			const char exr_compression,								///< [in] EXR compression (0=none,1=zip,2=piz,3=dwaa); EXR only
			const bool exr_with_alpha								///< [in] EXR alpha channel; EXR only
			);

		//! Creates a user callback rasterizer output
		//! This should be called after a rasterizer has been set
		//! Note that no attemps at reference counting are made, the user
		//! better not go delete the object
		bool AddCallbackRasterizerOutput(
			IJobRasterizerOutput* pObj
			);


		//
		// Photon mapping
		//

		//! Sets the gather parameters for the caustic pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetCausticPelGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max							///< [in] Maximum number of photons in the gather
			);

		//! Sets the gather parameters for the global pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetGlobalPelGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max							///< [in] Maximum number of photons in the gather
			);

		//! Sets the gather parameters for the translucent pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetTranslucentPelGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max							///< [in] Maximum number of photons in the gather
			);

		//! Sets the gather parameters for the caustic spectral photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetCausticSpectralGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max,							///< [in] Maximum number of photons in the gather
			const double nm_range							///< [in] Range of wavelengths to search for a NM irradiance estimate
			);

		//! Sets the gather parameters for the global spectral photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetGlobalSpectralGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max,							///< [in] Maximum number of photons in the gather
			const double nm_range							///< [in] Range of wavelengths to search for a NM irradiance estimate
			);

		//! Sets the gather parameters for the shadow photon map
		/// \return TRUE if successful, FALSE otherwise
		bool SetShadowGatherParameters(
			const double radius,							///< [in] Search radius
			const double ellipse_ratio,						///< [in] Ratio of the gather ellipse (percentage of gather radius)
			const unsigned int min,							///< [in] Minimum number of photons in the gather
			const unsigned int max							///< [in] Maximum number of photons in the gather
			);

		//! Sets the irradiance cache parameters
		/// \return TRUE if successful, FALSE otherwise
		bool SetIrradianceCacheParameters(
			const unsigned int size,						///< [in] Size of the cache
			const double tolerance,							///< [in] Tolerance of the cache
			const double min_spacing,						///< [in] Minimum seperation
			const double max_spacing,						///< [in] Maximum seperation
			const double query_threshold_scale,				///< [in] Scale for the query acceptance threshold
			const double neighbor_spacing_scale				///< [in] Scale for capping reuse radius by local neighbor spacing
			);

		//! Saves the caustic pel photon map to disk
		bool SaveCausticPelPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Saves the global pel photon map to disk
		bool SaveGlobalPelPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Saves the translucent pel photon map to disk
		bool SaveTranslucentPelPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Saves the caustic spectral photon map to disk
		bool SaveCausticSpectralPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Saves the global spectral photon map to disk
		bool SaveGlobalSpectralPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Saves the shadow photon map to disk
		bool SaveShadowPhotonmap(
			const char* file_name							///< [in] Name of the file to save it to
			);

		//! Loads the caustic pel photon map from disk
		bool LoadCausticPelPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//! Loads the global pel photon map from disk
		bool LoadGlobalPelPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//! Loads the translucent pel photon map from disk
		bool LoadTranslucentPelPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//! Loads the caustic spectral photon map from disk
		bool LoadCausticSpectralPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//! Loads the caustic spectral photon map from disk
		bool LoadGlobalSpectralPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//! Loads the shadow photon map from disk
		bool LoadShadowPhotonmap(
			const char* file_name							///< [in] Name of the file to load from
			);

		//
		// Commands
		//

		//! Shoots caustic photons and populates the caustic pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootCausticPelPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const double power_scale,						///< [in] How much to scale light power by
			const unsigned int maxRecur,					///< [in] Maximum level of recursion when tracing the photon
			const double minImportance,						///< [in] Minimum importance when a photon is discarded
			const bool branch,								///< [in] Should the tracer branch or follow a single path?
			const bool reflect,								///< [in] Should we trace reflected rays?
			const bool refract,								///< [in] Should we trace refracted rays?
			const bool shootFromNonMeshLights,				///< [in] Should we shoot from non mesh based lights?
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate,							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			const bool shootFromMeshLights = true			///< [in] Should we shoot from mesh based lights (luminaries)?
			);

		//! Shoots global photons and populates the global pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootGlobalPelPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const double power_scale,						///< [in] How much to scale light power by
			const unsigned int maxRecur,					///< [in] Maximum level of recursion when tracing the photon
			const double minImportance,						///< [in] Minimum importance when a photon is discarded
			const bool branch,								///< [in] Should the tracer branch or follow a single path?
			const bool shootFromNonMeshLights,				///< [in] Should we shoot from non mesh based lights?
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate,							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			const bool shootFromMeshLights = true			///< [in] Should we shoot from mesh based lights (luminaries)?
			);

		//! Shoots translucent photons and populates the translucent pel photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootTranslucentPelPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const double power_scale,						///< [in] How much to scale light power by
			const unsigned int maxRecur,					///< [in] Maximum level of recursion when tracing the photon
			const double minImportance,						///< [in] Minimum importance when a photon is discarded
			const bool reflect,								///< [in] Should we trace reflected rays?
			const bool refract,								///< [in] Should we trace refracted rays?
			const bool direct_translucent,					///< [in] Should we trace translucent primary interaction rays?
			const bool shootFromNonMeshLights,				///< [in] Should we shoot from non mesh based lights?
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate,							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			const bool shootFromMeshLights = true			///< [in] Should we shoot from mesh based lights (luminaries)?
			);

		//! Shoots caustic photons and populates the caustic spectral photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootCausticSpectralPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const double power_scale,						///< [in] How much to scale light power by
			const unsigned int maxRecur,					///< [in] Maximum level of recursion when tracing the photon
			const double minImportance,						///< [in] Minimum importance when a photon is discarded
			const double nm_begin,							///< [in] Wavelength to start shooting photons at
			const double nm_end,							///< [in] Wavelength to end shooting photons at
			const unsigned int num_wavelengths,				///< [in] Number of wavelengths to shoot photons at
			const bool branch,								///< [in] Should the tracer branch or follow a single path?
			const bool reflect,								///< [in] Should we trace reflected rays?
			const bool refract,								///< [in] Should we trace refracted rays?
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			);

		//! Shoots global photons and populates the global spectral photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootGlobalSpectralPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const double power_scale,						///< [in] How much to scale light power by
			const unsigned int maxRecur,					///< [in] Maximum level of recursion when tracing the photon
			const double minImportance,						///< [in] Minimum importance when a photon is discarded
			const double nm_begin,							///< [in] Wavelength to start shooting photons at
			const double nm_end,							///< [in] Wavelength to end shooting photons at
			const unsigned int num_wavelengths,				///< [in] Number of wavelengths to shoot photons at
			const bool branch,								///< [in] Should the tracer branch or follow a single path?
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			);

		//! Shoots shadow photons and populates the shadow photon map
		/// \return TRUE if successful, FALSE otherwise
		bool ShootShadowPhotons(
			const unsigned int num,							///< [in] Number of photons to acquire
			const unsigned int temporal_samples,			///< [in] Number of temporal samples to take for animation frames
			const bool regenerate							///< [in] Should the tracer regenerate a new photon each time the scene time changes?
			);

		//! Predicts the amount of time in ms it will take to rasterize the current scene
		/// \return TRUE if successful, FALSE otherwise
		bool PredictRasterizationTime(
			unsigned int num,								///< [in] Number of samples to take when determining how long it will take (higher is more accurate)
			unsigned int* ms,								///< [out] Amount of in ms it would take to rasterize
			unsigned int* actual							///< [out] Actual time it took to do the predicted kernel
			);

		//! Rasterizes the entire scene
		/// \return TRUE if successful, FALSE otherwise
		bool Rasterize(
			);

		//! Rasterizes the scene in this region.  The region values are inclusive!
		/// \return TRUE if successful, FALSE otherwise
		bool RasterizeRegion(
			const unsigned int left,						///< [in] Left most pixel
			const unsigned int top,							///< [in] Top most scanline
			const unsigned int right,						///< [in] Right most pixel
			const unsigned int bottom						///< [in] Bottom most scanline
			);

		//! Rasterizes an animation
		/// \return TRUE if successful, FALSE otherwise
		bool RasterizeAnimation(
			const double time_start,						///< [in] Scene time to start rasterizing at
			const double time_end,							///< [in] Scene time to finish rasterizing
			const unsigned int num_frames,					///< [in] Number of frames to rasterize
			const bool do_fields,							///< [in] Should the rasterizer do fields?
			const bool invert_fields						///< [in] Should the fields be temporally inverted?
			);

		//! Rasterizes an animation using the global preset options
		/// \return TRUE if successful, FALSE otherwise
		bool RasterizeAnimationUsingOptions(
			);

		//! Rasterizes a frame of an animation using the global preset options
		/// \return TRUE if successful, FALSE otherwise
		bool RasterizeAnimationUsingOptions(
			const unsigned int frame						///< [in] The frame to rasterize
			);

		//
		// Transformation of elements
		//

		//! Sets the a given object's position
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectPosition(
			const char* name,								///< [in] Name of the object
			const double pos[3]								///< [in] Position of the object
			);

		//! Sets a given object's orientation
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectOrientation(
			const char* name,								///< [in] Name of the object
			const double orient[3]							///< [in] Orientation of the object
			);

		//! Sets a given object's scale
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectScale(
			const char* name,								///< [in] Name of the object
			const double scale								///< [in] Scaling of the object
			);

		//
		// Object modification functions
		//

		//! Sets the UV generator for an object
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectUVToSpherical(
			const char* name,								///< [in] Name of the object
			const double radius								///< [in] Radius of the sphere
			);

		//! Sets the UV generator for an object
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectUVToBox(
			const char* name,								///< [in] Name of the object
			const double width,								///< [in] Width of the box
			const double height,							///< [in] Height of the box
			const double depth								///< [in] Depth of the box
			);

		//! Sets the UV generator for an object
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectUVToCylindrical(
			const char* name,								///< [in] Name of the object
			const double radius,							///< [in] Radius of the cylinder
			const char axis,								///< [in] Axis the cylinder is sitting on
			const double size								///< [in] Size of the cylinder
			);

		//! Sets the object's surface intersection threshold
		/// \return TRUE if successful, FALSE otherwise
		bool SetObjectIntersectionError(
			const char* name,								///< [in] Name of the object
			const double error								///< [in] Threshold of error
			);

		//
		// `> modify` runtime-mutation surface (see IJob.h).  No `override`
		// keyword — Job matches the file's existing no-override style (see
		// CLAUDE.md's note on -Winconsistent-missing-override).
		//

		//! Reassigns the material bound to an existing scene object.
		/// \return TRUE if both names resolve, FALSE otherwise
		bool SetObjectMaterial(
			const char* objName,							///< [in] Name of the object to retarget
			const char* materialName						///< [in] Name of the material to bind
			);

		//! Reassigns the shader bound to an existing scene object.
		/// \return TRUE if both names resolve, FALSE otherwise
		bool SetObjectShader(
			const char* objName,							///< [in] Name of the object to retarget
			const char* shaderName							///< [in] Name of the shader to bind
			);

		//! Rescales the emission of a luminaire material.
		/// \return TRUE if the material exists and is a luminaire, FALSE otherwise
		bool SetMaterialEmissionScale(
			const char* materialName,						///< [in] Name of the luminaire material
			const double scale								///< [in] New emission scale
			);

		//! Overrides the active rasterizer's environment radiance scale.
		/// \return TRUE if an active rasterizer with a RayCaster exists, FALSE otherwise
		bool SetActiveRasterizerRadianceScale(
			const double scale								///< [in] New environment radiance scale
			);

		//
		// Removal of objects
		//

		//! Removes the given painter from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemovePainter(
			const char* name								///< [in] Name of the painter to remove
			);

		//! Removes the named scalar painter (see IJob::RemoveScalarPainter).
		bool RemoveScalarPainter( const char* name );

		//! Removes the given material from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveMaterial(
			const char* name								///< [in] Name of the material to remove
			);

		//! Removes the given geometry from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveGeometry(
			const char* name								///< [in] Name of the geometry to remove
			);

		//! Removes the given object from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveObject(
			const char* name								///< [in] Name of the object to remove
			);

		//! Removes the given light from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveLight(
			const char* name								///< [in] Name of the light to remove
			);

		//! Removes the given modifier from the scene
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveModifier(
			const char* name								///< [in] Name of the modifer to remove
			);

		//! Invalidates the top-level acceleration structure (see IJob).  Annotated
		//! without `override` to match this file's house style (Job omits it on all
		//! IJob virtuals; adding it here would wake -Winconsistent-missing-override).
		void InvalidateSpatialStructure();

		//! Bumps the scene's light-topology generation (see IJob).
		void BumpLightTopologyGeneration();

		//! Reads the scene's light-topology generation (see IJob).  No `override` to
		//! match this file's house style.
		unsigned int GetLightTopologyGeneration() const;

		//! Object-override accounting (see IJob).  No `override` (house style).
		void NoteObjectOverride();
		unsigned int GetObjectOverrideCount() const;

		//! Enables/disables incremental re-point mode (see IJob).  No `override` to
		//! match this file's house style.
		void SetIncrementalRepointMode( bool b );

		//! Clears the entire scene, resets everything back to defaults
		/// \return TRUE if successful, FALSE otherwise
		bool ClearAll(
			);

		//! Removes all the rasterizer outputs
		/// \return TRUE if successful, FALSE otherwise
		bool RemoveRasterizerOutputs(
			);


		//! P5 Slice 1: load a scene by building the canonical CST (ParseToCst) and deriving the Scene from
		//! it (DeriveToJob), RETAINING the Document for edit/save (Model-B "Scene = derive(CST)").  Since Slice
		//! 6c-3c this is the ONLY scene-load path (the legacy streaming loader was deleted).  Input must be NATIVE v7-form
		//! (macro/expr/directive-free) -- ENFORCED via Cst::IsNativeV7Document: an UN-migrated top-level construct
		//! (a `FOR`/`ENDFOR` loop, a `> run`/`> load` include, or a render-AFFECTING `>` directive -- `> modify`,
		//! `> set <other>`) or a missing `RISE ASCII SCENE` header is REFUSED (returns false), NOT silently
		//! mis-derived.  (Only render-NEUTRAL `>` directives -- `> echo`, `> set accelerator` -- are accepted;
		//! DeriveToJob skips them render-neutrally.)  The v6 corpus is converted OFFLINE (migrator, plan Slice 2).
		//! Load-once: re-loading a live Job is refused.
		/// \return TRUE iff native v7-form AND derived with no error diagnostics
		bool LoadAsciiSceneViaCst(
			const char* filename
			);

		//! P5 Slice 6c-3a: DEFAULT scene-load entry point -- CST-ONLY.  Routes a NATIVE-v7 scene to the CST path
		//! (LoadAsciiSceneViaCst; retains the Document for edit/save/variant).  A non-native (un-migrated) scene
		//! HARD-FAILS with an actionable diagnostic pointing at the offline migrator -- the legacy streaming loader
		//! was deleted (no fallback, no env escape hatch).  A derive error on the native-v7 branch is a
		//! REAL failure (returns false), NOT masked by a legacy retry.
		bool LoadAsciiSceneAuto(
			const char* filename
			);

	private:
		//! Doc 94 Q2 re-review P1: the CST load of bytes ALREADY read once (ReadSceneFileOnce_), with the identity
		//! of the file they were read from.  Both public loaders read exactly once and come here.
		bool LoadAsciiSceneViaCstFromText_( const char* filename, const std::string& text, const RISE::FileIdentity& readIdentity );
		//! Record a load identity (RefreshCstLoadFileIdentity's body after its capture).
		void ApplyCstLoadFileIdentity_( const RISE::FileIdentity& ident, const char* path );
	public:

		//! P5: re-derive the retained CST Document with a forced active scene_variant ("none"/"" = base).
		bool RederiveCstWithVariant(
			const char* variantName
			);

		bool HasRetainedCstDocument() const { return LiveReadProbe::Of( this, "HasRetainedCstDocument", pCstDocument != nullptr ); }
		int ApplyCstParamEdit( const char* entityName, const char* entityKind, const char* role, int occ, const char* newValue );

		//! Light-colour composite (2026-09-02 round 2): the ATOMIC multi-param form -- see the IJob virtual doc
		//! for the contract.  All pairs validated against the pristine Document, written into ONE copy, ONE derive.
		int ApplyCstParamEdits( const char* entityName, const char* entityKind,
		                        const std::vector< std::pair< std::string, std::string > >& edits );

		//! Model-B F5 slice S2 round 2 (P1-A root gate): ApplyCstParamEdit PLUS a full-derivability
		//! pre-commit dry-run for AGENT-originated edits -- same signature and 0/1/2/3 contract, but
		//! additionally returns 0 (head + live scene untouched) when the edited Document would no longer
		//! derive in DOCUMENT ORDER (e.g. a reference retarget to an entity declared later -- a forward
		//! reference the incremental fast path's live-manager validation cannot see).  The GUI panel /
		//! gizmo path keeps the ungated ApplyCstParamEdit.
		int ApplyCstParamEditChecked( const char* entityName, const char* entityKind, const char* role, int occ, const char* newValue );

		//! Shared-undo U1: full-derivability-gated inverse of a param INSERT -- see the IJob virtual doc.
		//! P1-2 fix (round 1): `occ` selects WHICH occurrence to remove (0 = first) -- removing every same-role
		//! occurrence would delete other edits a repeatable param accumulated after the agent's insert.
		int ApplyCstParamRemoveChecked( const char* entityName, const char* entityKind, const char* role, int occ );

		//! P5 Slice 3 expansion (object transform): commit an object's LOCAL transform -- what its chunk authors;
		//! 87 re-composes a parented object's world matrix from it on every derive -- to the retained CST as
		//! the authoritative `matrix` param (16 col-major doubles), stripping the dead component params.  Same
		//! 0/1/2/3 contract as ApplyCstParamEdit (2/3 => Scene+managers REPLACED, caller MUST rebind).
		int ApplyCstObjectMatrixEdit( const char* objectName, const char* matrix16 );

		//! P5 Slice 3 expansion (object transform): 0 = not routable / 1 = MATRIX (standard_object) / 2 = COMPONENTS
		//! (csg_object -- position/orientation only).  The editor routes the commit + refuses unrepresentable edits.
		int CstObjectTransformKind( const char* name ) const;

		//! P5 Slice 3 expansion (csg transform): commit a csg_object's translate+rotate as its position +
		//! orientation (Euler degrees) params.  Same 0/1/2/3 contract.
		int ApplyCstObjectComponentsEdit( const char* objectName, const char* position, const char* orientation );

		//! P5 Slice 4: (re)capture the CST-loaded file's identity (path/mtime/size) into the span index + a
		//! ClearAll-surviving member.  Called at load and after a successful CST save (re-baseline / Save-As re-anchor).
		void RefreshCstLoadFileIdentity( const char* path );

		//! Doc 94 Q2 re-review P1 test seam: run right after a scene file's bytes were read and before the
		//! load identity is recorded (null = nothing).  A test swaps a folder back there.
		static void ForTest_SetAfterSceneReadHook( void (*hook)( const char* path ) );

		//! P5 Slice 3 expansion (camera drag): commit a camera's NET pose (rest location/lookat/up/orientation/
		//! target_orientation) to the retained CST as the authored chunk params.  Same 0/1/2/3 contract.
		int ApplyCstCameraPoseEdit( const char* camName, const char* location, const char* lookat, const char* up,
		                            const char* orientation, const char* targetOrientation );
		int ApplyCstCameraPoseEditWithBasis(
			const char* camName, const char* location,
			const char* lookat, const char* up,
			const char* orientation, const char* targetOrientation,
			const char* realizedBasisW,
			const char* realizedBasisV );

		//! Model-B P5 (camera-clone CST insert): INSERT a faithful camera chunk (built by
		//! CameraIntrospection::BuildCameraChunkText) into the retained Document so a future D2 / save reproduces the
		//! clone.  Document-only (no re-derive) -> returns 1 on success / 0 on failure; no rebind needed.
		int ApplyCstInsertCameraChunk( const char* chunkText );

		//! Model-B P5 (camera-clone CST insert -- undo): REMOVE the camera chunk named `camName` (the inverse of
		//! ApplyCstInsertCameraChunk).  Document-only -> 1 on success / 0 on failure; no rebind needed.
		int ApplyCstRemoveCameraChunk( const char* camName );

		//! Model-B P5 (Phase-4 RemoveCamera): SAFELY delete ANY camera chunk (file-authored OR clone-inserted) via
		//! the trivia-preserving Cst::DocEraseChunkTidy.  The general erase; NOT the clone-undo-only inverse above.
		//! Document-only -> 1 on success / 0 on failure (no Document / not found / ambiguous), Document intact.
		int ApplyCstDeleteCameraChunk( const char* camName );

		//! Model-B P5 Slice 3 expansion (FILM edit/preset): PATCH the singleton unnamed `film` chunk in the retained
		//! Document so a SAVE / future D2 preserves a Film dim edit the live SetFilm already applied.  width/height/
		//! pixelAR are each OPTIONAL (nullptr = leave that param untouched -> minimal diff; pixelAR may need INSERTing
		//! when the chunk omits it).  Document-only (no re-derive, no rebind) -> 1 on success / 0 on no-op/failure.
		int ApplyCstFilmEdit( const char* width, const char* height, const char* pixelAR );

		//! GUI Environment section: mirror a `radiance_*` IBL-binding edit into the retained Document so a SAVE / D2
		//! preserves it (twin of ApplyCstFilmEdit for the active rasterizer singleton).  radiance_map with an empty
		//! value ERASES the binding; else set/add the named param.  Document-only -> 1 on success / 0 on no-op.
		int ApplyCstEnvironmentEdit( const char* paramName, const char* value );


		//! Model-B F5 slice S2 (agent chunk CRUD): INSERT one complete chunk into the retained Document and
		//! REALIZE it via a full re-derive (dry-run-guarded: a failed dry-run leaves Document + live scene
		//! byte-identical).  Contract + out-params (incl. round-1 P1-A's `outInsertedAt`) documented on the
		//! IJob virtual.  Returns 2/3 (replaced; rebind) / 0 (would-not-derive) / -1 (malformed chunk text) /
		//! -2 (duplicate (kind,name)).  Never 1.
		int ApplyCstInsertChunk( const char* chunkText, char* outKeyword, unsigned int keywordMax,
		                         char* outName, unsigned int nameMax,
		                         char* outDiag, unsigned int diagMax,
		                         int* outInsertedAt = nullptr );

		//! Model-B F5 slice S2 (agent chunk CRUD): REMOVE the chunk resolved by bare name (+ optional kind
		//! narrowing, same rules as ApplyCstParamEdit) via the TRIVIA-PRESERVING Cst::DocEraseChunkTidy, then
		//! drop the entity from the live scene via a full re-derive (dry-run-guarded -- a still-referenced
		//! target refuses cleanly).  Contract + out-params documented on the IJob virtual.  Returns 2/3
		//! (replaced; rebind) / 0 (would-not-derive) / -1 (not found / resolved to a DIFFERENT kind than
		//! requested / no top-level index -- outDiag + log disambiguate) / -2 (ambiguous).  Never 1.
		int ApplyCstRemoveChunk( const char* target, const char* kind,
		                         char* outKeyword, unsigned int keywordMax,
		                         char* outDiag, unsigned int diagMax );

		//! R1a (2026-08-09, batched remove_chunks): ATOMIC batch form of ApplyCstRemoveChunk -- resolve every
		//! target first (shared resolver, so resolution can never drift from the singular verb), refuse the
		//! WHOLE batch if any target fails, else erase all resolved indices in ONE Document mutation and
		//! realize them with ONE dry-run-guarded full re-derive (ONE head-version bump).  Full contract,
		//! including the intra-batch-reference and duplicate rules, documented on the IJob virtual.  Returns
		//! 2/3 (replaced; rebind) / 0 (would-not-derive) / -1 (a target not found) / -2 (a target ambiguous).
		int ApplyCstRemoveChunks( const char* const* targets, const char* const* kinds, int count,
		                         char* outKeywords, unsigned int keywordsMax,
		                         char* outDiag, unsigned int diagMax,
		                         int* outFailIndex = nullptr );

		//! R1a (2026-08-09, batched remove_chunks -- UNDO): replace the whole retained Document with `fullText`
		//! and realize it through the shared dry-run-guarded full re-derive tail.  Contract documented on the
		//! IJob virtual.  Returns 2/3 (replaced; rebind) / 0 (refused; nothing changed).  Never 1.
		int ApplyCstReplaceDocumentText( const char* fullText, bool restoreActiveRasterizer,
		                                 char* outDiag, unsigned int diagMax,
		                                 const char* diagContext = nullptr );

		//! Shared-undo U2: EXACT-POSITION inverse of ApplyCstRemoveChunk (an agent AgentRemoveChunk op's Undo).
		//! Splices `bytesInOrder` back verbatim at top-level index `atIndex` (GLUE-SAFE per round-1 P1-B: a
		//! synthesized "\n" lead item is inserted first when the left neighbour at a shifted `atIndex` does not
		//! already end in a newline), then realizes via the same dry-run-guarded full re-derive tail.  Contract
		//! documented on the IJob virtual.  Returns 2/3 (replaced; rebind) / 0 (would-not-derive / malformed
		//! bytes).  Never 1.
		int ApplyCstRestoreChunkAt( const char* bytesInOrder, int atIndex, bool restoreActiveRasterizer,
		                            char* outDiag, unsigned int diagMax );

		//! Shared-undo U2: EXACT-POSITION inverse of ApplyCstInsertChunk (an agent AgentInsertChunk op's
		//! Undo).  Removes EXACTLY `count` top-level items starting at `atIndex` (the insert's own
		//! [leadSep][chunk][trailSep] triple), then realizes via the same dry-run-guarded full re-derive
		//! tail.  Contract (incl. round-1 P2's `expectedChunkBytes` identity check) documented on the IJob
		//! virtual.  Returns 2/3 (replaced; rebind) / 0 (would-not-derive / out-of-range / stale-index
		//! byte-mismatch).  Never 1.
		int ApplyCstRemoveItemsAt( int atIndex, int count, char* outDiag, unsigned int diagMax,
		                           const char* expectedChunkBytes = nullptr );

		//! 87 recursive scene graph: record a parent link / bake world transforms.
		//! Contracts documented on the IJob virtuals.
		// NB: no `override` keyword.  Job.h predates the convention and marks
		// none of its ~650 IJob implementations; adding it to just these two
		// would trip -Winconsistent-missing-override across the whole class.
		// The IJob vtable is pinned mechanically instead, by
		// tests/IJobVtableManifest.txt (SourceHygieneTest).
		bool SetObjectParent( const char* child, const char* parent );
		bool ComposeObjectHierarchy( );

		//! doc 89 slice C: set / clear an object's LOCAL mirror axis.  Contract on
		//! the IJob virtual.  (No `override` keyword -- see the note above.)
		bool SetObjectMirror( const char* object_name, const char* axis );

		//! P5: the retained canonical CST (null unless the scene was loaded via LoadAsciiSceneViaCst).
		const RISE::Cst::Document*	GetCstDocument() const { return LiveReadProbe::Of( this, "GetCstDocument", pCstDocument.get() ); }

		//! Runs an ascii script
		/// \return TRUE if successful, FALSE otherwise
		bool RunAsciiScript(
			const char* filename							///< [in] Name of the file containing the script
			);

		//! Tells us whether anything is keyframed
		bool AreThereAnyKeyframedObjects();

		//! Adds a keyframe for the specified element
		bool AddKeyframe(
			const char* element_type,						///< [in] Type of element to keyframe (ie. camera, painter, geometry, object...)
			const char* element,							///< [in] Name of the element to keyframe
			const char* param,								///< [in] Name of the parameter to keyframe
			const char* value,								///< [in] Value at this keyframe
			const double time,								///< [in] Time of the keyframe
			const char* interp,								///< [in] Type of interpolation to use between this keyframe and the next
			const char* interp_params						///< [in] Parameters to pass to the interpolator (this can be NULL)
			);

		//! Sets animation rasterization options
		//! Basically everything that can be passed to RasterizeAnimation can be passed here
		//! Then you can just call RasterizeAnimationUsingOptions
		/// \return TRUE if successful, FALSE otherwise
		bool SetAnimationOptions(
			const double time_start,						///< [in] Scene time to start rasterizing at
			const double time_end,							///< [in] Scene time to finish rasterizing
			const unsigned int num_frames,					///< [in] Number of frames to rasterize
			const bool do_fields,							///< [in] Should the rasterizer do fields?
			const bool invert_fields						///< [in] Should the fields be temporally inverted?
			);

		//! Read back the animation options previously set via
		//! SetAnimationOptions or the defaults if no animation_options
		//! chunk was parsed.
		bool GetAnimationOptions(
			double& time_start,
			double& time_end,
			unsigned int& num_frames,
			bool& do_fields,
			bool& invert_fields
			) const;

		//
		// Named animation paths
		//
		bool DeclareAnimation(
			const char* name,
			const double time_start,
			const double time_end,
			const unsigned int num_frames,
			const bool do_fields,
			const bool invert_fields,
			const bool make_active
			);
		bool AddKeyframeToAnimation(
			const char* element_type,
			const char* element,
			const char* param,
			const char* value,
			const double time,
			const char* interp,
			const char* interp_params,
			const char* animation
			);
		bool SetActiveAnimation( const char* name );
		bool SetActiveAnimationByIndex( const unsigned int index );
		unsigned int GetAnimationCount() const;
		bool GetAnimationName( const unsigned int index, char* buf, const unsigned int bufLen ) const;
		unsigned int GetActiveAnimationIndex() const;
		bool GetActiveAnimationName( char* buf, const unsigned int bufLen ) const;
		bool DeclareSceneVariant( const char* name, const char* active_camera );
		bool SetActiveSceneVariant( const char* name );
		bool GetActiveSceneVariant( char* buf, const unsigned int bufLen ) const;
		const std::map<String,String>& GetSceneVariantCameras() const { LiveReadProbe::Note( this, "GetSceneVariantCameras" ); return sceneVariantCameras; }
		const String& GetActiveSceneVariantName() const { LiveReadProbe::Note( this, "GetActiveSceneVariantName" ); return activeSceneVariant; }
		unsigned int GetSceneVariantCount() const { LiveReadProbe::Note( this, "GetSceneVariantCount" ); return (unsigned int)sceneVariantCameras.size(); }
		bool GetSceneVariantName( unsigned int idx, char* buf, const unsigned int bufLen ) const;
		bool HasSceneVariants() const { LiveReadProbe::Note( this, "HasSceneVariants" ); return !sceneVariantCameras.empty() || !activeSceneVariant.empty(); }
		void ClearSceneVariants() { sceneVariantCameras.clear(); activeSceneVariant.clear(); }

		//! Sets progress class to report progress for anything we do
		void SetProgress(
			IProgressCallback* pProgress				///< [in] The progress function
			);

		//! Atomic conditional clear of the progress hook -- see the IJob.h tail doc for the race
		//! this exists for.  (Deliberately no `override` keyword: Job.h omits it on all of its IJob
		//! overrides; marking just this one would wake -Winconsistent-missing-override file-wide.)
		bool ClearProgressIfCurrent(
			IProgressCallback* expected					///< [in] Clear only if the installed callback is exactly this
			);

		//! Atomic conditional install (install-side CAS twin) -- see the IJob.h tail doc.
		//! (Same deliberate no-`override` convention as ClearProgressIfCurrent above.)
		bool SetProgressIfCurrent(
			IProgressCallback* expected,				///< [in] Swap only if the installed callback is exactly this (null = empty slot)
			IProgressCallback* next						///< [in] The callback to install on a successful compare
			);

		//! IJob tail: FALSE when a render of this scene refuses a raw progress callback (fire media).
		bool RenderAdmitsRawProgress() const;

		//! Atomic capture-and-install (returns the prior) -- see the IJob.h tail doc.
		//! (Same deliberate no-`override` convention as the two conditional ops above.)
		IProgressCallback* ExchangeProgress(
			IProgressCallback* next						///< [in] The callback to install (may be null)
			);

		//! Registers a caller-owned, fully-built triangle mesh geometry under
		//! `name`.  See IJob.h for the full contract.
		/// \return TRUE if successful, FALSE otherwise
		bool AddPrebuiltTriangleMeshGeometry(
			const char* name,
			ITriangleMeshGeometryIndexed* pGeom
			);

		//! Parallel batch of PNG/JPEG texture-painter loads.  See IJob.h for
		//! the full contract; uses ThreadPool::ParallelFor for decode and
		//! serial manager registration in the calling thread.  Optional
		//! `outRequestSuccess` parallel array reports per-request outcome.
		/// \return TRUE if every request succeeded; FALSE if any failed
		bool AddTexturePaintersBatch(
			const TexturePainterBatchRequest* requests,
			size_t numRequests,
			bool* outRequestSuccess = nullptr
			);

		// Rasterizer registry — see IJob.h for the contract.
		bool         SetActiveRasterizer( const char* name );
		std::string  GetActiveRasterizerName() const { return LiveReadProbe::Of( this, "GetActiveRasterizerName", activeRasterizerName ); }
		unsigned int GetRasterizerTypeCount() const;
		std::string  GetRasterizerTypeName( unsigned int idx ) const;
		bool         SetRasterizerParameter( const char* rasterizerName,
			const char* paramName, const char* valueStr );
		std::string  GetRasterizerParameter( const char* rasterizerName,
			const char* paramName ) const;

		//! Direct access to the registry snapshot (used by
		//! `RasterizerIntrospection` to enumerate parameters with
		//! their current values).  Returns nullptr if no snapshot
		//! exists for `name`.
		const RasterizerParams* GetRasterizerParams( const std::string& name ) const;

		//! The 8 standard rasterizer chunk-names that the GUI accordion
		//! always lists, even when the scene file declared none of
		//! them.  Selecting one that's not yet in the registry triggers
		//! a lazy `InstantiateRasterizerWithDefaults` build.  Order is
		//! display order: PT before BDPT before VCM before MLT, with
		//! Pel before Spectral within each family.
		static const std::vector<std::string>& StandardRasterizerTypes();

		//! Adds a TEXCOORD_1 selector painter.  See IJob.h for the doc.
		//! Appended at end of class to mirror the IJob vtable position.
		/// \return TRUE if successful, FALSE otherwise
		bool AddTexCoord1Painter(
									const char* name,				///< [in] Name of the painter
									const char* source				///< [in] Source painter
									);

		//! L3.D: install a non-painter-based IRadianceMap (e.g.
		//! HosekWilkieSpectralRadianceMap) on the scene.  See IJob.h.
		bool SetGlobalRadianceMap(
									IRadianceMap* pRm				///< [in] Radiance map; Job adds a ref
									);

		//! Un-install the global radiance map from the live scene.  See IJob.h.
		bool ClearGlobalRadianceMap();

		//! L3.D: atomic HW skylight construction.  See IJob.h.
		bool AddHosekWilkieSkylight(
									const double solarElevationDegrees,
									const double solarAzimuthDegrees,
									const double turbidity,
									const double groundAlbedo[3],
									const double skyIntensityScale,
									const double sunIntensityScale,
									const bool   createSun
									);

		bool AddPhysicalPointOmniLight(const char* name, const unsigned int count, const double* nm, const double* values, const char* outsidePolicy, const double scale, const double pos[3], const bool shootPhotons);

		bool AddPhysicalPointSpotLight(const char* name, const unsigned int count, const double* nm, const double* values, const char* outsidePolicy, const double scale, const double target[3], const double inner, const double outer, const double pos[3], const bool shootPhotons);

		bool AddPhysicalDirectionalLight(const char* name, const unsigned int count, const double* nm, const double* values, const char* outsidePolicy, const double scale, const double direction[3]);

	private:
		//! Callback-output render scope (2026-11-14).  Every
		//! CallbackRasterizerOutputDispatch this Job creates through
		//! AddCallbackRasterizerOutput is registered here (one counted
		//! reference each), so every Job render entry point can release the
		//! dispatchers' frame-sized conversion buffers when the render ends,
		//! however it ends (receiver or other-output throw, cancellation,
		//! cancelled animation, early return), and before it starts.  The
		//! dispatcher otherwise frees them only after a final OutputImage.
		//! A render that calls the rasterizer directly instead of a Job
		//! entry point (SceneEditController's legacy production render)
		//! is not bracketed; the next Job-entry render releases on entry.
		//! Each entry records the rasterizer the dispatcher was attached to
		//! (no output is ever replayed onto another rasterizer), and the
		//! entry is dropped exactly where that rasterizer's outputs go away:
		//! RemoveRasterizerOutputs (active rasterizer only), the replacement
		//! of a registered rasterizer, DestroyContainers (ClearAll, reload,
		//! variant switch, edit re-derive) and ~Job.
		//! Guarded by mCallbackOutputsMutex; never held across a render.
		//! A receiver (IJobRasterizerOutput) must not call Job render or
		//! output-management entry points from inside its callback: the
		//! dispatcher holds its non-recursive dispatchMutex across the
		//! receiver call, and those entry points take it (self-deadlock).
		class CallbackOutputRenderScope;
		friend class CallbackOutputRenderScope;
		struct CallbackOutputEntry
		{
			Implementation::CallbackRasterizerOutputDispatch*	dispatch;	///< one counted reference
			const IRasterizer*									owner;		///< identity only, never dereferenced
		};
		std::vector<CallbackOutputEntry> mCallbackOutputs;
		std::mutex mCallbackOutputsMutex;
		void ReleaseCallbackOutputRenderBuffers_() noexcept;
		//! Drops the entries attached to `owner`, or all entries when
		//! `owner` is null.  Call BEFORE the owner's outputs are released.
		void DropCallbackOutputRegistry_( const IRasterizer* owner = nullptr ) noexcept;
	public:
		//! Test seam (2026-11-14): number of registered callback dispatchers.
		//! Not part of IJobPriv.
		size_t						ForTest_CallbackOutputRegistrySize();
	private:

        bool AddIndexedMeshDirections(
            const char* name, const float* vertices, const float* normals, const float* coords,
            const unsigned int* vertexface, const unsigned int* uvwface, const unsigned int* normalface,
            const unsigned int numpts, const unsigned int numnormals, const unsigned int numcoords,
            const unsigned int numfaces, const bool double_sided, const bool face_normals,
            const float* corner_tangents, const unsigned int numtangents, const bool shader_direction);
		//! P5 Slice 3 expansion: shared incremental + D2 re-derive tail for an already-edited CST Document
		//! (closure anchored at `closureAnchorId`).  Activation-preserving D2 fallback.  Returns the 0/1/2/3
		//! contract.  `entityName`/`role` are diagnostic-only.  Used by ApplyCstParamEdit + ApplyCstObjectMatrixEdit.
		//! `requireFullDerivability` (F5 S2 round 2, P1-A root gate): when true, the edited Document is dry-run
		//! through the FULL DeriveToJob BEFORE the incremental fast path may commit -- an edit that would leave
		//! a head that no longer derives in document order is refused (code 0, head + live scene untouched).
		int DeriveEditedCstDocument_( RISE::Cst::Document&& editedDoc, RISE::Cst::NodeId closureAnchorId, const char* entityName, const char* role, bool requireFullDerivability = false );
		//! Shared body of ApplyCstParamEdit (ungated -- GUI panel/gizmo route) and ApplyCstParamEditChecked
		//! (agent route -- full-derivability gate on).
		int ApplyCstParamEditImpl_( const char* entityName, const char* entityKind, const char* role, int occ, const char* newValue, bool requireFullDerivability );
		//! Light-colour composite (2026-09-02 round 2): the REAL body -- resolves the entity ONCE, runs the owner
		//! walk + duplicate-occurrence refusal for EVERY pair against the PRISTINE Document, and only then writes
		//! them all into ONE Document copy and derives ONCE.  `ApplyCstParamEditImpl_` is a one-pair wrapper over
		//! this, so the single- and multi-param routes cannot drift on resolution or validation.
		int ApplyCstParamEditsImpl_( const char* entityName, const char* entityKind,
		                             const std::vector< std::pair< std::string, std::string > >& edits,
		                             int occ, bool requireFullDerivability );
		//! Model-B F5 slice S2: the SHARED D2 tail factored out of DeriveEditedCstDocument_ -- validate-before-
		//! destroy dry-run into a throwaway Job, then the real ClearAll + full re-derive of `editedDoc`, forcing
		//! the active variant and PRESERVING the active camera/rasterizer/animation + the cached viewport fit.
		//! `diagContext` is a pre-formatted diagnostic prefix (e.g. "`lum`.`scale`"); `outFirstDryRunDiag` (if
		//! non-null) receives the FIRST dry-run diagnostic on refusal.  Returns 0 = dry-run diagnosed (live scene
		//! AND retained Document byte-identical -- the caller's edited copy is simply dropped) / 2 = replaced +
		//! clean / 3 = replaced-but-diagnosed.  Used by DeriveEditedCstDocument_'s D2 fallback AND the S2 chunk
		//! insert/remove (which are ALWAYS D2-class: a new/removed entity cannot re-derive incrementally).
		//! `restoreActiveRasterizer` (F5 S2 round 2, P1-B): ApplyCstInsertChunk passes false when the inserted
		//! chunk IS a rasterizer so the derive's last-wins activation (the insert) stands -- live matches reload.
		int RederiveCstDocumentFull_( RISE::Cst::Document&& editedDoc, const char* diagContext, std::string* outFirstDryRunDiag, bool restoreActiveRasterizer = true );
		int RederiveCstDocumentFull_( RISE::Cst::Document&& editedDoc, const char* diagContext, std::string* outFirstDryRunDiag, bool restoreActiveRasterizer, bool skipDryRun );
		//! Batched agent edits (2026-10-16): a full DeriveToJob of `doc` into a throwaway staging Job (the
		//! active variant forced).  True iff it derived with NO diagnostic; else `outFirstDiag` (if non-null)
		//! receives the first one.  Mutates nothing on this Job.
		bool DryRunCstDocument_( const RISE::Cst::Document& doc, std::string* outFirstDiag );
		//! Doc 92 S7 round 2: true (and logged, and recorded for TakeLastCstCommitVetoMessage) when the calling
		//! thread's ICstCommitVeto refuses retaining `candidate` in place of the current head.
		bool CstCommitVetoed_( const RISE::Cst::Document& candidate, const char* ctx ) const;
		//! Batched agent edits (2026-10-16): the parse/refusal half of ApplyCstInsertChunk, against an
		//! ARBITRARY base document (the retained head for the single verb, the batch's evolving document for
		//! ApplyCstEditBatch) -- one copy of every refusal rule so the two can never drift.  Returns 1 when
		//! the chunk may be spliced (outChunk/outIsRasterizer/outAt/outEndAt filled: `outAt` = the declaration-
		//! tier position, `outEndAt` = append-at-end), else the single verb's -1 / -2 / 0 with `outDiag` set.
		//! `keyword`/`name` are echoed as soon as the chunk parses.
		//! `logRefusals` = false silences the refusal warnings (a batch re-validates an element many times
		//! while isolating; it logs each final verdict once instead).
		int PrepareCstInsert_( const RISE::Cst::Document& base, const char* chunkText,
		                       std::string& keyword, std::string& name, std::string& outDiag,
		                       RISE::Cst::NodeRef& outChunk, bool& outIsRasterizer, int& outAt, int& outEndAt,
		                       bool logRefusals );
		//! Batched agent edits (2026-10-16): splice [leadSep][chunk][trailSep] into `doc` at `at`.
		static RISE::Cst::Document SpliceCstInsert_( const RISE::Cst::Document& doc, const RISE::Cst::NodeRef& chunk, int at );
		//! Undo fidelity (2026-10-17): the chunk a param edit addressed as (entityName, entityKind, role) LANDS on in
		//! `doc` -- PlanCstParamEdits_'s own resolution (DocFindByNameAnyRole + DocTransformOwnerId), factored so the
		//! owner-text capture and the verbatim restore cannot resolve differently from the write.  0 = no match.
		RISE::Cst::NodeId ResolveCstParamEditOwner_( const RISE::Cst::Document& doc, const char* entityName,
		                                             const char* entityKind, const std::string& role ) const;
		//! Batched agent edits (2026-10-16): the resolve/validate/write half of ApplyCstParamEditsImpl_
		//! against an ARBITRARY base document.  1 = every pair planned and written into `outDoc` (anchor =
		//! the owner chunk, roleDiag = "role[+role...]"), 0 = refused (logged; `outDoc` untouched).
		int PlanCstParamEdits_( const RISE::Cst::Document& base, const char* entityName, const char* entityKind,
		                        const std::vector< std::pair< std::string, std::string > >& edits, int occ,
		                        RISE::Cst::Document& outDoc, RISE::Cst::NodeId& outAnchor, std::string& outRoleDiag,
		                        bool logRefusals, CstBatchUndoOp* outUndo = nullptr );
		//! Batched agent edits (2026-10-16): apply ONE batch element to `doc` (positioned insert, or the
		//! param write, after the optional container gate).  Returns 1 = written (outcome.insertedAt /
		//! isRasterizer set for an insert), else the element's refusal code with outcome.diag set.
		//! `appendAtEnd` places an insert at the document end instead of its declaration tier.
		int ApplyCstBatchElement_( RISE::Cst::Document& doc, const CstBatchEdit& e, CstBatchOutcome& outcome,
		                           bool appendAtEnd, bool logRefusals );
		//! Batched agent edits (2026-10-16): the failure-isolation state + recursion behind ApplyCstEditBatch --
		//! see the .cpp.
		struct CstBatchIsolation_;
		bool IsolateCstBatch_( CstBatchIsolation_& st, const std::vector<int>& idxs, bool knownFailing );
		bool TryLandCstBatchElement_( CstBatchIsolation_& st, int i, bool allowAppend );
		//! Facet 5 slice 1a: bump the retained CST head's revision (leaving uuid), called at EVERY site that
		//! successfully mutates the retained pCstDocument content.  The invariant: revision changes IFF the
		//! retained Document content changed -- so a NO-CHANGE code path (a rejected edit) must NOT call this.
		void BumpCstHeadRevision() { ++mCstHeadVersion.revision; }
		//! Lazy-build a rasterizer of the given chunk-name with
		//! sensible defaults and a shader picked from the scene's
		//! shader manager (first registered name).  Returns false if
		//! the name isn't a recognised standard type, no shader is
		//! registered (rasterizers need one), or the underlying
		//! `Set*Rasterizer` fails.  On success the new instance is
		//! both registered AND activated (the `Set*Rasterizer` path
		//! does both) and `pRasterizer` / `activeRasterizerName`
		//! point at it.
		bool InstantiateRasterizerWithDefaults( const std::string& name );

		//! Read xres/yres/pixelAR from the Scene's active Film for
		//! the camera factories (Phase B2).  Single helper used by
		//! every Add*Camera impl so the camera-factory dim-arg
		//! plumbing has one source of truth — the Scene's Film.
		void ReadFilmDims( unsigned int& xres, unsigned int& yres, double& pixelAR ) const;

		//! Incremental re-point mode (slice 3 stable-object apply).  When true,
		//! AddObject/AddObjectMatrix re-point an existing same-named object in place
		//! rather than creating a new one (see SetIncrementalRepointMode / IJob).  Set
		//! only by the single-threaded CST incremental re-Finalize loop; false in every
		//! full derive, so the full-derive object-creation path is byte-unchanged.
		bool m_bIncrementalRepoint;

		//! Count of override_object chunks that modified an object in place this derive
		//! (see IJob::NoteObjectOverride).  The CST incremental apply refuses when > 0.
		unsigned int m_objectOverrideCount;

		//! 87 step 4a (round-4 P1-A): how many times the container set has been
		//! BUILT.  TWO sites bump it, not one: InitializeContainers (construction,
		//! and once more per ClearAll) and SetPrimaryAcceleration, which releases
		//! and recreates the ObjectManager by itself.  Round 5 caught the second --
		//! this comment used to say InitializeContainers was the sole funnel, and a
		//! fresh ObjectManager restarts its serials at 0 just the same, so the miss
		//! reopened the very hole the counter exists to close.  NOT reset by
		//! InitializeContainers (that would defeat it) and NOT touched by
		//! DestroyContainers.  A future manager swap MUST bump it.
		//!
		//! Exists because a registration SERIAL is not a cross-rebuild identity:
		//! GenericManager::m_nNextSerial is per-manager-instance and starts over on
		//! construction, so a ClearAll + re-derive that re-registers the same
		//! document in the same order reproduces BYTE-IDENTICAL serials for
		//! genuinely new instances.  Anything caching per-entity identity across a
		//! possible rebuild must compose this counter with the serial.  See
		//! SceneEditController::AuthoredTree::rebuildCount, its sole consumer.
		unsigned long long m_containerRebuildCount = 0;
		// 2026-10-16: see GetCstDryRunCount.
		unsigned long long mCstDryRunCount = 0;
		// 2026-10-16: the first diagnostic of the last full live re-derive ("" when clean), and the test seam.
		std::string mLastCstLiveDeriveDiag;
		std::string mForTestInjectLiveDeriveDiag;
		int mForTestBatchBudget = -1;

		//! `gltf_import` name_prefix values already consumed THIS derive (reset in
		//! InitializeContainers, so a fresh Job -- or a ClearAll'd one -- starts empty).
		//! A full CST re-derive builds exactly one Job (the agent dry-run's throwaway
		//! `staging` Job, or `*this` for the real apply, or a freshly-loaded Job for a
		//! plain scene open) and Finalizes every chunk on it in document order, so a
		//! plain per-Job set is the correct scope: it catches TWO unnamed/defaulted
		//! `gltf_import` chunks sharing a `name_prefix` in the SAME document, which
		//! previously derived cleanly while one import's ~10+ entities (gltf.pnt.*,
		//! gltf.mat.0, gltf.geom.m0.p0, __pbrmr_* ...) silently lost every
		//! GenericManager::AddItem race to the other (see ImportGLTFScene).  Distinct
		//! prefixes across multiple imports remain fully supported (sponza_new_ivy.RISEscene
		//! precedent).
		std::set<std::string> mGltfImportPrefixes;

		//! True while the active prepared request holds the process-wide
		//! scene-mutation freeze (Transformable::BeginPreparedMutationFreeze).
		//! Set and cleared under m_preparedRequestMutex; only requests whose
		//! scene has fire media take the freeze (Job::BeginPreparedRequest).
		bool m_preparedRequestFrozeScene = false;
	};
}

#endif
