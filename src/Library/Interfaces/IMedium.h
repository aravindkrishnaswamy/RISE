//////////////////////////////////////////////////////////////////////
//
//  IMedium.h - Interface for participating media
//
//  A medium describes the volumetric scattering and absorption
//  properties of a region of space.  It replaces the deprecated
//  IAtmosphere interface and aligns with Blender/Cycles' volume
//  architecture (VolumeShaderCoefficients, volume stack, etc.) for
//  future plugin compatibility.
//
//  Media can be attached to objects (interior medium) or to the
//  scene (global/world medium).  The ray caster uses the IORStack
//  to determine which medium a ray is currently traveling through.
//
//  Two concrete implementations are planned:
//    HomogeneousMedium  - constant coefficients (Stage 5A)
//    HeterogeneousMedium - spatially varying via IVolume (Stage 5B)
//
//  CORE PROPERTIES:
//    sigma_a  - absorption coefficient [1/m]
//    sigma_s  - scattering coefficient [1/m]
//    sigma_t  - extinction = sigma_a + sigma_s [1/m]
//    phase    - scattering direction distribution (IPhaseFunction)
//
//  KEY OPERATIONS:
//    GetCoefficients()     - query medium properties at a point
//    SampleDistance()       - free-flight distance sampling
//    EvalTransmittance()   - Beer-Lambert transmittance along a ray
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 31, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef IMEDIUM_
#define IMEDIUM_

#include "IReference.h"
#include "IPhaseFunction.h"
#include "../Utilities/Math3D/Math3D.h"
#include "../Utilities/Color/Color.h"
#include "../Utilities/Ray.h"

namespace RISE
{
	class ISampler;

	/// Coefficients at a point in the medium.
	/// Aligned with Cycles' VolumeShaderCoefficients
	/// (intern/cycles/kernel/integrator/shade_volume.h).
	struct MediumCoefficients
	{
		RISEPel sigma_t;		///< Extinction coefficient (absorption + scattering)
		RISEPel sigma_s;		///< Scattering coefficient
		RISEPel emission;		///< Volumetric emission (zero for non-emissive media)
	};

	/// Spectral (single-wavelength) variant of MediumCoefficients
	struct MediumCoefficientsNM
	{
		Scalar sigma_t;			///< Extinction at this wavelength
		Scalar sigma_s;			///< Scattering at this wavelength
		Scalar emission;		///< Emission at this wavelength
	};

	/// \brief Interface for participating media (volumes)
	///
	/// Replaces the deprecated IAtmosphere.  Media provide absorption,
	/// scattering, emission, and phase function information needed by
	/// the ray caster to perform volumetric path tracing.
	class IMedium : public virtual IReference
	{
	protected:
		IMedium(){};
		virtual ~IMedium(){};

	public:

		/// Upper bound on how many values ONE `SampleDistance` /
		/// `SampleDistanceNM` call may draw from its `ISampler` (DL-283).
		///
		/// A fixed-budget sampler (`SobolSampler`, 32 dimensions per
		/// stream) cannot absorb an open-ended draw sequence: the draws
		/// run past the stream into the NEXT stream, which a later
		/// vertex re-opens, so one Sobol' dimension drives two decisions
		/// on one path.  BDPT/VCM therefore give every distance
		/// sample drawn from a fixed-budget sampler its own block of
		/// streams sized from this bound
		/// (`BDPTUtilities::MediumDistanceStream`, whose static_assert
		/// ties the two together).  Homogeneous media draw exactly 1;
		/// heterogeneous delta tracking draws at most 2 per step and is
		/// capped at 1024 steps (HeterogeneousMedium.cpp asserts it).
		/// A new medium that needs more must raise this AND re-derive
		/// the stream layout, not silently exceed it.
		static const unsigned int kMaxSampleDistanceDraws = 2048;

		/// Query medium coefficients at a world-space point.
		/// Homogeneous media ignore the point argument.
		virtual MediumCoefficients GetCoefficients(
			const Point3& pt						///< [in] World-space position
			) const = 0;

