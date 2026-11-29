//////////////////////////////////////////////////////////////////////
//
//  BDPTRasterizerBase.cpp - Implementation of the BDPT rasterizer
//    base class.
//
//  RENDERING PIPELINE:
//    1. Create a SplatFilm the same size as the output image.
//    2. Run the standard pixel-based render loop (multi-threaded,
//       block-based).  Each pixel calls IntegratePixel(), which
//       generates subpaths and evaluates all (s,t) strategies.
//       - Strategies with t>=2 contribute directly to the pixel.
//       - Strategies with t==1 (needsSplat=true) are accumulated
//         into the SplatFilm at the projected raster position.
//    3. After all pixels are rendered, resolve the SplatFilm:
//       divide accumulated splats by the total sample count
//       and add them to the primary image.
//    4. Output the final composited image.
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
#include "../Utilities/RenderParallelScope.h"
#include "../Utilities/FiniteMath.h"
#include "BDPTRasterizerBase.h"
#include "../Lights/LightSampler.h"
#include "../RasterImages/RasterImage.h"
#include "BlockRasterizeSequence.h"
#include "MortonRasterizeSequence.h"
#include "RasterizeDispatchers.h"
#include "ThreadLocalSplatBuffer.h"
#include "../Utilities/ThreadPool.h"
#include "AdaptiveTileSizer.h"
#include "PreviewScheduler.h"
#include "../Utilities/Profiling.h"
#include "AOVBuffers.h"
#include "OIDNDenoiser.h"
#include "ProgressiveFilm.h"
#include "FrameStore.h"  // L6e-1.1 — FrameStoreBulkBracket RAII guard
#include "FilteredFilm.h"
#include "../RISE_API.h"
#include "../Managers/ObjectManager.h"
#include <cstring>

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	// Müller 2017 §5 variance-aware-style combine support (always compiled
	// because the final-blend call site sits outside the OpenPGL #ifdef).
	// The accumulator stores Σ(scale_k · src_k); the finalize step blends
	// the accumulator with the final-pass image and divides by total
	// weight.

	inline void AccumulateScaledImageRGB(
		IRasterImage& accum,
		const IRasterImage& src,
		const Scalar scale
		)
	{
		const unsigned int w = src.GetWidth();
		const unsigned int h = src.GetHeight();
		for( unsigned int y = 0; y < h; y++ ) {
			for( unsigned int x = 0; x < w; x++ ) {
				RISEColor a = accum.GetPEL( x, y );
				const RISEColor s = src.GetPEL( x, y );
				a.base[0] += scale * s.base[0];
				a.base[1] += scale * s.base[1];
				a.base[2] += scale * s.base[2];
				accum.SetPEL( x, y, a );
			}
		}
	}

	inline void FinalizeVarianceAwareCombine(
		IRasterImage& imageInOut,
		const IRasterImage& accum,
		const Scalar accumWeight,
		const Scalar finalWeight,
		const Rect* region
		)
	{
		const Scalar totalWeight = accumWeight + finalWeight;
		if( totalWeight <= NEARZERO ) {
			return;
		}
		const Scalar invTotal = static_cast<Scalar>( 1.0 ) / totalWeight;
		const unsigned int w = imageInOut.GetWidth();
		const unsigned int h = imageInOut.GetHeight();
		if( w == 0 || h == 0 ) return;
		unsigned int startX = 0, startY = 0, endX = w - 1, endY = h - 1;
		if( region ) {
			if( region->left > region->right || region->top > region->bottom ||
				region->left >= w || region->top >= h ) return;
			startX = region->left;
			startY = region->top;
			endX = r_min( region->right, w - 1 );
			endY = r_min( region->bottom, h - 1 );
		}
		for( unsigned int y = startY; y <= endY; y++ ) {
			for( unsigned int x = startX; x <= endX; x++ ) {
				const RISEColor accumPixel = accum.GetPEL( x, y );
				RISEColor finalPixel = imageInOut.GetPEL( x, y );
				finalPixel.base[0] = ( accumPixel.base[0] + finalWeight * finalPixel.base[0] ) * invTotal;
				finalPixel.base[1] = ( accumPixel.base[1] + finalWeight * finalPixel.base[1] ) * invTotal;
				finalPixel.base[2] = ( accumPixel.base[2] + finalWeight * finalPixel.base[2] ) * invTotal;
				imageInOut.SetPEL( x, y, finalPixel );
			}
		}
	}
}

#ifdef RISE_ENABLE_OPENPGL
namespace
{
	inline void CopyRasterImage(
		IRasterImage& dest,
		const IRasterImage& src
		)
	{
		const unsigned int w = src.GetWidth();
		const unsigned int h = src.GetHeight();
		for( unsigned int y = 0; y < h; y++ ) {
			for( unsigned int x = 0; x < w; x++ ) {
				dest.SetPEL( x, y, src.GetPEL( x, y ) );
			}
		}
	}

	inline Scalar ComputeCoarseImageDeltaRMSE(
		const IRasterImage& a,
		const IRasterImage& b,
		const unsigned int coarseResolution,
		const Rect* region
		)
	{
		const unsigned int w = a.GetWidth();
		const unsigned int h = a.GetHeight();
		if( w == 0 || h == 0 ) {
			return 0;
		}
		unsigned int startX = 0, startY = 0, endX = w - 1, endY = h - 1;
		if( region ) {
			if( region->left > region->right || region->top > region->bottom ||
				region->left >= w || region->top >= h ) return 0;
			startX = region->left;
			startY = region->top;
			endX = r_min( region->right, w - 1 );
			endY = r_min( region->bottom, h - 1 );
		}
		const unsigned int regionWidth = endX - startX + 1;
		const unsigned int regionHeight = endY - startY + 1;

		const unsigned int binsX = r_min( coarseResolution, regionWidth );
		const unsigned int binsY = r_min( coarseResolution, regionHeight );

		Scalar error = 0;
		size_t samples = 0;
		for( unsigned int by = 0; by < binsY; by++ )
		{
			const unsigned int y0 = startY + (by * regionHeight) / binsY;
			const unsigned int y1 = startY + ((by + 1) * regionHeight) / binsY;

			for( unsigned int bx = 0; bx < binsX; bx++ )
			{
				const unsigned int x0 = startX + (bx * regionWidth) / binsX;
				const unsigned int x1 = startX + ((bx + 1) * regionWidth) / binsX;

				Scalar accumA[3] = { 0, 0, 0 };
				Scalar accumB[3] = { 0, 0, 0 };
				size_t pixelCount = 0;

				for( unsigned int y = y0; y < y1; y++ ) {
					for( unsigned int x = x0; x < x1; x++ ) {
						const RISEColor colorA = a.GetPEL( x, y );
						const RISEColor colorB = b.GetPEL( x, y );
						accumA[0] += colorA.base[0];
						accumA[1] += colorA.base[1];
						accumA[2] += colorA.base[2];
						accumB[0] += colorB.base[0];
						accumB[1] += colorB.base[1];
						accumB[2] += colorB.base[2];
						pixelCount++;
					}
				}

				if( pixelCount == 0 ) {
					continue;
				}

				for( unsigned int c = 0; c < 3; c++ )
				{
					const Scalar avgA = accumA[c] / static_cast<Scalar>( pixelCount );
					const Scalar avgB = accumB[c] / static_cast<Scalar>( pixelCount );
					const Scalar diff = avgA - avgB;
					error += diff * diff;
					samples++;
				}
			}
		}

		return samples > 0 ?
			std::sqrt( error / static_cast<Scalar>( samples ) ) :
			0;
	}

