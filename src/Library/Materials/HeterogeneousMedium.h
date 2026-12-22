//////////////////////////////////////////////////////////////////////
//
//  HeterogeneousMedium.h - Heterogeneous (spatially varying)
//    participating medium using delta tracking
//
//  Implements a spatially varying medium where density is driven by
//  a volume dataset (IVolumeAccessor).  The absorption and scattering
//  coefficients at any point are:
//    sigma_a(x) = density(x) * max_sigma_a
//    sigma_s(x) = density(x) * max_sigma_s
//  where density(x) is looked up from the volume (range [0, 1]).
//
//  DISTANCE SAMPLING: Delta tracking (Woodcock tracking)
//    Uses a majorant sigma_t_max = max(max_sigma_a + max_sigma_s)
//    (the maximum possible extinction when density=1).  At each
//    step along the ray, a null collision occurs if the local
//    sigma_t is less than the majorant.
//
//    Reference: Woodcock et al. 1965, "Techniques used in the GEM
//    code for Monte Carlo neutronics calculations".
//    Aligned with Blender/Cycles delta tracking in
//    volume_sample_distance() (shade_volume.h).
//
//  TRANSMITTANCE: Ratio tracking
//    Unbiased transmittance estimate using the same majorant.
//    At each step, the running transmittance is multiplied by
//    (1 - sigma_t_local / sigma_t_majorant).
//
//    Reference: Novak et al. 2014, "Residual Ratio Tracking for
//    Estimating Attenuation in Participating Media".
//
//  COORDINATE MAPPING:
//    The volume exists in world space within an axis-aligned
//    bounding box (AABB).  World points are mapped to volume
//    coordinates via:
//      vol_x = ((world_x - min_x) / extent_x - 0.5) * width
//    which maps the AABB to the centered coordinate system used
//    by RISE's Volume<T> / VolumeAccessor classes.  Points outside
//    the AABB have zero density (vacuum).
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 31, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef HETEROGENEOUS_MEDIUM_
#define HETEROGENEOUS_MEDIUM_

#include "../Interfaces/IMedium.h"
#include "../Interfaces/IScalarPainter.h"
#include "../Interfaces/IFunction1D.h"
#include "../Interfaces/IVolumeAccessor.h"
#include "../Utilities/Reference.h"
#include "../Utilities/ISampler.h"
#include "../Utilities/Color/ColorMath.h"
#include "../Utilities/Color/RGBSpectra.h"
#include "../Utilities/MajorantGrid.h"
#include <string>
#include <functional>
#include "../Utilities/AliasTable.h"
#include "../Utilities/FireOptics.h"
#include <vector>
#include <utility>

