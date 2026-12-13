//////////////////////////////////////////////////////////////////////
//
//  BDPTSpectralRasterizer.cpp - Implementation of the spectral
//    BDPT rasterizer.
//
//  SPECTRAL RENDERING:
//    Each pixel sample takes nSpectralSamples random wavelength
//    samples.  For each wavelength:
//    - Full BDPT subpath generation and connection at that nm.
//    - Scalar result converted to XYZ via color matching functions.
//    - XYZ contributions accumulated and averaged over wavelengths.
//    The splat film sample count is scaled by nSpectralSamples
//    since each pixel sample produces that many splat contributions.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 20, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "BDPTSpectralRasterizer.h"
#include "../Lights/LightSampler.h"
#include "AOVBuffers.h"
#include "../Utilities/Color/SampledWavelengths.h"
#include "../Utilities/SobolSampler.h"
#include "../Cameras/CameraUtilities.h"
#include "../Utilities/ZSobolSampler.h"
#include "../Utilities/MortonCode.h"
#include "../Sampling/SobolSequence.h"
#include "../Utilities/Color/ColorUtils.h"
#include "ProgressiveFilm.h"

using namespace RISE;
using namespace RISE::Implementation;

// Default safety clamp for per-strategy contribution.  Used when no
// user-specified stability clamp is active.  Prevents fireflies from
// imperfect MIS weights at volumetric vertices (SSS).  High enough
// to preserve energy for caustic paths through glass where individual
// contributions can legitimately reach several hundred.


BDPTSpectralRasterizer::BDPTSpectralRasterizer(
	IRayCaster* pCaster_,
	unsigned int maxEyeDepth,
	unsigned int maxLightDepth,
	const Scalar lambda_begin_,
	const Scalar lambda_end_,
	const unsigned int num_wavelengths_,
	const unsigned int spectralSamples,
	const PathGuidingConfig& guidingConfig,
	const AdaptiveSamplingConfig& adaptiveCfg,
	const StabilityConfig& stabilityConfig,
	bool useZSobol_,
	bool useHWSS_,
	RISE::Implementation::FrameStore* frameStore
	) :
  Rasterizer( frameStore ),
  PixelBasedRasterizerHelper( pCaster_ , frameStore),
  BDPTRasterizerBase( pCaster_, maxEyeDepth, maxLightDepth, guidingConfig, stabilityConfig , frameStore),
  PixelBasedSpectralIntegratingRasterizer( pCaster_, lambda_begin_, lambda_end_, num_wavelengths_, spectralSamples, StabilityConfig(), false, useHWSS_ , frameStore),
  adaptiveConfig( adaptiveCfg )
{
	useZSobol = useZSobol_;
}

BDPTSpectralRasterizer::~BDPTSpectralRasterizer()
{
}

unsigned int BDPTSpectralRasterizer::GetProgressiveTotalSPP() const
{
	if( adaptiveConfig.maxSamples > 0 ) {
		return adaptiveConfig.maxSamples;
	}

	return PixelBasedRasterizerHelper::GetProgressiveTotalSPP();
}

void BDPTSpectralRasterizer::PrepareRuntimeContext( RuntimeContext& rc ) const
{
	PixelBasedRasterizerHelper::PrepareRuntimeContext( rc );
	// The spectral rasterizer's pixel-based base does not set up
	// stability config, so set it from the authoritative
	// BDPTRasterizerBase copy here.
	const StabilityConfig& sc = BDPTRasterizerBase::stabilityConfig;
	rc.pStabilityConfig = &sc;
}

//////////////////////////////////////////////////////////////////////
// IntegratePixelNM - evaluates BDPT at a specific wavelength for
// a single camera ray.  Returns the scalar radiance estimate.
//////////////////////////////////////////////////////////////////////

