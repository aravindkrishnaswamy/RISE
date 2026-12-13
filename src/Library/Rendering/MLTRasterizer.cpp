//////////////////////////////////////////////////////////////////////
//
//  MLTRasterizer.cpp - Implementation of the PSSMLT rasterizer.
//
//  ALGORITHM OVERVIEW:
//    This file implements the complete PSSMLT rendering pipeline
//    with round-based progressive rendering:
//
//    1. Bootstrap Phase:
//       Generate nBootstrap independent BDPT samples using different
//       RNG seeds.  Record each sample's luminance and seed.  The
//       average luminance across all bootstrap samples gives us the
//       normalization constant b, which represents the expected
//       luminance of the image.  We also build a CDF over the
//       bootstrap luminances so we can importance-sample initial
//       states for the Markov chains.
//
//    2. Chain Initialization:
//       Create all nChains Markov chains up front: each gets a
//       PSSMLTSampler seeded from a CDF-selected bootstrap sample,
//       and its initial path is evaluated.  The chain states
//       (ChainState structs) persist across all rendering rounds.
//
//    3. Round-Based Execution:
//       The total mutation budget is divided into nProgressiveRounds
//       rounds.  Each round:
//       (a) Dispatch chains to threads; each thread runs its assigned
//           chains for mutationsPerRound mutations.
//       (b) After all threads finish, resolve the accumulated splat
//           film to a fresh image, scaling by the fraction of total
//           mutations completed so far.
//       (c) Output the progressive image and report progress.
//
//       This design preserves full Markov chain continuity — the
//       PSSMLTSampler and currentSample persist across rounds, so
//       the chains are never interrupted.  The round boundaries are
//       pure observation points: we snapshot the film and continue.
//
//       If the user cancels mid-render, the last output image is a
//       valid (noisy) render at the quality achieved so far.
//
//    4. Final Resolve:
//       After all rounds complete, the last output is the final
//       fully-converged image.
//
//  SPLATTING MATH:
//    Each splat is pre-weighted by invTotalMutations = 1/performed, where
//    performed = perChain * chains is the mutation count actually run
//    (MLTMutationSchedule; it differs from the requested budget by fewer
//    than `chains` mutations).
//    After round r of R total rounds, the film contains approximately
//    (r/R) of the final accumulated value.  To produce a correctly-
//    exposed image at round r, we resolve with:
//      sampleCount = r / R
//    so that:
//      pixel = accumulated / (r/R) = accumulated * R/r
//    At the final round (r=R), sampleCount=1.0, which is the exact
//    final result.
//
//  THREADING:
//    Each round dispatches threads using the same pattern as before.
//    Each thread runs its assigned chains for mutationsPerRound
//    mutations.  SplatFilm's row-level mutexes handle concurrent
//    writes.  Between rounds, all threads are joined before the
//    main thread snapshots the film — no races during resolve.
//
//  REFERENCES:
//    - Kelemen et al. 2002, Section 3: PSSMLT algorithm
//    - Veach 1997, Chapter 11.2.4: Expected values technique
//    - PBRT v3, Chapter 16.4: MLT implementation reference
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
#include "MLTRasterizer.h"
#include "PixelBasedRasterizerHelper.h"
#include "../Managers/ObjectManager.h"
#include "../RasterImages/RasterImage.h"
#include "../Utilities/Profiling.h"
#include <algorithm>
#include <cmath>
#include "../Utilities/RTime.h"
#include "../Utilities/ThreadPool.h"
#include "ThreadLocalSplatBuffer.h"
#include "../Interfaces/IOptions.h"
#include "../Interfaces/IPixelFilter.h"
#include "../Interfaces/ISampling2D.h"
#include "../Cameras/ThinLensCamera.h"
#include "../Utilities/Threads/Threads.h"
#include <atomic>

// L6d-2b — `FrameStore.h` is needed UNCONDITIONALLY by
// `CopyToFrameStore_` (uses `mFrameStore->TileEdge()` /
// `TileCountX/Y()` / `CopyTileFromRasterImage`) and by the
// `Mark*Complete` calls in `Flush*` (use `mFrameStore->MarkFrameComplete`
// etc.).  Pre-fix: gated behind RISE_ENABLE_OIDN — masked on
// macOS (which always builds with OIDN) but broke Linux's default
// no-OIDN configuration with "incomplete type" errors on
// `mFrameStore->...` member access.
#include "FrameStore.h"
#include "AOVBuffers.h"
#include "../Interfaces/ISurfaceSignalProvider.h"
#include "../Interfaces/ILog.h"
#ifdef RISE_ENABLE_OIDN
#include "OIDNDenoiser.h"
#endif
#include <memory>
#include "../Cameras/CameraUtilities.h"
#include "../Utilities/Transformable.h"

// Optional calling-thread lifetime witness for bounded regression tests.
// Observations occur only after frame ownership is installed, once per
// chain/film allocation; the inactive path adds no per-mutation work.
namespace RISE { namespace Implementation { namespace MLTResourceTestHooks
{
	using Observer = void (*)( IReference*, bool isFilm, void* );
	namespace
	{
		thread_local Observer observer = nullptr;
		thread_local void* observerContext = nullptr;
	}

	void SetObserver( Observer callback, void* context ) noexcept
	{
		observer = callback;
		observerContext = context;
	}

	void Observe( IReference* resource, const bool isFilm )
	{
		if( observer ) {
			observer( resource, isFilm, observerContext );
		}
	}
}}}

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	// Owns the initial RISE reference through its raw slot. Existing
	// normal-path releases/ownership transfers null the slot; exceptional
	// exits release whatever ownership remains.
	template <typename T>
	class ReferenceSlotGuard
	{
	public:
		explicit ReferenceSlotGuard( T*& resource_ ) : resource( resource_ ) {}
		~ReferenceSlotGuard() { safe_release( resource ); }

		ReferenceSlotGuard( const ReferenceSlotGuard& ) = delete;
		ReferenceSlotGuard& operator=( const ReferenceSlotGuard& ) = delete;

	private:
		T*& resource;
	};

	using RasterImageGuard = ReferenceSlotGuard<IRasterImage>;
}

//////////////////////////////////////////////////////////////////////
// Constructor / Destructor
//////////////////////////////////////////////////////////////////////

MLTRasterizer::MLTRasterizer(
	IRayCaster* pCaster_,
	const unsigned int maxEyeDepth,
	const unsigned int maxLightDepth,
	const unsigned int nBootstrap_,
	const unsigned int nChains_,
	const unsigned int nMutationsPerPixel_,
	const Scalar largeStepProb_,
	RISE::Implementation::FrameStore* frameStore
	) :
  Rasterizer( frameStore ),
  pCaster( pCaster_ ),
  pIntegrator( 0 ),
  pSampling( 0 ),
  pPixelFilter( 0 ),
  nBootstrap( nBootstrap_ ),
  nChains( nChains_ ),
  nMutationsPerPixel( nMutationsPerPixel_ ),
  largeStepProb( largeStepProb_ )
{
	if( pCaster ) {
		pCaster->addref();
	}

	pIntegrator = new BDPTIntegrator( maxEyeDepth, maxLightDepth, StabilityConfig() );
}

MLTRasterizer::~MLTRasterizer()
{
	safe_release( pPixelFilter );
	safe_release( pSampling );
	safe_release( pIntegrator );
	safe_release( pCaster );
}

bool MLTRasterizer::GenerateCameraRayWithLensSample(
	const ICamera& camera,
	const RuntimeContext& rc,
	Ray& ray,
	const Point2& ptOnScreen,
	const Point2& lensSample )
{
	// dynamic_cast to the concrete thin-lens camera.  If the concrete
	// type matches, use its non-virtual lens-sample entry point so
	// the PSSMLT lensSample drives aperture sampling CONTINUOUSLY
	// (small Markov mutation → small aperture move).  For every
	// other camera (pinhole, fisheye, orthographic, any out-of-tree
	// implementation), fall through to the standard GenerateRay
	// path — those cameras either don't have an aperture to sample
	// or do their own thing, and we MUST NOT touch their vtable.
	if( const ThinLensCamera* thinLens =
			dynamic_cast<const ThinLensCamera*>( &camera ) )
	{
		return thinLens->GenerateRayWithLensSample(
			rc, ray, ptOnScreen, lensSample );
	}
	return camera.GenerateRay( rc, ray, ptOnScreen );
}

//////////////////////////////////////////////////////////////////////
// SubSampleRays — install the sampler and pixel filter produced by
// Job::GetSamplingAndFilterElements.  MLT never reads from pSampling
// (the Markov chain picks its own film positions), but we store it
// for API symmetry with the rest of the rasterizer family so future
// code doesn't reach for a null pointer.  pPixelFilter IS consumed:
// every splat is distributed across the filter footprint in
// RunChainSegment, which is the entire point of this hook.
//////////////////////////////////////////////////////////////////////

void MLTRasterizer::SubSampleRays( ISampling2D* pSampling_, IPixelFilter* pPixelFilter_ )
{
	if( pSampling_ )
	{
		safe_release( pSampling );
		pSampling = pSampling_;
		pSampling->addref();
	}

	if( pPixelFilter_ )
	{
		safe_release( pPixelFilter );
		pPixelFilter = pPixelFilter_;
		pPixelFilter->addref();
	}
}

//////////////////////////////////////////////////////////////////////
// EvaluateSample - Bridge between MLT and BDPT.
//
// Uses the sampler to:
// 1. Pick a random film position (first 2D sample)
// 2. Generate a camera ray for that position
// 3. Build light and eye subpaths using the sampler
// 4. Evaluate all (s,t) connection strategies
// 5. Collect per-strategy contributions with correct pixel positions
//
// Each strategy's contribution is stored as a separate MLTStrategySplat
// with its own rasterPos.  Strategies with t<=1 (light-to-camera
// connections) produce contributions at pixel positions determined by
// projecting the light vertex through the camera, NOT the camera ray's
// pixel.  The aggregate luminance (over ALL strategies) is used for
// the Metropolis acceptance ratio.
//////////////////////////////////////////////////////////////////////