		/// Spectral variant: coefficients at a point for a single wavelength
		virtual MediumCoefficientsNM GetCoefficientsNM(
			const Point3& pt,						///< [in] World-space position
			const Scalar nm							///< [in] Wavelength in nanometers
			) const = 0;

		/// Get the phase function for scattering in this medium
		/// \return Pointer to the phase function (never NULL for valid media)
		virtual const IPhaseFunction* GetPhaseFunction() const = 0;

		/// Sample a free-flight distance along a ray from origin.
		/// If the sampled distance is less than maxDist, a scatter event
		/// occurs and scattered is set to true.  Otherwise the ray
		/// passes through without scattering and scattered is false.
		/// \return Sampled distance along the ray
		virtual Scalar SampleDistance(
			const Ray& ray,							///< [in] Ray to sample along
			const Scalar maxDist,					///< [in] Maximum distance (e.g. to next surface)
			ISampler& sampler,						///< [in] Random number source
			bool& scattered							///< [out] True if scatter event occurred
			) const = 0;

		/// Spectral variant of SampleDistance
		virtual Scalar SampleDistanceNM(
			const Ray& ray,							///< [in] Ray to sample along
			const Scalar maxDist,					///< [in] Maximum distance
			const Scalar nm,						///< [in] Wavelength in nanometers
			ISampler& sampler,						///< [in] Random number source
			bool& scattered							///< [out] True if scatter event occurred
			) const = 0;

		/// Evaluate transmittance along a ray segment [0, dist).
		/// For homogeneous media: T = exp(-sigma_t * dist).
		/// \return Per-channel transmittance in [0, 1]
		virtual RISEPel EvalTransmittance(
			const Ray& ray,							///< [in] Ray direction (origin used for heterogeneous)
			const Scalar dist						///< [in] Distance along the ray
			) const = 0;

		/// Spectral variant of EvalTransmittance
		virtual Scalar EvalTransmittanceNM(
			const Ray& ray,							///< [in] Ray direction
			const Scalar dist,						///< [in] Distance along the ray
			const Scalar nm							///< [in] Wavelength in nanometers
			) const = 0;

		/// Is this medium spatially uniform?
		/// Returns true for homogeneous media.  Analogous to Cycles'
		/// volume_is_homogeneous() check on SD_HETEROGENEOUS_VOLUME flag.
		virtual bool IsHomogeneous() const = 0;

		/// Return the maximum distance a ray travels inside this medium.
		/// For unbounded media (global/world medium or homogeneous with
		/// no spatial extent), returns the input dist unchanged.
		/// For bounded media (heterogeneous with AABB, or homogeneous
		/// assigned to an object), clips to the medium's spatial boundary.
		///
		/// Used by shadow ray transmittance to avoid over-attenuating
		/// when the ray exits the medium before reaching the light.
		virtual Scalar ClipDistanceToBounds(
			const Ray& ray,							///< [in] Ray to test
			const Scalar dist						///< [in] Maximum distance to clip
			) const { return dist; }

		/// Result of distance sampling with explicit PDF
		struct DistanceSample
		{
			Scalar t;			///< Sampled distance along the ray
			bool scattered;		///< True if scatter event occurred
			Scalar pdf;			///< PDF of this distance sample
		};

		/// Sample a free-flight distance with explicit PDF.
		/// The PDF is needed for MIS between different sampling
		/// strategies (e.g., delta tracking vs equiangular).
		///
		/// Default implementation calls SampleDistance and computes
		/// the analytic PDF (correct for HomogeneousMedium):
		///   scatter:     pdf = sigma_t * exp(-sigma_t * t)
		///   no scatter:  pdf = exp(-sigma_t * maxDist)
		virtual DistanceSample SampleDistanceWithPdf(
			const Ray& ray,							///< [in] Ray to sample along
			const Scalar maxDist,					///< [in] Maximum distance
			ISampler& sampler						///< [in] Random number source
			) const
		{
			DistanceSample ds;
			ds.t = SampleDistance( ray, maxDist, sampler, ds.scattered );
			const MediumCoefficients coeff = GetCoefficients(
				Point3Ops::mkPoint3( ray.origin, ray.Dir() * ds.t ) );
			const Scalar sigma_t_max = fmax( fmax( coeff.sigma_t[0], coeff.sigma_t[1] ), coeff.sigma_t[2] );
			if( ds.scattered )
				ds.pdf = sigma_t_max * exp( -sigma_t_max * ds.t );
			else
				ds.pdf = exp( -sigma_t_max * maxDist );
			return ds;
		}

