//////////////////////////////////////////////////////////////////////
//
//  BDPTVertex.h - Vertex data structure for Bidirectional Path
//  Tracing.
//
//  Each vertex stores everything needed for connection evaluation
//  and MIS weight computation:
//
//  - Geometric data (position, normal, ONB) for BSDF evaluation
//    and geometric term computation.
//  - Material pointer for BSDF/SPF lookups during connections.
//  - Cumulative throughput (alpha) from the subpath origin, used
//    directly in the full path contribution formula.
//  - Forward PDF (pdfFwd) in area measure: the probability of
//    generating this vertex during subpath construction.
//  - Reverse PDF (pdfRev) in area measure: the probability of
//    generating this vertex if the subpath were traced in the
//    opposite direction.  Filled retroactively after the next
//    vertex is generated, since it requires the outgoing direction.
//  - isDelta flag: marks specular (delta) interactions so the MIS
//    weight computation can skip strategies that cannot generate
//    this vertex through explicit connections.
//
//  Env (infinite-area) light vertices
//  ----------------------------------
//  A LIGHT vertex with `pEnvLight != 0` represents the
//  environment / IBL "at infinity".  See IsInfiniteLight().  For
//  these vertices, `position` stores the disc-projection on the
//  bounding sphere (bookkeeping for distance computations to
//  neighbour vertices), `geomNormal` stores the inward-facing
//  emission normal `-wi`, and **`pdfFwd` / `pdfRev` are in
//  solid-angle measure (sr^-1) at the env vertex itself** — the
//  area-Jacobian (cos / dist^2) is skipped when an env vertex is
//  the destination of a measure conversion (PBRT-v4 §15.5.2
//  `ConvertDensity` convention).  See `BDPTUtilities::ConvertDensity`
//  for the canonical helper.  All NON-env vertices remain in area
//  measure as before.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 20, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef BDPT_VERTEX_
#define BDPT_VERTEX_

#include "../Utilities/Math3D/Math3D.h"
#include "../Utilities/OrthonormalBasis3D.h"
#include "../Utilities/Color/Color.h"
#include "../Intersection/RayIntersectionGeometric.h"	// SurfaceDerivativesInfo / TextureFootprint, and (transitively) SurfaceSignalInfo
#include "../Interfaces/ISPF.h"						// ScatteredRay::ScatRayType (DL-125, `scatterType` below)

namespace RISE
{
	class IMaterial;
	class IMedium;
	class IPhaseFunction;
	class IObject;
	class ILight;
	class IRadianceMap;

	struct BDPTVertex
	{
		/// Vertex classification.
		///
		/// MEDIUM vertices represent volumetric scatter events inside
		/// participating media.  Unlike SURFACE vertices they carry no
		/// material — the angular scattering distribution comes from the
		/// phase function (pPhaseFunc) instead of a BSDF.  Medium
		/// vertices are always connectible and never delta (for smooth
		/// phase functions such as isotropic or Henyey-Greenstein).
		///
		/// In the generalized area-measure PDF (Veach thesis Ch. 11),
		/// sigma_t at the scatter point replaces |cos(theta)| in the
		/// solid-angle-to-area Jacobian:
		///   surface:  pdfArea = pdfDir * |cos| / dist^2
		///   medium:   pdfArea = pdfDir * sigma_t / dist^2
		/// This is stored via sigma_t_scalar and used by the MIS weight
		/// computation.  See BDPTIntegrator.cpp for the full derivation.
		enum Type
		{
			CAMERA = 0,
			LIGHT,
			SURFACE,
			MEDIUM			///< Volumetric scatter event inside participating media
		};

		Type					type;

