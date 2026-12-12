//////////////////////////////////////////////////////////////////////
//
//  Object.h - Defines a rasterizable object within our scene.  This
//  Simple object class has only one geometry object, with a 
//  material.  this object is also transformable
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 2, 2001
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef OBJECT_
#define OBJECT_

#include "../Interfaces/IObjectPriv.h"
#include "../Interfaces/IGeometry.h"
#include "../Interfaces/IMaterial.h"
#include "../Interfaces/IRayIntersectionModifier.h"
#include "../Utilities/Transformable.h"
#include "../Utilities/RString.h"
#include "../Utilities/Reference.h"
#include "../Animation/TimeIndexedView.h"

#include <atomic>	// the two one-shot proximity diagnostic latches below
#include <typeinfo>	// DescribeKind names the geometry's own type
#include <memory>	// DL-448 lazily built world-area sampling cache
#include <mutex>
#include <vector>

namespace RISE
{
	namespace Implementation
	{
		//! WHERE THE CACHED SIGMA PAIR CAME FROM.  Three states, and a
		//! diagnostic that could not tell the last two apart is why the
		//! `bool m_sigmaExact` it replaces was not enough
		//! (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md §5.6):
		//!
		//!   * `Exact`  -- the fast path, `M^T M = s^2 I` within 1e-9
		//!                 relative (a rotation, a reflection, a uniform
		//!                 scale, or any composition).  Both bounds are
		//!                 exactly `s`, un-nudged.
		//!   * `Jacobi` -- the one-sided Jacobi SVD converged.  The pair is
		//!                 the TRUE extremal singular values to rounding,
		//!                 then WIDENED apart by a RELATIVE, condition-
		//!                 scaled factor (`16 * eps * sigmaMax/sigmaMin`).
		//!                 A fixed ulp count would not do: Jacobi's error
		//!                 is relative and grows with the condition number
		//!                 -- see ComputeSigmaExtremes for the measured
		//!                 counter-example that retired the four-ulp rule.
		//!                 Widening is free in the safe direction, so this
		//!                 is a heuristic tied to the error's shape rather
		//!                 than a proof.
		//!   * `Loose`  -- the sweep cap was hit and the Frobenius /
		//!                 determinant pair stands in.  Sound, and wide:
		//!                 on `scale (3, 1, 0.4)` it is 3.19 / 0.118
		//!                 against a true 3 / 0.4.
		//!
		//! A degenerate transform is not a fourth state: `ComputeSigmaExtremes`
		//! REFUSES it (returns false) before it reaches Jacobi, and the caller
		//! zeroes the pair -- which `DistanceToSurface` and
		//! `SignedDistanceLower` read as a refusal.
		enum class SigmaSource { Exact, Jacobi, Loose };

		//! THE EXTREMAL SINGULAR VALUES of `m`'s upper 3x3, hoisted out of
		//! `Object::FinalizeTransformations`' inline cache fill so a test
		//! can drive it directly -- which is the only way to reach the
		//! `Loose` state deliberately (the sweep cap is never hit by a real
		//! transform, and the log line that names the state is reachable
		//! only through `Object::DistanceToSurface`).
		//!
		//! ONE-SIDED JACOBI, on `M` itself rather than on `M^T M`.  Forming
		//! the Gram matrix squares the condition number, so a 1e-3..1e3
		//! scale range would leave the SMALL singular value with ~1e-4
		//! relative error -- and the small one is exactly the one the query
		//! divides its search radius by.  Rotating the columns of `M` until
		//! they are mutually orthogonal gives every singular value to high
		//! RELATIVE accuracy, which is the property this needs.
		//!
		//! \return FALSE for a degenerate or non-finite linear part, with
		//!         the pair zeroed; TRUE otherwise.
		bool ComputeSigmaExtremes(
			const Matrix4& m,				///< [in] The transform whose upper 3x3 is measured
			const int maxSweeps,			///< [in] Jacobi sweep cap (30 in production; 0 forces `Loose`)
			Scalar& outSigmaMin,			///< [out] Lower bound on the smallest singular value
			Scalar& outSigmaMax,			///< [out] Upper bound on the largest
			SigmaSource& outSource			///< [out] Which of the three branches produced them
			);

		class Object : public virtual IObjectPriv, public virtual Transformable, public virtual Reference
		{
		protected:
			const IGeometry*								pGeometry;
			const IUVGenerator*								pUVGenerator;
			const IMaterial*								pMaterial;
			const IRayIntersectionModifier*					pModifier;
			const IShader*									pShader;
			const IRadianceMap*								pRadianceMap;
			const IMedium*									pInteriorMedium;

			bool											bIsWorldVisible;
			bool											bCastsShadows;
			bool											bReceivesShadows;