	inline bool IsFiniteBoundingBox( const BoundingBox& bbox )
	{
		return
			RISE::IsFiniteDouble( bbox.ll.x ) && RISE::IsFiniteDouble( bbox.ll.y ) && RISE::IsFiniteDouble( bbox.ll.z ) &&
			RISE::IsFiniteDouble( bbox.ur.x ) && RISE::IsFiniteDouble( bbox.ur.y ) && RISE::IsFiniteDouble( bbox.ur.z ) &&
			bbox.ll.x <= bbox.ur.x &&
			bbox.ll.y <= bbox.ur.y &&
			bbox.ll.z <= bbox.ur.z;
	}

	class SceneBoundsEnumerator :
		public IEnumCallback<IObject>
	{
	public:
		BoundingBox bounds;
		bool hasBounds;

		SceneBoundsEnumerator() :
			bounds(
				Point3( RISE_INFINITY, RISE_INFINITY, RISE_INFINITY ),
				Point3( -RISE_INFINITY, -RISE_INFINITY, -RISE_INFINITY ) ),
			hasBounds( false )
		{
		}

		virtual bool operator() ( const IObject& object )
		{
			const BoundingBox bbox = object.getBoundingBox();
			if( IsFiniteBoundingBox( bbox ) ) {
				if( hasBounds ) {
					bounds.Include( bbox );
				} else {
					bounds = bbox;
					hasBounds = true;
				}
			}
			return true;
		}
	};

	inline void ComputeGuidingSceneBounds(
		const IScene& scene,
		Point3& boundsMin,
		Point3& boundsMax
		)
	{
		SceneBoundsEnumerator enumerator;
		if( scene.GetObjects() ) {
			scene.GetObjects()->EnumerateObjects( enumerator );
		}

		if( enumerator.hasBounds ) {
			enumerator.bounds.SanityCheck();
			enumerator.bounds.EnsureBoxHasVolume();
			boundsMin = enumerator.bounds.ll;
			boundsMax = enumerator.bounds.ur;
		} else {
			boundsMin = Point3( -1e4, -1e4, -1e4 );
			boundsMax = Point3( 1e4, 1e4, 1e4 );
		}
	}
}
#endif

BDPTRasterizerBase::BDPTRasterizerBase(
	IRayCaster* pCaster_,
	unsigned int maxEyeDepth,
	unsigned int maxLightDepth,
	const PathGuidingConfig& guidingCfg,
	const StabilityConfig& stabilityCfg,
	RISE::Implementation::FrameStore* frameStore
	) :
  PixelBasedRasterizerHelper( pCaster_ ),
  BidirectionalRasterizerBase( pCaster_, stabilityCfg ),
  pIntegrator( 0 )
#ifdef RISE_ENABLE_OPENPGL
  ,pGuidingField( 0 )
  ,pLightGuidingField( 0 )
  ,pCompletePathGuide( 0 )
  ,guidingAlphaScale( 1.0 )
#endif
  ,guidingConfig( guidingCfg )
{
	pIntegrator = new BDPTIntegrator( maxEyeDepth, maxLightDepth, stabilityCfg );
}

BDPTRasterizerBase::~BDPTRasterizerBase()
{
	safe_release( pIntegrator );
#ifdef RISE_ENABLE_OPENPGL
	safe_release( pGuidingField );
	safe_release( pLightGuidingField );
	safe_release( pCompletePathGuide );
#endif
	// pSplatFilm and pScratchImage are released by the
	// BidirectionalRasterizerBase destructor.
}

void BDPTRasterizerBase::PreRenderSetup( const IScene& pScene, const Rect* pRect ) const
{
	PixelBasedRasterizerHelper::PreRenderSetup( pScene, pRect );

	const IFilm* pFilm = pScene.GetFilm();
	if( !pFilm ) {
		return;
	}
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();
	ConfigureSplatRegion( pRect, width, height );
	// Composition scratch for per-block previews.  Prepared here,
	// single-threaded, BEFORE any worker pass (path-guiding training
	// dispatches blocks right after this, and every animation frame runs
	// PreRenderSetup); GetIntermediateOutputImage never allocates.
	EnsureCompositionScratch( width, height );

	// Share the RayCaster's prepared LightSampler with the integrator.
	pIntegrator->SetLightSampler( pCaster ? pCaster->GetLightSampler() : 0 );

	// Fresh splat film for the s<=1 / t==1 strategies.  Per animation
	// frame this also discards the previous frame's splats (the Flush*
	// overrides in BidirectionalRasterizerBase composite them).
	// DL-462: the second field of an interlaced frame keeps the film and
	// the counter -- both fields' splats compose in the frame's single
	// flush, divided by the full frame's sample count.
	// (Same film dimensions by construction: both fields share one image.)
	const bool continuing = mContinuingInterlacedFrame && pSplatFilm;
	if( !continuing ) {
		safe_release( pSplatFilm );
		pSplatFilm = new SplatFilm( width, height );

		// Reset adaptive sample counter for this render / frame.
		mTotalAdaptiveSamples.store( 0, std::memory_order_relaxed );
	}

	// Total sample count for splat film resolve/unresolve.  Must be set
	// before any blocks render so the progressive hooks work.
	mSplatTotalSamples = 1.0;
	if( ActiveSampling() ) {
		mSplatTotalSamples = static_cast<Scalar>( ActiveSampling()->GetNumSamples() );
	}
	mSplatTotalSamples *= GetSplatSampleScale();
}

bool BDPTRasterizerBase::ValidateSceneForRasterizer( const IScene& pScene ) const
{
	if( const ObjectManager* pObjMgr = dynamic_cast<const ObjectManager*>( pScene.GetObjects() ) ) {
		std::string offender;
		const unsigned int pdMask = pObjMgr->ComputeScenePathDependence( &offender );
		if( pdMask != 0u ) {
			GlobalLog()->PrintEx( eLog_Error,
				"BDPTRasterizerBase:: Refusing scene with non-physical path/view-dependent inputs or "
				"spatially varying subsurface mix weights (first object '%s', mask=0x%x). "
				"Use pathtracing_pel_rasterizer or pathtracing_spectral_rasterizer.",
				offender.c_str(), pdMask );
			return false;
		}
		if( pObjMgr->SceneHasHyLIoSMaterial( &offender ) ) {
			GlobalLog()->PrintEx( eLog_Error,
				"BDPTRasterizerBase:: Refusing scene containing HyLIoS hyperspectral skin material "
				"(first object '%s'). Use pathtracing_spectral_rasterizer or pathtracing_pel_rasterizer.",
				offender.c_str() );
			return false;
		}
	}
	return true;
}