namespace RISE
{
	class Job;
	namespace Implementation {
		struct FireSequencePreparedFrame;
		class FireSequencePreparationController;
	}
	/// \brief Heterogeneous participating medium driven by a volume dataset
	///
	/// Density is looked up from an IVolumeAccessor and scaled by
	/// user-specified maximum coefficients.  Uses delta tracking for
	/// distance sampling and ratio tracking for transmittance.
	class HeterogeneousMedium :
		public virtual IMedium,
		public virtual Implementation::Reference
	{
	protected:
		RISEPel m_max_sigma_a;				///< Max absorption coefficient [1/m]
		RISEPel m_max_sigma_s;				///< Max scattering coefficient [1/m]
		RISEPel m_max_sigma_t;				///< Max extinction = max_sigma_a + max_sigma_s
		RISEPel m_emission;					///< Volumetric emission (constant, not density-modulated)
		/// `m_emission` uplifted as the reference ILLUMINANT (Stage C
		/// slice 2), built at construction -- `m_emission` has no
		/// mutator on this class.  Volume emission is a SOURCE term, so
		/// on the NM path it must carry the D65 shape every other source
		/// in the engine now carries; it used to be projected with
		/// `ColorMath::Luminance`, one flat scalar at every wavelength,
		/// which resolves to (1.205, 0.948, 0.909) on this film and
		/// rendered a coloured emissive volume GREY.  Cached because
		/// `GetCoefficientsNM` runs per delta-tracking step.
		RGBIlluminantSpectrum m_emissionSpectrum;
		Scalar m_sigma_t_majorant;			///< Max channel of max_sigma_t (for delta tracking)

		const IPhaseFunction* m_pPhase;		///< Phase function (ref-counted)
		IVolumeAccessor* m_pAccessor;		///< Density field accessor (ref-counted)
		MajorantGrid* m_pMajorantGrid;		///< Per-cell majorant grid for DDA tracking

		/// World-space bounding box
		Point3 m_bboxMin;
		Point3 m_bboxMax;
		Vector3 m_bboxExtent;				///< bbox_max - bbox_min

		/// Volume dimensions (for coordinate mapping)
		unsigned int m_volWidth;
		unsigned int m_volHeight;
		unsigned int m_volDepth;
		// Fire placeholders retain their identity for late binding. Until a
		// source arrives even the shared DDA and PDF paths must see vacuum.
		bool m_bound = true;

		/// Compute ray-AABB intersection (entry/exit distances).
		/// Returns false if the ray misses the box entirely.
		bool IntersectBBox(
			const Ray& ray,						///< [in] Ray to test
			Scalar& tEntry,						///< [out] Entry distance (may be 0 if origin inside)
			Scalar& tExit						///< [out] Exit distance
			) const;

		/// Deterministic optical depth via accessor-knot-aligned DDA +
		/// Gauss-Legendre quadrature.
		///
		/// Computes integral_0^targetDist sigma_t_eff * density(s) ds
		/// by Amanatides-Woo DDA traversal that splits the ray at
		/// accessor knot planes (integer coordinates in the centered
		/// accessor coordinate system).  This ensures each GL panel
		/// stays within one interpolation stencil region regardless
		/// of volume dimension parity.  7-point Gauss-Legendre
		/// quadrature is exact for polynomials up to degree 13,
		/// covering all supported accessor types: nearest-neighbor
		/// (degree 0), trilinear (degree 3 along ray), and
		/// Catmull-Rom tricubic (degree 9 along ray).  Fire media also
		/// split panels at the roots of T(t)-700/900, so each panel's
		/// carbon*phi(T) integrand is polynomial through degree 12.
		///
		/// This is used by EvalDistancePdf to provide a deterministic
		/// technique density for MIS, avoiding the stochastic ratio
		/// tracking path through EvalTransmittance.
		/// The chromatic fire overload evaluates sigma_t(nm) at the same
		/// nodes and medium-specific root-split panels.
		Scalar EvalDeterministicOpticalDepth(
			const Ray& ray,
			const Scalar targetDist,
			const Scalar sigma_t_eff
			) const;

		Scalar EvalDeterministicOpticalDepthNM(
			const Ray& ray,
			const Scalar targetDist,
			const Scalar nm
			) const;

		Scalar EvalDeterministicOpticalDepthPelChannel(
			const Ray& ray,
			const Scalar targetDist,
			const unsigned int channel
			) const;

		Scalar EvalDeterministicOpticalDepthImpl(
			const Ray& ray,
			const Scalar targetDist,
			const Scalar sigma_t_eff,
			const bool spectral,
			const Scalar nm,
			const int pelChannel
			) const;

		/// Accessor-coordinate offset used by the deterministic knot walk.
		/// The legacy volume mapping uses dim/2; painter-baked fire channels
		/// override this because their integer samples denote voxel centres.
		virtual Scalar InterpolationAccessorOffset(
			const unsigned int dimension
			) const;

		/// Optional exact fast path for the spectral deterministic optical
		/// depth (EvalDeterministicOpticalDepthNM).  Returns false when the
		/// medium has none, in which case the generic quadrature runs.
		virtual bool EvalDeterministicOpticalDepthNMFast(
			const Ray& ray,
			const Scalar targetDist,
			const Scalar nm,
			Scalar& tau
			) const
		{
			return false;
		}

		/// Generic 7-point Gauss-Legendre quadrature of one knot-cell piece,
		/// split at AppendOpticalDepthBreakpoints roots.
		Scalar IntegrateOpticalDepthCellGL(
			const Ray& ray,
			const Scalar tBegin,
			const Scalar tEnd,
			const bool spectral,
			const Scalar nm,
			const int pelChannel
			) const;

		/// Add medium-specific, strictly interior quadrature breakpoints for
		/// one interpolation cell.  Ordinary heterogeneous media have none.
		virtual void AppendOpticalDepthBreakpoints(
			const Ray& ray,
			const Scalar tBegin,
			const Scalar tEnd,
			std::vector<Scalar>& breakpoints
			) const;

		/// Scalar majorant used by the NM tracker.  Fire overrides this with
		/// the locked conservative max over the visible wavelength interval.
		virtual Scalar SpectralTrackingMajorant( const Scalar nm ) const;

		/// Scalar majorant used by the RGB tracker.  Ordinary media retain the
		/// historical max-channel coefficient; fire uses a conservative visible-
		/// band bound for its projected coefficients.
		virtual Scalar PelTrackingMajorant() const;

		/// Scalar Pel distance-proposal extinction for tracking and distance PDFs.
		/// Ordinary heterogeneous media use max(sigma_R, sigma_G, sigma_B); fire media
		/// override with PelProposalExtinction(sigmaT) = max(0, (R+G+B)/3).
		virtual Scalar PelProposalScalar( const RISEPel& sigmaT ) const
		{
			return ColorMath::MaxValue( sigmaT );
		}

		/// Construct the tracking substrate without an accessor.  Used by
		/// derived baked media that must create their channel accessors after
		/// base construction, then install a derived extinction accessor.
		HeterogeneousMedium(
			const Scalar trackingSigmaT,
			const IPhaseFunction& phase,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax
			);

		/// Install the accessor used by the shared delta/ratio-tracking code
		/// and build its immutable per-cell majorant grid.
		void InitializeTrackingAccessor( IVolumeAccessor& accessor );

		/// Variant for derived media whose tracking field is nonlinear in
		/// multiple channels.  The separate majorant accessor supplies a
		/// conservative phi-sup field while `accessor` remains the exact
		/// local extinction queried by tracking and quadrature.
		void InitializeTrackingAccessor(
			IVolumeAccessor& accessor,
			IVolumeAccessor& majorantAccessor
			);

		virtual ~HeterogeneousMedium();

	public:
		/// Look up density [0,1] at a world-space point.
		/// Returns 0 for points outside the bounding box.
		/// Public to allow DDA visitors to query density.
		Scalar LookupDensity(
			const Point3& worldPt				///< [in] World-space point
			) const;

		/// Construct a heterogeneous medium.
		/// The phase function and accessor are addref'd.
		HeterogeneousMedium(
			const RISEPel& max_sigma_a,			///< [in] Max absorption coefficient
			const RISEPel& max_sigma_s,			///< [in] Max scattering coefficient
			const IPhaseFunction& phase,		///< [in] Phase function for scattering
			IVolumeAccessor& accessor,			///< [in] Density field accessor (bound to volume)
			const unsigned int volWidth,		///< [in] Volume width in voxels
			const unsigned int volHeight,		///< [in] Volume height in voxels
			const unsigned int volDepth,		///< [in] Volume depth in voxels
			const Point3& bboxMin,				///< [in] World-space AABB minimum corner
			const Point3& bboxMax				///< [in] World-space AABB maximum corner
			);

		/// Construct with emission
		HeterogeneousMedium(
			const RISEPel& max_sigma_a,			///< [in] Max absorption coefficient
			const RISEPel& max_sigma_s,			///< [in] Max scattering coefficient
			const RISEPel& emission,			///< [in] Volumetric emission
			const IPhaseFunction& phase,		///< [in] Phase function for scattering
			IVolumeAccessor& accessor,			///< [in] Density field accessor (bound to volume)
			const unsigned int volWidth,		///< [in] Volume width in voxels
			const unsigned int volHeight,		///< [in] Volume height in voxels
			const unsigned int volDepth,		///< [in] Volume depth in voxels
			const Point3& bboxMin,				///< [in] World-space AABB minimum corner
			const Point3& bboxMax				///< [in] World-space AABB maximum corner
			);

		MediumCoefficients GetCoefficients(
			const Point3& pt
			) const override;

		MediumCoefficientsNM GetCoefficientsNM(
			const Point3& pt,
			const Scalar nm
			) const override;

		const IPhaseFunction* GetPhaseFunction() const override;
		const IPhaseFunction* MakeContinuationPhaseClosurePel(
			const Point3& pt ) const override
		{
			if( m_pPhase ) m_pPhase->addref();
			return m_pPhase;
		}
		const IPhaseFunction* MakeContinuationPhaseClosureNM(
			const Point3& pt, const Scalar nm ) const override
		{
			if( m_pPhase ) m_pPhase->addref();
			return m_pPhase;
		}

		Scalar SampleDistance(
			const Ray& ray,
			const Scalar maxDist,
			ISampler& sampler,
			bool& scattered
			) const override;

		Scalar SampleDistanceNM(
			const Ray& ray,
			const Scalar maxDist,
			const Scalar nm,
			ISampler& sampler,
			bool& scattered
			) const override;

		RISEPel EvalTransmittance(
			const Ray& ray,
			const Scalar dist
			) const override;
		RISEPel ForTest_EvalTransmittanceWithFixedRandom(
			const Ray& ray,
			const Scalar dist,
			const Scalar fixedRandom,
			unsigned long long& candidateSteps
			) const;

		RISEPel EvalDeterministicTransmittancePel(
			const Ray& ray,
			const Scalar dist
			) const override;

		Scalar EvalTransmittanceNM(
			const Ray& ray,
			const Scalar dist,
			const Scalar nm
			) const override;

		Scalar ForTest_EvalTransmittanceNMWithFixedRandom(
			const Ray& ray,
			const Scalar dist,
			const Scalar nm,
			const Scalar fixedRandom,
			unsigned long long& candidateSteps
			) const;

		bool IsHomogeneous() const override;

		Scalar ClipDistanceToBounds(
			const Ray& ray,
			const Scalar dist
			) const override;

		DistanceSample SampleDistanceWithPdf(
			const Ray& ray,
			const Scalar maxDist,
			ISampler& sampler
			) const override;

		DistanceSample SampleDistanceWithPdfNM(
			const Ray& ray,
			const Scalar maxDist,
			const Scalar nm,
			ISampler& sampler
			) const override;

		Scalar EvalDistancePdf(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist
			) const override;

		Scalar EvalLogDistancePdf(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist
			) const override;

		Scalar EvalDistancePdfNM(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist,
			const Scalar nm
			) const override;

		Scalar EvalLogDistancePdfNM(
			const Ray& ray,
			const Scalar t,
			const bool scattered,
			const Scalar maxDist,
			const Scalar nm
			) const override;

		bool GetBoundingBox(
			Point3& bbMin,
			Point3& bbMax
			) const override;

		Scalar EvalEquiangularStrategyWeight(
			const Ray& ray,
			const Scalar tStart,
			const Scalar tEnd
			) const override;
	};