			//! How many `csg_object` composites are CONSUMING this object as an
			//! operand.  Orthogonal to `bIsWorldVisible`, which stays the authored
			//! / container visibility -- see IObjectPriv::AddConsumer for why this
			//! cannot be that flag.  Not copied by any clone: a clone's own
			//! AssignObjects re-establishes it.
			unsigned int									nConsumedBy;
			//! How many ancestor `csg_object` composites currently own an
			//! interior_medium (directly or inherited) with no container-level
			//! material override, so this object's material would become the
			//! boundary of that interior medium.  Prevents assigning a
			//! MixMaterial to an already-attached CSG operand.
			unsigned int									nMediumInheritingCsgConsumers;

			Scalar											SURFACE_INTERSEC_ERROR;

			//! Per-object Cycles Object Info attributes stamped onto hits.
			ObjectInfoData									m_objectInfo;

			// Transpose of the inverse matrix, used for normal transformations
			// We do( M^-1)^T instead of M*n because this will work with shears and reflections
			Matrix4											m_mxInvTranspose;

			//! Sign of the tangent-frame chirality flip introduced by
			//! the object transform.  +1 for orientation-preserving
			//! transforms (rotation, translation, positive non-uniform
			//! scale); -1 for orientation-reversing transforms (e.g.
			//! `scale -1 1 1`, mirrored instances).  Computed from the
			//! sign of `det(m_mxFinalTrans)` in FinalizeTransformations()
			//! and applied to `ri.geometric.bitangentSign` at hit time
			//! so tangent-space normal maps render correctly on
			//! mirrored object instances of the same source mesh.
			Scalar											m_tangentFrameSign;

			//! World-area scale |det|^(2/3) of the linear part: EXACT for
			//! rotations / reflections / uniform scales.  Used by GetArea()
			//! whenever m_needsWorldAreaSampling is false.
			Scalar m_worldAreaScale;

