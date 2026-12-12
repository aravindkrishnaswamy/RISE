//////////////////////////////////////////////////////////////////////
//
//  Scene.h - Defines a scene.  A scene is made up of a bunch of
//  objects and a bunch of materials.  
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 2, 2001
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef SCENE_
#define SCENE_

#include <atomic>
#include "Interfaces/IRadianceMap.h"
#include "Interfaces/IScenePriv.h"
#include "Interfaces/IAnimator.h"
#include "PhotonMapping/PendingPhotonShoots.h"
#include "Utilities/Reference.h"
#include "Animation/TimeIndexedView.h"

namespace RISE
{
	class IMaterial;           // SceneSnapshot::GetObjectMaterial return type
	class ILight;              // SceneSnapshot::GetLight return type
	class IFilm;               // SceneSnapshot::GetFilm
	class IRadianceMap;        // SceneSnapshot::GetGlobalRadianceMap
	class IMedium;             // SceneSnapshot::GetGlobalMedium
	class ICamera;             // SceneSnapshot::GetClonedCamera

	namespace Implementation
	{
		class Object;          // cloned into SceneSnapshot
		class CameraCommon;    // active-camera pose capture
		struct CameraPoseSnapshot;

		//! ⚠ EXPERIMENTAL — NOT production-safe.  Built/consumed only by
		//! Scene::CreateSnapshot / RestoreFromSnapshot (and SnapshotLeafClone),
		//! which are themselves experimental: the deep-clone snapshot/restore
		//! path is NOT used by the editor's transactional rollback (re-based
		//! onto identity-safe inverse-edit undo) and carries the §13a P1
		//! register defects (P1-1 multi-camera loss, P1-2 lost identity/
		//! sharing, P1-3 film/SetFilm, P1-5 absence/failure, SSS deep-clone
		//! race — see the full list on Scene::CreateSnapshot below).
		//! Retained only for a FUTURE isolated render-off-a-snapshot use.
		//!
		//! feature/gui-snapshot-prototype: a genuinely immutable,
		//! RENDER-FAITHFUL snapshot of the scene's render-read state,
		//! taken while the live scene keeps being mutated in place by the
		//! interactive editor.
		//!
		//! DESIGN (vs the rejected "just addref the live instances"):
		//! CLONE every piece of state the editor mutates IN PLACE, ADDREF
		//! only the genuinely-immutable leaves.  Addref alone preserves
		//! lifetime, NOT state — the editor mutates the very instances it
		//! would have addref'd.  Per-state decisions (increment B):
		//!   - objects       CLONE  (Object::CloneSnapshot; transforms +
		//!                           material slots are editor-mutable)
		//!   - lights        CLONE  (SceneEditor::SetLightProperty edits
		//!                           color/energy/dir/cone in place)
		//!   - active camera CLONE  (full per-type params, not just pose —
		//!                           CameraIntrospection::SetProperty edits
		//!                           fstop/focal/... in place)
		//!   - film          CLONE  (IFilm::Resize mutates in place during
		//!                           interactive preview-scale)
		//!   - global medium CLONE  for HomogeneousMedium (MediaIntrospection
		//!                           SetAbsorption/Scattering/Emission edit
		//!                           in place); ADDREF for HeterogeneousMedium
		//!                           (baked, editor refuses to edit it)
		//!   - environment   ADDREF (global radiance map: no editor panel;
		//!                           only a pre-render CLI radiance_scale
		//!                           override touches it, outside snapshot life)
		//!
		//! SCOPE (increment B = capture/render-faithfulness only): this
		//! class CAPTURES the render-read state and exposes read accessors.
		//! It does NOT implement restore/publish (swap-back + TLAS /
		//! LightSampler rebuild) — that is the next increment.  It also does
		//! NOT deep-clone SSS-shader / interior-medium leaves on objects
		//! (a larger effort documented as the increment-A residual in
		//! SnapshotLeafClone.h); those stay addref-shared.
		class SceneSnapshot : public virtual Reference
		{
			// FREEZE: only the builder (Scene::CreateSnapshot) may populate
			// a snapshot.  The mutators below are PRIVATE so the snapshot is
			// immutable to every other caller post-construction — there is no
			// public surface to add/replace a cloned object or rebind the
			// camera pose after the builder hands the snapshot back.  This is
			// increment-A defect-fix #3 ("freeze the snapshot").
			friend class Scene;

		protected:
			std::vector<Object*>      clonedObjects;   //!< owned (each addref'd on clone)
			std::vector<String>       objectNames;     //!< parallel to clonedObjects

