//////////////////////////////////////////////////////////////////////
//
//  FireRunConfig.h - the run settings of the fire.methane library
//
//  One value per setting that the fire library once read from the
//  process environment (RISE_FIRE_*, plus RISE_R271_PROJECTION_TRACE).
//  A setting holds the exact text the environment variable held, or is
//  unset; every consumer parses that text exactly as it parsed the
//  variable, so an unset configuration reproduces the library's defaults
//  byte for byte and a set one reproduces the variable's behaviour.
//
//  The configuration is passed down explicitly: FireSolver::Configure
//  builds it from the solver's parameters, the driver carries it in
//  FireRunPersistenceOptions::config, and the production step reaches it
//  through the requests it builds (`runConfig` members).  The library never
//  reads the environment for these settings (AbiAndCodeInvariantsTest bans
//  it under src/Library); a tool or test that wants the historical
//  environment behaviour builds a configuration from its own environment
//  (tools/FireRunConfigEnvironment.h).
//
//  Each setting keeps its former variable name as its documented name.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_FIRE_RUN_CONFIG_H
#define RISE_FIRE_RUN_CONFIG_H

#include <array>
#include <cstddef>
#include <cstring>
#include <string>

// X(identifier, documented name).  Order is not significant.
#define RISE_FIRE_RUN_SETTINGS(X) \
	/* result-affecting (fire.methane solver parameters) */ \
	X(FastMode,"RISE_FIRE_FAST_MODE") \
	X(Backend,"RISE_FIRE_BACKEND") \
	X(SourceStepCapS,"RISE_FIRE_SOURCE_STEP_CAP_S") \
	X(FloorEmissivity,"RISE_FIRE_FLOOR_EMISSIVITY") \
	X(InertPlume,"RISE_FIRE_INERT_PLUME") \
	X(InertSeed,"RISE_FIRE_INERT_SEED") \
	X(AdvectiveCFL,"RISE_FIRE_ADVECTIVE_CFL") \
	X(FastFixedVCycles,"RISE_FIRE_FAST_FIXED_VCYCLES") \
	X(FDSMixingTime,"RISE_FIRE_FDS_MIXING_TIME") \
	X(MethaneSootYield,"RISE_FIRE_METHANE_SOOT_YIELD") \
	X(SootRadiativeFractionCap,"RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP") \
	X(SootSheetOxidation,"RISE_FIRE_SOOT_SHEET_OXIDATION") \
	X(SootSelfAbsorption,"RISE_FIRE_SOOT_SELF_ABSORPTION") \
	X(SootLspPrefactor,"RISE_FIRE_SOOT_LSP_PREFACTOR") \
	X(SootLtbMixingCap,"RISE_FIRE_SOOT_LTB_MIXING_CAP") \
	X(SootLtbDiameterNM,"RISE_FIRE_SOOT_LTB_DIAMETER_NM") \
	X(ScalarVremanCv,"RISE_FIRE_SCALAR_VREMAN_CV") \
	X(FCTAlphaOne,"RISE_FIRE_FCT_ALPHA_ONE") \
	X(ScalarSlope,"RISE_FIRE_SCALAR_SLOPE") \
	X(WallSlope,"RISE_FIRE_WALL_SLOPE") \
	X(LimitedMomentumCarrier,"RISE_FIRE_LIMITED_MOMENTUM_CARRIER") \
	X(VremanZone,"RISE_FIRE_VREMAN_ZONE") \
	X(CompactViscousStencil,"RISE_FIRE_COMPACT_VISCOUS_STENCIL") \
	X(NearWallWale,"RISE_FIRE_NEAR_WALL_WALE") \
	X(HyperVreman,"RISE_FIRE_HYPER_VREMAN") \
	X(PilotDuration,"RISE_FIRE_PILOT_DURATION") \
	X(CondensableYield,"RISE_FIRE_CONDENSABLE_YIELD") \
	X(EnclosureSkirtM,"RISE_FIRE_ENCLOSURE_SKIRT_M") \
	/* Phase 3 (manifold v2 only): the ambient temperature in K (FireSolver's ambient_temperature_k; */ \
	/* tools/FireRunConfigEnvironment.h maps the named variable like every other setting) */ \
	X(AmbientTemperatureK,"RISE_FIRE_AMBIENT_TEMPERATURE_K") \
	/* run control (never changes a result byte) */ \
	X(Workers,"RISE_FIRE_WORKERS") \
	X(CapstoneOutput,"RISE_FIRE_CAPSTONE_OUTPUT") \
	X(PartialManifest,"RISE_FIRE_PARTIAL_MANIFEST") \
	X(FastConservationEvery,"RISE_FIRE_FAST_CONSERVATION_EVERY") \
	X(FastConservationLogEvery,"RISE_FIRE_FAST_CONSERVATION_LOG_EVERY") \
	/* diagnostics, probes and fault injection (historical modes keep their scope checks) */ \
	X(Profile,"RISE_FIRE_PROFILE") \
	X(OwnerProfile,"RISE_FIRE_OWNER_PROFILE") \
	X(ProducerKernelProfile,"RISE_FIRE_PRODUCER_KERNEL_PROFILE") \
	X(EOSIterationProfile,"RISE_FIRE_EOS_ITERATION_PROFILE") \
	X(PicardTrace,"RISE_FIRE_PICARD_TRACE") \
	X(R271ProjectionTrace,"RISE_R271_PROJECTION_TRACE") \
	X(RefusalClauses,"RISE_FIRE_REFUSAL_CLAUSES") \
	X(EOSRefusalInputs,"RISE_FIRE_EOS_REFUSAL_INPUTS") \
	X(NoncanonicalDetail,"RISE_FIRE_NONCANONICAL_DETAIL") \
	X(CPUBisect,"RISE_FIRE_CPU_BISECT") \
	X(CPUBisectDump,"RISE_FIRE_CPU_BISECT_DUMP") \
	X(CPUBisectDumpRel,"RISE_FIRE_CPU_BISECT_DUMP_REL") \
	X(MomentumAuditPath,"RISE_FIRE_MOMENTUM_AUDIT_PATH") \
	X(OracleMomentumAuditPath,"RISE_FIRE_ORACLE_MOMENTUM_AUDIT_PATH") \
	X(TargetTemperatureIdentityRED,"RISE_FIRE_TARGET_TEMPERATURE_IDENTITY_RED") \
	X(TargetMolecularIdentityRED,"RISE_FIRE_TARGET_MOLECULAR_IDENTITY_RED") \
	X(RequestLayoutIdentityRED,"RISE_FIRE_REQUEST_LAYOUT_IDENTITY_RED") \
	X(ProductionRestorationTest,"RISE_FIRE_PRODUCTION_RESTORATION_TEST") \
	X(ProductionRestorationCycleProbe,"RISE_FIRE_PRODUCTION_RESTORATION_CYCLE_PROBE") \
	X(RestorationPlateauProbe,"RISE_FIRE_RESTORATION_PLATEAU_PROBE") \
	X(ProductionStepFailure,"RISE_FIRE_PRODUCTION_STEP_FAILURE") \
	X(ForceTestFailure,"RISE_FIRE_FORCE_TEST_FAILURE") \
	X(ProjectionTestFailure,"RISE_FIRE_PROJECTION_TEST_FAILURE") \
	X(ManifoldTimestepProbe,"RISE_FIRE_MANIFOLD_TIMESTEP_PROBE") \
	X(ManifoldStageBudgetProbe,"RISE_FIRE_MANIFOLD_STAGE_BUDGET_PROBE") \
	X(ManifoldTailThresholdRED,"RISE_FIRE_MANIFOLD_TAIL_THRESHOLD_RED") \
	X(TimestepVelocityAudit,"RISE_FIRE_TIMESTEP_VELOCITY_AUDIT") \
	X(TimestepVelocityPackMode,"RISE_FIRE_TIMESTEP_VELOCITY_PACK_MODE") \
	X(GoldenLongShadow,"RISE_FIRE_GOLDEN_LONG_SHADOW") \
	X(AdvectiveAnomalyClosureTest,"RISE_FIRE_ADVECTIVE_ANOMALY_CLOSURE_TEST") \
	X(AdvectiveAnomalyConvergenceProbe,"RISE_FIRE_ADVECTIVE_ANOMALY_CONVERGENCE_PROBE") \
	X(AdvectiveAnomalyConvergencePasses,"RISE_FIRE_ADVECTIVE_ANOMALY_CONVERGENCE_PASSES") \
	X(HostResidualProbe,"RISE_FIRE_HOST_RESIDUAL_PROBE") \
	X(PhysicalProjectionValidationProbe,"RISE_FIRE_PHYSICAL_PROJECTION_VALIDATION_PROBE") \
	X(TemporalResume,"RISE_FIRE_TEMPORAL_RESUME") \
	X(TemporalTargetS,"RISE_FIRE_TEMPORAL_TARGET_S") \
	X(OnsetResumeCheckpoint,"RISE_FIRE_ONSET_RESUME_CHECKPOINT") \
	X(SingleStageFCTOnset,"RISE_FIRE_SINGLE_STAGE_FCT_ONSET") \
	X(OnsetTargetS,"RISE_FIRE_ONSET_TARGET_S")