Scalar BDPTSpectralRasterizer::IntegratePixelNM(
	const RuntimeContext& rc,
	const Point2& ptOnScreen,
	const IScene& pScene,
	const ICamera& camera,
	const Scalar nm,
	uint32_t sampleIndex,
	uint32_t pixelSeed,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	if( pPrimaryHit ) *pPrimaryHit = false;
	Ray cameraRay;
	if( !camera.GenerateRay( rc, cameraRay, ptOnScreen ) ) {
		return 0;
	}

	// Hot-path Film cache.  IntegratePixelNM contains three per-splat
	// branches (s>=1 strategies, hero + companion wavelengths, t==1
	// connection) each of which used to call pScene.GetFilm() THREE
	// times (twice for ->GetWidth() and ->GetHeight() on the splat
	// site, plus the rasterPos→film flip).  Hoisting to function entry
	// turns those into plain unsigned-int reads.  Film never changes
	// mid-render so the cache is always valid for the lifetime of the
	// call.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int filmW = pFilm->GetWidth();
	const unsigned int filmH = pFilm->GetHeight();

	SobolSampler sampler( sampleIndex, pixelSeed );

	// Thread-local scratch — persist allocations across pixel samples,
	// matching the Pel rasterizer's hot-path pattern.
	static thread_local std::vector<BDPTVertex> lightVerts;
	static thread_local std::vector<BDPTVertex> eyeVerts;
	static thread_local std::vector<uint32_t> lightSubpathStarts;
	static thread_local std::vector<uint32_t> eyeSubpathStarts;
	lightVerts.clear();
	eyeVerts.clear();

	// Single-subpath generation (no per-vertex branching at multi-lobe
	// delta vertices).  Branching was excised in 2026-05; the
	// `subpathStarts` outparam is retained for Phase-2 integrator
	// cleanup but always contains exactly one [0, size) range.
	// Non-HWSS single-wavelength NM — pSwlHWSS=nullptr disables the
	// max-over-wavelengths RR gate (only hero wavelength exists here).
	std::vector<MediumTransport::CollisionPhaseClosure> lightPhaseClosures;
	std::vector<MediumTransport::CollisionPhaseClosure> eyePhaseClosures;
	pIntegrator->GenerateLightSubpathNM( pScene, *pCaster, sampler, lightVerts, lightSubpathStarts, nm, rc.random, nullptr, &lightPhaseClosures );
	pIntegrator->GenerateEyeSubpathNM( rc, cameraRay, ptOnScreen, pScene, *pCaster,
		sampler, eyeVerts, eyeSubpathStarts, nm, nullptr, pAOV, &eyePhaseClosures );
	if( pPrimaryHit ) {
		*pPrimaryHit = ( eyeVerts.size() >= 2 && !eyeVerts[1].IsInfiniteLight() );
	}

	// Debt 28: the point on the camera's entrance APERTURE that the
	// t==1 light-tracing connections land on.  Its own sampler stream
	// so it stays stratified across pixels.  A camera whose aperture
	// is a point (pinhole / fisheye / orthographic) consumes NOTHING
	// here -- see DrawApertureSample -- so those renders draw the same
	// dimensions they did before debt 28.  For a thin lens this is
	// what gives the splat layer the depth of field the eye layer has.
	const Point2 cameraLensSample =
		BDPTCameraUtilities::DrawApertureSample( camera, sampler,
			BDPTCameraUtilities::APERTURE_DEDICATED_STREAM );

	// The generator captures both Fast and Accurate guides against the real
	// trace-time intersection; no camera-to-vertex reconstruction is needed.

	Scalar sampleValue = 0;

	// Single-subpath EvaluateAllStrategiesNM call (no branching).
	if( !eyeVerts.empty() )
	{
		std::vector<BDPTIntegrator::ConnectionResultNM> results =
			pIntegrator->EvaluateAllStrategiesNM( lightVerts, eyeVerts, pScene, *pCaster, camera, cameraLensSample, nm, &sampler );

		for( unsigned int r = 0; r < results.size(); r++ )
		{
			const BDPTIntegrator::ConnectionResultNM& cr = results[r];
			if( !cr.valid ) {
				continue;
			}

			Scalar weighted = cr.contribution * cr.misWeight;

			// Clamp per-strategy contribution.  directClamp for s==1,
			// indirectClamp for the rest. 0 = disabled.
			{
				const Scalar clampVal = (cr.s == 1)
					? BDPTRasterizerBase::stabilityConfig.directClamp
					: BDPTRasterizerBase::stabilityConfig.indirectClamp;
				if( clampVal > 0 && fabs(weighted) > clampVal ) {
					weighted = (weighted > 0) ? clampVal : -clampVal;
				}
			}

			if( cr.needsSplat && pSplatFilm )
			{
				XYZPel thisXYZ( 0, 0, 0 );
				if( weighted > 0 && ColorUtils::XYZFromNM( thisXYZ, nm ) ) {
					thisXYZ = thisXYZ * weighted;
					const Scalar fx = cr.rasterPos.x;
					const Scalar fy = static_cast<Scalar>( filmH ) - cr.rasterPos.y;
					// DL-215: Use genuine matrix-only conversion
					// (ColorUtils::XYZtoRec709RGBMatrixOnly) rather than
					// gamut-mapping ColorUtils::XYZtoRec709RGB.  Single-wavelength
					// contributions lie on the spectral locus outside the Rec.709
					// gamut; gamut mapping each wavelength independently destroys
					// linear superposition.
					SplatContributionToFilm( fx, fy,
						ColorUtils::XYZtoRec709RGBMatrixOnly( thisXYZ ) * mYNormalization,
						filmW, filmH );
				}
			}
			else
			{
				sampleValue += weighted;
			}
		}
	}

	return sampleValue;
}