			std::vector<const ILight*> clonedLights;   //!< owned (each holds one ref)
			std::vector<String>        lightNames;     //!< parallel to clonedLights

			//! Render-faithful active-camera clone (full per-type params).
			//! Owned (one ref).  Null if no active camera, or if the active
			//! camera was ONB-constructed and so cannot be rebuilt through
			//! the non-ONB factory without silently degrading its basis —
			//! see CameraCommon::IsFromONB.  `cameraPose` is retained as a
			//! cheap pose summary AND as the honest fallback the read
			//! accessors fall back to when `clonedCamera` is null.
			ICamera*                  clonedCamera;
			CameraPoseSnapshot*       cameraPose;      //!< owned; null if no active camera
			String                    activeCameraName;

			IFilm*                    clonedFilm;       //!< owned (one ref); null if no film
			const IRadianceMap*       globalRadianceMap;//!< ADDREF-shared; null if none
			const IMedium*            globalMedium;     //!< CLONE for homogeneous / ADDREF for baked; null if none

			virtual ~SceneSnapshot();

			// Construction-only mutators (private; reachable solely via the
			// `friend class Scene` builder).  Populated by Scene::CreateSnapshot.
			void   AddClonedObject( Object* obj, const String& name );
			void   AddClonedLight( const ILight* light, const String& name );
			void   SetClonedCamera( ICamera* cam, const CameraPoseSnapshot& pose, const String& name );
			void   SetFilm( IFilm* film );
			void   SetGlobalRadianceMap( const IRadianceMap* rmap );
			void   SetGlobalMedium( const IMedium* medium );

		public:
			SceneSnapshot();

			// --- Objects ---
			size_t   GetObjectCount() const { return clonedObjects.size(); }
			Matrix4  GetObjectFinalTransform( size_t index ) const;
			String   GetObjectName( size_t index ) const;

			//! The snapshot's cloned object at `index` (const, read-only).
			//! Returns null for an out-of-range index.  Lets a caller
			//! inspect the cloned entity's polymorphic type (e.g. confirm a
			//! CSGObject clone is still a CSGObject, not a sliced Object)
			//! and its bindings without mutating the snapshot.
			const Object* GetClonedObject( size_t index ) const;

			//! The material bound to the snapshot's cloned object at `index`,
			//! or null if the index is out of range or that object has no
			//! material.  Used to prove the snapshot's material binding is
			//! INDEPENDENT of a later in-place rebind on the live material.
			const IMaterial* GetObjectMaterial( size_t index ) const;

			// --- Lights (CLONE — editor edits them in place) ---
			size_t           GetLightCount() const { return clonedLights.size(); }
			const ILight*    GetLight( size_t index ) const;
			String           GetLightName( size_t index ) const;

			// --- Active camera (CLONE — full params, render-faithful) ---
			bool     HasCamera() const { return cameraPose != 0; }
			Point3   GetCameraPosition() const;   //!< stored (rest) location
			Point3   GetCameraLookAt() const;
			//! The snapshot's cloned active camera (const, read-only) — a
			//! full per-type clone reproducing ALL parameters (thin-lens
			//! photographic params, fisheye scale, ortho viewport, ...),
			//! not merely the pose.  Null if there was no active camera, or
			//! if it was ONB-constructed (see `clonedCamera`).  Callers that
			//! only need pose can fall back to GetCameraPosition/LookAt.
			const ICamera*  GetClonedCamera() const { return clonedCamera; }

			//! Name the active camera was registered under at snapshot
			//! time (empty if there was no active camera).  Used by
			//! Scene::RestoreFromSnapshot to re-register the cloned
			//! camera under its original name.
			String          GetActiveCameraName() const { return activeCameraName; }

			// --- Film (CLONE — IFilm::Resize mutates in place) ---
			bool         HasFilm() const { return clonedFilm != 0; }
			const IFilm* GetFilm() const { return clonedFilm; }
			unsigned int GetFilmWidth() const;
			unsigned int GetFilmHeight() const;
			Scalar       GetFilmPixelAR() const;

			// --- Environment (ADDREF — no editor panel mutates it) ---
			bool                HasEnvironment() const { return globalRadianceMap != 0; }
			const IRadianceMap* GetGlobalRadianceMap() const { return globalRadianceMap; }

			// --- Global medium (CLONE homogeneous / ADDREF baked) ---
			const IMedium* GetGlobalMedium() const { return globalMedium; }
		};