MLTRasterizer::MLTSample MLTRasterizer::EvaluateSample(
	const IScene& scene,
	const ICamera& camera,
	ISampler& sampler,
	const unsigned int width,
	const unsigned int height
	) const
{
	MLTSample result;

	// Film position samples.  Must not conflict with BDPTIntegrator's
	// internal streams (0-47, and 2049-4050 for deep eye/light
	// iterations since DL-286 -- see
	// BDPTCameraUtilities::kBdptShallowWalkStreamEndUnderPSSMLT).  This
	// used to be the literal stream 48, which the eye walk's own
	// StartStream(16u+depth) reached at eye depth 32 (DL-08 / debt 29,
	// docs/DEBT_LEDGER.md) -- ordinary scattering-medium
	// scenes get there with StabilityConfig::maxVolumeBounce's 64
	// default and no unusual settings.  kPSSMLTFilmLensApertureStream
	// sits between the walks' shallow and deep lanes.
	sampler.StartStream( BDPTCameraUtilities::kPSSMLTFilmLensApertureStream );

	// Use the first 2D sample to pick a film position.
	// This means mutations to these two values move the path
	// to a different pixel -- important for film coverage.
	//
	// Keep fractional coordinates end-to-end: the previous code
	// truncated filmSample to integer px/py, which (a) made sub-
	// pixel mutations visit the same pixel center over and over,
	// (b) quantised the camera ray origin to pixel corners so the
	// pixel filter could not reconstruct sub-pixel detail, and
	// (c) produced the pixel-aligned hard edges the user reported.
	//
	// Film position convention (DL-368, ICamera.h's RasterConvention):
	// the film is [0, W) x [0, H) in film coordinates (fy = 0 at the
	// top), pixel (x, row y) covers [x, x+1) x (y, y+1] with its centre
	// at (x + 0.5, y + 0.5) -- the same convention every other
	// rasterizer places its eye rays in and FilteredFilm::Splat /
	// SplatFilm::SplatFiltered / SplatFilm::NearestPixel reconstruct
	// in, so a uniform film sample needs NO offset.  (Before DL-368 the
	// convention put centres at integers and this mapping subtracted
	// 0.5; with that offset kept under the new convention, MLT's camera
	// rays and splats would land half a pixel toward the -X / -Y
	// corner relative to the other rasterizers.)
	//
	// Ranges:  fx in [0, W),  fy in [0, H).
	const Point2 filmSample = sampler.Get2D();
	// The lens sample is consumed from the SAME stream so it
	// advances the PSSMLT primary-sample vector by two more
	// dimensions.  Because PSSMLT mutates each primary sample
	// independently, the film position and the lens position
	// now evolve as independent dimensions of the Markov chain
	// — small film mutations leave the lens fixed, small lens
	// mutations leave the film fixed, and large steps resample
	// both.  This is what makes thin-lens MLT converge: without
	// it, aperture samples were tied to the RNG seed rather than
	// to the PSSMLT state, so lens rotations could only happen
	// as a side effect of film jitter.
	const Point2 lensSample = sampler.Get2D();
	// Debt 28: the point on the camera's entrance APERTURE that the
	// t==1 light-tracing connections land on.  It is drawn HERE, as a
	// third Get2D on the reserved film/lens stream
	// (kPSSMLTFilmLensApertureStream), and not from a stream of its
	// own: PSSMLTSampler multiplexes lanes as
	// `idx = stream + kNumStreams*sample`, so any stream index >=
	// kNumStreams aliases an existing lane rather than getting a fresh
	// one.  Contiguous here, the aperture occupies sample indices 4/5
	// against the film's 0/1 and the lens's 2/3, and every draw on the
	// reserved stream keeps that stream's residue mod kNumStreams,
	// which no lower integrator stream can ever produce -- see
	// CameraUtilities.h's `kPSSMLTFilmLensApertureStream` doc for why
	// this stream in particular can never collide with BDPT's own eye
	// walk (DL-08 / debt 29).  Like the lens sample above it is an
	// independent Markov dimension, so a small mutation moves the
	// splat aperture point continuously.  A camera whose aperture is a
	// point consumes NOTHING (see DrawApertureSample), which keeps
	// every pinhole MLT chain identical to its pre-debt-28 self.
	const Point2 cameraLensSample =
		BDPTCameraUtilities::DrawApertureSample( camera, sampler,
			BDPTCameraUtilities::APERTURE_CURRENT_STREAM );
	const Scalar fx = filmSample.x * static_cast<Scalar>( width  );
	const Scalar fy = filmSample.y * static_cast<Scalar>( height );
	// screenPos in RISE screen convention (y=0 at bottom, fractional).
	const Point2 screenPos( fx, static_cast<Scalar>( height ) - fy );
	// cameraRasterPos in image-buffer convention (y=0 at top, fractional).
	const Point2 cameraRasterPos( fx, fy );

	// Seed the camera-ray RNG from the FILM sample bits (used only
	// for degenerate fall-through paths through the camera; the
	// PSSMLT-driven lens sample goes via GenerateRayWithLensSample
	// so a small Markov mutation produces a small, CONTINUOUS
	// aperture move).  Hashing the film sample bits ensures two
	// film positions that happen to land in the same integer pixel
	// still get different local RNG states — without that, any
	// non-lens random the camera happened to consume would reuse
	// the same stream across sub-pixel mutations.
	const Scalar kMaxUnitBelow1 = std::nextafter( Scalar( 1.0 ), Scalar( 0.0 ) );
	const Scalar clampedFx = std::min( std::max( filmSample.x, Scalar( 0.0 ) ), kMaxUnitBelow1 );
	const Scalar clampedFy = std::min( std::max( filmSample.y, Scalar( 0.0 ) ), kMaxUnitBelow1 );
	const unsigned int fxBits = static_cast<unsigned int>(
		clampedFx * static_cast<Scalar>( 4294967296.0 ) );
	const unsigned int fyBits = static_cast<unsigned int>(
		clampedFy * static_cast<Scalar>( 4294967296.0 ) );
	const unsigned int sampleSeed = fxBits * 2654435761u + fyBits;
	RandomNumberGenerator localRNG( sampleSeed );
	ScopedMediumTileSeed mediumSeed( sampleSeed );
	RuntimeContext rc( localRNG, RuntimeContext::PASS_NORMAL, false );

	Ray cameraRay;
	// Route through the anonymous-namespace helper instead of calling
	// a virtual method on ICamera.  The helper dynamic_casts to
	// ThinLensCamera and uses its non-virtual lens-sample method when
	// applicable, falling back to GenerateRay for every other camera.
	// Keeping this off the ICamera vtable is what protects ABI for
	// out-of-tree camera implementations compiled against an older
	// interface — their vtables are unchanged.
	if( !GenerateCameraRayWithLensSample( camera, rc, cameraRay, screenPos, lensSample ) ) {
		return result;
	}

	// Generate light and eye subpaths using the MLT sampler.
	// BDPTIntegrator manages its own streams internally (0-47, deep
	// iterations 2049-4050 -- BDPTUtilities::LightWalkStream).
	std::vector<BDPTVertex> lightVerts;
	std::vector<BDPTVertex> eyeVerts;
	std::vector<uint32_t> lightSubpathStarts;
	std::vector<uint32_t> eyeSubpathStarts;

	// MLT's Markov-chain proposal measure requires a single subpath
	// per proposal — PSSMLT's primary-sample vector can't mutate
	// branch choices at delta vertices.  Force threshold=1.0 on both
	// sides permanently.
	std::vector<MediumTransport::CollisionPhaseClosure> lightPhaseClosures;
	std::vector<MediumTransport::CollisionPhaseClosure> eyePhaseClosures;
	pIntegrator->GenerateLightSubpath( scene, *pCaster, sampler, lightVerts, lightSubpathStarts, rc.random, &lightPhaseClosures );
	pIntegrator->GenerateEyeSubpath( rc, cameraRay, screenPos, scene, *pCaster, sampler, eyeVerts, eyeSubpathStarts, 0, &eyePhaseClosures );

	// (The aperture sample `cameraLensSample` was drawn from the
	// reserved film/lens stream alongside the film and lens samples,
	// before the subpath walks took the sampler through streams 0..47
	// -- see there for why.)

	// Evaluate all (s,t) connection strategies via MIS
	std::vector<BDPTIntegrator::ConnectionResult> results =
		pIntegrator->EvaluateAllStrategies(
			lightVerts,
			eyeVerts,
			scene,
			*pCaster,
			camera,
			cameraLensSample,
			&sampler );

	// Collect per-strategy contributions, each with its correct pixel
	// position.  Strategies with t<=1 (needsSplat=true) use the pixel
	// position from the light-to-camera projection.  All others use
	// the camera ray's pixel position.  The aggregate luminance across
	// ALL strategies is used for the Metropolis acceptance ratio.
	Scalar totalLuminance = 0;

	for( unsigned int r = 0; r < results.size(); r++ )
	{
		const BDPTIntegrator::ConnectionResult& cr = results[r];
		if( !cr.valid ) {
			continue;
		}

		RISEPel weighted = cr.contribution * cr.misWeight;

		// Do NOT clamp negative channels to zero.  A previous version
		// did so "to handle numerical precision", but that silently
		// converts a near-zero contribution with a slightly-negative
		// channel (say R = -0.003, G = +0.03, B = +0.02) into a
		// positive-only contribution (R = 0, G = +0.03, B = +0.02).
		// When the MLT chain explores paths where a particular
		// strategy consistently produces this pattern, every visit
		// deposits the inflated contribution at the same pixel.  The
		// result is a SYSTEMATIC firefly that does not average out —
		// it grows over rounds as chain clustering gives it more
		// splats.  BDPT does not clamp (it lets negatives cancel in
		// the pixel sum), and once MLT matches that behaviour the
		// firefly goes away.
		//
		// We still skip strategies with non-positive total luminance
		// so the splat weight (which divides by totalLuminance) stays
		// well-defined.  A strategy with lum ≤ 0 cannot splat useful
		// energy regardless.
		const Scalar lum = 0.2126 * weighted[0] + 0.7152 * weighted[1] + 0.0722 * weighted[2];
		if( lum <= 0 ) {
			continue;
		}

		MLTStrategySplat splat;
		splat.color = weighted;

		if( cr.needsSplat ) {
			// t<=1 strategies: use the strategy's own pixel position.
			// Rasterize returns screen coordinates (y=0 at bottom);
			// convert to image buffer coordinates (y=0 at top).
			splat.rasterPos = Point2( cr.rasterPos.x,
				static_cast<Scalar>(height) - cr.rasterPos.y );
		} else {
			// t>=2 strategies: use the camera pixel position
			splat.rasterPos = cameraRasterPos;
		}

		result.splats.push_back( splat );
		totalLuminance += lum;
	}

	result.luminance = totalLuminance;
	result.valid = ( totalLuminance > 0 );

	return result;
}

