//////////////////////////////////////////////////////////////////////
//
//  PremixedBurnerSolver.h - 3D Cartesian cut-cell low-Mach premixed /
//  partially-premixed combustion solver (CPU reference + 100% GPU-
//  resident Apple Metal backend) for RISE fire.premixed.
//
//  Implements:
//    - 7-species conservative state (FUEL, O2, N2, CO2, H2O, CO, H2)
//      + conservative total enthalpy H = rho * h (zero chem source!)
//    - Mole-fraction Hirschfelder-Curtiss diffusive fluxes (sum j_k = 0)
//    - Fixed-stage RKC2 conservative diffusion + cut-wall heat flux
//    - Fixed-substep 4x4 extent-space stiff 4-step chemistry + HITEMP rad
//    - Wall-damped morphological max-dilation DTF sensor Omega(x)
//    - Staggered MAC momentum (MUSCL + viscosity + Vreman SGS + buoyancy
//      + cut-wall no-slip tangential shear)
//    - Topology-Aware Cut-Cell MGCG variable-density pressure projection
//    - Dual anchoring guards: FLASHBACK_TO_INLET and BLOWOFF_DETECTED
//    - Binary deterministic checkpoint/resume and "fire.premixed" solver
//      contract registration.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_PREMIXED_BURNER_SOLVER_H
#define RISE_PREMIXED_BURNER_SOLVER_H