		// ---------------------------------------------------------------
		// Surface state mirrored from RayIntersectionGeometric — the fields
		// in this block PLUS the per-vertex-color block below (vColor,
		// bHasVertexColor) AND the shading-input block after it
		// (derivatives, signals, txFootprint).  When adding any new
		// mirrored field, also update
		// PathVertexEval::PopulateRIGFromVertex AND extend
		// tests/BDPTVertexRIGRebuildTest.cpp with a sentinel assertion.
		// See the contract block above PopulateRIGFromVertex for the
		// failure mode this protocol prevents.
		// ---------------------------------------------------------------
		Point3					position;
		Vector3					normal;			///< Shading normal (Phong-interpolated, possibly bump/normal-mapped).
												///< Use for BSDF eval / sample / pdf and the BSDF cosine factor.
		Vector3					geomNormal;		///< Reported geometric normal, independent of Phong / bump.
												///< May be ray-facing (DL-70), deliberately retained for emitters;
												///< it is NOT an outward-normal entry/exit certificate.
												///< Geometric-area density Jacobians use its absolute cosine.
												///< Area BSDF responses convert the shading measure separately
												///< (DL-224). Even an analytic primitive differs from `normal`
												///< after a relief, glint or normal-map modifier.
		OrthonormalBasis3D		onb;
		OrthonormalBasis3D		coatDecodeOnb;	///< DL-302: frame the coat normal decodes in (the independent shader-direction UV frame, else the pre-modifier frame); valid iff bHasCoatDecodeOnb
		bool					bHasCoatDecodeOnb;
		Point2					ptCoord;		///< Texture coordinate at intersection (for painter evaluation)
		Point2					ptCoord1;		///< Secondary texture coordinate (TEXCOORD_1 from glTF; mirrors RayIntersectionGeometric::ptCoord1)
		bool					bHasTexCoord1;	///< True iff this vertex came from a mesh that carried a TEXCOORD_1 array (gates TexCoord1Painter)
		Point3					ptObjIntersec;	///< Object-space intersection point (for 3D procedural painters)
		const IMaterial*		pMaterial;		///< NULL for camera/light endpoints
		const IObject*			pObject;		///< NULL for camera/light endpoints

		/// Per-vertex color interpolated by the geometry at the hit point
		/// (linear ROMM RGB; see RISEPel).  Captured during subpath
		/// generation and replayed into the reconstructed
		/// RayIntersectionGeometric on connection / merge so the
		/// VertexColorPainter sees the same color it would on a direct PT
		/// path.  bHasVertexColor mirrors the intersection field of the
		/// same name; false for camera / light / medium vertices and for
		/// surface hits on geometry without per-vertex colors.
		RISEPel					vColor;
		bool					bHasVertexColor;

		// ---------------------------------------------------------------
		// SHADING-INPUT STATE mirrored from RayIntersectionGeometric.
		// Unlike the block above (which a BSDF reads for geometry), these
		// three are what a PAINTER reads: the expression VM's `curv` /
		// `curvR` come from `derivatives`, its `occlusion(r)` /
		// `thickness(r)` / `convexity(r)` / `proximity(r)` / `interior(r)`
		// from `signals`, and its `fw` / `fwo` footprint-fade from
		// `txFootprint`.
		//
		// They are carried because BDPT / VCM / MLT **sample** the
		// continuation direction against the live record the object
		// manager stamped and then **price** that same sample — forward
		// throughput, every (s,t) connection, every MIS reverse pdf,
		// every VCM merge at the eye vertex — against the record
		// `PathVertexEval::PopulateRIGFromVertex` rebuilds from this
		// vertex.  Without them one material was sampled with its true
		// roughness and weighted with the neutral one, which is a bias,
		// not a flat mask (docs/SIGNALS_UNDER_BIDIRECTIONAL_TRANSPORT.md
		// §1 and §3).
		//
		// Populated ONLY at the two surface-from-intersection vertex
		// sites (the eye and light subpath generators), straight from
		// `ri.geometric` after `ri.pModifier->Modify`.  Camera, light,
		// env and medium vertices keep the defaults — an honest "no
		// surface".  BSSRDF entry vertices keep them too (design §10
		// residual: PT builds its entry record by hand the same way, so
		// that one is integrator-consistent).
		// ---------------------------------------------------------------
		SurfaceDerivativesInfo	derivatives;	///< dpdu/dpdv/dndu/dndv + scaleHint + the direct SDF curvature + the texcoord chart map
		SurfaceSignalInfo		signals;		///< the geometry-signal channel: own-surface half (provider, primId, barycentrics) AND cross-object half (pScene/pSelf/ptWorld)
		TextureFootprint		txFootprint;	///< pixel footprint (DL-14, docs/DEBT_LEDGER.md): non-zero on the depth-0 EYE vertex, because `ICamera::GenerateRay` unconditionally stamps Igehy differentials onto the camera ray every rasterizer shares, and zero everywhere else -- identical to PT's own footprint, which likewise only ever reaches the primary hit (no ray carries differentials after a scattering bounce, in ANY integrator).  A light-traced (t == 1) camera connection shades a COPY of its light endpoint stamped with the footprint of the pixel it lands in (PathVertexEval::WithPixelFootprint, DL-14 / DL-402); the stored light vertex itself keeps zero. An earlier revision of this comment claimed the field was always zero here ("they emit no ray differentials"); that was never true of the depth-0 vertex and was refuted by direct render measurement -- see the doc for the numbers
		const Matrix4*			pmxWorldToObject;	///< Group 7 space transforms: world->object matrix at hit (or null for CSG/non-surface)
		const Matrix4*			pmxObjectToWorld;	///< Group 7 space transforms: object->world matrix at hit (or null for CSG/non-surface)
		const ICamera*			pCamera;			///< Group 7 space transforms: live scene camera at hit
		const ObjectInfoData*	pObjectInfo;		///< Per-object Cycles Object Info metadata (`osl_object_*`)