namespace RISE
{
	enum class FireRunSetting : unsigned int
	{
#define RISE_FIRE_RUN_SETTING_ENUM(identifier,name) identifier,
		RISE_FIRE_RUN_SETTINGS(RISE_FIRE_RUN_SETTING_ENUM)
#undef RISE_FIRE_RUN_SETTING_ENUM
		Count
	};

	//! The run settings of one fire run (a value type; copy freely).
	class FireRunConfig
	{
	public:
		static constexpr std::size_t SettingCount=static_cast<std::size_t>(FireRunSetting::Count);

		//! The setting's documented name (its former environment variable).
		static const char* Name(const FireRunSetting setting)
		{
			static constexpr const char* names[SettingCount]={
#define RISE_FIRE_RUN_SETTING_NAME(identifier,name) name,
				RISE_FIRE_RUN_SETTINGS(RISE_FIRE_RUN_SETTING_NAME)
#undef RISE_FIRE_RUN_SETTING_NAME
			};
			const std::size_t index=static_cast<std::size_t>(setting);
			return index<SettingCount?names[index]:"";
		}
		//! The setting documented as `name`; false when there is none.
		static bool Find(const char* name,FireRunSetting& setting)
		{
			if(!name)return false;
			for(std::size_t index=0u;index<SettingCount;++index)
				if(std::strcmp(Name(static_cast<FireRunSetting>(index)),name)==0){
					setting=static_cast<FireRunSetting>(index);return true;}
			return false;
		}