			//! DL-448: world-uniform surface sampling under a NON-similarity
			//! transform.  Object-space-uniform samples pushed through a
			//! non-uniform map are NOT uniform in world area: the local area
			//! stretch is J(n) = |det L| |L^-T n| = sqrt(n^T adj(G) n) for the
			//! object-space unit geometric normal n, G = L^T L.  The sampler
			//! draws the geometry's OWN object-area distribution and accepts a
			//! candidate with probability J / Jbound, so the accepted density
			//! is world-uniform for ANY G; pdfPosition = 1/GetArea() with
			//! GetArea() = object area * E[J], so no consumer changes.
			//!  - triangle surfaces (meshes, box, displaced): the object-area
			//!    triangle CDF (geometry-only); J is constant per flat
			//!    triangle, so E[J] and max J are exact per metric;
			//!  - curved shapes: the geometry's own sampler; E[J] by a
			//!    Richardson-extrapolated tessellation, bound sigma1*sigma2
			//!    (rigorous), or a vertex-Lipschitz bound when that would
			//!    accept < 2 % (an open shape; warned).
			//!
			//! CACHING.  GeometryAreaData (keyed by geometry pointer, area and
			//! bounding box -- a keyframed geometry parameter re-keys) holds
			//! everything metric-independent; MetricAreaData (keyed by that
			//! plus G, rotation-invariant so rigid motion re-uses it) holds
			//! E[J] and the bound.  Up to kMaxAreaSlots of each are published
			//! in lock-free atomic slots and OWNED by the object; they are
			//! retired only by PruneWorldAreaSampling(), which
			//! ObjectManager::PrepareForRendering calls once per frame (no
			//! render in flight), and a retired generation is freed only at
			//! the NEXT prune.  Within one frame, past kMaxAreaSlots metrics
			//! (an animated non-uniform scale under motion blur) E[J] comes
			//! per call from the geometry's area-weighted normal histogram
			//! (an approximation, ~1e-3 on the test shapes) with the rigorous
			//! sigma1*sigma2 bound; past kMaxAreaSlots GEOMETRIES in one frame
			//! (a keyframed geometry under motion blur) the object falls back
			//! to |det|^(2/3) and object-uniform sampling, with a warning.
			struct WorldAreaKey
			{
				const IGeometry*		geometry = 0;
				Scalar					geomArea = 0;
				Point3					bbll, bbur;
				Scalar					G[6] = { 0, 0, 0, 0, 0, 0 };	//!< 00 11 22 01 02 12
				bool SameGeometry( const WorldAreaKey& o ) const;
				bool Matches( const WorldAreaKey& o ) const;
			};
			struct GeometryAreaData
			{
				WorldAreaKey			key;					//!< geometry fields only
				bool					triangleSurface = false;
				// triangle surfaces
				TriangleListType		triangles;				//!< object space (sampling)
				std::vector<Vector3>	faceNormals;			//!< unit, per triangle
				std::vector<Scalar>		faceAreas;
				std::vector<Scalar>		objCdf;					//!< normalized object-area CDF
				// curved surfaces: tessellation faces at two details
				std::vector<Vector3>	fineN, coarseN;
				std::vector<Scalar>		fineA, coarseA;
				std::vector<Vector3>	vertexNormals;
				Scalar					maxNormalSpread = 0;
				bool					planar = false;			//!< one normal (either surface kind)
				// both: area-weighted normal histogram (weights > 0)
				std::vector<Vector3>	histN;
				std::vector<Scalar>		histW;
				Scalar					histWSum = 0;
			};
			struct MetricAreaData
			{
				WorldAreaKey			key;
				const GeometryAreaData*	geom = 0;				//!< owned by the object's geometry list
				Scalar					worldAreaScale = 0;		//!< E[J]
				Scalar					bound = 0;				//!< >= sup J
				bool					rejection = false;
				Scalar					K[6] = { 0, 0, 0, 0, 0, 0 };	//!< adj(G)
				//! Triangle surfaces whose rejection would accept < 5 % (a
				//! mesh thin in object space stretched along its thin axis):
				//! the exact WORLD-area triangle CDF for this metric instead.
				std::vector<Scalar>		worldCdf;
			};
			//! What a sampling call needs, by value.
			struct WorldAreaView
			{
				const GeometryAreaData*	geom = 0;
				Scalar					worldAreaScale = 0;
				Scalar					bound = 0;
				bool					rejection = false;
				Scalar					K[6] = { 0, 0, 0, 0, 0, 0 };
				const std::vector<Scalar>*	worldCdf = 0;
			};
			static const unsigned int kMaxAreaSlots = 16;
			void ResetWorldAreaSampling();
			void ComputeWorldAreaKey( WorldAreaKey& key ) const;
			//! False when no view can be had (caller takes the |det|^(2/3) path).
			bool AcquireWorldAreaView( WorldAreaView& view ) const;
			const GeometryAreaData* FindOrBuildGeometryData( const WorldAreaKey& key, const bool mayBuild ) const;
			std::shared_ptr<const GeometryAreaData> BuildGeometryData( const WorldAreaKey& key ) const;
			std::shared_ptr<const MetricAreaData> BuildMetricData( const WorldAreaKey& key, const GeometryAreaData& g ) const;
			std::atomic<bool> m_needsWorldAreaSampling;
			mutable std::atomic<const GeometryAreaData*> m_geomSlots[kMaxAreaSlots];
			mutable std::atomic<const MetricAreaData*> m_metricSlots[kMaxAreaSlots];
			mutable std::mutex m_worldAreaMutex;
			//! Owners (guarded by m_worldAreaMutex); slot i is owned by entry i.
			mutable std::vector<std::shared_ptr<const GeometryAreaData>> m_geomOwned;
			mutable std::vector<std::shared_ptr<const MetricAreaData>> m_metricOwned;
			//! The generation retired by the last prune, freed at the next one.
			mutable std::vector<std::shared_ptr<const GeometryAreaData>> m_geomRetired;
			mutable std::vector<std::shared_ptr<const MetricAreaData>> m_metricRetired;
			mutable std::atomic<bool> m_warnedAreaFallback;
			//! Sticky: set (under m_worldAreaMutex) when this object first owns
			//! a world-area entry.  PruneWorldAreaSampling reads it without the
			//! mutex, so the objects that were never sampled as area lights --
			//! almost all of a large scene -- skip the lock on every prepare.
			mutable std::atomic<bool> m_worldAreaEverOwned;
			mutable std::atomic<unsigned long long> m_rejectionCapHits;
		public:
			//! Retire every cached world-area entry that does not describe the
			//! CURRENT geometry/transform.  Called once per frame from
			//! ObjectManager::PrepareForRendering (single-threaded); frees
			//! only the generation retired by the previous call.
			void PruneWorldAreaSampling() const;
			//! Surface samples whose rejection loop hit its candidate cap
			//! and fell back to an object-uniform point (diagnostic).
			unsigned long long WorldAreaRejectionCapHits() const { return m_rejectionCapHits.load( std::memory_order_relaxed ); }
			//! DL-465: fold a per-thread pose holder's cap hits back into the
			//! shared object when the holder retires, so the shared count
			//! covers time-indexed passes too.
			void AccumulateWorldAreaRejectionCapHits( const unsigned long long n ) const { m_rejectionCapHits.fetch_add( n, std::memory_order_relaxed ); }
		protected:

			//! World-LINEAR scaling of the transform's linear part,
			//! |det|^(1/3) -- the length-measure sibling of
			//! m_worldAreaScale's |det|^(2/3), with the same exactness
			//! story (exact for rotations / reflections / uniform scales,
			//! geometric-mean approximation otherwise) and the same 0 for
			//! a degenerate transform.  Cached by FinalizeTransformations()
			//! and folded into the hit record's
			//! `derivatives.scaleHint` (multiplied: a length) and
			//! `derivatives.curvature` (divided: a 1/length) so the
			//! expression VM's `curv` / `curvR` are per-instance-correct
			//! across two instances of one shared geometry at different
			//! world scales.  See docs/GEOMETRY_SHADING_SIGNALS_DESIGN.md
			//! §5.2.
			//!
			//! NOT folded into `txFootprint.worldWidth` (it briefly was,
			//! during the relief-modifier arc).  That promotion now
			//! applies the FULL forward map to `dpdx`/`dpdy` and
			//! re-derives the mean magnitude, which is exact for any
			//! linear map -- non-uniform scale and shear included --
			//! where this geometric mean under-counted a
			//! `scale 4 0.05 4` panel by 4.31x.  See the FRAME note on
			//! `TextureFootprint` and
			//! docs/TEXTURE_FOOTPRINT_ANALYTIC_DESIGN.md §3.4.
			Scalar											m_worldLinearScale;

			//! EXTREMAL SINGULAR VALUES of the transform's upper 3x3, as
			//! BOUNDS: `m_sigmaMax` is an upper bound on the largest,
			//! `m_sigmaMin` a lower bound on the smallest.  Cached by
			//! FinalizeTransformations(); both 0 for a degenerate
			//! (non-invertible) transform, which makes `DistanceToSurface`
			//! refuse.
			//!
			//! WHY BOUNDS AND NOT THE VALUES.  A point-to-set distance
			//! under an invertible linear map `M` satisfies
			//! `sigmaMin * d_object <= d_world <= sigmaMax * d_object`, and
			//! `proximity`'s one-sided contract (never over-read contact)
			//! needs BOTH ends: the unsigned radius goes IN divided by the
			//! smallest and the answer comes OUT multiplied by the largest
			//! (the SIGNED query reverses the second half -- see
			//! `SignedDistanceLower`).  Three branches produce the pair,
			//! recorded in `m_sigmaSource`:
			//!
			//!   * EXACT when `M^T M = s^2 I` within 1e-12 relative -- a
			//!     rotation, a reflection, a uniform scale, or any
			//!     composition of them.  Both bounds are then `s`,
			//!     un-widened, and the transform costs the query nothing.
			//!     The tolerance was 1e-9 before Phase 3, which tightened
			//!     it: this branch now also decides whether
			//!     `SignedDistanceLower` may flag its answer EXACT, which
			//!     a CSG boundary arm consumes, and at 1e-9 a
			//!     `scale (1, 1, 1 + 7e-10)` passed as "uniform" and
			//!     carried that flag while its single stored value sat
			//!     +2.33e-10 ABOVE the true `sigma_min` AND 4.67e-10 below
			//!     the true `sigma_max` -- unsafe in both directions.  See
			//!     ComputeSigmaExtremes for the arithmetic.
			//!   * JACOBI otherwise, since Phase 3: a one-sided Jacobi SVD
			//!     on `M` gives the TRUE extremal singular values to
			//!     rounding, and the stored pair is WIDENED apart by a
			//!     relative, condition-scaled factor so the inequality
			//!     chain survives that rounding (a fixed ulp count does
			//!     not -- ComputeSigmaExtremes has the counter-example).
			//!     These are still called BOUNDS and the word is earned:
			//!     `x sigmaMax` bounds the world distance and is ATTAINED
			//!     only along the top singular vector, so an anisotropic
			//!     object still over-reports off that direction -- what
			//!     Phase 3 removed is the extra slack of the pair below,
			//!     not the anisotropy itself.
			//!   * LOOSE if the Jacobi sweep cap is hit (no real transform
			//!     does; a test forces it with a zero-sweep budget):
			//!     `sigmaMax <= ||M||_F` (since `||M||_F^2 = sum of
			//!     sigma_i^2`) and `sigmaMin >= |det| / sigmaMax^2` (since
			//!     `|det| = sigmaMin * s2 * s3 <= sigmaMin * sigmaMax^2`),
			//!     which stays valid when the upper bound is substituted
			//!     for the true `sigmaMax`.  Never unsafe, only wider.
			//!
			//! Both 0 for a degenerate (non-invertible) transform, which
			//! makes both distance queries refuse.  The state is logged
			//! once per object so a scene that pays for anisotropy can be
			//! seen to.
			Scalar											m_sigmaMax;
			Scalar											m_sigmaMin;
			//! Which of the three branches above filled the pair.
			SigmaSource										m_sigmaSource;
			//! `m_sigmaSource == SigmaSource::Exact`, DERIVED at the single
			//! site that assigns the source and never written anywhere else.
			//! Kept as its own field because the exactness question --
			//! "may `SignedDistanceLower` forward its geometry's exactness
			//! flag?" -- is a two-state one, and spelling it out here keeps
			//! that read from having to know the enum's shape.
			bool											m_sigmaExact;
			//! One-shot latch for the loose-bound diagnostic, so an
			//! anisotropically-scaled object says so once -- for the life of
			//! the object, not once per query on every render thread AND not
			//! once per FinalizeTransformations() call.  NOT re-armed on a
			//! re-finalize (an animation frame, a hierarchy re-bake, an editor
			//! edit): it used to be, which made a parented or keyframed
			//! anisotropic object log the warning once per frame instead of
			//! once per object, contradicting this comment and the design's
			//! promise (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md §5.2) -- see
			//! Object::FinalizeTransformations for the fix.
			//!
			//! ATOMIC, and that is not decoration.  `DistanceToSurface` is
			//! called from every render thread at once, so a plain
			//! `mutable bool` here is an unsynchronised write to shared
			//! state -- a data race by the language's own definition, which
			//! a sanitiser reports and which lets two threads both read
			//! false and both print.  `exchange` makes "was I the first"
			//! one indivisible question, and the fast path stays a single
			//! relaxed load.
			mutable std::atomic<bool>						m_sigmaLooseWarned;