//////////////////////////////////////////////////////////////////////
// SelectFromCDF - Binary search in the bootstrap CDF to find the
// index corresponding to uniform random u.  Used to importance-
// sample initial chain states weighted by their luminance.
//////////////////////////////////////////////////////////////////////

unsigned int MLTRasterizer::SelectFromCDF(
	const std::vector<Scalar>& cdf,
	const Scalar u
	) const
{
	// Standard binary search in a monotonically increasing CDF
	unsigned int lo = 0;
	unsigned int hi = static_cast<unsigned int>( cdf.size() ) - 1;

	while( lo < hi )
	{
		const unsigned int mid = ( lo + hi ) / 2;
		if( cdf[mid] < u ) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return lo;
}

//////////////////////////////////////////////////////////////////////
// InitChain - Initialize a single Markov chain.
//
// Creates the PSSMLTSampler from a bootstrap seed, evaluates the
// initial path, and stores the result in the persistent ChainState.
// If the initial sample has zero luminance (path hit nothing),
// try additional large steps to find a productive starting point.
//
// This is called once per chain during setup, before the round
// loop begins.  The resulting ChainState persists across all rounds.
//////////////////////////////////////////////////////////////////////

void MLTRasterizer::InitChain(
	ChainState& state,
	const IScene& scene,
	const ICamera& camera,
	const BootstrapSample& seed,
	const unsigned int chainIndex,
	const unsigned int width,
	const unsigned int height
	) const
{
	// Two-phase initialization that BOTH preserves the bootstrap CDF's
	// importance sampling AND keeps chains independent.
	//
	// Phase 1: seed PSSMLTSampler with seed.seed (the bootstrap index)
	// so its first iteration EXACTLY reproduces the bootstrap path the
	// CDF selected — which we know has high luminance.  This is what
	// makes "start at a bootstrap-selected high-luminance path" actually
	// true in code (the previous version hashed chainIndex into the
	// sampler seed up front, so the chain's first iteration generated
	// an arbitrary uniform-random path with no relationship to the
	// bootstrap path; the CDF's importance sampling was silently
	// thrown away even though the comment claimed otherwise).
	//
	// Phase 2: after the first Accept(), re-seed the PSSMLTSampler's
	// internal RNG to a chain-specific value.  The X vector (which
	// holds the bootstrap path's primary samples) is preserved, so the
	// chain's CURRENT state at iteration 1 is the bootstrap path.
	// Subsequent mutations use the new RNG, so two chains that picked
	// the same bootstrap index immediately diverge via different
	// proposals — no more identical Markov trajectories.
	//
	// chainRNG (used only by the host's accept/reject draw) is
	// chain-specific from the start, providing additional divergence.
	const unsigned int chainSeed     = seed.seed * 2654435761u + chainIndex;
	const unsigned int proposalSeed  = chainSeed ^ 0xA55A5AA5u;
	state.pSampler = new PSSMLTSampler( seed.seed, largeStepProb );
	MLTResourceTestHooks::Observe( state.pSampler, false );
	state.chainRNG = RandomNumberGenerator( PSSMLTSamplerTestHooks::Salted( chainSeed ) );

	// Phase 1: reproduce the bootstrap path as the chain's iteration 1.
	state.pSampler->StartIteration();
	state.currentSample = EvaluateSample( scene, camera, *state.pSampler, width, height );
	state.pSampler->Accept();

	// Phase 2: re-seed the proposal RNG so subsequent mutations diverge
	// per chain.  Done AFTER Accept() so iteration 1 keeps the bootstrap
	// path; the X vector (already populated with the bootstrap path's
	// canonical randoms) is untouched.
	state.pSampler->ReSeedRNG( proposalSeed );

	// If the bootstrap path turns out invalid (rare, but possible when
	// the CDF tail is tiny), try additional large steps to find a valid
	// state.  These now use the chain-specific RNG so they don't
	// duplicate other chains' recovery sequences.
	if( !state.currentSample.valid )
	{
		for( unsigned int attempt = 0; attempt < 64; attempt++ )
		{
			state.pSampler->StartIteration();
			state.currentSample = EvaluateSample( scene, camera, *state.pSampler, width, height );
			if( state.currentSample.valid ) {
				state.pSampler->Accept();
				break;
			}
			state.pSampler->Reject();
		}
	}
}

//////////////////////////////////////////////////////////////////////
// RunChainSegment - Run a fixed number of mutations on an existing
// chain.
//
// This is the core Metropolis-Hastings loop, identical in logic to
// the old RunChain but operating on externally-owned ChainState.
// The chain can be paused after this call (for a film snapshot)
// and resumed with another call — the state is fully preserved.
//
// Each iteration:
// 1. PSSMLTSampler.StartIteration() decides large vs small step
// 2. EvaluateSample() evaluates the proposed path through BDPT
// 3. Compute acceptance probability a = min(1, f_proposed/f_current)
// 4. Splat both current and proposed with complementary weights
//    (Veach's expected-value technique)
// 5. Accept or reject based on random draw vs a
//
// SPLATTING MATH:
//   The normalization constant b = b_mean * numPixels where b_mean
//   is the average per-sample luminance from bootstrap.
//   Each splat is weighted by invTotalMutations * b / luminance,
//   where the total is the PERFORMED mutation count across ALL rounds
//   and chains (MLTMutationSchedule::performed).
//   This ensures that after all rounds complete, the film contains
//   the correct total accumulation.
//////////////////////////////////////////////////////////////////////

void MLTRasterizer::RunChainSegment(
	ChainState& state,
	const IScene& scene,
	const ICamera& camera,
	SplatFilm& splatFilm,
	const unsigned int numMutations,
	const Scalar normalization,
	const unsigned int width,
	const unsigned int height
	) const
{
	// invTotalMutations is over the FULL budget, not per-round.
	// This ensures correct accumulation across all rounds.
	// Normalize by the mutations ACTUALLY PERFORMED across all rounds
	// and chains (perChain * chains, see MLTMutationSchedule), not by the
	// requested budget: the two differ by up to chains-1 mutations, and
	// the requested product can exceed 32 bits.
	const MLTMutationSchedule schedule =
		ComputeMLTMutationSchedule( nMutationsPerPixel, width, height, nChains );
	const Scalar invTotalMutations = 1.0 / static_cast<Scalar>( schedule.performed );

	for( unsigned int m = 0; m < numMutations; m++ )
	{
		// Propose a mutation
		state.pSampler->StartIteration();
		MLTSample proposedSample = EvaluateSample( scene, camera, *state.pSampler, width, height );

		// Compute Metropolis-Hastings acceptance probability.
		// For symmetric mutations (PSSMLT small steps are symmetric),
		// this is simply the ratio of scalar contributions.
		Scalar accept = 0;
		if( state.currentSample.luminance > 0 ) {
			accept = proposedSample.luminance / state.currentSample.luminance;
			if( accept > 1.0 ) {
				accept = 1.0;
			}
		} else if( proposedSample.luminance > 0 ) {
			// Current has zero luminance, always accept non-zero proposal
			accept = 1.0;
		}

		// Splat with expected-value weights (Veach's technique).
		// Each strategy's contribution is splatted to its own pixel
		// position, weighted by the acceptance probability (proposed)
		// or its complement (current).  The weight includes 1/f(x)
		// which cancels the visit frequency of the Markov chain,
		// producing an unbiased image.
		if( proposedSample.valid && proposedSample.luminance > 0 )
		{
			const Scalar proposedWeight = accept * invTotalMutations * normalization / proposedSample.luminance;

			for( unsigned int k = 0; k < proposedSample.splats.size(); k++ )
			{
				const MLTStrategySplat& s = proposedSample.splats[k];
				const RISEPel splatColor = s.color * proposedWeight;

				if( pPixelFilter ) {
					// Fractional, filter-reconstructed splat.  Distributes
					// the contribution across the filter footprint so
					// neighbouring pixels blend smoothly and aliasing
					// disappears.
					splatFilm.SplatFiltered( s.rasterPos.x, s.rasterPos.y,
						splatColor, *pPixelFilter );
				} else {
					// No filter installed — fall back to a point splat
					// into the pixel containing the position (DL-294 /
					// DL-368 film-membership rule).
					unsigned int sx = 0, sy = 0;
					if( SplatFilm::NearestPixel( s.rasterPos.x, s.rasterPos.y, width, height, sx, sy ) ) {
						splatFilm.Splat( sx, sy, splatColor );
					}
				}
			}
		}

		if( state.currentSample.valid && state.currentSample.luminance > 0 )
		{
			const Scalar currentWeight = ( 1.0 - accept ) * invTotalMutations * normalization / state.currentSample.luminance;

			for( unsigned int k = 0; k < state.currentSample.splats.size(); k++ )
			{
				const MLTStrategySplat& s = state.currentSample.splats[k];
				const RISEPel splatColor = s.color * currentWeight;

				if( pPixelFilter ) {
					splatFilm.SplatFiltered( s.rasterPos.x, s.rasterPos.y,
						splatColor, *pPixelFilter );
				} else {
					unsigned int sx = 0, sy = 0;
					if( SplatFilm::NearestPixel( s.rasterPos.x, s.rasterPos.y, width, height, sx, sy ) ) {
						splatFilm.Splat( sx, sy, splatColor );
					}
				}
			}
		}

		// Accept or reject the proposed mutation
		if( state.chainRNG.CanonicalRandom() < accept )
		{
			state.pSampler->Accept();
			state.currentSample = proposedSample;
		}
		else
		{
			state.pSampler->Reject();
		}
	}
}

//////////////////////////////////////////////////////////////////////
// RoundThread_ThreadProc - Thread entry point for round-based
// parallel chain execution.  Each thread runs its assigned range
// of chains for the round's mutation budget.
//////////////////////////////////////////////////////////////////////

void* MLTRasterizer::RoundThread_ThreadProc( void* lpParameter )
{
	RoundThreadData* pData = (RoundThreadData*)lpParameter;

	// Snapshot the active camera once for this worker.  Structural
	// changes serialize against rendering per IScenePriv.h, so the
	// pointer is stable for the duration of the dispatching
	// RasterizeScene.
	const ICamera* pCam = pData->pScene->GetCamera();
	if( !pCam ) return 0;

	for( unsigned int c = pData->chainStart; c < pData->chainEnd; c++ )
	{
		pData->pRasterizer->RunChainSegment(
			pData->pChainStates[c],
			*pData->pScene,
			*pCam,
			*pData->pSplatFilm,
			pData->mutationsPerChain,
			pData->normalization,
			pData->width,
			pData->height
		);
	}

	return 0;
}

//////////////////////////////////////////////////////////////////////
// PredictTimeToRasterizeScene - stub implementation
//////////////////////////////////////////////////////////////////////

unsigned int MLTRasterizer::PredictTimeToRasterizeScene(
	const IScene& pScene,
	const ISampling2D& /*pSampling*/,
	unsigned int* pActualTime
	) const
{
	RequireFireRenderPreflight(
		pScene,FireRenderPreflightAuthorization::Prediction);
	if( pActualTime ) {
		*pActualTime = 0;
	}
	return 0;
}

//////////////////////////////////////////////////////////////////////
// RenderFrameOfMLT - Run the full PSSMLT pipeline for a single frame.
//
// Shared by both RasterizeScene (still images, frame=0) and
// RasterizeSceneAnimation (per-frame loop).  Independent chains
// across frames is enforced by allocating ChainState fresh on every
// call — there is no persistent chain state outside this function.
// Strategy A in docs/OIDN.md decision log "2026-04-29 MLT animation".
//
// Phases:
// 1. Bootstrap: generate independent BDPT samples, estimate b
// 2. CDF: build importance-weighted CDF over bootstrap luminances
// 3. Chain init: seed chains from the CDF using bootstrap-faithful
//    PSSMLTSampler reproduction (Phase 1/2 split — see InitChain)
// 4. Rounds: dispatch mutations to threads → resolve film → output
//    intermediate previews → repeat until budget consumed
//
// Returns true if all rounds completed.  Returns false on:
// - User cancellation at any phase boundary
// - Bootstrap finding zero luminance (degenerate scene)
//
// On true return, *pImageOut is a fresh refcount-1 image holding
// the final resolved frame.  Caller must safe_release.
// On false return, *pImageOut may be NULL or hold the last
// partially-resolved snapshot (still-image cancel-still-denoises
// uses this; animation discards it).
//
// AttachScene / LightSampler setup is the CALLER's responsibility
// — those are scene-wide, not per-frame, so we don't re-do them.
//////////////////////////////////////////////////////////////////////

bool MLTRasterizer::RenderFrameOfMLT(
	const IScene& pScene,
	const ICamera& pCamera,
	const unsigned int width,
	const unsigned int height,
	IRasterImage*& pImageOut
	) const
{
	return RenderFrameOfMLT( pScene, pCamera, width, height, pImageOut, pProgressFunc );
}

bool MLTRasterizer::RenderFrameOfMLT(
	const IScene& pScene,
	const ICamera& pCamera,
	const unsigned int width,
	const unsigned int height,
	IRasterImage*& pImageOut,
	IProgressCallback* progress
	) const
{
	pImageOut = 0;

	GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Starting PSSMLT render (%ux%u)", width, height );
	GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Bootstrap samples: %u, Chains: %u, Mutations/pixel: %u, Large step prob: %.2f",
		nBootstrap, nChains, nMutationsPerPixel, largeStepProb );

	// The bootstrap mean divides by nBootstrap and the CDF reads
	// cdf[nBootstrap-1]: zero samples cannot render.  The parser rejects
	// bootstrap_samples 0; this covers construction through the API.
	if( nBootstrap == 0 ) {
		GlobalLog()->PrintEasyError( "MLTRasterizer:: bootstrap sample count is 0 -- at least 1 is required; nothing rendered" );
		return false;
	}

	//////////////////////////////////////////////////////////////////
	// Phase 1: Bootstrap
	//
	// Generate nBootstrap independent BDPT samples.  Each uses a
	// fresh PSSMLTSampler seed.  We record the luminance and seed
	// for each sample.  The same seed re-creates the same path in
	// InitChain so the CDF's importance sampling is preserved.
	//
	// The normalization constant b = mean(luminances) * numPixels.
	//////////////////////////////////////////////////////////////////

	if( progress ) {
		progress->SetTitle( "MLT Bootstrap: " );
	}

	std::vector<BootstrapSample> bootstrapSamples( nBootstrap );
	Scalar luminanceSum = 0;

	const auto bootstrapTimerStart = std::chrono::steady_clock::now();

	// Bootstrap uses a PSSMLTSampler (not IndependentSampler) so the
	// path generated for seed i can be EXACTLY reproduced later by
	// InitChain creating a PSSMLTSampler with the same seed.  This
	// preserves the bootstrap CDF's importance sampling: high-luminance
	// bootstrap indices selected by the CDF turn into chains that
	// actually start at those high-luminance paths, instead of at
	// arbitrary uniform-random paths (the old IndependentSampler vs
	// PSSMLTSampler mismatch silently discarded the importance sampling).
	//
	// PSSMLTSampler's first-iteration draws are uniformly distributed
	// in [0,1) (large step overwrites the lazy-grown value with a fresh
	// random; small step mutates it once), so the b_mean estimator is
	// unbiased — it just samples a different concrete uniform sequence
	// than IndependentSampler would for the same seed.  What matters is
	// that bootstrap and chain-init agree on which sequence to use.
	for( unsigned int i = 0; i < nBootstrap; i++ )
	{
		PSSMLTSampler* pBootSampler = new PSSMLTSampler( i, largeStepProb );
		ReferenceSlotGuard<PSSMLTSampler> bootstrapGuard( pBootSampler );
		pBootSampler->StartIteration();

		MLTSample sample = EvaluateSample( pScene, pCamera, *pBootSampler, width, height );

		bootstrapSamples[i].luminance = sample.luminance;
		bootstrapSamples[i].seed = i;
		luminanceSum += sample.luminance;

		safe_release( pBootSampler );

		if( progress && (i % 1000 == 0) ) {
			if( !progress->Progress( static_cast<double>(i), static_cast<double>(nBootstrap) ) ) {
				return false;
			}
		}
	}

	const auto bootstrapTimerEnd = std::chrono::steady_clock::now();

	// Normalization constant b:
	// b_mean = mean luminance per bootstrap sample.  The full
	// normalization is b_mean * numPixels, because the primary
	// sample space integral covers all pixels and we divide by
	// the performed mutation total (~ numPixels * mutationsPerPixel;
	// see MLTMutationSchedule).
	const Scalar b_mean = luminanceSum / static_cast<Scalar>( nBootstrap );

	if( b_mean <= 0 ) {
		GlobalLog()->PrintSourceError( "MLTRasterizer:: Bootstrap found zero luminance -- scene produces no visible light!", __FILE__, __LINE__ );
		return false;
	}

	const Scalar numPixels = static_cast<Scalar>( width ) * static_cast<Scalar>( height );
	const Scalar b = b_mean * numPixels;

	GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Bootstrap complete. Mean luminance = %f, Normalization b = %f", b_mean, b );

	//////////////////////////////////////////////////////////////////
	// Phase 1b: Build CDF for importance-sampling initial states
	//////////////////////////////////////////////////////////////////

	std::vector<Scalar> cdf( nBootstrap );
	cdf[0] = bootstrapSamples[0].luminance;
	for( unsigned int i = 1; i < nBootstrap; i++ ) {
		cdf[i] = cdf[i-1] + bootstrapSamples[i].luminance;
	}

	if( cdf[nBootstrap-1] > 0 ) {
		const Scalar invTotal = 1.0 / cdf[nBootstrap-1];
		for( unsigned int i = 0; i < nBootstrap; i++ ) {
			cdf[i] *= invTotal;
		}
	}

	//////////////////////////////////////////////////////////////////
	// Phase 2: Initialize all chain states
	//
	// Create PSSMLTSampler and evaluate initial path for each chain.
	// These states persist across all progressive rendering rounds.
	//////////////////////////////////////////////////////////////////

	// 64-bit schedule shared with RunChainSegment's normalization (see
	// MLTMutationSchedule in MLTRasterizer.h).  Every chain runs at least
	// one mutation, so the performed total may differ from the requested
	// budget by fewer than effectiveChains mutations.
	const MLTMutationSchedule schedule =
		ComputeMLTMutationSchedule( nMutationsPerPixel, width, height, nChains );
	const unsigned int effectiveChains = schedule.effectiveChains;
	const std::uint64_t mutationsPerChain = schedule.perChain;

	//////////////////////////////////////////////////////////////////
	// Auto-calculate progressive rounds from bootstrap timing.
	//
	// Each bootstrap sample evaluates one full BDPT path — the same
	// core operation as one mutation.  We time the bootstrap phase
	// (single-threaded) and use it to estimate how long the rendering
	// phase will take per mutation (multi-threaded).
	//
	// Target: ~5 seconds per round, so the user gets frequent
	// progressive updates without excessive snapshot overhead.
	//////////////////////////////////////////////////////////////////

	int threads = HowManyThreadsToSpawn();
	static const int MAX_THREADS = 10000;
	if( threads > MAX_THREADS ) {
		threads = MAX_THREADS;
	}

	std::uint64_t numRounds = 1;
	const unsigned int bootstrapMs = ElapsedMilliseconds(bootstrapTimerStart, bootstrapTimerEnd);

	if( bootstrapMs > 0 && nBootstrap > 0 )
	{
		// Time per single-threaded sample (milliseconds)
		const double msPerSample = static_cast<double>( bootstrapMs ) / static_cast<double>( nBootstrap );

		// Estimated total render time in ms (divide by thread count for parallelism)
		const int effectiveThreads = threads > 0 ? threads : 1;
		const double estTotalMs = msPerSample * static_cast<double>( schedule.performed ) / static_cast<double>( effectiveThreads );

		// Target per-round wall time.  Every round ends with an
		// OutputIntermediateImage + Progress callback, which is the
		// only mechanism MLT uses to push previews to the UI.  So
		// this value IS the user-visible update cadence.
		//
		// Set to 2500 ms (instead of 5000 ms) because the bootstrap
		// estimate is systematically optimistic: MLT mutations in
		// caustic scenes cost ~2× more than bootstrap samples on
		// average.  Aiming for 2.5 s gives realistic 3–5 s rounds.
		// Combined with the adaptive adjustment after round 0 (see
		// the render loop below), the UI stays updated well inside
		// the 5–10 s target range.
		const double targetRoundMs = 2500.0;
		// Clamp to reasonable range: at least 2 rounds (so we get at
		// least one intermediate update), at most mutationsPerChain
		// (each round must have at least 1 mutation per chain; a
		// one-mutation-per-chain budget therefore gets a single round).
		numRounds = MLTRoundCountFromEstimate( estTotalMs / targetRoundMs + 0.5, 2, mutationsPerChain );

		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Bootstrap took %u ms for %u samples (%.3f ms/sample)",
			bootstrapMs, nBootstrap, msPerSample );
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Estimated total render time: %.1f s, targeting %.1f s/round -> %llu rounds",
			estTotalMs / 1000.0, targetRoundMs / 1000.0, static_cast<unsigned long long>( numRounds ) );
	}
	else
	{
		// Bootstrap was too fast to measure — use a reasonable default,
		// never more rounds than per-chain mutations.
		numRounds = ClampMLTRoundCount( 20, mutationsPerChain );
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Bootstrap too fast to time, using %llu rounds",
			static_cast<unsigned long long>( numRounds ) );
	}

	// At least 1 mutation per chain per round (clamped to UINT_MAX).
	unsigned int effectiveMutPerRound = MLTMutationsPerRound( mutationsPerChain, numRounds );

	GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Requested mutations: %llu, Performed: %llu, Per chain: %llu, Per chain per round: %u, Rounds: %llu",
		static_cast<unsigned long long>( schedule.budget ),
		static_cast<unsigned long long>( schedule.performed ),
		static_cast<unsigned long long>( mutationsPerChain ),
		effectiveMutPerRound, static_cast<unsigned long long>( numRounds ) );

	if( progress ) {
		progress->SetTitle( "MLT Init Chains: " );
	}

	std::vector<ChainState> chainStates( effectiveChains );
	SplatFilm* pSplatFilm = nullptr;
	// Install ownership before the first chain evaluation can throw.
	// A partial final chain is covered as soon as its sampler is assigned.
	// Release chains before the film, matching the normal cleanup order.
	struct FrameResourcesGuard
	{
		std::vector<ChainState>& states;
		SplatFilm*& film;
		~FrameResourcesGuard()
		{
			for( ChainState& state : states ) {
				safe_release( state.pSampler );
			}
			safe_release( film );
		}
	} frameResourcesGuard{ chainStates, pSplatFilm };

	for( unsigned int c = 0; c < effectiveChains; c++ )
	{
		// Select initial state from bootstrap CDF
		RandomNumberGenerator selRNG( PSSMLTSamplerTestHooks::Salted( c * 31337 ) );
		const Scalar u = selRNG.CanonicalRandom();
		const unsigned int bootstrapIdx = SelectFromCDF( cdf, u );
		const BootstrapSample& seed = bootstrapSamples[bootstrapIdx];

		InitChain( chainStates[c], pScene, pCamera, seed, c, width, height );

		if( progress && (c % 10 == 0) ) {
			if( !progress->Progress( static_cast<double>(c), static_cast<double>(effectiveChains) ) ) {
				return false;
			}
		}
	}

	//////////////////////////////////////////////////////////////////
	// Phase 3: Round-based rendering
	//
	// Each round:
	// 1. Dispatch chains to threads for effectiveMutPerRound mutations
	// 2. Wait for all threads to finish
	// 3. Resolve the film to a fresh image, scaling by the fraction
	//    of total work completed: sampleCount = (r+1) / numRounds
	// 4. Output the progressive image
	// 5. Report progress
	//
	// The scaling math: each splat is weighted by 1/performed mutations.
	// After round r+1 of R, approximately ((r+1)/R) of all mutations
	// have run, so the film holds ((r+1)/R) of the final value.
	// Dividing by sampleCount = (r+1)/R gives the correct image.
	//////////////////////////////////////////////////////////////////

	pSplatFilm = new SplatFilm( width, height );
	MLTResourceTestHooks::Observe( pSplatFilm, true );

	if( progress ) {
		progress->SetTitle( "MLT Rendering: " );
	}

	bool cancelled = false;

    // Before starting update the progress function because each round takes time
    // Report progress and check for cancellation
    if( progress ) {
        if( !progress->Progress( 0, static_cast<double>(numRounds) ) ) {
            cancelled = true;
        }
    }

	// Adaptive round-sizing: the bootstrap-based numRounds estimate is
	// systematically too low for caustic-heavy scenes (MLT mutations
	// cost ~2× bootstrap samples), so the user sees updates every
	// 5–10 s instead of the 2.5 s we target.  After round 0 we know
	// the real wall-time per round and can rebalance the remaining
	// rounds to hit the target.  The UI therefore converges to a
	// stable ~2.5 s update cadence after a single corrective round
	// regardless of how bad the initial estimate was.
	const double targetRoundWallMs   = 2500.0;
	std::uint64_t mutationsDonePerChain = 0;

	// The loop is driven by the remaining per-chain work, not by the
	// (adaptively resized, informational) round count: it ends exactly
	// when mutationsPerChain mutations have run per chain, or on cancel.
	for( std::uint64_t round = 0; mutationsDonePerChain < mutationsPerChain && !cancelled; round++ )
	{
		// For the last round, use remaining mutations to avoid rounding loss
		// The planned last round absorbs the remainder; no round ever
		// exceeds the remaining work (MLTMutationsThisRound).
		const unsigned int mutThisRound = MLTMutationsThisRound(
			mutationsPerChain - mutationsDonePerChain,
			effectiveMutPerRound,
			round + 1 >= numRounds );

		const auto roundTimerStart = std::chrono::steady_clock::now();

		if( threads > 1 )
		{
			// Work-stealing chain dispatch.  The old static partition
			// (chain c → thread c / chainsPerThread) punished any
			// variance in chain cost: fast threads idled while the
			// slowest held up the whole round.  MLT chains exploring
			// caustics have highly variable per-mutation cost (different
			// path depths, different rejection rates), so static
			// partitioning lost a lot of parallelism.
			//
			// New scheme: atomic index counter plus one worker per
			// pool slot.  Each worker repeatedly fetch_add(1) and runs
			// that chain's mutations.  Fast workers scavenge extra
			// chains while slow ones finish.
			//
			// Each worker MUST flush its thread-local splat buffer
			// before returning — the round's Resolve() runs
			// immediately after the ParallelFor and would otherwise
			// miss any splats below the auto-flush threshold.

			std::atomic<unsigned int> nextChain( 0 );
			ThreadPool& pool = GlobalThreadPool();

			// Freeze guard (RenderParallelScope.h): all geometry is realized single-threaded in
			// RayCaster::AttachScene; assert (DEBUG) if a worker realizes mid-render.
			RenderParallelScope renderParallelScope;
			pool.ParallelFor( static_cast<unsigned int>( threads ),
				[&]( unsigned int /*workerIdx*/ ) {
					ThreadLocalSplatBufferTaskScope splatTask;
					for( ;; ) {
						const unsigned int c = nextChain.fetch_add(
							1, std::memory_order_relaxed );
						if( c >= effectiveChains ) {
							break;
						}
						RunChainSegment(
							chainStates[c], pScene, pCamera, *pSplatFilm,
							mutThisRound, b, width, height );
					}
					FlushCallingThreadSplatBuffer();
				} );
		}
		else
		{
			ThreadLocalSplatBufferTaskScope splatTask;
			// Legacy low-priority mode: lower the caller to match
			// the rest of the render.  Only apply once — QoS on
			// macOS is lower-only, and we're on the same thread
			// across rounds so repeating is harmless but wasteful.
			if( round == 0 &&
			    GlobalOptions().ReadBool( "force_all_threads_low_priority", false ) ) {
				Threading::riseSetThreadLowPriority( 0 );
			}

			// Single-threaded: run all chains sequentially
			for( unsigned int c = 0; c < effectiveChains; c++ )
			{
				RunChainSegment( chainStates[c], pScene, pCamera, *pSplatFilm,
					mutThisRound, b, width, height );
			}
			FlushCallingThreadSplatBuffer();
		}

		// Round work complete — stop the timer BEFORE the resolve/I-O
		// so we measure pure render cost, then track how much of each
		// chain's mutation budget we've consumed.
		const auto roundTimerEnd = std::chrono::steady_clock::now();
		mutationsDonePerChain += mutThisRound;
		const unsigned int roundWallMs = ElapsedMilliseconds(roundTimerStart, roundTimerEnd);

		//////////////////////////////////////////////////////////////
		// Adaptive round-size correction (after round 0 only).
		//
		// If the bootstrap-based estimate was off, rebalance the
		// remaining chain-mutation budget across enough additional
		// rounds to hit the ~2.5 s target.  We compute ms/mutation
		// from the first round's measured wall time (more accurate
		// than the bootstrap estimate, which ran single-threaded and
		// without the chain-context overhead).  The UI cadence
		// converges after one corrective round regardless of how
		// badly the initial estimate was off.
		//////////////////////////////////////////////////////////////
		if( round == 0 && roundWallMs > 50 && !cancelled ) {
			const double actualMsPerChainMut =
				static_cast<double>( roundWallMs ) /
				static_cast<double>( mutThisRound );
			const double desiredMutPerRound =
				targetRoundWallMs / actualMsPerChainMut;
			const std::uint64_t remainingMut = mutationsPerChain > mutationsDonePerChain
				? mutationsPerChain - mutationsDonePerChain
				: 0u;
			// Total rounds = 1 (already done) + ceil(remaining / newMutPerRound);
			// computed without overflow (MLTAdaptiveRoundResize).
			unsigned int newMutPerRound = 1;
			std::uint64_t newNumRounds = 1;
			MLTAdaptiveRoundResize( desiredMutPerRound, remainingMut, newMutPerRound, newNumRounds );
			if( remainingMut > 0 && newMutPerRound != effectiveMutPerRound ) {

				GlobalLog()->PrintEx( eLog_Event,
					"MLTRasterizer:: Adaptive round resize — round 0 took %u ms "
					"(%.4f ms/mut), adjusting effectiveMutPerRound %u → %u, "
					"numRounds %llu → %llu for a ~%.1f s UI cadence",
					roundWallMs, actualMsPerChainMut,
					effectiveMutPerRound, newMutPerRound,
					static_cast<unsigned long long>( numRounds ),
					static_cast<unsigned long long>( newNumRounds ),
					targetRoundWallMs / 1000.0 );

				effectiveMutPerRound = newMutPerRound;
				numRounds            = newNumRounds;
			}
		}

		//////////////////////////////////////////////////////////////
		// Snapshot: resolve the film and send intermediate update
		//
		// sampleCount = fraction of total mutations completed.
		// This scales up the partially-accumulated film to produce
		// a correctly-exposed image at any stage.
		//
		// Between rounds we call OutputIntermediateImage so outputs
		// can display a preview without writing the final file.
		// OutputImage is called only once: after all rounds finish,
		// or when the user cancels (so the last valid image is saved).
		//////////////////////////////////////////////////////////////

		// Fraction uses mutations-done rather than round count
		// because adaptive resize can change numRounds mid-flight,
		// which would make round/numRounds discontinuous.
		const Scalar fraction =
			static_cast<Scalar>( mutationsDonePerChain ) /
			static_cast<Scalar>( mutationsPerChain );
		const bool isFinalRound = ( mutationsDonePerChain >= mutationsPerChain );

		// Each round allocates a fresh image — SplatFilm::Resolve is
		// ADDITIVE (it does `target[x,y] += splat / fraction`), not
		// overwrite, so reusing a single image across rounds would
		// double-count the accumulated splats.  We release every
		// intermediate image after sending its preview; the final
		// round's image is transferred to the caller via pImageOut.
		IRasterImage* pImage = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 1.0 ) );
		RasterImageGuard imageGuard( pImage );
		pSplatFilm->Resolve( *pImage, fraction );

		if( !isFinalRound )
		{
			// Intermediate round: send preview update only.
			//
			// Copy the resolved round-image into the canonical
			// `mFrameStore` first — `CopyToFrameStore_` brackets each
			// tile in BeginTile/EndTile, firing `OnTileComplete` on
			// direct observers (the path a `BindFrameStore`-bound
			// `ViewportFrameStore` uses to repaint).  Without this,
			// VFS's `OutputIntermediateImage` short-circuits in the
			// externally-bound case (it assumes the rasterizer drove
			// per-tile bracketing on the canonical store, as PT/BDPT
			// do during their per-block render loop) and the GUI
			// never sees per-round previews even though the progress
			// bar advances.  No `MarkFrameComplete`: this is
			// progressive, not final — mirrors the post-block
			// behaviour in `PixelBasedRasterizerHelper`.
			CopyToFrameStore_( *pImage );
			ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
				output->OutputIntermediateImage( *pImage, 0 );
			});
		}

		// Report progress using mutations-done (same reason as
		// fraction above — stable across adaptive resize).
		if( progress ) {
			if( !progress->Progress(
					static_cast<double>( mutationsDonePerChain ),
					static_cast<double>( mutationsPerChain ) ) ) {
				cancelled = true;
			}
		}

		// On final round OR cancellation, transfer this round's image
		// to the caller for OIDN denoise + flush at the appropriate
		// frame index.  Releasing any prior pImageOut is safe because
		// only the FINAL round / cancel path reaches here with a kept
		// image (intermediate rounds release immediately below).
		if( isFinalRound || cancelled )
		{
			if( pImageOut ) {
				safe_release( pImageOut );
			}
			pImageOut = pImage;	// transfer refcount
			pImage = 0;
		}
	}

	//////////////////////////////////////////////////////////////////
	// Phase 4: Cleanup
	//////////////////////////////////////////////////////////////////

	RISE_PROFILE_REPORT(GlobalLog());

	if( cancelled ) {
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Rendering cancelled by user" );
	} else {
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Rendering complete" );
	}

	return !cancelled;
}

