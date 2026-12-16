//////////////////////////////////////////////////////////////////////
//
//  FireProductionTransport.h - fp32 production coupled transport
//
//  Declares the coupled scalar & momentum transport, physical diffusion/
//  conduction flux, FCT limiter, accepted-state EOS gate, frozen-source
//  packet seal, divergence-target lineage, and projected-Heun CPU owner
//  interfaces for the staggered MAC fire solver.
//  Backends: CPU oracle (FireProductionTransport.cpp), canonical source
//  authority (FireProductionSource.cpp), Metal resident transport/FCT/EOS
//  (FireProductionAdvectionMac.mm), and non-Metal stub
//  (FireProductionAdvectionUnsupported.cpp).
//  Layout: conservative Q[9][cells] component-major with cells x-fast
//  (z*ny+y)*nx+x; packed MAC faces [x,y,z] via packedFaceOffset[3].
//  Units: SI (kg/m^3, J/m^3, K, m^2/s, W/(m*K), kg/(m^2*s), W/m^2, 1/s).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIREPRODUCTIONTRANSPORT_
#define FIREPRODUCTIONTRANSPORT_

#include "ExactContentHashMemo.h"
#include "FireProductionAdvection.h"
#include "FireProductionProjection.h"
#include "FireSimulationRecords.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace RISE
{
	struct FireProductionFrozenMethaneSourceRequest;
	class FireProductionFrozenSourcePacketSeal;
	struct FireProductionProjectedHeunOwnerRequest;
	class FireProductionProjectedHeunTransportProvider;
	struct FireProductionProjectedHeunOwnerResult;
	enum class FireProductionProjectedHeunStage : std::uint8_t;
	struct FireProductionProjectedHeunCoupledStageResult;
	class FireProductionProjectedHeunTargetAuthority;
	struct FireProductionScalarHeunFluxStage;

	//! Complete declaration at the target-authority boundary prevents a client
	//! from supplying a counterfeit friend with this name.  The opaque
	//! implementation is defined only beside the full force/transport owner.
	class FireProductionProjectedHeunCPUOwner
	{
	public:
		FireProductionProjectedHeunCPUOwner();
		~FireProductionProjectedHeunCPUOwner();
		FireProductionProjectedHeunCPUOwner(
			const FireProductionProjectedHeunCPUOwner&)=delete;
		FireProductionProjectedHeunCPUOwner& operator=(
			const FireProductionProjectedHeunCPUOwner&)=delete;
		bool Begin(const FireProductionProjectedHeunOwnerRequest& request,
			std::string* error=0);
		bool SolveR0(const FireProductionProjectedHeunTransportProvider& provider,
			std::string* error=0);
		bool SolveR1(const FireProductionProjectedHeunTransportProvider& provider,
			std::string* error=0);
		bool SolveR2(const FireProductionProjectedHeunTransportProvider& provider,
			FireProductionProjectedHeunOwnerResult& result,std::string* error=0);
	private:
		enum class State : std::uint8_t { Empty=0u,Begun=1u,R0InProgress=2u,
			R0Complete=3u,R1InProgress=4u,R1Complete=5u,R2InProgress=6u,
			Complete=7u };
		class Implementation;
		std::unique_ptr<Implementation> implementation_;
		State& state_;
		FireProductionProjectedHeunOwnerRequest& request_;
		FireProductionProjectedHeunOwnerResult& work_;
		std::vector<float>& predictor_;
		std::array<std::vector<float>,3>& predictorMomentum_;
		std::array<std::vector<float>,3>& heunMomentum_;
		bool SolveCoupledStage(FireProductionProjectedHeunStage stage,
			const std::vector<float>& state,
			const std::vector<float>& temperatureK,
			const std::array<std::vector<float>,3>& provisionalMomentum,
			std::uint64_t parentCandidateIdentity,
			const FireProductionProjectedHeunTransportProvider& provider,
			const FireProductionScalarHeunFluxStage* firstStage,
			std::vector<float>& acceptedCandidate,
			FireProductionProjectedHeunCoupledStageResult& result,
			std::string* error);
	};
	static_assert(sizeof(FireProductionProjectedHeunCPUOwner)>0u,
		"projected-Heun owner must be complete before target authority friendship");
	namespace FireSim
	{
		//! Complete declaration prevents a client from defining a counterfeit friend
		//! type.  The canonical FireSim owner supplies these member definitions.
		class FireProductionCanonicalSourceAuthority
		{
			static void HashByte(std::uint64_t&,unsigned char);
			static void HashUInt64(std::uint64_t&,std::uint64_t);
			static void HashDouble(std::uint64_t&,double);
			static void HashFloat(std::uint64_t&,float);
			static void HashString(std::uint64_t&,const std::string&);
			static void HashFloatValues(std::uint64_t&,const std::vector<float>&);
			static void HashDoubleValues(std::uint64_t&,const std::vector<double>&);
			static void HashByteValues(std::uint64_t&,
				const std::vector<unsigned char>&);
			static void HashDomain(std::uint64_t&,const char*);
		public:
			static bool WorkingSetBytes(
				const FireProductionProjectionShape& shape,
				unsigned int workerCount,
				std::uint64_t& bytes,
				std::string* error=0 );
			static bool Build(
				const FireProductionFrozenMethaneSourceRequest& request,
				FireProductionFrozenSourcePacketSeal& result,
				std::string* error=0 );
		};
	}

	//! Advection-only P3 oracle surface.  Carrier velocities and boundaries are
	//! frozen from the beginning snapshot; only conservativeValues advances.
	struct FireProductionCellPalindromeRequest
	{
		FireProductionProjectionShape shape;
		std::size_t componentCount;
		float timeStepS;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> conservativeValues;
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		std::vector<float> ambientValues;
		//! Diagnostic-only retention of the accepted primal gas-mass fluxes used
		//! by the Section 3.7 compatible-momentum comparator.  Ordinary production
		//! leaves this false and pays no buffer, kernel, or working-set cost.
		bool retainAcceptedGasMassDose;

		FireProductionCellPalindromeRequest() : componentCount(0u),timeStepS(0.0f),
			retainAcceptedGasMassDose(false)
		{
			boundary.fill(FireProductionProjectionWall);
		}
	};

	struct FireProductionCellPalindromeResult
	{
		std::vector<float> conservativeValues;
		//! Accepted, timestep-integrated gas-mass flux on the primal faces for
		//! x/2,y/2,z,y/2,x/2.  Populated for the nine-component production tuple;
		//! empty for generic comparator tuples that do not contain the six gas
		//! constituent rows.
		std::array<std::vector<float>,5> acceptedGasMassDoseKGPerM2;
		std::uint32_t executedSubmapCount;
		std::uint32_t privateResidentBufferCount;
		std::uint32_t sharedBufferCount;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridReadbackCount;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualTrackedWorkingSetBytes;
		double deviceElapsedMS;

		FireProductionCellPalindromeResult() : executedSubmapCount(0u),
			privateResidentBufferCount(0u),sharedBufferCount(0u),commandCommitCount(0u),
			interstageFullGridReadbackCount(0u),certifiedWorkingSetBytes(0u),
			actualTrackedWorkingSetBytes(0u),deviceElapsedMS(0.0) {}
	};

	//! Dual-grid momentum comparison surface. Face arrays include their positive
	//! publication plane; it is a duplicate only on periodic component-normal axes.
	struct FireProductionDualMomentumRequest
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		float ambientDensityKGPerM3;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::vector<float>,3> beginningFaceDensity;
		std::array<std::vector<float>,3> beginningMomentum;
		std::array<std::vector<float>,3> frozenVelocityMPerS;

		FireProductionDualMomentumRequest() : timeStepS(0.0f),ambientDensityKGPerM3(1.0f)
		{
			boundary.fill(FireProductionProjectionPeriodic);
		}
	};

	struct FireProductionDualMomentumResult
	{
		std::array<std::vector<float>,3> auxiliaryFaceDensity;
		std::array<std::vector<float>,3> momentum;
		std::uint32_t executedSubmapCount;
		std::uint32_t canonicalSeamCopyCount;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;

		FireProductionDualMomentumResult() : executedSubmapCount(0u),
			canonicalSeamCopyCount(0u),commandCommitCount(0u),
			interstageFullGridTransferCount(0u),actualMetalAllocationBytes(0u),
			deviceElapsedMS(0.0) {}
	};

	//! Pure Section 3.7 compatible-flux operator input.  Low and high are the
	//! advective gas-mass flux pair on primal MAC faces.  Physical gas flux is
	//! optional per axis (an empty vector is exact +0).  The shared face alpha
	//! and velocity are frozen operands; this seam computes no evolving state.
	struct FireProductionCompatibleFCTMomentumRequest
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::vector<float>,3> lowGasFluxKGPerM2S;
		std::array<std::vector<float>,3> highGasFluxKGPerM2S;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::array<std::vector<float>,3> sharedFaceAlpha;
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		//! M8b, r264 centred momentum carrier (the Metal owner's default since
		//! 2026-10-28). Empty keeps the historical accepted carrier on every face.
		//! Non-empty: the signed six-row cell gas density of the stage state, and
		//! every interior primal face (0 < normal < extent) carries
		//! 0.5*(rho_L+rho_R)*u_face+J_g instead of low+alpha*delta+J_g.
		//! Domain-boundary faces keep the accepted carrier. Not all-periodic.
		std::vector<float> centeredCellGasDensityKGPerM3;

		FireProductionCompatibleFCTMomentumRequest()
		{
			boundary.fill(FireProductionProjectionWall);
		}
	};

	struct FireProductionCompatibleFCTMomentumResult
	{
		std::array<std::vector<float>,3> acceptedGasFluxKGPerM2S;
		std::array<std::vector<float>,3> advectionRateKGPerM2S2;
	};

	//! Prerequisite-only producer input for the nonadvective Section 3.7 scalar
	//! face tuple.  This is not a projected-Heun owner and advances no state.
	//! Q is component-major [9][cells]; T, D, and k are fixed binary32 stage
	//! operands.  Pressure-open classification is sealed by the caller.
	struct FireProductionScalarPhysicalFluxPrerequisiteRequest
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> conservativeValues;
		std::vector<float> temperatureK;
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		std::array<float,9> ambient;
		float ambientTemperatureK;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		//! Optional prescribed gas inlet on the lower-z wall, in positive-z units.
		std::vector<unsigned char> bottomFuelMask;
		std::vector<float> bottomFuelMassFluxKGPerM2S;
		std::array<float,9> injectedConservative={{}};
		//! M8d: bracket of the canonical accepted-state temperature inversion the R1 base
		//! divergence target recomputes. Zero (the default, the calibration reference)
		//! inverts over the methane record's whole range; the CPU production backend sets
		//! the case bounds [pilot ambient, maximum accepted temperature], the energy row
		//! of solver spec r74 that the source build and the Metal owner's EOS use. The
		//! binary32 inversion's endpoint tolerance scales with the bracket's upper
		//! enthalpy, so the two brackets give different temperatures within ~0.7 K of
		//! the lower bound (docs/SIMULATION_SOLVER_CONTRACT.md section 12.1).
		double canonicalInversionLowerK=0.0,canonicalInversionUpperK=0.0;
		//! Fuel thermochemistry record ID (empty defaults to PhysicalV1 methane).
		std::string fuelRecordId;

		FireProductionScalarPhysicalFluxPrerequisiteRequest() : ambientTemperatureK(0.0f)
		{
			boundary.fill(FireProductionProjectionWall);ambient.fill(0.0f);
		}
	};

	//! Separately retained f_N and J_g.  Mass is component-major [8][faces];
	//! energy and gas are packed x/y/z face arrays.  The record identity makes
	//! this prerequisite object unsuitable for cross-record composition.
	struct FireProductionScalarPhysicalFluxPrerequisiteResult
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::size_t,3> packedFaceOffset;
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::string methaneRecordId;
		double maximumFP64ReferenceResidualKGPerM2S;
		double fp64ReferenceForwardErrorBoundKGPerM2S;
		double maximumConstraintResidualKGPerM2S;
		double constraintForwardErrorBoundKGPerM2S;
		bool fp64ReferenceIdentityVerified;

		FireProductionScalarPhysicalFluxPrerequisiteResult() :
			maximumFP64ReferenceResidualKGPerM2S(0.0),
			fp64ReferenceForwardErrorBoundKGPerM2S(0.0),
			maximumConstraintResidualKGPerM2S(0.0),
			constraintForwardErrorBoundKGPerM2S(0.0),
			fp64ReferenceIdentityVerified(false)
		{
			boundary.fill(FireProductionProjectionWall);packedFaceOffset.fill(0u);
		}
	};

	//! Strict-binary32 owner surface for the four scalar stages used by the
	//! isolated full-FCT diagnostic: donor/MC pair, r60 shared alpha, source-
	//! inclusive scalar commit, and the periodic D_i I_i commuting witness.
	//! Cell tuples are component-major [9][cells].  Flux tuples are
	//! component-major over the packed x/y/z primal faces.
	struct FireProductionScalarFCTRequest
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> beginning;
		std::vector<float> sourceDelta;
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		std::array<float,9> ambient;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		std::vector<unsigned char> bottomFuelMask;
		std::vector<float> bottomFuelMassFluxKGPerM2S;
		std::array<float,9> injectedConservative={{}};
		std::size_t nullity;
		std::vector<float> nullspaceBasis;
		std::vector<float> coordinateProjector;
		std::array<float,14> enthalpyBoundsJPerKG;
		float feasibilityFactor;
		float assemblyReserveFactor;

		FireProductionScalarFCTRequest() : timeStepS(0.0f),nullity(0u),
			feasibilityFactor(0.0f),assemblyReserveFactor(0.0f)
		{
			boundary.fill(FireProductionProjectionWall);ambient.fill(0.0f);
			enthalpyBoundsJPerKG.fill(0.0f);
		}
	};

	//! Outputs of one 3D scalar FCT solve: packed donor low flux, MC-MUSCL
	//! antidiffusive delta, low state, per-cell inequality ratios, shared face
	//! alpha in [0,1], accepted Q, accepted gas mass flux, and commuting witness.
	struct FireProductionScalarFCTResult
	{
		std::array<std::size_t,3> packedFaceOffset;
		std::vector<float> lowFlux;
		std::vector<float> fluxDelta;
		std::vector<float> lowState;
		std::vector<float> limiterRatio;
		std::array<std::vector<float>,3> sharedFaceAlpha;
		std::vector<float> accepted;
		std::array<std::vector<float>,3> acceptedGasFluxKGPerM2S;
		float maximumCommutingResidualKGPerM3;
		float commutingIdentityScaleKGPerM3;
		float commutingIdentityRestrictedAcceptedKGPerM3;
		float commutingIdentityAdvancedKGPerM3;
		unsigned int commutingIdentityComponent;
		std::size_t commutingIdentityFace;
		bool commutingIdentityAvailable;

		FireProductionScalarFCTResult() : maximumCommutingResidualKGPerM3(0.0f),
			commutingIdentityScaleKGPerM3(0.0f),
			commutingIdentityRestrictedAcceptedKGPerM3(0.0f),
			commutingIdentityAdvancedKGPerM3(0.0f),commutingIdentityComponent(0u),
			commutingIdentityFace(0u),
			commutingIdentityAvailable(false)
		{
			packedFaceOffset.fill(0u);
		}
	};

	//! The two accepted conservative states that require an EOS gate in the
	//! projected-Heun construction.  Zero is deliberately not a valid role.
	enum class FireProductionScalarEOSStage : std::uint8_t
	{
		QStar=1u,
		QNPlus1=2u
	};

	//! CPU-only prerequisite for accepting one completed scalar state.  This is
	//! intentionally not wired into the projected-Heun owner: the owner and its
	//! Metal-resident equivalent must fail closed until they consume this sealed
	//! result without host substitution.
	struct FireProductionScalarEOSAcceptanceRequest
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		std::uint64_t attemptIdentity;
		FireProductionScalarEOSStage stage;
		FireStateProducerPrecision producerPrecision;
		std::string methaneRecordId;
		//! Canonical fire-case-v1 envelope. The gate derives its identity and
		//! inversion bounds from these bytes; caller-authored ceilings are not an
		//! API surface.
		RISE::RISECBOR64::Bytes caseRecordEnvelope;
		std::vector<float> conservativeValues;
		//! M8d: when true the inversion bracket is the case bounds (solver spec r74),
		//! as FireProductionScalarPhysicalFluxPrerequisiteRequest::canonicalInversion*;
		//! false (the default) keeps the record's whole range.
		bool caseBracketInversion=false;

		FireProductionScalarEOSAcceptanceRequest() : timeStepS(0.0f),
			attemptIdentity(0u),stage(static_cast<FireProductionScalarEOSStage>(0u)),
			producerPrecision(FireStateProducerPrecision::Binary32) {}
	};

	//! Identity-bearing publication from the accepted-state EOS gate.  The
	//! identity covers the exact request state and all attempt/role/bound record
	//! metadata, plus the exact published binary32 temperature field.
	struct FireProductionScalarEOSAcceptanceResult
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		std::uint64_t attemptIdentity;
		FireProductionScalarEOSStage stage;
		FireStateProducerPrecision producerPrecision;
		std::string methaneRecordId;
		std::string caseRecordId;
		double lowerTemperatureK;
		double upperTemperatureK;
		std::vector<float> temperatureK;
		//! Monitored P0-deviation diagnostic. The retired oracle 1e-3 validity
		//! detector is not a production acceptance threshold.
		double maximumEOSResidual;
		std::uint64_t stateDigest;
		std::uint64_t temperatureDigest;
		std::uint64_t acceptanceIdentity;
		bool accepted;

		FireProductionScalarEOSAcceptanceResult() : timeStepS(0.0f),
			attemptIdentity(0u),stage(static_cast<FireProductionScalarEOSStage>(0u)),
			producerPrecision(FireStateProducerPrecision::Binary32),
			lowerTemperatureK(0.0),upperTemperatureK(0.0),maximumEOSResidual(0.0),
			stateDigest(0u),temperatureDigest(0u),acceptanceIdentity(0u),accepted(false) {}
	};

	//! The r271 noncanonical-detail diagnostic's memory (RISE_FIRE_NONCANONICAL_DETAIL):
	//! the sensible energy of the previous distinct beginning time, kept by the run
	//! that owns it (FireStepRunner), never by the process.
	struct FireProductionNoncanonicalDetail
	{
		std::vector<float> previousEnergy,currentEnergy;
		double currentTimeS=-1.0;
	};

	//! One pair per run. Only a seal can populate these exact hash memos.
	class FireProductionSourceMemos
	{
		friend class FireProductionFrozenSourcePacketSeal;
		RISE::FireContentHash::SourceMemo packet_, radiation_;
	public:
		std::size_t RetainedInputBytes()
		{
			return packet_.RetainedInputBytes() + radiation_.RetainedInputBytes();
		}
	};

	namespace FireSim {
		struct MethaneCellState;
		struct MethaneSourcePacket;
	}

	//! Raw, authenticated inputs to the existing canonical methane source-map
	//! producer.  The request contains no caller-authored source dose.  Ignition,
	//! pilot, reaction, radiation, ledger, and expansion results are derived by
	//! the FireSim authority from these beginning/control bytes.
	struct FireProductionFrozenMethaneSourceRequest
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		double beginningTimeS;
		std::uint64_t attemptIdentity;
		RISE::RISECBOR64::Bytes caseRecordEnvelope;
		std::vector<float> beginningConservativeValues;
		//! Optional established source-producer evaluation temperature.  The
		//! canonical authority admits it only if forward EOS evaluation rounds
		//! exactly to the represented sensible-energy component; the resident EOS
		//! parent remains the independently derived binary32 temperature surface.
		std::vector<double> sourceEvaluationTemperatureK;
		//! The accepted pre-injection state from which ignition connectivity is
		//! derived.  Empty means beginningConservativeValues (the non-inlet case).
		//! This is raw state, never a caller-authored eligibility decision.
		std::vector<float> eligibilityBeginningConservativeValues;
		//! Identity-bound upstream controller decision.  The source producer still
		//! derives ignition connectivity and the continuous pilot command itself.
		std::vector<unsigned char> pilotCommandMask;
		//! Identity-bound source-topology classification used by the canonical
		//! producer to derive the established flame-holder extension itself.
		std::vector<unsigned char> sourceBoundaryContactMask;
		bool pilotEstablished;
		//! Stage-derived mixing time is an input coefficient, not a source dose.
		//! Its exact bytes and the canonical transport record identity are bound.
		std::vector<double> mixingTimeS;
		//! r270 floor radiation inputs, face-major y*nx+x on the lower-z wall.
		//! Required exactly when the case authors floor_emissivity, else empty.
		//! The absorbing mask excludes the burner; speed is the first-layer
		//! cell-centred tangential velocity magnitude.
		std::vector<unsigned char> floorAbsorbingFaceMask;
		std::vector<float> floorTangentialSpeedMPerS;
		bool predictiveRadiation;
		unsigned int workerCount;
		//! The run's settings (soot closure, inert plume, fast mode, diagnostics);
		//! null: the defaults.  Not part of any identity: the settings that change
		//! the source are hashed into the seal from their parsed values.
		const FireRunConfig* runConfig=nullptr;
		//! The run's noncanonical-detail memory; null: the diagnostic keeps none.
		FireProductionNoncanonicalDetail* noncanonicalDetail=nullptr;
		//! Optional run-owned acceleration. Standalone callers can hash directly.
		std::weak_ptr<FireProductionSourceMemos> sourceMemos;
		//! Optional Phase 2 wet companion water vapor & condensed liquid densities
		//! [kg/m^3] for CFT extinction burden (null/empty on dry V1 runs).
		const std::vector<double>* externalWaterVaporKGPerM3=nullptr;
		const std::vector<double>* externalWaterLiquidKGPerM3=nullptr;
		//! The companion's water record (L_v at 300 K, liquid c_p, boiling point) for
		//! that CFT burden; required whenever the companion fields are given.
		double externalWaterLatentHeatRefJPerKG=0.0;
		double externalWaterLiquidCpJPerKGK=0.0;
		double externalWaterBoilingTemperatureK=0.0;
		//! Optional Phase 2 post-reaction augmentation hook (interphase + wet companion
		//! + char-bed volumetric sources). Null on all dry V1 runs.
		std::function<bool(
			const std::vector<FireSim::MethaneCellState>& beginningCore,
			std::vector<FireSim::MethaneSourcePacket>& packets,
			std::vector<double>& fuelZ0DeltaKGPerM3,
			std::vector<double>& companionScaledDivDelta,
			std::string* error)> postReactionAugment;
		//! When true (Phase 2 coupled/companion runs), enforce symmetric |dt*S_div| <= 0.5
		//! instead of V1's one-sided dt*S_div <= 0.5. False on all dry V1 runs.
		bool symmetricExpansionBound=false;
		//! When true (Phase 2 isothermal char-bed equilibrium mode), suppress the
		//! r271 inert-plume 100 kW burner heat source while keeping reaction disabled.
		bool suppressInertPlumeHeat=false;

		FireProductionFrozenMethaneSourceRequest() : timeStepS(0.0f),
			beginningTimeS(0.0),attemptIdentity(0u),pilotEstablished(false),predictiveRadiation(false),
			workerCount(1u) {}
	};

	//! Opaque publication from the canonical grid source producer.  A public
	//! raw-delta validator cannot construct or mutate this object.  The resident
	//! nine-component dose is component-major [9][cells]; the remaining fields
	//! are diagnostic certificates retained for ledgers and S_div composition.
	class FireProductionFrozenSourcePacketSeal
	{
		friend class FireSim::FireProductionCanonicalSourceAuthority;
		friend bool FireProductionFrozenSourcePacketSealMatches(
			const FireProductionFrozenSourcePacketSeal&,std::string* );

		FireProductionProjectionShape shape_;
		float timeStepS_;
		double beginningTimeS_;
		std::uint64_t attemptIdentity_;
		std::string methaneRecordId_,transportRecordId_,opacityRecordId_,caseRecordId_;
		std::vector<float> beginningTemperatureK_;
		std::vector<float> sourceDelta_;
		std::vector<float> divergenceTargetPerS_;
		std::vector<double> reactedFuelKGPerM3_,oxidizedCarbonKGPerM3_;
		std::vector<double> grossCarbonFormedKGPerM3_,gasHeatReleaseWPerM3_;
		std::vector<double> sootHeatReleaseWPerM3_,pilotEnergyDeltaJPerM3_;
		std::vector<double> pilotExpansionIntegral_,radiativeCoolingWPerM3_;
		// r270: empty unless the case enables floor radiation.  Heating is
		// per cell (nonzero only in the first layer); the rest are per floor face.
		std::vector<double> floorHeatingWPerM3_,floorIrradianceWPerM2_;
		std::vector<double> floorWallTemperatureK_,floorConvectiveFluxWPerM2_;
		// Phase 2: strictly chemical/soot gas-phase mass source rate [kg/(m^3*s)]
		// (empty on dry V1 runs) so interphase fuel evaporation in sourceDelta_[1]
		// never double-counts interphase carrier momentum in owner_gas_source.
		std::vector<float> chemGasSourceRateKGPerM3S_;
		double radiationBeta_,radiationGamma_,radiationEscapeFactor_;
		double maximumScaledExpansion_;
		std::uint64_t beginningStateIdentity_,reactionControlIdentity_;
		std::uint64_t sourceInputIdentity_,globalRadiationIdentity_;
		std::uint64_t packetContentIdentity_,packetIdentity_;
		bool sealed_;
		//! Fast mode: the content identities are lineage tokens, not content hashes.
		bool fastMode_=false;
		// A copied seal can outlive the solver. It must not retain grid copies.
		std::weak_ptr<FireProductionSourceMemos> sourceMemos_;
		void FinalizeIdentities();
		bool Matches(std::string* error) const;

	public:
		FireProductionFrozenSourcePacketSeal() : timeStepS_(0.0f),beginningTimeS_(0.0),
			attemptIdentity_(0u),radiationBeta_(0.0),radiationGamma_(0.0),
			radiationEscapeFactor_(0.0),maximumScaledExpansion_(0.0),
			beginningStateIdentity_(0u),reactionControlIdentity_(0u),sourceInputIdentity_(0u),
			globalRadiationIdentity_(0u),packetContentIdentity_(0u),packetIdentity_(0u),
			sealed_(false) {}

		const FireProductionProjectionShape& Shape() const { return shape_; }
		float TimeStepS() const { return timeStepS_; }
		double BeginningTimeS() const { return beginningTimeS_; }
		std::uint64_t AttemptIdentity() const { return attemptIdentity_; }
		const std::string& MethaneRecordId() const { return methaneRecordId_; }
		const std::string& TransportRecordId() const { return transportRecordId_; }
		const std::string& OpacityRecordId() const { return opacityRecordId_; }
		const std::string& CaseRecordId() const { return caseRecordId_; }
		const std::vector<float>& BeginningTemperatureK() const
			{ return beginningTemperatureK_; }
		const std::vector<float>& SourceDelta() const { return sourceDelta_; }
		const std::vector<float>& DivergenceTargetPerS() const
			{ return divergenceTargetPerS_; }
		const std::vector<double>& ReactedFuelKGPerM3() const { return reactedFuelKGPerM3_; }
		const std::vector<double>& OxidizedCarbonKGPerM3() const { return oxidizedCarbonKGPerM3_; }
		const std::vector<double>& GrossCarbonFormedKGPerM3() const
			{ return grossCarbonFormedKGPerM3_; }
		const std::vector<double>& GasHeatReleaseWPerM3() const { return gasHeatReleaseWPerM3_; }
		const std::vector<double>& SootHeatReleaseWPerM3() const { return sootHeatReleaseWPerM3_; }
		const std::vector<double>& PilotEnergyDeltaJPerM3() const
			{ return pilotEnergyDeltaJPerM3_; }
		const std::vector<double>& PilotExpansionIntegral() const
			{ return pilotExpansionIntegral_; }
		const std::vector<double>& RadiativeCoolingWPerM3() const
			{ return radiativeCoolingWPerM3_; }
		const std::vector<double>& FloorHeatingWPerM3() const { return floorHeatingWPerM3_; }
		const std::vector<double>& FloorIrradianceWPerM2() const { return floorIrradianceWPerM2_; }
		const std::vector<double>& FloorWallTemperatureK() const { return floorWallTemperatureK_; }
		const std::vector<double>& FloorConvectiveFluxWPerM2() const
			{ return floorConvectiveFluxWPerM2_; }
		const std::vector<float>& ChemGasSourceRateKGPerM3S() const
			{ return chemGasSourceRateKGPerM3S_; }
		double RadiationBeta() const { return radiationBeta_; }
		double RadiationGamma() const { return radiationGamma_; }
		double RadiationEscapeFactor() const { return radiationEscapeFactor_; }
		double MaximumScaledExpansion() const { return maximumScaledExpansion_; }
		std::uint64_t BeginningStateIdentity() const { return beginningStateIdentity_; }
		std::uint64_t ReactionControlIdentity() const { return reactionControlIdentity_; }
		std::uint64_t SourceInputIdentity() const { return sourceInputIdentity_; }
		std::uint64_t GlobalRadiationIdentity() const { return globalRadiationIdentity_; }
		std::uint64_t PacketContentIdentity() const { return packetContentIdentity_; }
		std::uint64_t PacketIdentity() const { return packetIdentity_; }
		//! Minted by a fast-mode run (FireFastMode.h): its identities are lineage tokens.
		bool FastMode() const { return fastMode_; }
		bool IsSealed() const { return sealed_; }
	};

	//! Recomputes every published-content and parent identity.  It cannot mint a
	//! seal and therefore does not turn algebraic validation into source authority.
	bool FireProductionFrozenSourcePacketSealMatches(
		const FireProductionFrozenSourcePacketSeal& seal,
		std::string* error=0 );

	//! Verifies that the opaque source publication was minted from this exact
	//! binary32 beginning state and its canonical EOS temperatures.  This does
	//! not mint authority; it closes the parent edge for resident consumers.
	bool FireProductionFrozenSourcePacketSealMatchesBeginningState(
		const FireProductionFrozenSourcePacketSeal& seal,
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		const std::vector<float>& temperatureK,
		std::string* error=0 );

	//! Stage role of a base low-Mach divergence target before Picard correction.
	enum class FireProductionScalarDivergenceTargetRole : std::uint8_t
	{
		R0Base=1u,
		R1Base=2u
	};

	class FireProductionScalarDivergenceTargetSeal;

	//! Rebuilds one authenticated R0/R1 physical stage, evaluates the exact EOS
	//! tangent of its retained nonadvective flux divergence, and adds the frozen
	//! beginning-referenced source target. The publication is intentionally not
	//! accepted by any projection API: r70 accepted-candidate correction and
	//! terminal verification are separate authorities.
	bool ComposeFireProductionBaseDivergenceTargetCPU(
		std::uint64_t attemptIdentity,
		FireProductionScalarDivergenceTargetRole role,
		const FireProductionScalarFCTRequest& advectiveRequest,
		const FireProductionScalarPhysicalFluxPrerequisiteRequest& physicalRequest,
		const FireProductionFrozenSourcePacketSeal& source,
		FireProductionScalarDivergenceTargetSeal& result,
		std::string* error=0 );

	//! Exact persistent publication size: one binary32 value per cell. This is a
	//! query-only resource gate and does not inspect caller payloads.
	bool QueryFireProductionBaseDivergenceTargetCPUPayloadBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& payloadBytes,
		std::string* error=0 );

	//! Opaque, identity-bearing base target. Its absence from the projection
	//! request surface is deliberate: a base target cannot bypass r70 terminal
	//! correction/verification merely because its bytes are finite.
	class FireProductionScalarDivergenceTargetSeal
	{
		friend bool ComposeFireProductionBaseDivergenceTargetCPU(
			std::uint64_t,FireProductionScalarDivergenceTargetRole,
			const FireProductionScalarFCTRequest&,
			const FireProductionScalarPhysicalFluxPrerequisiteRequest&,
			const FireProductionFrozenSourcePacketSeal&,
			FireProductionScalarDivergenceTargetSeal&,std::string* );
		friend bool FireProductionScalarDivergenceTargetSealMatches(
			const FireProductionScalarDivergenceTargetSeal&,std::string* );

		FireProductionProjectionShape shape_;
		float timeStepS_;
		std::uint64_t attemptIdentity_;
		FireProductionScalarDivergenceTargetRole role_;
		std::array<FireProductionProjectionBoundary,6> boundary_;
		std::string methaneRecordId_;
		std::vector<float> targetPerS_;
		double maximumScaledExpansion_;
		std::uint64_t sourcePacketIdentity_;
		std::uint64_t fluxCompositionIdentity_;
		std::uint64_t targetIdentity_;
		bool sealed_;

	public:
		FireProductionScalarDivergenceTargetSeal() : timeStepS_(0.0f),
			attemptIdentity_(0u),role_(static_cast<FireProductionScalarDivergenceTargetRole>(0u)),
			maximumScaledExpansion_(0.0),sourcePacketIdentity_(0u),
			fluxCompositionIdentity_(0u),targetIdentity_(0u),sealed_(false)
			{ boundary_.fill(FireProductionProjectionWall); }

		const FireProductionProjectionShape& Shape() const { return shape_; }
		float TimeStepS() const { return timeStepS_; }
		std::uint64_t AttemptIdentity() const { return attemptIdentity_; }
		FireProductionScalarDivergenceTargetRole Role() const { return role_; }
		const std::array<FireProductionProjectionBoundary,6>& Boundary() const
			{ return boundary_; }
		const std::string& MethaneRecordId() const { return methaneRecordId_; }
		const std::vector<float>& TargetPerS() const { return targetPerS_; }
		double MaximumScaledExpansion() const { return maximumScaledExpansion_; }
		std::uint64_t SourcePacketIdentity() const { return sourcePacketIdentity_; }
		std::uint64_t FluxCompositionIdentity() const { return fluxCompositionIdentity_; }
		std::uint64_t TargetIdentity() const { return targetIdentity_; }
		bool IsSealed() const { return sealed_; }
	};

	bool FireProductionScalarDivergenceTargetSealMatches(
		const FireProductionScalarDivergenceTargetSeal& seal,
		std::string* error=0 );

	class FireProductionScalarProjectionTargetSeal;

	std::uint64_t FireProductionProjectedHeunCandidateIdentity(
		std::uint64_t attemptIdentity,std::uint8_t stageOrdinal,
		std::uint64_t parentCandidateIdentity,std::uint64_t fluxIdentity,
		const std::vector<float>& candidate,
		const std::array<std::vector<float>,3>& alpha );

	//! Wraps the authenticated base target as iteration zero of one R0/R1
	//! projection-target chain. Boundary topology is inherited from the same
	//! stage that produced the base target; no caller topology is accepted.
	bool ComposeFireProductionInitialProjectionTargetCPU(
		const FireProductionScalarDivergenceTargetSeal& base,
		FireProductionScalarProjectionTargetSeal& result,
		std::string* error=0 );

	//! Opaque target-chain publication. This proves target provenance only; it is
	//! deliberately not a terminal Picard/active-set acceptance token.
	class FireProductionScalarProjectionTargetSeal
	{
		friend bool ComposeFireProductionInitialProjectionTargetCPU(
			const FireProductionScalarDivergenceTargetSeal&,
			FireProductionScalarProjectionTargetSeal&,std::string* );
		friend bool FireProductionScalarProjectionTargetSealMatches(
			const FireProductionScalarProjectionTargetSeal&,std::string* );
		friend class FireProductionProjectedHeunTargetAuthority;

		FireProductionProjectionShape shape_;
		float timeStepS_;
		std::uint64_t attemptIdentity_;
		FireProductionScalarDivergenceTargetRole role_;
		std::array<FireProductionProjectionBoundary,6> boundary_;
		std::string methaneRecordId_;
		std::vector<float> targetPerS_;
		std::uint64_t baseTargetIdentity_;
		std::uint64_t parentTargetIdentity_;
		std::uint64_t acceptedCandidateIdentity_;
		std::uint32_t correctionIteration_;
		std::uint64_t targetIdentity_;
		bool sealed_;

	public:
		FireProductionScalarProjectionTargetSeal() : timeStepS_(0.0f),
			attemptIdentity_(0u),role_(static_cast<FireProductionScalarDivergenceTargetRole>(0u)),
			baseTargetIdentity_(0u),parentTargetIdentity_(0u),
			acceptedCandidateIdentity_(0u),correctionIteration_(0u),targetIdentity_(0u),sealed_(false)
			{ boundary_.fill(FireProductionProjectionWall); }

		const FireProductionProjectionShape& Shape() const { return shape_; }
		float TimeStepS() const { return timeStepS_; }
		std::uint64_t AttemptIdentity() const { return attemptIdentity_; }
		FireProductionScalarDivergenceTargetRole Role() const { return role_; }
		const std::array<FireProductionProjectionBoundary,6>& Boundary() const
			{ return boundary_; }
		const std::string& MethaneRecordId() const { return methaneRecordId_; }
		const std::vector<float>& TargetPerS() const { return targetPerS_; }
		std::uint64_t BaseTargetIdentity() const { return baseTargetIdentity_; }
		std::uint64_t ParentTargetIdentity() const { return parentTargetIdentity_; }
		std::uint64_t AcceptedCandidateIdentity() const
			{ return acceptedCandidateIdentity_; }
		std::uint32_t CorrectionIteration() const { return correctionIteration_; }
		std::uint64_t TargetIdentity() const { return targetIdentity_; }
		bool IsSealed() const { return sealed_; }
	};

	bool FireProductionScalarProjectionTargetSealMatches(
		const FireProductionScalarProjectionTargetSeal& seal,
		std::string* error=0 );

	//! Single source of truth for the monitored-manifold policy consumed by the
	//! fp64/CPU owner and serialized into the resident Metal target metadata.
	//! The absolute reference remains diagnostic inside the bulk; only the r170
	//! tail beyond 2^-4 contributes a restoration target.
	struct FireProductionMonitoredManifoldPolicy
	{
		static constexpr double EngagementThreshold=0x1p-4;
		static constexpr std::uint32_t IdentityVersion=UINT32_C(0x72313730);
		static bool SignedTailDrainPerS(
			double representedPressureRatio,double timeStepS,
			double& drainPerS,std::string* error=0 );
	};

	//! Owner-private r70 target authority.  Only the complete projected-Heun
	//! owner may call its methods; no public function can attach an arbitrary
	//! state to a projection target or mint accepted-step authority.
	class FireProductionProjectedHeunTargetAuthority
	{
		friend class FireProductionProjectedHeunCPUOwner;
			static bool Correct(
				const FireProductionScalarProjectionTargetSeal& current,
				const std::vector<float>& acceptedCandidate,
				std::uint64_t acceptedCandidateIdentity,
				std::uint8_t stageOrdinal,
				std::uint64_t parentCandidateIdentity,
				std::uint64_t fluxIdentity,
				const std::array<std::vector<float>,3>& alpha,
				FireProductionScalarProjectionTargetSeal& result,
				std::string* error );
			static bool EndpointBase(
				const FireProductionScalarPhysicalFluxPrerequisiteResult& endpointFlux,
				const std::vector<float>& committedConservativeValues,
				const std::vector<float>& committedTemperatureK,
				const FireProductionFrozenSourcePacketSeal& source,
				FireProductionScalarProjectionTargetSeal& result,
				std::string* error );
	};

	//! CPU projection primitive for an authenticated initial target. The request is
	//! consumed by value so its target slot can be filled without copying the
	//! large momentum/density operands when the caller moves it. A pre-authored
	//! target is refused by this capability. The older raw projection function
	//! remains a calibration oracle and cannot publish accepted-step authority.
	bool ProjectFireProductionScalarTargetCPU(
		FireProductionProjectionRequest request,
		const FireProductionScalarProjectionTargetSeal& target,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Identity-bearing donor/MC flux pair for one scalar FCT stage.  The pair
	//! deliberately excludes limiter state: projected Heun averages the two
	//! stage fluxes, then solves one fresh shared limiter for the averaged pair.
	struct FireProductionScalarFCTFluxPair
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::size_t,3> packedFaceOffset;
		std::vector<float> lowFlux;
		std::vector<float> fluxDelta;

		FireProductionScalarFCTFluxPair() : timeStepS(0.0f)
		{
			boundary.fill(FireProductionProjectionWall);
			packedFaceOffset.fill(0u);
		}
	};

	//! Stage tag identifying R0, R1, or their arithmetic Heun average flux stage.
	enum class FireProductionScalarHeunFluxRole : std::uint8_t
	{
		R0=1u,
		R1=2u,
		HeunAverage=3u
	};

	//! Identity-bearing Section 3.7 scalar-flux stage.  The composite pair is
	//! the exact low-order scalar flux consumed by the FCT solve: donor flux
	//! plus f_N for the eight mass components and donor energy plus the physical
	//! energy flux, with an advective-only antidiffusive delta.  The remaining
	//! twelve face fields retain f_N, J_g, Phi_g^L, and Delta Phi_g separately so
	//! compatible momentum never reconstructs them from a rounded composite.
	//! The persistent payload is 30 packed binary32 face fields, plus optional
	//! prescribed inlet operands (5N+36 bytes for N bottom faces).
	struct FireProductionScalarHeunFluxStage
	{
		FireProductionScalarFCTFluxPair compositeFluxPair;
		std::vector<unsigned char> bottomFuelMask;
		std::vector<float> bottomFuelMassFluxKGPerM2S;
		std::array<float,9> injectedConservative={{}};
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::array<std::vector<float>,3> advectiveGasLowFluxKGPerM2S;
		std::array<std::vector<float>,3> advectiveGasFluxDeltaKGPerM2S;
		std::string methaneRecordId;
		std::uint64_t attemptIdentity;
		FireProductionScalarHeunFluxRole role;
		std::uint64_t stageInputIdentity;
		std::uint64_t sharedFCTContractIdentity;
		std::uint64_t fctRequestIdentity;
		std::uint64_t frozenVelocityIdentity;
		std::array<std::uint64_t,2> parentCompositionIdentity;
		std::uint64_t compositionIdentity;
		double physicalConstraintForwardErrorBoundKGPerM2S;
		double physicalGasAveragingForwardErrorBoundKGPerM2S;
		bool fp64ReferenceIdentityVerified;
		//! M8b fast mode (as the Metal owner's): compositionIdentity is a lineage token
		//! over the stage's authenticated inputs and parents, not a payload hash.
		bool fastLineageIdentity=false;

		FireProductionScalarHeunFluxStage() : attemptIdentity(0u),
			role(static_cast<FireProductionScalarHeunFluxRole>(0u)),stageInputIdentity(0u),
			sharedFCTContractIdentity(0u),fctRequestIdentity(0u),
			frozenVelocityIdentity(0u),compositionIdentity(0u),
			physicalConstraintForwardErrorBoundKGPerM2S(0.0),
			physicalGasAveragingForwardErrorBoundKGPerM2S(0.0),
			fp64ReferenceIdentityVerified(false) { parentCompositionIdentity.fill(0u); }
	};

	//! Identity-bearing fresh-alpha solve for one authenticated HeunAverage stage.
	//! Its alpha cannot be transplanted to a different attempt or R0/R1 parent.
	struct FireProductionScalarHeunSolveResult
	{
		FireProductionScalarFCTResult scalar;
		std::uint64_t attemptIdentity;
		std::uint64_t averageCompositionIdentity;
		std::uint64_t sharedFCTContractIdentity;
		std::array<std::uint64_t,2> parentCompositionIdentity;
		std::uint64_t alphaIdentity;

		FireProductionScalarHeunSolveResult() : attemptIdentity(0u),
			averageCompositionIdentity(0u),sharedFCTContractIdentity(0u),
			alphaIdentity(0u) { parentCompositionIdentity.fill(0u); }
	};

	using FireProductionPeriodicDualMomentumRequest=FireProductionDualMomentumRequest;
	using FireProductionPeriodicDualMomentumResult=FireProductionDualMomentumResult;

	bool ValidateFireProductionCellPalindromeRequest(
		const FireProductionCellPalindromeRequest& request,
		std::string* error=0 );

	bool ValidateFireProductionDualMomentumRequest(
		const FireProductionDualMomentumRequest& request,
		std::string* error=0 );

	//! Complete standalone-comparator peak, including caller request/result,
	//! Shared staging, private resident scratch, all five parameter pairs, and
	//! conservative 16-KiB outward allocation rounding for every Metal buffer.
	bool FireProductionCellPalindromeWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::size_t componentCount,
		std::uint64_t& bytes,
		bool retainAcceptedGasMassDose=false );

	//! Strict-binary32 five-pass oracle: x/2,y/2,z,y/2,x/2.
	bool RemapFireProductionCellPalindromeCPU(
		const FireProductionCellPalindromeRequest& request,
		FireProductionCellPalindromeResult& result,
		std::string* error=0 );

	//! One-command Metal comparator for the same five-pass composition.  Full
	//! grids remain private between passes; Shared staging exists only at the
	//! standalone request and publication boundaries.
	bool RemapFireProductionCellPalindromeMetal(
		const FireProductionCellPalindromeRequest& request,
		FireProductionCellPalindromeResult& result,
		std::string* error=0 );

	//! Test/publication wrapper around the Private-buffer resident seam. It
	//! performs boundary upload and terminal staging outside the resident call,
	//! and reports only the resident command/transfer diagnostics.
	bool RemapFireProductionCellPalindromeMetalResidentComparator(
		const FireProductionCellPalindromeRequest& request,
		FireProductionCellPalindromeResult& result,
		std::string* error=0 );