	/// Painter-baked Phase-A fire/smoke medium carrying carbon and optional
	/// condensed-organic concentrations [g/m^3], plus temperature [K], on one
	/// shared trilinear lattice.
	///
	/// The NM path uses the wavelength-dependent §4.1/§4.3 laws.  Pel is the
	/// signed-response projection specified for the approximate Phase-A preview.
	class MultichannelHeterogeneousMedium :
		public HeterogeneousMedium
	{
	public:
		enum EffectiveAbsorptionAblation
		{
			NoEffectiveAbsorptionAblation = 0,
			FixtureMagnitudeBaseline,
			PresetMagnitudeOnly,
			PresetTiltOnly
		};

	public:
		struct SequenceSourceBinding {
			std::string cacheRoot, simulation, output, cacheKey, cacheEpoch;
			std::array<std::string,9> channels;
			bool chemModelNone = false;
			bool isV2 = false;
			Scalar thermalCutoffKelvin = 0.0;
			Scalar chemScale = 1.0;
		};
	protected:
		SequenceSourceBinding m_sequenceSource;
		void SwapSequenceState(MultichannelHeterogeneousMedium& other);
		IVolumeAccessor* m_pCarbonAccessor;
		IVolumeAccessor* m_pTemperatureAccessor;
		IVolumeAccessor* m_pCondensedAccessor;
		IVolumeAccessor* m_pSteamAccessor;
		IVolumeAccessor* m_pChemAccessor[3];
		const IFunction1D* m_pChemSPD[3];
		Scalar m_chemIntervalMin[3];
		Scalar m_chemIntervalMax[3];
		Scalar m_chemSPDArea[3];
		bool m_exactChemQuadrature;
		FireOpticsPreset m_optics;
		FireFidelityEvaluation m_previewFidelity;
		FireFidelityEvaluation m_predictiveFidelity;
		bool m_hasNonzeroCondensedInventory;
		Scalar m_sceneUnitMeters;
		Scalar m_sootEm;
		Scalar m_sootDensity;
		Scalar m_sootAlbedoHot;
		Scalar m_sootGHot;
		Scalar m_smokeKmCarbon;
		Scalar m_smokeNCarbon;
		Scalar m_smokeAlbedoCarbon;
		Scalar m_smokeGCarbon;
		Scalar m_smokeKmCond;
		Scalar m_smokeNCond;
		Scalar m_smokeAlbedoCond;
		Scalar m_smokeGCond;
		Scalar m_steamKm;
		Scalar m_steamN;
		Scalar m_steamAlbedo;
		Scalar m_steamG;
		Scalar m_hotAbsorptionMass633;
		Scalar m_hotExtinctionMass633;
		/// Pel hot-soot extinction per unit carbon mass at 633 nm:
		/// absorption/(1-m_sootAlbedoHot).  The single hot-extinction
		/// definition for the Pel path (GetCoefficients, fast optical depth,
		/// PelTrackingMajorant).
		Scalar m_hotPelExtinctionMass633;
		Scalar m_coolExtinctionMass633;
		Scalar m_condExtinctionMass633;
		Scalar m_steamExtinctionMass633;
		RISEPel m_pelResponseMass;
		RISEPel m_pelHotMean;
		RISEPel m_pelCoolMean;
		RISEPel m_pelCondMean;
		RISEPel m_pelSteamMean;
		Scalar m_samplingHotMass;
		Scalar m_samplingCoolMass;
		Scalar m_samplingCondMass;
		Scalar m_samplingSteamMass;
		Scalar m_thermalCutoffKelvin;
		Scalar m_chemScale;
		bool m_useV2PelThermalEmission;
		EffectiveAbsorptionAblation m_effectiveAbsorptionAblation;

		struct EmissionCell
		{
			AliasTable binAlias;
			std::vector<unsigned int> binIndices;
		};
		AliasTable m_emissionCellAlias;
		std::vector<EmissionCell> m_emissionCells;
		std::vector<double> m_emissionBinWeights;
		std::vector<double> m_emissionBinProbabilities;
		Vector3 m_emissionBinSize;
		Scalar m_thermalEmissionImportance;
		Scalar m_minPositiveThermalEmissionPdf;
		AliasTable m_chemEmissionCellAlias;
		std::vector<EmissionCell> m_chemEmissionCells;
		std::vector<double> m_chemEmissionBinWeights;
		std::vector<double> m_chemEmissionBinProbabilities;
		Scalar m_chemEmissionImportance;
		Scalar m_minPositiveChemEmissionPdf;
		unsigned long long m_fireMajorantGeneration;
		unsigned long long m_fireEmissionGeneration;

		/// Per-frame flat copy of the baked channels for the render hot path.
		/// One padded voxel record holds every channel the extinction and
		/// emission laws read, so a lookup does a single cell-index/weight
		/// computation and one contiguous 8-corner fetch.  Values are copied
		/// from the accessors at integer coordinates (double precision), so
		/// the trilinear result is the accessor result.  The padding ring is
		/// zero, matching the accessors' out-of-range value.
		struct FlatVoxel
		{
			Scalar carbon;
			Scalar temperature;
			Scalar condensed;
			Scalar steam;
		};
		struct FlatChemVoxel
		{
			Scalar band[3];
			Scalar pad;
		};
		std::vector<FlatVoxel> m_flat;
		std::vector<FlatChemVoxel> m_flatChem;
		std::vector<unsigned char> m_flatCellOccupied;	///< carbon/condensed/steam nonzero at any of a cell's 8 corners
		std::vector<unsigned char> m_flatCellChemOccupied;
		bool m_flatCurrent;
		bool m_hasAnyExtinction = true;	///< true iff any cell in m_flatCellOccupied is nonzero (carbon/condensed/steam > 0)
		bool m_hasAnyChemEmission = false;	///< true iff any cell in m_flatCellChemOccupied is nonzero
		/// Unique id naming the current optics/ablation state, used to key
		/// the per-thread wavelength-constant cache.
		unsigned long long m_opticsEpoch;

		struct NMOptics
		{
			Scalar hotAbsorptionMass;
			Scalar oneMinusHotAlbedo;
			Scalar coolExtinctionMass;
			Scalar coolAlbedo;
			Scalar condExtinctionMass;
			Scalar condAlbedo;
			Scalar steamExtinctionMass;
			Scalar steamAlbedo;
			bool supported;
		};
		NMOptics OpticsAtNM( const Scalar nm ) const;
		void BuildFlatGrids();
		bool FetchFlat(
			const Point3& worldPt,
			Scalar& carbon,
			Scalar& temperature,
			Scalar& condensed,
			Scalar& steam
			) const;
		void FetchCarbonTemperatureCondensedSteam(
			const Point3& worldPt,
			Scalar& carbon,
			Scalar& temperature,
			Scalar& condensed,
			Scalar& steam
			) const;
		bool FetchFlatChem(
			const Point3& worldPt,
			Scalar (&bands)[3]
			) const;
		Scalar ThermalEmissionFromState(
			const Scalar carbon,
			const Scalar temperature,
			const Scalar condensed,
			const Scalar steam,
			const Scalar nm
			) const;
		bool m_fireDerivedStructuresCurrent;
		bool m_forTestBlockFireDerivedRebuild;
		bool m_valid;
		bool m_sequenceBacked;
		bool m_dynamicScalarSources = false;
		const IScalarPainter* m_scalarSources[7]{};
		std::vector<std::pair<const IScalarPainter*,std::uint64_t>> m_gridSourceGenerations;
		bool ScalarSourcesChanged() const;
		/// Inputs of RecomputeFireFidelity besides the frame's condensed
		/// inventory: the bound sequence's source qualification (empty for
		/// static_authored media) and whether the medium carries chem
		/// channels (false for fire-chem-none-v1).
		std::string m_sourceQualification;
		bool m_hasChemRecord = false;
		/// Re-derives m_previewFidelity and m_predictiveFidelity from
		/// (m_sequenceBacked, m_sourceQualification, m_hasChemRecord) and the
		/// current m_hasNonzeroCondensedInventory.
		void RecomputeFireFidelity();

		virtual ~MultichannelHeterogeneousMedium();
		Scalar SpectralTrackingMajorant( const Scalar nm ) const override;
		Scalar PelTrackingMajorant() const override;
		Scalar PelProposalScalar( const RISEPel& sigmaT ) const override
		{
			return PelProposalExtinction( sigmaT );
		}
		Scalar InterpolationAccessorOffset(
			const unsigned int dimension
			) const override;
		void AppendOpticalDepthBreakpoints(
			const Ray& ray,
			const Scalar tBegin,
			const Scalar tEnd,
			std::vector<Scalar>& breakpoints
			) const override;

		Scalar LookupChannel(
			const IVolumeAccessor& accessor,
			const Point3& worldPt
			) const;

		static Scalar ComputeHotAbsorptionMass633(
			Scalar sootEm,
			Scalar sootDensity
			);
		Scalar AblatedHotAbsorptionMass( const Scalar nm ) const;

		bool BuildThermalEmissionImportance();
		bool BuildChemEmissionImportance();
		unsigned int EmissionBinIndex(
			const unsigned int x,
			const unsigned int y,
			const unsigned int z
			) const;
		bool EmissionBinAtPoint(
			const Point3& point,
			unsigned int& x,
			unsigned int& y,
			unsigned int& z
			) const;
		Scalar EmissionBinUpperBound(
			const unsigned int x,
			const unsigned int y,
			const unsigned int z
			) const;
		Scalar ChemBinUpperBound(
			const unsigned int x,
			const unsigned int y,
			const unsigned int z,
			const Scalar bandVisibleFraction[3]
			) const;
		Scalar LookupChemBand(
			const unsigned int band,
			const Point3& worldPt
			) const;
		Scalar NormalizedChemSPD(
			const unsigned int band,
			const Scalar nm
			) const;
		void AppendChemPanelBreakpoints(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			std::vector<Scalar>& breakpoints
			) const;
		Scalar ChemPanelSupport(
			const Ray& ray,
			const Scalar panelStart,
			const Scalar panelEnd
			) const;
		static Scalar NormalizeChemSPD(
			const IFunction1D& curve,
			const Scalar intervalMin,
			const Scalar intervalMax
			);
		struct FrameStorage;
		bool InstallPreparedFireSequenceFrame(
			const Implementation::FireSequencePreparedFrame& frame, std::function<void()>* rollback = nullptr );
		void InvalidateFireDerivedStructures()
		{
			m_fireDerivedStructuresCurrent = false;
		}
		bool RebuildFireDerivedStructuresForRender(std::function<void()>* rollback = nullptr);
		bool FlatCellEmpty(
			const int cx,
			const int cy,
			const int cz
			) const;
		/// Wavelength-independent integrals over [tBegin,tEnd] of one knot
		/// cell: carbon*(1-phi), carbon*phi and condensed.  sigma_t(nm) is a
		/// fixed linear combination of them, so they are cached per ray and
		/// shared by every wavelength.
		void CellMassIntegrals(
			const Ray& ray,
			const Scalar tBegin,
			const Scalar tEnd,
			const int cx,
			const int cy,
			const int cz,
			Scalar (&integrals)[4]
			) const;
		bool EvalDeterministicOpticalDepthNMFast(
			const Ray& ray,
			const Scalar targetDist,
			const Scalar nm,
			Scalar& tau
			) const override;
		bool EvalDeterministicOpticalDepthPelFast(
			const Ray& ray,
			const Scalar targetDist,
			RISEPel& tauPerChannel,
			Scalar& tauProposal
			) const;
		friend class Job;

	public:
		MultichannelHeterogeneousMedium(
			const IScalarPainter& carbonPainter,
			const IScalarPainter& temperaturePainter,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax,
			const Scalar sceneUnitMeters,
			const Scalar sootEm,
			const Scalar sootDensity,
			const Scalar sootAlbedoHot,
			const Scalar sootGHot,
			const Scalar smokeKmCarbon,
			const Scalar smokeNCarbon,
			const Scalar smokeAlbedoCarbon,
			const Scalar smokeGCarbon,
			const IPhaseFunction& phase
			);

		MultichannelHeterogeneousMedium(
			const Implementation::FireSequencePreparedFrame& frame,
			const std::array<std::array<double,2>,3>& chemNormalizationIntervalsNM,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax,
			const Scalar sceneUnitMeters,
			const FireOpticsPreset& optics,
			const IPhaseFunction& phase,
			const std::string& sourceQualification = std::string(),
			const Scalar thermalCutoffKelvin = 0.0,
			const bool useV2PelThermalEmission = false,
			const Scalar chemScale = 1.0
			);

		MultichannelHeterogeneousMedium(
			const IScalarPainter& carbonPainter,
			const IScalarPainter& temperaturePainter,
			const IScalarPainter* condensedPainter,
			const IScalarPainter* chemCHPainter,
			const IScalarPainter* chemC2Painter,
			const IScalarPainter* chemCO2Painter,
			const IFunction1D* chemCHSPD,
			const IFunction1D* chemC2SPD,
			const IFunction1D* chemCO2SPD,
			const Scalar chemCHIntervalMin,
			const Scalar chemCHIntervalMax,
			const Scalar chemC2IntervalMin,
			const Scalar chemC2IntervalMax,
			const Scalar chemCO2IntervalMin,
			const Scalar chemCO2IntervalMax,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax,
			const Scalar sceneUnitMeters,
			const FireOpticsPreset& optics,
			const IPhaseFunction& phase,
			const IScalarPainter* steamPainter = nullptr,
			const Scalar thermalCutoffKelvin = 0.0,
			const bool useV2PelThermalEmission = false,
			const Scalar chemScale = 1.0
			);

		MultichannelHeterogeneousMedium(
			const IScalarPainter& carbonPainter,
			const IScalarPainter& temperaturePainter,
			const IScalarPainter* condensedPainter,
			const IScalarPainter* chemCHPainter,
			const IScalarPainter* chemC2Painter,
			const IScalarPainter* chemCO2Painter,
			const IFunction1D* chemCHSPD,
			const IFunction1D* chemC2SPD,
			const IFunction1D* chemCO2SPD,
			const Scalar chemCHIntervalMin,
			const Scalar chemCHIntervalMax,
			const Scalar chemC2IntervalMin,
			const Scalar chemC2IntervalMax,
			const Scalar chemCO2IntervalMin,
			const Scalar chemCO2IntervalMax,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax,
			const Scalar sceneUnitMeters,
			const Scalar sootEm,
			const Scalar sootDensity,
			const Scalar sootAlbedoHot,
			const Scalar sootGHot,
			const Scalar smokeKmCarbon,
			const Scalar smokeNCarbon,
			const Scalar smokeAlbedoCarbon,
			const Scalar smokeGCarbon,
			const Scalar smokeKmCond,
			const Scalar smokeNCond,
			const Scalar smokeAlbedoCond,
			const Scalar smokeGCond,
			const IPhaseFunction& phase
			);

		MultichannelHeterogeneousMedium(
			const IScalarPainter& carbonPainter,
			const IScalarPainter& temperaturePainter,
			const IScalarPainter* condensedPainter,
			const unsigned int volWidth,
			const unsigned int volHeight,
			const unsigned int volDepth,
			const Point3& bboxMin,
			const Point3& bboxMax,
			const Scalar sceneUnitMeters,
			const Scalar sootEm,
			const Scalar sootDensity,
			const Scalar sootAlbedoHot,
			const Scalar sootGHot,
			const Scalar smokeKmCarbon,
			const Scalar smokeNCarbon,
			const Scalar smokeAlbedoCarbon,
			const Scalar smokeGCarbon,
			const Scalar smokeKmCond,
			const Scalar smokeNCond,
			const Scalar smokeAlbedoCond,
			const Scalar smokeGCond,
			const IPhaseFunction& phase
			);

		bool IsValid() const { return m_valid; }
		bool IsTimeVaryingMedium() const override { return m_sequenceBacked && m_bound; }
		bool IsBound() const { return m_bound; }
		// Without samples the retained binding represents uniform vacuum, not
		// the bootstrap lattice's synthetic unit-cube domain.
		bool IsHomogeneous() const override { return !m_bound; }
		bool GetBoundingBox(Point3& bbMin, Point3& bbMax) const override
		{
			return m_bound && HeterogeneousMedium::GetBoundingBox(bbMin, bbMax);
		}
		static MultichannelHeterogeneousMedium* CreateUnbound();
		MultichannelHeterogeneousMedium* CloneFrozen() const;
		bool RebindSequence(MultichannelHeterogeneousMedium& candidate, std::string& error);
		bool UnbindSequence(std::string& error);
		void ConfigureSequenceSource(SequenceSourceBinding source) { m_sequenceSource=std::move(source); }
		const SequenceSourceBinding& SequenceSource() const { return m_sequenceSource; }
		bool HasDynamicScalarSources() const { return m_dynamicScalarSources; }
		bool FireDerivedStructuresCurrent() const
		{
			return m_fireDerivedStructuresCurrent && !ScalarSourcesChanged();
		}
		bool BindSequencePreparationController(
			Implementation::FireSequencePreparationController& controller,
			const std::string& installerIdentity,
			std::string& error );
		unsigned long long ForTest_FireMajorantGeneration() const
		{
			return m_fireMajorantGeneration;
		}
		unsigned long long ForTest_FireEmissionGeneration() const
		{
			return m_fireEmissionGeneration;
		}
		void ForTest_SetBlockFireDerivedRebuild( const bool block )
		{
			m_forTestBlockFireDerivedRebuild = block;
			if( block ) InvalidateFireDerivedStructures();
		}
		/// Test-only: switch the render-time flat grids and per-ray optical-depth
		/// cache off (accessor path, the reference implementation) or back on.
		void ForTest_SetFlatGridsEnabled( const bool enabled );
		bool BuildBakedChannelRecord( std::vector<unsigned char>& record ) const;
		// Test-only controlled ablation; set before Rasterize launches workers.
		bool ForTest_SetEffectiveAbsorptionAblation(
			const EffectiveAbsorptionAblation ablation );
		const FireOpticsPreset& GetFireOpticsPreset() const { return m_optics; }
		/// Source qualification of the bound fire sequence ("predictive_qualified"
		/// or "preview_only"); empty for static_authored media.
		const std::string& FireSequenceSourceQualification() const
		{
			return m_sourceQualification;
		}
		/// Test-only: desynchronize the medium's source qualification from
		/// its bound manifest (exercises Job's fail-closed cross-check).
		void ForTest_SetFireSequenceSourceQualification( const std::string& qualification )
		{
			m_sourceQualification = qualification;
			RecomputeFireFidelity();
		}
		bool FirePredictiveAllowed() const override
		{
			return m_predictiveFidelity.predictiveAllowed;
		}
		const char* GetFireOpticsRecordId() const override
		{
			return m_optics.RecordId().c_str();
		}
		const char* GetFireRenderFidelityStatus(
			const bool predictiveRequested ) const override;
		unsigned int GetFireRenderReasonCodeCount(
			const bool predictiveRequested ) const override;
		const char* GetFireRenderReasonCode(
			const bool predictiveRequested,
			const unsigned int index ) const override;
		bool FireOpticsSupportsWavelengthRange(
			const Scalar minimumNM,
			const Scalar maximumNM ) const override
		{
			return m_optics.SupportsWavelengthRange(minimumNM,maximumNM);
		}

		Scalar LookupCarbon( const Point3& worldPt ) const;
		Scalar LookupTemperature( const Point3& worldPt ) const;
		Scalar LookupCondensed( const Point3& worldPt ) const;
		Scalar LookupSteam( const Point3& worldPt ) const;
		Scalar GetThermalCutoffKelvin() const { return m_thermalCutoffKelvin; }
		bool UsesV2PelThermalEmission() const { return m_useV2PelThermalEmission; }
		bool HasNonZeroChemEmission() const { return m_hasAnyChemEmission; }
		bool HasActiveVolumeEmission( const bool spectralDomain ) const override
		{
			return m_bound && (m_thermalEmissionImportance > 0.0 ||
				(spectralDomain && m_hasAnyChemEmission));
		}
		/// Deterministic Pel per-channel optical depth tau_c and proposal optical
		/// depth tau_prop along [0, dist] for log-domain <PelTag> weights.
		bool EvalDeterministicOpticalDepthPel(
			const Ray& ray,
			const Scalar dist,
			RISEPel& tauPerChannel,
			Scalar& tauProposal
			) const;
		Scalar HotOpticsFraction( const Point3& worldPt ) const;
		Scalar HotSootVolumeFraction( const Point3& worldPt ) const;
		Scalar TrackingMajorantAt( const Point3& worldPt ) const;
		Scalar TrackingMajorantAtPel( const Point3& worldPt ) const;
		Scalar TrackingMajorantAtNM(
			const Point3& worldPt,
			const Scalar nm
			) const;

		MediumCoefficients GetCoefficients( const Point3& pt ) const override;
		MediumCoefficientsNM GetCoefficientsNM(
			const Point3& pt,
			const Scalar nm
			) const override;
		RISEPel EvalTransmittance(
			const Ray& ray,
			const Scalar dist
			) const override;
		Scalar EvalTransmittanceNM(
			const Ray& ray,
			const Scalar dist,
			const Scalar nm
			) const override;

		bool IsFireMedium() const override { return IsBound(); }
		/// Fire scattering is wavelength/local-mixture bound.  Returning no
		/// legacy phase makes an accidental GetPhaseFunction fallback fail
		/// closed instead of silently using the constructor's base-class phase.
		const IPhaseFunction* GetPhaseFunction() const override { return 0; }
		const IPhaseFunction* MakePhaseClosure(
			const Point3& pt,
			const Scalar nm
			) const override;
		const IPhaseFunction* MakePhaseClosurePel(
			const Point3& pt
			) const override;
		const IPhaseFunction* MakeContinuationPhaseClosurePel(
			const Point3& pt ) const override
		{
			return MakePhaseClosurePel(pt);
		}
		const IPhaseFunction* MakeContinuationPhaseClosureNM(
			const Point3& pt,
			const Scalar nm
			) const override
		{
			return MakePhaseClosure(pt,nm);
		}
		Scalar GetThermalEmissionNM(
			const Point3& pt,
			const Scalar nm
			) const override;
		RISEPel GetThermalEmissionPel(
			const Point3& pt
			) const override;
		Scalar GetChemEmissionNM(
			const Point3& pt,
			const Scalar nm
			) const override;
		Scalar GetChemSPDAuthoredArea(
			const unsigned int band
			) const
		{
			return band < 3u ? m_chemSPDArea[band] : 0.0;
		}
		bool UsesExactChemQuadrature() const
		{
			return m_exactChemQuadrature;
		}
		void SetExactChemQuadrature( const bool enabled )
		{
			m_exactChemQuadrature = enabled;
		}
		Scalar EstimateChemEmissionSegmentNM(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			const Scalar nm,
			ISampler& sampler
			) const override;
		Scalar GetThermalEmissionImportance() const override
		{
			return m_thermalEmissionImportance;
		}
		Scalar GetThermalEmissionPowerProxy() const override;
		bool SampleThermalEmission(
			ISampler& sampler,
			Point3& point,
			Scalar& pdf
			) const override;
		Scalar ThermalEmissionPdf( const Point3& point ) const override;
		Scalar GetMinimumPositiveThermalEmissionPdf() const override
		{
			return m_minPositiveThermalEmissionPdf;
		}

		/// Structural gate accessors for the exact emission-bin partition.
		void GetThermalEmissionBinDimensions(
			unsigned int& x,
			unsigned int& y,
			unsigned int& z
			) const
		{
			x = m_volWidth; y = m_volHeight; z = m_volDepth;
		}
		Scalar GetThermalEmissionBinProbability(
			const unsigned int x,
			const unsigned int y,
			const unsigned int z
			) const;
		Scalar GetChemEmissionImportance() const override
		{
			return ( m_bound && m_valid ) ? m_chemEmissionImportance : 0.0;
		}
		bool SupportsWeightedChemEmissionSegment() const override { return true; }
		Scalar GetChemEmissionPowerProxy() const override;
		bool SampleChemEmission(
			ISampler& sampler,
			Point3& point,
			Scalar& pdf
			) const override;
		Scalar ChemEmissionPdf( const Point3& point ) const override;
		Scalar GetMinimumPositiveChemEmissionPdf() const override
		{
			return ( m_bound && m_valid ) ? m_minPositiveChemEmissionPdf : 0.0;
		}
		Scalar GetChemEmissionBinProbability(
			const unsigned int x,
			const unsigned int y,
			const unsigned int z
			) const;
		Scalar EstimateChemEmissionSegmentWeightedNM(
			const Ray& ray,
			const Scalar segmentStart,
			const Scalar segmentEnd,
			const Scalar nm,
			ISampler& sampler,
			const ChemSegmentWeightCallback weightFn,
			void* userData,
			const Scalar competingSplitDist = RISE_INFINITY
			) const override;
		void EstimateChemEmissionSegmentWeightedHWSS(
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
			) const override;
		Scalar EvalEquiangularStrategyWeight(
			const Ray& ray,
			const Scalar tStart,
			const Scalar tEnd
			) const override;
	};
}

#endif