		class Scene :
			public virtual IScenePriv,
			public virtual Reference
		{
		protected:
			// For now a scene only has a list of objects and some kind of camera
			const IObjectManager*		pObjectManager;
			const ILightManager*		pLightManager;
			const ILuminaryManager*		pLuminaryManager;
			ICameraManager*				pCameraManager;
			String						activeCameraName;
			// Cached pointer to the camera registered under
			// `activeCameraName` — kept in sync on every successful
			// Add/Set/Remove that mutates the active camera.  Reason
			// for the cache: GetCamera() is called per-pixel by every
			// rasterizer; resolving the name through the manager's
			// std::map<String,...>::find on every call would replace
			// a one-word pointer load with an O(log N) string-key
			// search.  Cache restores the pre-multi-camera cost.
			//
			// **Concurrency contract.**  Structural camera changes
			// (Add/Remove/SetActive/SetCameraManager) must serialize
			// against rendering — see IScenePriv.h.  The editor
			// enforces this via cancel-and-park; programmatic users
			// are responsible for their own serialization.  A render
			// pass that has begun is therefore guaranteed to see a
			// stable pActiveCamera until it returns.
			ICamera*					pActiveCamera;

			//! Active Film (pixel-grid descriptor — width / height /
			//! pixelAR).  Always non-null after Job::InitializeContainers
			//! installs the qHD default.  Replaced by SetFilm (called
			//! from the `film` chunk parser, the CLI overrides, or a
			//! programmatic IJob::SetFilm).
			IFilm*						pFilm;

			const IRadianceMap*			pGlobalRadianceMap;
			IPhotonMap*					pCausticMap;
			IPhotonMap*					pGlobalMap;
			IPhotonMap*					pTranslucentMap;
			ISpectralPhotonMap*			pCausticSpectralMap;
			ISpectralPhotonMap*			pGlobalSpectralMap;
			IShadowPhotonMap*			pShadowMap;
			IIrradianceCache*			pIrradianceCache;

			IAnimator*					pAnimator;
			bool					mFireTemporalHold;
			bool					mHasTimeVaryingMedia;

			const IMedium*				pGlobalMedium;

			//! Monotonic light/structure generation counter (feature/
			//! gui-snapshot-prototype, increment 2b(a)).  Bumped whenever
			//! the scene's light state changes in a way the RayCaster's
			//! LightSampler / LuminaryManager / EnvironmentSampler must be
			//! rebuilt to reflect: RestoreFromSnapshot, and (via the editor
			//! light-edit + structural light add/remove paths) any in-place
			//! light mutation.  RayCaster::AttachScene caches the last value
			//! it built against; when the SAME Scene pointer is re-attached
			//! with an ADVANCED generation, it rebuilds the samplers instead
			//! of taking the same-pointer fast path.  Starts at 0; the
			//! caster's initial build is keyed off the first real attach, so
			//! a counter that never bumps keeps the legacy fast-path
			//! behaviour exactly (no per-render rebuild).
			// The generation invalidates caches. Prepared scene access is
			// synchronized separately, so it need not publish scene data.
			std::atomic<unsigned int> mLightTopologyGeneration;

			// Deferred photon-map shoots: parser enqueues, first RasterizeScene flushes.
			PendingCausticPelShoot			mCausticPelPending;
			PendingGlobalPelShoot			mGlobalPelPending;
			PendingTranslucentPelShoot		mTranslucentPelPending;
			PendingCausticSpectralShoot		mCausticSpectralPending;
			PendingGlobalSpectralShoot		mGlobalSpectralPending;
			PendingShadowShoot				mShadowPending;

			// Gather parameters applied after the corresponding shoot completes.
			PendingPelGatherParams			mCausticPelGather;
			PendingPelGatherParams			mGlobalPelGather;
			PendingPelGatherParams			mTranslucentPelGather;
			PendingSpectralGatherParams		mCausticSpectralGather;
			PendingSpectralGatherParams		mGlobalSpectralGather;
			PendingPelGatherParams			mShadowGather;

			virtual ~Scene( );

		public:
			Scene( );

			const IObjectManager*		GetObjects( )	const	{ return pObjectManager; }
			const ILightManager*		GetLights( )	const	{ return pLightManager; }
			const ILuminaryManager*		GetLuminaries() const	{ return pLuminaryManager; }
			//! DL-465: inside a time-indexed motion-blur pass a render thread
			//! sees its own posed clone of a moving active camera.
			const ICamera*				GetCamera( )	const
			{
				const ICamera* pPosed = TimeIndexed::CameraOverride();
				return pPosed ? pPosed : pActiveCamera;
			}
			const ICameraManager*		GetCameras( )	const	{ return pCameraManager; }
			String						GetActiveCameraName( ) const { return activeCameraName; }
			const IFilm*				GetFilm( )		const	{ return pFilm; }

			inline const IRadianceMap*			GetGlobalRadianceMap() const { return pGlobalRadianceMap; }
			inline const IPhotonMap*			GetCausticPelMap()	const	{ return pCausticMap; }
			inline const IPhotonMap*			GetGlobalPelMap()	const	{ return pGlobalMap; }
			inline const IPhotonMap*			GetTranslucentPelMap() const { return pTranslucentMap; }
			inline const ISpectralPhotonMap*	GetCausticSpectralMap() const{ return pCausticSpectralMap; }
			inline const ISpectralPhotonMap*	GetGlobalSpectralMap() const{ return pGlobalSpectralMap; }
			inline const IShadowPhotonMap*		GetShadowMap() const{ return pShadowMap; }
			inline const IIrradianceCache*		GetIrradianceCache() const  { return pIrradianceCache; }

			inline IAnimator*					GetAnimator() const { return pAnimator; }

			inline const IMedium*		GetGlobalMedium() const { return pGlobalMedium; }

			//! \return The current light/structure generation (see
			//! `mLightTopologyGeneration`).  CONCRETE (non-virtual) by
			//! design — adding a virtual to the IScene/IScenePriv abstract
			//! interface would break new-caller -> old-implementation vtable
			//! compatibility (abi-preserving-api-evolution skill, Layer 2);
			//! RayCaster reads it via a dynamic_cast<const Scene*> at the
			//! one call site instead.  O(1).
			unsigned int GetLightTopologyGeneration() const { return mLightTopologyGeneration.load( std::memory_order_relaxed ); }

			//! Advance the light/structure generation by one.  Call AFTER
			//! any mutation of the scene's light state that the RayCaster's
			//! samplers must reflect — an in-place light-property edit
			//! (energy / colour / direction / cone), a structural light
			//! add/remove, or RestoreFromSnapshot (which calls this itself).
			//! The next RayCaster::AttachScene on the same Scene pointer will
			//! then rebuild the LightSampler / LuminaryManager / environment
			//! sampler rather than take the same-pointer fast path.
			void BumpLightTopologyGeneration() { mLightTopologyGeneration.fetch_add( 1, std::memory_order_relaxed ); }

			// Non-const accessors from IScenePriv
			ICamera*				GetCameraMutable()				{ return pActiveCamera; }
			ICameraManager*			GetCamerasMutable()				{ return pCameraManager; }
			IPhotonMap*				GetCausticPelMapMutable()		{ return pCausticMap; }
			IPhotonMap*				GetGlobalPelMapMutable()		{ return pGlobalMap; }
			IPhotonMap*				GetTranslucentPelMapMutable()	{ return pTranslucentMap; }
			ISpectralPhotonMap*		GetCausticSpectralMapMutable()	{ return pCausticSpectralMap; }
			ISpectralPhotonMap*		GetGlobalSpectralMapMutable()	{ return pGlobalSpectralMap; }
			IShadowPhotonMap*		GetShadowMapMutable()			{ return pShadowMap; }
			IIrradianceCache*		GetIrradianceCacheMutable()		{ return pIrradianceCache; }

			// Non-const handle to the global radiance map for the
			// `> modify rasterizer radiance_scale` override (see
			// IScenePriv).  `pGlobalRadianceMap` is stored `const` only
			// out of historical conservatism — the map is constructed
			// non-const (RISE_API_CreateRadianceMap) and is mutated here
			// solely before a render, in the single-threaded scene-setup
			// phase, so the const is over-broad storage typing rather
			// than a true immutability invariant.  Stripping it at this
			// one accessor is contained and avoids rippling a non-const
			// signature through IScene / IScenePriv::SetGlobalRadianceMap
			// / the out-of-tree 3DSMax caller.  All sibling scene objects
			// (photon maps, caches) are already exposed mutably this way.
			IRadianceMap*			GetGlobalRadianceMapMutable()	{ return const_cast<IRadianceMap*>( pGlobalRadianceMap ); }
			bool		AddCamera( const char* szName, ICamera* pCamera_ );
			bool		RemoveCamera( const char* szName );
			bool		SetActiveCamera( const char* szName );
			void		SetCameraManager( ICameraManager* pCameraManager_ );
			void		SetFilm( IFilm* pFilm_ );
			void		ResizeFilm( unsigned int width, unsigned int height, Scalar pixelAR );
			void		SetObjectManager( const IObjectManager* pObjectManager_ );

			//! ⚠ EXPERIMENTAL — NOT production-safe.  Take a deep-clone
			//! snapshot of the scene's mutable wrapper state.  Caller owns
			//! the returned SceneSnapshot (release() it).  See SceneSnapshot
			//! above for the design rationale.
			//!
			//! This primitive is NO LONGER used by the editor's transactional
			//! rollback — that path was re-based onto identity-safe, clone-
			//! free INVERSE-EDIT undo (see
			//! SceneEditController::RollbackTransaction).  It is retained ONLY
			//! for a FUTURE isolated render-off-a-snapshot use, and MUST be
			//! made identity-preserving first.  A 5th code-backed review
			//! found the following P1 defects (the §13a P1 register) that
			//! make CreateSnapshot/RestoreFromSnapshot unsafe as a live-scene
			//! rollback mechanism:
			//!   • P1-1 multi-camera loss — RestoreFromSnapshot clears the
			//!          WHOLE camera manager and reinstalls only the single
			//!          active-camera clone, destroying every other camera.
			//!   • P1-2 lost identity / sharing — each object is deep-cloned
			//!          with a PRIVATE material clone; two objects that shared
			//!          one named material end up with two distinct instances
			//!          (CSG operands are double-cloned).
			//!   • P1-3 film — a snapshot/restore can fight Job::SetFilm,
			//!          which reallocates the frame store.
			//!   • P1-5 cannot represent absence/failure — env/medium are not
			//!          clearable, AddItem failures are ignored, and restore
			//!          always "succeeds".
			//!   • SSS deep-clone race — interior-medium / SSS leaves are
			//!          addref-shared, not cloned (SnapshotLeafClone.h).
			//! Do NOT wire this back into a rollback / live-edit path.
			SceneSnapshot* CreateSnapshot() const;

			//! ⚠ EXPERIMENTAL — NOT production-safe; NOT used by the editor's
			//! transactional rollback (that path is now inverse-edit based —
			//! see SceneEditController::RollbackTransaction).  Retained only
			//! for a FUTURE isolated render-off-a-snapshot use, and carries
			//! the §13a P1 register defects enumerated on CreateSnapshot
			//! above (P1-1 multi-camera loss, P1-2 lost identity/sharing,
			//! P1-3 film / SetFilm, P1-5 absence/failure, SSS deep-clone
			//! race).  Do NOT wire this back into a rollback / live-edit path
			//! until it is made identity-preserving.
			//!
			//! feature/gui-snapshot-prototype, increment 2a: the
			//! restore / publish primitive.  Makes the LIVE scene's
			//! render-read state equal `snap`'s — installs FRESH clones
			//! of the snapshot's objects / lights / active camera / film /
			//! global medium, and sets the environment, into the live
			//! managers (the live object + light managers are cleared
			//! first).  Then invalidates the spatial structure so the
			//! TLAS rebuilds and re-prepares the scene's render-derived
			//! state for the next render.
			//!
			//! CLONE-ON-RESTORE: the snapshot is NOT consumed — every
			//! installed entity is a fresh clone of the snapshot's
			//! (already-cloned) entity, so the SAME snapshot can be
			//! restored repeatedly (undo / rollback / publish-over).
			//!
			//! RENDER-READINESS: the TLAS is dropped
			//! (InvalidateSpatialStructure), so the next render's
			//! PrepareForRendering rebuilds it over the swapped objects —
			//! GUARANTEED, because every render path calls
			//! PrepareForRendering and AttachScene's realize pass runs
			//! before its same-scene early-return.
			//!
			//! LightSampler: FIXED by #2b-a via the light-topology
			//! generation gate.  The LuminaryManager / LightSampler /
			//! EnvironmentSampler are RayCaster-owned (built in AttachScene
			//! after its same-IScene-pointer early-return); RestoreFromSnapshot
			//! and the SceneEditor light + object-material-binding mutation
			//! sites bump mLightTopologyGeneration, and AttachScene now
			//! rebuilds the samplers when the generation advanced even on the
			//! same Scene pointer -- so a reused caster no longer keeps
			//! pre-restore sampler state.  Remaining P1-4 sub-case: a material-
			//! SLOT exitance edit on an already-emissive material (luminary set
			//! unchanged) does not bump the generation -> cached exitance stale.
			//!
			//! HONEST FIDELITY: an ONB-constructed / unknown active
			//! camera the snapshot could not clone (clonedCamera == NULL)
			//! is NOT restored — the live active camera is left as-is and
			//! a warning is logged.  The same baked-leaf residuals the
			//! snapshot carries (SSS / interior-medium / heterogeneous
			//! medium addref-share — see SnapshotLeafClone.h) apply
			//! transitively: a restore reproduces whatever the snapshot
			//! captured, no more.
			//!
			//! **Concurrency contract.**  Restore MUTATES the live scene
			//! (swaps the object + light manager contents, the active
			//! camera, film, medium, environment, and drops the TLAS).
			//! It MUST NOT run concurrently with rendering.  The editor
			//! enforces this via its cancel-and-park machinery (trip the
			//! rasterizer cancel flag, wait for the in-flight pass to
			//! return, restore with the lock held, then KickRender) — the
			//! same contract as the camera / film mutators above.  There
			//! is no in-library lock here, by design.
			void RestoreFromSnapshot( const SceneSnapshot& snap );

		private:
			// Walk the camera manager and call SetDimensionsAndPixelAR
			// on every CameraCommon-derived camera.  Shared between
			// SetFilm (pointer swap) and ResizeFilm (in-place mutation).
			void		ResyncCamerasToFilmDims( unsigned int width, unsigned int height, Scalar pixelAR );

		public:
			void		SetLightManager( const ILightManager* pLightManager_ );

			void		SetGlobalRadianceMap( const IRadianceMap* pRadianceMap );
			void		SetCausticPelMap( IPhotonMap* pPhotonMap );
			void		SetGlobalPelMap( IPhotonMap* pPhotonMap );
			void		SetTranslucentPelMap( IPhotonMap* pPhotonMap );
			void		SetCausticSpectralMap( ISpectralPhotonMap* pPhotonMap );
			void		SetGlobalSpectralMap( ISpectralPhotonMap* pPhotonMap );
			void		SetShadowMap( IShadowPhotonMap* pPhotonMap );
			void		SetIrradianceCache( IIrradianceCache* pCache );
			void		SetGlobalMedium( const IMedium* pMedium );

			void		SetSceneTime( const Scalar time ) const ;
			void		SetSceneTimeForPreview( const Scalar time ) const ;
			void		SetFireTemporalHold( const bool hold )
				{ mFireTemporalHold = hold; }
			bool		FireTemporalHold() const { return mFireTemporalHold; }
			bool		HasTimeVaryingMedia() const;
			void		SetHasTimeVaryingMedia( const bool value )
				{ mHasTimeVaryingMedia = value; }

			// Deferred photon-shoot queueing (called by Job during scene parse).
			void		QueueCausticPelPhotonShoot(		const PendingCausticPelShoot& req );
			void		QueueGlobalPelPhotonShoot(		const PendingGlobalPelShoot& req );
			void		QueueTranslucentPelPhotonShoot(	const PendingTranslucentPelShoot& req );
			void		QueueCausticSpectralPhotonShoot(const PendingCausticSpectralShoot& req );
			void		QueueGlobalSpectralPhotonShoot(	const PendingGlobalSpectralShoot& req );
			void		QueueShadowPhotonShoot(			const PendingShadowShoot& req );

			void		QueueCausticPelGatherParams(	Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons );
			void		QueueGlobalPelGatherParams(		Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons );
			void		QueueTranslucentPelGatherParams(Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons );
			void		QueueCausticSpectralGatherParams(Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons, Scalar nmRange );
			void		QueueGlobalSpectralGatherParams(Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons, Scalar nmRange );
			void		QueueShadowGatherParams(		Scalar radius, Scalar ellipseRatio, unsigned int minPhotons, unsigned int maxPhotons );

			bool		BuildPendingPhotonMaps( IProgressCallback* pProgress );

			// Diagnostic: process-wide count of photon-map shoot passes that did real
			// work (BuildPendingPhotonMaps invoked with >=1 pending shoot).  Proves the
			// deferred shoot is gated on the active rasterizer consuming photon maps:
			// a BDPT render leaves it 0; switching to a photon-mapping rasterizer makes
			// it >0.  Same static-counter pattern as DisplacedGeometry::GetBuildMeshCount.
			static unsigned int GetPhotonShootCount();
			static void         ResetPhotonShootCount();

			void		Shutdown();
		};
	}
}

#endif