		RISEPel					throughput;		///< Cumulative throughput from subpath origin (alpha_i)
		Scalar					throughputNM;	///< Spectral throughput for a single wavelength
		Scalar					pdfFwd;			///< Forward PDF in the vertex's canonical measure: surface area, collision volume, or sky solid angle
		Scalar					pdfRev;			///< Reverse PDF in the same canonical measure (filled during MIS weight computation)

		/// Joint emission / directional importance PDF at path endpoints, consumed
		/// by the VCM post-pass when it recovers per-vertex dVCM/dVC/dVM
		/// running quantities from this vertex's canonical-measure pdfFwd.
		/// - Light endpoint (vertex 0 on a light subpath): pdfSelect *
		///   pdfPosition * pdfDirection — the joint emission density.
		///   For environment lights this is q * pSky * pDisc, while
		///   pdfFwd is the marginal q * pSky.
		/// - Camera endpoint (vertex 0 on an eye subpath): pdfCamDir — the
		///   camera's directional importance PDF in solid-angle measure.
		/// - All other vertices: unused; leave at zero.
		/// BDPT itself never reads this field; it only exists to feed the
		/// VCM integrator.
		Scalar					emissionPdfW;

		/// Cached generator-side cosine used by the VCM post-pass when
		/// inverting the area-measure PDF conversion back to solid angle.
		///   pdf_solidAngle = pdf_area * distSq / |cosAtGen|
		/// - Light endpoint (vertex 0): |n_light . direction_out|.
		/// - Camera endpoint (vertex 0): 1.0 (sentinel; camera init uses
		///   emissionPdfW directly).
		/// - Surface vertices: absCosIn of the incoming ray at this vertex.
		/// - Medium vertices: 0 (sentinel; VCM uses sigma_t_scalar instead).
		/// - BSSRDF / random-walk SSS exit vertices: 0 (sentinel; the
		///   post-pass terminates the recurrence on these).
		/// BDPT itself never reads this field; it only exists to feed the
		/// VCM integrator.
		Scalar					cosAtGen;

		/// Per-vertex light-selection probability, separable from the
		/// joint `pdfFwd` / `emissionPdfW` storage above.  Populated on
		/// LIGHT endpoint (vertex 0 on a light subpath) with the value
		/// `LightSampler::SampleLight` returned in `LightSample::pdfSelect`
		/// — env-rooted subpaths get `cachedEnvSelectProb`, alias-table-
		/// rooted subpaths get `(1 - cachedEnvSelectProb) × aliasTable.Pdf
		/// (idx)`.  Defaults to 1.0 elsewhere; preserves SmallVCM
		/// invariance on non-light vertices and on integrators that don't
		/// thread selection probability through.
		///
		/// The selection probability is already included in root and
		/// joint emission densities. VCM keeps those joint densities:
		/// an eye-generated alternative never selects this light.
		Scalar					pdfSelect;