			//! The SAME one-shot latch for the REFUSAL diagnostic: an
			//! object whose geometry family has no closed-form distance
			//! (a CSG composite, a Bezier patch, a RAW mesh, a heightfield
			//! SDF, an SDF whose bracket did not close within budget)
			//! contributes nothing to `proximity` and says so ONCE, which
			//! is what the design's §2 promises and what
			//! IObjectManager::NearestOtherSurface's contract comment
			//! repeats.  Per OBJECT rather than per family, because the
			//! author's question is "which chunk in my scene went quiet",
			//! and per object is the granularity that answers it.
			//!
			//! Latched here but PRINTED by the manager
			//! (`NoteDistanceRefusal` only reports whether this call won
			//! the latch): an Object carries no name -- the manager owns
			//! the name-to-object map -- and a diagnostic that cannot name
			//! the chunk is one an author cannot act on.
			mutable std::atomic<bool>						m_distanceRefusalWarned;
			//! Packed ((PatchCertificateEpoch mod 2^31) << 32) | (1 if clear-refractor
			//! open patch sheet, else 0), or -1 before first evaluation / after
			//! geometry or material mutation.  Ensures standalone open Bezier/bilinear
			//! dielectric objects stamp `bProvablyNoInterior` on the very first ray
			//! even without a prior `ObjectManager::PrepareForRendering()` pass, while
			//! keeping opaque patch objects completely certification-free.
			mutable std::atomic<long long>					m_patchCertState{ -1 };
			bool											m_isCsgObject{ false };
			bool											m_mayAffectIorCatalog{ false };

			void RefreshIorCatalogFlag();

			virtual ~Object( );

			//! Copies this object's mutable snapshot state into `dst` (a
			//! freshly-constructed clone): the cloned material leaf, the
			//! addref-shared immutable leaves, the value flags, and the full
			//! transform state.  Does NOT touch geometry (set by the
			//! subclass ctor) or CSG operands (set by CSGObject).  Shared by
			//! Object::CloneSnapshot and CSGObject::CloneSnapshot.
			void CopySnapshotStateInto( Object& dst, const bool bCloneMaterial = true ) const;

			//! DL-465: this object's time-indexed slot for the current
			//! motion-blur pass, or -1 (always, outside such a pass, and for
			//! every object that does not move).  See TimeIndexedView.h.
			int												m_timeSlot = -1;

			//! DL-465: the calling render thread's posed clone of this
			//! object, or null (answer from this object).  One member
			//! branch for a static object.
			inline const Object* TimeClone() const { return m_timeSlot >= 0 ? TimeIndexed::Lookup<Object>( m_timeSlot ) : nullptr; }

		public:
			//! DL-465: set / clear the time-indexed slot.  Called only by the
			//! frame's time-indexed view, on the rendering thread, before the
			//! workers start and after they join.
			inline void SetTimeSlot( const int slot ) { m_timeSlot = slot; }
			inline int GetTimeSlot() const { return m_timeSlot; }