		/// Spectral variant of SampleDistanceWithPdf
		virtual DistanceSample SampleDistanceWithPdfNM(
			const Ray& ray,							///< [in] Ray to sample along
			const Scalar maxDist,					///< [in] Maximum distance
			const Scalar nm,						///< [in] Wavelength in nanometers
			ISampler& sampler						///< [in] Random number source
			) const
		{
			DistanceSample ds;
			ds.t = SampleDistanceNM( ray, maxDist, nm, sampler, ds.scattered );
			const MediumCoefficientsNM coeff = GetCoefficientsNM(
				Point3Ops::mkPoint3( ray.origin, ray.Dir() * ds.t ), nm );
			if( ds.scattered )
				ds.pdf = coeff.sigma_t * exp( -coeff.sigma_t * ds.t );
			else
				ds.pdf = exp( -coeff.sigma_t * maxDist );
			return ds;
		}

		/// Evaluate the delta tracking PDF at a given distance along
		/// a ray, without sampling.  Needed for MIS weight computation
		/// when an alternative sampling strategy (e.g., equiangular)
		/// provides the distance.
		///
		/// Default implementation uses the analytic homogeneous PDF:
		///   scatter:     pdf = sigma_t * exp(-sigma_t * t)
		///   no scatter:  pdf = exp(-sigma_t * maxDist)
		virtual Scalar EvalDistancePdf(
			const Ray& ray,							///< [in] Ray to evaluate along
			const Scalar t,							///< [in] Distance to evaluate PDF at
			const bool scattered,					///< [in] Whether this is a scatter event
			const Scalar maxDist					///< [in] Maximum distance (for no-scatter PDF)
			) const
		{
			const MediumCoefficients coeff = GetCoefficients(
				Point3Ops::mkPoint3( ray.origin, ray.Dir() * t ) );
			const Scalar sigma_t_max = fmax( fmax( coeff.sigma_t[0], coeff.sigma_t[1] ), coeff.sigma_t[2] );
			Scalar pdf;
			if( scattered )
				pdf = sigma_t_max * exp( -sigma_t_max * t );
			else
				pdf = exp( -sigma_t_max * maxDist );
			return pdf;
		}

		/// Spectral variant of EvalDistancePdf
		virtual Scalar EvalDistancePdfNM(
			const Ray& ray,							///< [in] Ray to evaluate along
			const Scalar t,							///< [in] Distance to evaluate PDF at
			const bool scattered,					///< [in] Whether this is a scatter event
			const Scalar maxDist,					///< [in] Maximum distance
			const Scalar nm							///< [in] Wavelength in nanometers
			) const
		{
			const MediumCoefficientsNM coeff = GetCoefficientsNM(
				Point3Ops::mkPoint3( ray.origin, ray.Dir() * t ), nm );
			Scalar pdf;
			if( scattered )
				pdf = coeff.sigma_t * exp( -coeff.sigma_t * t );
			else
				pdf = exp( -coeff.sigma_t * maxDist );
			return pdf;
		}

		/// Get the medium's world-space bounding box.
		/// Returns false for unbounded media (e.g., global homogeneous).
		/// Used by equiangular sampling to clip the integration domain.
		virtual bool GetBoundingBox(
			Point3& bbMin,							///< [out] AABB minimum corner
			Point3& bbMax							///< [out] AABB maximum corner
			) const { return false; }

		// Phase-A fire/smoke extension.  These default-safe virtuals are
		// deliberately appended at the absolute vtable tail so existing medium
		// implementations keep their historical slots.

		/// True only for a fire/smoke medium requiring optical-record preflight.
		virtual bool IsFireMedium() const { return false; }

