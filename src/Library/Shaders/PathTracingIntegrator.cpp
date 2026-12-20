//////////////////////////////////////////////////////////////////////
//
//  PathTracingIntegrator.cpp - Iterative unidirectional path tracer
//
//  Ports the recursive PathTracingShaderOp logic to an iterative
//  main loop with direct intersection (no shader dispatch).
//  Shares utilities with BDPTIntegrator: LightSampler, MediumTracking,
//  PathTransportUtilities, BSSRDFSampling, RandomWalkSSS, ManifoldSolver.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 10, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "../Geometry/SimulatedPointsGeometry.h"
#include "PathTracingIntegrator.h"
#include "../Materials/RoughDielectricMaterial.h"
#include "../Materials/HyLIoS/HyLIoSSkinMaterial.h"
#include "../Materials/HyLIoS/HyLIoSReciprocalBoundary.h"
#include "../Utilities/SobolSampler.h"
#include <atomic>
#include "../Rendering/LuminaryManager.h"
#include "../Lights/LightSampler.h"
#include "../Utilities/IndependentSampler.h"
#include "../Utilities/BSSRDFSampling.h"
#include "../Utilities/RandomWalkSSS.h"
#include "../Utilities/MediumTracking.h"
#include "../Utilities/PathTransportUtilities.h"
#include "../Utilities/EquiangularSampler.h"
#include "../Utilities/PathVertexEval.h"
#include "../Utilities/OptimalMISAccumulator.h"
#include "../Utilities/IORStackSeeding.h"
#include "../Utilities/GradedIndexMedium.h"
#include "../Utilities/MISWeights.h"
#include "../Utilities/Profiling.h"
#include "../Utilities/FiniteMath.h"
#include "../Interfaces/ISubSurfaceDiffusionProfile.h"
#include "../Interfaces/IContinuationClosure.h"
#include "../Interfaces/IGeometry.h"		// CanBeAreaLight(): emissive non-area-light geometries (SDF) get full BSDF weight
#include "../Interfaces/IPainter.h"
#include "../Utilities/MediumTransport.h"
#include "../Intersection/RayIntersectionGeometric.h"
#include "../Intersection/RayIntersection.h"
#include "../Rendering/AOVBuffers.h"
#include "../Cameras/CameraUtilities.h"
#include <optional>
#ifdef RISE_ENABLE_OPENPGL
#include "../Utilities/PathGuidingField.h"
#endif
// GUI render modes P2b (docs/gui/RENDER_MODES.md §3 Lighting): the shared
// clay-reflectance state SetClayOverride substitutes in -- a mid-grey
// UniformColorPainter wrapped by one synthetic LambertianMaterial.
#include "../Materials/LambertianMaterial.h"
#include "../Materials/HeterogeneousMedium.h"
#include "../Materials/NullBoundaryMaterial.h"
#include "SSS/SSSContainment.h"
#include "../Painters/UniformColorPainter.h"

using namespace RISE;
using namespace RISE::Implementation;

// Shared transport utilities
using PathTransportUtilities::PowerHeuristic;
// ClampContribution is a single function template that deduces the
// value type (RISEPel for RGB, Scalar for NM/HWSS).  Callers drop the
// historical `NM` suffix and let argument deduction pick the type.
using PathTransportUtilities::ClampContribution;
using PathTransportUtilities::PropagateBounceLimits;

// Phase 2b templatization: compile-time RGB-vs-spectral dispatch tags.
using RISE::SpectralDispatch::PelTag;
using RISE::SpectralDispatch::NMTag;
using RISE::SpectralDispatch::SpectralValueTraits;

namespace
{
	template<class ClosureType>
	class ContinuationClosureGuard
	{
	public:
		ContinuationClosureGuard() : closure( 0 ) {}
		~ContinuationClosureGuard()
		{
			if( closure ) {
				closure->release();
				closure = 0;
			}
		}

		void Reset( const ClosureType* closure_ )
		{
			if( closure ) closure->release();
			closure = closure_;
		}

		const ClosureType* Get() const { return closure; }

	private:
		ContinuationClosureGuard( const ContinuationClosureGuard& );
		ContinuationClosureGuard& operator=( const ContinuationClosureGuard& );
		const ClosureType* closure;
	};

	using ContinuationClosurePelGuard = ContinuationClosureGuard<IContinuationClosurePel>;
	using ContinuationClosureNMGuard = ContinuationClosureGuard<IContinuationClosureNM>;

	inline void ContinueAcrossNullBoundary(
		const RayIntersection& ri,
		Ray& ray,
		IORStack& stack,
		bool& rejectZeroDistanceBoundary )
	{
		Implementation::ApplyExactNullBoundaryTransition(
			ri.pMaterial, ri.pObject, stack );
		ray = Implementation::ContinueExactNullBoundaryRay(
			ri.geometric.ray, ri.geometric.surfaceRange );
		rejectZeroDistanceBoundary = true;
	}

	inline bool ResolvePrimaryAOVSurface(
		const RayIntersection& initialHit,
		const RasterizerState& rast,
		const IScene& scene,
		ISampler& sampler,
		RayIntersection& resolvedHit,
		Scalar& resolvedDepth
		)
	{
		resolvedHit = initialHit;
		resolvedDepth = initialHit.geometric.bHit
			? initialHit.geometric.range : Scalar( 0 );
		Scalar traversed = 0.0;

		while( resolvedHit.geometric.bHit &&
			IsExactNullBoundaryMaterial( resolvedHit.pMaterial ) )
		{
			const Scalar boundary = resolvedHit.geometric.surfaceRange;
			if( !std::isfinite( boundary ) || !(boundary > 0.0) ) {
				GlobalLog()->PrintEasyError(
					"PathTracingIntegrator: malformed null boundary while resolving primary AOV" );
				resolvedHit.geometric.bHit = false;
				resolvedDepth = 0.0;
				return false;
			}

			const Ray nextRay = ContinueExactNullBoundaryRay(
				resolvedHit.geometric.ray, boundary );
			const Scalar nextTraversed = traversed + boundary;
			if( !std::isfinite( nextTraversed ) || nextTraversed < traversed ) {
				GlobalLog()->PrintEasyError(
					"PathTracingIntegrator: non-progressing null boundary while resolving primary AOV" );
				resolvedHit.geometric.bHit = false;
				resolvedDepth = 0.0;
				return false;
			}
			traversed = nextTraversed;

			resolvedHit = RayIntersection( nextRay, rast );
			resolvedHit.geometric.minimumSurfaceRange = 0.0;
			resolvedHit.geometric.bIsCameraRay = true;
			resolvedHit.geometric.pCamera = scene.GetCamera();
			scene.GetObjects()->IntersectRaySampled( resolvedHit, sampler, true, true, true );
		}

		resolvedDepth = resolvedHit.geometric.bHit
			? traversed + resolvedHit.geometric.range : Scalar( 0 );
		return resolvedHit.geometric.bHit;
	}

	//! HWSS companion-lane stacks for one hand-off, seeded for every active
	//! lane at once (IORStackSeeding::SeedCompanionLanes: one probe walk per
	//! seed point when the lanes provably share their membership -- DL-622
	//! review round 3, the per-lane SeedFromPoint walks were a measurable
	//! share of a dispersive HWSS render's cost).
	struct HWSSLaneSeeds
	{
		static_assert( SampledWavelengths::N == 4, "HWSSLaneSeeds lists four lanes" );
		IORStack s[SampledWavelengths::N];

		HWSSLaneSeeds(
			const IORStack& hero,
			const SampledWavelengths& swl,
			const Point3& origin,
			const Point3& midpoint,
			const IScene& scene,
			const bool tryOrigin
			) :
		  s{ IORStack( hero.EnvironmentIOR() ), IORStack( hero.EnvironmentIOR() ),
			 IORStack( hero.EnvironmentIOR() ), IORStack( hero.EnvironmentIOR() ) }
		{
			bool active[SampledWavelengths::N];
			Scalar nms[SampledWavelengths::N];
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				active[w] = !swl.terminated[w];
				nms[w] = swl.lambda[w];
			}
			IORStackSeeding::SeedCompanionLanes( s, active, nms, SampledWavelengths::N,
				hero, origin, midpoint, scene, tryOrigin );
		}
	};

	inline unsigned int EffectivePathTracingMaxDepth( const RuntimeContext& rc,
	                                                  unsigned int configured )
	{
		return rc.hasPathTracingVariantConfig ? rc.pathTracingMaxDepth : configured;
	}

	inline bool EffectivePathTracingIndirectOnly( const RuntimeContext& rc,
	                                              bool configured )
	{
		return rc.hasPathTracingVariantConfig ? rc.pathTracingIndirectOnly : configured;
	}

	inline bool EffectivePathTracingClayOverride( const RuntimeContext& rc,
	                                             bool configured )
	{
		return rc.hasPathTracingVariantConfig ? rc.pathTracingClayOverride : configured;
	}
}

// RR defaults are now in StabilityConfig.  These are kept as
// documentation of the defaults but not used directly.
// static const unsigned int PT_RR_MIN_DEPTH = 3;
// static const Scalar PT_RR_THRESHOLD = 0.05;

// SMS-DIAG (temporary): per-process counters used during the two-stage
// SMS investigation (see docs/SMS_TWO_STAGE_SOLVER.md).  Three thread-
// safe counters plus two summed-luminance accumulators.  Dumped to
// stderr at process exit.  Disabled-by-default by guarding both the
// declarations and the increment sites under SMS_DIAG_ENABLED — flip
// to 1 to re-activate when re-investigating SMS energy ratios.
#define SMS_DIAG_ENABLED 0
#if SMS_DIAG_ENABLED
namespace {
	std::atomic<uint64_t> g_smsDiag_evals{0};
	std::atomic<uint64_t> g_smsDiag_valid{0};
	std::atomic<uint64_t> g_smsDiag_emissionSuppressed{0};
	constexpr double kSMSDiag_LumScale = 1.0e6;
	std::atomic<uint64_t> g_smsDiag_sumSmsLumX{0};
	std::atomic<uint64_t> g_smsDiag_sumSuppLumX{0};

	inline void SMSDiag_AddLum( std::atomic<uint64_t>& acc, double lum ) {
		if( lum <= 0 || !RISE::IsFiniteDouble( lum ) ) return;
		const uint64_t fixed = static_cast<uint64_t>( lum * kSMSDiag_LumScale );
		acc.fetch_add( fixed, std::memory_order_relaxed );
	}

	struct SMSDiagAtExitInstaller {
		SMSDiagAtExitInstaller() {
			std::atexit([](){
				const uint64_t e = g_smsDiag_evals.load();
				const uint64_t v = g_smsDiag_valid.load();
				const uint64_t s = g_smsDiag_emissionSuppressed.load();
				const double lumSms  = double( g_smsDiag_sumSmsLumX.load() ) / kSMSDiag_LumScale;
				const double lumSupp = double( g_smsDiag_sumSuppLumX.load() ) / kSMSDiag_LumScale;
				std::fprintf( stderr,
					"[SMS-DIAG] sms_evals=%llu sms_valid=%llu emission_suppressed=%llu",
					(unsigned long long)e, (unsigned long long)v, (unsigned long long)s );
				if( e > 0 ) std::fprintf( stderr, "  valid/evals=%.4f", double(v)/double(e) );
				std::fprintf( stderr,
					"  ΣL_sms=%.4e  ΣL_supp=%.4e",
					lumSms, lumSupp );
				if( lumSupp > 0 ) std::fprintf( stderr, "  ΣL_sms/ΣL_supp=%.4f", lumSms / lumSupp );
				std::fprintf( stderr, "\n" );
			});
		}
	};
	SMSDiagAtExitInstaller g_smsDiag_installer;
}
#endif

//////////////////////////////////////////////////////////////////////
// BSSRDF entry point adapters — shared via BSSRDFEntryAdapters.h
//////////////////////////////////////////////////////////////////////

#include "BSSRDFEntryAdapters.h"
#include "../Utilities/FireflyTrace.h"
using RISE::BSSRDFAdapters::BSSRDFEntryBSDF;
using RISE::BSSRDFAdapters::EntryEvaluationRay;
using RISE::BSSRDFAdapters::RandomWalkEntryBSDF;
using RISE::BSSRDFAdapters::BSSRDFEntryMaterial;

namespace
{
	//
	// Volume distance sampling with optional equiangular MIS for
	// positional lights.  When one or more omni/spot lights are present,
	// one-sample MIS between delta tracking and equiangular sampling
	// (Kulla & Fajardo, EGSR 2012) is used to tame the 1/r^2 singularity
	// that makes plain NEE have unbounded variance near point lights.
	// When no positional lights are present, falls back to plain delta
	// tracking (identical to the previous behavior).
	//
	// Ports the RayCaster.cpp RGB-path logic (lines 269–440) into the
	// pel path tracer so the pel rasterizer gets the same variance
	// reduction that BDPT/VCM already enjoy.
	//
	struct MediumSampleOutcome
	{
		Scalar	t;
		bool	scattered;
		Scalar	combinedPdf;			///< MIS-combined PDF (0 unless useExplicitThroughput)
		Scalar	logCombinedPdf;		///< Log of the same density; avoids flooring/extinction-tail underflow for fire emission.
		bool	useExplicitThroughput;	///< true => medWeight = Tr * sigma_s / combinedPdf
		bool	zeroContrib;			///< true => equiangular landed at zero-density; no surface fallthrough
		Scalar	noScatterPdfScale;		///< strategy-selection factor for the no-scatter outcome: 0.5 in the equiangular-MIS regime (a no-scatter outcome can only arise from the DT strategy, chosen with prob 0.5), 1.0 in the pure-DT / analog / no-positional-light regime. Scalar NM consumes the exact T_det/P_0 cancellation as 1/noScatterPdfScale; Pel and HWSS retain their measure-specific survival formulations.
		Scalar	wDt = 1.0;				///< Phase 4.2: exact delta-tracking strategy weight used for this sample
		Scalar	wEq = 0.0;				///< Phase 4.2: exact equiangular strategy weight used for this sample
		Scalar	pdfEq = 0.0;			///< Phase 4.2: exact equiangular distance density at t (0 if !scattered or t > proposalMaxDist)
	};

	static bool PTMediumSegmentInterval(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		Scalar& segmentStart,
		Scalar& segmentEnd )
	{
		Point3 bbMin;
		Point3 bbMax;
		if( !medium.GetBoundingBox( bbMin, bbMax ) ) {
			segmentStart = 0.0;
			segmentEnd = maxDist;
			return segmentEnd > segmentStart;
		}

		segmentStart = 0.0;
		segmentEnd = maxDist;
		for( unsigned int axis = 0; axis < 3; ++axis ) {
			const Scalar origin = ray.origin[axis];
			const Scalar direction = ray.Dir()[axis];
			if( fabs( direction ) <= 1e-20 ) {
				if( origin < bbMin[axis] || origin > bbMax[axis] ) return false;
				continue;
			}
			const Scalar inverseDirection = 1.0 / direction;
			Scalar t0 = (bbMin[axis] - origin) * inverseDirection;
			Scalar t1 = (bbMax[axis] - origin) * inverseDirection;
			if( t0 > t1 ) {
				const Scalar temporary = t0;
				t0 = t1;
				t1 = temporary;
			}
			segmentStart = fmax( segmentStart, t0 );
			segmentEnd = fmin( segmentEnd, t1 );
			if( segmentStart >= segmentEnd ) return false;
		}
		return segmentEnd > segmentStart;
	}

	static Scalar PTFullSegmentAdditiveEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar segmentStart,
		const Scalar segmentEnd,
		const Scalar nm,
		const Scalar uniformXi )
	{
		const Scalar segmentLength = segmentEnd - segmentStart;
		if( segmentLength <= 0.0 ) return 0.0;
		if( medium.IsHomogeneous() ) {
			const MediumCoefficientsNM coeff = medium.GetCoefficientsNM( ray.origin, nm );
			if( coeff.emission == 0.0 ) return 0.0;
			if( coeff.sigma_t > 0.0 ) {
				const Scalar transmittanceToStart = exp( -coeff.sigma_t * segmentStart );
				return transmittanceToStart * coeff.emission *
					( -expm1( -coeff.sigma_t * segmentLength ) ) / coeff.sigma_t;
			}
			return coeff.emission * segmentLength;
		}

		const Scalar t = segmentStart + uniformXi * segmentLength;
		const MediumCoefficientsNM coeff = medium.GetCoefficientsNM(
			ray.PointAtLength( t ), nm );
		if( coeff.emission == 0.0 ) return 0.0;
		const Scalar logTr = medium.EvalLogDistancePdfNM(
			ray, t, false, t, nm );
		return segmentLength * exp( logTr ) * coeff.emission;
	}

	static Scalar PTFullSegmentAdditiveEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar nm,
		const RandomNumberGenerator& random )
	{
		Scalar segmentStart = 0.0;
		Scalar segmentEnd = 0.0;
		if( !PTMediumSegmentInterval(
			medium, ray, maxDist, segmentStart, segmentEnd ) ) return 0.0;
		const Scalar additiveXi = medium.IsHomogeneous()
			? 0.0 : random.CanonicalRandom();
		return PTFullSegmentAdditiveEmissionNM(
			medium, ray, segmentStart, segmentEnd, nm, additiveXi );
	}

	static Scalar PTFullSegmentChemEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar segmentStart,
		const Scalar segmentEnd,
		const Scalar nm,
		const RandomNumberGenerator& random )
	{
		IndependentSampler chemSampler( random );
		return medium.EstimateChemEmissionSegmentNM(
			ray, segmentStart, segmentEnd, nm, chemSampler );
	}

	static Scalar PTFullSegmentChemEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar nm,
		const RandomNumberGenerator& random )
	{
		Scalar segmentStart = 0.0;
		Scalar segmentEnd = 0.0;
		if( !PTMediumSegmentInterval(
			medium, ray, maxDist, segmentStart, segmentEnd ) ) return 0.0;
		return PTFullSegmentChemEmissionNM(
			medium, ray, segmentStart, segmentEnd, nm, random );
	}

	/// Phase 4.1: MIS-weighted continuous chemiluminescence segment integral.
	/// Falls back to exact 2-point Gauss-Legendre when chem NEE does not compete
	/// (camera ray, singular continuation, non-chem medium, or post-alpha segment).
	static Scalar PTWeightedChemEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar nm,
		const RandomNumberGenerator& random,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionSegmentState& segmentState,
		const Scalar firstAlphaPassRange )
	{
		Scalar segmentStart = 0.0;
		Scalar segmentEnd = 0.0;
		if( !PTMediumSegmentInterval(
			medium, ray, maxDist, segmentStart, segmentEnd ) ) return 0.0;
		IndependentSampler chemSampler( random );
		const bool chemCompetes =
			segmentState.competitionAvailable &&
			!segmentState.continuationSingular &&
			pLS != 0 &&
			pLS->IsChemEmissionDistributionValid() &&
			pLS->GetSpectralChemFamilyProb() > 0.0 &&
			medium.GetChemEmissionImportance() > 0.0 &&
			pLS->HasChemEmissionMedium( medium );
		if( !chemCompetes ) {
			return medium.EstimateChemEmissionSegmentNM(
				ray, segmentStart, segmentEnd, nm, chemSampler );
		}
		struct ChemWeightCtx
		{
			const Implementation::LightSampler* pLS;
			const IMedium* pMedium;
			const VolumeEmissionSegmentState* pState;
			const Ray* pRay;
			Scalar firstAlphaPassRange;
		};
		ChemWeightCtx ctx = {
			pLS, &medium, &segmentState, &ray, firstAlphaPassRange
		};
		auto weightCallback = [](
			const Scalar sampleT,
			const Point3& worldPt,
			void* userData ) -> Scalar
		{
			const ChemWeightCtx& c = *static_cast<const ChemWeightCtx*>( userData );
			if( !(sampleT < c.firstAlphaPassRange) ) {
				return Scalar( 1.0 );
			}
			const Scalar vertexDistance = c.pState->hasVertexOrigin
				? Vector3Ops::Magnitude( Vector3Ops::mkVector3( worldPt, c.pState->vertexOrigin ) )
				: ( c.pState->distanceOffset + sampleT );
			const Scalar chordLength =
				Implementation::LightSampler::ComputeChemMediumLineChordLength(
					*c.pMedium, worldPt, c.pRay->Dir() );
			const MISWeights::LogDensity logPMarch =
				MISWeights::VolumeEmissionChemMarchLogDensity(
					*c.pState, vertexDistance, chordLength );
			const Scalar pV = c.pLS->SpectralChemVolumeEmissionPdf(
				*c.pMedium, worldPt );
			const MISWeights::LogDensity logPV = MISWeights::MakeLogDensity( pV );
			return MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
				logPMarch, logPV, true, c.pState->continuationSingular );
		};
		return medium.EstimateChemEmissionSegmentWeightedNM(
			ray, segmentStart, segmentEnd, nm, chemSampler,
			weightCallback, &ctx, firstAlphaPassRange );
	}

	// Valid finite log-density predicate: RISE_INFINITY is DBL_MAX (not IEEE
	// +inf), so RISE::IsFiniteDouble(-RISE_INFINITY) is true; reject sentinels.
	static inline bool PTIsValidLogDensity( const Scalar v )
	{
		return RISE::IsFiniteDouble( v ) && v > -RISE_INFINITY && v < RISE_INFINITY;
	}

	static Scalar PTEventThermalEmissionNM(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar t,
		const Scalar nm,
		const MediumSampleOutcome& sample )
	{
		if( !medium.IsFireMedium() ) return 0.0;
		const Point3 eventPoint = ray.PointAtLength( t );
		const MediumCoefficientsNM coeff = medium.GetCoefficientsNM( eventPoint, nm );
		if( coeff.sigma_t <= 0.0 ) return 0.0;
		const Scalar epsilonThermal = medium.GetThermalEmissionNM( eventPoint, nm );
		if( epsilonThermal == 0.0 ) return 0.0;
		if( sample.useExplicitThroughput ) {
			if( !RISE::IsFiniteDouble( sample.logCombinedPdf ) ||
				sample.logCombinedPdf <= -RISE_INFINITY ) {
				return 0.0;
			}
			const Scalar logPdfDt = medium.EvalLogDistancePdfNM(
				ray, t, true, maxDist, nm );
			const Scalar logTrDet = logPdfDt - log( coeff.sigma_t );
			const Scalar weight = exp( logTrDet - sample.logCombinedPdf );
			return RISE::IsFiniteDouble( weight ) ? epsilonThermal * weight : 0.0;
		}
		// Pure per-wavelength delta tracking has p=sigma_t*T.  Cancel
		// analytically so optically thick tails never divide underflowed PDFs.
		return epsilonThermal / coeff.sigma_t;
	}

	static RISEPel PTEventThermalEmissionPel(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar t,
		const MediumSampleOutcome& sample
		)
	{
		if( !medium.IsFireMedium() ) return RISEPel( 0.0 );
		const Point3 eventPoint = ray.PointAtLength( t );
		const MediumCoefficients coeff = medium.GetCoefficients( eventPoint );
		const Scalar sigmaTProp = IMedium::PelProposalExtinction( coeff.sigma_t );
		if( sigmaTProp <= 0.0 ) return RISEPel( 0.0 );
		const RISEPel epsilonThermal = medium.GetThermalEmissionPel( eventPoint );
		if( ColorMath::MaxValue( epsilonThermal ) <= 0.0 ) return RISEPel( 0.0 );
		const MultichannelHeterogeneousMedium* pFire =
			dynamic_cast<const MultichannelHeterogeneousMedium*>( &medium );
		RISEPel tauPel( 0, 0, 0 );
		Scalar tauProp = 0.0;
		if( pFire && pFire->EvalDeterministicOpticalDepthPel( ray, t, tauPel, tauProp ) ) {
			RISEPel out( 0.0, 0.0, 0.0 );
			if( sample.useExplicitThroughput ) {
				if( !PTIsValidLogDensity( sample.logCombinedPdf ) ) {
					return RISEPel( 0.0 );
				}
				for( int c = 0; c < 3; ++c ) {
					const Scalar logRatio = std::clamp(
						-tauPel[c] - sample.logCombinedPdf, Scalar(-700.0), Scalar(700.0) );
					out[c] = std::exp( logRatio ) * epsilonThermal[c];
				}
				return out;
			}
			for( int c = 0; c < 3; ++c ) {
				const Scalar logRatio = std::clamp(
					tauProp - tauPel[c], Scalar(-700.0), Scalar(700.0) );
				out[c] = std::exp( logRatio ) * ( epsilonThermal[c] / sigmaTProp );
			}
			return out;
		}
		const Scalar logPdf = sample.useExplicitThroughput
			? sample.logCombinedPdf
			: medium.EvalLogDistancePdf( ray, t, true, maxDist );
		if( !PTIsValidLogDensity( logPdf ) ) {
			return RISEPel( 0.0 );
		}
		const Scalar pdf = std::exp( std::clamp( logPdf, Scalar(-700.0), Scalar(700.0) ) );
		if( !PathTransportUtilities::IsPositiveFiniteDensity( pdf ) ) {
			return RISEPel( 0.0 );
		}
		return medium.EvalDeterministicTransmittancePel( ray, t ) *
			epsilonThermal * ( 1.0 / pdf );
	}

	//
	// Medium distance sampling runs on an IndependentSampler (pure i.i.d.)
	// rather than the main QMC path sampler.  Rationale: the equiangular
	// branch consumes 3 random dimensions while the fallback consumes 1,
	// so threading medium decisions through the QMC sequence would shift
	// downstream stream positions per-bounce and leak structured correlation
	// into pixel estimates.  RayCaster.cpp follows the same pattern
	// (IndependentSampler mediumSampler( rc.random )).
	//
	static MediumSampleOutcome SampleDistanceWithEquiangularMIS(
		const IMedium* pMedium,
		const Ray& ray,
		const Scalar maxDist,
		const bool surfaceBounded,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionPivotState* sharedPivots,
		ISampler& sampler,					///< Independent medium sampler (not the path QMC sampler)
		const Scalar equiangularMaxDist = RISE_INFINITY
		)
	{
		MediumSampleOutcome out;
		out.t = 0;
		out.scattered = false;
		out.combinedPdf = 0;
		out.logCombinedPdf = 0;
		out.useExplicitThroughput = false;
		out.zeroContrib = false;
		out.noScatterPdfScale = 1.0;

		const bool useEquiangularMIS = pLS &&
			pLS->IsEquiangularPivotDistributionValid() &&
			pLS->GetEquiangularPivotEntryCount() > 0;
		if( !useEquiangularMIS )
		{
			out.t = pMedium->SampleDistance( ray, maxDist, sampler, out.scattered );
			return out;
		}

		// Equiangular sampling requires an explicitly bounded segment.  A
		// surface hit bounds it directly; otherwise a bounded medium AABB may.
		// Clamp the equiangular proposal bound to `equiangularMaxDist`
		// (firstAlphaPassRange) so alpha-rejected surfaces behind an endpoint
		// keep the exact same proposal interval as NEE's deterministic ray.
		const bool alphaBounded = ( equiangularMaxDist < maxDist );
		const Scalar proposalMaxDist = alphaBounded ? equiangularMaxDist : maxDist;
		const bool proposalSurfaceBounded = alphaBounded ? true : surfaceBounded;
		bool equiangularSegmentBounded = proposalSurfaceBounded;
		Scalar eqTNear = 0;
		Scalar eqTFar = proposalMaxDist;
		{
			Point3 bbMin, bbMax;
			if( pMedium->GetBoundingBox( bbMin, bbMax ) )
			{
				Scalar tEntry = 0, tExit = proposalMaxDist;
				const Scalar invX = (fabs(ray.Dir().x) > 1e-20) ? 1.0 / ray.Dir().x : 0;
				const Scalar invY = (fabs(ray.Dir().y) > 1e-20) ? 1.0 / ray.Dir().y : 0;
				const Scalar invZ = (fabs(ray.Dir().z) > 1e-20) ? 1.0 / ray.Dir().z : 0;

				bool aabbHit = true;
				if( invX != 0 ) {
					Scalar t0 = (bbMin.x - ray.origin.x) * invX;
					Scalar t1 = (bbMax.x - ray.origin.x) * invX;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.x < bbMin.x || ray.origin.x > bbMax.x ) {
					aabbHit = false;
				}
				if( aabbHit && invY != 0 ) {
					Scalar t0 = (bbMin.y - ray.origin.y) * invY;
					Scalar t1 = (bbMax.y - ray.origin.y) * invY;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.y < bbMin.y || ray.origin.y > bbMax.y ) {
					aabbHit = false;
				}
				if( aabbHit && invZ != 0 ) {
					Scalar t0 = (bbMin.z - ray.origin.z) * invZ;
					Scalar t1 = (bbMax.z - ray.origin.z) * invZ;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.z < bbMin.z || ray.origin.z > bbMax.z ) {
					aabbHit = false;
				}

				if( aabbHit && tEntry < tExit )
				{
					eqTNear = fmax( 0.0, tEntry );
					eqTFar = fmin( proposalMaxDist, tExit );
					equiangularSegmentBounded = true;
				}
				else
				{
					equiangularSegmentBounded = false;
				}
			}
		}

		const Scalar wEq = ( equiangularSegmentBounded && eqTFar > eqTNear ) ?
			pMedium->EvalEquiangularStrategyWeight( ray, eqTNear, eqTFar ) : 0.0;
		if( !(wEq > 0.0) )
		{
			// Medium AABB does not intersect active extinction along the ray — plain delta tracking.
			out.t = pMedium->SampleDistance( ray, maxDist, sampler, out.scattered );
			return out;
		}
		const Scalar wDt = 1.0 - wEq;

		VolumeEmissionPivotState pivots;
		Point3 selectedPivot;
		Scalar selectedPivotPdf = 0.0;
		if( !pLS->ResolveVolumeEmissionPivots(sampler,sharedPivots,pivots) ||
			!pLS->SampleEquiangularPivot(
				pivots, sampler.Get1D(), selectedPivot, selectedPivotPdf ) ) {
			out.t = pMedium->SampleDistance( ray, maxDist, sampler, out.scattered );
			return out;
		}

		const Scalar xiStrategy = sampler.Get1D();

		if( xiStrategy < wDt )
		{
			// Delta tracking strategy with PDF.
			IMedium::DistanceSample ds = pMedium->SampleDistanceWithPdf(
				ray, maxDist, sampler );
			out.t = ds.t;
			out.scattered = ds.scattered;

			if( out.scattered )
			{
				const Scalar pdf_dt = pMedium->EvalDistancePdf( ray, out.t, true, maxDist );
				const Scalar pdf_eq = ( out.t <= proposalMaxDist )
					? pLS->EquiangularDistancePdf( pivots, ray, eqTNear, eqTFar, true, out.t )
					: Scalar( 0 );
				out.combinedPdf = wDt * pdf_dt + wEq * pdf_eq;
				out.wDt = wDt;
				out.wEq = wEq;
				out.pdfEq = pdf_eq;
				if( pMedium->IsFireMedium() || sharedPivots != 0 ) {
					if( out.t <= proposalMaxDist ) {
						const MISWeights::LogDensity logDensity =
							pLS->EvaluateVolumeEmissionDistanceLogDensityPel(
								*pMedium,ray,proposalMaxDist,proposalSurfaceBounded,&pivots,out.t,true);
						out.logCombinedPdf = logDensity.hasSupport ?
							logDensity.value : -RISE_INFINITY;
					} else {
						out.logCombinedPdf = ( wDt > 0.0 )
							? ( std::log( wDt ) + pMedium->EvalLogDistancePdf( ray, out.t, true, maxDist ) )
							: -RISE_INFINITY;
					}
				} else {
					out.logCombinedPdf = ( out.combinedPdf > 0.0 )
						? std::log( out.combinedPdf ) : -RISE_INFINITY;
				}
				out.useExplicitThroughput = true;
			}
			else
			{
				// No-scatter outcome under equiangular MIS.  Equiangular ONLY
				// proposes scatter events, so a no-scatter outcome can arise
				// ONLY from this delta-tracking strategy, chosen with prob wDt.
				out.noScatterPdfScale = wDt;
				out.wDt = wDt;
				out.wEq = wEq;
				out.pdfEq = 0.0;
			}
		}
		else
		{
			// Equiangular strategy: sample distance toward the selected light.
			// Unlike delta tracking, equiangular ONLY proposes scatter events.
			EquiangularSampling::Sample eqSample =
				EquiangularSampling::SampleDistance(
					ray, selectedPivot, eqTNear, eqTFar, true, sampler.Get1D() );
			out.t = eqSample.t;

			if( out.t > eqTNear && out.t < proposalMaxDist )
			{
				const Point3 eqPt = ray.PointAtLength( out.t );
				const MediumCoefficients eqCoeff = pMedium->GetCoefficients( eqPt );

				if( ColorMath::MaxValue( eqCoeff.sigma_t ) > 0 )
				{
					out.scattered = true;
					const Scalar pdf_dt = pMedium->EvalDistancePdf( ray, out.t, true, maxDist );
					const Scalar pdf_eq = pLS->EquiangularDistancePdf(
						pivots, ray, eqTNear, eqTFar, true, out.t );
					out.combinedPdf = wDt * pdf_dt + wEq * pdf_eq;
					out.wDt = wDt;
					out.wEq = wEq;
					out.pdfEq = pdf_eq;
					if( pMedium->IsFireMedium() || sharedPivots != 0 ) {
						const MISWeights::LogDensity logDensity =
							pLS->EvaluateVolumeEmissionDistanceLogDensityPel(
								*pMedium,ray,proposalMaxDist,proposalSurfaceBounded,&pivots,out.t,true);
						out.logCombinedPdf = logDensity.hasSupport ?
							logDensity.value : -RISE_INFINITY;
					} else {
						out.logCombinedPdf = ( out.combinedPdf > 0.0 )
							? std::log( out.combinedPdf ) : -RISE_INFINITY;
					}
					out.useExplicitThroughput = true;
				}
				else
				{
					// Zero-density scatter proposal — zero weight, not a transmission.
					out.zeroContrib = true;
				}
			}
			else
			{
				// Sample outside medium range — zero contribution.
				out.zeroContrib = true;
			}
		}

		return out;
	}

	//
	// Spectral (single-wavelength) variant of SampleDistanceWithEquiangularMIS.
	// Structure identical to the RGB version; uses NM medium calls.
	// The combinedPdf is in distance measure — the caller multiplies
	// Tr_w * sigma_s_w (per-wavelength) by 1/combinedPdf to form the
	// scatter-event throughput.  HWSS callers reuse the same hero-driven
	// combinedPdf across all tracked wavelengths (one-sample MIS).
	//
	static MediumSampleOutcome SampleDistanceWithEquiangularMIS_NM(
		const IMedium* pMedium,
		const Ray& ray,
		const Scalar maxDist,
		const bool surfaceBounded,
		const Scalar nm,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionPivotState* sharedPivots,
		ISampler& sampler,
		const Scalar equiangularMaxDist = RISE_INFINITY
		)
	{
		MediumSampleOutcome out;
		out.t = 0;
		out.scattered = false;
		out.combinedPdf = 0;
		out.logCombinedPdf = 0;
		out.useExplicitThroughput = false;
		out.zeroContrib = false;
		out.noScatterPdfScale = 1.0;

		const bool useEquiangularMIS = pLS &&
			pLS->IsEquiangularPivotDistributionValid() &&
			pLS->GetEquiangularPivotEntryCount() > 0;
		if( !useEquiangularMIS )
		{
			out.t = pMedium->SampleDistanceNM( ray, maxDist, nm, sampler, out.scattered );
			return out;
		}

		// Clamp the equiangular proposal bound to `equiangularMaxDist`
		// (firstAlphaPassRange) so alpha-rejected surfaces behind a volume
		// endpoint keep the exact same proposal interval as NEE's deterministic ray.
		const bool alphaBounded = ( equiangularMaxDist < maxDist );
		const Scalar proposalMaxDist = alphaBounded ? equiangularMaxDist : maxDist;
		const bool proposalSurfaceBounded = alphaBounded ? true : surfaceBounded;
		bool equiangularSegmentBounded = proposalSurfaceBounded;
		Scalar eqTNear = 0;
		Scalar eqTFar = proposalMaxDist;
		{
			Point3 bbMin, bbMax;
			if( pMedium->GetBoundingBox( bbMin, bbMax ) )
			{
				Scalar tEntry = 0, tExit = proposalMaxDist;
				const Scalar invX = (fabs(ray.Dir().x) > 1e-20) ? 1.0 / ray.Dir().x : 0;
				const Scalar invY = (fabs(ray.Dir().y) > 1e-20) ? 1.0 / ray.Dir().y : 0;
				const Scalar invZ = (fabs(ray.Dir().z) > 1e-20) ? 1.0 / ray.Dir().z : 0;

				bool aabbHit = true;
				if( invX != 0 ) {
					Scalar t0 = (bbMin.x - ray.origin.x) * invX;
					Scalar t1 = (bbMax.x - ray.origin.x) * invX;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.x < bbMin.x || ray.origin.x > bbMax.x ) {
					aabbHit = false;
				}
				if( aabbHit && invY != 0 ) {
					Scalar t0 = (bbMin.y - ray.origin.y) * invY;
					Scalar t1 = (bbMax.y - ray.origin.y) * invY;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.y < bbMin.y || ray.origin.y > bbMax.y ) {
					aabbHit = false;
				}
				if( aabbHit && invZ != 0 ) {
					Scalar t0 = (bbMin.z - ray.origin.z) * invZ;
					Scalar t1 = (bbMax.z - ray.origin.z) * invZ;
					if( t0 > t1 ) { const Scalar tmp = t0; t0 = t1; t1 = tmp; }
					tEntry = fmax( tEntry, t0 );
					tExit = fmin( tExit, t1 );
				} else if( ray.origin.z < bbMin.z || ray.origin.z > bbMax.z ) {
					aabbHit = false;
				}

				if( aabbHit && tEntry < tExit )
				{
					eqTNear = fmax( 0.0, tEntry );
					eqTFar = fmin( proposalMaxDist, tExit );
					equiangularSegmentBounded = true;
				}
				else
				{
					equiangularSegmentBounded = false;
				}
			}
		}

		const Scalar wEq = ( equiangularSegmentBounded && eqTFar > eqTNear ) ?
			pMedium->EvalEquiangularStrategyWeight( ray, eqTNear, eqTFar ) : 0.0;
		if( !(wEq > 0.0) )
		{
			out.t = pMedium->SampleDistanceNM( ray, maxDist, nm, sampler, out.scattered );
			return out;
		}
		const Scalar wDt = 1.0 - wEq;

		VolumeEmissionPivotState pivots;
		Point3 selectedPivot;
		Scalar selectedPivotPdf = 0.0;
		if( !pLS->ResolveVolumeEmissionPivots(sampler,sharedPivots,pivots) ||
			!pLS->SampleEquiangularPivot(
				pivots, sampler.Get1D(), selectedPivot, selectedPivotPdf ) ) {
			out.t = pMedium->SampleDistanceNM(
				ray, maxDist, nm, sampler, out.scattered );
			return out;
		}

		const Scalar xiStrategy = sampler.Get1D();

		if( xiStrategy < wDt )
		{
			IMedium::DistanceSample ds = pMedium->SampleDistanceWithPdfNM(
				ray, maxDist, nm, sampler );
			out.t = ds.t;
			out.scattered = ds.scattered;

			if( out.scattered )
			{
				const Scalar pdf_dt = pMedium->EvalDistancePdfNM(
					ray, out.t, true, maxDist, nm );
				const Scalar pdf_eq = ( out.t <= proposalMaxDist )
					? pLS->EquiangularDistancePdf( pivots, ray, eqTNear, eqTFar, true, out.t )
					: Scalar( 0 );
				out.combinedPdf = wDt * pdf_dt + wEq * pdf_eq;
				out.wDt = wDt;
				out.wEq = wEq;
				out.pdfEq = pdf_eq;
				if( pMedium->IsFireMedium() || sharedPivots != 0 || !(out.combinedPdf > 0.0) ) {
					if( out.t <= proposalMaxDist ) {
						const MISWeights::LogDensity logDensity =
							pLS->EvaluateVolumeEmissionDistanceLogDensityNM(
								*pMedium,ray,proposalMaxDist,proposalSurfaceBounded,&pivots,nm,out.t,true);
						out.logCombinedPdf = logDensity.hasSupport ?
							logDensity.value : -RISE_INFINITY;
					} else {
						out.logCombinedPdf = ( wDt > 0.0 )
							? ( std::log( wDt ) + pMedium->EvalLogDistancePdfNM( ray, out.t, true, maxDist, nm ) )
							: -RISE_INFINITY;
					}
				} else {
					out.logCombinedPdf = std::log( out.combinedPdf );
				}
				out.useExplicitThroughput = true;
			}
			else
			{
				// No-scatter outcome under equiangular MIS: reachable only via
				// this delta-tracking strategy (chosen with prob wDt).  See the
				// RGB variant for the rationale — the survival sites divide by wDt.
				out.noScatterPdfScale = wDt;
				out.wDt = wDt;
				out.wEq = wEq;
				out.pdfEq = 0.0;
			}
		}
		else
		{
			EquiangularSampling::Sample eqSample =
				EquiangularSampling::SampleDistance(
					ray, selectedPivot, eqTNear, eqTFar, true, sampler.Get1D() );
			out.t = eqSample.t;

			if( out.t > eqTNear && out.t < proposalMaxDist )
			{
				const Point3 eqPt = ray.PointAtLength( out.t );
				const MediumCoefficientsNM eqCoeff = pMedium->GetCoefficientsNM( eqPt, nm );

				if( eqCoeff.sigma_t > 0 )
				{
					out.scattered = true;
					const Scalar pdf_dt = pMedium->EvalDistancePdfNM(
						ray, out.t, true, maxDist, nm );
					const Scalar pdf_eq = pLS->EquiangularDistancePdf(
						pivots, ray, eqTNear, eqTFar, true, out.t );
					out.combinedPdf = wDt * pdf_dt + wEq * pdf_eq;
					out.wDt = wDt;
					out.wEq = wEq;
					out.pdfEq = pdf_eq;
					if( pMedium->IsFireMedium() || sharedPivots != 0 || !(out.combinedPdf > 0.0) ) {
						const MISWeights::LogDensity logDensity =
							pLS->EvaluateVolumeEmissionDistanceLogDensityNM(
								*pMedium,ray,proposalMaxDist,proposalSurfaceBounded,&pivots,nm,out.t,true);
						out.logCombinedPdf = logDensity.hasSupport ?
							logDensity.value : -RISE_INFINITY;
					} else {
						out.logCombinedPdf = std::log( out.combinedPdf );
					}
					out.useExplicitThroughput = true;
				}
				else
				{
					out.zeroContrib = true;
				}
			}
			else
			{
				out.zeroContrib = true;
			}
		}

		return out;
	}

	static inline IRayCaster::RAY_STATE::RayType PathTracingRayType(
		const ScatteredRay& scat
		)
	{
		return (scat.type == ScatteredRay::eRayDiffuse && !scat.isDelta) ?
			IRayCaster::RAY_STATE::eRayDiffuse :
			IRayCaster::RAY_STATE::eRaySpecular;
	}

	//! Is this hit on an emitter that light sampling cannot draw at all?
	//! `LightSampler::Prepare` leaves a luminary out of the light table when
	//! its average exitance reads zero -- 32x32 stratified samples, or the
	//! emitter's own construction-time average when those all agree -- so
	//! emission confined to the gaps between the samples is left out while
	//! the surface still emits.  Nothing that draws from the table then
	//! reaches it: NEE, light subpaths, and SMS, which draws its emitter
	//! through SampleLight().  Such a hit has its only estimator in the
	//! scattered ray that found it (tests/UnlistedEmitterWeightTest.cpp).
	//! With no light sampler there is no table, and the answer is yes.
	static inline bool PTEmitterOutsideLightTable(
		const Implementation::LightSampler* pLS,
		const RayIntersection& ri
		)
	{
		if( !ri.pObject || !ri.pMaterial || !ri.pMaterial->GetEmitter() ) {
			return false;
		}
		// Membership alone does not imply that SMS can draw this point.
		// Apply this before suppression, including stochastic SMS paths
		// that have no replay record and the HWSS-to-NM handoff.
		return !pLS || !pLS->IsLuminaryInLightTable( ri.pObject ) ||
			!Implementation::LightSampler::AreaLightSupportsPoint( *ri.pObject, ri.geometric.ptIntersection, ri.geometric.ray.Dir() );
	}

	//! DL-295 (docs/DEBT_LEDGER.md section 9):
	//! is the specular chain this scatter extends one that SMS can NEVER
	//! have estimated?  Returns the value of the "SMS-uncovered chain"
	//! state AFTER @a scat:
	//!  * a NON-delta scatter starts a new chain at a new SMS anchor -> false;
	//!  * a chain already uncovered stays uncovered through every further
	//!    delta vertex (SMS rejects the WHOLE chain, see below) -> true;
	//!  * a delta scatter at a material SMS does not treat as a specular
	//!    caster -> true.
	//! SMS (ManifoldSolver) classifies a surface by
	//! `IMaterial::GetSpecularInfo( ri, ior ).isSpecular` and nothing else:
	//! its seed trace stops at the first hit reporting false, and its
	//! chain-visibility test (`SegmentOccludedByNonChainSpeculars`) treats
	//! such a hit as an opaque blocker.  So no SMS estimate ever contains
	//! a vertex whose material reports false, and a chain through one --
	//! a thin weave's delta GAP (DL-05's non-bending pass-through, and the
	//! fabric / coated / composite / luminaire wrappers that forward it),
	//! or CompositeSPF's delta-TAGGED walker exits (DL-24) -- has its only
	//! estimator in PT's own continuation.  Suppressing that continuation's
	//! emitter hit (PART 3's `nextConsiderEmission = false`, PART 1's
	//! `smsSuppressEmission` latch) on the premise that SMS covers it
	//! dropped the path outright: the DL-05 area closed form read 0 with
	//! `sms_enabled TRUE` against g*L0 without.  The query is made only
	//! at a delta vertex with SMS on, so every other render is untouched.
	static inline bool PTNextSMSChainUncovered(
		const bool bSMSEnabled,
		const bool bUncoveredNow,
		const ScatteredRay& scat,
		const RayIntersection& ri,
		const IORStack& iorStack
		)
	{
		if( !scat.isDelta ) {
			return false;
		}
		if( bUncoveredNow ) {
			return true;
		}
		if( !bSMSEnabled ) {
			return false;
		}
		return !( !ri.bMaterialFromMix && ri.pMaterial &&
            !(ri.pObject && SimulatedPointsGeometry::IsPoints(ri.pObject->GetGeometry())) &&
            ri.pMaterial->GetSpecularInfo( ri.geometric, iorStack ).isSpecular );
	}

	static inline Scalar GuidingTrainingLuminance( const RISEPel& pel )
	{
		return 0.212671 * pel[0] + 0.715160 * pel[1] + 0.072169 * pel[2];
	}

	static inline Vector3 GuidingCosineNormal( const RayIntersectionGeometric& rig )
	{
		Vector3 normal = rig.vNormal;
		if( Vector3Ops::Dot( rig.ray.Dir(), normal ) > NEARZERO ) {
			normal = -normal;
		}
		return normal;
	}

}

#ifdef RISE_ENABLE_OPENPGL
namespace
{
	static inline void SetPGLVec3FromRISEPel( pgl_vec3f& dst, const RISEPel& src )
	{
		dst.x = static_cast<float>( src[0] );
		dst.y = static_cast<float>( src[1] );
		dst.z = static_cast<float>( src[2] );
	}

	static inline void AddRISEPelToPGLVec3( pgl_vec3f& dst, const RISEPel& src )
	{
		dst.x += static_cast<float>( src[0] );
		dst.y += static_cast<float>( src[1] );
		dst.z += static_cast<float>( src[2] );
	}

	// One pending Adam update for the per-cell learned α.  Populated
	// at one-sample MIS guide-selection time and applied after the
	// path completes so the f estimate uses the actual radiance that
	// flowed through the chosen direction (deltaResult / throughputBefore
	// · combinedPdf), not a BSDF-only proxy.  See Müller 2017 v2 / Tom94.
	struct PTIPendingGuideUpdate
	{
		uint32_t	cellId;
		Scalar		bsdfPdf;
		Scalar		guidePdf;
		Scalar		combinedPdf;
		Scalar		resultBefore;		///< lum(result) at sample time
		Scalar		throughputBefore;	///< lum(throughput) at sample time
	};

	static inline std::vector<PTIPendingGuideUpdate>& GetPTIPendingGuideUpdates()
	{
		static thread_local std::vector<PTIPendingGuideUpdate> pending;
		return pending;
	}

	struct PTIGuidingPathRecorder
	{
		PGLPathSegmentStorage storage;
		// Capacity passed to pglPathSegmentStorageReserve.  Tracked
		// here because openpgl 0.7.1's pglPathSegmentStorageNextSegment
		// has an off-by-one (`m_seg_idx + 1 <= m_max_seg_size`) that
		// performs ONE OOB write on call N+1 when the buffer was
		// reserved for N elements, BEFORE returning nullptr on call
		// N+2.  By the time the nullptr signal arrives, the heap has
		// already been corrupted.  We early-out at `numSegments + 1
		// >= reservedCapacity` so openpgl's bug never triggers (caught
		// 2026-04-29 by Application Verifier full-page-heap on
		// pt_jewel_vault.RISEscene during HQ render with path guiding
		// + dielectric refraction).
		int reservedCapacity;
		bool active;

		PTIGuidingPathRecorder() :
			storage( 0 ),
			reservedCapacity( 0 ),
			active( false )
		{
		}

		~PTIGuidingPathRecorder()
		{
			if( storage ) {
				pglReleasePathSegmentStorage( storage );
				storage = 0;
			}
		}

		void Begin()
		{
			// Reserve well above any plausible path complexity so the
			// per-pixel hot path never has to grow.  The dominant
			// contributors are: per-hit segments up to the integrator's
			// recursion depth, plus volume-scatter segments along each
			// participating-medium leg, plus one optional background
			// segment.  256 covers max_depth values comfortably even
			// when SMS / dispersion / heavy refraction inflate the
			// effective vertex count.
			static const size_t kReservedSegments = 256;

			if( !storage ) {
				storage = pglNewPathSegmentStorage();
				if( storage ) {
					pglPathSegmentStorageReserve( storage, kReservedSegments );
					reservedCapacity = static_cast<int>( kReservedSegments );
				}
			}

			if( storage ) {
				pglPathSegmentStorageClear( storage );
				active = true;
			} else {
				active = false;
			}
		}

		void End( PathGuidingField* field )
		{
			if( active && field && storage && pglPathSegmentGetNumSegments( storage ) > 0 ) {
				field->AddPathSegments( storage, false, false, true );
			}
			active = false;
		}
	};

	struct PTIGuidingPathScope
	{
		PTIGuidingPathRecorder* recorder;
		PathGuidingField* field;
		bool isRoot;

		PTIGuidingPathScope(
			PTIGuidingPathRecorder* recorder_,
			PathGuidingField* field_,
			const bool isRoot_
			) :
			recorder( recorder_ ),
			field( field_ ),
			isRoot( isRoot_ )
		{
		}

		~PTIGuidingPathScope()
		{
			if( isRoot && recorder ) {
				recorder->End( field );
			}
		}
	};

	static inline PTIGuidingPathRecorder& GetPTIGuidingPathRecorder()
	{
		static thread_local PTIGuidingPathRecorder recorder;
		return recorder;
	}

	// True when one more pglPathSegmentStorageNextSegment() call would
	// trigger openpgl 0.7.1's off-by-one OOB write.  See the comment
	// on PTIGuidingPathRecorder::reservedCapacity.
	static inline bool PTIGuidingAtCapacity(
		const PTIGuidingPathRecorder& recorder
		)
	{
		if( recorder.reservedCapacity <= 0 ) {
			return false;
		}
		return pglPathSegmentGetNumSegments( recorder.storage ) + 1 >= recorder.reservedCapacity;
	}

	static inline PGLPathSegmentData* BeginPTIGuidingSegment(
		PTIGuidingPathRecorder& recorder,
		const RayIntersectionGeometric& rig
		)
	{
		if( !recorder.active || !recorder.storage ) {
			return 0;
		}
		if( PTIGuidingAtCapacity( recorder ) ) {
			return 0;
		}

		PGLPathSegmentData* segment = pglPathSegmentStorageNextSegment( recorder.storage );
		if( !segment ) {
			return 0;
		}

		pglPoint3f( segment->position,
			static_cast<float>( rig.ptIntersection.x ),
			static_cast<float>( rig.ptIntersection.y ),
			static_cast<float>( rig.ptIntersection.z ) );

		pglVec3f( segment->directionOut,
			static_cast<float>( -rig.ray.Dir().x ),
			static_cast<float>( -rig.ray.Dir().y ),
			static_cast<float>( -rig.ray.Dir().z ) );

		const Vector3 normal = GuidingCosineNormal( rig );
		pglVec3f( segment->normal,
			static_cast<float>( normal.x ),
			static_cast<float>( normal.y ),
			static_cast<float>( normal.z ) );

		pglVec3f( segment->directionIn, 0.0f, 0.0f, 0.0f );
		segment->volumeScatter = false;
		segment->pdfDirectionIn = 0.0f;
		segment->isDelta = false;
		pglVec3f( segment->scatteringWeight, 0.0f, 0.0f, 0.0f );
		pglVec3f( segment->transmittanceWeight, 1.0f, 1.0f, 1.0f );
		pglVec3f( segment->directContribution, 0.0f, 0.0f, 0.0f );
		segment->miWeight = 1.0f;
		pglVec3f( segment->scatteredContribution, 0.0f, 0.0f, 0.0f );
		segment->russianRouletteSurvivalProbability = 1.0f;
		segment->eta = 1.0f;
		segment->roughness = 1.0f;
		segment->regionPtr = 0;

		return segment;
	}

	static inline void SetPTIGuidingDirectContribution(
		PGLPathSegmentData* segment,
		const RISEPel& contribution,
		const Scalar miWeight
		)
	{
		if( !segment ) {
			return;
		}
		SetPGLVec3FromRISEPel( segment->directContribution, contribution );
		segment->miWeight = static_cast<float>( miWeight );
	}

	static inline void AddPTIGuidingScatteredContribution(
		PGLPathSegmentData* segment,
		const RISEPel& contribution
		)
	{
		if( !segment ) {
			return;
		}
		AddRISEPelToPGLVec3( segment->scatteredContribution, contribution );
	}

	static inline void SetPTIGuidingContinuation(
		PGLPathSegmentData* segment,
		const Vector3& direction,
		const Scalar pdf,
		const RISEPel& scatteringWeight,
		const bool isDelta,
		const Scalar rrSurvivalProb,
		const Scalar eta,
		const Scalar roughness
		)
	{
		if( !segment ) {
			return;
		}

		pglVec3f( segment->directionIn,
			static_cast<float>( direction.x ),
			static_cast<float>( direction.y ),
			static_cast<float>( direction.z ) );
		segment->pdfDirectionIn = static_cast<float>( pdf );
		SetPGLVec3FromRISEPel( segment->scatteringWeight, scatteringWeight );
		segment->isDelta = isDelta;
		segment->roughness = static_cast<float>( roughness );
		segment->eta = static_cast<float>( eta > NEARZERO ? eta : 1.0 );
		segment->russianRouletteSurvivalProbability =
			static_cast<float>( rrSurvivalProb > 0 ? rrSurvivalProb : 1.0 );
	}

	static inline PGLPathSegmentData* BeginPTIGuidingVolumeSegment(
		PTIGuidingPathRecorder& recorder,
		const Point3& scatterPt,
		const Vector3& wo
		)
	{
		if( !recorder.active || !recorder.storage ) {
			return 0;
		}
		if( PTIGuidingAtCapacity( recorder ) ) {
			return 0;
		}

		PGLPathSegmentData* segment = pglPathSegmentStorageNextSegment( recorder.storage );
		if( !segment ) {
			return 0;
		}

		pglPoint3f( segment->position,
			static_cast<float>( scatterPt.x ),
			static_cast<float>( scatterPt.y ),
			static_cast<float>( scatterPt.z ) );

		pglVec3f( segment->directionOut,
			static_cast<float>( -wo.x ),
			static_cast<float>( -wo.y ),
			static_cast<float>( -wo.z ) );

		// Volumes have no surface normal; OpenPGL needs SOME unit vector
		// here (it's used to orient the cosine product, which is gated by
		// volumeScatter=true and shouldn't matter for medium events).
		pglVec3f( segment->normal, 0.0f, 0.0f, 1.0f );

		pglVec3f( segment->directionIn, 0.0f, 0.0f, 0.0f );
		segment->volumeScatter = true;
		segment->pdfDirectionIn = 0.0f;
		segment->isDelta = false;
		pglVec3f( segment->scatteringWeight, 0.0f, 0.0f, 0.0f );
		pglVec3f( segment->transmittanceWeight, 1.0f, 1.0f, 1.0f );
		pglVec3f( segment->directContribution, 0.0f, 0.0f, 0.0f );
		segment->miWeight = 1.0f;
		pglVec3f( segment->scatteredContribution, 0.0f, 0.0f, 0.0f );
		segment->russianRouletteSurvivalProbability = 1.0f;
		segment->eta = 1.0f;
		segment->roughness = 1.0f;
		segment->regionPtr = 0;

		return segment;
	}

	// Record an escaping ray's environment radiance as a terminal
	// "background" segment for the guiding field.
	//
	// CONVENTION (must match SetPTIGuidingDirectContribution, the surface
	// emission recorder): `directContribution` carries the RAW, UNWEIGHTED
	// radiance and `miWeight` carries the MIS weight that would be applied
	// to it.  OpenPGL's own documentation for PGLPathSegmentData spells this
	// out -- "The MIS weight which would be applied to directContribution
	// (e.g., miWeight = bsdfPDF^2/(bsdfPDF^2+neePDF^2))" -- and the field
	// trains on L, using miWeight only to reconstruct the estimator.
	// Storing an already-weighted value here with miWeight = 1.0 (as this
	// helper did when its only caller was unreachable) makes the field learn
	// L * w instead of L, systematically under-training the bright env
	// directions that env-NEE also samples -- exactly the directions guiding
	// most needs to know about.
	//
	// NOTE, honestly: RISE has no guiding regression test that exercises an
	// environment-lit scene, so this correction is argued from the OpenPGL
	// contract and the sibling emission site rather than measured.  A
	// guiding-vs-env test is out of scope here.
	static inline void AddPTIGuidingBackgroundSegment(
		PTIGuidingPathRecorder& recorder,
		const Ray& ray,
		const RISEPel& radiance,
		const Scalar miWeight
		)
	{
		if( !recorder.active || !recorder.storage ) {
			return;
		}
		if( PTIGuidingAtCapacity( recorder ) ) {
			return;
		}

		PGLPathSegmentData* segment = pglPathSegmentStorageNextSegment( recorder.storage );
		if( !segment ) {
			return;
		}

		const Point3 farPoint(
			ray.origin.x + ray.Dir().x * 1.0e6,
			ray.origin.y + ray.Dir().y * 1.0e6,
			ray.origin.z + ray.Dir().z * 1.0e6 );

		pglPoint3f( segment->position,
			static_cast<float>( farPoint.x ),
			static_cast<float>( farPoint.y ),
			static_cast<float>( farPoint.z ) );
		pglVec3f( segment->directionOut,
			static_cast<float>( -ray.Dir().x ),
			static_cast<float>( -ray.Dir().y ),
			static_cast<float>( -ray.Dir().z ) );
		pglVec3f( segment->normal, 0.0f, 0.0f, 1.0f );
		pglVec3f( segment->directionIn, 0.0f, 0.0f, 0.0f );
		segment->volumeScatter = false;
		segment->pdfDirectionIn = 0.0f;
		segment->isDelta = false;
		pglVec3f( segment->scatteringWeight, 0.0f, 0.0f, 0.0f );
		pglVec3f( segment->transmittanceWeight, 1.0f, 1.0f, 1.0f );
		SetPGLVec3FromRISEPel( segment->directContribution, radiance );
		segment->miWeight = static_cast<float>( miWeight );
		pglVec3f( segment->scatteredContribution, 0.0f, 0.0f, 0.0f );
		segment->russianRouletteSurvivalProbability = 1.0f;
		segment->eta = 1.0f;
		segment->roughness = 1.0f;
		segment->regionPtr = 0;
	}
}
#endif // RISE_ENABLE_OPENPGL


//////////////////////////////////////////////////////////////////////
// Phase 2b tag-dispatch helpers (Pre-Phase-1 Piece 3)
//
// Collapse the Pel (RISEPel) and NM (Scalar + nm) variants of the
// path-tracing inner loop into templated bodies.  Each helper forwards
// at compile time to the matching member of the existing dual-signature
// API (GetCoefficients/GetCoefficientsNM, EvalTransmittance/
// EvalTransmittanceNM, EvaluateInScattering/EvaluateInScatteringNM,
// GetRadiance/GetRadianceNM, ...) selected on the tag.  No new logic;
// mirrors the VCMIntegrator Phase-2a pattern.  HWSS is NOT a tag — it is
// the hero-driven bundle handled by IntegrateRayHWSS / IntegrateFromHitHWSS
// (see SpectralValueTraits.h header comment).
//////////////////////////////////////////////////////////////////////
namespace
{
	// Contribution-gate magnitude.  Pel -> max channel; Scalar -> the
	// value itself (NO fabs, preserving the signed `<= 0` / `> 0` skip
	// semantics the NM path relies on).  Mirrors VCM's PositiveMagnitude.
	inline Scalar PTPositiveMagnitude( const RISEPel& v ) { return ColorMath::MaxValue( v ); }
	inline Scalar PTPositiveMagnitude( const Scalar  v ) { return v; }
	[[maybe_unused]] inline bool PTIsFiniteValue( const RISEPel& v ) {
		return RISE::IsFiniteDouble( v[0] ) && RISE::IsFiniteDouble( v[1] ) && RISE::IsFiniteDouble( v[2] );
	}
	[[maybe_unused]] inline bool PTIsFiniteValue( const Scalar v ) {
		return RISE::IsFiniteDouble( v );
	}

	template<class Tag>
	struct PTClosureTraits;

	template<>
	struct PTClosureTraits<PelTag>
	{
		using Closure = IContinuationClosurePel;
		using Guard = ContinuationClosurePelGuard;
		using Sample = ContinuationSamplePel;
		static const Closure* Make(
			const IMaterial& mat, const RayIntersectionGeometric& ri,
			const IORStack& ior, const PelTag&, const ContinuationPathState& ps )
		{
			return mat.MakeContinuationClosurePel( ri, ior, ps );
		}
		static RISEPel EvalVolumeNEE(
			const Implementation::LightSampler& ls,
			const RayIntersectionGeometric& ri,
			const Closure& cl,
			const ContinuationAvailability& av,
			const PelTag&,
			const VolumeEmissionVertexSample& vs,
			const IMedium* m,
			const IObject* mo,
			const IORStack* st,
			const bool nonEmissiveMediaDeterministic )
		{
			return ls.EvaluateVolumeDirectLightingFromClosurePel(
				ri, cl, av, vs, m, mo, st, nonEmissiveMediaDeterministic );
		}
	};

	template<>
	struct PTClosureTraits<NMTag>
	{
		using Closure = IContinuationClosureNM;
		using Guard = ContinuationClosureNMGuard;
		using Sample = ContinuationSampleNM;
		static const Closure* Make(
			const IMaterial& mat, const RayIntersectionGeometric& ri,
			const IORStack& ior, const NMTag& tag, const ContinuationPathState& ps )
		{
			return mat.MakeContinuationClosureNM( ri, ior, tag.nm, ps );
		}
		static Scalar EvalVolumeNEE(
			const Implementation::LightSampler& ls,
			const RayIntersectionGeometric& ri,
			const Closure& cl,
			const ContinuationAvailability& av,
			const NMTag& tag,
			const VolumeEmissionVertexSample& vs,
			const IMedium* m,
			const IObject* mo,
			const IORStack* st,
			const bool nonEmissiveMediaDeterministic )
		{
			return ls.EvaluateSpectralVolumeDirectLightingFromClosureNM(
				ri, cl, av, tag.nm, vs, m, mo, st, nonEmissiveMediaDeterministic );
		}
	};

	// Multiplicative identity in the value type (Pel -> (1,1,1); Scalar -> 1).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTValueOne();
	template<> inline RISEPel PTValueOne<PelTag>() { return RISEPel( 1, 1, 1 ); }
	template<> inline Scalar  PTValueOne<NMTag>()  { return Scalar( 1 ); }

	// Keep the Pel instantiation byte-for-byte on its pre-fire arithmetic;
	// only NM has a source value to add in steps 4-6.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTCombineMediumSource(
		const typename SpectralValueTraits<Tag>::value_type& source,
		const typename SpectralValueTraits<Tag>::value_type& transport )
	{
		if constexpr ( SpectralValueTraits<Tag>::is_pel ) {
			return transport;
		}
		return source + transport;
	}

	// Reduce a transmittance value to the scalar used in the legacy
	// max-channel medium-throughput denominator (Pel -> min channel).
	inline Scalar PTTrReduced( const RISEPel& Tr ) { return ColorMath::MinValue( Tr ); }

	// value_type divided by a scalar, preserving the per-variant
	// arithmetic exactly: Pel multiplies by the reciprocal (matching the
	// original `RISEPel * (1.0/d)`); Scalar divides (matching `Scalar/d`).
	inline RISEPel PTDivByScalar( const RISEPel& v, const Scalar d ) { return v * ( Scalar( 1 ) / d ); }
	inline Scalar  PTDivByScalar( const Scalar  v, const Scalar d ) { return v / d; }

	// Analog no-scatter survival weight.  SampleDistance is an ANALOG
	// estimator: reaching the surface (or escaping) WITHOUT scattering is a
	// stochastic survival event whose probability already carries the
	// Beer-Lambert factor.  Multiplying throughput by Tr again would
	// double-count attenuation (a pure absorber would render exp(-2*sigma_a*d)).
	// The correct weight is Tr / pSurvival, where pSurvival is the
	// DETERMINISTIC no-scatter survival pdf obtained from
	// IMedium::EvalDistancePdf[NM]( ray, dist, /*scattered=*/false, dist ).
	//
	// Why the deterministic pdf and NOT MinValue(EvalTransmittance): for a
	// HomogeneousMedium the two are identical -- EvalDistancePdf(false) returns
	// exp(-sigma_t_max*d) = MinValue(Tr) (Pel) and EvalDistancePdfNM(false)
	// returns exp(-sigma_t(lambda)*d) = EvalTransmittanceNM (so the NM weight is
	// exactly 1).  For a HeterogeneousMedium, however, EvalTransmittance is a
	// STOCHASTIC ratio-tracking estimate, so MinValue(EvalTransmittance) would
	// be a random denominator (a biased ratio-of-random-estimates).
	// HeterogeneousMedium overrides EvalDistancePdf[NM] with a deterministic
	// Simpson-quadrature optical depth, so pSurvival is deterministic there too
	// and the weight Tr / pSurvival is the correct unbiased no-scatter weight.
	// The numerator stays the per-channel unbiased transmittance estimate Tr.
	//
	// Guard: divide only when pSurvival > 0 (a non-positive survival pdf means
	// "no attenuation to apply"); otherwise return the value-type multiplicative
	// identity (1).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTSurvivalWeight(
		const typename SpectralValueTraits<Tag>::value_type& Tr,
		const Scalar pSurvival )
	{
		if( pSurvival > 0 ) {
			return PTDivByScalar( Tr, pSurvival );
		}
		return PTValueOne<Tag>();
	}

	// Medium scattering coefficients reduced to what the throughput math
	// needs: the value_type scattering coefficient sigma_s, plus a scalar
	// extinction used for the gate + denominator (Pel -> max channel of
	// sigma_t, matching ColorMath::MaxValue; Scalar -> sigma_t itself).
	template<class Tag>
	struct PTMediumScatter
	{
		typename SpectralValueTraits<Tag>::value_type sigma_s;
		Scalar sigmaTReduced;
	};

	template<class Tag>
	inline PTMediumScatter<Tag> PTGetMediumScatter(
		const IMedium* pMedium, const Point3& pt, const Tag& tag );

	template<>
	inline PTMediumScatter<PelTag> PTGetMediumScatter<PelTag>(
		const IMedium* pMedium, const Point3& pt, const PelTag& )
	{
		const MediumCoefficients c = pMedium->GetCoefficients( pt );
		const Scalar sigmaTReduced = pMedium->IsFireMedium()
			? IMedium::PelProposalExtinction( c.sigma_t )
			: ColorMath::MaxValue( c.sigma_t );
		return PTMediumScatter<PelTag>{ c.sigma_s, sigmaTReduced };
	}

	template<>
	inline PTMediumScatter<NMTag> PTGetMediumScatter<NMTag>(
		const IMedium* pMedium, const Point3& pt, const NMTag& tag )
	{
		const MediumCoefficientsNM c = pMedium->GetCoefficientsNM( pt, tag.nm );
		return PTMediumScatter<NMTag>{ c.sigma_s, c.sigma_t };
	}

	// Beer-Lambert transmittance along a ray segment.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvalTransmittance(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const Tag& tag );

	template<>
	inline RISEPel PTEvalTransmittance<PelTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const PelTag& )
	{ return pMedium->EvalTransmittance( ray, dist ); }

	// A fire-Pel collision is evaluated against the deterministic projected
	// coefficient field.  Its distance density is deterministic as well, so a
	// stochastic ratio-tracking numerator would form a biased ratio and would
	// change with tracker variance.  Ordinary Pel media retain their legacy
	// stochastic transmittance path.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvalCollisionTransmittance(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const Tag& tag )
	{
		return PTEvalTransmittance<Tag>( pMedium, ray, dist, tag );
	}

	template<>
	inline RISEPel PTEvalCollisionTransmittance<PelTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const PelTag& tag )
	{
		return pMedium->IsFireMedium() ?
			pMedium->EvalDeterministicTransmittancePel( ray, dist ) :
			PTEvalTransmittance<PelTag>( pMedium, ray, dist, tag );
	}

	template<>
	inline Scalar PTEvalTransmittance<NMTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const NMTag& tag )
	{ return pMedium->EvalTransmittanceNM( ray, dist, tag.nm ); }

	// Deterministic no-scatter survival pdf along a ray segment: the
	// denominator of PTSurvivalWeight.  Pel routes to EvalDistancePdf, NM to
	// EvalDistancePdfNM.  For HomogeneousMedium this equals MinValue(Tr) (Pel)
	// / EvalTransmittanceNM (NM); for HeterogeneousMedium it is the deterministic
	// Simpson optical depth (NOT the stochastic EvalTransmittance).
	template<class Tag>
	inline Scalar PTEvalNoScatterSurvivalPdf(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const Tag& tag );

	template<>
	inline Scalar PTEvalNoScatterSurvivalPdf<PelTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const PelTag& )
	{ return pMedium->EvalDistancePdf( ray, dist, /*scattered=*/false, dist ); }

	template<>
	[[maybe_unused]] inline Scalar PTEvalNoScatterSurvivalPdf<NMTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist, const NMTag& tag )
	{ return pMedium->EvalDistancePdfNM( ray, dist, /*scattered=*/false, dist, tag.nm ); }

	// Analog no-scatter continuation weight.  In the scalar NM measure the
	// physical Beer-Lambert transmittance and the delta-tracking no-event atom
	// are the same deterministic T_det.  Their ratio therefore cancels exactly;
	// only the explicit strategy-selection mass (0.5 for the DT half of the
	// equiangular mixture, otherwise 1) remains.  Evaluating a second stochastic
	// ratio-tracking Tr here would multiply downstream null-boundary source by an
	// unnecessary estimator and violates §7.2.2's pinned T_det/P_0 update.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTNoScatterSurvivalWeight(
		const IMedium* pMedium, const Ray& ray, const Scalar dist,
		const Scalar noScatterPdfScale, const Tag& tag );

	template<>
	inline RISEPel PTNoScatterSurvivalWeight<PelTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar dist,
		const Scalar noScatterPdfScale, const PelTag& tag )
	{
		if( pMedium->IsFireMedium() ) {
			const MultichannelHeterogeneousMedium* pFire =
				dynamic_cast<const MultichannelHeterogeneousMedium*>( pMedium );
			RISEPel tauPel( 0, 0, 0 );
			Scalar tauProp = 0.0;
			if( pFire && pFire->EvalDeterministicOpticalDepthPel( ray, dist, tauPel, tauProp ) ) {
				const Scalar invScale = ( noScatterPdfScale > 0.0 ) ? ( Scalar(1) / noScatterPdfScale ) : Scalar(1);
				RISEPel weight( 1, 1, 1 );
				for( int c = 0; c < 3; ++c ) {
					const Scalar diff = std::clamp( tauProp - tauPel[c], Scalar(-700.0), Scalar(700.0) );
					weight[c] = std::exp( diff ) * invScale;
				}
				return weight;
			}
		}
		const RISEPel Tr = PTEvalTransmittance<PelTag>(pMedium,ray,dist,tag);
		const Scalar pSurvival = noScatterPdfScale *
			PTEvalNoScatterSurvivalPdf<PelTag>(pMedium,ray,dist,tag);
		return PTSurvivalWeight<PelTag>(Tr,pSurvival);
	}

	template<>
	inline Scalar PTNoScatterSurvivalWeight<NMTag>(
		const IMedium*, const Ray&, const Scalar,
		const Scalar noScatterPdfScale, const NMTag& )
	{
		return PathTransportUtilities::NMNoEventSurvivalWeight(
			noScatterPdfScale);
	}

	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTComputeMediumScatterWeight(
		const IMedium* pCurrentMedium,
		const Ray& ray,
		const Scalar t_m,
		const Scalar maxDist,
		const MediumSampleOutcome& mso,
		const PTMediumScatter<Tag>& coeff,
		const Tag& tag )
	{
		using Traits = SpectralValueTraits<Tag>;
		using Value = typename Traits::value_type;
		Value medWeight = Traits::zero();
		if constexpr ( Traits::is_pel ) {
			if( pCurrentMedium->IsFireMedium() ) {
				const MultichannelHeterogeneousMedium* pFire =
					dynamic_cast<const MultichannelHeterogeneousMedium*>( pCurrentMedium );
				RISEPel tauPel( 0, 0, 0 );
				Scalar tauProp = 0.0;
				if( pFire && pFire->EvalDeterministicOpticalDepthPel( ray, t_m, tauPel, tauProp ) ) {
					if( mso.useExplicitThroughput ) {
						if( PTIsValidLogDensity( mso.logCombinedPdf ) ) {
							for( int c = 0; c < 3; ++c ) {
								const Scalar diff = std::clamp(
									-tauPel[c] - mso.logCombinedPdf, Scalar(-700.0), Scalar(700.0) );
								medWeight[c] = std::exp( diff ) * coeff.sigma_s[c];
							}
						}
						return medWeight;
					}
					const Scalar sigmaTProp = coeff.sigmaTReduced;
					if( sigmaTProp > 0.0 ) {
						for( int c = 0; c < 3; ++c ) {
							const Scalar diff = std::clamp(
								tauProp - tauPel[c], Scalar(-700.0), Scalar(700.0) );
							medWeight[c] = std::exp( diff ) * ( coeff.sigma_s[c] / sigmaTProp );
						}
					}
					return medWeight;
				}
			}
			const Value Tr = PTEvalCollisionTransmittance<Tag>( pCurrentMedium, ray, t_m, tag );
			if( mso.useExplicitThroughput && mso.combinedPdf > 0 ) {
				medWeight = PTDivByScalar( Tr * coeff.sigma_s, mso.combinedPdf );
			} else if( pCurrentMedium->IsFireMedium() ) {
				const Scalar logPdf = pCurrentMedium->EvalLogDistancePdf( ray, t_m, true, maxDist );
				const Scalar collisionPdf = PTIsValidLogDensity( logPdf )
					? std::exp( std::clamp( logPdf, Scalar(-700.0), Scalar(700.0) ) )
					: 0.0;
				if( PathTransportUtilities::IsPositiveFiniteDensity( collisionPdf ) ) {
					medWeight = PTDivByScalar( Tr * coeff.sigma_s, collisionPdf );
				}
			} else if( coeff.sigmaTReduced > 0 ) {
				const Scalar Tr_scalar = PTTrReduced( Tr );
				if( Tr_scalar > 0 ) {
					medWeight = PTDivByScalar( Tr * coeff.sigma_s, coeff.sigmaTReduced * Tr_scalar );
				}
			}
			return medWeight;
		} else {
			if( mso.useExplicitThroughput ) {
				if( mso.combinedPdf > 0 ) {
					const Scalar Tr = PTEvalCollisionTransmittance<Tag>( pCurrentMedium, ray, t_m, tag );
					medWeight = ( Tr * coeff.sigma_s ) / mso.combinedPdf;
				} else if( PTIsValidLogDensity( mso.logCombinedPdf ) && coeff.sigmaTReduced > 0 ) {
					const Scalar logPdfDt = pCurrentMedium->EvalLogDistancePdfNM(
						ray, t_m, true, maxDist, tag.nm );
					if( PTIsValidLogDensity( logPdfDt ) ) {
						const Scalar logTr = logPdfDt - std::log( coeff.sigmaTReduced );
						const Scalar diff = std::clamp(
							logTr - mso.logCombinedPdf, Scalar(-700.0), Scalar(700.0) );
						medWeight = std::exp( diff ) * coeff.sigma_s;
					}
				}
				return medWeight;
			}
			if( coeff.sigmaTReduced > 0 ) {
				medWeight = coeff.sigma_s / coeff.sigmaTReduced;
			}
			return medWeight;
		}
	}

	// Volume distance sampling with optional equiangular MIS.
	template<class Tag>
	inline MediumSampleOutcome PTSampleMediumDistance(
		const IMedium* pMedium, const Ray& ray, const Scalar maxDist,
		const bool surfaceBounded,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionPivotState* sharedPivots,
		ISampler& sampler, const Tag& tag,
		const Scalar equiangularMaxDist = RISE_INFINITY );

	template<>
	inline MediumSampleOutcome PTSampleMediumDistance<PelTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar maxDist,
		const bool surfaceBounded,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionPivotState* sharedPivots,
		ISampler& sampler, const PelTag&,
		const Scalar equiangularMaxDist )
	{ return SampleDistanceWithEquiangularMIS(
		pMedium, ray, maxDist, surfaceBounded, pLS, sharedPivots, sampler,
		equiangularMaxDist ); }

	template<>
	inline MediumSampleOutcome PTSampleMediumDistance<NMTag>(
		const IMedium* pMedium, const Ray& ray, const Scalar maxDist,
		const bool surfaceBounded,
		const Implementation::LightSampler* pLS,
		const VolumeEmissionPivotState* sharedPivots,
		ISampler& sampler, const NMTag& tag,
		const Scalar equiangularMaxDist )
	{ return SampleDistanceWithEquiangularMIS_NM(
		pMedium, ray, maxDist, surfaceBounded, tag.nm, pLS,
		sharedPivots, sampler, equiangularMaxDist ); }

	//! DL-247: one sampler stream per volume-walk scatter event per
	//! wavelength lane.  The function and its derivation live in
	//! PathTransportUtilities.h (moved there by DL-283 so the stream-map
	//! test, SobolDimensionBudgetTest Test G2, enumerates the real layout).
	using PathTransportUtilities::PTVolumeWalkStream;

	// In-scattered radiance (NEE) at a medium scatter point.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvaluateInScattering(
		const Point3& scatterPoint, const Vector3& wo, const IMedium* pMedium,
		const IPhaseFunction* pPhase,
		const IRayCaster& caster, const Implementation::LightSampler* pLS,
		ISampler& sampler, const RasterizerState& rast, const IObject* pMediumObject,
		const Tag& tag, const IORStack* pGradedIndexStack,
		const IORStack* pMediumStack );

	template<>
	inline RISEPel PTEvaluateInScattering<PelTag>(
		const Point3& scatterPoint, const Vector3& wo, const IMedium* pMedium,
		const IPhaseFunction* pPhase,
		const IRayCaster& caster, const Implementation::LightSampler* pLS,
		ISampler& sampler, const RasterizerState& rast, const IObject* pMediumObject,
		const PelTag&, const IORStack* pGradedIndexStack,
		const IORStack* pMediumStack )
	{ return MediumTransport::EvaluateInScattering( scatterPoint, wo, pMedium, pPhase,
		caster, pLS, sampler, rast, pMediumObject, 1, pGradedIndexStack, pMediumStack ); }

	template<>
	inline Scalar PTEvaluateInScattering<NMTag>(
		const Point3& scatterPoint, const Vector3& wo, const IMedium* pMedium,
		const IPhaseFunction* pPhase,
		const IRayCaster& caster, const Implementation::LightSampler* pLS,
		ISampler& sampler, const RasterizerState& rast, const IObject* pMediumObject,
		const NMTag& tag, const IORStack* pGradedIndexStack,
		const IORStack* pMediumStack )
	{ return MediumTransport::EvaluateInScatteringNM( scatterPoint, wo, pMedium, pPhase,
		tag.nm, caster, pLS, sampler, rast, pMediumObject, 1, pGradedIndexStack, pMediumStack ); }

	// Radiance-map lookup (per-object or global environment).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvalRadianceMap(
		const IRadianceMap* pMap, const Ray& ray, const RasterizerState& rast, const Tag& tag );

	template<>
	inline RISEPel PTEvalRadianceMap<PelTag>(
		const IRadianceMap* pMap, const Ray& ray, const RasterizerState& rast, const PelTag& )
	{ return pMap->GetRadiance( ray, rast ); }

	template<>
	inline Scalar PTEvalRadianceMap<NMTag>(
		const IRadianceMap* pMap, const Ray& ray, const RasterizerState& rast, const NMTag& tag )
	{ return pMap->GetRadianceNM( ray, rast, tag.nm ); }

	//! GUI render modes P2b `light solo`: THE ENVIRONMENT IS A LIGHT.
	//!
	//! Under SoloKind::Light / SoloKind::Luminary the env-NEE strategy is
	//! switched off in LightSampler::EvaluateDirectLighting{,NM}.  Every
	//! BSDF-side env-radiance add must therefore be switched off too.  If
	//! it is not, the environment leaks into a light-solo render at a
	//! FRACTIONAL MIS weight -- roughly bsdfPdf^2/(bsdfPdf^2 + envPdf^2),
	//! power-heuristic-weighted against a partner strategy that no longer
	//! runs.  That is neither "one light" nor an honest render of two, and
	//! it breaks the partition identity solo(A) + solo(B) == all that the
	//! light-solo tests certify as the correctness property.
	//!
	//! Under SoloKind::Environment the env IS the target and stays; the
	//! mirror-image consistency holds there because env-NEE weights with
	//! pES->Pdf() alone (never cachedEnvSelectProb), which is exactly the
	//! density the BSDF-side partner below uses.
	inline bool PTSoloSuppressEnvironment( const IRayCaster& caster )
	{
		const Implementation::LightSampler* pLS = caster.GetLightSampler();
		return pLS && pLS->IsSoloActive() && !pLS->IsSoloTargetEnvironment();
	}

	// ================================================================
	// Phase 2b part 2: additional IntegrateFromHit dispatch helpers.
	// Each forwards at compile time to the existing dual-signature API,
	// reproducing the EXACT per-variant call the original Pel / NM
	// IntegrateFromHit bodies made.  See docs/VCM_ENV_MIS_PARTITION_INVESTIGATION.md
	// "Pre-Phase-1 Piece 3 outcome (Phase 2b)".
	// ================================================================

	// Russian-roulette / importance survival magnitude.  Pel -> SIGNED
	// max channel (ColorMath::MaxValue, matching every original RR +
	// rs2.importance site); NM -> fabs.  DISTINCT from PTPositiveMagnitude
	// (NM raw, no fabs — for `<=0`/`>0` contribution gates) and from
	// PTAbsMaxMagnitude (Pel abs-max — runaway guard).  Do NOT conflate
	// the three: MaxValue is a SIGNED max, fabs is unsigned, and the
	// runaway guard takes the max of per-channel absolute values.
	inline Scalar PTSurvivalMagnitude( const RISEPel& v ) { return ColorMath::MaxValue( v ); }
	inline Scalar PTSurvivalMagnitude( const Scalar  v ) { return std::fabs( v ); }

	// Runaway-throughput guard magnitude.  Pel -> max of per-channel fabs
	// (matches the original r_max(fabs(t[0]),fabs(t[1]),fabs(t[2])), which
	// catches a path that has swung negative); NM -> fabs.
	inline Scalar PTAbsMaxMagnitude( const RISEPel& v ) {
		return r_max( r_max( std::fabs( v[0] ), std::fabs( v[1] ) ), std::fabs( v[2] ) );
	}
	inline Scalar PTAbsMaxMagnitude( const Scalar  v ) { return std::fabs( v ); }

	// Wavelength argument for the BSSRDF / random-walk-SSS samplers.
	// Pel passes 0 (the original RGB call's literal nm); NM passes tag.nm.
	inline Scalar PTTagNm( const PelTag& ) { return Scalar( 0 ); }
	inline Scalar PTTagNm( const NMTag& tag ) { return tag.nm; }

	// value_type -> RISEPel projection for guiding-contribution recording.
	// Pel -> identity; NM -> RISEPel(scalar) broadcast.  Matches the
	// AddPTIGuiding* / SetPTIGuiding* call sites (which take RISEPel).
	inline RISEPel PTGuidingPel( const RISEPel& v ) { return v; }
	inline RISEPel PTGuidingPel( const Scalar  v ) { return RISEPel( v ); }

	// Guiding luminance reduction for the env-background gate + Adam
	// pending/apply updates.  Pel -> GuidingTrainingLuminance (Rec.709
	// luma); NM -> fabs.  (The emission guiding gate instead uses
	// PTSurvivalMagnitude — Pel MaxValue — matching its original.)
	inline Scalar PTGuidingLuminance( const RISEPel& v ) { return GuidingTrainingLuminance( v ); }
	inline Scalar PTGuidingLuminance( const Scalar  v ) { return std::fabs( v ); }

	// Emitter radiance dispatch.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvalEmittedRadiance(
		IEmitter* pEmitter, const RayIntersectionGeometric& ri,
		const Vector3& out, const Vector3& N, const Tag& tag );
	template<> inline RISEPel PTEvalEmittedRadiance<PelTag>(
		IEmitter* pEmitter, const RayIntersectionGeometric& ri,
		const Vector3& out, const Vector3& N, const PelTag& )
	{ return pEmitter->emittedRadiance( ri, out, N ); }
	template<> inline Scalar PTEvalEmittedRadiance<NMTag>(
		IEmitter* pEmitter, const RayIntersectionGeometric& ri,
		const Vector3& out, const Vector3& N, const NMTag& tag )
	{ return pEmitter->emittedRadianceNM( ri, out, N, tag.nm ); }

	// Direct-lighting (NEE) dispatch.  Covers PART2 surface NEE and the
	// BSSRDF / RW-SSS entry-point NEE (which pass an entry-BSDF + entry-
	// material).  NM inserts nm after pMaterial, matching the original.
	// DL-74: the trailing `pGuidedBlend` and `pMisIorStack` default to null
	// on the primary template's declaration only (explicit specializations
	// may not re-declare a default; callers that write
	// `PTEvaluateDirectLighting<Tag>(...)` resolve the defaults from this
	// declaration regardless of which specialization's body ends up
	// running).  `pMisIorStack` is the IOR stack the MIS-partner aggregate
	// pdf is evaluated under -- it must be the SAME stack the BSDF-sampling
	// side's `PTEvalPdfAtSurface` uses at that vertex (DL-74 P2).  The two
	// BSSRDF/RW-SSS entry NEE sites pass neither: their continuation's
	// density is the BSSRDF cosine pdf, which is neither guided nor
	// stack-dependent, so both sides already agree.
	//
	// DL-292: the graded-index NEE segment factor (DL-09) is priced from
	// `pMisIorStack` by default -- the surface NEE's MIS stack IS the
	// walk's live stack.  `pGradedIndexStack` overrides it for a caller
	// whose MIS stack and graded-index stack differ: the BSSRDF / RW-SSS
	// entry NEE passes no MIS stack (see above) but its continuation DOES
	// carry the walk's `iorStack` and Advances from its top at the next
	// hit, so that arm's segment must be priced from the same stack or the
	// two arms price different integrands (DL-292 item 1: BDPT/PT 0.48 on
	// an SSS slab inside a graded box, 0.99 in a constant-index control).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTEvaluateDirectLighting(
		const Implementation::LightSampler* pLS, const RayIntersectionGeometric& ri,
		const IBSDF& brdf, const IMaterial* pMaterial, const IRayCaster& caster,
		ISampler& sampler, const IObject* pShadingObject, const IMedium* pMedium,
		bool isVolumeScatter, const IObject* pMediumObject, const Tag& tag,
		const IGuidedNEEPdfBlend* pGuidedBlend = 0,
		const IORStack* pMisIorStack = 0,
		Scalar neeTrainingScale = 1,
		const IORStack* pGradedIndexStack = 0,
		bool bSMSCoversDeltaLights = false,	// DL-344: true ONLY at PART 2 with a manifold solver
		const IORStack* pMediumStack = 0,	// fire: full outer-to-inner medium state for shadow transport (null = none)
		bool bBsdfSamplingPartnerExists = true,
		const void* pClosure = 0,
		unsigned int closureMarchMask = 0 );
	template<> inline RISEPel PTEvaluateDirectLighting<PelTag>(
		const Implementation::LightSampler* pLS, const RayIntersectionGeometric& ri,
		const IBSDF& brdf, const IMaterial* pMaterial, const IRayCaster& caster,
		ISampler& sampler, const IObject* pShadingObject, const IMedium* pMedium,
		bool isVolumeScatter, const IObject* pMediumObject, const PelTag&,
		const IGuidedNEEPdfBlend* pGuidedBlend, const IORStack* pMisIorStack,
		Scalar neeTrainingScale, const IORStack* pGradedIndexStack, bool bSMSCoversDeltaLights,
		const IORStack* pMediumStack, bool bBsdfSamplingPartnerExists,
		const void* pClosure, unsigned int closureMarchMask )
	{ return pLS->EvaluateDirectLighting( ri, brdf, pMaterial, caster, sampler, pShadingObject, pMedium, isVolumeScatter, pMediumObject, pGuidedBlend, pMisIorStack, neeTrainingScale,
		bBsdfSamplingPartnerExists,
		/*pGradedIndexStack (DL-09: this walk Advances; DL-292: explicit override wins)*/
		pGradedIndexStack ? pGradedIndexStack : pMisIorStack, bSMSCoversDeltaLights,
		pMediumStack,
		static_cast<const IContinuationClosurePel*>(pClosure), closureMarchMask ); }
	template<> inline Scalar PTEvaluateDirectLighting<NMTag>(
		const Implementation::LightSampler* pLS, const RayIntersectionGeometric& ri,
		const IBSDF& brdf, const IMaterial* pMaterial, const IRayCaster& caster,
		ISampler& sampler, const IObject* pShadingObject, const IMedium* pMedium,
		bool isVolumeScatter, const IObject* pMediumObject, const NMTag& tag,
		const IGuidedNEEPdfBlend* pGuidedBlend, const IORStack* pMisIorStack,
		Scalar neeTrainingScale, const IORStack* pGradedIndexStack, bool bSMSCoversDeltaLights,
		const IORStack* pMediumStack, bool bBsdfSamplingPartnerExists,
		const void* pClosure, unsigned int closureMarchMask )
	{ return pLS->EvaluateDirectLightingNM( ri, brdf, pMaterial, tag.nm, caster, sampler, pShadingObject, pMedium, isVolumeScatter, pMediumObject, pGuidedBlend, pMisIorStack, neeTrainingScale,
		bBsdfSamplingPartnerExists,
		/*pGradedIndexStack (DL-09: this walk Advances; DL-292: explicit override wins)*/
		pGradedIndexStack ? pGradedIndexStack : pMisIorStack, bSMSCoversDeltaLights,
		pMediumStack,
		static_cast<const IContinuationClosureNM*>(pClosure), closureMarchMask ); }

	// BSDF value at a surface (guiding RIS / one-sample MIS).
	template<class Tag>
	// DL-157 P1: `pIORStack` is the LIVE stack.  The guiding candidate
	// sites below already hand the SAME `iorStack` to `PTEvalPdfAtSurface`
	// one line away, so leaving the BSDF evaluation stackless was a drift
	// inside a single block; a stateful BSDF (`translucent_material`)
	// prices a hit by which side of the surface the walk is on.
	inline typename SpectralValueTraits<Tag>::value_type PTEvalBSDFAtSurface(
		const IBSDF* pBRDF, const Vector3& wi, const RayIntersectionGeometric& ri, const Tag& tag,
		const IORStack* pIORStack );
	template<> inline RISEPel PTEvalBSDFAtSurface<PelTag>(
		const IBSDF* pBRDF, const Vector3& wi, const RayIntersectionGeometric& ri, const PelTag&,
		const IORStack* pIORStack )
	{ return PathVertexEval::EvalBSDFAtSurface( pBRDF, wi, ri, pIORStack ); }
	template<> inline Scalar PTEvalBSDFAtSurface<NMTag>(
		const IBSDF* pBRDF, const Vector3& wi, const RayIntersectionGeometric& ri, const NMTag& tag,
		const IORStack* pIORStack )
	{ return PathVertexEval::EvalBSDFAtSurfaceNM( pBRDF, wi, ri, tag.nm, pIORStack ); }

	// Pdf at a surface (always Scalar).  Guiding RIS / one-sample MIS.
	template<class Tag>
	inline Scalar PTEvalPdfAtSurface(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, const Vector3& wi,
		const IORStack& iorStack, const Tag& tag );
	template<> inline Scalar PTEvalPdfAtSurface<PelTag>(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, const Vector3& wi,
		const IORStack& iorStack, const PelTag& )
	{ return PathVertexEval::EvalPdfAtSurface( pSPF, ri, wi, iorStack ); }
	template<> inline Scalar PTEvalPdfAtSurface<NMTag>(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, const Vector3& wi,
		const IORStack& iorStack, const NMTag& tag )
	{ return PathVertexEval::EvalPdfAtSurfaceNM( pSPF, ri, wi, tag.nm, iorStack ); }

	// SPF scatter dispatch.
	template<class Tag>
	inline void PTScatter(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& scattered, const IORStack& iorStack, const Tag& tag );
	template<> inline void PTScatter<PelTag>(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& scattered, const IORStack& iorStack, const PelTag& )
	{ pSPF->Scatter( ri, sampler, scattered, iorStack ); }
	template<> inline void PTScatter<NMTag>(
		const ISPF* pSPF, const RayIntersectionGeometric& ri, ISampler& sampler,
		ScatteredRayContainer& scattered, const IORStack& iorStack, const NMTag& tag )
	{ pSPF->ScatterNM( ri, sampler, tag.nm, scattered, iorStack ); }

	// Lobe selection: Pel uses RGB-max weights (bNM=false), NM uses
	// spectral weights (bNM=true), matching the original RandomlySelect
	// so the selection distribution matches the selectProb compensation.
	template<class Tag>
	inline ScatteredRay* PTRandomlySelect( const ScatteredRayContainer& scattered, Scalar xi, Scalar* selectedProbability );
	template<> inline ScatteredRay* PTRandomlySelect<PelTag>( const ScatteredRayContainer& scattered, Scalar xi, Scalar* selectedProbability )
	{ return scattered.RandomlySelect( xi, false, selectedProbability ); }
	template<> inline ScatteredRay* PTRandomlySelect<NMTag>( const ScatteredRayContainer& scattered, Scalar xi, Scalar* selectedProbability )
	{ return scattered.RandomlySelect( xi, true, selectedProbability ); }

	// Scatter-ray kray in the value type (throughput multiply).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTScatterKray( const ScatteredRay& pS );
	template<> inline RISEPel PTScatterKray<PelTag>( const ScatteredRay& pS ) { return pS.kray; }
	template<> inline Scalar  PTScatterKray<NMTag>( const ScatteredRay& pS ) { return pS.krayNM; }


	// BSSRDF entry weights (diffusion + random-walk).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTBssrdfWeight( const BSSRDFSampling::SampleResult& b );
	template<> inline RISEPel PTBssrdfWeight<PelTag>( const BSSRDFSampling::SampleResult& b ) { return b.weight; }
	template<> inline Scalar  PTBssrdfWeight<NMTag>( const BSSRDFSampling::SampleResult& b ) { return b.weightNM; }

	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type PTBssrdfWeightSpatial( const BSSRDFSampling::SampleResult& b );
	template<> inline RISEPel PTBssrdfWeightSpatial<PelTag>( const BSSRDFSampling::SampleResult& b ) { return b.weightSpatial; }
	template<> inline Scalar  PTBssrdfWeightSpatial<NMTag>( const BSSRDFSampling::SampleResult& b ) { return b.weightSpatialNM; }

	// DL-72 / DL-84 (round 4): the numerator `OptimalMISAccumulator` has to
	// be trained with at a BSSRDF EXIT.
	//
	// THE ACCUMULATOR'S CONTRACT, from its own derivation (Kondapaneni 2019;
	// OptimalMISAccumulator.h "CORRECT MOMENT ESTIMATION"): technique i's
	// moment is `M_i = E_{x~p_i}[(f(x)/p_i(x))^2]`, where `f` is THE
	// INTEGRAND -- the whole per-sample contribution of the vertex-local
	// estimator, not some directional factor inside it -- and `p_i` is the
	// density that sample was drawn from.  Every other training site obeys
	// that: the surface continuation stores `scatterThroughput *
	// effectiveBsdfPdf` (the entire vertex-local `BSDF*cos`), and NEE
	// accumulates its `contrib` -- geometry factor included -- over its own
	// pdf.
	//
	// WHAT THE BSSRDF EXIT'S INTEGRAND IS.  BSSRDFSampling.h's header gives
	//   weight        = Rd * Ft(exit) * Ft(entry) / (c * pdfSurface)
	//   weightSpatial = Rd * Ft(exit) / pdfSurface                (no entry Sw)
	//   Sw            = Ft(entry) / (c * PI)      (EvaluateSwWithFresnel)
	// so `weight = weightSpatial * Sw * PI`.  The exit direction is
	// cosine-sampled, `cosinePdf = cos/PI`, and the contribution this
	// continuation adds is `weightSpatial * Sw(w) * cos(w) * L(w)` divided
	// by `cosinePdf` -- which is why the code multiplies the escaped
	// radiance by `weight`.  So
	//
	//     f(w) = weightSpatial * Sw(w) * cos(w) = weight * cosinePdf
	//
	// exactly, with `Rd`, `pdfSurface` and PI all surviving in it, and
	//     f / p = (weight * cosinePdf) / cosinePdf = weight
	// -- the throughput this sample really carries.  No division is needed
	// to form it, so unlike round 3's version there is no Rd==0 channel to
	// guard and the Pel form stays PER-CHANNEL rather than collapsing to
	// MaxValue().
	//
	// WHAT ROUND 3 TRAINED INSTEAD, and why it was wrong: `Sw * cos` alone,
	// i.e. `f` with `weightSpatial` DROPPED.  `weightSpatial` is an
	// area-measure quantity (`Rd / pdfSurface`), not an O(1) directional
	// factor, so that scaled this site's moments by an arbitrary amount and
	// skewed the alpha of every tile an SSS surface touches.  (Variance
	// only -- alpha never biases a partition-of-unity weight.)  Its NEE
	// partner at the same vertex had the identical defect, from the other
	// side: `LightSampler` accumulates the `contrib` it computes, and
	// `weightSpatial` is applied by the CALLER afterwards, so the NEE arm
	// trained `f / weightSpatial` too.  That is what
	// `EvaluateDirectLighting{,NM}`'s `neeTrainingScale` closes; the two
	// halves of this pair are only comparable to each other, and to every
	// other pair sharing the tile, when BOTH carry it.
	inline RISEPel PTBssrdfTrainedBsdfTimesCos( const RISEPel& weight, Scalar cosinePdf )
	{
		return weight * cosinePdf;
	}
	inline Scalar PTBssrdfTrainedBsdfTimesCos( Scalar weight, Scalar cosinePdf )
	{
		return weight * cosinePdf;
	}

	// CastRay continuation (BSSRDF / RW-SSS sub-path), 8-arg form with
	// IOR stack; distance is always passed null as in both originals.
	template<class Tag>
	inline void PTCastRay(
		const IRayCaster& caster, const RuntimeContext& rc, const RasterizerState& rast,
		const Ray& ray, typename SpectralValueTraits<Tag>::value_type& out,
		const IRayCaster::RAY_STATE& rs, const IRadianceMap* pRadianceMap,
		const IORStack& iorStack, const Tag& tag );
	template<> inline void PTCastRay<PelTag>(
		const IRayCaster& caster, const RuntimeContext& rc, const RasterizerState& rast,
		const Ray& ray, RISEPel& out, const IRayCaster::RAY_STATE& rs,
		const IRadianceMap* pRadianceMap, const IORStack& iorStack, const PelTag& )
	{ caster.CastRay( rc, rast, ray, out, rs, 0, pRadianceMap, iorStack ); }
	template<> inline void PTCastRay<NMTag>(
		const IRayCaster& caster, const RuntimeContext& rc, const RasterizerState& rast,
		const Ray& ray, Scalar& out, const IRayCaster::RAY_STATE& rs,
		const IRadianceMap* pRadianceMap, const IORStack& iorStack, const NMTag& tag )
	{ caster.CastRayNM( rc, rast, ray, out, rs, tag.nm, 0, pRadianceMap, iorStack ); }

	// SMS evaluation result + dispatch (NM uses per-wavelength IOR for
	// dispersion).  Unifies SMSContribution / SMSContributionNM.
	template<class Tag>
	struct PTSMSResult
	{
		typename SpectralValueTraits<Tag>::value_type contribution;
		Scalar misWeight;
		bool   valid;
        bool referenceA;
	};
	template<class Tag>
	inline PTSMSResult<Tag> PTEvaluateSMS(
		ManifoldSolver* pSolver, const Point3& pos, const Vector3& geomNormal,
		const Vector3& shadingNormal, const OrthonormalBasis3D& onb,
		const IMaterial* pMaterial, const Vector3& woOutgoing, const IScene& scene,
		const IRayCaster& caster, ISampler& sampler, const IORStack& iorStack, const RayIntersectionGeometric& anchorContext, bool forceLegacy, const Tag& tag );
	template<> inline PTSMSResult<PelTag> PTEvaluateSMS<PelTag>(
		ManifoldSolver* pSolver, const Point3& pos, const Vector3& geomNormal,
		const Vector3& shadingNormal, const OrthonormalBasis3D& onb,
		const IMaterial* pMaterial, const Vector3& woOutgoing, const IScene& scene,
		const IRayCaster& caster, ISampler& sampler, const IORStack& iorStack, const RayIntersectionGeometric& anchorContext, bool forceLegacy, const PelTag& )
	{
		ManifoldSolver::SMSContribution sms = pSolver->EvaluateAtShadingPoint(
			pos, geomNormal, shadingNormal, onb, pMaterial, woOutgoing, scene, caster, sampler, &iorStack, &anchorContext, forceLegacy );
		return PTSMSResult<PelTag>{ sms.contribution, sms.misWeight, sms.valid, sms.referenceA };
	}
	template<> inline PTSMSResult<NMTag> PTEvaluateSMS<NMTag>(
		ManifoldSolver* pSolver, const Point3& pos, const Vector3& geomNormal,
		const Vector3& shadingNormal, const OrthonormalBasis3D& onb,
		const IMaterial* pMaterial, const Vector3& woOutgoing, const IScene& scene,
		const IRayCaster& caster, ISampler& sampler, const IORStack& iorStack, const RayIntersectionGeometric& anchorContext, bool forceLegacy, const NMTag& tag )
	{
		ManifoldSolver::SMSContributionNM sms = pSolver->EvaluateAtShadingPointNM(
			pos, geomNormal, shadingNormal, onb, pMaterial, woOutgoing, scene, caster, sampler, tag.nm, &iorStack, &anchorContext, forceLegacy );
		return PTSMSResult<NMTag>{ sms.contribution, sms.misWeight, sms.valid, sms.referenceA };
	}

	// PART3 bsdfTimesCos VALUE (carried in the iterative state).  Pel:
	// scatterThroughput * pdf (RISEPel); NM: fabs(scatterThroughputNM) *
	// pdf (Scalar) — the NM path stores the unsigned magnitude × pdf, a
	// genuine pre-existing Pel/NM asymmetry preserved here verbatim.
	inline RISEPel PTBsdfTimesCos( const RISEPel& scatterThroughput, Scalar pdf ) { return scatterThroughput * pdf; }
	inline Scalar  PTBsdfTimesCos( const Scalar  scatterThroughput, Scalar pdf ) { return std::fabs( scatterThroughput ) * pdf; }

	// RAY_STATE.bsdfTimesCos field is always RISEPel.  Pel: identity;
	// NM: RISEPel(scalar) broadcast (matches rs.bsdfTimesCos = RISEPel(nm)).
	inline RISEPel PTRayStateBsdfTimesCos( const RISEPel& v ) { return v; }
	inline RISEPel PTRayStateBsdfTimesCos( const Scalar  v ) { return RISEPel( v ); }

	// Guiding scatter-throughput `value * cos / pdf`.  The Pel original
	// grouped it as `value * (cos/pdf)`; the NM original as `value*cos/pdf`
	// = `(value*cos)/pdf`.  Those associativities differ at the ULP level,
	// so each is reproduced exactly rather than unified.
	inline RISEPel PTMulDiv( const RISEPel& a, const Scalar b, const Scalar c ) { return a * ( b / c ); }
	inline Scalar  PTMulDiv( const Scalar  a, const Scalar b, const Scalar c ) { return a * b / c; }

#ifdef RISE_ENABLE_OPENPGL
	//! DL-74 (docs/DEBT_LEDGER.md): the ONE nominal
	//! MIS-partner density for a shading point under active path guiding.
	//!
	//! THE TWO ROLES OF A GUIDED PDF.  A guided continuation's throughput
	//! must be divided by the density the direction was ACTUALLY drawn
	//! from -- `combinedPdf` or the RIS-resampled density (since DL-67 the
	//! continuation's own technique choice is vertex-level too, and its
	//! weights are built from this very partition; see PART 3).  Getting that wrong
	//! biases the estimator, so none of it is touched.  The MIS WEIGHT is a
	//! different job: `sum_s w_s(w) == 1` is the only property the estimator
	//! needs (see the unbiasedness note in
	//! docs/DEBT_LEDGER.md), so the weights may be built
	//! from ANY common density, and the useful choice is one that both the
	//! BSDF-sampling side and every NEE arm can evaluate for the same
	//! direction without knowing which lobe was, or will be, selected:
	//!
	//!     p_mis(w) = alpha_nom * guide(w) + (1 - alpha_nom) * p_aggregate(w)
	//!
	//! Fixed conventions, and why each is the one that can be shared:
	//!  - `alpha_nom` is the base `rc.guidingAlpha`, scaled by the learned
	//!    per-cell sigmoid when `rc.guidingLearnedAlpha` is on (the
	//!    default) exactly as PART 3 scales it, and NOT halved for a glossy
	//!    lobe -- NEE runs before any lobe is chosen, so a per-lobe alpha is
	//!    unavailable to it by construction.
	//!  - the cosine product is applied UNCONDITIONALLY (PART 3 applied it
	//!    only for `eRayDiffuse`).  `guide(w)` has to be one function of
	//!    direction, and guide-times-cosine is the physically motivated
	//!    factorisation for surface reflection in both lobe regimes; the
	//!    guided estimator stays unbiased because its throughput divides by
	//!    the same post-product density it sampled from.
	//!  - `p_aggregate` is the material's all-lobes `Pdf()`, which is what
	//!    every NEE arm already computes and is independent of the
	//!    stochastic lobe choice.
	//!  - the mode (one-sample MIS vs RIS) does not enter at all, which is
	//!    why RIS's own residual (DL-83) closes with this row.
	//!
	//! Deliberately plain (no IReference/AddRef/Release): constructed fresh
	//! on the stack per shading point, never shared across threads or
	//! calls, unlike the heap-allocated, integrator-lifetime
	//! clay override material (CreateClayOverrideMaterial).  Default-constructed (unconfigured) it is a
	//! pure pass-through, which is what every non-guided vertex uses.
	class PTGuidingMisPdf : public IGuidedNEEPdfBlend
	{
	public:
		PTGuidingMisPdf() : pField( 0 ), pDist( 0 ), alphaNominal( 0 ), bActive( false ) {}

		void Configure(
			Implementation::PathGuidingField* pF,
			Implementation::GuidingDistributionHandle* pD,
			Scalar aNominal )
		{
			pField = pF;
			pDist = pD;
			alphaNominal = aNominal;
			bActive = ( pF != 0 && pD != 0 );
		}

		bool IsActive() const { return bActive; }

		//! DL-67: the lobe-independent nominal mixing weight.  PART 3's
		//! one-sample continuation partitions its two techniques with
		//! the SAME `alpha_nom*guide + (1-alpha_nom)*p_aggregate` split
		//! this class hands NEE -- see `GuidingPartitionGuideWeight`.
		Scalar NominalAlpha() const { return alphaNominal; }

		//! The nominal MIS-partner density at `wo`.
		//!
		//! `aggregatePdf <= 0` is NOT a special case while guiding is
		//! active (DL-74 P2-2, round-4 review).  The mixture the
		//! BSDF-sampling technique actually draws from is
		//! `alpha_nom*guide + (1-alpha_nom)*p_aggregate`, and its first
		//! term does not vanish just because the material's own pdf
		//! does: the guide can and does propose a direction outside the
		//! material's sampling support (the tilted-lobe wedge of
		//! `PTGuidingMISPartitionTest` row (h) is exactly that region).
		//! Returning 0 there told BOTH sides "the BSDF technique never
		//! generates this direction", so both took weight 1 and the
		//! wedge's energy was counted twice.  The mixture density is
		//! returned instead, which is one function of direction on both
		//! sides and partitions exactly.
		//!
		//! With guiding INACTIVE the aggregate pdf is passed straight
		//! through, so `aggregatePdf == 0` still means "no MIS partner
		//! exists" -- which is then the true statement, because the only
		//! sampler is the material itself.
		Scalar Eval( const Vector3& wo, Scalar aggregatePdf ) const
		{
			if( !bActive ) {
				return aggregatePdf;
			}
			const Scalar agg = aggregatePdf > 0 ? aggregatePdf : Scalar( 0 );
			const Scalar guidePdf = pField->Pdf( *pDist, wo );
			return PathTransportUtilities::GuidingCombinedPdf(
				alphaNominal, guidePdf, agg );
		}

		Scalar Blend( const Vector3& wo, Scalar rawPdf ) const override
		{
			return Eval( wo, rawPdf );
		}

	private:
		Implementation::PathGuidingField* pField;
		Implementation::GuidingDistributionHandle* pDist;
		Scalar alphaNominal;
		bool bActive;
	};
#endif
}

//////////////////////////////////////////////////////////////////////
// Construction / destruction
//////////////////////////////////////////////////////////////////////

// P1-a leak-fix test hook (review-p2c): see ConstructionCount()/
// DestructionCount()'s doc in the header.
std::atomic<long long> PathTracingIntegrator::sConstructionCount( 0 );
std::atomic<long long> PathTracingIntegrator::sDestructionCount( 0 );

const IMaterial* PathTracingIntegrator::CreateClayOverrideMaterial()
{
	IPainter* painter = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );
	GlobalLog()->PrintNew( painter, __FILE__, __LINE__, "clay_lights neutral painter" );
	const IMaterial* material = new LambertianMaterial( *painter );
	GlobalLog()->PrintNew( material, __FILE__, __LINE__, "clay_lights material" );
	// LambertianMaterial's BRDF and SPF each retain the painter.
	painter->release();
	return material;
}

PathTracingIntegrator::PathTracingIntegrator(
	const ManifoldSolverConfig& smsConfig,
	const StabilityConfig& stabilityCfg
	) :
  pSolver( 0 ),
  bSMSEnabled( smsConfig.enabled ),
  stabilityConfig( stabilityCfg ),
  mMaxPathDepth( kDefaultPathTracingMaxDepth ),
  mIndirectOnly( false ),
  mClayOverride( false ),
  mFirePelDiagnosticEmitted( false ),
  mUnsupportedContinuationDiagnosticEmitted( false ),
  mUnsupportedFallbackSegmentObserved( false ),
  mUnsupportedFallbackSegmentCompeted( false ),
  mUnsupportedFallbackEndpointAttempted( false ),
  mCompetingMediumVertexCount( 0 ),
  mCompetingMediumEndpointAttemptCount( 0 ),
  mNonCompetingMediumFallbackVertexCount( 0 ),
  mCompetingMediumGuideAlphaNonzero( false ),
  mCompetingMediumGuideSampleCount( 0 ),
  mCompetingMediumReachPdfMismatch( false ),
  mCompetingMediumZeroSurvivalObserved( false ),
  mCompetingMediumIntermediateSurvivalObserved( false ),
  mCompetingMediumUnitSurvivalObserved( false ),
  mNonCompetingSurfaceGuideInitializationCount( 0 ),
  mNonCompetingSurfaceRISCount( 0 ),
  mSurfaceVolumeEndpointAttemptCount( 0 ),
  mSSSOrdinaryDirectContributionObserved( false ),
  mNonCompetingSurfaceGuidedCandidateInstalledCount( 0 ),
  mNonCompetingSurfaceRISCandidateInstalledCount( 0 ),
  pClayBRDF( 0 ),
  pClaySPF( 0 ),
  pClayMaterial( 0 )
{
	// PTVolumeWalkStream keeps 1024 streams per lane (index mod 1024), and a
	// walk of N scatters touches indices 0..N (the surface hand-off after
	// the N-th scatter takes index N).  N = 1024 would wrap that hand-off
	// onto scatter 1's stream, so the ceiling is 1023 -- refused loudly.
	if( stabilityConfig.maxVolumeBounce > PathTransportUtilities::kPTMaxVolumeBounce ) {
		GlobalLog()->PrintEx( eLog_Error,
			"PathTracingIntegrator:: max_volume_bounce %u exceeds the supported %u "
			"(per-scatter sampler streams); clamped to %u",
			stabilityConfig.maxVolumeBounce, PathTransportUtilities::kPTMaxVolumeBounce,
			PathTransportUtilities::kPTMaxVolumeBounce );
		stabilityConfig.maxVolumeBounce = PathTransportUtilities::kPTMaxVolumeBounce;
	}
	if( smsConfig.enabled )
	{
		pSolver = new ManifoldSolver( smsConfig );
	}

	// GUI render modes P2b `clay_lights`: built unconditionally (cheap --
	// one painter plus one Lambertian material) rather than lazily on first
	// SetClayOverride(true), so there is no first-use race to reason about.
	// A mid-grey (0.5,0.5,0.5) albedo reflectance -- neutral clay, not
	// pure white (would over-brighten bounce energy) or pure black (would
	// kill it).  The factory releases its initial painter reference after
	// LambertianMaterial's BRDF and SPF have each retained it; destroying
	// the material releases those final two references.
	// The single factory owns the coherent BRDF/SPF/closure parameter set.
	// pClayBRDF and pClaySPF are borrowed aliases held by pClayMaterial.
	pClayMaterial = CreateClayOverrideMaterial();
	pClayBRDF = pClayMaterial->GetBSDF();
	pClaySPF = pClayMaterial->GetSPF();

	sConstructionCount.fetch_add( 1, std::memory_order_relaxed );
}

PathTracingIntegrator::~PathTracingIntegrator()
{
	safe_release( pSolver );
	safe_release( pClayMaterial );

	sDestructionCount.fetch_add( 1, std::memory_order_relaxed );
}

//////////////////////////////////////////////////////////////////////
// IntegrateFromHit — Core path tracing loop starting from a
// pre-computed surface hit.
//
// Both IntegrateRay (pure PT rasterizer) and the ShaderOp wrapper
// delegate here.  The caller provides the first intersection;
// subsequent bounces are handled iteratively within the loop.
//
// At each surface hit:
//   1. Emission (MIS weighted against NEE)
//   2. BSSRDF (disk-projection and random-walk)
//   3. NEE via LightSampler
//   4. SMS for caustics
//   5. BSDF continuation (iterative, not recursive)
//
// Medium transport and intersection are performed at the end of
// each iteration for the *next* bounce (the first hit is pre-computed).
//////////////////////////////////////////////////////////////////////

template<class Tag>
typename SpectralValueTraits<Tag>::value_type
PathTracingIntegrator::IntegrateFromHitTemplated(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf,
	const typename SpectralValueTraits<Tag>::value_type& bsdfTimesCos_,
	bool considerEmission,
	Scalar importance,
	IRayCaster::RAY_STATE::RayType rayType,
	unsigned int diffuseBounces,
	unsigned int glossyBounces,
	unsigned int transmissionBounces,
	unsigned int translucentBounces,
	unsigned int volumeBounces,
	Scalar glossyFilterWidth,
	bool smsPassedThroughSpecular_initial,
	bool smsHadNonSpecularShading_initial,
	PixelAOV* pAOV,
	typename SpectralValueTraits<Tag>::value_type* pDirectResult,
	const Tag& tag,
	Scalar bsdfMisPdf_,
	Scalar castRRCompensation_,
	bool smsChainUncovered_initial,
	const SMSChainRecord* pSMSChain_initial,
    bool smsIgnoreExtended_,
	const IObject* pNEESelfObject_,
	bool enteredFromVolumeScatter_initial,
	bool lastScatterWasCameraDirect_initial
	) const
{
	using Traits = SpectralValueTraits<Tag>;
	using Value = typename Traits::value_type;

	Value result = Traits::zero();
	Value throughput = PTValueOne<Tag>();
	Value bsdfTimesCos = bsdfTimesCos_;
	// DL-74: the incoming vertex's MIS-partner density, supplied by the
	// caller (`RAY_STATE::MisPartnerPdf()` at the shader-op boundary) and
	// defaulting to `bsdfPdf` when the caller has nothing else to say.
	//
	// It is NOT safe to assume every caller enters from a non-guided
	// context -- an earlier round of this row did, and that assumption was
	// false for exactly one producer: `RayCaster`'s volume phase-scatter
	// continuation sets `bsdfPdf = effectivePdf` (the guided mixture) and
	// `bsdfMisPdf = phasePdf` (the raw density volume NEE weights against).
	// When that continuation hits an emissive surface it re-enters here
	// through `PathTracingShaderOp`, and collapsing the two back together
	// made the emitter-hit weight use the guided pdf against an NEE arm
	// that had used the raw one -- measured +44 % on the row-(g) fixture.
	Scalar bsdfMisPdf = bsdfMisPdf_ < 0 ? bsdfPdf : bsdfMisPdf_;
	// The object the last scattering vertex stood on, when that vertex is
	// one of this loop's own surface vertices.  Light sampling never selects
	// the luminary it is shading (LightSampler's self-exclusion), so a
	// scattered ray that comes back to the SAME object -- a non-convex
	// emitter lighting itself -- is the only estimator of that light and
	// keeps full weight.  Null for a volume vertex (its NEE excludes
	// nothing).  At entry it is the caller's (`pNEESelfObject_`): a
	// continuation handed through RayCaster::CastRay names the object
	// its own light sampling excluded in RAY_STATE.
	const IObject* pNEESelfObject = pNEESelfObject_;

	RayIntersection ri( firstHit );
	Ray currentRay = ri.geometric.ray;
	IORStack iorStack = initialIorStack;
	// Normal callers provide a real first surface hit.  A camera-ray volume
	// scatter instead supplies its continuation ray in a deliberately un-hit
	// record so this same loop performs intersection AND medium transport on
	// that immediately-following segment.
	bool needsIntersection = !ri.geometric.bHit;
	bool rejectZeroDistanceBoundary = false;
	// DL-408: a pending CONTACT LAUNCH -- set by PART 3 when the
	// continuation from a contact hit goes back to its arrival side
	// (BSSRDFSampling::ContactReturnTarget), consumed by the next
	// intersection.
	const IObject* pLoopContactTarget = 0;
	const IObject* pLoopContactSource = 0;
	Point3 loopContactPoint;

	// Firefly tracing: assigns a monotonically increasing per-pixel sample
	// ID so the output log can be grouped by sample.  Only enabled when
	// env RISE_FFTRACE_X/Y match rast.x/y AND we're at startDepth==0
	// (top-level camera path).  FF_TRACE_ACTIVE is tag-neutral and only
	// true under the RISE_FFTRACE_* debug env (never during tests /
	// production), so the machinery is render-neutral for both tags; the
	// FF_TRACE *bodies* (which index throughput[0..2]) compile only for
	// PelTag, preserving the original NM path's complete absence of FF.
	const bool ff = FF_TRACE_ACTIVE( rast.x, rast.y ) && startDepth == 0;
	static thread_local unsigned long ffSampleId = 0;
	const unsigned long ffSample = ff ? (++ffSampleId) : 0;
	::RISE::FireflyTrace::PathScope ffPathScope( ff );
	if constexpr ( Traits::is_pel ) {
		if( ff ) {
			FF_TRACE( "=== SAMPLE %lu px(%u,%u) startDepth=%u firstHit.bHit=%d ===",
				ffSample, rast.x, rast.y, startDepth, (int)ri.geometric.bHit );
		}
	}

	const unsigned int rrMinDepth = stabilityConfig.rrMinDepth;
	const Scalar rrThreshold = stabilityConfig.rrThreshold;
	// SMS enablement — declared for both tags so the PART1 emission-
	// suppression test reads identically to the NM original (the Pel
	// original spelled the same predicate as `pSolver != 0` inline).
	const bool bSMSEnabled = ( pSolver != 0 );

	// When SMS is active, track whether the BSDF-sampled path went
	// through a specular surface.  If it did AND there was a prior
	// non-specular shading point where SMS was evaluated, the emission
	// contribution from hitting a light is suppressed because SMS
	// already accounts for those paths.  Without the non-specular
	// check, paths like camera->glass->light would be incorrectly
	// suppressed even though no SMS evaluation covered them.
	// Initialize from caller so a recursive CastRay carries the
	// suppression state from the parent call -- but only where the
	// parent vertex was a real SMS anchor (DL-295: a non-delta vertex
	// at which SMS was EVALUATED).  BSSRDF exits, SPF-only vertices and
	// medium hand-offs pass smsHadNonSpecularShading = false.
	bool bPassedThroughSpecular = smsPassedThroughSpecular_initial;
	bool bHadNonSpecularShading = smsHadNonSpecularShading_initial;
	// DL-295: true while the specular chain since the last non-delta
	// vertex contains a delta vertex SMS cannot represent (see
	// PTNextSMSChainUncovered) -- then no SMS estimate exists for this
	// chain and neither SMS suppression may fire.  Kept SEPARATE from
	// `bPassedThroughSpecular` on purpose: that latch also drives the GUI
	// `indirect` mode's depth==1 MIS-partner test, for which a weave gap
	// IS a delta event (NEE at the gap vertex cannot sample through it).
	// Initialised from the caller: every entry but the HWSS body's
	// per-wavelength hand-offs starts a chain (false); a hand-off that
	// arrives mid-chain after a weave gap forwards true, or the first SMS
	// caster past the hand-off would re-suppress the path (DL-295 review
	// P1-1: a gap then a smooth-SSS reflection read 0 under HWSS).
	bool bSMSChainUncovered = smsChainUncovered_initial;

	// DL-372 / DL-336 split suppression (docs/SMS_ENERGY_LOSS_INVESTIGATION.md
	// section 7).  Where SMS's estimator is a deterministic function of
	// (anchor, emitter point), PART 1 suppresses an anchored caster chain's
	// emitter hit only if SMS's own seed + solve from the anchor reaches
	// it, and keeps it at full weight otherwise; `smsChain` carries the
	// anchor (the inputs PART 2 gave SMS) and the delta chain since it.
	// DL-339 also records stochastic legacy chains for a conservative
	// first-reflection impossibility proof; unknown classes keep the rule. An
	// anchor inherited from a caller without a record (a medium hand-off)
	// leaves `anchorValid` false: today's rule again.
	const bool bSMSSplit = bSMSEnabled &&
		pSolver->NeedsLegacyChainRecord( caster, !Traits::is_pel );
	// Extended SMS (Phase 3): every anchor this loop evaluates is an
	// extended anchor (eligibility already gates `smsCurrentAnchor`), so
	// its area-emitter hits are partitioned by the canonical ownership
	// predicate, which needs the recorded chain in EVERY seeding mode.
	// Forced-legacy loops (HWSS hand-offs, SSS caches) keep today's rules.
	const bool bSMSExtendedLoop = bSMSEnabled && !rc.smsForceLegacy &&
		!smsIgnoreExtended_ && pSolver->ExtendedModeActive( scene );
	std::optional<SMSChainRecord> smsChain;
	if( bSMSSplit || bSMSExtendedLoop ) {
		if( pSMSChain_initial ) {
			smsChain.emplace( *pSMSChain_initial );
		} else {
			smsChain.emplace();
		}
	}
	// This vertex's SMS inputs (PART 2), committed as the anchor when PART 3
	// scatters non-delta.
	bool smsPendingValid = false;
    bool smsCurrentAnchor = false;
	Point3 smsPendingPos;
	Vector3 smsPendingGN, smsPendingSN;
	std::optional<IORStack> smsPendingStack;
	// PART 3's SMS guard turns `considerEmission` off after a delta lobe at
	// an anchor; this remembers that it was the guard (not another rule),
	// so PART 1 can still keep a hit SMS does not reach.
	bool smsGuardedEmission = false;

	// DL-467: the previous vertex's BSDF-sampled continuation was past a
	// per-type bounce cap (`max_diffuse_bounce` & co.) and is traced for
	// its MIS-weighted EMISSION only -- see PART 3.
	bool capEmissionOnly = false;

	const LightSampler* pLS = caster.GetLightSampler();
	VolumeEmissionSegmentState activeVolumeSegmentState =
		CurrentVolumeEmissionSegmentState();
	// The iterative path keeps the sampled U/Y record alive until the outgoing
	// segment has been marched.  VolumeEmissionSegmentState intentionally holds
	// only a read-only pivot pointer, so stack storage inside one loop iteration
	// would dangle on `continue`.
	VolumeEmissionVertexSample activeVolumeVertexSample;

#ifdef RISE_ENABLE_OPENPGL
	const bool useGuidingPathSegments = rc.pGuidingField &&
		rc.pGuidingField->IsCollectingTrainingSamples();
	PTIGuidingPathRecorder* guidingRecorder = useGuidingPathSegments ?
		&GetPTIGuidingPathRecorder() : 0;
	// A root is the camera-visible surface hit only.  Since Phase 2 the
	// volume hand-offs (camera-scatter continuation, camera/HWSS walk
	// surface hand-offs) also enter at startDepth 0, but they continue a
	// path that already has volume vertices behind it (volumeBounces > 0):
	// treating them as roots would Begin() the recorder mid-path and apply
	// the pending guide updates to a partial result.
	const bool guidingRootRay = guidingRecorder != 0 && startDepth == 0 &&
		volumeBounces == 0 && !enteredFromVolumeScatter_initial;
	if( guidingRootRay ) {
		guidingRecorder->Begin();
	}
	PTIGuidingPathScope guidingPathScope( guidingRecorder, rc.pGuidingField, guidingRootRay );
#endif

	// GUI render modes P2a fix: was a hardcoded literal 128; now the
	// configurable cap (see SetMaxPathDepth's doc for the exact depth
	// accounting).  Default 128 preserves byte-identical behavior for every
	// caller that never calls the setter.
	const unsigned int maxDepth = EffectivePathTracingMaxDepth( rc, mMaxPathDepth );

	unsigned int depthIncrement = 1;
	bool continueSameTransportSegment = false;
	bool preserveSegmentOrigin = false;
	Point3 segmentStartOrigin = currentRay.origin;
	bool enteredFromVolumeScatter = enteredFromVolumeScatter_initial;
	bool lastScatterWasCameraDirect = lastScatterWasCameraDirect_initial;
	bool isCameraRaySegment = firstHit.geometric.bIsCameraRay;
	for( unsigned int depth = startDepth; ; depth += depthIncrement )
	{
		depthIncrement = 1;
		// A continuation segment is transport, not a new continuation
		// decision: even when the preceding vertex consumed the final path-depth
		// slot, §7.1 requires its additive source and any finite thermal collision
		// to be scored before the path-depth gate.  Permit exactly that one
		// intersection/medium pass; a pre-computed surface hit never receives an
		// extra vertex.
		const bool pathDepthAllowsContinuation = depth < maxDepth;
		const bool scoreCappedSourceSegment =
			needsIntersection && !pathDepthAllowsContinuation;
		if( !pathDepthAllowsContinuation && !scoreCappedSourceSegment ) {
			break;
		}
		smsPendingValid = false;	// DL-372: PART 2 of THIS vertex records it
        smsCurrentAnchor = false;

		// Runaway-throughput guard.  PT can compound per-bounce BSDF
		// kray amplification (Ward / multi-lobe-select divides by
		// selection probability < 1) into exponential throughput
		// growth in scenes with deep-bounce recursion through glossy
		// metallic chains.  Without a cap, ~70 such bounces overflow
		// the float32 EXR archival format to +/-inf, producing pixels
		// that "never converge" no matter how many samples you throw
		// at them.  Use the absolute per-channel magnitude so a path
		// that has swung negative (rare but possible if a BSDF returns
		// a negative kray due to e.g. Kulla-Conty `1 - Eavg` precision
		// at high alpha) still terminates.  RR cannot reach in here --
		// its survival prob is gated on signed MaxValue(throughput) >=
		// rrThreshold (default 0.05), so paths that diverge negative
		// have rrProb collapse and never terminate.  Cap at 1e6: well
		// above any physically plausible throughput on a non-pathological
		// path (typical caustics peak around 1e1-1e3) but well below
		// the float32 EXR overflow ceiling (~3.4e38).
		{
			const Scalar absMax = PTAbsMaxMagnitude( throughput );
			if( !RISE::IsFiniteDouble( absMax ) || absMax > Scalar(1e6) ) {
				break;
			}
		}

		if( !preserveSegmentOrigin ) {
			segmentStartOrigin = currentRay.origin;
		}
		preserveSegmentOrigin = false;
		if( !continueSameTransportSegment ) {
			if( enteredFromVolumeScatter ) {
				sampler.StartStream( PTVolumeWalkStream( 0, volumeBounces ) );
			} else {
				sampler.StartStream( 16 + depth );
			}
		}
		continueSameTransportSegment = false;

		// DL-124: the escape/hit-through-medium survival weight crossed
		// on THIS iteration's segment (Tr / pSurvival; set below when
		// either the `!scattered && bHit` or `!scattered && !bHit`
		// medium branch fires; stays 1 -- a no-op -- when this segment
		// crosses no medium, or `needsIntersection` is false, i.e. the
		// caller-provided initial hit).  Declared here, OUTSIDE
		// `if( needsIntersection )`, so it both resets every iteration
		// AND stays in scope for PART 1's emission-hit MIS training
		// below, which runs unconditionally every iteration regardless
		// of whether this one re-intersected.  `throughput` already
		// carries the SAME factor via the ordinary multiply in those
		// branches, so `result`'s actual value is unaffected; this copy
		// exists ONLY so the optimal-MIS training (which reads
		// `bsdfTimesCos`, a value separate from `throughput`) can fold
		// in the SAME medium attenuation its NEE partner already
		// carries via `EvalShadowTransmittance` -- see
		// docs/DEBT_LEDGER.md's DL-124 entry.
		Value escapeTr = PTValueOne<Tag>();

		// ============================================================
		// Intersection + medium transport (skipped for first iteration
		// — the caller provides the pre-computed hit)
		// ============================================================
		if( needsIntersection )
		{
			// DL-408: a contact launch is cast against its target alone
			// (from behind the shared face); one that does not meet it at
			// the launch point falls back to the ordinary scene cast.
			bool bContactHit = false;
			if( pLoopContactTarget ) {
				ri = RayIntersection( BSSRDFSampling::ContactRay( loopContactPoint, currentRay.Dir() ), rast );
				ri.geometric.pCamera = scene.GetCamera();
				ri.geometric.glossyFilterWidth = glossyFilterWidth;
				bContactHit = BSSRDFSampling::IntersectContactRay(
					*scene.GetObjects(), pLoopContactTarget, pLoopContactSource, ri, &sampler );
				pLoopContactTarget = 0;
				pLoopContactSource = 0;
			}
			if( bContactHit ) {
				currentRay = ri.geometric.ray;
			} else {
				ri = RayIntersection( currentRay, rast );
				ri.geometric.glossyFilterWidth = glossyFilterWidth;
				ri.geometric.bIsCameraRay = ( isCameraRaySegment && volumeBounces == 0 );
				// Fire null boundaries: the segment that continues across an
				// exact null boundary must not re-accept that boundary at
				// zero distance.
				ri.geometric.pCamera = scene.GetCamera();
				if( rejectZeroDistanceBoundary ) {
					ri.geometric.minimumSurfaceRange = 0.0;
				}
				scene.GetObjects()->IntersectRaySampled(
					ri, sampler, true, true, rejectZeroDistanceBoundary );
			}
			rejectZeroDistanceBoundary = false;

			bool bHit = ri.geometric.bHit;
			Scalar segmentLogNoEventProbability = 0.0;

			// Medium transport
			const IObject* pMediumObject = 0;
			const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
				iorStack, &scene, pMediumObject );

			// Fire media with active volume emission keep their own collision
			// estimator at the volume cap; non-emissive fire media (e.g. cold
			// steam with thermal_cutoff_kelvin) take the deterministic DL-247
			// transmittance segment just like non-fire media.
			if( pCurrentMedium && volumeBounces >= stabilityConfig.maxVolumeBounce &&
				!pCurrentMedium->HasActiveVolumeEmission( !Traits::is_pel ) )
			{
				// DL-247 RULING -- `max_volume_bounce` N is the order at
				// which EVERY integrator truncates the medium's Neumann
				// series: a path contributes only if it has at most N
				// medium-scatter vertices, and every medium segment on it
				// carries its true transmittance.  Past the cap no
				// further scatter is permitted, so the segment is not
				// SAMPLED (a sampled "scatter" would have nowhere to go);
				// it carries its deterministic Beer-Lambert
				// transmittance.  This loop used to sample anyway and let
				// a scattered-at-cap event fall through all three
				// branches below with NO attenuation -- the medium turned
				// to vacuum past the cap, which neither BDPT/VCM (which
				// drop paths with more than N scatter vertices) nor this
				// file's own camera walks (deterministic Tr at the cap)
				// did.  tests/MediumInsideOutsideInvariantTest.cpp's
				// max_volume_bounce 2 rows are the parity proof.  A medium
				// with ACTIVE volume emission is the exception: its
				// thermal source is scored at sampled collisions whether
				// or not a scatter may follow (the collision branch below
				// ends the path there), so only it keeps sampling.
				const Scalar maxDist = bHit
					? ( IsExactNullBoundaryMaterial( ri.pMaterial )
						? ri.geometric.surfaceRange : ri.geometric.range )
					: RISE_INFINITY;
				// The medium's additive source along the segment is scored
				// before the cap attenuates what lies beyond it (spectral
				// only, matching the sampled branch below).
				if constexpr ( !Traits::is_pel ) {
					const Scalar additiveEmission = PTFullSegmentAdditiveEmissionNM(
						*pCurrentMedium, currentRay, maxDist, tag.nm, rc.random );
					const Scalar chemEmission = PTWeightedChemEmissionNM(
						*pCurrentMedium, currentRay, maxDist, tag.nm, rc.random,
						IsSSSContainmentActive() ? 0 : pLS,
						activeVolumeSegmentState, ri.firstAlphaPassRange );
					const bool bIndirectOnlyActive =
						EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
					const bool directCameraSegment = bIndirectOnlyActive &&
						depth == 0 && volumeBounces == 0;
					const bool directChemSegment = bIndirectOnlyActive &&
						( ( depth == 0 && volumeBounces == 0 ) ||
						  lastScatterWasCameraDirect ||
						  ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
					const Scalar addEmit = throughput * additiveEmission;
					if( directCameraSegment ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + addEmit;
					} else {
						result = result + addEmit;
					}
					const Scalar chemEmit = throughput * chemEmission;
					if( directChemSegment ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + chemEmit;
					} else {
						result = result + chemEmit;
					}
				}
				const Value Tr = PTEvalTransmittance<Tag>(
					pCurrentMedium, currentRay, maxDist, tag );
				throughput = throughput * Tr;
				// DL-124: the same factor for the emission-hit training fold.
				escapeTr = Tr;
			}
			else if( pCurrentMedium )
			{
				const Scalar maxDist = bHit
					? ( IsExactNullBoundaryMaterial( ri.pMaterial )
						? ri.geometric.surfaceRange : ri.geometric.range )
					: RISE_INFINITY;
				if constexpr ( !Traits::is_pel ) {
					const Scalar additiveEmission = PTFullSegmentAdditiveEmissionNM(
						*pCurrentMedium, currentRay, maxDist, tag.nm, rc.random );
					const Scalar chemEmission = PTWeightedChemEmissionNM(
						*pCurrentMedium, currentRay, maxDist, tag.nm, rc.random,
						IsSSSContainmentActive() ? 0 : pLS,
						activeVolumeSegmentState, ri.firstAlphaPassRange );
					const bool bIndirectOnlyActive =
						EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
					const bool directCameraSegment = bIndirectOnlyActive &&
						depth == 0 && volumeBounces == 0;
					const bool directChemSegment = bIndirectOnlyActive &&
						( ( depth == 0 && volumeBounces == 0 ) ||
						  lastScatterWasCameraDirect ||
						  ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
					const Scalar addEmit = throughput * additiveEmission;
					if( directCameraSegment ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + addEmit;
					} else {
						result = result + addEmit;
					}
					const Scalar chemEmit = throughput * chemEmission;
					if( directChemSegment ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + chemEmit;
					} else {
						result = result + chemEmit;
					}
				}
				IndependentSampler mediumSampler( rc.random );
				const MediumSampleOutcome mso = PTSampleMediumDistance<Tag>(
					pCurrentMedium, currentRay, maxDist, bHit,
					IsSSSContainmentActive() ? 0 : pLS,
					activeVolumeSegmentState.pivots, mediumSampler, tag,
					activeVolumeSegmentState.competitionAvailable
						? ri.firstAlphaPassRange : RISE_INFINITY );
				const Scalar t_m = mso.t;
				const bool scattered = mso.scattered;

				if( mso.zeroContrib )
				{
					// Equiangular strategy landed at a zero-density point or
					// outside the medium.  This is a scatter-measure sample
					// with zero weight — do not fall through to surface
					// shading.
					break;
				}

				// `volumeBounces < maxVolumeBounce` holds here for every
				// non-fire medium -- the cap is handled deterministically
				// above -- and a fire medium at the cap ends at its collision
				// (`mediumAvailability` below), so the three branches below
				// are exhaustive.
				if( scattered )
				{
					const Point3 scatterPt = currentRay.PointAtLength( t_m );
					// VOLUME-DEPTH RULE (Phase 2; ONE rule for Pel, NM, native
					// HWSS and every camera walk): a medium scatter does not
					// advance path depth -- `max_volume_bounce` bounds the
					// number of scatters -- but a scatter on the segment
					// marched at loop depth `depth` is a full vertex (NEE +
					// continuation) only when the path could still take a
					// vertex past this level, `depth + 1 < maxDepth`.  At the
					// last level a collision is terminal: its own thermal
					// source is scored (fire), nothing downstream is.  So
					// `maxDepth == 1` is "camera-visible surface + its NEE":
					// no volume vertex at all, in every variant
					// (PathTracingThermalEmissionTest pins the fire side;
					// HWSS walks and the camera walks apply the same gate).
					const MediumContinuationAvailability mediumAvailability =
						ResolveMediumContinuationAvailability(
							depth + 1 < maxDepth, volumeBounces, stabilityConfig );
					// Split thermal-collision emission routing from downstream
					// scatter-vertex NEE routing under SetIndirectOnly:
					// - `directThermalCollision` matches surface-emission / env-escape
					//   so depth-0 / camera-scatter fire NEE and its march partner
					//   both land in pDirectResult without splitting the MIS pair.
					// - `directCameraSegment` stays strictly depth==0 && volumeBounces==0
					//   so 2-bounce indirect scatter-point NEE stays in `result`.
					const bool directThermalCollision =
						EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
						( ( depth == 0 && volumeBounces == 0 ) ||
						  lastScatterWasCameraDirect ||
						  ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
					const bool directCameraSegment =
						EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
						depth == 0 && volumeBounces == 0;
					if constexpr ( Traits::is_pel ) {
						Value thermalEmission = PTEventThermalEmissionPel(
							*pCurrentMedium,currentRay,maxDist,t_m,mso );
						const bool collisionCompetes =
							activeVolumeSegmentState.competitionAvailable &&
							t_m < ri.firstAlphaPassRange;
						if( PTPositiveMagnitude(thermalEmission) > 0.0 && collisionCompetes ) {
							const Scalar logDistancePdf = mso.useExplicitThroughput ?
								mso.logCombinedPdf : pCurrentMedium->EvalLogDistancePdf(
									currentRay,t_m,true,maxDist);
							const MISWeights::LogDensity logPMarch =
								MISWeights::VolumeEmissionMarchLogDensityAtCollision(
									activeVolumeSegmentState,logDistancePdf,t_m);
							const Scalar pV = pLS ? pLS->VolumeEmissionPdf(
								*pCurrentMedium,scatterPt) : 0.0;
							const MISWeights::LogDensity logPV =
								MISWeights::MakeLogDensity(pV);
							thermalEmission = thermalEmission *
								MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
									logPMarch,logPV,
									collisionCompetes,
									activeVolumeSegmentState.continuationSingular);
						}
						const Value therm = throughput * thermalEmission;
						if( directThermalCollision ) {
							if( pDirectResult ) *pDirectResult = *pDirectResult + therm;
						} else {
							result = result + therm;
						}
					} else {
						Scalar thermalEmission = PTEventThermalEmissionNM(
							*pCurrentMedium, currentRay, maxDist, t_m, tag.nm, mso );
						const bool collisionCompetes =
							activeVolumeSegmentState.competitionAvailable &&
							t_m < ri.firstAlphaPassRange;
						if( thermalEmission != 0.0 && collisionCompetes ) {
							const Scalar logDistancePdf = mso.useExplicitThroughput ?
								mso.logCombinedPdf : pCurrentMedium->EvalLogDistancePdfNM(
									currentRay,t_m,true,maxDist,tag.nm);
							const MISWeights::LogDensity logPMarch =
								MISWeights::VolumeEmissionMarchLogDensityAtCollision(
									activeVolumeSegmentState,logDistancePdf,t_m);
							const Scalar pV = pLS ? pLS->SpectralThermalVolumeEmissionPdf(
								*pCurrentMedium,scatterPt) : 0.0;
							const MISWeights::LogDensity logPV =
								MISWeights::MakeLogDensity(pV);
							thermalEmission *= MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
								logPMarch,logPV,
								collisionCompetes,
								activeVolumeSegmentState.continuationSingular);
						}
						const Scalar therm = throughput * thermalEmission;
						if( directThermalCollision ) {
							if( pDirectResult ) *pDirectResult = *pDirectResult + therm;
						} else {
							result = result + therm;
						}
					}

					// DL-467: an emission-only segment ends at a scatter
					// (the analog no-scatter branches below already weight
					// the surviving segment by its transmittance).  The
					// collision's own thermal source above is emission and
					// has been scored.
					if( capEmissionOnly ) {
						break;
					}

					// The collision exists, and therefore emits (scored above),
					// independently of whether it may scatter.  It is a scatter
					// vertex only while allowed (Phase 2 volume depth model, the
					// same in Pel, NM and HWSS): past the volume cap or at the
					// last depth level no NEE, volume-emission NEE or
					// continuation follows.
					if( !mediumAvailability.vertexAllowed ) break;
					// From here on the collision is a vertex: every availability
					// test below this point would read true.
					assert( mediumAvailability.vertexAllowed && mediumAvailability.marchAllowed );

					// Volume scatter event
					const Vector3 wo = currentRay.Dir();
					const PTMediumScatter<Tag> coeff = PTGetMediumScatter<Tag>( pCurrentMedium, scatterPt, tag );
					const Value medWeight = PTComputeMediumScatterWeight<Tag>(
						pCurrentMedium, currentRay, t_m, maxDist, mso, coeff, tag );

					if( PTPositiveMagnitude( medWeight ) <= 0 ) {
						break;
					}

					throughput = throughput * medWeight;

					const bool volumeNEECompetes = !IsSSSContainmentActive() &&
						pLS && pLS->HasVolumeEmission( !Traits::is_pel ) &&
						( Traits::is_pel
							? MediumTransport::IsContinuationPhaseClosurePelPreflightAllowlisted( *pCurrentMedium )
							: MediumTransport::IsContinuationPhaseClosureNMPreflightAllowlisted( *pCurrentMedium ) );
#ifdef RISE_ENABLE_OPENPGL
					const Scalar volumeGuidingAlpha = volumeNEECompetes ?
						0.0 : rc.guidingAlpha;
					if( volumeNEECompetes && volumeGuidingAlpha != 0.0 ) {
						mCompetingMediumGuideAlphaNonzero.store(
							true,std::memory_order_relaxed);
					}
#endif
	#ifdef RISE_ENABLE_OPENPGL
					PGLPathSegmentData* volSegment =
						(!volumeNEECompetes && guidingRecorder && guidingRecorder->active) ?
							BeginPTIGuidingVolumeSegment( *guidingRecorder, scatterPt, wo ) : 0;
	#endif
					Scalar phaseNM = 0.0;
					if constexpr ( !Traits::is_pel ) {
						phaseNM = tag.nm;
					}
					MediumTransport::CollisionPhaseClosure phaseClosure(
						*pCurrentMedium, scatterPt, phaseNM, !Traits::is_pel,
						volumeNEECompetes );
					const IPhaseFunction* pPhase = phaseClosure.Get();
					if constexpr ( !Traits::is_pel ) {
						if( !volumeNEECompetes && pLS &&
							pLS->HasVolumeEmission( true ) ) {
							mNonCompetingMediumFallbackVertexCount.fetch_add(
								1,std::memory_order_relaxed);
						}
					}

					Scalar counterfactualRRSurvival = 1.0;
					bool volumeEndpointAttempted = false;
					if constexpr ( !Traits::is_pel ) {
						counterfactualRRSurvival =
							PathTransportUtilities::RussianRouletteSurvivalProbability(
								depth+volumeBounces,rrMinDepth,rrThreshold,
								PTSurvivalMagnitude(throughput),importance);
						if( volumeNEECompetes && pPhase ) {
							mCompetingMediumVertexCount.fetch_add(
								1,std::memory_order_relaxed);
							if( counterfactualRRSurvival == 0.0 ) {
								mCompetingMediumZeroSurvivalObserved.store(
									true,std::memory_order_relaxed);
							} else if( counterfactualRRSurvival == 1.0 ) {
								mCompetingMediumUnitSurvivalObserved.store(
									true,std::memory_order_relaxed);
							} else {
								mCompetingMediumIntermediateSurvivalObserved.store(
									true,std::memory_order_relaxed);
							}
						}
						if( volumeNEECompetes && pPhase ) {
							pLS->SampleSpectralVolumeEmissionVertex(
								sampler,activeVolumeVertexSample);
							volumeEndpointAttempted =
								activeVolumeVertexSample.WasEndpointAttempted();
							if( volumeEndpointAttempted ) {
								mCompetingMediumEndpointAttemptCount.fetch_add(
									1,std::memory_order_relaxed);
							}
							const Scalar volumeLd =
								pLS->EvaluateSpectralVolumeDirectLightingFromPhaseClosureNM(
									scatterPt,wo,*pPhase,mediumAvailability,
									counterfactualRRSurvival,tag.nm,
									activeVolumeVertexSample,pCurrentMedium,
									pMediumObject,&iorStack,
									volumeBounces+1 >= stabilityConfig.maxVolumeBounce);
							const Scalar volEmitDirect = throughput * volumeLd;
							if( directCameraSegment ) {
								if( pDirectResult ) *pDirectResult = *pDirectResult + volEmitDirect;
							} else {
								result = result + volEmitDirect;
							}
						}
					} else {
						if( volumeNEECompetes && pPhase ) {
							mCompetingMediumVertexCount.fetch_add(
								1,std::memory_order_relaxed);
							pLS->SampleVolumeEmissionVertex(
								sampler,activeVolumeVertexSample);
							volumeEndpointAttempted =
								activeVolumeVertexSample.WasEndpointAttempted();
							if( volumeEndpointAttempted ) {
								mCompetingMediumEndpointAttemptCount.fetch_add(
									1,std::memory_order_relaxed);
							}
							const RISEPel volumeLd =
								pLS->EvaluateVolumeDirectLightingFromPhaseClosurePel(
									scatterPt,wo,*pPhase,mediumAvailability,
									throughput,depth+volumeBounces,rrMinDepth,
									rrThreshold,importance,
									activeVolumeVertexSample,pCurrentMedium,
									pMediumObject,&iorStack,
									volumeBounces+1 >= stabilityConfig.maxVolumeBounce);
							const RISEPel volEmitDirect = throughput * volumeLd;
							if( directCameraSegment ) {
								if( pDirectResult ) *pDirectResult = *pDirectResult + volEmitDirect;
							} else {
								result = result + volEmitDirect;
							}
						}
					}

					// NEE at scatter point
					if( pLS && pPhase )
					{
						// DL-09: `&iorStack` -- this walk Advances through
						// graded media, so volume NEE prices its connection
						// segment from the tracked index too.
						Value Ld = PTEvaluateInScattering<Tag>(
							scatterPt, wo, pCurrentMedium, pPhase, caster, pLS,
							sampler, rast, pMediumObject, tag, &iorStack,
							/*pMediumStack*/ &iorStack );
						if( PTPositiveMagnitude( Ld ) > 0 )
						{
							Value directContrib = throughput * Ld;
							directContrib = ClampContribution( directContrib,
								stabilityConfig.directClamp );
							if( directCameraSegment ) {
								if( pDirectResult ) *pDirectResult = *pDirectResult + directContrib;
							} else {
								result = result + directContrib;
							}
#ifdef RISE_ENABLE_OPENPGL
							AddPTIGuidingScatteredContribution( volSegment, PTGuidingPel( Ld ) );
#endif
						}
					}

					// Sample phase function for continuation
					if( !pPhase ) {
						break;
					}
					Vector3 wi = pPhase->Sample( wo, sampler );
					Scalar phasePdf = Traits::is_pel ?
						pPhase->PdfProposal( wo, wi ) : pPhase->Pdf( wo, wi );
					Scalar effectivePdf = phasePdf;

#ifdef RISE_ENABLE_OPENPGL
					// Volume guiding: one-sample MIS between phase function
					// and learned volume distribution.  Mirrors the surface
					// guiding path.  Falls through to pure phase sampling
					// when the field has no volume data at this position.
					if( rc.pGuidingField &&
						rc.pGuidingField->IsTrained() &&
						volumeGuidingAlpha > 0 && depth <= rc.maxGuidingDepth )
					{
						static thread_local Implementation::GuidingVolumeDistributionHandle volGuideHandle;
						if( rc.pGuidingField->InitVolumeDistribution(
								volGuideHandle, scatterPt, sampler.Get1D() ) )
						{
							const Scalar meanCosine = pPhase->GetMeanCosine();
							if( fabs( meanCosine ) > 1e-6 ) {
								rc.pGuidingField->ApplyHGProduct(
									volGuideHandle, wo, meanCosine );
							}

							const Scalar alpha = volumeGuidingAlpha;
							const Scalar xiG = sampler.Get1D();
							if( PathTransportUtilities::ShouldUseGuidedSample( alpha, xiG ) )
							{
								if( volumeNEECompetes ) {
									mCompetingMediumGuideSampleCount.fetch_add(
										1,std::memory_order_relaxed);
								}
								Scalar guidePdf = 0;
								// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
								const Scalar xi2DU = sampler.Get1D();
								const Scalar xi2DV = sampler.Get1D();
								const Point2 xi2D( xi2DU, xi2DV );
								const Vector3 guidedDir =
									rc.pGuidingField->SampleVolume( volGuideHandle, xi2D, guidePdf );
								if( guidePdf > 0 )
								{
									wi = guidedDir;
									phasePdf = Traits::is_pel ?
										pPhase->PdfProposal(wo,wi) : pPhase->Pdf(wo,wi);
								}
								effectivePdf = PathTransportUtilities::GuidingSelectedMixturePdf(
									alpha, guidePdf, phasePdf, true );
							}
							else
							{
								const Scalar guidePdf =
									rc.pGuidingField->PdfVolume( volGuideHandle, wi );
								effectivePdf = PathTransportUtilities::GuidingSelectedMixturePdf(
									alpha, guidePdf, phasePdf, false );
							}
						}
					}
#endif

					if( !PathTransportUtilities::IsPositiveFiniteDensity( effectivePdf ) ) {
						break;
					}

					// DL-84: pair the training moment below (recorded once this
					// vertex's continuation either re-scatters again or escapes
					// to the environment, whichever happens first) with one
					// `AccumulateCount` HERE -- at the same "one call per sample
					// attempt" granularity the main surface continuation
					// (`AccumulateCount` a few hundred lines below, gated on
					// `!skipContinuation`) and the BSSRDF exit continuation both
					// use.  Placed BEFORE Russian roulette, so an RR-terminated
					// attempt (the `break` a few lines down) is still counted --
					// `OptimalMISAccumulator.h`'s `AccumulateCount` doc: "regardless
					// of whether the sample contributed non-zero radiance".  This
					// mirrors `RayCaster.cpp`'s own two volume sites, which gate
					// the identical call on `effectivePdf > 0` (true here by the
					// check just above; kept explicit for the same reason those
					// sites keep it explicit -- symmetry under future edits).
					if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() && effectivePdf > 0 )
					{
						const_cast<OptimalMISAccumulator*>( rc.pOptimalMIS )->AccumulateCount(
							rast.x, rast.y, kTechniqueBSDF );
					}

					// The retained collision closure's value in the walk's value
					// type: Pel reads the (possibly chromatic, fire) Pel phase
					// value, NM the wavelength-bound scalar.  Kept as a named
					// value because DL-84's training numerator below reuses it.
					Value phaseVal;
					if constexpr ( Traits::is_pel ) {
						phaseVal = pPhase->EvaluatePel(wo,wi);
					} else {
						phaseVal = pPhase->Evaluate(wo,wi);
					}
					Value volScatterThroughput;
					if constexpr ( Traits::is_pel ) {
						volScatterThroughput = phaseVal * (1.0/effectivePdf);
					} else {
						volScatterThroughput = phaseVal/effectivePdf;
					}
#ifdef RISE_ENABLE_OPENPGL
					const Value preRRVolScatterThroughput = volScatterThroughput;
#endif
					// DL-84 round 7: needed OUTSIDE the OpenPGL guard now,
					// because the optimal-MIS moment this vertex trains is
					// the REALIZED one and therefore carries `1/q`.
					Scalar volRrSurvivalProb = 1.0;
					throughput = throughput * volScatterThroughput;

					{
						const PathTransportUtilities::RussianRouletteResult rr =
							PathTransportUtilities::EvaluateRussianRoulette(
								depth + volumeBounces,
								rrMinDepth, rrThreshold,
								PTSurvivalMagnitude( throughput ),
								importance,
								sampler.Get1D() );
						if( rr.terminate ) {
							break;
						}
						if( rr.survivalProb < 1.0 ) {
							// PTDivByScalar preserves the per-variant arithmetic:
							// Pel `throughput * (1/p)` (orig RGB), NM `throughput / p`
							// (orig spectral used `/=`).  Inlining `*(1/p)` for both
							// would change the NM path at the ULP level.
							throughput = PTDivByScalar( throughput, rr.survivalProb );
							volRrSurvivalProb = rr.survivalProb;
						}
					}

#ifdef RISE_ENABLE_OPENPGL
					if( volSegment ) {
						SetPTIGuidingContinuation(
							volSegment,
							wi,
							effectivePdf,
							PTGuidingPel( preRRVolScatterThroughput ),
							false,
							volRrSurvivalProb,
							1.0,
							1.0 );
					}
#endif

					currentRay = Ray( scatterPt, wi );
					const Scalar actualMediumRR = Traits::is_pel ?
						volRrSurvivalProb : counterfactualRRSurvival;
					const Scalar marchDirectionPdf = phasePdf * actualMediumRR;
					if( volumeNEECompetes ) {
						const Scalar retainedPhasePdf = Traits::is_pel ?
							pPhase->PdfProposal(wo,wi) : pPhase->Pdf(wo,wi);
						const Scalar expectedReachPdf = retainedPhasePdf * actualMediumRR;
						if( retainedPhasePdf != phasePdf ||
							marchDirectionPdf != expectedReachPdf ) {
							mCompetingMediumReachPdfMismatch.store(
								true,std::memory_order_relaxed);
						}
					}
					activeVolumeSegmentState = VolumeEmissionSegmentState(
						volumeEndpointAttempted,false,
						volumeEndpointAttempted && activeVolumeVertexSample.HasPivots() ?
							&activeVolumeVertexSample.Pivots() : 0,
						marchDirectionPdf,0.0,0.0,scatterPt,true);
					// DL-74 (round-3 review): this loop's OWN volume vertex is
					// a THIRD producer of the two densities, and it was the one
					// the round-2 split missed.  It is reached only after a
					// SURFACE bounce (a camera ray's first medium interaction
					// is handled by `IntegrateRayTemplated`'s separate walk),
					// which is why "fog box + white floor" caught it and "fog
					// box" alone did not.
					//
					//  * `bsdfPdf` is the TRUE sampling density -- `effectivePdf`,
					//    the guided mixture when volume guiding fires, since the
					//    throughput above divided by exactly that.
					//  * `bsdfMisPdf` is the MIS partner, and at a volume vertex
					//    that is the RAW `phasePdf` (DL-73): the NEE call a few
					//    lines above weights through `MediumScatterMaterial::Pdf`,
					//    which forwards straight to `IPhaseFunction::Pdf`.
					//
					// Leaving `bsdfMisPdf` at the PREVIOUS vertex's value (what
					// round 2 did) made the env escape after this scatter weight
					// against the floor's BSDF pdf -- and after a camera ray,
					// against 0, i.e. FULL weight on top of an already-weighted
					// volume NEE sample.  Measured +9.6 % on
					// VolumeEnvFurnaceTest's floor-in-fog furnace.
					bsdfPdf = effectivePdf;
					bsdfMisPdf = phasePdf;
					pNEESelfObject = 0;
					// DL-84 (fixed): the optimal-MIS moment's numerator must be
					// the FULL vertex-local integrand at THIS vertex, matching
					// its own denominator (`bsdfPdf` above).  A phase function
					// has no separate cosine term (there is no surface normal in
					// free space -- DL-72 round 3's derivation for RayCaster.cpp's
					// sibling sites), so the volume analogue of "BSDF*cos at the
					// scatter point" is just the phase VALUE at the sampled
					// direction.  This loop already computes that value
					// explicitly a few lines above (`phaseVal = pPhase->Evaluate(
					// wo, wi)`, used for `volScatterScalar`), so it is used
					// directly here rather than leaning on "for a normalized
					// phase function this equals Pdf()" the way RayCaster.cpp's
					// sites do (they have no separate Evaluate() call at hand).
					// The surface `bsdfTimesCos` left standing here belonged to
					// the PREVIOUS vertex -- a numerator from one vertex over a
					// denominator from another -- which is why round 2
					// conservatively cleared it to zero (the `f2 > 0` gate then
					// simply skips training) rather than reuse it.  Paired with
					// the `AccumulateCount` added above.
					//
					// ROUND 7 (the realized-moment convention -- see the
					// ordinary surface continuation's `bsdfTimesCosVal` for the
					// derivation): this site applies Russian roulette to
					// `throughput` BETWEEN its `AccumulateCount` and the moment
					// the escape arm later accumulates, so the AS-CARRIED
					// numerator is `phaseVal / q`.  Dividing here is what makes
					// the trained quantity `E_pre/q` -- the same convention the
					// surface and BSSRDF continuations use -- rather than
					// `q*E_pre`.  `volRrSurvivalProb` is 1 whenever the roulette
					// did not fire, so this is a no-op on shallow paths.
					if constexpr ( Traits::is_pel ) {
						// Per channel: identical to the scalar form for an
						// achromatic phase, and the fire Pel preview's chromatic
						// phase value trains its own channels.
						bsdfTimesCos = RISEPel(
							phaseVal[0] / volRrSurvivalProb,
							phaseVal[1] / volRrSurvivalProb,
							phaseVal[2] / volRrSurvivalProb );
					} else {
						bsdfTimesCos = phaseVal / volRrSurvivalProb;
					}
					considerEmission = true;
					smsGuardedEmission = false;
					// DL-340: SMS is never evaluated at a medium vertex.
					// Its phase-sampled emission must retain its MIS partner.
					bPassedThroughSpecular = false;
					bHadNonSpecularShading = false;
					// DL-372: a medium vertex breaks the specular chain.
					if( smsChain ) {
						smsChain->broken = true;
					}
					lastScatterWasCameraDirect = ( depth == 0 && volumeBounces == 0 );
					// VOLUME-DEPTH RULE (see `mediumAvailability`): an allowed
					// scatter keeps `depth` (only a vertex reaches here, so
					// depth + 1 < maxDepth and the increment is 0).  SAMPLER STREAMS (Phase 2 review
					// B1): this vertex drew its NEE, phase and roulette
					// numbers from the stream already open (`16 + depth` for
					// the walk's first scatter, PTVolumeWalkStream( 0, k-1 )
					// for scatter k >= 2).  What follows it -- the next
					// scatter OR the surface vertex that ends the walk --
					// draws from PTVolumeWalkStream( 0, k ), opened here and
					// never re-opened: the surface branch below keeps it
					// rather than restarting `16 + depth`, which would replay
					// this walk's first scatter vertex.  Every walk stream
					// therefore serves exactly one vertex (`volumeBounces`
					// only grows along a path, so the index never repeats).
					assert( depth + 1 < maxDepth );
					depthIncrement = 0u;
					continueSameTransportSegment = true;
					enteredFromVolumeScatter = true;
					volumeBounces++;
					sampler.StartStream( PTVolumeWalkStream( 0, volumeBounces ) );
					continue;  // Re-enter loop: needsIntersection is still true
				}
				else if( !scattered && bHit )
				{
					// Surface hit through medium (analog no-scatter survival).
					// SampleDistance already drew "reach the surface"; that
					// survival event carries Beer-Lambert.  Apply only the
					// per-channel weight Tr / pSurvival (deterministic no-scatter
					// survival pdf; = 1 for monochrome/NM homogeneous) so we don't
					// double-count attenuation.
					if( activeVolumeSegmentState.competitionAvailable &&
						IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
						Scalar logMediumSurvivalPdf = 0.0;
						if constexpr ( Traits::is_pel ) {
							logMediumSurvivalPdf = pCurrentMedium->EvalLogDistancePdf(
								currentRay, maxDist, false, maxDist );
						} else {
							logMediumSurvivalPdf = pCurrentMedium->EvalLogDistancePdfNM(
								currentRay, maxDist, false, maxDist, tag.nm );
						}
						segmentLogNoEventProbability =
							( mso.noScatterPdfScale > 0.0 ? log( mso.noScatterPdfScale ) : -RISE_INFINITY ) +
							logMediumSurvivalPdf;
					}
					const Value survivalWeight = PTNoScatterSurvivalWeight<Tag>(
						pCurrentMedium,currentRay,maxDist,mso.noScatterPdfScale,tag );
					throughput = throughput * survivalWeight;
					// DL-124: same factor, kept aside for the training fold
					// at PART 1's emission-hit MIS training below -- see
					// `escapeTr`'s declaration.
					escapeTr = survivalWeight;
				}
				else if( !scattered && !bHit )
				{
					// Ray escapes the scene through the medium (analog
					// no-scatter survival).  The escape survival event already
					// carries the Beer-Lambert factor via its probability, so
					// apply only the per-channel weight Tr / pSurvival
					// (deterministic no-scatter survival pdf; = 1 for
					// monochrome/NM homogeneous) before the env radiance below
					// multiplies into throughput — not Tr again.
					const Value survivalWeight = PTNoScatterSurvivalWeight<Tag>(
						pCurrentMedium,currentRay,maxDist,mso.noScatterPdfScale,tag );
					throughput = throughput * survivalWeight;
					// DL-124: same factor, kept aside for the training fold
					// below -- see `escapeTr`'s declaration.
					escapeTr = survivalWeight;
				}
			}

			// A null boundary is part of this same transport segment: it has no
			// vertex, emission/shading lookup, depth increment, or roulette event.
			if( bHit && IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
				if( ri.firstAlphaPassRange < ri.geometric.surfaceRange ) {
					activeVolumeSegmentState.competitionAvailable = false;
				}
				activeVolumeSegmentState = AdvanceVolumeEmissionSegmentStateLog(
					activeVolumeSegmentState,segmentLogNoEventProbability,
					ri.geometric.surfaceRange);
				ContinueAcrossNullBoundary(
					ri, currentRay, iorStack, rejectZeroDistanceBoundary );
				depthIncrement = 0;
				continueSameTransportSegment = true;
				preserveSegmentOrigin = true;
				continue;
			}

			// The one spectral transport-only iteration ends after its medium
			// source/event work.  Do not admit environment, surface emission,
			// scattering, or any other continuation beyond the configured depth.
			if( !pathDepthAllowsContinuation ) {
				break;
			}

			// Miss — environment / radiance map
			if( !bHit )
			{
				// GUI render modes P2b `indirect` (review-p2c P2-b fix): a
				// continuation ray landing on the env is reachable only at
				// depth>=1 (this block is inside `needsIntersection`) -- the
				// primary camera-ray miss is a separate, top-level path
				// (IntegrateRayTemplated) where the direct-background
				// suppression actually lives (see SetIndirectOnly's doc).
				// depth>=2 is always genuinely indirect.  depth==1 is the
				// same MIS-partner question as the emission gate above: this
				// BSDF-sampled env hit is env-NEE's suppressed MIS partner
				// ONLY when depth==0's scatter was non-delta (env-NEE was
				// actually performed and suppressed there); when depth==0
				// was delta (mirror/glass showing the env), there is no
				// suppressed partner and this is the sole estimator of that
				// specular-transport path, so it must survive.
				const bool suppressIndirectEnv = EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
					( lastScatterWasCameraDirect || ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
				// review-p2d P1-1: light solo switches env-NEE off; the
				// BSDF-side partner must go with it (see
				// PTSoloSuppressEnvironment for why fractional leakage
				// is worse than either extreme).
				const bool soloSuppressEnv = PTSoloSuppressEnvironment( caster );
				// Which radiance map does this escaping ray see?  A
				// per-object map (bound via the material) overrides the
				// global one; otherwise the global map supplies the
				// background radiance.
				//
				// MIS PARTNER RULE.  LightSampler's env-NEE block samples
				// the GLOBAL radiance map through the EnvironmentSampler
				// and MIS-weights its contribution against the BSDF pdf.
				// This BSDF-sampled env hit is that strategy's partner --
				// and must carry the complementary weight -- ONLY when the
				// map read here IS the global map.  A genuinely per-object
				// map has no NEE partner (nothing importance-samples it),
				// so it is the sole estimator of that transport and must be
				// added at full weight.
				//
				// CAVEAT on that per-object arm (slice-F2 review): LightSampler
				// does not know about per-object maps.  At a vertex whose
				// material carries its own radiance map, env-NEE still samples
				// the GLOBAL map (when one exists) and still MIS-weights that
				// sample against the BSDF pdf -- so the global-env NEE strategy
				// sits there MIS-weighted with no full-weight partner, while
				// this full-weight per-object arm has no partner of its own.
				// Both halves of that mismatch are UNREACHABLE from the
				// pathtracing_* rasterizers today (they pass the global map in
				// as pRadianceMap, so pEnvForEscape is always the global map and
				// the MIS arm always wins).  It goes live only if some caller
				// ever passes a genuinely per-object map here, and fixing it
				// properly means teaching LightSampler which map a shading point
				// actually sees -- out of scope for this arc, recorded so the
				// next reader does not mistake the arm for fully worked out.
				//
				// This used to be written `if( pRadianceMap ) { no MIS }
				// else if( global ) { MIS }`.  Every production rasterizer
				// passes the GLOBAL map in as `pRadianceMap`
				// (PathTracing{Pel,Spectral}Rasterizer::IntegratePixel both
				// do `pRadianceMap = pScene.GetGlobalRadianceMap()`), so the
				// first arm always won and the MIS arm was unreachable:
				// every BSDF-sampled env hit was added at weight 1 on top of
				// a correctly MIS-weighted env-NEE, i.e. the two strategies
				// summed to 1 + w_nee instead of 1.  Measured on a white
				// furnace (Lambertian albedo 1, uniform L = 1 env, no other
				// lights): +17.72 % over unity, matching the closed form
				// INTEGRAL_H (cos/pi) w_nee dw = ln(17)/16 = 0.17708 for
				// envPdf = 1/(4 pi) under the power-2 heuristic.  The HWSS
				// loop never had this bug (it tests the global map first),
				// which is exactly why hwss=true and hwss=false disagreed on
				// the same furnace scene.  That ordering is right for MIS but
				// wrong for map SELECTION, and its error is the mirror image of
				// the one fixed here: when a global map exists, HWSS reads it
				// and silently ignores a genuinely per-object map (over there,
				// the `else if( pRadianceMap )` arm is the unreachable one).
				// Also unreachable from pathtracing_* today, for the same
				// reason -- noted so the HWSS block is not read as the finished
				// reference for per-object maps.
				//
				// Independently corroborated on a second scene with its own
				// closed form: EnvLightBalanceTest's "env-only Lambertian"
				// topology (albedo 0.5 quad, uniform L = 1 env) has expected
				// mean radiance exactly 0.5.  PT read 0.58848 / 0.58948 /
				// 0.58857 before this fix (+17.70 %, the same ln(17)/16) and
				// 0.49994 / 0.50076 / 0.49997 after.  NOTE for whoever reads
				// that suite next: it asserts BDPT and VCM agree with PT, so
				// its tolerances were calibrated against the inflated PT.
				// With PT correct, BDPT (0.6422, +28.5 %) and VCM (0.6220,
				// +24.4 %) -- both untouched by this fix, both genuinely over
				// the closed form -- now fall outside those bands where all 101
				// passed before.  The failing COUNT IS NOT FIXED: measured over
				// nine consecutive runs of the suite on one machine it is 6, 7
				// or 8 (i.e. 93-95 of 101 pass), modally 7.  Six failures are
				// stable -- BDPT p99 on env-only Lambertian (RGB, spectral
				// hwss=false, spectral hwss=true), BDPT p99 on env+omni, and
				// VCM mean+p99 on env+mesh -- and TWO more sit right on the
				// band edge and flip run to run: `BDPT mean within 30% of PT:
				// env-only Lambertian` in the spectral hwss=false and hwss=true
				// topologies, both landing just under/over that 30 % line.  (The
				// suite's renders are not bit-reproducible: repeated runs of the
				// SAME binary move PT means by ~1 %, so any exact count quoted
				// for this suite is a sample, not a constant.)  These failures
				// are pre-existing BDPT/VCM env bias surfacing, not a regression
				// from this change, and the suite's reference / tolerances need
				// re-deriving against the closed form rather than against PT.
				//
				// One further consequence of merging the two arms: the
				// OpenPGL background-segment recorder at the bottom of this
				// block used to live only in the (unreachable) global arm, so
				// PT never trained the guiding field on env background at
				// all.  It now runs for every escaping ray, which is the
				// intended behaviour -- guiding should learn where the
				// environment's energy is -- and is a no-op for
				// `pathguiding FALSE`.
				const IRadianceMap* pEnvForEscape =
					pRadianceMap ? pRadianceMap : scene.GetGlobalRadianceMap();
				if( pEnvForEscape )
				{
					// `envRadiance` stays RAW (unweighted) all the way down; the MIS
					// weight is kept beside it in `envMiWeight` and applied once at
					// each consumer.  The guiding recorder needs the raw radiance and
					// the weight as two SEPARATE fields (see
					// AddPTIGuidingBackgroundSegment's CONVENTION note), so the weight
					// is deliberately not folded into `envRadiance` the way it was
					// before -- the arithmetic reaching `result` is unchanged.
					const Value envRadiance = PTEvalRadianceMap<Tag>(
						pEnvForEscape, currentRay, rast, tag );
					Scalar envMiWeight = 1.0;

					// MIS weight for BSDF-sampled environment hit
					// DL-74 (round-3 review): the gate admits EITHER density
					// being positive, because the block's two arms use two
					// different ones -- the optimal-MIS training below reads
					// `bsdfPdf` (the true sampling density) and the weight
					// reads `bsdfMisPdf` (the nominal partner).  Gating on
					// `bsdfPdf` alone could skip a live partner.  Same rule
					// as `RayCasterEnvEscapeMISWeight`.
					if( pEnvForEscape == scene.GetGlobalRadianceMap() && pLS &&
						( bsdfPdf > 0 || bsdfMisPdf > 0 ) )
					{
						const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
						if( pES )
						{
							const Scalar envPdf = pES->Pdf( currentRay.Dir() );
							if( envPdf > 0 )
							{
								// Optimal MIS training.
								// DL-124: fold `escapeTr` (the medium
								// transmittance along THIS escape segment,
								// 1 when no medium was crossed) into the
								// trained numerator -- its NEE partner
								// (LightSampler's env arm) already carries
								// the equivalent shadow-ray transmittance
								// via EvalShadowTransmittance, and the
								// realized moment must match what actually
								// reaches the film (`bsdfTimesCos` alone
								// omitted it; `throughput`, which DOES
								// carry it, is not part of this per-vertex
								// moment).
								if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
								{
									const Scalar fLum = PTPositiveMagnitude( envRadiance * bsdfTimesCos * escapeTr );
									const Scalar f2 = fLum * fLum;
									if( f2 > 0 && bsdfPdf > 0 )
									{
										const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->Accumulate(
											rast.x, rast.y,
											f2, bsdfPdf, kTechniqueBSDF );
									}
								}

								// DL-74: the WEIGHT uses the nominal
								// MIS-partner density (the same function
								// LightSampler's env-NEE arm evaluates for
								// this direction); the TRAINING above uses
								// the true sampling density.  A zero
								// nominal density means no BSDF-side
								// partner exists, so the escape keeps the
								// full sample -- matching NEE's own
								// `pBsdf > 0` fallback.
								Scalar w_bsdf = 1.0;
								if( bsdfMisPdf > 0 )
								{
									if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
									{
										const Scalar alpha = rc.pOptimalMIS->GetAlpha( rast.x, rast.y );
										w_bsdf = MISWeights::OptimalMIS2Weight( bsdfMisPdf, envPdf, alpha );
									}
									else
									{
										w_bsdf = PowerHeuristic( bsdfMisPdf, envPdf );
									}
								}
								envMiWeight = w_bsdf;
							}
						}
					}

					// Continuation-ray env hit -- see suppressIndirectEnv's
					// doc above for the exact depth==1 MIS-partner rule.
					if( !soloSuppressEnv ) {
						const Value envContrib = throughput * ( envRadiance * envMiWeight );
						if( !suppressIndirectEnv ) {
							result = result + envContrib;
						} else if( pDirectResult ) {
							*pDirectResult = *pDirectResult + envContrib;
						}
					}

#ifdef RISE_ENABLE_OPENPGL
					// Store the RAW radiance plus the MIS weight, matching the
					// surface-emission recorder (SetPTIGuidingDirectContribution(
					// .., rawEmission, emissionMiWeight )).  The gate tests the raw
					// luminance for the same reason that site tests raw emission: a
					// direction whose MIS weight happens to be near 0 still carries
					// real radiance the field should learn.
					if( guidingRecorder && guidingRecorder->active &&
						PTGuidingLuminance( envRadiance ) > 0 )
					{
						AddPTIGuidingBackgroundSegment( *guidingRecorder, currentRay,
							PTGuidingPel( envRadiance ), envMiWeight );
					}
#endif
				}
				break;
			}
		}
		needsIntersection = true;

		// The caller-provided first hit did not pass through the intersection
		// branch above, so handle the exact null-boundary type here as well.
		if( IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
			ContinueAcrossNullBoundary(
				ri, currentRay, iorStack, rejectZeroDistanceBoundary );
			depthIncrement = 0;
			continueSameTransportSegment = true;
			preserveSegmentOrigin = true;
			continue;
		}

		// Non-null surface hit that ends a volume walk: it KEEPS the walk
		// stream PTVolumeWalkStream( 0, volumeBounces ) opened after the
		// walk's last scatter (or by a hand-off entering with
		// `enteredFromVolumeScatter_initial`).  Re-opening `16 + depth`
		// here -- what Appendix A §6.2 originally prescribed -- replays the
		// numbers the walk's first scatter vertex (or the camera-scatter
		// vertex) already drew from that stream, because volume scatters no
		// longer advance `depth` (Phase 2 review B1;
		// tests/VolumeWalkStreamReuseTest.cpp).  The next surface depth
		// opens `16 + depth + 1` as usual.
		enteredFromVolumeScatter = false;

		// ============================================================
		// Surface hit processing
		// ============================================================

		// DL-09: the interior-segment basic-radiance factor.  If the walk
		// has been travelling inside a medium whose `ior` is a
		// world-position field, the straight segment that just ended here
		// carries (n_start/n_here)^2, and the stack's top is re-recorded as
		// n_here -- so the exit crossing's RadianceEtaScale reads the FRESH
		// exit-point index, and a gather here (emission below, NEE in PART
		// 2) is priced with (1/n_here)^2 rather than the entry index's.
		// Exactly nothing happens -- no multiply, no stack write -- unless
		// the innermost medium is graded (docs/DEBT_LEDGER.md).
		{
			Scalar gradedScale;
			if( GradedIndexMedium::Advance( iorStack, ri.geometric.ptIntersection,
					GradedIndexMedium::eRadiance, gradedScale ) &&
				gradedScale != Scalar( 1 ) )
			{
				throughput = throughput * gradedScale;
				importance *= gradedScale;
			}
		}

		// Determine current medium BEFORE updating IOR stack, so NEE
		// shadow rays use the medium the ray was traveling through.
		const IObject* pMediumObject = 0;
		const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
			iorStack, &scene, pMediumObject );

		// G6: stamp the ambient (incident-medium) IOR from the stack so the GGX
		// conductor Fresnel evaluated in BOTH SPF::Scatter and BRDF::value sees
		// the surrounding medium (e.g. enamel glass) rather than hardcoded air.
		// Read BEFORE SetCurrentObject so top() is the medium the ray was
		// travelling through.  Guard a non-positive stack top to air (1.0).
		{
			const Scalar ambIOR = iorStack.top();
			ri.geometric.ambientIOR = ( ambIOR > 0.0 ) ? ambIOR : 1.0;
		}

		// Apply intersection modifier (bump maps etc.)
		if( ri.pModifier ) {
			ri.pModifier->Modify( ri.geometric );
		}

		// Update IOR stack
		iorStack.SetCurrentObject( ri.pObject );

		if( ri.pMaterial && ri.pMaterial->IsUnresolvedMix() ) {
			GlobalLog()->PrintSourceError( "PathTracingIntegrator:: unresolved MixMaterial reached shading loop", __FILE__, __LINE__ );
		}

		// GUI render modes P2b `clay_lights`: substitute the shared clay
		// BRDF for EVERY hit when the mode is active -- see mClayOverride's
		// doc.  This also makes pBRDF non-null for materials that
		// authored none (pure-specular SPF-only materials), so the
		// "no-BSDF" branch below is never taken under clay_lights either.
		const IBSDF* pBRDF = EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClayBRDF :
			( ri.pMaterial ? ri.pMaterial->GetBSDF() : 0 );

		// Build a RAY_STATE for utility functions that need it
		IRayCaster::RAY_STATE rs;
		rs.depth = depth + 1;
		rs.importance = importance;
		rs.bsdfPdf = bsdfPdf;
		rs.bsdfMisPdf = bsdfMisPdf;
		rs.bsdfTimesCos = PTRayStateBsdfTimesCos( bsdfTimesCos );
		rs.considerEmission = considerEmission;
		rs.type = rayType;
		rs.diffuseBounces = diffuseBounces;
		rs.glossyBounces = glossyBounces;
		rs.transmissionBounces = transmissionBounces;
		rs.translucentBounces = translucentBounces;
		rs.glossyFilterWidth = glossyFilterWidth;

		// Phase-B surface volume NEE is enabled only for the exact audited
		// material set (plus the integrator-owned synthetic clay material).
		// Construct the wavelength-bound closure and resolve both availability
		// views before drawing U/Y or any continuation random numbers.  The guard
		// keeps this exact immutable instance alive through direct evaluation and
		// the later continuation sample.
		typename PTClosureTraits<Tag>::Guard surfaceClosureGuard;
		ContinuationAvailability surfaceAvailability;
		bool surfaceClosureActive = false;
		bool surfaceUnsupportedFallback = false;
		bool surfaceVolumeNEECompetes = false;
		bool surfaceVolumeEndpointAttempted = false;
#ifdef RISE_ENABLE_OPENPGL
		const bool hitPathDependent =
			( ri.pMaterial && ( ri.pMaterial->GetPathDependence() & PathDependence::NonPhysicalMask() ) != 0u ) ||
			( ri.pUnresolvedMix && ( ri.pUnresolvedMix->GetPathDependence() & PathDependence::NonPhysicalMask() ) != 0u ) ||
			( ri.pModifier && ( ri.pModifier->GetPathDependence() & PathDependence::NonPhysicalMask() ) != 0u );
#endif
		{
			const bool hasThermalVolumeEmitter = !IsSSSContainmentActive() &&
				pLS && pLS->HasVolumeEmission( !Traits::is_pel );
			const bool needsTerminalFireSegment = !IsSSSContainmentActive() &&
				pLS && pLS->SceneHasFireMedia() && depth+1 >= maxDepth;
			bool maybeGuidedFireClosure = false;
#ifdef RISE_ENABLE_OPENPGL
			maybeGuidedFireClosure = !hitPathDependent &&
				!IsSSSContainmentActive() &&
				pCurrentMedium && pCurrentMedium->IsFireMedium() &&
				rc.pGuidingField && rc.pGuidingField->IsTrained() &&
				rc.guidingAlpha > NEARZERO && depth <= rc.maxGuidingDepth;
#endif
			if( hasThermalVolumeEmitter || needsTerminalFireSegment || maybeGuidedFireClosure ) {
				const bool clayOverride =
					EffectivePathTracingClayOverride( rc, mClayOverride );
				const IMaterial* continuationMaterial = clayOverride ?
					pClayMaterial : ri.pMaterial;
				const bool materialSupported = clayOverride ||
					IsExactSupportedContinuationMaterial( continuationMaterial );
				const bool needsGuidedFireClosure = maybeGuidedFireClosure && materialSupported;
				if( continuationMaterial && !materialSupported &&
					(hasThermalVolumeEmitter || needsTerminalFireSegment) ) {
					surfaceUnsupportedFallback = true;
					bool expected = false;
					if( mUnsupportedContinuationDiagnosticEmitted.compare_exchange_strong(
						expected,true,std::memory_order_relaxed) ) {
						GlobalLog()->PrintEasyInfo(
							"PathTracingIntegrator: unsupported continuation material; "
							"volume NEE disabled at this vertex and legacy collision march retained" );
					}
				}
				if( materialSupported &&
					(hasThermalVolumeEmitter || needsTerminalFireSegment ||
						needsGuidedFireClosure) ) {
					ContinuationPathState pathState;
					pathState.pathDepth = depth;
					pathState.rrMinDepth = rrMinDepth;
					pathState.rrThreshold = rrThreshold;
					pathState.importance = importance;
					surfaceClosureGuard.Reset(
						PTClosureTraits<Tag>::Make(
							*continuationMaterial,ri.geometric,iorStack,tag,pathState) );
					const typename PTClosureTraits<Tag>::Closure* closure = surfaceClosureGuard.Get();
					if( !closure && (hasThermalVolumeEmitter || needsTerminalFireSegment) ) {
						surfaceUnsupportedFallback = true;
					}
					if( closure && !hasThermalVolumeEmitter && !needsTerminalFireSegment &&
						(!closure->HasContinuousLobes() || !closure->SupportsPerLobeGuiding()) ) {
						surfaceClosureGuard.Reset( 0 );
						closure = 0;
					}
					if( closure ) {
						surfaceClosureActive = true;
						surfaceVolumeNEECompetes =
							hasThermalVolumeEmitter && closure->HasContinuousLobes();
						surfaceAvailability = ResolveContinuationAvailability(
							closure->GetLobeMask(),depth+1 < maxDepth,
							diffuseBounces,glossyBounces,
							transmissionBounces,translucentBounces,
							stabilityConfig);
						if( surfaceVolumeNEECompetes ) {
							if constexpr ( Traits::is_pel ) {
								pLS->SampleVolumeEmissionVertex(
									sampler,activeVolumeVertexSample);
							} else {
								pLS->SampleSpectralVolumeEmissionVertex(
									sampler,activeVolumeVertexSample);
							}
							surfaceVolumeEndpointAttempted =
								activeVolumeVertexSample.WasEndpointAttempted();
							if( surfaceVolumeEndpointAttempted ) {
								mSurfaceVolumeEndpointAttemptCount.fetch_add(
									1,std::memory_order_relaxed);
							}
						}
					}
				}
			}
		}

#ifdef RISE_ENABLE_OPENPGL
		PGLPathSegmentData* guidingSegment =
			(!surfaceClosureActive && guidingRecorder && guidingRecorder->active) ?
				BeginPTIGuidingSegment( *guidingRecorder, ri.geometric ) : 0;
#endif

		if constexpr ( Traits::is_pel ) {
		if( ff ) {
			FF_TRACE( "  depth=%u HIT obj=%p mat=%p pos=(%.4f,%.4f,%.4f) n=(%.4f,%.4f,%.4f) thr=(%.4f,%.4f,%.4f) psS=%d nsS=%d",
				depth, (const void*)ri.pObject, (const void*)ri.pMaterial,
				ri.geometric.ptIntersection.x, ri.geometric.ptIntersection.y, ri.geometric.ptIntersection.z,
				ri.geometric.vNormal.x, ri.geometric.vNormal.y, ri.geometric.vNormal.z,
				throughput[0], throughput[1], throughput[2],
				(int)bPassedThroughSpecular, (int)bHadNonSpecularShading );
		}
		}

		// ============================================================
		// PART 1: Emission
		// ============================================================
		{
			IEmitter* pEmitter = ri.pMaterial ? ri.pMaterial->GetEmitter() : 0;
			// When SMS is active, suppress emission from BSDF paths that
			// passed through specular surfaces, but ONLY if there was a
			// prior non-specular shading point where SMS was evaluated.
			// Without that check, camera->glass->light paths (with no
			// diffuse receiver) would be killed.  bSMSEnabled == (pSolver
			// != 0); the Pel original spelled this `pSolver && ...` inline,
			// the NM original as the `smsSuppressEmission` flag used here.
			// Phase 3: an extended anchor's chain is classified by the
			// canonical predicate alone.  It owns nothing SMS cannot
			// represent, so DL-295's `uncovered` latch is implied, and
			// applying it as well could only keep a chain SMS also owns.
			const bool smsExtendedRecord = bSMSExtendedLoop && smsChain &&
				smsChain->anchorValid && smsChain->extendedAnchor;
			const bool smsSuppressEmission = bSMSEnabled
				&& bPassedThroughSpecular && bHadNonSpecularShading
				&& ( smsExtendedRecord || !bSMSChainUncovered );		// DL-295
			// GUI render modes P2b `light solo` (docs/gui/RENDER_MODES.md
			// §3): under solo, a BSDF-sampled hit contributes emission
			// ONLY when the hit object IS the soloed mesh luminary --
			// every other emitter (including one that is itself NEE-
			// unreachable, e.g. CanBeAreaLight()==false, which normally
			// takes full unweighted emission) reads black, so "exactly
			// one light enabled" holds for the BSDF-sampling strategy too,
			// not just NEE.  Reads solo state directly off `pLS` -- the
			// LightSampler already owns it (SetSoloLight/SetSoloLuminary),
			// so there is no second, duplicated flag on the integrator to
			// drift out of sync.
			const bool soloSuppressEmission = pLS && pLS->IsSoloActive() &&
				!( ri.pObject && pLS->IsSoloTargetLuminary( ri.pObject ) );
			// DL-372 / DL-336: PART 3's SMS guard (`smsGuardedEmission`)
			// turned `considerEmission` off for exactly the hits
			// `smsSuppressEmission` names; let them reach the split below.
			const bool emissionGate = considerEmission ||
				( smsGuardedEmission && smsSuppressEmission );
			if( pEmitter && emissionGate && !soloSuppressEmission )
			{
				// DL-372 / DL-336 split suppression: SMS seeds ONE
				// deterministic chain per emitter point, so at a multi-root
				// caustic it estimates only the root that seed reaches.
				// Suppress only when SMS's own seed + solve from the anchor
				// toward this hit point converges to this chain; otherwise
				// keep the hit (at full weight: the last vertex was delta).
				// An emitter SMS's light sampler cannot draw (not an area
				// light) is never estimated by SMS.  In a legacy loop
				// `smsChain` is engaged only where SMS is deterministic
				// (SplitSuppressionExact); an extended loop engages it
				// always and classifies with the canonical predicate.
				//
				// SMS draws its emitter through the light table
				// (LightSampler::SampleLight).  A luminary the table left out
				// is never estimated by SMS whatever the chain, so this hit
				// is kept (tests/UnlistedEmitterWeightTest.cpp, section 3).
				// Asked only where SMS would suppress.
				bool smsSuppressThisHit = smsSuppressEmission && !PTEmitterOutsideLightTable( pLS, ri );
				// Phase 3: per-component (RGB) / per-wavelength (NM) keep
				// mask; 1 where PT keeps the component, 0 where SMS's
				// canonical predicate owns this chain in that domain.
				Value smsKeepMask = PTValueOne<Tag>();
				bool smsApplyKeepMask = false;
				if( smsSuppressThisHit && bSMSExtendedLoop )
				{
					smsSuppressThisHit = false;
					if( smsExtendedRecord && ri.pObject ) {
						bool anyOwned = false, anyKept = false;
						if constexpr ( Traits::is_pel ) {
							// A zero-throughput component carries nothing
							// either way; skip its solves.  Identical
							// component replays share one classification.
							bool evaluate[3], owned[3];
							for( unsigned int c = 0; c < 3; c++ ) {
								evaluate[c] = throughput[c] != 0;
							}
							pSolver->ExtendedEmitterHitOwnedRGB( *smsChain, *ri.pObject,
								ri.geometric.ptIntersection, ri.geometric.vGeomNormal,
								scene, caster, evaluate, owned, ri.geometric.rast );
							for( unsigned int c = 0; c < 3; c++ ) {
								const bool componentOwned = evaluate[c] && owned[c];
								smsKeepMask[c] = componentOwned ? Scalar( 0 ) : Scalar( 1 );
								anyOwned = anyOwned || componentOwned;
								anyKept = anyKept || !componentOwned;
							}
						} else {
							anyOwned = pSolver->ExtendedEmitterHitOwned( *smsChain, *ri.pObject,
								ri.geometric.ptIntersection, ri.geometric.vGeomNormal,
								scene, caster, SMSQueryDomain::NM( tag.nm ), ri.geometric.rast );
							anyKept = !anyOwned;
						}
						smsSuppressThisHit = anyOwned && !anyKept;
						smsApplyKeepMask = anyOwned && anyKept;
					}
					// Uncertain or no extended record: PT keeps the hit.
				}
				else if( smsSuppressThisHit && smsChain )
				{
					const IGeometry* pHitGeom = ri.pObject ? ri.pObject->GetGeometry() : 0;
					SMSChainCoverage coverage = eSMSChainNotCovered;
					if( pHitGeom && pHitGeom->CanBeAreaLight() ) {
						Scalar smsNM = 0;
						if constexpr ( !Traits::is_pel ) {
							smsNM = tag.nm;
						}
						coverage = pSolver->ClassifyEmitterHitCoverage( *smsChain,
							ri.geometric.ptIntersection, ri.geometric.vGeomNormal,
							scene, caster, smsNM, *ri.pObject );
					}
					if( coverage == eSMSChainNotCovered ) {
						smsSuppressThisHit = false;
					}
				}
				if( smsSuppressThisHit )
				{
					// Skip emission entirely; SMS handles this contribution.
					// SMS_DIAG counters + the firefly trace are Pel-only
					// diagnostics (the NM original had neither), so they
					// compile out for NMTag.
					if constexpr ( Traits::is_pel )
					{
#if SMS_DIAG_ENABLED
						g_smsDiag_emissionSuppressed.fetch_add( 1, std::memory_order_relaxed );
						const RISEPel rawE_diag = pEmitter->emittedRadiance(
							ri.geometric, -ri.geometric.ray.Dir(), ri.geometric.vGeomNormal );
						SMSDiag_AddLum( g_smsDiag_sumSuppLumX,
							ColorMath::MaxValue( throughput * rawE_diag ) );
#endif
						if( ff ) {
							RISEPel rawE = pEmitter->emittedRadiance(
								ri.geometric, -ri.geometric.ray.Dir(), ri.geometric.vGeomNormal );
							FF_TRACE( "  depth=%u EMISSION-SUPPRESSED-BY-SMS rawE=(%.3e,%.3e,%.3e) thr=(%.3e,%.3e,%.3e)",
								depth, rawE[0], rawE[1], rawE[2],
								throughput[0], throughput[1], throughput[2] );
						}
					}
				}
				else
				{
				Value emission = PTEvalEmittedRadiance<Tag>(
					pEmitter, ri.geometric, -ri.geometric.ray.Dir(), ri.geometric.vGeomNormal, tag );
				if( smsApplyKeepMask ) {
					emission = emission * smsKeepMask;
				}
				const Value rawEmission = emission;
				Scalar emissionMiWeight = 1.0;

				// An emitter on geometry that cannot be uniformly area-sampled (CanBeAreaLight()
				// false, OR NO geometry at all -- e.g. a csg_object, see LuminaryManager::
				// AddToLuminaryList) is NOT in the NEE light set (LuminaryManager skips it), so
				// the light-sampling strategy's pdf for this BSDF hit is ZERO -> the emission
				// must take FULL weight.  Skipping the block leaves it unweighted (and un-zeroed
				// under RIS, so it is not lost).
				//
				// CRASH FIX (2026-07-31 fix round 2): this used to read
				// `( !pEmitGeom || pEmitGeom->CanBeAreaLight() )` -- INVERTED for the null case,
				// so a csg_object's null pEmitGeom evaluated emitterNeeSampleable = TRUE and
				// entered this block, reaching `ri.pObject->GetArea()` (null-deref pre this fix
				// round; Object::GetArea() now has its own base-layer null guard and returns 0,
				// which `area > 0` below would also have caught -- but null geometry must
				// independently be treated as "NOT NEE-sampleable", matching the
				// CanBeAreaLight()==false precedent, not the inverted default).
				const IGeometry* pEmitGeom = ri.pObject ? ri.pObject->GetGeometry() : 0;
				const bool emitterNeeSampleable = ( pEmitGeom && pEmitGeom->CanBeAreaLight() &&
					LightSampler::AreaLightSupportsPoint(*ri.pObject,ri.geometric.ptIntersection,ri.geometric.ray.Dir()) );

				// DL-74 (round-3 review): EITHER density -- see the env
				// escape block above for why the gate cannot name just one.
				if( ( bsdfPdf > 0 || bsdfMisPdf > 0 ) && ri.pObject && emitterNeeSampleable )
				{
					const Scalar area = ri.pObject->GetArea();
					if( area > 0 )
					{
						const Scalar cosLight = fabs( Vector3Ops::Dot(
							ri.geometric.ray.Dir(), ri.geometric.vGeomNormal ) );
						if( cosLight > 0 )
						{
							const Scalar dist = Vector3Ops::Magnitude(
								Vector3Ops::mkVector3(
									ri.geometric.ptIntersection,
									segmentStartOrigin ) );

							// The probability light sampling gave THIS emitter at the
							// scattering vertex.  Zero means it could not select it there
							// at all, and this hit is then the only estimator of the
							// emitter's light and keeps full weight:
							//  - the luminary is not in the light table (see
							//    PTEmitterOutsideLightTable);
							//  - the ray came back to the object it scattered from, which
							//    light sampling excludes (`pNEESelfObject`);
							//  - there is no light sampler.
							// (The light BVH never reads zero for a luminary in the table:
							// every mesh luminary gets a full-sphere orientation cone.)
							// All three used to be weighted as if the strategy existed
							// (a selection probability of 1 substituted for a dropped
							// luminary or a missing sampler; the full table probability
							// for a self hit), and the first two were zeroed outright
							// under light RIS: tests/UnlistedEmitterWeightTest.cpp.
							const bool bSelfHit = pNEESelfObject && ri.pObject == pNEESelfObject;
							const Scalar pdfSelect = ( pLS && !bSelfHit ) ? pLS->CachedPdfSelectLuminary(
								*ri.pObject,
								segmentStartOrigin,
								ri.geometric.ray.Dir() ) : Scalar( 0 );

							if( pLS && pLS->IsRISActive() && pdfSelect > 0 )
							{
								emissionMiWeight = 0.0;
								// Pel zeroed via `emission * 0.0`; NM via a
								// hard `0` (they differ only for a non-finite
								// emission — preserve each variant exactly).
								if constexpr ( Traits::is_pel ) {
									emission = emission * Scalar( 0 );
								} else {
									emission = Traits::zero();
								}
							}
							else
							{
								const Scalar p_nee = pdfSelect * (dist * dist) / (area * cosLight);

								// DL-124: fold `escapeTr` in here too -- when the
								// vertex that set `bsdfTimesCos` was a volume
								// scatter, its NEE partner (LightSampler's
								// mesh-luminary arm, called via
								// PTEvaluateInScattering) already multiplies by
								// EvalShadowTransmittance; this BSDF-sampled hit
								// on the SAME luminary must carry the matching
								// medium attenuation crossed en route.  A no-op
								// (escapeTr == 1) whenever no medium was crossed
								// since the training vertex, including the
								// ordinary all-surface case.
								if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
								{
									const Scalar fLum = PTPositiveMagnitude( rawEmission * bsdfTimesCos * escapeTr );
									const Scalar f2 = fLum * fLum;
									if( f2 > 0 && bsdfPdf > 0 && p_nee > 0 )
									{
										const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->Accumulate(
											rast.x, rast.y,
											f2, bsdfPdf, kTechniqueBSDF );
									}
								}

								// DL-74: weight from the nominal MIS-partner
								// density -- `LightSampler`'s area-light NEE
								// arm evaluates the same function for the
								// same direction, which is what makes this
								// pair sum to one under guiding.  Training
								// above keeps the true sampling density.
								Scalar w_bsdf = 1.0;
								if( bsdfMisPdf > 0 && p_nee > 0 )
								{
									if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
									{
										const Scalar alpha = rc.pOptimalMIS->GetAlpha(
											rast.x, rast.y );
										w_bsdf = MISWeights::OptimalMIS2Weight( bsdfMisPdf, p_nee, alpha );
									}
									else
									{
										w_bsdf = PowerHeuristic( bsdfMisPdf, p_nee );
									}
								}
								emissionMiWeight = w_bsdf;
								emission = emission * w_bsdf;
							}
						}
					}
				}

				// Clamp at depth > 0 or after a volume bounce (not the first camera hit)
				if( depth > 0 || volumeBounces > 0 ) {
					emission = ClampContribution( emission, stabilityConfig.directClamp );
				}

				// GUI render modes P2b `indirect` (review-p2c P2-b fix):
				// gate on whether an MIS PARTNER EXISTS, not on depth alone.
				// depth==0 is unconditionally suppressed (the directly-
				// visible emitter itself -- see SetIndirectOnly's doc for
				// why this uses a raw depth compare, not depth==startDepth).
				// depth==1 is suppressed ONLY when the depth==0 scatter was
				// NON-delta (`!bPassedThroughSpecular`) -- that is exactly
				// the case where NEE was actually performed (and suppressed)
				// at depth==0, so this BSDF-sampled emission hit is NEE's
				// MIS partner; suppressing it too keeps the "direct at the
				// camera vertex" pair (NEE + its BSDF-sampled partner) fully
				// zeroed instead of leaving the unweighted partner half in.
				// When depth==0's scatter WAS delta (mirror/glass), NEE
				// cannot sample through a delta BSDF, so
				// there is no suppressed partner at depth==0 to compensate
				// for -- this depth==1 emission is the ONLY estimator of
				// that specular-transport path and must survive (a mirror
				// reflecting an area light must still show it under
				// `indirect`).  depth>=2 emission is always the MIS partner
				// of NEE at depth>=1 (genuinely indirect) and stays
				// untouched regardless of specular history.
				const bool suppressIndirectEmission = EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
					( ( depth == 0 && volumeBounces == 0 ) ||
					  lastScatterWasCameraDirect ||
					  ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
				const Value emissionContrib = throughput * emission;
				if( !suppressIndirectEmission ) {
					result = result + emissionContrib;
				} else if( pDirectResult ) {
					*pDirectResult = *pDirectResult + emissionContrib;
				}

				if constexpr ( Traits::is_pel ) {
					if( ff ) {
						const RISEPel contrib = throughput * emission;
						FF_TRACE( "  depth=%u EMISSION rawE=(%.3e,%.3e,%.3e) mis=%.4f thr=(%.3e,%.3e,%.3e) contrib=(%.3e,%.3e,%.3e) result=(%.3e,%.3e,%.3e)",
							depth, rawEmission[0], rawEmission[1], rawEmission[2],
							emissionMiWeight,
							throughput[0], throughput[1], throughput[2],
							contrib[0], contrib[1], contrib[2],
							result[0], result[1], result[2] );
					}
				}

#ifdef RISE_ENABLE_OPENPGL
				if( guidingSegment &&
					PTSurvivalMagnitude( rawEmission ) > 0 ) {
					SetPTIGuidingDirectContribution( guidingSegment, PTGuidingPel( rawEmission ), emissionMiWeight );
				}
#endif
			} // else (not suppressed by SMS)
			}
		}

		// DL-467: an emission-only segment (a capped BSDF continuation)
		// contributes its emitter hit above and nothing else.
		if( capEmissionOnly ) {
			break;
		}

		// ============================================================
		// BSSRDF: Subsurface scattering via diffusion profile
		// ============================================================
		{
			ISubSurfaceDiffusionProfile* pProfile =
				ri.pMaterial ? ri.pMaterial->GetDiffusionProfile() : 0;

			// P2-d fix (review-p2b): under clay_lights the surface is
			// purely the clay Lambertian -- the authored material's
			// diffusion-profile transport must not run (it would leak
			// scattering parameters through, defeating the mode's
			// material-independence contract).  See SetClayOverride's doc.
			if( pProfile && pBRDF && !EffectivePathTracingClayOverride( rc, mClayOverride ) )
			{
				// Front-face gate uses the GEOMETRIC normal — "is the ray
				// hitting the outside of this surface" is a side-of-surface
				// question that PBRT 4e §10.1.1 explicitly assigns to the
				// geometric normal.  The original comment ("back-face hits
				// skip BSSRDF") would otherwise leak/kill subsurface energy
				// through bumpy regions where the shading normal flips
				// independently of the actual face orientation.
				const Vector3 wo = Vector3Ops::Normalize( -ri.geometric.ray.Dir() );
				// DL-70: against the TRUE, ray-INDEPENDENT geometric
				// normal.  A double-sided mesh reports a `vGeomNormal`
				// that opposes the ray at every hit, so this gate was an
				// unconditional PASS and a BACK-face (interior) hit was
				// admitted into BSSRDF entry sampling -- feeding
				// `BSSRDFSampling::SampleEntryPoint`, whose own DL-71
				// correction already works in TRUE-normal space, a
				// shading point on the wrong side of the surface.
				// `TrueGeomFacing` restores the agreement; it is a no-op
				// on single-sided meshes and analytic primitives.
				// Deliberately NOT a `HasTrueGeomSide()` SKIP: a hair hit
				// has no true side (DL-75), but rejecting it here would
				// silently remove subsurface scattering from hair, a
				// combination DL-75 left undefined-but-permitted and
				// `HairSSSEntryNormalTest` characterises as producing
				// well-defined output.  `TrueGeomFacing` is the identity
				// on a ray-derived normal, so hair keeps exactly its
				// pre-DL-70 behaviour here.
				//
				// DL-96 (CLOSED): this gate used to assume CLOSED-SOLID
				// semantics unconditionally -- "outside" is the single,
				// fixed, TRUE outward normal, so exactly one face of a
				// double-sided mesh admitted BSSRDF entry, silently
				// dropping SSS entry from an OPEN double-sided sheet's
				// (a leaf, a cloth card) second face, where both faces
				// are legitimate entry points.  `BSSRDFEntryFacing()`
				// keeps that closed-solid gate for a genuinely closed
				// solid (`!bOpenSheet`), and for an open sheet
				// (`bOpenSheet`, set by the geometry -- see its doc
				// comment) admits entry from whichever RAY-FACING side
				// the ray actually struck instead, so both faces enter.
				const Scalar cosInGeom = ri.geometric.BSSRDFEntryFacing( wo );
				if( cosInGeom > NEARZERO )
				{
					// Fresnel cosine uses the SHADING normal — the
					// transmission is a BSDF-coupled angular dependence
					// (PBRT 4e §11.4.2 sampling the BSSRDF).  Clamp away
					// from zero in case shading and geometric disagree
					// near grazing.
					// Fresnel cosine clamped via fabs+NEARZERO to a safe
					// positive value: Sw is symmetric in cos sign and
					// parameterised against the shading frame.  This
					// replaces a fallback-to-cosInGeom branch that produced
					// a discontinuous Ft when shading swung past horizon.
					const Scalar cosInShade = Vector3Ops::Dot( ri.geometric.vNormal, wo );
					const Scalar cosIn = r_max( fabs( cosInShade ), Scalar( NEARZERO ) );
					const Scalar Ft = Traits::is_nm
                        ? pProfile->FresnelTransmissionNM( cosIn, ri.geometric, PTTagNm( tag ) )
                        : pProfile->FresnelTransmission( cosIn, ri.geometric );

					if( Ft > NEARZERO )
					{
						IndependentSampler fallbackSampler( rc.random );
						ISampler& bssrdfSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;

						BSSRDFSampling::SampleResult bssrdf = BSSRDFSampling::SampleEntryPoint(
							ri.geometric, ri.pObject, ri.pMaterial, bssrdfSampler, PTTagNm( tag ),
							( ri.bMaterialFromMix && ri.pModifier != ri.pPreMixModifier ) ? ri.pModifier : 0 );

						if( bssrdf.valid )
						{
							const Value bssrdfWeight = PTBssrdfWeight<Tag>( bssrdf );
							const Value bssrdfWeightSpatial = PTBssrdfWeightSpatial<Tag>( bssrdf );

							RayIntersectionGeometric entryRI(
								EntryEvaluationRay( bssrdf.entryPoint, bssrdf.entryNormal ),
								rast );
							entryRI.bHit = true;
							entryRI.ptIntersection = bssrdf.entryPoint;
							entryRI.vNormal = bssrdf.entryNormal;
							entryRI.vGeomNormal = bssrdf.entryGeomNormal;
							entryRI.onb = bssrdf.entryONB;
							entryRI.derivatives = bssrdf.derivatives;
							entryRI.signals = bssrdf.signals;
							entryRI.txFootprint = bssrdf.txFootprint;
							entryRI.ptCoord = bssrdf.ptCoord;
							entryRI.ptCoord1 = bssrdf.ptCoord1;
							entryRI.bHasTexCoord1 = bssrdf.bHasTexCoord1;
							entryRI.ptObjIntersec = bssrdf.ptObjIntersec;
							entryRI.vColor = bssrdf.vColor;
							entryRI.bHasVertexColor = bssrdf.bHasVertexColor;
							entryRI.pmxWorldToObject = bssrdf.pmxWorldToObject;
							entryRI.pmxObjectToWorld = bssrdf.pmxObjectToWorld;
							entryRI.pCamera = bssrdf.pCamera;
							entryRI.pObjectInfo = bssrdf.pObjectInfo;
							// DL-49: the entry point sits in the same exterior
							// medium as the exit hit (the continuation below
							// carries the same IOR stack); the adapter's Fresnel
							// and Sw normalization read it from here.
							entryRI.ambientIOR = ri.geometric.ambientIOR;

							const Scalar eta = pProfile->GetIOR( entryRI );
							BSSRDFEntryBSDF entryBSDF( pProfile, eta );
							BSSRDFEntryMaterial entryMaterial;

							const unsigned int nextTranslucentBounces = translucentBounces + 1;
							const bool skipSSS =
								nextTranslucentBounces > (rc.pNativePTSubsurfaceBounceCap ?
                                    *rc.pNativePTSubsurfaceBounceCap : stabilityConfig.maxTranslucentBounce);

							if( !skipSSS )
							{
								SSSContainmentScope containment;
								// DL-408: the exit's contact (if any), found BEFORE the NEE
								// below -- an exit covered by a shadow-casting body at zero
								// distance has no visible light in its outward hemisphere
								// (review round 2: its offset point can lie past that body's
								// surface, e.g. 1e-6 below the inside floor of a closed room,
								// where shadow rays would see the outside).
								const IObject* pSSSExitObject = bssrdf.ExitObject( ri.pObject );
								const IObject* pContact = BSSRDFSampling::FindExitContact(
									*scene.GetObjects(), bssrdf, pSSSExitObject, bssrdf.scatteredRay.Dir() );
								const bool bContactCovered = BSSRDFSampling::ContactCovers( pContact );
								// NEE at BSSRDF entry point.  GUI render modes P2b
								// `indirect` (review-p2c P2-c fix): this is the
								// SSS analog of the surface NEE gate above --
								// mask it the same way (LOOP-LOCAL depth==0
								// only; still EVALUATED for RNG lockstep).
								// Previously ungated, so a directly-lit
								// translucent surface (skin, wax, marble) kept
								// showing its direct SSS glow under `indirect`.
								if( pLS )
								{
									// DL-72 P2-3: this arm's own result is scaled by
									// `bssrdfWeightSpatial` on the next line, so the
									// INTEGRAND it must train the optimal-MIS moment
									// with carries that factor -- exactly as its MIS
									// partner, the exit continuation below, now does
									// (PTBssrdfTrainedBsdfTimesCos).  Training-only;
									// `directSSS` itself is unchanged.
									//
									// DL-185: `castRRCompensation_` folds in only at
									// `depth == startDepth` -- the exact vertex CastRay
									// handed off to this call, if this call is itself a
									// re-entry through RayCaster::CastRay.  Deeper
									// iterations of THIS loop are the integrator's own
									// internal continuations, never re-wrapped by
									// RayCaster's cast-level RR, so they must not be
									// scaled by it.
									Value directSSS = PTEvaluateDirectLighting<Tag>(
										pLS, entryRI, entryBSDF, &entryMaterial, caster,
										// DL-416: the exit shadow leg starts in the live exterior medium.
										bssrdfSampler, ri.pObject, pCurrentMedium, false, pMediumObject, tag,
										0, 0, ( bContactCovered ? Scalar( 0 ) : PTSurvivalMagnitude( bssrdfWeightSpatial ) ) *
											( depth == startDepth ? castRRCompensation_ : Scalar( 1.0 ) ),
										// DL-292: the SAME stack the continuation below
										// carries (its next hit Advances from this top, so
										// the NEE segment must be priced from it too).
										&iorStack );
									Value sssDirectContrib = throughput * bssrdfWeightSpatial * directSSS;
									if( bContactCovered ) {
										sssDirectContrib = Traits::zero();	// DL-408: evaluated for sampler lockstep, occluded
									}
									sssDirectContrib = ClampContribution( sssDirectContrib,
										stabilityConfig.directClamp );
									if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
										result = result + sssDirectContrib;
										if( pLS->GetPositionalLightCount()>0 &&
											PTPositiveMagnitude(sssDirectContrib)>0.0 ) {
											mSSSOrdinaryDirectContributionObserved.store(
												true,std::memory_order_relaxed);
										}
									} else if( pDirectResult ) {
										*pDirectResult = *pDirectResult + sssDirectContrib;
									}
								}

								// BSSRDF continuation via CastRay sub-path
								{
									Value sssThroughput = bssrdfWeight;

									// DL-72 (round 3, this pass): pair every Accumulate
									// (inside RayCasterEnvEscapeMISWeight, if this
									// continuation happens to escape to the global env
									// map) with one AccumulateCount here, at the SAME
									// "sample attempt" granularity the main surface
									// continuation uses -- BEFORE Russian roulette, so
									// a subsequently RR-killed attempt is still counted
									// (OptimalMISAccumulator.h's AccumulateCount doc:
									// "regardless of whether the sample contributed
									// non-zero radiance").  Round 2 removed this call
									// because the paired moment was wrong-shaped; round
									// 3 derives the correct one below and reinstates it.
									// Round-2 review (P2-2): dropped the
									// `PTSurvivalMagnitude(sssThroughput) > NEARZERO` gate --
									// it excluded a zero-throughput BSSRDF exit attempt from
									// the count, the same undercounting pattern fixed at the
									// main surface continuation's `!skipContinuation` gate.
									// A zero-throughput attempt gets no matching
									// `Accumulate()` either way, so counting it here is a
									// correctly COUNTED ZERO, not a phantom sample.
									if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
									{
										const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->AccumulateCount(
											rast.x, rast.y, kTechniqueBSDF );
									}

									const PathTransportUtilities::RussianRouletteResult rr =
										PathTransportUtilities::EvaluateRussianRoulette(
											depth, rrMinDepth, rrThreshold,
											importance * PTSurvivalMagnitude( sssThroughput ),
											importance, bssrdfSampler.Get1D() );
									if( !rr.terminate )
									{
										if( rr.survivalProb < 1.0 ) {
											sssThroughput = PTDivByScalar( sssThroughput, rr.survivalProb );
										}

										Value cthis = Traits::zero();
										Ray continuationRay = bssrdf.scatteredRay;
										continuationRay.Advance( 1e-8 );

										IRayCaster::RAY_STATE rs2;
										// DL-408: an exit on a face shared with a
										// touching body meets that body at zero
										// distance -- a contact launch, cast against
										// it alone from behind the shared face.
										{
											if( pContact ) {
												rs2.contactPoint = bssrdf.boundaryPoint;
												rs2.pContactTarget = pContact;
												rs2.pContactSource = pSSSExitObject;
											}
										}
										rs2.depth = depth + 2;
										rs2.considerEmission = true;
										rs2.importance = importance * PTSurvivalMagnitude( sssThroughput );
										rs2.bsdfPdf = bssrdf.cosinePdf;
										// DL-74: the BSSRDF exit is sampled from its own
										// cosine density with no guiding anywhere in the
										// path, so the sampling density and the MIS-partner
										// density coincide.
										rs2.bsdfMisPdf = bssrdf.cosinePdf;
										// DL-633: the entry point's light sampling above excluded
										// this object, and an emitter the exit ray reaches is
										// weighted by the light-table rule whichever op shades it.
										rs2.pNEESelfObject = ri.pObject;
										rs2.emitterHitFollowsLightTable = true;
										rs2.type = IRayCaster::RAY_STATE::eRayDiffuse;
										rs2.diffuseBounces = diffuseBounces;
										rs2.glossyBounces = glossyBounces;
										rs2.transmissionBounces = transmissionBounces;
										rs2.translucentBounces = nextTranslucentBounces;
										rs2.glossyFilterWidth = glossyFilterWidth;
										// BSSRDF emerges as a diffuse scatter at a
										// non-specular point -- but NOT an SMS
										// anchor: SMS is evaluated only in PART 2 at
										// a vertex with a BSDF, never at a BSSRDF
										// exit, so a chain the continuation starts
										// (exit -> glass -> light) has no SMS
										// estimate and must keep its emitter hit
										// (DL-295 review round 2; this used to pass
										// `true`, i.e. "SMS already covered it").
										rs2.smsPassedThroughSpecular = false;
										rs2.smsHadNonSpecularShading = false;
										// DL-72 / DL-84 (round 4): the FULL vertex-local
										// integrand of this exit sample, `weight *
										// cosinePdf` -- see PTBssrdfTrainedBsdfTimesCos's
										// derivation above.  Round 3 trained `Sw*cos`,
										// which is the same quantity with the
										// area-measure `weightSpatial` dropped; the
										// accumulator's moment is of the INTEGRAND, so
										// that scaled this site's moments arbitrarily.
										// Paired with the AccumulateCount call above,
										// with rs2.bsdfPdf = bssrdf.cosinePdf (unchanged)
										// as the matching density, and with the same
										// `weightSpatial` scale now given to the NEE arm
										// at this vertex (its `neeTrainingScale`
										// argument, a few lines above).
										//
										// ROUND 7: `sssThroughput`, not the pre-roulette
										// `bssrdfWeight`.  The `AccumulateCount` above
										// sits BEFORE Russian roulette, so the moment
										// paired with it has to be the AS-CARRIED one --
										// the realized `E_pre/q` rather than `q*E_pre`.
										// `sssThroughput` IS `bssrdfWeight` until the
										// roulette divides it by `rr.survivalProb` a few
										// lines above, so this is a no-op whenever the
										// roulette did not fire.  Derivation at the
										// ordinary surface continuation's
										// `bsdfTimesCosVal`.
										rs2.bsdfTimesCos = PTRayStateBsdfTimesCos(
											PTBssrdfTrainedBsdfTimesCos( sssThroughput, bssrdf.cosinePdf ) );

										RecordSSSContainedChildLaunch();
										SMSReferenceRadianceScope referenceReturn(rc);
										PTCastRay<Tag>( caster, rc, rast, continuationRay,
											cthis, rs2, pRadianceMap, iorStack, tag );

										Value indirect = sssThroughput * cthis;
										// Shader dispatch returns combined radiance. Protect the whole
										// return if it includes unclamped reference A; ordinary-only
										// and HWSS legacy returns retain the historical clamp.
										if( ( depth > 0 || volumeBounces > 0 ) && !referenceReturn.HasReferenceRadiance() ) {
											indirect = ClampContribution( indirect,
												stabilityConfig.indirectClamp );
										}
										result = result + throughput * indirect;
									}
								}
							}
						}
					}
				}
			}
		}

		// ============================================================
		// Random-walk subsurface scattering
		// ============================================================
		{
			const RandomWalkSSSParams* pRWParams =
				ri.pMaterial ? ri.pMaterial->GetRandomWalkSSSParams() : 0;

            // Prefer wavelength parameters; RGB is a fallback for constant models.
			[[maybe_unused]] RandomWalkSSSParams rwParamsNM;
			if constexpr ( Traits::is_nm ) {
				if( ri.pMaterial &&
					ri.pMaterial->GetRandomWalkSSSParamsNM( tag.nm, rwParamsNM ) ) {
					pRWParams = &rwParamsNM;
				}
			}

			// P2-d fix (review-p2b): same clay-independence rule as the
			// diffusion-profile branch above -- random-walk SSS must not
			// run under clay_lights either.
			if( pRWParams && pBRDF && !EffectivePathTracingClayOverride( rc, mClayOverride ) )
			{
				// Front-face gate uses GEOMETRIC normal; the Fresnel
				// cosine uses SHADING.  See the BSSRDF site above for
				// the rationale.
				const Vector3 wo = Vector3Ops::Normalize( -ri.geometric.ray.Dir() );
				// DL-414: certified containment decides the arrival side
				// independently of mesh winding. Open sheets keep their face rule.
				const Scalar cosInGeom = RandomWalkSSS::EntryFacing( ri.geometric, ri.pObject, wo );
				if( cosInGeom > NEARZERO )
				{
					// Fresnel cosine clamped via fabs+NEARZERO to a safe
					// positive value: Sw is symmetric in cos sign and
					// parameterised against the shading frame.  This
					// replaces a fallback-to-cosInGeom branch that produced
					// a discontinuous Ft when shading swung past horizon.
					const Scalar cosInShade = Vector3Ops::Dot( ri.geometric.vNormal, wo );
					const Scalar cosIn = r_max( fabs( cosInShade ), Scalar( NEARZERO ) );
					// DL-49: the RELATIVE index -- the material over the
					// exterior the ray arrived through (`ambientIOR`, the
					// IOR-stack top), the same interface the SPF's reflection
					// and RandomWalkSSS's refraction use.  DL-306: the exact
					// dielectric law, so this transmission and the SPF's
					// reflection sum to 1.
					const Scalar Ft = BSSRDFSampling::BoundaryTransmission( cosIn,
						pRWParams->ior, BSSRDFSampling::ExteriorIOR( ri.geometric ) );

					if( Ft > NEARZERO )
					{
						IndependentSampler walkSampler( rc.random );
						IndependentSampler fallbackSampler( rc.random );
						ISampler& bssrdfSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;
						ISampler& rwSampler = bssrdfSampler.HasFixedDimensionBudget()
							? static_cast<ISampler&>(walkSampler) : bssrdfSampler;

						BSSRDFSampling::SampleResult bssrdf = RandomWalkSSS::SampleExit(
							ri.geometric, ri.pObject,
							pRWParams->sigma_a, pRWParams->sigma_s, pRWParams->sigma_t,
							pRWParams->g, pRWParams->ior, pRWParams->maxBounces,
							rwSampler, PTTagNm( tag ), pRWParams->maxDepth,
							ri.pMaterial, ( ri.bMaterialFromMix && ri.pModifier != ri.pPreMixModifier ) ? ri.pModifier : 0 );

						if( bssrdf.valid )
						{
							const Scalar bf = pRWParams->boundaryFilter;
							const Value bssrdfWeight = PTBssrdfWeight<Tag>( bssrdf ) * Ft * bf;
							const Value bssrdfWeightSpatial = PTBssrdfWeightSpatial<Tag>( bssrdf ) * Ft * bf;

							RayIntersectionGeometric entryRI(
								EntryEvaluationRay( bssrdf.entryPoint, bssrdf.entryNormal ),
								rast );
							entryRI.bHit = true;
							entryRI.ptIntersection = bssrdf.entryPoint;
							entryRI.vNormal = bssrdf.entryNormal;
							entryRI.vGeomNormal = bssrdf.entryGeomNormal;
							entryRI.onb = bssrdf.entryONB;
							entryRI.derivatives = bssrdf.derivatives;
							entryRI.signals = bssrdf.signals;
							entryRI.txFootprint = bssrdf.txFootprint;
							entryRI.ptCoord = bssrdf.ptCoord;
							entryRI.ptCoord1 = bssrdf.ptCoord1;
							entryRI.bHasTexCoord1 = bssrdf.bHasTexCoord1;
							entryRI.ptObjIntersec = bssrdf.ptObjIntersec;
							entryRI.vColor = bssrdf.vColor;
							entryRI.bHasVertexColor = bssrdf.bHasVertexColor;
							entryRI.pmxWorldToObject = bssrdf.pmxWorldToObject;
							entryRI.pmxObjectToWorld = bssrdf.pmxObjectToWorld;
							entryRI.pCamera = bssrdf.pCamera;
							entryRI.pObjectInfo = bssrdf.pObjectInfo;
							// DL-49: exterior index of the exit hit; the adapter
							// prices Sw for ior / ambientIOR.
							entryRI.ambientIOR = ri.geometric.ambientIOR;

							// DL-370: the exit body's index -- a walk that crossed
							// into a touching neighbour leaves through it.
							RandomWalkEntryBSDF entryBSDF( bssrdf.ExitIOR( pRWParams->ior ) );
							BSSRDFEntryMaterial entryMaterial;

							const unsigned int nextTranslucentBounces = translucentBounces + 1;
							const bool skipSSS =
								nextTranslucentBounces > (rc.pNativePTSubsurfaceBounceCap ?
                                    *rc.pNativePTSubsurfaceBounceCap : stabilityConfig.maxTranslucentBounce);

							if( !skipSSS )
							{
								SSSContainmentScope containment;
								// DL-408: the exit's contact (if any), found BEFORE the NEE
								// below -- an exit covered by a shadow-casting body at zero
								// distance has no visible light in its outward hemisphere
								// (review round 2: its offset point can lie past that body's
								// surface, e.g. 1e-6 below the inside floor of a closed room,
								// where shadow rays would see the outside).
								const IObject* pSSSExitObject = bssrdf.ExitObject( ri.pObject );
								const IObject* pContact = BSSRDFSampling::FindExitContact(
									*scene.GetObjects(), bssrdf, pSSSExitObject, bssrdf.scatteredRay.Dir() );
								const bool bContactCovered = BSSRDFSampling::ContactCovers( pContact );
								// GUI render modes P2b `indirect` (review-p2c
								// P2-c fix): same SSS-analog-of-surface-NEE
								// gate as the diffusion-profile site above.
								if( pLS )
								{
									// DL-72 P2-3: this arm's own result is scaled by
									// `bssrdfWeightSpatial` on the next line, so the
									// INTEGRAND it must train the optimal-MIS moment
									// with carries that factor -- exactly as its MIS
									// partner, the exit continuation below, now does
									// (PTBssrdfTrainedBsdfTimesCos).  Training-only;
									// `directSSS` itself is unchanged.
									//
									// DL-185: `castRRCompensation_` folds in only at
									// `depth == startDepth` -- the exact vertex CastRay
									// handed off to this call, if this call is itself a
									// re-entry through RayCaster::CastRay.  Deeper
									// iterations of THIS loop are the integrator's own
									// internal continuations, never re-wrapped by
									// RayCaster's cast-level RR, so they must not be
									// scaled by it.
									Value directSSS = PTEvaluateDirectLighting<Tag>(
										pLS, entryRI, entryBSDF, &entryMaterial, caster,
										// DL-416: mirror the ordinary surface NEE medium binding.
										bssrdfSampler, bssrdf.ExitObject( ri.pObject ), pCurrentMedium, false, pMediumObject, tag,
										0, 0, ( bContactCovered ? Scalar( 0 ) : PTSurvivalMagnitude( bssrdfWeightSpatial ) ) *
											( depth == startDepth ? castRRCompensation_ : Scalar( 1.0 ) ),
										// DL-292: the SAME stack the continuation below
										// carries (its next hit Advances from this top, so
										// the NEE segment must be priced from it too).
										&iorStack );
									Value sssDirectContrib = throughput * bssrdfWeightSpatial * directSSS;
									if( bContactCovered ) {
										sssDirectContrib = Traits::zero();	// DL-408: evaluated for sampler lockstep, occluded
									}
									sssDirectContrib = ClampContribution( sssDirectContrib,
										stabilityConfig.directClamp );
									if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
										result = result + sssDirectContrib;
										if( pLS->GetPositionalLightCount()>0 &&
											PTPositiveMagnitude(sssDirectContrib)>0.0 ) {
											mSSSOrdinaryDirectContributionObserved.store(
												true,std::memory_order_relaxed);
										}
									} else if( pDirectResult ) {
										*pDirectResult = *pDirectResult + sssDirectContrib;
									}
								}

								// BSSRDF continuation via CastRay sub-path
								{
									Value sssThroughput = bssrdfWeight;

									// DL-72 (round 3, this pass): pair every Accumulate
									// (inside RayCasterEnvEscapeMISWeight, if this
									// continuation happens to escape to the global env
									// map) with one AccumulateCount here, at the SAME
									// "sample attempt" granularity the main surface
									// continuation uses -- BEFORE Russian roulette, so
									// a subsequently RR-killed attempt is still counted
									// (OptimalMISAccumulator.h's AccumulateCount doc:
									// "regardless of whether the sample contributed
									// non-zero radiance").  Round 2 removed this call
									// because the paired moment was wrong-shaped; round
									// 3 derives the correct one below and reinstates it.
									// Round-2 review (P2-2): dropped the
									// `PTSurvivalMagnitude(sssThroughput) > NEARZERO` gate --
									// it excluded a zero-throughput BSSRDF exit attempt from
									// the count, the same undercounting pattern fixed at the
									// main surface continuation's `!skipContinuation` gate.
									// A zero-throughput attempt gets no matching
									// `Accumulate()` either way, so counting it here is a
									// correctly COUNTED ZERO, not a phantom sample.
									if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
									{
										const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->AccumulateCount(
											rast.x, rast.y, kTechniqueBSDF );
									}

									const PathTransportUtilities::RussianRouletteResult rr =
										PathTransportUtilities::EvaluateRussianRoulette(
											depth, rrMinDepth, rrThreshold,
											importance * PTSurvivalMagnitude( sssThroughput ),
											importance, bssrdfSampler.Get1D() );
									if( !rr.terminate )
									{
										if( rr.survivalProb < 1.0 ) {
											sssThroughput = PTDivByScalar( sssThroughput, rr.survivalProb );
										}

										Value cthis = Traits::zero();
										Ray continuationRay = bssrdf.scatteredRay;
										continuationRay.Advance( 1e-8 );

										IRayCaster::RAY_STATE rs2;
										// DL-408: an exit on a face shared with a
										// touching body meets that body at zero
										// distance -- a contact launch, cast against
										// it alone from behind the shared face.
										{
											if( pContact ) {
												rs2.contactPoint = bssrdf.boundaryPoint;
												rs2.pContactTarget = pContact;
												rs2.pContactSource = pSSSExitObject;
											}
										}
										rs2.depth = depth + 2;
										rs2.considerEmission = true;
										rs2.importance = importance * PTSurvivalMagnitude( sssThroughput );
										rs2.bsdfPdf = bssrdf.cosinePdf;
										// DL-74: the BSSRDF exit is sampled from its own
										// cosine density with no guiding anywhere in the
										// path, so the sampling density and the MIS-partner
										// density coincide.
										rs2.bsdfMisPdf = bssrdf.cosinePdf;
										// DL-633: the entry point's light sampling above excluded
										// the walk's EXIT object (after a DL-370 crossing, a
										// touching neighbour, not `ri.pObject`), and an emitter
										// the exit ray reaches is weighted by the light-table
										// rule whichever op shades it.
										rs2.pNEESelfObject = pSSSExitObject;
										rs2.emitterHitFollowsLightTable = true;
										rs2.type = IRayCaster::RAY_STATE::eRayDiffuse;
										rs2.diffuseBounces = diffuseBounces;
										rs2.glossyBounces = glossyBounces;
										rs2.transmissionBounces = transmissionBounces;
										rs2.translucentBounces = nextTranslucentBounces;
										rs2.glossyFilterWidth = glossyFilterWidth;
										// BSSRDF emerges as a diffuse scatter at a
										// non-specular point -- but NOT an SMS
										// anchor: SMS is evaluated only in PART 2 at
										// a vertex with a BSDF, never at a BSSRDF
										// exit, so a chain the continuation starts
										// (exit -> glass -> light) has no SMS
										// estimate and must keep its emitter hit
										// (DL-295 review round 2; this used to pass
										// `true`, i.e. "SMS already covered it").
										rs2.smsPassedThroughSpecular = false;
										rs2.smsHadNonSpecularShading = false;
										// DL-72 / DL-84 (round 4): the FULL vertex-local
										// integrand of this exit sample, `weight *
										// cosinePdf` -- see PTBssrdfTrainedBsdfTimesCos's
										// derivation above.  Round 3 trained `Sw*cos`,
										// which is the same quantity with the
										// area-measure `weightSpatial` dropped; the
										// accumulator's moment is of the INTEGRAND, so
										// that scaled this site's moments arbitrarily.
										// Paired with the AccumulateCount call above,
										// with rs2.bsdfPdf = bssrdf.cosinePdf (unchanged)
										// as the matching density, and with the same
										// `weightSpatial` scale now given to the NEE arm
										// at this vertex (its `neeTrainingScale`
										// argument, a few lines above).
										//
										// ROUND 7: `sssThroughput`, not the pre-roulette
										// `bssrdfWeight`.  The `AccumulateCount` above
										// sits BEFORE Russian roulette, so the moment
										// paired with it has to be the AS-CARRIED one --
										// the realized `E_pre/q` rather than `q*E_pre`.
										// `sssThroughput` IS `bssrdfWeight` until the
										// roulette divides it by `rr.survivalProb` a few
										// lines above, so this is a no-op whenever the
										// roulette did not fire.  Derivation at the
										// ordinary surface continuation's
										// `bsdfTimesCosVal`.
										rs2.bsdfTimesCos = PTRayStateBsdfTimesCos(
											PTBssrdfTrainedBsdfTimesCos( sssThroughput, bssrdf.cosinePdf ) );

										RecordSSSContainedChildLaunch();
										SMSReferenceRadianceScope referenceReturn(rc);
										PTCastRay<Tag>( caster, rc, rast, continuationRay,
											cthis, rs2, pRadianceMap, iorStack, tag );

										Value indirect = sssThroughput * cthis;
										// Shader dispatch returns combined radiance. Protect the whole
										// return if it includes unclamped reference A; ordinary-only
										// and HWSS legacy returns retain the historical clamp.
										if( ( depth > 0 || volumeBounces > 0 ) && !referenceReturn.HasReferenceRadiance() ) {
											indirect = ClampContribution( indirect,
												stabilityConfig.indirectClamp );
										}
										result = result + throughput * indirect;
									}
								}
							}
						}
					}
				}
			}
		}

		// ============================================================
		// P7 Nonlocal HyLIoS spatial skin transport (iterative, zero recursion)
		//   1. First-surface external reflection NEE (`K_r`) with MIS against
		//      the reflection continuation branch `q_B(event=R, w_L | x, w_o)`.
		//   2. Conditional subsurface-exit transmission NEE (`K_t`) at each
		//      valid interior outer-boundary encounter before the R/T branch,
		//      with MIS against `q_B(event=T, w_L | P_exit, w_int)`.
		//   3. Single iterative continuation ray (no recursive PTCastRay).
		// ============================================================
		if constexpr ( Traits::is_nm )
		{
			if( ri.pMaterial && ri.pMaterial->IsHyperspectralSkin() &&
				!EffectivePathTracingClayOverride( rc, mClayOverride ) )
			{
				const HyLIoSSkinMaterial* pHyLIoS = dynamic_cast<const HyLIoSSkinMaterial*>( ri.pMaterial );
				if( pHyLIoS && pHyLIoS->IsNonlocalSkin() )
				{
					// Stack-local BSDF+Material adapter for `K_r` (first-surface reflection NEE)
					// and `K_t` (conditional interior-exit transmission NEE).
					struct HyLIoSBoundaryNEEAdapter final : public IBSDF, public IMaterial
					{
						Vector3 T, B, N, Ng;
						RISE::HyLIoS::SlabVector woLocal;
						RISE::HyLIoS::HyLIoSReciprocalBoundary boundary;
						bool isReflection;

						HyLIoSBoundaryNEEAdapter(
							const Vector3& T_, const Vector3& B_, const Vector3& N_, const Vector3& Ng_,
							const RISE::HyLIoS::SlabVector& wo_,
							const double alpha_, const double etaExt_, const double etaInt_,
							const bool isRefl_
							) :
						  T( T_ ), B( B_ ), N( N_ ), Ng( Ng_ ),
						  woLocal( wo_ ),
						  boundary( alpha_, etaExt_, etaInt_ ),
						  isReflection( isRefl_ ) {}

						void addref() const override {}
						bool release() const override { return false; }
						unsigned int refcount() const override { return 1; }

						RISEPel value( const Vector3&, const RayIntersectionGeometric& ) const override { return RISEPel( 0, 0, 0 ); }
						Scalar valueNM( const Vector3& vLightIn, const RayIntersectionGeometric&, const Scalar ) const override
						{
							const Vector3 wiW = Vector3Ops::Normalize( vLightIn );
							if( Vector3Ops::Dot( wiW, N ) <= Scalar( 0 ) || Vector3Ops::Dot( wiW, Ng ) <= Scalar( 0 ) ) {
								return Scalar( 0 );
							}
							const RISE::HyLIoS::SlabVector wiL{
								static_cast<double>( Vector3Ops::Dot( wiW, T ) ),
								static_cast<double>( Vector3Ops::Dot( wiW, B ) ),
								static_cast<double>( Vector3Ops::Dot( wiW, N ) )
							};
							return Scalar( isReflection
								? boundary.EvalReflection( wiL, woLocal )
								: boundary.EvalTransmission( wiL, woLocal ) );
						}

						IBSDF* GetBSDF() const override { return const_cast<HyLIoSBoundaryNEEAdapter*>( this ); }
						ISPF* GetSPF() const override { return 0; }
						IEmitter* GetEmitter() const override { return 0; }
						Scalar PdfNM( const Vector3& wiW, const RayIntersectionGeometric&, const Scalar, const IORStack& ) const override
						{
							const Vector3 wiNorm = Vector3Ops::Normalize( wiW );
							if( Vector3Ops::Dot( wiNorm, N ) <= Scalar( 0 ) || Vector3Ops::Dot( wiNorm, Ng ) <= Scalar( 0 ) ) {
								return Scalar( 0 );
							}
							const RISE::HyLIoS::SlabVector wiL{
								static_cast<double>( Vector3Ops::Dot( wiNorm, T ) ),
								static_cast<double>( Vector3Ops::Dot( wiNorm, B ) ),
								static_cast<double>( Vector3Ops::Dot( wiNorm, N ) )
							};
							return Scalar( isReflection
								? boundary.PdfReflectionBranch( wiL, woLocal )
								: boundary.PdfTransmissionBranch( wiL, woLocal ) );
						}
					};

					// 1. Shared stochastic wavelength-node selection & first-surface external
					//    reflection NEE (`K_r`) at entry hit.  Both `K_r` NEE and `SampleNonlocalNM`
					//    use the exact same wavelength node so Fresnel/GGX MIS is consistent (P2-2).
					std::size_t sharedNodeIdx = 0;
					double bAlpha = 0.0, bEtaExt = 1.0, bEtaSC = 1.4;
					const bool hasSharedNode = pHyLIoS->SelectNonlocalWavelengthNodeNM(
						ri.geometric, tag.nm, static_cast<double>( sampler.Get1D() ),
						sharedNodeIdx, bAlpha, bEtaExt, bEtaSC );
					if( pLS && hasSharedNode && bAlpha > 0.0 )
					{
						Vector3 eN = Vector3Ops::Normalize( ri.geometric.vNormal );
						Vector3 eNg = Vector3Ops::Normalize( ri.geometric.vGeomNormal );
						const Vector3 woW = Vector3Ops::Normalize( -ri.geometric.ray.Dir() );
						if( Vector3Ops::Dot( eN, woW ) < Scalar( 0 ) ) eN = -eN;
						if( Vector3Ops::Dot( eNg, woW ) < Scalar( 0 ) ) eNg = -eNg;
						Vector3 refAxis = ( fabs( eN.z ) < Scalar( 0.9 ) ) ? Vector3( 0, 0, 1 ) : Vector3( 1, 0, 0 );
						const Vector3 eT = Vector3Ops::Normalize( Vector3Ops::Cross( refAxis, eN ) );
						const Vector3 eB = Vector3Ops::Normalize( Vector3Ops::Cross( eN, eT ) );
						const RISE::HyLIoS::SlabVector woL{
							static_cast<double>( Vector3Ops::Dot( woW, eT ) ),
							static_cast<double>( Vector3Ops::Dot( woW, eB ) ),
							static_cast<double>( Vector3Ops::Dot( woW, eN ) )
						};
						if( woL.z > 0.0 ) {
							HyLIoSBoundaryNEEAdapter krAdapter( eT, eB, eN, eNg, woL, bAlpha, bEtaExt, bEtaSC, true );
							const Scalar directKr = PTEvaluateDirectLighting<NMTag>(
								pLS, ri.geometric, krAdapter, &krAdapter, caster, sampler,
								ri.pObject, pCurrentMedium, false, pMediumObject, tag,
								0, &iorStack, Scalar( 1 ), &iorStack, false, &iorStack );
							Scalar krContrib = ClampContribution( throughput * directKr, stabilityConfig.directClamp );
							if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
								result = result + krContrib;
							} else if( pDirectResult ) {
								*pDirectResult = *pDirectResult + krContrib;
							}
						}
					}

					// 2. Resumable nonlocal walk with conditional `K_t` NEE at every valid
					//    interior outer-boundary encounter (before the Fresnel R/T branch).
					auto onExitEncounter = [&]( const HyLIoSExitBoundaryEncounter& enc ) {
						if( !pLS || !( enc.boundaryRoughness > 0.0 ) || !( enc.interiorWeight > 0.0 ) ) {
							return;
						}
						RayIntersectionGeometric exitRI(
							Ray( Point3Ops::mkPoint3( enc.exitPos, enc.exitNormal * Scalar( 1e-4 ) ), -enc.exitNormal ),
							rast );
						exitRI.bHit = true;
						exitRI.ptIntersection = enc.exitPos;
						exitRI.vNormal = enc.exitNormal;
						exitRI.vGeomNormal = enc.exitNormal;
						exitRI.onb.CreateFromW( enc.exitNormal );

						HyLIoSBoundaryNEEAdapter ktAdapter(
							enc.exitTangent, enc.exitBitangent, enc.exitNormal, enc.exitNormal,
							enc.interiorWoLocal, enc.boundaryRoughness, enc.etaExt, enc.etaSC, false );
						const Scalar directKt = PTEvaluateDirectLighting<NMTag>(
							pLS, exitRI, ktAdapter, &ktAdapter, caster, sampler,
							ri.pObject, pCurrentMedium, false, pMediumObject, tag,
							0, &iorStack, Scalar( enc.interiorWeight ), &iorStack, false, &iorStack );
						Scalar ktContrib = ClampContribution(
							throughput * Scalar( enc.interiorWeight ) * directKt,
							stabilityConfig.directClamp );
						if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
							result = result + ktContrib;
						} else if( pDirectResult ) {
							*pDirectResult = *pDirectResult + ktContrib;
						}
					};

					// 3. Single iterative continuation ray (reusing `sharedNodeIdx` and
					//    validating/snapping candidate exits against `ri.pObject`).
					HyLIoSNonlocalSample nl;
					if( !pHyLIoS->SampleNonlocalNM(
							ri.geometric, tag.nm, sampler, nl, onExitEncounter,
							hasSharedNode ? &sharedNodeIdx : nullptr,
							ri.pObject ) || !nl.escaped )
					{
						break;
					}
					if( !( nl.throughput > Scalar( 0 ) ) || !std::isfinite( static_cast<double>( nl.throughput ) ) ) {
						break;
					}

					throughput = throughput * nl.throughput;
					importance = importance * nl.throughput;

					const Point3 nextOrigin = Point3Ops::mkPoint3(
						nl.exitPos, nl.exitNormal * Scalar( 1e-4 ) );
					currentRay.Set( nextOrigin, nl.exitDir );
					depth = depth + 1;
					bsdfPdf = nl.isDelta ? Scalar( 0 ) : nl.pdf;
					bsdfMisPdf = bsdfPdf;
					pNEESelfObject = ri.pObject;
					bsdfTimesCos = Traits::zero();
					considerEmission = true;
					smsGuardedEmission = false;
					rayType = nl.isExternalReflection
						? IRayCaster::RAY_STATE::eRaySpecular
						: IRayCaster::RAY_STATE::eRayDiffuse;
					if( nl.isExternalReflection ) {
						glossyBounces = glossyBounces + 1;
					} else {
						diffuseBounces = diffuseBounces + 1;
					}
					bPassedThroughSpecular = nl.isDelta;
					lastScatterWasCameraDirect = ( depth == 0 && volumeBounces == 0 && !nl.isDelta );
					bHadNonSpecularShading = false;
					bSMSChainUncovered = false;
					if( smsChain ) {
						smsChain->Invalidate();
					}
					activeVolumeSegmentState = VolumeEmissionSegmentState();
					continue;
				}
			}
		}

		// ============================================================
		// Specular surfaces (no BSDF — use SPF)
		// ============================================================
		if( !pBRDF && !surfaceClosureActive )
		{
			// GUI render modes P2b `clay_lights`: dead under clay_lights in
			// practice (pBRDF is never null there -- see the acquisition
			// above), kept substituted for consistency in case a future
			// caller reaches this branch some other way.
			const ISPF* pSPF = EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClaySPF :
				( ri.pMaterial ? ri.pMaterial->GetSPF() : 0 );
			if( !pSPF ) {
				if constexpr ( Traits::supports_aov ) {
					if( pAOV && !pAOV->valid && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
						EvaluateMaterialAOVGuides( ri, ri.geometric,
							EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
							pAOV->albedo, pAOV->normal );
						pAOV->valid = true;
					}
				}
				break;
			}

			ScatteredRayContainer scattered;
			{
				RISE_PROFILE_PHASE(BSDFScatter);
				RISE_PROFILE_INC(nBSDFScatterCalls);
				PTScatter<Tag>( pSPF, ri.geometric, sampler, scattered, iorStack, tag );
			}

			if( scattered.Count() == 0 ) {
				break;
			}

			// Stochastic single-lobe selection (no path-tree branching at
			// multi-lobe delta vertices).  Branching was excised in 2026-05;
			// matches PBRT/Mitsuba/Arnold/Cycles X.  Pel selects with RGB-max
			// weights (bNM=false), NM with spectral weights (bNM=true) via
			// PTRandomlySelect and its returned probability, so the selection and
			// the selectProb compensation stay in the same domain.  The Pel
			// multi-lobe and single-lobe branches are unified here: for a
			// single lobe selectProb stays 1.0 and the `* (1/selectProb)`
			// factor is an exact multiply by 1.0.
			{
				const Scalar xi = sampler.Get1D();
				Scalar selectProb;
				const ScatteredRay* pS = PTRandomlySelect<Tag>( scattered, xi, &selectProb );
				if( !pS ) {
					break;
				}

				// Every positive selected probability contributes; a small q is not extinction.
				if( selectProb <= 0 ) {
					break;
				}

				IRayCaster::RAY_STATE rs2 = rs;
				rs2.depth = depth + 1;
				// Russian roulette / importance must track the throughput it
				// is predicting, eta^2 included -- an eye ray entering water
				// really does carry 1/n^2 less, and a stale importance only
				// makes RR less efficient, never wrong.
				rs2.importance = importance
					* PTSurvivalMagnitude( PTScatterKray<Tag>( *pS ) )
					* RadianceEtaScale( iorStack, pS->ior_stack ) / selectProb;
				rs2.bsdfPdf = pS->isDelta ? 0 : pS->pdf;
				// DL-74 / DL-103: this is the no-BRDF (SPF-only)
				// continuation, and guiding never runs on it.
				//
				// It does NOT need DL-103's aggregate partner, and the
				// reason is checkable rather than a claim about NEE:
				// `rs2.bsdfPdf` is ALWAYS 0 here, so there is no per-lobe
				// density for an aggregate to disagree with.  Exactly two
				// families reach this branch (`IMaterial::GetBSDF()` null):
				//   * `DielectricMaterial` / `PerfectReflectorMaterial` /
				//     `PerfectRefractorMaterial` -- every lobe they emit
				//     sets `isDelta = true` (DielectricSPF's `scattering`
				//     /HG-warped transmission included), so the line above
				//     stores 0.
				//   * `BioSpecSkinMaterial` / `GenericHumanTissueMaterial`
				//     -- their lobes are non-delta but never assign `.pdf`
				//     at all, so it keeps `ScatteredRay()`'s 0; their
				//     `ISPF::Pdf` is likewise the base-class 0, so the
				//     aggregate would be 0 too.
				// Should a future SPF reach here with a real non-delta
				// density, this line needs PART 3's treatment.
				rs2.bsdfMisPdf = rs2.bsdfPdf;
				rs2.type = PathTracingRayType( *pS );
				// Accurate guides describe the first non-delta interaction the
				// sampled path reached, whether or not transport is allowed to
				// continue beyond it. Capture before bounce-limit termination so
				// maxDiffuseBounce=0 and similar direct-only configurations do not
				// erase a perfectly valid guide surface.
				if constexpr ( Traits::supports_aov ) {
					if( pAOV && !pAOV->valid && !pS->isDelta &&
					    rc.aovPrefilterMode == OidnPrefilter::Accurate )
					{
						EvaluateMaterialAOVGuides( ri, ri.geometric,
							EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
							pAOV->albedo, pAOV->normal );
						pAOV->valid = true;
					}
				}
				// SPF/no-BSDF specular continuation.  Keep emission enabled at the
				// next vertex for BOTH color modes and let the PART1
				// `smsSuppressEmission` predicate (gated by bHadNonSpecularShading)
				// do the suppression.  A camera->glass->light path has no diffuse
				// anchor for SMS to evaluate at, so its emission MUST survive; the
				// NM original instead forced considerEmission=false here, which
				// turned lights seen directly through glass/mirrors black under
				// spectral rendering with SMS on.  Fixed together with the PART3
				// flag tracking below -- see docs/RENDERING_INTEGRATORS.md #1/#3.
				const bool nextConsiderEmissionSPF = true;
				rs2.considerEmission = nextConsiderEmissionSPF;
				// DL-295: a BSDF-less material's delta lobe can be one SMS
				// never represents too (a luminaire wrapper over a
				// dielectric forwards no GetSpecularInfo; a CompositeSPF
				// built without either layer's BSDF emits delta-tagged
				// walker exits) -- same rule as PART 3.
				const bool nextSMSChainUncoveredSPF = PTNextSMSChainUncovered(
					bSMSEnabled, bSMSChainUncovered, *pS, ri, iorStack );
				if( PropagateBounceLimits( rs, rs2, *pS, &stabilityConfig ) ) {
					break;
				}

				// eta^2 basic-radiance factor (debt 30).  PT is a
				// RADIANCE-mode walk, so a lobe that moves the ray into a
				// different medium scales the throughput by
				// (eta_before/eta_after)^2; kray carries only Fresnel and
				// Beer's law (ISPF.h contract).  Applied AFTER lobe
				// selection on purpose: the selection CDF inside
				// PTRandomlySelect reads raw kray, so selectProb must stay
				// in that same domain, and E[kray_I * eta_I / p_I] =
				// sum_i kray_i * eta_i regardless.  Identically 1 for every
				// reflection and every non-transmissive lobe.
				const Scalar etaScale = RadianceEtaScale( iorStack, pS->ior_stack );

				// Pel multiplies (throughput * kray) * (1/selectProb); NM
				// multiplies throughput * (krayNM * (1/selectProb)).  The two
				// associativities differ at the ULP level, so preserve each.
				if constexpr ( Traits::is_pel ) {
					throughput = throughput * PTScatterKray<Tag>( *pS ) * ( etaScale / selectProb );
				} else {
					throughput = throughput * ( PTScatterKray<Tag>( *pS ) * ( etaScale / selectProb ) );
				}
				importance = rs2.importance;
				bsdfPdf = rs2.bsdfPdf;
				bsdfMisPdf = rs2.bsdfMisPdf;
				pNEESelfObject = ri.pObject;
				bsdfTimesCos = Traits::zero();
				considerEmission = nextConsiderEmissionSPF;
				smsGuardedEmission = false;
				rayType = rs2.type;
				diffuseBounces = rs2.diffuseBounces;
				glossyBounces = rs2.glossyBounces;
				transmissionBounces = rs2.transmissionBounces;
				translucentBounces = rs2.translucentBounces;
				glossyFilterWidth = rs2.glossyFilterWidth;

				// Track specular transitions for SMS double-counting prevention.
				// A NON-delta scatter here is NOT an SMS anchor (DL-295 review
				// round 2, P1-1): this branch `continue`s before PART 2, so
				// neither NEE nor SMS ever runs at a BSDF-less surface
				// (`biospec_skin_material`, `generic_human_tissue_material`, a
				// composite with no BSDF).  It used to set
				// `bHadNonSpecularShading = true`, and the next caster chain
				// then had its emitter hit suppressed with nothing estimating
				// it: a skin receiver under a closed glass slab read 0 under
				// PT+SMS.  An SMS anchor is a non-delta vertex at which SMS is
				// EVALUATED -- one that reaches PART 2 with a BSDF.
				if( pS->isDelta ) {
					bPassedThroughSpecular = true;
					lastScatterWasCameraDirect = false;
					} else {
						bPassedThroughSpecular = false;
						lastScatterWasCameraDirect = false;
						bHadNonSpecularShading = false;
					}
				bSMSChainUncovered = nextSMSChainUncoveredSPF;
				// DL-372: a delta vertex extends the recorded chain; a
				// non-delta one here is no SMS anchor (no PART 2 ran).
				if( smsChain ) {
					if( pS->isDelta ) {
						if(ri.pObject && SimulatedPointsGeometry::IsPoints(ri.pObject->GetGeometry())) smsChain->broken=true;
                        smsChain->Append( ri.geometric, ri.pObject,
							ri.geometric.ray.Dir(), pS->ray.Dir() );
					} else {
						smsChain->Invalidate();
					}
				}

				if constexpr ( Traits::is_pel ) {
					if( ff ) {
						FF_TRACE( "  depth=%u SCAT-SPF isDelta=%d kray=(%.3e,%.3e,%.3e) pdf=%.3e selProb=%.3e dir=(%.4f,%.4f,%.4f) thr->(%.3e,%.3e,%.3e) psS=%d nsS=%d",
							depth, (int)pS->isDelta,
							pS->kray[0], pS->kray[1], pS->kray[2],
							pS->pdf, selectProb,
							pS->ray.Dir().x, pS->ray.Dir().y, pS->ray.Dir().z,
							throughput[0], throughput[1], throughput[2],
							(int)bPassedThroughSpecular, (int)bHadNonSpecularShading );
					}
				}

				// MIX §II.3(a): preserve `bIsCameraRay` ONLY across undeviated
				// delta pass-through; clear on mirror reflection / refraction.
				const bool bStraightDeltaPassThrough =
					pS->isDelta && ri.pMaterial && ri.pMaterial->HasDeltaPassThrough() &&
					Vector3Ops::Dot( pS->ray.Dir(), currentRay.Dir() ) > Scalar( 1 ) - Scalar( 1e-6 );
				if( !bStraightDeltaPassThrough ) {
					isCameraRaySegment = false;
				}
				currentRay = pS->ray;
				activeVolumeSegmentState = VolumeEmissionSegmentState();
				if constexpr ( Traits::is_nm ) {
					if( surfaceUnsupportedFallback ) {
						mUnsupportedFallbackSegmentObserved.store(
							true,std::memory_order_relaxed);
						if( activeVolumeSegmentState.competitionAvailable ) {
							mUnsupportedFallbackSegmentCompeted.store(
								true,std::memory_order_relaxed);
						}
						if( surfaceVolumeEndpointAttempted ) {
							mUnsupportedFallbackEndpointAttempted.store(
								true,std::memory_order_relaxed);
						}
					}
				}
				currentRay.Advance( 1e-8 );

				if( pS->ior_stack ) {
					iorStack = *pS->ior_stack;
				}

				continue;
			}
		}

#ifdef RISE_ENABLE_OPENPGL
		// ============================================================
		// DL-74: ONE guiding distribution per shading point, shared by
		// PART 2's NEE and PART 3's continuation.
		// ============================================================
		// Hoisted here, above PART 2, for three reasons that were three
		// separate defects when this lived inside PART 3:
		//  1. PARTITION.  PART 2's NEE and PART 3's escape/emitter-hit
		//     weights are the two halves of the same MIS pair, so they
		//     must evaluate ONE nominal density (`PTGuidingMisPdf`).
		//  2. ONE STOCHASTIC LOOKUP.  `InitDistribution`'s 1D sample
		//     picks the spatial region stochastically; drawing it twice
		//     could resolve NEE and the continuation to DIFFERENT regions
		//     at the same point.  One draw, one handle, both users.
		//  3. ONE SAMPLER DIMENSION.  The NEE-side setup used to draw an
		//     extra `Get1D()` off the NEE sampler, shifting every
		//     downstream QMC dimension whenever it fired.  Nothing extra
		//     is drawn now, and when guiding is inactive (the gate below
		//     fails on its first clause) NOTHING is drawn at all, so a
		//     guiding-off render's dimension budget is untouched.
		// The gate is VERTEX-level -- a trained field, the configured
		// guiding depth, a nonzero base alpha, and the `eRaySpecular`
		// incoming-state rejection.  Since DL-67 round 2 PART 3 has no
		// per-LOBE eligibility either: its technique choice is this same
		// vertex-level decision (plus "the material has a BSDF"), so the
		// continuation and NEE partition by one function.
		// `static thread_local` (the same storage class PART 3 used before
		// this hoist, and BDPTIntegrator's own guiding block uses) so the
		// OpenPGL distribution object is allocated once per thread rather
		// than per shading point.  INVARIANT it depends on: nothing between
		// this initialisation and PART 3's use may re-enter
		// IntegrateFromHit{,NM} on the same thread, or the inner call's
		// distribution would overwrite the outer's.  Audited: PART 2's NEE
		// reaches LightSampler and its shadow/transmittance queries, which
		// dispatch no shader and start no new integrator walk, and the SMS
		// block between them casts visibility rays only.  Re-audit before
		// putting anything shader-dispatching in that window.
		static thread_local GuidingDistributionHandle guideDist;
		PTGuidingMisPdf guidingMis;
		// Fire: a vertex whose continuation is the retained wavelength-bound
		// closure (`surfaceClosureActive`) is sampled by PART 3's closure
		// branch, not by the guided one-sample partition below.  A competing
		// volume-NEE vertex must see guide alpha zero, and a non-competing
		// one runs the closure branch's own guiding distribution, so this
		// shared distribution (and its sampler draw) is skipped there and
		// PART 2's NEE weights against the plain closure material pdf.
		if( !surfaceClosureActive && !hitPathDependent &&
			rc.pGuidingField && rc.pGuidingField->IsTrained() &&
			depth <= rc.maxGuidingDepth &&
			rc.guidingAlpha > NEARZERO &&
			rs.type != IRayCaster::RAY_STATE::eRaySpecular &&
			rc.pGuidingField->InitDistribution( guideDist,
				ri.geometric.ptIntersection, sampler.Get1D() ) )
		{
			// Fire Phase-B configuration-matrix witnesses: the non-competing
			// reference route's surface guide (and its RIS mode) really
			// initialized.  Diagnostic only; transport never reads them.
			mNonCompetingSurfaceGuideInitializationCount.fetch_add(
				1,std::memory_order_relaxed);
			if( rc.guidingSamplingType == eGuidingRIS ) {
				mNonCompetingSurfaceRISCount.fetch_add(
					1,std::memory_order_relaxed);
			}
			// Unconditional, unlike PART 3's old `eRayDiffuse`-only
			// application -- see PTGuidingMisPdf's doc.
			rc.pGuidingField->ApplyCosineProduct( guideDist,
				GuidingCosineNormal( ri.geometric ) );

			// Same learned-alpha scaling PART 3 applies (Mueller 2017 v2's
			// per-cell sigmoid, 2x so a neutral 0.5 reproduces the fixed-
			// alpha behaviour).  No per-lobe damping: NEE cannot know the
			// lobe.  DL-67 round 3: clamped STRICTLY below 1
			// (`GuidingOneSampleProbability`) -- this is also PART 3's
			// one-sample firing probability, and at 1 the BSDF technique
			// never fires, losing every delta lobe's transport.  One value
			// serves both roles, so NEE's partner and the continuation's
			// partition stay one function.
			Scalar alphaNominal = rc.guidingAlpha;
			if( rc.guidingLearnedAlpha ) {
				alphaNominal = rc.guidingAlpha * 2.0 *
					rc.pGuidingField->GetCellAlpha( guideDist );
			}
			alphaNominal = PathTransportUtilities::GuidingOneSampleProbability( alphaNominal );
			guidingMis.Configure( rc.pGuidingField, &guideDist, alphaNominal );
		}
#endif

		// ============================================================
        Scalar smsDomainNM = 0;
        if constexpr (!Traits::is_pel) smsDomainNM = tag.nm;
        // Fire: SMS is not evaluated at a vertex whose volume NEE competes
        // with the collision march (the fire branch's `pSolver &&
        // !surfaceVolumeNEECompetes`), nor at a BSDF-less closure vertex, so
        // such a vertex is no SMS anchor.
        smsCurrentAnchor = pBRDF && !surfaceVolumeNEECompetes && pSolver && (rc.smsForceLegacy || smsIgnoreExtended_ || !pSolver->ExtendedModeActive(scene)
            || pSolver->ExtendedAnchorEligible(scene, caster, ri.geometric.ptIntersection, iorStack, smsDomainNM));

		// PART 2: NEE + SMS at diffuse/glossy surfaces
		// ============================================================
		if( pLS && ( pBRDF || surfaceVolumeNEECompetes ) )
		{
			IndependentSampler fallbackSampler( rc.random );
			ISampler& neeSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;

			// P1-c fix (review-p2b): under clay_lights, pBRDF is already
			// pClayBRDF (see the acquisition above) -- the MIS BSDF-
			// sampling pdf must come from the SAME clay lobe (pClayMaterial,
			// whose Pdf()/PdfNM() delegate to pClaySPF), not the authored
			// ri.pMaterial (whose Pdf() could be near-zero/delta for a
			// mirror or dielectric, breaking MIS and making clay output
			// depend on the hidden material).  See ClayNEEMaterial's doc.
			const IMaterial* pNEEMaterial =
				EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClayMaterial : ri.pMaterial;

			Value directAll = Traits::zero();
			if( pBRDF ) {
				// Use vertexMask (not marchMask) for ordinary area/env NEE: on a
				// terminal depth+1 >= maxDepth segment, vertexMask == 0 because
				// PART 3 only scores volume thermal emission and breaks before
				// surface emission / environment escape.
				const bool bBsdfPartner = !surfaceClosureActive ||
					( surfaceAvailability.vertexMask != eContinuationLobeNone );
				const void* pDirectClosure = nullptr;
				unsigned int directClosureMask = 0;
				if( surfaceClosureActive && bBsdfPartner ) {
					pDirectClosure = surfaceClosureGuard.Get();
					directClosureMask = surfaceAvailability.vertexMask;
				}
				directAll = PTEvaluateDirectLighting<Tag>(
					pLS, ri.geometric, *pBRDF,
					pNEEMaterial, caster, neeSampler,
					ri.pObject, pCurrentMedium, false, pMediumObject, tag,
#ifdef RISE_ENABLE_OPENPGL
					guidingMis.IsActive() ? &guidingMis : 0,
#else
					0,
#endif
					&iorStack,
					depth == startDepth ? castRRCompensation_ : Scalar( 1.0 ),
					/*pGradedIndexStack*/ 0,
					/*bSMSCoversDeltaLights*/ smsCurrentAnchor,
					/*pMediumStack*/ &iorStack,
					bBsdfPartner,
					pDirectClosure,
					directClosureMask );
			}
			{
				const typename PTClosureTraits<Tag>::Closure* closure = surfaceClosureGuard.Get();
				if( surfaceVolumeNEECompetes && closure ) {
					directAll = directAll + PTClosureTraits<Tag>::EvalVolumeNEE(
						*pLS,ri.geometric,*closure,surfaceAvailability,tag,
						activeVolumeVertexSample,pCurrentMedium,pMediumObject,
						&iorStack,volumeBounces >= stabilityConfig.maxVolumeBounce);
				}
			}
			directAll = ClampContribution( directAll, stabilityConfig.directClamp );
			// GUI render modes P2b `indirect`: suppress NEE's direct-
			// lighting contribution at the camera-visible vertex only --
			// see SetIndirectOnly's doc.  Still EVALUATED (same RNG
			// consumption / shadow-ray cost as every other mode) so the
			// sampler stream stays in lockstep; only the contribution is
			// zeroed.
			const Value directContrib = throughput * directAll;
			if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
				result = result + directContrib;
			} else if( pDirectResult ) {
				*pDirectResult = *pDirectResult + directContrib;
			}
			if constexpr ( Traits::is_pel ) {
				if( ff ) {
					const RISEPel ct = throughput * directAll;
					FF_TRACE( "  depth=%u NEE direct=(%.3e,%.3e,%.3e) thr=(%.3e,%.3e,%.3e) contrib=(%.3e,%.3e,%.3e) result=(%.3e,%.3e,%.3e)",
						depth, directAll[0], directAll[1], directAll[2],
						throughput[0], throughput[1], throughput[2],
						ct[0], ct[1], ct[2],
						result[0], result[1], result[2] );
				}
			}

#ifdef RISE_ENABLE_OPENPGL
			AddPTIGuidingScatteredContribution( guidingSegment, PTGuidingPel( directAll ) );
#endif
		}

		// SMS for caustics through specular surfaces.  GUI render modes P2b
		// `indirect`: deliberately NOT gated on depth==0 -- the
		// task scope for `indirect` is "beauty minus the emission/NEE direct
		// contribution", and a caustic reaching this vertex through a
		// specular chain is a genuinely multi-bounce transport (the light
		// energy already traveled through >=1 specular scatter to arrive
		// here), not the open-air direct connection NEE evaluates.
		if( smsCurrentAnchor )
		{
			const Vector3 woOutgoing = Vector3(
				-ri.geometric.ray.Dir().x,
				-ri.geometric.ray.Dir().y,
				-ri.geometric.ray.Dir().z );

			IndependentSampler fallbackSampler( rc.random );
			ISampler& smsSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;

#if SMS_DIAG_ENABLED
			if constexpr ( Traits::is_pel ) {
				g_smsDiag_evals.fetch_add( 1, std::memory_order_relaxed );
			}
#endif
			// DL-372: the inputs this SMS evaluation is given, so a chain
			// leaving this vertex can re-run its seed (committed as the
			// anchor if PART 3 scatters non-delta).
			if( smsChain ) {
				smsPendingValid = true;
				smsPendingPos = ri.geometric.ptIntersection;
				smsPendingGN = ri.geometric.vGeomNormal;
				smsPendingSN = ri.geometric.vNormal;
				smsPendingStack = iorStack;
			}

			// SMS receiver: pass BOTH geometric and shading normals.
			// Shading drives BSDF eval and cosine factor (Veach §5.3.6),
			// geometric drives probe-direction fallback / chain topology.
			// NM uses per-wavelength IOR for dispersion (inside PTEvaluateSMS).
			const PTSMSResult<Tag> sms = PTEvaluateSMS<Tag>(
				pSolver,
				ri.geometric.ptIntersection,
				ri.geometric.vGeomNormal,
				ri.geometric.vNormal,
				ri.geometric.onb,
				ri.pMaterial,
				woOutgoing,
				scene,
				caster,
				smsSampler,
				iorStack, ri.geometric, rc.smsForceLegacy || smsIgnoreExtended_,
				tag );

			if( sms.valid )
			{
#if SMS_DIAG_ENABLED
				if constexpr ( Traits::is_pel ) {
					g_smsDiag_valid.fetch_add( 1, std::memory_order_relaxed );
				}
#endif
				Value smsContrib = sms.contribution * sms.misWeight;
#if SMS_DIAG_ENABLED
				if constexpr ( Traits::is_pel ) {
					SMSDiag_AddLum( g_smsDiag_sumSmsLumX,
						ColorMath::MaxValue( throughput * smsContrib ) );
				}
#endif
				// Pre-clamp value captured for the Pel firefly trace below
				// (compiled out for NM, which had no SMS trace).
				[[maybe_unused]] const Value smsContribPreClamp = smsContrib;
				if(!sms.referenceA) smsContrib = ClampContribution( smsContrib, stabilityConfig.directClamp );
				if(sms.referenceA) {
                    const Value added = throughput * smsContrib;
                    if constexpr (Traits::is_pel) {
                        if(added[0]!=0 || added[1]!=0 || added[2]!=0) rc.smsReferenceRadiance = true;
                    } else if(added!=0) rc.smsReferenceRadiance = true;
                }
				result = result + throughput * smsContrib;
				if constexpr ( Traits::is_pel ) {
					if( ff ) {
						const RISEPel ct = throughput * smsContrib;
						FF_TRACE( "  depth=%u SMS raw=(%.3e,%.3e,%.3e) mis=%.4f preClamp=(%.3e,%.3e,%.3e) postClamp=(%.3e,%.3e,%.3e) thr=(%.3e,%.3e,%.3e) contrib=(%.3e,%.3e,%.3e) result=(%.3e,%.3e,%.3e)",
							depth, sms.contribution[0], sms.contribution[1], sms.contribution[2], sms.misWeight,
							smsContribPreClamp[0], smsContribPreClamp[1], smsContribPreClamp[2],
							smsContrib[0], smsContrib[1], smsContrib[2],
							throughput[0], throughput[1], throughput[2],
							ct[0], ct[1], ct[2],
							result[0], result[1], result[2] );
					}
				}

#ifdef RISE_ENABLE_OPENPGL
				AddPTIGuidingScatteredContribution( guidingSegment, PTGuidingPel( sms.contribution * sms.misWeight ) );
#endif
			}
			else
			{
				if constexpr ( Traits::is_pel ) {
					if( ff ) {
						FF_TRACE( "  depth=%u SMS invalid (no path)", depth );
					}
				}
			}
		}

		// ============================================================
		// PART 3: BSDF sampling (continue path — iterative)
		// ============================================================
		if( surfaceClosureActive ) {
			const typename PTClosureTraits<Tag>::Closure* closure = surfaceClosureGuard.Get();
			const unsigned int marchMask = surfaceAvailability.marchMask;
			if( !closure || marchMask == eContinuationLobeNone ) {
				if constexpr ( Traits::supports_aov ) {
					if( pAOV && !pAOV->valid &&
						rc.aovPrefilterMode == OidnPrefilter::Accurate &&
						(!closure || closure->GetLobeMask() == eContinuationLobeNone ||
							closure->HasContinuousLobes()) ) {
						EvaluateMaterialAOVGuides( ri, ri.geometric,
							EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
							pAOV->albedo, pAOV->normal );
						pAOV->valid = true;
					}
				}
				break;
			}

			const bool sourceOnlySegment =
				surfaceAvailability.vertexMask != marchMask;
			bool closureGuidingRequested = false;
#ifdef RISE_ENABLE_OPENPGL
			closureGuidingRequested = !hitPathDependent && !surfaceVolumeNEECompetes &&
				!sourceOnlySegment && closure->HasContinuousLobes() &&
				closure->SupportsPerLobeGuiding() &&
				rc.pGuidingField && rc.pGuidingField->IsTrained() &&
				rc.guidingAlpha > NEARZERO && depth <= rc.maxGuidingDepth;
#endif
			const Scalar xiLobe = sampler.Get1D();
			const Scalar xiDirectionU = sampler.Get1D();
			const Scalar xiDirectionV = sampler.Get1D();
			const Point2 xiDirection( xiDirectionU, xiDirectionV );
			// A total-depth terminal segment has no ordinary continuation
			// roulette event, so it must not consume a roulette draw.
			const Scalar xiRoulette = sourceOnlySegment ? 0.0 : sampler.Get1D();
			typename PTClosureTraits<Tag>::Sample continuation;
			if( !closure->SampleSubset(
				marchMask,xiLobe,xiDirection,xiRoulette,
				!sourceOnlySegment && !closureGuidingRequested,continuation) ) {
				break;
			}

			if constexpr ( Traits::supports_aov ) {
				if( pAOV && !pAOV->valid && !continuation.singular &&
					rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
					EvaluateMaterialAOVGuides( ri, ri.geometric,
						EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
						pAOV->albedo, pAOV->normal );
					pAOV->valid = true;
				}
			}

#ifdef RISE_ENABLE_OPENPGL
			if( closureGuidingRequested ) {
				Scalar totalMass = 0.0;
				if( marchMask&eContinuationLobeDiffuse ) {
					totalMass += closure->GetSelectionMass(eContinuationLobeDiffuse);
				}
				if( marchMask&eContinuationLobeGlossy ) {
					totalMass += closure->GetSelectionMass(eContinuationLobeGlossy);
				}
				const Scalar selectedMass =
					closure->GetSelectionMass(continuation.lobe);
				const Scalar lobeSelectionProbability = totalMass > 0.0 ?
					selectedMass/totalMass : 0.0;
				Scalar guideAlpha = rc.guidingAlpha;
				if( rs.type==IRayCaster::RAY_STATE::eRaySpecular ) {
					guideAlpha = 0.0;
				} else if( continuation.lobe==eContinuationLobeGlossy ) {
					guideAlpha *= 0.5;
				}

				static thread_local GuidingDistributionHandle closureGuideDist;
				if( guideAlpha > NEARZERO && lobeSelectionProbability > 0.0 &&
					rc.pGuidingField->InitDistribution(
						closureGuideDist,ri.geometric.ptIntersection,
						sampler.Get1D()) ) {
					mNonCompetingSurfaceGuideInitializationCount.fetch_add(
						1,std::memory_order_relaxed);
					if( continuation.lobe==eContinuationLobeDiffuse ) {
						rc.pGuidingField->ApplyCosineProduct(
							closureGuideDist,GuidingCosineNormal(ri.geometric));
					}

					Vector3 selectedDirection = continuation.ray.Dir();
					Scalar conditionalPdf = 0.0;
					if( rc.guidingSamplingType==eGuidingRIS ) {
						mNonCompetingSurfaceRISCount.fetch_add(
							1,std::memory_order_relaxed);
						PathTransportUtilities::GuidingRISCandidate<Value>
							candidates[2];
						for( unsigned int ci=0; ci<2; ++ci ) {
							PathTransportUtilities::GuidingRISCandidate<Value>& c =
								candidates[ci];
							if( ci==0 ) {
								c.direction = continuation.ray.Dir();
								c.guidePdf = rc.pGuidingField->Pdf(
									closureGuideDist,c.direction);
							} else {
								const Scalar xi2U = sampler.Get1D();
								const Scalar xi2V = sampler.Get1D();
								c.direction = rc.pGuidingField->Sample(
									closureGuideDist,
									Point2(xi2U,xi2V),
									c.guidePdf);
							}
							c.bsdfEval = closure->EvaluateSubset(
								continuation.lobe,c.direction);
							c.bsdfPdf = closure->BasePdf(
								continuation.lobe,c.direction);
							c.incomingRadPdf = rc.pGuidingField->IncomingRadiancePdf(
								closureGuideDist,c.direction);
							c.cosTheta = fabs(Vector3Ops::Dot(
								c.direction,ri.geometric.vNormal));
							const Scalar bsdfMag = PTSurvivalMagnitude(c.bsdfEval);
							c.risTarget = PathTransportUtilities::GuidingRISTarget(
								bsdfMag,c.cosTheta,c.incomingRadPdf,guideAlpha);
							c.risPdf = PathTransportUtilities::GuidingRISProposalPdf(
								c.bsdfPdf,c.guidePdf);
							c.risWeight =
								PathTransportUtilities::IsPositiveFiniteDensity(c.risPdf) ?
								c.risTarget/c.risPdf : 0.0;
							c.valid =
								PathTransportUtilities::IsPositiveFiniteDensity(c.bsdfPdf) &&
								PathTransportUtilities::IsPositiveFiniteDensity(c.risPdf) &&
								PTIsFiniteValue(c.bsdfEval) &&
								PathTransportUtilities::IsPositiveFiniteDensity(bsdfMag) &&
								(ci==0 || PathTransportUtilities::
									IsPositiveFiniteDensity(c.guidePdf)) &&
								PathTransportUtilities::IsPositiveFiniteDensity(c.risWeight);
							if( !c.valid ) c.risWeight = 0.0;
						}
						const unsigned int selected =
							PathTransportUtilities::GuidingRISSelectCandidate(
								candidates,2,sampler.Get1D(),conditionalPdf);
						if( PathTransportUtilities::IsPositiveFiniteDensity(
							conditionalPdf) && candidates[selected].valid ) {
							selectedDirection = candidates[selected].direction;
						} else {
							conditionalPdf = 0.0;
						}
					} else if( PathTransportUtilities::ShouldUseGuidedSample(
						guideAlpha,sampler.Get1D()) ) {
						Scalar guidePdf = 0.0;
						const Scalar xiU = sampler.Get1D();
						const Scalar xiV = sampler.Get1D();
						selectedDirection = rc.pGuidingField->Sample(
							closureGuideDist,
							Point2(xiU,xiV),guidePdf);
						conditionalPdf =
							PathTransportUtilities::GuidingSelectedMixturePdf(
								guideAlpha,guidePdf,
								closure->BasePdf(
									continuation.lobe,selectedDirection),true);
					} else {
						conditionalPdf =
							PathTransportUtilities::GuidingSelectedMixturePdf(
								guideAlpha,
								rc.pGuidingField->Pdf(
									closureGuideDist,selectedDirection),
								closure->BasePdf(
									continuation.lobe,selectedDirection),false);
					}

					const Value response = closure->EvaluateSubset(
						continuation.lobe,selectedDirection);
					const Scalar cosine = fabs(Vector3Ops::Dot(
						selectedDirection,ri.geometric.vNormal));
					const Scalar jointPdf =
						lobeSelectionProbability*conditionalPdf;
					if( closure->PassesHorizon(continuation.lobe,selectedDirection) &&
						PTIsFiniteValue(response) &&
						PTPositiveMagnitude(response) > 0.0 &&
						PathTransportUtilities::IsPositiveFiniteDensity(jointPdf) &&
						closure->PdfMarginal(marchMask,selectedDirection) > 0.0 ) {
						continuation.ray = Ray(
							ri.geometric.ptIntersection,selectedDirection);
						continuation.response = response;
						continuation.pdf = jointPdf;
						continuation.throughput = PTDivByScalar(response*cosine, jointPdf);
						continuation.horizonPassed = true;
						mNonCompetingSurfaceGuidedCandidateInstalledCount.fetch_add(
							1,std::memory_order_relaxed);
						if( rc.guidingSamplingType==eGuidingRIS ) {
							mNonCompetingSurfaceRISCandidateInstalledCount.fetch_add(
								1,std::memory_order_relaxed);
						}
					} else {
						continuation.horizonPassed = false;
					}
				}
			}
#endif

				if( closureGuidingRequested ) {
					const Scalar candidateMagnitude =
						PTSurvivalMagnitude(continuation.throughput);
					continuation.survivalProbability =
						PathTransportUtilities::IsPositiveFiniteDensity(candidateMagnitude) ?
						PathTransportUtilities::RussianRouletteSurvivalProbability(
							depth,rrMinDepth,rrThreshold,
							importance*candidateMagnitude,importance) : 0.0;
					continuation.reachPdf =
						continuation.pdf*continuation.survivalProbability;
					continuation.rouletteSurvived =
						continuation.survivalProbability > 0.0 &&
						xiRoulette < continuation.survivalProbability;
					if( continuation.rouletteSurvived &&
						continuation.survivalProbability < 1.0 ) {
						continuation.throughput = PTDivByScalar(
							continuation.throughput, continuation.survivalProbability );
					}
				}

				const bool validPdf = continuation.singular ||
					(PathTransportUtilities::IsPositiveFiniteDensity(continuation.pdf) &&
					 PathTransportUtilities::IsPositiveFiniteDensity(continuation.reachPdf));
				if( !continuation.horizonPassed ||
					!continuation.rouletteSurvived ||
					!validPdf ||
					!PTIsFiniteValue(continuation.throughput) ||
					PTPositiveMagnitude(continuation.throughput) <= 0.0 ) {
					break;
				}

				throughput = throughput * continuation.throughput;
				importance *= PTSurvivalMagnitude(continuation.throughput);
				bsdfPdf = continuation.singular ? 0.0 : continuation.pdf;
				// DL-74: PART 2's area/env NEE evaluated the unguided closure
				// marginal `closure->PdfMarginal(vertexMask, dir)` (with
				// `pGuidedBlend == 0` at closure vertices). When
				// `closureGuidingRequested` installed a guided direction,
				// `bsdfPdf` holds the true guided sampling density while
				// `bsdfMisPdf` MUST hold that exact same nominal unguided
				// closure marginal so `w_nee + w_bsdf == 1` everywhere.
				bsdfMisPdf = continuation.singular ? 0.0 :
					( closureGuidingRequested
						? closure->PdfMarginal(marchMask, continuation.ray.Dir())
						: bsdfPdf );
				pNEESelfObject = ri.pObject;
				if( continuation.singular ) {
					bsdfTimesCos = Traits::zero();
				} else {
					const unsigned int evalMask =
						closureGuidingRequested ? continuation.lobe : marchMask;
					bsdfTimesCos = closure->EvaluateCosWeightedSubset(
						evalMask, continuation.ray.Dir(), ri.geometric.vNormal );
				}

				// Mirror PropagateBounceLimits for all 4 scatter types + glossy filter widening.
				if( continuation.type == ScatteredRay::eRayReflection &&
					!continuation.singular &&
					stabilityConfig.filterGlossy > 0.0 ) {
					glossyFilterWidth += stabilityConfig.filterGlossy;
				}
				switch( continuation.type ) {
					case ScatteredRay::eRayDiffuse:
						rayType = continuation.singular ?
							IRayCaster::RAY_STATE::eRaySpecular :
							IRayCaster::RAY_STATE::eRayDiffuse;
						++diffuseBounces;
						break;
					case ScatteredRay::eRayReflection:
						rayType = IRayCaster::RAY_STATE::eRaySpecular;
						++glossyBounces;
						break;
					case ScatteredRay::eRayRefraction:
						rayType = IRayCaster::RAY_STATE::eRaySpecular;
						++transmissionBounces;
						break;
					case ScatteredRay::eRayTranslucent:
						rayType = IRayCaster::RAY_STATE::eRaySpecular;
						++translucentBounces;
						break;
					default:
						rayType = IRayCaster::RAY_STATE::eRaySpecular;
						break;
				}

				// SMS / specular tracking: mirror PART 3 and the no-BSDF SPF arm
				// for both delta (Dielectric, RoughDielectric eta==1) and non-delta
				// continuations.
				bool nextSMSChainUncovered = false;
				if( continuation.singular ) {
					if( bSMSChainUncovered ) {
						nextSMSChainUncovered = true;
					} else if( bSMSEnabled ) {
						nextSMSChainUncovered = !( !ri.bMaterialFromMix && ri.pMaterial &&
							!(ri.pObject && SimulatedPointsGeometry::IsPoints(ri.pObject->GetGeometry())) &&
							ri.pMaterial->GetSpecularInfo( ri.geometric, iorStack ).isSpecular );
					}
				}
				bool nextConsiderEmission = true;
				if( continuation.singular && pBRDF && bSMSEnabled &&
					bHadNonSpecularShading && !nextSMSChainUncovered ) {
					nextConsiderEmission = false;
				}
				considerEmission = nextConsiderEmission;
				smsGuardedEmission = !nextConsiderEmission;

				if( continuation.singular ) {
					bPassedThroughSpecular = true;
					lastScatterWasCameraDirect = false;
				} else {
					bPassedThroughSpecular = false;
					lastScatterWasCameraDirect = ( depth == 0 && volumeBounces == 0 );
					bHadNonSpecularShading = smsCurrentAnchor;
				}
				bSMSChainUncovered = nextSMSChainUncovered;
				if( smsChain ) {
					if( continuation.singular ) {
						if( ri.pObject && SimulatedPointsGeometry::IsPoints(ri.pObject->GetGeometry()) ) {
							smsChain->broken = true;
						}
						smsChain->Append( ri.geometric, ri.pObject,
							ri.geometric.ray.Dir(), continuation.ray.Dir() );
					} else if( smsPendingValid ) {
						smsChain->SetAnchor( smsPendingPos, smsPendingGN,
							smsPendingSN, *smsPendingStack, bSMSExtendedLoop );
					} else {
						smsChain->Invalidate();
					}
				}

				const bool bStraightDeltaPassThrough =
					continuation.singular && ri.pMaterial && ri.pMaterial->HasDeltaPassThrough() &&
					Vector3Ops::Dot( continuation.ray.Dir(), currentRay.Dir() ) > Scalar( 1 ) - Scalar( 1e-6 );
				if( !bStraightDeltaPassThrough ) {
					isCameraRaySegment = false;
				}
				currentRay = continuation.ray;
				activeVolumeSegmentState = VolumeEmissionSegmentState(
					surfaceVolumeEndpointAttempted,continuation.singular,
					surfaceVolumeEndpointAttempted &&
						activeVolumeVertexSample.HasPivots() ?
						&activeVolumeVertexSample.Pivots() : 0,
					continuation.reachPdf,0.0,0.0,
					ri.geometric.ptIntersection,true);
				currentRay.Advance( 1e-8 );

				if( continuation.hasIORStackTransition && continuation.nextIORStack ) {
					iorStack = *continuation.nextIORStack;
				}

				// DL-408: from a contact hit, a continuation back toward the
				// arrival side meets the partner at zero distance.
				pLoopContactTarget = BSSRDFSampling::ContactReturnTarget(
					ri, continuation.ray.Dir() );
				if( pLoopContactTarget ) {
					pLoopContactSource = ri.pObject;
					loopContactPoint = ri.geometric.ptIntersection;
				}
				continue;
		}

		// GUI render modes P2b `clay_lights`: the continuation-ray SPF --
		// substituting clay here (rather than only at the acquisition
		// above) keeps NEE (which reads pBRDF) and the continuation
		// (which reads pSPF) consistent, so the estimator stays energy-
		// consistent under clay_lights the same way it does for any real
		// material's matched BRDF/SPF pair.
		const ISPF* pSPF = EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClaySPF :
			( ri.pMaterial ? ri.pMaterial->GetSPF() : 0 );
		if( !pSPF ) {
			if constexpr ( Traits::supports_aov ) {
				if( pAOV && !pAOV->valid && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
					EvaluateMaterialAOVGuides( ri, ri.geometric,
						EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
						pAOV->albedo, pAOV->normal );
					pAOV->valid = true;
				}
			}
			break;
		}

		ScatteredRayContainer scattered;
		const bool pelTerminalFireSourceSegment = Traits::is_pel &&
			!IsSSSContainmentActive() && pLS && pLS->SceneHasFireMedia() &&
			depth+1 >= maxDepth;
		{
			RISE_PROFILE_PHASE(BSDFScatter);
			RISE_PROFILE_INC(nBSDFScatterCalls);
			PTScatter<Tag>( pSPF, ri.geometric, sampler, scattered, iorStack, tag );
		}

		// DL-67 (docs/DEBT_LEDGER.md): whether this
		// vertex is guided is decided from the VERTEX -- the shared
		// distribution is active (trained field, depth, alpha, non-specular
		// arrival) and the material has a BSDF for the guide technique to
		// price -- never from the Scatter realization.  At a guided vertex
		// an empty or unselectable container is a zero sample of the BSDF
		// technique, not a reason to skip the guide technique.
#ifdef RISE_ENABLE_OPENPGL
		const bool guidedVertex = guidingMis.IsActive() && pBRDF != 0;
#else
		const bool guidedVertex = false;
#endif
		if( scattered.Count() == 0 && !guidedVertex ) {
			break;
		}

		// Stochastic single-lobe selection (no path-tree branching at
		// multi-lobe BSDF vertices).  Branching was excised in 2026-05;
		// matches PBRT/Mitsuba/Arnold/Cycles X conventions.
		//
		// Multi-lobe correction: RandomlySelect picks lobe i with prob
		// max(kray_i)/sum_j max(kray_j).  The unbiased throughput
		// update is `kray_I / selectProb` — without the division, the
		// estimator is biased low at every multi-lobe vertex.
		{
			const Scalar xi = sampler.Get1D();
			Scalar selectProb = 0;
			const ScatteredRay* pS = scattered.Count() > 0 ?
				PTRandomlySelect<Tag>( scattered, xi, &selectProb ) : 0;
			// A guided vertex with no selectable lobe continues on a
			// placeholder (non-delta, zero weight), which only a guide draw
			// can carry on; `guideTemplateRay` is also what EVERY guide draw
			// continues on (a guide draw is a non-delta event of its own,
			// not the selected lobe's).
			ScatteredRay guideTemplateRay;
			guideTemplateRay.type = guidedVertex ? PathTransportUtilities::GuidedSingleLabelType(ri.pMaterial) : ScatteredRay::eRayDiffuse;
			guideTemplateRay.isDelta = false;
			guideTemplateRay.ray = Ray( ri.geometric.ptIntersection, ri.geometric.vNormal );
			const bool hasLobe = ( pS != 0 && selectProb > 0 );
			// DL-67 round 3 (review P3): the Accurate-AOV capture below is a
			// property of the SELECTED interaction, as it is un-guided -- a
			// guide draw must not add a capture at a vertex whose kept lobe
			// was delta (or whose container was empty), or the AOV would
			// depend on which technique fired.
			const bool aovSelectedNonDelta = hasLobe && !pS->isDelta;
			if( !hasLobe ) {
				if( !guidedVertex ) {
					break;
				}
				pS = &guideTemplateRay;
				selectProb = 1;
			}

			Ray traceRay = pS->ray;
			Value scatterThroughput = PTScatterKray<Tag>( *pS ) * ( Scalar( 1 ) / selectProb );
			Scalar effectiveBsdfPdf = pS->isDelta ? 0 : pS->pdf;
			const IORStack* traceIorStack = pS->ior_stack ? pS->ior_stack : &iorStack;
#ifdef RISE_ENABLE_OPENPGL
			std::optional<IORStack> guidedIorStack;
#endif
			// DL-67: the aggregate `ISPF::Pdf()` at `traceRay`'s direction,
			// when a guided branch below already evaluated it (-1 = not
			// yet); the MIS-partner block reuses it rather than calling
			// `Pdf()` a second time for the same direction and stack.
			Scalar aggregateAtTrace = -1;

#ifdef RISE_ENABLE_OPENPGL
			// DL-74: `guideDist` was initialised (and cosine-multiplied)
			// ONCE above PART 2 and is shared with NEE -- no second
			// InitDistribution, no second `Get1D()`, no second
			// ApplyCosineProduct.
			// ========================================================
			// DL-67: TWO techniques, ONE partition, a technique choice
			// that does not depend on the Scatter realization.
			// ========================================================
			// The BSDF technique (the `Scatter` + `PTRandomlySelect`
			// above, lobe I with realized probability `selectProb`) and
			// the guide technique estimate one integral.  One-sample: the
			// guide fires with probability `a` = `PTGuidingMisPdf`'s
			// nominal alpha (NEE's own partner split); RIS: both are drawn
			// at every guided vertex.  They are combined through
			//
			//   W_g(w) = a g / (a g + (1-a) p_agg),   W_b = 1 - W_g
			//
			// (a = 1/2 in RIS) with `p_agg` the AGGREGATE `ISPF::Pdf()`:
			//
			//   lobe I kept, non-delta   kray_I / q_I * W_b / (1 - a)
			//   lobe I kept, delta       kray_I / q_I       / (1 - a)
			//   guide draw               f_agg cos / (a g + (1-a) p_agg)
			//
			// Unbiased for any deterministic W PROVIDED `IBSDF::value` and
			// the SPF's kray describe one function (`polished_material`
			// violated it until DL-285, 2026-09-28), `0 < a < 1` (delta lobes belong to the
			// BSDF technique alone; `a` is clamped at Configure), and the
			// continuation state does not depend on which technique fired
			// (NOT met under a per-type bounce cap: a guide draw continues
			// as `eRayDiffuse` -- documented limitation, doc §2).  Round 1 of this fix let the guide
			// fire only when the SELECTED lobe was guide-eligible, with a
			// per-lobe alpha; that made "can the guide fire here" a random
			// event whenever a realization could lack an eligible lobe
			// (a zero-weight or horizon-dropped diffuse ray) -- biased by
			// P(no eligible lobe) * integral f cos W_g.
			if( guidedVertex )
			{
				const bool bRIS = ( rc.guidingSamplingType == eGuidingRIS );
				const Scalar alphaV = guidingMis.NominalAlpha();
				const Scalar lobeMagnitude = hasLobe ?
					PTSurvivalMagnitude( scatterThroughput ) : Scalar( 0 );

				if( bRIS )
				{
					const Scalar mixA = Scalar( 0.5 );
					// Resampling weights are free (the output
					// `c_y * sum(w) / w_y` has conditional mean `c_0 + c_1`
					// for ANY positive weights); a weight only has to be
					// positive wherever its contribution is.
					Scalar w[2] = { 0, 0 };
					Value contrib[2] = { Traits::zero(), Traits::zero() };
					Scalar sumPdf[2] = { 0, 0 };
					Scalar agg[2] = { -1, -1 };

					// Candidate 0: the kept lobe (absent for an empty
					// container).  A delta lobe owns W_b = 1.
					if( hasLobe && lobeMagnitude > 0 )
					{
						if( pS->isDelta ) {
							contrib[0] = scatterThroughput;
							w[0] = lobeMagnitude;
						} else {
							const Vector3& d0 = pS->ray.Dir();
							const Value f0 = PTEvalBSDFAtSurface<Tag>(
								pBRDF, d0, ri.geometric, tag, &iorStack );
							agg[0] = PTEvalPdfAtSurface<Tag>(
								pSPF, ri.geometric, d0, iorStack, tag );
							const Scalar g0 = rc.pGuidingField->Pdf( guideDist, d0 );
							const Scalar cos0 = fabs( Vector3Ops::Dot( d0, ri.geometric.vNormal ) );
							const Scalar target0 = PathTransportUtilities::GuidingRISTarget(
								PTSurvivalMagnitude( f0 ), cos0,
								rc.pGuidingField->IncomingRadiancePdf( guideDist, d0 ), rc.guidingAlpha );
							// DL-103's guard: a zero aggregate at a
							// generated direction falls back to the lobe's
							// own `selectProb * pdf` in the (free) weight.
							const Scalar risPdf0 = PathTransportUtilities::GuidingRISProposalPdf(
								agg[0] > 0 ? agg[0] : selectProb * pS->pdf, g0 );
							const Scalar v0 = PathTransportUtilities::GuidingPartitionBsdfWeight(
								mixA, g0, agg[0] );
							contrib[0] = scatterThroughput * v0;
							sumPdf[0] = g0 + ( agg[0] > 0 ? agg[0] : Scalar( 0 ) );
							if( v0 > 0 ) {
								w[0] = ( risPdf0 > NEARZERO && target0 > 0 ) ?
									target0 / risPdf0 : lobeMagnitude;
							}
						}
					}

					// Candidate 1: a guide draw, `f cos W_g / g =
					// f cos / (g + p_agg)`.  NOT gated on the aggregate pdf,
					// which would discard exactly the directions the guide
					// owns outright.
					Vector3 d1( 0, 0, 0 );
					{
						Scalar guidePdf = 0;
						const Scalar xi2d2U = sampler.Get1D();
						const Scalar xi2d2V = sampler.Get1D();
						const Point2 xi2d( xi2d2U, xi2d2V );
						d1 = rc.pGuidingField->Sample( guideDist, xi2d, guidePdf );
						// `> 0`: `g` divides out of this contribution.
						if( guidePdf > 0 )
						{
							const Value f1 = PTEvalBSDFAtSurface<Tag>(
								pBRDF, d1, ri.geometric, tag, &iorStack );
							agg[1] = PTEvalPdfAtSurface<Tag>(
								pSPF, ri.geometric, d1, iorStack, tag );
							const Scalar cos1 = fabs( Vector3Ops::Dot( d1, ri.geometric.vNormal ) );
							const Scalar target1 = PathTransportUtilities::GuidingRISTarget(
								PTSurvivalMagnitude( f1 ), cos1,
								rc.pGuidingField->IncomingRadiancePdf( guideDist, d1 ), rc.guidingAlpha );
							sumPdf[1] = guidePdf + ( agg[1] > 0 ? agg[1] : Scalar( 0 ) );
							const Scalar risPdf1 = Scalar( 0.5 ) * sumPdf[1];
							contrib[1] = PTMulDiv( f1, cos1, sumPdf[1] );
							// The weight is positive wherever the
							// contribution is (review P3); the target-based
							// value when it is usable, the contribution's
							// own magnitude otherwise.
							const Scalar c1 = PTSurvivalMagnitude( contrib[1] );
							if( c1 > 0 ) {
								w[1] = ( risPdf1 > NEARZERO && target1 > 0 ) ?
									target1 / risPdf1 : c1;
							}
						}
					}

					const Scalar total = w[0] + w[1];
					const Scalar xiRIS = sampler.Get1D();
					if( total > 0 )
					{
						const unsigned int sel = ( xiRIS * total < w[0] ) ? 0u : 1u;
						const Scalar resample = total / w[sel];
						scatterThroughput = contrib[sel] * resample;
						aggregateAtTrace = agg[sel];
						if( sel == 1 ) {
							// f cos / (g + p_agg) * total / w_1  ==  f cos / d
							effectiveBsdfPdf = sumPdf[1] * w[1] / total;
							guideTemplateRay.ray = Ray( ri.geometric.ptIntersection, d1 );
							pS = &guideTemplateRay;
							traceRay = Ray( pS->ray.origin, d1 );
							guidedIorStack.emplace( iorStack );
							traceIorStack = PathTransportUtilities::GuidedContinuationIORStack(
								*pS, iorStack, ri, traceRay.Dir(), *guidedIorStack );
						} else if( !pS->isDelta ) {
							// Training density: the kept draw's contribution
							// reads `kray p_agg / (q (g + p_agg))` times the
							// resampling factor, so the analogue of the guide
							// row's `d` is used; training-only (bsdfTimesCos /
							// OpenPGL pdfDirectionIn), never a weight.
							effectiveBsdfPdf = sumPdf[0] > 0 ? sumPdf[0] * w[0] / total : effectiveBsdfPdf;
						}
					}
					else
					{
						scatterThroughput = Traits::zero();
					}
				}
				else
				{
					// One-sample MIS.  `alphaV` carries the learned
					// per-cell scale (Mueller 2017 v2); the Adam step on it
					// is deferred to path completion so f = BSDF*cos*Li uses
					// the radiance that actually flowed.
					const Scalar xiG = sampler.Get1D();

					Scalar smplBsdfPdf = 0;
					Scalar smplGuidePdf = 0;
					Scalar smplCombinedPdf = 0;

					if( PathTransportUtilities::ShouldUseGuidedSample( alphaV, xiG ) )
					{
						Scalar guidePdf = 0;
						const Scalar xi2dU = sampler.Get1D();
						const Scalar xi2dV = sampler.Get1D();
						const Point2 xi2d( xi2dU, xi2dV );
						const Vector3 guidedDir = rc.pGuidingField->Sample( guideDist, xi2d, guidePdf );

						// `> 0`: `g` divides out of `f cos W_g / (g a)`.
						if( guidePdf > 0 )
						{
							const Value fGuided = PTEvalBSDFAtSurface<Tag>(
								pBRDF, guidedDir, ri.geometric, tag, &iorStack );
							const Scalar bsdfPdfGuided = PTEvalPdfAtSurface<Tag>(
								pSPF, ri.geometric, guidedDir, iorStack, tag );
							// f cos / g * W_g / a  ==  f cos / p_mix
							const Scalar pMix = PathTransportUtilities::GuidingCombinedPdf(
								alphaV, guidePdf, r_max( bsdfPdfGuided, Scalar( 0 ) ) );
							const Scalar cosTheta = fabs(
								Vector3Ops::Dot( guidedDir, ri.geometric.vNormal ) );
							scatterThroughput = PTMulDiv( fGuided, cosTheta, pMix );
							effectiveBsdfPdf = pMix;
							aggregateAtTrace = bsdfPdfGuided;
							guideTemplateRay.ray = Ray( ri.geometric.ptIntersection, guidedDir );
							pS = &guideTemplateRay;
							traceRay = Ray( pS->ray.origin, guidedDir );
							guidedIorStack.emplace( iorStack );
							traceIorStack = PathTransportUtilities::GuidedContinuationIORStack(
								*pS, iorStack, ri, traceRay.Dir(), *guidedIorStack );
							smplBsdfPdf = bsdfPdfGuided;
							smplGuidePdf = guidePdf;
							smplCombinedPdf = pMix;
						}
						else
						{
							scatterThroughput = Traits::zero();
						}
					}
					else if( !hasLobe )
					{
						// Kept technique, empty container: a zero sample.
						scatterThroughput = Traits::zero();
					}
					else if( pS->isDelta )
					{
						// The guide cannot produce a delta direction
						// (W_b = 1); the lobe was kept with probability
						// `1 - a`, and `a <= kGuidingMaxOneSampleProbability
						// < 1` (DL-67 round 3, premise 3) keeps that
						// probability -- and this lobe's transport --
						// nonzero.
						scatterThroughput = scatterThroughput *
							( Scalar( 1 ) / ( Scalar( 1 ) - alphaV ) );
					}
					else
					{
						// DL-42 kept `1/selectProb`; DL-67 prices the BSDF
						// share of the aggregate partition at the lobe's own
						// direction over the probability it was kept.
						const Vector3& wSel = pS->ray.Dir();
						const Scalar guidePdfForBsdf = rc.pGuidingField->Pdf( guideDist, wSel );
						const Scalar aggSel = PTEvalPdfAtSurface<Tag>(
							pSPF, ri.geometric, wSel, iorStack, tag );
						aggregateAtTrace = aggSel;
						const Scalar vSel = PathTransportUtilities::GuidingPartitionBsdfWeight(
							alphaV, guidePdfForBsdf, aggSel );
						scatterThroughput = scatterThroughput *
							( vSel / ( Scalar( 1 ) - alphaV ) );
						if( vSel > 0 ) {
							// Training density only (the continuation's true
							// density is p_mix wherever p_agg is exact).
							effectiveBsdfPdf = aggSel > 0 ?
								PathTransportUtilities::GuidingCombinedPdf( alphaV, guidePdfForBsdf, aggSel ) :
								pS->pdf * ( Scalar( 1 ) - alphaV );
							smplBsdfPdf = r_max( aggSel, Scalar( 0 ) );
							smplGuidePdf = guidePdfForBsdf;
							smplCombinedPdf = PathTransportUtilities::GuidingCombinedPdf(
								alphaV, guidePdfForBsdf, smplBsdfPdf );
						}
					}

					// Defer Adam update until path completion (only
					// at root: recursive split branches use a
					// separate result frame and would attribute
					// radiance to the wrong vertex).  Skipped when
					// learning is disabled — keeps the queue
					// empty so the apply-pending block is a no-op.
					if( rc.guidingLearnedAlpha && guidingRootRay &&
						smplCombinedPdf > NEARZERO )
					{
						PTIPendingGuideUpdate u;
						u.cellId           = rc.pGuidingField->GetCellId( guideDist );
						u.bsdfPdf          = smplBsdfPdf;
						u.guidePdf         = smplGuidePdf;
						u.combinedPdf      = smplCombinedPdf;
						u.resultBefore     = PTGuidingLuminance( result );
						u.throughputBefore = PTGuidingLuminance( throughput );
						GetPTIPendingGuideUpdates().push_back( u );
					}
				}
			}

			(void)useGuidingPathSegments;  // Used in full guiding implementation
#endif // RISE_ENABLE_OPENPGL

			// Radiance follows the resolved continuation medium, whether the
			// direction came from the SPF or guiding. A same-side exit retains
			// the SPF pop; an opposite-side guide sample keeps the input stack.
			{
				const Scalar etaScale = ( traceIorStack != &iorStack )
					? RadianceEtaScale( iorStack, traceIorStack )
					: Scalar( 1 );
				if( etaScale != Scalar( 1 ) ) {
					scatterThroughput = scatterThroughput * etaScale;
				}
			}

			// Guide capture is a property of the selected interaction, not of
			// Russian-roulette or bounce-limit survival. Keeping it before both
			// termination decisions prevents direct-only and RR-terminated paths
			// from producing transport-correlated holes in Accurate AOVs.
			if constexpr ( Traits::supports_aov ) {
				if( pAOV && !pAOV->valid && aovSelectedNonDelta &&
				    rc.aovPrefilterMode == OidnPrefilter::Accurate )
				{
					EvaluateMaterialAOVGuides( ri, ri.geometric,
						EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
						pAOV->albedo, pAOV->normal );
					pAOV->valid = true;
				}
			}

			bool skipContinuation = PTSurvivalMagnitude( scatterThroughput ) <= NEARZERO;

			// Optimal MIS training (round-2 review, P2-2): count every
			// NON-DELTA attempt, INCLUDING a zero-throughput draw (a
			// below-horizon or zero-value lobe sample) -- gating this on
			// `!skipContinuation` excluded exactly those, while
			// `LightSampler.cpp`'s NEE arm counts every attempt including
			// geometry-rejected zero draws, and
			// `OptimalMISAccumulator.h`'s own `AccumulateCount` doc says
			// "regardless of whether the sample contributed [non-zero
			// radiance]".  A zero-throughput attempt already carries no
			// matching `Accumulate()` call (the `if(skipContinuation)
			// break;` below stops before any escape/NEE can fire), so it
			// is correctly a COUNTED ZERO once counted here -- consistent
			// with the realized-moment convention (a killed/zero attempt
			// is a counted zero).  Leaving it uncounted instead estimates
			// `E[.]/P(throughput>0)`, inflating `M_bsdf` by `1/P`.
			if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() && !pS->isDelta )
			{
				const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->AccumulateCount(
					rast.x, rast.y, kTechniqueBSDF );
			}

#ifdef RISE_ENABLE_OPENPGL
			// Capture pre-RR throughput so the guiding segment records
			// scatteringWeight = bsdf*cos/pdf (without RR amplification).
			// OpenPGL applies RR separately via russianRouletteSurvivalProbability.
			// NOTE (DL-84 round 7): this is OpenPGL's convention and OpenPGL's
			// alone.  The optimal-MIS moment below deliberately uses the
			// POST-RR `scatterThroughput` -- see its own comment.
			const Value preRRScatterThroughput = scatterThroughput;
			Scalar rrSurvivalProb = 1.0;
#endif

			// Russian roulette
			if( !skipContinuation && !pelTerminalFireSourceSegment )
			{
				const PathTransportUtilities::RussianRouletteResult rr =
					PathTransportUtilities::EvaluateRussianRoulette(
						depth, rrMinDepth, rrThreshold,
						importance * PTSurvivalMagnitude( scatterThroughput ),
						importance,
						sampler.Get1D() );
				if( rr.terminate ) {
					skipContinuation = true;
				} else if( rr.survivalProb < 1.0 ) {
					scatterThroughput = PTDivByScalar( scatterThroughput, rr.survivalProb );
#ifdef RISE_ENABLE_OPENPGL
					rrSurvivalProb = rr.survivalProb;
#endif
				}
			}

			// THE REALIZED-MOMENT CONVENTION (DL-84 round 7, docs/
			// docs/DEBT_LEDGER.md "Round 7" -- which
			// RETRACTS round 6's opposite ruling).
			//
			// `OptimalMISAccumulator::Solve()` weights each technique by
			// `1/M_i`, so `M_i` is the second moment of technique `i`'s
			// OWN single-sample, MIS-UNWEIGHTED estimator (the film's
			// per-technique MIS weight `w_i` is never part of `M_i` --
			// see `OptimalMISAccumulator.h`'s own header comment and
			// `LightSampler.cpp`, which trains `contrib` before
			// `contrib *= w`), evaluated under that technique's EFFECTIVE
			// (RR-defective) density `p~ = q * p`.  Russian roulette does
			// not sit outside that estimator: it makes the density
			// defective, and the surviving sample is compensated by
			// `1/q`.  Hence
			//
			//     M_bsdf = integral f^2 / (p q) = E_pre / q
			//
			// and the estimator of it -- accumulate the AS-CARRIED (post-RR)
			// numerator for survivors, count EVERY attempt including the
			// RR-killed ones (a counted zero) -- is exactly what this site
			// does by reading the post-RR `scatterThroughput` while its
			// `AccumulateCount` above sits BEFORE the roulette.
			//
			// Round 6 replaced `scatterThroughput` here with the PRE-RR
			// value on the argument that RR is "a separate later estimator";
			// that combination (pre-RR numerator over an all-attempts
			// denominator) estimates `q * E_pre`, i.e. the realized moment
			// scaled by `q^2` -- neither of the two defensible conventions.
			// Quadrature over two-technique toys
			// (`tests/OptimalMISTrainingSitesTest.cpp`,
			// `RunAlphaQualityCheck`) puts the realized moment at the lowest
			// combined variance in every configuration and round 6's form at
			// the highest (+9% to +984%).  Round 6's supporting claim that
			// "NEE undergoes no RR" is also false: `LightSampler`'s
			// mesh-luminary arm has its own `light_rr_threshold` roulette,
			// now trained under the SAME realized-moment convention.
			//
			// Variance-only either way -- `alpha` cannot bias the rendered
			// radiance, only how the budget is split between techniques.
			const Value bsdfTimesCosVal = pS->isDelta ? Traits::zero() :
				PTBsdfTimesCos( scatterThroughput, effectiveBsdfPdf );

			// DL-74 / DL-103: the nominal MIS-partner density for the
			// direction actually being traced.
			//
			// DL-103 (docs/DEBT_LEDGER.md): the partner is
			// the material's AGGREGATE `ISPF::Pdf()` in BOTH branches, not
			// just the guided one.  `LightSampler`'s four NEE arms have
			// always weighted against that aggregate
			// (`pMaterial->Pdf(...)`, which forwards to this same
			// function); with guiding inactive this side used to store the
			// SELECTED lobe's own `pS->pdf` instead.  Those coincide at a
			// single-lobe SPF, and are different functions of direction at
			// a multi-lobe one (`SchlickSPF`, `IsotropicPhongSPF`,
			// `PolishedSPF`, the two Ward SPFs, `CompositeSPF`), so
			// `w_bsdf(w) + w_nee(w) != 1` in ordinary, un-guided,
			// default-configuration PT.  Same direction, same live
			// `iorStack` (DL-74 P2), same `ri.geometric` and therefore the
			// same `glossyFilterWidth` -- one function of omega on both
			// sides, which is the whole requirement.
			//
			// `bsdfPdf` is deliberately NOT changed: it stays the TRUE
			// density this direction was drawn from (the throughput
			// denominator and the optimal-MIS `f^2/pdf^2` divisor).  The
			// two roles are two fields -- that is DL-74's design.
			//
			// A delta lobe keeps 0 (no partner exists); see the field
			// comment below.
			Scalar misBsdfPdf = 0;
			if( !pS->isDelta )
			{
				const Scalar aggregatePdf = aggregateAtTrace >= 0 ? aggregateAtTrace :
					PTEvalPdfAtSurface<Tag>( pSPF, ri.geometric, traceRay.Dir(), iorStack, tag );
#ifdef RISE_ENABLE_OPENPGL
				if( guidingMis.IsActive() )
				{
					misBsdfPdf = guidingMis.Eval( traceRay.Dir(), aggregatePdf );
				}
				else
#endif
				// DL-41 guard, guiding-inactive branch only.  An SPF that
				// emits a non-delta lobe its own `Pdf()` does not cover
				// reads 0 at a direction the technique really did generate.
				// (`TranslucentSPF`'s two Phong `cos^N` lobes WERE the
				// documented case; DL-41 closed 2026-09-18 and its
				// aggregate now covers both, so the guard has NO KNOWN
				// production inhabitant today -- it is kept because the
				// alternative is silently wrong for the next SPF that
				// acquires the property, and because it costs one
				// comparison.)  Handing 0 to both
				// sides would mean "no BSDF-side partner exists" -- weight
				// 1 on BOTH, a full double count, strictly worse than the
				// pre-DL-103 asymmetry.  Fall back to the lobe's own
				// density there, which reproduces the pre-DL-103 behaviour
				// exactly at those SPFs and nowhere else.  (Under guiding
				// the blend is evaluated UNCONDITIONALLY instead -- DL-74
				// round 4: the mixture's guide term reaches those
				// directions even when the material's own pdf does not.)
				{
					misBsdfPdf = aggregatePdf > 0 ? aggregatePdf : effectiveBsdfPdf;
				}
			}

			// Per-type bounce limits
			IRayCaster::RAY_STATE rs2 = rs;
			rs2.depth = depth + 2;
			rs2.importance = importance * PTSurvivalMagnitude( scatterThroughput );
			// DL-74 (docs/DEBT_LEDGER.md): the two roles
			// of the guided pdf, kept in two fields.
			//  * `bsdfPdf` stays `effectiveBsdfPdf` -- the density this
			//    direction was really drawn from and the one
			//    `scatterThroughput` (and therefore `bsdfTimesCosVal`
			//    above) was divided by, so the optimal-MIS second moment
			//    `(f/p)^2` is the true squared contribution.  DL-84
			//    round 7: `scatterThroughput` additionally carries the
			//    `1/q` Russian-roulette compensation, which is deliberate
			//    -- RR is part of the BSDF technique's EFFECTIVE density,
			//    see `bsdfTimesCosVal`'s own derivation above.
			//  * `bsdfMisPdf` is the lobe-independent nominal density
			//    LightSampler's NEE arms evaluate for the same direction.
			//    Under guiding that is `alpha_nom*guide + (1-alpha_nom)*
			//    p_aggregate`; with guiding inactive it is `p_aggregate`
			//    itself (DL-103 -- it used to be the selected lobe's own
			//    `effectiveBsdfPdf`, which is a DIFFERENT function of
			//    direction at a multi-lobe SPF).
			// A delta lobe keeps 0 in BOTH fields: it has no MIS partner
			// (NEE cannot sample through it) and no density to train from.
			// The aggregate pdf is evaluated at the FINAL `traceRay`
			// direction, which is the guided/RIS direction when one
			// replaced the lobe's own.
			rs2.bsdfPdf = effectiveBsdfPdf;
			rs2.bsdfMisPdf = misBsdfPdf;
			rs2.bsdfTimesCos = PTRayStateBsdfTimesCos( bsdfTimesCosVal );
			rs2.type = PathTracingRayType( *pS );

			// DL-467: a NON-DELTA continuation past a per-type cap is NEE's
			// MIS partner at this vertex -- NEE above weighted its sample
			// against this very density -- so dropping it lost the
			// BSDF-sampled share of the direct light here (a Lambertian
			// quad under a uniform environment at max_diffuse_bounce 0 read
			// 0.142 against its closed form 0.8: the uniform env-NEE has little
			// weight against a cosine BSDF).  It is traced for EMISSION ONLY: the next
			// iteration adds its MIS-weighted emitter / environment hit and
			// stops (no NEE, scatter, SSS or medium scatter after it).
			// `max_diffuse_bounce N` therefore means paths with at most N
			// diffuse continuations, the last vertex's direct light
			// estimated with full MIS.  A DELTA continuation has no NEE
			// partner and keeps the plain cut -- a deliberate departure
			// from PBRT-v4 / Cycles, which also trace delta continuations
			// for their emitter hit (so a light seen through glass is
			// dropped at the transmission cap here).
			if( PropagateBounceLimits( rs, rs2, *pS, &stabilityConfig ) ) {
				if( pS->isDelta ) {
					skipContinuation = true;
				} else if( !skipContinuation ) {
					capEmissionOnly = true;
				}
			}

			// SMS double-count guard: after a delta scatter the next
			// emitter hit is SMS's to estimate -- but only when SMS can
			// represent this chain at all (DL-295, PTNextSMSChainUncovered).
			// A delta vertex keeps `bsdfMisPdf == 0` either way, so an
			// emitter hit behind a weave gap takes MIS weight 1, which is
			// the correct partition: the area / env NEE arm keeps a binary
			// shadow at a pass-through (DL-05 section 2).
			//
			// ...and only when an SMS ANCHOR precedes the chain (DL-295
			// review P2-2).  An SMS anchor is a non-delta vertex at which SMS
			// is EVALUATED -- one that reaches PART 2 with a BSDF; SPF-only
			// surfaces, BSSRDF exits and medium vertices are not anchors.
			// SMS seeds from an anchor toward the light THROUGH the casters; a
			// chain with no such vertex before it (camera -> smooth SSS or
			// polished coat -> emitter) is never estimated by SMS, and NEE
			// cannot sample a delta lobe, so suppressing it dropped a
			// caster's whole area-light reflection (0 vs 0.31).  This is
			// exactly PART 1's `bHadNonSpecularShading` condition; the SPF
			// branch already relies on PART 1 alone for the same reason.
			const bool nextSMSChainUncovered = PTNextSMSChainUncovered(
				bSMSEnabled, bSMSChainUncovered, *pS, ri, iorStack );
			bool nextConsiderEmission = true;
			if( pS->isDelta && bSMSEnabled && bHadNonSpecularShading && !nextSMSChainUncovered ) {
				nextConsiderEmission = false;
			}

#ifdef RISE_ENABLE_OPENPGL
			if( guidingSegment && !skipContinuation )
			{
				const Scalar segEta =
					traceIorStack->top() > NEARZERO ? traceIorStack->top() : Scalar( 1 );
				const Scalar segRoughness = pS->isDelta ?
					Scalar( 0.0 ) :
					( pS->type == ScatteredRay::eRayDiffuse ?
						Scalar( 1.0 ) :
						Scalar( 0.5 ) );
				SetPTIGuidingContinuation(
					guidingSegment,
					traceRay.Dir(),
					effectiveBsdfPdf,
					PTGuidingPel( preRRScatterThroughput ),
					pS->isDelta,
					rrSurvivalProb,
					segEta,
					segRoughness );
			}
#endif

			if( skipContinuation ) {
				break;
			}

			// Update iterative state
			throughput = throughput * scatterThroughput;
			importance = rs2.importance;
			bsdfPdf = effectiveBsdfPdf;
			bsdfMisPdf = misBsdfPdf;
			pNEESelfObject = ri.pObject;
			bsdfTimesCos = bsdfTimesCosVal;
			considerEmission = nextConsiderEmission;
			// DL-372: the SMS guard above is the only rule that turns it off
			// here; PART 1 may still keep a hit SMS does not reach.
			smsGuardedEmission = !nextConsiderEmission;
			rayType = rs2.type;
			diffuseBounces = rs2.diffuseBounces;
			glossyBounces = rs2.glossyBounces;
			transmissionBounces = rs2.transmissionBounces;
			translucentBounces = rs2.translucentBounces;
			glossyFilterWidth = rs2.glossyFilterWidth;

			// Track specular transitions for SMS double-counting prevention.
			// Without this, diffuse-floor → BSDF-sample → glass-chain →
			// light paths slip through the emission suppression at the
			// light: the suppression check requires
			// `bPassedThroughSpecular && bHadNonSpecularShading` and the
			// latter was never set, so `considerEmission=true` at the
			// light + `bsdfPdf=0` from the last delta gave MIS weight
			// 1.0 and full emission was accumulated — a deterministic
			// firefly contribution of hundreds of luminance units per
			// sample at any pixel whose random BSDF sequence found this
			// path.
			// Tracked for BOTH color modes.  With the SPF section now keeping
			// emission enabled on camera->glass->light (asymmetry #1 fix), NM
			// relies on this same flag predicate to suppress the
			// diffuse->glass->light double-count exactly as Pel does.  Were #1
			// fixed while these flags stayed Pel-only, bHadNonSpecularShading
			// would never latch for NM, smsSuppressEmission would stay false,
			// and the double-count would return as fireflies.  See
			// docs/RENDERING_INTEGRATORS.md #1/#3.
			if( pS->isDelta ) {
				bPassedThroughSpecular = true;
				lastScatterWasCameraDirect = false;
			} else {
				bPassedThroughSpecular = false;
				lastScatterWasCameraDirect = ( depth == 0 && volumeBounces == 0 );
				bHadNonSpecularShading = smsCurrentAnchor;
			}
			bSMSChainUncovered = nextSMSChainUncovered;
			// DL-372: a delta lobe extends the chain since the anchor; a
			// non-delta one makes THIS vertex the anchor (PART 2 recorded
			// what SMS was given here).
			if( smsChain ) {
				if( pS->isDelta ) {
					if(ri.pObject && SimulatedPointsGeometry::IsPoints(ri.pObject->GetGeometry())) smsChain->broken=true;
                        smsChain->Append( ri.geometric, ri.pObject,
						ri.geometric.ray.Dir(), traceRay.Dir() );
				} else if( smsPendingValid ) {
					smsChain->SetAnchor( smsPendingPos, smsPendingGN,
						smsPendingSN, *smsPendingStack, bSMSExtendedLoop );
				} else {
					smsChain->Invalidate();
				}
			}

			// MIX §II.3(a): preserve `bIsCameraRay` across an undeviated delta
			// pass-through lobe (e.g. weave gap), clear on any other surface scatter.
			const bool bStraightDeltaPassThrough =
				pS->isDelta && ri.pMaterial && ri.pMaterial->HasDeltaPassThrough() &&
				Vector3Ops::Dot( traceRay.Dir(), currentRay.Dir() ) > Scalar( 1 ) - Scalar( 1e-6 );
			if( !bStraightDeltaPassThrough ) {
				isCameraRaySegment = false;
			}
			currentRay = traceRay;
			activeVolumeSegmentState = VolumeEmissionSegmentState();
			if constexpr ( Traits::is_nm ) {
				if( surfaceUnsupportedFallback ) {
					mUnsupportedFallbackSegmentObserved.store(
						true,std::memory_order_relaxed);
					if( activeVolumeSegmentState.competitionAvailable ) {
						mUnsupportedFallbackSegmentCompeted.store(
							true,std::memory_order_relaxed);
					}
					if( surfaceVolumeEndpointAttempted ) {
						mUnsupportedFallbackEndpointAttempted.store(
							true,std::memory_order_relaxed);
					}
				}
			}
			currentRay.Advance( 1e-8 );

			// DL-408: from a contact hit, a continuation back toward the
			// arrival side meets the partner at zero distance.
			pLoopContactTarget = BSSRDFSampling::ContactReturnTarget( ri, traceRay.Dir() );
			if( pLoopContactTarget ) {
				pLoopContactSource = ri.pObject;
				loopContactPoint = ri.geometric.ptIntersection;
			}

			if( traceIorStack != &iorStack ) {
				iorStack = *traceIorStack;
			}

#ifdef RISE_ENABLE_OPENPGL
			// Training sample collection would go here
			// (deferred: collect after next intersection hit/miss)
#endif
		}
	}

	if constexpr ( Traits::is_pel ) {
		if( ff ) {
			const Scalar lum = ColorMath::MaxValue( result );
			FF_TRACE( "=== END SAMPLE %lu result=(%.3e,%.3e,%.3e) maxLum=%.3e ===",
				ffSample, result[0], result[1], result[2], lum );
		}
	}

#ifdef RISE_ENABLE_OPENPGL
	// Apply pending Adam updates from this path's guide samples.
	// f at vertex i = lum(deltaResult_i) · combinedPdf_i / lum(throughputBefore_i)
	// where deltaResult_i = lum(result) - lum(resultBefore_i).
	if( guidingRootRay && rc.pGuidingField )
	{
		auto& pending = GetPTIPendingGuideUpdates();
		if( !pending.empty() )
		{
			const Scalar resultEndLum = PTGuidingLuminance( result );
			for( const PTIPendingGuideUpdate& u : pending )
			{
				const Scalar deltaResult = resultEndLum - u.resultBefore;
				if( u.throughputBefore > NEARZERO && deltaResult > 0 )
				{
					const Scalar f = deltaResult * u.combinedPdf / u.throughputBefore;
					rc.pGuidingField->UpdateCellAlpha(
						u.cellId, u.bsdfPdf, u.guidePdf, f, u.combinedPdf, 0.01 );
				}
			}
			pending.clear();
		}
	}
#endif

	return result;
}


//////////////////////////////////////////////////////////////////////
// IntegrateFromHit — RGB entry point (thin forwarder to the templated
// body).  Public; called by PathTracingShaderOp::PerformOperation and by
// IntegrateRay via IntegrateFromHitForTag<PelTag>.
//////////////////////////////////////////////////////////////////////
RISEPel PathTracingIntegrator::IntegrateFromHit(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf_,
	const RISEPel& bsdfTimesCos_,
	bool considerEmission_,
	Scalar importance_,
	IRayCaster::RAY_STATE::RayType rayType_,
	unsigned int diffuseBounces_,
	unsigned int glossyBounces_,
	unsigned int transmissionBounces_,
	unsigned int translucentBounces_,
	unsigned int volumeBounces_,
	Scalar glossyFilterWidth_,
	bool smsPassedThroughSpecular_,
	bool smsHadNonSpecularShading_,
	PixelAOV* pAOV,
	Scalar bsdfMisPdf_,
	Scalar castRRCompensation_,
	const IObject* pNEESelfObject_,
	RISEPel* pDirectResult,
	bool enteredFromVolumeScatter_,
	bool lastScatterWasCameraDirect_
	) const
{
	const LightSampler* preparedLights = caster.GetLightSampler();
	const IMedium* globalMedium = scene.GetGlobalMedium();
	if( ( preparedLights && preparedLights->SceneHasFireMedia() ) ||
		( globalMedium && globalMedium->IsFireMedium() ) ) {
		bool expected = false;
		if( mFirePelDiagnosticEmitted.compare_exchange_strong( expected, true ) ) {
			GlobalLog()->PrintEasyWarning(
				"PathTracingIntegrator::IntegrateFromHit:: fire medium uses the approximate Pel preview; predictive output is spectral-only" );
		}
	}

	return IntegrateFromHitTemplated<PelTag>(
		rc, rast, firstHit, scene, caster, sampler, pRadianceMap,
		startDepth, initialIorStack, bsdfPdf_, bsdfTimesCos_,
		considerEmission_, importance_, rayType_, diffuseBounces_,
		glossyBounces_, transmissionBounces_, translucentBounces_,
		volumeBounces_, glossyFilterWidth_, smsPassedThroughSpecular_,
		smsHadNonSpecularShading_, pAOV, pDirectResult, PelTag{}, bsdfMisPdf_,
		castRRCompensation_, false, nullptr, false, pNEESelfObject_,
		enteredFromVolumeScatter_, lastScatterWasCameraDirect_ );
}


//////////////////////////////////////////////////////////////////////
// IntegrateFromHitForTag — tag-dispatched delegation to the (non-template)
// IntegrateFromHit / IntegrateFromHitNM, used by IntegrateRayTemplated for
// the medium-scatter continuation and the surface hand-off.  The SMS
// emission-suppression flags are always false (camera-ray entry), matching
// every original IntegrateRay* call site.
//////////////////////////////////////////////////////////////////////
template<class Tag>
typename SpectralValueTraits<Tag>::value_type
PathTracingIntegrator::IntegrateFromHitForTag(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf,
	const typename SpectralValueTraits<Tag>::value_type& bsdfTimesCos,
	bool considerEmission,
	Scalar importance,
	IRayCaster::RAY_STATE::RayType rayType,
	unsigned int diffuseBounces,
	unsigned int glossyBounces,
	unsigned int transmissionBounces,
	unsigned int translucentBounces,
	unsigned int volumeBounces,
	Scalar glossyFilterWidth,
	PixelAOV* pAOV,
	const Tag& tag,
	Scalar bsdfMisPdf,
	typename SpectralValueTraits<Tag>::value_type* pDirectResult,
	bool enteredFromVolumeScatter,
	bool lastScatterWasCameraDirect
	) const
{
	if constexpr ( SpectralValueTraits<Tag>::is_pel )
	{
		return IntegrateFromHit( rc, rast, firstHit, scene, caster, sampler,
			pRadianceMap, startDepth, initialIorStack, bsdfPdf, bsdfTimesCos,
			considerEmission, importance, rayType, diffuseBounces, glossyBounces,
			transmissionBounces, translucentBounces, volumeBounces, glossyFilterWidth,
			false, false, pAOV, bsdfMisPdf, 1, nullptr, pDirectResult,
			enteredFromVolumeScatter, lastScatterWasCameraDirect );
	}
	else
	{
		return IntegrateFromHitNM( rc, rast, firstHit, tag.nm, scene, caster, sampler,
			pRadianceMap, startDepth, initialIorStack, bsdfPdf, bsdfTimesCos,
			considerEmission, importance, rayType, diffuseBounces, glossyBounces,
			transmissionBounces, translucentBounces, volumeBounces, glossyFilterWidth,
			false, false, pAOV, bsdfMisPdf, 1, false, nullptr, false, nullptr,
			pDirectResult, enteredFromVolumeScatter, lastScatterWasCameraDirect );
	}
}


//////////////////////////////////////////////////////////////////////
// IntegrateRayTemplated — shared body of IntegrateRay / IntegrateRayNM.
//
// Intersects the camera ray, handles first-bounce medium transport,
// then delegates to IntegrateFromHit(NM) for the iterative path loop.
// Tag = PelTag (RGB) or NMTag (single wavelength).  HWSS is the separate
// hero-bundle IntegrateRayHWSS.
//////////////////////////////////////////////////////////////////////
template<class Tag>
typename SpectralValueTraits<Tag>::value_type
PathTracingIntegrator::IntegrateRayTemplated(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	PixelAOV* pAOV,
	typename SpectralValueTraits<Tag>::value_type* pDirectResult,
	const Tag& tag,
	bool* pPrimaryHit
	) const
{
	using Traits = SpectralValueTraits<Tag>;
	using Value = typename Traits::value_type;

	if constexpr ( Traits::is_pel ) {
		const LightSampler* preparedLights = caster.GetLightSampler();
		const IMedium* globalMedium = scene.GetGlobalMedium();
		if( ( preparedLights && preparedLights->SceneHasFireMedia() ) ||
			( globalMedium && globalMedium->IsFireMedium() ) ) {
			bool expected = false;
			if( mFirePelDiagnosticEmitted.compare_exchange_strong( expected, true ) ) {
				GlobalLog()->PrintEasyWarning(
					"PathTracingIntegrator::IntegrateRay:: fire medium uses the approximate Pel preview; predictive output is spectral-only" );
			}
		}
	}

	IORStack iorStack( 1.0 );
	// Seed from the camera-ray origin: if the camera sits inside a
	// dielectric (submerged camera, camera inside a medium volume), the
	// first boundary crossing must see bFromInside==true or the
	// DielectricSPF wrong-side test drops the transmission lobe entirely.
	// Opaque scenes skip in O(1) (`!cat.hasTrackableMedia`); scenes with
	// closed dielectrics pay one +Z probe when the camera is in free space.
	// Mirrors the eye-subpath seeding in BDPTIntegrator (GenerateEyeSubpath).
	// This unconditional seed also covers the fire branch's case (a camera
	// that starts inside an exact null-boundary medium volume), which it
	// used to seed only when the scene had null boundaries.
	IORStackSeeding::SeedFromPoint( iorStack, cameraRay.origin, scene, PTTagNm( tag ) );
	sampler.StartStream( 16 );

	// Intersect camera ray
	RayIntersection ri( cameraRay, rast );
	ri.geometric.bIsCameraRay = true;
	ri.geometric.pCamera = scene.GetCamera();
	scene.GetObjects()->IntersectRaySampled( ri, sampler );
	if( pPrimaryHit ) {
		*pPrimaryHit = ri.geometric.bHit;
	}
	if constexpr ( Traits::supports_aov ) {
		// Primary depth is independent of Accurate-mode albedo/normal
		// traversal.  Never replace this camera-ray range with a later
		// bounce segment.
		if( pAOV ) {
			RayIntersection aovHit( ri );
			Scalar aovDepth = 0.0;
			ResolvePrimaryAOVSurface( ri, rast, scene, sampler, aovHit, aovDepth );
			if( aovHit.geometric.bHit && scene.GetCamera() ) {
				aovDepth += BDPTCameraUtilities::ComputeNearClipDistance( *scene.GetCamera(), cameraRay.Dir() );
			}
			pAOV->primaryDepthCaptured = true;
			pAOV->depth = aovDepth;

			const bool aovUseFirstHit =
				( rc.aovPrefilterMode == OidnPrefilter::Fast );
			if( aovHit.geometric.bHit && aovUseFirstHit )
			{
				RayIntersectionGeometric aovGeom( aovHit.geometric );
				if( aovHit.pModifier && !aovHit.pUnresolvedMix ) aovHit.pModifier->Modify( aovGeom );
				EvaluateMaterialAOVGuides( aovHit, aovGeom,
					EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
		}
	}

	// Extract first-hit AOV data for the denoiser (Fast prefilter mode).
	// For delta / transparent surfaces (GetBSDF()==NULL) use white albedo
	// per OIDN documentation: those surfaces have no diffuse signature
	// and the beauty pass is pure illumination.
	//
	// Accurate prefilter mode SKIPS this hook and instead records inside
	// IntegrateFromHit at the first vertex where the shader's scatter
	// was non-delta (per-sample via ScatteredRay::isDelta).  Glass /
	// mirror are walked through naturally; rough dielectrics record at
	// the rough surface or behind it depending on each sample's Fresnel
	// decision.  See docs/OIDN.md (OIDN-P1-1) for the design.
	// AOV recording is compiled in for both AOV-capable tags: Pel and NM.
	// Callers that did not request auxiliaries pass a null PixelAOV.
	// Fast AOV capture above resolves through any leading exact null-boundary
	// chain without changing the transport intersection or stack.

	// Medium transport for first bounce
	const IObject* pMediumObject = 0;
	const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
		iorStack, &scene, pMediumObject );

	// Residual transmittance along an escape segment.  When the camera
	// ray escapes the scene through a medium (no scatter, no surface hit)
	// the env radiance below must be attenuated by the medium it crossed
	// (PBRT-v4 VolPathIntegrator: beta *= T_maj before the `if (!si)`
	// infinite-light branch).  Stays 1 (no-op) in vacuum.
	Value escapeTr = PTValueOne<Tag>();
	Value mediumSource = Traits::zero();

	if( pCurrentMedium )
	{
		const Scalar maxDist = ri.geometric.bHit
			? ( IsExactNullBoundaryMaterial( ri.pMaterial )
				? ri.geometric.surfaceRange : ri.geometric.range )
			: RISE_INFINITY;
		const LightSampler* pLS = caster.GetLightSampler();
		const bool bIndirectOnlyCamera = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
		const VolumeEmissionSegmentState volumeSegmentState =
			CurrentVolumeEmissionSegmentState();
		if constexpr ( !Traits::is_pel ) {
			const Scalar camAdd = PTFullSegmentAdditiveEmissionNM(
				*pCurrentMedium, cameraRay, maxDist, tag.nm, rc.random );
			const Scalar camChem = PTWeightedChemEmissionNM(
				*pCurrentMedium, cameraRay, maxDist, tag.nm, rc.random,
				IsSSSContainmentActive() ? 0 : pLS,
				volumeSegmentState, ri.firstAlphaPassRange );
			if( bIndirectOnlyCamera ) {
				if( pDirectResult ) *pDirectResult = *pDirectResult + ( camAdd + camChem );
			} else {
				mediumSource = mediumSource + camAdd + camChem;
			}
		}
		IndependentSampler mediumSampler( rc.random );
		// DL-247 ruling: at `max_volume_bounce 0` no scatter is permitted
		// at all, so the camera segment is not sampled and carries its
		// deterministic Beer-Lambert transmittance unless the medium has
		// active volume emission (e.g. hot fire thermal emission).
		const bool bScatterAllowed = stabilityConfig.maxVolumeBounce > 0 ||
			pCurrentMedium->HasActiveVolumeEmission( !Traits::is_pel );
		MediumSampleOutcome mso = { 0, false, 0, 0, false, false, 1.0 };
		if( bScatterAllowed ) {
			mso = PTSampleMediumDistance<Tag>(
				pCurrentMedium, cameraRay, maxDist, ri.geometric.bHit,
				IsSSSContainmentActive() ? 0 : pLS,
				volumeSegmentState.pivots, mediumSampler, tag,
				volumeSegmentState.competitionAvailable
					? ri.firstAlphaPassRange : RISE_INFINITY );
		}
		const Scalar t_m = mso.t;
		const bool scattered = mso.scattered;

		if( mso.zeroContrib )
		{
			// Equiangular strategy sampled a zero-density / out-of-bounds
			// point.  Scatter-measure sample with zero weight — do not
			// fall through to surface shading.
			return mediumSource;
		}

		// MERGE NOTE (fire branch x master).  Both sides replaced the old
		// single-scatter camera collision, differently:
		//  * master walks the camera-ray scatter chain here (the CAMERA-RAY
		//    VOLUMETRIC WALK below) and hands a surface hit to
		//    IntegrateFromHit;
		//  * the fire branch handles the first collision here and hands the
		//    CONTINUATION RAY (an un-hit record) to IntegrateFromHit, whose
		//    loop then marches every later segment with the fire estimators
		//    (thermal collision source and its volume-NEE MIS state, chem
		//    lines, exact null boundaries, the chromatic Pel preview).
		// Master's walk carries none of that volume-emission state, so a
		// collision takes the fire route whenever fire transport can be
		// involved -- the medium is a fire medium, or the prepared scene has
		// fire media, thermal volume emitters or exact null boundaries --
		// and master's walk otherwise.
		const bool bFireCollisionRoute = pCurrentMedium->IsFireMedium() ||
			( pLS && ( pLS->SceneHasFireMedia() ||
				pLS->HasVolumeEmission( !Traits::is_pel ) ||
				pLS->SceneHasNullBoundaries() ) );

		if( scattered && bFireCollisionRoute )
		{
			// Volume scatter on camera ray — handle inline and then
			// delegate continuation to IntegrateFromHit if we get a hit.
			const Point3 scatterPt = cameraRay.PointAtLength( t_m );
			const Vector3 wo = cameraRay.Dir();
			if constexpr ( Traits::is_pel ) {
				Value thermalEmission = PTEventThermalEmissionPel(
					*pCurrentMedium,cameraRay,maxDist,t_m,mso );
				const bool camCollisionCompetes =
					volumeSegmentState.competitionAvailable &&
					t_m < ri.firstAlphaPassRange;
				if( PTPositiveMagnitude(thermalEmission) > 0.0 && camCollisionCompetes ) {
					const Scalar logDistancePdf = mso.useExplicitThroughput ?
						mso.logCombinedPdf : pCurrentMedium->EvalLogDistancePdf(
							cameraRay,t_m,true,maxDist);
					const MISWeights::LogDensity logPMarch =
						MISWeights::VolumeEmissionMarchLogDensityAtCollision(
							volumeSegmentState,logDistancePdf,t_m);
					const Scalar pV = pLS ? pLS->VolumeEmissionPdf(
						*pCurrentMedium,scatterPt) : 0.0;
					const MISWeights::LogDensity logPV =
						MISWeights::MakeLogDensity(pV);
					thermalEmission = thermalEmission *
						MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
							logPMarch,logPV,camCollisionCompetes,
							volumeSegmentState.continuationSingular);
				}
				if( bIndirectOnlyCamera ) {
					if( pDirectResult ) *pDirectResult = *pDirectResult + thermalEmission;
				} else {
					mediumSource = mediumSource + thermalEmission;
				}
			} else {
				Scalar thermalEmission = PTEventThermalEmissionNM(
					*pCurrentMedium, cameraRay, maxDist, t_m, tag.nm, mso );
				const bool camCollisionCompetes =
					volumeSegmentState.competitionAvailable &&
					t_m < ri.firstAlphaPassRange;
				if( thermalEmission != 0.0 && camCollisionCompetes ) {
					const Scalar logDistancePdf = mso.useExplicitThroughput ?
						mso.logCombinedPdf : pCurrentMedium->EvalLogDistancePdfNM(
							cameraRay,t_m,true,maxDist,tag.nm);
					const MISWeights::LogDensity logPMarch =
						MISWeights::VolumeEmissionMarchLogDensityAtCollision(
							volumeSegmentState,logDistancePdf,t_m);
					const Scalar pV = pLS ? pLS->SpectralThermalVolumeEmissionPdf(
						*pCurrentMedium,scatterPt) : 0.0;
					const MISWeights::LogDensity logPV =
						MISWeights::MakeLogDensity(pV);
					thermalEmission *= MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
						logPMarch,logPV,camCollisionCompetes,
						volumeSegmentState.continuationSingular);
				}
				if( bIndirectOnlyCamera ) {
					if( pDirectResult ) *pDirectResult = *pDirectResult + thermalEmission;
				} else {
					mediumSource = mediumSource + thermalEmission;
				}
			}
			const PTMediumScatter<Tag> coeff = PTGetMediumScatter<Tag>( pCurrentMedium, scatterPt, tag );
			Value result = mediumSource;
			const Value medWeight = PTComputeMediumScatterWeight<Tag>(
				pCurrentMedium, cameraRay, t_m, maxDist, mso, coeff, tag );

			if( PTPositiveMagnitude( medWeight ) <= 0 ) {
				return result;
			}
			const bool volumeNEECompetes = !IsSSSContainmentActive() &&
				pLS && pLS->HasVolumeEmission( !Traits::is_pel ) &&
				( Traits::is_pel
					? MediumTransport::IsContinuationPhaseClosurePelPreflightAllowlisted( *pCurrentMedium )
					: MediumTransport::IsContinuationPhaseClosureNMPreflightAllowlisted( *pCurrentMedium ) );
#ifdef RISE_ENABLE_OPENPGL
			const Scalar volumeGuidingAlpha = volumeNEECompetes ?
				0.0 : rc.guidingAlpha;
			if( volumeNEECompetes && volumeGuidingAlpha != 0.0 ) {
				mCompetingMediumGuideAlphaNonzero.store(
					true,std::memory_order_relaxed);
			}
#endif
			const unsigned int effectiveMaxDepth =
				EffectivePathTracingMaxDepth( rc, mMaxPathDepth );
			const MediumContinuationAvailability mediumAvailability =
				ResolveMediumContinuationAvailability(
					1 < effectiveMaxDepth, 0, stabilityConfig );
			// The collision terminates the camera segment when either total/path
			// depth or the volume cap excludes this vertex (Phase 2 volume depth
			// model: a scatter is a vertex only while allowed, the same in Pel,
			// NM and HWSS).  Thermal pickup above remains valid; no NEE (light
			// or volume emission), guiding, continuation, surface, or
			// environment event may follow.
			if( !mediumAvailability.vertexAllowed ) {
				return result;
			}
			// From here on the camera collision is a vertex (1 < max_depth, inside
			// the volume cap); no availability test below could read false.
			assert( mediumAvailability.vertexAllowed && mediumAvailability.marchAllowed );

			Scalar phaseNM = 0.0;
			if constexpr ( !Traits::is_pel ) {
				phaseNM = tag.nm;
			}
			MediumTransport::CollisionPhaseClosure phaseClosure(
				*pCurrentMedium, scatterPt, phaseNM, !Traits::is_pel,
				volumeNEECompetes );
			const IPhaseFunction* pPhase = phaseClosure.Get();
			if constexpr ( !Traits::is_pel ) {
				if( !volumeNEECompetes && pLS &&
					pLS->HasVolumeEmission( true ) ) {
					mNonCompetingMediumFallbackVertexCount.fetch_add(
						1,std::memory_order_relaxed);
				}
			}
			VolumeEmissionVertexSample volumeVertexSample;
			bool volumeEndpointAttempted = false;
			Scalar counterfactualRRSurvival = 1.0;
			if constexpr ( !Traits::is_pel ) {
				counterfactualRRSurvival =
					PathTransportUtilities::RussianRouletteSurvivalProbability(
						0,stabilityConfig.rrMinDepth,
						stabilityConfig.rrThreshold,
						PTSurvivalMagnitude(medWeight),1.0);
				if( volumeNEECompetes && pPhase ) {
					mCompetingMediumVertexCount.fetch_add(
						1,std::memory_order_relaxed);
					if( counterfactualRRSurvival == 0.0 ) {
						mCompetingMediumZeroSurvivalObserved.store(
							true,std::memory_order_relaxed);
					} else if( counterfactualRRSurvival == 1.0 ) {
						mCompetingMediumUnitSurvivalObserved.store(
							true,std::memory_order_relaxed);
					} else {
						mCompetingMediumIntermediateSurvivalObserved.store(
							true,std::memory_order_relaxed);
					}
				}
				if( volumeNEECompetes && pPhase ) {
					pLS->SampleSpectralVolumeEmissionVertex(sampler,volumeVertexSample);
					volumeEndpointAttempted = volumeVertexSample.WasEndpointAttempted();
					if( volumeEndpointAttempted ) {
						mCompetingMediumEndpointAttemptCount.fetch_add(
							1,std::memory_order_relaxed);
					}
					const Scalar volumeLd =
						pLS->EvaluateSpectralVolumeDirectLightingFromPhaseClosureNM(
							scatterPt,wo,*pPhase,mediumAvailability,
							counterfactualRRSurvival,tag.nm,
							volumeVertexSample,pCurrentMedium,pMediumObject,&iorStack,
							1u >= stabilityConfig.maxVolumeBounce);
					const Scalar volEmitDirect = medWeight * volumeLd;
					if( bIndirectOnlyCamera ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + volEmitDirect;
					} else {
						result = result + volEmitDirect;
					}
				}
			} else {
				if( volumeNEECompetes && pPhase ) {
					mCompetingMediumVertexCount.fetch_add(
						1,std::memory_order_relaxed);
					pLS->SampleVolumeEmissionVertex(sampler,volumeVertexSample);
					volumeEndpointAttempted = volumeVertexSample.WasEndpointAttempted();
					if( volumeEndpointAttempted ) {
						mCompetingMediumEndpointAttemptCount.fetch_add(
							1,std::memory_order_relaxed);
					}
					const RISEPel volumeLd =
						pLS->EvaluateVolumeDirectLightingFromPhaseClosurePel(
							scatterPt,wo,*pPhase,mediumAvailability,
							medWeight,0,stabilityConfig.rrMinDepth,
							stabilityConfig.rrThreshold,1.0,
							volumeVertexSample,pCurrentMedium,pMediumObject,&iorStack,
							1u >= stabilityConfig.maxVolumeBounce);
					const RISEPel volEmitDirect = medWeight * volumeLd;
					if( bIndirectOnlyCamera ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + volEmitDirect;
					} else {
						result = result + volEmitDirect;
					}
				}
			}

			// NEE at scatter point.  GUI render modes P2b `indirect` fix
			// (review-p2b P2-e): this in-scattering NEE is on the PRIMARY
			// camera-ray segment -- the medium/volumetric analog of the
			// depth==0 surface vertex the loop's own NEE gate (see
			// SetIndirectOnly's doc) suppresses.  There is no explicit
			// `depth` variable at this call site (it runs before the main
			// loop's first iteration), so the camera-visible rule applies
			// unconditionally here rather than via a depth comparison: a
			// camera ray that scatters in fog before ever reaching a
			// surface is exactly the "direct light at the camera-visible
			// point" case indirect-only must suppress -- otherwise a camera
			// in fog with a lamp still shows the direct single-scatter
			// glow.  Still EVALUATED (same RNG consumption/shadow-ray cost
			// as every other mode, matching the surface site's lockstep
			// contract) so the sampler stream stays in lockstep across
			// modes; the contribution goes to `pDirectResult` instead.
			if( pLS && pPhase )
			{
				Value Ld = PTEvaluateInScattering<Tag>(
					scatterPt, wo, pCurrentMedium, pPhase, caster, pLS,
					sampler, rast, pMediumObject, tag, &iorStack,
					/*pMediumStack*/ &iorStack );
				if( PTPositiveMagnitude( Ld ) > 0 )
				{
					Value directContrib = medWeight * Ld;
					directContrib = ClampContribution( directContrib,
						stabilityConfig.directClamp );
					if( !EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) ) {
						result = result + directContrib;
					} else if( pDirectResult ) {
						*pDirectResult = *pDirectResult + directContrib;
					}
				}
			}

			// Sample phase function for continuation
			if( !pPhase ) {
				return result;
			}

			Vector3 wi = pPhase->Sample( wo, sampler );
			Scalar phasePdf = Traits::is_pel ?
				pPhase->PdfProposal( wo, wi ) : pPhase->Pdf( wo, wi );
			Scalar effectivePdf = phasePdf;

#ifdef RISE_ENABLE_OPENPGL
			// The camera-first volume collision is the depth-zero twin of the
			// iterative medium loop's guiding branch.  It must use the same
			// retained collision closure for the HG product, phase evaluation,
			// and continuation density; otherwise the first visible fire scatter
			// silently bypasses guiding while later scatters do not.
			if( rc.pGuidingField &&
				rc.pGuidingField->IsTrained() &&
				volumeGuidingAlpha > 0 )
			{
				static thread_local Implementation::GuidingVolumeDistributionHandle
					cameraVolumeGuideHandle;
				if( rc.pGuidingField->InitVolumeDistribution(
						cameraVolumeGuideHandle, scatterPt, sampler.Get1D() ) )
				{
					const Scalar meanCosine = pPhase->GetMeanCosine();
					if( fabs( meanCosine ) > 1e-6 ) {
						rc.pGuidingField->ApplyHGProduct(
							cameraVolumeGuideHandle, wo, meanCosine );
					}

					const Scalar alpha = volumeGuidingAlpha;
					if( PathTransportUtilities::ShouldUseGuidedSample(
							alpha, sampler.Get1D() ) )
					{
						if( volumeNEECompetes ) {
							mCompetingMediumGuideSampleCount.fetch_add(
								1,std::memory_order_relaxed);
						}
						Scalar guidePdf = 0;
						const Scalar guidedDirU = sampler.Get1D();
						const Scalar guidedDirV = sampler.Get1D();
						const Vector3 guidedDir = rc.pGuidingField->SampleVolume(
							cameraVolumeGuideHandle,
							Point2( guidedDirU, guidedDirV ), guidePdf );
						if( guidePdf > 0 ) {
							wi = guidedDir;
							phasePdf = Traits::is_pel ?
								pPhase->PdfProposal(wo,wi) : pPhase->Pdf(wo,wi);
						}
						effectivePdf = PathTransportUtilities::GuidingSelectedMixturePdf(
							alpha, guidePdf, phasePdf, true );
					} else {
						const Scalar guidePdf = rc.pGuidingField->PdfVolume(
							cameraVolumeGuideHandle, wi );
						effectivePdf = PathTransportUtilities::GuidingSelectedMixturePdf(
							alpha, guidePdf, phasePdf, false );
					}
				}
			}
#endif

			if( !PathTransportUtilities::IsPositiveFiniteDensity( effectivePdf ) ) {
				return result;
			}

			Value volThroughput;
			Scalar pelCameraRRSurvival = 1.0;
			if constexpr ( Traits::is_pel ) {
				volThroughput = medWeight * (pPhase->EvaluatePel(wo,wi) *
					(1.0/effectivePdf));
				if( volumeNEECompetes ) {
					pelCameraRRSurvival =
						PathTransportUtilities::RussianRouletteSurvivalProbability(
							0,stabilityConfig.rrMinDepth,
							stabilityConfig.rrThreshold,
							PTSurvivalMagnitude(volThroughput),1.0);
					if( sampler.Get1D() >= pelCameraRRSurvival ) {
						return result;
					}
					if( pelCameraRRSurvival < 1.0 ) {
						volThroughput = PTDivByScalar(
							volThroughput,pelCameraRRSurvival);
					}
				}
			} else {
				volThroughput = medWeight * pPhase->Evaluate(wo,wi) / effectivePdf;
				// Sample the exact survival mass already recorded in the
				// NEE-vs-march density. Recomputing it from volThroughput
				// would use the separately rounded
				// (medWeight*phaseVal)/phasePdf value and can differ by an
				// ULP even for a normalized phase closure.
				if( sampler.Get1D() >= counterfactualRRSurvival ) {
					return result;
				}
				if( counterfactualRRSurvival < 1.0 ) {
					volThroughput = PTDivByScalar(
						volThroughput,counterfactualRRSurvival);
				}
			}

			const Ray scatteredRay( scatterPt, wi );
			// Start the iterative loop from the continuation ray itself.  Its
			// un-hit record makes the first iteration march the outgoing medium
			// segment before considering a surface or environment.  This is required
			// for Pel as well as NM: direct-intersecting the Pel ray would silently
			// skip every downstream collision and source event.
			RayIntersection continuation( scatteredRay, rast );
			const Scalar actualCameraRR = Traits::is_pel ?
				pelCameraRRSurvival : counterfactualRRSurvival;
			const Scalar marchDirectionPdf = phasePdf * actualCameraRR;
			if( volumeNEECompetes ) {
				const Scalar retainedPhasePdf = Traits::is_pel ?
					pPhase->PdfProposal(wo,wi) : pPhase->Pdf(wo,wi);
				const Scalar expectedReachPdf = retainedPhasePdf * actualCameraRR;
				if( retainedPhasePdf != phasePdf ||
					marchDirectionPdf != expectedReachPdf ) {
					mCompetingMediumReachPdfMismatch.store(
						true,std::memory_order_relaxed);
				}
			}
			const VolumeEmissionSegmentState downstreamVolumeState(
				volumeEndpointAttempted,false,
				volumeEndpointAttempted && volumeVertexSample.HasPivots() ?
					&volumeVertexSample.Pivots() : 0,
				marchDirectionPdf,0.0,0.0,scatterPt,true);
			Value continuationResult;
			Value continuationDirect = Traits::zero();
			{
				const VolumeEmissionSegmentStateScope volumeStateScope(
					downstreamVolumeState);
				continuationResult = IntegrateFromHitForTag<Tag>(
					rc, rast, continuation, scene, caster,
					sampler, pRadianceMap,
					// VOLUME-DEPTH RULE: an allowed camera scatter consumed no
					// depth, so the continuation's first surface is depth 0
					// (only a vertex reaches here, so 1 < maxDepth).  Its
					// stream: `enteredFromVolumeScatter` opens
					// PTVolumeWalkStream( 0, 1 ) -- stream 16 holds this
					// camera vertex's own NEE/phase/roulette draws.
					0u,
					iorStack, effectivePdf,
					Traits::zero(), true, 1.0,
					IRayCaster::RAY_STATE::eRayDiffuse,
					0, 0, 0, 0, 1, 0,
					// DL-74: `effectivePdf` above is the true sampling
					// density (the guided mixture when volume guiding
					// fired); the MIS partner volume NEE weighted against
					// is the raw phase density.
					pAOV, tag, phasePdf,
					pDirectResult ? &continuationDirect : nullptr,
					/*enteredFromVolumeScatter=*/true,
					/*lastScatterWasCameraDirect=*/true );
			}
			if( pDirectResult ) {
				*pDirectResult = *pDirectResult + volThroughput * continuationDirect;
			}
			return result + volThroughput * continuationResult;
		}
		else if( scattered )
		{
			// ============================================================
			// CAMERA-RAY VOLUMETRIC WALK
			//
			// The camera ray scattered in a participating medium before
			// reaching any surface.  This is the medium analogue of the
			// `if( scattered && volumeBounces < maxVolumeBounce )` block in
			// IntegrateFromHitTemplated, and it exists as a separate site
			// only because that loop is entered FROM A HIT: there is no
			// RayIntersection to hand it until this walk finds a surface.
			//
			// It used to handle exactly ONE scatter -- NEE, sample the
			// phase function, then either delegate to
			// IntegrateFromHitForTag (the continuation hit a surface) or
			// TERMINATE with a deterministic Beer-Lambert escape factor
			// times the environment.  That terminal branch dropped the
			// "scatter AGAIN" event entirely, so the estimator lost the
			// whole multiple-scatter tail: order tau*tau' of the signal,
			// which is ~0.4 % on a thin column but 12 % on a tau = 0.4 fog
			// box with the camera inside it (VolumeEnvFurnaceTest cells
			// 1-3 vs 4-6).  The walk below continues instead.
			//
			// ESTIMATOR.  The ordinary volumetric random walk, over scatter
			// events k = 1, 2, ...:
			//
			//   T_1     = Tr(camera segment) * sigma_s / p_dist       (medWeight)
			//   L      += T_k * Ld_NEE(x_k)                                 (a)
			//   T_k    *= phase(wo,wi) / phasePdf   [then RR compensation]  (b)
			//   trace the phase-sampled ray from x_k and sample the medium
			//   along it, up to the first surface (or to infinity on a miss):
			//     scatter          -> T_{k+1} = T_k * medWeight, loop with k+1
			//     no scatter, hit  -> L += T_k * (Tr/pSurvival)
			//                              * IntegrateFromHitForTag(...)   (d)
			//     no scatter, miss -> L += T_k * (Tr/pSurvival) * w_phase * L_env  (c)
			//   At the bounce cap nothing is sampled: (c)/(d) carry the
			//   segment's deterministic Tr instead of Tr/pSurvival
			//   (`max_volume_bounce` is a Neumann-series truncation order;
			//   DL-247's ruling).
			//
			// (c) has the SAME EXPECTATION as the deterministic escape it
			// replaces -- for a bounded medium the no-scatter event has
			// probability Tr and weight Tr/pSurvival == 1, so E[(c)] is the
			// old `T_k * Tr * env` exactly.  The whole of the fix is that
			// the complementary event (probability 1 - Tr) now continues
			// the walk instead of being discarded.
			//
			// (d) used to hand the phase-sampled ray to
			// IntegrateFromHitForTag WITHOUT sampling the segment in front
			// of the surface -- as if it crossed vacuum: no attenuation and
			// no chance to scatter.  A furnace with zero absorption cannot
			// see that (skipping the attenuation AND the in-scatter cancel
			// exactly when L == L_env everywhere), which is why
			// VolumeEnvFurnaceTest never did; the camera-inside vs
			// camera-outside absorbing box of
			// tests/MediumInsideOutsideInvariantTest.cpp read 1.84 (DL-247).
			//
			// MIS INVARIANT -- holds at EVERY k, which is what makes this a
			// furnace rather than an approximation.  (a) is env-NEE,
			// MIS-weighted against the phase pdf inside
			// MediumTransport::EvaluateInScattering; (c) is that same
			// strategy's phase-sampled partner and carries the
			// complementary weight (full derivation at the escape site
			// below).  Extending the walk to N scatters therefore means
			// extending the PAIR to every scatter vertex, not just the
			// first -- a continuation that re-scattered and then escaped is
			// weighted against the pdf of the LAST phase sample (`walkPdf`),
			// which is the density the NEE at that same last vertex weighed
			// itself against.
			//
			// LOOP INVARIANTS:
			//   `result`      radiance estimated so far.
			//   `throughput`  path weight from the camera through the LAST
			//                 phase sample -- the factor multiplying
			//                 anything `walkRay` goes on to see.
			//   `walkRay`     the ray currently being followed; `walkMso` /
			//                 `walkT` are the medium-sampling outcome along
			//                 it, always with `scattered == true` at the top
			//                 of the loop body.
			//   `walkPdf`     solid-angle pdf of `walkRay`'s direction (0 on
			//                 the camera segment, which has no phase sample
			//                 behind it and never reaches the env branch).
			//   `volumeBounces` scatter events already COMPLETED.
			//   `pCurrentMedium` is LOOP-INVARIANT.  Every scatter point the
			//                 walk visits lies strictly BEFORE the first
			//                 surface along its ray (the distance is sampled
			//                 up to that surface), so no boundary is ever
			//                 crossed and the IOR stack -- hence
			//                 MediumTracking's answer -- cannot change.  A
			//                 continuation that reaches a surface hands off
			//                 to IntegrateFromHitForTag, which re-derives the
			//                 medium for itself.
			//
			// TERMINATION.  `stabilityConfig.maxVolumeBounce` (64) and
			// Russian roulette, both driven exactly as the main loop drives
			// them: `EvaluateRussianRoulette( depth + volumeBounces, ... )`
			// with depth == 0 on the camera segment, and `importance` == 1
			// (the camera-entry value every IntegrateFromHit* call site
			// passes).  At the bounce cap the walk falls back to the old
			// deterministic Beer-Lambert escape rather than dropping the
			// tail, so the cap degrades to the PREVIOUS behaviour instead
			// of to black.
			//
			// INDIRECT-ONLY ROUTING.  Scatter 1 is the camera-visible
			// vertex: its NEE and its phase-sampled env partner are the
			// "direct light at the camera-visible point" that indirect-only
			// must suppress (see SetIndirectOnly's doc and the original
			// single-scatter comment this block replaces).  Scatters 2..N
			// are genuine MULTIPLE scattering -- indirect by construction --
			// and are kept, mirroring the main loop, whose volume NEE is
			// likewise ungated.  Both are still EVALUATED in every mode so
			// the sampler stream stays in lockstep; only the routing of the
			// contribution differs.
			// ============================================================
			const bool bIndirectOnly = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
			const unsigned int rrMinDepth = stabilityConfig.rrMinDepth;
			const Scalar rrThreshold = stabilityConfig.rrThreshold;

			// `mediumSource` is the camera segment's additive medium source
			// (spectral only; identically zero for Pel on this route).
			Value result = mediumSource;
			Value throughput = PTValueOne<Tag>();
			Ray walkRay = cameraRay;
			MediumSampleOutcome walkMso = mso;
			Scalar walkT = t_m;
			Scalar walkPdf = 0;
			unsigned int volumeBounces = 0;

			// VOLUME-DEPTH RULE (see the main loop's `mediumAvailability`):
			// every scatter of this walk sits at depth 0, a full vertex only
			// while `0 + 1 < maxDepth`.  At maxDepth 1 the camera collision
			// is terminal (no NEE, no continuation), as in the fire route.
			if( !( 1 < EffectivePathTracingMaxDepth( rc, mMaxPathDepth ) ) ) {
				return result;
			}

			for( ;; )
			{
				// DL-247: a stream of its own per scatter event -- see
				// PTVolumeWalkStream.
				sampler.StartStream( PTVolumeWalkStream( 0, volumeBounces ) );

				//
				// --- scatter event k == volumeBounces + 1 ---------------
				//
				const Point3 scatterPt = walkRay.PointAtLength( walkT );
				const Vector3 wo = walkRay.Dir();
				const PTMediumScatter<Tag> coeff = PTGetMediumScatter<Tag>( pCurrentMedium, scatterPt, tag );
				const Value medWeight = PTComputeMediumScatterWeight<Tag>(
					pCurrentMedium, walkRay, walkT, maxDist, walkMso, coeff, tag );

				if( PTPositiveMagnitude( medWeight ) <= 0 ) {
					// Degenerate scatter vertex.  At k == 1 `result` is still
					// zero, so this is the original `return Traits::zero()`.
					return result;
				}

				throughput = throughput * medWeight;

				// The collision's phase closure (fire branch: the exact
				// closure retained for this collision, wavelength-bound
				// for NM; an ordinary medium hands back its own phase
				// function).  NEE and the continuation both use it.
				Scalar phaseNM = 0.0;
				if constexpr ( !Traits::is_pel ) {
					phaseNM = tag.nm;
				}
				MediumTransport::CollisionPhaseClosure phaseClosure(
					*pCurrentMedium, scatterPt, phaseNM, !Traits::is_pel,
					false );
				const IPhaseFunction* pPhase = phaseClosure.Get();

				// NEE at the scatter point.
				if( pLS && pPhase )
				{
					// DL-09: `&iorStack` -- see the in-loop volume twin.
					Value Ld = PTEvaluateInScattering<Tag>(
						scatterPt, wo, pCurrentMedium, pPhase, caster, pLS,
						sampler, rast, pMediumObject, tag, &iorStack,
						/*pMediumStack*/ &iorStack );
					if( PTPositiveMagnitude( Ld ) > 0 )
					{
						Value directContrib = throughput * Ld;
						directContrib = ClampContribution( directContrib,
							stabilityConfig.directClamp );
						if( !bIndirectOnly || volumeBounces > 0 ) {
							result = result + directContrib;
						} else if( pDirectResult ) {
							*pDirectResult = *pDirectResult + directContrib;
						}
					}
				}

				// Sample the phase function for the continuation.
				if( !pPhase ) {
					return result;
				}

				const Vector3 wi = pPhase->Sample( wo, sampler );
				const Scalar phasePdf = pPhase->Pdf( wo, wi );
				if( phasePdf <= NEARZERO ) {
					return result;
				}

				// DL-109: this walk trains optimal-MIS the same way
				// IntegrateFromHitTemplated's own in-loop volume vertex
				// does (DL-84) -- one AccumulateCount per phase-sampled
				// attempt, placed BEFORE Russian roulette so an
				// RR-terminated attempt is still counted.  The paired
				// Accumulate happens below, at whichever env escape or
				// bounce-cap closure this vertex's continuation reaches
				// (see `trainedPhaseVal`) -- an earlier vertex in a
				// multi-scatter chain is superseded by the next one's
				// `trainedPhaseVal` exactly as DL-84's sibling site
				// overwrites `bsdfTimesCos` each iteration.
				if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
				{
					const_cast<OptimalMISAccumulator*>( rc.pOptimalMIS )->AccumulateCount(
						rast.x, rast.y, kTechniqueBSDF );
				}

				const Scalar phaseVal = pPhase->Evaluate( wo, wi );
				// Preserve the per-variant arithmetic exactly: the Pel path
				// builds RISEPel(s,s,s) and multiplies channel-wise; the NM
				// path evaluates `throughput * phaseVal / phasePdf`
				// left-to-right (multiply-then-divide).  These differ at the
				// ULP level, so the two forms are kept distinct rather than
				// unified.
				if constexpr ( Traits::is_pel ) {
					throughput = throughput * RISEPel(
						phaseVal / phasePdf, phaseVal / phasePdf, phaseVal / phasePdf );
				} else {
					throughput = throughput * phaseVal / phasePdf;
				}

				// DL-109: track this vertex's own RR survival probability
				// so the trained moment (`trainedPhaseVal` below) is the
				// REALIZED, post-RR quantity `phaseVal / q` -- the DL-84
				// round-7 convention -- rather than the pre-RR value.
				Scalar phaseRrSurvivalProb = 1.0;

				// Russian roulette on the volume scatter -- same call, same
				// arguments, same ordering as the main loop's volume RR.
				{
					const PathTransportUtilities::RussianRouletteResult rr =
						PathTransportUtilities::EvaluateRussianRoulette(
							volumeBounces,
							rrMinDepth, rrThreshold,
							PTSurvivalMagnitude( throughput ),
							1.0,
							sampler.Get1D() );
					if( rr.terminate ) {
						return result;
					}
					if( rr.survivalProb < 1.0 ) {
						throughput = PTDivByScalar( throughput, rr.survivalProb );
						phaseRrSurvivalProb = rr.survivalProb;
					}
				}

				// DL-109: the realized (post-RR) phase value at THIS
				// vertex.  Consumed by the Accumulate call below only if
				// THIS vertex's continuation is the one that escapes to
				// the environment; otherwise it is superseded by the next
				// iteration's own value, or the walk ends without ever
				// consuming it (a counted zero for this technique).
				const Scalar trainedPhaseVal = phaseVal / phaseRrSurvivalProb;

				walkRay = Ray( scatterPt, wi );
				walkPdf = phasePdf;
				volumeBounces++;

				//
				// --- follow the continuation ---------------------------
				//
				RayIntersection ri2( walkRay, rast );
				ri2.geometric.pCamera = scene.GetCamera();
				scene.GetObjects()->IntersectRaySampled( ri2, sampler );

				const Scalar maxDist = ri2.geometric.bHit ? ri2.geometric.range : RISE_INFINITY;

				// Fire branch: an emissive medium's additive source along
				// this continuation segment (spectral only, as on the
				// camera segment and in the main loop).  It is a
				// full-segment estimator, independent of the collision
				// sampling below and of the bounce cap.
				if constexpr ( !Traits::is_pel ) {
					const Scalar additiveEmission = PTFullSegmentAdditiveEmissionNM(
						*pCurrentMedium, walkRay, maxDist, tag.nm, rc.random );
					const Scalar chemEmission = PTFullSegmentChemEmissionNM(
						*pCurrentMedium, walkRay, maxDist, tag.nm, rc.random );
					result = result + throughput * ( additiveEmission + chemEmission );
				}

				Value escapeWeight;
				if( volumeBounces < stabilityConfig.maxVolumeBounce )
				{
					const MediumSampleOutcome mso2 = PTSampleMediumDistance<Tag>(
						pCurrentMedium, walkRay, maxDist, ri2.geometric.bHit,
						IsSSSContainmentActive() ? 0 : pLS,
						/*sharedPivots*/ 0, mediumSampler, tag );

					if( mso2.zeroContrib ) {
						// Equiangular strategy sampled a zero-density point:
						// a scatter-measure sample with zero weight.  Same
						// disposition as the two sites above -- stop, keeping
						// what the walk has already estimated.
						return result;
					}

					if( mso2.scattered ) {
						walkMso = mso2;
						walkT = mso2.t;
						continue;			// next scatter event
					}

					if( ri2.geometric.bHit )
					{
						// Surface hit through medium (analog no-scatter survival).
						// SampleDistance already drew "reach the surface"; that
						// survival event carries Beer-Lambert.  Apply only the
						// per-channel weight Tr / pSurvival (deterministic no-scatter
						// survival pdf; = 1 for monochrome/NM homogeneous) so we don't
						// double-count attenuation.
						// (Fire branch: PTNoScatterSurvivalWeight is that
						// weight; for scalar NM the T_det/P_0 ratio cancels
						// exactly and only the strategy-selection mass is
						// left.)
						const Value survivalWeight = PTNoScatterSurvivalWeight<Tag>(
							pCurrentMedium, walkRay, ri2.geometric.range,
							mso2.noScatterPdfScale, tag );

						Value directAtHit = Traits::zero();
						const Value hitResult = IntegrateFromHitForTag<Tag>( rc, rast, ri2, scene, caster,
							sampler, pRadianceMap, 0, iorStack, walkPdf,
							Traits::zero(), true, 1.0,
							IRayCaster::RAY_STATE::eRayDiffuse,
							0, 0, 0, 0, volumeBounces, 0,
							pAOV, tag, walkPdf,
							pDirectResult ? &directAtHit : nullptr,
							// B1: the hit vertex takes PTVolumeWalkStream( 0,
							// volumeBounces ) -- scatter k drew from stream k-1,
							// so stream `volumeBounces` is still unused.  Stream
							// 16 (start depth 0) is the camera vertex's.
							/*enteredFromVolumeScatter=*/true,
							/*lastScatterWasCameraDirect=*/( volumeBounces == 1 ) );
						if( pDirectResult ) {
							*pDirectResult = *pDirectResult + throughput * survivalWeight * directAtHit;
						}

						return result + throughput * survivalWeight * hitResult;
					}

					// Ray escapes the scene through the medium (analog no-scatter survival).
					escapeWeight = PTNoScatterSurvivalWeight<Tag>(
						pCurrentMedium, walkRay, RISE_INFINITY,
						mso2.noScatterPdfScale, tag );
				}
				else
				{
					if( ri2.geometric.bHit )
					{
						const Value Tr = PTEvalTransmittance<Tag>(
							pCurrentMedium, walkRay, ri2.geometric.range, tag );
						Value directAtHit = Traits::zero();
						const Value hitResult = IntegrateFromHitForTag<Tag>( rc, rast, ri2, scene, caster,
							sampler, pRadianceMap, 0, iorStack, walkPdf,
							Traits::zero(), true, 1.0,
							IRayCaster::RAY_STATE::eRayDiffuse,
							0, 0, 0, 0, volumeBounces, 0,
							pAOV, tag, walkPdf,
							pDirectResult ? &directAtHit : nullptr,
							/*enteredFromVolumeScatter=*/true,	// B1: see above
							/*lastScatterWasCameraDirect=*/( volumeBounces == 1 ) );
						if( pDirectResult ) {
							*pDirectResult = *pDirectResult + throughput * Tr * directAtHit;
						}

						return result + throughput * Tr * hitResult;
					}

					// Bounce cap reached.  Close the path with the
					// deterministic Beer-Lambert escape -- the estimator
					// this whole block replaced -- so the cap loses only the
					// tail beyond it rather than the escape as well.
					escapeWeight = PTEvalTransmittance<Tag>(
						pCurrentMedium, walkRay, RISE_INFINITY, tag );
				}

				// Environment for the escaped volume-scattered ray.
				//
				// MIS PARTNER RULE -- volume twin of the surface-escape block
				// in IntegrateFromHitTemplated (read that block's doc first;
				// this is the same rule on the camera-ray medium-scatter
				// path).  The NEE call at the scatter vertex this ray left
				// (PTEvaluateInScattering -> MediumTransport::
				// EvaluateInScattering -> LightSampler::EvaluateDirectLighting
				// with isVolumeScatter=true) runs the env-NEE strategy and
				// MIS-weights it against the PHASE pdf: EvaluateDirectLighting's
				// env block calls pMaterial->Pdf(), and pMaterial there is
				// MediumTransport's MediumScatterMaterial, whose Pdf() forwards
				// straight to IPhaseFunction::Pdf.  This phase-sampled env hit
				// is that strategy's MIS partner and must carry the
				// complementary weight.  It used to be added at weight 1, so the
				// two env strategies summed to 1 + w_nee instead of 1.  For an
				// isotropic phase function in a uniform environment
				// envPdf == phasePdf == 1/(4 pi), so w_nee = 0.5 and the
				// single-scatter env term was over-counted by 50 %.
				//
				// `walkPdf` is the pdf of the LAST phase sample, i.e. of the
				// very vertex whose NEE this partners -- which is why it is
				// carried across iterations rather than recomputed.
				//
				// Argument-order note: the NEE side evaluates
				// pPhase->Pdf( envDir, wo ) while this side has
				// pPhase->Pdf( wo, wi ).  Both concrete phase functions
				// (IsotropicPhaseFunction, HenyeyGreensteinPhaseFunction) depend
				// on the two directions only through Dot(wi, wo), which is
				// symmetric, so the two densities agree exactly and the MIS
				// partition closes.
				//
				// Delta guard: RISE has no delta phase function -- both
				// implementations return a finite density -- and `phasePdf >
				// NEARZERO` was already required to reach this point, so the
				// `walkPdf > 0` test below is a formality kept for textual
				// parallelism with the surface site (where `bsdfPdf > 0` really
				// does select the "delta lobe keeps full weight" arm).
				//
				// DL-109 (2026-09-17): optimal-MIS TRAINING IS now
				// accumulated here (the block below, gated on `envPdf > 0`
				// alongside the weight) -- this comment used to say the
				// opposite and left this walk untrained, the same
				// training-input gap DL-84 closed at the OTHER volume
				// vertex (IntegrateFromHitTemplated's in-loop one).  See
				// `trainedPhaseVal`'s derivation a few dozen lines above
				// for the realized-moment numerator this site trains.
				//
				// The env escape after scatter 1 is the camera-visible
				// vertex's direct partner and follows the indirect-only
				// routing; after scatter 2 or later it is multiple
				// scattering and is kept in every mode.
				const bool bDirectPartner = ( volumeBounces == 1 );
				if( ( !bIndirectOnly || !bDirectPartner || pDirectResult )
				 && !PTSoloSuppressEnvironment( caster ) && scene.GetGlobalRadianceMap() ) {
					Value envRadiance = PTEvalRadianceMap<Tag>(
						scene.GetGlobalRadianceMap(), walkRay, rast, tag );

					// MIS weight for the phase-sampled environment hit.
					if( pLS && walkPdf > 0 )
					{
						const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
						if( pES )
						{
							const Scalar envPdf = pES->Pdf( walkRay.Dir() );
							if( envPdf > 0 )
							{
								// DL-109/DL-124: train the optimal-MIS moment
								// for THIS vertex's phase-sampled escape.
								// `trainedPhaseVal` is the realized (post-RR)
								// phase value at the vertex that produced
								// `walkRay` (DL-84's convention); `escapeWeight`
								// (Tr/pSurvival along the escape segment, or
								// the deterministic Beer-Lambert term at the
								// bounce cap) is folded in too, matching its
								// NEE partner's own EvalShadowTransmittance
								// (DL-124) -- both are already computed above
								// for the real image contribution, so this is
								// purely additive to the trained moment.
								if( rc.pOptimalMIS && !rc.pOptimalMIS->IsReady() )
								{
									const Scalar fLum = PTPositiveMagnitude(
										envRadiance * trainedPhaseVal * escapeWeight );
									const Scalar f2 = fLum * fLum;
									if( f2 > 0 && walkPdf > 0 )
									{
										const_cast<OptimalMISAccumulator*>(rc.pOptimalMIS)->Accumulate(
											rast.x, rast.y,
											f2, walkPdf, kTechniqueBSDF );
									}
								}

								Scalar w_phase;
								if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
								{
									const Scalar alpha = rc.pOptimalMIS->GetAlpha( rast.x, rast.y );
									w_phase = MISWeights::OptimalMIS2Weight( walkPdf, envPdf, alpha );
								}
								else
								{
									w_phase = PowerHeuristic( walkPdf, envPdf );
								}
								envRadiance = envRadiance * w_phase;
							}
						}
					}

					const Value volumeEnv = throughput * escapeWeight * envRadiance;
					if( bIndirectOnly && bDirectPartner ) {
						if( pDirectResult ) *pDirectResult = *pDirectResult + volumeEnv;
					} else {
						result = result + volumeEnv;
					}
				}
				return result;
			}
		}
		else if( ri.geometric.bHit )
		{
			// Surface hit through medium (analog no-scatter survival).
			// SampleDistance already drew "reach the surface"; that survival
			// event carries Beer-Lambert.  IntegrateFromHit starts with
			// throughput=1, so we scale its result by only the per-channel weight
			// Tr / pSurvival (deterministic no-scatter survival pdf; = 1 for
			// monochrome/NM homogeneous) rather than Tr, which would double-count
			// attenuation.
			if( !ri.geometric.bHit ) {
				return Traits::zero();
			}

			Value directAtHit = Traits::zero();
			const Value hitResult = IntegrateFromHitTemplated<Tag>( rc, rast, ri, scene, caster,
				sampler, pRadianceMap, 0, iorStack,
				0, Traits::zero(), true, 1.0,
				IRayCaster::RAY_STATE::eRayView,
				0, 0, 0, 0, 0, 0, false, false,
				pAOV, pDirectResult ? &directAtHit : nullptr, tag );
			// DL-247: an unsampled segment (`max_volume_bounce 0`, non-fire
			// medium) carries its deterministic transmittance instead.
			const Value survivalWeight = bScatterAllowed ?
				PTNoScatterSurvivalWeight<Tag>(
					pCurrentMedium,cameraRay,maxDist,mso.noScatterPdfScale,tag ) :
				PTEvalTransmittance<Tag>( pCurrentMedium, cameraRay, maxDist, tag );
			if( pDirectResult ) {
				*pDirectResult = *pDirectResult + survivalWeight * directAtHit;
			}
			return PTCombineMediumSource<Tag>( mediumSource, survivalWeight * hitResult );
		}
		else
		{
			// !scattered && !ri.geometric.bHit: the camera ray escapes the
			// scene through the medium (analog no-scatter survival).  The
			// escape survival event already carries the Beer-Lambert factor via
			// its probability, so store only the per-channel weight Tr /
			// pSurvival (deterministic no-scatter survival pdf; = 1 for
			// monochrome/NM homogeneous) for the env radiance below —
			// multiplying the full Tr would double-count attenuation.
			// DL-247: deterministic transmittance when the segment was not
			// sampled (`max_volume_bounce 0`, non-fire medium).
			escapeTr = bScatterAllowed ?
				PTNoScatterSurvivalWeight<Tag>(
					pCurrentMedium,cameraRay,maxDist,mso.noScatterPdfScale,tag ) :
				PTEvalTransmittance<Tag>( pCurrentMedium, cameraRay, maxDist, tag );
		}
	}

	// No medium, or medium with no scatter and no surface hit
	if( !ri.geometric.bHit )
	{
		// GUI render modes P2b `indirect`: a camera ray that misses all
		// geometry sees the environment/background DIRECTLY -- a direct
		// contribution (same as a directly-visible emitter), so indirect-
		// only returns black here.  Continuation-ray env misses (depth>=1,
		// inside the IntegrateFromHit loop) are indirect environment
		// lighting and are kept.  This is the ONLY primary-miss env site;
		// the in-loop gates were dead (never reached at depth 0).
		if( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && !pDirectResult ) {
			return mediumSource;
		}

		// Camera ray missed all geometry.  Honour the rasterizer's
		// `radiance_background` / RadianceMapConfig::isBackground
		// switch: when false (`Mix Shader gated by Light Path.Is
		// Camera Ray` pattern in Blender; same scene-language flag
		// for hand-authored scenes), the environment radiance still
		// drives indirect bounces but primary rays return black,
		// matching Cycles' default for that pattern.
		if( !caster.IsRadianceMapVisibleAsBackground() ) {
			return mediumSource;
		}

		// review-p2d P1-1: a directly-visible environment IS env illumination
		// reaching the camera; under a light/luminary solo it must read black
		// so that solo(light) + solo(env) == all holds pixel-for-pixel.
		if( PTSoloSuppressEnvironment( caster ) ) {
			return mediumSource;
		}

		// Environment map
		Value envResult = Traits::zero();
		if( pRadianceMap )
		{
			envResult = PTEvalRadianceMap<Tag>( pRadianceMap, cameraRay, rast, tag );
		}
		else if( scene.GetGlobalRadianceMap() )
		{
			envResult = PTEvalRadianceMap<Tag>( scene.GetGlobalRadianceMap(), cameraRay, rast, tag );
		}
		const Value primaryEnvironment = escapeTr * envResult;
		if( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) ) {
			if( pDirectResult ) *pDirectResult = *pDirectResult + primaryEnvironment;
			return mediumSource;
		}
		return PTCombineMediumSource<Tag>( mediumSource, primaryEnvironment );
	}

	return PTCombineMediumSource<Tag>( mediumSource, IntegrateFromHitTemplated<Tag>( rc, rast, ri, scene, caster,
		sampler, pRadianceMap, 0, iorStack,
		0, Traits::zero(), true, 1.0,
		IRayCaster::RAY_STATE::eRayView,
		0, 0, 0, 0, 0, 0, false, false,
		pAOV, pDirectResult, tag ) );
}


//////////////////////////////////////////////////////////////////////
// IntegrateRay — RGB path tracer entry point (thin forwarder).
//////////////////////////////////////////////////////////////////////

RISEPel PathTracingIntegrator::IntegrateRay(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	return IntegrateRayTemplated<PelTag>( rc, rast, cameraRay, scene, caster,
		sampler, pRadianceMap, pAOV, nullptr, PelTag{}, pPrimaryHit );
}

RISEPel PathTracingIntegrator::IntegrateRayDirectIndirect(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	RISEPel& direct,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	direct = RISEPel( 0, 0, 0 );
	return IntegrateRayTemplated<PelTag>( rc, rast, cameraRay, scene, caster,
		sampler, pRadianceMap, pAOV, &direct, PelTag{}, pPrimaryHit );
}


//////////////////////////////////////////////////////////////////////
// IntegrateFromHitNM — Iterative NM path tracer starting from a
// pre-computed surface hit.
//
// Spectral single-wavelength variant of IntegrateFromHit.  Uses
// Scalar instead of RISEPel, ScatterNM instead of Scatter, and
// NM-specific material evaluation (emittedRadianceNM, valueNM,
// EvaluateDirectLightingNM, EvaluateAtShadingPointNM).
//
// Same iterative structure: first iteration processes the caller's
// pre-computed hit; subsequent iterations do intersection + medium
// transport + miss handling before processing the next hit.
//
// BSSRDF/SSS continuation sites stay recursive via CastRayNM
// (same pattern as RGB calling CastRay for BSSRDF).
//////////////////////////////////////////////////////////////////////

Scalar PathTracingIntegrator::IntegrateFromHitNM(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	const Scalar nm,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf,
	Scalar bsdfTimesCosNM,
	bool considerEmission,
	Scalar importance,
	IRayCaster::RAY_STATE::RayType rayType,
	unsigned int diffuseBounces,
	unsigned int glossyBounces,
	unsigned int transmissionBounces,
	unsigned int translucentBounces,
	unsigned int volumeBounces,
	Scalar glossyFilterWidth,
	bool smsPassedThroughSpecular_initial,
	bool smsHadNonSpecularShading_initial,
	PixelAOV* pAOV,
	Scalar bsdfMisPdf_,
	Scalar castRRCompensation_,
	bool smsChainUncovered_,
	const SMSChainRecord* pSMSChain_,
    bool smsIgnoreExtended_,
	const IObject* pNEESelfObject_,
	Scalar* pDirectResult,
	bool enteredFromVolumeScatter_initial,
	bool lastScatterWasCameraDirect_initial
	) const
{
    const SMSLegacyModeScope smsMode(rc, smsIgnoreExtended_);
    if(rc.smsForceLegacy && pSolver && pSolver->ExtendedModeActive(scene)) {
        pSolver->WarnHWSSLegacyMode();
    }
	// Thin forwarder to the shared templated body.  pAOV carries the
	// denoiser AOV for the spectral (NM) path: NMTag::supports_aov is
	// true, so IntegrateFromHitTemplated records normal/albedo at the
	// first non-delta vertex (Accurate mode) exactly as the RGB path.
	// The spectral rasterizer plumbs a PixelAOV through IntegrateRayNM;
	// callers that do not denoise (PathTracingShaderOp) pass null.
	return IntegrateFromHitTemplated<NMTag>(
		rc, rast, firstHit, scene, caster, sampler, pRadianceMap,
		startDepth, initialIorStack, bsdfPdf, bsdfTimesCosNM,
		considerEmission, importance, rayType, diffuseBounces,
		glossyBounces, transmissionBounces, translucentBounces,
		volumeBounces, glossyFilterWidth, smsPassedThroughSpecular_initial,
		smsHadNonSpecularShading_initial, pAOV, pDirectResult, NMTag{ nm }, bsdfMisPdf_,
		castRRCompensation_, smsChainUncovered_, pSMSChain_, smsIgnoreExtended_, pNEESelfObject_,
		enteredFromVolumeScatter_initial, lastScatterWasCameraDirect_initial );
}


//////////////////////////////////////////////////////////////////////
// Phase 4.2: Native Chromatic HWSS Fire Transport
//
// Strictly fire-isolated hero-wavelength bundle path tracer using
// Wilkie (2014) fixed-N_orig log-space MIS across chromatic extinction,
// thermal blackbody, chemiluminescence, and surface/phase closures.
//////////////////////////////////////////////////////////////////////
namespace
{
	struct HWSSBundleState
	{
		Scalar nms[SampledWavelengths::N];
		bool active[SampledWavelengths::N];
		Scalar logBeta[SampledWavelengths::N];	// pure log-space scaled physical throughput (no premature +/-700 clamp)
		Scalar relLogP[SampledWavelengths::N];	// logP[w] - logScale (<= 0 for alive lanes, -RISE_INFINITY for dead)
		unsigned int nOrig;

		void Init( const SampledWavelengths& swl )
		{
			nOrig = 0u;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				nms[w] = swl.lambda[w];
				active[w] = !swl.terminated[w];
				if( active[w] ) {
					logBeta[w] = Scalar( 0.0 );
					relLogP[w] = Scalar( 0.0 );
					++nOrig;
				} else {
					logBeta[w] = -RISE_INFINITY;
					relLogP[w] = -RISE_INFINITY;
				}
			}
		}

		bool IsLaneAlive( const unsigned int w ) const
		{
			return active[w] && PTIsValidLogDensity( logBeta[w] ) && PTIsValidLogDensity( relLogP[w] );
		}

		// Apply a multiplicative step in pure log-space:
		//   logBeta_new[w] = logBeta[w] + logNum[w] + log(extra[w]) - maxLog
		//   relLogP_new[w] = relLogP[w] + logStepPdf[w] - maxLog
		// where maxLog = max_j (relLogP[j] + logStepPdf[j]).
		// Enforces global zero-support invariant and returns true iff hero (lane 0)
		// remains alive with finite log weight and log density.
		bool ApplyLogStep(
			const Scalar logNum[SampledWavelengths::N],
			const Scalar extra[SampledWavelengths::N],
			const Scalar logStepPdf[SampledWavelengths::N] )
		{
			Scalar logPNew[SampledWavelengths::N];
			Scalar maxLog = -RISE_INFINITY;
			bool anyAlive = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !IsLaneAlive( w ) ||
					!PTIsValidLogDensity(logNum[w]) || !PTIsValidLogDensity(logStepPdf[w]) ||
					!RISE::IsFiniteDouble(extra[w]) || !(extra[w] > 0.0) ) {
					logPNew[w] = -RISE_INFINITY;
					continue;
				}
				const Scalar lp = relLogP[w] + logStepPdf[w];
				if( !PTIsValidLogDensity(lp) ) {
					logPNew[w] = -RISE_INFINITY;
					continue;
				}
				logPNew[w] = lp;
				if( !anyAlive || lp > maxLog ) maxLog = lp;
				anyAlive = true;
			}
			if( !anyAlive ) {
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					logBeta[w] = -RISE_INFINITY;
					relLogP[w] = -RISE_INFINITY;
				}
				return false;
			}
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !PTIsValidLogDensity(logPNew[w]) ) {
					logBeta[w] = -RISE_INFINITY;
					relLogP[w] = -RISE_INFINITY;
					continue;
				}
				const Scalar newLogB = logBeta[w] + logNum[w] + std::log( extra[w] ) - maxLog;
				const Scalar newRel = logPNew[w] - maxLog;
				if( !PTIsValidLogDensity(newLogB) || !PTIsValidLogDensity(newRel) ) {
					logBeta[w] = -RISE_INFINITY;
					relLogP[w] = -RISE_INFINITY;
				} else {
					logBeta[w] = newLogB;
					relLogP[w] = newRel;
				}
			}
			return IsLaneAlive( 0u );
		}

		bool ComputeWeights(
			Scalar outW[SampledWavelengths::N],
			Scalar outPriorW[SampledWavelengths::N],
			Scalar& outSVert ) const
		{
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				outW[w] = Scalar( 0.0 );
				outPriorW[w] = Scalar( 0.0 );
			}
			outSVert = -RISE_INFINITY;
			if( nOrig == 0u ) return false;
			Scalar maxLog = -RISE_INFINITY;
			bool hasAny = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( active[w] && PTIsValidLogDensity(relLogP[w]) ) {
					if( !hasAny || relLogP[w] > maxLog ) maxLog = relLogP[w];
					hasAny = true;
				}
			}
			if( !hasAny ) return false;
			Scalar expVals[SampledWavelengths::N] = { 0, 0, 0, 0 };
			Scalar sumExp = Scalar( 0.0 );
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( active[w] && PTIsValidLogDensity(relLogP[w]) ) {
					expVals[w] = std::exp( relLogP[w] - maxLog );
					sumExp += expVals[w];
				}
			}
			if( !(sumExp > 0.0) || !RISE::IsFiniteDouble(sumExp) ) return false;
			outSVert = maxLog + std::log( sumExp ) - std::log( static_cast<Scalar>(nOrig) );
			if( !PTIsValidLogDensity(outSVert) ) return false;
			bool anyPos = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( active[w] && PTIsValidLogDensity(relLogP[w]) ) {
					outPriorW[w] = expVals[w] / sumExp;
					if( PTIsValidLogDensity(logBeta[w]) ) {
						const Scalar diff = logBeta[w] - outSVert;
						if( PTIsValidLogDensity(diff) && diff > Scalar(-745.0) && diff < Scalar(709.0) ) {
							const Scalar wv = std::exp( diff );
							if( RISE::IsFiniteDouble(wv) && wv > 0.0 ) {
								outW[w] = wv;
								anyPos = true;
							}
						}
					}
				}
			}
			return anyPos;
		}
	};

	struct HWSSVolumeSegmentState
	{
		bool competitionAvailable = false;
		bool continuationSingular = false;
		const Implementation::VolumeEmissionPivotState* pivots = nullptr;
		Scalar relLogPAtVertex[SampledWavelengths::N] = { -RISE_INFINITY, -RISE_INFINITY, -RISE_INFINITY, -RISE_INFINITY };
		Scalar logDirPdf[SampledWavelengths::N] = { -RISE_INFINITY, -RISE_INFINITY, -RISE_INFINITY, -RISE_INFINITY };
		Scalar logBoundarySurv[SampledWavelengths::N] = { 0.0, 0.0, 0.0, 0.0 };
		Scalar sVert = -RISE_INFINITY;
		Scalar distanceOffset = 0.0;
		Point3 vertexOrigin = Point3( 0, 0, 0 );
		bool hasVertexOrigin = false;
		unsigned int nOrig = SampledWavelengths::N;

		void Reset()
		{
			competitionAvailable = false;
			continuationSingular = false;
			pivots = nullptr;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				relLogPAtVertex[w] = -RISE_INFINITY;
				logDirPdf[w] = -RISE_INFINITY;
				logBoundarySurv[w] = 0.0;
			}
			sVert = -RISE_INFINITY;
			distanceOffset = 0.0;
			vertexOrigin = Point3( 0, 0, 0 );
			hasVertexOrigin = false;
			nOrig = SampledWavelengths::N;
		}

		void AdvanceBoundary(
			const Scalar segLogNoEvent[SampledWavelengths::N],
			const Scalar segDist )
		{
			if( !RISE::IsFiniteDouble(segDist) || segDist < 0.0 ||
				!RISE::IsFiniteDouble(distanceOffset) || distanceOffset >= RISE_INFINITY ) {
				distanceOffset = RISE_INFINITY;
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					logBoundarySurv[w] = -RISE_INFINITY;
				}
				return;
			}
			distanceOffset += segDist;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( PTIsValidLogDensity(logBoundarySurv[w]) &&
					PTIsValidLogDensity(segLogNoEvent[w]) &&
					segLogNoEvent[w] <= 0.0 ) {
					logBoundarySurv[w] += segLogNoEvent[w];
					if( logBoundarySurv[w] > 0.0 ) logBoundarySurv[w] = -RISE_INFINITY;
				} else {
					logBoundarySurv[w] = -RISE_INFINITY;
				}
			}
		}
	};

	static MISWeights::LogDensity ComputeHWSSThermalMarchLogDensity(
		const HWSSVolumeSegmentState& state,
		const bool active[SampledWavelengths::N],
		const Scalar logDistPdf[SampledWavelengths::N],
		const Scalar segmentDistance )
	{
		const Scalar distance = state.distanceOffset + segmentDistance;
		if( state.nOrig == 0u || !PTIsValidLogDensity(state.sVert) ||
			!RISE::IsFiniteDouble(distance) || distance <= 0.0 ) {
			return MISWeights::LogDensity();
		}
		const Scalar geomLog = -2.0 * std::log( distance );
		Scalar terms[SampledWavelengths::N];
		Scalar maxTerm = -RISE_INFINITY;
		bool hasAny = false;
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( !active[w] || !PTIsValidLogDensity(state.relLogPAtVertex[w]) ||
				!PTIsValidLogDensity(state.logDirPdf[w]) ||
				!PTIsValidLogDensity(state.logBoundarySurv[w]) ||
				!PTIsValidLogDensity(logDistPdf[w]) ) {
				terms[w] = -RISE_INFINITY;
				continue;
			}
			const Scalar t = state.relLogPAtVertex[w] + state.logDirPdf[w] +
				state.logBoundarySurv[w] + logDistPdf[w] + geomLog;
			if( PTIsValidLogDensity(t) ) {
				terms[w] = t;
				if( !hasAny || t > maxTerm ) maxTerm = t;
				hasAny = true;
			} else {
				terms[w] = -RISE_INFINITY;
			}
		}
		if( !hasAny ) return MISWeights::LogDensity();
		Scalar sumExp = 0.0;
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( PTIsValidLogDensity(terms[w]) ) sumExp += std::exp( terms[w] - maxTerm );
		}
		if( !(sumExp > 0.0) ) return MISWeights::LogDensity();
		return MISWeights::MakeLogDensityFromLogValue(
			maxTerm + std::log(sumExp) - std::log(static_cast<Scalar>(state.nOrig)) - state.sVert );
	}

	static MISWeights::LogDensity ComputeHWSSChemMarchLogDensity(
		const HWSSVolumeSegmentState& state,
		const bool active[SampledWavelengths::N],
		const Scalar vertexDistance,
		const Scalar chordLength )
	{
		if( state.nOrig == 0u || !PTIsValidLogDensity(state.sVert) ||
			!RISE::IsFiniteDouble(vertexDistance) || vertexDistance <= 0.0 ||
			!RISE::IsFiniteDouble(chordLength) || chordLength <= 0.0 ) {
			return MISWeights::LogDensity();
		}
		const Scalar geomLog = -2.0 * std::log( vertexDistance ) - std::log( chordLength );
		Scalar terms[SampledWavelengths::N];
		Scalar maxTerm = -RISE_INFINITY;
		bool hasAny = false;
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( !active[w] || !PTIsValidLogDensity(state.relLogPAtVertex[w]) ||
				!PTIsValidLogDensity(state.logDirPdf[w]) ||
				!PTIsValidLogDensity(state.logBoundarySurv[w]) ) {
				terms[w] = -RISE_INFINITY;
				continue;
			}
			const Scalar t = state.relLogPAtVertex[w] + state.logDirPdf[w] +
				state.logBoundarySurv[w] + geomLog;
			if( PTIsValidLogDensity(t) ) {
				terms[w] = t;
				if( !hasAny || t > maxTerm ) maxTerm = t;
				hasAny = true;
			} else {
				terms[w] = -RISE_INFINITY;
			}
		}
		if( !hasAny ) return MISWeights::LogDensity();
		Scalar sumExp = 0.0;
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( PTIsValidLogDensity(terms[w]) ) sumExp += std::exp( terms[w] - maxTerm );
		}
		if( !(sumExp > 0.0) ) return MISWeights::LogDensity();
		return MISWeights::MakeLogDensityFromLogValue(
			maxTerm + std::log(sumExp) - std::log(static_cast<Scalar>(state.nOrig)) - state.sVert );
	}

	static void PTWeightedChemEmissionHWSS(
		const IMedium& medium,
		const Ray& ray,
		const Scalar maxDist,
		const Scalar nms[SampledWavelengths::N],
		const bool active[SampledWavelengths::N],
		const RandomNumberGenerator& random,
		const Implementation::LightSampler* pLS,
		const HWSSVolumeSegmentState& segmentState,
		const Scalar firstAlphaPassRange,
		Scalar outEmission[SampledWavelengths::N] )
	{
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) outEmission[w] = 0.0;
		Scalar segmentStart = 0.0;
		Scalar segmentEnd = 0.0;
		if( !PTMediumSegmentInterval( medium, ray, maxDist, segmentStart, segmentEnd ) ) return;
		IndependentSampler chemSampler( random );
		const bool chemCompetes =
			segmentState.competitionAvailable &&
			!segmentState.continuationSingular &&
			pLS != 0 &&
			pLS->IsChemEmissionDistributionValid() &&
			pLS->GetSpectralChemFamilyProb() > 0.0 &&
			medium.GetChemEmissionImportance() > 0.0 &&
			pLS->HasChemEmissionMedium( medium );
		if( !chemCompetes ) {
			medium.EstimateChemEmissionSegmentWeightedHWSS(
				ray, segmentStart, segmentEnd, nms, active, chemSampler,
				nullptr, nullptr, RISE_INFINITY, outEmission );
			return;
		}
		struct HWSSChemWeightCtx
		{
			const Implementation::LightSampler* pLS;
			const IMedium* pMedium;
			const HWSSVolumeSegmentState* pState;
			const Ray* pRay;
			const bool* active;
			Scalar firstAlphaPassRange;
		};
		HWSSChemWeightCtx ctx = {
			pLS, &medium, &segmentState, &ray, active, firstAlphaPassRange
		};
		auto weightCb = []( const Scalar sampleT, const Point3& worldPt, void* userData ) -> Scalar {
			const HWSSChemWeightCtx& c = *static_cast<const HWSSChemWeightCtx*>( userData );
			if( !(sampleT < c.firstAlphaPassRange) ) return Scalar( 1.0 );
			const Scalar vertexDistance = c.pState->hasVertexOrigin
				? Vector3Ops::Magnitude( Vector3Ops::mkVector3( worldPt, c.pState->vertexOrigin ) )
				: ( c.pState->distanceOffset + sampleT );
			const Scalar chordLength =
				Implementation::LightSampler::ComputeChemMediumLineChordLength(
					*c.pMedium, worldPt, c.pRay->Dir() );
			const MISWeights::LogDensity logPMarch =
				ComputeHWSSChemMarchLogDensity( *c.pState, c.active, vertexDistance, chordLength );
			const Scalar pV = c.pLS->SpectralChemVolumeEmissionPdf( *c.pMedium, worldPt );
			return MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
				logPMarch, MISWeights::MakeLogDensity(pV), true, c.pState->continuationSingular );
		};
		medium.EstimateChemEmissionSegmentWeightedHWSS(
			ray, segmentStart, segmentEnd, nms, active, chemSampler,
			weightCb, &ctx, firstAlphaPassRange, outEmission );
	}
}

void PathTracingIntegrator::IntegrateFromHitFireHWSS(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	const SampledWavelengths& swl,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf,
	bool considerEmission,
	Scalar initialImportance,
	IRayCaster::RAY_STATE::RayType rayType,
	unsigned int diffuseBounces,
	unsigned int glossyBounces,
	unsigned int transmissionBounces,
	unsigned int translucentBounces,
	unsigned int volumeBounces,
	Scalar glossyFilterWidth,
	Scalar hwssResult[SampledWavelengths::N],
	PixelAOV* pAOV,
	Scalar bsdfMisPdf_,
	Scalar castRRCompensation_,
	const IObject* pNEESelfObject_,
	Scalar* pDirectResult,
	bool lastScatterWasCameraDirect_initial,
	bool processInitialMedium
	) const
{
	for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
		hwssResult[w] = Scalar( 0.0 );
	}
	const StabilityConfig& effStabilityConfig = rc.pStabilityConfig ? *rc.pStabilityConfig : this->stabilityConfig;
	const StabilityConfig& stabilityConfig = effStabilityConfig;
	const unsigned int maxDepth = EffectivePathTracingMaxDepth( rc, mMaxPathDepth );
	const unsigned int rrMinDepth = stabilityConfig.rrMinDepth;
	const Scalar rrThreshold = stabilityConfig.rrThreshold;
	const bool bIndirectOnly = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
	const LightSampler* pLS = caster.GetLightSampler();

	HWSSBundleState bundle;
	bundle.Init( swl );
	if( bundle.nOrig == 0u || !bundle.active[0] ) return;

	HWSSVolumeSegmentState hwssVolState;
	hwssVolState.Reset();
	VolumeEmissionVertexSample activeVolumeVertexSample;

	IORStack iorStack( initialIorStack );
	Ray currentRay = firstHit.geometric.ray;
	RayIntersection ri( firstHit );
	Scalar bsdfMisPdf = ( bsdfMisPdf_ < 0.0 ) ? bsdfPdf : bsdfMisPdf_;
	const IObject* pNEESelfObject = pNEESelfObject_;
	bool bPassedThroughSpecular = false;
	bool lastScatterWasCameraDirect = lastScatterWasCameraDirect_initial;
	bool isCameraRaySegment = ( processInitialMedium || firstHit.geometric.bIsCameraRay ) && ( startDepth == 0u && volumeBounces == 0u );
	bool enteredFromVolumeScatter = false;
	bool rejectZeroDistanceBoundary = false;
	bool preserveSegmentOrigin = false;
	Point3 segmentStartOrigin = currentRay.origin;
	const IObject* pLoopContactTarget = nullptr;
	const IObject* pLoopContactSource = nullptr;
	Point3 loopContactPoint( 0, 0, 0 );

	auto clampScalar = []( const Scalar v, const Scalar limit ) -> Scalar {
		if( limit > Scalar(0.0) && v > limit ) return limit;
		return v;
	};

	auto delegateRemainingToNM = [&]( const RayIntersection& hitToDelegate,
		const unsigned int curDepth, const Scalar W[SampledWavelengths::N],
		const bool wasEnteredFromVolumeScatter )
	{
		const unsigned int laneSeed = static_cast<unsigned int>(
			rc.random.CanonicalRandom() * 4294967296.0 );
		RandomNumberGenerator laneRng( laneSeed );
		RuntimeContext laneRc( laneRng, rc.pass, rc.bThreaded );
		laneRc.pSampler = rc.pSampler;
		laneRc.bFastPreview = rc.bFastPreview;
		laneRc.smsForceLegacy = rc.smsForceLegacy;
		laneRc.hasPathTracingVariantConfig = rc.hasPathTracingVariantConfig;
		laneRc.pathTracingMaxDepth = rc.pathTracingMaxDepth;
		laneRc.pathTracingIndirectOnly = rc.pathTracingIndirectOnly;
		laneRc.pathTracingClayOverride = rc.pathTracingClayOverride;
		laneRc.pNativePTSubsurfaceBounceCap = rc.pNativePTSubsurfaceBounceCap;
		laneRc.pStabilityConfig = rc.pStabilityConfig;
		laneRc.pOptimalMIS = rc.pOptimalMIS;
		laneRc.pProgressiveFilm = rc.pProgressiveFilm;
		laneRc.totalProgressiveSPP = rc.totalProgressiveSPP;
		laneRc.sampleSeedSalt = rc.sampleSeedSalt;
		laneRc.aovPrefilterMode = rc.aovPrefilterMode;
		laneRc.pAOV = rc.pAOV;
#ifdef RISE_ENABLE_OPENPGL
		laneRc.pGuidingField = rc.pGuidingField;
		laneRc.guidingAlpha = rc.guidingAlpha;
		laneRc.guidingLearnedAlpha = rc.guidingLearnedAlpha;
		laneRc.maxGuidingDepth = rc.maxGuidingDepth;
		laneRc.guidingSamplingType = rc.guidingSamplingType;
		laneRc.guidingRISCandidates = rc.guidingRISCandidates;
#endif
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( !bundle.active[w] || !(W[w] > 0.0) ) continue;
			laneRng.Reseed( laneSeed );
			ScopedMediumTileSeed laneMediumSeed( laneSeed );
			laneRc.smsReferenceRadiance = false;
			Scalar laneDirect = 0.0;
			const Scalar laneIndirect = IntegrateFromHitNM(
				laneRc, rast, hitToDelegate, bundle.nms[w], scene, caster, sampler,
				pRadianceMap, curDepth, iorStack, bsdfPdf, Scalar( 0.0 ),
				/*considerEmission=*/false, initialImportance * W[w], rayType,
				diffuseBounces, glossyBounces, transmissionBounces,
				translucentBounces, volumeBounces, glossyFilterWidth,
				/*smsPassedThroughSpecular=*/false, /*smsHadNonSpecularShading=*/false,
				w == 0u ? pAOV : nullptr, bsdfMisPdf,
				curDepth == startDepth ? castRRCompensation_ : Scalar( 1.0 ),
				false, nullptr, false, pNEESelfObject,
				pDirectResult ? &laneDirect : nullptr,
				wasEnteredFromVolumeScatter, lastScatterWasCameraDirect );
			hwssResult[w] += W[w] * laneIndirect;
			if( pDirectResult ) pDirectResult[w] += W[w] * laneDirect;
			if( laneRc.smsReferenceRadiance ) rc.smsReferenceRadiance = true;
		}
	};

	bool needInitialMedium = processInitialMedium;
	bool continueSameTransportSegment = false;
	unsigned int depthIncrement = 1u;

	for( unsigned int depth = startDepth; ; depth += depthIncrement )
	{
		const bool needsIntersection = ( depth > startDepth || continueSameTransportSegment );
		const bool runMediumBlock = needsIntersection || needInitialMedium;
		const bool pathDepthAllowsContinuation = ( depth < maxDepth );
		const IMedium* pPeekMedium = MediumTracking::GetCurrentMedium( iorStack, &scene );
		const bool fireSourceOnlyIteration = runMediumBlock && ( depth == maxDepth ) &&
			!IsSSSContainmentActive() &&
			( ( pLS && ( pLS->SceneHasFireMedia() || pLS->HasVolumeEmission( true ) ) ) ||
			  ( pPeekMedium && pPeekMedium->IsFireMedium() ) );
		if( !pathDepthAllowsContinuation && !fireSourceOnlyIteration ) {
			break;
		}
		depthIncrement = 1u;
		continueSameTransportSegment = false;
		needInitialMedium = false;

		Scalar segmentLogNoEvent[SampledWavelengths::N] = { 0, 0, 0, 0 };

		if( runMediumBlock )
		{
			if( needsIntersection ) {
				if( !preserveSegmentOrigin ) {
					segmentStartOrigin = currentRay.origin;
				}
				preserveSegmentOrigin = false;
				ri = RayIntersection( currentRay, rast );
				ri.geometric.glossyFilterWidth = glossyFilterWidth;
				ri.geometric.bIsCameraRay = ( isCameraRaySegment && volumeBounces == 0u );
				ri.geometric.pCamera = scene.GetCamera();
				const bool doRejectZero = rejectZeroDistanceBoundary;
				if( doRejectZero ) {
					ri.geometric.minimumSurfaceRange = Scalar( 0.0 );
				}
				rejectZeroDistanceBoundary = false;
				if( pLoopContactTarget ) {
					RayIntersection contactHit(
						BSSRDFSampling::ContactRay( loopContactPoint, currentRay.Dir() ), rast );
					contactHit.geometric.pCamera = scene.GetCamera();
					contactHit.geometric.glossyFilterWidth = glossyFilterWidth;
					const bool bContactHit = BSSRDFSampling::IntersectContactRay(
						*scene.GetObjects(), pLoopContactTarget, pLoopContactSource, contactHit, &sampler );
					pLoopContactTarget = nullptr;
					pLoopContactSource = nullptr;
					if( bContactHit ) {
						ri = contactHit;
						currentRay = ri.geometric.ray;
					} else {
						scene.GetObjects()->IntersectRaySampled(
							ri, sampler, true, true, doRejectZero );
					}
				} else {
					scene.GetObjects()->IntersectRaySampled(
						ri, sampler, true, true, doRejectZero );
				}
			}

			const bool bHit = ri.geometric.bHit;

			const IObject* pMediumObject = 0;
			const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
				iorStack, &scene, pMediumObject );

			// Score full-segment additive + chem emission BEFORE distance sampling
			if( pCurrentMedium )
			{
				const Scalar maxDist = bHit
					? ( IsExactNullBoundaryMaterial( ri.pMaterial )
						? ri.geometric.surfaceRange : ri.geometric.range )
					: RISE_INFINITY;

				Scalar W_seg[SampledWavelengths::N];
				Scalar priorW_seg[SampledWavelengths::N];
				Scalar sSeg = -RISE_INFINITY;
				if( !bundle.ComputeWeights( W_seg, priorW_seg, sSeg ) ) break;

				// Additive emission (rare spatial additive source) + chem emission (shared traversal)
				Scalar addStart = 0.0, addEnd = 0.0;
				const bool hasAddInt = PTMediumSegmentInterval( *pCurrentMedium, currentRay, maxDist, addStart, addEnd );
				const Scalar addXi = ( hasAddInt && !pCurrentMedium->IsHomogeneous() )
					? rc.random.CanonicalRandom() : Scalar( 0.0 );
				Scalar chemEmit[SampledWavelengths::N];
				PTWeightedChemEmissionHWSS(
					*pCurrentMedium, currentRay, maxDist, bundle.nms, bundle.active,
					rc.random, IsSSSContainmentActive() ? nullptr : pLS,
					hwssVolState, ri.firstAlphaPassRange, chemEmit );
				const bool directCameraSegment = bIndirectOnly && depth == 0u && volumeBounces == 0u;
				const bool directChemSegment = bIndirectOnly &&
					( ( depth == 0u && volumeBounces == 0u ) ||
					  lastScatterWasCameraDirect ||
					  ( depth == 1u && volumeBounces == 0u && !bPassedThroughSpecular ) );
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					if( !bundle.active[w] || !(W_seg[w] > 0.0) ) continue;
					const Scalar addW = hasAddInt
						? PTFullSegmentAdditiveEmissionNM( *pCurrentMedium, currentRay, addStart, addEnd, bundle.nms[w], addXi )
						: Scalar( 0.0 );
					if( addW > 0.0 ) {
						const Scalar contrib = W_seg[w] * addW;
						if( directCameraSegment ) {
							if( pDirectResult ) pDirectResult[w] += contrib;
						} else {
							hwssResult[w] += contrib;
						}
					}
					if( chemEmit[w] > 0.0 ) {
						const Scalar contrib = W_seg[w] * chemEmit[w];
						if( directChemSegment ) {
							if( pDirectResult ) pDirectResult[w] += contrib;
						} else {
							hwssResult[w] += contrib;
						}
					}
				}

				if( volumeBounces >= stabilityConfig.maxVolumeBounce &&
					!pCurrentMedium->HasActiveVolumeEmission( true ) )
				{
					// Deterministic Beer-Lambert past volume cap on non-emissive medium
					// Use log-domain deterministic optical depth (avoids underflow at tau>709
					// and avoids stochastic ratio-tracking zeros on non-fire heterogeneous media).
					Scalar logTr[SampledWavelengths::N];
					Scalar ones[SampledWavelengths::N] = { 1, 1, 1, 1 };
					Scalar zeros[SampledWavelengths::N] = { 0, 0, 0, 0 };
					for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
						if( bundle.IsLaneAlive( w ) ) {
							logTr[w] = pCurrentMedium->EvalLogDistancePdfNM(
								currentRay, maxDist, false, maxDist, bundle.nms[w] );
						} else {
							logTr[w] = -RISE_INFINITY;
						}
					}
					if( !bundle.ApplyLogStep( logTr, ones, zeros ) ) break;
				}
				else
				{
					IndependentSampler mediumSampler( rc.random );
					const MediumSampleOutcome mso = SampleDistanceWithEquiangularMIS_NM(
						pCurrentMedium, currentRay, maxDist, bHit, bundle.nms[0],
						IsSSSContainmentActive() ? nullptr : pLS,
						hwssVolState.pivots, mediumSampler,
						hwssVolState.competitionAvailable ? ri.firstAlphaPassRange : RISE_INFINITY );
					if( mso.zeroContrib ) {
						break;
					}
					if( mso.scattered )
					{
						const Scalar t_m = mso.t;
						const Point3 scatterPt = currentRay.PointAtLength( t_m );
						const MediumContinuationAvailability mediumAvailability =
							ResolveMediumContinuationAvailability(
								depth + 1u < maxDepth, volumeBounces, stabilityConfig );
						const bool directThermalCollision = bIndirectOnly &&
							( ( depth == 0u && volumeBounces == 0u ) ||
							  lastScatterWasCameraDirect ||
							  ( depth == 1u && volumeBounces == 0u && !bPassedThroughSpecular ) );

						MediumCoefficientsNM coeffs[SampledWavelengths::N];
						Scalar logTr[SampledWavelengths::N];
						Scalar logStepPdf[SampledWavelengths::N];
						Scalar sigmaS[SampledWavelengths::N];
						Scalar logPColl[SampledWavelengths::N];
						Scalar maxColl = -RISE_INFINITY;
						bool anyCollAlive = false;
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							logTr[w] = -RISE_INFINITY;
							logStepPdf[w] = -RISE_INFINITY;
							sigmaS[w] = 0.0;
							logPColl[w] = -RISE_INFINITY;
							if( !bundle.IsLaneAlive( w ) ) continue;
							coeffs[w] = pCurrentMedium->GetCoefficientsNM( scatterPt, bundle.nms[w] );
							sigmaS[w] = coeffs[w].sigma_s;
							if( !(coeffs[w].sigma_t > 0.0) ) continue;
							const Scalar logPdfDt = pCurrentMedium->EvalLogDistancePdfNM(
								currentRay, t_m, true, maxDist, bundle.nms[w] );
							if( !PTIsValidLogDensity(logPdfDt) ) continue;
							logTr[w] = logPdfDt - std::log( coeffs[w].sigma_t );
							if( mso.wEq > 0.0 && mso.pdfEq > 0.0 ) {
								const MISWeights::LogDensity mixD = MISWeights::WeightedMixtureLogDensity(
									mso.wDt, MISWeights::MakeLogDensityFromLogValue(logPdfDt),
									mso.wEq, MISWeights::MakeLogDensity(mso.pdfEq) );
								logStepPdf[w] = mixD.hasSupport ? mixD.value : -RISE_INFINITY;
							} else if( mso.wDt < Scalar(1.0) ) {
								logStepPdf[w] = ( mso.wDt > 0.0 ) ? ( std::log(mso.wDt) + logPdfDt ) : -RISE_INFINITY;
							} else {
								logStepPdf[w] = logPdfDt;
							}
							if( PTIsValidLogDensity(logStepPdf[w]) ) {
								logPColl[w] = bundle.relLogP[w] + logStepPdf[w];
								if( PTIsValidLogDensity(logPColl[w]) ) {
									if( !anyCollAlive || logPColl[w] > maxColl ) maxColl = logPColl[w];
									anyCollAlive = true;
								}
							}
						}

						if( anyCollAlive && PTIsValidLogDensity(logPColl[0]) ) {
							Scalar sumCollExp = 0.0;
							for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
								if( PTIsValidLogDensity(logPColl[w]) ) {
									sumCollExp += std::exp( logPColl[w] - maxColl );
								}
							}
							const Scalar qCollScaled = sumCollExp / static_cast<Scalar>( bundle.nOrig );
							const bool collisionCompetes =
								hwssVolState.competitionAvailable &&
								!hwssVolState.continuationSingular &&
								t_m < ri.firstAlphaPassRange;
							Scalar wMarch = Scalar( 1.0 );
							if( collisionCompetes && pLS ) {
								const MISWeights::LogDensity logPMarch =
									ComputeHWSSThermalMarchLogDensity(
										hwssVolState, bundle.active, logStepPdf, t_m );
								const Scalar pV = pLS->SpectralThermalVolumeEmissionPdf(
									*pCurrentMedium, scatterPt );
								wMarch = MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
									logPMarch, MISWeights::MakeLogDensity(pV), true, false );
							}
							if( qCollScaled > 0.0 && RISE::IsFiniteDouble(qCollScaled) ) {
								const Scalar logQColl = std::log( qCollScaled );
								const Scalar logWMarch = ( wMarch > 0.0 ) ? std::log( wMarch ) : -RISE_INFINITY;
								if( PTIsValidLogDensity(logWMarch) ) {
									for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
										if( !PTIsValidLogDensity(logPColl[w]) || !PTIsValidLogDensity(logTr[w]) ) continue;
										const Scalar em = pCurrentMedium->GetThermalEmissionNM( scatterPt, bundle.nms[w] );
										if( !(em > 0.0) || !RISE::IsFiniteDouble(em) ) continue;
										const Scalar logTherm = bundle.logBeta[w] + logTr[w] +
											std::log( em ) + logWMarch - maxColl - logQColl;
										if( !PTIsValidLogDensity(logTherm) || logTherm <= Scalar(-745.0) ||
											logTherm >= Scalar(709.0) ) continue;
										const Scalar thermW = std::exp( logTherm );
										if( RISE::IsFiniteDouble(thermW) && thermW > 0.0 ) {
											if( directThermalCollision ) {
												if( pDirectResult ) pDirectResult[w] += thermW;
											} else {
												hwssResult[w] += thermW;
											}
										}
									}
								}
							}
						}

						if( !mediumAvailability.vertexAllowed ) {
							break;
						}

						if( !bundle.ApplyLogStep( logTr, sigmaS, logStepPdf ) ) {
							break;
						}

						Scalar W_vol[SampledWavelengths::N];
						Scalar priorW_vol[SampledWavelengths::N];
						Scalar sVol = -RISE_INFINITY;
						if( !bundle.ComputeWeights( W_vol, priorW_vol, sVol ) ) {
							break;
						}

						const Vector3 wo = currentRay.Dir();
						const bool volumeNEECompetes = !IsSSSContainmentActive() &&
							pLS && pLS->HasVolumeEmission( true ) &&
							MediumTransport::IsContinuationPhaseClosureNMPreflightAllowlisted( *pCurrentMedium );
						std::optional<MediumTransport::CollisionPhaseClosure> phaseClosures[SampledWavelengths::N];
						const IPhaseFunction* pPhases[SampledWavelengths::N] = { 0, 0, 0, 0 };
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( !bundle.active[w] ) continue;
							phaseClosures[w].emplace( *pCurrentMedium, scatterPt, bundle.nms[w], true, volumeNEECompetes );
							pPhases[w] = phaseClosures[w]->Get();
						}
						if( !pPhases[0] ) break;

						// Pre-direction symmetric Russian roulette ([P0-5])
						Scalar maxWVol = 0.0;
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( W_vol[w] > maxWVol ) maxWVol = W_vol[w];
						}
						const Scalar effMaxWVol = maxWVol * initialImportance;
						const Scalar volRRProb = PathTransportUtilities::RussianRouletteSurvivalProbability(
							depth + volumeBounces, rrMinDepth, rrThreshold, effMaxWVol, effMaxWVol );

						if( volumeNEECompetes ) {
							mCompetingMediumVertexCount.fetch_add( 1, std::memory_order_relaxed );
							if( volRRProb == 0.0 ) {
								mCompetingMediumZeroSurvivalObserved.store( true, std::memory_order_relaxed );
							} else if( volRRProb == 1.0 ) {
								mCompetingMediumUnitSurvivalObserved.store( true, std::memory_order_relaxed );
							} else {
								mCompetingMediumIntermediateSurvivalObserved.store( true, std::memory_order_relaxed );
							}
						}

						const bool directCameraSegmentVol = bIndirectOnly && depth == 0u && volumeBounces == 0u;
						bool volumeEndpointAttempted = false;
						if( volumeNEECompetes ) {
							pLS->SampleSpectralVolumeEmissionVertex( sampler, activeVolumeVertexSample );
							volumeEndpointAttempted = activeVolumeVertexSample.WasEndpointAttempted();
							if( volumeEndpointAttempted ) {
								mCompetingMediumEndpointAttemptCount.fetch_add( 1, std::memory_order_relaxed );
							}
							Scalar volLd[SampledWavelengths::N];
							pLS->EvaluateSpectralVolumeDirectLightingFromPhaseClosureFireHWSS(
								scatterPt, wo, pPhases, mediumAvailability, volRRProb,
								bundle.nms, bundle.active, bundle.relLogP, sVol, bundle.nOrig,
								activeVolumeVertexSample, pCurrentMedium, pMediumObject, &iorStack,
								volumeBounces + 1u >= stabilityConfig.maxVolumeBounce, volLd );
							for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
								if( !bundle.active[w] || !(volLd[w] > 0.0) ) continue;
								const Scalar c = W_vol[w] * volLd[w];
								if( directCameraSegmentVol ) {
									if( pDirectResult ) pDirectResult[w] += c;
								} else {
									hwssResult[w] += c;
								}
							}
						}

						// Ordinary in-scattering NEE (area/delta/env)
						if( pLS ) {
							RayIntersectionGeometric volRI( Ray( scatterPt, wo ), rast );
							volRI.ptIntersection = scatterPt;
							volRI.vNormal = -wo;
							volRI.vGeomNormal = -wo;
							volRI.onb.CreateFromW( -wo );
							Scalar ordLd[SampledWavelengths::N];
							pLS->EvaluateDirectLightingFireHWSS(
								volRI, nullptr, nullptr, bundle.nms, bundle.active, priorW_vol,
								caster, sampler, nullptr, pCurrentMedium, true, pMediumObject,
								&iorStack, Scalar(1.0), true, &iorStack,
								nullptr, 0u, pPhases, wo, ordLd );
							for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
								if( !bundle.active[w] || !(ordLd[w] > 0.0) ) continue;
								const Scalar c = clampScalar( W_vol[w] * ordLd[w], stabilityConfig.directClamp );
								if( directCameraSegmentVol ) {
									if( pDirectResult ) pDirectResult[w] += c;
								} else {
									hwssResult[w] += c;
								}
							}
						}

						if( !(volRRProb > 0.0) || sampler.Get1D() >= volRRProb ) {
							break;
						}

						const Vector3 wi = pPhases[0]->Sample( wo, sampler );
						Scalar phaseVal[SampledWavelengths::N];
						Scalar logPhaseDir[SampledWavelengths::N];
						Scalar barPhasePdf = 0.0;
						const Scalar logVolRR = std::log( volRRProb );
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							phaseVal[w] = 0.0;
							logPhaseDir[w] = -RISE_INFINITY;
							if( !bundle.active[w] || !pPhases[w] ) continue;
							const Scalar pv = pPhases[w]->Evaluate( wo, wi );
							const Scalar pp = pPhases[w]->Pdf( wo, wi );
							if( RISE::IsFiniteDouble(pv) && pv > 0.0 &&
								PathTransportUtilities::IsPositiveFiniteDensity(pp) ) {
								phaseVal[w] = pv;
								logPhaseDir[w] = std::log( pp ) + logVolRR;
								if( priorW_vol[w] > 0.0 ) barPhasePdf += priorW_vol[w] * pp;
							}
						}
						if( !(barPhasePdf > 0.0) || !PTIsValidLogDensity(logPhaseDir[0]) ) break;

						// Record HWSS volume segment state BEFORE updating bundle
						hwssVolState.Reset();
						hwssVolState.competitionAvailable = volumeEndpointAttempted;
						hwssVolState.continuationSingular = false;
						hwssVolState.pivots = ( volumeEndpointAttempted && activeVolumeVertexSample.HasPivots() )
							? &activeVolumeVertexSample.Pivots() : nullptr;
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							hwssVolState.relLogPAtVertex[w] = bundle.relLogP[w];
							hwssVolState.logDirPdf[w] = logPhaseDir[w];
							hwssVolState.logBoundarySurv[w] = 0.0;
						}
						hwssVolState.sVert = sVol;
						hwssVolState.distanceOffset = 0.0;
						hwssVolState.vertexOrigin = scatterPt;
						hwssVolState.hasVertexOrigin = true;
						hwssVolState.nOrig = bundle.nOrig;

						const Scalar zeros[SampledWavelengths::N] = { 0, 0, 0, 0 };
						if( !bundle.ApplyLogStep( zeros, phaseVal, logPhaseDir ) ) break;

						currentRay = Ray( scatterPt, wi );
						bsdfPdf = barPhasePdf;
						bsdfMisPdf = barPhasePdf;
						pNEESelfObject = nullptr;
						considerEmission = true;
						bPassedThroughSpecular = false;
						lastScatterWasCameraDirect = ( depth == 0u && volumeBounces == 0u );
						isCameraRaySegment = false;
						depthIncrement = 0u;
						continueSameTransportSegment = true;
						enteredFromVolumeScatter = true;
						++volumeBounces;
						sampler.StartStream( PTVolumeWalkStream( 0, volumeBounces ) );
						continue;
					}
					else
					{
						// No-scatter survival (bHit or escape)
						Scalar logNoScat[SampledWavelengths::N];
						Scalar logSurvStep[SampledWavelengths::N];
						Scalar ones[SampledWavelengths::N] = { 1, 1, 1, 1 };
						const Scalar logScale = ( mso.noScatterPdfScale > 0.0 )
							? std::log( mso.noScatterPdfScale ) : -RISE_INFINITY;
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( bundle.IsLaneAlive( w ) ) {
								const Scalar lns = pCurrentMedium->EvalLogDistancePdfNM(
									currentRay, maxDist, false, maxDist, bundle.nms[w] );
								logNoScat[w] = lns;
								logSurvStep[w] = ( PTIsValidLogDensity(logScale) && PTIsValidLogDensity(lns) )
									? ( logScale + lns ) : -RISE_INFINITY;
								segmentLogNoEvent[w] = logSurvStep[w];
							} else {
								logNoScat[w] = -RISE_INFINITY;
								logSurvStep[w] = -RISE_INFINITY;
								segmentLogNoEvent[w] = -RISE_INFINITY;
							}
						}
						if( !bundle.ApplyLogStep( logNoScat, ones, logSurvStep ) ) break;
					}
				}
			}

			// Exact null boundary traversal inside medium block
			if( bHit && IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
				if( ri.firstAlphaPassRange < ri.geometric.surfaceRange ) {
					hwssVolState.competitionAvailable = false;
				}
				hwssVolState.AdvanceBoundary( segmentLogNoEvent, ri.geometric.surfaceRange );
				ContinueAcrossNullBoundary( ri, currentRay, iorStack, rejectZeroDistanceBoundary );
				depthIncrement = 0u;
				continueSameTransportSegment = true;
				preserveSegmentOrigin = true;
				continue;
			}

			if( !pathDepthAllowsContinuation ) {
				break;
			}

			// Miss — environment / radiance map
			if( !bHit ) {
				const bool soloSuppressEnv = pLS && pLS->IsSoloActive() &&
					!pLS->IsSoloTargetEnvironment();
				if( pRadianceMap && !soloSuppressEnv ) {
					Scalar W_miss[SampledWavelengths::N];
					Scalar priorW_miss[SampledWavelengths::N];
					Scalar sMiss = -RISE_INFINITY;
					if( bundle.ComputeWeights( W_miss, priorW_miss, sMiss ) ) {
						Scalar wMis = Scalar( 1.0 );
						const bool isPrimaryEscape = ( depth == 0u && volumeBounces == 0u );
						if( !isPrimaryEscape && bsdfMisPdf > 0.0 && pLS &&
							pLS->GetEnvironmentSampler() && pLS->GetEnvironmentSampler()->IsValid() ) {
							const Scalar envPdf = pLS->GetEnvironmentSampler()->Pdf( currentRay.Dir() );
							if( envPdf > 0.0 ) {
								wMis = PowerHeuristic( bsdfMisPdf, envPdf );
							}
						}
						const bool directEnvEscape = bIndirectOnly &&
							( isPrimaryEscape ||
							  lastScatterWasCameraDirect ||
							  ( depth == 1u && volumeBounces == 0u && !bPassedThroughSpecular && bsdfMisPdf > 0.0 ) );
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( !bundle.active[w] || !(W_miss[w] > 0.0) ) continue;
							const Scalar Le = pRadianceMap->GetRadianceNM( currentRay, rast, bundle.nms[w] );
							if( !(Le > 0.0) ) continue;
							Scalar contrib = W_miss[w] * Le * wMis;
							if( !isPrimaryEscape ) contrib = clampScalar( contrib, stabilityConfig.indirectClamp );
							if( directEnvEscape ) {
								if( pDirectResult ) pDirectResult[w] += contrib;
							} else {
								hwssResult[w] += contrib;
							}
						}
					}
				}
				break;
			}
		}
		else if( ri.geometric.bHit && IsExactNullBoundaryMaterial( ri.pMaterial ) )
		{
			// [P0-3]: Direct IntegrateFromHitHWSS entry on an exact null boundary
			// (processInitialMedium == false) crosses the boundary cleanly.
			hwssVolState.AdvanceBoundary( segmentLogNoEvent, ri.geometric.surfaceRange );
			ContinueAcrossNullBoundary( ri, currentRay, iorStack, rejectZeroDistanceBoundary );
			depthIncrement = 0u;
			continueSameTransportSegment = true;
			preserveSegmentOrigin = true;
			continue;
		}

		// ================================================================
		// Surface Hit Processing
		// ================================================================
		if( !ri.geometric.bHit || !ri.pMaterial ) break;

		const bool wasEnteredFromVolumeScatter = enteredFromVolumeScatter;
		if( !enteredFromVolumeScatter ) {
			sampler.StartStream( 16 + depth );
		}
		enteredFromVolumeScatter = false;

		// Preserve unmodified hit before ApplyModifier/stamping in case we delegate to NM
		const RayIntersection rawHitForDelegate( ri );

		{
			Scalar gradedScale;
			if( GradedIndexMedium::Advance( iorStack, ri.geometric.ptIntersection,
					GradedIndexMedium::eRadiance, gradedScale ) &&
				gradedScale != Scalar( 1 ) && gradedScale > Scalar( 0 ) &&
				RISE::IsFiniteDouble( gradedScale ) )
			{
				const Scalar logGraded = std::log( gradedScale );
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					if( bundle.IsLaneAlive( w ) ) {
						bundle.logBeta[w] += logGraded;
					}
				}
			}
		}

		const Scalar ambIOR = iorStack.top();
		ri.geometric.ambientIOR = ( ambIOR > Scalar( 0 ) ) ? ambIOR : Scalar( 1.0 );
		ri.geometric.glossyFilterWidth = glossyFilterWidth;
		if( ri.pModifier ) {
			ri.pModifier->Modify( ri.geometric );
		}
		iorStack.SetCurrentObject( ri.pObject );

		const IObject* pMediumObject = 0;
		const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
			iorStack, &scene, pMediumObject );

		Scalar W_surf[SampledWavelengths::N];
		Scalar priorW_surf[SampledWavelengths::N];
		Scalar sSurf = -RISE_INFINITY;
		if( !bundle.ComputeWeights( W_surf, priorW_surf, sSurf ) ) break;

		// PART 1: Surface emission
		{
			IEmitter* pEmitter = ri.pMaterial->GetEmitter();
			const bool soloSuppressEmission = pLS && pLS->IsSoloActive() &&
				!( ri.pObject && pLS->IsSoloTargetLuminary( ri.pObject ) );
			if( pEmitter && considerEmission && !soloSuppressEmission ) {
				const bool isPrimaryEmit = ( depth == 0u && volumeBounces == 0u );
				Scalar wMis = Scalar( 1.0 );
				if( !isPrimaryEmit && bsdfMisPdf > 0.0 && pLS &&
					ri.pObject && ri.pObject != pNEESelfObject &&
					!PTEmitterOutsideLightTable( pLS, ri ) ) {
					if( !pLS->IsRISActive() ) {
						const Scalar area = ri.pObject->GetArea();
						const Scalar cosLight = std::fabs( Vector3Ops::Dot( -currentRay.Dir(), ri.geometric.vGeomNormal ) );
						const Scalar dist = Vector3Ops::Magnitude( Vector3Ops::mkVector3( ri.geometric.ptIntersection, segmentStartOrigin ) );
						if( area > 0.0 && cosLight > 0.0 && dist > 0.0 ) {
							const Scalar pdfSelect = pLS->CachedPdfSelectLuminary(
								*ri.pObject, segmentStartOrigin, Vector3(0,0,0) );
							if( pdfSelect > 0.0 ) {
								const Scalar pLight = pdfSelect * ( dist * dist ) / ( area * cosLight );
								wMis = PowerHeuristic( bsdfMisPdf, pLight );
							}
						}
					} else {
						wMis = Scalar( 0.0 );
					}
				}
				const bool directSurfEmit = bIndirectOnly &&
					( isPrimaryEmit ||
					  lastScatterWasCameraDirect ||
					  ( depth == 1u && volumeBounces == 0u && !bPassedThroughSpecular && bsdfMisPdf > 0.0 ) );
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					if( !bundle.active[w] || !(W_surf[w] > 0.0) ) continue;
					const Scalar Le = pEmitter->emittedRadianceNM(
						ri.geometric, -currentRay.Dir(), ri.geometric.vNormal, bundle.nms[w] );
					if( !(Le > 0.0) ) continue;
					Scalar contrib = W_surf[w] * Le * wMis;
					if( !isPrimaryEmit ) contrib = clampScalar( contrib, stabilityConfig.directClamp );
					if( directSurfEmit ) {
						if( pDirectResult ) pDirectResult[w] += contrib;
					} else {
						hwssResult[w] += contrib;
					}
				}
			}
		}

		// Build wavelength-bound continuation closures and check delegation triggers
		const bool clayOverride = EffectivePathTracingClayOverride( rc, mClayOverride );
		const IMaterial* continuationMaterial = clayOverride ? pClayMaterial : ri.pMaterial;
		const bool materialSupported = clayOverride ||
			IsExactSupportedContinuationMaterial( continuationMaterial );
		const bool hasSMS = ( bSMSEnabled && pSolver != nullptr );
		const bool hasSSS = ( ri.pMaterial->GetDiffusionProfile() != nullptr ||
			ri.pMaterial->GetRandomWalkSSSParams() != nullptr );
		bool needDelegate = hasSMS || hasSSS || !materialSupported;

		ContinuationClosureNMGuard closureGuards[SampledWavelengths::N];
		const IContinuationClosureNM* closures[SampledWavelengths::N] = { 0, 0, 0, 0 };
		bool anyContinuous = false;
		bool anyPureDelta = false;

		if( !needDelegate && continuationMaterial ) {
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !bundle.IsLaneAlive( w ) ) continue;
				ContinuationPathState ps;
				ps.pathDepth = depth;
				ps.rrMinDepth = rrMinDepth;
				ps.rrThreshold = rrThreshold;
				ps.importance = initialImportance * W_surf[w];
				closureGuards[w].Reset(
					continuationMaterial->MakeContinuationClosureNM(
						ri.geometric, iorStack, bundle.nms[w], ps ) );
				closures[w] = closureGuards[w].Get();
				if( !closures[w] ) {
					needDelegate = true;
					break;
				}
				if( closures[w]->GetLobeMask() != eContinuationLobeNone ) {
					if( closures[w]->HasContinuousLobes() ) anyContinuous = true;
					else anyPureDelta = true;
				}
			}
			// [P0-2]: Delegate if active lanes mix delta and continuous lobes
			if( anyContinuous && anyPureDelta ) {
				needDelegate = true;
			}
			// [P0-2]: Delegate if continuous transmissive closure (RoughDielectric)
			// has dispersive outgoing IOR stack across active lanes (checked BEFORE PART 2).
			if( !needDelegate && anyContinuous ) {
				const Vector3 probeMinus( -ri.geometric.vNormal.x, -ri.geometric.vNormal.y, -ri.geometric.vNormal.z );
				const Vector3 probePlus = ri.geometric.vNormal;
				bool refHasOut = false;
				IORStack refOutStack( 1.0 );
				bool refSet = false;
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					if( !closures[w] ) continue;
					IORStack sOut( 1.0 );
					bool hasOut = closures[w]->ResolveOutgoingIORStack( probeMinus, sOut );
					if( !hasOut ) hasOut = closures[w]->ResolveOutgoingIORStack( probePlus, sOut );
					if( !refSet ) {
						refHasOut = hasOut;
						if( hasOut ) refOutStack = sOut;
						refSet = true;
					} else {
						if( hasOut != refHasOut ) { needDelegate = true; break; }
						if( hasOut && ( !sOut.SameInterfaces(refOutStack) ||
							std::fabs(sOut.top() - refOutStack.top()) > Scalar(1e-12) ) ) {
							needDelegate = true;
							break;
						}
					}
				}
			}
			// [B-P0-1]: Unconditional pre-sampling pure-delta compatibility check.
			// Never delegate conditionally after drawing xiLobe (that biases
			// reflection vs refraction on dispersive or chromatic-absorbing glass).
			if( !needDelegate && anyPureDelta ) {
				const unsigned int refMask = closures[0] ? closures[0]->GetLobeMask() : eContinuationLobeNone;
				if( refMask == eContinuationLobeNone ) {
					needDelegate = true;
				} else {
					for( unsigned int w = 0; w < SampledWavelengths::N && !needDelegate; ++w ) {
						if( !closures[w] ) continue;
						if( closures[w]->GetLobeMask() != refMask ) {
							needDelegate = true;
							break;
						}
					}
					const unsigned int bits[4] = {
						eContinuationLobeDiffuse, eContinuationLobeGlossy,
						eContinuationLobeTransmission, eContinuationLobeTranslucent
					};
					const Point2 probeXiDir( Scalar(0.37), Scalar(0.61) );
					for( unsigned int b = 0; b < 4u && !needDelegate; ++b ) {
						if( (refMask & bits[b]) == 0u ) continue;
						ContinuationSampleNM refProbe;
						if( !closures[0]->SampleSubset( bits[b], Scalar(0.5), probeXiDir, Scalar(0.0), false, refProbe ) ||
							!refProbe.horizonPassed ||
							!(closures[0]->GetSelectionMass( bits[b] ) > 0.0) ) {
							needDelegate = true;
							break;
						}
						const Vector3 refDir = Vector3Ops::Normalize( refProbe.ray.Dir() );
						for( unsigned int w = 1; w < SampledWavelengths::N; ++w ) {
							if( !closures[w] ) continue;
							ContinuationSampleNM compProbe;
							if( !closures[w]->SampleSubset( bits[b], Scalar(0.5), probeXiDir, Scalar(0.0), false, compProbe ) ||
								!compProbe.horizonPassed ||
								!(closures[w]->GetSelectionMass( bits[b] ) > 0.0) ) {
								needDelegate = true;
								break;
							}
							const Vector3 compDir = Vector3Ops::Normalize( compProbe.ray.Dir() );
							if( Vector3Ops::Dot( compDir, refDir ) < Scalar(1.0) - Scalar(1e-12) ) {
								needDelegate = true;
								break;
							}
							if( compProbe.hasIORStackTransition != refProbe.hasIORStackTransition ) {
								needDelegate = true;
								break;
							}
							if( refProbe.hasIORStackTransition ) {
								if( static_cast<bool>(refProbe.nextIORStack) != static_cast<bool>(compProbe.nextIORStack) ) {
									needDelegate = true;
									break;
								}
								if( refProbe.nextIORStack && compProbe.nextIORStack &&
									( !compProbe.nextIORStack->SameInterfaces( *refProbe.nextIORStack ) ||
									  std::fabs( compProbe.nextIORStack->top() - refProbe.nextIORStack->top() ) > Scalar(1e-12) ) ) {
									needDelegate = true;
									break;
								}
							}
						}
					}
				}
			}
		}

		if( needDelegate ) {
			delegateRemainingToNM( rawHitForDelegate, depth, W_surf, wasEnteredFromVolumeScatter );
			break;
		}

		// Union lobe mask across alive lanes & bounce-limit availability
		unsigned int unionFullMask = eContinuationLobeNone;
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( closures[w] ) unionFullMask |= closures[w]->GetLobeMask();
		}
		if( unionFullMask == eContinuationLobeNone ) {
			if( pAOV && !pAOV->valid && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
				EvaluateMaterialAOVGuides( ri, ri.geometric, clayOverride, pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
			break;
		}

		const ContinuationAvailability surfaceAvailability =
			ResolveContinuationAvailability(
				unionFullMask, depth + 1u < maxDepth,
				diffuseBounces, glossyBounces,
				transmissionBounces, translucentBounces,
				stabilityConfig );

		const bool surfaceVolumeNEECompetes = !IsSSSContainmentActive() &&
			pLS && pLS->HasVolumeEmission( true ) && anyContinuous;
		bool surfaceVolumeEndpointAttempted = false;
		if( surfaceVolumeNEECompetes ) {
			pLS->SampleSpectralVolumeEmissionVertex( sampler, activeVolumeVertexSample );
			surfaceVolumeEndpointAttempted = activeVolumeVertexSample.WasEndpointAttempted();
			if( surfaceVolumeEndpointAttempted ) {
				mSurfaceVolumeEndpointAttemptCount.fetch_add( 1, std::memory_order_relaxed );
			}
		}

		// PART 2: Direct lighting (ordinary NEE + volume NEE)
		const IBSDF* pBRDF = clayOverride ? pClayBRDF : ri.pMaterial->GetBSDF();
		const IMaterial* pNEEMaterial = clayOverride ? pClayMaterial : ri.pMaterial;
		if( pLS && ( pBRDF || surfaceVolumeNEECompetes ) ) {
			Scalar directAll[SampledWavelengths::N] = { 0, 0, 0, 0 };
			if( pBRDF ) {
				const unsigned int directVertexMask = surfaceAvailability.vertexMask & unionFullMask;
				const bool bBsdfPartner = ( directVertexMask != eContinuationLobeNone );
				pLS->EvaluateDirectLightingFireHWSS(
					ri.geometric, pBRDF, pNEEMaterial, bundle.nms, bundle.active, priorW_surf,
					caster, sampler, ri.pObject, pCurrentMedium, false, pMediumObject,
					&iorStack, depth == startDepth ? castRRCompensation_ : Scalar(1.0),
					bBsdfPartner, &iorStack,
					bBsdfPartner ? closures : nullptr, directVertexMask,
					nullptr, Vector3(0,0,0), directAll );
			}
			if( surfaceVolumeNEECompetes ) {
				Scalar volDirect[SampledWavelengths::N];
				pLS->EvaluateSpectralVolumeDirectLightingFromClosureFireHWSS(
					ri.geometric, closures, surfaceAvailability,
					bundle.nms, bundle.active, bundle.relLogP, sSurf, bundle.nOrig,
					activeVolumeVertexSample, pCurrentMedium, pMediumObject, &iorStack,
					volumeBounces >= stabilityConfig.maxVolumeBounce, volDirect );
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					directAll[w] += volDirect[w];
				}
			}
			const bool routeDirect = bIndirectOnly && depth == 0u && volumeBounces == 0u;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !bundle.active[w] || !(W_surf[w] > 0.0) ) continue;
				const Scalar dClamped = clampScalar( directAll[w], stabilityConfig.directClamp );
				const Scalar contrib = W_surf[w] * dClamped;
				if( !(contrib > 0.0) ) continue;
				if( routeDirect ) {
					if( pDirectResult ) pDirectResult[w] += contrib;
				} else {
					hwssResult[w] += contrib;
				}
			}
		}

		// PART 3: Surface continuation
		const unsigned int marchMask = surfaceAvailability.marchMask & unionFullMask;
		if( marchMask == eContinuationLobeNone || !closures[0] ) {
			if( pAOV && !pAOV->valid && anyContinuous && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
				EvaluateMaterialAOVGuides( ri, ri.geometric, clayOverride, pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
			break;
		}
		const unsigned int heroMask = closures[0]->GetLobeMask() & marchMask;
		if( heroMask == eContinuationLobeNone ) {
			// Hero lane has zero support at this surface (e.g. narrowband zero-albedo hero).
			// Terminate per Wilkie fixed-N_orig rule so active permutations compensate.
			if( pAOV && !pAOV->valid && anyContinuous && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
				EvaluateMaterialAOVGuides( ri, ri.geometric, clayOverride, pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
			break;
		}

		const Scalar xiLobe = sampler.Get1D();
		const Scalar xiDirU = sampler.Get1D();
		const Scalar xiDirV = sampler.Get1D();
		const Scalar xiRR = sampler.Get1D();
		const Point2 xiDir( xiDirU, xiDirV );
		const bool terminalSourceOnly =
			( surfaceAvailability.vertexMask & unionFullMask ) != marchMask;

		ContinuationSampleNM heroSample;
		if( anyContinuous ) {
			if( !closures[0]->SampleSubset(
				heroMask, xiLobe, xiDir, xiRR, !terminalSourceOnly, heroSample ) ) {
				break;
			}
			if( pAOV && !pAOV->valid && !heroSample.singular &&
				rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
				EvaluateMaterialAOVGuides( ri, ri.geometric, clayOverride, pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
			if( !heroSample.horizonPassed || !heroSample.rouletteSurvived ||
				!PathTransportUtilities::IsPositiveFiniteDensity( heroSample.reachPdf ) ) {
				break;
			}

			const Vector3 wo = heroSample.ray.Dir();
			Scalar fCos[SampledWavelengths::N];
			Scalar logDirPdf[SampledWavelengths::N];
			Scalar barPBsdf = 0.0;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				fCos[w] = 0.0;
				logDirPdf[w] = -RISE_INFINITY;
				if( !bundle.IsLaneAlive( w ) || !closures[w] ) continue;
				const unsigned int maskW = closures[w]->GetLobeMask() & marchMask;
				if( maskW == eContinuationLobeNone ) continue;
				const Scalar fc = closures[w]->EvaluateCosWeightedSubset( maskW, wo, ri.geometric.vNormal );
				const bool laneTerminal = ( surfaceAvailability.vertexMask & closures[w]->GetLobeMask() ) != maskW;
				const Scalar pr = laneTerminal
					? closures[w]->PdfMarchMarginal( maskW, wo )
					: closures[w]->PdfReachMarginal( maskW, wo );
				if( RISE::IsFiniteDouble(fc) && fc > 0.0 &&
					PathTransportUtilities::IsPositiveFiniteDensity(pr) ) {
					fCos[w] = fc;
					logDirPdf[w] = std::log( pr );
				}
				const unsigned int vMaskW = surfaceAvailability.vertexMask & closures[w]->GetLobeMask();
				if( priorW_surf[w] > 0.0 && vMaskW != eContinuationLobeNone ) {
					const Scalar pm = closures[w]->PdfMarginal( vMaskW, wo );
					if( RISE::IsFiniteDouble(pm) && pm > 0.0 ) {
						barPBsdf += priorW_surf[w] * pm;
					}
				}
			}

			// Record HWSS volume segment state BEFORE updating bundle
			hwssVolState.Reset();
			hwssVolState.competitionAvailable = surfaceVolumeEndpointAttempted;
			hwssVolState.continuationSingular = false;
			hwssVolState.pivots = ( surfaceVolumeEndpointAttempted && activeVolumeVertexSample.HasPivots() )
				? &activeVolumeVertexSample.Pivots() : nullptr;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				hwssVolState.relLogPAtVertex[w] = bundle.relLogP[w];
				hwssVolState.logDirPdf[w] = logDirPdf[w];
				hwssVolState.logBoundarySurv[w] = 0.0;
			}
			hwssVolState.sVert = sSurf;
			hwssVolState.distanceOffset = 0.0;
			hwssVolState.vertexOrigin = ri.geometric.ptIntersection;
			hwssVolState.hasVertexOrigin = true;
			hwssVolState.nOrig = bundle.nOrig;

			const Scalar zeros[SampledWavelengths::N] = { 0, 0, 0, 0 };
			if( !bundle.ApplyLogStep( zeros, fCos, logDirPdf ) ) break;

			bsdfPdf = barPBsdf;
			bsdfMisPdf = barPBsdf;
		} else {
			// Pure-delta closure (verified non-dispersive and identical-mask across
			// all alive lanes in the pre-PART-2 validation block above).
			if( !closures[0]->SampleSubset( heroMask, xiLobe, xiDir, Scalar(0.0), false, heroSample ) ||
				!heroSample.horizonPassed ) {
				break;
			}
			Scalar rawWeight[SampledWavelengths::N] = { 0, 0, 0, 0 };
			Scalar selectProb[SampledWavelengths::N] = { 0, 0, 0, 0 };
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !bundle.IsLaneAlive( w ) || !closures[w] ) continue;
				const unsigned int maskW = closures[w]->GetLobeMask() & marchMask;
				if( (maskW & heroSample.lobe) == 0u ) continue;
				ContinuationSampleNM compSample;
				if( !closures[w]->SampleSubset( heroSample.lobe, Scalar(0.5), xiDir, Scalar(0.0), false, compSample ) ||
					!compSample.horizonPassed ) {
					continue;
				}
				Scalar totalMass = 0.0;
				const unsigned int bits[4] = {
					eContinuationLobeDiffuse, eContinuationLobeGlossy,
					eContinuationLobeTransmission, eContinuationLobeTranslucent
				};
				for( unsigned int b = 0; b < 4u; ++b ) {
					if( maskW & bits[b] ) totalMass += closures[w]->GetSelectionMass( bits[b] );
				}
				const Scalar lobeMass = closures[w]->GetSelectionMass( heroSample.lobe );
				if( !(totalMass > 0.0) || !(lobeMass > 0.0) ) continue;
				selectProb[w] = lobeMass / totalMass;
				rawWeight[w] = compSample.throughput;
			}

			// Compute symmetric post-step bundle RR for pure-delta continuation
			Scalar deltaRRProb = Scalar( 1.0 );
			if( !terminalSourceOnly && depth >= rrMinDepth ) {
				HWSSBundleState probeBundle = bundle;
				Scalar zerosP[SampledWavelengths::N] = { 0, 0, 0, 0 };
				Scalar logSelP[SampledWavelengths::N];
				for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
					logSelP[w] = ( selectProb[w] > 0.0 ) ? std::log(selectProb[w]) : -RISE_INFINITY;
				}
				if( probeBundle.ApplyLogStep( zerosP, rawWeight, logSelP ) ) {
					Scalar Wp[SampledWavelengths::N], prP[SampledWavelengths::N], sP = 0.0;
					if( probeBundle.ComputeWeights( Wp, prP, sP ) ) {
						Scalar maxWp = 0.0;
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( Wp[w] > maxWp ) maxWp = Wp[w];
						}
						const Scalar effMaxWp = maxWp * initialImportance;
						deltaRRProb = PathTransportUtilities::RussianRouletteSurvivalProbability(
							depth, rrMinDepth, rrThreshold, effMaxWp, effMaxWp );
					}
				}
			}
			if( !(deltaRRProb > 0.0) || ( !terminalSourceOnly && xiRR >= deltaRRProb ) ) {
				break;
			}
			Scalar logStepDelta[SampledWavelengths::N];
			const Scalar logDeltaRR = std::log( deltaRRProb );
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				logStepDelta[w] = ( selectProb[w] > 0.0 ) ? ( std::log(selectProb[w]) + logDeltaRR ) : -RISE_INFINITY;
			}
			const Scalar zeros[SampledWavelengths::N] = { 0, 0, 0, 0 };
			if( !bundle.ApplyLogStep( zeros, rawWeight, logStepDelta ) ) break;

			hwssVolState.Reset();
			hwssVolState.continuationSingular = true;
			bsdfPdf = Scalar( 0.0 );
			bsdfMisPdf = Scalar( 0.0 );
		}

		// Update bounce counters & glossy filter width
		if( heroSample.type == ScatteredRay::eRayReflection &&
			!heroSample.singular && stabilityConfig.filterGlossy > 0.0 ) {
			glossyFilterWidth += stabilityConfig.filterGlossy;
		}
		switch( heroSample.type ) {
			case ScatteredRay::eRayDiffuse:
				rayType = heroSample.singular ? IRayCaster::RAY_STATE::eRaySpecular : IRayCaster::RAY_STATE::eRayDiffuse;
				++diffuseBounces;
				break;
			case ScatteredRay::eRayReflection:
				rayType = IRayCaster::RAY_STATE::eRaySpecular;
				++glossyBounces;
				break;
			case ScatteredRay::eRayRefraction:
				rayType = IRayCaster::RAY_STATE::eRaySpecular;
				++transmissionBounces;
				break;
			case ScatteredRay::eRayTranslucent:
				rayType = IRayCaster::RAY_STATE::eRaySpecular;
				++translucentBounces;
				break;
			default:
				rayType = IRayCaster::RAY_STATE::eRaySpecular;
				break;
		}

		if( heroSample.singular ) {
			bPassedThroughSpecular = true;
			lastScatterWasCameraDirect = false;
		} else {
			bPassedThroughSpecular = false;
			lastScatterWasCameraDirect = ( depth == 0u && volumeBounces == 0u );
		}
		pNEESelfObject = ri.pObject;
		considerEmission = true;

		const bool bStraightDeltaPassThrough =
			heroSample.singular && ri.pMaterial->HasDeltaPassThrough() &&
			Vector3Ops::Dot( heroSample.ray.Dir(), currentRay.Dir() ) > Scalar(1.0) - Scalar(1e-6);
		if( !bStraightDeltaPassThrough ) {
			isCameraRaySegment = false;
		}

		currentRay = heroSample.ray;
		currentRay.Advance( 1e-8 );
		if( heroSample.hasIORStackTransition && heroSample.nextIORStack ) {
			iorStack = *heroSample.nextIORStack;
		}
		pLoopContactTarget = BSSRDFSampling::ContactReturnTarget( ri, heroSample.ray.Dir() );
		if( pLoopContactTarget ) {
			pLoopContactSource = ri.pObject;
			loopContactPoint = ri.geometric.ptIntersection;
		}
	}
}


//////////////////////////////////////////////////////////////////////
// IntegrateFromHitHWSS — Hero wavelength spectral sampling variant
// starting from a pre-computed surface hit.
//
// For SPF-only materials and SSS materials, falls back to
// per-wavelength IntegrateFromHitNM.  For BSDF materials, hero
// wavelength drives direction sampling and companions evaluate
// throughput at the hero's geometric direction.
//////////////////////////////////////////////////////////////////////

void PathTracingIntegrator::IntegrateFromHitHWSS(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const RayIntersection& firstHit,
	SampledWavelengths& swl,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	unsigned int startDepth,
	const IORStack& initialIorStack,
	Scalar bsdfPdf,
	bool considerEmission,
	Scalar importance,
	IRayCaster::RAY_STATE::RayType rayType,
	unsigned int diffuseBounces,
	unsigned int glossyBounces,
	unsigned int transmissionBounces,
	unsigned int translucentBounces,
	unsigned int volumeBounces,
	Scalar glossyFilterWidth,
	Scalar hwssResult[SampledWavelengths::N],
	PixelAOV* pAOV,
	Scalar bsdfMisPdf_,
	Scalar castRRCompensation_,
	const IORStack* preseededOriginLanes_,
	const IObject* pNEESelfObject_,
	Scalar* pDirectResult,
	bool lastScatterWasCameraDirect_initial
	) const
{
    // Phase 4 (docs/SMS_EXTENDED_DESIGN.md, "Phase 4 implementation
    // record"): with extended mode active every lane evaluates SMS in its
    // OWN NM query domain -- anchor eligibility, estimators A/B, DL-344's
    // shadow switch -- and owns or keeps a BSDF-sampled emitter hit by the
    // shared predicate in that domain, here and in every NM delegation.
    // A caller's forced-legacy scope (RayCaster::CastRayHWSS) or an
    // inactive extended mode keeps today's legacy HWSS exactly.
    const bool bSMSExtendedLoopHW = pSolver && !rc.smsForceLegacy && pSolver->ExtendedModeActive( scene );
    const SMSLegacyModeScope smsMode(rc, !bSMSExtendedLoopHW);
    if(!bSMSExtendedLoopHW && pSolver && pSolver->ExtendedModeActive(scene)) pSolver->WarnHWSSLegacyMode();
    // The `smsIgnoreExtended_` value every NM delegation below receives.
    const bool smsLegacyHandOff = !bSMSExtendedLoopHW;
	// Initialize results
	for( unsigned int i = 0; i < SampledWavelengths::N; i++ ) {
		hwssResult[i] = 0;
	}

	// DL-74: this body has NO guiding block of its own, so every density it
	// PRODUCES is both the true sampling density and the MIS partner.  What
	// it CONSUMES is a different matter: the caller may have entered from
	// `RayCaster`'s volume phase-scatter continuation, whose two fields
	// differ under volume guiding, so the incoming partner is carried
	// separately and used for every weight below.  Negative = "same as
	// bsdfPdf" (every camera-ray and legacy-rasterizer entry).
	Scalar bsdfMisPdf = bsdfMisPdf_ < 0 ? bsdfPdf : bsdfMisPdf_;
	// The object the last scattering vertex stood on, when that vertex is
	// one of this loop's own surface vertices.  Light sampling never selects
	// the luminary it is shading (LightSampler's self-exclusion), so a
	// scattered ray that comes back to the SAME object -- a non-convex
	// emitter lighting itself -- is the only estimator of that light and
	// keeps full weight.  Null for a volume vertex (its NEE excludes
	// nothing).  At entry it is the caller's (`pNEESelfObject_`): a
	// continuation handed through RayCaster::CastRay names the object
	// its own light sampling excluded in RAY_STATE.
	const IObject* pNEESelfObject = pNEESelfObject_;

	// Fast-mode albedo/normal fallback for callers that begin from a
	// pre-computed hit. Root camera-ray entry points normally record this
	// before medium sampling; they also own primary-depth capture. Accurate
	// mode skips this and records at the first non-delta scatter below.
	// Albedo/normal are wavelength-independent, so the hero bundle records once.
	if( pAOV && !pAOV->valid && firstHit.geometric.bHit &&
		!IsExactNullBoundaryMaterial( firstHit.pMaterial ) &&
	    rc.aovPrefilterMode == OidnPrefilter::Fast )
	{
		EvaluateMaterialAOVGuides( firstHit, firstHit.geometric,
			EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
			pAOV->albedo, pAOV->normal );
		pAOV->valid = true;
	}

	const LightSampler* preparedLights = caster.GetLightSampler();
	const IMedium* curInitialMedium = MediumTracking::GetCurrentMedium( initialIorStack, &scene );
	if( ( preparedLights && ( preparedLights->SceneHasFireMedia() || preparedLights->HasVolumeEmission( true ) ) ) ||
		( curInitialMedium && curInitialMedium->IsFireMedium() ) )
	{
		bool canRunNativeFireHWSS = ( swl.NumActive() > 1u && !swl.terminated[0] );
		std::optional<HWSSLaneSeeds> fireLaneSeeds;
		const IORStack* originLanes = preseededOriginLanes_;
		if( canRunNativeFireHWSS && !originLanes && initialIorStack.Depth() > 1 ) {
			fireLaneSeeds.emplace( initialIorStack, swl,
				firstHit.geometric.ray.origin,
				Point3Ops::mkPoint3( firstHit.geometric.ray.origin, firstHit.geometric.ray.Dir() * ( firstHit.geometric.range * 0.5 ) ),
				scene, true );
			originLanes = fireLaneSeeds->s;
		}
		if( canRunNativeFireHWSS && originLanes ) {
			for( unsigned int i = 1; i < SampledWavelengths::N; ++i ) {
				if( !swl.terminated[i] &&
					( !originLanes[i].SameInterfaces( initialIorStack ) ||
					  std::fabs( originLanes[i].top() - initialIorStack.top() ) > Scalar(1e-12) ) ) {
					canRunNativeFireHWSS = false;
					break;
				}
			}
		}
		if( canRunNativeFireHWSS ) {
			IntegrateFromHitFireHWSS(
				rc, rast, firstHit, swl, scene, caster, sampler, pRadianceMap,
				startDepth, initialIorStack, bsdfPdf, considerEmission, importance,
				rayType, diffuseBounces, glossyBounces, transmissionBounces,
				translucentBounces, volumeBounces, glossyFilterWidth,
				hwssResult, pAOV, bsdfMisPdf, castRRCompensation_,
				pNEESelfObject, pDirectResult, lastScatterWasCameraDirect_initial,
				/*processInitialMedium=*/false );
			return;
		}
		// Single-lane or dispersive-origin fallback: exact per-wavelength NM with CRN.
		if( !preseededOriginLanes_ && !fireLaneSeeds.has_value() ) {
			fireLaneSeeds.emplace( initialIorStack, swl,
				firstHit.geometric.ray.origin,
				Point3Ops::mkPoint3( firstHit.geometric.ray.origin, firstHit.geometric.ray.Dir() * ( firstHit.geometric.range * 0.5 ) ),
				scene, true );
		}
		const unsigned int laneSeed = static_cast<unsigned int>(
			rc.random.CanonicalRandom() * 4294967296.0 );
		RandomNumberGenerator laneRng( laneSeed );
		RuntimeContext laneRc( laneRng, rc.pass, rc.bThreaded );
		laneRc.pSampler = rc.pSampler;
		laneRc.bFastPreview = rc.bFastPreview;
		laneRc.smsForceLegacy = rc.smsForceLegacy;
		laneRc.hasPathTracingVariantConfig = rc.hasPathTracingVariantConfig;
		laneRc.pathTracingMaxDepth = rc.pathTracingMaxDepth;
		laneRc.pathTracingIndirectOnly = rc.pathTracingIndirectOnly;
		laneRc.pathTracingClayOverride = rc.pathTracingClayOverride;
		laneRc.pNativePTSubsurfaceBounceCap = rc.pNativePTSubsurfaceBounceCap;
		laneRc.pStabilityConfig = rc.pStabilityConfig;
		laneRc.pOptimalMIS = rc.pOptimalMIS;
		laneRc.pProgressiveFilm = rc.pProgressiveFilm;
		laneRc.totalProgressiveSPP = rc.totalProgressiveSPP;
		laneRc.sampleSeedSalt = rc.sampleSeedSalt;
		laneRc.aovPrefilterMode = rc.aovPrefilterMode;
		laneRc.pAOV = rc.pAOV;
#ifdef RISE_ENABLE_OPENPGL
		laneRc.pGuidingField = rc.pGuidingField;
		laneRc.guidingAlpha = rc.guidingAlpha;
		laneRc.guidingLearnedAlpha = rc.guidingLearnedAlpha;
		laneRc.maxGuidingDepth = rc.maxGuidingDepth;
		laneRc.guidingSamplingType = rc.guidingSamplingType;
		laneRc.guidingRISCandidates = rc.guidingRISCandidates;
#endif
		for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
			if( !swl.terminated[i] ) {
				IORStack laneStack = preseededOriginLanes_ ? IORStack( preseededOriginLanes_[i] ) : std::move( fireLaneSeeds->s[i] );
				GradedIndexMedium::AdoptTrackedTop( laneStack, initialIorStack );
				laneRng.Reseed( laneSeed );
				ScopedMediumTileSeed laneMediumSeed( laneSeed );
				laneRc.smsReferenceRadiance = false;
				Scalar laneDirect = 0;
				hwssResult[i] = IntegrateFromHitNM( laneRc, rast, firstHit,
					swl.lambda[i], scene, caster, sampler, pRadianceMap,
					startDepth, laneStack, bsdfPdf, 0,
					considerEmission, importance, rayType,
					diffuseBounces, glossyBounces, transmissionBounces,
					translucentBounces, volumeBounces, glossyFilterWidth,
					false, false, i == 0 ? pAOV : 0, bsdfMisPdf,
					castRRCompensation_, false, nullptr, smsLegacyHandOff,
					pNEESelfObject, pDirectResult ? &laneDirect : nullptr,
					false, lastScatterWasCameraDirect_initial );
				if( pDirectResult ) {
					pDirectResult[i] += laneDirect;
				}
				if( laneRc.smsReferenceRadiance ) {
					rc.smsReferenceRadiance = true;
				}
			}
		}
		return;
	}

	// Check material at first hit to determine path strategy
	const IBSDF* pBRDF = firstHit.pMaterial ? firstHit.pMaterial->GetBSDF() : 0;

	// ================================================================
	// Fallback 1: SPF-only materials (no BSDF)
	// ================================================================
	if( !pBRDF )
	{
		std::optional<HWSSLaneSeeds> laneSeeds;
		if( !preseededOriginLanes_ ) {
			laneSeeds.emplace( initialIorStack, swl,
				firstHit.geometric.ray.origin,
				Point3Ops::mkPoint3( firstHit.geometric.ray.origin, firstHit.geometric.ray.Dir() * ( firstHit.geometric.range * 0.5 ) ),
				scene, true );
		}
		for( unsigned int i = 0; i < SampledWavelengths::N; i++ )
		{
			if( !swl.terminated[i] )
			{
				// Replay physical containment for each lane (seeded for every
				// lane at once above): a camera already inside a dispersive
				// ambient must not inherit the hero index.
				IORStack laneStack = preseededOriginLanes_ ? IORStack( preseededOriginLanes_[i] ) : std::move( laneSeeds->s[i] );
				// DL-292: the midpoint seed recorded a graded medium's
				// index at the MIDPOINT; the delegated walk's first
				// Advance must telescope from the segment's start.
				GradedIndexMedium::AdoptTrackedTop( laneStack, initialIorStack );
				Scalar laneDirect = 0;
				hwssResult[i] = IntegrateFromHitNM( rc, rast, firstHit,
					swl.lambda[i], scene, caster, sampler, pRadianceMap,
					startDepth, laneStack, bsdfPdf, 0,
					considerEmission, importance, rayType,
					diffuseBounces, glossyBounces, transmissionBounces,
					translucentBounces, volumeBounces, glossyFilterWidth,
						false, false, pAOV, bsdfMisPdf,
						// DL-196: this delegation IS `firstHit` at
						// `startDepth` -- forward the cast-level RR
						// compensation (see this function's own trailing
						// parameter doc).
						castRRCompensation_ , false, nullptr, smsLegacyHandOff, pNEESelfObject,
						pDirectResult ? &laneDirect : nullptr, false, lastScatterWasCameraDirect_initial );
				if( pDirectResult ) {
					pDirectResult[i] += laneDirect;
				}
			}
		}
		return;
	}

	// ================================================================
	// Fallback 2: SSS materials
	// ================================================================
	{
		ISubSurfaceDiffusionProfile* pProfile =
			firstHit.pMaterial ? firstHit.pMaterial->GetDiffusionProfile() : 0;

		const RandomWalkSSSParams* pRWParams =
			firstHit.pMaterial ? firstHit.pMaterial->GetRandomWalkSSSParams() : 0;

		RandomWalkSSSParams rwParamsNM;
		bool hasRWNM = firstHit.pMaterial &&
			firstHit.pMaterial->GetRandomWalkSSSParamsNM( swl.HeroLambda(), rwParamsNM );

		// P2-d fix (review-p2b): under clay_lights the delegated per-
		// wavelength path (IntegrateFromHitNM) now bypasses SSS transport
		// itself (see the diffusion-profile/RW-SSS gates above), so this
		// routing decision would be numerically harmless either way -- but
		// gating it here too keeps clay_lights on the more efficient HWSS
		// hero-bundle path instead of unconditionally falling back to
		// per-wavelength for a surface that no longer has any SSS behavior
		// to represent.
		const bool isHyLIoS = firstHit.pMaterial && firstHit.pMaterial->IsHyperspectralSkin();
		if( ( pProfile || pRWParams || hasRWNM || isHyLIoS ) && !EffectivePathTracingClayOverride( rc, mClayOverride ) )
		{
			std::optional<HWSSLaneSeeds> laneSeeds;
			if( !preseededOriginLanes_ ) {
				laneSeeds.emplace( initialIorStack, swl,
					firstHit.geometric.ray.origin,
					Point3Ops::mkPoint3( firstHit.geometric.ray.origin, firstHit.geometric.ray.Dir() * ( firstHit.geometric.range * 0.5 ) ),
					scene, true );
			}
			for( unsigned int i = 0; i < SampledWavelengths::N; i++ )
			{
				if( !swl.terminated[i] )
				{
					// Replay physical containment for each lane (seeded for
					// every lane at once above).
					IORStack laneStack = preseededOriginLanes_ ? IORStack( preseededOriginLanes_[i] ) : std::move( laneSeeds->s[i] );
					// DL-292: the midpoint seed recorded a graded medium's
					// index at the MIDPOINT; the delegated walk's first
					// Advance must telescope from the segment's start.
					GradedIndexMedium::AdoptTrackedTop( laneStack, initialIorStack );
					Scalar laneDirect = 0;
					hwssResult[i] = IntegrateFromHitNM( rc, rast, firstHit,
						swl.lambda[i], scene, caster, sampler, pRadianceMap,
						startDepth, laneStack, bsdfPdf, 0,
						considerEmission, importance, rayType,
						diffuseBounces, glossyBounces, transmissionBounces,
						translucentBounces, volumeBounces, glossyFilterWidth,
						false, false, pAOV, bsdfMisPdf,
						// DL-196: this delegation IS `firstHit` at
						// `startDepth` too (see the Fallback 1 site above).
						castRRCompensation_ , false, nullptr, smsLegacyHandOff, pNEESelfObject,
						pDirectResult ? &laneDirect : nullptr, false, lastScatterWasCameraDirect_initial );
					if( pDirectResult ) {
						pDirectResult[i] += laneDirect;
					}
				}
			}
			return;
		}
	}

	// ================================================================
	// HWSS path: materials with BSDF, no SSS
	// ================================================================
	// Hero wavelength drives all directional decisions.  Companions
	// evaluate throughput at the hero's geometric direction.

	const Scalar heroNM = swl.HeroLambda();

	// throughputComp[0] is the hero-wavelength throughput; throughputComp[1..N-1]
	// are companion wavelengths.  An earlier draft kept a separate
	// `throughputHero` mirror but every read site now uses throughputComp[0]
	// directly — the mirror was dropped to remove an always-equal bookkeeping
	// pair that the compiler (rightly) flagged as set-but-not-used.
	Scalar throughputComp[SampledWavelengths::N];
	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		throughputComp[w] = 1.0;
	}

	// DL-170: the per-lane MIS-PARTNER density, alongside the per-lane
	// throughput above.  `RAY_STATE::bsdfMisPdf` (the scalar `bsdfMisPdf`
	// local variable below) carries ONE partner across the function-call
	// boundary by design (DL-103's own cost analysis is why -- see that
	// row) -- but ONCE INSIDE this bundle's own loop, nothing forces the
	// hero's aggregate density onto every companion wavelength's own
	// emitter-hit / env-escape weight, and PART 2's NEE arms already
	// evaluate the aggregate `PdfNM` at EACH companion's OWN lambda.
	// `misBsdfPdfComp[0]` mirrors the hero scalar exactly (bit-identical
	// hero lane, see PART 3's update below); `misBsdfPdfComp[1..N-1]` are
	// recomputed once per bounce, at the vertex that produces the
	// continuation, from the SAME aggregate `PdfNM` PART 2 uses -- no
	// sampler draws, so this costs one extra `ISPF::PdfNM` per active
	// companion per non-delta bounce and touches no RNG stream.
	// Initialized to the caller's incoming scalar partner (the only
	// information available before this bundle's own first bounce, and
	// wavelength-independent by construction at that boundary).
	Scalar misBsdfPdfComp[SampledWavelengths::N];
	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		misBsdfPdfComp[w] = bsdfMisPdf;
	}

	RayIntersection ri( firstHit );
	Ray currentRay = ri.geometric.ray;
	IORStack iorStack = initialIorStack;
	bool needsIntersection = false;
	bool rejectZeroDistanceBoundary = false;

	// GUI render modes P2b `indirect` (review-p2c P2-b fix): HWSS twin of
	// the Pel/NM loop's `bPassedThroughSpecular` -- tracks whether the
	// PREVIOUS iteration's BSDF sample (i.e. the depth==0 scatter, by the
	// time depth==1 is being processed) was a delta/specular event.  Used
	// only to gate the depth==1 MIS-partner suppression below (this loop is
	// always entered fresh -- the SPF-only and SSS fallbacks above delegate
	// to IntegrateFromHitNM, which tracks its own copy -- so a plain local
	// initialized false is correct with no carried-in initial value needed).
	bool bPassedThroughSpecular = false;
	bool lastScatterWasCameraDirect = lastScatterWasCameraDirect_initial;
	// DL-295: HWSS twin of the Pel/NM loop's `bSMSChainUncovered` (see
	// PTNextSMSChainUncovered).  This body has no PART 1 latch -- its only
	// SMS suppression is PART 3's `nextConsiderEmission` -- so the state
	// is read there, and forwarded to the no-BSDF NM delegation below.
	bool bSMSChainUncovered = false;
	// DL-295 review P2-2: HWSS twin of the Pel/NM loop's
	// `bHadNonSpecularShading` -- has a non-delta BSDF vertex (where SMS
	// is evaluated) preceded the current chain?  This loop is entered
	// fresh at a camera-ray first hit, so it starts false.
	bool bSMSAnchor = false;
	// DL-372 / DL-336: the anchor + delta chain record (see the Pel/NM
	// loop). Deterministic legacy Snell mode classifies the body's own
	// emitter hits per wavelength and hands the record to NM delegations.
	// Random-seed modes retain suppress-all (DL-378).
	//
	// Phase 4: an extended bundle records the chain in every seeding mode
	// (the canonical predicate needs it, as in the Pel/NM extended loop)
	// and closes DL-378 there: the body's own emitter hits and the NM
	// delegations are classified per lane.
	std::optional<SMSChainRecord> smsChainHWSS;
	if( pSolver && ( bSMSExtendedLoopHW || pSolver->NeedsLegacyChainRecord( caster, true ) ) ) {
		smsChainHWSS.emplace();
	}
	bool smsPendingValidHWSS = false;
	Point3 smsPendingPosHWSS;
	Vector3 smsPendingGNHWSS, smsPendingSNHWSS;
	std::optional<IORStack> smsPendingStackHWSS;
	// Phase 4 lane state (read only by an extended bundle).
	//   smsLaneAnchorNow[w]: lane w's PART 2 at THIS vertex was an SMS
	//     anchor -- `ExtendedAnchorEligible` at swl.lambda[w], the Pel/NM
	//     loop's `smsCurrentAnchor` per lane.  It gates all three switches
	//     of that lane (SMS contribution, DL-344 shadow, suppression).
	//   smsLaneAnchor[w]: the same bit at the recorded anchor (the last
	//     non-delta vertex), i.e. the lane's `bHadNonSpecularShading`.
	//   smsGuardedEmissionHW: PART 3's SMS guard turned `considerEmission`
	//     off (the Pel/NM loop's `smsGuardedEmission`), so PART 1 and the
	//     delegations can still keep a hit a lane does not own.
	bool smsLaneAnchorNow[SampledWavelengths::N];
	bool smsLaneAnchor[SampledWavelengths::N];
	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		smsLaneAnchorNow[w] = false;
		smsLaneAnchor[w] = false;
	}
	bool smsGuardedEmissionHW = false;

	const unsigned int rrMinDepth = stabilityConfig.rrMinDepth;
	const Scalar rrThreshold = stabilityConfig.rrThreshold;

	const LightSampler* pLS = caster.GetLightSampler();
	// GUI render modes P2a fix: HWSS's twin of the Pel/NM loop cap above --
	// was also a hardcoded literal 128; see SetMaxPathDepth's doc.
	const unsigned int maxDepth = EffectivePathTracingMaxDepth( rc, mMaxPathDepth );

	// DL-467: HWSS twin of the Pel/NM loop's flag (see its PART 3).
	bool capEmissionOnly = false;

	// Fire null boundaries: crossing one continues the SAME transport
	// segment (no vertex, no depth increment, no new sampler stream).
	unsigned int depthIncrement = 1;
	bool continueSameTransportSegment = false;
	bool preserveSegmentOrigin = false;
	Point3 segmentStartOrigin = currentRay.origin;
	bool isCameraRaySegment = firstHit.geometric.bIsCameraRay;
	for( unsigned int depth = startDepth; depth < maxDepth; depth += depthIncrement )
	{
		depthIncrement = 1;
		smsPendingValidHWSS = false;

		// Runaway-throughput guard -- see RGB IntegrateFromHit.  HWSS
		// carries per-wavelength throughput in throughputComp[]; take
		// the max across the bundle.
		{
			Scalar maxThr = 0;
			bool anyBad = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				const Scalar v = throughputComp[w];
				if( !RISE::IsFiniteDouble( v ) ) { anyBad = true; break; }
				if( fabs( v ) > maxThr ) maxThr = fabs( v );
			}
			if( anyBad || maxThr > Scalar(1e6) ) {
				break;
			}
		}

		if( !preserveSegmentOrigin ) {
			segmentStartOrigin = currentRay.origin;
		}
		preserveSegmentOrigin = false;
		if( !continueSameTransportSegment ) {
			sampler.StartStream( 16 + depth );
		}
		continueSameTransportSegment = false;

		// ============================================================
		// Intersection + medium transport (spectral, hero drives)
		// ============================================================
		if( needsIntersection )
		{
			ri = RayIntersection( currentRay, rast );
			ri.geometric.glossyFilterWidth = glossyFilterWidth;
			ri.geometric.bIsCameraRay = ( isCameraRaySegment && volumeBounces == 0 );
			ri.geometric.pCamera = scene.GetCamera();
			if( rejectZeroDistanceBoundary ) {
				ri.geometric.minimumSurfaceRange = 0.0;
			}
			scene.GetObjects()->IntersectRaySampled(
				ri, sampler, true, true, rejectZeroDistanceBoundary );
			rejectZeroDistanceBoundary = false;

			bool bHit = ri.geometric.bHit;

			const IObject* pMediumObject = 0;
			const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
				iorStack, &scene, pMediumObject );

			if( pCurrentMedium && volumeBounces >= stabilityConfig.maxVolumeBounce )
			{
				// DL-247 ruling (see the RGB/NM main loop's twin): past the
				// bounce cap the segment is not sampled; each lane carries
				// its OWN deterministic Beer-Lambert transmittance.
				const Scalar maxDist = bHit
					? ( IsExactNullBoundaryMaterial( ri.pMaterial )
						? ri.geometric.surfaceRange : ri.geometric.range )
					: RISE_INFINITY;
				// Fire branch: the medium's additive source along the
				// segment is scored before the cap's attenuation (same
				// full-segment estimator as the sampled branch below).
				Scalar additiveStart = 0.0;
				Scalar additiveEnd = 0.0;
				const bool additiveSegment = PTMediumSegmentInterval(
					*pCurrentMedium, currentRay, maxDist, additiveStart, additiveEnd );
				const Scalar additiveXi = ( !additiveSegment || pCurrentMedium->IsHomogeneous() )
					? 0.0 : rc.random.CanonicalRandom();
				for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
				{
					if( swl.terminated[w] ) {
						continue;
					}
					if( additiveSegment ) {
						hwssResult[w] += throughputComp[w] *
							PTFullSegmentAdditiveEmissionNM(
								*pCurrentMedium, currentRay, additiveStart,
								additiveEnd, swl.lambda[w], additiveXi );
					}
					throughputComp[w] *= pCurrentMedium->EvalTransmittanceNM(
						currentRay, maxDist, swl.lambda[w] );
				}
			}
			else if( pCurrentMedium )
			{
				const Scalar maxDist = bHit
					? ( IsExactNullBoundaryMaterial( ri.pMaterial )
						? ri.geometric.surfaceRange : ri.geometric.range )
					: RISE_INFINITY;
				Scalar additiveStart = 0.0;
				Scalar additiveEnd = 0.0;
				if( PTMediumSegmentInterval(
					*pCurrentMedium, currentRay, maxDist, additiveStart, additiveEnd ) ) {
					const Scalar additiveXi = pCurrentMedium->IsHomogeneous()
						? 0.0 : rc.random.CanonicalRandom();
					for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
						if( !swl.terminated[w] ) {
							hwssResult[w] += throughputComp[w] *
								PTFullSegmentAdditiveEmissionNM(
									*pCurrentMedium, currentRay, additiveStart,
									additiveEnd, swl.lambda[w], additiveXi );
						}
					}
				}
				IndependentSampler mediumSampler( rc.random );
				// Hero wavelength drives free-flight sampling; the MIS
				// combinedPdf is in distance measure (wavelength-independent
				// for equiangular; hero-driven for delta tracking).
				const MediumSampleOutcome mso = SampleDistanceWithEquiangularMIS_NM(
					pCurrentMedium, currentRay, maxDist, bHit,
					heroNM, pLS, CurrentVolumeEmissionSegmentState().pivots,
					mediumSampler );
				const Scalar t_m = mso.t;
				const bool scattered = mso.scattered;

				if( mso.zeroContrib )
				{
					break;
				}

				// `volumeBounces < maxVolumeBounce` holds here (the cap is
				// handled above), so the three branches are exhaustive.
				if( scattered )
				{
					// DL-467: an emission-only segment ends at a scatter.
					if( capEmissionOnly ) {
						break;
					}
					// ====================================================
					// MAIN-LOOP VOLUMETRIC WALK -- HWSS twin.
					//
					// Read IntegrateRayTemplated's CAMERA-RAY VOLUMETRIC
					// WALK first: the estimator, the per-scatter MIS
					// invariant, the loop invariants and the termination
					// rule are all derived there and are NOT restated here.
					// IntegrateRayHWSS's walk is the camera-side HWSS twin
					// of that derivation; this block is the same walk on the
					// SURFACE-BOUNCE -> MEDIUM path, i.e. it is entered only
					// after >= 1 BSDF scatter in this loop (the medium block
					// is gated on `needsIntersection`, which is false on the
					// entry iteration and true from then on).
					//
					// It used to run NEE at the scatter vertex and then
					// `break` out of the shared loop -- the same dropped-
					// continuation loss class wave 4 fixed on camera rays,
					// but reached through a surface bounce instead of
					// directly.  Everything past the first in-medium vertex
					// (order tau*tau' of the signal on that path) was
					// discarded.
					//
					// STRUCTURE.  As on the camera side, the hero bundle
					// SPLITS at a volume scatter: medium coefficients are
					// wavelength-dependent, so each wavelength runs its own
					// walk with its own phase samples, its own directions
					// and its own escape, and the surface hand-off is
					// IntegrateFromHitNM rather than IntegrateFromHitHWSS.
					// The original single-scatter code already made that
					// choice ("fall back to per-wavelength NM"); continuing
					// the walk keeps it.  Consequently only the FIRST
					// segment -- the shared one, sampled before the split --
					// is hero-driven, which is why `walkMso` starts as the
					// hero `mso` and every continuation segment re-samples
					// at ITS OWN `lambda`.
					//
					// DIFFERENCES FROM THE CAMERA-SIDE WALK, all because
					// this one starts MID-PATH rather than at the camera:
					//   - `throughput` starts at `throughputComp[w]`, not 1.
					//   - `walkDepth` / `walkVolumeBounces` start at the
					//     carried `depth` / `volumeBounces`; only
					//     `walkVolumeBounces` advances per scatter (the
					//     VOLUME-DEPTH RULE: a scatter consumes no path
					//     depth), so Russian roulette sees exactly the
					//     `depth + volumeBounces` schedule the RGB/NM main
					//     loop produces by falling through its `continue`
					//     with `depthIncrement = 0`.
					//   - `importance` is the carried path importance -- the
					//     RGB/NM main loop's volume RR reference.  The camera
					//     walks pass 1.0 only because that IS the value at
					//     camera entry.
					//   - no path-depth stop inside the walk: `walkDepth`
					//     < maxDepth holds throughout, and the surface
					//     hand-off is the vertex at `walkDepth`, as in the
					//     Pel/NM loop.
					//   - the surface hand-off carries this loop's live
					//     per-type bounce counters, `rayType` and
					//     `glossyFilterWidth`, and passes
					//     smsHadNonSpecularShading=false (DL-340): the previous
					//     vertex is a medium scatter, never an SMS anchor.
					//   - the escape mirrors the enclosing loop's own `!bHit`
					//     env branch, INCLUDING its `pRadianceMap` fallback:
					//     an escaping continuation is precisely what that
					//     branch would have shaded had the walk been able to
					//     `continue` in-loop the way the RGB/NM twin does.
					//
					// INDIRECT-ONLY.  Entered after >= 1 BSDF scatter, every
					// vertex of this walk is normally genuine indirect
					// illumination.  The one exception is a walk at
					// `depth == 0` with no prior volume vertex (an HWSS body
					// entered from a camera-segment hand-off): its first
					// scatter is camera-visible, so its NEE and the
					// phase-sampled env partner of that NEE go to
					// `pDirectResult` (the Pel/NM `directCameraSegment` twin).
					// ====================================================
					const bool bSoloSuppressEnv = PTSoloSuppressEnvironment( caster );

					std::optional<HWSSLaneSeeds> volLaneSeeds;
					if( !( depth == startDepth && preseededOriginLanes_ ) ) {
						volLaneSeeds.emplace( iorStack, swl, currentRay.origin,
							Point3Ops::mkPoint3( currentRay.origin, currentRay.Dir() * ( t_m * 0.5 ) ),
							scene, depth == startDepth );
					}

					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						if( swl.terminated[w] ) continue;

						const Scalar lambda = swl.lambda[w];
						IORStack laneStack = ( depth == startDepth && preseededOriginLanes_ )
							? IORStack( preseededOriginLanes_[w] ) : std::move( volLaneSeeds->s[w] );
						GradedIndexMedium::AdoptTrackedTop( laneStack, iorStack );

						Scalar throughput = throughputComp[w];
						Ray walkRay = currentRay;
						MediumSampleOutcome walkMso = mso;
						Scalar walkT = t_m;
						Scalar walkPdf = 0;
						unsigned int walkVolumeBounces = volumeBounces;
						const unsigned int walkDepth = depth;
						const bool bIndirectOnlyWalk = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );

						for( ;; )
						{
							// VOLUME-DEPTH RULE (the Pel/NM loop's
							// `mediumAvailability`): a scatter at `walkDepth`
							// is a vertex only while `walkDepth + 1 <
							// maxDepth`; otherwise the collision is terminal.
							if( !( walkDepth + 1 < maxDepth ) ) break;

							// DL-247: a stream of its own per lane and
							// scatter event -- see PTVolumeWalkStream.
							sampler.StartStream( PTVolumeWalkStream( w, walkVolumeBounces ) );

							//
							// --- scatter event ------------------------
							//
							const Point3 scatterPt = walkRay.PointAtLength( walkT );
							const Vector3 wo = walkRay.Dir();

							const MediumCoefficientsNM coeff = pCurrentMedium->GetCoefficientsNM( scatterPt, lambda );

							Scalar medWeight = 0;
							if( walkMso.useExplicitThroughput )
							{
								if( walkMso.combinedPdf > 0 ) {
									const Scalar Tr = pCurrentMedium->EvalTransmittanceNM( walkRay, walkT, lambda );
									medWeight = Tr * coeff.sigma_s / walkMso.combinedPdf;
								} else if( RISE::IsFiniteDouble( walkMso.logCombinedPdf ) && coeff.sigma_t > 0 ) {
									const Scalar logPdfDt = pCurrentMedium->EvalLogDistancePdfNM(
										walkRay, walkT, true, maxDist, lambda );
									if( RISE::IsFiniteDouble( logPdfDt ) ) {
										const Scalar logTr = logPdfDt - std::log( coeff.sigma_t );
										const Scalar diff = std::clamp(
											logTr - walkMso.logCombinedPdf, Scalar(-700.0), Scalar(700.0) );
										medWeight = std::exp( diff ) * coeff.sigma_s;
									}
								}
							}
							else if( coeff.sigma_t > 0 )
							{
								medWeight = coeff.sigma_s / coeff.sigma_t;
							}

							if( medWeight <= 0 ) break;

							throughput *= medWeight;

							// Fire branch: the exact wavelength-bound phase
							// closure retained for THIS collision (an ordinary
							// medium hands back its own phase function); NEE and
							// the continuation both use it.
							MediumTransport::CollisionPhaseClosure phaseClosure(
								*pCurrentMedium, scatterPt, lambda, true );
							const IPhaseFunction* pPhase = phaseClosure.Get();

							// NEE at scatter point
							if( pLS && pPhase )
							{
								// DL-09: `&laneStack` -- per-wavelength IOR stack matching the Pel/NM twin.
								Scalar Ld = MediumTransport::EvaluateInScatteringNM(
									scatterPt, wo, pCurrentMedium, pPhase, lambda, caster, pLS,
									sampler, rast, pMediumObject, 1, &laneStack,
									/*pMediumStack*/ &laneStack );
								if( Ld > 0 )
								{
									Scalar directContrib = throughput * Ld;
									directContrib = ClampContribution( directContrib,
										stabilityConfig.directClamp );
									if( bIndirectOnlyWalk && walkDepth == 0 && walkVolumeBounces == 0 ) {
										if( pDirectResult ) pDirectResult[w] += directContrib;
									} else {
										hwssResult[w] += directContrib;
									}
								}
							}

							// Phase function continuation
							if( !pPhase ) break;

							const Vector3 wi = pPhase->Sample( wo, sampler );
							const Scalar phasePdf = pPhase->Pdf( wo, wi );
							if( phasePdf <= NEARZERO ) break;

							const Scalar phaseVal = pPhase->Evaluate( wo, wi );
							throughput = throughput * phaseVal / phasePdf;

							// Russian roulette on the volume scatter -- same
							// call and ordering as the RGB/NM main loop's
							// volume RR, with its `depth + volumeBounces`
							// schedule and its `importance` reference.
							{
								const PathTransportUtilities::RussianRouletteResult rr =
									PathTransportUtilities::EvaluateRussianRoulette(
										walkDepth + walkVolumeBounces,
										rrMinDepth, rrThreshold,
										PTSurvivalMagnitude( throughput ),
										importance,
										sampler.Get1D() );
								if( rr.terminate ) break;
								if( rr.survivalProb < 1.0 ) {
									throughput /= rr.survivalProb;
								}
							}

							walkRay = Ray( scatterPt, wi );
							walkPdf = phasePdf;
							walkVolumeBounces++;
							// VOLUME-DEPTH RULE (see the Pel/NM main loop's
							// `mediumAvailability`): a scatter consumes no path
							// depth, so `walkDepth` stays at the enclosing
							// loop's `depth` (< maxDepth) and there is no
							// path-depth cap inside the walk -- only
							// `max_volume_bounce` and roulette end it, exactly
							// as the Pel/NM loop's `continue` with
							// `depthIncrement = 0`.

							//
							// --- follow the continuation ---------------
							//
							RayIntersection ri2( walkRay, rast );
							ri2.geometric.glossyFilterWidth = glossyFilterWidth;
							ri2.geometric.pCamera = scene.GetCamera();
							scene.GetObjects()->IntersectRaySampled( ri2, sampler );

							//
							// --- sample this wavelength's medium along it
							//
							// DL-247: the IntegrateRayHWSS walk's defect,
							// on the surface-bounce -> medium path; read
							// that site's comment.  The segment to the next
							// surface is IN the medium, so it is sampled
							// (scatter -> continue the walk; no-scatter ->
							// survival weight 1 / noScatterPdfScale, the
							// analog no-event weight at this lane's OWN
							// `lambda`) whether or not it ends on geometry.
							// At the bounce cap it carries its deterministic
							// Beer-Lambert transmittance.  Handing it
							// straight to IntegrateFromHitNM let it cross as
							// if through vacuum: +6 % inside vs outside the
							// absorbing box of
							// tests/MediumInsideOutsideInvariantTest.cpp
							// once the camera-side walk was fixed (a camera
							// inside the box reaches this walk through the
							// floor bounce; one outside never does, because
							// the dielectric shell has no BSDF and HWSS
							// falls back to per-wavelength NM there).
							//
							const Scalar segDist = ri2.geometric.bHit
								? ( IsExactNullBoundaryMaterial( ri2.pMaterial )
									? ri2.geometric.surfaceRange : ri2.geometric.range )
								: RISE_INFINITY;
							// Fire branch: this lane's additive medium source
							// along the continuation segment (full-segment
							// estimator; independent of the collision sampling
							// below and of the bounce cap).
							hwssResult[w] += throughput * PTFullSegmentAdditiveEmissionNM(
								*pCurrentMedium, walkRay, segDist, lambda, rc.random );
							Scalar segWeight;
							if( walkVolumeBounces < stabilityConfig.maxVolumeBounce )
							{
								const MediumSampleOutcome mso2 = SampleDistanceWithEquiangularMIS_NM(
									pCurrentMedium, walkRay, segDist, ri2.geometric.bHit,
									lambda, pLS, /*sharedPivots*/ 0, mediumSampler );

								if( mso2.zeroContrib ) break;

								if( mso2.scattered ) {
									walkMso = mso2;
									walkT = mso2.t;
									continue;			// next scatter event
								}

								segWeight = PathTransportUtilities::NMNoEventSurvivalWeight(
									mso2.noScatterPdfScale );
							}
							else
							{
								segWeight = pCurrentMedium->EvalTransmittanceNM(
									walkRay, segDist, lambda );
							}

							if( ri2.geometric.bHit )
							{
								Scalar laneDirect = 0;
								hwssResult[w] += throughput * segWeight * IntegrateFromHitNM(
									rc, rast, ri2, lambda, scene, caster,
									sampler, pRadianceMap, walkDepth, laneStack,
									walkPdf, 0, true, importance, rayType,
									diffuseBounces, glossyBounces, transmissionBounces,
									translucentBounces, walkVolumeBounces, glossyFilterWidth,
									false, false,
									// HWSS geometry is hero-driven.  Let only the hero
									// continuation populate the shared, wavelength-independent
									// Accurate guide so companion paths cannot race to define it.
									w == 0 ? pAOV : 0 , -1, 1, false, nullptr, smsLegacyHandOff,
									// DL-633: this ray leaves a VOLUME scatter, whose NEE
									// excluded no object (the Pel/NM loop resets its own
									// `pNEESelfObject` to 0 at a volume vertex likewise).
									nullptr, pDirectResult ? &laneDirect : nullptr,
									// B1: the hit vertex takes PTVolumeWalkStream( 0,
									// walkVolumeBounces ) (`enteredFromVolumeScatter`):
									// `16 + walkDepth` is this loop's own stream at the
									// walk's depth and must not be re-opened.
									/*enteredFromVolumeScatter=*/true,
									( walkDepth == 0 && walkVolumeBounces == 1 ) );
								if( pDirectResult ) {
									pDirectResult[w] += throughput * segWeight * laneDirect;
								}
								break;
							}

							// --- the continuation escaped the scene -----
							const Scalar escapeWeight = segWeight;
							const bool bDirectVolEnv = ( walkDepth == 0 && walkVolumeBounces == 1 );

							// MIS PARTNER RULE -- see the RGB/NM camera walk's
							// escape site for the full derivation (phase-sampled
							// env hit is env-NEE's MIS partner;
							// MediumScatterMaterial::Pdf is the density the NEE
							// side weighs against; the phase pdf is symmetric in
							// its two arguments; no delta phase function exists;
							// optimal-MIS training deliberately not accumulated).
							// envPdf/walkPdf MUST be recomputed per-wavelength:
							// pPhase->Sample above runs inside the per-wavelength
							// loop, so each wavelength holds its OWN sampled
							// direction, and EnvironmentSampler::Pdf of that
							// direction generically differs across the bundle.
							// They coincide only in the isotropic-phase /
							// uniform-env special case -- do NOT hoist.
							// `walkPdf` is the pdf of the LAST phase sample, i.e.
							// of the very vertex whose NEE this partners.

							if( !bSoloSuppressEnv )
							{
								if( scene.GetGlobalRadianceMap() )
								{
									Scalar envRadiance =
										scene.GetGlobalRadianceMap()->GetRadianceNM(
											walkRay, rast, lambda );

									if( pLS && walkPdf > 0 )
									{
										const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
										if( pES )
										{
											const Scalar envPdf = pES->Pdf( walkRay.Dir() );
											if( envPdf > 0 )
											{
												Scalar w_phase;
												if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
												{
													const Scalar alpha = rc.pOptimalMIS->GetAlpha( rast.x, rast.y );
													w_phase = MISWeights::OptimalMIS2Weight( walkPdf, envPdf, alpha );
												}
												else
												{
													w_phase = PowerHeuristic( walkPdf, envPdf );
												}
												envRadiance *= w_phase;
											}
										}
									}

									const Scalar envContrib = throughput * escapeWeight * envRadiance;
									if( bIndirectOnlyWalk && bDirectVolEnv ) {
										if( pDirectResult ) pDirectResult[w] += envContrib;
									} else {
										hwssResult[w] += envContrib;
									}
								}
								else if( pRadianceMap )
								{
									const Scalar envContrib = throughput * escapeWeight *
										pRadianceMap->GetRadianceNM( walkRay, rast, lambda );
									if( bIndirectOnlyWalk && bDirectVolEnv ) {
										if( pDirectResult ) pDirectResult[w] += envContrib;
									} else {
										hwssResult[w] += envContrib;
									}
								}
							}
							break;
						}
					}
					break;  // every wavelength's walk ran to completion
				}
				else if( !scattered && bHit )
				{
					// HWSS no-scatter survival reweight (G1-c): the free-flight distance
					// was sampled once at the HERO wavelength, so the no-scatter (survival)
					// event carries the hero survival pdf.  Each bundle wavelength's Tr_w
					// is reweighted by Tr_w / (noScatterPdfScale * pSurvivalHero) -- NOT
					// multiplied by Tr_w, which double-counts Beer-Lambert (the survival
					// probability already encodes the attenuation).  = 1 for a gray bundle;
					// mirrors the non-HWSS PTSurvivalWeight scalar sites (~3376).
					const Scalar pSurvivalHero = mso.noScatterPdfScale *
						pCurrentMedium->EvalDistancePdfNM(
							currentRay, maxDist, /*scattered=*/false, maxDist, heroNM );
					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						if( swl.terminated[w] ) {
							continue;
						}
						const Scalar Tr = pCurrentMedium->EvalTransmittanceNM(
							currentRay, maxDist, swl.lambda[w] );
						throughputComp[w] *= ( pSurvivalHero > 0.0 ) ? ( Tr / pSurvivalHero ) : Tr;
					}
				}
				else if( !scattered && !bHit )
				{
					// HWSS-2 bounce-loop escape: no-scatter survival reweight (G1-c),
					// same as HWSS-1 but the segment is the full escape distance maxDist
					// (PBRT-v4 beta *= T_maj, now survival-corrected per wavelength).
					const Scalar pSurvivalHero = mso.noScatterPdfScale *
						pCurrentMedium->EvalDistancePdfNM(
							currentRay, maxDist, /*scattered=*/false, maxDist, heroNM );
					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						if( swl.terminated[w] ) {
							continue;
						}
						const Scalar Tr = pCurrentMedium->EvalTransmittanceNM(
							currentRay, maxDist, swl.lambda[w] );
						throughputComp[w] *= ( pSurvivalHero > 0.0 ) ? ( Tr / pSurvivalHero ) : Tr;
					}
				}
			}

			if( bHit && IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
				ContinueAcrossNullBoundary(
					ri, currentRay, iorStack, rejectZeroDistanceBoundary );
				depthIncrement = 0;
				continueSameTransportSegment = true;
				preserveSegmentOrigin = true;
				continue;
			}

			if( !bHit )
			{
				// GUI render modes P2b `indirect` (review-p2c P2-b fix, HWSS
				// twin of the Pel/NM loop's `suppressIndirectEnv` -- see that
				// site's doc for the full MIS-partner rationale).  Was
				// previously UNGATED here (a distinct bug from the Pel/NM
				// loop's depth<=1 over-suppression): every HWSS BSDF-sampled
				// env hit at any depth survived under `indirect`, including
				// depth==1 hits whose env-NEE partner (at depth==0) was
				// suppressed just above -- a double count in the opposite
				// direction.
				const bool suppressIndirectEnv = EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
					( lastScatterWasCameraDirect || ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
				// review-p2d P1-1: light solo switches env-NEE off; the
				// BSDF-side partner must go with it (see
				// PTSoloSuppressEnvironment for why fractional leakage
				// is worse than either extreme).
				const bool soloSuppressEnv = PTSoloSuppressEnvironment( caster );
				// Environment contribution per wavelength
				if( scene.GetGlobalRadianceMap() )
				{
					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						if( swl.terminated[w] ) continue;
						Scalar envRadiance = scene.GetGlobalRadianceMap()->GetRadianceNM(
							currentRay, rast, swl.lambda[w] );

						// DL-74: gate on EITHER density being positive and
						// weight from the MIS PARTNER -- the RGB/NM twin's
						// rule, and `RayCasterEnvEscapeMISWeight`'s.
						// DL-170: the partner is THIS LANE's own aggregate
						// density (`misBsdfPdfComp[w]`), not the hero's --
						// see the array's declaration above.
						if( pLS && ( bsdfPdf > 0 || misBsdfPdfComp[w] > 0 ) )
						{
							const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
							if( pES )
							{
								const Scalar envPdf = pES->Pdf( currentRay.Dir() );
								if( envPdf > 0 )
								{
									Scalar w_bsdf = 1.0;
									if( misBsdfPdfComp[w] > 0 )
									{
										if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
										{
											const Scalar alpha = rc.pOptimalMIS->GetAlpha( rast.x, rast.y );
											w_bsdf = MISWeights::OptimalMIS2Weight( misBsdfPdfComp[w], envPdf, alpha );
										}
										else
										{
											w_bsdf = PowerHeuristic( misBsdfPdfComp[w], envPdf );
										}
									}
									envRadiance *= w_bsdf;
								}
							}
						}

						// Continuation-ray env hit -- see suppressIndirectEnv's
						// doc above for the exact MIS-partner rule.
						if( !soloSuppressEnv ) {
							const Scalar envContrib = throughputComp[w] * envRadiance;
							if( !suppressIndirectEnv ) {
								hwssResult[w] += envContrib;
							} else if( pDirectResult ) {
								pDirectResult[w] += envContrib;
							}
						}
					}
				}
				else if( pRadianceMap )
				{
					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						if( swl.terminated[w] ) continue;
						if( !soloSuppressEnv ) {
							const Scalar envContrib = throughputComp[w] *
								pRadianceMap->GetRadianceNM( currentRay, rast, swl.lambda[w] );
							if( !suppressIndirectEnv ) {
								hwssResult[w] += envContrib;
							} else if( pDirectResult ) {
								pDirectResult[w] += envContrib;
							}
						}
					}
				}
				break;
			}
		}
		needsIntersection = true;

		if( IsExactNullBoundaryMaterial( ri.pMaterial ) ) {
			ContinueAcrossNullBoundary(
				ri, currentRay, iorStack, rejectZeroDistanceBoundary );
			depthIncrement = 0;
			continueSameTransportSegment = true;
			preserveSegmentOrigin = true;
			continue;
		}

		// ============================================================
		// Surface hit processing (HWSS)
		// ============================================================

		// DL-09 (HWSS twin of the Pel/NM site): interior-segment factor.
		// The graded field is a single scalar (IsWorldPositionField), so
		// the factor is wavelength-independent and applies to every lane.
		{
			Scalar gradedScale;
			if( GradedIndexMedium::Advance( iorStack, ri.geometric.ptIntersection,
					GradedIndexMedium::eRadiance, gradedScale ) &&
				gradedScale != Scalar( 1 ) )
			{
				for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
					throughputComp[w] *= gradedScale;
				}
				importance *= gradedScale;
			}
		}
		const IObject* pMediumObject = 0;
		const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
			iorStack, &scene, pMediumObject );

		// G6 (HWSS): stamp the ambient (incident-medium) IOR from the stack
		// (per-wavelength n(λ) in the spectral path) so the GGX conductor Fresnel
		// in SPF::ScatterNM and BRDF::valueNM sees the surrounding medium rather
		// than hardcoded air.  Read BEFORE SetCurrentObject; guard to air (1.0).
		{
			const Scalar ambIOR = iorStack.top();
			ri.geometric.ambientIOR = ( ambIOR > 0.0 ) ? ambIOR : 1.0;
		}

		if( ri.pModifier ) {
			ri.pModifier->Modify( ri.geometric );
		}

		iorStack.SetCurrentObject( ri.pObject );

		if( ri.pMaterial && ri.pMaterial->IsUnresolvedMix() ) {
			GlobalLog()->PrintSourceError( "PathTracingIntegrator:: unresolved MixMaterial reached HWSS shading loop", __FILE__, __LINE__ );
		}

		// GUI render modes P2b `clay_lights` (HWSS twin of the Pel/NM
		// acquisition above): substituting clay here also makes the
		// no-BSDF NM-delegation branch immediately below unreachable
		// under clay_lights, matching the Pel/NM loop's behaviour.
		const IBSDF* pBRDFCur = EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClayBRDF :
			( ri.pMaterial ? ri.pMaterial->GetBSDF() : 0 );

		// Rough dielectric continuation currently has one medium stack/eta
		// scale. Terminate companions BEFORE NEE or scattering can read that
		// hero state as a companion's enclosing medium, including origins
		// already inside a dispersive solid. Pel and NM need no such fallback.
		if(!EffectivePathTracingClayOverride(rc,mClayOverride) &&
			RoughDielectricRequiresHeroOnlyHWSS(ri.pMaterial)) {
			swl.TerminateSecondary();
		}

		// If we hit a material without BSDF mid-path (e.g. entered a
		// dielectric), fall back to per-wavelength NM for remaining path.
		// SMS double-count guard: forward whether an SMS anchor (a non-delta
		// BSDF vertex, where SMS ran) precedes the current chain -- the HWSS
		// loop's `bSMSAnchor` -- so the delegated NM body suppresses the
		// BSDF-sampled emission at the light that the HWSS-side SMS pass
		// already counted.  Without it the SPF emission fix (asymmetry #1:
		// considerEmission stays true through glass) would double-count
		// diffuse->glass->light in HWSS mode.  (DL-295 review round 1: this
		// used to pass a constant `true` on the claim that a BSDF vertex
		// always precedes this hand-off; the first hit is a BSDF vertex, but
		// the chain reaching here need not be ANCHORED by one -- camera ->
		// polished coat -> glass has no anchor.)
		// DL-467: an emission-only segment needs only PART 1 below, which
		// is per-wavelength already; the per-lane hand-offs exist for the
		// transport AFTER this hit, which an emission-only segment does
		// not have.
		if( !pBRDFCur && !capEmissionOnly )
		{
			std::optional<HWSSLaneSeeds> spfLaneSeeds;
			if( !( depth == startDepth && preseededOriginLanes_ ) ) {
				spfLaneSeeds.emplace( iorStack, swl, ri.geometric.ray.origin,
					Point3Ops::mkPoint3( ri.geometric.ray.origin, ri.geometric.ray.Dir() * ( ri.geometric.range * 0.5 ) ),
					scene, depth == startDepth );
			}
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
			{
				if( swl.terminated[w] )
				{
					continue;
				}
				IORStack laneStack = ( depth == startDepth && preseededOriginLanes_ )
					? IORStack( preseededOriginLanes_[w] ) : std::move( spfLaneSeeds->s[w] );
				GradedIndexMedium::AdoptTrackedTop( laneStack, iorStack );
				// DL-170: forward THIS LANE's own partner
				// (`misBsdfPdfComp[w]`), not the hero's -- the delegated
				// `IntegrateFromHitNM` call is dedicated to wavelength
				// `swl.lambda[w]` and its own emitter-hit/env-escape sites
				// read this as their MIS partner at that same wavelength.
				//
				// Phase 4 (DL-378's delegated path): an extended bundle hands
				// lane w ITS OWN anchor bit and record, and reopens the
				// emission gate PART 3's SMS guard closed while saying so
				// (`bPassedThroughSpecular`), so the delegated PART 1 asks the
				// predicate in this lane's domain instead of dropping the hit
				// -- the Pel/NM loop's `smsGuardedEmission` rule.  A legacy
				// bundle also reopens the gate when it has an exact Snell record,
				// and any bundle reopens it for an emitter outside the light
				// table, which SMS never supplies (DL-633): with no record the
				// delegated body would otherwise never see that the guard closed it.
				const bool laneAnchor = bSMSExtendedLoopHW ? smsLaneAnchor[w] : bSMSAnchor;
				Scalar laneDirect = 0;
				hwssResult[w] += throughputComp[w] * IntegrateFromHitNM(
					rc, rast, ri, swl.lambda[w], scene, caster, sampler,
					pRadianceMap, depth, laneStack, bsdfPdf, 0,
					( bSMSExtendedLoopHW || smsChainHWSS || ( smsGuardedEmissionHW && PTEmitterOutsideLightTable( pLS, ri ) ) ) ?
						( considerEmission || smsGuardedEmissionHW ) : considerEmission,
					importance, rayType,
					diffuseBounces, glossyBounces, transmissionBounces,
					translucentBounces, volumeBounces, glossyFilterWidth,
					// DL-295: hand the delegated body this chain's SMS
					// state -- whether an SMS anchor preceded it
					// (`bSMSAnchor`, which used to be a constant `true` on
					// the claim that a BSDF vertex always precedes this
					// hand-off; a camera -> polished-coat -> glass chain has
					// none) and whether it already crossed a delta vertex SMS
					// cannot represent (`bSMSChainUncovered`, forwarded as its
					// own parameter so the delegated body's PART 1 latch AND
					// PART 3 both see it through the next SMS caster).
					( bSMSExtendedLoopHW || smsChainHWSS ) && bPassedThroughSpecular, laneAnchor, pAOV, misBsdfPdfComp[w],
					1, bSMSChainUncovered,
					( smsChainHWSS && ( !bSMSExtendedLoopHW || laneAnchor ) ) ? &*smsChainHWSS : nullptr,
					smsLegacyHandOff, pNEESelfObject,
					pDirectResult ? &laneDirect : nullptr, false, lastScatterWasCameraDirect );
				if( pDirectResult ) {
					pDirectResult[w] += throughputComp[w] * laneDirect;
				}
			}
			break;
		}

		// Check for SSS mid-path — fall back to per-wavelength
		if( !capEmissionOnly )
		{
			ISubSurfaceDiffusionProfile* pProfile =
				ri.pMaterial ? ri.pMaterial->GetDiffusionProfile() : 0;
			const RandomWalkSSSParams* pRWParams =
				ri.pMaterial ? ri.pMaterial->GetRandomWalkSSSParams() : 0;
			RandomWalkSSSParams rwParamsNM;
			bool hasRWNM = ri.pMaterial &&
				ri.pMaterial->GetRandomWalkSSSParamsNM( heroNM, rwParamsNM );

			// P2-d fix (review-p2b): same clay-independence reasoning as
			// the entry-point Fallback 2 routing above -- don't route away
			// from HWSS for a surface that no longer has SSS behavior
			// under clay_lights.
			const bool isHyLIoS = ri.pMaterial && ri.pMaterial->IsHyperspectralSkin();
			if( ( pProfile || pRWParams || hasRWNM || isHyLIoS ) && !EffectivePathTracingClayOverride( rc, mClayOverride ) )
			{
				HWSSLaneSeeds laneSeeds( iorStack, swl, ri.geometric.ray.origin,
					Point3Ops::mkPoint3( ri.geometric.ray.origin, ri.geometric.ray.Dir() * ( ri.geometric.range * 0.5 ) ),
					scene, depth == startDepth );
				for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
				{
					if( swl.terminated[w] )
					{
						continue;
					}
					// DL-618: the hero's membership where a seed at the segment
					// start reproduces it (first segment only: a deeper segment
					// starts on a surface vertex); seeded for every lane at once.
					IORStack& laneStack = laneSeeds.s[w];
                    // DL-292: the hero stack was already Advanced to this hit
                    // (its factor is in throughputComp), so the delegated walk's
                    // Advance here must be a no-op, not a midpoint-to-hit factor.
                    GradedIndexMedium::AdoptTrackedTop( laneStack, iorStack );
                    // Phase 4: lane w's own anchor bit, record and emission
                    // gate, exactly as the no-BSDF delegation above.
                    const bool laneAnchor = bSMSExtendedLoopHW ? smsLaneAnchor[w] : bSMSAnchor;
                    Scalar laneDirect = 0;
                    hwssResult[w] += throughputComp[w] * IntegrateFromHitNM(
						rc, rast, ri, swl.lambda[w], scene, caster, sampler,
						pRadianceMap, depth, laneStack, bsdfPdf, 0,
						( bSMSExtendedLoopHW || smsChainHWSS || ( smsGuardedEmissionHW && PTEmitterOutsideLightTable( pLS, ri ) ) ) ?
							( considerEmission || smsGuardedEmissionHW ) : considerEmission,
						importance, rayType,
						diffuseBounces, glossyBounces, transmissionBounces,
						translucentBounces, volumeBounces, glossyFilterWidth,
						// (The gate argument reopens for an emitter outside the light
						// table as at the no-BSDF hand-off above: DL-633.)
						// SMS double-count guard — identical reasoning to the no-BSDF
						// (glass) delegation above: forward whether an SMS anchor
						// preceded this chain, so the delegated body suppresses the
						// BSDF-sampled emission the HWSS-side SMS pass already counted.
						// Previously dropped (defaulted false/false), double-counting HWSS
						// SMS+SSS+glass+emitter paths — the HWSS sibling of Codex Finding 2.
						// DL-295 review P1-1/P2-2: it used to pass a constant `true`
						// ("reached only after >=1 non-specular SMS anchor", false for
						// camera -> weave gap -> SSS) and no uncovered-chain state, so a
						// gap followed by a smooth-SSS reflection read 0 under HWSS.
						//
						// DL-74 P2-1 (round-4 review): forward the incoming
						// MIS PARTNER too.  Its three siblings -- the two
						// HWSS-entry NM fallbacks and the no-BSDF (glass)
						// mid-path delegation above -- all pass a partner;
						// this one defaulted to -1 ("same as `bsdfPdf`").
						// DL-170: what they forward is now THIS LANE's own
						// `misBsdfPdfComp[w]`, not the hero's -- see the
						// no-BSDF delegation above.
						( bSMSExtendedLoopHW || smsChainHWSS ) && bPassedThroughSpecular, laneAnchor, pAOV, misBsdfPdfComp[w],
						1, bSMSChainUncovered,
						( smsChainHWSS && ( !bSMSExtendedLoopHW || laneAnchor ) ) ? &*smsChainHWSS : nullptr,
						smsLegacyHandOff, pNEESelfObject,
						pDirectResult ? &laneDirect : nullptr, false, lastScatterWasCameraDirect );
                    if( pDirectResult ) {
                        pDirectResult[w] += throughputComp[w] * laneDirect;
                    }
				}
				break;
			}
		}

		// Build RAY_STATE
		IRayCaster::RAY_STATE rs;
		rs.depth = depth + 1;
		rs.importance = importance;
		rs.bsdfPdf = bsdfPdf;
		// DL-74: no guiding in the HWSS body -- see the continuation
		// site below -- but an incoming partner that differs from
		// `bsdfPdf` (the guided volume continuation) must be carried
		// forward, not overwritten.
		rs.bsdfMisPdf = bsdfMisPdf;
		rs.considerEmission = considerEmission;
		rs.type = rayType;
		rs.diffuseBounces = diffuseBounces;
		rs.glossyBounces = glossyBounces;
		rs.transmissionBounces = transmissionBounces;
		rs.translucentBounces = translucentBounces;
		rs.glossyFilterWidth = glossyFilterWidth;

		// ============================================================
		// PART 1: Emission (HWSS — all wavelengths)
		// ============================================================
		{
			IEmitter* pEmitter = ri.pMaterial ? ri.pMaterial->GetEmitter() : 0;
			// GUI render modes P2b `light solo` (HWSS twin -- see the
			// Pel/NM loop's PART 1 for the full rationale): suppress a
			// BSDF-sampled hit's emission unless the hit object IS the
			// soloed mesh luminary.
			const bool soloSuppressEmissionHW = pLS && pLS->IsSoloActive() &&
				!( ri.pObject && pLS->IsSoloTargetLuminary( ri.pObject ) );
			// Phase 4 (DL-378's body): an extended bundle classifies an
			// anchored delta chain's emitter hit PER LANE with the shared
			// canonical predicate in that lane's NM domain, as the Pel/NM
			// loop does per component / wavelength.  A lane whose anchor
			// was not an SMS anchor (ineligible there), an uncertain
			// answer, or a missing extended record keeps the hit.  A
			// legacy deterministic bundle applies its per-lane Snell split below.
			bool smsLaneKeep[SampledWavelengths::N];
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				smsLaneKeep[w] = true;
			}
			bool emissionGateHW = considerEmission;
			// SMS draws its emitter through the light table; one the table
			// left out is never estimated by SMS, so every lane keeps the
			// hit (the Pel/NM loop's rule).  Asked only where the PART 3
			// guard closed the gate.
			const bool smsCannotSampleEmitterHW = pEmitter && bSMSEnabled && bPassedThroughSpecular &&
				smsGuardedEmissionHW && PTEmitterOutsideLightTable( pLS, ri );
			if( smsCannotSampleEmitterHW )
			{
				emissionGateHW = considerEmission || smsGuardedEmissionHW;
			}
			else if( bSMSExtendedLoopHW && pEmitter && !soloSuppressEmissionHW )
			{
				const bool smsExtendedRecordHW = smsChainHWSS &&
					smsChainHWSS->anchorValid && smsChainHWSS->extendedAnchor;
				// DL-295's latch is implied by an extended record (see the
				// Pel/NM PART 1).
				const bool smsSuppressEmissionHW = bSMSEnabled && bPassedThroughSpecular &&
					bSMSAnchor && ( smsExtendedRecordHW || !bSMSChainUncovered );
				emissionGateHW = considerEmission || ( smsGuardedEmissionHW && smsSuppressEmissionHW );
				if( emissionGateHW && smsSuppressEmissionHW && smsExtendedRecordHW && ri.pObject )
				{
					for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
					{
						// A zero-throughput lane carries nothing either way.
						if( swl.terminated[w] || !smsLaneAnchor[w] || throughputComp[w] == 0 ) continue;
						smsLaneKeep[w] = !pSolver->ExtendedEmitterHitOwned( *smsChainHWSS, *ri.pObject,
							ri.geometric.ptIntersection, ri.geometric.vGeomNormal,
							scene, caster, SMSQueryDomain::NM( swl.lambda[w] ), ri.geometric.rast );
					}
				}
			}
            else if(pEmitter && !soloSuppressEmissionHW && smsChainHWSS
                && bSMSEnabled && bPassedThroughSpecular && bSMSAnchor && !bSMSChainUncovered) {
                // Legacy ownership is wavelength-specific, as in NM;
                // DL-339 also keeps provably unseeded first reflections.
                // Unknown retains suppress-all.
                emissionGateHW=considerEmission || smsGuardedEmissionHW;
                if(emissionGateHW) {
                    const IGeometry* geometry=ri.pObject?ri.pObject->GetGeometry():nullptr;
                    for(unsigned w=0;w<SampledWavelengths::N;++w) {
                        if(swl.terminated[w] || throughputComp[w]==0) continue;
                        const SMSChainCoverage coverage=geometry && geometry->CanBeAreaLight()
                            ? pSolver->ClassifyEmitterHitCoverage(*smsChainHWSS,
                                ri.geometric.ptIntersection,ri.geometric.vGeomNormal,scene,caster,swl.lambda[w],*ri.pObject)
                            : eSMSChainNotCovered;
                        smsLaneKeep[w]=coverage==eSMSChainNotCovered;
                    }
                }
            }

			Scalar pdfSelectHW = -1;	// the emitter-hit selection probability, asked at most once below
			if( pEmitter && emissionGateHW && !soloSuppressEmissionHW )
			{
				for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
				{
					if( swl.terminated[w] || !smsLaneKeep[w] ) continue;

					Scalar emission = pEmitter->emittedRadianceNM(
						ri.geometric, -ri.geometric.ray.Dir(), ri.geometric.vGeomNormal,
						swl.lambda[w] );

					// An emitter on geometry that cannot be uniformly area-sampled (CanBeAreaLight()
					// false, OR NO geometry at all -- e.g. a csg_object) is NOT in the NEE light
					// set (LuminaryManager skips it), so the light-sampling strategy's pdf for
					// this BSDF hit is ZERO -> the emission must take FULL weight.  Skipping the
					// block leaves it unweighted (and un-zeroed under RIS, so it is not lost).
					// See the RGB PART 1 block above for the crash-fix-round-2 rationale on why
					// the null case is `pEmitGeomHW && ...` (NOT NEE-sampleable) rather than the
					// previous inverted `!pEmitGeomHW || ...`.
					const IGeometry* pEmitGeomHW = ri.pObject ? ri.pObject->GetGeometry() : 0;
					const bool emitterNeeSampleableHW = ( pEmitGeomHW && pEmitGeomHW->CanBeAreaLight() &&
						LightSampler::AreaLightSupportsPoint(*ri.pObject,ri.geometric.ptIntersection,ri.geometric.ray.Dir()) );
					// DL-74: gate on EITHER density; the weight below uses
					// the MIS partner (RGB/NM twin's rule).
					// DL-170: the partner is THIS LANE's own aggregate
					// density (`misBsdfPdfComp[w]`), not the hero's -- see
					// the array's declaration above PART 1/2/3.
					if( ( bsdfPdf > 0 || misBsdfPdfComp[w] > 0 ) && ri.pObject && emitterNeeSampleableHW )
					{
						const Scalar area = ri.pObject->GetArea();
						if( area > 0 )
						{
							const Scalar cosLight = fabs( Vector3Ops::Dot(
								ri.geometric.ray.Dir(), ri.geometric.vGeomNormal ) );
							if( cosLight > 0 )
							{
								const Scalar dist = Vector3Ops::Magnitude(
									Vector3Ops::mkVector3(
										ri.geometric.ptIntersection,
										segmentStartOrigin ) );

								// Zero: light sampling could not select this emitter at
								// the scattering vertex (not in the table, a self hit, or
								// no light sampler), and the hit keeps full weight -- the
								// RGB/NM twin's rule.  The same for every lane: asked once.
								if( pdfSelectHW < 0 ) {
									const bool bSelfHit = pNEESelfObject && ri.pObject == pNEESelfObject;
									pdfSelectHW = ( pLS && !bSelfHit ) ? pLS->CachedPdfSelectLuminary(
										*ri.pObject,
										segmentStartOrigin,
										ri.geometric.ray.Dir() ) : Scalar( 0 );
								}
								const Scalar pdfSelect = pdfSelectHW;

								if( pLS && pLS->IsRISActive() && pdfSelect > 0 )
								{
									emission = 0;
								}
								else
								{
									const Scalar p_nee = pdfSelect * (dist * dist) / (area * cosLight);

									if( misBsdfPdfComp[w] > 0 && p_nee > 0 )
									{
										if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
										{
											const Scalar alpha = rc.pOptimalMIS->GetAlpha(
												rast.x, rast.y );
											emission *= MISWeights::OptimalMIS2Weight(
												misBsdfPdfComp[w], p_nee, alpha );
										}
										else
										{
											emission *= PowerHeuristic( misBsdfPdfComp[w], p_nee );
										}
									}
								}
							}
						}
					}

					if( depth > 0 || volumeBounces > 0 ) {
						emission = ClampContribution( emission, stabilityConfig.directClamp );
					}
					// GUI render modes P2b `indirect` (HWSS twin, review-p2c
					// P2-b fix): gate on MIS-partner existence, not depth
					// alone -- see the RGB/NM twin's fuller comment above.
					// The camera-visible vertex (depth == 0, no volume vertex)
					// is always suppressed; the next vertex only when that
					// scatter was non-delta (NEE actually ran, and was
					// suppressed, there) -- `lastScatterWasCameraDirect` also
					// covers a camera-visible VOLUME scatter.  A delta
					// camera-visible scatter (mirror/glass) has no suppressed
					// NEE partner, so this emission is the sole estimator and
					// must survive.  Suppressed contributions go to
					// `pDirectResult` when the caller splits direct/indirect.
					const bool suppressIndirectEmissionHW = EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) &&
						( ( depth == 0 && volumeBounces == 0 ) ||
						  lastScatterWasCameraDirect ||
						  ( depth == 1 && volumeBounces == 0 && !bPassedThroughSpecular ) );
					const Scalar emitContrib = throughputComp[w] * emission;
					if( !suppressIndirectEmissionHW ) {
						hwssResult[w] += emitContrib;
					} else if( pDirectResult ) {
						pDirectResult[w] += emitContrib;
					}
				}
			}
		}

		// Phase 4: lane w is an SMS anchor here when the extended anchor
		// predicate holds at swl.lambda[w] (the Pel/NM loop's
		// `smsCurrentAnchor`, per lane); a legacy bundle evaluates SMS at
		// every vertex with a solver, as today.
		if( bSMSExtendedLoopHW ) {
			bool evaluateLane[SampledWavelengths::N];
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				evaluateLane[w] = !swl.terminated[w];
			}
			pSolver->ExtendedAnchorEligibleNM( scene, caster, ri.geometric.ptIntersection,
				iorStack, swl.lambda, evaluateLane, SampledWavelengths::N, smsLaneAnchorNow );
		} else {
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				smsLaneAnchorNow[w] = pSolver != 0;
			}
		}

		// DL-467: an emission-only segment contributes PART 1 only.
		if( capEmissionOnly ) {
			break;
		}

		// ============================================================
		// PART 2: NEE (HWSS — per wavelength)
		// ============================================================
		if( pLS )
		{
			IndependentSampler fallbackSampler( rc.random );
			ISampler& neeSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;

			for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
			{
				if( swl.terminated[w] ) continue;

				// P1-c fix (HWSS twin of the Pel/NM loop's fix above):
				// pBRDFCur is already pClayBRDF under clay_lights (see its
				// acquisition above) -- pass the matching clay material so
				// the MIS BSDF-sampling pdf agrees with it instead of the
				// authored ri.pMaterial.
				Scalar directNM = pLS->EvaluateDirectLightingNM(
					ri.geometric, *pBRDFCur,
					EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClayMaterial : ri.pMaterial, swl.lambda[w],
					caster, neeSampler, ri.pObject, pCurrentMedium, false, pMediumObject,
					// DL-74 P2: no guiding hook in the HWSS body (it has no
					// guiding block at all), but the MIS-partner aggregate
					// pdf still has to be evaluated under the LIVE stack --
					// this loop's own escape/emitter weights partner against
					// a density the SPF produced under `iorStack`.
					/*pGuidedBlend*/ 0, &iorStack,
					// DL-196: fold in the cast-level RR compensation ONLY at
					// the FIRST vertex of this call -- the HWSS twin of the
					// RGB/NM main loop's identical PART-2 NEE site (DL-185).
					// 1.0 (no-op) for every deeper iteration of this loop.
					depth == startDepth ? castRRCompensation_ : Scalar( 1.0 ),
					/*bBsdfSamplingPartnerExists*/ true,
					/*pGradedIndexStack (DL-09: this walk Advances)*/ &iorStack,
					// DL-344: SMS runs below for exactly the lanes that are
					// anchors here (every lane with a solver, in legacy).
					/*bSMSCoversDeltaLights*/ smsLaneAnchorNow[w],
					// Fire: the full outer-to-inner medium state for the
					// shadow leg (nested media / exact null boundaries).
					/*pMediumStack*/ &iorStack );
				directNM = ClampContribution( directNM, stabilityConfig.directClamp );
				// GUI render modes P2b `indirect` (HWSS twin): suppress
				// NEE's direct-lighting contribution at the camera-visible
				// vertex only -- see SetIndirectOnly's doc.  Still
				// EVALUATED so the sampler stream stays in lockstep.
				if( !( EffectivePathTracingIndirectOnly( rc, mIndirectOnly ) && depth == 0 && volumeBounces == 0 ) ) {
					hwssResult[w] += throughputComp[w] * directNM;
				} else if( pDirectResult ) {
					pDirectResult[w] += throughputComp[w] * directNM;
				}
			}
		}

		// SMS (HWSS — per wavelength, since IOR varies).  GUI render modes
		// P2b `indirect`: deliberately NOT gated -- see the Pel/NM loop's
		// matching SMS comment above.
		if( pSolver )
		{
			const Vector3 woOutgoing = Vector3(
				-ri.geometric.ray.Dir().x,
				-ri.geometric.ray.Dir().y,
				-ri.geometric.ray.Dir().z );

			IndependentSampler fallbackSampler( rc.random );
			ISampler& smsSampler = rc.pSampler ? *rc.pSampler : fallbackSampler;

			// DL-372: what every lane's SMS evaluation below is given --
			// recorded when at least one lane is an anchor here (always, in
			// a legacy bundle).
			bool anyLaneAnchor = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				anyLaneAnchor = anyLaneAnchor || ( !swl.terminated[w] && smsLaneAnchorNow[w] );
			}
			if( smsChainHWSS && ( !bSMSExtendedLoopHW || anyLaneAnchor ) ) {
				smsPendingValidHWSS = true;
				smsPendingPosHWSS = ri.geometric.ptIntersection;
				smsPendingGNHWSS = ri.geometric.vGeomNormal;
				smsPendingSNHWSS = ri.geometric.vNormal;
				smsPendingStackHWSS = iorStack;
			}

			for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
			{
				if( swl.terminated[w] || !smsLaneAnchorNow[w] ) continue;

				// Pass both geometric and shading — see other SMS sites.
				// Each lane's SMS draws (light sample, solver seeds) come
				// from a stream of its own (PathTransportUtilities::
				// PTSMSLaneStream): four lanes of NEE + SMS overran this
				// vertex's stream into the next vertex's
				// (SobolDimensionBudgetTest Test I) -- extended lanes
				// since the Phase 4 review, legacy lanes since DL-453.
				std::optional<SobolSampler> smsLaneStream;
				SobolSampler* smsParentSobol = dynamic_cast<SobolSampler*>( &smsSampler );
				if( smsParentSobol ) {
					// Depths past the cap reuse depth - 1024's streams
					// (documented ceiling); say so once.  No behaviour change.
					if( depth >= PathTransportUtilities::kPTSMSLaneDepthCap ) {
						static std::atomic<bool> warned{ false };
						if( !warned.exchange( true, std::memory_order_relaxed ) ) {
							GlobalLog()->PrintEasyWarning( "PathTracingIntegrator:: HWSS SMS at path depth >= 1024: its per-lane Sobol' streams (PTSMSLaneStream) repeat those of depth - 1024." );
						}
					}
					smsLaneStream.emplace( smsParentSobol->ForkStream(
						PathTransportUtilities::PTSMSLaneStream( depth, w ) ) );
				}
				ISampler& smsLaneSampler = smsLaneStream ? static_cast<ISampler&>( *smsLaneStream ) : smsSampler;
				ManifoldSolver::SMSContributionNM sms = pSolver->EvaluateAtShadingPointNM(
					ri.geometric.ptIntersection,
					ri.geometric.vGeomNormal,
					ri.geometric.vNormal,
					ri.geometric.onb,
					ri.pMaterial,
					woOutgoing,
					scene,
					caster,
					smsLaneSampler,
					// Phase 4: lane w's own NM domain (estimator A for a
					// delta light, B for an area emitter) in an extended
					// bundle; the legacy solver otherwise.
					swl.lambda[w], &iorStack, &ri.geometric, smsLegacyHandOff );
				// DL-453: legacy SMS under scene alpha coverage draws alpha
				// samples from the fork; resume the vertex sampler's alpha
				// region past them.  (Extended SMS is ineligible with alpha.)
				if( smsLaneStream && smsParentSobol ) {
					smsParentSobol->JoinAlpha( *smsLaneStream );
				}

				if( sms.valid )
				{
					Scalar smsContribNM = sms.contribution * sms.misWeight;
					if( sms.referenceA ) {
						// Reference estimators are unclamped, and a nonzero
						// one marks the radiance (the Pel/NM twin).
						const Scalar added = throughputComp[w] * smsContribNM;
						if( added != 0 ) {
							rc.smsReferenceRadiance = true;
						}
						hwssResult[w] += added;
					} else {
						smsContribNM = ClampContribution( smsContribNM, stabilityConfig.directClamp );
						hwssResult[w] += throughputComp[w] * smsContribNM;
					}
				}
			}
		}

		// ============================================================
		// PART 3: BSDF sampling (HWSS — hero drives, companions eval)
		// ============================================================

		// GUI render modes P2b `clay_lights` (HWSS twin of the Pel/NM PART 3
		// substitution): keeps NEE (pBRDFCur) and the continuation (pSPF)
		// consistent under clay_lights, same reasoning as the Pel/NM loop.
		const ISPF* pSPF = EffectivePathTracingClayOverride( rc, mClayOverride ) ? pClaySPF :
			( ri.pMaterial ? ri.pMaterial->GetSPF() : 0 );
		if( !pSPF ) {
			if( pAOV && !pAOV->valid && rc.aovPrefilterMode == OidnPrefilter::Accurate ) {
				EvaluateMaterialAOVGuides( ri, ri.geometric,
					EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
					pAOV->albedo, pAOV->normal );
				pAOV->valid = true;
			}
			break;
		}

		ScatteredRayContainer scattered;
		{
			RISE_PROFILE_PHASE(BSDFScatter);
			RISE_PROFILE_INC(nBSDFScatterCalls);
			pSPF->ScatterNM( ri.geometric, sampler, heroNM, scattered, iorStack );
		}

		if( scattered.Count() == 0 ) {
			break;
		}

		// HWSS single-sample continuation (no branching).  Select with
		// bNM=true so selection uses hero-wavelength krayNM weights —
		// reports the corresponding selectProb. Companion
		// wavelengths inherit the hero's selection and divide by the
		// same hero-based selectProb.
		const Scalar xi = sampler.Get1D();
		Scalar selectProb;
		const ScatteredRay* pS = scattered.RandomlySelect( xi, true, &selectProb );
		if( !pS ) {
			break;
		}

		// Companions use the exact hero selection experiment, including shortcuts.
		if( selectProb <= 0 ) {
			break;
		}

		// Accurate-mode inline AOV (OIDN aux): record at the first non-delta
		// scatter on the HWSS path — glass / mirror delta vertices are walked
		// through, so a camera looking through the glass records the surface
		// BEHIND it, not the glass front face.  Hero drives; albedo/normal are
		// wavelength-independent.  Mirrors the NM/Pel hook in
		// IntegrateFromHitTemplated.
		if( pAOV && !pAOV->valid && !pS->isDelta &&
		    rc.aovPrefilterMode == OidnPrefilter::Accurate )
		{
			EvaluateMaterialAOVGuides( ri, ri.geometric,
				EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
				pAOV->albedo, pAOV->normal );
			pAOV->valid = true;
		}

		// Dispersive specular termination
		if( pS->isDelta && !swl.SecondaryTerminated() )
		{
			SpecularInfo heroInfo = pSPF->GetSpecularInfoNM(
				ri.geometric, iorStack, heroNM );
			if( heroInfo.valid && heroInfo.canRefract )
			{
				for( unsigned int w = 1; w < SampledWavelengths::N; w++ )
				{
					if( swl.terminated[w] ) continue;
					SpecularInfo compInfo = pSPF->GetSpecularInfoNM(
						ri.geometric, iorStack, swl.lambda[w] );
					if( compInfo.valid && fabs( compInfo.ior - heroInfo.ior ) > 1e-8 )
					{
						swl.TerminateSecondary();
						break;
					}
				}
			}
		}

		// Hero throughput (divided by selectProb for unbiased estimator)
		const Scalar invSelectProb = 1.0 / selectProb;
		Scalar heroScatterNM = pS->krayNM * invSelectProb;
		Scalar effectiveBsdfPdf = pS->isDelta ? 0 : pS->pdf;
		Ray traceRay = pS->ray;
		const IORStack* traceIorStack = pS->ior_stack ? pS->ior_stack : &iorStack;

		// Companion throughputs at hero's direction
		Scalar compScatterNM[SampledWavelengths::N];
		compScatterNM[0] = heroScatterNM;
		for( unsigned int w = 1; w < SampledWavelengths::N; w++ )
		{
			compScatterNM[w] = 0;
			if( swl.terminated[w] ) continue;

			Scalar compWeight = -1;

			// Try SPF-provided companion evaluation first (DL-216: passing hero density)
			if( pSPF )
			{
				compWeight = pSPF->EvaluateKrayNM(
					ri.geometric, pS->ray.Dir(), pS->type,
					swl.lambda[w], iorStack,
					pS->isDelta ? -1.0 : pS->pdf );
			}

			if( compWeight < 0 && pBRDFCur )
			{
				// DL-125: aggregate-density sampling with matching aggregate
				// BSDF response uses this fallback. CompositeSPF declines for
				// its walker-emitted rays and per-branch composites (DL-221,
				// narrowed by DL-24); report its diagnostic identity.
				// TranslucentSPF now handles its normal companion lobes.
				NotePerLobeDensityCompanionFallback( pSPF );

				// DL-157: stateful fallback needs the live stack, just as
				// the SPF branch above does, to price the correct side.
				compWeight = pBRDFCur->valueStatefulNM(
					pS->ray.Dir(), ri.geometric, swl.lambda[w], &iorStack );
				Scalar cosTheta = fabs( Vector3Ops::Dot(
					pS->ray.Dir(), ri.geometric.vNormal ) );
				compWeight *= cosTheta;
				if( pS->pdf > 0 ) {
					compWeight /= pS->pdf;
				}
			}

			// Companions inherit hero's selection probability — divide by
			// the same selectProb for an unbiased per-wavelength estimator.
			compScatterNM[w] = compWeight > 0 ? compWeight * invSelectProb : 0;
		}

		// eta^2 basic-radiance factor (debt 30), hero and companions alike.
		// ONE scalar for the whole bundle is correct here ONLY WHEN the
		// block above actually terminated secondary wavelengths on a
		// dispersive delta refraction: that block calls
		// pSPF->GetSpecularInfoNM(), whose base-class default is
		// `SpecularInfo()` (non-specular/invalid) -- an SPF that doesn't
		// override it (e.g. CompositeSPF) never reports `canRefract`, so
		// swl.TerminateSecondary() is never reached through this path for
		// it, and any wavelength still active here need NOT share the
		// hero's index.  For an SPF that DOES implement GetSpecularInfoNM
		// (DielectricSPF, PerfectRefractorSPF, PolishedSPF), a dispersive
		// delta refraction has already terminated the rest of the bundle
		// by this point, so the per-vertex IOR on `pS->ior_stack` (the
		// HERO's) is the only one still live and one scalar is exact.
		// This is a property of THIS PT site's termination check, not a
		// general guarantee about GetSpecularInfoNM implementers -- see
		// the BDPT/VCM/MLT HWSS eye subpath in BDPTIntegrator.cpp, which
		// has no equivalent termination and instead applies the hero's
		// krayNM to every companion at delta lobes by convention (predating
		// this factor).  Applied before RR so the survival probability
		// sees the throughput the path actually carries.
		//
		// BOUNDED ERROR when this broadcast is wrong (review round 2,
		// 2026-09-12): the unterminated case above is not merely
		// theoretical -- when a coated_material or composite_material
		// wraps a DISPERSIVE dielectric, neither CoatedSPF nor
		// CompositeSPF overrides GetSpecularInfoNM, so this PT
		// termination block never fires for it (the base-class default
		// reports non-specular/invalid), and BDPT's
		// HasDispersiveDeltaVertex (BDPTIntegrator.cpp ~6866) likewise
		// never sees a dispersive delta vertex through that wrapper --
		// the hero's etaScale is broadcast to every companion
		// wavelength regardless of its own IOR. The resulting per-
		// crossing error is exactly (n_hero/n_companion)^2 - 1: for a
		// crown-glass-class dielectric (illustrative Delta-n ~ 0.02
		// across 400-700nm, e.g. n=1.50 vs 1.52) that's about 2.6-2.7%;
		// for a high-dispersion flint-class dielectric (illustrative
		// Delta-n ~ 0.07, e.g. n=1.78 vs 1.85) it climbs to about
		// 7.4-8.0%. These are illustrative index pairs, not a specific
		// glass catalog's measured curve -- the point is the error
		// SCALES with the wrapped dielectric's dispersion, is bounded by
		// ordinary optical Delta-n magnitudes (not unbounded), and
		// compounds once per crossing on a multi-bounce path through
		// such a wrapper.
		{
			const Scalar etaScale = RadianceEtaScale( iorStack, pS->ior_stack );
			if( etaScale != Scalar( 1 ) ) {
				heroScatterNM *= etaScale;
				compScatterNM[0] = heroScatterNM;
				for( unsigned int w = 1; w < SampledWavelengths::N; w++ ) {
					if( swl.terminated[w] ) continue;
					compScatterNM[w] *= etaScale;
				}
			}
		}

		// Russian roulette — use MAX over wavelengths for the survival
		// probability.  Hero-driven RR creates wavelength-dependent
		// fireflies: when the hero wavelength's surface albedo is
		// small (e.g. green hero on a red wall at 0.05), RR
		// terminates ~95 % of paths, and the rare survivors scale
		// ALL wavelengths by 1/survivalProb.  Companion wavelengths
		// with legitimately high throughput (red at 0.9) get
		// amplified ~20× on those survivors, producing persistent
		// fireflies.  Taking the max over active wavelengths of the
		// post-scatter throughput (as the current-throughput metric)
		// and of the pre-scatter throughput (as the prev metric)
		// keeps the RR decision aligned with the PATH's total
		// remaining energy; unbiasedness is preserved because every
		// wavelength is scaled by the same 1/survivalProb and the
		// estimator identity E[survived×scale] = unscaled holds
		// regardless of how survivalProb is chosen.  Mirrors the
		// MaxValue(throughput) pattern used by RGB PT.
		bool skipContinuation = false;
		{
			Scalar maxPrevThroughput = fabs( throughputComp[0] );
			Scalar maxCurrThroughput = fabs( throughputComp[0] * heroScatterNM );
			for( unsigned int w = 1; w < SampledWavelengths::N; w++ ) {
				if( swl.terminated[w] ) continue;
				const Scalar p = fabs( throughputComp[w] );
				if( p > maxPrevThroughput ) maxPrevThroughput = p;
				const Scalar c = fabs( throughputComp[w] * compScatterNM[w] );
				if( c > maxCurrThroughput ) maxCurrThroughput = c;
			}
			if( maxCurrThroughput <= NEARZERO ) {
				skipContinuation = true;
			} else {
				const PathTransportUtilities::RussianRouletteResult rr =
					PathTransportUtilities::EvaluateRussianRoulette(
						depth, rrMinDepth, rrThreshold,
						maxCurrThroughput,
						maxPrevThroughput,
						sampler.Get1D() );
				if( rr.terminate ) {
					skipContinuation = true;
				} else if( rr.survivalProb < 1.0 ) {
					const Scalar rrScale = 1.0 / rr.survivalProb;
					heroScatterNM *= rrScale;
					for( unsigned int w = 1; w < SampledWavelengths::N; w++ ) {
						compScatterNM[w] *= rrScale;
					}
					compScatterNM[0] = heroScatterNM;
				}
			}
		}

		// Per-type bounce limits
		IRayCaster::RAY_STATE rs2 = rs;
		rs2.depth = depth + 2;
		rs2.importance = importance * fabs( heroScatterNM );
		// DL-74: NOT a sibling of the RGB/NM site for the GUIDING half --
		// this function has no guiding block at all, so `effectiveBsdfPdf`
		// is assigned once from `pS->isDelta ? 0 : pS->pdf` and never
		// reassigned by a guided/RIS replacement.
		//
		// DL-103: it IS a sibling for the multi-lobe half.  The claim this
		// comment used to make -- "LightSampler's NEE arms also use the raw
		// material pdf, so no mismatch exists here" -- was wrong in the
		// same way the RGB/NM site was: those arms evaluate the material's
		// AGGREGATE `PdfNM()`, while `pS->pdf` is the SELECTED lobe's own
		// density.  The partner is the aggregate at the HERO wavelength,
		// which is the wavelength this continuation was sampled at
		// (`pSPF->ScatterNM(..., heroNM, ...)` above) and the one the hero
		// NEE arm weights with.
		//
		// DL-170 (CLOSED): `RAY_STATE` still carries ONE scalar partner
		// across the function-call boundary -- that is unchanged, and is
		// what `rs2.bsdfMisPdf` below is for (it is what a mid-loop
		// delegation to `IntegrateFromHitNM`, or the next call into this
		// function, would receive as its OWN single incoming partner).
		// But INSIDE this bundle's own loop, HWSS's per-lane
		// `misBsdfPdfComp[]` array (declared above, alongside
		// `throughputComp[]`) is recomputed per lane right below and is
		// what PART 1's emitter-hit block and the env-escape block above
		// actually read -- so the emitter-hit / env-escape weight for
		// companion lane `w` uses THAT lane's own aggregate `PdfNM`, the
		// same function PART 2's NEE arm evaluates at `swl.lambda[w]`.
		const Scalar misBsdfPdfHW = pS->isDelta ? Scalar( 0 ) :
			[&]() -> Scalar {
				const Scalar aggregatePdf = pSPF->PdfNM(
					ri.geometric, traceRay.Dir(), heroNM, iorStack );
				// DL-41 guard -- see the RGB/NM twin's fuller derivation.
				return aggregatePdf > 0 ? aggregatePdf : effectiveBsdfPdf;
			}();
		// Companion lanes: the IDENTICAL construction, evaluated at each
		// active companion's OWN wavelength.  No sampler draws here --
		// `PdfNM` is a pure density evaluation of the ALREADY-SAMPLED
		// `traceRay` direction, so this touches no RNG stream and cannot
		// perturb any other lane's random sequence.  `effectiveBsdfPdf`
		// (the DL-41 fallback) is deliberately the HERO's own selected-
		// lobe density for every lane, not a per-companion one: `pS->pdf`
		// is sampled once, at `heroNM`, and has no per-wavelength analogue
		// (`ScatteredRay` carries a single `pdf` field) -- the same
		// hero-only fallback `bsdfPdf`/`effectiveBsdfPdf` already use
		// everywhere else in this function.
		misBsdfPdfComp[0] = misBsdfPdfHW;
		for( unsigned int w = 1; w < SampledWavelengths::N; w++ )
		{
			if( swl.terminated[w] ) continue;
			if( pS->isDelta ) {
				misBsdfPdfComp[w] = Scalar( 0 );
				continue;
			}
			const Scalar aggregatePdfComp = pSPF->PdfNM(
				ri.geometric, traceRay.Dir(), swl.lambda[w], iorStack );
			misBsdfPdfComp[w] = aggregatePdfComp > 0 ? aggregatePdfComp : effectiveBsdfPdf;
		}
		rs2.bsdfPdf = effectiveBsdfPdf;
		rs2.bsdfMisPdf = misBsdfPdfHW;
		rs2.type = PathTracingRayType( *pS );

		// DL-467: a non-delta continuation past a per-type cap is traced
		// for emission only (the Pel/NM loop's PART 3 has the full note).
		if( PropagateBounceLimits( rs, rs2, *pS, &stabilityConfig ) ) {
			if( pS->isDelta ) {
				skipContinuation = true;
			} else if( !skipContinuation ) {
				capEmissionOnly = true;
			}
		}

		// DL-295: suppress only a chain SMS can represent (the Pel/NM
		// loop's PART 3 has the full note).
		// (anchor condition: DL-295 review P2-2, see the Pel/NM PART 3).
		const bool nextSMSChainUncovered = PTNextSMSChainUncovered(
			bSMSEnabled, bSMSChainUncovered, *pS, ri, iorStack );
		bool nextConsiderEmission = true;
		if( pS->isDelta && bSMSEnabled && bSMSAnchor && !nextSMSChainUncovered ) {
			nextConsiderEmission = false;
		}

		if( skipContinuation ) {
			break;
		}

		// Update iterative state
		for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
			throughputComp[w] *= compScatterNM[w];
		}
		importance = rs2.importance;
		bsdfPdf = effectiveBsdfPdf;
		// DL-74: the incoming caller-supplied partner applies to the ENTRY
		// vertex only and must not survive into the next iteration.
		// DL-103: what replaces it is the aggregate partner computed above,
		// not the selected lobe's sampling density.
		bsdfMisPdf = misBsdfPdfHW;
		pNEESelfObject = ri.pObject;
		considerEmission = nextConsiderEmission;
		rayType = rs2.type;
		diffuseBounces = rs2.diffuseBounces;
		glossyBounces = rs2.glossyBounces;
		transmissionBounces = rs2.transmissionBounces;
		translucentBounces = rs2.translucentBounces;
		glossyFilterWidth = rs2.glossyFilterWidth;

		// GUI render modes P2b `indirect` (review-p2c P2-b fix): HWSS twin
		// of the Pel/NM loop's per-iteration bPassedThroughSpecular update
		// (see that site) -- records whether THIS depth's scatter was delta,
		// read at the top of the NEXT iteration's emission/env-miss gate.
		bPassedThroughSpecular = pS->isDelta;
		lastScatterWasCameraDirect = ( depth == 0 && volumeBounces == 0 && !pS->isDelta );
		bSMSChainUncovered = nextSMSChainUncovered;
		// Phase 4: PART 3's SMS guard is the only rule that turns
		// `considerEmission` off here (the Pel/NM `smsGuardedEmission`).
		smsGuardedEmissionHW = !nextConsiderEmission;
		if( !pS->isDelta ) {
			if( bSMSExtendedLoopHW ) {
				// Phase 4: the anchor is this vertex for the lanes that
				// evaluated SMS here; the bundle-level bit (PART 3's guard)
				// is their union.
				bool anyLaneAnchor = false;
				for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
					smsLaneAnchor[w] = !swl.terminated[w] && smsLaneAnchorNow[w];
					anyLaneAnchor = anyLaneAnchor || smsLaneAnchor[w];
				}
				bSMSAnchor = anyLaneAnchor;
			} else {
				bSMSAnchor = true;
			}
		}
		// DL-372: the record handed to the NM delegations (Pel/NM PART 3).
		if( smsChainHWSS ) {
			if( pS->isDelta ) {
				smsChainHWSS->Append( ri.geometric, ri.pObject,
					ri.geometric.ray.Dir(), traceRay.Dir() );
			} else if( smsPendingValidHWSS ) {
				smsChainHWSS->SetAnchor( smsPendingPosHWSS, smsPendingGNHWSS,
					smsPendingSNHWSS, *smsPendingStackHWSS, bSMSExtendedLoopHW );
			} else {
				smsChainHWSS->Invalidate();
			}
		}

		// MIX §II.3(a): preserve `bIsCameraRay` across an undeviated delta
		// pass-through lobe (HWSS twin of Pel/NM site).
		const bool bStraightDeltaPassThroughHW =
			pS->isDelta && ri.pMaterial && ri.pMaterial->HasDeltaPassThrough() &&
			Vector3Ops::Dot( traceRay.Dir(), currentRay.Dir() ) > Scalar( 1 ) - Scalar( 1e-6 );
		if( !bStraightDeltaPassThroughHW ) {
			isCameraRaySegment = false;
		}
		currentRay = traceRay;
		currentRay.Advance( 1e-8 );

		if( traceIorStack != &iorStack ) {
			iorStack = *traceIorStack;
		}
	}

	// Hero result was accumulated into hwssResult[0] during the loop
	// (emission, NEE, SMS were added directly per-wavelength)
}


//////////////////////////////////////////////////////////////////////
// IntegrateRayNM — Spectral single-wavelength variant
//
// Intersects the camera ray, handles first-bounce medium transport,
// then delegates to IntegrateFromHitNM for the iterative path loop.
//////////////////////////////////////////////////////////////////////

Scalar PathTracingIntegrator::IntegrateRayNM(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	const Scalar nm,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	return IntegrateRayTemplated<NMTag>( rc, rast, cameraRay, scene, caster,
		sampler, pRadianceMap, pAOV, nullptr, NMTag( nm ), pPrimaryHit );
}

Scalar PathTracingIntegrator::IntegrateRayDirectIndirectNM(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	const Scalar nm,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	Scalar& direct,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	direct = 0;
	return IntegrateRayTemplated<NMTag>( rc, rast, cameraRay, scene, caster,
		sampler, pRadianceMap, pAOV, &direct, NMTag( nm ), pPrimaryHit );
}

void PathTracingIntegrator::IntegrateRayDirectIndirectHWSS(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	SampledWavelengths& swl,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	Scalar result[SampledWavelengths::N],
	Scalar direct[SampledWavelengths::N],
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	for( unsigned int i = 0; i < SampledWavelengths::N; ++i ) {
		direct[i] = 0;
	}
	IntegrateRayHWSS( rc, rast, cameraRay, swl, scene, caster, sampler,
		pRadianceMap, result, pAOV, pPrimaryHit, direct );
}


//////////////////////////////////////////////////////////////////////
// IntegrateRayHWSS — Hero wavelength spectral sampling variant
//
// Intersects the camera ray, handles first-bounce medium transport,
// then delegates to IntegrateFromHitHWSS for the iterative path.
//////////////////////////////////////////////////////////////////////

void PathTracingIntegrator::IntegrateRayHWSS(
	const RuntimeContext& rc,
	const RasterizerState& rast,
	const Ray& cameraRay,
	SampledWavelengths& swl,
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const IRadianceMap* pRadianceMap,
	Scalar result[SampledWavelengths::N],
	PixelAOV* pAOV,
	bool* pPrimaryHit,
	Scalar* pDirectResult
	) const
{
    // Phase 4: HWSS evaluates extended SMS per lane (see
    // IntegrateFromHitHWSS).  A caller's forced-legacy scope (the HWSS
    // shader-op path) and an inactive extended mode keep today's legacy
    // scope exactly; every NM delegation below then inherits it.
    const bool smsExtendedHWSS = pSolver && !rc.smsForceLegacy && pSolver->ExtendedModeActive( scene );
    const SMSLegacyModeScope smsMode(rc, !smsExtendedHWSS);
    if(!smsExtendedHWSS && pSolver && pSolver->ExtendedModeActive(scene)) pSolver->WarnHWSSLegacyMode();
	for( unsigned int i = 0; i < SampledWavelengths::N; i++ ) {
		result[i] = 0;
	}

	// DL-631: seed all active HWSS wavelengths at `cameraRay.origin` in ONE
	// shared probe walk (`SeedLanesFromPoint`) so:
	//  (1) dispersive camera containment is detected even if the hero lane's
	//      index is untrackable while a companion lane's is trackable; and
	//  (2) non-open-sheet primary surface hits delegating to `IntegrateFromHitNM`
	//      (Fallback 1 / Fallback 2 in `IntegrateFromHitHWSS`) reuse these exact
	//      origin-seeded lane stacks instead of paying a second scene probe walk.
	IORStack laneStacks[SampledWavelengths::N] = {
		IORStack( 1.0 ), IORStack( 1.0 ), IORStack( 1.0 ), IORStack( 1.0 )
	};
	IORStack& iorStack = laneStacks[0];
	const IORStack* preseededOriginLanes = laneStacks;
	if( !IORStackSeeding::SceneHasTrackableMedia( scene ) ) {
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			laneStacks[w].SetMediumProbeScene( &scene );
		}
	} else {
		IORStack* laneTargets[SampledWavelengths::N];
		Scalar laneNms[SampledWavelengths::N];
		unsigned int activeLaneIndices[SampledWavelengths::N];
		unsigned int numActiveLanes = 0;
		laneTargets[numActiveLanes] = &laneStacks[0];
		laneNms[numActiveLanes] = swl.HeroLambda();
		activeLaneIndices[numActiveLanes] = 0;
		++numActiveLanes;
		for( unsigned int w = 1; w < SampledWavelengths::N; ++w ) {
			if( swl.terminated[w] ) continue;
			laneTargets[numActiveLanes] = &laneStacks[w];
			laneNms[numActiveLanes] = swl.lambda[w];
			activeLaneIndices[numActiveLanes] = w;
			++numActiveLanes;
		}
		IORStackSeeding::SeedLanesFromPoint(
			laneTargets, numActiveLanes, laneNms, cameraRay.origin, scene );

		bool dispersiveContainment = false;
		for( unsigned int j = 1; j < numActiveLanes; ++j ) {
			if( !laneStacks[activeLaneIndices[j]].SameInterfaces( iorStack ) ) {
				dispersiveContainment = true;
				break;
			}
		}
		if( dispersiveContainment ) {
			bool anyHit = false;
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !swl.terminated[w] ) {
					bool laneHit = false;
					if( pDirectResult ) {
						Scalar laneDirect = 0;
						result[w] = IntegrateRayDirectIndirectNM( rc, rast, cameraRay,
							swl.lambda[w], scene, caster, sampler, pRadianceMap, laneDirect, pAOV,
							pPrimaryHit ? &laneHit : nullptr );
						pDirectResult[w] += laneDirect;
					} else {
						result[w] = IntegrateRayNM( rc, rast, cameraRay,
							swl.lambda[w], scene, caster, sampler, pRadianceMap, pAOV,
							pPrimaryHit ? &laneHit : nullptr );
					}
					if( laneHit ) anyHit = true;
				}
			}
			if( pPrimaryHit ) *pPrimaryHit = anyHit;
			return;
		}
		if( IORStackSeeding::StackHasOpenSheet( iorStack ) ) {
			preseededOriginLanes = nullptr;
		}
	}

	sampler.StartStream( 16 );

	// Intersect camera ray
	RayIntersection ri( cameraRay, rast );
	ri.geometric.bIsCameraRay = true;
	ri.geometric.pCamera = scene.GetCamera();
	scene.GetObjects()->IntersectRaySampled( ri, sampler );
	if( pPrimaryHit ) {
		*pPrimaryHit = ri.geometric.bHit;
	}
	// Capture before primary-medium sampling: HWSS can return from a volume
	// scatter without ever entering IntegrateFromHitHWSS.
	if( pAOV ) {
		RayIntersection aovHit( ri );
		Scalar aovDepth = 0.0;
		ResolvePrimaryAOVSurface( ri, rast, scene, sampler, aovHit, aovDepth );
		if( aovHit.geometric.bHit && scene.GetCamera() ) {
			aovDepth += BDPTCameraUtilities::ComputeNearClipDistance( *scene.GetCamera(), cameraRay.Dir() );
		}
		pAOV->primaryDepthCaptured = true;
		pAOV->depth = aovDepth;
		if( !pAOV->valid && aovHit.geometric.bHit &&
			rc.aovPrefilterMode == OidnPrefilter::Fast ) {
			RayIntersectionGeometric aovGeom( aovHit.geometric );
			if( aovHit.pModifier && !aovHit.pUnresolvedMix ) aovHit.pModifier->Modify( aovGeom );
			EvaluateMaterialAOVGuides( aovHit, aovGeom,
				EffectivePathTracingClayOverride( rc, mClayOverride ), pClayBRDF,
				pAOV->albedo, pAOV->normal );
			pAOV->valid = true;
		}
	}

	// Medium transport for first bounce — use hero wavelength for
	// distance sampling; per-wavelength transmittance applied inside
	// IntegrateFromHitHWSS.
	const Scalar heroNM = swl.HeroLambda();
	const IObject* pMediumObject = 0;
	const IMedium* pCurrentMedium = MediumTracking::GetCurrentMediumWithObject(
		iorStack, &scene, pMediumObject );
	const LightSampler* preparedLights = caster.GetLightSampler();
	if( ( preparedLights && ( preparedLights->SceneHasFireMedia() || preparedLights->HasVolumeEmission( true ) ) ) ||
		( pCurrentMedium && pCurrentMedium->IsFireMedium() ) )
	{
		bool canRunNativeFireHWSS = ( swl.NumActive() > 1u && !swl.terminated[0] );
		if( canRunNativeFireHWSS ) {
			for( unsigned int w = 1; w < SampledWavelengths::N; ++w ) {
				if( !swl.terminated[w] &&
					( !laneStacks[w].SameInterfaces( iorStack ) ||
					  std::fabs( laneStacks[w].top() - iorStack.top() ) > Scalar(1e-12) ) ) {
					canRunNativeFireHWSS = false;
					break;
				}
			}
		}
		if( canRunNativeFireHWSS ) {
			IntegrateFromHitFireHWSS(
				rc, rast, ri, swl, scene, caster, sampler, pRadianceMap,
				0u, iorStack, Scalar( 0.0 ), true, Scalar( 1.0 ),
				IRayCaster::RAY_STATE::eRayDiffuse, 0u, 0u, 0u, 0u, 0u, Scalar( 0.0 ),
				result, pAOV, Scalar( 0.0 ), Scalar( 1.0 ), nullptr,
				pDirectResult, false, /*processInitialMedium=*/true );
			return;
		}
		// Single-active-lane fallback: exact NM path.
		const unsigned int laneSeed = static_cast<unsigned int>(
			rc.random.CanonicalRandom() * 4294967296.0 );
		RandomNumberGenerator laneRng( laneSeed );
		RuntimeContext laneRc( laneRng, rc.pass, rc.bThreaded );
		laneRc.pSampler = rc.pSampler;
		laneRc.bFastPreview = rc.bFastPreview;
		laneRc.smsForceLegacy = rc.smsForceLegacy;
		laneRc.hasPathTracingVariantConfig = rc.hasPathTracingVariantConfig;
		laneRc.pathTracingMaxDepth = rc.pathTracingMaxDepth;
		laneRc.pathTracingIndirectOnly = rc.pathTracingIndirectOnly;
		laneRc.pathTracingClayOverride = rc.pathTracingClayOverride;
		laneRc.pNativePTSubsurfaceBounceCap = rc.pNativePTSubsurfaceBounceCap;
		laneRc.pStabilityConfig = rc.pStabilityConfig;
		laneRc.pOptimalMIS = rc.pOptimalMIS;
		laneRc.pProgressiveFilm = rc.pProgressiveFilm;
		laneRc.totalProgressiveSPP = rc.totalProgressiveSPP;
		laneRc.sampleSeedSalt = rc.sampleSeedSalt;
		laneRc.aovPrefilterMode = rc.aovPrefilterMode;
		laneRc.pAOV = rc.pAOV;
#ifdef RISE_ENABLE_OPENPGL
		laneRc.pGuidingField = rc.pGuidingField;
		laneRc.guidingAlpha = rc.guidingAlpha;
		laneRc.guidingLearnedAlpha = rc.guidingLearnedAlpha;
		laneRc.maxGuidingDepth = rc.maxGuidingDepth;
		laneRc.guidingSamplingType = rc.guidingSamplingType;
		laneRc.guidingRISCandidates = rc.guidingRISCandidates;
#endif
		for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
			if( !swl.terminated[w] ) {
				laneRng.Reseed( laneSeed );
				ScopedMediumTileSeed laneMediumSeed( laneSeed );
				laneRc.smsReferenceRadiance = false;
				if( pDirectResult ) {
					Scalar laneDirect = 0;
					result[w] = IntegrateRayDirectIndirectNM( laneRc, rast, cameraRay, swl.lambda[w],
						scene, caster, sampler, pRadianceMap, laneDirect, w == 0 ? pAOV : 0 );
					pDirectResult[w] += laneDirect;
				} else {
					result[w] = IntegrateRayNM( laneRc, rast, cameraRay, swl.lambda[w],
						scene, caster, sampler, pRadianceMap, w == 0 ? pAOV : 0 );
				}
				if( laneRc.smsReferenceRadiance ) {
					rc.smsReferenceRadiance = true;
				}
			}
		}
		return;
	}

	// Per-wavelength residual transmittance along an escape segment
	// (see RGB IntegrateRay).  Stays 1 (no-op) in vacuum.
	Scalar escapeTr[SampledWavelengths::N];
	Scalar additiveSource[SampledWavelengths::N];
	for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
		escapeTr[w] = 1;
		additiveSource[w] = 0;
	}

	if( pCurrentMedium )
	{
		const Scalar maxDist = ri.geometric.bHit
			? ( IsExactNullBoundaryMaterial( ri.pMaterial )
				? ri.geometric.surfaceRange : ri.geometric.range )
			: RISE_INFINITY;
		const LightSampler* pLS = caster.GetLightSampler();
		Scalar additiveStart = 0.0;
		Scalar additiveEnd = 0.0;
		const bool bIndirectOnlyCamHW = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
		if( PTMediumSegmentInterval(
			*pCurrentMedium, cameraRay, maxDist, additiveStart, additiveEnd ) ) {
			const Scalar additiveXi = pCurrentMedium->IsHomogeneous()
				? 0.0 : rc.random.CanonicalRandom();
			for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
				if( !swl.terminated[w] ) {
					const Scalar addVal = PTFullSegmentAdditiveEmissionNM(
						*pCurrentMedium, cameraRay, additiveStart, additiveEnd,
						swl.lambda[w], additiveXi );
					if( bIndirectOnlyCamHW ) {
						if( pDirectResult ) pDirectResult[w] += addVal;
					} else {
						additiveSource[w] = addVal;
						result[w] += additiveSource[w];
					}
				}
			}
		}
		IndependentSampler mediumSampler( rc.random );
		// DL-247 ruling: at `max_volume_bounce 0` the camera segment is
		// not sampled and each lane carries its deterministic Tr.  Unlike
		// the RGB/NM twin there is no active-volume-emission exception: a
		// fire (the only emissive medium) returned above to the per-lane NM
		// path, and this walk scores no collision emission, so a collision
		// here is only ever a scatter vertex and the volume cap alone decides
		// (Phase 2 volume depth model).
		const bool bScatterAllowed = stabilityConfig.maxVolumeBounce > 0;
		// Hero wavelength drives free-flight sampling; MIS combinedPdf
		// in distance measure (hero-driven delta tracking + wavelength-
		// independent equiangular).
		MediumSampleOutcome mso = { 0, false, 0, 0, false, false, 1.0 };
		if( bScatterAllowed ) {
			mso = SampleDistanceWithEquiangularMIS_NM(
				pCurrentMedium, cameraRay, maxDist, ri.geometric.bHit,
				heroNM, pLS, CurrentVolumeEmissionSegmentState().pivots,
				mediumSampler );
		}
		const Scalar t_m = mso.t;
		const bool scattered = mso.scattered;

		if( mso.zeroContrib )
		{
			return;
		}

		if( scattered )
		{
			// ============================================================
			// CAMERA-RAY VOLUMETRIC WALK -- HWSS twin.
			//
			// Read IntegrateRayTemplated's walk first: the estimator, the
			// per-scatter MIS invariant, the loop invariants, the
			// termination rule and the indirect-only routing are all
			// derived there and are NOT restated here.  This block differs
			// from that one in exactly one structural way, which is
			// pre-existing: at a volume scatter the hero bundle SPLITS, and
			// each wavelength runs its own independent walk (its own phase
			// samples, its own directions, its own escape).  That is why
			// the walk sits INSIDE the per-wavelength loop and why the
			// surface hand-off is IntegrateFromHitNM rather than
			// IntegrateFromHitHWSS -- the original single-scatter code
			// already made that choice ("fall back to per-wavelength NM"),
			// and continuing the walk keeps it.
			//
			// Consequence for the continuation's medium sampling: after the
			// bundle has split there is no hero to drive anything, so each
			// continuation segment samples its free flight at ITS OWN
			// `lambda` rather than at `heroNM`.  Only the FIRST segment --
			// the shared camera segment, sampled before the split -- is
			// hero-driven, which is why `walkMso` starts as the hero `mso`
			// and is replaced by a per-wavelength outcome from then on.
			// This matches what the surface hand-off has always done:
			// IntegrateFromHitNM samples its media at the wavelength it was
			// given.
			//
			// The truncation this replaces cost more here than on the
			// RGB/NM path (VolumeEnvFurnaceTest fog box: -15.5 % vs -12 %)
			// because it stacked on top of the pre-existing hero-bundle env
			// deficit that cell also measures.
			// ============================================================
			const bool bIndirectOnly = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
			const bool bSoloSuppressEnv = PTSoloSuppressEnvironment( caster );
			const unsigned int rrMinDepth = stabilityConfig.rrMinDepth;
			const Scalar rrThreshold = stabilityConfig.rrThreshold;
			const unsigned int maxDepthHW = EffectivePathTracingMaxDepth( rc, mMaxPathDepth );

			for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
			{
				if( swl.terminated[w] ) continue;

				const Scalar lambda = swl.lambda[w];

				Scalar throughput = 1.0;
				Ray walkRay = cameraRay;
				MediumSampleOutcome walkMso = mso;
				Scalar walkT = t_m;
				Scalar walkPdf = 0;
				unsigned int volumeBounces = 0;

				for( ;; )
				{
					// VOLUME-DEPTH RULE: camera-walk scatters sit at depth 0,
					// vertices only while 1 < maxDepth (Pel/NM twin).
					if( !( 1 < maxDepthHW ) ) break;
					// Every scatter of this walk is inside the volume cap: the camera
					// collision exists only when max_volume_bounce > 0, and later
					// ones are sampled only while volumeBounces < max_volume_bounce.
					assert( volumeBounces < stabilityConfig.maxVolumeBounce );

					// DL-247: a stream of its own per lane and scatter
					// event -- see PTVolumeWalkStream.
					sampler.StartStream( PTVolumeWalkStream( w, volumeBounces ) );

					//
					// --- scatter event k == volumeBounces + 1 -----------
					//
					const Point3 scatterPt = walkRay.PointAtLength( walkT );
					const Vector3 wo = walkRay.Dir();

					const MediumCoefficientsNM coeff = pCurrentMedium->GetCoefficientsNM( scatterPt, lambda );

					Scalar medWeight = 0;
					if( walkMso.useExplicitThroughput )
					{
						if( walkMso.combinedPdf > 0 ) {
							const Scalar Tr = pCurrentMedium->EvalTransmittanceNM( walkRay, walkT, lambda );
							medWeight = Tr * coeff.sigma_s / walkMso.combinedPdf;
						} else if( RISE::IsFiniteDouble( walkMso.logCombinedPdf ) && coeff.sigma_t > 0 ) {
							const Scalar logPdfDt = pCurrentMedium->EvalLogDistancePdfNM(
								walkRay, walkT, true, maxDist, lambda );
							if( RISE::IsFiniteDouble( logPdfDt ) ) {
								const Scalar logTr = logPdfDt - std::log( coeff.sigma_t );
								const Scalar diff = std::clamp(
									logTr - walkMso.logCombinedPdf, Scalar(-700.0), Scalar(700.0) );
								medWeight = std::exp( diff ) * coeff.sigma_s;
							}
						}
					}
					else if( coeff.sigma_t > 0 )
					{
						medWeight = coeff.sigma_s / coeff.sigma_t;
					}

					if( medWeight <= 0 ) break;

					throughput *= medWeight;

					// Fire branch: the exact wavelength-bound phase closure
					// retained for THIS collision (an ordinary medium hands
					// back its own phase function); NEE and the continuation
					// both use it.
					MediumTransport::CollisionPhaseClosure phaseClosure(
						*pCurrentMedium, scatterPt, lambda, true );
					const IPhaseFunction* pPhase = phaseClosure.Get();

					// NEE at the scatter point.  GUI render modes P2b
					// `indirect` fix (review-p2b P2-e, HWSS twin of the
					// RGB/NM IntegrateRayTemplated fix): same
					// primary-camera-segment depth==0 reasoning -- see that
					// fix's doc for the full rationale.  Still evaluated for
					// RNG lockstep; only the contribution is zeroed.  From
					// the SECOND scatter on the vertex is genuine multiple
					// scattering, i.e. indirect, and is kept in every mode.
					if( pLS && pPhase )
					{
						// DL-09: `&laneStacks[w]` -- per-wavelength IOR stack matching the Pel/NM twin.
						Scalar Ld = MediumTransport::EvaluateInScatteringNM(
							scatterPt, wo, pCurrentMedium, pPhase, lambda, caster,
							pLS, sampler, rast, pMediumObject, 1, &laneStacks[w],
							/*pMediumStack*/ &laneStacks[w] );
						if( Ld > 0 )
						{
							Scalar directContrib = throughput * Ld;
							directContrib = ClampContribution( directContrib,
								stabilityConfig.directClamp );
							if( !bIndirectOnly || volumeBounces > 0 ) {
								result[w] += directContrib;
							} else if( pDirectResult ) {
								pDirectResult[w] += directContrib;
							}
						}
					}

					// Phase function continuation
					if( !pPhase ) break;

					const Vector3 wi = pPhase->Sample( wo, sampler );
					const Scalar phasePdf = pPhase->Pdf( wo, wi );
					if( phasePdf <= NEARZERO ) break;

					const Scalar phaseVal = pPhase->Evaluate( wo, wi );
					throughput = throughput * phaseVal / phasePdf;

					// Russian roulette on the volume scatter -- same call,
					// same arguments, same ordering as the RGB/NM walk and
					// the shared main loop.
					{
						const PathTransportUtilities::RussianRouletteResult rr =
							PathTransportUtilities::EvaluateRussianRoulette(
								volumeBounces,
								rrMinDepth, rrThreshold,
								PTSurvivalMagnitude( throughput ),
								1.0,
								sampler.Get1D() );
						if( rr.terminate ) break;
						if( rr.survivalProb < 1.0 ) {
							throughput /= rr.survivalProb;
						}
					}

					walkRay = Ray( scatterPt, wi );
					walkPdf = phasePdf;
					volumeBounces++;

					//
					// --- follow the continuation ------------------------
					//
					RayIntersection ri2( walkRay, rast );
					ri2.geometric.pCamera = scene.GetCamera();
					scene.GetObjects()->IntersectRaySampled( ri2, sampler );

					//
					// --- sample this wavelength's medium along it -------
					//
					// DL-247: the segment to the next surface is IN the
					// medium, exactly like an escaping one, so it is sampled
					// the same way whether or not it ends on geometry.  A
					// scatter before the surface continues the walk; a
					// no-scatter survives to the surface (or escapes) and
					// carries the survival weight Tr / pSurvival rather than
					// Tr itself, which would double-count the attenuation the
					// survival probability already encodes (G1-c).  At one
					// wavelength the analog no-event probability IS Tr, so
					// the weight is exactly the reciprocal technique mass
					// (NMNoEventSurvivalWeight); evaluating Tr and pSurvival
					// separately only added (ratio-tracking) noise.  Handing a
					// surface-bound continuation straight to
					// IntegrateFromHitNM -- what this site used to do -- let
					// it cross the whole segment as if through vacuum: no
					// Tr, no chance to scatter.  Camera inside an absorbing
					// medium box read 1.92x the same scene from just outside
					// (tests/MediumInsideOutsideInvariantTest.cpp).  Each
					// lane samples and weights at ITS OWN `lambda`: the
					// bundle has already split here, so there is no hero
					// transmittance to broadcast.
					//
					// At the bounce cap no further scatter is permitted, so
					// the segment carries its deterministic Beer-Lambert
					// transmittance (`max_volume_bounce` = Neumann-series
					// truncation order; see DL-247's ruling).
					//
					const Scalar segDist = ri2.geometric.bHit
						? ( IsExactNullBoundaryMaterial( ri2.pMaterial )
							? ri2.geometric.surfaceRange : ri2.geometric.range )
						: RISE_INFINITY;
					// Fire branch: this lane's additive medium source along
					// the continuation segment (full-segment estimator;
					// independent of the collision sampling below and of the
					// bounce cap), as on the camera segment above.
					result[w] += throughput * PTFullSegmentAdditiveEmissionNM(
						*pCurrentMedium, walkRay, segDist, lambda, rc.random );
					Scalar segWeight;
					if( volumeBounces < stabilityConfig.maxVolumeBounce )
					{
						const MediumSampleOutcome mso2 = SampleDistanceWithEquiangularMIS_NM(
							pCurrentMedium, walkRay, segDist, ri2.geometric.bHit,
							lambda, pLS, /*sharedPivots*/ 0, mediumSampler );

						if( mso2.zeroContrib ) break;

						if( mso2.scattered ) {
							walkMso = mso2;
							walkT = mso2.t;
							continue;			// next scatter event
						}

						segWeight = PathTransportUtilities::NMNoEventSurvivalWeight(
							mso2.noScatterPdfScale );
					}
					else
					{
						segWeight = pCurrentMedium->EvalTransmittanceNM(
							walkRay, segDist, lambda );
					}

					if( ri2.geometric.bHit )
					{
						Scalar laneDirect = 0;
						result[w] += throughput * segWeight * IntegrateFromHitNM(
							rc, rast, ri2, lambda, scene, caster,
							sampler, pRadianceMap, 0, laneStacks[w], walkPdf, 0,
							true, 1.0, IRayCaster::RAY_STATE::eRayDiffuse,
							0, 0, 0, 0, volumeBounces, 0, false, false,
							// HWSS geometry is hero-driven. Let only the hero
							// continuation populate the shared, wavelength-independent
							// Accurate guide so companion paths cannot race to define it.
							// Phase 4: a medium hand-off is no SMS anchor (DL-340);
							// it is extended exactly when this bundle is.
							w == 0 ? pAOV : 0 , -1, 1, false, nullptr, !smsExtendedHWSS,
							nullptr, pDirectResult ? &laneDirect : nullptr,
							// B1: the hit vertex takes PTVolumeWalkStream( 0,
							// volumeBounces ) -- scatter k drew from lane w's
							// stream k-1 -- never stream 16, the camera vertex's.
							/*enteredFromVolumeScatter=*/true, ( volumeBounces == 1 ) );
						if( pDirectResult ) {
							pDirectResult[w] += throughput * segWeight * laneDirect;
						}
						break;
					}

					// --- the continuation escaped the scene -------------
					const Scalar escapeWeight = segWeight;

					// MIS PARTNER RULE -- HWSS twin of the RGB/NM
					// IntegrateRayTemplated volume escape; see that site's
					// doc for the full derivation (phase-sampled env hit is
					// env-NEE's MIS partner; MediumScatterMaterial::Pdf is
					// the pdf the NEE side weighs against; the phase pdf is
					// symmetric in its two arguments; no delta phase
					// function exists; optimal-MIS training deliberately not
					// accumulated).  envPdf/walkPdf MUST be recomputed
					// per-wavelength: pPhase->Sample above runs inside the
					// per-wavelength loop, so each wavelength holds its OWN
					// sampled direction, and EnvironmentSampler::Pdf of that
					// direction generically differs across the bundle (any
					// HG medium or non-uniform env map).  They coincide only
					// in the isotropic-phase / uniform-env special case the
					// VolumeEnvFurnaceTest scene exercises -- do NOT hoist
					// this out of the loop as a "redundant" recomputation.
					// `walkPdf` is the pdf of the LAST phase sample, i.e. of
					// the very vertex whose NEE this partners.  Under
					// indirect-only the scatter-1 partner goes to
					// `pDirectResult` (or is dropped without a split).
					const bool bDirectPartner = ( volumeBounces == 1 );
					if( ( !bIndirectOnly || !bDirectPartner || pDirectResult ) &&
						!bSoloSuppressEnv && scene.GetGlobalRadianceMap() )
					{
						Scalar envRadiance =
							scene.GetGlobalRadianceMap()->GetRadianceNM(
								walkRay, rast, lambda );

						if( pLS && walkPdf > 0 )
						{
							const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
							if( pES )
							{
								const Scalar envPdf = pES->Pdf( walkRay.Dir() );
								if( envPdf > 0 )
								{
									Scalar w_phase;
									if( rc.pOptimalMIS && rc.pOptimalMIS->IsReady() )
									{
										const Scalar alpha = rc.pOptimalMIS->GetAlpha( rast.x, rast.y );
										w_phase = MISWeights::OptimalMIS2Weight( walkPdf, envPdf, alpha );
									}
									else
									{
										w_phase = PowerHeuristic( walkPdf, envPdf );
									}
									envRadiance *= w_phase;
								}
							}
						}

						const Scalar envContrib = throughput * escapeWeight * envRadiance;
						if( bIndirectOnly && bDirectPartner ) {
							if( pDirectResult ) pDirectResult[w] += envContrib;
						} else {
							result[w] += envContrib;
						}
					}
					break;
				}
			}
			return;
		}
		else if( ri.geometric.bHit )
		{
			// HWSS-3 camera-first-bounce surface-hit: no-scatter survival reweight
			// (G1-c).  IntegrateFromHitHWSS fills result[w] from throughput=1; we
			// then scale by Tr_w / (noScatterPdfScale * pSurvivalHero) -- the HERO
			// survival pdf, since the free-flight was sampled at heroNM -- NOT the
			// full Tr_w (which double-counts Beer-Lambert).  HWSS twin of the
			// non-HWSS camera surface site at ~3376.
			const Scalar pSurvivalHero = mso.noScatterPdfScale *
				pCurrentMedium->EvalDistancePdfNM(
					cameraRay, maxDist, /*scattered=*/false, maxDist, heroNM );
			Scalar Tr[SampledWavelengths::N];
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ )
			{
				Tr[w] = swl.terminated[w] ? 0 :
					pCurrentMedium->EvalTransmittanceNM(
						cameraRay, maxDist, swl.lambda[w] );
			}

			Scalar directAtHit[SampledWavelengths::N] = { 0 };
			IntegrateFromHitHWSS( rc, rast, ri, swl, scene, caster,
				sampler, pRadianceMap, 0, iorStack,
				0, true, 1.0, IRayCaster::RAY_STATE::eRayView,
				0, 0, 0, 0, 0, 0, result, pAOV, -1, 1, preseededOriginLanes,
				nullptr, pDirectResult ? directAtHit : nullptr );

			// IntegrateFromHitHWSS zeroes result[] on entry, so the camera
			// segment's additive medium source is re-added here.  The hero
			// lane's no-event weight is its analog 1/technique-mass
			// (NMNoEventSurvivalWeight); companions keep Tr_w / P_hero.
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				const Scalar weightW = bScatterAllowed
					? ( ( w == 0 )
						? PathTransportUtilities::NMNoEventSurvivalWeight( mso.noScatterPdfScale )
						: ( ( pSurvivalHero > 0.0 ) ? ( Tr[w] / pSurvivalHero ) : Tr[w] ) )
					: Tr[w];
				result[w] = additiveSource[w] + result[w] * weightW;
				if( pDirectResult ) {
					pDirectResult[w] += directAtHit[w] * weightW;
				}
			}
			return;
		}
		else
		{
			// HWSS-4 camera-first-bounce escape: no-scatter survival reweight
			// (G1-c).  The escape survival event carries the hero survival pdf, so
			// escapeTr holds Tr_w / (noScatterPdfScale * pSurvivalHero) for the env
			// contribution below -- not the full Tr_w (which double-counts
			// Beer-Lambert).  HWSS twin of the non-HWSS camera escape at ~3390.
			const Scalar pSurvivalHero = mso.noScatterPdfScale *
				pCurrentMedium->EvalDistancePdfNM(
					cameraRay, maxDist, /*scattered=*/false, maxDist, heroNM );
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				const Scalar Tr = swl.terminated[w] ? Scalar(0) :
					pCurrentMedium->EvalTransmittanceNM(
						cameraRay, maxDist, swl.lambda[w] );
				escapeTr[w] = bScatterAllowed
					? ( ( w == 0 )
						? PathTransportUtilities::NMNoEventSurvivalWeight( mso.noScatterPdfScale )
						: ( ( pSurvivalHero > 0.0 ) ? ( Tr / pSurvivalHero ) : Tr ) )
					: Tr;
			}
		}
	}

	// No medium, or medium with no scatter and no surface hit
	if( !ri.geometric.bHit )
	{
		// GUI render modes P2b `indirect` (HWSS twin): directly-visible
		// background is a direct contribution -- black under indirect-only
		// (see the RGB IntegrateRayTemplated twin), or routed to
		// `pDirectResult` when the caller splits direct/indirect.
		const bool bIndirectOnlyMiss = EffectivePathTracingIndirectOnly( rc, mIndirectOnly );
		if( bIndirectOnlyMiss && !pDirectResult ) {
			return;
		}
		// See RGB IntegrateRay above -- when isBackground=false the
		// camera-visible background stays black; indirect bounces
		// still pull from the global radiance map elsewhere.
		if( !caster.IsRadianceMapVisibleAsBackground() ) {
			return;
		}
		// review-p2d P1-1 (HWSS twin of the Pel/NM camera-background gate).
		// Returning early is safe here: IntegrateRayHWSS zeroes result[] on
		// entry, so an unwritten result reads black rather than garbage.
		if( PTSoloSuppressEnvironment( caster ) ) {
			return;
		}

		if( pRadianceMap )
		{
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				if( !swl.terminated[w] ) {
					const Scalar envContrib = escapeTr[w] *
						pRadianceMap->GetRadianceNM( cameraRay, rast, swl.lambda[w] );
					if( bIndirectOnlyMiss ) {
						if( pDirectResult ) pDirectResult[w] += envContrib;
					} else {
						result[w] += envContrib;
					}
				}
			}
		}
		else if( scene.GetGlobalRadianceMap() )
		{
			for( unsigned int w = 0; w < SampledWavelengths::N; w++ ) {
				if( !swl.terminated[w] ) {
					const Scalar envContrib = escapeTr[w] *
						scene.GetGlobalRadianceMap()->GetRadianceNM(
							cameraRay, rast, swl.lambda[w] );
					if( bIndirectOnlyMiss ) {
						if( pDirectResult ) pDirectResult[w] += envContrib;
					} else {
						result[w] += envContrib;
					}
				}
			}
		}
		return;
	}

	IntegrateFromHitHWSS( rc, rast, ri, swl, scene, caster,
		sampler, pRadianceMap, 0, iorStack,
		0, true, 1.0, IRayCaster::RAY_STATE::eRayView,
		0, 0, 0, 0, 0, 0, result, pAOV, -1, 1, preseededOriginLanes,
		nullptr, pDirectResult );
}