			//! DL-465: a POSE HOLDER for one render thread: a fresh Object
			//! sharing (addref) this object's geometry, material, modifier,
			//! shader, radiance map, interior medium and UV generator, with
			//! a copy of every flag and the full transform state (building
			//! blocks, finalized matrices, parent world, world-area caches),
			//! so re-posing it (SetIntermediateValue + RegenerateData, or a
			//! parent-composed FinalizeTransformations) computes exactly what
			//! the same calls on this object would.  Unlike CloneSnapshot the
			//! material is SHARED, not cloned: the holder is a transform, not
			//! an independent document snapshot.  Only for plain Objects;
			//! CSGObject is not time-indexed.
			Object* ClonePoseHolder() const;
			Object( );
			Object( const IGeometry* pGeometry_ );

			virtual IObjectPriv* CloneFull() override;
			virtual IObjectPriv* CloneGeometric() override;

			//! feature/gui-snapshot-prototype: deep-copy the MUTABLE state
			//! of this object into a fresh Object that is INDEPENDENT of
			//! later live mutation.
			//!
			//! VIRTUAL (not a new IObjectPriv interface virtual — this is a
			//! method on the internal concrete Implementation::Object, added
			//! at the end of Object's own vtable, so it carries no public /
			//! abstract-interface ABI risk).  It MUST be virtual so a
			//! CSGObject is snapshot-cloned AS a CSGObject (operands +
			//! operation preserved) rather than sliced to a plain Object by
			//! the base implementation — see CSGObject::CloneSnapshot.
			//!
			//! What is COPIED (so a later TranslateObject + finalize on
			//! the live object does NOT change the clone):
			//!   - every transform building block (position / orientation
			//!     / scale / stretch matrices + the whole transform stack)
			//!   - the finalized matrices (m_mxFinalTrans /
			//!     m_mxInvFinalTrans / m_mxInvTranspose / sign)
			//! What is CLONED to an INDEPENDENT instance (mutable LEAF —
			//! the editor rebinds its painter slots in place):
			//!   - material (via CloneMaterialForSnapshot; sub-painters
			//!     addref-shared)
			//! What is SHARED via addref (immutable / non-property-edited
			//! leaves):
			//!   - geometry, modifier, shader, radiance map, interior
			//!     medium, UV generator (see SnapshotLeafClone.h for why
			//!     shader / medium are addref-shared in increment A and the
			//!     residual deferred to increment B).
			//! Plus the cheap value flags (visibility / shadows / eps).
			//!
			//! CloneFull() is unsuitable for a snapshot: it re-runs the
			//! Assign* setters but copies NONE of the transform state, so
			//! a CloneFull'd object starts at identity and would not
			//! reflect the live object's pose at snapshot time.
			virtual Object* CloneSnapshot() const;

			virtual bool AssignMaterial( const IMaterial& pMat ) override;
			virtual bool AssignGeometry( const IGeometry& pGeom ) override;
			virtual bool AssignModifier( const IRayIntersectionModifier& pMod ) override;
			virtual bool AssignShader( const IShader& pShader ) override;
			virtual bool AssignRadianceMap( const IRadianceMap& pRadianceMap ) override;
			virtual bool AssignInteriorMedium( const IMedium& medium ) override;
			virtual void ClearInteriorMedium() override;
			// Clear an optional slot back to "unset" (matches a full derive of a chunk that
			// omits the slot / sets it "none").  Now on IObjectPriv -- the CST incremental
			// apply clears REMOVED slots through the interface -- added at the END of that
			// vtable, so unlike the mid-vtable insertion the original P1-#9 note avoided, no
			// existing slot shifts (out-of-tree caller offsets unchanged).
			virtual void ClearShader() override;
			virtual void ClearMaterial() override;
			virtual void ClearModifier() override;
			virtual void ClearRadianceMap() override;
			virtual void ClearGeometry() override;

			virtual void IntersectRay( RayIntersection& ri, const Scalar dHowFar, const bool bHitFrontFaces, const bool bHitBackFaces, const bool bComputeExitInfo ) const override;
			virtual bool IntersectRay_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const bool bHitFrontFaces, const bool bHitBackFaces ) const override;

			//! An object CONSUMED by a `csg_object` is never world-visible, whatever
			//! its own flag says: it is a term in someone else's boolean expression.
			//! The two states are kept apart so a composite's teardown restores
			//! exactly what it took, and takes nothing away from a second composite
			//! that is still consuming the same operand.
			virtual bool IsWorldVisible() const override { return bIsWorldVisible && nConsumedBy == 0; }
			virtual void SetWorldVisible( bool b ) override
			{
				if( bIsWorldVisible != b ) {
					bIsWorldVisible = b;
					if( m_mayAffectIorCatalog || m_isCsgObject ) {
						BumpMaterialBindingEpoch();
					}
				}
			}