		//! The setting's text exactly as the former variable held it; nullptr when
		//! unset (an empty text is set, like an empty environment variable).
		const char* Get(const FireRunSetting setting) const
		{
			const std::size_t index=static_cast<std::size_t>(setting);
			return index<SettingCount&&set_[index]?text_[index].c_str():nullptr;
		}
		bool IsSet(const FireRunSetting setting) const {return Get(setting)!=nullptr;}
		//! Set, and its text equals `value`.
		bool Is(const FireRunSetting setting,const char* value) const
		{
			const char* text=Get(setting);
			return text&&value&&std::strcmp(text,value)==0;
		}
		void Set(const FireRunSetting setting,const std::string& text)
		{
			const std::size_t index=static_cast<std::size_t>(setting);
			if(index>=SettingCount)return;
			text_[index]=text;set_[index]=true;
		}
		void Unset(const FireRunSetting setting)
		{
			const std::size_t index=static_cast<std::size_t>(setting);
			if(index>=SettingCount)return;
			text_[index].clear();set_[index]=false;
		}
		//! True when no setting is set (the library defaults).
		bool Empty() const
		{
			for(const bool set:set_)if(set)return false;
			return true;
		}
		bool operator==(const FireRunConfig& other) const
		{
			return set_==other.set_&&text_==other.text_;
		}
		bool operator!=(const FireRunConfig& other) const {return !(*this==other);}

		//! The configuration with nothing set, for code that was given none.
		static const FireRunConfig& Default()
		{
			static const FireRunConfig none;
			return none;
		}
		//! `*config`, or the default configuration when `config` is null.
		static const FireRunConfig& Or(const FireRunConfig* config)
		{
			return config?*config:Default();
		}

	private:
		std::array<std::string,SettingCount> text_;
		std::array<bool,SettingCount> set_{};
	};
}

#endif