		/// Kirchhoff source epsilon_lambda = sigma_a(lambda) B_lambda(T), in
		/// scene-length units.  Ordinary media have no thermal source.
		virtual Scalar GetThermalEmissionNM(
			const Point3& pt,
			const Scalar nm
			) const { return 0.0; }

		/// Natural logarithm of the deterministic NM distance density.  Unlike
		/// EvalDistancePdfNM this remains representable for optically thick
		/// segments and is used by mixed distance proposals.
		virtual Scalar EvalLogDistancePdfNM(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist,
			const Scalar nm
			) const
		{
			const MediumCoefficientsNM coeff = GetCoefficientsNM(
				Point3Ops::mkPoint3( ray.origin, ray.Dir() * t ), nm );
			if( coeff.sigma_t <= 0.0 ) {
				return scattered ? -RISE_INFINITY : 0.0;
			}
			return scattered
				? log( coeff.sigma_t ) - coeff.sigma_t * t
				: -coeff.sigma_t * maxDist;
		}

		/// Construct an immutable, wavelength-bound phase closure at a
		/// spectral collision.  The returned object captures every local
		/// constituent weight needed by Evaluate/Sample/Pdf/GetMeanCosine;
		/// those methods deliberately take no wavelength argument.  The caller
		/// owns the returned reference and must release it.  Ordinary media are
		/// unsupported by default and continue to use GetPhaseFunction().
		virtual const IPhaseFunction* MakePhaseClosure(
			const Point3& pt,
			const Scalar nm
			) const { return 0; }

		/// Raw scene-space thermal-emission importance W_m.  Zero means this
		/// medium has no volume-NEE endpoint strategy.
		virtual Scalar GetThermalEmissionImportance() const { return 0.0; }

		/// Watt-dimensioned cross-medium/light importance proxy
		/// A_m = 4*pi*s^2*W_m.
		virtual Scalar GetThermalEmissionPowerProxy() const { return 0.0; }

		/// Draw from this medium's wavelength-independent two-level thermal
		/// emission distribution.  `pdf` is p_m(y), per scene-volume unit.
		virtual bool SampleThermalEmission(
			ISampler& sampler,
			Point3& point,
			Scalar& pdf
			) const
		{
			pdf = 0.0;
			return false;
		}

		/// Evaluate this medium's wavelength-independent endpoint density p_m(y).
		virtual Scalar ThermalEmissionPdf( const Point3& point ) const
		{
			return 0.0;
		}

		/// Smallest positive p_m(y) over this medium's piecewise-constant
		/// emission bins.  Used during cross-medium preparation to prove that
		/// the labeled product q_m^V p_m remains representable.
		virtual Scalar GetMinimumPositiveThermalEmissionPdf() const
		{
			return 0.0;
		}

		/// Phase-B pre-NEE continuation capability. The returned reference is
		/// owned by the caller and must be retained unchanged through NEE and
		/// the later continuation sample. Unsupported by default. These methods
		/// remain at the absolute vtable tail for binary compatibility.
		virtual const IPhaseFunction* MakeContinuationPhaseClosurePel(
			const Point3& pt
			) const { return 0; }

		/// Wavelength-bound spectral continuation sibling.
		virtual const IPhaseFunction* MakeContinuationPhaseClosureNM(
			const Point3& pt,
			const Scalar nm
			) const { return 0; }

		/// Estimate the absorption-independent chemiluminescence source over
		/// one complete boundary-delimited medium segment.  Fire media own the
		/// reaction-lattice proposal from §7.1 step 3; transport supplies an
		/// independent sampler and accumulates the returned spectral-radiance
		/// estimate at MIS weight one.  Ordinary media have no chem source.
		///
		/// This virtual remains at the absolute vtable tail.  The segment
		/// endpoints are ray parameters and include the entire interval
		/// regardless of any separately sampled collision.
		virtual Scalar EstimateChemEmissionSegmentNM(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			const Scalar nm,
			ISampler& sampler
			) const { return 0.0; }

		// Phase-A step-7 Pel-preview factories and source.  These remain at
		// the absolute vtable tail.  The closure is immutable and point-bound;
		// its proposal density is exposed by IPhaseFunction::PdfProposal().
		virtual const IPhaseFunction* MakePhaseClosurePel(
			const Point3& pt
			) const { return 0; }

