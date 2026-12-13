//////////////////////////////////////////////////////////////////////
//
//  BDPTIntegrator.h - Core bidirectional path tracing algorithm.
//
//    CONTEXT:
//    Standard unidirectional path tracing only discovers light paths
//    from the camera side.  For scenes where important light paths
//    are hard to find from the eye (caustics, small luminaries, SSS
//    materials), convergence is very slow.  BDPT generates subpaths
//    from both the camera and light sources, then connects them with
//    all possible (s,t) strategies, weighted by MIS to minimize
//    variance.
//
//    ARCHITECTURE:
//    BDPTIntegrator is a standalone algorithm class (not a rasterizer)
//    so it can be reused by both BDPTRasterizer (pixel-based) and
//    MLTRasterizer (Markov chain-based).  The public API is:
//
//    1. GenerateLightSubpath / GenerateEyeSubpath:
//       Trace a subpath from a sampled light or camera ray, storing
//       vertices with throughput (alpha), forward/reverse PDFs, and
//       delta flags.  Each vertex's throughput is the cumulative
//       path contribution from the subpath origin to that vertex.
//
//    2. ConnectAndEvaluate:
//       Evaluate a single (s,t) strategy — connect lightVerts[s-1]
//       to eyeVerts[t-1], check visibility, evaluate BSDFs, compute
//       the geometric term, and return the unweighted contribution.
//       Special cases: s=0 (eye path hits emitter), s=1 (next event
//       estimation), and t=1 (light path connects to the camera,
//       with the camera stored as eye vertex 0).
//
//    3. MISWeight:
//       Balance heuristic weight computed by walking along the full
//       path and accumulating ratios of forward/reverse PDFs at each
//       vertex, following Veach's thesis Section 10.2.1.
//
//    DIRECTION CONVENTIONS:
//    In RISE, BSDF::value(vLightIn, ri) expects:
//      - vLightIn (wi): direction AWAY from surface toward light
//      - ri.ray.Dir(): direction TOWARD surface (incoming viewer ray)
//    EvalBSDFAtVertex adapts to this by negating wo to build ri.
//    EvalPdfAtVertex negates wi (since SPF::Pdf expects the incoming
//    ray as ri.ray.Dir() and the outgoing direction as wo).
//
//    THROUGHPUT CONVENTION:
//    beta (path throughput) accumulates f*|cos|/pdf for non-delta
//    interactions, and kray directly for delta interactions.  The
//    stored vertex.throughput is the value of beta at that vertex,
//    representing the measurement contribution from the subpath
//    origin to that point.  The full path contribution for (s,t) is:
//      C = alpha_light * f_light * G * f_eye * alpha_eye
//    where alpha_light = lightVerts[s-1].throughput and similarly
//    for the eye side.
//
//    REFERENCES:
//    - Veach, E. "Robust Monte Carlo Methods for Light Transport
//      Simulation." PhD Thesis, Stanford, 1997. Chapters 8-10.
//    - Lafortune & Willems. "Bi-Directional Path Tracing." 1993.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 20, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef BDPT_INTEGRATOR_
#define BDPT_INTEGRATOR_

#include "../Interfaces/IReference.h"
#include "../Interfaces/IRayCaster.h"
#include "../Interfaces/IScene.h"
#include "../Interfaces/ICamera.h"
#include "../Utilities/Reference.h"
#include "../Utilities/ISampler.h"
#include "../Lights/LightSampler.h"
#include "../Utilities/CompletePathGuide.h"
#include "../Utilities/PathGuidingField.h"
#include "../Utilities/StabilityConfig.h"
#include "../Utilities/BSSRDFSampling.h"
#include "../Utilities/Color/SampledWavelengths.h"
#include "BDPTVertex.h"
#include "../Utilities/MediumTransport.h"
#include "../Utilities/RandomNumbers.h"
#include <atomic>
#include <mutex>
#include <vector>

namespace RISE
{
	struct PixelAOV;