void BDPTRasterizerBase::RasterizeScene(
	const IScene& pScene,
	const Rect* pRect,
	IRasterizeSequence* pRasterSequence
	) const
{
	// Completion tracking (IFireRasterizerState::LastRenderCompleted), as in
	// PixelBasedRasterizerHelper::RasterizeScene: this override bypasses that
	// entry, so without its own tracking a cancelled earlier render (e.g. an
	// animation frame) left the flag false and Job refused every later still
	// or region render on this rasterizer.
	mLastRenderCompleted.store(false,std::memory_order_release);
	bool renderCompleted = true;
	FireOutputTopologyLease fireOutputTopologyLease(
		*this,pScene,FireRenderPreflightAuthorization::Render);
	// Snapshot the active camera once at entry; structural camera
	// changes (Add/Remove/SetActive) are required to serialize
	// against rendering — see IScenePriv.h.
	const ICamera* pCam = pScene.GetCamera();
	if( !pCam ) {
		GlobalLog()->PrintSourceError( "BDPTRasterizerBase::RasterizeScene:: Scene contains no camera!", __FILE__, __LINE__ );
		return;
	}
	// This specialized BDPT override bypasses PixelBasedRasterizerHelper's
	// render entry. Apply the same failure rule here: exceptions release all
	// member AOV planes, while the successful tail may retain only the
	// documented OIDN cache.
	AOVBufferUnwindGuard aovUnwindGuard( pAOVBuffers );
	// Filtered film and every preview composition scratch (including the
	// bidirectional splat-composition scratch) are render-scoped: released
	// here on success, cancel and unwind, after all workers have joined.
	RasterizerScopeExit renderScratch( [this]() {
		ReleaseRenderScopedPreviewResources();
	} );
	RasterizerScopeExit renderProgress( [this, base=mProgressBase, weight=mProgressWeight, total=mProgressTotal]() {
		mProgressBase = base;
		mProgressWeight = weight;
		mProgressTotal = total;
	} );

#ifdef RISE_ENABLE_OIDN
	// Stamp render-start wall clock for duration telemetry.
	// Auto quality uses configured work (DL-360), never this timer.
	BeginRenderTimer();
#endif

	// Acquire scene dimensions from the active Film.  As of the
	// 2026-05 Camera/Film/Output split, resolution lives on the Film
	// (queried here), not the camera.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();

	// Training can cast probe rays to estimate incident radiance,
	// so the ray caster needs the scene attached before training starts.
	// AttachScene also creates and Prepare()s the unified LightSampler.
	pCaster->AttachScene( &pScene );
	pScene.GetObjects()->PrepareForRendering();

	if( !ValidateSceneForRasterizer( pScene ) ) {
		return;
	}

	// Per-render setup shared with every animation frame (DL-458):
	// light sampler -> integrator, fresh splat film, splat region,
	// adaptive counter, splat sample divisor.  See PreRenderSetup below.
	PreRenderSetup( pScene, pRect );

	PrepareAOVBuffers_( width, height );

#ifdef RISE_ENABLE_OPENPGL
	// Path guiding: training phase
	safe_release( pGuidingField );
	safe_release( pLightGuidingField );
	safe_release( pCompletePathGuide );
	pIntegrator->SetCompletePathGuide( 0, false, 0 );
	guidingAlphaScale = 1.0;

	// Müller 2017 §5 combine: accumulate every training-iteration's
	// rendered pixels weighted by SPP, then blend with the final-render
	// image at its sample-count weight.  Declared outside the OpenPGL
	// #ifdef so the final-blend call site below stays valid in PGL-
	// disabled builds (where the pointer simply stays null and nothing
	// happens).
	IRasterImage* pCombineAccum = 0;
	RasterizerScopeExit pCombineAccumOwner( [&]() {
		safe_release( pCombineAccum );
	} );
	Scalar combineAccumWeight = 0;

	if( guidingConfig.enabled )
	{
		Point3 boundsMin;
		Point3 boundsMax;
		ComputeGuidingSceneBounds( pScene, boundsMin, boundsMax );

		pGuidingField = new PathGuidingField( guidingConfig, boundsMin, boundsMax );

		// Separate field for light subpath guiding (Option B).
		// Avoids conflicting eye/light distributions in the same
		// spatial cells (e.g. floor positions where eye training
		// learns "look up toward ceiling light" but light training
		// learns "scatter through glass sphere").
		if( guidingConfig.maxLightGuidingDepth > 0 )
		{
			pLightGuidingField = new PathGuidingField( guidingConfig, boundsMin, boundsMax );
		}

		if( guidingConfig.completePathGuiding )
		{
			pCompletePathGuide = new CompletePathGuide(
				boundsMin,
				boundsMax,
				pIntegrator->GetMaxLightDepth(),
				pIntegrator->GetMaxEyeDepth() );

			GlobalLog()->PrintEx( eLog_Event,
				"CompletePathGuide:: Enabled for BDPT training (maxLightDepth=%u, maxEyeDepth=%u)",
				pIntegrator->GetMaxLightDepth(),
				pIntegrator->GetMaxEyeDepth() );
		}

		// Set the guiding field on the integrator.  Iteration 0 uses
		// alpha=0 (pure BSDF sampling) when warmupIterations > 0 — the
		// first iter still feeds the field with samples but produces
		// pixels that are statistically equivalent to unguided BDPT,
		// so they're safe to keep in the final image when combine/online
		// is on.  See PathGuidingConfig::warmupIterations.
		const Scalar effectiveAlphaIter0 = ( guidingConfig.warmupIterations > 0 ) ?
			static_cast<Scalar>( 0 ) :
			guidingConfig.alpha * guidingAlphaScale;
		pIntegrator->SetGuidingField(
			pGuidingField,
			pLightGuidingField,
			effectiveAlphaIter0,
			guidingConfig.maxGuidingDepth,
			guidingConfig.maxLightGuidingDepth,
			guidingConfig.samplingType,
			guidingConfig.risCandidates );
		pIntegrator->SetCompletePathGuide( pCompletePathGuide, false, 0 );

				const unsigned int bootstrapTrainingSPP = 1;
				unsigned int currentTrainingSPP = bootstrapTrainingSPP;
				Scalar previousPositiveSampleDensity = 0;
				Scalar previousIndirectEnergyDensity = 0;
				unsigned int lowGainPasses = 0;
				IRasterImage* pPreviousTrainingImage = 0;
				RasterizerScopeExit pPreviousTrainingImageOwner( [&]() {
					safe_release( pPreviousTrainingImage );
				} );

				if( guidingConfig.combineTrainingIterations ) {
					pCombineAccum = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
				}

				static const unsigned int kTrainingConvergenceGridResolution = 32;
				static const Scalar kTrainingConvergenceDeltaThreshold = 0.01;
				static const Scalar kTrainingConvergenceSampleGainThreshold = 0.05;
				static const Scalar kStrategySelectionMinTopBucketShare = 0.05;
				static const Scalar kStrategySelectionMinTopTechniqueShare = 0.85;

		// Run training iterations
			for( unsigned int trainIter = 0; trainIter < guidingConfig.trainingIterations; trainIter++ )
			{
				// Each temporary training image has its own splat film and sample
				// divisor. Adaptive counters from prior iterations must not dilute
				// this iteration's resolve.
				mTotalAdaptiveSamples.store( 0, std::memory_order_relaxed );
				pIntegrator->ResetGuidingTrainingStats();
				pGuidingField->BeginTrainingIteration();
				if( pLightGuidingField ) {
					pLightGuidingField->BeginTrainingIteration();
				}
				if( pCompletePathGuide ) {
					pCompletePathGuide->BeginIteration();
				}

			// Use a temporary low-spp sampling object for training
			ISampling2D* pTrainSampling = 0;
			RasterizerScopeExit trainingSamplingOwner( [&]() {
				safe_release( pTrainSampling );
			} );
			RISE_API_CreateUniformSampling2D( &pTrainSampling, 1.0, 1.0 );
			if( pTrainSampling ) {
				pTrainSampling->SetNumSamples( currentTrainingSPP );
			}

			ScopedActiveSampling samplingOverride( *this, pTrainSampling );

			// Create a temporary image for training (results are discarded)
			IRasterImage* pTrainImage = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
			RasterizerScopeExit pTrainImageOwner( [&]() {
				safe_release( pTrainImage );
			} );

			// Create a temporary splat film for training
			SplatFilm* pTrainSplat = new SplatFilm( width, height );
			RasterizerScopeExit pTrainSplatOwner( [&]() {
				safe_release( pTrainSplat );
			} );
			SplatFilm* pSavedSplat = pSplatFilm;
			RasterizerScopeExit restoreSplat( [this, pSavedSplat, total=mSplatTotalSamples]() {
				pSplatFilm = pSavedSplat;
				mSplatTotalSamples = total;
			} );
			pSplatFilm = pTrainSplat;
			mSplatTotalSamples = static_cast<Scalar>( currentTrainingSPP ) * GetSplatSampleScale();

			if( pProgressFunc ) {
				char title[128];
				snprintf( title, sizeof(title), "Path Guiding Training [%u/%u]: ", trainIter+1, guidingConfig.trainingIterations );
				pProgressFunc->SetTitle( title );
			}

			{
				const unsigned int trainTileEdge = ComputeTileSize(
					pTrainImage->GetWidth(), pTrainImage->GetHeight(),
					static_cast<unsigned int>( HowManyThreadsToSpawn() ),
					8, 8, 64 );
				MortonRasterizeSequence* pTrainBlocks = new MortonRasterizeSequence( trainTileEdge );
				RasterizerScopeExit pTrainBlocksOwner( [&]() {
					safe_release( pTrainBlocks );
				} );
				RasterizeBlocksForPass(
					RuntimeContext::PASS_PATHGUIDING,
					pScene,
					*pTrainImage,
					pRect,
					*pTrainBlocks );
				safe_release( pTrainBlocks );
			}

				pTrainSplat->Resolve(
					*pTrainImage,
					GetEffectiveSplatSPP( width, height ),
					ActiveSplatRegion() );

				// Müller 2017 §5 combine: every training iteration's
				// rendered pixels are added to the final image weighted
				// by sample count.  Uniform-by-N is mathematically the
				// "treat all samples equally" estimator — equivalent to
				// what fully-online training would naturally produce.
				// Tried inverse-MSE weighting (w_k = N_k / MSE) as a
				// per-iteration variance proxy, but scalar MSE-vs-prev
				// scales differently from true per-sample variance and
				// gave inconsistent results across SPP regimes (small
				// 16-SPP win, 64-SPP regression).  Proper inverse-
				// variance weighting needs per-pixel Welford state during
				// rendering, which is bigger surgery; meanwhile uniform-N
				// is robust: ~no-op at 16 final SPP (where field non-
				// determinism dominates), measurable −10% mean σ² at
				// 64 final SPP on bdpt_jewel_vault, RMSE unchanged.
				if( pCombineAccum ) {
					AccumulateScaledImageRGB(
						*pCombineAccum,
						*pTrainImage,
						static_cast<Scalar>( currentTrainingSPP ) );
					combineAccumWeight +=
						static_cast<Scalar>( currentTrainingSPP );
				}

				Scalar coarseImageDelta = 0;
				if( pPreviousTrainingImage )
				{
					coarseImageDelta = ComputeCoarseImageDeltaRMSE(
						*pPreviousTrainingImage,
						*pTrainImage,
						kTrainingConvergenceGridResolution,
						pRect );

					GlobalLog()->PrintEx( eLog_Info,
						"PathGuidingField:: BDPT training iteration %u coarse image delta %.6f (%ux%u RMSE)",
						trainIter + 1,
						coarseImageDelta,
						kTrainingConvergenceGridResolution,
						kTrainingConvergenceGridResolution );
				}
				else
				{
					pPreviousTrainingImage = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
				}

				if( pPreviousTrainingImage ) {
					CopyRasterImage( *pPreviousTrainingImage, *pTrainImage );
				}

			// Restore state
			restoreSplat.Run();
			safe_release( pTrainSplat );
			safe_release( pTrainImage );
			samplingOverride.Restore();
			safe_release( pTrainSampling );

			pGuidingField->EndTrainingIteration();
			if( pLightGuidingField ) {
				pLightGuidingField->EndTrainingIteration();
			}
			if( pCompletePathGuide ) {
				pCompletePathGuide->EndIteration();
			}

			const Scalar cameraSamples =
				static_cast<Scalar>( RegionalPixelCount( width, height, pRect ) ) *
				static_cast<Scalar>( currentTrainingSPP ) *
				GetSplatSampleScale();
				const size_t positiveSamples = pGuidingField->GetLastAddedSurfaceSampleCount();
				const Scalar totalSampleEnergy = pGuidingField->GetLastAddedSurfaceSampleEnergy();
				const Scalar indirectSampleEnergy =
					pGuidingField->GetLastAddedIndirectSurfaceSampleEnergy();
				const Scalar positiveSampleDensity =
					cameraSamples > NEARZERO ?
						static_cast<Scalar>( positiveSamples ) / cameraSamples :
						0.0;
				const BDPTIntegrator::GuidingTrainingStats& guidingStats =
					pIntegrator->GetGuidingTrainingStats();
				const Scalar indirectEnergyDensity =
					cameraSamples > NEARZERO ?
						indirectSampleEnergy / cameraSamples :
						0.0;
				const Scalar deepEyeEnergyFraction =
					guidingStats.totalEnergy > NEARZERO ?
						guidingStats.deepEyeConnectionEnergy / guidingStats.totalEnergy :
						0.0;
				const Scalar indirectEnergyFraction =
					totalSampleEnergy > NEARZERO ?
						indirectSampleEnergy / totalSampleEnergy :
						0.0;

				//
				// ADAPTIVE ALPHA SCALING — Variance-Aware (Rath 2020)
				//
				// Same approach as the PT rasterizer (see
				// PixelBasedPelRasterizer.cpp for the full rationale).
				// BDPT additionally factors in deepEyeEnergyFraction
				// because guiding only affects eye subpath bounces,
				// so it is most valuable when deep eye connections
				// (t >= 3) carry significant energy.
				//
				// To switch to the simpler Cycles-style approach,
				// replace the CoV block with:
				//   strategyScale = sqrt(min(1, deepEyeFrac * indirectFrac))
				// See inline comment in PixelBasedPelRasterizer.cpp for the A+E alternative.
				//
				const Scalar indirectEnergySquaredSum =
					pGuidingField->GetLastAddedIndirectSurfaceSampleEnergySquaredSum();
				Scalar indirectCoV = 0;
				if( indirectSampleEnergy > NEARZERO && positiveSamples > 1 )
				{
					const Scalar n = static_cast<Scalar>( positiveSamples );
					const Scalar indirectMean = indirectSampleEnergy / n;
					const Scalar indirectVar =
						indirectEnergySquaredSum / n - indirectMean * indirectMean;
					if( indirectVar > 0 ) {
						indirectCoV = std::sqrt( indirectVar ) / indirectMean;
					}
				}

				const Scalar kCoVThreshold = 2.0;
				const Scalar covScale = std::min( Scalar( 1.0 ),
					indirectCoV / kCoVThreshold );
				// For BDPT, include deep-eye energy fraction as well:
				// guiding only helps eye subpath bounces, so it's
				// most valuable when deep connections carry energy.
				const Scalar strategyScale =
					totalSampleEnergy > NEARZERO ?
						covScale * std::min( Scalar( 1.0 ),
							deepEyeEnergyFraction * indirectEnergyFraction + covScale ) :
						0.0;
				if( positiveSampleDensity < 1.0 )
				{
					const Scalar densityScale =
						positiveSampleDensity * positiveSampleDensity;
					guidingAlphaScale = densityScale * strategyScale;

					GlobalLog()->PrintEx( eLog_Info,
						"PathGuidingField:: BDPT alpha scaled to %.3f (density %.3f, indirect fraction %.3f, indirect CoV %.3f, covScale %.3f, deep fraction %.3f, strategyScale %.3f)",
						guidingAlphaScale,
						positiveSampleDensity,
						indirectEnergyFraction,
						indirectCoV,
						covScale,
						deepEyeEnergyFraction,
						strategyScale );
				}
				else
				{
					guidingAlphaScale = strategyScale;

					GlobalLog()->PrintEx( eLog_Info,
						"PathGuidingField:: BDPT alpha scaled to %.3f (density %.3f, indirect fraction %.3f, indirect CoV %.3f, covScale %.3f, deep fraction %.3f, strategyScale %.3f)",
						guidingAlphaScale,
						positiveSampleDensity,
						indirectEnergyFraction,
						indirectCoV,
						covScale,
						deepEyeEnergyFraction,
						strategyScale );
				}

			// Set alpha for the NEXT iteration (trainIter+1).  If still
			// in warmup, force alpha=0 so its pixels remain unbiased
			// when accumulated into the final image.
			const Scalar effectiveAlphaNext =
				( ( trainIter + 1 ) < guidingConfig.warmupIterations ) ?
					static_cast<Scalar>( 0 ) :
					guidingConfig.alpha * guidingAlphaScale;
			pIntegrator->SetGuidingField(
				pGuidingField,
				pLightGuidingField,
				effectiveAlphaNext,
				guidingConfig.maxGuidingDepth,
				guidingConfig.maxLightGuidingDepth,
				guidingConfig.samplingType,
				guidingConfig.risCandidates );

				if( trainIter == 0 && positiveSampleDensity >= 0.85 &&
					indirectEnergyFraction < 0.35 )
				{
					GlobalLog()->PrintEx( eLog_Info,
						"PathGuidingField:: Stopping BDPT training after bootstrap (density %.3f is already high enough for the coarse field and indirect fraction %.3f is low)",
						positiveSampleDensity,
						indirectEnergyFraction );
					break;
				}

			// Cycles-style: do NOT abort training for low density.
			// Let all configured iterations run; OpenPGL accumulates
			// data across passes and InitDistribution() handles
			// per-vertex safety for under-trained cells.

				if( previousPositiveSampleDensity > NEARZERO ||
					previousIndirectEnergyDensity > NEARZERO )
				{
					const Scalar relativeGain =
						previousPositiveSampleDensity > NEARZERO ?
							positiveSampleDensity / previousPositiveSampleDensity - 1.0 :
							0.0;
					const Scalar relativeEnergyGain =
						previousIndirectEnergyDensity > NEARZERO ?
							indirectEnergyDensity / previousIndirectEnergyDensity - 1.0 :
							0.0;

					if( relativeGain < 0.08 && relativeEnergyGain < 0.02 ) {
						lowGainPasses++;
					} else {
						lowGainPasses = 0;
					}

					if( trainIter >= 3 && lowGainPasses >= 2 )
					{
						GlobalLog()->PrintEx( eLog_Info,
							"PathGuidingField:: Stopping BDPT training after iteration %u (relative gain %.3f, energy gain %.3f, %u low-gain passes)",
							trainIter + 1,
							relativeGain,
							relativeEnergyGain,
							lowGainPasses );
						break;
					}

					if( coarseImageDelta > NEARZERO &&
						trainIter >= 2 &&
						coarseImageDelta < kTrainingConvergenceDeltaThreshold &&
						relativeGain < kTrainingConvergenceSampleGainThreshold )
					{
						GlobalLog()->PrintEx( eLog_Info,
							"PathGuidingField:: Stopping BDPT training after iteration %u (coarse image delta %.6f, relative gain %.3f)",
							trainIter + 1,
							coarseImageDelta,
							relativeGain );
						break;
					}
				}

				previousPositiveSampleDensity = positiveSampleDensity;
				previousIndirectEnergyDensity = indirectEnergyDensity;

			if( positiveSampleDensity >= 1.0 )
			{
				currentTrainingSPP = guidingConfig.trainingSPP;
			}
			else if( positiveSampleDensity >= 0.6 )
			{
				currentTrainingSPP = std::min( guidingConfig.trainingSPP, bootstrapTrainingSPP + 1 );
			}
			else
			{
				currentTrainingSPP = bootstrapTrainingSPP;
			}
		}

		safe_release( pPreviousTrainingImage );

		pIntegrator->SetGuidingField(
			pGuidingField,
			pLightGuidingField,
			guidingConfig.alpha * guidingAlphaScale,
			guidingConfig.maxGuidingDepth,
			guidingConfig.maxLightGuidingDepth,
			guidingConfig.samplingType,
			guidingConfig.risCandidates );
		bool enableCompletePathStrategySelection =
			pCompletePathGuide &&
			guidingConfig.completePathStrategySelection;
		if( enableCompletePathStrategySelection )
		{
			const CompletePathGuide::IterationSummary& summary =
				pCompletePathGuide->GetLastSummary();
			const Scalar topTechniqueEnergyShare =
				summary.totalEnergy > NEARZERO ?
					summary.topTechniqueEnergy / summary.totalEnergy :
					0;

			if( summary.topBucketEnergyShare < kStrategySelectionMinTopBucketShare &&
				topTechniqueEnergyShare < kStrategySelectionMinTopTechniqueShare )
			{
				enableCompletePathStrategySelection = false;
				GlobalLog()->PrintEx( eLog_Event,
					"CompletePathGuide:: Final render strategy selection disabled (top bucket share %.3f, top technique share %.3f indicate a broad learned distribution)",
					summary.topBucketEnergyShare,
					topTechniqueEnergyShare );
			}
		}
		if( enableCompletePathStrategySelection )
		{
			pIntegrator->SetCompletePathGuide(
				pCompletePathGuide,
				true,
				r_max( static_cast<unsigned int>( 1 ),
					guidingConfig.completePathStrategySamples ) );

			GlobalLog()->PrintEx( eLog_Event,
				"CompletePathGuide:: Final render strategy selection enabled (%u techniques per path, Sobol stream 47)",
				r_max( static_cast<unsigned int>( 1 ),
					guidingConfig.completePathStrategySamples ) );
		}
		else
		{
			pIntegrator->SetCompletePathGuide( 0, false, 0 );
		}

		// Restore splat total samples for main render
		mTotalAdaptiveSamples.store( 0, std::memory_order_relaxed );
		mSplatTotalSamples = 1.0;
		if( ActiveSampling() ) {
			mSplatTotalSamples = static_cast<Scalar>( ActiveSampling()->GetNumSamples() );
		}
		mSplatTotalSamples *= GetSplatSampleScale();

		GlobalLog()->PrintEx( eLog_Event,
			"PathGuidingField:: Training phase complete" );

		// Training dispatches use the same rasterizer entry points as the
		// production pass and therefore write the shared AOV accumulator. They
		// are either discarded, combined with beauty under different explicit
		// SPP weights, or (online mode) replace the final pass entirely; the
		// per-pass AOV normalization cannot represent any of those mixtures.
		// Reset in place so production samples are authoritative. Online mode
		// has no production pass, so the ordinary NeedsFallback() tail performs
		// one bounded first-hit guide capture instead. This reuses capacity and
		// adds no second full-resolution AOV allocation.
		PrepareAOVBuffers_( width, height );
	}
#endif

	// L6d — Use the canonical FrameStore beauty view as the splat
	// target when available (Job has provided one + dims match).
	// `AcquireRenderImage` is inherited from
	// `PixelBasedRasterizerHelper`; it returns the FrameStore's
	// `BeautyRasterImageView` shim or falls back to mPersistentImage
	// when the FrameStore is null / dim-mismatch.  Pre-L6d this code
	// path bypassed AcquireRenderImage and always allocated a fresh
	// `RISERasterImage` which then got copied into the FrameStore
	// later via `FrameSink::CopyImageIntoStore`.  Post-L6d the
	// rasterizer's per-pixel writes land directly in the FrameStore.
	IRasterImage* pImage = AcquireRenderImage( width, height );
	RasterizerScopeExit imageOwner( [&]() {
		if( pImage ) {
			ReleaseRenderImage( std::exchange(pImage,nullptr) );
		}
	} );

	// Single-threaded (no pass in flight).  Normally a no-op after
	// PreRenderSetup; also covers subclasses that override it.
	EnsureCompositionScratch( width, height );

	// Allocate FilteredFilm for wide-support reconstruction (approach
	// C: uniform sub-pixel jitter + per-sample splat across neighbours
	// weighted by EvaluateFilter).  Matches what
	// PathTracingPelRasterizer does — gives BDPT eye-subpath samples
	// the same cross-pixel sharing benefit, turning the per-pixel box
	// estimator into a proper filter-weighted reconstruction.  When
	// UseFilteredFilm() returns false (narrow / no filter configured),
	// IntegratePixel falls back to per-pixel accumulation.
	// No pFilteredScratch: the bidirectional preview getter composes the
	// filtered film into pScratchImage (UsesFilteredPreviewScratch).
	safe_release( pFilteredFilm );
	safe_release( pFilteredScratch );
	if( UseFilteredFilm() ) {
		pFilteredFilm = new FilteredFilm( width, height );
	}

	{
		{
			// L6e-1.1 — bracket the full-image initial Clear via RAII
			// so concurrent UI/encoder readers see a clean
			// (post-Clear) frame rather than a torn half-cleared one.
			// Mirrors the bracketing in
			// `PixelBasedRasterizerHelper::PrepareImageForNewRender`.
			FrameStoreBulkBracket bracket( mFrameStore, *pImage );
			// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
			const double xiU = GlobalRNG().CanonicalRandom();
			const double xiV = GlobalRNG().CanonicalRandom();
			const double xiW = GlobalRNG().CanonicalRandom();
			pImage->Clear( RISEColor( xiU*0.6+0.3, xiV*0.6+0.3, xiW*0.6+0.3, 1.0 ), pRect );
		}

		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( *pImage, pRect );
		});
	}

	// Compute tile size from image × threads so small-scene/high-core
	// renders always get adequate tile-count for work-stealing.
	unsigned int bdptTileEdge = ComputeTileSize(
		width, height,
		static_cast<unsigned int>( HowManyThreadsToSpawn() ),
		8, 8, 64 );
	// L8 round 8 — align to FrameStore tile grid when BDPT is
	// writing through the canonical FrameStore (post-L6d).  Without
	// alignment, multiple worker blocks can compete for the same
	// FrameStore tile's exclusive lock, producing the `bufferMutex_`
	// / per-tile lock inversion that hangs the render after a few
	// blocks.  See `AlignTileSizeToFrameStore` doc in
	// `AdaptiveTileSizer.h` for the full root cause.
	if( mFrameStore &&
	    static_cast<unsigned int>( mFrameStore->Width()  ) == width &&
	    static_cast<unsigned int>( mFrameStore->Height() ) == height )
	{
		bdptTileEdge = AlignTileSizeToFrameStore(
			bdptTileEdge, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
	}

	// If there is no raster sequence, create a default one
	MortonRasterizeSequence* blocks = 0;
	RasterizerScopeExit blocksOwner( [&]() {
		safe_release( blocks );
	} );
	if( !pRasterSequence ) {
		blocks = new MortonRasterizeSequence( bdptTileEdge );
		pRasterSequence = blocks;
	}

	if( pProgressFunc ) {
		pProgressFunc->SetTitle( GetProgressTitle() );
	}

#ifdef RISE_ENABLE_OPENPGL
	pIntegrator->ResetStrategySelectionStats();
#endif

		// Tier 2 online mode: the training-iteration loop above IS the entire
		// render.  pCombineAccum already holds Σ N_train_k · I_train_k from
		// every iteration.  Skip the multi-pass final render — pImage stays
		// zero and the final blend below will use only the accumulator
		// (finalWeight=0).  Total SPP delivered = pathguiding_iterations ×
		// pathguiding_spp; the scene's `samples` parameter is ignored.
#ifdef RISE_ENABLE_OPENPGL
		const bool skipFinalPass = guidingConfig.enabled && guidingConfig.online && pCombineAccum;
#else
		const bool skipFinalPass = false;
#endif

	if( progressiveConfig.enabled && pSampling && !skipFinalPass )
	{
		// Progressive multi-pass BDPT rendering.  SplatFilm accumulates
		// across all passes; intermediate preview composites splats via
		// GetIntermediateOutputImage.

		const unsigned int totalSPP = GetProgressiveTotalSPP();
		const unsigned int spp = progressiveConfig.samplesPerPass > 0 ? progressiveConfig.samplesPerPass : 1;
		const unsigned int numPasses = (totalSPP + spp - 1) / spp;

		ProgressiveFilm progFilm( width, height );
		RasterizerScopeExit progressiveState( [this, previous=mProgressiveFilm, total=mTotalProgressiveSPP]() {
			mProgressiveFilm = previous;
			mTotalProgressiveSPP = total;
		} );
		mProgressiveFilm = &progFilm;
		mTotalProgressiveSPP = totalSPP;

		ISampling2D* pSavedSampling = pSampling;

		// Time-based preview cadence — see PixelBasedRasterizerHelper
		// for rationale.  Same 7.5 s default.
		PreviewScheduler previewScheduler( 7.5 );

		// Single 0..1 progress bar across ALL progressive passes.
		// Mirrors the plumbing in PixelBasedRasterizerHelper::RasterizeScene.
		// Tile divisor MUST match `bdptTileEdge` (the adaptive tile
		// size used below) so the dispatcher's actual numTiles and our
		// numTilesPerPass agree — otherwise the bar over/undershoots.
		unsigned int renderStartX, renderStartY, renderEndX, renderEndY;
		BoundsFromRect( renderStartX, renderStartY, renderEndX, renderEndY, pRect, width, height );
		const unsigned int renderPixelsX = renderEndX - renderStartX + 1;
		const unsigned int renderPixelsY = renderEndY - renderStartY + 1;
		const unsigned int tilesX = ( renderPixelsX + bdptTileEdge - 1 ) / bdptTileEdge;
		const unsigned int tilesY = ( renderPixelsY + bdptTileEdge - 1 ) / bdptTileEdge;
		const unsigned int numTilesPerPass = tilesX * tilesY;
		const double totalProgressUnits =
			static_cast<double>( numTilesPerPass ) *
			static_cast<double>( totalSPP );
		double accumulatedProgress = 0;

		for( unsigned int passIdx = 0; passIdx < numPasses; passIdx++ )
		{
			const unsigned int passSPP = r_min( spp, totalSPP - passIdx * spp );

			ISampling2D* pPassSampling = pSavedSampling->Clone();
			RasterizerScopeExit samplingOwner( [&]() {
				safe_release( pPassSampling );
			} );
			pPassSampling->SetNumSamples( passSPP );
			ScopedActiveSampling samplingOverride( *this, pPassSampling );

			if( pProgressFunc ) {
				pProgressFunc->SetTitle( "BDPT Rasterizing: " );
			}

			// Thread the weighted progress params into the block
			// dispatcher (via RasterizeBlocksForPass →
			// RasterizeScenePass).  Each tile in this pass contributes
			// passSPP work units; this pass starts at the running
			// accumulatedProgress total.  Inherited from
			// PixelBasedRasterizerHelper via the mProgress* members.
			mProgressBase   = accumulatedProgress;
			mProgressWeight = static_cast<double>( passSPP );
			mProgressTotal  = totalProgressUnits;

			MortonRasterizeSequence* pPassSeq = new MortonRasterizeSequence( bdptTileEdge );
			RasterizerScopeExit pPassSeqOwner( [&]() {
				safe_release( pPassSeq );
			} );
			const bool passCompleted = RasterizeBlocksForPass( RuntimeContext::PASS_NORMAL, pScene, *pImage, pRect, *pPassSeq );
			safe_release( pPassSeq );

			accumulatedProgress += static_cast<double>( numTilesPerPass ) *
			                       static_cast<double>( passSPP );

			samplingOverride.Restore();
			safe_release( pPassSampling );

			if( !passCompleted ) {
				renderCompleted = false;
				GlobalLog()->PrintEx( eLog_Event,
					"BDPT Progressive:: Cancelled after pass %u/%u",
					passIdx+1, numPasses );
				if( progFilm.CountDone( 1, pRect ) > 0 ) {
					FrameStoreBulkBracket bracket( mFrameStore, *pImage );
					progFilm.Resolve( *pImage, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect );
				}
				break;
			}

			const bool isFinalPass = ( passIdx == numPasses - 1 );
			const bool runPreview  = isFinalPass || previewScheduler.ShouldRunPreview();

			if( runPreview ) {
				// Intermediate preview: rebuild the primary image from the
				// accumulated progressive state, then composite splats into a
				// scratch copy for display.
				{
					// L6e-1.1 — bracket the full-image Resolve via RAII
					// so a concurrent direct-FrameStore reader observes
					// the post-Resolve image, not a torn half-resolved
					// one.
					FrameStoreBulkBracket bracket( mFrameStore, *pImage );
					progFilm.Resolve( *pImage, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect );
				}

				IRasterImage& outputImage = GetIntermediateOutputImage( *pImage, ActiveSplatRegion() );
				ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
					output->OutputIntermediateImage( outputImage, pRect );
				});
				previewScheduler.MarkPreviewRan();

				// Convergence check runs with preview — keeps the two
				// serial O(W×H) loops on the same cadence.
				const uint64_t doneCount = progFilm.CountDone( totalSPP, pRect );
				const uint64_t renderPixelCount =
					static_cast<uint64_t>( renderPixelsX ) * renderPixelsY;
				if( doneCount >= renderPixelCount ) {
					GlobalLog()->PrintEx( eLog_Event,
						"BDPT Progressive:: All pixels complete after pass %u/%u",
						passIdx+1, numPasses );
					break;
				}
			}
		}

		if( pAOVBuffers ) {
			for( unsigned int y=0; y<height; y++ ) {
				for( unsigned int x=0; x<width; x++ ) {
					const ProgressivePixel& px = progFilm.Get( x, y );
					if( px.alphaSum > 0 ) {
						pAOVBuffers->Normalize( x, y, 1.0 / px.alphaSum );
					}
				}
			}
		}

		mProgressiveFilm = 0;
		mTotalProgressiveSPP = 0;
		mProgressBase = mProgressWeight = mProgressTotal = 0;
	}
	else if( skipFinalPass )
	{
		// Online mode: nothing to render in a final pass — pCombineAccum
		// already holds the entire image and the final blend below will
		// normalize it with finalWeight=0.
	}
	else
	{
		// Single-pass render: dispatch blocks to threads
		unsigned int startx, starty, endx, endy;
		BoundsFromRect( startx, starty, endx, endy, pRect, width, height );

		int threads = HowManyThreadsToSpawn();
		static const int MAX_THREADS = 10000;
		if( threads > MAX_THREADS ) {
			threads = MAX_THREADS;
		}

		if( threads > 1 )
		{
			pRasterSequence->Begin( startx, endx, starty, endy );

			RasterizeBlockDispatcher dispatcher( RuntimeContext::PASS_NORMAL, *pImage, pScene, *pRasterSequence, *this, pProgressFunc, 0, 0, 0 );

			ThreadPool& pool = GlobalThreadPool();
			// Freeze guard (RenderParallelScope.h): all geometry is realized single-threaded in
			// RayCaster::AttachScene; assert (DEBUG) if a worker realizes mid-render.
			RenderParallelScope renderParallelScope;
			pool.ParallelFor( static_cast<unsigned int>( threads ), [&dispatcher]( unsigned int /*workerIdx*/ ) {
				dispatcher.DoWork();
			} );
			if( dispatcher.WasCancelled() || ( pProgressFunc && pProgressFunc->IsCancelled() ) ) {
				renderCompleted = false;
			}
		}
		else
		{
			ThreadLocalSplatBufferTaskScope splatTask;

			// Legacy low-priority mode: lower this caller thread to
			// match the rest of the render.  Mirrors the fix in
			// PixelBasedRasterizerHelper::RasterizeScenePass.
			if( GlobalOptions().ReadBool( "force_all_threads_low_priority", false ) ) {
				Threading::riseSetThreadLowPriority( 0 );
			}

			RuntimeContext rc( GlobalRNG(), RuntimeContext::PASS_NORMAL, false );
			PrepareRuntimeContext( rc );

			pRasterSequence->Begin( startx, endx, starty, endy );

			const unsigned int numseq = pRasterSequence->NumRegions();
			const bool hasMedium = SceneHasParticipatingMedium( pScene );
			unsigned long long bdptProgressBits = 0;
			std::memcpy( &bdptProgressBits, &mProgressBase, sizeof( bdptProgressBits ) );
			const unsigned int baseBdptMediumSeed = hasMedium ? DeriveSeed( LockedLibcRand(), bdptProgressBits ) : 0u;

			for( unsigned int i=0; i<numseq; i++ ) {
				const Rect rect = pRasterSequence->GetNextRegion();

				if( pProgressFunc ) {
					if( pProgressFunc->IsCancelled() ||
						( i > 0 && !pProgressFunc->Progress( static_cast<double>(i), static_cast<double>(numseq-1) ) ) ) {
						renderCompleted = false;
						break;
					}
				}

				const unsigned long long tileKey =
					( static_cast<unsigned long long>( rect.top ) << 32 ) |
					static_cast<unsigned long long>( rect.left );
				ScopedMediumTileSeed mediumSeed( hasMedium ? DeriveSeed( baseBdptMediumSeed, tileKey ) : 0u, hasMedium );
				SPRasterizeSingleBlock( rc, *pImage, pScene, rect, height );
			}

			// Single-thread fallback — MP workers flush via DoWork's
			// exit hook; SP path doesn't, so BDPT's t=1 splats would
			// otherwise stay in the TLS buffer when SplatFilm::Resolve
			// runs in the caller.
			FlushCallingThreadSplatBuffer();
		}
	}

		// Müller 2017 §5 finalize: blend the training-iteration accumulator
		// (Σ N_k · I_train_k) with the final-render image at its sample-
		// count weight.  All training-iteration pixels now contribute to
		// the output instead of being discarded.  Skipped when the
		// accumulator was never allocated (combineTrainingIterations=false,
		// OpenPGL disabled at compile time, or pathguiding disabled at
		// runtime).