		/// TRUE iff this vertex's `pdfRev` is a GENUINE zero -- "the
		/// light-sampling family of strategies has zero density here" --
		/// rather than the delta-vertex zero that `MISWeight`'s remap0
		/// convention exists to paper over.
		///
		/// WHY IT EXISTS.  `MISWeight` maps a zero pdf to 1 (`pdfR =
		/// (v.pdfRev != 0) ? v.pdfRev : 1`) so the ratio chain survives a
		/// DELTA vertex, whose `SPF::Pdf` legitimately returns 0 while the
		/// strategy through it still exists.  That remap cannot distinguish
		/// a delta zero from a "this strategy does not exist" zero.  BDPT's
		/// (s=0) strategy hits the second kind whenever the emitter the eye
		/// path landed on is NOT in the NEE light set -- `CanBeAreaLight()
		/// == false` (e.g. an SDF with proven missed-feature cells) or a
		/// null-geometry CSG emitter LuminaryManager refused -- so
		/// `pdfSelect * pdfPosition` is exactly 0.  Remapped to 1, that
		/// zero manufactures a PHANTOM NEE strategy (and, because the walk
		/// multiplies ratios cumulatively, a phantom s>=2 light-tracing
		/// family behind it) in the power-heuristic denominator, giving the
		/// ONLY strategy that can generate the path a weight of
		/// 1/(1 + r^2 + ...) < 1 where PT and VCM both give 1.  Measured on
		/// a floor lit by such an emitter, that is a ~2000x energy deficit
		/// (BDPTPhantomStrategyWeightTest) -- the eye-path pdfFwd there is
		/// the small cosine-hemisphere area density, so r = 1/pdfFwd is
		/// large.
		///
		/// CONTRACT.  Set ONLY by the (s=0) emitter-hit strategy, on the eye
		/// END vertex, alongside the `pdfRev` it just computed, and restored
		/// with it before that strategy returns -- exactly like `pdfRev`,
		/// this is scratch state for one MISWeight call, never a persistent
		/// property of a generated subpath.  It is set when the emitter is
		/// NOT in the light table SampleLight() draws from, which since
		/// DL-348 is exactly when `PdfSelectLuminary` is zero; see the
		/// set-site comment in BDPTIntegrator.cpp.
		///
		/// RELATIONSHIP TO isDelta: none -- the flag's correctness does not
		/// depend on the vertex's delta-ness, and nothing here assumes it is
		/// never set on a delta vertex (an emissive material wrapping a
		/// specular BSDF can present a delta eye end).  Either way the
		/// answer is the same: the flag says no light subpath can be rooted
		/// on this emitter, which is a property of the EMITTER's membership
		/// in the light set, independent of the lobe sampled at the vertex
		/// -- so terminating the ratio chain is right in both cases.  Delta
		/// weights elsewhere are untouched because the flag is never set on
		/// any vertex other than the (s=0) eye end.  Consumed by
		/// `BDPTIntegrator::MISWeight`'s eye-side walk.
		///
		/// DL-430: a zero `pdfRev` generated by a non-delta, connectible
		/// neighbour VERTEX is recognised by `MISWeight` from that
		/// generator itself and needs no flag; this flag remains because
		/// the (s=0) eye end's `pdfRev` is generated by the light-sampling
		/// process, not by a vertex.  That break assumes an SPF's aggregate
		/// `Pdf` support equals its sampler's support (see `MISWeight`'s
		/// "EXACTNESS PREMISE" note): `pdfFwd` has a per-lobe fallback where
		/// the aggregate reads ~0, `pdfRev` has none.
		bool					lightSamplingStrategyAbsent;
		unsigned int			volumeBounces;	///< Cumulative volume scatter bounces along subpath up to this vertex (default 0)

		bool					isDelta;		///< True if the sampled interaction at this vertex is a delta distribution
		/// DL-125.  WHICH LOBE the sampler actually selected at this vertex
		/// (`ScatteredRay::type` of the chosen `ScatteredRay`), or
		/// `eRayUnknown` where no scatter was recorded (endpoints, medium
		/// vertices, the last vertex of a walk).
		///
		/// A SAMPLING RECORD, not surface state: `PathVertexEval::
		/// PopulateRIGFromVertex` deliberately does NOT copy it (there is
		/// no `RayIntersectionGeometric` field for it), so the
		/// BDPTVertex/RIG field-parity contract above does not apply and
		/// `tests/BDPTVertexRIGRebuildTest.cpp` needs no sentinel for it.
		///
		/// Consumed by `BDPTIntegrator::RecomputeSubpathThroughputNM`,
		/// which needs it to ask `ISPF::EvaluateKrayNM` for the SELECTED
		/// lobe's own companion-wavelength weight instead of forming a
		/// ratio of the material's AGGREGATE BSDF. Those ratios need not
		/// have the same wavelength dependence at a multi-lobe SPF;
		/// common spectral dependence can also make them coincide.
		ScatteredRay::ScatRayType	scatterType;