#if defined(__OBJC__) && defined(__APPLE__)
	struct FireProductionMetalCellPalindromeResidentInput
	{
		id<MTLBuffer> conservativeValues;
		std::array<id<MTLBuffer>,3> frozenVelocityMPerS;
		id<MTLBuffer> ambientValues;

		FireProductionMetalCellPalindromeResidentInput() : conservativeValues(nil),
			ambientValues(nil)
		{
			frozenVelocityMPerS.fill(nil);
		}
	};

	struct FireProductionMetalCellPalindromeResidentResult
	{
		id<MTLBuffer> conservativeValues;
		std::array<id<MTLBuffer>,5> acceptedGasMassDoseKGPerM2;
		std::uint32_t executedSubmapCount;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;
		double deviceStartTimeS;
		double deviceEndTimeS;

		FireProductionMetalCellPalindromeResidentResult() : conservativeValues(nil),
			executedSubmapCount(0u),commandCommitCount(0u),
			interstageFullGridTransferCount(0u),actualMetalAllocationBytes(0u),
			deviceElapsedMS(0.0),deviceStartTimeS(0.0),deviceEndTimeS(0.0)
		{
			acceptedGasMassDoseKGPerM2.fill(nil);
		}
	};

	//! Private-buffer production seam. The host request supplies validation and
	//! schedule bytes; the authoritative full-grid operands are the resident
	//! buffers. No full-grid staging or host access is permitted in this call.
	bool RemapFireProductionCellPalindromeMetalResident(
		const FireProductionCellPalindromeRequest& request,
		const FireProductionMetalCellPalindromeResidentInput& input,
		FireProductionMetalCellPalindromeResidentResult& result,
		std::string* error=0 );
