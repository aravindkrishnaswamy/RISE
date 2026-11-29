//////////////////////////////////////////////////////////////////////
//
//  AnimationTemporalConfig.h - How an animation's frames relate in
//    time: the per-frame sample-pattern policy and the optional
//    temporal stabilisation of the denoised frames.
//
//  Authored in the `animation_options` chunk (`sample_seed`,
//  `temporal_filter`, `temporal_frames`, `temporal_tolerance`) and
//  handed to the rasterizer by the Job before each `renderanimation`.
//  Still renders (`render`) never read it.  Guidance and measurements:
//  docs/RENDERING_INTEGRATORS.md, "Animation frames".
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 28, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef ANIMATION_TEMPORAL_CONFIG_
#define ANIMATION_TEMPORAL_CONFIG_

#include <cstdint>

namespace RISE
{
	//! Which sample pattern each animation frame draws.
	enum class AnimationSampleSeed
	{
		Fixed = 0,	///< The same pattern every frame (default): the steadiest noise
		Frame = 1	///< An independent, deterministic pattern per frame index
	};

	//! Temporal stabilisation applied to the frames of a `renderanimation`.
	enum class AnimationTemporalFilter
	{
		None = 0,		///< Every frame stands alone (default)
		Smooth = 1		///< Gated temporal average of the denoised frames (TemporalStabilizer)
	};

	struct AnimationTemporalConfig
	{
		AnimationSampleSeed		sampleSeed = AnimationSampleSeed::Fixed;
		AnimationTemporalFilter	filter = AnimationTemporalFilter::None;

		//! Upper bound on the frames a pixel's history averages (>= 1).
		unsigned int			historyFrames = 8;

		//! Smallest relative luminance change (between a frame's own denoised
		//! estimate and the history, over 5x5 boxes) at which the history is
		//! distrusted.  Per pixel the threshold rises with the pixel's measured
		//! frame-to-frame noise up to 4x this; the gate closes fully at twice
		//! the threshold (TemporalStabilizer.h).
		double					tolerance = 0.1;

		//! Bumped by the Job at the start of every animation render, so a
		//! history never carries over from one `renderanimation` to the next.
		std::uint64_t			sequenceSerial = 0;
	};
}

#endif