	namespace Implementation
	{
		/// Encapsulates the full BDPT algorithm: subpath generation,
		/// connection, and MIS weight computation.
		class BDPTIntegrator :
			public virtual IReference,
			public virtual Reference
		{
		protected:
			unsigned int		maxEyeDepth;
			unsigned int		maxLightDepth;
			const LightSampler*	pLightSampler;
			StabilityConfig		stabilityConfig;

#ifdef RISE_ENABLE_OPENPGL
			PathGuidingField*	pGuidingField;
			PathGuidingField*	pLightGuidingField;	///< Separate field for light subpath guiding (Option B)
			CompletePathGuide*	pCompletePathGuide;
			Scalar				guidingAlpha;
			unsigned int		maxGuidingDepth;
			unsigned int		maxLightGuidingDepth;
			GuidingSamplingType	guidingSamplingType;
			unsigned int		guidingRISCandidates;
			bool				completePathStrategySelectionEnabled;
			unsigned int		completePathStrategySampleCount;
			mutable std::atomic<unsigned long long> strategySelectionPathCount;
			mutable std::atomic<unsigned long long> strategySelectionCandidateCount;
			mutable std::atomic<unsigned long long> strategySelectionEvaluatedCount;

		public:
			struct GuidingTrainingStats
			{
				Scalar	totalEnergy;
				Scalar	firstSurfaceConnectionEnergy;
				Scalar	deepEyeConnectionEnergy;
				size_t	firstSurfaceConnectionCount;
				size_t	deepEyeConnectionCount;

				GuidingTrainingStats() :
					totalEnergy( 0 ),
					firstSurfaceConnectionEnergy( 0 ),
					deepEyeConnectionEnergy( 0 ),
					firstSurfaceConnectionCount( 0 ),
					deepEyeConnectionCount( 0 )
				{
				}
			};

		protected:
			// Training-pass diagnostic accumulator.  Updated from
			// RecordGuidingTrainingPath(), which is called from the
			// per-pixel BDPT worker loop — so every one of the three
			// Scalar accumulators and two size_t counters below is
			// reached by N render threads concurrently.  Plain
			// `+=` / `++` on those is a data race (torn writes for
			// doubles, lost updates for size_t), so the struct is
			// guarded by `guidingTrainingStatsMutex`.  Contention is
			// low — RecordGuidingTrainingPath fires once per path,
			// not per ray — so the mutex is cheaper than promoting
			// each field to std::atomic (especially the doubles,
			// which would need C++20 `fetch_add` or a CAS loop).
			mutable GuidingTrainingStats guidingTrainingStats;
			mutable std::mutex guidingTrainingStatsMutex;
#endif

			virtual ~BDPTIntegrator();

		public:
			BDPTIntegrator(
				unsigned int maxEye,
				unsigned int maxLight,
				const StabilityConfig& stabilityCfg
				);

			void SetLightSampler( const LightSampler* pSampler );

#ifdef RISE_ENABLE_OPENPGL
			void SetGuidingField( PathGuidingField* pField, PathGuidingField* pLightField, Scalar alpha, unsigned int maxDepth, unsigned int maxLightDepth, GuidingSamplingType samplingType, unsigned int risCandidates );
			void SetCompletePathGuide(
				CompletePathGuide* pGuide,
				bool enableStrategySelection = false,
				unsigned int strategySamples = 0 );
			void ResetGuidingTrainingStats() const;
			/// Returns a locked snapshot of the training stats.
			/// Returned by value (not reference) so callers hold a
			/// stable copy even if a new training iteration begins
			/// writing after the call returns.
			GuidingTrainingStats GetGuidingTrainingStats() const;
			void ResetStrategySelectionStats() const;
			void GetStrategySelectionStats(
				unsigned long long& pathCount,
				unsigned long long& candidateCount,
				unsigned long long& evaluatedCount
				) const;
#endif

			unsigned int GetMaxEyeDepth() const { return maxEyeDepth; }
			unsigned int GetMaxLightDepth() const { return maxLightDepth; }
			const StabilityConfig& GetStabilityConfig() const { return stabilityConfig; }

			/// Result of connecting a single (s,t) strategy
			struct ConnectionResult
			{
				RISEPel		contribution;	///< Unweighted path contribution
				Scalar		misWeight;		///< MIS weight for this (s,t) strategy
				Point2		rasterPos;		///< Pixel position for splatting (valid if needsSplat)
				unsigned int s;				///< Number of light subpath vertices
				unsigned int t;				///< Number of eye subpath vertices
				bool		needsSplat;		///< True for light-side camera connections (active case: t==1)
				bool		valid;			///< False if connection is invalid
				RISEPel		guidingLocalContribution;	///< Contribution at eye vertex before eye-prefix throughput
				unsigned int guidingEyeVertexIndex;	///< Eye vertex receiving guidingLocalContribution
				bool		guidingUseDirectContribution;	///< Store guidingLocalContribution as OpenPGL directContribution
				bool		guidingValid;	///< True if the result contributes to an eye-path training segment

				ConnectionResult() :
				contribution( RISEPel( 0, 0, 0 ) ),
				misWeight( 0 ),
				rasterPos( Point2( 0, 0 ) ),
				s( 0 ),
				t( 0 ),
				needsSplat( false ),
				valid( false ),
				guidingLocalContribution( RISEPel( 0, 0, 0 ) ),
				guidingEyeVertexIndex( 0 ),
				guidingUseDirectContribution( false ),
				guidingValid( false )
				{
				}
		};

			/// Generates a light subpath starting from a sampled light source.
			/// \return Number of vertices stored
			///
			/// `subpathStarts` is retained for legacy compatibility with
			/// the pre-2026-05 branching infrastructure; it always
			/// contains exactly one [0, N) range now (single subpath).
			unsigned int GenerateLightSubpath(
				const IScene& scene,
				const IRayCaster& caster,
				ISampler& sampler,
				std::vector<BDPTVertex>& vertices,
				std::vector<uint32_t>& subpathStarts,
				const RandomNumberGenerator& random,
				std::vector<MediumTransport::CollisionPhaseClosure>* phaseClosures = nullptr
				) const;

			/// Generates an eye subpath from a camera ray.
			/// \return Number of vertices stored
			///
			/// `subpathStarts` is retained for compatibility with the
			/// pre-2026-05 branching infrastructure; it always contains
			/// exactly one [0, N) range now (single branch).
			unsigned int GenerateEyeSubpath(
				const RuntimeContext& rc,
				const Ray& cameraRay,
				const Point2& screenPos,
				const IScene& scene,
				const IRayCaster& caster,
				ISampler& sampler,
				std::vector<BDPTVertex>& vertices,
				std::vector<uint32_t>& subpathStarts,
				PixelAOV* pPrimaryAOV = 0,
				std::vector<MediumTransport::CollisionPhaseClosure>* phaseClosures = nullptr
				) const;

			/// Connects and evaluates a single (s,t) strategy.
			///
			/// THREAD-SAFETY CONTRACT: although this method is `const`,
			/// it transiently mutates `pdfRev` on up to four endpoint
			/// vertices in `lightVerts`/`eyeVerts` via `const_cast` (and
			/// restores them before returning) so MISWeight can read the
			/// connection-aware reverse PDFs.  CALLERS MUST OWN their
			/// own subpath vectors per thread — sharing the same
			/// `lightVerts`/`eyeVerts` across concurrent threads is a
			/// data race.  All in-tree callers (BDPTRasterizerBase,
			/// MLTRasterizer, MLTSpectralRasterizer) build the vectors
			/// per worker thread on the stack, so the
			/// contract holds; the `const` qualifier is preserved
			/// because the BDPTIntegrator instance itself has no
			/// observable state mutation.
			/// `cameraLensSample` is two canonical randoms used by the
			/// t==1 strategy to pick the point on the camera's entrance
			/// APERTURE that the light vertex connects to (debt 28).
			/// It is consumed only by cameras with a finite aperture
			/// (`thinlens_camera`); point-aperture cameras (`pinhole_camera`,
			/// `fisheye_camera`) ignore it and connect to `camera.GetLocation()`,
			/// while delta-direction cameras (`orthographic_camera`) skip the
			/// `t == 1` light-to-camera splat strategy altogether.  There is
			/// deliberately no default: a fixed value would silently
			/// give a thin lens the right splat ENERGY with no depth of
			/// field, i.e. a sharp light-traced layer over a defocused
			/// eye-traced one, which is exactly the failure mode this
			/// parameter exists to prevent.  Callers should draw it
			/// from a dedicated sampler stream so a PSSMLT mutation
			/// moves the aperture point continuously.
			ConnectionResult ConnectAndEvaluate(
				const std::vector<BDPTVertex>& lightVerts,
				const std::vector<BDPTVertex>& eyeVerts,
				unsigned int s,		///< Number of light subpath vertices used
				unsigned int t,		///< Number of eye subpath vertices used
				const IScene& scene,
				const IRayCaster& caster,
				const ICamera& camera,
				const Point2& cameraLensSample, ISampler* alphaSampler = nullptr
				) const;

			/// Evaluates all valid (s,t) strategies and returns results.
			/// `cameraLensSample`: see ConnectAndEvaluate above.
			std::vector<ConnectionResult> EvaluateAllStrategies(
				const std::vector<BDPTVertex>& lightVerts,
				const std::vector<BDPTVertex>& eyeVerts,
				const IScene& scene,
				const IRayCaster& caster,
				const ICamera& camera,
				const Point2& cameraLensSample,
				ISampler* pSampler
				) const;

			/// DL-424/425: the see-through s = 1 connection (DL-330) as an
			/// MIS strategy.  `live`: the scene's delta pass-through shadow
			/// walk is active (RayCaster::DeltaPassThroughShadowsActive), so
			/// a light-tracing strategy whose light prefix is a delta root
			/// followed by a straight chain of gap draws counts the
			/// see-through connection that could generate its path.
			/// `gaps` > 0: THIS call weights the see-through connection
			/// itself (s == 1), whose eye endpoint's pdfRev already carries
			/// the gap pseudo-probability product; the light-tracing terms
			/// beyond the light walk's depth caps are then left out.
			struct SeeThroughMIS
			{
				bool			live;
				unsigned int	gaps;
				SeeThroughMIS() : live( false ), gaps( 0 ) {}
			};

			/// Computes the MIS weight (power heuristic, exponent 2).
			Scalar MISWeight(
				const std::vector<BDPTVertex>& lightVerts,
				const std::vector<BDPTVertex>& eyeVerts,
				unsigned int s,
				unsigned int t,
				const SeeThroughMIS* pSeeThrough = 0
				) const;

			//////////////////////////////////////////////////////////////////
			// Spectral (NM) variants -- single wavelength, scalar throughput
			//////////////////////////////////////////////////////////////////

			/// Result of connecting a single (s,t) strategy at a specific wavelength
			struct ConnectionResultNM
			{
				Scalar		contribution;
				Scalar		misWeight;
				Point2		rasterPos;
				unsigned int s;				///< Number of light subpath vertices
				bool		needsSplat;
				bool		valid;

				ConnectionResultNM() :
				contribution( 0 ),
				misWeight( 0 ),
				rasterPos( Point2( 0, 0 ) ),
				s( 0 ),
				needsSplat( false ),
				valid( false )
				{
				}
			};

			/// NM light subpath.  `subpathStarts` is retained for
			/// compatibility with the pre-2026-05 branching
			/// infrastructure; it always contains exactly one [0, N)
			/// range now (single branch).  `pSwlHWSS`: when non-null,
			/// Russian Roulette survival probability is computed from
			/// the MAX throughput across all non-terminated wavelengths
			/// in the bundle — prevents hero-driven RR from amplifying
			/// companion wavelengths on rare survivors (the firefly
			/// failure mode).  Pass nullptr for non-HWSS callers
			/// (single-wavelength NM).
			unsigned int GenerateLightSubpathNM(
				const IScene& scene,
				const IRayCaster& caster,
				ISampler& sampler,
				std::vector<BDPTVertex>& vertices,
				std::vector<uint32_t>& subpathStarts,
				const Scalar nm,
				const RandomNumberGenerator& random,
				const SampledWavelengths* pSwlHWSS,
				std::vector<MediumTransport::CollisionPhaseClosure>* phaseClosures = nullptr
				) const;

			/// NM eye subpath.  See GenerateLightSubpathNM for the
			/// pSwlHWSS semantics.
			unsigned int GenerateEyeSubpathNM(
				const RuntimeContext& rc,
				const Ray& cameraRay,
				const Point2& screenPos,
				const IScene& scene,
				const IRayCaster& caster,
				ISampler& sampler,
				std::vector<BDPTVertex>& vertices,
				std::vector<uint32_t>& subpathStarts,
				const Scalar nm,
				const SampledWavelengths* pSwlHWSS,
				PixelAOV* pPrimaryAOV = 0,
				std::vector<MediumTransport::CollisionPhaseClosure>* phaseClosures = nullptr
				) const;

			ConnectionResultNM ConnectAndEvaluateNM(
				const std::vector<BDPTVertex>& lightVerts,
				const std::vector<BDPTVertex>& eyeVerts,
				unsigned int s,
				unsigned int t,
				const IScene& scene,
				const IRayCaster& caster,
				const ICamera& camera,
				const Point2& cameraLensSample,
				const Scalar nm, ISampler* alphaSampler = nullptr
				) const;

			std::vector<ConnectionResultNM> EvaluateAllStrategiesNM(
				const std::vector<BDPTVertex>& lightVerts,
				const std::vector<BDPTVertex>& eyeVerts,
				const IScene& scene,
				const IRayCaster& caster,
				const ICamera& camera,
				const Point2& cameraLensSample,
				const Scalar nm, ISampler* alphaSampler = nullptr
				) const;

		public:
			/// Helper: evaluate transmittance along a connection edge
			/// between two points, accounting for participating media.
			///
			/// Connection edge transmittance: the connection between light
			/// and eye subpath endpoints passes through potentially multiple
			/// media.  We evaluate Tr by walking the connection segment and
			/// accumulating per-segment Beer-Lambert transmittance.
			/// This Tr multiplies the connection contribution but is NOT
			/// included in MIS PDFs (see note on transmittance cancellation
			/// in the MISWeight documentation).
			///
			/// Public so VCMIntegrator can reuse the boundary-walking
			/// shadow at its NEE / interior-connection / splat-to-camera
			/// sites without duplicating the medium-stack logic.
			RISEPel EvalConnectionTransmittance(
				const Point3& p1,
				const Point3& p2,
				const IScene& scene,
				const IRayCaster& caster,
				const IObject* pStartMediumObject,
				const IMedium* pStartMedium, const MediumBoundaryHits* boundaries = nullptr
				) const;

			/// Ray+distance overload — needed by env NEE so the walk
			/// can extend to RISE_INFINITY (matching PT) without
			/// constructing a "point at infinity" that overflows the
			/// p2 - p1 distance calculation.  When `maxDist` is
			/// RISE_INFINITY, the global-medium fast path and the
			/// final "remaining" segment evaluate transmittance over
			/// the full ray to infinity, which converges correctly
			/// for any extinction > 0 (Beer-Lambert exp(-σ·∞) → 0)
			/// and harmlessly returns 1 for vacuum (σ = 0).
			RISEPel EvalConnectionTransmittance(
				const Ray& connectionRay,
				const Scalar maxDist,
				const IScene& scene,
				const IRayCaster& caster,
				const IObject* pStartMediumObject,
				const IMedium* pStartMedium, const MediumBoundaryHits* boundaries = nullptr
				) const;

			/// Spectral variant of EvalConnectionTransmittance
			Scalar EvalConnectionTransmittanceNM(
				const Point3& p1,
				const Point3& p2,
				const IScene& scene,
				const IRayCaster& caster,
				const Scalar nm,
				const IObject* pStartMediumObject,
				const IMedium* pStartMedium, const MediumBoundaryHits* boundaries = nullptr
				) const;

			/// Ray+distance NM overload — see RGB twin.
			Scalar EvalConnectionTransmittanceNM(
				const Ray& connectionRay,
				const Scalar maxDist,
				const IScene& scene,
				const IRayCaster& caster,
				const Scalar nm,
				const IObject* pStartMediumObject,
				const IMedium* pStartMedium, const MediumBoundaryHits* boundaries = nullptr
				) const;

		protected:
			// BSSRDF sampling is provided by the shared utility
			// BSSRDFSampling::SampleEntryPoint() in
			// ../Utilities/BSSRDFSampling.h

		public:
			/// Recompute throughputNM for each vertex in a stored subpath
			/// at a companion wavelength.  Used by HWSS BDPT to re-evaluate
			/// spectral transport along the hero's geometric path.
			///
			/// Walks the stored vertex array and adjusts throughputNM by
			/// the ratio of BSDF values at the companion vs hero wavelength.
			/// Delta vertices use a ratio of 1.0 (exact for non-dispersive
			/// specular interactions).  Light endpoint emission is re-evaluated
			/// at the companion wavelength.
			///
			/// @param verts        Vertex array (modified in place)
			/// @param isLightPath  True for light subpath, false for eye subpath
			/// @param heroNM       Hero wavelength (nm)
			/// @param companionNM  Companion wavelength (nm)
			/// @param scene        Scene reference
			/// @param caster       Ray caster reference
			void RecomputeSubpathThroughputNM(
				std::vector<BDPTVertex>& verts,
				bool isLightPath,
				Scalar heroNM,
				Scalar companionNM,
				const IScene& scene,
				const IRayCaster& caster
				) const;

			/// Checks whether any delta vertex in the given subpath has
			/// wavelength-dependent IOR (dispersion).  If so, returns
			/// true — the caller should terminate companion wavelengths.
			/// Also returns true at any rough dielectric interface: the current
			/// HWSS replay shares a hero IOR stack and radiance eta scale.
			///
			/// Walks the stored vertices, reconstructs a minimal
			/// RayIntersectionGeometric from vertex geometry, and
			/// compares GetSpecularInfoNM at hero vs companion wavelength.
			static bool HasDispersiveDeltaVertex(
				const std::vector<BDPTVertex>& verts,
				Scalar heroNM,
				Scalar companionNM
				);

			/// DL-126 P1.  Checks whether the given subpath scatters off
			/// any non-delta SURFACE vertex whose material has no
			/// aggregate BSDF (`GetBSDF() == 0`, e.g. `biospec_skin_material`
			/// / `generic_human_tissue_material`) at an INTERIOR position
			/// (not the last vertex).  `RecomputeSubpathThroughputNM` has
			/// no way to form a companion/hero ratio at such a vertex (no
			/// BSDF to evaluate, and neither shipped SPF overrides
			/// `EvaluateKrayNM`), so it zeroes the companion's contribution
			/// from that point on -- wavelength-independent of which
			/// companion, unlike dispersion, so this is a single
			/// path-wide check, not a per-companion-pair one like
			/// `HasDispersiveDeltaVertex`.  The caller must terminate
			/// secondary wavelengths on a true return, exactly as it
			/// already does for a dispersive delta vertex, so the
			/// resulting always-zero companions are EXCLUDED from the
			/// sample-count denominator instead of silently diluting the
			/// bundle mean (the same bias `HasDispersiveDeltaVertex`'s own
			/// termination protocol exists to avoid).
			static bool HasNullBSDFContinuationVertex(
				const std::vector<BDPTVertex>& verts
				);

			/// DL-357.  True if the subpath crosses a RANDOM-WALK subsurface
			/// jump (a BSSRDF entry vertex whose material has no diffusion
			/// profile).  The walk was sampled from the hero wavelength's
			/// coefficients and its segments are not recorded, so
			/// `RecomputeSubpathThroughputNM` cannot re-price it and zeroes
			/// every companion from that vertex on; the caller must
			/// terminate secondary wavelengths on a true return, exactly as
			/// for `HasNullBSDFContinuationVertex`.  (A diffusion-profile
			/// jump IS re-priced there, Phase 1b.)
			static bool HasRandomWalkSSSEntryVertex(
				const std::vector<BDPTVertex>& verts
				);
		};
	}
}

#endif