		/// DL-471: the scatter type this vertex's own continuation was
		/// COUNTED as by its walk's per-type bounce cap
		/// (`max_diffuse_bounce` & co., PathTransportUtilities::
		/// ExceedsBounceLimitForType); `eRayUnknown` when the walk counted
		/// nothing here (an endpoint, a medium vertex, a subsurface jump,
		/// the light walk's FREE first vertex -- see BDPTUtilities::
		/// JoinedTypeCapStatus).  It is `pScat->type` at the walk's cap
		/// check: the selected lobe's type, or -- when guiding SUBSTITUTED
		/// the direction -- the guide placeholder's `eRayDiffuse` (the walk
		/// continues on `guideTemplateRay`), which is how PT counts a guide
		/// draw too (DL-483 item 2).  `scatterType` instead records
		/// `eRayUnknown` there.  Read only by the per-path per-type cap
		/// check; no RayIntersectionGeometric counterpart.
		ScatteredRay::ScatRayType	capType;

		/// Sampler-input distance from the live ray origin to this hit,
		/// including the generators' ray advance. Used ONLY by companion
		/// throughput replay (DL-222), not connection BSDF reconstruction
		/// (DL-223). Endpoints, media and BSSRDF entries do not consume it.
		Scalar scatterIncomingDistance;
		bool isLightSubpathVertex;
		bool					isConnectible;	///< True if material has at least one non-delta BxDF component
		bool					isBSSRDFEntry;	///< True if this vertex is a BSSRDF re-emission point (Sw vertex)
		/// DL-408 (review rounds 2-3): on an SSS exit vertex whose
		/// continuation is a CONTACT launch against an opaque, shadow-casting
		/// body (`BSSRDFSampling::ContactCovers`), the whole outward
		/// hemisphere is covered by that body's surface at zero distance, so
		/// every CONNECTION with this vertex as an endpoint is occluded (as
		/// the gap twin's is, by the body's near face); its other hemisphere
		/// carries Sw = 0.  The exit's own offset position can lie past that
		/// surface (1e-6 below the inside floor of a closed room), where a
		/// visibility ray would wrongly see past it; the connection
		/// strategies read this flag instead.  Emission at a contact hit
		/// (s = 0) is not a connection and is never gated.  The MIS structure
		/// is untouched (the vertex stays connectible).  Contact HITS are not
		/// flagged: their launching predecessor is moved to the contact ray's
		/// origin, so a direction rebuilt from positions faces the right way.
		/// No RayIntersectionGeometric counterpart.
		bool					contactCovered;
		/// DL-357: on a DIFFUSION-profile BSSRDF entry vertex, the jump's
		/// exit-to-entry distance and exit cosine (BSSRDFSampling::
		/// SampleResult::jumpDistance / exitCos).  The exit hit is the
		/// PREVIOUS vertex.  Read only by RecomputeSubpathThroughputNM to
		/// re-price Rd(r) * Ft(exit) at an HWSS companion wavelength; no
		/// RayIntersectionGeometric counterpart, so the field-parity
		/// contract above does not apply.  0 elsewhere.
		Scalar					bssrdfJumpDistance;
		Scalar					bssrdfExitCos;
		/// DL-424/425: on a LIGHT-subpath vertex where the walk drew a
		/// thin-weave delta PASS-THROUGH (the undeviated gap ray), the
		/// gap's MIS pseudo-probability: the per-crossing factor
		/// `RayCaster::CastShadowRayAutoSampled` accumulates into its
		/// pass-through probability product (MaxValue of
		/// ISPF::DeltaPassThroughTransmittance in RGB, the NM value at the
		/// hero wavelength in spectral) -- the true gap draw probability
		/// for a bare weave.  BDPT's see-through s = 1 connection and the
		/// light-tracing strategies sharing its path MIS-weight against
		/// each other through it (BDPTIntegrator::MISWeight).  0 elsewhere.
		Scalar					passThroughProb;
		Scalar					mediumIOR;		///< Top-of-stack IOR seen at this vertex before scattering
		Scalar					enclosingIOR;	///< Enclosing medium IOR below current object when insideObject==true (equals mediumIOR when outside)
		bool					insideObject;	///< True if the current object was already in the IOR stack
		/// DL-341 review round 2 (2026-10-02): the hit's SURFACE-IDENTITY
		/// flags (RayIntersectionGeometric's own docs), mirrored so that
		/// PopulateRIGFromVertex rebuilds the record a connection-time BSDF
		/// / Pdf query sees with the same flags the live hit had.  Without
		/// them a rebuilt record's `UnflippedGeomNormal()` silently became
		/// the reported (ray-facing) normal on a double-sided mesh, and a
		/// material whose frame depends on the true side (`composite_material`
		/// unflips a closed double-sided record) priced the connection in a
		/// different frame than its Scatter used -- the DL-100 frame trap.
		bool					bGeomNormalOrientedToRay;
		bool					bGeomNormalRayDerived;
		bool					bOpenSheet;
		bool					bProvablyNoInterior;
		/// DL-341 review round 6: whether the reported `geomNormal` opposed
		/// the ray that arrived at this vertex.  Replayed as
		/// RayIntersectionGeometric::arrivalGeomFacing, because a rebuilt
		/// record's ray is aimed per query and is not that arrival.
		bool					bGeomNormalOpposesArrival;
		bool					bIsCameraRay;	///< True iff eye subpath vertex y_1 was struck by a primary camera ray
		/// DL-09 (docs/DEBT_LEDGER.md): the graded-index
		/// medium the walk was travelling in when it produced this vertex
		/// (null if that medium is not a world-position `ior` field) and the
		/// walk's TRACKED index there (its IOR stack top, which telescopes
		/// with this vertex's throughput).  A connection between an eye and
		/// a light vertex recorded in the same graded medium carries
		/// (n_eye/n_light)^2 (GradedIndexMedium::ConnectionScale).
		const IObject*			pGradedMedium;
		Scalar					gradedIOR;