#endif

	//! Strict-binary32 periodic MAC oracle.  Each noncollocated momentum
	//! component owns a separate dual tuple and five-pass palindrome.
	bool RemapFireProductionPeriodicDualMomentumCPU(
		const FireProductionPeriodicDualMomentumRequest& request,
		FireProductionPeriodicDualMomentumResult& result,
		std::string* error=0 );

	//! Step-boundary packing oracle for one periodic MAC component. This builds
	//! the common auxiliary-density/momentum cell tuple and its three frozen
	//! dual carriers; resident execution consumes the corresponding Private
	//! buffers without rebuilding or staging them interstage.
	bool BuildFireProductionPeriodicDualCellRequest(
		const FireProductionPeriodicDualMomentumRequest& request,
		unsigned int transportedComponent,
		FireProductionCellPalindromeRequest& dualRequest,
		std::string* error=0 );

	//! Conservative resident periodic-dual peak. It adds all nine borrowed and
	//! six atomically published face arrays to the largest two-channel resident
	//! palindrome certificate.
	bool FireProductionPeriodicDualMomentumResidentWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	bool FireProductionDualMomentumResidentWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		std::uint64_t& bytes );

	//! Section 3.7 compatible dual-grid peak.  The five accepted primal gas
	//! mass-dose fields are already owned by the scalar palindrome; this seam
	//! counts only the dual ping-pong state and its parameter buffer.
	bool FireProductionCompatibleDualMomentumResidentWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	//! Standalone oracle wrapper around the periodic Private-buffer resident
	//! dual-grid seam. Boundary uploads and the final tap are outside the
	//! measured resident interval.
	bool RemapFireProductionPeriodicDualMomentumMetal(
		const FireProductionPeriodicDualMomentumRequest& request,
		FireProductionPeriodicDualMomentumResult& result,
		std::string* error=0 );

	//! Strict-binary32 six-side MAC oracle. Component-normal wall planes are
	//! prescribed, open endpoints skip only their normal sweep, and transverse
	//! sweeps consume line-resolved ambient tuples through the shared P1 kernel.
	bool RemapFireProductionDualMomentumCPU(
		const FireProductionDualMomentumRequest& request,
		FireProductionDualMomentumResult& result,
		std::string* error=0 );

	//! Structural preflight for the compatible owner.  Unlike the retired dual
	//! remap validator, this does not inspect frozen carrier fields or construct
	//! an independent two-component limiter that the compatible operator never
	//! consumes.
	bool ValidateFireProductionCompatibleDualMomentumRequest(
		const FireProductionDualMomentumRequest& request,
		std::string* error=0 );

	//! Section 3.7 compatible momentum transport.  Momentum does not own an
	//! independent reconstruction: every dual-control-volume face receives the
	//! boundary-aware I_i restriction of the scalar palindrome's already
	//! shared-alpha-limited gas-mass dose, multiplied by the arithmetic mean of
	//! the adjacent transported-component velocities.
	bool RemapFireProductionCompatibleDualMomentumCPU(
		const FireProductionDualMomentumRequest& request,
		const std::array<std::vector<float>,5>& acceptedGasMassDoseKGPerM2,
		FireProductionDualMomentumResult& result,
		std::string* error=0 );

	//! Evaluates K_i=I_i(low+alpha*(high-low)+physical)*mean(u) and then D_i K_i.
	//! All-periodic and all-nonperiodic topologies are supported.  Hybrid
	//! periodic/open topology is rejected until it has an authoritative oracle.
	bool EvaluateFireProductionCompatibleFCTMomentumCPU(
		const FireProductionCompatibleFCTMomentumRequest& request,
		FireProductionCompatibleFCTMomentumResult& result,
		std::string* error=0 );

	//! Direct-delta calibration seam used by the projected-Heun owner before the
	//! final average has an identity-bearing solve.  `highGasFlux` carries
	//! DeltaPhi, matching the retained stage bytes without reconstruction.
	bool EvaluateFireProductionCompatibleFCTMomentumDeltaCPU(
		const FireProductionCompatibleFCTMomentumRequest& request,
		FireProductionCompatibleFCTMomentumResult& result,
		std::string* error=0 );

	//! Logical caller-input plus produced-output footprint: 4(12C+11F)+B.
	//! A prescribed inlet additionally retains 5N+36 bytes for N bottom faces.
	//! This is query-only and performs no allocation.
	bool QueryFireProductionScalarPhysicalFluxPrerequisiteCPUWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& workingSetBytes,
		std::string* error=0,bool prescribedBottomFlux=false );

	//! Computes certified nonadvective species diffusion (projected onto the
	//! stoichiometric nullspace N_C N_C^T in fp64) and Fourier + enthalpy energy
	//! flux on all MAC faces from fixed stage T, D, k, and sealed open-inflow masks.
	bool BuildFireProductionScalarPhysicalFluxPrerequisiteCPU(
		const FireProductionScalarPhysicalFluxPrerequisiteRequest& request,
		FireProductionScalarPhysicalFluxPrerequisiteResult& result,
		std::string* error=0 );

	//! Persistent payload: 30 packed face fields plus optional inlet operands.
	//! Query-only; allocation and payload inspection are forbidden here.
	bool QueryFireProductionScalarHeunFluxStageCPUPayloadBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& payloadBytes,
		std::string* error=0,bool prescribedBottomFlux=false );

	//! Builds and composes one donor/MC pair with its same-stage physical f_N/J_g
	//! directly from authenticated raw operands; mutable prerequisite results are
	//! never accepted as authority.
	//! The operation order is fixed: publish the physical fields, add them once
	//! to the ordinary low pair component-by-component, assign prescribed lows
	//! directly with zero delta, and retain the advective gas sums independently
	//! in ascending species order. Failure publishes no fields.
	bool ComposeFireProductionScalarHeunFluxStageCPU(
		std::uint64_t attemptIdentity,
		FireProductionScalarHeunFluxRole role,
		const FireProductionScalarFCTRequest& advectiveRequest,
		const FireProductionScalarPhysicalFluxPrerequisiteRequest& physicalRequest,
		FireProductionScalarHeunFluxStage& result,
		std::string* error=0,
		bool fastLineageIdentity=false );

	//! Arithmetic stage average over all 30 retained fields.  No limiter state is
	//! carried or averaged; the returned composite pair requires one fresh r60
	//! shared-alpha solve.
	bool AverageFireProductionScalarHeunFluxStagesCPU(
		const FireProductionScalarHeunFluxStage& first,
		const FireProductionScalarHeunFluxStage& second,
		FireProductionScalarHeunFluxStage& result,
		std::string* error=0 );

	//! Validates the complete averaged-stage lineage and performs the one fresh
	//! shared-alpha solve.  The legacy pair-only solver remains diagnostic and
	//! cannot produce the identity token required by compatible Heun momentum.
	bool SolveFireProductionScalarHeunFluxStageCPU(
		std::uint64_t attemptIdentity,
		const FireProductionScalarFCTRequest& request,
		const FireProductionScalarHeunFluxStage& averagedStage,
		FireProductionScalarHeunSolveResult& result,
		std::string* error=0 );

	//! Direct-delta compatible momentum consumer.  It evaluates exactly
	//! Phi_g^L+alpha*DeltaPhi_g+J_g from the retained stage bytes; it never forms
	//! a high flux and never reconstructs DeltaPhi_g by subtraction.
	bool EvaluateFireProductionCompatibleHeunMomentumCPU(
		const FireProductionScalarHeunFluxStage& stage,
		const FireProductionScalarHeunSolveResult& solve,
		const std::array<std::vector<float>,3>& frozenVelocityMPerS,
		FireProductionCompatibleFCTMomentumResult& result,
		std::string* error=0 );
	//! M8b: the same consumer with the r264 centred interior carrier built from
	//! the stage state's cell gas density (see FireProductionCompatibleFCTMomentumRequest).
	bool EvaluateFireProductionCompatibleHeunMomentumCenteredCPU(
		const FireProductionScalarHeunFluxStage& stage,
		const FireProductionScalarHeunSolveResult& solve,
		const std::array<std::vector<float>,3>& frozenVelocityMPerS,
		const std::vector<float>& cellGasDensityKGPerM3,
		FireProductionCompatibleFCTMomentumResult& result,
		std::string* error=0 );

	//! Full single-stage CPU FCT driver: builds the donor/MC flux pair and runs
	//! the shared-alpha admissibility limiter and conservative update.
	bool EvaluateFireProductionScalarFCTCPU(
		const FireProductionScalarFCTRequest& request,
		FireProductionScalarFCTResult& result,
		std::string* error=0 );

	//! Exact logical payload peak: component-major Q[9][C] plus T[C].
	//! Query-only; allocation and payload inspection are forbidden here.
	bool QueryFireProductionScalarEOSAcceptanceCPUWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& workingSetBytes,
		std::string* error=0 );

	//! Allocation-free per-cell record inversion apart from the single published
	//! temperature vector. The authenticated case envelope owns the strict upper
	//! temperature bound; p/P0 deviation is published as a monitored diagnostic.
	bool EvaluateFireProductionScalarEOSAcceptanceCPU(
		const FireProductionScalarEOSAcceptanceRequest& request,
		FireProductionScalarEOSAcceptanceResult& result,
		std::string* error=0 );

	//! Verifies exact request/result provenance without rerunning thermochemistry.
	bool FireProductionScalarEOSAcceptanceMatches(
		const FireProductionScalarEOSAcceptanceRequest& request,
		const FireProductionScalarEOSAcceptanceResult& result );

	//! Builds only the donor/MC flux pair from Q and the frozen carrier.  Source
	//! dose and limiter acceptance are not applied by this stage.
	bool BuildFireProductionScalarFCTFluxPairCPU(
		const FireProductionScalarFCTRequest& request,
		FireProductionScalarFCTFluxPair& result,
		std::string* error=0 );

	//! Arithmetic mean of two stage flux pairs.  Limiter alphas are intentionally
	//! absent: the caller must solve a fresh shared alpha for this averaged pair.
	bool AverageFireProductionScalarFCTFluxPairsCPU(
		const FireProductionScalarFCTFluxPair& first,
		const FireProductionScalarFCTFluxPair& second,
		FireProductionScalarFCTFluxPair& result,
		std::string* error=0 );

	//! Applies one source dose, constructs the low state, solves a fresh r60
	//! shared limiter, and commits the caller-provided flux pair.
	bool SolveFireProductionScalarFCTFluxPairCPU(
		const FireProductionScalarFCTRequest& request,
		const FireProductionScalarFCTFluxPair& fluxPair,
		FireProductionScalarFCTResult& result,
		std::string* error=0 );

	//! Incremental simultaneous resident-owner peak for the transport authority.
	//! Beginning state, temperature, and projected velocity already belong to the
	//! owner and are therefore not double-counted here.
	bool FireProductionResidentTransportLiveIncrementWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );

	//! Incremental simultaneous resident-owner peak for the physical-flux
	//! authority. The state, temperature, velocity, and transport authority are
	//! already resident and are not counted a second time.
	bool FireProductionResidentPhysicalFluxLiveIncrementWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );

	//! Exact Metal execution identity for the resident EOS logarithm
	//! qualification. The compiled pipeline has no public binary-export API, so
	//! its identity is the conjunction of the selected device, Metal runtime,
	//! explicit compiler options, exact library source SHA-256, compiled
	//! function-set SHA-256, and pipeline traits.
	struct FireProductionEOSLogMetalQualificationIdentity
	{
		std::uint64_t deviceRegistryId;
		std::string deviceName;
		std::string deviceFamily;
		std::string metalRuntimeImage;
		std::string metalRuntimeBundleIdentifier;
		std::string metalRuntimeBundleVersion;
		std::string metalLanguageVersion;
		std::string metalMathMode;
		std::string librarySourceSHA256;
		std::string libraryFunctionSetSHA256;
		std::string kernelName;
		std::size_t threadExecutionWidth;
		std::size_t maximumThreadsPerThreadgroup;
		std::size_t staticThreadgroupMemoryBytes;

		FireProductionEOSLogMetalQualificationIdentity() : deviceRegistryId(0u),
			threadExecutionWidth(0u),maximumThreadsPerThreadgroup(0u),
			staticThreadgroupMemoryBytes(0u) {}
	};

	//! Matched-input qualification request for the private resident transport
	//! authority.  This wrapper uploads immutable fixture inputs and stages only
	//! the terminal coefficient fields; it cannot mint a live-owner publication.
	struct FireProductionResidentTransportComparatorRequest
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		FireProductionProjectedHeunStage stage;
		std::uint64_t attemptIdentity;
		std::uint64_t parentCandidateIdentity;
		std::uint64_t projectionIdentity;
		std::vector<float> conservativeValues;
		std::vector<float> temperatureK;
		std::array<std::vector<float>,3> projectedVelocityMPerS;
		//! Per-face fixed physical fuel-inlet classification. The canonical
		//! methane case uses only the lower-z side; all other entries are zero.
		std::array<std::vector<unsigned char>,6> fuelInletBoundaryFace;

		FireProductionResidentTransportComparatorRequest() :
			stage(static_cast<FireProductionProjectedHeunStage>(0u)),attemptIdentity(0u),
			parentCandidateIdentity(0u),projectionIdentity(0u)
			{ boundary.fill(FireProductionProjectionWall); }
	};

	struct FireProductionResidentTransportComparatorResult
	{
		FireProductionProjectedHeunStage stage;
		std::uint64_t attemptIdentity;
		std::uint64_t parentCandidateIdentity;
		std::uint64_t projectionIdentity;
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::vector<float> molecularKinematicViscosityM2PerS;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t branchObligationBitmap;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		std::uint64_t devicePublicationIdentity;
		double deviceElapsedMS;
		bool deviceProduced;

		FireProductionResidentTransportComparatorResult() :
			stage(static_cast<FireProductionProjectedHeunStage>(0u)),attemptIdentity(0u),
			parentCandidateIdentity(0u),projectionIdentity(0u),commandCommitCount(0u),
			interstageFullGridTransferCount(0u),terminalStagingCount(0u),
			branchObligationBitmap(0u),certifiedWorkingSetBytes(0u),
			actualMetalAllocationBytes(0u),devicePublicationIdentity(0u),
			deviceElapsedMS(0.0),deviceProduced(false) {}
	};

	bool FireProductionResidentTransportMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );

	//! Qualification-only terminal tap for the private authority used by the
	//! forthcoming resident owner. No CPU implementation or fallback is reachable.
	//! `config` selects the kernels and the scalar Vreman coefficient as a run with
	//! those settings does (all four resident comparators); null is the library
	//! defaults.  Nothing is read from the process environment: a tool passes its own.
	bool EvaluateFireProductionResidentTransportMetalComparator(
		const FireProductionResidentTransportComparatorRequest& request,
		FireProductionResidentTransportComparatorResult& result,
		std::string* error=0,
		const FireRunConfig* config=0 );

	//! Qualification-only request for the private resident physical-flux
	//! authority. The transport member supplies the one authoritative resident
	//! state/temperature/velocity lineage. The remaining members are immutable
	//! Section 3.6/3.7 operands; no staged transport coefficient is accepted.
	struct FireProductionResidentPhysicalFluxComparatorRequest
	{
		FireProductionResidentTransportComparatorRequest transport;
		std::array<float,9> ambient;
		float ambientTemperatureK;
		//! Optional prescribed bottom flux; classification is transport's side 4.
		//! Empty means no prescribed inlet. Qualification first; live EOS/owner
		//! admission remains refused until all boundary consumers are connected.
		std::vector<float> bottomFuelMassFluxKGPerM2S;
		std::array<float,9> injectedConservative;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		std::size_t nullity;
		std::vector<float> nullspaceBasis;
		std::vector<float> coordinateProjector;
		//! Qualification RED only. It corrupts the high candidate's f_N after
		//! composition so the device shared-f_N validator must refuse publication.
		bool qualificationMutateHighNonadvective;
		//! Qualification REDs only. They cannot alter the live authority surface:
		//! each asks the comparator to present one invalid private lineage/extent or
		//! certificate cap to the same private issuer and requires atomic refusal.
		bool qualificationMismatchedParentCandidate;
		bool qualificationShortInflowSurface;
		bool qualificationOversizedPhysicalBasisSurface;
		std::uint64_t qualificationWorkingSetLimitBytes;

		FireProductionResidentPhysicalFluxComparatorRequest() :
			ambientTemperatureK(0.0f),nullity(0u),
			qualificationMutateHighNonadvective(false),
			qualificationMismatchedParentCandidate(false),
			qualificationShortInflowSurface(false),
			qualificationOversizedPhysicalBasisSurface(false),
			qualificationWorkingSetLimitBytes(std::numeric_limits<std::uint64_t>::max())
			{ ambient.fill(0.0f);injectedConservative.fill(0.0f); }
	};

	//! Terminal qualification tap. Each vector preserves its field boundary:
	//! donor and MC-MUSCL are advective-only [9][faces], physical mass is
	//! [8][faces], and low/high composite are [9][faces]. A single physical
	//! device buffer is consumed by both composite candidates.
	struct FireProductionResidentPhysicalFluxComparatorResult
	{
		std::array<std::size_t,3> packedFaceOffset;
		std::vector<float> donorAdvectiveFlux;
		//! Canonical high-minus-low advective increment retained before either
		//! candidate receives the shared nonadvective contribution.
		std::vector<float> advectiveFluxDelta;
		std::vector<float> mcMusclAdvectiveFlux;
		//! Qualification-only terminal copy of the exact parent inputs consumed by
		//! the physical kernel; these bytes cannot mint a resident authority.
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		//! Qualification-only staged intermediates used to certify the
		//! cancellation-sensitive NASA9 primitive before energy composition.
		std::vector<float> faceLogTemperature;
		std::vector<float> faceSensibleEnthalpyJPerKG;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::vector<float> lowCompositeFlux;
		std::vector<float> highCompositeFlux;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t branchObligationBitmap;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		std::uint64_t liveAuthorityAllocationBytes;
		std::uint64_t transportPublicationIdentity;
		std::uint64_t devicePublicationIdentity;
		double deviceElapsedMS;
		bool deviceProduced;

		FireProductionResidentPhysicalFluxComparatorResult() :
			commandCommitCount(0u),interstageFullGridTransferCount(0u),
			terminalStagingCount(0u),branchObligationBitmap(0u),
			certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),
			liveAuthorityAllocationBytes(0u),
			transportPublicationIdentity(0u),devicePublicationIdentity(0u),
			deviceElapsedMS(0.0),deviceProduced(false)
			{ packedFaceOffset.fill(0u); }
	};

	bool FireProductionResidentPhysicalFluxMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );
	bool FireProductionResidentPhysicalFluxMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,bool hasBurner );

	//! Qualification-only terminal tap. This function always executes the
	//! device transport issuer and the private physical-flux issuer in one Metal
	//! command; there is no CPU coefficient fallback or public authority result.
	bool EvaluateFireProductionResidentPhysicalFluxMetalComparator(
		const FireProductionResidentPhysicalFluxComparatorRequest& request,
		FireProductionResidentPhysicalFluxComparatorResult& result,
		std::string* error=0,
		const FireRunConfig* config=0 );

	//! Qualification request for the private resident EOS-candidate authority.
	//! The candidate is advanced on device by the complete source-inclusive FCT
	//! Q* commit; no public candidate input exists.  The terminal candidate copy
	//! below is qualification output only. Its sealed parents are the exact r198
	//! physical-flux publication and the r197a transport publication beneath it.
	struct FireProductionResidentEOSCandidateComparatorRequest
	{
		FireProductionResidentPhysicalFluxComparatorRequest physicalFlux;
		//! Source dose consumed by the Q* FCT commit, component-major [9][cells].
		//! Qualification uploads it only to bootstrap the resident producer; the
		//! live owner replaces this with its sealed device source authority.
		std::vector<float> sourceDelta;
		FireProductionScalarEOSStage producingStage;
		FireStateProducerPrecision producerPrecision;
		RISE::RISECBOR64::Bytes caseRecordEnvelope;
		float candidateTimeStepS;
		//! Qualification REDs only.  Each corrupts one private authority edge or
		//! extent before the EOS issuer and must fail without publication.
		bool qualificationUnsealedParentFlux;
		bool qualificationMismatchedParentFlux;
		bool qualificationCPUProducedCandidate;
		bool qualificationShortCandidateSurface;
		bool qualificationMismatchedEOSThermochemistry;
		//! Split-metadata REDs. The device candidate must consume one sealed
		//! metadata surface end-to-end; no host label may repair these mutations.
		bool qualificationMismatchedDeviceStage;
		bool qualificationMismatchedDevicePrecision;
		bool qualificationMismatchedDeviceAttempt;
		bool qualificationMismatchedDeviceCells;
		bool qualificationMismatchedDeviceTimeStep;
		bool qualificationMismatchedDeviceCase;
		bool qualificationAmbiguousPressureRounding;
		bool qualificationAmbiguousDeviationRounding;
		bool qualificationExactZeroDeviationRounding;
		bool qualificationMinimumSubnormalDeviationRounding;
		bool qualificationAmbiguousZeroDeviationRounding;
		bool qualificationAmbiguousSubnormalDeviationRounding;
		//! Qualification-only two-cell witness: cell 0 fails represented-pressure
		//! rounding and cell 1 fails deviation rounding.  The returned first witness
		//! must pair cell 0 with term 1, never the global {1|2} bitmap.
		bool qualificationTwoCellDistinctEOSFailures;
		//! Alter one device-produced endpoint enclosure word; direct comparison must refuse.
		bool qualificationCorruptEndpointTable;
		std::uint64_t qualificationWorkingSetLimitBytes;

		FireProductionResidentEOSCandidateComparatorRequest() :
			producingStage(static_cast<FireProductionScalarEOSStage>(0u)),
			producerPrecision(FireStateProducerPrecision::Binary32),candidateTimeStepS(0.0f),
			qualificationUnsealedParentFlux(false),
			qualificationMismatchedParentFlux(false),
			qualificationCPUProducedCandidate(false),
			qualificationShortCandidateSurface(false),
			qualificationMismatchedEOSThermochemistry(false),
			qualificationMismatchedDeviceStage(false),
			qualificationMismatchedDevicePrecision(false),
			qualificationMismatchedDeviceAttempt(false),
			qualificationMismatchedDeviceCells(false),
			qualificationMismatchedDeviceTimeStep(false),
			qualificationMismatchedDeviceCase(false),
			qualificationAmbiguousPressureRounding(false),
			qualificationAmbiguousDeviationRounding(false),
			qualificationExactZeroDeviationRounding(false),
			qualificationMinimumSubnormalDeviationRounding(false),
			qualificationAmbiguousZeroDeviationRounding(false),
			qualificationAmbiguousSubnormalDeviationRounding(false),
			qualificationTwoCellDistinctEOSFailures(false),
			qualificationCorruptEndpointTable(false),
			qualificationWorkingSetLimitBytes(std::numeric_limits<std::uint64_t>::max()) {}
	};

	//! Terminal qualification tap for resident EOS evaluation.  Temperature,
	//! represented pressure ratio, and absolute P/P0 deviation retain their
	//! per-cell boundaries; acceptance is never inferred from a summary alone.
	//! This result is deliberately not convertible to the private live authority.
	struct FireProductionResidentEOSCandidateComparatorResult
	{
		FireProductionScalarEOSStage producingStage;
		FireStateProducerPrecision producerPrecision;
		std::vector<float> candidateConservativeValues;
		std::array<std::vector<float>,3> sharedFaceAlpha;
		std::vector<float> temperatureK;
		std::vector<float> representedPressureRatio;
		//! r225 discrete successor: identical to selected on unambiguous cells.
		std::vector<float> alternateTemperatureK;
		std::vector<float> alternateRepresentedPressureRatio;
		std::vector<float> absoluteEOSDeviation;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t branchObligationBitmap;
		std::uint32_t deviceFailureBitmap;
		std::uint32_t firstEOSFailureCell;
		std::uint32_t firstEOSFailureTermBitmap;
		std::uint32_t secondEOSFailureCell;
		std::uint32_t secondEOSFailureTermBitmap;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		std::uint64_t liveAuthorityAllocationBytes;
		std::uint64_t transportPublicationIdentity;
		std::uint64_t physicalFluxPublicationIdentity;
		std::uint64_t candidatePublicationIdentity;
		std::uint64_t EOSPublicationIdentity;
		double deviceElapsedMS;
		bool deviceAttempted;
		bool terminalRead;
		bool deviceProduced;

		FireProductionResidentEOSCandidateComparatorResult() :
			producingStage(static_cast<FireProductionScalarEOSStage>(0u)),
			producerPrecision(FireStateProducerPrecision::Binary32),
			commandCommitCount(0u),interstageFullGridTransferCount(0u),
			terminalStagingCount(0u),branchObligationBitmap(0u),deviceFailureBitmap(0u),
			firstEOSFailureCell(std::numeric_limits<std::uint32_t>::max()),
			firstEOSFailureTermBitmap(0u),
			secondEOSFailureCell(std::numeric_limits<std::uint32_t>::max()),
			secondEOSFailureTermBitmap(0u),
			certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),
			liveAuthorityAllocationBytes(0u),
			transportPublicationIdentity(0u),physicalFluxPublicationIdentity(0u),
			candidatePublicationIdentity(0u),EOSPublicationIdentity(0u),
			deviceElapsedMS(0.0),deviceAttempted(false),terminalRead(false),deviceProduced(false) {}
	};

	bool FireProductionResidentEOSCandidateMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,
		bool prescribedBottomFlux=false );

	//! Incremental owner peak for the complete source-inclusive FCT Q* producer
	//! over r198's retained delta and for EOS evaluation: low state, limiter
	//! ratios/alpha, accepted candidate, certificates and immutable EOS table,
	//! per-cell EOS fields, refusal/obligation storage, and publication identities.
	//! Parent transport/physical surfaces are already resident and are not counted.
	bool FireProductionResidentEOSCandidateLiveIncrementWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );

	//! Qualification-only execution of the complete transport -> physical flux
	//! -> device candidate -> EOS lineage in one command.  No CPU issuer or
	//! fallback is reachable through this surface.
	bool EvaluateFireProductionResidentEOSCandidateMetalComparator(
		const FireProductionResidentEOSCandidateComparatorRequest& request,
		FireProductionResidentEOSCandidateComparatorResult& result,
		std::string* error=0,
		const FireRunConfig* config=0 );

	//! Qualification request for the private resident divergence-target authority.
	//! The target issuer consumes the exact transport, physical-flux, Q* candidate,
	//! and EOS publications produced in one command. The frozen source term enters
	//! only through the canonical producer's opaque packet seal; the Metal issuer
	//! exposes no raw source-target buffer surface.
	struct FireProductionResidentTargetLineageComparatorRequest
	{
		FireProductionResidentEOSCandidateComparatorRequest eos;
		FireProductionFrozenSourcePacketSeal frozenSource;
		//! Refusal-only mutations.  They are not knobs on the live authority.
		bool qualificationUnsealedTransportParent;
		bool qualificationUnsealedPhysicalFluxParent;
		bool qualificationUnsealedEOSCandidateParent;
		bool qualificationUnsealedEOSParent;
		bool qualificationUnsealedFrozenSourceParent;
		bool qualificationNonImmediateCandidate;
		bool qualificationCPUProducedFrozenSource;
		bool qualificationCPUPrivateBlitFrozenSource;
		bool qualificationMismatchedFrozenSourcePacket;
		bool qualificationMismatchedEOSThermochemistry;
		bool qualificationCPUProducedTarget;
		bool qualificationCPUForgedProjectionMetadata;
		bool qualificationPreauthoredProjectionTarget;
		bool qualificationMismatchedProjectionTopology;
		bool qualificationAlternateDormantTailThreshold;
		bool qualificationExactPositiveTailThreshold;
		bool qualificationExactNegativeTailThreshold;
		bool qualificationEOSAcceptedButUnlinked;
		bool qualificationInjectInterstageFullGridTransfer;
		//! Forces a finite multi-ULP arithmetic enclosure without changing the
		//! mathematical target.  Qualification-only obligation-path RED.
		bool qualificationCertifiedContinuousEnclosure;
		bool qualificationCorruptContinuousEnclosurePublication;
		//! 0=none, 1=shape, 2=face offsets, 3=cell width, 4=timestep,
		//! 5=attempt, 6=boundary. Qualification-only stale-parent mutants.
		std::uint32_t qualificationStaleTargetMetadataField;
		std::uint64_t qualificationWorkingSetLimitBytes;

		FireProductionResidentTargetLineageComparatorRequest() :
			qualificationUnsealedTransportParent(false),
			qualificationUnsealedPhysicalFluxParent(false),
			qualificationUnsealedEOSCandidateParent(false),
			qualificationUnsealedEOSParent(false),
			qualificationUnsealedFrozenSourceParent(false),
			qualificationNonImmediateCandidate(false),
			qualificationCPUProducedFrozenSource(false),
			qualificationCPUPrivateBlitFrozenSource(false),
			qualificationMismatchedFrozenSourcePacket(false),
			qualificationMismatchedEOSThermochemistry(false),
			qualificationCPUProducedTarget(false),
			qualificationCPUForgedProjectionMetadata(false),
			qualificationPreauthoredProjectionTarget(false),
			qualificationMismatchedProjectionTopology(false),
			qualificationAlternateDormantTailThreshold(false),
			qualificationExactPositiveTailThreshold(false),
			qualificationExactNegativeTailThreshold(false),
			qualificationEOSAcceptedButUnlinked(false),
			qualificationInjectInterstageFullGridTransfer(false),
			qualificationCertifiedContinuousEnclosure(false),
			qualificationCorruptContinuousEnclosurePublication(false),
			qualificationStaleTargetMetadataField(0u),
			qualificationWorkingSetLimitBytes(std::numeric_limits<std::uint64_t>::max()) {}
	};

	//! Termwise terminal tap.  The bulk absolute-reference correction is recorded
	//! but not summed.  monitoredAbsoluteReferenceTargetPerS is exactly zero below
	//! the r170 2^-4 threshold and drains only the signed excess above it.
	struct FireProductionResidentTargetLineageComparatorResult
	{
		std::vector<float> tangentTargetPerS;
		std::vector<float> frozenSourceTargetPerS;
		std::vector<float> absoluteReferenceDiagnosticPerS;
		std::vector<float> monitoredAbsoluteReferenceTargetPerS;
		std::vector<float> assembledTargetPerS;
		//! Authenticated absolute same-unit radii around the device materializations.
		std::vector<float> tangentEnclosurePerS;
		std::vector<float> assembledEnclosurePerS;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t branchObligationBitmap;
		std::uint32_t deviceFailureBitmap;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		std::uint64_t liveAuthorityAllocationBytes;
		std::uint64_t transportPublicationIdentity;
		std::uint64_t physicalFluxPublicationIdentity;
		std::uint64_t candidatePublicationIdentity;
		std::uint64_t EOSPublicationIdentity;
		std::uint64_t frozenSourcePublicationIdentity;
		std::uint64_t targetPublicationIdentity;
		std::uint64_t projectionMetadataIdentity;
		std::uint64_t projectionConsumerIdentity;
		double deviceElapsedMS;
		bool deviceAttempted;
		bool terminalRead;
		bool deviceProduced;

		FireProductionResidentTargetLineageComparatorResult() :
			commandCommitCount(0u),interstageFullGridTransferCount(0u),
			terminalStagingCount(0u),branchObligationBitmap(0u),deviceFailureBitmap(0u),
			certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),
			liveAuthorityAllocationBytes(0u),transportPublicationIdentity(0u),
			physicalFluxPublicationIdentity(0u),candidatePublicationIdentity(0u),
			EOSPublicationIdentity(0u),frozenSourcePublicationIdentity(0u),targetPublicationIdentity(0u),
			projectionMetadataIdentity(0u),projectionConsumerIdentity(0u),
			deviceElapsedMS(0.0),deviceAttempted(false),
			terminalRead(false),deviceProduced(false) {}
	};

	bool FireProductionResidentTargetLineageMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,
		bool prescribedBottomFlux=false );

	bool FireProductionResidentTargetLineageLiveIncrementWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes );

	//! Qualification-only execution of the complete resident parent chain and the
	//! private target issuer/consumer in one Metal command. No CPU target producer,
	//! public authority object, or fallback is reachable through this surface.
	bool EvaluateFireProductionResidentTargetLineageMetalComparator(
		const FireProductionResidentTargetLineageComparatorRequest& request,
		FireProductionResidentTargetLineageComparatorResult& result,
		std::string* error=0,
		const FireRunConfig* config=0 );

	//! Fail-closed blocker. Metal qualification requires device candidates to be
	//! checked against the fp64 N_C N_C^T forward-error certificate first.
	bool BuildFireProductionScalarPhysicalFluxPrerequisiteMetal(
		const FireProductionScalarPhysicalFluxPrerequisiteRequest& request,
		FireProductionScalarPhysicalFluxPrerequisiteResult& result,
		std::string* error=0 );

	//! Host-published fields produced by the diagnostic Metal acceptance solve.
	//! Accepted gas flux and the commuting witness belong to the later compatible-
	//! momentum stage and are deliberately absent rather than CPU-filled here.
	struct FireProductionScalarFCTMetalAcceptanceStageResult
	{
		std::array<std::size_t,3> packedFaceOffset;
		std::vector<float> lowFlux;
		std::vector<float> fluxDelta;
		std::vector<float> lowState;
		std::vector<float> limiterRatio;
		std::array<std::vector<float>,3> sharedFaceAlpha;
		std::vector<float> accepted;

		FireProductionScalarFCTMetalAcceptanceStageResult()
			{ packedFaceOffset.fill(0u); }
	};

	//! Host-published bootstrap for the diagnostic resident Metal stages.  It is
	//! not an accepted step owner: its only authority is matched-input CPU/Metal
	//! producer equivalence while the complete projected-Heun owner is absent.
	struct FireProductionScalarFCTMetalStageDiagnosticResult
	{
		FireProductionScalarFCTFluxPair firstFluxPair;
		FireProductionScalarFCTFluxPair secondFluxPair;
		FireProductionScalarFCTFluxPair averagedFluxPair;
		FireProductionScalarFCTMetalAcceptanceStageResult firstSolve;
		FireProductionScalarFCTMetalAcceptanceStageResult secondSolve;
		FireProductionScalarFCTMetalAcceptanceStageResult averagedSolve;
		std::array<std::uint32_t,3> failureBitmap;
		std::uint32_t commandCommitCount;

		FireProductionScalarFCTMetalStageDiagnosticResult() : commandCommitCount(0u)
			{ failureBitmap.fill(0u); }
	};

	bool EvaluateFireProductionScalarFCTMetalStageDiagnostic(
		const FireProductionScalarFCTRequest& firstStage,
		const FireProductionScalarFCTRequest& secondStage,
		FireProductionScalarFCTMetalStageDiagnosticResult& result,
		std::string* error=0 );

	//! Qualification-only direct invocation of fct_commit_scalar.  It isolates
	//! the r60 inequality refusal bit from ratio construction and EOS inversion;
	//! zero flux delta makes the supplied candidate the exact committed state.
	bool EvaluateFireProductionScalarFCTCommitAdmissibilityMetalDiagnostic(
		const FireProductionScalarFCTRequest& request,
		const std::vector<float>& candidate,
		std::uint32_t& failureBitmap,
		std::string* error=0 );

	//! Qualification-only enclosure tap for the exact EOS logarithm used by the
	//! resident inversion. Each output is {hi,lo,tail,outwardBound}; it carries
	//! no live authority and exists only to compare the production Metal DAG to
	//! the binary64 thermochemistry mirror over adversarial inputs. Each input
	//! is an exact two-term binary32 expansion {hi,lo}; the qualification sweep
	//! therefore covers both lattice temperatures and adjacent midpoints.
	bool EvaluateFireProductionEOSLogEnclosureMetalDiagnostic(
		const std::vector<std::array<float,2> >& input,
		std::vector<std::array<float,4> >& expansionAndBound,
		FireProductionEOSLogMetalQualificationIdentity& identity,
		std::string* error=0 );
	//! Qualification only: seven species enthalpies (J/kg), then signed-mixture
	//! energy (J/m3), all {hi,lo,tail,bound}. No candidate or authority is issued.
	bool EvaluateFireProductionEOSEnergyEnclosureMetalDiagnostic(
		const std::array<float,9>& state,const std::array<float,2>& temperature,
		bool reciprocalMutant,std::array<std::array<float,4>,8>& output,
		std::string& shaderSHA256,std::string* error=0 );
	//! Qualification-only cold inversion and rounding-bin witness. No candidate
	//! authority. Mutant 1 restores old lattice refusal; 2/3 corrupt one bin
	//! boundary to the ambiguous lattice point (each must fail closed). Mutant 4
	//! removes the two-path consumer; 5 discards the alternate hull radius.
	//! alternateTemperature is zero for a unique
	//! bin, otherwise the other bin; without this output ambiguity still refuses.
	//! tangentPaths optionally returns {selected,hull} DD expansions for a unit
	//! sensible-energy rate, in s^-1; it is diagnostic, never production authority.
	bool EvaluateFireProductionEOSTemperatureMetalDiagnostic(
		const std::array<float,9>& state,unsigned int mutant,
		float& temperature,bool& accepted,std::string& shaderSHA256,
		std::string* error=0,float* alternateTemperature=0,
		std::array<std::array<float,4>,2>* tangentPaths=0 );
	//! Pinned r217 reproduction witness, not a production acceptance predicate.
	inline bool FireProductionR217RefusalPhasesValid(const std::array<std::uint32_t,4>& phases,
		const std::uint32_t finalBitmap)
	{
		return phases==std::array<std::uint32_t,4>{{0u,0u,128u,10368u}}&&finalBitmap==33564800u;
	}
	inline bool FireProductionR217RefusalWitnessComplete(bool phases,bool predicateAndInputs,bool seals)
	{
		return phases&&predicateAndInputs&&seals;
	}

	//! Step-boundary oracle for one of the nine dual-grid line layouts.  The
	//! values are disposable packing bytes; carrier and side ambient arrays are
	//! the frozen operands uploaded before the resident interval.
	bool BuildFireProductionDualAxisRequest(
		const FireProductionDualMomentumRequest& request,
		unsigned int transportedComponent,
		unsigned int sweepAxis,
		float timeStepS,
		const std::vector<float>& density,
		const std::vector<float>& momentum,
		FireProductionRemapRequest& lineRequest,
		std::string* error=0 );

	//! Standalone oracle wrapper around the mixed-boundary resident seam.
	//! Upload and final staging are outside the measured resident interval.
	bool RemapFireProductionDualMomentumMetalResidentComparator(
		const FireProductionDualMomentumRequest& request,
		FireProductionDualMomentumResult& result,
		std::string* error=0 );