#ifdef RISE_ENABLE_OPENPGL
		if( pCombineAccum ) {
			Scalar finalWeight = static_cast<Scalar>( 0 );
			if( !skipFinalPass ) {
				const uint64_t completedTotal = mTotalAdaptiveSamples.load( std::memory_order_relaxed );
				if( progressiveConfig.enabled ) {
					const uint64_t regionPx = RegionalPixelCount( width, height, pRect );
					finalWeight = ( completedTotal > 0 && regionPx > 0 )
						? static_cast<Scalar>( static_cast<double>( completedTotal ) / static_cast<double>( regionPx ) )
						: static_cast<Scalar>( 0 );
				} else {
					finalWeight = static_cast<Scalar>( pSampling ? pSampling->GetNumSamples() : 0 );
				}
			}
			FinalizeVarianceAwareCombine(
				*pImage,
				*pCombineAccum,
				combineAccumWeight,
				finalWeight,
				pRect );
			safe_release( pCombineAccum );
		}
#endif

	RISE_PROFILE_REPORT(GlobalLog());

#ifdef RISE_ENABLE_OIDN
	// Skip denoise entirely when show_adaptive_map is on — the
	// authoritative output is the heatmap from the progressive
	// resolve.  See PixelBasedRasterizerHelper.h GetAdaptiveShowMap.
	const bool bWillDenoise = ( pAOVBuffers && bDenoisingEnabled && !GetAdaptiveShowMap() );