//////////////////////////////////////////////////////////////////////
// RasterizeScene - Still-image entry point.
//
// Thin wrapper around RenderFrameOfMLT.  Sets up the scene, runs
// one frame, and flushes the result with frameIdx=0.  Cancel-still-
// denoises (per OIDN-P1-3) — the partial image gets a denoise pass
// before flushing to outputs.
//////////////////////////////////////////////////////////////////////

void MLTRasterizer::RasterizeScene(
	const IScene& pScene,
	const Rect* /*pRect*/,
	IRasterizeSequence* /*pRasterSequence*/
	) const
{
	m_lastRenderCompleted.store(false,std::memory_order_release);
	FireOutputTopologyLease fireOutputTopologyLease(
		*this,pScene,FireRenderPreflightAuthorization::Render);
	// Snapshot once at entry — structural changes serialize against rendering.
	const ICamera* pCamera = pScene.GetCamera();
	if( !pCamera ) {
		GlobalLog()->PrintSourceError( "MLTRasterizer::RasterizeScene:: Scene contains no camera!", __FILE__, __LINE__ );
		return;
	}

#ifdef RISE_ENABLE_OIDN
	// Stamp render-start wall clock for duration telemetry.
	// Auto quality uses configured work (DL-360), never this timer.
	BeginRenderTimer();
#endif

	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();

	// AttachScene creates and Prepare()s the unified LightSampler
	pCaster->AttachScene( &pScene );
	pScene.GetObjects()->PrepareForRendering();

	if( const ObjectManager* pObjMgr = dynamic_cast<const ObjectManager*>( pScene.GetObjects() ) ) {
		std::string offender;
		if( pObjMgr->ComputeScenePathDependence( &offender ) != 0u ||
			pObjMgr->SceneHasMixMaterial( &offender ) ||
			pObjMgr->SceneHasHyLIoSMaterial( &offender ) )
		{
			GlobalLog()->PrintEx( eLog_Error,
				"MLTRasterizer:: Refusing scene with MixMaterial, HyLIoS skin, or non-physical path/view-dependent inputs "
				"(first object '%s'). Use pathtracing_pel_rasterizer.",
				offender.c_str() );
			return;
		}
	}

	// Share the RayCaster's prepared LightSampler with the integrator
	const LightSampler* pLS = pCaster->GetLightSampler();
	pIntegrator->SetLightSampler( pLS );

	IRasterImage* pImage = 0;
	RasterImageGuard imageGuard( pImage );
	const bool completed = RenderFrameOfMLT( pScene, *pCamera, width, height, pImage );

	// Flush the final image at frameIdx=0.  Even on cancel we still
	// flush + denoise so the partial image is a useful preview
	// (cancel-still-denoises invariant — see docs/OIDN.md OIDN-P1-3).
	if( pImage )
	{
#ifdef RISE_ENABLE_OIDN
		const bool willDenoise = bDenoisingEnabled;
#else
		const bool willDenoise = false;
#endif
		const AOVBuffers::Plan aovPlan = MakeAOVPlan( mFrameStore, willDenoise );
		std::unique_ptr<AOVBuffers> aovBuffers(
			aovPlan.Any() ? new AOVBuffers( width, height, aovPlan ) : nullptr );
		if( aovBuffers ) {
			CollectFirstHitAOVs( pScene, *pCaster, *aovBuffers,
				willDenoise ? 4u : 1u, mDenoisingPrefilter );
			PropagateAOVsToFrameStore( mFrameStore, *aovBuffers );
			aovBuffers->ReleaseDepthStorage();
		}
#ifdef RISE_ENABLE_OIDN
		if( bDenoisingEnabled ) {
			// Pre-denoised (but fully splatted) image goes to file
			// outputs under the normal filename first.
			FlushPreDenoisedToOutputs( *pImage, 0, 0 );

			if( pProgressFunc ) {
				pProgressFunc->SetTitle( "Denoising: " );
			}

			// MLT cannot attach guides to splat-chain samples, but the
			// bounded post-render retrace above now honors both Fast and
			// Accurate semantics. Feed the same authored mode to OIDN.
			mDenoiser->ApplyDenoise( *pImage, *aovBuffers, width, height,
				mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
				EstimateDenoiseWorkPerMegapixel() );

			FlushDenoisedToOutputs( *pImage, 0, 0 );
		} else
#endif
		{
			FlushToOutputs( *pImage, 0, 0 );
		}
	}
	m_lastRenderCompleted.store(completed,std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////
// RasterizeSceneAnimation - Animation entry point.
//
// Independent chains per frame ("Strategy A" in docs/OIDN.md decision
// log "2026-04-29 MLT animation").  Each frame re-runs the full PSSMLT
// pipeline — bootstrap → CDF → chain init → rounds — against the
// scene state at that frame's time.  No chain state carries across
// frames; the bootstrap CDF is intrinsically per-scene and would
// be invalidated by a moved camera or transformed light anyway.
//
// Per-frame OIDN denoise mirrors PixelBasedRasterizerHelper's flow:
// BeginRenderTimer + AOV reset + cancel-guarded ApplyDenoise +
// FlushPreDenoised / FlushDenoised at the actual frameIdx.
//
// Cancel mid-frame: the frame is abandoned entirely (no flush, no
// denoise).  This is intentionally STRICTER than RasterizeScene's
// cancel-still-denoises behavior — animation has multi-frame
// coordination concerns (consistent quality across frames, MOV writer
// expecting complete tail frames) where a half-rendered + half-
// denoised frame is worse than no frame at all.  The caller (e.g.
// RISEBridge::rasterizeAnimation) finalize()s the MOV writer after
// we return so prior completed frames play back correctly.
//
// Fields and pRect are not yet honored — MLT's splat film is global
// to the screen (Markov chain mutations cover the entire image), so
// the "render only this region" semantics don't apply, and the field-
// based interlace requires per-row temporal sampling which is out of
// scope for this initial animation support.  The parameters are
// accepted for API symmetry; do_fields=true behaves as do_fields=false.
//////////////////////////////////////////////////////////////////////

void MLTRasterizer::RasterizeSceneAnimation(
	const IScene& pScene,
	const Scalar time_start,
	const Scalar time_end,
	const unsigned int num_frames,
	const bool /*do_fields*/,
	const bool /*invert_fields*/,
	const Rect* /*pRect*/,
	const unsigned int* specificFrame,
	IRasterizeSequence* /*pRasterSequence*/
	) const
{
	m_lastRenderCompleted.store(false,std::memory_order_release);
	if(!num_frames||(specificFrame&&*specificFrame>=num_frames))return;
	FireOutputTopologyLease fireOutputTopologyLease(
		*this,pScene,FireRenderPreflightAuthorization::Render);
	// Snapshot once at entry — structural changes serialize against rendering.
	const ICamera* pCamera = pScene.GetCamera();
	if( !pCamera ) {
		GlobalLog()->PrintSourceError( "MLTRasterizer::RasterizeSceneAnimation:: Scene contains no camera!", __FILE__, __LINE__ );
		return;
	}

	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();
	const Scalar step_size = num_frames > 1
		? ( time_end - time_start ) / Scalar( num_frames - 1 )
		: 0;

	// Scene-wide setup: AttachScene + LightSampler are built once; per
	// frame, keyframed transforms are picked up via EvaluateAtTime +
	// InvalidateSpatialStructure + PrepareForRendering, and the light
	// sampler's tables are refreshed in place (DL-463), as in
	// PixelBasedRasterizerHelper::PrepareSceneForFrame.
	pCaster->AttachScene( &pScene );
	pScene.GetObjects()->PrepareForRendering();
	if( const ObjectManager* pObjMgr = dynamic_cast<const ObjectManager*>( pScene.GetObjects() ) ) {
		std::string offender;
		if( pObjMgr->ComputeScenePathDependence( &offender ) != 0u ||
			pObjMgr->SceneHasMixMaterial( &offender ) ||
			pObjMgr->SceneHasHyLIoSMaterial( &offender ) )
		{
			GlobalLog()->PrintEx( eLog_Error,
				"MLTRasterizer:: Refusing scene with MixMaterial, HyLIoS skin, or non-physical path/view-dependent inputs "
				"(first object '%s'). Use pathtracing_pel_rasterizer.",
				offender.c_str() );
			return;
		}
	}
	pIntegrator->SetLightSampler( pCaster->GetLightSampler() );

	const bool bHasKeyframedObjects = pScene.GetAnimator()->AreThereAnyKeyframedObjects();
	const unsigned int total_frames = specificFrame ? 1 : num_frames;

	GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Animation render: %u frame(s), time [%.4f, %.4f]",
		total_frames, time_start, time_end );

	bool cancelled = false;
	for( unsigned int i = 0; i < total_frames && !cancelled; i++ )
	{
		const unsigned int frameIdx = specificFrame ? *specificFrame : i;
		const Scalar curtime = time_start + Scalar( frameIdx ) * step_size;

		// Update animator + scene transforms for this frame.
		{
			// A Job render request holds the prepared mutation freeze
			// (Job::BeginPreparedRequest); this frame-time evaluation is the
			// render's own internal mutation, as in
			// PixelBasedRasterizerHelper::PrepareSceneForFrame.  Without the
			// capability keyframed lights / objects silently keep frame 0's pose.
			struct PreparedInternalTransformScope {
				PreparedInternalTransformScope() { Transformable::BeginPreparedInternalMutation(); }
				~PreparedInternalTransformScope() { Transformable::EndPreparedInternalMutation(); }
			} preparedTransformScope;
			pScene.GetAnimator()->EvaluateAtTime( curtime );
			if( bHasKeyframedObjects ) {
				pScene.GetObjects()->InvalidateSpatialStructure();
			}
			pScene.GetObjects()->PrepareForRendering();
			// DL-463 (b): rebuild the light-selection tables for this frame's
			// light poses / powers (in place: the integrator's pointer stays).
			if( bHasKeyframedObjects ) {
				pCaster->RefreshLightSamplers();
			}
		}
		pScene.SetSceneTime( curtime );

		GlobalLog()->PrintEx( eLog_Event,
			"MLTRasterizer:: Rasterizing frame %u of %u (t=%.4f)",
			frameIdx + 1, num_frames, curtime );

#ifdef RISE_ENABLE_OIDN
		// Reset per-frame duration telemetry (Auto uses static work).
		BeginRenderTimer();
#endif

		IRasterImage* pImage = 0;
		RasterImageGuard imageGuard( pImage );
		// Map per-frame progress into this frame's whole-animation slot.
		// Pass the stack adapter explicitly: the authored callback member
		// remains valid even if rendering or a progress callback throws.
		IProgressCallback* const savedProgress = pProgressFunc;
		FrameSlotProgressCallback frameSlotProgress( savedProgress, i, total_frames );
		const bool completed = RenderFrameOfMLT( pScene, *pCamera, width, height,
			pImage, savedProgress ? &frameSlotProgress : nullptr );

		if( !completed )
		{
			// Cancel mid-frame: abandon entirely.  No flush, no
			// denoise — the MOV writer's tail must stay clean so
			// prior completed frames play back correctly after
			// the caller finalize()s the writer.
			cancelled = true;
			if( nBootstrap == 0 ) {
				// Not a cancel: RenderFrameOfMLT refuses zero bootstrap samples.
				GlobalLog()->PrintEx( eLog_Error,
					"MLTRasterizer:: Animation failed at frame %u of %u: bootstrap sample count is 0; "
					"skipping remaining frames",
					frameIdx + 1, num_frames );
			} else {
				GlobalLog()->PrintEx( eLog_Event,
					"MLTRasterizer:: Animation cancelled during frame %u of %u; "
					"skipping remaining frames",
					frameIdx + 1, num_frames );
			}
			break;
		}

		// Frame completed — flush at the actual frameIdx.
		if( pImage )
		{
#ifdef RISE_ENABLE_OIDN
			const bool willDenoise = bDenoisingEnabled;
#else
			const bool willDenoise = false;
#endif
			const AOVBuffers::Plan aovPlan = MakeAOVPlan( mFrameStore, willDenoise );
			std::unique_ptr<AOVBuffers> aovBuffers(
				aovPlan.Any() ? new AOVBuffers( width, height, aovPlan ) : nullptr );
			if( aovBuffers ) {
				CollectFirstHitAOVs( pScene, *pCaster, *aovBuffers,
					willDenoise ? 4u : 1u, mDenoisingPrefilter );
				PropagateAOVsToFrameStore( mFrameStore, *aovBuffers );
				aovBuffers->ReleaseDepthStorage();
			}
#ifdef RISE_ENABLE_OIDN
			if( bDenoisingEnabled ) {
				FlushPreDenoisedToOutputs( *pImage, 0, frameIdx );

				// The bounded guide retrace honors the authored prefilter
				// mode. Cache hits across frames mean only frame 1 pays
				// the cold filter/device rebuild cost.
				mDenoiser->ApplyDenoise( *pImage, *aovBuffers, width, height,
					mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
					EstimateDenoiseWorkPerMegapixel() );

				FlushDenoisedToOutputs( *pImage, 0, frameIdx );
			} else
#endif
			{
				FlushToOutputs( *pImage, 0, frameIdx );
			}
		}
	}

	if( cancelled && nBootstrap == 0 ) {
		GlobalLog()->PrintEx( eLog_Error, "MLTRasterizer:: Animation failed: bootstrap sample count is 0" );
	} else if( cancelled ) {
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Animation cancelled by user" );
	} else {
		GlobalLog()->PrintEx( eLog_Event, "MLTRasterizer:: Animation complete" );
	}
	m_lastRenderCompleted.store(!cancelled,std::memory_order_release);
}

// L6d-2b — Helper: copy a fully-rendered local `IRasterImage` into
// the rasterizer's canonical `mFrameStore` via per-tile
// `CopyTileFromRasterImage` calls.  Each per-tile copy is itself
// bracketed (BeginTile/EndTile) inside FrameStore::CopyTileFromRasterImage
// so concurrent direct readers see the canonical store update tile-
// by-tile (matches the live-render bracketing pattern from L6e-1).
//
// Returns true when the copy ran successfully (mFrameStore present
// and dims match `src`); false otherwise.  Caller gates Mark* fires
// on the return: firing MarkFrameComplete on a stale-content
// canonical (e.g. a dim-mismatched mFrameStore) would tell direct
// observers "frame N is done" while the canonical still holds a
// previous frame's content — observers would paint stale data as
// if it were fresh.
//
// False-return cases:
//   * `mFrameStore` is null (rasterizer constructed without Job, or
//     Job didn't allocate a canonical store yet — should not happen
//     post-L6d-2b's `AcceptsFrameStorePush() == true`, but defensive).
//   * Dim mismatch — shouldn't normally happen since MLT renders at
//     active-camera dims and Job's `EnsureJobFrameStore_locked`
//     allocates at the same dims, but a mid-render camera resize
//     (animation, GUI resize) could trigger it.
//
// Threading contract: callers (the `Flush*` methods) must run on
// the same thread that drives `Rasterizer::SetFrameStore` (typically
// the main thread via Job's `PushJobFrameStoreToRasterizers`) so
// `mFrameStore` doesn't get torn down mid-copy.  This is the same
// implicit contract every other rasterizer relies on (PT/BDPT/VCM
// also dereference `mFrameStore` without an explicit chain mutex
// in their Flush paths).  L6e-2c/L6e-3 will revisit if the contract
// needs strengthening for true concurrent SetFrameStore.
bool MLTRasterizer::CopyToFrameStore_( const IRasterImage& src ) const
{
	if( !mFrameStore ) return false;
	const unsigned int w = src.GetWidth();
	const unsigned int h = src.GetHeight();
	if( w  != static_cast<unsigned int>( mFrameStore->Width() ) ) return false;
	if( h  != static_cast<unsigned int>( mFrameStore->Height() ) ) return false;

	const size_t te  = mFrameStore->TileEdge();
	const size_t tcX = mFrameStore->TileCountX();
	const size_t tcY = mFrameStore->TileCountY();
	for( size_t ty = 0; ty < tcY; ++ty ) {
		for( size_t tx = 0; tx < tcX; ++tx ) {
			const unsigned int x0 = static_cast<unsigned int>( tx * te );
			const unsigned int y0 = static_cast<unsigned int>( ty * te );
			const unsigned int x1 = static_cast<unsigned int>(
				std::min( ( tx + 1 ) * te, static_cast<size_t>( w ) ) );
			const unsigned int y1 = static_cast<unsigned int>(
				std::min( ( ty + 1 ) * te, static_cast<size_t>( h ) ) );
			const Rect srcRect( y0, x0, y1, x1 );
			mFrameStore->CopyTileFromRasterImage( tx, ty, src, srcRect );
		}
	}
	return true;
}

// L6d-2b — Each MLT Flush method now:
//   1. Copies the local final image into `mFrameStore` (per-tile,
//      firing `OnTileComplete` per tile so direct observers watch
//      the canonical store update incrementally — same UX as
//      live-render per-block bracketing).
//   2. Dispatches to legacy IRasterizerOutput consumers.
//   3. Fires `MarkFrameComplete` / `MarkPreDenoiseComplete` /
//      `MarkDenoiseComplete` on `mFrameStore` (mirrors the L6f
//      pattern in `PixelBasedRasterizerHelper::Flush*`).
//
// Net effect for direct FrameStore observers (post-L6e-2 bound VFS):
// MLT renders now visibly populate the canonical store and fire
// the right frame-complete events.  Legacy IRasterizerOutput
// consumers (file outputs) are unaffected — they receive the same
// `img` they always did.
//
// `img` is the fresh per-render local `RISERasterImage` produced by
// `RenderFrameOfMLT`.  After OIDN denoise, the denoised content is
// in the SAME `img` (denoise is in-place); the second copy +
// MarkDenoiseComplete then refreshes the canonical store.

void MLTRasterizer::FlushToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	const bool copied = CopyToFrameStore_( img );
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputImage( img, rcRegion, frame );
		}
		if( copied ) mFrameStore->MarkFrameComplete( frame );
	});
}