#include "../../Utilities/PremixedChemistryRecords.h"
#include "PremixedChemistry.h"
#include "PremixedProjection.h"
#include "PremixedVenturiModel.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace RISE
{
	//! Runtime safety / anchoring status flags emitted by PremixedBurnerSolver.
	enum PremixedSolverStatusFlag : uint32_t
	{
		kPremixedStatusOk              = 0u,
		kPremixedStatusFlashbackInlet  = 1u << 0u,  //!< FLASHBACK_TO_INLET (run invalid)
		kPremixedStatusBlowoffDetected = 1u << 1u,  //!< BLOWOFF_DETECTED (flame lifted / extinguished)
		kPremixedStatusNonFinite       = 1u << 2u   //!< NaN/Inf encountered
	};

	//! Complete configuration for a 3D premixed burner simulation.
	struct PremixedBurnerConfig
	{
		PremixedFuelKind fuel = PremixedFuelKind::Methane;
		PremixedKineticsParams kinetics = PremixedKineticsParams::DefaultFor( PremixedFuelKind::Methane );

		double phiPrimary = 1.6;
		double inletTempK = PremixedConstants::kReferenceTempK;
		double ambientTempK = PremixedConstants::kReferenceTempK;
		double pressurePa = PremixedConstants::kStandardPressurePa;

		// Dynamic Thickened Flame (DTF) controls
		double thickeningF0 = 1.0;          //!< Inlet scalar ceiling F_0 >= 1
		bool enableDynamicThickening = true;//!< true: F(x) = 1 + (F0-1)*Omega(x)*w_wall; false: uniform F0
		double deltaLRefM = 0.0010;         //!< Reference laminar flame thickness for dilation radius
		double omega1Ref = 0.20;            //!< Reference peak Step-1 molar rate [kmol/(m^3*s)] for Omega(x)
		double wallDampMinM = 0.0005;       //!< w_wall smoothstep lower edge (0.5 mm)
		double wallDampMaxM = 0.0015;       //!< w_wall smoothstep upper edge (1.5 mm)
		double wallThickeningFloor = 1.0;   //!< Floor on F inside wall quenching layer (1.0 or fallback <= 2.0)

		// Time integration (fixed per-run stage count s & chem substeps for CPU/Metal parity)
		uint32_t rkcStages = 6u;
		uint32_t chemSubsteps = 4u;
		double cflAdv = 0.35;
		double maxDtS = 30e-6;
		double fixedDtS = 0.0;              //!< If > 0, use exact constant dt (for strict CPU/Metal parity & benchmarks)

		// Momentum & radiation physics
		double gravityX = 0.0;
		double gravityY = 0.0;
		double gravityZ = -9.80665;
		bool enableRadiation = true;
		bool enableVremanSGS = true;
		double vremanCoeff = 0.07;

		// Topology-aware MGCG projection options
		uint32_t mgMaxIterations = 20u;
		uint32_t mgMaxLevels = 4u;
		double mgRelTol = 1e-5;

		// Backend & precision
		bool preferMetal = true;            //!< Use 100% GPU-resident Apple Metal backend when available
		bool cpuUseFP64 = false;            //!< CPU-only: use fp64 arithmetic (false = strict fp32 parity mode)

		// Anchoring guard thresholds (FLASHBACK_TO_INLET / BLOWOFF_DETECTED)
		double portHydraulicDiamM = 0.00333;
		double ignitionGraceTimeS = 0.015;  //!< Do not trigger blowoff during initial ignition transient
		double nominalInflowHrrW = 0.0;     //!< Nominal fuel inflow thermal power [W] (0 disables HRR blowoff check)
		double flashbackOmega1Threshold = 0.05; //!< [kmol/(m^3*s)] at inflow-adjacent cells
		double portExitZ = 0.0;             //!< Reference z-height [m] of port exit lip for liftoff check

		// Chemiluminescence preview_only scaling constants (Stage P2 calibrated on Lai phi=1.25, 1.50)
		// Fixed lean flammability threshold phi_LFL = 0.50; C2* ~ c_C2 * hrr1 * max(0, phi - 0.50)^gamma.
		double chemScaleCH = 1.9e-6;        //!< Anchored to FIRE_CHEM_RECORDS_V1.md §1.7 (CH* W/W_HRR at phi=1)
		double chemScaleC2 = 4.7772e-6;     //!< C2* prefactor (fitted on Lai 2025 phi=1.25, 1.50; 16.3% held-out RMS)
		double chemGammaC2 = 2.0526;        //!< C2* (phi_local - 0.50) exponent (bimolecular CH+CH ~ 2)
		double chemScaleCO2 = 1.0;          //!< Multiplier on absolute Slack-Grillo [380, 600] nm visible continuum

		//! Compute canonical inlet thickening ceiling F0 = max(1, 4.5 * dx / delta_L(phi))
		//! and conservative fixed RKC2 stage count s for the given grid spacing.
		static double ComputeRecommendedF0( PremixedFuelKind fuel, double phi, double dx );
		static double EstimateDeltaLM( PremixedFuelKind fuel, double phi );
		static uint32_t ComputeRecommendedRkcStages( double F0, double dx, double targetDtS );
		static double ComputeMaxSafeRkcDtS( uint32_t rkcStages, double F0, double dx );
	};

	//! Per-step diagnostic summary (identical between CPU and Metal backends).
	struct PremixedStepDiagnostics
	{
		uint64_t stepIndex = 0u;
		double simTimeS = 0.0;
		double dtS = 0.0;
		double maxVelocityMPerS = 0.0;
		double maxTempK = 0.0;
		double totalHrrW = 0.0;
		double totalFuelConsumedKgPerS = 0.0;
		double totalWallHeatLossW = 0.0;
		double flameBaseMinZM = 0.0;
		double flameTipMaxZM = 0.0;
		uint32_t projectionIters = 0u;
		double projectionRelRes = 0.0;
		uint32_t statusFlags = kPremixedStatusOk;
	};

	//! Complete SoA 3D simulation state (shared across CPU, Metal download/upload, and checkpoints).
	struct PremixedBurnerState
	{
		uint32_t nx = 0u, ny = 0u, nz = 0u;
		uint64_t stepIndex = 0u;
		double simTimeS = 0.0;
		uint32_t statusFlags = kPremixedStatusOk;

		// 7 conservative species partial densities rhoY[k][cell] [kg/m^3]
		std::vector<float> rhoY[PremixedStateIndex::kCount];
		// Conservative total enthalpy H = rho * h [J/m^3]
		std::vector<float> H;
		// Temperature [K], dynamic thickening F, Step-1 rate omega1 [kmol/(m^3*s)], pressure p' [Pa]
		std::vector<float> T;
		std::vector<float> F;
		std::vector<float> omega1;
		std::vector<float> p;

		// Staggered MAC face velocities [m/s]
		std::vector<float> uX;
		std::vector<float> uY;
		std::vector<float> uZ;

		void Allocate( const PremixedCutCellGrid& grid );
		void FillUniformState(
			const PremixedCutCellGrid& grid,
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK,
			double pressurePa );
	};

	//! Opaque handle for the 100% GPU-resident Apple Metal premixed solver backend.
	struct PremixedMetalSession;

	//! Metal backend hooks (implemented in PremixedBurnerMac.mm on macOS,
	//! and as clean no-op stubs in PremixedBurnerUnsupported.cpp elsewhere).
	bool PremixedMetalBackendAvailable();
	PremixedMetalSession* PremixedMetalCreate(
		const PremixedBurnerConfig& cfg,
		const PremixedCutCellGrid& grid,
		const PremixedBurnerState& initialState,
		std::string& error );
	bool PremixedMetalStepBatch(
		PremixedMetalSession* session,
		uint32_t numSteps,
		double fixedDtS,
		PremixedStepDiagnostics& outLastDiag,
		std::string& error );
	bool PremixedMetalDownloadState(
		PremixedMetalSession* session,
		PremixedBurnerState& outState,
		std::string& error );
	bool PremixedMetalUploadState(
		PremixedMetalSession* session,
		const PremixedBurnerState& inState,
		std::string& error );
	void PremixedMetalDestroy( PremixedMetalSession* session );

	//! Parameters defining a 3D cut-cell domestic multi-port gas stove crown (Stage P3).
	struct PremixedDomesticCrownParams
	{
		PremixedFuelKind fuel = PremixedFuelKind::Methane;

		//! If true, derive (phi, portVelocity) from EvaluatePremixedVenturi(venturiInputs).
		//! If false, use overridePhi and overridePortVelocityMPerS directly.
		bool useVenturiModel = true;
		PremixedVenturiInputs venturiInputs = PremixedVenturiInputs::DomesticDefaults( PremixedFuelKind::Methane );
		double overridePhi = 1.65;
		double overridePortVelocityMPerS = 0.90;

		//! Crown & port geometry (default: 65 mm cast-iron domestic burner head, 24 radial slots)
		uint32_t totalPorts = 24u;           //!< Must be divisible by 4 when quarterSymmetry is true
		double crownDiameterMm = 65.0;       //!< Outer crown cylinder diameter [mm]
		double capDiameterMm = 68.0;         //!< Overhanging cast-iron cap diameter [mm]
		double plenumInnerDiameterMm = 58.0; //!< Inner hollow plenum diameter [mm] (3.5 mm cast-iron skirt depth)
		double mixingTubeDiameterMm = 30.0;  //!< Bottom vertical plenum feed disk diameter [mm]
		double slotWidthMm = 2.5;            //!< Tangential width of each radial flame port [mm]
		double slotHeightMm = 5.0;           //!< Vertical height of each radial flame port [mm]
		double slotBottomZMm = 10.0;         //!< Bottom elevation of ports above cooktop deck [mm]
		double crownRimThicknessMm = 1.0;    //!< Solid rim above port mouths beneath cap [mm]
		double capThicknessMm = 4.0;         //!< Cast-iron burner cap thickness [mm]
		double portTiltDeg = 10.0;           //!< Upward radial port tilt [deg]
		double wallTempK = 480.0;            //!< Cast-iron crown/cap temperature [K]
		double deckTempK = 340.0;            //!< Stainless cooktop deck temperature [K]

		//! Optional isothermal pot underside suspended above the burner crown
		bool enablePotUnderside = false;
		double potBottomZMm = 38.0;          //!< Elevation of pot underside above cooktop deck [mm]
		double potTempK = 380.0;             //!< Pot underside temperature [K]

		//! Grid & discretization
		double dx = 0.0005;                  //!< Cell size [m] (0.50 mm free; 0.60 mm pot)
		uint32_t nxy = 128u;                 //!< Quarter-domain horizontal cells (mirrors 2x -> 256)
		uint32_t nz = 192u;                  //!< Vertical cells
		uint32_t subSamples = 8u;            //!< Cut-cell SDF sub-sampling (8 -> < 1% oblique area error)
		bool quarterSymmetry = true;         //!< Quarter-domain [0,Lx]x[0,Ly] with Symmetry BCs on x=0, y=0
	};

	//! Per-slot physical measurements on the domestic stove crown (Gate P3).
	struct PremixedCrownSlotMetrics
	{
		uint32_t slotIndex = 0u;
		double angleDeg = 0.0;
		double openAreaMm2 = 0.0;       //!< Cut-cell integrated open cross-section of port [mm^2]
		double massFluxMgPerS = 0.0;    //!< Outward radial mass flux through port exit [mg/s]
		double innerConeLengthMm = 0.0; //!< Radial extent of primary reaction front outside crown [mm]
		double standoffMm = 0.0;        //!< Quenching standoff from crown rim to reaction front [mm]
		double peakTempK = 300.0;       //!< Peak gas temperature in slot sector [K]
	};

	//! Unified 3D premixed burner simulation engine (CPU reference + Metal resident).
	class PremixedBurnerEngine
	{
	public:
		PremixedBurnerEngine();
		~PremixedBurnerEngine();

		PremixedBurnerEngine( const PremixedBurnerEngine& ) = delete;
		PremixedBurnerEngine& operator=( const PremixedBurnerEngine& ) = delete;

		//! Initialize solver state on the given cut-cell geometry.
		//! If cfg.preferMetal is true and Metal is available, creates a GPU-resident session.
		bool Initialize(
			const PremixedBurnerConfig& cfg,
			const PremixedCutCellGrid& grid,
			const PremixedBurnerState& initialState,
			std::string& error );

		//! Advance `numSteps` timesteps (on Metal, runs as a single 100% GPU-resident batch).
		bool StepBatch(
			uint32_t numSteps,
			PremixedStepDiagnostics& outDiag,
			std::string& error );

		//! Synchronize GPU state back into hostState (no-op on CPU backend).
		bool SyncToHost( std::string& error );

		//! Upload modified hostState to GPU (no-op on CPU backend).
		bool SyncFromHost( std::string& error );

		bool UsingMetal() const { return m_metalSession != nullptr; }
		const PremixedBurnerConfig& Config() const { return m_cfg; }
		const PremixedCutCellGrid& Grid() const { return m_grid; }
		const PremixedBurnerState& State() const { return m_state; }
		PremixedBurnerState& MutableState() { return m_state; }
		const PremixedStepDiagnostics& LastDiagnostics() const { return m_lastDiag; }

		//! Compute volumetric chemiluminescence fields [W/m^3] from current host state.
		void ComputeChemiluminescenceFields(
			std::vector<float>& outChemCH,
			std::vector<float>& outChemC2,
			std::vector<float>& outChemCO2 ) const;

		//! Compute current global diagnostics (HRR, fuel consumption, flame geometry, wall heat loss, guards).
		PremixedStepDiagnostics ComputeHostDiagnostics() const;

		//! Binary deterministic checkpoint save & restore.
		bool SaveCheckpoint( const std::string& path, std::string& error ) const;
		bool LoadCheckpoint( const std::string& path, std::string& error );

		// ---- Canonical Stage P1 validation case builders ----

		//! Build a 3D periodic-XY planar premixed flame case (Gate P1.1: DTF sensor & F0 invariance).
		static void BuildPlanarFlameCase(
			PremixedFuelKind fuel,
			double phi,
			double dx,
			uint32_t nxy,
			uint32_t nz,
			double thickeningF0,
			bool enableDynamicDTF,
			PremixedBurnerConfig& outCfg,
			PremixedCutCellGrid& outGrid,
			PremixedBurnerState& outState );

		//! Build the 3D Lai et al. (2025) 14.5 mm Bunsen nozzle jet case (Gate P1a).
		static void BuildLaiBunsenCase(
			PremixedFuelKind fuel,
			double phi,
			double fuelFlowLMin,
			double dx,
			uint32_t nxy,
			uint32_t nz,
			PremixedBurnerConfig& outCfg,
			PremixedCutCellGrid& outGrid,
			PremixedBurnerState& outState );

		//! Build a 3D single domestic production slot (2.5 x 5.0 mm, optional rotationDeg 0 or 45) (Gate P1b).
		static void BuildSingleSlotCase(
			PremixedFuelKind fuel,
			double phi,
			double slotVelocityMPerS,
			double dx,
			uint32_t nxy,
			uint32_t nz,
			double rotationDeg,
			double wallTempK,
			PremixedBurnerConfig& outCfg,
			PremixedCutCellGrid& outGrid,
			PremixedBurnerState& outState );

		//! Build a 3D cut-cell domestic multi-port stove crown (quarter-symmetry or full 360) (Stage P3).
		static void BuildDomesticCrownCase(
			const PremixedDomesticCrownParams& params,
			PremixedBurnerConfig& outCfg,
			PremixedCutCellGrid& outGrid,
			PremixedBurnerState& outState,
			PremixedVenturiOperatingPoint* outVenturi = nullptr );

		//! Measure per-slot open area, radial mass flux, inner-cone length, and quenching standoff.
		void MeasureCrownSlotMetrics(
			const PremixedDomesticCrownParams& params,
			std::vector<PremixedCrownSlotMetrics>& outSlots ) const;

		//! Export current host state as a canonical OpenVDB fire frame (optionally mirroring
		//! quarter-symmetry [0..nx)x[0..ny) into full 360-degree [0..2*nx)x[0..2*ny)).
		//! Outputs the canonical file SHA-256 hex digest.
		bool ExportPremixedVDBFrame(
			const std::string& vdbPath,
			bool mirrorQuarterToFull360,
			std::string& outSha256,
			std::string& error ) const;

		//! Write a cryptographically sealed schema_version = 2 premixed fire sequence manifest.cbor
		//! referencing the exported VDB frames (ready for fire_sequence_medium & pathtracing_spectral_rasterizer).
		static bool WritePremixedSequenceManifestV2(
			const std::string& manifestPath,
			PremixedFuelKind fuel,
			double voxelSizeM,
			uint32_t fullNx,
			uint32_t fullNy,
			uint32_t fullNz,
			double frameStepSeconds,
			double referencePowerKw,
			const std::vector<std::pair<std::string, std::string>>& relativeFramePathsAndSha256,
			std::string& error );

	private:
		void StepOneCPU( double dtS, PremixedStepDiagnostics& outDiag );
		void UpdateDynamicThickeningCPU();
		void EvalDiffusionRhsCPU(
			const std::vector<float> inRhoY[PremixedStateIndex::kCount],
			const std::vector<float>& inH,
			const std::vector<float>& inT,
			std::vector<float> outRhsRhoY[PremixedStateIndex::kCount],
			std::vector<float>& outRhsH,
			double& outWallHeatLossW ) const;
		void ApplySmallCellRedistributionCPU(
			std::vector<float> rhoYArr[PremixedStateIndex::kCount],
			std::vector<float>& hArr ) const;

		PremixedBurnerConfig m_cfg;
		PremixedCutCellGrid m_grid;
		PremixedBurnerState m_state;
		PremixedStepDiagnostics m_lastDiag;
		PremixedMetalSession* m_metalSession = nullptr;
	};

	namespace Simulation
	{
		struct ParameterSchema;

		//! Canonical solver ID for the premixed gas burner solver (distinct from "fire.methane").
		constexpr const char* PremixedBurnerSolverId = "fire.premixed";

		//! Registers the "fire.premixed" solver factory in the global simulation registry.
		//! Idempotent; leaves "fire.methane" completely untouched.
		bool RegisterPremixedBurnerSolver( std::string& error );

		//! Parameter schema for the `premixed_burner_simulation` scene chunk (Stage P3).
		const ParameterSchema& PremixedBurnerParameterSchema();
	}
}

#endif // RISE_PREMIXED_BURNER_SOLVER_H