//////////////////////////////////////////////////////////////////////
// IntegratePixelSpectral - spectral integration for a single pixel
// sample.  Samples nSpectralSamples wavelengths, converts each to
// XYZ, and returns the averaged result.
//////////////////////////////////////////////////////////////////////

XYZPel BDPTSpectralRasterizer::IntegratePixelSpectral(
	const RuntimeContext& rc,
	const Point2& ptOnScreen,
	const IScene& pScene,
	const ICamera& camera,
	uint32_t pixelSampleIndex,
	uint32_t pixelSeed,
	uint32_t mortonIndex,
	uint32_t log2SPP,
	PixelAOV* pAOV,
	bool* pPrimaryHit
	) const
{
	if( pPrimaryHit ) *pPrimaryHit = false;
	// Hot-path Film cache — see IntegratePixelNM above for the
	// rationale.  Spectral path additionally has a hero/companion
	// inner loop and an HWSS path that hits the same splat sites,
	// each per-wavelength.  Caching at function entry collapses 4-6
	// virtual calls per splat site into local int reads.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int filmW = pFilm->GetWidth();
	const unsigned int filmH = pFilm->GetHeight();

	XYZPel spectralSum( 0, 0, 0 );
	bool anyHit = false;

	if( bUseHWSS )
	{
		// HWSS path: generate subpaths ONCE at the hero wavelength,
		// then re-evaluate spectral transport for companion wavelengths
		// using stored vertex geometry.  This shares the expensive
		// ray intersection and subpath construction across wavelengths
		// while correctly adjusting spectral throughput.
		//
		// For each companion wavelength, vertex throughputNM is
		// recomputed by multiplying the hero's throughput by per-vertex
		// BSDF ratios (companion/hero).  Connection evaluation in
		// EvaluateAllStrategiesNM re-evaluates BSDF and emitter
		// radiance at the companion wavelength automatically.

		for( unsigned int ss = 0; ss < nSpectralSamples; ss++ )
		{
			XYZPel bundleSum(0,0,0);
			const Scalar u = rc.random.CanonicalRandom();
			SampledWavelengths swl = SampledWavelengths::SampleEquidistant( u, lambda_begin, lambda_end, num_wavelengths );
			if( const LightSampler* pLS = pCaster ? pCaster->GetLightSampler() : nullptr;
				pLS && pLS->SceneHasFireMedia() ) {
				swl.TerminateSecondary();
			}

			const Scalar heroNM = swl.HeroLambda();

			// Sobol index for subpath generation (hero wavelength)
			const uint32_t combinedIndex0 = (pixelSampleIndex * nSpectralSamples + ss) * SampledWavelengths::N;
			const uint32_t sampleIndex0 = useZSobol
				? ((mortonIndex << log2SPP) | combinedIndex0)
				: combinedIndex0;

			// Generate camera ray
			Ray cameraRay;
			if( !camera.GenerateRay( rc, cameraRay, ptOnScreen ) ) {
				continue;
			}

			SobolSampler sampler( sampleIndex0, pixelSeed );

			// Generate subpaths ONCE at hero wavelength.  Single
			// subpath each (path-tree branching was excised in
			// 2026-05); companions recompute throughputNM on the
			// shared geometry (safe for non-dispersive materials;
			// dispersive paths already terminate secondaries via
			// HasDispersiveDeltaVertex).  Thread-local scratch —
			// persists capacity across spectral samples and pixel
			// samples to avoid per-call heap traffic.
			static thread_local std::vector<BDPTVertex> lightVerts;
			static thread_local std::vector<BDPTVertex> eyeVerts;
			static thread_local std::vector<uint32_t> lightSubpathStarts;
			static thread_local std::vector<uint32_t> eyeSubpathStarts;
			lightVerts.clear();
			eyeVerts.clear();
			// HWSS: pass &swl so the NM generator uses max-over-
			// wavelengths RR to avoid hero-driven firefly amplification.
			std::vector<MediumTransport::CollisionPhaseClosure> lightPhaseClosures;
			std::vector<MediumTransport::CollisionPhaseClosure> eyePhaseClosures;
			pIntegrator->GenerateLightSubpathNM( pScene, *pCaster, sampler, lightVerts, lightSubpathStarts, heroNM, rc.random, &swl, &lightPhaseClosures );
			pIntegrator->GenerateEyeSubpathNM( rc, cameraRay, ptOnScreen, pScene, *pCaster,
				sampler, eyeVerts, eyeSubpathStarts, heroNM, &swl, ss == 0 ? pAOV : 0, &eyePhaseClosures );
			if( eyeVerts.size() >= 2 && !eyeVerts[1].IsInfiniteLight() ) {
				anyHit = true;
			}

			// Debt 28: the point on the camera's entrance APERTURE that the
			// t==1 light-tracing connections land on.  Its own sampler stream
			// so it stays stratified across pixels.  A camera whose aperture
			// is a point (pinhole / fisheye / orthographic) consumes NOTHING
			// here -- see DrawApertureSample -- so those renders draw the same
			// dimensions they did before debt 28.  For a thin lens this is
			// what gives the splat layer the depth of field the eye layer has.
			const Point2 cameraLensSample =
				BDPTCameraUtilities::DrawApertureSample( camera, sampler,
					BDPTCameraUtilities::APERTURE_DEDICATED_STREAM );

				// The first hero bundle receives the same trace-time AOV capture
				// inside GenerateEyeSubpathNM.

			// DL-126 P1.  A null-BSDF continuation vertex (biospec_skin_
			// material / generic_human_tissue_material) gives
			// RecomputeSubpathThroughputNM no way to form a companion/hero
			// ratio, so it zeroes every companion from that vertex on --
			// wavelength-INDEPENDENT of which companion (the material's
			// GetBSDF() is null regardless of wavelength), unlike
			// dispersion, so one path-wide check suffices.  Terminate
			// secondaries exactly as the dispersive check does, so those
			// always-zero companions are excluded from the sample-count
			// denominator below instead of silently diluting the bundle
			// mean.
			//
			// DL-201: BOTH termination checks run BEFORE the hero block, not
			// after it.  They read only the two vertex arrays and the bundle's
			// own wavelengths -- every input already exists here, and the hero
			// block writes none of them, so hoisting them changes no value --
			// and the hero's own SPLAT deposit below needs `splatLaneScale`,
			// which is not final until the surviving-lane count is.
			if( BDPTIntegrator::HasNullBSDFContinuationVertex( lightVerts ) ||
				BDPTIntegrator::HasNullBSDFContinuationVertex( eyeVerts ) ||
				BDPTIntegrator::HasRandomWalkSSSEntryVertex( lightVerts ) ||	// DL-357
				BDPTIntegrator::HasRandomWalkSSSEntryVertex( eyeVerts ) )
			{
				swl.TerminateSecondary();
			}

			// Check for dispersive delta vertices in either subpath.
			// If any delta vertex has wavelength-dependent IOR,
			// companions cannot share the hero's geometric path.
			for( unsigned int w = 1; w < SampledWavelengths::N && !swl.SecondaryTerminated(); w++ )
			{
				if( BDPTIntegrator::HasDispersiveDeltaVertex( lightVerts, heroNM, swl.lambda[w] ) ||
					BDPTIntegrator::HasDispersiveDeltaVertex( eyeVerts, heroNM, swl.lambda[w] ) )
				{
					swl.TerminateSecondary();
					break;
				}
			}

			// DL-201.  `SplatFilm::Resolve` divides EVERY pixel by ONE global
			// scalar -- `GetSplatSampleScale()`, which is
			// `nSpectralSamples * SampledWavelengths::N` under HWSS -- i.e. it
			// assumes every bundle deposited all N of its lanes.  A bundle
			// whose companions were just terminated deposits only its hero, so
			// with no compensation it contributes one lane's worth of splat
			// energy where the denominator has reserved N, and a pixel reached
			// mostly through high-termination bundles darkens toward 1/N
			// relative to one reached by low-termination bundles.
			//
			// The per-pixel weight accumulator DL-201's own recipe proposed
			// CANNOT be the fix: a splat estimator's denominator must count
			// every lane that COULD have deposited at a pixel, not the ones
			// that did (a light subpath may land anywhere on the film), so a
			// weight summed AT DEPOSIT TIME turns the estimator into "mean over
			// contributing samples" and over-brightens every sparse splat
			// region by orders of magnitude.  `SplatPixel::weight` already
			// counts deposits for exactly this reason and is deliberately read
			// only as a nonzero flag; see `SplatFilm::Resolve`.
			//
			// Correcting at the SOURCE is both exact and strictly FINER-grained
			// than any per-pixel scheme: termination is a property of the
			// BUNDLE, and the spatial correlation the row is about (bundles
			// reaching one region terminate more often than those reaching
			// another) disappears exactly when each bundle is renormalized
			// before its energy is pooled at a pixel.  Scaling a bundle's
			// deposits by N/activeLanes IS "divide that bundle's splat energy
			// by the lanes it actually ran instead of by N" -- the same
			// per-bundle renormalization used for the non-splat path
			// below, applied at each splat deposit
			// (pooling would need the deposits deferred until the whole
			// spectral loop finished; per-bundle is the sample mean of
			// per-bundle estimates, which is if anything the cleaner
			// estimator).
			//
			// Exactly 1.0 whenever nothing terminated, so a render with no
			// dispersive / null-BSDF vertex is bit-identical -- as is every
			// non-HWSS spectral render and every Pel (RGB) render, neither of
			// which reaches this branch at all.
			const Scalar splatLaneScale =
				static_cast<Scalar>( SampledWavelengths::N ) /
				static_cast<Scalar>( swl.NumActive() );

			// Evaluate all strategies at hero wavelength.  Single
			// subpath each (no branching) — one EvaluateAllStrategiesNM
			// call.
			{
				Scalar heroValue = 0;
				if( !eyeVerts.empty() )
				{
					std::vector<BDPTIntegrator::ConnectionResultNM> heroResults =
						pIntegrator->EvaluateAllStrategiesNM( lightVerts, eyeVerts, pScene, *pCaster, camera, cameraLensSample, heroNM, &sampler );

					for( unsigned int r = 0; r < heroResults.size(); r++ ) {
						const BDPTIntegrator::ConnectionResultNM& cr = heroResults[r];
						if( !cr.valid ) continue;
						Scalar weighted = cr.contribution * cr.misWeight;
						{
							const Scalar clampVal = (cr.s == 1)
								? BDPTRasterizerBase::stabilityConfig.directClamp
								: BDPTRasterizerBase::stabilityConfig.indirectClamp;
							if( clampVal > 0 && fabs(weighted) > clampVal )
								weighted = (weighted > 0) ? clampVal : -clampVal;
						}
						if( cr.needsSplat && pSplatFilm ) {
							XYZPel splatXYZ( 0, 0, 0 );
							if( weighted > 0 && ColorUtils::XYZFromNM( splatXYZ, heroNM ) ) {
								splatXYZ = splatXYZ * weighted;
								const Scalar fx = cr.rasterPos.x;
								const Scalar fy = static_cast<Scalar>( filmH ) - cr.rasterPos.y;
								// DL-215: Use genuine matrix-only conversion (ColorUtils::XYZtoRec709RGBMatrixOnly).
								SplatContributionToFilm( fx, fy,
									ColorUtils::XYZtoRec709RGBMatrixOnly( splatXYZ ) * ( splatLaneScale * mYNormalization ),
									filmW, filmH );
							}
						} else {
							heroValue += weighted;
						}
					}
				}

				XYZPel heroXYZ( 0, 0, 0 );
				if( ColorUtils::XYZFromNM( heroXYZ, heroNM ) ) {
					bundleSum = bundleSum + heroXYZ * heroValue;
				}
			}

			// Evaluate companion wavelengths using stored subpaths
			for( unsigned int w = 1; w < SampledWavelengths::N; w++ )
			{
				if( swl.terminated[w] ) {
					// Dispersive-terminated companion: it cannot follow the
					// hero's refraction geometry, so it contributes nothing and
					// is EXCLUDED from the sample-count denominator -- matching
					// PixelBasedSpectralIntegratingRasterizer::TakeSingleSampleHWSS
					// (the PT reference, which guards both the sum and the count
					// with `if(!swl.terminated[i])`).  Counting a terminated
					// companion as a zero-contribution sample divided the bundle
					// mean by N instead of by the surviving count, biasing
					// through-glass pixels toward 0 -- the dispersion-specific
					// HWSS-BDPT deficit.
					continue;
				}

				const Scalar companionNM = swl.lambda[w];

				// Single eye + light subpath (no branching).  Copy into
				// thread-local scratch, recompute throughputNM at the
				// companion wavelength, evaluate strategies.  Capacity
				// persists across spectral samples for zero-alloc hot path.
				static thread_local std::vector<BDPTVertex> compEye;
				static thread_local std::vector<BDPTVertex> compLight;
				Scalar compValue = 0;
				if( !eyeVerts.empty() )
				{
					compEye.assign( eyeVerts.begin(), eyeVerts.end() );
					compLight.assign( lightVerts.begin(), lightVerts.end() );

					pIntegrator->RecomputeSubpathThroughputNM(
						compLight, true, heroNM, companionNM, pScene, *pCaster );
					pIntegrator->RecomputeSubpathThroughputNM(
						compEye, false, heroNM, companionNM, pScene, *pCaster );

					std::vector<BDPTIntegrator::ConnectionResultNM> compResults =
						pIntegrator->EvaluateAllStrategiesNM(
							compLight, compEye, pScene, *pCaster, camera, cameraLensSample, companionNM, &sampler );

					for( unsigned int r = 0; r < compResults.size(); r++ ) {
						const BDPTIntegrator::ConnectionResultNM& cr = compResults[r];
						if( !cr.valid ) continue;
						Scalar weighted = cr.contribution * cr.misWeight;
						{
							const Scalar clampVal = (cr.s == 1)
								? BDPTRasterizerBase::stabilityConfig.directClamp
								: BDPTRasterizerBase::stabilityConfig.indirectClamp;
							if( clampVal > 0 && fabs(weighted) > clampVal )
								weighted = (weighted > 0) ? clampVal : -clampVal;
						}
						if( cr.needsSplat && pSplatFilm ) {
							XYZPel splatXYZ( 0, 0, 0 );
							if( weighted > 0 && ColorUtils::XYZFromNM( splatXYZ, companionNM ) ) {
								splatXYZ = splatXYZ * weighted;
								const Scalar fx = cr.rasterPos.x;
								const Scalar fy = static_cast<Scalar>( filmH ) - cr.rasterPos.y;
								// DL-215: Use genuine matrix-only conversion (ColorUtils::XYZtoRec709RGBMatrixOnly).
								SplatContributionToFilm( fx, fy,
									ColorUtils::XYZtoRec709RGBMatrixOnly( splatXYZ ) * ( splatLaneScale * mYNormalization ),
									filmW, filmH );
							}
						} else {
							compValue += weighted;
						}
					}
				}

				XYZPel compXYZ( 0, 0, 0 );
				if( ColorUtils::XYZFromNM( compXYZ, companionNM ) ) {
					bundleSum = bundleSum + compXYZ * compValue;
				}
			}

			spectralSum = spectralSum + swl.BundleAverage(bundleSum);
		}

		if( pPrimaryHit ) *pPrimaryHit = anyHit;
		// Each bundle contributes its own lane mean, even when it is black.
		return nSpectralSamples ? spectralSum * (mYNormalization / Scalar(nSpectralSamples)) : spectralSum;
	}

	// Standard (non-HWSS) path: independent random wavelengths
	for( unsigned int ss = 0; ss < nSpectralSamples; ss++ )
	{
		// Sample a random wavelength
		const Scalar nm = num_wavelengths < 10000 ?
			(lambda_begin + int(rc.random.CanonicalRandom() * Scalar(num_wavelengths)) * wavelength_steps) :
			(lambda_begin + rc.random.CanonicalRandom() * lambda_diff);

		// Each (pixel sample, spectral sample) pair gets a unique Sobol index.
		// The combined index is computed from the raw pixelSampleIndex, then
		// Morton-remapped if ZSobol is active.  This ensures the Morton
		// encoding is applied to the final sample index and is not destroyed
		// by the multiplication with nSpectralSamples.
		const uint32_t combinedIndex = pixelSampleIndex * nSpectralSamples + ss;
		const uint32_t sampleIndex = useZSobol
			? ((mortonIndex << log2SPP) | combinedIndex)
			: combinedIndex;

		// Extract AOV only on the first wavelength sample
		bool sampleHit = false;
		const Scalar nmvalue = IntegratePixelNM( rc, ptOnScreen, pScene, camera, nm,
			sampleIndex, pixelSeed, (ss == 0) ? pAOV : 0,
			pPrimaryHit ? &sampleHit : nullptr );
		if( sampleHit ) anyHit = true;

		if( nmvalue > 0 ) {
			XYZPel thisNM( 0, 0, 0 );
			if( ColorUtils::XYZFromNM( thisNM, nm ) ) {
				thisNM = thisNM * nmvalue;
				spectralSum = spectralSum + thisNM;
			}
		}
	}

	if( pPrimaryHit ) *pPrimaryHit = anyHit;
	// MC normalization: (1/N) × (b-a)/k_y.  See HWSS branch above.
	return spectralSum * ( mYNormalization / Scalar(nSpectralSamples) );
}

