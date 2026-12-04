//////////////////////////////////////////////////////////////////////
//
//  TemporalStabilizer.h - Gated temporal accumulation for animation
//    frames (docs/RENDERING_INTEGRATORS.md, "Animation frames").
//
//  OIDN's RT filter denoises each frame on its own and is not
//  temporally stable (extlib/oidn/source/README.md, "RT"): at the
//  sample counts animations are rendered at, its residual error is a
//  low-frequency blotch pattern that changes every frame, which reads
//  as shimmer on smooth, slowly moving surfaces.  This stage carries a
//  per-pixel history from frame to frame and averages a pixel's frames
//  while the pixel still shows the same surface in the same light:
//
//    - geometry gate: the first-hit albedo and normal guides (the AOVs
//      OIDN already uses) must agree with the previous frame's at the
//      same pixel -- a moved surface, a disocclusion or a sliding
//      silhouette closes it (eroded over 3x3, so the edges of motion do
//      not trail);
//    - colour gate: the frame's own estimate (its single-frame
//      denoised result) must agree with the history's output, compared
//      over 5x5 boxes, within a tolerance that tracks the pixel's own
//      measured frame-to-frame noise (2.5 sigma, clamped to
//      [tolerance, 4 x tolerance]) -- a moving shadow, highlight or
//      caustic on a static surface closes it;
//    - where the guides are blind (a delta first hit: glass, a mirror, a
//      water surface reports a white guide albedo that stays put while
//      what is seen through it moves), a stricter colour gate: per pixel
//      and per channel the history's output must lie within the range
//      the estimate spans over the 3x3 neighbourhood and vice versa,
//      within `tolerance` (an edge that moved a pixel or more closes it),
//      and the noise estimate learns only from changes accepted in full.
//      Without it the 5x5 boxes let a thin moving edge into the history
//      and the threshold ratcheted up under persistent motion: a trail of
//      lines behind objects moving behind glass.  Other pixels are
//      untouched by this rule.
//
//  The accepted history length per pixel is capped (historyFrames), so
//  a slow change lags by at most that many frames.  There is no
//  reprojection: the stage stabilises what stands still in screen space
//  (static camera), and leaves what moves to the single-frame result.
//  Motion-vector reprojection is designed, not built (same doc).
//
//  Pure float buffers in, float buffers out: deterministic, no
//  threads, unit-tested in tests/TemporalStabilizerTest.cpp.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 28, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef TEMPORAL_STABILIZER_
#define TEMPORAL_STABILIZER_

#include <cstdint>
#include <vector>

namespace RISE
{
	namespace Implementation
	{
		class TemporalStabilizer
		{
		public:
			struct Settings
			{
				unsigned int historyFrames = 8;		///< cap on the frames a pixel averages (>= 1)
				float tolerance = 0.1f;				///< relative luminance change that starts closing the colour gate
			};

			struct FrameStats
			{
				bool hadHistory = false;			///< false on the first frame of a sequence
				double meanHistory = 0;				///< mean frames averaged per pixel (1 = none)
				double openFraction = 0;			///< fraction of pixels whose gate was fully open
			};

			TemporalStabilizer();

			//! Forget the history (next frame starts a new sequence).
			void Reset();

			//! True when `frame` directly follows the stored history of the
			//! same sequence at the same size.
			bool Continues( std::uint64_t sequence, unsigned int frame,
				unsigned int width, unsigned int height ) const;

			//! Computes this frame's per-pixel history weights.  `estimate`
			//! is the frame's own clean-ish estimate (its single-frame
			//! denoised colour, RGB float); `albedo` / `normal` the first-hit
			//! guides (RGB / XYZ float, either may be null).  Starts a new
			//! history when the frame does not continue the stored one.
			void BeginFrame(
				std::uint64_t sequence, unsigned int frame,
				unsigned int width, unsigned int height,
				const float* estimate,
				const float* albedo,
				const float* normal,
				const Settings& settings );

			//! Blends `rgb` (in/out, RGB float) with the history using the
			//! weights from BeginFrame and stores the result as the new
			//! history.
			void Accumulate( float* rgb );

			//! Records the frame's final output (RGB float), the reference the
			//! next frame's colour gate compares against.
			void SetReference( const float* rgb );

			const FrameStats& Stats() const { return stats; }

		private:
			bool valid;
			std::uint64_t sequence;
			unsigned int lastFrame;
			unsigned int width, height;

			std::vector<float> history;		///< accumulated colour (RGB)
			std::vector<float> count;		///< frames in the history per pixel
			std::vector<float> reference;	///< previous output (RGB) for the colour gate
			std::vector<float> prevAlbedo;	///< previous frame's albedo guide (RGB), empty if none
			std::vector<float> prevNormal;	///< previous frame's normal guide (XYZ), empty if none
			std::vector<float> gate;		///< this frame's gate [0,1] per pixel
			std::vector<float> noise;		///< per-pixel frame-to-frame relative noise of the estimate
			std::vector<float> scratch;
			FrameStats stats;
			unsigned int historyCap;
		};
	}
}

#endif