		// Medium scatter data (valid only for type == MEDIUM)
		const IMedium*			pMediumVol;		///< The participating medium at this scatter vertex
		const IPhaseFunction*	pPhaseFunc;		///< Phase function for angular scattering distribution
		const IObject*			pMediumObject;	///< Object enclosing the medium (NULL for global medium)
		Scalar					sigma_t_scalar;	///< Scalar extinction at scatter point (MaxValue(sigma_t)),
												///< used as the area-measure conversion factor in place of
												///< |cos(theta)| for surface vertices.

		// Light endpoint data (non-null only for type == LIGHT)
		const ILight*			pLight;
		const IObject*			pLuminary;
		/// Non-null only when this light vertex was sampled from the
		/// environment map (LightSampler::SampleEnvLightEmission).
		/// pLight and pLuminary are both NULL in that case; the four
		/// BDPT MIS dispatch sites (s=1 NEE Le, s=1 NEE emPdfDir,
		/// s=1 t=1 Le, s=1 t=1 emPdfDir) plus the spectral NM twins
		/// take an `else if (pEnvLight)` branch that recovers Le via
		/// pEnvLight->GetRadiance{,NM}(skyProbe, nullRast[, nm]) and
		/// emPdfDir via the light sampler's env-direction PDF.  Without
		/// this branch env-IBL scenes lose the BDPT s=1 connection
		/// strategies entirely (regression test: EnvLightBalanceTest).
		const IRadianceMap*		pEnvLight;

		// Camera endpoint data (valid only for type == CAMERA)
		Point2					screenPos;

		// Path-guiding training metadata for the sampled eye-path segment
		Vector3					guidingDirectionOut;
		Vector3					guidingDirectionIn;
		Vector3					guidingNormal;
		RISEPel					guidingScatteringWeight;
		RISEPel					guidingReverseScatteringWeight;	///< f*|cos_in|/revPdf for reversed training segments
		Scalar					guidingPdfDirectionIn;
		Scalar					guidingReversePdfDirectionIn;	///< Solid-angle PDF of sampling guidingDirectionOut
		Scalar					guidingRussianRouletteSurvivalProbability;
		Scalar					guidingEta;
		Scalar					guidingRoughness;
		bool					guidingHasSegment;
		bool					guidingHasDirectionIn;