		virtual RISEPel GetThermalEmissionPel(
			const Point3& pt
			) const { return RISEPel( 0.0, 0.0, 0.0 ); }

		/// Deterministic channel transmittance used by the Pel fire collision
		/// estimator.  Ordinary media retain their historical evaluator; fire
		/// overrides with its knot-aligned deterministic quadrature.
		virtual RISEPel EvalDeterministicTransmittancePel(
			const Ray& ray,
			const Scalar dist
			) const { return EvalTransmittance( ray, dist ); }

		/// Versioned fire-optics identity and preflight result.  Ordinary media
		/// have no optical record; fire implementations keep returned strings
		/// alive for the lifetime of the medium.
		virtual const char* GetFireOpticsRecordId() const { return 0; }
		virtual bool FirePredictiveAllowed() const { return false; }
		virtual const char* GetFireRenderFidelityStatus(
			const bool /*predictiveRequested*/ ) const { return 0; }
		virtual unsigned int GetFireRenderReasonCodeCount(
			const bool /*predictiveRequested*/ ) const { return 0; }
		virtual const char* GetFireRenderReasonCode(
			const bool /*predictiveRequested*/,
			const unsigned int /*index*/ ) const { return 0; }
		virtual bool FireOpticsSupportsWavelengthRange(
			const Scalar /*minimumNM*/,
			const Scalar /*maximumNM*/ ) const { return false; }
		virtual bool IsTimeVaryingMedium() const { return false; }

		/// Returns the deterministic equiangular-strategy selection probability
		/// w_eq in [0, 0.5] for the ray segment [tStart, tEnd] within this
		/// medium; delta tracking receives (1 - w_eq) in [0.5, 1.0].
		/// Default returns 0.5 (classic equal mixture for homogeneous/unbounded
		/// media).  Heterogeneous media scale w_eq down with their MajorantGrid
		/// optical depth along [tStart, tEnd] so empty or optically thin cells
		/// preserve surface-transmission survival instead of suffering 50%
		/// zero-contribution path death.  Shared identically between collision
		/// marches and VolumeEmissionNEE.  Appended at the absolute vtable tail.
		virtual Scalar EvalEquiangularStrategyWeight(
			const Ray& /*ray*/,
			const Scalar /*tStart*/,
			const Scalar /*tEnd*/
			) const { return 0.5; }

		/// Scalar Pel distance-proposal extinction for fire/smoke media:
		/// average of the three RGB extinction channels, clamped non-negative.
		static inline Scalar PelProposalExtinction( const RISEPel& sigmaT )
		{
			return fmax( Scalar(0.0), (sigmaT[0] + sigmaT[1] + sigmaT[2]) * (Scalar(1.0) / Scalar(3.0)) );
		}

		/// Natural logarithm of the deterministic Pel distance density.
		/// Remains representable at arbitrarily high optical depths so
		/// log-domain <PelTag> scatter/survival weights never underflow.
		/// Subclasses with analytic or high-tau optical-depth integrators
		/// override this directly; the default delegates to EvalDistancePdf
		/// so custom heterogeneous media remain exact.
		/// Appended at the absolute vtable tail.
		virtual Scalar EvalLogDistancePdf(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist
			) const
		{
			const Scalar pdf = EvalDistancePdf( ray, t, scattered, maxDist );
			return ( pdf > 0.0 ) ? log( pdf ) : -RISE_INFINITY;
		}

		/// True when this medium has non-zero active volumetric emission in the
		/// requested transport domain (thermal emission above m_thermalCutoffKelvin,
		/// or spectral chemiluminescence when spectralDomain is true).
		/// Defaults to IsFireMedium() so custom fire test media retain active
		/// emission; MultichannelHeterogeneousMedium overrides this so cool
		/// non-emissive fire media (e.g. 300-373.15 K Mie steam) return false,
		/// permitting BDPT/VCM/MLT transport and AutoRasterizer probing.
		/// Appended at the absolute vtable tail.
		virtual bool HasActiveVolumeEmission(
			const bool /*spectralDomain*/
			) const { return IsFireMedium(); }