#if defined(__OBJC__) && defined(__APPLE__)
	//! Private-buffer output of the diagnostic Metal donor/MC stage.  These
	//! operations are reusable building blocks only; they cannot publish an
	//! accepted production step until the complete projected-Heun owner is gated.
	struct FireProductionMetalScalarFCTFluxPairDiagnostic
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::size_t,3> packedFaceOffset;
		id<MTLBuffer> lowFlux;
		id<MTLBuffer> fluxDelta;
		std::uint64_t actualMetalAllocationBytes;
		std::uint32_t commandCommitCount;

		FireProductionMetalScalarFCTFluxPairDiagnostic() : timeStepS(0.0f),
			lowFlux(nil),fluxDelta(nil),
			actualMetalAllocationBytes(0u),commandCommitCount(0u)
			{ boundary.fill(FireProductionProjectionWall);packedFaceOffset.fill(0u); }
	};

	struct FireProductionMetalScalarFCTSolveDiagnostic
	{
		FireProductionProjectionShape shape;
		std::array<std::size_t,3> packedFaceOffset;
		id<MTLBuffer> lowState;
		id<MTLBuffer> limiterRatio;
		id<MTLBuffer> packedFaceAlpha;
		id<MTLBuffer> accepted;
		id<MTLBuffer> failureBitmap;
		std::uint64_t actualMetalAllocationBytes;
		std::uint32_t commandCommitCount;

		FireProductionMetalScalarFCTSolveDiagnostic() : lowState(nil),limiterRatio(nil),
			packedFaceAlpha(nil),accepted(nil),failureBitmap(nil),
			actualMetalAllocationBytes(0u),commandCommitCount(0u)
			{ packedFaceOffset.fill(0u); }
	};

	bool BuildFireProductionScalarFCTFluxPairMetalResidentDiagnostic(
		const FireProductionScalarFCTRequest& request,
		id<MTLBuffer> beginning,
		const std::array<id<MTLBuffer>,3>& frozenVelocityMPerS,
		FireProductionMetalScalarFCTFluxPairDiagnostic& result,
		std::string* error=0 );

	bool AverageFireProductionScalarFCTFluxPairsMetalResidentDiagnostic(
		const FireProductionMetalScalarFCTFluxPairDiagnostic& first,
		const FireProductionMetalScalarFCTFluxPairDiagnostic& second,
		FireProductionMetalScalarFCTFluxPairDiagnostic& result,
		std::string* error=0 );

	bool SolveFireProductionScalarFCTFluxPairMetalResidentDiagnostic(
		const FireProductionScalarFCTRequest& request,
		id<MTLBuffer> beginning,
		id<MTLBuffer> sourceDelta,
		const FireProductionMetalScalarFCTFluxPairDiagnostic& fluxPair,
		FireProductionMetalScalarFCTSolveDiagnostic& result,
		std::string* error=0 );

	struct FireProductionMetalPeriodicDualMomentumResidentInput
	{
		std::array<id<MTLBuffer>,3> beginningFaceDensity;
		std::array<id<MTLBuffer>,3> beginningMomentum;
		std::array<id<MTLBuffer>,3> frozenVelocityMPerS;

		FireProductionMetalPeriodicDualMomentumResidentInput()
		{
			beginningFaceDensity.fill(nil);beginningMomentum.fill(nil);
			frozenVelocityMPerS.fill(nil);
		}
	};

	struct FireProductionMetalPeriodicDualMomentumResidentResult
	{
		std::array<id<MTLBuffer>,3> auxiliaryFaceDensity;
		std::array<id<MTLBuffer>,3> momentum;
		std::uint32_t executedSubmapCount;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;

		FireProductionMetalPeriodicDualMomentumResidentResult() :
			executedSubmapCount(0u),commandCommitCount(0u),
			interstageFullGridTransferCount(0u),actualMetalAllocationBytes(0u),
			deviceElapsedMS(0.0)
		{
			auxiliaryFaceDensity.fill(nil);momentum.fill(nil);
		}
	};

	bool RemapFireProductionPeriodicDualMomentumMetalResident(
		const FireProductionPeriodicDualMomentumRequest& request,
		const FireProductionMetalPeriodicDualMomentumResidentInput& input,
		FireProductionMetalPeriodicDualMomentumResidentResult& result,
		std::string* error=0 );

	struct FireProductionMetalDualAxisStaticState
	{
		id<MTLBuffer> faceVelocityMPerS;
		id<MTLBuffer> lowerAmbientValues;
		id<MTLBuffer> upperAmbientValues;
		std::uint32_t lineLength;
		std::uint32_t lineCount;
		std::uint32_t lowerBoundary;
		std::uint32_t upperBoundary;
		std::uint32_t ambientPerLine;

		FireProductionMetalDualAxisStaticState() : faceVelocityMPerS(nil),
			lowerAmbientValues(nil),upperAmbientValues(nil),lineLength(0u),lineCount(0u),
			lowerBoundary(0u),upperBoundary(0u),ambientPerLine(0u) {}
	};

	struct FireProductionMetalDualMomentumStaticState
	{
		std::array<std::array<FireProductionMetalDualAxisStaticState,3>,3> axis;
		FireProductionProjectionShape shape;
		float timeStepS;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::uint32_t uploadCommandCommitCount;
		std::uint64_t actualMetalAllocationBytes;

		FireProductionMetalDualMomentumStaticState() : timeStepS(0.0f),
			uploadCommandCommitCount(0u),actualMetalAllocationBytes(0u)
			{ boundary.fill(FireProductionProjectionWall); }
	};

	struct FireProductionMetalDualMomentumResidentInput
	{
		id<MTLBuffer> packedFaceDensity;
		id<MTLBuffer> packedMomentum;
		std::array<id<MTLBuffer>,5> acceptedGasMassDoseKGPerM2;
		std::array<std::size_t,3> faceByteOffset;

		FireProductionMetalDualMomentumResidentInput() : packedFaceDensity(nil),
			packedMomentum(nil)
		{
			acceptedGasMassDoseKGPerM2.fill(nil);faceByteOffset.fill(0u);
		}
	};

	struct FireProductionMetalDualMomentumResidentResult
	{
		id<MTLBuffer> packedAuxiliaryFaceDensity;
		id<MTLBuffer> packedMomentum;
		std::array<std::size_t,3> faceByteOffset;
		std::uint32_t executedSubmapCount;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;
		double deviceStartTimeS;
		double deviceEndTimeS;

		FireProductionMetalDualMomentumResidentResult() :
			packedAuxiliaryFaceDensity(nil),packedMomentum(nil),executedSubmapCount(0u),
			commandCommitCount(0u),interstageFullGridTransferCount(0u),
			actualMetalAllocationBytes(0u),deviceElapsedMS(0.0),deviceStartTimeS(0.0),
			deviceEndTimeS(0.0) { faceByteOffset.fill(0u); }
	};

	//! Step-boundary upload of the nine frozen carrier/ambient layouts.
	bool PrepareFireProductionDualMomentumMetalStaticState(
		const FireProductionDualMomentumRequest& request,
		FireProductionMetalDualMomentumStaticState& state,
		std::string* error=0,
		const FireRunConfig& config=FireRunConfig::Default() );

	//! Mixed-boundary dual-grid resident seam.  All full-grid and line operands
	//! are Private and no host access or upload occurs in this call.
	bool RemapFireProductionDualMomentumMetalResident(
		const FireProductionDualMomentumRequest& request,
		const FireProductionMetalDualMomentumStaticState& staticState,
		const FireProductionMetalDualMomentumResidentInput& input,
		FireProductionMetalDualMomentumResidentResult& result,
		std::string* error=0 );

	//! Private-buffer Section 3.7 owner.  Five accepted primal mass-dose
	//! buffers are borrowed from the scalar palindrome; five compatible dual
	//! updates execute without host access or an independent momentum limiter.
	bool RemapFireProductionCompatibleDualMomentumMetalResident(
		const FireProductionDualMomentumRequest& request,
		const FireProductionMetalDualMomentumResidentInput& input,
		FireProductionMetalDualMomentumResidentResult& result,
		std::string* error=0 );