		/// True iff this vertex is an environment / infinite-area
		/// light endpoint.  When true, pdfFwd / pdfRev are in
		/// solid-angle measure (sr^-1); the area-Jacobian is skipped
		/// at the env-vertex boundary by `BDPTUtilities::ConvertDensity`.
		/// Finite targets store surface-area or collision-volume pdfs.
		/// The first target of an environment emission uses parallel
		/// projected-disc density, with no inverse-distance Jacobian.
		bool IsInfiniteLight() const { return pEnvLight != 0; }

        Scalar acceptedAlphaCoverage = 1;
        Scalar mixConnectible = 1; // Round 3 P1-1: q = P(connectible | accepted) for VCM deposit

		BDPTVertex() :
		type( SURFACE ),
		bHasCoatDecodeOnb( false ),
		ptCoord( Point2( 0, 0 ) ),
		ptCoord1( Point2( 0, 0 ) ),
		bHasTexCoord1( false ),
		ptObjIntersec( Point3( 0, 0, 0 ) ),
		pMaterial( 0 ),
		pObject( 0 ),
		vColor( RISEPel( 0, 0, 0 ) ),
		bHasVertexColor( false ),
		// Listed explicitly although each of the three has a
		// user-provided default constructor that would run anyway: the
		// point of the list is that a reader auditing "does every
		// construction site zero-initialise the new fields?" can answer
		// yes from here.  Their own defaults ARE the honest absence —
		// `valid` / `curvatureValid` / `texChartValid` false, `scaleHint`
		// 1.0, a null `pProvider` / `pScene`, an invalid footprint.
		derivatives(),
		signals(),
		txFootprint(),
		pmxWorldToObject( 0 ),
		pmxObjectToWorld( 0 ),
		pCamera( 0 ),
		pObjectInfo( 0 ),
		throughput( RISEPel( 0, 0, 0 ) ),
		throughputNM( 0 ),
		pdfFwd( 0 ),
		pdfRev( 0 ),
		emissionPdfW( 0 ),
		cosAtGen( 0 ),
		pdfSelect( 1.0 ),	///< Default 1.0: SmallVCM-invariance on non-light vertices and master back-compat
		lightSamplingStrategyAbsent( false ),
		volumeBounces( 0 ),

		isDelta( false ),
		scatterType( ScatteredRay::eRayUnknown ),
		capType( ScatteredRay::eRayUnknown ),
		scatterIncomingDistance( 0 ),
		isLightSubpathVertex( false ),
		isConnectible( true ),
		isBSSRDFEntry( false ),
		contactCovered( false ),
		bssrdfJumpDistance( 0 ),
		bssrdfExitCos( 0 ),
		passThroughProb( 0 ),
		mediumIOR( 1.0 ),
		enclosingIOR( 1.0 ),
		insideObject( false ),
		bGeomNormalOrientedToRay( false ),
		bGeomNormalRayDerived( false ),
		bOpenSheet( false ),
		bProvablyNoInterior( false ),
		bGeomNormalOpposesArrival( false ),
		bIsCameraRay( false ),
		pGradedMedium( 0 ),
		gradedIOR( 0 ),
		pMediumVol( 0 ),
		pPhaseFunc( 0 ),
		pMediumObject( 0 ),
		sigma_t_scalar( 0 ),
		pLight( 0 ),
		pLuminary( 0 ),
		pEnvLight( 0 ),
		screenPos( Point2( 0, 0 ) ),
		guidingDirectionOut( 0, 0, 0 ),
		guidingDirectionIn( 0, 0, 0 ),
		guidingNormal( 0, 0, 1 ),
		guidingScatteringWeight( RISEPel( 0, 0, 0 ) ),
		guidingReverseScatteringWeight( RISEPel( 0, 0, 0 ) ),
		guidingPdfDirectionIn( 1.0 ),
		guidingReversePdfDirectionIn( 0 ),
		guidingRussianRouletteSurvivalProbability( 1.0 ),
		guidingEta( 1.0 ),
		guidingRoughness( 1.0 ),
		guidingHasSegment( false ),
		guidingHasDirectionIn( false )
		{
		}
	};
}

#endif