			virtual void AddConsumer() override { ++nConsumedBy; }
			//! The clamp keeps an unbalanced release from wrapping an `unsigned int`
			//! to 4 billion, which would pin the operand invisible forever.  But a
			//! release with nothing to release is ITSELF the failure this count
			//! exists to prevent, one composite earlier: the balance is off, so some
			//! LATER release will drive a still-consumed operand to zero and it will
			//! render as a standalone shape beside the composite that owns it.
			//! Saturating silently turns that into an unexplained extra shape in a
			//! render; out of line so the diagnostic can reach GlobalLog without
			//! this header pulling it in.
			virtual void RemoveConsumer() override;
			virtual bool IsConsumed() const override { return nConsumedBy != 0; }
			inline bool IsSharedConsumerTarget() const { return nConsumedBy > 1; }
			inline bool HasMediumInheritingCsgConsumer() const { return nMediumInheritingCsgConsumers != 0; }
			virtual void AdjustMediumInheritingCsgConsumers( int delta )
			{
				if( delta > 0 ) {
					nMediumInheritingCsgConsumers += static_cast<unsigned int>( delta );
				} else if( delta < 0 ) {
					const unsigned int dec = static_cast<unsigned int>( -delta );
					nMediumInheritingCsgConsumers = ( nMediumInheritingCsgConsumers > dec )
						? ( nMediumInheritingCsgConsumers - dec ) : 0;
				}
			}

			virtual bool DoesCastShadows() const override { return bCastsShadows; }
			virtual bool DoesReceiveShadows() const override { return bReceivesShadows; }

			virtual void SetSurfaceIntersecError( Scalar d ) override { SURFACE_INTERSEC_ERROR = d; }
            // Internal geometry replay reads the authored launch-point backoff.
            Scalar GetSurfaceIntersecError() const { return SURFACE_INTERSEC_ERROR; }
            bool UsesNativeTextureChart() const { return pUVGenerator == nullptr; }
            const IUVGenerator* SMSUVGenerator() const { return pUVGenerator; }
			virtual bool SetUVGenerator( const IUVGenerator& pUVG ) override;
			virtual void SetShadowParams( const bool bCasts, const bool bReceives ) override;

			virtual const IMaterial* GetMaterial() const override;
			virtual const IShader*   GetShader() const override { return pShader; }
			virtual const IGeometry* GetGeometry() const override { return pGeometry; }

			//! IObject::SelfHitRootFloor -- forward to the geometry, which is
			//! the thing that actually owns the gate.  Our local frame IS the
			//! geometry's object space (Object::IntersectRay hands the geometry
			//! exactly this frame, with a unit-normalized local direction), so
			//! the arguments pass straight through.  With no geometry assigned
			//! the base default (the generic floor) is the honest answer.
			virtual Scalar SelfHitRootFloor(
				const Point3&  localOrigin,
				const Vector3& localDir,
				const Vector3& localNormal
				) const override
			{
				return pGeometry
					? pGeometry->SelfHitRootFloor( localOrigin, localDir, localNormal )
					: IObject::SelfHitRootFloor( localOrigin, localDir, localNormal );
			}
			//! IObject::DistanceToSurface -- the transform layer of the
			//! `proximity(r)` query (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md
			//! §5.2).  Maps the world point into the geometry's own space,
			//! asks the geometry, and maps the answer back through the
			//! sigma bounds cached by FinalizeTransformations.  Refuses on
			//! a degenerate transform, on a geometry with no closed form,
			//! and on a geometry that refuses.
			virtual bool DistanceToSurface(
				const Point3& ptWorld,
				const Scalar maxDistWorld,
				Scalar& outDist
				) const override;

			//! IObject::SignedDistanceLower -- the transform layer of the
			//! SIGNED query (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md §5.6).
			//! Same point mapping and same `/sigmaMin` radius conversion as
			//! the unsigned query, but the magnitude comes back multiplied
			//! by `sigmaMin` rather than `sigmaMax` -- the lower bound's
			//! safe direction.  The geometry's exactness flag survives ONLY
			//! under a similarity transform.
			virtual bool SignedDistanceLower(
				const Point3& ptWorld,
				const Scalar maxDistWorld,
				Scalar& outSigned,
				bool& outExact
				) const override;

			//! THE CACHED SIGMA PAIR, exposed for tests only.  Nothing in
			//! the engine reads these -- the two distance queries use the
			//! members directly -- but a gate that asserts "the search
			//! radius inflation fell from 8.47x to 2.5x" has to be able to
			//! see the number it is asserting about.
			Scalar SigmaMin() const { return m_sigmaMin; }
			Scalar SigmaMax() const { return m_sigmaMax; }