#else
	const bool bWillDenoise = false;
#endif

	if( pAOVBuffers ) {
#ifdef RISE_ENABLE_OIDN
		const unsigned int fallbackSPP = GetDenoiseAOVSamplesPerPixel();
#else
		const unsigned int fallbackSPP = 1;
#endif
		if( pAOVBuffers->NeedsFallback() ) {
			CollectFirstHitAOVs( pScene, *pCaster, *pAOVBuffers, fallbackSPP,
				mDenoisingPrefilter, pRect );
		}
		PropagateAOVsToFrameStore_( *pAOVBuffers, pRect );
		// Depth has been copied into FrameStore; OIDN consumes only the two
		// guide planes. Release before denoise/output and sidecar compaction.
		pAOVBuffers->ReleaseDepthStorage();
	}

	// Approach C final resolve: overlay the eye-subpath filter-
	// reconstructed image on top of the per-pixel accumulated
	// pImage.  FilteredFilm::Resolve overwrites pixels with
	// colorSum/weightSum only where weightSum > 0, so pixels that
	// somehow got no splat retain their per-pixel box-accumulated
	// fallback.
	//
	// CRITICAL: skip this when OIDN will denoise.  OIDN needs per-
	// pixel independent MC noise — filter reconstruction introduces
	// spatial correlation between neighbouring pixels, which is
	// exactly what OIDN's docs warn against ("Weighted pixel
	// sampling ... causes the denoising to fail").  In the denoise
	// path we keep the inline box-filtered pImage for OIDN input;
	// the pre-denoised output below also uses inline + splat so the
	// user can compare fairly against the denoised result.
	// Skip the filtered-film resolve when show_adaptive_map is on —
	// the progressive resolve has already committed the authoritative
	// heatmap to *pImage; FilteredFilm carries beauty XYZ that would
	// overwrite it.  See PixelBasedRasterizerHelper.h GetAdaptiveShowMap
	// docs.
	if( pFilteredFilm && !bWillDenoise && !GetAdaptiveShowMap() ) {
		// L6e-1.1 — bracket the full-image filter resolve via RAII.
		FrameStoreBulkBracket bracket( mFrameStore, *pImage );
		pFilteredFilm->Resolve( *pImage, pRect );
	}

	if( bWillDenoise ) {
		// Pre-denoised output = inline box + splats.
		// BidirectionalRasterizerBase::FlushPreDenoisedToOutputs resolves
		// the splat film into the canonical image for the duration of the
		// flush and then Unresolves it, so OIDN's input below stays
		// splat-free (see that function's comment for why the canonical,
		// not a scratch copy, must carry the splats).
		FlushPreDenoisedToOutputs( *pImage, pRect, 0 );
	}