void MLTRasterizer::FlushPreDenoisedToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	const bool copied = CopyToFrameStore_( img );
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputPreDenoisedImage( img, rcRegion, frame );
		}
		if( copied ) mFrameStore->MarkPreDenoiseComplete( frame );
	});
}

void MLTRasterizer::FlushDenoisedToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	const bool copied = CopyToFrameStore_( img );
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputDenoisedImage( img, rcRegion, frame );
		}
		if( copied ) mFrameStore->MarkDenoiseComplete( frame );
	});
}

namespace {
class MLTPreparedLease {
 IRenderPreparationController& controller_;
 std::atomic<bool>& completed_;
 bool active_=true;
public:
 MLTPreparedLease(IRenderPreparationController& controller,std::atomic<bool>& completed):controller_(controller),completed_(completed){}
 ~MLTPreparedLease(){if(active_)Finish();}
 bool Finish(){
  active_=false;std::string error;
  if(controller_.ReleaseRenderFreeze(error))return true;
  completed_.store(false,std::memory_order_release);
  GlobalLog()->PrintEx(eLog_Error,"MLT prepared freeze failed: %s",error.c_str());return false;
 }
};
bool PrepareMLT(const IScene& scene,IRayCaster& caster,const Scalar nominal,const Rect* crop,
 IRenderPreparationController& controller)
{
 if(!std::isfinite(nominal))return false;
 {
  struct TransformScope{TransformScope(){Transformable::BeginPreparedInternalMutation();}~TransformScope(){Transformable::EndPreparedInternalMutation();}} scope;
  if(scene.GetAnimator())scene.GetAnimator()->EvaluateAtTime(nominal);
  scene.SetSceneTimeForPreview(nominal);
 }
 std::string error;
 if(!controller.PrepareMediaForRender(ComputePathTimeSupport(scene,nominal,crop,2u),error)) {
  GlobalLog()->PrintEx(eLog_Error,"MLT prepared render refused: %s",error.c_str());return false;
 }
 if(scene.GetObjects())scene.GetObjects()->InvalidateSpatialStructure();
 caster.InvalidateLightSamplers();
 if(!controller.AcquireRenderFreeze(error)) {
  GlobalLog()->PrintEx(eLog_Error,"MLT prepared freeze refused: %s",error.c_str());return false;
 }
 return true;
}
}
unsigned int MLTRasterizer::PredictTimeToRasterizeScenePrepared(const IScene& scene,const ISampling2D& sampling,
 unsigned int* actual,const Scalar nominal,IRenderPreparationController& controller) const
{
 if(!PrepareMLT(scene,*pCaster,nominal,nullptr,controller))return 0xFFFFFFFFu;
 MLTPreparedLease lease(controller,m_lastRenderCompleted);
 const auto result=PredictTimeToRasterizeScene(scene,sampling,actual);
 return lease.Finish()?result:0xFFFFFFFFu;
}
void MLTRasterizer::RasterizeScenePrepared(const IScene& scene,const Scalar nominal,
 IRenderPreparationController& controller,const Rect* crop,IRasterizeSequence* sequence) const
{
 m_lastRenderCompleted.store(false,std::memory_order_release);
 if(!PrepareMLT(scene,*pCaster,nominal,crop,controller))return;
 MLTPreparedLease lease(controller,m_lastRenderCompleted);
 // Virtual dispatch keeps the spectral subclass on its NM/HWSS implementation.
 RasterizeScene(scene,crop,sequence);
 lease.Finish();
}
void MLTRasterizer::RasterizeSceneAnimationPrepared(const IScene& scene,const Scalar start,const Scalar end,
 const unsigned int frames,const bool fields,const bool invert,IRenderPreparationController& controller,
 const Rect* crop,const unsigned int* selected,IRasterizeSequence* sequence) const
{
 m_lastRenderCompleted.store(false,std::memory_order_release);
 if(!frames||(selected&&*selected>=frames)||!std::isfinite(start)||!std::isfinite(end))return;
 const unsigned count=selected?1:frames;
 for(unsigned i=0;i<count;++i) {
  const unsigned frame=selected?*selected:i;
  const Scalar nominal=start+(frames>1?Scalar(frame)*(end-start)/Scalar(frames-1):0);
  if(!PrepareMLT(scene,*pCaster,nominal,crop,controller)){m_lastRenderCompleted.store(false,std::memory_order_release);return;}
  MLTPreparedLease lease(controller,m_lastRenderCompleted);
  RasterizeSceneAnimation(scene,start,end,frames,fields,invert,crop,&frame,sequence);
  if(!lease.Finish()||!LastRenderCompleted())return;
 }
}