			//! IObject::DescribeKind -- the geometry's own type name, which
			//! is what the proximity refusal diagnostic used to obtain by
			//! calling `typeid` on it directly.
			virtual const char* DescribeKind() const override
			{
				return pGeometry ? typeid( *pGeometry ).name() : "(no geometry)";
			}

			virtual unsigned long long ShapeRevision() const override;

			//! IObject::NoteDistanceRefusal -- wins the one-shot latch
			//! exactly once per object.  See `m_distanceRefusalWarned`.
			virtual bool NoteDistanceRefusal() const override
			{
				// Fast path FIRST, and relaxed: after the single winning
				// call this is one load on a line nobody writes again, which
				// is what keeps a scene full of refusing neighbours from
				// paying a read-modify-write per candidate per hit.
				if( m_distanceRefusalWarned.load( std::memory_order_relaxed ) ) {
					return false;
				}
				return !m_distanceRefusalWarned.exchange( true, std::memory_order_relaxed );
			}

			virtual const IRayIntersectionModifier* GetModifier() const override { return pModifier; }
			virtual const IRadianceMap* GetRadianceMap() const override { return pRadianceMap; }

			//! Deferred-realization (IObject): realize our geometry's lazy build
			//! work.  No-op for cheap geometries; bakes a deferred DisplacedGeometry.
			virtual void Realize() const override;
			virtual const IMedium* GetInteriorMedium() const override;

			virtual bool ComputeAnalyticalDerivatives(
				const Point2& uv,
				Scalar        smoothing,
				Point3&       outWorldPosition,
				Vector3&      outWorldNormal,
				Vector3&      outWorldDpdu,
				Vector3&      outWorldDpdv,
				Vector3&      outWorldDndu,
				Vector3&      outWorldDndv
				) const override;
			virtual void UniformRandomPoint( Point3* point, Vector3* normal, Point2* coord, const Point3& prand ) const override;
			virtual void SampleAreaLightPoint( Point3*, Vector3*, Point2*, const Point3&, bool&, bool&, RISEPel& ) const;
			virtual Scalar GetArea( ) const override;

			virtual const BoundingBox getBoundingBox() const override;

			virtual void ResetRuntimeData() const override;

			//! Object overrides ONLY the parent-composed overload, never the
			//! no-argument one: Transformable's no-argument form delegates
			//! here, so there is exactly ONE code path that refreshes
			//! m_mxInvTranspose / m_tangentFrameSign / m_worldAreaScale.  An
			//! override of the no-argument form instead would leave those three
			//! caches STALE for every hierarchy-composed finalize -- which is
			//! wrong normals, wrong mirrored-tangent handedness, and wrong
			//! emitter / SSS position PDFs (the world-area Jacobian bug fixed
			//! 2026-08-13).
			void FinalizeTransformations( const Matrix4& parentWorld ) override;
			using Transformable::FinalizeTransformations;   // keep the no-arg overload visible

			//! DL-465: render-time readers of the world transform (the light
			//! sampler, IOR-stack seeding, SMS) see the calling thread's pose.
			Matrix4 const GetFinalTransformMatrix( ) const override
				{ const Object* c = TimeClone(); return c ? c->m_mxFinalTrans : m_mxFinalTrans; }
			Matrix4 const GetFinalInverseTransformMatrix( ) const override
				{ const Object* c = TimeClone(); return c ? c->m_mxInvFinalTrans : m_mxInvFinalTrans; }

			static inline std::atomic<unsigned long long>& MaterialBindingEpochCounter()
			{
				static std::atomic<unsigned long long> epoch( 1 );
				return epoch;
			}
			static inline unsigned long long MaterialBindingEpoch()
			{
				return MaterialBindingEpochCounter().load( std::memory_order_acquire );
			}
			static inline void BumpMaterialBindingEpoch()
			{
				MaterialBindingEpochCounter().fetch_add( 1, std::memory_order_acq_rel );
			}

			void SetObjectInfo( const ObjectInfoData& info ) override
			{
				Transformable::PreparedExternalMutationScope mutation;
				if( !mutation.IsValid() ) return;
				m_objectInfo = info;
			}
			const ObjectInfoData* GetObjectInfo() const override { return &m_objectInfo; }
			const Matrix4* GetFinalTransformMatrixPtr() const override
				{ const Object* c = TimeClone(); return c ? &c->m_mxFinalTrans : &m_mxFinalTrans; }
			const Matrix4* GetFinalInverseTransformMatrixPtr() const override
				{ const Object* c = TimeClone(); return c ? &c->m_mxInvFinalTrans : &m_mxInvFinalTrans; }
		};
	}
}

#endif