#ifdef RISE_ENABLE_OIDN
	// Denoise the non-splat image BEFORE resolving the splat film.
	//
	// OIDN documentation: "Weighted pixel sampling (sometimes called
	// splatting) introduces correlation between neighboring pixels,
	// which causes the denoising to fail [...] thus it is not
	// supported."  BDPT's t==1 strategies use splatting (SplatFilm).
	//
	// All non-splat strategies (s=0 emission, s=1 NEE, s>=2 interior
	// connections) are accumulated per-pixel via importance sampling,
	// which OIDN fully supports.  The AOV buffers (first-hit albedo
	// + normal from the eye subpath) correctly describe this signal.
	//
	// After denoising we add the splatted contributions raw — they
	// may carry residual noise but their energy is unbiased.
	if( bWillDenoise ) {
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Denoising: " );
		}
		// L6e-1.1 — bracket the full-image OIDN denoise via RAII.
		// OIDN realistically can throw (CUDA / Metal device errors,
		// OOM in scratch buffers); RAII unwinds correctly in that
		// case.
		FrameStoreBulkBracket bracket( mFrameStore, *pImage );
		if( pRect ) {
			mDenoiser->ApplyDenoiseRegion( *pImage, *pAOVBuffers, width, height,
				pRect->left, pRect->top, pRect->right, pRect->bottom,
				mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
				EstimateDenoiseWorkPerMegapixel() );
		} else {
			mDenoiser->ApplyDenoise( *pImage, *pAOVBuffers, width, height,
				mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
				EstimateDenoiseWorkPerMegapixel() );
		}
	}