		/// Phase 4.1: callback supplying the MIS weight w_march(t, pt) in [0, 1]
		/// for competing chemiluminescence segment integrals.
		typedef Scalar (*ChemSegmentWeightCallback)(
			const Scalar sampleT,
			const Point3& worldPt,
			void* userData );

		/// Phase 4.1: spectral chemiluminescence volume-emission source and CDF
		/// (CH*/C2*/CO2*).  Appended strictly at the absolute vtable tail;
		/// ordinary media have zero chem emission.
		virtual Scalar GetChemEmissionNM(
			const Point3& /*pt*/,
			const Scalar /*nm*/
			) const { return 0.0; }

		virtual Scalar GetChemEmissionImportance() const { return 0.0; }
		virtual Scalar GetChemEmissionPowerProxy() const { return 0.0; }
		virtual bool SampleChemEmission(
			ISampler& /*sampler*/,
			Point3& /*point*/,
			Scalar& pdf
			) const { pdf = 0.0; return false; }
		virtual Scalar ChemEmissionPdf( const Point3& /*point*/ ) const { return 0.0; }
		virtual Scalar GetMinimumPositiveChemEmissionPdf() const { return 0.0; }

		/// Phase 4.1: MIS-weighted absorption-independent chemiluminescence
		/// segment estimator.  When `weightFn == 0` (camera rays, non-competing
		/// segments, or media with zero chem NEE importance), delegates directly
		/// to EstimateChemEmissionSegmentNM so exact 2-pt Gauss-Legendre on
		/// non-competing rays is preserved bit-for-bit.  Optional
		/// `competingSplitDist` splits quadrature panels cleanly at an
		/// alpha-passthrough boundary (`firstAlphaPassRange`); callers guarantee
		/// `weightFn(t, pt) == 1.0` identically for `t >= competingSplitDist`,
		/// so implementations may skip invoking `weightFn` on panels with
		/// `a >= competingSplitDist`.
		/// Appended strictly at the absolute vtable tail.
		virtual Scalar EstimateChemEmissionSegmentWeightedNM(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			const Scalar nm,
			ISampler& sampler,
			const ChemSegmentWeightCallback weightFn,
			void* userData,
			const Scalar competingSplitDist = RISE_INFINITY
			) const
		{
			(void)userData;
			(void)competingSplitDist;
			if( !weightFn || GetChemEmissionImportance() <= 0.0 ) {
				return EstimateChemEmissionSegmentNM(
					ray, segmentStart, segmentEnd, nm, sampler );
			}
			return 0.0;
		}

		/// Phase 4.2: shared-ray 4-wavelength HWSS chemiluminescence segment
		/// estimator.  Evaluates up to 4 wavelengths simultaneously using one
		/// shared panel traversal, shared sampleT, and incremental optical depth.
		/// Appended strictly at the absolute vtable tail.
		virtual void EstimateChemEmissionSegmentWeightedHWSS(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			const Scalar nms[4],
			const bool active[4],
			ISampler& sampler,
			const ChemSegmentWeightCallback weightFn,
			void* userData,
			const Scalar competingSplitDist,
			Scalar outEmission[4]
			) const
		{
			for( unsigned int w = 0; w < 4u; ++w ) {
				outEmission[w] = active[w]
					? EstimateChemEmissionSegmentWeightedNM(
						ray, segmentStart, segmentEnd, nms[w], sampler,
						weightFn, userData, competingSplitDist )
					: Scalar( 0.0 );
			}
		}

		/// Phase 4.1: true iff this medium implements MIS-weighted chem march
		/// (`EstimateChemEmissionSegmentWeightedNM`).  LightSampler admits a
		/// medium to `chemEmissionMedia` only when this returns true, so a
		/// custom IMedium that opts into GetChemEmissionImportance() without
		/// overriding weighted march cannot silently drop w_march energy.
		/// Appended strictly at the absolute vtable tail.
		virtual bool SupportsWeightedChemEmissionSegment() const { return false; }

	};
}

#endif