//////////////////////////////////////////////////////////////////////
// IntegratePixel - Spectral pixel integration.
// Sample loop with pixel filtering, calls IntegratePixelSpectral
// per sample, accumulates XYZ.
//////////////////////////////////////////////////////////////////////

void BDPTSpectralRasterizer::IntegratePixel(
	const RuntimeContext& rc,
	const unsigned int x,
	const unsigned int y,
	const unsigned int height,
	const IScene& pScene,
	RISEColor& cret,
	const bool temporal_samples,
	const Scalar temporal_start,
	const Scalar temporal_exposure
	) const
{
	ISampling2D* const sampling = ActiveSampling();
	const ICamera* pCamera = pScene.GetCamera();
	if( !pCamera ) {
		return;
	}

	// Determine how many samples to take
	const bool bMultiSample = sampling && rc.UsesPixelSampling();
	const bool adaptive = adaptiveConfig.maxSamples > 0 && bMultiSample && rc.AllowsAdaptiveSampling();
	const unsigned int batchSize = bMultiSample ? sampling->GetNumSamples() : 1;
	const unsigned int maxSamples = adaptive ? adaptiveConfig.maxSamples : batchSize;

	ProgressiveFilm* pProgFilm = rc.pProgressiveFilm;
	if( pProgFilm ) {
		ProgressivePixel& px = pProgFilm->Get( x, y );
		if( px.converged ) {
			if( adaptive && adaptiveConfig.showMap && adaptiveConfig.maxSamples > 0 ) {
				// Heatmap mode: a converged pixel's sample count is
				// authoritative — render its position on the
				// max-samples ramp rather than the beauty estimate.
				const Scalar t = Scalar( px.sampleIndex ) / Scalar( adaptiveConfig.maxSamples );
				cret = RISEColor( RISEPel( t, t, t ), 1.0 );
			} else if( px.alphaSum > 0 ) {
				// px.colorSum is XYZPel; defer XYZ->ROMM RGB to here.
				const XYZPel avgXYZ = px.colorSum * (1.0/px.alphaSum);
				cret = RISEColor( RISEPel( avgXYZ ), px.alphaSum / px.weightSum );
			} else {
				cret = RISEColor( RISEPel( 0, 0, 0 ), 0.0 );
			}
			return;
		}
	}

	// Derive a per-pixel seed for Owen scrambling.
	// ZSobol (blue-noise): seed from Morton index.
	// If the Morton-shifted index would overflow uint32_t, fall back
	// to standard Sobol (white-noise) for this pixel.
	uint32_t pixelSeed;
	uint32_t mortonIndex = 0;
	uint32_t log2SPP = 0;
	if( useZSobol &&
		MortonCode::CanEncode2D( static_cast<uint32_t>(x), static_cast<uint32_t>(y) ) )
	{
		const uint32_t mi = MortonCode::Morton2D(
			static_cast<uint32_t>(x), static_cast<uint32_t>(y) );
		// The effective per-pixel sample count includes both pixel
		// samples and spectral samples, since IntegratePixelSpectral
		// derives Sobol indices as (pixelSampleIndex * nSpectralSamples + ss).
		const uint32_t zSobolPixelSPP = rc.totalProgressiveSPP > 0 ? rc.totalProgressiveSPP : maxSamples;
		const uint32_t l2 = MortonCode::Log2Int( MortonCode::RoundUpPow2(
			zSobolPixelSPP * nSpectralSamples ) );
		// Check overflow: if the Morton-shifted index exceeds uint32_t,
		// fall back to standard Sobol (mortonIndex=0, log2SPP=0 gives
		// the identity mapping).
		if( l2 < 32 &&
			(uint64_t(mi) << l2) < (uint64_t(1) << 32) )
		{
			mortonIndex = mi;
			log2SPP = l2;
			pixelSeed = SobolSequence::HashCombine( mortonIndex, 0u );
		} else {
			pixelSeed = SobolSequence::HashCombine(
				static_cast<uint32_t>(x), static_cast<uint32_t>(y) );
		}
	} else {
		pixelSeed = SobolSequence::HashCombine(
			static_cast<uint32_t>(x), static_cast<uint32_t>(y) );
	}
	pixelSeed = TemporalSampleSeed( pixelSeed, rc.sampleSeedSalt );

	// PBRT-v4 RGBFilm-style accumulator: XYZ throughout, deferred
	// XYZ->ROMM RGB conversion at the per-pixel resolve below.
	XYZPel colAccrued( 0, 0, 0 );
	Scalar weights = 0;
	Scalar alphas = 0;
	BeautyMoments moments;

	uint32_t pixelSampleIndex = 0;
	bool converged = false;

	if( pProgFilm ) {
		ProgressivePixel& px = pProgFilm->Get( x, y );
		colAccrued = px.colorSum;
		weights = px.weightSum;
		alphas = px.alphaSum;
		moments = px.beautyMoments;
		pixelSampleIndex = px.sampleIndex;
	}

	const uint32_t passStartSampleIndex = pixelSampleIndex;
	const uint32_t targetSamples = pProgFilm && rc.totalProgressiveSPP > 0
		? rc.totalProgressiveSPP
		: maxSamples;
	uint32_t passEndIndex = targetSamples;
	if( pProgFilm ) {
		const uint64_t desiredEnd = static_cast<uint64_t>( pixelSampleIndex ) + static_cast<uint64_t>( batchSize );
		passEndIndex = desiredEnd < targetSamples ? static_cast<uint32_t>( desiredEnd ) : targetSamples;
	}

	while( pixelSampleIndex < passEndIndex && !converged )
	{
		ISampling2D::SamplesList2D samples;
		if( bMultiSample ) {
			sampling->GenerateSamplePoints( rc.random, samples );
		} else {
			samples.push_back( Point2( 0, 0 ) );
		}

		ISampling2D::SamplesList2D::const_iterator m, n;
		for( m=samples.begin(), n=samples.end(); m!=n && pixelSampleIndex<passEndIndex; m++, pixelSampleIndex++ )
		{
			Point2 ptOnScreen;
			Scalar weight = 1.0;

			// Uniform sub-pixel jitter for eye-subpath samples.
			// See BDPTPelRasterizer::IntegratePixel for the full
			// rationale — short version: filter.warp here double-filters
			// against SplatFilm::SplatFiltered and blurs the result
			// with wide-support kernels (gaussian/mitchell).
			if( bMultiSample ) {
				ptOnScreen = RasterConvention::PixelToScreen( x, y, height, (*m).x, (*m).y );
			} else {
				ptOnScreen = RasterConvention::PixelCentreToScreen( x, y, height );
			}
			weights += weight;

			if( temporal_samples && !pScene.FireTemporalHold() ) {
				AnimateSceneToSampleTime( pScene, temporal_start + (rc.random.CanonicalRandom()*temporal_exposure) );
			}

			// The Morton remapping is done inside IntegratePixelSpectral per
			// spectral sample, so pass the raw pixelSampleIndex here.

			PixelAOV aov;
			bool primaryHit = false;
			const bool transparentBg = GetTransparentBackground();
			XYZPel sampleXYZ = IntegratePixelSpectral( rc, ptOnScreen, pScene, *pCamera,
				pixelSampleIndex, pixelSeed, mortonIndex, log2SPP, pAOVBuffers ? &aov : 0,
				transparentBg ? &primaryHit : nullptr );
			const Scalar sampleAlpha = ( transparentBg && !primaryHit ) ? Scalar( 0.0 ) : Scalar( 1.0 );
			if( sampleAlpha == Scalar( 0.0 ) ) {
				sampleXYZ = XYZPel( 0, 0, 0 );
			}
			if( pAOVBuffers ) {
				if( aov.valid ) {
					pAOVBuffers->AccumulateAlbedo( x, y, aov.albedo, weight );
					pAOVBuffers->AccumulateNormal( x, y, aov.normal, weight );
				}
				if( aov.primaryDepthCaptured ) {
					pAOVBuffers->AccumulateDepth( x, y, aov.depth, weight );
					pAOVBuffers->MarkGuidesExamined();
				}
			}
			// Defer XYZ -> ROMM RGB to per-pixel resolve.  FilteredFilm
			// now accumulates XYZ; no per-sample chromaticity clip.

			// Approach C: cross-pixel filter-weighted splat — see
			// BDPTPelRasterizer::IntegratePixel for the rationale.
			if( pFilteredFilm ) {
				pFilteredFilm->Splat(
					ptOnScreen.x,
					static_cast<Scalar>(height) - ptOnScreen.y,
					sampleXYZ,
					*pPixelFilter,
					sampleAlpha );
			}

			colAccrued = colAccrued + sampleXYZ * weight;
			alphas += sampleAlpha * weight;

			// Compensated moment update on CIE photometric luminance (XYZ.Y) of the
			// non-splat contribution.  Gated on `adaptive` only — see
			// BDPTPelRasterizer::IntegratePixel for the rationale: in
			// progressive multi-pass mode WITHOUT adaptive, firing
			// convergence-based termination on 32-sample empirical
			// variance freezes "lucky-low" realizations while firefly
			// pixels regress to truth, biasing the image dark.
			if( adaptive ) {
				const Scalar lum = sampleXYZ.Y;
				moments.Add( lum );
			}
		}

		// Check convergence after enough cumulative samples
		if( adaptive && moments.IsConverged( (adaptiveConfig.maxSamples > 0 ? adaptiveConfig.threshold : 0.01), NEARZERO ) ) {
			converged = true;
		}

		// For non-adaptive single-pass, the single batch covers everything
		if( !bMultiSample && !pProgFilm ) {
			break;
		}
	}

	if( pAOVBuffers && alphas > 0 && !pProgFilm ) {
		pAOVBuffers->Normalize( x, y, 1.0 / alphas );
	}

	if( pProgFilm ) {
		ProgressivePixel& px = pProgFilm->Get( x, y );
		px.colorSum = colAccrued;
		px.weightSum = weights;
		px.alphaSum = alphas;
		px.beautyMoments = moments;
		px.sampleIndex = pixelSampleIndex;
		px.converged = converged;
	}

	// Track total completed samples for splat film (`t == 1`) normalization
	// unconditionally across adaptive and non-adaptive passes so progressive
	// previews and mid-render cancellations normalize by completed samples.
	AddAdaptiveSamples( pixelSampleIndex - passStartSampleIndex );

	if( adaptive && adaptiveConfig.showMap ) {
		const Scalar t = Scalar(pixelSampleIndex) / Scalar(targetSamples);
		cret = RISEColor( RISEPel(t, t, t), 1.0 );
	} else if( alphas > 0 ) {
		// Single XYZ -> ROMM RGB conversion at resolve.
		const XYZPel avgXYZ = colAccrued * (1.0 / alphas);
		cret = RISEColor( RISEPel( avgXYZ ), alphas / weights );
	} else {
		cret = RISEColor( RISEPel( 0, 0, 0 ), 0.0 );
	}
}