#endif

	// The t==1 splat film is composited onto the (denoised) image by the
	// BidirectionalRasterizerBase Flush* overrides below (DL-458): splats
	// are added AFTER denoising because their splatted accumulation is
	// incompatible with OIDN, and skipped in show_adaptive_map mode.
	// Keeping the composition in the flush (not inline here) is what lets
	// an animation frame, which flushes through the same overrides from
	// PixelBasedRasterizerHelper::RasterizeSceneAnimation, match a still.

#ifdef RISE_ENABLE_OPENPGL
	{
		unsigned long long pathCount = 0;
		unsigned long long candidateCount = 0;
		unsigned long long evaluatedCount = 0;
		pIntegrator->GetStrategySelectionStats(
			pathCount,
			candidateCount,
			evaluatedCount );

		if( pathCount > 0 )
		{
			GlobalLog()->PrintEx( eLog_Event,
				"CompletePathGuide:: Strategy selection evaluated %.3f / %.3f average BDPT techniques per path over %llu paths",
				static_cast<double>( evaluatedCount ) / static_cast<double>( pathCount ),
				static_cast<double>( candidateCount ) / static_cast<double>( pathCount ),
				pathCount );
		}
	}
#endif

	if( blocks ) {
		safe_release( blocks );
	}

	// Final output.  When OIDN denoised, route the denoised image through
	// the denoised-flush path so file outputs pick up the "_denoised"
	// filename suffix; non-file outputs forward to OutputImage and still
	// observe the denoised final.
	if( bWillDenoise ) {
		FlushDenoisedToOutputs( *pImage, pRect, 0 );
	} else {
		FlushToOutputs( *pImage, pRect, 0 );
	}

	imageOwner.Run();
	safe_release( pSplatFilm );
	pSplatFilm = 0;
	safe_release( pScratchImage );
	pScratchImage = 0;
	safe_release( pFilteredFilm );
	pFilteredFilm = 0;
	safe_release( pFilteredScratch );
	pFilteredScratch = 0;
	delete pAOVBuffers;
	pAOVBuffers = 0;
	aovUnwindGuard.Dismiss();
	mLastRenderCompleted.store(renderCompleted,std::memory_order_release);
#ifdef RISE_ENABLE_OPENPGL
	pIntegrator->SetGuidingField( 0, 0, 0, 0, 0, eGuidingOneSampleMIS, 2 );
	pIntegrator->SetCompletePathGuide( 0, false, 0 );
	safe_release( pGuidingField );
	safe_release( pLightGuidingField );
	safe_release( pCompletePathGuide );
#endif
}

// SplatContributionToFilm, GetIntermediateOutputImage,
// AddAdaptiveSamples, and GetEffectiveSplatSPP now live in
// BidirectionalRasterizerBase.