#endif

	// =====================================================================
	// Phase 3a (Lane C): the V2 (11-component) CPU transport.  Appendix A
	// §2.2.3, §4.1.1, §4.4.2.  Tuples are component-major [11][cells] in the
	// FireManifoldV2 order Q = [rho Z_f, rho Z_w, FUEL, O2, N2, CO2, H2O, CO,
	// C(gr), H2O(l), H_s]; mass components are 0..9, the energy row is 10.
	// The V1 (9-component) functions above are untouched; nothing in the V1
	// path calls these.  CPU only (Metal V2 is Phase 3b).
	// =====================================================================

	//! The V2 bottom bed on the lower-z wall (§4.4.2), nx*ny faces each (empty:
	//! no bed).  inletMask is bottomInletMask = (j_f > 0) || (m_w > 0); masked
	//! faces inject F_imposed = [j_f, m_w, j_f, 0, 0, 0, m_w, 0, 0, 0, q] through
	//! carrier subtraction; unmasked faces are conductive walls that carry only
	//! the thermal flux q (W/m^2, positive into the gas).
	struct FireProductionBottomBedV2
	{
		std::vector<unsigned char> inletMask;
		std::vector<float> fuelMassFluxKGPerM2S;       // j_f
		std::vector<float> waterMassFluxKGPerM2S;      // m_dot''_w,evap
		std::vector<float> thermalFluxWPerM2;          // q''_bed,tot (inlet) or q_thermal (wall)
		bool Active() const { return !inletMask.empty(); }
	};

	//! F_imposed[component] of one masked bed face (§4.4.2).
	float FireProductionBottomBedV2ImposedFlux(const FireProductionBottomBedV2& bed,
		std::size_t face,std::size_t component);

	//! §4.1.1 shared V2 mass-block scale of the FCT rows 0..10, the scalar commit
	//! and the CPU EOS validation: max(1, max(1, nu)|Q0| + sum_{c=1}^{9}|Qc|).
	//! Binary32, summed in component order (FireManifoldV2MassBlockScale<float>).
	float FireProductionScalarFCTV2MassBlockScale(const float* state,float nuH2OMass);
	//! §4.1.1 r60 energy-block scale of rows 11..12: max(1, |Q10| +
	//! sum_s (|lower_s| + |upper_s|)|Q_{2+s}|), bounds = [lower 8, upper 8].
	float FireProductionScalarFCTV2EnergyBlockScale(const float* state,const float* enthalpyBounds);
	//! Row r (0..12) of the 13 V2 FCT/admissibility inequalities dot(row, Q) <= 0.
	float FireProductionScalarFCTV2Inequality(const float* state,std::size_t row,
		float nuH2OMass,const float* enthalpyBounds);

	//! V2 scalar FCT request (the V1 FireProductionScalarFCTRequest at D = 11).
	struct FireProductionScalarFCTV2Request
	{
		FireProductionProjectionShape shape;
		float timeStepS=0.0f;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> beginning;      // [11][cells]
		std::vector<float> sourceDelta;    // [11][cells]
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		std::array<float,11> ambient={{}};
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		FireProductionBottomBedV2 bottomBed;
		//! Advective nullspace of A_3s: 10 x nullity row-major (nullity 7) and its
		//! nullity x nullity coordinate projector.
		std::size_t nullity=0u;
		std::vector<float> nullspaceBasis;
		std::vector<float> coordinateProjector;
		//! [h_s(T_min) for the 8 species, h_s(T_max) for the 8 species].
		std::array<float,16> enthalpyBoundsJPerKG={{}};
		float nuH2OMass=0.0f;
		float feasibilityFactor=0.0f;
		float assemblyReserveFactor=0.0f;

		FireProductionScalarFCTV2Request() { boundary.fill(FireProductionProjectionWall); }
	};

	//! V2 scalar FCT result: the V1 fields (limiterRatio is 13 rows; the
	//! accepted gas flux sums the gas components 2..7, J_g for S_div) plus the
	//! total-mixture mass flux (components 2..9, S = 8), the V2 momentum carrier
	//! whose commuting identity this solve checks.
	struct FireProductionScalarFCTV2Result : FireProductionScalarFCTResult
	{
		std::array<std::vector<float>,3> acceptedTotalMassFluxKGPerM2S;
		//! Set (with a false return) only when the low (donor) state left the r60
		//! envelope: a step-size dependent rejection, not malformed input.
		bool lowStateEnvelopeRefusal=false;
	};

	//! Builds the advective donor/MC pair (11 components; masked bed faces carry
	//! the carrier u_z Q(cell 0), unmasked bed faces are walls).
	bool BuildFireProductionScalarFCTFluxPairV2CPU(
		const FireProductionScalarFCTV2Request& request,
		FireProductionScalarFCTFluxPair& result, std::string* error=0 );
	//! Solves one fresh 13-row shared limiter for a supplied (composite) pair.  A
	//! refusal names the stage, row, cell, excess and scale (CPU ReportFCTRefusal).
	bool SolveFireProductionScalarFCTFluxPairV2CPU(
		const FireProductionScalarFCTV2Request& request,
		const FireProductionScalarFCTFluxPair& fluxPair,
		FireProductionScalarFCTV2Result& result, std::string* error=0 );
	//! Advective-only pair + solve.
	bool EvaluateFireProductionScalarFCTV2CPU(
		const FireProductionScalarFCTV2Request& request,
		FireProductionScalarFCTV2Result& result, std::string* error=0 );

	//! V2 nonadvective physical flux input (V1 prerequisite at D = 11).
	struct FireProductionScalarPhysicalFluxPrerequisiteV2Request
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> conservativeValues;   // [11][cells]
		std::vector<float> temperatureK;
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::array<std::vector<float>,3> frozenVelocityMPerS;
		std::array<float,11> ambient={{}};
		float ambientTemperatureK=0.0f;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		FireProductionBottomBedV2 bottomBed;
		//! The V2 (schema 2) fuel record id; empty: methane V2.
		std::string fuelRecordId;

		FireProductionScalarPhysicalFluxPrerequisiteV2Request() { boundary.fill(FireProductionProjectionWall); }
	};

	//! f_N (component-major [10][faces]), the energy flux, J_g (gas components
	//! 2..7) and the total-mixture physical flux (components 2..9).  Masked bed
	//! faces carry F_imposed minus the carrier (exempt from C_3s); unmasked bed
	//! faces carry the wall thermal flux q only.
	struct FireProductionScalarPhysicalFluxPrerequisiteV2Result
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::array<std::size_t,3> packedFaceOffset={{}};
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::array<std::vector<float>,3> physicalTotalMassFluxKGPerM2S;
		std::string methaneRecordId;
		double maximumConstraintResidualKGPerM2S=0.0;
		double constraintForwardErrorBoundKGPerM2S=0.0;

		FireProductionScalarPhysicalFluxPrerequisiteV2Result() { boundary.fill(FireProductionProjectionWall); }
	};

	bool BuildFireProductionScalarPhysicalFluxPrerequisiteV2CPU(
		const FireProductionScalarPhysicalFluxPrerequisiteV2Request& request,
		FireProductionScalarPhysicalFluxPrerequisiteV2Result& result, std::string* error=0 );

	//! One V2 projected-Heun scalar flux stage: the composite pair (advective low
	//! + f_N, advective-only delta; masked bed faces low = high = F_imposed), the
	//! retained f_N, and the gas and total-mixture carriers for the momentum.
	struct FireProductionScalarHeunFluxStageV2
	{
		FireProductionScalarFCTFluxPair compositeFluxPair;
		FireProductionBottomBedV2 bottomBed;
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		std::array<std::vector<float>,3> physicalGasFluxKGPerM2S;
		std::array<std::vector<float>,3> physicalTotalMassFluxKGPerM2S;
		std::array<std::vector<float>,3> advectiveGasLowFluxKGPerM2S;
		std::array<std::vector<float>,3> advectiveGasFluxDeltaKGPerM2S;
		std::array<std::vector<float>,3> advectiveTotalLowFluxKGPerM2S;
		std::array<std::vector<float>,3> advectiveTotalFluxDeltaKGPerM2S;
		std::string methaneRecordId;
		FireProductionScalarHeunFluxRole role=static_cast<FireProductionScalarHeunFluxRole>(0u);
		double physicalConstraintForwardErrorBoundKGPerM2S=0.0;
	};

	bool ComposeFireProductionScalarHeunFluxStageV2CPU(
		FireProductionScalarHeunFluxRole role,
		const FireProductionScalarFCTV2Request& advectiveRequest,
		const FireProductionScalarPhysicalFluxPrerequisiteV2Request& physicalRequest,
		FireProductionScalarHeunFluxStageV2& result, std::string* error=0 );
	//! The Heun average of an R0 and an R1 stage (role HeunAverage).
	bool AverageFireProductionScalarHeunFluxStagesV2CPU(
		const FireProductionScalarHeunFluxStageV2& first,
		const FireProductionScalarHeunFluxStageV2& second,
		FireProductionScalarHeunFluxStageV2& result, std::string* error=0 );
	//! Checks a stage (shapes, finite values, F_imposed on masked bed faces, the
	//! C_3s certificate of f_N on every other face) and solves its fresh limiter.
	bool SolveFireProductionScalarHeunFluxStageV2CPU(
		const FireProductionScalarFCTV2Request& request,
		const FireProductionScalarHeunFluxStageV2& stage,
		FireProductionScalarFCTV2Result& result, std::string* error=0 );

	//! §2.2.3 V2 densities: rho_g = sum of components 2..7 (EOS, S_div,
	//! medium_state.rho_g) and rho_tot = sum of components 2..9 (MAC momentum
	//! inertia and buoyancy).
	bool ComputeFireProductionGasDensityV2CPU(const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,std::vector<float>& gasDensityKGPerM3);
	bool ComputeFireProductionTotalMixtureDensityV2CPU(const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,std::vector<float>& totalDensityKGPerM3);

	//! §2.2.3 V2 molecular transport from the V2 transport record (clamped
	//! lookup): mu and k of the gas mixture, nu_mol = mu / rho_tot, D_mol =
	//! mu/(rho_tot Sc) with Sc = 0.7 (owner-pending), D_eff = D_mol + nu_t/Sc_t
	//! and k_eff = k + (sum_s rho_s c_p,s) nu_t/Pr_t.
	struct FireProductionMolecularTransportV2Request
	{
		FireProductionProjectionShape shape;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> conservativeValues;   // [11][cells]
		std::vector<float> temperatureK;
		std::array<std::vector<float>,3> velocityMPerS;
		std::string fuelRecordId;                // empty: methane V2
		bool dns=false;
		unsigned int workers=1u;

		FireProductionMolecularTransportV2Request() { boundary.fill(FireProductionProjectionWall); }
	};

	struct FireProductionMolecularTransportV2Result
	{
		std::vector<float> diffusivityM2PerS;                 // mu/(rho_tot Sc) + nu_t/Sc_t
		std::vector<float> conductivityWPerMK;                // k + (sum rho_s c_p,s) nu_t/Pr_t
		std::vector<float> molecularKinematicViscosityM2PerS; // mu / rho_tot
		std::vector<double> molecularViscosityPaS;            // mu (gas mixture)
		std::vector<double> eddyViscosityM2PerS;              // nu_t (Vreman; 0 with dns)
		std::vector<double> totalDensityKGPerM3;              // rho_tot
	};

	//! §2.2.3 V2 thermal-expansion tangent d ln(p/p0)/dt of a cell tuple Q (11
	//! components) under the rate dQ/dt at T: gas moles FUEL..CO (positive parts)
	//! plus dT/T, whose heat capacity is the whole mixture's (condensed included).
	bool FireProductionV2DivergenceFromDiscreteRate(
		const RISE::FireSimulationMethaneRecord& fuel,const double* state,const double* rate,
		double temperatureK,double& result,std::string* error=0 );

	bool EvaluateFireProductionMolecularTransportV2CPU(
		const FireProductionMolecularTransportV2Request& request,
		FireProductionMolecularTransportV2Result& result, std::string* error=0 );

	// =========================================================================
	// Phase 3b: Metal V2 scalar transport, physical flux, 13-row FCT, EOS, and
	// divergence target comparators (SingleStageFCTV2Source, SourceV2,
	// FastModeV2Source).  V1 Metal strings and functions remain frozen.
	// =========================================================================

	std::string FireProductionSingleStageFCTV2MetalKernelSourceSHA256();
	std::string FireProductionTransportV2MetalKernelSourceSHA256();
	std::string FireProductionFastModeV2MetalKernelSourceSHA256();

	bool EvaluateFireProductionMolecularTransportV2Metal(
		const FireProductionMolecularTransportV2Request& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionMolecularTransportV2Result& result,
		std::string* error=0 );

	bool BuildFireProductionScalarPhysicalFluxPrerequisiteV2Metal(
		const FireProductionScalarPhysicalFluxPrerequisiteV2Request& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionScalarPhysicalFluxPrerequisiteV2Result& result,
		std::string* error=0 );

	bool EvaluateFireProductionScalarFCTV2Metal(
		const FireProductionScalarFCTV2Request& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionScalarFCTV2Result& result,
		std::string* error=0 );

	bool EvaluateFireProductionEOSV2Metal(
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		const std::string& fuelRecordId,
		float temperatureMinK,
		float temperatureMaxK,
		const RISE::FireManifoldDescriptor& manifold,
		bool fastMode,
		std::vector<float>& temperatureK,
		std::vector<float>& pressureRatio,
		std::uint32_t* failureMask=0,
		std::string* error=0 );

	bool ComposeAndCorrectFireProductionDivergenceTargetV2Metal(
		const FireProductionScalarHeunFluxStageV2& stage,
		const std::vector<float>& conservativeValues,
		const std::vector<float>& temperatureK,
		const std::vector<float>& sourceDivergenceTargetPerS,
		const std::vector<float>& candidatePressureRatio,
		float timeStepS,
		const RISE::FireManifoldDescriptor& manifold,
		bool fastMode,
		std::vector<float>& baseTargetPerS,
		std::vector<float>& correctedTargetPerS,
		std::string* error=0 );
}

#endif
